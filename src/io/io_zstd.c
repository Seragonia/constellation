/* zstd frames: headers, raw and RLE blocks here; each compressed block is staged in a temp stream and decoded by the
 * ported block decoder into io_hist, then handed to dst from the history. */
#include "io_internal.h"
#include "zstd_block.h"

enum : uint8_t {
    ZPHASE_MAGIC,
    ZPHASE_SKIP_SIZE,
    ZPHASE_SKIP,
    ZPHASE_DESCRIPTOR,
    ZPHASE_FRAME_HEADER,
    ZPHASE_BLOCK_HEADER,
    ZPHASE_RAW,
    ZPHASE_RLE,
    ZPHASE_STAGE,
    ZPHASE_CHECKSUM,
};
enum : uint32_t { ZSTD_SCRATCH_BYTES = 4096, ZSTD_MAGIC = 0xFD2FB528u };

struct io_zstd_dec {
    struct zstd_frame_tables tables;
    struct tmp_stream block;
    struct io_xxh64 xxh;
    mem_slab slab;
    uint64_t drain_pos;   /* history offset of the next byte for dst */
    uint64_t frame_start; /* history length when the frame began */
    uint64_t block_start; /* history length when the block began */
    uint64_t window;
    uint64_t content_size; /* UINT64_MAX when absent */
    uint64_t skip_left;
    uint32_t block_left;
    uint32_t block_size;
    uint32_t block_max;
    uint8_t field[16];
    uint8_t field_len;
    uint8_t field_need;
    uint8_t phase;
    uint8_t descriptor;
    bool last_block;
    bool block_open;
    bool any_frame;
    uint8_t scratch[ZSTD_SCRATCH_BYTES];
};
static_assert(sizeof(struct io_zstd_dec) <= MEM_SLAB_BYTES);

static void field_next(struct io_zstd_dec *dec, uint8_t phase, uint8_t need)
{
    dec->phase = phase;
    dec->field_len = 0;
    dec->field_need = need;
}

static uint64_t rd_le(const uint8_t *bytes, uint32_t n)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < n; i++) value |= (uint64_t)bytes[i] << (8 * i);
    return value;
}

cn_status io_zstd_open(struct io_codec_state *codec)
{
    mem_slab slab;
    CN_TRY(mem_slab_get(codec->ctx->runtime, codec->ctx->account, &slab));
    struct io_zstd_dec *dec = slab.ptr;
    memset(dec, 0, sizeof(*dec));
    dec->slab = slab;
    field_next(dec, ZPHASE_MAGIC, 4);
    codec->u.zstd = dec;
    return io_hist_open(&codec->hist, codec->ctx, codec->keep ? 0 : ZSTD_BLOCK_MAX);
}

void io_zstd_close(struct io_codec_state *codec)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    if (dec == nullptr) return;
    tmp_stream_drop(&dec->block);
    mem_slab_put(codec->ctx->runtime, codec->ctx->account, dec->slab);
    codec->u.zstd = nullptr;
}

/* Output of a frame goes to the history and the content checksum. */
static cn_status produce(struct io_codec_state *codec, const uint8_t *bytes, uint32_t n)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    if (io_hist_length(&codec->hist) - dec->block_start + n > dec->block_max)
        return io_codec_corrupt(codec, "zstd block output above its maximum");
    io_xxh64_update(&dec->xxh, bytes, n);
    return io_hist_append(&codec->hist, bytes, n);
}

static int block_fetch(void *ctx, uint32_t offset, uint8_t *dst, uint32_t n)
{
    struct io_codec_state *codec = ctx;
    for (uint32_t got = 0; got < n;) {
        uint32_t read = 0;
        cn_status status = tmp_stream_read_at(&codec->u.zstd->block, offset + got, dst + got, n - got, &read);
        if (status != CN_OK) return (int)status;
        got += read;
    }
    return 0;
}

static int block_literals(void *ctx, const uint8_t *bytes, uint32_t n)
{
    return (int)produce(ctx, bytes, n);
}

static int block_match(void *ctx, uint64_t offset, uint32_t length)
{
    struct io_codec_state *codec = ctx;
    struct io_zstd_dec *dec = codec->u.zstd;
    uint64_t produced = io_hist_length(&codec->hist) - dec->frame_start;
    if (offset == 0 || offset > produced || offset > dec->window)
        return (int)io_codec_corrupt(codec, "zstd match offset out of range");
    if (io_hist_length(&codec->hist) - dec->block_start + length > dec->block_max)
        return (int)io_codec_corrupt(codec, "zstd block output above its maximum");
    for (uint32_t done = 0; done < length;) {
        uint32_t piece = length - done < ZSTD_SCRATCH_BYTES ? length - done : ZSTD_SCRATCH_BYTES;
        cn_status status = io_hist_copy(&codec->hist, offset, piece, dec->scratch);
        if (status != CN_OK) return (int)status;
        io_xxh64_update(&dec->xxh, dec->scratch, piece);
        done += piece;
    }
    return 0;
}

static cn_status decode_staged_block(struct io_codec_state *codec)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    CN_TRY(tmp_stream_seal(&dec->block));
    const struct zstd_block_io calls = {block_fetch, block_literals, block_match, codec};
    int result = zstd_block_decode(&dec->tables, &calls, dec->block_size);
    tmp_stream_drop(&dec->block);
    dec->block_open = false;
    if (result == ZSTD_CORRUPT) return io_codec_corrupt(codec, dec->tables.message);
    return (cn_status)result;
}

static cn_status frame_header(struct io_codec_state *codec)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    uint8_t descriptor = dec->descriptor;
    uint32_t fcs_flag = descriptor >> 6;
    bool single = (descriptor >> 5) & 1;
    uint32_t dict_bytes = (uint32_t[]){0, 1, 2, 4}[descriptor & 3];
    uint32_t fcs_bytes = single || fcs_flag != 0 ? (uint32_t[]){1, 2, 4, 8}[fcs_flag] : 0;
    const uint8_t *bytes = dec->field;
    dec->window = 0;
    if (!single) {
        uint32_t exponent = *bytes >> 3;
        uint64_t base = (uint64_t)1 << (10 + exponent);
        dec->window = base + base / 8 * (*bytes & 7);
        bytes++;
    }
    if (rd_le(bytes, dict_bytes) != 0)
        return io_fail_at(codec->ctx, CN_ERR_UNSUPPORTED, codec->consumed, "zstd frame needs a dictionary");
    bytes += dict_bytes;
    dec->content_size = UINT64_MAX;
    if (fcs_bytes != 0) dec->content_size = rd_le(bytes, fcs_bytes) + (fcs_bytes == 2 ? 256 : 0);
    if (single) dec->window = dec->content_size;
    dec->block_max = dec->window < ZSTD_BLOCK_MAX ? (uint32_t)dec->window : ZSTD_BLOCK_MAX;
    // Undrained output of one block always stays in reach: the history keeps at least a block; a kept output all.
    if (!codec->keep)
        ((struct io_hist_state *)codec->hist.state)->window =
            dec->window > ZSTD_BLOCK_MAX ? dec->window : ZSTD_BLOCK_MAX;
    dec->frame_start = io_hist_length(&codec->hist);
    io_xxh64_init(&dec->xxh, 0);
    zstd_frame_reset(&dec->tables);
    field_next(dec, ZPHASE_BLOCK_HEADER, 3);
    return CN_OK;
}

static cn_status frame_end(struct io_codec_state *codec)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    if (dec->content_size != UINT64_MAX && io_hist_length(&codec->hist) - dec->frame_start != dec->content_size)
        return io_codec_corrupt(codec, "zstd frame content size mismatch");
    field_next(dec, ZPHASE_MAGIC, 4);
    return CN_OK;
}

static cn_status block_done(struct io_codec_state *codec)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    if (!dec->last_block) {
        field_next(dec, ZPHASE_BLOCK_HEADER, 3);
        return CN_OK;
    }
    if ((dec->descriptor >> 2) & 1) {
        field_next(dec, ZPHASE_CHECKSUM, 4);
        return CN_OK;
    }
    return frame_end(codec);
}

static cn_status block_header(struct io_codec_state *codec)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    uint32_t header = (uint32_t)rd_le(dec->field, 3);
    dec->last_block = header & 1;
    uint32_t type = (header >> 1) & 3;
    dec->block_size = header >> 3;
    dec->block_left = dec->block_size;
    dec->block_start = io_hist_length(&codec->hist);
    if (type == 3) return io_codec_corrupt(codec, "zstd reserved block type");
    if (dec->block_size > dec->block_max) return io_codec_corrupt(codec, "zstd block above its maximum size");
    if (type == 0) {
        dec->phase = ZPHASE_RAW;
    } else if (type == 1) {
        field_next(dec, ZPHASE_RLE, 1);
    } else {
        if (dec->block_size == 0) return io_codec_corrupt(codec, "zstd compressed block is empty");
        CN_TRY(tmp_stream_create(codec->ctx, TMP_REWINDABLE, &dec->block));
        dec->block_open = true;
        dec->phase = ZPHASE_STAGE;
    }
    return dec->phase == ZPHASE_RAW && dec->block_size == 0 ? block_done(codec) : CN_OK;
}

/* One step of the current phase; progress false when it waits for input. */
static cn_status zstd_phase(struct io_codec_state *codec, cn_slice input, uint32_t *used, bool *progress)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    uint64_t avail = input.len - *used;
    const uint8_t *next = input.ptr + *used;
    *progress = true;
    if (dec->phase == ZPHASE_RAW || dec->phase == ZPHASE_STAGE || dec->phase == ZPHASE_SKIP) {
        uint64_t left = dec->phase == ZPHASE_SKIP ? dec->skip_left : dec->block_left;
        uint32_t n = (uint32_t)(avail < left ? avail : left);
        if (n > ZSTD_SCRATCH_BYTES) n = ZSTD_SCRATCH_BYTES;
        *progress = n > 0 || left == 0;
        if (dec->phase == ZPHASE_RAW) CN_TRY(produce(codec, next, n));
        if (dec->phase == ZPHASE_STAGE) CN_TRY(tmp_stream_append(&dec->block, (cn_slice){next, n}));
        *used += n;
        codec->consumed += n;
        if (dec->phase == ZPHASE_SKIP) {
            dec->skip_left -= n;
            if (dec->skip_left == 0) field_next(dec, ZPHASE_MAGIC, 4);
            return CN_OK;
        }
        dec->block_left -= n;
        if (dec->block_left > 0) return CN_OK;
        if (dec->phase == ZPHASE_STAGE) CN_TRY(decode_staged_block(codec));
        return block_done(codec);
    }
    while (dec->field_len < dec->field_need && *used < input.len) {
        dec->field[dec->field_len++] = input.ptr[(*used)++];
        codec->consumed++;
    }
    if (dec->field_len < dec->field_need) {
        *progress = false;
        return CN_OK;
    }
    switch (dec->phase) {
    case ZPHASE_MAGIC: {
        uint32_t magic = (uint32_t)rd_le(dec->field, 4);
        if ((magic & 0xFFFFFFF0u) == 0x184D2A50u) {
            field_next(dec, ZPHASE_SKIP_SIZE, 4);
            return CN_OK;
        }
        if (magic != ZSTD_MAGIC) return io_codec_corrupt(codec, "zstd frame magic expected");
        dec->any_frame = true;
        field_next(dec, ZPHASE_DESCRIPTOR, 1);
        return CN_OK;
    }
    case ZPHASE_SKIP_SIZE:
        dec->skip_left = rd_le(dec->field, 4);
        dec->phase = ZPHASE_SKIP;
        return CN_OK;
    case ZPHASE_DESCRIPTOR: {
        uint8_t descriptor = dec->field[0];
        if ((descriptor >> 3) & 1) return io_codec_corrupt(codec, "zstd frame reserved bit set");
        dec->descriptor = descriptor;
        bool single = (descriptor >> 5) & 1;
        uint32_t fcs_flag = descriptor >> 6;
        uint32_t need = (single ? 0 : 1) + (uint32_t[]){0, 1, 2, 4}[descriptor & 3] +
                        (single || fcs_flag != 0 ? (uint32_t[]){1, 2, 4, 8}[fcs_flag] : 0);
        field_next(dec, ZPHASE_FRAME_HEADER, (uint8_t)need);
        return need == 0 ? frame_header(codec) : CN_OK;
    }
    case ZPHASE_FRAME_HEADER: return frame_header(codec);
    case ZPHASE_BLOCK_HEADER: return block_header(codec);
    case ZPHASE_RLE: {
        memset(dec->scratch, dec->field[0], ZSTD_SCRATCH_BYTES);
        for (uint32_t left = dec->block_size; left > 0;) {
            uint32_t n = left < ZSTD_SCRATCH_BYTES ? left : ZSTD_SCRATCH_BYTES;
            CN_TRY(produce(codec, dec->scratch, n));
            left -= n;
        }
        return block_done(codec);
    }
    default:
        if (rd_le(dec->field, 4) != (io_xxh64_final(&dec->xxh) & 0xFFFFFFFFu))
            return io_codec_corrupt(codec, "zstd content checksum mismatch");
        return frame_end(codec);
    }
}

cn_status io_zstd_decode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                         uint32_t *in_used, uint32_t *out_len, bool *done)
{
    struct io_zstd_dec *dec = codec->u.zstd;
    uint32_t used = 0;
    uint32_t out = 0;
    cn_status status = CN_OK;
    for (bool progress = true; status == CN_OK;) {
        struct io_hist_state *hist = (struct io_hist_state *)codec->hist.state;
        if (codec->keep) {
            codec->produced += hist->stream.length - dec->drain_pos;
            dec->drain_pos = hist->stream.length;
        }
        while (dec->drain_pos < hist->stream.length && out < cap) {
            uint64_t left = hist->stream.length - dec->drain_pos;
            uint32_t want = left < cap - out ? (uint32_t)left : cap - out;
            uint32_t got = 0;
            status = tmp_stream_read_at(&hist->stream, dec->drain_pos, dst + out, want, &got);
            if (status != CN_OK) break;
            dec->drain_pos += got;
            out += got;
            codec->produced += got;
        }
        if (status != CN_OK || dec->drain_pos < hist->stream.length || !progress) break;
        status = zstd_phase(codec, input, &used, &progress);
    }
    *in_used = used;
    *out_len = out;
    CN_TRY(status);
    if (!in_end || used < input.len || dec->drain_pos < io_hist_length(&codec->hist)) return CN_OK;
    if (dec->phase != ZPHASE_MAGIC || dec->field_len != 0 || !dec->any_frame)
        return io_codec_corrupt(codec, "zstd input ends inside a frame");
    *done = true;
    return CN_OK;
}
