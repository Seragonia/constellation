/* Parquet: the rows come column-major from a ParquetTranspose through a Sort: first each column's note as (-1, column,
 * 0, note), then per group (group, -1, rows in the group, null) and each non-null cell of the group as (group, column,
 * row, value). Each column becomes data pages (v1, PLAIN values, RLE definition levels); each page is staged in temp,
 * through the codec, before its header and bytes reach the sink. The chunk and group records are spooled and become
 * the footer at the end. A column takes the type of its first value; its note gives its decimal scale and whether its
 * times count microseconds or nanoseconds. */
#include <string.h>

#include "io_thrift.h"
#include "io_write.h"
#include "pc.h"

enum : uint32_t {
    PQ_DEF_CAP = 16384,
    PQ_DECIMAL_BYTES_MAX = 900, /* what the reader takes */
};

enum pq_class : uint8_t {
    PC_NONE,
    PC_BOOL,
    PC_INT,
    PC_FLOAT,
    PC_STRING,
    PC_BYTES,
    PC_UUID,
    PC_DATE,
    PC_LOCAL_TIME,
    PC_TIME,
    PC_LOCAL_DATETIME,
    PC_DATETIME,
    PC_DECIMAL,
};

enum : uint8_t { REC_PLAIN, REC_LOB };

struct pq_col {
    uint8_t cls;
    uint8_t pad[3];
    uint32_t precision;
    int64_t scale;
    uint64_t note; /* io_columnar_note of all its values */
};

static bool in_nanos(const struct pq_col *col)
{
    return (col->note & IO_NOTE_SUB_MICROS) != 0;
}

struct pq_chunk_rec {
    uint64_t offset, raw, stored, values;
};

struct pq_group_rec {
    uint64_t rows, bytes;
};

struct pq_out {
    struct io_sink sink;
    struct io_write_state *w;
};

struct io_pq_write {
    mem_slab slab;
    struct tmp_stream values; /* the page's values */
    struct tmp_stream packed; /* the page through the codec */
    struct tmp_stream footer; /* chunk and group records */
    struct pc_array cols;
    struct io_thrift_writer thrift;
    struct pq_out out;
    uint64_t offset; /* bytes given to the sink */
    uint64_t group_rows, group_raw, groups, total_rows;
    uint64_t row;   /* the next row of the column being written */
    uint32_t col;   /* the column being written */
    struct pq_chunk_rec chunk;
    uint64_t page_rows, run_len;
    uint32_t def_len;
    uint8_t run_value;
    uint8_t bits, n_bits; /* booleans not yet a whole byte */
    uint8_t codec;
    uint8_t cls; /* the class of the chunk being written */
    bool in_group, values_open, cols_open, footer_open;
    uint8_t def[PQ_DEF_CAP];
};
static_assert(sizeof(struct io_pq_write) <= MEM_SLAB_BYTES);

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

static cn_status out_write(void *ctx, const uint8_t *src, uint32_t n)
{
    struct io_write_state *w = ctx;
    if (n == 0) return CN_OK;
    CN_TRY(w->sink->write(w->sink->ctx, src, n));
    w->pq->offset += n;
    return CN_OK;
}

static cn_status out_finish(void *, bool)
{
    return CN_OK;
}

uint32_t io_write_pq_tags(void)
{
    static const uint8_t tags[] = {FMT_TAG_TRUE,       FMT_TAG_FALSE,          FMT_TAG_INTEGER,  FMT_TAG_FLOAT,
                                   FMT_TAG_STRING,     FMT_TAG_BYTES,          FMT_TAG_UUID,     FMT_TAG_DATE,
                                   FMT_TAG_LOCAL_TIME, FMT_TAG_TIME,           FMT_TAG_DATETIME, FMT_TAG_LOCAL_DATETIME,
                                   FMT_TAG_DECIMAL};
    uint32_t mask = 0;
    for (uint32_t i = 0; i < sizeof tags; i++) mask |= 1u << tags[i];
    return mask;
}

cn_status io_write_pq_open(struct io_write_state *w, uint8_t codec)
{
    struct run_ctx *run = &w->ctx->run;
    mem_slab slab;
    CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
    struct io_pq_write *pq = slab.ptr;
    memset(pq, 0, sizeof *pq);
    pq->slab = slab;
    pq->codec = codec;
    pq->out = (struct pq_out){.sink = {.write = out_write, .finish = out_finish, .ctx = w}, .w = w};
    w->pq = pq;
    io_thrift_writer_init(&pq->thrift, &pq->out.sink);
    if (codec != IO_CODEC_NONE) CN_TRY(mem_slab_get(run->runtime, run->account, &w->zout));
    CN_TRY(pc_array_open(&pq->cols, run, sizeof(struct pq_col), w->n_cols));
    pq->cols_open = true;
    CN_TRY(tmp_stream_create(run, TMP_FORWARD, &pq->footer));
    pq->footer_open = true;
    return out_write(w, (const uint8_t *)"PAR1", 4);
}

static uint8_t class_of(const val_ref *v)
{
    switch (v->tag) {
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: return PC_BOOL;
    case FMT_TAG_INTEGER: return PC_INT;
    case FMT_TAG_FLOAT: return PC_FLOAT;
    case FMT_TAG_STRING: return PC_STRING;
    case FMT_TAG_BYTES: return PC_BYTES;
    case FMT_TAG_UUID: return PC_UUID;
    case FMT_TAG_DATE: return PC_DATE;
    case FMT_TAG_LOCAL_TIME: return PC_LOCAL_TIME;
    case FMT_TAG_TIME: return PC_TIME;
    case FMT_TAG_LOCAL_DATETIME: return PC_LOCAL_DATETIME;
    case FMT_TAG_DATETIME: return PC_DATETIME;
    case FMT_TAG_DECIMAL: return PC_DECIMAL;
    case FMT_TAG_LOB_REF: {
        lob_loc loc;
        memcpy(&loc, v->u.raw, sizeof loc);
        return loc.lob.inner_tag == FMT_TAG_STRING ? PC_STRING : loc.lob.inner_tag == FMT_TAG_BYTES ? PC_BYTES : PC_NONE;
    }
    default: return PC_NONE;
    }
}

static uint32_t decimal_digits(uint32_t top, uint64_t limbs)
{
    uint32_t digits = 1;
    while (top >= 10) top /= 10, digits++;
    return (uint32_t)(limbs - 1) * 9 + digits;
}

/* words times factor, in place; false when the product needs more than cap words. */
static bool words_mul(uint32_t *words, uint32_t *n_words, uint32_t cap, uint64_t factor, uint64_t carry)
{
    for (uint32_t k = 0; k < *n_words; k++) {
        uint64_t next = (uint64_t)words[k] * factor + carry;
        words[k] = (uint32_t)next;
        carry = next >> 32;
    }
    if (carry == 0) return true;
    if (*n_words == cap) return false;
    words[(*n_words)++] = (uint32_t)carry;
    return true;
}

/* The unscaled value at the column's noted scale, as minimal big-endian two's complement, the form Parquet's DECIMAL
 * takes; raising the scale multiplies by a power of 10, which is exact. */
static cn_status decimal_record(struct io_write_state *w, struct pq_col *col, const val_ref *v, uint8_t *dst,
                                uint32_t *len)
{
    base_cursor cur = {v->u.s.ptr, v->u.s.ptr + v->u.s.len};
    uint64_t count = 0;
    if (base_cursor_remaining(&cur) < 9) return CN_ERR_CORRUPT_TEMP;
    bool negative = cur.p[0] == 1;
    int64_t scale = (int64_t)get_le(cur.p + 1, 8);
    cur.p += 9;
    if (!base_rd_leb128(&cur, &count) || base_cursor_remaining(&cur) != count * 4) return CN_ERR_CORRUPT_TEMP;
    if (scale > INT32_MAX) return io_write_lossy(w, "holds a decimal whose scale Parquet cannot hold");
    const int64_t target = (int64_t)(col->note & IO_NOTE_SCALE);
    if (target > INT32_MAX) return io_write_lossy(w, "holds a decimal whose scale Parquet cannot hold");
    if (scale > target)
        return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "a Parquet decimal above its column's scale");
    // Base 10^9 limbs, least significant first, into 32-bit words by Horner's rule from the top.
    uint32_t words[(FMT_INLINE_VALUE_MAX / 4) + 2] = {0};
    static_assert(sizeof words > PQ_DECIMAL_BYTES_MAX);
    const uint32_t cap = sizeof words / sizeof words[0];
    uint32_t n_words = 0;
    for (uint64_t i = count; i-- > 0;) (void)words_mul(words, &n_words, cap, 1000000000u, get_le(cur.p + i * 4, 4));
    static const uint32_t pow10[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
    for (int64_t left = target - scale; left > 0 && n_words > 0; left -= 9)
        if (!words_mul(words, &n_words, cap, pow10[left < 9 ? left : 9], 0))
            return io_write_lossy(w, "holds a decimal too wide for Parquet");
    uint32_t n = 0;
    uint8_t mag[sizeof words + 1];
    mag[n++] = 0;
    for (uint32_t k = n_words; k-- > 0;)
        for (int s = 24; s >= 0; s -= 8) mag[n++] = (uint8_t)(words[k] >> s);
    if (negative) {
        uint32_t carry = 1;
        for (uint32_t i = n; i-- > 0;) {
            uint32_t byte = (uint32_t)(uint8_t)~mag[i] + carry;
            mag[i] = (uint8_t)byte;
            carry = byte >> 8;
        }
    }
    uint8_t fill = negative ? 0xFF : 0x00;
    uint32_t start = 0;
    while (start + 1 < n && mag[start] == fill && (mag[start + 1] & 0x80) == (fill & 0x80)) start++;
    if (n - start > PQ_DECIMAL_BYTES_MAX) return io_write_lossy(w, "holds a decimal too wide for Parquet");
    memcpy(dst, mag + start, n - start);
    *len = n - start;
    uint64_t digits = count == 0 ? 1 : decimal_digits((uint32_t)get_le(cur.p + (count - 1) * 4, 4), count);
    if (count != 0) digits += (uint64_t)(target - scale);
    if (digits < (uint64_t)target) digits = (uint64_t)target;
    col->scale = target;
    if (digits > col->precision) col->precision = (uint32_t)digits;
    return CN_OK;
}

/* The cell as its plain Parquet bytes, or a large value's locator, after the record's kind byte. */
static cn_status cell_record(struct io_write_state *w, uint32_t index, const val_ref *v, uint8_t *rec, uint32_t *len)
{
    uint8_t cls = class_of(v);
    if (cls == PC_NONE) return io_write_lossy(w, "has no exact form in Parquet");
    struct pq_col col;
    CN_TRY(pc_array_get(&w->pq->cols, index, &col));
    if (col.cls != PC_NONE && col.cls != cls)
        return io_write_lossy(w, "holds values of more than one type, which one Parquet column cannot hold");
    bool changed = col.cls == PC_NONE;
    col.cls = cls;
    rec[0] = REC_PLAIN;
    uint8_t *body = rec + 1;
    uint32_t n = 8;
    if (v->tag == FMT_TAG_LOB_REF) {
        rec[0] = REC_LOB;
        n = sizeof(lob_loc);
        memcpy(body, v->u.raw, n);
    } else {
        switch (cls) {
        case PC_BOOL:
            body[0] = v->tag == FMT_TAG_TRUE;
            n = 1;
            break;
        case PC_INT: put_le(body, (uint64_t)v->u.i, 8); break;
        case PC_FLOAT: memcpy(body, &v->u.f, 8); break;
        case PC_STRING:
        case PC_BYTES:
            n = (uint32_t)v->u.s.len;
            memcpy(body, v->u.s.ptr, n);
            break;
        case PC_UUID:
            n = 16;
            memcpy(body, v->u.raw, n);
            break;
        case PC_DATE: {
            int64_t days = (int64_t)get_le(v->u.raw, 8);
            if (days < INT32_MIN || days > INT32_MAX) return io_write_lossy(w, "holds a date beyond Parquet's range");
            put_le(body, (uint64_t)days, 4);
            n = 4;
            break;
        }
        case PC_LOCAL_TIME:
        case PC_TIME: {
            if (cls == PC_TIME && get_le(v->u.raw + 8, 4) != 0)
                return io_write_lossy(w, "holds a time whose offset is not 0");
            const int64_t nanos = (int64_t)get_le(v->u.raw, 8);
            put_le(body, (uint64_t)(in_nanos(&col) ? nanos : nanos / 1000), 8);
            break;
        }
        case PC_LOCAL_DATETIME:
        case PC_DATETIME: {
            if (cls == PC_DATETIME && get_le(v->u.raw + 12, 6) != 0)
                return io_write_lossy(w, "holds a datetime with a zone or an offset other than 0");
            const bool nanos = in_nanos(&col);
            const int32_t part = (int32_t)get_le(v->u.raw + 8, 4);
            int64_t at = 0;
            if (ckd_mul(&at, (int64_t)get_le(v->u.raw, 8), nanos ? 1000000000 : 1000000) ||
                ckd_add(&at, at, nanos ? part : part / 1000))
                return io_write_lossy(w, nanos ? "holds a datetime beyond Parquet's nanosecond range"
                                               : "holds a datetime beyond Parquet's microsecond range");
            put_le(body, (uint64_t)at, 8);
            break;
        }
        case PC_DECIMAL: CN_TRY(decimal_record(w, &col, v, body, &n)); changed = true; break;
        default: return CN_ERR_INTERNAL;
        }
    }
    if (changed) CN_TRY(pc_array_set(&w->pq->cols, index, &col));
    *len = 1 + n;
    return CN_OK;
}

static void def_close_run(struct io_pq_write *pq)
{
    if (pq->run_len == 0) return;
    for (uint64_t v = pq->run_len << 1; ; v >>= 7) {
        pq->def[pq->def_len++] = (uint8_t)(v & 0x7F) | (v >= 0x80 ? 0x80 : 0);
        if (v < 0x80) break;
    }
    pq->def[pq->def_len++] = pq->run_value;
    pq->run_len = 0;
}

static cn_status values_put(struct io_write_state *w, const uint8_t *bytes, uint64_t n)
{
    struct io_pq_write *pq = w->pq;
    if (!pq->values_open) {
        CN_TRY(tmp_stream_create(&w->ctx->run, TMP_FORWARD, &pq->values));
        pq->values_open = true;
    }
    return tmp_stream_append(&pq->values, (cn_slice){bytes, n});
}

static cn_status page_header(struct io_write_state *w, uint64_t raw, uint64_t stored)
{
    struct io_thrift_writer *t = &w->pq->thrift;
    CN_TRY(io_thrift_write_struct_begin(t));
    CN_TRY(io_thrift_write_field(t, 1, IO_THRIFT_I32));
    CN_TRY(io_thrift_write_i32(t, 0)); /* DATA_PAGE */
    CN_TRY(io_thrift_write_field(t, 2, IO_THRIFT_I32));
    CN_TRY(io_thrift_write_i32(t, (int32_t)raw));
    CN_TRY(io_thrift_write_field(t, 3, IO_THRIFT_I32));
    CN_TRY(io_thrift_write_i32(t, (int32_t)stored));
    CN_TRY(io_thrift_write_field(t, 5, IO_THRIFT_STRUCT));
    CN_TRY(io_thrift_write_struct_begin(t));
    CN_TRY(io_thrift_write_field(t, 1, IO_THRIFT_I32));
    CN_TRY(io_thrift_write_i32(t, (int32_t)w->pq->page_rows));
    for (int16_t id = 2; id <= 4; id++) {
        CN_TRY(io_thrift_write_field(t, id, IO_THRIFT_I32));
        CN_TRY(io_thrift_write_i32(t, id == 2 ? 0 : 3)); /* PLAIN values, RLE levels */
    }
    CN_TRY(io_thrift_write_struct_end(t));
    CN_TRY(io_thrift_write_struct_end(t));
    return io_thrift_write_flush(t);
}

/* Compressed bytes into the packed stream; every input byte taken, and at the end every output byte. */
static cn_status codec_take(struct io_write_state *w, const uint8_t *in, uint32_t len, bool end)
{
    uint32_t pos = 0;
    for (bool done = false;;) {
        uint32_t used = 0, out_len = 0;
        CN_TRY(io_codec_run((struct io_codec *)w->work.ptr, (cn_slice){in + pos, len - pos}, end, w->zout.ptr,
                            MEM_SLAB_BYTES, &used, &out_len, &done));
        pos += used;
        if (out_len > 0) CN_TRY(tmp_stream_append(&w->pq->packed, (cn_slice){w->zout.ptr, out_len}));
        if (end ? done : pos == len && out_len == 0) return CN_OK;
        if (used == 0 && out_len == 0) return CN_ERR_INTERNAL;
    }
}

/* The page's bytes, the level length, the levels and the values, in buffer-sized pieces to the sink or the codec. */
static cn_status page_bytes(struct io_write_state *w, bool compress)
{
    struct io_pq_write *pq = w->pq;
    uint8_t *buf = (uint8_t *)w->work.ptr + IO_WRITE_BUF_AT;
    put_le(buf, pq->def_len, 4);
    memcpy(buf + 4, pq->def, pq->def_len);
    uint32_t len = 4 + pq->def_len;
    struct tmp_reader reader = {0};
    bool reading = pq->values_open;
    cn_status status = reading ? tmp_reader_open(&pq->values, &reader) : CN_OK;
    for (bool end = false; status == CN_OK && !end;) {
        uint32_t got = 0;
        if (reading && len < IO_WRITE_BUF_BYTES) {
            status = tmp_stream_read(&reader, buf + len, IO_WRITE_BUF_BYTES - len, &got);
            if (status == CN_EOF) status = CN_OK, reading = false;
            len += got;
            if (status != CN_OK || (reading && len < IO_WRITE_BUF_BYTES)) continue;
        }
        end = !reading;
        status = compress ? codec_take(w, buf, len, end) : out_write(w, buf, len);
        len = 0;
    }
    if (pq->values_open) {
        if (reader.stream != nullptr) tmp_reader_close(&reader);
        tmp_stream_drop(&pq->values);
        pq->values_open = false;
    }
    return status;
}

static cn_status copy_packed(struct io_write_state *w)
{
    struct tmp_reader reader;
    CN_TRY(tmp_reader_open(&w->pq->packed, &reader));
    uint8_t *buf = (uint8_t *)w->work.ptr + IO_WRITE_BUF_AT;
    cn_status status = CN_OK;
    for (;;) {
        uint32_t got = 0;
        status = tmp_stream_read(&reader, buf, IO_WRITE_BUF_BYTES, &got);
        if (status != CN_OK || got == 0) break;
        status = out_write(w, buf, got);
        if (status != CN_OK) break;
    }
    tmp_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status page_end(struct io_write_state *w)
{
    struct io_pq_write *pq = w->pq;
    if (pq->page_rows == 0) return CN_OK;
    def_close_run(pq);
    if (pq->n_bits > 0) {
        CN_TRY(values_put(w, &pq->bits, 1));
        pq->bits = pq->n_bits = 0;
    }
    if (pq->values_open) CN_TRY(tmp_stream_seal(&pq->values));
    uint64_t raw = 4 + pq->def_len + (pq->values_open ? pq->values.length : 0);
    if (raw > INT32_MAX) return io_write_lossy(w, "holds a value too large for a Parquet page");
    uint64_t start = pq->offset;
    uint64_t stored = raw;
    if (pq->codec == IO_CODEC_NONE) {
        CN_TRY(page_header(w, raw, raw));
        CN_TRY(page_bytes(w, false));
    } else {
        CN_TRY(tmp_stream_create(&w->ctx->run, TMP_FORWARD, &pq->packed));
        cn_status status = io_codec_open((struct io_codec *)w->work.ptr, &w->ctx->run, pq->codec, false, raw);
        w->codec_open = status == CN_OK;
        if (status == CN_OK) status = page_bytes(w, true);
        if (w->codec_open) io_codec_close((struct io_codec *)w->work.ptr);
        w->codec_open = false;
        if (status == CN_OK) status = tmp_stream_seal(&pq->packed);
        stored = pq->packed.length;
        if (status == CN_OK && stored > INT32_MAX)
            status = io_write_lossy(w, "holds a value too large for a Parquet page");
        if (status == CN_OK) status = page_header(w, raw, stored);
        if (status == CN_OK) status = copy_packed(w);
        tmp_stream_drop(&pq->packed);
        CN_TRY(status);
    }
    uint64_t header = pq->offset - start - stored;
    pq->chunk.raw += header + raw;
    pq->chunk.stored += header + stored;
    pq->chunk.values += pq->page_rows;
    pq->page_rows = 0;
    pq->def_len = 0;
    return CN_OK;
}

/* One more definition level; a new page first when the levels or the values are full. */
static cn_status def_push(struct io_write_state *w, uint8_t level, uint64_t count, uint64_t value_bytes)
{
    struct io_pq_write *pq = w->pq;
    uint64_t values = pq->values_open ? pq->values.length : 0;
    bool new_run = pq->run_len == 0 || pq->run_value != level;
    if ((new_run && pq->def_len + 24 > PQ_DEF_CAP) ||
        (value_bytes > 0 && values > 0 && values + value_bytes > IO_PARQUET_PAGE_BYTES)) {
        CN_TRY(page_end(w));
        new_run = true;
    }
    if (new_run) {
        def_close_run(pq);
        pq->run_value = level;
    }
    pq->run_len += count;
    pq->page_rows += count;
    return CN_OK;
}

static cn_status cell_write(struct io_write_state *w, cn_slice rec)
{
    struct io_pq_write *pq = w->pq;
    const uint8_t *body = rec.ptr + 1;
    uint32_t n = (uint32_t)rec.len - 1;
    bool array = pq->cls == PC_STRING || pq->cls == PC_BYTES || pq->cls == PC_DECIMAL;
    if (rec.ptr[0] == REC_LOB) {
        lob_loc loc;
        memcpy(&loc, body, sizeof loc);
        val_ref v = {.tag = FMT_TAG_LOB_REF};
        memcpy(v.u.raw, &loc, sizeof loc);
        struct val_reader reader;
        CN_TRY(val_reader_open(&reader, &v, &w->ctx->run));
        if (reader.len > INT32_MAX) return io_write_lossy(w, "holds a value too large for a Parquet page");
        CN_TRY(def_push(w, 1, 1, 4 + reader.len));
        uint8_t prefix[4];
        put_le(prefix, reader.len, 4);
        CN_TRY(values_put(w, prefix, 4));
        uint8_t *buf = (uint8_t *)w->work.ptr + IO_WRITE_BUF_AT;
        for (;;) {
            uint32_t got = 0;
            cn_status status = val_reader_read(&reader, buf, IO_WRITE_BUF_BYTES, &got);
            if (status == CN_EOF || (status == CN_OK && got == 0)) break;
            CN_TRY(status);
            CN_TRY(values_put(w, buf, got));
        }
        return CN_OK;
    }
    if (pq->cls == PC_BOOL) {
        CN_TRY(def_push(w, 1, 1, 0));
        pq->bits |= (uint8_t)(body[0] << pq->n_bits);
        if (++pq->n_bits == 8) {
            CN_TRY(values_put(w, &pq->bits, 1));
            pq->bits = pq->n_bits = 0;
        }
        return CN_OK;
    }
    CN_TRY(def_push(w, 1, 1, n + (array ? 4 : 0)));
    if (array) {
        uint8_t prefix[4];
        put_le(prefix, n, 4);
        CN_TRY(values_put(w, prefix, 4));
    }
    return values_put(w, body, n);
}

static cn_status chunk_end(struct io_write_state *w)
{
    struct io_pq_write *pq = w->pq;
    CN_TRY(page_end(w));
    CN_TRY(tmp_stream_append(&pq->footer, (cn_slice){(const uint8_t *)&pq->chunk, sizeof pq->chunk}));
    return CN_OK;
}

static void column_begin(struct io_pq_write *pq)
{
    pq->chunk = (struct pq_chunk_rec){.offset = pq->offset};
    pq->run_len = 0;
    pq->row = 0;
}

/* The column's nulls after its last value, then its chunk. */
static cn_status column_end(struct io_write_state *w)
{
    struct io_pq_write *pq = w->pq;
    w->col = pq->col;
    if (pq->group_rows > pq->row) CN_TRY(def_push(w, 0, pq->group_rows - pq->row, 0));
    CN_TRY(chunk_end(w));
    pq->group_raw += pq->chunk.raw;
    return CN_OK;
}

/* Closes every column up to column `to`, starting each next one. */
static cn_status columns_close(struct io_write_state *w, uint32_t to)
{
    struct io_pq_write *pq = w->pq;
    while (pq->col < to) {
        CN_TRY(column_end(w));
        if (++pq->col < w->n_cols) column_begin(pq);
    }
    return CN_OK;
}

static cn_status group_end(struct io_write_state *w)
{
    struct io_pq_write *pq = w->pq;
    if (!pq->in_group) return CN_OK;
    CN_TRY(columns_close(w, w->n_cols));
    struct pq_group_rec group = {.rows = pq->group_rows, .bytes = pq->group_raw};
    CN_TRY(tmp_stream_append(&pq->footer, (cn_slice){(const uint8_t *)&group, sizeof group}));
    pq->groups++;
    pq->total_rows += pq->group_rows;
    pq->in_group = false;
    return CN_OK;
}

static cn_status integer_at(struct io_write_state *w, const struct exec_batch *batch, uint32_t col, uint32_t row,
                            int64_t *out)
{
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref v;
    CN_TRY(exec_cell_read(w->ctx, batch, col, row, buf, &v));
    if (v.tag != FMT_TAG_INTEGER)
        return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "a Parquet cell's place is not an integer");
    *out = v.u.i;
    return CN_OK;
}

cn_status io_write_pq_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    struct io_pq_write *pq = w->pq;
    int64_t group = 0, col = 0, at = 0;
    CN_TRY(integer_at(w, batch, 0, row, &group));
    CN_TRY(integer_at(w, batch, 1, row, &col));
    CN_TRY(integer_at(w, batch, 2, row, &at));
    if (group < 0) {
        struct pq_col info;
        int64_t note = 0;
        if (pq->groups > 0 || pq->in_group || col < 0 || (uint64_t)col >= w->n_cols)
            return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "a Parquet column note out of place");
        CN_TRY(integer_at(w, batch, 3, row, &note));
        CN_TRY(pc_array_get(&pq->cols, (uint64_t)col, &info));
        info.note = (uint64_t)note;
        return pc_array_set(&pq->cols, (uint64_t)col, &info);
    }
    if (col < 0) {
        CN_TRY(group_end(w));
        pq->group_rows = (uint64_t)at;
        pq->group_raw = 0;
        pq->col = 0;
        pq->in_group = true;
        w->rows += (uint64_t)at;
        if (w->n_cols > 0) column_begin(pq);
        return CN_OK;
    }
    if (!pq->in_group || (uint64_t)col >= w->n_cols || (uint32_t)col < pq->col ||
        ((uint32_t)col == pq->col && (uint64_t)at < pq->row) || (uint64_t)at >= pq->group_rows)
        return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "Parquet cells out of group, column and row order");
    CN_TRY(columns_close(w, (uint32_t)col));
    w->col = pq->col;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    uint8_t rec[1 + FMT_INLINE_VALUE_MAX];
    uint32_t len = 0;
    val_ref v;
    CN_TRY(exec_cell_read(w->ctx, batch, 3, row, buf, &v));
    CN_TRY(cell_record(w, pq->col, &v, rec, &len));
    struct pq_col info;
    CN_TRY(pc_array_get(&pq->cols, pq->col, &info));
    pq->cls = info.cls;
    if ((uint64_t)at > pq->row) CN_TRY(def_push(w, 0, (uint64_t)at - pq->row, 0));
    CN_TRY(cell_write(w, (cn_slice){rec, len}));
    pq->row = (uint64_t)at + 1;
    return CN_OK;
}

static cn_status write_i32_field(struct io_thrift_writer *t, int16_t id, int32_t value)
{
    CN_TRY(io_thrift_write_field(t, id, IO_THRIFT_I32));
    return io_thrift_write_i32(t, value);
}

static cn_status write_i64_field(struct io_thrift_writer *t, int16_t id, int64_t value)
{
    CN_TRY(io_thrift_write_field(t, id, IO_THRIFT_I64));
    return io_thrift_write_i64(t, value);
}

static cn_status empty_struct_field(struct io_thrift_writer *t, int16_t id)
{
    CN_TRY(io_thrift_write_field(t, id, IO_THRIFT_STRUCT));
    CN_TRY(io_thrift_write_struct_begin(t));
    return io_thrift_write_struct_end(t);
}

static int32_t physical_of(uint8_t cls)
{
    static const int32_t physical[] = {
        [PC_NONE] = 1,       [PC_BOOL] = 0,           [PC_INT] = 2,         [PC_FLOAT] = 5,
        [PC_STRING] = 6,     [PC_BYTES] = 6,          [PC_UUID] = 7,        [PC_DATE] = 1,
        [PC_LOCAL_TIME] = 2, [PC_TIME] = 2,           [PC_LOCAL_DATETIME] = 2, [PC_DATETIME] = 2,
        [PC_DECIMAL] = 6,
    };
    return physical[cls];
}

/* The column's LogicalType union: NullType for a column without a value, nothing for plain types. */
static cn_status logical_type(struct io_thrift_writer *t, const struct pq_col *col)
{
    uint8_t cls = col->cls;
    if (cls == PC_BOOL || cls == PC_INT || cls == PC_FLOAT || cls == PC_BYTES) return CN_OK;
    CN_TRY(io_thrift_write_field(t, 10, IO_THRIFT_STRUCT));
    CN_TRY(io_thrift_write_struct_begin(t));
    switch (cls) {
    case PC_NONE: CN_TRY(empty_struct_field(t, 11)); break;
    case PC_STRING: CN_TRY(empty_struct_field(t, 1)); break;
    case PC_UUID: CN_TRY(empty_struct_field(t, 14)); break;
    case PC_DATE: CN_TRY(empty_struct_field(t, 6)); break;
    case PC_DECIMAL:
        CN_TRY(io_thrift_write_field(t, 5, IO_THRIFT_STRUCT));
        CN_TRY(io_thrift_write_struct_begin(t));
        CN_TRY(write_i32_field(t, 1, (int32_t)col->scale));
        CN_TRY(write_i32_field(t, 2, (int32_t)(col->precision > INT32_MAX ? INT32_MAX : col->precision)));
        CN_TRY(io_thrift_write_struct_end(t));
        break;
    default: {
        bool time = cls == PC_LOCAL_TIME || cls == PC_TIME;
        CN_TRY(io_thrift_write_field(t, time ? 7 : 8, IO_THRIFT_STRUCT));
        CN_TRY(io_thrift_write_struct_begin(t));
        CN_TRY(io_thrift_write_bool_field(t, 1, cls == PC_TIME || cls == PC_DATETIME));
        CN_TRY(io_thrift_write_field(t, 2, IO_THRIFT_STRUCT));
        CN_TRY(io_thrift_write_struct_begin(t));
        CN_TRY(empty_struct_field(t, in_nanos(col) ? 3 : 2)); /* NANOS or MICROS */
        CN_TRY(io_thrift_write_struct_end(t));
        CN_TRY(io_thrift_write_struct_end(t));
    }
    }
    return io_thrift_write_struct_end(t);
}

/* The older ConvertedType, with a decimal's scale and precision, for readers that predate LogicalType; none where it
 * has no equivalent: nanoseconds, UUID, a column without a value, and local times and datetimes, since the converted
 * time types mean UTC. */
static cn_status converted_type(struct io_thrift_writer *t, const struct pq_col *col)
{
    int32_t converted = -1;
    switch (col->cls) {
    case PC_STRING: converted = 0; break; /* UTF8 */
    case PC_DECIMAL: converted = 5; break;
    case PC_DATE: converted = 6; break;
    case PC_TIME: converted = in_nanos(col) ? -1 : 8; break;      /* TIME_MICROS */
    case PC_DATETIME: converted = in_nanos(col) ? -1 : 10; break; /* TIMESTAMP_MICROS */
    default: break;
    }
    if (converted < 0) return CN_OK;
    CN_TRY(write_i32_field(t, 6, converted));
    if (col->cls != PC_DECIMAL) return CN_OK;
    CN_TRY(write_i32_field(t, 7, (int32_t)col->scale));
    return write_i32_field(t, 8, (int32_t)(col->precision > INT32_MAX ? INT32_MAX : col->precision));
}

static cn_status column_name(struct io_write_state *w, uint32_t index, cn_slice *name)
{
    struct io_column column = {0};
    CN_TRY(w->schema->column(w->schema->ctx, index, &column));
    *name = column.name;
    return CN_OK;
}

static cn_status schema_list(struct io_write_state *w)
{
    struct io_thrift_writer *t = &w->pq->thrift;
    CN_TRY(io_thrift_write_field(t, 2, IO_THRIFT_LIST));
    CN_TRY(io_thrift_write_list(t, IO_THRIFT_STRUCT, w->n_cols + 1));
    CN_TRY(io_thrift_write_struct_begin(t));
    CN_TRY(io_thrift_write_field(t, 4, IO_THRIFT_BINARY));
    CN_TRY(io_thrift_write_binary(t, (cn_slice){(const uint8_t *)"schema", 6}));
    CN_TRY(write_i32_field(t, 5, (int32_t)w->n_cols));
    CN_TRY(io_thrift_write_struct_end(t));
    for (uint32_t i = 0; i < w->n_cols; i++) {
        struct pq_col col;
        cn_slice name;
        CN_TRY(pc_array_get(&w->pq->cols, i, &col));
        CN_TRY(io_thrift_write_struct_begin(t));
        CN_TRY(write_i32_field(t, 1, physical_of(col.cls)));
        if (col.cls == PC_UUID) CN_TRY(write_i32_field(t, 2, 16));
        CN_TRY(write_i32_field(t, 3, 1)); /* OPTIONAL */
        CN_TRY(column_name(w, i, &name));
        CN_TRY(io_thrift_write_field(t, 4, IO_THRIFT_BINARY));
        CN_TRY(io_thrift_write_binary(t, name));
        CN_TRY(converted_type(t, &col));
        CN_TRY(logical_type(t, &col));
        CN_TRY(io_thrift_write_struct_end(t));
    }
    return CN_OK;
}

static cn_status footer_read(struct tmp_reader *reader, void *dst, uint32_t n)
{
    uint32_t got = 0;
    CN_TRY(tmp_stream_read(reader, dst, n, &got));
    return got == n ? CN_OK : CN_ERR_CORRUPT_TEMP;
}

static cn_status chunk_meta(struct io_write_state *w, uint32_t index, const struct pq_chunk_rec *chunk)
{
    struct io_thrift_writer *t = &w->pq->thrift;
    struct pq_col col;
    cn_slice name;
    CN_TRY(pc_array_get(&w->pq->cols, index, &col));
    CN_TRY(io_thrift_write_struct_begin(t));
    CN_TRY(write_i64_field(t, 2, (int64_t)chunk->offset));
    CN_TRY(io_thrift_write_field(t, 3, IO_THRIFT_STRUCT));
    CN_TRY(io_thrift_write_struct_begin(t));
    CN_TRY(write_i32_field(t, 1, physical_of(col.cls)));
    CN_TRY(io_thrift_write_field(t, 2, IO_THRIFT_LIST));
    CN_TRY(io_thrift_write_list(t, IO_THRIFT_I32, 2));
    CN_TRY(io_thrift_write_i32(t, 0));
    CN_TRY(io_thrift_write_i32(t, 3));
    CN_TRY(io_thrift_write_field(t, 3, IO_THRIFT_LIST));
    CN_TRY(io_thrift_write_list(t, IO_THRIFT_BINARY, 1));
    CN_TRY(column_name(w, index, &name));
    CN_TRY(io_thrift_write_binary(t, name));
    CN_TRY(write_i32_field(t, 4, w->pq->codec));
    CN_TRY(write_i64_field(t, 5, (int64_t)chunk->values));
    CN_TRY(write_i64_field(t, 6, (int64_t)chunk->raw));
    CN_TRY(write_i64_field(t, 7, (int64_t)chunk->stored));
    CN_TRY(write_i64_field(t, 9, (int64_t)chunk->offset));
    CN_TRY(io_thrift_write_struct_end(t));
    return io_thrift_write_struct_end(t);
}

static cn_status row_groups(struct io_write_state *w, struct tmp_reader *reader)
{
    struct io_pq_write *pq = w->pq;
    struct io_thrift_writer *t = &pq->thrift;
    CN_TRY(io_thrift_write_field(t, 4, IO_THRIFT_LIST));
    CN_TRY(io_thrift_write_list(t, IO_THRIFT_STRUCT, (uint32_t)pq->groups));
    for (uint64_t g = 0; g < pq->groups; g++) {
        CN_TRY(io_thrift_write_struct_begin(t));
        CN_TRY(io_thrift_write_field(t, 1, IO_THRIFT_LIST));
        CN_TRY(io_thrift_write_list(t, IO_THRIFT_STRUCT, w->n_cols));
        for (uint32_t i = 0; i < w->n_cols; i++) {
            struct pq_chunk_rec chunk;
            CN_TRY(footer_read(reader, &chunk, sizeof chunk));
            CN_TRY(chunk_meta(w, i, &chunk));
        }
        struct pq_group_rec group;
        CN_TRY(footer_read(reader, &group, sizeof group));
        CN_TRY(write_i64_field(t, 2, (int64_t)group.bytes));
        CN_TRY(write_i64_field(t, 3, (int64_t)group.rows));
        CN_TRY(io_thrift_write_struct_end(t));
    }
    return CN_OK;
}

cn_status io_write_pq_finish(struct io_write_state *w)
{
    struct io_pq_write *pq = w->pq;
    CN_TRY(group_end(w));
    CN_TRY(tmp_stream_seal(&pq->footer));
    struct tmp_reader reader;
    CN_TRY(tmp_reader_open(&pq->footer, &reader));
    uint64_t start = pq->offset;
    struct io_thrift_writer *t = &pq->thrift;
    cn_status status = io_thrift_write_struct_begin(t);
    if (status == CN_OK) status = write_i32_field(t, 1, 1);
    if (status == CN_OK) status = schema_list(w);
    if (status == CN_OK) status = write_i64_field(t, 3, (int64_t)pq->total_rows);
    if (status == CN_OK) status = row_groups(w, &reader);
    if (status == CN_OK) status = io_thrift_write_field(t, 6, IO_THRIFT_BINARY);
    if (status == CN_OK) status = io_thrift_write_binary(t, (cn_slice){(const uint8_t *)"constellation", 13});
    if (status == CN_OK) status = io_thrift_write_struct_end(t);
    if (status == CN_OK) status = io_thrift_write_flush(t);
    tmp_reader_close(&reader);
    CN_TRY(status);
    uint64_t footer = pq->offset - start;
    if (footer > UINT32_MAX) return io_write_lossy(w, "makes a Parquet footer above 4 GiB");
    uint8_t tail[8] = {0, 0, 0, 0, 'P', 'A', 'R', '1'};
    put_le(tail, footer, 4);
    return out_write(w, tail, sizeof tail);
}

void io_write_pq_close(struct io_write_state *w)
{
    struct io_pq_write *pq = w->pq;
    if (pq == nullptr) return;
    struct run_ctx *run = &w->ctx->run;
    if (pq->values_open) tmp_stream_drop(&pq->values);
    if (pq->footer_open) tmp_stream_drop(&pq->footer);
    if (pq->cols_open) pc_array_close(&pq->cols);
    w->pq = nullptr;
    mem_slab_put(run->runtime, run->account, pq->slab);
}
