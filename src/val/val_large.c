/* Large values read in pieces through lob_read, and spans of bytes that are in memory or in a large value. */
#include "val_internal.h"

void val_large_init(struct val_large *large, struct buf_pool *pool, const val_ref *value)
{
    CN_ASSERT(value->tag == FMT_TAG_LOB_REF);
    large->pool = pool;
    memcpy(&large->loc, value->u.raw, sizeof large->loc);
    large->fill = 0;
    large->cache_first = 0;
    large->cache_n = 0;
    large->status = CN_OK;
}

bool val_large_read(struct val_large *large, uint64_t off, uint8_t *dst, uint32_t n)
{
    for (uint32_t done = 0; large->status == CN_OK && done < n;) {
        uint32_t got = 0;
        large->status = lob_read(large->pool, nullptr, &large->loc, off + done, dst + done, n - done, &got);
        if (large->status == CN_OK && got == 0) large->status = CN_ERR_CORRUPT_PAGE;
        done += got;
    }
    return large->status == CN_OK;
}

bool val_large_fail(struct val_large *large)
{
    if (large->status == CN_OK) large->status = CN_ERR_CORRUPT_PAGE;
    return false;
}

const uint8_t *val_span_at(const struct val_span *span, uint64_t pos, uint8_t *buf, uint32_t n)
{
    CN_ASSERT(pos <= span->len && n <= span->len - pos);
    if (span->large == nullptr) return span->ptr + pos;
    return val_large_read(span->large, span->off + pos, buf, n) ? buf : nullptr;
}

int val_span_order(const struct val_span *left, const struct val_span *right)
{
    enum : uint32_t { PIECE = 256 };
    uint8_t left_buf[PIECE];
    uint8_t right_buf[PIECE];
    uint64_t common = left->len < right->len ? left->len : right->len;
    for (uint64_t pos = 0; pos < common; pos += PIECE) {
        uint32_t n = common - pos < PIECE ? (uint32_t)(common - pos) : PIECE;
        const uint8_t *first = val_span_at(left, pos, left_buf, n);
        const uint8_t *second = val_span_at(right, pos, right_buf, n);
        if (first == nullptr || second == nullptr) return 0;
        int order = memcmp(first, second, n);
        if (order != 0) return order < 0 ? -1 : 1;
    }
    return (left->len > right->len) - (left->len < right->len);
}

/* Reads a LEB128 length at *pos, then the span of that many bytes after it. */
static bool sub_span(const struct val_span *body, uint64_t *pos, struct val_span *out)
{
    uint8_t buf[10];
    uint32_t n = body->len - *pos < sizeof buf ? (uint32_t)(body->len - *pos) : (uint32_t)sizeof buf;
    const uint8_t *bytes = val_span_at(body, *pos, buf, n);
    if (bytes == nullptr) return false;
    base_cursor cur = {bytes, bytes + n};
    uint64_t len = 0;
    if (!base_rd_leb128(&cur, &len)) return false;
    *pos += (uint64_t)(cur.p - bytes);
    if (len > body->len - *pos) return false;
    *out = (struct val_span){body->ptr == nullptr ? nullptr : body->ptr + *pos, body->large, body->off + *pos, len};
    *pos += len;
    return true;
}

static bool literal_read(const struct val_span *body, struct val_literal *literal)
{
    uint8_t buf[8];
    uint64_t pos = 0;
    *literal = (struct val_literal){0};
    if (!sub_span(body, &pos, &literal->lexical) || body->len - pos < 8) return false;
    const uint8_t *datatype = val_span_at(body, pos, buf, 8);
    if (datatype == nullptr) return false;
    literal->datatype = (uint64_t)val_rd_i64(datatype);
    pos += 8;
    if (!sub_span(body, &pos, &literal->language) || body->len - pos != 1) return false;
    const uint8_t *direction = val_span_at(body, pos, buf, 1);
    if (direction == nullptr) return false;
    literal->direction = *direction;
    return true;
}

bool val_literal_of(const struct val_span *body, struct val_literal *literal)
{
    if (literal_read(body, literal)) return true;
    if (body->large != nullptr) (void)val_large_fail(body->large);
    return false;
}
