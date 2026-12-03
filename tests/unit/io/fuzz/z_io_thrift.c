/* libFuzzer: the Thrift compact reader skips any input as one struct, refilling a small buffer, and fails only with
 * CN_ERR_IMPORT_CORRUPT at an offset inside the input. */
#include "io_thrift.h"

#include <string.h>

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

struct fuzz_bytes {
    const uint8_t *data;
    size_t size;
};

// cppcheck-suppress constParameterCallback ; io_thrift_fetch fixes the signature
static cn_status fuzz_fetch(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct fuzz_bytes *input = ctx;
    *n = 0;
    if (off >= input->size) return CN_EOF;
    *n = input->size - off < cap ? (uint32_t)(input->size - off) : cap;
    memcpy(dst, input->data + off, *n);
    return CN_OK;
}

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct base_error error = {0};
    struct run_ctx ctx = {.error = &error};
    struct fuzz_bytes input = {data, size};
    uint8_t buf[16];
    struct io_thrift_reader reader;
    io_thrift_reader_init(&reader, &ctx, fuzz_fetch, &input, 0, size, buf, sizeof(buf));
    cn_status status = io_thrift_skip(&reader, IO_THRIFT_STRUCT);
    CN_ASSERT(status == CN_OK || (status == CN_ERR_IMPORT_CORRUPT && error.position <= size));
    CN_ASSERT(io_thrift_pos(&reader) <= size);
    return 0;
}
