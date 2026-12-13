/* Layer 14: full-text indexes: tokenizers, maintenance, flush, builds and queries. Engine workers. */
#ifndef CN_FTS_H
#define CN_FTS_H

#include "base.h"
#include "sort.h"
#include "store.h"
#include "val.h"

struct txn;
struct exec_ctx;
struct exec_funcs;
struct exec_proc_sink;
struct func_column;
struct cat_index;
struct sch_wait_desc;

enum : uint32_t {
    FTS_TOK_BYTES = 512,
    FTS_QUERY_BYTES = 8192,
    FTS_BUILD_BYTES = 4096,
    FTS_ENTRY_BYTES = 24, /* top k: score key 8, owner 8, document 8 */
    FTS_SPEC_MAX = 4096,  /* encoded tokenizer options in the catalog */
    FTS_TOPK_ENTRY_MAX = 64,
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

/* Catalog bytes of an index's options after its tokenizer and format versions: one validator for both. CN_ERR_ARGUMENT
 * for an unknown kind or option; decoding another version is CN_ERR_INDEX_VERSION. */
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

/* One term's BM25 weight, in the binary64 order of 18-search.md, with the correctly rounded ln. Pure. */
double fts_bm25(uint64_t n_docs, uint64_t total_tokens, uint64_t doc_freq, uint64_t term_freq, uint64_t doc_tokens);

/* Queries: documents in id order with their scores. */
struct fts_query {
    alignas(8) uint8_t state[FTS_QUERY_BYTES];
};
struct fts_hit {
    uint64_t doc;
    uint64_t owner; /* node id or rel_id */
    double score;   /* rounded once */
    struct store_owner element;
};
/* plain: text is tokenized as fts.search does; else parsed as an fts.query expression, errors with positions in e. */
cn_status fts_query_open(struct fts_query *query, struct exec_ctx *exec, const struct cat_index *index,
                         const val_ref *text, bool plain, struct base_error *err);
/* Compile and merge turns; ready when fts_query_next may be called. */
cn_status fts_query_step(struct fts_query *query, struct sch_wait_desc *wait, bool *ready);
cn_status fts_query_next(struct fts_query *query, struct sch_wait_desc *wait, struct fts_hit *out); /* CN_EOF */
void fts_query_close(struct fts_query *query);

/* Top limit entries by memcmp of their first key_len bytes, each followed by payload_len bytes. Entries whose first
 * group_len bytes equal the limit-th entry's are all kept, so a caller can order that group further. A 2-slab heap,
 * then a 4-slab sorter in its place once the heap is full. */
struct fts_topk {
    void *work;
};
cn_status fts_topk_open(struct fts_topk *topk, struct run_ctx *run, uint64_t limit, uint32_t key_len,
                        uint32_t group_len, uint32_t payload_len);
cn_status fts_topk_add(struct fts_topk *topk, const uint8_t *entry);
/* The first call ends the input; *entry is valid until the next call; CN_EOF after the boundary group. */
cn_status fts_topk_next(struct fts_topk *topk, const uint8_t **entry);
/* Frees the sorter's memory between calls of next, as a stage of the caller's own runs; nothing in heap mode. */
cn_status fts_topk_park(struct fts_topk *topk);
cn_status fts_topk_unpark(struct fts_topk *topk);
/* Safe after a failed open. */
void fts_topk_close(struct fts_topk *topk);

/* Builds over existing data, after the index gate of 07-mvcc.md is in place; READY is committed by the caller. */
struct fts_build {
    alignas(8) uint8_t state[FTS_BUILD_BYTES];
};
/* Needs the statement state (store_stmt_open); index is borrowed until the close. done: the trees are published, and
 * the caller commits READY, then closes: the published references live in the build until then. After an error the
 * caller closes before the statement ends, since the close gives back the trees still being built. */
cn_status fts_build_open(struct fts_build *build, struct exec_ctx *exec, const struct cat_index *index);
cn_status fts_build_step(struct fts_build *build, struct sch_wait_desc *wait, bool *done);
void fts_build_close(struct fts_build *build); /* frees every slab and stream; the staging owner is reclaimed by txn */

/* The elements an index covers at the transaction's view: nodes in KS_LABEL order, relationships by source from
 * KS_RTYPE and KS_OUT. Two iterators, one slab each of ctx's account; ctx is borrowed until the close. */
enum : uint32_t { FTS_SCAN_KEY_MAX = 2 + 3 * 8 };
struct fts_owners {
    struct store_iter outer, inner;
    struct txn *txn;
    const struct run_ctx *ctx;
    const struct store_rows *rows, *inner_rows;
    uint64_t graph, type, src;
    uint32_t row, inner_row;
    bool rels, outer_open, inner_open, have_src;
};
cn_status fts_owners_open(struct fts_owners *walk, struct txn *txn, const struct run_ctx *ctx,
                          const struct cat_index *index);
cn_status fts_owners_next(struct fts_owners *walk, struct store_owner *out); /* CN_EOF */
void fts_owners_close(struct fts_owners *walk);

/* Registers the fts.* procedures in funcs, and the store_index_ops table (prepare, on_change, flush_step, stmt_drop)
 * and exec's CREATE FULLTEXT INDEX part once per process; before the workers start. */
cn_status fts_register(struct exec_funcs *funcs);

/* The OPTIONS map of CREATE FULLTEXT INDEX and CREATE VECTOR INDEX, {indexConfig: {name: value, ...}}: fn is called
 * once per entry of indexConfig, name borrowed for the call. Null options call nothing; another shape, or another key
 * than indexConfig, is CN_ERR_ARGUMENT in ctx's error. */
typedef cn_status fts_option_fn(void *arg, cn_slice name, const val_ref *value);
cn_status fts_options_read(struct exec_ctx *ctx, const val_ref *options, fts_option_fn *fn, void *arg);
/* CN_ERR_ARGUMENT with message, naming name when it is not empty. */
cn_status fts_option_error(struct exec_ctx *ctx, cn_slice name, const char *message);
/* name equals word, ASCII letters in any case; word is lower case. */
bool fts_option_is(cn_slice name, const char *word);
extern const struct exec_index_kind fts_index_kind;

/* The search procedures' shared pieces. The index of kind cat_kind (CAT_FT_INDEX, CAT_VEC_INDEX) a name argument
 * names, its spec borrowing entry; CN_ERR_ARGUMENT naming it when there is none. */
cn_status fts_index_find(struct exec_ctx *ctx, uint8_t cat_kind, const val_ref *name, struct cat_entry *entry,
                         struct cat_index *out);
/* One reading table procedure for CALL, argument types arg_types[0..argc_max), flags FUNC_* of struct func_entry. */
cn_status fts_proc_register(struct exec_funcs *funcs, const char *name,
                            cn_status (*call)(struct exec_ctx *, const val_ref *, uint32_t, struct exec_proc_sink *),
                            const struct func_column *outputs, uint16_t n_outputs, const uint32_t *arg_types,
                            uint16_t argc_min, uint16_t argc_max, uint8_t flags);

#endif
