/* Values across the boundary: batch cells as cn_value, typed column copies, scalar text, and the reader that walks
 * lists, maps and paths. */
#include <math.h>

#include "api_stmt.h"
#include "exec_internal.h"

enum : int64_t { DAY_SECONDS = 86400, SECOND_NANOS = 1000000000 };

static int64_t raw_i64(const uint8_t *raw, uint32_t at)
{
    int64_t value = 0;
    memcpy(&value, raw + at, sizeof value);
    return value;
}

static int32_t raw_i32(const uint8_t *raw, uint32_t at)
{
    int32_t value = 0;
    memcpy(&value, raw + at, sizeof value);
    return value;
}

/* Splits seconds into whole days and the nanoseconds of the day, rounding toward the past. */
static void seconds_split(int64_t seconds, uint32_t nanos, int64_t *days, int64_t *day_nanos)
{
    int64_t day = seconds / DAY_SECONDS;
    if (seconds % DAY_SECONDS < 0) day--;
    *days = day;
    *day_nanos = (seconds - day * DAY_SECONDS) * SECOND_NANOS + nanos;
}

void api_value_from_val(const val_ref *value, cn_value *out)
{
    const uint8_t *raw = value->u.raw;
    *out = (cn_value){.type = CN_TYPE_NULL};
    switch (value->tag) {
    case FMT_TAG_NULL: break;
    case FMT_TAG_UNBOUND: out->type = CN_TYPE_UNBOUND; break;
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE:
        out->type = CN_TYPE_BOOL;
        out->u.boolean = value->tag == FMT_TAG_TRUE;
        break;
    case FMT_TAG_INTEGER:
        out->type = CN_TYPE_INT64;
        out->u.i64 = value->u.i;
        break;
    case FMT_TAG_FLOAT:
        out->type = CN_TYPE_FLOAT64;
        out->u.f64 = value->u.f;
        break;
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
        out->type = value->tag == FMT_TAG_STRING ? CN_TYPE_STRING : CN_TYPE_BYTES;
        out->u.bytes.ptr = value->u.s.ptr;
        out->u.bytes.len = value->u.s.len;
        break;
    case FMT_TAG_IRI:
        out->type = CN_TYPE_RDF_TERM;
        out->u.term.kind = CN_RDF_IRI;
        out->u.term.lexical = value->u.s.ptr;
        out->u.term.lexical_len = (uint32_t)value->u.s.len;
        break;
    case FMT_TAG_BLANK_NODE:
        out->type = CN_TYPE_RDF_TERM;
        out->u.term.kind = CN_RDF_BLANK;
        break;
    case FMT_TAG_PROPERTY:
        out->type = CN_TYPE_PROPERTY;
        out->u.bytes.ptr = value->u.s.ptr;
        out->u.bytes.len = value->u.s.len;
        break;
    case FMT_TAG_NODE:
        out->type = CN_TYPE_NODE;
        out->u.node.graph = (uint64_t)raw_i64(raw, 0);
        out->u.node.id = (uint64_t)raw_i64(raw, 8);
        break;
    case FMT_TAG_RELATIONSHIP:
        out->type = CN_TYPE_RELATIONSHIP;
        out->u.relationship.graph = (uint64_t)raw_i64(raw, 0);
        out->u.relationship.start = (uint64_t)raw_i64(raw, 8);
        out->u.relationship.end = (uint64_t)raw_i64(raw, 24);
        out->u.relationship.id = (uint64_t)raw_i64(raw, 32);
        // The type, which cn_element_open needs to find the relationship, follows the identity in the last 8 bytes of
        // the union.
        memcpy(out->u.raw + 32, raw + 16, 8);
        break;
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP:
    case FMT_TAG_VALUE_MAP:
    case FMT_TAG_OBJECT_PATH:
    case FMT_TAG_PATH: {
        out->type = value->tag == FMT_TAG_LIST                                     ? CN_TYPE_LIST
                    : value->tag == FMT_TAG_SET                                    ? CN_TYPE_SET
                    : value->tag == FMT_TAG_MAP || value->tag == FMT_TAG_VALUE_MAP ? CN_TYPE_MAP
                                                                                   : CN_TYPE_PATH;
        // The union member is a slice only for a container. Other tags hold raw bytes there.
        base_cursor body = {value->u.s.ptr, value->u.s.ptr == nullptr ? nullptr : value->u.s.ptr + value->u.s.len};
        (void)base_rd_leb128(&body, &out->u.container.count);
        break;
    }
    case FMT_TAG_DATE:
        out->type = CN_TYPE_DATE;
        out->u.temporal.days = raw_i64(raw, 0);
        break;
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
        out->type = value->tag == FMT_TAG_TIME ? CN_TYPE_TIME : CN_TYPE_LOCAL_TIME;
        out->u.temporal.nanos = raw_i64(raw, 0);
        if (value->tag == FMT_TAG_TIME) out->u.temporal.offset_seconds = raw_i32(raw, 8);
        break;
    case FMT_TAG_LOCAL_DATETIME:
        out->type = CN_TYPE_LOCAL_DATETIME;
        seconds_split(raw_i64(raw, 0), (uint32_t)raw_i32(raw, 8), &out->u.temporal.days, &out->u.temporal.nanos);
        break;
    case FMT_TAG_DATETIME: {
        uint16_t zone = 0;
        cn_slice name = {0};
        memcpy(&zone, raw + 16, sizeof zone);
        out->type = CN_TYPE_DATETIME;
        out->u.temporal.offset_seconds = raw_i32(raw, 12);
        seconds_split(raw_i64(raw, 0) + out->u.temporal.offset_seconds, (uint32_t)raw_i32(raw, 8),
                      &out->u.temporal.days, &out->u.temporal.nanos);
        if (zone != 0 && val_tz_name(val_tz_table(), zone, &name)) {
            out->u.temporal.zone = (const char *)name.ptr;
            out->u.temporal.zone_len = (uint32_t)name.len;
        }
        break;
    }
    case FMT_TAG_DURATION:
        out->type = CN_TYPE_DURATION;
        out->u.duration.months = raw_i64(raw, 0);
        out->u.duration.days = raw_i64(raw, 8);
        out->u.duration.seconds = raw_i64(raw, 16);
        out->u.duration.nanos = raw_i32(raw, 24);
        break;
    case FMT_TAG_UUID:
        out->type = CN_TYPE_UUID;
        memcpy(out->u.uuid, raw, sizeof out->u.uuid);
        break;
    case FMT_TAG_VECTOR:
        // The body: the element kind, the dimension as a little-endian u32, then the elements. A reader's long item has
        // no body here, only its type, and is read through a lob.
        out->type = CN_TYPE_VECTOR;
        if (value->u.s.ptr == nullptr || value->u.s.len < 5) break;
        out->u.vector.element = value->u.s.ptr[0];
        out->u.vector.dim = (uint32_t)raw_i32(value->u.s.ptr, 1);
        out->u.vector.data = value->u.s.ptr + 5;
        break;
    default:
        // A small decimal or RDF literal gives its type here and its text from api_value_lend. A large one gives only
        // its type.
        out->type = value->tag == FMT_TAG_DECIMAL       ? CN_TYPE_DECIMAL
                    : value->tag == FMT_TAG_VECTOR      ? CN_TYPE_VECTOR
                    : value->tag == FMT_TAG_RDF_LITERAL ? CN_TYPE_RDF_TERM
                                                        : CN_TYPE_ANY;
        if (value->tag == FMT_TAG_LOB_REF) {
            // A large value keeps its type: a scalar is read through a lob, a container or path through a reader.
            const uint8_t inner = ((const lob_loc *)(const void *)value->u.raw)->lob.inner_tag;
            out->type = inner == FMT_TAG_BYTES                                  ? CN_TYPE_BYTES
                        : inner == FMT_TAG_STRING                               ? CN_TYPE_STRING
                        : inner == FMT_TAG_DECIMAL                              ? CN_TYPE_DECIMAL
                        : inner == FMT_TAG_VECTOR                               ? CN_TYPE_VECTOR
                        : inner == FMT_TAG_LIST                                 ? CN_TYPE_LIST
                        : inner == FMT_TAG_SET                                  ? CN_TYPE_SET
                        : inner == FMT_TAG_RDF_LITERAL || inner == FMT_TAG_IRI  ? CN_TYPE_RDF_TERM
                        : inner == FMT_TAG_MAP || inner == FMT_TAG_VALUE_MAP    ? CN_TYPE_MAP
                        : inner == FMT_TAG_PATH || inner == FMT_TAG_OBJECT_PATH ? CN_TYPE_PATH
                                                                                : CN_TYPE_ANY;
            out->flags = CN_VALUE_LARGE;
            if (out->type == CN_TYPE_RDF_TERM) out->u.term.kind = inner == FMT_TAG_IRI ? CN_RDF_IRI : CN_RDF_LITERAL;
            // A large string or bytes value is stored as its LEB128 length, then its content. The content length is the
            // one L for which L + leb128_size(L) equals the stored length.
            const uint64_t stored = ((const lob_loc *)(const void *)value->u.raw)->lob.len;
            for (uint64_t head = 1; head <= 10 && (inner == FMT_TAG_STRING || inner == FMT_TAG_BYTES); head++) {
                if (stored < head) break;
                uint64_t len = stored - head, size = 1;
                for (uint64_t rest = len >> 7; rest != 0; rest >>= 7) size++;
                if (size == head) {
                    out->u.bytes.len = len;
                    break;
                }
            }
        }
    }
}

uint32_t api_value_column_type(uint32_t tags)
{
    uint32_t type = CN_TYPE_ANY;
    tags &= ~(1u << FMT_TAG_NULL | 1u << FMT_TAG_UNBOUND);
    if (tags & 1u << FMT_TAG_VALUE_MAP) tags = (tags & ~(1u << FMT_TAG_VALUE_MAP)) | 1u << FMT_TAG_MAP;
    if (tags & 1u << FMT_TAG_OBJECT_PATH) tags = (tags & ~(1u << FMT_TAG_OBJECT_PATH)) | 1u << FMT_TAG_PATH;
    if (tags == 0 || tags >> FMT_TAG_LOB_REF != 0) return CN_TYPE_ANY;
    for (uint8_t tag = 0; tag < FMT_TAG_LOB_REF; tag++) {
        if ((tags & 1u << tag) == 0) continue;
        cn_value one;
        api_value_from_val(&(val_ref){.tag = tag}, &one);
        if (one.type == CN_TYPE_ANY || (type != CN_TYPE_ANY && one.type != type)) return CN_TYPE_ANY;
        type = one.type;
    }
    return type;
}

cn_status api_value_to_val(const cn_value *value, val_ref *out)
{
    uint8_t *raw = out->u.raw;
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (value->flags != 0) return CN_ERR_ARGUMENT;
    switch (value->type) {
    case CN_TYPE_NULL: return CN_OK;
    case CN_TYPE_BOOL:
        if (value->u.boolean > 1) return CN_ERR_ARGUMENT;
        out->tag = value->u.boolean ? FMT_TAG_TRUE : FMT_TAG_FALSE;
        return CN_OK;
    case CN_TYPE_INT64:
        out->tag = FMT_TAG_INTEGER;
        out->u.i = value->u.i64;
        return CN_OK;
    case CN_TYPE_FLOAT64:
        out->tag = FMT_TAG_FLOAT;
        out->u.f = value->u.f64;
        return CN_OK;
    case CN_TYPE_STRING:
    case CN_TYPE_BYTES:
        if (value->u.bytes.ptr == nullptr && value->u.bytes.len != 0) return CN_ERR_ARGUMENT;
        out->tag = value->type == CN_TYPE_STRING ? FMT_TAG_STRING : FMT_TAG_BYTES;
        out->u.s = (cn_slice){value->u.bytes.ptr, value->u.bytes.len};
        return CN_OK;
    case CN_TYPE_RDF_TERM:
        if (value->u.term.kind != CN_RDF_IRI || (value->u.term.lexical == nullptr && value->u.term.lexical_len != 0))
            return CN_ERR_UNSUPPORTED;
        out->tag = FMT_TAG_IRI;
        out->u.s = (cn_slice){value->u.term.lexical, value->u.term.lexical_len};
        return CN_OK;
    case CN_TYPE_DATE:
        out->tag = FMT_TAG_DATE;
        memcpy(raw, &value->u.temporal.days, 8);
        return CN_OK;
    case CN_TYPE_LOCAL_TIME:
    case CN_TYPE_TIME:
        out->tag = value->type == CN_TYPE_TIME ? FMT_TAG_TIME : FMT_TAG_LOCAL_TIME;
        memcpy(raw, &value->u.temporal.nanos, 8);
        if (value->type == CN_TYPE_TIME) memcpy(raw + 8, &value->u.temporal.offset_seconds, 4);
        return CN_OK;
    case CN_TYPE_LOCAL_DATETIME:
    case CN_TYPE_DATETIME: {
        if (value->u.temporal.nanos < 0 || value->u.temporal.nanos >= VAL_DAY_NANOS) return CN_ERR_ARGUMENT;
        int64_t seconds = 0;
        uint32_t nanos = (uint32_t)(value->u.temporal.nanos % SECOND_NANOS);
        if (ckd_mul(&seconds, value->u.temporal.days, (int64_t)DAY_SECONDS)) return CN_ERR_ARGUMENT;
        seconds += value->u.temporal.nanos / SECOND_NANOS;
        if (value->type == CN_TYPE_DATETIME) {
            uint16_t zone = 0;
            const cn_slice name = {(const uint8_t *)value->u.temporal.zone, value->u.temporal.zone_len};
            if (name.len != 0 && (name.ptr == nullptr || !val_tz_find(val_tz_table(), name, &zone)))
                return CN_ERR_UNKNOWN_ZONE;
            seconds -= value->u.temporal.offset_seconds;
            memcpy(raw + 12, &value->u.temporal.offset_seconds, 4);
            memcpy(raw + 16, &zone, 2);
        }
        out->tag = value->type == CN_TYPE_DATETIME ? FMT_TAG_DATETIME : FMT_TAG_LOCAL_DATETIME;
        memcpy(raw, &seconds, 8);
        memcpy(raw + 8, &nanos, 4);
        return CN_OK;
    }
    case CN_TYPE_DURATION:
        out->tag = FMT_TAG_DURATION;
        memcpy(raw, &value->u.duration.months, 8);
        memcpy(raw + 8, &value->u.duration.days, 8);
        memcpy(raw + 16, &value->u.duration.seconds, 8);
        memcpy(raw + 24, &value->u.duration.nanos, 4);
        return CN_OK;
    case CN_TYPE_UUID:
        out->tag = FMT_TAG_UUID;
        memcpy(raw, value->u.uuid, sizeof value->u.uuid);
        return CN_OK;
    default: return CN_ERR_UNSUPPORTED;
    }
}

/* Keeps the bytes from skip on, up to cap, and counts all of them. */
struct text_sink {
    struct val_sink base;
    char *buf;
    uint64_t skip, total;
    uint32_t cap, len;
};

static cn_status text_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct text_sink *out = (struct text_sink *)sink;
    for (uint32_t i = 0; i < n; i++, out->total++)
        if (out->total >= out->skip && out->len < out->cap) out->buf[out->len++] = (char)bytes[i];
    return CN_OK;
}

static double half_value(uint16_t half)
{
    const int exp = half >> 10 & 31, mant = half & 1023;
    const double mag = exp == 0 ? ldexp(mant, -24) : exp == 31 ? (mant ? NAN : INFINITY) : ldexp(mant + 1024, exp - 25);
    return half >> 15 ? -mag : mag;
}

/* Writes a vector as the list of its elements. Each element is val_text's float64 text, or its integer text for i8. */
static cn_status vector_text(const cn_value *value, uint8_t style, struct val_sink *sink)
{
    const uint8_t element = (uint8_t)value->u.vector.element;
    const uint32_t size = element == CN_VEC_F16   ? 2
                          : element == CN_VEC_F32 ? 4
                          : element == CN_VEC_F64 ? 8
                          : element == CN_VEC_I8  ? 1
                                                  : 0;
    if (size == 0 || (value->u.vector.data == nullptr && value->u.vector.dim != 0)) return CN_ERR_ARGUMENT;
    const uint8_t *data = value->u.vector.data;
    CN_TRY(sink->write(sink, (const uint8_t *)"[", 1));
    for (uint32_t i = 0; i < value->u.vector.dim; i++) {
        if (i > 0) CN_TRY(sink->write(sink, (const uint8_t *)", ", style == VAL_TEXT_JSON ? 1 : 2));
        val_ref item = {.tag = FMT_TAG_FLOAT};
        if (element == CN_VEC_I8) {
            item = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int8_t)data[i]};
        } else if (element == CN_VEC_F16) {
            item.u.f = half_value((uint16_t)(data[2 * i] | data[2 * i + 1] << 8));
        } else if (element == CN_VEC_F32) {
            float f;
            memcpy(&f, data + 4 * (size_t)i, 4);
            item.u.f = f;
        } else {
            memcpy(&item.u.f, data + 8 * (size_t)i, 8);
        }
        CN_TRY(val_text(&item, style, sink));
    }
    return sink->write(sink, (const uint8_t *)"]", 1);
}

cn_status cn_value_text(const cn_value *value, uint32_t style, uint64_t offset, char *buf, uint32_t cap, uint32_t *n,
                        uint8_t *done)
{
    if (n != nullptr) *n = 0;
    if (done != nullptr) *done = 0;
    if (value == nullptr || n == nullptr || done == nullptr || (buf == nullptr && cap != 0) ||
        (style != CN_TEXT_PLAIN && style != CN_TEXT_JSON))
        return CN_ERR_ARGUMENT;
    val_ref scalar;
    struct text_sink sink = {.base.write = text_write, .buf = buf, .skip = offset, .cap = cap};
    if (value->flags == 0 && value->type == CN_TYPE_VECTOR) {
        CN_TRY(vector_text(value, style == CN_TEXT_JSON ? VAL_TEXT_JSON : VAL_TEXT_PLAIN, &sink.base));
    } else if (value->flags == 0 && (value->type == CN_TYPE_DECIMAL ||
                                     (value->type == CN_TYPE_RDF_TERM && value->u.term.kind != CN_RDF_IRI))) {
        CN_TRY(api_term_text(value, style == CN_TEXT_JSON, &sink.base));
    } else {
        if (value->type == CN_TYPE_UNBOUND)
            scalar = (val_ref){.tag = FMT_TAG_UNBOUND};
        else
            CN_TRY(api_value_to_val(value, &scalar));
        CN_TRY(val_text(&scalar, style == CN_TEXT_JSON ? VAL_TEXT_JSON : VAL_TEXT_PLAIN, &sink.base));
    }
    if (offset > sink.total) return CN_ERR_ARGUMENT;
    *n = sink.len;
    *done = offset + sink.len == sink.total;
    return CN_OK;
}

static cn_status batch_begin(cn_batch handle, struct api_runtime **runtime, struct api_batch **batch)
{
    return api_object_begin(handle.v, CN_KIND_BATCH, nullptr, runtime, (void **)batch, nullptr);
}

enum : uint32_t { OV_FIRST = EXEC_COLS_MAX - 1 /* the first column a wide row keeps in its overflow body */ };

struct overflow_job {
    struct exec_ctx ctx;
    struct api_batch *batch;
    uint32_t row;
    struct exec_ov_iter iter;
};

/* Decodes the row's overflow body into the batch's table, so reading every column costs one pass over it. The body may
 * be a temp large value, whose pages only a worker reads. */
static enum sch_turn_result overflow_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct overflow_job *job = state;
    struct api_batch *batch = job->batch;
    const uint8_t *buf = job->iter.buf;
    *status = exec_ov_open(&job->ctx, batch->slab.ptr, job->row, &job->iter);
    while (*status == CN_OK) {
        uint32_t col = 0;
        val_ref value;
        *status = exec_ov_next(&job->iter, &col, &value);
        if (*status != CN_OK) break;
        // A short value of a large body sits in the iterator's buffer, so the batch's texts keep it until release.
        const uint8_t *bytes = value.u.s.ptr;
        if (exec_tag_body(value.tag) == EXEC_BODY_BYTES && bytes >= buf && bytes < buf + sizeof job->iter.buf)
            *status = api_texts_copy(batch->vc.run, &batch->vc.texts, bytes, (uint32_t)value.u.s.len, &value.u.s.ptr);
        if (*status == CN_OK) *(val_ref *)api_table_at(&batch->ov_cells, col - OV_FIRST) = value;
    }
    if (*status == CN_EOF) *status = CN_OK;
    return SCH_DONE;
}

static cn_status overflow_load(struct api_batch *batch, uint32_t row)
{
    const struct exec_batch *rows = batch->slab.ptr;
    struct api_run *run = batch->vc.run;
    if (batch->ov_cells.pages == nullptr)
        CN_TRY(api_texts_table(run, &batch->vc.texts, rows->n_cols - OV_FIRST, sizeof(val_ref), &batch->ov_cells));
    else
        for (uint32_t col = OV_FIRST; col < rows->n_cols; col++)
            *(val_ref *)api_table_at(&batch->ov_cells, col - OV_FIRST) = (val_ref){.tag = FMT_TAG_NULL};
    batch->ov_ready = false;
    struct base_error error;
    struct overflow_job job = {.ctx.run = run->ctx.run, .batch = batch, .row = row};
    job.ctx.run.error = &error;
    CN_TRY(api_task_run(run->runtime->sch, overflow_turn, &job));
    batch->ov_row = row;
    batch->ov_ready = true;
    return CN_OK;
}

/* Cell: val, CN_ERR_ARGUMENT outside batch. */
cn_status batch_cell(struct api_batch *batch, uint32_t col, uint32_t row, bool locked, val_ref *out)
{
    const struct exec_batch *rows = batch->slab.ptr;
    if (col >= rows->n_cols || row >= rows->rows - batch->first) return CN_ERR_ARGUMENT;
    if (rows->n_cols <= EXEC_COLS_MAX || col < OV_FIRST) {
        exec_cell_get(rows, col, batch->first + row, out);
        return CN_OK;
    }
    if (!locked) batch_lock(batch);
    cn_status status = CN_OK;
    if (!batch->ov_ready || batch->ov_row != batch->first + row) status = overflow_load(batch, batch->first + row);
    if (status == CN_OK) *out = *(const val_ref *)api_table_at(&batch->ov_cells, col - OV_FIRST);
    if (!locked) batch_unlock(batch);
    return status;
}

cn_status cn_batch_rows(cn_batch handle, uint32_t *n)
{
    struct api_runtime *runtime = nullptr;
    struct api_batch *batch = nullptr;
    if (n == nullptr) return CN_ERR_ARGUMENT;
    *n = 0;
    CN_TRY(batch_begin(handle, &runtime, &batch));
    *n = ((const struct exec_batch *)batch->slab.ptr)->rows - batch->first;
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status cn_batch_value(cn_batch handle, uint32_t col, uint32_t row, cn_value *out)
{
    struct api_runtime *runtime = nullptr;
    struct api_batch *batch = nullptr;
    val_ref cell;
    if (out == nullptr) return CN_ERR_ARGUMENT;
    *out = (cn_value){0};
    CN_TRY(batch_begin(handle, &runtime, &batch));
    cn_status status = batch_cell(batch, col, row, false, &cell);
    if (status == CN_OK) api_value_from_val(&cell, out);
    if (status == CN_OK && api_value_lent(&cell)) {
        batch_lock(batch);
        status = api_value_lend(&batch->vc, &batch->vc.texts, &cell, out);
        batch_unlock(batch);
        if (status != CN_OK) *out = (cn_value){0};
    }
    api_object_end(runtime, handle.v);
    return status;
}

cn_status cn_batch_release(cn_batch batch)
{
    return api_handle_close(batch.v, CN_KIND_BATCH, nullptr);
}

void api_vc_lock(struct api_value_ctx *vc)
{
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak_explicit(&vc->lock, &idle, 1, memory_order_acquire, memory_order_relaxed))
        idle = 0;
}

void api_vc_unlock(struct api_value_ctx *vc)
{
    atomic_store_explicit(&vc->lock, 0, memory_order_release);
}

void batch_lock(struct api_batch *batch)
{
    api_vc_lock(&batch->vc);
}

void batch_unlock(struct api_batch *batch)
{
    api_vc_unlock(&batch->vc);
}

cn_status api_vc_task(const struct api_value_ctx *vc, sch_turn_fn *turn, void *state)
{
    if (!sch_on_worker()) return api_task_run(vc->run->runtime->sch, turn, state);
    cn_status status = CN_OK;
    (void)turn(state, nullptr, &status);
    return status;
}

enum column_kind : uint32_t { COLUMN_INT64 = 1, COLUMN_DOUBLE, COLUMN_BOOL };

/* Copies a column of one 8-byte type in one pass. False when the batch holds it in another form or with another
 * type. */
static bool column_copy(struct exec_batch *held, uint32_t first, uint32_t rows, uint32_t col, uint8_t tag,
                        uint8_t *data, uint8_t *flags)
{
    if (exec_col_kind_of(held, col) != EXEC_COL_FIXED8 || exec_col_bound(held, col) != nullptr) return false;
    const uint64_t *values = exec_col_fixed(held, col) + first;
    const uint64_t *valid = exec_col_valid(held, col);
    memcpy(data, values, 8 * (size_t)rows);
    uint8_t all = 1;
    for (uint32_t row = 0; row < rows; row++) {
        const uint32_t at = first + row;
        flags[row] = valid[at / 64] >> (at % 64) & 1;
        all &= flags[row];
    }
    // The first valid row tells the column's type. A null row reads as zero.
    uint32_t seen = all ? 0 : rows;
    for (uint32_t row = 0; !all && row < rows; row++) {
        if (!flags[row])
            memset(data + 8 * (size_t)row, 0, 8);
        else if (seen == rows)
            seen = row;
    }
    if (seen == rows) return true;
    val_ref cell;
    exec_cell_get(held, col, first + seen, &cell);
    return cell.tag == tag;
}

static cn_status batch_column(cn_batch handle, uint32_t col, uint32_t kind, const void **data, const uint8_t **valid)
{
    struct api_runtime *runtime = nullptr;
    struct api_batch *batch = nullptr;
    if (data == nullptr || valid == nullptr) return CN_ERR_ARGUMENT;
    *data = nullptr;
    *valid = nullptr;
    CN_TRY(batch_begin(handle, &runtime, &batch));
    uint32_t rows = ((const struct exec_batch *)batch->slab.ptr)->rows - batch->first;
    uint32_t width = kind == COLUMN_BOOL ? 1 : 8;
    cn_status status = CN_OK;
    val_ref cell;
    batch_lock(batch);
    struct api_typed *found = batch->typed, *spare = nullptr;
    while (found != nullptr && (found->col != col || found->kind != kind)) {
        if (found->kind == 0) spare = found;
        found = found->next;
    }
    if (found == nullptr) {
        struct exec_batch *held = batch->slab.ptr;
        if (col >= held->n_cols) status = CN_ERR_ARGUMENT;
        if (status == CN_OK && spare == nullptr) {
            // Of one size for every type, so that a spare one serves any.
            status = api_texts_alloc(batch->vc.run, &batch->vc.texts, sizeof *spare + 9ull * rows, (void **)&spare);
            if (status == CN_OK) {
                spare->next = batch->typed;
                spare->kind = 0;
                batch->typed = spare;
            }
        }
        uint8_t *base = status == CN_OK ? spare->data : nullptr;
        const bool copied =
            status == CN_OK && kind != COLUMN_BOOL &&
            column_copy(held, batch->first, rows, col, kind == COLUMN_INT64 ? FMT_TAG_INTEGER : FMT_TAG_FLOAT, base,
                        base + rows * width);
        for (uint32_t row = 0; status == CN_OK && !copied && row < rows; row++) {
            uint8_t *flag = base + rows * width + row;
            status = batch_cell(batch, col, row, true, &cell);
            if (status != CN_OK) break;
            *flag = cell.tag != FMT_TAG_NULL;
            if (cell.tag == FMT_TAG_NULL) {
                memset(base + row * width, 0, width);
            } else if (kind == COLUMN_INT64 && cell.tag == FMT_TAG_INTEGER) {
                memcpy(base + row * width, &cell.u.i, 8);
            } else if (kind == COLUMN_DOUBLE && cell.tag == FMT_TAG_FLOAT) {
                memcpy(base + row * width, &cell.u.f, 8);
            } else if (kind == COLUMN_BOOL && (cell.tag == FMT_TAG_TRUE || cell.tag == FMT_TAG_FALSE)) {
                base[row] = cell.tag == FMT_TAG_TRUE;
            } else {
                status = CN_ERR_TYPE_UNREPRESENTABLE;
            }
        }
        if (status == CN_OK) {
            spare->col = col;
            spare->kind = kind;
            found = spare;
        }
    }
    if (status == CN_OK) {
        *data = found->data;
        *valid = found->data + rows * width;
    }
    batch_unlock(batch);
    api_object_end(runtime, handle.v);
    return status;
}

cn_status cn_batch_column_int64(cn_batch batch, uint32_t col, const int64_t **data, const uint8_t **valid)
{
    return batch_column(batch, col, COLUMN_INT64, (const void **)data, valid);
}

cn_status cn_batch_column_double(cn_batch batch, uint32_t col, const double **data, const uint8_t **valid)
{
    return batch_column(batch, col, COLUMN_DOUBLE, (const void **)data, valid);
}

cn_status cn_batch_column_bool(cn_batch batch, uint32_t col, const uint8_t **data, const uint8_t **valid)
{
    return batch_column(batch, col, COLUMN_BOOL, (const void **)data, valid);
}

/* Value reader. */
static bool tag_is_container(uint8_t tag)
{
    return tag == FMT_TAG_LIST || tag == FMT_TAG_SET || tag == FMT_TAG_MAP || tag == FMT_TAG_PATH ||
           tag == FMT_TAG_VALUE_MAP || tag == FMT_TAG_OBJECT_PATH;
}

static cn_value_event container_event(uint8_t tag, bool end)
{
    if (tag == FMT_TAG_MAP || tag == FMT_TAG_VALUE_MAP) return end ? CN_VE_MAP_END : CN_VE_MAP_BEGIN;
    if (tag == FMT_TAG_PATH || tag == FMT_TAG_OBJECT_PATH) return end ? CN_VE_PATH_END : CN_VE_PATH_BEGIN;
    return end ? CN_VE_LIST_END : CN_VE_LIST_BEGIN;
}

/* Enters the container value: pushes a frame for its items, with the cursor at the first. */
static cn_status reader_push(struct api_reader *reader, const val_ref *value, cn_value_event *event)
{
    base_cursor body = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
    uint64_t count = 0, bytes = 0;
    bool path = value->tag == FMT_TAG_PATH, map = value->tag == FMT_TAG_MAP || value->tag == FMT_TAG_VALUE_MAP;
    if (!base_rd_leb128(&body, &count) || (!path && !base_rd_leb128(&body, &bytes)) || count > FMT_INLINE_VALUE_MAX ||
        reader->depth == API_READER_DEPTH)
        return CN_ERR_INTERNAL;
    reader->frames[reader->depth++] = (struct api_reader_frame){.end = (uint16_t)(body.end - reader->base),
                                                                .left = (uint16_t)(path  ? 2 * count + 1
                                                                                   : map ? 2 * count
                                                                                         : count),
                                                                .tag = value->tag};
    reader->cur.p = body.p;
    *event = container_event(value->tag, false);
    return CN_OK;
}

static bool tag_has_bytes(uint8_t tag)
{
    return tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_IRI || tag == FMT_TAG_DECIMAL ||
           tag == FMT_TAG_VECTOR || tag == FMT_TAG_RDF_LITERAL || tag_is_container(tag);
}

static bool top_is_long(const struct api_reader *reader)
{
    if (reader->top.tag != FMT_TAG_LOB_REF) return false;
    const uint8_t inner = ((const lob_loc *)(const void *)reader->top.u.raw)->lob.inner_tag;
    return tag_is_container(inner) && inner != FMT_TAG_PATH;
}

/* A long level is saved as the place where its items stand, plus its meta. */
struct saved_level {
    struct val_items_mark mark;
    struct api_long_level meta;
};

struct val_items *api_reader_items(struct api_reader *reader, uint64_t level)
{
    return &reader->items[level % 2];
}

static cn_status reader_stack_open(struct api_reader *reader)
{
    if (reader->stack_open) return CN_OK;
    CN_TRY(pc_stack_open(&reader->saved, &reader->ctx, sizeof(struct saved_level)));
    reader->stack_open = true;
    return CN_OK;
}

static cn_status level_push(struct api_reader *reader, uint64_t level)
{
    struct saved_level saved = {.meta = reader->meta[level % 2]};
    if (!val_items_mark(api_reader_items(reader, level), &saved.mark)) return CN_ERR_INTERNAL;
    CN_TRY(reader_stack_open(reader));
    return pc_stack_push(&reader->saved, &saved);
}

/* The level's slot holds a finished level two deeper, a reader of the same large value. */
static cn_status level_pop(struct api_reader *reader, uint64_t level)
{
    struct saved_level saved;
    CN_TRY(pc_stack_pop(&reader->saved, &saved));
    reader->meta[level % 2] = saved.meta;
    val_items_resume(api_reader_items(reader, level), &saved.mark);
    return CN_OK;
}

/* The value of a scalar event. The host lends a decimal, blank node or RDF literal its text after the walk. */
static void reader_scalar(struct api_reader *reader, const val_ref *value, cn_value *scalar)
{
    api_value_from_val(value, scalar);
    reader->lend = api_value_lent(value);
    reader->lent = *value;
}

/* Opens the top, a long list, set or map, as its first level. */
static cn_status long_open(struct api_reader *reader, cn_value_event *event, cn_value *scalar)
{
    const uint8_t tag = ((const lob_loc *)(const void *)reader->top.u.raw)->lob.inner_tag;
    CN_TRY(val_items_open(api_reader_items(reader, 0), &reader->top, reader->ctx.pool));
    reader->meta[0] = (struct api_long_level){.tag = reader->pairs ? FMT_TAG_MAP : tag};
    reader->long_depth = 1;
    reader->state = READER_LONG;
    *event = container_event(reader->meta[0].tag, false);
    api_value_from_val(&reader->top, scalar);
    if (reader->pairs) scalar->type = CN_TYPE_MAP;
    return CN_OK;
}

static bool top_is_path(const struct api_reader *reader)
{
    if (reader->top.tag != FMT_TAG_LOB_REF) return false;
    return ((const lob_loc *)(const void *)reader->top.u.raw)->lob.inner_tag == FMT_TAG_PATH;
}

/* Exactly n bytes of the path's content at off. A short read means damage. */
static cn_status path_bytes(struct api_cell_lob *lob, uint64_t off, uint8_t *dst, uint32_t n)
{
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        cn_status status = api_lob_piece(lob, off + done, dst + done, n - done, &got);
        if (status == CN_EOF) status = CN_ERR_CORRUPT_PAGE;
        if (status != CN_OK) return status;
        if (got == 0) return CN_ERR_CORRUPT_PAGE;
        done += got;
    }
    return CN_OK;
}

/* Starts the walk of the large path in reader->path, whose lob is set. Its count is read at the first step. */
static void path_begin(struct api_reader *reader, const val_ref *path, cn_value_event *event, cn_value *scalar)
{
    reader->path_counted = false;
    reader->path_left = 0;
    reader->state = READER_PATH;
    *event = CN_VE_PATH_BEGIN;
    api_value_from_val(path, scalar);
    scalar->flags = CN_VALUE_LARGE;
}

/* The next event of a large path: a node, then for each step a relationship and the node it reaches, read a step at a
 * time as the short walk reads them. It has 2 count + 1 items, and an odd number of items left means a node. */
static cn_status path_step(struct api_reader *reader, cn_value_event *event, cn_value *scalar)
{
    struct api_cell_lob *lob = &reader->path;
    if (!reader->path_counted) {
        uint8_t head[10];
        uint32_t n = lob->len < sizeof head ? (uint32_t)lob->len : (uint32_t)sizeof head;
        CN_TRY(path_bytes(lob, 0, head, n));
        base_cursor cur = {head, head + n};
        uint64_t count = 0;
        if (!base_rd_leb128(&cur, &count) || count > lob->len) return CN_ERR_CORRUPT_PAGE;
        reader->path_left = 2 * count + 1;
        reader->path_off = (uint64_t)(cur.p - head);
        reader->path_counted = true;
    }
    if (reader->path_left == 0) {
        *event = CN_VE_PATH_END;
        reader->state = reader->long_depth != 0 ? READER_LONG : READER_TOP_DONE;
        return CN_OK;
    }
    const bool node = reader->path_left % 2 == 1;
    const uint32_t size = node ? 16 : 41, keep = node ? 16 : 40;
    uint8_t buf[41];
    CN_TRY(path_bytes(lob, reader->path_off, buf, size));
    val_ref item = {0};
    item.tag = node ? FMT_TAG_NODE : FMT_TAG_RELATIONSHIP;
    memcpy(item.u.raw, buf, keep);
    reader->path_off += size;
    reader->path_left--;
    *event = node ? CN_VE_PATH_NODE : CN_VE_PATH_REL;
    api_value_from_val(&item, scalar);
    return CN_OK;
}

/* The next event of the innermost long level: its end, a map key, or an item. A long child is opened as a level, and a
 * short container is walked by the frames. */
static cn_status long_step(struct api_reader *reader, cn_value_event *event, cn_value *scalar)
{
    const uint64_t d = reader->long_depth - 1;
    struct val_items *cur = api_reader_items(reader, d);
    struct api_long_level *m = &reader->meta[d % 2];
    const bool map = m->tag == FMT_TAG_MAP;
    // An element's properties are a list of alternating names and values, each an item of its own.
    const bool pairs = reader->pairs && d == 0;
    if (!m->done && !(map && !pairs && m->phase == 1)) {
        cn_status status = val_items_next(cur, m->tag == FMT_TAG_VALUE_MAP ? nullptr : &reader->key, &reader->item);
        if (status == CN_EOF) {
            m->done = 1;
        } else if (status != CN_OK) {
            return status;
        }
    }
    if (m->done) {
        *event = container_event(m->tag, true);
        if (--reader->long_depth == 0) {
            reader->state = READER_TOP_DONE;
            return CN_OK;
        }
        return reader->long_depth >= 2 ? level_pop(reader, reader->long_depth - 2) : CN_OK;
    }
    if (map && m->phase == 0) {
        const val_ref *key = pairs ? &reader->item : &reader->key;
        if (pairs && key->tag != FMT_TAG_STRING) return CN_ERR_CORRUPT_PAGE;
        m->phase = 1;
        reader->item_part = pairs ? 2 : 1;
        *event = CN_VE_MAP_KEY;
        scalar->type = CN_TYPE_STRING;
        scalar->u.bytes.ptr = key->u.s.ptr;
        scalar->u.bytes.len = key->u.s.len;
        if (key->u.s.ptr == nullptr) scalar->flags = CN_VALUE_LARGE;
        return CN_OK;
    }
    if (map) m->phase = 0;
    bool key_item = m->tag == FMT_TAG_VALUE_MAP && m->phase == 0;
    if (m->tag == FMT_TAG_VALUE_MAP) m->phase ^= 1;
    const val_ref *v = &reader->item;
    if (tag_is_container(v->tag) && v->tag != FMT_TAG_PATH && v->u.s.ptr == nullptr) {
        const uint64_t n = reader->long_depth;
        if (n >= 2) CN_TRY(level_push(reader, n - 2));
        CN_TRY(val_items_open_item(api_reader_items(reader, n), cur));
        reader->meta[n % 2] = (struct api_long_level){.tag = v->tag};
        reader->long_depth++;
        api_value_from_val(v, scalar);
        scalar->flags = CN_VALUE_LARGE;
        *event = container_event(v->tag, false);
        return CN_OK;
    }
    if (v->tag == FMT_TAG_PATH && v->u.s.ptr == nullptr) {
        reader->path = (struct api_cell_lob){.vc = reader->vc, .large = true, .items = cur, .len = v->u.s.len};
        path_begin(reader, v, event, scalar);
        return CN_OK;
    }
    if (tag_is_container(v->tag) && v->u.s.ptr != nullptr) {
        api_value_from_val(v, scalar);
        reader->base = v->u.s.ptr;
        reader->state = READER_RUN;
        return reader_push(reader, v, event);
    }
    if (v->tag == FMT_TAG_STRING || v->tag == FMT_TAG_BYTES || v->tag == FMT_TAG_DECIMAL || v->tag == FMT_TAG_VECTOR ||
        v->tag == FMT_TAG_RDF_LITERAL)
        reader->item_part = 2;
    reader_scalar(reader, v, scalar);
    *event = tag_has_bytes(v->tag) && v->u.s.ptr == nullptr ? CN_VE_LARGE_SCALAR : CN_VE_SCALAR;
    if (*event == CN_VE_LARGE_SCALAR) scalar->flags = CN_VALUE_LARGE;
    if (key_item) *event = CN_VE_MAP_KEY;
    return CN_OK;
}

struct reader_job {
    struct api_reader *reader;
    cn_value_event *event;
    cn_value *scalar;
};

static enum sch_turn_result reader_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct reader_job *job = state;
    struct api_reader *reader = job->reader;
    *status = reader->state == READER_START ? long_open(reader, job->event, job->scalar)
                                            : long_step(reader, job->event, job->scalar);
    return SCH_DONE;
}

/* The long part of the walk: a worker reads its pages and moves its stack. */
static cn_status reader_long(struct api_reader *reader, cn_value_event *event, cn_value *scalar)
{
    struct reader_job job = {.reader = reader, .event = event, .scalar = scalar};
    return api_vc_task(reader->vc, reader_turn, &job);
}

static enum sch_turn_result reader_close_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct api_reader *reader = state;
    if (reader->stack_open) pc_stack_close(&reader->saved);
    if (reader->element_lob) lob_drop_temp(&reader->ctx, &reader->element);
    *status = CN_OK;
    return SCH_DONE;
}

static cn_status reader_next(struct api_reader *reader, cn_value_event *event, cn_value *scalar)
{
    *scalar = (cn_value){0};
    reader->item_part = 0;
    reader->lend = false;
    api_texts_free(&reader->texts, false);
    if (reader->state == READER_ENDED) return CN_EOF;
    if (reader->state == READER_TOP_DONE) {
        reader->state = READER_ENDED;
        *event = CN_VE_END;
        return CN_OK;
    }
    if (reader->long_depth != 0 && reader->lob_open) return CN_ERR_MISUSE;
    if (reader->state == READER_PATH) return path_step(reader, event, scalar);
    if (reader->state == READER_START && top_is_path(reader)) {
        reader->path = (struct api_cell_lob){.vc = reader->vc};
        CN_TRY(api_lob_fill(&reader->path, &reader->top, true));
        path_begin(reader, &reader->top, event, scalar);
        return CN_OK;
    }
    if (reader->state == READER_LONG || (reader->state == READER_START && top_is_long(reader)))
        return reader_long(reader, event, scalar);
    if (reader->state == READER_START) {
        if (tag_is_container(reader->top.tag)) {
            reader->state = READER_RUN;
            api_value_from_val(&reader->top, scalar); // the host sees which container it is, as a long one shows
            CN_TRY(reader_push(reader, &reader->top, event));
            if (reader->pairs) {
                // Alternating names and values, read as the keys and values of a map.
                reader->frames[0].tag = FMT_TAG_MAP;
                *event = CN_VE_MAP_BEGIN;
                api_value_from_val(&reader->top, scalar);
                scalar->type = CN_TYPE_MAP;
                scalar->u.container.count /= 2;
            }
            return CN_OK;
        }
        reader->state = READER_TOP_DONE;
        *event = reader->top.tag == FMT_TAG_LOB_REF ? CN_VE_LARGE_SCALAR : CN_VE_SCALAR;
        reader_scalar(reader, &reader->top, scalar);
        return CN_OK;
    }
    struct api_reader_frame *frame = &reader->frames[reader->depth - 1];
    const uint8_t *base = reader->base;
    if (frame->left == 0) {
        *event = container_event(frame->tag, true);
        reader->cur.p = base + frame->end;
        if (--reader->depth == 0) reader->state = reader->long_depth != 0 ? READER_LONG : READER_TOP_DONE;
        return CN_OK;
    }
    base_cursor cur = {reader->cur.p, base + frame->end};
    val_ref item = {.tag = FMT_TAG_NULL};
    frame->left--;
    if (frame->tag == FMT_TAG_PATH) {
        // A node, then for each step the relationship, its direction byte and the node it reaches.
        uint32_t size = frame->phase == 0 ? 16 : 41;
        if (base_cursor_remaining(&cur) < size) return CN_ERR_INTERNAL;
        item.tag = frame->phase == 0 ? FMT_TAG_NODE : FMT_TAG_RELATIONSHIP;
        memcpy(item.u.raw, cur.p, frame->phase == 0 ? 16 : 40);
        *event = frame->phase == 0 ? CN_VE_PATH_NODE : CN_VE_PATH_REL;
        frame->phase ^= 1;
        reader->cur.p = cur.p + size;
        api_value_from_val(&item, scalar);
        return CN_OK;
    }
    if (frame->tag == FMT_TAG_MAP && frame->phase == 0) {
        uint64_t len = 0;
        // An element's properties: the key is a whole string item.
        uint8_t tag = FMT_TAG_STRING;
        if (reader->pairs && reader->depth == 1 && (!base_rd_u8(&cur, &tag) || tag != FMT_TAG_STRING))
            return CN_ERR_INTERNAL;
        if (!base_rd_leb128(&cur, &len) || len > base_cursor_remaining(&cur)) return CN_ERR_INTERNAL;
        frame->phase = 1;
        *event = CN_VE_MAP_KEY;
        scalar->type = CN_TYPE_STRING;
        scalar->u.bytes.ptr = cur.p;
        scalar->u.bytes.len = len;
        reader->cur.p = cur.p + len;
        return CN_OK;
    }
    frame->phase = 0;
    if (!val_decode(&cur, &item)) return CN_ERR_INTERNAL;
    reader->cur.p = cur.p;
    reader_scalar(reader, &item, scalar);
    if (tag_is_container(item.tag)) return reader_push(reader, &item, event);
    *event = item.tag == FMT_TAG_LOB_REF ? CN_VE_LARGE_SCALAR : CN_VE_SCALAR;
    if (frame->tag == FMT_TAG_VALUE_MAP && frame->left % 2 == 1) *event = CN_VE_MAP_KEY;
    return CN_OK;
}

cn_status cn_value_reader_open(cn_batch handle, uint32_t col, uint32_t row, cn_value_reader *out, cn_error *err)
{
    struct base_error error;
    struct api_runtime *runtime = nullptr;
    struct api_batch *batch = nullptr;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null");
        return api_error_out(err, &error);
    }
    out->v = 0;
    cn_status status = batch_begin(handle, &runtime, &batch);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the batch handle is closed, or a wrong thread called");
        return api_error_out(err, &error);
    }
    val_ref cell;
    struct api_reader *reader = nullptr;
    status = batch_cell(batch, col, row, false, &cell);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no such cell in this batch");
    } else if ((reader = api_reader_claim(&batch->vc, &batch->reader, &cell)) == nullptr) {
        base_error_set(&error, CN_ERR_RESULT_CREDIT, 0, "the result's memory has no room for another reader");
    } else {
        status = api_handle_new(runtime, CN_KIND_VALUE_READER, reader, api_slot_of(handle.v), &out->v);
        if (status != CN_OK) {
            base_error_set(&error, status, 0, "the handle table is full");
            api_reader_destroy(reader);
        }
    }
    api_object_end(runtime, handle.v);
    return api_error_out(err, &error);
}

struct api_reader *api_reader_claim(struct api_value_ctx *vc, struct api_reader *spare, const val_ref *top)
{
    struct api_run *run = vc->run;
    bool taken = true;
    if (spare != nullptr) {
        api_vc_lock(vc);
        taken = vc->reader_open;
        vc->reader_open = true;
        api_vc_unlock(vc);
    }
    struct api_reader *reader = spare;
    mem_slab slab = {0};
    if (taken) {
        static_assert(sizeof(struct api_reader) <= MEM_SLAB_BYTES);
        mem_runtime *mem = run->runtime->mem;
        cn_status status = mem_slab_get(mem, run->account, &slab);
        if (status == CN_ERR_NO_GRANT && mem_grant_grow(mem, run->account, 1))
            status = mem_slab_get(mem, run->account, &slab);
        if (status != CN_OK) return nullptr;
        reader = memset(slab.ptr, 0, sizeof *reader);
    }
    reader->own = taken;
    reader->slab = slab;
    reader->vc = vc;
    reader->top = *top;
    reader->cur = (base_cursor){top->u.s.ptr, top->u.s.ptr};
    reader->base = top->u.s.ptr;
    reader->depth = 0;
    reader->long_depth = 0;
    reader->item_part = 0;
    reader->lob_open = false;
    reader->stack_open = false;
    reader->lend = false;
    reader->pairs = false;
    reader->element_lob = false;
    reader->texts = (struct api_texts){0};
    reader->ctx = (struct run_ctx){.runtime = run->runtime->mem,
                                   .account = run->account,
                                   .temp = run->engine->temp,
                                   .pool = run->engine->pool,
                                   .cancel = &run->cancelled,
                                   .error = &reader->error};
    reader->state = READER_START;
    return reader;
}

void api_reader_destroy(void *object)
{
    struct api_reader *reader = object;
    if (reader->stack_open || reader->element_lob) {
        (void)api_vc_task(reader->vc, reader_close_turn, reader);
        reader->stack_open = false;
        reader->element_lob = false;
    }
    api_texts_free(&reader->texts, true);
    if (reader->own) {
        const struct api_run *run = reader->vc->run;
        mem_slab_put(run->runtime->mem, run->account, reader->slab);
        return;
    }
    api_vc_lock(reader->vc);
    reader->vc->reader_open = false;
    api_vc_unlock(reader->vc);
}

/* The argument readers of the host call running on this thread, which API_FN_READER handles name. */
static thread_local struct api_value_ctx *t_fn_vc;
static thread_local struct api_reader *t_fn_readers;

void api_fn_readers_begin(struct api_value_ctx *vc, struct api_run *run, struct txn *txn)
{
    *vc = (struct api_value_ctx){.run = run, .txn = txn};
    t_fn_vc = vc;
    t_fn_readers = nullptr;
}

struct api_reader *api_fn_reader(uint64_t handle)
{
    if (t_fn_vc == nullptr || handle != API_FN_READER(api_slot_of(handle))) return nullptr;
    struct api_reader *reader = t_fn_readers;
    while (reader != nullptr && reader->fn_arg != api_slot_of(handle)) reader = reader->fn_next;
    return reader;
}

static void fn_reader_drop(struct api_reader *reader)
{
    struct api_reader **at = &t_fn_readers;
    while (*at != reader) at = &(*at)->fn_next;
    *at = reader->fn_next;
    api_reader_destroy(reader);
}

cn_status api_fn_reader_open(uint32_t arg, const val_ref *value, cn_value_reader *out)
{
    out->v = 0;
    if (t_fn_vc == nullptr || arg > API_SLOTS_MAX) return CN_ERR_MISUSE;
    // An argument read again starts over.
    struct api_reader *old = api_fn_reader(API_FN_READER(arg));
    if (old != nullptr) fn_reader_drop(old);
    struct api_reader *reader = api_reader_claim(t_fn_vc, nullptr, value);
    if (reader == nullptr) return CN_ERR_MEMORY_LIMIT;
    reader->fn_arg = arg;
    reader->fn_next = t_fn_readers;
    t_fn_readers = reader;
    out->v = API_FN_READER(arg);
    return CN_OK;
}

void api_fn_readers_end(void)
{
    while (t_fn_readers != nullptr) fn_reader_drop(t_fn_readers);
    if (t_fn_vc != nullptr) api_texts_free(&t_fn_vc->texts, true);
    t_fn_vc = nullptr;
}

cn_status cn_value_reader_close(cn_value_reader reader)
{
    struct api_reader *fn_reader = api_fn_reader(reader.v);
    if (fn_reader == nullptr) return api_handle_close(reader.v, CN_KIND_VALUE_READER, nullptr);
    fn_reader_drop(fn_reader);
    return CN_OK;
}

/* The next event, its scalar's text lent. */
static cn_status reader_next_lent(struct api_reader *reader, cn_value_event *event, cn_value *out,
                                  struct base_error *error)
{
    cn_status status = reader_next(reader, event, out);
    if (status == CN_OK && reader->lend) {
        status = api_value_lend(reader->vc, &reader->texts, &reader->lent, out);
        if (status != CN_OK) base_error_set(error, status, 0, "the text of this value could not be read");
    }
    return status;
}

cn_status cn_value_reader_next(cn_value_reader handle, cn_value_event *event, cn_value *scalar, cn_error *err)
{
    struct base_error error;
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    cn_value unused;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (event == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "event is null");
        return api_error_out(err, &error);
    }
    *event = 0;
    cn_value *out = scalar != nullptr ? scalar : &unused;
    struct api_reader *fn_reader = api_fn_reader(handle.v);
    cn_status status = fn_reader != nullptr
                           ? reader_next_lent(fn_reader, event, out, &error)
                           : api_object_begin(handle.v, CN_KIND_VALUE_READER, nullptr, &runtime, &object, nullptr);
    if (fn_reader == nullptr && status == CN_OK) {
        status = reader_next_lent(object, event, out, &error);
        api_object_end(runtime, handle.v);
    }
    if (status != CN_OK && error.code == CN_OK)
        base_error_set(&error, status, 0,
                       status == CN_EOF                 ? nullptr
                       : status == CN_ERR_MISUSE        ? "close the large value opened from this reader first"
                       : status == CN_ERR_HANDLE_CLOSED ? "the value reader is closed"
                                                        : "the value could not be read");
    return api_error_out(err, &error);
}

/* Leaves the container just begun, so its end event comes next. */
static cn_status reader_skip(struct api_reader *reader)
{
    if (reader->state == READER_LONG)
        reader->meta[(reader->long_depth - 1) % 2].done = 1;
    else if (reader->state == READER_PATH) {
        reader->path_counted = true;
        reader->path_left = 0;
    } else if (reader->state == READER_RUN && reader->depth > 0)
        reader->frames[reader->depth - 1].left = 0;
    else
        return CN_ERR_MISUSE;
    return CN_OK;
}

cn_status cn_value_reader_skip(cn_value_reader handle)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    struct api_reader *fn_reader = api_fn_reader(handle.v);
    if (fn_reader != nullptr) return reader_skip(fn_reader);
    cn_status status = api_object_begin(handle.v, CN_KIND_VALUE_READER, nullptr, &runtime, &object, nullptr);
    if (status != CN_OK) return status;
    status = reader_skip(object);
    api_object_end(runtime, handle.v);
    return status;
}
