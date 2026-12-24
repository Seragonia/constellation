/* The write paths over a real delta and transaction manager, with a commit that stands in for ckpt's: interning,
 * graphs, nodes, relationships, properties, named graphs and the exact counts that they keep. */
#include <stdio.h>
#include <string.h>

#include "store_internal.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100 };

static struct txn_test write_test;

/* The stand-in commit: COMMIT_ONCE waits once and wakes itself, and COMMIT_HOLD waits until the test moves
 * hold_word. */
enum : uint32_t { COMMIT_NOW, COMMIT_ONCE, COMMIT_HOLD };
static _Atomic uint32_t commit_mode, commit_calls, commit_parked, hold_word;

static cn_status test_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *wait)
{
    struct txn_test *test = (struct txn_test *)(void *)ckpt;
    atomic_fetch_add(&commit_calls, 1);
    const uint32_t mode = atomic_exchange(&commit_mode, COMMIT_NOW);
    if (mode == COMMIT_NOW) return txn_test_publish(test, txn);
    sch_wait_arm(wait, &hold_word, atomic_load(&hold_word));
    if (mode == COMMIT_ONCE) {
        atomic_fetch_add(&hold_word, 1);
        sch_wake(test->env.sch, &hold_word);
    } else {
        atomic_store(&commit_parked, 1);
    }
    return CN_WAIT;
}

/* A body runs in one turn, so it waits for the interning task, on another worker, by spinning. */
static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) cn_test_yield();
}

static struct txn *begin_stmt(struct txn_test *test)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(test->mgr, 0, nullptr, 1, &txn) != CN_OK) return nullptr;
    if (txn_stmt_begin(txn, true, &stmt_no) != CN_OK || store_stmt_open(txn, &test->b.ctx) != CN_OK) return nullptr;
    return txn;
}

static cn_status intern_n(struct txn *txn, struct store_wstate *wst, uint8_t kind, const val_ref *entries, uint32_t n,
                          uint64_t *ids)
{
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, wst, &wait, FMT_KS_NAMES, kind, 0, 0, entries, n, ids)) == CN_WAIT)
        spin(&wait);
    return status;
}

static cn_status prop_set(struct txn *txn, struct store_wstate *wst, const struct store_owner *owner, uint64_t prop,
                          const val_ref *value)
{
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_prop_set(txn, wst, &wait, owner, prop, value)) == CN_WAIT) spin(&wait);
    return status;
}

static bool end_commit(struct txn_test *test, struct txn *txn)
{
    return txn_stmt_end(txn, CN_OK) == CN_OK && txn_test_commit(test, txn) == CN_OK;
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name, uint32_t len)
{
    struct store_wstate wst = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, len}};
    uint64_t id = 0;
    return intern_n(txn, &wst, kind, &val, 1, &id) == CN_OK ? id : 0;
}

/* The id at idx of a set that ascends by *ctx. A step of 0 repeats its last id. */
static cn_status stepped_id(void *ctx, uint64_t idx, uint64_t *id)
{
    const uint64_t step = *(const uint64_t *)ctx;
    *id = step == 0 ? (idx < 4999 ? idx + 1 : 4999) : 1 + idx * step;
    return CN_OK;
}

static uint64_t set_id(struct txn *txn, uint8_t kind, const uint64_t *ids, uint32_t n)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_set(txn, &wst, &wait, kind, ids, n, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static int64_t stat(struct txn *txn, uint8_t stat, uint64_t first, uint64_t second)
{
    int64_t val = -1;
    return store_stat_read(txn, G, stat, (const uint64_t[]){first, second, 0}, &val) == CN_OK ? val : -1;
}

struct props_seen {
    uint32_t n;
    uint64_t prop;
    uint8_t value[16];
    uint32_t len;
};

static cn_status see_prop(void *ctx, uint64_t prop, cn_slice value, bool)
{
    struct props_seen *seen = ctx;
    seen->n++;
    seen->prop = prop;
    seen->len = value.len < sizeof seen->value ? (uint32_t)value.len : (uint32_t)sizeof seen->value;
    memcpy(seen->value, value.ptr, seen->len);
    return CN_OK;
}

struct test_sink {
    struct val_sink sink;
    uint8_t *buf;
    uint32_t len;
};

static cn_status test_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct test_sink *out = (struct test_sink *)sink;
    memcpy(out->buf + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* A NOT NULL descriptor on one node property, as the catalog stores it. */
static bool put_not_null(struct txn *txn, uint64_t id, uint64_t graph, uint64_t label, uint64_t prop)
{
    uint8_t body[1 + 8 * 3 + 4 + 8 + 2], key[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, CAT_CONSTRAINT};
    base_wcursor out = {body, body + sizeof body};
    bool ok = base_wr_u8(&out, 0) && base_wr_u64le(&out, graph) && base_wr_u64le(&out, label) &&
              base_wr_u64le(&out, 0) && base_wr_u8(&out, CAT_CONSTRAINT_NOT_NULL) && base_wr_u8(&out, CAT_ELEM_NODE) &&
              base_wr_u8(&out, 0) && base_wr_u8(&out, 1) && base_wr_u64le(&out, prop) && base_wr_u16le(&out, 0);
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_BYTES, .u.s = {body, sizeof body}};
    return ok && store_put(txn, &wst, &wait, (cn_slice){key, sizeof key}, &val) == CN_OK;
}

/* An index double that records the old value that each change reports. A large one is read back and compared. */
enum : uint32_t { BIG_LEN = 5000, SEEN_MAX = 4 };
static uint8_t big[BIG_LEN];
static uint32_t n_seen, n_prepared;
static uint8_t seen_tag[SEEN_MAX], seen_new[SEEN_MAX];
static bool seen_big[SEEN_MAX];

static cn_status rec_prepare(struct txn *, const struct cat_index *, const val_ref *, struct store_index_stmt *,
                             struct sch_wait_desc *, struct store_index_prep *)
{
    n_prepared++;
    return CN_OK;
}

static cn_status rec_change(struct txn *txn, const struct cat_index *, const struct store_owner *, uint64_t,
                            const val_ref *old_v, const val_ref *new_v, struct store_index_stmt *,
                            const struct run_ctx *, struct store_wstate *, struct sch_wait_desc *,
                            struct store_index_prep *)
{
    CN_ASSERT(n_seen < SEEN_MAX);
    const uint32_t slot = n_seen++;
    seen_new[slot] = new_v == nullptr ? 0 : new_v->tag;
    seen_tag[slot] = old_v == nullptr ? 0 : old_v->tag;
    if (seen_tag[slot] != FMT_TAG_LOB_REF) return CN_OK;
    lob_loc loc;
    memcpy(&loc, old_v->u.raw, sizeof loc);
    // The content is the LEB128 length, then the bytes.
    static uint8_t back[BIG_LEN + 2];
    uint32_t got = 0;
    for (uint32_t part = 0; got < sizeof back; got += part)
        CN_TRY(lob_read(txn_env(txn)->pool, nullptr, &loc, got, back + got, sizeof back - got, &part));
    seen_big[slot] = loc.lob.inner_tag == FMT_TAG_STRING && loc.lob.len == BIG_LEN + 2 &&
                     back[0] == (0x80 | (BIG_LEN & 0x7F)) && back[1] == BIG_LEN >> 7 &&
                     memcmp(back + 2, big, BIG_LEN) == 0;
    return CN_OK;
}

static cn_status rec_flush(struct txn *, const struct cat_index *, struct store_index_stmt *, const struct run_ctx *,
                           struct store_wstate *, struct sch_wait_desc *, bool *done)
{
    *done = true;
    return CN_OK;
}

static void rec_drop(struct store_index_stmt *) {}

static const struct store_index_ops rec_ops = {rec_prepare, rec_change, rec_flush, rec_drop};

static bool flush_commit(struct txn_test *test, struct txn *txn)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_index_flush(txn, &wst, &wait, &test->b.ctx)) == CN_WAIT) spin(&wait);
    return status == CN_OK && end_commit(test, txn);
}

/* A term that fits in its id comes back from the id alone, with the same encoding. */
static bool inline_round_trip(struct txn *txn, const val_ref *term, uint64_t top_bits)
{
    bool found = false;
    uint64_t id = 0;
    if (store_term_find(txn, G, term, &found, &id) != CN_OK || !found || id >> 62 != top_bits) return false;
    uint8_t want[64], got[64];
    struct test_sink want_sink = {{test_write}, want, 0}, got_sink = {{test_write}, got, 0};
    return val_encode(term, &want_sink.sink) == CN_OK && store_term_get(txn, G, id, &got_sink.sink) == CN_OK &&
           got_sink.len == want_sink.len && memcmp(got, want, got_sink.len) == 0;
}

static void constant_hash(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool last, uint8_t out[16])
{
    if (last) memset(out, 0x5A, 16);
}

static void terms_and_ranges(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    val_ref date = {.tag = FMT_TAG_DATE}, stamp = {.tag = FMT_TAG_DATETIME};
    for (uint32_t i = 0; i < 8; i++) date.u.raw[i] = (uint8_t)((uint64_t)-719162 >> (8 * i));
    stamp.u.raw[0] = 1;
    CN_CHECK(inline_round_trip(txn, &(const val_ref){.tag = FMT_TAG_INTEGER, .u.i = -5}, 2));
    CN_CHECK(inline_round_trip(txn, &(const val_ref){.tag = FMT_TAG_INTEGER, .u.i = (1LL << 60) - 1}, 2));
    CN_CHECK(inline_round_trip(txn, &(const val_ref){.tag = FMT_TAG_TRUE}, 3));
    CN_CHECK(inline_round_trip(txn, &date, 3) && inline_round_trip(txn, &stamp, 3));
    // Past the inline forms a term is looked up, and a missing one is not found.
    bool found = true;
    uint64_t id = 0;
    CN_CHECK(store_term_find(txn, G, &(const val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1LL << 60}, &found, &id) ==
                 CN_OK &&
             !found);
    stamp.u.raw[12] = 60;
    CN_CHECK(store_term_find(txn, G, &stamp, &found, &id) == CN_OK && !found);
    const val_ref iri = {.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)"http://x/a", 10}};
    CN_CHECK(store_term_find(txn, G, &iri, &found, &id) == CN_OK && !found);
    uint8_t sink_buf[8];
    struct test_sink sink = {{test_write}, sink_buf, 0};
    CN_CHECK(store_term_get(txn, G, 12345, &sink.sink) == CN_ERR_ENTITY_NOT_FOUND);
    // A stored large value that claims 2^64-1 bytes cannot gain its tag byte without wrapping.
    struct fmt_lob huge = {.root = {.page_id = 1}, .len = UINT64_MAX, .inner_tag = FMT_TAG_BYTES};
    uint8_t huge_val[32];
    base_wcursor huge_out = {huge_val, huge_val + sizeof huge_val};
    while (!fmt_lob_encode(&huge, &huge_out) && huge.depth < UINT8_MAX) huge.depth++;
    struct store_vsrc vsrc;
    const uint32_t huge_len = (uint32_t)(huge_out.p - huge_val);
    CN_CHECK(store_vsrc_open(txn_env(txn), huge_val, huge_len, true, true, 0, &vsrc) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(store_vsrc_open(txn_env(txn), huge_val, huge_len, true, false, 0, &vsrc) == CN_OK &&
             vsrc.src.len == UINT64_MAX);

    // The range of an equality probe is the key prefix up to the value, then its successor.
    uint8_t low[FMT_KEY_MAX], high[FMT_KEY_MAX];
    uint32_t low_len = 0, high_len = 0;
    const val_ref one[1] = {{.tag = FMT_TAG_INTEGER, .u.i = 7}};
    CN_CHECK(store_index_range(txn, G, 9, one, 1, low, &low_len, high, &high_len) == CN_OK);
    CN_CHECK(low_len > 18 && high_len <= low_len && memcmp(low, high, high_len - 1) == 0);
    CN_CHECK(high[high_len - 1] == low[high_len - 1] + 1 && low[0] == FMT_KS_KEY >> 8);
    const val_ref two[2] = {{.tag = FMT_TAG_INTEGER, .u.i = 7}, {.tag = FMT_TAG_TRUE}};
    uint8_t low2[FMT_KEY_MAX], high2[FMT_KEY_MAX];
    uint32_t low2_len = 0, high2_len = 0;
    CN_CHECK(store_index_range(txn, G, 9, two, 2, low2, &low2_len, high2, &high2_len) == CN_OK);
    CN_CHECK(low2_len > low_len && memcmp(low2, low, 18) == 0 && low2[18] == FMT_RANK_LIST);
    // A value past 400 bytes is cut: its 400 bytes, 0xFF 0xFF and the hash, without a disambiguator.
    static uint8_t text[2][600];
    memset(text, 'q', sizeof text);
    text[1][599] = 'r';
    const val_ref long_a[1] = {{.tag = FMT_TAG_STRING, .u.s = {text[0], 600}}};
    const val_ref long_b[1] = {{.tag = FMT_TAG_STRING, .u.s = {text[1], 600}}};
    CN_CHECK(store_index_range(txn, G, 9, long_a, 1, low, &low_len, high, &high_len) == CN_OK);
    CN_CHECK(store_index_range(txn, G, 9, long_b, 1, low2, &low2_len, high2, &high2_len) == CN_OK);
    CN_CHECK(low_len == 18 + FMT_KEY_CUT_PREFIX + 2 + FMT_KEY_HASH_BYTES && low2_len == low_len);
    CN_CHECK(memcmp(low, low2, 18 + FMT_KEY_CUT_PREFIX + 2) == 0 && memcmp(low, low2, low_len) != 0);
    CN_CHECK(store_index_range(txn, G, 9, one, 0, low, &low_len, high, &high_len) == CN_ERR_ARGUMENT);

    // A span holds the type group of its ends; two groups, or a prefix that is no string, hold nothing.
    bool any = false;
    CN_CHECK(store_index_range(txn, G, 9, one, 1, low, &low_len, high, &high_len) == CN_OK);
    CN_CHECK(store_index_span(txn, G, 9, one, nullptr, false, low2, &low2_len, high2, &high2_len, &any) == CN_OK &&
             any);
    CN_CHECK(low2_len == low_len && memcmp(low, low2, low_len) == 0 && high2_len == 19 && high2[18] == low[18] + 1);
    CN_CHECK(store_index_span(txn, G, 9, nullptr, one, false, low2, &low2_len, high2, &high2_len, &any) == CN_OK &&
             any);
    CN_CHECK(low2_len == 19 && low2[18] == low[18] && high2_len == high_len && memcmp(high, high2, high_len) == 0);
    CN_CHECK(store_index_span(txn, G, 9, one, long_a, false, low2, &low2_len, high2, &high2_len, &any) == CN_OK &&
             !any);
    CN_CHECK(store_index_span(txn, G, 9, one, nullptr, true, low2, &low2_len, high2, &high2_len, &any) == CN_OK &&
             !any);
    CN_CHECK(store_index_span(txn, G, 9, long_a, nullptr, true, low2, &low2_len, high2, &high2_len, &any) == CN_OK &&
             any);
    CN_CHECK(low2_len <= 18 + FMT_KEY_CUT_PREFIX && low2[18] != low[18]);
    CN_CHECK(store_index_span(txn, G, 9, nullptr, nullptr, false, low, &low_len, high, &high_len, &any) ==
             CN_ERR_ARGUMENT);

    // Terms are interned once: two long ones that share their first 400 bytes stay apart, and an inline one is never
    // stored.
    static uint8_t long_iri[2][600];
    memset(long_iri, 'i', sizeof long_iri);
    long_iri[1][599] = 'j';
    const val_ref terms[4] = {iri,
                              {.tag = FMT_TAG_IRI, .u.s = {long_iri[0], 600}},
                              {.tag = FMT_TAG_IRI, .u.s = {long_iri[1], 600}},
                              {.tag = FMT_TAG_INTEGER, .u.i = 5}};
    uint64_t ids[4] = {0}, again[4] = {0};
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_TERM2ID, 0, G, 0, terms, 4, ids)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK && ids[0] >> 63 == 0 && ids[1] != ids[2] && ids[3] >> 62 == 2);
    memset(&wst, 0, sizeof wst);
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_TERM2ID, 0, G, 0, terms, 4, again)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK && memcmp(ids, again, sizeof ids) == 0);
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(store_term_find(txn, G, &terms[i], &found, &id) == CN_OK && found && id == ids[i]);
        static uint8_t want[700], got[700];
        struct test_sink want_sink = {{test_write}, want, 0}, got_sink = {{test_write}, got, 0};
        CN_CHECK(val_encode(&terms[i], &want_sink.sink) == CN_OK);
        CN_CHECK(store_term_get(txn, G, ids[i], &got_sink.sink) == CN_OK && got_sink.len == want_sink.len &&
                 memcmp(got, want, got_sink.len) == 0);
    }
    // Full-text terms of one index: strings only, long ones kept apart, none shared with another index.
    const val_ref tokens[3] = {{.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"graph", 5}},
                               {.tag = FMT_TAG_STRING, .u.s = {long_iri[0], 600}},
                               {.tag = FMT_TAG_STRING, .u.s = {long_iri[1], 600}}};
    uint64_t ft_ids[3] = {0};
    memset(&wst, 0, sizeof wst);
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_FT_TERM, 0, G, 77, tokens, 3, ft_ids)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK && ft_ids[0] != ft_ids[1] && ft_ids[1] != ft_ids[2]);
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(store_ft_term_find(txn, G, 77, &tokens[i], &found, &id) == CN_OK && found && id == ft_ids[i]);
        CN_CHECK(store_ft_term_find(txn, G, 78, &tokens[i], &found, &id) == CN_OK && !found);
    }
    CN_CHECK(store_ft_term_find(txn, G, 77, &iri, &found, &id) == CN_ERR_TYPE);
    // Cut keys that collide on their hash take the next disambiguators, both one request at a time and in one request.
    static uint8_t long_keys[3][500];
    for (uint32_t i = 0; i < 3; i++) memset(long_keys[i], 'k', sizeof long_keys[i]);
    long_keys[0][449] = 'y', long_keys[1][499] = 'x', long_keys[2][499] = 'z';
    const val_ref twins[3] = {{.tag = FMT_TAG_STRING, .u.s = {long_keys[0], 450}},
                              {.tag = FMT_TAG_STRING, .u.s = {long_keys[1], 500}},
                              {.tag = FMT_TAG_STRING, .u.s = {long_keys[2], 500}}};
    void (*saved)(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool, uint8_t[16]) = fmt_key_hash;
    fmt_key_hash = constant_hash;
    uint64_t twin_ids[3] = {0};
    for (uint32_t i = 0; i < 2; i++) {
        memset(&wst, 0, sizeof wst);
        while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_FT_TERM, 0, G, 79, &twins[i], 1, &twin_ids[i])) ==
               CN_WAIT)
            spin(&wait);
        CN_CHECK(status == CN_OK);
    }
    uint64_t twin_again[3] = {0};
    memset(&wst, 0, sizeof wst);
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_FT_TERM, 0, G, 79, twins, 3, twin_again)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK && twin_ids[0] != twin_ids[1] && twin_again[0] == twin_ids[0] &&
             twin_again[1] == twin_ids[1]);
    CN_CHECK(twin_again[2] != twin_again[0] && twin_again[2] != twin_again[1]);
    memset(&wst, 0, sizeof wst);
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_TERM2ID, 0, G, 0, twins, 3, twin_again)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK && twin_again[0] != twin_again[1] && twin_again[1] != twin_again[2] &&
             twin_again[0] != twin_again[2]);
    for (uint32_t i = 0; i < 3; i++)
        CN_CHECK(store_term_find(txn, G, &twins[i], &found, &id) == CN_OK && found && id == twin_again[i]);
    fmt_key_hash = saved;
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_intern_n(txn, &wst, &wait, FMT_KS_FT_TERM, 0, G, 77, &iri, 1, ids) == CN_ERR_TYPE);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_intern_n(txn, &wst, &wait, FMT_KS_ID2TERM, 0, G, 0, &iri, 1, ids) == CN_ERR_ARGUMENT);
    CN_CHECK(end_commit(test, txn));
}

/* A temp large value of tag whose content is LARGE_TERM bytes of fill, except that the last one is last. */
enum : uint32_t { LARGE_TERM = 3000 };
static val_ref large_value(struct txn_test *test, struct val_builder *builder, uint8_t tag, uint8_t fill, uint8_t last)
{
    static uint8_t text[LARGE_TERM];
    memset(text, fill, sizeof text);
    text[LARGE_TERM - 1] = last;
    val_ref out = {0};
    if (val_builder_init(builder, &test->b.ctx, tag) != CN_OK ||
        val_builder_append(builder, (cn_slice){text, LARGE_TERM}) != CN_OK ||
        val_builder_finish(builder, &out) != CN_OK)
        out.tag = FMT_TAG_NULL;
    return out;
}

static cn_status intern_wait(struct txn *txn, uint16_t keyspace, uint64_t index, const val_ref *terms, uint32_t n,
                             uint64_t *ids)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, keyspace, 0, G, index, terms, n, ids)) == CN_WAIT) spin(&wait);
    return status;
}

/* Terms past 1,000 encoded bytes: KS_ID2TERM keeps the term as a large value, a cut KS_FT_TERM entry a bytes value
 * holding its id and term; twins whose cut keys collide are told apart by their full terms. */
static void large_terms(struct txn_test *test, int *failed)
{
    struct val_builder builders[4] = {0};
    const val_ref terms[2] = {large_value(test, &builders[0], FMT_TAG_IRI, 'L', 'a'),
                              large_value(test, &builders[1], FMT_TAG_IRI, 'L', 'b')};
    const val_ref words[2] = {large_value(test, &builders[2], FMT_TAG_STRING, 'W', 'a'),
                              large_value(test, &builders[3], FMT_TAG_STRING, 'W', 'b')};
    for (uint32_t i = 0; i < 2; i++) CN_CHECK(terms[i].tag == FMT_TAG_LOB_REF && words[i].tag == FMT_TAG_LOB_REF);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    void (*saved)(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool, uint8_t[16]) = fmt_key_hash;
    for (uint32_t round = 0; round < 2; round++) {
        // The twins of the second round collide on their hash, so only their full terms tell them apart.
        if (round == 1) fmt_key_hash = constant_hash;
        const uint64_t ft_index = 90 + round;
        uint64_t ids[2] = {0}, again[2] = {0}, ft_ids[2] = {0}, ft_again[2] = {0};
        CN_CHECK(intern_wait(txn, FMT_KS_TERM2ID, 0, &terms[round], 1, &ids[round]) == CN_OK);
        CN_CHECK(intern_wait(txn, FMT_KS_TERM2ID, 0, terms, 2, again) == CN_OK && again[round] == ids[round]);
        CN_CHECK(again[0] != again[1] && again[0] >> 63 == 0 && again[1] >> 63 == 0);
        CN_CHECK(intern_wait(txn, FMT_KS_FT_TERM, ft_index, words, 2, ft_ids) == CN_OK && ft_ids[0] != ft_ids[1]);
        CN_CHECK(intern_wait(txn, FMT_KS_FT_TERM, ft_index, words, 2, ft_again) == CN_OK);
        CN_CHECK(memcmp(ft_ids, ft_again, sizeof ft_ids) == 0);
        for (uint32_t i = 0; i < 2; i++) {
            bool found = false;
            uint64_t id = 0;
            CN_CHECK(store_term_find(txn, G, &terms[i], &found, &id) == CN_OK && found && id == again[i]);
            CN_CHECK(store_ft_term_find(txn, G, ft_index, &words[i], &found, &id) == CN_OK && found && id == ft_ids[i]);
            static uint8_t got[LARGE_TERM + 8];
            struct test_sink sink = {{test_write}, got, 0};
            CN_CHECK(store_term_get(txn, G, again[i], &sink.sink) == CN_OK && sink.len == 3 + LARGE_TERM);
            CN_CHECK(got[0] == FMT_TAG_IRI && got[3] == 'L' && got[sink.len - 1] == (i == 0 ? 'a' : 'b'));
            // As a value, the large term is its large value in the database, read in place.
            uint8_t inline_buf[FMT_INLINE_VALUE_MAX + 1];
            val_ref value;
            lob_loc loc;
            CN_CHECK(store_term_value(txn, G, again[i], inline_buf, &value) == CN_OK && value.tag == FMT_TAG_LOB_REF);
            memcpy(&loc, value.u.raw, sizeof loc);
            CN_CHECK(loc.lob.inner_tag == FMT_TAG_IRI && loc.lob.len == 2 + LARGE_TERM);
        }
        if (round == 1) continue;
        // A cut full-text entry past the inline limit reads back through store_row_lob: bytes head, id, then term.
        const uint8_t low[2] = {FMT_KS_FT_TERM >> 8, FMT_KS_FT_TERM & 0xFF};
        uint8_t key_lo[18];
        memcpy(key_lo, low, 2);
        for (uint32_t i = 0; i < 8; i++) key_lo[2 + i] = (uint8_t)(G >> (56 - 8 * i));
        for (uint32_t i = 0; i < 8; i++) key_lo[10 + i] = (uint8_t)(ft_index >> (56 - 8 * i));
        static struct store_iter iter;
        memset(&iter, 0, sizeof iter);
        CN_CHECK(store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_FT_TERM, G, ft_index, (cn_slice){key_lo, 18},
                                 (cn_slice){nullptr, 0}, nullptr) == CN_OK);
        const struct store_rows *rows = nullptr;
        CN_CHECK(store_iter_next_rows(&iter, &rows) == CN_OK && rows->n == 2);
        for (uint32_t i = 0; i < rows->n; i++) {
            lob_loc loc;
            CN_CHECK(rows->row[i].value_is_lob && store_row_lob(txn, rows->row[i].value, &loc) == CN_OK);
            CN_CHECK(loc.lob.inner_tag == FMT_TAG_BYTES && loc.lob.len == 2 + 8 + 3 + LARGE_TERM);
            uint8_t head[13];
            uint32_t n = 0;
            const struct txn_env *env = txn_env(txn);
            CN_CHECK(lob_read(env->pool, env->sm, &loc, 0, head, sizeof head, &n) == CN_OK && n == sizeof head);
            uint64_t id = 0;
            for (uint32_t byte = 0; byte < 8; byte++) id |= (uint64_t)head[2 + byte] << (8 * byte);
            CN_CHECK(id == ft_ids[i] && head[10] == FMT_TAG_STRING);
        }
        CN_CHECK(store_iter_next_rows(&iter, &rows) == CN_EOF);
        store_iter_close(&iter);
        CN_CHECK(store_row_lob(txn, (cn_slice){key_lo, 18}, &(lob_loc){0}) == CN_ERR_CORRUPT_PAGE);
    }
    fmt_key_hash = saved;
    CN_CHECK(end_commit(test, txn));
    for (uint32_t i = 0; i < 4; i++) {
        const val_ref *value = i < 2 ? &terms[i] : &words[i - 2];
        if (value->tag == FMT_TAG_LOB_REF) lob_drop_temp(&test->b.ctx, (const lob_loc *)(const void *)value->u.raw);
        val_builder_close(&builders[i]);
    }
}

/* A KS_HIST key of graph G, as ANALYZE writes them. */
static struct store_key hist_key(uint64_t bucket)
{
    struct store_key key;
    store_key_tag(&key, FMT_KS_HIST);
    store_key_u64(&key, G);
    store_key_u8(&key, 1);
    for (uint32_t i = 0; i < 3; i++) store_key_u64(&key, i);
    for (uint32_t i = 0; i < 4; i++) store_key_u8(&key, (uint8_t)(bucket >> (24 - 8 * i)));
    return key;
}

/* The visible value at key: absent, an inline one compared with want, or a large one compared with big. */
static bool hist_is(struct txn *txn, uint64_t bucket, const char *want)
{
    const struct store_key key = hist_key(bucket);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    if (store_point_read(txn, FMT_KS_HIST, G, 0, store_key_slice(&key), val, &len, &lob, &found) != CN_OK) return false;
    if (want == nullptr) return !found;
    if (!found) return false;
    if (!lob) {
        val_ref got;
        base_cursor cur = {val, val + len};
        return val_decode(&cur, &got) && got.tag == FMT_TAG_BYTES && got.u.s.len == strlen(want) &&
               memcmp(got.u.s.ptr, want, got.u.s.len) == 0;
    }
    lob_loc loc = {0};
    base_cursor cur = {val, val + len};
    if (!fmt_lob_decode(&cur, &loc.lob) || loc.lob.len != BIG_LEN + 2) return false;
    const struct txn_env *env = txn_env(txn);
    loc.file = env->sm->slot;
    loc.lease = buf_file_lease(env->pool, loc.file);
    static uint8_t back[BIG_LEN + 2];
    uint32_t got = 0;
    for (uint32_t part = 0; got < sizeof back; got += part)
        if (lob_read(env->pool, nullptr, &loc, got, back + got, sizeof back - got, &part) != CN_OK) return false;
    return memcmp(back + 2, big, BIG_LEN) == 0;
}

static cn_status hist_put(struct txn *txn, uint64_t bucket, const val_ref *value)
{
    const struct store_key key = hist_key(bucket);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = value == nullptr ? store_del(txn, &wst, &wait, store_key_slice(&key))
                                      : store_put(txn, &wst, &wait, store_key_slice(&key), value)) == CN_WAIT)
        spin(&wait);
    return status;
}

/* One statement deletes keys and puts some again, as ANALYZE does. A large value goes through store_put. */
static void delete_then_put(struct txn_test *test, int *failed)
{
    struct val_builder builder = {0};
    val_ref large;
    CN_CHECK(val_builder_init(&builder, &test->b.ctx, FMT_TAG_BYTES) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){big, BIG_LEN}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &large) == CN_OK && large.tag == FMT_TAG_LOB_REF);
    const val_ref old_v = {.tag = FMT_TAG_BYTES, .u.s = {(const uint8_t *)"old", 3}};
    const val_ref new_v = {.tag = FMT_TAG_BYTES, .u.s = {(const uint8_t *)"new", 3}};
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint64_t bucket = 0; bucket < 3; bucket++) CN_CHECK(hist_put(txn, bucket, &old_v) == CN_OK);
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint64_t bucket = 0; bucket < 3; bucket++) CN_CHECK(hist_put(txn, bucket, nullptr) == CN_OK);
    CN_CHECK(hist_put(txn, 0, &new_v) == CN_OK && hist_put(txn, 1, &large) == CN_OK);
    CN_CHECK(hist_is(txn, 0, "new") && hist_is(txn, 1, "") && hist_is(txn, 2, nullptr));
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    CN_CHECK(hist_is(txn, 0, "new") && hist_is(txn, 1, "") && hist_is(txn, 2, nullptr));
    // A raw value is kept as given, without a value head.
    const struct store_key raw_key = hist_key(5);
    const uint8_t raw[3] = {1, 2, 3};
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    CN_CHECK(store_put_raw(txn, &wst, &wait, store_key_slice(&raw_key), (cn_slice){raw, 0}) == CN_ERR_ARGUMENT);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_put_raw(txn, &wst, &wait, store_key_slice(&raw_key), (cn_slice){raw, sizeof raw}) == CN_OK);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = true, found = false;
    CN_CHECK(store_point_read(txn, FMT_KS_HIST, G, 0, store_key_slice(&raw_key), val, &len, &lob, &found) == CN_OK);
    CN_CHECK(found && !lob && len == sizeof raw && memcmp(val, raw, sizeof raw) == 0);
    CN_CHECK(end_commit(test, txn));
    lob_loc temp;
    memcpy(&temp, large.u.raw, sizeof temp);
    lob_drop_temp(&test->b.ctx, &temp);
    val_builder_close(&builder);
}

/* A large property value is set, then replaced in the same statement and removed in the next. The index sees it as its
 * LOB_REF each time. */
/* A label change that moves a node into or out of an index, and a delete, reach the index once per indexed property. */
static void label_coverage(struct txn_test *test, uint64_t label_set, uint64_t label, uint64_t prop, int *failed)
{
    const struct cat_index def = {.id = 901,
                                  .graph = G,
                                  .label = label,
                                  .props = {prop},
                                  .index_kind = CAT_INDEX_VEC,
                                  .element = CAT_ELEM_NODE,
                                  .n_props = 1};
    const val_ref text = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"x", 1}};
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && store_index_register(txn, &test->b.ctx, CAT_INDEX_VEC, &def) == CN_OK);
    uint64_t node = 0, other = 0;
    CN_CHECK(store_node_create(txn, &wst, &wait, G, 0, &node) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_create(txn, &wst, &wait, G, 0, &other) == CN_OK);
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node};
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, &owner, prop, &text) == CN_OK);
    n_seen = n_prepared = 0;
    // Uncovered changes and a node without the property report nothing to the index.
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_set_labels(txn, &wst, &wait, G, other, label_set) == CN_OK && n_seen == 0);
    for (uint32_t round = 0; round < 2; round++) {
        memset(&wst, 0, sizeof wst);
        CN_CHECK(store_node_set_labels(txn, &wst, &wait, G, node, label_set) == CN_OK);
        if (round == 0) {
            memset(&wst, 0, sizeof wst);
            CN_CHECK(store_node_set_labels(txn, &wst, &wait, G, node, 0) == CN_OK);
        }
    }
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_delete(txn, &wst, &wait, G, node, false) == CN_OK);
    CN_CHECK(n_seen == 4 && n_prepared == 2);
    CN_CHECK(seen_tag[0] == 0 && seen_new[0] == FMT_TAG_STRING && seen_tag[1] == FMT_TAG_STRING && seen_new[1] == 0);
    CN_CHECK(seen_tag[2] == 0 && seen_new[2] == FMT_TAG_STRING && seen_tag[3] == FMT_TAG_STRING && seen_new[3] == 0);
    // A relationship index sees a property set on its type, and the delete of the relationship.
    const struct cat_index rdef = {.id = 902,
                                   .graph = G,
                                   .label = label,
                                   .props = {prop},
                                   .index_kind = CAT_INDEX_VEC,
                                   .element = CAT_ELEM_REL,
                                   .n_props = 1};
    CN_CHECK(store_index_register(txn, &test->b.ctx, CAT_INDEX_VEC, &rdef) == CN_OK);
    uint64_t rel = 0;
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_rel_create(txn, &wst, &wait, G, other, label, other, &rel) == CN_OK);
    const struct store_owner rowner = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = G, .node = other, .type = label, .dst = other, .rel_id = rel};
    n_seen = 0;
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, &rowner, prop, &text) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_rel_delete(txn, &wst, &wait, G, other, label, other, rel) == CN_OK);
    CN_CHECK(n_seen == 2 && seen_tag[0] == 0 && seen_new[0] == FMT_TAG_STRING);
    CN_CHECK(seen_tag[1] == FMT_TAG_STRING && seen_new[1] == 0);
    CN_CHECK(flush_commit(test, txn));
}

static void large_old_value(struct txn_test *test, const struct store_owner *owner, uint64_t label, uint64_t prop,
                            int *failed)
{
    for (uint32_t i = 0; i < BIG_LEN; i++) big[i] = (uint8_t)('a' + i % 26);
    struct val_builder builder = {0};
    val_ref large;
    CN_CHECK(val_builder_init(&builder, &test->b.ctx, FMT_TAG_STRING) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){big, BIG_LEN}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &large) == CN_OK && large.tag == FMT_TAG_LOB_REF);
    const struct cat_index def = {.id = 900,
                                  .graph = G,
                                  .label = label,
                                  .props = {prop},
                                  .index_kind = CAT_INDEX_VEC,
                                  .element = CAT_ELEM_NODE,
                                  .n_props = 1};
    const val_ref small = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"Bo", 2}};
    struct store_wstate wst = {0};
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && store_index_register(txn, &test->b.ctx, CAT_INDEX_VEC, &def) == CN_OK);
    CN_CHECK(prop_set(txn, &wst, owner, prop, &large) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, owner, prop, &small) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, owner, prop, &large) == CN_OK);
    CN_CHECK(flush_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && store_index_register(txn, &test->b.ctx, CAT_INDEX_VEC, &def) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, owner, prop, nullptr) == CN_OK);
    CN_CHECK(flush_commit(test, txn));
    CN_CHECK(n_seen == 4 && seen_tag[0] == 0 && seen_tag[1] == FMT_TAG_LOB_REF && seen_big[1]);
    CN_CHECK(seen_tag[2] == FMT_TAG_STRING && seen_tag[3] == FMT_TAG_LOB_REF && seen_big[3]);
    lob_loc temp;
    memcpy(&temp, large.u.raw, sizeof temp);
    lob_drop_temp(&test->b.ctx, &temp);
    val_builder_close(&builder);
}

struct labels_seen {
    uint32_t n;
    uint64_t last;
    bool ordered;
};

static cn_status see_label(void *ctx, uint64_t label)
{
    struct labels_seen *seen = ctx;
    seen->ordered = seen->ordered && (seen->n == 0 || label > seen->last);
    seen->last = label;
    seen->n++;
    return CN_OK;
}

enum : uint32_t { BIG_SET = 150 };

/* Label and property sets past the inline bytes: written, read back, changed and deleted through their large values. */
static void large_sets(struct txn_test *test, uint64_t person, uint64_t pname, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    static uint64_t labels[BIG_SET + 1], keys[BIG_SET];
    labels[0] = person;
    for (uint32_t i = 0; i < BIG_SET; i++) {
        char name[8];
        (void)snprintf(name, sizeof name, "L%03u", i);
        labels[i + 1] = name_id(txn, FMT_NAME_LABEL, name, 4);
        name[0] = 'P';
        keys[i] = name_id(txn, FMT_NAME_PROPERTY, name, 4);
        CN_CHECK(labels[i + 1] > labels[i] && keys[i] > pname);
    }
    const uint64_t all = set_id(txn, FMT_NAME_LABEL_SET, labels, BIG_SET + 1);
    const uint64_t fewer = set_id(txn, FMT_NAME_LABEL_SET, labels, BIG_SET);
    CN_CHECK(all != 0 && fewer != 0 && all != fewer);
    static struct store_set wide;
    CN_CHECK(store_set_open(txn, FMT_NAME_LABEL_SET, fewer, &wide) == CN_OK && wide.lob && wide.n == BIG_SET);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t node = 0;
    CN_CHECK(store_node_create(txn, &wst, &wait, G, all, &node) == CN_OK);
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node};
    struct labels_seen lseen = {.ordered = true};
    CN_CHECK(store_element_labels(txn, &owner, see_label, &lseen) == CN_OK && lseen.n == BIG_SET + 1 && lseen.ordered);
    CN_CHECK(stat(txn, STAT_NODES, labels[BIG_SET], 0) == 1);
    // Every key is added to the property set, then one is removed again.
    for (uint32_t i = 0; i < BIG_SET; i++) {
        const val_ref num = {.tag = FMT_TAG_INTEGER, .u.i = i};
        memset(&wst, 0, sizeof wst);
        CN_CHECK(prop_set(txn, &wst, &owner, keys[i], &num) == CN_OK);
    }
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, &owner, keys[BIG_SET / 2], nullptr) == CN_OK);
    struct props_seen pseen = {0};
    CN_CHECK(store_element_props(txn, &owner, see_prop, &pseen) == CN_OK && pseen.n == BIG_SET - 1);
    CN_CHECK(pseen.prop == keys[BIG_SET - 1] && stat(txn, STAT_PROP_VALUES, keys[BIG_SET / 2], 1) == 0);
    // The last label leaves; the others stay.
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_set_labels(txn, &wst, &wait, G, node, fewer) == CN_OK);
    CN_CHECK(stat(txn, STAT_NODES, labels[BIG_SET], 0) == 0 && stat(txn, STAT_NODES, labels[BIG_SET - 1], 0) == 1);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_delete(txn, &wst, &wait, G, node, false) == CN_OK);
    CN_CHECK(stat(txn, STAT_NODES, labels[1], 0) == 0 && stat(txn, STAT_PROP_VALUES, keys[0], 1) == 0);
    CN_CHECK(end_commit(test, txn));
}

/* Strings of 999, 1,000 and 3,010 bytes after their tag, built by val_builder: the first is inline, the others large.
 * Each is interned, found, and read back as its tag, LEB128 length and bytes. */
static void term_sizes(struct txn_test *test, int *failed)
{
    static const uint32_t after_tag[3] = {999, 1000, 3010};
    static uint8_t text[3010], got[3020];
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint32_t i = 0; i < 3; i++) {
        const uint32_t n = after_tag[i] - 2;
        memset(text, 'S', n);
        text[n - 1] = (uint8_t)('0' + i);
        struct val_builder builder = {0};
        val_ref term = {0};
        CN_CHECK(val_builder_init(&builder, &test->b.ctx, FMT_TAG_STRING) == CN_OK);
        CN_CHECK(val_builder_append(&builder, (cn_slice){text, n}) == CN_OK);
        CN_CHECK(val_builder_finish(&builder, &term) == CN_OK && (term.tag == FMT_TAG_LOB_REF) == (i != 0));
        uint64_t id = 0, again = 0;
        bool found = false;
        CN_CHECK(intern_wait(txn, FMT_KS_TERM2ID, 0, &term, 1, &id) == CN_OK);
        CN_CHECK(store_term_find(txn, G, &term, &found, &again) == CN_OK && found && again == id);
        struct test_sink sink = {{test_write}, got, 0};
        CN_CHECK(store_term_get(txn, G, id, &sink.sink) == CN_OK && sink.len == 1 + after_tag[i]);
        CN_CHECK(got[0] == FMT_TAG_STRING && got[1] == (0x80 | (n & 0x7F)) && got[2] == n >> 7);
        CN_CHECK(memcmp(got + 3, text, n) == 0);
        if (term.tag == FMT_TAG_LOB_REF) lob_drop_temp(&test->b.ctx, (const lob_loc *)(const void *)term.u.raw);
        val_builder_close(&builder);
    }
    CN_CHECK(end_commit(test, txn));
}

struct lob_seen {
    uint64_t prop;
    uint8_t enc[64];
    uint32_t len;
    bool lob;
};

static cn_status see_lob(void *ctx, uint64_t prop, cn_slice value, bool lob)
{
    struct lob_seen *seen = ctx;
    if (prop != seen->prop || value.len > sizeof seen->enc) return CN_OK;
    memcpy(seen->enc, value.ptr, value.len);
    seen->len = (uint32_t)value.len;
    seen->lob = lob;
    return CN_OK;
}

/* A list of three 50 KB strings built by val_builder from item encodings in pieces, stored as a property and read back
 * item by item. */
static void large_list(struct txn_test *test, const struct store_owner *owner, int *failed)
{
    enum : uint32_t { ITEM = 50000 };
    static uint8_t item[ITEM], part[16];
    static struct val_items items;
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t prop = name_id(txn, FMT_NAME_PROPERTY, "list", 4);
    struct val_builder builder = {0};
    val_ref list = {0};
    CN_CHECK(prop != 0 && val_builder_init(&builder, &test->b.ctx, FMT_TAG_LIST) == CN_OK);
    for (uint32_t k = 0; k < 3; k++) {
        memset(item, 'A' + (int)k, ITEM);
        uint8_t head[16];
        base_wcursor out = {head, head + sizeof head};
        CN_CHECK(fmt_value_head_encode(&(struct fmt_value_head){.tag = FMT_TAG_STRING, .count = ITEM}, &out));
        CN_CHECK(val_builder_append(&builder, (cn_slice){head, (size_t)(out.p - head)}) == CN_OK);
        CN_CHECK(val_builder_append(&builder, (cn_slice){item, ITEM / 3}) == CN_OK);
        CN_CHECK(val_builder_append(&builder, (cn_slice){item + ITEM / 3, ITEM - ITEM / 3}) == CN_OK);
    }
    CN_CHECK(val_builder_finish(&builder, &list) == CN_OK && list.tag == FMT_TAG_LOB_REF);
    struct store_wstate wst = {0};
    CN_CHECK(prop_set(txn, &wst, owner, prop, &list) == CN_OK && end_commit(test, txn));
    lob_drop_temp(&test->b.ctx, (const lob_loc *)(const void *)list.u.raw);
    val_builder_close(&builder);

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    struct lob_seen seen = {.prop = prop};
    CN_CHECK(store_element_props(txn, owner, see_lob, &seen) == CN_OK && seen.lob);
    val_ref stored = {.tag = FMT_TAG_LOB_REF};
    lob_loc loc;
    CN_CHECK(store_row_lob(txn, (cn_slice){seen.enc, seen.len}, &loc) == CN_OK && loc.lob.inner_tag == FMT_TAG_LIST);
    memcpy(stored.u.raw, &loc, sizeof loc);
    CN_CHECK(val_items_open(&items, &stored, txn_env(txn)->pool) == CN_OK);
    for (uint32_t k = 0; k < 3; k++) {
        val_ref key, value;
        uint32_t n = 0;
        CN_CHECK(val_items_next(&items, &key, &value) == CN_OK && value.tag == FMT_TAG_STRING);
        CN_CHECK(value.u.s.ptr == nullptr && value.u.s.len == ITEM);
        CN_CHECK(val_items_read(&items, false, ITEM - sizeof part, part, sizeof part, &n) == CN_OK);
        CN_CHECK(n == sizeof part && part[0] == 'A' + k && part[sizeof part - 1] == 'A' + k);
    }
    val_ref key, value;
    CN_CHECK(val_items_next(&items, &key, &value) == CN_EOF);
    CN_CHECK(end_commit(test, txn));
}

/* ---- KS_KEY entries and unique checks ---- */

enum : uint64_t { KEY_UNIQUE = 7001, KEY_VALUE = 7002, KEY_FOREIGN = 7003 };

/* A one-property descriptor on nodes, as the catalog stores it: a value index, a uniqueness constraint, or a foreign
 * key on the constraint parent (parent not 0). */
static bool put_decl(struct txn *txn, uint8_t cat, uint64_t id, uint64_t label, uint64_t key_index, uint64_t prop,
                     uint64_t parent)
{
    const bool con = cat == CAT_CONSTRAINT;
    const uint8_t rule = parent != 0 ? CAT_CONSTRAINT_FOREIGN_KEY : CAT_CONSTRAINT_UNIQUE;
    const uint8_t kind = con ? rule : cat == CAT_VEC_INDEX ? CAT_INDEX_VEC : CAT_INDEX_VALUE;
    uint8_t body[1 + 8 * 3 + 4 + 8 + 2 + 8], key[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, cat};
    base_wcursor out = {body, body + sizeof body};
    bool ok = base_wr_u8(&out, 0) && base_wr_u64le(&out, G) && base_wr_u64le(&out, label) &&
              base_wr_u64le(&out, key_index) && base_wr_u8(&out, kind) && base_wr_u8(&out, CAT_ELEM_NODE) &&
              base_wr_u8(&out, con && parent == 0 ? 1 : 0) && base_wr_u8(&out, 1) && base_wr_u64le(&out, prop) &&
              base_wr_u16le(&out, parent != 0 ? 8 : 0) && (parent == 0 || base_wr_u64le(&out, parent));
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_BYTES, .u.s = {body, (uint32_t)(out.p - body)}};
    return ok && store_put(txn, &wst, &wait, (cn_slice){key, sizeof key}, &val) == CN_OK;
}

/* The visible entries of value in key_index. *node is the owner of the last one. */
static uint32_t key_count(struct txn *txn, uint64_t key_index, const val_ref *value, uint64_t *node)
{
    static uint8_t low[FMT_KEY_MAX + 1], high[FMT_KEY_MAX], val[STORE_DVAL_MAX];
    static struct store_key found;
    uint32_t low_len = 0, high_len = 0, n = 0, len = 0;
    if (store_index_range(txn, G, key_index, value, 1, low, &low_len, high, &high_len) != CN_OK) return UINT32_MAX;
    for (bool more = true, lob = false;; n++) {
        if (store_first_row(txn, FMT_KS_KEY, G, key_index, (cn_slice){low, low_len}, (cn_slice){high, high_len}, &found,
                            val, &len, &lob, &more) != CN_OK)
            return UINT32_MAX;
        if (!more) return n;
        *node = 0;
        for (uint32_t i = found.len - 8; i < found.len; i++) *node = *node << 8 | found.b[i];
        memcpy(low, found.b, found.len);
        low[found.len] = 0;
        low_len = found.len + 1u;
    }
}

static cn_status member(struct txn *txn, uint64_t label_set, uint64_t *node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_node_create(txn, &wst, &wait, G, label_set, node);
}

static cn_status set_uid(struct txn *txn, uint64_t node, uint64_t uid, const val_ref *value)
{
    struct store_wstate wst = {0};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node};
    return prop_set(txn, &wst, &owner, uid, value);
}

static cn_status set_labels(struct txn *txn, uint64_t node, uint64_t label_set)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_node_set_labels(txn, &wst, &wait, G, node, label_set)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status delete_node(struct txn *txn, uint64_t node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_node_delete(txn, &wst, &wait, G, node, false);
}

static val_ref text_of(const char *text)
{
    return (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, (uint32_t)strlen(text)}};
}

/* A refused statement ends its transaction here. */
static bool refused(struct txn *txn, cn_status status, cn_status want)
{
    txn_rollback(txn);
    return status == want;
}

/* A foreign key from Order.member to the uniqueness constraint on Member.uid (07-mvcc.md, NO ACTION): at the end of the
 * statement a visible child needs a visible parent, in whatever order the statement wrote them, and each side conflicts
 * at once with the active writer of the other. */
static void foreign_keys(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t label = name_id(txn, FMT_NAME_LABEL, "Order", 5), ref = name_id(txn, FMT_NAME_PROPERTY, "member", 6);
    const uint64_t parent_label = name_id(txn, FMT_NAME_LABEL, "Member", 6);
    const uint64_t uid = name_id(txn, FMT_NAME_PROPERTY, "uid", 3);
    const uint64_t con = name_id(txn, FMT_NAME_SCHEMA, "member_uid", 10);
    const uint64_t fk_id = name_id(txn, FMT_NAME_SCHEMA, "order_member", 12);
    const uint64_t labels = set_id(txn, FMT_NAME_LABEL_SET, &label, 1);
    const uint64_t parents = set_id(txn, FMT_NAME_LABEL_SET, &parent_label, 1);
    CN_CHECK(label != 0 && ref != 0 && fk_id != 0 && labels != 0 && parents != 0);
    CN_CHECK(put_decl(txn, CAT_CONSTRAINT, fk_id, label, KEY_FOREIGN, ref, con));
    const val_ref val_p = text_of("p"), val_q = text_of("q"), val_r = text_of("r"), none = text_of("none");
    uint64_t parent = 0, other = 0, order1 = 0, order2 = 0, late = 0;
    CN_CHECK(member(txn, parents, &parent) == CN_OK && set_uid(txn, parent, uid, &val_p) == CN_OK);
    CN_CHECK(member(txn, parents, &other) == CN_OK && set_uid(txn, other, uid, &val_q) == CN_OK);
    CN_CHECK(member(txn, labels, &order1) == CN_OK && set_uid(txn, order1, ref, &val_p) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK && end_commit(test, txn));
    // A child without a parent value fails at the end, and so does a parent value with a child when it is gone or
    // changed.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && member(txn, labels, &order2) == CN_OK && set_uid(txn, order2, ref, &none) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    const struct base_error *err = test->b.ctx.error;
    CN_CHECK(err->name_len == 12 && memcmp(err->names[0], "order_member", 12) == 0);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, parent) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_uid(txn, parent, uid, &none) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    // Within one statement, a child may come before its parent, and a parent may go before its children.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && member(txn, labels, &order2) == CN_OK && set_uid(txn, order2, ref, &val_r) == CN_OK);
    CN_CHECK(member(txn, parents, &late) == CN_OK && set_uid(txn, late, uid, &val_r) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, parent) == CN_OK && delete_node(txn, order1) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    // An active parent change conflicts with a new child of the old value, and an active child conflicts with the
    // change.
    for (uint32_t round = 0; round < 2; round++) {
        struct txn *first = begin_stmt(test), *second = begin_stmt(test);
        CN_CHECK(first != nullptr && second != nullptr);
        if (round == 0) {
            CN_CHECK(set_uid(first, other, uid, &none) == CN_OK && member(second, labels, &order2) == CN_OK);
            CN_CHECK(refused(second, set_uid(second, order2, ref, &val_q), CN_ERR_CONFLICT));
        } else {
            CN_CHECK(member(first, labels, &order2) == CN_OK && set_uid(first, order2, ref, &val_q) == CN_OK);
            CN_CHECK(refused(second, set_uid(second, other, uid, &none), CN_ERR_CONFLICT));
        }
        txn_rollback(first);
    }
}

/* NOT NULL Coded.code in this graph; the same rule of another graph, on a property no node has, binds nothing here. */
static void not_null(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t label = name_id(txn, FMT_NAME_LABEL, "Coded", 5), code = name_id(txn, FMT_NAME_PROPERTY, "code", 4);
    const uint64_t here = name_id(txn, FMT_NAME_SCHEMA, "coded_code", 10);
    const uint64_t elsewhere = name_id(txn, FMT_NAME_SCHEMA, "coded_elsewhere", 15);
    const uint64_t labels = set_id(txn, FMT_NAME_LABEL_SET, &label, 1);
    CN_CHECK(label != 0 && code != 0 && here != 0 && elsewhere != 0 && labels != 0);
    CN_CHECK(put_not_null(txn, elsewhere, 999, label, 12345) && put_not_null(txn, here, G, label, code));
    const val_ref val = text_of("a");
    uint64_t node = 0;
    CN_CHECK(member(txn, labels, &node) == CN_OK && set_uid(txn, node, code, &val) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK && end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && member(txn, labels, &node) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    const struct base_error *err = test->b.ctx.error;
    CN_CHECK(err->name_len == 10 && memcmp(err->names[0], "coded_code", 10) == 0);
}

/* A writer without a plan maintains the search indexes its own snapshot declares: none before one is created, that one
 * in the next transaction, once however often it registers, and none of another graph. */
static void search_indexes(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t label = name_id(txn, FMT_NAME_LABEL, "Found", 5), text = name_id(txn, FMT_NAME_PROPERTY, "text", 4);
    const uint64_t index = name_id(txn, FMT_NAME_SCHEMA, "found_text", 10);
    const uint64_t labels = set_id(txn, FMT_NAME_LABEL_SET, &label, 1);
    CN_CHECK(label != 0 && text != 0 && index != 0 && labels != 0);
    const val_ref one = text_of("one"), two = text_of("two"), three = text_of("three");
    uint64_t node = 0;
    n_seen = 0;
    CN_CHECK(store_search_register(txn, &test->b.ctx, G) == CN_OK && member(txn, labels, &node) == CN_OK);
    CN_CHECK(set_uid(txn, node, text, &one) == CN_OK && n_seen == 0);
    CN_CHECK(put_decl(txn, CAT_VEC_INDEX, index, label, 7004, text, 0) && end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && store_search_register(txn, &test->b.ctx, G) == CN_OK);
    CN_CHECK(store_search_register(txn, &test->b.ctx, G) == CN_OK && set_uid(txn, node, text, &two) == CN_OK);
    CN_CHECK(n_seen == 1 && seen_tag[0] == FMT_TAG_STRING && flush_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && store_search_register(txn, &test->b.ctx, 999) == CN_OK);
    CN_CHECK(set_uid(txn, node, text, &three) == CN_OK && n_seen == 1 && end_commit(test, txn));
}

/* The visible KS_PMETA entries of node, up to two. */
static uint32_t pmeta_count(struct txn *txn, uint64_t node)
{
    struct store_key low, high;
    store_key_tag(&low, FMT_KS_PMETA);
    store_key_u64(&low, G);
    store_key_u8(&low, FMT_TAG_NODE);
    store_key_u64(&low, node);
    high = low;
    high.b[high.len - 1]++;
    static uint8_t val[STORE_DVAL_MAX];
    static struct store_key found;
    uint32_t n = 0, len = 0;
    for (bool more = true, lob = false; n < 2; n++) {
        if (store_first_row(txn, FMT_KS_PMETA, G, 0, store_key_slice(&low), store_key_slice(&high), &found, val, &len,
                            &lob, &more) != CN_OK)
            return UINT32_MAX;
        if (!more) return n;
        low = found;
        low.b[low.len++] = 0;
    }
    return n;
}

static cn_status pmeta_put(struct txn *txn, uint64_t node, uint64_t ordinal, const char *text)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node};
    const val_ref value = text_of(text);
    return store_pmeta_put(txn, &wst, &wait, &owner, 77, ordinal, ordinal == 0 ? 78 : 0, &value);
}

/* A node's second value of a property and a meta-property of its first leave with the node. A meta write and the delete
 * of the owner conflict on the owner's record in both orders, so no entry outlives its owner. */
static void pmeta_delete(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    uint64_t node = 0, other = 0;
    CN_CHECK(txn != nullptr && member(txn, 0, &node) == CN_OK && member(txn, 0, &other) == CN_OK);
    CN_CHECK(pmeta_put(txn, node, 0, "meta") == CN_OK && pmeta_put(txn, node, 1, "second") == CN_OK);
    CN_CHECK(pmeta_count(txn, node) == 2 && end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, node) == CN_OK && pmeta_count(txn, node) == 0);
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && refused(txn, pmeta_put(txn, node, 1, "late"), CN_ERR_ENTITY_NOT_FOUND));
    for (uint32_t round = 0; round < 2; round++) {
        struct txn *first = begin_stmt(test), *second = begin_stmt(test);
        CN_CHECK(first != nullptr && second != nullptr);
        if (round == 0) {
            CN_CHECK(pmeta_put(first, other, 1, "kept") == CN_OK);
            CN_CHECK(refused(second, delete_node(second, other), CN_ERR_CONFLICT));
        } else {
            CN_CHECK(delete_node(first, other) == CN_OK);
            CN_CHECK(refused(second, pmeta_put(second, other, 1, "kept"), CN_ERR_CONFLICT));
        }
        txn_rollback(first);
    }
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = other};
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && pmeta_put(txn, other, 1, "kept") == CN_OK && pmeta_count(txn, other) == 1);
    CN_CHECK(store_pmeta_del(txn, &wst, &wait, &owner, 77, 1, 0) == CN_OK && pmeta_count(txn, other) == 0);
    txn_rollback(txn);
}

/* An endpoint rule on type, as the catalog stores it: sources labeled src, targets labeled dst. */
static bool put_endpoint(struct txn *txn, uint64_t id, uint64_t type, uint64_t src, uint64_t dst)
{
    uint8_t body[1 + 8 * 3 + 4 + 2 + 16], key[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, CAT_CONSTRAINT};
    base_wcursor out = {body, body + sizeof body};
    const bool ok = base_wr_u8(&out, 0) && base_wr_u64le(&out, G) && base_wr_u64le(&out, type) &&
                    base_wr_u64le(&out, 0) && base_wr_u8(&out, CAT_CONSTRAINT_ENDPOINT) &&
                    base_wr_u8(&out, CAT_ELEM_REL) && base_wr_u8(&out, 0) && base_wr_u8(&out, 0) &&
                    base_wr_u16le(&out, 16) && base_wr_u64le(&out, src) && base_wr_u64le(&out, dst);
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_BYTES, .u.s = {body, (uint32_t)(out.p - body)}};
    return ok && store_put(txn, &wst, &wait, (cn_slice){key, sizeof key}, &val) == CN_OK;
}

static cn_status relate(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_rel_create(txn, &wst, &wait, G, src, type, dst, rel)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status unrelate(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, uint64_t rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_rel_delete(txn, &wst, &wait, G, src, type, dst, rel)) == CN_WAIT) spin(&wait);
    return status;
}

/* The first edit of an epoch copies a map page; a conflict after that still records the old page as freed. */
static void conflict_frees(struct txn_test *test, int *failed)
{
    struct sm *map = test->b.s.sm;
    struct txn *first = begin_stmt(test), *second = begin_stmt(test);
    CN_CHECK(first != nullptr && second != nullptr && put_not_null(first, 1ull << 40, 999, 1, 1));
    bt_test_publish(&test->b);
    const uint64_t rows = bt_meta_freed_rows(&test->b.meta);
    CN_CHECK(sm_frees_held(map) == 0 && !put_not_null(second, 1ull << 40, 999, 1, 1));
    CN_CHECK(sm_frees_held(map) == 0 && bt_meta_freed_rows(&test->b.meta) > rows);
    txn_rollback(second);
    txn_rollback(first);
}

static uint64_t pages_used(const struct txn_test *test)
{
    return sm_file_pages(test->b.s.sm) - sm_free_pages(test->b.s.sm);
}

/* A large value is copied before its entry is installed: a conflict or a cancel in between gives its pages back at the
 * statement's end, however often the write is tried again. */
static void large_not_installed(struct txn_test *test, int *failed)
{
    enum : uint32_t { PARTS = 60, ROUNDS = 8, COPY_PAGES = PARTS * BIG_LEN / FMT_PAGE_SIZE };
    struct val_builder builder = {0};
    val_ref large;
    CN_CHECK(val_builder_init(&builder, &test->b.ctx, FMT_TAG_STRING) == CN_OK);
    for (uint32_t i = 0; i < PARTS; i++) CN_CHECK(val_builder_append(&builder, (cn_slice){big, BIG_LEN}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &large) == CN_OK && large.tag == FMT_TAG_LOB_REF);
    const val_ref small = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"held", 4}};
    struct txn *holder = begin_stmt(test);
    CN_CHECK(holder != nullptr && hist_put(holder, 7, &small) == CN_OK);
    const uint64_t before = pages_used(test);
    for (uint32_t i = 0; i < ROUNDS; i++) {
        struct txn *txn = begin_stmt(test);
        CN_CHECK(txn != nullptr && hist_put(txn, 7, &large) == CN_ERR_CONFLICT);
        CN_CHECK(pages_used(test) >= before + COPY_PAGES);
        txn_rollback(txn);
        CN_CHECK(pages_used(test) < before + COPY_PAGES);
    }
    for (uint32_t i = 0; i < ROUNDS; i++) {
        struct txn *txn = begin_stmt(test);
        CN_CHECK(txn != nullptr);
        const struct store_key key = hist_key(8);
        struct store_wstate wst = {0};
        struct sch_wait_desc wait = {0};
        store_test_install_waits = 1;
        const cn_status status = store_put(txn, &wst, &wait, store_key_slice(&key), &large);
        const uint32_t waits = store_test_install_waits - 1;
        store_test_install_waits = 0;
        CN_CHECK(status == CN_WAIT && waits == 1 && pages_used(test) >= before + COPY_PAGES);
        CN_CHECK(txn_stmt_end(txn, CN_ERR_CANCELLED) == CN_ERR_CANCELLED);
        CN_CHECK(pages_used(test) < before + COPY_PAGES);
        txn_rollback(txn);
    }
    txn_rollback(holder);
    // An installed value is its entry's, whatever the statement and its transaction end with.
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && hist_put(txn, 8, &large) == CN_OK);
    CN_CHECK(txn_stmt_end(txn, CN_ERR_CANCELLED) == CN_ERR_CANCELLED && pages_used(test) >= before + COPY_PAGES);
    txn_rollback(txn);
    lob_drop_temp(&test->b.ctx, (const lob_loc *)(const void *)large.u.raw);
    val_builder_close(&builder);
}

/* OWNS runs from an Owner to a Car. At the end of the statement, a relationship with another end, or a node that lost a
 * ruled label and keeps such a relationship, is refused, whatever order the statement wrote them in. Across writers, a
 * label change and a new relationship conflict at once, and only when the type has a rule. */
static void endpoint_rules(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t owner = name_id(txn, FMT_NAME_LABEL, "Owner", 5), car = name_id(txn, FMT_NAME_LABEL, "Car", 3);
    const uint64_t owns = name_id(txn, FMT_NAME_RTYPE, "OWNS", 4), sees = name_id(txn, FMT_NAME_RTYPE, "SEES", 4);
    const uint64_t rule = name_id(txn, FMT_NAME_SCHEMA, "owns_ends", 9);
    const uint64_t age = name_id(txn, FMT_NAME_PROPERTY, "age", 3);
    const uint64_t both[2] = {owner < car ? owner : car, owner < car ? car : owner};
    const uint64_t owners = set_id(txn, FMT_NAME_LABEL_SET, &owner, 1), cars = set_id(txn, FMT_NAME_LABEL_SET, &car, 1);
    const uint64_t owner_cars = set_id(txn, FMT_NAME_LABEL_SET, both, 2);
    CN_CHECK(owners != 0 && cars != 0 && owner_cars != 0 && sees != 0 && age != 0);
    CN_CHECK(put_endpoint(txn, rule, owns, owner, car));
    uint64_t ann = 0, bob = 0, mini = 0, rel = 0, late = 0;
    CN_CHECK(member(txn, owners, &ann) == CN_OK && member(txn, owners, &bob) == CN_OK);
    CN_CHECK(member(txn, cars, &mini) == CN_OK && relate(txn, ann, owns, mini, &rel) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK && end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && relate(txn, mini, owns, ann, &late) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    const struct base_error *err = test->b.ctx.error;
    CN_CHECK(err->name_len == 9 && memcmp(err->names[0], "owns_ends", 9) == 0);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && relate(txn, ann, owns, bob, &late) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_labels(txn, ann, 0) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_labels(txn, mini, 0) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    // Within one statement, an end may get its label after the relationship, and lose it before the relationship goes.
    txn = begin_stmt(test);
    uint64_t newcomer = 0;
    CN_CHECK(txn != nullptr && member(txn, 0, &newcomer) == CN_OK && relate(txn, newcomer, owns, mini, &late) == CN_OK);
    CN_CHECK(set_labels(txn, newcomer, owners) == CN_OK && store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_labels(txn, ann, 0) == CN_OK && unrelate(txn, ann, owns, mini, rel) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    // An added label, a ruled label dropped where no relationship of the type ends, and another type all pass.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_labels(txn, ann, owner_cars) == CN_OK && set_labels(txn, bob, 0) == CN_OK);
    CN_CHECK(relate(txn, mini, sees, bob, &late) == CN_OK && store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    // The drop and a new relationship at that end conflict in either order.
    for (uint32_t round = 0; round < 2; round++) {
        struct txn *first = begin_stmt(test), *second = begin_stmt(test);
        CN_CHECK(first != nullptr && second != nullptr);
        if (round == 0) {
            CN_CHECK(set_labels(first, bob, 0) == CN_OK);
            CN_CHECK(refused(second, relate(second, bob, owns, mini, &late), CN_ERR_CONFLICT));
        } else {
            CN_CHECK(relate(first, bob, owns, mini, &late) == CN_OK);
            CN_CHECK(refused(second, set_labels(second, bob, 0), CN_ERR_CONFLICT));
        }
        txn_rollback(first);
    }
    // Neither another type nor a property change of the end conflicts.
    const val_ref ten = {.tag = FMT_TAG_INTEGER, .u.i = 10};
    for (uint32_t round = 0; round < 2; round++) {
        struct txn *first = begin_stmt(test), *second = begin_stmt(test);
        CN_CHECK(first != nullptr && second != nullptr);
        CN_CHECK(round == 0 ? set_labels(first, bob, 0) == CN_OK : set_uid(first, bob, age, &ten) == CN_OK);
        CN_CHECK(relate(second, bob, round == 0 ? sees : owns, mini, &late) == CN_OK);
        txn_rollback(second);
        txn_rollback(first);
    }
}

static void unique_keys(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t label = name_id(txn, FMT_NAME_LABEL, "Member", 6), uid = name_id(txn, FMT_NAME_PROPERTY, "uid", 3);
    const uint64_t con = name_id(txn, FMT_NAME_SCHEMA, "member_uid", 10);
    const uint64_t idx = name_id(txn, FMT_NAME_SCHEMA, "member_uid_index", 16);
    const uint64_t labels = set_id(txn, FMT_NAME_LABEL_SET, &label, 1);
    CN_CHECK(label != 0 && uid != 0 && con != 0 && idx != 0 && labels != 0);
    CN_CHECK(put_decl(txn, CAT_CONSTRAINT, con, label, KEY_UNIQUE, uid, 0) &&
             put_decl(txn, CAT_INDEX, idx, label, KEY_VALUE, uid, 0));
    CN_CHECK(end_commit(test, txn));
    const val_ref val_a = text_of("a"), val_b = text_of("b"), val_c = text_of("c");
    uint64_t member1 = 0, member2 = 0, owner = 0;

    // A covered set writes the entry of the constraint and of the index. A second owner of the value is refused.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && member(txn, labels, &member1) == CN_OK && set_uid(txn, member1, uid, &val_a) == CN_OK);
    CN_CHECK(key_count(txn, KEY_UNIQUE, &val_a, &owner) == 1 && owner == member1 &&
             key_count(txn, KEY_VALUE, &val_a, &owner) == 1);
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && member(txn, labels, &member2) == CN_OK);
    CN_CHECK(refused(txn, set_uid(txn, member2, uid, &val_a), CN_ERR_CONSTRAINT));
    const struct base_error *err = test->b.ctx.error;
    CN_CHECK(err->name_len == 10 && memcmp(err->names[0], "member_uid", 10) == 0);
    // A node outside the label takes the value freely, and is refused when the label comes.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && member(txn, 0, &member2) == CN_OK && set_uid(txn, member2, uid, &val_a) == CN_OK);
    CN_CHECK(key_count(txn, KEY_UNIQUE, &val_a, &owner) == 1 && owner == member1);
    CN_CHECK(refused(txn, set_labels(txn, member2, labels), CN_ERR_CONSTRAINT));
    // A change moves the entry, and the freed value goes to another owner in the same transaction.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_uid(txn, member1, uid, &val_b) == CN_OK);
    CN_CHECK(key_count(txn, KEY_UNIQUE, &val_a, &owner) == 0 && key_count(txn, KEY_VALUE, &val_b, &owner) == 1);
    CN_CHECK(member(txn, labels, &member2) == CN_OK && set_uid(txn, member2, uid, &val_a) == CN_OK);
    CN_CHECK(set_uid(txn, member2, uid, &val_a) == CN_OK && key_count(txn, KEY_UNIQUE, &val_a, &owner) == 1 &&
             owner == member2);
    CN_CHECK(end_commit(test, txn));

    // Two writers of one value: the one that checks second conflicts while the first is active, and also once the first
    // has committed after its snapshot. Afterwards the value is taken.
    for (uint32_t round = 0; round < 2; round++) {
        struct txn *first = begin_stmt(test), *second = begin_stmt(test);
        CN_CHECK(first != nullptr && second != nullptr && set_uid(first, member1, uid, &val_c) == CN_OK);
        if (round == 1) CN_CHECK(end_commit(test, first));
        CN_CHECK(refused(second, set_uid(second, member2, uid, &val_c), CN_ERR_CONFLICT));
        if (round == 0) txn_rollback(first);
    }
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && key_count(txn, KEY_UNIQUE, &val_c, &owner) == 1 && owner == member1);
    CN_CHECK(refused(txn, set_uid(txn, member2, uid, &val_c), CN_ERR_CONSTRAINT));
    // A delete takes its entries, and so does a label removal.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, member1) == CN_OK && key_count(txn, KEY_UNIQUE, &val_c, &owner) == 0);
    CN_CHECK(key_count(txn, KEY_VALUE, &val_c, &owner) == 0 && set_uid(txn, member2, uid, &val_c) == CN_OK);
    CN_CHECK(set_labels(txn, member2, 0) == CN_OK && key_count(txn, KEY_UNIQUE, &val_c, &owner) == 0);
    CN_CHECK(set_labels(txn, member2, labels) == CN_OK && key_count(txn, KEY_UNIQUE, &val_c, &owner) == 1);
    CN_CHECK(end_commit(test, txn));

    // Cut keys forced to one 400-byte prefix and hash: different values coexist, an equal one is refused, and an active
    // writer of another value still conflicts, with its retry passing after the first commits.
    void (*saved)(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool, uint8_t[16]) = fmt_key_hash;
    fmt_key_hash = constant_hash;
    static char longs[4][600];
    val_ref cut[4];
    for (uint32_t i = 0; i < 4; i++) {
        memset(longs[i], 'k', sizeof longs[i]);
        longs[i][599] = (char)('0' + i);
        cut[i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)longs[i], 600}};
    }
    uint64_t member3 = 0, member4 = 0;
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && member(txn, labels, &member3) == CN_OK && member(txn, labels, &member4) == CN_OK);
    CN_CHECK(set_uid(txn, member3, uid, &cut[0]) == CN_OK && set_uid(txn, member4, uid, &cut[1]) == CN_OK);
    CN_CHECK(key_count(txn, KEY_UNIQUE, &cut[0], &owner) == 2);
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && refused(txn, set_uid(txn, member2, uid, &cut[1]), CN_ERR_CONSTRAINT));
    struct txn *first = begin_stmt(test), *second = begin_stmt(test);
    CN_CHECK(first != nullptr && second != nullptr && set_uid(first, member3, uid, &cut[2]) == CN_OK);
    CN_CHECK(refused(second, set_uid(second, member4, uid, &cut[3]), CN_ERR_CONFLICT));
    CN_CHECK(end_commit(test, first));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_uid(txn, member4, uid, &cut[3]) == CN_OK);
    CN_CHECK(key_count(txn, KEY_UNIQUE, &cut[0], &owner) == 2 && end_commit(test, txn));
    // A change whose cut key keeps its bytes is still checked.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && refused(txn, set_uid(txn, member4, uid, &cut[2]), CN_ERR_CONSTRAINT));
    // Large values under the same prefix and hash are compared whole.
    struct val_builder builders[2] = {0};
    const val_ref large[2] = {large_value(test, &builders[0], FMT_TAG_STRING, 'k', 'a'),
                              large_value(test, &builders[1], FMT_TAG_STRING, 'k', 'b')};
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_uid(txn, member3, uid, &large[0]) == CN_OK && end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && refused(txn, set_uid(txn, member4, uid, &large[0]), CN_ERR_CONSTRAINT));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_uid(txn, member4, uid, &large[1]) == CN_OK && end_commit(test, txn));
    for (uint32_t i = 0; i < 2; i++) {
        lob_drop_temp(&test->b.ctx, (const lob_loc *)(const void *)large[i].u.raw);
        val_builder_close(&builders[i]);
    }
    fmt_key_hash = saved;
}

static void write_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct sch_wait_desc wait = {0};
    struct store_wstate wst = {0};
    const cn_slice gname = {(const uint8_t *)"g", 1};
    const struct base_src gsrc = base_src_slice(&gname);

    // The default graph, created inside a system transaction as ckpt_create does.
    const cn_slice dname = {(const uint8_t *)"default", 7};
    const struct base_src dsrc = base_src_slice(&dname);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    CN_CHECK(txn_system_begin(test->mgr, &sys) == CN_OK && txn_stmt_begin(sys, true, &sys_stmt) == CN_OK);
    CN_CHECK(store_graph_create(sys, &wst, &wait, &dsrc, 1) == CN_OK);
    CN_CHECK(txn_stmt_end(sys, CN_OK) == CN_OK && txn_test_publish(test, sys) == CN_OK);
    txn_system_end(sys);
    memset(&wst, 0, sizeof wst);

    // A graph name, its descriptor and its instance row, from one replace.
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK);
    CN_CHECK(end_commit(test, txn));

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    uint64_t graph = 0;
    CN_CHECK(store_graph_resolve(txn, &gsrc, &graph) == CN_OK && graph == G);
    CN_CHECK(store_graph_resolve(txn, &dsrc, &graph) == CN_OK && graph == 1);
    uint64_t dcat = 0;
    bool dfound = false;
    CN_CHECK(store_graph_default(txn, &graph, &dcat) == CN_OK && graph == 1);
    CN_CHECK(store_name_find(txn, FMT_NAME_GRAPH, &dsrc, &dfound, &graph) == CN_OK && dfound && graph == dcat);
    uint64_t gid = 0;
    bool gfound = false;
    CN_CHECK(store_name_find(txn, FMT_NAME_GRAPH, &gsrc, &gfound, &gid) == CN_OK && gfound);
    static uint8_t desc[FMT_INLINE_VALUE_MAX + 1];
    uint32_t desc_len = 0;
    bool desc_lob = true;
    CN_CHECK(store_catalog_read(txn, CAT_GRAPH, gid, desc, sizeof desc, &desc_len, &desc_lob) == CN_OK && !desc_lob);
    CN_CHECK(desc_len > 1 + STORE_GRAPH_DESC_BYTES && desc[0] == FMT_TAG_BYTES);
    // The last 9 bytes are the reserved ones, then the model.
    CN_CHECK(base_le64(desc + desc_len - 9) == 0 && desc[desc_len - 1] == STORE_MODEL_LPG);
    bool changed = true;
    CN_CHECK(store_graph_changed(txn, G, &changed) == CN_OK && !changed);

    // One id per name, kept on a second interning. Sets of the same ids are one set.
    const uint64_t person = name_id(txn, FMT_NAME_LABEL, "Person", 6);
    const uint64_t city = name_id(txn, FMT_NAME_LABEL, "City", 4);
    const uint64_t knows = name_id(txn, FMT_NAME_RTYPE, "KNOWS", 5);
    const uint64_t pname = name_id(txn, FMT_NAME_PROPERTY, "name", 4);
    CN_CHECK(person != 0 && city != 0 && knows != 0 && pname != 0 && person != city);
    CN_CHECK(name_id(txn, FMT_NAME_LABEL, "Person", 6) == person);
    uint8_t text[8];
    uint32_t text_n = 0;
    uint64_t text_len = 0;
    CN_CHECK(store_name_prefix(txn, FMT_NAME_LABEL, person, text, 4, &text_n, &text_len) == CN_OK);
    CN_CHECK(text_n == 4 && text_len == 6 && memcmp(text, "Pers", 4) == 0);
    // A request that names one new entry twice writes it once, so the next new name takes the next id.
    const uint64_t pre = name_id(txn, FMT_NAME_LABEL, "pre", 3);
    const val_ref dups[2] = {{.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"dup", 3}},
                             {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"dup", 3}}};
    uint64_t dup_ids[2] = {0};
    memset(&wst, 0, sizeof wst);
    CN_CHECK(intern_n(txn, &wst, FMT_NAME_LABEL, dups, 2, dup_ids) == CN_OK);
    CN_CHECK(pre != 0 && dup_ids[0] == pre + 1 && dup_ids[0] == dup_ids[1]);
    CN_CHECK(name_id(txn, FMT_NAME_LABEL, "next", 4) == dup_ids[0] + 1);
    bool found = false;
    uint64_t id = 0;
    const cn_slice person_name = {(const uint8_t *)"Person", 6};
    const struct base_src psrc = base_src_slice(&person_name);
    CN_CHECK(store_name_find(txn, FMT_NAME_LABEL, &psrc, &found, &id) == CN_OK && found && id == person);
    const uint64_t one[] = {person}, two[] = {person < city ? person : city, person < city ? city : person};
    const uint64_t set1 = set_id(txn, FMT_NAME_LABEL_SET, one, 1), set2 = set_id(txn, FMT_NAME_LABEL_SET, two, 2);
    CN_CHECK(set1 != 0 && set2 != 0 && set1 != set2 && set_id(txn, FMT_NAME_LABEL_SET, one, 1) == set1);
    const uint64_t backwards[] = {two[1], two[0]};
    CN_CHECK(store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, backwards, 2, &id) == CN_ERR_ARGUMENT);
    // A set read by position has no size limit: 5,000 ids are one set, and the same one when given again. An id out of
    // order is refused wherever it stands.
    uint64_t stride = 3, big_set = 0, same = 0;
    status = CN_OK;
    while ((status = store_intern_set_each(txn, &wst, &wait, FMT_NAME_LABEL_SET, 5000, stepped_id, &stride,
                                           &big_set)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK && big_set != 0 && big_set != set1 && big_set != set2);
    wst = (struct store_wstate){0};
    CN_CHECK(store_intern_set_each(txn, &wst, &wait, FMT_NAME_LABEL_SET, 5000, stepped_id, &stride, &same) == CN_OK &&
             same == big_set);
    stride = 0;
    CN_CHECK(store_intern_set_each(txn, &wst, &wait, FMT_NAME_LABEL_SET, 5000, stepped_id, &stride, &same) ==
             CN_ERR_ARGUMENT);

    // Names past 400 bytes take cut keys and still resolve one to one.
    char longa[600], longb[600];
    memset(longa, 'a', sizeof longa);
    memcpy(longb, longa, sizeof longb);
    longb[599] = 'b';
    const uint64_t long_a = name_id(txn, FMT_NAME_LABEL, longa, 600), long_b = name_id(txn, FMT_NAME_LABEL, longb, 600);
    CN_CHECK(long_a != 0 && long_b != 0 && long_a != long_b && name_id(txn, FMT_NAME_LABEL, longa, 600) == long_a);
    const cn_slice long_name = {(const uint8_t *)longb, 600};
    const struct base_src lsrc = base_src_slice(&long_name);
    CN_CHECK(store_name_find(txn, FMT_NAME_LABEL, &lsrc, &found, &id) == CN_OK && found && id == long_b);

    // Two nodes, a relationship and a property. The counts follow.
    uint64_t node_a = 0, node_b = 0, rel = 0;
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_create(txn, &wst, &wait, G, set1, &node_a) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_create(txn, &wst, &wait, G, set2, &node_b) == CN_OK && node_a != node_b);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_rel_create(txn, &wst, &wait, G, node_a, knows, node_b, &rel) == CN_OK);
    const struct store_owner owner_a = {.kind = FMT_TAG_NODE, .graph = G, .node = node_a};
    const val_ref ann = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"Ann", 3}};
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, &owner_a, pname, &ann) == CN_OK);
    struct props_seen seen = {0};
    CN_CHECK(store_element_props(txn, &owner_a, see_prop, &seen) == CN_OK && seen.n == 1 && seen.prop == pname);
    // One property read at its own key gives the value. A key that the node lacks gives no value and no error.
    static uint8_t single[FMT_INLINE_VALUE_MAX + 1];
    uint32_t single_len = 0;
    bool single_lob = false, single_found = false;
    val_ref single_value;
    CN_CHECK(store_element_prop(txn, &owner_a, pname, single, &single_len, &single_lob, &single_found) == CN_OK &&
             single_found);
    base_cursor single_cur = {single, single + single_len};
    CN_CHECK(!single_lob && val_decode(&single_cur, &single_value) && single_value.tag == FMT_TAG_STRING &&
             single_value.u.s.len == 3 && memcmp(single_value.u.s.ptr, "Ann", 3) == 0);
    CN_CHECK(store_element_prop(txn, &owner_a, person, single, &single_len, &single_lob, &single_found) == CN_OK &&
             !single_found);
    // A key below the first one of the set goes in front, and the set stays sorted.
    memset(&wst, 0, sizeof wst);
    static const uint8_t nested[] = {1, 3, FMT_TAG_OBJECT_PATH, 0, 0};
    static const val_ref row = {.tag = FMT_TAG_LIST, .u.s = {nested, sizeof nested}};
    CN_CHECK(store_prop_put(txn, &wst, &wait, &owner_a, person, &row) == CN_ERR_TYPE);
    cn_status put;
    while ((put = store_prop_put(txn, &wst, &wait, &owner_a, person, &(val_ref){.tag = FMT_TAG_NULL})) == CN_WAIT)
        spin(&wait);
    CN_CHECK(put == CN_OK);
    CN_CHECK(store_element_prop(txn, &owner_a, person, single, &single_len, &single_lob, &single_found) == CN_OK &&
             single_found && !single_lob && single_len == 1 && single[0] == FMT_TAG_NULL);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(person < pname && prop_set(txn, &wst, &owner_a, person, &ann) == CN_OK);
    seen = (struct props_seen){0};
    CN_CHECK(store_element_props(txn, &owner_a, see_prop, &seen) == CN_OK && seen.n == 2 && seen.prop == pname);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, &owner_a, person, nullptr) == CN_OK);
    CN_CHECK(stat(txn, STAT_NODES, person, 0) == 2 && stat(txn, STAT_NODES, city, 0) == 1);
    CN_CHECK(stat(txn, STAT_NODES, 0, 0) == 2 && stat(txn, STAT_RELS, knows, 0) == 1 &&
             stat(txn, STAT_RELS, 0, 0) == 1);
    CN_CHECK(stat(txn, STAT_PROP_VALUES, pname, 1) == 1);
    // Setting the same property again changes no count, and null removes it.
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, &owner_a, pname, &ann) == CN_OK && stat(txn, STAT_PROP_VALUES, pname, 1) == 1);
    CN_CHECK(end_commit(test, txn));

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(prop_set(txn, &wst, &owner_a, pname, nullptr) == CN_OK);
    seen = (struct props_seen){0};
    CN_CHECK(store_element_props(txn, &owner_a, see_prop, &seen) == CN_OK && seen.n == 0);
    CN_CHECK(stat(txn, STAT_PROP_VALUES, pname, 1) == 0);
    // A detached delete takes the relationship with it.
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_delete(txn, &wst, &wait, G, node_b, true) == CN_OK);
    CN_CHECK(stat(txn, STAT_NODES, 0, 0) == 1 && stat(txn, STAT_NODES, city, 0) == 0);
    CN_CHECK(stat(txn, STAT_RELS, knows, 0) == 0 && stat(txn, STAT_RELS, 0, 0) == 0);
    const struct store_owner owner_b = {.kind = FMT_TAG_NODE, .graph = G, .node = node_b};
    CN_CHECK(store_element_props(txn, &owner_b, see_prop, &seen) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(store_element_prop(txn, &owner_b, pname, single, &single_len, &single_lob, &single_found) ==
             CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(store_element_prop(txn, &owner_a, pname, single, &single_len, &single_lob, &single_found) == CN_OK &&
             !single_found);
    CN_CHECK(end_commit(test, txn));

    // Named graphs: CREATE twice fails unless SILENT, and DROP removes the quads and the graph.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    bool fresh = false;
    for (uint64_t subj = 1; subj <= 3; subj++) {
        memset(&wst, 0, sizeof wst);
        CN_CHECK(store_quad_put(txn, &wst, &wait, G, (const uint64_t[]){subj, 7, 8, 5}, &fresh) == CN_OK && fresh);
    }
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_quad_put(txn, &wst, &wait, G, (const uint64_t[]){1, 7, 8, 5}, &fresh) == CN_OK && !fresh);
    CN_CHECK(stat(txn, STAT_QUADS, 0, 5) == 3 && stat(txn, STAT_QUADS, 7, 0) == 3);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_named_graph_op(txn, &wst, &wait, G, 6, STORE_GRAPH_CREATE, false) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_named_graph_op(txn, &wst, &wait, G, 6, STORE_GRAPH_CREATE, false) == CN_ERR_SEMANTIC);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_named_graph_op(txn, &wst, &wait, G, 6, STORE_GRAPH_CREATE, true) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_named_graph_op(txn, &wst, &wait, G, 5, STORE_GRAPH_DROP, false) == CN_OK);
    CN_CHECK(stat(txn, STAT_QUADS, 0, 5) == 0 && stat(txn, STAT_QUADS, 0, 0) == 0);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_named_graph_op(txn, &wst, &wait, G, 5, STORE_GRAPH_DROP, false) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(end_commit(test, txn));

    large_old_value(test, &owner_a, person, pname, failed);
    label_coverage(test, set1, person, pname, failed);
    delete_then_put(test, failed);
    terms_and_ranges(test, failed);
    large_terms(test, failed);
    large_sets(test, person, pname, failed);
    term_sizes(test, failed);
    large_list(test, &owner_a, failed);
    unique_keys(test, failed);
    foreign_keys(test, failed);
    not_null(test, failed);
    search_indexes(test, failed);
    pmeta_delete(test, failed);
    endpoint_rules(test, failed);
    conflict_frees(test, failed);
    large_not_installed(test, failed);
}

CN_TEST(u_store_write_paths)
{
    struct txn_test *test = &write_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    CN_CHECK(store_start(store) == CN_ERR_MISUSE);
    CN_CHECK(store_index_ops_set(CAT_INDEX_VEC, &rec_ops) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, write_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- tree builds ---- */

enum : uint64_t { BUILT = 300, BUILD_G = 200 };

/* The KS_TREEDIR rows and the owner publication that a checkpoint commit installs, as ckpt's leader would. */
static bool install_published(struct txn_test *test, struct txn *txn)
{
    uint64_t owner = 0, n = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(txn, &owner, &n, &tree, &ctx);
    if (owner == 0 || n != 2) return false;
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
            bt_test_put(&test->b, &test->b.meta.tree, store_key_slice(&key), (cn_slice){val, (size_t)(out.p - val)},
                        BT_PUT_UPSERT) != CN_OK)
            return false;
    }
    return bt_test_publish_owner(&test->b, owner) == CN_OK;
}

static cn_status build_put(struct store_tree_build *build, cn_slice key, cn_slice value, bool lob)
{
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_tree_build_add(build, &wait, key, value, lob)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status build_add(struct store_tree_build *build, cn_slice key, cn_slice value)
{
    return build_put(build, key, value, false);
}

/* A row whose value is the temp large value large, which the build copies. */
static cn_status build_add_large(struct store_tree_build *build, cn_slice key, const val_ref *large)
{
    return build_put(build, key, (cn_slice){large->u.raw, sizeof(lob_loc)}, true);
}

static cn_status build_end(struct store_tree_build *build, struct store_tree_ref *ref)
{
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_tree_build_end(build, &wait, ref)) == CN_WAIT) spin(&wait);
    return status;
}

/* The pages that the KS_STAGED runs of owner hold, over all its builds. */
static uint64_t staged_pages(struct txn_test *test, uint64_t owner)
{
    static bt_cursor cur;
    uint8_t prefix[10] = {FMT_KS_STAGED >> 8, FMT_KS_STAGED & 0xFF};
    for (uint32_t i = 0; i < 8; i++) prefix[2 + i] = (uint8_t)(owner >> (56 - 8 * i));
    uint64_t pages = 0;
    cn_status status = bt_seek(&cur, bt_test_pool(&test->b), test->b.s.sm, &test->b.meta.tree,
                               (cn_slice){prefix, sizeof prefix}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK || key.len < sizeof prefix || val.len < 2 ||
            memcmp(key.ptr, prefix, sizeof prefix) != 0)
            break;
        pages += (uint64_t)val.ptr[0] | (uint64_t)val.ptr[1] << 8;
    }
    bt_cursor_close(&cur);
    return pages;
}

/* A build aborted beside the other builds of the transaction gives back every page that it staged, while theirs
 * stay. */
static void build_dropped(struct txn_test *test, struct txn *txn, int *failed)
{
    uint64_t owner = 0, n = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(txn, &owner, &n, &tree, &ctx);
    const uint64_t kept = staged_pages(test, owner);
    static struct store_tree_build dropped;
    static uint8_t bytes[2 + 120];
    bytes[0] = FMT_TAG_BYTES;
    bytes[1] = 120;
    CN_CHECK(owner != 0 && kept > 0 && store_tree_build_open(txn, FMT_KS_HIST, BUILD_G + 1, 0, &dropped) == CN_OK);
    for (uint64_t node = 1; node <= 10 * BUILT; node++) {
        struct store_key key;
        store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G + 1, node}, 2);
        CN_CHECK(build_add(&dropped, store_key_slice(&key), (cn_slice){bytes, sizeof bytes}) == CN_OK);
    }
    // The runs of a large value go under the build too.
    struct val_builder builder;
    const val_ref large = large_value(test, &builder, FMT_TAG_BYTES, 'd', 'e');
    struct store_key key;
    store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G + 1, 10 * BUILT + 1}, 2);
    CN_CHECK(large.tag == FMT_TAG_LOB_REF && build_add_large(&dropped, store_key_slice(&key), &large) == CN_OK);
    val_builder_close(&builder);
    CN_CHECK(staged_pages(test, owner) > kept);
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_tree_build_abort(&dropped, &wait)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK && staged_pages(test, owner) == kept);
    CN_CHECK(store_tree_build_abort(&dropped, &wait) == CN_OK);
}

/* A rollback gives back the pages of a finished build, also when the build was going to be published. */
static void build_rolled_back(struct txn_test *test, bool publish, int *failed)
{
    static struct store_tree_build hist;
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && store_tree_build_open(txn, FMT_KS_HIST, BUILD_G + 2, 0, &hist) == CN_OK);
    static uint8_t bytes[2 + 120];
    bytes[0] = FMT_TAG_BYTES;
    bytes[1] = 120;
    for (uint64_t node = 1; node <= BUILT; node++) {
        struct store_key key;
        store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G + 2, node}, 2);
        CN_CHECK(build_add(&hist, store_key_slice(&key), (cn_slice){bytes, sizeof bytes}) == CN_OK);
    }
    struct store_tree_ref built;
    CN_CHECK(build_end(&hist, &built) == CN_OK);
    if (publish) CN_CHECK(store_tree_publish(txn, &built, 1) == CN_OK);
    uint64_t owner = 0, n = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(txn, &owner, &n, &tree, &ctx);
    CN_CHECK(owner != 0 && staged_pages(test, owner) > 0);
    txn_rollback(txn);
    CN_CHECK(staged_pages(test, owner) == 0);
}

/* A packed KS_NPROP tree with row summaries and a slotted KS_HIST tree, built in one transaction and published by its
 * commit, are read back through the merged stream. */
static void build_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    static struct store_tree_build props, hist, bad;
    CN_CHECK(store_tree_build_open(txn, FMT_KS_STAGED, 0, 0, &bad) == CN_ERR_ARGUMENT);
    CN_CHECK(store_tree_build_open(txn, FMT_KS_NPROP, BUILD_G, 9, &bad) == CN_ERR_ARGUMENT);
    CN_CHECK(store_tree_build_open(txn, FMT_KS_FT_TERM, BUILD_G, 0, &bad) == CN_ERR_ARGUMENT);
    struct sch_wait_desc none = {0};
    CN_CHECK(store_tree_build_abort(&bad, &none) == CN_OK);
    CN_CHECK(store_tree_build_open(txn, FMT_KS_NPROP, BUILD_G, 0, &props) == CN_OK);
    CN_CHECK(store_tree_build_open(txn, FMT_KS_HIST, BUILD_G, 0, &hist) == CN_OK);
    for (uint64_t node = 1; node <= BUILT; node++) {
        struct store_key key;
        store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){BUILD_G, 7, node}, 3);
        uint8_t val[16] = {FMT_TAG_INTEGER};
        for (uint32_t i = 0; i < 8; i++) val[1 + i] = (uint8_t)((node * 3) >> (8 * i));
        CN_CHECK(build_add(&props, store_key_slice(&key), (cn_slice){val, 9}) == CN_OK);
        store_key_tag(&key, FMT_KS_HIST);
        key.len = 0;
        store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G, node}, 2);
        const uint8_t bytes[4] = {FMT_TAG_BYTES, 2, (uint8_t)node, (uint8_t)(node >> 8)};
        CN_CHECK(build_add(&hist, store_key_slice(&key), (cn_slice){bytes, sizeof bytes}) == CN_OK);
    }
    // A temp large value is copied into the tree, and a slice that is not one is refused.
    static struct val_builder builder;
    const val_ref large = large_value(test, &builder, FMT_TAG_BYTES, 'b', 'c');
    lob_loc temp;
    memcpy(&temp, large.u.raw, sizeof temp);
    struct store_key key;
    store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G, BUILT + 1}, 2);
    CN_CHECK(build_put(&hist, store_key_slice(&key), (cn_slice){large.u.raw, 8}, true) == CN_ERR_ARGUMENT);
    CN_CHECK(large.tag == FMT_TAG_LOB_REF && build_add_large(&hist, store_key_slice(&key), &large) == CN_OK);
    val_builder_close(&builder);
    // Keys out of order and keys of another graph are refused.
    store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G, 5}, 2);
    CN_CHECK(build_add(&hist, store_key_slice(&key), (cn_slice){(const uint8_t[]){FMT_TAG_TRUE}, 1}) ==
             CN_ERR_ARGUMENT);
    store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G + 1, 900}, 2);
    CN_CHECK(build_add(&hist, store_key_slice(&key), (cn_slice){(const uint8_t[]){FMT_TAG_TRUE}, 1}) ==
             CN_ERR_ARGUMENT);
    static struct store_tree_ref refs[2];
    CN_CHECK(build_end(&props, &refs[0]) == CN_OK && build_end(&hist, &refs[1]) == CN_OK);
    CN_CHECK(refs[0].ref.n_entries == BUILT && refs[1].ref.n_entries == BUILT + 1 && refs[0].keyspace == FMT_KS_NPROP);
    CN_CHECK(refs[0].ref.leaf_kind == FMT_PAGE_LEAF_PACKED && refs[1].ref.leaf_kind == FMT_PAGE_LEAF_SLOTTED);
    build_dropped(test, txn, failed);
    CN_CHECK(store_tree_publish(txn, refs, 0) == CN_ERR_ARGUMENT);
    CN_CHECK(store_tree_publish(txn, refs, 2) == CN_OK);
    CN_CHECK(install_published(test, txn));
    CN_CHECK(end_commit(test, txn));

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    static struct store_iter iter;
    memset(&iter, 0, sizeof iter);
    store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){BUILD_G, 7}, 2);
    CN_CHECK(store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_NPROP, BUILD_G, 0, store_key_slice(&key),
                             (cn_slice){nullptr, 0}, nullptr) == CN_OK);
    uint64_t seen = 0;
    const struct store_rows *rows = nullptr;
    cn_status status = CN_OK;
    while ((status = store_iter_next_rows(&iter, &rows)) == CN_OK)
        for (uint32_t i = 0; i < rows->n; i++) {
            const struct store_row *row = &rows->row[i];
            seen++;
            uint64_t node = 0, val = 0;
            for (uint32_t byte = 0; byte < 8; byte++) node = node << 8 | row->key.ptr[row->key.len - 8 + byte];
            for (uint32_t byte = 0; byte < 8; byte++) val |= (uint64_t)row->value.ptr[1 + byte] << (8 * byte);
            CN_CHECK(node == seen && row->value.ptr[0] == FMT_TAG_INTEGER && val == node * 3 && row->leaf != 0);
        }
    CN_CHECK(status == CN_EOF && seen == BUILT);
    store_iter_close(&iter);
    for (uint64_t node = 1; node <= BUILT; node += 37) {
        store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G, node}, 2);
        uint8_t val[STORE_DVAL_MAX];
        uint32_t len = 0;
        bool lob = false, found = false;
        CN_CHECK(store_point_read(txn, FMT_KS_HIST, BUILD_G, 0, store_key_slice(&key), val, &len, &lob, &found) ==
                 CN_OK);
        CN_CHECK(found && !lob && len == 4 && val[2] == (uint8_t)node);
    }
    store_key_ids(&key, FMT_KS_HIST, (const uint64_t[]){BUILD_G, BUILT + 1}, 2);
    static uint8_t ref[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    CN_CHECK(store_point_read(txn, FMT_KS_HIST, BUILD_G, 0, store_key_slice(&key), ref, &len, &lob, &found) == CN_OK);
    struct fmt_lob stored = {0};
    base_cursor cur = {ref, ref + len};
    CN_CHECK(found && lob && fmt_lob_decode(&cur, &stored) && stored.len == temp.lob.len);
    lob_loc loc = lob_loc_of(bt_test_pool(&test->b), test->b.s.sm, &stored);
    uint8_t last = 0;
    uint32_t n = 0;
    CN_CHECK(lob_read(bt_test_pool(&test->b), test->b.s.sm, &loc, stored.len - 1, &last, 1, &n) == CN_OK && n == 1 &&
             last == 'c');
    CN_CHECK(end_commit(test, txn));
    build_rolled_back(test, false, failed);
    build_rolled_back(test, true, failed);
}

CN_TEST(u_store_tree_build)
{
    struct txn_test *test = &write_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, build_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- interning requests ---- */

static bool tickets_free(const struct txn_test *test)
{
    const struct store_intern *srv = ((const struct store *)test->env.store)->intern;
    for (uint32_t i = 0; i < STORE_TICKETS; i++)
        if (srv->tickets[i].state != STORE_TICKET_FREE) return false;
    return true;
}

static uint64_t extents_used(struct txn_test *test)
{
    struct tmp_stats stats;
    tmp_space_stats(test->b.temp, &stats);
    return stats.extents_used;
}

static bool name_known(struct txn *txn, const uint8_t *name, uint32_t len)
{
    const cn_slice bytes = {name, len};
    const struct base_src src = base_src_slice(&bytes);
    bool found = true;
    uint64_t id = 0;
    return store_name_find(txn, FMT_NAME_LABEL, &src, &found, &id) == CN_OK && found;
}

enum : uint32_t { SPILL_N = 40, SPILL_LEN = 100, LARGE_LEN = 3000, LARGE_SET = 200 };

/* Names of SPILL_LEN bytes, which together go past the inline bytes of a ticket: prefix, then the index. */
static void spill_names(char names[SPILL_N][SPILL_LEN], val_ref *vals, char prefix)
{
    for (uint32_t i = 0; i < SPILL_N; i++) {
        memset(names[i], prefix, SPILL_LEN);
        names[i][0] = (char)('A' + i % 26);
        names[i][1] = (char)('A' + i / 26);
        vals[i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)names[i], SPILL_LEN}};
    }
}

static void intern_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const uint64_t extents = extents_used(test);

    // New ids come in submission order. A name given twice in one request is written once.
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const val_ref order[4] = {{.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"o1", 2}},
                              {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"o2", 2}},
                              {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"o1", 2}},
                              {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"o3", 2}}};
    uint64_t ids[SPILL_N] = {0};
    CN_CHECK(intern_n(txn, &wst, FMT_NAME_LABEL, order, 4, ids) == CN_OK);
    CN_CHECK(ids[1] == ids[0] + 1 && ids[2] == ids[0] && ids[3] == ids[0] + 2);

    // A request past the inline bytes spills to a temp stream, which is read back in order and dropped.
    static char names[SPILL_N][SPILL_LEN];
    val_ref vals[SPILL_N];
    spill_names(names, vals, 's');
    CN_CHECK(intern_n(txn, &wst, FMT_NAME_LABEL, vals, SPILL_N, ids) == CN_OK);
    for (uint32_t i = 1; i < SPILL_N; i++) CN_CHECK(ids[i] == ids[0] + i);
    CN_CHECK(extents_used(test) == extents);

    // A name and a set past the inline limit are large values, found again by their full value.
    static char large[2][LARGE_LEN];
    memset(large, 'l', sizeof large);
    large[1][LARGE_LEN - 1] = 'm';
    const uint64_t large_a = name_id(txn, FMT_NAME_LABEL, large[0], LARGE_LEN);
    const uint64_t large_b = name_id(txn, FMT_NAME_LABEL, large[1], LARGE_LEN);
    CN_CHECK(large_a != 0 && large_b != 0 && large_a != large_b);
    CN_CHECK(name_id(txn, FMT_NAME_LABEL, large[1], LARGE_LEN) == large_b);
    CN_CHECK(name_known(txn, (const uint8_t *)large[0], LARGE_LEN));
    uint8_t text[64];
    uint32_t text_n = 0;
    uint64_t text_len = 0;
    CN_CHECK(store_name_prefix(txn, FMT_NAME_LABEL, large_b, text, sizeof text, &text_n, &text_len) == CN_OK);
    CN_CHECK(text_n == sizeof text && text_len == LARGE_LEN && memcmp(text, large[1], sizeof text) == 0);
    // Names are read back whole by id. An unknown id is not found, and a set is not a name.
    static uint8_t whole[LARGE_LEN];
    struct test_sink sink = {{test_write}, whole, 0};
    CN_CHECK(store_name_get(txn, FMT_NAME_LABEL, large_b, &sink.sink) == CN_OK && sink.len == LARGE_LEN &&
             memcmp(whole, large[1], LARGE_LEN) == 0);
    sink.len = 0;
    CN_CHECK(store_name_get(txn, FMT_NAME_LABEL, name_id(txn, FMT_NAME_LABEL, "o2", 2), &sink.sink) == CN_OK &&
             sink.len == 2 && memcmp(whole, "o2", 2) == 0);
    CN_CHECK(store_name_get(txn, FMT_NAME_LABEL, large_b + 1000, &sink.sink) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(store_name_get(txn, FMT_NAME_PROP_SET, 1, &sink.sink) == CN_ERR_ARGUMENT);
    static uint64_t set[LARGE_SET];
    for (uint32_t i = 0; i < LARGE_SET; i++) set[i] = 2 * i + 1;
    const uint64_t set_a = set_id(txn, FMT_NAME_PROP_SET, set, LARGE_SET);
    set[LARGE_SET - 1]++;
    const uint64_t set_b = set_id(txn, FMT_NAME_PROP_SET, set, LARGE_SET);
    CN_CHECK(set_a != 0 && set_b != 0 && set_a != set_b && set_id(txn, FMT_NAME_PROP_SET, set, LARGE_SET) == set_b);

    // A commit that waits once is called again alone, and the request completes.
    const uint32_t calls = atomic_load(&commit_calls);
    atomic_store(&commit_mode, COMMIT_ONCE);
    CN_CHECK(name_id(txn, FMT_NAME_LABEL, "w1", 2) != 0 && atomic_load(&commit_calls) == calls + 2);
    CN_CHECK(end_commit(test, txn));

    // A statement dropped while its ticket is queued: the task skips and frees the ticket, and serves the next one.
    struct txn *sys = nullptr;
    CN_CHECK(txn_system_begin(test->mgr, &sys) == CN_OK);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    spill_names(names, vals, 'q');
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, FMT_NAME_LABEL, 0, 0, vals, SPILL_N, ids) == CN_WAIT);
    txn_rollback(txn);
    txn_system_end(sys);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && name_id(txn, FMT_NAME_LABEL, "after1", 6) != 0);
    CN_CHECK(!name_known(txn, (const uint8_t *)names[0], SPILL_LEN));
    CN_CHECK(tickets_free(test) && extents_used(test) == extents);

    // A statement dropped while the task commits its entries: the entries stay, and the ticket is freed after the
    // commit.
    struct txn *dropped = begin_stmt(test);
    CN_CHECK(dropped != nullptr);
    atomic_store(&commit_parked, 0);
    atomic_store(&commit_mode, COMMIT_HOLD);
    memset(&wst, 0, sizeof wst);
    const val_ref held = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"held", 4}};
    CN_CHECK(store_intern_n(dropped, &wst, &wait, FMT_KS_NAMES, FMT_NAME_LABEL, 0, 0, &held, 1, ids) == CN_WAIT);
    while (atomic_load(&commit_parked) == 0) cn_test_yield();
    txn_rollback(dropped);
    atomic_fetch_add(&hold_word, 1);
    sch_wake(test->env.sch, &hold_word);
    CN_CHECK(name_id(txn, FMT_NAME_LABEL, "after2", 6) != 0 && name_known(txn, (const uint8_t *)"held", 4));
    CN_CHECK(tickets_free(test));
    CN_CHECK(end_commit(test, txn));
}

/* Two statements intern the same new names at once. */
enum : uint32_t { RACE_ROUNDS = 20 };
static uint64_t race_ids[2][RACE_ROUNDS];

static void race_body(void *arg, uint32_t index, int *failed)
{
    struct txn_test *test = arg;
    for (uint32_t round = 0; round < RACE_ROUNDS; round++) {
        const char name[8] = {'r', (char)('a' + round), 0};
        struct txn *txn = begin_stmt(test);
        CN_CHECK(txn != nullptr);
        race_ids[index][round] = name_id(txn, FMT_NAME_RTYPE, name, 2);
        txn_rollback(txn);
    }
}

static bool intern_start(struct txn_test *test, uint32_t workers, struct store **store)
{
    const uint8_t key[FMT_KEY_HASH_BYTES] = {4, 5, 6};
    if (txn_test_start_n(test, workers, 0) != CN_OK) return false;
    if (store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, store) != CN_OK) return false;
    if (store_start(*store) != CN_OK) return false;
    test->env.store = *store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    return true;
}

CN_TEST(u_store_intern_tickets)
{
    struct txn_test *test = &write_test;
    struct store *store = nullptr;
    CN_CHECK(intern_start(test, 2, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, intern_body, test));
    store_close(store);
    txn_test_stop(test);
}

CN_TEST(u_store_intern_race)
{
    struct txn_test *test = &write_test;
    struct store *store = nullptr;
    CN_CHECK(intern_start(test, 3, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 2, race_body, test));
    for (uint32_t round = 0; round < RACE_ROUNDS; round++)
        CN_CHECK(race_ids[0][round] != 0 && race_ids[0][round] == race_ids[1][round]);
    CN_CHECK(tickets_free(test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- user ids ---- */

static cn_status set_id_of(struct txn *txn, const struct store_owner *owner, const val_ref *id)
{
    struct store_wstate wst = {0};
    return prop_set(txn, &wst, owner, FMT_PROP_USERID, id);
}

static bool id_holder(struct txn *txn, uint8_t kind, const val_ref *id, uint64_t *node)
{
    bool found = false;
    struct store_owner owner = {0};
    if (store_userid_find(txn, G, kind, id, &found, &owner) != CN_OK) return false;
    *node = found ? (kind == FMT_TAG_NODE ? owner.node : owner.rel_id) : 0;
    return true;
}

/* User ids (06-model.md, 07-mvcc.md): "@id" is reserved at creation. An id finds its element, moves with a change,
 * leaves with a delete and is then free. A second holder is refused and a concurrent one conflicts. Cut twins are told
 * apart by their full ids, and relationships keep their own ids. */
static void userid_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct sch_wait_desc wait = {0};
    struct store_wstate wst = {0};
    const cn_slice dname = {(const uint8_t *)"default", 7}, gname = {(const uint8_t *)"g", 1};
    const struct base_src dsrc = base_src_slice(&dname), gsrc = base_src_slice(&gname);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    CN_CHECK(txn_system_begin(test->mgr, &sys) == CN_OK && txn_stmt_begin(sys, true, &sys_stmt) == CN_OK);
    CN_CHECK(store_graph_create(sys, &wst, &wait, &dsrc, 1) == CN_OK);
    CN_CHECK(txn_stmt_end(sys, CN_OK) == CN_OK && txn_test_publish(test, sys) == CN_OK);
    txn_system_end(sys);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    memset(&wst, 0, sizeof wst);
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK);
    CN_CHECK(name_id(txn, FMT_NAME_PROPERTY, "@id", 3) == FMT_PROP_USERID);
    const val_ref one = text_of("v1"), two = text_of("v2");
    uint64_t node_a = 0, node_b = 0, node_c = 0, rel = 0, got = 0;
    CN_CHECK(member(txn, 0, &node_a) == CN_OK && member(txn, 0, &node_b) == CN_OK && member(txn, 0, &node_c) == CN_OK);
    const struct store_owner owner_a = {.kind = FMT_TAG_NODE, .graph = G, .node = node_a};
    const struct store_owner owner_b = {.kind = FMT_TAG_NODE, .graph = G, .node = node_b};
    const struct store_owner owner_c = {.kind = FMT_TAG_NODE, .graph = G, .node = node_c};
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_rel_create(txn, &wst, &wait, G, node_a, 5, node_b, &rel) == CN_OK);
    const struct store_owner rel_owner = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = G, .node = node_a, .type = 5, .dst = node_b, .rel_id = rel};
    CN_CHECK(set_id_of(txn, &owner_a, &one) == CN_OK && set_id_of(txn, &rel_owner, &one) == CN_OK);
    CN_CHECK(id_holder(txn, FMT_TAG_NODE, &one, &got) && got == node_a &&
             id_holder(txn, FMT_TAG_RELATIONSHIP, &one, &got) && got == rel);
    CN_CHECK(set_id_of(txn, &owner_a, &one) == CN_OK && end_commit(test, txn));
    // A second holder is refused, a change moves the id, and a delete frees the id for a new element.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && refused(txn, set_id_of(txn, &owner_b, &one), CN_ERR_CONSTRAINT));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_id_of(txn, &owner_a, &two) == CN_OK && id_holder(txn, FMT_TAG_NODE, &one, &got) &&
             got == 0);
    CN_CHECK(id_holder(txn, FMT_TAG_NODE, &two, &got) && got == node_a && set_id_of(txn, &owner_b, &one) == CN_OK);
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(txn != nullptr && store_rel_delete(txn, &wst, &wait, G, node_a, 5, node_b, rel) == CN_OK);
    CN_CHECK(id_holder(txn, FMT_TAG_RELATIONSHIP, &one, &got) && got == 0);
    CN_CHECK(delete_node(txn, node_b) == CN_OK && id_holder(txn, FMT_TAG_NODE, &one, &got) && got == 0);
    CN_CHECK(set_id_of(txn, &owner_c, &one) == CN_OK && id_holder(txn, FMT_TAG_NODE, &one, &got) && got == node_c);
    CN_CHECK(end_commit(test, txn));
    // Two writers of one id: the second conflicts while the first is active.
    struct txn *first = begin_stmt(test), *second = begin_stmt(test);
    CN_CHECK(first != nullptr && second != nullptr && set_id_of(first, &owner_c, &two) == CN_ERR_CONSTRAINT);
    txn_rollback(first);
    first = begin_stmt(test);
    const val_ref three = text_of("v3");
    CN_CHECK(first != nullptr && set_id_of(first, &owner_a, &three) == CN_OK);
    CN_CHECK(refused(second, set_id_of(second, &owner_c, &three), CN_ERR_CONFLICT));
    CN_CHECK(end_commit(test, first));
    // Cut twins under a constant hash take disambiguators 0 and 1 and resolve by their full ids.
    void (*saved)(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool, uint8_t[16]) = fmt_key_hash;
    fmt_key_hash = constant_hash;
    static char longs[2][600];
    val_ref twins[2];
    for (uint32_t i = 0; i < 2; i++) {
        memset(longs[i], 'u', sizeof longs[i]);
        longs[i][599] = (char)('0' + i);
        twins[i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)longs[i], 600}};
    }
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_id_of(txn, &owner_a, &twins[0]) == CN_OK &&
             set_id_of(txn, &owner_c, &twins[1]) == CN_OK);
    CN_CHECK(id_holder(txn, FMT_TAG_NODE, &twins[0], &got) && got == node_a);
    CN_CHECK(id_holder(txn, FMT_TAG_NODE, &twins[1], &got) && got == node_c && end_commit(test, txn));
    txn = begin_stmt(test);
    uint64_t node_d = 0;
    CN_CHECK(txn != nullptr && member(txn, 0, &node_d) == CN_OK);
    const struct store_owner owner_d = {.kind = FMT_TAG_NODE, .graph = G, .node = node_d};
    CN_CHECK(refused(txn, set_id_of(txn, &owner_d, &twins[1]), CN_ERR_CONSTRAINT));
    fmt_key_hash = saved;
}

CN_TEST(u_model_userid)
{
    struct txn_test *test = &write_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {4, 5, 6};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, userid_body, test));
    store_close(store);
    txn_test_stop(test);
}
