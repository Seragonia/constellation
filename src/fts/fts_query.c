/* fts.search and fts.query: the expression is compiled into a postfix program that runs on a temp stream, and each
 * operator produces a new stream from the temp streams of its operands, so a query of any length is run in a fixed
 * number of slabs. Streams are documents (doc, weight) in doc order, a document once for each weight its score sums,
 * position (doc, position) and span (doc, low, high). A union of a few terms has no stream: it is read from their
 * postings, document by document. */
#include "fts_internal.h"

#include "exec.h"
#include "pc.h"
#include "sort.h"
#include "store.h"

enum : uint32_t {
    DOC_REC = 16,
    HIT_REC = DOC_REC + sizeof(struct fts_hit), /* the owner in place of the document, and the first hit it has */
    POS_REC = 16,
    SPAN_REC = 24,
    COPY_BYTES = 4096,
    SORT_KEY = 17,  /* doc, kind, position */
    OPEN_TERMS = 6, /* the most terms one union reads, an iterator each */
    TOPK_SLABS = 4, /* what a ready query leaves to the caller's top k */
};
enum : uint8_t { OP_WORD = 1, OP_PHRASE, OP_NEAR_BEGIN, OP_NEAR_END, OP_ALL, OP_AND, OP_OR, OP_NOT };
enum : uint8_t { PHASE_COMPILE, PHASE_EVAL, PHASE_OWNERS, PHASE_READY };
enum : uint8_t { SORT_DOC = 0, SORT_POS = 1 };
enum : uint8_t { IN_STREAM, IN_TERMS, IN_SORTER };

/* An operand on the stack: where its documents are, and inside NEAR its phrase's start positions. */
struct entry {
    uint8_t docs[TMP_SAVED_BYTES];
    uint8_t starts[TMP_SAVED_BYTES];
    uint64_t terms[OPEN_TERMS]; /* IN_TERMS: the terms it unites */
    uint64_t len;
    uint32_t n_terms;
    uint8_t in; /* IN_STREAM: docs; IN_SORTER: the OR sorter, which takes more until it is read */
    bool has_starts;
    uint8_t pad[2];
};

struct reader {
    struct tmp_stream stream;
    struct tmp_reader reader;
    uint32_t size;
    uint8_t in;
    bool open, eof;
    uint8_t rec[HIT_REC];
};

/* One term of a union: its postings in document order, and the one it is at. The first is in the query's own slab, so
 * a union of one term takes no slab but its iterator's. */
struct term_walk {
    struct store_iter iter;
    const struct store_rows *rows;
    uint64_t doc;
    double idf, weight;
    uint32_t row;
    bool eof;
};
struct union_walk {
    struct term_walk term[OPEN_TERMS - 1];
};
static_assert(sizeof(struct union_walk) <= MEM_SLAB_BYTES);

struct qwork {
    struct run_ctx run;
    mem_slab slab;
    struct txn *txn;
    struct cat_index index;
    struct fts_tok tok;
    uint64_t n_docs, total_tokens;
    uint32_t extra;      /* the slabs it may take past the least it runs in */
    uint32_t open_terms; /* the terms a union of this query reads at once: at most OPEN_TERMS */
    uint8_t phase;
    bool plain, counting, in_near, tok_open, parser_stack_open, stack_open, prog_open;
    /* compile */
    val_ref text;
    struct val_reader text_reader;
    struct fts_expr parser;
    struct pc_stack parser_stack;
    struct base_error *err;
    uint64_t words, phrase_first, plain_terms, prog_len, prog_at;
    /* the program and the evaluation */
    struct tmp_stream prog;
    struct pc_stack stack;
    struct reader in[2];
    struct tmp_stream out;
    struct tmp_stream docs_out, pos_out; /* a leaf's two streams */
    struct sorter sorter, or_sorter;
    uint32_t n_walk; /* the terms of the union being read, those past the first in walk */
    mem_slab walk;
    bool or_open, or_parked, ids_open, point_open;
    uint64_t seq;
    struct store_iter terms, point;
    struct term_walk first;
    struct reader result;
    struct fts_hit owner; /* the document the owner grouping is at */
    /* a leaf: the terms of its word, those past the first OPEN_TERMS on the stack */
    uint64_t n_ids, first_ids[OPEN_TERMS];
    struct pc_stack ids;
    uint8_t key[FMT_KEY_CUT_PREFIX + 64], key_high[FMT_KEY_CUT_PREFIX + 64];
    uint8_t word[FMT_INLINE_VALUE_MAX];
    struct val_builder word_builder;
    uint8_t copy[COPY_BYTES];
};
static_assert(sizeof(struct qwork) <= MEM_SLAB_BYTES);

struct qstate {
    struct qwork *work;
};
static_assert(sizeof(struct qstate) <= sizeof(struct fts_query));

static struct qwork *work_of(struct fts_query *query)
{
    return ((struct qstate *)(void *)query->state)->work;
}

/* ---- slabs ---- */

/* What a sorter's area takes of extra: the rest is the iterators of a union read into it. */
static uint32_t or_share(const struct qwork *work)
{
    return work->extra > OPEN_TERMS ? work->extra - OPEN_TERMS : 0;
}

/* The slabs left to a step beside its call's, the search's, the query's own, the program's window and the OR sorter. */
static uint32_t slabs_left(const struct qwork *work)
{
    const uint32_t held =
        (work->prog_open ? 1u : 0u) + (work->or_open && !work->or_parked ? SORT_SLABS_MIN + or_share(work) : 0);
    return FTS_SEARCH_SLABS - 3 + work->extra - held;
}

/* Room for a step of n slabs that reads no program: the OR sorter waits in its park image where both do not fit. *spare
 * is what is left past n. */
static cn_status make_room(struct qwork *work, uint32_t n, uint32_t *spare)
{
    uint32_t left = slabs_left(work);
    if (left < n && work->prog_open) {
        // The next read of the program takes its window again.
        uint8_t saved[TMP_SAVED_BYTES];
        tmp_stream_save(&work->prog, saved);
        CN_TRY(tmp_stream_load(&work->run, saved, &work->prog));
        left++;
    }
    if (left < n && work->or_open && !work->or_parked) {
        CN_TRY(sort_park(&work->or_sorter));
        work->or_parked = true;
        left += SORT_SLABS_MIN + or_share(work);
    }
    CN_ASSERT(left >= n);
    if (spare != nullptr) *spare = left - n;
    return CN_OK;
}

static cn_status or_resume(struct qwork *work)
{
    if (!work->or_parked) return CN_OK;
    CN_TRY(sort_unpark(&work->or_sorter, SORT_SLABS_MIN));
    work->or_parked = false;
    return CN_OK;
}

/* ---- streams ---- */

static cn_status stream_put(struct tmp_stream *stream, const void *bytes, size_t len)
{
    return tmp_stream_append(stream, (cn_slice){bytes, len});
}

static cn_status stream_begin(struct qwork *work, struct tmp_stream *stream)
{
    return tmp_stream_create(&work->run, TMP_FORWARD, stream);
}

/* Seals stream into its saved form; the stream is then empty. */
static cn_status stream_save(struct tmp_stream *stream, uint8_t saved[TMP_SAVED_BYTES])
{
    cn_status status = tmp_stream_seal(stream);
    if (status != CN_OK) {
        tmp_stream_drop(stream);
        return status;
    }
    tmp_stream_save(stream, saved);
    return CN_OK;
}

static void saved_drop(struct qwork *work, const uint8_t saved[TMP_SAVED_BYTES])
{
    struct tmp_stream stream;
    if (tmp_stream_load(&work->run, saved, &stream) == CN_OK) tmp_stream_drop(&stream);
}

static cn_status put_doc(struct tmp_stream *out, uint64_t doc, double weight)
{
    uint8_t rec[DOC_REC];
    base_put_be64(rec, doc);
    memcpy(rec + 8, &weight, sizeof weight);
    return stream_put(out, rec, sizeof rec);
}

static struct term_walk *walk_term(struct qwork *work, uint32_t i)
{
    return i == 0 ? &work->first : &((struct union_walk *)work->walk.ptr)->term[i - 1];
}

static cn_status union_next(struct qwork *work, struct reader *input);

static cn_status reader_next(struct qwork *work, struct reader *input)
{
    if (input->in == IN_TERMS) return union_next(work, input);
    if (input->in == IN_SORTER) {
        cn_slice key, payload;
        const cn_status status = sort_next(&work->or_sorter, &key, &payload);
        input->eof = status == CN_EOF;
        if (status != CN_OK) return input->eof ? CN_OK : status;
        if (key.len != 8 || payload.len != input->size - 8) return CN_ERR_CORRUPT_TEMP;
        memcpy(input->rec, key.ptr, 8);
        memcpy(input->rec + 8, payload.ptr, payload.len);
        return CN_OK;
    }
    uint32_t have = 0;
    while (have < input->size) {
        uint32_t got = 0;
        cn_status status = tmp_stream_read(&input->reader, input->rec + have, input->size - have, &got);
        if (status == CN_EOF && have == 0) {
            input->eof = true;
            return CN_OK;
        }
        if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        have += got;
    }
    return CN_OK;
}

/* The saved stream goes with the reader, or here on a failure. */
static cn_status reader_open(struct qwork *work, struct reader *input, const uint8_t saved[TMP_SAVED_BYTES],
                             uint32_t size)
{
    *input = (struct reader){.size = size};
    CN_TRY(tmp_stream_load(&work->run, saved, &input->stream));
    cn_status status = tmp_reader_open(&input->stream, &input->reader);
    if (status != CN_OK) {
        tmp_stream_drop(&input->stream);
        return status;
    }
    input->open = true;
    return reader_next(work, input);
}

/* Reads the finished OR sorter, which the reader then closes. */
static cn_status sorter_read(struct qwork *work, struct reader *input, uint32_t size)
{
    *input = (struct reader){.size = size, .in = IN_SORTER, .open = true};
    return reader_next(work, input);
}

static void reader_close(struct qwork *work, struct reader *input)
{
    if (!input->open) return;
    if (input->in == IN_SORTER) {
        sort_close(&work->or_sorter);
        work->or_open = false;
    } else if (input->in == IN_TERMS) {
        for (uint32_t i = 0; i < work->n_walk; i++) store_iter_close(&walk_term(work, i)->iter);
        work->n_walk = 0;
        if (work->walk.ptr != nullptr) mem_slab_put(work->run.runtime, work->run.account, work->walk);
        work->walk = (mem_slab){0};
    } else {
        tmp_reader_close(&input->reader);
        tmp_stream_drop(&input->stream);
    }
    input->open = false;
}

/* ---- operators over two streams: in[0] and in[1] are open, out is begun ---- */

enum : uint8_t { MERGE_AND, MERGE_OR, MERGE_NOT, MERGE_SEMI };

/* The records of doc, passed on or dropped. */
static cn_status doc_take(struct qwork *work, struct reader *input, uint64_t doc, bool keep)
{
    while (!input->eof && base_be64(input->rec) == doc) {
        if (keep) CN_TRY(stream_put(&work->out, input->rec, DOC_REC));
        CN_TRY(reader_next(work, input));
    }
    return CN_OK;
}

/* Documents: AND and OR pass on the weights of both sides, NOT the left's, SEMI the left's for the documents that the
 * right (any record whose first 8 bytes is a doc) holds. */
static cn_status merge_docs(struct qwork *work, uint8_t how)
{
    struct reader *left = &work->in[0], *right = &work->in[1];
    while (!left->eof || (how == MERGE_OR && !right->eof)) {
        if (right->eof && (how == MERGE_AND || how == MERGE_SEMI)) return CN_OK;
        const uint64_t lhs = left->eof ? UINT64_MAX : base_be64(left->rec),
                       rhs = right->eof ? UINT64_MAX : base_be64(right->rec);
        const uint64_t doc = lhs < rhs ? lhs : rhs;
        const bool both = lhs == rhs;
        CN_TRY(doc_take(work, left, doc, how == MERGE_OR || (how == MERGE_NOT) != both));
        CN_TRY(doc_take(work, right, doc, how == MERGE_OR || (how == MERGE_AND && both)));
    }
    return CN_OK;
}

/* Phrase starts: a left start in a doc is kept when the right stream holds, in the same doc, the position that is gap
 * further on. */
static cn_status merge_phrase(struct qwork *work, uint64_t gap)
{
    struct reader *left = &work->in[0], *right = &work->in[1];
    while (!left->eof && !right->eof) {
        uint64_t lhs = base_be64(left->rec), rhs = base_be64(right->rec);
        uint64_t start = base_be64(left->rec + 8), pos = base_be64(right->rec + 8);
        if (lhs < rhs || (lhs == rhs && start + gap < pos)) {
            CN_TRY(reader_next(work, left));
        } else if (lhs > rhs || start + gap > pos) {
            CN_TRY(reader_next(work, right));
        } else {
            CN_TRY(stream_put(&work->out, left->rec, POS_REC));
            CN_TRY(reader_next(work, left));
        }
    }
    return CN_OK;
}

/* The next merged span of a start stream widened by width: spans [p, p + width] are joined while they overlap. */
static cn_status span_next(struct qwork *work, struct reader *input, uint64_t width, uint64_t span[3], bool *eof)
{
    *eof = input->eof;
    if (input->eof) return CN_OK;
    span[0] = base_be64(input->rec);
    span[1] = base_be64(input->rec + 8);
    span[2] = span[1] > UINT64_MAX - width ? UINT64_MAX : span[1] + width;
    CN_TRY(reader_next(work, input));
    while (!input->eof && base_be64(input->rec) == span[0] && base_be64(input->rec + 8) <= span[2]) {
        uint64_t pos = base_be64(input->rec + 8);
        uint64_t high = pos > UINT64_MAX - width ? UINT64_MAX : pos + width;
        if (high > span[2]) span[2] = high;
        CN_TRY(reader_next(work, input));
    }
    return CN_OK;
}

static cn_status span_read(struct qwork *work, struct reader *input, uint64_t span[3], bool *eof)
{
    *eof = input->eof;
    if (input->eof) return CN_OK;
    for (uint32_t i = 0; i < 3; i++) span[i] = base_be64(input->rec + 8 * (size_t)i);
    return reader_next(work, input);
}

/* NEAR: in[0] holds spans (or, when first is set, starts widened by width0), and in[1] holds starts widened by width1.
 * out gets the intersections, where some position M is within reach of an instance of every phrase so far. */
static cn_status merge_near(struct qwork *work, bool first, uint64_t width0, uint64_t width1)
{
    uint64_t lhs[3], rhs[3];
    bool lhs_end = false, rhs_end = false;
    struct reader *left = &work->in[0];
    CN_TRY(first ? span_next(work, left, width0, lhs, &lhs_end) : span_read(work, left, lhs, &lhs_end));
    CN_TRY(span_next(work, &work->in[1], width1, rhs, &rhs_end));
    while (!lhs_end && !rhs_end) {
        if (lhs[0] == rhs[0] && lhs[1] <= rhs[2] && rhs[1] <= lhs[2]) {
            uint8_t rec[SPAN_REC];
            base_put_be64(rec, lhs[0]);
            base_put_be64(rec + 8, lhs[1] > rhs[1] ? lhs[1] : rhs[1]);
            base_put_be64(rec + 16, lhs[2] < rhs[2] ? lhs[2] : rhs[2]);
            CN_TRY(stream_put(&work->out, rec, sizeof rec));
        }
        if (lhs[0] < rhs[0] || (lhs[0] == rhs[0] && lhs[2] < rhs[2]))
            CN_TRY(first ? span_next(work, left, width0, lhs, &lhs_end) : span_read(work, left, lhs, &lhs_end));
        else
            CN_TRY(span_next(work, &work->in[1], width1, rhs, &rhs_end));
    }
    return CN_OK;
}

/* Runs one two-input operator: loads both saved streams, writes out and saves it to result, then drops the inputs. */
typedef cn_status merge_fn(struct qwork *work, const uint64_t args[3]);

static cn_status run_merge(struct qwork *work, const uint8_t *left, uint32_t left_size, const uint8_t *right,
                           uint32_t right_size, merge_fn *merge, const uint64_t args[3],
                           uint8_t result[TMP_SAVED_BYTES])
{
    cn_status status = make_room(work, 3, nullptr);
    if (status == CN_OK)
        status = reader_open(work, &work->in[0], left, left_size);
    else
        saved_drop(work, left);
    if (status == CN_OK)
        status = reader_open(work, &work->in[1], right, right_size);
    else
        saved_drop(work, right);
    if (status == CN_OK) status = stream_begin(work, &work->out);
    if (status == CN_OK) {
        status = merge(work, args);
        if (status == CN_OK)
            status = stream_save(&work->out, result);
        else
            tmp_stream_drop(&work->out);
    }
    reader_close(work, &work->in[0]);
    reader_close(work, &work->in[1]);
    return status;
}

static cn_status do_docs(struct qwork *work, const uint64_t args[3])
{
    return merge_docs(work, (uint8_t)args[0]);
}

static cn_status do_phrase(struct qwork *work, const uint64_t args[3])
{
    return merge_phrase(work, args[0]);
}

static cn_status do_near(struct qwork *work, const uint64_t args[3])
{
    return merge_near(work, args[0] != 0, args[1], args[2]);
}

/* ---- leaves ---- */

/* Reads bytes [off, off + len) of the word at word_at in the program. */
static cn_status word_read(struct qwork *work, uint64_t word_at, uint64_t off, uint8_t *dst, uint32_t len)
{
    return tmp_stream_read_exact(&work->prog, word_at + off, dst, len);
}

/* Whether a dictionary term begins with the word. */
static cn_status term_matches(struct qwork *work, struct val_reader *reader, uint64_t word_at, uint64_t word_len,
                              bool *match)
{
    *match = false;
    uint64_t off = 0;
    for (;;) {
        uint32_t got = 0, half = COPY_BYTES / 2;
        cn_status status = val_reader_read(reader, work->copy, half, &got);
        if (status == CN_EOF) {
            *match = off >= word_len;
            return CN_OK;
        }
        CN_TRY(status);
        uint32_t want = off >= word_len ? 0 : (uint32_t)(word_len - off < got ? word_len - off : got);
        CN_TRY(word_read(work, word_at, off, work->copy + half, want));
        if (memcmp(work->copy, work->copy + half, want) != 0) return CN_OK;
        off += got;
        if (off >= word_len) {
            *match = true;
            return CN_OK;
        }
    }
}

static cn_status read_exact(struct val_reader *reader, uint8_t *dst, uint32_t len)
{
    uint32_t got = 0;
    CN_TRY(val_reader_read(reader, dst, len, &got));
    return got == len ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

/* A large cut row holds a bytes value: the id, then the encoding of the term. The reader is left at the text of the
 * term. */
static cn_status large_term(struct qwork *work, const struct store_row *row, uint64_t *id, struct val_reader *reader)
{
    lob_loc loc;
    CN_TRY(store_row_lob(work->txn, row->value, &loc));
    if (loc.lob.inner_tag != FMT_TAG_BYTES) return CN_ERR_CORRUPT_PAGE;
    val_ref body = {.tag = FMT_TAG_LOB_REF};
    memcpy(body.u.raw, &loc, sizeof loc);
    CN_TRY(val_reader_open(reader, &body, &work->run));
    uint8_t head[8 + 1 + 10];
    CN_TRY(read_exact(reader, head, 9));
    uint32_t len = 9;
    // The LEB128 length ends at the first byte below 0x80.
    for (bool more = true; more; len++) {
        if (len == sizeof head) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(read_exact(reader, head + len, 1));
        more = head[len] >= 0x80;
    }
    base_cursor cur = {head, head + len};
    uint64_t text_len = 0;
    if (!base_rd_u64le(&cur, id) || *cur.p++ != FMT_TAG_STRING || !base_rd_leb128(&cur, &text_len))
        return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

/* Keeps the first cap bytes of a key and counts the rest; a prefix needs at most the 400 bytes of a cut key. */
struct key_sink {
    struct val_sink sink;
    uint8_t *dst;
    uint64_t len;
    uint32_t cap;
};

static cn_status key_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct key_sink *key = (struct key_sink *)(void *)sink;
    if (key->len < key->cap) memcpy(key->dst + key->len, bytes, key->cap - key->len < n ? key->cap - key->len : n);
    key->len += n;
    return CN_OK;
}

/* The word as a value: inline or, when it is longer than the buffer, a temp large value built from the program, which
 * the caller drops. */
static cn_status word_value(struct qwork *work, uint64_t word_at, uint64_t word_len, val_ref *out)
{
    if (word_len <= sizeof work->word) {
        CN_TRY(word_read(work, word_at, 0, work->word, (uint32_t)word_len));
        *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = {work->word, word_len}};
        return CN_OK;
    }
    cn_status status = val_builder_init(&work->word_builder, &work->run, FMT_TAG_STRING);
    for (uint64_t off = 0; status == CN_OK && off < word_len; off += sizeof work->word) {
        const uint32_t take = word_len - off < sizeof work->word ? (uint32_t)(word_len - off) : sizeof work->word;
        status = word_read(work, word_at, off, work->word, take);
        if (status == CN_OK) status = val_builder_append(&work->word_builder, (cn_slice){work->word, take});
    }
    if (status == CN_OK) status = val_builder_finish(&work->word_builder, out);
    val_builder_close(&work->word_builder);
    return status;
}

static void ids_drop(struct qwork *work)
{
    if (work->ids_open) pc_stack_close(&work->ids);
    work->ids_open = false;
    work->n_ids = 0;
}

static cn_status id_put(struct qwork *work, uint64_t id)
{
    if (work->n_ids < OPEN_TERMS) {
        work->first_ids[work->n_ids++] = id;
        return CN_OK;
    }
    if (!work->ids_open) CN_TRY(pc_stack_open(&work->ids, &work->run, sizeof id));
    work->ids_open = true;
    work->n_ids++;
    return pc_stack_push(&work->ids, &id);
}

static cn_status term_ids_of(struct qwork *work, const val_ref *word, uint64_t word_at, uint64_t word_len, bool prefix)
{
    uint64_t id = 0;
    if (!prefix) {
        bool found = false;
        CN_TRY(store_ft_term_find(work->txn, work->index.graph, work->index.key_index, word, &found, &id));
        return found ? id_put(work, id) : CN_OK;
    }
    // The key component of a prefix, without its 0x00 0x00 end, begins the component of every longer term, whether or
    // not that one is cut at 400 bytes.
    const uint32_t head = (uint32_t)fts_key_prefix(work->key, FMT_KS_FT_TERM, &work->index).len;
    struct key_sink sink = {{key_write}, work->key + head, 0, (uint32_t)(sizeof work->key - head)};
    CN_TRY(val_key(word, VAL_CMP_CYPHER, work->run.pool, &sink.sink));
    if (sink.len < 2) return CN_ERR_INTERNAL;
    const uint32_t len = sink.len - 2 > FMT_KEY_CUT_PREFIX ? FMT_KEY_CUT_PREFIX : (uint32_t)(sink.len - 2);
    memcpy(work->key_high, work->key, head + len);
    memset(work->key_high + head + len, 0xFF, 24);
    CN_TRY(store_iter_open(&work->terms, work->txn, &work->run, FMT_KS_FT_TERM, work->index.graph,
                           work->index.key_index, (cn_slice){work->key, head + len},
                           (cn_slice){work->key_high, head + len + 24}, nullptr));
    cn_status status = CN_OK;
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->terms, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            const struct store_row *row = &rows->row[i];
            base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
            const size_t part = row->key.len - head;
            const bool cut = part > FMT_KEY_CUT_PREFIX && row->key.ptr[head + FMT_KEY_CUT_PREFIX] == 0xFF;
            val_ref term;
            struct val_reader reader;
            bool match = !cut;
            if (row->value_is_lob) {
                status = cut ? large_term(work, row, &id, &reader) : CN_ERR_CORRUPT_PAGE;
            } else if (!base_rd_u64le(&cur, &id) || (cut && !val_decode(&cur, &term))) {
                status = CN_ERR_CORRUPT_PAGE;
            } else if (cut) {
                status = val_reader_open(&reader, &term, &work->run);
            }
            if (status == CN_OK && cut) status = term_matches(work, &reader, word_at, word_len, &match);
            if (status == CN_OK && match) status = id_put(work, id);
        }
    }
    store_iter_close(&work->terms);
    return status == CN_EOF ? CN_OK : status;
}

/* The ids of the terms that this word names: n_ids, first_ids and the stack. */
static cn_status term_ids(struct qwork *work, uint64_t word_at, uint64_t word_len, bool prefix)
{
    ids_drop(work);
    val_ref word;
    CN_TRY(word_value(work, word_at, word_len, &word));
    const cn_status status = term_ids_of(work, &word, word_at, word_len, prefix);
    if (word.tag == FMT_TAG_LOB_REF) lob_drop_temp(&work->run, (const lob_loc *)(const void *)word.u.raw);
    return status;
}

/* The positions of a posting body, inline or large, read one at a time. */
struct positions {
    base_cursor cur;
    struct val_reader reader;
    bool large, first;
    uint64_t last, left;
};

static cn_status positions_refill(struct qwork *work, struct positions *pos)
{
    size_t keep = base_cursor_remaining(&pos->cur);
    memmove(work->copy, pos->cur.p, keep);
    uint32_t got = 0;
    cn_status status = val_reader_read(&pos->reader, work->copy + keep, (uint32_t)(COPY_BYTES - keep), &got);
    if (status != CN_OK && status != CN_EOF) return status;
    pos->cur = (base_cursor){work->copy, work->copy + keep + got};
    return CN_OK;
}

static cn_status positions_next(struct qwork *work, struct positions *pos, uint64_t *out)
{
    uint64_t delta = 0;
    base_cursor save = pos->cur;
    if (!base_rd_leb128(&pos->cur, &delta)) {
        if (!pos->large) return CN_ERR_CORRUPT_PAGE;
        pos->cur = save;
        CN_TRY(positions_refill(work, pos));
        if (!base_rd_leb128(&pos->cur, &delta)) return CN_ERR_CORRUPT_PAGE;
    }
    pos->last = pos->first ? delta : pos->last + delta;
    pos->first = false;
    pos->left--;
    *out = pos->last;
    return CN_OK;
}

/* Opens one posting row: its tf and a reader at its positions. */
static cn_status posting_open(struct qwork *work, const struct store_row *row, struct fmt_posting_head *head,
                              struct positions *pos)
{
    base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
    val_ref body = {0};
    pos->large = false;
    pos->first = true;
    pos->last = 0;
    if (!row->value_is_lob) {
        if (!val_decode(&cur, &body) || body.tag != FMT_TAG_BYTES) return CN_ERR_CORRUPT_PAGE;
        pos->cur = (base_cursor){body.u.s.ptr, body.u.s.ptr + body.u.s.len};
    } else {
        lob_loc loc;
        CN_TRY(store_row_lob(work->txn, row->value, &loc));
        if (loc.lob.inner_tag != FMT_TAG_BYTES) return CN_ERR_CORRUPT_PAGE;
        body.tag = FMT_TAG_LOB_REF;
        memcpy(body.u.raw, &loc, sizeof loc);
        CN_TRY(val_reader_open(&pos->reader, &body, &work->run));
        pos->large = true;
        pos->cur = (base_cursor){work->copy, work->copy};
        CN_TRY(positions_refill(work, pos));
    }
    if (!fmt_posting_head_decode(&pos->cur, head)) return CN_ERR_CORRUPT_PAGE;
    pos->left = head->tf;
    return CN_OK;
}

/* The iterator of one term's postings, and the term's idf. */
static cn_status postings_open(struct qwork *work, uint64_t term_id, struct store_iter *iter, double *idf)
{
    uint8_t low[FTS_KEY_MAX], high[FTS_KEY_MAX + 9];
    cn_slice start = fts_key_post(low, &work->index, term_id, 0);
    memcpy(high, low, start.len - 8);
    memset(high + start.len - 8, 0xFF, 9);
    *idf = 0;
    if (!work->counting) {
        uint64_t doc_freq = 0;
        CN_TRY(fts_stat_read(&work->point, work->txn, &work->run, &work->index, FMT_FT_STAT_DF, term_id, &doc_freq));
        *idf = fts_bm25_idf(work->n_docs, doc_freq);
    }
    return store_iter_open(iter, work->txn, &work->run, FMT_KS_FT_POST, work->index.graph, work->index.key_index, start,
                           (cn_slice){high, start.len + 1}, nullptr);
}

static double weight_of(const struct qwork *work, double idf, const struct fmt_posting_head *head)
{
    return work->counting ? 0 : fts_bm25(work->n_docs, work->total_tokens, idf, head->tf, head->doc_tokens);
}

/* ---- unions of a few terms ---- */

static cn_status term_step(struct qwork *work, struct term_walk *term)
{
    if (term->rows == nullptr || ++term->row == term->rows->n) {
        const cn_status status = store_iter_next_rows(&term->iter, &term->rows);
        term->row = 0;
        term->eof = status == CN_EOF;
        if (status != CN_OK) return term->eof ? CN_OK : status;
    }
    const struct store_row *row = &term->rows->row[term->row];
    struct fmt_posting_head head;
    struct positions pos;
    CN_TRY(posting_open(work, row, &head, &pos));
    term->doc = base_be64(row->key.ptr + row->key.len - 8);
    term->weight = weight_of(work, term->idf, &head);
    return CN_OK;
}

static cn_status union_next(struct qwork *work, struct reader *input)
{
    struct term_walk *least = nullptr;
    for (uint32_t i = 0; i < work->n_walk; i++) {
        struct term_walk *term = walk_term(work, i);
        if (!term->eof && (least == nullptr || term->doc < least->doc)) least = term;
    }
    input->eof = least == nullptr;
    if (input->eof) return CN_OK;
    base_put_be64(input->rec, least->doc);
    memcpy(input->rec + 8, &least->weight, 8);
    return term_step(work, least);
}

/* The slabs of a union of n terms being read. */
static uint32_t union_slabs(uint32_t n)
{
    return n > 1 ? n + 1 : 1;
}

static cn_status union_open(struct qwork *work, struct reader *input, const struct entry *entry)
{
    *input = (struct reader){.size = DOC_REC, .in = IN_TERMS};
    work->n_walk = 0;
    if (entry->n_terms > 1) CN_TRY(mem_slab_get(work->run.runtime, work->run.account, &work->walk));
    input->open = true;
    for (uint32_t i = 0; i < entry->n_terms; i++) {
        struct term_walk *term = walk_term(work, i);
        term->rows = nullptr;
        CN_TRY(postings_open(work, entry->terms[i], &term->iter, &term->idf));
        work->n_walk++;
        CN_TRY(term_step(work, term));
    }
    return union_next(work, input);
}

/* Reads an operand's documents, wherever they are. */
static cn_status entry_read(struct qwork *work, struct reader *input, const struct entry *entry)
{
    if (entry->in == IN_TERMS) return union_open(work, input, entry);
    if (entry->in == IN_STREAM) return reader_open(work, input, entry->docs, DOC_REC);
    CN_TRY(or_resume(work));
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&work->or_sorter, &ready));
    return sorter_read(work, input, DOC_REC);
}

/* The rest of an open reader's records in a stream of their own. */
static cn_status copy_out(struct qwork *work, struct reader *input, uint8_t saved[TMP_SAVED_BYTES])
{
    CN_TRY(stream_begin(work, &work->out));
    cn_status status = CN_OK;
    while (status == CN_OK && !input->eof) {
        status = stream_put(&work->out, input->rec, input->size);
        if (status == CN_OK) status = reader_next(work, input);
    }
    if (status == CN_OK) return stream_save(&work->out, saved);
    tmp_stream_drop(&work->out);
    return status;
}

/* Moves an operand's documents to a stream of its own. */
static cn_status settle(struct qwork *work, struct entry *entry)
{
    if (entry->in == IN_STREAM) return CN_OK;
    if (entry->in == IN_TERMS) CN_TRY(make_room(work, union_slabs(entry->n_terms) + 1, nullptr));
    struct reader *input = &work->in[0];
    cn_status status = entry_read(work, input, entry);
    if (status == CN_OK) status = copy_out(work, input, entry->docs);
    reader_close(work, input);
    if (status == CN_OK) entry->in = IN_STREAM;
    return status;
}

/* ---- the leaves with a stream ---- */

/* Adds one sorter record, spilling the run area first when it is full. */
static cn_status sort_put(struct qwork *work, struct sorter *sorter, const uint8_t *key, uint32_t key_len,
                          const uint8_t *payload, uint32_t payload_len)
{
    // The sorter orders equal keys by seq, which must differ, so each record takes the next one.
    const uint64_t seq = work->seq++;
    for (;;) {
        bool stored = false;
        CN_TRY(sort_add(sorter, key, key_len, seq, payload, payload_len, &stored));
        if (stored) return CN_OK;
        for (bool done = false; !done;) CN_TRY(sort_spill_step(sorter, &done));
    }
}

static cn_status sorter_open(struct qwork *work, struct sorter *sorter, uint32_t key_len, uint32_t share)
{
    const struct sort_spec spec = {.slabs = SORT_SLABS_MIN, .prefix_len = key_len, .share = share, .limit = UINT64_MAX};
    return sort_open(sorter, &work->run, &spec);
}

/* Every posting of one term: it goes straight to the leaf's streams when this is the only term, and otherwise into the
 * sorter. */
static cn_status term_postings(struct qwork *work, uint64_t term_id, bool sorted, bool need_pos)
{
    double idf = 0;
    CN_TRY(postings_open(work, term_id, &work->first.iter, &idf));
    cn_status status = CN_OK;
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->first.iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            const struct store_row *row = &rows->row[i];
            const uint64_t doc = base_be64(row->key.ptr + row->key.len - 8);
            struct fmt_posting_head head;
            struct positions pos;
            uint8_t key[SORT_KEY] = {0};
            base_put_be64(key, doc);
            status = posting_open(work, row, &head, &pos);
            if (status != CN_OK) break;
            const double weight = weight_of(work, idf, &head);
            status = sorted ? sort_put(work, &work->sorter, key, SORT_KEY, (const uint8_t *)&weight, sizeof weight)
                            : put_doc(&work->docs_out, doc, weight);
            while (status == CN_OK && need_pos && pos.left > 0) {
                uint64_t where = 0;
                status = positions_next(work, &pos, &where);
                key[8] = SORT_POS;
                base_put_be64(key + 9, where);
                if (status == CN_OK && sorted) status = sort_put(work, &work->sorter, key, SORT_KEY, nullptr, 0);
                if (status == CN_OK && !sorted) {
                    uint8_t pair[POS_REC];
                    base_put_be64(pair, doc);
                    base_put_be64(pair + 8, where);
                    status = stream_put(&work->pos_out, pair, sizeof pair);
                }
            }
        }
    }
    store_iter_close(&work->first.iter);
    return status == CN_EOF ? CN_OK : status;
}

/* Drains the sorter of several terms into the leaf's streams. */
static cn_status leaf_sorted(struct qwork *work)
{
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&work->sorter, &ready));
    for (;;) {
        cn_slice key, payload;
        cn_status status = sort_next(&work->sorter, &key, &payload);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        uint8_t rec[DOC_REC];
        static_assert(DOC_REC == POS_REC);
        const bool is_doc = key.len == SORT_KEY && key.ptr[8] == SORT_DOC;
        if (key.len != SORT_KEY || payload.len != (is_doc ? 8 : 0)) return CN_ERR_CORRUPT_TEMP;
        memcpy(rec, key.ptr, 8);
        memcpy(rec + 8, is_doc ? payload.ptr : key.ptr + 9, 8);
        CN_TRY(stream_put(is_doc ? &work->docs_out : &work->pos_out, rec, sizeof rec));
    }
}

/* Saves the documents of the terms found last and, unless starts is null, their positions, in two streams. */
static cn_status leaf(struct qwork *work, uint8_t docs[TMP_SAVED_BYTES], uint8_t *starts)
{
    const uint64_t n = work->n_ids;
    bool sorting = false, docs_open = false, pos_open = false;
    // An iterator, or the sorter's output, beside the sorter of several terms; one stream or two.
    uint32_t spare = 0;
    cn_status status = make_room(work, (n > 1 ? SORT_SLABS_MIN : 1) + (starts != nullptr ? 2 : 1), &spare);
    if (status == CN_OK && n > 1) {
        status = sorter_open(work, &work->sorter, SORT_KEY, spare);
        sorting = status == CN_OK;
    }
    if (status == CN_OK) {
        status = stream_begin(work, &work->docs_out);
        docs_open = status == CN_OK;
    }
    if (status == CN_OK && starts != nullptr) {
        status = stream_begin(work, &work->pos_out);
        pos_open = status == CN_OK;
    }
    for (uint64_t i = 0; status == CN_OK && i < n; i++) {
        uint64_t id = 0;
        if (i < OPEN_TERMS)
            id = work->first_ids[i];
        else
            status = pc_stack_pop(&work->ids, &id);
        if (status == CN_OK) status = term_postings(work, id, n > 1, starts != nullptr);
    }
    ids_drop(work);
    if (status == CN_OK && n > 1) status = leaf_sorted(work);
    if (sorting) sort_close(&work->sorter);
    if (status == CN_OK)
        status = stream_save(&work->docs_out, docs);
    else if (docs_open)
        tmp_stream_drop(&work->docs_out);
    if (status == CN_OK && pos_open) {
        status = stream_save(&work->pos_out, starts);
        if (status != CN_OK) saved_drop(work, docs);
    } else if (pos_open) {
        tmp_stream_drop(&work->pos_out);
    }
    return status;
}

/* ---- compile ---- */

static cn_status prog_put(struct qwork *work, const void *bytes, size_t len)
{
    CN_TRY(stream_put(&work->prog, bytes, len));
    work->prog_len += len;
    return CN_OK;
}

static cn_status prog_op(struct qwork *work, uint8_t code, uint64_t first, uint64_t second, bool flag)
{
    uint8_t rec[18] = {code};
    base_put_be64(rec + 1, first);
    base_put_be64(rec + 9, second);
    rec[17] = flag;
    return prog_put(work, rec, code == OP_PHRASE ? 18 : code == OP_NEAR_END ? 17 : 1);
}

/* OP_WORD: the length and bytes of the token; plain text makes each token a term of a single OR. */
static cn_status emit_word(void *arg, const val_ref *token, uint64_t)
{
    struct qwork *work = arg;
    const uint64_t first = work->prog_len;
    uint64_t len = token->u.s.len;
    struct val_reader reader;
    if (token->tag != FMT_TAG_STRING) {
        // The content of a large token starts with its own length head, so its text is counted by one read first.
        CN_TRY(val_reader_open(&reader, token, &work->run));
        len = 0;
        for (uint32_t got = 0;; len += got) {
            cn_status status = val_reader_read(&reader, work->copy, COPY_BYTES, &got);
            if (status == CN_EOF) break;
            CN_TRY(status);
        }
    }
    uint8_t head[9] = {OP_WORD};
    base_put_be64(head + 1, len);
    CN_TRY(prog_put(work, head, sizeof head));
    CN_TRY(val_reader_open(&reader, token, &work->run));
    for (;;) {
        uint32_t got = 0;
        cn_status status = val_reader_read(&reader, work->copy, COPY_BYTES, &got);
        if (status == CN_EOF) break;
        CN_TRY(status);
        CN_TRY(prog_put(work, work->copy, got));
    }
    work->words++;
    if (!work->plain) return CN_OK;
    CN_TRY(prog_op(work, OP_PHRASE, first, 1, false));
    return work->plain_terms++ == 0 ? CN_OK : prog_op(work, OP_OR, 0, 0, false);
}

static cn_status on_event(void *arg, const struct fts_expr_event *event)
{
    struct qwork *work = arg;
    switch (event->kind) {
    case FTS_EXPR_TERM_BEGIN:
        work->words = 0;
        work->phrase_first = work->prog_len;
        return CN_OK;
    case FTS_EXPR_TERM_BYTES: return fts_tokenize(&work->tok, event->bytes, false, emit_word, work);
    case FTS_EXPR_TERM_END:
        CN_TRY(fts_tokenize(&work->tok, (cn_slice){0}, true, emit_word, work));
        return prog_op(work, OP_PHRASE, work->phrase_first, work->words, (event->flags & FTS_EXPR_PREFIX) != 0);
    case FTS_EXPR_NEAR_BEGIN: return prog_op(work, OP_NEAR_BEGIN, 0, 0, false);
    case FTS_EXPR_NEAR_END: return prog_op(work, OP_NEAR_END, event->number, event->count, false);
    case FTS_EXPR_ALL: return prog_op(work, OP_ALL, 0, 0, false);
    case FTS_EXPR_AND: return prog_op(work, OP_AND, 0, 0, false);
    case FTS_EXPR_OR: return prog_op(work, OP_OR, 0, 0, false);
    case FTS_EXPR_NOT: return prog_op(work, OP_NOT, 0, 0, false);
    default: return CN_ERR_INTERNAL;
    }
}

static cn_status parser_push(void *ctx, uint64_t word)
{
    return pc_stack_push(ctx, &word);
}

static cn_status parser_pop(void *ctx, uint64_t *word)
{
    return pc_stack_pop(ctx, word);
}

/* Compiles one 4 KiB piece of the expression, or the whole plain text; after the last piece the program is ready to
 * run. */
static cn_status compile_step(struct qwork *work)
{
    if (work->plain) {
        uint64_t count = 0;
        CN_TRY(fts_tokenize_value(&work->tok, &work->text, emit_word, work, &count));
    } else {
        uint32_t got = 0;
        cn_status status = val_reader_read(&work->text_reader, work->copy + COPY_BYTES / 2, COPY_BYTES / 2, &got);
        if (status != CN_OK && status != CN_EOF) return status;
        // Term pieces are tokenized at once, so the parser needs to borrow the chunk's buffer only during the call.
        CN_TRY(fts_expr_feed(&work->parser, (cn_slice){work->copy + COPY_BYTES / 2, got}, status == CN_EOF, work->err));
        if (status != CN_EOF) return CN_OK;
    }
    fts_tok_close(&work->tok);
    work->tok_open = false;
    CN_TRY(tmp_stream_seal(&work->prog));
    work->phase = PHASE_EVAL;
    return CN_OK;
}

/* ---- evaluation ---- */

static cn_status prog_read(struct qwork *work, uint8_t *dst, uint32_t len)
{
    CN_TRY(tmp_stream_read_exact(&work->prog, work->prog_at, dst, len));
    work->prog_at += len;
    return CN_OK;
}

static void entry_drop(struct qwork *work, const struct entry *entry)
{
    if (entry->in == IN_STREAM) saved_drop(work, entry->docs);
    if (entry->has_starts) saved_drop(work, entry->starts);
}

static cn_status push(struct qwork *work, const struct entry *entry)
{
    cn_status status = pc_stack_push(&work->stack, entry);
    if (status != CN_OK) entry_drop(work, entry);
    return status;
}

/* Top operand, settled except for an OR, which takes any. */
static cn_status pop(struct qwork *work, struct entry *entry, bool settled)
{
    cn_status status = pc_stack_pop(&work->stack, entry);
    if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(status);
    return settled ? settle(work, entry) : CN_OK;
}

static cn_status empty_stream(struct qwork *work, uint8_t saved[TMP_SAVED_BYTES])
{
    CN_TRY(stream_begin(work, &work->out));
    return stream_save(&work->out, saved);
}

static cn_status merge2(struct qwork *work, uint8_t *left, uint32_t left_size, const uint8_t *right,
                        uint32_t right_size, merge_fn *merge, uint64_t arg0, uint64_t arg1, uint64_t arg2)
{
    const uint64_t args[3] = {arg0, arg1, arg2};
    return run_merge(work, left, left_size, right, right_size, merge, args, left);
}

/* The terms of the program's word at off, and the length of its bytes. */
static cn_status word_terms(struct qwork *work, uint64_t off, bool prefix, uint64_t *len)
{
    uint8_t head[9];
    CN_TRY(word_read(work, off, 0, head, sizeof head));
    if (head[0] != OP_WORD) return CN_ERR_CORRUPT_TEMP;
    *len = base_be64(head + 1);
    return term_ids(work, off + sizeof head, *len, prefix);
}

/* A word on its own, or no word: its terms, read when the operand is, or their documents when they are too many. */
static cn_status eval_word(struct qwork *work, uint64_t off, uint64_t n, bool prefix)
{
    struct entry entry = {.len = n, .in = IN_TERMS};
    uint64_t len = 0;
    if (n != 0) CN_TRY(word_terms(work, off, prefix, &len));
    if (n != 0 && work->n_ids > work->open_terms) {
        CN_TRY(leaf(work, entry.docs, nullptr));
        entry.in = IN_STREAM;
    } else if (n != 0) {
        entry.n_terms = (uint32_t)work->n_ids;
        memcpy(entry.terms, work->first_ids, sizeof entry.terms);
    }
    return push(work, &entry);
}

/* A phrase of n words, from the program at first: its documents, with the score of every word, where the words stand in
 * order; inside NEAR, also its start positions. */
static cn_status eval_phrase(struct qwork *work, uint64_t first, uint64_t n, bool prefix)
{
    struct entry entry = {.len = n, .has_starts = true};
    if (n <= 1 && !work->in_near) return eval_word(work, first, n, prefix);
    if (n == 0) {
        CN_TRY(empty_stream(work, entry.docs));
        cn_status status = empty_stream(work, entry.starts);
        if (status != CN_OK) saved_drop(work, entry.docs);
        return status == CN_OK ? push(work, &entry) : status;
    }
    // A merge consumes both inputs whatever its outcome, so live tracks which streams of the entry still exist.
    bool docs_live = false, starts_live = false;
    uint64_t off = first;
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && i < n; i++) {
        uint64_t len = 0;
        uint8_t docs[TMP_SAVED_BYTES], starts[TMP_SAVED_BYTES];
        status = word_terms(work, off, prefix && i == n - 1, &len);
        if (status == CN_OK) status = leaf(work, i == 0 ? entry.docs : docs, i == 0 ? entry.starts : starts);
        if (status == CN_OK && i == 0) docs_live = starts_live = true;
        if (status == CN_OK && i > 0) {
            status = merge2(work, entry.docs, DOC_REC, docs, DOC_REC, do_docs, MERGE_AND, 0, 0);
            docs_live = status == CN_OK;
            if (status == CN_OK) {
                status = merge2(work, entry.starts, POS_REC, starts, POS_REC, do_phrase, i, 0, 0);
                starts_live = status == CN_OK;
            } else {
                saved_drop(work, starts);
            }
        }
        off += 9 + len;
    }
    if (status == CN_OK && !work->in_near) {
        status = merge2(work, entry.docs, DOC_REC, entry.starts, POS_REC, do_docs, MERGE_SEMI, 0, 0);
        docs_live = status == CN_OK;
        starts_live = false;
    }
    if (status != CN_OK) {
        if (docs_live) saved_drop(work, entry.docs);
        if (starts_live) saved_drop(work, entry.starts);
        return status;
    }
    entry.has_starts = starts_live;
    return push(work, &entry);
}

/* NEAR(p1 ... pk, distance): the documents where some position is within len_i + distance after a start of every
 * phrase, scored as the AND of the phrases. */
static cn_status eval_near(struct qwork *work, uint64_t distance, uint64_t count)
{
    struct entry acc, next;
    CN_TRY(pop(work, &acc, true));
    work->in_near = false;
    uint8_t spans[TMP_SAVED_BYTES];
    bool docs_live = true, starts_live = true, spans_live = false;
    const uint64_t width0 = acc.len > UINT64_MAX - distance ? UINT64_MAX : acc.len + distance;
    cn_status status = CN_OK;
    for (uint64_t i = 1; status == CN_OK && i < count; i++) {
        status = pop(work, &next, true);
        if (status != CN_OK) break;
        const uint64_t width = next.len > UINT64_MAX - distance ? UINT64_MAX : next.len + distance;
        status = merge2(work, acc.docs, DOC_REC, next.docs, DOC_REC, do_docs, MERGE_AND, 0, 0);
        docs_live = status == CN_OK;
        if (status != CN_OK) {
            saved_drop(work, next.starts);
        } else if (i == 1) {
            status = run_merge(work, acc.starts, POS_REC, next.starts, POS_REC, do_near,
                               (const uint64_t[]){1, width0, width}, spans);
            starts_live = false;
            spans_live = status == CN_OK;
        } else {
            status = merge2(work, spans, SPAN_REC, next.starts, POS_REC, do_near, 0, 0, width);
            spans_live = status == CN_OK;
        }
    }
    if (status == CN_OK && count > 1) {
        status = merge2(work, acc.docs, DOC_REC, spans, SPAN_REC, do_docs, MERGE_SEMI, 0, 0);
        docs_live = status == CN_OK;
        spans_live = false;
    }
    if (starts_live) saved_drop(work, acc.starts);
    if (spans_live) saved_drop(work, spans);
    if (status != CN_OK) {
        if (docs_live) saved_drop(work, acc.docs);
        return status;
    }
    acc.has_starts = false;
    return push(work, &acc);
}

/* Every visible document with a score of zero: the left side of a leading NOT. */
static cn_status eval_all(struct qwork *work)
{
    uint8_t low[FTS_KEY_MAX], high[FTS_KEY_MAX + 9];
    cn_slice start = fts_key_prefix(low, FMT_KS_FT_DOC, &work->index);
    memcpy(high, low, start.len);
    memset(high + start.len, 0xFF, 9);
    struct entry entry = {0};
    CN_TRY(make_room(work, 2, nullptr));
    CN_TRY(stream_begin(work, &work->out));
    cn_status status = store_iter_open(&work->first.iter, work->txn, &work->run, FMT_KS_FT_DOC, work->index.graph,
                                       work->index.key_index, start, (cn_slice){high, start.len + 9}, nullptr);
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->first.iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++)
            status = put_doc(&work->out, base_be64(rows->row[i].key.ptr + rows->row[i].key.len - 8), 0);
    }
    store_iter_close(&work->first.iter);
    if (status != CN_EOF) {
        tmp_stream_drop(&work->out);
        return status;
    }
    CN_TRY(stream_save(&work->out, entry.docs));
    return push(work, &entry);
}

/* Every document of the operand goes into the OR sorter. */
static cn_status or_feed(struct qwork *work, const struct entry *entry)
{
    struct reader *input = &work->in[0];
    cn_status status = or_resume(work);
    if (status == CN_OK)
        status = entry_read(work, input, entry);
    else
        entry_drop(work, entry);
    while (status == CN_OK && !input->eof) {
        status = sort_put(work, &work->or_sorter, input->rec, 8, input->rec + 8, DOC_REC - 8);
        if (status == CN_OK) status = reader_next(work, input);
    }
    reader_close(work, input);
    return status;
}

/* The union of two operands in left: their terms together while one walk reads them all, then a chain of ORs that
 * collects into one sorter rather than rewrite the growing union at each step (one chain at a time, others merge
 * pairwise). Both are used up. */
static cn_status eval_or(struct qwork *work, struct entry *left, struct entry *right)
{
    if (left->in == IN_TERMS && right->in == IN_TERMS && left->n_terms + right->n_terms <= work->open_terms) {
        memcpy(left->terms + left->n_terms, right->terms, right->n_terms * sizeof right->terms[0]);
        left->n_terms += right->n_terms;
        return CN_OK;
    }
    if (left->in != IN_SORTER && right->in != IN_SORTER) {
        cn_status status = CN_OK;
        if (work->or_open) {
            status = settle(work, right);
            if (status == CN_OK) {
                status = settle(work, left);
                if (status == CN_OK)
                    return merge2(work, left->docs, DOC_REC, right->docs, DOC_REC, do_docs, MERGE_OR, 0, 0);
                entry_drop(work, right);
                return status;
            }
            entry_drop(work, left);
            return status;
        }
        status = sorter_open(work, &work->or_sorter, 8, or_share(work));
        if (status != CN_OK) {
            entry_drop(work, left);
            entry_drop(work, right);
            return status;
        }
        work->or_open = true;
        status = or_feed(work, left);
        left->in = IN_SORTER;
        if (status != CN_OK) {
            entry_drop(work, right);
            return status;
        }
    }
    if (left->in == IN_SORTER) return or_feed(work, right);
    const struct entry fed = *left;
    *left = *right;
    return or_feed(work, &fed);
}

static cn_status eval_binary(struct qwork *work, uint8_t how)
{
    struct entry left, right;
    CN_TRY(pop(work, &right, how != MERGE_OR));
    cn_status status = pop(work, &left, how != MERGE_OR);
    if (status != CN_OK) {
        entry_drop(work, &right);
        return status;
    }
    if (how == MERGE_OR)
        status = eval_or(work, &left, &right);
    else
        status = merge2(work, left.docs, DOC_REC, right.docs, DOC_REC, do_docs, how, 0, 0);
    return status == CN_OK ? push(work, &left) : status;
}

/* What only the evaluation needed. */
static void program_free(struct qwork *work)
{
    struct entry entry;
    if (work->stack_open) {
        while (pc_stack_pop(&work->stack, &entry) == CN_OK) entry_drop(work, &entry);
        pc_stack_close(&work->stack);
    }
    if (work->parser_stack_open) pc_stack_close(&work->parser_stack);
    if (work->prog_open) tmp_stream_drop(&work->prog);
    if (work->tok_open) fts_tok_close(&work->tok);
    work->stack_open = work->parser_stack_open = work->prog_open = work->tok_open = false;
}

/* Runs one operator of the program; at the end of the program, the last operand becomes the result. */
static cn_status eval_step(struct qwork *work)
{
    if (work->prog_at == work->prog_len) {
        struct entry entry;
        const cn_status status = pc_stack_pop(&work->stack, &entry);
        if (status == CN_EOF)
            entry = (struct entry){.in = IN_TERMS};
        else
            CN_TRY(status);
        program_free(work);
        // The owners' grouping needs the sorter an OR chain is still in, and the hits an iterator and a top k.
        const bool grouped = work->index.n_props > 1;
        if (entry.in == IN_SORTER) CN_TRY(or_resume(work));
        if (entry.in == IN_SORTER && (grouped || (!work->counting && slabs_left(work) < 1 + TOPK_SLABS)))
            CN_TRY(settle(work, &entry));
        CN_TRY(entry_read(work, &work->result, &entry));
        if (grouped) CN_TRY(sorter_open(work, &work->or_sorter, 8, or_share(work)));
        if (grouped) work->or_open = true;
        work->phase = grouped ? PHASE_OWNERS : PHASE_READY;
        return CN_OK;
    }
    uint8_t code = 0, rec[17];
    CN_TRY(prog_read(work, &code, 1));
    switch (code) {
    case OP_WORD:
        // Its phrase reads it.
        CN_TRY(prog_read(work, rec, 8));
        if (base_be64(rec) > work->prog_len - work->prog_at) return CN_ERR_CORRUPT_TEMP;
        work->prog_at += base_be64(rec);
        return CN_OK;
    case OP_PHRASE:
        CN_TRY(prog_read(work, rec, 17));
        return eval_phrase(work, base_be64(rec), base_be64(rec + 8), rec[16] != 0);
    case OP_NEAR_BEGIN: work->in_near = true; return CN_OK;
    case OP_NEAR_END: CN_TRY(prog_read(work, rec, 16)); return eval_near(work, base_be64(rec), base_be64(rec + 8));
    case OP_ALL: return eval_all(work);
    case OP_AND: return eval_binary(work, MERGE_AND);
    case OP_OR: return eval_binary(work, MERGE_OR);
    case OP_NOT: return eval_binary(work, MERGE_NOT);
    default: return CN_ERR_CORRUPT_TEMP;
    }
}

/* ---- the interface ---- */

static void work_free(struct qwork *work)
{
    program_free(work);
    ids_drop(work);
    reader_close(work, &work->result);
    if (work->or_open) sort_close(&work->or_sorter);
    if (work->point_open) store_iter_close(&work->point);
    mem_slab_put(work->run.runtime, work->run.account, work->slab);
}

cn_status fts_query_open(struct fts_query *query, struct exec_ctx *exec, const struct cat_index *index,
                         const val_ref *text, bool plain, bool counting, uint32_t extra, struct base_error *err)
{
    memset(query, 0, sizeof *query);
    lob_loc loc;
    memcpy(&loc, text->u.raw, sizeof loc);
    if (text->tag == FMT_TAG_LOB_REF ? loc.lob.inner_tag != FMT_TAG_STRING : text->tag != FMT_TAG_STRING)
        return CN_ERR_TYPE;
    struct fts_tok_spec spec;
    CN_TRY(fts_spec_decode(index->spec, &spec));
    mem_slab slab;
    CN_TRY(mem_slab_get(exec->run.runtime, exec->run.account, &slab));
    struct qwork *work = slab.ptr;
    memset(work, 0, sizeof *work);
    work->run = exec->run;
    work->slab = slab;
    work->txn = exec->txn;
    work->index = *index;
    work->index.spec = (cn_slice){0};
    work->plain = plain;
    work->counting = counting;
    work->extra = extra;
    // Two terms take three slabs, one takes one.
    work->open_terms = extra < 2 ? 1 : extra < OPEN_TERMS ? extra : OPEN_TERMS;
    work->text = *text;
    work->err = err;
    ((struct qstate *)(void *)query->state)->work = work;
    cn_status status = fts_tok_open(&work->tok, &spec, &work->run);
    work->tok_open = status == CN_OK;
    if (status == CN_OK) status = tmp_stream_create(&work->run, TMP_REWINDABLE, &work->prog);
    work->prog_open = status == CN_OK;
    if (status == CN_OK) status = pc_stack_open(&work->stack, &work->run, sizeof(struct entry));
    work->stack_open = status == CN_OK;
    if (status == CN_OK && !counting)
        status = fts_stat_read(&work->point, work->txn, &work->run, index, FMT_FT_STAT_DOCS, 0, &work->n_docs);
    if (status == CN_OK && !counting)
        status = fts_stat_read(&work->point, work->txn, &work->run, index, FMT_FT_STAT_TOKENS, 0, &work->total_tokens);
    if (status == CN_OK && !plain) {
        status = pc_stack_open(&work->parser_stack, &work->run, sizeof(uint64_t));
        work->parser_stack_open = status == CN_OK;
        fts_expr_init(&work->parser, &(struct fts_expr_stack){parser_push, parser_pop, &work->parser_stack}, on_event,
                      work);
        if (status == CN_OK) status = val_reader_open(&work->text_reader, &work->text, &work->run);
    }
    if (status != CN_OK) fts_query_close(query);
    return status;
}

/* The element of the hit's document. The iterator stays on its leaf for the next document. */
static cn_status doc_owner(struct qwork *work, struct fts_hit *hit)
{
    uint8_t key[FTS_KEY_MAX], high[FTS_KEY_MAX + 1];
    const cn_slice low = fts_key_doc(key, &work->index, hit->doc);
    memcpy(high, low.ptr, low.len);
    high[low.len] = 0;
    const cn_slice end = {high, low.len + 1};
    if (work->point_open) {
        CN_TRY(store_iter_range(&work->point, low, end));
    } else {
        CN_TRY(store_iter_open(&work->point, work->txn, &work->run, FMT_KS_FT_DOC, work->index.graph,
                               work->index.key_index, low, end, nullptr));
        work->point_open = true;
    }
    const struct store_rows *rows = nullptr;
    const cn_status status = store_iter_next_rows(&work->point, &rows);
    if (status == CN_EOF || (status == CN_OK && rows->row[0].value_is_lob)) return CN_ERR_CORRUPT_PAGE;
    CN_TRY(status);
    uint64_t tokens;
    return fts_doc_decode(rows->row[0].value.ptr, (uint32_t)rows->row[0].value.len, &hit->element, &hit->owner,
                          &tokens);
}

static void point_rest(struct qwork *work)
{
    if (work->point_open) store_iter_close(&work->point);
    work->point_open = false;
}

/* Different properties of one owner can have nonconsecutive document ids after an update. */
static cn_status owner_step(struct qwork *work)
{
    struct reader *input = &work->result;
    for (uint32_t i = 0; i < 256 && !input->eof; i++) {
        const uint64_t doc = base_be64(input->rec);
        if (work->owner.element.kind == 0 || work->owner.doc != doc) {
            work->owner = (struct fts_hit){.doc = doc};
            CN_TRY(doc_owner(work, &work->owner));
        }
        uint8_t key[8], data[HIT_REC - 8];
        base_put_be64(key, work->owner.owner);
        memcpy(data, input->rec + 8, DOC_REC - 8);
        memcpy(data + DOC_REC - 8, &work->owner, sizeof work->owner);
        CN_TRY(sort_put(work, &work->or_sorter, key, sizeof key, data, sizeof data));
        CN_TRY(reader_next(work, input));
    }
    point_rest(work);
    if (!input->eof) return CN_OK;
    reader_close(work, input);
    bool ready;
    CN_TRY(sort_finish_step(&work->or_sorter, &ready));
    if (!ready) return CN_OK;
    work->phase = PHASE_READY;
    if (work->counting || slabs_left(work) >= TOPK_SLABS) return sorter_read(work, input, HIT_REC);
    uint8_t saved[TMP_SAVED_BYTES];
    struct reader *sorted = &work->in[0];
    cn_status status = sorter_read(work, sorted, HIT_REC);
    if (status == CN_OK) status = copy_out(work, sorted, saved);
    reader_close(work, sorted);
    return status == CN_OK ? reader_open(work, input, saved, HIT_REC) : status;
}

cn_status fts_query_step(struct fts_query *query, struct sch_wait_desc *, bool *ready)
{
    struct qwork *work = work_of(query);
    *ready = work->phase == PHASE_READY;
    if (*ready) return CN_OK;
    if (work->run.cancel != nullptr && atomic_load_explicit(work->run.cancel, memory_order_relaxed) != 0)
        return CN_ERR_CANCELLED;
    if (work->phase == PHASE_OWNERS) return owner_step(work);
    return work->phase == PHASE_COMPILE ? compile_step(work) : eval_step(work);
}

cn_status fts_query_next(struct fts_query *query, struct fts_hit *out)
{
    struct qwork *work = work_of(query);
    CN_ASSERT(work->phase == PHASE_READY);
    struct reader *input = &work->result;
    if (input->eof) return CN_EOF;
    // The document, or the owner, whose weights stand together.
    const uint64_t group = base_be64(input->rec);
    *out = (struct fts_hit){.doc = group};
    if (input->size == HIT_REC) memcpy(out, input->rec + DOC_REC, sizeof *out);
    struct val_xacc36 sum = {0};
    do {
        double weight;
        memcpy(&weight, input->rec + 8, sizeof weight);
        if (!work->counting) val_xacc_add(&sum, weight);
        CN_TRY(reader_next(work, input));
    } while (!input->eof && base_be64(input->rec) == group);
    out->score = work->counting ? 0 : val_xacc_round(&sum);
    return CN_OK;
}

cn_status fts_query_owner(struct fts_query *query, struct fts_hit *hit)
{
    return hit->element.kind != 0 ? CN_OK : doc_owner(work_of(query), hit);
}

void fts_query_rest(struct fts_query *query)
{
    point_rest(work_of(query));
}

void fts_query_close(struct fts_query *query)
{
    struct qwork *work = work_of(query);
    if (work != nullptr) work_free(work);
    memset(query, 0, sizeof *query);
}
