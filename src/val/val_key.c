/* Normalized keys: a rank byte per value, then its order-preserving component. */
#include "val_internal.h"

enum : uint8_t { ITEM_MARK = 0x01, END_MARK = 0x00, ESCAPE = 0xFF };

uint8_t val_cypher_rank(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_MAP: return FMT_RANK_MAP;
    case FMT_TAG_NODE: return FMT_RANK_NODE;
    case FMT_TAG_RELATIONSHIP: return FMT_RANK_RELATIONSHIP;
    case FMT_TAG_LIST: return FMT_RANK_LIST;
    case FMT_TAG_PATH: return FMT_RANK_PATH;
    case FMT_TAG_DATETIME: return FMT_RANK_DATETIME;
    case FMT_TAG_LOCAL_DATETIME: return FMT_RANK_LOCAL_DATETIME;
    case FMT_TAG_DATE: return FMT_RANK_DATE;
    case FMT_TAG_TIME: return FMT_RANK_TIME;
    case FMT_TAG_LOCAL_TIME: return FMT_RANK_LOCAL_TIME;
    case FMT_TAG_DURATION: return FMT_RANK_DURATION;
    case FMT_TAG_STRING: return FMT_RANK_STRING;
    case FMT_TAG_FALSE:
    case FMT_TAG_TRUE: return FMT_RANK_BOOLEAN;
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
    case FMT_TAG_DECIMAL: return FMT_RANK_NUMBER;
    case FMT_TAG_NULL: return FMT_RANK_NULL;
    default: return 0;
    }
}

static void put_be(struct val_out *out, uint64_t value, uint32_t size)
{
    uint8_t bytes[8] = {0};
    for (uint32_t i = 0; i < size; i++) bytes[i] = (uint8_t)(value >> (8 * (size - 1 - i)));
    val_out_put(out, bytes, size);
}

/* Signed fields with the sign bit flipped, so memcmp order is numeric order. */
static void put_i64(struct val_out *out, int64_t value)
{
    put_be(out, (uint64_t)value ^ (1ull << 63), 8);
}

static void put_i32(struct val_out *out, int32_t value)
{
    put_be(out, (uint32_t)value ^ (1u << 31), 4);
}

static void put_ids(struct val_out *out, const uint8_t *raw, uint64_t count)
{
    for (uint64_t i = 0; i < count; i++) put_be(out, (uint64_t)val_rd_i64(raw + 8 * i), 8);
}

/* 0x00 inside the text becomes 0x00 0xFF, and 0x00 0x00 ends it, so a prefix sorts first. */
static void put_string(struct val_out *out, cn_slice text)
{
    static const uint8_t escaped_zero[2] = {0x00, ESCAPE};
    static const uint8_t end[2] = {0x00, 0x00};
    uint64_t run = 0;
    for (uint64_t i = 0; i < text.len; i++) {
        if (text.ptr[i] != 0) continue;
        val_out_put(out, text.ptr + run, i - run);
        val_out_put(out, escaped_zero, sizeof escaped_zero);
        run = i + 1;
    }
    val_out_put(out, text.ptr + run, text.len - run);
    val_out_put(out, end, sizeof end);
}

static void put_number(struct val_out *out, const val_ref *value)
{
    struct val_num num;
    bool ok = val_num_from_ref(value, &num);
    CN_ASSERT(ok);
    val_num_key(&num, out);
}

static void put_duration(struct val_out *out, const uint8_t *raw)
{
    struct val_num length;
    val_num_from_duration(raw, &length);
    val_num_key(&length, out);
    put_i64(out, val_rd_i64(raw));
    put_i64(out, val_rd_i64(raw + 8));
    put_i64(out, val_rd_i64(raw + 16));
    put_i32(out, (int32_t)val_rd_u32(raw + 24));
}

/* Times key by their UTC time of day and datetimes by their instant, so other offsets of one instant are equivalent. */
static void put_scalar(struct val_out *out, const val_ref *value)
{
    const uint8_t *raw = value->u.raw;
    val_out_byte(out, val_cypher_rank(value->tag));
    switch (value->tag) {
    case FMT_TAG_FALSE: val_out_byte(out, 0); break;
    case FMT_TAG_TRUE: val_out_byte(out, 1); break;
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
    case FMT_TAG_DECIMAL: put_number(out, value); break;
    case FMT_TAG_STRING: put_string(out, value->u.s); break;
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME: put_i64(out, val_rd_i64(raw)); break;
    case FMT_TAG_TIME: put_i64(out, val_rd_i64(raw) - (int64_t)(int32_t)val_rd_u32(raw + 8) * 1000000000); break;
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
        put_i64(out, val_rd_i64(raw));
        put_be(out, val_rd_u32(raw + 8), 4);
        break;
    case FMT_TAG_DURATION: put_duration(out, raw); break;
    case FMT_TAG_NODE: put_ids(out, raw, 2); break;
    case FMT_TAG_RELATIONSHIP: put_ids(out, raw, 5); break;
    default: break;
    }
}

cn_status val_key(const val_ref *value, uint8_t mode, struct val_sink *key_out)
{
    CN_ASSERT(mode == VAL_CMP_CYPHER);
    // shortcut: a large value is keyed through val_reader, which comes with lob; until then it is refused.
    if (value->tag == FMT_TAG_LOB_REF) return CN_ERR_UNSUPPORTED;
    struct val_out out = {.sink = key_out};
    struct val_walk walk;
    struct val_item item = {0};
    val_walk_init(&walk, value);
    while (out.status == CN_OK) {
        if (!val_walk_next(&walk, &item)) return CN_ERR_INTERNAL;
        if (item.ev == VAL_EV_DONE) break;
        if ((item.ev == VAL_EV_SCALAR || item.ev == VAL_EV_BEGIN) && item.in != VAL_IN_NONE && item.in != VAL_IN_MAP)
            val_out_byte(&out, ITEM_MARK);
        if (item.ev != VAL_EV_KEY && item.ev != VAL_EV_END && val_cypher_rank(item.v.tag) == 0) return CN_ERR_TYPE;
        switch (item.ev) {
        case VAL_EV_SCALAR: put_scalar(&out, &item.v); break;
        case VAL_EV_BEGIN: val_out_byte(&out, val_cypher_rank(item.v.tag)); break;
        case VAL_EV_KEY:
            val_out_byte(&out, ITEM_MARK);
            put_string(&out, item.v.u.s);
            break;
        default: val_out_byte(&out, END_MARK); break;
        }
    }
    return val_out_flush(&out);
}
