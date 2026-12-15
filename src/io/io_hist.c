/* Decompression history: every byte a decoder produced, in a forward temp stream read only by offset. */
#include "io_internal.h"

#include <stdio.h>

static struct io_hist_state *hist_state(struct io_hist *hist)
{
    return (struct io_hist_state *)hist->state;
}

cn_status io_fail_at(struct run_ctx *ctx, cn_status code, uint64_t offset, const char *reason)
{
    char message[160];
    snprintf(message, sizeof(message), "%s at byte %llu", reason, (unsigned long long)offset);
    base_error_set(ctx->error, code, 0, message);
    if (ctx->error != nullptr) ctx->error->position = offset;
    return code;
}

cn_status io_hist_open(struct io_hist *hist, struct run_ctx *ctx, uint64_t window)
{
    struct io_hist_state *state = hist_state(hist);
    *state = (struct io_hist_state){.window = window};
    CN_TRY(tmp_stream_create(ctx, TMP_FORWARD, &state->stream));
    state->open = true;
    return CN_OK;
}

uint64_t io_hist_length(const struct io_hist *hist)
{
    return ((const struct io_hist_state *)hist->state)->stream.length;
}

static cn_status hist_add(struct io_hist_state *state, const uint8_t *src, uint32_t n)
{
    CN_TRY(tmp_stream_append(&state->stream, (cn_slice){src, n}));
    // Whole extents more than a window behind the end are never read again.
    if (state->window != 0 && state->stream.length > state->window)
        tmp_stream_release_below(&state->stream, state->stream.length - state->window);
    return CN_OK;
}

cn_status io_hist_append(struct io_hist *hist, const uint8_t *src, uint32_t n)
{
    return n == 0 ? CN_OK : hist_add(hist_state(hist), src, n);
}

/* Kept Parquet pages can alternate distant matches within a frame. Cache complete, immutable slabs on extra grant. */
static cn_status hist_read(struct io_hist_state *state, uint64_t pos, uint8_t *dst, uint32_t n, uint32_t *read)
{
    struct io_hist_cache *cache = state->cache;
    uint64_t start = pos - pos % MEM_SLAB_BYTES;
    if (cache == nullptr || state->stream.length - pos <= MEM_SLAB_BYTES)
        return tmp_stream_read_at(&state->stream, pos, dst, n, read);
    uint64_t i = start / MEM_SLAB_BYTES % (sizeof cache->pages / sizeof cache->pages[0]);
    mem_slab *page = &cache->pages[i];
    if (page->ptr == nullptr) {
        struct run_ctx *ctx = cache->ctx;
        // The cache lives only for zstd_pages. Leave room for the decoder and stream windows.
        if (!cache->full) {
            bool grow = mem_grant_of(ctx->runtime, ctx->account) <= mem_used_of(ctx->runtime, ctx->account) + 8;
            if (!grow || mem_grant_grow(ctx->runtime, ctx->account, 1)) {
                if (mem_slab_get(ctx->runtime, ctx->account, page) == CN_OK)
                    cache->grown += grow;
                else if (grow)
                    (void)mem_grant_shrink(ctx->runtime, ctx->account, 1);
            }
        }
        if (page->ptr == nullptr) {
            cache->full = true;
            return tmp_stream_read_at(&state->stream, pos, dst, n, read);
        }
        cache->offsets[i] = UINT64_MAX;
    }
    if (cache->offsets[i] != start) {
        uint32_t got = 0;
        CN_TRY(tmp_stream_read_at(&state->stream, start, page->ptr, MEM_SLAB_BYTES, &got));
        if (got != MEM_SLAB_BYTES) return CN_ERR_CORRUPT_TEMP;
        cache->offsets[i] = start;
    }
    uint32_t offset = (uint32_t)(pos - start);
    *read = n < MEM_SLAB_BYTES - offset ? n : MEM_SLAB_BYTES - offset;
    memcpy(dst, (const uint8_t *)page->ptr + offset, *read);
    return CN_OK;
}

cn_status io_hist_copy(struct io_hist *hist, uint64_t distance, uint32_t n, uint8_t *dst)
{
    struct io_hist_state *state = hist_state(hist);
    uint64_t length = state->stream.length;
    if (distance == 0 || distance > length || (state->window != 0 && distance > state->window))
        return base_error_set(state->stream.ctx.error, CN_ERR_IMPORT_CORRUPT, 0, "match distance out of range");
    if (n == 0) return CN_OK;
    // The first period comes from the history; a longer match repeats it, as an overlapping copy does.
    uint32_t first = distance < n ? (uint32_t)distance : n;
    for (uint32_t got = 0; got < first;) {
        uint32_t read = 0;
        CN_TRY(hist_read(state, length - distance + got, dst + got, first - got, &read));
        CN_ASSERT(read > 0);
        got += read;
    }
    for (uint32_t i = first; i < n; i++) dst[i] = dst[i - first];
    return hist_add(state, dst, n);
}

void io_hist_close(struct io_hist *hist)
{
    struct io_hist_state *state = hist_state(hist);
    if (state->open) tmp_stream_drop(&state->stream);
    struct io_hist_cache *cache = state->cache;
    if (cache != nullptr) {
        struct run_ctx *ctx = cache->ctx;
        for (uint32_t i = 0; i < sizeof cache->pages / sizeof cache->pages[0]; i++) {
            if (cache->pages[i].ptr == nullptr) continue;
            mem_slab_put(ctx->runtime, ctx->account, cache->pages[i]);
        }
        if (cache->grown) (void)mem_grant_shrink(ctx->runtime, ctx->account, cache->grown);
    }
    *state = (struct io_hist_state){0};
}
