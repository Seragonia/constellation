#include "cn_test.h"
#include "exec_test.h"

static struct exec_test fixture;
static const uint32_t int_tags[] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER};
enum : uint32_t { BIG = 1000 };

static plan_ref list_of(uint32_t n, const plan_ref *items)
{
    struct plan_expr list = {.kind = PLAN_EXPR_LIST, .child_count = n, .children = exec_test_list(&fixture, n, items)};
    return exec_test_object(&fixture, &list, sizeof list);
}

static plan_ref null_v(void)
{
    const val_ref null_value = {.tag = FMT_TAG_NULL};
    return exec_test_const(&fixture, &null_value);
}

/* Values (1), (2), (3), then Unwind of list as column 1, then Filter when given. */
static plan_ref plan(plan_ref list, uint8_t flags, plan_ref predicate)
{
    plan_ref root = exec_test_values(
        &fixture, 3, 1,
        (plan_ref[]){exec_test_int(&fixture, 1), exec_test_int(&fixture, 2), exec_test_int(&fixture, 3)}, int_tags);
    struct plan_unwind unwind = {.list = list, .out_col = 1, .flags = flags};
    root = exec_test_node(&fixture, PLAN_OP_UNWIND, root, &unwind, sizeof unwind, 2, int_tags);
    if (predicate != 0) {
        struct plan_filter filter = {.predicate = predicate};
        root = exec_test_node(&fixture, PLAN_OP_FILTER, root, &filter, sizeof filter, 2, int_tags);
    }
    return exec_test_result(&fixture, root, 2, int_tags);
}

static plan_ref binary(uint8_t kind, uint8_t oper, plan_ref left, plan_ref right)
{
    return exec_test_expr(&fixture, kind, oper, 0, 0, 2, left, right);
}

static bool rows_are(plan_ref root, uint32_t grant, const char *want)
{
    static char text[1024];
    uint32_t batches = 0;
    return root != 0 && exec_test_rows(&fixture, root, grant, text, sizeof text, &batches) == CN_OK &&
           strcmp(text, want) == 0;
}

static void unwind_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const plan_ref col0 = exec_test_col(&fixture, 0);
    const plan_ref pair =
        list_of(2, (plan_ref[]){col0, binary(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, col0, exec_test_int(&fixture, 10))});
    CN_CHECK(rows_are(plan(pair, 0, 0), 40, "1,1;1,10;2,2;2,20;3,3;3,30;"));
    /* null and [] give no row, or one null row when optional; any other value is its own one element */
    CN_CHECK(rows_are(plan(null_v(), 0, 0), 40, ""));
    CN_CHECK(rows_are(plan(list_of(0, nullptr), 0, 0), 40, ""));
    CN_CHECK(rows_are(plan(null_v(), PLAN_PARAM_OPTIONAL, 0), 40, "1,-;2,-;3,-;"));
    CN_CHECK(rows_are(plan(list_of(0, nullptr), PLAN_PARAM_OPTIONAL, 0), 40, "1,-;2,-;3,-;"));
    CN_CHECK(rows_are(plan(exec_test_int(&fixture, 7), 0, 0), 40, "1,7;2,7;3,7;"));
    /* range() gives a large list: 3,000 rows across many emits, of which the multiples of 100 are kept */
    const struct func_entry *range = nullptr;
    CN_CHECK(exec_func_find(fixture.ctx.funcs, 1, (cn_slice){(const uint8_t *)"range", 5}, 2, &range) == CN_OK &&
             range != nullptr);
    const plan_ref last = binary(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, col0, exec_test_int(&fixture, BIG - 1));
    /* under a CASE the call is not the list expression itself, so the list is built */
    const plan_ref big =
        exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, 2,
                       exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_TRUE}),
                       exec_test_expr(&fixture, PLAN_EXPR_CALL, 0,
                                      range != nullptr ? exec_func_id(fixture.ctx.funcs, range) : 0, 0, 2, col0, last));
    const plan_ref hundreds =
        binary(PLAN_EXPR_COMPARE, PLAN_CMP_EQ,
               binary(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, exec_test_col(&fixture, 1), exec_test_int(&fixture, 100)),
               exec_test_int(&fixture, 0));
    CN_CHECK(rows_are(plan(big, 0, hundreds), 16,
                      "1,100;1,200;1,300;1,400;1,500;1,600;1,700;1,800;1,900;1,1000;2,100;2,200;2,300;2,400;2,500;2,"
                      "600;2,700;2,800;2,900;2,1000;3,100;3,200;3,300;3,400;3,500;3,600;3,700;3,800;3,900;3,1000;"));
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    /* a batch holds 1,024 rows: the element taken when the batch is full is the next batch's first row */
    const plan_ref to_3000 =
        exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, range != nullptr ? exec_func_id(fixture.ctx.funcs, range) : 0, 0, 2,
                       exec_test_int(&fixture, 1), exec_test_int(&fixture, 3000));
    plan_ref root = exec_test_values(&fixture, 1, 1, (plan_ref[]){exec_test_int(&fixture, 0)}, int_tags);
    struct plan_unwind unwind = {.list = to_3000, .out_col = 1};
    root = exec_test_node(&fixture, PLAN_OP_UNWIND, root, &unwind, sizeof unwind, 2, int_tags);
    const plan_ref col1 = exec_test_col(&fixture, 1);
    struct plan_filter window = {binary(PLAN_EXPR_AND, 0,
                                        binary(PLAN_EXPR_COMPARE, PLAN_CMP_GT, col1, exec_test_int(&fixture, 1022)),
                                        binary(PLAN_EXPR_COMPARE, PLAN_CMP_LT, col1, exec_test_int(&fixture, 1027)))};
    root = exec_test_node(&fixture, PLAN_OP_FILTER, root, &window, sizeof window, 2, int_tags);
    CN_CHECK(rows_are(exec_test_result(&fixture, root, 2, int_tags), 16, "0,1023;0,1024;0,1025;0,1026;"));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_unwind_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, unwind_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
