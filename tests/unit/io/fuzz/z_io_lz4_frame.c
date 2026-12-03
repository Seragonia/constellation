/* libFuzzer: LZ4 frames and skippable frames. */
#include "z_io_fuzz.h"

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint8_t out[Z_IO_OUT_MAX];
    (void)z_io_run(IO_CODEC_LZ4_FRAME, true, 2, data, size, out);
    return 0;
}
