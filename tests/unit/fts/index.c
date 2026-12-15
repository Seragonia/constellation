/* The index's maintenance over the real store and transaction manager: documents, postings and counters after changes
 * inside one flush window and across statements, cut terms that share a key, deletes and label changes; builds over
 * existing data answer as the maintained index does. */
#include <math.h>
#include <stdio.h>

#include "exec.h"
#include "fts_internal.h"
#include "store_internal.h"
#include "txn_test.h"
#include "vec.h"

#include "cn_test.h"

// The fixture's index id lies past the ids interned names take, so a named index never shares its keys.
enum : uint64_t { G = 100, INDEX_ID = 1u << 20, LONG_REPEATS = 33000, LARGE_POSTING_MAX = 40000 };

static struct txn_test index_test;
static struct store_iter iter;
static struct cat_index def;
static uint8_t spec_bytes[FTS_SPEC_MAX];

static cn_status test_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    return txn_test_publish((struct txn_test *)(void *)ckpt, txn);
}

static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) SwitchToThread();
}

static struct txn *begin_stmt(void)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(index_test.mgr, 0, nullptr, 1, &txn) != CN_OK || txn_stmt_begin(txn, true, &stmt_no) != CN_OK)
        return nullptr;
    return store_index_register(txn, &index_test.b.ctx, CAT_INDEX_FTS, &def) == CN_OK ? txn : nullptr;
}

/* Flushes the statement's index, ends it and commits; a failed flush rolls back, so the fixture still closes. */
static bool end_commit(struct txn *txn)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status;
    while ((status = store_index_flush(txn, &wst, &wait, &index_test.b.ctx)) == CN_WAIT) spin(&wait);
    if (status == CN_OK) return txn_stmt_end(txn, CN_OK) == CN_OK && txn_test_commit(&index_test, txn) == CN_OK;
    (void)txn_stmt_end(txn, status);
    txn_rollback(txn);
    return false;
}

static uint64_t intern(struct txn *txn, uint16_t keyspace, uint8_t kind, uint64_t index, const char *text, size_t len)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, len}};
    uint64_t id = 0;
    cn_status status;
    while ((status = store_intern_n(txn, &wst, &wait, keyspace, kind, keyspace == FMT_KS_NAMES ? 0 : G, index, &val, 1,
                                    &id)) == CN_WAIT)
        spin(&wait);
    return status == CN_OK ? id : 0;
}

static bool set_value(struct txn *txn, uint64_t owner_node, uint64_t prop_id, const val_ref *val)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = owner_node};
    cn_status status;
    while ((status = store_prop_set(txn, &wst, &wait, &owner, prop_id, val)) == CN_WAIT) spin(&wait);
    return status == CN_OK;
}

static bool set_text(struct txn *txn, uint64_t owner_node, uint64_t prop_id, const char *text, size_t len)
{
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, len}};
    return set_value(txn, owner_node, prop_id, text != nullptr ? &val : nullptr);
}

/* The visible stored bytes at one logical key of the index, in a static copy; false when absent. */
static bool raw_is_lob;

static bool read_raw(struct txn *txn, uint16_t keyspace, const uint8_t *key, uint32_t len, cn_slice *out)
{
    static uint8_t copy[FMT_INLINE_VALUE_MAX];
    uint8_t high[64];
    memcpy(high, key, len);
    high[len] = 0;
    if (store_iter_open(&iter, txn, &index_test.b.ctx, keyspace, G, INDEX_ID, (cn_slice){key, len},
                        (cn_slice){high, len + 1}, nullptr) != CN_OK)
        return false;
    const struct store_rows *rows = nullptr;
    bool found = store_iter_next_rows(&iter, &rows) == CN_OK && rows->n == 1;
    raw_is_lob = found && rows->row[0].value_is_lob;
    if (found) memcpy(copy, rows->row[0].value.ptr, rows->row[0].value.len);
    *out = (cn_slice){copy, found ? rows->row[0].value.len : 0};
    store_iter_close(&iter);
    return found;
}

/* The same, decoded as a value encoding. */
static bool read_key(struct txn *txn, uint16_t keyspace, const uint8_t *key, uint32_t len, val_ref *out)
{
    cn_slice raw;
    base_cursor cur;
    if (!read_raw(txn, keyspace, key, len, &raw)) return false;
    cur = (base_cursor){raw.ptr, raw.ptr + raw.len};
    return val_decode(&cur, out);
}

static uint32_t key_of(uint8_t *buf, uint16_t keyspace, const uint64_t *parts, uint32_t n, int stat_at)
{
    base_wcursor cur = {buf, buf + 64};
    CN_ASSERT(base_wr_u8(&cur, (uint8_t)(keyspace >> 8)) && base_wr_u8(&cur, (uint8_t)keyspace));
    CN_ASSERT(base_wr_u64be(&cur, G) && base_wr_u64be(&cur, INDEX_ID));
    for (uint32_t i = 0; i < n; i++)
        CN_ASSERT((int)i == stat_at ? base_wr_u8(&cur, (uint8_t)parts[i]) : base_wr_u64be(&cur, parts[i]));
    return (uint32_t)(cur.p - buf);
}

static int64_t stat(struct txn *txn, uint8_t which, uint64_t term)
{
    uint8_t key[64];
    val_ref val;
    uint32_t len = key_of(key, FMT_KS_FT_STAT, (const uint64_t[]){which, term}, 2, 0);
    return read_key(txn, FMT_KS_FT_STAT, key, len, &val) ? val.u.i : 0;
}

static uint64_t doc_of(struct txn *txn, uint64_t owner_node, uint64_t prop_id)
{
    uint8_t key[64];
    base_wcursor cur = {key, key + 64};
    CN_ASSERT(base_wr_u8(&cur, FMT_KS_FT_OWNER >> 8) && base_wr_u8(&cur, (uint8_t)FMT_KS_FT_OWNER));
    CN_ASSERT(base_wr_u64be(&cur, G) && base_wr_u64be(&cur, INDEX_ID) && base_wr_u8(&cur, FMT_TAG_NODE));
    CN_ASSERT(base_wr_u64be(&cur, owner_node) && base_wr_u64be(&cur, prop_id));
    cn_slice raw;
    uint64_t doc = 0;
    base_cursor value;
    if (!read_raw(txn, FMT_KS_FT_OWNER, key, (uint32_t)(cur.p - key), &raw)) return 0;
    value = (base_cursor){raw.ptr, raw.ptr + raw.len};
    return base_rd_u64le(&value, &doc) && base_cursor_remaining(&value) == 0 ? doc : UINT64_MAX;
}

/* Whether term's posting in doc holds exactly positions[0..n); n 0 for none. */
static bool posting_is(struct txn *txn, uint64_t term, uint64_t doc, const uint64_t *positions, uint32_t n)
{
    uint8_t key[64];
    val_ref val;
    cn_slice raw;
    uint32_t len = key_of(key, FMT_KS_FT_POST, (const uint64_t[]){term, doc}, 2, -1);
    if (!read_raw(txn, FMT_KS_FT_POST, key, len, &raw)) return n == 0;
    base_cursor value = {raw.ptr, raw.ptr + raw.len};
    if (raw_is_lob) {
        static uint8_t large[LARGE_POSTING_MAX];
        lob_loc loc;
        if (store_row_lob(txn, raw, &loc) != CN_OK || loc.lob.inner_tag != FMT_TAG_BYTES) return false;
        val_ref body = {.tag = FMT_TAG_LOB_REF};
        memcpy(body.u.raw, &loc, sizeof loc);
        struct val_reader reader;
        size_t len_read = 0;
        if (val_reader_open(&reader, &body, &index_test.b.ctx) != CN_OK) return false;
        for (uint32_t got = 0; len_read < sizeof large; len_read += got) {
            const cn_status status =
                val_reader_read(&reader, large + len_read, (uint32_t)(sizeof large - len_read), &got);
            if (status == CN_EOF) break;
            if (status != CN_OK) return false;
        }
        val = (val_ref){.tag = FMT_TAG_BYTES, .u.s = {large, len_read}};
    } else if (!val_decode(&value, &val)) {
        return false;
    }
    base_cursor cur = {val.u.s.ptr, val.u.s.ptr + val.u.s.len};
    struct fmt_posting_head head;
    if (val.tag != FMT_TAG_BYTES || !fmt_posting_head_decode(&cur, &head) || head.tf != n || head.position_count != n)
        return false;
    uint64_t pos = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t delta = 0;
        if (!base_rd_leb128(&cur, &delta)) return false;
        pos = i == 0 ? delta : pos + delta;
        if (pos != positions[i]) return false;
    }
    return base_cursor_remaining(&cur) == 0;
}

static void constant_hash(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool last, uint8_t out[16])
{
    if (last) memset(out, 0x5A, 16);
}

static uint64_t node, prop, nodes[4];

/* The graph, a node labelled Doc and the index over its text property. */
static void setup_body(void *, uint32_t, int *failed)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const cn_slice dname = {(const uint8_t *)"default", 7}, gname = {(const uint8_t *)"g", 1};
    const struct base_src dsrc = base_src_slice(&dname), gsrc = base_src_slice(&gname);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    CN_CHECK(txn_system_begin(index_test.mgr, &sys) == CN_OK && txn_stmt_begin(sys, true, &sys_stmt) == CN_OK);
    CN_CHECK(store_graph_create(sys, &wst, &wait, &dsrc, 200) == CN_OK);
    CN_CHECK(txn_stmt_end(sys, CN_OK) == CN_OK && txn_test_publish(&index_test, sys) == CN_OK);
    txn_system_end(sys);
    memset(&wst, 0, sizeof wst);
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    CN_CHECK(txn_begin(index_test.mgr, 0, nullptr, 1, &txn) == CN_OK && txn_stmt_begin(txn, true, &stmt_no) == CN_OK);
    CN_CHECK(store_stmt_open(txn, &index_test.b.ctx) == CN_OK);
    cn_status status;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK);
    memset(&wst, 0, sizeof wst);
    uint64_t label = intern(txn, FMT_KS_NAMES, FMT_NAME_LABEL, 0, "Doc", 3);
    prop = intern(txn, FMT_KS_NAMES, FMT_NAME_PROPERTY, 0, "text", 4);
    uint64_t labels = 0;
    memset(&wst, 0, sizeof wst);
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, &label, 1, &labels)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK);
    memset(&wst, 0, sizeof wst);
    for (uint32_t i = 0; i < 4; i++) {
        memset(&wst, 0, sizeof wst);
        while ((status = store_node_create(txn, &wst, &wait, G, labels, &nodes[i])) == CN_WAIT) spin(&wait);
        CN_CHECK(status == CN_OK);
    }
    node = nodes[0];
    CN_CHECK(label != 0 && prop != 0 && txn_stmt_end(txn, CN_OK) == CN_OK &&
             txn_test_commit(&index_test, txn) == CN_OK);
    def.label = label;
    def.props[0] = prop;
}

static void window_body(void *, uint32_t, int *failed)
{
    struct txn *txn = nullptr;

    // A -> B -> C in one window leaves only C: its postings, and counters as if A and B never were.
    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    CN_CHECK(set_text(txn, node, prop, "alpha beta alpha", 16) && set_text(txn, node, prop, "beta zeta", 9) &&
             set_text(txn, node, prop, "gamma delta gamma", 17));
    CN_CHECK(end_commit(txn));
    txn = begin_stmt();
    uint64_t alpha = intern(txn, FMT_KS_FT_TERM, 0, INDEX_ID, "alpha", 5);
    uint64_t gamma = intern(txn, FMT_KS_FT_TERM, 0, INDEX_ID, "gamma", 5);
    uint64_t delta = intern(txn, FMT_KS_FT_TERM, 0, INDEX_ID, "delta", 5);
    uint64_t doc = doc_of(txn, node, prop);
    CN_CHECK(doc != 0 && stat(txn, FTS_STAT_DOCS, 0) == 1 && stat(txn, FTS_STAT_TOKENS, 0) == 3);
    CN_CHECK(posting_is(txn, gamma, doc, (const uint64_t[]){0, 2}, 2) &&
             posting_is(txn, delta, doc, (const uint64_t[]){1}, 1));
    CN_CHECK(stat(txn, FTS_STAT_DF, gamma) == 1 && stat(txn, FTS_STAT_DF, alpha) == 0);
    // A later statement replaces the text: the old postings go, the new ones come.
    CN_CHECK(set_text(txn, node, prop, "delta", 5));
    CN_CHECK(end_commit(txn));
    txn = begin_stmt();
    uint64_t doc2 = doc_of(txn, node, prop);
    CN_CHECK(doc2 != 0 && doc2 != doc && stat(txn, FTS_STAT_DOCS, 0) == 1 && stat(txn, FTS_STAT_TOKENS, 0) == 1);
    CN_CHECK(posting_is(txn, gamma, doc, nullptr, 0) && posting_is(txn, delta, doc, nullptr, 0));
    CN_CHECK(posting_is(txn, delta, doc2, (const uint64_t[]){0}, 1));
    CN_CHECK(stat(txn, FTS_STAT_DF, gamma) == 0 && stat(txn, FTS_STAT_DF, delta) == 1);
    // Removing the text removes the document and its counters.
    CN_CHECK(set_text(txn, node, prop, nullptr, 0) && end_commit(txn));
    txn = begin_stmt();
    CN_CHECK(doc_of(txn, node, prop) == 0 && stat(txn, FTS_STAT_DOCS, 0) == 0 && stat(txn, FTS_STAT_TOKENS, 0) == 0);
    CN_CHECK(posting_is(txn, delta, doc2, nullptr, 0) && stat(txn, FTS_STAT_DF, delta) == 0);
    CN_CHECK(end_commit(txn));
}

static void collision_body(void *, uint32_t, int *failed)
{
    struct txn *txn = nullptr;

    // Two 500-byte terms with one cut key get their own ids and postings.
    static char longs[952];
    memset(longs, 'k', sizeof longs);
    longs[499] = 'x';
    longs[500] = ' ';
    longs[951] = 'y';
    void (*saved)(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool, uint8_t[16]) = fmt_key_hash;
    fmt_key_hash = constant_hash;
    txn = begin_stmt();
    CN_CHECK(set_text(txn, node, prop, longs, sizeof longs) && end_commit(txn));
    txn = begin_stmt();
    uint64_t first = intern(txn, FMT_KS_FT_TERM, 0, INDEX_ID, longs, 500);
    uint64_t second = intern(txn, FMT_KS_FT_TERM, 0, INDEX_ID, longs + 501, 451);
    uint64_t doc3 = doc_of(txn, node, prop);
    CN_CHECK(first != 0 && second != 0 && first != second);
    CN_CHECK(posting_is(txn, first, doc3, (const uint64_t[]){0}, 1) &&
             posting_is(txn, second, doc3, (const uint64_t[]){1}, 1));
    CN_CHECK(stat(txn, FTS_STAT_DF, first) == 1 && stat(txn, FTS_STAT_DF, second) == 1);
    CN_CHECK(set_text(txn, node, prop, nullptr, 0) && end_commit(txn));
    fmt_key_hash = saved;
    txn = begin_stmt();
    CN_CHECK(posting_is(txn, first, doc3, nullptr, 0) && posting_is(txn, second, doc3, nullptr, 0));
    CN_CHECK(stat(txn, FTS_STAT_DF, first) == 0 && stat(txn, FTS_STAT_DF, second) == 0 && end_commit(txn));
}

/* 33,000 positions of one term take more than the 32 KiB position buffer, so the posting's positions spill. */
static void long_posting_body(void *, uint32_t, int *failed)
{
    static uint64_t positions[LONG_REPEATS];
    static struct val_builder builder;
    val_ref text;
    bool built = val_builder_init(&builder, &index_test.b.ctx, FMT_TAG_STRING) == CN_OK;
    for (uint32_t i = 0; i < LONG_REPEATS; i++) {
        positions[i] = i;
        built = built && val_builder_append(&builder, (cn_slice){(const uint8_t *)"a ", 2}) == CN_OK;
    }
    built = built && val_builder_finish(&builder, &text) == CN_OK && text.tag == FMT_TAG_LOB_REF;
    val_builder_close(&builder);
    CN_CHECK(built);
    struct txn *txn = begin_stmt();
    CN_CHECK(set_value(txn, node, prop, &text) && end_commit(txn));
    lob_drop_temp(&index_test.b.ctx, (const lob_loc *)(const void *)text.u.raw);
    txn = begin_stmt();
    uint64_t term = intern(txn, FMT_KS_FT_TERM, 0, INDEX_ID, "a", 1), doc = doc_of(txn, node, prop);
    // Checked after the statement ends, so a failure leaves no transaction open.
    const bool written = term != 0 && doc != 0 && posting_is(txn, term, doc, positions, LONG_REPEATS) &&
                         stat(txn, FTS_STAT_TOKENS, 0) == LONG_REPEATS && stat(txn, FTS_STAT_DF, term) == 1;
    CN_CHECK(set_text(txn, node, prop, nullptr, 0) && end_commit(txn));
    CN_CHECK(written);
    txn = begin_stmt();
    CN_CHECK(posting_is(txn, term, doc, nullptr, 0) && stat(txn, FTS_STAT_DF, term) == 0 && end_commit(txn));
}

enum : uint32_t { HITS_MAX = 16 };
struct hits {
    uint64_t owner[HITS_MAX];
    double score[HITS_MAX];
    uint32_t n;
};

static cn_status query_on(struct txn *txn, const struct cat_index *index, const char *text, bool plain,
                          struct hits *out)
{
    static struct fts_query query;
    struct exec_ctx exec = {.run = index_test.b.ctx, .txn = txn};
    struct base_error err = {0};
    const val_ref value = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
    *out = (struct hits){0};
    CN_TRY(fts_query_open(&query, &exec, index, &value, plain, &err));
    cn_status status = CN_OK;
    for (bool ready = false; status == CN_OK && !ready;) status = fts_query_step(&query, nullptr, &ready);
    struct fts_hit hit;
    while (status == CN_OK && (status = fts_query_next(&query, nullptr, &hit)) == CN_OK && out->n < HITS_MAX) {
        out->owner[out->n] = hit.owner;
        out->score[out->n++] = hit.score;
    }
    fts_query_close(&query);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status query_run(struct txn *txn, const char *text, bool plain, struct hits *out)
{
    return query_on(txn, &def, text, plain, out);
}

/* Whether the hits are exactly the listed nodes, by index into nodes[], in id order. */
static bool hits_are(const struct hits *hits, const uint32_t *which, uint32_t n)
{
    if (hits->n != n) return false;
    for (uint32_t i = 0; i < n; i++)
        if (hits->owner[i] != nodes[which[i]]) return false;
    return true;
}

static double weights(uint64_t df_a, uint64_t df_b, uint64_t doc_tokens)
{
    struct val_xacc36 sum = {0};
    val_xacc_add(&sum, fts_bm25(4, 19, df_a, 1, doc_tokens));
    val_xacc_add(&sum, fts_bm25(4, 19, df_b, 1, doc_tokens));
    return val_xacc_round(&sum);
}

/* Four documents and every operator against hand-checked results and BM25 sums. */
static void query_body(void *, uint32_t, int *failed)
{
    static const char *const texts[4] = {"the quick brown fox", "quick fox jumps over the lazy dog",
                                         "brown dog dutch made", "lazy brown fox quick"};
    struct txn *txn = begin_stmt();
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(set_text(txn, nodes[i], prop, texts[i], strlen(texts[i])));
    CN_CHECK(end_commit(txn));
    txn = begin_stmt();
    struct hits hits;
    CN_CHECK(query_run(txn, "quick fox", true, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0, 1, 3}, 3));
    CN_CHECK(query_run(txn, "quick AND dog", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){1}, 1));
    CN_CHECK(hits.score[0] == weights(3, 2, 7));
    CN_CHECK(query_run(txn, "brown OR dog", false, &hits) == CN_OK &&
             hits_are(&hits, (const uint32_t[]){0, 1, 2, 3}, 4));
    CN_CHECK(query_run(txn, "(quick OR fox) AND (dog OR brown)", false, &hits) == CN_OK &&
             hits_are(&hits, (const uint32_t[]){0, 1, 3}, 3));
    CN_CHECK(query_run(txn, "fox NOT lazy", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0}, 1));
    CN_CHECK(query_run(txn, "\"brown fox\"", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0, 3}, 2));
    CN_CHECK(hits.score[0] == weights(3, 3, 4));
    CN_CHECK(query_run(txn, "\"fox brown\"", false, &hits) == CN_OK && hits.n == 0);
    CN_CHECK(query_run(txn, "qu*", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0, 1, 3}, 3));
    CN_CHECK(query_run(txn, "d*", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){1, 2}, 2));
    CN_CHECK(hits.score[1] == weights(2, 1, 4));
    CN_CHECK(query_run(txn, "\"brown f\"*", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0, 3}, 2));
    CN_CHECK(query_run(txn, "NEAR(lazy dog, 1)", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){1}, 1));
    CN_CHECK(query_run(txn, "NEAR(quick dog, 2)", false, &hits) == CN_OK && hits.n == 0);
    CN_CHECK(query_run(txn, "NOT fox", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){2}, 1));
    CN_CHECK(hits.score[0] == 0.0 && !signbit(hits.score[0]));
    CN_CHECK(query_run(txn, "dutch-made", true, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){2}, 1));
    CN_CHECK(query_run(txn, "zebra", false, &hits) == CN_OK && hits.n == 0);
    CN_CHECK(set_text(txn, nodes[0], prop, "a b a b c", 9));
    CN_CHECK(end_commit(txn));
    txn = begin_stmt();
    CN_CHECK(query_run(txn, "\"a b a\"", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0}, 1));
    CN_CHECK(query_run(txn, "\"a a\"", false, &hits) == CN_OK && hits.n == 0);
    CN_CHECK(query_run(txn, "!!!", true, &hits) == CN_OK && hits.n == 0);
    CN_CHECK(end_commit(txn));
}

/* A 3,000-byte term's dictionary row is large; the whole word and prefixes shorter and longer than the 400-byte cut
 * read it. */
static void large_term_body(void *, uint32_t, int *failed)
{
    static char text[3000 + 6], query[1000 + 3];
    memset(text, 'k', 3000);
    memcpy(text + 3000, " short", 6);
    // Past the inline limit a text is a large value.
    static struct val_builder builder;
    val_ref value;
    bool built = val_builder_init(&builder, &index_test.b.ctx, FMT_TAG_STRING) == CN_OK &&
                 val_builder_append(&builder, (cn_slice){(const uint8_t *)text, sizeof text}) == CN_OK &&
                 val_builder_finish(&builder, &value) == CN_OK && value.tag == FMT_TAG_LOB_REF;
    val_builder_close(&builder);
    CN_CHECK(built);
    struct txn *txn = begin_stmt();
    CN_CHECK(set_value(txn, nodes[0], prop, &value) && end_commit(txn));
    lob_drop_temp(&index_test.b.ctx, (const lob_loc *)(const void *)value.u.raw);
    txn = begin_stmt();
    struct hits hits;
    const bool short_hit = query_run(txn, "kk*", false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0}, 1);
    memset(query, 'k', 1000);
    memcpy(query + 1000, "*", 2);
    const bool long_hit = query_run(txn, query, false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0}, 1);
    memcpy(query + 999, "z*", 3);
    const bool long_miss = query_run(txn, query, false, &hits) == CN_OK && hits.n == 0;
    text[3000] = 0;
    const bool whole_hit = query_run(txn, text, false, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0}, 1);
    CN_CHECK(set_text(txn, nodes[0], prop, nullptr, 0) && end_commit(txn));
    CN_CHECK(whole_hit);
    CN_CHECK(short_hit);
    CN_CHECK(long_hit);
    CN_CHECK(long_miss);
}

/* ---- label changes ---- */

/* Dropping the label an index covers removes the node's document though its text stays; adding it back adds a new
 * one. A snapshot taken before each change keeps its view. */
static void label_body(void *, uint32_t, int *failed)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const uint64_t other = intern(txn, FMT_KS_NAMES, FMT_NAME_LABEL, 0, "Other", 5);
    uint64_t without = 0;
    cn_status status;
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, &other, 1, &without)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK && set_text(txn, node, prop, "quick fox", 9) && end_commit(txn));
    uint64_t with = 0;
    txn = begin_stmt();
    memset(&wst, 0, sizeof wst);
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, &def.label, 1, &with)) == CN_WAIT)
        spin(&wait);
    const uint64_t first = doc_of(txn, node, prop);
    CN_CHECK(status == CN_OK && first != 0 && end_commit(txn));

    struct txn *before = begin_stmt();
    txn = begin_stmt();
    CN_CHECK(before != nullptr && txn != nullptr);
    memset(&wst, 0, sizeof wst);
    while ((status = store_node_set_labels(txn, &wst, &wait, G, node, without)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK && end_commit(txn));
    struct hits hits;
    txn = begin_stmt();
    CN_CHECK(doc_of(txn, node, prop) == 0 && stat(txn, FTS_STAT_DOCS, 0) == 0 && stat(txn, FTS_STAT_TOKENS, 0) == 0);
    CN_CHECK(query_run(txn, "fox", true, &hits) == CN_OK && hits.n == 0 && end_commit(txn));
    CN_CHECK(query_run(before, "fox", true, &hits) == CN_OK && hits.n == 1 && hits.owner[0] == node);
    CN_CHECK(end_commit(before));

    before = begin_stmt();
    txn = begin_stmt();
    memset(&wst, 0, sizeof wst);
    while ((status = store_node_set_labels(txn, &wst, &wait, G, node, with)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK && end_commit(txn));
    txn = begin_stmt();
    const uint64_t again = doc_of(txn, node, prop);
    CN_CHECK(again != 0 && again != first && stat(txn, FTS_STAT_DOCS, 0) == 1 && stat(txn, FTS_STAT_TOKENS, 0) == 2);
    CN_CHECK(query_run(txn, "fox", true, &hits) == CN_OK && hits.n == 1 && hits.owner[0] == node);
    CN_CHECK(set_text(txn, node, prop, nullptr, 0) && end_commit(txn));
    CN_CHECK(query_run(before, "fox", true, &hits) == CN_OK && hits.n == 0 && end_commit(before));
}

/* ---- builds ---- */

enum : uint64_t { BUILT_A = 8, BUILT_B = 9, REL_INDEX = 10, REL_BUILT = 11, FILLER = 1500 };

/* The KS_TREEDIR rows and owner publication a checkpoint commit installs, as ckpt's leader would. */
static bool install_published(struct txn *txn)
{
    uint64_t owner = 0, n = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(txn, &owner, &n, &tree, &ctx);
    if (owner == 0 || n != 4) return false;
    for (uint64_t i = 0; i < n; i++) {
        uint16_t tag = 0;
        uint64_t graph = 0, index = 0;
        struct fmt_tree_ref ref;
        if (tree(ctx, i, &tag, &graph, &index, &ref) != CN_OK) return false;
        struct store_key key;
        store_key_treedir(&key, tag, graph, index);
        uint8_t val[64];
        base_wcursor out = {val, val + sizeof val};
        if (!fmt_tree_ref_encode(&ref, &out) ||
            bt_test_put(&index_test.b, &index_test.b.meta.tree, store_key_slice(&key),
                        (cn_slice){val, (size_t)(out.p - val)}, BT_PUT_UPSERT) != CN_OK)
            return false;
    }
    return bt_test_publish_owner(&index_test.b, owner) == CN_OK;
}

/* Builds index in a transaction of its own, published and committed as the checkpoint path would. */
static bool build_index(const struct cat_index *index)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(index_test.mgr, 0, nullptr, 1, &txn) != CN_OK) return false;
    static struct fts_build build;
    struct exec_ctx exec = {.run = index_test.b.ctx, .txn = txn};
    cn_status status = txn_stmt_begin(txn, true, &stmt_no);
    if (status == CN_OK) status = store_stmt_open(txn, &index_test.b.ctx);
    if (status == CN_OK) status = fts_build_open(&build, &exec, index);
    struct sch_wait_desc wait = {0};
    for (bool done = false; status == CN_OK && !done;) {
        status = fts_build_step(&build, &wait, &done);
        if (status == CN_WAIT) {
            spin(&wait);
            status = CN_OK;
        }
    }
    if (status == CN_OK && !install_published(txn)) status = CN_ERR_INTERNAL;
    // A failed build gives back its trees inside the statement; a published one keeps its references to the commit.
    if (status != CN_OK) fts_build_close(&build);
    status = txn_stmt_end(txn, status);
    if (status == CN_OK) status = txn_test_commit(&index_test, txn);
    if (status != CN_OK) txn_rollback(txn);
    fts_build_close(&build);
    return status == CN_OK;
}

/* Hits come in document order, which a build numbers in scan order: compared by owner. */
static void by_owner(struct hits *hits)
{
    for (uint32_t i = 1; i < hits->n; i++)
        for (uint32_t j = i; j > 0 && hits->owner[j - 1] > hits->owner[j]; j--) {
            const uint64_t owner = hits->owner[j];
            const double score = hits->score[j];
            hits->owner[j] = hits->owner[j - 1];
            hits->score[j] = hits->score[j - 1];
            hits->owner[j - 1] = owner;
            hits->score[j - 1] = score;
        }
}

static bool same_hits(struct txn *txn, const struct cat_index *left, const struct cat_index *right, const char *text,
                      bool plain, uint32_t want)
{
    struct hits lhs, rhs;
    if (query_on(txn, left, text, plain, &lhs) != CN_OK || query_on(txn, right, text, plain, &rhs) != CN_OK)
        return false;
    by_owner(&lhs);
    by_owner(&rhs);
    if (lhs.n != want || rhs.n != want) return false;
    // Bit-identical: equal values with the same sign.
    for (uint32_t i = 0; i < lhs.n; i++)
        if (lhs.owner[i] != rhs.owner[i] || lhs.score[i] != rhs.score[i] ||
            signbit(lhs.score[i]) != signbit(rhs.score[i]))
            return false;
    return true;
}

/* The KS_FT_POST rows of index from an unbounded iterator: all under its own prefix; lob_rows counts large ones. */
static uint64_t lob_rows;

static uint64_t posting_rows(struct txn *txn, uint64_t index, bool bounded)
{
    uint8_t low[18], high[19];
    base_wcursor cur = {low, low + sizeof low};
    CN_ASSERT(base_wr_u8(&cur, FMT_KS_FT_POST >> 8) && base_wr_u8(&cur, (uint8_t)FMT_KS_FT_POST) &&
              base_wr_u64be(&cur, G) && base_wr_u64be(&cur, index));
    memcpy(high, low, sizeof low);
    high[sizeof low] = 0xFF;
    if (store_iter_open(&iter, txn, &index_test.b.ctx, FMT_KS_FT_POST, G, index, (cn_slice){low, sizeof low},
                        (cn_slice){high, bounded ? sizeof high : 0}, nullptr) != CN_OK)
        return UINT64_MAX;
    uint64_t n = 0;
    const struct store_rows *rows = nullptr;
    cn_status status;
    lob_rows = 0;
    while ((status = store_iter_next_rows(&iter, &rows)) == CN_OK)
        for (uint32_t i = 0; i < rows->n; i++) {
            lob_rows += rows->row[i].value_is_lob;
            if (rows->row[i].key.len < sizeof low || memcmp(rows->row[i].key.ptr, low, sizeof low) != 0)
                return UINT64_MAX;
            n++;
        }
    store_iter_close(&iter);
    return status == CN_EOF ? n : UINT64_MAX;
}

static bool rel_value(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, uint64_t prop_id, const val_ref *val,
                      uint64_t *rel_id)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status;
    while ((status = store_rel_create(txn, &wst, &wait, G, src, type, dst, rel_id)) == CN_WAIT) spin(&wait);
    if (status != CN_OK) return false;
    const struct store_owner owner = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = G, .node = src, .type = type, .dst = dst, .rel_id = *rel_id};
    memset(&wst, 0, sizeof wst);
    while ((status = store_prop_set(txn, &wst, &wait, &owner, prop_id, val)) == CN_WAIT) spin(&wait);
    return status == CN_OK;
}

static bool rel_text(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, const char *text, uint64_t *rel_id)
{
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
    return rel_value(txn, src, type, dst, prop, &val, rel_id);
}

/* Two node indexes built one after the other and a relationship index, over text the maintained indexes also hold:
 * every query gives the same owners and bit-identical scores, and each built index keeps its own trees. */
static void build_body(void *, uint32_t, int *failed)
{
    static const char *const texts[3] = {"the quick brown fox", "quick fox jumps over the lazy dog",
                                         "brown dog dutch made"};
    static char large[FILLER * 7 + 21];
    char *end = large;
    for (uint32_t i = 0; i < FILLER; i++) end += sprintf(end, "filler ");
    memcpy(end, "lazy brown fox quick", 21);
    static struct val_builder builder;
    val_ref value;
    bool built = val_builder_init(&builder, &index_test.b.ctx, FMT_TAG_STRING) == CN_OK &&
                 val_builder_append(&builder, (cn_slice){(const uint8_t *)large, strlen(large)}) == CN_OK &&
                 val_builder_finish(&builder, &value) == CN_OK && value.tag == FMT_TAG_LOB_REF;
    val_builder_close(&builder);
    CN_CHECK(built);

    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const uint64_t cites = intern(txn, FMT_KS_NAMES, FMT_NAME_RTYPE, 0, "Cites", 5);
    const uint64_t likes = intern(txn, FMT_KS_NAMES, FMT_NAME_RTYPE, 0, "Likes", 5);
    struct cat_index rel_def = def, built_a = def, built_b = def;
    rel_def.id = rel_def.key_index = REL_INDEX;
    rel_def.element = CAT_ELEM_REL;
    rel_def.label = cites;
    struct cat_index rel_built = rel_def;
    rel_built.id = rel_built.key_index = REL_BUILT;
    built_a.id = built_a.key_index = BUILT_A;
    built_b.id = built_b.key_index = BUILT_B;
    CN_CHECK(store_index_register(txn, &index_test.b.ctx, CAT_INDEX_FTS, &rel_def) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(set_text(txn, nodes[i], prop, texts[i], strlen(texts[i])));
    CN_CHECK(set_value(txn, nodes[3], prop, &value));
    // Relationships of one source come before a later source's, whatever their ids; another type stays out.
    uint64_t rels[4];
    CN_CHECK(rel_text(txn, nodes[2], cites, nodes[1], "lazy dog fox", &rels[0]) &&
             rel_text(txn, nodes[0], cites, nodes[2], "brown dog", &rels[1]) &&
             rel_text(txn, nodes[0], cites, nodes[1], "quick fox", &rels[2]) &&
             rel_text(txn, nodes[1], likes, nodes[0], "quick quick", &rels[3]));
    CN_CHECK(end_commit(txn));
    lob_drop_temp(&index_test.b.ctx, (const lob_loc *)(const void *)value.u.raw);

    CN_CHECK(build_index(&built_a));
    CN_CHECK(build_index(&built_b));
    CN_CHECK(build_index(&rel_built));

    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    static const char *const plain[] = {"quick fox", "brown", "filler", "lazy dog", "the"};
    static const uint32_t plain_n[] = {3, 3, 1, 3, 2};
    static const char *const exprs[] = {"quick AND dog", "fox NOT lazy",      "\"brown fox\"",
                                        "qu*",           "NEAR(lazy dog, 1)", "NOT fox"};
    static const uint32_t exprs_n[] = {1, 1, 2, 3, 1, 1};
    for (uint32_t i = 0; i < sizeof plain / sizeof plain[0]; i++)
        CN_CHECK(same_hits(txn, &def, &built_a, plain[i], true, plain_n[i]) &&
                 same_hits(txn, &def, &built_b, plain[i], true, plain_n[i]));
    for (uint32_t i = 0; i < sizeof exprs / sizeof exprs[0]; i++)
        CN_CHECK(same_hits(txn, &def, &built_a, exprs[i], false, exprs_n[i]) &&
                 same_hits(txn, &def, &built_b, exprs[i], false, exprs_n[i]));
    CN_CHECK(same_hits(txn, &rel_def, &rel_built, "dog", true, 2) &&
             same_hits(txn, &rel_def, &rel_built, "quick OR lazy", false, 2) &&
             same_hits(txn, &rel_def, &rel_built, "fox", true, 2));
    // Each built index has trees of its own; the maintained one has none.
    struct store_shape shape;
    CN_CHECK(store_tree_shape(txn, FMT_KS_FT_POST, G, BUILT_A, &shape) == CN_OK && shape.entries > 0);
    const uint64_t entries = shape.entries;
    CN_CHECK(store_tree_shape(txn, FMT_KS_FT_POST, G, BUILT_B, &shape) == CN_OK && shape.entries == entries);
    CN_CHECK(store_tree_shape(txn, FMT_KS_FT_POST, G, INDEX_ID, &shape) == CN_OK && shape.entries == 0);
    const uint64_t maintained = posting_rows(txn, INDEX_ID, true);
    CN_CHECK(maintained == entries && posting_rows(txn, BUILT_B, false) == entries);
    // The filler's posting is a large value in the built tree.
    CN_CHECK(posting_rows(txn, BUILT_A, false) == entries && lob_rows == 1);
    CN_CHECK(end_commit(txn));
}

/* ---- vector index builds ---- */

/* An f64 vector value in body. */
static val_ref f64_vector(const double *values, uint32_t dims, uint8_t *body)
{
    base_wcursor cur = {body, body + 64};
    CN_ASSERT(base_wr_u8(&cur, VEC_F64) && base_wr_u32le(&cur, dims));
    for (uint32_t i = 0; i < dims; i++) {
        uint64_t bits = 0;
        memcpy(&bits, &values[i], sizeof bits);
        CN_ASSERT(base_wr_u64le(&cur, bits));
    }
    return (val_ref){.tag = FMT_TAG_VECTOR, .u.s = {body, (size_t)(cur.p - body)}};
}

static cn_status vec_build_run(const struct cat_index *index, struct base_error *err)
{
    struct txn *txn = begin_stmt();
    if (txn == nullptr) return CN_ERR_INTERNAL;
    static struct vec_build build;
    struct exec_ctx exec = {.run = index_test.b.ctx, .txn = txn};
    exec.run.error = err;
    cn_status status = vec_build_open(&build, &exec, index);
    for (bool done = false; status == CN_OK && !done;) status = vec_build_step(&build, nullptr, &done);
    vec_build_close(&build);
    (void)end_commit(txn);
    return status;
}

/* A vector index build skips nulls and other values, and names the owner of the first bad vector of each kind. */
static void vec_build_body(void *, uint32_t, int *failed)
{
    static const double good[2] = {1, 2}, zero[2] = {0, 0}, three[3] = {1, 2, 3};
    const double nan[2] = {1, __builtin_nan("")};
    uint8_t bodies[4][64];
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const uint64_t emb = intern(txn, FMT_KS_NAMES, FMT_NAME_PROPERTY, 0, "emb", 3);
    const val_ref vector = f64_vector(good, 2, bodies[0]);
    CN_CHECK(set_value(txn, nodes[0], emb, &vector) && set_text(txn, nodes[1], emb, "not a vector", 12) &&
             end_commit(txn));
    struct vec_spec spec = {.dims = 2, .elem = VEC_F64, .metric = VEC_COSINE};
    uint8_t spec_out[VEC_SPEC_BYTES];
    CN_CHECK(vec_spec_encode(&spec, spec_out) == CN_OK);
    const struct cat_index vec_def = {.id = 20,
                                      .graph = G,
                                      .label = def.label,
                                      .props = {emb},
                                      .spec = {spec_out, VEC_SPEC_BYTES},
                                      .index_kind = CAT_INDEX_VEC,
                                      .element = CAT_ELEM_NODE,
                                      .n_props = 1};
    static struct base_error err;
    CN_CHECK(vec_build_run(&vec_def, &err) == CN_OK);
    const val_ref bad[3] = {f64_vector(nan, 2, bodies[1]), f64_vector(zero, 2, bodies[2]),
                            f64_vector(three, 3, bodies[3])};
    char want[64];
    snprintf(want, sizeof want, "node %llu", (unsigned long long)nodes[3]);
    for (uint32_t i = 0; i < 3; i++) {
        txn = begin_stmt();
        CN_CHECK(set_value(txn, nodes[3], emb, &bad[i]) && end_commit(txn));
        err = (struct base_error){0};
        CN_CHECK(vec_build_run(&vec_def, &err) == CN_ERR_ARGUMENT && strstr(err.message, want) != nullptr);
    }
}

/* ---- the approximate index's splits and merges ---- */

enum : uint64_t { REBAL_INDEX = 40, REBAL_NODES = 2600, REBAL_KEPT = 100, REBAL_CENT_MAX = 64 };

static struct cat_index rebal_def;
static uint64_t rebal_nodes[REBAL_NODES];

static struct txn *begin_vec_stmt(void)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(index_test.mgr, 0, nullptr, 1, &txn) != CN_OK || txn_stmt_begin(txn, true, &stmt_no) != CN_OK)
        return nullptr;
    return store_index_register(txn, &index_test.b.ctx, CAT_INDEX_VEC, &rebal_def) == CN_OK ? txn : nullptr;
}

/* The rows of one of the index's keyspaces, each handed to fn with its key past the index id. */
static bool ivf_each(struct txn *txn, uint16_t keyspace, bool (*fn)(void *, const uint8_t *, size_t), void *arg)
{
    uint8_t low[18];
    base_wcursor cur = {low, low + sizeof low};
    CN_ASSERT(base_wr_u8(&cur, (uint8_t)(keyspace >> 8)) && base_wr_u8(&cur, (uint8_t)keyspace) &&
              base_wr_u64be(&cur, G) && base_wr_u64be(&cur, REBAL_INDEX));
    static struct store_iter rows_iter;
    if (store_iter_open(&rows_iter, txn, &index_test.b.ctx, keyspace, G, REBAL_INDEX, (cn_slice){low, sizeof low},
                        (cn_slice){0}, nullptr) != CN_OK)
        return false;
    cn_status status = CN_OK;
    bool ok = true;
    while (ok && status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&rows_iter, &rows);
        for (uint32_t i = 0; ok && status == CN_OK && i < rows->n; i++)
            ok = rows->row[i].key.len > 18 && fn(arg, rows->row[i].key.ptr + 18, rows->row[i].key.len - 18);
    }
    store_iter_close(&rows_iter);
    return ok && status == CN_EOF;
}

static uint64_t be64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value = value << 8 | bytes[i];
    return value;
}

/* Centroids by level and id. */
struct cents {
    uint64_t n, roots, ids[REBAL_CENT_MAX];
};

static bool cent_seen(void *arg, const uint8_t *rest, size_t len)
{
    struct cents *cents = arg;
    if (len != 17 || cents->n == REBAL_CENT_MAX) return false;
    cents->roots += rest[0] == 0;
    cents->ids[cents->n++] = be64(rest + 9);
    return true;
}

/* Lists: the rows, the largest list, the rows of the root's list, and whether each list's centroid exists and each
 * member's owner row names its list. */
struct lists {
    struct txn *txn;
    const struct cents *cents;
    uint64_t rows, largest, run, run_cluster, in_root;
    bool owners_agree;
};

static bool owner_cluster(struct txn *txn, uint64_t node_id, uint64_t *cluster)
{
    uint8_t key[27];
    base_wcursor cur = {key, key + sizeof key};
    CN_ASSERT(base_wr_u8(&cur, 0x04) && base_wr_u8(&cur, 0x13) && base_wr_u64be(&cur, G) &&
              base_wr_u64be(&cur, REBAL_INDEX) && base_wr_u8(&cur, FMT_TAG_NODE) && base_wr_u64be(&cur, node_id));
    uint8_t high[28];
    memcpy(high, key, sizeof key);
    high[27] = 0;
    static struct store_iter owner_iter;
    if (store_iter_open(&owner_iter, txn, &index_test.b.ctx, FMT_KS_VEC_OWNER, G, REBAL_INDEX,
                        (cn_slice){key, sizeof key}, (cn_slice){high, sizeof high}, nullptr) != CN_OK)
        return false;
    const struct store_rows *rows = nullptr;
    bool found = store_iter_next_rows(&owner_iter, &rows) == CN_OK && rows->n == 1 &&
                 rows->row[0].value.len == FMT_VEC_OWNER_ROW_BYTES;
    if (found) {
        base_cursor in = {rows->row[0].value.ptr, rows->row[0].value.ptr + rows->row[0].value.len};
        struct fmt_vec_owner_row row;
        found = fmt_vec_owner_row_decode(&in, &row) && row.vec == node_id;
        *cluster = row.cluster;
    }
    store_iter_close(&owner_iter);
    return found;
}

static bool list_seen(void *arg, const uint8_t *rest, size_t len)
{
    struct lists *lists = arg;
    if (len != 16) return false;
    const uint64_t cluster = be64(rest), vec = be64(rest + 8);
    bool known = false;
    for (uint64_t i = 0; i < lists->cents->n; i++) known = known || lists->cents->ids[i] == cluster;
    uint64_t owned = 0;
    lists->owners_agree = lists->owners_agree && known && owner_cluster(lists->txn, vec, &owned) && owned == cluster;
    lists->run = lists->rows != 0 && cluster == lists->run_cluster ? lists->run + 1 : 1;
    lists->run_cluster = cluster;
    lists->largest = lists->run > lists->largest ? lists->run : lists->largest;
    lists->in_root += cluster == 1;
    lists->rows++;
    return true;
}

static bool ivf_shape(struct cents *cents, struct lists *lists)
{
    struct txn *txn = nullptr;
    if (txn_begin(index_test.mgr, 0, nullptr, 1, &txn) != CN_OK) return false;
    *cents = (struct cents){0};
    *lists = (struct lists){.txn = txn, .cents = cents, .owners_agree = true};
    const bool ok =
        ivf_each(txn, FMT_KS_VEC_CENT, cent_seen, cents) && ivf_each(txn, FMT_KS_VEC_LIST, list_seen, lists);
    txn_rollback(txn);
    return ok;
}

static val_ref rebal_vector(uint64_t i, uint8_t *body)
{
    // Two far groups, the odd nodes around (1000, 1000), each a grid of distinct points.
    const double base = (double)(i % 2) * 1000, at = (double)(i / 2);
    const double values[2] = {base + fmod(at, 40), base + floor(at / 40)};
    return f64_vector(values, 2, body);
}

/* An index declared empty takes 2,600 vectors in one statement: its root leaf splits at the flush, so the root's list
 * is empty, every list is under SPLIT_AT and has its centroid, and every owner row names its list. Then all but 100 of
 * the odd group's vectors go: their leaves fall below MERGE_AT and merge until one centroid fewer is left at least,
 * with every vector still listed once. */
static void rebal_body(void *, uint32_t, int *failed)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint8_t body[64];
    cn_status status;
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const uint64_t emb = intern(txn, FMT_KS_NAMES, FMT_NAME_PROPERTY, 0, "emb", 3);
    uint64_t labels = 0;
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, &def.label, 1, &labels)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK);
    for (uint64_t i = 0; i < REBAL_NODES; i++) {
        memset(&wst, 0, sizeof wst);
        while ((status = store_node_create(txn, &wst, &wait, G, labels, &rebal_nodes[i])) == CN_WAIT) spin(&wait);
        CN_CHECK(status == CN_OK);
    }
    CN_CHECK(end_commit(txn));
    const struct vec_spec spec = {.dims = 2, .elem = VEC_F64, .metric = VEC_L2SQ, .flags = VEC_SPEC_APPROX};
    static uint8_t spec_out[VEC_SPEC_BYTES];
    CN_CHECK(vec_spec_encode(&spec, spec_out) == CN_OK);
    rebal_def = (struct cat_index){.id = REBAL_INDEX,
                                   .key_index = REBAL_INDEX,
                                   .graph = G,
                                   .label = def.label,
                                   .props = {emb},
                                   .spec = {spec_out, VEC_SPEC_BYTES},
                                   .index_kind = CAT_INDEX_VEC,
                                   .element = CAT_ELEM_NODE,
                                   .n_props = 1};
    txn = begin_vec_stmt();
    CN_CHECK(txn != nullptr);
    for (uint64_t i = 0; i < REBAL_NODES; i++) {
        const val_ref vector = rebal_vector(i, body);
        CN_CHECK(set_value(txn, rebal_nodes[i], emb, &vector));
    }
    CN_CHECK(end_commit(txn));
    static struct cents cents;
    static struct lists lists;
    CN_CHECK(ivf_shape(&cents, &lists));
    CN_CHECK(cents.roots == 1 && cents.n > 2 && lists.in_root == 0 && lists.rows == REBAL_NODES);
    CN_CHECK(lists.largest <= 2000 && lists.owners_agree);
    const uint64_t split_cents = cents.n;

    txn = begin_vec_stmt();
    CN_CHECK(txn != nullptr);
    const val_ref none = {.tag = FMT_TAG_NULL};
    for (uint64_t i = 1; i < REBAL_NODES - 2 * REBAL_KEPT; i += 2) CN_CHECK(set_value(txn, rebal_nodes[i], emb, &none));
    CN_CHECK(end_commit(txn));
    CN_CHECK(ivf_shape(&cents, &lists));
    CN_CHECK(cents.roots == 1 && cents.n < split_cents && lists.in_root == 0);
    CN_CHECK(lists.rows == REBAL_NODES / 2 + REBAL_KEPT && lists.owners_agree);
}

/* ---- the search procedures ---- */

static struct exec_funcs *funcs;

enum : uint32_t { ROWS_MAX = 8 };
struct proc_rows {
    struct exec_proc_sink sink; /* first: take_row finds the rows from it */
    val_ref value[ROWS_MAX][2];
    uint32_t n, refused;
};

/* Refuses each row once, so the procedure resumes after CN_PENDING. */
static cn_status take_row(struct exec_proc_sink *sink, const val_ref *values, uint32_t n)
{
    struct proc_rows *rows = (struct proc_rows *)(void *)sink;
    if (rows->refused == rows->n) {
        rows->refused++;
        return CN_PENDING;
    }
    if (rows->n == ROWS_MAX || n > 2) return CN_ERR_INTERNAL;
    for (uint32_t i = 0; i < n; i++) rows->value[rows->n][i] = values[i];
    rows->n++;
    return CN_OK;
}

/* CALL name(args) through the registry until it ends, as ProcedureCall drives it. */
static cn_status call_proc(struct txn *txn, const char *name, const val_ref *args, uint32_t n, struct proc_rows *out)
{
    const struct func_entry *entry = nullptr;
    CN_TRY(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, n, &entry));
    static uint8_t state[EXEC_PROC_STATE_BYTES];
    static struct base_error err;
    memset(state, 0, sizeof state);
    *out = (struct proc_rows){.sink = {.row = take_row, .state = state, .graph = G}};
    struct sch_wait_desc wait = {0};
    struct exec_ctx exec = {.run = index_test.b.ctx, .txn = txn, .wait = &wait};
    exec.run.error = &err;
    // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the procedure's pointer
    exec_proc_fn *call = (exec_proc_fn *)(uintptr_t)entry->impl;
    cn_status status;
    while ((status = call(&exec, args, n, &out->sink)) == CN_PENDING || status == CN_WAIT)
        if (status == CN_WAIT) spin(&wait);
    if (status != CN_OK && out->sink.cleanup != nullptr) out->sink.cleanup(&exec, state);
    return status;
}

/* The catalog entry of an index named name over prop_id of label, on element; its id. */
static uint64_t put_index(struct txn *txn, uint8_t cat, uint8_t kind, uint8_t element, uint64_t label, const char *name,
                          uint64_t prop_id, cn_slice spec)
{
    const uint64_t id = intern(txn, FMT_KS_NAMES, FMT_NAME_SCHEMA, 0, name, strlen(name));
    uint8_t body[1 + 8 * 3 + 4 + 8 + 2 + 64], key[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, cat};
    base_wcursor out = {body, body + sizeof body};
    const bool ok = id != 0 && base_wr_u8(&out, 0) && base_wr_u64le(&out, G) && base_wr_u64le(&out, label) &&
                    base_wr_u64le(&out, id) && base_wr_u8(&out, kind) && base_wr_u8(&out, element) &&
                    base_wr_u8(&out, 0) && base_wr_u8(&out, 1) && base_wr_u64le(&out, prop_id) &&
                    base_wr_u16le(&out, (uint16_t)spec.len) && base_wr_bytes(&out, spec.ptr, spec.len);
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_BYTES, .u.s = {body, (size_t)(out.p - body)}};
    return ok && store_put(txn, &wst, &wait, (cn_slice){key, sizeof key}, &val) == CN_OK ? id : 0;
}

/* Score descending, then owner ascending: the procedures' order. */
static void by_rank(struct hits *hits)
{
    for (uint32_t i = 1; i < hits->n; i++)
        for (uint32_t j = i; j > 0; j--) {
            const bool before = hits->score[j] > hits->score[j - 1] ||
                                (hits->score[j] == hits->score[j - 1] && hits->owner[j] < hits->owner[j - 1]);
            if (!before) break;
            const uint64_t owner = hits->owner[j];
            const double score = hits->score[j];
            hits->owner[j] = hits->owner[j - 1];
            hits->score[j] = hits->score[j - 1];
            hits->owner[j - 1] = owner;
            hits->score[j - 1] = score;
        }
}

static bool is_node(const val_ref *value, uint64_t want)
{
    uint64_t ids[2] = {0};
    for (uint32_t i = 0; i < 2; i++)
        for (uint32_t byte = 0; byte < 8; byte++) ids[i] |= (uint64_t)value->u.raw[8 * i + byte] << (8 * byte);
    return value->tag == FMT_TAG_NODE && ids[0] == G && ids[1] == want;
}

static bool is_rel(const val_ref *value, uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id)
{
    const uint64_t want[5] = {G, src, type, dst, rel_id};
    bool same = value->tag == FMT_TAG_RELATIONSHIP;
    for (uint32_t i = 0; same && i < 5; i++) {
        uint64_t id = 0;
        for (uint32_t byte = 0; byte < 8; byte++) id |= (uint64_t)value->u.raw[8 * i + byte] << (8 * byte);
        same = id == want[i];
    }
    return same;
}

/* fts.search and fts.query return the index's hits by score then owner, cut at limit; fts.count counts a query's. */
static bool search_matches(struct txn *txn, const struct cat_index *index, const char *proc, const char *text,
                           int64_t limit)
{
    struct hits want;
    struct proc_rows rows;
    const bool plain = strcmp(proc, "fts.search") == 0;
    if (query_on(txn, index, text, plain, &want) != CN_OK) return false;
    by_rank(&want);
    const val_ref args[3] = {{.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"docs", 4}},
                             {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}},
                             {.tag = FMT_TAG_INTEGER, .u.i = limit}};
    if (call_proc(txn, proc, args, 3, &rows) != CN_OK) return false;
    const uint32_t n = (uint64_t)limit < want.n ? (uint32_t)limit : want.n;
    bool same = rows.n == n;
    for (uint32_t i = 0; same && i < n; i++)
        same = is_node(&rows.value[i][0], want.owner[i]) && rows.value[i][1].tag == FMT_TAG_FLOAT &&
               rows.value[i][1].u.f == want.score[i];
    // fts.count takes an expression, as fts.query does.
    if (plain || !same) return same;
    return call_proc(txn, "fts.count", args, 2, &rows) == CN_OK && rows.n == 1 &&
           rows.value[0][0].tag == FMT_TAG_INTEGER && rows.value[0][0].u.i == (int64_t)want.n;
}

static void fts_proc_body(void *, uint32_t, int *failed)
{
    static const char *const texts[4] = {"apple banana", "banana cherry", "apple apple cherry", "durian"};
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(set_text(txn, nodes[i], prop, texts[i], strlen(texts[i])));
    struct cat_index docs = def;
    docs.id = docs.key_index =
        put_index(txn, CAT_FT_INDEX, CAT_INDEX_FTS, CAT_ELEM_NODE, def.label, "docs", prop, def.spec);
    const uint64_t cites = intern(txn, FMT_KS_NAMES, FMT_NAME_RTYPE, 0, "Cites", 5);
    uint64_t rels[2];
    CN_CHECK(rel_text(txn, nodes[0], cites, nodes[1], "apple pie", &rels[0]) &&
             rel_text(txn, nodes[2], cites, nodes[0], "apple apple", &rels[1]));
    struct cat_index notes = def;
    notes.element = CAT_ELEM_REL;
    notes.label = cites;
    notes.id = notes.key_index =
        put_index(txn, CAT_FT_INDEX, CAT_INDEX_FTS, CAT_ELEM_REL, cites, "notes", prop, def.spec);
    CN_CHECK(docs.id != 0 && notes.id != 0 && end_commit(txn) && build_index(&docs) && build_index(&notes));
    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    CN_CHECK(search_matches(txn, &docs, "fts.search", "apple cherry", 2));
    CN_CHECK(search_matches(txn, &docs, "fts.search", "apple banana cherry durian", 8));
    CN_CHECK(search_matches(txn, &docs, "fts.search", "banana", 0));
    CN_CHECK(search_matches(txn, &docs, "fts.query", "apple OR NOT durian", 8));
    CN_CHECK(search_matches(txn, &docs, "fts.query", "\"apple cherry\" OR durian", 1));
    struct proc_rows rows;
    const val_ref docs_name = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"docs", 4}};
    const val_ref nope = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"nope", 4}};
    const val_ref text = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"apple", 5}};
    const val_ref bad[3][3] = {{nope, text, {.tag = FMT_TAG_INTEGER, .u.i = 1}},
                               {docs_name, text, {.tag = FMT_TAG_INTEGER, .u.i = -1}},
                               {docs_name,
                                {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"apple AND", 9}},
                                {.tag = FMT_TAG_INTEGER, .u.i = 1}}};
    CN_CHECK(call_proc(txn, "fts.search", bad[0], 3, &rows) == CN_ERR_ARGUMENT &&
             call_proc(txn, "fts.search", bad[1], 3, &rows) == CN_ERR_ARGUMENT &&
             call_proc(txn, "fts.query", bad[2], 3, &rows) == CN_ERR_SYNTAX);
    // A relationship index returns relationships, the one with apple twice first.
    const val_ref by_note[3] = {
        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"notes", 5}}, text, {.tag = FMT_TAG_INTEGER, .u.i = 5}};
    CN_CHECK(call_proc(txn, "fts.search", by_note, 3, &rows) == CN_OK && rows.n == 2 &&
             is_rel(&rows.value[0][0], nodes[2], cites, nodes[0], rels[1]) &&
             is_rel(&rows.value[1][0], nodes[0], cites, nodes[1], rels[0]) &&
             rows.value[0][1].u.f > rows.value[1][1].u.f);
    // A search after a write in the same statement sees it once the statement's indexes are flushed.
    CN_CHECK(store_index_register(txn, &index_test.b.ctx, CAT_INDEX_FTS, &docs) == CN_OK &&
             set_text(txn, nodes[3], prop, "zebra", 5));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status;
    while ((status = store_index_flush(txn, &wst, &wait, &index_test.b.ctx)) == CN_WAIT) spin(&wait);
    const val_ref zebra[3] = {
        docs_name, {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"zebra", 5}}, {.tag = FMT_TAG_INTEGER, .u.i = 5}};
    CN_CHECK(status == CN_OK && call_proc(txn, "fts.search", zebra, 3, &rows) == CN_OK && rows.n == 1 &&
             is_node(&rows.value[0][0], nodes[3]));
    CN_CHECK(end_commit(txn));
}

struct list_sink {
    struct val_sink base;
    uint8_t bytes[2048];
    uint32_t len;
};

static cn_status list_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct list_sink *out = (struct list_sink *)sink;
    if (n > sizeof out->bytes - out->len) return CN_ERR_ARGUMENT;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static struct list_sink items_sink;

/* An inline list of n items in body; items_sink keeps the item encodings. */
static val_ref item_list(const val_ref *items, uint32_t n, uint8_t *body, uint32_t cap)
{
    items_sink = (struct list_sink){.base.write = list_write};
    for (uint32_t i = 0; i < n; i++) CN_ASSERT(val_encode(&items[i], &items_sink.base) == CN_OK);
    base_wcursor cur = {body, body + cap};
    CN_ASSERT(base_wr_leb128(&cur, n) && base_wr_leb128(&cur, items_sink.len) &&
              base_wr_bytes(&cur, items_sink.bytes, items_sink.len));
    return (val_ref){.tag = FMT_TAG_LIST, .u.s = {body, (size_t)(cur.p - body)}};
}

/* vector.search_exact by distance then node, ties included, and vector.search_approx giving the same rows, for a
 * vector or a list of numbers; a relationship index gives relationships. */
static void vec_proc_body(void *, uint32_t, int *failed)
{
    static const double coords[4][2] = {{1, 0}, {0, 1}, {1, 1}, {3, 3}}, origin[2] = {1, 0};
    uint8_t bodies[5][64];
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const uint64_t emb = intern(txn, FMT_KS_NAMES, FMT_NAME_PROPERTY, 0, "emb", 3);
    for (uint32_t i = 0; i < 4; i++) {
        const val_ref vector = f64_vector(coords[i], 2, bodies[i]);
        CN_CHECK(set_value(txn, nodes[i], emb, &vector));
    }
    const struct vec_spec spec = {.dims = 2, .elem = VEC_F64, .metric = VEC_COSINE};
    uint8_t spec_out[VEC_SPEC_BYTES];
    CN_CHECK(vec_spec_encode(&spec, spec_out) == CN_OK);
    const cn_slice spec_slice = {spec_out, VEC_SPEC_BYTES};
    const uint64_t cites = intern(txn, FMT_KS_NAMES, FMT_NAME_RTYPE, 0, "Cites", 5);
    uint64_t rels[3];
    uint8_t rel_bodies[3][64];
    for (uint32_t i = 0; i < 3; i++) {
        const val_ref vector = f64_vector(coords[i], 2, rel_bodies[i]);
        CN_CHECK(rel_value(txn, nodes[i], cites, nodes[i + 1], emb, &vector, &rels[i]));
    }
    CN_CHECK(put_index(txn, CAT_VEC_INDEX, CAT_INDEX_VEC, CAT_ELEM_NODE, def.label, "vecs", emb, spec_slice) != 0 &&
             put_index(txn, CAT_VEC_INDEX, CAT_INDEX_VEC, CAT_ELEM_REL, cites, "edges", emb, spec_slice) != 0 &&
             end_commit(txn));
    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const val_ref query = f64_vector(origin, 2, bodies[4]);
    const val_ref doc = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"Doc", 3}};
    const val_ref emb_name = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"emb", 3}};
    const val_ref sq_l2 = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"l2", 2}};
    const val_ref cosine = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"cosine", 6}};
    const val_ref three = {.tag = FMT_TAG_INTEGER, .u.i = 3};
    struct proc_rows rows;
    const val_ref by_l2[5] = {doc, emb_name, query, three, sq_l2};
    CN_CHECK(call_proc(txn, "vector.search_exact", by_l2, 5, &rows) == CN_OK && rows.n == 3 &&
             is_node(&rows.value[0][0], nodes[0]) && rows.value[0][1].u.f == 0 &&
             is_node(&rows.value[1][0], nodes[2]) && rows.value[1][1].u.f == 1 &&
             is_node(&rows.value[2][0], nodes[1]) && rows.value[2][1].u.f == 2);
    // Nodes 2 and 3 point the same way: an exact tie, ordered by node id.
    const double tied = 1 - 1 / sqrt(2);
    const val_ref by_cosine[5] = {doc, emb_name, query, three, cosine};
    CN_CHECK(call_proc(txn, "vector.search_exact", by_cosine, 5, &rows) == CN_OK && rows.n == 3 &&
             is_node(&rows.value[0][0], nodes[0]) && is_node(&rows.value[1][0], nodes[2]) &&
             is_node(&rows.value[2][0], nodes[3]) && fabs(rows.value[1][1].u.f - tied) < 1e-15 &&
             rows.value[1][1].u.f == rows.value[2][1].u.f);
    static struct proc_rows approx;
    const val_ref by_index[3] = {{.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"vecs", 4}}, query, three};
    CN_CHECK(call_proc(txn, "vector.search_approx", by_index, 3, &approx) == CN_OK && approx.n == rows.n);
    for (uint32_t i = 0; i < rows.n; i++)
        CN_CHECK(memcmp(approx.value[i][0].u.raw, rows.value[i][0].u.raw, 16) == 0 &&
                 approx.value[i][1].u.f == rows.value[i][1].u.f);
    // The list [1, 0.0] is the same query; a string item is refused, and so is a large list of 130 numbers.
    static uint8_t list_body[2048];
    const val_ref one_zero[2] = {{.tag = FMT_TAG_INTEGER, .u.i = 1}, {.tag = FMT_TAG_FLOAT, .u.f = 0}};
    const val_ref by_list[3] = {by_index[0], item_list(one_zero, 2, list_body, sizeof list_body), three};
    CN_CHECK(call_proc(txn, "vector.search_approx", by_list, 3, &approx) == CN_OK && approx.n == rows.n);
    for (uint32_t i = 0; i < rows.n; i++)
        CN_CHECK(memcmp(approx.value[i][0].u.raw, rows.value[i][0].u.raw, 16) == 0 &&
                 approx.value[i][1].u.f == rows.value[i][1].u.f);
    const val_ref one_name[2] = {one_zero[0], doc};
    const val_ref not_number[3] = {by_index[0], item_list(one_name, 2, list_body, sizeof list_body), three};
    CN_CHECK(call_proc(txn, "vector.search_approx", not_number, 3, &approx) == CN_ERR_ARGUMENT);
    static val_ref many[130];
    for (uint32_t i = 0; i < 130; i++) many[i] = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = i};
    (void)item_list(many, 130, list_body, sizeof list_body);
    static struct val_builder builder;
    val_ref large;
    CN_CHECK(val_builder_init(&builder, &index_test.b.ctx, FMT_TAG_LIST) == CN_OK &&
             val_builder_append(&builder, (cn_slice){items_sink.bytes, items_sink.len}) == CN_OK &&
             val_builder_finish(&builder, &large) == CN_OK && large.tag == FMT_TAG_LOB_REF);
    val_builder_close(&builder);
    const val_ref too_long[3] = {by_index[0], large, three};
    CN_CHECK(call_proc(txn, "vector.search_approx", too_long, 3, &approx) == CN_ERR_ARGUMENT);
    lob_drop_temp(&index_test.b.ctx, (const lob_loc *)(const void *)large.u.raw);
    const val_ref by_edge[3] = {{.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"edges", 5}}, query, three};
    CN_CHECK(call_proc(txn, "vector.search_approx", by_edge, 3, &approx) == CN_OK && approx.n == 3 &&
             is_rel(&approx.value[0][0], nodes[0], cites, nodes[1], rels[0]) &&
             is_rel(&approx.value[1][0], nodes[2], cites, nodes[3], rels[2]) &&
             is_rel(&approx.value[2][0], nodes[1], cites, nodes[2], rels[1]) && approx.value[0][1].u.f == 0);
    const val_ref nowhere[5] = {
        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"Nope", 4}}, emb_name, query, three, sq_l2};
    const val_ref bad_metric[5] = {doc, emb_name, query, three, emb_name};
    CN_CHECK(call_proc(txn, "vector.search_exact", nowhere, 5, &rows) == CN_OK && rows.n == 0 &&
             call_proc(txn, "vector.search_exact", bad_metric, 5, &rows) == CN_ERR_ARGUMENT);
    CN_CHECK(end_commit(txn));
}

/* Every search procedure is registered once, and only the approximate one says so in its name. */
static void names_body(void *, uint32_t, int *failed)
{
    static const char *const want[] = {"fts.search", "fts.query", "fts.count", "vector.search_exact",
                                       "vector.search_approx"};
    uint32_t seen = 0;
    for (uint32_t id = 0;; id++) {
        const struct func_entry *entry = exec_func_get(funcs, id);
        if (entry == nullptr) break;
        const cn_slice name = {(const uint8_t *)entry->name, entry->name_len};
        const bool search =
            (name.len > 4 && memcmp(name.ptr, "fts.", 4) == 0) || (name.len > 7 && memcmp(name.ptr, "vector.", 7) == 0);
        if (!search) continue;
        bool known = false;
        for (uint32_t i = 0; i < 5; i++)
            if (strlen(want[i]) == name.len && memcmp(want[i], name.ptr, name.len) == 0) {
                known = (seen & 1u << i) == 0;
                seen |= 1u << i;
            }
        const bool approx = strstr(entry->name, "approx") != nullptr;
        CN_CHECK(known && entry->kind == FUNC_PROCEDURE_TABLE && entry->impl != nullptr &&
                 approx == (strcmp(entry->name, "vector.search_approx") == 0));
    }
    CN_CHECK(seen == 31);
}

/* Deleting a node removes its document, its postings and its share of every counter; the other document stays. */
static void owner_delete_body(void *, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr && set_text(txn, nodes[0], prop, "red fox", 7) && set_text(txn, nodes[1], prop, "fox", 3) &&
             end_commit(txn));
    txn = begin_stmt();
    const uint64_t red = intern(txn, FMT_KS_FT_TERM, 0, INDEX_ID, "red", 3);
    const uint64_t fox = intern(txn, FMT_KS_FT_TERM, 0, INDEX_ID, "fox", 3);
    const uint64_t doc = doc_of(txn, nodes[0], prop);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status;
    while ((status = store_node_delete(txn, &wst, &wait, G, nodes[0], false)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK && end_commit(txn));
    txn = begin_stmt();
    struct hits hits;
    CN_CHECK(doc != 0 && doc_of(txn, nodes[0], prop) == 0 && posting_is(txn, red, doc, nullptr, 0) &&
             posting_is(txn, fox, doc, nullptr, 0));
    CN_CHECK(stat(txn, FTS_STAT_DF, red) == 0 && stat(txn, FTS_STAT_DF, fox) == 1 && stat(txn, FTS_STAT_DOCS, 0) == 1 &&
             stat(txn, FTS_STAT_TOKENS, 0) == 1);
    CN_CHECK(query_run(txn, "fox OR red", true, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){1}, 1));
    CN_CHECK(end_commit(txn));
}

/* A covered write to an index of another tokenizer version fails with CN_ERR_INDEX_VERSION and changes nothing; reads
 * of the data go on, and the index answers again once its version is the binary's. */
static void version_write_body(void *, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr && set_text(txn, nodes[0], prop, "red fox", 7) && end_commit(txn));
    spec_bytes[0]++;
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = nodes[1]};
    const val_ref text = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"fox", 3}};
    for (uint32_t round = 0; round < 2; round++) {
        txn = begin_stmt();
        cn_status status;
        if (round == 0)
            while ((status = store_prop_set(txn, &wst, &wait, &owner, prop, &text)) == CN_WAIT) spin(&wait);
        else
            while ((status = store_node_delete(txn, &wst, &wait, G, nodes[0], false)) == CN_WAIT) spin(&wait);
        CN_CHECK(status == CN_ERR_INDEX_VERSION);
        (void)txn_stmt_end(txn, status);
        txn_rollback(txn);
        memset(&wst, 0, sizeof wst);
    }
    spec_bytes[0]--;
    txn = begin_stmt();
    struct hits hits;
    CN_CHECK(doc_of(txn, nodes[1], prop) == 0 && stat(txn, FTS_STAT_DOCS, 0) == 1);
    CN_CHECK(query_run(txn, "fox", true, &hits) == CN_OK && hits_are(&hits, (const uint32_t[]){0}, 1));
    CN_CHECK(end_commit(txn));
}

/* An OR of 10,000 terms, 9,997 of them absent, goes through the combining sorter and gives the documents and scores of
 * the OR of the three present ones, which the cursor merge evaluates. */
static void or_many_body(void *, uint32_t, int *failed)
{
    static const char *const texts[4] = {"alpha beta", "beta gamma gamma", "delta", "alpha gamma delta"};
    struct txn *txn = begin_stmt();
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(set_text(txn, nodes[i], prop, texts[i], strlen(texts[i])));
    CN_CHECK(end_commit(txn));
    static char many[10000 * 12];
    size_t len = (size_t)snprintf(many, sizeof many, "alpha OR beta OR gamma");
    for (uint32_t i = 0; i < 9997; i++) len += (size_t)snprintf(many + len, sizeof many - len, " OR zz%u", i);
    txn = begin_stmt();
    struct hits few, lots;
    CN_CHECK(query_run(txn, "alpha OR beta OR gamma", false, &few) == CN_OK &&
             hits_are(&few, (const uint32_t[]){0, 1, 3}, 3));
    CN_CHECK(query_run(txn, many, false, &lots) == CN_OK && lots.n == few.n);
    for (uint32_t i = 0; i < few.n; i++) CN_CHECK(lots.owner[i] == few.owner[i] && lots.score[i] == few.score[i]);
    CN_CHECK(end_commit(txn));
}

static void run_with_index(int *failed, buf_test_body *body)
{
    struct txn_test *test = &index_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    mem_account funcs_account = 0;
    CN_CHECK(mem_account_open(test->b.s.base.runtime, 1, 1, &funcs_account) == CN_OK &&
             exec_funcs_open(&funcs, test->b.s.base.runtime, funcs_account) == CN_OK && fts_register(funcs) == CN_OK &&
             vec_register(funcs) == CN_OK);
    static const _Atomic(uint32_t) no_cancel;
    test->b.ctx.cancel = &no_cancel;
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    const struct fts_tok_spec spec = {.kind = FTS_TOK_UNICODE61, .remove_diacritics = 1};
    uint32_t spec_len = 0;
    CN_CHECK(fts_spec_encode(&spec, spec_bytes, &spec_len) == CN_OK);
    def = (struct cat_index){.id = INDEX_ID,
                             .key_index = INDEX_ID,
                             .graph = G,
                             .spec = {spec_bytes, spec_len},
                             .index_kind = CAT_INDEX_FTS,
                             .element = CAT_ELEM_NODE,
                             .n_props = 1};
    CN_CHECK(buf_test_run(&test->b.s.base, 1, setup_body, nullptr));
    const bool passed = buf_test_run(&test->b.s.base, 1, body, nullptr);
    store_close(store);
    exec_funcs_close(funcs);
    mem_account_close(test->b.s.base.runtime, funcs_account);
    txn_test_stop(test);
    CN_CHECK(passed);
}

CN_TEST(u_fts_procedures)
{
    run_with_index(failed, fts_proc_body);
}

CN_TEST(u_vec_procedures)
{
    run_with_index(failed, vec_proc_body);
}

CN_TEST(u_search_names_lint)
{
    run_with_index(failed, names_body);
}

CN_TEST(u_vec_build_check)
{
    run_with_index(failed, vec_build_body);
}

CN_TEST(u_vec_rebalance)
{
    run_with_index(failed, rebal_body);
}

CN_TEST(u_fts_label_change)
{
    run_with_index(failed, label_body);
}

CN_TEST(u_fts_two_indexes_publish)
{
    run_with_index(failed, build_body);
}

CN_TEST(u_fts_plain_query_text)
{
    run_with_index(failed, query_body);
}

CN_TEST(u_fts_token_window)
{
    run_with_index(failed, window_body);
}

static void resume_body(void *arg, uint32_t worker, int *failed)
{
    store_test_install_waits = 1;
    window_body(arg, worker, failed);
    uint32_t waits = store_test_install_waits - 1;
    store_test_install_waits = 0;
    CN_CHECK(waits >= 20);
}

CN_TEST(u_fts_change_resume)
{
    run_with_index(failed, resume_body);
}

CN_TEST(u_fts_cut_term_collision)
{
    run_with_index(failed, collision_body);
}

CN_TEST(u_fts_long_posting)
{
    run_with_index(failed, long_posting_body);
}

CN_TEST(u_fts_large_term_prefix)
{
    run_with_index(failed, large_term_body);
}

CN_TEST(u_fts_owner_delete)
{
    run_with_index(failed, owner_delete_body);
}

CN_TEST(u_fts_version_write)
{
    run_with_index(failed, version_write_body);
}

CN_TEST(u_fts_or_many_terms)
{
    run_with_index(failed, or_many_body);
}

/* ---- store drain ---- */

typedef cn_status fts_maint_fn(struct store *, const struct run_ctx *, struct store_maint *, struct sch_wait_desc *);

enum : uint32_t { MAINT_CALLS_MAX = 100000, ANSWER_QUERIES = 5 };
static struct store_maint maint;

/* One call of step, waiting out CN_WAIT; the task's state stays in maint for the next call. */
static cn_status maint_call(fts_maint_fn *step)
{
    struct sch_wait_desc wait = {0};
    cn_status status;
    while ((status = step(index_test.env.store, &index_test.b.ctx, &maint, &wait)) == CN_WAIT) spin(&wait);
    return status;
}

/* Calls step until it returns CN_EOF; progress counts the calls that did work, CN_ERR_BUSY is retried. maint must
 * be zeroed before the first call. */
static cn_status maint_until_eof(fts_maint_fn *step, uint32_t *progress)
{
    cn_status status = CN_OK;
    *progress = 0;
    for (uint32_t calls = 0; calls < MAINT_CALLS_MAX; calls++) {
        status = maint_call(step);
        if (status == CN_OK) {
            (*progress)++;
        } else if (status == CN_ERR_BUSY) {
            SwitchToThread();
        } else {
            break;
        }
    }
    store_maint_drop(&maint);
    return status;
}

static const char *const answer_texts[ANSWER_QUERIES] = {"quick", "brown OR dog", "\"brown fox\"", "qu*",
                                                         "lazy AND fox"};

/* Each answer query on index, its hits in owner order; false when one fails or finds nothing. */
static bool answers_of(struct txn *txn, const struct cat_index *index, struct hits *out)
{
    for (uint32_t q = 0; q < ANSWER_QUERIES; q++) {
        if (query_on(txn, index, answer_texts[q], false, &out[q]) != CN_OK || out[q].n == 0) return false;
        by_owner(&out[q]);
    }
    return true;
}

/* Whether two answer sets have the same owners and bit-identical scores. */
static bool answers_equal(const struct hits *lhs, const struct hits *rhs)
{
    for (uint32_t q = 0; q < ANSWER_QUERIES; q++) {
        if (lhs[q].n != rhs[q].n) return false;
        for (uint32_t i = 0; i < lhs[q].n; i++)
            if (lhs[q].owner[i] != rhs[q].owner[i] || memcmp(&lhs[q].score[i], &rhs[q].score[i], sizeof(double)) != 0)
                return false;
    }
    return true;
}

static struct hits stats_before[ANSWER_QUERIES], stats_mid[ANSWER_QUERIES], stats_after[ANSWER_QUERIES];

/* BM25 answers before the drain, between the drain and the trim, and after the trim: the same bits each time. The
 * second statement rewrites two texts, so the delta holds versions for the drain to fold. */
static void stats_drain_body(void *, uint32_t, int *failed)
{
    static const char *const texts[4] = {"the quick brown fox", "quick fox jumps over the lazy dog",
                                         "brown dog dutch made", "lazy brown fox quick"};
    static const char rewrite_a[] = "quick brown quick dog", rewrite_b[] = "fox fox lazy";
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(set_text(txn, nodes[i], prop, texts[i], strlen(texts[i])));
    CN_CHECK(end_commit(txn));
    txn = begin_stmt();
    CN_CHECK(txn != nullptr && set_text(txn, nodes[1], prop, rewrite_a, sizeof rewrite_a - 1) &&
             set_text(txn, nodes[3], prop, rewrite_b, sizeof rewrite_b - 1) && end_commit(txn));

    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const bool before_ok = answers_of(txn, &def, stats_before);
    CN_CHECK(end_commit(txn) && before_ok);

    // One drain step that folds leaves its KS_DRAIN row for the trim.
    memset(&maint, 0, sizeof maint);
    CN_CHECK(maint_call(store_drain_step) == CN_OK);
    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const bool mid_ok = answers_of(txn, &def, stats_mid);
    CN_CHECK(end_commit(txn) && mid_ok && answers_equal(stats_before, stats_mid));

    uint32_t progress = 0;
    CN_CHECK(maint_until_eof(store_trim_step, &progress) == CN_EOF && progress > 0);
    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const bool after_ok = answers_of(txn, &def, stats_after);
    CN_CHECK(end_commit(txn) && after_ok && answers_equal(stats_before, stats_after));
}

/* ---- two indexes over the same data ---- */

enum : uint64_t { SECOND_INDEX = 12 };
static struct cat_index second;
static struct hits pair_before[2][ANSWER_QUERIES], pair_mid[2][ANSWER_QUERIES], pair_after[2][ANSWER_QUERIES];

/* A statement that writes both indexes: each registered index's flush runs at its end. */
static struct txn *begin_both(void)
{
    struct txn *txn = begin_stmt();
    if (txn == nullptr) return nullptr;
    if (store_index_register(txn, &index_test.b.ctx, CAT_INDEX_FTS, &second) == CN_OK) return txn;
    (void)txn_stmt_end(txn, CN_ERR_INTERNAL);
    txn_rollback(txn);
    return nullptr;
}

static bool both_answer(struct txn *txn, struct hits out[2][ANSWER_QUERIES])
{
    return answers_of(txn, &def, out[0]) && answers_of(txn, &second, out[1]);
}

static bool pair_equal(struct hits a[2][ANSWER_QUERIES], struct hits b[2][ANSWER_QUERIES])
{
    return answers_equal(a[0], b[0]) && answers_equal(a[1], b[1]);
}

/* Two full-text indexes over the same texts, both maintained: after a drain each answers as before and as the other
 * does, and after the trim too. */
static void two_indexes_body(void *, uint32_t, int *failed)
{
    static const char *const texts[4] = {"the quick brown fox", "quick fox jumps over the lazy dog",
                                         "brown dog dutch made", "lazy brown fox quick"};
    static const char rewrite_a[] = "quick brown quick dog", rewrite_b[] = "fox fox lazy";
    second = def;
    second.id = second.key_index = SECOND_INDEX;
    struct txn *txn = begin_both();
    CN_CHECK(txn != nullptr);
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(set_text(txn, nodes[i], prop, texts[i], strlen(texts[i])));
    CN_CHECK(end_commit(txn));
    txn = begin_both();
    CN_CHECK(txn != nullptr && set_text(txn, nodes[1], prop, rewrite_a, sizeof rewrite_a - 1) &&
             set_text(txn, nodes[3], prop, rewrite_b, sizeof rewrite_b - 1) && end_commit(txn));

    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const bool before_ok = both_answer(txn, pair_before);
    CN_CHECK(end_commit(txn) && before_ok && answers_equal(pair_before[0], pair_before[1]));

    // One drain step folds one base tree; the answers between it and the rest of the drain must not move either.
    memset(&maint, 0, sizeof maint);
    CN_CHECK(maint_call(store_drain_step) == CN_OK);
    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const bool mid_ok = both_answer(txn, pair_mid);
    CN_CHECK(end_commit(txn) && mid_ok && pair_equal(pair_before, pair_mid));

    uint32_t progress = 0;
    CN_CHECK(maint_until_eof(store_drain_step, &progress) == CN_EOF);
    txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const bool after_ok = both_answer(txn, pair_after);
    CN_CHECK(end_commit(txn) && after_ok && pair_equal(pair_before, pair_after));
}

CN_TEST(u_fts_stats_drain)
{
    run_with_index(failed, stats_drain_body);
}

CN_TEST(u_fts_two_indexes_reopen)
{
    run_with_index(failed, two_indexes_body);
}
