/* A seekable view of any source: the source itself when it reads at offsets, else its bytes copied into temp. */
#include "io_internal.h"

struct io_seekable_state {
    struct run_ctx *ctx;
    struct io_source source;
    struct tmp_stream copy;
    mem_slab buffer; /* one step's bytes, held only while copying */
    uint64_t pos;    /* of the sequential reads through the view */
    bool copying;
    bool copied;
};
static_assert(sizeof(struct io_seekable_state) <= IO_HANDLE_BYTES);

static struct io_seekable_state *seekable_state(struct io_seekable *seekable)
{
    return (struct io_seekable_state *)seekable->state;
}

// cppcheck-suppress constParameterPointer ; io.h fixes the signature
cn_status io_seekable_open(struct io_seekable *seekable, struct run_ctx *ctx, struct io_source *source)
{
    struct io_seekable_state *state = seekable_state(seekable);
    *state = (struct io_seekable_state){.ctx = ctx, .source = *source};
    if (source->read_at != nullptr) return CN_OK;
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &state->buffer));
    state->copying = true;
    return tmp_stream_create(ctx, TMP_REWINDABLE, &state->copy);
}

cn_status io_seekable_step(struct io_seekable *seekable, bool *done)
{
    struct io_seekable_state *state = seekable_state(seekable);
    *done = !state->copying;
    if (*done) return CN_OK;
    uint32_t n = 0;
    cn_status status = state->source.read(state->source.ctx, state->buffer.ptr, MEM_SLAB_BYTES, &n);
    if (status == CN_EOF) {
        CN_TRY(tmp_stream_seal(&state->copy));
        mem_slab_put(state->ctx->runtime, state->ctx->account, state->buffer);
        state->buffer = (mem_slab){0};
        state->copying = false;
        state->copied = true;
        *done = true;
        return CN_OK;
    }
    CN_TRY(status);
    return tmp_stream_append(&state->copy, (cn_slice){state->buffer.ptr, n});
}

static cn_status copy_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct io_seekable_state *state = ctx;
    *n = 0;
    if (off >= state->copy.length) return CN_EOF;
    return tmp_stream_read_at(&state->copy, off, dst, cap, n);
}

static cn_status copy_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct io_seekable_state *state = ctx;
    cn_status status = copy_read_at(ctx, state->pos, dst, cap, n);
    state->pos += *n;
    return status;
}

// cppcheck-suppress constParameterCallback ; io_source fixes the signature
static cn_status copy_size(void *ctx, uint64_t *bytes)
{
    const struct io_seekable_state *state = ctx;
    *bytes = state->copy.length;
    return CN_OK;
}

/* The copy has no close of its own: io_seekable_close drops it. */
static void copy_close(void *) {}

void io_seekable_source(struct io_seekable *seekable, struct io_source *out)
{
    struct io_seekable_state *state = seekable_state(seekable);
    CN_ASSERT(!state->copying);
    if (!state->copied) {
        *out = state->source;
        return;
    }
    *out = (struct io_source){.read = copy_read,
                              .read_at = copy_read_at,
                              .size = copy_size,
                              .close = copy_close,
                              .ctx = state,
                              .ordinal = state->source.ordinal};
}

void io_seekable_close(struct io_seekable *seekable)
{
    struct io_seekable_state *state = seekable_state(seekable);
    if (state->ctx == nullptr) return;
    if (state->buffer.ptr != nullptr) mem_slab_put(state->ctx->runtime, state->ctx->account, state->buffer);
    tmp_stream_drop(&state->copy);
    *state = (struct io_seekable_state){0};
}
