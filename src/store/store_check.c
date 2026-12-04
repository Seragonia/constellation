#include <stdatomic.h>
#include <string.h>

#include "sort.h"
#include "store_internal.h"

enum : uint32_t { CK_SORT_SLABS = SORT_SLABS_MIN, CK_SIDE_MAX = 1 + FMT_KEY_MAX, CK_CANON_MAX = 32 };

enum ck_ks { CK_NODE, CK_OUT, CK_IN, CK_LABEL, CK_RTYPE, CK_NPROP, CK_EPROP, CK_STAT, CK_COUNT };

struct ck_kinfo {
    uint16_t tag;
    uint16_t len;
};
static const struct ck_kinfo ck_kinfo[CK_COUNT] = {
    [CK_NODE] = {FMT_KS_NODE, 18},   [CK_OUT] = {FMT_KS_OUT, 42},        [CK_IN] = {FMT_KS_IN, 42},
    [CK_LABEL] = {FMT_KS_LABEL, 26}, [CK_RTYPE] = {FMT_KS_RTYPE, 34},    [CK_NPROP] = {FMT_KS_NPROP, 26},
    [CK_EPROP] = {FMT_KS_EPROP, 26}, [CK_STAT] = {FMT_KS_STATDELTA, 35},
};

struct ck_col {
    uint8_t side;
    uint8_t n;
    uint16_t off[4];
};
struct ck_feed {
    enum ck_ks ks;
    uint8_t n;
    struct ck_col rec[2];
};

struct ck_cursor {
    struct store_iter *it;
    const struct run_ctx *ctx;
    const struct store_rows *rows;
    uint32_t pos;
    bool eof;
};

struct check {
    struct store_iter it[2];
    struct sorter sst;
    struct run_ctx run;
    const struct run_ctx *ctx;
    struct txn *txn;
    uint64_t graph;
    store_check_sink_fn *sink;
    void *sink_ctx;
    struct store_check_problem prob;
    uint64_t count[CK_COUNT];
    uint32_t bad;
    uint64_t arrival;
    bool has_prev, group_open;
    uint32_t prev_len, group_len;
    uint8_t prev[FMT_KEY_MAX];
    uint8_t group[CK_CANON_MAX];
    uint64_t side_n[2];
    uint32_t side_len[2];
    uint8_t side[2][CK_SIDE_MAX];
};
static_assert(sizeof(struct check) <= STORE_CHECK_BYTES);

static uint64_t be64(const uint8_t *p)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val = (val << 8) | p[i];
    return val;
}

static int64_t le64(const uint8_t *p)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val |= (uint64_t)p[i] << (8 * i);
    return (int64_t)val;
}

static bool corrupt(cn_status status)
{
    return status == CN_ERR_CORRUPT_PAGE || status == CN_ERR_CORRUPT_TRUNCATED;
}

static bool gated(const struct check *st, uint32_t mask)
{
    return (st->bad & mask) != 0;
}

static cn_status report(struct check *st, uint8_t kind, uint16_t ks, uint8_t stat, uint64_t subject, cn_slice key,
                        int64_t expected, int64_t found)
{
    st->prob = (struct store_check_problem){.kind = kind,
                                            .stat = stat,
                                            .keyspace = ks,
                                            .graph = st->graph,
                                            .subject = subject,
                                            .expected = expected,
                                            .found = found,
                                            .key = key};
    return st->sink(st->sink_ctx, &st->prob);
}

static cn_status report_row(struct check *st, uint8_t kind, cn_slice key, int64_t expected, int64_t found)
{
    const uint16_t ks = (uint16_t)(((uint32_t)key.ptr[0] << 8) | key.ptr[1]);
    return report(st, kind, ks, 0, 0, key, expected, found);
}

static cn_status fail(struct check *st, uint32_t mask, uint16_t ks, cn_status status)
{
    if (!corrupt(status)) return status;
    st->bad |= mask;
    st->prob =
        (struct store_check_problem){.kind = STORE_CHECK_CORRUPT, .keyspace = ks, .status = status, .graph = st->graph};
    return st->sink(st->sink_ctx, &st->prob);
}

static cn_status open_ks(struct check *st, struct store_iter *it, uint16_t tag)
{
    return store_iter_open(it, st->txn, st->ctx, tag, st->graph, 0, (cn_slice){nullptr, 0}, (cn_slice){nullptr, 0},
                           nullptr);
}

static cn_status cur_peek(struct ck_cursor *cur, const struct store_row **row)
{
    while (cur->rows == nullptr || cur->pos == cur->rows->n) {
        if (cur->eof) return CN_EOF;
        if (cur->ctx->cancel != nullptr && atomic_load_explicit(cur->ctx->cancel, memory_order_acquire) != 0)
            return CN_ERR_CANCELLED;
        cn_status status = store_iter_next_rows(cur->it, &cur->rows);
        if (status == CN_EOF) {
            cur->eof = true;
        } else if (status != CN_OK) {
            return status;
        }
        cur->pos = 0;
    }
    *row = &cur->rows->row[cur->pos];
    return CN_OK;
}

static cn_status sort_put(struct check *st, const uint8_t *key, uint32_t key_len, uint64_t seq, const uint8_t *payload,
                          uint32_t payload_len)
{
    bool stored = false;
    CN_TRY(sort_add(&st->sst, key, key_len, seq, payload, payload_len, &stored));
    while (!stored) {
        for (bool done = false; !done;) CN_TRY(sort_spill_step(&st->sst, &done));
        CN_TRY(sort_add(&st->sst, key, key_len, seq, payload, payload_len, &stored));
    }
    return CN_OK;
}

static cn_status feed_one(struct check *st, const struct ck_col *col, cn_slice row)
{
    uint8_t canon[CK_CANON_MAX];
    for (uint32_t i = 0; i < col->n; i++) memcpy(canon + 8 * i, row.ptr + col->off[i], 8);
    uint8_t payload[CK_SIDE_MAX];
    payload[0] = col->side;
    memcpy(payload + 1, row.ptr, row.len);
    const uint64_t seq = ((uint64_t)col->side << 48) | st->arrival++;
    return sort_put(st, canon, 8u * col->n, seq, payload, (uint32_t)(row.len + 1));
}

static cn_status feed_ks(struct check *st, const struct ck_feed *feed)
{
    struct store_iter *it = &st->it[0];
    cn_status status = open_ks(st, it, ck_kinfo[feed->ks].tag);
    if (status == CN_OK) {
        struct ck_cursor cur = {.it = it, .ctx = st->ctx};
        for (;;) {
            const struct store_row *row = nullptr;
            status = cur_peek(&cur, &row);
            if (status != CN_OK) break;
            cur.pos++;
            if (row->key.len != ck_kinfo[feed->ks].len) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            for (uint32_t i = 0; i < feed->n && status == CN_OK; i++) status = feed_one(st, &feed->rec[i], row->key);
            if (status != CN_OK) break;
        }
        if (status == CN_EOF) status = CN_OK;
    }
    store_iter_close(it);
    return fail(st, 1u << feed->ks, ck_kinfo[feed->ks].tag, status);
}

static void group_start(struct check *st, cn_slice key)
{
    memcpy(st->group, key.ptr, key.len);
    st->group_len = (uint32_t)key.len;
    st->group_open = true;
    st->side_n[0] = st->side_n[1] = 0;
    st->side_len[0] = st->side_len[1] = 0;
}

static bool group_is(const struct check *st, cn_slice key)
{
    return st->group_open && st->group_len == key.len && memcmp(st->group, key.ptr, key.len) == 0;
}

static cn_status report_side(struct check *st, uint8_t kind, uint32_t side, int64_t expected, int64_t found)
{
    const cn_slice row = {st->side[side] + 1, st->side_len[side] - 1};
    return report_row(st, kind, row, expected, found);
}

static cn_status group_exact_end(struct check *st)
{
    const uint64_t n0 = st->side_n[0], n1 = st->side_n[1];
    if (n0 == 1 && n1 == 1) return CN_OK;
    if (n0 == 0 || n1 == 0) {
        const uint32_t side = n0 == 0 ? 1u : 0u;
        return report_side(st, STORE_CHECK_TWIN, side, (int64_t)st->side_n[1 - side], (int64_t)st->side_n[side]);
    }
    const uint32_t side = n0 > 1 ? 0u : 1u;
    return report_side(st, STORE_CHECK_DUPLICATE, side, 1, (int64_t)st->side_n[side]);
}

static cn_status drain_exact(struct check *st)
{
    st->group_open = false;
    for (;;) {
        cn_slice key, payload;
        cn_status status = sort_next(&st->sst, &key, &payload);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (st->group_open && !group_is(st, key)) {
            CN_TRY(group_exact_end(st));
            st->group_open = false;
        }
        if (!st->group_open) group_start(st, key);
        const uint32_t side = payload.ptr[0];
        st->side_n[side]++;
        if (st->side_len[side] == 0) {
            memcpy(st->side[side], payload.ptr, payload.len);
            st->side_len[side] = (uint32_t)payload.len;
        }
    }
    if (st->group_open) CN_TRY(group_exact_end(st));
    st->group_open = false;
    return CN_OK;
}

static cn_status drain_exists(struct check *st)
{
    st->group_open = false;
    for (;;) {
        cn_slice key, payload;
        cn_status status = sort_next(&st->sst, &key, &payload);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (!group_is(st, key)) group_start(st, key);
        const cn_slice row = {payload.ptr + 1, payload.len - 1};
        if (payload.ptr[0] == 0) {
            st->side_n[0]++;
            if (st->side_n[0] == 2) CN_TRY(report_row(st, STORE_CHECK_DUPLICATE, row, 1, 2));
        } else if (st->side_n[0] == 0) {
            CN_TRY(report_row(st, STORE_CHECK_MISSING, row, 1, 0));
        }
    }
    st->group_open = false;
    return CN_OK;
}

static cn_status sort_begin(struct check *st, uint32_t key_len)
{
    const struct sort_spec spec = {.slabs = CK_SORT_SLABS, .prefix_len = key_len, .limit = UINT64_MAX};
    return sort_open(&st->sst, &st->run, &spec);
}

static cn_status sort_ready(struct check *st)
{
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&st->sst, &ready));
    return CN_OK;
}

static cn_status run_sorted(struct check *st, const struct ck_feed *feeds, uint32_t n, bool exact)
{
    uint32_t mask = 0;
    for (uint32_t i = 0; i < n; i++) mask |= 1u << feeds[i].ks;
    if (gated(st, mask)) return CN_OK;
    CN_TRY(sort_begin(st, 8u * feeds[0].rec[0].n));
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n && status == CN_OK; i++) status = feed_ks(st, &feeds[i]);
    if (status == CN_OK && !gated(st, mask)) {
        status = sort_ready(st);
        if (status == CN_OK) status = exact ? drain_exact(st) : drain_exists(st);
    }
    sort_close(&st->sst);
    return status;
}

static cn_status pass_order(struct check *st, enum ck_ks ks)
{
    struct store_iter *it = &st->it[0];
    cn_status status = open_ks(st, it, ck_kinfo[ks].tag);
    uint64_t n = 0;
    if (status == CN_OK) {
        struct ck_cursor cur = {.it = it, .ctx = st->ctx};
        for (;;) {
            const struct store_row *row = nullptr;
            status = cur_peek(&cur, &row);
            if (status != CN_OK) break;
            cur.pos++;
            n++;
            if (row->key.len != ck_kinfo[ks].len) {
                st->bad |= 1u << ks;
                status = report(st, STORE_CHECK_CORRUPT, ck_kinfo[ks].tag, 0, 0, row->key, ck_kinfo[ks].len, 0);
                break;
            }
            if (st->has_prev && store_key_cmp((cn_slice){st->prev, st->prev_len}, row->key) >= 0)
                status = report(st, STORE_CHECK_ORDER, ck_kinfo[ks].tag, 0, 0, row->key, 0, 0);
            if (status != CN_OK) break;
            memcpy(st->prev, row->key.ptr, row->key.len);
            st->prev_len = (uint32_t)row->key.len;
            st->has_prev = true;
        }
        if (status == CN_EOF) status = CN_OK;
    }
    store_iter_close(it);
    st->has_prev = false;
    st->count[ks] = n;
    return fail(st, 1u << ks, ck_kinfo[ks].tag, status);
}

static cn_status step_group(struct ck_cursor *cur, uint64_t *subject, uint64_t *count)
{
    const struct store_row *row = nullptr;
    cn_status status = cur_peek(cur, &row);
    if (status != CN_OK) return status;
    *subject = be64(row->key.ptr + 10);
    *count = 0;
    for (;;) {
        status = cur_peek(cur, &row);
        if (status == CN_EOF) return CN_OK;
        if (status != CN_OK) return status;
        if (be64(row->key.ptr + 10) != *subject) return CN_OK;
        cur->pos++;
        (*count)++;
    }
}

static cn_status step_stat(struct ck_cursor *cur, uint8_t stat, uint64_t bval, bool keep_zero, uint64_t *subject,
                           int64_t *value, const struct store_row **out)
{
    for (;;) {
        const struct store_row *row = nullptr;
        cn_status status = cur_peek(cur, &row);
        if (status != CN_OK) return status;
        cur->pos++;
        if (row->key.ptr[10] != stat || be64(row->key.ptr + 19) != bval || be64(row->key.ptr + 27) != 0) continue;
        if (row->value_is_lob || row->value.len != 9 || row->value.ptr[0] != FMT_TAG_INTEGER)
            return CN_ERR_CORRUPT_PAGE;
        if (!keep_zero && be64(row->key.ptr + 11) == 0) continue;
        *subject = be64(row->key.ptr + 11);
        *value = le64(row->value.ptr + 1);
        *out = row;
        return CN_OK;
    }
}

static cn_status join_run(struct check *st, uint8_t stat, uint64_t bval, bool keep_zero)
{
    struct ck_cursor g = {.it = &st->it[0], .ctx = st->ctx}, s = {.it = &st->it[1], .ctx = st->ctx};
    uint64_t gsub = 0, gcnt = 0, ssub = 0;
    int64_t sval = 0;
    const struct store_row *srow = nullptr;
    cn_status gs = step_group(&g, &gsub, &gcnt);
    if (gs != CN_OK && gs != CN_EOF) return gs;
    cn_status ss = step_stat(&s, stat, bval, keep_zero, &ssub, &sval, &srow);
    if (ss != CN_OK && ss != CN_EOF) return ss;
    bool ghave = gs == CN_OK, shave = ss == CN_OK;
    while (ghave || shave) {
        if (ghave && (!shave || gsub < ssub)) {
            CN_TRY(report(st, STORE_CHECK_STAT, ck_kinfo[CK_STAT].tag, stat, gsub, (cn_slice){nullptr, 0},
                          (int64_t)gcnt, 0));
            gs = step_group(&g, &gsub, &gcnt);
            ghave = gs == CN_OK;
            if (gs != CN_OK && gs != CN_EOF) return gs;
        } else if (shave && (!ghave || ssub < gsub)) {
            CN_TRY(report(st, STORE_CHECK_STAT, ck_kinfo[CK_STAT].tag, stat, ssub, srow->key, 0, sval));
            ss = step_stat(&s, stat, bval, keep_zero, &ssub, &sval, &srow);
            shave = ss == CN_OK;
            if (ss != CN_OK && ss != CN_EOF) return ss;
        } else {
            if (gcnt != (uint64_t)sval)
                CN_TRY(report(st, STORE_CHECK_STAT, ck_kinfo[CK_STAT].tag, stat, gsub, srow->key, (int64_t)gcnt, sval));
            gs = step_group(&g, &gsub, &gcnt);
            ghave = gs == CN_OK;
            if (gs != CN_OK && gs != CN_EOF) return gs;
            ss = step_stat(&s, stat, bval, keep_zero, &ssub, &sval, &srow);
            shave = ss == CN_OK;
            if (ss != CN_OK && ss != CN_EOF) return ss;
        }
    }
    return CN_OK;
}

/* keep_zero: subject 0 is a property; for counts it is the total, which totals checks. */
static cn_status join(struct check *st, uint8_t stat, uint64_t bval, enum ck_ks gk, bool keep_zero)
{
    const uint32_t mask = (1u << gk) | (1u << CK_STAT);
    if (gated(st, mask)) return CN_OK;
    cn_status status = open_ks(st, &st->it[0], ck_kinfo[gk].tag);
    if (status == CN_OK) {
        status = open_ks(st, &st->it[1], FMT_KS_STATDELTA);
        if (status == CN_OK) status = join_run(st, stat, bval, keep_zero);
        store_iter_close(&st->it[1]);
    }
    store_iter_close(&st->it[0]);
    return fail(st, mask, ck_kinfo[gk].tag, status);
}

static cn_status totals(struct check *st)
{
    static const uint8_t stat_of[2] = {STAT_NODES, STAT_RELS};
    static const enum ck_ks ks_of[2] = {CK_NODE, CK_OUT};
    for (uint32_t i = 0; i < 2; i++) {
        const uint32_t mask = (1u << ks_of[i]) | (1u << CK_STAT);
        if (gated(st, mask)) continue;
        int64_t value = 0;
        cn_status status = store_stat_read(st->txn, st->graph, stat_of[i], (const uint64_t[]){0, 0, 0}, &value);
        if (status == CN_OK && value != (int64_t)st->count[ks_of[i]])
            status = report(st, STORE_CHECK_STAT, ck_kinfo[CK_STAT].tag, stat_of[i], 0, (cn_slice){nullptr, 0},
                            (int64_t)st->count[ks_of[i]], value);
        CN_TRY(fail(st, mask, ck_kinfo[CK_STAT].tag, status));
    }
    return CN_OK;
}

static const struct ck_feed twin_out_in[] = {
    {CK_OUT, 1, {{0, 4, {10, 18, 26, 34}}}},
    {CK_IN, 1, {{1, 4, {26, 18, 10, 34}}}},
};
static const struct ck_feed twin_rtype_out[] = {
    {CK_RTYPE, 1, {{0, 3, {10, 18, 26}}}},
    {CK_OUT, 1, {{1, 3, {18, 10, 34}}}},
};
static const struct ck_feed endpoints[] = {
    {CK_NODE, 1, {{0, 1, {10}}}},  {CK_OUT, 2, {{1, 1, {10}}, {1, 1, {26}}}},
    {CK_LABEL, 1, {{1, 1, {18}}}}, {CK_RTYPE, 1, {{1, 1, {18}}}},
    {CK_NPROP, 1, {{1, 1, {18}}}},
};
static const struct ck_feed rel_ids[] = {
    {CK_OUT, 1, {{0, 1, {34}}}},
    {CK_EPROP, 1, {{1, 1, {18}}}},
};

cn_status store_check_graph(struct txn *txn, const struct run_ctx *ctx, uint64_t graph, struct store_check *check,
                            store_check_sink_fn *sink, void *sink_ctx)
{
    struct check *st = (struct check *)(void *)check->opaque;
    memset(st, 0, sizeof *st);
    st->txn = txn;
    st->ctx = ctx;
    st->run = *ctx;
    st->graph = graph;
    st->sink = sink;
    st->sink_ctx = sink_ctx;
    cn_status status = CN_OK;
    for (uint32_t ks = 0; status == CN_OK && ks < CK_COUNT; ks++) status = pass_order(st, (enum ck_ks)ks);
    if (status == CN_OK) status = totals(st);
    if (status == CN_OK) status = join(st, STAT_NODES, 0, CK_LABEL, false);
    if (status == CN_OK) status = join(st, STAT_RELS, 0, CK_RTYPE, false);
    if (status == CN_OK) status = join(st, STAT_PROP_VALUES, 1, CK_NPROP, true);
    if (status == CN_OK) status = join(st, STAT_PROP_VALUES, 2, CK_EPROP, true);
    if (status == CN_OK) status = run_sorted(st, twin_out_in, 2, true);
    if (status == CN_OK) status = run_sorted(st, twin_rtype_out, 2, true);
    if (status == CN_OK) status = run_sorted(st, endpoints, 5, false);
    if (status == CN_OK) status = run_sorted(st, rel_ids, 2, false);
    return status;
}
