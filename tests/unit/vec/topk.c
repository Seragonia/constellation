/* Exact top k: the bounded heap of exact keys, the heap of rounded keys and the sorter give one order, ties of rounded
 * distance ordered exactly; past the bounded heap the boundary group is kept whole. */
#include <math.h>
#include <string.h>

#include "tmp_test.h"
#include "vec.h"
#include "vec_internal.h"

enum : uint32_t { ROWS_MAX = 20000, BODY = 5 + 16 };

static struct tmp_test topk_test;
static _Atomic(uint32_t) cancel_word;
static uint8_t bodies[ROWS_MAX + 1][BODY];
static uint64_t out_owner[ROWS_MAX + 1];
static double out_dist[ROWS_MAX + 1];

static bool bits_equal(double a, double b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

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

/* Adds owners 1..n in a scrambled order and reads the result. Returns UINT32_MAX on a failure. */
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
 * 9,000 rows at distinct distances past it, so k = 9,000 overflows the heap's 2 slabs; k = 10 takes the bounded heap.
 */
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
    CN_CHECK(from_heap == 10);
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

/* Five rows with distinct distances below 1, then 1,000 rows that round to 1.0 and whose exact order is owner
 * descending. */
static void boundary_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { TIES = 1000, N = 5 + TIES };
    for (uint64_t owner = 1; owner <= 5; owner++) set_row(owner, 1, (double)(owner - 1) / 10);
    for (uint64_t owner = 6; owner <= N; owner++) set_row(owner, ldexp((double)owner, -80), 1);
    const uint64_t limits[] = {10, 100000};
    for (uint32_t li = 0; li < 2; li++) {
        const uint32_t got = top(VEC_COSINE, 1, 0, N, limits[li]);
        CN_CHECK(got == (li == 0 ? 10 : N));
        for (uint32_t row = 0; row < got; row++) CN_CHECK(out_owner[row] == (row < 5 ? row + 1 : N - (row - 5)));
        for (uint32_t row = 5; row < got; row++) CN_CHECK(out_dist[row] == 1.0);
    }
}

/* 20,000 rows over 977 points: every row comes back, by distance and then by owner. */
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

/* Rows of exact ties, huge and tiny coordinates, none zero for cosine, in every metric: the floor of each row is at
 * most its distance, and the bounded heap, which skips rows by their floor, returns the sorter's first ten. */
static void floor_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { N = 3000, K = 10 };
    static const double scale[] = {1, 1e150, 1e-160, 0x1p-1060};
    uint64_t rng = 11;
    for (uint64_t owner = 1; owner <= N; owner++) {
        rng = rng * 6364136223846793005ull + 1442695040888963407ull;
        const double sc = scale[(rng >> 20) % 4];
        set_row(owner, sc * (double)((int)(rng >> 33) % 7 - 3), sc * (double)((int)(rng >> 45) % 2 * 2 - 1));
    }
    static uint64_t heap_owner[K];
    static double heap_dist[K];
    for (uint8_t metric = VEC_L2SQ; metric <= VEC_L1; metric++) {
        for (uint32_t qi = 0; qi < 4; qi++) {
            const double qx = qi == 0 ? 1 : qi == 1 ? 3e150 : qi == 2 ? -2e-160 : 0x1p-1060;
            const double qy = qi == 3 ? -0x1p-1060 : 1;
            CN_CHECK(top(metric, qx, qy, N, K) == K);
            memcpy(heap_owner, out_owner, sizeof heap_owner);
            memcpy(heap_dist, out_dist, sizeof heap_dist);
            CN_CHECK(top(metric, qx, qy, N, ROWS_MAX) == N);
            for (uint32_t row = 0; row < K; row++)
                CN_CHECK(heap_owner[row] == out_owner[row] && bits_equal(heap_dist[row], out_dist[row]));
            static uint8_t qbody[BODY];
            static struct vec_query query;
            set_row(0, qx, qy);
            memcpy(qbody, bodies[0], BODY);
            const val_ref qval = {.tag = FMT_TAG_VECTOR, .u.s = {qbody, BODY}};
            CN_CHECK(vec_query_open(&query, &qval, metric, nullptr) == CN_OK);
            for (uint32_t row = 0; row < N; row++) {
                const val_ref value = row_of(out_owner[row]);
                double floor = 0;
                CN_CHECK(vec_distance_floor(&query, &value, &topk_test.ctx, &floor) == CN_OK);
                CN_CHECK(!(floor > out_dist[row]));
            }
        }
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
    mem_runtime *runtime = topk_test.ctx.runtime;
    // Entries that filled the sorter, then ones the heap still holds.
    for (uint32_t n = N; n != 0; n = n == N ? 500 : 0) {
        set_row(n + 1, -1, 0);
        mem_account stage, rest;
        CN_CHECK(mem_account_open(runtime, 7, 7, &stage) == CN_OK);
        CN_CHECK(mem_account_open(runtime, 1, UINT32_MAX, &rest) == CN_OK);
        topk_test.ctx.account = stage;
        uint32_t got = top(VEC_COSINE, 1, 0, n + 1, n + 1);
        topk_test.ctx.account = topk_test.account;
        mem_account_close(runtime, rest);
        mem_account_close(runtime, stage);
        CN_CHECK(got == n + 1 && out_owner[n] == n + 1 && out_dist[n] == 2.0);
        for (uint32_t i = 0; i < n; i++) CN_CHECK(out_owner[i] == n - i && out_dist[i] == 1.0);
    }
}

/* Top 1 and top 3 over 20,000 rows at squared L2 distance 1.0 once rounded: owner 1 is exactly farther than the rest,
 * owners 2 to N - 1 are identical and owner N is exactly 1. The bounded heap takes no temp space and reads no row
 * again. */
static uint32_t fetches;

static cn_status counted_fetch(void *, uint64_t owner, const uint8_t *, val_ref *row)
{
    fetches++;
    *row = row_of(owner);
    return CN_OK;
}

static void top_one_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { N = ROWS_MAX };
    static uint8_t qbody[BODY];
    static struct vec_query query;
    set_row(1, 1, ldexp(3, -70));
    for (uint64_t owner = 2; owner < N; owner++) set_row(owner, 1, ldexp(1, -70));
    set_row(N, 1, 0);
    set_row(0, 0, 0);
    memcpy(qbody, bodies[0], BODY);
    const val_ref qval = {.tag = FMT_TAG_VECTOR, .u.s = {qbody, BODY}};
    CN_CHECK(vec_query_open(&query, &qval, VEC_L2SQ, nullptr) == CN_OK);
    const uint64_t limits[] = {1, 3};
    const uint64_t want[] = {N, 2, 3};
    for (uint32_t li = 0; li < 2; li++) {
        struct vec_topk topk;
        fetches = 0;
        cn_status status = vec_topk_open(&topk, &topk_test.ctx, &query, limits[li], 0, counted_fetch, nullptr);
        for (uint64_t owner = 1; owner <= N && status == CN_OK; owner++) {
            const val_ref row = row_of(owner);
            status = vec_topk_add(&topk, owner, &row, nullptr);
        }
        uint32_t got = 0;
        for (; status == CN_OK; got++) {
            const uint8_t *payload = nullptr;
            status = vec_topk_next(&topk, &out_owner[got], &out_dist[got], &payload);
            if (status == CN_OK) CN_CHECK(got < limits[li] && out_owner[got] == want[got] && out_dist[got] == 1.0);
        }
        vec_topk_close(&topk);
        CN_CHECK(status == CN_EOF && got == limits[li] + 1 && fetches == 0);
    }
    CN_CHECK(tmp_test_stats(&topk_test).extents_peak == 0);
}

CN_TEST(u_vec_top_one)
{
    run(top_one_body, failed);
}

CN_TEST(u_vec_tie_stage)
{
    run(tie_stage, failed);
}

CN_TEST(u_vec_floor_skip)
{
    run(floor_body, failed);
}

CN_TEST(u_vec_k_large)
{
    run(large_body, failed);
}
