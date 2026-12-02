/* libFuzzer: packed block decode in each keyspace with packed leaves; a block that decodes is exactly the bytes the
 * encoder writes for its rows. */
#include "fmt.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* The packed payload table: each keyspace's columns, key columns and value vector. */
static const struct {
    uint16_t keyspace;
    uint8_t arity;
    uint8_t key_cols;
    bool has_value;
} keyspaces[] = {
    {FMT_KS_NODE, 3, 1, false},     {FMT_KS_NPROP, 2, 2, true},   {FMT_KS_OUT, 5, 4, false},
    {FMT_KS_IN, 4, 4, false},       {FMT_KS_EPROP, 2, 2, true},   {FMT_KS_SPOG, 4, 4, false},
    {FMT_KS_POSG, 4, 4, false},     {FMT_KS_OSPG, 4, 4, false},   {FMT_KS_GSPO, 4, 4, false},
    {FMT_KS_ID2TERM, 1, 1, true},   {FMT_KS_FT_POST, 2, 2, true}, {FMT_KS_FT_DOC, 1, 1, true},
    {FMT_KS_STATDELTA, 4, 4, true}, {FMT_KS_FT_STAT, 2, 2, true}, {FMT_KS_LABEL, 2, 2, false},
    {FMT_KS_RTYPE, 3, 3, false},
};

/* Input: n_rows - 1, the keyspace index, then the block. */
// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct fmt_block block;
    static uint8_t encoded[1 << 17];
    if (size < 2) return 0;
    uint32_t n_rows = 1 + data[0] % FMT_BLOCK_ROWS_MAX;
    uint32_t pick = data[1] % (sizeof keyspaces / sizeof keyspaces[0]);
    base_cursor input = {data + 2, data + size};
    if (fmt_packed_block_decode(input, keyspaces[pick].keyspace, n_rows, keyspaces[pick].arity,
                                keyspaces[pick].key_cols, keyspaces[pick].has_value, &block, nullptr) != CN_OK)
        return 0;
    uint32_t len = 0;
    CN_ASSERT(fmt_packed_block_encode(&block, encoded, sizeof encoded, &len) == CN_OK);
    CN_ASSERT(len == size - 2 && memcmp(encoded, data + 2, len) == 0);
    return 0;
}
