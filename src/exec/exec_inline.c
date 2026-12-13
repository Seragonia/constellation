#include "exec_internal.h"

/* Inline sub-plans: a SUBQUERY inside a comprehension, quantifier or reduce runs its sub-plan at each evaluation. A
 * sub-plan only runs through CN_CALL from its holder, so the holder evaluates the row again from the start after each
 * call. Every replay starts from the row's rand() state, so it makes the same calls with the same arguments: the memo
 * keeps each call's result in evaluation order, the k-th SUBQUERY step of a replay takes the k-th, and a missing one
 * writes the Argument row and calls the sub-plan. A memo entry: the result's tag, a 4-byte length and its bytes. */

struct exec_inline {
    exec_op *oper;
    struct exec_spool arg, out;
    struct tmp_stream memo;
    mem_slab self, arg_slab, out_slab;
    uint64_t memo_len; /* bytes written */
    uint64_t read_off; /* where this replay reads its next entry */
    uint64_t rand;     /* the row's rand() state */
    uint8_t op;        /* the pending call's plan_subquery */
    uint8_t pending, started, memo_open, spools_open;
};
static_assert(sizeof(struct exec_inline) <= MEM_SLAB_BYTES);

enum : uint32_t { VALUE_HEAD = 5 };

cn_status exec_inline_open(exec_op *oper, struct exec_inline **out)
{
    mem_slab state;
    CN_TRY(exec_op_slab(oper, &state));
    struct exec_inline *inl = state.ptr;
    *inl = (struct exec_inline){.oper = oper, .self = state};
    *out = inl; /* the holder's close gives back what a failed open got */
    CN_TRY(exec_op_slab(oper, &inl->arg_slab));
    return exec_op_slab(oper, &inl->out_slab);
}

static void spools_close(struct exec_inline *inl)
{
    if (!inl->spools_open) return;
    exec_spool_close(&inl->arg);
    exec_spool_close(&inl->out);
    inl->spools_open = 0;
}

static void memo_drop(struct exec_inline *inl)
{
    if (inl->memo_open) tmp_stream_drop(&inl->memo);
    inl->memo_open = 0;
    inl->memo_len = 0;
}

void exec_inline_close(struct exec_inline *inl)
{
    if (inl == nullptr) return;
    spools_close(inl);
    memo_drop(inl);
    if (inl->out_slab.ptr != nullptr) exec_op_slab_put(inl->oper, inl->out_slab);
    if (inl->arg_slab.ptr != nullptr) exec_op_slab_put(inl->oper, inl->arg_slab);
    exec_op_slab_put(inl->oper, inl->self);
}

static cn_status memo_put(struct exec_inline *inl, const void *bytes, uint32_t n)
{
    if (!inl->memo_open) {
        CN_TRY(tmp_stream_create(&exec_op_ctx(inl->oper)->run, TMP_REWINDABLE, &inl->memo));
        inl->memo_open = 1;
    }
    CN_TRY(tmp_stream_append(&inl->memo, (cn_slice){bytes, n}));
    inl->memo_len += n;
    return CN_OK;
}

static cn_status value_put(struct exec_inline *inl, const val_ref *value)
{
    uint8_t head[VALUE_HEAD] = {value->tag};
    const uint8_t *body = value->u.raw;
    uint32_t len = sizeof value->u.raw;
    if (exec_tag_body(value->tag) == EXEC_BODY_BYTES) {
        body = value->u.s.ptr;
        len = (uint32_t)value->u.s.len;
    }
    for (uint32_t i = 0; i < 4; i++) head[1 + i] = (uint8_t)(len >> (8 * i));
    CN_TRY(memo_put(inl, head, sizeof head));
    return len > 0 ? memo_put(inl, body, len) : CN_OK;
}

static cn_status memo_read(struct exec_inline *inl, void *dst, uint32_t n)
{
    struct exec_ctx *ctx = exec_op_ctx(inl->oper);
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        CN_TRY(tmp_stream_read_at(&inl->memo, inl->read_off, (uint8_t *)dst + done, n - done, &got));
        if (got == 0) return base_error_set(ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "temp memo entry cut");
        done += got;
        inl->read_off += got;
    }
    return CN_OK;
}

/* The next value of the entry, its bytes in the running evaluation's. */
static cn_status value_get(struct exec_inline *inl, val_ref *value)
{
    uint8_t head[VALUE_HEAD];
    CN_TRY(memo_read(inl, head, sizeof head));
    uint32_t len = (uint32_t)head[1] | (uint32_t)head[2] << 8 | (uint32_t)head[3] << 16 | (uint32_t)head[4] << 24;
    *value = (val_ref){.tag = head[0]};
    if (exec_tag_body(value->tag) != EXEC_BODY_BYTES) {
        if (len != sizeof value->u.raw) return CN_ERR_CORRUPT_TEMP;
        return memo_read(inl, value->u.raw, len);
    }
    uint8_t *bytes = nullptr;
    if (len > 0) CN_TRY(exec_func_bytes(exec_op_ctx(inl->oper), len, &bytes));
    value->u.s = (cn_slice){bytes, len};
    return len > 0 ? memo_read(inl, bytes, len) : CN_OK;
}

/* The Argument row: the holder's input columns below n_input, then the arguments. */
static cn_status arg_write(struct exec_inline *inl, const struct exec_batch *batch, uint32_t row, uint32_t n_input,
                           const val_ref *args, uint32_t argc)
{
    struct exec_ctx *ctx = exec_op_ctx(inl->oper);
    struct exec_batch *arg = inl->arg_slab.ptr;
    uint32_t n_cols = n_input + argc;
    if (batch == nullptr || n_input > batch->n_cols || n_cols > EXEC_SCHEMA_COLS_MAX) return CN_ERR_INTERNAL;
    struct exec_col_def defs[EXEC_COLS_MAX];
    uint32_t direct = n_cols > EXEC_COLS_MAX ? EXEC_COLS_MAX - 1 : n_cols;
    for (uint32_t col = 0; col < direct; col++) defs[col] = (struct exec_col_def){EXEC_COL_CELL, 0, (uint16_t)col};
    CN_TRY(exec_batch_init(arg, defs, n_cols, 0, 0));
    CN_TRY(exec_batch_row_begin(arg));
    cn_status status = CN_OK;
    struct exec_row_reader reader;
    reader.open = false;
    for (uint32_t col = 0; col < n_cols && status == CN_OK; col++) {
        if (col >= n_input) {
            status = exec_batch_cell_set(ctx, arg, col, &args[col - n_input]);
            continue;
        }
        val_ref value;
        status = exec_row_read(ctx, &reader, batch, row, col, &value);
        if (status == CN_OK) status = exec_batch_cell_set(ctx, arg, col, &value);
    }
    if (status == CN_OK) status = exec_batch_row_end(ctx, arg);
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, arg);
        return status;
    }
    spools_close(inl);
    CN_TRY(exec_spool_open(&inl->arg, ctx, TMP_REWINDABLE));
    cn_status opened = exec_spool_open(&inl->out, ctx, TMP_REWINDABLE);
    if (opened != CN_OK) exec_spool_close(&inl->arg);
    CN_TRY(opened);
    inl->spools_open = 1;
    CN_TRY(exec_spool_write(&inl->arg, arg));
    exec_batch_clear(arg); /* its references moved into the spool */
    return exec_spool_seal(&inl->arg);
}

cn_status exec_inline_value(struct exec_ctx *ctx, uint64_t child, uint64_t n_input, uint8_t oper, const val_ref *args,
                            uint32_t argc, const struct exec_batch *batch, uint32_t row, val_ref *out)
{
    struct exec_inline *inl = ctx->subqueries;
    if (inl == nullptr || n_input > UINT32_MAX)
        return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "a subquery outside its holder");
    if (inl->read_off < inl->memo_len) return value_get(inl, out);
    CN_TRY(arg_write(inl, batch, row, (uint32_t)n_input, args, argc));
    inl->op = oper;
    inl->pending = 1;
    return exec_subplan_call(inl->oper, (uint32_t)child, &inl->arg, &inl->out);
}

/* The call's result from the sub-plan's rows, added to its memo entry: EXISTS whether there is a row; COUNT, COLLECT
 * and VALUE the first row's value, which the sub-plan's Aggregate gives, else 0, [] and null. */
static cn_status result_add(struct exec_inline *inl)
{
    struct exec_ctx *ctx = exec_op_ctx(inl->oper);
    struct exec_batch *rows = inl->out_slab.ptr;
    cn_status status = CN_OK;
    do status = exec_spool_read(&inl->out, rows);
    while (status == CN_OK && exec_live_count(rows) == 0);
    if (status != CN_OK && status != CN_EOF) return status;
    bool any = status == CN_OK;
    static const uint8_t empty_list[] = {0, 0};
    val_ref result = {.tag = FMT_TAG_NULL};
    if (inl->op == PLAN_SUBQUERY_EXISTS) {
        result.tag = any ? FMT_TAG_TRUE : FMT_TAG_FALSE;
    } else if (any) {
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        CN_TRY(exec_cell_read(ctx, rows, 0, exec_live_row(rows, 0), buf, &result));
        /* the spool's reference goes with it: the memo keeps one of its own until the statement ends */
        if (result.tag == FMT_TAG_LOB_REF) CN_TRY(exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)result.u.raw));
    } else if (inl->op == PLAN_SUBQUERY_COUNT) {
        result = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 0};
    } else if (inl->op == PLAN_SUBQUERY_COLLECT) {
        result = (val_ref){.tag = FMT_TAG_LIST, .u.s = {empty_list, sizeof empty_list}};
    }
    return value_put(inl, &result);
}

cn_status exec_inline_begin(struct exec_inline *inl)
{
    struct exec_ctx *ctx = exec_op_ctx(inl->oper);
    if (inl->pending) {
        CN_TRY(result_add(inl));
        inl->pending = 0;
        spools_close(inl);
    }
    if (inl->started)
        ctx->rand_state = inl->rand;
    else
        inl->rand = ctx->rand_state;
    inl->started = 1;
    inl->read_off = 0;
    ctx->subqueries = inl;
    return CN_OK;
}

void exec_inline_row_done(struct exec_inline *inl)
{
    memo_drop(inl);
    inl->started = 0;
}
