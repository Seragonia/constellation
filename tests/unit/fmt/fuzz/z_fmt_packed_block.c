/* libFuzzer: packed block decode; a block that decodes is exactly the bytes the encoder writes for its rows. */
#include "fmt.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    // Keyspaces whose payload rows differ: no values, property values, terms, bytes in VAR, MERGE_SUM pairs in FIXED,
    // and the other column shapes.
    static const uint16_t keyspaces[] = {FMT_KS_NODE,      FMT_KS_NPROP, FMT_KS_ID2TERM, FMT_KS_FT_POST,
                                         FMT_KS_STATDELTA, FMT_KS_OUT,   FMT_KS_IN};
    static struct fmt_block block;
    static uint8_t encoded[1 << 17];
    if (size < 3) return 0;
    uint32_t n_rows = 1 + data[0] % FMT_BLOCK_ROWS_MAX;
    uint8_t arity = (uint8_t)(1 + (data[1] & 7) % FMT_ARITY_MAX);
    uint8_t key_cols = (uint8_t)(1 + (data[1] >> 3 & 7) % arity);
    bool has_value = (data[1] & 0x40) != 0;
    uint16_t keyspace = keyspaces[data[2] % (sizeof keyspaces / sizeof keyspaces[0])];
    base_cursor input = {data + 3, data + size};
    if (fmt_packed_block_decode(input, keyspace, n_rows, arity, key_cols, has_value, &block, nullptr) != CN_OK)
        return 0;
    uint32_t len = 0;
    CN_ASSERT(fmt_packed_block_encode(&block, encoded, sizeof encoded, &len) == CN_OK);
    CN_ASSERT(len == size - 3 && memcmp(encoded, data + 3, len) == 0);
    return 0;
}
