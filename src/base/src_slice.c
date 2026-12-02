/* A base_src over borrowed contiguous bytes. */
#include "base.h"

/* cppcheck-suppress constParameterCallback ; the base_src callback type takes a mutable context */
static cn_status slice_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const cn_slice *bytes = ctx;
    CN_ASSERT(off <= bytes->len);
    uint64_t left = bytes->len - off;
    *n = left < cap ? (uint32_t)left : cap;
    if (*n != 0) memcpy(dst, bytes->ptr + off, *n);
    return CN_OK;
}

struct base_src base_src_slice(const cn_slice *bytes)
{
    return (struct base_src){.len = bytes->len, .read_at = slice_read_at, .ctx = (void *)bytes};
}
