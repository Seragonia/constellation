/* Value writers, statement options: a value being streamed in pieces is logged to a temp large value as it is streamed,
 * each container being streamed, and each streamed scalar and key as a begin record, and every other byte as data; a
 * stack of the open ones is counted for how many items and bytes. The head of a container needs both so when the whole
 * value ends, the log is replayed into one encoded builder, with each head in place. The bound value is kept as its
 * inline encoding, or if the value is more than 1,000 bytes, it's kept as a temp large value; the statement will give
 * it back when the parameter is bound again or when the statement is destroyed. The builder work is done in worker
 * tasks, one per call, or one for a whole value that the engine itself writes. */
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
    BUILD_TURN_NS = 1000000,
};

/* Log records. A begin names the tag of what opens (0 for a map key). Data carries its length and bytes. A literal
 * comes before the data of an RDF literal, with the place its datatype id takes in that data and the datatype IRI. */
enum : uint8_t { REC_BEGIN = 1, REC_DATA = 2, REC_LITERAL = 3, REC_KEY = 0 };

/* A literal record of the bound value: the offset of the id, the length of the IRI, then the IRI. */
enum : uint32_t { LIT_HEAD = 10 };

struct api_lob {
    struct api_lob *next;
    lob_loc loc;
    uint32_t param;
};

/* One open container, streamed scalar or key: the place of its begin in the log, its items (a map counts entries) and
 * body bytes so far, and for a map whether the next item is a key. */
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
    struct lob_writer log; /* the value's log, a temp large value: read back without a slab of the account */
    lob_loc log_loc;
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
    struct lob_writer lits; /* the literal records, written at the replay */
    lob_loc lits_loc;
    uint64_t n_lits;
    cn_status status;
    uint8_t root; /* 1 once the whole value is staged */
    bool open, log_open, log_ended, log_lits, stack_open, heads_open, scalar_open, key_open;
    bool staged_is_lob, lits_open, lits_staged;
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
    CN_TRY(lob_write_begin(&w->log, &(struct lob_target){.ctx = &w->ctx}, FMT_TAG_BYTES));
    w->log_open = true;
    return CN_OK;
}

/* A temp large value takes its bytes whole, because only a database one waits on a freeze. */
static cn_status lob_put(struct lob_writer *lob, cn_slice bytes)
{
    cn_status status = lob_write(lob, bytes);
    return status == CN_WAIT ? CN_ERR_INTERNAL : status;
}

/* Logs n bytes of the value as data and counts them in the open frame. */
static cn_status log_data(struct api_writer *w, const uint8_t *bytes, uint64_t n)
{
    uint8_t head[11] = {REC_DATA};
    base_wcursor cur = {head + 1, head + sizeof head};
    if (n == 0) return CN_OK;
    if (!base_wr_leb128(&cur, n)) return CN_ERR_INTERNAL;
    CN_TRY(lob_put(&w->log, (cn_slice){head, (uint64_t)(cur.p - head)}));
    CN_TRY(lob_put(&w->log, (cn_slice){bytes, n}));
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
    cn_status status = lob_put(&w->log, (cn_slice){record, sizeof record});
    if (status != CN_OK) {
        if (w->depth > 0) (void)pc_stack_pop(&w->frames, &w->top);
        return status;
    }
    w->top = (struct api_wframe){.ordinal = w->begun++, .tag = tag, .expect_key = tag == FMT_TAG_MAP, .key = key};
    w->depth++;
    return CN_OK;
}

/* The head of a frame as the replay writes it. A key's head is a string head without its tag. */
static bool frame_head(uint8_t tag, bool key, const struct api_whead *head, uint8_t *bytes, uint32_t *len)
{
    const bool content = tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_IRI;
    struct fmt_value_head encoded = {
        .count = content ? head->body_len : head->count, .byte_len = head->body_len, .tag = key ? FMT_TAG_STRING : tag};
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

/* The replayed value: its first bytes in staged, moved to an encoded builder of the root's tag once they exceed an
 * inline value. A pass for the literal records only counts the bytes. */
struct root_out {
    struct api_writer *w;
    struct val_builder builder;
    uint64_t pos; /* the bytes of the encoding put so far */
    bool large;
    bool lits;
};

static cn_status out_put(struct root_out *out, const uint8_t *bytes, uint64_t n)
{
    struct api_writer *w = out->w;
    out->pos += n;
    if (out->lits) return CN_OK;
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

/* Buffered reads of the ended log. */
struct log_in {
    const struct api_writer *w;
    uint64_t off;
    uint32_t at, len;
    uint8_t buf[WRITER_PIECE];
};

static cn_status log_take(struct log_in *in, uint8_t *dst, uint32_t n)
{
    for (uint32_t done = 0; done < n;) {
        if (in->at == in->len) {
            in->at = 0;
            cn_status status =
                lob_read(in->w->ctx.pool, nullptr, &in->w->log_loc, in->off, in->buf, sizeof in->buf, &in->len);
            if (status == CN_EOF) return done == 0 ? CN_EOF : CN_ERR_CORRUPT_TEMP;
            CN_TRY(status);
            in->off += in->len;
        }
        const uint32_t part = n - done < in->len - in->at ? n - done : in->len - in->at;
        memcpy(dst + done, in->buf + in->at, part);
        in->at += part;
        done += part;
    }
    return CN_OK;
}

static cn_status log_leb(struct log_in *in, uint64_t *n)
{
    *n = 0;
    for (uint32_t shift = 0;; shift += 7) {
        uint8_t byte = 0;
        CN_TRY(log_take(in, &byte, 1));
        if (shift > 63) return CN_ERR_CORRUPT_TEMP;
        *n |= (uint64_t)(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) return CN_OK;
    }
}

/* Replays a literal record: the place of its id in the whole encoding and its IRI are added to the bound value's
 * records. */
static cn_status replay_literal(struct api_writer *w, struct log_in *in, const struct root_out *out)
{
    uint64_t id_at = 0, len = 0;
    uint8_t piece[256];
    CN_TRY(log_leb(in, &id_at));
    CN_TRY(log_leb(in, &len));
    if (!out->lits) {
        for (uint32_t part = 0; len > 0; len -= part) {
            part = len < sizeof piece ? (uint32_t)len : (uint32_t)sizeof piece;
            CN_TRY(log_take(in, piece, part));
        }
        return CN_OK;
    }
    if (!w->lits_open) {
        const struct lob_target target = {.ctx = &w->ctx};
        CN_TRY(lob_write_begin(&w->lits, &target, FMT_TAG_BYTES));
        w->lits_open = true;
    }
    uint8_t head[LIT_HEAD];
    base_put_le64(head, out->pos + id_at);
    head[8] = (uint8_t)len;
    head[9] = (uint8_t)(len >> 8);
    CN_TRY(lob_put(&w->lits, (cn_slice){head, sizeof head}));
    while (len > 0) {
        const uint32_t part = len < sizeof piece ? (uint32_t)len : (uint32_t)sizeof piece;
        CN_TRY(log_take(in, piece, part));
        CN_TRY(lob_put(&w->lits, (cn_slice){piece, part}));
        len -= part;
    }
    w->n_lits++;
    return CN_OK;
}

/* Not inlined, so that its piece buffer stays out of root_finish, whose frame holds the log reader. */
[[gnu::noinline]] static cn_status replay(struct api_writer *w, struct log_in *in, struct root_out *out)
{
    uint64_t ordinal = 0;
    for (;;) {
        if (atomic_load_explicit(w->ctx.cancel, memory_order_acquire) != 0) return CN_ERR_CANCELLED;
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
        if (record[0] == REC_LITERAL) {
            CN_TRY(replay_literal(w, in, out));
            continue;
        }
        uint64_t n = 0;
        CN_TRY(log_leb(in, &n));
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
    if (w->log_open) lob_write_abort(&w->log);
    if (w->log_ended) lob_drop_temp(&w->ctx, &w->log_loc);
    w->log_ended = w->log_lits = false;
    if (w->heads_open) pc_array_close(&w->heads);
    if (w->stack_open) pc_stack_close(&w->frames);
    w->log_open = w->heads_open = w->stack_open = false;
    w->begun = 0;
}

/* A second pass over the log once the value is built, so that the literal records take the slab the builder gave back.
 * Each record carries the place of its id in the whole encoding. */
[[gnu::noinline]] static cn_status literals_replay(struct api_writer *w)
{
    struct root_out out = {.w = w, .lits = true};
    struct log_in in = {.w = w};
    cn_status status = replay(w, &in, &out);
    if (!w->lits_open) return status;
    w->lits_open = false;
    if (status != CN_OK) {
        lob_write_abort(&w->lits);
        return status;
    }
    status = lob_write_end(&w->lits, &w->lits_loc);
    w->lits_staged = status == CN_OK;
    return status;
}

static cn_status stage_lob(struct api_writer *w, const lob_loc *loc)
{
    base_wcursor cur = {w->staged + 1, w->staged + sizeof w->staged};
    w->staged_lob = *loc;
    w->staged_is_lob = true;
    if (!fmt_lob_write(&loc->lob, FMT_LOB_HEAD, &cur)) return CN_ERR_INTERNAL;
    w->staged[0] = FMT_TAG_LOB_REF;
    w->staged_len = (uint32_t)(cur.p - w->staged);
    return CN_OK;
}

/* The whole value is logged: it is replayed with its heads and staged for the bind, inline when it fits, and checked as
 * a value either way. A failure leaves the writer unusable. */
static cn_status root_finish(struct api_writer *w)
{
    struct root_out out = {.w = w};
    static_assert(sizeof(struct log_in) <= 4096);
    struct log_in in = {.w = w};
    w->staged_len = 0;
    // The log is ended before the replay, so its slab goes back and can serve the builder.
    cn_status status = lob_write_end(&w->log, &w->log_loc);
    w->log_open = false;
    w->log_ended = status == CN_OK;
    if (status == CN_OK) status = replay(w, &in, &out);
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    if (status == CN_OK && out.large) {
        status = val_builder_finish(&out.builder, &value);
        if (status == CN_OK) {
            const lob_loc *loc = (const lob_loc *)(const void *)value.u.raw;
            status = stage_lob(w, loc);
        }
    } else if (status == CN_OK) {
        base_cursor cur = {w->staged, w->staged + w->staged_len};
        if (!val_decode(&cur, &value) || cur.p != cur.end) status = CN_ERR_ARGUMENT;
    }
    if (out.large) val_builder_close(&out.builder);
    if (status == CN_OK && w->log_lits) status = literals_replay(w);
    log_close(w);
    if (status != CN_OK) {
        w->status = status;
        return status;
    }
    w->root = 1;
    return CN_OK;
}

/* An RDF literal: a record of where its datatype id goes and of its IRI, then its encoding with id 0. */
static cn_status writer_literal(struct api_writer *w, const cn_value *value)
{
    uint64_t id_at = 0;
    cn_slice iri;
    CN_TRY(api_literal_check(value, &id_at, &iri));
    w->log_lits = true;
    uint8_t record[21] = {REC_LITERAL};
    base_wcursor cur = {record + 1, record + sizeof record};
    if (!base_wr_leb128(&cur, id_at) || !base_wr_leb128(&cur, iri.len)) return CN_ERR_INTERNAL;
    CN_TRY(lob_put(&w->log, (cn_slice){record, (uint64_t)(cur.p - record)}));
    CN_TRY(lob_put(&w->log, iri));
    struct data_sink sink = {.base.write = data_write, .w = w};
    CN_TRY(api_literal_encode(value, &sink.base));
    return item_done(w);
}

static cn_status writer_scalar(struct api_writer *w, const cn_value *value)
{
    bool text = value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES ||
                (value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_IRI);
    CN_TRY(item_gate(w, false));
    CN_TRY(wlog_open(w));
    if (value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_LITERAL) return writer_literal(w, value);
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
    // A declared length of UINT64_MAX means unknown: the value ends at cn_value_writer_end.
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

/* Ends the key, the container or the whole value. *bind is set when the whole value is staged. */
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
    if (w->lits_open) lob_write_abort(&w->lits);
    if (w->lits_staged) lob_drop_temp(&w->ctx, &w->lits_loc);
    w->staged_is_lob = w->lits_open = w->lits_staged = false;
    w->n_lits = 0;
    w->key_open = false;
    w->scalar_open = false;
    w->depth = 0;
    w->staged_len = 0;
    w->root = 0;
    w->remaining = 0;
    w->status = CN_OK;
    return CN_OK;
}

/* A builder or temp failure makes the writer unusable. A refused argument or call leaves it as it was. */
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
    case WOP_SCALAR:
        for (uint64_t i = 0; i < job->n && status == CN_OK; i++) status = writer_scalar(w, &job->value[i]);
        break;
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

/* The writer and its statement, both referenced, with the connection's call held, for one call. */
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
    CN_TRY(api_object_begin(handle.v, CN_KIND_VALUE_WRITER, nullptr, &call->runtime, &object, nullptr));
    call->w = object;
    call->writer_slot = api_slot_of(handle.v);
    cn_status status = api_acquire(call->runtime, call->w->stmt, CN_KIND_STMT, &object);
    if (status != CN_OK) api_release(call->runtime, call->writer_slot);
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
    struct api_lob *node = nullptr, *lits = nullptr;
    void *room = nullptr;
    if (w->staged_is_lob) {
        CN_TRY(api_chunk_alloc(call->runtime->mem, &stmt->chunk, sizeof *node, &room));
        node = room;
    }
    if (w->lits_staged) {
        CN_TRY(api_chunk_alloc(call->runtime->mem, &stmt->chunk, sizeof *lits, &room));
        lits = room;
    }
    if (param->value == nullptr) {
        CN_TRY(api_chunk_alloc(call->runtime->mem, &stmt->chunk, API_PARAM_BYTES, &room));
        param->value = room;
    }
    api_param_unhost(param);
    api_lobs_rebind(call->runtime, stmt, w->param);
    if (node != nullptr) {
        node->loc = w->staged_lob;
        node->param = w->param;
        node->next = stmt->lobs;
        stmt->lobs = node;
        w->staged_is_lob = false;
    }
    param->n_literals = 0;
    if (lits != nullptr) {
        *lits = (struct api_lob){.next = stmt->lobs, .loc = w->lits_loc, .param = w->param};
        stmt->lobs = lits;
        param->literals = w->lits_loc;
        param->n_literals = w->n_lits;
        w->lits_staged = false;
        w->n_lits = 0;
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

static cn_status writer_open(struct api_runtime *runtime, struct api_stmt *stmt, const char *name, uint64_t name_len,
                             uint32_t index, struct api_writer **out)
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
    w->param = i;
    w->open = true;
    *out = w;
    return CN_OK;
}

struct build_job {
    struct api_writer *w;
    struct api_conn *conn;
    struct sch_owner *owner;
    api_build_step *step;
    void *ctx;
    uint64_t deadline_ns, host_poll_ns;
};

static uint32_t build_poll(void *ctx)
{
    struct build_job *job = ctx;
    return api_poll(job->conn, job->owner, job->deadline_ns, &job->host_poll_ns, &job->w->cancel);
}

static enum sch_turn_result build_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    const struct build_job *job = state;
    const uint64_t until = os_now_monotonic_ns() + BUILD_TURN_NS;
    bool done = false;
    *status = sch_cancelled(job->owner) ? CN_ERR_CANCELLED : CN_OK;
    t_fn_writer = job->w;
    while (*status == CN_OK && !done && os_now_monotonic_ns() < until)
        *status = job->step(job->ctx, &job->w->cancel, &done);
    t_fn_writer = nullptr;
    if (*status == CN_OK && !done) return SCH_AGAIN;
    if (*status == CN_WAIT) *status = CN_ERR_INTERNAL;
    if (*status != CN_OK) (void)writer_discard(job->w);
    return SCH_DONE;
}

cn_status api_param_build(struct api_runtime *runtime, struct api_stmt *stmt, const char *name, uint64_t name_len,
                          uint32_t index, api_build_step *step, void *ctx)
{
    struct api_conn *conn = stmt->conn;
    struct writer_call call = {.runtime = runtime, .stmt = stmt};
    CN_TRY(writer_open(runtime, stmt, name, name_len, index, &call.w));
    const uint64_t now = os_now_monotonic_ns();
    struct build_job job = {.w = call.w,
                            .conn = conn,
                            .step = step,
                            .ctx = ctx,
                            .deadline_ns = api_deadline_ns(now, stmt->timeout_ms),
                            .host_poll_ns = now + (uint64_t)conn->interrupt_ms * 1000000u};
    struct sch_request request = {.turn = build_turn, .state = &job};
    cn_status status = sch_owner_open(runtime->sch, api_stmt_tickets(stmt), &conn->cancel, &job.owner);
    if (status == CN_OK) {
        request.owner = job.owner;
        status = sch_request_run(runtime->sch, &request, api_poll_period(conn, job.deadline_ns), build_poll, &job);
        sch_owner_close(runtime->sch, job.owner);
    }
    if (status == CN_OK) status = writer_bind(&call);
    if (status == CN_OK)
        call.w->open = false;
    else
        writer_on_close(runtime, call.w);
    return status;
}

static cn_status value_begin(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index, cn_value_writer *out)
{
    if (out == nullptr || (name == nullptr && name_len != 0)) return CN_ERR_ARGUMENT;
    out->v = 0;
    struct api_call call;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_STMT, nullptr));
    struct api_writer *w = nullptr;
    cn_status status = writer_open(call.runtime, call.object, name, name_len, index, &w);
    if (status == CN_OK) {
        w->stmt = handle.v;
        status = api_handle_new(call.runtime, CN_KIND_VALUE_WRITER, w, call.slot, &out->v);
        if (status != CN_OK) {
            w->open = false;
            out->v = 0;
        }
    }
    api_call_close(&call);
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

/* A call on the host function's result writer runs here, on the worker. The value is staged, and api_host.c keeps
 * it. */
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
    return cn_value_writer_scalars(handle, value, 1);
}

cn_status cn_value_writer_scalars(cn_value_writer handle, const cn_value *values, uint32_t n)
{
    struct writer_call call;
    if (values == nullptr && n != 0) return CN_ERR_ARGUMENT;
    if (handle.v == API_FN_WRITER) {
        struct writer_job job = {.op = WOP_SCALAR, .value = values, .n = n};
        return fn_writer_run(&job);
    }
    CN_TRY(writer_enter(handle, &call));
    struct writer_job job = {.op = WOP_SCALAR, .value = values, .n = n};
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

/* Gives back the temp large values of the statement's writers before the statement's account is closed. */
void api_writer_stmt_destroy(struct api_runtime *runtime, struct api_stmt *stmt)
{
    if (stmt->lobs == nullptr) return;
    lobs_drop(runtime, stmt, stmt->lobs);
    stmt->lobs = nullptr;
}

/* A parameter takes a new value, its old temp large values are now given back. An open result, or a batch that outlives
 * it, can still read them: then they are held until the statement's destroy or a rebind after the last of those. */
void api_lobs_rebind(struct api_runtime *runtime, struct api_stmt *stmt, uint32_t param)
{
    if (atomic_load_explicit(&stmt->results, memory_order_acquire) != 0) return;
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
    struct api_call call;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_STMT, nullptr));
    struct api_stmt *stmt = call.object;
    cn_status status = CN_OK;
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
        // 0 restores the admission preview. Any other value is whole slabs, at least the statement minimum.
        if (value != 0 && (value % MEM_SLAB_BYTES != 0 || value < (uint64_t)MEM_STATEMENT_MIN_SLABS * MEM_SLAB_BYTES ||
                           value / MEM_SLAB_BYTES > UINT32_MAX))
            status = CN_ERR_ARGUMENT;
        else
            stmt->explain_grant_slabs = (uint32_t)(value / MEM_SLAB_BYTES);
        break;
    default: status = CN_ERR_ARGUMENT; break;
    }
    api_call_close(&call);
    return status;
}

/* The credit and tickets of a new run: the statement's own, or the defaults. */
uint32_t api_stmt_credit(const struct api_stmt *stmt)
{
    return stmt->credit != 0 ? stmt->credit : WRITER_BATCHES_DEFAULT;
}

uint32_t api_stmt_tickets(const struct api_stmt *stmt)
{
    return stmt->tickets != 0 ? stmt->tickets : SCH_TICKETS_DEFAULT;
}

/* The statement's temp large value that a parameter's encoding names, which the run's table keeps out of its counts. */
cn_status api_lob_foreign(const struct api_stmt *stmt, struct exec_lobs *lobs, const struct fmt_lob *lob)
{
    for (const struct api_lob *node = stmt->lobs; node != nullptr; node = node->next)
        if (node->loc.lob.root.page_id == lob->root.page_id) return exec_lob_foreign(lobs, &node->loc);
    return CN_ERR_INTERNAL;
}

/* A writer encodes only the LOB header. The read restores the owning database's temp file and lease. */
cn_status api_writer_decode(const struct run_ctx *ctx, base_cursor *cur, val_ref *out)
{
    if (!val_decode(cur, out)) return CN_ERR_INTERNAL;
    if (out->tag == FMT_TAG_LOB_REF) {
        lob_loc loc = {0};
        memcpy(&loc.lob, out->u.raw, sizeof loc.lob);
        loc.file = tmp_space_slot(ctx->temp);
        loc.lease = buf_file_lease(ctx->pool, loc.file);
        memcpy(out->u.raw, &loc, sizeof loc);
    }
    return CN_OK;
}

/* Test hook: the content of a bound string or bytes parameter from off, whether inline or temp large, and its
 * length. */
struct read_job {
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
    *status = api_writer_decode(&job->ctx, &cur, &value);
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
    struct api_call call;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_STMT, nullptr));
    struct api_stmt *stmt = call.object;
    cn_status status = CN_OK;
    uint32_t i = 0;
    while (i < stmt->n_params && !name_is(&API_PARAM(stmt, i), name, name_len)) i++;
    if (i == stmt->n_params || API_PARAM(stmt, i).value == nullptr) {
        status = CN_ERR_ARGUMENT;
    } else {
        _Atomic uint32_t cancel = 0;
        struct base_error error;
        base_error_set(&error, CN_OK, 0, nullptr);
        struct read_job job = {.param = &API_PARAM(stmt, i),
                               .ctx = {.runtime = call.runtime->mem,
                                       .account = stmt->account,
                                       .temp = stmt->engine->temp,
                                       .pool = stmt->engine->pool,
                                       .cancel = &cancel,
                                       .error = &error},
                               .off = off,
                               .dst = dst,
                               .cap = cap};
        status = api_task_run(call.runtime->sch, read_turn, &job);
        *n = job.n;
        *len = job.len;
    }
    api_call_close(&call);
    return status;
}

/* A run's interning of the IRIs of its literals, kept across CN_WAIT: the next record is at read, with done records
 * before it. A large value is then copied in one call with the ids in place, each found again without waiting. */
struct api_lit_apply {
    uint64_t read, done;
};

static cn_status lit_read(const struct api_run *run, const lob_loc *loc, uint64_t off, uint8_t *dst, uint32_t n)
{
    for (uint32_t got = 0; got < n;) {
        uint32_t part = 0;
        cn_status status = lob_read(run->engine->pool, nullptr, loc, off + got, dst + got, n - got, &part);
        if (status == CN_EOF || (status == CN_OK && part == 0)) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        got += part;
    }
    return CN_OK;
}

/* The record at *read: the offset of the id and the id of the IRI, interned or found. *read moves past it. */
static cn_status lit_next(struct api_run *run, const struct api_param *param, uint8_t *iri, uint64_t *read,
                          uint64_t *at, uint8_t id[8])
{
    uint8_t head[LIT_HEAD];
    CN_TRY(lit_read(run, &param->literals, *read, head, sizeof head));
    *at = base_le64(head);
    const uint32_t len = head[8] | (uint32_t)head[9] << 8;
    CN_TRY(lit_read(run, &param->literals, *read + LIT_HEAD, iri, len));
    const val_ref term = {.tag = FMT_TAG_IRI, .u.s = {iri, len}};
    uint64_t value = 0;
    CN_TRY(exec_eval_term_id(&run->ctx, 0, &term, &value));
    base_put_le64(id, value);
    *read += LIT_HEAD + len;
    return CN_OK;
}

static cn_status lit_write(struct lob_writer *copy, const uint8_t *bytes, uint32_t n)
{
    cn_status status = lob_write(copy, (cn_slice){bytes, n});
    return status == CN_WAIT ? CN_ERR_INTERNAL : status;
}

/* A bound value belongs to the statement. A host result belongs to its writer until the caller takes it. */
static cn_status lit_copy(struct api_run *run, struct api_param *param, uint8_t *iri, struct api_writer *writer)
{
    const lob_loc *src;
    if (writer != nullptr) {
        src = &writer->staged_lob;
    } else {
        // The statement's own locator of its large value, as api_lob_foreign finds it.
        val_ref ref;
        base_cursor cur = {param->value, param->value + param->value_len};
        if (!val_decode(&cur, &ref)) return CN_ERR_INTERNAL;
        const struct fmt_lob *lob = &((const lob_loc *)(const void *)ref.u.raw)->lob;
        const struct api_lob *node = run->stmt->lobs;
        while (node != nullptr && node->loc.lob.root.page_id != lob->root.page_id) node = node->next;
        if (node == nullptr) return CN_ERR_INTERNAL;
        src = &node->loc;
    }
    struct lob_writer copy;
    const struct lob_target target = {.ctx = &run->ctx.run};
    CN_TRY(lob_write_begin(&copy, &target, src->lob.inner_tag));
    cn_status status = CN_OK;
    uint64_t read = 0, copied = 0;
    uint8_t piece[2048];
    for (uint64_t k = 0; status == CN_OK && k <= param->n_literals; k++) {
        uint64_t at = src->lob.len + 1;
        uint8_t id[8];
        if (k < param->n_literals) status = lit_next(run, param, iri, &read, &at, id);
        // A large value's content starts after its tag.
        while (status == CN_OK && copied < at - 1) {
            const uint32_t part = at - 1 - copied < sizeof piece ? (uint32_t)(at - 1 - copied) : (uint32_t)sizeof piece;
            status = lit_read(run, src, copied, piece, part);
            if (status == CN_OK) status = lit_write(&copy, piece, part);
            copied += part;
        }
        if (status == CN_OK && k < param->n_literals) {
            status = lit_write(&copy, id, 8);
            copied += 8;
        }
    }
    lob_loc loc;
    if (status != CN_OK) {
        lob_write_abort(&copy);
        return status == CN_WAIT ? CN_ERR_INTERNAL : status;
    }
    CN_TRY(lob_write_end(&copy, &loc));
    if (writer != nullptr) {
        lob_drop_temp(&writer->ctx, &writer->staged_lob);
        return stage_lob(writer, &loc);
    }
    status = exec_lob_ref(run->ctx.lobs, &loc);
    if (status != CN_OK) {
        lob_drop_temp(&run->ctx.run, &loc);
        return status;
    }
    void *room = nullptr;
    CN_TRY(api_chunk_alloc(run->runtime->mem, &run->chunk, API_PARAM_BYTES, &room));
    uint8_t *value = room;
    base_wcursor out = {value + 1, value + API_PARAM_BYTES};
    value[0] = FMT_TAG_LOB_REF;
    if (!fmt_lob_write(&loc.lob, FMT_LOB_HEAD, &out)) return CN_ERR_INTERNAL;
    param->value = value;
    param->value_len = (uint32_t)(out.p - value);
    return CN_OK;
}

static cn_status literals_apply(struct api_run *run, struct api_param *param, struct api_writer *writer)
{
    struct api_lit_apply *a = param->apply;
    const bool large = param->value[0] == FMT_TAG_LOB_REF;
    mem_slab slab = {0};
    mem_runtime *mem = run->runtime->mem;
    cn_status status = mem_slab_get(mem, run->account, &slab);
    if (status == CN_ERR_NO_GRANT && mem_grant_grow(mem, run->account, 1))
        status = mem_slab_get(mem, run->account, &slab);
    CN_TRY(status);
    // Every IRI is interned first, so a wait comes back here with nothing half written.
    while (status == CN_OK && a->done < param->n_literals) {
        uint64_t at = 0;
        uint8_t id[8];
        status = lit_next(run, param, slab.ptr, &a->read, &at, id);
        if (status == CN_OK && !large) {
            if (at + 8 > param->value_len)
                status = CN_ERR_CORRUPT_TEMP;
            else
                memcpy(param->value + at, id, 8);
        }
        if (status == CN_OK) a->done++;
    }
    if (status == CN_OK && large) status = lit_copy(run, param, slab.ptr, writer);
    mem_slab_put(mem, run->account, slab);
    if (status == CN_OK) param->literals_done = true;
    return status;
}

cn_status api_literals_apply(struct api_run *run, struct api_param *param)
{
    if (param->apply == nullptr) {
        void *room = nullptr;
        CN_TRY(api_chunk_alloc(run->runtime->mem, &run->chunk, sizeof *param->apply, &room));
        param->apply = memset(room, 0, sizeof *param->apply);
    }
    return literals_apply(run, param, nullptr);
}

cn_status api_fn_writer_take(struct api_writer *w, struct api_run *run, const uint8_t **bytes, uint32_t *len)
{
    if (w->root == 0 || w->depth != 0 || w->scalar_open || w->key_open) return CN_ERR_MISUSE;
    if (w->n_lits != 0) {
        struct api_lit_apply apply = {0};
        struct api_param param = {.value = w->staged,
                                  .value_len = w->staged_len,
                                  .literals = w->lits_loc,
                                  .n_literals = w->n_lits,
                                  .apply = &apply};
        CN_TRY(literals_apply(run, &param, w));
    }
    *bytes = w->staged;
    *len = w->staged_len;
    // The temp large value is caller's now.
    w->staged_is_lob = false;
    return CN_OK;
}
