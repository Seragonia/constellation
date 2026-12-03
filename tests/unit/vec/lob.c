/* Vectors stored as large values give the same checks and keys as the same vectors inline. */
#include <math.h>

#include "bt.h"
#include "tmp_test.h"
#include "vec.h"

enum : uint32_t { DIMS = 3001, BODY_BYTES = 5 + 8 * DIMS };

static struct tmp_test lob_test;
static struct lob_writer writer;
static uint8_t inline_body[BODY_BYTES];

/* The body of a vector of elem whose element i is value(i). */
static uint32_t body_of(uint8_t elem, uint32_t dims, double (*value)(uint32_t), uint8_t *out)
{
    base_wcursor cur = {out, out + BODY_BYTES};
    CN_ASSERT(base_wr_u8(&cur, elem) && base_wr_u32le(&cur, dims));
    for (uint32_t i = 0; i < dims; i++) {
        float narrow = (float)value(i);
        uint32_t single = 0;
        memcpy(&single, &narrow, sizeof single);
        uint64_t wide = 0;
        double exact = value(i);
        memcpy(&wide, &exact, sizeof wide);
        CN_ASSERT(elem == VEC_F32 ? base_wr_u32le(&cur, single) : base_wr_u64le(&cur, wide));
    }
    return (uint32_t)(cur.p - out);
}

static cn_status large_of(cn_slice body, uint8_t inner_tag, val_ref *out)
{
    lob_loc loc;
    CN_TRY(lob_write_begin(&writer, &(struct lob_target){.ctx = &lob_test.ctx}, inner_tag));
    cn_status status = lob_write(&writer, body);
    if (status == CN_OK) status = lob_write_end(&writer, &loc);
    if (status != CN_OK) {
        lob_write_abort(&writer);
        return status;
    }
    *out = (val_ref){.tag = FMT_TAG_LOB_REF};
    memcpy(out->u.raw, &loc, sizeof loc);
    return CN_OK;
}

static void drop(const val_ref *value)
{
    lob_loc loc;
    memcpy(&loc, value->u.raw, sizeof loc);
    lob_drop_temp(&lob_test.ctx, &loc);
}

static double query_value(uint32_t index)
{
    return (double)(index % 7) - 3.0 + ldexp(index, -12);
}

static double row_value(uint32_t index)
{
    return (double)(index % 5) * 1.5 - ldexp(index, -10);
}

static double late_nan(uint32_t index)
{
    return index == DIMS - 2 ? NAN : 1.0;
}

static bool same_key(const struct vec_query *query, const val_ref *row, const val_ref *row_large)
{
    static struct vec_key small, large;
    return vec_key_compute(query, row, &lob_test.ctx, &small) == CN_OK &&
           vec_key_compute(query, row_large, &lob_test.ctx, &large) == CN_OK && vec_key_compare(&small, &large) == 0 &&
           vec_key_round(query, &small) == vec_key_round(query, &large);
}

static void large_body(void *, uint32_t, int *failed)
{
    static uint8_t row_body[BODY_BYTES];
    static struct vec_query query, query_large;
    struct tmp_stats start = tmp_test_stats(&lob_test);
    for (uint8_t elem = VEC_F32; elem <= VEC_F64; elem++) {
        uint32_t qlen = body_of(elem, DIMS, query_value, inline_body);
        uint32_t rlen = body_of(elem, DIMS, row_value, row_body);
        val_ref qval = {.tag = FMT_TAG_VECTOR, .u.s = {inline_body, qlen}};
        val_ref rval = {.tag = FMT_TAG_VECTOR, .u.s = {row_body, rlen}};
        val_ref qlarge, rlarge;
        CN_CHECK(large_of(qval.u.s, FMT_TAG_VECTOR, &qlarge) == CN_OK);
        CN_CHECK(large_of(rval.u.s, FMT_TAG_VECTOR, &rlarge) == CN_OK);
        CN_CHECK(vec_check(&rlarge, DIMS, VEC_L2SQ, &lob_test.ctx) == CN_OK);
        CN_CHECK(vec_check(&rlarge, DIMS - 1, VEC_L2SQ, &lob_test.ctx) == CN_ERR_ARGUMENT);
        for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric++) {
            CN_CHECK(vec_query_open(&query, &qval, metric, nullptr) == CN_OK);
            CN_CHECK(vec_query_open(&query_large, &qlarge, metric, &lob_test.ctx) == CN_OK);
            CN_CHECK(same_key(&query, &rval, &rlarge));
            CN_CHECK(same_key(&query_large, &rval, &rlarge));
        }
        drop(&qlarge);
        drop(&rlarge);
    }
    // A NaN past the first window, a large value of another type, and a body shorter than its dimension says.
    uint32_t len = body_of(VEC_F64, DIMS, late_nan, inline_body);
    val_ref bad;
    CN_CHECK(large_of((cn_slice){inline_body, len}, FMT_TAG_VECTOR, &bad) == CN_OK);
    CN_CHECK(vec_check(&bad, DIMS, VEC_L2SQ, &lob_test.ctx) == CN_ERR_ARGUMENT);
    drop(&bad);
    CN_CHECK(large_of((cn_slice){inline_body, len}, FMT_TAG_STRING, &bad) == CN_OK);
    CN_CHECK(vec_check(&bad, DIMS, VEC_L2SQ, &lob_test.ctx) == CN_ERR_TYPE);
    drop(&bad);
    CN_CHECK(large_of((cn_slice){inline_body, len - 8}, FMT_TAG_VECTOR, &bad) == CN_OK);
    CN_CHECK(vec_check(&bad, DIMS, VEC_L2SQ, &lob_test.ctx) == CN_ERR_CORRUPT_PAGE);
    drop(&bad);
    CN_CHECK(tmp_test_stats(&lob_test).extents_used == start.extents_used);
}

CN_TEST(u_vec_large_vector)
{
    CN_CHECK(tmp_test_start(&lob_test, 1, 0) == CN_OK);
    lob_test.ctx.runtime = lob_test.base.runtime;
    CN_CHECK(buf_test_run(&lob_test.base, 1, large_body, nullptr));
    tmp_test_stop(&lob_test);
}
