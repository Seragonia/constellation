/* Vector values: the index's catalog bytes, validation, the query, exact distance keys and the 16-byte entries. */
#include "vec_internal.h"

#include "bt.h"

#include <float.h>
#include <math.h>

enum : uint32_t { SPEC_USED = 7 };

static const uint8_t elem_bytes[] = {[VEC_F16] = 2, [VEC_F32] = 4, [VEC_F64] = 8, [VEC_I8] = 1};

static bool spec_valid(const struct vec_spec *spec)
{
    return spec->dims > 0 && spec->elem >= VEC_F16 && spec->elem <= VEC_I8 &&
           (spec->metric == VEC_L2SQ || spec->metric == VEC_COSINE || spec->metric == VEC_NEG_IP) &&
           (spec->flags & ~VEC_SPEC_APPROX) == 0 && (!(spec->flags & VEC_SPEC_APPROX) || spec->metric != VEC_COSINE);
}

cn_status vec_spec_encode(const struct vec_spec *spec, uint8_t out[VEC_SPEC_BYTES])
{
    memset(out, 0, VEC_SPEC_BYTES);
    if (!spec_valid(spec)) return CN_ERR_ARGUMENT;
    base_wcursor cur = {out, out + VEC_SPEC_BYTES};
    CN_ASSERT(base_wr_u32le(&cur, spec->dims) && base_wr_u8(&cur, spec->elem) && base_wr_u8(&cur, spec->metric) &&
              base_wr_u8(&cur, spec->flags));
    return CN_OK;
}

cn_status vec_spec_decode(cn_slice bytes, struct vec_spec *out)
{
    *out = (struct vec_spec){0};
    struct vec_spec spec = {0};
    base_cursor cur = {bytes.ptr, bytes.ptr + bytes.len};
    if (bytes.len != VEC_SPEC_BYTES || !base_rd_u32le(&cur, &spec.dims) || !base_rd_u8(&cur, &spec.elem) ||
        !base_rd_u8(&cur, &spec.metric) || !base_rd_u8(&cur, &spec.flags) || !spec_valid(&spec))
        return CN_ERR_CORRUPT_PAGE;
    for (uint32_t i = SPEC_USED; i < VEC_SPEC_BYTES; i++)
        if (bytes.ptr[i] != 0) return CN_ERR_CORRUPT_PAGE;
    *out = spec;
    return CN_OK;
}

enum : uint32_t { HEAD_BYTES = 5 };

static bool head_valid(uint8_t elem, uint32_t dims, uint64_t rest)
{
    return elem >= VEC_F16 && elem <= VEC_I8 && rest == (uint64_t)dims * elem_bytes[elem];
}

cn_status vec_body_of(const val_ref *value, const struct run_ctx *run, struct vec_body *out)
{
    out->large = value->tag == FMT_TAG_LOB_REF;
    out->window_first = out->window_n = 0;
    uint8_t head[21];
    uint32_t got = 0;
    base_cursor cur;
    uint8_t tag = value->tag;
    uint64_t len;
    if (out->large) {
        memcpy(&out->loc, value->u.raw, sizeof out->loc);
        tag = out->loc.lob.inner_tag;
        if (tag != FMT_TAG_VECTOR && tag != FMT_TAG_LIST) return CN_ERR_TYPE;
        out->run = run;
        len = out->loc.lob.len;
        CN_TRY(lob_read(run->pool, nullptr, &out->loc, 0, head, sizeof head, &got));
        cur = (base_cursor){head, head + got};
    } else {
        if (tag != FMT_TAG_VECTOR && tag != FMT_TAG_LIST) return CN_ERR_TYPE;
        len = value->u.s.len;
        cur = (base_cursor){value->u.s.ptr, value->u.s.ptr + len};
    }
    const uint8_t *start = cur.p;
    out->list = tag == FMT_TAG_LIST;
    if (out->list) {
        uint64_t count, bytes;
        if (!base_rd_leb128(&cur, &count) || !base_rd_leb128(&cur, &bytes)) return CN_ERR_CORRUPT_PAGE;
        if (!count || count > UINT32_MAX || bytes != count * 9 || cur.p == cur.end ||
            (*cur.p != FMT_TAG_INTEGER && *cur.p != FMT_TAG_FLOAT))
            return CN_ERR_TYPE;
        out->elem = VEC_F64;
        out->dims = (uint32_t)count;
    } else if (!base_rd_u8(&cur, &out->elem) || !base_rd_u32le(&cur, &out->dims) ||
               !head_valid(out->elem, out->dims, len - HEAD_BYTES))
        return CN_ERR_CORRUPT_PAGE;
    out->header = (uint8_t)(cur.p - start);
    if (!out->large) out->values = cur.p;
    return CN_OK;
}

static double half_to_double(uint16_t half)
{
    uint32_t exp = half >> 10 & 31, mant = half & 1023;
    double value = exp == 0    ? ldexp(mant, -24)
                   : exp == 31 ? (mant == 0 ? __builtin_inf() : __builtin_nan(""))
                               : ldexp(mant | 1024, (int)exp - 25);
    return half >> 15 ? -value : value;
}

/* Every element type widens exactly. */
static double widen(uint8_t elem, const uint8_t *src)
{
    base_cursor cur = {src, src + elem_bytes[elem]};
    uint8_t byte = 0;
    uint16_t half = 0;
    uint32_t single = 0;
    uint64_t wide = 0;
    float narrow = 0;
    double value = 0;
    switch (elem) {
    case VEC_F16: CN_ASSERT(base_rd_u16le(&cur, &half)); return half_to_double(half);
    case VEC_F32:
        CN_ASSERT(base_rd_u32le(&cur, &single));
        memcpy(&narrow, &single, sizeof narrow);
        return narrow;
    case VEC_F64:
        CN_ASSERT(base_rd_u64le(&cur, &wide));
        memcpy(&value, &wide, sizeof value);
        return value;
    default: CN_ASSERT(base_rd_u8(&cur, &byte)); return (int8_t)byte;
    }
}

cn_status vec_body_at(struct vec_body *body, uint32_t index, double *out)
{
    uint32_t size = body->list ? 9 : elem_bytes[body->elem];
    const uint8_t *p;
    if (body->large && (index < body->window_first || index - body->window_first >= body->window_n)) {
        uint32_t want =
            body->dims - index < sizeof body->window / size ? body->dims - index : sizeof body->window / size;
        uint32_t got = 0;
        CN_TRY(lob_read(body->run->pool, nullptr, &body->loc, body->header + (uint64_t)index * size, body->window,
                        want * size, &got));
        if (got != want * size) return CN_ERR_CORRUPT_PAGE;
        body->window_first = index;
        body->window_n = want;
    }
    p = body->large ? body->window + (size_t)(index - body->window_first) * size : body->values + (size_t)index * size;
    if (body->list) {
        if (*p == FMT_TAG_INTEGER) {
            *out = (double)(int64_t)base_le64(p + 1);
            return CN_OK;
        }
        if (*p++ != FMT_TAG_FLOAT) return CN_ERR_TYPE;
    }
    *out = widen(body->elem, p);
    return CN_OK;
}

cn_status vec_check(const val_ref *value, uint32_t dims, uint8_t metric, const struct run_ctx *run)
{
    if (metric < VEC_L2SQ || metric > VEC_L1) return CN_ERR_ARGUMENT;
    struct vec_body body;
    CN_TRY(vec_body_of(value, run, &body));
    if (body.dims != dims) return CN_ERR_ARGUMENT;
    bool nonzero = false;
    for (uint32_t i = 0; i < body.dims; i++) {
        double coord = 0;
        CN_TRY(vec_body_at(&body, i, &coord));
        if (!isfinite(coord)) return CN_ERR_ARGUMENT;
        nonzero |= coord != 0;
    }
    return metric == VEC_COSINE && !nonzero ? CN_ERR_ARGUMENT : CN_OK;
}

cn_status vec_query_open(struct vec_query *query, const val_ref *value, uint8_t metric, const struct run_ctx *run)
{
    memset(query, 0, sizeof *query);
    struct vec_body body;
    CN_TRY(vec_body_of(value, run, &body));
    CN_TRY(vec_check(value, body.dims, metric, run));
    struct val_xacc72 *norm = (struct val_xacc72 *)(void *)query->norm;
    for (uint32_t i = 0; metric == VEC_COSINE && i < body.dims; i++) {
        double coord = 0;
        CN_TRY(vec_body_at(&body, i, &coord));
        val_xacc_add_product(norm, coord, coord);
    }
    query->vector = *value;
    query->dims = body.dims;
    query->metric = metric;
    return CN_OK;
}

cn_status vec_key_compute(const struct vec_query *query, const val_ref *row, const struct run_ctx *run,
                          struct vec_key *out)
{
    memset(out, 0, sizeof *out);
    struct vec_body qbody, body;
    CN_TRY(vec_body_of(&query->vector, run, &qbody));
    CN_TRY(vec_body_of(row, run, &body));
    CN_ASSERT(body.dims == qbody.dims);
    struct val_xacc72 *acc = (struct val_xacc72 *)(void *)out->acc, *norm = (struct val_xacc72 *)(void *)out->norm;
    for (uint32_t i = 0; i < body.dims; i++) {
        double coord = 0, target = 0;
        CN_TRY(vec_body_at(&body, i, &coord));
        CN_TRY(vec_body_at(&qbody, i, &target));
        switch (query->metric) {
        case VEC_L2SQ:
            // (x - y)^2 = x^2 - 2xy + y^2, and each product is exact, so no difference can overflow.
            val_xacc_add_product(acc, coord, coord);
            val_xacc_add_product(acc, coord, -target);
            val_xacc_add_product(acc, coord, -target);
            val_xacc_add_product(acc, target, target);
            break;
        case VEC_NEG_IP: val_xacc_add_product(acc, coord, -target); break;
        case VEC_L1:
            val_xacc_add_product(acc, coord > target ? coord : target, 1.0);
            val_xacc_add_product(acc, coord > target ? target : coord, -1.0);
            break;
        default:
            val_xacc_add_product(acc, coord, target);
            val_xacc_add_product(norm, coord, coord);
            break;
        }
    }
    out->metric = query->metric;
    return CN_OK;
}

cn_status vec_distance_floor(const struct vec_query *query, const val_ref *row, const struct run_ctx *run, double *out)
{
    *out = -INFINITY;
    struct vec_body qbody, body;
    CN_TRY(vec_body_of(&query->vector, run, &qbody));
    CN_TRY(vec_body_of(row, run, &body));
    CN_ASSERT(body.dims == qbody.dims);
    // Binary64 sums whose error is at most (dims + 3) units of roundoff of the summed magnitudes, plus one subnormal
    // step per product; twice that is taken off.
    double sum = 0, mag = 0, nx = 0, nq = 0;
    for (uint32_t i = 0; i < body.dims; i++) {
        double coord = 0, target = 0;
        CN_TRY(vec_body_at(&body, i, &coord));
        CN_TRY(vec_body_at(&qbody, i, &target));
        double term = query->metric == VEC_L2SQ ? (coord - target) * (coord - target)
                      : query->metric == VEC_L1 ? fabs(coord - target)
                                                : coord * target;
        sum += term;
        mag += fabs(term);
        nx += coord * coord;
        nq += target * target;
    }
    const double rel = 2.0 * (body.dims + 3) * 0x1p-53, tiny = 2.0 * body.dims * 0x1p-1074;
    const double err = mag * rel + tiny;
    if (!isfinite(err) || !isfinite(nx) || !isfinite(nq)) return CN_OK;
    switch (query->metric) {
    case VEC_L2SQ:
    case VEC_L1: *out = sum - err; return CN_OK;
    case VEC_NEG_IP: *out = -sum - err; return CN_OK;
    default: {
        const double top = sum + err, nx_lo = nx - (nx * rel + tiny), nq_lo = nq - (nq * rel + tiny);
        const double nx_hi = nx + nx * rel + tiny, nq_hi = nq + nq * rel + tiny;
        if (top >= 0 && (nx_lo <= 0 || nq_lo <= 0)) return CN_OK;
        // Each norm on its own: their product overflows near DBL_MAX, and a subnormal divisor would lose its bound.
        const double den = top >= 0 ? sqrt(nx_lo) * sqrt(nq_lo) : sqrt(nx_hi) * sqrt(nq_hi);
        if (!(den >= DBL_MIN && den <= DBL_MAX)) return CN_OK;
        const double cos = top / den;
        if (isfinite(cos)) *out = 1 - (cos + fabs(cos) * 0x1p-48) - 0x1p-50;
        return CN_OK;
    }
    }
}

void vec_entry_encode(double distance, uint64_t owner, uint8_t out[VEC_ENTRY_BYTES])
{
    uint64_t bits;
    memcpy(&bits, &distance, sizeof bits);
    bits = bits >> 63 ? ~bits : bits ^ 1ull << 63;
    base_wcursor cur = {out, out + VEC_ENTRY_BYTES};
    CN_ASSERT(base_wr_u64be(&cur, bits) && base_wr_u64be(&cur, owner));
}

void vec_entry_decode(const uint8_t src[VEC_ENTRY_BYTES], double *distance, uint64_t *owner)
{
    base_cursor cur = {src, src + VEC_ENTRY_BYTES};
    uint64_t bits = 0;
    CN_ASSERT(base_rd_u64be(&cur, &bits) && base_rd_u64be(&cur, owner));
    bits = bits >> 63 ? bits ^ 1ull << 63 : ~bits;
    memcpy(distance, &bits, sizeof bits);
}

/* Cosine distance is 1 - D / sqrt(Nx * Nq), where D is the exact dot product and Nx and Nq are the exact squared norms.
 * All are integers in units of 2^-2148, below 2^4228. Ordering and encoding compare D^2 / Nx with the sign of D.
 * Rounding works on floor(sqrt(D^2 * 4^p / P)) with P = Nx * Nq, whose exactness test gives the sticky bit. */
enum : uint32_t {
    COS_SHIFT = 8456,   /* 2^8456 > Nx * Ny: distinct ratios D^2 / N then floor apart */
    COS_Q_BYTES = 1586, /* Q = floor(D^2 * 2^8456 / Nx) < Nq * 2^8456 < 2^12,684 */
    COS_P_MAX = 1077,   /* two bits below the smallest subnormal */
    CLASS_CLOSE = 0,
    CLASS_ZERO = 1,
    CLASS_FAR = 2,
};
static_assert(3 + COS_Q_BYTES <= VEC_KEY_ENCODED_MAX);

/* The numbers run to 2 KiB each, past the frame limit, so they live per thread. */
static thread_local struct {
    uint32_t num[VEC_BIG_DIGITS], den[VEC_BIG_DIGITS], quo[VEC_BIG_DIGITS], tmp[VEC_BIG_DIGITS], root[VEC_BIG_DIGITS];
} big;

/* Writes |D|^2 into big.num and returns the class of D's sign. */
static uint32_t dot_square(const int64_t dot[VEC_LIMBS], uint32_t *n)
{
    bool negative = false;
    uint32_t dot_n = vec_big_from_acc(dot, big.tmp, &negative);
    *n = vec_big_mul(big.tmp, dot_n, big.tmp, dot_n, big.num);
    return dot_n == 0 ? CLASS_ZERO : negative ? CLASS_FAR : CLASS_CLOSE;
}

static uint32_t norm_of(const int64_t norm[VEC_LIMBS], uint32_t *out)
{
    bool negative = false;
    uint32_t n = vec_big_from_acc(norm, out, &negative);
    CN_ASSERT(!negative && n > 0);
    return n;
}

static int cosine_compare(const struct vec_key *left, const struct vec_key *right)
{
    uint32_t left_n = 0, right_n = 0;
    uint32_t left_class = dot_square(left->acc, &left_n);
    uint32_t cross_left = vec_big_mul(big.num, left_n, big.root, norm_of(right->norm, big.root), big.den);
    uint32_t right_class = dot_square(right->acc, &right_n);
    if (left_class != right_class) return left_class < right_class ? -1 : 1;
    if (left_class == CLASS_ZERO) return 0;
    uint32_t cross_right = vec_big_mul(big.num, right_n, big.root, norm_of(left->norm, big.root), big.quo);
    int order = vec_big_cmp(big.den, cross_left, big.quo, cross_right);
    // A larger D^2 / N is closer when D is positive and farther when it is negative.
    return left_class == CLASS_CLOSE ? -order : order;
}

int vec_key_compare(const struct vec_key *left, const struct vec_key *right)
{
    CN_ASSERT(left->metric == right->metric);
    if (left->metric == VEC_COSINE) return cosine_compare(left, right);
    return val_xacc72_cmp((const struct val_xacc72 *)(const void *)left->acc,
                          (const struct val_xacc72 *)(const void *)right->acc);
}

uint32_t vec_key_encode(const struct vec_key *key, uint8_t out[VEC_KEY_ENCODED_MAX])
{
    if (key->metric != VEC_COSINE) {
        val_xacc72_encode((const struct val_xacc72 *)(const void *)key->acc, out);
        return VAL_XACC72_BYTES;
    }
    uint32_t n = 0;
    uint32_t cls = dot_square(key->acc, &n);
    out[0] = (uint8_t)cls;
    if (cls == CLASS_ZERO) return 1;
    uint32_t num_n = vec_big_shl(big.num, n, COS_SHIFT, big.quo);
    uint32_t quot_n = vec_big_divmod(big.quo, &num_n, big.root, norm_of(key->norm, big.root), big.num);
    CN_ASSERT(vec_big_bits(big.num, quot_n) <= 8ull * COS_Q_BYTES);
    // Big-endian after its byte count, both complemented when D is positive, where a larger quotient is closer. Without
    // leading zero bytes, near ties differ within a sorter's prefix instead of 1,500 bytes in.
    uint8_t flip = cls == CLASS_CLOSE ? 0xFF : 0;
    uint32_t len = 4 * quot_n;
    while (len > 0 && (uint8_t)(big.num[(len - 1) / 4] >> (8 * ((len - 1) % 4))) == 0) len--;
    out[1] = (uint8_t)(len >> 8) ^ flip;
    out[2] = (uint8_t)len ^ flip;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t pos = len - 1 - i;
        out[3 + i] = (uint8_t)(big.num[pos / 4] >> (8 * (pos % 4))) ^ flip;
    }
    return 3 + len;
}

/* x * 2^-p rounded to nearest, ties to even. sticky means that the exact value lies above x * 2^-p. */
static double round_scaled(unsigned __int128 fixed, uint32_t prec, bool sticky)
{
    uint64_t high = (uint64_t)(fixed >> 64), low = (uint64_t)fixed;
    int bits = high != 0 ? 128 - __builtin_clzll(high) : low != 0 ? 64 - __builtin_clzll(low) : 0;
    int shift = bits - 53 > (int)prec - 1074 ? bits - 53 : (int)prec - 1074;
    CN_ASSERT(shift > 0 && shift < 128);
    unsigned __int128 one = 1, rest = fixed & ((one << shift) - 1), half = one << (shift - 1);
    unsigned __int128 mant = fixed >> shift;
    mant += rest > half || (rest == half && (sticky || (mant & 1) != 0));
    return ldexp((double)(uint64_t)mant, shift - (int)prec);
}

static double cosine_round(const struct vec_query *query, const struct vec_key *key)
{
    uint32_t prod_n =
        vec_big_mul(big.tmp, norm_of(key->norm, big.tmp), big.root, norm_of(query->norm, big.root), big.den);
    uint32_t square_n = 0;
    uint32_t cls = dot_square(key->acc, &square_n);
    if (cls == CLASS_ZERO) return 1.0;
    uint32_t prec = 64;
    if (cls == CLASS_CLOSE) {
        // d = (P - D^2) / (sqrt(P) * (sqrt(P) + D)) lies within a factor 2 of E / 2P, which sizes p.
        memcpy(big.quo, big.den, sizeof *big.quo * prod_n);
        uint32_t excess_n = vec_big_sub(big.quo, prod_n, big.num, square_n);
        if (excess_n == 0) return 0.0;
        uint64_t want = 58 + vec_big_bits(big.den, prod_n) - vec_big_bits(big.quo, excess_n);
        prec = want < COS_P_MAX ? (uint32_t)want : COS_P_MAX;
    }
    uint32_t rest = vec_big_shl(big.num, square_n, 2ull * prec, big.quo);
    uint32_t quot_n = vec_big_divmod(big.quo, &rest, big.den, prod_n, big.tmp);
    uint32_t root_n = vec_big_isqrt(big.tmp, quot_n, big.root);
    uint32_t nsq = vec_big_mul(big.root, root_n, big.root, root_n, big.num);
    bool exact = rest == 0 && vec_big_cmp(big.num, nsq, big.tmp, quot_n) == 0;
    if (cls == CLASS_FAR)
        return round_scaled(((unsigned __int128)1 << 64) + vec_big_to_u128(big.root, root_n), prec, !exact);
    // floor(d * 2^p) = 2^p - ceil(D * 2^p / sqrt(P))
    uint32_t one = 1;
    if (!exact) root_n = vec_big_add(big.root, root_n, &one, 1);
    memset(big.num, 0, sizeof *big.num * (prec / 32 + 1));
    big.num[prec / 32] = 1u << (prec % 32);
    uint32_t fixed_n = vec_big_sub(big.num, prec / 32 + 1, big.root, root_n);
    return round_scaled(vec_big_to_u128(big.num, fixed_n), prec, !exact);
}

double vec_key_round(const struct vec_query *query, const struct vec_key *key)
{
    CN_ASSERT(query->metric == key->metric);
    if (key->metric == VEC_COSINE) return cosine_round(query, key);
    return val_xacc72_round((const struct val_xacc72 *)(const void *)key->acc);
}
