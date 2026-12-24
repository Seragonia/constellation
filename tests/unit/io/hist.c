/* The decompression history: refused distances, overlapping copies, and copies from extents that were written out to
 * disk. */
#include "io_test.h"

static void hist_bounds_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static uint8_t piece[70000];
    static uint8_t want[70000];
    struct io_hist hist;
    CN_CHECK(io_hist_open(&hist, &test->base.ctx, 1000) == CN_OK);
    uint8_t out[16];
    CN_CHECK(io_hist_copy(&hist, 1, 1, out) == CN_ERR_IMPORT_CORRUPT); // nothing produced yet
    for (uint32_t i = 0; i < 100; i++) piece[i] = (uint8_t)i;
    CN_CHECK(io_hist_append(&hist, piece, 100) == CN_OK);
    CN_CHECK(io_hist_copy(&hist, 0, 1, out) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strcmp(test->base.error.message, "match distance out of range") == 0);
    CN_CHECK(io_hist_copy(&hist, 101, 1, out) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(io_hist_length(&hist) == 100);
    // All lengths <= 3 times the distance repeat the last distance bytes.
    for (uint32_t distance = 1; distance <= 5; distance++) {
        for (uint32_t count = 1; count <= 3 * distance; count++) {
            uint64_t before = io_hist_length(&hist);
            uint8_t tail[5];
            CN_CHECK(tmp_stream_read_at(&((struct io_hist_state *)hist.state)->stream, before - distance, tail,
                                        distance, &(uint32_t){0}) == CN_OK);
            CN_CHECK(io_hist_copy(&hist, distance, count, out) == CN_OK);
            for (uint32_t i = 0; i < count; i++) CN_CHECK(out[i] == tail[i % distance]);
            CN_CHECK(io_hist_length(&hist) == before + count);
        }
    }
    // Past the window, though produced.
    for (uint32_t i = 0; i < 2000; i++) piece[i] = (uint8_t)(i * 13);
    CN_CHECK(io_hist_append(&hist, piece, 2000) == CN_OK);
    CN_CHECK(io_hist_copy(&hist, 1001, 1, out) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(io_hist_copy(&hist, 1000, 1, out) == CN_OK && out[0] == piece[1000]);
    io_hist_close(&hist);
    CN_CHECK(tmp_test_balanced(&test->base, 0));

    // No window: a copy from the first extent, long gone to disk, split across that extent and the next.
    CN_CHECK(io_hist_open(&hist, &test->base.ctx, 0) == CN_OK);
    uint64_t total = 0;
    for (uint32_t round = 0; round < 5; round++) {
        for (uint32_t i = 0; i < sizeof(piece); i++) piece[i] = tmp_test_byte(9, total + i);
        CN_CHECK(io_hist_append(&hist, piece, sizeof(piece)) == CN_OK);
        total += sizeof(piece);
    }
    uint64_t from = TMP_PAYLOAD_BYTES - 100;
    for (uint32_t i = 0; i < 300; i++) want[i] = tmp_test_byte(9, from + i);
    CN_CHECK(io_hist_copy(&hist, total - from, 300, piece) == CN_OK);
    CN_CHECK(memcmp(piece, want, 300) == 0);
    CN_CHECK(io_hist_length(&hist) == total + 300);
    struct io_hist_cache cache = {.ctx = &test->base.ctx};
    uint32_t grant = mem_grant_of(cache.ctx->runtime, cache.ctx->account);
    uint32_t used = mem_used_of(cache.ctx->runtime, cache.ctx->account);
    struct io_hist_state *state = (struct io_hist_state *)hist.state;
    state->cache = &cache;
    for (uint32_t i = 0; i < 6; i++) {
        uint64_t pos = (i % 2) * MEM_SLAB_BYTES + 5;
        uint64_t before = state->stream.cache.ordinal;
        CN_CHECK(io_hist_copy(&hist, io_hist_length(&hist) - pos, 8, out) == CN_OK);
        for (uint32_t k = 0; k < 8; k++) CN_CHECK(out[k] == tmp_test_byte(9, pos + k));
        if (i >= 2) CN_CHECK(state->stream.cache.ordinal == before);
    }
    if (grant >= used + 12) CN_CHECK(mem_grant_of(cache.ctx->runtime, cache.ctx->account) == grant);
    io_hist_close(&hist);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_hist_bounds)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, hist_bounds_body, &test));
    io_test_stop(&test);
}
