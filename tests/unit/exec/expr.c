#include "cn_test.h"
#include "exec_test.h"

static struct exec_test fixture;

static plan_ref null_v(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

static plan_ref bool_v(bool rhs)
{
    return exec_test_const(&fixture, &(val_ref){.tag = rhs ? FMT_TAG_TRUE : FMT_TAG_FALSE});
}

static plan_ref two(uint8_t kind, uint8_t oper, plan_ref lhs, plan_ref rhs)
{
    return exec_test_expr(&fixture, kind, oper, 0, 0, 2, lhs, rhs);
}

/* Evaluates e against one row of in. */
static cn_status eval(plan_ref expr_ref, const struct exec_batch *batch, val_ref *out)
{
    struct exec_expr compiled;
    CN_TRY(exec_expr_open(&compiled, &fixture.ctx, expr_ref));
    cn_status status = exec_expr_eval(&compiled, batch, 0, out);
    exec_expr_close(&compiled);
    return status;
}

static bool is_int(plan_ref expr_ref, int64_t want)
{
    val_ref value;
    return eval(expr_ref, nullptr, &value) == CN_OK && value.tag == FMT_TAG_INTEGER && value.u.i == want;
}

static bool is_tag(plan_ref expr_ref, uint8_t tag)
{
    val_ref value;
    return eval(expr_ref, nullptr, &value) == CN_OK && value.tag == tag;
}

static bool fails(plan_ref expr_ref, cn_status code, uint32_t detail)
{
    val_ref value;
    return eval(expr_ref, nullptr, &value) == code && fixture.ctx.run.error->detail == detail;
}

static void logic(int *failed)
{
    const plan_ref true_v = bool_v(true), false_v = bool_v(false), none = null_v();
    CN_CHECK(is_tag(two(PLAN_EXPR_AND, 0, true_v, none), FMT_TAG_NULL) &&
             is_tag(two(PLAN_EXPR_AND, 0, false_v, none), FMT_TAG_FALSE));
    CN_CHECK(is_tag(two(PLAN_EXPR_AND, 0, none, false_v), FMT_TAG_FALSE) &&
             is_tag(two(PLAN_EXPR_OR, 0, none, true_v), FMT_TAG_TRUE));
    CN_CHECK(is_tag(two(PLAN_EXPR_OR, 0, false_v, none), FMT_TAG_NULL) &&
             is_tag(two(PLAN_EXPR_XOR, 0, true_v, false_v), FMT_TAG_TRUE));
    CN_CHECK(is_tag(two(PLAN_EXPR_XOR, 0, true_v, none), FMT_TAG_NULL));
    CN_CHECK(is_tag(exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, none), FMT_TAG_NULL));
    CN_CHECK(is_tag(exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, false_v), FMT_TAG_TRUE));
    CN_CHECK(is_tag(exec_test_expr(&fixture, PLAN_EXPR_IS_NULL, 0, 0, 0, 1, none), FMT_TAG_TRUE));
    CN_CHECK(is_tag(exec_test_expr(&fixture, PLAN_EXPR_IS_NULL, 1, 0, 0, 1, none), FMT_TAG_FALSE));
}

static void compare(int *failed)
{
    const plan_ref one = exec_test_int(&fixture, 1), two_v = exec_test_int(&fixture, 2), n = null_v();
    CN_CHECK(is_tag(two(PLAN_EXPR_COMPARE, PLAN_CMP_LT, one, two_v), FMT_TAG_TRUE));
    CN_CHECK(is_tag(two(PLAN_EXPR_COMPARE, PLAN_CMP_GE, one, two_v), FMT_TAG_FALSE));
    CN_CHECK(is_tag(two(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, one, n), FMT_TAG_NULL));
    CN_CHECK(is_tag(two(PLAN_EXPR_COMPARE, PLAN_CMP_NE, exec_test_str(&fixture, "a"), exec_test_str(&fixture, "b")),
                    FMT_TAG_TRUE));
}

static void arith(int *failed)
{
    const plan_ref seven = exec_test_int(&fixture, 7), two_v = exec_test_int(&fixture, 2),
                   zero = exec_test_int(&fixture, 0);
    const plan_ref max = exec_test_int(&fixture, INT64_MAX), min = exec_test_int(&fixture, INT64_MIN);
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, seven, two_v), 9));
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_SUB, two_v, seven), -5));
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, seven, two_v), 14));
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, seven, two_v), 3));
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, seven, two_v), 1));
    CN_CHECK(is_int(exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_NEG, 0, 0, 1, seven), -7));
    CN_CHECK(is_tag(two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, seven, null_v()), FMT_TAG_NULL));
    CN_CHECK(fails(two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, max, two_v), CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW));
    CN_CHECK(fails(two(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, min, exec_test_int(&fixture, -1)), CN_ERR_ARGUMENT,
                   EXEC_DETAIL_INT_OVERFLOW));
    CN_CHECK(fails(exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_NEG, 0, 0, 1, min), CN_ERR_ARGUMENT,
                   EXEC_DETAIL_INT_OVERFLOW));
    CN_CHECK(fails(two(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, seven, zero), CN_ERR_ARGUMENT, EXEC_DETAIL_DIV_ZERO));
    CN_CHECK(fails(two(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, seven, zero), CN_ERR_ARGUMENT, EXEC_DETAIL_DIV_ZERO));
}

/* Columns, a deep tree within the compile stack, and kinds this version refuses at compile. */
static void columns_and_shape(struct exec_batch *batch, int *failed)
{
    const struct exec_col_def cols[] = {{EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0},
                                        {EXEC_COL_CELL, 0, 1}};
    const val_ref row[] = {{.tag = FMT_TAG_INTEGER, .u.i = 40},
                           {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"x", 1}}};
    CN_CHECK(exec_batch_init(batch, cols, 2, 0, 0) == CN_OK && exec_row_append(&fixture.ctx, batch, row, 2) == CN_OK);
    val_ref value;
    CN_CHECK(eval(two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, exec_test_col(&fixture, 0), exec_test_int(&fixture, 2)), batch,
                  &value) == CN_OK);
    CN_CHECK(value.tag == FMT_TAG_INTEGER && value.u.i == 42);
    CN_CHECK(eval(exec_test_col(&fixture, 1), batch, &value) == CN_OK && value.tag == FMT_TAG_STRING &&
             value.u.s.ptr[0] == 'x');
    plan_ref deep = exec_test_int(&fixture, 0);
    for (uint32_t i = 0; i < 200; i++) deep = two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, deep, exec_test_int(&fixture, 1));
    CN_CHECK(is_int(deep, 200));
    struct exec_expr compiled;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, exec_test_expr(&fixture, PLAN_EXPR_SUBQUERY, 0, 0, 0, 0)) ==
             CN_ERR_UNSUPPORTED);
    int8_t tri = 0;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, exec_test_int(&fixture, 3)) == CN_OK);
    CN_CHECK(exec_expr_test(&compiled, nullptr, 0, &tri) == CN_ERR_TYPE &&
             fixture.ctx.run.error->detail == EXEC_DETAIL_OPERAND_TYPE);
    exec_expr_close(&compiled);
}

/* A constant held as a counted temp large value comes out as its LOB_REF. */
static void const_lob(int *failed)
{
    static uint8_t text[2000];
    memset(text, 'q', sizeof text);
    val_ref big = {.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}};
    val_ref stored;
    CN_CHECK(exec_lob_spill(&fixture.ctx, &big, &stored) == CN_OK);
    plan_ref loc = exec_test_object(&fixture, stored.u.raw, sizeof(lob_loc));
    plan_ref expr_ref = exec_test_expr(&fixture, PLAN_EXPR_CONST, 0, loc, sizeof text, 0);
    struct plan_expr *pinned = nullptr;
    CN_CHECK(plan_arena_pin(&fixture.arena, expr_ref, (void **)&pinned) == CN_OK);
    pinned->flags = PLAN_EXPR_CONST_LOB;
    plan_arena_unpin(&fixture.arena, expr_ref);
    val_ref value;
    CN_CHECK(eval(expr_ref, nullptr, &value) == CN_OK && value.tag == FMT_TAG_LOB_REF &&
             memcmp(value.u.raw, stored.u.raw, sizeof(lob_loc)) == 0);
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)stored.u.raw);
}

static void expr_body(void *, uint32_t, int *failed)
{
    mem_slab slab = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    logic(failed);
    compare(failed);
    arith(failed);
    columns_and_shape(slab.ptr, failed);
    const_lob(failed);
    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_expr_eval)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, expr_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static cn_status fn_twice(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 2 * args[0].u.i};
    return CN_OK;
}

static void funcs_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    // NOLINTNEXTLINE(performance-no-int-to-ptr): the test registers into its own table
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const struct func_entry *entry = nullptr;
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"ABS", 3}, 1, &entry) == CN_OK && entry != nullptr);
    CN_CHECK(exec_func_get(funcs, exec_func_id(funcs, entry)) == entry);
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"abs", 3}, 2, &entry) == CN_ERR_NOT_FOUND);
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"db.analyze", 10}, 0, &entry) == CN_OK);
    CN_CHECK(entry->kind == FUNC_PROCEDURE_OPERATOR && entry->op_kind == PLAN_OP_ANALYZE &&
             entry->side_effect == FUNC_FX_WRITES);
    CN_CHECK(exec_func_find(funcs, 5, (cn_slice){(const uint8_t *)"db.analyze", 10}, 0, &entry) == CN_ERR_NOT_FOUND);

    const struct func_entry twice = {.name = "twice",
                                     // NOLINTNEXTLINE(performance-no-int-to-ptr): a function pointer by contract
                                     .impl = (const void *)(uintptr_t)fn_twice,
                                     .name_len = 5,
                                     .langs = 1u << 1,
                                     .arg_types = {1u << FMT_TAG_INTEGER},
                                     .result_types = 1u << FMT_TAG_INTEGER,
                                     .argc_min = 1,
                                     .argc_max = 1,
                                     .kind = FUNC_SCALAR,
                                     .flags = FUNC_DETERMINISTIC};
    CN_CHECK(exec_func_register(funcs, &twice) == CN_OK);
    CN_CHECK(exec_func_register(funcs, &twice) == CN_ERR_ARGUMENT);
    struct func_entry clash = twice;
    clash.name = "Coalesce";
    clash.name_len = 8;
    CN_CHECK(exec_func_register(funcs, &clash) == CN_ERR_ARGUMENT);
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"Twice", 5}, 1, &entry) == CN_OK);
    uint32_t id = exec_func_id(funcs, entry);
    CN_CHECK(exec_func_get(funcs, id) == entry && exec_func_get(funcs, id + 1) == nullptr);

    /* A failing call names its function for the error tables. */
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"abs", 3}, 1, &entry) == CN_OK);
    plan_ref abs_min = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(funcs, entry), 0, 1,
                                      exec_test_int(&fixture, INT64_MIN));
    struct exec_expr compiled;
    val_ref value;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, abs_min) == CN_OK);
    CN_CHECK(exec_expr_eval(&compiled, nullptr, 0, &value) == CN_ERR_ARGUMENT &&
             strcmp(fixture.ctx.error_func, "abs") == 0);
    CN_CHECK(fixture.ctx.func.len == 0);
    exec_expr_close(&compiled);

    /* A host function called through an expression. */
    plan_ref call = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, id, 0, 1, exec_test_int(&fixture, 21));
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, call) == CN_OK);
    CN_CHECK(exec_expr_eval(&compiled, nullptr, 0, &value) == CN_OK && value.tag == FMT_TAG_INTEGER && value.u.i == 42);
    exec_expr_close(&compiled);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_func_registry)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, funcs_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
