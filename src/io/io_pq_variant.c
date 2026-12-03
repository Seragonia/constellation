/* Parquet VARIANT: a cell's metadata and value binaries become one value, objects as maps and arrays as lists, in two
 * walks with an explicit stack. The first checks every element and measures each container in mirrored order, so
 * read backwards its sizes come in the order the second walk, which writes, opens the containers. */
#include "io_parquet.h"
#include "pc.h"

#include <string.h>

enum : uint32_t {
    V_PRIMITIVE = 0,
    V_SHORT_STRING = 1,
    V_OBJECT = 2,
    V_ARRAY = 3,
    V_PRIMITIVE_MAX = 20,
    V_BUF = 512,
    V_ENC_MAX = 40,
};

/* Where the cell's binaries are in the cells stream, and the metadata's dictionary. */
struct vsrc {
    struct io_reader_state *reader;
    uint64_t meta;
    uint64_t meta_len;
    uint64_t value;
    uint64_t value_len;
    uint64_t dict_size;
    uint64_t offsets; /* of the dictionary, in the cells stream */
    uint64_t strings;
    uint64_t strings_len;
    uint64_t row;
    uint32_t meta_off_size;
    uint32_t col;
    bool sorted;
};

/* One element's header, positions relative to the value's start. */
struct elem {
    uint64_t pos;
    uint64_t size;
    uint64_t n;
    uint64_t ids;
    uint64_t offs;
    uint64_t fields;
    uint64_t fields_len;
    uint32_t id_size;
    uint32_t off_size;
    uint8_t basic;
    uint8_t id;
};

/* A container being walked: its next child counts from 0 in the order of the walk. */
struct frame {
    struct elem node;
    uint64_t next;
    uint64_t acc;  /* encoded bytes of the children so far */
    uint64_t used; /* their bytes in the value: more than the container's fields means they share bytes */
    uint64_t key_off;
    uint64_t key_len;
};

struct emit {
    io_piece_fn *piece;
    void *piece_ctx;
    uint32_t len;
};

struct walk {
    struct vsrc *src;
    struct pc_stack stack;
    struct tmp_stream sizes;
    uint64_t n_sizes;
    uint64_t top_acc; /* the outermost container's children, once measured */
    struct emit out;
    bool stack_open;
    bool sizes_open;
};

static uint8_t *area(struct vsrc *src, uint32_t off)
{
    return pq_win(src->reader, PQ_WIN_WORK + PQ_WORK_VARIANT + off);
}

static cn_status bad(struct vsrc *src, cn_status code, uint64_t where, const char *reason)
{
    (void)io_row_error(src->reader, code, src->row, src->col, where, reason, (cn_slice){nullptr, 0});
    return code;
}

static uint64_t le(const uint8_t *bytes, uint32_t n)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < n; i++) value |= (uint64_t)bytes[i] << (8 * i);
    return value;
}

static cn_status cells_exact(struct vsrc *src, uint64_t off, uint8_t *dst, uint32_t len)
{
    for (uint32_t done = 0, got = 0; done < len; done += got) {
        CN_TRY(tmp_stream_read_at(&pq_of(src->reader)->cells.live, off + done, dst + done, len - done, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
    }
    return CN_OK;
}

/* n bytes of the value at pos, which must end by end. */
static cn_status value_read(struct vsrc *src, uint64_t pos, uint32_t n, uint64_t end, uint8_t *dst)
{
    if (pos > end || n > end - pos) return bad(src, CN_ERR_IMPORT_CORRUPT, pos, "VARIANT value ends inside an element");
    return cells_exact(src, src->value + pos, dst, n);
}

static cn_status meta_uint(struct vsrc *src, uint64_t index, uint64_t *out)
{
    uint8_t bytes[4] = {0};
    CN_TRY(cells_exact(src, src->offsets + index * src->meta_off_size, bytes, src->meta_off_size));
    *out = le(bytes, src->meta_off_size);
    return CN_OK;
}

static cn_status meta_open(struct vsrc *src)
{
    uint8_t head[5] = {0};
    if (src->meta_len == 0) return bad(src, CN_ERR_IMPORT_CORRUPT, 0, "VARIANT metadata is empty");
    CN_TRY(cells_exact(src, src->meta, head, 1));
    if ((head[0] & 0x0F) != 1) return bad(src, CN_ERR_UNSUPPORTED, 0, "VARIANT metadata version other than 1");
    src->meta_off_size = (uint32_t)(head[0] >> 6) + 1;
    src->sorted = (head[0] & 0x10) != 0;
    if (src->meta_len < 1 + (uint64_t)src->meta_off_size)
        return bad(src, CN_ERR_IMPORT_CORRUPT, 0, "VARIANT metadata ends in its header");
    CN_TRY(cells_exact(src, src->meta + 1, head + 1, src->meta_off_size));
    src->dict_size = le(head + 1, src->meta_off_size);
    src->offsets = src->meta + 1 + src->meta_off_size;
    uint64_t header = 1 + (src->dict_size + 2) * src->meta_off_size;
    if (src->dict_size > src->meta_len || header > src->meta_len)
        return bad(src, CN_ERR_IMPORT_CORRUPT, 0, "VARIANT metadata ends in its offsets");
    src->strings = src->meta + header;
    src->strings_len = src->meta_len - header;
    uint64_t first = 0;
    uint64_t last = 0;
    CN_TRY(meta_uint(src, 0, &first));
    CN_TRY(meta_uint(src, src->dict_size, &last));
    if (first != 0 || last != src->strings_len)
        return bad(src, CN_ERR_IMPORT_CORRUPT, 0, "VARIANT metadata offsets do not cover its strings");
    return CN_OK;
}

/* The dictionary string id, as an offset in the cells stream and a length. */
static cn_status key_span(struct vsrc *src, uint64_t id, uint64_t where, uint64_t *off, uint64_t *len)
{
    if (id >= src->dict_size) return bad(src, CN_ERR_IMPORT_CORRUPT, where, "VARIANT field id outside its metadata");
    uint64_t begin = 0;
    uint64_t end = 0;
    CN_TRY(meta_uint(src, id, &begin));
    CN_TRY(meta_uint(src, id + 1, &end));
    if (begin > end || end > src->strings_len)
        return bad(src, CN_ERR_IMPORT_CORRUPT, where, "VARIANT metadata offsets out of order");
    *off = src->strings + begin;
    *len = end - begin;
    return CN_OK;
}

/* Bytes [off, off + len) of the cells stream are UTF-8; a sequence cut by a read is read again whole. */
static cn_status utf8_check(struct vsrc *src, uint64_t off, uint64_t len, uint64_t where)
{
    uint8_t *buf = area(src, PQ_VARIANT_COPY);
    for (uint64_t done = 0; done < len;) {
        uint32_t want = len - done < V_BUF ? (uint32_t)(len - done) : V_BUF;
        CN_TRY(cells_exact(src, off + done, buf, want));
        uint32_t good = (uint32_t)base_utf8_check(buf, want);
        if (good == want) {
            done += want;
        } else if (done + want < len && want - good < 4 && good > 0) {
            done += good;
        } else {
            return bad(src, CN_ERR_IMPORT_CORRUPT, where, "VARIANT string is not UTF-8");
        }
    }
    return CN_OK;
}

/* The order of two dictionary strings by unsigned bytes, then length. */
static cn_status key_order(struct vsrc *src, uint64_t a_off, uint64_t a_len, uint64_t b_off, uint64_t b_len, int *order)
{
    uint8_t *left = area(src, PQ_VARIANT_COPY);
    uint8_t *right = left + V_BUF / 2;
    uint64_t common = a_len < b_len ? a_len : b_len;
    for (uint64_t done = 0; done < common;) {
        uint32_t want = common - done < V_BUF / 2 ? (uint32_t)(common - done) : V_BUF / 2;
        CN_TRY(cells_exact(src, a_off + done, left, want));
        CN_TRY(cells_exact(src, b_off + done, right, want));
        int cmp = memcmp(left, right, want);
        if (cmp != 0) {
            *order = cmp;
            return CN_OK;
        }
        done += want;
    }
    *order = a_len < b_len ? -1 : a_len > b_len;
    return CN_OK;
}

static const uint8_t primitive_data[V_PRIMITIVE_MAX + 1] = {0, 0, 0, 1, 2, 4, 8, 8, 5, 9, 17,
                                                            4, 8, 8, 4, 4, 4, 8, 8, 8, 16};

/* The header of the element at pos, which must end by end; its whole size. */
static cn_status elem_read(struct vsrc *src, uint64_t pos, uint64_t end, struct elem *node)
{
    uint8_t head[5] = {0};
    CN_TRY(value_read(src, pos, 1, end, head));
    *node = (struct elem){.pos = pos, .basic = head[0] & 3, .id = (uint8_t)(head[0] >> 2)};
    if (node->basic == V_SHORT_STRING) {
        node->size = 1 + (uint64_t)node->id;
    } else if (node->basic == V_PRIMITIVE) {
        if (node->id > V_PRIMITIVE_MAX) return bad(src, CN_ERR_UNSUPPORTED, pos, "VARIANT primitive type above 20");
        node->size = 1 + (uint64_t)primitive_data[node->id];
        if (node->id == 15 || node->id == 16) {
            CN_TRY(value_read(src, pos + 1, 4, end, head + 1));
            node->size += le(head + 1, 4);
        }
    } else {
        bool large = (node->id >> (node->basic == V_OBJECT ? 4 : 2) & 1) != 0;
        uint32_t count_size = large ? 4 : 1;
        node->off_size = (uint32_t)(node->id & 3) + 1;
        node->id_size = node->basic == V_OBJECT ? (uint32_t)(node->id >> 2 & 3) + 1 : 0;
        CN_TRY(value_read(src, pos + 1, count_size, end, head + 1));
        node->n = le(head + 1, count_size);
        node->ids = pos + 1 + count_size;
        if (node->n > end) return bad(src, CN_ERR_IMPORT_CORRUPT, pos, "VARIANT element count past its value");
        node->offs = node->ids + node->n * node->id_size;
        node->fields = node->offs + (node->n + 1) * node->off_size;
        CN_TRY(value_read(src, node->offs + node->n * node->off_size, node->off_size, end, head + 1));
        node->fields_len = le(head + 1, node->off_size);
        if (node->fields > end) return bad(src, CN_ERR_IMPORT_CORRUPT, pos, "VARIANT value ends inside an element");
        node->size = node->fields - pos + node->fields_len;
    }
    if (node->size > end - pos) return bad(src, CN_ERR_IMPORT_CORRUPT, pos, "VARIANT value ends inside an element");
    return CN_OK;
}

static uint32_t put_le(uint8_t *dst, uint64_t value, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) dst[i] = (uint8_t)(value >> (8 * i));
    return n;
}

static int64_t floor_div(int64_t value, int64_t divisor)
{
    int64_t quotient = value / divisor;
    return quotient - (value % divisor < 0);
}

/* A timestamp of per ticks a second: seconds and nanoseconds of the datetime body. */
static uint32_t put_instant(uint8_t *dst, int64_t ticks, int64_t per)
{
    int64_t seconds = floor_div(ticks, per);
    uint32_t len = put_le(dst, (uint64_t)seconds, 8);
    return len + put_le(dst + len, (uint64_t)((ticks - seconds * per) * (1000000000 / per)), 4);
}

/* A decimal from little-endian two's complement bytes. */
static uint32_t put_decimal(uint8_t *enc, const uint8_t *bytes, uint32_t width, uint8_t scale)
{
    bool negative = (bytes[width - 1] & 0x80) != 0;
    uint32_t words[4] = {0};
    uint32_t n = width / 4;
    uint32_t carry = 1;
    for (uint32_t i = 0; i < width; i++) {
        uint32_t byte = bytes[i];
        if (negative) {
            byte = (~byte & 0xFF) + carry;
            carry = byte >> 8;
            byte &= 0xFF;
        }
        words[n - 1 - i / 4] |= byte << (8 * (i % 4));
    }
    uint32_t limbs[5];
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
        limbs[count++] = (uint32_t)rest;
        while (first < n && words[first] == 0) first++;
    }
    enc[0] = FMT_TAG_DECIMAL;
    enc[1] = negative && count != 0;
    uint32_t len = 2 + put_le(enc + 2, scale, 8);
    enc[len++] = (uint8_t)count;
    for (uint32_t i = 0; i < count; i++) len += put_le(enc + len, limbs[i], 4);
    return len;
}

/* Our decimal (sign, scale, base 10^9 limbs from the lowest) as a Variant decimal of the narrowest width that holds it.
 */
static bool decimal_encode(const uint8_t *body, uint32_t len, uint8_t enc[PQ_VENC_MAX], uint32_t *enc_len)
{
    uint32_t count = len < 10 ? 0 : body[9];
    if (len < 10 || count > 5 || len != 10 + 4 * count || le(body + 1, 8) > 38) return false;
    uint32_t words[4] = {0};
    for (uint32_t i = count; i-- > 0;) {
        uint64_t carry = le(body + 10 + 4 * i, 4);
        for (uint32_t k = 0; k < 4; k++) {
            uint64_t cur = (uint64_t)words[k] * 1000000000u + carry;
            words[k] = (uint32_t)cur;
            carry = cur >> 32;
        }
        if (carry != 0) return false;
    }
    if ((words[3] >> 31) != 0) return false;
    for (uint64_t k = 0, carry = body[0] != 0; body[0] != 0 && k < 4; k++) {
        uint64_t cur = (uint64_t)(uint32_t)~words[k] + carry;
        words[k] = (uint32_t)cur;
        carry = cur >> 32;
    }
    uint32_t width = count <= 1 ? 4 : count == 2 ? 8 : 16;
    enc[0] = (uint8_t)((width == 4 ? 8 : width == 8 ? 9 : 10) << 2);
    enc[1] = body[1];
    for (uint32_t i = 0; i < width; i++) enc[2 + i] = (uint8_t)(words[i / 4] >> (8 * (i % 4)));
    *enc_len = 2 + width;
    return true;
}

bool pq_variant_encode(uint8_t tag, const uint8_t *body, uint32_t len, uint8_t enc[PQ_VENC_MAX], uint32_t *enc_len)
{
    uint32_t n = 1;
    uint8_t id = 0;
    int64_t ticks = 0;
    switch (tag) {
    case FMT_TAG_NULL: break;
    case FMT_TAG_TRUE: id = 1; break;
    case FMT_TAG_FALSE: id = 2; break;
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
        id = tag == FMT_TAG_INTEGER ? 6 : 7;
        memcpy(enc + 1, body, 8);
        n += 8;
        break;
    case FMT_TAG_DATE:
        ticks = (int64_t)le(body, 8);
        if (ticks < INT32_MIN || ticks > INT32_MAX) return false;
        id = 11;
        n += put_le(enc + 1, (uint64_t)ticks, 4);
        break;
    case FMT_TAG_LOCAL_TIME:
        ticks = (int64_t)le(body, 8);
        if (ticks % 1000 != 0) return false;
        id = 17;
        n += put_le(enc + 1, (uint64_t)(ticks / 1000), 8);
        break;
    case FMT_TAG_DATETIME:
    case FMT_TAG_LOCAL_DATETIME: {
        if (tag == FMT_TAG_DATETIME && le(body + 12, 6) != 0) return false;
        int64_t nanos = (int64_t)le(body + 8, 4);
        bool micros = nanos % 1000 == 0;
        if (ckd_mul(&ticks, (int64_t)le(body, 8), micros ? 1000000 : 1000000000) ||
            ckd_add(&ticks, ticks, micros ? nanos / 1000 : nanos))
            return false;
        id = tag == FMT_TAG_DATETIME ? (micros ? 12 : 18) : (micros ? 13 : 19);
        n += put_le(enc + 1, (uint64_t)ticks, 8);
        break;
    }
    case FMT_TAG_UUID:
        id = 20;
        memcpy(enc + 1, body, 16);
        n += 16;
        break;
    case FMT_TAG_DECIMAL: return decimal_encode(body, len, enc, enc_len);
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
        if (tag == FMT_TAG_STRING && len < 64) {
            enc[0] = (uint8_t)(len << 2 | V_SHORT_STRING);
            *enc_len = 1;
            return true;
        }
        id = tag == FMT_TAG_STRING ? 16 : 15;
        n += put_le(enc + 1, len, 4);
        break;
    default: return false;
    }
    enc[0] = (uint8_t)(id << 2);
    *enc_len = n;
    return true;
}

/* A primitive or short string: its encoding into enc, or for text and bytes its head, the content's place in
 * *content and *content_len. */
static cn_status prim_encode(struct vsrc *src, const struct elem *node, uint8_t enc[V_ENC_MAX], uint32_t *len,
                             uint64_t *content, uint64_t *content_len)
{
    *content_len = 0;
    if (node->basic == V_SHORT_STRING || node->id == 15 || node->id == 16) {
        uint64_t head = node->basic == V_SHORT_STRING ? 1 : 5;
        *content = node->pos + head;
        *content_len = node->size - head;
        enc[0] = node->id == 15 && node->basic == V_PRIMITIVE ? FMT_TAG_BYTES : FMT_TAG_STRING;
        base_wcursor cur = {enc + 1, enc + V_ENC_MAX};
        bool fits = base_wr_leb128(&cur, *content_len);
        CN_ASSERT(fits);
        *len = (uint32_t)(cur.p - enc);
        return CN_OK;
    }
    uint8_t data[17] = {0}; // a 16-byte decimal and its scale
    uint32_t width = primitive_data[node->id];
    CN_TRY(value_read(src, node->pos + 1, width, node->pos + node->size, data));
    int64_t i64 = 0;
    uint32_t n = 1;
    switch (node->id) {
    case 0: enc[0] = FMT_TAG_NULL; break;
    case 1: enc[0] = FMT_TAG_TRUE; break;
    case 2: enc[0] = FMT_TAG_FALSE; break;
    case 3:
    case 4:
    case 5:
    case 6:
        i64 = node->id == 3   ? (int8_t)data[0]
              : node->id == 4 ? (int16_t)le(data, 2)
              : node->id == 5 ? (int32_t)le(data, 4)
                              : (int64_t)le(data, 8);
        enc[0] = FMT_TAG_INTEGER;
        n += put_le(enc + 1, (uint64_t)i64, 8);
        break;
    case 7:
        enc[0] = FMT_TAG_FLOAT;
        n += put_le(enc + 1, le(data, 8), 8);
        break;
    case 14: {
        float single = 0;
        uint32_t bits = (uint32_t)le(data, 4);
        memcpy(&single, &bits, sizeof(single));
        double wide = single;
        uint64_t wide_bits = 0;
        memcpy(&wide_bits, &wide, sizeof(wide));
        enc[0] = FMT_TAG_FLOAT;
        n += put_le(enc + 1, wide_bits, 8);
        break;
    }
    case 8:
    case 9:
    case 10:
        if (data[0] > 38) return bad(src, CN_ERR_IMPORT_CORRUPT, node->pos, "VARIANT decimal scale above 38");
        n = put_decimal(enc, data + 1, node->id == 8 ? 4 : node->id == 9 ? 8 : 16, data[0]);
        break;
    case 11:
        enc[0] = FMT_TAG_DATE;
        n += put_le(enc + 1, (uint64_t)(int64_t)(int32_t)le(data, 4), 8);
        break;
    case 12:
    case 18:
        enc[0] = FMT_TAG_DATETIME;
        n += put_instant(enc + 1, (int64_t)le(data, 8), node->id == 12 ? 1000000 : 1000000000);
        n += put_le(enc + n, 0, 6); // offset 0, no zone
        break;
    case 13:
    case 19:
        enc[0] = FMT_TAG_LOCAL_DATETIME;
        n += put_instant(enc + 1, (int64_t)le(data, 8), node->id == 13 ? 1000000 : 1000000000);
        break;
    case 17:
        i64 = (int64_t)le(data, 8);
        if (i64 < 0 || i64 >= VAL_DAY_NANOS / 1000)
            return bad(src, CN_ERR_IMPORT_CORRUPT, node->pos, "VARIANT time outside a day");
        enc[0] = FMT_TAG_LOCAL_TIME;
        n += put_le(enc + 1, (uint64_t)i64 * 1000, 8);
        break;
    default:
        enc[0] = FMT_TAG_UUID;
        memcpy(enc + 1, data, 16);
        n += 16;
    }
    *len = n;
    return CN_OK;
}

static cn_status emit(struct emit *out, struct vsrc *src, const uint8_t *bytes, uint64_t n)
{
    uint8_t *buf = area(src, PQ_VARIANT_OUT);
    while (n > 0) {
        uint32_t take = V_BUF - out->len < n ? V_BUF - out->len : (uint32_t)n;
        memcpy(buf + out->len, bytes, take);
        out->len += take;
        bytes += take;
        n -= take;
        if (out->len == V_BUF) {
            CN_TRY(out->piece(out->piece_ctx, (cn_slice){buf, out->len}));
            out->len = 0;
        }
    }
    return CN_OK;
}

static cn_status emit_flush(struct emit *out, struct vsrc *src)
{
    if (out->len > 0) CN_TRY(out->piece(out->piece_ctx, (cn_slice){area(src, PQ_VARIANT_OUT), out->len}));
    out->len = 0;
    return CN_OK;
}

static cn_status emit_copy(struct emit *out, struct vsrc *src, uint64_t off, uint64_t len)
{
    uint8_t *buf = area(src, PQ_VARIANT_COPY);
    for (uint64_t done = 0; done < len;) {
        uint32_t want = len - done < V_BUF ? (uint32_t)(len - done) : V_BUF;
        CN_TRY(cells_exact(src, off + done, buf, want));
        CN_TRY(emit(out, src, buf, want));
        done += want;
    }
    return CN_OK;
}

static cn_status emit_leb(struct emit *out, struct vsrc *src, uint64_t value)
{
    uint8_t bytes[10];
    base_wcursor cur = {bytes, bytes + sizeof(bytes)};
    bool fits = base_wr_leb128(&cur, value);
    CN_ASSERT(fits);
    return emit(out, src, bytes, (uint64_t)(cur.p - bytes));
}

/* A container's size in the measuring walk; read backwards in the writing walk. */
static cn_status size_next(struct walk *walk, uint64_t *size)
{
    if (walk->n_sizes == 0) return CN_ERR_CORRUPT_TEMP;
    uint8_t bytes[8];
    walk->n_sizes--;
    for (uint32_t done = 0, got = 0; done < 8; done += got) {
        CN_TRY(tmp_stream_read_at(&walk->sizes, walk->n_sizes * 8 + done, bytes + done, 8 - done, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
    }
    *size = le(bytes, 8);
    return CN_OK;
}

/* The encoded size of a container whose children take body bytes. */
static uint64_t container_size(uint64_t n, uint64_t body)
{
    return 1 + base_leb128_size(n) + base_leb128_size(body) + body;
}

/* Child index of container obj: its key (an object's) and its element. */
static cn_status field_at(struct vsrc *src, const struct elem *obj, uint64_t index, uint64_t *key_off,
                          uint64_t *key_len, uint64_t *key_id, struct elem *node)
{
    uint8_t bytes[4];
    CN_TRY(value_read(src, obj->offs + index * obj->off_size, obj->off_size, obj->fields, bytes));
    uint64_t off = le(bytes, obj->off_size);
    if (off >= obj->fields_len)
        return bad(src, CN_ERR_IMPORT_CORRUPT, obj->pos, "VARIANT field offset past its element");
    if (obj->basic == V_OBJECT) {
        CN_TRY(value_read(src, obj->ids + index * obj->id_size, obj->id_size, obj->offs, bytes));
        *key_id = le(bytes, obj->id_size);
        CN_TRY(key_span(src, *key_id, obj->pos, key_off, key_len));
    }
    return elem_read(src, obj->fields + off, obj->fields + obj->fields_len, node);
}

/* The child of parent the walk visits next: for an object its key, checked and counted, or written; then its element.
 */
static cn_status child(struct walk *walk, struct frame *parent, bool measure, struct elem *node)
{
    struct vsrc *src = walk->src;
    uint64_t index = measure ? parent->node.n - 1 - parent->next : parent->next;
    uint64_t key_off = 0;
    uint64_t key_len = 0;
    uint64_t key_id = 0;
    CN_TRY(field_at(src, &parent->node, index, &key_off, &key_len, &key_id, node));
    if (parent->node.basic != V_OBJECT) return CN_OK;
    if (measure) {
        CN_TRY(utf8_check(src, key_off, key_len, parent->node.pos));
        // Walked from the last key, each must sort strictly before the one walked before it.
        int order = -1;
        if (parent->next > 0) CN_TRY(key_order(src, key_off, key_len, parent->key_off, parent->key_len, &order));
        if (order >= 0)
            return bad(src, CN_ERR_IMPORT_CORRUPT, parent->node.pos, "VARIANT object keys repeat or are out of order");
        parent->acc += base_leb128_size(key_len) + key_len;
    } else {
        CN_TRY(emit_leb(&walk->out, src, key_len));
        CN_TRY(emit_copy(&walk->out, src, key_off, key_len));
    }
    parent->key_off = key_off;
    parent->key_len = key_len;
    return CN_OK;
}

/* Every element under the container top: measured (checked, children in reverse, each container's children size to
 * walk->sizes as it ends) or written to walk->out after the container's tag. */
static cn_status walk_tree(struct walk *walk, const struct elem *top, bool measure)
{
    struct vsrc *src = walk->src;
    struct frame parent = {.node = *top};
    if (!measure) {
        uint64_t size = 0;
        CN_TRY(size_next(walk, &size));
        CN_TRY(emit_leb(&walk->out, src, top->n));
        CN_TRY(emit_leb(&walk->out, src, size));
    }
    for (;;) {
        if (parent.next < parent.node.n) {
            struct elem node;
            CN_TRY(child(walk, &parent, measure, &node));
            parent.next++;
            // Each element is its own bytes, so the output stays a bounded multiple of the value.
            parent.used += node.size;
            if (measure && parent.used > parent.node.fields_len)
                return bad(src, CN_ERR_IMPORT_CORRUPT, node.pos, "VARIANT elements share bytes");
            if (node.basic >= V_OBJECT) {
                if (!measure) {
                    uint64_t size = 0;
                    CN_TRY(size_next(walk, &size));
                    uint8_t tag = node.basic == V_OBJECT ? FMT_TAG_MAP : FMT_TAG_LIST;
                    CN_TRY(emit(&walk->out, src, &tag, 1));
                    CN_TRY(emit_leb(&walk->out, src, node.n));
                    CN_TRY(emit_leb(&walk->out, src, size));
                }
                CN_TRY(pc_stack_push(&walk->stack, &parent));
                parent = (struct frame){.node = node};
                continue;
            }
            uint8_t enc[V_ENC_MAX];
            uint32_t len = 0;
            uint64_t content = 0;
            uint64_t content_len = 0;
            CN_TRY(prim_encode(src, &node, enc, &len, &content, &content_len));
            if (measure) {
                if (enc[0] == FMT_TAG_STRING) CN_TRY(utf8_check(src, src->value + content, content_len, node.pos));
                parent.acc += len + content_len;
            } else {
                CN_TRY(emit(&walk->out, src, enc, len));
                CN_TRY(emit_copy(&walk->out, src, src->value + content, content_len));
            }
            continue;
        }
        if (measure) {
            uint8_t bytes[8];
            put_le(bytes, parent.acc, 8);
            CN_TRY(tmp_stream_append(&walk->sizes, (cn_slice){bytes, 8}));
            walk->n_sizes++;
        }
        uint64_t size = container_size(parent.node.n, parent.acc);
        uint64_t acc = parent.acc;
        cn_status status = pc_stack_pop(&walk->stack, &parent);
        if (status == CN_EOF) {
            walk->top_acc = acc;
            return CN_OK;
        }
        CN_TRY(status);
        parent.acc += size;
    }
}

enum job_mode : uint8_t { JOB_TREE, JOB_CONTENT, JOB_RAW };

/* What a large value or an inline one is written from. */
struct job {
    struct walk *walk;
    struct elem top;
    uint64_t content;
    uint64_t content_len;
    uint64_t raw_len;
    uint64_t items; /* a container's bytes after its head */
    uint64_t skip;  /* leading bytes not passed on: a container's head, which a val_builder writes itself */
    io_piece_fn *piece;
    void *piece_ctx;
    uint8_t mode;
};

static cn_status skip_piece(void *ctx, cn_slice piece)
{
    struct job *job = ctx;
    uint64_t drop = job->skip < piece.len ? job->skip : piece.len;
    job->skip -= drop;
    if (drop == piece.len) return CN_OK;
    return job->piece(job->piece_ctx, (cn_slice){piece.ptr + drop, piece.len - drop});
}

static cn_status job_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    struct job *job = ctx;
    struct walk *walk = job->walk;
    struct vsrc *src = walk->src;
    job->piece = piece;
    job->piece_ctx = piece_ctx;
    walk->out = (struct emit){.piece = skip_piece, .piece_ctx = job};
    if (job->mode == JOB_TREE) {
        CN_TRY(walk_tree(walk, &job->top, false));
    } else if (job->mode == JOB_CONTENT) {
        CN_TRY(emit_copy(&walk->out, src, job->content, job->content_len));
    } else {
        // [metadata, value] as two bytes values.
        static const uint8_t bytes_tag = FMT_TAG_BYTES;
        CN_TRY(emit_leb(&walk->out, src, 2));
        CN_TRY(emit_leb(&walk->out, src, job->raw_len));
        CN_TRY(emit(&walk->out, src, &bytes_tag, 1));
        CN_TRY(emit_leb(&walk->out, src, src->meta_len));
        CN_TRY(emit_copy(&walk->out, src, src->meta, src->meta_len));
        CN_TRY(emit(&walk->out, src, &bytes_tag, 1));
        CN_TRY(emit_leb(&walk->out, src, src->value_len));
        CN_TRY(emit_copy(&walk->out, src, src->value, src->value_len));
    }
    return emit_flush(&walk->out, src);
}

struct inline_out {
    uint8_t *buf;
    uint32_t len;
};

static cn_status inline_piece(void *ctx, cn_slice piece)
{
    struct inline_out *out = ctx;
    if (piece.len > FMT_INLINE_VALUE_MAX - out->len) return CN_ERR_INTERNAL;
    memcpy(out->buf + out->len, piece.ptr, piece.len);
    out->len += (uint32_t)piece.len;
    return CN_OK;
}

/* The value job writes, of tag and body_len bytes after it, into column col: inline or as a large value. */
static cn_status job_set(struct io_reader_state *reader, struct exec_batch *out, uint32_t col, struct job *job,
                         uint8_t tag, uint64_t body_len)
{
    bool text = tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES;
    if (text ? body_len > FMT_INLINE_VALUE_MAX : body_len >= FMT_INLINE_VALUE_MAX) {
        job->skip = text ? 0 : body_len - job->items;
        return io_set_long(reader, out, col, tag, job_pieces, job);
    }
    job->skip = 0;
    struct inline_out collected = {.buf = area(job->walk->src, PQ_VARIANT_INLINE)};
    cn_status status = job_pieces(job, inline_piece, &collected);
    job->piece_ctx = nullptr;
    CN_TRY(status);
    val_ref value = {.tag = tag, .u.s = {collected.buf, collected.len}};
    return exec_batch_cell_set(reader->ctx, out, col, &value);
}

static cn_status primitive_set(struct io_reader_state *reader, struct exec_batch *out, uint32_t col, struct job *job)
{
    struct vsrc *src = job->walk->src;
    uint8_t enc[V_ENC_MAX];
    uint32_t len = 0;
    CN_TRY(prim_encode(src, &job->top, enc, &len, &job->content, &job->content_len));
    job->content += src->value;
    if (enc[0] == FMT_TAG_STRING || enc[0] == FMT_TAG_BYTES) {
        if (enc[0] == FMT_TAG_STRING) CN_TRY(utf8_check(src, job->content, job->content_len, job->top.pos));
        job->mode = JOB_CONTENT;
        return job_set(reader, out, col, job, enc[0], job->content_len);
    }
    val_ref value = {.tag = enc[0]};
    if (enc[0] == FMT_TAG_INTEGER) {
        value.u.i = (int64_t)le(enc + 1, 8);
    } else if (enc[0] == FMT_TAG_FLOAT) {
        uint64_t bits = le(enc + 1, 8);
        memcpy(&value.u.f, &bits, sizeof(bits));
    } else if (enc[0] == FMT_TAG_DECIMAL) {
        value.u.s = (cn_slice){enc + 1, len - 1};
    } else if (len > 1) {
        memcpy(value.u.raw, enc + 1, len - 1);
    }
    return exec_batch_cell_set(reader->ctx, out, col, &value);
}

/* The cell's value checked and its top element read; the field walk's stack and sizes for a container. */
static cn_status tree_open(struct walk *walk, struct elem *top)
{
    struct vsrc *src = walk->src;
    CN_TRY(meta_open(src));
    CN_TRY(elem_read(src, 0, src->value_len, top));
    if (top->size != src->value_len)
        return bad(src, CN_ERR_IMPORT_CORRUPT, top->size, "VARIANT value has bytes after its element");
    if (top->basic < V_OBJECT) return CN_OK;
    struct run_ctx *run = &src->reader->ctx->run;
    CN_TRY(pc_stack_open(&walk->stack, run, sizeof(struct frame)));
    walk->stack_open = true;
    CN_TRY(tmp_stream_create(run, TMP_REWINDABLE, &walk->sizes));
    walk->sizes_open = true;
    CN_TRY(walk_tree(walk, top, true));
    return tmp_stream_seal(&walk->sizes);
}

static void tree_close(struct walk *walk)
{
    if (walk->sizes_open) tmp_stream_drop(&walk->sizes);
    if (walk->stack_open) pc_stack_close(&walk->stack);
}

/* The cell's value encoded, tag first: its size, and with piece its bytes. */
static cn_status tree_value(struct io_reader_state *reader, const struct pq_variant *cell, uint64_t *size,
                            io_piece_fn *piece, void *piece_ctx)
{
    struct vsrc src = {.reader = reader,
                       .meta = cell->meta,
                       .meta_len = cell->meta_len,
                       .value = cell->value,
                       .value_len = cell->value_len,
                       .row = cell->row,
                       .col = cell->col};
    struct walk walk = {.src = &src, .out = {.piece = piece, .piece_ctx = piece_ctx}};
    struct elem top;
    cn_status status = tree_open(&walk, &top);
    if (status == CN_OK && top.basic < V_OBJECT) {
        uint8_t enc[V_ENC_MAX];
        uint32_t len = 0;
        uint64_t content = 0;
        uint64_t content_len = 0;
        status = prim_encode(&src, &top, enc, &len, &content, &content_len);
        if (status == CN_OK && enc[0] == FMT_TAG_STRING)
            status = utf8_check(&src, src.value + content, content_len, top.pos);
        *size = len + content_len;
        if (status == CN_OK && piece != nullptr) status = emit(&walk.out, &src, enc, len);
        if (status == CN_OK && piece != nullptr) status = emit_copy(&walk.out, &src, src.value + content, content_len);
    } else if (status == CN_OK) {
        *size = container_size(top.n, walk.top_acc);
        uint8_t tag = top.basic == V_OBJECT ? FMT_TAG_MAP : FMT_TAG_LIST;
        if (piece != nullptr) status = emit(&walk.out, &src, &tag, 1);
        if (status == CN_OK && piece != nullptr) status = walk_tree(&walk, &top, false);
    }
    if (status == CN_OK && piece != nullptr) status = emit_flush(&walk.out, &src);
    tree_close(&walk);
    return status;
}

cn_status pq_variant_size(struct io_reader_state *reader, const struct pq_variant *cell, uint64_t *size)
{
    return tree_value(reader, cell, size, nullptr, nullptr);
}

cn_status pq_variant_write(struct io_reader_state *reader, const struct pq_variant *cell, io_piece_fn *piece,
                           void *piece_ctx)
{
    uint64_t size = 0;
    return tree_value(reader, cell, &size, piece, piece_ctx);
}

/* The object a partially shredded VARIANT keeps in its value: field idx's key and its value as a cell of its own. With
 * idx past the fields, only checks the object and gives its field count in *n. */
cn_status pq_variant_field(struct io_reader_state *reader, const struct pq_variant *cell, uint64_t idx,
                           struct pq_vfield *field)
{
    struct vsrc src = {.reader = reader,
                       .meta = cell->meta,
                       .meta_len = cell->meta_len,
                       .value = cell->value,
                       .value_len = cell->value_len,
                       .row = cell->row,
                       .col = cell->col};
    struct elem top;
    CN_TRY(meta_open(&src));
    CN_TRY(elem_read(&src, 0, src.value_len, &top));
    if (top.size != src.value_len)
        return bad(&src, CN_ERR_IMPORT_CORRUPT, top.size, "VARIANT value has bytes after its element");
    if (top.basic != V_OBJECT)
        return bad(&src, CN_ERR_IMPORT_CORRUPT, 0, "Parquet VARIANT value beside a shredded object is not an object");
    field->n = top.n;
    if (idx >= top.n) return CN_OK;
    struct elem node;
    CN_TRY(field_at(&src, &top, idx, &field->key_off, &field->key_len, &field->id, &node));
    if (idx + 1 < top.n) {
        // The next key must sort after this one; the fields are walked one at a time, so checked here.
        uint64_t next_off = 0;
        uint64_t next_len = 0;
        uint64_t next_id = 0;
        struct elem unused;
        CN_TRY(field_at(&src, &top, idx + 1, &next_off, &next_len, &next_id, &unused));
        int order = 0;
        CN_TRY(key_order(&src, field->key_off, field->key_len, next_off, next_len, &order));
        if (order >= 0)
            return bad(&src, CN_ERR_IMPORT_CORRUPT, top.pos, "VARIANT object keys repeat or are out of order");
    }
    CN_TRY(utf8_check(&src, field->key_off, field->key_len, top.pos));
    field->cell = *cell;
    field->cell.value = cell->value + node.pos;
    field->cell.value_len = node.size;
    return CN_OK;
}

cn_status pq_variant_key(struct io_reader_state *reader, const struct pq_variant *cell, uint64_t id,
                         struct pq_vkey *key)
{
    struct vsrc src = {
        .reader = reader, .meta = cell->meta, .meta_len = cell->meta_len, .row = cell->row, .col = cell->col};
    CN_TRY(meta_open(&src));
    key->dict_size = src.dict_size;
    key->sorted = src.sorted;
    if (id >= src.dict_size) return CN_OK;
    return key_span(&src, id, 0, &key->off, &key->len);
}

cn_status pq_variant_set(struct io_reader_state *reader, struct exec_batch *out, const struct pq_variant *cell)
{
    struct vsrc src = {.reader = reader,
                       .meta = cell->meta,
                       .meta_len = cell->meta_len,
                       .value = cell->value,
                       .value_len = cell->value_len,
                       .row = cell->row,
                       .col = cell->col};
    struct walk walk = {.src = &src};
    struct job job = {.walk = &walk};
    if (cell->raw) {
        job.mode = JOB_RAW;
        job.raw_len =
            2 + base_leb128_size(src.meta_len) + src.meta_len + base_leb128_size(src.value_len) + src.value_len;
        job.items = job.raw_len;
        return job_set(reader, out, cell->col, &job, FMT_TAG_LIST,
                       base_leb128_size(2) + base_leb128_size(job.raw_len) + job.raw_len);
    }
    cn_status status = tree_open(&walk, &job.top);
    if (status == CN_OK && job.top.basic < V_OBJECT) {
        status = primitive_set(reader, out, cell->col, &job);
    } else if (status == CN_OK) {
        job.mode = JOB_TREE;
        job.items = walk.top_acc;
        uint64_t body = base_leb128_size(job.top.n) + base_leb128_size(walk.top_acc) + walk.top_acc;
        status = job_set(reader, out, cell->col, &job, job.top.basic == V_OBJECT ? FMT_TAG_MAP : FMT_TAG_LIST, body);
    }
    tree_close(&walk);
    return status;
}
