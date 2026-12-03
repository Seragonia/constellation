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
        CN_TRY(tmp_stream_read_at(&state->stream, length - distance + got, dst + got, first - got, &read));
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
    *state = (struct io_hist_state){0};
}
