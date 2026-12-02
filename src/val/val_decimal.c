/* Exact decimal parse, text, sum, difference and product, streamed: limbs are read in place and written least
 * significant first, so a long result never sits in memory. */
#include "val_internal.h"

enum : uint64_t {
    /* A result beyond 2^32 limbs (38 billion digits) only comes from aligning two far-apart scales. */
    LIMBS_MAX = 1ull << 32,
    SCALE_MAX = INT64_MAX,
};
enum : uint32_t { CHUNK = 256, OWN_LIMBS = 3, PRODUCT_LIMBS = 2 * (FMT_INLINE_VALUE_MAX / 4) };

static const uint32_t pow10[9] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000};

/* sign x limbs x 10^-scale, limbs borrowed from a decimal body or owned for an integer. */
struct dec {
    const uint8_t *limb_bytes;
    uint64_t n;
    int64_t scale;
    bool negative;
    uint32_t own[OWN_LIMBS];
};

static bool dec_from_ref(const val_ref *value, struct dec *number)
{
    *number = (struct dec){0};
    if (value->tag == FMT_TAG_INTEGER) {
        uint64_t magnitude = value->u.i < 0 ? 0 - (uint64_t)value->u.i : (uint64_t)value->u.i;
        for (; magnitude != 0; magnitude /= VAL_LIMB_BASE)
            number->own[number->n++] = (uint32_t)(magnitude % VAL_LIMB_BASE);
        number->negative = value->u.i < 0;
        return true;
    }
    if (value->tag != FMT_TAG_DECIMAL) return false;
    base_cursor body = {value->u.s.ptr + 9, value->u.s.ptr + value->u.s.len};
    bool ok = base_rd_leb128(&body, &number->n);
    CN_ASSERT(ok && base_cursor_remaining(&body) == 4 * number->n);
    number->limb_bytes = body.p;
    number->negative = value->u.s.ptr[0] != 0;
    number->scale = val_rd_i64(value->u.s.ptr + 1);
    return true;
}

static uint32_t dec_limb(const struct dec *number, uint64_t index)
{
    if (index >= number->n) return 0;
    return number->limb_bytes ? val_rd_u32(number->limb_bytes + 4 * index) : number->own[index];
}

/* A number's limbs times 10^(9 q + r): limb k mixes the low part of limb k - q and the high part of limb k - q - 1. */
struct aligned {
    const struct dec *number;
    uint64_t q;
    uint32_t factor;
    uint64_t len;
};

static uint32_t aligned_limb(const struct aligned *shifted, uint64_t pos)
{
    if (pos < shifted->q) return 0;
    uint64_t low = (uint64_t)dec_limb(shifted->number, pos - shifted->q) * shifted->factor % VAL_LIMB_BASE;
    uint64_t high = pos > shifted->q
                        ? (uint64_t)dec_limb(shifted->number, pos - shifted->q - 1) * shifted->factor / VAL_LIMB_BASE
                        : 0;
    return (uint32_t)(low + high);
}

static bool align(const struct dec *number, int64_t scale, struct aligned *shifted)
{
    uint64_t shift = (uint64_t)scale - (uint64_t)number->scale;
    *shifted = (struct aligned){number, shift / 9, pow10[shift % 9], 0};
    if (number->n == 0) return true;
    return !ckd_add(&shifted->len, number->n + 1, shifted->q) && shifted->len <= LIMBS_MAX;
}

static int aligned_compare(const struct aligned *left, const struct aligned *right)
{
    uint64_t pos = left->len > right->len ? left->len : right->len;
    while (pos-- > 0) {
        int order = val_sign(aligned_limb(left, pos), aligned_limb(right, pos));
        if (order != 0) return order;
    }
    return 0;
}

/* The decimal head: tag, sign, scale, limb count; the limbs follow. */
static void put_head(struct val_out *out, bool negative, int64_t scale, uint64_t n)
{
    uint8_t fixed[9] = {negative && n != 0};
    for (uint32_t i = 0; i < 8; i++) fixed[1 + i] = (uint8_t)((uint64_t)scale >> (8 * i));
    uint8_t bytes[24];
    base_wcursor cur = {bytes, bytes + sizeof bytes};
    struct fmt_value_head head = {.fixed = {fixed, sizeof fixed}, .count = n, .tag = FMT_TAG_DECIMAL};
    bool ok = fmt_value_head_encode(&head, &cur);
    CN_ASSERT(ok);
    val_out_put(out, bytes, (uint64_t)(cur.p - bytes));
}

static void put_limb(struct val_out *out, uint32_t limb)
{
    uint8_t bytes[4] = {(uint8_t)limb, (uint8_t)(limb >> 8), (uint8_t)(limb >> 16), (uint8_t)(limb >> 24)};
    val_out_put(out, bytes, sizeof bytes);
}

/* |big| + |small| or |big| - |small| (big not smaller), in two passes: the first finds the top non-zero limb. */
static void put_sum(struct val_out *out, const struct aligned *big, const struct aligned *small, bool subtract,
                    bool negative, int64_t scale)
{
    uint64_t len = big->len + 1;
    uint64_t top = 0;
    for (uint32_t pass = 0; pass < 2; pass++) {
        if (pass == 1) put_head(out, negative, scale, top);
        int64_t carry = 0;
        for (uint64_t pos = 0; pos < (pass == 0 ? len : top) && out->status == CN_OK; pos++) {
            int64_t limb = (int64_t)aligned_limb(big, pos) + carry;
            limb += subtract ? -(int64_t)aligned_limb(small, pos) : (int64_t)aligned_limb(small, pos);
            carry = limb < 0 ? -1 : limb >= VAL_LIMB_BASE ? 1 : 0;
            limb -= carry * VAL_LIMB_BASE;
            if (pass == 0 && limb != 0) top = pos + 1;
            if (pass == 1) put_limb(out, (uint32_t)limb);
        }
    }
}

static cn_status add_signed(const val_ref *left, const val_ref *right, bool flip_b, struct val_sink *sink)
{
    struct dec left_dec;
    struct dec right_dec;
    struct aligned left_aligned;
    struct aligned right_aligned;
    if (!dec_from_ref(left, &left_dec) || !dec_from_ref(right, &right_dec)) return CN_ERR_TYPE;
    right_dec.negative ^= flip_b;
    int64_t scale = left_dec.scale > right_dec.scale ? left_dec.scale : right_dec.scale;
    if (!align(&left_dec, scale, &left_aligned) || !align(&right_dec, scale, &right_aligned)) return CN_ERR_ARGUMENT;
    bool swap = aligned_compare(&left_aligned, &right_aligned) < 0;
    const struct aligned *big = swap ? &right_aligned : &left_aligned;
    const struct aligned *small = swap ? &left_aligned : &right_aligned;
    struct val_out out = {.sink = sink};
    put_sum(&out, big, small, left_dec.negative != right_dec.negative, big->number->negative, scale);
    return val_out_flush(&out);
}

cn_status val_dec_add(const val_ref *left, const val_ref *right, struct val_sink *sink)
{
    return add_signed(left, right, false, sink);
}

cn_status val_dec_sub(const val_ref *left, const val_ref *right, struct val_sink *sink)
{
    return add_signed(left, right, true, sink);
}

/* Column sums keep products' low and high halves apart, so 250 products of two limbs never overflow. */
cn_status val_dec_mul(const val_ref *left, const val_ref *right, struct val_sink *sink)
{
    struct dec left_dec;
    struct dec right_dec;
    int64_t scale = 0;
    if (!dec_from_ref(left, &left_dec) || !dec_from_ref(right, &right_dec)) return CN_ERR_TYPE;
    if (ckd_add(&scale, left_dec.scale, right_dec.scale) || scale == INT64_MIN) return CN_ERR_ARGUMENT;
    CN_ASSERT(left_dec.n + right_dec.n <= PRODUCT_LIMBS);
    uint32_t limbs[PRODUCT_LIMBS];
    uint64_t n = 0;
    uint64_t carry = 0;
    for (uint64_t pos = 0; left_dec.n != 0 && right_dec.n != 0 && pos < left_dec.n + right_dec.n; pos++) {
        uint64_t low = carry;
        uint64_t high = 0;
        uint64_t first = pos >= right_dec.n ? pos - right_dec.n + 1 : 0;
        for (uint64_t i = first; i <= pos && i < left_dec.n; i++) {
            uint64_t product = (uint64_t)dec_limb(&left_dec, i) * dec_limb(&right_dec, pos - i);
            low += product % VAL_LIMB_BASE;
            high += product / VAL_LIMB_BASE;
        }
        limbs[pos] = (uint32_t)(low % VAL_LIMB_BASE);
        carry = high + low / VAL_LIMB_BASE;
        if (limbs[pos] != 0) n = pos + 1;
    }
    struct val_out out = {.sink = sink};
    put_head(&out, left_dec.negative != right_dec.negative, scale, n);
    for (uint64_t pos = 0; pos < n; pos++) put_limb(&out, limbs[pos]);
    return val_out_flush(&out);
}

/* Reads text one chunk at a time, forward or backward. */
struct reader {
    const struct base_src *src;
    bool backward;
    uint64_t chunk_off;
    uint32_t chunk_len;
    uint8_t chunk[CHUNK];
};

static cn_status char_at(struct reader *reader, uint64_t off, uint8_t *byte)
{
    if (off < reader->chunk_off || off >= reader->chunk_off + reader->chunk_len) {
        reader->chunk_off = !reader->backward ? off : off >= CHUNK - 1 ? off - (CHUNK - 1) : 0;
        reader->chunk_len = 0;
        CN_TRY(reader->src->read_at(reader->src, reader->chunk_off, reader->chunk, CHUNK, &reader->chunk_len));
        if (off >= reader->chunk_off + reader->chunk_len) return CN_ERR_ARGUMENT;
    }
    *byte = reader->chunk[off - reader->chunk_off];
    return CN_OK;
}

static bool is_digit(uint8_t byte)
{
    return byte >= '0' && byte <= '9';
}

/* What the forward pass learns: where the digits end, how many are significant and fractional, and the scale. */
struct parsed {
    bool negative;
    uint64_t digits_end;
    uint64_t significant;
    uint64_t fraction;
    int64_t scale;
};

/* The exponent's digits; past 2^64 the scale is out of range whatever the fraction. */
static cn_status exponent_read(struct reader *reader, uint64_t off, struct parsed *parsed)
{
    uint8_t byte = 0;
    bool exp_negative = false;
    uint64_t exponent = 0;
    if (off < reader->src->len) CN_TRY(char_at(reader, off, &byte));
    if (off < reader->src->len && (byte == '+' || byte == '-')) {
        exp_negative = byte == '-';
        off++;
    }
    if (off == reader->src->len) return CN_ERR_ARGUMENT;
    for (; off < reader->src->len; off++) {
        CN_TRY(char_at(reader, off, &byte));
        if (!is_digit(byte) || ckd_mul(&exponent, exponent, 10) || ckd_add(&exponent, exponent, (uint64_t)(byte - '0')))
            return CN_ERR_ARGUMENT;
    }
    // scale = fraction - exponent, kept within +-(2^63 - 1).
    uint64_t magnitude = 0;
    bool scale_negative = !exp_negative && exponent > parsed->fraction;
    if (exp_negative && ckd_add(&magnitude, parsed->fraction, exponent)) return CN_ERR_ARGUMENT;
    if (!exp_negative) magnitude = scale_negative ? exponent - parsed->fraction : parsed->fraction - exponent;
    if (magnitude > SCALE_MAX) return CN_ERR_ARGUMENT;
    parsed->scale = scale_negative ? -(int64_t)magnitude : (int64_t)magnitude;
    return CN_OK;
}

static cn_status forward_pass(struct reader *reader, struct parsed *parsed)
{
    uint64_t off = 0;
    uint8_t byte = 0;
    bool point = false;
    bool any_digit = false;
    *parsed = (struct parsed){0};
    if (reader->src->len > 0) CN_TRY(char_at(reader, 0, &byte));
    if (reader->src->len > 0 && (byte == '+' || byte == '-')) {
        parsed->negative = byte == '-';
        off++;
    }
    for (; off < reader->src->len; off++) {
        CN_TRY(char_at(reader, off, &byte));
        if (byte == '.' && !point) {
            point = true;
            continue;
        }
        if (!is_digit(byte)) break;
        any_digit = true;
        if (point) parsed->fraction++;
        if (parsed->significant > 0 || byte != '0') parsed->significant++;
    }
    if (!any_digit) return CN_ERR_ARGUMENT;
    parsed->digits_end = off;
    if (off == reader->src->len) {
        if (parsed->fraction > SCALE_MAX) return CN_ERR_ARGUMENT;
        parsed->scale = (int64_t)parsed->fraction;
        return CN_OK;
    }
    if (byte != 'e' && byte != 'E') return CN_ERR_ARGUMENT;
    return exponent_read(reader, off + 1, parsed);
}

cn_status val_dec_parse(const struct base_src *text, struct val_sink *sink)
{
    struct reader reader = {.src = text};
    struct parsed parsed;
    CN_TRY(forward_pass(&reader, &parsed));
    uint64_t n = parsed.significant / 9 + (parsed.significant % 9 != 0);
    struct val_out out = {.sink = sink};
    put_head(&out, parsed.negative, parsed.scale, n);
    reader.backward = true;
    // Backward from the last digit, nine digits a limb; the point is skipped.
    uint64_t off = parsed.digits_end;
    for (uint64_t limb_index = 0; limb_index < n && out.status == CN_OK; limb_index++) {
        uint32_t limb = 0;
        uint64_t left = limb_index + 1 < n ? 9 : parsed.significant - 9 * limb_index;
        for (uint32_t place = 0; place < left; off--) {
            uint8_t byte = 0;
            CN_TRY(char_at(&reader, off - 1, &byte));
            if (byte == '.') continue;
            limb += (uint32_t)(byte - '0') * pow10[place++];
        }
        put_limb(&out, limb);
    }
    return val_out_flush(&out);
}

static void put_zeros(struct val_out *out, uint64_t count)
{
    uint8_t zeros[64];
    memset(zeros, '0', sizeof zeros);
    while (count > 0 && out->status == CN_OK) {
        uint64_t take = count < sizeof zeros ? count : sizeof zeros;
        val_out_put(out, zeros, take);
        count -= take;
    }
}

/* Zero prints as one digit 0, so 0 with scale 2 is 0.00. */
cn_status val_dec_text(const val_ref *value, struct val_sink *sink)
{
    struct dec number;
    if (!dec_from_ref(value, &number)) return CN_ERR_TYPE;
    struct val_out out = {.sink = sink};
    if (number.negative) val_out_byte(&out, '-');
    uint64_t limbs = number.n == 0 ? 1 : number.n;
    uint32_t top_digits = 1;
    while (top_digits < 9 && dec_limb(&number, limbs - 1) >= pow10[top_digits]) top_digits++;
    uint64_t len = top_digits + 9 * (limbs - 1);
    uint64_t whole = number.scale <= 0 ? len : (uint64_t)number.scale < len ? len - (uint64_t)number.scale : 0;
    if (whole == 0) {
        val_out_put(&out, (const uint8_t *)"0.", 2);
        put_zeros(&out, (uint64_t)number.scale - len);
    }
    uint64_t pos = 0;
    for (uint64_t left = limbs; left > 0 && out.status == CN_OK; left--) {
        uint32_t limb = dec_limb(&number, left - 1);
        for (uint32_t place = left == limbs ? top_digits : 9; place > 0; place--, pos++) {
            if (pos == whole && whole != 0) val_out_byte(&out, '.');
            val_out_byte(&out, (uint8_t)('0' + limb / pow10[place - 1] % 10));
        }
    }
    if (number.scale < 0 && number.n != 0) put_zeros(&out, 0 - (uint64_t)number.scale);
    return val_out_flush(&out);
}
