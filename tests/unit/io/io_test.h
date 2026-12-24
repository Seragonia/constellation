/* Helpers for the io tests: a temp space and statement context, the checked-in vectors, and a driver that runs a codec
 * over its input and output in pieces of given sizes. */
#ifndef CN_IO_TEST_H
#define CN_IO_TEST_H

#include "io_internal.h"
#include "tmp/tmp_test.h"

enum : uint32_t { IO_TEST_FILE_MAX = 1u << 20 };

struct io_test {
    struct tmp_test base;
    _Atomic uint32_t cancel;
};

static inline cn_status io_test_start(struct io_test *test, uint64_t temp_max_bytes)
{
    *test = (struct io_test){0};
    CN_TRY(tmp_test_start(&test->base, 1, temp_max_bytes));
    test->base.ctx.runtime = test->base.base.runtime;
    test->base.ctx.cancel = &test->cancel;
    return CN_OK;
}

static inline void io_test_stop(struct io_test *test)
{
    tmp_test_stop(&test->base);
}

/* Reads tests/unit/io/data/<name> into buf and returns the length of its contents, or UINT32_MAX if missing or too
 * big. */
static inline uint32_t io_test_file(const char *name, uint8_t *buf, uint32_t cap)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof(path), "%s/%s", IO_TEST_DATA_DIR, name);
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return UINT32_MAX;
    size_t n = fread(buf, 1, cap, file);
    uint8_t extra = 0;
    bool whole = ferror(file) == 0 && (n < cap || fread(&extra, 1, 1, file) == 0);
    fclose(file);
    return whole ? (uint32_t)n : UINT32_MAX;
}

struct io_run {
    uint32_t in_piece;
    uint32_t out_piece;
    uint32_t peak_slabs; /* slabs of the account above the start, at the worst moment */
    uint32_t out_len;
};

/* Opens codec, feeds src in pieces and collects at most out_cap bytes. Returns the first failing status. */
static inline cn_status io_test_run(struct io_test *test, uint8_t codec, bool decompress, uint64_t expect_len,
                                    const uint8_t *src, uint32_t src_len, uint8_t *out, uint32_t out_cap,
                                    struct io_run *run)
{
    uint32_t base = tmp_test_slabs(&test->base);
    struct io_codec handle;
    run->peak_slabs = 0;
    run->out_len = 0;
    cn_status status = io_codec_open(&handle, &test->base.ctx, codec, decompress, expect_len);
    uint32_t pos = 0;
    for (bool done = false; status == CN_OK && !done;) {
        uint32_t slabs = tmp_test_slabs(&test->base) - base;
        if (slabs > run->peak_slabs) run->peak_slabs = slabs;
        uint32_t n = src_len - pos < run->in_piece ? src_len - pos : run->in_piece;
        uint32_t room = out_cap - run->out_len;
        uint32_t cap = room < run->out_piece ? room : run->out_piece;
        if (cap == 0) return CN_ERR_INTERNAL;
        uint32_t used = 0, produced = 0;
        status = io_codec_run(&handle, (cn_slice){src + pos, n}, pos + n == src_len, out + run->out_len, cap, &used,
                              &produced, &done);
        pos += used;
        run->out_len += produced;
        // A codec always takes input or gives output until it is done.
        if (status == CN_OK && !done && used == 0 && produced == 0) status = CN_ERR_INTERNAL;
    }
    io_codec_close(&handle);
    return status;
}

#endif
