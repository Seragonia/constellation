#include <stdatomic.h>
#include <string.h>

#include "sort.h"
#include "store_internal.h"

enum : uint32_t { CK_SORT_SLABS = SORT_SLABS_MIN, CK_SIDE_MAX = 1 + FMT_KEY_MAX, CK_CANON_MAX = 32 };

enum ck_ks { CK_NODE, CK_OUT, CK_IN, CK_LABEL, CK_RTYPE, CK_NPROP, CK_EPROP, CK_STAT, CK_COUNT };

/* The steps of one walk, in order: a pass over each keyspace, the totals, the statistics joins, the twins, the
 * endpoints and the relationship ids. */
enum ck_step {
    STEP_TOTALS = CK_COUNT,
    STEP_JOIN = STEP_TOTALS + 2,
    STEP_TWIN = STEP_JOIN + 4,
    STEP_ENDPOINTS = STEP_TWIN + 2,
    STEP_RELIDS,
    STEP_LABELS,
    STEP_NPROPS,
    STEP_EPROPS,
    STEP_COUNT,
};

enum ck_rs_phase : uint8_t { CK_RS_NEW, CK_RS_FEED, CK_RS_READY, CK_RS_DRAIN };

struct ck_kinfo {
    uint16_t tag;
    uint16_t len;
};
static const struct ck_kinfo ck_kinfo[CK_COUNT] = {
    [CK_NODE] = {FMT_KS_NODE, 18},   [CK_OUT] = {FMT_KS_OUT, 42},        [CK_IN] = {FMT_KS_IN, 42},
    [CK_LABEL] = {FMT_KS_LABEL, 26}, [CK_RTYPE] = {FMT_KS_RTYPE, 34},    [CK_NPROP] = {FMT_KS_NPROP, 26},
    [CK_EPROP] = {FMT_KS_EPROP, 26}, [CK_STAT] = {FMT_KS_STATDELTA, 35},
};

/* A feed's rows expand into the keys of a set first: a node's label set (EXP_LABELS, KS_LABEL), a node's property set
 * (EXP_NPROPS, KS_NPROP) or a relationship's property set, read from its KS_OUT value (EXP_EPROPS, KS_EPROP). */
enum ck_expand : uint8_t { EXP_NONE, EXP_LABELS, EXP_NPROPS, EXP_EPROPS };

struct ck_col {
    uint8_t side;
    uint8_t n;
    uint16_t off[4];
};
struct ck_feed {
    enum ck_ks ks;
    uint8_t n;
    struct ck_col rec[2];
    uint8_t expand; /* enum ck_expand: what a row of ks feeds in place of its own key */
};

struct ck_join_spec {
    uint8_t stat;
    uint64_t bval;
    enum ck_ks gk;
    bool keep_zero;
};

/* A streaming read's place: the last key it consumed. A reopen starts at the least key after it, the key with a zero
 * byte appended, since every key of a keyspace has one length. */
struct ck_scan {
    uint8_t low[FMT_KEY_MAX];
    uint32_t low_len;
    bool started;
};

struct ck_cursor {
    struct store_iter *it;
    const struct run_ctx *ctx;
    const struct store_rows *rows;
    uint32_t pos;
    bool eof;
};

/* The statistics join's two lookahead rows: the group and the stat row read but not yet compared. */
struct ck_join {
    uint64_t gsub, gcnt, ssub;
    int64_t sval;
    uint8_t skey[FMT_KEY_MAX];
    uint32_t skey_len;
    bool started, gh, sh;
};

/* The pair of a sorted step: the feeds, then the sorter's finish and drain. carry holds the record the drain took but
 * did not finish, so a report that returns CN_PENDING resumes without taking it again. */
struct ck_sorted {
    struct ck_scan scan;
    uint8_t ckey[CK_CANON_MAX];
    uint8_t cpay[CK_SIDE_MAX];
    uint32_t ckey_len, cpay_len, feed;
    uint8_t phase;
    bool open, parked, eof, carry;
};

/* The drain's group: the key of the run of records with equal keys and the record count of each side. */
struct ck_group {
    uint8_t group[CK_CANON_MAX];
    uint8_t side[2][CK_SIDE_MAX];
    uint64_t side_n[2];
    uint32_t group_len, side_len[2];
    bool group_open;
};

/* The state of the step in progress. Zeroed when a step is done. */
struct ck_work {
    struct ck_scan scan[2];
    struct ck_join join;
    struct ck_sorted rs;
    struct ck_group grp;
    bool finished; /* the step's last action: its status is final even when a sink call returned CN_PENDING */
};

struct check {
    struct store_iter *it; /* two, the caller's: a walk holds them only inside a call */
    struct sorter sst;
    struct run_ctx run;
    const struct run_ctx *ctx;
    struct txn *txn;
    uint64_t graph;
    store_check_sink_fn *sink;
    void *sink_ctx;
    struct store_check_problem prob;
    uint64_t count[CK_COUNT];
    uint64_t arrival;
    uint32_t rows; /* records this call may still take */
    uint32_t bad, step;
    struct ck_work w;
};
static_assert(sizeof(struct check) <= STORE_CHECK_BYTES);

static const struct ck_feed twin_out_in[] = {
    {CK_OUT, 1, {{0, 4, {10, 18, 26, 34}}}, EXP_NONE},
    {CK_IN, 1, {{1, 4, {26, 18, 10, 34}}}, EXP_NONE},
};
static const struct ck_feed twin_rtype_out[] = {
    {CK_RTYPE, 1, {{0, 3, {10, 18, 26}}}, EXP_NONE},
    {CK_OUT, 1, {{1, 3, {18, 10, 34}}}, EXP_NONE},
};
static const struct ck_feed endpoints[] = {
    {CK_NODE, 1, {{0, 1, {10}}}, EXP_NONE},  {CK_OUT, 2, {{1, 1, {10}}, {1, 1, {26}}}, EXP_NONE},
    {CK_LABEL, 1, {{1, 1, {18}}}, EXP_NONE}, {CK_RTYPE, 1, {{1, 1, {18}}}, EXP_NONE},
    {CK_NPROP, 1, {{1, 1, {18}}}, EXP_NONE},
};
static const struct ck_feed rel_ids[] = {
    {CK_OUT, 1, {{0, 1, {34}}}, EXP_NONE},
    {CK_EPROP, 1, {{1, 1, {18}}}, EXP_NONE},
};
/* Invariant 8, the label half: every node's label set against KS_LABEL, both ways, each (label, node) exactly once. */
static const struct ck_feed label_sets[] = {
    {CK_NODE, 1, {{0, 2, {10, 18}}}, EXP_LABELS},
    {CK_LABEL, 1, {{1, 2, {10, 18}}}, EXP_NONE},
};
/* Invariant 2: every element's property keys against its KS_NPROP and KS_EPROP rows, both ways. */
static const struct ck_feed nprop_sets[] = {
    {CK_NODE, 1, {{0, 2, {10, 18}}}, EXP_NPROPS},
    {CK_NPROP, 1, {{1, 2, {10, 18}}}, EXP_NONE},
};
static const struct ck_feed eprop_sets[] = {
    {CK_OUT, 1, {{0, 2, {10, 18}}}, EXP_EPROPS},
    {CK_EPROP, 1, {{1, 2, {10, 18}}}, EXP_NONE},
};
static const struct ck_join_spec joins[4] = {
    {STAT_NODES, 0, CK_LABEL, false},
    {STAT_RELS, 0, CK_RTYPE, false},
    {STAT_PROP_VALUES, 1, CK_NPROP, true},
    {STAT_PROP_VALUES, 2, CK_EPROP, true},
};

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

/* One record of the call's budget. A call with none left returns CN_WAIT before it takes the next record. */
static bool take_budget(struct check *st)
{
    if (st->rows == 0) return false;
    st->rows--;
    return true;
}

static void scan_consume(struct ck_scan *scan, cn_slice key)
{
    memcpy(scan->low, key.ptr, key.len);
    scan->low[key.len] = 0;
    scan->low_len = (uint32_t)key.len + 1;
    scan->started = true;
}

static cn_status scan_open(struct check *st, const struct ck_scan *scan, struct store_iter *it, uint16_t tag)
{
    const cn_slice low = scan->started ? (cn_slice){scan->low, scan->low_len} : (cn_slice){nullptr, 0};
    return store_iter_open(it, st->txn, st->ctx, tag, st->graph, 0, low, (cn_slice){nullptr, 0}, nullptr);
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

/* A corrupt read ends its step: the step is marked finished before the report, so a CN_PENDING from the sink ends it.
 */
static cn_status fail(struct check *st, uint32_t mask, uint16_t ks, cn_status status)
{
    if (!corrupt(status)) return status;
    st->bad |= mask;
    st->w.finished = true;
    st->prob =
        (struct store_check_problem){.kind = STORE_CHECK_CORRUPT, .keyspace = ks, .status = status, .graph = st->graph};
    return st->sink(st->sink_ctx, &st->prob);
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

/* The keys (set element, subject) of a set, each fed as a row of the feed: a label, or a property of a node or of a
 * relationship. */
static cn_status feed_set(struct check *st, const struct ck_feed *feed, uint8_t kind, uint64_t set_id, uint16_t tag,
                          uint64_t subject)
{
    struct store_set set;
    CN_TRY(store_set_open(st->txn, kind, set_id, &set));
    for (uint64_t i = 0; i < set.n; i++) {
        uint64_t id = 0;
        CN_TRY(store_set_at(st->txn, &set, i, &id));
        struct store_key key;
        store_key_tag(&key, tag);
        store_key_u64(&key, st->graph);
        store_key_u64(&key, id);
        store_key_u64(&key, subject);
        CN_TRY(feed_one(st, &feed->rec[0], store_key_slice(&key)));
    }
    return CN_OK;
}

/* One row of an expanding feed: a node's label set or property set, or a relationship's property set, which is the
 * 8-byte little-endian value of its KS_OUT row. */
static cn_status expand_row(struct check *st, const struct ck_feed *feed, const struct store_row *row)
{
    if (row->value_is_lob) return CN_ERR_CORRUPT_PAGE;
    const uint64_t subject = be64(row->key.ptr + (feed->expand == EXP_EPROPS ? 34 : 10));
    if (feed->expand == EXP_EPROPS) {
        if (row->value.len != 8) return CN_ERR_CORRUPT_PAGE;
        return feed_set(st, feed, FMT_NAME_PROP_SET, (uint64_t)le64(row->value.ptr), FMT_KS_EPROP, subject);
    }
    base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
    struct fmt_node_row node;
    if (!fmt_node_row_decode(&cur, &node) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    if (feed->expand == EXP_LABELS)
        return feed_set(st, feed, FMT_NAME_LABEL_SET, node.label_set, FMT_KS_LABEL, subject);
    return feed_set(st, feed, FMT_NAME_PROP_SET, node.prop_set, FMT_KS_NPROP, subject);
}

/* One feed: every row of its keyspace into the sorter, from the scan's place. CN_WAIT when the call's budget ends. */
static cn_status feed_ks(struct check *st, const struct ck_feed *feed, struct ck_scan *scan)
{
    struct store_iter *it = &st->it[0];
    cn_status status = scan_open(st, scan, it, ck_kinfo[feed->ks].tag);
    if (status == CN_OK) {
        struct ck_cursor cur = {.it = it, .ctx = st->ctx};
        for (;;) {
            const struct store_row *row = nullptr;
            status = cur_peek(&cur, &row);
            if (status != CN_OK) break;
            if (!take_budget(st)) {
                status = CN_WAIT;
                break;
            }
            cur.pos++;
            if (row->key.len != ck_kinfo[feed->ks].len) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            if (feed->expand != EXP_NONE) {
                status = expand_row(st, feed, row);
            } else {
                for (uint32_t i = 0; i < feed->n && status == CN_OK; i++)
                    status = feed_one(st, &feed->rec[i], row->key);
            }
            if (status != CN_OK) break;
            scan_consume(scan, row->key);
        }
        if (status == CN_EOF) status = CN_OK;
    }
    store_iter_close(it);
    if (status == CN_WAIT) return status;
    return fail(st, 1u << feed->ks, ck_kinfo[feed->ks].tag, status);
}

static void group_start(struct check *st, cn_slice key)
{
    struct ck_group *g = &st->w.grp;
    memcpy(g->group, key.ptr, key.len);
    g->group_len = (uint32_t)key.len;
    g->group_open = true;
    g->side_n[0] = g->side_n[1] = 0;
    g->side_len[0] = g->side_len[1] = 0;
}

static bool group_is(const struct check *st, cn_slice key)
{
    const struct ck_group *g = &st->w.grp;
    return g->group_open && g->group_len == key.len && memcmp(g->group, key.ptr, key.len) == 0;
}

static cn_status report_side(struct check *st, uint8_t kind, uint32_t side, int64_t expected, int64_t found)
{
    const struct ck_group *g = &st->w.grp;
    const cn_slice row = {g->side[side] + 1, g->side_len[side] - 1};
    return report_row(st, kind, row, expected, found);
}

static cn_status group_exact_end(struct check *st)
{
    const struct ck_group *g = &st->w.grp;
    const uint64_t n0 = g->side_n[0], n1 = g->side_n[1];
    if (n0 == 1 && n1 == 1) return CN_OK;
    if (n0 == 0 || n1 == 0) {
        const uint32_t side = n0 == 0 ? 1u : 0u;
        return report_side(st, STORE_CHECK_TWIN, side, (int64_t)g->side_n[1 - side], (int64_t)g->side_n[side]);
    }
    const uint32_t side = n0 > 1 ? 0u : 1u;
    return report_side(st, STORE_CHECK_DUPLICATE, side, 1, (int64_t)g->side_n[side]);
}

/* Takes the next record of the sorter into the carry unless one is carried. */
static cn_status drain_take(struct check *st, struct ck_sorted *rs)
{
    if (rs->carry || rs->eof) return CN_OK;
    if (!take_budget(st)) return CN_WAIT;
    cn_slice key, payload;
    cn_status status = sort_next(&st->sst, &key, &payload);
    if (status == CN_EOF) {
        rs->eof = true;
        return CN_OK;
    }
    CN_TRY(status);
    memcpy(rs->ckey, key.ptr, key.len);
    rs->ckey_len = (uint32_t)key.len;
    memcpy(rs->cpay, payload.ptr, payload.len);
    rs->cpay_len = (uint32_t)payload.len;
    rs->carry = true;
    return CN_OK;
}

/* The group closes before its report, so a CN_PENDING from the report leaves nothing to report again. */
static cn_status drain_exact(struct check *st, struct ck_sorted *rs)
{
    struct ck_group *g = &st->w.grp;
    for (;;) {
        CN_TRY(drain_take(st, rs));
        if (!rs->carry) break;
        const cn_slice key = {rs->ckey, rs->ckey_len};
        if (g->group_open && !group_is(st, key)) {
            g->group_open = false;
            CN_TRY(group_exact_end(st));
        }
        if (!g->group_open) group_start(st, key);
        const uint32_t side = rs->cpay[0];
        g->side_n[side]++;
        if (g->side_len[side] == 0) {
            memcpy(g->side[side], rs->cpay, rs->cpay_len);
            g->side_len[side] = rs->cpay_len;
        }
        rs->carry = false;
    }
    if (g->group_open) {
        g->group_open = false;
        CN_TRY(group_exact_end(st));
    }
    return CN_OK;
}

static cn_status drain_exists(struct check *st, struct ck_sorted *rs)
{
    struct ck_group *g = &st->w.grp;
    for (;;) {
        CN_TRY(drain_take(st, rs));
        if (!rs->carry) break;
        const cn_slice key = {rs->ckey, rs->ckey_len};
        if (!group_is(st, key)) group_start(st, key);
        const cn_slice row = {rs->cpay + 1, rs->cpay_len - 1};
        const uint32_t side = rs->cpay[0];
        rs->carry = false;
        if (side == 0) {
            g->side_n[0]++;
            if (g->side_n[0] == 2) CN_TRY(report_row(st, STORE_CHECK_DUPLICATE, row, 1, 2));
        } else if (g->side_n[0] == 0) {
            CN_TRY(report_row(st, STORE_CHECK_MISSING, row, 1, 0));
        }
    }
    return CN_OK;
}

static cn_status run_sorted(struct check *st, const struct ck_feed *feeds, uint32_t n, bool exact)
{
    struct ck_sorted *rs = &st->w.rs;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < n; i++) mask |= 1u << feeds[i].ks;
    if (gated(st, mask)) return CN_OK;
    if (rs->phase == CK_RS_NEW) {
        const struct sort_spec spec = {
            .slabs = CK_SORT_SLABS, .prefix_len = 8u * feeds[0].rec[0].n, .limit = UINT64_MAX};
        CN_TRY(sort_open(&st->sst, &st->run, &spec));
        rs->open = true;
        rs->phase = CK_RS_FEED;
    }
    if (rs->parked) {
        CN_TRY(sort_unpark(&st->sst, CK_SORT_SLABS));
        rs->parked = false;
    }
    if (rs->phase == CK_RS_FEED) {
        while (rs->feed < n) {
            cn_status status = feed_ks(st, &feeds[rs->feed], &rs->scan);
            if (status == CN_WAIT) return status;
            CN_TRY(status);
            if (gated(st, mask)) return CN_OK;
            rs->feed++;
            memset(&rs->scan, 0, sizeof rs->scan);
        }
        rs->phase = CK_RS_READY;
    }
    if (rs->phase == CK_RS_READY) {
        for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&st->sst, &ready));
        rs->phase = CK_RS_DRAIN;
    }
    cn_status status = exact ? drain_exact(st, rs) : drain_exists(st, rs);
    CN_TRY(status);
    return CN_OK;
}

static cn_status pass_order(struct check *st, enum ck_ks ks)
{
    struct store_iter *it = &st->it[0];
    struct ck_scan *scan = &st->w.scan[0];
    cn_status status = scan_open(st, scan, it, ck_kinfo[ks].tag);
    if (status == CN_OK) {
        struct ck_cursor cur = {.it = it, .ctx = st->ctx};
        for (;;) {
            const struct store_row *row = nullptr;
            status = cur_peek(&cur, &row);
            if (status != CN_OK) break;
            if (!take_budget(st)) {
                status = CN_WAIT;
                break;
            }
            cur.pos++;
            st->count[ks]++;
            if (row->key.len != ck_kinfo[ks].len) {
                st->bad |= 1u << ks;
                st->w.finished = true;
                status = report(st, STORE_CHECK_CORRUPT, ck_kinfo[ks].tag, 0, 0, row->key, ck_kinfo[ks].len, 0);
                break;
            }
            const bool disordered =
                scan->started && store_key_cmp((cn_slice){scan->low, scan->low_len - 1}, row->key) >= 0;
            scan_consume(scan, row->key);
            if (disordered) status = report(st, STORE_CHECK_ORDER, ck_kinfo[ks].tag, 0, 0, row->key, 0, 0);
            if (status != CN_OK) break;
        }
        if (status == CN_EOF) status = CN_OK;
    }
    store_iter_close(it);
    if (status == CN_WAIT) return status;
    return fail(st, 1u << ks, ck_kinfo[ks].tag, status);
}

/* The next group of one subject: the rows of g with the same subject, consumed. CN_EOF after the last. */
static cn_status step_group(struct ck_cursor *cur, struct ck_scan *scan, uint64_t *subject, uint64_t *count)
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
        scan_consume(scan, row->key);
        (*count)++;
    }
}

/* The next stat row of the join's statistic and value; key takes its key. */
static cn_status step_stat(struct ck_cursor *cur, struct ck_scan *scan, const struct ck_join_spec *want,
                           uint64_t *subject, int64_t *value, uint8_t *key, uint32_t *key_len)
{
    for (;;) {
        const struct store_row *row = nullptr;
        cn_status status = cur_peek(cur, &row);
        if (status != CN_OK) return status;
        cur->pos++;
        scan_consume(scan, row->key);
        if (row->key.ptr[10] != want->stat || be64(row->key.ptr + 19) != want->bval || be64(row->key.ptr + 27) != 0)
            continue;
        if (row->value_is_lob || row->value.len != 9 || row->value.ptr[0] != FMT_TAG_INTEGER)
            return CN_ERR_CORRUPT_PAGE;
        if (!want->keep_zero && be64(row->key.ptr + 11) == 0) continue;
        *subject = be64(row->key.ptr + 11);
        *value = le64(row->value.ptr + 1);
        memcpy(key, row->key.ptr, row->key.len);
        *key_len = (uint32_t)row->key.len;
        return CN_OK;
    }
}

/* The join's lookahead rows (the group and the stat row) are kept in the state; each side reopens after its last
 * consumed row, so a call that ends in CN_WAIT or CN_PENDING loses neither a row nor a report. */
static cn_status join_run(struct check *st, const struct ck_join_spec *spec, struct ck_scan *gscan,
                          struct ck_scan *sscan)
{
    struct ck_cursor g = {.it = &st->it[0], .ctx = st->ctx}, s = {.it = &st->it[1], .ctx = st->ctx};
    struct ck_join *jn = &st->w.join;
    cn_status status = CN_OK;
    if (!jn->started) {
        jn->started = true;
        status = step_group(&g, gscan, &jn->gsub, &jn->gcnt);
        if (status != CN_OK && status != CN_EOF) return status;
        jn->gh = status == CN_OK;
        status = step_stat(&s, sscan, spec, &jn->ssub, &jn->sval, jn->skey, &jn->skey_len);
        if (status != CN_OK && status != CN_EOF) return status;
        jn->sh = status == CN_OK;
    }
    while (jn->gh || jn->sh) {
        if (!take_budget(st)) return CN_WAIT;
        if (jn->gh && (!jn->sh || jn->gsub < jn->ssub)) {
            const uint64_t sub = jn->gsub, cnt = jn->gcnt;
            status = step_group(&g, gscan, &jn->gsub, &jn->gcnt);
            if (status != CN_OK && status != CN_EOF) return status;
            jn->gh = status == CN_OK;
            CN_TRY(report(st, STORE_CHECK_STAT, ck_kinfo[CK_STAT].tag, spec->stat, sub, (cn_slice){nullptr, 0},
                          (int64_t)cnt, 0));
        } else if (jn->sh && (!jn->gh || jn->ssub < jn->gsub)) {
            uint8_t key[FMT_KEY_MAX];
            const uint32_t key_len = jn->skey_len;
            memcpy(key, jn->skey, key_len);
            const uint64_t sub = jn->ssub;
            const int64_t val = jn->sval;
            status = step_stat(&s, sscan, spec, &jn->ssub, &jn->sval, jn->skey, &jn->skey_len);
            if (status != CN_OK && status != CN_EOF) return status;
            jn->sh = status == CN_OK;
            CN_TRY(
                report(st, STORE_CHECK_STAT, ck_kinfo[CK_STAT].tag, spec->stat, sub, (cn_slice){key, key_len}, 0, val));
        } else {
            uint8_t key[FMT_KEY_MAX];
            const uint32_t key_len = jn->skey_len;
            memcpy(key, jn->skey, key_len);
            const uint64_t sub = jn->gsub, cnt = jn->gcnt;
            const int64_t val = jn->sval;
            status = step_group(&g, gscan, &jn->gsub, &jn->gcnt);
            if (status != CN_OK && status != CN_EOF) return status;
            jn->gh = status == CN_OK;
            status = step_stat(&s, sscan, spec, &jn->ssub, &jn->sval, jn->skey, &jn->skey_len);
            if (status != CN_OK && status != CN_EOF) return status;
            jn->sh = status == CN_OK;
            if (cnt != (uint64_t)val)
                CN_TRY(report(st, STORE_CHECK_STAT, ck_kinfo[CK_STAT].tag, spec->stat, sub, (cn_slice){key, key_len},
                              (int64_t)cnt, val));
        }
    }
    return CN_OK;
}

/* keep_zero: subject 0 is a property; for counts it is the total, which totals checks. */
static cn_status join_step(struct check *st, const struct ck_join_spec *spec)
{
    const uint32_t mask = (1u << spec->gk) | (1u << CK_STAT);
    if (gated(st, mask)) return CN_OK;
    struct ck_scan *gscan = &st->w.scan[0], *sscan = &st->w.scan[1];
    cn_status status = scan_open(st, gscan, &st->it[0], ck_kinfo[spec->gk].tag);
    if (status == CN_OK) {
        status = scan_open(st, sscan, &st->it[1], ck_kinfo[CK_STAT].tag);
        if (status == CN_OK) status = join_run(st, spec, gscan, sscan);
        store_iter_close(&st->it[1]);
    }
    store_iter_close(&st->it[0]);
    if (status == CN_WAIT) return status;
    return fail(st, mask, ck_kinfo[spec->gk].tag, status);
}

static cn_status totals_step(struct check *st, uint32_t which)
{
    static const uint8_t stat_of[2] = {STAT_NODES, STAT_RELS};
    static const enum ck_ks ks_of[2] = {CK_NODE, CK_OUT};
    const uint32_t mask = (1u << ks_of[which]) | (1u << CK_STAT);
    if (gated(st, mask)) return CN_OK;
    int64_t value = 0;
    cn_status status = store_stat_read(st->txn, st->graph, stat_of[which], (const uint64_t[]){0, 0, 0}, &value);
    if (status == CN_OK && value != (int64_t)st->count[ks_of[which]]) {
        st->w.finished = true;
        return report(st, STORE_CHECK_STAT, ck_kinfo[CK_STAT].tag, stat_of[which], 0, (cn_slice){nullptr, 0},
                      (int64_t)st->count[ks_of[which]], value);
    }
    return fail(st, mask, ck_kinfo[CK_STAT].tag, status);
}

static cn_status run_step(struct check *st, uint32_t step)
{
    if (step < CK_COUNT) return pass_order(st, (enum ck_ks)step);
    if (step < STEP_JOIN) return totals_step(st, step - STEP_TOTALS);
    if (step < STEP_TWIN) return join_step(st, &joins[step - STEP_JOIN]);
    switch (step) {
    case STEP_TWIN: return run_sorted(st, twin_out_in, 2, true);
    case STEP_TWIN + 1: return run_sorted(st, twin_rtype_out, 2, true);
    case STEP_ENDPOINTS: return run_sorted(st, endpoints, 5, false);
    case STEP_RELIDS: return run_sorted(st, rel_ids, 2, false);
    case STEP_LABELS: return run_sorted(st, label_sets, 2, true);
    case STEP_NPROPS: return run_sorted(st, nprop_sets, 2, true);
    default: return run_sorted(st, eprop_sets, 2, true);
    }
}

/* A sorter that is open holds slabs; before a call returns it parks, and the next call unparks it. */
static cn_status park(struct check *st)
{
    struct ck_sorted *rs = &st->w.rs;
    if (rs->open && !rs->parked) {
        CN_TRY(sort_park(&st->sst));
        rs->parked = true;
    }
    return CN_OK;
}

static void step_done(struct check *st)
{
    if (st->w.rs.open) sort_close(&st->sst);
    memset(&st->w, 0, sizeof st->w);
    st->step++;
}

cn_status store_check_graph(struct txn *txn, const struct run_ctx *ctx, uint64_t graph, uint32_t rows,
                            struct store_check *check, struct store_iter *iters, store_check_sink_fn *sink,
                            void *sink_ctx, bool *done)
{
    struct check *st = (struct check *)(void *)check->opaque;
    *done = false;
    if (rows == 0) return CN_ERR_ARGUMENT;
    st->it = iters;
    st->txn = txn;
    st->ctx = ctx;
    st->run = *ctx;
    st->graph = graph;
    st->sink = sink;
    st->sink_ctx = sink_ctx;
    st->rows = rows;
    while (st->step < STEP_COUNT) {
        cn_status status = run_step(st, st->step);
        if (status == CN_OK || (status == CN_PENDING && st->w.finished)) {
            step_done(st);
            if (status == CN_PENDING) return CN_PENDING;
            continue;
        }
        if (status == CN_WAIT || status == CN_PENDING) {
            CN_TRY(park(st));
            return status == CN_WAIT ? CN_OK : CN_PENDING;
        }
        if (st->w.rs.open) sort_close(&st->sst);
        return status;
    }
    *done = true;
    return CN_OK;
}
