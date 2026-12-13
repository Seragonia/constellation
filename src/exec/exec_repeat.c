#include "exec_internal.h"

enum : uint32_t { SLAB_READ, SLAB_WRITE, N_SLABS };
enum : uint32_t { SPOOL_FRONT, SPOOL_BODY, N_SPOOLS };
enum : uint8_t { PH_START, PH_CALLED, PH_READ };

struct repeat_state {
    struct exec_spool spools[N_SPOOLS];
    uint8_t spool_open[N_SPOOLS];
    mem_slab slabs[N_SLABS];
    struct exec_cursor cur;
    struct exec_expr until, emit, times;
    /* every row of the frontier has completed this many iterations, so the loop counter is one number for all */
    uint64_t loops;
    uint32_t in_at;
    uint32_t n_cols;
    uint8_t has_until, has_emit, has_times, until_first, emit_first, times_first;
    uint8_t phase, calling, parked;
    uint8_t first_result;
    struct exec_col_def defs[EXEC_COLS_MAX];
};
static_assert(sizeof(struct repeat_state) <= MEM_SLAB_BYTES);

struct repeat_priv {
    mem_slab state;
};

static struct repeat_state *repeat_of(exec_op *oper)
{
    return ((struct repeat_priv *)(void *)oper->priv)->state.ptr;
}

static struct exec_batch *slab_batch(const struct repeat_state *state, uint32_t idx)
{
    return state->slabs[idx].ptr;
}

static cn_status slabs_take(exec_op *oper)
{
    struct repeat_state *state = repeat_of(oper);
    for (uint32_t i = 0; i < N_SLABS; i++) CN_TRY(exec_op_slab(oper, &state->slabs[i]));
    state->cur.batch = slab_batch(state, SLAB_READ);
    return exec_batch_init(slab_batch(state, SLAB_WRITE), state->defs, state->n_cols, 0, 0);
}

static void spool_drop(struct repeat_state *state, uint32_t idx)
{
    if (state->spool_open[idx]) exec_spool_close(&state->spools[idx]);
    state->spool_open[idx] = 0;
}

static cn_status spool_start(exec_op *oper, uint32_t idx)
{
    struct repeat_state *state = repeat_of(oper);
    spool_drop(state, idx);
    CN_TRY(exec_spool_open(&state->spools[idx], exec_op_ctx(oper), TMP_REWINDABLE));
    // A frontier of a few rows stays in a slab: a round then opens no temp stream.
    exec_spool_hold(&state->spools[idx]);
    state->spool_open[idx] = 1;
    return CN_OK;
}

static cn_status flush_write(exec_op *oper)
{
    struct repeat_state *state = repeat_of(oper);
    struct exec_batch *wb = slab_batch(state, SLAB_WRITE);
    if (wb->rows == 0) return CN_OK;
    if (!state->spool_open[SPOOL_FRONT]) CN_TRY(spool_start(oper, SPOOL_FRONT));
    CN_TRY(exec_spool_write(&state->spools[SPOOL_FRONT], wb));
    exec_batch_clear(wb);
    return CN_OK;
}

static cn_status next_row(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *wb = slab_batch(repeat_of(oper), SLAB_WRITE);
    for (;;) {
        cn_status status = exec_batch_row_begin(wb);
        if (status == CN_OK) {
            status = exec_copy_cells(ctx, batch, row, wb, 0);
            if (status != CN_OK) {
                exec_batch_row_abort(ctx, wb);
                return status;
            }
            status = exec_batch_row_end(ctx, wb);
        }
        if (status != CN_PENDING) return status;
        if (wb->rows == 0) return CN_ERR_INTERNAL;
        CN_TRY(flush_write(oper));
    }
}

static cn_status emit_row(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

static cn_status test_expr(struct exec_expr *expr, const struct exec_batch *batch, uint32_t row, bool *holds)
{
    int8_t tri = 0;
    CN_TRY(exec_expr_test(expr, batch, row, &tri));
    *holds = tri == 1;
    return CN_OK;
}

/* Whether the loop is done after passes completed passes: times(n) is reached at n passes, and at once when n is 0. */
static cn_status times_reached(exec_op *oper, const struct exec_batch *batch, uint32_t row, uint64_t passes,
                               bool *reached)
{
    struct repeat_state *state = repeat_of(oper);
    val_ref value = {.tag = FMT_TAG_NULL};
    CN_TRY(exec_expr_eval(&state->times, batch, row, &value));
    if (value.tag != FMT_TAG_INTEGER) return fn_type_error(exec_op_ctx(oper));
    *reached = value.u.i <= 0 || passes >= (uint64_t)value.u.i;
    return CN_OK;
}

static cn_status classify(exec_op *oper, const struct exec_batch *batch, uint32_t row, bool body)
{
    struct repeat_state *state = repeat_of(oper);
    bool leaves = false, emits = false;
    if (body ? state->has_until : state->until_first) CN_TRY(test_expr(&state->until, batch, row, &leaves));
    if (!leaves && state->has_times && (body || state->times_first))
        CN_TRY(times_reached(oper, batch, row, body ? state->loops + 1 : 0, &leaves));
    if (!leaves && state->has_emit && (body || state->emit_first)) CN_TRY(test_expr(&state->emit, batch, row, &emits));
    if (leaves || emits) CN_TRY(emit_row(oper, batch, row));
    if (!leaves) CN_TRY(next_row(oper, batch, row));
    return CN_OK;
}

static cn_status repeat_push(exec_op *oper, struct exec_batch *input)
{
    struct repeat_state *state = repeat_of(oper);
    for (; state->in_at < exec_live_count(input); state->in_at++)
        CN_TRY(classify(oper, input, exec_live_row(input, state->in_at), false));
    state->in_at = 0;
    return CN_OK;
}

static cn_status repeat_finish(exec_op *oper)
{
    struct repeat_state *state = repeat_of(oper);
    state->calling = 0;
    for (;;) {
        if (state->phase == PH_START) {
            CN_TRY(flush_write(oper));
            if (!state->spool_open[SPOOL_FRONT]) return CN_EOF;
            CN_TRY(exec_spool_seal(&state->spools[SPOOL_FRONT]));
            CN_TRY(spool_start(oper, SPOOL_BODY));
            state->phase = PH_CALLED;
            state->calling = 1;
            return exec_subplan_call(oper, 1, &state->spools[SPOOL_FRONT], &state->spools[SPOOL_BODY]);
        }
        if (state->phase == PH_CALLED) {
            spool_drop(state, SPOOL_FRONT);
            state->cur =
                (struct exec_cursor){.spool = &state->spools[SPOOL_BODY], .batch = slab_batch(state, SLAB_READ)};
            state->phase = PH_READ;
        }
        for (;;) {
            uint32_t row = 0;
            cn_status status = exec_cursor_get(&state->cur, &row);
            if (status == CN_EOF) break;
            CN_TRY(status);
            CN_TRY(classify(oper, state->cur.batch, row, true));
            exec_cursor_next(&state->cur);
            if (state->first_result && exec_out(oper)->rows != 0) return CN_EOF;
        }
        spool_drop(state, SPOOL_BODY);
        state->loops++;
        state->phase = PH_START;
    }
}

static cn_status repeat_park(exec_op *oper)
{
    struct repeat_state *state = repeat_of(oper);
    if (state == nullptr || state->parked) return CN_OK;
    if (!state->calling) {
        CN_TRY(flush_write(oper));
        for (uint32_t i = 0; i < N_SPOOLS; i++)
            if (state->spool_open[i]) exec_spool_park(&state->spools[i]);
    }
    if (state->phase == PH_READ) state->cur.stale = state->cur.stale || state->cur.loaded;
    for (uint32_t i = 0; i < N_SLABS; i++) {
        exec_op_slab_put(oper, state->slabs[i]);
        state->slabs[i] = (mem_slab){0};
    }
    state->cur.batch = nullptr;
    state->parked = 1;
    return CN_OK;
}

static cn_status repeat_unpark(exec_op *oper)
{
    struct repeat_state *state = repeat_of(oper);
    if (!state->parked) return CN_OK;
    CN_TRY(slabs_take(oper));
    state->parked = 0;
    return CN_OK;
}

static cn_status repeat_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_repeat params;
    plan_ref input = 0;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    struct repeat_priv *priv = (struct repeat_priv *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct repeat_state *state = priv->state.ptr;
    memset(state, 0, sizeof *state);
    state->until_first = (params.flags & PLAN_REPEAT_UNTIL_FIRST) != 0;
    state->emit_first = (params.flags & PLAN_REPEAT_EMIT_FIRST) != 0;
    state->times_first = (params.flags & PLAN_REPEAT_TIMES_FIRST) != 0;
    state->first_result = (params.flags & PLAN_REPEAT_FIRST_RESULT) != 0;
    CN_TRY(plan_list_get(ctx->arena, node.children, 0, &input));
    CN_TRY(exec_out_defs(ctx, input, state->defs, &state->n_cols));
    if (params.until != 0) {
        CN_TRY(exec_expr_open(&state->until, ctx, params.until));
        state->has_until = 1;
    }
    if (params.emit != 0) {
        CN_TRY(exec_expr_open(&state->emit, ctx, params.emit));
        state->has_emit = 1;
    }
    if (params.times != 0) {
        CN_TRY(exec_expr_open(&state->times, ctx, params.times));
        state->has_times = 1;
    }
    return slabs_take(oper);
}

static void repeat_close(exec_op *oper)
{
    struct repeat_priv *priv = (struct repeat_priv *)(void *)oper->priv;
    struct repeat_state *state = priv->state.ptr;
    if (state == nullptr) return;
    for (uint32_t i = 0; i < N_SPOOLS; i++) spool_drop(state, i);
    if (state->slabs[SLAB_WRITE].ptr != nullptr)
        exec_batch_unref(exec_op_ctx(oper)->lobs, slab_batch(state, SLAB_WRITE));
    for (uint32_t i = 0; i < N_SLABS; i++)
        if (state->slabs[i].ptr != nullptr) exec_op_slab_put(oper, state->slabs[i]);
    if (state->has_until) exec_expr_close(&state->until);
    if (state->has_emit) exec_expr_close(&state->emit);
    if (state->has_times) exec_expr_close(&state->times);
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

const exec_vtab exec_repeat_vtab = {repeat_open,   repeat_push,    repeat_finish, repeat_park,
                                    repeat_unpark, exec_no_shrink, repeat_close};
