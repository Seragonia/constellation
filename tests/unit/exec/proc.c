#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint32_t { INT_TAGS = 1u << FMT_TAG_INTEGER, STR_TAGS = 1u << FMT_TAG_STRING, TEXT_CAP = 32768 };

static struct exec_test fixture;
static bool wait_once;
static uint32_t cleanups;
static uint8_t fake_txn;

static void seq_cleanup(struct exec_ctx *, uint8_t *)
{
    cleanups++;
}

/* seq(lo, hi, name) yields (i, name) for i from lo to hi, through as many calls as the output needs. hi below lo fails
 * after the first call. */
static cn_status seq_call(struct exec_ctx *ctx, const val_ref *args, uint32_t n, struct exec_proc_sink *sink)
{
    int64_t *next = (int64_t *)(void *)sink->state;
    int64_t *started = next + 1;
    if (n != 3 || args[0].tag != FMT_TAG_INTEGER || args[1].tag != FMT_TAG_INTEGER) return CN_ERR_INTERNAL;
    if (wait_once) {
        wait_once = false;
        return CN_WAIT;
    }
    if (!*started) *next = args[0].u.i, *started = 1;
    sink->cleanup = seq_cleanup;
    if (args[1].u.i < args[0].u.i) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
    for (; *next <= args[1].u.i; (*next)++) {
        const val_ref row[2] = {{.tag = FMT_TAG_INTEGER, .u.i = *next}, args[2]};
        CN_TRY(sink->row(sink, row, 2));
    }
    return CN_OK;
}

/* touch() yields nothing: it counts calls in the host object, and runs only in its own transaction on graph 3. */
static cn_status touch_call(struct exec_ctx *ctx, const val_ref *, uint32_t, struct exec_proc_sink *sink)
{
    if (sink->graph != 3) return CN_ERR_INTERNAL;
    if (!ctx->autocommit) return exec_error(ctx, CN_ERR_SEMANTIC, EXEC_DETAIL_PROCEDURE_FAILED, nullptr, 0);
    (*(uint32_t *)ctx->host)++;
    return CN_OK;
}

static const struct func_column seq_outputs[] = {{"i", 1, INT_TAGS}, {"name", 4, STR_TAGS}};

static uint32_t proc_register(const char *name, exec_proc_fn *call, uint16_t argc, uint16_t n_outputs, uint8_t effect,
                              uint8_t min_slabs)
{
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const uint32_t len = (uint32_t)strlen(name);
    struct func_entry entry = {.name = name,
                               .impl = (const void *)(uintptr_t)call,
                               .name_len = len,
                               .langs = 1u << 1,
                               .argc_min = argc,
                               .argc_max = argc,
                               .kind = FUNC_PROCEDURE_TABLE,
                               .side_effect = effect,
                               .min_slabs = min_slabs,
                               .outputs = seq_outputs,
                               .n_outputs = n_outputs};
    const struct func_entry *found = nullptr;
    if (exec_func_register(funcs, &entry) != CN_OK ||
        exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)name, len}, argc, &found) != CN_OK)
        return UINT32_MAX;
    return exec_func_id(funcs, found);
}

/* VALUES rows of (lo, hi)  CALL func(lo, hi, 'nm') YIELD i, name, or with no outputs CALL func(). */
static plan_ref call_plan(uint32_t func, uint32_t n_rows, const int64_t *bounds, bool yields)
{
    const uint32_t tags[] = {INT_TAGS, INT_TAGS, INT_TAGS, STR_TAGS};
    plan_ref cells[4] = {0};
    for (uint32_t i = 0; i < 2 * n_rows; i++) cells[i] = exec_test_int(&fixture, bounds[i]);
    plan_ref root = exec_test_values(&fixture, n_rows, 2, cells, tags);
    const plan_ref args[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1), exec_test_str(&fixture, "nm")};
    struct plan_procedure_call params = {.func = func, .graph = 3};
    if (yields) {
        params.args = exec_test_list(&fixture, 3, args);
        params.yields = exec_test_list(&fixture, 2, (plan_ref[]){2, 3});
    }
    uint32_t n_cols = yields ? 4 : 2;
    root = exec_test_node(&fixture, PLAN_OP_PROCEDURE_CALL, root, &params, sizeof params, n_cols, tags);
    return exec_test_result(&fixture, root, n_cols, tags);
}

static void proc_body(void *, uint32_t, int *failed)
{
    static char text[TEXT_CAP];
    static char want[TEXT_CAP];
    uint32_t batches = 0;
    uint32_t touched = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    uint32_t seq = proc_register("seq", seq_call, 3, 2, FUNC_FX_NONE, 0);
    uint32_t touch = proc_register("touch", touch_call, 0, 0, FUNC_FX_READS, 0);
    uint32_t mark = proc_register("mark", touch_call, 0, 0, FUNC_FX_WRITES, 0);
    CN_CHECK(seq != UINT32_MAX && touch != UINT32_MAX && mark != UINT32_MAX);
    /* 1,502 rows over three batches: the procedure is called again where the full batch stopped it. */
    wait_once = true;
    CN_CHECK(exec_test_rows(&fixture, call_plan(seq, 2, (const int64_t[]){1, 1500, 5, 6}, true), 40, text, sizeof text,
                            &batches) == CN_OK);
    size_t len = 0;
    for (int64_t i = 1; i <= 1500; i++)
        len += (size_t)snprintf(want + len, sizeof want - len, "1,1500,%lld,nm;", (long long)i);
    (void)snprintf(want + len, sizeof want - len, "5,6,5,nm;5,6,6,nm;");
    CN_CHECK(strcmp(text, want) == 0 && batches >= 2 && !wait_once && cleanups == 0);
    /* A failure inside a row cleans up what the procedure holds. */
    CN_CHECK(exec_test_rows(&fixture, call_plan(seq, 1, (const int64_t[]){2, 1}, true), 40, text, sizeof text,
                            &batches) == CN_ERR_ARGUMENT);
    CN_CHECK(cleanups == 1);
    /* No outputs: each input row passes once, and the host object and the autocommit flag reach the procedure. */
    fixture.ctx.host = &touched;
    fixture.ctx.autocommit = 1;
    CN_CHECK(exec_test_rows(&fixture, call_plan(touch, 2, (const int64_t[]){1, 2, 3, 4}, false), 40, text, sizeof text,
                            &batches) == CN_OK);
    CN_CHECK(strcmp(text, "1,2;3,4;") == 0 && touched == 2);
    fixture.ctx.autocommit = 0;
    CN_CHECK(exec_test_rows(&fixture, call_plan(touch, 1, (const int64_t[]){1, 2}, false), 40, text, sizeof text,
                            &batches) == CN_ERR_SEMANTIC);
    CN_CHECK(touched == 2);
    /* A procedure that declares writes opens store's statement state, as a write operator does. A reading one does
     * not. */
    sd_reset();
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    fixture.ctx.autocommit = 1;
    CN_CHECK(exec_test_rows(&fixture, call_plan(touch, 1, (const int64_t[]){1, 2}, false), 40, text, sizeof text,
                            &batches) == CN_OK);
    CN_CHECK(store_dbl.stmt_opens == 0);
    CN_CHECK(exec_test_rows(&fixture, call_plan(mark, 1, (const int64_t[]){1, 2}, false), 40, text, sizeof text,
                            &batches) == CN_OK);
    CN_CHECK(store_dbl.stmt_opens == 1 && touched == 4);
    fixture.ctx.txn = nullptr;
    fixture.ctx.autocommit = 0;
    fixture.ctx.host = nullptr;
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_procedure_call)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, proc_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* VALUES (lo, hi)  CALL func(lo, hi, 'nm')  CALL func(lo, hi, 'nm'). */
static plan_ref twice_plan(uint32_t func, int64_t low, int64_t high)
{
    const uint32_t tags[] = {INT_TAGS, INT_TAGS, INT_TAGS, STR_TAGS, INT_TAGS, STR_TAGS};
    plan_ref root = exec_test_values(&fixture, 1, 2,
                                     (plan_ref[]){exec_test_int(&fixture, low), exec_test_int(&fixture, high)}, tags);
    for (uint32_t col = 2; col < 6; col += 2) {
        const plan_ref args[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1), exec_test_str(&fixture, "nm")};
        const struct plan_procedure_call params = {.func = func,
                                                   .graph = 3,
                                                   .args = exec_test_list(&fixture, 3, args),
                                                   .yields = exec_test_list(&fixture, 2, (plan_ref[]){col, col + 1})};
        root = exec_test_node(&fixture, PLAN_OP_PROCEDURE_CALL, root, &params, sizeof params, col + 2, tags);
    }
    return exec_test_result(&fixture, root, 6, tags);
}

/* Two calls that need all a stage has at the smallest grant take a stage each, the next one starting once the first is
 * at its end, and one stage where the grant holds both; the rows are the same. */
static void proc_slabs_body(void *, uint32_t, int *failed)
{
    static char small[TEXT_CAP], large[TEXT_CAP];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(proc_register("over", seq_call, 3, 2, FUNC_FX_NONE, EXEC_OP_MIN_MAX + 1) == UINT32_MAX);
    const uint32_t wide = proc_register("wide", seq_call, 3, 2, FUNC_FX_NONE, EXEC_OP_MIN_MAX);
    CN_CHECK(wide != UINT32_MAX);
    const plan_ref root = twice_plan(wide, 1, 30);
    struct exec_chain chain;
    CN_CHECK(exec_chain_plan(&fixture.arena, fixture.ctx.funcs, root, MEM_STATEMENT_MIN_SLABS, &chain) == CN_OK);
    CN_CHECK(chain.n_stages == 4 && chain.whole[1] == 0 && chain.whole[2] == 1 && chain.whole[3] == 1);
    CN_CHECK(exec_chain_plan(&fixture.arena, fixture.ctx.funcs, root, 40, &chain) == CN_OK && chain.n_stages == 1);
    CN_CHECK(exec_chain_plan(&fixture.arena, nullptr, root, MEM_STATEMENT_MIN_SLABS, &chain) == CN_OK &&
             chain.n_stages == 2);
    cleanups = 0;
    CN_CHECK(exec_test_rows(&fixture, root, MEM_STATEMENT_MIN_SLABS, small, sizeof small, &batches) == CN_OK);
    CN_CHECK(exec_test_rows(&fixture, root, 40, large, sizeof large, &batches) == CN_OK);
    CN_CHECK(strncmp(small, "1,30,1,nm,1,nm;1,30,1,nm,2,nm;", 30) == 0 && strcmp(small, large) == 0 && cleanups == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_procedure_slabs)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, proc_slabs_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* term_id(x): the id of x in graph 0's dictionary, interned when missing. */
static cn_status term_id(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint64_t id = 0;
    CN_TRY(exec_eval_term_id(ctx, 0, &args[0], &id));
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)id};
    return CN_OK;
}

static plan_ref term_plan(void)
{
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const struct func_entry row = {.name = "term_id",
                                   .impl = (const void *)(uintptr_t)term_id,
                                   .name_len = 7,
                                   .langs = 1u << 1,
                                   .argc_min = 1,
                                   .argc_max = 1,
                                   .kind = FUNC_SCALAR};
    const struct func_entry *found = nullptr;
    if (exec_func_register(funcs, &row) != CN_OK ||
        exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"term_id", 7}, 1, &found) != CN_OK || found == nullptr)
        return 0;
    const plan_ref call =
        exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(funcs, found), 0, 1, exec_test_col(&fixture, 0));
    const uint32_t str_tags[] = {STR_TAGS}, int_tags[] = {INT_TAGS};
    plan_ref root = exec_test_values(
        &fixture, 3, 1,
        (plan_ref[]){exec_test_str(&fixture, "x"), exec_test_str(&fixture, "y"), exec_test_str(&fixture, "x")},
        str_tags);
    struct plan_project project = {.items = exec_test_list(&fixture, 1, &call)};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 1, int_tags);
    return exec_test_result(&fixture, root, 1, int_tags);
}

static void term_body(void *, uint32_t, int *failed)
{
    char text[64];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const plan_ref root = term_plan();
    CN_CHECK(root != 0);
    /* A read-only statement interns "y", waiting once, and opens store's statement state once. "x" is known. */
    for (uint32_t wait = 0; wait < 2; wait++) {
        sd_reset();
        sd_term_add(FMT_TAG_STRING, "x");
        store_dbl.wait = wait == 1;
        fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
        CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
        CN_CHECK(strcmp(text, "1;2;1;") == 0 && store_dbl.n_terms == 2 && store_dbl.stmt_opens == 1);
        CN_CHECK(store_dbl.waits == wait);
    }
    fixture.ctx.txn = nullptr;
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_ERR_INTERNAL);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_eval_term_id)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, term_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
