#include "exec_internal.h"

/* UpdateQuads (SPARQL 1.1 Update 3.1.3): applies the delete template over every solution, then the insert template over
 * every solution, so no row's insertion is deleted by another row. With both templates, the solutions go to a
 * rewindable spool first; with only one, each row is written as it comes. A template quad is skipped when it has an
 * unbound value or a value that its position cannot hold. */

enum : uint8_t { PASS_DELETE, PASS_INSERT, PASS_DONE };
enum : uint8_t { STEP_EVAL, STEP_IDS, STEP_WRITE };
enum : uint32_t { TURN_ROWS = 1024 }; /* spooled rows one finish call writes before it yields */

struct quads_state {
    struct exec_spool spool;
    struct store_wstate ws; /* the current change, zeroed before each */
    struct exec_cursor cur;
    mem_slab batch; /* the cursor's batch */
    plan_ref templ[2];
    uint64_t n_quads[2];
    uint64_t graph;
    uint64_t quad; /* the template quad the row is at */
    val_ref vals[4];
    uint64_t ids[4];
    uint32_t pos; /* streaming: the live index of the input row */
    uint8_t pass, step, held, spooling, spool_open, parked;
    alignas(8) uint8_t buf[4 * FMT_INLINE_VALUE_MAX];
};
static_assert(sizeof(struct quads_state) <= MEM_SLAB_BYTES);

struct quads_priv {
    mem_slab state;
};

static struct quads_state *quads_of(exec_op *oper)
{
    return ((struct quads_priv *)(void *)oper->priv)->state.ptr;
}

static bool lob_inner(const val_ref *value, uint32_t tags)
{
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    return value->tag == FMT_TAG_LOB_REF && (tags >> loc->lob.inner_tag & 1u) != 0;
}

enum : uint32_t {
    IRI = 1u << FMT_TAG_IRI,
    RESOURCE = IRI | 1u << FMT_TAG_BLANK_NODE,
    LITERAL = 1u << FMT_TAG_FALSE | 1u << FMT_TAG_TRUE | 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT |
        1u << FMT_TAG_STRING | 1u << FMT_TAG_DATE | 1u << FMT_TAG_LOCAL_TIME | 1u << FMT_TAG_TIME |
        1u << FMT_TAG_LOCAL_DATETIME | 1u << FMT_TAG_DATETIME | 1u << FMT_TAG_DURATION | 1u << FMT_TAG_DECIMAL |
        1u << FMT_TAG_RDF_LITERAL,
};

/* The subject is an IRI or a blank node, the predicate and graph are IRIs, and the object is any RDF term. */
static bool term_fits(const val_ref *value, uint32_t slot)
{
    static const uint32_t allowed[4] = {RESOURCE, IRI, RESOURCE | LITERAL, IRI};
    return (allowed[slot] >> value->tag & 1u) != 0 || lob_inner(value, allowed[slot]);
}

void exec_quad_release(struct exec_ctx *ctx, val_ref vals[4])
{
    for (uint32_t i = 0; i < 4; i++) {
        if (vals[i].tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, &vals[i]))
            exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)vals[i].u.raw);
        vals[i] = (val_ref){.tag = FMT_TAG_NULL};
    }
}

cn_status exec_quad_eval(struct exec_ctx *ctx, plan_ref quad_ref, const struct exec_batch *batch, uint32_t row,
                         val_ref vals[4], uint8_t *buf, bool *fits)
{
    struct plan_quad quad;
    CN_TRY(exec_object_get(ctx, quad_ref, &quad, sizeof quad));
    const plan_ref slots[4] = {quad.s, quad.p, quad.o, quad.g};
    *fits = true;
    for (uint32_t i = 0; i < 4; i++) vals[i] = (val_ref){.tag = FMT_TAG_NULL};
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < 4 && *fits && status == CN_OK; i++) {
        if (slots[i] == 0) continue;
        struct exec_expr prog;
        status = exec_expr_open(&prog, ctx, slots[i]);
        const uint64_t made = exec_lobs_mark(ctx->lobs);
        if (status == CN_OK) status = exec_expr_eval(&prog, batch, row, &vals[i]);
        if (status == CN_OK) status = exec_lob_own(ctx, made, &vals[i]);
        exec_expr_close(&prog);
        if (status != CN_OK) break;
        *fits = term_fits(&vals[i], i);
        if (exec_tag_body(vals[i].tag) != EXEC_BODY_BYTES || vals[i].u.s.len == 0) continue;
        if (vals[i].u.s.len > FMT_INLINE_VALUE_MAX) {
            status = CN_ERR_INTERNAL;
            break;
        }
        uint8_t *dst = buf + (size_t)i * FMT_INLINE_VALUE_MAX;
        memcpy(dst, vals[i].u.s.ptr, vals[i].u.s.len);
        vals[i].u.s.ptr = dst;
    }
    if (status != CN_OK || !*fits) exec_quad_release(ctx, vals);
    return status;
}

static cn_status quads_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct quads_priv *priv = (struct quads_priv *)(void *)oper->priv;
    struct plan_node node;
    struct plan_update_quads params;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct quads_state *state = priv->state.ptr;
    memset(state, 0, sizeof *state);
    state->graph = params.graph;
    state->templ[PASS_DELETE] = params.delete_template;
    state->templ[PASS_INSERT] = params.insert_template;
    for (uint32_t pass = 0; pass < 2; pass++)
        CN_TRY(plan_list_count(ctx->arena, state->templ[pass], &state->n_quads[pass]));
    state->pass = state->n_quads[PASS_DELETE] == 0 ? PASS_INSERT : PASS_DELETE;
    state->spooling = state->n_quads[PASS_DELETE] > 0 && state->n_quads[PASS_INSERT] > 0;
    if (!state->spooling) return CN_OK;
    CN_TRY(exec_spool_open(&state->spool, ctx, TMP_REWINDABLE));
    state->spool_open = 1;
    return CN_OK;
}

/* The ids of the quad's terms. For an insert, missing terms are interned; for a delete, found is false when a term has
 * no id, since the quad then cannot exist. */
static cn_status quad_ids(struct exec_ctx *ctx, struct quads_state *state, uint32_t n, bool *found)
{
    *found = true;
    for (uint32_t i = 0; i < n; i++)
        if (state->vals[i].tag == FMT_TAG_BLANK_NODE) CN_ASSERT((uint64_t)state->vals[i].u.i < EXEC_EPHEMERAL_ID_BASE);
    if (state->pass == PASS_INSERT)
        return store_intern_n(ctx->txn, &state->ws, ctx->wait, FMT_KS_TERM2ID, 0, state->graph, 0, state->vals, n,
                              state->ids);
    for (uint32_t i = 0; i < n && *found; i++)
        CN_TRY(store_term_find(ctx->txn, state->graph, &state->vals[i], found, &state->ids[i]));
    return CN_OK;
}

/* Applies the current template over one row, starting at the quad and step it has reached; CN_WAIT keeps both. */
static cn_status row_write(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct quads_state *state = quads_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (; state->quad < state->n_quads[state->pass]; state->quad++) {
        if (state->step == STEP_EVAL) {
            plan_ref quad = 0;
            bool fits = false;
            CN_TRY(plan_list_get(ctx->arena, state->templ[state->pass], state->quad, &quad));
            CN_TRY(exec_quad_eval(ctx, quad, batch, row, state->vals, state->buf, &fits));
            if (!fits) continue;
            state->held = 1;
            state->step = STEP_IDS;
            memset(&state->ws, 0, sizeof state->ws);
        }
        if (state->step == STEP_IDS) {
            bool found = false;
            CN_TRY(quad_ids(ctx, state, state->vals[3].tag == FMT_TAG_NULL ? 3 : 4, &found));
            state->step = found ? STEP_WRITE : STEP_EVAL;
            memset(&state->ws, 0, sizeof state->ws);
        }
        if (state->step == STEP_WRITE) {
            const uint64_t spog[4] = {state->ids[0], state->ids[1], state->ids[2],
                                      state->vals[3].tag != FMT_TAG_NULL ? state->ids[3] : 0};
            bool changed = false;
            CN_TRY(state->pass == PASS_INSERT
                       ? store_quad_put(ctx->txn, &state->ws, ctx->wait, state->graph, spog, &changed)
                       : store_quad_del(ctx->txn, &state->ws, ctx->wait, state->graph, spog, &changed));
            memset(&state->ws, 0, sizeof state->ws);
        }
        exec_quad_release(ctx, state->vals);
        state->held = 0;
        state->step = STEP_EVAL;
    }
    state->quad = 0;
    return CN_OK;
}

static cn_status quads_push(exec_op *oper, struct exec_batch *batch)
{
    struct quads_state *state = quads_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (state->spooling) {
        // The driver gives back the batch's references after the push, so the spool keeps its own.
        CN_TRY(exec_batch_ref(ctx, batch));
        cn_status status = exec_spool_write(&state->spool, batch);
        if (status != CN_OK) exec_batch_unref(ctx->lobs, batch);
        return status;
    }
    for (; state->pos < exec_live_count(batch); state->pos++)
        CN_TRY(row_write(oper, batch, exec_live_row(batch, state->pos)));
    state->pos = 0;
    return CN_OK;
}

static cn_status quads_finish(exec_op *oper)
{
    struct quads_state *state = quads_of(oper);
    if (!state->spooling || state->pass == PASS_DONE) return CN_EOF;
    if (state->batch.ptr == nullptr) {
        CN_TRY(exec_spool_seal(&state->spool));
        CN_TRY(exec_op_slab(oper, &state->batch));
        state->cur = (struct exec_cursor){.spool = &state->spool, .batch = state->batch.ptr};
        CN_TRY(exec_cursor_rewind(&state->cur));
    }
    for (uint32_t rows = 0;;) {
        uint32_t row = 0;
        cn_status status = exec_cursor_get(&state->cur, &row);
        if (status == CN_EOF) {
            if (++state->pass == PASS_DONE) return CN_EOF;
            CN_TRY(exec_cursor_rewind(&state->cur));
            continue;
        }
        CN_TRY(status);
        CN_TRY(row_write(oper, state->cur.batch, row));
        exec_cursor_next(&state->cur);
        if (++rows == TURN_ROWS) return CN_PENDING;
    }
}

/* When parked, the state slab stays (it holds the row's place and values) and the cursor's batch is given back; the
 * cursor then reads its spool again up to its row. */
static cn_status quads_park(exec_op *oper)
{
    struct quads_state *state = quads_of(oper);
    if (state == nullptr || state->parked || !state->spool_open) return CN_OK;
    if (state->batch.ptr == nullptr) return exec_spool_seal(&state->spool);
    exec_spool_park(&state->spool);
    state->cur.stale = state->cur.stale || state->cur.loaded;
    exec_op_slab_put(oper, state->batch);
    state->batch = (mem_slab){0};
    state->cur.batch = nullptr;
    state->parked = 1;
    return CN_OK;
}

static cn_status quads_unpark(exec_op *oper)
{
    struct quads_state *state = quads_of(oper);
    if (state == nullptr || !state->parked) return CN_OK;
    CN_TRY(exec_op_slab(oper, &state->batch));
    state->cur.batch = state->batch.ptr;
    state->parked = 0;
    return CN_OK;
}

static void quads_close(exec_op *oper)
{
    struct quads_priv *priv = (struct quads_priv *)(void *)oper->priv;
    struct quads_state *state = priv->state.ptr;
    if (state == nullptr) return;
    if (state->held) exec_quad_release(exec_op_ctx(oper), state->vals);
    if (state->spool_open) exec_spool_close(&state->spool);
    if (state->batch.ptr != nullptr) exec_op_slab_put(oper, state->batch);
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

const exec_vtab exec_quads_vtab = {quads_open, quads_push, quads_finish, quads_park, quads_unpark, quads_close};
