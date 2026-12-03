/* Order-preserving number keys, cut long components and their keyed hash. */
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
    // An exponent of zero has one encoding whatever its sign, so equal values give equal keys.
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

static bool names_set(uint8_t kind)
{
    return kind == FMT_NAME_LABEL_SET || kind == FMT_NAME_PROP_SET;
}

static bool names_head(uint8_t kind, base_wcursor *cur)
{
    return kind >= FMT_NAME_LABEL && kind <= FMT_NAME_SCHEMA && base_wr_u8(cur, FMT_KS_NAMES >> 8) &&
           base_wr_u8(cur, FMT_KS_NAMES & 0xFF) && base_wr_u8(cur, kind);
}

bool fmt_names_key_encode_name(uint8_t kind, cn_slice name, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = !names_set(kind) && names_head(kind, &cur) && base_utf8_check(name.ptr, name.len) == name.len;
    for (uint64_t i = 0; ok && i < name.len; i++)
        ok = base_wr_u8(&cur, name.ptr[i]) && (name.ptr[i] != 0 || base_wr_u8(&cur, 0xFF));
    ok = ok && base_wr_u8(&cur, 0) && base_wr_u8(&cur, 0);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_names_key_encode_set(uint8_t kind, const uint64_t *ids, uint32_t n, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = names_set(kind) && names_head(kind, &cur);
    for (uint32_t i = 0; ok && i < n; i++)
        ok = (i == 0 || ids[i - 1] < ids[i]) && base_wr_u8(&cur, 1) && base_wr_u64be(&cur, ids[i]);
    ok = ok && base_wr_u8(&cur, 0);
    return fmt_wr_commit(out, cur, ok);
}

/* The component ends at its terminator; in a name, 0x00 is followed by 0xFF (a 0x00 byte) or 0x00 (the end), and the
 * bytes are UTF-8. */
static bool names_component(base_cursor *cur, uint8_t kind, struct fmt_names_key *out)
{
    const uint8_t *start = cur->p;
    const uint8_t *run_start = cur->p;
    uint64_t prev = 0;
    for (;;) {
        uint8_t byte = 0;
        if (!base_rd_u8(cur, &byte)) return false;
        if (names_set(kind)) {
            uint64_t id = 0;
            if (byte == 0) break;
            if (byte != 1 || !base_rd_u64be(cur, &id) || (out->n_ids != 0 && id <= prev)) return false;
            prev = id;
            out->n_ids++;
        } else if (byte == 0) {
            // UTF-8 never holds 0x00 inside a character, so each run between escapes is checked alone.
            size_t run = (size_t)(cur->p - 1 - run_start);
            if (base_utf8_check(run_start, run) != run || !base_rd_u8(cur, &byte) || (byte != 0 && byte != 0xFF))
                return false;
            run_start = cur->p;
            if (byte == 0) break;
        }
    }
    out->component = (cn_slice){start, (uint64_t)(cur->p - start)};
    return true;
}

bool fmt_names_key_decode(base_cursor *input, struct fmt_names_key *out)
{
    base_cursor cur = *input;
    uint8_t tag_high = 0;
    uint8_t tag_low = 0;
    *out = (struct fmt_names_key){0};
    bool ok = base_rd_u8(&cur, &tag_high) && base_rd_u8(&cur, &tag_low) && (tag_high << 8 | tag_low) == FMT_KS_NAMES &&
              base_rd_u8(&cur, &out->kind) && out->kind >= FMT_NAME_LABEL && out->kind <= FMT_NAME_SCHEMA &&
              names_component(&cur, out->kind, out);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}
