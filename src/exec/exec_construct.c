#include "exec_internal.h"

/* ConstructGraph (SPARQL CONSTRUCT and DESCRIBE): each solution gives one (s, p, o) row per template quad that fits, in
 * solution order. Duplicate triples are left to the Distinct that the language places above this operator
 * (lang_rewrite.c), so it streams, with no sorter and without holding the whole input. The template is an
 * UpdateQuads-style list of quads over the input row; exec_quad_eval evaluates one quad and returns its values, which
 * are released after their cells are copied. */

struct construct_state {
    uint64_t pos;  /* the live index of the input row */
    uint64_t quad; /* the template quad the row is at */
    uint64_t n_quads;
    plan_ref templ;
    alignas(8) uint8_t buf[4 * FMT_INLINE_VALUE_MAX];
};
static_assert(sizeof(struct construct_state) <= MEM_SLAB_BYTES);

struct construct_priv {
    mem_slab state;
};

static struct construct_state *construct_of(exec_op *oper)
{
    return ((struct construct_priv *)(void *)oper->priv)->state.ptr;
}

/* The triple of the current template quad over the row, written unless the quad does not fit. After CN_PENDING it is
 * made again with the same state. */
static cn_status emit_triple(exec_op *oper, struct construct_state *state, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    plan_ref quad = 0;
    val_ref vals[4];
    bool fits = false;
    CN_TRY(plan_list_get(ctx->arena, state->templ, state->quad, &quad));
    CN_TRY(exec_quad_eval(ctx, quad, batch, row, vals, state->buf, &fits));
    if (!fits) return CN_OK;
    struct exec_batch *out = exec_out(oper);
    cn_status status = exec_row_begin_or_emit(oper, out);
    if (status == CN_OK) {
        for (uint32_t col = 0; col < 3 && status == CN_OK; col++)
            status = exec_batch_cell_set(ctx, out, col, &vals[col]);
        status = status == CN_OK ? exec_row_end_or_emit(oper, out) : exec_row_fail(oper, out, status);
    }
    exec_quad_release(ctx, vals);
    return status;
}

static cn_status construct_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_update_quads params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    struct construct_priv *priv = (struct construct_priv *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct construct_state *state = priv->state.ptr;
    memset(state, 0, sizeof *state);
    state->templ = params.insert_template;
    return plan_list_count(ctx->arena, state->templ, &state->n_quads);
}

static cn_status construct_push(exec_op *oper, struct exec_batch *batch)
{
    struct construct_state *state = construct_of(oper);
    for (; state->pos < exec_live_count(batch); state->pos++) {
        uint32_t row = exec_live_row(batch, (uint32_t)state->pos);
        for (; state->quad < state->n_quads; state->quad++) CN_TRY(emit_triple(oper, state, batch, row));
        state->quad = 0;
    }
    state->pos = 0;
    return CN_OK;
}

/* The state is the whole operator, so parking keeps it. */
static void construct_close(exec_op *oper)
{
    struct construct_priv *priv = (struct construct_priv *)(void *)oper->priv;
    if (priv->state.ptr == nullptr) return;
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

const exec_vtab exec_construct_vtab = {construct_open, construct_push, nullptr,
                                       exec_no_park,   exec_no_park,   construct_close};
