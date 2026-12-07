/* Parquet: each row group's cells go through a sorter keyed (column, row), then column by column into data pages
 * (v1, PLAIN values, RLE definition levels); each page is staged in temp, through the codec, before its header and
 * bytes reach the sink. The chunk and group records are spooled and become the footer at the end. A column takes the
 * type of its first value. */
#include <string.h>

#include "io_thrift.h"
#include "io_write.h"
#include "pc.h"
#include "sort.h"

enum : uint32_t {
    PQ_DEF_CAP = 16384,
    PQ_CANCEL_EVERY = 65536,
    PQ_DECIMAL_BYTES_MAX = 900, /* what the reader takes */
    PQ_KEY_BYTES = 12,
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
};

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
    struct sorter sorter;
    struct tmp_stream values; /* the page's values */
    struct tmp_stream packed; /* the page through the codec */
    struct tmp_stream footer; /* chunk and group records */
    struct pc_array cols;
    struct io_thrift_writer thrift;
    struct pq_out out;
    uint64_t offset; /* bytes given to the sink */
    uint64_t group_rows, group_bytes, groups, total_rows;
    struct pq_chunk_rec chunk;
    uint64_t page_rows, run_len;
    uint32_t def_len;
    uint8_t run_value;
    uint8_t bits, n_bits; /* booleans not yet a whole byte */
    uint8_t codec;
    uint8_t cls; /* the class of the chunk being written */
    bool sorter_open, values_open, cols_open, footer_open;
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

/* The unscaled value as minimal big-endian two's complement, the form Parquet's DECIMAL takes. */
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
    if (scale < 0 || scale > INT32_MAX) return io_write_lossy(w, "holds a decimal whose scale Parquet cannot hold");
    if (col->precision != 0 && scale != col->scale)
        return io_write_lossy(w, "holds decimals of different scales, which one Parquet column cannot hold");
    // Base 10^9 limbs, least significant first, into 32-bit words by Horner's rule from the top.
    uint32_t words[(FMT_INLINE_VALUE_MAX / 4) + 2] = {0};
    uint32_t n_words = 0;
    for (uint64_t i = count; i-- > 0;) {
        uint64_t carry = get_le(cur.p + i * 4, 4);
        for (uint32_t k = 0; k < n_words; k++) {
            uint64_t next = (uint64_t)words[k] * 1000000000u + carry;
            words[k] = (uint32_t)next;
            carry = next >> 32;
        }
        if (carry != 0) words[n_words++] = (uint32_t)carry;
    }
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
    uint32_t digits = count == 0 ? 1 : decimal_digits((uint32_t)get_le(cur.p + (count - 1) * 4, 4), count);
    if (digits < (uint64_t)scale) digits = (uint32_t)scale;
    col->scale = scale;
    if (digits > col->precision) col->precision = digits;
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
        case PC_LOCAL_TIME: memcpy(body, v->u.raw, 8); break;
        case PC_TIME:
            if (get_le(v->u.raw + 8, 4) != 0) return io_write_lossy(w, "holds a time whose offset is not 0");
            memcpy(body, v->u.raw, 8);
            break;
        case PC_LOCAL_DATETIME:
        case PC_DATETIME: {
            if (cls == PC_DATETIME && get_le(v->u.raw + 12, 6) != 0)
                return io_write_lossy(w, "holds a datetime with a zone or an offset other than 0");
            int64_t nanos = 0;
            if (ckd_mul(&nanos, (int64_t)get_le(v->u.raw, 8), 1000000000) ||
                ckd_add(&nanos, nanos, (int64_t)get_le(v->u.raw + 8, 4)))
                return io_write_lossy(w, "holds a datetime beyond Parquet's nanosecond range");
            put_le(body, (uint64_t)nanos, 8);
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

static bool lob_temp(struct io_write_state *w, const lob_loc *loc)
{
    return w->ctx->run.temp != nullptr && loc->file == tmp_space_slot(w->ctx->run.temp);
}

static cn_status group_flush(struct io_write_state *w);

cn_status io_write_pq_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    struct io_pq_write *pq = w->pq;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    uint8_t rec[1 + FMT_INLINE_VALUE_MAX];
    for (uint32_t col = 0; col < w->n_cols; col++) {
        val_ref v;
        w->col = col;
        CN_TRY(exec_cell_read(w->ctx, batch, col, row, buf, &v));
        if (v.tag == FMT_TAG_NULL || v.tag == FMT_TAG_UNBOUND) continue;
        uint32_t len = 0;
        CN_TRY(cell_record(w, col, &v, rec, &len));
        if (!pq->sorter_open) {
            struct sort_spec spec = {.slabs = SORT_SLABS_MIN, .prefix_len = PQ_KEY_BYTES, .limit = UINT64_MAX};
            CN_TRY(sort_open(&pq->sorter, &w->ctx->run, &spec));
            pq->sorter_open = true;
        }
        uint8_t key[PQ_KEY_BYTES];
        for (uint32_t i = 0; i < 4; i++) key[i] = (uint8_t)(col >> (24 - 8 * i));
        for (uint32_t i = 0; i < 8; i++) key[4 + i] = (uint8_t)(pq->group_rows >> (56 - 8 * i));
        const lob_loc *loc = (const lob_loc *)(const void *)v.u.raw;
        bool held = v.tag == FMT_TAG_LOB_REF && lob_temp(w, loc);
        if (held) CN_TRY(exec_lob_ref(w->ctx->lobs, loc));
        bool stored = false;
        cn_status status = sort_add(&pq->sorter, key, sizeof key, 0, rec, len, &stored);
        while (status == CN_OK && !stored) {
            bool done = false;
            while (status == CN_OK && !done) status = sort_spill_step(&pq->sorter, &done);
            if (status == CN_OK) status = sort_add(&pq->sorter, key, sizeof key, 0, rec, len, &stored);
        }
        if (status != CN_OK && held) exec_lob_unref(w->ctx->lobs, loc);
        CN_TRY(status);
        pq->group_bytes += PQ_KEY_BYTES + len;
    }
    pq->group_rows++;
    if (pq->group_rows == IO_PARQUET_GROUP_ROWS || pq->group_bytes >= IO_PARQUET_GROUP_BYTES) return group_flush(w);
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
        if (lob_temp(w, &loc)) exec_lob_unref(w->ctx->lobs, &loc);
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

static cn_status group_flush(struct io_write_state *w)
{
    struct io_pq_write *pq = w->pq;
    if (pq->group_rows == 0) return CN_OK;
    if (pq->sorter_open)
        for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&pq->sorter, &ready));
    cn_slice key = {0}, rec = {0};
    cn_status status = pq->sorter_open ? sort_next(&pq->sorter, &key, &rec) : CN_EOF;
    uint64_t group_raw = 0, seen = 0;
    for (uint32_t col = 0; col < w->n_cols; col++) {
        struct pq_col info;
        CN_TRY(pc_array_get(&pq->cols, col, &info));
        w->col = col;
        pq->cls = info.cls;
        pq->chunk = (struct pq_chunk_rec){.offset = pq->offset};
        pq->run_len = 0;
        uint64_t row = 0;
        for (; status == CN_OK; status = sort_next(&pq->sorter, &key, &rec)) {
            uint32_t at = (uint32_t)key.ptr[0] << 24 | (uint32_t)key.ptr[1] << 16 | (uint32_t)key.ptr[2] << 8 | key.ptr[3];
            if (at != col) break;
            uint64_t r = 0;
            for (uint32_t i = 4; i < PQ_KEY_BYTES; i++) r = r << 8 | key.ptr[i];
            if (r > row) CN_TRY(def_push(w, 0, r - row, 0));
            CN_TRY(cell_write(w, rec));
            row = r + 1;
            if (++seen % PQ_CANCEL_EVERY == 0 && w->ctx->run.cancel != nullptr && atomic_load(w->ctx->run.cancel) != 0)
                return CN_ERR_CANCELLED;
        }
        if (status != CN_OK && status != CN_EOF) return status;
        if (pq->group_rows > row) CN_TRY(def_push(w, 0, pq->group_rows - row, 0));
        CN_TRY(chunk_end(w));
        group_raw += pq->chunk.raw;
    }
    struct pq_group_rec group = {.rows = pq->group_rows, .bytes = group_raw};
    CN_TRY(tmp_stream_append(&pq->footer, (cn_slice){(const uint8_t *)&group, sizeof group}));
    if (pq->sorter_open) sort_close(&pq->sorter);
    pq->sorter_open = false;
    pq->groups++;
    pq->total_rows += pq->group_rows;
    pq->group_rows = pq->group_bytes = 0;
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
        CN_TRY(empty_struct_field(t, 3)); /* NANOS */
        CN_TRY(io_thrift_write_struct_end(t));
        CN_TRY(io_thrift_write_struct_end(t));
    }
    }
    return io_thrift_write_struct_end(t);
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
    CN_TRY(group_flush(w));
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
    if (pq->sorter_open) sort_close(&pq->sorter);
    if (pq->values_open) tmp_stream_drop(&pq->values);
    if (pq->footer_open) tmp_stream_drop(&pq->footer);
    if (pq->cols_open) pc_array_close(&pq->cols);
    w->pq = nullptr;
    mem_slab_put(run->runtime, run->account, pq->slab);
}
