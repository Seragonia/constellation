/* Exact decimal parse, text, sum, difference and product, streamed: limbs are read in place and written least
 * significant first, so a long result never sits in memory. */
#include "val_internal.h"

enum : uint64_t {
    /* A result beyond 2^32 limbs (38 billion digits) only comes from aligning two far-apart scales. */
    LIMBS_MAX = 1ull << 32,
    SCALE_MAX = INT64_MAX,
};
enum : uint32_t {
    CHUNK = 256,
    OWN_LIMBS = 3,
    /* One limb more than an inline decimal holds; a longer quotient needs paged arrays. */
    QUOTIENT_LIMBS = (FMT_INLINE_VALUE_MAX - 12) / 4 + 1,
};

static const uint32_t pow10[9] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000};

/* sign x limbs x 10^-scale, limbs borrowed from a decimal body or owned for an integer. */
struct dec {
    const uint8_t *limb_bytes;
    const struct val_num *paged;
    uint64_t n;
    int64_t scale;
    bool negative;
    uint32_t own[OWN_LIMBS];
};

static cn_status dec_from_ref(const val_ref *value, struct dec *number)
{
    *number = (struct dec){0};
    if (value->tag == FMT_TAG_INTEGER) {
        uint64_t magnitude = value->u.i < 0 ? 0 - (uint64_t)value->u.i : (uint64_t)value->u.i;
        for (; magnitude != 0; magnitude /= VAL_LIMB_BASE)
            number->own[number->n++] = (uint32_t)(magnitude % VAL_LIMB_BASE);
        number->negative = value->u.i < 0;
        return CN_OK;
    }
    if (value->tag == FMT_TAG_LOB_REF) return CN_ERR_UNSUPPORTED;
    if (value->tag != FMT_TAG_DECIMAL) return CN_ERR_TYPE;
    base_cursor body = {value->u.s.ptr + 9, value->u.s.ptr + value->u.s.len};
    bool ok = base_rd_leb128(&body, &number->n);
    CN_ASSERT(ok && base_cursor_remaining(&body) == 4 * number->n);
    number->limb_bytes = body.p;
    number->negative = value->u.s.ptr[0] != 0;
    number->scale = val_rd_i64(value->u.s.ptr + 1);
    return CN_OK;
}

static uint32_t dec_limb(const struct dec *number, uint64_t index)
{
    if (index >= number->n) return 0;
    if (number->paged) return val_large_limb(number->paged, index);
    CN_ASSERT(number->limb_bytes || index < OWN_LIMBS);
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
/* The tag and head of a decimal of n limbs, into bytes (24); its length. */
static uint32_t head_of(bool negative, int64_t scale, uint64_t n, uint8_t *bytes)
{
    uint8_t fixed[9] = {negative && n != 0};
    for (uint32_t i = 0; i < 8; i++) fixed[1 + i] = (uint8_t)((uint64_t)scale >> (8 * i));
    base_wcursor cur = {bytes, bytes + 24};
    struct fmt_value_head head = {.fixed = {fixed, sizeof fixed}, .count = n, .tag = FMT_TAG_DECIMAL};
    bool ok = fmt_value_head_encode(&head, &cur);
    CN_ASSERT(ok);
    return (uint32_t)(cur.p - bytes);
}

static void put_head(struct val_out *out, bool negative, int64_t scale, uint64_t n)
{
    uint8_t bytes[24];
    val_out_put(out, bytes, head_of(negative, scale, n, bytes));
}

static void put_limb(struct val_out *out, uint32_t limb)
{
    uint8_t bytes[4] = {(uint8_t)limb, (uint8_t)(limb >> 8), (uint8_t)(limb >> 16), (uint8_t)(limb >> 24)};
    val_out_put(out, bytes, sizeof bytes);
}

static bool in_window(const struct aligned *shifted, uint64_t pos)
{
    return pos >= shifted->q && pos < shifted->len;
}

static uint32_t sum_limb(const struct aligned *big, const struct aligned *small, bool subtract, uint64_t pos,
                         int64_t *carry)
{
    int64_t limb = (int64_t)aligned_limb(big, pos) + *carry;
    limb += subtract ? -(int64_t)aligned_limb(small, pos) : (int64_t)aligned_limb(small, pos);
    *carry = limb < 0 ? -1 : limb >= VAL_LIMB_BASE ? 1 : 0;
    return (uint32_t)(limb - *carry * VAL_LIMB_BASE);
}

/* |big| + |small| or |big| - |small| (big not smaller). The first pass finds the top non-zero limb and crosses a gap
 * where both are zero in one step, as it writes nothing a sink could stop: a borrow fills the gap with 999999999, and
 * no carry reaches one, as a window's top limb holds the high part of a shift, below 10^8. The second pass writes the
 * limbs. */
static void put_sum(struct val_out *out, const struct aligned *big, const struct aligned *small, bool subtract,
                    bool negative, int64_t scale)
{
    uint64_t len = big->len + 1;
    uint64_t top = 0;
    int64_t carry = 0;
    for (uint64_t pos = 0; pos < len; pos++) {
        if (in_window(big, pos) || in_window(small, pos)) {
            if (sum_limb(big, small, subtract, pos, &carry) != 0) top = pos + 1;
            continue;
        }
        uint64_t end = len;
        if (big->q > pos && big->q < end) end = big->q;
        if (small->q > pos && small->q < end) end = small->q;
        if (carry < 0) top = end;
        pos = end - 1;
    }
    put_head(out, negative, scale, top);
    carry = 0;
    for (uint64_t pos = 0; pos < top && out->status == CN_OK; pos++)
        put_limb(out, sum_limb(big, small, subtract, pos, &carry));
}

static cn_status add_signed(struct dec left_dec, struct dec right_dec, bool flip_b, struct val_sink *sink)
{
    struct aligned left_aligned;
    struct aligned right_aligned;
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

/* A product has n+m limbs or one fewer. Count before writing the header. */
static cn_status multiply(struct dec left, struct dec right, struct val_sink *sink)
{
    int64_t scale;
    if (ckd_add(&scale, left.scale, right.scale) || scale == INT64_MIN) return CN_ERR_ARGUMENT;
    uint64_t n = left.n && right.n ? left.n + right.n : 0;
    if (n > LIMBS_MAX) return CN_ERR_ARGUMENT;
    struct val_out out = {.sink = sink};
    uint64_t top = 0;
    for (uint32_t pass = 0; pass < 2; pass++) {
        if (pass) put_head(&out, left.negative != right.negative, scale, top);
        uint64_t carry = 0;
        for (uint64_t pos = 0; pos < (pass ? top : n) && out.status == CN_OK; pos++) {
            uint64_t low = carry, high = 0;
            uint64_t first = pos >= right.n ? pos - right.n + 1 : 0;
            for (uint64_t i = first; i <= pos && i < left.n; i++) {
                uint64_t product = (uint64_t)dec_limb(&left, i) * dec_limb(&right, pos - i);
                low += product % VAL_LIMB_BASE;
                high += product / VAL_LIMB_BASE;
            }
            uint32_t limb = (uint32_t)(low % VAL_LIMB_BASE);
            carry = high + low / VAL_LIMB_BASE;
            if (pass) put_limb(&out, limb);
            else if (limb) top = pos + 1;
        }
    }
    return val_out_flush(&out);
}

/* The sum of three, adding two of opposite signs first so only a true overflow fails; then *sum keeps its sign. */
static bool sum3(int64_t one, int64_t two, int64_t three, int64_t *sum)
{
    if ((one < 0) == (two < 0) && (one < 0) != (three < 0)) {
        int64_t swap = three;
        three = two;
        two = swap;
    }
    if (!ckd_add(sum, one, two) && !ckd_add(sum, *sum, three)) return true;
    *sum = three < 0 ? INT64_MIN : INT64_MAX;
    return false;
}

/* Long division uses the same base-10^9 digits in a small local array or in temp pages. */
struct digits {
    uint32_t *local;
    struct pc_array pages;
    cn_status status;
};

struct division {
    uint64_t num_n, div_n;
    struct digits num, div;
};

static uint32_t digit_get(struct digits *digits, uint64_t index)
{
    if (digits->local) return digits->local[index];
    uint32_t limb = 0;
    if (digits->status == CN_OK) digits->status = pc_array_get(&digits->pages, index, &limb);
    return limb;
}

static void digit_set(struct digits *digits, uint64_t index, uint32_t limb)
{
    if (digits->local) digits->local[index] = limb;
    else if (digits->status == CN_OK) digits->status = pc_array_set(&digits->pages, index, &limb);
}

/* number x 10^digits into limbs; false when it needs more than cap limbs. */
static bool scaled_limbs(const struct dec *number, uint64_t digits, struct digits *limbs, uint64_t cap, uint64_t *n)
{
    struct aligned shifted = {number, digits / 9, pow10[digits % 9], number->n + 1 + digits / 9};
    *n = 0;
    if (shifted.len > cap) return false;
    for (uint64_t pos = 0; pos < shifted.len; pos++) {
        uint32_t limb = aligned_limb(&shifted, pos);
        digit_set(limbs, pos, limb);
        if (limbs->status != CN_OK) return false;
        if (limb != 0) *n = pos + 1;
    }
    return true;
}

static void multiply_small(struct digits *limbs, uint64_t n, uint32_t factor)
{
    uint64_t carry = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t value = (uint64_t)digit_get(limbs, i) * factor + carry;
        digit_set(limbs, i, (uint32_t)(value % VAL_LIMB_BASE));
        carry = value / VAL_LIMB_BASE;
    }
    digit_set(limbs, n, (uint32_t)carry);
}

/* Subtracts digit x div from num[place ...]; false when that went below zero, which adds div back. */
static bool subtract_product(struct division *work, uint64_t place, uint64_t digit)
{
    int64_t borrow = 0;
    uint64_t carry = 0;
    for (uint64_t i = 0; i <= work->div_n; i++) {
        uint64_t product = (i < work->div_n ? digit * digit_get(&work->div, i) : 0) + carry;
        carry = product / VAL_LIMB_BASE;
        int64_t limb = (int64_t)digit_get(&work->num, place + i) - (int64_t)(product % VAL_LIMB_BASE) - borrow;
        borrow = limb < 0;
        digit_set(&work->num, place + i, (uint32_t)(limb + borrow * VAL_LIMB_BASE));
    }
    if (borrow == 0) return true;
    uint64_t sum_carry = 0;
    for (uint64_t i = 0; i <= work->div_n; i++) {
        uint64_t sum = (uint64_t)digit_get(&work->num, place + i) + (i < work->div_n ? digit_get(&work->div, i) : 0) + sum_carry;
        digit_set(&work->num, place + i, (uint32_t)(sum % VAL_LIMB_BASE));
        sum_carry = sum / VAL_LIMB_BASE;
    }
    return false;
}

/* Leaves quotient limb j in num[j + div_n] and the remainder, times the normalizing factor, in num[0, div_n). */
static void long_divide(struct division *work)
{
    CN_ASSERT(work->num_n >= work->div_n && work->div_n > 0);
    uint32_t factor = VAL_LIMB_BASE / (digit_get(&work->div, work->div_n - 1) + 1);
    multiply_small(&work->num, work->num_n, factor);
    multiply_small(&work->div, work->div_n, factor);
    if (work->num.status || work->div.status) return;
    uint64_t top = digit_get(&work->div, work->div_n - 1);
    uint64_t next = work->div_n > 1 ? digit_get(&work->div, work->div_n - 2) : 0;
    for (uint64_t j = work->num_n - work->div_n + 1; j-- > 0;) {
        uint64_t high = (uint64_t)digit_get(&work->num, j + work->div_n) * VAL_LIMB_BASE + digit_get(&work->num, j + work->div_n - 1);
        if (work->num.status || work->div.status) return;
        uint64_t digit = high / top;
        uint64_t rest = high % top;
        uint64_t below = work->div_n > 1 ? digit_get(&work->num, j + work->div_n - 2) : 0;
        while (digit >= VAL_LIMB_BASE || digit * next > rest * VAL_LIMB_BASE + below) {
            digit--;
            rest += top;
            if (rest >= VAL_LIMB_BASE) break;
        }
        if (!subtract_product(work, j, digit)) digit--;
        digit_set(&work->num, j + work->div_n, (uint32_t)digit);
    }
}

/* Twice the remainder against the divisor: -1, 0 or 1. */
static int half_order(struct division *work)
{
    uint32_t carry = 0;
    int order = 0;
    for (uint64_t i = 0; i < work->div_n; i++) {
        uint64_t twice = 2 * (uint64_t)digit_get(&work->num, i) + carry;
        carry = twice >= VAL_LIMB_BASE;
        int limb_order = val_sign((int64_t)(twice % VAL_LIMB_BASE), digit_get(&work->div, i));
        if (limb_order != 0) order = limb_order;
    }
    return carry != 0 ? 1 : order;
}

static cn_status divide_digits(struct division *work, const struct dec *left, const struct dec *right, int64_t shift,
                               int64_t scale, uint8_t rounding, struct val_sink *sink, bool limited)
{
    struct val_out out = {.sink = sink};
    uint64_t drop = shift < 0 ? 0 - (uint64_t)shift : 0;
    bool fits = scaled_limbs(left, shift > 0 ? (uint64_t)shift : 0, &work->num, LIMBS_MAX, &work->num_n) &&
                scaled_limbs(right, drop, &work->div, LIMBS_MAX, &work->div_n);
    CN_TRY(work->num.status);
    CN_TRY(work->div.status);
    if (!fits) return CN_ERR_ARGUMENT;
    if (work->div_n == 0) return CN_ERR_CORRUPT_PAGE;
    if (work->div_n > work->num_n + 1) {
        put_head(&out, false, scale, 0);
        return val_out_flush(&out);
    }
    if (work->num_n < work->div_n) work->num_n = work->div_n;
    long_divide(work);
    CN_TRY(work->num.status);
    CN_TRY(work->div.status);
    uint64_t start = work->div_n, end = work->num_n + 1;
    int half = half_order(work);
    CN_TRY(work->div.status);
    bool carry = rounding == VAL_ROUND_HALF_UP ? half >= 0 :
                 rounding == VAL_ROUND_HALF_EVEN && (half > 0 || (half == 0 && digit_get(&work->num, start) % 2));
    digit_set(&work->num, end, 0);
    for (uint64_t i = start; carry; i++) {
        uint32_t limb = digit_get(&work->num, i) + 1;
        carry = limb == VAL_LIMB_BASE;
        digit_set(&work->num, i, carry ? 0 : limb);
        if (i == end) end++;
    }
    while (end > start && digit_get(&work->num, end - 1) == 0) end--;
    CN_TRY(work->num.status);
    if (limited && end - start > QUOTIENT_LIMBS) return CN_ERR_UNSUPPORTED;
    put_head(&out, left->negative != right->negative, scale, end - start);
    for (uint64_t i = start; i < end && out.status == CN_OK; i++) put_limb(&out, digit_get(&work->num, i));
    CN_TRY(work->num.status);
    return val_out_flush(&out);
}

[[gnu::noinline]] static cn_status divide_small(struct division *work, const struct dec *left, const struct dec *right,
                                                int64_t shift, int64_t scale, uint8_t rounding, struct val_sink *sink,
                                                bool limited)
{
    uint32_t num[2 * QUOTIENT_LIMBS + 3] = {0}, div[QUOTIENT_LIMBS + 3] = {0};
    work->num.local = num;
    work->div.local = div;
    return divide_digits(work, left, right, shift, scale, rounding, sink, limited);
}

static cn_status divide(struct run_ctx *ctx, const struct dec *left, const struct dec *right, int64_t scale,
                        uint8_t rounding, struct val_sink *sink)
{
    if (right->n == 0 || scale == INT64_MIN || rounding > VAL_ROUND_HALF_EVEN) return CN_ERR_ARGUMENT;
    int64_t shift = 0;
    bool in_range = sum3(scale, -left->scale, right->scale, &shift);
    uint64_t drop = shift < 0 ? 0 - (uint64_t)shift : 0;
    if (left->n == 0 || (shift < 0 && (!in_range || drop > 9 * (left->n + 1)))) {
        struct val_out out = {.sink = sink};
        put_head(&out, false, scale, 0);
        return val_out_flush(&out);
    }
    uint64_t n = left->n + (shift > 0 ? (uint64_t)shift / 9 : 0) + 1;
    uint64_t d = right->n + drop / 9 + 1;
    struct division work = {0};
    if (n <= 2 * QUOTIENT_LIMBS + 1 && d <= QUOTIENT_LIMBS + 2)
        return divide_small(&work, left, right, shift, scale, rounding, sink, ctx == nullptr);
    if (d > n + 2) {
        struct val_out out = {.sink = sink};
        put_head(&out, false, scale, 0);
        return val_out_flush(&out);
    }
    if (!ctx) return CN_ERR_UNSUPPORTED;
    if (!in_range || n > LIMBS_MAX || d > LIMBS_MAX) return CN_ERR_ARGUMENT;
    CN_TRY(pc_array_open(&work.num.pages, ctx, sizeof(uint32_t), PC_HINT_GROW));
    cn_status status = pc_array_open(&work.div.pages, ctx, sizeof(uint32_t), PC_HINT_GROW);
    if (status == CN_OK) {
        status = divide_digits(&work, left, right, shift, scale, rounding, sink, false);
        pc_array_close(&work.div.pages);
    }
    pc_array_close(&work.num.pages);
    return status;
}

static cn_status operand(struct run_ctx *ctx, const val_ref *value, struct dec *number, struct val_large *large,
                         struct val_num *num)
{
    if (!ctx || value->tag != FMT_TAG_LOB_REF) return dec_from_ref(value, number);
    val_large_init(large, ctx->pool, value);
    if (large->loc.lob.inner_tag != FMT_TAG_DECIMAL) return CN_ERR_TYPE;
    struct val_span body = {.large = large, .len = large->loc.lob.len};
    if (!val_num_from_span(&body, num)) return large->status;
    uint8_t head[9];
    if (!val_large_read(large, 0, head, sizeof head)) return large->status;
    *number = (struct dec){.paged = num, .n = num->n_limbs, .negative = head[0] != 0, .scale = val_rd_i64(head + 1)};
    return CN_OK;
}

[[gnu::noinline]] static cn_status eval_right(struct run_ctx *ctx, uint8_t op, struct dec a, const val_ref *right,
                                             int64_t scale, uint8_t rounding, struct val_sink *sink)
{
    struct dec b;
    struct val_large large;
    struct val_num num;
    CN_TRY(operand(ctx, right, &b, &large, &num));
    cn_status status;
    switch (op) {
    case VAL_DEC_ADD:
    case VAL_DEC_SUB: status = add_signed(a, b, op == VAL_DEC_SUB, sink); break;
    case VAL_DEC_MUL: status = multiply(a, b, sink); break;
    case VAL_DEC_DIV: status = divide(ctx, &a, &b, scale, rounding, sink); break;
    default: return CN_ERR_ARGUMENT;
    }
    if (b.paged) CN_TRY(b.paged->large->status);
    return status;
}

cn_status val_dec_eval(struct run_ctx *ctx, uint8_t op, const val_ref *left, const val_ref *right, int64_t scale,
                       uint8_t rounding, struct val_sink *sink)
{
    struct dec a;
    struct val_large large;
    struct val_num num;
    CN_TRY(operand(ctx, left, &a, &large, &num));
    cn_status status = eval_right(ctx, op, a, right, scale, rounding, sink);
    if (a.paged) CN_TRY(large.status);
    return status;
}

cn_status val_dec_add(const val_ref *left, const val_ref *right, struct val_sink *sink)
{
    return val_dec_eval(nullptr, VAL_DEC_ADD, left, right, 0, 0, sink);
}

cn_status val_dec_sub(const val_ref *left, const val_ref *right, struct val_sink *sink)
{
    return val_dec_eval(nullptr, VAL_DEC_SUB, left, right, 0, 0, sink);
}

cn_status val_dec_mul(const val_ref *left, const val_ref *right, struct val_sink *sink)
{
    return val_dec_eval(nullptr, VAL_DEC_MUL, left, right, 0, 0, sink);
}

cn_status val_dec_div(const val_ref *left, const val_ref *right, int64_t scale, uint8_t rounding, struct val_sink *sink)
{
    return val_dec_eval(nullptr, VAL_DEC_DIV, left, right, scale, rounding, sink);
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

cn_status val_dec_stream_open(struct val_dec_stream *stream, const struct base_src *text, uint64_t *size)
{
    struct reader reader = {.src = text};
    struct parsed parsed;
    CN_TRY(forward_pass(&reader, &parsed));
    *stream = (struct val_dec_stream){.src = text, .off = parsed.digits_end, .significant = parsed.significant};
    stream->limbs = parsed.significant / 9 + (parsed.significant % 9 != 0);
    stream->head_len = head_of(parsed.negative, parsed.scale, stream->limbs, stream->head);
    stream->part_pos = sizeof stream->part;
    *size = stream->head_len + 4 * stream->limbs;
    return CN_OK;
}

cn_status val_dec_stream_next(struct val_dec_stream *stream, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    while (*n < cap) {
        if (stream->head_pos < stream->head_len) {
            dst[(*n)++] = stream->head[stream->head_pos++];
            continue;
        }
        if (stream->part_pos < sizeof stream->part) {
            dst[(*n)++] = stream->part[stream->part_pos++];
            continue;
        }
        if (stream->limb == stream->limbs) break;
        // The limb's digits backward from off, the point skipped: at most nine digits and the point.
        const uint64_t left = stream->limb + 1 < stream->limbs ? 9 : stream->significant - 9 * stream->limb;
        const uint32_t window = (uint32_t)(stream->off < left + 1 ? stream->off : left + 1);
        uint8_t text[10];
        uint32_t got = 0;
        CN_TRY(stream->src->read_at(stream->src, stream->off - window, text, window, &got));
        if (got != window) return CN_ERR_ARGUMENT;
        uint32_t limb = 0;
        for (uint32_t place = 0, at = window; place < left; stream->off--) {
            if (at == 0) return CN_ERR_ARGUMENT;
            const uint8_t byte = text[--at];
            if (byte == '.') continue;
            limb += (uint32_t)(byte - '0') * pow10[place++];
        }
        for (uint32_t i = 0; i < 4; i++) stream->part[i] = (uint8_t)(limb >> (8 * i));
        stream->part_pos = 0;
        stream->limb++;
    }
    return CN_OK;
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

/* The magnitude's digits, the first one not zero unless the number is zero; a point after digit point when below len.
 */
static uint64_t digit_count(const struct dec *number, uint32_t *top_digits)
{
    uint64_t limbs = number->n == 0 ? 1 : number->n;
    *top_digits = 1;
    while (*top_digits < 9 && dec_limb(number, limbs - 1) >= pow10[*top_digits]) (*top_digits)++;
    return *top_digits + 9 * (limbs - 1);
}

static void put_digits(const struct dec *number, uint64_t point, struct val_out *out)
{
    uint32_t top_digits = 0;
    uint64_t limbs = number->n == 0 ? 1 : number->n;
    (void)digit_count(number, &top_digits);
    uint64_t pos = 0;
    for (uint64_t left = limbs; left > 0 && out->status == CN_OK; left--) {
        uint32_t limb = dec_limb(number, left - 1);
        for (uint32_t place = left == limbs ? top_digits : 9; place > 0; place--, pos++) {
            if (pos == point && pos != 0) val_out_byte(out, '.');
            val_out_byte(out, (uint8_t)('0' + limb / pow10[place - 1] % 10));
        }
    }
}

/* Zero prints as one digit 0, so 0 with scale 2 is 0.00. */
cn_status val_dec_text(const val_ref *value, struct val_sink *sink)
{
    struct dec number;
    CN_TRY(dec_from_ref(value, &number));
    struct val_out out = {.sink = sink};
    if (number.negative) val_out_byte(&out, '-');
    uint32_t top_digits = 0;
    uint64_t len = digit_count(&number, &top_digits);
    uint64_t whole = number.scale <= 0 ? len : (uint64_t)number.scale < len ? len - (uint64_t)number.scale : 0;
    if (whole == 0) {
        val_out_put(&out, (const uint8_t *)"0.", 2);
        put_zeros(&out, (uint64_t)number.scale - len);
    }
    put_digits(&number, whole, &out);
    if (number.scale < 0 && number.n != 0) put_zeros(&out, 0 - (uint64_t)number.scale);
    return val_out_flush(&out);
}

cn_status val_dec_digits(const val_ref *value, bool *negative, int64_t *scale, struct val_sink *digits)
{
    struct dec number;
    *negative = false;
    *scale = 0;
    CN_TRY(dec_from_ref(value, &number));
    *negative = number.negative;
    *scale = number.scale;
    struct val_out out = {.sink = digits};
    put_digits(&number, UINT64_MAX, &out);
    return val_out_flush(&out);
}

/* The General Decimal Arithmetic to-scientific-string: plain when the exponent is at most 0 and the adjusted exponent
 * at least -6, else one digit, the others after a point, and E with the signed adjusted exponent. */
cn_status val_dec_sci_text(const val_ref *value, struct val_sink *sink)
{
    struct dec number;
    CN_TRY(dec_from_ref(value, &number));
    uint32_t top_digits = 0;
    uint64_t len = digit_count(&number, &top_digits);
    // The adjusted exponent len - 1 - scale, as a sign and a magnitude below 2^64.
    bool below = number.scale >= 0 && (uint64_t)number.scale > len - 1;
    uint64_t magnitude = below ? (uint64_t)number.scale - (len - 1) : len - 1 - (uint64_t)number.scale;
    if (number.scale >= 0 && (!below || magnitude <= 6)) return val_dec_text(value, sink);
    struct val_out out = {.sink = sink};
    if (number.negative) val_out_byte(&out, '-');
    put_digits(&number, 1, &out);
    val_out_put(&out, (const uint8_t *)(below ? "E-" : "E+"), 2);
    uint8_t text[20];
    uint32_t n = 0;
    do text[sizeof text - ++n] = (uint8_t)('0' + magnitude % 10);
    while ((magnitude /= 10) != 0);
    val_out_put(&out, text + sizeof text - n, n);
    return val_out_flush(&out);
}
