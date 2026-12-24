/* The Algorithm operator through exec over a real store: names to ids, rows with the input's cells, one run at any N.
 */
#include <string.h>

#include "alg.h"
#include "exec_internal.h"
#include "refused.h"
#include "store.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100 };
enum : uint32_t { NODES = 6, ROWS_MAX = 16, TURNS_MAX = 10000 };

struct op_test {
    struct txn_test txn;
    _Atomic uint32_t cancel;
    struct plan_arena arena;
    struct val_ctx vals;
    struct exec_ctx ctx;
    uint64_t nodes[NODES];
    uint64_t found[ROWS_MAX][3]; /* input cell, node, component */
    uint32_t n_found;
};

static struct op_test op_fixture;

static cn_status op_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    return txn_test_publish((struct txn_test *)(void *)ckpt, txn);
}

/* A body runs in one turn, so it waits for a task on another worker by spinning. */
static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) cn_test_yield();
}

static struct txn *begin_stmt(struct op_test *test)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(test->txn.mgr, 0, nullptr, 1, &txn) != CN_OK) return nullptr;
    if (txn_stmt_begin(txn, true, &stmt_no) != CN_OK || store_stmt_open(txn, &test->ctx.run) != CN_OK) return nullptr;
    return txn;
}

static bool end_commit(struct op_test *test, struct txn *txn)
{
    return txn_stmt_end(txn, CN_OK) == CN_OK && txn_test_commit(&test->txn, txn) == CN_OK;
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, strlen(name)}};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, kind, 0, 0, &val, 1, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static uint64_t set_id(struct txn *txn, uint64_t label)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, &label, 1, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static uint64_t node(struct txn *txn, uint64_t set)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    return store_node_create(txn, &wst, &wait, G, set, &id) == CN_OK ? id : 0;
}

static bool rel(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    return store_rel_create(txn, &wst, &wait, G, src, type, dst, &id) == CN_OK;
}

static plan_ref object(struct op_test *test, const void *bytes, uint32_t n)
{
    plan_ref ref = 0;
    void *pinned = nullptr;
    if (plan_arena_alloc(&test->arena, n, &ref) != CN_OK || plan_arena_pin(&test->arena, ref, &pinned) != CN_OK)
        return 0;
    memcpy(pinned, bytes, n);
    plan_arena_unpin(&test->arena, ref);
    return ref;
}

/* A node whose columns hold the n value tags of tags. */
static plan_ref plan_node(struct op_test *test, uint16_t kind, plan_ref child, plan_ref params, const uint8_t *tags,
                          uint32_t n)
{
    plan_ref ref = 0, columns = 0;
    for (uint32_t i = 0; i < n; i++) {
        const struct plan_column column = {.type = {.tags = 1u << tags[i]}, .kind = PLAN_COL_VALUE};
        if (plan_list_append(&test->arena, &columns, object(test, &column, sizeof column)) != CN_OK) return 0;
    }
    struct plan_node *pinned = nullptr;
    if (plan_node_new(&test->arena, kind, &ref) != CN_OK) return 0;
    if (child != 0 && plan_node_child_add(&test->arena, ref, child) != CN_OK) return 0;
    if (plan_node_pin(&test->arena, ref, &pinned) != CN_OK) return 0;
    pinned->params = params;
    pinned->columns = columns;
    plan_node_unpin(&test->arena, ref);
    return ref;
}

struct enc_sink {
    struct val_sink base;
    uint8_t bytes[256];
    uint32_t len;
};

static cn_status enc_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct enc_sink *out = (struct enc_sink *)sink;
    if (n > sizeof out->bytes - out->len) return CN_ERR_ARGUMENT;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static plan_ref constant(struct op_test *test, const val_ref *value)
{
    struct enc_sink sink = {.base.write = enc_write};
    if (val_encode(value, &sink.base) != CN_OK) return 0;
    const struct plan_expr expr = {.kind = PLAN_EXPR_CONST, .arg = object(test, sink.bytes, sink.len), .aux = sink.len};
    return object(test, &expr, sizeof expr);
}

/* A list of one string. */
static plan_ref name_list(struct op_test *test, const char *name)
{
    struct enc_sink items = {.base.write = enc_write};
    const val_ref item = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, strlen(name)}};
    if (val_encode(&item, &items.base) != CN_OK) return 0;
    uint8_t body[300];
    base_wcursor cur = {body, body + sizeof body};
    if (!base_wr_leb128(&cur, 1) || !base_wr_leb128(&cur, items.len)) return 0;
    memcpy(cur.p, items.bytes, items.len);
    const val_ref list = {.tag = FMT_TAG_LIST, .u.s = {body, (uint64_t)(cur.p - body) + items.len}};
    return constant(test, &list);
}

/* Values (one row of 7), Algorithm name over the labels [label] and the types ['R'] with both columns, under Result;
 * each row goes to test->found. */
static cn_status run_algo(struct op_test *test, const char *name, const char *label, uint32_t n_workers)
{
    const struct func_entry *entry = nullptr;
    CN_TRY(exec_func_find(test->ctx.funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, 2, &entry));
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return CN_ERR_INTERNAL;
    plan_ref row = 0, rows = 0, args = 0, yields = 0, columns = 0;
    CN_TRY(plan_list_append(&test->arena, &row, constant(test, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 7})));
    CN_TRY(plan_list_append(&test->arena, &rows, row));
    CN_TRY(plan_list_append(&test->arena, &args, name_list(test, label)));
    CN_TRY(plan_list_append(&test->arena, &args, name_list(test, "R")));
    for (uint32_t col = 0; col < 3; col++) {
        if (col > 0) CN_TRY(plan_list_append(&test->arena, &yields, col));
        CN_TRY(plan_list_append(&test->arena, &columns, col));
    }
    const struct plan_values values = {.n_rows = 1, .n_cols = 1, .rows = rows};
    const struct plan_procedure_call call = {.func = exec_func_id(test->ctx.funcs, entry),
                                             .mode = FUNC_FX_READS,
                                             .args = args,
                                             .yields = yields,
                                             .graph = G};
    const struct plan_result result = {.columns = columns};
    static const uint8_t tags[3] = {FMT_TAG_INTEGER, FMT_TAG_NODE, FMT_TAG_INTEGER};
    plan_ref root = plan_node(test, PLAN_OP_VALUES, 0, object(test, &values, sizeof values), tags, 1);
    root = plan_node(test, PLAN_OP_ALGORITHM, root, object(test, &call, sizeof call), tags, 3);
    CN_TRY(plan_effect_add(&test->arena, root, false, PLAN_EFFECT_GRAPH, G));
    root = plan_node(test, PLAN_OP_RESULT, root, object(test, &result, sizeof result), tags, 3);
    struct sch_wait_desc wait = {0};
    test->ctx.txn = txn;
    test->ctx.wait = &wait;
    test->ctx.n_workers = n_workers;
    test->n_found = 0;
    static struct exec_stmt stmt;
    cn_status status = exec_stmt_open(&stmt, &test->ctx, root, 16);
    for (uint32_t turn = 0; (status == CN_OK || status == CN_PENDING || status == CN_WAIT) && turn < TURNS_MAX;
         turn++) {
        if (status == CN_WAIT && wait.word != nullptr) spin(&wait);
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        struct exec_batch *batch = slab.ptr;
        for (uint32_t i = 0; i < batch->rows && test->n_found < ROWS_MAX; i++, test->n_found++) {
            val_ref cells[3];
            for (uint32_t col = 0; col < 3; col++) exec_cell_get(batch, col, i, &cells[col]);
            uint64_t *out = test->found[test->n_found];
            out[0] = cells[0].tag == FMT_TAG_INTEGER ? (uint64_t)cells[0].u.i : UINT64_MAX;
            out[1] = UINT64_MAX;
            if (cells[1].tag == FMT_TAG_NODE) memcpy(&out[1], cells[1].u.raw + 8, 8);
            out[2] = cells[2].tag == FMT_TAG_INTEGER ? (uint64_t)cells[2].u.i : UINT64_MAX;
        }
        exec_batch_unref(test->ctx.lobs, batch);
        mem_slab_put(test->ctx.run.runtime, test->ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    test->ctx.txn = nullptr;
    test->ctx.wait = nullptr;
    if (status != CN_EOF) {
        (void)end_commit(test, txn);
        return status;
    }
    return end_commit(test, txn) ? CN_OK : CN_ERR_INTERNAL;
}

/* Components {0, 1, 2}, {3, 4} and {5} of the test's nodes. Each row holds the input's 7, a node and its component. */
static bool wcc_rows(const struct op_test *test)
{
    static const uint32_t root[NODES] = {0, 0, 0, 3, 3, 5};
    if (test->n_found != NODES) return false;
    for (uint32_t i = 0; i < NODES; i++) {
        const uint64_t *row = test->found[i];
        if (row[0] != 7 || row[1] != test->nodes[i] || row[2] != test->nodes[root[i]]) return false;
    }
    return true;
}

/* The nodes of the two chains and the lone one in topological order, from the adjacency. */
static bool topo_rows(const struct op_test *test)
{
    static const uint32_t order[NODES] = {0, 2, 1, 4, 3, 5};
    if (test->n_found != NODES) return false;
    for (uint32_t i = 0; i < NODES; i++)
        if (test->found[i][1] != test->nodes[order[i]] || test->found[i][2] != i) return false;
    return true;
}

static void op_body(void *arg, uint32_t, int *failed)
{
    struct op_test *test = arg;
    CN_CHECK(plan_arena_open(&test->arena, &test->ctx.run) == CN_OK);
    CN_CHECK(exec_lobs_open(&test->ctx.lobs, &test->ctx.run) == CN_OK);
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->ctx.run.runtime, test->ctx.run.account) == CN_OK);
    CN_CHECK(alg_register(funcs) == CN_OK);
    test->ctx.funcs = funcs;

    struct sch_wait_desc wait = {0};
    struct store_wstate wst = {0};
    const cn_slice dname = {(const uint8_t *)"default", 7}, gname = {(const uint8_t *)"g", 1};
    const struct base_src dsrc = base_src_slice(&dname), gsrc = base_src_slice(&gname);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    CN_CHECK(txn_system_begin(test->txn.mgr, &sys) == CN_OK && txn_stmt_begin(sys, true, &sys_stmt) == CN_OK);
    CN_CHECK(store_graph_create(sys, &wst, &wait, &dsrc, 1) == CN_OK);
    CN_CHECK(txn_stmt_end(sys, CN_OK) == CN_OK && txn_test_publish(&test->txn, sys) == CN_OK);
    txn_system_end(sys);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    memset(&wst, 0, sizeof wst);
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK && end_commit(test, txn));

    // Nodes P form a chain of three, a pair and one alone, joined by R. One Q node is joined to the chain by S.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t label = name_id(txn, FMT_NAME_LABEL, "P"), other = name_id(txn, FMT_NAME_LABEL, "Q");
    const uint64_t type = name_id(txn, FMT_NAME_RTYPE, "R"), side = name_id(txn, FMT_NAME_RTYPE, "S");
    const uint64_t set = set_id(txn, label), other_set = set_id(txn, other);
    CN_CHECK(label && other && type && side && set && other_set);
    for (uint32_t i = 0; i < NODES; i++) test->nodes[i] = node(txn, set);
    const uint64_t stray = node(txn, other_set);
    CN_CHECK(rel(txn, test->nodes[0], type, test->nodes[1]) && rel(txn, test->nodes[2], type, test->nodes[1]));
    CN_CHECK(rel(txn, test->nodes[4], type, test->nodes[3]) && rel(txn, stray, side, test->nodes[5]));
    CN_CHECK(end_commit(test, txn));

    CN_CHECK(run_algo(test, "algo.wcc", "P", 1) == CN_OK && wcc_rows(test));
    CN_CHECK(run_algo(test, "algo.topological_sort", "P", 1) == CN_OK && topo_rows(test));
    // An unknown name is an argument error, not an empty view.
    CN_CHECK(run_algo(test, "algo.wcc", "Nope", 1) == CN_ERR_ARGUMENT);

    exec_lobs_close(test->ctx.lobs);
    exec_funcs_close(funcs);
    plan_arena_close(&test->arena);
}

/* At N = 16 the algorithm still runs once and gives the same six rows. */
static void single_body(void *arg, uint32_t, int *failed)
{
    struct op_test *test = arg;
    CN_CHECK(plan_arena_open(&test->arena, &test->ctx.run) == CN_OK);
    CN_CHECK(exec_lobs_open(&test->ctx.lobs, &test->ctx.run) == CN_OK);
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->ctx.run.runtime, test->ctx.run.account) == CN_OK);
    CN_CHECK(alg_register(funcs) == CN_OK);
    test->ctx.funcs = funcs;
    CN_CHECK(run_algo(test, "algo.wcc", "P", 16) == CN_OK && wcc_rows(test));
    CN_CHECK(run_algo(test, "algo.topological_sort", "P", 16) == CN_OK && topo_rows(test));
    exec_lobs_close(test->ctx.lobs);
    exec_funcs_close(funcs);
    plan_arena_close(&test->arena);
}

/* A run ended by a refused page at each of its steps and rows in turn: each row still once. */
static void refused_body(void *arg, uint32_t, int *failed)
{
    struct op_test *test = arg;
    CN_CHECK(plan_arena_open(&test->arena, &test->ctx.run) == CN_OK);
    CN_CHECK(exec_lobs_open(&test->ctx.lobs, &test->ctx.run) == CN_OK);
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->ctx.run.runtime, test->ctx.run.account) == CN_OK);
    CN_CHECK(refused_alg_register(funcs) == CN_OK);
    test->ctx.funcs = funcs;
    static const struct {
        const char *name;
        bool (*rows)(const struct op_test *);
    } algos[] = {{"algo.wcc", wcc_rows}, {"algo.topological_sort", topo_rows}};
    for (uint32_t i = 0; i < 2; i++) {
        refusal = (struct refusal){0};
        CN_CHECK(run_algo(test, algos[i].name, "P", 1) == CN_OK && algos[i].rows(test));
        const uint64_t calls = refusal.calls;
        CN_CHECK(calls > NODES);
        for (uint64_t at = 1; at <= calls; at++) {
            refusal = (struct refusal){.at = at};
            CN_CHECK(run_algo(test, algos[i].name, "P", 1) == CN_OK && algos[i].rows(test) && refusal.calls > at);
        }
    }
    exec_lobs_close(test->ctx.lobs);
    exec_funcs_close(funcs);
    plan_arena_close(&test->arena);
}

static void op_run(int *failed, buf_test_body *first, buf_test_body *second)
{
    struct op_test *test = &op_fixture;
    CN_CHECK(txn_test_start_n(&test->txn, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t hash_key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->txn.b.s.base.runtime, test->txn.mgr, hash_key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->txn.env.store = store;
    test->txn.env.commit = op_commit;
    test->txn.env.stmt_clear = store_stmt_clear;
    test->vals.zones = val_tz_table();
    test->ctx = (struct exec_ctx){
        .run = test->txn.b.ctx, .sch = test->txn.b.s.base.sch, .arena = &test->arena, .vals = &test->vals};
    test->ctx.run.cancel = &test->cancel;
    CN_CHECK(buf_test_run(&test->txn.b.s.base, 1, first, test));
    CN_CHECK(buf_test_run(&test->txn.b.s.base, 1, second, test));
    store_close(store);
    txn_test_stop(&test->txn);
}

CN_TEST(u_alg_single_instance)
{
    op_run(failed, op_body, single_body);
}

CN_TEST(u_alg_op_refused)
{
    op_run(failed, op_body, refused_body);
}
