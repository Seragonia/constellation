/* Exact accumulators: binary64 values and their products added into a two's-complement fixed-point integer, carried on
 * every add so each sum has one form, and rounded once. */
#include "val_internal.h"

enum : uint32_t { MANT_BITS = 52, ONE_BASE = 1074, TWO_BASE = 2 * 1074 };

/* Adds high:low << (64 * from) as a signed 128-bit term, carrying or borrowing to the top limb. */
static void add_at(uint64_t *limb, uint32_t n, uint32_t from, uint64_t low, uint64_t high, bool negative)
{
    CN_ASSERT(from + 1 < n);
    uint64_t carry = 0;
    for (uint32_t i = from; i < n && (i < from + 2 || carry != 0); i++) {
        uint64_t part = i == from ? low : i == from + 1 ? high : 0;
        uint64_t old = limb[i];
        if (negative) {
            limb[i] = old - part - carry;
            carry = old < part || old - part < carry;
        } else {
            limb[i] = old + part + carry;
            carry = limb[i] < old || (carry != 0 && limb[i] == old);
        }
    }
}

/* Adds mant * 2^bit, mant below 2^106, at a bit position from the accumulator's bit 0. */
static void add_bits(uint64_t *limb, uint32_t n, uint32_t bit, unsigned __int128 mant, bool negative)
{
    uint32_t shift = bit % 64;
    uint64_t low = (uint64_t)(mant << shift);
    uint64_t high = (uint64_t)((mant << shift) >> 64);
    uint64_t top = shift == 0 ? 0 : (uint64_t)(mant >> (128 - shift));
    add_at(limb, n, bit / 64, low, high, negative);
    if (top != 0) add_at(limb, n, bit / 64 + 2, top, 0, negative);
}

static void add_all(uint64_t *limb, const uint64_t *other, uint32_t n)
{
    uint64_t carry = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t sum = limb[i] + other[i];
        uint64_t next = sum < limb[i];
        limb[i] = sum + carry;
        carry = next | (limb[i] < sum);
    }
}

/* A finite double's integer significand and the bit position of its unit from 2^-1074. */
static uint64_t split(double value, uint32_t *bit, bool *negative)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    uint32_t exp = (uint32_t)(bits >> MANT_BITS) & 0x7FF;
    uint64_t mant = bits & ((UINT64_C(1) << MANT_BITS) - 1);
    *negative = bits >> 63;
    *bit = exp == 0 ? 0 : exp - 1;
    return exp == 0 ? mant : mant | (UINT64_C(1) << MANT_BITS);
}

static int compare(const uint64_t *left, const uint64_t *right, uint32_t n)
{
    if (left[n - 1] != right[n - 1]) return (int64_t)left[n - 1] < (int64_t)right[n - 1] ? -1 : 1;
    for (uint32_t i = n - 1; i-- > 0;)
        if (left[i] != right[i]) return left[i] < right[i] ? -1 : 1;
    return 0;
}

static bool bit_of(const uint64_t *mag, uint32_t n, int64_t bit)
{
    return bit >= 0 && bit < (int64_t)n * 64 && (mag[bit / 64] >> (bit % 64) & 1);
}

/* value = limbs x 2^-base, to nearest with ties to even; past the binary64 range an infinity. */
static double round_fixed(const uint64_t *limb, uint32_t n, int64_t base)
{
    uint64_t mag[72];
    bool negative = (int64_t)limb[n - 1] < 0;
    uint64_t borrow = 1;
    for (uint32_t i = 0; i < n; i++) {
        mag[i] = negative ? ~limb[i] + borrow : limb[i];
        if (negative) borrow = borrow && mag[i] == 0;
    }
    int64_t high = -1;
    for (uint32_t i = n; i-- > 0 && high < 0;)
        if (mag[i] != 0) high = (int64_t)i * 64 + 63 - __builtin_clzll(mag[i]);
    if (high < 0) return 0.0;
    // The unit kept is the 53rd bit below the top, never finer than 2^-1074.
    int64_t unit = high - MANT_BITS > base - ONE_BASE ? high - MANT_BITS : base - ONE_BASE;
    uint64_t mant = 0;
    for (int64_t pos = high; pos >= unit; pos--) mant = mant << 1 | bit_of(mag, n, pos);
    bool sticky = false;
    for (int64_t pos = 0; pos < unit - 1 && !sticky; pos++) sticky = bit_of(mag, n, pos);
    if (bit_of(mag, n, unit - 1) && (sticky || (mant & 1))) mant++;
    uint64_t bits = ((uint64_t)(unit - base + ONE_BASE) << MANT_BITS) + mant;
    if (bits >= UINT64_C(0x7FF0000000000000)) bits = UINT64_C(0x7FF0000000000000);
    bits |= (uint64_t)negative << 63;
    double out;
    memcpy(&out, &bits, sizeof out);
    return out;
}

/* Big-endian limbs from the top, the sign bit flipped: memcmp follows the signed order. */
static void encode(const uint64_t *limb, uint32_t n, uint8_t *out)
{
    for (uint32_t i = 0; i < 8 * n; i++) {
        uint64_t word = limb[n - 1 - i / 8] ^ (i < 8 ? UINT64_C(1) << 63 : 0);
        out[i] = (uint8_t)(word >> (56 - 8 * (i % 8)));
    }
}

static void decode(const uint8_t *bytes, uint32_t n, uint64_t *limb)
{
    memset(limb, 0, 8 * (size_t)n);
    for (uint32_t i = 0; i < 8 * n; i++) limb[n - 1 - i / 8] |= (uint64_t)bytes[i] << (56 - 8 * (i % 8));
    limb[n - 1] ^= UINT64_C(1) << 63;
}

void val_xacc_add(struct val_xacc36 *acc, double value)
{
    if (__builtin_isnan(value)) {
        acc->nan++;
    } else if (__builtin_isinf(value)) {
        *(value > 0 ? &acc->pinf : &acc->ninf) += 1;
    } else {
        uint32_t bit;
        bool negative;
        uint64_t mant = split(value, &bit, &negative);
        add_bits((uint64_t *)acc->limb, VAL_XACC36_LIMBS, bit, mant, negative);
    }
}

void val_xacc_add_acc(struct val_xacc36 *acc, const struct val_xacc36 *other)
{
    add_all((uint64_t *)acc->limb, (const uint64_t *)other->limb, VAL_XACC36_LIMBS);
    acc->pinf += other->pinf;
    acc->ninf += other->ninf;
    acc->nan += other->nan;
}

double val_xacc_round(const struct val_xacc36 *acc)
{
    if (acc->nan != 0 || (acc->pinf != 0 && acc->ninf != 0)) return __builtin_nan("");
    if (acc->pinf != 0) return __builtin_inf();
    if (acc->ninf != 0) return -__builtin_inf();
    return round_fixed((const uint64_t *)acc->limb, VAL_XACC36_LIMBS, ONE_BASE);
}

static bool finite(const struct val_xacc36 *acc)
{
    return acc->pinf == 0 && acc->ninf == 0 && acc->nan == 0;
}

int val_xacc_cmp(const struct val_xacc36 *left, const struct val_xacc36 *right)
{
    CN_ASSERT(finite(left) && finite(right));
    return compare((const uint64_t *)left->limb, (const uint64_t *)right->limb, VAL_XACC36_LIMBS);
}

bool val_xacc_encode(const struct val_xacc36 *acc, uint8_t out[VAL_XACC36_BYTES])
{
    if (!finite(acc)) return false;
    encode((const uint64_t *)acc->limb, VAL_XACC36_LIMBS, out);
    return true;
}

void val_xacc_decode(const uint8_t bytes[VAL_XACC36_BYTES], struct val_xacc36 *out)
{
    *out = (struct val_xacc36){0};
    decode(bytes, VAL_XACC36_LIMBS, (uint64_t *)out->limb);
}

void val_xacc_add_product(struct val_xacc72 *acc, double left, double right)
{
    CN_ASSERT(__builtin_isfinite(left) && __builtin_isfinite(right));
    uint32_t bit_left, bit_right;
    bool neg_left, neg_right;
    unsigned __int128 mant =
        (unsigned __int128)split(left, &bit_left, &neg_left) * split(right, &bit_right, &neg_right);
    add_bits((uint64_t *)acc->limb, VAL_XACC72_LIMBS, bit_left + bit_right, mant, neg_left != neg_right);
}

void val_xacc72_add_acc(struct val_xacc72 *acc, const struct val_xacc72 *other)
{
    add_all((uint64_t *)acc->limb, (const uint64_t *)other->limb, VAL_XACC72_LIMBS);
}

void val_xacc72_shift(struct val_xacc72 *acc, uint32_t bits)
{
    CN_ASSERT(bits > 0 && bits < 64);
    uint64_t *limb = (uint64_t *)acc->limb;
    for (uint32_t i = VAL_XACC72_LIMBS; i-- > 0;) limb[i] = limb[i] << bits | (i > 0 ? limb[i - 1] >> (64 - bits) : 0);
}

double val_xacc72_round(const struct val_xacc72 *acc)
{
    return round_fixed((const uint64_t *)acc->limb, VAL_XACC72_LIMBS, TWO_BASE);
}

int val_xacc72_cmp(const struct val_xacc72 *left, const struct val_xacc72 *right)
{
    return compare((const uint64_t *)left->limb, (const uint64_t *)right->limb, VAL_XACC72_LIMBS);
}

void val_xacc72_encode(const struct val_xacc72 *acc, uint8_t out[VAL_XACC72_BYTES])
{
    encode((const uint64_t *)acc->limb, VAL_XACC72_LIMBS, out);
}

void val_xacc72_decode(const uint8_t bytes[VAL_XACC72_BYTES], struct val_xacc72 *out)
{
    decode(bytes, VAL_XACC72_LIMBS, (uint64_t *)out->limb);
}
