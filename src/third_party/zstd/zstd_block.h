/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under both the BSD-style license (found in the
 * LICENSE file in the root directory of this source tree) and the GPLv2 (found
 * in the COPYING file in the root directory of this source tree).
 * You may select, at your option, one of the above-listed licenses.
 */
/* Changed for Constellation from zstd 1.6.0 doc/educational_decoder: one compressed block at a time, read through a
 * callback and written through callbacks, with fixed tables and returned errors instead of exit() and malloc(). */
#ifndef ZSTD_BLOCK_H
#define ZSTD_BLOCK_H

#include <stdbool.h>
#include <stdint.h>

enum {
    ZSTD_BLOCK_MAX = 131072,
    ZSTD_LITERAL_SEGMENT_MAX = 32768, /* the largest of the four Huffman streams of a block */
    ZSTD_CACHE_BYTES = 4096,
    ZSTD_HUF_MAX_BITS = 11,
    ZSTD_FSE_TABLE_MAX = 512,
    ZSTD_CORRUPT = -1,
};

/* Callbacks return 0, or a nonzero code that the decoder returns unchanged. */
struct zstd_block_io {
    int (*fetch)(void *ctx, uint32_t offset, uint8_t *dst, uint32_t n); /* bytes of the block */
    int (*literals)(void *ctx, const uint8_t *bytes, uint32_t n);
    int (*match)(void *ctx, uint64_t offset, uint32_t length);
    void *ctx;
};

typedef struct {
    uint8_t symbols[ZSTD_FSE_TABLE_MAX];
    uint8_t num_bits[ZSTD_FSE_TABLE_MAX];
    uint16_t new_state_base[ZSTD_FSE_TABLE_MAX];
    uint8_t accuracy_log;
    bool present;
} zstd_fse_table;

typedef struct {
    uint8_t symbols[1 << ZSTD_HUF_MAX_BITS];
    uint8_t num_bits[1 << ZSTD_HUF_MAX_BITS];
    uint8_t max_bits;
    bool present;
} zstd_huf_table;

/* What a frame keeps from block to block; zeroed at each frame start, then zstd_frame_reset. */
struct zstd_frame_tables {
    zstd_huf_table literals;
    zstd_fse_table ll, of, ml;
    uint64_t previous_offsets[3];
    const char *message; /* why the last ZSTD_CORRUPT */
    uint8_t cache[ZSTD_CACHE_BYTES];
    uint8_t segment[ZSTD_LITERAL_SEGMENT_MAX];
};

void zstd_frame_reset(struct zstd_frame_tables *t);

/* Decodes a compressed block of block_size bytes. */
int zstd_block_decode(struct zstd_frame_tables *t, const struct zstd_block_io *io, uint32_t block_size);

#endif
