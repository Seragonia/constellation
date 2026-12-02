/* Value head: the tag and what precedes a value's variable body. */
#include "fmt_cursor.h"

static const uint16_t value_heads[] = {
    [FMT_TAG_NULL] = FMT_HEAD_KNOWN,
    [FMT_TAG_FALSE] = FMT_HEAD_KNOWN,
    [FMT_TAG_TRUE] = FMT_HEAD_KNOWN,
    [FMT_TAG_INTEGER] = FMT_HEAD_KNOWN | 8,
    [FMT_TAG_FLOAT] = FMT_HEAD_KNOWN | 8,
    [FMT_TAG_STRING] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT,
    [FMT_TAG_BYTES] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT,
    [FMT_TAG_LIST] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT | FMT_HEAD_BYTE_LEN,
    [FMT_TAG_MAP] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT | FMT_HEAD_BYTE_LEN,
    [FMT_TAG_NODE] = FMT_HEAD_KNOWN | 16,
    [FMT_TAG_RELATIONSHIP] = FMT_HEAD_KNOWN | 40,
    [FMT_TAG_PATH] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT,
    [FMT_TAG_DATE] = FMT_HEAD_KNOWN | 8,
    [FMT_TAG_LOCAL_TIME] = FMT_HEAD_KNOWN | 8,
    [FMT_TAG_TIME] = FMT_HEAD_KNOWN | 12,
    [FMT_TAG_LOCAL_DATETIME] = FMT_HEAD_KNOWN | 12,
    [FMT_TAG_DATETIME] = FMT_HEAD_KNOWN | 18,
    [FMT_TAG_DURATION] = FMT_HEAD_KNOWN | 28,
    [FMT_TAG_DECIMAL] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT | 9,
    [FMT_TAG_IRI] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT,
    [FMT_TAG_BLANK_NODE] = FMT_HEAD_KNOWN | 8,
    [FMT_TAG_RDF_LITERAL] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT,
    [FMT_TAG_RDF_TRIPLE] = 0,
    [FMT_TAG_UUID] = FMT_HEAD_KNOWN | 16,
    [FMT_TAG_VECTOR] = FMT_HEAD_KNOWN | 5,
    [FMT_TAG_SET] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT | FMT_HEAD_BYTE_LEN,
    [FMT_TAG_LOB_REF] = FMT_HEAD_KNOWN | 32,
    [FMT_TAG_PROPERTY] = FMT_HEAD_KNOWN,
    [FMT_TAG_UNBOUND] = FMT_HEAD_KNOWN,
    [FMT_TAG_MERGE_SUM] = FMT_HEAD_KNOWN | 16,
};

uint16_t fmt_value_head_layout(uint8_t tag)
{
    return tag < sizeof value_heads / sizeof value_heads[0] ? value_heads[tag] : 0;
}

/* A vector's raw values follow its head, so the element type must be one whose size is known. A decimal's sign is 0 or
 * 1 and its scale is never INT64_MIN, so the scale can be negated. */
static bool fixed_valid(uint8_t tag, cn_slice fixed)
{
    if (tag != FMT_TAG_VECTOR && tag != FMT_TAG_DECIMAL) return true;
    base_cursor cur = {fixed.ptr, fixed.ptr + fixed.len};
    uint8_t first = 0;
    uint64_t scale = 0;
    if (tag == FMT_TAG_VECTOR) return base_rd_u8(&cur, &first) && first >= FMT_VEC_F16 && first <= FMT_VEC_I8;
    return base_rd_u8(&cur, &first) && first <= 1 && base_rd_u64le(&cur, &scale) && scale != (uint64_t)INT64_MIN;
}

/* Everything after the tag up to the variable body. */
static bool head_rest_read(base_cursor *cur, struct fmt_value_head *head)
{
    uint16_t layout = fmt_value_head_layout(head->tag);
    return (layout & FMT_HEAD_KNOWN) && fmt_rd_slice(cur, layout & FMT_HEAD_FIXED_MASK, &head->fixed) &&
           fixed_valid(head->tag, head->fixed) && (!(layout & FMT_HEAD_COUNT) || base_rd_leb128(cur, &head->count)) &&
           (!(layout & FMT_HEAD_BYTE_LEN) || base_rd_leb128(cur, &head->byte_len));
}

bool fmt_value_head_encode(const struct fmt_value_head *head, base_wcursor *out)
{
    uint16_t layout = fmt_value_head_layout(head->tag);
    base_wcursor cur = *out;
    bool ok = (layout & FMT_HEAD_KNOWN) && head->fixed.len == (layout & FMT_HEAD_FIXED_MASK) &&
              fixed_valid(head->tag, head->fixed) && base_wr_u8(&cur, head->tag) &&
              base_wr_bytes(&cur, head->fixed.ptr, head->fixed.len) &&
              (!(layout & FMT_HEAD_COUNT) || base_wr_leb128(&cur, head->count)) &&
              (!(layout & FMT_HEAD_BYTE_LEN) || base_wr_leb128(&cur, head->byte_len));
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_value_head_decode(base_cursor *input, struct fmt_value_head *out)
{
    *out = (struct fmt_value_head){0};
    base_cursor cur = *input;
    bool ok = base_rd_u8(&cur, &out->tag) && head_rest_read(&cur, out);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_value_body_valid(uint8_t tag, cn_slice body)
{
    static const uint8_t none[1] = {0};
    static const uint8_t elem_bytes[] = {[FMT_VEC_F16] = 2, [FMT_VEC_F32] = 4, [FMT_VEC_F64] = 8, [FMT_VEC_I8] = 1};
    const uint8_t *start = body.len == 0 ? none : body.ptr;
    base_cursor cur = {start, start + body.len};
    struct fmt_value_head head = {.tag = tag};
    if (!head_rest_read(&cur, &head)) return false;
    uint64_t rest = base_cursor_remaining(&cur);
    uint64_t want = 0;
    switch (tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_IRI: return rest == head.count;
    case FMT_TAG_LIST:
    case FMT_TAG_MAP:
    case FMT_TAG_SET: return rest == head.byte_len;
    case FMT_TAG_DECIMAL: return !ckd_mul(&want, head.count, sizeof(uint32_t)) && rest == want;
    case FMT_TAG_VECTOR: {
        base_cursor dim_bytes = {head.fixed.ptr + 1, head.fixed.ptr + head.fixed.len};
        uint32_t dim = 0;
        return base_rd_u32le(&dim_bytes, &dim) && rest == (uint64_t)dim * elem_bytes[head.fixed.ptr[0]];
    }
    // val walks the nested items of a path, an RDF literal's tail and a property's owner.
    case FMT_TAG_PATH:
    case FMT_TAG_RDF_LITERAL:
    case FMT_TAG_PROPERTY: return true;
    default: return rest == 0;
    }
}
