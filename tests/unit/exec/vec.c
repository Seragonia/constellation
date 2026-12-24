#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

#include <math.h>

static struct exec_test fixture;

/* A batch of the six columns holds 551 rows (its heap reserve), so the 1,000 rows are two batches. The two integer
 * columns of the chunk test hold 1,024. */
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

/* Columns: integers a, b; floats c, d; boolean e; node n (id(n) = n->id); */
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

/* The row interpreter over rows (nullptr: 0 to n - 1): tri for a predicate, the value otherwise. True when a row raised
 * an error. */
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

/* The case over every selection of the batch: all rows as nullptr and as an array, every third row, none, and only the
 * last row. */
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

/* Expressions that the batch evaluator must not take: a string, a CASE, a function other than id, POW, XOR and a node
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

/* Project: the batch path against the row path. Each plan runs over the same data twice: as FIXED8 vectors (a Values
 * node of integer, float and boolean tags) and as cell columns (the same Values with a string tag added, which the row
 * path reads), both plain and under a Filter that leaves every third row. */
enum : uint32_t {
    PROJ_ROWS = 3000,
    PROJ_CASES = 10,
    PROJ_ERROR_ROW = 2055,
    PROJ_OVERFLOW_ROW = 1500,
    PROJ_TEXT = 1 << 18,
    PROJ_INT = 1u << FMT_TAG_INTEGER,
    PROJ_FLOAT = 1u << FMT_TAG_FLOAT,
    PROJ_BOOL = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE,
    PROJ_STR = 1u << FMT_TAG_STRING,
    PROJ_NODE = 1u << FMT_TAG_NODE,
};

/* Cells by row, four to a row (a, b, c, d). edge 1 adds a zero divisor and an overflowing sum. */
static plan_ref proj_cell[2][PROJ_ROWS * 4];
static char proj_got[PROJ_TEXT], proj_want[PROJ_TEXT];
static uint8_t proj_want_flags[2];

static void proj_data(uint32_t edge)
{
    for (uint32_t i = 0; i < PROJ_ROWS; i++) {
        const int64_t a = (int64_t)((i * 7) % 11) - 5, b = 1 + (int64_t)((i * 5) % 7);
        const double c = ((double)((i * 3) % 9) - 4.0) * 0.5;
        const bool d = i % 2 == 0;
        val_ref cell[4] = {
            i % 13 == 4 ? (val_ref){.tag = FMT_TAG_NULL} : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = a},
            i % 17 == 3 ? (val_ref){.tag = FMT_TAG_NULL} : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = b},
            i % 11 == 6 ? (val_ref){.tag = FMT_TAG_NULL} : (val_ref){.tag = FMT_TAG_FLOAT, .u.f = c},
            i % 19 == 5 ? (val_ref){.tag = FMT_TAG_NULL} : (val_ref){.tag = d ? FMT_TAG_TRUE : FMT_TAG_FALSE},
        };
        if (edge != 0 && i == PROJ_OVERFLOW_ROW) {
            cell[0] = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = INT64_MAX - 1};
            cell[1] = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 2};
        }
        if (edge != 0 && i == PROJ_ERROR_ROW) cell[1] = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 0};
        for (uint32_t col = 0; col < 4; col++) proj_cell[edge][i * 4 + col] = exec_test_const(&fixture, &cell[col]);
    }
}

static void proj_tags(bool cells, uint32_t *tags)
{
    const uint32_t kinds[4] = {PROJ_INT, PROJ_INT, PROJ_FLOAT, PROJ_BOOL};
    for (uint32_t col = 0; col < 4; col++) tags[col] = kinds[col] | (cells ? PROJ_STR : 0);
}

/* The Values of the data, plain or under a Filter of a % 3 = 0. */
static plan_ref proj_input(uint32_t edge, bool cells, bool filter)
{
    uint32_t tags[4];
    proj_tags(cells, tags);
    plan_ref root = exec_test_values(&fixture, PROJ_ROWS, 4, proj_cell[edge], tags);
    if (!filter) return root;
    plan_ref mod = vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, vprog_col(0), vprog_int(3));
    struct plan_filter params = {.predicate = vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, mod, vprog_int(0))};
    return exec_test_node(&fixture, PLAN_OP_FILTER, root, &params, sizeof params, 4, tags);
}

static plan_ref proj_over(plan_ref child, bool keep, const plan_ref *items, uint32_t n_items, const uint32_t *tags,
                          uint32_t n_cols)
{
    struct plan_project params = {.items = exec_test_list(&fixture, n_items, items), .keep_input = keep};
    return exec_test_node(&fixture, PLAN_OP_PROJECT, child, &params, sizeof params, n_cols, tags);
}

/* The Project of case over child. 0 swaps the columns. 1 is a and a + b. 2 is a * 2 > b. 3 is -a. 4 is a / b (a zero
 * divisor on edge data). 5 is a + b (an overflow on edge data). 6 keeps the input and adds a * b. 7 is c + 1.5 and c >
 * a. 8 is d and NOT d. 9 is a and a string function, which the batch evaluator refuses. */
static plan_ref proj_case(uint32_t which, plan_ref child)
{
    const plan_ref a = vprog_col(0), b = vprog_col(1), c = vprog_col(2), d = vprog_col(3);
    plan_ref items[2] = {0, 0};
    uint32_t tags[5] = {0, 0, 0, 0, 0};
    uint32_t n_items = 1, n_cols = 1;
    bool keep = false;
    switch (which) {
    case 0:
        items[0] = b, items[1] = a, n_items = 2, n_cols = 2;
        tags[0] = tags[1] = PROJ_INT;
        break;
    case 1:
        items[0] = a, items[1] = vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, b), n_items = 2, n_cols = 2;
        tags[0] = tags[1] = PROJ_INT;
        break;
    case 2:
        items[0] =
            vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GT, vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, a, vprog_int(2)), b);
        tags[0] = PROJ_BOOL;
        break;
    case 3:
        items[0] = vprog_unary(PLAN_EXPR_ARITH, PLAN_ARITH_NEG, a);
        tags[0] = PROJ_INT;
        break;
    case 4:
        items[0] = vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, a, b);
        tags[0] = PROJ_INT;
        break;
    case 5:
        items[0] = vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, a, b);
        tags[0] = PROJ_INT;
        break;
    case 6:
        keep = true;
        items[0] = vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, a, b), n_cols = 5;
        tags[0] = tags[1] = tags[4] = PROJ_INT, tags[2] = PROJ_FLOAT, tags[3] = PROJ_BOOL;
        break;
    case 7:
        items[0] = vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, c, vprog_real(1.5));
        items[1] = vprog_bin(PLAN_EXPR_COMPARE, PLAN_CMP_GT, c, a), n_items = 2, n_cols = 2;
        tags[0] = PROJ_FLOAT, tags[1] = PROJ_BOOL;
        break;
    case 8:
        items[0] = d, items[1] = vprog_unary(PLAN_EXPR_NOT, 0, d), n_items = 2, n_cols = 2;
        tags[0] = tags[1] = PROJ_BOOL;
        break;
    default:
        items[0] = a;
        items[1] = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, vprog_func("substring", 3), 0, 3,
                                  exec_test_str(&fixture, "abcdef"), vprog_int(2), vprog_int(3));
        n_items = 2, n_cols = 2;
        tags[0] = PROJ_INT, tags[1] = PROJ_STR;
        break;
    }
    return proj_over(child, keep, items, n_items, tags, n_cols);
}

/* Whether a case raises an error on the edge data, which both runs must raise in the same way. */
static bool proj_fails(uint32_t which)
{
    return which == 4 || which == 5;
}

static uint32_t proj_edge(uint32_t which)
{
    return proj_fails(which) ? 1 : 0;
}

/* The rows of root as text, its status, and the error it raised (code, detail, position). */
static cn_status proj_run(plan_ref root, char *text, struct base_error *error)
{
    uint32_t batches = 0;
    *fixture.ctx.run.error = (struct base_error){0};
    cn_status status = exec_test_rows(&fixture, root, 40, text, PROJ_TEXT, &batches);
    *error = *fixture.ctx.run.error;
    return status;
}

/* The two plans give the same status, error and rows, and status is that of the first one. A failed statement has
 * delivered only the rows before its error, and how many depends on the batches, so its rows must be a prefix of the
 * other's. */
static bool proj_same(plan_ref batch_root, plan_ref row_root, cn_status *status)
{
    struct base_error batch_error = {0}, row_error = {0};
    const cn_status batch_status = proj_run(batch_root, proj_got, &batch_error);
    const cn_status row_status = proj_run(row_root, proj_want, &row_error);
    const size_t got = strlen(proj_got), want = strlen(proj_want);
    *status = batch_status;
    const bool rows = batch_status == CN_OK ? got == want && memcmp(proj_got, proj_want, got) == 0
                                            : memcmp(proj_got, proj_want, got < want ? got : want) == 0;
    return batch_status == row_status && rows && batch_error.code == row_error.code &&
           batch_error.detail == row_error.detail && batch_error.position == row_error.position;
}

/* Runs root as exec_test_rows does, with each output batch handed over to check. */
static cn_status proj_batches(plan_ref root, void (*check)(struct exec_batch *, int *), int *failed, uint32_t *batches)
{
    struct exec_stmt stmt;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, 40);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        check(slab.ptr, failed);
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
        (*batches)++;
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

static void proj_columns_check(struct exec_batch *b, int *failed)
{
    CN_CHECK(b->rows > 0);
    for (uint32_t col = 0; col < 2; col++)
        CN_CHECK(exec_col_kind_of(b, col) == EXEC_COL_FIXED8 && exec_col_flags_of(b, col) == proj_want_flags[col]);
}

static void proj_refused_check(struct exec_batch *b, int *failed)
{
    CN_CHECK(b->rows > 0);
    CN_CHECK(exec_col_kind_of(b, 0) == EXEC_COL_FIXED8 && exec_col_kind_of(b, 1) == EXEC_COL_CELL);
}

static void proj_columns_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    proj_data(0);
    proj_data(1);
    for (uint32_t which = 0; which < PROJ_CASES; which++) {
        const uint32_t edge = proj_edge(which);
        for (uint32_t filter = 0; filter < 2; filter++) {
            cn_status status = CN_OK;
            const plan_ref batch = proj_case(which, proj_input(edge, false, filter));
            const plan_ref row = proj_case(which, proj_input(edge, true, filter));
            CN_CHECK(proj_same(batch, row, &status));
            CN_CHECK((status != CN_OK) == proj_fails(which));
        }
    }
    CN_CHECK(exec_test_close(&fixture));
}

enum : uint64_t {
    PROJ_GRAPH = 3,
    PROJ_LABEL = 5,
    PROJ_NUM = 61,
    PROJ_EVERY = 63,
    PROJ_NODES = 1100,
    PROJ_MIXED = 1001
};
static uint8_t proj_txn;

static void proj_prop(uint64_t id, uint64_t key, const char *text, int64_t num)
{
    CN_ASSERT(store_dbl.n_props < SD_PROPS);
    struct sd_prop *prop = &store_dbl.prop[store_dbl.n_props++];
    *prop = (struct sd_prop){
        .owner = {.kind = FMT_TAG_NODE, .graph = PROJ_GRAPH, .node = id, .rel_id = id}, .key = key, .live = true};
    prop->v = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = num};
    if (text == nullptr) return;
    memcpy(prop->text, text, strlen(text));
    prop->v = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)prop->text, strlen(text)}};
}

/* Nodes 1 to 1100, all {A}, with an integer 7 * id and an integer 2 * id, except node 1001, whose 2 * id is the string
 * q. The integer column is FIXED8 in the first batch and a cell column from the second on. */
static void proj_mixed_graph(void)
{
    sd_reset();
    for (uint64_t id = 1; id <= PROJ_NODES; id++) {
        sd_node_add(PROJ_GRAPH, id);
        sd_node_labels(PROJ_GRAPH, id, (const uint64_t[]){PROJ_LABEL}, 1);
        proj_prop(id, PROJ_EVERY, nullptr, (int64_t)(7 * id));
        if (id == PROJ_MIXED)
            proj_prop(id, PROJ_NUM, "q", 0);
        else
            proj_prop(id, PROJ_NUM, nullptr, (int64_t)(2 * id));
    }
}

/* A node Scan of labels with the two integer properties as columns 1 and 2. */
static plan_ref proj_scan(plan_ref labels)
{
    const uint32_t tags[] = {PROJ_NODE, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    const uint64_t keys[] = {PROJ_NUM, PROJ_EVERY};
    struct plan_scan params = {.element = PLAN_ELEMENT_NODE, .graph = PROJ_GRAPH, .labels = labels};
    for (uint32_t i = 0; i < 2; i++) CN_ASSERT(plan_list_append(&fixture.arena, &params.props, keys[i]) == CN_OK);
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &params, sizeof params, 3, tags);
    struct plan_physical physical = {.min_slabs = (uint16_t)(2 + 1 + 2 * 2)};
    struct plan_node *pinned = nullptr;
    CN_ASSERT(plan_node_pin(&fixture.arena, root, &pinned) == CN_OK);
    pinned->physical = exec_test_object(&fixture, &physical, sizeof physical);
    plan_node_unpin(&fixture.arena, root);
    return root;
}

/* A Limit over child that passes every row: the Project under it keeps its output batch from one input batch to the
 * next, as an operator in the middle of a stage does. */
static plan_ref proj_limit(plan_ref child, uint32_t n_cols, const uint32_t *tags)
{
    struct plan_limit params = {.skip = exec_test_int(&fixture, 0), .limit = exec_test_int(&fixture, PROJ_ROWS)};
    return exec_test_node(&fixture, PLAN_OP_LIMIT, child, &params, sizeof params, n_cols, tags);
}

/* Projects over the mixed Scan (batch path, then the row path from the second batch) and over the same Scan read as
 * cells (the row path): an integer column that narrows, a column that is a cell from the second batch, and the ids of
 * the node column. */
static void proj_scan_body(void *, uint32_t, int *failed)
{
    proj_mixed_graph();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&proj_txn;
    vprog_id_func = vprog_func("id", 1);
    const plan_ref label = exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, PROJ_LABEL, 0, 0);
    const plan_ref any = exec_test_expr(&fixture, PLAN_EXPR_OR, 0, 0, 0, 2, label,
                                        exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, label));
    const plan_ref narrow[2] = {exec_test_col(&fixture, 1),
                                vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, exec_test_col(&fixture, 2), vprog_int(1))};
    const uint32_t narrow_tags[2] = {PROJ_INT | PROJ_STR, PROJ_INT};
    const plan_ref ids[1] = {
        vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, vprog_id(exec_test_col(&fixture, 0)), vprog_int(7))};
    const uint32_t id_tags[4] = {PROJ_NODE, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, PROJ_INT};
    cn_status status = CN_OK;
    CN_CHECK(proj_same(proj_limit(proj_over(proj_scan(label), false, narrow, 2, narrow_tags, 2), 2, narrow_tags),
                       proj_limit(proj_over(proj_scan(any), false, narrow, 2, narrow_tags, 2), 2, narrow_tags),
                       &status));
    CN_CHECK(status == CN_OK && store_dbl.open_iters == 0);
    CN_CHECK(proj_same(proj_limit(proj_over(proj_scan(label), true, ids, 1, id_tags, 4), 4, id_tags),
                       proj_limit(proj_over(proj_scan(any), true, ids, 1, id_tags, 4), 4, id_tags), &status));
    CN_CHECK(status == CN_OK && store_dbl.open_iters == 0);
    /* An output row much wider than that of the input: one input batch goes out by columns in several parts. */
    plan_ref wide[8];
    uint32_t wide_tags[11] = {PROJ_NODE, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    for (uint32_t i = 0; i < 8; i++) {
        wide[i] = vprog_bin(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, exec_test_col(&fixture, 2), vprog_int(i));
        wide_tags[3 + i] = PROJ_INT;
    }
    CN_CHECK(proj_same(proj_limit(proj_over(proj_scan(label), true, wide, 8, wide_tags, 11), 11, wide_tags),
                       proj_limit(proj_over(proj_scan(any), true, wide, 8, wide_tags, 11), 11, wide_tags), &status));
    CN_CHECK(status == CN_OK && store_dbl.open_iters == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_project_columns_equal)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, proj_columns_body);
    ok = ok && exec_test_run(&fixture, proj_scan_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void proj_string_check(struct exec_batch *b, int *failed)
{
    CN_CHECK(b->rows == 1 && exec_col_kind_of(b, 0) == EXEC_COL_FIXED8);
    val_ref value;
    exec_cell_get(b, 1, 0, &value);
    CN_CHECK(value.tag == FMT_TAG_STRING && value.u.s.len == 4 && memcmp(value.u.s.ptr, "city", 4) == 0);
}

static void proj_layout_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    proj_data(0);
    uint32_t batches = 0;
    proj_want_flags[0] = proj_want_flags[1] = FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT;
    CN_CHECK(proj_batches(proj_case(1, proj_input(0, false, false)), proj_columns_check, failed, &batches) == CN_OK);
    CN_CHECK(batches > 1);
    proj_want_flags[0] = FMT_TAG_FLOAT << EXEC_COL_TAG_SHIFT;
    proj_want_flags[1] = FMT_TAG_TRUE << EXEC_COL_TAG_SHIFT;
    batches = 0;
    CN_CHECK(proj_batches(proj_case(7, proj_input(0, false, false)), proj_columns_check, failed, &batches) == CN_OK);
    CN_CHECK(batches > 1);
    const uint32_t tags[] = {PROJ_INT, PROJ_STR, PROJ_INT};
    const plan_ref cells[] = {exec_test_int(&fixture, 7), exec_test_str(&fixture, "city"), exec_test_int(&fixture, 8)};
    const plan_ref input = exec_test_values(&fixture, 1, 3, cells, tags);
    const plan_ref items[] = {exec_test_col(&fixture, 2), exec_test_col(&fixture, 1)};
    const uint32_t outputs[] = {PLAN_TYPE_ANY_TAGS, PROJ_STR};
    batches = 0;
    CN_CHECK(proj_batches(proj_over(input, false, items, 2, outputs, 2), proj_string_check, failed, &batches) == CN_OK);
    CN_CHECK(batches == 1);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_project_columns_layout)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, proj_layout_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void proj_refused_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    proj_data(0);
    uint32_t batches = 0;
    CN_CHECK(proj_batches(proj_case(9, proj_input(0, false, false)), proj_refused_check, failed, &batches) == CN_OK);
    CN_CHECK(batches > 1);
    cn_status status = CN_OK;
    CN_CHECK(proj_same(proj_case(9, proj_input(0, false, false)), proj_case(9, proj_input(0, true, false)), &status));
    CN_CHECK(status == CN_OK);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_project_columns_refused)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, proj_refused_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
