/* The array at the edges of its indexes, past 2^32, and its park; the bitmap's scan; the stack and the queue. */
#include "pc_internal.h"
#include "pc_test.h"

static void pc_array_edges_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    static const uint32_t sizes[] = {1, 8, 512};
    static const uint64_t indexes[] = {0, 4095, 4096, 0xFFFFFFFFull, 0x100000000ull, 1ull << 40, 1ull << 62};
    for (uint32_t stk = 0; stk < 3; stk++) {
        struct pc_array arr = {0};
        CN_CHECK(pc_array_open(&arr, &test->base.ctx, sizes[stk], 0) == CN_OK);
        uint8_t value[PC_ELEM_MAX], got[PC_ELEM_MAX];
        for (uint32_t i = 0; i < 7; i++) {
            pc_test_value(indexes[i], sizes[stk], value);
            CN_CHECK(pc_array_set(&arr, indexes[i], value) == CN_OK);
        }
        for (uint32_t i = 0; i < 7; i++) {
            pc_test_value(indexes[i], sizes[stk], value);
            CN_CHECK(pc_array_get(&arr, indexes[i], got) == CN_OK && memcmp(got, value, sizes[stk]) == 0);
        }
        /* A hole reads as zero, and reading it makes no page. */
        CN_CHECK(pc_array_get(&arr, (1ull << 62) - 7, got) == CN_OK);
        for (uint32_t byte = 0; byte < sizes[stk]; byte++) CN_CHECK(got[byte] == 0);
        pc_array_close(&arr);
        CN_CHECK(tmp_test_balanced(&test->base, 0));
    }
    (void)failed;
}

CN_TEST(u_pc_array_edges)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_array_edges_body, &test));
    pc_test_stop(&test);
}

/* Indexes past 2^32 and at 2^63 hold their values, and the tree grows as they need it. */
static void pc_array_index_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    struct pc_array arr = {0};
    CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, 0) == CN_OK);
    uint64_t val1 = 11, val2 = 22, val3 = 33;
    CN_CHECK(pc_array_set(&arr, (1ull << 32) + 1, &val1) == CN_OK);
    CN_CHECK(pc_array_set(&arr, 1ull << 63, &val2) == CN_OK);
    CN_CHECK(pc_array_set(&arr, 5, &val3) == CN_OK);
    uint64_t got = 0;
    CN_CHECK(pc_array_get(&arr, (1ull << 32) + 1, &got) == CN_OK && got == val1);
    CN_CHECK(pc_array_get(&arr, 1ull << 63, &got) == CN_OK && got == val2);
    CN_CHECK(pc_array_get(&arr, 5, &got) == CN_OK && got == val3);
    pc_array_close(&arr);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_pc_index_past_2_32)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_array_index_body, &test));
    pc_test_stop(&test);
}

/* Bits across leaf boundaries and at 2^40: the scan finds each set bit in order, and skips the absent ranges. */
static void pc_bitmap_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    struct pc_array arr = {0};
    CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, 0) == CN_OK);
    static const uint64_t bits[] = {0, 63, 64, 4095, 4096, 1ull << 20, 1ull << 40};
    for (uint32_t i = 0; i < 7; i++) CN_CHECK(pc_bitmap_set(&arr, bits[i]) == CN_OK);
    bool flag = false;
    CN_CHECK(pc_bitmap_test(&arr, 64, &flag) == CN_OK && flag);
    CN_CHECK(pc_bitmap_test(&arr, 65, &flag) == CN_OK && !flag);
    CN_CHECK(pc_bitmap_clear(&arr, 4096) == CN_OK);
    CN_CHECK(pc_bitmap_test(&arr, 4096, &flag) == CN_OK && !flag);
    uint64_t from = 0, bit = 0;
    static const uint64_t want[] = {0, 63, 64, 4095, 1ull << 20, 1ull << 40};
    for (uint32_t i = 0; i < 6; i++) {
        CN_CHECK(pc_bitmap_next_set(&arr, from, &bit) == CN_OK && bit == want[i]);
        from = bit + 1;
    }
    CN_CHECK(pc_bitmap_next_set(&arr, from, &bit) == CN_EOF);
    pc_array_close(&arr);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_pc_bitmap_next)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_bitmap_body, &test));
    pc_test_stop(&test);
}

/* LIFO and FIFO order over many elements that cross leaf boundaries, and empty results. */
static void pc_stack_queue_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    struct pc_stack status = {0};
    struct pc_queue que = {0};
    CN_CHECK(pc_stack_open(&status, &test->base.ctx, 16) == CN_OK);
    CN_CHECK(pc_queue_open(&que, &test->base.ctx, 16) == CN_OK);
    uint8_t value[16], got[16];
    CN_CHECK(pc_stack_pop(&status, got) == CN_EOF && pc_queue_pop(&que, got) == CN_EOF);
    for (uint64_t i = 0; i < 1500; i++) {
        pc_test_value(i, 16, value);
        CN_CHECK(pc_stack_push(&status, value) == CN_OK);
        CN_CHECK(pc_queue_push(&que, value) == CN_OK);
    }
    for (uint64_t i = 1500; i-- > 0;) {
        pc_test_value(i, 16, value);
        CN_CHECK(pc_stack_pop(&status, got) == CN_OK && memcmp(got, value, 16) == 0);
    }
    CN_CHECK(pc_stack_pop(&status, got) == CN_EOF);
    for (uint64_t i = 0; i < 1500; i++) {
        pc_test_value(i, 16, value);
        CN_CHECK(pc_queue_pop(&que, got) == CN_OK && memcmp(got, value, 16) == 0);
    }
    CN_CHECK(pc_queue_pop(&que, got) == CN_EOF);
    pc_stack_close(&status);
    pc_queue_close(&que);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_pc_stack_queue)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_stack_queue_body, &test));
    pc_test_stop(&test);
}

/* The queue pops in memcmp order across runs: many more elements than its heap holds. */
static void pc_pq_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    static const uint32_t slabs_list[] = {4, 6};
    for (uint32_t grant = 0; grant < 2; grant++) {
        struct pc_pq que = {0};
        CN_CHECK(pc_pq_open(&que, &test->base.ctx, 24, slabs_list[grant]) == CN_OK);
        uint64_t rng = 99 + grant;
        uint8_t value[24], prev[24] = {0}, got[24];
        const uint32_t n = 4000;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t val = tmp_test_next(&rng);
            memset(value, 0, sizeof(value));
            memcpy(value, &val, 8);
            CN_CHECK(pc_pq_push(&que, value) == CN_OK);
        }
        for (uint32_t i = 0; i < n; i++) {
            CN_CHECK(pc_pq_pop_min(&que, got) == CN_OK);
            CN_CHECK(i == 0 || memcmp(prev, got, 24) <= 0);
            memcpy(prev, got, 24);
        }
        CN_CHECK(pc_pq_pop_min(&que, got) == CN_EOF);
        pc_pq_close(&que);
        CN_CHECK(tmp_test_balanced(&test->base, 0));
    }
    (void)failed;
}

CN_TEST(u_pc_pq_order)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_pq_body, &test));
    pc_test_stop(&test);
}

/* In-grant elements survive a park into pages and an unpark back into slabs. */
static void pc_park_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    struct pc_array arr = {0};
    CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, 1000) == CN_OK);
    for (uint64_t i = 0; i < 1000; i += 7) {
        uint64_t val = i * 3 + 1;
        CN_CHECK(pc_array_set(&arr, i, &val) == CN_OK);
    }
    CN_CHECK(pc_array_park(&arr) == CN_OK);
    CN_CHECK(pc_array_park(&arr) == CN_OK);
    for (uint64_t i = 0; i < 1000; i++) {
        uint64_t got = 99;
        CN_CHECK(pc_array_get(&arr, i, &got) == CN_OK);
        CN_CHECK(got == (i % 7 == 0 ? i * 3 + 1 : 0));
    }
    CN_CHECK(pc_array_unpark(&arr, 4) == CN_OK);
    for (uint64_t i = 0; i < 1000; i++) {
        uint64_t got = 99;
        CN_CHECK(pc_array_get(&arr, i, &got) == CN_OK);
        CN_CHECK(got == (i % 7 == 0 ? i * 3 + 1 : 0));
    }
    pc_array_close(&arr);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_pc_park)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_park_body, &test));
    pc_test_stop(&test);
}

/* A priority queue with runs parks, unparks, and pops in order; a parked one closes without an unpark. */
static void pc_pq_park_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    for (uint32_t variant = 0; variant < 2; variant++) {
        struct pc_pq que = {0};
        CN_CHECK(pc_pq_open(&que, &test->base.ctx, 24, 5) == CN_OK);
        uint64_t rng = 7 + variant;
        uint8_t value[24], prev[24] = {0}, got[24];
        const uint32_t n = 2000;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t val = tmp_test_next(&rng);
            memset(value, 0, sizeof(value));
            memcpy(value, &val, 8);
            CN_CHECK(pc_pq_push(&que, value) == CN_OK);
            if (i % 500 == 499) CN_CHECK(pc_pq_park(&que) == CN_OK && pc_pq_unpark(&que, 5) == CN_OK);
        }
        if (variant == 1) {
            CN_CHECK(pc_pq_park(&que) == CN_OK);
            pc_pq_close(&que);
            CN_CHECK(tmp_test_balanced(&test->base, 0));
            continue;
        }
        for (uint32_t i = 0; i < n; i++) {
            if (i % 301 == 300) CN_CHECK(pc_pq_park(&que) == CN_OK && pc_pq_unpark(&que, 5) == CN_OK);
            CN_CHECK(pc_pq_pop_min(&que, got) == CN_OK);
            CN_CHECK(i == 0 || memcmp(prev, got, 24) <= 0);
            memcpy(prev, got, 24);
        }
        CN_CHECK(pc_pq_pop_min(&que, got) == CN_EOF);
        pc_pq_close(&que);
        CN_CHECK(tmp_test_balanced(&test->base, 0));
    }
    (void)failed;
}

CN_TEST(u_pc_pq_park)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_pq_park_body, &test));
    pc_test_stop(&test);
}

/* A checked inner page cannot reach a leaf of another container: the inner entry of one array is pointed at the leaf of
 * another, and the read through it is refused as a page of another container. */
static void pc_stale_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    struct pc_array arr = {0}, byte = {0};
    CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, 0) == CN_OK);
    CN_CHECK(pc_array_open(&byte, &test->base.ctx, 8, 0) == CN_OK);
    uint64_t val = 5;
    CN_CHECK(pc_array_set(&arr, 0, &val) == CN_OK);
    CN_CHECK(pc_array_set(&byte, 0, &val) == CN_OK);
    CN_CHECK(pc_array_set(&byte, 4 * pc_per_leaf(8), &val) == CN_OK);
    const struct pc_arr *arr_a = (const struct pc_arr *)arr.state;
    struct pc_arr *arr_b = (struct pc_arr *)byte.state;
    CN_CHECK(arr_b->height == 1 && arr_a->height == 0);
    CN_CHECK(pc_entry_write(arr_b, arr_b->root, 0, arr_a->root + 1) == CN_OK);
    uint64_t got = 0;
    CN_CHECK(pc_array_get(&byte, 0, &got) == CN_ERR_CORRUPT_TEMP);
    pc_array_close(&arr);
    pc_array_close(&byte);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_pc_stale_leaf)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_stale_body, &test));
    pc_test_stop(&test);
}

/* The account's grant, measured as the slabs it gives before it refuses; every slab goes back. */
static uint32_t pc_grant_probe(struct pc_test *test)
{
    static mem_slab held[512];
    uint32_t n = 0;
    while (n < 512) {
        if (mem_slab_get(test->base.base.runtime, test->base.ctx.account, &held[n]) != CN_OK) break;
        n++;
    }
    for (uint32_t i = 0; i < n; i++) mem_slab_put(test->base.base.runtime, test->base.ctx.account, held[i]);
    return n;
}

/* An in-grant array that needs more slabs than the account has free: growth happens for the shortfall only, and
 * closing gives the slabs back, so the grant does not grow on later opens. */
static void pc_grant_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    static const uint64_t hint = UINT64_C(60) * 8192;
    uint64_t val = 1;
    uint32_t grant_after_first = 0;
    for (uint32_t cycle = 0; cycle < 1000; cycle++) {
        struct pc_array arr = {0};
        CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, hint) == CN_OK);
        CN_CHECK(pc_array_set(&arr, 7, &val) == CN_OK);
        pc_array_close(&arr);
        if (cycle == 0) grant_after_first = pc_grant_probe(test);
    }
    CN_CHECK(grant_after_first > 0);
    CN_CHECK(pc_grant_probe(test) == grant_after_first);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_pc_grant_cycles)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_grant_body, &test));
    pc_test_stop(&test);
}
