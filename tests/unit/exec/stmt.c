#include "cn_test.h"
#include "exec_test.h"

#include <stdlib.h>

enum : uint32_t { ROWS = 300, SKIP = 2, TAKE = 40 };

static struct exec_test fixture;
static const uint32_t row_tags[] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_STRING, 1u << FMT_TAG_INTEGER};

static plan_ref two(uint8_t kind, uint8_t oper, plan_ref lhs, plan_ref rhs)
{
    return exec_test_expr(&fixture, kind, oper, 0, 0, 2, lhs, rhs);
}

static void label_of(uint32_t idx, char *out)
{
    snprintf(out, 8, "s%u", idx % 7);
}

/* VALUES (i, 's' + i % 7) WHERE i % 3 <> 0 RETURN i, s, i * 2 ORDER BY s DESC, i SKIP 2 LIMIT 40 */
static plan_ref plan(void)
{
    static plan_ref cells[2 * ROWS];
    for (uint32_t i = 0; i < ROWS; i++) {
        char str[8];
        label_of(i, str);
        cells[(size_t)2 * i] = exec_test_int(&fixture, i);
        cells[2 * i + 1] = exec_test_str(&fixture, str);
    }
    plan_ref root = exec_test_values(&fixture, ROWS, 2, cells, row_tags);
    struct plan_filter filter = {
        .predicate = two(PLAN_EXPR_COMPARE, PLAN_CMP_NE,
                         two(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, exec_test_col(&fixture, 0), exec_test_int(&fixture, 3)),
                         exec_test_int(&fixture, 0))};
    root = exec_test_node(&fixture, PLAN_OP_FILTER, root, &filter, sizeof filter, 2, row_tags);
    plan_ref doubled = two(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, exec_test_col(&fixture, 0), exec_test_int(&fixture, 2));
    struct plan_project project = {.items = exec_test_list(&fixture, 1, &doubled), .keep_input = 1};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 3, row_tags);
    struct plan_sort_key keys[] = {{.expr = exec_test_col(&fixture, 1), .descending = 1},
                                   {.expr = exec_test_col(&fixture, 0)}};
    const plan_ref key_refs[] = {exec_test_object(&fixture, &keys[0], sizeof keys[0]),
                                 exec_test_object(&fixture, &keys[1], sizeof keys[1])};
    struct plan_sort sort = {.keys = exec_test_list(&fixture, 2, key_refs)};
    root = exec_test_node(&fixture, PLAN_OP_SORT, root, &sort, sizeof sort, 3, row_tags);
    struct plan_limit limit = {.skip = exec_test_int(&fixture, SKIP), .limit = exec_test_int(&fixture, TAKE)};
    root = exec_test_node(&fixture, PLAN_OP_LIMIT, root, &limit, sizeof limit, 3, row_tags);
    return exec_test_result(&fixture, root, 3, row_tags);
}

static int by_label_desc(const void *lhs, const void *rhs)
{
    uint32_t num = *(const uint32_t *)lhs, other = *(const uint32_t *)rhs;
    if (num % 7 != other % 7) return num % 7 > other % 7 ? -1 : 1;
    return (num > other) - (num < other);
}

static void expected(char *out, size_t cap)
{
    static uint32_t kept[ROWS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < ROWS; i++)
        if (i % 3 != 0) kept[n++] = i;
    qsort(kept, n, sizeof *kept, by_label_desc);
    size_t len = 0;
    out[0] = 0;
    for (uint32_t k = SKIP; k < n && k < SKIP + TAKE; k++) {
        char str[8];
        label_of(kept[k], str);
        len += (size_t)snprintf(out + len, cap - len, "%u,%s,%u;", kept[k], str, 2 * kept[k]);
    }
}

static void stage_plan_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    plan_ref root = plan();
    struct exec_chain chain;
    CN_CHECK(exec_chain_plan(&fixture.arena, nullptr, root, 40, &chain) == CN_OK && chain.n_ops == 6 &&
             chain.n_stages == 1);
    /* At 16 slabs, 11 run operators: Values, Filter, Project | Sort | Limit, Result. */
    CN_CHECK(exec_chain_plan(&fixture.arena, nullptr, root, 16, &chain) == CN_OK && chain.n_stages == 3);
    const uint8_t stages[] = {0, 0, 0, 1, 2, 2};
    CN_CHECK(memcmp(chain.stage, stages, sizeof stages) == 0);
    CN_CHECK(chain.whole[1] == 1 && chain.whole[2] == 0); /* Sort cannot park during its input; Limit can */
    plan_ref list = 0;
    CN_CHECK(exec_stage_plan(&fixture.arena, nullptr, root, 16, &list) == CN_OK);
    const uint64_t preorder[] = {2, 2, 1, 0, 0, 0}; /* Result first */
    for (uint32_t i = 0; i < 6; i++) {
        plan_ref stage = 0;
        CN_CHECK(plan_list_get(&fixture.arena, list, i, &stage) == CN_OK && stage == preorder[i]);
    }
    CN_CHECK(exec_chain_plan(&fixture.arena, nullptr, root, 10, &chain) == CN_ERR_MEMORY_LIMIT);
    /* An Eager cuts a whole stage at any grant and is no operator. On top of a chain it cuts nothing. */
    plan_ref eager = exec_test_node(
        &fixture, PLAN_OP_EAGER,
        exec_test_values(&fixture, 1, 2, (plan_ref[]){exec_test_int(&fixture, 1), exec_test_str(&fixture, "a")},
                         row_tags),
        nullptr, 0, 2, row_tags);
    CN_CHECK(exec_chain_plan(&fixture.arena, nullptr, eager, 40, &chain) == CN_OK && chain.n_ops == 1 &&
             chain.n_stages == 1);
    root = exec_test_result(&fixture, eager, 2, row_tags);
    CN_CHECK(exec_chain_plan(&fixture.arena, nullptr, root, 40, &chain) == CN_OK && chain.n_ops == 2 &&
             chain.n_stages == 2);
    CN_CHECK(chain.whole[1] == 1 && chain.eager[1] == 1 && chain.eager[0] == 0);
    CN_CHECK(exec_test_close(&fixture));
}

/* Every operator fits a stage of its own at the smallest grant. */
CN_TEST(u_exec_op_slabs)
{
    for (uint16_t op = 1; op < PLAN_OP_COUNT; op++) {
        const struct exec_op_decl *decl = exec_op_decl_get(op);
        CN_CHECK(decl != nullptr && decl->min_slabs <= EXEC_OP_MIN_MAX && decl->min_slabs <= decl->want_slabs);
    }
}

CN_TEST(u_exec_stage_plan)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, stage_plan_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static plan_ref lob_const(val_ref *stored)
{
    static uint8_t text[1500];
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

/* Keeps the rows outside 1,024 to 2,047 (the middle batch of 2,500 integers goes whole) that the predicate allows. */
static plan_ref band(void)
{
    plan_ref below = two(PLAN_EXPR_COMPARE, PLAN_CMP_LT, exec_test_col(&fixture, 0), exec_test_int(&fixture, 1024));
    plan_ref above = two(PLAN_EXPR_COMPARE, PLAN_CMP_GE, exec_test_col(&fixture, 0), exec_test_int(&fixture, 2048));
    return exec_test_expr(&fixture, PLAN_EXPR_OR, 0, 0, 0, 2, below, above);
}

static plan_ref even(void)
{
    plan_ref mod = two(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, exec_test_col(&fixture, 0), exec_test_int(&fixture, 2));
    return two(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, mod, exec_test_int(&fixture, 0));
}

static bool band_drops(uint32_t i)
{
    return i >= 1024 && i < 2048;
}

/* Filters that are not the last operator of their stage pass their batches on as selections: a Filter of the band and
 * one of the even numbers, then a band Filter under a Project. Every 500th row holds a large string (a temp large
 * value), dropped in some rows and kept in others. */
static void filter_chain(int *failed)
{
    enum : uint32_t { FILTER_ROWS = 2500, LOB_EVERY = 500 };
    static plan_ref cells[2 * FILTER_ROWS];
    static char want[1 << 16];
    static char got[1 << 16];
    const uint32_t tags[2] = {1u << FMT_TAG_INTEGER, PLAN_TYPE_ANY_TAGS};
    val_ref stored = {0};
    plan_ref lob = lob_const(&stored);
    CN_CHECK(lob != 0);
    if (*failed) return;
    plan_ref small = exec_test_str(&fixture, "s");
    for (uint32_t i = 0; i < FILTER_ROWS; i++) {
        cells[2 * i] = exec_test_int(&fixture, i);
        cells[2 * i + 1] = i % LOB_EVERY == 0 ? lob : small;
    }
    uint32_t batches = 0;
    size_t len = 0;
    plan_ref root = exec_test_values(&fixture, FILTER_ROWS, 2, cells, tags);
    struct plan_filter drop = {.predicate = band()};
    root = exec_test_node(&fixture, PLAN_OP_FILTER, root, &drop, sizeof drop, 2, tags);
    struct plan_filter keep = {.predicate = even()};
    root = exec_test_node(&fixture, PLAN_OP_FILTER, root, &keep, sizeof keep, 2, tags);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 2, tags), 40, got, sizeof got, &batches) ==
             CN_OK);
    for (uint32_t i = 0; i < FILTER_ROWS; i++) {
        if (band_drops(i) || i % 2 != 0) continue;
        if (i % LOB_EVERY == 0)
            len += (size_t)snprintf(want + len, sizeof want - len, "%u,?%u;", i, FMT_TAG_LOB_REF);
        else
            len += (size_t)snprintf(want + len, sizeof want - len, "%u,s;", i);
    }
    CN_CHECK(strcmp(got, want) == 0 && len > 0);
    const uint32_t one[1] = {1u << FMT_TAG_INTEGER};
    root = exec_test_values(&fixture, FILTER_ROWS, 2, cells, tags);
    struct plan_filter drop_again = {.predicate = band()};
    root = exec_test_node(&fixture, PLAN_OP_FILTER, root, &drop_again, sizeof drop_again, 2, tags);
    plan_ref plus = two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, exec_test_col(&fixture, 0), exec_test_int(&fixture, 1));
    struct plan_project project = {.items = exec_test_list(&fixture, 1, &plus)};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 1, one);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 1, one), 40, got, sizeof got, &batches) ==
             CN_OK);
    len = 0;
    for (uint32_t i = 0; i < FILTER_ROWS; i++)
        if (!band_drops(i)) len += (size_t)snprintf(want + len, sizeof want - len, "%u;", i + 1);
    CN_CHECK(strcmp(got, want) == 0);
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)stored.u.raw);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
}

/* The same rows at the minimum grant, where every cut spools, as in one stage. Every slab and extent comes back. */
static void stage_min_body(void *, uint32_t, int *failed)
{
    static char want[4096], small[4096], large[4096];
    uint32_t small_batches = 0;
    uint32_t large_batches = 0;
    expected(want, sizeof want);
    uint32_t slabs = tmp_test_slabs(&fixture.base);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    plan_ref root = plan();
    CN_CHECK(exec_test_rows(&fixture, root, 16, small, sizeof small, &small_batches) == CN_OK);
    CN_CHECK(exec_test_rows(&fixture, root, 40, large, sizeof large, &large_batches) == CN_OK);
    CN_CHECK(strcmp(small, want) == 0 && strcmp(large, want) == 0);
    CN_CHECK(small_batches == large_batches && small_batches > 0);
    filter_chain(failed);
    CN_CHECK(exec_test_close(&fixture));
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
}

CN_TEST(u_exec_stage_min)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, stage_min_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* An operator whose push yields: CN_PENDING three times per batch without output, then it passes the batch on. */
static uint32_t yields;

static cn_status yield_open(exec_op *, struct exec_ctx *)
{
    return CN_OK;
}

static cn_status yield_push(exec_op *oper, struct exec_batch *input)
{
    if (oper->phase < 3) {
        oper->phase++;
        yields++;
        return CN_PENDING;
    }
    struct exec_batch *out = exec_out(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (uint32_t idx = 0; idx < exec_live_count(input); idx++) {
        CN_TRY(exec_batch_row_begin(out));
        CN_TRY(exec_copy_cells(ctx, input, exec_live_row(input, idx), out, 0));
        if (exec_batch_row_end(ctx, out) != CN_OK) return CN_ERR_INTERNAL;
    }
    oper->phase = 0;
    return exec_emit(oper) == CN_PENDING ? CN_OK : CN_ERR_INTERNAL;
}

static const exec_vtab yield_vtab = {yield_open, yield_push, nullptr, exec_no_park, exec_no_park, exec_no_close};

static void push_yield_body(void *, uint32_t, int *failed)
{
    static char got[4096];
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const struct exec_op_decl decl = {.min_slabs = 1, .want_slabs = 1, .flags = EXEC_OP_KEEPS_ORDER};
    CN_CHECK(exec_op_register(PLAN_OP_SIDE_EFFECT, &yield_vtab, &decl) == CN_OK);
    plan_ref cells[6];
    for (uint32_t i = 0; i < 6; i++) cells[i] = exec_test_int(&fixture, i);
    plan_ref root = exec_test_values(&fixture, 6, 1, cells, row_tags);
    root = exec_test_node(&fixture, PLAN_OP_SIDE_EFFECT, root, nullptr, 0, 1, row_tags);
    root = exec_test_result(&fixture, root, 1, row_tags);
    struct exec_stmt stmt;
    uint32_t turns = 0;
    size_t len = 0;
    yields = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, 16);
    while (status == CN_OK || status == CN_PENDING) {
        status = exec_stmt_turn(&stmt);
        turns++;
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        exec_test_text(&fixture.ctx, slab.ptr, got, sizeof got, &len);
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    CN_CHECK(status == CN_EOF && strcmp(got, "0;1;2;3;4;5;") == 0);
    CN_CHECK(yields == 3 && turns >= 4); /* each yield ended its turn */
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_push_yield)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, push_yield_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static struct {
    struct exec_stmt stmt;
    struct sch_owner *owner;
    _Atomic uint32_t gate, system;
    unsigned waits, wakes, rows;
    cn_status result;
    bool started;
} blocked;

static enum sch_turn_result wake_step(void *state, struct sch_wait_desc *, cn_status *status)
{
    _Atomic uint32_t *word = state;
    blocked.wakes++;
    atomic_store(word, 1);
    sch_wake(fixture.ctx.sch, word);
    *status = CN_OK;
    return SCH_DONE;
}

static cn_status blocked_create(struct sch_wait_desc *wait)
{
    for (unsigned i = 0; i < 2; i++) {
        _Atomic uint32_t *word = i == 0 ? &blocked.gate : &blocked.system;
        if (atomic_load(word) == 0) {
            struct sch_task *task = nullptr;
            CN_TRY(sch_task_spawn(fixture.ctx.sch, blocked.owner, SCH_CLASS_TREE_MAINTENANCE, wake_step, word, &task));
            sch_wait_arm(wait, word, 0);
            return CN_WAIT;
        }
    }
    return CN_OK;
}

static cn_status blocked_open(void)
{
    sd_reset();
    store_dbl.before_create = blocked_create;
    CN_TRY(exec_test_open(&fixture));
    fixture.ctx.txn = (struct txn *)(void *)&blocked;
    const uint32_t tags[] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_NODE};
    plan_ref cell = exec_test_int(&fixture, 7);
    plan_ref root = exec_test_values(&fixture, 1, 1, &cell, tags);
    struct plan_create_item create = {.element = PLAN_ELEMENT_NODE, .out_col = 1};
    plan_ref item = exec_test_object(&fixture, &create, sizeof create);
    struct plan_writes writes = {.items = exec_test_list(&fixture, 1, &item), .graph = 3};
    root = exec_test_node(&fixture, PLAN_OP_CREATE, root, &writes, sizeof writes, 2, tags);
    root = exec_test_result(&fixture, root, 2, tags);
    return exec_stmt_open(&blocked.stmt, &fixture.ctx, root, 40);
}

static enum sch_turn_result blocked_turn(void *, struct sch_wait_desc *wait, cn_status *status)
{
    fixture.ctx.wait = wait;
    cn_status rc = blocked.started ? CN_OK : blocked_open();
    blocked.started = true;
    if (rc == CN_OK) rc = exec_stmt_turn(&blocked.stmt);
    if (rc == CN_WAIT) {
        if (wait->word == (blocked.waits == 0 ? &blocked.gate : &blocked.system) && wait->value == 0 &&
            blocked.wakes == blocked.waits && blocked.waits < 2) {
            blocked.waits++;
            return SCH_WAIT;
        }
        rc = CN_ERR_INTERNAL;
    }
    if (rc == CN_PENDING) {
        mem_slab slab;
        rc = exec_result_take(&blocked.stmt, &slab);
        if (rc == CN_OK) {
            struct exec_batch *batch = slab.ptr;
            blocked.rows += batch->rows;
            exec_batch_unref(fixture.ctx.lobs, batch);
            mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
        }
    }
    if (rc == CN_OK) return SCH_AGAIN;
    exec_stmt_close(&blocked.stmt);
    *status = blocked.result = exec_test_close(&fixture) ? rc : CN_ERR_INTERNAL;
    return SCH_DONE;
}

CN_TEST(u_exec_wait_descriptor)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    memset(&blocked, 0, sizeof blocked);
    struct sch_task *task = nullptr;
    CN_CHECK(sch_owner_open(fixture.ctx.sch, SCH_TICKETS_DEFAULT, nullptr, &blocked.owner) == CN_OK);
    CN_CHECK(sch_task_spawn(fixture.ctx.sch, blocked.owner, SCH_CLASS_STATEMENT, blocked_turn, nullptr, &task) ==
             CN_OK);
    sch_owner_close(fixture.ctx.sch, blocked.owner);
    exec_test_stop(&fixture);
    store_dbl.before_create = nullptr;
    CN_CHECK(store_dbl.n_nodes == 1);
    CN_CHECK(blocked.result == CN_EOF && blocked.rows == 1 && blocked.waits == 2 && blocked.wakes == 2);
}

static unsigned opens, pushes, finishes;

static cn_status retry_open(exec_op *, struct exec_ctx *)
{
    return opens++ == 0 ? CN_ERR_NO_FRAME : CN_OK;
}

static cn_status retry_push(exec_op *oper, struct exec_batch *input)
{
    if (opens != 2) return CN_ERR_INTERNAL;
    if (pushes++ == 0) return CN_ERR_NO_FRAME;
    if (!exec_pass_ok(oper, input)) return CN_ERR_INTERNAL;
    exec_pass(oper);
    return CN_OK;
}

static cn_status retry_finish(exec_op *)
{
    return finishes++ == 0 ? CN_ERR_NO_FRAME : CN_EOF;
}

static void retry_body(void *, uint32_t, int *failed)
{
    static const exec_vtab vt = {retry_open, retry_push, retry_finish, exec_no_park, exec_no_park, exec_no_close};
    const struct exec_op_decl decl = {.min_slabs = 1, .want_slabs = 1, .flags = EXEC_OP_KEEPS_ORDER};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(exec_op_register(PLAN_OP_SIDE_EFFECT, &vt, &decl) == CN_OK);
    plan_ref cell = exec_test_int(&fixture, 7);
    plan_ref root = exec_test_values(&fixture, 1, 1, &cell, row_tags);
    root = exec_test_node(&fixture, PLAN_OP_EAGER, root, nullptr, 0, 1, row_tags);
    root = exec_test_node(&fixture, PLAN_OP_SIDE_EFFECT, root, nullptr, 0, 1, row_tags);
    root = exec_test_result(&fixture, root, 1, row_tags);
    char got[32];
    uint32_t batches = 0;
    opens = pushes = finishes = 0;
    CN_CHECK(exec_test_rows(&fixture, root, 16, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "7;") == 0 && batches == 1 && opens == 2 && pushes == 2 && finishes == 2);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_no_frame_retry)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, retry_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Rows without columns: the one row of an Argument with no caller, and 1,500 from a Values, through a Sort, a Limit and
 * the stage cuts of the minimum grant. A Project gives each its only column. */
static void empty_row_body(void *, uint32_t, int *failed)
{
    static char got[1u << 14], want[1u << 14];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    plan_ref seven = exec_test_int(&fixture, 7);
    struct plan_project project = {.items = exec_test_list(&fixture, 1, &seven), .keep_input = 1};
    plan_ref root = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, 0, nullptr);
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 1, row_tags);
    root = exec_test_result(&fixture, root, 1, row_tags);
    for (uint32_t grant = 16; grant <= 40; grant += 24)
        CN_CHECK(exec_test_rows(&fixture, root, grant, got, sizeof got, &batches) == CN_OK && strcmp(got, "7;") == 0);
    root = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, 0, nullptr);
    root = exec_test_result(&fixture, root, 0, nullptr);
    CN_CHECK(exec_test_rows(&fixture, root, 16, got, sizeof got, &batches) == CN_OK && batches == 0 &&
             got[0] == 0); /* a Result without columns gives no row */

    enum : uint32_t { EMPTY_ROWS = 1500, KEPT = 1100 };
    struct plan_values values = {.n_rows = EMPTY_ROWS};
    for (uint32_t i = 0; i < EMPTY_ROWS; i++) CN_CHECK(plan_list_append(&fixture.arena, &values.rows, 0) == CN_OK);
    root = exec_test_node(&fixture, PLAN_OP_VALUES, 0, &values, sizeof values, 0, nullptr);
    struct plan_sort_key key = {.expr = seven};
    plan_ref key_ref = exec_test_object(&fixture, &key, sizeof key);
    struct plan_sort sort = {.keys = exec_test_list(&fixture, 1, &key_ref)};
    root = exec_test_node(&fixture, PLAN_OP_SORT, root, &sort, sizeof sort, 0, nullptr);
    struct plan_limit limit = {.limit = exec_test_int(&fixture, KEPT)};
    root = exec_test_node(&fixture, PLAN_OP_LIMIT, root, &limit, sizeof limit, 0, nullptr);
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 1, row_tags);
    root = exec_test_result(&fixture, root, 1, row_tags);
    size_t len = 0;
    for (uint32_t i = 0; i < KEPT; i++) len += (size_t)snprintf(want + len, sizeof want - len, "7;");
    for (uint32_t grant = 16; grant <= 40; grant += 24)
        CN_CHECK(exec_test_rows(&fixture, root, grant, got, sizeof got, &batches) == CN_OK && strcmp(got, want) == 0);

    const plan_ref cells[] = {exec_test_int(&fixture, 3), seven, exec_test_int(&fixture, 2),
                              exec_test_int(&fixture, 3)};
    root = exec_test_values(&fixture, 4, 1, cells, row_tags);
    key.expr = exec_test_col(&fixture, 0);
    key_ref = exec_test_object(&fixture, &key, sizeof key);
    sort.keys = exec_test_list(&fixture, 1, &key_ref);
    root = exec_test_node(&fixture, PLAN_OP_SORT, root, &sort, sizeof sort, 1, row_tags);
    limit.skip = limit.limit = exec_test_int(&fixture, 1);
    root = exec_test_node(&fixture, PLAN_OP_LIMIT, root, &limit, sizeof limit, 1, row_tags);
    root = exec_test_result(&fixture, root, 1, row_tags);
    CN_CHECK(exec_test_rows(&fixture, root, 16, got, sizeof got, &batches) == CN_OK && strcmp(got, "3;") == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_empty_row)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, empty_row_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A chain of 300 operators, Filter and Sort in turn over Values: past EXEC_CHAIN_MAX operators and EXEC_STAGES_MAX
 * stages, so the top part reads the rest through a feed that cuts it again. */
static void long_chain_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { PAIRS = 150 };
    static char got[1u << 14], want[1u << 14];
    static plan_ref cells[2 * ROWS];
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    for (uint32_t i = 0; i < ROWS; i++) {
        char str[8];
        label_of(i, str);
        cells[(size_t)2 * i] = exec_test_int(&fixture, i);
        cells[2 * i + 1] = exec_test_str(&fixture, str);
    }
    plan_ref root = exec_test_values(&fixture, ROWS, 2, cells, row_tags);
    for (uint32_t k = 0; k < PAIRS; k++) {
        struct plan_filter filter = {.predicate = two(PLAN_EXPR_COMPARE, PLAN_CMP_NE,
                                                      two(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, exec_test_col(&fixture, 0),
                                                          exec_test_int(&fixture, 3)),
                                                      exec_test_int(&fixture, 0))};
        root = exec_test_node(&fixture, PLAN_OP_FILTER, root, &filter, sizeof filter, 2, row_tags);
        struct plan_sort_key key = {.expr = exec_test_col(&fixture, 0), .descending = (uint8_t)(k % 2 == 0)};
        plan_ref key_ref = exec_test_object(&fixture, &key, sizeof key);
        struct plan_sort sort = {.keys = exec_test_list(&fixture, 1, &key_ref)};
        root = exec_test_node(&fixture, PLAN_OP_SORT, root, &sort, sizeof sort, 2, row_tags);
    }
    root = exec_test_result(&fixture, root, 2, row_tags);
    struct exec_chain chain;
    CN_CHECK(exec_chain_plan(&fixture.arena, nullptr, root, 40, &chain) == CN_OK && chain.feed == 1 &&
             chain.n_ops <= EXEC_CHAIN_MAX && chain.n_stages <= EXEC_STAGES_MAX);
    size_t len = 0;
    for (uint32_t i = 0; i < ROWS; i++) {
        char str[8];
        label_of(i, str);
        if (i % 3 != 0) len += (size_t)snprintf(want + len, sizeof want - len, "%u,%s;", i, str);
    }
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_long_chain)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, long_chain_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
