#include "exec_internal.h"

/* ProcedureCall: a table procedure called per input row; each row it yields is the input row with the yielded values
 * in their YIELD columns, and a procedure with no outputs passes the input row through once. The slab holds the
 * procedure's state, then the row's argument values, then their bytes, so they stay put across its calls. */

enum : uint32_t { ARGS_AT = EXEC_PROC_STATE_BYTES };
enum : uint8_t { PH_ARGS, PH_CALL, PH_PASS };

struct proc_state {
    struct exec_proc_sink sink; /* first: row() finds the operator from it */
    exec_op *oper;
    const struct func_entry *entry;
    struct exec_batch *input;
    plan_ref args;   /* compiled */
    plan_ref yields; /* output column per procedure output */
    mem_slab slab;
    uint32_t n_args, n_yields, pos, row;
    uint8_t phase;
};
static_assert(sizeof(struct proc_state) <= sizeof(((exec_op *)nullptr)->priv));

static struct proc_state *proc_of(exec_op *oper)
{
    return (struct proc_state *)(void *)oper->priv;
}

static val_ref *arg_values(struct proc_state *state)
{
    return (val_ref *)(void *)((uint8_t *)state->slab.ptr + ARGS_AT);
}

/* One output row: the input row, then each yielded value in its column. CN_PENDING: the row was not taken because out
 * was emitted. */
static cn_status proc_row(struct exec_proc_sink *sink, const val_ref *values, uint32_t n)
{
    struct proc_state *state = (struct proc_state *)(void *)sink;
    exec_op *oper = state->oper;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    if (n != state->n_yields) return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "procedure row width");
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_copy_cells(ctx, state->input, state->row, out, 0);
    for (uint32_t i = 0; i < n && status == CN_OK; i++) {
        uint64_t col = 0;
        status = plan_list_get(ctx->arena, state->yields, i, &col);
        if (status != CN_OK || col == PLAN_COL_NONE) continue;
        status = col < state->input->n_cols || col >= out->n_cols
                     ? CN_ERR_INTERNAL
                     : exec_batch_cell_set(ctx, out, (uint32_t)col, &values[i]);
    }
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

/* Between two rows of input the slab holds nothing, so a parked call gives it back. */
static cn_status proc_park(exec_op *oper)
{
    struct proc_state *state = proc_of(oper);
    if (state->phase != PH_ARGS || state->slab.ptr == nullptr) return CN_OK;
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
    return CN_OK;
}

static cn_status proc_unpark(exec_op *oper)
{
    struct proc_state *state = proc_of(oper);
    if (state->slab.ptr != nullptr) return CN_OK;
    CN_TRY(exec_op_slab(oper, &state->slab));
    state->sink.state = state->slab.ptr;
    return CN_OK;
}

static cn_status proc_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct proc_state *state = proc_of(oper);
    struct plan_node node;
    struct plan_procedure_call params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    state->entry = exec_func_get(ctx->funcs, params.func);
    if (state->entry == nullptr || state->entry->kind != FUNC_PROCEDURE_TABLE || state->entry->impl == nullptr)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "procedure not supported by the executor");
    uint64_t n_yields = 0;
    CN_TRY(plan_list_count(ctx->arena, params.yields, &n_yields));
    if (n_yields != state->entry->n_outputs) return CN_ERR_INTERNAL;
    state->oper = oper;
    state->yields = params.yields;
    state->n_yields = (uint32_t)n_yields;
    state->sink.row = proc_row;
    state->sink.graph = params.graph;
    CN_TRY(exec_exprs_open(ctx, params.args, &state->args, &state->n_args));
    if (state->n_args > (MEM_SLAB_BYTES - ARGS_AT) / (sizeof(val_ref) + FMT_INLINE_VALUE_MAX))
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "too many procedure arguments");
    state->sink.extra = oper->slabs_extra;
    return proc_unpark(oper);
}

/* The argument values of the row, with their bytes copied after them. */
static cn_status args_eval(struct proc_state *state, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(state->oper);
    val_ref *args = arg_values(state);
    uint8_t *bytes = (uint8_t *)(args + state->n_args);
    for (uint32_t i = 0; i < state->n_args; i++) {
        CN_TRY(exec_exprs_eval(ctx, state->args, i, batch, row, &args[i]));
        if (exec_tag_body(args[i].tag) != EXEC_BODY_BYTES || args[i].u.s.len == 0) continue;
        if (args[i].u.s.len > FMT_INLINE_VALUE_MAX) return CN_ERR_INTERNAL;
        memcpy(bytes, args[i].u.s.ptr, args[i].u.s.len);
        args[i].u.s.ptr = bytes;
        bytes += args[i].u.s.len;
    }
    return CN_OK;
}

static cn_status proc_push(exec_op *oper, struct exec_batch *batch)
{
    struct proc_state *state = proc_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    state->input = batch;
    for (; state->pos < exec_live_count(batch); state->pos++) {
        state->row = exec_live_row(batch, state->pos);
        if (state->phase == PH_ARGS) {
            CN_TRY(args_eval(state, batch, state->row));
            memset(state->slab.ptr, 0, EXEC_PROC_STATE_BYTES);
            state->sink.cleanup = nullptr;
            state->phase = PH_CALL;
        }
        if (state->phase == PH_CALL) {
            const cn_slice outer = ctx->func;
            const struct func_entry *outer_entry = ctx->entry;
            ctx->func = (cn_slice){(const uint8_t *)state->entry->name, state->entry->name_len};
            ctx->entry = state->entry;
            exec_proc_fn *call = (exec_proc_fn *)(uintptr_t)state->entry->impl;
            cn_status status = call(ctx, arg_values(state), state->n_args, &state->sink);
            ctx->func = outer;
            ctx->entry = outer_entry;
            CN_TRY(status);
            state->sink.cleanup = nullptr;
            state->phase = state->n_yields == 0 ? PH_PASS : PH_ARGS;
        }
        if (state->phase == PH_PASS) {
            CN_TRY(proc_row(&state->sink, nullptr, 0));
            state->phase = PH_ARGS;
        }
    }
    state->pos = 0;
    return CN_OK;
}

static void proc_close(exec_op *oper)
{
    struct proc_state *state = proc_of(oper);
    if (state->slab.ptr == nullptr) return;
    if (state->sink.cleanup != nullptr) state->sink.cleanup(exec_op_ctx(oper), state->slab.ptr);
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
}

const exec_vtab exec_proc_vtab = {proc_open, proc_push, nullptr, proc_park, proc_unpark, proc_close};

/* One argument as EXPLAIN knows it, with its bytes copied to *bytes. FMT_TAG_UNBOUND when its evaluation fails, as for
 * an argument that reads the input row, which EXPLAIN does not have, or an unbound parameter. */
static cn_status explain_arg(struct exec_ctx *ctx, plan_ref ref, val_ref *out, uint8_t **bytes)
{
    struct exec_expr program;
    *out = (val_ref){.tag = FMT_TAG_UNBOUND};
    CN_TRY(exec_expr_open(&program, ctx, ref));
    val_ref value;
    cn_status status = exec_expr_eval(&program, nullptr, 0, &value);
    if (status == CN_OK && exec_tag_body(value.tag) == EXEC_BODY_BYTES && value.u.s.len > FMT_INLINE_VALUE_MAX)
        status = CN_ERR_ARGUMENT;
    if (status == CN_OK) {
        *out = value;
        if (exec_tag_body(value.tag) == EXEC_BODY_BYTES && value.u.s.len != 0) {
            memcpy(*bytes, value.u.s.ptr, value.u.s.len);
            out->u.s.ptr = *bytes;
            *bytes += value.u.s.len;
        }
    }
    exec_expr_close(&program);
    if (status == CN_ERR_CANCELLED) return status;
    if (status != CN_OK) base_error_set(ctx->run.error, CN_OK, 0, nullptr);
    return CN_OK;
}

cn_status exec_proc_explain(struct exec_ctx *ctx, plan_ref node_ref, char *out, uint32_t cap, uint32_t *len)
{
    struct plan_node node;
    struct plan_procedure_call params;
    uint64_t n = 0;
    *len = 0;
    CN_TRY(exec_node_get(ctx, node_ref, &node));
    if (node.op != PLAN_OP_PROCEDURE_CALL) return CN_OK;
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    const struct func_entry *entry = exec_func_get(ctx->funcs, params.func);
    if (entry == nullptr || entry->kind != FUNC_PROCEDURE_TABLE || !(entry->flags & FUNC_EXPLAINS)) return CN_OK;
    CN_TRY(plan_list_count(ctx->arena, params.args, &n));
    if (n > (MEM_SLAB_BYTES - ARGS_AT) / (sizeof(val_ref) + FMT_INLINE_VALUE_MAX)) return CN_OK;
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    memset(slab.ptr, 0, EXEC_PROC_STATE_BYTES);
    val_ref *args = (val_ref *)(void *)((uint8_t *)slab.ptr + ARGS_AT);
    uint8_t *bytes = (uint8_t *)(args + n);
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n && status == CN_OK; i++) {
        plan_ref ref = 0;
        status = plan_list_get(ctx->arena, params.args, i, &ref);
        if (status == CN_OK) status = explain_arg(ctx, ref, &args[i], &bytes);
    }
    struct exec_proc_sink sink = {.state = slab.ptr, .graph = params.graph, .detail = out, .detail_cap = cap};
    if (status == CN_OK) {
        const cn_slice outer = ctx->func;
        const struct func_entry *outer_entry = ctx->entry;
        ctx->func = (cn_slice){(const uint8_t *)entry->name, entry->name_len};
        ctx->entry = entry;
        status = ((exec_proc_fn *)(uintptr_t)entry->impl)(ctx, args, (uint32_t)n, &sink);
        ctx->func = outer;
        ctx->entry = outer_entry;
    }
    if (sink.cleanup != nullptr) sink.cleanup(ctx, slab.ptr);
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
    if (status == CN_OK) *len = sink.detail_len < cap ? sink.detail_len : cap;
    return status;
}
