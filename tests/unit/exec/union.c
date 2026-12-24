#include "cn_test.h"
#include "exec_test.h"

/* Union (UNION ALL) over Values, column maps, Argument-fed branches under an Apply, large values, and a run parked
 * after every result batch. */

enum : uint32_t {
    INT_TAGS = 1u << FMT_TAG_INTEGER,
    MANY = 3000,
    LARGE = 1500,
    ROW_TEXT = 16,
};

static struct exec_test fixture;
static const uint32_t out1[] = {PLAN_TYPE_ANY_TAGS};
static const uint32_t out2[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
static const uint32_t int1[] = {INT_TAGS};
static const uint32_t int2[] = {INT_TAGS, INT_TAGS};

/* A Values node of n_rows rows of n_cols integers, row by row from v. */
static plan_ref values_of(uint32_t n_rows, uint32_t n_cols, const int64_t *v)
{
    static plan_ref cells[MANY * 2];
    for (uint32_t i = 0; i < n_rows * n_cols; i++) cells[i] = exec_test_int(&fixture, v[i]);
    return exec_test_values(&fixture, n_rows, n_cols, cells, n_cols == 1 ? int1 : int2);
}

/* A Union over branches. maps is nullptr for rows that pass through, else a list of column numbers for each branch. */
static plan_ref union_of(uint32_t n, const plan_ref *branches, plan_ref maps, const uint32_t *tags, uint32_t n_out)
{
    struct plan_set_op params = {.columns = maps};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_UNION, branches[0], &params, sizeof params, n_out, tags);
    for (uint32_t i = 1; node != 0 && i < n; i++)
        if (plan_node_child_add(&fixture.arena, node, branches[i]) != CN_OK) return 0;
    return node;
}

/* The union under a Result, the root of every test statement. */
static plan_ref union_root(uint32_t n, const plan_ref *branches, plan_ref maps, const uint32_t *tags, uint32_t n_out)
{
    plan_ref node = union_of(n, branches, maps, tags, n_out);
    return node == 0 ? 0 : exec_test_result(&fixture, node, n_out, tags);
}

static plan_ref column_map(uint32_t n, const plan_ref *cols)
{
    return exec_test_list(&fixture, n, cols);
}

static plan_ref maps_of(uint32_t n, const plan_ref *maps)
{
    plan_ref list = 0;
    for (uint32_t i = 0; i < n; i++)
        if (plan_list_append(&fixture.arena, &list, maps[i]) != CN_OK) return 0;
    return list;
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

static bool rows_are(plan_ref root, uint32_t grant, const char *want)
{
    static char text[MANY * ROW_TEXT];
    uint32_t batches = 0;
    cn_status status = exec_test_rows(&fixture, root, grant, text, sizeof text, &batches);
    bool same = status == CN_OK && strcmp(text, want) == 0;
    if (!same) printf("  status %d got %.200s\n  want %.200s\n", (int)status, text, want);
    return same;
}

/* Branches in order, with empty ones first, in the middle, last, and all of them empty. */
static void ops(int *failed)
{
    static const int64_t v12[] = {1, 2}, v345[] = {3, 4, 5}, v6[] = {6}, none[1] = {0};
    plan_ref a = values_of(2, 1, v12);
    plan_ref b = values_of(3, 1, v345);
    plan_ref c = values_of(1, 1, v6);
    plan_ref e = values_of(0, 1, none);
    CN_CHECK(rows_are(union_root(2, (plan_ref[]){a, b}, 0, out1, 1), 40, "1;2;3;4;5;"));
    CN_CHECK(rows_are(union_root(3, (plan_ref[]){a, b, c}, 0, out1, 1), 16, "1;2;3;4;5;6;"));
    CN_CHECK(rows_are(union_root(3, (plan_ref[]){e, a, b}, 0, out1, 1), 40, "1;2;3;4;5;"));
    CN_CHECK(rows_are(union_root(3, (plan_ref[]){a, e, b}, 0, out1, 1), 16, "1;2;3;4;5;"));
    CN_CHECK(rows_are(union_root(3, (plan_ref[]){a, b, e}, 0, out1, 1), 40, "1;2;3;4;5;"));
    plan_ref e2 = values_of(0, 1, none);
    CN_CHECK(rows_are(union_root(2, (plan_ref[]){e, e2}, 0, out1, 1), 16, ""));
}

/* Column maps reorder the first branch and pad the second's first column with unbound. Without maps the rows pass
 * through. */
static void maps(int *failed)
{
    static const int64_t p[] = {1, 10, 2, 20}, q[] = {3, 30};
    plan_ref a = values_of(2, 2, p);
    plan_ref b = values_of(1, 2, q);
    plan_ref first[] = {1, 0};
    plan_ref second[] = {PLAN_COL_NONE, 1};
    plan_ref list = maps_of(2, (plan_ref[]){column_map(2, first), column_map(2, second)});
    CN_CHECK(rows_are(union_root(2, (plan_ref[]){a, b}, list, out2, 2), 40, "10,1;20,2;?28,30;"));
    CN_CHECK(rows_are(union_root(2, (plan_ref[]){a, b}, 0, out2, 2), 16, "1,10;2,20;3,30;"));
}

/* Branch rows past one batch: 3,000 and 2,000 rows, run unparked, then parked after every result batch. */
static void big(int *failed)
{
    static int64_t first[MANY], second[2000];
    static char want[(MANY + 2000) * 6], got[(MANY + 2000) * 6];
    size_t len = 0;
    for (uint32_t i = 0; i < MANY; i++) first[i] = i;
    for (uint32_t i = 0; i < 2000; i++) second[i] = 5000 + i;
    for (uint32_t i = 0; i < MANY; i++) len += (size_t)snprintf(want + len, sizeof want - len, "%u;", i);
    for (uint32_t i = 0; i < 2000; i++) len += (size_t)snprintf(want + len, sizeof want - len, "%u;", 5000 + i);
    plan_ref a = values_of(MANY, 1, first);
    plan_ref b = values_of(2000, 1, second);
    plan_ref root = union_root(2, (plan_ref[]){a, b}, 0, out1, 1);
    CN_CHECK(root != 0 && rows_are(root, 16, want));
    uint32_t parks = 0;
    CN_CHECK(run_parked(root, 40, got, sizeof got, &parks) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(parks > 0);
}

/* UNION under the inner sub-plan of an Apply, where both branches read the Argument: plain, and with the outer-row id
 * as the first column of the rows. The Apply runs one outer row per chunk, as its plan says for a union. */
static void first_outer_row(plan_ref node)
{
    struct plan_node *pinned = nullptr;
    plan_ref col_ref = 0;
    struct plan_column *col = nullptr;
    if (plan_node_pin(&fixture.arena, node, &pinned) != CN_OK) return;
    plan_ref cols = pinned->columns;
    plan_node_unpin(&fixture.arena, node);
    if (plan_list_get(&fixture.arena, cols, 0, &col_ref) != CN_OK ||
        plan_arena_pin(&fixture.arena, col_ref, (void **)&col) != CN_OK)
        return;
    col->kind = PLAN_COL_OUTER_ROW;
    plan_arena_unpin(&fixture.arena, col_ref);
}

static plan_ref nested_apply(plan_ref outer_plan, bool tagged, uint8_t flags)
{
    const uint32_t width = tagged ? 2 : 1;
    const uint32_t tags[] = {INT_TAGS, PLAN_TYPE_ANY_TAGS};
    plan_ref first = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, width, tags);
    plan_ref second = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, width, tags);
    if (first == 0 || second == 0) return 0;
    if (tagged) {
        first_outer_row(first);
        first_outer_row(second);
    }
    struct plan_filter keep = {.predicate = exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_TRUE})};
    plan_ref kept = exec_test_node(&fixture, PLAN_OP_FILTER, second, &keep, sizeof keep, width, tags);
    plan_ref uni = union_of(2, (plan_ref[]){first, kept}, 0, tags, width);
    if (uni == 0) return 0;
    if (tagged) first_outer_row(uni);
    plan_ref zero = 0;
    struct plan_apply params = {.arguments = exec_test_list(&fixture, 1, &zero)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_APPLY, outer_plan, &params, sizeof params, 2, out2);
    struct plan_node *pinned = nullptr;
    if (node == 0 || plan_node_child_add(&fixture.arena, node, uni) != CN_OK ||
        plan_node_pin(&fixture.arena, node, &pinned) != CN_OK)
        return 0;
    pinned->join_kind = PLAN_JOIN_INNER;
    pinned->flags = flags;
    plan_node_unpin(&fixture.arena, node);
    return exec_test_result(&fixture, node, 2, out2);
}

static void nested(int *failed)
{
    static const int64_t ids[] = {1, 3, 4, 2};
    for (uint32_t tagged = 0; tagged < 2 && !*failed; tagged++) {
        plan_ref root = nested_apply(values_of(4, 1, ids), tagged, PLAN_NODE_ONE_ROW_PER_CHUNK);
        CN_CHECK(root != 0);
        if (*failed) return;
        const char *want = "1,1;1,1;3,3;3,3;4,4;4,4;2,2;2,2;";
        CN_CHECK(rows_are(root, 16, want));
        CN_CHECK(rows_are(root, 40, want));
    }
}

/* Large values: a constant spilled to a temp large value, shared by three rows, and a small string between them. */
static plan_ref lob_const(val_ref *stored)
{
    static uint8_t text[LARGE];
    memset(text, 'x', sizeof text);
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
    val_ref stored = {0};
    plan_ref lob = lob_const(&stored);
    CN_CHECK(lob != 0);
    if (*failed) return;
    plan_ref small = exec_test_str(&fixture, "abc");
    plan_ref a = exec_test_values(&fixture, 3, 1, (plan_ref[]){lob, small, lob}, out1);
    plan_ref b = exec_test_values(&fixture, 1, 1, (plan_ref[]){lob}, out1);
    char want[64];
    snprintf(want, sizeof want, "?%u;abc;?%u;?%u;", FMT_TAG_LOB_REF, FMT_TAG_LOB_REF, FMT_TAG_LOB_REF);
    CN_CHECK(rows_are(union_root(2, (plan_ref[]){a, b}, 0, out1, 1), 40, want));
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)stored.u.raw);
}

static void union_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    uint32_t slabs = tmp_test_slabs(&fixture.base);
    ops(failed);
    if (!*failed) maps(failed);
    if (!*failed) big(failed);
    if (!*failed) nested(failed);
    if (!*failed) large(failed);
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_union_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, union_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
