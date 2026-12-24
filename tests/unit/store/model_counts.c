/* Exact counts against scans, property sets, the index-maintenance contract and writes resumed after a pending freeze,
 * over a real delta and transaction manager with a commit that stands in for ckpt's. */
#include <stdio.h>
#include <string.h>

#include "store_internal.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100, NODE_INDEX = 950, REL_INDEX = 951, KEY_VALUE = 7002 };
/* No other store test registers this kind, and the table is set once per process. */
enum : uint8_t { IDX_KIND = 6 };

static struct txn_test fixture;

static cn_status test_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    return txn_test_publish((struct txn_test *)(void *)ckpt, txn);
}

/* A body runs in one turn, so it waits for the interning task, on another worker, by spinning. */
static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) cn_test_yield();
}

/* A freezer marks the gate pending first (sch_gate_freeze), and every edit begin then returns CN_WAIT until it leaves.
 * The test raises the mark itself while no edit is open, which is where a real freezer would take the gate. */
static uint32_t freeze_hits;

static void freeze_raise(void)
{
    atomic_store(&fixture.b.s.gate.freeze_pending, 1);
}

static void freeze_lower(void)
{
    atomic_store(&fixture.b.s.gate.freeze_pending, 0);
}

static void resume(const struct sch_wait_desc *wait)
{
    if (wait->word != &fixture.b.s.gate.freeze_pending) {
        spin(wait);
        return;
    }
    freeze_hits++;
    freeze_lower();
}

/* The write call numbered freeze_call meets a pending freeze at its first edit begin. */
static uint32_t call_no, freeze_call;

static void before_call(void)
{
    if (++call_no == freeze_call) freeze_raise();
}

static struct txn *begin_stmt(void)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(fixture.mgr, 0, nullptr, 1, &txn) != CN_OK) return nullptr;
    if (txn_stmt_begin(txn, true, &stmt_no) != CN_OK || store_stmt_open(txn, &fixture.b.ctx) != CN_OK) return nullptr;
    return txn;
}

static struct txn *reader(void)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(fixture.mgr, TXN_READ_ONLY, nullptr, 1, &txn) != CN_OK) return nullptr;
    return txn_stmt_begin(txn, false, &stmt_no) == CN_OK ? txn : nullptr;
}

static bool end_commit(struct txn *txn)
{
    return txn_stmt_end(txn, CN_OK) == CN_OK && txn_test_commit(&fixture, txn) == CN_OK;
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, (uint32_t)strlen(name)}};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, kind, 0, 0, &val, 1, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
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

/* ---- the write calls, each run to its end ---- */

static cn_status node_create(struct txn *txn, uint64_t label_set, uint64_t *node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_node_create(txn, &wst, &wait, G, label_set, node)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status node_delete(struct txn *txn, uint64_t node, bool detach)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_node_delete(txn, &wst, &wait, G, node, detach)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status set_labels(struct txn *txn, uint64_t node, uint64_t label_set)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_node_set_labels(txn, &wst, &wait, G, node, label_set)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status prop_set(struct txn *txn, const struct store_owner *owner, uint64_t prop, const val_ref *value)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_prop_set(txn, &wst, &wait, owner, prop, value)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status rel_create(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_rel_create(txn, &wst, &wait, G, src, type, dst, rel)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status rel_delete(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, uint64_t rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_rel_delete(txn, &wst, &wait, G, src, type, dst, rel)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status quad_put(struct txn *txn, const uint64_t spog[4], bool *was_new)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_quad_put(txn, &wst, &wait, G, spog, was_new)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status quad_del(struct txn *txn, const uint64_t spog[4], bool *existed)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_quad_del(txn, &wst, &wait, G, spog, existed)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status graph_op(struct txn *txn, uint64_t named_graph, uint8_t action)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    before_call();
    while ((status = store_named_graph_op(txn, &wst, &wait, G, named_graph, action, false)) == CN_WAIT) resume(&wait);
    return status;
}

static cn_status index_flush(struct txn *txn)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_index_flush(txn, &wst, &wait, &fixture.b.ctx)) == CN_WAIT) resume(&wait);
    return status;
}

/* ---- fixture ---- */

/* Labels A, B, C and their eight label sets by bit mask, types T and U, properties p and q and their sets. */
static struct {
    uint64_t label[3], type[2], p, q;
    uint64_t set[8];
    uint64_t pset_p, pset_q, pset_pq;
} names;

/* The default graph in a system transaction, as ckpt_create makes it, then graph G and the names. */
static bool setup(void)
{
    struct sch_wait_desc wait = {0};
    struct store_wstate wst = {0};
    const cn_slice dname = {(const uint8_t *)"default", 7}, gname = {(const uint8_t *)"g", 1};
    const struct base_src dsrc = base_src_slice(&dname), gsrc = base_src_slice(&gname);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    if (txn_system_begin(fixture.mgr, &sys) != CN_OK || txn_stmt_begin(sys, true, &sys_stmt) != CN_OK ||
        store_graph_create(sys, &wst, &wait, &dsrc, 1) != CN_OK || txn_stmt_end(sys, CN_OK) != CN_OK ||
        txn_test_publish(&fixture, sys) != CN_OK)
        return false;
    txn_system_end(sys);
    memset(&wst, 0, sizeof wst);
    struct txn *txn = begin_stmt();
    if (txn == nullptr) return false;
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    if (status != CN_OK || !end_commit(txn)) return false;

    txn = begin_stmt();
    if (txn == nullptr) return false;
    names.label[0] = name_id(txn, FMT_NAME_LABEL, "A");
    names.label[1] = name_id(txn, FMT_NAME_LABEL, "B");
    names.label[2] = name_id(txn, FMT_NAME_LABEL, "C");
    names.type[0] = name_id(txn, FMT_NAME_RTYPE, "T");
    names.type[1] = name_id(txn, FMT_NAME_RTYPE, "U");
    names.p = name_id(txn, FMT_NAME_PROPERTY, "p");
    names.q = name_id(txn, FMT_NAME_PROPERTY, "q");
    bool ok = names.label[0] != 0 && names.label[0] < names.label[1] && names.label[1] < names.label[2] &&
              names.type[0] != 0 && names.type[1] != 0 && names.p != 0 && names.p < names.q;
    for (uint32_t mask = 1; ok && mask < 8; mask++) {
        uint64_t ids[3] = {0};
        uint32_t n = 0;
        for (uint32_t i = 0; i < 3; i++)
            if ((mask >> i & 1) != 0) ids[n++] = names.label[i];
        names.set[mask] = set_id(txn, FMT_NAME_LABEL_SET, ids, n);
        ok = names.set[mask] != 0;
    }
    // Every property set that the scenario reaches exists already, so no write there waits for interning.
    names.pset_p = set_id(txn, FMT_NAME_PROP_SET, &names.p, 1);
    names.pset_q = set_id(txn, FMT_NAME_PROP_SET, &names.q, 1);
    names.pset_pq = set_id(txn, FMT_NAME_PROP_SET, (const uint64_t[]){names.p, names.q}, 2);
    return ok && names.pset_p != 0 && names.pset_q != 0 && names.pset_pq != 0 && end_commit(txn);
}

/* ---- the recording index ---- */

enum : uint32_t { LOG_MAX = 32 };
enum : int64_t { NONE = INT64_MIN };

/* One change as on_change completed it. */
struct change_rec {
    uint64_t index, owner, prop;
    int64_t old_v, new_v;
};

static struct change_rec change_log[LOG_MAX];
static uint32_t n_log, n_drops, inst_no, freeze_install, change_no, freeze_after;
static uint64_t spill_bytes;
static bool resuming;

/* The statement state of the index: a stream that it fills as a token stream would. */
struct idx_state {
    struct tmp_stream stream;
    bool open;
};
static_assert(sizeof(struct idx_state) <= sizeof(struct store_index_stmt));

static cn_status idx_prepare(struct txn *, const struct cat_index *, const val_ref *, struct store_index_stmt *,
                             struct sch_wait_desc *, struct store_index_prep *)
{
    return CN_OK;
}

/* Entries keyed by value, then by owner: a change deletes the old entry and puts the new one, each in its own
 * install. */
static cn_status idx_change(struct txn *txn, const struct cat_index *def, const struct store_owner *owner,
                            uint64_t prop, const val_ref *old_v, const val_ref *new_v, struct store_index_stmt *stmt,
                            const struct run_ctx *, struct store_wstate *wst, struct sch_wait_desc *wait,
                            struct store_index_prep *prep)
{
    const val_ref *todo[2];
    bool del[2];
    uint32_t n = 0;
    if (old_v != nullptr) todo[n] = old_v, del[n++] = true;
    if (new_v != nullptr) todo[n] = new_v, del[n++] = false;
    const uint64_t who = owner->kind == FMT_TAG_RELATIONSHIP ? owner->rel_id : owner->node;
    static const val_ref one = {.tag = FMT_TAG_INTEGER, .u.i = 1};
    for (uint32_t i = prep->done; i < n; i++) {
        if (todo[i]->tag != FMT_TAG_INTEGER) return CN_ERR_TYPE;
        if (!resuming && ++inst_no == freeze_install) freeze_raise();
        struct store_key key;
        store_key_ids(&key, FMT_KS_VEC_LIST, (const uint64_t[]){def->graph, def->id, prop, (uint64_t)todo[i]->u.i, who},
                      5);
        const cn_status status = del[i] ? store_del(txn, wst, wait, store_key_slice(&key))
                                        : store_put(txn, wst, wait, store_key_slice(&key), &one);
        resuming = status == CN_WAIT;
        CN_TRY(status);
        memset(wst, 0, sizeof *wst);
        prep->done++;
    }
    struct idx_state *state = (struct idx_state *)(void *)stmt->state;
    static const uint8_t filler[4096];
    for (uint64_t left = spill_bytes; left != 0; left -= sizeof filler) {
        if (!state->open) CN_TRY(tmp_stream_create(&fixture.b.ctx, TMP_FORWARD, &state->stream));
        state->open = true;
        CN_TRY(tmp_stream_append(&state->stream, (cn_slice){filler, sizeof filler}));
    }
    CN_ASSERT(n_log < LOG_MAX);
    change_log[n_log++] = (struct change_rec){.index = def->id,
                                              .owner = who,
                                              .prop = prop,
                                              .old_v = old_v == nullptr ? NONE : old_v->u.i,
                                              .new_v = new_v == nullptr ? NONE : new_v->u.i};
    if (++change_no == freeze_after) freeze_raise();
    return CN_OK;
}

static cn_status idx_flush(struct txn *, const struct cat_index *, struct store_index_stmt *, const struct run_ctx *,
                           struct store_wstate *, struct sch_wait_desc *, bool *done)
{
    *done = true;
    return CN_OK;
}

static void idx_drop(struct store_index_stmt *stmt)
{
    struct idx_state *state = (struct idx_state *)(void *)stmt->state;
    n_drops++;
    tmp_stream_drop(&state->stream);
}

static const struct store_index_ops idx_ops = {idx_prepare, idx_change, idx_flush, idx_drop};

static struct cat_index node_def, rel_def;

static bool fx_start(void)
{
    if (txn_test_start_n(&fixture, 2, 0) != CN_OK) return false;
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    if (store_open(fixture.b.s.base.runtime, fixture.mgr, key, 4, 64, &store) != CN_OK || store_start(store) != CN_OK)
        return false;
    static bool ops_set;
    if (!ops_set && store_index_ops_set(IDX_KIND, &idx_ops) != CN_OK) return false;
    ops_set = true;
    fixture.env.store = store;
    fixture.env.commit = test_commit;
    fixture.env.stmt_clear = store_stmt_clear;
    return true;
}

static void fx_stop(void)
{
    store_close(fixture.env.store);
    txn_test_stop(&fixture);
}

/* ---- scans ---- */

static uint64_t be64(const uint8_t *ptr)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val = val << 8 | ptr[i];
    return val;
}

typedef void row_fn(void *ctx, cn_slice key);

/* Every visible row of graph G in keyspace tag (and index, when not 0), at txn's view. */
static bool scan(struct txn *txn, uint16_t tag, uint64_t index, row_fn *visit, void *ctx)
{
    static struct store_iter iter;
    struct store_key low;
    store_key_tag(&low, tag);
    store_key_u64(&low, G);
    if (index != 0) store_key_u64(&low, index);
    memset(&iter, 0, sizeof iter);
    if (store_iter_open(&iter, txn, &fixture.b.ctx, tag, G, index, store_key_slice(&low), (cn_slice){nullptr, 0},
                        nullptr) != CN_OK)
        return false;
    const struct store_rows *rows = nullptr;
    cn_status status = CN_OK;
    while ((status = store_iter_next_rows(&iter, &rows)) == CN_OK)
        for (uint32_t i = 0; i < rows->n; i++) visit(ctx, rows->row[i].key);
    store_iter_close(&iter);
    return status == CN_EOF;
}

/* ---- u_stats_exact_counts ---- */

enum : uint32_t { NODES_MAX = 256, RELS_MAX = 512, ROUNDS = 48, READERS = 6, QUADS = 36, SUBJECTS = 12 };

struct model {
    uint32_t n_nodes, n_rels;
    uint64_t quads; /* bit q: quad q of the 36 the test draws from */
    uint64_t node[NODES_MAX];
    uint8_t mask[NODES_MAX];
    struct model_rel {
        uint64_t src, dst, id;
        uint32_t type;
    } rel[RELS_MAX];
};

static void quad_of(uint32_t quad, uint64_t spog[4])
{
    static const uint64_t graphs[3] = {0, 30, 31};
    spog[0] = 1 + quad % 3;
    spog[1] = 10 + quad / 3 % 2;
    spog[2] = 20 + quad / 6 % 2;
    spog[3] = graphs[quad / 12];
}

/* The counts checked, in this order: nodes per label and in all, relationships per type and in all, and quads in all,
 * per predicate and per named graph. */
static void subjects(uint8_t stats[SUBJECTS], uint64_t first[SUBJECTS], uint64_t second[SUBJECTS])
{
    const uint8_t all_stats[SUBJECTS] = {STAT_NODES, STAT_NODES, STAT_NODES, STAT_NODES, STAT_RELS,  STAT_RELS,
                                         STAT_RELS,  STAT_QUADS, STAT_QUADS, STAT_QUADS, STAT_QUADS, STAT_QUADS};
    const uint64_t all_first[SUBJECTS] = {
        names.label[0], names.label[1], names.label[2], 0, names.type[0], names.type[1], 0, 0, 10, 11, 0, 0};
    const uint64_t all_second[SUBJECTS] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 30, 31};
    memcpy(stats, all_stats, sizeof all_stats);
    memcpy(first, all_first, sizeof all_first);
    memcpy(second, all_second, sizeof all_second);
}

static void model_counts(const struct model *model, int64_t counts[SUBJECTS])
{
    memset(counts, 0, SUBJECTS * sizeof *counts);
    for (uint32_t i = 0; i < model->n_nodes; i++) {
        for (uint32_t lbl = 0; lbl < 3; lbl++) counts[lbl] += model->mask[i] >> lbl & 1;
        counts[3]++;
    }
    for (uint32_t i = 0; i < model->n_rels; i++) counts[4 + model->rel[i].type]++, counts[6]++;
    for (uint32_t quad = 0; quad < QUADS; quad++) {
        if ((model->quads >> quad & 1) == 0) continue;
        uint64_t spog[4];
        quad_of(quad, spog);
        counts[7]++;
        counts[spog[1] == 10 ? 8 : 9]++;
        if (spog[3] != 0) counts[spog[3] == 30 ? 10 : 11]++;
    }
}

static void count_node(void *ctx, cn_slice)
{
    ((int64_t *)ctx)[3]++;
}

static void count_label(void *ctx, cn_slice key)
{
    int64_t *counts = ctx;
    const uint64_t label = be64(key.ptr + key.len - 16);
    for (uint32_t lbl = 0; lbl < 3; lbl++) counts[lbl] += label == names.label[lbl];
}

static void count_rtype(void *ctx, cn_slice key)
{
    int64_t *counts = ctx;
    const uint64_t type = be64(key.ptr + key.len - 24);
    counts[4] += type == names.type[0];
    counts[5] += type == names.type[1];
    counts[6]++;
}

static void count_quad(void *ctx, cn_slice key)
{
    int64_t *counts = ctx;
    const uint64_t pred = be64(key.ptr + key.len - 24), graph = be64(key.ptr + key.len - 8);
    counts[7]++;
    counts[8] += pred == 10;
    counts[9] += pred == 11;
    counts[10] += graph == 30;
    counts[11] += graph == 31;
}

/* The statistics, the scans and the model agree at the view of txn. */
static bool counts_agree(struct txn *txn, const struct model *model)
{
    int64_t want[SUBJECTS], scanned[SUBJECTS] = {0};
    uint8_t stats[SUBJECTS];
    uint64_t first[SUBJECTS], second[SUBJECTS];
    model_counts(model, want);
    subjects(stats, first, second);
    if (!scan(txn, FMT_KS_NODE, 0, count_node, scanned) || !scan(txn, FMT_KS_LABEL, 0, count_label, scanned) ||
        !scan(txn, FMT_KS_RTYPE, 0, count_rtype, scanned) || !scan(txn, FMT_KS_SPOG, 0, count_quad, scanned))
        return false;
    for (uint32_t i = 0; i < SUBJECTS; i++) {
        const int64_t got = stat(txn, stats[i], first[i], second[i]);
        if (got != want[i] || scanned[i] != want[i]) {
            printf("  subject %u: stat %lld, scan %lld, model %lld\n", i, (long long)got, (long long)scanned[i],
                   (long long)want[i]);
            return false;
        }
    }
    return true;
}

static void drop_rel(struct model *model, uint32_t idx)
{
    model->rel[idx] = model->rel[--model->n_rels];
}

/* One random write on txn, mirrored in model. */
static bool random_write(struct txn *txn, struct model *model, uint64_t *rng)
{
    const uint64_t roll = bt_test_rand(rng), pick = bt_test_rand(rng), aux = bt_test_rand(rng);
    switch (roll % 7) {
    case 0: {
        if (model->n_nodes == NODES_MAX) return true;
        const uint8_t mask = (uint8_t)(aux % 8);
        uint64_t node = 0;
        if (node_create(txn, names.set[mask], &node) != CN_OK) return false;
        model->node[model->n_nodes] = node;
        model->mask[model->n_nodes++] = mask;
        return true;
    }
    case 1: {
        if (model->n_nodes == 0) return true;
        const uint32_t i = (uint32_t)(pick % model->n_nodes);
        model->mask[i] = (uint8_t)(aux % 8);
        return set_labels(txn, model->node[i], names.set[model->mask[i]]) == CN_OK;
    }
    case 2: {
        if (model->n_nodes == 0) return true;
        const uint32_t i = (uint32_t)(pick % model->n_nodes);
        const uint64_t node = model->node[i];
        if (node_delete(txn, node, true) != CN_OK) return false;
        for (uint32_t k = model->n_rels; k-- > 0;)
            if (model->rel[k].src == node || model->rel[k].dst == node) drop_rel(model, k);
        model->node[i] = model->node[--model->n_nodes];
        model->mask[i] = model->mask[model->n_nodes];
        return true;
    }
    case 3: {
        if (model->n_nodes == 0 || model->n_rels == RELS_MAX) return true;
        const uint64_t src = model->node[pick % model->n_nodes], dst = model->node[aux % model->n_nodes];
        const uint32_t type = (uint32_t)(aux >> 16 & 1);
        uint64_t id = 0;
        if (rel_create(txn, src, names.type[type], dst, &id) != CN_OK) return false;
        model->rel[model->n_rels++] = (struct model_rel){.src = src, .dst = dst, .id = id, .type = type};
        return true;
    }
    case 4: {
        if (model->n_rels == 0) return true;
        const uint32_t i = (uint32_t)(pick % model->n_rels);
        if (rel_delete(txn, model->rel[i].src, names.type[model->rel[i].type], model->rel[i].dst, model->rel[i].id) !=
            CN_OK)
            return false;
        drop_rel(model, i);
        return true;
    }
    default: {
        const uint32_t quad = (uint32_t)(pick % QUADS);
        const bool had = (model->quads >> quad & 1) != 0, put = roll % 7 == 5;
        uint64_t spog[4];
        quad_of(quad, spog);
        bool flag = false;
        if ((put ? quad_put(txn, spog, &flag) : quad_del(txn, spog, &flag)) != CN_OK || flag != (put ? !had : had))
            return false;
        model->quads = put ? model->quads | 1ull << quad : model->quads & ~(1ull << quad);
        return true;
    }
    }
}

static void stats_body(void *, uint32_t, int *failed)
{
    CN_CHECK(setup());
    static struct model committed, work, kept_model[READERS];
    static struct txn *kept[READERS];
    uint32_t n_kept = 0;
    uint64_t rng = 0x5eed;
    memset(&committed, 0, sizeof committed);
    for (uint32_t round = 0; round < ROUNDS; round++) {
        work = committed;
        struct txn *txn = begin_stmt();
        CN_CHECK(txn != nullptr);
        const uint32_t n_ops = 1 + (uint32_t)(bt_test_rand(&rng) % 8);
        for (uint32_t op = 0; op < n_ops; op++) CN_CHECK(random_write(txn, &work, &rng));
        // The writer's own view counts its uncommitted changes.
        CN_CHECK(counts_agree(txn, &work));
        if (bt_test_rand(&rng) % 4 == 0) {
            txn_rollback(txn);
        } else {
            CN_CHECK(end_commit(txn));
            committed = work;
        }
        struct txn *view = reader();
        CN_CHECK(view != nullptr && counts_agree(view, &committed));
        if (round % 8 == 3 && n_kept < READERS) {
            kept[n_kept] = view;
            kept_model[n_kept++] = committed;
        } else {
            txn_rollback(view);
        }
    }
    // Older snapshots still count what they saw, past every later commit and abort.
    for (uint32_t i = 0; i < n_kept; i++) {
        CN_CHECK(counts_agree(kept[i], &kept_model[i]));
        txn_rollback(kept[i]);
    }
}

CN_TEST(u_stats_exact_counts)
{
    CN_CHECK(fx_start());
    const bool ok = buf_test_run(&fixture.b.s.base, 1, stats_body, nullptr);
    fx_stop();
    CN_CHECK(ok);
}

/* ---- u_model_prop_set ---- */

enum : uint32_t { PROPS = 3 };

/* What properties(n) should return: the set values, ascending by key. */
struct ref_props {
    uint64_t key[PROPS];
    bool set[PROPS];
    val_ref value[PROPS];
};

struct seen_props {
    uint32_t n;
    bool bad;
    uint64_t key[PROPS];
    uint32_t len[PROPS];
    uint8_t enc[PROPS][32];
};

static cn_status see_prop(void *ctx, uint64_t prop, cn_slice value, bool lob)
{
    struct seen_props *seen = ctx;
    if (seen->n == PROPS || lob || value.len > sizeof seen->enc[0]) {
        seen->bad = true;
        return CN_OK;
    }
    seen->key[seen->n] = prop;
    seen->len[seen->n] = (uint32_t)value.len;
    memcpy(seen->enc[seen->n++], value.ptr, value.len);
    return CN_OK;
}

struct test_sink {
    struct val_sink sink;
    uint8_t buf[32];
    uint32_t len;
};

static cn_status test_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct test_sink *out = (struct test_sink *)sink;
    if (out->len + n > sizeof out->buf) return CN_ERR_ARGUMENT;
    memcpy(out->buf + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static bool props_equal(struct txn *txn, const struct store_owner *owner, const struct ref_props *ref)
{
    struct seen_props seen = {0};
    if (store_element_props(txn, owner, see_prop, &seen) != CN_OK || seen.bad) return false;
    uint32_t pos = 0;
    for (uint32_t i = 0; i < PROPS; i++) {
        if (!ref->set[i]) continue;
        struct test_sink want = {{test_write}, {0}, 0};
        if (pos == seen.n || seen.key[pos] != ref->key[i] || val_encode(&ref->value[i], &want.sink) != CN_OK ||
            want.len != seen.len[pos] || memcmp(want.buf, seen.enc[pos], want.len) != 0)
            return false;
        pos++;
    }
    return pos == seen.n;
}

static cn_status set_ref(struct txn *txn, const struct store_owner *owner, struct ref_props *ref, uint32_t slot,
                         const val_ref *value)
{
    ref->set[slot] = value != nullptr;
    if (value != nullptr) ref->value[slot] = *value;
    return prop_set(txn, owner, ref->key[slot], value);
}

/* A one-property value index on nodes with its KS_KEY entries, as the catalog stores it. */
static bool put_value_index(struct txn *txn, uint64_t id, uint64_t label, uint64_t prop)
{
    uint8_t body[1 + 8 * 3 + 4 + 8 + 2], key[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, CAT_INDEX};
    base_wcursor out = {body, body + sizeof body};
    const bool ok = base_wr_u8(&out, 0) && base_wr_u64le(&out, G) && base_wr_u64le(&out, label) &&
                    base_wr_u64le(&out, KEY_VALUE) && base_wr_u8(&out, CAT_INDEX_VALUE) &&
                    base_wr_u8(&out, CAT_ELEM_NODE) && base_wr_u8(&out, 0) && base_wr_u8(&out, 1) &&
                    base_wr_u64le(&out, prop) && base_wr_u16le(&out, 0);
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_BYTES, .u.s = {body, sizeof body}};
    return ok && store_put(txn, &wst, &wait, (cn_slice){key, sizeof key}, &val) == CN_OK;
}

/* Property 77 of the node: a meta-property 78 of its first value (ordinal 0), or its second value (ordinal 1). */
static bool put_pmeta(struct txn *txn, uint64_t node, uint64_t ordinal)
{
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node};
    const val_ref value = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"meta", 4}};
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_pmeta_put(txn, &wst, &wait, &owner, 77, ordinal, ordinal == 0 ? 78 : 0, &value)) == CN_WAIT)
        resume(&wait);
    return status == CN_OK;
}

struct owned {
    uint64_t owner;
    uint32_t n;
};

/* Rows whose key ends with the id of the owner. The keys of KS_NPROP, KS_EPROP and KS_KEY all end so. */
static void count_owned(void *ctx, cn_slice key)
{
    struct owned *own = ctx;
    own->n += be64(key.ptr + key.len - 8) == own->owner;
}

static uint32_t owned_rows(struct txn *txn, uint16_t tag, uint64_t index, uint64_t owner)
{
    struct owned own = {owner, 0};
    return scan(txn, tag, index, count_owned, &own) ? own.n : UINT32_MAX;
}

struct pmeta_seen {
    uint64_t node;
    uint32_t n;
};

static void count_pmeta(void *ctx, cn_slice key)
{
    struct pmeta_seen *seen = ctx;
    seen->n += key.len >= 19 && key.ptr[10] == FMT_TAG_NODE && be64(key.ptr + 11) == seen->node;
}

static uint32_t pmeta_rows(struct txn *txn, uint64_t node)
{
    struct pmeta_seen seen = {node, 0};
    return scan(txn, FMT_KS_PMETA, 0, count_pmeta, &seen) ? seen.n : UINT32_MAX;
}

static cn_status check_old(void *, struct store_update *rows, uint32_t n)
{
    if (n != 2 || rows[0].value.tag != FMT_TAG_INTEGER || rows[0].value.u.i != 7 ||
        rows[1].value.tag != FMT_TAG_INTEGER || rows[1].value.u.i != 1)
        return CN_ERR_INTERNAL;
    rows[0].value = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = 2.5};
    rows[1].value.u.i += 2;
    return CN_OK;
}

static void prop_body(void *, uint32_t, int *failed)
{
    CN_CHECK(setup());
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr);
    const uint64_t prop_r = name_id(txn, FMT_NAME_PROPERTY, "r"), decl = name_id(txn, FMT_NAME_SCHEMA, "a_p");
    CN_CHECK(prop_r > names.q && decl != 0 && put_value_index(txn, decl, names.label[0], names.p) && end_commit(txn));

    // Adds, changes of value and of type, removals and a re-add, each read back whole at once.
    static struct ref_props ref;
    ref = (struct ref_props){.key = {names.p, names.q, prop_r}};
    const val_ref one = {.tag = FMT_TAG_INTEGER, .u.i = 1}, three = {.tag = FMT_TAG_INTEGER, .u.i = 3};
    const val_ref ann = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"ann", 3}};
    const val_ref half = {.tag = FMT_TAG_FLOAT, .u.f = 2.5}, seven = {.tag = FMT_TAG_INTEGER, .u.i = 7};
    uint64_t node = 0, other = 0, rel = 0;
    txn = begin_stmt();
    CN_CHECK(txn != nullptr && node_create(txn, names.set[1], &node) == CN_OK && node_create(txn, 0, &other) == CN_OK);
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node};
    CN_CHECK(props_equal(txn, &owner, &ref));
    CN_CHECK(set_ref(txn, &owner, &ref, 0, &one) == CN_OK && props_equal(txn, &owner, &ref));
    CN_CHECK(set_ref(txn, &owner, &ref, 2, &half) == CN_OK && props_equal(txn, &owner, &ref));
    CN_CHECK(set_ref(txn, &owner, &ref, 1, &ann) == CN_OK && props_equal(txn, &owner, &ref));
    CN_CHECK(set_ref(txn, &owner, &ref, 0, &three) == CN_OK && props_equal(txn, &owner, &ref));
    CN_CHECK(set_ref(txn, &owner, &ref, 1, nullptr) == CN_OK && props_equal(txn, &owner, &ref));
    CN_CHECK(set_ref(txn, &owner, &ref, 2, &ann) == CN_OK && props_equal(txn, &owner, &ref));
    CN_CHECK(set_ref(txn, &owner, &ref, 1, nullptr) == CN_OK && props_equal(txn, &owner, &ref));
    CN_CHECK(set_ref(txn, &owner, &ref, 1, &seven) == CN_OK && props_equal(txn, &owner, &ref));
    CN_CHECK(stat(txn, STAT_PROP_VALUES, names.p, 1) == 1 && stat(txn, STAT_PROP_VALUES, names.q, 1) == 1);
    // A relationship's properties follow the same rules.
    static struct ref_props rref;
    rref = (struct ref_props){.key = {names.p, names.q, prop_r}};
    CN_CHECK(rel_create(txn, node, names.type[0], other, &rel) == CN_OK);
    const struct store_owner rowner = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = G, .node = node, .type = names.type[0], .dst = other, .rel_id = rel};
    CN_CHECK(set_ref(txn, &rowner, &rref, 1, &ann) == CN_OK && set_ref(txn, &rowner, &rref, 0, &one) == CN_OK);
    CN_CHECK(set_ref(txn, &rowner, &rref, 1, &seven) == CN_OK && set_ref(txn, &rowner, &rref, 0, nullptr) == CN_OK);
    CN_CHECK(props_equal(txn, &rowner, &rref) && stat(txn, STAT_PROP_VALUES, names.q, 2) == 1);
    CN_CHECK(put_pmeta(txn, node, 0) && put_pmeta(txn, node, 1) && pmeta_rows(txn, node) == 2);
    CN_CHECK(owned_rows(txn, FMT_KS_KEY, KEY_VALUE, node) == 1);
    CN_CHECK(end_commit(txn));

    txn = begin_stmt();
    CN_CHECK(txn != nullptr && props_equal(txn, &owner, &ref) && props_equal(txn, &rowner, &rref));
    CN_CHECK(owned_rows(txn, FMT_KS_NPROP, 0, node) == 3 && owned_rows(txn, FMT_KS_EPROP, 0, rel) == 1);
    static struct store_update updates[2];
    updates[0] = (struct store_update){node, half};
    updates[1] = (struct store_update){other, three};
    struct store_wstate bulk = {0};
    struct sch_wait_desc wait = {0};
    CN_CHECK(store_prop_updates(txn, &bulk, &wait, G, names.p, updates, 2, nullptr, nullptr) == CN_EOF);
    CN_CHECK(store_prop_updates(txn, &bulk, &wait, G, names.q, updates, 2, nullptr, nullptr) == CN_EOF);
    struct store_owner second = {.kind = FMT_TAG_NODE, .graph = G, .node = other};
    CN_CHECK(prop_set(txn, &second, names.q, &one) == CN_OK);
    updates[1].node = other + 2;
    CN_CHECK(store_prop_updates(txn, &bulk, &wait, G, names.q, updates, 2, nullptr, nullptr) == CN_EOF);
    updates[1].node = other;
    CN_CHECK(store_prop_updates(txn, &bulk, &wait, G, names.q, updates, 2, check_old, nullptr) == CN_OK);
    ref.value[1] = half;
    CN_CHECK(props_equal(txn, &owner, &ref));
    struct ref_props check = {.key = {names.q}, .set = {true}, .value = {three}};
    CN_CHECK(props_equal(txn, &second, &check));
    for (uint32_t i = 0; i < 40; i++) {
        uint64_t extra;
        CN_CHECK(rel_create(txn, node, names.type[0], i % 2 ? other : node, &extra) == CN_OK);
        if (i == 9) {
            struct store_owner middle = rowner;
            middle.rel_id = extra;
            CN_CHECK(prop_set(txn, &middle, names.q, &one) == CN_OK);
        }
        CN_CHECK(rel_create(txn, other, names.type[0], node, &extra) == CN_OK);
    }
    static struct store_detach group;
    group.nodes[0] = other;
    group.nodes[1] = node;
    struct store_wstate detach = {0};
    CN_CHECK(store_detach_edges(txn, &detach, &wait, G, &group, 2) == CN_OK);
    CN_CHECK(!group.complete && group.n == 79 && stat(txn, STAT_RELS, 0, 0) == 2);
    CN_CHECK(props_equal(txn, &rowner, &rref));
    // The delete takes every property, index and meta-property entry of the node, and those of its relationship.
    CN_CHECK(node_delete(txn, node, true) == CN_OK);
    struct seen_props seen = {0};
    CN_CHECK(stat(txn, STAT_RELS, 0, 0) == 0);
    CN_CHECK(store_element_props(txn, &owner, see_prop, &seen) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(store_element_props(txn, &rowner, see_prop, &seen) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(owned_rows(txn, FMT_KS_NPROP, 0, node) == 0 && owned_rows(txn, FMT_KS_EPROP, 0, rel) == 0);
    CN_CHECK(owned_rows(txn, FMT_KS_KEY, KEY_VALUE, node) == 0 && pmeta_rows(txn, node) == 0);
    CN_CHECK(node_create(txn, names.set[1], &group.nodes[0]) == CN_OK);
    CN_CHECK(node_create(txn, names.set[1], &group.nodes[1]) == CN_OK);
    memset(&detach, 0, sizeof detach);
    CN_CHECK(store_detach_edges(txn, &detach, &wait, G, &group, 2) == CN_OK && group.complete);
    CN_CHECK(node_delete(txn, group.nodes[1], true) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(stat(txn, STAT_PROP_VALUES, names.p, 1) == 0 && stat(txn, STAT_PROP_VALUES, names.q, 2) == 0);
    CN_CHECK(end_commit(txn));
    struct txn *view = reader();
    CN_CHECK(view != nullptr && owned_rows(view, FMT_KS_NPROP, 0, node) == 0);
    CN_CHECK(owned_rows(view, FMT_KS_KEY, KEY_VALUE, node) == 0 && pmeta_rows(view, node) == 0);
    txn_rollback(view);
}

CN_TEST(u_model_prop_set)
{
    CN_CHECK(fx_start());
    const bool ok = buf_test_run(&fixture.b.s.base, 1, prop_body, nullptr);
    fx_stop();
    CN_CHECK(ok);
}

/* ---- the scenario that waits ---- */

/* What one run leaves: everything that a run with waits must repeat exactly. */
struct result {
    uint64_t redo_hash, redo_n, delta_hash, delta_n;
    int64_t stats[9];
    uint64_t entries[2];
    uint64_t n_log;
    struct change_rec log[LOG_MAX];
};

static struct result res;
static uint32_t res_calls, res_installs, res_changes;

static void hash_bytes(uint64_t *hash, const uint8_t *bytes, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) *hash = (*hash ^ bytes[i]) * 0x100000001b3ull;
}

static void hash_u64(uint64_t *hash, uint64_t val)
{
    uint8_t bytes[8];
    for (uint32_t i = 0; i < 8; i++) bytes[i] = (uint8_t)(val >> (8 * i));
    hash_bytes(hash, bytes, 8);
}

/* The stand-in commit, which reads the sealed redo list as the leader would before publishing. */
static bool commit_redo(struct txn *txn, uint64_t *hash, uint64_t *n)
{
    static struct txn_redo_iter iter;
    static uint8_t value[1024];
    if (txn_stmt_end(txn, CN_OK) != CN_OK || txn_commit_prepare(txn) != CN_OK ||
        txn_redo_iter_open(txn, &iter) != CN_OK)
        return false;
    *hash = 0xcbf29ce484222325ull;
    *n = 0;
    struct txn_redo_rec rec;
    cn_status status = CN_OK;
    while ((status = txn_redo_iter_next(&iter, &rec)) == CN_OK) {
        (*n)++;
        hash_u64(hash, rec.op | (uint64_t)rec.is_lob << 8 | (uint64_t)rec.seq << 16);
        hash_u64(hash, rec.graph);
        hash_u64(hash, (uint64_t)rec.delta);
        hash_u64(hash, rec.val_len);
        hash_bytes(hash, rec.key.ptr, rec.key.len);
        for (uint64_t left = rec.val_len; left != 0 && status == CN_OK;) {
            uint32_t got = 0;
            status = txn_redo_iter_value(&iter, value, sizeof value, &got);
            hash_bytes(hash, value, got);
            left -= got;
            if (got == 0) status = CN_ERR_CORRUPT_TEMP;
        }
        if (status != CN_OK) break;
    }
    txn_redo_iter_close(&iter);
    if (status != CN_EOF) return false;
    const uint64_t csn = fixture.next_csn + 1;
    if (txn_validate_final(txn, csn) != CN_OK ||
        txn_test_status_row(&fixture, txn_id(txn), csn, txn_nonce(txn), 0) != CN_OK)
        return false;
    fixture.next_csn = csn;
    txn_committing(txn, csn);
    txn_publish(fixture.mgr, &txn, 1);
    txn_end(txn);
    return true;
}

/* Each delta entry, including versions and tombstones, in key order. */
static bool delta_hash(struct txn *txn, uint64_t *hash, uint64_t *n)
{
    static bt_cursor cur;
    static uint8_t last[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
    uint32_t last_len = 0;
    const struct txn_env *env = txn_env(txn);
    const uint8_t zero = 0;
    *hash = 0xcbf29ce484222325ull;
    *n = 0;
    cn_status status = bt_seek(&cur, env->pool, env->sm, txn_view(txn)->delta, (cn_slice){&zero, 1}, BT_GE);
    for (;;) {
        if (status == CN_MISS) {
            if (bt_miss_wait(&cur) != CN_OK) return false;
            const cn_slice from = last_len != 0 ? (cn_slice){last, last_len} : (cn_slice){&zero, 1};
            status = bt_seek(&cur, env->pool, env->sm, txn_view(txn)->delta, from, last_len != 0 ? BT_GT : BT_GE);
            continue;
        }
        if (status != CN_OK) break;
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&cur, &key, &val, &lob);
        if (status != CN_OK) continue;
        (*n)++;
        hash_bytes(hash, key.ptr, key.len);
        hash_bytes(hash, val.ptr, val.len);
        memcpy(last, key.ptr, key.len);
        last_len = (uint32_t)key.len;
        status = bt_next(&cur);
    }
    bt_cursor_close(&cur);
    return status == CN_EOF;
}

static void count_entry(void *ctx, cn_slice key)
{
    uint64_t *hash = ctx;
    hash_bytes(hash, key.ptr, key.len);
    hash[1]++;
}

/* The visible entries of index def in the recording index: the last value of the key, and how many there are. */
struct entries_seen {
    uint64_t n, value, owner;
};

static void see_entry(void *ctx, cn_slice key)
{
    struct entries_seen *seen = ctx;
    seen->n++;
    seen->value = be64(key.ptr + key.len - 16);
    seen->owner = be64(key.ptr + key.len - 8);
}

static void register_indexes(void)
{
    node_def = (struct cat_index){.id = NODE_INDEX,
                                  .graph = G,
                                  .label = names.label[0],
                                  .props = {names.p, names.q},
                                  .index_kind = IDX_KIND,
                                  .element = CAT_ELEM_NODE,
                                  .n_props = 2};
    rel_def = (struct cat_index){.id = REL_INDEX,
                                 .graph = G,
                                 .label = names.type[0],
                                 .props = {names.p},
                                 .index_kind = IDX_KIND,
                                 .element = CAT_ELEM_REL,
                                 .n_props = 1};
}

static val_ref int_of(int64_t val)
{
    return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = val};
}

/* Every write call once, with an index on the property: entries, changes, label coverage moving both ways, the index of
 * a relationship, quads, a named graph, and deletes that reach the index before their installs. */
static void scenario_body(void *, uint32_t, int *failed)
{
    CN_CHECK(setup());
    register_indexes();
    call_no = inst_no = change_no = n_log = freeze_hits = 0;
    resuming = false;
    memset(change_log, 0, sizeof change_log);
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr && store_index_register(txn, &fixture.b.ctx, IDX_KIND, &node_def) == CN_OK);
    CN_CHECK(store_index_register(txn, &fixture.b.ctx, IDX_KIND, &rel_def) == CN_OK);
    uint64_t node_a = 0, node_b = 0, node_c = 0, rel = 0;
    bool flag = false;
    const val_ref val1 = int_of(1), val2 = int_of(2), val3 = int_of(3), val4 = int_of(4), val5 = int_of(5),
                  val7 = int_of(7), val9 = int_of(9);
    CN_CHECK(node_create(txn, names.set[1], &node_a) == CN_OK && node_create(txn, names.set[2], &node_b) == CN_OK);
    const struct store_owner owner_a = {.kind = FMT_TAG_NODE, .graph = G, .node = node_a};
    const struct store_owner owner_b = {.kind = FMT_TAG_NODE, .graph = G, .node = node_b};
    CN_CHECK(prop_set(txn, &owner_a, names.p, &val1) == CN_OK && prop_set(txn, &owner_a, names.p, &val2) == CN_OK);
    CN_CHECK(prop_set(txn, &owner_a, names.q, &val7) == CN_OK && prop_set(txn, &owner_b, names.p, &val5) == CN_OK);
    CN_CHECK(set_labels(txn, node_b, names.set[3]) == CN_OK &&
             rel_create(txn, node_a, names.type[0], node_b, &rel) == CN_OK);
    const struct store_owner orel = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = G, .node = node_a, .type = names.type[0], .dst = node_b, .rel_id = rel};
    CN_CHECK(prop_set(txn, &orel, names.p, &val9) == CN_OK);
    CN_CHECK(quad_put(txn, (const uint64_t[]){1, 2, 3, 4}, &flag) == CN_OK && flag);
    CN_CHECK(quad_put(txn, (const uint64_t[]){1, 2, 4, 0}, &flag) == CN_OK && flag);
    CN_CHECK(quad_del(txn, (const uint64_t[]){1, 2, 3, 4}, &flag) == CN_OK && flag);
    CN_CHECK(graph_op(txn, 6, STORE_GRAPH_CREATE) == CN_OK);
    CN_CHECK(rel_delete(txn, node_a, names.type[0], node_b, rel) == CN_OK &&
             set_labels(txn, node_a, names.set[2]) == CN_OK);
    CN_CHECK(prop_set(txn, &owner_a, names.p, nullptr) == CN_OK && node_create(txn, names.set[1], &node_c) == CN_OK);
    const struct store_owner owner_c = {.kind = FMT_TAG_NODE, .graph = G, .node = node_c};
    CN_CHECK(prop_set(txn, &owner_c, names.p, &val3) == CN_OK && prop_set(txn, &owner_c, names.q, &val4) == CN_OK);
    CN_CHECK(node_delete(txn, node_c, false) == CN_OK && node_delete(txn, node_a, true) == CN_OK);
    CN_CHECK(index_flush(txn) == CN_OK);
    freeze_lower();
    res_calls = call_no;
    res_installs = inst_no;
    res_changes = change_no;

    res = (struct result){.n_log = n_log};
    memcpy(res.log, change_log, sizeof change_log);
    CN_CHECK(commit_redo(txn, &res.redo_hash, &res.redo_n));
    struct txn *view = reader();
    CN_CHECK(view != nullptr && delta_hash(view, &res.delta_hash, &res.delta_n));
    const uint64_t subj[9][3] = {{STAT_NODES, names.label[0], 0},
                                 {STAT_NODES, names.label[1], 0},
                                 {STAT_NODES, 0, 0},
                                 {STAT_RELS, names.type[0], 0},
                                 {STAT_RELS, 0, 0},
                                 {STAT_QUADS, 0, 0},
                                 {STAT_PROP_VALUES, names.p, 1},
                                 {STAT_PROP_VALUES, names.q, 1},
                                 {STAT_PROP_VALUES, names.p, 2}};
    for (uint32_t i = 0; i < 9; i++) res.stats[i] = stat(view, (uint8_t)subj[i][0], subj[i][1], subj[i][2]);
    uint64_t node_hash[2] = {0xcbf29ce484222325ull, 0}, rel_hash[2] = {0xcbf29ce484222325ull, 0};
    CN_CHECK(scan(view, FMT_KS_VEC_LIST, NODE_INDEX, count_entry, node_hash));
    CN_CHECK(scan(view, FMT_KS_VEC_LIST, REL_INDEX, count_entry, rel_hash));
    res.entries[0] = node_hash[0] ^ node_hash[1];
    res.entries[1] = rel_hash[0] ^ rel_hash[1];
    // Only b's entry stays: covered by its new label, never deleted.
    struct entries_seen seen = {0};
    CN_CHECK(scan(view, FMT_KS_VEC_LIST, NODE_INDEX, see_entry, &seen) && seen.n == 1 && seen.value == 5 &&
             seen.owner == node_b);
    CN_CHECK(rel_hash[1] == 0);
    txn_rollback(view);
}

static bool run_scenario(uint32_t at_call, uint32_t at_install, uint32_t after_change)
{
    freeze_call = at_call;
    freeze_install = at_install;
    freeze_after = after_change;
    if (!fx_start()) return false;
    const bool ok = buf_test_run(&fixture.b.s.base, 1, scenario_body, nullptr);
    fx_stop();
    return ok;
}

/* The exact changes that the scenario makes, in order, as a run without waits sees them. */
static bool log_expected(const struct result *got)
{
    const uint64_t node_a = got->log[0].owner, node_b = got->log[3].owner, rel = got->log[4].owner,
                   node_c = got->log[8].owner;
    const struct change_rec want[] = {{NODE_INDEX, node_a, names.p, NONE, 1}, {NODE_INDEX, node_a, names.p, 1, 2},
                                      {NODE_INDEX, node_a, names.q, NONE, 7}, {NODE_INDEX, node_b, names.p, NONE, 5},
                                      {REL_INDEX, rel, names.p, NONE, 9},     {REL_INDEX, rel, names.p, 9, NONE},
                                      {NODE_INDEX, node_a, names.p, 2, NONE}, {NODE_INDEX, node_a, names.q, 7, NONE},
                                      {NODE_INDEX, node_c, names.p, NONE, 3}, {NODE_INDEX, node_c, names.q, NONE, 4},
                                      {NODE_INDEX, node_c, names.p, 3, NONE}, {NODE_INDEX, node_c, names.q, 4, NONE}};
    return got->n_log == sizeof want / sizeof want[0] && memcmp(got->log, want, sizeof want) == 0 && node_a != node_b &&
           node_a != node_c && node_b != node_c;
}

static bool same_result(const struct result *lhs, const struct result *rhs)
{
    return memcmp(lhs, rhs, sizeof *lhs) == 0;
}

static struct result base;

CN_TEST(u_store_wait_resume)
{
    CN_CHECK(run_scenario(0, 0, 0) && freeze_hits == 0);
    base = res;
    const uint32_t calls = res_calls, changes = res_changes;
    CN_CHECK(calls == 21 && log_expected(&base));
    // Each write call meets the freeze at its first edit, before any append or install of its own.
    for (uint32_t k = 1; k <= calls; k++) {
        CN_CHECK(run_scenario(k, 0, 0));
        if (freeze_hits != 1 || !same_result(&res, &base)) printf("  freeze before call %u\n", k);
        CN_CHECK(freeze_hits == 1 && same_result(&res, &base));
    }
    // A freeze that comes right after an index change meets the edits that follow inside the same call: the installs of
    // a delete after its index changes, or the next coverage change of a label change.
    for (uint32_t k = 1; k <= changes; k++) {
        CN_CHECK(run_scenario(0, 0, k));
        if (freeze_hits != 1 || !same_result(&res, &base)) printf("  freeze after index change %u\n", k);
        CN_CHECK(freeze_hits == 1 && same_result(&res, &base));
    }
}

/* ---- u_model_index_contract ---- */

static uint64_t extents_used(void)
{
    struct tmp_stats stats;
    tmp_space_stats(fixture.b.temp, &stats);
    return stats.extents_used;
}

static void contract_body(void *, uint32_t, int *failed)
{
    CN_CHECK(setup());
    register_indexes();
    freeze_call = freeze_install = freeze_after = 0;
    // A -> B -> C of one value in one statement leaves only C.
    struct txn *txn = begin_stmt();
    CN_CHECK(txn != nullptr && store_index_register(txn, &fixture.b.ctx, IDX_KIND, &node_def) == CN_OK);
    uint64_t node_x = 0;
    CN_CHECK(node_create(txn, names.set[1], &node_x) == CN_OK);
    const struct store_owner owner_x = {.kind = FMT_TAG_NODE, .graph = G, .node = node_x};
    const val_ref val_a = int_of(10), val_b = int_of(11), val_c = int_of(12), val_d = int_of(20), val_e = int_of(21);
    CN_CHECK(prop_set(txn, &owner_x, names.p, &val_a) == CN_OK && prop_set(txn, &owner_x, names.p, &val_b) == CN_OK);
    CN_CHECK(prop_set(txn, &owner_x, names.p, &val_c) == CN_OK && index_flush(txn) == CN_OK && end_commit(txn));
    struct entries_seen seen = {0};
    struct txn *view = reader();
    CN_CHECK(view != nullptr && scan(view, FMT_KS_VEC_LIST, NODE_INDEX, see_entry, &seen));
    CN_CHECK(seen.n == 1 && seen.value == 12 && seen.owner == node_x);
    txn_rollback(view);

    // A failed statement: its entries vanish with it, and stmt_drop gives back every extent that the index took. The
    // first change takes the transaction's own redo extent, so only the spill of the second one is the index's.
    txn = begin_stmt();
    CN_CHECK(txn != nullptr && store_index_register(txn, &fixture.b.ctx, IDX_KIND, &node_def) == CN_OK);
    CN_CHECK(prop_set(txn, &owner_x, names.p, &val_d) == CN_OK);
    const uint64_t before = extents_used();
    n_drops = 0;
    spill_bytes = 3 * (uint64_t)TMP_EXTENT_BYTES;
    CN_CHECK(prop_set(txn, &owner_x, names.p, &val_e) == CN_OK && extents_used() > before);
    spill_bytes = 0;
    seen = (struct entries_seen){0};
    CN_CHECK(scan(txn, FMT_KS_VEC_LIST, NODE_INDEX, see_entry, &seen) && seen.n == 1 && seen.value == 21);
    CN_CHECK(txn_stmt_end(txn, CN_ERR_CONSTRAINT) == CN_ERR_CONSTRAINT && n_drops == 1);
    CN_CHECK(extents_used() == before);
    txn_rollback(txn);
    seen = (struct entries_seen){0};
    view = reader();
    CN_CHECK(view != nullptr && scan(view, FMT_KS_VEC_LIST, NODE_INDEX, see_entry, &seen));
    CN_CHECK(seen.n == 1 && seen.value == 12 && seen.owner == node_x);
    txn_rollback(view);
}

CN_TEST(u_model_index_contract)
{
    // Every change reaches the index once, including label-only coverage moves and deletes (log_expected).
    CN_CHECK(run_scenario(0, 0, 0) && freeze_hits == 0 && log_expected(&res));
    base = res;
    const uint32_t installs = res_installs;
    CN_CHECK(installs == 13);
    // on_change meets the freeze at each of its installs, after its append. Resumed with prep->done, it makes each
    // install and append once.
    for (uint32_t k = 1; k <= installs; k++) {
        CN_CHECK(run_scenario(0, k, 0));
        if (freeze_hits != 1 || !same_result(&res, &base)) printf("  freeze at index install %u\n", k);
        CN_CHECK(freeze_hits == 1 && same_result(&res, &base));
    }
    CN_CHECK(fx_start());
    const bool ok = buf_test_run(&fixture.b.s.base, 1, contract_body, nullptr);
    fx_stop();
    CN_CHECK(ok);
}
