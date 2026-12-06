/* Values across the boundary: batch cells as cn_value, typed column copies, scalar text and the reader that walks
 * lists, maps and paths. */
#include "api_stmt.h"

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

/* Seconds as whole days and the nanoseconds of the day, rounding toward the past. */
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
        break;
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP:
    case FMT_TAG_PATH: {
        out->type = value->tag == FMT_TAG_LIST  ? CN_TYPE_LIST
                    : value->tag == FMT_TAG_SET ? CN_TYPE_SET
                    : value->tag == FMT_TAG_MAP ? CN_TYPE_MAP
                                                : CN_TYPE_PATH;
        // Only a container's union member is a slice: other tags hold raw bytes there.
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
        // The body: the element kind, the dimension as u32 little-endian, then the elements.
        // A reader's long item has no body here: its type only, read through a lob.
        out->type = CN_TYPE_VECTOR;
        if (value->u.s.ptr == nullptr || value->u.s.len < 5) break;
        out->u.vector.element = value->u.s.ptr[0];
        out->u.vector.dim = (uint32_t)raw_i32(value->u.s.ptr, 1);
        out->u.vector.data = value->u.s.ptr + 5;
        break;
    default:
        // A small decimal or RDF literal gives its type here and its text from api_value_lend; a large one its type.
        out->type = value->tag == FMT_TAG_DECIMAL       ? CN_TYPE_DECIMAL
                    : value->tag == FMT_TAG_VECTOR      ? CN_TYPE_VECTOR
                    : value->tag == FMT_TAG_RDF_LITERAL ? CN_TYPE_RDF_TERM
                                                        : CN_TYPE_ANY;
        if (value->tag == FMT_TAG_LOB_REF) {
            // A large value keeps its type: a scalar is read through a lob, a container or path through a reader.
            const uint8_t inner = ((const lob_loc *)(const void *)value->u.raw)->lob.inner_tag;
            out->type = inner == FMT_TAG_BYTES         ? CN_TYPE_BYTES
                        : inner == FMT_TAG_STRING      ? CN_TYPE_STRING
                        : inner == FMT_TAG_DECIMAL     ? CN_TYPE_DECIMAL
                        : inner == FMT_TAG_VECTOR      ? CN_TYPE_VECTOR
                        : inner == FMT_TAG_RDF_LITERAL ? CN_TYPE_RDF_TERM
                        : inner == FMT_TAG_LIST        ? CN_TYPE_LIST
                        : inner == FMT_TAG_SET         ? CN_TYPE_SET
                        : inner == FMT_TAG_MAP         ? CN_TYPE_MAP
                        : inner == FMT_TAG_PATH        ? CN_TYPE_PATH
                                                       : CN_TYPE_ANY;
            out->flags = CN_VALUE_LARGE;
            // A large string or bytes value is stored as its LEB128 length, then its content: the content length is
            // the one L with L + leb128_size(L) equal to the stored length.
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
    if (value->flags == 0 && (value->type == CN_TYPE_DECIMAL ||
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
    void *object = nullptr;
    CN_TRY(api_enter(runtime));
    cn_status status = api_acquire(*runtime, handle.v, CN_KIND_BATCH, &object);
    if (status != CN_OK) api_leave();
    *batch = object;
    return status;
}

static void batch_end(struct api_runtime *runtime, cn_batch handle)
{
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
}

/* The cell as val reads it; CN_ERR_ARGUMENT outside the batch. A column past the physical ones lives in the row's
 * overflow body, which only a worker reads. */
cn_status batch_cell(const struct api_batch *batch, uint32_t col, uint32_t row, val_ref *out)
{
    const struct exec_batch *rows = batch->slab.ptr;
    if (col >= rows->n_cols || row >= rows->rows - batch->first) return CN_ERR_ARGUMENT;
    if (rows->n_cols > EXEC_COLS_MAX && col >= EXEC_COLS_MAX - 1) return CN_ERR_UNSUPPORTED;
    exec_cell_get(rows, col, batch->first + row, out);
    return CN_OK;
}

cn_status cn_batch_rows(cn_batch handle, uint32_t *n)
{
    struct api_runtime *runtime = nullptr;
    struct api_batch *batch = nullptr;
    if (n == nullptr) return CN_ERR_ARGUMENT;
    *n = 0;
    CN_TRY(batch_begin(handle, &runtime, &batch));
    *n = ((const struct exec_batch *)batch->slab.ptr)->rows - batch->first;
    batch_end(runtime, handle);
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
    cn_status status = batch_cell(batch, col, row, &cell);
    if (status == CN_OK) api_value_from_val(&cell, out);
    if (status == CN_OK && api_value_lent(&cell)) {
        batch_lock(batch);
        status = api_value_lend(batch, &batch->texts, &cell, out);
        batch_unlock(batch);
        if (status != CN_OK) *out = (cn_value){0};
    }
    batch_end(runtime, handle);
    return status;
}

cn_status cn_batch_release(cn_batch batch)
{
    return api_handle_close(batch.v, CN_KIND_BATCH, nullptr);
}

void batch_lock(struct api_batch *batch)
{
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak_explicit(&batch->lock, &idle, 1, memory_order_acquire, memory_order_relaxed))
        idle = 0;
}

void batch_unlock(struct api_batch *batch)
{
    atomic_store_explicit(&batch->lock, 0, memory_order_release);
}

enum column_kind : uint32_t { COLUMN_INT64 = 1, COLUMN_DOUBLE, COLUMN_BOOL };

/* A column as one array of its type and one validity byte per row, built once per batch in its aux slab. */
static cn_status batch_column(cn_batch handle, uint32_t col, uint32_t kind, const void **data, const uint8_t **valid)
{
    struct api_runtime *runtime = nullptr;
    struct api_batch *batch = nullptr;
    if (data == nullptr || valid == nullptr) return CN_ERR_ARGUMENT;
    *data = nullptr;
    *valid = nullptr;
    CN_TRY(batch_begin(handle, &runtime, &batch));
    struct api_run *run = batch->run;
    uint32_t rows = ((const struct exec_batch *)batch->slab.ptr)->rows - batch->first;
    uint32_t width = kind == COLUMN_BOOL ? 1 : 8;
    uint32_t need = (rows * width + rows + 7) & ~7u;
    cn_status status = CN_OK;
    val_ref cell;
    batch_lock(batch);
    uint32_t found = 0;
    while (found < batch->aux_cols && (batch->aux_col[found].col != col || batch->aux_col[found].kind != kind)) found++;
    if (found == batch->aux_cols) {
        const struct exec_batch *held = batch->slab.ptr;
        if (col >= held->n_cols) status = CN_ERR_ARGUMENT;
        if (status == CN_OK && batch->aux.ptr == nullptr &&
            mem_slab_get(runtime->mem, run->account, &batch->aux) != CN_OK)
            status = CN_ERR_RESULT_CREDIT;
        if (status == CN_OK && (found == API_AUX_COLS || need > MEM_SLAB_BYTES - batch->aux_used))
            status = CN_ERR_RESULT_CREDIT;
        uint8_t *base = status == CN_OK ? (uint8_t *)batch->aux.ptr + batch->aux_used : nullptr;
        for (uint32_t row = 0; status == CN_OK && row < rows; row++) {
            uint8_t *flag = base + rows * width + row;
            status = batch_cell(batch, col, row, &cell);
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
            batch->aux_col[found].col = col;
            batch->aux_col[found].kind = kind;
            batch->aux_col[found].offset = batch->aux_used;
            batch->aux_used += need;
            batch->aux_cols++;
        }
    }
    if (status == CN_OK) {
        const uint8_t *base = (const uint8_t *)batch->aux.ptr + batch->aux_col[found].offset;
        *data = base;
        *valid = base + rows * width;
    }
    batch_unlock(batch);
    batch_end(runtime, handle);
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
    return tag == FMT_TAG_LIST || tag == FMT_TAG_SET || tag == FMT_TAG_MAP || tag == FMT_TAG_PATH;
}

/* Enters the container value: a frame for its items, the cursor at the first. */
static cn_status reader_push(struct api_reader *reader, const val_ref *value, cn_value_event *event)
{
    base_cursor body = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
    uint64_t count = 0, bytes = 0;
    bool path = value->tag == FMT_TAG_PATH, map = value->tag == FMT_TAG_MAP;
    if (!base_rd_leb128(&body, &count) || (!path && !base_rd_leb128(&body, &bytes)) || count > FMT_INLINE_VALUE_MAX ||
        reader->depth == API_READER_DEPTH)
        return CN_ERR_INTERNAL;
    reader->frames[reader->depth++] = (struct api_reader_frame){.end = (uint16_t)(body.end - reader->base),
                                                                .left = (uint16_t)(path  ? 2 * count + 1
                                                                                   : map ? 2 * count
                                                                                         : count),
                                                                .tag = value->tag};
    reader->cur.p = body.p;
    *event = path ? CN_VE_PATH_BEGIN : map ? CN_VE_MAP_BEGIN : CN_VE_LIST_BEGIN;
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
    return inner == FMT_TAG_LIST || inner == FMT_TAG_SET || inner == FMT_TAG_MAP;
}

/* A long level's items are saved as 512-byte pieces: the 6,144 bytes of its val_items, then its meta. */
enum : uint32_t { READER_PIECE = 512, READER_PIECES = 12 };
static_assert(sizeof(struct val_items) == READER_PIECE * READER_PIECES);
static_assert(sizeof(struct api_long_level) <= READER_PIECE);

struct val_items *api_reader_items(struct api_reader *reader, uint64_t level)
{
    return &reader->items[level % 2];
}

static cn_status reader_stack_open(struct api_reader *reader)
{
    if (reader->stack_open) return CN_OK;
    CN_TRY(pc_stack_open(&reader->saved, &reader->ctx, READER_PIECE));
    reader->stack_open = true;
    return CN_OK;
}

static cn_status level_push(struct api_reader *reader, uint64_t level)
{
    const struct val_items *items = api_reader_items(reader, level);
    uint8_t piece[READER_PIECE] = {0};
    CN_TRY(reader_stack_open(reader));
    for (uint32_t i = 0; i < READER_PIECES; i++) CN_TRY(pc_stack_push(&reader->saved, items->state + i * READER_PIECE));
    memcpy(piece, &reader->meta[level % 2], sizeof reader->meta[0]);
    return pc_stack_push(&reader->saved, piece);
}

static cn_status level_pop(struct api_reader *reader, uint64_t level)
{
    uint8_t piece[READER_PIECE];
    CN_TRY(pc_stack_pop(&reader->saved, piece));
    memcpy(&reader->meta[level % 2], piece, sizeof reader->meta[0]);
    for (uint32_t i = READER_PIECES; i-- > 0;)
        CN_TRY(pc_stack_pop(&reader->saved, api_reader_items(reader, level)->state + i * READER_PIECE));
    return CN_OK;
}

/* A scalar event's value; a decimal, blank node or RDF literal is lent its text after the walk, by the host. */
static void reader_scalar(struct api_reader *reader, const val_ref *value, cn_value *scalar)
{
    api_value_from_val(value, scalar);
    reader->lend = api_value_lent(value);
    reader->lent = *value;
}

/* Opens the top, a long list, set or map: its first level. */
static cn_status long_open(struct api_reader *reader, cn_value_event *event, cn_value *scalar)
{
    const uint8_t tag = ((const lob_loc *)(const void *)reader->top.u.raw)->lob.inner_tag;
    CN_TRY(val_items_open(api_reader_items(reader, 0), &reader->top, reader->ctx.pool));
    reader->meta[0] = (struct api_long_level){.tag = tag};
    reader->long_depth = 1;
    reader->state = READER_LONG;
    *event = tag == FMT_TAG_MAP ? CN_VE_MAP_BEGIN : CN_VE_LIST_BEGIN;
    api_value_from_val(&reader->top, scalar);
    return CN_OK;
}

static bool top_is_path(const struct api_reader *reader)
{
    if (reader->top.tag != FMT_TAG_LOB_REF) return false;
    return ((const lob_loc *)(const void *)reader->top.u.raw)->lob.inner_tag == FMT_TAG_PATH;
}

/* Exactly n bytes of the path's content at off: a short read is damage. */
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

/* Starts the walk of the large path in reader->path, whose lob is set; its count is read at the first step. */
static void path_begin(struct api_reader *reader, const val_ref *path, cn_value_event *event, cn_value *scalar)
{
    reader->path_counted = false;
    reader->path_left = 0;
    reader->state = READER_PATH;
    *event = CN_VE_PATH_BEGIN;
    api_value_from_val(path, scalar);
    scalar->flags = CN_VALUE_LARGE;
}

/* The next event of a large path: a node, then per step a relationship and the node it reaches, read a step at a time
 * as the short walk reads them. Its items are 2 count + 1, the nodes at odd counts left. */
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

/* The next event of the innermost long level: its end, a map key, or an item, which a long child opens as a level and
 * a short container is walked by the frames. */
static cn_status long_step(struct api_reader *reader, cn_value_event *event, cn_value *scalar)
{
    const uint64_t d = reader->long_depth - 1;
    struct val_items *cur = api_reader_items(reader, d);
    struct api_long_level *m = &reader->meta[d % 2];
    const bool map = m->tag == FMT_TAG_MAP;
    if (!m->done && !(map && m->phase == 1)) {
        cn_status status = val_items_next(cur, &reader->key, &reader->item);
        if (status == CN_EOF) {
            m->done = 1;
        } else if (status != CN_OK) {
            return status;
        }
    }
    if (m->done) {
        *event = map ? CN_VE_MAP_END : CN_VE_LIST_END;
        if (--reader->long_depth == 0) {
            reader->state = READER_TOP_DONE;
            return CN_OK;
        }
        return reader->long_depth >= 2 ? level_pop(reader, reader->long_depth - 2) : CN_OK;
    }
    if (map && m->phase == 0) {
        m->phase = 1;
        reader->item_part = 1;
        *event = CN_VE_MAP_KEY;
        scalar->type = CN_TYPE_STRING;
        scalar->u.bytes.ptr = reader->key.u.s.ptr;
        scalar->u.bytes.len = reader->key.u.s.len;
        if (reader->key.u.s.ptr == nullptr) scalar->flags = CN_VALUE_LARGE;
        return CN_OK;
    }
    if (map) m->phase = 0;
    const val_ref *v = &reader->item;
    if ((v->tag == FMT_TAG_LIST || v->tag == FMT_TAG_SET || v->tag == FMT_TAG_MAP) && v->u.s.ptr == nullptr) {
        const uint64_t n = reader->long_depth;
        if (n >= 2) CN_TRY(level_push(reader, n - 2));
        CN_TRY(val_items_open_item(api_reader_items(reader, n), cur));
        reader->meta[n % 2] = (struct api_long_level){.tag = v->tag};
        reader->long_depth++;
        api_value_from_val(v, scalar);
        scalar->flags = CN_VALUE_LARGE;
        *event = v->tag == FMT_TAG_MAP ? CN_VE_MAP_BEGIN : CN_VE_LIST_BEGIN;
        return CN_OK;
    }
    if (v->tag == FMT_TAG_PATH && v->u.s.ptr == nullptr) {
        reader->path = (struct api_cell_lob){.batch = reader->batch, .large = true, .items = cur, .len = v->u.s.len};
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

/* The long part of the walk: its pages are read and its stack moved by a worker. */
static cn_status reader_long(struct api_reader *reader, cn_value_event *event, cn_value *scalar)
{
    struct reader_job job = {.reader = reader, .event = event, .scalar = scalar};
    return api_task_run(reader->batch->run->runtime->sch, reader_turn, &job);
}

static enum sch_turn_result reader_close_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    pc_stack_close(&((struct api_reader *)state)->saved);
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
        reader->path = (struct api_cell_lob){.batch = reader->batch};
        CN_TRY(api_lob_fill(&reader->path, &reader->top, true));
        path_begin(reader, &reader->top, event, scalar);
        return CN_OK;
    }
    if (reader->state == READER_LONG || (reader->state == READER_START && top_is_long(reader)))
        return reader_long(reader, event, scalar);
    if (reader->state == READER_START) {
        if (tag_is_container(reader->top.tag)) {
            reader->state = READER_RUN;
            return reader_push(reader, &reader->top, event);
        }
        reader->state = READER_TOP_DONE;
        *event = reader->top.tag == FMT_TAG_LOB_REF ? CN_VE_LARGE_SCALAR : CN_VE_SCALAR;
        reader_scalar(reader, &reader->top, scalar);
        return CN_OK;
    }
    struct api_reader_frame *frame = &reader->frames[reader->depth - 1];
    const uint8_t *base = reader->base;
    if (frame->left == 0) {
        *event = frame->tag == FMT_TAG_PATH  ? CN_VE_PATH_END
                 : frame->tag == FMT_TAG_MAP ? CN_VE_MAP_END
                                             : CN_VE_LIST_END;
        reader->cur.p = base + frame->end;
        if (--reader->depth == 0) reader->state = reader->long_depth != 0 ? READER_LONG : READER_TOP_DONE;
        return CN_OK;
    }
    base_cursor cur = {reader->cur.p, base + frame->end};
    val_ref item = {.tag = FMT_TAG_NULL};
    frame->left--;
    if (frame->tag == FMT_TAG_PATH) {
        // A node, then per step the relationship, its direction byte and the node it reaches.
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
    status = batch_cell(batch, col, row, &cell);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no such cell in this batch");
    } else {
        batch_lock(batch);
        bool taken = batch->reader_open;
        batch->reader_open = true;
        batch_unlock(batch);
        if (taken) {
            base_error_set(&error, CN_ERR_RESULT_CREDIT, 0, "close this batch's open reader first");
        } else {
            struct api_reader *reader = &batch->reader;
            reader->batch = batch;
            reader->top = cell;
            reader->cur = (base_cursor){cell.u.s.ptr, cell.u.s.ptr};
            reader->base = cell.u.s.ptr;
            reader->depth = 0;
            reader->long_depth = 0;
            reader->item_part = 0;
            reader->lob_open = false;
            reader->stack_open = false;
            reader->lend = false;
            reader->texts = (struct api_texts){0};
            reader->ctx = (struct run_ctx){.runtime = runtime->mem,
                                           .account = batch->run->account,
                                           .temp = batch->run->engine->temp,
                                           .pool = batch->run->engine->pool,
                                           .cancel = &batch->run->cancelled,
                                           .error = &reader->error};
            reader->state = READER_START;
            status = api_handle_new(runtime, CN_KIND_VALUE_READER, reader, api_slot_of(handle.v), &out->v);
            if (status != CN_OK) {
                base_error_set(&error, status, 0, "the handle table is full");
                api_reader_destroy(runtime, reader);
            }
        }
    }
    batch_end(runtime, handle);
    return api_error_out(err, &error);
}

void api_reader_destroy(struct api_runtime *runtime, void *object)
{
    struct api_reader *reader = object;
    if (reader->stack_open) {
        (void)api_task_run(runtime->sch, reader_close_turn, reader);
        reader->stack_open = false;
    }
    api_texts_free(&reader->texts, true);
    batch_lock(reader->batch);
    reader->batch->reader_open = false;
    batch_unlock(reader->batch);
}

cn_status cn_value_reader_close(cn_value_reader reader)
{
    return api_handle_close(reader.v, CN_KIND_VALUE_READER, nullptr);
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
    cn_status status = api_enter(&runtime);
    if (status == CN_OK) {
        status = api_acquire(runtime, handle.v, CN_KIND_VALUE_READER, &object);
        if (status == CN_OK) {
            struct api_reader *reader = object;
            cn_value *out = scalar != nullptr ? scalar : &unused;
            status = reader_next(reader, event, out);
            if (status == CN_OK && reader->lend) {
                status = api_value_lend(reader->batch, &reader->texts, &reader->lent, out);
                if (status != CN_OK) base_error_set(&error, status, 0, "the text of this value could not be read");
            }
            api_release(runtime, api_slot_of(handle.v));
        }
        api_leave();
    }
    if (status != CN_OK && error.code == CN_OK)
        base_error_set(&error, status, 0,
                       status == CN_EOF ? nullptr : "the value reader is closed or its value is damaged");
    return api_error_out(err, &error);
}

cn_status cn_value_reader_skip(cn_value_reader handle)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    CN_TRY(api_enter(&runtime));
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_VALUE_READER, &object);
    if (status == CN_OK) {
        struct api_reader *reader = object;
        // Leaves the container just begun: its end event comes next.
        if (reader->state == READER_LONG)
            reader->meta[(reader->long_depth - 1) % 2].done = 1;
        else if (reader->state == READER_PATH) {
            reader->path_counted = true;
            reader->path_left = 0;
        } else if (reader->state == READER_RUN && reader->depth > 0)
            reader->frames[reader->depth - 1].left = 0;
        else
            status = CN_ERR_MISUSE;
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return status;
}
