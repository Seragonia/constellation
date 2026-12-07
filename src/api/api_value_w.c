/* Value writers and statement options: a parameter value streamed in pieces is logged to a temp stream as it comes,
 * each container, streamed scalar and key as a begin record and every other byte as data, while a stack of the open
 * ones counts their items and bytes; a container's head needs both, so when the whole value ends the log is replayed
 * into one encoded builder with each head in place. The bound value is kept as its inline encoding or, above 1,000
 * bytes, as a temp large value that the statement gives back when its parameter is bound again or it is destroyed.
 * Builder work runs as worker tasks, one per call. */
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

/* Log records: a begin names the tag of what opens (0 for a map key), data carries its length and bytes. */
enum : uint8_t { REC_BEGIN = 1, REC_DATA = 2, REC_KEY = 0 };

struct api_lob {
    struct api_lob *next;
    lob_loc loc;
    uint32_t param;
};

/* One open container, streamed scalar or key: its begin's place in the log, its items (a map counts entries) and body
 * bytes so far, and for a map whether the next item is a key. */
struct api_wframe {
    uint64_t ordinal;
    uint64_t count;
    uint64_t body_len;
    uint8_t tag;
    bool expect_key;
    bool key;
};

/* What a frame's head is built from at the replay. */
struct api_whead {
    uint64_t count;
    uint64_t body_len;
};

struct api_writer {
    struct run_ctx ctx;
    struct base_error error;
    struct tmp_stream log;
    struct pc_stack frames; /* the open frames below top */
    struct pc_array heads;  /* api_whead by begin ordinal */
    struct api_wframe top;
    _Atomic uint32_t cancel;
    uint64_t stmt; /* the statement's handle: a call finds the statement closed through it */
    uint64_t remaining;
    uint64_t begun;
    uint32_t param;
    uint32_t depth;
    uint32_t staged_len;
    uint8_t staged[API_PARAM_BYTES];
    lob_loc staged_lob;
    cn_status status;
    uint8_t root; /* 1 once the whole value is staged */
    bool open, log_open, stack_open, heads_open, scalar_open, key_open, staged_is_lob;
    mem_slab fn_slab; /* a host function's result writer: the slab it lives in */
};

/* The result writer of the host function running on this thread, which the API_FN_WRITER handle names. */
static thread_local struct api_writer *t_fn_writer;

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

static cn_status wlog_open(struct api_writer *w)
{
    if (w->log_open) return CN_OK;
    CN_TRY(tmp_stream_create(&w->ctx, TMP_FORWARD, &w->log));
    w->log_open = true;
    return CN_OK;
}

/* n bytes of the value, logged as data and counted in the open frame. */
static cn_status log_data(struct api_writer *w, const uint8_t *bytes, uint64_t n)
{
    uint8_t head[11] = {REC_DATA};
    base_wcursor cur = {head + 1, head + sizeof head};
    if (n == 0) return CN_OK;
    if (!base_wr_leb128(&cur, n)) return CN_ERR_INTERNAL;
    CN_TRY(tmp_stream_append(&w->log, (cn_slice){head, (uint64_t)(cur.p - head)}));
    CN_TRY(tmp_stream_append(&w->log, (cn_slice){bytes, n}));
    w->top.body_len += n;
    return CN_OK;
}

struct data_sink {
    struct val_sink base;
    struct api_writer *w;
};

static cn_status data_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return log_data(((struct data_sink *)sink)->w, bytes, n);
}

/* Whether the next item may be written here: a key (key true) only where a map expects one, a value anywhere a value
 * fits and no key is pending. */
static cn_status item_gate(struct api_writer *w, bool key)
{
    if (w->scalar_open || w->key_open) return CN_ERR_MISUSE;
    if (w->depth == 0) return key || w->root != 0 ? CN_ERR_MISUSE : CN_OK;
    if (w->top.tag != FMT_TAG_MAP) return key ? CN_ERR_MISUSE : CN_OK;
    return w->top.expect_key == key ? CN_OK : CN_ERR_MISUSE;
}

static cn_status frame_begin(struct api_writer *w, uint8_t tag, bool key)
{
    if (!w->stack_open) {
        CN_TRY(pc_stack_open(&w->frames, &w->ctx, sizeof(struct api_wframe)));
        w->stack_open = true;
    }
    if (!w->heads_open) {
        CN_TRY(pc_array_open(&w->heads, &w->ctx, sizeof(struct api_whead), 0));
        w->heads_open = true;
    }
    if (w->depth > 0) CN_TRY(pc_stack_push(&w->frames, &w->top));
    const uint8_t record[2] = {REC_BEGIN, key ? REC_KEY : tag};
    cn_status status = tmp_stream_append(&w->log, (cn_slice){record, sizeof record});
    if (status != CN_OK) {
        if (w->depth > 0) (void)pc_stack_pop(&w->frames, &w->top);
        return status;
    }
    w->top = (struct api_wframe){.ordinal = w->begun++, .tag = tag, .expect_key = tag == FMT_TAG_MAP, .key = key};
    w->depth++;
    return CN_OK;
}

/* The head of a frame as the replay writes it: a key's is a string head without its tag. */
static bool frame_head(uint8_t tag, bool key, const struct api_whead *head, uint8_t *bytes, uint32_t *len)
{
    const bool content = tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_IRI;
    struct fmt_value_head encoded = {.count = content ? head->body_len : head->count,
                                     .byte_len = head->body_len,
                                     .tag = key ? FMT_TAG_STRING : tag};
    base_wcursor cur = {bytes, bytes + 24};
    if (!fmt_value_head_encode(&encoded, &cur)) return false;
    *len = (uint32_t)(cur.p - bytes);
    if (key) {
        *len -= 1;
        memmove(bytes, bytes + 1, *len);
    }
    return true;
}

static cn_status root_finish(struct api_writer *w);

/* A whole item was logged in the open frame, or it is the whole value. */
static cn_status item_done(struct api_writer *w)
{
    if (w->depth == 0) return root_finish(w);
    w->top.count++;
    if (w->top.tag == FMT_TAG_MAP) w->top.expect_key = true;
    return CN_OK;
}

static cn_status frame_end(struct api_writer *w)
{
    const struct api_wframe child = w->top;
    const struct api_whead head = {child.count, child.body_len};
    uint8_t bytes[24];
    uint32_t head_len = 0;
    if (!frame_head(child.tag, child.key, &head, bytes, &head_len)) return CN_ERR_ARGUMENT;
    CN_TRY(pc_array_set(&w->heads, child.ordinal, &head));
    w->depth--;
    if (w->depth == 0) return root_finish(w);
    CN_TRY(pc_stack_pop(&w->frames, &w->top));
    w->top.body_len += head_len + child.body_len;
    if (!child.key) return item_done(w);
    w->top.expect_key = false;
    return CN_OK;
}

/* The replayed value: the first bytes in staged, moved to an encoded builder of the root's tag once they pass an inline
 * value. */
struct root_out {
    struct api_writer *w;
    struct val_builder builder;
    bool large;
};

static cn_status out_put(struct root_out *out, const uint8_t *bytes, uint64_t n)
{
    struct api_writer *w = out->w;
    if (!out->large && n <= FMT_INLINE_VALUE_MAX - w->staged_len) {
        memcpy(w->staged + w->staged_len, bytes, n);
        w->staged_len += (uint32_t)n;
        return CN_OK;
    }
    if (!out->large) {
        const uint8_t tag = w->staged_len > 0 ? w->staged[0] : bytes[0];
        cn_status status = val_builder_init_encoded(&out->builder, &w->ctx, tag);
        if (status != CN_OK) return status == CN_ERR_TYPE ? CN_ERR_ARGUMENT : status;
        out->large = true;
        if (w->staged_len == 0) {
            bytes++;
            n--;
        } else {
            CN_TRY(val_builder_append(&out->builder, (cn_slice){w->staged + 1, w->staged_len - 1u}));
        }
        w->staged_len = 0;
    }
    return val_builder_append(&out->builder, (cn_slice){bytes, n});
}

/* Buffered reads of the sealed log. */
struct log_in {
    struct tmp_reader reader;
    uint32_t at, len;
    uint8_t buf[WRITER_PIECE];
};

static cn_status log_take(struct log_in *in, uint8_t *dst, uint32_t n)
{
    for (uint32_t done = 0; done < n;) {
        if (in->at == in->len) {
            in->at = 0;
            cn_status status = tmp_stream_read(&in->reader, in->buf, sizeof in->buf, &in->len);
            if (status == CN_EOF) return done == 0 ? CN_EOF : CN_ERR_CORRUPT_TEMP;
            CN_TRY(status);
        }
        const uint32_t part = n - done < in->len - in->at ? n - done : in->len - in->at;
        memcpy(dst + done, in->buf + in->at, part);
        in->at += part;
        done += part;
    }
    return CN_OK;
}

/* Not inlined: its piece buffer stays out of root_finish, whose frame holds the log reader. */
[[gnu::noinline]] static cn_status replay(struct api_writer *w, struct log_in *in, struct root_out *out)
{
    uint64_t ordinal = 0;
    for (;;) {
        uint8_t record[2];
        cn_status status = log_take(in, record, 1);
        if (status == CN_EOF) return ordinal == w->begun ? CN_OK : CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        if (record[0] == REC_BEGIN) {
            struct api_whead head;
            uint8_t bytes[24];
            uint32_t len = 0;
            CN_TRY(log_take(in, record + 1, 1));
            CN_TRY(pc_array_get(&w->heads, ordinal++, &head));
            const bool key = record[1] == REC_KEY;
            if (!frame_head(key ? FMT_TAG_STRING : record[1], key, &head, bytes, &len)) return CN_ERR_ARGUMENT;
            CN_TRY(out_put(out, bytes, len));
            continue;
        }
        uint64_t n = 0;
        for (uint32_t shift = 0;; shift += 7) {
            uint8_t byte = 0;
            CN_TRY(log_take(in, &byte, 1));
            n |= (uint64_t)(byte & 0x7F) << shift;
            if ((byte & 0x80) == 0) break;
        }
        while (n > 0) {
            uint8_t piece[WRITER_PIECE];
            const uint32_t part = n < sizeof piece ? (uint32_t)n : (uint32_t)sizeof piece;
            CN_TRY(log_take(in, piece, part));
            CN_TRY(out_put(out, piece, part));
            n -= part;
        }
    }
}

static void log_close(struct api_writer *w)
{
    if (w->log_open) tmp_stream_drop(&w->log);
    if (w->heads_open) pc_array_close(&w->heads);
    if (w->stack_open) pc_stack_close(&w->frames);
    w->log_open = w->heads_open = w->stack_open = false;
    w->begun = 0;
}

/* The whole value is logged: replayed with its heads and staged for the bind, inline when it fits, checked as a value
 * either way. A failure leaves the writer unusable. */
static cn_status root_finish(struct api_writer *w)
{
    struct root_out out = {.w = w};
    static_assert(sizeof(struct log_in) <= 4096);
    struct log_in in = {0};
    w->staged_len = 0;
    cn_status status = tmp_stream_seal(&w->log);
    if (status == CN_OK) status = tmp_reader_open(&w->log, &in.reader);
    if (status == CN_OK) {
        status = replay(w, &in, &out);
        tmp_reader_close(&in.reader);
    }
    log_close(w);
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    if (status == CN_OK && out.large) {
        status = val_builder_finish(&out.builder, &value);
        if (status == CN_OK) {
            const lob_loc *loc = (const lob_loc *)(const void *)value.u.raw;
            base_wcursor cur = {w->staged + 1, w->staged + sizeof w->staged};
            w->staged_lob = *loc;
            w->staged_is_lob = true;
            if (!fmt_lob_write(&loc->lob, FMT_LOB_HEAD, &cur)) status = CN_ERR_ARGUMENT;
            w->staged[0] = FMT_TAG_LOB_REF;
            w->staged_len = (uint32_t)(cur.p - w->staged);
        }
    } else if (status == CN_OK) {
        base_cursor cur = {w->staged, w->staged + w->staged_len};
        if (!val_decode(&cur, &value) || cur.p != cur.end) status = CN_ERR_ARGUMENT;
    }
    if (out.large) val_builder_close(&out.builder);
    if (status != CN_OK) {
        w->status = status;
        return status;
    }
    w->root = 1;
    return CN_OK;
}

static cn_status writer_scalar(struct api_writer *w, const cn_value *value)
{
    bool text = value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES ||
                (value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_IRI);
    CN_TRY(item_gate(w, false));
    CN_TRY(wlog_open(w));
    if (!text) {
        struct data_sink sink = {.base.write = data_write, .w = w};
        CN_TRY(api_value_encode(value, &sink.base));
        return item_done(w);
    }
    const uint8_t *ptr = value->type == CN_TYPE_RDF_TERM ? value->u.term.lexical : value->u.bytes.ptr;
    uint64_t len = value->type == CN_TYPE_RDF_TERM ? value->u.term.lexical_len : value->u.bytes.len;
    uint8_t tag = value->type == CN_TYPE_STRING  ? FMT_TAG_STRING
                  : value->type == CN_TYPE_BYTES ? FMT_TAG_BYTES
                                                 : FMT_TAG_IRI;
    if (!(value->flags & CN_VALUE_LARGE) && len != 0 && ptr == nullptr) return CN_ERR_ARGUMENT;
    if (value->flags & CN_VALUE_LARGE) {
        CN_TRY(frame_begin(w, tag, false));
        w->scalar_open = true;
        w->remaining = len;
        if (len != 0) return CN_OK;
        w->scalar_open = false;
        return frame_end(w);
    }
    uint8_t head[11];
    base_wcursor cur = {head, head + sizeof head};
    if (!fmt_value_head_encode(&(struct fmt_value_head){.count = len, .tag = tag}, &cur)) return CN_ERR_ARGUMENT;
    CN_TRY(log_data(w, head, (uint64_t)(cur.p - head)));
    CN_TRY(log_data(w, ptr, len));
    return item_done(w);
}

static cn_status writer_bytes(struct api_writer *w, const uint8_t *bytes, uint64_t n)
{
    if (!w->key_open && !w->scalar_open) return CN_ERR_MISUSE;
    if (n == 0) return CN_OK;
    if (w->key_open) return log_data(w, bytes, n);
    if (n > w->remaining) return CN_ERR_ARGUMENT;
    CN_TRY(log_data(w, bytes, n));
    // A declared length of UINT64_MAX is unknown: the value ends at cn_value_writer_end.
    if (w->remaining == UINT64_MAX) return CN_OK;
    w->remaining -= n;
    if (w->remaining != 0) return CN_OK;
    w->scalar_open = false;
    return frame_end(w);
}

static cn_status writer_key_begin(struct api_writer *w)
{
    CN_TRY(item_gate(w, true));
    CN_TRY(frame_begin(w, FMT_TAG_STRING, true));
    w->key_open = true;
    return CN_OK;
}

static cn_status writer_begin(struct api_writer *w, uint32_t event)
{
    CN_TRY(item_gate(w, false));
    CN_TRY(wlog_open(w));
    return frame_begin(w, event == CN_VE_MAP_BEGIN ? FMT_TAG_MAP : FMT_TAG_LIST, false);
}

/* Ends the key, the container or the whole value; *bind is set when the whole value is staged. */
static cn_status writer_end(struct api_writer *w, bool *bind)
{
    *bind = false;
    if (w->key_open) {
        w->key_open = false;
        return frame_end(w);
    }
    if (w->scalar_open && w->remaining != UINT64_MAX) return CN_ERR_ARGUMENT;
    if (w->depth == 0) {
        if (w->root == 0) return CN_ERR_MISUSE;
        *bind = true;
        return CN_OK;
    }
    if (w->top.tag == FMT_TAG_MAP && !w->top.expect_key) return CN_ERR_ARGUMENT;
    w->scalar_open = false;
    CN_TRY(frame_end(w));
    *bind = w->depth == 0;
    return CN_OK;
}

/* Frees what an unfinished value holds. The bound value of the parameter is left as it was. */
static cn_status writer_discard(struct api_writer *w)
{
    log_close(w);
    if (w->staged_is_lob) lob_drop_temp(&w->ctx, &w->staged_lob);
    w->staged_is_lob = false;
    w->key_open = false;
    w->scalar_open = false;
    w->depth = 0;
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
    struct api_param *param = &API_PARAM(stmt, w->param);
    struct api_lob *node = nullptr;
    void *room = nullptr;
    if (w->staged_is_lob) {
        CN_TRY(api_chunk_alloc(call->runtime->mem, &stmt->chunk, sizeof *node, &room));
        node = room;
    }
    if (param->value == nullptr) {
        CN_TRY(api_chunk_alloc(call->runtime->mem, &stmt->chunk, API_PARAM_BYTES, &room));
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
        for (i = 0; i < stmt->n_params && !name_is(&API_PARAM(stmt, i), name, name_len);) i++;
    if (i >= stmt->n_params) return CN_ERR_ARGUMENT;
    struct api_param *param = &API_PARAM(stmt, i);
    if (param->writer != nullptr && param->writer->open) return CN_ERR_MISUSE;
    if (param->writer == nullptr) {
        void *room = nullptr;
        CN_TRY(api_chunk_alloc(runtime->mem, &stmt->chunk, sizeof(struct api_writer), &room));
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

/* A call on the host function's result writer runs here, on the worker: the value is staged and kept by api_host.c. */
static cn_status fn_writer_run(struct writer_job *job)
{
    if (t_fn_writer == nullptr) return CN_ERR_MISUSE;
    job->w = t_fn_writer;
    return writer_run(job);
}

cn_status api_fn_writer_open(const struct run_ctx *ctx, struct api_writer **out)
{
    mem_slab slab;
    static_assert(sizeof(struct api_writer) <= MEM_SLAB_BYTES);
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    struct api_writer *w = slab.ptr;
    memset(w, 0, sizeof *w);
    w->ctx = *ctx;
    w->ctx.error = &w->error;
    w->fn_slab = slab;
    w->open = true;
    t_fn_writer = w;
    *out = w;
    return CN_OK;
}

void api_fn_writer_leave(void)
{
    t_fn_writer = nullptr;
}

cn_status api_fn_writer_take(struct api_writer *w, const uint8_t **bytes, uint32_t *len)
{
    if (w->root == 0 || w->depth != 0 || w->scalar_open || w->key_open) return CN_ERR_MISUSE;
    *bytes = w->staged;
    *len = w->staged_len;
    // The temp large value is the caller's now.
    w->staged_is_lob = false;
    return CN_OK;
}

void api_fn_writer_close(struct api_writer *w)
{
    (void)writer_discard(w);
    mem_slab slab = w->fn_slab;
    mem_runtime *runtime = w->ctx.runtime;
    mem_account account = w->ctx.account;
    mem_slab_put(runtime, account, slab);
}

cn_status cn_value_writer_scalar(cn_value_writer handle, const cn_value *value)
{
    struct writer_call call;
    if (value == nullptr) return CN_ERR_ARGUMENT;
    if (handle.v == API_FN_WRITER) {
        struct writer_job job = {.op = WOP_SCALAR, .value = value};
        return fn_writer_run(&job);
    }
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
    if (handle.v == API_FN_WRITER) {
        struct writer_job job = {.op = WOP_BYTES, .bytes = bytes, .n = n};
        return fn_writer_run(&job);
    }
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
    if (handle.v == API_FN_WRITER) {
        struct writer_job job = {.op = WOP_BEGIN, .event = container};
        return fn_writer_run(&job);
    }
    CN_TRY(writer_enter(handle, &call));
    struct writer_job job = {.op = WOP_BEGIN, .event = container};
    cn_status status = writer_work(&call, &job);
    writer_leave(&call);
    return status;
}

cn_status cn_value_writer_end(cn_value_writer handle)
{
    struct writer_call call;
    if (handle.v == API_FN_WRITER) {
        struct writer_job job = {.op = WOP_END};
        return fn_writer_run(&job);
    }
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
    if (handle.v == API_FN_WRITER) {
        struct writer_job job = {.op = WOP_DISCARD};
        return fn_writer_run(&job);
    }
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
            while (i < stmt->n_params && !name_is(&API_PARAM(stmt, i), name, name_len)) i++;
            if (i == stmt->n_params || API_PARAM(stmt, i).value == nullptr) {
                status = CN_ERR_ARGUMENT;
            } else {
                _Atomic uint32_t cancel = 0;
                struct base_error error;
                base_error_set(&error, CN_OK, 0, nullptr);
                struct read_job job = {.stmt = stmt,
                                       .param = &API_PARAM(stmt, i),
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
