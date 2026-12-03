/* Snappy raw format: a streaming decoder over io_hist, and a block compressor for Parquet pages. */
#include "io_internal.h"

static uint32_t min_u32(uint64_t left, uint64_t right)
{
    return (uint32_t)(left < right ? left : right);
}

/* Bytes after the tag byte that the element needs. */
static uint8_t snappy_extra(uint8_t tag)
{
    switch (tag & 3) {
    case 0: return (tag >> 2) < 60 ? 0 : (uint8_t)((tag >> 2) - 59);
    case 1: return 1;
    case 2: return 2;
    default: return 4;
    }
}

/* Turns the full pending element into a literal or a copy, checked against the declared length. */
static cn_status snappy_element(struct io_codec_state *codec, struct io_snappy_dec *dec)
{
    uint8_t tag = dec->pending[0];
    uint64_t extra = 0;
    for (uint8_t i = 0; i < dec->pending_need; i++) extra |= (uint64_t)dec->pending[1 + i] << (8 * i);
    uint64_t length = 0;
    uint64_t distance = 0;
    switch (tag & 3) {
    case 0: length = ((tag >> 2) < 60 ? (uint64_t)(tag >> 2) : extra) + 1; break;
    case 1:
        length = 4 + ((tag >> 2) & 7);
        distance = (uint64_t)(tag >> 5) << 8 | extra;
        break;
    default:
        length = (uint64_t)(tag >> 2) + 1;
        distance = extra;
        break;
    }
    dec->pending_len = 0;
    if (length > dec->declared - codec->produced)
        return io_codec_corrupt(codec, "snappy element past the declared length");
    if ((tag & 3) == 0) {
        dec->literal_left = length;
    } else {
        if (distance == 0 || distance > codec->produced)
            return io_codec_corrupt(codec, "snappy copy offset out of range");
        dec->copy_distance = distance;
        dec->copy_left = (uint32_t)length;
    }
    return CN_OK;
}

cn_status io_snappy_decode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                           uint32_t *in_used, uint32_t *out_len, bool *done)
{
    struct io_snappy_dec *dec = &codec->u.snappy;
    uint32_t used = 0;
    uint32_t out = 0;
    cn_status status = CN_OK;
    while (status == CN_OK) {
        uint64_t avail = input.len - used;
        if (dec->literal_left > 0) {
            uint32_t n = min_u32(min_u32(dec->literal_left, avail), cap - out);
            if (n == 0) break;
            memcpy(dst + out, input.ptr + used, n);
            status = io_hist_append(&codec->hist, dst + out, n);
            used += n, out += n, codec->consumed += n, codec->produced += n, dec->literal_left -= n;
        } else if (dec->copy_left > 0) {
            uint32_t n = min_u32(dec->copy_left, cap - out);
            if (n == 0) break;
            status = io_hist_copy(&codec->hist, dec->copy_distance, n, dst + out);
            out += n, codec->produced += n, dec->copy_left -= n;
        } else if (dec->declared == UINT64_MAX) {
            if (avail == 0) break;
            uint8_t byte = input.ptr[used++];
            codec->consumed++;
            if (dec->shift == 28 && byte > 15) return io_codec_corrupt(codec, "snappy length preamble above 2^32");
            // copy_distance holds the preamble's value while it is read.
            dec->copy_distance |= (uint64_t)(byte & 0x7F) << dec->shift;
            dec->shift = (uint8_t)(dec->shift + 7);
            if (byte < 0x80) {
                dec->declared = dec->copy_distance;
                dec->copy_distance = 0;
                if (codec->expect_len != UINT64_MAX && dec->declared != codec->expect_len)
                    return io_codec_corrupt(codec, "snappy length differs from the declared size");
            }
        } else {
            if (avail == 0) break;
            if (dec->pending_len == 0) dec->pending_need = snappy_extra(input.ptr[used]);
            while (dec->pending_len < 1 + dec->pending_need && used < input.len) {
                dec->pending[dec->pending_len++] = input.ptr[used++];
                codec->consumed++;
            }
            if (dec->pending_len < 1 + dec->pending_need) break;
            status = snappy_element(codec, dec);
        }
    }
    *in_used = used;
    *out_len = out;
    CN_TRY(status);
    if (!in_end || used < input.len || dec->copy_left > 0) return CN_OK;
    if (dec->declared == UINT64_MAX || dec->literal_left > 0 || dec->pending_len > 0)
        return io_codec_corrupt(codec, "snappy input ends inside an element");
    if (codec->produced != dec->declared) return io_codec_corrupt(codec, "snappy output shorter than its length");
    *done = true;
    return CN_OK;
}

enum : uint32_t {
    SNAPPY_BLOCK = 32768,
    SNAPPY_HASH_BITS = 13,
    SNAPPY_TABLE_OFFSET = SNAPPY_BLOCK, /* 8,192 u16 entries after the block: 16 KiB */
};

cn_status io_snappy_encode_open(struct io_codec_state *codec)
{
    struct io_snappy_enc *enc = &codec->u.snappy_enc;
    *enc = (struct io_snappy_enc){0};
    if (codec->expect_len == UINT64_MAX || codec->expect_len > UINT32_MAX)
        return base_error_set(codec->ctx->error, CN_ERR_ARGUMENT, 0, "snappy needs the input length, below 2^32");
    CN_TRY(mem_slab_get(codec->ctx->runtime, codec->ctx->account, &enc->block));
    return mem_slab_get(codec->ctx->runtime, codec->ctx->account, &enc->out);
}

void io_snappy_encode_close(struct io_codec_state *codec)
{
    struct io_snappy_enc *enc = &codec->u.snappy_enc;
    if (enc->block.ptr != nullptr) mem_slab_put(codec->ctx->runtime, codec->ctx->account, enc->block);
    if (enc->out.ptr != nullptr) mem_slab_put(codec->ctx->runtime, codec->ctx->account, enc->out);
    *enc = (struct io_snappy_enc){0};
}

static uint32_t snappy_load32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint8_t *snappy_literal(uint8_t *cursor, const uint8_t *src, uint32_t n)
{
    uint32_t code = n - 1;
    if (code < 60) {
        *cursor++ = (uint8_t)(code << 2);
    } else if (code < 256) {
        *cursor++ = 60 << 2;
        *cursor++ = (uint8_t)code;
    } else {
        *cursor++ = 61 << 2;
        *cursor++ = (uint8_t)code;
        *cursor++ = (uint8_t)(code >> 8);
    }
    memcpy(cursor, src, n);
    return cursor + n;
}

static uint8_t *snappy_copy(uint8_t *cursor, uint32_t offset, uint32_t n)
{
    while (n > 0) {
        uint32_t piece = n >= 68 ? 64 : n > 64 ? 60 : n;
        if (piece < 12 && offset < 2048) {
            *cursor++ = (uint8_t)(1 | (piece - 4) << 2 | (offset >> 8) << 5);
            *cursor++ = (uint8_t)offset;
        } else {
            *cursor++ = (uint8_t)(2 | (piece - 1) << 2);
            *cursor++ = (uint8_t)offset;
            *cursor++ = (uint8_t)(offset >> 8);
        }
        n -= piece;
    }
    return cursor;
}

/* Compresses the buffered block into the out slab; matches stay inside the block. */
static void snappy_compress_block(struct io_snappy_enc *enc)
{
    const uint8_t *block = enc->block.ptr;
    uint16_t *table = (uint16_t *)((uint8_t *)enc->block.ptr + SNAPPY_TABLE_OFFSET);
    memset(table, 0, sizeof(uint16_t) << SNAPPY_HASH_BITS);
    uint8_t *cursor = (uint8_t *)enc->out.ptr + enc->out_len;
    uint32_t len = enc->block_len;
    uint32_t literal = 0;
    for (uint32_t ip = 0; len >= 4 && ip <= len - 4;) {
        uint32_t word = snappy_load32(block + ip);
        uint32_t slot = (word * 0x1E35A7BDu) >> (32 - SNAPPY_HASH_BITS);
        uint32_t candidate = table[slot];
        table[slot] = (uint16_t)ip;
        if (candidate >= ip || snappy_load32(block + candidate) != word) {
            ip++;
            continue;
        }
        uint32_t match = 4;
        while (ip + match < len && block[candidate + match] == block[ip + match]) match++;
        if (ip > literal) cursor = snappy_literal(cursor, block + literal, ip - literal);
        cursor = snappy_copy(cursor, ip - candidate, match);
        ip += match;
        literal = ip;
    }
    if (len > literal) cursor = snappy_literal(cursor, block + literal, len - literal);
    enc->out_len = (uint32_t)(cursor - (uint8_t *)enc->out.ptr);
    enc->block_len = 0;
}

cn_status io_snappy_encode(struct io_codec_state *codec, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                           uint32_t *in_used, uint32_t *out_len, bool *done)
{
    struct io_snappy_enc *enc = &codec->u.snappy_enc;
    uint32_t used = 0;
    uint32_t out = 0;
    if (!enc->preamble_done) {
        uint8_t *cursor = enc->out.ptr;
        for (uint64_t value = codec->expect_len;; value >>= 7) {
            *cursor++ = (uint8_t)(value < 0x80 ? value : (value & 0x7F) | 0x80);
            if (value < 0x80) break;
        }
        enc->out_len = (uint32_t)(cursor - (uint8_t *)enc->out.ptr);
        enc->preamble_done = true;
    }
    for (;;) {
        if (enc->out_pos < enc->out_len) {
            uint32_t n = min_u32(enc->out_len - enc->out_pos, cap - out);
            if (n == 0) break;
            memcpy(dst + out, (uint8_t *)enc->out.ptr + enc->out_pos, n);
            out += n, enc->out_pos += n, codec->produced += n;
            continue;
        }
        enc->out_pos = enc->out_len = 0;
        uint32_t n = min_u32(SNAPPY_BLOCK - enc->block_len, input.len - used);
        if (n > codec->expect_len - enc->total)
            return base_error_set(codec->ctx->error, CN_ERR_ARGUMENT, 0, "snappy input longer than declared");
        memcpy((uint8_t *)enc->block.ptr + enc->block_len, input.ptr + used, n);
        used += n, enc->block_len += n, enc->total += n, codec->consumed += n;
        bool last = in_end && used == input.len;
        if (enc->block_len == SNAPPY_BLOCK || (last && enc->block_len > 0)) {
            snappy_compress_block(enc);
            continue;
        }
        if (last) {
            if (enc->total != codec->expect_len)
                return base_error_set(codec->ctx->error, CN_ERR_ARGUMENT, 0, "snappy input shorter than declared");
            *done = true;
        }
        break;
    }
    *in_used = used;
    *out_len = out;
    return CN_OK;
}
