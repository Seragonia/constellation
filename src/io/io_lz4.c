/* LZ4: raw blocks (Parquet LZ4_RAW), Hadoop framing (Parquet LZ4) and the LZ4 frame format (Arrow IPC), streaming
 * over io_hist. */
#include "io_internal.h"

enum : uint8_t {
    PHASE_MAGIC,       /* frame magic, or end of input */
    PHASE_DESCRIPTOR,  /* FLG and BD */
    PHASE_FRAME_REST,  /* content size, dictionary id, header checksum */
    PHASE_BLOCK_SIZE,  /* frame block size, or Hadoop's 8-byte header */
    PHASE_BLOCK,       /* compressed sequences */
    PHASE_STORED,      /* an uncompressed frame block */
    PHASE_BLOCK_SUM,   /* block checksum */
    PHASE_CONTENT_SUM, /* content checksum after the end mark */
    PHASE_SKIP_SIZE,
    PHASE_SKIP,
};
enum : uint8_t { SEQ_TOKEN, SEQ_LITLEN, SEQ_LITERAL, SEQ_OFFSET, SEQ_MATLEN, SEQ_MATCH };
enum : uint8_t {
    FLG_BLOCK_INDEPENDENT = 0x20,
    FLG_BLOCK_SUM = 0x10,
    FLG_CONTENT_SIZE = 0x08,
    FLG_CONTENT_SUM = 0x04,
    FLG_DICT_ID = 0x01,
};
enum : uint32_t { LZ4_MAGIC = 0x184D2204u, LZ4_WINDOW = 65535 };

static uint32_t rd32le(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint32_t rd32be(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | (uint32_t)bytes[3];
}

void io_lz4_open(struct io_codec_state *codec)
{
    struct io_lz4_dec *dec = &codec->u.lz4;
    *dec = (struct io_lz4_dec){.content_size = UINT64_MAX, .room_left = UINT64_MAX, .block_left = UINT64_MAX};
    if (codec->codec == IO_CODEC_LZ4_RAW) dec->phase = PHASE_BLOCK;
    if (codec->codec == IO_CODEC_LZ4_HADOOP) dec->phase = PHASE_BLOCK_SIZE;
    dec->field_need = codec->codec == IO_CODEC_LZ4_HADOOP ? 8 : 4;
}

/* The decoding step's cursor over this call's input and output. */
struct lz4_step {
    struct io_codec_state *codec;
    struct io_lz4_dec *dec;
    cn_slice input;
    uint32_t used;
    uint8_t *dst;
    uint32_t cap;
    uint32_t out;
};

/* Input bytes the current phase may take now: inside a block, never past its end. */
static uint64_t step_avail(const struct lz4_step *step)
{
    uint64_t avail = step->input.len - step->used;
    return step->dec->phase == PHASE_BLOCK || step->dec->phase == PHASE_STORED
               ? (avail < step->dec->block_left ? avail : step->dec->block_left)
               : avail;
}

static void step_take(struct lz4_step *step, uint32_t n)
{
    if ((step->dec->phase == PHASE_BLOCK || step->dec->phase == PHASE_STORED) && step->dec->block_left != UINT64_MAX) {
        step->dec->block_left -= n;
        if (step->dec->flags & FLG_BLOCK_SUM) io_xxh32_update(&step->dec->block_xxh, step->input.ptr + step->used, n);
    }
    step->used += n;
    step->codec->consumed += n;
}

/* Gathers field_need bytes; false while more input is needed. */
static bool step_field(struct lz4_step *step)
{
    struct io_lz4_dec *dec = step->dec;
    while (dec->field_len < dec->field_need) {
        if (step_avail(step) == 0) return false;
        dec->field[dec->field_len++] = step->input.ptr[step->used];
        step_take(step, 1);
    }
    return true;
}

static void field_next(struct io_lz4_dec *dec, uint8_t need)
{
    dec->field_len = 0;
    dec->field_need = need;
}

/* Output produced by the block counts against its room and the frame checksum. */
static cn_status step_emit(struct lz4_step *step, uint32_t n)
{
    step->out += n;
    step->codec->produced += n;
    step->dec->room_left -= n;
    if (step->dec->flags & FLG_CONTENT_SUM) io_xxh32_update(&step->dec->content_xxh, step->dst + step->out - n, n);
    return CN_OK;
}

/* A length extension: bytes of 255 add up until one below it. */
static cn_status step_extend(struct lz4_step *step, uint64_t *length, bool *complete)
{
    *complete = false;
    while (step_avail(step) > 0) {
        uint8_t byte = step->input.ptr[step->used];
        step_take(step, 1);
        if (*length > step->dec->room_left) return io_codec_corrupt(step->codec, "lz4 length past the block");
        *length += byte;
        if (byte < 255) {
            *complete = true;
            return CN_OK;
        }
    }
    return CN_OK;
}

/* The end of a block's stored bytes, at a sequence boundary or in the middle of one. */
static cn_status block_end(struct lz4_step *step)
{
    struct io_lz4_dec *dec = step->dec;
    if (dec->seq != SEQ_OFFSET || dec->field_len != 0)
        return io_codec_corrupt(step->codec, "lz4 block ends inside a sequence");
    if (step->codec->codec == IO_CODEC_LZ4_HADOOP && dec->room_left != 0)
        return io_codec_corrupt(step->codec, "lz4 block shorter than its Hadoop header");
    dec->seq = SEQ_TOKEN;
    if (step->codec->codec == IO_CODEC_LZ4_RAW) return CN_OK;
    dec->block_left = UINT64_MAX;
    dec->phase = (dec->flags & FLG_BLOCK_SUM) ? PHASE_BLOCK_SUM : PHASE_BLOCK_SIZE;
    field_next(dec, step->codec->codec == IO_CODEC_LZ4_HADOOP ? 8 : 4);
    return CN_OK;
}

/* One element of the sequences of a compressed block; false when it needs more input or output room. */
static cn_status step_sequence(struct lz4_step *step, bool *progress)
{
    struct io_lz4_dec *dec = step->dec;
    *progress = false;
    bool complete = false;
    switch (dec->seq) {
    case SEQ_TOKEN: {
        if (step_avail(step) == 0) return CN_OK;
        uint8_t token = step->input.ptr[step->used];
        step_take(step, 1);
        dec->literal_left = token >> 4;
        dec->match_left = token & 15;
        dec->seq = dec->literal_left == 15 ? SEQ_LITLEN : SEQ_LITERAL;
        break;
    }
    case SEQ_LITLEN:
        CN_TRY(step_extend(step, &dec->literal_left, &complete));
        if (!complete) return CN_OK;
        dec->seq = SEQ_LITERAL;
        break;
    case SEQ_LITERAL: {
        if (dec->literal_left > dec->room_left) return io_codec_corrupt(step->codec, "lz4 literals past the block");
        uint64_t n = step_avail(step);
        if (n > dec->literal_left) n = dec->literal_left;
        if (n > step->cap - step->out) n = step->cap - step->out;
        if (n == 0 && dec->literal_left > 0) return CN_OK;
        memcpy(step->dst + step->out, step->input.ptr + step->used, n);
        CN_TRY(io_hist_append(&step->codec->hist, step->dst + step->out, (uint32_t)n));
        step_take(step, (uint32_t)n);
        CN_TRY(step_emit(step, (uint32_t)n));
        dec->literal_left -= n;
        if (dec->literal_left == 0) {
            dec->seq = SEQ_OFFSET;
            field_next(dec, 2);
        }
        break;
    }
    case SEQ_OFFSET: {
        if (!step_field(step)) return CN_OK;
        uint32_t distance = (uint32_t)dec->field[0] | (uint32_t)dec->field[1] << 8;
        if (distance == 0 || distance > step->codec->produced - dec->reach_start)
            return io_codec_corrupt(step->codec, "lz4 match offset out of range");
        dec->field[2] = dec->field[0], dec->field[3] = dec->field[1]; // keeps the distance while the length is read
        field_next(dec, 0);
        dec->seq = dec->match_left == 15 ? SEQ_MATLEN : SEQ_MATCH;
        dec->match_left += 4;
        break;
    }
    case SEQ_MATLEN:
        CN_TRY(step_extend(step, &dec->match_left, &complete));
        if (!complete) return CN_OK;
        dec->seq = SEQ_MATCH;
        break;
    default: {
        if (dec->match_left > dec->room_left) return io_codec_corrupt(step->codec, "lz4 match past the block");
        uint64_t n = dec->match_left < step->cap - step->out ? dec->match_left : step->cap - step->out;
        if (n == 0) return CN_OK;
        uint32_t distance = (uint32_t)dec->field[2] | (uint32_t)dec->field[3] << 8;
        CN_TRY(io_hist_copy(&step->codec->hist, distance, (uint32_t)n, step->dst + step->out));
        CN_TRY(step_emit(step, (uint32_t)n));
        dec->match_left -= n;
        if (dec->match_left == 0) dec->seq = SEQ_TOKEN;
        break;
    }
    }
    *progress = true;
    return CN_OK;
}

/* Frame header after the magic: FLG, BD, optional content size and dictionary id, header checksum. */
static cn_status frame_descriptor(struct lz4_step *step)
{
    struct io_lz4_dec *dec = step->dec;
    uint8_t flg = dec->field[0];
    uint8_t block_descriptor = dec->field[1];
    if ((flg >> 6) != 1 || (flg & 0x02) != 0 || (block_descriptor & 0x8F) != 0 || ((block_descriptor >> 4) & 7) < 4)
        return io_codec_corrupt(step->codec, "lz4 frame descriptor invalid");
    if (flg & FLG_DICT_ID)
        return io_fail_at(step->codec->ctx, CN_ERR_UNSUPPORTED, step->codec->consumed, "lz4 frame with a dictionary");
    dec->flags = flg;
    dec->block_max = 1u << (8 + 2 * ((block_descriptor >> 4) & 7));
    dec->phase = PHASE_FRAME_REST;
    // field[0..1] stay for the header checksum; the rest is appended after them.
    dec->field_need = (uint8_t)(2 + ((flg & FLG_CONTENT_SIZE) ? 8 : 0) + 1);
    return CN_OK;
}

static cn_status frame_rest(struct lz4_step *step)
{
    struct io_lz4_dec *dec = step->dec;
    uint8_t descriptor_len = (uint8_t)(dec->field_need - 1);
    struct io_xxh32 sum;
    io_xxh32_init(&sum, 0);
    io_xxh32_update(&sum, dec->field, descriptor_len);
    if (((io_xxh32_final(&sum) >> 8) & 0xFF) != dec->field[descriptor_len])
        return io_codec_corrupt(step->codec, "lz4 frame header checksum mismatch");
    dec->content_size = UINT64_MAX;
    if (dec->flags & FLG_CONTENT_SIZE) {
        dec->content_size = 0;
        for (uint32_t i = 0; i < 8; i++) dec->content_size |= (uint64_t)dec->field[2 + i] << (8 * i);
    }
    io_xxh32_init(&dec->content_xxh, 0);
    dec->frame_start = step->codec->produced;
    dec->reach_start = step->codec->produced;
    dec->phase = PHASE_BLOCK_SIZE;
    field_next(dec, 4);
    return CN_OK;
}

static cn_status frame_end(struct lz4_step *step)
{
    struct io_lz4_dec *dec = step->dec;
    if (dec->content_size != UINT64_MAX && step->codec->produced - dec->frame_start != dec->content_size)
        return io_codec_corrupt(step->codec, "lz4 frame content size mismatch");
    dec->phase = PHASE_MAGIC;
    dec->flags = 0;
    field_next(dec, 4);
    return CN_OK;
}

static cn_status block_size(struct lz4_step *step)
{
    struct io_lz4_dec *dec = step->dec;
    if (step->codec->codec == IO_CODEC_LZ4_HADOOP) {
        uint32_t decoded = rd32be(dec->field);
        uint32_t stored = rd32be(dec->field + 4);
        dec->room_left = decoded;
        dec->block_left = stored;
        dec->reach_start = step->codec->produced;
        dec->seq = SEQ_TOKEN;
        dec->phase = PHASE_BLOCK;
        field_next(dec, 0);
        if (stored == 0) return io_codec_corrupt(step->codec, "lz4 Hadoop block is empty");
        return CN_OK;
    }
    uint32_t word = rd32le(dec->field);
    if (word == 0) {
        if (dec->flags & FLG_CONTENT_SUM) {
            dec->phase = PHASE_CONTENT_SUM;
            field_next(dec, 4);
            return CN_OK;
        }
        return frame_end(step);
    }
    uint32_t stored = word & 0x7FFFFFFFu;
    if (stored > dec->block_max) return io_codec_corrupt(step->codec, "lz4 block above the frame's maximum");
    dec->block_left = stored;
    dec->room_left = dec->block_max;
    if (dec->flags & FLG_BLOCK_INDEPENDENT) dec->reach_start = step->codec->produced;
    if (step->codec->produced - dec->reach_start > LZ4_WINDOW) dec->reach_start = step->codec->produced - LZ4_WINDOW;
    io_xxh32_init(&dec->block_xxh, 0);
    field_next(dec, 0);
    dec->seq = SEQ_TOKEN;
    dec->phase = (word & 0x80000000u) ? PHASE_STORED : PHASE_BLOCK;
    return CN_OK;
}

/* One step of whatever phase is current; progress false means it waits for input or output room. */
static cn_status lz4_phase(struct lz4_step *step, bool *progress)
{
    struct io_lz4_dec *dec = step->dec;
    *progress = true;
    switch (dec->phase) {
    case PHASE_BLOCK:
        if (dec->block_left == 0) return block_end(step);
        return step_sequence(step, progress);
    case PHASE_STORED: {
        if (dec->block_left == 0) {
            dec->seq = SEQ_OFFSET;
            return block_end(step);
        }
        uint64_t n = step_avail(step);
        if (n > step->cap - step->out) n = step->cap - step->out;
        *progress = n > 0;
        if (n == 0) return CN_OK;
        memcpy(step->dst + step->out, step->input.ptr + step->used, n);
        CN_TRY(io_hist_append(&step->codec->hist, step->dst + step->out, (uint32_t)n));
        step_take(step, (uint32_t)n);
        return step_emit(step, (uint32_t)n);
    }
    case PHASE_SKIP: {
        uint64_t n = step_avail(step);
        if (n > dec->skip_left) n = dec->skip_left;
        step_take(step, (uint32_t)n);
        dec->skip_left -= n;
        *progress = n > 0 || dec->skip_left == 0;
        if (dec->skip_left == 0) {
            dec->phase = PHASE_MAGIC;
            field_next(dec, 4);
        }
        return CN_OK;
    }
    default: break;
    }
    if (!step_field(step)) {
        *progress = false;
        return CN_OK;
    }
    switch (dec->phase) {
    case PHASE_MAGIC: {
        uint32_t magic = rd32le(dec->field);
        if ((magic & 0xFFFFFFF0u) == 0x184D2A50u) {
            dec->phase = PHASE_SKIP_SIZE;
            field_next(dec, 4);
            return CN_OK;
        }
        if (magic != LZ4_MAGIC) return io_codec_corrupt(step->codec, "lz4 frame magic expected");
        dec->any_frame = true;
        dec->phase = PHASE_DESCRIPTOR;
        field_next(dec, 2);
        return CN_OK;
    }
    case PHASE_DESCRIPTOR: return frame_descriptor(step);
    case PHASE_FRAME_REST: return frame_rest(step);
    case PHASE_BLOCK_SIZE: return block_size(step);
    case PHASE_BLOCK_SUM:
        if (rd32le(dec->field) != io_xxh32_final(&dec->block_xxh))
            return io_codec_corrupt(step->codec, "lz4 block checksum mismatch");
        dec->phase = PHASE_BLOCK_SIZE;
        field_next(dec, 4);
        return CN_OK;
    case PHASE_CONTENT_SUM:
        if (rd32le(dec->field) != io_xxh32_final(&dec->content_xxh))
            return io_codec_corrupt(step->codec, "lz4 content checksum mismatch");
        return frame_end(step);
    default:
        dec->skip_left = rd32le(dec->field);
        dec->phase = PHASE_SKIP;
        return CN_OK;
    }
}

cn_status io_lz4_decode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                        uint32_t *in_used, uint32_t *out_len, bool *done)
{
    struct lz4_step step = {.codec = codec, .dec = &codec->u.lz4, .input = input, .dst = dst, .cap = cap};
    const struct io_lz4_dec *dec = step.dec;
    cn_status status = CN_OK;
    for (bool progress = true; progress && status == CN_OK;) status = lz4_phase(&step, &progress);
    *in_used = step.used;
    *out_len = step.out;
    CN_TRY(status);
    if (!in_end || step.used < input.len) return CN_OK;
    bool output_waits = (dec->phase == PHASE_BLOCK && dec->seq == SEQ_MATCH) || dec->literal_left > 0;
    if (output_waits && step.out == cap) return CN_OK;
    switch (codec->codec) {
    case IO_CODEC_LZ4_RAW: CN_TRY(block_end(&step)); break;
    case IO_CODEC_LZ4_HADOOP:
        if (dec->phase != PHASE_BLOCK_SIZE || dec->field_len != 0)
            return io_codec_corrupt(codec, "lz4 input ends inside a Hadoop block");
        break;
    default:
        if (dec->phase != PHASE_MAGIC || dec->field_len != 0 || !dec->any_frame)
            return io_codec_corrupt(codec, "lz4 input ends inside a frame");
        break;
    }
    *done = true;
    return CN_OK;
}
