/* Private to vec: unsigned big integers as little-endian 32-bit digits with an explicit count and no leading zero
 * digit (zero has count 0), for the exact cosine order, encoding and rounding. */
#ifndef CN_VEC_INTERNAL_H
#define CN_VEC_INTERNAL_H

#include "vec.h"

enum : uint32_t {
    VEC_ACC_DIGITS = 2 * VEC_LIMBS,
    /* The largest number formed is the cosine encoding's shifted square, below 2^16,912, plus division's spare digit.
     */
    VEC_BIG_DIGITS = 536,
};

uint32_t vec_big_trim(const uint32_t *lhs, uint32_t n);
uint64_t vec_big_bits(const uint32_t *lhs, uint32_t n);
int vec_big_cmp(const uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n);
/* The magnitude of a two's-complement accumulator; *negative its sign. */
uint32_t vec_big_from_acc(const int64_t limb[VEC_LIMBS], uint32_t out[VEC_ACC_DIGITS], bool *negative);
uint32_t vec_big_from_u128(unsigned __int128 value, uint32_t out[4]);
unsigned __int128 vec_big_to_u128(const uint32_t *lhs, uint32_t n);
/* out = lhs * rhs; out holds lhs_n + rhs_n digits and overlaps neither. */
uint32_t vec_big_mul(const uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n, uint32_t *out);
/* out = lhs << bits; out holds lhs_n + bits / 32 + 1 digits and does not overlap lhs. */
uint32_t vec_big_shl(const uint32_t *lhs, uint32_t lhs_n, uint64_t bits, uint32_t *out);
/* lhs += rhs in place; lhs holds max(lhs_n, rhs_n) + 1 digits. */
uint32_t vec_big_add(uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n);
/* lhs -= rhs in place, lhs >= rhs. */
uint32_t vec_big_sub(uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n);
/* quot = num / den and num becomes the remainder, *num_len its digit count. num holds *num_len + 1 digits; den is
 * scaled in place and restored; quot holds *num_len - den_n + 1 digits. den_n >= 1. Returns quot's count. */
uint32_t vec_big_divmod(uint32_t *num, uint32_t *num_len, uint32_t *den, uint32_t den_n, uint32_t *quot);
/* out = floor(sqrt(value)); out holds value_n / 2 + 1 digits; value_n <= VEC_BIG_DIGITS / 2. */
uint32_t vec_big_isqrt(const uint32_t *value, uint32_t value_n, uint32_t *out);

/* vector.search_exact and vector.search_approx. */
struct exec_funcs;
cn_status vec_search_register(struct exec_funcs *funcs);

#endif
