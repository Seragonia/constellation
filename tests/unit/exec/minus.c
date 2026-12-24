#include "cn_test.h"
#include "exec_test.h"

/* Minus (SPARQL MINUS) over Values: shared variables as keys, unbound values on either side, duplicates, empty sides,
 * several thousand rows parked and unparked, 200,000 rows on each side through the sorted path, and large string values
 * counted back to zero. Each expected text is worked out from the rule the case names: a left row is removed when some
 * right row is compatible with it (every key that both bind is equal) and at least one key is bound on both sides. The
 * survivors with every key bound come first, in key order, then the others in input order. */

enum : uint32_t {
    INT_TAGS = 1u << FMT_TAG_INTEGER,
    UNBOUND_KEY = UINT32_MAX - 1,
    MANY = 3000,
    HUGE = 200000,
    HUGE_PARKED = 20000,
    CELLS_MAX = 2 * HUGE,
    LARGE = 1500,
    ROW_TEXT = 16,
    TEXT_MAX = 1u << 20,
};

static struct exec_test fixture;
static const uint32_t int1[] = {INT_TAGS};
static const uint32_t int2[] = {INT_TAGS, INT_TAGS};
static const uint32_t str_int[] = {PLAN_TYPE_ANY_TAGS, INT_TAGS};
static const uint32_t none[1] = {0};

static plan_ref cell(uint32_t value)
{
    if (value == UNBOUND_KEY) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_UNBOUND});
    return exec_test_int(&fixture, value);
}

/* Lets every output column of node hold unbound. */
static void may_be_unbound(plan_ref node)
{
    struct plan_node copy;
    if (exec_node_get(&fixture.ctx, node, &copy) != CN_OK) return;
    uint64_t count = 0;
    if (plan_list_count(&fixture.arena, copy.columns, &count) != CN_OK) return;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_column *col = nullptr;
        if (plan_list_get(&fixture.arena, copy.columns, i, &ref) != CN_OK) return;
        if (plan_arena_pin(&fixture.arena, ref, (void **)&col) != CN_OK) return;
        col->type.flags |= PLAN_TYPE_MAY_BE_UNBOUND;
        col->type.tags |= 1u << FMT_TAG_UNBOUND;
        plan_arena_unpin(&fixture.arena, ref);
    }
}

/* Values of n_rows rows of width integers, with UNBOUND_KEY for an unbound one. */
static plan_ref side(uint32_t n_rows, uint32_t width, const uint32_t *values, const uint32_t *tags)
{
    static plan_ref cells[CELLS_MAX];
    for (uint32_t i = 0; i < n_rows * width; i++) cells[i] = cell(values[i]);
    plan_ref node = exec_test_values(&fixture, n_rows, width, cells, tags);
    if (node != 0) may_be_unbound(node);
    return node;
}

/* Minus of left and right over width columns. Column i is a shared variable when bit i of shared is set, and its right
 * column is column i. The result is the left columns, unbound allowed. */
static plan_ref minus_plan(plan_ref left, plan_ref right, uint32_t width, uint32_t shared, const uint32_t *tags)
{
    plan_ref left_cols[2] = {0}, right_cols[2] = {0}, key_cols[2] = {0};
    uint32_t n_keys = 0;
    for (uint32_t i = 0; i < width; i++) {
        left_cols[i] = i;
        right_cols[i] = (shared >> i) & 1 ? i : PLAN_COL_NONE;
        if ((shared >> i) & 1) key_cols[n_keys++] = i;
    }
    plan_ref columns[2] = {exec_test_list(&fixture, width, left_cols), exec_test_list(&fixture, width, right_cols)};
    struct plan_set_op params = {.columns = exec_test_list(&fixture, 2, columns),
                                 .keys = exec_test_list(&fixture, n_keys, key_cols)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_MINUS, left, &params, sizeof params, width, tags);
    if (node == 0 || plan_node_child_add(&fixture.arena, node, right) != CN_OK) return 0;
    plan_ref root = exec_test_result(&fixture, node, width, tags);
    if (root == 0) return 0;
    may_be_unbound(node);
    may_be_unbound(root);
    return root;
}

static plan_ref case_plan(uint32_t width, uint32_t n_left, const uint32_t *left, uint32_t n_right,
                          const uint32_t *right, uint32_t shared)
{
    const uint32_t *tags = width == 1 ? int1 : int2;
    plan_ref l = side(n_left, width, left, tags);
    plan_ref r = side(n_right, width, right, tags);
    return l == 0 || r == 0 ? 0 : minus_plan(l, r, width, shared, tags);
}

static bool rows_are(plan_ref root, uint32_t grant, const char *want)
{
    static char text[TEXT_MAX];
    if (root == 0) return false;
    uint32_t batches = 0;
    cn_status status = exec_test_rows(&fixture, root, grant, text, sizeof text, &batches);
    bool same = status == CN_OK && strcmp(text, want) == 0;
    if (!same) printf("  status %d got %.200s\n  want %.200s\n", (int)status, text, want);
    return same;
}

/* Runs root, parking the statement after every result batch. Gives the text of its rows and the number of parks that
 * gave back slabs. */
static cn_status run_parked(plan_ref root, uint32_t grant, char *out, size_t cap, uint32_t *parks)
{
    struct exec_stmt stmt;
    size_t len = 0;
    out[0] = 0;
    *parks = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, grant);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        exec_test_text(&fixture.ctx, slab.ptr, out, cap, &len);
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
        uint32_t before = tmp_test_slabs(&fixture.base);
        for (bool done = false; !done && status == CN_OK;) status = exec_stmt_park_step(&stmt, &done);
        if (tmp_test_slabs(&fixture.base) < before) (*parks)++;
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

/* Left rows (1,10) (2,11) (2,11) (3,unbound) (unbound,13) (4,14); right rows (2,11) (3,99) (unbound,14) (5,unbound).
 * Shared x and y: (1,10) differs from every right row, so it stays; each (2,11) matches (2,11) on the sorted path;
 * (3,unbound) has an unbound y, so it is tested in the nested loop and matches (3,99) on x; (unbound,13) is tested in
 * the nested loop and differs on y from every right row that binds y, and (5,unbound) shares no bound variable with it,
 * so it stays; (4,14) matches the small right row (unbound,14) on y. Its rows are the one case where all four classes
 * (left bound or unbound, right bound or unbound) decide a row. Survivors: (1,10) then (unbound,13).
 * Shared x only: (2,11) pair removed by (2,11) on x; (3,unbound) removed by (3,99); (1,10) and (4,14) stay in key
 * order, then (unbound,13), which shares no bound variable.
 * Shared y only: (2,11) pair removed by (2,11) on y; (4,14) removed by (unbound,14) on y; (1,10) and (unbound,13) stay
 * in key order, then (3,unbound), which shares no bound variable.
 * No shared variable: nothing is removed, and the input order stays. */
static const uint32_t left_cells[] = {1, 10, 2, 11, 2, 11, 3, UNBOUND_KEY, UNBOUND_KEY, 13, 4, 14};
static const uint32_t right_cells[] = {2, 11, 3, 99, UNBOUND_KEY, 14, 5, UNBOUND_KEY};

static void cases(int *failed)
{
    CN_CHECK(rows_are(case_plan(2, 6, left_cells, 4, right_cells, 3), 40, "1,10;?28,13;"));
    CN_CHECK(rows_are(case_plan(2, 6, left_cells, 4, right_cells, 1), 40, "1,10;4,14;?28,13;"));
    CN_CHECK(rows_are(case_plan(2, 6, left_cells, 4, right_cells, 2), 40, "1,10;?28,13;3,?28;"));
    CN_CHECK(rows_are(case_plan(2, 6, left_cells, 4, right_cells, 0), 40, "1,10;2,11;2,11;3,?28;?28,13;4,14;"));

    /* Two shared variables, only y matches: (2,11) shares x with (2,99) but y differs, so it stays; (3,12) matches. */
    static const uint32_t two_left[] = {2, 11, 3, 12}, two_right[] = {2, 99, 3, 12};
    CN_CHECK(rows_are(case_plan(2, 2, two_left, 2, two_right, 3), 40, "2,11;"));

    /* Duplicates on the left are kept as duplicates when nothing removes them. */
    static const uint32_t dup_left[] = {1, 10, 1, 10}, dup_right[] = {2, 10};
    CN_CHECK(rows_are(case_plan(2, 2, dup_left, 1, dup_right, 3), 40, "1,10;1,10;"));

    /* Empty right side: nothing is removed.  Empty left side: nothing comes out. */
    CN_CHECK(rows_are(case_plan(2, 2, dup_left, 0, none, 3), 40, "1,10;1,10;"));
    CN_CHECK(rows_are(case_plan(2, 0, none, 1, dup_right, 3), 40, ""));
}

/* Left rows 0 to 2,999 against right rows 1,000 to 2,999 on the one shared column: rows 0 to 999 stay. Run unparked,
 * then parked after every result batch. */
static void big(int *failed)
{
    static uint32_t left[MANY], right[2000];
    static char want[1000 * 6], got[1000 * 6];
    size_t len = 0;
    for (uint32_t i = 0; i < MANY; i++) left[i] = i;
    for (uint32_t i = 0; i < 2000; i++) right[i] = 1000 + i;
    for (uint32_t i = 0; i < 1000; i++) len += (size_t)snprintf(want + len, sizeof want - len, "%u;", i);
    plan_ref root = case_plan(1, MANY, left, 2000, right, 1);
    CN_CHECK(rows_are(root, 40, want));
    uint32_t parks = 0;
    CN_CHECK(root != 0 && run_parked(root, 40, got, sizeof got, &parks) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(parks > 0);
}

/* Large strings: a left row whose large value equals the right one is removed, while a different large value and a
 * small string stay. The large values are counted and dropped when the statement closes. */
static plan_ref lob_text(char fill, val_ref *stored)
{
    static uint8_t text[LARGE];
    memset(text, fill, sizeof text);
    val_ref whole = {.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}};
    if (exec_lob_spill(&fixture.ctx, &whole, stored) != CN_OK) return 0;
    plan_ref loc = exec_test_object(&fixture, stored->u.raw, sizeof(lob_loc));
    plan_ref expr = exec_test_expr(&fixture, PLAN_EXPR_CONST, 0, loc, sizeof text, 0);
    struct plan_expr *pinned = nullptr;
    if (plan_arena_pin(&fixture.arena, expr, (void **)&pinned) != CN_OK) return 0;
    pinned->flags = PLAN_EXPR_CONST_LOB;
    plan_arena_unpin(&fixture.arena, expr);
    return expr;
}

static void large(int *failed)
{
    val_ref x = {0}, same = {0}, y = {0};
    plan_ref lob_x = lob_text('x', &x), lob_same = lob_text('x', &same), lob_y = lob_text('y', &y);
    CN_CHECK(lob_x != 0 && lob_same != 0 && lob_y != 0);
    if (*failed) return;
    plan_ref small = exec_test_str(&fixture, "abc");
    plan_ref left = exec_test_values(&fixture, 3, 2,
                                     (plan_ref[]){lob_x, exec_test_int(&fixture, 1), small, exec_test_int(&fixture, 2),
                                                  lob_y, exec_test_int(&fixture, 3)},
                                     str_int);
    plan_ref right = exec_test_values(&fixture, 1, 2, (plan_ref[]){lob_same, exec_test_int(&fixture, 7)}, str_int);
    plan_ref root = left == 0 || right == 0 ? 0 : minus_plan(left, right, 2, 1, str_int);
    char want[64];
    snprintf(want, sizeof want, "abc,2;?%u,3;", FMT_TAG_LOB_REF);
    CN_CHECK(rows_are(root, 40, want));
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)x.u.raw);
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)same.u.raw);
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)y.u.raw);
}

/* Runs root, parking the statement after every turn. Gives the text of its rows and how many turns left work parked. */
static cn_status run_turn_parked(plan_ref root, uint32_t grant, char *out, size_t cap, uint32_t *parks)
{
    struct exec_stmt stmt;
    size_t len = 0;
    out[0] = 0;
    *parks = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, grant);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        if (status != CN_WAIT) {
            bool done = false;
            cn_status parked = exec_stmt_park_step(&stmt, &done);
            (*parks)++;
            for (; parked == CN_OK && !done;) parked = exec_stmt_park_step(&stmt, &done);
            if (parked != CN_OK) {
                status = parked;
                break;
            }
        }
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        exec_test_text(&fixture.ctx, slab.ptr, out, cap, &len);
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

/* 200,000 left rows against 200,000 right rows, all bound, half of them matching: the sorted path, which takes seconds
 * where a nested loop would take hours. Survivors 0 to 99,999 in order. */
static void huge(int *failed)
{
    static uint32_t left[HUGE], right[HUGE];
    static char want[HUGE * 6];
    size_t len = 0;
    for (uint32_t i = 0; i < HUGE; i++) left[i] = i;
    for (uint32_t i = 0; i < HUGE; i++) right[i] = HUGE / 2 + i;
    for (uint32_t i = 0; i < HUGE / 2; i++) len += (size_t)snprintf(want + len, sizeof want - len, "%u;", i);
    CN_CHECK(rows_are(case_plan(1, HUGE, left, HUGE, right, 1), 40, want));
}

/* The same shape at 20,000 rows, parked after every turn, unparked, and the survivors 0 to 9,999 in order. */
static void huge_parked(int *failed)
{
    static uint32_t left[HUGE_PARKED], right[HUGE_PARKED];
    static char want[HUGE_PARKED * 6], got[HUGE_PARKED * 6];
    size_t len = 0;
    for (uint32_t i = 0; i < HUGE_PARKED; i++) left[i] = i;
    for (uint32_t i = 0; i < HUGE_PARKED; i++) right[i] = HUGE_PARKED / 2 + i;
    for (uint32_t i = 0; i < HUGE_PARKED / 2; i++) len += (size_t)snprintf(want + len, sizeof want - len, "%u;", i);
    plan_ref root = case_plan(1, HUGE_PARKED, left, HUGE_PARKED, right, 1);
    uint32_t parks = 0;
    CN_CHECK(root != 0 && run_turn_parked(root, 40, got, sizeof got, &parks) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(parks > 0);
}

static void minus_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    uint32_t slabs = tmp_test_slabs(&fixture.base);
    cases(failed);
    if (!*failed) big(failed);
    if (!*failed) huge(failed);
    if (!*failed) huge_parked(failed);
    if (!*failed) large(failed);
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_minus_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, minus_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
