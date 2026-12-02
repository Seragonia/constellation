/* Four worker tasks at once on one temp space: each sorts its own records, fills its own array and priority queue, and
 * checks its own results. The space balances after all of them. */
#include "pc.h"
#include "sort_test.h"

enum : uint32_t { CONC_TASKS = 4, CONC_RECS = 6000, CONC_ELEMS = 3000 };

static void concurrent_body(void *arg, uint32_t index, int *failed)
{
    struct sort_test *test = arg;
    static const struct sort_shape shape = {
        .prefix_len = 6, .alphabet = 4, .long_keys = false, .payload_max = 8, .seed = 0};
    struct sort_shape mine = shape;
    mine.seed = 100 + index;
    struct sorter stk = {0};
    struct sort_spec spec = sort_test_spec(4, 6);
    CN_CHECK(sort_open(&stk, &test->base.ctx, &spec) == CN_OK);
    uint64_t rng = mine.seed;
    struct sort_rec rec;
    for (uint32_t i = 0; i < CONC_RECS; i++) {
        sort_test_make(&mine, &rng, i, &rec);
        CN_CHECK(sort_test_feed(&stk, &rec) == CN_OK);
    }
    CN_CHECK(sort_test_finish(&stk) == CN_OK);
    uint64_t count = 0;
    uint8_t prev[SORT_TEST_PAYLOAD_MAX] = {0};
    uint32_t prev_len = 0;
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        cn_status status = sort_next(&stk, &key, &payload);
        if (status == CN_EOF) break;
        CN_CHECK(status == CN_OK);
        uint32_t common = prev_len < key.len ? prev_len : (uint32_t)key.len;
        CN_CHECK(count == 0 || memcmp(prev, key.ptr, common) < 0 ||
                 (memcmp(prev, key.ptr, common) == 0 && prev_len <= key.len));
        memcpy(prev, key.ptr, key.len);
        prev_len = (uint32_t)key.len;
        count++;
    }
    sort_close(&stk);
    CN_CHECK(count == CONC_RECS);

    struct pc_array arr = {0};
    CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, 0) == CN_OK);
    for (uint64_t i = 0; i < CONC_ELEMS; i++) {
        uint64_t val = i * 2654435761ull + index;
        CN_CHECK(pc_array_set(&arr, i * 37, &val) == CN_OK);
    }
    for (uint64_t i = 0; i < CONC_ELEMS; i++) {
        uint64_t got = 0;
        CN_CHECK(pc_array_get(&arr, i * 37, &got) == CN_OK && got == i * 2654435761ull + index);
    }
    pc_array_close(&arr);

    struct pc_pq que = {0};
    CN_CHECK(pc_pq_open(&que, &test->base.ctx, 8, 4) == CN_OK);
    uint64_t prev_v = 0, qrng = 7 + index;
    for (uint32_t i = 0; i < CONC_ELEMS; i++) {
        uint64_t val = tmp_test_next(&qrng);
        CN_CHECK(pc_pq_push(&que, &val) == CN_OK);
    }
    for (uint32_t i = 0; i < CONC_ELEMS; i++) {
        uint64_t got = 0;
        CN_CHECK(pc_pq_pop_min(&que, &got) == CN_OK);
        CN_CHECK(i == 0 || memcmp(&prev_v, &got, 8) <= 0);
        prev_v = got;
    }
    pc_pq_close(&que);
    (void)failed;
}

CN_TEST(u_sort_pc_concurrent)
{
    static struct sort_test test;
    CN_CHECK(tmp_test_start(&test.base, CONC_TASKS, 0) == CN_OK);
    test.base.ctx.runtime = test.base.base.runtime;
    test.base.ctx.cancel = &test.cancel;
    CN_CHECK(buf_test_run(&test.base.base, CONC_TASKS, concurrent_body, &test));
    CN_CHECK(tmp_test_balanced(&test.base, 0));
    tmp_test_stop(&test.base);
}
