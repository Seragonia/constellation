/* Exact top k: the heap and the sorter give one order, ties of rounded distance ordered exactly, the boundary group
 * kept whole. */
#include <math.h>
#include <string.h>

#include "tmp_test.h"
#include "vec.h"

enum : uint32_t { ROWS_MAX = 20000, BODY = 5 + 16 };

static struct tmp_test topk_test;
static _Atomic(uint32_t) cancel_word;
static uint8_t bodies[ROWS_MAX + 1][BODY];
static uint64_t out_owner[ROWS_MAX + 1];
static double out_dist[ROWS_MAX + 1];

static val_ref row_of(uint64_t owner)
{
    return (val_ref){.tag = FMT_TAG_VECTOR, .u.s = {bodies[owner], BODY}};
}

static void set_row(uint64_t owner, double xval, double yval)
{
    base_wcursor cur = {bodies[owner], bodies[owner] + BODY};
    uint64_t xbits = 0, ybits = 0;
    memcpy(&xbits, &xval, sizeof xbits);
    memcpy(&ybits, &yval, sizeof ybits);
    CN_ASSERT(base_wr_u8(&cur, VEC_F64) && base_wr_u32le(&cur, 2) && base_wr_u64le(&cur, xbits) &&
              base_wr_u64le(&cur, ybits));
}

static cn_status fetch(void *, uint64_t owner, const uint8_t *, val_ref *row)
{
    *row = row_of(owner);
    return CN_OK;
}

/* Adds owners 1..n in a scrambled order and reads the result; UINT32_MAX on a failure. */
static uint32_t top(uint8_t metric, double qxv, double qyv, uint32_t n, uint64_t limit)
{
    static uint8_t qbody[BODY];
    static struct vec_query query;
    set_row(0, qxv, qyv);
    memcpy(qbody, bodies[0], BODY);
    const val_ref qval = {.tag = FMT_TAG_VECTOR, .u.s = {qbody, BODY}};
    if (vec_query_open(&query, &qval, metric, nullptr) != CN_OK) return UINT32_MAX;
    struct vec_topk topk;
    cn_status status = vec_topk_open(&topk, &topk_test.ctx, &query, limit, 0, fetch, nullptr);
    for (uint32_t i = 0; i < n && status == CN_OK; i++) {
        const uint64_t owner = (uint64_t)i * 7919 % n + 1;
        const val_ref row = row_of(owner);
        status = vec_topk_add(&topk, owner, &row, nullptr);
    }
    uint32_t got = 0;
    while (status == CN_OK && got <= ROWS_MAX) {
        const uint8_t *payload = nullptr;
        status = vec_topk_next(&topk, &out_owner[got], &out_dist[got], &payload);
        if (status == CN_OK) got++;
    }
    vec_topk_close(&topk);
    return status == CN_EOF ? got : UINT32_MAX;
}

/* Three rows at cosine distance 0, a tie group at distance 1.0 whose exact order is owner 3 + i for i descending, then
 * 9,000 rows at distinct distances past it, so k = 9,000 overflows the heap's 2 slabs. */
static void equal_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { TIES = 5000, FAR_ROWS = 9000, N = 3 + TIES + FAR_ROWS };
    for (uint64_t owner = 1; owner <= 3; owner++) set_row(owner, (double)owner, 0);
    for (uint32_t i = 1; i <= TIES; i++) set_row(3 + i, ldexp(i, -80), 1);
    // Distance 1 + j / sqrt(j^2 + 1) grows with j.
    for (uint32_t j = 1; j <= FAR_ROWS; j++) set_row(3 + TIES + j, -(double)j, 1);
    static uint64_t heap_owner[N];
    const struct tmp_stats start = tmp_test_stats(&topk_test);
    const uint32_t from_heap = top(VEC_COSINE, 1, 0, N, 10);
    CN_CHECK(from_heap == 3 + TIES);
    memcpy(heap_owner, out_owner, sizeof heap_owner);
    const uint32_t from_sorter = top(VEC_COSINE, 1, 0, N, FAR_ROWS);
    CN_CHECK(from_sorter == FAR_ROWS);
    for (uint32_t row = 0; row < from_sorter; row++) {
        const uint64_t want = row < 3 ? row + 1 : row < 3 + TIES ? 3 + TIES - (row - 3) : row + 1;
        CN_CHECK(out_owner[row] == want);
        CN_CHECK(row >= from_heap || heap_owner[row] == want);
        CN_CHECK(row < 3 + TIES ? out_dist[row] == (row < 3 ? 0.0 : 1.0) : out_dist[row] > out_dist[row - 1]);
    }
    CN_CHECK(tmp_test_stats(&topk_test).extents_used == start.extents_used);
}

/* Five rows with distinct distances below 1, then 1,000 rows rounding to 1.0 whose exact order is owner descending. */
// cppcheck-suppress constParameterCallback ; the unit test body signature
static void boundary_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { TIES = 1000, N = 5 + TIES };
    for (uint64_t owner = 1; owner <= 5; owner++) set_row(owner, 1, (double)(owner - 1) / 10);
    for (uint64_t owner = 6; owner <= N; owner++) set_row(owner, ldexp((double)owner, -80), 1);
    const uint64_t limits[] = {10, 100000};
    for (uint32_t li = 0; li < 2; li++) {
        CN_CHECK(top(VEC_COSINE, 1, 0, N, limits[li]) == N);
        for (uint32_t row = 0; row < N; row++) CN_CHECK(out_owner[row] == (row < 5 ? row + 1 : N - (row - 5)));
        for (uint32_t row = 5; row < N; row++) CN_CHECK(out_dist[row] == 1.0);
    }
}

/* 20,000 rows over 977 points: every row comes back, by distance then owner. */
// cppcheck-suppress constParameterCallback ; the unit test body signature
static void large_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { N = 20000 };
    for (uint64_t owner = 1; owner <= N; owner++) set_row(owner, (double)(owner % 977), 0);
    CN_CHECK(top(VEC_L2SQ, 300, 0, N, 100000) == N);
    for (uint32_t row = 0; row < N; row++) {
        const double coord = (double)(out_owner[row] % 977);
        CN_CHECK(out_dist[row] == (coord - 300) * (coord - 300));
        CN_CHECK(row == 0 || out_dist[row - 1] < out_dist[row] ||
                 (out_dist[row - 1] == out_dist[row] && out_owner[row - 1] < out_owner[row]));
    }
}

static void run(void (*body)(void *, uint32_t, int *), int *failed)
{
    CN_CHECK(tmp_test_start(&topk_test, 1, 0) == CN_OK);
    topk_test.ctx.runtime = topk_test.base.runtime;
    topk_test.ctx.cancel = &cancel_word;
    CN_CHECK(buf_test_run(&topk_test.base, 1, body, nullptr));
    tmp_test_stop(&topk_test);
}

CN_TEST(u_vec_heap_sorter_equal)
{
    run(equal_body, failed);
}

CN_TEST(u_vec_boundary_ties)
{
    run(boundary_body, failed);
}

static void tie_stage(void *, uint32_t, int *failed)
{
    enum { N = 9000 };
    for (uint32_t i = 1; i <= N; i++) set_row(i, ldexp((double)i, -80), 1);
    set_row(N + 1, -1, 0);
    mem_runtime *runtime = topk_test.ctx.runtime;
    mem_account stage, rest;
    CN_CHECK(mem_account_open(runtime, 8, 8, &stage) == CN_OK);
    CN_CHECK(mem_account_open(runtime, 1, UINT32_MAX, &rest) == CN_OK);
    topk_test.ctx.account = stage;
    uint32_t got = top(VEC_COSINE, 1, 0, N + 1, N + 1);
    topk_test.ctx.account = topk_test.account;
    mem_account_close(runtime, rest);
    mem_account_close(runtime, stage);
    CN_CHECK(got == N + 1 && out_owner[N] == N + 1 && out_dist[N] == 2.0);
    for (uint32_t i = 0; i < N; i++) CN_CHECK(out_owner[i] == N - i && out_dist[i] == 1.0);
}

CN_TEST(u_vec_tie_stage)
{
    run(tie_stage, failed);
}

CN_TEST(u_vec_k_large)
{
    run(large_body, failed);
}
