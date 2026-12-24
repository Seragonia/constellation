/* The private parts of io: checksums, the codec state, and the error helpers that the codecs and readers share. */
#ifndef CN_IO_INTERNAL_H
#define CN_IO_INTERNAL_H

#include "io.h"
#include "mem.h"

/* CN_ERR_CANCELLED once the statement is cancelled. */
cn_status io_cancelled(const struct run_ctx *ctx);

/* A point in time, nanos >= 0 after seconds, in units of which a second has per; false beyond an int64. */
static inline bool io_ticks(int64_t seconds, int64_t nanos, int64_t per, int64_t *ticks)
{
    int64_t part = nanos / (1000000000 / per);
    // From the second after a negative one, which cannot overflow unless the result does.
    if (seconds < 0) seconds++, part -= per;
    return !ckd_mul(ticks, seconds, per) && !ckd_add(ticks, *ticks, part);
}

/* CRC-32 (IEEE, the gzip and Parquet page checksum), continuing from crc; start with 0. */
uint32_t io_crc32(uint32_t crc, const uint8_t *bytes, size_t n);

struct io_xxh32 {
    uint32_t acc[4];
    uint32_t seed;
    uint32_t buffered;
    uint64_t total;
    uint8_t buffer[16];
};
struct io_xxh64 {
    uint64_t acc[4];
    uint64_t seed;
    uint64_t total;
    uint32_t buffered;
    uint8_t buffer[32];
};
void io_xxh32_init(struct io_xxh32 *state, uint32_t seed);
void io_xxh32_update(struct io_xxh32 *state, const uint8_t *bytes, size_t n);
uint32_t io_xxh32_final(const struct io_xxh32 *state);
void io_xxh64_init(struct io_xxh64 *state, uint64_t seed);
void io_xxh64_update(struct io_xxh64 *state, const uint8_t *bytes, size_t n);
uint64_t io_xxh64_final(const struct io_xxh64 *state);

struct io_hist_cache {
    struct run_ctx *ctx;
    mem_slab pages[64];
    uint64_t offsets[64];
    uint32_t grown;
    bool full;
};
/* Random reads of a stream through whole slabs kept on extra grant, for a history or a dictionary read out of order;
 * a null cache reads the stream itself. io_cache_close frees the slabs and empties the cache. */
cn_status io_cache_read(struct io_hist_cache *cache, struct tmp_stream *stream, uint64_t pos, uint8_t *dst, uint32_t n,
                        uint32_t *read);
void io_cache_close(struct io_hist_cache *cache);

/* The history's fields; io_hist holds them. */
struct io_hist_state {
    struct tmp_stream stream;
    uint64_t window;
    struct io_hist_cache *cache;
    bool open;
};
static_assert(sizeof(struct io_hist_state) <= IO_HIST_BYTES);

/* Sets ctx->error to code with "<reason> at byte <offset>" and the position offset; returns code. */
cn_status io_fail_at(struct run_ctx *ctx, cn_status code, uint64_t offset, const char *reason);

/* The 4 KiB pieces that a codec moves between the history and dst. */
enum : uint32_t { IO_CANCEL_EVERY = 1u << 20 };

struct io_snappy_dec {
    uint64_t declared; /* preamble length, UINT64_MAX until read */
    uint64_t literal_left;
    uint64_t copy_distance;
    uint32_t copy_left;
    uint8_t pending[5];
    uint8_t pending_len;
    uint8_t pending_need;
    uint8_t shift;
};

struct io_snappy_enc {
    mem_slab block; /* input block, then the hash table */
    mem_slab out;   /* compressed bytes waiting for dst */
    uint64_t total; /* input bytes so far */
    uint32_t block_len;
    uint32_t out_len;
    uint32_t out_pos;
    bool preamble_done;
};

struct io_lz4_dec {
    struct io_xxh32 content_xxh; /* frame: decoded bytes */
    struct io_xxh32 block_xxh;   /* frame: stored bytes of the current block */
    uint64_t literal_left;
    uint64_t match_left;
    uint64_t block_left;   /* stored bytes left in the current block, UINT64_MAX for a raw block */
    uint64_t room_left;    /* decoded bytes the block may still give (Hadoop: must give) */
    uint64_t reach_start;  /* the oldest output a match may copy */
    uint64_t frame_start;  /* output length when the frame began */
    uint64_t content_size; /* frame: declared, UINT64_MAX when absent */
    uint64_t skip_left;
    uint32_t block_max;
    uint8_t field[16];
    uint8_t field_len;
    uint8_t field_need;
    uint8_t phase;
    uint8_t seq;
    uint8_t flags;
    bool any_frame;
};

/* The zlib port: the state and window of inflate in one chunk slab, and the five pieces of deflate in five. */
struct io_gzip_state {
    mem_chunk chunk;
    void *stream; /* z_stream, allocated in the chunk */
    bool member_open;
    bool any_member;
};

struct io_zstd_dec;

struct io_codec_state {
    struct run_ctx *ctx;
    uint64_t expect_len;
    uint64_t produced;
    uint64_t consumed;
    uint64_t cancel_mark;
    uint8_t codec;
    bool decompress;
    bool done;
    bool failed;
    bool keep; /* the output stays in the history stream for io_codec_kept, never copied to dst */
    struct io_hist hist;
    union {
        struct io_snappy_dec snappy;
        struct io_snappy_enc snappy_enc;
        struct io_lz4_dec lz4;
        struct io_gzip_state gzip;
        struct io_zstd_dec *zstd; /* its state lives in its workspace slab */
    } u;
};
static_assert(sizeof(struct io_codec_state) <= IO_HANDLE_BYTES);

/* A zstd decoder that keeps its whole output in its history stream instead of giving it to dst, so that a reader holds
 * the decompressed source in temp with no buffer of its own: run it with any cap, then take the stream. */
cn_status io_codec_open_kept(struct io_codec *handle, struct run_ctx *ctx, uint8_t codec, uint64_t expect_len);
/* After done, the sealed output, which now belongs to the caller, to read with tmp_stream_read_at and to drop. */
cn_status io_codec_kept(struct io_codec *handle, struct tmp_stream *out);

/* One step of a codec: the same contract as io_codec_run, but the caller counts the input and output. */
cn_status io_snappy_decode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                           uint32_t *in_used, uint32_t *out_len, bool *done);
cn_status io_snappy_encode_open(struct io_codec_state *codec);
cn_status io_snappy_encode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                           uint32_t *in_used, uint32_t *out_len, bool *done);
void io_snappy_encode_close(struct io_codec_state *codec);
void io_lz4_open(struct io_codec_state *codec);
cn_status io_lz4_decode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                        uint32_t *in_used, uint32_t *out_len, bool *done);
cn_status io_gzip_open(struct io_codec_state *codec);
cn_status io_gzip_decode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                         uint32_t *in_used, uint32_t *out_len, bool *done);
cn_status io_gzip_encode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                         uint32_t *in_used, uint32_t *out_len, bool *done);
void io_gzip_close(struct io_codec_state *codec);
cn_status io_zstd_open(struct io_codec_state *codec);
cn_status io_zstd_decode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                         uint32_t *in_used, uint32_t *out_len, bool *done);
void io_zstd_close(struct io_codec_state *codec);

/* Reports corrupt input at the codec's current input offset. */
static inline cn_status io_codec_corrupt(struct io_codec_state *codec, const char *reason)
{
    return io_fail_at(codec->ctx, CN_ERR_IMPORT_CORRUPT, codec->consumed, reason);
}

#endif
