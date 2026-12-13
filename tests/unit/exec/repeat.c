#include "cn_test.h"
#include "exec_test.h"

enum : uint32_t {
    INT_TAGS = 1u << FMT_TAG_INTEGER,
    MANY = 1200,
    LARGE = 1500,
    TEXT = 1 << 16,
};

static struct exec_test fixture;
static const uint32_t out1[] = {PLAN_TYPE_ANY_TAGS};
static const uint32_t int1[] = {INT_TAGS};
static const uint32_t int2[] = {INT_TAGS, INT_TAGS};

static plan_ref values_of(uint32_t n_rows, uint32_t n_cols, const int64_t *v)
{
    static plan_ref cells[MANY * 2];
    for (uint32_t i = 0; i < n_rows * n_cols; i++) cells[i] = exec_test_int(&fixture, v[i]);
    return exec_test_values(&fixture, n_rows, n_cols, cells, n_cols == 1 ? int1 : int2);
}

static const uint32_t *tags_of(uint32_t n_cols)
{
    return n_cols == 1 ? int1 : int2;
}

static plan_ref int_arg(uint32_t n_cols)
{
    return exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, n_cols, tags_of(n_cols));
}

static plan_ref plus_one(plan_ref child, uint32_t n_cols)
{
    plan_ref items[2] = {0};
    for (uint32_t i = 0; i < n_cols; i++)
        items[i] = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 0, 0, 2, exec_test_col(&fixture, i),
                                  exec_test_int(&fixture, 1));
    struct plan_project project = {.items = exec_test_list(&fixture, n_cols, items)};
    return exec_test_node(&fixture, PLAN_OP_PROJECT, child, &project, sizeof project, n_cols, tags_of(n_cols));
}

static plan_ref below_four(plan_ref child)
{
    plan_ref pred = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, exec_test_col(&fixture, 0),
                                   exec_test_int(&fixture, 4));
    struct plan_filter filter = {.predicate = pred};
    return exec_test_node(&fixture, PLAN_OP_FILTER, child, &filter, sizeof filter, 1, int1);
}

static plan_ref fan_out(void)
{
    struct plan_set_op params = {.by_name = PLAN_UNION_BY_POSITION};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_UNION, int_arg(1), &params, sizeof params, 1, int1);
    if (node == 0 || plan_node_child_add(&fixture.arena, node, int_arg(1)) != CN_OK) return 0;
    return node;
}

static plan_ref loop_root(plan_ref input, plan_ref body, plan_ref until, plan_ref emit, plan_ref times, uint8_t flags,
                          uint32_t n_cols, const uint32_t *tags)
{
    struct plan_repeat params = {.until = until, .emit = emit, .times = times, .flags = flags};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_REPEAT, input, &params, sizeof params, n_cols, tags);
    if (node == 0 || plan_node_child_add(&fixture.arena, node, body) != CN_OK) return 0;
    return exec_test_result(&fixture, node, n_cols, tags);
}

static plan_ref at_least(int64_t n)
{
    return exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GE, 0, 0, 2, exec_test_col(&fixture, 0),
                          exec_test_int(&fixture, n));
}

static plan_ref above(int64_t n)
{
    return exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2, exec_test_col(&fixture, 0),
                          exec_test_int(&fixture, n));
}

static plan_ref always(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_TRUE});
}

static cn_status run_parked_turns(plan_ref root, uint32_t grant, char *out, size_t cap, uint32_t *parks)
{
    struct exec_stmt stmt;
    size_t len = 0;
    out[0] = 0;
    *parks = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, grant);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status == CN_PENDING) {
            mem_slab slab;
            status = exec_result_take(&stmt, &slab);
            if (status != CN_OK) break;
            exec_test_text(&fixture.ctx, slab.ptr, out, cap, &len);
            exec_batch_unref(fixture.ctx.lobs, slab.ptr);
            mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
            status = CN_OK;
        }
        if (status != CN_OK) continue;
        uint32_t before = tmp_test_slabs(&fixture.base);
        for (bool done = false; !done && status == CN_OK;) status = exec_stmt_park_step(&stmt, &done);
        if (tmp_test_slabs(&fixture.base) < before) (*parks)++;
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

static bool rows_are(plan_ref root, uint32_t grant, const char *want)
{
    static char text[TEXT];
    uint32_t batches = 0;
    cn_status status = exec_test_rows(&fixture, root, grant, text, sizeof text, &batches);
    bool same = status == CN_OK && strcmp(text, want) == 0;
    if (!same) printf("  status %d got %.200s\n  want %.200s\n", (int)status, text, want);
    return same;
}

static bool parked_rows_are(plan_ref root, uint32_t grant, const char *want, uint32_t *parks)
{
    static char text[TEXT];
    cn_status status = run_parked_turns(root, grant, text, sizeof text, parks);
    bool same = status == CN_OK && strcmp(text, want) == 0;
    if (!same) printf("  status %d got %.200s\n  want %.200s\n", (int)status, text, want);
    return same;
}

static void shapes(int *failed)
{
    static const int64_t v125[] = {1, 2, 5}, v12[] = {1, 2}, v1[] = {1}, v7[] = {7}, v05[] = {0, 2, 5};
    static const int64_t v12345[] = {1, 2, 3, 4, 5}, counted[] = {5, 0, 7, 0}, none[1] = {0};
    plan_ref times2 = exec_test_int(&fixture, 2), times3 = exec_test_int(&fixture, 3);
    /* a frontier of a few rows never reaches a temp stream */
    struct base_obs obs = {0};
    base_obs_now = &obs;
    bool small =
        rows_are(loop_root(values_of(3, 1, v125), plus_one(int_arg(1), 1), 0, 0, times3, 0, 1, int1), 40, "4;5;8;");
    base_obs_now = nullptr;
    CN_CHECK(small && obs.n[BASE_OBS_TEMP_WRITTEN] == 0);
    CN_CHECK(
        rows_are(loop_root(values_of(3, 1, v125), plus_one(int_arg(1), 1), 0, 0, times3, 0, 1, int1), 16, "4;5;8;"));
    CN_CHECK(
        rows_are(loop_root(values_of(3, 1, v125), plus_one(int_arg(1), 1), 0, 0, times3, 0, 1, int1), 40, "4;5;8;"));
    CN_CHECK(rows_are(loop_root(values_of(1, 1, v7), fan_out(), 0, 0, times3, 0, 1, int1), 16, "7;7;7;7;7;7;7;7;"));
    CN_CHECK(
        rows_are(loop_root(values_of(5, 1, v12345), plus_one(below_four(int_arg(1)), 1), 0, always(), 0, 0, 1, int1),
                 16, "2;3;4;3;4;4;"));
    CN_CHECK(rows_are(loop_root(values_of(3, 1, v05), plus_one(int_arg(1), 1), at_least(3), 0, 0, 0, 1, int1), 16,
                      "3;6;3;"));
    CN_CHECK(rows_are(
        loop_root(values_of(3, 1, v05), plus_one(int_arg(1), 1), at_least(3), 0, 0, PLAN_REPEAT_UNTIL_FIRST, 1, int1),
        16, "5;3;3;"));
    CN_CHECK(rows_are(loop_root(values_of(2, 1, v12), plus_one(int_arg(1), 1), 0, always(), times2, 0, 1, int1), 16,
                      "2;3;3;4;"));
    CN_CHECK(rows_are(
        loop_root(values_of(2, 1, v12), plus_one(int_arg(1), 1), 0, always(), times2, PLAN_REPEAT_EMIT_FIRST, 1, int1),
        16, "1;2;2;3;3;4;"));
    CN_CHECK(
        rows_are(loop_root(values_of(1, 1, v1), plus_one(int_arg(1), 1), 0, above(2), times3, 0, 1, int1), 16, "3;4;"));
    CN_CHECK(rows_are(loop_root(values_of(2, 2, counted), plus_one(int_arg(2), 2), 0, 0, times3, 0, 2, int2), 16,
                      "8,3;10,3;"));
    CN_CHECK(rows_are(loop_root(values_of(0, 1, none), plus_one(int_arg(1), 1), 0, 0, times3, 0, 1, int1), 16, ""));
    /* times before repeat: tested before each pass, so 0 runs none and 2 runs two */
    plan_ref times0 = exec_test_int(&fixture, 0);
    CN_CHECK(rows_are(
        loop_root(values_of(3, 1, v125), plus_one(int_arg(1), 1), 0, 0, times0, PLAN_REPEAT_TIMES_FIRST, 1, int1), 16,
        "1;2;5;"));
    CN_CHECK(rows_are(
        loop_root(values_of(2, 1, v12), plus_one(int_arg(1), 1), 0, 0, times2, PLAN_REPEAT_TIMES_FIRST, 1, int1), 16,
        "3;4;"));
}

static void big(int *failed)
{
    static int64_t first[MANY];
    static char want[TEXT];
    size_t len = 0;
    for (uint32_t i = 0; i < MANY; i++) first[i] = i;
    for (uint32_t copy = 0; copy < 4; copy++)
        for (uint32_t i = 0; i < MANY; i++) len += (size_t)snprintf(want + len, sizeof want - len, "%u;", i);
    plan_ref root = loop_root(values_of(MANY, 1, first), fan_out(), 0, 0, exec_test_int(&fixture, 2), 0, 1, int1);
    CN_CHECK(root != 0 && rows_are(root, 16, want));
    uint32_t parks = 0;
    CN_CHECK(root != 0 && parked_rows_are(root, 40, want, &parks));
    CN_CHECK(parks > 0);
}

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

static plan_ref identity_body(void)
{
    plan_ref arg = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, 1, out1);
    plan_ref col = exec_test_col(&fixture, 0);
    struct plan_project project = {.items = exec_test_list(&fixture, 1, &col)};
    return exec_test_node(&fixture, PLAN_OP_PROJECT, arg, &project, sizeof project, 1, out1);
}

static void large(int *failed)
{
    val_ref stored = {0};
    plan_ref lob = lob_const(&stored);
    CN_CHECK(lob != 0);
    if (*failed) return;
    plan_ref small = exec_test_str(&fixture, "abc");
    plan_ref input = exec_test_values(&fixture, 3, 1, (plan_ref[]){lob, small, lob}, out1);
    char want[64];
    snprintf(want, sizeof want, "?%u;abc;?%u;", FMT_TAG_LOB_REF, FMT_TAG_LOB_REF);
    plan_ref root = loop_root(input, identity_body(), 0, 0, exec_test_int(&fixture, 2), 0, 1, out1);
    CN_CHECK(root != 0 && rows_are(root, 40, want));
    uint32_t parks = 0;
    CN_CHECK(root != 0 && parked_rows_are(root, 16, want, &parks));
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)stored.u.raw);
}

static void repeat_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    uint32_t slabs = tmp_test_slabs(&fixture.base);
    shapes(failed);
    if (!*failed) big(failed);
    if (!*failed) large(failed);
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_repeat_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, repeat_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A Result over (value, bulk) rows: column 0 out, column 1 the times each row is given. */
static plan_ref bulk_root(uint32_t n_rows, const int64_t *v)
{
    struct plan_result p = {0};
    if (plan_list_append(&fixture.arena, &p.columns, 0) != CN_OK) return 0;
    if (plan_list_append(&fixture.arena, &p.bulk, 1) != CN_OK) return 0;
    return exec_test_node(&fixture, PLAN_OP_RESULT, values_of(n_rows, 2, v), &p, sizeof p, 1, int1);
}

static void bulk_rows_body(void *, uint32_t, int *failed)
{
    static const int64_t few[] = {7, 3, 8, 1, 9, 2}, long_run[] = {7, 100000, 8, 1}, huge[] = {5, INT64_MAX, 6, 1};
    static const int64_t none[] = {7, 0};
    static char text[1 << 18];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(rows_are(bulk_root(3, few), 16, "7;7;7;8;9;9;"));
    /* a bulk of many batches: every copy once, then the next row */
    CN_CHECK(exec_test_rows(&fixture, bulk_root(2, long_run), 16, text, sizeof text, &batches) == CN_OK);
    CN_CHECK(batches > 1 && strlen(text) == 200002 && strcmp(text + 199998, "7;8;") == 0);
    /* a bulk near 2^63 streams: the first batches come and the statement closes with the rest ungiven */
    struct exec_stmt stmt;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, bulk_root(2, huge), 16);
    size_t len = 0;
    for (batches = 0; batches < 3 && (status == CN_OK || status == CN_PENDING || status == CN_WAIT);) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        if (batches == 0) exec_test_text(&fixture.ctx, slab.ptr, text, sizeof text, &len);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
        batches++;
    }
    exec_stmt_close(&stmt);
    CN_CHECK(status == CN_OK && batches == 3 && strncmp(text, "5;5;5;", 6) == 0 && strstr(text, "6") == nullptr);
    CN_CHECK(exec_test_rows(&fixture, bulk_root(1, none), 16, text, sizeof text, &batches) == CN_ERR_INTERNAL);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_gremlin_bulk_rows)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, bulk_rows_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
