/* CSV and TSV ranges for parallel parsing: one scan from the start finds record boundaries with the quote state. */
#include "io_csv.h"

struct io_split_state {
    struct run_ctx *ctx;
    struct io_source *src;
    struct io_csv_dialect dialect;
    mem_slab window;
    uint64_t window_start;
    uint32_t window_len;
    uint64_t size;
    uint64_t pos;
    uint64_t records;
    uint64_t range_bytes;
    bool whole; /* one range: an encoding the byte scan cannot read */
};
static_assert(sizeof(struct io_split_state) <= IO_HANDLE_BYTES);

static struct io_split_state *split_state(struct io_splitter *splitter)
{
    return (struct io_split_state *)splitter->state;
}

cn_status io_split_open(struct io_splitter *splitter, struct run_ctx *ctx, uint8_t format, const struct io_options *options,
                        struct io_source *src, uint64_t range_bytes)
{
    struct io_split_state *state = split_state(splitter);
    *state = (struct io_split_state){.ctx = ctx, .src = src, .range_bytes = range_bytes > 0 ? range_bytes : 1};
    CN_ASSERT(src->read_at != nullptr && src->size != nullptr);
    CN_TRY(io_csv_dialect_from(options, format, &state->dialect, ctx->error));
    state->whole = options->encoding == IO_ENC_UTF16LE || options->encoding == IO_ENC_UTF16BE;
    CN_TRY(src->size(src->ctx, &state->size));
    return mem_slab_get(ctx->runtime, ctx->account, &state->window);
}

/* Fills the window from pos, as far as the slab and the source go. */
static cn_status split_fill(struct io_split_state *state)
{
    state->window_start = state->pos;
    state->window_len = 0;
    uint64_t left = state->size - state->pos;
    uint32_t want = left < MEM_SLAB_BYTES ? (uint32_t)left : MEM_SLAB_BYTES;
    while (state->window_len < want) {
        uint32_t got = 0;
        cn_status status =
            state->src->read_at(state->src->ctx, state->pos + state->window_len,
                                (uint8_t *)state->window.ptr + state->window_len, want - state->window_len, &got);
        if (status == CN_EOF || (status == CN_OK && got == 0))
            return io_fail_at(state->ctx, CN_ERR_IMPORT_CORRUPT, state->pos + state->window_len,
                              "source shorter than its size");
        CN_TRY(status);
        state->window_len += got;
    }
    return CN_OK;
}

cn_status io_split_next(struct io_splitter *splitter, struct io_range *out)
{
    struct io_split_state *state = split_state(splitter);
    if (state->pos >= state->size) return CN_EOF;
    *out = (struct io_range){.begin = state->pos, .first_record = state->records};
    if (state->pos == 0 && !state->whole) {
        CN_TRY(split_fill(state));
        const uint8_t *bytes = state->window.ptr;
        if (state->window_len >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) state->pos = 3;
    }
    uint64_t target = state->range_bytes < state->size - out->begin ? out->begin + state->range_bytes : state->size;
    while (!state->whole && state->pos < target) {
        uint64_t window_end = state->window_start + state->window_len;
        if (state->pos < state->window_start || state->pos >= window_end) {
            CN_TRY(split_fill(state));
            window_end = state->window_start + state->window_len;
        }
        uint32_t offset = (uint32_t)(state->pos - state->window_start);
        uint32_t len = 0;
        const char *reason = nullptr;
        uint8_t found = io_csv_find(&state->dialect, (const uint8_t *)state->window.ptr + offset,
                                    state->window_len - offset, window_end == state->size, &len, &reason);
        if (found == IO_CSV_BAD) return io_fail_at(state->ctx, CN_ERR_IMPORT_CORRUPT, state->pos + len, reason);
        if (found == IO_CSV_MORE) {
            // A record longer than the window: the rest of the source is one range, its reader spills the record.
            if (offset == 0) break;
            CN_TRY(split_fill(state));
            continue;
        }
        if (found == IO_CSV_RECORD) state->records++;
        state->pos += len;
    }
    if (state->whole || state->pos < target) state->pos = state->size;
    out->end = state->pos;
    return CN_OK;
}

void io_split_close(struct io_splitter *splitter)
{
    struct io_split_state *state = split_state(splitter);
    if (state->ctx == nullptr) return;
    if (state->window.ptr != nullptr) mem_slab_put(state->ctx->runtime, state->ctx->account, state->window);
    *state = (struct io_split_state){0};
}
