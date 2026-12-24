/* Boundary scalars are present and indexed safely; the long decimal literal streams with exact length and zeros. */
#include "cn_test.h"

#include "tgen.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

enum { CHECKED_ZEROS = 1u << 20 };

static const char literal_prefix[] = "<urn:tgen:s> <urn:tgen:p> \"0.";
static const char literal_suffix[] = "1\"^^<http://www.w3.org/2001/XMLSchema#decimal> .\n";

struct tally {
    uint64_t total;
    uint64_t one_at;
    uint64_t bad_in_zeros;
    uint64_t zero_lo;
    uint64_t zero_hi;
};

static cn_status tally_write(void *ctx, const uint8_t *bytes, size_t n)
{
    struct tally *tally = ctx;
    for (size_t i = 0; i < n; i++) {
        uint64_t offset = tally->total + i;
        if (bytes[i] == '1' && tally->one_at == UINT64_MAX) tally->one_at = offset;
        if (offset >= tally->zero_lo && offset < tally->zero_hi && bytes[i] != '0') tally->bad_in_zeros++;
    }
    tally->total += n;
    return CN_OK;
}

static cn_status count_write(void *ctx, const uint8_t *bytes, size_t n)
{
    (void)bytes;
    *(uint64_t *)ctx += n;
    return CN_OK;
}

CN_TEST(u_tgen_boundary_values)
{
    int64_t ints[TGEN_INT64_BOUNDARY_COUNT];
    for (uint32_t i = 0; i < TGEN_INT64_BOUNDARY_COUNT; i++) CN_CHECK(tgen_int64_boundary(i, &ints[i]) == CN_OK);
    bool has_min = false, has_max = false, has_zero = false, has_one = false, has_minus_one = false;
    for (uint32_t i = 0; i < TGEN_INT64_BOUNDARY_COUNT; i++) {
        has_min = has_min || ints[i] == INT64_MIN;
        has_max = has_max || ints[i] == INT64_MAX;
        has_zero = has_zero || ints[i] == 0;
        has_one = has_one || ints[i] == 1;
        has_minus_one = has_minus_one || ints[i] == -1;
    }
    CN_CHECK(has_min && has_max && has_zero && has_one && has_minus_one);
    CN_CHECK(tgen_int64_boundary(TGEN_INT64_BOUNDARY_COUNT, &ints[0]) == CN_ERR_ARGUMENT);

    double floats[TGEN_FLOAT64_BOUNDARY_COUNT];
    for (uint32_t i = 0; i < TGEN_FLOAT64_BOUNDARY_COUNT; i++) CN_CHECK(tgen_float64_boundary(i, &floats[i]) == CN_OK);
    bool has_negative_zero = false, has_min_normal = false, has_denormal = false, has_float_max = false;
    bool has_inf = false, has_neg_inf = false, has_nan = false;
    for (uint32_t i = 0; i < TGEN_FLOAT64_BOUNDARY_COUNT; i++) {
        has_negative_zero = has_negative_zero || (floats[i] == 0.0 && signbit(floats[i]));
        has_min_normal = has_min_normal || floats[i] == DBL_MIN;
        has_denormal = has_denormal || floats[i] == 0x1.0p-1074;
        has_float_max = has_float_max || floats[i] == DBL_MAX;
        has_inf = has_inf || (isinf(floats[i]) && floats[i] > 0);
        has_neg_inf = has_neg_inf || (isinf(floats[i]) && floats[i] < 0);
        has_nan = has_nan || isnan(floats[i]);
    }
    CN_CHECK(has_negative_zero && has_min_normal && has_denormal && has_float_max);
    CN_CHECK(has_inf && has_neg_inf && has_nan);
    CN_CHECK(tgen_float64_boundary(TGEN_FLOAT64_BOUNDARY_COUNT, &floats[0]) == CN_ERR_ARGUMENT);
}

CN_TEST(u_tgen_decimal_literal_stream)
{
    const uint64_t prefix_len = strlen(literal_prefix);
    const uint64_t suffix_len = strlen(literal_suffix);

    struct tally checked = {.one_at = UINT64_MAX, .zero_lo = prefix_len, .zero_hi = prefix_len + CHECKED_ZEROS};
    tgen_sink sink = {.write = tally_write, .ctx = &checked};
    CN_CHECK(tgen_decimal_literal_line(&sink, CHECKED_ZEROS) == CN_OK);
    CN_CHECK(checked.total == prefix_len + CHECKED_ZEROS + suffix_len);
    CN_CHECK(checked.one_at == prefix_len + CHECKED_ZEROS);
    CN_CHECK(checked.bad_in_zeros == 0);

    // The published boundary is 2^31 - 1 zeros. The total is computed without touching every byte.
    uint64_t counted = 0;
    sink = (tgen_sink){.write = count_write, .ctx = &counted};
    const uint64_t boundary_zeros = 2147483647u;
    CN_CHECK(tgen_decimal_literal_line(&sink, boundary_zeros) == CN_OK);
    CN_CHECK(counted == prefix_len + boundary_zeros + suffix_len);
}
