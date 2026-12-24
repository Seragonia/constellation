/* gzip through the zlib port: inflate reads every member to the end of the input, with zlib's CRC-32 and ISIZE checks;
 * deflate writes one member. */
#include "io_internal.h"
#include "zlib.h"

enum : int32_t {
    GZIP_READ_BITS = 15 + 16, /* a 32 KiB window and the gzip wrapper only, so other bytes after a member are refused */
    GZIP_WRITE_BITS = 14 + 16,
    GZIP_WRITE_MEM_LEVEL = 7, /* with 14 window bits: five pieces of at most 32 KiB */
};

/* zlib names the host in the header's OS byte; the one it writes on Windows makes the written bytes the same on every
 * system. deflate only reads it. */
static gz_header gzip_header = {.os = 10};

static cn_status gzip_no_memory(struct io_codec_state *codec)
{
    return base_error_set(codec->ctx->error, CN_ERR_MEMORY_LIMIT, 0, "no memory for the gzip state");
}

cn_status io_gzip_open(struct io_codec_state *codec)
{
    struct io_gzip_state *gzip = &codec->u.gzip;
    *gzip = (struct io_gzip_state){0};
    CN_TRY(mem_chunk_init(codec->ctx->runtime, codec->ctx->account, &gzip->chunk));
    void *memory = nullptr;
    CN_TRY(mem_chunk_alloc(&gzip->chunk, sizeof(z_stream), 8, &memory));
    z_stream *strm = memory;
    *strm = (z_stream){.zalloc = mem_tp_alloc, .zfree = mem_tp_free, .opaque = &gzip->chunk};
    int ret = codec->decompress ? inflateInit2(strm, GZIP_READ_BITS)
                                : deflateInit2(strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, GZIP_WRITE_BITS,
                                               GZIP_WRITE_MEM_LEVEL, Z_DEFAULT_STRATEGY);
    if (ret == Z_OK && !codec->decompress) ret = deflateSetHeader(strm, &gzip_header);
    if (ret != Z_OK) return gzip_no_memory(codec);
    gzip->stream = strm;
    return CN_OK;
}

void io_gzip_close(struct io_codec_state *codec)
{
    struct io_gzip_state *gzip = &codec->u.gzip;
    if (gzip->stream != nullptr) (void)(codec->decompress ? inflateEnd(gzip->stream) : deflateEnd(gzip->stream));
    mem_chunk_deinit(&gzip->chunk);
    *gzip = (struct io_gzip_state){0};
}

/* Points the stream at the input and output of this call; returns the length of the input given to zlib. */
static uint32_t gzip_bind(z_stream *strm, cn_slice input, uint8_t *dst, uint32_t cap)
{
    uint32_t given = input.len < UINT32_MAX ? (uint32_t)input.len : UINT32_MAX;
    strm->next_in = input.ptr;
    strm->avail_in = given;
    strm->next_out = dst;
    strm->avail_out = cap;
    return given;
}

cn_status io_gzip_decode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                         uint32_t *in_used, uint32_t *out_len, bool *done)
{
    struct io_gzip_state *gzip = &codec->u.gzip;
    z_stream *strm = gzip->stream;
    uint32_t given = gzip_bind(strm, input, dst, cap);
    cn_status status = CN_OK;
    while (strm->avail_out > 0 && (strm->avail_in > 0 || gzip->member_open)) {
        uint32_t avail_in = strm->avail_in;
        uint32_t avail_out = strm->avail_out;
        if (avail_in > 0) gzip->member_open = true;
        int ret = inflate(strm, Z_NO_FLUSH);
        codec->consumed += avail_in - strm->avail_in;
        codec->produced += avail_out - strm->avail_out;
        if (ret == Z_STREAM_END) {
            gzip->member_open = false;
            gzip->any_member = true;
            (void)inflateReset(strm);
            continue;
        }
        if (ret == Z_DATA_ERROR) {
            status = io_codec_corrupt(codec, strm->msg != nullptr ? strm->msg : "gzip data error");
            break;
        }
        if (ret == Z_MEM_ERROR) {
            status = gzip_no_memory(codec);
            break;
        }
        if (avail_in == strm->avail_in && avail_out == strm->avail_out) break;
    }
    *in_used = given - strm->avail_in;
    *out_len = cap - strm->avail_out;
    CN_TRY(status);
    if (!in_end || *in_used < input.len) return CN_OK;
    if (gzip->member_open) {
        // Output still pending inside a member is not an end: the caller calls again with room.
        if (*out_len == cap) return CN_OK;
        return io_codec_corrupt(codec, "gzip input ends inside a member");
    }
    if (!gzip->any_member) return io_codec_corrupt(codec, "gzip input is empty");
    *done = true;
    return CN_OK;
}

cn_status io_gzip_encode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                         uint32_t *in_used, uint32_t *out_len, bool *done)
{
    z_stream *strm = codec->u.gzip.stream;
    uint32_t given = gzip_bind(strm, input, dst, cap);
    // Z_FINISH is used only once all of the last input is in this call, so a cut input is never finished early.
    int ret = deflate(strm, in_end && given == input.len ? Z_FINISH : Z_NO_FLUSH);
    *in_used = given - strm->avail_in;
    *out_len = cap - strm->avail_out;
    codec->consumed += *in_used;
    codec->produced += *out_len;
    if (ret == Z_STREAM_END) *done = true;
    // Z_BUF_ERROR only says this call could not progress; the caller sees no input taken and no output.
    if (ret == Z_OK || ret == Z_STREAM_END || ret == Z_BUF_ERROR) return CN_OK;
    return base_error_set(codec->ctx->error, CN_ERR_INTERNAL, 0, "gzip deflate failed");
}
