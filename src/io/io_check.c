/* CRC-32 (IEEE), XXH32 and XXH64: the checksums of gzip, Parquet pages, LZ4 frames and zstd frames. */
#include "io_internal.h"

#include "io_crc32_table.h"

uint32_t io_crc32(uint32_t crc, const uint8_t *bytes, size_t n)
{
    crc = ~crc;
    for (; n >= 4; n -= 4, bytes += 4) {
        crc ^= (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
        crc = io_crc32_table[3][crc & 0xFF] ^ io_crc32_table[2][(crc >> 8) & 0xFF] ^
              io_crc32_table[1][(crc >> 16) & 0xFF] ^ io_crc32_table[0][crc >> 24];
    }
    for (; n > 0; n--, bytes++) crc = io_crc32_table[0][(crc ^ *bytes) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

enum : uint32_t {
    XXH32_P1 = 2654435761u,
    XXH32_P2 = 2246822519u,
    XXH32_P3 = 3266489917u,
    XXH32_P4 = 668265263u,
    XXH32_P5 = 374761393u,
};
enum : uint64_t {
    XXH64_P1 = 11400714785074694791ull,
    XXH64_P2 = 14029467366897019727ull,
    XXH64_P3 = 1609587929392839161ull,
    XXH64_P4 = 9650029242287828579ull,
    XXH64_P5 = 2870177450012600261ull,
};

static uint32_t rotl32(uint32_t value, uint32_t bits)
{
    return value << bits | value >> (32 - bits);
}

static uint64_t rotl64(uint64_t value, uint32_t bits)
{
    return value << bits | value >> (64 - bits);
}

static uint32_t load32(const uint8_t *cursor)
{
    return (uint32_t)cursor[0] | (uint32_t)cursor[1] << 8 | (uint32_t)cursor[2] << 16 | (uint32_t)cursor[3] << 24;
}

static uint64_t load64(const uint8_t *cursor)
{
    return (uint64_t)load32(cursor) | (uint64_t)load32(cursor + 4) << 32;
}

static uint32_t xxh32_round(uint32_t acc, uint32_t lane)
{
    return rotl32(acc + lane * XXH32_P2, 13) * XXH32_P1;
}

void io_xxh32_init(struct io_xxh32 *state, uint32_t seed)
{
    *state = (struct io_xxh32){.seed = seed};
    state->acc[0] = seed + XXH32_P1 + XXH32_P2;
    state->acc[1] = seed + XXH32_P2;
    state->acc[2] = seed;
    state->acc[3] = seed - XXH32_P1;
}

static void xxh32_stripe(struct io_xxh32 *state, const uint8_t *cursor)
{
    for (uint32_t i = 0; i < 4; i++) state->acc[i] = xxh32_round(state->acc[i], load32(cursor + (size_t)4 * i));
}

void io_xxh32_update(struct io_xxh32 *state, const uint8_t *bytes, size_t n)
{
    state->total += n;
    if (state->buffered > 0) {
        size_t take = n < 16 - state->buffered ? n : 16 - state->buffered;
        memcpy(state->buffer + state->buffered, bytes, take);
        state->buffered += (uint32_t)take;
        bytes += take;
        n -= take;
        if (state->buffered < 16) return;
        xxh32_stripe(state, state->buffer);
        state->buffered = 0;
    }
    for (; n >= 16; n -= 16, bytes += 16) xxh32_stripe(state, bytes);
    if (n > 0) memcpy(state->buffer, bytes, n);
    state->buffered = (uint32_t)n;
}

uint32_t io_xxh32_final(const struct io_xxh32 *state)
{
    uint32_t hash = state->total >= 16 ? rotl32(state->acc[0], 1) + rotl32(state->acc[1], 7) +
                                             rotl32(state->acc[2], 12) + rotl32(state->acc[3], 18)
                                       : state->seed + XXH32_P5;
    hash += (uint32_t)state->total;
    const uint8_t *cursor = state->buffer;
    uint32_t left = state->buffered;
    for (; left >= 4; left -= 4, cursor += 4) hash = rotl32(hash + load32(cursor) * XXH32_P3, 17) * XXH32_P4;
    for (; left > 0; left--, cursor++) hash = rotl32(hash + *cursor * XXH32_P5, 11) * XXH32_P1;
    hash ^= hash >> 15;
    hash *= XXH32_P2;
    hash ^= hash >> 13;
    hash *= XXH32_P3;
    return hash ^ (hash >> 16);
}

static uint64_t xxh64_round(uint64_t acc, uint64_t lane)
{
    return rotl64(acc + lane * XXH64_P2, 31) * XXH64_P1;
}

static uint64_t xxh64_merge(uint64_t hash, uint64_t acc)
{
    return (hash ^ xxh64_round(0, acc)) * XXH64_P1 + XXH64_P4;
}

void io_xxh64_init(struct io_xxh64 *state, uint64_t seed)
{
    *state = (struct io_xxh64){.seed = seed};
    state->acc[0] = seed + XXH64_P1 + XXH64_P2;
    state->acc[1] = seed + XXH64_P2;
    state->acc[2] = seed;
    state->acc[3] = seed - XXH64_P1;
}

static void xxh64_stripe(struct io_xxh64 *state, const uint8_t *cursor)
{
    for (uint32_t i = 0; i < 4; i++) state->acc[i] = xxh64_round(state->acc[i], load64(cursor + (size_t)8 * i));
}

void io_xxh64_update(struct io_xxh64 *state, const uint8_t *bytes, size_t n)
{
    state->total += n;
    if (state->buffered > 0) {
        size_t take = n < 32 - state->buffered ? n : 32 - state->buffered;
        memcpy(state->buffer + state->buffered, bytes, take);
        state->buffered += (uint32_t)take;
        bytes += take;
        n -= take;
        if (state->buffered < 32) return;
        xxh64_stripe(state, state->buffer);
        state->buffered = 0;
    }
    for (; n >= 32; n -= 32, bytes += 32) xxh64_stripe(state, bytes);
    if (n > 0) memcpy(state->buffer, bytes, n);
    state->buffered = (uint32_t)n;
}

uint64_t io_xxh64_final(const struct io_xxh64 *state)
{
    uint64_t hash;
    if (state->total >= 32) {
        hash =
            rotl64(state->acc[0], 1) + rotl64(state->acc[1], 7) + rotl64(state->acc[2], 12) + rotl64(state->acc[3], 18);
        for (uint32_t i = 0; i < 4; i++) hash = xxh64_merge(hash, state->acc[i]);
    } else {
        hash = state->seed + XXH64_P5;
    }
    hash += state->total;
    const uint8_t *cursor = state->buffer;
    uint32_t left = state->buffered;
    for (; left >= 8; left -= 8, cursor += 8)
        hash = rotl64(hash ^ xxh64_round(0, load64(cursor)), 27) * XXH64_P1 + XXH64_P4;
    if (left >= 4) {
        hash = rotl64(hash ^ (uint64_t)load32(cursor) * XXH64_P1, 23) * XXH64_P2 + XXH64_P3;
        cursor += 4;
        left -= 4;
    }
    for (; left > 0; left--, cursor++) hash = rotl64(hash ^ *cursor * XXH64_P5, 11) * XXH64_P1;
    hash ^= hash >> 33;
    hash *= XXH64_P2;
    hash ^= hash >> 29;
    hash *= XXH64_P3;
    return hash ^ (hash >> 32);
}
