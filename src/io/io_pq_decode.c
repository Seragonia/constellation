/* Parquet pages: definition levels, the nine value encodings and the conversion of each logical type, written as cell
 * records. Every byte is read through a bounded cursor over the page's own range. */
#include "io_parquet.h"

#include <string.h>

enum : uint32_t {
    ENC_PLAIN = 0,
    ENC_PLAIN_DICTIONARY = 2,
    ENC_RLE = 3,
    ENC_BIT_PACKED = 4,
    ENC_DELTA_BINARY_PACKED = 5,
    ENC_DELTA_LENGTH_BYTE_ARRAY = 6,
    ENC_DELTA_BYTE_ARRAY = 7,
    ENC_RLE_DICTIONARY = 8,
    ENC_BYTE_STREAM_SPLIT = 9,
    DELTA_MINIS_MAX = 64,
    DECIMAL_BYTES_MAX = 900, /* keeps the decimal's encoding within FMT_INLINE_VALUE_MAX */
    PREV_BYTES = 1024,
};

static cn_status corrupt(struct io_reader_state *reader, uint64_t offset, const char *reason)
{
    (void)io_source_error(reader, CN_ERR_IMPORT_CORRUPT, offset, reason);
    return CN_ERR_IMPORT_CORRUPT;
}

/* Bytes [pos, end) of a page section, buffered. */
struct cursor {
    const struct pq_bytes *bytes;
    uint8_t *buf;
    uint32_t cap;
    uint32_t head;
    uint32_t len;
    uint64_t pos; /* of buf[head] */
    uint64_t end;
};

// NOLINTNEXTLINE(readability-non-const-parameter): cursor_need refills buf
static void cursor_init(struct cursor *cur, const struct pq_bytes *bytes, uint8_t *buf, uint32_t cap, uint64_t pos,
                        uint64_t end)
{
    *cur = (struct cursor){.bytes = bytes, .buf = buf, .cap = cap, .pos = pos, .end = end};
}

static cn_status cursor_need(struct io_reader_state *reader, struct cursor *cur, uint32_t n)
{
    CN_ASSERT(n <= cur->cap);
    if (cur->len >= n) return CN_OK;
    if (n > cur->end - cur->pos) return corrupt(reader, cur->end, "Parquet page ends inside a value");
    memmove(cur->buf, cur->buf + cur->head, cur->len);
    cur->head = 0;
    while (cur->len < n) {
        uint64_t left = cur->end - cur->pos - cur->len;
        uint32_t want = cur->cap - cur->len < left ? cur->cap - cur->len : (uint32_t)left;
        uint32_t got = 0;
        CN_TRY(pq_read_at(cur->bytes, cur->pos + cur->len, cur->buf + cur->len, want, &got));
        if (got == 0) return corrupt(reader, cur->pos + cur->len, "Parquet file ends inside a page");
        cur->len += got;
    }
    return CN_OK;
}

static const uint8_t *cursor_ptr(const struct cursor *cur)
{
    return cur->buf + cur->head;
}

static void cursor_skip(struct cursor *cur, uint32_t n)
{
    cur->head += n;
    cur->len -= n;
    cur->pos += n;
}

static cn_status cursor_byte(struct io_reader_state *reader, struct cursor *cur, uint8_t *out)
{
    CN_TRY(cursor_need(reader, cur, 1));
    *out = *cursor_ptr(cur);
    cursor_skip(cur, 1);
    return CN_OK;
}

static cn_status cursor_uleb(struct io_reader_state *reader, struct cursor *cur, uint64_t *out)
{
    uint64_t value = 0;
    for (uint32_t shift = 0; shift < 70; shift += 7) {
        uint8_t byte = 0;
        CN_TRY(cursor_byte(reader, cur, &byte));
        if (shift == 63 && byte > 1) break;
        value |= (uint64_t)(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) {
            *out = value;
            return CN_OK;
        }
    }
    return corrupt(reader, cur->pos, "Parquet varint longer than 64 bits");
}

static uint32_t width_of(uint64_t max)
{
    uint32_t width = 0;
    while (width < 64 && (max >> width) != 0) width++;
    return width;
}

/* RLE and bit-packed hybrid runs. */
struct hybrid {
    struct cursor *cur;
    uint32_t width;
    uint32_t left;
    uint32_t value;
    uint32_t where;
    bool packed;
    uint32_t group[8];
};

static cn_status hybrid_next(struct io_reader_state *reader, struct hybrid *run, uint32_t *out)
{
    struct cursor *cur = run->cur;
    if (run->left == 0) {
        uint64_t header = 0;
        CN_TRY(cursor_uleb(reader, cur, &header));
        if (header >> 1 == 0 || header >> 1 > UINT32_MAX / 8)
            return corrupt(reader, cur->pos, "Parquet RLE run of no or too many values");
        run->packed = (header & 1) != 0;
        if (run->packed) {
            run->left = (uint32_t)(header >> 1) * 8;
            run->where = 8;
        } else {
            uint32_t bytes = (run->width + 7) / 8;
            CN_TRY(cursor_need(reader, cur, bytes));
            uint64_t value = base_le_n(cursor_ptr(cur), bytes);
            cursor_skip(cur, bytes);
            if (run->width < 32 && value >> run->width != 0)
                return corrupt(reader, cur->pos, "Parquet RLE value wider than its bit width");
            run->left = (uint32_t)(header >> 1);
            run->value = (uint32_t)value;
        }
    }
    if (run->packed && run->where == 8) {
        CN_TRY(cursor_need(reader, cur, run->width));
        const uint8_t *bytes = cursor_ptr(cur);
        for (uint32_t i = 0; i < 8; i++) {
            uint64_t bit = (uint64_t)i * run->width;
            uint64_t word = 0;
            for (uint32_t byte_i = 0; byte_i < (run->width + 15) / 8 && bit / 8 + byte_i < run->width; byte_i++)
                word |= (uint64_t)bytes[bit / 8 + byte_i] << (8 * byte_i);
            run->group[i] = run->width == 0 ? 0 : (uint32_t)((word >> (bit % 8)) & ((1ull << run->width) - 1));
        }
        cursor_skip(cur, run->width);
        run->where = 0;
    }
    *out = run->packed ? run->group[run->where++] : run->value;
    run->left--;
    return CN_OK;
}

/* Definition or repetition levels: hybrid runs, or the deprecated BIT_PACKED, most significant bit first. */
struct levels {
    struct cursor cur;
    struct hybrid run;
    uint32_t width;
    uint32_t bits_left;
    uint8_t byte;
    bool msb_packed;
};

/* The levels of a v1 page start at *values_off, which moves past them. */
static cn_status levels_open(struct io_reader_state *reader, struct levels *levels, const struct pq_page *page,
                             uint32_t max, bool repetition, uint64_t *values_off)
{
    levels->width = width_of(max);
    levels->bits_left = 0;
    levels->msb_packed = false;
    uint8_t *buf = pq_win(reader, PQ_WIN_WORK + (repetition ? PQ_WORK_REPS : PQ_WORK_LEVELS));
    uint32_t encoding = repetition ? page->rep_encoding : page->def_encoding;
    if (page->v2 && repetition) {
        cursor_init(&levels->cur, &page->levels, buf, PQ_LEVELS_BYTES, page->rep_off, page->rep_off + page->rep_len);
    } else if (page->v2) {
        cursor_init(&levels->cur, &page->levels, buf, PQ_LEVELS_BYTES, page->levels_off,
                    page->levels_off + page->def_len);
    } else if (encoding == ENC_RLE) {
        uint64_t where = *values_off;
        cursor_init(&levels->cur, &page->values, buf, PQ_LEVELS_BYTES, where, page->values_end);
        CN_TRY(cursor_need(reader, &levels->cur, 4));
        uint64_t len = base_le_n(cursor_ptr(&levels->cur), 4);
        cursor_skip(&levels->cur, 4);
        if (len > page->values_end - where - 4) return corrupt(reader, where, "Parquet levels past their page");
        levels->cur.end = where + 4 + len;
        *values_off = levels->cur.end;
    } else if (encoding == ENC_BIT_PACKED) {
        uint64_t len = ((uint64_t)page->num_values * levels->width + 7) / 8;
        if (len > page->values_end - *values_off) return corrupt(reader, *values_off, "Parquet levels past their page");
        cursor_init(&levels->cur, &page->values, buf, PQ_LEVELS_BYTES, *values_off, *values_off + len);
        *values_off += len;
        levels->msb_packed = true;
    } else {
        (void)io_source_error(reader, CN_ERR_UNSUPPORTED, page->offset, "Parquet level encoding not RLE");
        return CN_ERR_UNSUPPORTED;
    }
    levels->run = (struct hybrid){.cur = &levels->cur, .width = levels->width};
    return CN_OK;
}

static cn_status levels_next(struct io_reader_state *reader, struct levels *levels, uint32_t *out)
{
    if (!levels->msb_packed) return hybrid_next(reader, &levels->run, out);
    uint32_t value = 0;
    for (uint32_t i = 0; i < levels->width; i++) {
        if (levels->bits_left == 0) {
            CN_TRY(cursor_byte(reader, &levels->cur, &levels->byte));
            levels->bits_left = 8;
        }
        levels->bits_left--;
        value = value << 1 | ((uint32_t)levels->byte >> levels->bits_left & 1);
    }
    *out = value;
    return CN_OK;
}

/* DELTA_BINARY_PACKED: blocks of miniblocks of bit-packed deltas over a minimum. */
struct delta {
    struct cursor *cur;
    uint64_t per_mini;
    uint64_t minis;
    uint64_t left; /* values still to give */
    uint64_t mini_left;
    uint64_t mini_bytes;
    uint64_t bit_buf;
    int64_t last;
    int64_t min_delta;
    uint32_t mini;
    uint32_t bits;
    uint32_t width;
    bool started;
    uint8_t widths[DELTA_MINIS_MAX];
};

static int64_t zigzag(uint64_t raw)
{
    return (int64_t)(raw >> 1) ^ -(int64_t)(raw & 1);
}

/* The header of a section of at most max values: miniblocks of width 0 let a few bytes claim any count. */
static cn_status delta_open(struct io_reader_state *reader, struct delta *delta, struct cursor *cur, uint32_t max)
{
    *delta = (struct delta){.cur = cur};
    uint64_t block = 0;
    uint64_t first = 0;
    CN_TRY(cursor_uleb(reader, cur, &block));
    CN_TRY(cursor_uleb(reader, cur, &delta->minis));
    CN_TRY(cursor_uleb(reader, cur, &delta->left));
    CN_TRY(cursor_uleb(reader, cur, &first));
    if (block == 0 || block % 128 != 0 || delta->minis == 0 || delta->minis > DELTA_MINIS_MAX || delta->left > max ||
        block % delta->minis != 0 || (block / delta->minis) % 32 != 0)
        return corrupt(reader, cur->pos, "Parquet DELTA_BINARY_PACKED header out of range");
    delta->per_mini = block / delta->minis;
    delta->last = zigzag(first);
    delta->mini = (uint32_t)delta->minis;
    return CN_OK;
}

static cn_status delta_bits(struct io_reader_state *reader, struct delta *delta, uint64_t *out)
{
    uint64_t value = 0;
    for (uint32_t got = 0; got < delta->width;) {
        if (delta->bits == 0) {
            uint8_t byte = 0;
            CN_TRY(cursor_byte(reader, delta->cur, &byte));
            delta->mini_bytes--;
            delta->bit_buf = byte;
            delta->bits = 8;
        }
        uint32_t take = delta->width - got < delta->bits ? delta->width - got : delta->bits;
        value |= (delta->bit_buf & ((1ull << take) - 1)) << got;
        delta->bit_buf >>= take;
        delta->bits -= take;
        got += take;
    }
    *out = value;
    return CN_OK;
}

static cn_status delta_next(struct io_reader_state *reader, struct delta *delta, int64_t *out)
{
    if (delta->left == 0) return corrupt(reader, delta->cur->pos, "Parquet DELTA_BINARY_PACKED has too few values");
    delta->left--;
    if (!delta->started) {
        delta->started = true;
        *out = delta->last;
        return CN_OK;
    }
    if (delta->mini_left == 0) {
        // The previous miniblock's unread bytes are padding.
        for (; delta->mini_bytes > 0; delta->mini_bytes--) {
            uint8_t byte = 0;
            CN_TRY(cursor_byte(reader, delta->cur, &byte));
        }
        if (delta->mini + 1 >= delta->minis) {
            uint64_t raw = 0;
            CN_TRY(cursor_uleb(reader, delta->cur, &raw));
            delta->min_delta = zigzag(raw);
            CN_TRY(cursor_need(reader, delta->cur, (uint32_t)delta->minis));
            memcpy(delta->widths, cursor_ptr(delta->cur), delta->minis);
            cursor_skip(delta->cur, (uint32_t)delta->minis);
            delta->mini = 0;
        } else {
            delta->mini++;
        }
        delta->width = delta->widths[delta->mini];
        if (delta->width > 64) return corrupt(reader, delta->cur->pos, "Parquet miniblock wider than 64 bits");
        delta->mini_left = delta->per_mini;
        delta->mini_bytes = delta->per_mini * delta->width / 8;
        delta->bits = 0;
    }
    uint64_t bits = 0;
    CN_TRY(delta_bits(reader, delta, &bits));
    delta->mini_left--;
    delta->last = (int64_t)((uint64_t)delta->last + bits + (uint64_t)delta->min_delta);
    *out = delta->last;
    return CN_OK;
}

/* Reads every value, then the padding of the last miniblock, so that the cursor ends where the section does. */
static cn_status delta_finish(struct io_reader_state *reader, struct delta *delta)
{
    int64_t value = 0;
    while (delta->left > 0) CN_TRY(delta_next(reader, delta, &value));
    for (; delta->mini_bytes > 0; delta->mini_bytes--) {
        uint8_t byte = 0;
        CN_TRY(cursor_byte(reader, delta->cur, &byte));
    }
    return CN_OK;
}

static cn_status delta_length(struct io_reader_state *reader, struct delta *delta, uint64_t *out)
{
    int64_t value = 0;
    CN_TRY(delta_next(reader, delta, &value));
    if (value < 0 || value > UINT32_MAX) return corrupt(reader, delta->cur->pos, "Parquet length out of range");
    *out = (uint64_t)value;
    return CN_OK;
}

/* One page's decoding state. */
struct decoder {
    struct io_reader_state *reader;
    const struct pq_leaf *leaf;
    const struct pq_page *page;
    const struct pq_dict *dict;
    struct pq_sink *sink;
    struct cursor values;
    struct cursor data;    /* the bytes after the lengths of a DELTA_LENGTH or DELTA_BYTE_ARRAY page */
    struct cursor lengths; /* a DELTA_BYTE_ARRAY page's suffix lengths */
    struct hybrid run;
    struct delta delta;  /* integers, lengths or prefix lengths */
    struct delta suffix; /* DELTA_BYTE_ARRAY suffix lengths */
    uint64_t split_n;    /* BYTE_STREAM_SPLIT: values in the page, streams from split_off */
    uint64_t split_off;
    uint64_t split_i;
    uint64_t prev_len; /* DELTA_BYTE_ARRAY: the previous value */
    uint64_t prev_off; /* in the sink when it did not fit the window */
    uint32_t split_have;
    uint32_t split_at;
    uint32_t width; /* fixed values */
    uint8_t utf8[4];
    uint8_t utf8_len;
    uint8_t bool_byte;
    uint8_t bool_bits;
    bool prev_in_sink;
};

static uint8_t *work(struct decoder *dec, uint32_t off)
{
    return pq_win(dec->reader, PQ_WIN_WORK + off);
}

static cn_status sink_put(struct pq_sink *sink, const void *bytes, uint64_t n)
{
    sink->length += n;
    if (sink->count_only || n == 0) return CN_OK;
    return tmp_stream_append(sink->stream, (cn_slice){bytes, n});
}

static cn_status sink_record(struct decoder *dec, uint8_t tag, const void *body, uint32_t len)
{
    uint8_t head[PQ_RECORD_HEAD] = {tag, (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24)};
    if (dec->sink->count_only) {
        // The first pass over a dictionary writes each record's offset in place of the record.
        uint64_t off = dec->sink->length;
        CN_TRY(tmp_stream_append(dec->sink->stream, (cn_slice){(const uint8_t *)&off, sizeof(off)}));
    }
    CN_TRY(sink_put(dec->sink, head, sizeof(head)));
    return sink_put(dec->sink, body, len);
}

static cn_status put_i64(struct decoder *dec, uint8_t tag, int64_t value)
{
    uint8_t body[8];
    base_put_le64(body, (uint64_t)value);
    return sink_record(dec, tag, body, 8);
}

static cn_status put_float(struct decoder *dec, double value)
{
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    return put_i64(dec, FMT_TAG_FLOAT, (int64_t)bits);
}

uint32_t io_decimal_limbs(uint32_t *words, uint32_t n, uint32_t *limbs, uint32_t cap)
{
    uint32_t count = 0;
    uint32_t first = 0;
    while (first < n && words[first] == 0) first++;
    while (first < n) {
        uint64_t rest = 0;
        for (uint32_t i = first; i < n; i++) {
            uint64_t cur = rest << 32 | words[i];
            words[i] = (uint32_t)(cur / 1000000000u);
            rest = cur % 1000000000u;
        }
        if (count == cap) return UINT32_MAX;
        limbs[count++] = (uint32_t)rest;
        while (first < n && words[first] == 0) first++;
    }
    return count;
}

/* A decimal from its magnitude in 32-bit words, most significant first; words is consumed. */
static cn_status put_decimal(struct decoder *dec, bool negative, uint32_t *words, uint32_t n, int32_t scale)
{
    uint32_t limbs[256];
    const uint32_t count = io_decimal_limbs(words, n, limbs, sizeof limbs / sizeof limbs[0]);
    if (count == UINT32_MAX)
        return io_source_error(dec->reader, CN_ERR_IMPORT_LIMIT, dec->values.pos, "Parquet decimal too wide");
    uint8_t fixed[9] = {negative && count != 0};
    base_put_le_n(fixed + 1, (uint64_t)(int64_t)scale, 8);
    uint8_t head_bytes[24];
    base_wcursor head_cur = {head_bytes, head_bytes + sizeof(head_bytes)};
    struct fmt_value_head head = {.fixed = {fixed, sizeof(fixed)}, .count = count, .tag = FMT_TAG_DECIMAL};
    bool encoded = fmt_value_head_encode(&head, &head_cur);
    CN_ASSERT(encoded);
    uint8_t *body = work(dec, PQ_WORK_SMALL);
    uint32_t len = (uint32_t)(head_cur.p - head_bytes) - 1;
    memcpy(body, head_bytes + 1, len);
    for (uint32_t i = 0; i < count; i++, len += 4) base_put_le_n(body + len, limbs[i], 4);
    return sink_record(dec, FMT_TAG_DECIMAL, body, len);
}

static cn_status put_decimal_i64(struct decoder *dec, int64_t value, bool is_unsigned)
{
    bool negative = !is_unsigned && value < 0;
    uint64_t magnitude = negative ? 0 - (uint64_t)value : (uint64_t)value;
    uint32_t words[2] = {(uint32_t)(magnitude >> 32), (uint32_t)magnitude};
    return put_decimal(dec, negative, words, 2, is_unsigned ? 0 : dec->leaf->scale);
}

static cn_status put_time(struct decoder *dec, int64_t nanos)
{
    if (nanos < 0 || nanos >= VAL_DAY_NANOS)
        return corrupt(dec->reader, dec->values.pos, "Parquet time outside the day");
    if (dec->leaf->tag == FMT_TAG_LOCAL_TIME) return put_i64(dec, FMT_TAG_LOCAL_TIME, nanos);
    uint8_t body[12] = {0};
    base_put_le_n(body, (uint64_t)nanos, 8);
    return sink_record(dec, FMT_TAG_TIME, body, sizeof(body));
}

static cn_status put_instant(struct decoder *dec, uint8_t tag, int64_t seconds, uint32_t nanos)
{
    uint8_t body[18] = {0};
    base_put_le_n(body, (uint64_t)seconds, 8);
    base_put_le_n(body + 8, nanos, 4);
    return sink_record(dec, tag, body, tag == FMT_TAG_DATETIME ? 18 : 12);
}

static cn_status put_int(struct decoder *dec, int64_t value, bool is_int32)
{
    const struct pq_leaf *leaf = dec->leaf;
    static const int64_t per_second[] = {1000, 1000000, 1000000000};
    switch (leaf->kind) {
    case PQ_K_NULL: return sink_record(dec, FMT_TAG_NULL, nullptr, 0);
    case PQ_K_INT:
        if (!leaf->is_signed && is_int32) return put_i64(dec, FMT_TAG_INTEGER, (int64_t)(uint32_t)value);
        if (!leaf->is_signed && value < 0) return put_decimal_i64(dec, value, true);
        return put_i64(dec, FMT_TAG_INTEGER, value);
    case PQ_K_DATE: return put_i64(dec, FMT_TAG_DATE, value);
    case PQ_K_TIME:
        // Checked before scaling, which could wrap.
        if (value < 0 || value >= VAL_DAY_NANOS / (1000000000 / per_second[leaf->unit]))
            return corrupt(dec->reader, dec->values.pos, "Parquet time outside the day");
        return put_time(dec, value * (1000000000 / per_second[leaf->unit]));
    case PQ_K_TIMESTAMP: {
        int64_t per = per_second[leaf->unit];
        return put_instant(dec, leaf->tag, base_floor_div(value, per),
                           (uint32_t)(base_floor_mod(value, per) * (1000000000 / per)));
    }
    case PQ_K_DECIMAL: return put_decimal_i64(dec, value, false);
    default: return put_i64(dec, FMT_TAG_INTEGER, value);
    }
}

static double half_to_double(uint16_t half)
{
    int32_t exponent = half >> 10 & 0x1F;
    double mantissa = half & 0x3FF;
    double value = exponent == 0    ? mantissa / 1024.0 / 16384.0
                   : exponent == 31 ? (mantissa == 0 ? __builtin_inf() : __builtin_nan(""))
                                    : (1.0 + mantissa / 1024.0) * __builtin_ldexp(1.0, exponent - 15);
    return (half & 0x8000) != 0 ? -value : value;
}

/* A fixed or byte-array value of a converted kind, whole in bytes. */
static cn_status put_small(struct decoder *dec, const uint8_t *bytes, uint32_t len)
{
    const struct pq_leaf *leaf = dec->leaf;
    switch (leaf->kind) {
    case PQ_K_NULL: return sink_record(dec, FMT_TAG_NULL, nullptr, 0);
    case PQ_K_UUID: return sink_record(dec, FMT_TAG_UUID, bytes, len);
    case PQ_K_FLOAT16: return put_float(dec, half_to_double((uint16_t)base_le_n(bytes, 2)));
    case PQ_K_INTERVAL: {
        uint8_t body[28] = {0};
        uint32_t millis = (uint32_t)base_le_n(bytes + 8, 4);
        base_put_le_n(body, base_le_n(bytes, 4), 8);
        base_put_le_n(body + 8, base_le_n(bytes + 4, 4), 8);
        base_put_le_n(body + 16, millis / 1000, 8);
        base_put_le_n(body + 24, (uint64_t)(millis % 1000) * 1000000u, 4);
        return sink_record(dec, FMT_TAG_DURATION, body, sizeof(body));
    }
    case PQ_K_DECIMAL: {
        if (len > DECIMAL_BYTES_MAX)
            return io_source_error(dec->reader, CN_ERR_IMPORT_LIMIT, dec->values.pos,
                                   "Parquet decimal wider than 900 bytes");
        bool negative = len > 0 && bytes[0] >= 0x80;
        uint32_t words[(DECIMAL_BYTES_MAX + 3) / 4] = {0};
        uint32_t n = (len + 3) / 4;
        // Big-endian two's complement to magnitude words, MSB-first.
        uint32_t carry = 1;
        for (uint32_t i = 0; i < len; i++) {
            uint32_t byte = bytes[len - 1 - i];
            if (negative) {
                byte = (~byte & 0xFF) + carry;
                carry = byte >> 8;
                byte &= 0xFF;
            }
            words[n - 1 - i / 4] |= byte << (8 * (i % 4));
        }
        return put_decimal(dec, negative, words, n, leaf->scale);
    }
    default: return sink_record(dec, FMT_TAG_BYTES, bytes, len);
    }
}

static bool is_text(const struct pq_leaf *leaf)
{
    return leaf->kind == PQ_K_STRING || leaf->kind == PQ_K_BYTES || leaf->kind == PQ_K_PLAIN;
}

/* The content of a string value in pieces, with its UTF-8 checked across them. */
static cn_status text_piece(struct decoder *dec, const uint8_t *bytes, uint32_t n)
{
    if (dec->leaf->kind == PQ_K_STRING) {
        uint32_t where = 0;
        while (dec->utf8_len > 0 && where < n) {
            dec->utf8[dec->utf8_len++] = bytes[where++];
            uint8_t lead = dec->utf8[0];
            uint32_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
            if (dec->utf8_len < need) continue;
            if (base_utf8_check(dec->utf8, need) != need)
                return corrupt(dec->reader, dec->values.pos, "Parquet string is not UTF-8");
            dec->utf8_len = 0;
        }
        if (dec->utf8_len == 0 && where < n) {
            uint32_t good = (uint32_t)base_utf8_check(bytes + where, n - where);
            uint32_t rest = n - where - good;
            uint8_t lead = rest > 0 ? bytes[where + good] : 0;
            uint32_t need = lead >= 0xF0 && lead < 0xF5 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC2 ? 2 : 0;
            bool cut = rest > 0 && rest < need;
            for (uint32_t i = 1; cut && i < rest; i++) cut = (bytes[where + good + i] & 0xC0) == 0x80;
            if (rest > 0 && !cut) return corrupt(dec->reader, dec->values.pos, "Parquet string is not UTF-8");
            memcpy(dec->utf8, bytes + where + good, rest);
            dec->utf8_len = (uint8_t)rest;
        } else if (dec->utf8_len >= 2 && where < n) {
            return corrupt(dec->reader, dec->values.pos, "Parquet string is not UTF-8");
        }
    }
    return sink_put(dec->sink, bytes, n);
}

/* Copies n bytes from a cursor to the sink in pieces, and also to keep when it is not null. */
static cn_status cursor_copy(struct decoder *dec, struct cursor *cur, uint64_t n, uint8_t *keep)
{
    while (n > 0) {
        uint32_t want = n < cur->cap ? (uint32_t)n : cur->cap;
        if (cur->len < want) CN_TRY(cursor_need(dec->reader, cur, cur->len > 0 ? cur->len : want));
        uint32_t take = cur->len < n ? cur->len : (uint32_t)n;
        CN_TRY(text_piece(dec, cursor_ptr(cur), take));
        if (keep != nullptr) {
            memcpy(keep, cursor_ptr(cur), take);
            keep += take;
        }
        cursor_skip(cur, take);
        n -= take;
    }
    return CN_OK;
}

/* A byte value: prefix bytes of the previous value, then suffix bytes from cur. */
static cn_status put_bytes(struct decoder *dec, uint64_t prefix, struct cursor *cur, uint64_t suffix)
{
    bool keep = dec->page->encoding == ENC_DELTA_BYTE_ARRAY;
    uint64_t total = prefix + suffix;
    if (prefix > dec->prev_len) return corrupt(dec->reader, cur->pos, "Parquet prefix longer than the previous value");
    if (total > UINT32_MAX) return corrupt(dec->reader, cur->pos, "Parquet value longer than 4 GiB");
    uint8_t *prev = work(dec, PQ_WORK_PREV);
    if (!is_text(dec->leaf)) {
        if (total > PQ_SMALL_BYTES)
            return io_source_error(dec->reader, CN_ERR_IMPORT_LIMIT, cur->pos, "Parquet fixed value above 1,024 bytes");
        uint8_t *small = work(dec, PQ_WORK_SMALL);
        memcpy(small, prev, prefix);
        for (uint64_t done = 0; done < suffix;) {
            uint32_t take = suffix - done < cur->cap ? (uint32_t)(suffix - done) : cur->cap;
            CN_TRY(cursor_need(dec->reader, cur, take));
            memcpy(small + prefix + done, cursor_ptr(cur), take);
            cursor_skip(cur, take);
            done += take;
        }
        if (keep) memcpy(prev, small, total);
        dec->prev_len = total;
        // The decimal conversion writes its body in the small area.
        uint8_t copy[PQ_SMALL_BYTES];
        memcpy(copy, small, total);
        return put_small(dec, copy, (uint32_t)total);
    }
    uint8_t tag = dec->leaf->kind == PQ_K_STRING ? FMT_TAG_STRING : FMT_TAG_BYTES;
    if (dec->sink->count_only) {
        uint64_t off = dec->sink->length;
        CN_TRY(tmp_stream_append(dec->sink->stream, (cn_slice){(const uint8_t *)&off, sizeof(off)}));
    }
    uint8_t head[PQ_RECORD_HEAD] = {tag, (uint8_t)total, (uint8_t)(total >> 8), (uint8_t)(total >> 16),
                                    (uint8_t)(total >> 24)};
    CN_TRY(sink_put(dec->sink, head, sizeof(head)));
    uint64_t content = dec->sink->length;
    dec->utf8_len = 0;
    if (prefix > 0 && !dec->prev_in_sink) {
        CN_TRY(text_piece(dec, prev, (uint32_t)prefix));
    } else if (prefix > 0) {
        // The previous value is already written in the sink, so it is copied out through the small area.
        uint8_t *small = work(dec, PQ_WORK_SMALL);
        for (uint64_t done = 0; done < prefix;) {
            uint32_t got = 0;
            uint32_t want = prefix - done < PQ_SMALL_BYTES ? (uint32_t)(prefix - done) : PQ_SMALL_BYTES;
            CN_TRY(tmp_stream_read_at(dec->sink->stream, dec->prev_off + done, small, want, &got));
            if (got == 0) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(text_piece(dec, small, got));
            if (keep && total <= PREV_BYTES) memcpy(prev + done, small, got);
            done += got;
        }
    }
    bool fits = keep && total <= PREV_BYTES;
    CN_TRY(cursor_copy(dec, cur, suffix, fits ? prev + prefix : nullptr));
    if (dec->utf8_len > 0) return corrupt(dec->reader, cur->pos, "Parquet string is not UTF-8");
    if (keep) {
        dec->prev_len = total;
        dec->prev_in_sink = !fits;
        dec->prev_off = content;
    }
    return CN_OK;
}

/* Exactly n bytes at pos of the dictionary, which may sit across two slabs. */
static cn_status dict_read(const struct pq_dict *dict, uint64_t pos, uint8_t *dst, uint32_t n)
{
    for (uint32_t got = 0, done = 0; done < n; done += got) {
        CN_TRY(io_cache_read(dict->cache, dict->stream, pos + done, dst + done, n - done, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
    }
    return CN_OK;
}

/* A dictionary entry copied record for record. */
static cn_status put_from_dict(struct decoder *dec, uint32_t index)
{
    const struct pq_dict *dict = dec->dict;
    if (dict == nullptr || dict->stream == nullptr)
        return corrupt(dec->reader, dec->page->offset, "Parquet dictionary page missing");
    if (index >= dict->n) return corrupt(dec->reader, dec->values.pos, "Parquet dictionary index past its end");
    uint8_t *small = work(dec, PQ_WORK_SMALL);
    uint64_t where = dict->n * 8 + index * dict->stride;
    uint32_t got = 0;
    uint64_t left = dict->stride;
    if (left == 0) {
        CN_TRY(dict_read(dict, (uint64_t)index * 8, small, 8));
        where += base_le_n(small, 8);
        CN_TRY(dict_read(dict, where, small, PQ_RECORD_HEAD));
        left = PQ_RECORD_HEAD + base_le_n(small + 1, 4);
    }
    while (left > 0) {
        uint32_t want = left < PQ_SMALL_BYTES ? (uint32_t)left : PQ_SMALL_BYTES;
        CN_TRY(io_cache_read(dict->cache, dict->stream, where, small, want, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(sink_put(dec->sink, small, got));
        where += got;
        left -= got;
    }
    return CN_OK;
}

/* A fixed-width little-endian value from the page, or from the BYTE_STREAM_SPLIT streams. */
static cn_status fixed_value(struct decoder *dec, const uint8_t **out)
{
    uint32_t width = dec->width;
    if (dec->page->encoding != ENC_BYTE_STREAM_SPLIT) {
        CN_TRY(cursor_need(dec->reader, &dec->values, width));
        *out = cursor_ptr(&dec->values);
        cursor_skip(&dec->values, width);
        return CN_OK;
    }
    uint8_t *split = work(dec, PQ_WORK_SPLIT);
    uint32_t batch = PQ_SPLIT_BYTES / width / 2;
    if (dec->split_at == dec->split_have) {
        uint64_t left = dec->split_n - dec->split_i;
        dec->split_have = left < batch ? (uint32_t)left : batch;
        for (uint32_t k = 0; k < width; k++) {
            for (uint32_t done = 0, got = 0; done < dec->split_have; done += got) {
                CN_TRY(pq_read_at(&dec->page->values, dec->split_off + k * dec->split_n + dec->split_i + done,
                                  split + (size_t)k * batch + done, dec->split_have - done, &got));
                if (got == 0) return corrupt(dec->reader, dec->page->values_off, "Parquet page ends inside a value");
            }
        }
        dec->split_i += dec->split_have;
        dec->split_at = 0;
    }
    uint8_t *value = split + PQ_SPLIT_BYTES / 2;
    for (uint32_t k = 0; k < width; k++) value[k] = split[k * batch + dec->split_at];
    dec->split_at++;
    *out = value;
    return CN_OK;
}

static cn_status put_fixed(struct decoder *dec, const uint8_t *bytes)
{
    switch (dec->leaf->physical) {
    case PQ_INT32: return put_int(dec, (int32_t)(uint32_t)base_le_n(bytes, 4), true);
    case PQ_INT64: return put_int(dec, (int64_t)base_le_n(bytes, 8), false);
    case PQ_FLOAT: {
        uint32_t bits = (uint32_t)base_le_n(bytes, 4);
        float value = 0;
        memcpy(&value, &bits, sizeof(value));
        return dec->leaf->kind == PQ_K_NULL ? sink_record(dec, FMT_TAG_NULL, nullptr, 0) : put_float(dec, value);
    }
    case PQ_DOUBLE: {
        uint64_t bits = base_le_n(bytes, 8);
        double value = 0;
        memcpy(&value, &bits, sizeof(value));
        return dec->leaf->kind == PQ_K_NULL ? sink_record(dec, FMT_TAG_NULL, nullptr, 0) : put_float(dec, value);
    }
    case PQ_INT96: {
        int64_t nanos = (int64_t)base_le_n(bytes, 8);
        int64_t days = (int64_t)base_le_n(bytes + 8, 4) - 2440588;
        if (nanos < 0 || nanos >= VAL_DAY_NANOS)
            return corrupt(dec->reader, dec->values.pos, "Parquet INT96 time outside the day");
        return put_instant(dec, FMT_TAG_LOCAL_DATETIME, days * 86400 + nanos / 1000000000,
                           (uint32_t)(nanos % 1000000000));
    }
    default: {
        uint8_t copy[PQ_SMALL_BYTES];
        memcpy(copy, bytes, dec->width);
        if (is_text(dec->leaf)) {
            uint8_t tag = dec->leaf->kind == PQ_K_STRING ? FMT_TAG_STRING : FMT_TAG_BYTES;
            return sink_record(dec, tag, copy, dec->width);
        }
        return put_small(dec, copy, dec->width);
    }
    }
}

static cn_status put_bool(struct decoder *dec, bool value)
{
    if (dec->leaf->kind == PQ_K_NULL) return sink_record(dec, FMT_TAG_NULL, nullptr, 0);
    return sink_record(dec, value ? FMT_TAG_TRUE : FMT_TAG_FALSE, nullptr, 0);
}

/* The next present value of the page. */
static cn_status next_value(struct decoder *dec)
{
    const struct pq_leaf *leaf = dec->leaf;
    // A dictionary page holds plain values, whichever of its two names it carries.
    uint32_t encoding = dec->page->dictionary ? ENC_PLAIN : dec->page->encoding;
    struct io_reader_state *reader = dec->reader;
    if (encoding == ENC_PLAIN_DICTIONARY || encoding == ENC_RLE_DICTIONARY) {
        uint32_t index = 0;
        CN_TRY(hybrid_next(reader, &dec->run, &index));
        return put_from_dict(dec, index);
    }
    if (leaf->physical == PQ_BOOLEAN) {
        if (encoding == ENC_RLE) {
            uint32_t bit = 0;
            CN_TRY(hybrid_next(reader, &dec->run, &bit));
            return put_bool(dec, bit != 0);
        }
        if (dec->bool_bits == 0) {
            CN_TRY(cursor_byte(reader, &dec->values, &dec->bool_byte));
            dec->bool_bits = 8;
        }
        bool bit = (dec->bool_byte & 1) != 0;
        dec->bool_byte >>= 1;
        dec->bool_bits--;
        return put_bool(dec, bit);
    }
    if (encoding == ENC_DELTA_BINARY_PACKED) {
        int64_t value = 0;
        CN_TRY(delta_next(reader, &dec->delta, &value));
        return put_int(dec, leaf->physical == PQ_INT32 ? (int32_t)value : value, leaf->physical == PQ_INT32);
    }
    if (encoding == ENC_DELTA_LENGTH_BYTE_ARRAY) {
        uint64_t len = 0;
        CN_TRY(delta_length(reader, &dec->delta, &len));
        return put_bytes(dec, 0, &dec->data, len);
    }
    if (encoding == ENC_DELTA_BYTE_ARRAY) {
        uint64_t prefix = 0;
        uint64_t suffix = 0;
        CN_TRY(delta_length(reader, &dec->delta, &prefix));
        CN_TRY(delta_length(reader, &dec->suffix, &suffix));
        if (leaf->physical == PQ_FIXED && prefix + suffix != (uint64_t)leaf->type_length)
            return corrupt(reader, dec->data.pos, "Parquet fixed value of another length");
        return put_bytes(dec, prefix, &dec->data, suffix);
    }
    if (leaf->physical == PQ_BYTE_ARRAY) {
        CN_TRY(cursor_need(reader, &dec->values, 4));
        uint64_t len = base_le_n(cursor_ptr(&dec->values), 4);
        cursor_skip(&dec->values, 4);
        return put_bytes(dec, 0, &dec->values, len);
    }
    const uint8_t *bytes = nullptr;
    CN_TRY(fixed_value(dec, &bytes));
    return put_fixed(dec, bytes);
}

static uint32_t fixed_width(const struct pq_leaf *leaf)
{
    static const uint32_t widths[] = {0, 4, 8, 12, 4, 8, 0, 0};
    return leaf->physical == PQ_FIXED ? (uint32_t)leaf->type_length : widths[leaf->physical];
}

/* Checks that the page's encoding fits its column, and sets the cursors where each section starts. */
static cn_status open_values(struct decoder *dec, uint64_t values_off, uint64_t present)
{
    struct io_reader_state *reader = dec->reader;
    const struct pq_page *page = dec->page;
    const struct pq_leaf *leaf = dec->leaf;
    uint32_t encoding = page->encoding;
    uint8_t physical = leaf->physical;
    cursor_init(&dec->values, &page->values, work(dec, PQ_WORK_VALUES), PQ_VALUES_BYTES, values_off, page->values_end);
    bool bytes = physical == PQ_BYTE_ARRAY || physical == PQ_FIXED;
    bool fits = encoding == ENC_PLAIN ||
                (!page->dictionary && (encoding == ENC_PLAIN_DICTIONARY || encoding == ENC_RLE_DICTIONARY));
    if (page->dictionary)
        fits = encoding == ENC_PLAIN || encoding == ENC_PLAIN_DICTIONARY;
    else if (encoding == ENC_RLE)
        fits = physical == PQ_BOOLEAN;
    else if (encoding == ENC_DELTA_BINARY_PACKED)
        fits = physical == PQ_INT32 || physical == PQ_INT64;
    else if (encoding == ENC_DELTA_LENGTH_BYTE_ARRAY)
        fits = physical == PQ_BYTE_ARRAY;
    else if (encoding == ENC_DELTA_BYTE_ARRAY)
        fits = bytes;
    else if (encoding == ENC_BYTE_STREAM_SPLIT)
        fits = physical != PQ_BOOLEAN && physical != PQ_BYTE_ARRAY;
    if (!fits) {
        (void)io_source_error(reader, CN_ERR_UNSUPPORTED, page->offset, "Parquet encoding not valid here");
        return CN_ERR_UNSUPPORTED;
    }
    if (page->dictionary) return CN_OK;
    if (values_off == page->values_end && encoding != ENC_BYTE_STREAM_SPLIT) {
        // Nulls only, for which some writers leave out the section's header too.
        dec->run = (struct hybrid){.cur = &dec->values};
        dec->delta = (struct delta){.cur = &dec->values};
        return CN_OK;
    }
    if (encoding == ENC_PLAIN_DICTIONARY || encoding == ENC_RLE_DICTIONARY) {
        uint8_t width = 0;
        CN_TRY(cursor_byte(reader, &dec->values, &width));
        if (width > 32) return corrupt(reader, values_off, "Parquet dictionary index wider than 32 bits");
        dec->run = (struct hybrid){.cur = &dec->values, .width = width};
    } else if (encoding == ENC_RLE) {
        CN_TRY(cursor_need(reader, &dec->values, 4));
        uint64_t len = base_le_n(cursor_ptr(&dec->values), 4);
        cursor_skip(&dec->values, 4);
        if (len > dec->values.end - dec->values.pos) return corrupt(reader, values_off, "Parquet RLE past its page");
        dec->run = (struct hybrid){.cur = &dec->values, .width = 1};
    } else if (encoding == ENC_DELTA_BINARY_PACKED) {
        CN_TRY(delta_open(reader, &dec->delta, &dec->values, page->num_values));
    } else if (encoding == ENC_DELTA_LENGTH_BYTE_ARRAY || encoding == ENC_DELTA_BYTE_ARRAY) {
        // The lengths come first; the data starts where they end, found by reading them through once.
        struct delta scan;
        CN_TRY(delta_open(reader, &scan, &dec->values, page->num_values));
        CN_TRY(delta_finish(reader, &scan));
        uint64_t data_off = dec->values.pos;
        if (encoding == ENC_DELTA_BYTE_ARRAY) {
            cursor_init(&dec->lengths, &page->values, work(dec, PQ_WORK_SPLIT), PQ_SPLIT_BYTES, data_off,
                        page->values_end);
            CN_TRY(delta_open(reader, &scan, &dec->lengths, page->num_values));
            CN_TRY(delta_finish(reader, &scan));
            data_off = dec->lengths.pos;
            cursor_init(&dec->lengths, &page->values, work(dec, PQ_WORK_SPLIT), PQ_SPLIT_BYTES, dec->values.pos,
                        page->values_end);
            CN_TRY(delta_open(reader, &dec->suffix, &dec->lengths, page->num_values));
        }
        cursor_init(&dec->values, &page->values, work(dec, PQ_WORK_VALUES), PQ_VALUES_BYTES, values_off,
                    page->values_end);
        CN_TRY(delta_open(reader, &dec->delta, &dec->values, page->num_values));
        cursor_init(&dec->data, &page->values, work(dec, PQ_WORK_DATA), PQ_DATA_BYTES, data_off, page->values_end);
    } else if (encoding == ENC_BYTE_STREAM_SPLIT) {
        dec->split_n = present;
        dec->split_off = values_off;
        if (dec->width == 0 || dec->width > PQ_SPLIT_BYTES / 4 || present * dec->width > page->values_end - values_off)
            return corrupt(reader, values_off, "Parquet BYTE_STREAM_SPLIT size differs from its page");
    }
    return CN_OK;
}

cn_status pq_decode_page(struct io_reader_state *reader, const struct pq_leaf *leaf, const struct pq_page *page,
                         const struct pq_dict *dict, struct pq_sink *sink)
{
    struct decoder dec = {.reader = reader, .leaf = leaf, .page = page, .dict = dict, .sink = sink};
    dec.width = fixed_width(leaf);
    if (leaf->physical == PQ_FIXED && (dec.width == 0 || dec.width > PQ_SMALL_BYTES))
        return io_source_error(reader, CN_ERR_IMPORT_LIMIT, page->offset,
                               "Parquet FIXED_LEN_BYTE_ARRAY above 1,024 bytes");
    uint64_t values_off = page->values_off;
    struct levels reps;
    struct levels levels;
    bool nested = leaf->nested && !page->dictionary;
    bool has_reps = nested && leaf->max_rep > 0;
    bool has_levels = leaf->max_def > 0 && !page->dictionary;
    uint64_t present = page->num_values;
    if (has_reps) CN_TRY(levels_open(reader, &reps, page, leaf->max_rep, true, &values_off));
    if (has_levels) {
        uint64_t def_off = values_off;
        CN_TRY(levels_open(reader, &levels, page, leaf->max_def, false, &values_off));
        if (page->encoding == ENC_BYTE_STREAM_SPLIT) {
            // The streams' length is the number of present values, so these are counted first.
            present = 0;
            for (uint32_t i = 0; i < page->num_values; i++) {
                uint32_t def = 0;
                CN_TRY(levels_next(reader, &levels, &def));
                present += def == leaf->max_def;
            }
            CN_TRY(levels_open(reader, &levels, page, leaf->max_def, false, &def_off));
        }
    }
    CN_TRY(open_values(&dec, values_off, present));
    for (uint32_t i = 0; i < page->num_values; i++) {
        uint32_t def = leaf->max_def;
        uint32_t repeat = 0;
        if (has_levels) CN_TRY(levels_next(reader, &levels, &def));
        if (has_reps) CN_TRY(levels_next(reader, &reps, &repeat));
        if (def > leaf->max_def) return corrupt(reader, page->offset, "Parquet definition level above its maximum");
        if (repeat > leaf->max_rep) return corrupt(reader, page->offset, "Parquet repetition level above its maximum");
        if (nested) {
            uint8_t head[PQ_LEVELS_HEAD];
            base_put_le_n(head, def, 4);
            base_put_le_n(head + 4, repeat, 4);
            CN_TRY(sink_put(sink, head, sizeof(head)));
        }
        const uint64_t before = sink->length;
        if (def < leaf->max_def)
            CN_TRY(sink_record(&dec, FMT_TAG_NULL, nullptr, 0));
        else
            CN_TRY(next_value(&dec));
        if (sink->count_only) {
            const uint64_t len = sink->length - before;
            if (i == 0)
                sink->stride = len;
            else if (sink->stride != len)
                sink->stride = 0;
        }
    }
    return CN_OK;
}
