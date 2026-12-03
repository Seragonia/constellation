/* libFuzzer: LZ4 blocks in Hadoop framing. */
#include "z_io_fuzz.h"

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint8_t out[Z_IO_OUT_MAX];
    (void)z_io_run(IO_CODEC_LZ4_HADOOP, true, 2, data, size, out);
    return 0;
}
