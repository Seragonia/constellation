#include "cn_test.h"
#include "exec_test.h"

static struct exec_test fixture;
enum : uint32_t { NUMBER_TAGS = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT };
static const uint32_t int_tags[] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER,
                                    1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER,
                                    1u << FMT_TAG_INTEGER};

static plan_ref int_v(int64_t value)
{
    return exec_test_int(&fixture, value);
}

static plan_ref binary(uint8_t kind, uint8_t oper, plan_ref left, plan_ref right)
{
    return exec_test_expr(&fixture, kind, oper, 0, 0, 2, left, right);
}

static plan_ref ints_list(uint32_t n)
{
    plan_ref items[64] = {0};
    for (uint32_t i = 0; i < n; i++) items[i] = int_v(i + 1);
    struct plan_expr list = {.kind = PLAN_EXPR_LIST, .child_count = n, .children = exec_test_list(&fixture, n, items)};
    return exec_test_object(&fixture, &list, sizeof list);
}

/* A sub-plan over an Argument of (the holder's column 0, the local): a Project of one item or a Filter. */
static plan_ref sub_plan_of(uint16_t kind, plan_ref expr, const uint32_t *tags)
{
    plan_ref arg = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, 2, tags);
    if (kind == PLAN_OP_FILTER) {
        struct plan_filter filter = {.predicate = expr};
        return exec_test_node(&fixture, PLAN_OP_FILTER, arg, &filter, sizeof filter, 2, tags);
    }
    struct plan_project project = {.items = exec_test_list(&fixture, 1, &expr)};
    return exec_test_node(&fixture, PLAN_OP_PROJECT, arg, &project, sizeof project, 1, tags);
}

static plan_ref sub_plan(uint16_t kind, plan_ref expr)
{
    return sub_plan_of(kind, expr, int_tags);
}

static plan_ref subquery(uint8_t oper, uint32_t child, plan_ref value)
{
    return exec_test_expr(&fixture, PLAN_EXPR_SUBQUERY, oper, child, 1, 1, value);
}

static plan_ref rands(plan_ref rand_call)
{
    const plan_ref items[] = {rand_call, rand_call, rand_call};
    struct plan_expr list = {.kind = PLAN_EXPR_LIST, .child_count = 3, .children = exec_test_list(&fixture, 3, items)};
    return exec_test_object(&fixture, &list, sizeof list);
}

/* reduce(acc = 0, x IN list WHERE filter | acc + term) */
static plan_ref sum(plan_ref list, plan_ref filter, plan_ref term)
{
    const plan_ref acc = exec_test_expr(&fixture, PLAN_EXPR_LOCAL, 0, 0, 1, 0);
    const plan_ref body = term == 0 ? acc : binary(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, acc, term);
    return exec_test_expr(&fixture, PLAN_EXPR_COMPREHENSION, PLAN_COMPREHEND_REDUCE, 0, 0, 4, int_v(0), list, filter,
                          body);
}

/* VALUES (10), (20), then per row, with x the comprehension's variable:
 * reduce over [1,2,3] of VALUE { col0 * x }, of x WHERE EXISTS { x > 1 }, of COUNT { x > 5 }, of VALUE { 1 } called
 * with rand() as its argument, over 1..60 of VALUE { x }, and the count of x in [rand(), rand(), rand()] where
 * VALUE { x } = x, which holds only when every replay draws the same rand() values. */
static plan_ref plan(uint32_t rand_id)
{
    const plan_ref col0 = exec_test_col(&fixture, 0), col1 = exec_test_col(&fixture, 1);
    const plan_ref item = exec_test_expr(&fixture, PLAN_EXPR_LOCAL, 0, 0, 0, 0);
    const plan_ref rand_call = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, rand_id, 0, 0);
    const plan_ref items[] = {
        sum(ints_list(3), 0, subquery(PLAN_SUBQUERY_VALUE, 1, item)),
        sum(ints_list(3), subquery(PLAN_SUBQUERY_EXISTS, 2, item), item),
        sum(ints_list(3), 0, subquery(PLAN_SUBQUERY_COUNT, 3, item)),
        sum(ints_list(3), 0, subquery(PLAN_SUBQUERY_VALUE, 4, rand_call)),
        sum(ints_list(60), 0, subquery(PLAN_SUBQUERY_VALUE, 5, item)),
        sum(rands(rand_call), binary(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, subquery(PLAN_SUBQUERY_VALUE, 6, item), item),
            int_v(1)),
    };
    plan_ref root = exec_test_values(&fixture, 2, 1, (plan_ref[]){int_v(10), int_v(20)}, int_tags);
    struct plan_project project = {.items = exec_test_list(&fixture, 6, items), .keep_input = 1};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 7, int_tags);
    const plan_ref subs[] = {
        sub_plan(PLAN_OP_PROJECT, binary(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, col0, col1)),
        sub_plan(PLAN_OP_FILTER, binary(PLAN_EXPR_COMPARE, PLAN_CMP_GT, col1, int_v(1))),
        sub_plan(PLAN_OP_FILTER, binary(PLAN_EXPR_COMPARE, PLAN_CMP_GT, col1, int_v(5))),
        sub_plan(PLAN_OP_PROJECT, int_v(1)),
        sub_plan(PLAN_OP_PROJECT, col1),
        sub_plan_of(PLAN_OP_PROJECT, col1, (const uint32_t[]){NUMBER_TAGS, NUMBER_TAGS}),
    };
    for (uint32_t i = 0; i < 6; i++)
        if (plan_node_child_add(&fixture.arena, root, subs[i]) != CN_OK) return 0;
    return exec_test_result(&fixture, root, 7, int_tags);
}

static void inline_body(void *, uint32_t, int *failed)
{
    char text[256];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const struct exec_funcs *funcs = fixture.ctx.funcs;
    const struct func_entry *entry = nullptr;
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"rand", 4}, 0, &entry) == CN_OK && entry != nullptr);
    plan_ref root = plan(entry != nullptr ? exec_func_id(funcs, entry) : 0);
    CN_CHECK(root != 0);
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    CN_CHECK(strcmp(text, "10,60,5,0,3,1830,3;20,120,5,0,3,1830,3;") == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_inline_subquery)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, inline_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* wait_once(x): CN_WAIT at its first call, then x; it keeps the argument of each call. */
static double seen[2];
static uint32_t calls;

static cn_status wait_once(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    if (calls < 2) seen[calls] = args[0].u.f;
    if (calls++ == 0) return CN_WAIT;
    *out = args[0];
    return CN_OK;
}

static void wait_body(void *, uint32_t, int *failed)
{
    char text[256];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    // NOLINTNEXTLINE(performance-no-int-to-ptr): the test registers into its own table
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const struct func_entry row = {.name = "wait_once",
                                   .impl = (const void *)(uintptr_t)wait_once, // NOLINT(performance-no-int-to-ptr)
                                   .name_len = 9,
                                   .langs = 1u << 1,
                                   .argc_min = 1,
                                   .argc_max = 1,
                                   .kind = FUNC_SCALAR};
    const struct func_entry *rand_fn = nullptr, *wait_fn = nullptr;
    CN_CHECK(exec_func_register(funcs, &row) == CN_OK);
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"rand", 4}, 0, &rand_fn) == CN_OK);
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"wait_once", 9}, 1, &wait_fn) == CN_OK);
    if (rand_fn == nullptr || wait_fn == nullptr) return;
    const plan_ref draw = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(funcs, rand_fn), 0, 0);
    const plan_ref item = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(funcs, wait_fn), 0, 1, draw);
    plan_ref root = exec_test_values(&fixture, 1, 1, (plan_ref[]){int_v(1)}, int_tags);
    struct plan_project project = {.items = exec_test_list(&fixture, 1, &item)};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 1,
                          (const uint32_t[]){1u << FMT_TAG_FLOAT});
    root = exec_test_result(&fixture, root, 1, (const uint32_t[]){1u << FMT_TAG_FLOAT});
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    CN_CHECK(calls == 2 && seen[0] == seen[1]); /* the replay drew the same rand() */
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_wait_replay)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, wait_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
