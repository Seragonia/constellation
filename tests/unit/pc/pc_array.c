/* The array at the edges of its indexes and past 2^32, and its park. The scan of the bitmap, the stack and the
 * queue. */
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
 * fixes each of its leaves once, plus the path to their parent once to read the next leaves ahead. */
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
            CN_CHECK(fixes == (grant != 0 ? 0 : 2 * (state->height + 1) + state->height));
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
            /* A write across a leaf boundary. In a grant it also crosses the grant's end, which moves the array to
             * pages. */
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
            /* Past the capacity of the tree, at an index whose digits would name leaf 0, everything reads as zero. */
            uint64_t beyond = per * PC_FANOUT * 64;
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

/* bits across leaf boundaries and 2^40. */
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
    pc_array_close(&arr);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_pc_bitmap)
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

/* The queue pops in memcmp order across runs, with many more elements than its heap holds. */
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
    // The last set index is 994, both in the grant and after a park.
    CN_CHECK(pc_array_size(&arr) == 995);
    CN_CHECK(pc_array_park(&arr) == CN_OK);
    CN_CHECK(pc_array_park(&arr) == CN_OK);
    CN_CHECK(pc_array_size(&arr) == 995);
    for (uint64_t i = 0; i < 1000; i++) {
        uint64_t got = 99;
        CN_CHECK(pc_array_get(&arr, i, &got) == CN_OK);
        CN_CHECK(got == (i % 7 == 0 ? i * 3 + 1 : 0));
    }
    pc_array_close(&arr);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

/* Moving from slabs to pages gives one SPILL with the slabs held. A second park and an array opened on pages give
 * none. */
static void pc_spill_body(void *arg, uint32_t, int *failed)
{
    static struct base_events ring;
    static struct base_event got[4];
    uint32_t n = 0;
    uint64_t lost = 0;
    struct pc_test *test = arg;
    base_events_init(&ring);
    test->base.ctx.events = &ring;
    struct pc_array arr = {0}, paged = {0};
    uint64_t val = 5;
    CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, 1000) == CN_OK && pc_array_set(&arr, 3, &val) == CN_OK);
    CN_CHECK(pc_array_open(&paged, &test->base.ctx, 8, 0) == CN_OK && pc_array_set(&paged, 3, &val) == CN_OK);
    base_events_read(&ring, got, 4, &n, &lost);
    CN_CHECK(n == 0);
    CN_CHECK(pc_array_park(&arr) == CN_OK && pc_array_park(&arr) == CN_OK);
    base_events_read(&ring, got, 4, &n, &lost);
    CN_CHECK(n == 1 && got[0].kind == BASE_EVENT_SPILL && got[0].version == 1 && got[0].counters[0] == MEM_SLAB_BYTES);
    pc_array_close(&paged);
    pc_array_close(&arr);
    test->base.ctx.events = nullptr;
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_pc_spill_event)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_spill_body, &test));
    pc_test_stop(&test);
}

CN_TEST(u_pc_park)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_park_body, &test));
    pc_test_stop(&test);
}

/* A priority queue with runs parks, unparks and pops in order. A parked one closes without an unpark. */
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

/* The grant of the account, measured as the number of slabs that it gives before it refuses. Every slab goes back. */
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

/* An in-grant array that needs more slabs than the account has free: the grant grows only by the shortfall, and closing
 * gives the slabs back, so the grant does not grow on later opens. */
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

/* A run that reads the leaf after the one read last finds the leaves after it already asked for, and a run that jumps
 * asks for none. */
static void pc_ahead_body(void *arg, uint32_t, int *failed)
{
    struct pc_test *test = arg;
    enum : uint64_t { LEAVES = 8, PAGES = 64 };
    static uint64_t run[RUN_BYTES / 8];
    const uint64_t per = pc_per_leaf(8);
    CN_CHECK(per <= RUN_BYTES / 8);
    buf_pool *pool = test->base.base.pool;
    const uint8_t slot = tmp_space_slot(test->base.space);
    struct pc_array arr = {0};
    CN_CHECK(pc_array_open(&arr, &test->base.ctx, 8, 0) == CN_OK);
    for (uint64_t leaf = 0; leaf < LEAVES; leaf++) {
        for (uint64_t i = 0; i < per; i++) run[i] = leaf * per + i + 1;
        CN_CHECK(pc_array_write_run(&arr, leaf * per, per, run) == CN_OK);
    }
    // Written and waited for, every page of the array leaves the pool.
    (void)buf_clean_and_wait(pool);
    for (uint64_t page = 0; page < PAGES; page++) (void)buf_test_evicts(pool, slot, page);
    CN_CHECK(buf_test_stats(&test->base.base).frames_resident == 0);
    uint64_t misses[LEAVES];
    for (uint64_t leaf = 3; leaf < LEAVES; leaf++) {
        const uint64_t before = buf_test_stats(&test->base.base).misses;
        CN_CHECK(pc_array_read_run(&arr, leaf * per, per, run) == CN_OK);
        for (uint64_t i = 0; i < per; i++) CN_CHECK(run[i] == leaf * per + i + 1);
        misses[leaf] = buf_test_stats(&test->base.base).misses - before;
    }
    CN_CHECK(misses[3] >= 1 && misses[4] == 1 && misses[5] == 0 && misses[6] == 0 && misses[7] == 0);
    pc_array_close(&arr);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_pc_scan_reads_ahead)
{
    static struct pc_test test;
    CN_CHECK(pc_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pc_ahead_body, &test));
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
    const mem_slab *slabs = pc_array_slabs(&arr);
    CN_CHECK(slabs && ((const uint64_t *)slabs[1].ptr)[0] == MEM_SLAB_BYTES / 8 * 7 + 1);
    const uint64_t *view = pc_array_view(&arr, N - RUN, RUN);
    CN_CHECK(view && view[0] == run[0] && view[RUN - 1] == run[RUN - 1]);
    CN_CHECK(!pc_array_view(&arr, MEM_SLAB_BYTES / 8 - 1, 2));
    CN_CHECK(!pc_array_view(&arr, N - 1, 2));
    struct pc_array copy = {0};
    struct run_ctx owner = test->base.ctx;
    CN_CHECK(mem_account_open(owner.runtime, 0, 0, &owner.account) == CN_OK);
    CN_CHECK(pc_array_clone_resident(&copy, &owner, &arr));
    const uint64_t *last = pc_array_view(&copy, N - RUN, RUN);
    CN_CHECK(last && last != view && last[0] == run[0] && last[RUN - 1] == run[RUN - 1]);
    pc_array_close(&copy);
    mem_account_close(owner.runtime, owner.account);
    for (uint32_t pass = 0; pass < 2; pass++) {
        if (pass) CN_CHECK(pc_array_park(&arr) == CN_OK);
        if (pass) CN_CHECK(!pc_array_view(&arr, 0, RUN) && !pc_array_slabs(&arr));
        if (pass) CN_CHECK(!pc_array_clone_resident(&copy, &test->base.ctx, &arr));
        for (uint64_t first = 0; first < N; first += RUN) {
            CN_CHECK(pc_array_read_run(&arr, first, RUN, run) == CN_OK);
            for (uint64_t i = 0; i < RUN; i++) CN_CHECK(run[i] == (first + i) * 7 + 1);
        }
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
