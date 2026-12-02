/* Decoding one value encoding into a val_ref, checking its body as the writer writes it. */
#include "val_internal.h"

static bool slice_read(base_cursor *cur, uint64_t n, cn_slice *out)
{
    const uint8_t *bytes = nullptr;
    if (!base_rd_bytes(cur, n, &bytes)) return false;
    *out = (cn_slice){bytes, n};
    return true;
}

static bool utf8_read(base_cursor *cur, uint64_t n, cn_slice *out)
{
    return slice_read(cur, n, out) && base_utf8_check(out->ptr, n) == n;
}

/* Limbs are base 10^9 digits, least significant first; zero has no limbs and sign 0, any other a non-zero top limb. */
static bool decimal_limbs_read(base_cursor *cur, const struct fmt_value_head *head)
{
    uint64_t bytes = 0;
    const uint8_t *limbs = nullptr;
    if (ckd_mul(&bytes, head->count, sizeof(uint32_t)) || !base_rd_bytes(cur, bytes, &limbs)) return false;
    if (head->count == 0) return head->fixed.ptr[0] == 0;
    for (uint64_t i = 0; i < head->count; i++)
        if (val_rd_u32(limbs + 4 * i) >= VAL_LIMB_BASE) return false;
    return val_rd_u32(limbs + 4 * (head->count - 1)) != 0;
}

/* After the lexical form: the datatype term id, the language tag, the direction, which needs a language tag. */
static bool rdf_literal_read(base_cursor *cur, const struct fmt_value_head *head)
{
    cn_slice lexical;
    cn_slice lang;
    uint64_t datatype = 0;
    uint64_t lang_len = 0;
    uint8_t direction = 0;
    return utf8_read(cur, head->count, &lexical) && base_rd_u64le(cur, &datatype) && base_rd_leb128(cur, &lang_len) &&
           utf8_read(cur, lang_len, &lang) && base_rd_u8(cur, &direction) && direction <= FMT_DIR_RTL &&
           (direction == FMT_DIR_NONE || lang_len != 0);
}

static bool vector_read(base_cursor *cur, const struct fmt_value_head *head)
{
    static const uint8_t elem_bytes[] = {[FMT_VEC_F16] = 2, [FMT_VEC_F32] = 4, [FMT_VEC_F64] = 8, [FMT_VEC_I8] = 1};
    const uint8_t *values = nullptr;
    uint64_t dim = val_rd_u32(head->fixed.ptr + 1);
    return base_rd_bytes(cur, dim * elem_bytes[head->fixed.ptr[0]], &values);
}

static bool property_read(base_cursor *cur)
{
    uint8_t owner = 0;
    const uint8_t *rest = nullptr;
    if (!base_rd_u8(cur, &owner) || (owner != FMT_TAG_NODE && owner != FMT_TAG_RELATIONSHIP)) return false;
    return base_rd_bytes(cur, (owner == FMT_TAG_NODE ? VAL_NODE_BYTES : VAL_REL_BYTES) + 2 * sizeof(uint64_t), &rest);
}

/* A container's items or a path's steps, which the walker checks one by one. */
static bool container_span(base_cursor *cur, const struct fmt_value_head *head)
{
    uint64_t bytes = 0;
    const uint8_t *body = nullptr;
    if (head->tag != FMT_TAG_PATH)
        return head->count <= head->byte_len && (head->count == 0) == (head->byte_len == 0) &&
               base_rd_bytes(cur, head->byte_len, &body);
    return !ckd_mul(&bytes, head->count, (uint64_t)VAL_PATH_STEP_BYTES) &&
           !ckd_add(&bytes, bytes, (uint64_t)VAL_NODE_BYTES) && base_rd_bytes(cur, bytes, &body);
}

/* The variable part of a body after its head; fixed bodies are already read. */
static bool body_read(base_cursor *cur, const struct fmt_value_head *head, bool nested, val_ref *out)
{
    switch (head->tag) {
    case FMT_TAG_NULL:
    case FMT_TAG_FALSE:
    case FMT_TAG_TRUE: return true;
    case FMT_TAG_INTEGER: out->u.i = val_rd_i64(head->fixed.ptr); return true;
    case FMT_TAG_FLOAT: memcpy(&out->u.f, head->fixed.ptr, sizeof out->u.f); return true;
    case FMT_TAG_STRING:
    case FMT_TAG_IRI: return utf8_read(cur, head->count, &out->u.s);
    case FMT_TAG_BYTES: return slice_read(cur, head->count, &out->u.s);
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP:
    case FMT_TAG_PATH: return container_span(cur, head);
    case FMT_TAG_DECIMAL: return decimal_limbs_read(cur, head);
    case FMT_TAG_VECTOR: return vector_read(cur, head);
    case FMT_TAG_RDF_LITERAL: return rdf_literal_read(cur, head);
    case FMT_TAG_PROPERTY: return property_read(cur);
    // Rows hold these at the top only: a large value never nests, and unbound and MERGE_SUM are row or tree values.
    case FMT_TAG_UNBOUND: return !nested;
    case FMT_TAG_LOB_REF:
    case FMT_TAG_MERGE_SUM:
        if (nested) return false;
        memcpy(out->u.raw, head->fixed.ptr, head->fixed.len);
        return true;
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION:
        if (!val_temporal_valid(head->tag, head->fixed.ptr)) return false;
        [[fallthrough]];
    case FMT_TAG_NODE:
    case FMT_TAG_RELATIONSHIP:
    case FMT_TAG_UUID:
    case FMT_TAG_BLANK_NODE: memcpy(out->u.raw, head->fixed.ptr, head->fixed.len); return true;
    default: return false;
    }
}

bool val_value_read(base_cursor *cur, bool nested, val_ref *out)
{
    *out = (val_ref){0};
    base_cursor rest = *cur;
    struct fmt_value_head head;
    if (!fmt_value_head_decode(&rest, &head)) return false;
    out->tag = head.tag;
    if (!body_read(&rest, &head, nested, out)) {
        *out = (val_ref){0};
        return false;
    }
    switch (head.tag) {
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP:
    case FMT_TAG_PATH:
    case FMT_TAG_DECIMAL:
    case FMT_TAG_VECTOR:
    case FMT_TAG_RDF_LITERAL:
    case FMT_TAG_PROPERTY: out->u.s = (cn_slice){cur->p + 1, (uint64_t)(rest.p - cur->p - 1)}; break;
    default: break;
    }
    *cur = rest;
    return true;
}

bool val_decode(base_cursor *input, val_ref *out)
{
    base_cursor cur = *input;
    struct val_walk walk;
    struct val_item item = {0};
    bool ok = val_value_read(&cur, false, out) && (uint64_t)(cur.p - input->p) <= FMT_INLINE_VALUE_MAX;
    bool container =
        out->tag == FMT_TAG_LIST || out->tag == FMT_TAG_SET || out->tag == FMT_TAG_MAP || out->tag == FMT_TAG_PATH;
    if (ok && container) {
        val_walk_init(&walk, out);
        while (ok && item.ev != VAL_EV_DONE) ok = val_walk_next(&walk, &item);
    }
    if (!ok) {
        *out = (val_ref){0};
        return false;
    }
    *input = cur;
    return true;
}

void val_literal_of(cn_slice body, struct val_literal *literal)
{
    base_cursor cur = {body.ptr, body.ptr + body.len};
    uint64_t lexical_len = 0;
    uint64_t language_len = 0;
    *literal = (struct val_literal){0};
    bool ok = base_rd_leb128(&cur, &lexical_len) && slice_read(&cur, lexical_len, &literal->lexical) &&
              base_rd_u64le(&cur, &literal->datatype) && base_rd_leb128(&cur, &language_len) &&
              slice_read(&cur, language_len, &literal->language) && base_rd_u8(&cur, &literal->direction);
    CN_ASSERT(ok);
}
