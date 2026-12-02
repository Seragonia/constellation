/* Cursor helpers shared by the fmt codecs. */
#ifndef CN_FMT_CURSOR_H
#define CN_FMT_CURSOR_H

#include "fmt.h"

/* Codecs work on a copy of the cursor and commit it only when the whole structure was read or written. */
static inline bool fmt_rd_commit(base_cursor *input, base_cursor cur, bool ok, void *out, size_t size)
{
    if (!ok) {
        memset(out, 0, size);
        return false;
    }
    *input = cur;
    return true;
}

static inline bool fmt_wr_commit(base_wcursor *out, base_wcursor cur, bool ok)
{
    if (ok) *out = cur;
    return ok;
}

[[nodiscard]] static inline bool fmt_wr_zeros(base_wcursor *cur, size_t n)
{
    if (base_wcursor_remaining(cur) < n) return false;
    memset(cur->p, 0, n);
    cur->p += n;
    return true;
}

/* Bytes the caller does not keep, such as an RDF literal's lexical form while it is checked. */
[[nodiscard]] static inline bool fmt_rd_skip(base_cursor *cur, size_t n)
{
    const uint8_t *skipped = nullptr;
    return base_rd_bytes(cur, n, &skipped);
}

/* Reserved bytes that must be 0. */
[[nodiscard]] static inline bool fmt_rd_zeros(base_cursor *cur, size_t n)
{
    if (base_cursor_remaining(cur) < n) return false;
    uint8_t any = 0;
    for (size_t i = 0; i < n; i++) any |= cur->p[i];
    if (any != 0) return false;
    cur->p += n;
    return true;
}

[[nodiscard]] static inline bool fmt_rd_copy(base_cursor *cur, void *dst, size_t n)
{
    const uint8_t *bytes = nullptr;
    if (!base_rd_bytes(cur, n, &bytes)) return false;
    memcpy(dst, bytes, n);
    return true;
}

[[nodiscard]] static inline bool fmt_rd_slice(base_cursor *cur, uint64_t n, cn_slice *out)
{
    const uint8_t *bytes = nullptr;
    if (!base_rd_bytes(cur, n, &bytes)) return false;
    *out = (cn_slice){bytes, n};
    return true;
}

/* Value head layout per tag: the fixed body length in the low byte, then flags for what follows it. */
enum : uint16_t {
    FMT_HEAD_FIXED_MASK = 0xFF,
    FMT_HEAD_KNOWN = 0x100,
    FMT_HEAD_COUNT = 0x200,
    FMT_HEAD_BYTE_LEN = 0x400
};
uint16_t fmt_value_head_layout(uint8_t tag);
/* body is a whole value encoding after its tag: a valid head, then exactly the bytes it implies where fmt can tell. */
bool fmt_value_body_valid(uint8_t tag, cn_slice body);

/* Pages and log blocks share one checksum: CRC32C of every byte after the stored crc. */
static inline uint32_t fmt_block_crc(const uint8_t *block, uint32_t size, uint32_t seed)
{
    return base_crc32c(seed, block + sizeof(uint32_t), size - sizeof(uint32_t));
}

/* fmt_lob codecs; freed rows take any depth from the one their length needs up to the largest length's. */
[[nodiscard]] bool fmt_lob_write(const struct fmt_lob *lob, bool freed, base_wcursor *out);
[[nodiscard]] bool fmt_lob_read(base_cursor *input, bool freed, struct fmt_lob *out);

#endif
