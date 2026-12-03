#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint64_t { GRAPH = 3, OTHER_GRAPH = 9, T1 = 21, T2 = 22, T3 = 23 };
enum : uint32_t { NODE_TAGS = 1u << FMT_TAG_NODE, REL_TAGS = 1u << FMT_TAG_RELATIONSHIP };

static struct exec_test fixture;
static uint8_t fake_txn;

/* 1 -T1-> 2, 1 -T1-> 3 twice, 1 -T2-> 3, 1 -T1-> 1, 1 -T1-> 4, 4 -T1-> 1, and 1 -T1-> 2 in another graph. Rel ids
 * are 500 on, in this order. */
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
    return same;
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

/* 300 starts overflow several output batches: each resumes at its kept key, so every start gives the same text one. */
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

/* 6,000 neighbours of node 1 over T1, the even ones labelled 77: the far label is one point read per neighbour until
 * the bitmap is built after 4,096 of them, so both modes must give the same rows. Label sets are shared through
 * store_node_set_labels, since the double holds only 64 sets. */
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
    struct plan_multiway_expand params = {
        .to_col = 2, .n_ranges = 2, .graph = GRAPH, .ranges = exec_test_list(&fixture, 2, ranges)};
    root = exec_test_node(&fixture, PLAN_OP_MULTIWAY_EXPAND, root, &params, sizeof params, 3, tags);
    CN_CHECK(rows_are(exec_test_result(&fixture, root, 3, tags), "n1,n1,n1;n1,n1,n4;"));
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
    graph();
    struct plan_expand out_any = {.from_col = 0, .to_col = 2, .rel_col = 1, .direction = PLAN_DIR_OUT};
    resume(failed, out_any, "n1,r504,n1;n1,r500,n2;n1,r501,n3;n1,r502,n3;n1,r505,n4;n1,r503,n3;");
    multiway(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_expand_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, expand_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
