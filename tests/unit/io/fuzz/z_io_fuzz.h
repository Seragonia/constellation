/* libFuzzer harness for the io decoders: the input is decoded in small pieces until it ends, fails or has given 1 MiB;
 * a decoder must always progress, stay within its slabs and give every slab and temp page back on close. */
#ifndef CN_Z_IO_FUZZ_H
#define CN_Z_IO_FUZZ_H

#include "io_test.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum : uint32_t { Z_IO_OUT_MAX = 1u << 20, Z_IO_IN_PIECE = 61, Z_IO_OUT_PIECE = 4096 };

struct z_io_call {
    struct io_test *test;
    uint8_t codec;
    bool decompress;
    uint32_t slabs;
    const uint8_t *src;
    uint32_t src_len;
    uint8_t *out;
    uint32_t out_len;
    cn_status status;
};

/* Worker: one run of the codec over src, stopped early once the output is full. */
static void z_io_body(void *arg, uint32_t, int *)
{
    struct z_io_call *call = arg;
    struct tmp_test *t = &call->test->base;
    uint32_t base = tmp_test_slabs(t);
    struct io_codec handle;
    call->out_len = 0;
    call->status =
        io_codec_open(&handle, &t->ctx, call->codec, call->decompress, call->decompress ? UINT64_MAX : call->src_len);
    uint32_t pos = 0;
    for (bool done = false; call->status == CN_OK && !done && call->out_len < Z_IO_OUT_MAX;) {
        CN_ASSERT(tmp_test_slabs(t) - base <= call->slabs);
        uint32_t n = call->src_len - pos < Z_IO_IN_PIECE ? call->src_len - pos : Z_IO_IN_PIECE;
        uint32_t room = Z_IO_OUT_MAX - call->out_len;
        uint32_t used = 0, produced = 0;
        call->status =
            io_codec_run(&handle, (cn_slice){call->src + pos, n}, pos + n == call->src_len, call->out + call->out_len,
                         room < Z_IO_OUT_PIECE ? room : Z_IO_OUT_PIECE, &used, &produced, &done);
        CN_ASSERT(call->status != CN_OK || done || used != 0 || produced != 0);
        pos += used;
        call->out_len += produced;
    }
    io_codec_close(&handle);
    CN_ASSERT(call->status == CN_OK || call->status == CN_ERR_IMPORT_CORRUPT || call->status == CN_ERR_UNSUPPORTED);
    CN_ASSERT(call->status == CN_OK || t->error.code == call->status);
    CN_ASSERT(tmp_test_balanced(t, 0));
}

/* Runs codec over data on a worker of a temp space that the first call opens. */
static inline struct z_io_call z_io_run(uint8_t codec, bool decompress, uint32_t slabs, const uint8_t *data,
                                        size_t size, uint8_t *out)
{
    static struct io_test test;
    static bool started;
    if (!started) {
        CN_ASSERT(io_test_start(&test, 0) == CN_OK);
        started = true;
    }
    struct z_io_call call = {.test = &test,
                             .codec = codec,
                             .decompress = decompress,
                             .slabs = slabs,
                             .src = data,
                             .src_len = (uint32_t)size,
                             .out = out};
    CN_ASSERT(size < UINT32_MAX && buf_test_run(&test.base.base, 1, z_io_body, &call));
    return call;
}

#endif
