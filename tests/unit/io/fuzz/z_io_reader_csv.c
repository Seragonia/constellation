/* libFuzzer: the CSV reader over any bytes, with the options the first byte picks: it ends with rows or a row error,
 * every string it gives is UTF-8 of at most 1,000 bytes, every row is emitted or rejected once, and it gives back
 * every slab and temp page. */
#include "io_read.h"
#include "io_test.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

struct fuzz_call {
    struct io_test *test;
    const uint8_t *data;
    uint64_t size;
    uint8_t pick;
};

// cppcheck-suppress constParameterCallback ; io_source fixes the signature
static cn_status fuzz_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct fuzz_call *call = ctx;
    *n = 0;
    if (off >= call->size) return CN_EOF;
    // Small reads, so records cross refills.
    uint32_t give = cap < 97 ? cap : 97;
    *n = call->size - off < give ? (uint32_t)(call->size - off) : give;
    memcpy(dst, call->data + off, *n);
    return CN_OK;
}

static cn_status fuzz_reject(void *, const uint8_t *, uint32_t)
{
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
    struct io_sink rejects = {.write = fuzz_reject};
    struct io_options options = {.header = (call->pick & 1) != 0,
                                 .all_text = (call->pick & 2) != 0,
                                 .on_error = (call->pick & 4) != 0 ? IO_ON_ERROR_SKIP : IO_ON_ERROR_STOP,
                                 .reject = &rejects,
                                 .reject_limit = 5,
                                 .escape = (call->pick & 8) != 0 ? (uint32_t)'\\' : 0,
                                 .comment = (call->pick & 16) != 0 ? '#' : 0,
                                 .null_text = base_src_slice(&(cn_slice){(const uint8_t *)"NA", 2})};
    uint8_t format = (call->pick & 32) != 0 ? IO_FMT_TSV : IO_FMT_CSV;
    struct io_source src = {.read_at = fuzz_read_at, .ctx = call};
    mem_slab batch;
    CN_ASSERT(mem_slab_get(temp->ctx.runtime, temp->ctx.account, &batch) == CN_OK);
    uint32_t base = tmp_test_slabs(temp);
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &ctx, format, &options, &src, nullptr);
    while (status == CN_OK) {
        status = io_reader_next(&reader, batch.ptr);
        CN_ASSERT(tmp_test_slabs(temp) - base <= 2);
        if (status == CN_OK) check_batch(batch.ptr);
    }
    struct io_counts counts;
    io_reader_counts(&reader, &counts);
    io_reader_close(&reader);
    mem_slab_put(temp->ctx.runtime, temp->ctx.account, batch);
    exec_lobs_close(ctx.lobs);
    CN_ASSERT(status == CN_EOF || status == CN_ERR_IMPORT_CORRUPT || status == CN_ERR_IMPORT_LIMIT ||
              status == CN_ERR_UNSUPPORTED);
    CN_ASSERT(status == CN_EOF || temp->error.code == status);
    CN_ASSERT(status != CN_EOF || counts.rows_emitted + counts.rows_rejected == counts.rows_read);
    CN_ASSERT(tmp_test_balanced(temp, 0));
}

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct io_test test;
    static bool started;
    if (size < 1) return 0;
    if (!started) {
        CN_ASSERT(io_test_start(&test, 0) == CN_OK);
        started = true;
    }
    struct fuzz_call call = {.test = &test, .data = data + 1, .size = size - 1, .pick = data[0]};
    CN_ASSERT(buf_test_run(&test.base.base, 1, fuzz_body, &call));
    return 0;
}
