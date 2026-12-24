#include <stdatomic.h>
#include <string.h>

#include "sort.h"
#include "store_internal.h"

enum : uint32_t {
    CK_SIDE_MAX = 4 + STORE_DVAL_MAX,
    CK_OWNER_HEAD = 4,
    CK_CANON_MAX = FMT_KEY_MAX,
    CK_LABEL_CACHE = 64,
    CK_ENTRY_HEAD = 18,
    CK_CUT_AT = 400,
    CK_CUT_LEN = 418,
    CK_QUAD_KEY = 17,
    CK_FT_HEAD = 18, /* a record of a document: its side, a problem's kind, its tokens and a posting's copy of them */
    CK_FT_KEY = 34,
};

enum ck_ks {
    CK_NODE,
    CK_OUT,
    CK_IN,
    CK_LABEL,
    CK_RTYPE,
    CK_NPROP,
    CK_EPROP,
    CK_STAT,
    CK_SPOG,
    CK_POSG,
    CK_OSPG,
    CK_KEY,
    CK_ID2TERM,
    CK_TERM2ID,
    CK_CATALOG,
    CK_FT_DOC,
    CK_FT_POST,
    CK_FT_STAT,
    CK_KS_COUNT,
};
enum : uint32_t { CK_PASS_COUNT = CK_STAT + 1 };

enum ck_step {
    STEP_TOTALS = CK_PASS_COUNT,
    STEP_JOIN = STEP_TOTALS + 2,
    STEP_TWIN = STEP_JOIN + 4,
    STEP_ENDPOINTS = STEP_TWIN + 2,
    STEP_RELIDS,
    STEP_LABELS,
    STEP_NPROPS,
    STEP_EPROPS,
    STEP_QUAD_COUNT,
    STEP_QUAD_POSG,
    STEP_QUAD_OSPG,
    STEP_QUAD_TERMS,
    STEP_DICT,
    STEP_NAMES,
    STEP_IX_FETCH,
    STEP_IX_EXPECT,
    STEP_IX_UNIQUE,
    STEP_IX_STAT,
    STEP_FT_POSTINGS,
    STEP_FT_TOTALS,
    STEP_FT_DF = STEP_FT_TOTALS + 2,
    STEP_COUNT,
};

enum ck_rs_phase : uint8_t { CK_RS_NEW, CK_RS_FEED, CK_RS_READY, CK_RS_DRAIN };

/* How a sorted stream is drained: exact vs side (compare two sides of one key); count vs value (compare a count of
 * records in side 0 with the value in side 1); dup vs value (compare equal values of a unique index); names vs id (look
 * each distinct id up); terms vs id (same); postings (a document in side 0 with the postings it has in side 1). */
enum ck_mode : uint8_t { MODE_EXACT, MODE_EXISTS, MODE_COUNT, MODE_OWNER, MODE_NAMES, MODE_TERMS, MODE_POSTINGS };

/* The records of an owner-keyed sort. Side 0 is what is expected (the membership of the element, its owner, and one
 * value per property), and side 1 is the stored entries. The head of each record is its side, its role, an aux byte and
 * a lob flag. */
enum ck_role : uint8_t { ROLE_MEMBER, ROLE_OWNER, ROLE_VALUE, ROLE_ENTRY };

struct ck_kinfo {
    uint16_t tag;
    uint16_t len; /* 0: the keys of this keyspace vary in length */
};
static const struct ck_kinfo ck_kinfo[CK_KS_COUNT] = {
    [CK_NODE] = {FMT_KS_NODE, 18},
    [CK_OUT] = {FMT_KS_OUT, 42},
    [CK_IN] = {FMT_KS_IN, 42},
    [CK_LABEL] = {FMT_KS_LABEL, 26},
    [CK_RTYPE] = {FMT_KS_RTYPE, 34},
    [CK_NPROP] = {FMT_KS_NPROP, 26},
    [CK_EPROP] = {FMT_KS_EPROP, 26},
    [CK_STAT] = {FMT_KS_STATDELTA, 35},
    [CK_SPOG] = {FMT_KS_SPOG, 42},
    [CK_POSG] = {FMT_KS_POSG, 42},
    [CK_OSPG] = {FMT_KS_OSPG, 42},
    [CK_KEY] = {FMT_KS_KEY, 0},
    [CK_ID2TERM] = {FMT_KS_ID2TERM, 0},
    [CK_TERM2ID] = {FMT_KS_TERM2ID, 0},
    [CK_CATALOG] = {FMT_KS_CATALOG, 0},
    [CK_FT_DOC] = {FMT_KS_FT_DOC, 26},
    [CK_FT_POST] = {FMT_KS_FT_POST, CK_FT_KEY},
    [CK_FT_STAT] = {FMT_KS_FT_STAT, 27},
};

/* Expanding feeds: a row stands for the keys of its set, or for a record computed from its values. */
enum ck_expand : uint8_t {
    EXP_NONE,
    EXP_LABELS,
    EXP_NPROPS,
    EXP_EPROPS,
    EXP_OWNER_MEMBER,
    EXP_OWNER_REL,
    EXP_OWNER_VALUE,
    EXP_OWNER_RAW,
    EXP_NAME,
    EXP_TERMIDS,
    EXP_QCOUNT,
    EXP_QSTAT,
    EXP_FT,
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
    uint8_t expand;
    uint8_t kind; /* EXP_NAME: the name kind; EXP_OWNER_VALUE: the property's position in the index */
    bool bounded; /* KS_LABEL rows of the index's label only */
    bool by_prop; /* KS_NPROP or KS_EPROP rows of prop only */
    uint64_t prop;
};

struct ck_cfg {
    uint8_t mode;
    uint8_t prefix; /* 0: 8 bytes per column of feeds[0] */
    uint8_t kind;   /* 0: the legacy kinds of the exact and exists steps */
    uint64_t subject;
};

struct ck_join_spec {
    uint8_t stat;
    uint64_t bval;
    enum ck_ks gk;
    bool keep_zero;
    enum ck_ks sk;
    uint8_t at; /* where the columns after the graph, and the index, begin in both keyspaces */
};

/* A reopen starts at the key after the last one read, which is that key with a zero byte appended. */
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

struct ck_join {
    uint64_t gsub, gcnt, ssub;
    int64_t sval;
    uint8_t skey[FMT_KEY_MAX];
    uint32_t skey_len;
    bool started, gh, sh;
};

/* carry: a record that was taken from the sorter but is not finished, so that a paused report does not take it
 * again. */
struct ck_sorted {
    struct ck_scan scan;
    uint8_t ckey[CK_CANON_MAX];
    uint8_t cpay[CK_SIDE_MAX];
    uint32_t ckey_len, cpay_len, feed;
    uint8_t phase;
    bool open, parked, eof, carry;
};

struct ck_group {
    uint8_t group[CK_CANON_MAX];
    uint8_t side[2][CK_SIDE_MAX];
    uint64_t side_n[2];
    int64_t val1; /* the value side 1 carries in count mode */
    uint32_t group_len, side_len[2];
    bool group_open;
};

struct ck_dict {
    uint64_t n[2];
    uint8_t phase;
};

/* One element of an owner-keyed sort: its expected entry, built from its values once all its records are read. */
struct ck_owner {
    uint8_t key[8];
    uint8_t owner[32];
    uint8_t val[CAT_PROPS_MAX][STORE_DVAL_MAX];
    uint32_t val_len[CAT_PROPS_MAX], have;
    bool val_lob[CAT_PROPS_MAX];
    bool open, member, built, ok, matched;
    struct store_key expect;
};

/* The first stored entry of a value in a unique index, with which later equal values are compared. */
struct ck_uniq {
    uint8_t first[FMT_KEY_MAX];
    uint32_t first_len;
    bool have;
};

/* The index being checked: its catalog fields, its cut entries counted by the actual side, and the catalog cursor that
 * persists across index steps. */
struct ck_ix {
    struct store_cat_cursor cur;
    uint64_t id, label, key_index, props[CAT_PROPS_MAX], cut;
    uint64_t docs, tokens; /* of a full-text index, from its documents */
    uint8_t n_props, element;
    bool open, unique, text, exhausted;
};

struct ck_work {
    struct ck_scan scan[2];
    struct ck_join join;
    struct ck_sorted rs;
    struct ck_group grp;
    struct ck_dict dict;
    struct ck_owner own;
    struct ck_uniq uq;
    bool finished; /* the step's status stands even when a sink returned CN_PENDING */
};

struct check {
    struct store_iter *it; /* borrowed for one call */
    struct sorter sst;
    struct sorter vst; /* the expected entries of a unique index, in value order */
    struct run_ctx run;
    const struct run_ctx *ctx;
    struct txn *txn;
    uint64_t graph;
    store_check_sink_fn *sink;
    void *sink_ctx;
    struct store_check_problem prob;
    uint64_t count[CK_PASS_COUNT];
    uint64_t arrival;
    uint32_t rows; /* records this call may still take */
    uint32_t bad, step;
    uint64_t label_set, label_ids[CK_LABEL_CACHE];
    uint32_t label_n;
    bool label_cached, dead_known, dead;
    struct ck_ix ix;
    struct ck_work w;
    struct ck_sorted vs;
};
static_assert(sizeof(struct check) <= MEM_SLAB_BYTES);
static_assert(sizeof(mem_slab) <= STORE_CHECK_BYTES);

static const struct ck_feed twin_out_in[] = {
    {CK_OUT, 1, {{0, 4, {10, 18, 26, 34}}}, EXP_NONE, 0, false, false, 0},
    {CK_IN, 1, {{1, 4, {26, 18, 10, 34}}}, EXP_NONE, 0, false, false, 0},
};
static const struct ck_feed twin_rtype_out[] = {
    {CK_RTYPE, 1, {{0, 3, {10, 18, 26}}}, EXP_NONE, 0, false, false, 0},
    {CK_OUT, 1, {{1, 3, {18, 10, 34}}}, EXP_NONE, 0, false, false, 0},
};
static const struct ck_feed endpoints[] = {
    {CK_NODE, 1, {{0, 1, {10}}}, EXP_NONE, 0, false, false, 0},
    {CK_OUT, 2, {{1, 1, {10}}, {1, 1, {26}}}, EXP_NONE, 0, false, false, 0},
    {CK_LABEL, 1, {{1, 1, {18}}}, EXP_NONE, 0, false, false, 0},
    {CK_RTYPE, 1, {{1, 1, {18}}}, EXP_NONE, 0, false, false, 0},
    {CK_NPROP, 1, {{1, 1, {18}}}, EXP_NONE, 0, false, false, 0},
};
static const struct ck_feed rel_ids[] = {
    {CK_OUT, 1, {{0, 1, {34}}}, EXP_NONE, 0, false, false, 0},
    {CK_EPROP, 1, {{1, 1, {18}}}, EXP_NONE, 0, false, false, 0},
};
/* Invariant 8, labels: the label set of each node against KS_LABEL, both ways. */
static const struct ck_feed label_sets[] = {
    {CK_NODE, 1, {{0, 2, {10, 18}}}, EXP_LABELS, 0, false, false, 0},
    {CK_LABEL, 1, {{1, 2, {10, 18}}}, EXP_NONE, 0, false, false, 0},
};
/* Invariant 2: the property keys of each element against KS_NPROP and KS_EPROP, both ways. */
static const struct ck_feed nprop_sets[] = {
    {CK_NODE, 1, {{0, 2, {10, 18}}}, EXP_NPROPS, 0, false, false, 0},
    {CK_NPROP, 1, {{1, 2, {10, 18}}}, EXP_NONE, 0, false, false, 0},
};
static const struct ck_feed eprop_sets[] = {
    {CK_OUT, 1, {{0, 2, {10, 18}}}, EXP_EPROPS, 0, false, false, 0},
    {CK_EPROP, 1, {{1, 2, {10, 18}}}, EXP_NONE, 0, false, false, 0},
};
/* Invariant 3: the three orders hold the same quads, each re-keyed to (s, p, o, g). */
static const struct ck_feed quads_spog_posg[] = {
    {CK_SPOG, 1, {{0, 4, {10, 18, 26, 34}}}, EXP_NONE, 0, false, false, 0},
    {CK_POSG, 1, {{1, 4, {26, 10, 18, 34}}}, EXP_NONE, 0, false, false, 0},
};
static const struct ck_feed quads_spog_ospg[] = {
    {CK_SPOG, 1, {{0, 4, {10, 18, 26, 34}}}, EXP_NONE, 0, false, false, 0},
    {CK_OSPG, 1, {{1, 4, {18, 26, 10, 34}}}, EXP_NONE, 0, false, false, 0},
};
static const struct ck_feed quad_terms[] = {
    {CK_SPOG, 1, {{0, 3, {10, 18, 26}}, {0, 0, {0}}}, EXP_TERMIDS, 0, false, false, 0},
};
/* Invariant 7 of names: every label, type and property key id that a row holds resolves to a name. */
static const struct ck_feed name_refs[] = {
    {CK_LABEL, 1, {{0, 1, {10}}}, EXP_NAME, FMT_NAME_LABEL, false, false, 0},
    {CK_RTYPE, 1, {{0, 1, {10}}}, EXP_NAME, FMT_NAME_RTYPE, false, false, 0},
    {CK_OUT, 1, {{0, 1, {18}}}, EXP_NAME, FMT_NAME_RTYPE, false, false, 0},
    {CK_NPROP, 1, {{0, 1, {10}}}, EXP_NAME, FMT_NAME_PROPERTY, false, false, 0},
    {CK_EPROP, 1, {{0, 1, {10}}}, EXP_NAME, FMT_NAME_PROPERTY, false, false, 0},
};
static const struct ck_join_spec joins[4] = {
    {STAT_NODES, 0, CK_LABEL, false, CK_STAT, 10},
    {STAT_RELS, 0, CK_RTYPE, false, CK_STAT, 10},
    {STAT_PROP_VALUES, 1, CK_NPROP, true, CK_STAT, 10},
    {STAT_PROP_VALUES, 2, CK_EPROP, true, CK_STAT, 10},
};
static const struct ck_join_spec term_docs = {FMT_FT_STAT_DF, 0, CK_FT_POST, true, CK_FT_STAT, 18};
static const struct ck_feed postings[] = {
    {.ks = CK_FT_DOC, .expand = EXP_FT},
    {.ks = CK_FT_POST, .expand = EXP_FT},
};

static int64_t le64(const uint8_t *p)
{
    return (int64_t)base_le64(p);
}

static bool corrupt(cn_status status)
{
    return status == CN_ERR_CORRUPT_PAGE || status == CN_ERR_CORRUPT_TRUNCATED;
}

static bool gated(const struct check *st, uint32_t mask)
{
    return (st->bad & mask) != 0;
}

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

/* The rows of tag in the graph, from the reopen point. A bounded feed reads the rows whose second id is within. */
static cn_status scan_open(struct check *st, const struct ck_scan *scan, struct store_iter *it, uint16_t tag,
                           bool bounded, uint64_t within)
{
    const uint64_t index = fmt_keyspace(tag)->per_index ? st->ix.key_index : 0;
    struct store_key lo, hi;
    cn_slice low = {nullptr, 0}, high = {nullptr, 0};
    if (bounded) {
        store_key_ids(&hi, tag, (const uint64_t[]){st->graph, within + 1}, 2);
        high = store_key_slice(&hi);
    }
    if (scan->started) {
        low = (cn_slice){scan->low, scan->low_len};
    } else if (bounded) {
        store_key_ids(&lo, tag, (const uint64_t[]){st->graph, within}, 2);
        low = store_key_slice(&lo);
    }
    return store_iter_open(it, st->txn, st->ctx, tag, st->graph, index, low, high, nullptr);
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

static cn_status report_row(struct check *st, uint8_t kind, uint64_t subject, cn_slice key, int64_t expected,
                            int64_t found)
{
    const uint16_t ks = (uint16_t)(((uint32_t)key.ptr[0] << 8) | key.ptr[1]);
    return report(st, kind, ks, 0, subject, key, expected, found);
}

/* CN_PENDING from sink ends step (already finished). */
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

static cn_status sort_put_to(struct check *st, struct sorter *sorter, const uint8_t *key, uint32_t key_len,
                             uint64_t side, const uint8_t *payload, uint32_t payload_len)
{
    const uint64_t seq = (side << 48) | st->arrival++;
    bool stored = false;
    CN_TRY(sort_add(sorter, key, key_len, seq, payload, payload_len, &stored));
    while (!stored) {
        for (bool done = false; !done;) CN_TRY(sort_spill_step(sorter, &done));
        CN_TRY(sort_add(sorter, key, key_len, seq, payload, payload_len, &stored));
    }
    return CN_OK;
}

static cn_status sort_put(struct check *st, const uint8_t *key, uint32_t key_len, uint64_t side, const uint8_t *payload,
                          uint32_t payload_len)
{
    return sort_put_to(st, &st->sst, key, key_len, side, payload, payload_len);
}

static cn_status feed_one(struct check *st, const struct ck_col *col, cn_slice row)
{
    uint8_t canon[CK_CANON_MAX];
    for (uint32_t i = 0; i < col->n; i++) memcpy(canon + 8 * i, row.ptr + col->off[i], 8);
    uint8_t payload[CK_SIDE_MAX];
    payload[0] = col->side;
    memcpy(payload + 1, row.ptr, row.len);
    return sort_put(st, canon, 8u * col->n, col->side, payload, (uint32_t)(row.len + 1));
}

static cn_status feed_member(struct check *st, const struct ck_feed *feed, uint16_t tag, uint64_t id, uint64_t subject)
{
    struct store_key key;
    store_key_tag(&key, tag);
    store_key_u64(&key, st->graph);
    store_key_u64(&key, id);
    store_key_u64(&key, subject);
    return feed_one(st, &feed->rec[0], store_key_slice(&key));
}

static cn_status feed_set(struct check *st, const struct ck_feed *feed, uint8_t kind, uint64_t set_id, uint16_t tag,
                          uint64_t subject)
{
    struct store_set set;
    CN_TRY(store_set_open(st->txn, kind, set_id, &set));
    for (uint64_t i = 0; i < set.n; i++) {
        uint64_t id = 0;
        CN_TRY(store_set_at(st->txn, &set, i, &id));
        CN_TRY(feed_member(st, feed, tag, id, subject));
    }
    return CN_OK;
}

/* The label set of a node. The last set read stays cached while the next nodes share its id. A set too large for the
 * cache is read each time. */
static cn_status feed_labels(struct check *st, const struct ck_feed *feed, uint64_t set_id, uint64_t subject)
{
    if (!st->label_cached || st->label_set != set_id) {
        struct store_set set;
        CN_TRY(store_set_open(st->txn, FMT_NAME_LABEL_SET, set_id, &set));
        if (set.n > CK_LABEL_CACHE) {
            st->label_cached = false;
            return feed_set(st, feed, FMT_NAME_LABEL_SET, set_id, FMT_KS_LABEL, subject);
        }
        for (uint64_t i = 0; i < set.n; i++) CN_TRY(store_set_at(st->txn, &set, i, &st->label_ids[i]));
        st->label_n = (uint32_t)set.n;
        st->label_set = set_id;
        st->label_cached = true;
    }
    for (uint32_t i = 0; i < st->label_n; i++) CN_TRY(feed_member(st, feed, FMT_KS_LABEL, st->label_ids[i], subject));
    return CN_OK;
}

/* The owner of an entry in graph, for an index of element (1 node, 2 relationship): the last bytes of its key. */
static void owner_of(const uint8_t *entry, uint32_t len, uint8_t element, uint64_t graph, struct store_owner *owner)
{
    if (element != 2) {
        *owner = (struct store_owner){.kind = FMT_TAG_NODE, .graph = graph, .node = base_be64(entry + len - 8)};
        return;
    }
    *owner = (struct store_owner){.kind = FMT_TAG_RELATIONSHIP,
                                  .graph = graph,
                                  .node = base_be64(entry + len - 32),
                                  .type = base_be64(entry + len - 24),
                                  .dst = base_be64(entry + len - 16),
                                  .rel_id = base_be64(entry + len - 8)};
}

static uint32_t owner_len(uint8_t element)
{
    return element == 2 ? 32u : 8u;
}

/* Whether the value component of a KS_KEY entry is cut: exactly CK_CUT_LEN bytes, with 0xFF 0xFF at CK_CUT_AT. */
static bool entry_cut(const uint8_t *entry, uint32_t len, uint8_t element)
{
    if (len < CK_ENTRY_HEAD + owner_len(element) || len - CK_ENTRY_HEAD - owner_len(element) != CK_CUT_LEN)
        return false;
    return entry[CK_ENTRY_HEAD + CK_CUT_AT] == 0xFF && entry[CK_ENTRY_HEAD + CK_CUT_AT + 1] == 0xFF;
}

/* The owner-keyed records of an index check, keyed by the id of the element (8 bytes): the membership of the element or
 * the owner of its relationship, one value per indexed property, and the stored entries (which count the cut ones). */
static cn_status expand_owner(struct check *st, const struct ck_feed *feed, const struct store_row *row)
{
    uint8_t payload[CK_SIDE_MAX] = {feed->expand == EXP_OWNER_RAW ? 1u : 0u};
    switch (feed->expand) {
    case EXP_OWNER_MEMBER:
        payload[1] = ROLE_MEMBER;
        return sort_put(st, row->key.ptr + 18, 8, 0, payload, CK_OWNER_HEAD);
    case EXP_OWNER_REL:
        if (base_be64(row->key.ptr + 18) != st->ix.label) return CN_OK;
        payload[1] = ROLE_OWNER;
        memcpy(payload + CK_OWNER_HEAD, row->key.ptr + 10, 32);
        return sort_put(st, row->key.ptr + 34, 8, 0, payload, CK_OWNER_HEAD + 32);
    case EXP_OWNER_VALUE:
        if (row->value.len > STORE_DVAL_MAX) return CN_ERR_CORRUPT_PAGE;
        payload[1] = ROLE_VALUE;
        payload[2] = feed->kind;
        payload[3] = row->value_is_lob;
        memcpy(payload + CK_OWNER_HEAD, row->value.ptr, row->value.len);
        return sort_put(st, row->key.ptr + 18, 8, 0, payload, CK_OWNER_HEAD + (uint32_t)row->value.len);
    default: {
        const uint32_t len = (uint32_t)row->key.len;
        if (entry_cut(row->key.ptr, len, st->ix.element)) st->ix.cut++;
        payload[1] = ROLE_ENTRY;
        memcpy(payload + CK_OWNER_HEAD, row->key.ptr, len);
        return sort_put(st, row->key.ptr + len - 8, 8, 1, payload, CK_OWNER_HEAD + len);
    }
    }
}

/* The token count of a KS_FT_DOC row, or what is wrong with the row. */
static cn_status document_read(struct check *st, const struct store_row *row, uint64_t *tokens, uint8_t *problem)
{
    val_ref body;
    CN_TRY(store_row_value(st->txn, row->value, row->value_is_lob, &body));
    struct fmt_ft_doc_tail tail = {0};
    uint8_t kind = 0;
    const uint8_t *owner = nullptr;
    base_cursor cur = {nullptr, nullptr};
    if (body.tag == FMT_TAG_BYTES) cur = (base_cursor){body.u.s.ptr, body.u.s.ptr + body.u.s.len};
    const bool ok = base_rd_u8(&cur, &kind) && (kind == FMT_TAG_NODE || kind == FMT_TAG_RELATIONSHIP) &&
                    base_rd_bytes(&cur, kind == FMT_TAG_NODE ? 16 : 40, &owner) &&
                    fmt_ft_doc_tail_decode(&cur, &tail) && cur.p == cur.end;
    if (!ok) *problem = STORE_CHECK_CORRUPT;
    *tokens = tail.token_count;
    return CN_OK;
}

/* The tf and the document's token count of a KS_FT_POST row, or what is wrong with the row: it holds tf positions, one
 * at least, ascending and below the token count. */
static cn_status posting_read(struct check *st, const struct store_row *row, uint64_t counts[2], uint8_t *problem)
{
    val_ref body;
    CN_TRY(store_row_value(st->txn, row->value, row->value_is_lob, &body));
    lob_loc loc = {0};
    if (body.tag == FMT_TAG_LOB_REF) memcpy(&loc, body.u.raw, sizeof loc);
    *problem = STORE_CHECK_CORRUPT;
    if ((body.tag == FMT_TAG_LOB_REF ? loc.lob.inner_tag : body.tag) != FMT_TAG_BYTES) return CN_OK;
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, &body, &st->run));
    uint8_t buf[512];
    uint64_t n = 0, pos = 0;
    base_cursor cur = {buf, buf};
    for (bool eof = false; !eof;) {
        const size_t kept = base_cursor_remaining(&cur);
        memmove(buf, cur.p, kept);
        uint32_t got = 0;
        const cn_status status = val_reader_read(&reader, buf + kept, (uint32_t)(sizeof buf - kept), &got);
        if (status != CN_OK && status != CN_EOF) return status;
        eof = status == CN_EOF;
        cur = (base_cursor){buf, buf + kept + got};
        for (uint64_t value = 0; base_rd_leb128(&cur, &value); n++) {
            if (n < 2) {
                counts[n] = value;
                continue;
            }
            if (value >= counts[1] - pos) return CN_OK;
            if (n > 2 && value == 0) {
                *problem = STORE_CHECK_ORDER;
                return CN_OK;
            }
            pos += value;
        }
        if (base_cursor_remaining(&cur) >= 10) return CN_OK;
    }
    if (n > 2 && n - 2 == counts[0] && cur.p == cur.end) *problem = 0;
    return CN_OK;
}

/* A document, or a posting, in the order of the documents. */
static cn_status expand_text(struct check *st, const struct ck_feed *feed, const struct store_row *row)
{
    const bool posting = feed->ks == CK_FT_POST;
    const struct ck_scan *scan = &st->w.rs.scan;
    uint8_t rec[CK_FT_HEAD + CK_FT_KEY] = {posting};
    uint64_t counts[2] = {0};
    CN_TRY(posting ? posting_read(st, row, counts, &rec[1]) : document_read(st, row, &counts[0], &rec[1]));
    if (scan->started && store_key_cmp((cn_slice){scan->low, scan->low_len - 1}, row->key) >= 0)
        rec[1] = STORE_CHECK_ORDER;
    base_put_le64(rec + 2, counts[0]);
    base_put_le64(rec + 10, counts[1]);
    memcpy(rec + CK_FT_HEAD, row->key.ptr, row->key.len);
    return sort_put(st, row->key.ptr + row->key.len - 8, 8, posting, rec, CK_FT_HEAD + (uint32_t)row->key.len);
}

static cn_status expand_row(struct check *st, const struct ck_feed *feed, const struct store_row *row)
{
    if (feed->expand == EXP_FT) return expand_text(st, feed, row);
    if (row->value_is_lob && feed->expand != EXP_NAME && feed->expand != EXP_OWNER_VALUE) return CN_ERR_CORRUPT_PAGE;
    switch (feed->expand) {
    case EXP_OWNER_MEMBER:
    case EXP_OWNER_REL:
    case EXP_OWNER_VALUE:
    case EXP_OWNER_RAW: return expand_owner(st, feed, row);
    case EXP_NAME: {
        uint8_t key[9];
        key[0] = feed->kind;
        memcpy(key + 1, row->key.ptr + feed->rec[0].off[0], 8);
        const uint8_t none = 0;
        return sort_put(st, key, sizeof key, 0, &none, 1);
    }
    case EXP_TERMIDS: {
        const uint8_t none = 0;
        for (uint32_t i = 0; i < feed->rec[0].n; i++)
            CN_TRY(sort_put(st, row->key.ptr + feed->rec[0].off[i], 8, 0, &none, 1));
        return CN_OK;
    }
    case EXP_QCOUNT: {
        /* kind 1: (p, 0), kind 2: (0, g) for a named graph, kind 3: (0, 0) for every quad. */
        uint8_t key[CK_QUAD_KEY] = {1};
        const uint8_t none[9] = {0};
        memcpy(key + 1, row->key.ptr + 18, 8);
        CN_TRY(sort_put(st, key, sizeof key, 0, none, sizeof none));
        if (base_be64(row->key.ptr + 34) != 0) {
            key[0] = 2;
            memset(key + 1, 0, 8);
            memcpy(key + 9, row->key.ptr + 34, 8);
            CN_TRY(sort_put(st, key, sizeof key, 0, none, sizeof none));
        }
        key[0] = 3;
        memset(key + 1, 0, CK_QUAD_KEY - 1);
        return sort_put(st, key, sizeof key, 0, none, sizeof none);
    }
    case EXP_QSTAT: {
        if (row->key.ptr[10] != STAT_QUADS) return CN_OK;
        if (row->value.len != 9 || row->value.ptr[0] != FMT_TAG_INTEGER) return CN_ERR_CORRUPT_PAGE;
        /* Kind 1 (p, 0), kind 2 (0, g), kind 3 (0, 0) for the total, kind 4 any other pair. */
        const uint64_t a = base_be64(row->key.ptr + 11), b = base_be64(row->key.ptr + 19);
        uint8_t key[CK_QUAD_KEY];
        key[0] = a != 0 && b == 0 ? 1 : a == 0 && b != 0 ? 2 : a == 0 ? 3 : 4;
        memcpy(key + 1, row->key.ptr + 11, 8);
        memcpy(key + 9, row->key.ptr + 19, 8);
        uint8_t payload[9];
        payload[0] = 1;
        memcpy(payload + 1, row->value.ptr + 1, 8);
        return sort_put(st, key, sizeof key, 1, payload, sizeof payload);
    }
    case EXP_LABELS:
    case EXP_NPROPS: {
        base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
        struct fmt_node_row node;
        if (!fmt_node_row_decode(&cur, &node) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
        const uint64_t subject = base_be64(row->key.ptr + 10);
        if (feed->expand == EXP_LABELS) return feed_labels(st, feed, node.label_set, subject);
        return feed_set(st, feed, FMT_NAME_PROP_SET, node.prop_set, FMT_KS_NPROP, subject);
    }
    default:
        if (row->value.len != 8) return CN_ERR_CORRUPT_PAGE;
        return feed_set(st, feed, FMT_NAME_PROP_SET, base_le64(row->value.ptr), FMT_KS_EPROP,
                        base_be64(row->key.ptr + 34));
    }
}

static cn_status feed_ks(struct check *st, const struct ck_feed *feed, struct ck_scan *scan)
{
    struct store_iter *it = &st->it[0];
    cn_status status = scan_open(st, scan, it, ck_kinfo[feed->ks].tag, feed->bounded || feed->by_prop,
                                 feed->by_prop ? feed->prop : st->ix.label);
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
            if (ck_kinfo[feed->ks].len != 0 && row->key.len != ck_kinfo[feed->ks].len) {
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
    g->val1 = 0;
}

static bool group_is(const struct check *st, cn_slice key)
{
    const struct ck_group *g = &st->w.grp;
    return g->group_open && g->group_len == key.len && memcmp(g->group, key.ptr, key.len) == 0;
}

static cn_status report_side(struct check *st, const struct ck_cfg *cfg, uint32_t side, int64_t expected, int64_t found,
                             uint8_t legacy)
{
    const struct ck_group *g = &st->w.grp;
    const cn_slice row = {g->side[side] + 1, g->side_len[side] - 1};
    return report_row(st, cfg->kind != 0 ? cfg->kind : legacy, cfg->subject, row, expected, found);
}

static cn_status group_exact_end(struct check *st, const struct ck_cfg *cfg)
{
    const struct ck_group *g = &st->w.grp;
    const uint64_t n0 = g->side_n[0], n1 = g->side_n[1];
    if (n0 == 1 && n1 == 1) return CN_OK;
    if (n0 == 0 || n1 == 0) {
        const uint32_t side = n0 == 0 ? 1u : 0u;
        return report_side(st, cfg, side, (int64_t)g->side_n[1 - side], (int64_t)g->side_n[side], STORE_CHECK_TWIN);
    }
    const uint32_t side = n0 > 1 ? 0u : 1u;
    return report_side(st, cfg, side, 1, (int64_t)g->side_n[side], STORE_CHECK_DUPLICATE);
}

static cn_status drain_take(struct check *st, struct ck_sorted *rs, struct sorter *sorter)
{
    if (rs->carry || rs->eof) return CN_OK;
    if (!take_budget(st)) return CN_WAIT;
    cn_slice key, payload;
    cn_status status = sort_next(sorter, &key, &payload);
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

/* The group closes before its report, so a CN_PENDING from the report does not repeat it. */
static cn_status drain_exact(struct check *st, struct ck_sorted *rs, const struct ck_cfg *cfg)
{
    struct ck_group *g = &st->w.grp;
    for (;;) {
        CN_TRY(drain_take(st, rs, &st->sst));
        if (!rs->carry) break;
        const cn_slice key = {rs->ckey, rs->ckey_len};
        if (g->group_open && !group_is(st, key)) {
            g->group_open = false;
            CN_TRY(group_exact_end(st, cfg));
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
        CN_TRY(group_exact_end(st, cfg));
    }
    return CN_OK;
}

static cn_status drain_exists(struct check *st, struct ck_sorted *rs)
{
    struct ck_group *g = &st->w.grp;
    for (;;) {
        CN_TRY(drain_take(st, rs, &st->sst));
        if (!rs->carry) break;
        const cn_slice key = {rs->ckey, rs->ckey_len};
        if (!group_is(st, key)) group_start(st, key);
        const cn_slice row = {rs->cpay + 1, rs->cpay_len - 1};
        const uint32_t side = rs->cpay[0];
        rs->carry = false;
        if (side == 0) {
            g->side_n[0]++;
            if (g->side_n[0] == 2) CN_TRY(report_row(st, STORE_CHECK_DUPLICATE, 0, row, 1, 2));
        } else if (g->side_n[0] == 0) {
            CN_TRY(report_row(st, STORE_CHECK_MISSING, 0, row, 1, 0));
        }
    }
    return CN_OK;
}

static cn_status count_end(struct check *st)
{
    const struct ck_group *g = &st->w.grp;
    const uint64_t a = base_be64(g->group + 1), b = base_be64(g->group + 9);
    const int64_t expected = (int64_t)g->side_n[0];
    if (expected == g->val1) return CN_OK;
    return report(st, STORE_CHECK_STAT, FMT_KS_STATDELTA, STAT_QUADS, a != 0 ? a : b,
                  (cn_slice){g->group, g->group_len}, expected, g->val1);
}

/* Side 0 records count the quads of a key. A side 1 record is the statistic row, with its value in the payload. */
static cn_status drain_count(struct check *st, struct ck_sorted *rs)
{
    struct ck_group *g = &st->w.grp;
    for (;;) {
        CN_TRY(drain_take(st, rs, &st->sst));
        if (!rs->carry) break;
        const cn_slice key = {rs->ckey, rs->ckey_len};
        if (g->group_open && !group_is(st, key)) {
            g->group_open = false;
            CN_TRY(count_end(st));
        }
        if (!g->group_open) group_start(st, key);
        if (rs->cpay[0] == 0) {
            g->side_n[0]++;
        } else {
            g->side_n[1]++;
            g->val1 = le64(rs->cpay + 1);
        }
        rs->carry = false;
    }
    if (g->group_open) {
        g->group_open = false;
        CN_TRY(count_end(st));
    }
    return CN_OK;
}

/* Every token of a document is in one of its postings. Nothing is known of a document or posting with a problem. */
static cn_status document_end(struct check *st)
{
    const struct ck_group *g = &st->w.grp;
    if (g->side_len[0] == 0 || g->side_len[1] != 0 || (int64_t)g->side_n[1] == g->val1) return CN_OK;
    return report_row(st, STORE_CHECK_COUNT, st->ix.id, (cn_slice){g->side[0], g->side_len[0]}, g->val1,
                      (int64_t)g->side_n[1]);
}

/* Side 0: the document's row, with its tokens. Side 1: its postings, each with its tf and its copy of the tokens. */
static cn_status drain_postings(struct check *st, struct ck_sorted *rs)
{
    struct ck_group *g = &st->w.grp;
    for (;;) {
        CN_TRY(drain_take(st, rs, &st->sst));
        if (!rs->carry) break;
        const cn_slice key = {rs->ckey, rs->ckey_len};
        if (g->group_open && !group_is(st, key)) {
            g->group_open = false;
            CN_TRY(document_end(st));
        }
        if (!g->group_open) group_start(st, key);
        const cn_slice row = {rs->cpay + CK_FT_HEAD, rs->cpay_len - CK_FT_HEAD};
        const uint32_t side = rs->cpay[0];
        const uint8_t problem = rs->cpay[1];
        const int64_t count = le64(rs->cpay + 2), copied = le64(rs->cpay + 10);
        rs->carry = false;
        if (side == 0) {
            g->side_n[0]++;
            g->val1 = count;
            st->ix.docs++;
            st->ix.tokens += (uint64_t)count;
        } else {
            g->side_n[1] += (uint64_t)count;
        }
        if (side == 0 ? problem == 0 : problem != 0) {
            memcpy(g->side[side], row.ptr, row.len);
            g->side_len[side] = (uint32_t)row.len;
        }
        if (problem != 0)
            CN_TRY(report_row(st, problem, st->ix.id, row, 0, 0));
        else if (side == 1 && g->side_n[0] == 0)
            CN_TRY(report_row(st, STORE_CHECK_MISSING, st->ix.id, row, 1, 0));
        else if (side == 1 && g->side_len[0] != 0 && copied != g->val1)
            CN_TRY(report_row(st, STORE_CHECK_COUNT, st->ix.id, row, g->val1, copied));
    }
    if (g->group_open) {
        g->group_open = false;
        CN_TRY(document_end(st));
    }
    return CN_OK;
}

static cn_status own_value(void *ctx, uint32_t idx, val_ref *out, bool *present)
{
    const struct check *st = ctx;
    const struct ck_owner *own = &st->w.own;
    *present = (own->have & (1u << idx)) != 0;
    if (!*present) return CN_OK;
    return store_row_value(st->txn, (cn_slice){own->val[idx], own->val_len[idx]}, own->val_lob[idx], out);
}

/* The expected entry of the element: the key of its values, then its owner, as the writer keys it. */
static cn_status own_expect(struct check *st)
{
    struct ck_owner *own = &st->w.own;
    if (own->built) return CN_OK;
    own->built = true;
    const uint32_t n = st->ix.n_props;
    if (!own->member || own->have != (1u << n) - 1) return CN_OK;
    bool present = false, cut = false;
    CN_TRY(store_key_tuple(st->txn, FMT_KS_KEY, st->graph, st->ix.key_index, n, own_value, st, &own->expect, &present,
                           &cut));
    if (st->ix.element == 2)
        store_key_bytes(&own->expect, (cn_slice){own->owner, 32});
    else
        store_key_bytes(&own->expect, (cn_slice){own->key, 8});
    own->ok = present;
    return CN_OK;
}

static void own_start(struct check *st, cn_slice key)
{
    struct ck_owner *own = &st->w.own;
    memcpy(own->key, key.ptr, 8);
    own->open = true;
    own->member = own->built = own->ok = own->matched = false;
    own->have = 0;
}

/* Closes the group of the element. Its expected entry is missing when no stored entry matched it, and the entry goes to
 * the value order of a unique index. */
static cn_status own_end(struct check *st)
{
    struct ck_owner *own = &st->w.own;
    own->open = false;
    CN_TRY(own_expect(st));
    if (own->ok && st->vs.open) {
        const uint32_t value_len = own->expect.len - owner_len(st->ix.element);
        CN_TRY(sort_put_to(st, &st->vst, own->expect.b, value_len, 0, own->expect.b, own->expect.len));
    }
    if (!own->ok || own->matched) return CN_OK;
    return report_row(st, STORE_CHECK_ENTRY_MISSING, st->ix.id, (cn_slice){own->expect.b, own->expect.len}, 1, 0);
}

/* Reads the records of one element at a time. Side 0 gives its expected entry. Side 1 gives its stored entries, each
 * compared with the expected one, and a stored entry that differs is extra. The group closes before its missing entry
 * is reported, so a CN_PENDING from the sink does not repeat it. */
static cn_status drain_owner(struct check *st, struct ck_sorted *rs)
{
    struct ck_owner *own = &st->w.own;
    for (;;) {
        CN_TRY(drain_take(st, rs, &st->sst));
        if (!rs->carry) break;
        const cn_slice key = {rs->ckey, rs->ckey_len};
        if (own->open && memcmp(own->key, key.ptr, 8) != 0) CN_TRY(own_end(st));
        if (!own->open) own_start(st, key);
        const cn_slice body = {rs->cpay + CK_OWNER_HEAD, rs->cpay_len - CK_OWNER_HEAD};
        if (rs->cpay[0] == 0) {
            if (rs->cpay[1] == ROLE_OWNER) {
                memcpy(own->owner, body.ptr, body.len);
                own->member = true;
            } else if (rs->cpay[1] == ROLE_MEMBER) {
                own->member = true;
            } else {
                const uint32_t i = rs->cpay[2];
                own->have |= 1u << i;
                own->val_lob[i] = rs->cpay[3] != 0;
                own->val_len[i] = (uint32_t)body.len;
                memcpy(own->val[i], body.ptr, body.len);
            }
        } else {
            CN_TRY(own_expect(st));
            if (!own->ok || body.len != own->expect.len || memcmp(body.ptr, own->expect.b, body.len) != 0) {
                rs->carry = false;
                CN_TRY(report_row(st, STORE_CHECK_ENTRY_EXTRA, st->ix.id, body, 0, 1));
                continue;
            }
            own->matched = true;
        }
        rs->carry = false;
    }
    if (own->open) CN_TRY(own_end(st));
    return CN_OK;
}

/* The expected entries of a unique index in value order. The entries of one value are adjacent, so each one after the
 * first is a duplicate when its values are equal (for a cut entry, the full values are compared). */
static cn_status unique_key(struct check *st, cn_slice entry)
{
    struct ck_uniq *uq = &st->w.uq;
    const uint32_t len = (uint32_t)entry.len, owner = owner_len(st->ix.element);
    if (len < CK_ENTRY_HEAD + owner || len > FMT_KEY_MAX) return CN_ERR_CORRUPT_PAGE;
    const bool equal = uq->have && uq->first_len == len &&
                       memcmp(uq->first + CK_ENTRY_HEAD, entry.ptr + CK_ENTRY_HEAD, len - CK_ENTRY_HEAD - owner) == 0;
    if (!equal) {
        memcpy(uq->first, entry.ptr, len);
        uq->first_len = len;
        uq->have = true;
        return CN_OK;
    }
    bool same = true;
    if (entry_cut(uq->first, len, st->ix.element)) {
        struct store_owner first, second;
        owner_of(uq->first, len, st->ix.element, st->graph, &first);
        owner_of(entry.ptr, len, st->ix.element, st->graph, &second);
        CN_TRY(store_props_same(st->txn, &st->run, st->ix.props, st->ix.n_props, &first, &second, &same));
    }
    if (!same) return CN_OK;
    return report_row(st, STORE_CHECK_UNIQUE, st->ix.id, entry, 1, 2);
}

/* vst opens for the owner pass of a unique index, and comes back from its park before each feed or drain. */
static cn_status vst_begin(struct check *st)
{
    struct ck_sorted *vs = &st->vs;
    if (!vs->open) {
        const struct sort_spec spec = {.slabs = SORT_SLABS_MIN, .prefix_len = SORT_PREFIX_MAX, .limit = UINT64_MAX};
        CN_TRY(sort_open(&st->vst, &st->run, &spec));
        vs->open = true;
        vs->phase = CK_RS_FEED;
    }
    if (vs->parked) {
        CN_TRY(sort_unpark(&st->vst, SORT_SLABS_MIN));
        vs->parked = false;
    }
    return CN_OK;
}

/* The check of the unique index, after its owner pass has fed vst: the first owner of each value is compared with the
 * others. */
static cn_status run_unique(struct check *st)
{
    struct ck_sorted *vs = &st->vs;
    if (!vs->open) return CN_OK;
    CN_TRY(vst_begin(st));
    if (vs->phase == CK_RS_FEED) {
        for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&st->vst, &ready));
        vs->phase = CK_RS_DRAIN;
    }
    for (;;) {
        CN_TRY(drain_take(st, vs, &st->vst));
        if (!vs->carry) break;
        const cn_slice entry = {vs->cpay, vs->cpay_len};
        vs->carry = false;
        CN_TRY(unique_key(st, entry));
    }
    sort_close(&st->vst);
    memset(vs, 0, sizeof *vs);
    return CN_OK;
}

static cn_status discard_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    (void)sink, (void)bytes, (void)n;
    return CN_OK;
}

/* Each distinct id of a term or name stream is looked up once; a missing one is reported. */
static cn_status drain_lookup(struct check *st, struct ck_sorted *rs, const struct ck_cfg *cfg)
{
    static struct val_sink discard = {.write = discard_write};
    for (;;) {
        CN_TRY(drain_take(st, rs, &st->sst));
        if (!rs->carry) break;
        const cn_slice key = {rs->ckey, rs->ckey_len};
        rs->carry = false;
        cn_status status = CN_OK;
        if (cfg->mode == MODE_TERMS) {
            const uint64_t id = base_be64(rs->ckey);
            status = store_term_get(st->txn, st->graph, id, &discard);
            if (status == CN_ERR_ENTITY_NOT_FOUND)
                status = report(st, STORE_CHECK_TERM, FMT_KS_ID2TERM, 0, id, key, 1, 0);
        } else {
            const uint64_t id = base_be64(rs->ckey + 1);
            status = store_name_get(st->txn, rs->ckey[0], id, &discard);
            if (status == CN_ERR_ENTITY_NOT_FOUND)
                status = report(st, STORE_CHECK_NAME, FMT_KS_NAMES, 0, id, key, 1, 0);
        }
        CN_TRY(status);
    }
    return CN_OK;
}

static cn_status run_sorted(struct check *st, const struct ck_feed *feeds, uint32_t n, const struct ck_cfg *cfg)
{
    struct ck_sorted *rs = &st->w.rs;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < n; i++) mask |= 1u << feeds[i].ks;
    if (gated(st, mask)) return CN_OK;
    if (rs->phase == CK_RS_NEW) {
        const uint32_t prefix = cfg->prefix != 0 ? cfg->prefix : 8u * feeds[0].rec[0].n;
        const struct sort_spec spec = {.slabs = SORT_SLABS_MIN,
                                       .prefix_len = prefix,
                                       .limit = UINT64_MAX,
                                       .unique = cfg->mode == MODE_NAMES || cfg->mode == MODE_TERMS};
        CN_TRY(sort_open(&st->sst, &st->run, &spec));
        rs->open = true;
        rs->phase = CK_RS_FEED;
    }
    if (rs->parked) {
        CN_TRY(sort_unpark(&st->sst, SORT_SLABS_MIN));
        rs->parked = false;
    }
    if (rs->phase == CK_RS_FEED) {
        while (rs->feed < n) {
            CN_TRY(feed_ks(st, &feeds[rs->feed], &rs->scan));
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
    switch (cfg->mode) {
    case MODE_EXACT: return drain_exact(st, rs, cfg);
    case MODE_EXISTS: return drain_exists(st, rs);
    case MODE_COUNT: return drain_count(st, rs);
    case MODE_OWNER: return drain_owner(st, rs);
    case MODE_POSTINGS: return drain_postings(st, rs);
    default: return drain_lookup(st, rs, cfg);
    }
}

static cn_status pass_order(struct check *st, enum ck_ks ks)
{
    struct store_iter *it = &st->it[0];
    struct ck_scan *scan = &st->w.scan[0];
    cn_status status = scan_open(st, scan, it, ck_kinfo[ks].tag, false, 0);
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

static cn_status step_group(struct ck_cursor *cur, struct ck_scan *scan, uint32_t at, struct ck_join *jn)
{
    const struct store_row *row = nullptr;
    cn_status status = cur_peek(cur, &row);
    jn->gh = status == CN_OK;
    jn->gcnt = 0;
    if (jn->gh) jn->gsub = base_be64(row->key.ptr + at);
    while (status == CN_OK && base_be64(row->key.ptr + at) == jn->gsub) {
        cur->pos++;
        scan_consume(scan, row->key);
        jn->gcnt++;
        status = cur_peek(cur, &row);
    }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status step_stat(struct ck_cursor *cur, struct ck_scan *scan, const struct ck_join_spec *want,
                           struct ck_join *jn)
{
    jn->sh = false;
    for (;;) {
        const struct store_row *row = nullptr;
        cn_status status = cur_peek(cur, &row);
        if (status != CN_OK) return status == CN_EOF ? CN_OK : status;
        cur->pos++;
        scan_consume(scan, row->key);
        if (row->key.len != ck_kinfo[want->sk].len) return CN_ERR_CORRUPT_PAGE;
        if (row->key.ptr[want->at] != want->stat) continue;
        if (want->sk == CK_STAT && (base_be64(row->key.ptr + 19) != want->bval || base_be64(row->key.ptr + 27) != 0))
            continue;
        if (row->value_is_lob || row->value.len != 9 || row->value.ptr[0] != FMT_TAG_INTEGER)
            return CN_ERR_CORRUPT_PAGE;
        jn->ssub = base_be64(row->key.ptr + want->at + 1);
        if (!want->keep_zero && jn->ssub == 0) continue;
        jn->sval = le64(row->value.ptr + 1);
        memcpy(jn->skey, row->key.ptr, row->key.len);
        jn->skey_len = (uint32_t)row->key.len;
        jn->sh = true;
        return CN_OK;
    }
}

/* The lookahead rows survive CN_WAIT: each side reopens after its last consumed row. */
static cn_status join_run(struct check *st, const struct ck_join_spec *spec, struct ck_scan *gscan,
                          struct ck_scan *sscan)
{
    struct ck_cursor g = {.it = &st->it[0], .ctx = st->ctx}, s = {.it = &st->it[1], .ctx = st->ctx};
    struct ck_join *jn = &st->w.join;
    if (!jn->started) {
        jn->started = true;
        CN_TRY(step_group(&g, gscan, spec->at, jn));
        CN_TRY(step_stat(&s, sscan, spec, jn));
    }
    while (jn->gh || jn->sh) {
        if (!take_budget(st)) return CN_WAIT;
        const bool counted = jn->gh && (!jn->sh || jn->gsub <= jn->ssub);
        const bool stated = jn->sh && (!jn->gh || jn->ssub <= jn->gsub);
        const uint64_t sub = counted ? jn->gsub : jn->ssub;
        // A statistic that fell back to zero keeps its row: nothing is counted for it and nothing is wrong.
        const int64_t cnt = counted ? (int64_t)jn->gcnt : 0, val = stated ? jn->sval : 0;
        uint8_t key[FMT_KEY_MAX];
        const cn_slice row = stated ? (cn_slice){key, jn->skey_len} : (cn_slice){nullptr, 0};
        if (stated) memcpy(key, jn->skey, jn->skey_len);
        if (counted) CN_TRY(step_group(&g, gscan, spec->at, jn));
        if (stated) CN_TRY(step_stat(&s, sscan, spec, jn));
        if (cnt != val) CN_TRY(report(st, STORE_CHECK_STAT, ck_kinfo[spec->sk].tag, spec->stat, sub, row, cnt, val));
    }
    return CN_OK;
}

/* Subject 0 of a count is the total, which the totals check covers. */
static cn_status join_step(struct check *st, const struct ck_join_spec *spec)
{
    const uint32_t mask = (1u << spec->gk) | (1u << spec->sk);
    if (gated(st, mask)) return CN_OK;
    struct ck_scan *gscan = &st->w.scan[0], *sscan = &st->w.scan[1];
    cn_status status = scan_open(st, gscan, &st->it[0], ck_kinfo[spec->gk].tag, false, 0);
    if (status == CN_OK) {
        status = scan_open(st, sscan, &st->it[1], ck_kinfo[spec->sk].tag, false, 0);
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

/* Invariant 3 of the dictionaries: every KS_ID2TERM term finds its own id, and both dictionaries hold the same number
 * of entries. */
static cn_status check_term(struct check *st, const struct store_row *row)
{
    if (row->value_is_lob) return CN_OK;
    const uint64_t id = base_be64(row->key.ptr + 10);
    base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
    val_ref term;
    if (!val_decode(&cur, &term) || cur.p != cur.end)
        return report(st, STORE_CHECK_TERM, FMT_KS_ID2TERM, 0, id, row->key, (int64_t)id, 0);
    bool found = false;
    uint64_t got = 0;
    CN_TRY(store_term_find(st->txn, st->graph, &term, &found, &got));
    if (found && got == id) return CN_OK;
    return report(st, STORE_CHECK_TERM, FMT_KS_ID2TERM, 0, id, row->key, (int64_t)id, found ? (int64_t)got : 0);
}

static cn_status dict_scan(struct check *st, enum ck_ks ks, uint64_t *n)
{
    struct store_iter *it = &st->it[0];
    struct ck_scan *scan = &st->w.scan[0];
    cn_status status = scan_open(st, scan, it, ck_kinfo[ks].tag, false, 0);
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
            (*n)++;
            scan_consume(scan, row->key);
            if (ks == CK_ID2TERM) status = check_term(st, row);
            if (status != CN_OK) break;
        }
        if (status == CN_EOF) status = CN_OK;
    }
    store_iter_close(it);
    return status;
}

static cn_status step_dict(struct check *st)
{
    struct ck_dict *dc = &st->w.dict;
    const uint32_t mask = (1u << CK_ID2TERM) | (1u << CK_TERM2ID);
    if (gated(st, mask)) return CN_OK;
    for (;;) {
        if (dc->phase == 2) {
            if (dc->n[0] == dc->n[1]) return CN_OK;
            st->w.finished = true;
            return report(st, STORE_CHECK_TERM, FMT_KS_TERM2ID, 0, 0, (cn_slice){nullptr, 0}, (int64_t)dc->n[0],
                          (int64_t)dc->n[1]);
        }
        const enum ck_ks ks = dc->phase == 0 ? CK_ID2TERM : CK_TERM2ID;
        cn_status status = dict_scan(st, ks, &dc->n[dc->phase]);
        if (status == CN_WAIT || status == CN_PENDING) return status;
        if (status != CN_OK) return fail(st, mask, ck_kinfo[ks].tag, status);
        dc->phase++;
        memset(&st->w.scan[0], 0, sizeof st->w.scan[0]);
    }
}

/* The catalog's indexes over values and over text, and uniqueness / node key constraints that hold KS_KEY entries, one
 * at a time. */
static cn_status step_ix_fetch(struct check *st)
{
    if (!st->ix.open) {
        store_constraints_open(st->txn, st->graph, &st->ix.cur);
        st->ix.open = true;
    }
    for (;;) {
        struct cat_entry entry;
        struct ck_ix ix = {.open = true};
        cn_status status = store_constraints_next(st->txn, &st->ix.cur, &entry);
        if (status == CN_OK && (entry.kind == CAT_INDEX || entry.kind == CAT_FT_INDEX)) {
            struct cat_index ci;
            status = store_cat_index_decode(&entry, &ci);
            ix.text = entry.kind == CAT_FT_INDEX;
            if (status == CN_OK && (ix.text || ci.index_kind == CAT_INDEX_VALUE)) {
                ix.id = ci.id, ix.label = ci.label, ix.key_index = ci.key_index, ix.element = ci.element;
                ix.n_props = ci.n_props;
                memcpy(ix.props, ci.props, sizeof ix.props);
            }
        } else if (status == CN_OK && entry.kind == CAT_CONSTRAINT) {
            struct cat_constraint cons;
            status = store_cat_constraint_decode(&entry, &cons);
            if (status == CN_OK && (cons.kind == CAT_CONSTRAINT_UNIQUE || cons.kind == CAT_CONSTRAINT_NODE_KEY)) {
                ix.id = cons.id, ix.label = cons.label, ix.key_index = cons.key_index, ix.element = cons.element;
                ix.n_props = cons.n_props;
                memcpy(ix.props, cons.props, sizeof ix.props);
                ix.unique = true;
            }
        }
        if (status != CN_OK) {
            st->ix.exhausted = true;
            return fail(st, 1u << CK_CATALOG, FMT_KS_CATALOG, status == CN_EOF ? CN_OK : status);
        }
        if (ix.key_index == 0) continue;
        ix.cur = st->ix.cur;
        st->ix = ix;
        return CN_OK;
    }
}

/* The expected entries of the index against its stored KS_KEY entries, element by element, both ways. */
static cn_status step_ix_expect(struct check *st)
{
    const bool rel = st->ix.element == 2;
    struct ck_feed feeds[CAT_PROPS_MAX + 2];
    uint32_t n = 0;
    feeds[n++] = (struct ck_feed){
        .ks = rel ? CK_OUT : CK_LABEL, .expand = rel ? EXP_OWNER_REL : EXP_OWNER_MEMBER, .bounded = !rel};
    for (uint32_t i = 0; i < st->ix.n_props; i++)
        feeds[n++] = (struct ck_feed){.ks = rel ? CK_EPROP : CK_NPROP,
                                      .expand = EXP_OWNER_VALUE,
                                      .kind = (uint8_t)i,
                                      .by_prop = true,
                                      .prop = st->ix.props[i]};
    feeds[n++] = (struct ck_feed){.ks = CK_KEY, .expand = EXP_OWNER_RAW};
    if (st->ix.unique) CN_TRY(vst_begin(st));
    const struct ck_cfg cfg = {.mode = MODE_OWNER, .prefix = 8, .subject = st->ix.id};
    return run_sorted(st, feeds, n, &cfg);
}

/* STAT_INDEX_KEYS counts the cut entries of an index. */
static cn_status step_ix_stat(struct check *st)
{
    if (gated(st, 1u << CK_KEY)) return CN_OK;
    int64_t value = 0;
    cn_status status =
        store_stat_read(st->txn, st->graph, STAT_INDEX_KEYS, (const uint64_t[]){st->ix.key_index, 0, 0}, &value);
    if (status != CN_OK) return fail(st, 1u << CK_KEY, FMT_KS_STATDELTA, status);
    if (value == (int64_t)st->ix.cut) return CN_OK;
    st->w.finished = true;
    return report(st, STORE_CHECK_STAT, FMT_KS_STATDELTA, STAT_INDEX_KEYS, st->ix.id, (cn_slice){nullptr, 0},
                  (int64_t)st->ix.cut, value);
}

/* The documents or the tokens the statistics of a full-text index count. */
static cn_status text_totals_step(struct check *st, uint32_t which)
{
    const uint32_t mask = (1u << CK_FT_DOC) | (1u << CK_FT_POST) | (1u << CK_FT_STAT);
    if (gated(st, mask)) return CN_OK;
    const uint8_t stat = which == 0 ? FMT_FT_STAT_DOCS : FMT_FT_STAT_TOKENS;
    const int64_t want = (int64_t)(which == 0 ? st->ix.docs : st->ix.tokens);
    struct store_key key;
    store_key_ids(&key, FMT_KS_FT_STAT, (const uint64_t[]){st->graph, st->ix.key_index}, 2);
    store_key_u8(&key, stat);
    store_key_u64(&key, 0);
    uint8_t val[STORE_DVAL_MAX] = {0};
    uint32_t len = 0;
    bool lob = false, found = false;
    cn_status status = store_point_read(st->txn, FMT_KS_FT_STAT, st->graph, st->ix.key_index, store_key_slice(&key),
                                        val, &len, &lob, &found);
    if (status == CN_OK && found && (lob || len != 9 || val[0] != FMT_TAG_INTEGER)) status = CN_ERR_CORRUPT_PAGE;
    if (status != CN_OK) return fail(st, 1u << CK_FT_STAT, FMT_KS_FT_STAT, status);
    const int64_t value = found ? le64(val + 1) : 0;
    if (value == want) return CN_OK;
    st->w.finished = true;
    return report(st, STORE_CHECK_STAT, FMT_KS_FT_STAT, stat, st->ix.id, store_key_slice(&key), want, value);
}

static cn_status run_step(struct check *st, uint32_t step)
{
    static const struct ck_cfg exact_legacy = {.mode = MODE_EXACT};
    static const struct ck_cfg exists_legacy = {.mode = MODE_EXISTS};
    static const struct ck_cfg count_quads = {.mode = MODE_COUNT, .prefix = CK_QUAD_KEY};
    static const struct ck_cfg quads_order = {.mode = MODE_EXACT, .prefix = 32, .kind = STORE_CHECK_QUAD};
    static const struct ck_cfg terms = {.mode = MODE_TERMS, .prefix = 8};
    static const struct ck_cfg names = {.mode = MODE_NAMES, .prefix = 9};
    static const struct ck_cfg by_document = {.mode = MODE_POSTINGS, .prefix = 8};
    if (step < CK_PASS_COUNT) return pass_order(st, (enum ck_ks)step);
    if (step < STEP_JOIN) return totals_step(st, step - STEP_TOTALS);
    if (step < STEP_TWIN) return join_step(st, &joins[step - STEP_JOIN]);
    switch (step) {
    case STEP_TWIN: return run_sorted(st, twin_out_in, 2, &exact_legacy);
    case STEP_TWIN + 1: return run_sorted(st, twin_rtype_out, 2, &exact_legacy);
    case STEP_ENDPOINTS: return run_sorted(st, endpoints, 5, &exists_legacy);
    case STEP_RELIDS: return run_sorted(st, rel_ids, 2, &exists_legacy);
    case STEP_LABELS: return run_sorted(st, label_sets, 2, &exact_legacy);
    case STEP_NPROPS: return run_sorted(st, nprop_sets, 2, &exact_legacy);
    case STEP_EPROPS: return run_sorted(st, eprop_sets, 2, &exact_legacy);
    case STEP_QUAD_COUNT: {
        const struct ck_feed feeds[2] = {
            {CK_SPOG, 0, {{0, 1, {0}}}, EXP_QCOUNT, 0, false, false, 0},
            {CK_STAT, 0, {{0, 1, {0}}}, EXP_QSTAT, 0, false, false, 0},
        };
        return run_sorted(st, feeds, 2, &count_quads);
    }
    case STEP_QUAD_POSG: return run_sorted(st, quads_spog_posg, 2, &quads_order);
    case STEP_QUAD_OSPG: return run_sorted(st, quads_spog_ospg, 2, &quads_order);
    case STEP_QUAD_TERMS: return run_sorted(st, quad_terms, 1, &terms);
    case STEP_DICT: return step_dict(st);
    case STEP_NAMES: return run_sorted(st, name_refs, 5, &names);
    case STEP_IX_FETCH: return step_ix_fetch(st);
    case STEP_IX_EXPECT: return step_ix_expect(st);
    case STEP_IX_UNIQUE: return run_unique(st);
    case STEP_IX_STAT: return step_ix_stat(st);
    case STEP_FT_POSTINGS: return run_sorted(st, postings, 2, &by_document);
    case STEP_FT_DF: return join_step(st, &term_docs);
    default: return text_totals_step(st, step - STEP_FT_TOTALS);
    }
}

/* A sorter that holds slabs parks between calls. */
static cn_status park(struct check *st)
{
    struct ck_sorted *rs = &st->w.rs;
    if (rs->open && !rs->parked) {
        CN_TRY(sort_park(&st->sst));
        rs->parked = true;
    }
    if (st->vs.open && !st->vs.parked) {
        CN_TRY(sort_park(&st->vst));
        st->vs.parked = true;
    }
    return CN_OK;
}

static uint32_t next_step(const struct check *st)
{
    switch (st->step) {
    case STEP_IX_STAT:
    case STEP_FT_DF: return STEP_IX_FETCH;
    case STEP_IX_FETCH: return st->ix.exhausted ? STEP_COUNT : st->ix.text ? STEP_FT_POSTINGS : STEP_IX_EXPECT;
    default: return st->step + 1;
    }
}

static void step_done(struct check *st)
{
    if (st->w.rs.open) sort_close(&st->sst);
    st->step = next_step(st);
    memset(&st->w, 0, sizeof st->w);
}

/* Whether the KS_GRAPHS row of the instance reads DROPPED at the snapshot. Its model is then gone for the check, and
 * purge removes it. */
static cn_status instance_dead(struct txn *txn, const struct run_ctx *ctx, struct store_iter *it, uint64_t graph,
                               bool *dead)
{
    struct store_key low, high;
    store_key_ids(&low, FMT_KS_GRAPHS, (const uint64_t[]){graph, 0}, 2);
    store_key_ids(&high, FMT_KS_GRAPHS, (const uint64_t[]){graph, 1}, 2);
    *dead = false;
    cn_status status =
        store_iter_open(it, txn, ctx, FMT_KS_GRAPHS, graph, 0, store_key_slice(&low), store_key_slice(&high), nullptr);
    if (status != CN_OK) return status;
    const struct store_rows *rows = nullptr;
    status = store_iter_next_rows(it, &rows);
    if (status == CN_OK && rows->n > 0) {
        const struct store_row *row = &rows->row[0];
        struct fmt_graphs_row grow;
        base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
        if (row->value_is_lob || !fmt_graphs_row_decode(&cur, &grow) || cur.p != cur.end)
            status = CN_ERR_CORRUPT_PAGE;
        else
            *dead = (grow.flags & FMT_GRAPHS_DROPPED) != 0;
    }
    store_iter_close(it);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status check_call(struct check *st, struct txn *txn, const struct run_ctx *ctx, uint64_t graph, uint32_t rows,
                            struct store_iter *iters, store_check_sink_fn *sink, void *sink_ctx, bool *done)
{
    st->it = iters;
    st->txn = txn;
    st->ctx = ctx;
    st->run = *ctx;
    st->graph = graph;
    st->sink = sink;
    st->sink_ctx = sink_ctx;
    st->rows = rows;
    if (!st->dead_known) {
        CN_TRY(instance_dead(txn, ctx, iters, graph, &st->dead));
        st->dead_known = true;
    }
    if (st->dead) {
        *done = true;
        return CN_OK;
    }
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
        if (st->vs.open) sort_close(&st->vst);
        return status;
    }
    *done = true;
    return CN_OK;
}

cn_status store_check_graph(struct txn *txn, const struct run_ctx *ctx, uint64_t graph, uint32_t rows,
                            struct store_check *check, struct store_iter *iters, store_check_sink_fn *sink,
                            void *sink_ctx, bool *done)
{
    mem_slab *held = (mem_slab *)(void *)check->opaque;
    *done = false;
    if (rows == 0) return CN_ERR_ARGUMENT;
    if (held->ptr == nullptr) {
        CN_TRY(mem_slab_get(ctx->runtime, ctx->account, held));
        memset(held->ptr, 0, sizeof(struct check));
    }
    cn_status status = check_call(held->ptr, txn, ctx, graph, rows, iters, sink, sink_ctx, done);
    if (*done || (status != CN_OK && status != CN_PENDING)) {
        mem_slab_put(ctx->runtime, ctx->account, *held);
        *held = (mem_slab){nullptr};
    }
    return status;
}
