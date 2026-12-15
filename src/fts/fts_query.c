/* fts.search and fts.query: the expression compiles to a postfix program in a temp stream, and each operator turns
 * temp streams of its operands into a new one, so a query of any size runs in a fixed number of slabs. Document
 * streams hold (doc, exact score sum) in doc order; position streams (doc, position); span streams (doc, low, high). */
#include "fts_internal.h"

#include "exec.h"
#include "pc.h"
#include "sort.h"
#include "store.h"

enum : uint32_t {
    DOC_REC = 8 + VAL_XACC36_BYTES,
    POS_REC = 16,
    SPAN_REC = 24,
    COPY_BYTES = 4096,
    SORT_KEY = 17, /* doc, kind, position */
};
enum : uint8_t { OP_WORD = 1, OP_PHRASE, OP_NEAR_BEGIN, OP_NEAR_END, OP_ALL, OP_AND, OP_OR, OP_NOT };
enum : uint8_t { PHASE_COMPILE, PHASE_EVAL, PHASE_OWNERS, PHASE_READY };
enum : uint8_t { SORT_DOC = 0, SORT_POS = 1 };

/* An operand on the evaluation stack: its documents and, inside NEAR, its phrase's start positions. */
struct entry {
    uint8_t docs[TMP_SAVED_BYTES];
    uint8_t starts[TMP_SAVED_BYTES];
    uint64_t len;
    bool has_starts;
    bool or_run; /* its documents are still in the OR sorter */
    uint8_t pad[6];
};

struct reader {
    struct tmp_stream stream;
    struct tmp_reader reader;
    uint32_t size;
    bool open, eof;
    uint8_t rec[DOC_REC];
};

struct qwork {
    struct run_ctx run;
    mem_slab slab;
    struct txn *txn;
    struct cat_index index;
    struct fts_tok tok;
    uint64_t n_docs, total_tokens;
    uint8_t phase;
    bool plain, in_near, tok_open, parser_stack_open, stack_open, prog_open, prog_reader_open;
    /* compile */
    val_ref text;
    struct val_reader text_reader;
    struct fts_expr parser;
    struct pc_stack parser_stack;
    struct base_error *err;
    uint64_t words, phrase_first, plain_terms, prog_len;
    /* the program and the evaluation */
    struct tmp_stream prog;
    struct tmp_reader prog_reader;
    struct pc_stack stack;
    struct reader in[2];
    struct tmp_stream out;
    struct tmp_stream docs_out, pos_out; /* a leaf's two streams */
    struct tmp_stream ids;
    struct sorter sorter, or_sorter;
    bool or_open;
    uint64_t seq;
    struct store_iter terms, posts, point;
    struct reader result;
    /* a leaf */
    uint64_t df;
    uint8_t key[FMT_KEY_CUT_PREFIX + 64], key_high[FMT_KEY_CUT_PREFIX + 64];
    uint8_t word[FMT_INLINE_VALUE_MAX];
    struct val_builder word_builder;
    uint8_t copy[COPY_BYTES];
    uint8_t value[FMT_INLINE_VALUE_MAX];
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

static cn_status reader_next(struct reader *input)
{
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
    return reader_next(input);
}

static void reader_close(struct reader *input)
{
    if (!input->open) return;
    tmp_reader_close(&input->reader);
    tmp_stream_drop(&input->stream);
    input->open = false;
}

static uint64_t rec_u64(const uint8_t *rec, uint32_t offset)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value = value << 8 | rec[offset + i];
    return value;
}

static void put_u64(uint8_t *rec, uint32_t offset, uint64_t value)
{
    for (uint32_t i = 0; i < 8; i++) rec[offset + i] = (uint8_t)(value >> (56 - 8 * i));
}

/* A document record of doc with the sum of the encoded scores left and right, either of which may be null. */
static cn_status put_doc(struct tmp_stream *out, uint64_t doc, const uint8_t *left, const uint8_t *right)
{
    uint8_t rec[DOC_REC];
    put_u64(rec, 0, doc);
    struct val_xacc36 sum = {0}, other;
    if (left != nullptr) val_xacc_decode(left, &sum);
    if (right != nullptr) {
        val_xacc_decode(right, &other);
        val_xacc_add_acc(&sum, &other);
    }
    CN_ASSERT(val_xacc_encode(&sum, rec + 8));
    return stream_put(out, rec, sizeof rec);
}

/* ---- operators over two streams: in[0] and in[1] are open, out is begun ---- */

enum : uint8_t { MERGE_AND, MERGE_OR, MERGE_NOT, MERGE_SEMI };

/* Documents: AND and OR add both scores, NOT keeps the left's, SEMI keeps left documents the right (any record whose
 * first 8 bytes are a doc, repeated or not) holds. */
static cn_status merge_docs(struct qwork *work, uint8_t how)
{
    struct reader *left = &work->in[0], *right = &work->in[1];
    for (;;) {
        if (left->eof && (how != MERGE_OR || right->eof)) return CN_OK;
        if (right->eof && (how == MERGE_AND || how == MERGE_SEMI)) return CN_OK;
        uint64_t lhs = left->eof ? UINT64_MAX : rec_u64(left->rec, 0),
                 rhs = right->eof ? UINT64_MAX : rec_u64(right->rec, 0);
        if (lhs < rhs) {
            if (how == MERGE_OR || how == MERGE_NOT) CN_TRY(put_doc(&work->out, lhs, left->rec + 8, nullptr));
            CN_TRY(reader_next(left));
        } else if (rhs < lhs) {
            if (how == MERGE_OR) CN_TRY(put_doc(&work->out, rhs, right->rec + 8, nullptr));
            CN_TRY(reader_next(right));
        } else {
            if (how == MERGE_AND || how == MERGE_OR) CN_TRY(put_doc(&work->out, lhs, left->rec + 8, right->rec + 8));
            if (how == MERGE_SEMI) CN_TRY(put_doc(&work->out, lhs, left->rec + 8, nullptr));
            CN_TRY(reader_next(left));
            while (!right->eof && rec_u64(right->rec, 0) == lhs) CN_TRY(reader_next(right));
        }
    }
}

/* Phrase starts: a left start in a doc stays when the right holds the position gap after it in that doc. */
static cn_status merge_phrase(struct qwork *work, uint64_t gap)
{
    struct reader *left = &work->in[0], *right = &work->in[1];
    while (!left->eof && !right->eof) {
        uint64_t lhs = rec_u64(left->rec, 0), rhs = rec_u64(right->rec, 0);
        uint64_t start = rec_u64(left->rec, 8), pos = rec_u64(right->rec, 8);
        if (lhs < rhs || (lhs == rhs && start + gap < pos)) {
            CN_TRY(reader_next(left));
        } else if (lhs > rhs || start + gap > pos) {
            CN_TRY(reader_next(right));
        } else {
            CN_TRY(stream_put(&work->out, left->rec, POS_REC));
            CN_TRY(reader_next(left));
        }
    }
    return CN_OK;
}

/* The next merged span of a start stream widened by width: [p, p + width] joined while they overlap. */
static cn_status span_next(struct reader *input, uint64_t width, uint64_t span[3], bool *eof)
{
    *eof = input->eof;
    if (input->eof) return CN_OK;
    span[0] = rec_u64(input->rec, 0);
    span[1] = rec_u64(input->rec, 8);
    span[2] = span[1] > UINT64_MAX - width ? UINT64_MAX : span[1] + width;
    CN_TRY(reader_next(input));
    while (!input->eof && rec_u64(input->rec, 0) == span[0] && rec_u64(input->rec, 8) <= span[2]) {
        uint64_t pos = rec_u64(input->rec, 8);
        uint64_t high = pos > UINT64_MAX - width ? UINT64_MAX : pos + width;
        if (high > span[2]) span[2] = high;
        CN_TRY(reader_next(input));
    }
    return CN_OK;
}

static cn_status span_read(struct reader *input, uint64_t span[3], bool *eof)
{
    *eof = input->eof;
    if (input->eof) return CN_OK;
    for (uint32_t i = 0; i < 3; i++) span[i] = rec_u64(input->rec, 8 * i);
    return reader_next(input);
}

/* NEAR: in[0] holds spans (or, first, starts widened by width0), in[1] starts widened by width1; out gets the
 * intersections, where some position M is within reach of an instance of every phrase so far. */
static cn_status merge_near(struct qwork *work, bool first, uint64_t width0, uint64_t width1)
{
    uint64_t lhs[3], rhs[3];
    bool lhs_end = false, rhs_end = false;
    struct reader *left = &work->in[0];
    CN_TRY(first ? span_next(left, width0, lhs, &lhs_end) : span_read(left, lhs, &lhs_end));
    CN_TRY(span_next(&work->in[1], width1, rhs, &rhs_end));
    while (!lhs_end && !rhs_end) {
        if (lhs[0] == rhs[0] && lhs[1] <= rhs[2] && rhs[1] <= lhs[2]) {
            uint8_t rec[SPAN_REC];
            put_u64(rec, 0, lhs[0]);
            put_u64(rec, 8, lhs[1] > rhs[1] ? lhs[1] : rhs[1]);
            put_u64(rec, 16, lhs[2] < rhs[2] ? lhs[2] : rhs[2]);
            CN_TRY(stream_put(&work->out, rec, sizeof rec));
        }
        if (lhs[0] < rhs[0] || (lhs[0] == rhs[0] && lhs[2] < rhs[2]))
            CN_TRY(first ? span_next(left, width0, lhs, &lhs_end) : span_read(left, lhs, &lhs_end));
        else
            CN_TRY(span_next(&work->in[1], width1, rhs, &rhs_end));
    }
    return CN_OK;
}

/* Runs one two-input operator: loads both saved streams, writes out and saves it to result, drops the inputs. */
typedef cn_status merge_fn(struct qwork *work, const uint64_t args[3]);

static cn_status run_merge(struct qwork *work, const uint8_t *left, uint32_t left_size, const uint8_t *right,
                           uint32_t right_size, merge_fn *merge, const uint64_t args[3],
                           uint8_t result[TMP_SAVED_BYTES])
{
    cn_status status = reader_open(work, &work->in[0], left, left_size);
    if (status == CN_OK) status = reader_open(work, &work->in[1], right, right_size);
    if (status == CN_OK) status = stream_begin(work, &work->out);
    if (status == CN_OK) {
        status = merge(work, args);
        if (status == CN_OK)
            status = stream_save(&work->out, result);
        else
            tmp_stream_drop(&work->out);
    }
    // A reader that never opened leaves its saved stream behind, so it is dropped here.
    if (!work->in[0].open) saved_drop(work, left);
    if (!work->in[1].open) saved_drop(work, right);
    reader_close(&work->in[0]);
    reader_close(&work->in[1]);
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

/* Reads word bytes [off, off + len) of the program at word_at. */
static cn_status word_read(struct qwork *work, uint64_t word_at, uint64_t off, uint8_t *dst, uint32_t len)
{
    for (uint32_t have = 0; have < len;) {
        uint32_t got = 0;
        CN_TRY(tmp_stream_read_at(&work->prog, word_at + off + have, dst + have, len - have, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        have += got;
    }
    return CN_OK;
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

/* A large cut row holds a bytes value: the id, then the term's encoding; the reader is left at the term's text. */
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

/* Keeps the first cap bytes of a key and counts the rest: a prefix needs at most the cut's 400. */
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

/* The word as a value: inline, or past the buffer a temp large value built from the program, dropped by the caller. */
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

static cn_status term_ids_of(struct qwork *work, const val_ref *word, uint64_t word_at, uint64_t word_len, bool prefix,
                             uint64_t *n)
{
    uint64_t id = 0;
    if (!prefix) {
        bool found = false;
        CN_TRY(store_ft_term_find(work->txn, work->index.graph, work->index.key_index, word, &found, &id));
        if (!found) return CN_OK;
        uint8_t bytes[8];
        put_u64(bytes, 0, id);
        *n = 1;
        return stream_put(&work->ids, bytes, sizeof bytes);
    }
    // The key component of a prefix, less its 0x00 0x00 end, begins every longer term's, cut at 400 bytes or not.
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
            if (status == CN_OK && match) {
                uint8_t bytes[8];
                put_u64(bytes, 0, id);
                status = stream_put(&work->ids, bytes, sizeof bytes);
                ++*n;
            }
        }
    }
    store_iter_close(&work->terms);
    return status == CN_EOF ? CN_OK : status;
}

/* The ids of the terms the word names, appended to work->ids; *n their count. */
static cn_status term_ids(struct qwork *work, uint64_t word_at, uint64_t word_len, bool prefix, uint64_t *n)
{
    *n = 0;
    val_ref word;
    CN_TRY(word_value(work, word_at, word_len, &word));
    const cn_status status = term_ids_of(work, &word, word_at, word_len, prefix, n);
    if (word.tag == FMT_TAG_LOB_REF) lob_drop_temp(&work->run, (const lob_loc *)(const void *)word.u.raw);
    return status;
}

/* Positions of a posting body, inline or large, read one at a time. */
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

/* One posting row: its tf and a reader at its positions. */
static cn_status posting_open(struct qwork *work, const struct store_row *row, struct fmt_posting_head *head,
                              struct positions *pos)
{
    base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
    val_ref body = {0};
    *pos = (struct positions){0};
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
    pos->left = head->position_count;
    pos->first = true;
    return CN_OK;
}

/* The score of one (term, doc): BM25 with the document's own length. */
static cn_status posting_score(struct qwork *work, uint64_t doc, uint64_t freq, uint8_t acc[VAL_XACC36_BYTES])
{
    uint8_t key[FTS_KEY_MAX];
    uint32_t len = 0;
    bool found = false;
    struct store_owner owner;
    uint64_t owner_id = 0, tokens = 0;
    CN_TRY(fts_point_read(&work->point, work->txn, &work->run, FMT_KS_FT_DOC, &work->index,
                          fts_key_doc(key, &work->index, doc), work->value, sizeof work->value, &len, &found));
    if (!found) return CN_ERR_CORRUPT_PAGE;
    CN_TRY(fts_doc_decode(work->value, len, &owner, &owner_id, &tokens));
    struct val_xacc36 sum = {0};
    val_xacc_add(&sum, fts_bm25(work->n_docs, work->total_tokens, work->df, freq, tokens));
    CN_ASSERT(val_xacc_encode(&sum, acc));
    return CN_OK;
}

/* One sorter record, spilling the run area first when it is full. */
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

/* Every posting of one term: straight to the leaf's streams when it is the only term, else into the sorter. */
static cn_status term_postings(struct qwork *work, uint64_t term_id, bool sorted, bool need_pos)
{
    uint8_t low[FTS_KEY_MAX], high[FTS_KEY_MAX + 9];
    cn_slice start = fts_key_post(low, &work->index, term_id, 0);
    memcpy(high, low, start.len - 8);
    memset(high + start.len - 8, 0xFF, 9);
    CN_TRY(fts_stat_read(&work->point, work->txn, &work->run, &work->index, FTS_STAT_DF, term_id, &work->df));
    CN_TRY(store_iter_open(&work->posts, work->txn, &work->run, FMT_KS_FT_POST, work->index.graph,
                           work->index.key_index, start, (cn_slice){high, start.len + 1}, nullptr));
    cn_status status = CN_OK;
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->posts, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            const struct store_row *row = &rows->row[i];
            const uint64_t doc = rec_u64(row->key.ptr, (uint32_t)row->key.len - 8);
            struct fmt_posting_head head;
            struct positions pos;
            uint8_t rec[SORT_KEY + VAL_XACC36_BYTES] = {0};
            put_u64(rec, 0, doc);
            status = posting_open(work, row, &head, &pos);
            if (status == CN_OK) status = posting_score(work, doc, head.tf, rec + SORT_KEY);
            if (status == CN_OK && sorted)
                status = sort_put(work, &work->sorter, rec, SORT_KEY, rec + SORT_KEY, VAL_XACC36_BYTES);
            if (status == CN_OK && !sorted) status = put_doc(&work->docs_out, doc, rec + SORT_KEY, nullptr);
            while (status == CN_OK && need_pos && pos.left > 0) {
                uint64_t where = 0;
                status = positions_next(work, &pos, &where);
                rec[8] = SORT_POS;
                put_u64(rec, 9, where);
                if (status == CN_OK && sorted) status = sort_put(work, &work->sorter, rec, SORT_KEY, nullptr, 0);
                if (status == CN_OK && !sorted) {
                    uint8_t pair[POS_REC];
                    put_u64(pair, 0, doc);
                    put_u64(pair, 8, where);
                    status = stream_put(&work->pos_out, pair, sizeof pair);
                }
            }
        }
    }
    store_iter_close(&work->posts);
    return status == CN_EOF ? CN_OK : status;
}

// cppcheck-suppress constParameterCallback -- the combine callback's type takes acc_len as a non-const pointer.
// NOLINTNEXTLINE(readability-non-const-parameter): sort_combine_fn takes non-const acc and acc_len
static cn_status combine_scores(void *, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len)
{
    if (*acc_len < VAL_XACC36_BYTES || next_len != *acc_len) return CN_OK;
    struct val_xacc36 sum, other;
    val_xacc_decode(acc, &sum);
    val_xacc_decode(next, &other);
    val_xacc_add_acc(&sum, &other);
    CN_ASSERT(val_xacc_encode(&sum, acc));
    return CN_OK;
}

/* Drains the sorter of several terms into the leaf's streams: scores of one doc added, positions once each. */
static cn_status leaf_sorted(struct qwork *work)
{
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&work->sorter, &ready));
    for (;;) {
        cn_slice key, payload;
        cn_status status = sort_next(&work->sorter, &key, &payload);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (key.len != SORT_KEY) return CN_ERR_CORRUPT_TEMP;
        if (key.ptr[8] == SORT_DOC) {
            if (payload.len != VAL_XACC36_BYTES) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(put_doc(&work->docs_out, rec_u64(key.ptr, 0), payload.ptr, nullptr));
        } else {
            uint8_t pair[POS_REC];
            memcpy(pair, key.ptr, 8);
            memcpy(pair + 8, key.ptr + 9, 8);
            CN_TRY(stream_put(&work->pos_out, pair, sizeof pair));
        }
    }
}

/* A word's documents and, with need_pos, its positions, into two saved streams. */
static cn_status leaf(struct qwork *work, uint64_t word_at, uint64_t word_len, bool prefix, bool need_pos,
                      uint8_t docs[TMP_SAVED_BYTES], uint8_t starts[TMP_SAVED_BYTES])
{
    uint64_t n = 0;
    CN_TRY(stream_begin(work, &work->ids));
    cn_status status = term_ids(work, word_at, word_len, prefix, &n);
    if (status == CN_OK) status = tmp_stream_seal(&work->ids);
    struct tmp_reader ids;
    bool ids_open = false, sorter_open = false;
    if (status == CN_OK) {
        status = tmp_reader_open(&work->ids, &ids);
        ids_open = status == CN_OK;
    }
    if (status == CN_OK && n > 1) {
        const struct sort_spec spec = {
            .slabs = SORT_SLABS_MIN, .prefix_len = SORT_KEY, .limit = UINT64_MAX, .combine = combine_scores};
        status = sort_open(&work->sorter, &work->run, &spec);
        sorter_open = status == CN_OK;
    }
    bool docs_open = false, pos_open = false;
    if (status == CN_OK) {
        status = stream_begin(work, &work->docs_out);
        docs_open = status == CN_OK;
    }
    if (status == CN_OK) {
        status = stream_begin(work, &work->pos_out);
        pos_open = status == CN_OK;
    }
    for (uint64_t i = 0; status == CN_OK && i < n; i++) {
        uint8_t bytes[8];
        uint32_t got = 0;
        status = tmp_stream_read(&ids, bytes, sizeof bytes, &got);
        if (status == CN_OK && got != sizeof bytes) status = CN_ERR_CORRUPT_TEMP;
        if (status == CN_OK) status = term_postings(work, rec_u64(bytes, 0), n > 1, need_pos);
    }
    if (status == CN_OK && n > 1) status = leaf_sorted(work);
    if (sorter_open) sort_close(&work->sorter);
    if (ids_open) tmp_reader_close(&ids);
    tmp_stream_drop(&work->ids);
    if (status == CN_OK)
        status = stream_save(&work->docs_out, docs);
    else if (docs_open)
        tmp_stream_drop(&work->docs_out);
    if (status == CN_OK) {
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
    put_u64(rec, 1, first);
    put_u64(rec, 9, second);
    rec[17] = flag;
    return prog_put(work, rec, code == OP_PHRASE ? 18 : code == OP_NEAR_END ? 17 : 1);
}

/* OP_WORD: the token's length and bytes; plain text makes each token a term of one OR. */
static cn_status emit_word(void *arg, const val_ref *token, uint64_t)
{
    struct qwork *work = arg;
    const uint64_t first = work->prog_len;
    uint64_t len = token->u.s.len;
    struct val_reader reader;
    if (token->tag != FMT_TAG_STRING) {
        // A large token's content carries its own length head, so its text is counted by one read first.
        CN_TRY(val_reader_open(&reader, token, &work->run));
        len = 0;
        for (uint32_t got = 0;; len += got) {
            cn_status status = val_reader_read(&reader, work->copy, COPY_BYTES, &got);
            if (status == CN_EOF) break;
            CN_TRY(status);
        }
    }
    uint8_t head[9] = {OP_WORD};
    put_u64(head, 1, len);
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

/* One 4 KiB piece of the expression, or the whole plain text; then the program is ready to run. */
static cn_status compile_step(struct qwork *work)
{
    if (work->plain) {
        uint64_t count = 0;
        CN_TRY(fts_tokenize_value(&work->tok, &work->text, emit_word, work, &count));
    } else {
        uint32_t got = 0;
        cn_status status = val_reader_read(&work->text_reader, work->copy + COPY_BYTES / 2, COPY_BYTES / 2, &got);
        if (status != CN_OK && status != CN_EOF) return status;
        // Term pieces are tokenized at once, so the parser may borrow the chunk's buffer only for the call.
        CN_TRY(fts_expr_feed(&work->parser, (cn_slice){work->copy + COPY_BYTES / 2, got}, status == CN_EOF, work->err));
        if (status != CN_EOF) return CN_OK;
    }
    CN_TRY(tmp_stream_seal(&work->prog));
    CN_TRY(tmp_reader_open(&work->prog, &work->prog_reader));
    work->prog_reader_open = true;
    work->phase = PHASE_EVAL;
    return CN_OK;
}

/* ---- evaluation ---- */

static cn_status prog_read(struct qwork *work, uint8_t *dst, uint32_t len, bool *eof)
{
    *eof = false;
    for (uint32_t have = 0; have < len;) {
        uint32_t got = 0;
        cn_status status = tmp_stream_read(&work->prog_reader, dst + have, len - have, &got);
        if (status == CN_EOF && have == 0) {
            *eof = true;
            return CN_OK;
        }
        if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        have += got;
    }
    return CN_OK;
}

static void entry_drop(struct qwork *work, const struct entry *entry)
{
    if (!entry->or_run) saved_drop(work, entry->docs);
    if (entry->has_starts) saved_drop(work, entry->starts);
}

static cn_status push(struct qwork *work, const struct entry *entry)
{
    cn_status status = pc_stack_push(&work->stack, entry);
    if (status != CN_OK) entry_drop(work, entry);
    return status;
}

static cn_status or_drain(struct qwork *work, struct entry *entry);

/* The top operand; an OR chain's documents leave the sorter unless the next OR adds to it. */
static cn_status pop(struct qwork *work, struct entry *entry, bool drain)
{
    cn_status status = pc_stack_pop(&work->stack, entry);
    if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(status);
    return entry->or_run && drain ? or_drain(work, entry) : CN_OK;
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

/* A phrase of n words from the program at first: its documents, with every word's score where the words stand in
 * order, and inside NEAR its start positions. */
static cn_status eval_phrase(struct qwork *work, uint64_t first, uint64_t n, bool prefix)
{
    struct entry entry = {.len = n, .has_starts = true};
    if (n == 0) {
        CN_TRY(empty_stream(work, entry.docs));
        cn_status status = empty_stream(work, entry.starts);
        if (status != CN_OK) saved_drop(work, entry.docs);
        return status == CN_OK ? push(work, &entry) : status;
    }
    // A merge consumes both inputs whatever its outcome, so live tracks which of the entry's streams still exist.
    bool docs_live = false, starts_live = false;
    uint64_t off = first;
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && i < n; i++) {
        uint8_t head[9];
        status = word_read(work, off, 0, head, sizeof head);
        if (status == CN_OK && head[0] != OP_WORD) status = CN_ERR_CORRUPT_TEMP;
        if (status != CN_OK) break;
        const uint64_t len = rec_u64(head, 1);
        uint8_t docs[TMP_SAVED_BYTES], starts[TMP_SAVED_BYTES];
        const bool last = i == n - 1;
        status = leaf(work, off + 9, len, prefix && last, n > 1 || work->in_near, i == 0 ? entry.docs : docs,
                      i == 0 ? entry.starts : starts);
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
    if (status == CN_OK && !work->in_near && n > 1) {
        status = merge2(work, entry.docs, DOC_REC, entry.starts, POS_REC, do_docs, MERGE_SEMI, 0, 0);
        docs_live = status == CN_OK;
        starts_live = false;
    } else if (status == CN_OK && !work->in_near) {
        saved_drop(work, entry.starts);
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

/* NEAR(p1 ... pk, distance): documents where some position is within len_i + distance after a start of every phrase,
 * scored as the AND of the phrases. */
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

/* Every visible document, scored zero: the left side of a leading NOT. */
static cn_status eval_all(struct qwork *work)
{
    uint8_t low[FTS_KEY_MAX], high[FTS_KEY_MAX + 9];
    cn_slice start = fts_key_prefix(low, FMT_KS_FT_DOC, &work->index);
    memcpy(high, low, start.len);
    memset(high + start.len, 0xFF, 9);
    struct entry entry = {0};
    // An encoded zero is not zero bytes: the encoding orders signed sums by memcmp.
    const struct val_xacc36 none = {0};
    uint8_t zero[VAL_XACC36_BYTES];
    CN_ASSERT(val_xacc_encode(&none, zero));
    CN_TRY(stream_begin(work, &work->out));
    cn_status status = store_iter_open(&work->posts, work->txn, &work->run, FMT_KS_FT_DOC, work->index.graph,
                                       work->index.key_index, start, (cn_slice){high, start.len + 9}, nullptr);
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->posts, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++)
            status =
                put_doc(&work->out, rec_u64(rows->row[i].key.ptr, (uint32_t)rows->row[i].key.len - 8), zero, nullptr);
    }
    store_iter_close(&work->posts);
    if (status != CN_EOF) {
        tmp_stream_drop(&work->out);
        return status;
    }
    CN_TRY(stream_save(&work->out, entry.docs));
    return push(work, &entry);
}

/* Every document of a saved stream into the OR sorter, which adds the scores of equal documents. */
static cn_status or_feed(struct qwork *work, const uint8_t saved[TMP_SAVED_BYTES])
{
    struct reader *input = &work->in[0];
    cn_status status = reader_open(work, input, saved, DOC_REC);
    if (!input->open) saved_drop(work, saved);
    while (status == CN_OK && !input->eof) {
        status = sort_put(work, &work->or_sorter, input->rec, 8, input->rec + 8, VAL_XACC36_BYTES);
        if (status == CN_OK) status = reader_next(input);
    }
    reader_close(input);
    return status;
}

/* The OR sorter's documents as the entry's stream. */
static cn_status or_drain(struct qwork *work, struct entry *entry)
{
    cn_status status = CN_OK;
    for (bool ready = false; status == CN_OK && !ready;) status = sort_finish_step(&work->or_sorter, &ready);
    if (status == CN_OK) status = stream_begin(work, &work->out);
    bool begun = status == CN_OK;
    while (status == CN_OK) {
        cn_slice key, payload;
        status = sort_next(&work->or_sorter, &key, &payload);
        if (status == CN_OK && (key.len != 8 || payload.len != VAL_XACC36_BYTES)) status = CN_ERR_CORRUPT_TEMP;
        if (status == CN_OK) status = put_doc(&work->out, rec_u64(key.ptr, 0), payload.ptr, nullptr);
    }
    sort_close(&work->or_sorter);
    work->or_open = false;
    entry->or_run = false;
    if (status == CN_EOF) return stream_save(&work->out, entry->docs);
    if (begun) tmp_stream_drop(&work->out);
    return status;
}

/* A chain of ORs collects into one sorter instead of rewriting the growing union at each step; one chain at a time,
 * others merge pairwise. */
static cn_status eval_or(struct qwork *work, struct entry *left, struct entry *right)
{
    if (!left->or_run && !right->or_run) {
        if (work->or_open) return merge2(work, left->docs, DOC_REC, right->docs, DOC_REC, do_docs, MERGE_OR, 0, 0);
        const struct sort_spec spec = {
            .slabs = SORT_SLABS_MIN, .prefix_len = 8, .limit = UINT64_MAX, .combine = combine_scores};
        CN_TRY(sort_open(&work->or_sorter, &work->run, &spec));
        work->or_open = true;
        cn_status status = or_feed(work, left->docs);
        left->or_run = true;
        if (status != CN_OK) {
            entry_drop(work, right);
            return status;
        }
    }
    if (left->or_run) return or_feed(work, right->docs);
    uint8_t docs[TMP_SAVED_BYTES];
    memcpy(docs, left->docs, sizeof docs);
    *left = *right;
    return or_feed(work, docs);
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
    if (status != CN_OK && left.or_run) {
        sort_close(&work->or_sorter);
        work->or_open = false;
    }
    return status == CN_OK ? push(work, &left) : status;
}

/* One operator of the program; at its end the last operand becomes the result. */
static cn_status eval_step(struct qwork *work)
{
    uint8_t code = 0;
    bool eof = false;
    CN_TRY(prog_read(work, &code, 1, &eof));
    if (eof) {
        struct entry entry;
        cn_status status = pc_stack_pop(&work->stack, &entry);
        if (status == CN_EOF) {
            CN_TRY(empty_stream(work, entry.docs));
        } else {
            CN_TRY(status);
            if (entry.or_run) CN_TRY(or_drain(work, &entry));
        }
        CN_TRY(reader_open(work, &work->result, entry.docs, DOC_REC));
        if (work->index.n_props > 1) {
            const struct sort_spec spec = {
                .slabs = SORT_SLABS_MIN, .prefix_len = 8, .limit = UINT64_MAX, .combine = combine_scores};
            CN_TRY(sort_open(&work->or_sorter, &work->run, &spec));
            work->or_open = true;
            work->phase = PHASE_OWNERS;
        } else work->phase = PHASE_READY;
        return CN_OK;
    }
    uint8_t rec[17];
    switch (code) {
    case OP_WORD:
        CN_TRY(prog_read(work, rec, 8, &eof));
        for (uint64_t left = rec_u64(rec, 0); left > 0;) {
            const uint32_t take = left < COPY_BYTES ? (uint32_t)left : COPY_BYTES;
            CN_TRY(prog_read(work, work->copy, take, &eof));
            left -= take;
        }
        return eof ? CN_ERR_CORRUPT_TEMP : CN_OK;
    case OP_PHRASE:
        CN_TRY(prog_read(work, rec, 17, &eof));
        return eof ? CN_ERR_CORRUPT_TEMP : eval_phrase(work, rec_u64(rec, 0), rec_u64(rec, 8), rec[16] != 0);
    case OP_NEAR_BEGIN: work->in_near = true; return CN_OK;
    case OP_NEAR_END:
        CN_TRY(prog_read(work, rec, 16, &eof));
        return eof ? CN_ERR_CORRUPT_TEMP : eval_near(work, rec_u64(rec, 0), rec_u64(rec, 8));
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
    struct entry entry;
    if (work->stack_open) {
        while (pc_stack_pop(&work->stack, &entry) == CN_OK) entry_drop(work, &entry);
        pc_stack_close(&work->stack);
    }
    if (work->or_open) sort_close(&work->or_sorter);
    if (work->parser_stack_open) pc_stack_close(&work->parser_stack);
    reader_close(&work->result);
    if (work->prog_reader_open) tmp_reader_close(&work->prog_reader);
    if (work->prog_open) tmp_stream_drop(&work->prog);
    if (work->tok_open) fts_tok_close(&work->tok);
    mem_slab_put(work->run.runtime, work->run.account, work->slab);
}

cn_status fts_query_open(struct fts_query *query, struct exec_ctx *exec, const struct cat_index *index,
                         const val_ref *text, bool plain, struct base_error *err)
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
    work->text = *text;
    work->err = err;
    ((struct qstate *)(void *)query->state)->work = work;
    cn_status status = fts_tok_open(&work->tok, &spec, &work->run);
    work->tok_open = status == CN_OK;
    if (status == CN_OK) status = tmp_stream_create(&work->run, TMP_REWINDABLE, &work->prog);
    work->prog_open = status == CN_OK;
    if (status == CN_OK) status = pc_stack_open(&work->stack, &work->run, sizeof(struct entry));
    work->stack_open = status == CN_OK;
    if (status == CN_OK)
        status = fts_stat_read(&work->point, work->txn, &work->run, index, FTS_STAT_DOCS, 0, &work->n_docs);
    if (status == CN_OK)
        status = fts_stat_read(&work->point, work->txn, &work->run, index, FTS_STAT_TOKENS, 0, &work->total_tokens);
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

static cn_status hit_owner(struct qwork *work, struct fts_hit *hit)
{
    uint8_t key[FTS_KEY_MAX];
    uint32_t len = 0;
    bool found = false;
    uint64_t tokens;
    CN_TRY(fts_point_read(&work->point, work->txn, &work->run, FMT_KS_FT_DOC, &work->index,
                          fts_key_doc(key, &work->index, hit->doc), work->value, sizeof work->value, &len, &found));
    if (!found) return CN_ERR_CORRUPT_PAGE;
    return fts_doc_decode(work->value, len, &hit->element, &hit->owner, &tokens);
}

/* Different properties of one owner can have nonconsecutive document ids after an update. */
static cn_status owner_step(struct qwork *work)
{
    for (uint32_t i = 0; i < 256 && !work->result.eof; i++) {
        struct fts_hit hit = {.doc = rec_u64(work->result.rec, 0)};
        CN_TRY(hit_owner(work, &hit));
        uint8_t key[8], data[VAL_XACC36_BYTES + sizeof hit];
        put_u64(key, 0, hit.owner);
        memcpy(data, work->result.rec + 8, VAL_XACC36_BYTES);
        memcpy(data + VAL_XACC36_BYTES, &hit, sizeof hit);
        CN_TRY(sort_put(work, &work->or_sorter, key, sizeof key, data, sizeof data));
        CN_TRY(reader_next(&work->result));
    }
    if (work->result.eof) {
        bool ready;
        CN_TRY(sort_finish_step(&work->or_sorter, &ready));
        if (ready) work->phase = PHASE_READY;
    }
    return CN_OK;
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

cn_status fts_query_next(struct fts_query *query, struct sch_wait_desc *, struct fts_hit *out)
{
    struct qwork *work = work_of(query);
    CN_ASSERT(work->phase == PHASE_READY);
    struct val_xacc36 sum;
    if (work->or_open) {
        cn_slice key, payload;
        CN_TRY(sort_next(&work->or_sorter, &key, &payload));
        if (payload.len != VAL_XACC36_BYTES + sizeof *out) return CN_ERR_CORRUPT_TEMP;
        memcpy(out, payload.ptr + VAL_XACC36_BYTES, sizeof *out);
        val_xacc_decode(payload.ptr, &sum);
    } else {
        if (work->result.eof) return CN_EOF;
        *out = (struct fts_hit){.doc = rec_u64(work->result.rec, 0)};
        CN_TRY(hit_owner(work, out));
        val_xacc_decode(work->result.rec + 8, &sum);
        CN_TRY(reader_next(&work->result));
    }
    out->score = val_xacc_round(&sum);
    return CN_OK;
}

void fts_query_close(struct fts_query *query)
{
    struct qwork *work = work_of(query);
    if (work != nullptr) work_free(work);
    memset(query, 0, sizeof *query);
}
