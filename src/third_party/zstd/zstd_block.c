/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under both the BSD-style license (found in the
 * LICENSE file in the root directory of this source tree) and the GPLv2 (found
 * in the COPYING file in the root directory of this source tree).
 * You may select, at your option, one of the above-listed licenses.
 */
/* Changed for Constellation from zstd 1.6.0 doc/educational_decoder/zstd_decompress.c: the literals, sequences,
 * Huffman and FSE parts, reading the block through a cached callback, decoding one Huffman stream at a time when the
 * sequences need its literals, executing each sequence as it is decoded, with fixed tables and returned errors. */
#include "zstd_block.h"

#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int16_t i16;
typedef int64_t i64;

#define FSE_MAX_SYMBS 256
#define HUF_MAX_SYMBS 256

/* The block as the decoder sees it: bytes through the callback, kept in a window of the cache. */
typedef struct {
    struct zstd_frame_tables *t;
    const struct zstd_block_io *io;
    u32 size;
    u32 cache_start;
    u32 cache_len;
    int err;
} block_t;

/* Forward bit position inside [pos, end) of the block. */
typedef struct {
    u64 bit;
    u64 end_bit;
} istream_t;

/* A backward bitstream: bytes [start, start + len) of the block, bit_offset bits left. */
typedef struct {
    u32 start;
    i64 bit_offset;
} bstream_t;

static int corrupt(block_t *b, const char *message)
{
    if (b->err == 0) {
        b->err = ZSTD_CORRUPT;
        b->t->message = message;
    }
    return b->err;
}

/* One byte of the block; 0 after an error, which stays in b->err. */
static u8 block_byte(block_t *b, u32 offset)
{
    if (b->err != 0) return 0;
    if (offset >= b->size) {
        corrupt(b, "read past the end of a block");
        return 0;
    }
    if (offset - b->cache_start >= b->cache_len || offset < b->cache_start) {
        // Backward streams dominate: keep the bytes before offset in the window.
        u32 start = offset >= ZSTD_CACHE_BYTES - 64 ? offset - (ZSTD_CACHE_BYTES - 64) : 0;
        u32 len = b->size - start < ZSTD_CACHE_BYTES ? b->size - start : ZSTD_CACHE_BYTES;
        int status = b->io->fetch(b->io->ctx, start, b->t->cache, len);
        if (status != 0) {
            b->err = status;
            return 0;
        }
        b->cache_start = start;
        b->cache_len = len;
    }
    return b->t->cache[offset - b->cache_start];
}

static int highest_set_bit(u64 num)
{
    return num == 0 ? -1 : 63 - __builtin_clzll(num);
}

static istream_t make_istream(u32 start, u32 len)
{
    return (istream_t){(u64)start * 8, ((u64)start + len) * 8};
}

static u32 istream_byte_pos(const istream_t *in)
{
    return (u32)(in->bit / 8);
}

static u32 istream_len(const istream_t *in)
{
    return (u32)((in->end_bit - in->bit) / 8);
}

/* num_bits bits from bit position bit of the block, low bit first; at most 32 bits. */
static u64 bits_at(block_t *b, u64 bit, int num_bits)
{
    if (num_bits == 0) return 0;
    u32 first = (u32)(bit / 8);
    u32 shift = (u32)(bit % 8);
    u32 n_bytes = (shift + (u32)num_bits + 7) / 8;
    u64 acc = 0;
    for (u32 i = 0; i < n_bytes; i++) acc |= (u64)block_byte(b, first + i) << (8 * i);
    return (acc >> shift) & (((u64)1 << num_bits) - 1);
}

static u64 read_bits(block_t *b, istream_t *in, int num_bits)
{
    if ((u64)num_bits > in->end_bit - in->bit) {
        corrupt(b, "input ends inside a block field");
        return 0;
    }
    u64 value = bits_at(b, in->bit, num_bits);
    in->bit += (u64)num_bits;
    return value;
}

static void rewind_bits(istream_t *in, int num_bits)
{
    in->bit -= (u64)num_bits;
}

static void align_stream(istream_t *in)
{
    in->bit = (in->bit + 7) & ~(u64)7;
}

/* Takes len bytes off the front of in as their own stream. */
static istream_t sub_istream(block_t *b, istream_t *in, u32 len)
{
    istream_t sub = {in->bit, in->bit + (u64)len * 8};
    if (in->bit % 8 != 0 || sub.end_bit > in->end_bit) {
        corrupt(b, "a block section runs past its end");
        return (istream_t){in->bit, in->bit};
    }
    in->bit = sub.end_bit;
    return sub;
}

static bstream_t stream_init(block_t *b, const istream_t *in)
{
    u32 len = istream_len(in);
    u32 start = istream_byte_pos(in);
    u8 last = len == 0 ? 0 : block_byte(b, start + len - 1);
    if (last == 0) {
        corrupt(b, "bitstream without its end mark");
        return (bstream_t){start, 0};
    }
    return (bstream_t){start, (i64)len * 8 - (8 - highest_set_bit(last))};
}

static u64 read_bits_le(block_t *b, u32 start, int num_bits, u64 offset)
{
    return bits_at(b, (u64)start * 8 + offset, num_bits);
}

/* Bits from the end of a backward stream; bits below its start read as 0. */
static u64 stream_read_bits(block_t *b, bstream_t *s, int bits)
{
    i64 available = s->bit_offset;
    s->bit_offset -= bits;
    if (available <= 0) return 0;
    if (available < bits) return read_bits_le(b, s->start, (int)available, 0) << (bits - (int)available);
    return read_bits_le(b, s->start, bits, (u64)s->bit_offset);
}

/******* HUFFMAN *************************************************************/

static void huf_init_dtable(block_t *b, zstd_huf_table *table, const u8 *bits, int num_symbs)
{
    table->present = false;
    u8 max_bits = 0;
    u16 rank_count[ZSTD_HUF_MAX_BITS + 1];
    memset(rank_count, 0, sizeof(rank_count));
    for (int i = 0; i < num_symbs; i++) {
        if (bits[i] > ZSTD_HUF_MAX_BITS) {
            corrupt(b, "Huffman table depth too large");
            return;
        }
        if (bits[i] > max_bits) max_bits = bits[i];
        rank_count[bits[i]]++;
    }
    u32 table_size = 1u << max_bits;
    table->max_bits = max_bits;
    u32 rank_idx[ZSTD_HUF_MAX_BITS + 1];
    rank_idx[max_bits] = 0;
    for (int i = max_bits; i >= 1; i--) {
        rank_idx[i - 1] = rank_idx[i] + rank_count[i] * (1u << (max_bits - i));
        if (rank_idx[i - 1] > table_size) {
            corrupt(b, "Huffman weights do not fill the table");
            return;
        }
        memset(&table->num_bits[rank_idx[i]], i, rank_idx[i - 1] - rank_idx[i]);
    }
    if (rank_idx[0] != table_size) {
        corrupt(b, "Huffman weights do not fill the table");
        return;
    }
    for (int i = 0; i < num_symbs; i++) {
        if (bits[i] != 0) {
            u32 code = rank_idx[bits[i]];
            u32 len = 1u << (max_bits - bits[i]);
            memset(&table->symbols[code], i, len);
            rank_idx[bits[i]] += len;
        }
    }
    table->present = true;
}

static void huf_init_dtable_usingweights(block_t *b, zstd_huf_table *table, const u8 *weights, int num_symbs)
{
    if (num_symbs + 1 > HUF_MAX_SYMBS) {
        corrupt(b, "too many Huffman symbols");
        return;
    }
    u8 bits[HUF_MAX_SYMBS];
    u64 weight_sum = 0;
    for (int i = 0; i < num_symbs; i++) {
        if (weights[i] > ZSTD_HUF_MAX_BITS) {
            corrupt(b, "Huffman weight too large");
            return;
        }
        weight_sum += weights[i] > 0 ? (u64)1 << (weights[i] - 1) : 0;
    }
    if (weight_sum == 0) {
        corrupt(b, "Huffman weights are all zero");
        return;
    }
    int max_bits = highest_set_bit(weight_sum) + 1;
    u64 left_over = ((u64)1 << max_bits) - weight_sum;
    if (left_over & (left_over - 1)) {
        corrupt(b, "Huffman weights invalid");
        return;
    }
    int last_weight = highest_set_bit(left_over) + 1;
    for (int i = 0; i < num_symbs; i++) bits[i] = weights[i] > 0 ? (u8)(max_bits + 1 - weights[i]) : 0;
    bits[num_symbs] = (u8)(max_bits + 1 - last_weight);
    huf_init_dtable(b, table, bits, num_symbs + 1);
}

/******* FSE *****************************************************************/

static void fse_init_dtable(block_t *b, zstd_fse_table *dtable, const i16 *norm_freqs, int num_symbs,
                            int accuracy_log)
{
    dtable->present = false;
    dtable->accuracy_log = (u8)accuracy_log;
    u32 size = 1u << accuracy_log;
    u16 state_desc[FSE_MAX_SYMBS];
    u32 high_threshold = size;
    for (int s = 0; s < num_symbs; s++) {
        if (norm_freqs[s] == -1) {
            if (high_threshold == 0) {
                corrupt(b, "FSE distribution overflows its table");
                return;
            }
            dtable->symbols[--high_threshold] = (u8)s;
            state_desc[s] = 1;
        }
    }
    u32 step = (size >> 1) + (size >> 3) + 3;
    u32 mask = size - 1;
    u32 pos = 0;
    for (int s = 0; s < num_symbs; s++) {
        if (norm_freqs[s] <= 0) continue;
        state_desc[s] = (u16)norm_freqs[s];
        for (int i = 0; i < norm_freqs[s]; i++) {
            dtable->symbols[pos] = (u8)s;
            do {
                pos = (pos + step) & mask;
            } while (pos >= high_threshold);
        }
    }
    if (pos != 0) {
        corrupt(b, "FSE distribution does not fill its table");
        return;
    }
    for (u32 i = 0; i < size; i++) {
        u8 symbol = dtable->symbols[i];
        u16 next_state_desc = state_desc[symbol]++;
        dtable->num_bits[i] = (u8)(accuracy_log - highest_set_bit(next_state_desc));
        dtable->new_state_base[i] = (u16)(((u32)next_state_desc << dtable->num_bits[i]) - size);
    }
    dtable->present = true;
}

static void fse_decode_header(block_t *b, zstd_fse_table *dtable, istream_t *in, int max_accuracy_log)
{
    int accuracy_log = 5 + (int)read_bits(b, in, 4);
    if (accuracy_log > max_accuracy_log) {
        corrupt(b, "FSE accuracy too large");
        return;
    }
    int remaining = 1 << accuracy_log;
    i16 frequencies[FSE_MAX_SYMBS];
    int symb = 0;
    while (remaining > 0 && symb < FSE_MAX_SYMBS && b->err == 0) {
        int bits = highest_set_bit((u64)remaining + 1) + 1;
        u16 val = (u16)read_bits(b, in, bits);
        u16 lower_mask = (u16)((1u << (bits - 1)) - 1);
        u16 threshold = (u16)((1u << bits) - 1 - (u32)(remaining + 1));
        if ((val & lower_mask) < threshold) {
            rewind_bits(in, 1);
            val = val & lower_mask;
        } else if (val > lower_mask) {
            val = (u16)(val - threshold);
        }
        i16 proba = (i16)((int)val - 1);
        remaining -= proba < 0 ? -proba : proba;
        frequencies[symb++] = proba;
        if (proba == 0) {
            int repeat = (int)read_bits(b, in, 2);
            for (;;) {
                for (int i = 0; i < repeat && symb < FSE_MAX_SYMBS; i++) frequencies[symb++] = 0;
                if (repeat != 3 || b->err != 0) break;
                repeat = (int)read_bits(b, in, 2);
            }
        }
    }
    align_stream(in);
    if (b->err != 0) return;
    if (remaining != 0 || symb >= FSE_MAX_SYMBS) {
        corrupt(b, "FSE distribution does not sum to its scale");
        return;
    }
    fse_init_dtable(b, dtable, frequencies, symb, accuracy_log);
}

static void fse_init_dtable_rle(zstd_fse_table *dtable, u8 symb)
{
    dtable->symbols[0] = symb;
    dtable->num_bits[0] = 0;
    dtable->new_state_base[0] = 0;
    dtable->accuracy_log = 0;
    dtable->present = true;
}

static void fse_init_state(block_t *b, const zstd_fse_table *dtable, u16 *state, bstream_t *s)
{
    *state = (u16)stream_read_bits(b, s, dtable->accuracy_log);
}

static void fse_update_state(block_t *b, const zstd_fse_table *dtable, u16 *state, bstream_t *s)
{
    u8 bits = dtable->num_bits[*state];
    u16 rest = (u16)stream_read_bits(b, s, bits);
    *state = (u16)(dtable->new_state_base[*state] + rest);
    if (*state >= (1u << dtable->accuracy_log)) *state = 0; // only a corrupt stream gets here; the end check fails it
}

/* Weights of a Huffman table, FSE-coded with two interleaved states. */
static int fse_decode_hufweights(block_t *b, u8 *weights, istream_t *in)
{
    zstd_fse_table dtable;
    fse_decode_header(b, &dtable, in, 7);
    if (b->err != 0) return 0;
    bstream_t s = stream_init(b, in);
    u16 state1 = 0, state2 = 0;
    fse_init_state(b, &dtable, &state1, &s);
    fse_init_state(b, &dtable, &state2, &s);
    int written = 0;
    for (;;) {
        if (written + 2 > HUF_MAX_SYMBS - 1 || b->err != 0) {
            corrupt(b, "too many Huffman weights");
            return 0;
        }
        weights[written++] = dtable.symbols[state1];
        fse_update_state(b, &dtable, &state1, &s);
        if (s.bit_offset < 0) {
            weights[written++] = dtable.symbols[state2];
            break;
        }
        weights[written++] = dtable.symbols[state2];
        fse_update_state(b, &dtable, &state2, &s);
        if (s.bit_offset < 0) {
            weights[written++] = dtable.symbols[state1];
            break;
        }
    }
    return written;
}

static void decode_huf_table(block_t *b, zstd_huf_table *dtable, istream_t *in)
{
    u8 header = (u8)read_bits(b, in, 8);
    u8 weights[HUF_MAX_SYMBS];
    memset(weights, 0, sizeof(weights));
    int num_symbs;
    if (header >= 128) {
        num_symbs = header - 127;
        u32 bytes = (u32)(num_symbs + 1) / 2;
        istream_t weight_src = sub_istream(b, in, bytes);
        u32 base = istream_byte_pos(&weight_src);
        for (int i = 0; i < num_symbs && b->err == 0; i++) {
            u8 byte = block_byte(b, base + (u32)i / 2);
            weights[i] = i % 2 == 0 ? byte >> 4 : byte & 0xf;
        }
    } else {
        istream_t fse_stream = sub_istream(b, in, header);
        num_symbs = b->err == 0 ? fse_decode_hufweights(b, weights, &fse_stream) : 0;
    }
    if (b->err == 0) huf_init_dtable_usingweights(b, dtable, weights, num_symbs);
}

/* Decodes one Huffman stream of exactly count symbols into the segment buffer. */
static void huf_decompress_1stream(block_t *b, const zstd_huf_table *dtable, istream_t *in, u32 count)
{
    bstream_t s = stream_init(b, in);
    u16 state = (u16)stream_read_bits(b, &s, dtable->max_bits);
    u32 written = 0;
    while (s.bit_offset > -(i64)dtable->max_bits && b->err == 0) {
        if (written == count) {
            corrupt(b, "Huffman stream longer than its literals");
            return;
        }
        u8 bits = dtable->num_bits[state];
        b->t->segment[written++] = dtable->symbols[state];
        u16 rest = (u16)stream_read_bits(b, &s, bits);
        state = (u16)(((u32)state << bits) + rest) & (u16)((1u << dtable->max_bits) - 1);
    }
    if (b->err == 0 && (s.bit_offset != -(i64)dtable->max_bits || written != count))
        corrupt(b, "Huffman stream not consumed exactly");
}

/******* LITERALS ************************************************************/

/* The block's literals, produced as the sequences take them. */
typedef struct {
    int type; /* 0 raw, 1 RLE, 2 and 3 Huffman */
    u32 total;
    u32 taken;
    u32 raw_start;
    u8 rle_byte;
    int num_streams;
    int next_stream;
    istream_t streams[4];
    u32 segment_size;
    u32 segment_len;
    u32 segment_pos;
} literals_t;

static void decode_literals(block_t *b, istream_t *in, literals_t *lits)
{
    memset(lits, 0, sizeof(*lits));
    int block_type = (int)read_bits(b, in, 2);
    int size_format = (int)read_bits(b, in, 2);
    lits->type = block_type;
    if (block_type <= 1) {
        u32 size;
        if (size_format == 0 || size_format == 2) {
            rewind_bits(in, 1);
            size = (u32)read_bits(b, in, 5);
        } else if (size_format == 1) {
            size = (u32)read_bits(b, in, 12);
        } else {
            size = (u32)read_bits(b, in, 20);
        }
        if (size > ZSTD_BLOCK_MAX) {
            corrupt(b, "literals larger than a block");
            return;
        }
        lits->total = size;
        if (block_type == 0) {
            istream_t raw = sub_istream(b, in, size);
            lits->raw_start = istream_byte_pos(&raw);
        } else {
            istream_t rle = sub_istream(b, in, 1);
            lits->rle_byte = block_byte(b, istream_byte_pos(&rle));
        }
        return;
    }
    u32 regenerated_size, compressed_size;
    lits->num_streams = size_format == 0 ? 1 : 4;
    if (size_format <= 1) {
        regenerated_size = (u32)read_bits(b, in, 10);
        compressed_size = (u32)read_bits(b, in, 10);
    } else if (size_format == 2) {
        regenerated_size = (u32)read_bits(b, in, 14);
        compressed_size = (u32)read_bits(b, in, 14);
    } else {
        regenerated_size = (u32)read_bits(b, in, 18);
        compressed_size = (u32)read_bits(b, in, 18);
    }
    if (regenerated_size > ZSTD_BLOCK_MAX) {
        corrupt(b, "literals larger than a block");
        return;
    }
    lits->total = regenerated_size;
    istream_t huf_stream = sub_istream(b, in, compressed_size);
    if (b->err != 0) return;
    if (block_type == 2) {
        decode_huf_table(b, &b->t->literals, &huf_stream);
    } else if (!b->t->literals.present) {
        corrupt(b, "repeated Huffman table without a previous one");
        return;
    }
    if (b->err != 0) return;
    if (lits->num_streams == 1) {
        lits->streams[0] = huf_stream;
        lits->segment_size = regenerated_size;
        return;
    }
    istream_t jump = sub_istream(b, &huf_stream, 6);
    if (b->err != 0) return;
    u32 base = istream_byte_pos(&jump);
    u32 sizes[3];
    for (int i = 0; i < 3; i++)
        sizes[i] = (u32)block_byte(b, base + 2 * (u32)i) | (u32)block_byte(b, base + 2 * (u32)i + 1) << 8;
    for (int i = 0; i < 3; i++) lits->streams[i] = sub_istream(b, &huf_stream, sizes[i]);
    lits->streams[3] = huf_stream;
    lits->segment_size = (regenerated_size + 3) / 4;
    if (3 * lits->segment_size > regenerated_size) corrupt(b, "four Huffman streams with too few literals");
}

/* Emits n literals in order, decoding the next Huffman stream when the current one is used up. */
static void take_literals(block_t *b, literals_t *lits, u32 n)
{
    if (n > lits->total - lits->taken) {
        corrupt(b, "a sequence takes more literals than the block has");
        return;
    }
    while (n > 0 && b->err == 0) {
        u32 piece = n < ZSTD_LITERAL_SEGMENT_MAX ? n : ZSTD_LITERAL_SEGMENT_MAX;
        const u8 *bytes = b->t->segment;
        if (lits->type == 0) {
            int status = b->io->fetch(b->io->ctx, lits->raw_start + lits->taken, b->t->segment, piece);
            if (status != 0) b->err = status;
        } else if (lits->type == 1) {
            memset(b->t->segment, lits->rle_byte, piece);
        } else {
            if (lits->segment_pos == lits->segment_len) {
                int k = lits->next_stream++;
                u32 count = k < 3 ? lits->segment_size : lits->total - 3 * lits->segment_size;
                if (lits->num_streams == 1) count = lits->total;
                huf_decompress_1stream(b, &b->t->literals, &lits->streams[k], count);
                lits->segment_len = count;
                lits->segment_pos = 0;
            }
            u32 left = lits->segment_len - lits->segment_pos;
            if (piece > left) piece = left;
            bytes = b->t->segment + lits->segment_pos;
            lits->segment_pos += piece;
        }
        if (b->err != 0) return;
        int status = b->io->literals(b->io->ctx, bytes, piece);
        if (status != 0) {
            b->err = status;
            return;
        }
        lits->taken += piece;
        n -= piece;
    }
}

/* Huffman streams not reached by the sequences are decoded too, so every stream is checked. */
static void take_rest(block_t *b, literals_t *lits)
{
    take_literals(b, lits, lits->total - lits->taken);
    if (b->err == 0 && lits->type >= 2 && lits->next_stream != lits->num_streams)
        corrupt(b, "Huffman stream left unread");
}

/******* SEQUENCES ***********************************************************/

enum { seq_literal_length = 0, seq_offset = 1, seq_match_length = 2 };
enum { seq_predefined = 0, seq_rle = 1, seq_fse = 2, seq_repeat = 3 };

static const i16 SEQ_LITERAL_LENGTH_DEFAULT_DIST[36] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1,  1,  2,  2,
                                                        2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
static const i16 SEQ_OFFSET_DEFAULT_DIST[29] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1,  1,  1,  1,  1, 1,
                                                1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};
static const i16 SEQ_MATCH_LENGTH_DEFAULT_DIST[53] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1,  1,  1,  1,  1,  1,  1, 1,
                                                      1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,  1, 1,
                                                      1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};
static const u32 SEQ_LITERAL_LENGTH_BASELINES[36] = {0,  1,  2,   3,   4,   5,    6,    7,    8,    9,     10,    11,
                                                     12, 13, 14,  15,  16,  18,   20,   22,   24,   28,    32,    40,
                                                     48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
static const u8 SEQ_LITERAL_LENGTH_EXTRA_BITS[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  1,  1,
                                                     1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const u32 SEQ_MATCH_LENGTH_BASELINES[53] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,  16,  17,  18,   19,   20,   21,   22,    23,    24,   25, 26,
    27, 28, 29, 30, 31, 32, 33, 34, 35, 37, 39, 41, 43,  47,  51,  59,   67,   83,   99,   131,   259,   515,  1027,
    2051, 4099, 8195, 16387, 32771, 65539};
static const u8 SEQ_MATCH_LENGTH_EXTRA_BITS[53] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  0, 0,
                                                   0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  1,  1,  1, 1,
                                                   2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const u8 SEQ_MAX_CODES[3] = {35, 31, 52};

static void decode_seq_table(block_t *b, zstd_fse_table *table, istream_t *in, int type, int mode)
{
    static const i16 *const default_distributions[] = {SEQ_LITERAL_LENGTH_DEFAULT_DIST, SEQ_OFFSET_DEFAULT_DIST,
                                                       SEQ_MATCH_LENGTH_DEFAULT_DIST};
    static const int default_distribution_lengths[] = {36, 29, 53};
    static const int default_distribution_accuracies[] = {6, 5, 6};
    static const int max_accuracies[] = {9, 8, 9};
    switch (mode) {
    case seq_predefined:
        fse_init_dtable(b, table, default_distributions[type], default_distribution_lengths[type],
                        default_distribution_accuracies[type]);
        break;
    case seq_rle: {
        u8 symb = (u8)read_bits(b, in, 8);
        if (symb > SEQ_MAX_CODES[type]) {
            corrupt(b, "sequence code out of range");
            return;
        }
        fse_init_dtable_rle(table, symb);
        break;
    }
    case seq_fse: fse_decode_header(b, table, in, max_accuracies[type]); break;
    default:
        if (!table->present) corrupt(b, "repeated sequence table without a previous one");
        break;
    }
}

static u64 compute_offset(block_t *b, u64 offset_value, u32 literal_length, u64 *offset_hist)
{
    u64 offset;
    if (offset_value <= 3) {
        u32 idx = (u32)offset_value - 1;
        if (literal_length == 0) idx++;
        if (idx == 0) return offset_hist[0];
        if (idx == 3 && offset_hist[0] == 1) {
            corrupt(b, "repeated offset becomes zero");
            return 0;
        }
        offset = idx < 3 ? offset_hist[idx] : offset_hist[0] - 1;
        if (idx > 1) offset_hist[2] = offset_hist[1];
        offset_hist[1] = offset_hist[0];
        offset_hist[0] = offset;
        return offset;
    }
    offset = offset_value - 3;
    offset_hist[2] = offset_hist[1];
    offset_hist[1] = offset_hist[0];
    offset_hist[0] = offset;
    return offset;
}

static void decode_and_execute(block_t *b, istream_t *in, literals_t *lits)
{
    struct zstd_frame_tables *t = b->t;
    u32 header = (u32)read_bits(b, in, 8);
    u32 num_sequences;
    if (header < 128) num_sequences = header;
    else if (header < 255) num_sequences = ((header - 128) << 8) + (u32)read_bits(b, in, 8);
    else num_sequences = (u32)read_bits(b, in, 16) + 0x7F00;
    if (b->err != 0 || num_sequences == 0) return;
    u32 compression_modes = (u32)read_bits(b, in, 8);
    if ((compression_modes & 3) != 0) {
        corrupt(b, "reserved sequence mode bits set");
        return;
    }
    decode_seq_table(b, &t->ll, in, seq_literal_length, (int)(compression_modes >> 6) & 3);
    if (b->err == 0) decode_seq_table(b, &t->of, in, seq_offset, (int)(compression_modes >> 4) & 3);
    if (b->err == 0) decode_seq_table(b, &t->ml, in, seq_match_length, (int)(compression_modes >> 2) & 3);
    if (b->err != 0) return;
    bstream_t s = stream_init(b, in);
    u16 ll_state = 0, of_state = 0, ml_state = 0;
    fse_init_state(b, &t->ll, &ll_state, &s);
    fse_init_state(b, &t->of, &of_state, &s);
    fse_init_state(b, &t->ml, &ml_state, &s);
    u64 output = 0;
    for (u32 i = 0; i < num_sequences && b->err == 0; i++) {
        u8 of_code = t->of.symbols[of_state];
        u8 ll_code = t->ll.symbols[ll_state];
        u8 ml_code = t->ml.symbols[ml_state];
        if (ll_code > SEQ_MAX_CODES[seq_literal_length] || of_code > SEQ_MAX_CODES[seq_offset] ||
            ml_code > SEQ_MAX_CODES[seq_match_length]) {
            corrupt(b, "sequence code out of range");
            return;
        }
        u64 offset_value = ((u64)1 << of_code) + stream_read_bits(b, &s, of_code);
        u32 match_length = SEQ_MATCH_LENGTH_BASELINES[ml_code] +
                           (u32)stream_read_bits(b, &s, SEQ_MATCH_LENGTH_EXTRA_BITS[ml_code]);
        u32 literal_length = SEQ_LITERAL_LENGTH_BASELINES[ll_code] +
                             (u32)stream_read_bits(b, &s, SEQ_LITERAL_LENGTH_EXTRA_BITS[ll_code]);
        if (i + 1 < num_sequences) {
            fse_update_state(b, &t->ll, &ll_state, &s);
            fse_update_state(b, &t->ml, &ml_state, &s);
            fse_update_state(b, &t->of, &of_state, &s);
        }
        output += (u64)literal_length + match_length;
        if (output > ZSTD_BLOCK_MAX) {
            corrupt(b, "block output above 128 KiB");
            return;
        }
        take_literals(b, lits, literal_length);
        u64 offset = compute_offset(b, offset_value, literal_length, t->previous_offsets);
        if (b->err != 0) return;
        int status = b->io->match(b->io->ctx, offset, match_length);
        if (status != 0) b->err = status;
    }
    if (b->err == 0 && s.bit_offset != 0) corrupt(b, "sequence bitstream not consumed exactly");
}

void zstd_frame_reset(struct zstd_frame_tables *t)
{
    t->literals.present = false;
    t->ll.present = t->of.present = t->ml.present = false;
    t->previous_offsets[0] = 1;
    t->previous_offsets[1] = 4;
    t->previous_offsets[2] = 8;
    t->message = "";
}

int zstd_block_decode(struct zstd_frame_tables *t, const struct zstd_block_io *io, uint32_t block_size)
{
    block_t b = {.t = t, .io = io, .size = block_size};
    istream_t in = make_istream(0, block_size);
    literals_t lits;
    decode_literals(&b, &in, &lits);
    if (b.err == 0) decode_and_execute(&b, &in, &lits);
    if (b.err == 0) take_rest(&b, &lits);
    return b.err;
}
