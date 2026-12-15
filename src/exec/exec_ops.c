#include "exec_internal.h"

#include "sort.h"

/* Shared helpers of the operators. */

cn_status exec_object_get(struct exec_ctx *ctx, plan_ref ref, void *out, uint32_t bytes)
{
    void *pinned = nullptr;
    CN_TRY(plan_arena_pin(ctx->arena, ref, &pinned));
    memcpy(out, pinned, bytes);
    plan_arena_unpin(ctx->arena, ref);
    return CN_OK;
}

cn_status exec_node_get(struct exec_ctx *ctx, plan_ref node, struct plan_node *out)
{
    return exec_object_get(ctx, node, out, sizeof *out);
}

static bool only(uint32_t tags, uint32_t allowed)
{
    return (tags & ~(allowed | 1u << FMT_TAG_NULL | 1u << FMT_TAG_UNBOUND)) == 0 && (tags & allowed) != 0;
}

cn_status exec_out_defs(struct exec_ctx *ctx, plan_ref node, struct exec_col_def *defs, uint32_t *n)
{
    struct plan_node pnode;
    CN_TRY(exec_node_get(ctx, node, &pnode));
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, pnode.columns, &count));
    if (count > EXEC_SCHEMA_COLS_MAX)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "more than 65,535 columns in one row");
    uint64_t direct = count > EXEC_COLS_MAX ? EXEC_COLS_MAX - 1 : count;
    for (uint32_t i = 0; i < direct; i++) {
        plan_ref ref = 0;
        struct plan_column col;
        CN_TRY(plan_list_get(ctx->arena, pnode.columns, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &col, sizeof col));
        uint32_t tags = col.type.tags;
        uint8_t flags = (col.type.flags & PLAN_TYPE_MAY_BE_UNBOUND) != 0 ? EXEC_COL_BOUND_BITMAP : 0;
        uint8_t kind = EXEC_COL_CELL;
        uint8_t tag = 0;
        if (only(tags, 1u << FMT_TAG_INTEGER))
            kind = EXEC_COL_FIXED8, tag = FMT_TAG_INTEGER;
        else if (only(tags, 1u << FMT_TAG_FLOAT))
            kind = EXEC_COL_FIXED8, tag = FMT_TAG_FLOAT;
        else if (only(tags, 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE))
            kind = EXEC_COL_FIXED8, tag = FMT_TAG_TRUE;
        else if (only(tags, 1u << FMT_TAG_RELATIONSHIP))
            kind = EXEC_COL_REL;
        else if (only(tags, 1u << FMT_TAG_NODE))
            kind = EXEC_COL_NODE;
        defs[i] = (struct exec_col_def){kind, (uint8_t)(flags | tag << EXEC_COL_TAG_SHIFT), (uint16_t)col.group};
    }
    *n = (uint32_t)count;
    return CN_OK;
}

cn_status exec_exprs_open(struct exec_ctx *ctx, plan_ref exprs, plan_ref *compiled, uint32_t *n)
{
    *compiled = 0;
    uint64_t count = 0;
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, exprs, cached));
    if (cached[0] != 0) {
        *compiled = cached[0];
        *n = (uint32_t)cached[1];
        return CN_OK;
    }
    CN_TRY(plan_list_count(ctx->arena, exprs, &count));
    if (count > UINT32_MAX) return CN_ERR_INTERNAL;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref expr = 0;
        plan_ref object = 0;
        struct exec_expr program;
        void *pinned = nullptr;
        CN_TRY(plan_list_get(ctx->arena, exprs, i, &expr));
        CN_TRY(exec_expr_open(&program, ctx, expr));
        CN_TRY(plan_arena_alloc(ctx->arena, sizeof program, &object));
        CN_TRY(plan_arena_pin(ctx->arena, object, &pinned));
        memcpy(pinned, &program, sizeof program);
        plan_arena_unpin(ctx->arena, object);
        CN_TRY(plan_list_append(ctx->arena, compiled, object));
    }
    *n = (uint32_t)count;
    return exec_compiled_put(ctx, exprs, *compiled, count);
}

cn_status exec_exprs_eval(struct exec_ctx *ctx, plan_ref compiled, uint32_t idx, const struct exec_batch *dest,
                          uint32_t row, val_ref *out)
{
    plan_ref object = 0;
    struct exec_expr program;
    CN_TRY(plan_list_get(ctx->arena, compiled, idx, &object));
    CN_TRY(exec_object_get(ctx, object, &program, sizeof program));
    return exec_expr_eval(&program, dest, row, out);
}

/* One expression of the plan compiled and evaluated with no input row (SKIP, LIMIT, Values cells). */
static cn_status eval_once(struct exec_ctx *ctx, plan_ref expr, val_ref *out)
{
    struct exec_expr program;
    CN_TRY(exec_expr_open(&program, ctx, expr));
    cn_status status = exec_expr_eval(&program, nullptr, 0, out);
    exec_expr_close(&program);
    return status;
}

bool exec_batch_room(const struct exec_batch *batch)
{
    uint32_t fixed = exec_row_fixed_bytes(batch);
    uint32_t need = fixed < EXEC_ROW_BYTES_MAX ? EXEC_ROW_BYTES_MAX - fixed : 0;
    return batch->rows < batch->capacity && batch->temps < EXEC_BATCH_TEMPS &&
           MEM_SLAB_BYTES - batch->heap_start - batch->heap_used >= need;
}

/* The first n physical cells of row. */
static cn_status cells_encode(const struct exec_batch *batch, uint32_t row, uint32_t n_cols, uint8_t *out, uint32_t cap,
                              uint32_t *len)
{
    base_wcursor cursor = {out, out + cap};
    for (uint32_t col = 0; col < n_cols; col++) {
        val_ref value;
        exec_cell_phys_get(batch, col, row, &value);
        if (!exec_value_write(&cursor, &value)) return CN_ERR_INTERNAL;
    }
    *len = (uint32_t)(cursor.p - out);
    return CN_OK;
}

cn_status exec_row_encode(const struct exec_batch *batch, uint32_t row, uint8_t *out, uint32_t cap, uint32_t *len)
{
    return cells_encode(batch, row, exec_batch_phys(batch), out, cap, len);
}

static cn_status bad_row(struct exec_ctx *ctx)
{
    return base_error_set(ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "temp row encoding");
}

/* A sorter's copy of a wide row's overflow body, set entry by entry without column skip. */
static cn_status body_decode(struct exec_ctx *ctx, struct exec_batch *batch, const val_ref *body, uint32_t skip)
{
    struct exec_ov_iter iter;
    CN_TRY(exec_ov_open_body(ctx, body, batch->n_cols, &iter));
    for (;;) {
        uint32_t col = 0;
        val_ref value;
        cn_status status = exec_ov_next(&iter, &col, &value);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (col != skip) CN_TRY(exec_batch_cell_set(ctx, batch, col, &value));
    }
}

/* The cells of a row of n_logical columns begun in batch, from the whole of row, column skip left out (a combining
 * record keeps its state apart); with no batch, drops the references a sorter held on the row's temp large values. */
static cn_status cells_decode(struct exec_ctx *ctx, struct exec_batch *batch, uint32_t n_logical, uint32_t skip,
                              cn_slice row)
{
    base_cursor row_r = {row.ptr, row.ptr + row.len};
    bool wide = n_logical > EXEC_COLS_MAX;
    uint32_t n_cols = wide ? EXEC_COLS_MAX : n_logical;
    cn_status status = CN_OK;
    for (uint32_t col = 0; col < n_cols && status == CN_OK && (batch != nullptr || row_r.p != row_r.end); col++) {
        val_ref value;
        bool body = wide && col == EXEC_COLS_MAX - 1;
        if (col == skip) continue;
        if (!exec_value_read(&row_r, &value))
            status = bad_row(ctx);
        else if (batch != nullptr && body && skip != UINT32_MAX && value.tag != FMT_TAG_NULL)
            status = body_decode(ctx, batch, &value, skip);
        else if (batch != nullptr)
            status = exec_cell_phys_set(ctx, batch, col, &value);
        else if (body && value.tag != FMT_TAG_NULL)
            status = exec_body_refs(ctx, &value, n_logical, false);
        else if (value.tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, &value))
            exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)value.u.raw);
    }
    if (status == CN_OK && row_r.p != row_r.end) status = bad_row(ctx);
    return status;
}

cn_status exec_row_decode_append(struct exec_ctx *ctx, struct exec_batch *batch, cn_slice row)
{
    CN_TRY(exec_batch_row_begin(batch));
    cn_status status = cells_decode(ctx, batch, batch->n_cols, UINT32_MAX, row);
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, batch);
        return status;
    }
    return exec_batch_row_end(ctx, batch);
}

/* The rows of in that are live, in order: the selection vector when it has one. */
uint32_t exec_live_count(const struct exec_batch *batch)
{
    return batch->has_sel ? batch->n_sel : batch->rows;
}

uint32_t exec_live_row(struct exec_batch *batch, uint32_t idx)
{
    return batch->has_sel ? exec_batch_sel(batch)[idx] : idx;
}

/* Copies row of in to out's columns from first: CN_PENDING (out emitted) when it does not fit. */
cn_status exec_copy_cells(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t row, struct exec_batch *out,
                          uint32_t first)
{
    for (uint32_t col = 0; col < exec_batch_direct(batch); col++) {
        val_ref value;
        if (exec_cell_copy_fixed(batch, col, row, out, first + col)) continue;
        exec_cell_get(batch, col, row, &value);
        CN_TRY(exec_batch_cell_set(ctx, out, first + col, &value));
    }
    struct exec_ov_iter iter;
    CN_TRY(exec_ov_open(ctx, batch, row, &iter));
    for (;;) {
        uint32_t col = 0;
        val_ref value;
        cn_status status = exec_ov_next(&iter, &col, &value);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        CN_TRY(exec_batch_cell_set(ctx, out, first + col, &value));
    }
}

/* Ends a row: CN_OK, or emits a full out and returns CN_PENDING so the caller makes the row again. */
cn_status exec_row_end_or_emit(exec_op *oper, struct exec_batch *out)
{
    cn_status status = exec_batch_row_end(exec_op_ctx(oper), out);
    if (status != CN_PENDING) return status;
    return exec_emit(oper);
}

cn_status exec_row_begin_or_emit(exec_op *oper, struct exec_batch *out)
{
    cn_status status = exec_batch_row_begin(out);
    if (status != CN_PENDING) return status;
    return exec_emit(oper);
}

/* Gives back a half-built row after a failed cell. */
cn_status exec_row_fail(exec_op *oper, struct exec_batch *out, cn_status status)
{
    exec_batch_row_abort(exec_op_ctx(oper), out);
    return status;
}

cn_status exec_no_park(exec_op *)
{
    return CN_OK;
}

cn_status exec_no_shrink(exec_op *, uint32_t, uint32_t *freed)
{
    *freed = 0;
    return CN_OK;
}

void exec_no_close(exec_op *) {}

static cn_status push_none(exec_op *, struct exec_batch *)
{
    return CN_ERR_INTERNAL;
}

#define PRIV(type, op) ((type *)(void *)(op)->priv)

/* Argument: a sub-plan's rows from its caller, or one row with no columns for a plan without a source. */
static cn_status argument_open(exec_op *, struct exec_ctx *)
{
    return CN_OK;
}

static cn_status argument_finish(exec_op *oper)
{
    struct exec_batch *out = exec_out(oper);
    struct exec_spool *arg = exec_op_arg(oper);
    if (arg != nullptr) {
        cn_status status = exec_spool_read(arg, out);
        if (status != CN_OK) return status;
        CN_TRY(exec_batch_ref(exec_op_ctx(oper), out)); /* the caller's spool keeps its own */
        return out->rows > 0 ? exec_emit(oper) : CN_OK;
    }
    if (oper->phase == 1) return CN_EOF;
    CN_TRY(exec_row_begin_or_emit(oper, out));
    CN_TRY(exec_row_end_or_emit(oper, out));
    oper->phase = 1;
    return CN_EOF;
}

/* Parked, the caller's spool gives back its reader's slab; the next read picks up at the same row. */
static cn_status argument_park(exec_op *oper)
{
    struct exec_spool *arg = exec_op_arg(oper);
    if (arg != nullptr) exec_spool_park(arg);
    return CN_OK;
}

static const exec_vtab argument_vtab = {argument_open, push_none,      argument_finish, argument_park,
                                        exec_no_park,  exec_no_shrink, exec_no_close};

/* Values: rows of constant expressions, made in order. */
struct values_state {
    struct plan_values p;
    uint32_t next;
};
static_assert(sizeof(struct values_state) <= sizeof(((exec_op *)nullptr)->priv));

static cn_status values_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    return exec_object_get(ctx, node.params, &PRIV(struct values_state, oper)->p, sizeof(struct plan_values));
}

static cn_status values_finish(exec_op *oper)
{
    struct values_state *state = PRIV(struct values_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    while (state->next < state->p.n_rows) {
        plan_ref row = 0;
        CN_TRY(plan_list_get(ctx->arena, state->p.rows, state->next, &row));
        CN_TRY(exec_row_begin_or_emit(oper, out));
        for (uint32_t col = 0; col < state->p.n_cols; col++) {
            plan_ref expr = 0;
            val_ref value;
            cn_status status = plan_list_get(ctx->arena, row, col, &expr);
            if (status == CN_OK) status = eval_once(ctx, expr, &value);
            if (status == CN_OK) status = exec_batch_cell_set(ctx, out, col, &value);
            if (status != CN_OK) return exec_row_fail(oper, out, status);
        }
        CN_TRY(exec_row_end_or_emit(oper, out));
        state->next++;
    }
    return CN_EOF;
}

static const exec_vtab values_vtab = {values_open,  push_none,      values_finish, exec_no_park,
                                      exec_no_park, exec_no_shrink, exec_no_close};

/* The rows a row-dropping operator keeps of one input batch: the batch's selection vector when the batch goes on as
 * it is, else copies in the output batch. A selection is written behind the rows read, so a call made again after
 * CN_CALL or CN_WAIT goes on from pos. */
struct keep_state {
    uint32_t pos;
    uint16_t kept;
    uint8_t passing;
};

static void keep_begin(exec_op *oper, const struct exec_batch *batch, struct keep_state *keep)
{
    if (keep->pos != 0) return;
    keep->kept = 0;
    keep->passing = exec_pass_ok(oper, batch);
}

static cn_status keep_row(exec_op *oper, struct exec_batch *batch, struct keep_state *keep, uint32_t row)
{
    struct exec_batch *out = exec_out(oper);
    if (keep->passing) {
        exec_batch_sel(batch)[keep->kept++] = (uint16_t)row;
        return CN_OK;
    }
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_copy_cells(exec_op_ctx(oper), batch, row, out, 0);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

static void keep_end(exec_op *oper, struct exec_batch *batch, struct keep_state *keep)
{
    if (keep->passing && keep->kept > 0) {
        batch->n_sel = keep->kept;
        batch->has_sel = 1;
        exec_pass(oper);
    }
    keep->pos = 0;
}

/* Filter: rows whose predicate is true. */
struct filter_state {
    struct exec_expr pred;
    struct keep_state keep;
    struct exec_vprog prog;
};
static_assert(sizeof(struct filter_state) <= sizeof(((exec_op *)nullptr)->priv));

static cn_status filter_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_filter params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(exec_expr_open(&PRIV(struct filter_state, oper)->pred, ctx, params.predicate));
    return exec_vprog_open(&PRIV(struct filter_state, oper)->pred, &PRIV(struct filter_state, oper)->prog);
}

static cn_status filter_push(exec_op *oper, struct exec_batch *batch)
{
    struct filter_state *state = PRIV(struct filter_state, oper);
    keep_begin(oper, batch, &state->keep);
    // Keep the original selection intact until the vector program succeeds.
    if (state->keep.pos == 0 && state->prog.n != 0) {
        uint16_t kept[EXEC_BATCH_ROWS_MAX];
        uint32_t n_kept = 0;
        if (exec_vprog_select(&state->prog, batch, batch->has_sel ? exec_batch_sel(batch) : nullptr,
                              exec_live_count(batch), kept, &n_kept)) {
            if (state->keep.passing) {
                memcpy(exec_batch_sel(batch), kept, n_kept * sizeof kept[0]);
                state->keep.kept = (uint16_t)n_kept;
            } else {
                // A suspended copy resumes in the scalar loop at its original input position.
                for (uint32_t i = 0; i < n_kept; i++) {
                    if (!batch->has_sel) state->keep.pos = kept[i];
                    else while (exec_live_row(batch, state->keep.pos) != kept[i]) state->keep.pos++;
                    CN_TRY(keep_row(oper, batch, &state->keep, kept[i]));
                    state->keep.pos++;
                }
            }
            keep_end(oper, batch, &state->keep);
            return CN_OK;
        }
    }
    for (; state->keep.pos < exec_live_count(batch); state->keep.pos++) {
        uint32_t row = exec_live_row(batch, state->keep.pos);
        int8_t tri = 0;
        CN_TRY(exec_expr_test(&state->pred, batch, row, &tri));
        if (tri == 1) CN_TRY(keep_row(oper, batch, &state->keep, row));
    }
    keep_end(oper, batch, &state->keep);
    return CN_OK;
}

static const exec_vtab filter_vtab = {filter_open,  filter_push,    nullptr,      exec_no_park,
                                      exec_no_park, exec_no_shrink, exec_no_close};

/* Unwind: the input row, then one element of the list per row. The row's list is kept (an inline one in the slab, a
 * temp large one by the evaluation's count) and its iterator stays open across emits; an element is taken only once its
 * row fits. A list that is a call of range is never built: its arguments are evaluated and the integers counted. */
struct unwind_state {
    struct exec_expr list;
    struct fn_iter iter;
    int64_t next, last, step; /* UNWIND_RANGE: the next integer while it has not passed last */
    val_ref held;    /* the row's value */
    val_ref element; /* the next row's element */
    mem_slab buf;
    uint32_t pos;
    uint32_t out_col;
    uint32_t rows; /* made from this input row */
    uint8_t optional;
    uint8_t phase; /* UNWIND_NEXT: none held; UNWIND_LIST: iterating; UNWIND_ONE: held is the one element */
    uint8_t has_element;
    uint8_t counted; /* held is a temp large value whose count we give back */
    uint8_t ranged;  /* the list is a call of range with this many arguments */
};
static_assert(sizeof(struct unwind_state) <= sizeof(((exec_op *)nullptr)->priv));
enum : uint8_t { UNWIND_NEXT, UNWIND_LIST, UNWIND_ONE, UNWIND_RANGE };

static cn_status unwind_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct unwind_state *state = PRIV(struct unwind_state, oper);
    struct plan_node node;
    struct plan_unwind params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    state->out_col = params.out_col;
    state->optional = (params.flags & PLAN_PARAM_OPTIONAL) != 0;
    CN_TRY(exec_op_slab(oper, &state->buf));
    CN_TRY(exec_expr_open(&state->list, ctx, params.list));
    const struct func_entry *entry = nullptr;
    uint32_t argc = 0;
    CN_TRY(exec_expr_root_call(&state->list, &entry, &argc));
    if (entry != nullptr && (uintptr_t)entry->impl == (uintptr_t)fn_range) state->ranged = (uint8_t)argc;
    return CN_OK;
}

/* The range's bounds when its arguments are integers and its step is not 0; the call itself gives the null or the
 * error of any others. */
static cn_status unwind_range(struct unwind_state *state, const struct exec_batch *batch, uint32_t row)
{
    val_ref args[3] = {{0}, {0}, {.tag = FMT_TAG_INTEGER, .u.i = 1}};
    CN_TRY(exec_expr_args(&state->list, batch, row, args, state->ranged));
    for (uint32_t i = 0; i < 3; i++)
        if (args[i].tag != FMT_TAG_INTEGER) return CN_OK;
    if (args[2].u.i == 0) return CN_OK;
    state->next = args[0].u.i;
    state->last = args[1].u.i;
    state->step = args[2].u.i;
    state->phase = UNWIND_RANGE;
    return CN_OK;
}

/* The next integer of the range; a step past the integers ends it. */
static bool range_next(struct unwind_state *state)
{
    if (state->step > 0 ? state->next > state->last : state->next < state->last) return false;
    state->element = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = state->next};
    if (ckd_add(&state->next, state->next, state->step)) {
        state->next = state->step > 0;
        state->last = state->step < 0;
    }
    return true;
}

static void unwind_release(exec_op *oper)
{
    struct unwind_state *state = PRIV(struct unwind_state, oper);
    if (state->phase == UNWIND_LIST) fn_iter_close(&state->iter);
    if (state->counted) exec_lob_unref(exec_op_ctx(oper)->lobs, (const lob_loc *)(const void *)state->held.u.raw);
    state->phase = UNWIND_NEXT;
    state->counted = 0;
    state->has_element = 0;
    state->rows = 0;
}

/* Keeps the row's value past the evaluation: a list gives its items, null none, any other value itself. */
static cn_status unwind_start(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct unwind_state *state = PRIV(struct unwind_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref value;
    if (state->ranged != 0) CN_TRY(unwind_range(state, batch, row));
    if (state->phase == UNWIND_RANGE) return CN_OK;
    CN_TRY(exec_expr_eval(&state->list, batch, row, &value));
    if (value.tag == FMT_TAG_LOB_REF) {
        state->counted = exec_lob_is_temp(&ctx->run, &value); /* the evaluation's count is ours */
    } else if (exec_tag_body(value.tag) == EXEC_BODY_BYTES) {
        if (value.u.s.len > MEM_SLAB_BYTES) return CN_ERR_INTERNAL;
        memcpy(state->buf.ptr, value.u.s.ptr, value.u.s.len);
        value.u.s.ptr = state->buf.ptr;
    }
    state->held = value;
    state->phase = UNWIND_ONE;
    state->element = value;
    state->has_element = value.tag != FMT_TAG_NULL;
    if (value.tag != FMT_TAG_LIST && value.tag != FMT_TAG_LOB_REF) return CN_OK;
    cn_status status = fn_iter_open(&state->iter, ctx, &value);
    if (status == CN_ERR_TYPE) return CN_OK;
    CN_TRY(status);
    if (state->iter.tag != FMT_TAG_LIST) {
        fn_iter_close(&state->iter);
        return CN_OK;
    }
    state->phase = UNWIND_LIST;
    state->has_element = 0;
    return CN_OK;
}

static cn_status unwind_push(exec_op *oper, struct exec_batch *batch)
{
    struct unwind_state *state = PRIV(struct unwind_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    for (; state->pos < exec_live_count(batch); state->pos++) {
        uint32_t row = exec_live_row(batch, state->pos);
        if (state->phase == UNWIND_NEXT) CN_TRY(unwind_start(oper, batch, row));
        for (;;) {
            if (!state->has_element && state->phase == UNWIND_LIST) {
                val_ref key;
                cn_status status = fn_iter_next(&state->iter, &key, &state->element);
                if (status != CN_EOF) CN_TRY(status);
                state->has_element = status == CN_OK;
            }
            if (!state->has_element && state->phase == UNWIND_RANGE) state->has_element = range_next(state);
            if (!state->has_element) {
                if (state->rows > 0 || !state->optional) break;
                state->element = (val_ref){.tag = FMT_TAG_NULL};
                state->has_element = 1;
            }
            CN_TRY(exec_row_begin_or_emit(oper, out));
            cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
            if (status == CN_OK) status = exec_batch_cell_set(ctx, out, state->out_col, &state->element);
            if (status != CN_OK) return exec_row_fail(oper, out, status);
            CN_TRY(exec_row_end_or_emit(oper, out));
            state->has_element = 0;
            state->rows++;
            if (state->phase == UNWIND_ONE) break;
        }
        unwind_release(oper);
    }
    state->pos = 0;
    return CN_OK;
}

static void unwind_close(exec_op *oper)
{
    struct unwind_state *state = PRIV(struct unwind_state, oper);
    unwind_release(oper);
    exec_expr_close(&state->list);
    if (state->buf.ptr != nullptr) exec_op_slab_put(oper, state->buf);
    state->buf = (mem_slab){0};
}

static const exec_vtab unwind_vtab = {unwind_open,  unwind_push,    nullptr,     exec_no_park,
                                      exec_no_park, exec_no_shrink, unwind_close};

/* UniqueRels: keeps a row whose columns hold no relationship twice; a column holds one, a list of them, or none. Each
 * pair is compared by walking the columns again, so a row of any size needs no memory. */
enum : uint32_t { UNIQUE_DIRECT = 32 };
struct unique_state {
    plan_ref columns;
    uint32_t n_cols;
    struct keep_state keep;
    uint16_t col[UNIQUE_DIRECT]; /* the columns, when they are few: read without the arena */
};
static_assert(sizeof(struct unique_state) <= sizeof(((exec_op *)nullptr)->priv));

/* The relationships of one cell in order. */
struct rel_walk {
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref value;
    struct fn_iter iter;
    uint8_t mode; /* RELS_DONE, RELS_ONE or RELS_LIST */
};
enum : uint8_t { RELS_DONE, RELS_ONE, RELS_LIST };

static cn_status unique_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct unique_state *state = PRIV(struct unique_state, oper);
    struct plan_node node;
    struct plan_unique_rels params;
    uint64_t n = 0;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(plan_list_count(ctx->arena, params.columns, &n));
    if (n > EXEC_SCHEMA_COLS_MAX) return CN_ERR_INTERNAL;
    state->columns = params.columns;
    state->n_cols = (uint32_t)n;
    for (uint32_t i = 0; i < state->n_cols && state->n_cols <= UNIQUE_DIRECT; i++) {
        uint64_t col = 0;
        CN_TRY(plan_list_get(ctx->arena, params.columns, i, &col));
        if (col >= EXEC_SCHEMA_COLS_MAX) return CN_ERR_INTERNAL;
        state->col[i] = (uint16_t)col;
    }
    return CN_OK;
}

/* Whether every column is a relationship column of the batch: each holds one relationship or null per row, so a row
 * is tested by comparing ids in place. */
static bool unique_direct(const struct unique_state *state, const struct exec_batch *batch)
{
    if (state->n_cols > UNIQUE_DIRECT) return false;
    for (uint32_t i = 0; i < state->n_cols; i++)
        if (exec_col_kind_of(batch, state->col[i]) != EXEC_COL_REL) return false;
    return true;
}

static bool direct_repeat(const struct unique_state *state, struct exec_batch *batch, uint32_t row)
{
    for (uint32_t i = 0; i + 1 < state->n_cols; i++) {
        if ((exec_col_valid(batch, state->col[i])[row / 64] >> (row % 64) & 1u) == 0) continue;
        const struct exec_rel *one = exec_col_rel(batch, state->col[i]) + row;
        for (uint32_t k = i + 1; k < state->n_cols; k++) {
            const struct exec_rel *two = exec_col_rel(batch, state->col[k]) + row;
            if (one->rel_id == two->rel_id && one->graph == two->graph &&
                (exec_col_valid(batch, state->col[k])[row / 64] >> (row % 64) & 1u) != 0)
                return true;
        }
    }
    return false;
}

static cn_status rels_open(exec_op *oper, const struct exec_batch *batch, uint32_t row, uint32_t idx,
                           struct rel_walk *walk)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint64_t col = 0;
    walk->mode = RELS_DONE;
    CN_TRY(plan_list_get(ctx->arena, PRIV(struct unique_state, oper)->columns, idx, &col));
    if (col >= batch->n_cols) return CN_ERR_INTERNAL;
    CN_TRY(exec_cell_read(ctx, batch, (uint32_t)col, row, walk->buf, &walk->value));
    if (walk->value.tag == FMT_TAG_RELATIONSHIP) walk->mode = RELS_ONE;
    if (walk->value.tag != FMT_TAG_LIST && walk->value.tag != FMT_TAG_LOB_REF) return CN_OK;
    cn_status status = fn_iter_open(&walk->iter, ctx, &walk->value);
    if (status == CN_ERR_TYPE) return CN_OK;
    CN_TRY(status);
    walk->mode = RELS_LIST;
    return CN_OK;
}

/* The next relationship's graph and id; *got false at the end. */
static cn_status rels_next(struct rel_walk *walk, uint64_t key[2], bool *got)
{
    *got = false;
    val_ref item = walk->value;
    if (walk->mode == RELS_ONE) {
        walk->mode = RELS_DONE;
        *got = true;
    }
    while (!*got && walk->mode == RELS_LIST) {
        val_ref name;
        cn_status status = fn_iter_next(&walk->iter, &name, &item);
        if (status == CN_EOF) break;
        CN_TRY(status);
        *got = item.tag == FMT_TAG_RELATIONSHIP;
    }
    if (*got) key[0] = exec_u64_at(item.u.raw, 0), key[1] = exec_u64_at(item.u.raw, 4);
    return CN_OK;
}

static void rels_close(struct rel_walk *walk)
{
    if (walk->mode == RELS_LIST) fn_iter_close(&walk->iter);
    walk->mode = RELS_DONE;
}

/* Whether a relationship of the row comes again after itself: each one against those after it. */
static cn_status rels_repeat(exec_op *oper, const struct exec_batch *batch, uint32_t row, bool *repeat)
{
    const uint32_t n_cols = PRIV(struct unique_state, oper)->n_cols;
    struct rel_walk outer, inner;
    *repeat = false;
    for (uint32_t col = 0; col < n_cols && !*repeat; col++) {
        CN_TRY(rels_open(oper, batch, row, col, &outer));
        uint64_t seen[2];
        bool got = false;
        cn_status status = rels_next(&outer, seen, &got);
        for (uint64_t at = 0; status == CN_OK && got && !*repeat; at++) {
            for (uint32_t other = col; other < n_cols && status == CN_OK && !*repeat; other++) {
                status = rels_open(oper, batch, row, other, &inner);
                uint64_t key[2];
                bool more = false;
                if (status == CN_OK) status = rels_next(&inner, key, &more);
                for (uint64_t pos = 0; status == CN_OK && more && !*repeat; pos++) {
                    *repeat = (other > col || pos > at) && key[0] == seen[0] && key[1] == seen[1];
                    status = rels_next(&inner, key, &more);
                }
                rels_close(&inner);
            }
            if (status == CN_OK) status = rels_next(&outer, seen, &got);
        }
        rels_close(&outer);
        CN_TRY(status);
    }
    return CN_OK;
}

static cn_status unique_push(exec_op *oper, struct exec_batch *batch)
{
    struct unique_state *state = PRIV(struct unique_state, oper);
    const bool direct = unique_direct(state, batch);
    keep_begin(oper, batch, &state->keep);
    for (; state->keep.pos < exec_live_count(batch); state->keep.pos++) {
        uint32_t row = exec_live_row(batch, state->keep.pos);
        bool repeat = false;
        if (direct)
            repeat = direct_repeat(state, batch, row);
        else
            CN_TRY(rels_repeat(oper, batch, row, &repeat));
        if (!repeat) CN_TRY(keep_row(oper, batch, &state->keep, row));
    }
    keep_end(oper, batch, &state->keep);
    return CN_OK;
}

static const exec_vtab unique_vtab = {unique_open,  unique_push,    nullptr,      exec_no_park,
                                      exec_no_park, exec_no_shrink, exec_no_close};

/* Project: the input columns when kept, then one column per item. */
struct project_state {
    plan_ref items;
    struct exec_inline *inl; /* its inline sub-plans, children 1 on */
    uint32_t n_items;
    uint32_t pos;
    uint8_t keep_input;
    uint8_t narrowed; /* the batch path once gave a cell column of the plan a fixed-width vector */
};
static_assert(sizeof(struct project_state) <= sizeof(((exec_op *)nullptr)->priv));

static cn_status project_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct project_state *state = PRIV(struct project_state, oper);
    struct plan_node node;
    struct plan_project params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    state->keep_input = params.keep_input;
    if (node.child_count > 1) CN_TRY(exec_inline_open(oper, &state->inl));
    return exec_exprs_open(ctx, params.items, &state->items, &state->n_items);
}

cn_status exec_project_columns(exec_op *oper, uint32_t *cols, uint32_t *n)
{
    struct project_state *state = PRIV(struct project_state, oper);
    *n = 0;
    if (state->inl || state->n_items > 2) return CN_OK;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (uint32_t i = 0; i < state->n_items; i++) {
        plan_ref ref = 0;
        struct exec_expr program;
        CN_TRY(plan_list_get(ctx->arena, state->items, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &program, sizeof program));
        CN_TRY(exec_expr_column(&program, &cols[i]));
    }
    *n = state->n_items;
    return CN_OK;
}

/* One output row; CN_CALL when an inline sub-plan must run first, with the row given back. */
static cn_status project_row(exec_op *oper, struct exec_batch *batch, uint32_t row, struct exec_batch *out)
{
    struct project_state *state = PRIV(struct project_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint32_t first = state->keep_input ? batch->n_cols : 0;
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = state->inl != nullptr ? exec_inline_begin(state->inl) : CN_OK;
    if (status == CN_OK && state->keep_input) status = exec_copy_cells(ctx, batch, row, out, 0);
    const uint64_t made = exec_lobs_mark(ctx->lobs);
    for (uint32_t i = 0; i < state->n_items && status == CN_OK; i++) {
        val_ref value;
        status = exec_exprs_eval(ctx, state->items, i, batch, row, &value);
        if (status == CN_OK) status = exec_batch_cell_set(ctx, out, first + i, &value);
    }
    // The row holds its own count of each large value the items made: the evaluations' counts go back before the
    // row moves on, so a stream of computed values keeps only the batches' worth of temp.
    exec_lobs_made_drop(ctx->lobs, made, nullptr, 0);
    ctx->subqueries = nullptr;
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    CN_TRY(exec_row_end_or_emit(oper, out));
    if (state->inl != nullptr) exec_inline_row_done(state->inl);
    return CN_OK;
}

/* Cell vectors are checked for inline strings when copied. */
static bool vector_source(const struct exec_batch *batch, uint32_t col)
{
    if (col >= batch->n_cols) return false;
    const uint8_t kind = exec_col_kind_of(batch, col);
    return (kind == EXEC_COL_FIXED8 || kind == EXEC_COL_NODE || kind == EXEC_COL_REL || kind == EXEC_COL_CELL) &&
           (exec_col_flags_of(batch, col) & EXEC_COL_BOUND_BITMAP) == 0;
}

static uint32_t vector_width(uint8_t kind)
{
    if (kind == EXEC_COL_NODE) return (uint32_t)sizeof(struct exec_node);
    return kind == EXEC_COL_REL ? (uint32_t)sizeof(struct exec_rel) : 8;
}

static uint8_t *vector_bytes(struct exec_batch *batch, uint32_t col, uint8_t kind)
{
    if (kind == EXEC_COL_NODE) return (uint8_t *)(void *)exec_col_node(batch, col);
    if (kind == EXEC_COL_REL) return (uint8_t *)(void *)exec_col_rel(batch, col);
    return (uint8_t *)(void *)exec_col_fixed(batch, col);
}

/* The elements of from at the rows of sel, in order, to the first n elements of to. */
static void gather_vector(uint8_t *to, const uint8_t *from, const uint16_t *sel, uint32_t n, uint32_t width)
{
    switch (width) {
    case 8:
        for (uint32_t i = 0; i < n; i++) memcpy(to + (size_t)i * 8, from + (size_t)sel[i] * 8, 8);
        break;
    case sizeof(struct exec_node):
        for (uint32_t i = 0; i < n; i++)
            memcpy(to + (size_t)i * sizeof(struct exec_node), from + (size_t)sel[i] * sizeof(struct exec_node),
                   sizeof(struct exec_node));
        break;
    default:
        for (uint32_t i = 0; i < n; i++)
            memcpy(to + (size_t)i * sizeof(struct exec_rel), from + (size_t)sel[i] * sizeof(struct exec_rel),
                   sizeof(struct exec_rel));
    }
}

/* The n rows sel lists of batch's column col, its first n rows when sel is nullptr, into column dst of out. */
static void copy_vector(struct exec_batch *batch, uint32_t col, uint8_t kind, struct exec_batch *out, uint32_t dst,
                        const uint16_t *sel, uint32_t n)
{
    const uint32_t width = vector_width(kind);
    const uint32_t words = (n + 63) / 64;
    const uint8_t *from = vector_bytes(batch, col, kind);
    uint8_t *to = vector_bytes(out, dst, kind);
    const uint64_t *from_valid = exec_col_valid(batch, col);
    uint64_t *to_valid = exec_col_valid(out, dst);
    if (!batch->has_sel) {
        // A split batch supplies an identity slice for expressions. The vectors remain contiguous.
        const uint32_t first = sel ? sel[0] : 0;
        const uint32_t shift = first % 64;
        memcpy(to, from + (size_t)first * width, (size_t)n * width);
        from_valid += first / 64;
        if (!shift) {
            memcpy(to_valid, from_valid, (size_t)words * 8);
        } else {
            for (uint32_t i = 0; i < words; i++) {
                to_valid[i] = from_valid[i] >> shift;
                if ((i + 1) * 64 < n + shift) to_valid[i] |= from_valid[i + 1] << (64 - shift);
            }
        }
        if (n % 64 != 0) to_valid[words - 1] &= (1ull << (n % 64)) - 1;
        return;
    }
    gather_vector(to, from, sel, n, width);
    memset(to_valid, 0, (size_t)words * 8);
    for (uint32_t i = 0; i < n; i++) to_valid[i / 64] |= (from_valid[sel[i] / 64] >> (sel[i] % 64) & 1u) << (i % 64);
}

/* Whether out's columns have the kinds and flags of defs. */
static bool layout_is(const struct exec_batch *out, const struct exec_col_def *defs, uint32_t n)
{
    for (uint32_t col = 0; col < n; col++)
        if (exec_col_kind_of(out, col) != defs[col].kind || exec_col_flags_of(out, col) != defs[col].flags)
            return false;
    return true;
}

/* Whether a column of kind and flags can be laid out as the plan says. A cell column of the plan takes a fixed-width
 * vector in its place: def becomes that vector's definition, and narrow records it. */
static bool planned_takes(struct exec_col_def *def, uint8_t kind, uint8_t flags, bool *narrow)
{
    if (def->kind == kind && def->flags == flags) return true;
    if (def->kind != EXEC_COL_CELL || def->flags != 0 || kind != EXEC_COL_FIXED8) return false;
    def->kind = kind;
    def->flags = flags;
    *narrow = true;
    return true;
}

/* An output column of the batch path: a column of the batch copied (kind, flags, col), or an item the batch
 * evaluator runs (eval, prog, and its tag in flags). */
struct project_src {
    struct exec_vprog prog;
    uint32_t col;
    uint8_t kind;
    uint8_t flags;
    bool eval;
};

/* What output column o takes from batch; ok false when the batch path cannot give it. */
static cn_status project_source(exec_op *oper, const struct exec_batch *batch, uint32_t o, struct project_src *src,
                                bool *ok)
{
    struct project_state *state = PRIV(struct project_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    const uint32_t first = state->keep_input ? batch->n_cols : 0;
    src->eval = false;
    src->col = o;
    src->kind = 0;
    src->flags = 0;
    *ok = true;
    if (o >= first) {
        struct exec_expr program;
        plan_ref object = 0;
        CN_TRY(plan_list_get(ctx->arena, state->items, o - first, &object));
        CN_TRY(exec_object_get(ctx, object, &program, sizeof program));
        CN_TRY(exec_expr_column(&program, &src->col));
        if (src->col >= batch->n_cols) {
            CN_TRY(exec_vprog_open(&program, &src->prog));
            const uint8_t tag = exec_vprog_tag(&src->prog, batch);
            src->eval = true;
            src->kind = EXEC_COL_FIXED8;
            src->flags = (uint8_t)(tag << EXEC_COL_TAG_SHIFT);
            *ok = tag != 0;
            return CN_OK;
        }
    }
    *ok = vector_source(batch, src->col);
    if (*ok) {
        src->kind = exec_col_kind_of(batch, src->col);
        src->flags = exec_col_flags_of(batch, src->col);
    }
    return CN_OK;
}

/* The layout the batch path gives out: the plan's definitions, a cell column narrowed where the batch gives a vector.
 * ok false when some column cannot take its vector. defs is the plan's on return. */
static cn_status project_layout(exec_op *oper, const struct exec_batch *batch, struct exec_col_def *defs, bool *narrow,
                                bool *ok)
{
    const struct exec_batch *out = exec_out(oper);
    uint32_t n = 0;
    CN_TRY(exec_out_defs(exec_op_ctx(oper), oper->node, defs, &n));
    *ok = n == out->n_cols;
    for (uint32_t o = 0; *ok && o < n; o++) {
        struct project_src src;
        CN_TRY(project_source(oper, batch, o, &src, ok));
        if (*ok) *ok = planned_takes(&defs[o], src.kind, src.flags, narrow);
    }
    return CN_OK;
}

/* Lays an empty output batch out as the plan says before the row path fills it. Once the batch path has narrowed a
 * layout, any output slab may carry it: the driver swaps slabs with the operator above. */
static cn_status project_planned(exec_op *oper, struct exec_batch *out)
{
    struct project_state *state = PRIV(struct project_state, oper);
    if (!state->narrowed || out->rows != 0) return CN_OK;
    struct exec_col_def defs[EXEC_COLS_MAX];
    uint32_t n = 0;
    CN_TRY(exec_out_defs(exec_op_ctx(oper), oper->node, defs, &n));
    if (layout_is(out, defs, n)) return CN_OK;
    return exec_batch_init(out, defs, n, out->morsel, out->batch);
}

/* Keep shared dictionary offsets by moving the heap once. Bound each column's share of a row even if a projection
 * takes the same string more than once. */
static bool project_strings(struct exec_batch *batch, uint32_t col, struct exec_batch *out, uint32_t dst,
                            const uint16_t *sel, uint32_t n)
{
    if (batch->heap_used > MEM_SLAB_BYTES - out->heap_start) return false;
    const uint32_t limit = (EXEC_ROW_BYTES_MAX - exec_row_fixed_bytes(out)) / out->n_cols;
    const struct exec_cell *from = exec_col_cells(batch, col);
    struct exec_cell *to = exec_col_cells(out, dst);
    const uint64_t *valid = exec_col_valid(batch, col);
    uint64_t *bits = exec_col_valid(out, dst);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t row = sel ? sel[i] : i;
        if (!(valid[row / 64] >> (row % 64) & 1)) {
            to[i] = (struct exec_cell){0};
            continue;
        }
        if (from[row].tag != FMT_TAG_STRING || from[row].u.len > limit) return false;
        to[i] = from[row];
        to[i].heap_off = out->heap_start + (from[row].heap_off - batch->heap_start);
        bits[i / 64] |= 1ull << (i % 64);
    }
    if (!out->heap_used) {
        memcpy((uint8_t *)out + out->heap_start, (uint8_t *)batch + batch->heap_start, batch->heap_used);
        out->heap_used = batch->heap_used;
    }
    return true;
}

/* Writes the n rows sel lists of batch (its first n rows when sel is nullptr) into the empty out, column by column;
 * ok false when the batch evaluator gives up, with out still without rows. */
static cn_status project_write(exec_op *oper, struct exec_batch *batch, struct exec_batch *out, const uint16_t *sel,
                               uint32_t n, bool *ok)
{
    *ok = true;
    for (uint32_t o = 0; o < out->n_cols; o++) {
        struct project_src src;
        bool take = false;
        CN_TRY(project_source(oper, batch, o, &src, &take));
        if (!take) return CN_ERR_INTERNAL;
        if (src.kind == EXEC_COL_CELL) {
            *ok = project_strings(batch, src.col, out, o, sel, n);
            if (!*ok) return CN_OK;
            continue;
        }
        if (!src.eval) {
            copy_vector(batch, src.col, src.kind, out, o, sel, n);
            continue;
        }
        uint8_t tag = 0;
        if (!exec_vprog_values(&src.prog, batch, sel, n, exec_col_fixed(out, o), exec_col_valid(out, o), &tag)) {
            *ok = false;
            return CN_OK;
        }
    }
    out->rows = (uint16_t)n;
    return CN_OK;
}

/* The batch path: a batch whose columns and items the batch evaluator takes goes out as vectors, the output laid out
 * for them, from the live row state->pos on and as many rows as the output holds (an output row wider than the input's
 * takes several calls). done when rows went out (the call emitted them); otherwise the output is empty and the row
 * path runs. */
static cn_status project_batch(exec_op *oper, struct exec_batch *batch, bool *done)
{
    struct project_state *state = PRIV(struct project_state, oper);
    struct exec_batch *out = exec_out(oper);
    if (state->inl != nullptr || exec_batch_direct(batch) != batch->n_cols || exec_batch_direct(out) != out->n_cols)
        return CN_OK;
    const uint32_t live = exec_live_count(batch);
    if (state->pos >= live) return CN_OK;
    struct exec_col_def defs[EXEC_COLS_MAX];
    bool narrow = false, ok = false;
    CN_TRY(project_layout(oper, batch, defs, &narrow, &ok));
    if (!ok) return CN_OK;
    if (out->rows != 0) return exec_emit(oper);
    if (!layout_is(out, defs, out->n_cols)) CN_TRY(exec_batch_init(out, defs, out->n_cols, out->morsel, out->batch));
    if (narrow) state->narrowed = 1;
    const uint32_t n = live - state->pos < out->capacity ? live - state->pos : out->capacity;
    const uint16_t *rows = batch->has_sel ? exec_batch_sel(batch) + state->pos : nullptr;
    if (!batch->has_sel && n != live) {
        // A part of a batch without a selection: its rows are listed in the output's own selection room, which an
        // output without a selection leaves unused.
        uint16_t *list = exec_batch_sel(out);
        for (uint32_t i = 0; i < n; i++) list[i] = (uint16_t)(state->pos + i);
        rows = list;
    }
    CN_TRY(project_write(oper, batch, out, rows, n, &ok));
    if (!ok) {
        exec_batch_clear(out);
        return project_planned(oper, out);
    }
    state->pos += n;
    *done = true;
    return exec_emit(oper);
}

static cn_status project_push(exec_op *oper, struct exec_batch *batch)
{
    struct project_state *state = PRIV(struct project_state, oper);
    struct exec_batch *out = exec_out(oper);
    uint32_t first = state->keep_input ? batch->n_cols : 0;
    if (first + state->n_items != out->n_cols) return CN_ERR_INTERNAL;
    bool done = false;
    cn_status status = project_batch(oper, batch, &done);
    if (status != CN_OK || done) return status;
    for (; state->pos < exec_live_count(batch); state->pos++) {
        CN_TRY(project_planned(oper, out));
        CN_TRY(project_row(oper, batch, exec_live_row(batch, state->pos), out));
    }
    state->pos = 0;
    return CN_OK;
}

static void project_close(exec_op *oper)
{
    exec_inline_close(PRIV(struct project_state, oper)->inl);
}

static const exec_vtab project_vtab = {project_open, project_push,   nullptr,      exec_no_park,
                                       exec_no_park, exec_no_shrink, project_close};

static cn_status order_exprs(struct exec_ctx *ctx, plan_ref specs, plan_ref *compiled, uint32_t *count)
{
    uint64_t n = 0;
    plan_ref exprs = 0;
    CN_TRY(plan_list_count(ctx->arena, specs, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref ref = 0;
        struct plan_sort_key key;
        CN_TRY(plan_list_get(ctx->arena, specs, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &key, sizeof key));
        CN_TRY(plan_list_append(ctx->arena, &exprs, key.expr));
    }
    return exec_exprs_open(ctx, exprs, compiled, count);
}

/* Only the last requested row and its possible ties need an order key. */
struct limit_state {
    struct pc_array boundary;
    plan_ref keys;
    uint32_t n_keys;
    uint8_t mode;
    uint64_t skip;
    uint64_t limit;
    uint64_t seen;
    uint32_t pos;
};

static cn_status row_count(struct exec_ctx *ctx, plan_ref expr, uint64_t none, uint64_t *out)
{
    *out = none;
    if (expr == 0) return CN_OK;
    val_ref value;
    CN_TRY(eval_once(ctx, expr, &value));
    if (value.tag != FMT_TAG_INTEGER)
        return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ROW_COUNT_NOT_INTEGER, nullptr, 0);
    if (value.u.i < 0) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ROW_COUNT_NEGATIVE, nullptr, 0);
    *out = (uint64_t)value.u.i;
    return CN_OK;
}

static cn_status limit_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct limit_state *state = PRIV(struct limit_state, oper);
    struct plan_node node;
    struct plan_limit params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    if (params.ties) {
        struct plan_sem sem;
        struct plan_sort sort;
        plan_ref child;
        CN_TRY(plan_list_get(ctx->arena, node.children, 0, &child));
        CN_TRY(exec_node_get(ctx, child, &node));
        if (node.op != PLAN_OP_SORT) return CN_ERR_INTERNAL;
        CN_TRY(exec_object_get(ctx, node.params, &sort, sizeof sort));
        CN_TRY(order_exprs(ctx, sort.keys, &state->keys, &state->n_keys));
        CN_TRY(plan_sem_get(ctx->arena, &sem));
        state->mode = sem.cmp_mode ? sem.cmp_mode : VAL_CMP_CYPHER;
        CN_TRY(pc_array_open(&state->boundary, &ctx->run, 1, 0));
    }
    CN_TRY(row_count(ctx, params.skip, 0, &state->skip));
    return row_count(ctx, params.limit, UINT64_MAX, &state->limit);
}

struct tie_sink {
    struct val_sink base;
    struct pc_array *key;
    uint64_t pos;
    bool save, different;
};

static cn_status tie_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    struct tie_sink *sink = (struct tie_sink *)(void *)base;
    if (sink->save) {
        CN_TRY(pc_array_write_run(sink->key, sink->pos, n, bytes));
        sink->pos += n;
        return CN_OK;
    }
    while (n && !sink->different) {
        uint8_t part[256];
        uint32_t take = n < sizeof part ? n : sizeof part;
        if (take > pc_array_size(sink->key) - sink->pos) {
            sink->different = true;
            break;
        }
        CN_TRY(pc_array_read_run(sink->key, sink->pos, take, part));
        sink->different = memcmp(bytes, part, take) != 0;
        sink->pos += take;
        n -= take;
        bytes += take;
    }
    return CN_OK;
}

static cn_status limit_tie(exec_op *oper, struct exec_batch *batch, bool save, bool *keep)
{
    struct limit_state *state = PRIV(struct limit_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct tie_sink sink = {.base = {tie_write}, .key = &state->boundary, .save = save};
    for (uint32_t i = 0; i < state->n_keys && !sink.different; i++) {
        val_ref value;
        CN_TRY(exec_exprs_eval(ctx, state->keys, i, batch, exec_live_row(batch, state->pos), &value));
        exec_mode_value(state->mode, &value);
        CN_TRY(val_key(&value, state->mode, ctx->run.pool, &sink.base));
    }
    *keep = !sink.different && sink.pos == pc_array_size(sink.key);
    return CN_OK;
}

static void limit_close(exec_op *oper)
{
    pc_array_close(&PRIV(struct limit_state, oper)->boundary);
}

static cn_status limit_push(exec_op *oper, struct exec_batch *batch)
{
    struct limit_state *state = PRIV(struct limit_state, oper);
    struct exec_batch *out = exec_out(oper);
    for (; state->pos < exec_live_count(batch); state->pos++, state->seen++) {
        if (state->seen < state->skip) continue;
        const uint64_t index = state->seen - state->skip;
        bool keep = index < state->limit;
        if (state->mode && state->limit && index >= state->limit - 1)
            CN_TRY(limit_tie(oper, batch, keep, &keep));
        if (!keep) {
            exec_input_done(oper);
            break;
        }
        CN_TRY(exec_row_begin_or_emit(oper, out));
        cn_status status = exec_copy_cells(exec_op_ctx(oper), batch, exec_live_row(batch, state->pos), out, 0);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        CN_TRY(exec_row_end_or_emit(oper, out));
    }
    state->pos = 0;
    return CN_OK;
}

static const exec_vtab limit_vtab = {limit_open,   limit_push,     nullptr,      exec_no_park,
                                     exec_no_park, exec_no_shrink, limit_close};

/* Sort and TopK: one sorter keyed by the keys' normalized values; the payload is the row. A combining Sort's payload
 * is a flags byte, the u16 length of the AggFanout state, the state, then the other columns' encoding, or when that
 * would pass the sorter's combining bound, its offset (u64) and length (u32) in a side stream. A row whose key passes
 * the window is kept whole in the long rows' stream, and the output merges those rows with the sorter's. */
enum : uint32_t { SORT_KEY_ROOM = EXEC_KEY_WINDOW + 8, SORT_PAYLOAD_ROOM = MEM_SLAB_BYTES - SORT_KEY_ROOM };
/* A limited sort's heap occupies the last three quarters of the key room. Keys past HEAP_AT end the heap. */
enum : uint32_t {
    HEAP_KEY_MAX = 192,
    HEAP_SLOT = HEAP_KEY_MAX + 1,
    HEAP_AT = EXEC_KEY_WINDOW / 4,
    HEAP_SLOTS = (SORT_KEY_ROOM - HEAP_AT) / HEAP_SLOT,
    HEAP_FIXED_KEYS = (SORT_KEY_ROOM - HEAP_AT - HEAP_SLOTS * HEAP_SLOT) / 8
};
static_assert(HEAP_FIXED_KEYS >= 1);
/* One entry per plain sort key. */
struct heap_key {
    uint32_t col;
    uint8_t descending;
    uint8_t pad[3];
};
static_assert(sizeof(struct heap_key) == 8);
enum : uint8_t { SORT_INPUT, SORT_FINISHING, SORT_OUTPUT, SORT_DONE };

uint64_t exec_sort_test_input_parks = 0;
enum : uint8_t { COMBINE_SIDE = 1, COMBINE_STATE = 2 };
enum : uint32_t { COMBINE_HEAD = 3, COMBINE_REF = 12, SIDE_BUF = 4096 };
static_assert(sizeof(struct tmp_stream) <= SIDE_BUF && SIDE_BUF + EXEC_ROW_ENC_MAX <= MEM_SLAB_BYTES);
static_assert(COMBINE_HEAD + EXEC_FANOUT_STATE_MAX + COMBINE_REF <= SORT_COMBINE_MAX);
/* The long rows of a Sort, the ones whose key passes the window: each one's whole key, then its payload, in a temp
 * stream, and one long_rec per row in order. They sit in the side slab after its stream; two keys are compared through
 * the halves of the slab's buffer. */
enum : uint32_t {
    LONG_AT = ((uint32_t)sizeof(struct tmp_stream) + 7) / 8 * 8,
    LONG_CHUNK = (MEM_SLAB_BYTES - SIDE_BUF) / 2
};
struct long_rec {
    uint64_t key_at; /* in rows; the payload follows the key */
    uint64_t key_len;
    uint64_t seq;
    uint32_t pay_len;
    uint32_t pad;
};
struct long_rows {
    struct tmp_stream rows;
    struct pc_array order; /* the long_rec of every long row; sorted by key then seq once output starts */
    uint64_t n;
    uint64_t next;    /* the next long row of order to output */
    uint32_t key_len; /* the sorter record held back: its key at the record slab's start, its payload after */
    uint32_t payload_len;
    bool open;
    bool sorted;
    bool pending;
    bool sorter_done;
};
static_assert(LONG_AT + sizeof(struct long_rows) <= SIDE_BUF);
static_assert(SIDE_BUF + SORT_PAYLOAD_ROOM + SORT_COMBINE_MAX <= MEM_SLAB_BYTES);

struct sort_state {
    struct sorter sorter;
    struct exec_radix *run;
    plan_ref keys;  /* compiled key expressions */
    plan_ref specs; /* the plan_sort_key list */
    plan_ref combine_items;
    /* A stream (combine's rows, or the references a unique or limited sorter holds), the long rows, then a buffer. */
    mem_slab side;
    mem_slab record; /* the key and payload being built: a key expression's store reads reuse the worker's scratch */
    uint8_t *heap;
    uint32_t heap_cap;
    uint32_t heap_len;
    uint64_t seq;
    uint64_t left; /* the limit, less the rows the merge of long rows has given */
    uint32_t n_keys;
    uint32_t n_combine;
    uint32_t order_key; /* a combining Sort's ORDER key, already normalized */
    uint32_t pos;
    uint32_t n_cols;
    uint8_t mode;
    bool parked;
    bool combine;
    bool unique;
    bool drops;         /* unique or limit: records can go without being output */
    uint8_t heap_fixed; /* every slot in the heap carries its key's integer values, in the heap_key table's columns */
};
static_assert(sizeof(struct sort_state) <= sizeof(((exec_op *)nullptr)->priv));

/* The long rows of a Sort, in the side slab, which holds them once a key passes the window. */
static struct long_rows *long_of(const struct sort_state *state)
{
    return (struct long_rows *)((uint8_t *)state->side.ptr + LONG_AT);
}

struct combined {
    uint8_t flags;
    uint32_t state_len;
    const uint8_t *state;
    cn_slice rest;
};

static cn_status combined_view(struct exec_ctx *ctx, const uint8_t *payload, uint32_t len, struct combined *out)
{
    *out = (struct combined){0};
    if (len < COMBINE_HEAD) return bad_row(ctx);
    out->flags = payload[0];
    out->state_len = (uint32_t)payload[1] | (uint32_t)payload[2] << 8;
    if (out->state_len > len - COMBINE_HEAD) return bad_row(ctx);
    out->state = payload + COMBINE_HEAD;
    out->rest = (cn_slice){out->state + out->state_len, len - COMBINE_HEAD - out->state_len};
    return CN_OK;
}

/* The other columns' encoding of a combining record, read back from the side stream when it lives there. */
static cn_status combined_row(exec_op *oper, const struct combined *rec, cn_slice *row)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    *row = (cn_slice){0};
    if (!(rec->flags & COMBINE_SIDE)) {
        *row = rec->rest;
        return CN_OK;
    }
    base_cursor cur = {rec->rest.ptr, rec->rest.ptr + rec->rest.len};
    uint64_t offset = 0;
    uint32_t len = 0;
    if (!base_rd_u64le(&cur, &offset) || !base_rd_u32le(&cur, &len) || cur.p != cur.end || len > EXEC_ROW_ENC_MAX ||
        state->side.ptr == nullptr)
        return bad_row(ctx);
    uint8_t *buf = (uint8_t *)state->side.ptr + SIDE_BUF;
    for (uint32_t got = 0; got < len;) {
        uint32_t n = 0;
        CN_TRY(tmp_stream_read_at(state->side.ptr, offset + got, buf + got, len - got, &n));
        if (n == 0) return bad_row(ctx);
        got += n;
    }
    *row = (cn_slice){buf, len};
    return CN_OK;
}

/* Two records of one AggFanout group: the fixed states merge into acc, and next's references go with it. */
// cppcheck-suppress constParameterCallback ; the sort_combine_fn signature
// NOLINTNEXTLINE(readability-non-const-parameter): the sorter's combine type
static cn_status sort_combine(void *combine_ctx, uint8_t *acc, uint32_t *acc_len, const uint8_t *next,
                              uint32_t next_len)
{
    exec_op *oper = combine_ctx;
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct combined into;
    struct combined from;
    cn_slice row;
    CN_TRY(combined_view(ctx, acc, *acc_len, &into));
    CN_TRY(combined_view(ctx, next, next_len, &from));
    if (!(into.flags & from.flags & COMBINE_STATE) || into.state_len != from.state_len) return bad_row(ctx);
    CN_TRY(exec_agg_merge(ctx, state->combine_items, state->n_combine, acc + COMBINE_HEAD, from.state));
    CN_TRY(combined_row(oper, &from, &row));
    return cells_decode(ctx, nullptr, state->n_cols, UINT32_MAX, row);
}

static cn_status object_new(struct exec_ctx *ctx, const void *bytes, uint32_t n, plan_ref *out)
{
    void *pinned = nullptr;
    CN_TRY(plan_arena_alloc(ctx->arena, n, out));
    CN_TRY(plan_arena_pin(ctx->arena, *out, &pinned));
    memcpy(pinned, bytes, n);
    plan_arena_unpin(ctx->arena, *out);
    return CN_OK;
}

/* Distinct is a unique Sort on its keys, ascending; with no keys, on every column of its row. */
static cn_status distinct_keys(struct exec_ctx *ctx, const struct plan_node *node, plan_ref *keys)
{
    struct plan_distinct distinct;
    uint64_t n = 0;
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, node->params, cached));
    if (cached[0] != 0) {
        *keys = cached[0];
        return CN_OK;
    }
    CN_TRY(exec_object_get(ctx, node->params, &distinct, sizeof distinct));
    CN_TRY(plan_list_count(ctx->arena, distinct.keys, &n));
    bool whole_row = n == 0;
    if (whole_row) CN_TRY(plan_list_count(ctx->arena, node->columns, &n));
    for (uint64_t i = 0; i < n; i++) {
        struct plan_sort_key key = {0};
        const struct plan_expr column = {.kind = PLAN_EXPR_COLUMN, .arg = i};
        plan_ref object = 0;
        if (whole_row)
            CN_TRY(object_new(ctx, &column, sizeof column, &key.expr));
        else
            CN_TRY(plan_list_get(ctx->arena, distinct.keys, i, &key.expr));
        CN_TRY(object_new(ctx, &key, sizeof key, &object));
        CN_TRY(plan_list_append(ctx->arena, keys, object));
    }
    return exec_compiled_put(ctx, node->params, *keys, n);
}

/* Resolve plain sort columns once for the input batch, including unlimited sorts. */
static cn_status sort_columns(exec_op *oper, const struct exec_batch *batch, struct heap_key *table, bool *plain)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    *plain = false;
    if (state->mode != VAL_CMP_CYPHER || state->n_keys == 0 || state->n_keys > HEAP_FIXED_KEYS) return CN_OK;
    for (uint32_t i = 0; i < state->n_keys; i++) {
        plan_ref object = 0;
        plan_ref ref = 0;
        struct exec_expr program;
        struct plan_sort_key spec;
        uint32_t col = UINT32_MAX;
        CN_TRY(plan_list_get(ctx->arena, state->keys, i, &object));
        CN_TRY(exec_object_get(ctx, object, &program, sizeof program));
        CN_TRY(exec_expr_column(&program, &col));
        if (col >= exec_batch_direct(batch)) return CN_OK;
        CN_TRY(plan_list_get(ctx->arena, state->specs, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &spec, sizeof spec));
        table[i] = (struct heap_key){.col = col, .descending = spec.descending};
    }
    *plain = true;
    return CN_OK;
}

/* The heap's top key as plain text: a string rank with no escaped byte. */
static bool heap_text(const uint8_t *top, cn_slice *text)
{
    if (top[0] < 3 || top[1] != FMT_RANK_STRING || memchr(top + 2, 0, top[0] - 3)) return false;
    *text = (cn_slice){top + 2, top[0] - 3u};
    return true;
}

cn_status exec_top_threshold(exec_op *oper, struct exec_threshold *limit)
{
    const struct sort_state *state = PRIV(struct sort_state, oper);
    if (!state->heap || state->heap_len != state->heap_cap) return CN_OK;
    struct heap_key keys[HEAP_FIXED_KEYS];
    bool plain = false;
    CN_TRY(sort_columns(oper, exec_out(oper), keys, &plain));
    if (!plain) return CN_OK;
    const uint8_t *top = state->heap;
    if (state->heap_fixed) {
        memcpy(&limit->integer, top + HEAP_SLOT - 8 * state->n_keys, 8);
        limit->descending = keys[0].descending != 0;
    } else if (state->n_keys != 1 || keys[0].descending || !heap_text(top, &limit->text)) return CN_OK;
    limit->col = keys[0].col;
    return CN_OK;
}

static cn_status sort_open_op(exec_op *oper, struct exec_ctx *ctx)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct plan_node node;
    struct plan_sort params = {0};
    struct plan_sem sem;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    if (node.op == PLAN_OP_DISTINCT) {
        CN_TRY(distinct_keys(ctx, &node, &params.keys));
        node.flags = PLAN_NODE_SORT_UNIQUE;
    } else {
        CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    }
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    state->mode = sem.cmp_mode != 0 ? sem.cmp_mode : VAL_CMP_CYPHER;
    state->specs = params.keys;
    state->combine = (node.flags & PLAN_NODE_SORT_COMBINE) != 0;
    // Groups and distinct rows are told apart by the grouping mode; only an ORDER BY orders by value.
    if (state->combine || (node.flags & PLAN_NODE_SORT_UNIQUE) != 0) state->mode = exec_group_mode(state->mode);
    uint64_t n_cols = 0;
    CN_TRY(plan_list_count(ctx->arena, node.columns, &n_cols));
    state->n_cols = (uint32_t)n_cols;
    if (state->combine) CN_TRY(exec_agg_layout(ctx, params.combine, &state->combine_items, &state->n_combine));
    uint64_t limit = UINT64_MAX;
    if (node.flags & PLAN_NODE_SORT_LIMIT || node.op == PLAN_OP_TOP_K)
        CN_TRY(row_count(ctx, params.limit, UINT64_MAX, &limit));
    CN_TRY(order_exprs(ctx, params.keys, &state->keys, &state->n_keys));
    const uint32_t n_keys = state->n_keys;
    state->order_key = UINT32_MAX;
    if (state->combine) {
        if (n_keys < PLAN_FANOUT_STATE) return CN_ERR_INTERNAL;
        state->order_key = n_keys - (PLAN_FANOUT_STATE - PLAN_FANOUT_ORDER);
    }
    bool unique = (node.flags & PLAN_NODE_SORT_UNIQUE) != 0;
    state->drops = unique || limit != UINT64_MAX;
    state->unique = unique;
    state->left = limit;
    struct sort_spec spec = {.slabs = SORT_SLABS_LONG_MIN,
                             .prefix_len = SORT_PREFIX_MAX,
                             .share = oper->slabs_extra,
                             .long_keys = true,
                             .limit = limit,
                             .unique = unique,
                             .combine = state->combine ? sort_combine : nullptr,
                             .combine_ctx = oper};
    CN_TRY(exec_op_slab(oper, &state->record));
    if (!state->combine && !unique && limit >= 1 && limit <= HEAP_SLOTS) {
        state->heap = (uint8_t *)state->record.ptr + HEAP_AT;
        state->heap_cap = (uint32_t)limit;
        state->heap_fixed = 1;
    }
    return sort_open(&state->sorter, &ctx->run, &spec);
}

static cn_status long_open(exec_op *oper);

/* The key's bytes as they pass: the first window in buf; past it, all of them in the long rows' stream, as the key of a
 * long row. A descending key's bytes are inverted, which reverses the order of prefix-free keys. */
struct key_sink {
    struct val_sink base;
    exec_op *oper;
    uint8_t *buf;
    uint32_t len;
    uint64_t total;
    bool spilled;
    bool invert;
};

static cn_status key_put(struct key_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct sort_state *state = PRIV(struct sort_state, sink->oper);
    if (!sink->spilled && n <= EXEC_KEY_WINDOW - sink->len) {
        memcpy(sink->buf + sink->len, bytes, n);
        sink->len += n;
    } else {
        if (!sink->spilled) {
            CN_TRY(long_open(sink->oper));
            CN_TRY(tmp_stream_append(&long_of(state)->rows, (cn_slice){sink->buf, sink->len}));
            sink->spilled = true;
        }
        CN_TRY(tmp_stream_append(&long_of(state)->rows, (cn_slice){bytes, n}));
    }
    sink->total += n;
    return CN_OK;
}

static cn_status key_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct key_sink *key = (struct key_sink *)sink;
    while (n > 0) {
        uint8_t chunk[512];
        uint32_t part = n < sizeof chunk ? n : (uint32_t)sizeof chunk;
        const uint8_t *src = bytes;
        if (key->invert) {
            for (uint32_t i = 0; i < part; i++) chunk[i] = (uint8_t)~bytes[i];
            src = chunk;
        }
        CN_TRY(key_put(key, src, part));
        bytes += part;
        n -= part;
    }
    return CN_OK;
}

/* The concatenated keys of row, in the sorter's form; *len is the whole key's length, past the window when the row is
 * a long row. */
static cn_status sort_key(exec_op *oper, const struct exec_batch *batch, uint32_t row, const struct heap_key *keys,
                          uint8_t *buf, uint64_t *len)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct key_sink sink = {{key_write}, oper, buf, 0, 0, false, false};
    for (uint32_t i = 0; i < state->n_keys; i++) {
        plan_ref ref = 0;
        struct plan_sort_key spec;
        val_ref value;
        if (keys) {
            exec_cell_get(batch, keys[i].col, row, &value);
            sink.invert = keys[i].descending != 0;
        } else {
            CN_TRY(plan_list_get(ctx->arena, state->specs, i, &ref));
            CN_TRY(exec_object_get(ctx, ref, &spec, sizeof spec));
            CN_TRY(exec_exprs_eval(ctx, state->keys, i, batch, row, &value));
            sink.invert = spec.descending != 0;
        }
        if (i == state->order_key) {
            struct fn_text order;
            CN_TRY(fn_text_open(&order, ctx, &value));
            if (!order.large) {
                CN_TRY(key_write(&sink.base, order.bytes, (uint32_t)order.len));
            } else {
                for (uint64_t at = 0; at < order.len;) {
                    uint8_t bytes[2048];
                    uint32_t n = order.len - at < sizeof bytes ? (uint32_t)(order.len - at) : sizeof bytes;
                    CN_TRY(fn_text_at(&order, at, bytes, n));
                    CN_TRY(key_write(&sink.base, bytes, n));
                    at += n;
                }
            }
        } else {
            exec_mode_value(state->mode, &value);
            CN_TRY(val_key(&value, state->mode, ctx->run.pool, &sink.base));
        }
    }
    *len = sink.total;
    return CN_OK;
}

/* Adds or removes the sorter's own reference on each temp large value of an encoded row. */
static void payload_refs(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t row, uint32_t n_cols, bool add)
{
    for (uint32_t col = 0; col < n_cols; col++) (void)exec_cell_refs(ctx, batch, col, row, add);
}

/* The slab's stream, made on first use. */
static cn_status side_open(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    if (state->side.ptr != nullptr) return CN_OK;
    CN_TRY(exec_op_slab(oper, &state->side));
    memset((uint8_t *)state->side.ptr + LONG_AT, 0, sizeof(struct long_rows));
    cn_status status = tmp_stream_create(&exec_op_ctx(oper)->run, TMP_REWINDABLE, state->side.ptr);
    if (status == CN_OK) return CN_OK;
    exec_op_slab_put(oper, state->side);
    state->side = (mem_slab){0};
    return status;
}

static uint64_t long_count(const struct sort_state *state)
{
    return state->side.ptr == nullptr ? 0 : long_of(state)->n;
}

/* Opens the long rows' stream and the offsets of their ends, when the first key passes the window. */
static cn_status long_open(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    CN_TRY(side_open(oper));
    struct long_rows *lr = long_of(state);
    if (lr->open) return CN_OK;
    CN_TRY(pc_array_open(&lr->order, &ctx->run, sizeof(struct long_rec), PC_HINT_GROW));
    cn_status status = tmp_stream_create(&ctx->run, TMP_REWINDABLE, &lr->rows);
    if (status != CN_OK) {
        pc_array_close(&lr->order);
        return status;
    }
    lr->open = true;
    return CN_OK;
}

/* A long row's payload after its key, which is the stream's last key_len bytes; its record goes to order. */
static cn_status long_add(exec_op *oper, const uint8_t *payload, uint32_t payload_len, uint64_t key_len)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct long_rows *lr = long_of(state);
    const struct long_rec rec = {
        .key_at = lr->rows.length - key_len, .key_len = key_len, .seq = state->seq, .pay_len = payload_len};
    CN_TRY(tmp_stream_append(&lr->rows, (cn_slice){payload, payload_len}));
    CN_TRY(pc_array_set(&lr->order, lr->n, &rec));
    lr->n++;
    return CN_OK;
}

/* len bytes of stream from offset, in as many reads as the stream gives. */
static cn_status stream_read(struct tmp_stream *stream, uint64_t offset, uint8_t *dst, uint32_t len)
{
    for (uint32_t got = 0; got < len;) {
        uint32_t n = 0;
        CN_TRY(tmp_stream_read_at(stream, offset + got, dst + got, len - got, &n));
        if (n == 0) return CN_ERR_INTERNAL;
        got += n;
    }
    return CN_OK;
}

/* Two long rows in order: memcmp of their keys' common bytes, then the shorter key first, then the smaller seq; *same
 * when the keys are equal. A read serves LONG_CHUNK bytes of each key, so the stream's cache is refilled twice a
 * chunk and not at every byte compared. */
static cn_status long_order(struct sort_state *state, const struct long_rec *a, const struct long_rec *b, int *cmp,
                            bool *same)
{
    struct long_rows *lr = long_of(state);
    uint8_t *chunk_a = (uint8_t *)state->side.ptr + SIDE_BUF;
    uint8_t *chunk_b = chunk_a + LONG_CHUNK;
    const uint64_t common = a->key_len < b->key_len ? a->key_len : b->key_len;
    *same = false;
    for (uint64_t pos = 0; pos < common;) {
        const uint32_t part = (uint32_t)(common - pos < LONG_CHUNK ? common - pos : LONG_CHUNK);
        CN_TRY(stream_read(&lr->rows, a->key_at + pos, chunk_a, part));
        CN_TRY(stream_read(&lr->rows, b->key_at + pos, chunk_b, part));
        const int diff = memcmp(chunk_a, chunk_b, part);
        if (diff != 0) {
            *cmp = diff < 0 ? -1 : 1;
            return CN_OK;
        }
        pos += part;
    }
    *same = a->key_len == b->key_len;
    *cmp = !*same ? (a->key_len < b->key_len ? -1 : 1) : a->seq < b->seq ? -1 : 1;
    return CN_OK;
}

/* A heap sort of order, which needs its records by position only. */
static cn_status order_sift(struct sort_state *state, uint64_t root, uint64_t size)
{
    struct long_rows *lr = long_of(state);
    struct long_rec top;
    CN_TRY(pc_array_get(&lr->order, root, &top));
    for (uint64_t child = 0; (child = 2 * root + 1) < size; root = child) {
        struct long_rec big, right;
        int cmp = 0;
        bool same = false;
        CN_TRY(pc_array_get(&lr->order, child, &big));
        if (child + 1 < size) {
            CN_TRY(pc_array_get(&lr->order, child + 1, &right));
            CN_TRY(long_order(state, &right, &big, &cmp, &same));
            if (cmp > 0) {
                big = right;
                child++;
            }
        }
        CN_TRY(long_order(state, &big, &top, &cmp, &same));
        if (cmp <= 0) break;
        CN_TRY(pc_array_set(&lr->order, root, &big));
    }
    return pc_array_set(&lr->order, root, &top);
}

static cn_status order_sort(struct sort_state *state)
{
    struct long_rows *lr = long_of(state);
    for (uint64_t root = lr->n / 2; root-- > 0;) CN_TRY(order_sift(state, root, lr->n));
    for (uint64_t size = lr->n; size-- > 1;) {
        struct long_rec first, last;
        CN_TRY(pc_array_get(&lr->order, 0, &first));
        CN_TRY(pc_array_get(&lr->order, size, &last));
        CN_TRY(pc_array_set(&lr->order, size, &first));
        CN_TRY(pc_array_set(&lr->order, 0, &last));
        CN_TRY(order_sift(state, 0, size));
    }
    return CN_OK;
}

/* Whether the sorter record held back goes before the long row rec. A sorter key is shorter than any long key, so one
 * that is a prefix of the long key goes first. */
static cn_status pending_first(struct sort_state *state, const struct long_rec *rec, bool *first)
{
    struct long_rows *lr = long_of(state);
    uint8_t *chunk = (uint8_t *)state->side.ptr + SIDE_BUF;
    *first = true;
    for (uint32_t pos = 0; pos < lr->key_len;) {
        const uint32_t part = lr->key_len - pos < LONG_CHUNK ? lr->key_len - pos : LONG_CHUNK;
        CN_TRY(stream_read(&lr->rows, rec->key_at + pos, chunk, part));
        const int diff = memcmp((const uint8_t *)state->record.ptr + pos, chunk, part);
        if (diff != 0) {
            *first = diff < 0;
            return CN_OK;
        }
        pos += part;
    }
    return CN_OK;
}

static cn_status combined_append(exec_op *oper, struct exec_batch *out, cn_slice payload);

/* The output of a Sort with long rows: the sorter's records and the long rows, each in order, merged by key. A record
 * is decoded into out only while out has room for a row. */
static cn_status merge_output(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    struct long_rows *lr = long_of(state);
    if (!lr->sorted) {
        CN_TRY(tmp_stream_seal(&lr->rows));
        CN_TRY(order_sort(state));
        lr->sorted = true;
    }
    while (state->left > 0) {
        if (!exec_batch_room(out)) return exec_emit(oper);
        if (!lr->pending && !lr->sorter_done) {
            cn_slice key;
            cn_slice payload;
            cn_status status = sort_next(&state->sorter, &key, &payload);
            if (status == CN_EOF) {
                lr->sorter_done = true;
            } else {
                CN_TRY(status);
                if (key.len > EXEC_KEY_WINDOW || payload.len > SORT_PAYLOAD_ROOM) return CN_ERR_INTERNAL;
                memcpy(state->record.ptr, key.ptr, key.len);
                memcpy((uint8_t *)state->record.ptr + SORT_KEY_ROOM, payload.ptr, payload.len);
                lr->key_len = (uint32_t)key.len;
                lr->payload_len = (uint32_t)payload.len;
                lr->pending = true;
            }
        }
        const bool have_long = lr->next < lr->n;
        if (!lr->pending && !have_long) break;
        struct long_rec rec = {0};
        if (have_long) CN_TRY(pc_array_get(&lr->order, lr->next, &rec));
        if (have_long && state->unique && lr->next > 0) {
            // A unique Sort gives one row per key: a long row with the key of the one before it goes.
            struct long_rec before;
            int cmp = 0;
            bool same = false;
            CN_TRY(pc_array_get(&lr->order, lr->next - 1, &before));
            CN_TRY(long_order(state, &before, &rec, &cmp, &same));
            if (same) {
                lr->next++;
                continue;
            }
        }
        bool from_sorter = lr->pending;
        if (lr->pending && have_long) CN_TRY(pending_first(state, &rec, &from_sorter));
        if (from_sorter) {
            cn_slice payload = {(uint8_t *)state->record.ptr + SORT_KEY_ROOM, lr->payload_len};
            if (state->combine) CN_TRY(combined_append(oper, out, payload));
            else CN_TRY(exec_row_decode_append(ctx, out, payload));
            lr->pending = false;
        } else {
            uint8_t *buf = (uint8_t *)state->side.ptr + SIDE_BUF;
            if (rec.pay_len > SORT_PAYLOAD_ROOM) return CN_ERR_INTERNAL;
            if (state->combine) {
                if (rec.pay_len > SORT_COMBINE_MAX) return CN_ERR_CORRUPT_TEMP;
                buf += SORT_PAYLOAD_ROOM;
            }
            CN_TRY(stream_read(&lr->rows, rec.key_at + rec.key_len, buf, rec.pay_len));
            if (state->combine) CN_TRY(combined_append(oper, out, (cn_slice){buf, rec.pay_len}));
            else CN_TRY(exec_row_decode_append(ctx, out, (cn_slice){buf, rec.pay_len}));
            lr->next++;
        }
        if (!state->combine && !state->drops) payload_refs(ctx, out, out->rows - 1u, exec_batch_phys(out), false);
        state->left--;
    }
    oper->phase = SORT_DONE;
    return CN_EOF;
}

/* A sorter that may drop records holds row's references until it closes, listed in its stream: an output record's
 * cells take their own. */
static cn_status ref_hold(exec_op *oper, const val_ref *value)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (!exec_lob_is_temp(&ctx->run, value)) return CN_OK;
    CN_TRY(side_open(oper));
    CN_TRY(tmp_stream_append(state->side.ptr, (cn_slice){value->u.raw, sizeof(lob_loc)}));
    (void)exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)value->u.raw);
    return CN_OK;
}

static cn_status refs_hold(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    for (uint32_t col = 0; col < exec_batch_phys(batch); col++) {
        val_ref value;
        exec_cell_phys_get(batch, col, row, &value);
        if (col < exec_batch_direct(batch) || value.tag != FMT_TAG_BYTES) {
            CN_TRY(ref_hold(oper, &value));
            continue;
        }
        struct exec_ov_iter iter; /* an inline overflow body: the values it names */
        CN_TRY(exec_ov_open(exec_op_ctx(oper), batch, row, &iter));
        for (uint32_t at_col = 0;;) {
            cn_status status = exec_ov_next(&iter, &at_col, &value);
            if (status == CN_EOF) break;
            CN_TRY(status);
            CN_TRY(ref_hold(oper, &value));
        }
    }
    return CN_OK;
}

/* Drops the references refs_hold listed; one the list cannot be read back for stays until the statement ends. */
static void refs_release(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct tmp_stream *list = state->side.ptr;
    struct tmp_reader reader;
    if (!list->sealed && tmp_stream_seal(list) != CN_OK) return;
    if (tmp_reader_open(list, &reader) != CN_OK) return;
    for (;;) {
        lob_loc loc;
        uint32_t got = 0;
        if (tmp_stream_read(&reader, (uint8_t *)&loc, sizeof loc, &got) != CN_OK || got != sizeof loc) break;
        exec_lob_unref(ctx->lobs, &loc);
    }
    tmp_reader_close(&reader);
}

/* A combining record of row into out, which has SORT_PAYLOAD_ROOM bytes. */
static cn_status combine_payload(exec_op *oper, const struct exec_batch *batch, uint32_t row, uint8_t *out,
                                 uint32_t *len)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint32_t last = batch->n_cols - 1;
    uint32_t state_len = 0;
    uint32_t row_len = 0;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref packed;
    CN_TRY(exec_cell_read(ctx, batch, last, row, buf, &packed));
    out[0] = 0;
    if (packed.tag != FMT_TAG_NULL) {
        CN_TRY(exec_value_bytes(ctx, &packed, out + COMBINE_HEAD, EXEC_FANOUT_STATE_MAX, &state_len));
        out[0] = COMBINE_STATE;
    }
    out[1] = (uint8_t)state_len;
    out[2] = (uint8_t)(state_len >> 8);
    uint8_t *rest = out + COMBINE_HEAD + state_len;
    /* A wide row's state stays in its overflow body too; the output leaves that stale copy out. */
    uint32_t n_cells = last < exec_batch_direct(batch) ? last : exec_batch_phys(batch);
    CN_TRY(cells_encode(batch, row, n_cells, rest, SORT_PAYLOAD_ROOM - COMBINE_HEAD - state_len, &row_len));
    *len = COMBINE_HEAD + state_len + row_len;
    if (*len <= SORT_COMBINE_MAX) return CN_OK;
    CN_TRY(side_open(oper));
    struct tmp_stream *side = state->side.ptr;
    uint64_t offset = side->length;
    CN_TRY(tmp_stream_append(side, (cn_slice){rest, row_len}));
    base_wcursor cur = {rest, rest + COMBINE_REF};
    if (!base_wr_u64le(&cur, offset) || !base_wr_u32le(&cur, row_len)) return CN_ERR_INTERNAL;
    out[0] |= COMBINE_SIDE;
    *len = COMBINE_HEAD + state_len + COMBINE_REF;
    return CN_OK;
}

/* The sorter's order on whole keys: memcmp of the common bytes, then the shorter key first. */
static int key_order(const uint8_t *a, uint32_t a_len, const uint8_t *b, uint32_t b_len)
{
    uint32_t common = a_len < b_len ? a_len : b_len;
    int cmp = memcmp(a, b, common);
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    return a_len == b_len ? 0 : (a_len < b_len ? -1 : 1);
}

static int slot_order(const uint8_t *a, const uint8_t *b)
{
    return key_order(a + 1, a[0], b + 1, b[0]);
}

static void heap_up(uint8_t *slots, uint32_t idx)
{
    uint8_t tmp[HEAP_SLOT];
    while (idx > 0) {
        uint32_t parent = (idx - 1) / 2;
        uint8_t *child = slots + (size_t)idx * HEAP_SLOT;
        uint8_t *up = slots + (size_t)parent * HEAP_SLOT;
        if (slot_order(child, up) <= 0) return;
        memcpy(tmp, up, HEAP_SLOT);
        memcpy(up, child, HEAP_SLOT);
        memcpy(child, tmp, HEAP_SLOT);
        idx = parent;
    }
}

static void heap_down(uint8_t *slots, uint32_t n, uint32_t idx)
{
    uint8_t tmp[HEAP_SLOT];
    for (;;) {
        uint32_t child = 2 * idx + 1;
        if (child >= n) return;
        uint8_t *top = slots + (size_t)idx * HEAP_SLOT;
        if (child + 1 < n && slot_order(slots + (size_t)(child + 1) * HEAP_SLOT, slots + (size_t)child * HEAP_SLOT) > 0)
            child++;
        uint8_t *down = slots + (size_t)child * HEAP_SLOT;
        if (slot_order(top, down) >= 0) return;
        memcpy(tmp, top, HEAP_SLOT);
        memcpy(top, down, HEAP_SLOT);
        memcpy(down, tmp, HEAP_SLOT);
        idx = child;
    }
}

/* Writes a key into a slot; its integer values go in the slot's tail when the row has them and they fit, else the
 * heap's slots no longer all carry values. */
static void heap_slot_set(struct sort_state *state, uint8_t *slot, const uint8_t *key, uint32_t key_len,
                          const int64_t *values)
{
    const uint32_t tail = 8 * state->n_keys;
    slot[0] = (uint8_t)key_len;
    memcpy(slot + 1, key, key_len);
    if (values == nullptr || 1 + key_len > HEAP_SLOT - tail) {
        state->heap_fixed = 0;
        return;
    }
    memcpy(slot + HEAP_SLOT - tail, values, tail);
}

/* Whether the row with key goes to the sorter. A plain limited sort keeps the limit smallest keys so far in its heap:
 * once the heap is full, a key at least as large as the largest one has that many rows before it, and its seq is
 * larger, so it is not among the output. Keys longer than a slot are always kept. */
static bool heap_keep(struct sort_state *state, const uint8_t *key, uint32_t key_len, const int64_t *values)
{
    if (key_len > HEAP_AT) {
        state->heap = nullptr;
        state->heap_fixed = 0;
    }
    if (state->heap == nullptr || key_len > HEAP_KEY_MAX) return true;
    uint8_t *slots = state->heap;
    if (state->heap_len < state->heap_cap) {
        heap_slot_set(state, slots + (size_t)state->heap_len * HEAP_SLOT, key, key_len, values);
        heap_up(slots, state->heap_len);
        state->heap_len++;
        return true;
    }
    if (key_order(key, key_len, slots + 1, slots[0]) >= 0) return false;
    heap_slot_set(state, slots, key, key_len, values);
    heap_down(slots, state->heap_cap, 0);
    return true;
}

static void heap_release(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    state->heap = nullptr;
    state->heap_cap = 0;
    state->heap_len = 0;
    state->heap_fixed = 0;
}

/* A full integer heap can reject rows straight from the batch vectors. */
static bool heap_vectors(struct exec_batch *batch, const struct sort_state *state, struct heap_key *keys,
                         uint64_t **cols, uint64_t **valid)
{
    if (state->heap == nullptr || !state->heap_fixed) return false;
    for (uint32_t i = 0; i < state->n_keys; i++) {
        const uint32_t col = keys[i].col;
        if (col >= exec_batch_direct(batch) || exec_col_kind_of(batch, col) != EXEC_COL_FIXED8 ||
            exec_col_flags_of(batch, col) != (uint8_t)(FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT))
            return false;
        cols[i] = exec_col_fixed(batch, col);
        valid[i] = exec_col_valid(batch, col);
    }
    return true;
}

static_assert(sizeof(struct exec_radix) <= MEM_SLAB_BYTES);

/* Reserve both sides before consuming input. A refused slab sends the buffered rows to the spilling operator. */
static cn_status radix_page(exec_op *oper, void **out)
{
    if (!exec_op_grow(oper, 1)) return CN_OK;
    mem_slab slab;
    cn_status status = exec_op_slab(oper, &slab);
    if (status == CN_ERR_NO_GRANT) return CN_OK;
    CN_TRY(status);
    *out = slab.ptr;
    return CN_OK;
}

cn_status exec_radix_room(exec_op *oper, struct exec_radix **run, uint32_t n, bool *fits)
{
    *fits = false;
    if (!*run) {
        if (!exec_single_stage(oper)) return CN_OK;
        void *page = nullptr;
        CN_TRY(radix_page(oper, &page));
        if (!page) return CN_OK;
        *run = memset(page, 0, sizeof **run);
    }
    struct exec_radix *r = *run;
    if (r->rows + n > r->pages * EXEC_PAIRS) {
        if (r->pages == EXEC_PAIR_PAGES) return CN_OK;
        for (uint32_t i = 0; i < 2; i++) {
            void *page = nullptr;
            CN_TRY(radix_page(oper, &page));
            if (!page) return CN_OK;
            r->page[i][r->pages] = page;
        }
        r->pages++;
    }
    *fits = true;
    return CN_OK;
}

void exec_radix_close(exec_op *oper, struct exec_radix **run)
{
    if (!*run) return;
    for (uint32_t i = 0; i < 2; i++)
        for (uint32_t j = 0; j < EXEC_PAIR_PAGES && (*run)->page[i][j]; j++)
            exec_op_slab_put(oper, (mem_slab){(*run)->page[i][j]});
    exec_op_slab_put(oper, (mem_slab){*run});
    *run = nullptr;
}

cn_status exec_radix_sort(exec_op *oper, struct exec_radix *run)
{
    struct run_ctx *ctx = &exec_op_ctx(oper)->run;
    for (int key = run->secondary; key >= 0; key--) {
        uint64_t diff = 0, prev = 0;
        bool sorted = true;
        for (uint32_t i = 0; i < run->rows; i++) {
            struct exec_pair *p = exec_pair_at(run, i);
            uint64_t value = key ? p->second : p->first;
            if (value < prev) sorted = false;
            if (i) diff |= prev ^ value;
            prev = value;
        }
        if (sorted) continue;
        memset(run->hist, 0, sizeof run->hist);
        for (uint32_t i = 0; i < run->rows; i++) {
            struct exec_pair *p = exec_pair_at(run, i);
            uint64_t value = key ? p->second : p->first;
            for (uint32_t j = 0; j < 8; j++) run->hist[j][(value >> (8 * j)) & 255]++;
        }
        for (uint32_t shift = 0; shift < 64; shift += 8) {
            if (!(diff >> shift & 255)) continue;
            if (ctx->cancel && atomic_load(ctx->cancel)) return CN_ERR_CANCELLED;
            uint32_t *pos = run->hist[shift / 8];
            uint32_t offset = 0;
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t count = pos[i];
                pos[i] = offset;
                offset += count;
            }
            for (uint32_t i = 0; i < run->rows; i++) {
                struct exec_pair *p = exec_pair_at(run, i);
                uint32_t at = pos[((key ? p->second : p->first) >> shift) & 255]++;
                run->page[!run->side][at / EXEC_PAIRS][at % EXEC_PAIRS] = *p;
            }
            run->side = !run->side;
        }
    }
    return CN_OK;
}

static cn_status sort_rows(exec_op *oper, struct exec_batch *batch)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *scratch = state->record.ptr;
    struct heap_key keys[HEAP_FIXED_KEYS];
    uint64_t *cols[HEAP_FIXED_KEYS];
    uint64_t *valid[HEAP_FIXED_KEYS];
    bool plain = false;
    CN_TRY(sort_columns(oper, batch, keys, &plain));
    const bool vectors = plain && heap_vectors(batch, state, keys, cols, valid);
    for (; state->pos < exec_live_count(batch); state->pos++) {
        uint32_t row = exec_live_row(batch, state->pos);
        uint64_t key_len = 0;
        uint32_t payload_len = 0;
        int64_t values[HEAP_FIXED_KEYS];
        const int64_t *row_values = nullptr;
        if (vectors) {
            bool all_valid = true;
            for (uint32_t i = 0; i < state->n_keys; i++) {
                values[i] = (int64_t)cols[i][row];
                all_valid = all_valid && (valid[i][row / 64] >> (row % 64) & 1u) != 0;
            }
            if (all_valid) row_values = values;
            /* The keys' bytes order integers by value, a descending key inverted: the same order as the values. */
            if (all_valid && state->heap_fixed && state->heap_len == state->heap_cap) {
                const uint8_t *largest = state->heap + HEAP_SLOT - 8 * state->n_keys;
                bool smaller = false;
                for (uint32_t i = 0; i < state->n_keys; i++) {
                    int64_t top = 0;
                    memcpy(&top, largest + 8 * i, sizeof top);
                    if (values[i] == top) continue;
                    smaller = keys[i].descending ? values[i] > top : values[i] < top;
                    break;
                }
                if (!smaller) {
                    state->seq++;
                    continue;
                }
            }
        }
        cn_slice top_text;
        if (plain && state->heap && state->heap_len == state->heap_cap && state->n_keys == 1 &&
            !keys[0].descending && heap_text(state->heap, &top_text)) {
            val_ref value;
            exec_cell_get(batch, keys[0].col, row, &value);
            if (value.tag == FMT_TAG_STRING &&
                key_order(value.u.s.ptr, (uint32_t)value.u.s.len, top_text.ptr, (uint32_t)top_text.len) >= 0) {
                state->seq++;
                continue;
            }
        }
        CN_TRY(sort_key(oper, batch, row, plain ? keys : nullptr, scratch, &key_len));
        if (key_len > EXEC_KEY_WINDOW) {
            // The key's window lies over the heap's slots in the record slab, so the heap ends here.
            heap_release(oper);
            if (state->combine)
                CN_TRY(combine_payload(oper, batch, row, scratch + SORT_KEY_ROOM, &payload_len));
            else
                CN_TRY(exec_row_encode(batch, row, scratch + SORT_KEY_ROOM, SORT_PAYLOAD_ROOM, &payload_len));
            CN_TRY(long_add(oper, scratch + SORT_KEY_ROOM, payload_len, key_len));
        } else {
            const uint32_t short_len = (uint32_t)key_len;
            if (!heap_keep(state, scratch, short_len, row_values)) {
                state->seq++;
                continue;
            }
            if (state->combine)
                CN_TRY(combine_payload(oper, batch, row, scratch + SORT_KEY_ROOM, &payload_len));
            else
                CN_TRY(exec_row_encode(batch, row, scratch + SORT_KEY_ROOM, SORT_PAYLOAD_ROOM, &payload_len));
            bool stored = false;
            for (;;) {
                CN_TRY(sort_add(&state->sorter, scratch, short_len, state->seq, scratch + SORT_KEY_ROOM, payload_len,
                                &stored));
                if (stored) break;
                for (bool done = false; !done;) CN_TRY(sort_spill_step(&state->sorter, &done));
            }
        }
        state->seq++;
        if (state->drops)
            CN_TRY(refs_hold(oper, batch, row));
        else
            payload_refs(ctx, batch, row,
                         exec_batch_phys(batch) - (state->combine && batch->n_cols == exec_batch_direct(batch)), true);
    }
    state->pos = 0;
    return CN_OK;
}

static bool pair_input(struct exec_batch *batch, const struct exec_batch *out)
{
    if (batch->n_cols != 2 || batch->has_sel || !batch->rows) return false;
    if (!exec_batch_same_layout(batch, out)) return false;
    for (uint32_t col = 0; col < 2; col++) {
        if (exec_col_kind_of(batch, col) != EXEC_COL_FIXED8 ||
            exec_col_flags_of(batch, col) != FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT) return false;
        uint64_t *bits = exec_col_valid(batch, col);
        for (uint32_t i = 0; i < batch->rows; i += 64) {
            uint32_t left = batch->rows - i;
            if (bits[i / 64] != (left >= 64 ? UINT64_MAX : (1ull << left) - 1)) return false;
        }
    }
    return true;
}

static cn_status sort_push_op(exec_op *oper, struct exec_batch *batch)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    if (!state->seq && !state->drops && !state->combine && state->n_cols == 2 && state->n_keys <= 2 &&
        pair_input(batch, exec_out(oper))) {
        struct heap_key keys[HEAP_FIXED_KEYS];
        bool plain = false, fits = false;
        CN_TRY(sort_columns(oper, batch, keys, &plain));
        if (plain && (state->n_keys == 1 || keys[0].col != keys[1].col))
            CN_TRY(exec_radix_room(oper, &state->run, batch->rows, &fits));
        if (fits) {
            struct exec_radix *run = state->run;
            run->first_col = keys[0].col;
            run->secondary = state->n_keys == 2;
            run->mask[0] = keys[0].descending ? INT64_MAX : 1ull << 63;
            run->mask[1] = run->secondary && keys[1].descending ? INT64_MAX : 1ull << 63;
            const uint64_t *a = exec_col_fixed(batch, run->first_col);
            const uint64_t *b = exec_col_fixed(batch, 1 - run->first_col);
            for (uint32_t i = 0; i < batch->rows; i++)
                *exec_pair_at(run, run->rows++) = (struct exec_pair){a[i] ^ run->mask[0], b[i] ^ run->mask[1]};
            return CN_OK;
        }
    }
    if (state->run) {
        struct exec_radix *run = state->run;
        struct exec_batch *out = exec_out(oper);
        for (uint32_t i = 0; i < run->rows; i++) {
            struct exec_pair *p = exec_pair_at(run, i);
            val_ref row[2] = {{.tag = FMT_TAG_INTEGER}, {.tag = FMT_TAG_INTEGER}};
            row[run->first_col].u.i = (int64_t)(p->first ^ run->mask[0]);
            row[1 - run->first_col].u.i = (int64_t)(p->second ^ run->mask[1]);
            CN_TRY(exec_row_append(exec_op_ctx(oper), out, row, 2));
            if (out->rows == out->capacity || i + 1 == run->rows) {
                CN_TRY(sort_rows(oper, out));
                exec_batch_clear(out);
            }
        }
        exec_radix_close(oper, &state->run);
    }
    return sort_rows(oper, batch);
}

static cn_status pair_output(exec_op *oper, struct sort_state *state, struct exec_batch *out)
{
    struct exec_radix *run = state->run;
    if (oper->phase == SORT_INPUT) {
        CN_TRY(exec_radix_sort(oper, run));
        oper->phase = SORT_OUTPUT;
    }
    if (run->pos == run->rows) return CN_EOF;
    if (exec_col_kind_of(out, 0) != EXEC_COL_FIXED8 || exec_col_kind_of(out, 1) != EXEC_COL_FIXED8) {
        struct exec_col_def defs[2];
        exec_batch_defs(out, defs);
        for (uint32_t i = 0; i < 2; i++) {
            defs[i].kind = EXEC_COL_FIXED8;
            defs[i].flags = FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT;
        }
        CN_TRY(exec_batch_init(out, defs, 2, out->morsel, out->batch));
    }
    uint64_t *a = exec_col_fixed(out, run->first_col);
    uint64_t *b = exec_col_fixed(out, 1 - run->first_col);
    while (out->rows < out->capacity && run->pos < run->rows) {
        const struct exec_pair *p = exec_pair_at(run, run->pos++);
        a[out->rows] = p->first ^ run->mask[0];
        b[out->rows] = p->second ^ run->mask[1];
        out->rows++;
    }
    exec_rows_valid(out, 0, 0, out->rows);
    exec_rows_valid(out, 1, 0, out->rows);
    return exec_emit(oper);
}

/* A combining record as a row: the other columns, then the state as bytes, null in a collecting row. The cells take
 * their own references, so the sorter's go. */
static cn_status combined_append(exec_op *oper, struct exec_batch *out, cn_slice payload)
{
    const struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct combined rec;
    cn_slice row;
    uint32_t last = out->n_cols - 1;
    CN_TRY(combined_view(ctx, payload.ptr, (uint32_t)payload.len, &rec));
    CN_TRY(combined_row(oper, &rec, &row));
    CN_TRY(exec_batch_row_begin(out));
    cn_status status = cells_decode(ctx, out, out->n_cols, last, row);
    val_ref packed = {.tag = FMT_TAG_NULL};
    if (rec.flags & COMBINE_STATE) packed = (val_ref){.tag = FMT_TAG_BYTES, .u.s = {rec.state, rec.state_len}};
    if (status == CN_OK) status = exec_cell_put(ctx, out, last, &packed);
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, out);
        return status;
    }
    CN_TRY(exec_batch_row_end(ctx, out));
    return state->drops ? CN_OK : cells_decode(ctx, nullptr, out->n_cols, UINT32_MAX, row);
}

/* A record decodes into out only while out has room for any row, so a record is never held across a return. */
static cn_status sort_finish_op(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    if (state->run) return pair_output(oper, state, out);
    if (oper->phase == SORT_INPUT) {
        if (state->side.ptr != nullptr) CN_TRY(tmp_stream_seal(state->side.ptr));
        heap_release(oper);
        oper->phase = SORT_FINISHING;
    }
    if (oper->phase == SORT_FINISHING) {
        bool ready = false;
        CN_TRY(sort_finish_step(&state->sorter, &ready));
        if (ready) oper->phase = SORT_OUTPUT;
        return CN_OK;
    }
    if (oper->phase == SORT_DONE) return CN_EOF;
    if (long_count(state) > 0) return merge_output(oper);
    for (;;) {
        if (!exec_batch_room(out)) return exec_emit(oper);
        cn_slice key;
        cn_slice payload;
        cn_status status = sort_next(&state->sorter, &key, &payload);
        if (status == CN_EOF) {
            oper->phase = SORT_DONE;
            return CN_EOF;
        }
        CN_TRY(status);
        if (state->combine) {
            CN_TRY(combined_append(oper, out, payload));
            continue;
        }
        CN_TRY(exec_row_decode_append(ctx, out, payload));
        if (!state->drops) payload_refs(ctx, out, out->rows - 1u, exec_batch_phys(out), false);
    }
}

static cn_status sort_park_op(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    // A sorter cannot park while it takes rows: it keeps its slabs, which the stage plan counts; at the smallest
    // grant no switch asks it to, which a test counts.
    if (oper->phase == SORT_INPUT) exec_sort_test_input_parks++;
    if (oper->phase == SORT_INPUT || oper->phase == SORT_DONE || state->parked) return CN_OK;
    heap_release(oper);
    CN_TRY(sort_park(&state->sorter));
    if (long_count(state) > 0) CN_TRY(pc_array_park(&long_of(state)->order));
    state->parked = true;
    return CN_OK;
}

static cn_status sort_unpark_op(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    if (!state->parked) return CN_OK;
    CN_TRY(sort_unpark(&state->sorter, SORT_SLABS_LONG_MIN));
    if (long_count(state) > 0) CN_TRY(pc_array_unpark(&long_of(state)->order, 1));
    state->parked = false;
    return CN_OK;
}

static void sort_close_op(exec_op *oper)
{
    struct sort_state *state = PRIV(struct sort_state, oper);
    sort_close(&state->sorter);
    exec_radix_close(oper, &state->run);
    heap_release(oper);
    if (state->record.ptr != nullptr) exec_op_slab_put(oper, state->record);
    state->record = (mem_slab){0};
    if (state->side.ptr == nullptr) return;
    if (state->drops) refs_release(oper);
    if (long_of(state)->open) {
        pc_array_close(&long_of(state)->order);
        tmp_stream_drop(&long_of(state)->rows);
    }
    tmp_stream_drop(state->side.ptr);
    exec_op_slab_put(oper, state->side);
    state->side = (mem_slab){0};
}

static const exec_vtab sort_vtab = {sort_open_op,   sort_push_op,   sort_finish_op, sort_park_op,
                                    sort_unpark_op, exec_no_shrink, sort_close_op};

/* Result: the listed input columns, in order, each row as many times as its bulk column says. */
struct result_state {
    plan_ref columns;
    uint64_t left; /* copies of the row at pos still to give; 0 before the row starts */
    uint32_t pos;
    uint32_t bulk_col;
    uint8_t empty_rows;
    bool identity;
};

static cn_status result_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_result params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    PRIV(struct result_state, oper)->columns = params.columns;
    PRIV(struct result_state, oper)->empty_rows = params.empty_rows != 0;
    PRIV(struct result_state, oper)->bulk_col = PLAN_COL_NONE;
    struct result_state *state = PRIV(struct result_state, oper);
    state->identity = !params.bulk && exec_out(oper)->n_cols > 0;
    for (uint32_t i = 0; state->identity && i < exec_out(oper)->n_cols; i++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(ctx->arena, params.columns, i, &col));
        state->identity = col == i;
    }
    if (params.bulk != 0) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(ctx->arena, params.bulk, 0, &col));
        PRIV(struct result_state, oper)->bulk_col = (uint32_t)col;
    }
    return CN_OK;
}

static cn_status result_push(exec_op *oper, struct exec_batch *batch)
{
    struct result_state *state = PRIV(struct result_state, oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    if (out->n_cols == 0 && !state->empty_rows) return CN_OK; /* a statement that returns no column gives no row */
    if (state->identity && !state->pos && !out->rows && !batch->has_sel && exec_batch_same_layout(batch, out)) {
        if (!exec_batch_same_layout(out, batch)) {
            struct exec_col_def defs[EXEC_COLS_MAX];
            exec_batch_defs(batch, defs);
            CN_TRY(exec_batch_init(out, defs, batch->n_cols, out->morsel, out->batch));
        }
        exec_pass(oper);
        return CN_OK;
    }
    struct exec_row_reader reader;
    for (; state->pos < exec_live_count(batch); state->pos++) {
        uint32_t row = exec_live_row(batch, state->pos);
        if (state->left == 0) {
            state->left = 1;
            if (state->bulk_col != PLAN_COL_NONE) {
                val_ref count;
                reader.open = false;
                if (state->bulk_col >= batch->n_cols) return CN_ERR_INTERNAL;
                CN_TRY(exec_row_read(ctx, &reader, batch, row, state->bulk_col, &count));
                if (count.tag != FMT_TAG_INTEGER || count.u.i < 1) return CN_ERR_INTERNAL;
                state->left = (uint64_t)count.u.i;
            }
        }
        // A copy is written when the batch has room, so a bulk of any size holds no more than the batch.
        for (; state->left > 0; state->left--) {
            CN_TRY(exec_row_begin_or_emit(oper, out));
            cn_status status = CN_OK;
            reader.open = false;
            for (uint32_t col = 0; col < out->n_cols && status == CN_OK; col++) {
                plan_ref from = 0;
                status = plan_list_get(ctx->arena, state->columns, col, &from);
                if (status == CN_OK && from >= batch->n_cols) status = CN_ERR_INTERNAL;
                if (status == CN_OK) {
                    val_ref value;
                    status = exec_row_read(ctx, &reader, batch, row, (uint32_t)from, &value);
                    if (status == CN_OK) status = exec_batch_cell_set(ctx, out, col, &value);
                }
            }
            if (status != CN_OK) return exec_row_fail(oper, out, status);
            CN_TRY(exec_row_end_or_emit(oper, out));
        }
    }
    state->pos = 0;
    return CN_OK;
}

static const exec_vtab result_vtab = {result_open,  result_push,    nullptr,      exec_no_park,
                                      exec_no_park, exec_no_shrink, exec_no_close};

/* The kinds this version runs, and every kind's declaration (10-operators.md). */
static const exec_vtab *vtabs[PLAN_OP_COUNT] = {
    [PLAN_OP_ARGUMENT] = &argument_vtab,
    [PLAN_OP_VALUES] = &values_vtab,
    [PLAN_OP_FILTER] = &filter_vtab,
    [PLAN_OP_UNWIND] = &unwind_vtab,
    [PLAN_OP_UNIQUE_RELS] = &unique_vtab,
    [PLAN_OP_PROJECT] = &project_vtab,
    [PLAN_OP_LIMIT] = &limit_vtab,
    [PLAN_OP_SORT] = &sort_vtab,
    [PLAN_OP_DISTINCT] = &sort_vtab,
    [PLAN_OP_TOP_K] = &sort_vtab,
    [PLAN_OP_RESULT] = &result_vtab,
    [PLAN_OP_SCAN] = &exec_scan_vtab,
    [PLAN_OP_SEEK] = &exec_seek_vtab,
    [PLAN_OP_EXPAND] = &exec_expand_vtab,
    [PLAN_OP_EXPAND_INTO] = &exec_expand_vtab,
    [PLAN_OP_MULTIWAY_EXPAND] = &exec_multiway_vtab,
    [PLAN_OP_JOIN] = &exec_join_vtab,
    [PLAN_OP_APPLY] = &exec_apply_vtab,
    [PLAN_OP_UNION] = &exec_union_vtab,
    [PLAN_OP_SIDE_EFFECT] = &exec_side_effect_vtab,
    [PLAN_OP_REPEAT] = &exec_repeat_vtab,
    [PLAN_OP_MINUS] = &exec_minus_vtab,
    [PLAN_OP_CONSTRUCT_GRAPH] = &exec_construct_vtab,
    [PLAN_OP_CONSTRUCT_TREE] = &exec_tree_vtab,
    [PLAN_OP_PATH_SEARCH] = &exec_path_vtab,
    [PLAN_OP_AGGREGATE] = &exec_aggregate_vtab,
    [PLAN_OP_AGG_FANOUT] = &exec_fanout_vtab,
    [PLAN_OP_HASH_AGG] = &exec_hgroup_vtab,
    [PLAN_OP_HASH_DISTINCT] = &exec_hgroup_vtab,
    [PLAN_OP_HASH_JOIN] = &exec_hjoin_vtab,
    [PLAN_OP_CREATE] = &exec_write_vtab,
    [PLAN_OP_SET_PROPERTY] = &exec_write_vtab,
    [PLAN_OP_SET_LABELS] = &exec_write_vtab,
    [PLAN_OP_REMOVE_PROPERTY] = &exec_write_vtab,
    [PLAN_OP_REMOVE_LABELS] = &exec_write_vtab,
    [PLAN_OP_DELETE] = &exec_write_vtab,
    [PLAN_OP_MERGE] = &exec_write_vtab,
    [PLAN_OP_PROCEDURE_CALL] = &exec_proc_vtab,
    [PLAN_OP_UPDATE_QUADS] = &exec_quads_vtab,
    [PLAN_OP_CATALOG] = &exec_catalog_vtab,
};

enum : uint32_t {
    STREAM = EXEC_OP_KEEPS_ORDER | EXEC_OP_PARK_INPUT | EXEC_OP_PARALLEL,
    BLOCK = EXEC_OP_BLOCKING,
    WRITE = EXEC_OP_WRITES | EXEC_OP_PARK_INPUT,
    SUB = EXEC_OP_SUBPLANS | EXEC_OP_PARK_INPUT,
    SUB_ORDERED = SUB | EXEC_OP_KEEPS_ORDER,
    BLOCK_PARK = EXEC_OP_BLOCKING | EXEC_OP_PARK_INPUT,
    WRITE_SEQUENCE = WRITE | EXEC_OP_SEQUENCE,
    WRITE_BLOCK = WRITE | EXEC_OP_BLOCKING,
};

#define DECL(min, fl) {.min_slabs = (min), .want_slabs = (min), .flags = (fl)}
static struct exec_op_decl decls[PLAN_OP_COUNT] = {
    [PLAN_OP_ARGUMENT] = DECL(1, STREAM),
    [PLAN_OP_VALUES] = DECL(1, STREAM),
    [PLAN_OP_SCAN] = DECL(2, STREAM),
    [PLAN_OP_SEEK] = DECL(3, STREAM),
    [PLAN_OP_PROCEDURE_CALL] = DECL(2, EXEC_OP_PARK_INPUT),
    [PLAN_OP_EXPAND] = DECL(3, STREAM),
    [PLAN_OP_PATH_SEARCH] = DECL(6, EXEC_OP_PARK_INPUT),
    [PLAN_OP_FILTER] = DECL(1, STREAM),
    [PLAN_OP_PROJECT] = DECL(1, STREAM),
    [PLAN_OP_UNWIND] = DECL(1, STREAM),
    [PLAN_OP_LIMIT] = DECL(1, EXEC_OP_KEEPS_ORDER | EXEC_OP_PARK_INPUT),
    [PLAN_OP_DISTINCT] = DECL(6, BLOCK | EXEC_OP_GROWS),
    [PLAN_OP_SORT] = DECL(6, BLOCK | EXEC_OP_GROWS),
    [PLAN_OP_TOP_K] = DECL(6, EXEC_OP_PARALLEL | BLOCK | EXEC_OP_GROWS),
    [PLAN_OP_JOIN] = DECL(6, SUB),
    [PLAN_OP_APPLY] = DECL(4, SUB_ORDERED),
    [PLAN_OP_UNION] = DECL(2, SUB),
    [PLAN_OP_INTERSECT] = DECL(6, SUB),
    [PLAN_OP_EXCEPT] = DECL(6, SUB),
    [PLAN_OP_MINUS] = DECL(9, SUB),
    [PLAN_OP_AGGREGATE] = DECL(3, EXEC_OP_PARALLEL | EXEC_OP_PARK_INPUT),
    [PLAN_OP_EAGER] = DECL(2, BLOCK_PARK),
    [PLAN_OP_REPEAT] = DECL(4, SUB),
    [PLAN_OP_SIDE_EFFECT] = DECL(4, EXEC_OP_PARK_INPUT),
    [PLAN_OP_BARRIER] = DECL(4, BLOCK_PARK),
    [PLAN_OP_UNIQUE_RELS] = DECL(1, STREAM),
    [PLAN_OP_CREATE] = DECL(4, WRITE),
    [PLAN_OP_SET_PROPERTY] = DECL(4, WRITE),
    [PLAN_OP_SET_LABELS] = DECL(4, WRITE),
    [PLAN_OP_REMOVE_PROPERTY] = DECL(4, WRITE),
    [PLAN_OP_REMOVE_LABELS] = DECL(4, WRITE),
    [PLAN_OP_DELETE] = DECL(4, WRITE),
    [PLAN_OP_MERGE] = DECL(4, WRITE_SEQUENCE),
    [PLAN_OP_UPDATE_QUADS] = DECL(4, WRITE_BLOCK),
    [PLAN_OP_LOAD] = DECL(4, WRITE),
    [PLAN_OP_COPY_FROM] = DECL(9, WRITE),
    [PLAN_OP_CATALOG] = DECL(10, WRITE), /* an index build (state, sorter, scan); a NAMED or ALL walk takes 2 */
    [PLAN_OP_RESULT] = DECL(1, EXEC_OP_KEEPS_ORDER | EXEC_OP_PARK_INPUT),
    [PLAN_OP_CONSTRUCT_GRAPH] = DECL(1, STREAM),
    [PLAN_OP_CONSTRUCT_TREE] = DECL(4, EXEC_OP_PARK_INPUT),
    [PLAN_OP_EXPLAIN] = DECL(1, EXEC_OP_PARK_INPUT),
    [PLAN_OP_PROFILE] = DECL(1, EXEC_OP_PARK_INPUT),
    [PLAN_OP_EXPAND_INTO] = DECL(3, STREAM),
    [PLAN_OP_MULTIWAY_EXPAND] = DECL(6, STREAM),
    [PLAN_OP_SPOOL] = DECL(2, EXEC_OP_PARK_INPUT),
    [PLAN_OP_ANALYZE] = DECL(6, EXEC_OP_PARK_INPUT),
    [PLAN_OP_ALGORITHM] = DECL(6, EXEC_OP_PARK_INPUT),
    [PLAN_OP_AGG_FANOUT] = DECL(1, EXEC_OP_KEEPS_ORDER | EXEC_OP_PARK_INPUT), /* one IDENTITY sequence */
    [PLAN_OP_HASH_AGG] = DECL(9, EXEC_OP_PARALLEL | BLOCK | EXEC_OP_GROWS),
    [PLAN_OP_HASH_DISTINCT] = DECL(9, EXEC_OP_PARALLEL | BLOCK | EXEC_OP_GROWS),
    [PLAN_OP_HASH_JOIN] = DECL(9, EXEC_OP_SUBPLANS | EXEC_OP_GROWS | EXEC_OP_HOLDS),
    [PLAN_OP_FILE_WRITE] = DECL(5, EXEC_OP_WRITES | BLOCK),
    [PLAN_OP_PARQUET_TRANSPOSE] = DECL(1, EXEC_OP_KEEPS_ORDER | EXEC_OP_PARK_INPUT), /* one instance: it numbers groups */
    [PLAN_OP_PARQUET_WRITE] = DECL(8, EXEC_OP_WRITES | BLOCK),
};

const exec_vtab *exec_op_vtab(uint16_t kind)
{
    return kind < PLAN_OP_COUNT ? vtabs[kind] : nullptr;
}

const struct exec_op_decl *exec_op_decl_get(uint16_t op_kind)
{
    return op_kind > 0 && op_kind < PLAN_OP_COUNT ? &decls[op_kind] : nullptr;
}

cn_status exec_op_register(uint16_t op_kind, const exec_vtab *vtab, const struct exec_op_decl *decl)
{
    if (op_kind == 0 || op_kind >= PLAN_OP_COUNT || vtab == nullptr || decl->min_slabs > EXEC_OP_MIN_MAX ||
        decl->want_slabs < decl->min_slabs)
        return CN_ERR_ARGUMENT;
    vtabs[op_kind] = vtab;
    decls[op_kind] = *decl;
    return CN_OK;
}
