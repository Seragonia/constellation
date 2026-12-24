/* Order-preserving number keys, and the cutting of long components with their keyed hash. */
#include "fmt_cursor.h"

enum : uint8_t { EXP_POSITIVE_BASE = 0x80, EXP_NEGATIVE_BASE = 0x7F, BASE100_DIGIT_MAX = 99 };

cn_status fmt_key_number_begin(struct fmt_numkey *state, enum fmt_number_class number_class, bool exp_negative,
                               uint64_t exp_abs, uint8_t *dst, uint32_t cap, uint32_t *len)
{
    *len = 0;
    *state = (struct fmt_numkey){.finished = true};
    if (number_class < FMT_NUM_NEG_INFINITY || number_class > FMT_NUM_NAN || cap == 0) return CN_ERR_INTERNAL;
    if (number_class != FMT_NUM_NEGATIVE && number_class != FMT_NUM_POSITIVE) {
        dst[0] = number_class;
        *len = 1;
        return CN_OK;
    }
    // An exponent of zero has a single encoding whatever its sign, so equal values give equal keys.
    exp_negative = exp_negative && exp_abs != 0;
    uint32_t exp_bytes = (uint32_t)(71 - __builtin_clzll(exp_abs | 1)) / 8;
    if (cap < 2 + exp_bytes) return CN_ERR_INTERNAL;
    uint8_t complement = number_class == FMT_NUM_NEGATIVE ? 0xFF : 0;
    uint8_t exp_complement = exp_negative ? 0xFF : 0;
    dst[0] = number_class;
    dst[1] = (uint8_t)((exp_negative ? EXP_NEGATIVE_BASE - exp_bytes : EXP_POSITIVE_BASE + exp_bytes) ^ complement);
    for (uint32_t i = 0; i < exp_bytes; i++)
        dst[2 + i] = (uint8_t)((exp_abs >> (8 * (exp_bytes - 1 - i))) ^ exp_complement ^ complement);
    *state = (struct fmt_numkey){.complement_mask = complement};
    *len = 2 + exp_bytes;
    return CN_OK;
}

cn_status fmt_key_number_digits(struct fmt_numkey *state, const uint8_t *base100, uint32_t n, bool last, uint8_t *dst,
                                uint32_t cap, uint32_t *len)
{
    *len = 0;
    // The final digit is written as 2d, so it must exist in the last piece; d1 and dk are non-zero.
    if (state->finished || cap < n || (last && (n == 0 || base100[n - 1] == 0)) ||
        (!state->has_digits && n != 0 && base100[0] == 0))
        return CN_ERR_INTERNAL;
    uint8_t complement = state->complement_mask;
    uint8_t too_big = 0;
    for (uint32_t i = 0; i < n; i++) {
        too_big |= (uint8_t)(base100[i] > BASE100_DIGIT_MAX);
        dst[i] = (uint8_t)((2 * base100[i] + 1) ^ complement);
    }
    if (too_big != 0) return CN_ERR_INTERNAL;
    if (last) dst[n - 1] ^= 1;
    state->finished = last;
    state->has_digits = state->has_digits || n != 0;
    *len = n;
    return CN_OK;
}

cn_status fmt_key_cut(cn_slice head400, const uint8_t hash[FMT_KEY_HASH_BYTES], bool with_disamb, uint32_t disamb,
                      uint8_t *dst, uint32_t cap, uint32_t *len)
{
    *len = 0;
    uint32_t size = FMT_KEY_CUT_PREFIX + 2 + FMT_KEY_HASH_BYTES + (with_disamb ? FMT_KEY_DISAMB_BYTES : 0);
    if (head400.len != FMT_KEY_CUT_PREFIX || cap < size) return CN_ERR_INTERNAL;
    base_wcursor cur = {dst, dst + size};
    bool ok = base_wr_bytes(&cur, head400.ptr, FMT_KEY_CUT_PREFIX) &&
              base_wr_u8(&cur, (uint8_t)(FMT_KEY_CUT_MARK >> 8)) && base_wr_u8(&cur, (uint8_t)FMT_KEY_CUT_MARK) &&
              base_wr_bytes(&cur, hash, FMT_KEY_HASH_BYTES) && (!with_disamb || base_wr_u32be(&cur, disamb));
    CN_ASSERT(ok);
    *len = size;
    return CN_OK;
}

static void key_hash_siphash(const uint8_t key16[16], struct fmt_hash_state *state, cn_slice bytes, bool last,
                             uint8_t out[16])
{
    if (!state->started) {
        base_siphash_init(&state->sip, key16, 2, 4, true);
        state->started = true;
    }
    base_siphash_update(&state->sip, bytes.ptr, bytes.len);
    if (!last) return;
    state->started = false;
    uint64_t high = 0;
    uint64_t low = base_siphash_final(&state->sip, &high);
    base_wcursor cur = {out, out + FMT_KEY_HASH_BYTES};
    bool ok = base_wr_u64le(&cur, low) && base_wr_u64le(&cur, high);
    CN_ASSERT(ok);
}

void (*fmt_key_hash)(const uint8_t key16[16], struct fmt_hash_state *state, cn_slice bytes, bool last,
                     uint8_t out[16]) = key_hash_siphash;
