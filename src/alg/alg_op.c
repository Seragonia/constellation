/* The inline Algorithm operator, and the algo.* procedures. */
#include "alg_internal.h"
#include "exec_internal.h"

#include <stdio.h>
#include <string.h>

enum : uint32_t {
    OP_ARGS_MAX = 7,
    OP_CALL_LANGS = 1u << 1 | 1u << 2,
};

/* Read while the run opens, in a slab given back once it is open: the run copies what it keeps. */
struct op_args {
    struct val_items items;
    struct val_items map_items; /* a procedure's args map, around the lists read with items */
    uint8_t lists[3][FMT_INLINE_VALUE_MAX];
    uint8_t options[FMT_INLINE_VALUE_MAX];
};
static_assert(sizeof(struct op_args) <= MEM_SLAB_BYTES);

struct alg_op {
    struct alg_handle handle; /* the run, whose control block lives in its own slab */
    const struct alg_desc *desc;
    struct exec_batch *input;
    plan_ref args;
    uint64_t graph;
    uint32_t next; /* live index of the input row whose run is open or next */
    uint32_t row;  /* that row in the batch */
    uint32_t yields[ALG_COLS_MAX];
    uint32_t argc;
    struct alg_pos taken; /* the input row's last output row, once there is one */
    bool running, some_taken;
};
static_assert(sizeof(struct alg_op) <= sizeof(((exec_op *)nullptr)->priv));

static struct alg_op *op_of(exec_op *oper)
{
    return (struct alg_op *)(void *)oper->priv;
}

static struct alg_run *op_run(const struct alg_op *self, struct alg_run *run)
{
    memset(run, 0, sizeof *run);
    memcpy(run->state, &self->handle, sizeof self->handle);
    return run;
}

struct op_buf {
    struct val_sink base;
    uint8_t *bytes;
    uint32_t len, cap;
};

static cn_status op_buf_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct op_buf *buf = (struct op_buf *)(void *)sink;
    if (n > buf->cap - buf->len) return CN_ERR_INTERNAL;
    memcpy(buf->bytes + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

static cn_status op_type_error(struct exec_ctx *ctx)
{
    return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
}

/* An argument value the call refuses, named in the message: a language's mapping of a bare detail would drop the name.
 */
static cn_status op_refuse(struct exec_ctx *ctx, const char *what, const val_ref *value)
{
    char message[128];
    if (value != nullptr && value->tag == FMT_TAG_STRING && value->u.s.ptr != nullptr)
        snprintf(message, sizeof message, "%s '%.*s'", what, (int)(value->u.s.len < 64 ? value->u.s.len : 64),
                 (const char *)value->u.s.ptr);
    else
        snprintf(message, sizeof message, "%s", what);
    return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, message);
}

static cn_status name_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    return val_items_read(src->ctx, false, off, dst, cap, n);
}

static cn_status op_name_id(struct exec_ctx *ctx, uint8_t kind, const val_ref *name, struct val_items *items,
                            uint64_t *id)
{
    if (fn_tag(name) != FMT_TAG_STRING) return op_type_error(ctx);
    struct base_src src;
    struct val_reader reader;
    if (name->tag == FMT_TAG_LOB_REF)
        CN_TRY(val_src_open(&src, &reader, name, &ctx->run));
    else if (!name->u.s.ptr)
        src = (struct base_src){name->u.s.len, name_read, items};
    else
        src = base_src_slice(&name->u.s);
    bool found = false;
    CN_TRY(store_name_find(ctx->txn, kind, &src, &found, id));
    if (found) return CN_OK;
    return op_refuse(ctx,
                     kind == FMT_NAME_LABEL   ? "there is no label"
                     : kind == FMT_NAME_RTYPE ? "there is no relationship type"
                                              : "there is no property",
                     name);
}

/* A list of names (kind) or of nodes and ids (kind 0), as the integer id list alg_args takes. A list too long to come
 * inline out of a procedure's args map is read through parent. */
static cn_status op_list(struct exec_ctx *ctx, struct op_args *work, uint32_t slot, uint8_t kind, const val_ref *list,
                         const struct val_items *parent, val_ref *out, struct val_builder *builder)
{
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (list->tag == FMT_TAG_NULL) return CN_OK;
    cn_status status = parent != nullptr && list->tag == FMT_TAG_LIST && list->u.s.ptr == nullptr
                           ? val_items_open_item(&work->items, parent)
                           : val_items_open(&work->items, list, ctx->run.pool);
    if (status == CN_ERR_TYPE) return op_type_error(ctx);
    CN_TRY(status);
    CN_TRY(val_builder_init(builder, &ctx->run, FMT_TAG_LIST));
    for (;;) {
        val_ref key, item;
        status = val_items_next(&work->items, &key, &item);
        if (status == CN_EOF) break;
        CN_TRY(status);
        uint64_t id = 0;
        if (kind != 0)
            CN_TRY(op_name_id(ctx, kind, &item, &work->items, &id));
        else if (item.tag == FMT_TAG_INTEGER && item.u.i >= 0)
            id = (uint64_t)item.u.i;
        else if (item.tag == FMT_TAG_NODE)
            memcpy(&id, item.u.raw + 8, sizeof id);
        else
            return op_type_error(ctx);
        const val_ref encoded = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)id};
        uint8_t bytes[16];
        struct op_buf buf = {{op_buf_write}, bytes, 0, sizeof bytes};
        CN_TRY(val_encode(&encoded, &buf.base));
        CN_TRY(val_builder_append(builder, (cn_slice){bytes, buf.len}));
    }
    CN_TRY(val_builder_finish(builder, out));
    val_builder_keep(builder, out, work->lists[slot]);
    return CN_OK;
}

static cn_status op_options(struct exec_ctx *ctx, struct op_args *work, const val_ref *value,
                            const struct val_items *parent, val_ref *out, struct val_builder *builder)
{
    if (fn_tag(value) != FMT_TAG_MAP) return op_type_error(ctx);
    if (value->tag == FMT_TAG_MAP && value->u.s.ptr) {
        memcpy(work->options, value->u.s.ptr, value->u.s.len);
        *out = (val_ref){.tag = FMT_TAG_MAP, .u.s = {work->options, value->u.s.len}};
        return CN_OK;
    }
    CN_TRY(val_builder_init_encoded(builder, &ctx->run, FMT_TAG_MAP));
    uint8_t bytes[1024];
    for (uint64_t off = 0;;) {
        uint32_t n = 0;
        if (parent)
            CN_TRY(val_items_read(parent, false, off, bytes, sizeof bytes, &n));
        else
            CN_TRY(lob_read(ctx->run.pool, nullptr, (const lob_loc *)(const void *)value->u.raw, off, bytes,
                            sizeof bytes, &n));
        if (!n) break;
        CN_TRY(val_builder_append(builder, (cn_slice){bytes, n}));
        off += n;
    }
    CN_TRY(val_builder_finish(builder, out));
    val_builder_keep(builder, out, work->options);
    return CN_OK;
}

static void args_drop(struct exec_ctx *ctx, const struct alg_args *args)
{
    const val_ref *values[] = {&args->labels, &args->types, &args->sources, &args->options};
    for (uint32_t i = 0; i < 4; i++)
        if (values[i]->tag == FMT_TAG_LOB_REF)
            lob_drop_temp(&ctx->run, (const lob_loc *)(const void *)values[i]->u.raw);
}

static bool op_text_is(const val_ref *value, const char *text)
{
    size_t len = strlen(text);
    return value->u.s.ptr != nullptr && value->u.s.len == len && memcmp(value->u.s.ptr, text, len) == 0;
}

/* Signature order: labels, types, sources, options, weight, seed, dir. value borrows scratch, so each one is copied or
 * converted here. parent is as for op_list. */
static cn_status op_convert(struct exec_ctx *ctx, struct op_args *work, uint32_t index, const val_ref *value,
                            const struct val_items *parent, struct alg_args *args)
{
    static const uint8_t list_kinds[3] = {FMT_NAME_LABEL, FMT_NAME_RTYPE, 0};
    if (value->tag == FMT_TAG_NULL) return CN_OK;
    if (index <= 3) {
        val_ref *lists[3] = {&args->labels, &args->types, &args->sources};
        struct val_builder builder = {0};
        cn_status status = index < 3
                               ? op_list(ctx, work, index, list_kinds[index], value, parent, lists[index], &builder)
                               : op_options(ctx, work, value, parent, &args->options, &builder);
        val_builder_close(&builder);
        return status;
    }
    switch (index) {
    case 4: return op_name_id(ctx, FMT_NAME_PROPERTY, value, &work->map_items, &args->weight_prop);
    case 5:
        if (value->tag != FMT_TAG_INTEGER) return op_type_error(ctx);
        args->seed = (uint64_t)value->u.i;
        return CN_OK;
    default:
        if (value->tag != FMT_TAG_STRING) return op_type_error(ctx);
        args->dir = op_text_is(value, "OUT")    ? ALG_DIR_OUT
                    : op_text_is(value, "IN")   ? ALG_DIR_IN
                    : op_text_is(value, "BOTH") ? ALG_DIR_BOTH
                                                : 0;
        return args->dir != 0 ? CN_OK : op_refuse(ctx, "dir is 'OUT', 'IN' or 'BOTH', not", value);
    }
}

static cn_status op_arg(exec_op *oper, struct op_args *work, uint32_t index, struct alg_args *args)
{
    const struct alg_op *self = op_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    plan_ref expr = 0;
    CN_TRY(plan_list_get(ctx->arena, self->args, index, &expr));
    struct exec_expr program;
    CN_TRY(exec_expr_open(&program, ctx, expr));
    val_ref value;
    cn_status status = exec_expr_eval(&program, self->input, self->row, &value);
    if (status == CN_OK) status = op_convert(ctx, work, index, &value, nullptr, args);
    exec_expr_close(&program);
    return status;
}

/* Each row goes out with the cells of the input row. push left room for it, and emits once no further row fits. */
static cn_status op_row(void *sink_ctx, struct alg_pos pos, const val_ref *row, uint32_t n_cols)
{
    exec_op *oper = sink_ctx;
    struct alg_op *self = op_of(oper);
    if (self->some_taken &&
        (pos.major < self->taken.major || (pos.major == self->taken.major && pos.minor <= self->taken.minor)))
        return CN_OK;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    cn_status status = exec_batch_row_begin(out);
    if (status != CN_OK) return status == CN_PENDING ? CN_ERR_INTERNAL : status;
    status = exec_copy_cells(ctx, self->input, self->row, out, 0);
    for (uint32_t i = 0; i < n_cols && status == CN_OK; i++)
        if (self->yields[i] != PLAN_COL_NONE) status = exec_batch_cell_set(ctx, out, self->yields[i], &row[i]);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    status = exec_batch_row_end(ctx, out);
    if (status != CN_OK) return status == CN_PENDING ? CN_ERR_INTERNAL : status;
    self->taken = pos;
    self->some_taken = true;
    return exec_batch_room(out) ? CN_OK : exec_emit(oper);
}

static cn_status op_start(exec_op *oper)
{
    struct alg_op *self = op_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    mem_slab slab;
    CN_TRY(exec_op_slab(oper, &slab));
    struct alg_args args = {.labels = {.tag = FMT_TAG_NULL},
                            .types = {.tag = FMT_TAG_NULL},
                            .sources = {.tag = FMT_TAG_NULL},
                            .options = {.tag = FMT_TAG_NULL},
                            .graph = self->graph};
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < self->argc && status == CN_OK; i++) status = op_arg(oper, slab.ptr, i, &args);
    if (status == CN_OK) {
        struct alg_run run;
        const struct alg_input input = {.view = ctx->txn, .ctx = exec_ctx_run(ctx)};
        const struct alg_sink sink = {op_row, oper};
        status = alg_run_open(&run, self->desc, &args, &input, &sink);
        if (status == CN_OK) {
            memcpy(&self->handle, run.state, sizeof self->handle);
            self->running = true;
        }
    }
    args_drop(ctx, &args);
    exec_op_slab_put(oper, slab);
    return status;
}

static cn_status op_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct alg_op *self = op_of(oper);
    *self = (struct alg_op){0};
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    struct plan_node node;
    struct plan_procedure_call call;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &call, sizeof call));
    const struct func_entry *entry = exec_func_get(ctx->funcs, call.func);
    if (entry == nullptr || entry->name_len <= 5) return CN_ERR_INTERNAL;
    self->desc = alg_find((cn_slice){(const uint8_t *)entry->name + 5, entry->name_len - 5});
    uint64_t argc = 0, n_yields = 0;
    CN_TRY(plan_list_count(ctx->arena, call.args, &argc));
    CN_TRY(plan_list_count(ctx->arena, call.yields, &n_yields));
    if (self->desc == nullptr || argc > OP_ARGS_MAX || n_yields != self->desc->n_cols) return CN_ERR_INTERNAL;
    for (uint32_t i = 0; i < n_yields; i++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(ctx->arena, call.yields, i, &col));
        self->yields[i] = (uint32_t)col;
    }
    self->args = call.args;
    self->argc = (uint32_t)argc;
    self->graph = call.graph;
    return CN_OK;
}

/* One run per input row, one step per call. The input stays unconsumed while the run of its row goes on, because every
 * output row copies its cells. CN_PENDING ends the turn, and the driver calls again with the same input. */
static cn_status op_push(exec_op *oper, struct exec_batch *input)
{
    struct alg_op *self = op_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    self->input = input;
    uint32_t live = exec_live_count(input);
    if (self->next >= live) {
        self->next = 0;
        return CN_OK;
    }
    if (!exec_batch_room(exec_out(oper))) return exec_emit(oper);
    if (!self->running) {
        self->row = exec_live_row(input, self->next);
        CN_TRY(op_start(oper));
        return CN_PENDING;
    }
    struct alg_run run;
    bool done = false;
    const cn_status status = alg_run_step(op_run(self, &run), ctx->wait, &done);
    // A run keeps the refusal of a page as its end: the next call starts another, whose rows up to taken are left out.
    if (status != CN_OK && status != CN_ERR_NO_FRAME) return status;
    if (status == CN_OK && !done) return CN_PENDING;
    alg_run_close(&run);
    self->handle = (struct alg_handle){nullptr};
    self->running = false;
    CN_TRY(status);
    self->some_taken = false;
    self->next++;
    if (self->next < live) return CN_PENDING;
    self->next = 0;
    return CN_OK;
}

static cn_status op_finish(exec_op *)
{
    return CN_EOF;
}

static cn_status op_park(exec_op *oper)
{
    const struct alg_op *self = op_of(oper);
    struct alg_run run;
    return self->running ? alg_run_park(op_run(self, &run)) : CN_OK;
}

static cn_status op_unpark(exec_op *oper)
{
    const struct alg_op *self = op_of(oper);
    struct alg_run run;
    return self->running ? alg_run_unpark(op_run(self, &run)) : CN_OK;
}

static void op_close(exec_op *oper)
{
    struct alg_op *self = op_of(oper);
    struct alg_run run;
    if (self->running) alg_run_close(op_run(self, &run));
    self->running = false;
}

/* The job procedures. Each runs in ctx->txn, with ctx->host being the database's alg_env. */

enum : uint32_t {
    BOOL_TAGS = 1u << FMT_TAG_FALSE | 1u << FMT_TAG_TRUE,
    INT_TAGS = 1u << FMT_TAG_INTEGER,
    NUM_TAGS = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT,
    STR_TAGS = 1u << FMT_TAG_STRING,
    MAP_TAGS = 1u << FMT_TAG_MAP | 1u << FMT_TAG_NULL,
    NULL_TAG = 1u << FMT_TAG_NULL,
};

/* Kept in sink->state between calls of a given input row. */
struct proc_state {
    struct store_wstate wst;
    uint64_t job;
    uint64_t property;
    struct alg_pos taken; /* algo.output: the last row, from stage 1 */
    uint8_t stage;
};
static_assert(sizeof(struct proc_state) <= EXEC_PROC_STATE_BYTES);

static cn_status proc_no_job(struct exec_ctx *ctx, int64_t job)
{
    char message[48];
    snprintf(message, sizeof message, "there is no job %lld", (long long)job);
    return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, message);
}

/* A job call's status as a statement's error: an unknown job, and what refused says for an argument error. */
static cn_status proc_result(struct exec_ctx *ctx, cn_status status, uint64_t job, const char *refused)
{
    if (status == CN_ERR_NOT_FOUND) return proc_no_job(ctx, (int64_t)job);
    if (status == CN_ERR_ARGUMENT) return op_refuse(ctx, refused, nullptr);
    if (status == CN_ERR_SEMANTIC || status == CN_ERR_JOB_VERSION || status == CN_ERR_BUSY)
        return exec_error(ctx, status, EXEC_DETAIL_PROCEDURE_FAILED, nullptr, 0);
    return status;
}

/* CN_OK when the job has a row; else the error that names it. */
static cn_status proc_known(struct exec_ctx *ctx, const struct alg_env *env, uint64_t job)
{
    struct alg_job_status status;
    return proc_result(ctx, job_status(ctx->txn, &ctx->run, env, job, &status), job, "");
}

static const struct alg_env *proc_env(const struct exec_ctx *ctx)
{
    const struct alg_env *env = ctx->host;
    return env != nullptr && env->jobs != nullptr ? env : nullptr;
}

static cn_status proc_job(struct exec_ctx *ctx, const val_ref *value, uint64_t *job)
{
    if (value->tag != FMT_TAG_INTEGER) return op_type_error(ctx);
    if (value->u.i <= 0) return proc_no_job(ctx, value->u.i);
    *job = (uint64_t)value->u.i;
    return CN_OK;
}

static const val_ref null_value = {.tag = FMT_TAG_NULL};

/* Argument index, or null when the call left it out. */
static const val_ref *proc_arg(const val_ref *argv, uint32_t n, uint32_t index)
{
    return index < n ? &argv[index] : &null_value;
}

static const struct alg_desc *proc_desc(const val_ref *name)
{
    return name->tag == FMT_TAG_STRING && name->u.s.ptr != nullptr ? alg_find(name->u.s) : nullptr;
}

/* The args map: the arguments of the inline signature by name. */
static cn_status proc_args(struct exec_ctx *ctx, struct op_args *work, const val_ref *map, uint64_t graph,
                           struct alg_args *args)
{
    static const char *const names[OP_ARGS_MAX] = {"labels", "types", "sources", "options", "weight", "seed", "dir"};
    *args = (struct alg_args){.labels = {.tag = FMT_TAG_NULL},
                              .types = {.tag = FMT_TAG_NULL},
                              .sources = {.tag = FMT_TAG_NULL},
                              .options = {.tag = FMT_TAG_NULL},
                              .graph = graph};
    if (map->tag == FMT_TAG_NULL) return CN_OK;
    cn_status status = val_items_open(&work->map_items, map, ctx->run.pool);
    if (status == CN_ERR_TYPE) return op_type_error(ctx);
    CN_TRY(status);
    for (;;) {
        val_ref key, item;
        status = val_items_next(&work->map_items, &key, &item);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        uint32_t index = 0;
        while (index < OP_ARGS_MAX && !(key.tag == FMT_TAG_STRING && op_text_is(&key, names[index]))) index++;
        if (index == OP_ARGS_MAX) return op_refuse(ctx, "there is no argument", &key);
        CN_TRY(op_convert(ctx, work, index, &item, &work->map_items, args));
    }
}

/* The opts map of algo.submit: output ('TABLE', 'PROPERTY' or 'STREAM'), resumable and, for PROPERTY, property. */
static cn_status proc_opts(struct exec_ctx *ctx, struct op_args *work, const val_ref *map, struct alg_job_opts *opts,
                           val_ref *property)
{
    *opts = (struct alg_job_opts){.mode = ALG_MODE_TABLE};
    *property = (val_ref){.tag = FMT_TAG_NULL};
    if (map->tag == FMT_TAG_NULL) return CN_OK;
    cn_status status = val_items_open(&work->map_items, map, ctx->run.pool);
    if (status == CN_ERR_TYPE) return op_type_error(ctx);
    CN_TRY(status);
    for (;;) {
        val_ref key, item;
        status = val_items_next(&work->map_items, &key, &item);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (key.tag != FMT_TAG_STRING) return op_refuse(ctx, "an option name is a string", nullptr);
        if (op_text_is(&key, "resumable")) {
            if (item.tag != FMT_TAG_TRUE && item.tag != FMT_TAG_FALSE) return op_type_error(ctx);
            opts->resumable = item.tag == FMT_TAG_TRUE;
        } else if (op_text_is(&key, "output")) {
            if (item.tag != FMT_TAG_STRING) return op_type_error(ctx);
            opts->mode = op_text_is(&item, "TABLE")      ? ALG_MODE_TABLE
                         : op_text_is(&item, "PROPERTY") ? ALG_MODE_PROPERTY
                         : op_text_is(&item, "STREAM")   ? ALG_MODE_STREAM
                                                         : 0;
            if (opts->mode == 0) return op_refuse(ctx, "output is 'TABLE', 'PROPERTY' or 'STREAM', not", &item);
        } else if (op_text_is(&key, "property")) {
            if (item.tag != FMT_TAG_STRING) return op_type_error(ctx);
            *property = item;
        } else {
            return op_refuse(ctx, "algo.submit has no option", &key);
        }
    }
    bool wants = opts->mode == ALG_MODE_PROPERTY;
    return wants == (property->tag != FMT_TAG_NULL)
               ? CN_OK
               : op_refuse(ctx, "option property goes with output 'PROPERTY'", nullptr);
}

static cn_status proc_slab(struct exec_ctx *ctx, mem_slab *slab)
{
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, slab));
    return slab->ptr != nullptr ? CN_OK : CN_ERR_INTERNAL;
}

static void proc_slab_put(struct exec_ctx *ctx, mem_slab slab)
{
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
}

/* algo.submit(name, args, opts) YIELD job: allowed only as an autocommit statement, whose commit is the submission. */
static cn_status proc_submit(struct exec_ctx *ctx, const val_ref *argv, uint32_t n, struct exec_proc_sink *sink)
{
    struct proc_state *state = (struct proc_state *)(void *)sink->state;
    const struct alg_env *env = proc_env(ctx);
    if (env == nullptr) return CN_ERR_INTERNAL;
    if (!ctx->autocommit) return exec_error(ctx, CN_ERR_SEMANTIC, EXEC_DETAIL_PROCEDURE_FAILED, nullptr, 0);
    if (state->stage == 2) {
        const val_ref row = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)state->job};
        return sink->row(sink, &row, 1);
    }
    const struct alg_desc *desc = proc_desc(&argv[0]);
    if (desc == nullptr) return op_refuse(ctx, "there is no algorithm", &argv[0]);
    mem_slab slab;
    CN_TRY(proc_slab(ctx, &slab));
    struct alg_job_opts opts;
    val_ref property;
    cn_status status = proc_opts(ctx, slab.ptr, proc_arg(argv, n, 2), &opts, &property);
    // The key of a property job is interned first, as SET does. It has its own CN_WAIT, then the submission starts with
    // a fresh wst.
    if (status == CN_OK && state->stage == 0 && property.tag != FMT_TAG_NULL) {
        status = store_intern_n(ctx->txn, &state->wst, ctx->wait, FMT_KS_NAMES, FMT_NAME_PROPERTY, 0, 0, &property, 1,
                                &state->property);
        if (status == CN_OK) state->wst = (struct store_wstate){0};
    }
    if (status == CN_OK) state->stage = 1;
    opts.property = state->property;
    struct alg_args args = {0};
    if (status == CN_OK) status = proc_args(ctx, slab.ptr, proc_arg(argv, n, 1), sink->graph, &args);
    // The run's plan checks the options now, so a refused job fails its submission rather than in the background.
    if (status == CN_OK) {
        struct alg_estimate est;
        const struct alg_input input = {.view = ctx->txn, .ctx = &ctx->run};
        status = alg_estimate(desc, &args, &input, &est);
    }
    if (status == CN_OK)
        status = proc_result(
            ctx, job_submit(ctx->txn, &ctx->run, env, desc, &args, &opts, &state->wst, ctx->wait, &state->job), 0,
            "this algorithm has no node column to write as a property");
    args_drop(ctx, &args);
    proc_slab_put(ctx, slab);
    if (status != CN_OK) return status;
    state->stage = 2;
    const val_ref row = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)state->job};
    return sink->row(sink, &row, 1);
}

static const char *proc_state_name(uint8_t state)
{
    static const char *const names[] = {"", "RUNNING", "WAIT_ACK", "PAUSED_DISK_FULL", "DONE", "FAILED", "CANCELLED"};
    return state < sizeof names / sizeof names[0] ? names[state] : "";
}

static val_ref proc_int(uint64_t value)
{
    return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)value};
}

/* algo.status(job) YIELD state, units_done, units_total, rows, bytes_read, bytes_written, temp_bytes, state_bytes,
 * pinned_bytes, acked: as of the job's last checkpoint. */
static cn_status proc_status(struct exec_ctx *ctx, const val_ref *argv, uint32_t, struct exec_proc_sink *sink)
{
    const struct alg_env *env = proc_env(ctx);
    if (env == nullptr) return CN_ERR_INTERNAL;
    uint64_t job = 0;
    CN_TRY(proc_job(ctx, &argv[0], &job));
    struct alg_job_status status;
    CN_TRY(proc_result(ctx, job_status(ctx->txn, &ctx->run, env, job, &status), job, ""));
    const char *name = proc_state_name(status.state);
    // The rows count is 128 bits; past an integer it goes out as a float.
    val_ref rows = proc_int(status.rows_lo);
    if (status.rows_hi != 0 || status.rows_lo > INT64_MAX)
        rows = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = (double)status.rows_hi * 0x1p64 + (double)status.rows_lo};
    uint8_t acked[24];
    base_wcursor cur = {acked, acked + sizeof acked};
    struct op_buf body = {{op_buf_write}, acked + 2, 0, sizeof acked - 2};
    const val_ref major = proc_int(status.acked.major), minor = proc_int(status.acked.minor);
    CN_TRY(val_encode(&major, &body.base));
    CN_TRY(val_encode(&minor, &body.base));
    // Two one-byte lengths, then the body, which is already in place.
    if (!base_wr_leb128(&cur, 2) || !base_wr_leb128(&cur, body.len) || cur.p != acked + 2) return CN_ERR_INTERNAL;
    const val_ref row[10] = {
        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, strlen(name)}},
        proc_int(status.units_done),
        status.units_total == UINT64_MAX ? (val_ref){.tag = FMT_TAG_NULL} : proc_int(status.units_total),
        rows,
        proc_int(status.bytes_read),
        proc_int(status.bytes_written),
        proc_int(status.temp_bytes),
        proc_int(status.state_bytes),
        proc_int(status.pinned_bytes),
        {.tag = FMT_TAG_LIST, .u.s = {acked, (uint64_t)(cur.p - acked) + body.len}},
    };
    return sink->row(sink, row, 10);
}

/* algo.output(job) YIELD major minor row: the committed rows of a TABLE or STREAM job, each a list, in order of
 * position. */
static cn_status proc_output(struct exec_ctx *ctx, const val_ref *argv, uint32_t, struct exec_proc_sink *sink)
{
    enum : uint32_t { HEAD = ALG_JOB_KEY_BYTES, KEY = HEAD + 16 };
    struct proc_state *state = (struct proc_state *)(void *)sink->state;
    const struct alg_env *env = proc_env(ctx);
    if (env == nullptr) return CN_ERR_INTERNAL;
    uint64_t job = 0;
    CN_TRY(proc_job(ctx, &argv[0], &job));
    CN_TRY(proc_known(ctx, env, job));
    // The keys are those of KS_JOB in the output's keyspace, then the position.
    uint8_t low[KEY + 1] = {0}, high[HEAD];
    alg_job_key(low, job);
    alg_job_key(high, job + 1);
    low[0] = high[0] = (uint8_t)(FMT_KS_JOBOUT >> 8);
    low[1] = high[1] = (uint8_t)FMT_KS_JOBOUT;
    base_put_be64(low + HEAD, state->taken.major);
    base_put_be64(low + HEAD + 8, state->taken.minor);
    mem_slab slab;
    CN_TRY(proc_slab(ctx, &slab));
    static_assert(sizeof(struct store_iter) <= MEM_SLAB_BYTES);
    struct store_iter *iter = slab.ptr;
    cn_status status =
        store_iter_open(iter, ctx->txn, &ctx->run, FMT_KS_JOBOUT, 0, 0,
                        (cn_slice){low, state->stage == 0 ? HEAD : KEY + 1}, (cn_slice){high, HEAD}, nullptr);
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            const cn_slice key = rows->row[i].key, value = rows->row[i].value;
            base_cursor cur = {value.ptr, value.ptr + value.len};
            val_ref row[3];
            if (key.len != KEY || !val_decode(&cur, &row[2]) || row[2].tag != FMT_TAG_LIST) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            const struct alg_pos pos = {base_be64(key.ptr + HEAD), base_be64(key.ptr + HEAD + 8)};
            row[0] = proc_int(pos.major);
            row[1] = proc_int(pos.minor);
            status = sink->row(sink, row, 3);
            if (status != CN_OK) break;
            state->taken = pos;
            state->stage = 1;
        }
    }
    store_iter_close(iter);
    proc_slab_put(ctx, slab);
    return status == CN_EOF ? CN_OK : status;
}

/* algo.ack(job, [major, minor]): the position commits with the statement. */
static cn_status proc_ack(struct exec_ctx *ctx, const val_ref *argv, uint32_t, struct exec_proc_sink *sink)
{
    struct proc_state *state = (struct proc_state *)(void *)sink->state;
    const struct alg_env *env = proc_env(ctx);
    if (env == nullptr) return CN_ERR_INTERNAL;
    uint64_t job = 0;
    CN_TRY(proc_job(ctx, &argv[0], &job));
    CN_TRY(proc_known(ctx, env, job));
    if (argv[1].tag != FMT_TAG_LIST) return op_type_error(ctx);
    base_cursor cur = {argv[1].u.s.ptr, argv[1].u.s.ptr + argv[1].u.s.len};
    uint64_t count = 0, bytes = 0;
    val_ref major, minor;
    if (!base_rd_leb128(&cur, &count) || !base_rd_leb128(&cur, &bytes) || count != 2 || !val_decode(&cur, &major) ||
        !val_decode(&cur, &minor) || major.tag != FMT_TAG_INTEGER || minor.tag != FMT_TAG_INTEGER)
        return op_refuse(ctx, "a position is a list of two integers", nullptr);
    const struct alg_pos pos = {(uint64_t)major.u.i, (uint64_t)minor.u.i};
    return proc_result(ctx, job_ack(ctx->txn, env, job, pos, &state->wst, ctx->wait), job, "");
}

/* algo.resume(job, {restart}) */
static cn_status proc_resume(struct exec_ctx *ctx, const val_ref *argv, uint32_t n, struct exec_proc_sink *)
{
    const struct alg_env *env = proc_env(ctx);
    if (env == nullptr) return CN_ERR_INTERNAL;
    uint64_t job = 0;
    CN_TRY(proc_job(ctx, &argv[0], &job));
    bool restart = false;
    mem_slab slab;
    CN_TRY(proc_slab(ctx, &slab));
    struct val_items *items = &((struct op_args *)slab.ptr)->map_items;
    const val_ref *opts = proc_arg(argv, n, 1);
    cn_status status = opts->tag == FMT_TAG_NULL ? CN_EOF : val_items_open(items, opts, ctx->run.pool);
    if (status == CN_ERR_TYPE) status = op_type_error(ctx);
    while (status == CN_OK) {
        val_ref key, item;
        status = val_items_next(items, &key, &item);
        if (status != CN_OK) break;
        if (key.tag != FMT_TAG_STRING || !op_text_is(&key, "restart"))
            status = op_refuse(ctx, "algo.resume has no option", &key);
        else if (item.tag != FMT_TAG_TRUE && item.tag != FMT_TAG_FALSE)
            status = op_type_error(ctx);
        else
            restart = item.tag == FMT_TAG_TRUE;
    }
    proc_slab_put(ctx, slab);
    if (status != CN_EOF) return status;
    return proc_result(ctx, job_resume(ctx->txn, &ctx->run, env, job, restart), job, "the job has ended");
}

static cn_status proc_cancel(struct exec_ctx *ctx, const val_ref *argv, uint32_t, struct exec_proc_sink *)
{
    const struct alg_env *env = proc_env(ctx);
    if (env == nullptr) return CN_ERR_INTERNAL;
    uint64_t job = 0;
    CN_TRY(proc_job(ctx, &argv[0], &job));
    CN_TRY(proc_known(ctx, env, job));
    return job_cancel(env, job);
}

/* algo.drop(job): returns once the job's task has deleted its rows and dropped its pin. */
static cn_status proc_drop(struct exec_ctx *ctx, const val_ref *argv, uint32_t, struct exec_proc_sink *)
{
    const struct alg_env *env = proc_env(ctx);
    if (env == nullptr) return CN_ERR_INTERNAL;
    uint64_t job = 0;
    CN_TRY(proc_job(ctx, &argv[0], &job));
    cn_status status = job_drop(env, job, ctx->wait);
    if (status == CN_ERR_NO_FRAME) return CN_PENDING; /* the task ended between two checks: called again */
    return status == CN_WAIT ? CN_WAIT : proc_result(ctx, status, job, "");
}

/* algo.estimate(name, args) YIELD fits, state_bytes, temp_bytes, page_reads, passes, rows, seconds, resumable. */
static cn_status proc_estimate(struct exec_ctx *ctx, const val_ref *argv, uint32_t n, struct exec_proc_sink *sink)
{
    const struct alg_desc *desc = proc_desc(&argv[0]);
    if (desc == nullptr) return op_refuse(ctx, "there is no algorithm", &argv[0]);
    mem_slab slab;
    CN_TRY(proc_slab(ctx, &slab));
    struct alg_args args;
    struct alg_estimate est = {0};
    cn_status status = proc_args(ctx, slab.ptr, proc_arg(argv, n, 1), sink->graph, &args);
    const struct alg_input input = {.view = ctx->txn, .ctx = &ctx->run};
    if (status == CN_OK) status = alg_estimate(desc, &args, &input, &est);
    args_drop(ctx, &args);
    proc_slab_put(ctx, slab);
    CN_TRY(status);
    const val_ref row[8] = {
        {.tag = est.fits ? FMT_TAG_TRUE : FMT_TAG_FALSE},
        proc_int(est.state_bytes),
        proc_int(est.temp_bytes),
        proc_int(est.page_reads_per_pass),
        est.passes == UINT64_MAX ? (val_ref){.tag = FMT_TAG_NULL} : proc_int(est.passes),
        {.tag = FMT_TAG_FLOAT, .u.f = (double)est.rows_hi * 0x1p64 + (double)est.rows_lo},
        {.tag = FMT_TAG_FLOAT, .u.f = est.seconds},
        {.tag = est.resumable_mid_run ? FMT_TAG_TRUE : FMT_TAG_FALSE},
    };
    return sink->row(sink, row, 8);
}

static const struct func_column submit_cols[] = {{"job", 3, INT_TAGS}};
static const struct func_column status_cols[] = {
    {"state", 5, STR_TAGS},
    {"units_done", 10, INT_TAGS},
    {"units_total", 11, INT_TAGS | NULL_TAG},
    {"rows", 4, NUM_TAGS},
    {"bytes_read", 10, INT_TAGS},
    {"bytes_written", 13, INT_TAGS},
    {"temp_bytes", 10, INT_TAGS},
    {"state_bytes", 11, INT_TAGS},
    {"pinned_bytes", 12, INT_TAGS},
    {"acked", 5, 1u << FMT_TAG_LIST},
};
static const struct func_column output_cols[] = {
    {"major", 5, INT_TAGS}, {"minor", 5, INT_TAGS}, {"row", 3, 1u << FMT_TAG_LIST}};
static const struct func_column estimate_cols[] = {
    {"fits", 4, BOOL_TAGS},
    {"state_bytes", 11, INT_TAGS},
    {"temp_bytes", 10, INT_TAGS},
    {"page_reads", 10, INT_TAGS},
    {"passes", 6, INT_TAGS | NULL_TAG},
    {"rows", 4, 1u << FMT_TAG_FLOAT},
    {"seconds", 7, 1u << FMT_TAG_FLOAT},
    {"resumable", 9, BOOL_TAGS},
};

struct proc_def {
    const char *name;
    exec_proc_fn *call;
    const struct func_column *outputs;
    uint32_t arg_types[3];
    uint16_t argc_min, argc_max;
    uint16_t n_outputs;
    uint8_t side_effect;
};

static const struct proc_def proc_defs[] = {
    {"algo.submit", proc_submit, submit_cols, {STR_TAGS, MAP_TAGS, MAP_TAGS}, 1, 3, 1, FUNC_FX_WRITES},
    {"algo.status", proc_status, status_cols, {INT_TAGS}, 1, 1, 10, FUNC_FX_READS},
    {"algo.output", proc_output, output_cols, {INT_TAGS}, 1, 1, 3, FUNC_FX_READS},
    {"algo.ack", proc_ack, nullptr, {INT_TAGS, 1u << FMT_TAG_LIST}, 2, 2, 0, FUNC_FX_WRITES},
    {"algo.resume", proc_resume, nullptr, {INT_TAGS, MAP_TAGS}, 1, 2, 0, FUNC_FX_WRITES},
    {"algo.cancel", proc_cancel, nullptr, {INT_TAGS}, 1, 1, 0, FUNC_FX_WRITES},
    {"algo.drop", proc_drop, nullptr, {INT_TAGS}, 1, 1, 0, FUNC_FX_WRITES},
    {"algo.estimate", proc_estimate, estimate_cols, {STR_TAGS, MAP_TAGS}, 1, 2, 8, FUNC_FX_READS},
};

/* The procedure names, each "algo." and a roster name. alg_register checks every one against the roster. */
static const char *const proc_names[] = {
    "algo.bfs",
    "algo.khop",
    "algo.sssp",
    "algo.closeness",
    "algo.harmonic",
    "algo.apsp",
    "algo.wcc",
    "algo.scc",
    "algo.kcore",
    "algo.msf",
    "algo.topological_sort",
    "algo.has_cycle",
    "algo.coloring",
    "algo.triangle_count",
    "algo.local_clustering",
    "algo.pagerank",
    "algo.label_propagation",
    "algo.random_walk",
    "algo.similarity",
    "algo.betweenness",
    "algo.louvain",
    "algo.leiden",
    "algo.max_flow",
    "algo.min_cut",
    "algo.matching_bipartite",
    "algo.matching_general",
    "algo.check",
};

cn_status alg_register(struct exec_funcs *funcs)
{
    static const exec_vtab vtab = {op_open, op_push, op_finish, op_park, op_unpark, op_close};
    const struct exec_op_decl decl = {
        .min_slabs = ALG_SLABS_MIN, .want_slabs = ALG_SLABS_MIN, .flags = EXEC_OP_PARK_INPUT | EXEC_OP_SEQUENCE};
    CN_TRY(exec_op_register(PLAN_OP_ALGORITHM, &vtab, &decl));
    const uint32_t list = 1u << FMT_TAG_LIST | 1u << FMT_TAG_NULL;
    for (uint32_t i = 0; i < sizeof proc_names / sizeof proc_names[0]; i++) {
        uint32_t len = (uint32_t)strlen(proc_names[i]);
        const struct alg_desc *desc = alg_find((cn_slice){(const uint8_t *)proc_names[i] + 5, len - 5});
        CN_ASSERT(desc != nullptr);
        const struct func_entry entry = {
            .name = proc_names[i],
            .name_len = len,
            .langs = OP_CALL_LANGS,
            .arg_types = {list, list, list, 1u << FMT_TAG_MAP | 1u << FMT_TAG_NULL,
                          1u << FMT_TAG_STRING | 1u << FMT_TAG_NULL, 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_NULL,
                          1u << FMT_TAG_STRING | 1u << FMT_TAG_NULL},
            .argc_max = OP_ARGS_MAX,
            .op_kind = PLAN_OP_ALGORITHM,
            .kind = FUNC_PROCEDURE_OPERATOR,
            .error_rule = FUNC_ERR_ANY,
            .side_effect = FUNC_FX_READS,
            .outputs = desc->cols,
            .n_outputs = (uint16_t)desc->n_cols,
        };
        CN_TRY(exec_func_register(funcs, &entry));
    }
    for (uint32_t i = 0; i < sizeof proc_defs / sizeof proc_defs[0]; i++) {
        const struct proc_def *def = &proc_defs[i];
        struct func_entry entry = {
            .name = def->name,
            .impl = (const void *)(uintptr_t)def->call,
            .name_len = (uint32_t)strlen(def->name),
            .langs = OP_CALL_LANGS,
            .argc_min = def->argc_min,
            .argc_max = def->argc_max,
            .kind = FUNC_PROCEDURE_TABLE,
            .error_rule = FUNC_ERR_ANY,
            .side_effect = def->side_effect,
            .outputs = def->outputs,
            .n_outputs = def->n_outputs,
        };
        memcpy(entry.arg_types, def->arg_types, sizeof def->arg_types);
        CN_TRY(exec_func_register(funcs, &entry));
    }
    return CN_OK;
}
