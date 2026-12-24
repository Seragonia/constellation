/* libFuzzer: number keys and cut keys from arbitrary arguments. A key that is written fits its buffer. */
#include "fmt.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint8_t key[1 << 16];
    if (size < 12) return 0;
    base_cursor input = {data, data + size};
    uint8_t number_class = 0;
    uint8_t flags = 0;
    uint16_t cap = 0;
    uint64_t exp_abs = 0;
    CN_ASSERT(base_rd_u8(&input, &number_class) && base_rd_u8(&input, &flags) && base_rd_u16le(&input, &cap) &&
              base_rd_u64le(&input, &exp_abs));
    struct fmt_numkey state;
    uint32_t len = 0;
    uint32_t total = 0;
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): any class byte, the encoder refuses unknown ones
    cn_status status =
        fmt_key_number_begin(&state, (enum fmt_number_class)number_class, flags & 1, exp_abs, key, cap, &len);
    CN_ASSERT(len <= cap && (status == CN_OK || len == 0));
    total = len;
    // The rest of the input is the digits, taken in pieces of 1 to 8.
    for (uint32_t piece = 1 + (flags >> 1 & 7); status == CN_OK && !state.finished; piece = 1 + (piece * 5) % 8) {
        uint32_t take = base_cursor_remaining(&input) < piece ? (uint32_t)base_cursor_remaining(&input) : piece;
        bool last = take == base_cursor_remaining(&input);
        status = fmt_key_number_digits(&state, input.p, take, last, key + total, cap - total, &len);
        CN_ASSERT(total + len <= cap);
        input.p += take;
        total += len;
    }
    uint8_t hash[FMT_KEY_HASH_BYTES] = {0};
    if (fmt_key_cut((cn_slice){data, size}, hash, flags & 16, 7, key, cap, &len) == CN_OK)
        CN_ASSERT(size == FMT_KEY_CUT_PREFIX && len <= cap && key[FMT_KEY_CUT_PREFIX] == 0xFF);
    return 0;
}
