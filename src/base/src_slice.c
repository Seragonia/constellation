/* A base_src over borrowed contiguous bytes. */
#include "base.h"

static cn_status slice_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    CN_ASSERT(off <= src->len);
    uint64_t left = src->len - off;
    *n = left < cap ? (uint32_t)left : cap;
    if (*n != 0) memcpy(dst, (const uint8_t *)src->ctx + off, *n);
    return CN_OK;
}

struct base_src base_src_slice(const cn_slice *bytes)
{
    return (struct base_src){.len = bytes->len, .read_at = slice_read_at, .ctx = (void *)bytes->ptr};
}
