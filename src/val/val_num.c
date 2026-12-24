/* Integers, floats, decimals and duration lengths as one kind of number: the base-100 key digits of fmt, read in
 * place. */
#include "val_internal.h"

static const uint32_t pow10[10] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};

/* The limbs of a large decimal come through its cache, which is centred on the missed index because digits are read in
 * either direction. A read error gives 0 and stays in the status of the large value. */
uint32_t val_large_limb(const struct val_num *num, uint64_t index)
{
    struct val_large *large = num->large;
    CN_ASSERT(index < num->n_limbs);
    if (index < large->cache_first || index - large->cache_first >= large->cache_n) {
        uint64_t first = index > VAL_LIMB_CACHE / 2 ? index - VAL_LIMB_CACHE / 2 : 0;
        uint64_t n = num->n_limbs - first < VAL_LIMB_CACHE ? num->n_limbs - first : VAL_LIMB_CACHE;
        large->cache_first = first;
        large->cache_n = 0;
        if (!val_large_read(large, num->limbs_at + 4 * first, large->limbs, (uint32_t)(4 * n))) return 0;
        large->cache_n = (uint32_t)n;
    }
    return val_rd_u32(large->limbs + 4 * (index - large->cache_first));
}

static uint32_t limb_at(const struct val_num *num, uint64_t index)
{
    if (num->large != nullptr) return val_large_limb(num, index);
    return num->limb_bytes ? val_rd_u32(num->limb_bytes + 4 * index) : num->own[index];
}

static uint32_t digit_count(uint32_t limb)
{
    uint32_t count = 1;
    while (count < 9 && limb >= pow10[count]) count++;
    return count;
}

/* The decimal digit at index, counted from the most significant. 0 past the significant digits or before them. */
static uint32_t decimal_digit(const struct val_num *num, int64_t index)
{
    if (index < 0 || (uint64_t)index >= num->n_digits) return 0;
    uint64_t pos = (uint64_t)index;
    if (pos < num->top_digits) return limb_at(num, num->n_limbs - 1) / pow10[num->top_digits - 1 - pos] % 10;
    pos -= num->top_digits;
    return limb_at(num, num->n_limbs - 2 - pos / 9) / pow10[8 - pos % 9] % 10;
}

uint32_t val_num_decimal_digits(const struct val_num *num, uint8_t *dst, uint32_t cap, bool *more)
{
    uint32_t n = num->n_digits < cap ? (uint32_t)num->n_digits : cap;
    for (uint32_t i = 0; i < n; i++) dst[i] = (uint8_t)decimal_digit(num, i);
    *more = num->n_digits > cap;
    return n;
}

static uint8_t base100_digit(const struct val_num *num, uint64_t index)
{
    int64_t first = (int64_t)(2 * index) - (int64_t)num->shift;
    return (uint8_t)(decimal_digit(num, first) * 10 + decimal_digit(num, first + 1));
}

/* Finishes a number from its limbs: D = limbs, value = D x 10^exp10, sign from negative. */
static void num_finish(struct val_num *num, bool negative, int64_t exp10)
{
    if (num->n_limbs == 0) {
        num->number_class = FMT_NUM_ZERO;
        return;
    }
    num->number_class = negative ? FMT_NUM_NEGATIVE : FMT_NUM_POSITIVE;
    num->top_digits = digit_count(limb_at(num, num->n_limbs - 1));
    uint64_t full_digits = num->top_digits + 9 * (num->n_limbs - 1);
    uint64_t trailing = 0;
    uint64_t low = 0;
    while (low + 1 < num->n_limbs && limb_at(num, low) == 0) low++, trailing += 9;
    for (uint32_t limb = limb_at(num, low); limb % 10 == 0; limb /= 10) trailing++;
    num->n_digits = full_digits - trailing;
    // 0.D x 10^(digits + exp10) with exp10 = 2q + r. An odd decimal exponent takes one leading zero digit.
    uint64_t parity = (uint64_t)exp10 & 1;
    int64_t half = (exp10 - (int64_t)parity) / 2;
    num->shift = (uint32_t)((full_digits + parity) & 1);
    int64_t exp100 = half + (int64_t)((full_digits + parity + 1) / 2);
    num->exp_negative = exp100 < 0;
    num->exp_abs = exp100 < 0 ? 0 - (uint64_t)exp100 : (uint64_t)exp100;
    num->n_base100 = (num->n_digits + num->shift + 1) / 2;
}

static void own_from_u64(struct val_num *num, uint64_t magnitude)
{
    for (num->n_limbs = 0; magnitude != 0; magnitude /= VAL_LIMB_BASE)
        num->own[num->n_limbs++] = (uint32_t)(magnitude % VAL_LIMB_BASE);
}

static void own_multiply(struct val_num *num, uint32_t factor)
{
    uint64_t carry = 0;
    for (uint64_t i = 0; i < num->n_limbs; i++) {
        uint64_t product = (uint64_t)num->own[i] * factor + carry;
        num->own[i] = (uint32_t)(product % VAL_LIMB_BASE);
        carry = product / VAL_LIMB_BASE;
    }
    for (; carry != 0; carry /= VAL_LIMB_BASE) {
        CN_ASSERT(num->n_limbs < VAL_NUM_OWN_LIMBS);
        num->own[num->n_limbs++] = (uint32_t)(carry % VAL_LIMB_BASE);
    }
}

/* A double is exactly m x 2^e. This is m x 2^e for e >= 0 and m x 5^-e x 10^e for e below 0, with at most 767
 * digits. */
static void num_from_float(double value, struct val_num *num)
{
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof bits);
    bool negative = bits >> 63 != 0;
    uint32_t exp_field = (uint32_t)(bits >> 52) & 0x7FF;
    uint64_t mantissa = bits & ((1ull << 52) - 1);
    if (exp_field == 0x7FF) {
        num->number_class = mantissa != 0 ? FMT_NUM_NAN : negative ? FMT_NUM_NEG_INFINITY : FMT_NUM_POS_INFINITY;
        return;
    }
    if (exp_field != 0) mantissa |= 1ull << 52;
    int64_t exp2 = (int64_t)(exp_field != 0 ? exp_field : 1) - 1075;
    for (; mantissa != 0 && (mantissa & 1) == 0; mantissa >>= 1) exp2++;
    own_from_u64(num, mantissa);
    // The factors stay below 2^31, so a limb times a factor fits in 64 bits.
    static const uint32_t pow5[14] = {1,     5,      25,      125,     625,      3125,      15625,
                                      78125, 390625, 1953125, 9765625, 48828125, 244140625, 1220703125};
    for (int64_t rest = exp2; rest > 0; rest -= 30) own_multiply(num, 1u << (rest < 30 ? rest : 30));
    for (int64_t rest = -exp2; rest > 0; rest -= 13) own_multiply(num, pow5[rest < 13 ? rest : 13]);
    num_finish(num, negative, exp2 >= 0 ? 0 : exp2);
}

bool val_num_from_ref(const val_ref *value, struct val_num *num)
{
    *num = (struct val_num){0};
    switch (value->tag) {
    case FMT_TAG_INTEGER:
        own_from_u64(num, value->u.i < 0 ? 0 - (uint64_t)value->u.i : (uint64_t)value->u.i);
        num_finish(num, value->u.i < 0, 0);
        return true;
    case FMT_TAG_FLOAT: num_from_float(value->u.f, num); return true;
    case FMT_TAG_DECIMAL: {
        base_cursor body = {value->u.s.ptr + 9, value->u.s.ptr + value->u.s.len};
        bool ok = base_rd_leb128(&body, &num->n_limbs);
        CN_ASSERT(ok && base_cursor_remaining(&body) == 4 * num->n_limbs);
        num->limb_bytes = body.p;
        num->scale = val_rd_i64(value->u.s.ptr + 1);
        num_finish(num, value->u.s.ptr[0] != 0, 0 - num->scale);
        return true;
    }
    default: return false;
    }
}

/* The head is the same as inline (sign, scale and limb count), but is read here from the large value. The limbs stay
 * there. */
bool val_num_from_span(const struct val_span *body, struct val_num *num)
{
    uint8_t head[19];
    struct val_large *large = body->large;
    *num = (struct val_num){0};
    uint32_t n = body->len < sizeof head ? (uint32_t)body->len : (uint32_t)sizeof head;
    if (!val_large_read(large, body->off, head, n)) return false;
    base_cursor cur = {head + 9, head + n};
    if (n < 10 || head[0] > 1 || !base_rd_leb128(&cur, &num->n_limbs)) return val_large_fail(large);
    uint64_t start = (uint64_t)(cur.p - head);
    if (num->n_limbs > (body->len - start) / 4 || 4 * num->n_limbs != body->len - start) return val_large_fail(large);
    num->large = large;
    num->limbs_at = body->off + start;
    large->cache_n = 0;
    int64_t scale = val_rd_i64(head + 1);
    if (scale == INT64_MIN || num->n_limbs == 0 || limb_at(num, num->n_limbs - 1) == 0) return val_large_fail(large);
    num->scale = scale;
    num_finish(num, head[0] != 0, 0 - scale);
    return large->status == CN_OK;
}

cn_status val_dec_double(struct buf_pool *pool, const val_ref *value, double *out)
{
    struct val_num num;
    struct val_large large;
    if (value->tag == FMT_TAG_LOB_REF) {
        val_large_init(&large, pool, value);
        if (large.loc.lob.inner_tag != FMT_TAG_DECIMAL) return CN_ERR_TYPE;
        struct val_span body = {.large = &large, .len = large.loc.lob.len};
        if (!val_num_from_span(&body, &num)) return large.status;
    } else if (!val_num_from_ref(value, &num))
        return CN_ERR_TYPE;
    *out = val_num_to_double(&num);
    return num.large ? large.status : CN_OK;
}

/* 128-bit two's complement as two words, sufficient for months * 2,629,746 * 10^9 plus the rest. */
struct wide {
    uint64_t high;
    uint64_t low;
};

static struct wide wide_add(struct wide left, struct wide right)
{
    uint64_t low = left.low + right.low;
    return (struct wide){left.high + right.high + (low < left.low), low};
}

static struct wide wide_times(int64_t value, uint64_t factor)
{
    uint64_t magnitude = value < 0 ? 0 - (uint64_t)value : (uint64_t)value;
    uint64_t lo_lo = (magnitude & 0xFFFFFFFF) * (factor & 0xFFFFFFFF);
    uint64_t hi_lo = (magnitude >> 32) * (factor & 0xFFFFFFFF);
    uint64_t lo_hi = (magnitude & 0xFFFFFFFF) * (factor >> 32);
    uint64_t hi_hi = (magnitude >> 32) * (factor >> 32);
    uint64_t middle = (lo_lo >> 32) + (hi_lo & 0xFFFFFFFF) + (lo_hi & 0xFFFFFFFF);
    struct wide product = {hi_hi + (hi_lo >> 32) + (lo_hi >> 32) + (middle >> 32),
                           (middle << 32) | (lo_lo & 0xFFFFFFFF)};
    if (value >= 0) return product;
    return wide_add((struct wide){~product.high, ~product.low}, (struct wide){0, 1});
}

void val_num_from_duration(const uint8_t *fixed, struct val_num *num)
{
    *num = (struct val_num){0};
    struct wide total = wide_times(val_rd_i64(fixed), 2629746000000000);
    total = wide_add(total, wide_times(val_rd_i64(fixed + 8), 86400000000000));
    total = wide_add(total, wide_times(val_rd_i64(fixed + 16), 1000000000));
    total = wide_add(total, wide_times((int32_t)val_rd_u32(fixed + 24), 1));
    bool negative = total.high >> 63 != 0;
    if (negative) total = wide_add((struct wide){~total.high, ~total.low}, (struct wide){0, 1});
    // Long division of four 32-bit words by 10^9. The remainder of each pass is a limb.
    uint32_t words[4] = {(uint32_t)(total.high >> 32), (uint32_t)total.high, (uint32_t)(total.low >> 32),
                         (uint32_t)total.low};
    while ((words[0] | words[1] | words[2] | words[3]) != 0) {
        uint64_t rest = 0;
        for (uint32_t i = 0; i < 4; i++) {
            uint64_t part = rest << 32 | words[i];
            words[i] = (uint32_t)(part / VAL_LIMB_BASE);
            rest = part % VAL_LIMB_BASE;
        }
        num->own[num->n_limbs++] = (uint32_t)rest;
    }
    num_finish(num, negative, 0);
}

void val_interval_of(const uint8_t *fixed, struct val_interval *interval)
{
    uint8_t daytime[28];
    memcpy(daytime, fixed, sizeof daytime);
    memset(daytime, 0, 8);
    interval->months = val_rd_i64(fixed);
    val_num_from_duration(daytime, &interval->daytime);
    bool has_daytime = interval->daytime.number_class != FMT_NUM_ZERO;
    bool negative = interval->months < 0 || interval->daytime.number_class == FMT_NUM_NEGATIVE;
    if (interval->months != 0 && has_daytime)
        interval->order_class = VAL_INTERVAL_MIXED;
    else if (interval->months == 0 && !has_daytime)
        interval->order_class = VAL_INTERVAL_ZERO;
    else
        interval->order_class =
            (uint8_t)((negative ? VAL_INTERVAL_NEGATIVE_MONTHS : VAL_INTERVAL_POSITIVE_MONTHS) + has_daytime);
}

int val_interval_compare(const struct val_interval *left, const struct val_interval *right)
{
    int order = val_sign(left->order_class, right->order_class);
    if (order == 0) order = val_sign(left->months, right->months);
    return order != 0 ? order : val_num_compare(&left->daytime, &right->daytime);
}

bool val_negative_zero(const val_ref *value)
{
    uint64_t bits = 0;
    memcpy(&bits, &value->u.f, sizeof bits);
    return value->tag == FMT_TAG_FLOAT && bits == UINT64_C(1) << 63;
}

int val_num_compare(const struct val_num *left, const struct val_num *right)
{
    if (left->number_class != right->number_class) return left->number_class < right->number_class ? -1 : 1;
    if (left->number_class != FMT_NUM_NEGATIVE && left->number_class != FMT_NUM_POSITIVE) return 0;
    int flip = left->number_class == FMT_NUM_NEGATIVE ? -1 : 1;
    if (left->exp_negative != right->exp_negative) return (left->exp_negative ? -1 : 1) * flip;
    if (left->exp_abs != right->exp_abs) {
        int larger = left->exp_abs > right->exp_abs ? 1 : -1;
        return (left->exp_negative ? -larger : larger) * flip;
    }
    uint64_t common = left->n_base100 < right->n_base100 ? left->n_base100 : right->n_base100;
    for (uint64_t i = 0; i < common; i++) {
        uint8_t left_digit = base100_digit(left, i);
        uint8_t right_digit = base100_digit(right, i);
        if (left_digit != right_digit) return (left_digit < right_digit ? -1 : 1) * flip;
    }
    return val_sign((int64_t)left->n_base100, (int64_t)right->n_base100) * flip;
}

void val_num_key(const struct val_num *num, struct val_out *out)
{
    enum { PIECE = 64 };
    struct fmt_numkey state;
    uint8_t digits[PIECE];
    uint8_t bytes[PIECE + 16];
    uint32_t len = 0;
    cn_status status = fmt_key_number_begin(&state, (enum fmt_number_class)num->number_class, num->exp_negative,
                                            num->exp_abs, bytes, sizeof bytes, &len);
    CN_ASSERT(status == CN_OK);
    val_out_put(out, bytes, len);
    for (uint64_t done = 0; done < num->n_base100;) {
        uint32_t take = num->n_base100 - done < PIECE ? (uint32_t)(num->n_base100 - done) : PIECE;
        for (uint32_t i = 0; i < take; i++) digits[i] = base100_digit(num, done + i);
        done += take;
        status = fmt_key_number_digits(&state, digits, take, done == num->n_base100, bytes, sizeof bytes, &len);
        CN_ASSERT(status == CN_OK);
        val_out_put(out, bytes, len);
    }
}

void val_out_put(struct val_out *out, const uint8_t *bytes, uint64_t n)
{
    while (n > 0 && out->status == CN_OK) {
        if (out->len == sizeof out->buf) out->status = val_out_flush(out);
        uint64_t room = sizeof out->buf - out->len;
        uint32_t take = (uint32_t)(n < room ? n : room);
        memcpy(out->buf + out->len, bytes, take);
        out->len += take;
        bytes += take;
        n -= take;
    }
}

cn_status val_out_flush(struct val_out *out)
{
    if (out->status == CN_OK && out->len > 0) out->status = out->sink->write(out->sink, out->buf, out->len);
    out->len = 0;
    return out->status;
}
