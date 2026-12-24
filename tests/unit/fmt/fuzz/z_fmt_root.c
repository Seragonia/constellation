/* libFuzzer: root record decode, with both checksums recomputed when the first byte is odd, so that the rules behind
 * them run. */
#include "fmt.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint8_t rec[FMT_ROOT_BYTES];
    static uint8_t again[FMT_ROOT_BYTES];
    static struct fmt_root root;
    static struct fmt_root back;
    memset(rec, 0, sizeof rec);
    memcpy(rec, data, size < sizeof rec ? size : sizeof rec);
    if (size > 0 && (data[0] & 1) != 0) {
        uint32_t prologue_crc = base_crc32c(0, rec, FMT_PROLOGUE_BYTES - 4);
        base_wcursor cur = {rec + FMT_PROLOGUE_BYTES - 4, rec + FMT_PROLOGUE_BYTES};
        CN_ASSERT(base_wr_u32le(&cur, prologue_crc));
        cur = (base_wcursor){rec + FMT_ROOT_BODY_CRC_OFFSET, rec + FMT_ROOT_BYTES};
        CN_ASSERT(base_wr_u32le(
            &cur, base_crc32c(prologue_crc, rec + FMT_PROLOGUE_BYTES, FMT_ROOT_BODY_CRC_OFFSET - FMT_PROLOGUE_BYTES)));
    }
    uint64_t file_size = (uint64_t)1 << 44;
    struct fmt_prologue prologue;
    (void)fmt_prologue_check((base_cursor){rec, rec + size % (FMT_PROLOGUE_BYTES + 1)}, &prologue);
    if (fmt_root_decode((base_cursor){rec, rec + sizeof rec}, file_size, &root, nullptr) != CN_OK) return 0;
    // What decodes re-encodes to its own bytes, and those bytes decode to the same fields.
    CN_ASSERT(fmt_root_encode(&root, again) && memcmp(again, rec, sizeof rec) == 0);
    CN_ASSERT(fmt_root_decode((base_cursor){again, again + sizeof again}, file_size, &back, nullptr) == CN_OK);
    CN_ASSERT(memcmp(&root, &back, sizeof root) == 0 && fmt_prologues_agree(&root.prologue, &back.prologue));
    return 0;
}
