#include "exec_internal.h"

/* Apply runs its inner sub-plan per chunk of outer rows: one input batch, or one live row of it when the plan asks
 * for one row per chunk or the inner rows carry no outer-row id. The chunk's argument rows go to a spool the inner
 * Argument reads, the inner rows come back in a second spool, and the merge pairs them with the input batch by
 * outer-row id, which is the inner rows' first column when they carry one and 0 otherwise. */

enum : uint8_t { PH_CALL, PH_MERGE };
enum : uint32_t { SLAB_ARG, SLAB_INNER, N_SLABS };
enum : uint32_t { SPOOL_ARG, SPOOL_INNER, N_SPOOLS };

struct apply_state {
    struct exec_spool spools[N_SPOOLS];
    mem_slab slabs[N_SLABS];
    struct exec_cursor inner;
    plan_ref arguments; /* outer column per argument column */
    plan_ref agg;       /* the inner Aggregate's plan_aggregate, when an outer row without inner rows takes its row */
    uint64_t count;     /* inner rows of the current outer row */
    uint32_t n_args, n_outer, n_inner, mark_col;
    uint32_t first, end; /* the chunk: live indexes of the input batch */
    uint32_t outer;      /* the live index being merged */
    uint8_t phase, kind, tagged, per_row;
    uint8_t spool_open[N_SPOOLS];
    uint8_t calling, parked;
    uint8_t pad_unbound; /* PLAN_MISSING_UNBOUND: the inner columns of a LEFT row without inner rows read as unbound */
    struct exec_col_def defs[EXEC_COLS_MAX]; /* the argument rows' physical columns */
};
static_assert(sizeof(struct apply_state) <= MEM_SLAB_BYTES);

struct apply_priv {
    mem_slab state;
};

static struct apply_state *apply_of(exec_op *oper)
{
    return ((struct apply_priv *)(void *)oper->priv)->state.ptr;
}

static struct exec_batch *slab_batch(const struct apply_state *state, uint32_t idx)
{
    return state->slabs[idx].ptr;
}

static void spool_drop(struct apply_state *state, uint32_t idx)
{
    if (state->spool_open[idx]) exec_spool_close(&state->spools[idx]);
    state->spool_open[idx] = 0;
}

static cn_status spool_start(exec_op *oper, uint32_t idx, enum tmp_mode mode)
{
    struct apply_state *state = apply_of(oper);
    spool_drop(state, idx);
    CN_TRY(exec_spool_open(&state->spools[idx], exec_op_ctx(oper), mode));
    // A chunk of a few rows stays in a slab: a call per outer row then opens no temp stream.
    exec_spool_hold(&state->spools[idx]);
    state->spool_open[idx] = 1;
    return CN_OK;
}

/* Column col of a row of src into column dest_col of the open row of dest. */
static cn_status cell_copy(struct exec_ctx *ctx, const struct exec_batch *src, uint32_t col, uint32_t row,
                           struct exec_batch *dest, uint32_t dest_col)
{
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref value;
    CN_TRY(exec_cell_read(ctx, src, col, row, buf, &value));
    return exec_batch_cell_set(ctx, dest, dest_col, &value);
}

/* One argument row: the outer-row id when the inner rows carry it, then the argument columns. */
static cn_status arg_row(exec_op *oper, struct exec_batch *input, uint32_t live, struct exec_batch *arg)
{
    struct apply_state *state = apply_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint32_t row = exec_live_row(input, live);
    CN_TRY(exec_batch_row_begin(arg));
    cn_status status = CN_OK;
    if (state->tagged) {
        val_ref id = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(ctx->identity_start + (live - state->first))};
        status = exec_batch_cell_set(ctx, arg, 0, &id);
    }
    for (uint32_t k = 0; k < state->n_args && status == CN_OK; k++) {
        plan_ref col = 0;
        status = plan_list_get(ctx->arena, state->arguments, k, &col);
        if (status == CN_OK) status = cell_copy(ctx, input, (uint32_t)col, row, arg, state->tagged + k);
    }
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, arg);
        return status;
    }
    return exec_batch_row_end(ctx, arg);
}

/* Writes the chunk's argument rows and asks for the inner sub-plan over them. */
static cn_status chunk_call(exec_op *oper, struct exec_batch *input)
{
    struct apply_state *state = apply_of(oper);
    struct exec_batch *arg = slab_batch(state, SLAB_ARG);
    state->end = state->per_row ? state->first + 1 : exec_live_count(input);
    CN_TRY(spool_start(oper, SPOOL_ARG, TMP_REWINDABLE));
    CN_TRY(spool_start(oper, SPOOL_INNER, TMP_REWINDABLE));
    for (uint32_t live = state->first; live < state->end;) {
        cn_status status = arg_row(oper, input, live, arg);
        if (status == CN_OK) {
            live++;
            continue;
        }
        if (status != CN_PENDING || arg->rows == 0) return status == CN_PENDING ? CN_ERR_INTERNAL : status;
        CN_TRY(exec_spool_write(&state->spools[SPOOL_ARG], arg));
        exec_batch_clear(arg); /* its references moved into the spool */
    }
    if (arg->rows > 0) {
        CN_TRY(exec_spool_write(&state->spools[SPOOL_ARG], arg));
        exec_batch_clear(arg);
    }
    CN_TRY(exec_spool_seal(&state->spools[SPOOL_ARG]));
    state->inner = (struct exec_cursor){.spool = &state->spools[SPOOL_INNER], .batch = slab_batch(state, SLAB_INNER)};
    state->outer = state->first;
    state->count = 0;
    state->phase = PH_MERGE;
    state->calling = 1;
    return exec_subplan_call(oper, 1, &state->spools[SPOOL_ARG], &state->spools[SPOOL_INNER]);
}

/* The inner row's columns after the outer-row id, from column n_outer of out; nullptr for the empty-aggregate row. */
static cn_status inner_cells(exec_op *oper, const struct exec_batch *inner, uint32_t row, struct exec_batch *out)
{
    struct apply_state *state = apply_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (inner != nullptr && !state->tagged) return exec_copy_cells(ctx, inner, row, out, state->n_outer);
    for (uint32_t col = state->tagged; col < state->n_inner; col++) {
        uint32_t dest_col = state->n_outer + col - state->tagged;
        if (inner != nullptr) {
            CN_TRY(cell_copy(ctx, inner, col, row, out, dest_col));
            continue;
        }
        plan_ref item_ref = 0;
        struct plan_aggregate agg;
        struct plan_agg_item item;
        val_ref value;
        CN_TRY(exec_object_get(ctx, state->agg, &agg, sizeof agg));
        CN_TRY(plan_list_get(ctx->arena, agg.functions, col - 1, &item_ref));
        CN_TRY(exec_object_get(ctx, item_ref, &item, sizeof item));
        const struct func_entry *entry = exec_func_get(ctx->funcs, item.func);
        if (entry == nullptr || entry->impl == nullptr) return CN_ERR_INTERNAL;
        ctx->entry = entry;
        CN_TRY(exec_agg_empty(ctx, item.empty_result, entry->impl, &value));
        CN_TRY(exec_batch_cell_set(ctx, out, dest_col, &value));
    }
    return CN_OK;
}

static bool pairs_out(uint8_t kind)
{
    return kind == PLAN_JOIN_INNER || kind == PLAN_JOIN_LEFT;
}

/* One output row: the outer row, then the inner row (pairs), nulls or unbound (LEFT), or the mark or count. CN_PENDING: made
 * again. */
static cn_status emit_row(exec_op *oper, const struct exec_batch *input, uint32_t outer_row,
                          const struct exec_batch *inner, uint32_t inner_row, bool with_inner)
{
    struct apply_state *state = apply_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_copy_cells(ctx, input, outer_row, out, 0);
    if (status == CN_OK && with_inner) status = inner_cells(oper, inner, inner_row, out);
    if (status == CN_OK && !with_inner && state->kind == PLAN_JOIN_LEFT && state->pad_unbound)
        exec_batch_pad_unbound(out, state->n_outer, out->n_cols);
    if (status == CN_OK && state->kind == PLAN_JOIN_MARK)
        status = exec_batch_cell_set(ctx, out, state->mark_col,
                                     &(val_ref){.tag = state->count > 0 ? FMT_TAG_TRUE : FMT_TAG_FALSE});
    if (status == CN_OK && state->kind == PLAN_JOIN_COUNT)
        status = exec_batch_cell_set(ctx, out, state->mark_col,
                                     &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)state->count});
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

static cn_status count_one(exec_op *oper)
{
    struct apply_state *state = apply_of(oper);
    if (state->count == INT64_MAX)
        return exec_error(exec_op_ctx(oper), CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW, nullptr, 0);
    state->count++;
    return CN_OK;
}

/* The end of an outer row's inner rows: the rows its kind gives once per outer row. */
static cn_status outer_end(exec_op *oper, const struct exec_batch *input, uint32_t outer_row)
{
    const struct apply_state *state = apply_of(oper);
    bool empty_agg = state->count == 0 && state->agg != 0;
    if (empty_agg && pairs_out(state->kind)) return emit_row(oper, input, outer_row, nullptr, 0, true);
    if (empty_agg) CN_TRY(count_one(oper));
    switch (state->kind) {
    case PLAN_JOIN_LEFT: return state->count == 0 ? emit_row(oper, input, outer_row, nullptr, 0, false) : CN_OK;
    case PLAN_JOIN_SEMI: return state->count > 0 ? emit_row(oper, input, outer_row, nullptr, 0, false) : CN_OK;
    case PLAN_JOIN_ANTI: return state->count == 0 ? emit_row(oper, input, outer_row, nullptr, 0, false) : CN_OK;
    case PLAN_JOIN_MARK:
    case PLAN_JOIN_COUNT: return emit_row(oper, input, outer_row, nullptr, 0, false);
    default: return CN_OK;
    }
}

/* The inner row's outer-row id, checked against the chunk's order. */
static cn_status inner_id(exec_op *oper, uint32_t row, uint64_t *id)
{
    const struct apply_state *state = apply_of(oper);
    *id = 0;
    if (!state->tagged) return CN_OK;
    val_ref value;
    exec_cell_get(state->inner.batch, 0, row, &value);
    *id = (uint64_t)value.u.i - exec_op_ctx(oper)->identity_start;
    if (value.tag != FMT_TAG_INTEGER || *id < state->outer - state->first || *id >= state->end - state->first)
        return base_error_set(exec_op_ctx(oper)->run.error, CN_ERR_INTERNAL, 0, "inner row out of outer-row order");
    return CN_OK;
}

/* Pairs the chunk's outer rows with the inner rows; CN_OK at the chunk's end. */
static cn_status merge(exec_op *oper, struct exec_batch *input)
{
    struct apply_state *state = apply_of(oper);
    while (state->outer < state->end) {
        uint32_t outer_row = exec_live_row(input, state->outer);
        uint32_t row = 0;
        uint64_t id = UINT64_MAX;
        cn_status status = exec_cursor_get(&state->inner, &row);
        if (status != CN_EOF) {
            CN_TRY(status);
            CN_TRY(inner_id(oper, row, &id));
        }
        if (id == state->outer - state->first) {
            if (pairs_out(state->kind)) CN_TRY(emit_row(oper, input, outer_row, state->inner.batch, row, true));
            CN_TRY(count_one(oper));
            exec_cursor_next(&state->inner);
            continue;
        }
        CN_TRY(outer_end(oper, input, outer_row));
        state->outer++;
        state->count = 0;
    }
    return CN_OK;
}

static cn_status apply_push(exec_op *oper, struct exec_batch *input)
{
    struct apply_state *state = apply_of(oper);
    state->calling = 0;
    for (;;) {
        if (state->phase == PH_CALL) {
            if (state->first >= exec_live_count(input)) break;
            return chunk_call(oper, input);
        }
        CN_TRY(merge(oper, input));
        spool_drop(state, SPOOL_ARG);
        spool_drop(state, SPOOL_INNER);
        state->first = state->end;
        state->phase = PH_CALL;
    }
    state->first = 0;
    return CN_OK;
}

/* The argument and inner batch slabs; the argument rows' layout from the outer columns they copy. */
static cn_status slabs_take(exec_op *oper)
{
    struct apply_state *state = apply_of(oper);
    for (uint32_t i = 0; i < N_SLABS; i++) CN_TRY(exec_op_slab(oper, &state->slabs[i]));
    state->inner.batch = slab_batch(state, SLAB_INNER);
    uint32_t n = state->tagged + state->n_args;
    return exec_batch_init(slab_batch(state, SLAB_ARG), state->defs, n, 0, 0);
}

/* The kind of a node's first output column, and its column count. */
static cn_status column_kind(struct exec_ctx *ctx, plan_ref node_ref, uint8_t *kind, uint32_t *n_cols)
{
    struct plan_node node;
    plan_ref ref = 0;
    struct plan_column col = {0};
    CN_TRY(exec_node_get(ctx, node_ref, &node));
    uint64_t n = 0;
    CN_TRY(plan_list_count(ctx->arena, node.columns, &n));
    if (n > 0) {
        CN_TRY(plan_list_get(ctx->arena, node.columns, 0, &ref));
        CN_TRY(exec_object_get(ctx, ref, &col, sizeof col));
    }
    *kind = col.kind;
    *n_cols = (uint32_t)n;
    return CN_OK;
}

/* An inner Aggregate grouped only by outer-row id gives no row for an outer row without input rows, so the merge makes
 * its empty-aggregate row. */
static cn_status agg_find(struct exec_ctx *ctx, plan_ref inner_ref, plan_ref *agg_ref)
{
    struct plan_node inner;
    struct plan_aggregate agg;
    uint64_t n_keys = 0;
    *agg_ref = 0;
    CN_TRY(exec_node_get(ctx, inner_ref, &inner));
    if (inner.op != PLAN_OP_AGGREGATE) return CN_OK;
    CN_TRY(exec_object_get(ctx, inner.params, &agg, sizeof agg));
    CN_TRY(plan_list_count(ctx->arena, agg.keys, &n_keys));
    if (n_keys == 1) *agg_ref = inner.params;
    return CN_OK;
}

static cn_status apply_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_apply params;
    struct plan_sem sem;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    if (node.join_kind == PLAN_JOIN_FULL || node.join_kind < PLAN_JOIN_INNER || node.join_kind > PLAN_JOIN_CROSS)
        return CN_ERR_INTERNAL;
    struct apply_priv *priv = (struct apply_priv *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct apply_state *state = priv->state.ptr;
    memset(state, 0, sizeof *state);
    state->kind = node.join_kind == PLAN_JOIN_CROSS ? PLAN_JOIN_INNER : node.join_kind;
    state->mark_col = params.mark_col;
    state->pad_unbound = sem.missing == PLAN_MISSING_UNBOUND;
    state->arguments = params.arguments;
    plan_ref outer = 0;
    plan_ref inner = 0;
    uint64_t n_args = 0;
    uint8_t kind = 0;
    CN_TRY(plan_list_get(ctx->arena, node.children, 0, &outer));
    CN_TRY(plan_list_get(ctx->arena, node.children, 1, &inner));
    CN_TRY(plan_list_count(ctx->arena, params.arguments, &n_args));
    CN_TRY(column_kind(ctx, inner, &kind, &state->n_inner));
    state->tagged = kind == PLAN_COL_OUTER_ROW;
    state->per_row = !state->tagged || (node.flags & PLAN_NODE_ONE_ROW_PER_CHUNK) != 0;
    if (state->tagged) CN_TRY(agg_find(ctx, inner, &state->agg));
    if (n_args + state->tagged > EXEC_SCHEMA_COLS_MAX)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "more than 65,535 columns in one row");
    state->n_args = (uint32_t)n_args;
    struct exec_col_def outer_defs[EXEC_COLS_MAX];
    CN_TRY(exec_out_defs(ctx, outer, outer_defs, &state->n_outer));
    uint32_t direct = state->tagged + state->n_args;
    if (direct > EXEC_COLS_MAX) direct = EXEC_COLS_MAX - 1;
    if (state->tagged)
        state->defs[0] = (struct exec_col_def){EXEC_COL_FIXED8, (uint8_t)(FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT), 0};
    for (uint32_t k = state->tagged; k < direct; k++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(ctx->arena, params.arguments, k - state->tagged, &col));
        if (col >= state->n_outer) return CN_ERR_INTERNAL;
        /* a wide outer row keeps its columns past the direct ones in its overflow column, whose defs are not known */
        state->defs[k] = col < EXEC_COLS_MAX - 1 || state->n_outer <= EXEC_COLS_MAX
                             ? outer_defs[col]
                             : (struct exec_col_def){EXEC_COL_CELL, 0, 0};
        state->defs[k].group = (uint16_t)k;
    }
    return slabs_take(oper);
}

/* Parked, Apply keeps its state slab, which holds the spools a running sub-plan reads and writes, and gives back its
 * batches: the inner cursor reads its spool again up to its row. */
static cn_status apply_park(exec_op *oper)
{
    struct apply_state *state = apply_of(oper);
    if (state == nullptr || state->parked) return CN_OK;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (!state->calling)
        for (uint32_t i = 0; i < N_SPOOLS; i++)
            if (state->spool_open[i]) exec_spool_park(&state->spools[i]);
    state->inner.stale = state->inner.stale || state->inner.loaded;
    exec_batch_unref(ctx->lobs, slab_batch(state, SLAB_ARG));
    for (uint32_t i = 0; i < N_SLABS; i++) {
        exec_op_slab_put(oper, state->slabs[i]);
        state->slabs[i] = (mem_slab){0};
    }
    state->parked = 1;
    return CN_OK;
}

static cn_status apply_unpark(exec_op *oper)
{
    struct apply_state *state = apply_of(oper);
    if (!state->parked) return CN_OK;
    CN_TRY(slabs_take(oper));
    state->parked = 0;
    return CN_OK;
}

static void apply_close(exec_op *oper)
{
    struct apply_priv *priv = (struct apply_priv *)(void *)oper->priv;
    struct apply_state *state = priv->state.ptr;
    if (state == nullptr) return;
    for (uint32_t i = 0; i < N_SPOOLS; i++) spool_drop(state, i);
    for (uint32_t i = 0; i < N_SLABS; i++) {
        if (state->slabs[i].ptr == nullptr) continue;
        if (i == SLAB_ARG) exec_batch_unref(exec_op_ctx(oper)->lobs, slab_batch(state, i));
        exec_op_slab_put(oper, state->slabs[i]);
    }
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

const exec_vtab exec_apply_vtab = {apply_open,   apply_push,     nullptr,    apply_park,
                                   apply_unpark, exec_no_shrink, apply_close};
