#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint64_t { GRAPH = 3, OTHER_GRAPH = 9, T1 = 21, T2 = 22, T3 = 23 };
enum : uint32_t { NODE_TAGS = 1u << FMT_TAG_NODE, REL_TAGS = 1u << FMT_TAG_RELATIONSHIP };

static struct exec_test fixture;
static uint8_t fake_txn;

/* 1 -T1-> 2, 1 -T1-> 3 twice, 1 -T2-> 3, 1 -T1-> 1, 1 -T1-> 4, 4 -T1-> 1, and 1 -T1-> 2 in another graph. Rel ids are
 * 500 and up, in this order. */
static void graph(void)
{
    sd_reset();
    for (uint64_t id = 1; id <= 5; id++) sd_node_add(GRAPH, id);
    sd_rel_add(GRAPH, 1, T1, 2);
    sd_rel_add(GRAPH, 1, T1, 3);
    sd_rel_add(GRAPH, 1, T1, 3);
    sd_rel_add(GRAPH, 1, T2, 3);
    sd_rel_add(GRAPH, 1, T1, 1);
    sd_rel_add(GRAPH, 1, T1, 4);
    sd_rel_add(GRAPH, 4, T1, 1);
    sd_rel_add(OTHER_GRAPH, 1, T1, 2);
}

static plan_ref node_const(uint64_t id)
{
    if (id == 0) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
    val_ref value = exec_element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, id}, 2);
    return exec_test_const(&fixture, &value);
}

static plan_ref type_label(uint64_t id)
{
    return exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, id, 0, 0);
}

/* Values of nodes (0 for null) in n_cols columns, then the expand, then Result over every column. */
static plan_ref expand_plan(uint32_t n_rows, uint32_t n_cols, const uint64_t *nodes, struct plan_expand params,
                            uint16_t kind)
{
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    plan_ref cells[400] = {0};
    for (uint32_t i = 0; i < n_rows * n_cols; i++) cells[i] = node_const(nodes[i]);
    plan_ref root = exec_test_values(&fixture, n_rows, n_cols, cells, tags);
    params.graph = GRAPH;
    uint32_t n_out = kind == PLAN_OP_EXPAND_INTO ? n_cols + 1 : n_cols + 2;
    const uint32_t out_tags[] = {NODE_TAGS, n_cols == 2 ? NODE_TAGS : REL_TAGS, n_cols == 2 ? REL_TAGS : NODE_TAGS};
    root = exec_test_node(&fixture, kind, root, &params, sizeof params, n_out, out_tags);
    return exec_test_result(&fixture, root, n_out, out_tags);
}

static bool rows_are(plan_ref root, const char *want)
{
    char text[2048];
    uint32_t batches = 0;
    cn_status status = exec_test_rows(&fixture, root, 40, text, sizeof text, &batches);
    bool same = status == CN_OK && store_dbl.open_iters == 0 && strcmp(text, want) == 0;
    if (!same) printf("  status %d got %s\n  want %s\n", (int)status, text, want);
    return same && exec_test_refused(&fixture, root, 40, want);
}

static void typed_and_untyped(int *failed)
{
    const uint64_t one[] = {1};
    struct plan_expand out_any = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT};
    CN_CHECK(rows_are(expand_plan(1, 1, one, out_any, PLAN_OP_EXPAND),
                      "n1,r504,n1;n1,r500,n2;n1,r501,n3;n1,r502,n3;n1,r505,n4;n1,r503,n3;"));
    struct plan_expand both_t1 = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_BOTH, .types = type_label(T1)};
    CN_CHECK(rows_are(expand_plan(1, 1, one, both_t1, PLAN_OP_EXPAND),
                      "n1,r504,n1;n1,r500,n2;n1,r501,n3;n1,r502,n3;n1,r505,n4;n1,r506,n4;"));
    plan_ref t2_or_t3 = exec_test_expr(&fixture, PLAN_EXPR_OR, 0, 0, 0, 3, type_label(T3), type_label(T2),
                                       exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, 0, 0));
    struct plan_expand listed = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT, .types = t2_or_t3};
    CN_CHECK(rows_are(expand_plan(1, 1, one, listed, PLAN_OP_EXPAND), "n1,r503,n3;"));
    plan_ref not_t1 = exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, type_label(T1));
    struct plan_expand negated = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT, .types = not_t1};
    CN_CHECK(rows_are(expand_plan(1, 1, one, negated, PLAN_OP_EXPAND), "n1,r503,n3;"));
    struct plan_expand in_any = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_IN};
    CN_CHECK(rows_are(expand_plan(1, 1, one, in_any, PLAN_OP_EXPAND), "n1,r504,n1;n1,r506,n4;"));
}

static void optional_and_into(int *failed)
{
    const uint64_t starts[] = {1, 5, 0};
    struct plan_expand optional = {.from_col = 0,
                                   .to_col = 2,
                                   .rel_col = 1,
                                   .direction = PLAN_DIR_OUT,
                                   .flags = PLAN_PARAM_OPTIONAL,
                                   .types = type_label(T2)};
    CN_CHECK(rows_are(expand_plan(3, 1, starts, optional, PLAN_OP_EXPAND), "n1,r503,n3;n5,-,-;-,-,-;"));
    const uint64_t pairs[] = {1, 3, 3, 1, 1, 1};
    struct plan_expand into_t1 = {
        .from_col = 0, .to_col = 1, .rel_col = 2, .direction = PLAN_DIR_OUT, .types = type_label(T1)};
    CN_CHECK(rows_are(expand_plan(3, 2, pairs, into_t1, PLAN_OP_EXPAND_INTO), "n1,n3,r501;n1,n3,r502;n1,n1,r504;"));
    struct plan_expand into_any = {.from_col = 0, .to_col = 1, .rel_col = 2, .direction = PLAN_DIR_BOTH};
    CN_CHECK(rows_are(expand_plan(3, 2, pairs, into_any, PLAN_OP_EXPAND_INTO),
                      "n1,n3,r501;n1,n3,r502;n1,n3,r503;n3,n1,r501;n3,n1,r502;n3,n1,r503;n1,n1,r504;"));
}

/* 300 starts overflow several output batches. Each batch resumes at its kept key, so every start gives the same text
 * one. */
static void resume(int *failed, struct plan_expand params, const char *one)
{
    enum : uint32_t { STARTS = 300 };
    uint64_t starts[STARTS] = {0};
    for (uint32_t i = 0; i < STARTS; i++) starts[i] = 1;
    static char text[STARTS * 6 * 16];
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, expand_plan(STARTS, 1, starts, params, PLAN_OP_EXPAND), 40, text, sizeof text,
                            &batches) == CN_OK);
    CN_CHECK(batches > 1 && store_dbl.open_iters == 0);
    size_t len = strlen(one);
    bool same = strlen(text) == len * STARTS;
    for (uint32_t i = 0; i < STARTS && same; i++) same = memcmp(text + i * len, one, len) == 0;
    CN_CHECK(same);
}

/* The where predicate sees the output row: column 2 is the neighbour. */
static void optional_where(int *failed)
{
    const uint64_t starts[] = {1, 5, 0};
    plan_ref to_n3 =
        exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, exec_test_col(&fixture, 2), node_const(3));
    plan_ref to_n5 =
        exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, exec_test_col(&fixture, 2), node_const(5));
    struct plan_expand optional = {.from_col = 0,
                                   .to_col = 2,
                                   .rel_col = 1,
                                   .direction = PLAN_DIR_OUT,
                                   .flags = PLAN_PARAM_OPTIONAL,
                                   .where = to_n3};
    CN_CHECK(rows_are(expand_plan(3, 1, starts, optional, PLAN_OP_EXPAND),
                      "n1,r501,n3;n1,r502,n3;n1,r503,n3;n5,-,-;-,-,-;"));
    const uint64_t one[] = {1};
    optional.where = to_n5;
    CN_CHECK(rows_are(expand_plan(1, 1, one, optional, PLAN_OP_EXPAND), "n1,-,-;"));
    struct plan_expand strict = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT, .where = to_n5};
    CN_CHECK(rows_are(expand_plan(1, 1, one, strict, PLAN_OP_EXPAND), ""));
    strict.where = to_n3;
    const uint64_t two[] = {1, 5};
    CN_CHECK(rows_are(expand_plan(2, 1, two, strict, PLAN_OP_EXPAND), "n1,r501,n3;n1,r502,n3;n1,r503,n3;"));
    optional.where = to_n3;
    resume(failed, optional, "n1,r501,n3;n1,r502,n3;n1,r503,n3;");
}

/* 6,000 neighbours of node 1 over T1, the even ones labelled 77. The far label is one point read per neighbour until
 * the bitmap is built after 4,096 of them, so both modes must give the same rows. Label sets are shared through
 * store_node_set_labels, because the double holds only 64 sets. */
enum : uint32_t { FAR_NEIGHBOURS = 6000, FAR_TEXT = FAR_NEIGHBOURS / 2 * 24 };

static void far_graph(int *failed)
{
    const uint64_t label = 77;
    sd_reset();
    sd_node_add(GRAPH, 1);
    for (uint64_t id = 10; id < 10 + FAR_NEIGHBOURS; id++) sd_node_add(GRAPH, id);
    for (uint64_t id = 10; id < 10 + FAR_NEIGHBOURS; id++) sd_rel_add(GRAPH, 1, T1, id);
    sd_node_labels(GRAPH, 10, &label, 1);
    for (uint64_t id = 12; id < 10 + FAR_NEIGHBOURS; id += 2)
        CN_CHECK(store_node_set_labels((struct txn *)(void *)&fake_txn, nullptr, nullptr, GRAPH, id, 1) == CN_OK);
}

static void far_label(int *failed)
{
    static char want[FAR_TEXT];
    static char got[FAR_TEXT];
    const uint64_t one[] = {1};
    uint32_t batches = 0;
    size_t len = 0;
    far_graph(failed);
    for (uint64_t id = 10; id < 10 + FAR_NEIGHBOURS; id += 2)
        len += (size_t)snprintf(want + len, sizeof want - len, "n1,r%llu,n%llu;", (unsigned long long)(500 + id - 10),
                                (unsigned long long)id);
    struct plan_expand params = {.from_col = 0,
                                 .to_col = 2,
                                 .rel_col = 1,
                                 .direction = PLAN_DIR_OUT,
                                 .types = type_label(T1),
                                 .far_label = type_label(77)};
    CN_CHECK(exec_test_rows(&fixture, expand_plan(1, 1, one, params, PLAN_OP_EXPAND), 40, got, sizeof got, &batches) ==
             CN_OK);
    CN_CHECK(strcmp(got, want) == 0 && store_dbl.open_iters == 0);
    params.flags = PLAN_PARAM_FAR_CACHE;
    CN_CHECK(exec_test_rows(&fixture, expand_plan(1, 1, one, params, PLAN_OP_EXPAND), 40, got, sizeof got, &batches) ==
             CN_OK);
    CN_CHECK(strcmp(got, want) == 0 && store_dbl.open_iters == 0);
    params.far_label = type_label(78);
    CN_CHECK(exec_test_rows(&fixture, expand_plan(1, 1, one, params, PLAN_OP_EXPAND), 40, got, sizeof got, &batches) ==
             CN_OK);
    CN_CHECK(got[0] == 0 && store_dbl.open_iters == 0);
    params.flags = 0;
    CN_CHECK(exec_test_rows(&fixture, expand_plan(1, 1, one, params, PLAN_OP_EXPAND), 40, got, sizeof got, &batches) ==
             CN_OK);
    CN_CHECK(got[0] == 0 && store_dbl.open_iters == 0);
}

/* Force one side onto pages before the intersection. Its cold sources should stay uncached. Not inlined, so its
 * statement stays off the frame of the test body. */
[[gnu::noinline]] static void multiway_spill(int *failed, plan_ref root)
{
    static struct store_iter iter;
    static struct fmt_block block;
    struct exec_stmt stmt;
    struct exec_ctx *ctx = &fixture.ctx;
    struct exec_adj *adj = nullptr;
    struct exec_adj_span span;
    CN_CHECK(exec_stmt_open(&stmt, ctx, root, 40) == CN_OK);
    CN_CHECK(exec_adj_get(ctx, GRAPH, 0, (const uint64_t[]){T1}, 1, true, &adj) == CN_OK && adj);
    CN_CHECK(exec_adj_span_of(ctx, adj, 4, &iter, &block, &span) == CN_OK && span.count == 1);
    CN_CHECK(pc_array_park(&adj->entries) == CN_OK);
    cn_status status;
    do status = exec_stmt_turn(&stmt);
    while (status == CN_OK);
    CN_CHECK(status == CN_PENDING);
    mem_slab slab;
    CN_CHECK(exec_result_take(&stmt, &slab) == CN_OK);
    char text[64];
    size_t len = 0;
    exec_test_text(ctx, slab.ptr, text, sizeof text, &len);
    exec_batch_unref(ctx->lobs, slab.ptr);
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
    const uint64_t entries = pc_array_size(&adj->entries);
    exec_stmt_close(&stmt);
    CN_CHECK(strcmp(text, "n1,n1,n1;n1,n1,n4;") == 0 && store_dbl.open_iters == 0);
    CN_CHECK(entries == 1);
}

/* Neighbours x with a -T1-> x and x -T1-> b: for a = b = 1, x is 1 and 4. */
static void multiway(int *failed)
{
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, NODE_TAGS};
    const plan_ref cells[] = {node_const(1), node_const(1), node_const(2), node_const(1)};
    plan_ref root = exec_test_values(&fixture, 2, 2, cells, tags);
    const plan_ref ranges[] = {
        exec_test_object(
            &fixture,
            &(struct plan_expand){.from_col = 0, .to_col = 2, .direction = PLAN_DIR_OUT, .types = type_label(T1)},
            sizeof(struct plan_expand)),
        exec_test_object(
            &fixture,
            &(struct plan_expand){.from_col = 1, .to_col = 2, .direction = PLAN_DIR_IN, .types = type_label(T1)},
            sizeof(struct plan_expand)),
    };
    struct plan_multiway_expand params = {.to_col = 2, .graph = GRAPH, .ranges = exec_test_list(&fixture, 2, ranges)};
    for (uint32_t mode = 0; mode < 3; mode++) {
        params.adj_min_rows = mode;
        uint32_t scans = store_dbl.side_scans;
        plan_ref multi = exec_test_node(&fixture, PLAN_OP_MULTIWAY_EXPAND, root, &params, sizeof params, 3, tags);
        plan_ref result = exec_test_result(&fixture, multi, 3, tags);
        CN_CHECK(rows_are(result, "n1,n1,n1;n1,n1,n4;"));
        if (mode == 1) multiway_spill(failed, result);
        CN_CHECK(store_dbl.side_scans == scans);
    }
    sd_node_labels(GRAPH, 4, (const uint64_t[]){77}, 1);
    params.far_label = type_label(77);
    plan_ref multi = exec_test_node(&fixture, PLAN_OP_MULTIWAY_EXPAND, root, &params, sizeof params, 3, tags);
    CN_CHECK(rows_are(exec_test_result(&fixture, multi, 3, tags), "n1,n1,n4;"));
}

/* Node 1 has T1 and T2 relationships out, one of them a self-loop. 8 has a parallel pair, 14 a T2 self-loop, and 15
 * none. Nodes 2, 5, 9 and 14 have label 77. */
enum : uint64_t { ADJ_NODES = 15, FAR_ID = 77 };
enum : uint32_t { ADJ_TEXT = 1 << 16, ADJ_ROWS = 16, ADJ_BIG = 400 };

static void adj_graph(void)
{
    const uint64_t label = FAR_ID;
    sd_reset();
    for (uint64_t id = 1; id <= ADJ_NODES; id++) sd_node_add(GRAPH, id);
    sd_rel_add(GRAPH, 1, T1, 2);
    sd_rel_add(GRAPH, 1, T1, 3);
    sd_rel_add(GRAPH, 1, T2, 3);
    sd_rel_add(GRAPH, 1, T1, 1);
    sd_rel_add(GRAPH, 1, T2, 4);
    sd_rel_add(GRAPH, 2, T1, 5);
    sd_rel_add(GRAPH, 2, T1, 1);
    sd_rel_add(GRAPH, 3, T1, 1);
    sd_rel_add(GRAPH, 4, T2, 2);
    sd_rel_add(GRAPH, 5, T1, 6);
    sd_rel_add(GRAPH, 6, T1, 7);
    sd_rel_add(GRAPH, 6, T2, 1);
    sd_rel_add(GRAPH, 7, T1, 1);
    sd_rel_add(GRAPH, 8, T1, 9);
    sd_rel_add(GRAPH, 8, T1, 9);
    sd_rel_add(GRAPH, 9, T2, 8);
    sd_rel_add(GRAPH, 10, T1, 11);
    sd_rel_add(GRAPH, 11, T1, 12);
    sd_rel_add(GRAPH, 12, T1, 13);
    sd_rel_add(GRAPH, 13, T1, 14);
    sd_rel_add(GRAPH, 14, T2, 14);
    sd_node_labels(GRAPH, 2, &label, 1);
    sd_node_labels(GRAPH, 5, &label, 1);
    sd_node_labels(GRAPH, 9, &label, 1);
    sd_node_labels(GRAPH, 14, &label, 1);
}

/* The same Expand plan without and with PLAN_PARAM_ADJACENCY gives the same text from one run to the next, with no
 * iterator left open. */
static void adj_same(int *failed, uint32_t n_rows, uint32_t n_cols, uint16_t kind, const uint64_t *nodes,
                     struct plan_expand params, uint32_t *batches)
{
    static char plain[ADJ_TEXT];
    static char adjacent[ADJ_TEXT];
    uint32_t plain_batches = 0;
    const uint8_t flags = params.flags;
    params.flags = flags & (uint8_t)~PLAN_PARAM_ADJACENCY;
    CN_CHECK(exec_test_rows(&fixture, expand_plan(n_rows, n_cols, nodes, params, kind), 40, plain, sizeof plain,
                            &plain_batches) == CN_OK);
    CN_CHECK(store_dbl.open_iters == 0 && plain[0] != 0);
    params.flags = flags | PLAN_PARAM_ADJACENCY;
    CN_CHECK(exec_test_rows(&fixture, expand_plan(n_rows, n_cols, nodes, params, kind), 40, adjacent, sizeof adjacent,
                            batches) == CN_OK);
    CN_CHECK(store_dbl.open_iters == 0 && strcmp(adjacent, plain) == 0 && *batches == plain_batches);
}

/* From the third input row on, the Expand reads its rows from adjacency arrays, and every shape of it gives the rows of
 * the plain run. The 400 starts give 1,200 rows, more than one output batch, resumed from the kept entry. */
static void adjacency(int *failed)
{
    static uint64_t starts[ADJ_BIG];
    static const uint64_t nodes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0};
    const uint32_t saved = exec_expand_test_adj_after;
    uint32_t batches = 0;
    exec_expand_test_adj_after = 3;
    adj_graph();
    struct plan_expand out_t1 = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT, .types = type_label(T1)};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, out_t1, &batches);
    struct plan_expand in_t1 = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_IN, .types = type_label(T1)};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, in_t1, &batches);
    struct plan_expand both_t1 = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_BOTH, .types = type_label(T1)};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, both_t1, &batches);
    struct plan_expand listed = {
        .from_col = 0,
        .to_col = 2,
        .rel_col = 1,
        .direction = PLAN_DIR_OUT,
        .types = exec_test_expr(&fixture, PLAN_EXPR_OR, 0, 0, 0, 2, type_label(T1), type_label(T2))};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, listed, &batches);
    struct plan_expand out_any = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, out_any, &batches);
    struct plan_expand both_any = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_BOTH};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, both_any, &batches);
    struct plan_expand optional = {.from_col = 0,
                                   .to_col = 2,
                                   .rel_col = 1,
                                   .direction = PLAN_DIR_OUT,
                                   .flags = PLAN_PARAM_OPTIONAL,
                                   .types = type_label(T1)};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, optional, &batches);
    struct plan_expand far_case = {.from_col = 0,
                                   .to_col = 2,
                                   .rel_col = 1,
                                   .direction = PLAN_DIR_OUT,
                                   .types = type_label(T1),
                                   .far_label = type_label(FAR_ID)};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, far_case, &batches);
    plan_ref to_n5 =
        exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, exec_test_col(&fixture, 2), node_const(5));
    struct plan_expand where = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT, .types = type_label(T1), .where = to_n5};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, where, &batches);
    struct plan_expand no_rel = {
        .from_col = 0, .to_col = 2, .rel_col = PLAN_COL_NONE, .direction = PLAN_DIR_OUT, .types = type_label(T1)};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, no_rel, &batches);
    /* ExpandInto and TO_BOUND read the set too: a typed one by bisection to the target, the others by their span. */
    static const uint64_t pairs[] = {1, 3, 3, 1, 1, 1, 1, 2, 2,  1,  2,  5,  4,  2,  5, 6,
                                     6, 1, 7, 1, 8, 9, 9, 8, 14, 14, 15, 15, 10, 11, 0, 1};
    struct plan_expand into_t1 = {
        .from_col = 0, .to_col = 1, .rel_col = 2, .direction = PLAN_DIR_OUT, .types = type_label(T1)};
    adj_same(failed, ADJ_ROWS, 2, PLAN_OP_EXPAND_INTO, pairs, into_t1, &batches);
    struct plan_expand into_both = {
        .from_col = 0, .to_col = 1, .rel_col = 2, .direction = PLAN_DIR_BOTH, .types = listed.types};
    adj_same(failed, ADJ_ROWS, 2, PLAN_OP_EXPAND_INTO, pairs, into_both, &batches);
    struct plan_expand into_any = {.from_col = 0, .to_col = 1, .rel_col = 2, .direction = PLAN_DIR_BOTH};
    adj_same(failed, ADJ_ROWS, 2, PLAN_OP_EXPAND_INTO, pairs, into_any, &batches);
    struct plan_expand to_bound = {.from_col = 0,
                                   .to_col = 0,
                                   .rel_col = 1,
                                   .direction = PLAN_DIR_OUT,
                                   .types = type_label(T1),
                                   .flags = PLAN_PARAM_TO_BOUND};
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, to_bound, &batches);
    for (uint32_t i = 0; i < ADJ_BIG; i++) starts[i] = 1;
    adj_same(failed, ADJ_BIG, 1, PLAN_OP_EXPAND, starts, out_t1, &batches);
    CN_CHECK(batches > 1);
    sd_rel_add(GRAPH, 13, T1, 15);
    store_dbl.rel[store_dbl.n_rels - 1].id = (uint64_t)UINT32_MAX + 1;
    uint32_t scans = store_dbl.side_scans;
    adj_same(failed, ADJ_ROWS, 1, PLAN_OP_EXPAND, nodes, out_t1, &batches);
    CN_CHECK(store_dbl.side_scans == scans);
    exec_expand_test_adj_after = saved;
}

static uint8_t set_adjacency(uint32_t mode)
{
    exec_expand_test_adj_after = mode == 2 ? 1 : 3;
    return mode == 0 ? (uint8_t)0 : (uint8_t)PLAN_PARAM_ADJACENCY;
}

static plan_ref count_plan(uint32_t n_rows, const uint64_t *nodes, struct plan_expand params)
{
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    const uint32_t int_tags[] = {1u << FMT_TAG_INTEGER};
    plan_ref cells[400] = {0};
    for (uint32_t i = 0; i < n_rows; i++) cells[i] = node_const(nodes[i]);
    plan_ref root = exec_test_values(&fixture, n_rows, 1, cells, tags);
    params.graph = GRAPH;
    params.flags |= PLAN_PARAM_COUNT;
    params.to_col = 0;
    params.rel_col = PLAN_COL_NONE;
    root = exec_test_node(&fixture, PLAN_OP_EXPAND, root, &params, sizeof params, 1, int_tags);
    return exec_test_result(&fixture, root, 1, int_tags);
}

static uint64_t row_sum(const char *text)
{
    uint64_t sum = 0, value = 0;
    for (const char *p = text; *p != 0; p++) {
        if (*p == ';') {
            sum += value;
            value = 0;
        } else if (*p >= '0' && *p <= '9') {
            value = value * 10 + (uint64_t)(*p - '0');
        } else {
            return UINT64_MAX;
        }
    }
    return sum;
}

static uint64_t row_count(const char *text)
{
    uint64_t n = 0;
    for (const char *p = text; *p != 0; p++) n += *p == ';';
    return n;
}

static bool same_count(const char *got, uint64_t want)
{
    const bool same = row_sum(got) == want;
    if (!same) printf("  counted %s want %llu\n", got, (unsigned long long)want);
    return same;
}

static void count_one(int *failed, uint32_t n_rows, const uint64_t *nodes, struct plan_expand params)
{
    static char plain[ADJ_TEXT];
    static char got[ADJ_TEXT];
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, expand_plan(n_rows, 1, nodes, params, PLAN_OP_EXPAND), 40, plain, sizeof plain,
                            &batches) == CN_OK);
    const uint64_t want = row_count(plain);
    CN_CHECK(store_dbl.open_iters == 0 && want > 0);
    for (uint32_t mode = 0; mode < 3; mode++) {
        struct plan_expand counted = params;
        counted.flags = (uint8_t)(params.flags | set_adjacency(mode));
        CN_CHECK(exec_test_rows(&fixture, count_plan(n_rows, nodes, counted), 40, got, sizeof got, &batches) == CN_OK);
        CN_CHECK(store_dbl.open_iters == 0 && same_count(got, want));
    }
}

static plan_ref hops_plan(struct plan_expand first, struct plan_expand second, bool counted)
{
    const uint32_t tags[] = {NODE_TAGS, REL_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    const uint32_t int_tags[] = {1u << FMT_TAG_INTEGER};
    const plan_ref start[] = {node_const(1)};
    plan_ref root = exec_test_values(&fixture, 1, 1, start, tags);
    first.graph = GRAPH;
    root = exec_test_node(&fixture, PLAN_OP_EXPAND, root, &first, sizeof first, 3, tags);
    second.graph = GRAPH;
    if (!counted) {
        root = exec_test_node(&fixture, PLAN_OP_EXPAND, root, &second, sizeof second, 5, tags);
        struct plan_unique_rels unique = {.columns = exec_test_list(&fixture, 2, (const plan_ref[]){1, 3})};
        root = exec_test_node(&fixture, PLAN_OP_UNIQUE_RELS, root, &unique, sizeof unique, 5, tags);
        return exec_test_result(&fixture, root, 5, tags);
    }
    second.to_col = 0;
    second.rel_col = PLAN_COL_NONE;
    second.flags |= PLAN_PARAM_COUNT;
    second.unique = 0;
    if (plan_list_append(&fixture.arena, &second.unique, 1) != CN_OK) return 0;
    root = exec_test_node(&fixture, PLAN_OP_EXPAND, root, &second, sizeof second, 1, int_tags);
    return exec_test_result(&fixture, root, 1, int_tags);
}

static void count_hops(int *failed, struct plan_expand first, struct plan_expand second)
{
    static char plain[ADJ_TEXT];
    static char got[ADJ_TEXT];
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, hops_plan(first, second, false), 40, plain, sizeof plain, &batches) == CN_OK);
    const uint64_t want = row_count(plain);
    CN_CHECK(store_dbl.open_iters == 0 && want > 0);
    for (uint32_t mode = 0; mode < 3; mode++) {
        second.flags = set_adjacency(mode);
        CN_CHECK(exec_test_rows(&fixture, hops_plan(first, second, true), 40, got, sizeof got, &batches) == CN_OK);
        CN_CHECK(store_dbl.open_iters == 0 && same_count(got, want));
    }
}

/* Only requested sources are read and shared. */
static void adj_shared(int *failed)
{
    static char plain[ADJ_TEXT];
    static char got[ADJ_TEXT];
    const uint32_t saved = exec_expand_test_adj_after;
    uint32_t batches = 0;
    adj_graph();
    struct plan_expand first = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT, .types = type_label(T1)};
    struct plan_expand second = {
        .from_col = 2, .to_col = 4, .rel_col = 3, .direction = PLAN_DIR_OUT, .types = type_label(T1)};
    CN_CHECK(exec_test_rows(&fixture, hops_plan(first, second, false), 40, plain, sizeof plain, &batches) == CN_OK);
    exec_expand_test_adj_after = 1;
    first.flags = second.flags = PLAN_PARAM_ADJACENCY;
    uint32_t scans = store_dbl.side_scans;
    CN_CHECK(exec_test_rows(&fixture, hops_plan(first, second, false), 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(store_dbl.side_scans == scans && store_dbl.open_iters == 0 && strcmp(got, plain) == 0);
    second.types = type_label(T2);
    scans = store_dbl.side_scans;
    CN_CHECK(exec_test_rows(&fixture, hops_plan(first, second, false), 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(store_dbl.side_scans == scans && store_dbl.open_iters == 0);
    // The second Expand requests only sources that the first one has already read.
    static const uint64_t nodes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0};
    const uint32_t tags[] = {NODE_TAGS, REL_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    exec_expand_test_adj_after = 1;
    first.graph = second.graph = GRAPH;
    second.types = first.types;
    uint32_t calls[2] = {0};
    for (uint32_t hops = 1; hops <= 2; hops++) {
        plan_ref cells[ADJ_ROWS] = {0};
        for (uint32_t i = 0; i < ADJ_ROWS; i++) cells[i] = node_const(nodes[i]);
        plan_ref root = exec_test_values(&fixture, ADJ_ROWS, 1, cells, tags);
        root = exec_test_node(&fixture, PLAN_OP_EXPAND, root, &first, sizeof first, 3, tags);
        if (hops == 2) root = exec_test_node(&fixture, PLAN_OP_EXPAND, root, &second, sizeof second, 5, tags);
        const uint32_t before = store_dbl.iter_calls;
        CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 1 + 2 * hops, tags), 40, got, sizeof got,
                                &batches) == CN_OK);
        calls[hops - 1] = store_dbl.iter_calls - before;
    }
    CN_CHECK(calls[0] > 0 && calls[1] == calls[0] && store_dbl.open_iters == 0);
    exec_expand_test_adj_after = saved;
}

static void count_unique(int *failed)
{
    adj_graph();
    struct plan_expand first = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_BOTH};
    struct plan_expand second = {.from_col = 2, .to_col = 4, .rel_col = 3, .direction = PLAN_DIR_BOTH};
    count_hops(failed, first, second);
    first.direction = PLAN_DIR_OUT;
    second.direction = PLAN_DIR_OUT;
    count_hops(failed, first, second);
    second.direction = PLAN_DIR_IN;
    count_hops(failed, first, second);
}

static void count_mode(int *failed)
{
    static const uint64_t nodes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0};
    static uint64_t starts[ADJ_BIG];
    const uint32_t saved = exec_expand_test_adj_after;
    adj_graph();
    struct plan_expand out_t1 = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT, .types = type_label(T1)};
    count_one(failed, ADJ_ROWS, nodes, out_t1);
    struct plan_expand both_t1 = {
        .from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_BOTH, .types = type_label(T1)};
    count_one(failed, ADJ_ROWS, nodes, both_t1);
    struct plan_expand listed = {
        .from_col = 0,
        .to_col = 2,
        .rel_col = 1,
        .direction = PLAN_DIR_OUT,
        .types = exec_test_expr(&fixture, PLAN_EXPR_OR, 0, 0, 0, 2, type_label(T1), type_label(T2))};
    count_one(failed, ADJ_ROWS, nodes, listed);
    struct plan_expand out_any = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT};
    count_one(failed, ADJ_ROWS, nodes, out_any);
    struct plan_expand both_any = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_BOTH};
    count_one(failed, ADJ_ROWS, nodes, both_any);
    struct plan_expand far_case = {.from_col = 0,
                                   .to_col = 2,
                                   .rel_col = 1,
                                   .direction = PLAN_DIR_OUT,
                                   .types = type_label(T1),
                                   .far_label = type_label(FAR_ID)};
    count_one(failed, ADJ_ROWS, nodes, far_case);
    far_case.flags = PLAN_PARAM_FAR_CACHE;
    count_one(failed, ADJ_ROWS, nodes, far_case);
    for (uint32_t i = 0; i < ADJ_BIG; i++) starts[i] = 1;
    count_one(failed, ADJ_BIG, starts, out_t1);
    count_unique(failed);
    exec_expand_test_adj_after = saved;
}

/* Every span holds the relationships of its source, in order, whether it was read by its own seek, beside another
 * source, or by the pass over all of them that follows enough seeks. */
static void adjacency_spans(int *failed)
{
    enum : uint32_t { SOURCES = 499, STEP = 197 };
    static struct store_iter iter;
    static struct fmt_block block;
    static struct exec_stmt stmt;
    fixture.ctx.stmt = &stmt;
    sd_reset();
    for (uint64_t node = 1; node <= SOURCES; node++)
        for (uint64_t i = 0; i < node % 5 + (node == 250 ? 400 : 0); i++)
            sd_rel_add(GRAPH, node, i % 3 ? T1 : T2, 1 + (node * 31 + i * 7) % SOURCES);
    for (uint32_t form = 0; form < 4; form++) {
        const uint64_t type = T1;
        const uint32_t side = form % 2, typed = form / 2;
        struct exec_adj *adj = nullptr;
        CN_CHECK(exec_adj_get(&fixture.ctx, GRAPH, side, &type, typed, true, &adj) == CN_OK && adj != nullptr);
        if (adj == nullptr) return;
        for (uint32_t i = 0; i < 2 * SOURCES; i++) {
            const uint64_t node = 1 + (uint64_t)i * STEP % SOURCES;
            struct exec_adj_span span;
            CN_CHECK(exec_adj_span_of(&fixture.ctx, adj, node, &iter, &block, &span) == CN_OK);
            uint64_t want = 0, sum = 0, got = 0, last = 0;
            for (uint32_t k = 0; k < store_dbl.n_rels; k++) {
                const struct sd_rel *rel = &store_dbl.rel[k];
                if ((side ? rel->dst : rel->src) != node || (typed && rel->type != T1)) continue;
                want++;
                sum += rel->id;
            }
            CN_CHECK(span.count == want);
            for (uint64_t k = 0; k < span.count; k++) {
                struct exec_adj_entry entry;
                CN_CHECK(exec_adj_read(adj, span.start + k, 1, &entry) == CN_OK);
                const uint64_t order = entry.type << 32 | entry.far_node;
                CN_CHECK(order >= last && (!typed || entry.type == T1));
                last = order;
                got += entry.rel_id;
            }
            CN_CHECK(got == sum);
        }
        CN_CHECK(adj->full && adj->seeks <= 64);
    }
    exec_adj_close(&fixture.ctx);
    fixture.ctx.stmt = nullptr;
}

static void degree_cache(int *failed)
{
    struct exec_adj_cache cache = {0};
    fixture.ctx.adj_cache = &cache;
    struct plan_scan input = {.element = PLAN_ELEMENT_NODE, .graph = GRAPH};
    const uint32_t nodes[] = {NODE_TAGS}, counts[] = {1u << FMT_TAG_INTEGER};
    struct plan_expand params = {.graph = GRAPH,
                                 .direction = PLAN_DIR_OUT,
                                 .types = type_label(T1),
                                 .flags = PLAN_PARAM_ADJACENCY | PLAN_PARAM_COUNT,
                                 .rel_col = PLAN_COL_NONE};
    plan_ref scan = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &input, sizeof input, 1, nodes);
    plan_ref root = exec_test_node(&fixture, PLAN_OP_EXPAND, scan, &params, sizeof params, 1, counts);
    root = exec_test_result(&fixture, root, 1, counts);
    uint32_t reads = 0;
    for (uint32_t i = 0; i < 4; i++) {
        if (i == 2) fixture.ctx.adj_snapshot++;
        if (i == 3) fixture.ctx.adj_fold++;
        uint32_t before = store_dbl.iter_calls;
        CN_CHECK(rows_are(root, "6;"));
        uint32_t calls = store_dbl.iter_calls - before;
        if (!i) reads = calls;
        CN_CHECK(i == 1 ? calls < reads : calls == reads);
    }
    CN_CHECK(cache.degrees && pc_array_size(cache.degrees) == 5);
    CN_CHECK(mem_used_of(cache.owner.runtime, cache.owner.account) == 3);
    struct mem_stats before, after;
    mem_stats_read(cache.owner.runtime, &before);
    atomic_store(&cache.busy, true);
    exec_adj_evict(&cache);
    CN_CHECK(cache.degrees != nullptr);
    atomic_store(&cache.busy, false);
    exec_adj_evict(&cache);
    mem_stats_read(fixture.ctx.run.runtime, &after);
    CN_CHECK(!cache.degrees && before.used_slabs[MEM_ACC_FIRST_DYNAMIC] == after.used_slabs[MEM_ACC_FIRST_DYNAMIC] + 3);
    fixture.ctx.adj_cache = nullptr;
}

static void expand_body(void *, uint32_t, int *failed)
{
    graph();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    typed_and_untyped(failed);
    optional_and_into(failed);
    optional_where(failed);
    far_label(failed);
    adjacency(failed);
    adj_shared(failed);
    count_mode(failed);
    graph();
    struct plan_expand out_any = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT};
    resume(failed, out_any, "n1,r504,n1;n1,r500,n2;n1,r501,n3;n1,r502,n3;n1,r505,n4;n1,r503,n3;");
    multiway(failed);
    adjacency_spans(failed);
    graph();
    degree_cache(failed);
    store_dbl.missing_in = 500;
    char text[256];
    uint32_t batches = 0;
    plan_ref root = expand_plan(1, 1, (const uint64_t[]){1}, out_any, PLAN_OP_EXPAND);
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    out_any.flags = PLAN_PARAM_ADJACENCY;
    root = expand_plan(1, 1, (const uint64_t[]){1}, out_any, PLAN_OP_EXPAND);
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    out_any.types = type_label(T1);
    root = expand_plan(1, 1, (const uint64_t[]){1}, out_any, PLAN_OP_EXPAND);
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    store_dbl.missing_in = 0;
    store_dbl.rel[0].dst = FMT_ID_SPACE_MAX;
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_ERR_CORRUPT_PAGE);
    out_any.flags = 0;
    root = expand_plan(1, 1, (const uint64_t[]){1}, out_any, PLAN_OP_EXPAND);
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_ERR_CORRUPT_PAGE);
    graph();
    store_dbl.rel[0].src = UINT64_MAX;
    out_any.direction = PLAN_DIR_IN;
    root = expand_plan(1, 1, (const uint64_t[]){2}, out_any, PLAN_OP_EXPAND);
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_expand_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, expand_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
