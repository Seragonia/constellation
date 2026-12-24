#include <stdio.h>
#include <string.h>

#include "store_internal.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100, EMPTY_G = 555, CLEAN_NODES = 3000, FAULT_NODES = 600, SMALL_NODES = 24, BATCH = 500 };

static struct txn_test check_test;
static struct store_check check_state;
static struct store_iter check_iters[2];
static uint64_t node_ids[CLEAN_NODES];
static uint64_t rel_ids[CLEAN_NODES];
static uint64_t label_a, label_b, label_set_a, label_set_ab, rtype, prop_p, prop_w;

enum : uint32_t { SEEN_MAX = 16 };
struct seen {
    uint8_t kind, stat;
    uint16_t keyspace;
    cn_status status;
    uint64_t subject;
    int64_t expected, found;
    uint8_t key[FMT_KEY_MAX];
    uint32_t key_len;
    uint64_t graph;
};
static struct seen seen[SEEN_MAX];
static uint32_t n_seen;

static cn_status test_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    return txn_test_publish((struct txn_test *)(void *)ckpt, txn);
}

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

static bool end_commit(struct txn_test *test, struct txn *txn)
{
    return txn_stmt_end(txn, CN_OK) == CN_OK && txn_test_commit(test, txn) == CN_OK;
}

/* Read-only, as the check procedure runs: a transaction with no id, so the page check sees no writer of its own. */
static struct txn *begin_ro(struct txn_test *test)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(test->mgr, TXN_READ_ONLY, nullptr, 1, &txn) != CN_OK) return nullptr;
    return txn_stmt_begin(txn, false, &stmt_no) == CN_OK ? txn : nullptr;
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name, uint32_t len)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, len}};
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

static cn_status node_create(struct txn *txn, uint64_t label_set, uint64_t *node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_node_create(txn, &wst, &wait, G, label_set, node);
}

static cn_status prop_set(struct txn *txn, const struct store_owner *owner, uint64_t prop, int64_t value)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_INTEGER, .u.i = value};
    cn_status status = CN_OK;
    while ((status = store_prop_set(txn, &wst, &wait, owner, prop, &val)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status rel_create(struct txn *txn, uint64_t src, uint64_t dst, uint64_t *rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_rel_create(txn, &wst, &wait, G, src, rtype, dst, rel)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status put_logical(struct txn *txn, cn_slice key, const val_ref *value)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_put(txn, &wst, &wait, key, value)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status put_raw(struct txn *txn, cn_slice key, cn_slice bytes)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_put_raw(txn, &wst, &wait, key, bytes)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status del_logical(struct txn *txn, cn_slice key)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_del(txn, &wst, &wait, key)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status add_stat(struct txn *txn, cn_slice key, int64_t delta)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_add(txn, &wst, &wait, key, delta)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_slice key_ids(struct store_key *key, uint16_t tag, const uint64_t *ids, uint32_t n)
{
    store_key_tag(key, tag);
    store_key_u64(key, G);
    for (uint32_t i = 0; i < n; i++) store_key_u64(key, ids[i]);
    return store_key_slice(key);
}

static cn_slice key_stat(struct store_key *key, uint8_t stat, uint64_t a, uint64_t b)
{
    store_key_tag(key, FMT_KS_STATDELTA);
    store_key_u64(key, G);
    store_key_u8(key, stat);
    store_key_u64(key, a);
    store_key_u64(key, b);
    store_key_u64(key, 0);
    return store_key_slice(key);
}

static cn_status collect(void *, const struct store_check_problem *problem)
{
    if (n_seen < SEEN_MAX) {
        struct seen *out = &seen[n_seen];
        out->kind = problem->kind;
        out->stat = problem->stat;
        out->keyspace = problem->keyspace;
        out->status = problem->status;
        out->subject = problem->subject;
        out->expected = problem->expected;
        out->found = problem->found;
        out->key_len = (uint32_t)problem->key.len;
        out->graph = problem->graph;
        memcpy(out->key, problem->key.ptr, problem->key.len);
    }
    n_seen++;
    return CN_OK;
}

static _Atomic uint32_t check_never;

static cn_status collect_pending(void *ctx, const struct store_check_problem *problem)
{
    static uint32_t calls;
    collect(ctx, problem);
    return ++calls % 2 == 0 ? CN_PENDING : CN_OK;
}

static cn_status collect_always_pending(void *ctx, const struct store_check_problem *problem)
{
    collect(ctx, problem);
    return n_seen < SEEN_MAX ? CN_PENDING : CN_ERR_BUSY;
}

/* One walk in calls of rows records. A sink that asks for a pause gets the calls that it needs. */
static cn_status check_resume(struct txn *txn, uint64_t graph, uint32_t rows, store_check_sink_fn *sink)
{
    n_seen = 0;
    struct run_ctx ctx = check_test.b.ctx;
    ctx.cancel = &check_never;
    memset(&check_state, 0, sizeof check_state);
    bool done = false;
    cn_status status = CN_OK;
    while (!done && (status == CN_OK || status == CN_PENDING))
        status = store_check_graph(txn, &ctx, graph, rows, &check_state, check_iters, sink, nullptr, &done);
    return status;
}

static cn_status check_graph(struct txn *txn, uint64_t graph)
{
    return check_resume(txn, graph, UINT32_MAX, collect);
}

static bool count_is(uint8_t kind, uint16_t keyspace, uint32_t want)
{
    uint32_t got = 0;
    for (uint32_t i = 0; i < n_seen && i < SEEN_MAX; i++)
        if (seen[i].kind == kind && seen[i].keyspace == keyspace) got++;
    return got == want;
}

static bool make_graph(struct txn_test *test)
{
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const cn_slice gname = {(const uint8_t *)"g", 1};
    const struct base_src gsrc = base_src_slice(&gname);
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    return status == CN_OK && end_commit(test, txn);
}

/* The indexes of the indexed fixture: a unique index of label A on prop p, an index of label B on p, and an index of
 * type T on w. */
enum : uint64_t { ID_U = 8001, ID_X = 8002, ID_R = 8003, KEYI_U = 7101, KEYI_X = 7102, KEYI_R = 7103 };
static bool with_indexes;

static bool put_index(struct txn *txn, uint64_t id, uint64_t label, uint64_t key_index, uint64_t prop, bool unique,
                      uint8_t element)
{
    const uint8_t kind = unique ? CAT_CONSTRAINT_UNIQUE : CAT_INDEX_VALUE;
    uint8_t body[1 + 8 * 3 + 1 + 1 + 1 + 1 + 8 + 2],
        key[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, unique ? CAT_CONSTRAINT : CAT_INDEX};
    base_wcursor out = {body, body + sizeof body};
    const bool ok = base_wr_u8(&out, 0) && base_wr_u64le(&out, G) && base_wr_u64le(&out, label) &&
                    base_wr_u64le(&out, key_index) && base_wr_u8(&out, kind) && base_wr_u8(&out, element) &&
                    base_wr_u8(&out, unique ? 1 : 0) && base_wr_u8(&out, 1) && base_wr_u64le(&out, prop) &&
                    base_wr_u16le(&out, 0);
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
    const val_ref val = {.tag = FMT_TAG_BYTES, .u.s = {body, (uint32_t)(out.p - body)}};
    return ok && put_logical(txn, (cn_slice){key, sizeof key}, &val) == CN_OK;
}

static bool make_indexes(struct txn *txn)
{
    return put_index(txn, ID_U, label_a, KEYI_U, prop_p, true, CAT_ELEM_NODE) &&
           put_index(txn, ID_X, label_b, KEYI_X, prop_p, false, CAT_ELEM_NODE) &&
           put_index(txn, ID_R, rtype, KEYI_R, prop_w, false, CAT_ELEM_REL);
}

static bool build(struct txn_test *test, uint32_t n)
{
    if (!make_graph(test)) return false;
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    label_a = name_id(txn, FMT_NAME_LABEL, "A", 1);
    label_b = name_id(txn, FMT_NAME_LABEL, "B", 1);
    rtype = name_id(txn, FMT_NAME_RTYPE, "T", 1);
    prop_p = name_id(txn, FMT_NAME_PROPERTY, "p", 1);
    prop_w = name_id(txn, FMT_NAME_PROPERTY, "w", 1);
    const uint64_t a = label_a, ab[2] = {label_a < label_b ? label_a : label_b, label_a < label_b ? label_b : label_a};
    label_set_a = set_id(txn, FMT_NAME_LABEL_SET, &a, 1);
    label_set_ab = set_id(txn, FMT_NAME_LABEL_SET, ab, 2);
    if (with_indexes && !make_indexes(txn)) return false;
    if (!end_commit(test, txn)) return false;
    for (uint32_t base = 0; base < n; base += BATCH) {
        txn = begin_stmt(test);
        if (txn == nullptr) return false;
        for (uint32_t i = base; i < n && i < base + BATCH; i++) {
            const uint64_t set = i % 2 != 0 ? label_set_ab : label_set_a;
            if (node_create(txn, set, &node_ids[i]) != CN_OK) return false;
            const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[i]};
            if (i % 3 == 0 && prop_set(txn, &owner, prop_p, (int64_t)i) != CN_OK) return false;
        }
        if (!end_commit(test, txn)) return false;
    }
    for (uint32_t base = 0; base < n; base += BATCH) {
        txn = begin_stmt(test);
        if (txn == nullptr) return false;
        for (uint32_t i = base; i < n && i < base + BATCH; i++) {
            const uint32_t next = (i + 1) % n;
            if (rel_create(txn, node_ids[i], node_ids[next], &rel_ids[i]) != CN_OK) return false;
            const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP,
                                              .graph = G,
                                              .node = node_ids[i],
                                              .type = rtype,
                                              .dst = node_ids[next],
                                              .rel_id = rel_ids[i]};
            if (i % 4 == 0 && prop_set(txn, &owner, prop_w, (int64_t)i) != CN_OK) return false;
        }
        if (!end_commit(test, txn)) return false;
    }
    return true;
}

static void build_clean_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(build(test, CLEAN_NODES));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_clean)
{
    struct txn_test *test = &check_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, build_clean_body, test));
    store_close(store);
    txn_test_stop(test);
}

static void after_writes_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(build(test, CLEAN_NODES));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[10]};
    CN_CHECK(store_node_set_labels(txn, &wst, &wait, G, node_ids[10], label_set_ab) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_delete(txn, &wst, &wait, G, node_ids[7], true) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_rel_delete(txn, &wst, &wait, G, node_ids[20], rtype, node_ids[21], rel_ids[20]) == CN_OK);
    CN_CHECK(prop_set(txn, &owner, prop_p, 99) == CN_OK);
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_clean_after_writes)
{
    struct txn_test *test = &check_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, after_writes_body, test));
    store_close(store);
    txn_test_stop(test);
}

static void empty_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, EMPTY_G) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

static void cancel_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(build(test, FAULT_NODES));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    _Atomic uint32_t stop = 1;
    struct run_ctx ctx = test->b.ctx;
    ctx.cancel = &stop;
    bool done = false;
    memset(&check_state, 0, sizeof check_state);
    CN_CHECK(store_check_graph(txn, &ctx, G, UINT32_MAX, &check_state, check_iters, collect, nullptr, &done) ==
             CN_ERR_CANCELLED);
    txn_rollback(txn);
}

enum : uint32_t { DRAIN_STEPS = 100000 };
static struct store *check_store;
static struct store_maint check_maint;

/* Runs drain steps until the delta holds nothing to fold. The trees of the graphs then have base trees. */
static cn_status drain_all(void)
{
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < DRAIN_STEPS; i++) {
        struct sch_wait_desc wait = {0};
        while ((status = store_drain_step(check_store, &check_test.b.ctx, &check_maint, &wait)) == CN_WAIT) spin(&wait);
        if (status != CN_OK) return status;
    }
    return CN_ERR_BUSY;
}

/* The graph is drained into base trees, then properties are written over the base: the delta holds the newest value of
 * the property of every ninth node, so every check reads base rows and delta rows at once. */
static bool build_drained(struct txn_test *test, uint32_t n)
{
    if (!build(test, n) || drain_all() != CN_EOF) return false;
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    for (uint32_t i = 0; i < n; i += 9) {
        const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[i]};
        if (prop_set(txn, &owner, prop_p, (int64_t)i + 1000) != CN_OK) return false;
    }
    return end_commit(test, txn);
}

static void fault_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(build(test, FAULT_NODES));
}

static void drained_body(void *arg, uint32_t, int *failed)
{
    CN_CHECK(build_drained(arg, FAULT_NODES));
}

/* The graphs of the walks whose cost grows with the graph: one record a call, or a rebuild for every record count. */
static void small_body(void *arg, uint32_t, int *failed)
{
    CN_CHECK(build(arg, SMALL_NODES));
}

static void small_drained_body(void *arg, uint32_t, int *failed)
{
    memset(&check_maint, 0, sizeof check_maint);
    CN_CHECK(build_drained(arg, SMALL_NODES));
}

static bool run_prepared(buf_test_body *prep, buf_test_body *corrupt)
{
    struct txn_test *test = &check_test;
    if (txn_test_start_n(test, 2, 0) != CN_OK) return false;
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    bool ok = store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK && store_start(store) == CN_OK;
    if (ok) {
        test->env.store = store;
        test->env.commit = test_commit;
        test->env.stmt_clear = store_stmt_clear;
        check_store = store;
        ok = buf_test_run(&test->b.s.base, 1, prep, test) && buf_test_run(&test->b.s.base, 1, corrupt, test);
    }
    if (store != nullptr) store_close(store);
    txn_test_stop(test);
    return ok;
}

static bool run_fault_shape(buf_test_body *corrupt, bool drained)
{
    return run_prepared(drained ? drained_body : fault_body, corrupt);
}

static bool run_fault(buf_test_body *corrupt)
{
    return run_fault_shape(corrupt, false);
}

static void stat_total_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(add_stat(txn, key_stat(&key, STAT_NODES, 0, 0), 1) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == STORE_CHECK_STAT && seen[0].stat == STAT_NODES && seen[0].subject == 0);
    CN_CHECK(seen[0].expected == (int64_t)FAULT_NODES && seen[0].found == (int64_t)FAULT_NODES + 1);
    txn_rollback(txn);
}

CN_TEST(u_check_stat_total)
{
    CN_CHECK(run_fault(stat_total_body));
}

static void stat_label_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(add_stat(txn, key_stat(&key, STAT_NODES, label_b, 0), 1) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == STORE_CHECK_STAT && seen[0].stat == STAT_NODES);
    CN_CHECK(seen[0].subject == label_b && seen[0].found == seen[0].expected + 1);
    txn_rollback(txn);
}

CN_TEST(u_check_stat_label)
{
    CN_CHECK(run_fault(stat_label_body));
}

static void stat_prop_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(add_stat(txn, key_stat(&key, STAT_PROP_VALUES, prop_p, 1), 2) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == STORE_CHECK_STAT && seen[0].stat == STAT_PROP_VALUES);
    CN_CHECK(seen[0].subject == prop_p && seen[0].found == seen[0].expected + 2);
    txn_rollback(txn);
}

CN_TEST(u_check_stat_prop)
{
    CN_CHECK(run_fault(stat_prop_body));
}

static void missing_twin_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    const uint64_t in_key[4] = {node_ids[6], rtype, node_ids[5], rel_ids[5]};
    CN_CHECK(del_logical(txn, key_ids(&key, FMT_KS_IN, in_key, 4)) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == STORE_CHECK_TWIN && seen[0].keyspace == FMT_KS_OUT);
    CN_CHECK(seen[0].expected == 0 && seen[0].found == 1 && seen[0].key_len == 42);
    txn_rollback(txn);
}

CN_TEST(u_check_missing_twin)
{
    CN_CHECK(run_fault(missing_twin_body));
}

static void missing_node_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(del_logical(txn, key_ids(&key, FMT_KS_NODE, (const uint64_t[]){node_ids[3]}, 1)) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(count_is(STORE_CHECK_MISSING, FMT_KS_OUT, 2));
    CN_CHECK(count_is(STORE_CHECK_MISSING, FMT_KS_RTYPE, 1));
    CN_CHECK(count_is(STORE_CHECK_MISSING, FMT_KS_LABEL, 2));
    CN_CHECK(count_is(STORE_CHECK_MISSING, FMT_KS_NPROP, 1));
    CN_CHECK(count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    CN_CHECK(n_seen == 10 && count_is(STORE_CHECK_TWIN, FMT_KS_LABEL, 2) &&
             count_is(STORE_CHECK_TWIN, FMT_KS_NPROP, 1));
    txn_rollback(txn);
}

CN_TEST(u_check_missing_node)
{
    CN_CHECK(run_fault(missing_node_body));
}

static void duplicate_rel_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    const val_ref none = {.tag = FMT_TAG_NULL};
    const uint8_t zero_set[8] = {0};
    const uint64_t src = node_ids[10], dst = node_ids[11], rel = rel_ids[0];
    CN_CHECK(put_raw(txn, key_ids(&key, FMT_KS_OUT, (const uint64_t[]){src, rtype, dst, rel}, 4),
                     (cn_slice){zero_set, 8}) == CN_OK);
    CN_CHECK(put_logical(txn, key_ids(&key, FMT_KS_IN, (const uint64_t[]){dst, rtype, src, rel}, 4), &none) == CN_OK);
    CN_CHECK(put_logical(txn, key_ids(&key, FMT_KS_RTYPE, (const uint64_t[]){rtype, src, rel}, 3), &none) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(count_is(STORE_CHECK_DUPLICATE, FMT_KS_OUT, 1));
    CN_CHECK(count_is(STORE_CHECK_TWIN, FMT_KS_OUT, 0));
    CN_CHECK(n_seen == 3);
    txn_rollback(txn);
}

CN_TEST(u_check_duplicate_rel)
{
    CN_CHECK(run_fault(duplicate_rel_body));
}

CN_TEST(u_check_empty_graph)
{
    struct txn_test *test = &check_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, empty_body, test));
    store_close(store);
    txn_test_stop(test);
}

CN_TEST(u_check_cancel)
{
    struct txn_test *test = &check_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, cancel_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* Every call takes one record, or the sink asks for a pause after every second problem: the same seven problems are
 * found. */
static void resume_fault_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(del_logical(txn, key_ids(&key, FMT_KS_NODE, (const uint64_t[]){node_ids[3]}, 1)) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_resume(txn, G, 1, collect) == CN_OK);
    CN_CHECK(n_seen == 10 && count_is(STORE_CHECK_TWIN, FMT_KS_LABEL, 2) &&
             count_is(STORE_CHECK_TWIN, FMT_KS_NPROP, 1) && count_is(STORE_CHECK_MISSING, FMT_KS_OUT, 2) &&
             count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    txn_rollback(txn);
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_resume(txn, G, 1, collect_pending) == CN_OK);
    CN_CHECK(n_seen == 10 && count_is(STORE_CHECK_TWIN, FMT_KS_LABEL, 2) &&
             count_is(STORE_CHECK_TWIN, FMT_KS_NPROP, 1) && count_is(STORE_CHECK_MISSING, FMT_KS_OUT, 2) &&
             count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    txn_rollback(txn);
}

CN_TEST(u_check_resume_fault)
{
    CN_CHECK(run_prepared(small_body, resume_fault_body));
    CN_CHECK(run_prepared(small_drained_body, resume_fault_body));
}

static void resume_clean_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(build(test, CLEAN_NODES));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && check_resume(txn, G, 97, collect_pending) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_resume_clean)
{
    struct txn_test *test = &check_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, resume_clean_body, test));
    store_close(store);
    txn_test_stop(test);
}

static const struct seen *find_seen(uint8_t kind, uint16_t keyspace)
{
    for (uint32_t i = 0; i < n_seen && i < SEEN_MAX; i++)
        if (seen[i].kind == kind && seen[i].keyspace == keyspace) return &seen[i];
    return nullptr;
}

/* A label of a node without its KS_LABEL entry: one twin problem for the label, and the label count is one short. */
static void label_missing_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    const uint64_t ids[2] = {label_a, node_ids[4]};
    CN_CHECK(del_logical(txn, key_ids(&key, FMT_KS_LABEL, ids, 2)) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 2 && count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    const struct seen *twin = find_seen(STORE_CHECK_TWIN, FMT_KS_LABEL);
    CN_CHECK(twin != nullptr && twin->expected == 0 && twin->found == 1 && twin->key_len == 26);
    CN_CHECK(twin->subject == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_label_missing)
{
    CN_CHECK(run_fault(label_missing_body));
}

/* A KS_LABEL entry for a label that the node does not carry: one twin problem, and the label count is one over. */
static void label_extra_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    const val_ref none = {.tag = FMT_TAG_NULL};
    const uint64_t ids[2] = {label_b, node_ids[4]};
    CN_CHECK(put_logical(txn, key_ids(&key, FMT_KS_LABEL, ids, 2), &none) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 2 && count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    const struct seen *twin = find_seen(STORE_CHECK_TWIN, FMT_KS_LABEL);
    CN_CHECK(twin != nullptr && twin->expected == 0 && twin->found == 1 && twin->key_len == 26);
    txn_rollback(txn);
}

CN_TEST(u_check_label_extra)
{
    CN_CHECK(run_fault(label_extra_body));
}

/* Invariant 2: a property that the node or the relationship carries without its row, and a row for a property that it
 * does not carry. Each moves the statistic of the property too, so each walk reports two problems. */
static void nprop_missing_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    const uint64_t ids[2] = {prop_p, node_ids[3]};
    CN_CHECK(del_logical(txn, key_ids(&key, FMT_KS_NPROP, ids, 2)) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 2 && count_is(STORE_CHECK_TWIN, FMT_KS_NPROP, 1) &&
             count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    const struct seen *twin = find_seen(STORE_CHECK_TWIN, FMT_KS_NPROP);
    CN_CHECK(twin != nullptr && twin->expected == 0 && twin->found == 1 && twin->key_len == 26);
    txn_rollback(txn);
}

CN_TEST(u_check_nprop_missing)
{
    CN_CHECK(run_fault(nprop_missing_body));
}

static void nprop_extra_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    const val_ref none = {.tag = FMT_TAG_NULL};
    const uint64_t ids[2] = {prop_w, node_ids[3]};
    CN_CHECK(put_logical(txn, key_ids(&key, FMT_KS_NPROP, ids, 2), &none) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 2 && count_is(STORE_CHECK_TWIN, FMT_KS_NPROP, 1) &&
             count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    const struct seen *twin = find_seen(STORE_CHECK_TWIN, FMT_KS_NPROP);
    CN_CHECK(twin != nullptr && twin->expected == 0 && twin->found == 1);
    txn_rollback(txn);
}

CN_TEST(u_check_nprop_extra)
{
    CN_CHECK(run_fault(nprop_extra_body));
}

static void eprop_missing_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    const uint64_t ids[2] = {prop_w, rel_ids[4]};
    CN_CHECK(del_logical(txn, key_ids(&key, FMT_KS_EPROP, ids, 2)) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 2 && count_is(STORE_CHECK_TWIN, FMT_KS_EPROP, 1) &&
             count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    const struct seen *twin = find_seen(STORE_CHECK_TWIN, FMT_KS_EPROP);
    CN_CHECK(twin != nullptr && twin->expected == 0 && twin->found == 1 && twin->key_len == 26);
    txn_rollback(txn);
}

CN_TEST(u_check_eprop_missing)
{
    CN_CHECK(run_fault(eprop_missing_body));
}

static void eprop_extra_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    const val_ref none = {.tag = FMT_TAG_NULL};
    const uint64_t ids[2] = {prop_p, rel_ids[5]};
    CN_CHECK(put_logical(txn, key_ids(&key, FMT_KS_EPROP, ids, 2), &none) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 2 && count_is(STORE_CHECK_TWIN, FMT_KS_EPROP, 1) &&
             count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    const struct seen *twin = find_seen(STORE_CHECK_TWIN, FMT_KS_EPROP);
    CN_CHECK(twin != nullptr && twin->expected == 0 && twin->found == 1);
    txn_rollback(txn);
}

CN_TEST(u_check_eprop_extra)
{
    CN_CHECK(run_fault(eprop_extra_body));
}

static struct store_check_pages pages_state;

static cn_status pages_resume(struct txn *txn, uint32_t rows)
{
    n_seen = 0;
    struct run_ctx ctx = check_test.b.ctx;
    ctx.cancel = &check_never;
    memset(&pages_state, 0, sizeof pages_state);
    bool done = false;
    cn_status status = CN_OK;
    while (!done && (status == CN_OK || status == CN_PENDING))
        status = store_check_pages(txn, &ctx, rows, &pages_state, collect, nullptr, &done);
    return status;
}

static bool seen_page(uint8_t kind, uint64_t page, int64_t expected)
{
    for (uint32_t i = 0; i < n_seen && i < SEEN_MAX; i++)
        if (seen[i].kind == kind && seen[i].subject == page && seen[i].expected == expected) return true;
    return false;
}

/* Sets or clears one bit of leaf page 0 of the space map, on disk, between a flush and a read: a fault of the map. */
static bool sm_bit_edit(struct txn_test *test, uint64_t page, bool set)
{
    uint8_t *bytes = test->b.s.base.scratch;
    buf_pool *pool = bt_test_pool(&test->b);
    const uint64_t leaf = test->b.s.sm->root.page_id;
    bt_test_publish(&test->b);
    if (buf_flush_gen(pool, test->b.s.file.slot, buf_epoch(pool, test->b.s.file.slot) - 1) != CN_OK ||
        !buf_test_evicts(pool, test->b.s.file.slot, leaf) ||
        buf_test_io(&test->b.s.base, test->b.s.file.file, OS_IO_READ, leaf, bytes) != CN_OK)
        return false;
    const uint32_t at = 64 + (uint32_t)(page / 8);
    const uint8_t mask = (uint8_t)(1u << (page % 8));
    bytes[at] = set ? (uint8_t)(bytes[at] | mask) : (uint8_t)(bytes[at] & ~mask);
    fmt_page_seal(bytes, FMT_PAGE_SIZE, BUF_TEST_SEED);
    return buf_test_io(&test->b.s.base, test->b.s.file.file, OS_IO_WRITE, leaf, bytes) == CN_OK;
}

static void pages_clean_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && pages_resume(txn, UINT32_MAX) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_pages_clean)
{
    CN_CHECK(run_fault(pages_clean_body));
}

static void pages_writes_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[10]};
    CN_CHECK(store_node_set_labels(txn, &wst, &wait, G, node_ids[10], label_set_ab) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_node_delete(txn, &wst, &wait, G, node_ids[7], true) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_rel_delete(txn, &wst, &wait, G, node_ids[20], rtype, node_ids[21], rel_ids[20]) == CN_OK);
    CN_CHECK(prop_set(txn, &owner, prop_p, 99) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && pages_resume(txn, 7) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_pages_after_writes)
{
    CN_CHECK(run_fault(pages_writes_body));
}

static void pages_unallocated_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_ro(arg);
    CN_CHECK(txn != nullptr);
    const uint64_t page = txn_view(txn)->meta->ref.root.page_id;
    txn_rollback(txn);
    CN_CHECK(page != 0 && sm_bit_edit(arg, page, false));
    txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && pages_resume(txn, UINT32_MAX) == CN_OK);
    CN_CHECK(n_seen == 1 && seen_page(STORE_CHECK_UNALLOCATED, page, 1));
    txn_rollback(txn);
}

CN_TEST(u_check_pages_unallocated)
{
    CN_CHECK(run_fault(pages_unallocated_body));
}

static void pages_unreached_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && pages_resume(txn, UINT32_MAX) == CN_OK && n_seen == 0);
    txn_rollback(txn);
    const uint64_t page = ((struct txn_test *)arg)->b.s.sm->file_pages - 2;
    CN_CHECK(sm_bit_edit(arg, page, true));
    txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && pages_resume(txn, UINT32_MAX) == CN_OK);
    CN_CHECK(n_seen == 1 && seen_page(STORE_CHECK_UNREACHED, page, 1));
    txn_rollback(txn);
}

CN_TEST(u_check_pages_unreached)
{
    CN_CHECK(run_fault(pages_unreached_body));
}

enum : uint64_t { SECOND_G = 777 };

/* Every graph the catalog lists, in one pass; n_seen counts the problems of all of them. */
static cn_status check_all_graphs(struct txn *txn)
{
    struct run_ctx ctx = check_test.b.ctx;
    ctx.cancel = &check_never;
    n_seen = 0;
    for (uint64_t from = 0;;) {
        uint64_t graph = 0;
        bool found = false;
        CN_TRY(store_check_next_graph(txn, from, &graph, &found));
        if (!found) return CN_OK;
        from = graph + 1;
        CN_TRY(check_resume(txn, graph, UINT32_MAX, collect));
    }
}

static cn_status make_graph_id(struct txn_test *test, uint64_t graph)
{
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return CN_ERR_INTERNAL;
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const cn_slice gname = {(const uint8_t *)"h", 1};
    const struct base_src gsrc = base_src_slice(&gname);
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, graph)) == CN_WAIT) spin(&wait);
    return status == CN_OK && end_commit(test, txn) ? CN_OK : CN_ERR_INTERNAL;
}

/* Two graphs, the second with three nodes and one wrong node total: the walk of every listed graph reports the stat of
 * that graph and nothing of the first. */
static void two_graphs_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(build(test, FAULT_NODES));
    CN_CHECK(make_graph_id(test, SECOND_G) == CN_OK);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint32_t i = 0; i < 3; i++) {
        struct store_wstate wst = {0};
        struct sch_wait_desc wait = {0};
        uint64_t node = 0;
        CN_CHECK(store_node_create(txn, &wst, &wait, SECOND_G, label_set_a, &node) == CN_OK);
    }
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    store_key_tag(&key, FMT_KS_STATDELTA);
    store_key_u64(&key, SECOND_G);
    store_key_u8(&key, STAT_NODES);
    store_key_u64(&key, 0);
    store_key_u64(&key, 0);
    store_key_u64(&key, 0);
    CN_CHECK(add_stat(txn, store_key_slice(&key), 1) == CN_OK);
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && check_all_graphs(txn) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == STORE_CHECK_STAT && seen[0].graph == SECOND_G);
    txn_rollback(txn);
}

CN_TEST(u_check_two_graphs)
{
    struct txn_test *test = &check_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    CN_CHECK(buf_test_run(&test->b.s.base, 1, two_graphs_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* Writes page out, drops its frame, and edits its bytes, resealed: the page as the next read sees it. */
static bool page_edit(struct txn_test *test, uint64_t page, void (*change)(uint8_t *bytes))
{
    uint8_t *bytes = test->b.s.base.scratch;
    buf_pool *pool = bt_test_pool(&test->b);
    bt_test_publish(&test->b);
    if (buf_flush_gen(pool, test->b.s.file.slot, buf_epoch(pool, test->b.s.file.slot) - 1) != CN_OK ||
        !buf_test_evicts(pool, test->b.s.file.slot, page) ||
        buf_test_io(&test->b.s.base, test->b.s.file.file, OS_IO_READ, page, bytes) != CN_OK)
        return false;
    change(bytes);
    fmt_page_seal(bytes, FMT_PAGE_SIZE, BUF_TEST_SEED);
    return buf_test_io(&test->b.s.base, test->b.s.file.file, OS_IO_WRITE, page, bytes) == CN_OK;
}

/* The cells of an inner page: the slot offsets start at byte 32, and the child preference of each cell (page id, then
 * write generation) starts at byte 4 of the cell. */
enum : uint32_t { PAGE_SLOTS_AT = 32, PAGE_CHILD_AT = 4, PAGE_PREF_BYTES = 16 };
static uint64_t dup_child;

static uint32_t page_u16(const uint8_t *bytes, uint32_t at)
{
    return (uint32_t)bytes[at] | (uint32_t)bytes[at + 1] << 8;
}

static uint64_t le64_at(const uint8_t *p)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val |= (uint64_t)p[i] << (8 * i);
    return val;
}

/* The second child of the root links the page of the first child, so that page has two parents. */
static void dup_first_child(uint8_t *bytes)
{
    const uint32_t first = page_u16(bytes, PAGE_SLOTS_AT), second = page_u16(bytes, PAGE_SLOTS_AT + 2);
    dup_child = le64_at(bytes + first + PAGE_CHILD_AT);
    memcpy(bytes + second + PAGE_CHILD_AT, bytes + first + PAGE_CHILD_AT, PAGE_PREF_BYTES);
}

static uint32_t dup_rows;

static cn_status count_dup(void *ctx, const struct store_check_problem *problem)
{
    (void)ctx;
    if (problem->kind == STORE_CHECK_DUPLICATE && problem->subject == dup_child && problem->expected == 1) dup_rows++;
    return CN_OK;
}

static void dup_child_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(test->mgr->delta.ref.height >= 2);
    CN_CHECK(page_edit(test, test->mgr->delta.ref.root.page_id, dup_first_child));
    struct txn *txn = begin_ro(test);
    CN_CHECK(txn != nullptr);
    struct run_ctx ctx = test->b.ctx;
    ctx.cancel = &check_never;
    memset(&pages_state, 0, sizeof pages_state);
    dup_rows = 0;
    bool done = false;
    cn_status status = CN_OK;
    while (!done && (status == CN_OK || status == CN_PENDING))
        status = store_check_pages(txn, &ctx, UINT32_MAX, &pages_state, count_dup, nullptr, &done);
    CN_CHECK(status == CN_OK && dup_rows == 1);
    txn_rollback(txn);
}

CN_TEST(u_check_pages_duplicate_child)
{
    CN_CHECK(run_fault(dup_child_body));
}

static bool has_kind(uint8_t kind)
{
    for (uint32_t i = 0; i < n_seen && i < SEEN_MAX; i++)
        if (seen[i].kind == kind) return true;
    return false;
}

/* A page marked allocated but unreached is found when nothing changes. Here a writer commits between the first call and
 * the rest, so the allocation comparison may not report, and the only row is inexact. */
static void pages_writer_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *txn = begin_ro(test);
    CN_CHECK(txn != nullptr);
    struct run_ctx ctx = test->b.ctx;
    ctx.cancel = &check_never;
    n_seen = 0;
    memset(&pages_state, 0, sizeof pages_state);
    bool done = false;
    CN_CHECK(store_check_pages(txn, &ctx, 1, &pages_state, collect, nullptr, &done) == CN_OK && !done);
    struct txn *writer = begin_stmt(test);
    CN_CHECK(writer != nullptr);
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[10]};
    CN_CHECK(prop_set(writer, &owner, prop_p, 99) == CN_OK && end_commit(test, writer));
    CN_CHECK(sm_bit_edit(test, test->b.s.sm->file_pages - 2, true));
    cn_status status = CN_OK;
    while (!done && (status == CN_OK || status == CN_PENDING))
        status = store_check_pages(txn, &ctx, 1, &pages_state, collect, nullptr, &done);
    CN_CHECK(status == CN_OK && done);
    CN_CHECK(!has_kind(STORE_CHECK_UNREACHED) && !has_kind(STORE_CHECK_UNALLOCATED) &&
             !has_kind(STORE_CHECK_DUPLICATE));
    CN_CHECK(n_seen == 1 && has_kind(STORE_CHECK_INEXACT));
    txn_rollback(txn);
}

CN_TEST(u_check_pages_inexact_writer)
{
    CN_CHECK(run_fault(pages_writer_body));
}

/* Level 1 and level 2 on a graph with base trees and a delta: no problem, in one call and in small resumed calls. */
static void drained_clean_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK && n_seen == 0);
    CN_CHECK(pages_resume(txn, UINT32_MAX) == CN_OK && n_seen == 0);
    txn_rollback(txn);
    txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && check_resume(txn, G, 97, collect_pending) == CN_OK && n_seen == 0);
    CN_CHECK(pages_resume(txn, 7) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_drained_clean)
{
    CN_CHECK(run_fault_shape(drained_clean_body, true));
}

static buf_test_body *const fault_cases[] = {
    stat_total_body,    stat_label_body,    stat_prop_body,         missing_twin_body,
    missing_node_body,  duplicate_rel_body, label_missing_body,     label_extra_body,
    nprop_missing_body, nprop_extra_body,   eprop_missing_body,     eprop_extra_body,
    pages_clean_body,   pages_writes_body,  pages_unallocated_body, pages_unreached_body,
};

/* Every injected fault of the cases above, on the drained shape. */
CN_TEST(u_check_faults_drained)
{
    for (size_t i = 0; i < sizeof fault_cases / sizeof fault_cases[0]; i++)
        CN_CHECK(run_fault_shape(fault_cases[i], true));
}

/* The graph is dropped at the snapshot: its stat fault is not walked, and no listed graph reports it. */
static void dropped_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(add_stat(txn, key_stat(&key, STAT_NODES, 0, 0), 1) == CN_OK);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const cn_slice gname = {(const uint8_t *)"g", 1};
    const struct base_src gsrc = base_src_slice(&gname);
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, 0)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK && end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK && n_seen == 0);
    CN_CHECK(check_all_graphs(txn) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_dropped_graph)
{
    CN_CHECK(run_fault(dropped_body));
}

/* The indexed fixture: the drained shape with the three indexes declared before the nodes are written. */
static bool run_indexed(buf_test_body *body)
{
    with_indexes = true;
    const bool ok = run_fault_shape(body, true);
    with_indexes = false;
    return ok;
}

static cn_status put_quad(struct txn *txn, const uint64_t spog[4], bool *was_new)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_quad_put(txn, &wst, &wait, G, spog, was_new)) == CN_WAIT) spin(&wait);
    return status;
}

/* Inline xsd:integer term ids: the value plus 2^60 under the top bit, so no dictionary entry is needed. */
static uint64_t inl(uint64_t v)
{
    return (1ULL << 63) | ((1ULL << 60) + v);
}

static bool entry_of(struct txn *txn, uint64_t key_index, uint64_t prop, uint64_t node, uint8_t *key, uint32_t *len)
{
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node};
    bool present = false, cut = false;
    return store_key_entry(txn, key_index, &prop, 1, &owner, key, len, &present, &cut) == CN_OK && present;
}

/* Quads of the clean quad fixture, three in the default graph and one in named graph 77. */
static cn_status put_quads(struct txn *txn)
{
    const uint64_t q[4][4] = {{inl(1), inl(2), inl(3), 0},
                              {inl(1), inl(2), inl(4), 0},
                              {inl(5), inl(2), inl(3), 0},
                              {inl(1), inl(6), inl(3), 77}};
    for (uint32_t i = 0; i < 4; i++) {
        bool was_new = false;
        CN_TRY(put_quad(txn, q[i], &was_new));
    }
    return CN_OK;
}

static void index_clean_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_index_clean)
{
    CN_CHECK(run_indexed(index_clean_body));
}

static void index_missing_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    uint8_t key[FMT_KEY_MAX];
    uint32_t len = 0;
    CN_CHECK(entry_of(txn, KEYI_U, prop_p, node_ids[0], key, &len));
    CN_CHECK(del_logical(txn, (cn_slice){key, len}) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && count_is(STORE_CHECK_ENTRY_MISSING, FMT_KS_KEY, 1));
    CN_CHECK(seen[0].subject == ID_U && seen[0].key_len == len);
    txn_rollback(txn);
}

CN_TEST(u_check_entry_missing)
{
    CN_CHECK(run_indexed(index_missing_body));
}

/* The entry of node 0 is moved to node 2, which has no p: an entry with no covered row. */
static void index_extra_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    uint8_t key[FMT_KEY_MAX];
    uint32_t len = 0;
    CN_CHECK(entry_of(txn, KEYI_U, prop_p, node_ids[0], key, &len));
    for (uint32_t i = 0; i < 8; i++) key[len - 8 + i] = (uint8_t)(node_ids[2] >> (56 - 8 * i));
    const val_ref none = {.tag = FMT_TAG_NULL};
    CN_CHECK(put_logical(txn, (cn_slice){key, len}, &none) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && count_is(STORE_CHECK_ENTRY_EXTRA, FMT_KS_KEY, 1));
    CN_CHECK(seen[0].subject == ID_U);
    txn_rollback(txn);
}

CN_TEST(u_check_entry_extra)
{
    CN_CHECK(run_indexed(index_extra_body));
}

/* Node 6 of label A takes the value of node 0 in the unique index, so both owners hold it. */
static void index_unique_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    uint8_t old_key[FMT_KEY_MAX], dup_key[FMT_KEY_MAX];
    uint32_t old_len = 0, dup_len = 0;
    CN_CHECK(entry_of(txn, KEYI_U, prop_p, node_ids[6], old_key, &old_len));
    CN_CHECK(entry_of(txn, KEYI_U, prop_p, node_ids[0], dup_key, &dup_len));
    for (uint32_t i = 0; i < 8; i++) dup_key[dup_len - 8 + i] = (uint8_t)(node_ids[6] >> (56 - 8 * i));
    CN_CHECK(del_logical(txn, (cn_slice){old_key, old_len}) == CN_OK);
    struct store_key nprop;
    const val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = 1000};
    CN_CHECK(put_logical(txn, key_ids(&nprop, FMT_KS_NPROP, (const uint64_t[]){prop_p, node_ids[6]}, 2), &value) ==
             CN_OK);
    CN_CHECK(put_logical(txn, (cn_slice){dup_key, dup_len}, &value) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && count_is(STORE_CHECK_UNIQUE, FMT_KS_KEY, 1));
    CN_CHECK(seen[0].subject == ID_U);
    txn_rollback(txn);
}

CN_TEST(u_check_unique)
{
    CN_CHECK(run_indexed(index_unique_body));
}

static void index_stat_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(add_stat(txn, key_stat(&key, STAT_INDEX_KEYS, KEYI_X, 0), 1) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == STORE_CHECK_STAT && seen[0].stat == STAT_INDEX_KEYS);
    CN_CHECK(seen[0].subject == ID_X && seen[0].found == seen[0].expected + 1);
    txn_rollback(txn);
}

CN_TEST(u_check_index_stat)
{
    CN_CHECK(run_indexed(index_stat_body));
}

/* A dictionary row whose term has another id, which leaves one dictionary with a row more, and an index statistic one
 * too high: a sink that pauses at each finding gets each one once. */
static void pause_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    // Interning alone writes the dictionaries, and never a wrong row: this one is installed below the store.
    static const uint8_t term[10] = {FMT_DELTA_VALUE, FMT_TAG_INTEGER, 5};
    CN_CHECK(txn_test_install(arg, txn, key_ids(&key, FMT_KS_ID2TERM, (const uint64_t[]){4242}, 1),
                              (cn_slice){term, sizeof term}, 0) == CN_OK);
    CN_CHECK(add_stat(txn, key_stat(&key, STAT_INDEX_KEYS, KEYI_X, 0), 1) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_resume(txn, G, UINT32_MAX, collect_always_pending) == CN_OK && n_seen == 3);
    CN_CHECK(seen[0].kind == STORE_CHECK_TERM && seen[0].keyspace == FMT_KS_ID2TERM && seen[0].subject == 4242);
    CN_CHECK(seen[1].kind == STORE_CHECK_TERM && seen[1].keyspace == FMT_KS_TERM2ID);
    CN_CHECK(seen[1].expected == 1 && seen[1].found == 0);
    CN_CHECK(seen[2].kind == STORE_CHECK_STAT && seen[2].stat == STAT_INDEX_KEYS && seen[2].subject == ID_X);
    txn_rollback(txn);
}

CN_TEST(u_check_pause_once)
{
    CN_CHECK(run_indexed(pause_body));
}

static void quad_clean_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && put_quads(txn) == CN_OK && end_commit(arg, txn));
    txn = begin_stmt(arg);
    int64_t total = -1;
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 0);
    CN_CHECK(store_stat_read(txn, G, STAT_QUADS, (const uint64_t[]){0, 0, 0}, &total) == CN_OK && total == 4);
    txn_rollback(txn);
}

CN_TEST(u_check_quad_clean)
{
    CN_CHECK(run_indexed(quad_clean_body));
}

/* The quad (1, 2, 3) of the default graph is removed from POSG only. */
static void quad_order_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && put_quads(txn) == CN_OK && end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(del_logical(txn, key_ids(&key, FMT_KS_POSG, (const uint64_t[]){inl(2), inl(3), inl(1), 0}, 4)) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(count_is(STORE_CHECK_QUAD, FMT_KS_SPOG, 1));
    txn_rollback(txn);
}

CN_TEST(u_check_quad_order)
{
    CN_CHECK(run_indexed(quad_order_body));
}

/* A quad whose subject is an id that is neither inline nor in the dictionary. */
static void term_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    const uint64_t spog[4] = {4242, inl(2), inl(3), 0};
    bool was_new = false;
    CN_CHECK(put_quad(txn, spog, &was_new) == CN_OK && end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(count_is(STORE_CHECK_TERM, FMT_KS_ID2TERM, 1));
    const struct seen *term = find_seen(STORE_CHECK_TERM, FMT_KS_ID2TERM);
    CN_CHECK(term != nullptr && term->subject == 4242);
    txn_rollback(txn);
}

CN_TEST(u_check_term)
{
    CN_CHECK(run_indexed(term_body));
}

/* A KS_LABEL row of node 0 for a label id that no name has. */
static void name_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    const val_ref none = {.tag = FMT_TAG_NULL};
    struct store_key key;
    CN_CHECK(put_logical(txn, key_ids(&key, FMT_KS_LABEL, (const uint64_t[]){999999, node_ids[0]}, 2), &none) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(count_is(STORE_CHECK_NAME, FMT_KS_NAMES, 1));
    const struct seen *name = find_seen(STORE_CHECK_NAME, FMT_KS_NAMES);
    CN_CHECK(name != nullptr && name->subject == 999999);
    txn_rollback(txn);
}

CN_TEST(u_check_name)
{
    CN_CHECK(run_indexed(name_body));
}

static void quad_stat_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && put_quads(txn) == CN_OK && end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    struct store_key key;
    CN_CHECK(add_stat(txn, key_stat(&key, STAT_QUADS, inl(2), 0), 1) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(count_is(STORE_CHECK_STAT, FMT_KS_STATDELTA, 1));
    CN_CHECK(seen[0].stat == STAT_QUADS && seen[0].subject == inl(2));
    txn_rollback(txn);
}

CN_TEST(u_check_quad_stat)
{
    CN_CHECK(run_indexed(quad_stat_body));
}

enum : uint32_t { CUT_LEN = 600, CUT_TAIL = 500 };

static cn_status prop_bytes(struct txn *txn, const struct store_owner *owner, uint64_t prop, const uint8_t *bytes,
                            uint32_t len)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {bytes, len}};
    cn_status status = CN_OK;
    while ((status = store_prop_set(txn, &wst, &wait, owner, prop, &val)) == CN_WAIT) spin(&wait);
    return status;
}

/* Two 600-byte values that are equal in their first 400 bytes: a cut key of each, with the same prefix and different
 * hashes. */
static void cut_value(uint8_t *out, uint8_t tail)
{
    memset(out, 'a', CUT_LEN);
    out[CUT_TAIL] = tail;
}

static void cut_distinct_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    uint8_t x[CUT_LEN], y[CUT_LEN];
    cut_value(x, 'x');
    cut_value(y, 'y');
    const struct store_owner a = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[0]};
    const struct store_owner b = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[6]};
    CN_CHECK(prop_bytes(txn, &a, prop_p, x, CUT_LEN) == CN_OK);
    CN_CHECK(prop_bytes(txn, &b, prop_p, y, CUT_LEN) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 0);
    txn_rollback(txn);
}

CN_TEST(u_check_cut_distinct)
{
    CN_CHECK(run_indexed(cut_distinct_body));
}

/* Two cut entries counted in STAT_INDEX_KEYS, and one more counted: the count is the finding of the statistic. */
static void cut_stat_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    uint8_t x[CUT_LEN], y[CUT_LEN];
    cut_value(x, 'x');
    cut_value(y, 'y');
    const struct store_owner a = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[0]};
    const struct store_owner b = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[6]};
    CN_CHECK(prop_bytes(txn, &a, prop_p, x, CUT_LEN) == CN_OK);
    CN_CHECK(prop_bytes(txn, &b, prop_p, y, CUT_LEN) == CN_OK);
    struct store_key key;
    CN_CHECK(add_stat(txn, key_stat(&key, STAT_INDEX_KEYS, KEYI_U, 0), 1) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == STORE_CHECK_STAT && seen[0].stat == STAT_INDEX_KEYS);
    CN_CHECK(seen[0].subject == ID_U && seen[0].expected == 2 && seen[0].found == 3);
    txn_rollback(txn);
}

CN_TEST(u_check_cut_stat)
{
    CN_CHECK(run_indexed(cut_stat_body));
}

/* Node 6 of label A takes the cut value of node 0 in the unique index, so both owners hold equal full values. */
static void cut_duplicate_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    uint8_t x[CUT_LEN];
    cut_value(x, 'x');
    const struct store_owner a = {.kind = FMT_TAG_NODE, .graph = G, .node = node_ids[0]};
    CN_CHECK(prop_bytes(txn, &a, prop_p, x, CUT_LEN) == CN_OK);
    uint8_t old_key[FMT_KEY_MAX], dup_key[FMT_KEY_MAX];
    uint32_t old_len = 0, dup_len = 0;
    CN_CHECK(entry_of(txn, KEYI_U, prop_p, node_ids[6], old_key, &old_len));
    CN_CHECK(entry_of(txn, KEYI_U, prop_p, node_ids[0], dup_key, &dup_len));
    for (uint32_t i = 0; i < 8; i++) dup_key[dup_len - 8 + i] = (uint8_t)(node_ids[6] >> (56 - 8 * i));
    CN_CHECK(del_logical(txn, (cn_slice){old_key, old_len}) == CN_OK);
    const val_ref value = {.tag = FMT_TAG_STRING, .u.s = {x, CUT_LEN}};
    const val_ref none = {.tag = FMT_TAG_NULL};
    struct store_key nprop, stat;
    CN_CHECK(put_logical(txn, key_ids(&nprop, FMT_KS_NPROP, (const uint64_t[]){prop_p, node_ids[6]}, 2), &value) ==
             CN_OK);
    CN_CHECK(put_logical(txn, (cn_slice){dup_key, dup_len}, &none) == CN_OK);
    CN_CHECK(add_stat(txn, key_stat(&stat, STAT_INDEX_KEYS, KEYI_U, 0), 1) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && count_is(STORE_CHECK_UNIQUE, FMT_KS_KEY, 1));
    CN_CHECK(seen[0].subject == ID_U);
    txn_rollback(txn);
}

CN_TEST(u_check_cut_duplicate)
{
    CN_CHECK(run_indexed(cut_duplicate_body));
}

/* The entry of relationship 0 in the relationship index is gone. */
static void rel_missing_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr);
    const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP,
                                      .graph = G,
                                      .node = node_ids[0],
                                      .type = rtype,
                                      .dst = node_ids[1],
                                      .rel_id = rel_ids[0]};
    uint8_t key[FMT_KEY_MAX];
    uint32_t len = 0;
    bool present = false, cut = false;
    CN_CHECK(store_key_entry(txn, KEYI_R, &prop_w, 1, &owner, key, &len, &present, &cut) == CN_OK && present);
    CN_CHECK(del_logical(txn, (cn_slice){key, len}) == CN_OK);
    CN_CHECK(end_commit(arg, txn));
    txn = begin_stmt(arg);
    CN_CHECK(txn != nullptr && check_graph(txn, G) == CN_OK);
    CN_CHECK(n_seen == 1 && count_is(STORE_CHECK_ENTRY_MISSING, FMT_KS_KEY, 1));
    CN_CHECK(seen[0].subject == ID_R && seen[0].key_len == len);
    txn_rollback(txn);
}

CN_TEST(u_check_rel_entry_missing)
{
    CN_CHECK(run_indexed(rel_missing_body));
}

/* ---- the checks beside maintenance: k records, then a drain step and a checkpoint, then the rest ---- */

enum : uint32_t { ILV_FAULT_CALLS = 3 };
static uint32_t ilv_k;
static bool ilv_ended; /* the first call of the round took the whole walk: no record is left past k */
static uint64_t ilv_root;

/* A drain step that may fail on a damaged page, then the publication that a checkpoint makes. */
static void maintain(struct txn_test *test)
{
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_drain_step(check_store, &test->b.ctx, &check_maint, &wait)) == CN_WAIT) spin(&wait);
    sch_gate_freeze(test->env.gate);
    buf_pool *pool = bt_test_pool(&test->b);
    buf_epoch_advance(pool, test->b.s.file.slot);
    txn_view_publish(test->mgr, buf_epoch(pool, test->b.s.file.slot));
    sch_gate_release(test->env.gate);
}

static cn_status pages_call(struct txn *txn, const struct run_ctx *ctx, uint32_t rows, bool *done)
{
    return store_check_pages(txn, ctx, rows, &pages_state, collect, nullptr, done);
}

static cn_status model_call(struct txn *txn, const struct run_ctx *ctx, uint32_t rows, bool *done)
{
    return store_check_graph(txn, ctx, G, rows, &check_state, check_iters, collect, nullptr, done);
}

typedef cn_status walk_call(struct txn *txn, const struct run_ctx *ctx, uint32_t rows, bool *done);

/* One call of k records, a drain step and a checkpoint, then the rest in one call. */
static cn_status ilv_walk(struct txn_test *test, struct txn *txn, walk_call *call, uint32_t k)
{
    struct run_ctx ctx = test->b.ctx;
    ctx.cancel = &check_never;
    n_seen = 0;
    memset(&pages_state, 0, sizeof pages_state);
    memset(&check_state, 0, sizeof check_state);
    bool done = false;
    cn_status status = CN_OK;
    if (k > 0) status = call(txn, &ctx, k, &done);
    ilv_ended = done;
    if (!done && (status == CN_OK || status == CN_PENDING)) maintain(test);
    while (!done && (status == CN_OK || status == CN_PENDING)) status = call(txn, &ctx, UINT32_MAX, &done);
    return status;
}

/* Only the inexact row: the allocation comparison is withheld while maintenance runs, and nothing else is reported. */
static bool only_inexact(void)
{
    if (n_seen > SEEN_MAX) return false;
    for (uint32_t i = 0; i < n_seen; i++)
        if (seen[i].kind != STORE_CHECK_INEXACT) return false;
    return true;
}

static void ilv_pages_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && ilv_walk(arg, txn, pages_call, ilv_k) == CN_OK && only_inexact());
    txn_rollback(txn);
}

static void ilv_model_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = begin_ro(arg);
    CN_CHECK(txn != nullptr && ilv_walk(arg, txn, model_call, ilv_k) == CN_OK && n_seen == 0);
    txn_rollback(txn);
}

/* The page check with a drain step and a checkpoint after every record count, until no record is left: no finding but
 * the inexact row, on a clean graph. */
CN_TEST(u_check_pages_interleaved)
{
    ilv_ended = false;
    for (ilv_k = 0; !ilv_ended && *failed == 0; ilv_k++) CN_CHECK(run_prepared(small_drained_body, ilv_pages_body));
    CN_CHECK(ilv_k > 2);
}

/* The model check with a drain step and a checkpoint after every record count, until no record is left: no finding. */
CN_TEST(u_check_model_interleaved)
{
    ilv_ended = false;
    for (ilv_k = 0; !ilv_ended && *failed == 0; ilv_k++) CN_CHECK(run_prepared(small_drained_body, ilv_model_body));
    CN_CHECK(ilv_k > 2);
}

/* A page of the delta's root that no longer matches its checksum: the page check reports it while the drain and the
 * checkpoint run beside it, and reports nothing else but the inexact row. */
static bool page_damage(struct txn_test *test, uint64_t page)
{
    uint8_t *bytes = test->b.s.base.scratch;
    buf_pool *pool = bt_test_pool(&test->b);
    bt_test_publish(&test->b);
    if (buf_flush_gen(pool, test->b.s.file.slot, buf_epoch(pool, test->b.s.file.slot) - 1) != CN_OK ||
        !buf_test_evicts(pool, test->b.s.file.slot, page) ||
        buf_test_io(&test->b.s.base, test->b.s.file.file, OS_IO_READ, page, bytes) != CN_OK)
        return false;
    bytes[100] ^= 0x5a;
    return buf_test_io(&test->b.s.base, test->b.s.file.file, OS_IO_WRITE, page, bytes) == CN_OK;
}

static bool only_damage_and_inexact(void)
{
    if (n_seen > SEEN_MAX) return false;
    for (uint32_t i = 0; i < n_seen; i++) {
        const bool corrupt_root = seen[i].kind == STORE_CHECK_CORRUPT && seen[i].subject == ilv_root;
        if (!corrupt_root && seen[i].kind != STORE_CHECK_INEXACT) return false;
    }
    return has_kind(STORE_CHECK_CORRUPT);
}

static void fault_maint_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(test->mgr->delta.ref.height >= 2);
    ilv_root = test->mgr->delta.ref.root.page_id;
    CN_CHECK(page_damage(test, ilv_root));
    for (uint32_t k = 1; k <= ILV_FAULT_CALLS; k++) {
        struct txn *txn = begin_ro(test);
        CN_CHECK(txn != nullptr);
        CN_CHECK(ilv_walk(test, txn, pages_call, k) == CN_OK && only_damage_and_inexact());
        txn_rollback(txn);
    }
}

CN_TEST(u_check_fault_under_maintenance)
{
    CN_CHECK(run_prepared(fault_body, fault_maint_body));
}
