/* Value writers and statement options: a parameter value streamed in pieces is built in temp storage through
 * val_builder (a container's items, a streamed string, a key), the open containers sit on a paged stack, and the bound
 * value is kept as its inline encoding or, above 1,000 bytes, as a temp large value that the statement gives back when
 * its parameter is bound again or it is destroyed. Builder work runs as worker tasks, one per call. */
#include "api_cli.h"
#include "api_stmt.h"
#include "fmt_cursor.h"
#include "pc.h"
#include "tmp.h"
#include "val.h"

enum : uint32_t {
    WRITER_PIECE = 2048,
    WRITER_BATCH_BYTES = 65536,
    WRITER_BATCHES_DEFAULT = 2,
};

struct api_lob {
    struct api_lob *next;
    lob_loc loc;
    uint32_t param;
};

/* One open container: its items so far, and for a map whether the next item is a key. */
struct api_wframe {
    struct val_builder items;
    uint8_t tag;
    bool expect_key;
};
static_assert(sizeof(struct api_wframe) <= PC_ELEM_MAX);

struct api_writer {
    struct run_ctx ctx;
    struct base_error error;
    struct pc_stack frames;
    struct val_builder scalar; /* a streamed string, bytes or IRI in progress */
    struct val_builder key;    /* a map key in progress */
    _Atomic uint32_t cancel;
    uint64_t stmt; /* the statement's handle: a call finds the statement closed through it */
    uint64_t remaining;
    uint32_t param;
    uint32_t depth;
    uint32_t staged_len;
    uint8_t staged[API_PARAM_BYTES];
    lob_loc staged_lob;
    cn_status status;
    uint8_t root; /* 1 once the whole value is staged */
    bool open, stack_open, scalar_open, key_open, staged_is_lob;
};

enum writer_op : uint8_t { WOP_SCALAR = 1, WOP_BYTES, WOP_BEGIN, WOP_END, WOP_DISCARD };

struct writer_job {
    struct api_writer *w;
    const cn_value *value;
    const uint8_t *bytes;
    uint64_t n;
    uint32_t event;
    uint8_t op;
    bool bind;
};

struct emit_sink {
    struct val_sink base;
    struct val_builder *dst;
};

struct stage_sink {
    struct val_sink base;
    struct api_writer *w;
};

static cn_status emit_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct emit_sink *out = (struct emit_sink *)sink;
    return val_builder_append(out->dst, (cn_slice){bytes, n});
}

static cn_status stage_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct api_writer *w = ((struct stage_sink *)sink)->w;
    if (n > sizeof w->staged - w->staged_len) return CN_ERR_ARGUMENT;
    memcpy(w->staged + w->staged_len, bytes, n);
    w->staged_len += n;
    return CN_OK;
}

/* A value's encoding appended to dst: an inline one as val_encode writes it, a temp large one as its tag and content.
 */
static cn_status emit_value(struct val_builder *dst, struct run_ctx *ctx, const val_ref *value)
{
    if (value->tag != FMT_TAG_LOB_REF) {
        struct emit_sink sink = {.base.write = emit_write, .dst = dst};
        return val_encode(value, &sink.base);
    }
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    uint8_t piece[WRITER_PIECE];
    uint8_t tag = loc->lob.inner_tag;
    CN_TRY(val_builder_append(dst, (cn_slice){&tag, 1}));
    for (uint64_t off = 0; off < loc->lob.len;) {
        uint32_t n = 0;
        CN_TRY(lob_read(ctx->pool, nullptr, loc, off, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(val_builder_append(dst, (cn_slice){piece, n}));
        off += n;
    }
    return CN_OK;
}

/* A map key's encoding in the items: its length as LEB128, then its bytes. */
static cn_status key_bytes(struct val_builder *dst, struct run_ctx *ctx, const val_ref *key)
{
    struct val_reader reader;
    uint8_t head[10];
    uint8_t piece[WRITER_PIECE];
    CN_TRY(val_reader_open(&reader, key, ctx));
    base_wcursor cur = {head, head + sizeof head};
    if (!base_wr_leb128(&cur, reader.len)) return CN_ERR_ARGUMENT;
    CN_TRY(val_builder_append(dst, (cn_slice){head, (uint64_t)(cur.p - head)}));
    while (reader.pos < reader.len) {
        uint32_t n = 0;
        CN_TRY(val_reader_read(&reader, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(val_builder_append(dst, (cn_slice){piece, n}));
    }
    return CN_OK;
}

/* The value, or the whole of it when the writer has no open container: staged for the bind. A temp value's root may be
 * temp page 0, which the database place refuses, so it is checked as a value head. */
static cn_status root_stage(struct api_writer *w, const val_ref *value)
{
    if (value->tag == FMT_TAG_LOB_REF) {
        const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
        base_wcursor cur = {w->staged + 1, w->staged + sizeof w->staged};
        if (!fmt_lob_write(&loc->lob, FMT_LOB_HEAD, &cur)) return CN_ERR_ARGUMENT;
        w->staged[0] = FMT_TAG_LOB_REF;
        w->staged_len = (uint32_t)(cur.p - w->staged);
        w->staged_lob = *loc;
        w->staged_is_lob = true;
    } else {
        struct stage_sink sink = {.base.write = stage_write, .w = w};
        w->staged_len = 0;
        CN_TRY(val_encode(value, &sink.base));
    }
    w->root = 1;
    return CN_OK;
}

/* Copies the top frame out and back in, after the work on it, so the stack keeps its order. */
static cn_status top_peek(struct api_writer *w, struct api_wframe *frame)
{
    CN_TRY(pc_stack_pop(&w->frames, frame));
    return pc_stack_push(&w->frames, frame);
}

/* Whether the next item may be written here: a key (key true) only where a map expects one, a value anywhere a value
 * fits and no key is pending. */
static cn_status item_gate(struct api_writer *w, bool key)
{
    if (w->scalar_open || w->key_open) return CN_ERR_MISUSE;
    if (w->depth == 0) return key || w->root != 0 ? CN_ERR_MISUSE : CN_OK;
    struct api_wframe top;
    CN_TRY(top_peek(w, &top));
    if (top.tag != FMT_TAG_MAP) return key ? CN_ERR_MISUSE : CN_OK;
    return top.expect_key == key ? CN_OK : CN_ERR_MISUSE;
}

static cn_status emit_item(struct api_writer *w, const val_ref *value)
{
    if (w->depth == 0) return root_stage(w, value);
    struct api_wframe top;
    CN_TRY(pc_stack_pop(&w->frames, &top));
    cn_status status = emit_value(&top.items, &w->ctx, value);
    if (status == CN_OK && top.tag == FMT_TAG_MAP) top.expect_key = true;
    cn_status pushed = pc_stack_push(&w->frames, &top);
    return status != CN_OK ? status : pushed;
}

static cn_status emit_key(struct api_writer *w, const val_ref *key)
{
    struct api_wframe top;
    CN_TRY(pc_stack_pop(&w->frames, &top));
    cn_status status = key_bytes(&top.items, &w->ctx, key);
    if (status == CN_OK) top.expect_key = false;
    cn_status pushed = pc_stack_push(&w->frames, &top);
    return status != CN_OK ? status : pushed;
}

static cn_status scalar_finish(struct api_writer *w)
{
    val_ref value = {0};
    cn_status status = val_builder_finish(&w->scalar, &value);
    if (status == CN_OK) status = emit_item(w, &value);
    val_builder_close(&w->scalar);
    w->scalar_open = false;
    return status;
}

static cn_status key_finish(struct api_writer *w)
{
    val_ref key = {0};
    cn_status status = val_builder_finish(&w->key, &key);
    if (status == CN_OK) status = emit_key(w, &key);
    val_builder_close(&w->key);
    w->key_open = false;
    return status;
}

struct room {
    struct val_sink base;
    uint8_t *bytes;
    uint32_t len;
};

static cn_status room_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct room *out = (struct room *)sink;
    if (n > API_PARAM_BYTES - out->len) return CN_ERR_UNSUPPORTED;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static cn_status writer_scalar(struct api_writer *w, const cn_value *value)
{
    bool text = value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES ||
                (value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_IRI);
    CN_TRY(item_gate(w, false));
    if (!text) {
        // Encoded, then read back as the value the items take.
        uint8_t encoded[API_PARAM_BYTES];
        struct room room = {.base.write = room_write, .bytes = encoded};
        val_ref scalar = {0};
        CN_TRY(api_value_encode(value, &room.base));
        base_cursor cur = {encoded, encoded + room.len};
        if (!val_decode(&cur, &scalar)) return CN_ERR_INTERNAL;
        return emit_item(w, &scalar);
    }
    const uint8_t *ptr = value->type == CN_TYPE_RDF_TERM ? value->u.term.lexical : value->u.bytes.ptr;
    uint64_t len = value->type == CN_TYPE_RDF_TERM ? value->u.term.lexical_len : value->u.bytes.len;
    uint8_t tag = value->type == CN_TYPE_STRING  ? FMT_TAG_STRING
                  : value->type == CN_TYPE_BYTES ? FMT_TAG_BYTES
                                                 : FMT_TAG_IRI;
    if (!(value->flags & CN_VALUE_LARGE) && len != 0 && ptr == nullptr) return CN_ERR_ARGUMENT;
    CN_TRY(val_builder_init(&w->scalar, &w->ctx, tag));
    w->scalar_open = true;
    if (value->flags & CN_VALUE_LARGE) {
        w->remaining = len;
        return len == 0 ? scalar_finish(w) : CN_OK;
    }
    if (len != 0) CN_TRY(val_builder_append(&w->scalar, (cn_slice){ptr, len}));
    w->remaining = 0;
    return scalar_finish(w);
}

static cn_status writer_bytes(struct api_writer *w, const uint8_t *bytes, uint64_t n)
{
    if (!w->key_open && !w->scalar_open) return CN_ERR_MISUSE;
    if (n == 0) return CN_OK;
    if (w->key_open) return val_builder_append(&w->key, (cn_slice){bytes, n});
    if (n > w->remaining) return CN_ERR_ARGUMENT;
    CN_TRY(val_builder_append(&w->scalar, (cn_slice){bytes, n}));
    w->remaining -= n;
    return w->remaining == 0 ? scalar_finish(w) : CN_OK;
}

static cn_status writer_key_begin(struct api_writer *w)
{
    CN_TRY(item_gate(w, true));
    CN_TRY(val_builder_init(&w->key, &w->ctx, FMT_TAG_STRING));
    w->key_open = true;
    return CN_OK;
}

static cn_status writer_begin(struct api_writer *w, uint32_t event)
{
    uint8_t tag = event == CN_VE_MAP_BEGIN ? FMT_TAG_MAP : FMT_TAG_LIST;
    CN_TRY(item_gate(w, false));
    if (!w->stack_open) {
        CN_TRY(pc_stack_open(&w->frames, &w->ctx, sizeof(struct api_wframe)));
        w->stack_open = true;
    }
    struct api_wframe frame = {.tag = tag, .expect_key = tag == FMT_TAG_MAP};
    CN_TRY(val_builder_init(&frame.items, &w->ctx, tag));
    cn_status status = pc_stack_push(&w->frames, &frame);
    if (status != CN_OK) {
        val_builder_close(&frame.items);
        return status;
    }
    w->depth++;
    return CN_OK;
}

/* Ends the key, the container or the whole value; *bind is set when the whole value is staged. */
static cn_status writer_end(struct api_writer *w, bool *bind)
{
    *bind = false;
    if (w->key_open) return key_finish(w);
    if (w->scalar_open) return CN_ERR_ARGUMENT;
    if (w->depth == 0) {
        if (w->root == 0) return CN_ERR_MISUSE;
        *bind = true;
        return CN_OK;
    }
    struct api_wframe frame;
    CN_TRY(top_peek(w, &frame));
    if (frame.tag == FMT_TAG_MAP && !frame.expect_key) return CN_ERR_ARGUMENT;
    CN_TRY(pc_stack_pop(&w->frames, &frame));
    val_ref value = {0};
    cn_status status = val_builder_finish(&frame.items, &value);
    if (status == CN_OK) {
        w->depth--;
        status = emit_item(w, &value);
        *bind = status == CN_OK && w->depth == 0;
    } else {
        w->status = status;
    }
    val_builder_close(&frame.items);
    return status;
}

/* Frees what an unfinished value holds. The bound value of the parameter is left as it was. */
static cn_status writer_discard(struct api_writer *w)
{
    if (w->key_open) val_builder_close(&w->key);
    if (w->scalar_open) val_builder_close(&w->scalar);
    w->key_open = false;
    w->scalar_open = false;
    while (w->depth > 0) {
        struct api_wframe frame;
        if (pc_stack_pop(&w->frames, &frame) != CN_OK) break;
        val_builder_close(&frame.items);
        w->depth--;
    }
    if (w->stack_open) pc_stack_close(&w->frames);
    w->stack_open = false;
    if (w->staged_is_lob) lob_drop_temp(&w->ctx, &w->staged_lob);
    w->staged_is_lob = false;
    w->staged_len = 0;
    w->root = 0;
    w->remaining = 0;
    w->status = CN_OK;
    return CN_OK;
}

/* A builder or temp failure makes the writer unusable; a refused argument or call leaves it as it was. */
static cn_status writer_fail(struct api_writer *w, cn_status status)
{
    if (status != CN_OK && status != CN_ERR_ARGUMENT && status != CN_ERR_MISUSE && status != CN_ERR_UNSUPPORTED)
        w->status = status;
    return status;
}

static cn_status writer_run(struct writer_job *job)
{
    struct api_writer *w = job->w;
    cn_status status = CN_OK;
    if (job->op == WOP_DISCARD) return writer_discard(w);
    if (w->status != CN_OK) return w->status;
    switch (job->op) {
    case WOP_SCALAR: status = writer_scalar(w, job->value); break;
    case WOP_BYTES: status = writer_bytes(w, job->bytes, job->n); break;
    case WOP_BEGIN: status = job->event == CN_VE_MAP_KEY ? writer_key_begin(w) : writer_begin(w, job->event); break;
    default: status = writer_end(w, &job->bind); break;
    }
    return writer_fail(w, status);
}

static enum sch_turn_result writer_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct writer_job *job = state;
    cn_status result = writer_run(job);
    *status = result == CN_WAIT ? CN_ERR_INTERNAL : result;
    return SCH_DONE;
}

/* The writer and its statement, referenced and the connection's call held, for one call. */
struct writer_call {
    struct api_runtime *runtime;
    struct api_writer *w;
    struct api_stmt *stmt;
    uint32_t writer_slot;
    uint32_t stmt_slot;
};

static cn_status writer_enter(cn_value_writer handle, struct writer_call *call)
{
    void *object = nullptr;
    CN_TRY(api_enter(&call->runtime));
    cn_status status = api_acquire(call->runtime, handle.v, CN_KIND_VALUE_WRITER, &object);
    if (status == CN_OK) {
        call->w = object;
        call->writer_slot = api_slot_of(handle.v);
        status = api_acquire(call->runtime, call->w->stmt, CN_KIND_STMT, &object);
        if (status != CN_OK) api_release(call->runtime, call->writer_slot);
    }
    if (status == CN_OK) {
        call->stmt = object;
        call->stmt_slot = api_slot_of(call->w->stmt);
        status = api_call_begin(call->stmt->conn);
        if (status != CN_OK) {
            api_release(call->runtime, call->stmt_slot);
            api_release(call->runtime, call->writer_slot);
        }
    }
    if (status != CN_OK) api_leave();
    return status;
}

static void writer_leave(struct writer_call *call)
{
    api_call_end(call->stmt->conn);
    api_release(call->runtime, call->stmt_slot);
    api_release(call->runtime, call->writer_slot);
    api_leave();
}

static cn_status writer_work(struct writer_call *call, struct writer_job *job)
{
    job->w = call->w;
    return api_task_run(call->runtime->sch, writer_turn, job);
}

/* Binds the staged value to the writer's parameter. The temp large value joins the statement's list first, so a failure
 * before the bind leaves nothing to give back twice. */
static cn_status writer_bind(struct writer_call *call)
{
    struct api_writer *w = call->w;
    struct api_stmt *stmt = call->stmt;
    struct api_param *param = &stmt->params[w->param];
    struct api_lob *node = nullptr;
    void *room = nullptr;
    if (w->staged_is_lob) {
        if (mem_chunk_alloc(&stmt->chunk, sizeof *node, 8, &room) != CN_OK) return CN_ERR_MEMORY_LIMIT;
        node = room;
    }
    if (param->value == nullptr) {
        if (mem_chunk_alloc(&stmt->chunk, API_PARAM_BYTES, 1, &room) != CN_OK) return CN_ERR_MEMORY_LIMIT;
        param->value = room;
    }
    api_lobs_rebind(call->runtime, stmt, w->param);
    if (node != nullptr) {
        node->loc = w->staged_lob;
        node->param = w->param;
        node->next = stmt->lobs;
        stmt->lobs = node;
        w->staged_is_lob = false;
    }
    memcpy(param->value, w->staged, w->staged_len);
    param->value_len = w->staged_len;
    return CN_OK;
}

static void writer_on_close(struct api_runtime *runtime, void *object)
{
    struct writer_job job = {.w = object, .op = WOP_DISCARD};
    (void)api_task_run(runtime->sch, writer_turn, &job);
    job.w->open = false;
}

static bool name_is(const struct api_param *param, const char *name, uint64_t len)
{
    return api_pieces_equal(&param->name, (const uint8_t *)name, len);
}

static cn_status writer_open(struct api_runtime *runtime, struct api_stmt *stmt, cn_stmt handle, const char *name,
                             uint64_t name_len, uint32_t index, cn_value_writer *out)
{
    uint32_t i = index;
    if (index == API_PARAM_BY_NAME)
        for (i = 0; i < stmt->n_params && !name_is(&stmt->params[i], name, name_len);) i++;
    if (i >= stmt->n_params) return CN_ERR_ARGUMENT;
    struct api_param *param = &stmt->params[i];
    if (param->writer != nullptr && param->writer->open) return CN_ERR_MISUSE;
    if (param->writer == nullptr) {
        void *room = nullptr;
        if (mem_chunk_alloc(&stmt->chunk, sizeof(struct api_writer), 8, &room) != CN_OK) return CN_ERR_MEMORY_LIMIT;
        param->writer = room;
    }
    struct api_writer *w = param->writer;
    memset(w, 0, sizeof *w);
    w->ctx = (struct run_ctx){.runtime = runtime->mem,
                              .account = stmt->account,
                              .temp = stmt->engine->temp,
                              .pool = stmt->engine->pool,
                              .cancel = &w->cancel,
                              .error = &w->error};
    w->stmt = handle.v;
    w->param = i;
    w->open = true;
    cn_status status = api_handle_new(runtime, CN_KIND_VALUE_WRITER, w, api_slot_of(handle.v), &out->v);
    if (status != CN_OK) {
        w->open = false;
        out->v = 0;
    }
    return status;
}

static cn_status value_begin(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index,
                             cn_value_writer *out)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    if (out == nullptr || (name == nullptr && name_len != 0)) return CN_ERR_ARGUMENT;
    out->v = 0;
    CN_TRY(api_enter(&runtime));
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_STMT, &object);
    if (status != CN_OK) {
        api_leave();
        return status;
    }
    struct api_stmt *stmt = object;
    status = api_call_begin(stmt->conn);
    if (status == CN_OK) {
        status = writer_open(runtime, stmt, handle, name, name_len, index, out);
        api_call_end(stmt->conn);
    }
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    return status;
}

cn_status cn_bind_value_begin(cn_stmt handle, const char *name, uint64_t name_len, cn_value_writer *out)
{
    return value_begin(handle, name, name_len, API_PARAM_BY_NAME, out);
}

cn_status cn_cli_bind_value_begin_at(cn_stmt handle, uint32_t index, cn_value_writer *out)
{
    return index == API_PARAM_BY_NAME ? CN_ERR_ARGUMENT : value_begin(handle, nullptr, 0, index, out);
}

cn_status cn_value_writer_scalar(cn_value_writer handle, const cn_value *value)
{
    struct writer_call call;
    if (value == nullptr) return CN_ERR_ARGUMENT;
    CN_TRY(writer_enter(handle, &call));
    struct writer_job job = {.op = WOP_SCALAR, .value = value};
    cn_status status = writer_work(&call, &job);
    writer_leave(&call);
    return status;
}

cn_status cn_value_writer_bytes(cn_value_writer handle, const void *bytes, uint32_t n)
{
    struct writer_call call;
    if (bytes == nullptr && n != 0) return CN_ERR_ARGUMENT;
    CN_TRY(writer_enter(handle, &call));
    struct writer_job job = {.op = WOP_BYTES, .bytes = bytes, .n = n};
    cn_status status = writer_work(&call, &job);
    writer_leave(&call);
    return status;
}

cn_status cn_value_writer_begin(cn_value_writer handle, cn_value_event container)
{
    struct writer_call call;
    if (container != CN_VE_LIST_BEGIN && container != CN_VE_MAP_BEGIN && container != CN_VE_MAP_KEY)
        return CN_ERR_ARGUMENT;
    CN_TRY(writer_enter(handle, &call));
    struct writer_job job = {.op = WOP_BEGIN, .event = container};
    cn_status status = writer_work(&call, &job);
    writer_leave(&call);
    return status;
}

cn_status cn_value_writer_end(cn_value_writer handle)
{
    struct writer_call call;
    CN_TRY(writer_enter(handle, &call));
    struct writer_job job = {.op = WOP_END};
    cn_status status = writer_work(&call, &job);
    if (status == CN_OK && job.bind) status = writer_bind(&call);
    writer_leave(&call);
    if (status == CN_OK && job.bind) return api_handle_close(handle.v, CN_KIND_VALUE_WRITER, writer_on_close);
    return status;
}

cn_status cn_value_writer_close(cn_value_writer handle)
{
    return api_handle_close(handle.v, CN_KIND_VALUE_WRITER, writer_on_close);
}

struct drop_job {
    struct api_lob *lobs;
    const struct run_ctx *ctx;
};

static enum sch_turn_result drop_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct drop_job *job = state;
    for (struct api_lob *node = job->lobs; node != nullptr; node = node->next) lob_drop_temp(job->ctx, &node->loc);
    *status = CN_OK;
    return SCH_DONE;
}

static void lobs_drop(struct api_runtime *runtime, struct api_stmt *stmt, struct api_lob *lobs)
{
    _Atomic uint32_t cancel = 0;
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    struct run_ctx ctx = {.runtime = runtime->mem,
                          .account = stmt->account,
                          .temp = stmt->engine->temp,
                          .pool = stmt->engine->pool,
                          .cancel = &cancel,
                          .error = &error};
    struct drop_job job = {.lobs = lobs, .ctx = &ctx};
    (void)api_task_run(runtime->sch, drop_turn, &job);
}

/* The temp large values of the statement's writers, given back before the statement's account is closed. */
void api_writer_stmt_destroy(struct api_runtime *runtime, struct api_stmt *stmt)
{
    if (stmt->lobs == nullptr) return;
    lobs_drop(runtime, stmt, stmt->lobs);
    stmt->lobs = nullptr;
}

/* A parameter takes a new value: its old temp large values are given back now. An open result may still read them, so
 * they wait for the statement's destroy or for the next rebind after the result closes. */
void api_lobs_rebind(struct api_runtime *runtime, struct api_stmt *stmt, uint32_t param)
{
    if (atomic_load_explicit(&stmt->result_open, memory_order_acquire) != 0) return;
    struct api_lob *drop = nullptr;
    for (struct api_lob **link = &stmt->lobs; *link != nullptr;) {
        if ((*link)->param != param) {
            link = &(*link)->next;
            continue;
        }
        struct api_lob *node = *link;
        *link = node->next;
        node->next = drop;
        drop = node;
    }
    if (drop != nullptr) lobs_drop(runtime, stmt, drop);
}

cn_status cn_stmt_set_u64(cn_stmt handle, uint32_t option, uint64_t value)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    CN_TRY(api_enter(&runtime));
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_STMT, &object);
    if (status != CN_OK) {
        api_leave();
        return status;
    }
    struct api_stmt *stmt = object;
    status = api_call_begin(stmt->conn);
    if (status == CN_OK) {
        switch (option) {
        case CN_STMT_RESULT_CREDIT_BYTES:
            if (value < WRITER_BATCH_BYTES || value > (uint64_t)WRITER_BATCH_BYTES * CN_CREDIT_BATCHES_MAX ||
                value % WRITER_BATCH_BYTES != 0)
                status = CN_ERR_ARGUMENT;
            else
                stmt->credit = (uint32_t)(value / WRITER_BATCH_BYTES);
            break;
        case CN_STMT_PRIORITY:
            if (value < SCH_TICKETS_MIN || value > SCH_TICKETS_MAX)
                status = CN_ERR_ARGUMENT;
            else
                stmt->tickets = (uint32_t)value;
            break;
        case CN_STMT_TIMEOUT_MS: stmt->timeout_ms = value; break;
        case CN_STMT_EXPLAIN_GRANT_BYTES:
            // 0 restores the admission preview; else whole slabs, at least the statement minimum.
            if (value != 0 && (value % MEM_SLAB_BYTES != 0 || value < (uint64_t)MEM_STATEMENT_MIN_SLABS * MEM_SLAB_BYTES ||
                               value / MEM_SLAB_BYTES > UINT32_MAX))
                status = CN_ERR_ARGUMENT;
            else
                stmt->explain_grant_slabs = (uint32_t)(value / MEM_SLAB_BYTES);
            break;
        default: status = CN_ERR_ARGUMENT; break;
        }
        api_call_end(stmt->conn);
    }
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    return status;
}

/* Credit and tickets of a new run: the statement's own, or the defaults. */
uint32_t api_stmt_credit(const struct api_stmt *stmt)
{
    return stmt->credit != 0 ? stmt->credit : WRITER_BATCHES_DEFAULT;
}

uint32_t api_stmt_tickets(const struct api_stmt *stmt)
{
    return stmt->tickets != 0 ? stmt->tickets : SCH_TICKETS_DEFAULT;
}

/* The statement's temp large value that a parameter's encoding names: the run's table keeps it out of its counts. */
cn_status api_lob_foreign(const struct api_stmt *stmt, struct exec_lobs *lobs, const struct fmt_lob *lob)
{
    for (const struct api_lob *node = stmt->lobs; node != nullptr; node = node->next)
        if (node->loc.lob.root.page_id == lob->root.page_id) return exec_lob_foreign(lobs, &node->loc);
    return CN_ERR_INTERNAL;
}

/* Test hook: the content of a bound string or bytes parameter from off, inline or temp large, and its length. */
struct read_job {
    const struct api_stmt *stmt;
    const struct api_param *param;
    struct run_ctx ctx;
    uint64_t off;
    uint8_t *dst;
    uint32_t cap;
    uint32_t n;
    uint64_t len;
};

static enum sch_turn_result read_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct read_job *job = state;
    base_cursor cur = {job->param->value, job->param->value + job->param->value_len};
    val_ref value = {0};
    struct val_reader reader;
    *status = val_decode(&cur, &value) ? CN_OK : CN_ERR_INTERNAL;
    if (*status == CN_OK && value.tag == FMT_TAG_LOB_REF) {
        lob_loc loc = {0};
        memcpy(&loc.lob, value.u.raw, sizeof loc.lob);
        loc.file = tmp_space_slot(job->stmt->engine->temp);
        loc.lease = buf_file_lease(job->stmt->engine->pool, loc.file);
        value = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(value.u.raw, &loc, sizeof loc);
    }
    if (*status == CN_OK) *status = val_reader_open(&reader, &value, &job->ctx);
    if (*status == CN_OK) {
        job->len = reader.len;
        reader.pos = job->off;
        *status = reader.pos <= reader.len ? CN_OK : CN_ERR_ARGUMENT;
    }
    if (*status == CN_OK && reader.pos < reader.len)
        *status = val_reader_read(&reader, job->dst, job->cap, &job->n);
    else if (*status == CN_OK)
        job->n = 0;
    if (*status == CN_EOF) *status = CN_OK;
    return SCH_DONE;
}

cn_status api_stmt_param_read(cn_stmt handle, const char *name, uint64_t name_len, uint64_t off, uint8_t *dst,
                              uint32_t cap, uint32_t *n, uint64_t *len)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    CN_TRY(api_enter(&runtime));
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_STMT, &object);
    if (status == CN_OK) {
        struct api_stmt *stmt = object;
        status = api_call_begin(stmt->conn);
        if (status == CN_OK) {
            uint32_t i = 0;
            while (i < stmt->n_params && !name_is(&stmt->params[i], name, name_len)) i++;
            if (i == stmt->n_params || stmt->params[i].value == nullptr) {
                status = CN_ERR_ARGUMENT;
            } else {
                _Atomic uint32_t cancel = 0;
                struct base_error error;
                base_error_set(&error, CN_OK, 0, nullptr);
                struct read_job job = {.stmt = stmt,
                                       .param = &stmt->params[i],
                                       .ctx = {.runtime = runtime->mem,
                                               .account = stmt->account,
                                               .temp = stmt->engine->temp,
                                               .pool = stmt->engine->pool,
                                               .cancel = &cancel,
                                               .error = &error},
                                       .off = off,
                                       .dst = dst,
                                       .cap = cap};
                status = api_task_run(runtime->sch, read_turn, &job);
                *n = job.n;
                *len = job.len;
            }
            api_call_end(stmt->conn);
        }
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return status;
}
