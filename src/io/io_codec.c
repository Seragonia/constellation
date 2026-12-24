/* The codec handle: dispatch, declared sizes, cancellation and the sticky failure of every codec. */
#include "io_internal.h"

#include <stdio.h>

cn_status io_cancelled(const struct run_ctx *ctx)
{
    if (ctx->cancel == nullptr || atomic_load_explicit(ctx->cancel, memory_order_relaxed) == 0) return CN_OK;
    return base_error_set(ctx->error, CN_ERR_CANCELLED, 0, "cancelled");
}

static struct io_codec_state *codec_state(struct io_codec *handle)
{
    return (struct io_codec_state *)handle->state;
}

bool io_codec_available(uint8_t codec, bool decompress)
{
    switch (codec) {
    case IO_CODEC_NONE:
    case IO_CODEC_SNAPPY:
    case IO_CODEC_GZIP: return true;
    case IO_CODEC_ZSTD:
    case IO_CODEC_LZ4_HADOOP:
    case IO_CODEC_LZ4_RAW:
    case IO_CODEC_LZ4_FRAME: return decompress;
    default: return false;
    }
}

static const char *codec_name(uint8_t codec)
{
    static const char *const names[] = {"none", "SNAPPY", "GZIP",    "LZO",      "BROTLI",
                                        "LZ4",  "ZSTD",   "LZ4_RAW", "LZ4_FRAME"};
    return codec < sizeof(names) / sizeof(names[0]) ? names[codec] : "unknown";
}

cn_status io_codec_open(struct io_codec *handle, struct run_ctx *ctx, uint8_t codec, bool decompress,
                        uint64_t expect_len)
{
    struct io_codec_state *state = codec_state(handle);
    *state = (struct io_codec_state){
        .ctx = ctx, .expect_len = expect_len, .codec = codec, .decompress = decompress, .cancel_mark = IO_CANCEL_EVERY};
    if (!io_codec_available(codec, decompress)) {
        char message[96];
        snprintf(message, sizeof(message), "codec %s is not available in this build for %s", codec_name(codec),
                 decompress ? "reading" : "writing");
        state->failed = true;
        return base_error_set(ctx->error, CN_ERR_UNSUPPORTED, 0, message);
    }
    cn_status status = CN_OK;
    switch (codec) {
    case IO_CODEC_SNAPPY:
        if (!decompress) {
            status = io_snappy_encode_open(state);
            break;
        }
        state->u.snappy.declared = UINT64_MAX;
        status = io_hist_open(&state->hist, ctx, 0);
        break;
    case IO_CODEC_LZ4_HADOOP:
    case IO_CODEC_LZ4_RAW:
    case IO_CODEC_LZ4_FRAME:
        io_lz4_open(state);
        status = io_hist_open(&state->hist, ctx, 65535);
        break;
    case IO_CODEC_GZIP: status = io_gzip_open(state); break;
    case IO_CODEC_ZSTD: status = io_zstd_open(state); break;
    default: break;
    }
    state->failed = status != CN_OK;
    return status;
}

cn_status io_codec_open_kept(struct io_codec *handle, struct run_ctx *ctx, uint8_t codec, uint64_t expect_len)
{
    CN_ASSERT(codec == IO_CODEC_ZSTD);
    struct io_codec_state *state = codec_state(handle);
    *state = (struct io_codec_state){.ctx = ctx,
                                     .expect_len = expect_len,
                                     .codec = codec,
                                     .decompress = true,
                                     .keep = true,
                                     .cancel_mark = IO_CANCEL_EVERY};
    cn_status status = io_zstd_open(state);
    state->failed = status != CN_OK;
    return status;
}

cn_status io_codec_kept(struct io_codec *handle, struct tmp_stream *out)
{
    struct io_codec_state *state = codec_state(handle);
    CN_ASSERT(state->keep && state->done);
    struct tmp_stream *stream = &((struct io_hist_state *)state->hist.state)->stream;
    CN_TRY(tmp_stream_seal(stream));
    *out = *stream;
    *stream = (struct tmp_stream){0};
    return CN_OK;
}

static cn_status codec_copy(struct io_codec_state *state, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                            uint32_t *in_used, uint32_t *out_len, bool *done)
{
    uint32_t n = input.len < cap ? (uint32_t)input.len : cap;
    memcpy(dst, input.ptr, n);
    *in_used = *out_len = n;
    state->consumed += n;
    state->produced += n;
    *done = in_end && n == input.len;
    return CN_OK;
}

static cn_status codec_step(struct io_codec_state *state, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                            uint32_t *in_used, uint32_t *out_len, bool *done)
{
    switch (state->codec) {
    case IO_CODEC_SNAPPY:
        return state->decompress ? io_snappy_decode(state, input, in_end, dst, cap, in_used, out_len, done)
                                 : io_snappy_encode(state, input, in_end, dst, cap, in_used, out_len, done);
    case IO_CODEC_LZ4_HADOOP:
    case IO_CODEC_LZ4_RAW:
    case IO_CODEC_LZ4_FRAME: return io_lz4_decode(state, input, in_end, dst, cap, in_used, out_len, done);
    case IO_CODEC_GZIP:
        return state->decompress ? io_gzip_decode(state, input, in_end, dst, cap, in_used, out_len, done)
                                 : io_gzip_encode(state, input, in_end, dst, cap, in_used, out_len, done);
    case IO_CODEC_ZSTD: return io_zstd_decode(state, input, in_end, dst, cap, in_used, out_len, done);
    default: return codec_copy(state, input, in_end, dst, cap, in_used, out_len, done);
    }
}

cn_status io_codec_run(struct io_codec *handle, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                       uint32_t *in_used, uint32_t *out_len, bool *done)
{
    struct io_codec_state *state = codec_state(handle);
    *in_used = *out_len = 0;
    *done = false;
    CN_ASSERT(!state->failed && cap > 0);
    if (state->done) {
        *done = true;
        return input.len == 0 ? CN_OK : io_codec_corrupt(state, "bytes after the end of the compressed data");
    }
    cn_status status = codec_step(state, input, in_end, dst, cap, in_used, out_len, done);
    // An encoder checks its declared input length itself.
    if (status == CN_OK && state->expect_len != UINT64_MAX && state->decompress) {
        if (state->produced > state->expect_len)
            status = io_codec_corrupt(state, "output longer than the declared size");
        else if (*done && state->produced != state->expect_len)
            status = io_codec_corrupt(state, "output shorter than the declared size");
    }
    if (status == CN_OK && state->produced >= state->cancel_mark) {
        state->cancel_mark = state->produced + IO_CANCEL_EVERY;
        status = io_cancelled(state->ctx);
    }
    state->failed = status != CN_OK;
    state->done = status == CN_OK && *done;
    if (status != CN_OK) *done = false;
    return status;
}

void io_codec_close(struct io_codec *handle)
{
    struct io_codec_state *state = codec_state(handle);
    if (state->ctx == nullptr) return;
    switch (state->codec) {
    case IO_CODEC_SNAPPY:
        if (!state->decompress) io_snappy_encode_close(state);
        break;
    case IO_CODEC_GZIP: io_gzip_close(state); break;
    case IO_CODEC_ZSTD: io_zstd_close(state); break;
    default: break;
    }
    io_hist_close(&state->hist);
    *state = (struct io_codec_state){0};
}
