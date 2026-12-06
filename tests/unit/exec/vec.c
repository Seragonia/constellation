#include "cn_test.h"
#include "exec_test.h"

#include <math.h>

static struct exec_test fixture;

/* A batch of the six columns holds 551 rows (its heap reserve), so the 1,000 rows are two batches; the chunk test's
 * two integer columns hold 1,024. */
enum : uint32_t {
    VPROG_COLS = 6,
    VPROG_INT_COLS = 2,
    VPROG_BATCHES = 2,
    VPROG_BATCH_ROWS = 500,
    VPROG_CELL_ROWS = 300,
    VPROG_ROWS_ALL = EXEC_BATCH_ROWS_MAX,
    VPROG_CASES = 160,
    VPROG_SEED = 2026,
};

/* Columns: integers a and b, floats c and d, boolean e, node n (id(n) is its id). */
static const struct exec_col_def vprog_cols[VPROG_COLS] = {
    {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0},
    {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 1},
    {EXEC_COL_FIXED8, FMT_TAG_FLOAT << EXEC_COL_TAG_SHIFT, 2},
    {EXEC_COL_FIXED8, FMT_TAG_FLOAT << EXEC_COL_TAG_SHIFT, 3},
    {EXEC_COL_FIXED8, FMT_TAG_TRUE << EXEC_COL_TAG_SHIFT, 4},
    {EXEC_COL_NODE, 0, 5},
};

static const struct exec_col_def vprog_cell_cols[VPROG_COLS] = {
    {EXEC_COL_CELL, 0, 0},
    {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 1},
    {EXEC_COL_FIXED8, FMT_TAG_FLOAT << EXEC_COL_TAG_SHIFT, 2},
    {EXEC_COL_FIXED8, FMT_TAG_FLOAT << EXEC_COL_TAG_SHIFT, 3},
    {EXEC_COL_FIXED8, FMT_TAG_TRUE << EXEC_COL_TAG_SHIFT, 4},
    {EXEC_COL_NODE, 0, 5},
};

static const struct exec_col_def vprog_int_cols[VPROG_INT_COLS] = {
    {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0},
    {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 1},
};

static const int64_t vprog_edge_ints[8] = {
    0, 1, -1, INT64_MAX, INT64_MIN, 1ll << 53, (1ll << 53) + 1, -(1ll << 53) - 1};
static const double vprog_edge_reals[8] = {0.0, -0.0, 1.5, NAN, INFINITY, -INFINITY, 9007199254740992.0, 1e300};

static uint32_t vprog_seed;

static uint32_t vprog_draw(void)
{
    vprog_seed = vprog_seed * 1664525u + 1013904223u;
    return vprog_seed >> 16;
}

static val_ref vprog_node(uint64_t id)
{
    const struct exec_node node = {.graph = 1, .id = id};
    val_ref value = {.tag = FMT_TAG_NODE};
    memcpy(value.u.raw, &node, sizeof node);
    return value;
}

static val_ref vprog_cell(uint32_t col, bool edges)
{
    const uint32_t pick = vprog_draw();
    const uint32_t mix = vprog_draw();
    const uint32_t slot = mix / 2 % 8;
    if (pick % 7 == 0) return (val_ref){.tag = FMT_TAG_NULL};
    switch (col) {
    case 0:
    case 1:
        if (edges && mix % 2 == 0) return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = vprog_edge_ints[slot]};
        return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(slot % 5) - 2};
    case 2:
    case 3:
        if (edges && mix % 2 == 0) return (val_ref){.tag = FMT_TAG_FLOAT, .u.f = vprog_edge_reals[slot]};
        return (val_ref){.tag = FMT_TAG_FLOAT, .u.f = ((double)(slot % 9) - 4.0) * 0.5};
    case 4: return (val_ref){.tag = mix % 2 == 0 ? FMT_TAG_FALSE : FMT_TAG_TRUE};
    default: return vprog_node(slot % 5);
    }
}

static void vprog_fill_ints(struct exec_batch *batch, uint32_t n, int *failed)
{
    for (uint32_t r = 0; r < n; r++) {
        val_ref row[VPROG_INT_COLS];
        for (uint32_t c = 0; c < VPROG_INT_COLS; c++) {
            const uint32_t pick = vprog_draw();
            row[c] = pick % 7 == 0 ? (val_ref){.tag = FMT_TAG_NULL}
                                   : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)((pick >> 4) % 5) - 2};
        }
        CN_CHECK(exec_row_append(&fixture.ctx, batch, row, VPROG_INT_COLS) == CN_OK);
    }
}

static void vprog_fill(struct exec_batch *batch, uint32_t n, bool edges, int *failed)
{
    for (uint32_t r = 0; r < n; r++) {
        val_ref row[VPROG_COLS];
        for (uint32_t c = 0; c < VPROG_COLS; c++) row[c] = vprog_cell(c, edges);
        CN_CHECK(exec_row_append(&fixture.ctx, batch, row, VPROG_COLS) == CN_OK);
    }
}

static uint64_t vprog_id_func;

static uint64_t vprog_func(const char *name, uint32_t argc)
{
    const struct func_entry *entry = nullptr;
    if (exec_func_find(fixture.ctx.funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, argc, &entry) != CN_OK)
        return UINT64_MAX;
    return exec_func_id(fixture.ctx.funcs, entry);
}

static plan_ref vprog_col(uint32_t col)
{
    return exec_test_col(&fixture, col);
}

static plan_ref vprog_int(int64_t value)
{
    return exec_test_int(&fixture, value);
}

static plan_ref vprog_real(double value)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = value});
}

static plan_ref vprog_truth(bool value)
{
    return exec_test_const(&fixture, &(val_ref){.tag = value ? FMT_TAG_TRUE : FMT_TAG_FALSE});
}

static plan_ref vprog_nothing(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

static plan_ref vprog_bin(uint8_t kind, uint8_t oper, plan_ref lhs, plan_ref rhs)
{
    return exec_test_expr(&fixture, kind, oper, 0, 0, 2, lhs, rhs);
}

static plan_ref vprog_unary(uint8_t kind, uint8_t oper, plan_ref arg)
{
    return exec_test_expr(&fixture, kind, oper, 0, 0, 1, arg);
}

static plan_ref vprog_nary(uint8_t kind, uint32_t n, const plan_ref *items)
{
    switch (n) {
    case 2: return exec_test_expr(&fixture, kind, 0, 0, 0, 2, items[0], items[1]);
    case 3: return exec_test_expr(&fixture, kind, 0, 0, 0, 3, items[0], items[1], items[2]);
    default: return exec_test_expr(&fixture, kind, 0, 0, 0, 4, items[0], items[1], items[2], items[3]);
    }
}

static plan_ref vprog_id(plan_ref node)
{
    return exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, vprog_id_func, 0, 1, node);
}

/* Why a case may decline, when the batch path gives false with no error in the row interpreter. */
static const char *const vprog_mark_wide = "an integer beyond 2^53 against a float";
static const char *const vprog_mark_bool = "a number against a boolean";
static const char *const vprog_mark_null = "a null result, which a value program does not give";

struct vprog_case {
    plan_ref expr;
    const char *decline;
    bool predicate;
    bool divides;
};

static void vprog_add(struct vprog_case *cases, uint32_t *n, plan_ref expr, bool predicate, const char *decline,
                      bool divides)
{
    if (*n == VPROG_CASES) return;
    cases[(*n)++] = (struct vprog_case){.expr = expr, .decline = decline, .predicate = predicate, .divides = divides};
}

static uint32_t vprog_compares(struct vprog_case *cases)
{
    static const uint8_t ops[6] = {PLAN_CMP_EQ, PLAN_CMP_NE, PLAN_CMP_LT, PLAN_CMP_LE, PLAN_CMP_GT, PLAN_CMP_GE};
    uint32_t n = 0;
    for (uint32_t o = 0; o < 6; o++) {
        const uint8_t op = ops[o];
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_col(0), vprog_col(1)), true, nullptr, false);
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_col(2), vprog_col(3)), true, nullptr, false);
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_col(0), vprog_col(2)), true, vprog_mark_wide,
                  false);
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_col(2), vprog_col(0)), true, vprog_mark_wide,
                  false);
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_col(4), vprog_col(4)), true, nullptr, false);
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_col(4), vprog_truth(true)), true, nullptr, false);
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_col(0), vprog_int(3)), true, nullptr, false);
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_int(3), vprog_col(1)), true, nullptr, false);
        vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, op, vprog_col(2), vprog_real(1.5)), true, nullptr, false);
    }
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, vprog_col(0), vprog_real(1.5)), true,
              vprog_mark_wide, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GE, vprog_col(2), vprog_int(3)), true, vprog_mark_wide,
              false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, vprog_col(0), vprog_nothing()), true, nullptr,
              false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, vprog_col(2), vprog_nothing()), true, nullptr,
              false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, vprog_col(4), vprog_nothing()), true, nullptr,
              false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, vprog_nothing(), vprog_nothing()), true, nullptr,
              false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, vprog_col(0), vprog_col(4)), true, vprog_mark_bool,
              false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, vprog_col(2), vprog_col(4)), true, vprog_mark_bool,
              false);
    return n;
}

static uint32_t vprog_arithmetic(struct vprog_case *cases, uint32_t n)
{
    const plan_ref a = vprog_col(0), b = vprog_col(1), c = vprog_col(2), d = vprog_col(3);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, b), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_SUB, a, b), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, a, b), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, a, b), false, nullptr, true);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, a, b), false, nullptr, true);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_ARITH, PLAN_ARITH_NEG, a), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, c, d), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_SUB, c, d), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, c, d), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, c, d), false, nullptr, true);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, c, d), false, nullptr, true);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_ARITH, PLAN_ARITH_NEG, c), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, c), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, d, b), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, c, a), false, nullptr, true);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, a, c), false, nullptr, true);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, vprog_int(3)), false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, vprog_real(1.5), d), false, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_ARITH, PLAN_ARITH_NEG, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, b)),
              false, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, vprog_nothing()), false, vprog_mark_null, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, vprog_col(4)), false, vprog_mark_bool, false);
    return n;
}

static uint32_t vprog_logic(struct vprog_case *cases, uint32_t n)
{
    const plan_ref a = vprog_col(0), b = vprog_col(1), c = vprog_col(2), d = vprog_col(3), e = vprog_col(4);
    const plan_ref lt_ab = vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, a, b);
    const plan_ref gt_cd = vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GT, c, d);
    const plan_ref items[4] = {vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_NE, a, vprog_int(1)), e, lt_ab, gt_cd};
    const plan_ref pair[2] = {lt_ab, gt_cd};
    const plan_ref three[3] = {lt_ab, e, vprog_truth(true)};
    const plan_ref or_pair[2] = {e, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, a, b)};
    vprog_add(cases, &n, vprog_nary(PLAN_EXPR_AND, 2, pair), true, nullptr, false);
    vprog_add(cases, &n, vprog_nary(PLAN_EXPR_OR, 2, pair), true, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_NOT, 0, e), true, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_NOT, 0, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, a, b)), true, nullptr,
              false);
    vprog_add(cases, &n, vprog_nary(PLAN_EXPR_AND, 3, three), true, nullptr, false);
    vprog_add(cases, &n, vprog_nary(PLAN_EXPR_OR, 4, items), true, nullptr, false);
    vprog_add(cases, &n,
              vprog_nary(PLAN_EXPR_AND, 3,
                         (plan_ref[3]){vprog_nary(PLAN_EXPR_OR, 2,
                                                  (plan_ref[2]){vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, a, b), e}),
                                       vprog_unary(PLAN_EXPR_NOT, 0, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GE, c, d)),
                                       vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_NE, a, vprog_int(3))}),
              true, nullptr, false);
    vprog_add(
        cases, &n,
        vprog_nary(PLAN_EXPR_OR, 2,
                   (plan_ref[2]){
                       vprog_nary(PLAN_EXPR_AND, 2, (plan_ref[2]){e, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, a, b)}),
                       vprog_nary(PLAN_EXPR_AND, 2,
                                  (plan_ref[2]){vprog_unary(PLAN_EXPR_NOT, 0, e),
                                                vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GT, a, vprog_nothing())})}),
        true, nullptr, false);
    vprog_add(cases, &n, vprog_nary(PLAN_EXPR_AND, 2, (plan_ref[2]){lt_ab, vprog_nothing()}), true, nullptr, false);
    vprog_add(cases, &n, vprog_nary(PLAN_EXPR_OR, 2, (plan_ref[2]){vprog_nothing(), e}), true, nullptr, false);
    vprog_add(cases, &n, vprog_nary(PLAN_EXPR_AND, 2, (plan_ref[2]){e, vprog_nothing()}), true, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_NOT, 0, vprog_nothing()), true, nullptr, false);
    vprog_add(cases, &n,
              vprog_nary(PLAN_EXPR_AND, 3,
                         (plan_ref[3]){e, e, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, e, vprog_truth(true))}),
              true, nullptr, false);
    vprog_add(cases, &n,
              vprog_nary(PLAN_EXPR_OR, 3,
                         (plan_ref[3]){vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, c, d), e,
                                       vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GE, a, vprog_int(3))}),
              true, nullptr, false);
    vprog_add(cases, &n,
              vprog_nary(PLAN_EXPR_AND, 2, (plan_ref[2]){lt_ab, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, a, c)}), true,
              vprog_mark_wide, false);
    vprog_add(cases, &n, vprog_nary(PLAN_EXPR_OR, 2, or_pair), true, nullptr, false);
    return n;
}

static uint32_t vprog_nulls_and_ids(struct vprog_case *cases, uint32_t n)
{
    const plan_ref a = vprog_col(0), b = vprog_col(1), c = vprog_col(2), d = vprog_col(3), e = vprog_col(4);
    const plan_ref node = vprog_col(5);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, vprog_id(node), b), true, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, vprog_id(node), a), true, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GE, vprog_id(node), vprog_int(2)), true, nullptr, false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_NE, vprog_id(node), vprog_nothing()), true, nullptr,
              false);
    vprog_add(cases, &n, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, vprog_id(node), vprog_id(node)), true, nullptr,
              false);
    vprog_add(cases, &n,
              vprog_nary(PLAN_EXPR_AND, 2,
                         (plan_ref[2]){vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, vprog_id(node), vprog_int(3)),
                                       vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GT, a, vprog_int(0))}),
              true, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_IS_NULL, 0, a), true, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_IS_NULL, 1, a), true, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_IS_NULL, 0, c), true, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_IS_NULL, 1, e), true, nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_IS_NULL, 0, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, b)), true,
              nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_IS_NULL, 0, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, c, d)), true,
              nullptr, false);
    vprog_add(cases, &n, vprog_unary(PLAN_EXPR_IS_NULL, 0, vprog_nothing()), true, nullptr, false);
    vprog_add(cases, &n,
              vprog_unary(PLAN_EXPR_IS_NULL, 1, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, vprog_nothing())), true,
              nullptr, false);
    return n;
}

static uint32_t vprog_table(struct vprog_case *cases)
{
    uint32_t n = vprog_compares(cases);
    n = vprog_arithmetic(cases, n);
    n = vprog_logic(cases, n);
    return vprog_nulls_and_ids(cases, n);
}

static uint16_t vprog_rows[VPROG_ROWS_ALL];
static uint16_t vprog_sel[VPROG_ROWS_ALL];
static uint16_t vprog_scratch[VPROG_ROWS_ALL];
static uint16_t vprog_got[VPROG_ROWS_ALL];
static uint16_t vprog_expect[VPROG_ROWS_ALL];
static val_ref vprog_want[VPROG_ROWS_ALL];
static int8_t vprog_tri[VPROG_ROWS_ALL];
static uint64_t vprog_bits[VPROG_ROWS_ALL];
static uint64_t vprog_valid[VPROG_ROWS_ALL / 64];
static struct vprog_case vprog_cases[VPROG_CASES];

/* The row interpreter over rows (nullptr: 0 to n - 1): tri for a predicate, the value otherwise. True when a row
 * raised an error. */
static bool vprog_interp(struct exec_expr *compiled, struct exec_batch *batch, const uint16_t *rows, uint32_t n,
                         bool predicate)
{
    bool raised = false;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t row = rows == nullptr ? i : (uint32_t)rows[i];
        const cn_status status = predicate ? exec_expr_test(compiled, batch, row, &vprog_tri[i])
                                           : exec_expr_eval(compiled, batch, row, &vprog_want[i]);
        raised = raised || status != CN_OK;
    }
    return raised;
}

static bool vprog_same(const val_ref *want, uint64_t got, bool present, uint8_t tag)
{
    if (want->tag == FMT_TAG_NULL) return !present;
    if (!present) return false;
    switch (want->tag) {
    case FMT_TAG_INTEGER: return tag == FMT_TAG_INTEGER && got == (uint64_t)want->u.i;
    case FMT_TAG_FLOAT: {
        if (tag != FMT_TAG_FLOAT) return false;
        double value_got = 0;
        memcpy(&value_got, &got, sizeof got);
        if (isnan(value_got) && isnan(want->u.f)) return true;
        return memcmp(&got, &want->u.f, sizeof got) == 0;
    }
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: return tag == FMT_TAG_TRUE && got == (uint64_t)(want->tag == FMT_TAG_TRUE);
    default: return false;
    }
}

static void vprog_check_rows(struct exec_expr *compiled, const struct exec_vprog *prog, struct exec_batch *batch,
                             const struct vprog_case *c, const uint16_t *rows, uint32_t n, bool must, int *failed)
{
    const bool raised = vprog_interp(compiled, batch, rows, n, c->predicate);
    if (c->predicate) {
        uint32_t want = 0;
        for (uint32_t i = 0; i < n; i++)
            if (vprog_tri[i] == 1) vprog_expect[want++] = (uint16_t)(rows == nullptr ? i : rows[i]);
        uint32_t got = 0;
        if (!exec_vprog_select(prog, batch, rows, n, vprog_got, &got)) {
            CN_CHECK(!must);
            CN_CHECK(raised || c->decline != nullptr);
            return;
        }
        CN_CHECK(!raised);
        CN_CHECK(got == want && memcmp(vprog_got, vprog_expect, want * sizeof *vprog_expect) == 0);
        if (rows != nullptr) {
            memcpy(vprog_scratch, rows, n * sizeof *rows);
            uint32_t again = 0;
            CN_CHECK(exec_vprog_select(prog, batch, vprog_scratch, n, vprog_scratch, &again));
            CN_CHECK(again == want && memcmp(vprog_scratch, vprog_expect, want * sizeof *vprog_expect) == 0);
        }
        return;
    }
    uint8_t tag = 0;
    if (!exec_vprog_values(prog, batch, rows, n, vprog_bits, vprog_valid, &tag)) {
        CN_CHECK(!must);
        CN_CHECK(raised || c->decline != nullptr);
        return;
    }
    CN_CHECK(!raised);
    bool same = true;
    for (uint32_t i = 0; i < n && same; i++) {
        const bool present = (vprog_valid[i / 64] >> (i % 64) & 1u) != 0;
        same = vprog_same(&vprog_want[i], vprog_bits[i], present, tag);
    }
    CN_CHECK(same);
}

/* The case over every selection of the batch: all rows as nullptr and as an array, every third row, none, and the last
 * row only. */
static void vprog_check_case(struct exec_batch *batch, const struct vprog_case *c, bool must, int *failed)
{
    struct exec_expr compiled;
    struct exec_vprog prog;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, c->expr) == CN_OK);
    CN_CHECK(exec_vprog_open(&compiled, &prog) == CN_OK && prog.n > 0);
    const uint32_t n = batch->rows;
    uint32_t every = 0;
    for (uint32_t i = 0; i < n; i++) vprog_rows[i] = (uint16_t)i;
    for (uint32_t i = 0; i < n; i += 3) vprog_sel[every++] = (uint16_t)i;
    vprog_check_rows(&compiled, &prog, batch, c, nullptr, n, must, failed);
    vprog_check_rows(&compiled, &prog, batch, c, vprog_rows, n, must, failed);
    vprog_check_rows(&compiled, &prog, batch, c, vprog_sel, every, must, failed);
    vprog_check_rows(&compiled, &prog, batch, c, vprog_rows, 0, must, failed);
    if (n > 0) {
        vprog_sel[0] = (uint16_t)(n - 1);
        vprog_check_rows(&compiled, &prog, batch, c, vprog_sel, 1, must, failed);
    }
    exec_expr_close(&compiled);
}

/* Expressions the batch evaluator must not take: a string, a CASE, a function other than id, POW, XOR and a node
 * column read as a value. */
static void vprog_refused(int *failed)
{
    const plan_ref a = vprog_col(0), b = vprog_col(1);
    const plan_ref refused[5] = {
        vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, a, exec_test_str(&fixture, "a")),
        exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, 2, vprog_truth(true), vprog_int(3)),
        exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, vprog_func("abs", 1), 0, 1, a),
        vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_POW, a, b),
        vprog_bin(PLAN_EXPR_XOR, 0, vprog_truth(true), vprog_truth(false)),
    };
    for (uint32_t i = 0; i < 5; i++) {
        struct exec_expr compiled;
        struct exec_vprog prog;
        CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, refused[i]) == CN_OK);
        CN_CHECK(exec_vprog_open(&compiled, &prog) == CN_OK && prog.n == 0);
        exec_expr_close(&compiled);
    }
}

static void vprog_cell_layout(struct exec_batch *batch, int *failed)
{
    const plan_ref a = vprog_col(0), b = vprog_col(1);
    const struct vprog_case cases[4] = {
        {vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, a, b), nullptr, true, false},
        {vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, b), nullptr, false, false},
        {vprog_unary(PLAN_EXPR_IS_NULL, 0, a), nullptr, true, false},
        {vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, vprog_int(3)), nullptr, false, false},
    };
    CN_CHECK(exec_batch_init(batch, vprog_cell_cols, VPROG_COLS, 0, 0) == CN_OK);
    vprog_seed = VPROG_SEED;
    vprog_fill(batch, VPROG_CELL_ROWS, false, failed);
    for (uint32_t i = 0; i < 4; i++) {
        struct exec_expr compiled;
        struct exec_vprog prog;
        CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, cases[i].expr) == CN_OK);
        CN_CHECK(exec_vprog_open(&compiled, &prog) == CN_OK && prog.n > 0);
        uint32_t got = 0;
        uint8_t tag = 0;
        if (cases[i].predicate)
            CN_CHECK(!exec_vprog_select(&prog, batch, nullptr, batch->rows, vprog_got, &got));
        else
            CN_CHECK(!exec_vprog_values(&prog, batch, nullptr, batch->rows, vprog_bits, vprog_valid, &tag));
        exec_expr_close(&compiled);
    }
}

static void vprog_equal_body(void *, uint32_t, int *failed)
{
    mem_slab slab = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    struct exec_batch *batch = slab.ptr;
    vprog_id_func = vprog_func("id", 1);
    CN_CHECK(vprog_id_func != UINT64_MAX);
    const uint32_t n_cases = vprog_table(vprog_cases);
    CN_CHECK(n_cases >= 40);

    vprog_seed = VPROG_SEED;
    for (uint32_t b = 0; b < VPROG_BATCHES; b++) {
        CN_CHECK(exec_batch_init(batch, vprog_cols, VPROG_COLS, 0, 0) == CN_OK);
        vprog_fill(batch, VPROG_BATCH_ROWS, true, failed);
        CN_CHECK(batch->rows == VPROG_BATCH_ROWS);
        for (uint32_t i = 0; i < n_cases; i++) vprog_check_case(batch, &vprog_cases[i], false, failed);
    }
    vprog_refused(failed);

    vprog_seed = VPROG_SEED;
    for (uint32_t b = 0; b < VPROG_BATCHES; b++) {
        CN_CHECK(exec_batch_init(batch, vprog_cols, VPROG_COLS, 0, 0) == CN_OK);
        vprog_fill(batch, VPROG_BATCH_ROWS, false, failed);
        CN_CHECK(batch->rows == VPROG_BATCH_ROWS);
        for (uint32_t i = 0; i < n_cases; i++) {
            const struct vprog_case *c = &vprog_cases[i];
            if (c->decline == nullptr && !c->divides) vprog_check_case(batch, c, true, failed);
        }
    }
    vprog_cell_layout(batch, failed);

    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_vprog_equal)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, vprog_equal_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void vprog_chunks_body(void *, uint32_t, int *failed)
{
    mem_slab slab = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    struct exec_batch *batch = slab.ptr;
    static const uint32_t sizes[9] = {0, 1, 63, 64, 65, 127, 128, 1000, 1024};
    const plan_ref a = vprog_col(0), b = vprog_col(1);
    const struct vprog_case predicate = {
        .expr = vprog_nary(
            PLAN_EXPR_AND, 2,
            (plan_ref[2]){vprog_nary(PLAN_EXPR_OR, 2,
                                     (plan_ref[2]){vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_LT, a, b),
                                                   vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, a, vprog_int(1))}),
                          vprog_unary(PLAN_EXPR_NOT, 0, vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, b, vprog_int(0)))}),
        .predicate = true};
    const struct vprog_case value = {.expr = vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MUL,
                                                       vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, b), vprog_int(2)),
                                     .predicate = false};
    for (uint32_t s = 0; s < 9; s++) {
        CN_CHECK(exec_batch_init(batch, vprog_int_cols, VPROG_INT_COLS, 0, 0) == CN_OK);
        vprog_seed = VPROG_SEED;
        vprog_fill_ints(batch, sizes[s], failed);
        CN_CHECK(batch->rows == sizes[s]);
        vprog_check_case(batch, &predicate, true, failed);
        vprog_check_case(batch, &value, true, failed);
    }
    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_vprog_chunks)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, vprog_chunks_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
