/* u_lang_distinct_unions: lang_distinct_unions turns each Union with PLAN_NODE_DISTINCT into a Distinct over a copy of
 * the Union without the flag, in place, so the parents keep their reference. A UnionAll is untouched, nested distinct
 * unions are both rewritten, and a second pass changes nothing. */
#include "exec.h"
#include "lang_test.h"

static struct lang_test *fixture;

/* A node of oper with the flags and up to two children (0 for none). */
static plan_ref node_of(uint16_t oper, uint8_t flags, uint32_t n, const plan_ref *kids)
{
    plan_ref ref = 0;
    if (plan_node_new(&fixture->arena, oper, &ref) != CN_OK) return 0;
    for (uint32_t i = 0; i < n; i++)
        if (plan_node_child_add(&fixture->arena, ref, kids[i]) != CN_OK) return 0;
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&fixture->arena, ref, &pinned) != CN_OK) return 0;
    pinned->flags = flags;
    plan_node_unpin(&fixture->arena, ref);
    return ref;
}

struct shape {
    uint16_t op;
    uint8_t flags;
    uint32_t n;
    uint64_t params;
    plan_ref kid[2];
};

static struct shape shape_of(plan_ref ref)
{
    struct shape s = {0};
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&fixture->arena, ref, &pinned) != CN_OK) return s;
    struct plan_node node = *pinned;
    plan_node_unpin(&fixture->arena, ref);
    s.op = node.op;
    s.flags = node.flags;
    s.n = node.child_count;
    s.params = node.params;
    for (uint32_t i = 0; i < node.child_count && i < 2; i++)
        if (plan_list_get(&fixture->arena, node.children, i, &s.kid[i]) != CN_OK) s.n = UINT32_MAX;
    return s;
}

static cn_status rewrite(plan_ref root)
{
    return lang_distinct_unions(&fixture->arena, &fixture->base.ctx, root);
}

static void rewrite_body(void *arg, uint32_t, int *failed)
{
    fixture = arg;
    plan_ref v[3];
    for (uint32_t i = 0; i < 3; i++) v[i] = node_of(PLAN_OP_VALUES, 0, 0, nullptr);
    CN_CHECK(v[0] != 0 && v[1] != 0 && v[2] != 0);

    /* Union(DISTINCT) of two Values under a Result: the Union becomes the Distinct, and its child is the copy without
     * the flag. */
    plan_ref kids[2] = {v[0], v[1]};
    plan_ref u = node_of(PLAN_OP_UNION, PLAN_NODE_DISTINCT | PLAN_NODE_ORDERED_BRANCHES, 2, kids);
    plan_ref root = node_of(PLAN_OP_RESULT, 0, 1, &u);
    CN_CHECK(u != 0 && root != 0 && rewrite(root) == CN_OK);
    struct shape top = shape_of(u);
    CN_CHECK(top.op == PLAN_OP_DISTINCT && top.flags == 0 && top.n == 1 && top.params != 0);
    CN_CHECK(shape_of(root).kid[0] == u);
    struct shape copy = shape_of(top.kid[0]);
    CN_CHECK(copy.op == PLAN_OP_UNION && copy.flags == PLAN_NODE_ORDERED_BRANCHES && copy.n == 2);
    CN_CHECK(copy.kid[0] == v[0] && copy.kid[1] == v[1]);

    /* A UnionAll stays a Union with its children. */
    plan_ref all_kids[2] = {v[0], v[2]};
    plan_ref all = node_of(PLAN_OP_UNION, PLAN_NODE_ORDERED_BRANCHES, 2, all_kids);
    plan_ref all_root = node_of(PLAN_OP_RESULT, 0, 1, &all);
    CN_CHECK(all != 0 && all_root != 0 && rewrite(all_root) == CN_OK);
    struct shape same = shape_of(all);
    CN_CHECK(same.op == PLAN_OP_UNION && same.flags == PLAN_NODE_ORDERED_BRANCHES && same.n == 2);
    CN_CHECK(same.kid[0] == v[0] && same.kid[1] == v[2]);

    /* A distinct union under a distinct union: both are rewritten, and the outer copy reaches the inner Distinct. */
    plan_ref inner_kids[2] = {v[0], v[1]};
    plan_ref inner = node_of(PLAN_OP_UNION, PLAN_NODE_DISTINCT, 2, inner_kids);
    plan_ref outer_kids[2] = {inner, v[2]};
    plan_ref outer = node_of(PLAN_OP_UNION, PLAN_NODE_DISTINCT, 2, outer_kids);
    plan_ref nested_root = node_of(PLAN_OP_RESULT, 0, 1, &outer);
    CN_CHECK(inner != 0 && outer != 0 && nested_root != 0 && rewrite(nested_root) == CN_OK);
    struct shape outer_top = shape_of(outer);
    CN_CHECK(outer_top.op == PLAN_OP_DISTINCT && outer_top.n == 1);
    struct shape outer_copy = shape_of(outer_top.kid[0]);
    CN_CHECK(outer_copy.op == PLAN_OP_UNION && outer_copy.flags == 0 && outer_copy.n == 2);
    CN_CHECK(outer_copy.kid[0] == inner && outer_copy.kid[1] == v[2]);
    struct shape inner_top = shape_of(inner);
    CN_CHECK(inner_top.op == PLAN_OP_DISTINCT && inner_top.n == 1);
    struct shape inner_copy = shape_of(inner_top.kid[0]);
    CN_CHECK(inner_copy.op == PLAN_OP_UNION && inner_copy.flags == 0 && inner_copy.n == 2);
    CN_CHECK(inner_copy.kid[0] == v[0] && inner_copy.kid[1] == v[1]);

    /* A second pass finds no distinct union left and changes nothing. */
    CN_CHECK(rewrite(nested_root) == CN_OK);
    CN_CHECK(shape_of(outer).op == PLAN_OP_DISTINCT && shape_of(outer).kid[0] == outer_top.kid[0]);
    CN_CHECK(shape_of(outer_top.kid[0]).kid[0] == inner);
}

CN_TEST(u_lang_distinct_unions)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, rewrite_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* A ConstructGraph becomes a Distinct over a copy of itself with its child, flags and params. A Union without the flag
 * stays a Union. */
static void construct_body(void *arg, uint32_t, int *failed)
{
    fixture = arg;
    plan_ref v = node_of(PLAN_OP_VALUES, 0, 0, nullptr);
    plan_ref c = node_of(PLAN_OP_CONSTRUCT_GRAPH, PLAN_NODE_ORDERED_BRANCHES, 1, &v);
    plan_ref root = node_of(PLAN_OP_RESULT, 0, 1, &c);
    CN_CHECK(v != 0 && c != 0 && root != 0 && rewrite(root) == CN_OK);
    struct shape top = shape_of(c);
    CN_CHECK(top.op == PLAN_OP_DISTINCT && top.flags == 0 && top.n == 1 && top.params != 0);
    CN_CHECK(shape_of(root).kid[0] == c);
    struct shape copy = shape_of(top.kid[0]);
    CN_CHECK(copy.op == PLAN_OP_CONSTRUCT_GRAPH && copy.flags == PLAN_NODE_ORDERED_BRANCHES && copy.n == 1);
    CN_CHECK(copy.kid[0] == v);

    /* A second pass changes nothing: the Distinct keeps its copy, and the copy is not rewritten again. */
    CN_CHECK(rewrite(root) == CN_OK);
    CN_CHECK(shape_of(c).op == PLAN_OP_DISTINCT && shape_of(c).kid[0] == top.kid[0]);
    CN_CHECK(shape_of(top.kid[0]).op == PLAN_OP_CONSTRUCT_GRAPH && shape_of(top.kid[0]).kid[0] == v);

    /* Two nested ConstructGraph nodes: both are rewritten, the pass ends, and a second pass changes nothing. */
    plan_ref inner = node_of(PLAN_OP_CONSTRUCT_GRAPH, 0, 1, &v);
    plan_ref outer = node_of(PLAN_OP_CONSTRUCT_GRAPH, 0, 1, &inner);
    plan_ref nested = node_of(PLAN_OP_RESULT, 0, 1, &outer);
    CN_CHECK(inner != 0 && outer != 0 && nested != 0 && rewrite(nested) == CN_OK);
    struct shape outer_top = shape_of(outer);
    CN_CHECK(outer_top.op == PLAN_OP_DISTINCT && outer_top.n == 1);
    struct shape outer_copy = shape_of(outer_top.kid[0]);
    CN_CHECK(outer_copy.op == PLAN_OP_CONSTRUCT_GRAPH && outer_copy.kid[0] == inner);
    struct shape inner_top = shape_of(inner);
    CN_CHECK(inner_top.op == PLAN_OP_DISTINCT && inner_top.n == 1);
    struct shape inner_copy = shape_of(inner_top.kid[0]);
    CN_CHECK(inner_copy.op == PLAN_OP_CONSTRUCT_GRAPH && inner_copy.kid[0] == v);
    CN_CHECK(rewrite(nested) == CN_OK);
    CN_CHECK(shape_of(outer).kid[0] == outer_top.kid[0] && shape_of(inner).kid[0] == inner_top.kid[0]);
    CN_CHECK(shape_of(outer_top.kid[0]).kid[0] == inner);
}

CN_TEST(u_lang_construct_distinct)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, construct_body, &test));
    CN_CHECK(lang_test_stop(&test));
}
