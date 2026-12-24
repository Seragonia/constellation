/* libFuzzer: gzip members, through zlib. What the gzip writer makes from any input reads back to that input. */
#include "z_io_fuzz.h"

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint8_t packed_bytes[Z_IO_OUT_MAX];
    static uint8_t plain_bytes[Z_IO_OUT_MAX];
    (void)z_io_run(IO_CODEC_GZIP, true, 1, data, size, plain_bytes);
    struct z_io_call packed = z_io_run(IO_CODEC_GZIP, false, 5, data, size, packed_bytes);
    CN_ASSERT(packed.status == CN_OK);
    struct z_io_call plain = z_io_run(IO_CODEC_GZIP, true, 1, packed_bytes, packed.out_len, plain_bytes);
    CN_ASSERT(plain.status == CN_OK && plain.out_len == size && memcmp(plain_bytes, data, size) == 0);
    return 0;
}
