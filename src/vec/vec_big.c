/* Unsigned big integers for the cosine paths: schoolbook products, Knuth's division (algorithm D) and Newton's integer
 * square root. */
#include <math.h>

#include "vec_internal.h"

uint32_t vec_big_trim(const uint32_t *lhs, uint32_t n)
{
    while (n > 0 && lhs[n - 1] == 0) n--;
    return n;
}

uint64_t vec_big_bits(const uint32_t *lhs, uint32_t n)
{
    return n == 0 ? 0 : 32ull * (n - 1) + 32 - (uint64_t)__builtin_clz(lhs[n - 1]);
}

int vec_big_cmp(const uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n)
{
    if (lhs_n != rhs_n) return lhs_n < rhs_n ? -1 : 1;
    for (uint32_t i = lhs_n; i-- > 0;)
        if (lhs[i] != rhs[i]) return lhs[i] < rhs[i] ? -1 : 1;
    return 0;
}

uint32_t vec_big_from_acc(const int64_t limb[VEC_LIMBS], uint32_t out[VEC_ACC_DIGITS], bool *negative)
{
    *negative = limb[VEC_LIMBS - 1] < 0;
    uint64_t carry = 1;
    for (uint32_t i = 0; i < VEC_LIMBS; i++) {
        uint64_t word = (uint64_t)limb[i];
        if (*negative) {
            word = ~word + carry;
            carry = carry != 0 && word == 0;
        }
        out[2ull * i] = (uint32_t)word;
        out[2ull * i + 1] = (uint32_t)(word >> 32);
    }
    return vec_big_trim(out, VEC_ACC_DIGITS);
}

uint32_t vec_big_from_u128(unsigned __int128 value, uint32_t out[4])
{
    for (uint32_t i = 0; i < 4; i++) out[i] = (uint32_t)(value >> (32 * i));
    return vec_big_trim(out, 4);
}

unsigned __int128 vec_big_to_u128(const uint32_t *lhs, uint32_t n)
{
    CN_ASSERT(n <= 4);
    unsigned __int128 value = 0;
    for (uint32_t i = n; i-- > 0;) value = value << 32 | lhs[i];
    return value;
}

uint32_t vec_big_mul(const uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n, uint32_t *out)
{
    memset(out, 0, sizeof *out * ((size_t)lhs_n + rhs_n));
    // The cosine numbers carry many zero low digits (units of 2^-2148), so their rows and columns are skipped.
    uint32_t low = 0;
    while (low < rhs_n && rhs[low] == 0) low++;
    for (uint32_t i = 0; i < lhs_n; i++) {
        if (lhs[i] == 0) continue;
        uint64_t carry = 0;
        for (uint32_t j = low; j < rhs_n; j++) {
            uint64_t sum = (uint64_t)lhs[i] * rhs[j] + out[i + j] + carry;
            out[i + j] = (uint32_t)sum;
            carry = sum >> 32;
        }
        out[i + rhs_n] = (uint32_t)carry;
    }
    return vec_big_trim(out, lhs_n + rhs_n);
}

uint32_t vec_big_shl(const uint32_t *lhs, uint32_t lhs_n, uint64_t bits, uint32_t *out)
{
    if (lhs_n == 0) return 0;
    uint32_t words = (uint32_t)(bits / 32), shift = (uint32_t)(bits % 32);
    memset(out, 0, sizeof *out * ((size_t)words + lhs_n + 1));
    for (uint32_t i = 0; i < lhs_n; i++) {
        uint64_t part = (uint64_t)lhs[i] << shift;
        out[words + i] |= (uint32_t)part;
        out[words + i + 1] = (uint32_t)(part >> 32);
    }
    return vec_big_trim(out, words + lhs_n + 1);
}

uint32_t vec_big_add(uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n)
{
    uint32_t n = lhs_n > rhs_n ? lhs_n : rhs_n;
    uint64_t carry = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t sum = (uint64_t)(i < lhs_n ? lhs[i] : 0) + (i < rhs_n ? rhs[i] : 0) + carry;
        lhs[i] = (uint32_t)sum;
        carry = sum >> 32;
    }
    lhs[n] = (uint32_t)carry;
    return vec_big_trim(lhs, n + 1);
}

uint32_t vec_big_sub(uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n)
{
    uint64_t borrow = 0;
    for (uint32_t i = 0; i < lhs_n; i++) {
        uint64_t sum = (uint64_t)lhs[i] - (i < rhs_n ? rhs[i] : 0) - borrow;
        lhs[i] = (uint32_t)sum;
        borrow = sum >> 63;
    }
    CN_ASSERT(borrow == 0);
    return vec_big_trim(lhs, lhs_n);
}

static void shift_left_in_place(uint32_t *lhs, uint32_t n, uint32_t shift)
{
    for (uint32_t i = n; i-- > 1;) lhs[i] = lhs[i] << shift | (uint32_t)((uint64_t)lhs[i - 1] >> (32 - shift));
    lhs[0] <<= shift;
}

static void shift_right_in_place(uint32_t *lhs, uint32_t n, uint32_t shift)
{
    for (uint32_t i = 0; i + 1 < n; i++) lhs[i] = lhs[i] >> shift | (uint32_t)((uint64_t)lhs[i + 1] << (32 - shift));
    lhs[n - 1] >>= shift;
}

static uint32_t divmod_core(uint32_t *num, uint32_t *num_len, uint32_t *den, uint32_t den_n, uint32_t *quot)
{
    CN_ASSERT(den_n > 0 && den[den_n - 1] != 0);
    uint32_t num_n = *num_len;
    if (num_n < den_n) return 0;
    uint32_t span = num_n - den_n;
    if (den_n == 1) {
        uint64_t rem = 0;
        for (uint32_t i = num_n; i-- > 0;) {
            uint64_t cur = rem << 32 | num[i];
            quot[i] = (uint32_t)(cur / den[0]);
            rem = cur % den[0];
        }
        num[0] = (uint32_t)rem;
        *num_len = rem != 0;
        return vec_big_trim(quot, num_n);
    }
    uint32_t shift = (uint32_t)__builtin_clz(den[den_n - 1]);
    num[num_n] = 0;
    if (shift != 0) {
        shift_left_in_place(den, den_n, shift);
        shift_left_in_place(num, num_n + 1, shift);
    }
    uint64_t top = den[den_n - 1], next = den[den_n - 2];
    for (uint32_t j = span + 1; j-- > 0;) {
        uint64_t head = (uint64_t)num[j + den_n] << 32 | num[j + den_n - 1];
        uint64_t qhat = head / top, rhat = head % top;
        while (qhat >> 32 != 0 || qhat * next > (rhat << 32 | num[j + den_n - 2])) {
            qhat--;
            rhat += top;
            if (rhat >> 32 != 0) break;
        }
        int64_t borrow = 0;
        for (uint32_t i = 0; i < den_n; i++) {
            uint64_t product = qhat * den[i];
            int64_t part = (int64_t)num[i + j] - borrow - (int64_t)(product & 0xFFFFFFFF);
            num[i + j] = (uint32_t)part;
            borrow = (int64_t)(product >> 32) - (part >> 32);
        }
        int64_t part = (int64_t)num[j + den_n] - borrow;
        num[j + den_n] = (uint32_t)part;
        quot[j] = (uint32_t)qhat;
        // cppcheck-suppress knownConditionTrueFalse ; den_n >= 2 here, so the loop above runs
        if (part < 0) {
            quot[j]--;
            uint64_t carry = 0;
            for (uint32_t i = 0; i < den_n; i++) {
                uint64_t sum = (uint64_t)num[i + j] + den[i] + carry;
                num[i + j] = (uint32_t)sum;
                carry = sum >> 32;
            }
            num[j + den_n] += (uint32_t)carry;
        }
    }
    if (shift != 0) {
        shift_right_in_place(den, den_n, shift);
        shift_right_in_place(num, den_n, shift);
    }
    *num_len = vec_big_trim(num, den_n);
    return vec_big_trim(quot, span + 1);
}

uint32_t vec_big_divmod(uint32_t *num, uint32_t *num_len, uint32_t *den, uint32_t den_n, uint32_t *quot)
{
    CN_ASSERT(den_n > 0 && den[den_n - 1] != 0);
    // Zero low digits of den divide out: the quotient is unchanged and num's low digits stay in the remainder.
    uint32_t low = 0;
    while (den[low] == 0) low++;
    if (*num_len <= low) return 0;
    uint32_t rest = *num_len - low;
    uint32_t quot_n = divmod_core(num + low, &rest, den + low, den_n - low, quot);
    *num_len = vec_big_trim(num, low + rest);
    return quot_n;
}

uint32_t vec_big_isqrt(const uint32_t *value, uint32_t value_n, uint32_t *out)
{
    CN_ASSERT(value_n <= VEC_BIG_DIGITS / 2);
    if (value_n == 0) return 0;
    // Newton's iteration from above, started from the root of the top 62 bits rounded up, so few steps remain.
    uint64_t width = vec_big_bits(value, value_n);
    uint64_t drop = width > 62 ? width - 62 : 0;
    drop += drop & 1;
    unsigned __int128 top = 0;
    for (uint32_t i = value_n; i-- > drop / 32;) top = top << 32 | value[i];
    uint64_t start = (uint64_t)sqrt((double)(uint64_t)(top >> (drop % 32))) + 2;
    uint64_t half = drop / 2;
    uint32_t n = (uint32_t)((64 - (uint64_t)__builtin_clzll(start) + half + 31) / 32);
    memset(out, 0, sizeof *out * n);
    unsigned __int128 placed = (unsigned __int128)start << (half % 32);
    for (uint32_t i = 0; i < 3 && half / 32 + i < n; i++) out[half / 32 + i] = (uint32_t)(placed >> (32 * i));
    uint32_t dividend[VEC_BIG_DIGITS / 2 + 1] = {0}, quotient[VEC_BIG_DIGITS / 2 + 1] = {0};
    for (;;) {
        memcpy(dividend, value, sizeof *value * value_n);
        uint32_t rest = value_n;
        uint32_t quot_n = vec_big_divmod(dividend, &rest, out, n, quotient);
        // next = (out + quotient) / 2, kept in quotient
        quot_n = vec_big_add(quotient, quot_n, out, n);
        if (quot_n > 0) shift_right_in_place(quotient, quot_n, 1);
        quot_n = vec_big_trim(quotient, quot_n);
        if (vec_big_cmp(quotient, quot_n, out, n) >= 0) return n;
        memcpy(out, quotient, sizeof *out * quot_n);
        n = quot_n;
    }
}
