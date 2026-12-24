/* Vector keys against Python's exact integers: rounding under every metric, the exact order and its byte encoding, the
 * catalog and entry codecs, and the rows that a vector index refuses. */
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cn_test.h"
#include "fmt.h"
#include "vec_internal.h"

#include "vec_cases.inc"

struct vec_group {
    uint32_t query;
    uint32_t first;
    uint32_t rows;
    uint32_t dims;
};
struct vec_row {
    uint32_t start;
    uint64_t want[4];
    int order[4]; /* the sign of this row's exact distance minus the previous row's; 9 for none */
};

static const uint64_t coords[] = {VEC_COORDS};
static const struct vec_group groups[] = {VEC_GROUPS};
static const struct vec_row rows[] = {VEC_ROWS};
enum : uint32_t { N_GROUPS = sizeof groups / sizeof groups[0], BODY_MAX = 5 + 8 * 64 };

static double coord(uint32_t index)
{
    double value;
    memcpy(&value, &coords[index], sizeof value);
    return value;
}

static uint64_t bits(double value)
{
    uint64_t raw;
    memcpy(&raw, &value, sizeof raw);
    return raw;
}

/* A vector value over body, with values stored as elem (each exactly representable). */
static val_ref vector_of(uint8_t elem, const double *values, uint32_t dims, uint8_t body[BODY_MAX])
{
    base_wcursor cur = {body, body + BODY_MAX};
    CN_ASSERT(base_wr_u8(&cur, elem) && base_wr_u32le(&cur, dims));
    for (uint32_t i = 0; i < dims; i++) {
        double value = values[i];
        float narrow = (float)value;
        uint32_t single = 0;
        memcpy(&single, &narrow, sizeof single);
        bool ok = elem == VEC_F64   ? base_wr_u64le(&cur, bits(value))
                  : elem == VEC_F32 ? base_wr_u32le(&cur, single)
                  : elem == VEC_I8  ? base_wr_u8(&cur, (uint8_t)(int8_t)value)
                                    : false;
        if (elem == VEC_F16) {
            // Only values with an exact half form reach here: subnormal halves are multiples of 2^-24.
            int exp = 0;
            double mant = frexp(fabs(value), &exp);
            uint16_t half = value == 0  ? 0
                            : exp < -13 ? (uint16_t)ldexp(fabs(value), 24)
                                        : (uint16_t)((uint32_t)(exp + 14) << 10 | ((uint32_t)ldexp(mant, 11) & 1023));
            ok = base_wr_u16le(&cur, (uint16_t)(half | (signbit(value) ? 0x8000 : 0)));
        }
        CN_ASSERT(ok);
    }
    val_ref vval = {.tag = FMT_TAG_VECTOR};
    vval.u.s = (cn_slice){body, (uint64_t)(cur.p - body)};
    return vval;
}

static val_ref row_vector(uint32_t start, uint32_t dims, uint8_t body[BODY_MAX])
{
    double values[64] = {0};
    for (uint32_t i = 0; i < dims; i++) values[i] = coord(start + i);
    return vector_of(VEC_F64, values, dims, body);
}

static struct vec_query query;
static struct vec_key keys[2048];
static uint8_t encoded[2048][VEC_KEY_ENCODED_MAX];
static uint32_t encoded_len[2048];
static double rounded[2048];

static bool usable(uint32_t start, uint32_t dims, uint8_t metric)
{
    uint8_t body[BODY_MAX];
    val_ref vval = row_vector(start, dims, body);
    return vec_check(&vval, dims, metric, nullptr) == CN_OK;
}

/* The keys and encodings of the rows of group grp_i under metric. False when the query is refused. */
static bool group_keys(uint32_t grp_i, uint8_t metric)
{
    const struct vec_group *grp = &groups[grp_i];
    uint8_t qbody[BODY_MAX], body[BODY_MAX];
    val_ref qval = row_vector(grp->query, grp->dims, qbody);
    if (vec_query_open(&query, &qval, metric, nullptr) != CN_OK) return false;
    for (uint32_t row_i = 0; row_i < grp->rows; row_i++) {
        const struct vec_row *row = &rows[grp->first + row_i];
        if (!usable(row->start, grp->dims, metric)) {
            encoded_len[row_i] = 0;
            continue;
        }
        val_ref vval = row_vector(row->start, grp->dims, body);
        CN_ASSERT(vec_key_compute(&query, &vval, nullptr, &keys[row_i]) == CN_OK);
        encoded_len[row_i] = vec_key_encode(&keys[row_i], encoded[row_i]);
    }
    return true;
}

static int bytes_order(uint32_t lhs, uint32_t rhs)
{
    uint32_t n = encoded_len[lhs] < encoded_len[rhs] ? encoded_len[lhs] : encoded_len[rhs];
    int order = memcmp(encoded[lhs], encoded[rhs], n);
    if (order != 0) return order < 0 ? -1 : 1;
    return encoded_len[lhs] == encoded_len[rhs] ? 0 : encoded_len[lhs] < encoded_len[rhs] ? -1 : 1;
}

static int sign(int value)
{
    return (value > 0) - (value < 0);
}

static void rounding(int *failed, bool cosine_only)
{
    for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric++) {
        if ((metric == VEC_COSINE) != cosine_only) continue;
        for (uint32_t grp_i = 0; grp_i < N_GROUPS; grp_i++) {
            if (!group_keys(grp_i, metric)) continue;
            for (uint32_t row_i = 0; row_i < groups[grp_i].rows; row_i++) {
                if (encoded_len[row_i] == 0) continue;
                double got = vec_key_round(&query, &keys[row_i]);
                if (bits(got) != rows[groups[grp_i].first + row_i].want[metric - 1])
                    printf("  group %u row %u metric %u: got %a\n", grp_i, row_i, metric, got);
                CN_CHECK(bits(got) == rows[groups[grp_i].first + row_i].want[metric - 1]);
            }
        }
    }
}

/* Rows built from a small pool, so ties, scaled copies and near neighbours are common. */
static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t next(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

/* An exact check of a cosine rounding, separate from the code under test: d = 1 - D / sqrt(P) against the midpoints
 * around the returned double, by squaring both sides of each comparison. */
static struct {
    uint32_t dot[VEC_BIG_DIGITS], prod[VEC_BIG_DIGITS], norm[VEC_BIG_DIGITS], left[VEC_BIG_DIGITS],
        right[VEC_BIG_DIGITS], two[VEC_BIG_DIGITS], mid[VEC_BIG_DIGITS], gap[VEC_BIG_DIGITS], tmp[VEC_BIG_DIGITS];
} chk;

/* Writes value * 2^scale into out, where value >= 0 is a multiple of 2^-scale. */
static uint32_t scaled_of(double value, uint32_t scale, uint32_t *out)
{
    if (value == 0) return 0;
    int exp = 0;
    uint64_t mant = (uint64_t)ldexp(frexp(value, &exp), 53);
    int shift = exp - 53 + (int)scale;
    for (; shift < 0; shift++) {
        CN_ASSERT((mant & 1) == 0);
        mant >>= 1;
    }
    chk.tmp[0] = (uint32_t)mant;
    chk.tmp[1] = (uint32_t)(mant >> 32);
    return vec_big_shl(chk.tmp, vec_big_trim(chk.tmp, 2), (uint64_t)shift, out);
}

/* The sign of d - mid / 2^scale. dot_n and prod_n describe |D| in chk.dot and P in chk.prod. */
static int against(bool dot_negative, uint32_t dot_n, uint32_t prod_n, uint32_t mid_n, uint32_t scale)
{
    // t = 1 - mid / 2^scale = gap / 2^scale, with its sign
    memset(chk.two, 0, sizeof chk.two);
    chk.two[scale / 32] = 1u << (scale % 32);
    uint32_t two_n = scale / 32 + 1;
    int t_sign = vec_big_cmp(chk.two, two_n, chk.mid, mid_n);
    uint32_t gap_n = 0;
    if (t_sign >= 0) {
        memcpy(chk.gap, chk.two, sizeof chk.gap);
        gap_n = vec_big_sub(chk.gap, two_n, chk.mid, mid_n);
    } else {
        memcpy(chk.gap, chk.mid, sizeof chk.gap);
        gap_n = vec_big_sub(chk.gap, mid_n, chk.two, two_n);
    }
    int d_sign = dot_n == 0 ? 0 : dot_negative ? -1 : 1;
    // d - mid / 2^scale = t - D / sqrt(P)
    if (d_sign == 0) return t_sign;
    if (t_sign >= 0 && d_sign < 0) return 1;
    if (t_sign <= 0 && d_sign > 0) return -1;
    // Same signs: compare t^2 P with D^2 4^scale, and the larger magnitude decides.
    uint32_t sq_n = vec_big_mul(chk.gap, gap_n, chk.gap, gap_n, chk.tmp);
    uint32_t left_n = vec_big_mul(chk.tmp, sq_n, chk.prod, prod_n, chk.left);
    sq_n = vec_big_mul(chk.dot, dot_n, chk.dot, dot_n, chk.tmp);
    uint32_t right_n = vec_big_shl(chk.tmp, sq_n, 2ull * scale, chk.right);
    int magnitude = vec_big_cmp(chk.left, left_n, chk.right, right_n);
    return t_sign > 0 ? magnitude : -magnitude;
}

static bool rounded_correctly(const struct vec_key *key, double got)
{
    bool negative = false, unused = false;
    uint32_t dot_n = vec_big_from_acc(key->acc, chk.dot, &negative);
    uint32_t norm_n = vec_big_from_acc(key->norm, chk.norm, &unused);
    uint32_t query_n = vec_big_from_acc(query.norm, chk.tmp, &unused);
    memcpy(chk.left, chk.tmp, sizeof chk.left);
    uint32_t prod_n = vec_big_mul(chk.norm, norm_n, chk.left, query_n, chk.prod);
    if (!(got >= 0 && got <= 2)) return false;
    double below = got == 0 ? 0 : nextafter(got, 0), above = nextafter(got, 4);
    // The midpoints are multiples of 2^-(scale) once scale covers the finest ulp plus one bit.
    int exp = 0;
    frexp(below == 0 ? got : below, &exp);
    uint32_t scale = got == 0 ? 1076 : (uint32_t)(54 - (exp - 53 < -1074 ? -1021 : exp));
    if (scale > 1076) scale = 1076;
    bool even = (bits(got) & 1) == 0;
    if (got > 0) {
        uint32_t mid_n = scaled_of(below, scale, chk.mid);
        uint32_t other = scaled_of(got, scale, chk.gap);
        mid_n = vec_big_add(chk.mid, mid_n, chk.gap, other);
        if (mid_n > 0) {
            for (uint32_t i = 0; i + 1 < mid_n; i++) chk.mid[i] = chk.mid[i] >> 1 | chk.mid[i + 1] << 31;
            chk.mid[mid_n - 1] >>= 1;
            mid_n = vec_big_trim(chk.mid, mid_n);
        }
        int low = against(negative, dot_n, prod_n, mid_n, scale);
        if (low < 0 || (low == 0 && !even)) return false;
    }
    uint32_t mid_n = scaled_of(got, scale, chk.mid);
    uint32_t other = scaled_of(above, scale, chk.gap);
    mid_n = vec_big_add(chk.mid, mid_n, chk.gap, other);
    for (uint32_t i = 0; i + 1 < mid_n; i++) chk.mid[i] = chk.mid[i] >> 1 | chk.mid[i + 1] << 31;
    chk.mid[mid_n - 1] >>= 1;
    mid_n = vec_big_trim(chk.mid, mid_n);
    int high = against(negative, dot_n, prod_n, mid_n, scale);
    return high < 0 || (high == 0 && even);
}

CN_TEST(u_vec_cosine_round)
{
    enum : uint32_t { PAIRS = 100000, DIMS_MAX = 6 };
    rounding(failed, true);
    // 10^5 random pairs: coordinates over every exponent range, and rows equal, scaled, opposite or one ulp from the
    // query, where the distance is 0, 2 or tiny.
    uint8_t qbody[BODY_MAX], body[BODY_MAX];
    double qvalues[DIMS_MAX], values[DIMS_MAX];
    for (uint32_t pair = 0; pair < PAIRS; pair++) {
        uint32_t dims = 1 + (uint32_t)(next() % DIMS_MAX);
        int low = (int)(next() % 2098) - 1074, span = (int)(next() % 64);
        for (uint32_t i = 0; i < dims; i++) {
            int exp = low + (int)(next() % (uint64_t)(span + 1));
            qvalues[i] = ldexp((double)(next() >> 11) / 0x1p53 + 0.5, exp > 1023 ? 1023 : exp) * (next() & 1 ? -1 : 1);
        }
        uint64_t kind = next() % 5;
        for (uint32_t i = 0; i < dims; i++) {
            int exp = low + (int)(next() % (uint64_t)(span + 1));
            double fresh = ldexp((double)(next() >> 11) / 0x1p53 + 0.5, exp > 1023 ? 1023 : exp);
            values[i] = kind == 0   ? qvalues[i]
                        : kind == 1 ? -qvalues[i]
                        : kind == 2 ? nextafter(qvalues[i], i == 0 ? INFINITY : qvalues[i])
                                    : fresh * (next() & 1 ? -1 : 1);
        }
        val_ref qval = vector_of(VEC_F64, qvalues, dims, qbody), vval = vector_of(VEC_F64, values, dims, body);
        if (vec_query_open(&query, &qval, VEC_COSINE, nullptr) != CN_OK ||
            vec_check(&vval, dims, VEC_COSINE, nullptr) != CN_OK)
            continue;
        CN_CHECK(vec_key_compute(&query, &vval, nullptr, &keys[0]) == CN_OK);
        double got = vec_key_round(&query, &keys[0]);
        if (!rounded_correctly(&keys[0], got)) printf("  pair %u: %a\n", pair, got);
        CN_CHECK(rounded_correctly(&keys[0], got));
    }
}

CN_TEST(u_vec_key_round)
{
    rounding(failed, false);
}

static double random_value(uint8_t elem)
{
    uint64_t raw = next();
    switch (elem) {
    case VEC_I8: return (double)(int8_t)raw;
    case VEC_F16: {
        // Any finite half: a 10-bit mantissa and an exponent from the subnormals to 2^15.
        int exp = (int)(raw >> 16 & 31);
        double mant = (double)(raw & 1023);
        double value = exp == 0 ? ldexp(mant, -24) : exp == 31 ? 65504.0 : ldexp(mant + 1024, exp - 25);
        return raw >> 40 & 1 ? -value : value;
    }
    case VEC_F32: {
        uint32_t single = (uint32_t)raw;
        if ((single >> 23 & 255) == 255) single &= 0xBF7FFFFFu;
        float value;
        memcpy(&value, &single, sizeof value);
        return value;
    }
    default: {
        if ((raw >> 52 & 2047) == 2047) raw &= 0xBFEFFFFFFFFFFFFFull;
        double value;
        memcpy(&value, &raw, sizeof value);
        return value;
    }
    }
}

static uint32_t order_index[2048];
static int by_encoding(const void *lhs, const void *rhs)
{
    return bytes_order(*(const uint32_t *)lhs, *(const uint32_t *)rhs);
}

/* Keys lhs and rhs: the order of their bytes equals vec_key_compare, rounding is monotone, and neither encoding is a
 * proper prefix of the other. */
static bool neighbours_agree(uint32_t lhs, uint32_t rhs)
{
    int order = vec_key_compare(&keys[lhs], &keys[rhs]);
    uint32_t shorter = encoded_len[lhs] < encoded_len[rhs] ? encoded_len[lhs] : encoded_len[rhs];
    double left = rounded[lhs], right = rounded[rhs];
    return order == bytes_order(lhs, rhs) && (order >= 0 || left <= right) && (order <= 0 || left >= right) &&
           (encoded_len[lhs] == encoded_len[rhs] || memcmp(encoded[lhs], encoded[rhs], shorter) != 0);
}

CN_TEST(u_vec_encode_order)
{
    enum : uint32_t { DIMS = 4, KEYS = 2048, POOL = 24 };
#ifdef __OPTIMIZE__
    enum : uint32_t { KEYS_TOTAL = 1000000 };
#else
    // Unoptimized, a key costs about 30 us; the optimized (asan) build runs 10^6 of each kind.
    enum : uint32_t { KEYS_TOTAL = 10000 };
#endif
    // The exact order against Python, and bytes against vec_key_compare, within each generated group.
    for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric++)
        for (uint32_t grp_i = 0; grp_i < N_GROUPS; grp_i++) {
            if (!group_keys(grp_i, metric)) continue;
            for (uint32_t row_i = 0; row_i < groups[grp_i].rows; row_i++) {
                if (encoded_len[row_i] == 0) continue;
                int want = rows[groups[grp_i].first + row_i].order[metric - 1];
                if (row_i > 0 && encoded_len[row_i - 1] != 0 && want != 9)
                    CN_CHECK(sign(vec_key_compare(&keys[row_i], &keys[row_i - 1])) == want);
                for (uint32_t prior = 0; prior < row_i; prior++)
                    if (encoded_len[prior] != 0)
                        CN_CHECK(sign(vec_key_compare(&keys[row_i], &keys[prior])) == bytes_order(row_i, prior));
            }
        }
    // Random keys of every metric and element type: the first 2,048 sorted by their bytes agree with vec_key_compare
    // and vec_key_round between neighbours, then 10^6 keys each against the one before; no shorter encoding is a
    // prefix of a longer one.
    for (uint8_t elem = VEC_F16; elem <= VEC_I8; elem++)
        for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric++) {
            double pool[POOL][DIMS] = {0}, values[DIMS] = {0};
            uint8_t qbody[BODY_MAX], body[BODY_MAX];
            for (uint32_t pi = 0; pi < POOL; pi++)
                for (uint32_t di = 0; di < DIMS; di++) pool[pi][di] = random_value(elem);
            for (uint32_t di = 0; di < DIMS; di++) values[di] = elem == VEC_I8 ? 3.0 : random_value(elem);
            val_ref qval = vector_of(elem, values, DIMS, qbody);
            if (vec_query_open(&query, &qval, metric, nullptr) != CN_OK) continue;
            for (uint32_t made = 0; made < KEYS_TOTAL;) {
                for (uint32_t di = 0; di < DIMS; di++) {
                    uint64_t pick = next();
                    values[di] = pick % 4 == 0 ? random_value(elem) : pool[pick % POOL][di];
                }
                val_ref vval = vector_of(elem, values, DIMS, body);
                if (vec_check(&vval, DIMS, metric, nullptr) != CN_OK) continue;
                // Past the sorted batch, slots 0 and 1 alternate, so each key is checked against the one before.
                uint32_t slot = made < KEYS ? made : made % 2;
                CN_CHECK(vec_key_compute(&query, &vval, nullptr, &keys[slot]) == CN_OK);
                encoded_len[slot] = vec_key_encode(&keys[slot], encoded[slot]);
                rounded[slot] = vec_key_round(&query, &keys[slot]);
                CN_CHECK(encoded_len[slot] <= VEC_KEY_ENCODED_MAX);
                order_index[slot] = slot;
                if (made >= KEYS) CN_CHECK(neighbours_agree(slot ^ 1, slot));
                if (++made == KEYS) {
                    qsort(order_index, KEYS, sizeof order_index[0], by_encoding);
                    for (uint32_t i = 0; i + 1 < KEYS; i++)
                        CN_CHECK(neighbours_agree(order_index[i], order_index[i + 1]));
                }
            }
        }
}

CN_TEST(u_vec_elem_widen)
{
    // The same values stored as each element type give one key.
    static const double values[] = {-3.0, 2.0, 0.0, 96.0, -0.0, 1.0};
    uint8_t qbody[BODY_MAX], body[BODY_MAX];
    static const double halves[] = {0x1p-24, -0x1.ffcp15, 0x1.004p-14, 6.0, -0x1p-20, 1.5};
    static struct vec_key first;
    for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric++) {
        val_ref qval = vector_of(VEC_F64, values, 6, qbody);
        CN_CHECK(vec_query_open(&query, &qval, metric, nullptr) == CN_OK);
        for (uint8_t elem = VEC_F16; elem <= VEC_I8; elem++) {
            val_ref vval = vector_of(elem, values, 6, body);
            CN_CHECK(vec_key_compute(&query, &vval, nullptr, &keys[0]) == CN_OK);
            if (elem == VEC_F16) first = keys[0];
            CN_CHECK(vec_key_compare(&first, &keys[0]) == 0);
        }
        for (uint8_t elem = VEC_F16; elem <= VEC_F64; elem++) {
            val_ref vval = vector_of(elem, halves, 6, body);
            CN_CHECK(vec_key_compute(&query, &vval, nullptr, &keys[elem]) == CN_OK);
            CN_CHECK(elem == VEC_F16 || vec_key_compare(&keys[VEC_F16], &keys[elem]) == 0);
        }
    }
}

CN_TEST(u_vec_spec_codec)
{
    uint8_t out[VEC_SPEC_BYTES];
    struct vec_spec spec = {.dims = 768, .elem = VEC_F32, .metric = VEC_COSINE}, back;
    CN_CHECK(vec_spec_encode(&spec, out) == CN_OK);
    static const uint8_t want[VEC_SPEC_BYTES] = {0x00, 0x03, 0, 0, VEC_F32, VEC_COSINE};
    CN_CHECK(memcmp(out, want, sizeof want) == 0);
    CN_CHECK(vec_spec_decode((cn_slice){out, VEC_SPEC_BYTES}, &back) == CN_OK);
    CN_CHECK(back.dims == 768 && back.elem == VEC_F32 && back.metric == VEC_COSINE && back.flags == 0);
    const struct vec_spec approx = {.dims = 8, .elem = VEC_F32, .metric = VEC_L2SQ, .flags = VEC_SPEC_APPROX};
    CN_CHECK(vec_spec_encode(&approx, out) == CN_OK && out[6] == VEC_SPEC_APPROX);
    CN_CHECK(vec_spec_decode((cn_slice){out, VEC_SPEC_BYTES}, &back) == CN_OK && back.flags == VEC_SPEC_APPROX);
    // L1 is for exact scans only, and the approximate index ranks by squared L2 only. No dimension, an unknown element
    // type, metric or flag, a pad byte or a length is refused.
    static const struct vec_spec bad[] = {
        {.dims = 3, .elem = VEC_F32, .metric = VEC_L1},
        {.dims = 0, .elem = VEC_F32, .metric = VEC_L2SQ},
        {.dims = 3, .elem = 5, .metric = VEC_L2SQ},
        {.dims = 3, .elem = 0, .metric = VEC_L2SQ},
        {.dims = 3, .elem = VEC_I8, .metric = 0},
        {.dims = 3, .elem = VEC_I8, .metric = 5},
        {.dims = 3, .elem = VEC_F32, .metric = VEC_COSINE, .flags = VEC_SPEC_APPROX},
        {.dims = 3, .elem = VEC_F32, .metric = VEC_L2SQ, .flags = 2},
    };
    for (uint32_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CN_CHECK(vec_spec_encode(&bad[i], out) == CN_ERR_ARGUMENT);
        uint8_t raw[VEC_SPEC_BYTES] = {(uint8_t)bad[i].dims, 0, 0, 0, bad[i].elem, bad[i].metric, bad[i].flags};
        CN_CHECK(vec_spec_decode((cn_slice){raw, VEC_SPEC_BYTES}, &back) == CN_ERR_CORRUPT_PAGE);
    }
    CN_CHECK(vec_spec_encode(&spec, out) == CN_OK);
    CN_CHECK(vec_spec_decode((cn_slice){out, VEC_SPEC_BYTES - 1}, &back) == CN_ERR_CORRUPT_PAGE);
    out[VEC_SPEC_BYTES - 1] = 1;
    CN_CHECK(vec_spec_decode((cn_slice){out, VEC_SPEC_BYTES}, &back) == CN_ERR_CORRUPT_PAGE);
}

CN_TEST(u_vec_entry_codec)
{
    static const double order[] = {-INFINITY, -DBL_MAX, -1.0, -0x1p-1074, -0.0, 0.0, 0x1p-1074, 1.0, DBL_MAX, INFINITY};
    uint8_t prev[VEC_ENTRY_BYTES], cur[VEC_ENTRY_BYTES];
    for (uint32_t i = 0; i < sizeof order / sizeof order[0]; i++)
        for (uint64_t owner = 0; owner < 3; owner++) {
            uint64_t id = owner == 2 ? UINT64_MAX : owner;
            vec_entry_encode(order[i], id, cur);
            double distance = 0;
            uint64_t back = 0;
            vec_entry_decode(cur, &distance, &back);
            CN_CHECK(bits(distance) == bits(order[i]) && back == id);
            CN_CHECK((i == 0 && owner == 0) || memcmp(prev, cur, VEC_ENTRY_BYTES) < 0);
            memcpy(prev, cur, sizeof cur);
        }
}

CN_TEST(u_vec_bad_rows)
{
    // The key half: each bad vector kind alone is refused before a key is computed.
    uint8_t body[BODY_MAX];
    double values[3] = {1.0, 2.0, 3.0};
    val_ref good = vector_of(VEC_F64, values, 3, body);
    CN_CHECK(vec_check(&good, 3, VEC_COSINE, nullptr) == CN_OK);
    CN_CHECK(vec_check(&good, 4, VEC_L2SQ, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(vec_check(&good, 3, 0, nullptr) == CN_ERR_ARGUMENT);
    static const double bad[] = {NAN, INFINITY, -INFINITY};
    for (uint32_t i = 0; i < 3; i++) {
        values[1] = bad[i];
        val_ref vval = vector_of(VEC_F64, values, 3, body);
        for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric++)
            CN_CHECK(vec_check(&vval, 3, metric, nullptr) == CN_ERR_ARGUMENT);
        CN_CHECK(vec_query_open(&query, &vval, VEC_L2SQ, nullptr) == CN_ERR_ARGUMENT);
    }
    const double zero[3] = {0.0, -0.0, 0.0};
    val_ref zeros = vector_of(VEC_F32, zero, 3, body);
    CN_CHECK(vec_check(&zeros, 3, VEC_COSINE, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(vec_check(&zeros, 3, VEC_L2SQ, nullptr) == CN_OK);
    CN_CHECK(vec_query_open(&query, &zeros, VEC_COSINE, nullptr) == CN_ERR_ARGUMENT);
    val_ref text = {.tag = FMT_TAG_STRING};
    text.u.s = (cn_slice){(const uint8_t *)"abc", 3};
    CN_CHECK(vec_check(&text, 3, VEC_L2SQ, nullptr) == CN_ERR_TYPE);
}

/* Row row_i of group grp_i under metric: its key goes into keys[row_i]. */
static double round_of(uint32_t grp_i, uint32_t row_i, uint8_t metric)
{
    CN_ASSERT(group_keys(grp_i, metric) && encoded_len[row_i] != 0);
    return vec_key_round(&query, &keys[row_i]);
}

CN_TEST(u_vec_distance_overflow)
{
    // Group 1: [0] to [2e200] and [1e200]. Group 2: [-DBL_MAX] to [DBL_MAX] and [-DBL_MAX/2]. Group 3: near DBL_MAX in
    // two dimensions, for every metric. Group 4: subnormal coordinates whose squares underflow.
    CN_CHECK(isinf(round_of(1, 0, VEC_L2SQ)) && isinf(round_of(1, 1, VEC_L2SQ)));
    CN_CHECK(vec_key_compare(&keys[1], &keys[0]) < 0);
    for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric += 3) {
        CN_CHECK(isinf(round_of(2, 0, metric)) && isinf(round_of(2, 1, metric)) == (metric == VEC_L2SQ));
        CN_CHECK(vec_key_compare(&keys[1], &keys[0]) < 0);
    }
    for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric++) {
        CN_CHECK(group_keys(3, metric));
        for (uint32_t row_i = 1; row_i < groups[3].rows; row_i++)
            CN_CHECK(sign(vec_key_compare(&keys[row_i], &keys[row_i - 1])) ==
                     rows[groups[3].first + row_i].order[metric - 1]);
    }
    CN_CHECK(round_of(3, 0, VEC_COSINE) == 0.0 && round_of(3, 1, VEC_COSINE) == 1.0);
    CN_CHECK(round_of(4, 1, VEC_L2SQ) == 0.0 && round_of(4, 0, VEC_L2SQ) == 0.0);
    CN_CHECK(vec_key_compare(&keys[1], &keys[0]) < 0 && vec_key_compare(&keys[0], &keys[2]) < 0);
}

CN_TEST(u_vec_product_underflow)
{
    // Group 0: the dot product of the first row is exactly 2^-1126 and rounds to -0.0, and that of the zero row rounds
    // to +0.0. The first still ranks strictly ahead.
    CN_CHECK(bits(round_of(0, 0, VEC_NEG_IP)) == bits(-0.0));
    CN_CHECK(bits(round_of(0, 1, VEC_NEG_IP)) == bits(0.0));
    CN_CHECK(vec_key_compare(&keys[0], &keys[1]) < 0 && bytes_order(0, 1) < 0);
}
