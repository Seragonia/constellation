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

/* A vector's raw values follow its head, so the element type must be one whose size is known. */
static bool vector_elem_valid(uint8_t tag, const uint8_t *fixed)
{
    return tag != FMT_TAG_VECTOR || (fixed[0] >= FMT_VEC_F16 && fixed[0] <= FMT_VEC_I8);
}

bool fmt_value_head_encode(const struct fmt_value_head *head, base_wcursor *out)
{
    uint16_t layout = fmt_value_head_layout(head->tag);
    base_wcursor cur = *out;
    bool ok = (layout & FMT_HEAD_KNOWN) && head->fixed.len == (layout & FMT_HEAD_FIXED_MASK) &&
              vector_elem_valid(head->tag, head->fixed.ptr) && base_wr_u8(&cur, head->tag) &&
              base_wr_bytes(&cur, head->fixed.ptr, head->fixed.len) &&
              (!(layout & FMT_HEAD_COUNT) || base_wr_leb128(&cur, head->count)) &&
              (!(layout & FMT_HEAD_BYTE_LEN) || base_wr_leb128(&cur, head->byte_len));
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_value_head_decode(base_cursor *input, struct fmt_value_head *out)
{
    *out = (struct fmt_value_head){0};
    base_cursor cur = *input;
    bool ok = base_rd_u8(&cur, &out->tag);
    uint16_t layout = fmt_value_head_layout(out->tag);
    ok = ok && (layout & FMT_HEAD_KNOWN) && fmt_rd_slice(&cur, layout & FMT_HEAD_FIXED_MASK, &out->fixed) &&
         vector_elem_valid(out->tag, out->fixed.ptr) &&
         (!(layout & FMT_HEAD_COUNT) || base_rd_leb128(&cur, &out->count)) &&
         (!(layout & FMT_HEAD_BYTE_LEN) || base_rd_leb128(&cur, &out->byte_len));
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}
