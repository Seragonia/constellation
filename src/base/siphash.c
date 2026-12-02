/* SipHash-c-d with 64- or 128-bit output, absorbed in pieces. */
#include "base.h"

static uint64_t rotl64(uint64_t value, uint32_t bits)
{
    return value << bits | value >> (64 - bits);
}

static void sip_rounds(base_siphash *state, uint32_t rounds)
{
    for (uint32_t i = 0; i < rounds; i++) {
        state->v0 += state->v1;
        state->v1 = rotl64(state->v1, 13) ^ state->v0;
        state->v0 = rotl64(state->v0, 32);
        state->v2 += state->v3;
        state->v3 = rotl64(state->v3, 16) ^ state->v2;
        state->v0 += state->v3;
        state->v3 = rotl64(state->v3, 21) ^ state->v0;
        state->v2 += state->v1;
        state->v1 = rotl64(state->v1, 17) ^ state->v2;
        state->v2 = rotl64(state->v2, 32);
    }
}

static void sip_absorb(base_siphash *state, uint64_t word)
{
    state->v3 ^= word;
    sip_rounds(state, state->c_rounds);
    state->v0 ^= word;
}

static uint64_t load_u64le(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value |= (uint64_t)bytes[i] << (8 * i);
    return value;
}

void base_siphash_init(base_siphash *state, const uint8_t key[16], uint32_t c_rounds, uint32_t d_rounds, bool wide)
{
    uint64_t key_low = load_u64le(key);
    uint64_t key_high = load_u64le(key + 8);
    *state = (base_siphash){
        .v0 = key_low ^ 0x736f6d6570736575,
        .v1 = key_high ^ 0x646f72616e646f6d ^ (wide ? 0xee : 0),
        .v2 = key_low ^ 0x6c7967656e657261,
        .v3 = key_high ^ 0x7465646279746573,
        .c_rounds = c_rounds,
        .d_rounds = d_rounds,
        .wide = wide,
    };
}

void base_siphash_update(base_siphash *state, const uint8_t *bytes, size_t n)
{
    size_t i = 0;
    uint32_t filled = (uint32_t)(state->len & 7);
    state->len += n;
    if (filled != 0) {
        for (; filled < 8 && i < n; i++, filled++) state->tail |= (uint64_t)bytes[i] << (8 * filled);
        if (filled < 8) return;
        sip_absorb(state, state->tail);
        state->tail = 0;
    }
    for (; n - i >= 8; i += 8) sip_absorb(state, load_u64le(bytes + i));
    for (uint32_t shift = 0; i < n; i++, shift += 8) state->tail |= (uint64_t)bytes[i] << shift;
}

uint64_t base_siphash_final(const base_siphash *state, uint64_t *high)
{
    base_siphash end = *state;
    sip_absorb(&end, end.tail | end.len << 56);
    end.v2 ^= end.wide ? 0xee : 0xff;
    sip_rounds(&end, end.d_rounds);
    uint64_t low = end.v0 ^ end.v1 ^ end.v2 ^ end.v3;
    if (end.wide) {
        end.v1 ^= 0xdd;
        sip_rounds(&end, end.d_rounds);
        *high = end.v0 ^ end.v1 ^ end.v2 ^ end.v3;
    }
    return low;
}
