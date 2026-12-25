# Full-text and vector search

## Responsibilities

- Index text and vector properties in the engine's own trees, under the same transactions, log and recovery as the data.
- Answer exact queries always, and approximate queries only under their own names.
- Build, update and search in bounded memory, regardless of size.

Both indexes are keyspaces of the registry in 04-format.md (`KS_FT_*`, `KS_VEC_*`), maintained through the index contract of 06-model.md. A property update, its postings, its statistics increments and its vector entries are versions written by one statement of one transaction: they commit together, are visible to the same snapshots, and are replayed by the same log records. Opening a database reads only the catalog entry, and no index is loaded or rebuilt at open.

## Full-text index

A full-text index covers one or more string properties of a label or relationship type. Its catalog entry records: index id, properties, tokenizer name and options, tokenizer version, Unicode table version, index format version, state. Opening an index whose tokenizer or format version the binary does not have fails with `CN_ERR_INDEX_VERSION`. A write of a property or label such an index covers fails with `CN_ERR_INDEX_VERSION` naming the index; the statement changes nothing. Reads of the data and exact scans work. The index can be dropped and created again; it is never skipped.

| Keyspace | Holds |
|---|---|
| `KS_FT_TERM` | The index's term dictionary: term to term id (interned like any dictionary entry) |
| `KS_FT_POST` | One entry per (term, document): term frequency and positions |
| `KS_FT_DOC` | One entry per document: its owner element, property and token count |
| `KS_FT_OWNER` | For each owner and property: its current document id |
| `KS_FT_STAT` | `MERGE_SUM` counters: documents (stat 1) and total tokens (stat 2) under term 0, and per term its document frequency (stat 3) |

- A document is one indexed version of one text value. Its id comes from the document sequence. Changing the text deletes the old document (tombstones on its postings, found by tokenizing the old text, which `on_change` receives) and adds a new one; a deleted owner is reported as `on_change(old, null)` for each indexed property (06-model.md). The index's `prepare` callback validates and takes the new document id before the store installs anything; it never tokenizes and never waits. Old snapshots keep seeing the old document through MVCC.
- Tokenizers: `unicode61` (with `remove_diacritics`, `tokenchars`, `separators`), `porter` over `unicode61`, `trigram` (with `case_sensitive`), ported from SQLite FTS5 to streaming input and output, with the unchanged tables of SQLite's `fts5_unicode2.c`. The Unicode version of those tables is the index's table version. The tests compare the tokens with those of SQLite's own tokenizer. The Porter double-consonant rule applies to ASCII letters so that a suffix removal leaves a complete UTF-8 stem. The text is read through a `val_reader` in 4 KiB steps. Each token is written into a `val_builder`, so a token of any length works: up to 1,000 bytes it stays inline, above that it is a temp large value. Nothing in the tokenizer has a buffer that grows with the input. A whole value is tokenized in one `on_change` call, checking cancel every 1 MiB; a long value makes a long turn.
- Term frequency, position count, positions, and a document's token count are 64-bit (LEB128). A document of more than 2^32 tokens, or a term that occurs more than 2^32 times in one, is indexed correctly.
- Writing inside a statement: `on_change` tokenizes the old text, if any, and the new text, and appends one record per token to the statement's token stream for the index, a `TMP_FORWARD` temp stream with a 1-slab writer: the term in its stored key form (the first 400 bytes, `0xFF 0xFF` and the SipHash-2-4-128 of the whole term when it is longer, 04-format.md), the document id, a kind (add or delete), the position, and for a cut term a temp large value of the whole term. Tokenization is recorded in the index's statement state by document id, so a change resumed after `CN_WAIT` does not tokenize again. At every `Eager` barrier and at the statement's end, a flush stage of its own runs (10-operators.md, rule 4 of "Stages and sub-plans"): the write stage parks; with the statement's cancel word in its ctx, which the sorter checks, a 4-slab sorter orders the records by (term key, document, kind, position); for each term group the stage resolves the term id once (interning it through `store_intern` when it is new; a cut term compares the whole term, so two terms with one cut key get their own ids); a `(term, document)` group holding only adds becomes a posting (positions buffered in 32 KiB of the stage's slab and spilled to a temp large value past it, since the posting's counts come first; a posting above the inline size is a large value) and a document-frequency increment; one holding only deletes becomes a tombstone and a decrement; one holding both was created and replaced inside the window and writes nothing. The stage's extents are freed and the write stage resumes. Tokens of a statement of any size therefore need one slab while written and one sorter stage per barrier. A search procedure reads `ANY` and a write of a covered property or label writes the index (12-plan.md), so a search in a later clause than a write is always behind such a barrier and sees the flushed postings, like any of the statement's own versions.
- If a label change causes an element to enter or leave the index's coverage without changing any properties, `store` calls `on_change` with `(null, value)` or `(value, null)` for each indexed property (06-model.md), and the document is added or deleted as for a text change.
- Building an index from existing data follows 07-mvcc.md "Index and constraint builds": the build rewrites its graph's catalog entry, so concurrent writers of the graph conflict, and waits for the older ones; then the builder scans a snapshot, tokenizes every covered text, sorts the (term, document, position) records with the external sorter, bulk-builds the base trees, and publishes the index with a checkpoint commit, which includes one `KS_TREEDIR` entry for each tree built, keyed by `(tag, graph, index)` (04-format.md). The trees of other indexes for the same graph are not touched. Since no covered text can change in a transaction that commits between the builder's snapshot and the publication, no stale document can appear.
- Statistics: the document count, total token count and per-term document frequency are `MERGE_SUM` sums at the reader's snapshot. Every snapshot therefore scores with its own exact statistics, and neither a drain nor a checkpoint can change a score.

| Function | Meaning |
|---|---|
| `fts.search(index, text, k)` | Tokenizes `text` with the index's tokenizer and returns the top `k` elements that match any term, ranked by BM25. `text` must be a string: null and numbers are an error |
| `fts.query(index, expression, k)` | Boolean expression: `AND`, `OR`, `NOT`, parentheses, `"phrase"`, `prefix*`, `NEAR(a b, n)`; parsed iteratively with a paged stack; own error messages with positions |
| `fts.count(index, expression)` | Number of distinct matching visible elements |

- Scoring: BM25 with `k1 = 1.2`, `b = 0.75`, all in binary64 in this order: `N` and `df` as exact integers converted once; `idf = ln(1 + (N − df + 0.5) / (df + 0.5))` with the correctly rounded `ln` of CORE-MATH (`cr_log`, 26-reuse.md); `avgdl = total / N`; `norm = k1 × ((1 − b) + b × (dl / avgdl))`; `w = idf × ((tf × (k1 + 1)) / (tf + norm))`. A document's score is the exact-accumulator sum of its terms' `w`, rounded once. For a multi-property index, all matching documents of one owner contribute to its score by addition. Each owner appears once. Ranking and the limit apply after this grouping. Results follow score descending, then owner id ascending (the node id, or the relationship's `rel_id`, 06-model.md).
- A phrase, or `NEAR` group, adds the `w` of each word in that group, with the word's own `tf` and `df`, in documents for which the group matches; a prefix adds the `w` of each matching term that the document contains; terms under `NOT` add nothing. A stream carries the weights themselves, 16 bytes for each (document, `w`), so a document stands in it once per weight. They meet in one exact accumulator (288 bytes), kept for the document being read or, over several properties, for the owner being read, which is rounded once; the sum does not depend on the order of the weights. `fts.count` reads no statistics and computes no weight.
- Evaluation is exact: the expression compiles to a postfix program in a temp stream; plain text compiles to an `OR` of its tokens. An operand waits on a paged stack in one of three forms: up to `T` terms, whose postings are not read yet; a temp stream of (document, `w`) in document order, in its saved form; or the open sorter of an `OR` chain. `T` is the number of slabs the call may take beyond its declared 9 (`sink->extra`), at least 1 and at most 6: a query of any width runs at the smallest grant. A word, a prefix of at most `T` terms, and an `OR` of these while they stay within `T` terms, are read document by document from one iterator per term, straight into the top `k` when they are the whole query, so a query of a few terms writes nothing to temp whatever the length of their postings. Every other operator is one merge of two streams: `AND` keeps documents in both with the weights of both, `NOT` keeps the left's documents the right lacks, a pure `NOT` scans `KS_FT_DOC`. A longer chain of `OR`s feeds one sorter keyed by document, so a 1,000,000-term `OR` costs one sort, not a growing merge per term; a second chain while one is open merges pairwise. A word finds its term with `store_ft_term_find`; a prefix scans the `KS_FT_TERM` range of its key component, and past `T` terms the postings of every matching term go through one sorter keyed by (document, position); the sorter of an open `OR` chain is parked meanwhile when the grant does not hold both. A phrase joins (document, position) streams word by word, keeping a start where the next word stands one position later. `NEAR(p1 … pk, n)` matches where some position M has, for every phrase, a start in [M − length − n, M], as FTS5 decides it: each phrase's starts widen to spans [start, start + length + n], which are intersected phrase by phrase. A query therefore holds two stream readers, one writer, two sorters and nine store iterators at most, whatever its size.
- Visibility and deletions are applied before a document enters the top-`k` structure. Top-`k` is a heap while it fits, else the external sorter. The owner of a document is read only when the document's score can still enter the top `k`. `k` is never capped silently.
- The call returns the top `k` of the index. A `WHERE` after `YIELD` filters those `k` rows, as for vector search: `CALL fts.search('docs', 'fox', 1) YIELD node WHERE node.k < 3` is empty when the best hit fails the filter, even if a lower hit passes it.

## Vector index

Vector properties are ordinary values (tag `0x18`): element type f16, f32, f64 or i8, with a fixed dimension per indexed property. The distances are squared L2, cosine, negative inner product (so that smaller is closer for all three), and L1 for exact scans. NaN, infinities, a wrong dimension, and zero vectors under cosine are rejected at write time.

| Function | Guarantee |
|---|---|
| `vector.search_exact(label, property, query, k, metric)` | The true top `k` among the visible nodes of `label`, ties by element id; `metric` is `'l2'`, `'cosine'`, `'ip'` or `'l1'`. Needs no index. Always available |
| `vector.search_approx(index, query, k, {nprobe})` | `k` rows whenever `k` vectors exist, from the lists probed, ranked by their exact distances; recall is not guaranteed and the name says so. Over an index without `vector.approximate`, the exact scan. The detail column of `EXPLAIN` and `PROFILE` says `approximate index <name>, nprobe <n>` or `exact scan, index <name>` |

An indexed property can hold a vector or a homogeneous list of integers or floats. Each coordinate must be finite. A query is a vector or a list of numbers, of any length, which becomes an f64 vector. A list item that is not a number, or a query of another dimension than the index, fails the call with `CN_ERR_ARGUMENT` naming it. A full-text or vector index over a relationship type returns relationships.

Exact scan: one pass over the property column, distances computed in chunks (a vector may span pages), then top `k`. A `k` of up to 106 keeps the exact keys of its best rows in a bounded heap of at most two slabs, so a top 1 over any number of equal distances holds one key and reads no vector again. Once the heap is full, a row is first given a binary64 floor of its distance (sums with their rounding error bound taken off, the cosine from the norms' bounds); a row whose floor is above the farthest kept distance is refused without its exact key. A larger `k` keeps rows by rounded distance and owner in a heap or the external sorter, with every row tied with the last; each group of equal rounded distances is then read again and ordered by exact key in a sorter of its own. Ranking is exact for every element type, so no overflow, underflow or rounding can reorder two rows:

- Each coordinate difference (L2, L1) is an exact pair from a two-sum. A two-sum overflows only when both coordinates exceed 2^969 in magnitude with opposite signs; then the difference is taken as `2 × (a/2 − b/2)`, where both halvings are exact, and the factor (4 for a square, 2 for L1) enters the accumulator as a shift; each square or product is exact, always taken from the two 53-bit integer mantissas (a 106-bit product and the sum of the exponents), so no residual can underflow and no FMA path exists. The terms are added into a 72-limb fixed-point accumulator (576 bytes) that holds every exact product of two binary64 values, from 2^−2148 to 2^2050, with 2^64 additions of carry room.
- Squared L2, L1 and negative inner product rank by that exact sum. Cosine ranks by `sign(dot) × dot² / ‖x‖²`, larger first, compared between two rows by exact cross-multiplication of their accumulators.
- The distance returned to the caller is rounded once, to nearest binary64, at the API boundary. An exact value above `DBL_MAX` returns `+inf`. Two rows that round to the same distance keep their exact order, and equal exact distances order by element id. For cosine, the distance is `1 − dot / sqrt(‖x‖² × ‖q‖²)`, correctly rounded: the exact rational is evaluated with an integer square root of the scaled numerator and denominator, wide enough that rounding to binary64 is decided. The query's norm accumulator is computed once per query (`struct vec_query`).

f16, f32 and i8 values are first widened exactly to binary64, so they follow the same rule.

`vector.search_exact` skips a null and a value that is not a vector, as a `WHERE` on the property would. A vector of another dimension than the query, one with a NaN or an infinity, or a zero vector under cosine fails the call with `CN_ERR_ARGUMENT` naming the owner and the reason. An unknown metric, and a query that is a zero vector under cosine or holds a NaN or an infinity, fail it with `CN_ERR_ARGUMENT` saying so. Creating a vector index checks every covered vector and fails naming the first bad owner. After that, `on_change` checks each new value: another dimension, a NaN or an infinity, or a zero vector under cosine fails the write with `CN_ERR_ARGUMENT` naming the owner and the reason. An index without `vector.approximate` keeps nothing else, and `vector.search_approx` over it is the exact scan.

Approximate index (`vector.approximate: true`, squared L2 or negative inner product), an IVF centroid tree with RaBitQ sign codes, keyed by the descriptor's `key_index` in three keyspaces. Every value is a bytes value, so a large one is a large value:

- `KS_VEC_CENT` (`level`, `parent`, `centroid`): `fmt_vec_cent_tail` (member count at the build or split, flags, bit 0 `NO_SPLIT`), then the centroid's f64 coordinates. The root is centroid 1 at level 0 under parent 0. A build numbers centroids from 1, and a split takes ids from the catalog sequence with the top bit set.
- `KS_VEC_LIST` (`cluster`, `vec`): the norm of the residual `r = o − c` and the factor `⟨x, u⟩ = Σ|r_i| / (√D · |r|)` as f64, the owner (kind, then node, or source, type, target and rel_id, 33 bytes), then the code, with bit `i` set where `r_i ≥ 0`. `vec` is the node id or rel_id.
- `KS_VEC_OWNER` (owner kind, id): `fmt_vec_owner_row`, its cluster and vec.

Every pass reads coordinates in chunks of 256, so a vector larger than the grant works. Centroids, sums, the members' order and the frontier live in `pc_array`s and a `pc_pq`, which move to pages when the grant is short.

- Build: one scan writes every covered vector (owner, then f64 coordinates) to a temp stream, and the root is their mean. Partitions are split breadth first: a partition of more than 1,000 vectors gets `K = min(256, ⌈m / 500⌉)` children by k-means, 10 Lloyd passes over a sample of `64K` members taken at even steps, seeds at even steps of the sample, an empty child reseeded from the sample member farthest from its centroid; then every member goes to its nearest child. A split whose largest child keeps more than 90% of the partition made no progress: the partition becomes a leaf with `NO_SPLIT`, whatever its size (2,001 identical vectors end as one leaf). Leaves send their list and owner keys through the external sorter; the trees are built from the sorted keys, codes computed against the leaf's centroid as they are added, and the centroids in id order, which is key order. The three trees are published with the creating transaction.
- Maintenance, in `on_change`: the old entries named by `KS_VEC_OWNER` are deleted. A new vector walks down the tree greedily to the nearest leaf, and its list and owner entries are written. The first vector of an empty tree becomes the root.
- Search: a best-first walk from the root. Its frontier is a heap in a `pc_array`, ordered by the f64 squared distance or negative inner product of each centroid to the query. A popped centroid's children are pushed and its list is read, merged with the delta at the statement's view. The list of an inner centroid is read too, so an entry that another transaction wrote to a leaf that a split has since made inner is found. The walk stops when `nprobe` lists (default 32) that held an entry have been read and at least `k` entries seen, or when the tree is exhausted, so `k` rows return when there are `k` vectors. The walk keeps the centroid it is on and the first id of its children or list not yet used, and finishes a move of the heap before the next one, so a call that ended with `CN_ERR_NO_FRAME` is taken up where it was.
- Candidates: with `v = q − c`, an entry's squared L2 distance is `|r|² + |v|² − 2 |r| |v| cos(r, v)`; for the negative inner product `v = q` and the distance is `−⟨q, c⟩ − |r| |v| cos(r, v)`. The code's direction `x` has the known cosines `f = ⟨x, u⟩` with `r` (stored) and `g = ⟨x, v⟩ / |v|` with `v` (computed from the code), so `cos(r, v) ≤ f g + √((1 − f²)(1 − g²))`, which holds for every vector. RaBitQ's estimate `g / f` has the error `√(1/f² − 1) / √(D − 1)` as its standard deviation when the part of `r` outside `x` points in no particular direction, and the smaller of the sure bound and the estimate plus 3 such deviations gives the entry's likely lowest distance. An entry whose likely lowest distance is beyond the current row `k` of the exact top `k` is left out; every other one is read and ranked by its exact distance at once, before the next entry is judged. The order of the walk and each decision depend on what came before only, so a larger `nprobe` adds candidates and takes none away: recall never falls as `nprobe` grows. The rounding of the sums is taken off the bounds.
- A walk that read every list and left out an entry which the sure bound alone would have kept starts again as the exact scan of the index, so a search that probes every list returns the exact top `k`.
- A filter is a `WHERE` after `YIELD` applied to the `k` rows that the call returns.
- Rebalancing, in `flush_step`, inside the writing transaction: each leaf the statement's changes touched is judged once per flush, a leaf that gained members with the leaf its new vector reached, one that lost members when the old vector's walk still leads to it. A leaf of more than 2,000 members without `NO_SPLIT` splits as a build splits a partition, over its members' vectors read from their owners: the new centroids go under it and every member's list and owner rows move to its new leaf, codes computed against that leaf. A split without progress sets `NO_SPLIT` on the leaf instead. A leaf below 250 members moves them to the sibling leaf whose centroid is nearest its own and its centroid row goes; a leaf without a sibling leaf stays. Two transactions that rebalance the same leaf conflict like any two writers of one row.

## Declaring an index

`CREATE FULLTEXT INDEX` and `CREATE VECTOR INDEX` (15-opencypher.md) create the catalog entry and build the index over the existing elements in the same statement (07-mvcc.md "Index and constraint builds"): a full-text build fills the trees, a vector build checks every covered vector and fails naming the owner of the first bad one, and an approximate build also fills its trees. `DROP INDEX` drops the entry. Keys of full-text and vector indexes contain the descriptor's `key_index`, which is new for each index created, so an index created again under a dropped index's name never reads the old one's entries.

`OPTIONS {indexConfig: {...}}` holds the settings below, with names compared without case. Another key, a value of another type or range, or another shape of `OPTIONS` fails with `CN_ERR_ARGUMENT` naming it.

| Setting | Values | Default |
|---|---|---|
| `fulltext.analyzer` | `'unicode61'`, `'porter'`, `'trigram'` | `'unicode61'` |
| `fulltext.remove_diacritics` | 0, 1 or 2, word analyzers only | 1, and 0 for `trigram` |
| `fulltext.tokenchars`, `fulltext.separators` | strings, word analyzers only | empty |
| `fulltext.case_sensitive` | boolean, `trigram` only | false |
| `vector.dimensions` | 1 to 2^32 − 1 | required |
| `vector.similarity_function` | `'cosine'`, `'euclidean'` or `'l2'` (squared L2), `'ip'` | `'cosine'` |
| `vector.approximate` | boolean | false |

- The tokenizer options are stored in the catalog entry, whose body holds 976 bytes, the most an inline catalog row carries: encoded (5 bytes, then `tokenchars` and `separators` each after its LEB128 length) they take at most 938 bytes with one property, 8 fewer per further property; longer ones fail with `CN_ERR_ARGUMENT`.
- A vector index's entry records element type `f32`, but vectors of every element type are indexed.
- `vector.approximate` keeps the approximate index. It needs `vector.similarity_function` `'euclidean'`, `'l2'` or `'ip'`, or else the creation fails with `CN_ERR_ARGUMENT`. `nprobe` is an option of `vector.search_approx`, `{nprobe: n}` with `n ≥ 1`. Another key fails with an error that names it.
- `CALL db.indexes()` lists the indexes of the bound graph, one row each, value indexes first, then full-text, then vector, each kind in the order of its catalog ids: `name`, `type` (`'RANGE'`, `'FULLTEXT'` or `'VECTOR'`), `entityType` (`'NODE'` or `'RELATIONSHIP'`), `labelsOrTypes` and `properties` (lists of names), `options` (a map: `indexConfig` with the settings above, empty for a value index). The settings are complete, with the defaults filled in, and `OPTIONS` takes them back as they are: the same index results. `'l2'` stands for both names of squared L2.

## Interface

```c
/* Layer 14: full-text indexes: tokenizers, maintenance, flush, builds and queries. Engine workers. */

struct txn;
struct exec_ctx;
struct cat_index;
struct sch_wait_desc;

enum : uint32_t {
    FTS_TOK_BYTES = 512,
    FTS_QUERY_BYTES = 8192,
    FTS_BUILD_BYTES = 4096,
    FTS_SPEC_MAX = 4096,  /* encoded tokenizer options in the catalog */
    FTS_TOKENIZER_VERSION = 1,
    FTS_FORMAT_VERSION = 1,
};

enum fts_tok_kind : uint8_t { FTS_TOK_UNICODE61 = 1, FTS_TOK_PORTER, FTS_TOK_TRIGRAM };

/* Options as SQLite FTS5 has them; tokenchars and separators are UTF-8, borrowed. */
struct fts_tok_spec {
    cn_slice tokenchars;
    cn_slice separators;
    uint8_t kind;
    uint8_t remove_diacritics; /* 0, 1 or 2 */
    bool case_sensitive;       /* trigram only */
    uint8_t pad[5];
};

struct fts_tok {
    alignas(8) uint8_t state[FTS_TOK_BYTES];
};

/* token: an inline string, or a temp large value valid until emit returns; pos counts tokens from 0. */
typedef cn_status fts_emit_fn(void *ctx, const val_ref *token, uint64_t pos);

/* Catalog bytes of an index's options: one validator for both. CN_ERR_ARGUMENT for an unknown kind or option. */
cn_status fts_spec_encode(const struct fts_tok_spec *spec, uint8_t out[FTS_SPEC_MAX], uint32_t *len);
cn_status fts_spec_decode(cn_slice bytes, struct fts_tok_spec *out);

/* ctx gives one slab for tokens above the inline size and the cancel flag, checked every 1 MiB of text. */
cn_status fts_tok_open(struct fts_tok *tok, const struct fts_tok_spec *spec, struct run_ctx *ctx);
/* chunk: any split of the UTF-8 text, a sequence may cross chunks; last ends the text. */
cn_status fts_tokenize(struct fts_tok *tok, cn_slice chunk, bool last, fts_emit_fn *emit, void *emit_ctx);
/* A whole value, inline or large, read in 4 KiB steps; *count is its token count. */
cn_status fts_tokenize_value(struct fts_tok *tok, const val_ref *text, fts_emit_fn *emit, void *emit_ctx,
                             uint64_t *count);
void fts_tok_close(struct fts_tok *tok);

/* One term's BM25 weight in the binary64 order of 18-search.md: its idf (the ln is correctly rounded), once per term,
 * then the weight in one document. Pure. */
double fts_bm25_idf(uint64_t n_docs, uint64_t df);
double fts_bm25(uint64_t n_docs, uint64_t total_tokens, double idf, uint64_t tf, uint64_t doc_tokens);

/* Queries: documents in id order with their scores. */
struct fts_query {
    alignas(8) uint8_t state[FTS_QUERY_BYTES];
};
struct fts_hit {
    uint64_t doc;
    uint64_t owner; /* node id or rel_id */
    double score;   /* rounded once */
    struct store_owner element; /* kind 0 until fts_query_owner */
};
/* plain: text is tokenized as fts.search does; else parsed as an fts.query expression, errors with positions in err.
 * counting: only the hits are wanted, their scores are 0. The query takes at most FTS_SEARCH_SLABS - 2 + extra slabs
 * until it is ready, and then leaves 4 of them to the caller's top k. */
cn_status fts_query_open(struct fts_query *q, struct exec_ctx *x, const struct cat_index *index, const val_ref *text,
                         bool plain, bool counting, uint32_t extra, struct base_error *err);
/* Compile and merge turns; ready when fts_query_next may be called. */
cn_status fts_query_step(struct fts_query *q, struct sch_wait_desc *wait, bool *ready);
cn_status fts_query_next(struct fts_query *q, struct fts_hit *out); /* CN_EOF */
/* Fills owner and element of a hit fts_query_next gave; hits in document order read each page once. The caller ends its
 * turn with fts_query_rest. */
cn_status fts_query_owner(struct fts_query *q, struct fts_hit *hit);
void fts_query_rest(struct fts_query *q);
void fts_query_close(struct fts_query *q);

/* Builds over existing data, after txn_build_settle (07-mvcc.md); the caller commits the index's entry. */
struct fts_build {
    alignas(8) uint8_t state[FTS_BUILD_BYTES];
};
cn_status fts_build_open(struct fts_build *b, struct exec_ctx *x, const struct cat_index *index);
cn_status fts_build_step(struct fts_build *b, struct sch_wait_desc *wait, bool *done);
void fts_build_close(struct fts_build *b); /* frees every slab and stream; the staging owner is reclaimed by txn */

/* Registers the fts.* procedures in funcs, and the store_index_ops table (prepare, on_change, flush_step, stmt_drop)
 * once per process; before the workers start. */
cn_status fts_register(struct exec_funcs *funcs);

/* The search procedures' shared pieces. The index of kind cat_kind (CAT_FT_INDEX, CAT_VEC_INDEX) a name argument
 * names, its spec borrowing entry; CN_ERR_ARGUMENT naming it when there is none. */
cn_status fts_index_find(struct exec_ctx *ctx, uint8_t cat_kind, const val_ref *name, struct cat_entry *entry,
                         struct cat_index *out);
/* One reading table procedure for CALL, argument types arg_types[0..argc_max); flags and min_slabs go to its
 * struct func_entry. */
cn_status fts_proc_register(struct exec_funcs *funcs, const char *name,
                            cn_status (*call)(struct exec_ctx *, const val_ref *, uint32_t, struct exec_proc_sink *),
                            const struct func_column *outputs, uint16_t n_outputs, const uint32_t *arg_types,
                            uint16_t argc_min, uint16_t argc_max, uint8_t flags, uint8_t min_slabs);

/* A bounded top limit by memcmp order of an entry's first key_len bytes; past limit only entries whose first
 * group_len bytes equal the last returned one's follow. A 2-slab heap while it holds, then a 4-slab sorter in its place,
 * where entries past the heap's top group are dropped on arrival. Entries are key_len + payload_len bytes. The handle
 * stays where it was opened. */
enum : uint32_t { FTS_TOPK_ENTRY_MAX = 64, FTS_TOPK_BYTES = 1280 };
struct fts_topk {
    alignas(8) uint8_t state[FTS_TOPK_BYTES];
};
cn_status fts_topk_open(struct fts_topk *topk, struct run_ctx *run, uint64_t limit, uint32_t key_len,
                        uint32_t group_len, uint32_t payload_len);
cn_status fts_topk_add(struct fts_topk *topk, const uint8_t *entry);
/* false: no entry that begins with the len bytes of lead, len at most group_len, can be kept any more. */
bool fts_topk_takes(const struct fts_topk *topk, const uint8_t *lead, uint32_t len);
/* The first call ends the input; *entry stays valid until the next call; CN_EOF after the boundary group. */
cn_status fts_topk_next(struct fts_topk *topk, const uint8_t **entry);
/* Gives back the slabs of the heap or the sorter for another sorter's stage, and takes the sorter's again. */
cn_status fts_topk_park(struct fts_topk *topk);
cn_status fts_topk_unpark(struct fts_topk *topk);
void fts_topk_close(struct fts_topk *topk); /* safe after a failed open */
```

```c
/* Layer 14: vector values: validation, exact distance keys and the exact search. Pure where marked; engine workers
 * otherwise. */

struct exec_ctx;
struct cat_index;
struct sch_wait_desc;

enum : uint32_t {
    VEC_LIMBS = 72,             /* every exact product of two binary64 values, with 2^64 additions of room */
    VEC_KEY_ENCODED_MAX = 2144, /* the cosine quotient is the longest */
    VEC_ENTRY_BYTES = 16,       /* rounded distance key 8, owner 8 */
    VEC_SPEC_BYTES = 16,
    VEC_BUILD_BYTES = 2048,
};

enum vec_metric : uint8_t { VEC_L2SQ = 1, VEC_COSINE, VEC_NEG_IP, VEC_L1 };
enum vec_elem : uint8_t { VEC_F16 = 1, VEC_F32, VEC_F64, VEC_I8 };

struct vec_key {
    int64_t acc[VEC_LIMBS];  /* the exact distance, or the exact dot product for cosine */
    int64_t norm[VEC_LIMBS]; /* cosine: the row's exact squared norm; zero otherwise */
    uint8_t metric;
    uint8_t pad[7];
};
static_assert(sizeof(struct vec_key) == 1160);

/* The query vector and, for cosine, its exact squared norm, computed once. */
struct vec_query {
    val_ref vector;
    int64_t norm[VEC_LIMBS];
    uint32_t dims;
    uint8_t metric;
    uint8_t pad[3];
};

/* A vector index's catalog bytes: element type, dimension, metric, and VEC_SPEC_APPROX for the approximate index,
 * which ranks by squared L2 or negative inner product. */
enum : uint8_t { VEC_SPEC_APPROX = 1 };
struct vec_spec {
    uint32_t dims;
    uint8_t elem;
    uint8_t metric;
    uint8_t flags;
    uint8_t pad;
};
cn_status vec_spec_encode(const struct vec_spec *spec, uint8_t out[VEC_SPEC_BYTES]);
cn_status vec_spec_decode(cn_slice bytes, struct vec_spec *out);

/* CN_ERR_ARGUMENT for another dimension, a NaN or an infinity, or a zero vector under cosine; CN_ERR_TYPE for a value
 * that is not a vector. A large vector is read in pieces through run's pool; run may be null for inline values. */
cn_status vec_check(const val_ref *v, uint32_t dims, uint8_t metric, const struct run_ctx *run);
cn_status vec_query_open(struct vec_query *q, const val_ref *v, uint8_t metric, const struct run_ctx *run);
/* Exact; chunked, so a row larger than the grant works. Assumes vec_check passed for row. */
cn_status vec_key_compute(const struct vec_query *q, const val_ref *row, const struct run_ctx *run, struct vec_key *out);
/* Negative when x is closer. Pure. */
int vec_key_compare(const struct vec_key *x, const struct vec_key *y);
/* memcmp order equals vec_key_compare's; no encoding is a proper prefix of another. A cosine quotient follows its byte
 * count, without leading zero bytes, so near ties differ early. Returns the length. Pure. */
uint32_t vec_key_encode(const struct vec_key *k, uint8_t out[VEC_KEY_ENCODED_MAX]);
/* The distance returned to the caller, rounded once to nearest; +inf beyond DBL_MAX. Monotone in the exact order. */
double vec_key_round(const struct vec_query *q, const struct vec_key *k);
/* Big-endian, sign bit flipped for a non-negative value, all bits for a negative one; then the owner big-endian. */
void vec_entry_encode(double distance, uint64_t owner, uint8_t out[VEC_ENTRY_BYTES]);
void vec_entry_decode(const uint8_t in[VEC_ENTRY_BYTES], double *distance, uint64_t *owner);

/* Exact top limit over fts_topk: rows in distance order, then owner; every row tied with the last is kept. Each row
 * carries payload_len bytes (a relationship's source, type and target). fetch reads an owner's vector again, given its
 * payload, when its rounded distance ties; the row stays valid until the next fetch. One slab and fts_topk's; a tie
 * group parks fts_topk for a 6-slab sorter. */
typedef cn_status (*vec_fetch_fn)(void *fetch_ctx, uint64_t owner, const uint8_t *payload, val_ref *row);
struct vec_topk {
    void *work;
};
cn_status vec_topk_open(struct vec_topk *topk, struct run_ctx *run, const struct vec_query *q, uint64_t limit,
                        uint32_t payload_len, vec_fetch_fn fetch, void *fetch_ctx);
/* Assumes vec_check passed for row. */
cn_status vec_topk_add(struct vec_topk *topk, uint64_t owner, const val_ref *row, const uint8_t *payload);
/* false: a row whose distance is at least floor can no longer be kept. */
bool vec_topk_takes(const struct vec_topk *topk, double floor);
/* The first call ends the input; *payload stays valid until the next call; CN_EOF after the last row. */
cn_status vec_topk_next(struct vec_topk *topk, uint64_t *owner, double *distance, const uint8_t **payload);
/* Safe after a failed open. */
void vec_topk_close(struct vec_topk *topk);

/* Creating a vector index: a validating scan after txn_build_settle, which fails naming the first bad owner; an
 * approximate index's build also writes its trees. */
struct vec_build {
    alignas(8) uint8_t state[VEC_BUILD_BYTES];
};
cn_status vec_build_open(struct vec_build *b, struct exec_ctx *x, const struct cat_index *index);
cn_status vec_build_step(struct vec_build *b, struct sch_wait_desc *wait, bool *done);
void vec_build_close(struct vec_build *b);

/* Registers the vector.* procedures in funcs (search_approx probes an approximate index, else scans exactly), and the
 * store_index_ops table once per process; before the workers start. */
cn_status vec_register(struct exec_funcs *funcs);
```

The five search functions are table procedures (`FUNC_PROCEDURE_TABLE`, reads only) that `ProcedureCall` runs once per input row, keeping input order. Each resolves its index or names at run time, at the statement's view, and returns `CN_PENDING` between steps of its scan, so a long search yields its turn. A search that a refused page cut short (`CN_ERR_NO_FRAME`) starts again at the next call and passes by the rows its caller already took: the view and the order are the same. A full-text search keeps its hits by (score descending, owner) in `fts_topk` and returns the first `k`, so 10^9 hits with `k` = 10 hold 10 entries. A search sees the statement's earlier writes: its read effect makes `exec` flush the statement's index state at an Eager barrier first. The approximate index's build, maintenance and probe (`vec_ivf_*`, `vec_probe_*`) are private to `vec`, in `vec_internal.h`.

## Data structures

| Structure | Size |
|---|---|
| Tokenizer state | 512 bytes (`FTS_TOK_BYTES`) + one `val_builder` |
| Term walk | one `store_iter` (10,240 bytes) + its slab while open, at most `T` of them |
| `vec_key` | 1,160 bytes: the exact accumulator (576 bytes), the norm accumulator for cosine (576 bytes), the metric |
| Top-`k` heap | `k × 16` bytes over nodes (8,192 entries in 2 slabs), `k × 40` over relationships, for text and vector search; while it fits 2 slabs, else the external sorter |
| Centroid queue | a paged array: in slabs that the grant grows by while memory is free, else on temp pages |
| List entry of the approximate index | the code, `⌈dim / 8⌉` bytes, + 16 bytes of factors + the 33-byte owner |

## Invariants

1. At every snapshot, `fts.search` and `fts.query` give the documents and scores of a full scan with the same tokenizer and formula.
2. `vector.search_exact` returns the true top `k` with its tie rule.
3. An index entry exists for a snapshot exactly when the indexed property value exists for that snapshot, also right after a build is published.
4. No function under an exact name uses a method that can miss a qualifying row.
5. Document frequency and counts visible to a snapshot equal the counts of documents visible to it.
6. All builds and rebalancing steps terminate on any input.
7. Every posting is of a document of its index, holds its `tf` positions, at least one, ascending and below the document's token count, and repeats that count. The `tf` of a document's postings add up to its token count. The document, token and document-frequency counters equal the documents, their tokens and the postings of each term. `cn_check` at `CN_CHECK_FULL` checks this.

## Memory and spill

Builds use the external sorter. A statement's tokens go to a 1-slab temp stream and are sorted by the external sorter in a stage of their own at each barrier. Each sorter also takes for its run area what the statement's grant has unused (`sort_share`). Each search procedure declares 9 slabs (`FTS_SEARCH_SLABS`), its call's slab included, and runs any query in them; what the grant holds beyond its stage's minimums goes to the terms read together and to the sorter of an `OR` chain. Queries hold two stream readers, one writer, two sorters and at most nine store iterators; the sorter of an open `OR` chain parks whenever the slabs left do not hold the next operand beside it; an operand of more than `T` terms waits in a temp stream. The top `k` opens once the expression is evaluated. Top `k` spills to the sorter. For a vector ranking, a heap entry and a sorter key are 16 bytes: the rounded distance (`vec_key_round`) as binary64 bits, big-endian, with the sign bit flipped for a non-negative value and every bit flipped for a negative one, so byte order is numeric order with `−0.0` before `+0.0` and `+inf` last, then the owner id. Rounding is monotone, so exactly smaller distances never get a larger rounded one. Exact keys are needed only among rows with equal rounded distances. The cut at `k` keeps every row whose rounded distance equals that of row `k`: the heap keeps the boundary group beside its `k` entries and moves everything to the sorter when the group outgrows its 2 slabs; the sorter runs without `limit`, and reading stops at the end of the boundary group. Each group of two or more rows within the result is ordered in a stage of its own: the 16-byte sorter parks, the group's owners are read from a spool, their exact keys recomputed from the stored vectors (`vec_key_compute`), sorted by `vec_key_encode` and owner in a 6-slab long-key sorter, emitted, and the outer sorter unparks. `vec_key_encode` writes at most 2,144 bytes whose `memcmp` order is `vec_key_compare`'s, and no encoding is a proper prefix of another. A spilled row costs 16 bytes of temp; only tie groups cost more. No structure grows with documents, terms, token length, vectors or clusters in RAM.

## Failure modes

| Failure | Result |
|---|---|
| Tokenizer or format version mismatch | `CN_ERR_INDEX_VERSION` for searches and covered writes; data remains readable and exact scans work |
| Build cancelled or temp full | The statement rolls back, the catalog versions included; nothing partial is visible |
| Malformed query expression | Syntax error with position; never an internal error |
| Cosine with `vector.approximate` | The creation fails with `CN_ERR_ARGUMENT` |
| Crash during a rebalancing step | The writing transaction, its rebalancing included, is absent or complete after recovery |

## Tests

- `u_vec_floor_skip`: over 3,000 rows of exact ties and huge, tiny and subnormal coordinates, under every metric and four queries, the bounded heap's top 10 equals the sorter's, and every row's floor is at most its distance.
- `u_vec_heap_sorter_equal`: cosine top `k` over vectors whose rounded distances are equal and whose exact distances differ in the last bits, with `k` below and above the heap's 2 slabs: the bounded heap and the sorter return the same order, equal to exact rationals.
- `u_fts_two_indexes_publish`: build two full-text node indexes on one graph, one after the other, and a relationship index, over text the maintained indexes also hold (a large text, a term whose posting is a large value, relationships of one type from several sources, another label and another type left out): every plain and boolean query gives the maintained index's owners and bit-identical scores, each built index has its own `KS_TREEDIR` entries, and an unbounded `store_iter_open` on each reads only that index's tree.
- `u_fts_two_indexes_reopen`: two maintained indexes over the same texts answer the same, bit for bit, before a drain, after one drain step and after the drain.
- `x_fts_equals_scan`: 300 random texts and 50 random queries of 1 to 3 terms joined by `AND` give the nodes a scan in the harness finds.
- `u_fts_label_change`: removing label `L` from a node without touching its text removes it from an index over `L`; adding `L` back adds it; old snapshots keep their view.
- `s_fts_stmt_tokens`: at 32 MiB, one `CREATE` statement writes 1,000 nodes of 200 words and counts a term after a `WITH`: the count is 1,000, and later counts and searches see every node.
- `s_fts_big_doc`: at 32 MiB, a document of 3 MiB repeats one term and ends with another: both are found, and an absent term is not.
- `u_api_e2e_crash_fulltext`: committed text and non-ASCII terms after replay, a delete after reopen and a rebuild after a crash during index creation.
- `u_fts_stats_drain`: BM25 scores are bit-identical before a drain, after one drain step and after the trim.
- `u_fts_version_refuse`: a search on an index of an unknown tokenizer or format version fails with `CN_ERR_INDEX_VERSION`.
- `u_fts_plain_query_text`: over four documents, plain text (`dutch-made` is tokenized, not parsed), `AND`, `OR`, an `OR` chain beside another, `NOT`, a leading `NOT`, phrases, word order, prefixes matching one and two terms, a phrase ending in a prefix, `NEAR` in and out of reach and an unknown term give the hand-checked documents, and the scores equal the exact sums of `fts_bm25`.
- `s_fts_query_big`: at 32 MiB, a 1 MiB token of one node's text is the whole query of `fts.search` and of `fts.query`: both find only that node, and the token less one byte finds nothing.
- `x_vec_exact_oracle`: `vector.search_exact` on 500 integer vectors of 8 coordinates, by L2, L1, inner product and cosine, stored as `f64`, `f32` and `i8`, gives the order of the harness's oracle, and its distances except under cosine.
- `u_vec_distance_overflow`: squared L2 from `[0]` to `[2e200]` (element id 1) and `[1e200]` (element id 2): id 2 ranks first though both distances return `+inf`; L2 and L1 from `[DBL_MAX]` to `[-DBL_MAX]` (id 1) and to `[-DBL_MAX/2]` (id 2): id 2 ranks first, through the heap and through the sorter at `k` = 100,000; the same for L1 and inner product near `DBL_MAX`, for cosine with norms that overflow, and for subnormal coordinates whose squares underflow.
- `x_vec_recall`: recall@10 of `search_approx` against the exact top 10 over 20,000 random 16-dimension vectors (100,000 with `CN_VEC_RECALL_FULL` set) is reported per `nprobe`: at least 0.95 at the default `nprobe` of 32 and 1 with every list probed, and no query finds fewer of its true neighbours with a larger `nprobe`; a search asking for more rows than its lists hold reads more lists, so it returns `k` rows whenever `k` exist.
- `u_vec_rebalance`: an index declared empty takes 2,600 vectors in one statement. Its root leaf splits at the flush, so the root's list is empty, no list holds more than 2,000 rows, every list has its centroid and every owner row names its list. Deleting all but 100 vectors of one group merges leaves, with at least one centroid fewer and every remaining vector listed once.
- `u_vec_rebalance_refused`: the same split with `CN_ERR_NO_FRAME` from one call below it, at 16 places spread over the flush and at each of the last 24: as many centroids as without it, and every vector listed once.
- `u_vec_probe_refused`: a walk over 19 centroids on three levels, its frontier in temp pages, with `CN_ERR_NO_FRAME` from each call below it in turn, then from every 13th, 29th and 101st: the vectors of an undisturbed walk in the same order.
- `u_vec_identical`: 2,001 identical vectors and three others in an approximate index: the nearest three to a query near the others are those three, and `k` = 2,100 returns all 2,004 rows.
- `u_vec_update_cycle`: an approximate index over 2,000 nodes through delete all, insert again, a rolled back write and a reopen: with every list probed and all 2,000 rows asked for, `search_approx` equals `search_exact`, and the emptied index returns no rows.
- `u_vec_product_underflow`: the dot products of `[0x1.0000000000001p-511, 2^-511]` with `[0x1.0000000000001p-511, -0x1.0000000000002p-511]` (exactly `2^-1126`) and of a zero vector with the same query rank the first vector strictly ahead, through the heap and through the sorter. Every exact distance of 10^6 random pairs with subnormal and near-overflow coordinates equals an exact rational reference.
- `u_vec_k_large`: `k` = 100,000 returns all rows that exist.
- `u_vec_approx_wide`: vectors of 300 `f32` coordinates and the approximate index's centroids of 300 `f64` coordinates are large values. 50 vectors present before the build and 50 written after it all reach their lists, so a search that probes every list and returns every row equals the exact search.
- `s_vec_ivf_build_32mb`: at 32 MiB, the build of an approximate index over 5,000 vectors of 300 dimensions, 2,000 of them identical, ends, and searches that probe every list and return all rows equal the exact search.
- `s_vec_exact_big`: at 32 MiB, exact search over 20,000 vectors of 64 dimensions, with `k` = 1,000, returns 1,000 rows in distance order.
- `u_search_names_lint`: no approximate method is behind an exact name. The registry holds the five search procedures once each, and only `vector.search_approx` says approximate.
- `u_fts_procedures`: calls go through the registry, with every output row refused once so that each call resumes. `fts.search` and `fts.query` give an index's hits by score then owner, cut at `k` (0, below and above the hit count), and `fts.count` gives the number of a query's hits. An unknown index name and a negative `k` fail with `CN_ERR_ARGUMENT`, and a malformed expression with `CN_ERR_SYNTAX`. A relationship index returns relationships. A search after a write in the same statement, once the statement's index state is flushed, finds the new text.
- `u_fts_search_refused`: `fts.search`, `fts.query` and `fts.count` with `CN_ERR_NO_FRAME` from each call below them in turn give the rows of an undisturbed call, each once.
- `u_vec_search_refused`: the same for `vector.search_exact` and for `vector.search_approx` over a plain and an approximate index.
- `u_fts_owners_refused`: the walk over the nodes of a label and the relationships of a type gives each once, in order, with `CN_ERR_NO_FRAME` from each read in turn.
- `u_fts_flush_refused`: with `CN_ERR_NO_FRAME` from each call below a flush in turn, the statement completes or ends with `CN_ERR_MEMORY_LIMIT`, and the check finds the index right.
- `u_vec_procedures`: `vector.search_exact` by squared L2 and by cosine with an exact tie, ordered by node id. `vector.search_approx` on a vector index returns the same rows, also for the query as a list of numbers. A list with a string item, and a large list of 130 numbers against a 2-dimension index, fail with `CN_ERR_ARGUMENT`. A relationship vector index returns relationships by distance. An unknown label gives no rows, and an unknown metric fails with `CN_ERR_ARGUMENT`.
- `u_fts_token_window`: text changes A → B → C in one statement give one document C, with exact statistics.
- `u_fts_change_resume`: with a wait at each install of `on_change`, term frequencies equal those of a run without waits.
- `u_fts_owner_delete`: deleting a node removes its document, its postings and its share of the document frequency, document and token counts. The other document stays and is found.
- `u_fts_version_write`: a covered property write and a covered node delete on an index of an unknown tokenizer version each fail with `CN_ERR_INDEX_VERSION` naming the index and change nothing. The index answers as before once the version is known again.
- `u_fts_score_formula`: scores equal the formula's binary64 steps with `cr_log`, against Python's steps with a 60-digit `ln`, for 404 inputs up to 2^64 − 1.
- `u_fts_tokenizer_oracle`: 362 texts (accents, combining marks, CJK, emoji, `U+FFFE`, numbers of every category, unassigned code points, porter's suffix list) under 9 option sets check tokens and positions against SQLite FTS5 and the intact UTF-8 Porter stem, read whole, in pieces of 1 to 7 bytes and through `fts_tokenize_value`.
- `u_fts_tokenizer_refuse`: ill-formed UTF-8, whole or cut at the end, is refused, and the next text tokenizes. A non-string value is a type error.
- `u_fts_large_token`: tokens of 1,000 bytes stay inline and longer ones (1,001, 1,400 and 9,000 bytes) arrive as temp large values with their exact bytes; a text stored as a large value gives the same tokens as inline; a failed emit, a large value of another type, ill-formed UTF-8 inside a large token and a close in the middle of one each leave temp extents and slabs as they were.
- `u_fts_spec_codec`: tokenizer options round-trip, and every cut and a trailing byte are corrupt. Unknown kinds, trigram options on words and word options on trigrams, a character in both lists, ill-formed UTF-8 and a zero character are refused.
- `u_fts_query_parse`: the postfix events of every operator form, precedence, implicit `AND`, leading `NOT`, escaped quotes, prefixes and `NEAR` with and without a distance are equal for every split of the text. Each refusal comes with its message and byte position. Nesting beyond the parser's word spills to the stack and fails with the stack's error.
- `u_fts_or_many_terms`: a 10,000-term `OR`, 9,997 of its terms absent, through the combining sorter gives the documents and bit-identical scores of the 3-term `OR`.
- `u_fts_model`: 400 nodes of two random texts, over a vocabulary with words that share a prefix, two cut words with one cut key and a word past the inline limit, written, then a third rewritten or emptied: 29 expressions (unions within and past 6 terms, two chains of `OR`, a word twice, `AND`, `NOT`, phrases and prefixes over every kind of operand) give the owners and bit-identical scores of a scan of every document, and `fts.count`'s query as many hits, on the maintained index, on one built over the same texts and on one built over both properties.
- `u_fts_min_grant`: 1, 6, 7, 40 and 300 terms joined by `OR`, alone and before a prefix of 100 terms or a phrase ending in one, over 1,200 nodes, on an index of one property and on one of two, in an account of the smallest statement grant that cannot grow and already holds what a statement keeps beside a search: owners and bit-identical scores of a scan of every document.
- `u_fts_check`: a built index, then a maintained one with a large posting and a document of no token, have no problem, in one call and in a call per record. A posting with another token count, without one of its positions, with a repeated position, a position past the end, a `tf` that is not its number of positions or a cut position, a missing posting, a posting of no document, and each counter one too high are reported, each with its keyspace and both numbers.
- `s_fts_same_32mb`: 20,000 texts written and indexed at 32 MiB and at the default limit give the same rows and scores for one common term, a union, a prefix and a phrase.
- `u_fts_cut_term_collision`: two 500-byte terms with one cut key (hash replaced by a constant) get two ids and their own postings.
- `u_fts_scale_long_posting`: 20,000 nodes share one term, so its posting is longer than a 64 KiB slab: `fts.count` counts them all and `fts.search` returns its limit, and after half the nodes are deleted the count is 10,000.
- `u_fts_scale_many_terms`: a query of 500 terms joined by `OR`, passed as a parameter, over 21 documents finds exactly the 20 that hold one of its terms, through `fts.query` and `fts.count`.
- `u_fts_long_posting`: a large text of 33,000 times the same term spills its positions past the buffer and gives one large posting with every position, then a tombstone on delete.
- `u_fts_large_term_prefix`: a 3,000-byte term has a large dictionary row; the whole word and prefix queries of 2 and 1,000 bytes find its document, and a 1,000-byte prefix that differs in its last byte does not.
- `u_vec_boundary_ties`: 1,000 rows rounding to the boundary distance, exact order opposite to owner order, at `k` = 10 (10 rows) and 100,000 (all).
- `u_vec_tie_stage`: a tie group larger than the heap at `G_MIN` runs in its own stage within 7 slabs, whether the rows filled the sorter or are still in the heap.
- `u_vec_top_one`: top 1 and top 3 by squared L2 over 20,000 rows whose distances all round to 1.0, most of them identical: the exactly nearest row wins, then the identical ones by owner, with no temp space used and no vector read again.
- `u_vec_encode_order`: `memcmp` of encodings equals `vec_key_compare` for 10^6 random keys of each metric and element type in the optimized (asan) build, 10^4 unoptimized; no encoding is a prefix of another. Also, on every pair of generated rows of one query, `vec_key_compare` equals the exact rationals of Python's integers.
- `u_vec_key_round`: squared L2, inner product and L1 distances of the generated rows equal the exact rationals rounded once, `+inf` past `DBL_MAX`.
- `u_vec_elem_widen`: one vector stored as f16, f32, f64 and i8 gives one exact key under every metric.
- `u_vec_large_vector`: vectors of 3,001 `float32` and `float64` elements stored as large values give the same check, keys and rounded distances as inline, as row and as query, under every metric; a NaN past the first read window, a large value of another type and a body shorter than its dimension are refused; temp extents return to their start.
- `u_vec_spec_codec`, `u_vec_entry_codec`: catalog bytes round-trip and refuse L1, a zero dimension, unknown types, pad bytes and other lengths; entries sort as (distance, owner) from `-inf` to `+inf` with `-0.0` before `+0.0`.
- `u_vec_build_check`: a vector index build over nodes with a null, a string and a good vector completes; a NaN, a zero vector under cosine and another dimension each fail it with `CN_ERR_ARGUMENT` naming the node.
- `u_vec_bad_rows`: another dimension, an unknown metric, a NaN, an infinity and a zero vector under cosine are each refused with `CN_ERR_ARGUMENT` before a key is computed, and a string with `CN_ERR_TYPE`.
- `u_vec_cosine_round`: the returned cosine distance equals the correctly rounded rational on 10^5 random pairs. Also, on 1,800 generated pairs (coordinates from subnormal to `DBL_MAX`, equal, scaled, opposite and one-ulp neighbours of the query), it equals the value from Python's exact integers.
- `z_fts_query`: the query parser under memory and time caps, from a checked-in corpus of every operator form.
- `u_api_engine_search_fulltext`: a full-text index created over existing nodes ranks by BM25 and answers `fts.query` and `fts.count`. A new node, a changed text and a deleted node in later statements (each behind an Eager stage) and a removed label keep it exact. A search after a write in the same statement sees the write, and the index answers the same after a reopen. After `DROP INDEX` its name is unknown, and when created again with the porter analyzer it starts from the data.
- `u_api_engine_search_fulltext_shapes`: a relationship index over two properties returns only its type's relationships. An index with the trigram analyzer on a label that has no node yet is created and is kept by the first write.
- `u_api_engine_search_vector`: over nodes with good vectors, a string and no value, `vector.search_approx`, with and without `nprobe`, and `vector.search_exact` give the expected rows. A write of another dimension fails with `CN_ERR_ARGUMENT`. Answers stay right after a write, a delete, an update and a reopen. A query of another dimension fails. `vector.search_exact` over a row of another dimension, with an unknown metric, or with a zero query under cosine fails saying why. A creation over a vector that the index refuses fails and leaves no index. After the drop, the name is unknown.
- `u_api_engine_search_approx`: with `nprobe: 10000`, `vector.search_approx` equals the exact search over 3,000 nodes, also after writes, deletes, updates and a reopen. An index created empty grows from its first vector. 2,001 identical vectors and one other answer with the other, then the identical ones 1 and 2. An approximate index without a similarity function, `nprobe: 0`, the option `lists` and a search of a dropped index fail with `CN_ERR_ARGUMENT`.
- `u_api_engine_search_refusals`: each of these is refused and leaves the catalog as it was: a used name, a missing or zero `vector.dimensions`, an unknown similarity function, setting, option key or analyzer, a trigram setting on words, a diacritics level of 3, a vector index on two properties, the wrong property form, `OPTIONS` on a value index, a variable in `OPTIONS` and a declaration inside an explicit transaction. `DROP INDEX` of an unknown name fails unless `IF EXISTS` is given. A setting from a parameter is read when the command runs. Tokenizer options of 900 bytes are accepted and the index answers a query, while ones of 2,000 bytes are refused.
- `u_api_engine_search_explain`: `EXPLAIN` and `PROFILE` of `vector.search_approx` end the ProcedureCall row with `approximate index near, nprobe 32`, with `nprobe 5` from a literal options map, and with the index named by a bound parameter; over a plain index the detail is `exact scan, index flat`; an unknown index leaves it null and `EXPLAIN` still answers.
- `u_api_engine_search_in_transaction`: in an explicit transaction, `fts.search` and `vector.search_approx` see the transaction's new nodes and changed text, and after a rollback neither; committed vectors of f16, i8 and f64 in one index rank by squared L2, `vector.search_exact` by L1 and inner product; a `WHERE` after `YIELD` filters the cut, so a top 1 whose hit fails it is empty for `fts.search`, `fts.query` and `vector.search_exact`; `EXPLAIN` of a search and of a write behind an Eager stage gives their rows.
- `u_api_engine_search_loads`: full-text indexes over nodes and relationships answer for rows loaded by `COPY`, in one transaction and in batches of one row, for text set afterwards and after a reopen; an algorithm job that writes its output over an indexed text removes the old text from the index.
- `u_api_engine_search_list`: `db.indexes` lists a value index, a full-text relationship index and a vector index, with element, label, properties and settings, the same after a reopen, and no constraint; a dropped index leaves the list.
- `u_api_engine_search_list_options`: for each analyzer, and each metric with and without `vector.approximate`, an index created from the settings that `db.indexes` prints lists the same settings.
- `u_vec_recall_after_churn`: an approximate index over 2,000 nodes that are deleted, inserted again, rolled back and reopened gives the exact search's rows with every list probed, and none when it is empty.

## Lessons applied

22 (visibility and filters before the top-`k` cut), 35 (version every index and tokenizer).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X23 block-max skipping, with per-subtree maxima added to the posting trees | Add it only if results are identical and one important query is at least 20% faster at p95 with none more than 5% slower | Exact evaluation without skipping |
| X23 update cost: single-document commits from 1 and 8 writers | Change the posting layout if writes exceed 10 times the size of new postings | Postings in the shared delta |
| X24 approximate index: IVF against an AiSAQ-style graph | Replace IVF by the graph only if the graph's p95 is better by 2x at the same recall within the limit | IVF |
| X24 rebalancing in a background task | Move the splits and merges out of the writing transaction if concurrent writers into one leaf conflict on them in a write benchmark | In the writing transaction's flush |
| X24 cosine RaBitQ bound | Offer it in the approximate index only with a derivation and a recall test | Exact scan for cosine |
| X24 SIMD kernels | Add AVX2 or NEON kernels if a full query is 20% faster with the same top `k` | Portable C |
