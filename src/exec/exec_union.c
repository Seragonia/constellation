#include "exec_internal.h"

/* Union (UNION ALL): the branches are sub-plans of one chain and run in order, each with the frame's Argument. A
 * branch's rows go to a rewindable spool and leave through its column map: output column i is the branch's column
 * map[i], or unbound when the entry is PLAN_COL_NONE; with starts, map[i - start] from the branch's start on and unbound
 * outside it. Without maps the rows pass through. */

struct union_state {
    struct exec_spool spool; /* the running branch's rows */
    struct exec_cursor cur;
    mem_slab batch; /* the cursor's batch */
    plan_ref columns, starts;
    plan_ref map;            /* the running branch's column map */
    uint32_t start, n_map;   /* the output columns it covers */
    uint32_t branch, n_branches, n_out;
    uint8_t spool_open, calling, parked;
};
static_assert(sizeof(struct union_state) <= MEM_SLAB_BYTES);

struct union_priv {
    mem_slab state;
};

static struct union_state *union_of(exec_op *oper)
{
    return ((struct union_priv *)(void *)oper->priv)->state.ptr;
}

static cn_status batch_take(exec_op *oper)
{
    struct union_state *state = union_of(oper);
    CN_TRY(exec_op_slab(oper, &state->batch));
    state->cur.batch = state->batch.ptr;
    return CN_OK;
}

static cn_status union_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_set_op params;
    uint64_t n_out = 0, n_maps = 0;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    if ((node.flags & PLAN_NODE_DISTINCT) != 0)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "a distinct Union reached the executor");
    CN_TRY(plan_list_count(ctx->arena, node.columns, &n_out));
    if (params.columns != 0) {
        uint64_t n_starts = 0;
        CN_TRY(plan_list_count(ctx->arena, params.columns, &n_maps));
        if (params.keys != 0) CN_TRY(plan_list_count(ctx->arena, params.keys, &n_starts));
        if (n_maps != node.child_count || (params.keys != 0 && n_starts != n_maps)) return CN_ERR_INTERNAL;
    }
    struct union_priv *priv = (struct union_priv *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct union_state *state = priv->state.ptr;
    memset(state, 0, sizeof *state);
    state->n_branches = node.child_count;
    state->n_out = (uint32_t)n_out;
    state->columns = params.columns;
    state->starts = params.keys;
    return batch_take(oper);
}

/* Output column col from the branch's column map. */
static cn_status mapped_cells(exec_op *oper, const struct exec_batch *in, uint32_t row, struct exec_batch *out)
{
    struct union_state *state = union_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_row_reader reader;
    reader.open = false;
    for (uint32_t col = 0; col < state->n_out; col++) {
        plan_ref src = PLAN_COL_NONE;
        val_ref value = {.tag = FMT_TAG_UNBOUND};
        if (col >= state->start && col - state->start < state->n_map)
            CN_TRY(plan_list_get(ctx->arena, state->map, col - state->start, &src));
        if (src != PLAN_COL_NONE) {
            if (src >= in->n_cols)
                return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "union column past its branch");
            CN_TRY(exec_row_read(ctx, &reader, in, row, (uint32_t)src, &value));
        }
        CN_TRY(exec_batch_cell_set(ctx, out, col, &value));
    }
    return CN_OK;
}

static cn_status branch_row(exec_op *oper, uint32_t row)
{
    struct union_state *state = union_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    const struct exec_batch *in = state->cur.batch;
    struct exec_batch *out = exec_out(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = state->columns == 0 ? exec_copy_cells(ctx, in, row, out, 0) : mapped_cells(oper, in, row, out);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

/* The running branch's rows, from the cursor's place; CN_EOF after the last. */
static cn_status branch_rows(exec_op *oper)
{
    struct union_state *state = union_of(oper);
    for (;;) {
        uint32_t row = 0;
        cn_status status = exec_cursor_get(&state->cur, &row);
        if (status == CN_EOF) return CN_EOF;
        CN_TRY(status);
        CN_TRY(branch_row(oper, row));
        exec_cursor_next(&state->cur);
    }
}

/* Starts the branch at state->branch: its rows go to a fresh spool, and the Argument is read from its start. */
static cn_status branch_call(exec_op *oper, struct exec_spool *arg)
{
    struct union_state *state = union_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (state->columns != 0) {
        uint64_t n_map = 0;
        plan_ref start = 0;
        CN_TRY(plan_list_get(ctx->arena, state->columns, state->branch, &state->map));
        CN_TRY(plan_list_count(ctx->arena, state->map, &n_map));
        if (state->starts != 0) CN_TRY(plan_list_get(ctx->arena, state->starts, state->branch, &start));
        if (state->starts != 0 ? start > state->n_out || n_map > state->n_out - start : n_map < state->n_out)
            return CN_ERR_INTERNAL;
        state->start = (uint32_t)start;
        state->n_map = state->starts != 0 ? (uint32_t)n_map : state->n_out;
    }
    CN_TRY(exec_spool_open(&state->spool, ctx, TMP_REWINDABLE));
    state->spool_open = 1;
    state->cur = (struct exec_cursor){.spool = &state->spool, .batch = state->batch.ptr};
    if (arg != nullptr) CN_TRY(exec_spool_rewind(arg));
    state->calling = 1;
    return exec_subplan_call(oper, state->branch, arg, &state->spool);
}

static cn_status union_finish(exec_op *oper)
{
    struct union_state *state = union_of(oper);
    struct exec_spool *arg = exec_op_arg(oper);
    state->calling = 0;
    for (;;) {
        if (!state->spool_open) {
            if (state->branch == state->n_branches) return CN_EOF;
            return branch_call(oper, arg);
        }
        cn_status status = branch_rows(oper);
        if (status != CN_EOF) return status;
        exec_spool_close(&state->spool);
        state->spool_open = 0;
        state->branch++;
    }
}

/* Parked, Union keeps its state slab and its spool, which the sub-plan it called may be writing: that spool is left
 * alone while the call runs. The cursor reads its spool again up to its row. */
static cn_status union_park(exec_op *oper)
{
    struct union_state *state = union_of(oper);
    if (state->parked) return CN_OK;
    if (state->spool_open && !state->calling) exec_spool_park(&state->spool);
    state->cur.stale = state->cur.stale || state->cur.loaded;
    exec_op_slab_put(oper, state->batch);
    state->batch = (mem_slab){0};
    state->cur.batch = nullptr;
    state->parked = 1;
    return CN_OK;
}

static cn_status union_unpark(exec_op *oper)
{
    struct union_state *state = union_of(oper);
    if (!state->parked) return CN_OK;
    CN_TRY(batch_take(oper));
    state->parked = 0;
    return CN_OK;
}

static void union_close(exec_op *oper)
{
    struct union_priv *priv = (struct union_priv *)(void *)oper->priv;
    struct union_state *state = priv->state.ptr;
    if (state == nullptr) return;
    if (state->spool_open) exec_spool_close(&state->spool);
    if (state->batch.ptr != nullptr) exec_op_slab_put(oper, state->batch);
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

static cn_status union_push(exec_op *, struct exec_batch *)
{
    return CN_ERR_INTERNAL;
}

const exec_vtab exec_union_vtab = {union_open,   union_push,     union_finish, union_park,
                                   union_unpark, exec_no_shrink, union_close};
