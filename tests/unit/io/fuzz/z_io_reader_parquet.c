/* libFuzzer: the Parquet reader over any bytes: it ends with rows or a named error, every string it gives is UTF-8 of
 * at most 1,000 bytes, it stays within its slabs, and it gives back every slab and temp page. */
#include "io_read.h"
#include "io_test.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

struct fuzz_call {
    struct io_test *test;
    const uint8_t *data;
    uint64_t size;
};

// cppcheck-suppress constParameterCallback ; io_source fixes the signature
static cn_status fuzz_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct fuzz_call *call = ctx;
    *n = 0;
    if (off >= call->size) return CN_EOF;
    uint32_t give = cap < 97 ? cap : 97;
    *n = call->size - off < give ? (uint32_t)(call->size - off) : give;
    memcpy(dst, call->data + off, *n);
    return CN_OK;
}

// cppcheck-suppress constParameterCallback ; io_source fixes the signature
static cn_status fuzz_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct fuzz_call *)ctx)->size;
    return CN_OK;
}

static void check_batch(struct exec_batch *batch)
{
    for (uint32_t row = 0; row < batch->rows; row++)
        for (uint32_t col = 1; col < batch->n_cols; col++) {
            val_ref value;
            exec_cell_get(batch, col, row, &value);
            CN_ASSERT(value.tag != FMT_TAG_LOB_REF || ((const lob_loc *)(const void *)value.u.raw)->lob.len > 1000);
            if (value.tag == FMT_TAG_STRING)
                CN_ASSERT(value.u.s.len <= FMT_INLINE_VALUE_MAX &&
                          base_utf8_check(value.u.s.ptr, value.u.s.len) == value.u.s.len);
        }
}

static void fuzz_body(void *arg, uint32_t, int *)
{
    struct fuzz_call *call = arg;
    struct tmp_test *temp = &call->test->base;
    struct exec_ctx ctx = {.run = temp->ctx};
    CN_ASSERT(exec_lobs_open(&ctx.lobs, &ctx.run) == CN_OK);
    struct io_options options = {0};
    struct io_source src = {.read_at = fuzz_read_at, .size = fuzz_size, .ctx = call};
    mem_slab batch;
    CN_ASSERT(mem_slab_get(temp->ctx.runtime, temp->ctx.account, &batch) == CN_OK);
    uint32_t base = tmp_test_slabs(temp);
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &ctx, IO_FMT_PARQUET, &options, &src, nullptr);
    while (status == CN_OK) {
        status = io_reader_next(&reader, batch.ptr);
        // With the caller's batch, 6 slabs.
        CN_ASSERT(tmp_test_slabs(temp) - base <= 5);
        if (status == CN_OK) {
            check_batch(batch.ptr);
            exec_batch_unref(ctx.lobs, batch.ptr);
        }
    }
    io_reader_close(&reader);
    mem_slab_put(temp->ctx.runtime, temp->ctx.account, batch);
    exec_lobs_close(ctx.lobs);
    CN_ASSERT(status == CN_EOF || status == CN_ERR_IMPORT_CORRUPT || status == CN_ERR_IMPORT_LIMIT ||
              status == CN_ERR_UNSUPPORTED);
    CN_ASSERT(status == CN_EOF || temp->error.code == status);
    CN_ASSERT(tmp_test_balanced(temp, 0));
}

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct io_test test;
    static bool started;
    if (!started) {
        CN_ASSERT(io_test_start(&test, 0) == CN_OK);
        started = true;
    }
    struct fuzz_call call = {.test = &test, .data = data, .size = size};
    CN_ASSERT(buf_test_run(&test.base.base, 1, fuzz_body, &call));
    return 0;
}
