/* Arrow IPC, stream and file, over the rows of the Parquet protocol (io_write_parquet.c): one record batch per group. A
 * batch's metadata names its buffers before they come, so the body is spooled in a temp stream; a column's validity,
 * offsets and values wait in their own streams until its last row, when their lengths are known. The schema is written
 * when the first group ends, so a column's type is its declared one, else its first value's in that group, with the
 * decimal scale and time unit of its note. Each flatbuffer is laid out in two passes: the first records where every
 * table and vector falls, the second writes them, so an offset to a later table is known when it is written. */
#include <string.h>

#include "io_write.h"
#include "pc.h"

enum : uint32_t {
    ARROW_COPY_BYTES = 16384,
    ARROW_DECIMAL_DIGITS = 38,
    ARROW_FB_VERSION = 4, /* MetadataVersion V5 */
    ARROW_MSG_SCHEMA = 1,
    ARROW_MSG_BATCH = 3,
};

enum arrow_class : uint8_t {
    AR_NONE,
    AR_BOOL,
    AR_INT,
    AR_FLOAT,
    AR_STRING,
    AR_BYTES,
    AR_UUID,
    AR_DATE,
    AR_LOCAL_TIME,
    AR_LOCAL_DATETIME,
    AR_DATETIME,
    AR_DECIMAL,
};

/* Type union ids of Schema.fbs. */
enum arrow_type : uint8_t {
    ARROW_TYPE_NULL = 1,
    ARROW_TYPE_INT = 2,
    ARROW_TYPE_FLOAT = 3,
    ARROW_TYPE_BOOL = 6,
    ARROW_TYPE_DECIMAL = 7,
    ARROW_TYPE_DATE = 8,
    ARROW_TYPE_TIME = 9,
    ARROW_TYPE_TIMESTAMP = 10,
    ARROW_TYPE_FIXED_BINARY = 15,
    ARROW_TYPE_LARGE_BINARY = 19,
    ARROW_TYPE_LARGE_UTF8 = 20,
};

struct arrow_buf {
    int64_t offset, length;
};

/* A column: its class, its note (io_columnar_note: its decimal scale and its time unit), and its null count and
 * buffers in the batch being written. */
struct arrow_col {
    uint64_t note;
    int64_t nulls;
    struct arrow_buf buf[3];
    uint8_t cls;
    uint8_t n_buf;
};

static int64_t scale_of(const struct arrow_col *col)
{
    return (int64_t)(col->note & IO_NOTE_SCALE);
}

static bool in_nanos(const struct arrow_col *col)
{
    return (col->note & IO_NOTE_SUB_MICROS) != 0;
}

/* Where a column's schema tables and strings fall, recorded by the first pass. */
struct arrow_marks {
    uint64_t field, name, type, kids, meta, kv, key, value;
};

struct arrow_block {
    uint64_t offset, meta, body;
};

struct arrow_top {
    uint64_t msg, schema, fields, footer, rb, nodes, buffers, blocks;
};

struct io_arrow_write {
    mem_slab slab;
    struct arrow_top top;
    struct arrow_col cur; /* the column being written */
    struct tmp_stream body;    /* the batch's buffers, in order */
    struct tmp_stream valid;   /* the column's validity bits */
    struct tmp_stream values;  /* its bits, fixed-width values or string and bytes data */
    struct tmp_stream offsets; /* its string and bytes offsets */
    struct pc_array cols;
    struct pc_array marks;
    struct pc_array blocks;
    uint64_t out;       /* bytes given to the output */
    uint64_t body_len;  /* bytes of the batch's buffers, padding included */
    uint64_t group_rows;
    uint64_t groups;
    uint64_t row;       /* the next row of the column being written */
    uint64_t present;   /* its values */
    uint64_t data_len;  /* its data bytes */
    uint32_t col;
    uint8_t valid_bits, n_valid, data_bits, n_data;
    bool offsets_started;
    bool in_group, schema_done, cols_open, marks_open, blocks_open;
    uint8_t copy[ARROW_COPY_BYTES];
};
static_assert(sizeof(struct io_arrow_write) <= MEM_SLAB_BYTES);

static const uint8_t arrow_zeros[16];

static void put_le(uint8_t *dst, uint64_t value, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) dst[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t get_le(const uint8_t *src, uint32_t n)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < n; i++) value |= (uint64_t)src[i] << (8 * i);
    return value;
}

static cn_status arrow_put(struct io_write_state *w, const void *bytes, uint64_t n)
{
    CN_TRY(io_write_put(w, (const uint8_t *)bytes, n));
    w->arrow->out += n;
    return CN_OK;
}

static cn_status arrow_put_le(struct io_write_state *w, uint64_t value, uint32_t n)
{
    uint8_t bytes[8];
    put_le(bytes, value, n);
    return arrow_put(w, bytes, n);
}

static cn_status put_zeros(struct io_write_state *w, uint64_t n)
{
    while (n > 0) {
        uint64_t k = n < sizeof arrow_zeros ? n : sizeof arrow_zeros;
        CN_TRY(arrow_put(w, arrow_zeros, k));
        n -= k;
    }
    return CN_OK;
}

uint32_t io_write_arrow_tags(void)
{
    static const uint8_t tags[] = {FMT_TAG_TRUE,           FMT_TAG_FALSE,     FMT_TAG_INTEGER,
                                   FMT_TAG_FLOAT,          FMT_TAG_STRING,    FMT_TAG_BYTES,
                                   FMT_TAG_UUID,           FMT_TAG_DATE,      FMT_TAG_LOCAL_TIME,
                                   FMT_TAG_LOCAL_DATETIME, FMT_TAG_DATETIME,  FMT_TAG_DECIMAL};
    uint32_t mask = 0;
    for (uint32_t i = 0; i < sizeof tags; i++) mask |= 1u << tags[i];
    return mask;
}

static uint8_t class_of_tag(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: return AR_BOOL;
    case FMT_TAG_INTEGER: return AR_INT;
    case FMT_TAG_FLOAT: return AR_FLOAT;
    case FMT_TAG_STRING: return AR_STRING;
    case FMT_TAG_BYTES: return AR_BYTES;
    case FMT_TAG_UUID: return AR_UUID;
    case FMT_TAG_DATE: return AR_DATE;
    case FMT_TAG_LOCAL_TIME: return AR_LOCAL_TIME;
    case FMT_TAG_LOCAL_DATETIME: return AR_LOCAL_DATETIME;
    case FMT_TAG_DATETIME: return AR_DATETIME;
    case FMT_TAG_DECIMAL: return AR_DECIMAL;
    default: return AR_NONE;
    }
}

static uint8_t class_of(const val_ref *v)
{
    if (v->tag != FMT_TAG_LOB_REF) return class_of_tag(v->tag);
    lob_loc loc;
    memcpy(&loc, v->u.raw, sizeof loc);
    return loc.lob.inner_tag == FMT_TAG_STRING ? AR_STRING : loc.lob.inner_tag == FMT_TAG_BYTES ? AR_BYTES : AR_NONE;
}

static uint8_t arrow_type_of(uint8_t cls)
{
    switch (cls) {
    case AR_BOOL: return ARROW_TYPE_BOOL;
    case AR_INT: return ARROW_TYPE_INT;
    case AR_FLOAT: return ARROW_TYPE_FLOAT;
    case AR_STRING: return ARROW_TYPE_LARGE_UTF8;
    case AR_BYTES: return ARROW_TYPE_LARGE_BINARY;
    case AR_UUID: return ARROW_TYPE_FIXED_BINARY;
    case AR_DATE: return ARROW_TYPE_DATE;
    case AR_LOCAL_TIME: return ARROW_TYPE_TIME;
    case AR_LOCAL_DATETIME:
    case AR_DATETIME: return ARROW_TYPE_TIMESTAMP;
    case AR_DECIMAL: return ARROW_TYPE_DECIMAL;
    default: return ARROW_TYPE_NULL;
    }
}

/* Bytes of one value of a fixed-width class; 0 for a bit or a variable-length one. */
static uint32_t fixed_width(uint8_t cls)
{
    switch (cls) {
    case AR_INT:
    case AR_FLOAT:
    case AR_LOCAL_TIME:
    case AR_LOCAL_DATETIME:
    case AR_DATETIME: return 8;
    case AR_UUID:
    case AR_DECIMAL: return 16;
    case AR_DATE: return 4;
    default: return 0;
    }
}

static uint32_t decimal_digits(uint32_t top, uint64_t limbs)
{
    uint32_t digits = 1;
    while (top >= 10) top /= 10, digits++;
    return (uint32_t)(limbs - 1) * 9 + digits;
}

static void words_mul(uint32_t words[4], uint64_t factor, uint64_t carry)
{
    for (uint32_t k = 0; k < 4; k++) {
        uint64_t next = (uint64_t)words[k] * factor + carry;
        words[k] = (uint32_t)next;
        carry = next >> 32;
    }
}

/* The unscaled value at the column's noted scale as 16 little-endian two's complement bytes; raising the scale
 * multiplies by a power of 10, which is exact. */
static cn_status decimal_encode(struct io_write_state *w, const val_ref *v, int64_t scale, uint8_t out[16])
{
    base_cursor cur = {v->u.s.ptr, v->u.s.ptr + v->u.s.len};
    uint64_t count = 0;
    if (base_cursor_remaining(&cur) < 9) return CN_ERR_CORRUPT_TEMP;
    const bool negative = cur.p[0] == 1;
    const int64_t s = (int64_t)get_le(cur.p + 1, 8);
    cur.p += 9;
    if (!base_rd_leb128(&cur, &count) || base_cursor_remaining(&cur) != count * 4) return CN_ERR_CORRUPT_TEMP;
    if (scale > ARROW_DECIMAL_DIGITS) return io_write_lossy(w, "holds a decimal wider than Arrow's decimal128");
    if (s > scale)
        return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "an Arrow decimal above its column's scale");
    if (count > 0 && (s < scale - ARROW_DECIMAL_DIGITS ||
                      (int64_t)decimal_digits((uint32_t)get_le(cur.p + (count - 1) * 4, 4), count) + (scale - s) >
                          ARROW_DECIMAL_DIGITS))
        return io_write_lossy(w, "holds a decimal wider than Arrow's decimal128");
    // Base 10^9 limbs, most significant first, into four 32-bit words: at most 38 digits fit in 128 bits.
    uint32_t words[4] = {0};
    for (uint64_t i = count; i-- > 0;) words_mul(words, 1000000000u, get_le(cur.p + i * 4, 4));
    for (int64_t left = scale - s; left > 0 && count > 0; left -= 9) {
        static const uint32_t pow10[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
        words_mul(words, pow10[left < 9 ? left : 9], 0);
    }
    if (negative) {
        uint64_t carry = 1;
        for (uint32_t k = 0; k < 4; k++) {
            uint64_t next = (uint64_t)(uint32_t)~words[k] + carry;
            words[k] = (uint32_t)next;
            carry = next >> 32;
        }
    }
    for (uint32_t k = 0; k < 4; k++) put_le(out + 4 * k, words[k], 4);
    return CN_OK;
}

/* The bytes of a fixed-width value that is not a decimal or a bit; times count the column's unit. */
static cn_status fixed_encode(struct io_write_state *w, const struct arrow_col *col, const val_ref *v, uint8_t out[8])
{
    const uint8_t cls = col->cls;
    const bool nanos = in_nanos(col);
    switch (cls) {
    case AR_INT: put_le(out, (uint64_t)v->u.i, 8); break;
    case AR_FLOAT: memcpy(out, &v->u.f, 8); break;
    case AR_DATE: {
        const int64_t days = (int64_t)get_le(v->u.raw, 8);
        if (days < INT32_MIN || days > INT32_MAX) return io_write_lossy(w, "holds a date beyond Arrow's date32 range");
        put_le(out, (uint64_t)days, 4);
        break;
    }
    case AR_LOCAL_TIME: {
        const int64_t at = (int64_t)get_le(v->u.raw, 8);
        put_le(out, (uint64_t)(nanos ? at : at / 1000), 8);
        break;
    }
    case AR_LOCAL_DATETIME:
    case AR_DATETIME: {
        if (cls == AR_DATETIME && get_le(v->u.raw + 12, 6) != 0)
            return io_write_lossy(w, "holds a datetime with a zone or an offset other than 0");
        const int32_t part = (int32_t)get_le(v->u.raw + 8, 4);
        int64_t at = 0;
        if (ckd_mul(&at, (int64_t)get_le(v->u.raw, 8), nanos ? 1000000000 : 1000000) ||
            ckd_add(&at, at, nanos ? part : part / 1000))
            return io_write_lossy(w, nanos ? "holds a datetime beyond Arrow's nanosecond range"
                                           : "holds a datetime beyond Arrow's microsecond range");
        put_le(out, (uint64_t)at, 8);
        break;
    }
    default: return CN_ERR_INTERNAL;
    }
    return CN_OK;
}

static cn_status integer_at(struct io_write_state *w, const struct exec_batch *batch, uint32_t col, uint32_t row,
                            int64_t *out)
{
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref v;
    CN_TRY(exec_cell_read(w->ctx, batch, col, row, buf, &v));
    if (v.tag != FMT_TAG_INTEGER)
        return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "an Arrow cell's place is not an integer");
    *out = v.u.i;
    return CN_OK;
}

/* One flatbuffer pass: with emit off only the positions advance, which the second pass writes. */
struct arrow_fb {
    struct io_write_state *w;
    uint64_t pos;
    bool emit;
};

typedef cn_status (*arrow_emit_fn)(struct arrow_fb *f);

static cn_status fb_put(struct arrow_fb *f, const void *bytes, uint64_t n)
{
    if (f->emit) CN_TRY(arrow_put(f->w, bytes, n));
    f->pos += n;
    return CN_OK;
}

static cn_status fb_le(struct arrow_fb *f, uint64_t value, uint32_t n)
{
    uint8_t bytes[8];
    put_le(bytes, value, n);
    return fb_put(f, bytes, n);
}

static cn_status fb_zeros(struct arrow_fb *f, uint64_t n)
{
    while (n > 0) {
        uint64_t k = n < sizeof arrow_zeros ? n : sizeof arrow_zeros;
        CN_TRY(fb_put(f, arrow_zeros, k));
        n -= k;
    }
    return CN_OK;
}

static cn_status fb_align(struct arrow_fb *f, uint64_t align)
{
    return fb_zeros(f, (align - f->pos % align) % align);
}

/* A string: aligned to 4, its length, its bytes and a NUL; at is its position. */
static cn_status fb_string(struct arrow_fb *f, const uint8_t *s, uint64_t n, uint64_t *at)
{
    CN_TRY(fb_align(f, 4));
    *at = f->pos;
    CN_TRY(fb_le(f, n, 4));
    CN_TRY(fb_put(f, s, n));
    return fb_le(f, 0, 1);
}

/* A vector's count, aligned so that its elements start on align; at is the count's position. */
static cn_status vec_begin(struct arrow_fb *f, uint64_t align, uint64_t n, uint64_t *at)
{
    *at = (f->pos + 4 + align - 1) / align * align - 4;
    CN_TRY(fb_zeros(f, *at - f->pos));
    return fb_le(f, n, 4);
}

/* Where a table with slots fields starts, after its vtable: the vtable is written just before it. */
static uint64_t table_at(const struct arrow_fb *f, uint32_t slots, uint64_t align)
{
    const uint64_t end = f->pos + 4 + 2 * (uint64_t)slots;
    return (end + align - 1) / align * align;
}

/* The vtable, then the table: body holds size bytes whose first four, the soffset, are filled here. */
static cn_status table_write(struct arrow_fb *f, const uint16_t *slots, uint32_t n, uint64_t align, uint8_t *body,
                             uint32_t size)
{
    const uint64_t vt = f->pos;
    const uint64_t at = table_at(f, n, align);
    CN_TRY(fb_le(f, 4 + 2 * (uint64_t)n, 2));
    CN_TRY(fb_le(f, size, 2));
    for (uint32_t i = 0; i < n; i++) CN_TRY(fb_le(f, slots[i], 2));
    CN_TRY(fb_zeros(f, at - f->pos));
    put_le(body, at - vt, 4);
    return fb_put(f, body, size);
}

static uint32_t ref_to(uint64_t target, uint64_t at)
{
    return (uint32_t)(target - at);
}

static cn_status fb_pass(struct io_write_state *w, bool emit, arrow_emit_fn fn, uint64_t *size)
{
    struct arrow_fb f = {.w = w, .pos = 0, .emit = emit};
    CN_TRY(fn(&f));
    *size = f.pos;
    return CN_OK;
}

static cn_status type_write(struct arrow_fb *f, const struct arrow_col *col, uint64_t *out)
{
    uint8_t body[16] = {0};
    const uint16_t slots[3] = {4, 8, 12};
    const uint8_t cls = col->cls;
    const uint64_t unit = in_nanos(col) ? 3 : 2; /* NANOSECOND or MICROSECOND */
    uint32_t n = 0, size = 4;
    switch (cls) {
    case AR_INT:
        put_le(body + 4, 64, 4);
        body[8] = 1;
        n = 2, size = 9;
        break;
    case AR_FLOAT: put_le(body + 4, 2, 2), n = 1, size = 6; break; /* DOUBLE */
    case AR_UUID: put_le(body + 4, 16, 4), n = 1, size = 8; break;
    case AR_DATE: put_le(body + 4, 0, 2), n = 1, size = 6; break; /* DAY */
    case AR_LOCAL_TIME:
        put_le(body + 4, unit, 2);
        put_le(body + 8, 64, 4);
        n = 2, size = 12;
        break;
    case AR_LOCAL_DATETIME: put_le(body + 4, unit, 2), n = 1, size = 6; break;
    case AR_DATETIME: put_le(body + 4, unit, 2), n = 2, size = 12; break;
    case AR_DECIMAL:
        put_le(body + 4, ARROW_DECIMAL_DIGITS, 4);
        put_le(body + 8, (uint64_t)scale_of(col), 4);
        put_le(body + 12, 128, 4);
        n = 3, size = 16;
        break;
    default: break; /* Null, Bool, LargeUtf8, LargeBinary: empty tables */
    }
    const uint64_t at = table_at(f, n, 4);
    *out = at;
    if (cls == AR_DATETIME) put_le(body + 8, ref_to(at + 12, at + 8), 4); /* the zone "UTC" follows the table */
    CN_TRY(table_write(f, slots, n, 4, body, size));
    if (cls == AR_DATETIME) {
        CN_TRY(fb_le(f, 3, 4));
        CN_TRY(fb_put(f, "UTC", 3));
        CN_TRY(fb_le(f, 0, 1));
    }
    return CN_OK;
}

static cn_status field_write(struct arrow_fb *f, uint32_t i)
{
    struct io_write_state *w = f->w;
    struct io_arrow_write *a = w->arrow;
    struct arrow_col col;
    struct arrow_marks old, m = {0};
    struct io_column column = {0};
    CN_TRY(pc_array_get(&a->cols, i, &col));
    CN_TRY(pc_array_get(&a->marks, i, &old));
    CN_TRY(w->schema->column(w->schema->ctx, i, &column));
    const bool uuid = col.cls == AR_UUID;
    const uint16_t slots[7] = {4, 20, 21, 8, 0, 12, 16}; /* name, nullable, type_type, type, absent, children, meta */
    const uint32_t n = uuid ? 7 : 6;
    uint8_t body[24] = {0};
    const uint64_t at = table_at(f, n, 4);
    m.field = at;
    put_le(body + 4, ref_to(old.name, at + 4), 4);
    put_le(body + 8, ref_to(old.type, at + 8), 4);
    put_le(body + 12, ref_to(old.kids, at + 12), 4);
    if (uuid) put_le(body + 16, ref_to(old.meta, at + 16), 4);
    body[20] = 1;
    body[21] = arrow_type_of(col.cls);
    CN_TRY(table_write(f, slots, n, 4, body, 22));
    CN_TRY(fb_string(f, column.name.ptr, column.name.len, &m.name));
    CN_TRY(fb_align(f, 4));
    CN_TRY(type_write(f, &col, &m.type));
    CN_TRY(fb_align(f, 4));
    m.kids = f->pos;
    CN_TRY(fb_le(f, 0, 4));
    if (uuid) {
        CN_TRY(fb_align(f, 4));
        m.meta = f->pos;
        CN_TRY(fb_le(f, 1, 4));
        CN_TRY(fb_le(f, ref_to(old.kv, f->pos), 4));
        const uint16_t kv_slots[2] = {4, 8};
        uint8_t kv_body[12] = {0};
        const uint64_t kv = table_at(f, 2, 4);
        m.kv = kv;
        put_le(kv_body + 4, ref_to(old.key, kv + 4), 4);
        put_le(kv_body + 8, ref_to(old.value, kv + 8), 4);
        CN_TRY(table_write(f, kv_slots, 2, 4, kv_body, 12));
        CN_TRY(fb_string(f, (const uint8_t *)"ARROW:extension:name", 20, &m.key));
        CN_TRY(fb_string(f, (const uint8_t *)"arrow.uuid", 10, &m.value));
        CN_TRY(fb_align(f, 4)); /* the next field's vtable */
    }
    return pc_array_set(&a->marks, i, &m);
}

/* The Schema table, its fields vector, then each field's tables and strings. */
static cn_status schema_tables(struct arrow_fb *f)
{
    struct io_arrow_write *a = f->w->arrow;
    const uint16_t slots[2] = {0, 4}; /* endianness absent: little */
    uint8_t body[8] = {0};
    const uint64_t at = table_at(f, 2, 4);
    a->top.schema = at;
    put_le(body + 4, ref_to(a->top.fields, at + 4), 4);
    CN_TRY(table_write(f, slots, 2, 4, body, 8));
    CN_TRY(vec_begin(f, 4, f->w->n_cols, &a->top.fields));
    for (uint32_t i = 0; i < f->w->n_cols; i++) {
        struct arrow_marks m;
        CN_TRY(pc_array_get(&a->marks, i, &m));
        CN_TRY(fb_le(f, ref_to(m.field, f->pos), 4));
    }
    for (uint32_t i = 0; i < f->w->n_cols; i++) CN_TRY(field_write(f, i));
    return CN_OK;
}

/* Message: version, header type, the header and the body length; its root is the first offset. */
static cn_status message_table(struct arrow_fb *f, uint8_t header_type, uint64_t header, uint64_t body_len)
{
    const uint16_t slots[4] = {4, 6, 8, 16};
    uint8_t body[24] = {0};
    const uint64_t at = table_at(f, 4, 8);
    put_le(body + 4, ARROW_FB_VERSION, 2);
    body[6] = header_type;
    put_le(body + 8, ref_to(header, at + 8), 4);
    put_le(body + 16, body_len, 8);
    return table_write(f, slots, 4, 8, body, 24);
}

static cn_status emit_schema_msg(struct arrow_fb *f)
{
    struct io_arrow_write *a = f->w->arrow;
    CN_TRY(fb_le(f, a->top.msg, 4));
    a->top.msg = table_at(f, 4, 8);
    CN_TRY(message_table(f, ARROW_MSG_SCHEMA, a->top.schema, 0));
    return schema_tables(f);
}

static cn_status emit_batch(struct arrow_fb *f)
{
    struct io_arrow_write *a = f->w->arrow;
    const uint32_t n_cols = f->w->n_cols;
    CN_TRY(fb_le(f, a->top.msg, 4));
    a->top.msg = table_at(f, 4, 8);
    CN_TRY(message_table(f, ARROW_MSG_BATCH, a->top.rb, a->body_len));
    const uint16_t slots[3] = {16, 4, 8}; /* length, nodes, buffers */
    uint8_t body[24] = {0};
    const uint64_t at = table_at(f, 3, 8);
    a->top.rb = at;
    put_le(body + 4, ref_to(a->top.nodes, at + 4), 4);
    put_le(body + 8, ref_to(a->top.buffers, at + 8), 4);
    put_le(body + 16, a->group_rows, 8);
    CN_TRY(table_write(f, slots, 3, 8, body, 24));
    CN_TRY(vec_begin(f, 8, n_cols, &a->top.nodes));
    for (uint32_t i = 0; i < n_cols; i++) {
        struct arrow_col c;
        CN_TRY(pc_array_get(&a->cols, i, &c));
        CN_TRY(fb_le(f, a->group_rows, 8));
        CN_TRY(fb_le(f, (uint64_t)c.nulls, 8));
    }
    uint64_t n_buf = 0;
    for (uint32_t i = 0; i < n_cols; i++) {
        struct arrow_col c;
        CN_TRY(pc_array_get(&a->cols, i, &c));
        n_buf += c.n_buf;
    }
    CN_TRY(vec_begin(f, 8, n_buf, &a->top.buffers));
    for (uint32_t i = 0; i < n_cols; i++) {
        struct arrow_col c;
        CN_TRY(pc_array_get(&a->cols, i, &c));
        for (uint32_t k = 0; k < c.n_buf; k++) {
            CN_TRY(fb_le(f, (uint64_t)c.buf[k].offset, 8));
            CN_TRY(fb_le(f, (uint64_t)c.buf[k].length, 8));
        }
    }
    return CN_OK;
}

static cn_status emit_footer(struct arrow_fb *f)
{
    struct io_arrow_write *a = f->w->arrow;
    CN_TRY(fb_le(f, a->top.footer, 4));
    const uint16_t slots[4] = {4, 8, 0, 12}; /* version, schema, absent dictionaries, record batches */
    uint8_t body[16] = {0};
    const uint64_t at = table_at(f, 4, 4);
    a->top.footer = at;
    put_le(body + 4, ARROW_FB_VERSION, 2);
    put_le(body + 8, ref_to(a->top.schema, at + 8), 4);
    put_le(body + 12, ref_to(a->top.blocks, at + 12), 4);
    CN_TRY(table_write(f, slots, 4, 4, body, 16));
    CN_TRY(schema_tables(f));
    CN_TRY(vec_begin(f, 8, f->w->arrow->groups, &a->top.blocks));
    for (uint64_t g = 0; g < a->groups; g++) {
        struct arrow_block b = {0};
        if (f->emit) CN_TRY(pc_array_get(&a->blocks, g, &b));
        CN_TRY(fb_le(f, b.offset, 8));
        CN_TRY(fb_le(f, b.meta, 4));
        CN_TRY(fb_zeros(f, 4));
        CN_TRY(fb_le(f, b.body, 8));
    }
    return CN_OK;
}

/* A message as its encapsulation: the continuation mark, the metadata size, the flatbuffer and its padding. start is
 * the mark's offset in the output, meta_len the metadata size with its padding. */
static cn_status message_write(struct io_write_state *w, arrow_emit_fn fn, uint64_t *start, uint64_t *meta_len)
{
    uint64_t size = 0, again = 0;
    CN_TRY(fb_pass(w, false, fn, &size));
    const uint64_t meta = (size + 7) / 8 * 8;
    *start = w->arrow->out;
    CN_TRY(arrow_put_le(w, 0xFFFFFFFFu, 4));
    CN_TRY(arrow_put_le(w, meta, 4));
    CN_TRY(fb_pass(w, true, fn, &again));
    if (again != size) return CN_ERR_INTERNAL;
    CN_TRY(put_zeros(w, meta - size));
    *meta_len = meta;
    return CN_OK;
}

static cn_status write_footer(struct io_write_state *w)
{
    uint64_t size = 0, again = 0;
    CN_TRY(fb_pass(w, false, emit_footer, &size));
    CN_TRY(fb_pass(w, true, emit_footer, &again));
    if (again != size) return CN_ERR_INTERNAL;
    CN_TRY(arrow_put_le(w, size, 4));
    return arrow_put(w, "ARROW1", 6);
}

static cn_status write_schema(struct io_write_state *w)
{
    struct io_arrow_write *a = w->arrow;
    a->schema_done = true;
    if (w->format == IO_FMT_ARROW_FILE) CN_TRY(arrow_put(w, "ARROW1\0\0", 8));
    uint64_t start = 0, meta = 0;
    return message_write(w, emit_schema_msg, &start, &meta);
}

static void stream_drop(struct tmp_stream *s)
{
    tmp_stream_drop(s);
    memset(s, 0, sizeof *s);
}

/* The stream's bytes into dst, a temp stream or the output. */
static cn_status stream_copy(struct io_write_state *w, struct tmp_stream *src, struct tmp_stream *dst)
{
    struct tmp_reader reader;
    CN_TRY(tmp_reader_open(src, &reader));
    cn_status status = CN_OK;
    for (;;) {
        uint32_t got = 0;
        status = tmp_stream_read(&reader, w->arrow->copy, sizeof w->arrow->copy, &got);
        if (status != CN_OK || got == 0) break;
        status = tmp_stream_append(dst, (cn_slice){w->arrow->copy, got});
        if (status != CN_OK) break;
    }
    tmp_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status stream_out(struct io_write_state *w, struct tmp_stream *src)
{
    struct tmp_reader reader;
    CN_TRY(tmp_reader_open(src, &reader));
    cn_status status = CN_OK;
    for (;;) {
        uint32_t got = 0;
        status = tmp_stream_read(&reader, w->arrow->copy, sizeof w->arrow->copy, &got);
        if (status != CN_OK || got == 0) break;
        status = arrow_put(w, w->arrow->copy, got);
        if (status != CN_OK) break;
    }
    tmp_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

/* A sealed buffer into the batch's body, padded to 8; buf takes its place and its unpadded length. */
static cn_status buffer_take(struct io_write_state *w, struct tmp_stream *s, struct arrow_buf *buf)
{
    struct io_arrow_write *a = w->arrow;
    CN_TRY(tmp_stream_seal(s));
    buf->offset = (int64_t)a->body_len;
    buf->length = (int64_t)s->length;
    CN_TRY(stream_copy(w, s, &a->body));
    a->body_len += s->length;
    const uint64_t pad = (8 - a->body_len % 8) % 8;
    if (pad > 0) CN_TRY(tmp_stream_append(&a->body, (cn_slice){arrow_zeros, pad}));
    a->body_len += pad;
    return CN_OK;
}

static cn_status bit_put(struct tmp_stream *s, uint8_t *bits, uint8_t *n, bool bit)
{
    *bits |= (uint8_t)((uint32_t)bit << *n);
    if (++*n < 8) return CN_OK;
    cn_status status = tmp_stream_append(s, (cn_slice){bits, 1});
    *bits = 0;
    *n = 0;
    return status;
}

static cn_status bit_flush(struct tmp_stream *s, uint8_t *bits, uint8_t *n)
{
    if (*n == 0) return CN_OK;
    cn_status status = tmp_stream_append(s, (cn_slice){bits, 1});
    *bits = 0;
    *n = 0;
    return status;
}

static cn_status offset_put(struct io_write_state *w, uint64_t value)
{
    uint8_t bytes[8];
    put_le(bytes, value, 8);
    return tmp_stream_append(&w->arrow->offsets, (cn_slice){bytes, 8});
}

/* The offset after a row: the first one is 0, written before the first row's. */
static cn_status offsets_entry(struct io_write_state *w)
{
    struct io_arrow_write *a = w->arrow;
    if (!a->offsets_started) {
        CN_TRY(offset_put(w, 0));
        a->offsets_started = true;
    }
    return offset_put(w, a->data_len);
}

static cn_status slot_null(struct io_write_state *w)
{
    struct io_arrow_write *a = w->arrow;
    CN_TRY(bit_put(&a->valid, &a->valid_bits, &a->n_valid, false));
    switch (a->cur.cls) {
    case AR_BOOL: CN_TRY(bit_put(&a->values, &a->data_bits, &a->n_data, false)); break;
    case AR_STRING:
    case AR_BYTES: CN_TRY(offsets_entry(w)); break;
    default: CN_TRY(tmp_stream_append(&a->values, (cn_slice){arrow_zeros, fixed_width(a->cur.cls)})); break;
    }
    a->row++;
    return CN_OK;
}

static cn_status slots_fill(struct io_write_state *w, uint64_t upto)
{
    while (w->arrow->row < upto) CN_TRY(slot_null(w));
    return CN_OK;
}

static cn_status slot_value(struct io_write_state *w, const val_ref *v, uint8_t cls, const uint8_t *enc)
{
    struct io_arrow_write *a = w->arrow;
    CN_TRY(bit_put(&a->valid, &a->valid_bits, &a->n_valid, true));
    a->present++;
    if (cls == AR_BOOL) {
        CN_TRY(bit_put(&a->values, &a->data_bits, &a->n_data, v->tag == FMT_TAG_TRUE));
    } else if (cls == AR_STRING || cls == AR_BYTES) {
        if (v->tag == FMT_TAG_LOB_REF) {
            struct val_reader reader;
            CN_TRY(val_reader_open(&reader, v, &w->ctx->run));
            for (;;) {
                uint32_t got = 0;
                cn_status status = val_reader_read(&reader, a->copy, sizeof a->copy, &got);
                if (status == CN_EOF) break;
                CN_TRY(status);
                if (got == 0) break;
                CN_TRY(tmp_stream_append(&a->values, (cn_slice){a->copy, got}));
                a->data_len += got;
            }
        } else {
            CN_TRY(tmp_stream_append(&a->values, (cn_slice){v->u.s.ptr, v->u.s.len}));
            a->data_len += v->u.s.len;
        }
        CN_TRY(offsets_entry(w));
    } else {
        CN_TRY(tmp_stream_append(&a->values, (cn_slice){enc, fixed_width(cls)}));
    }
    a->row++;
    return CN_OK;
}

static cn_status cell_write(struct io_write_state *w, const val_ref *v, uint64_t at)
{
    struct io_arrow_write *a = w->arrow;
    const uint8_t cls = class_of(v);
    if (cls == AR_NONE) return io_write_lossy(w, "has no exact form in Arrow");
    if (a->cur.cls == AR_NONE) {
        if (a->groups > 0) return io_write_lossy(w, "has no value in the first record batch, so its Arrow type is null");
        a->cur.cls = cls;
    } else if (a->cur.cls != cls) {
        return io_write_lossy(w, "holds values of more than one type, which one Arrow column cannot hold");
    }
    uint8_t enc[16] = {0};
    if (cls == AR_DECIMAL) {
        CN_TRY(decimal_encode(w, v, scale_of(&a->cur), enc));
    } else if (cls == AR_UUID) {
        memcpy(enc, v->u.raw, 16);
    } else if (cls != AR_STRING && cls != AR_BYTES && cls != AR_BOOL) {
        CN_TRY(fixed_encode(w, &a->cur, v, enc));
    }
    CN_TRY(slots_fill(w, at));
    return slot_value(w, v, cls, enc);
}

static cn_status column_begin(struct io_write_state *w)
{
    struct io_arrow_write *a = w->arrow;
    struct run_ctx *run = &w->ctx->run;
    a->row = a->present = a->data_len = 0;
    a->offsets_started = false;
    a->valid_bits = a->n_valid = a->data_bits = a->n_data = 0;
    CN_TRY(pc_array_get(&a->cols, a->col, &a->cur));
    CN_TRY(tmp_stream_create(run, TMP_FORWARD, &a->valid));
    CN_TRY(tmp_stream_create(run, TMP_FORWARD, &a->values));
    return tmp_stream_create(run, TMP_FORWARD, &a->offsets);
}

static cn_status column_end(struct io_write_state *w)
{
    struct io_arrow_write *a = w->arrow;
    if (a->cur.cls == AR_NONE) {
        a->cur.nulls = (int64_t)a->group_rows;
        a->cur.n_buf = 0;
    } else {
        const bool var = a->cur.cls == AR_STRING || a->cur.cls == AR_BYTES;
        CN_TRY(slots_fill(w, a->group_rows));
        CN_TRY(bit_flush(&a->valid, &a->valid_bits, &a->n_valid));
        if (a->cur.cls == AR_BOOL) CN_TRY(bit_flush(&a->values, &a->data_bits, &a->n_data));
        if (var && !a->offsets_started) {
            CN_TRY(offset_put(w, 0));
            a->offsets_started = true;
        }
        a->cur.nulls = (int64_t)(a->group_rows - a->present);
        CN_TRY(buffer_take(w, &a->valid, &a->cur.buf[0]));
        if (var) {
            CN_TRY(buffer_take(w, &a->offsets, &a->cur.buf[1]));
            CN_TRY(buffer_take(w, &a->values, &a->cur.buf[2]));
            a->cur.n_buf = 3;
        } else {
            CN_TRY(buffer_take(w, &a->values, &a->cur.buf[1]));
            a->cur.n_buf = 2;
        }
    }
    stream_drop(&a->valid);
    stream_drop(&a->values);
    stream_drop(&a->offsets);
    return pc_array_set(&a->cols, a->col, &a->cur);
}

static cn_status columns_close(struct io_write_state *w, uint32_t to)
{
    struct io_arrow_write *a = w->arrow;
    while (a->col < to) {
        CN_TRY(column_end(w));
        if (++a->col < w->n_cols) CN_TRY(column_begin(w));
    }
    return CN_OK;
}

static cn_status group_begin(struct io_write_state *w, uint64_t rows)
{
    struct io_arrow_write *a = w->arrow;
    a->group_rows = rows;
    a->body_len = 0;
    a->col = 0;
    a->in_group = true;
    w->rows += rows;
    CN_TRY(tmp_stream_create(&w->ctx->run, TMP_FORWARD, &a->body));
    return column_begin(w);
}

static cn_status group_end(struct io_write_state *w)
{
    struct io_arrow_write *a = w->arrow;
    if (!a->in_group) return CN_OK;
    CN_TRY(columns_close(w, w->n_cols));
    if (!a->schema_done) CN_TRY(write_schema(w));
    CN_TRY(tmp_stream_seal(&a->body));
    uint64_t start = 0, meta = 0;
    CN_TRY(message_write(w, emit_batch, &start, &meta));
    CN_TRY(stream_out(w, &a->body));
    const struct arrow_block block = {.offset = start, .meta = meta + 8, .body = a->body_len};
    CN_TRY(pc_array_set(&a->blocks, a->groups, &block));
    stream_drop(&a->body);
    a->groups++;
    a->in_group = false;
    return CN_OK;
}

cn_status io_write_arrow_open(struct io_write_state *w)
{
    struct run_ctx *run = &w->ctx->run;
    mem_slab slab;
    CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
    struct io_arrow_write *a = slab.ptr;
    memset(a, 0, sizeof *a);
    a->slab = slab;
    w->arrow = a;
    CN_TRY(pc_array_open(&a->cols, run, sizeof(struct arrow_col), w->n_cols));
    a->cols_open = true;
    CN_TRY(pc_array_open(&a->marks, run, sizeof(struct arrow_marks), w->n_cols));
    a->marks_open = true;
    CN_TRY(pc_array_open(&a->blocks, run, sizeof(struct arrow_block), 0));
    a->blocks_open = true;
    for (uint64_t i = 0; i < w->n_cols; i++) {
        struct io_column column = {0};
        CN_TRY(w->schema->column(w->schema->ctx, i, &column));
        const struct arrow_col c = {.cls = class_of_tag(column.tag)};
        CN_TRY(pc_array_set(&a->cols, i, &c));
    }
    return CN_OK;
}

cn_status io_write_arrow_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    struct io_arrow_write *a = w->arrow;
    int64_t group = 0, col = 0, at = 0;
    CN_TRY(integer_at(w, batch, 0, row, &group));
    CN_TRY(integer_at(w, batch, 1, row, &col));
    CN_TRY(integer_at(w, batch, 2, row, &at));
    if (group < 0) {
        struct arrow_col c;
        int64_t note = 0;
        if (a->groups > 0 || a->in_group || col < 0 || (uint64_t)col >= w->n_cols)
            return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "an Arrow column note out of place");
        CN_TRY(integer_at(w, batch, 3, row, &note));
        CN_TRY(pc_array_get(&a->cols, (uint64_t)col, &c));
        c.note = (uint64_t)note;
        return pc_array_set(&a->cols, (uint64_t)col, &c);
    }
    if (col < 0) {
        CN_TRY(group_end(w));
        return group_begin(w, (uint64_t)at);
    }
    if (!a->in_group || (uint64_t)col >= w->n_cols || (uint32_t)col < a->col ||
        ((uint32_t)col == a->col && (uint64_t)at < a->row) || (uint64_t)at >= a->group_rows)
        return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "Arrow cells out of group, column and row order");
    CN_TRY(columns_close(w, (uint32_t)col));
    w->col = a->col;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref v;
    CN_TRY(exec_cell_read(w->ctx, batch, 3, row, buf, &v));
    return cell_write(w, &v, (uint64_t)at);
}

cn_status io_write_arrow_finish(struct io_write_state *w)
{
    struct io_arrow_write *a = w->arrow;
    CN_TRY(group_end(w));
    if (!a->schema_done) CN_TRY(write_schema(w));
    CN_TRY(arrow_put_le(w, 0xFFFFFFFFu, 4));
    CN_TRY(arrow_put_le(w, 0, 4));
    if (w->format == IO_FMT_ARROW_FILE) CN_TRY(write_footer(w));
    return io_write_flush(w, true);
}

void io_write_arrow_close(struct io_write_state *w)
{
    struct io_arrow_write *a = w->arrow;
    if (a == nullptr) return;
    struct run_ctx *run = &w->ctx->run;
    const mem_slab slab = a->slab;
    stream_drop(&a->body);
    stream_drop(&a->valid);
    stream_drop(&a->values);
    stream_drop(&a->offsets);
    if (a->cols_open) pc_array_close(&a->cols);
    if (a->marks_open) pc_array_close(&a->marks);
    if (a->blocks_open) pc_array_close(&a->blocks);
    w->arrow = nullptr;
    mem_slab_put(run->runtime, run->account, slab);
}
