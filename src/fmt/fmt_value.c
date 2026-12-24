/* The value head: the tag and what precedes the variable body of a value. */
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
    [FMT_TAG_VALUE_MAP] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT | FMT_HEAD_BYTE_LEN,
    [FMT_TAG_OBJECT_PATH] = FMT_HEAD_KNOWN | FMT_HEAD_COUNT | FMT_HEAD_BYTE_LEN,
};

uint16_t fmt_value_head_layout(uint8_t tag)
{
    return tag < sizeof value_heads / sizeof value_heads[0] ? value_heads[tag] : 0;
}

/* The raw values of a vector follow its head, so the element type must be one whose size is known. A decimal's sign is
 * 0 or 1, and its scale is never INT64_MIN, so the scale can be negated. A large value may be a temp one, so only its
 * structure is checked here. */
static bool fixed_valid(uint8_t tag, cn_slice fixed)
{
    base_cursor cur = {fixed.ptr, fixed.ptr + fixed.len};
    uint8_t first = 0;
    uint64_t scale = 0;
    struct fmt_lob lob;
    switch (tag) {
    case FMT_TAG_VECTOR: return base_rd_u8(&cur, &first) && first >= FMT_VEC_F16 && first <= FMT_VEC_I8;
    case FMT_TAG_DECIMAL:
        return base_rd_u8(&cur, &first) && first <= 1 && base_rd_u64le(&cur, &scale) && scale != (uint64_t)INT64_MIN;
    case FMT_TAG_LOB_REF: return fmt_lob_read(&cur, FMT_LOB_HEAD, &lob);
    default: return true;
    }
}

/* Everything after the tag until the variable body. */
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

/* Limbs are base 10^9 digits. Zero has no limbs and no sign, and the top limb of any other value is non-zero. */
static bool decimal_limbs_valid(const struct fmt_value_head *head, base_cursor *cur)
{
    enum : uint32_t { LIMB_BASE = 1000000000 };
    uint64_t want = 0;
    if (ckd_mul(&want, head->count, sizeof(uint32_t)) || base_cursor_remaining(cur) != want) return false;
    if (head->count == 0) return head->fixed.ptr[0] == 0;
    uint32_t limb = 0;
    for (uint64_t i = 0; i < head->count; i++)
        if (!base_rd_u32le(cur, &limb) || limb >= LIMB_BASE) return false;
    return limb != 0;
}

/* n bytes of well-formed UTF-8. */
static bool utf8_read(base_cursor *cur, uint64_t n)
{
    const uint8_t *text = nullptr;
    return base_rd_bytes(cur, n, &text) && base_utf8_check(text, n) == n;
}

/* The parts after the lexical form: the datatype term id, the language tag as a string body, and the direction byte.
 * Only a literal with a language tag has a direction. */
static bool rdf_literal_valid(const struct fmt_value_head *head, base_cursor *cur)
{
    uint64_t datatype = 0;
    uint64_t lang_len = 0;
    uint8_t direction = 0;
    return utf8_read(cur, head->count) && base_rd_u64le(cur, &datatype) && base_rd_leb128(cur, &lang_len) &&
           utf8_read(cur, lang_len) && base_rd_u8(cur, &direction) && direction <= FMT_DIR_RTL &&
           (direction == FMT_DIR_NONE || lang_len != 0) && base_cursor_remaining(cur) == 0;
}

/* The owner of a meta-property is itself a vertex property. */
static bool property_valid(base_cursor *cur)
{
    uint8_t owner = 0;
    if (!base_rd_u8(cur, &owner)) return false;
    if (owner == FMT_TAG_PROPERTY) return base_cursor_remaining(cur) == 49 && *cur->p == FMT_TAG_NODE;
    return (owner == FMT_TAG_NODE || owner == FMT_TAG_RELATIONSHIP) &&
           base_cursor_remaining(cur) ==
               (uint64_t)(fmt_value_head_layout(owner) & FMT_HEAD_FIXED_MASK) + 2 * sizeof(uint64_t);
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
    switch (tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_IRI: return rest == head.count && utf8_read(&cur, rest);
    case FMT_TAG_BYTES: return rest == head.count;
    // Each item takes at least one byte, and zero items take no bytes.
    case FMT_TAG_VALUE_MAP:
    case FMT_TAG_OBJECT_PATH:
    case FMT_TAG_LIST:
    case FMT_TAG_MAP:
    case FMT_TAG_SET:
        return rest == head.byte_len && head.count <= head.byte_len && (head.count == 0) == (head.byte_len == 0);
    case FMT_TAG_DECIMAL: return decimal_limbs_valid(&head, &cur);
    case FMT_TAG_VECTOR: {
        base_cursor dim_bytes = {head.fixed.ptr + 1, head.fixed.ptr + head.fixed.len};
        uint32_t dim = 0;
        return base_rd_u32le(&dim_bytes, &dim) && rest == (uint64_t)dim * elem_bytes[head.fixed.ptr[0]];
    }
    case FMT_TAG_RDF_LITERAL: return rdf_literal_valid(&head, &cur);
    case FMT_TAG_PROPERTY: return property_valid(&cur);
    // val walks a path's nodes and relationships.
    case FMT_TAG_PATH: return true;
    default: return rest == 0;
    }
}
