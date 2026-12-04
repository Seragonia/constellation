/* The array at the edges of its indexes, past 2^32, and its park; the bitmap's scan; the stack and the queue. */
#include "pc_internal.h"
#include "pc_test.h"

enum : uint32_t { RUN_BYTES = 1u << 16 };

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
    CN_CHECK(pc_array_size(&arr) == 0);
    uint64_t val1 = 11, val2 = 22, val3 = 33;
    CN_CHECK(pc_array_set(&arr, (1ull << 32) + 1, &val1) == CN_OK);
    CN_CHECK(pc_array_size(&arr) == (1ull << 32) + 2);
    CN_CHECK(pc_array_set(&arr, 1ull << 63, &val2) == CN_OK);
    CN_CHECK(pc_array_set(&arr, 5, &val3) == CN_OK);
    CN_CHECK(pc_array_size(&arr) == (1ull << 63) + 1);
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

/* Runs across leaves, holes, slabs and the end of the grant read what the per-element calls read, and a paged run
 * fixes each of its leaves once. */
static void pc_runs_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    static const uint32_t sizes[] = {1, 8, 24, 512};
    static uint8_t run[RUN_BYTES], back[8 * PC_ELEM_MAX];
    uint8_t value[PC_ELEM_MAX], got[PC_ELEM_MAX];
    for (uint32_t size = 0; size < 4; size++) {
        uint32_t elem = sizes[size];
        uint64_t per = pc_per_leaf(elem);
        uint64_t span = 2 * per + per / 2 + 3;
        for (uint32_t grant = 0; grant < 2; grant++) {
            struct pc_array arr = {0};
            uint64_t hint = grant != 0 ? span + MEM_SLAB_BYTES / elem : 0;
            CN_CHECK(pc_array_open(&arr, &test->base.ctx, elem, hint) == CN_OK);
            const struct pc_arr *state = (const struct pc_arr *)arr.state;
            CN_CHECK(state->in_grant == grant);
            for (uint64_t i = 0; i < span; i += 3) {
                pc_test_value(i, elem, value);
                CN_CHECK(pc_array_set(&arr, i, value) == CN_OK);
            }
            CN_CHECK(pc_array_read_run(&arr, 0, 0, run) == CN_OK && pc_array_write_run(&arr, span, 0, run) == CN_OK);
            CN_CHECK(pc_array_size(&arr) == span - (span - 1) % 3);
            /* Two whole leaves, then a run from offset 1 past the size, where holes and an absent leaf read as zero. */
            struct buf_stats before, after;
            buf_stats_read(test->base.base.pool, &before);
            CN_CHECK(pc_array_read_run(&arr, 0, 2 * per, run) == CN_OK);
            buf_stats_read(test->base.base.pool, &after);
            uint64_t fixes = after.hits + after.misses - before.hits - before.misses;
            CN_CHECK(fixes == (grant != 0 ? 0 : 2 * (state->height + 1)));
            uint64_t len = span + per;
            CN_CHECK(len * elem <= RUN_BYTES);
            CN_CHECK(pc_array_read_run(&arr, 1, len, run) == CN_OK);
            for (uint64_t i = 0; i < len; i++) {
                CN_CHECK(pc_array_get(&arr, i + 1, got) == CN_OK && memcmp(got, run + i * elem, elem) == 0);
                pc_test_value(i + 1, elem, value);
                CN_CHECK(((i + 1) % 3 == 0 && i + 1 < span) == (memcmp(got, value, elem) == 0));
            }
            if (grant != 0) {
                /* Across the boundary of the two slabs, and past the grant's end, which reads as zero. */
                uint64_t edge = state->per_slab - 3, end = (uint64_t)state->per_slab * state->n_slabs;
                for (uint64_t i = 0; i < 6; i++) pc_test_value(edge + i + 11, elem, run + i * elem);
                CN_CHECK(pc_array_write_run(&arr, edge, 6, run) == CN_OK && state->in_grant == 1);
                CN_CHECK(pc_array_size(&arr) == edge + 6);
                CN_CHECK(pc_array_read_run(&arr, edge - 1, 8, back) == CN_OK);
                CN_CHECK(memcmp(back + elem, run, 6 * (size_t)elem) == 0);
                CN_CHECK(pc_array_get(&arr, edge - 1, got) == CN_OK && memcmp(got, back, elem) == 0);
                CN_CHECK(pc_array_get(&arr, edge + 6, got) == CN_OK &&
                         memcmp(got, back + (7 * (size_t)elem), elem) == 0);
                memset(back, 0xFF, sizeof(back));
                CN_CHECK(pc_array_read_run(&arr, end - 2, 4, back) == CN_OK && back[0] == 0);
                for (uint32_t byte = 0; byte < 2 * elem; byte++) CN_CHECK(back[(2 * (size_t)elem) + byte] == 0);
            }
            /* A write across a leaf boundary; in a grant it also crosses the grant's end, which moves it to pages. */
            uint64_t first = grant != 0 ? (uint64_t)state->per_slab * state->n_slabs - 2 : per - 3;
            for (uint64_t i = 0; i < per + 6; i++) pc_test_value(first + i + 7, elem, run + i * elem);
            CN_CHECK(pc_array_write_run(&arr, first, per + 6, run) == CN_OK);
            CN_CHECK(state->in_grant == 0);
            CN_CHECK(pc_array_size(&arr) == (first + per + 6 > span ? first + per + 6 : span - (span - 1) % 3));
            for (uint64_t i = 0; i < per + 6; i++) {
                pc_test_value(first + i + 7, elem, value);
                CN_CHECK(pc_array_get(&arr, first + i, got) == CN_OK && memcmp(got, value, elem) == 0);
            }
            for (uint64_t i = 0; i < first; i++) {
                pc_test_value(i, elem, value);
                CN_CHECK(pc_array_get(&arr, i, got) == CN_OK);
                CN_CHECK((i % 3 == 0 && i < span) == (memcmp(got, value, elem) == 0));
            }
            /* Past the tree's capacity, at an index whose digits would name leaf 0, everything reads as zero. */
            uint64_t beyond = pc_capacity(state->height, elem) * 64;
            memset(back, 0xFF, sizeof(back));
            CN_CHECK(state->height == 1 && pc_array_read_run(&arr, beyond, 2, back) == CN_OK);
            for (uint32_t byte = 0; byte < 2 * elem; byte++) CN_CHECK(back[byte] == 0);
            /* A run across a leaf boundary near 2^62, on a tree grown for it. */
            uint64_t high = (1ull << 62) / per * per - 3;
            for (uint64_t i = 0; i < 6; i++) pc_test_value(high + i, elem, run + i * elem);
            CN_CHECK(pc_array_write_run(&arr, high, 6, run) == CN_OK);
            CN_CHECK(pc_array_read_run(&arr, high - 1, 8, back) == CN_OK);
            for (uint64_t i = 0; i < 8; i++) {
                if (i == 0 || i == 7) {
                    for (uint32_t byte = 0; byte < elem; byte++) CN_CHECK(back[(i * elem) + byte] == 0);
                } else {
                    CN_CHECK(memcmp(back + (i * elem), run + ((i - 1) * elem), elem) == 0);
                }
            }
            pc_array_close(&arr);
            CN_CHECK(tmp_test_balanced(&test->base, 0));
        }
    }
    (void)failed;
}

CN_TEST(u_pc_array_runs)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_runs_body, &test));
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
    // The last set index is 994, in the grant and after a park.
    CN_CHECK(pc_array_size(&arr) == 995);
    CN_CHECK(pc_array_park(&arr) == CN_OK);
    CN_CHECK(pc_array_park(&arr) == CN_OK);
    CN_CHECK(pc_array_size(&arr) == 995);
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

/* A growing array: in memory on the slabs the grant grew by, with no temp page, and the grant as before once closed. */
static void pc_grows_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    enum : uint64_t { N = 200000 };
    uint32_t grant = pc_grant_probe(test);
    for (uint32_t cycle = 0; cycle < 3; cycle++) {
        struct pc_array arr = {0};
        uint64_t val = 0;
        CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, PC_HINT_GROW) == CN_OK);
        CN_CHECK(pc_grant_probe(test) == grant);
        for (uint64_t i = 0; i < N; i += 2) {
            val = i * 7 + 1;
            CN_CHECK(pc_array_set(&arr, i, &val) == CN_OK);
        }
        CN_CHECK(pc_array_size(&arr) == N - 1 && tmp_test_balanced(&test->base, 0));
        for (uint64_t i = 0; i < N + 10; i++) {
            CN_CHECK(pc_array_get(&arr, i, &val) == CN_OK);
            CN_CHECK(val == (i < N && i % 2 == 0 ? i * 7 + 1 : 0));
        }
        pc_array_close(&arr);
        CN_CHECK(pc_grant_probe(test) == grant);
    }
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

/* A growing array filled by runs grows like one filled by single elements. */
static void pc_grows_run_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    enum : uint64_t { N = 200000, RUN = 100 };
    uint32_t grant = pc_grant_probe(test);
    struct pc_array arr = {0};
    uint64_t run[RUN];
    CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, PC_HINT_GROW) == CN_OK);
    for (uint64_t first = 0; first < N; first += RUN) {
        for (uint64_t i = 0; i < RUN; i++) run[i] = (first + i) * 7 + 1;
        CN_CHECK(pc_array_write_run(&arr, first, RUN, run) == CN_OK);
    }
    CN_CHECK(pc_array_size(&arr) == N && tmp_test_balanced(&test->base, 0));
    for (uint64_t first = 0; first < N; first += RUN) {
        CN_CHECK(pc_array_read_run(&arr, first, RUN, run) == CN_OK);
        for (uint64_t i = 0; i < RUN; i++) CN_CHECK(run[i] == (first + i) * 7 + 1);
    }
    pc_array_close(&arr);
    CN_CHECK(pc_grant_probe(test) == grant && tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_pc_array_grows_run)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_grows_run_body, &test));
    pc_test_stop(&test);
}

CN_TEST(u_pc_array_grows)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_grows_body, &test));
    pc_test_stop(&test);
}

/* A peek is the bytes read_run returns: its runs stop at their slab's end and cover the array, and an unwritten element
 * inside the grant peeks as zeros. Past the grant, and on a paged array, it peeks as nullptr with no elements. */
static void pc_peek_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    static const uint32_t sizes[] = {8, 24};
    static uint8_t want[MEM_SLAB_BYTES];
    for (uint32_t size = 0; size < 2; size++) {
        uint32_t elem = sizes[size];
        uint64_t per = MEM_SLAB_BYTES / elem;
        uint64_t total = 3 * per + 5;
        for (uint32_t grows = 0; grows < 2; grows++) {
            struct pc_array arr = {0};
            CN_CHECK(pc_array_open(&arr, &test->base.ctx, elem, grows != 0 ? PC_HINT_GROW : total) == CN_OK);
            const struct pc_arr *state = (const struct pc_arr *)arr.state;
            uint8_t value[PC_ELEM_MAX];
            for (uint64_t i = 1; i < total; i += 5) {
                pc_test_value(i, elem, value);
                CN_CHECK(pc_array_set(&arr, i, value) == CN_OK);
            }
            CN_CHECK(state->in_grant == 1 && state->n_slabs == 4);
            /* Every run from 0 to the end, each cut at its slab's end, and a peek at every 97th position. */
            uint64_t first = 0;
            while (first < total) {
                const void *ptr = nullptr;
                uint64_t got = 0;
                CN_CHECK(pc_array_peek_run(&arr, first, total - first, &ptr, &got) == CN_OK);
                CN_CHECK(ptr != nullptr && got > 0 && got <= total - first && first % per + got <= per);
                CN_CHECK(pc_array_read_run(&arr, first, got, want) == CN_OK);
                CN_CHECK(memcmp(ptr, want, got * elem) == 0);
                first += got;
            }
            CN_CHECK(first == total);
            for (uint64_t at = 0; at < total; at += 97) {
                const void *ptr = nullptr;
                uint64_t got = 0;
                CN_CHECK(pc_array_peek_run(&arr, at, total - at, &ptr, &got) == CN_OK);
                CN_CHECK(ptr != nullptr && got > 0 && at % per + got <= per);
                CN_CHECK(pc_array_read_run(&arr, at, got, want) == CN_OK);
                CN_CHECK(memcmp(ptr, want, got * elem) == 0);
            }
            /* Element 0 is unwritten: its peek is zero bytes. An empty run peeks nothing. */
            const void *ptr = nullptr;
            uint64_t got = 0;
            CN_CHECK(pc_array_peek_run(&arr, 0, 1, &ptr, &got) == CN_OK && ptr != nullptr && got == 1);
            for (uint32_t byte = 0; byte < elem; byte++) CN_CHECK(((const uint8_t *)ptr)[byte] == 0);
            CN_CHECK(pc_array_peek_run(&arr, 3, 0, &ptr, &got) == CN_OK && ptr == nullptr && got == 0);
            /* The last element of the grant peeks alone; the element past it is past the grant and peeks as nullptr. */
            uint64_t end = (uint64_t)state->n_slabs * per;
            CN_CHECK(pc_array_peek_run(&arr, end - 1, 3, &ptr, &got) == CN_OK && ptr != nullptr && got == 1);
            CN_CHECK(pc_array_peek_run(&arr, end, 3, &ptr, &got) == CN_OK && ptr == nullptr && got == 0);
            /* Parked into pages, every peek is nullptr, and the contents still read back. */
            CN_CHECK(pc_array_park(&arr) == CN_OK && state->in_grant == 0);
            CN_CHECK(pc_array_peek_run(&arr, 0, total, &ptr, &got) == CN_OK && ptr == nullptr && got == 0);
            pc_test_value(1, elem, value);
            CN_CHECK(pc_array_get(&arr, 1, want) == CN_OK && memcmp(want, value, elem) == 0);
            pc_array_close(&arr);
            CN_CHECK(tmp_test_balanced(&test->base, 0));
        }
    }
    (void)failed;
}

CN_TEST(u_pc_array_peek)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_peek_body, &test));
    pc_test_stop(&test);
}
