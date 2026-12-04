/* CN_CHECK_PAGES of the whole database: tree walks and space-map claims, swept against the allocated runs. */
#include <stdatomic.h>
#include <string.h>

#include "sort.h"
#include "store_internal.h"
#include "txn_internal.h"

enum : uint32_t {
    CP_SORT_SLABS = SORT_SLABS_MIN,
    CP_STEP_PAGES = 64,
    CP_CLAIM_BYTES = 9,
    CP_TREEDIR_KEY = 20, /* tag of KS_TREEDIR, the tree's tag, graph, index */
    CP_STAGED_KEY = 26,
    CP_OWNER_KEY = 10,
    CP_VALUE_MAX = 64,
};

enum cp_phase : uint8_t { CP_META, CP_DELTA, CP_TREEDIR, CP_FREED, CP_STAGED, CP_SM, CP_SORT, CP_MERGE, CP_DONE };
enum cp_claim : uint8_t { CLAIM_TREE = 1, CLAIM_LOB, CLAIM_SM, CLAIM_HEADER, CLAIM_FREED, CLAIM_STAGED };
enum cp_walk : uint8_t { WALK_TREE, WALK_LOB };

/* The writers, publications and maintenance the allocation comparison depends on: pages of a live writer, of a commit or
 * of a staging owner appear in the space map but not in the walked trees, and a drain, trim, release or checkpoint
 * moves pages between the map and the trees while the pass runs. */
struct cp_stamp {
    uint64_t bound, published, owner, epoch, fold, release;
};

struct cp_state {
    struct txn_mgr *mgr;
    struct cp_stamp start, walk;
    _Atomic uint64_t *fold;
    struct bt_check walk_bt;
    struct bt_cursor cur;
    struct sm_check_cursor sm_map, sm_run;
    struct sorter sst;
    struct run_ctx run;
    struct bt_tree *meta, *delta;
    buf_pool *pool;
    struct sm *map;
    const struct store *store;
    store_check_sink_fn *sink;
    void *sink_ctx;
    struct store_check_problem prob;
    struct fmt_tree_ref ref;
    struct fmt_lob lob;
    uint8_t row_key[FMT_KEY_MAX];
    uint32_t row_key_len;
    uint8_t row_val[CP_VALUE_MAX];
    uint32_t row_val_len;
    uint8_t after[FMT_KEY_MAX];
    uint32_t after_len;
    uint64_t arrival;
    uint64_t cend, p, rs, re, cl_start, cl_end;
    uint32_t tree_id;
    uint16_t keyspace;
    uint8_t phase, mode, visit_kind;
    bool begun, walking, row_seen, parked, paused, bad, cl_valid, claims_done, run_valid, runs_done;
    bool sorted, quiet, inexact, volatile_walk;
};
static_assert(sizeof(struct cp_state) <= MEM_SLAB_BYTES);

static uint64_t be64_at(const uint8_t *p)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val = (val << 8) | p[i];
    return val;
}

static uint64_t le64_at(const uint8_t *p)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val |= (uint64_t)p[i] << (8 * i);
    return val;
}

static void put_be64(uint8_t *p, uint64_t val)
{
    for (uint32_t i = 0; i < 8; i++) p[i] = (uint8_t)(val >> (56 - 8 * i));
}

static void put_le64(uint8_t *p, uint64_t val)
{
    for (uint32_t i = 0; i < 8; i++) p[i] = (uint8_t)(val >> (8 * i));
}

static uint8_t store_kind(uint8_t bt_kind)
{
    switch (bt_kind) {
    case BT_CHECK_ORDER: return STORE_CHECK_ORDER;
    case BT_CHECK_BOUND: return STORE_CHECK_BOUND;
    case BT_CHECK_COUNT: return STORE_CHECK_COUNT;
    case BT_CHECK_PAGES: return STORE_CHECK_PAGE_COUNT;
    default: return STORE_CHECK_CORRUPT;
    }
}

/* Returns whether no writer held a transaction id, the state the comparison needs at the start. */
static bool stamp_take(struct cp_state *st, struct cp_stamp *out)
{
    uint64_t oldest = 0;
    txn_ckpt_capture(st->mgr, &out->bound, &oldest);
    out->published = atomic_load_explicit(&st->mgr->published_csn, memory_order_acquire);
    out->owner = atomic_load_explicit(&st->mgr->next_owner, memory_order_acquire);
    out->epoch = buf_epoch(st->pool, sm_slot(st->map));
    out->fold = atomic_load_explicit(st->fold, memory_order_acquire);
    out->release = sm_release_gen(st->map);
    return oldest == out->bound;
}

static bool stamp_same(const struct cp_stamp *a, const struct cp_stamp *b)
{
    return a->bound == b->bound && a->published == b->published && a->owner == b->owner && a->epoch == b->epoch &&
           a->fold == b->fold && a->release == b->release;
}

static cn_status report(struct cp_state *st, uint8_t kind, uint64_t page, uint16_t keyspace, cn_status status,
                        int64_t expected, int64_t found, cn_slice key)
{
    // Pages of a volatile walk may be freed and reused while it reads them: a finding stands only if nothing moved.
    if (st->volatile_walk) {
        struct cp_stamp now;
        stamp_take(st, &now);
        if (!stamp_same(&now, &st->walk)) {
            st->inexact = true;
            return CN_OK;
        }
    }
    st->bad = st->bad || kind == STORE_CHECK_CORRUPT;
    st->prob = (struct store_check_problem){.kind = kind,
                                            .keyspace = keyspace,
                                            .status = status,
                                            .subject = page,
                                            .expected = expected,
                                            .found = found,
                                            .key = key,
                                            .page = true};
    cn_status out = st->sink(st->sink_ctx, &st->prob);
    if (out != CN_PENDING) return out;
    st->paused = true;
    return CN_OK;
}

static cn_status bt_sink(void *ctx, const struct bt_check_problem *problem)
{
    struct cp_state *st = ctx;
    return report(st, store_kind(problem->kind), problem->page, st->keyspace, problem->status,
                  (int64_t)problem->expected, (int64_t)problem->found, problem->key);
}

static cn_status claim(struct cp_state *st, uint64_t start, uint64_t n, uint8_t kind)
{
    uint8_t key[8], payload[CP_CLAIM_BYTES];
    put_be64(key, start);
    put_le64(payload, n);
    payload[8] = kind;
    const uint64_t seq = ((uint64_t)kind << 48) | st->arrival++;
    bool stored = false;
    CN_TRY(sort_add(&st->sst, key, 8, seq, payload, CP_CLAIM_BYTES, &stored));
    while (!stored) {
        for (bool done = false; !done;) CN_TRY(sort_spill_step(&st->sst, &done));
        CN_TRY(sort_add(&st->sst, key, 8, seq, payload, CP_CLAIM_BYTES, &stored));
    }
    return CN_OK;
}

static cn_status visit_page(void *ctx, uint64_t page, uint32_t tree_id)
{
    struct cp_state *st = ctx;
    (void)tree_id;
    return claim(st, page, 1, st->visit_kind);
}

static cn_status row_next(struct cp_state *st, uint16_t tag, bool *found)
{
    const uint8_t prefix[2] = {(uint8_t)(tag >> 8), (uint8_t)tag};
    *found = false;
    cn_status status = st->row_seen
                           ? bt_seek(&st->cur, st->pool, st->map, st->meta, (cn_slice){st->after, st->after_len}, BT_GT)
                           : bt_seek(&st->cur, st->pool, st->map, st->meta, (cn_slice){prefix, 2}, BT_GE);
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    cn_slice key, val;
    bool lob = false;
    status = bt_entry(&st->cur, &key, &val, &lob);
    if (status == CN_OK && (key.len < 2 || key.ptr[0] != prefix[0] || key.ptr[1] != prefix[1])) status = CN_EOF;
    if (status == CN_OK && (lob || val.len > CP_VALUE_MAX || key.len > FMT_KEY_MAX)) status = CN_ERR_CORRUPT_PAGE;
    if (status == CN_OK) {
        memcpy(st->row_key, key.ptr, key.len);
        st->row_key_len = (uint32_t)key.len;
        memcpy(st->row_val, val.ptr, val.len);
        st->row_val_len = (uint32_t)val.len;
        memcpy(st->after, key.ptr, key.len);
        st->after_len = (uint32_t)key.len;
        st->row_seen = true;
        *found = true;
    }
    bt_cursor_close(&st->cur);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status owner_published(struct cp_state *st, const uint8_t *owner, bool *out)
{
    uint8_t key[CP_OWNER_KEY] = {(uint8_t)(FMT_KS_OWNER >> 8), (uint8_t)FMT_KS_OWNER};
    memcpy(key + 2, owner, 8);
    *out = false;
    cn_status status = bt_seek(&st->cur, st->pool, st->map, st->meta, (cn_slice){key, CP_OWNER_KEY}, BT_GE);
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    cn_slice got, val;
    bool lob = false;
    status = bt_entry(&st->cur, &got, &val, &lob);
    bt_cursor_close(&st->cur);
    CN_TRY(status);
    *out = got.len == CP_OWNER_KEY && memcmp(got.ptr, key, CP_OWNER_KEY) == 0;
    return CN_OK;
}

static void walk_start(struct cp_state *st, enum cp_walk mode, uint32_t tree_id, uint16_t keyspace)
{
    memset(&st->walk_bt, 0, sizeof st->walk_bt);
    st->mode = mode;
    st->tree_id = tree_id;
    st->keyspace = keyspace;
    st->visit_kind = mode == WALK_LOB ? CLAIM_LOB : CLAIM_TREE;
    st->walking = true;
    if (mode == WALK_LOB) stamp_take(st, &st->walk);
}

/* A large value's pages come from a freed row, which a release may free while the walk reads them. */
static cn_status walk_once(struct cp_state *st, bool *done)
{
    st->volatile_walk = st->mode == WALK_LOB;
    cn_status status = st->mode == WALK_LOB
                           ? bt_check_lob(st->pool, st->map, &st->lob, CP_STEP_PAGES, &st->walk_bt, visit_page, bt_sink,
                                          st, done)
                           : bt_check_tree(st->pool, st->map, &st->ref, st->tree_id, st->keyspace, CP_STEP_PAGES,
                                           &st->walk_bt, visit_page, bt_sink, st, done);
    st->volatile_walk = false;
    return status;
}

static cn_status step_tree_phase(struct cp_state *st, struct bt_tree *tree, uint32_t tree_id, uint8_t next)
{
    if (!st->walking) {
        st->ref = bt_tree_ref(tree);
        walk_start(st, WALK_TREE, tree_id, 0);
    }
    bool done = false;
    CN_TRY(walk_once(st, &done));
    if (done) {
        st->walking = false;
        st->phase = next;
    }
    return CN_OK;
}

static cn_status step_treedir(struct cp_state *st)
{
    if (st->walking) {
        bool done = false;
        CN_TRY(walk_once(st, &done));
        if (done) st->walking = false;
        return CN_OK;
    }
    bool found = false;
    CN_TRY(row_next(st, FMT_KS_TREEDIR, &found));
    if (!found) {
        st->row_seen = false;
        st->phase = CP_FREED;
        return CN_OK;
    }
    const cn_slice key = {st->row_key, st->row_key_len};
    struct fmt_tree_ref ref;
    base_cursor cur = {st->row_val, st->row_val + st->row_val_len};
    if (st->row_key_len != CP_TREEDIR_KEY || !fmt_tree_ref_decode(&cur, &ref) || cur.p != cur.end)
        return report(st, STORE_CHECK_CORRUPT, 0, FMT_KS_TREEDIR, CN_ERR_CORRUPT_PAGE, 0, 0, key);
    st->ref = ref;
    walk_start(st, WALK_TREE, base_crc32c(0, st->row_key, CP_TREEDIR_KEY),
               (uint16_t)((st->row_key[2] << 8) | st->row_key[3]));
    return CN_OK;
}

static cn_status step_freed(struct cp_state *st)
{
    if (st->walking) {
        bool done = false;
        CN_TRY(walk_once(st, &done));
        if (done) st->walking = false;
        return CN_OK;
    }
    bool found = false;
    CN_TRY(row_next(st, FMT_KS_FREED, &found));
    if (!found) {
        st->row_seen = false;
        st->phase = CP_STAGED;
        return CN_OK;
    }
    struct fmt_freed_row row;
    base_cursor cur = {st->row_val, st->row_val + st->row_val_len};
    if (!fmt_freed_row_decode(&cur, &row) || cur.p != cur.end)
        return report(st, STORE_CHECK_CORRUPT, 0, FMT_KS_FREED, CN_ERR_CORRUPT_PAGE, 0, 0,
                      (cn_slice){st->row_key, st->row_key_len});
    if (row.kind == FMT_FREED_RUN) return claim(st, row.start_page, row.n_pages, CLAIM_FREED);
    st->lob = row.lob;
    walk_start(st, WALK_LOB, 0, 0);
    return CN_OK;
}

static cn_status step_staged(struct cp_state *st)
{
    bool found = false;
    CN_TRY(row_next(st, FMT_KS_STAGED, &found));
    if (!found) {
        if (st->map->first_page > 0) CN_TRY(claim(st, 0, st->map->first_page, CLAIM_HEADER));
        st->row_seen = false;
        st->phase = CP_SM;
        return CN_OK;
    }
    if (st->row_key_len != CP_STAGED_KEY || st->row_val_len != 8) return CN_OK;
    bool published = false;
    CN_TRY(owner_published(st, st->row_key + 2, &published));
    if (published) return CN_OK;
    return claim(st, be64_at(st->row_key + 18), le64_at(st->row_val), CLAIM_STAGED);
}

/* Runs fn with the volatile flag set: its reports go through the movement check of report. */
static cn_status volatile_call(struct cp_state *st, cn_status (*fn)(struct cp_state *))
{
    st->volatile_walk = true;
    cn_status status = fn(st);
    st->volatile_walk = false;
    return status;
}

static cn_status sm_body(struct cp_state *st)
{
    bool done = false;
    st->visit_kind = CLAIM_SM;
    cn_status status = sm_check_pages(st->map, &st->sm_map, visit_page, st, &done);
    if (status == CN_ERR_CORRUPT_PAGE)
        return report(st, STORE_CHECK_CORRUPT, st->sm_map.corrupt_page, 0, CN_ERR_CORRUPT_PAGE, 0, 0,
                      (cn_slice){nullptr, 0});
    CN_TRY(status);
    if (done) st->phase = CP_SORT;
    return CN_OK;
}

static cn_status step_sm(struct cp_state *st)
{
    if (!st->sm_map.started) stamp_take(st, &st->walk);
    return volatile_call(st, sm_body);
}

static cn_status claim_next(struct cp_state *st)
{
    cn_slice key, payload;
    cn_status status = sort_next(&st->sst, &key, &payload);
    if (status == CN_EOF) {
        st->claims_done = true;
        st->cl_valid = false;
        return CN_OK;
    }
    CN_TRY(status);
    st->cl_start = be64_at(key.ptr);
    st->cl_end = st->cl_start + le64_at(payload.ptr);
    st->cl_valid = true;
    return CN_OK;
}

static cn_status runs_body(struct cp_state *st)
{
    uint64_t first = 0, n = 0;
    bool found = false;
    cn_status status = sm_check_runs(st->map, &st->sm_run, &first, &n, &found);
    if (status == CN_ERR_CORRUPT_PAGE) {
        CN_TRY(report(st, STORE_CHECK_CORRUPT, st->sm_run.corrupt_page, 0, CN_ERR_CORRUPT_PAGE, 0, 0,
                      (cn_slice){nullptr, 0}));
    } else {
        CN_TRY(status);
    }
    if (found) {
        st->rs = first;
        st->re = first + n;
        st->run_valid = true;
    } else if (status == CN_OK) {
        st->runs_done = true;
        st->run_valid = false;
    }
    return CN_OK;
}

static cn_status run_next(struct cp_state *st)
{
    return volatile_call(st, runs_body);
}

static cn_status step_sort(struct cp_state *st)
{
    bool ready = false;
    CN_TRY(sort_finish_step(&st->sst, &ready));
    if (!ready) return CN_OK;
    st->p = st->cend = 0;
    st->cl_valid = st->claims_done = st->run_valid = st->runs_done = false;
    stamp_take(st, &st->walk);
    st->phase = CP_MERGE;
    return CN_OK;
}

/* The allocation comparison may report only while nothing changed since the first call: no commit, no writer began or
 * took a staging owner, no drain, trim, release or checkpoint ran, no writer was live at the start, and no edit holds a
 * pending free, since its pages are allocated yet named by no row. Checked before each report; once false it stays
 * false. */
/* A drain, trim or purge between two of its steps holds pages it freed that no row names yet. */
static bool maintenance_held(const struct cp_state *st)
{
    for (uint32_t i = 0; i < st->store->n_claims; i++)
        if (atomic_load(&st->store->claims[i].state) != 0) return true;
    return sm_frees_held(st->map) != 0;
}

static bool allocation_exact(struct cp_state *st)
{
    if (!st->inexact) {
        struct cp_stamp now;
        stamp_take(st, &now);
        st->inexact = !st->quiet || !stamp_same(&now, &st->start) || maintenance_held(st);
    }
    return !st->inexact;
}

static cn_status inexact_row(struct cp_state *st)
{
    st->prob = (struct store_check_problem){.kind = STORE_CHECK_INEXACT};
    cn_status out = st->sink(st->sink_ctx, &st->prob);
    if (out != CN_PENDING) return out;
    st->paused = true;
    return CN_OK;
}

static cn_status step_merge(struct cp_state *st)
{
    if (!st->cl_valid && !st->claims_done) CN_TRY(claim_next(st));
    while (st->cl_valid && st->cl_start <= st->p) {
        if (st->cl_start < st->cend && allocation_exact(st))
            CN_TRY(report(st, STORE_CHECK_DUPLICATE, st->cl_start, 0, CN_OK, 1, 2, (cn_slice){nullptr, 0}));
        if (st->cl_end > st->cend) st->cend = st->cl_end;
        CN_TRY(claim_next(st));
    }
    while (st->run_valid && st->re <= st->p) st->run_valid = false;
    if (!st->run_valid && !st->runs_done) CN_TRY(run_next(st));
    while (st->run_valid && st->re <= st->p) st->run_valid = false;
    const bool in_run = st->run_valid && st->rs <= st->p && st->p < st->re;
    const bool in_claim = st->p < st->cend;
    uint64_t q = UINT64_MAX;
    if (st->cl_valid) q = st->cl_start;
    if (in_claim && st->cend < q) q = st->cend;
    if (st->run_valid) {
        const uint64_t edge = in_run ? st->re : st->rs;
        if (edge < q) q = edge;
    }
    if (q == UINT64_MAX) {
        st->phase = CP_DONE;
        if (st->inexact) CN_TRY(inexact_row(st));
        return CN_OK;
    }
    if (q > st->p && !st->bad && (in_run != in_claim) && allocation_exact(st)) {
        if (in_run)
            CN_TRY(report(st, STORE_CHECK_UNREACHED, st->p, 0, CN_OK, (int64_t)(q - st->p), 0, (cn_slice){nullptr, 0}));
        else
            CN_TRY(
                report(st, STORE_CHECK_UNALLOCATED, st->p, 0, CN_OK, (int64_t)(q - st->p), 0, (cn_slice){nullptr, 0}));
    }
    if (q > st->p) st->p = q;
    return CN_OK;
}

static cn_status unit(struct cp_state *st)
{
    switch (st->phase) {
    case CP_META: return step_tree_phase(st, st->meta, BT_TREE_ID_META, CP_DELTA);
    case CP_DELTA: return step_tree_phase(st, st->delta, BT_TREE_ID_DELTA, CP_TREEDIR);
    case CP_TREEDIR: return step_treedir(st);
    case CP_FREED: return step_freed(st);
    case CP_STAGED: return step_staged(st);
    case CP_SM: return step_sm(st);
    case CP_SORT: return step_sort(st);
    case CP_MERGE: return step_merge(st);
    default: return CN_OK;
    }
}

static cn_status park(struct cp_state *st)
{
    if (st->sorted && !st->parked) {
        CN_TRY(sort_park(&st->sst));
        st->parked = true;
    }
    return CN_OK;
}

/* Under the exclusive gate, as drain's first step freezes its view: a current view freezes where it stands, so the pages
 * the walk reaches are immutable and stay allocated while the transaction holds the view. A frozen view needs nothing. */
/* false when the view was frozen before: it is older than the space map the pass compares it with. */
static bool freeze_view(struct txn *txn)
{
    const struct txn_env *env = txn_env(txn);
    sch_gate_freeze(env->gate);
    const bool current = !txn_view(txn)->frozen;
    if (current) {
        const uint8_t slot = sm_slot(env->sm);
        buf_epoch_advance(env->pool, slot);
        txn_view_publish(txn->mgr, buf_epoch(env->pool, slot));
    }
    sch_gate_release(env->gate);
    return current;
}

static cn_status pages_call(struct cp_state *st, struct txn *txn, uint32_t rows, bool *done)
{
    if (!st->begun) {
        const bool current = freeze_view(txn);
        const struct txn_env *env = txn_env(txn);
        struct view *view = txn_view(txn);
        st->begun = true;
        st->mgr = txn->mgr;
        st->pool = env->pool;
        st->map = env->sm;
        st->store = env->store;
        st->fold = env->fold_gen;
        // Another referenced view, a reader or a maintenance step's pin, keeps pages allocated that this view does not reach.
        uint64_t epochs[2];
        st->quiet = current && stamp_take(st, &st->start) && txn_view_epochs(st->mgr, epochs, 2) <= 1 && !maintenance_held(st);
        st->meta = view->meta;
        st->delta = view->delta;
        st->phase = CP_META;
        const struct sort_spec spec = {.slabs = CP_SORT_SLABS, .prefix_len = 8, .limit = UINT64_MAX};
        CN_TRY(sort_open(&st->sst, &st->run, &spec));
        st->sorted = true;
    }
    if (st->parked) {
        CN_TRY(sort_unpark(&st->sst, CP_SORT_SLABS));
        st->parked = false;
    }
    for (uint32_t budget = rows; budget > 0; budget--) {
        cn_status status = unit(st);
        if (status == CN_WAIT || status == CN_PENDING) {
            CN_TRY(park(st));
            return status == CN_WAIT ? CN_OK : CN_PENDING;
        }
        CN_TRY(status);
        if (st->paused) {
            st->paused = false;
            CN_TRY(park(st));
            return CN_PENDING;
        }
        if (st->phase == CP_DONE) {
            *done = true;
            return CN_OK;
        }
    }
    return park(st);
}

static void release(struct cp_state *st, const struct run_ctx *ctx, struct store_check_pages *check)
{
    if (st->sorted) sort_close(&st->sst);
    st->sorted = false;
    mem_slab_put(ctx->runtime, ctx->account, check->slab);
    check->slab = (mem_slab){nullptr};
}

cn_status store_check_pages(struct txn *txn, const struct run_ctx *ctx, uint32_t rows, struct store_check_pages *check,
                            store_check_sink_fn *sink, void *sink_ctx, bool *done)
{
    *done = false;
    if (rows == 0) return CN_ERR_ARGUMENT;
    if (check->slab.ptr == nullptr) {
        CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &check->slab));
        memset(check->slab.ptr, 0, MEM_SLAB_BYTES);
    }
    struct cp_state *st = check->slab.ptr;
    st->run = *ctx;
    st->sink = sink;
    st->sink_ctx = sink_ctx;
    cn_status status = pages_call(st, txn, rows, done);
    if (*done || (status != CN_OK && status != CN_PENDING)) release(st, ctx, check);
    return status;
}

cn_status store_check_next_graph(struct txn *txn, uint64_t from, uint64_t *graph, bool *found)
{
    const struct txn_env *env = txn_env(txn);
    struct view *view = txn_view(txn);
    struct bt_cursor cur;
    uint64_t best = 0;
    *found = false;
    struct store_key low;
    store_key_tag(&low, FMT_KS_GRAPHS);
    store_key_u64(&low, from);
    store_key_u64(&low, 0);
    cn_status status = bt_seek(&cur, env->pool, env->sm, view->delta, store_key_slice(&low), BT_GE);
    if (status == CN_OK) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&cur, &key, &val, &lob);
        if (status == CN_OK && key.len >= 10 && key.ptr[0] == (uint8_t)(FMT_KS_GRAPHS >> 8) &&
            key.ptr[1] == (uint8_t)FMT_KS_GRAPHS) {
            best = be64_at(key.ptr + 2);
            *found = true;
        }
    }
    bt_cursor_close(&cur);
    if (status != CN_OK && status != CN_EOF) return status;
    struct store_key dir;
    store_key_treedir(&dir, FMT_KS_GRAPHS, from, 0);
    status = bt_seek(&cur, env->pool, env->sm, view->meta, store_key_slice(&dir), BT_GE);
    if (status == CN_OK) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&cur, &key, &val, &lob);
        if (status == CN_OK && key.len >= 12 && key.ptr[0] == (uint8_t)(FMT_KS_TREEDIR >> 8) &&
            key.ptr[1] == (uint8_t)FMT_KS_TREEDIR && key.ptr[2] == (uint8_t)(FMT_KS_GRAPHS >> 8) &&
            key.ptr[3] == (uint8_t)FMT_KS_GRAPHS) {
            const uint64_t inst = be64_at(key.ptr + 4);
            if (!*found || inst < best) best = inst;
            *found = true;
        }
    }
    bt_cursor_close(&cur);
    if (status == CN_EOF) status = CN_OK;
    if (*found) *graph = best;
    return status;
}
