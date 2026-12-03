/* The compile arena: object and pin bounds, long lists, and references past 2^32 and 2^33. */
#include "plan_test.h"

static void bounds_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct plan_arena *arena = &test->arena;
    plan_ref small = 0, big = 0;
    CN_CHECK(plan_arena_alloc(arena, 1, &small) == CN_OK && small % 8 == 0);
    CN_CHECK(plan_arena_alloc(arena, PLAN_OBJECT_MAX, &big) == CN_OK && big % 8 == 0);
    // The largest object takes a page of its own, from the header to the arena id.
    CN_CHECK(big / FMT_PAGE_SIZE != small / FMT_PAGE_SIZE && big % FMT_PAGE_SIZE == FMT_PAGE_HDR_BYTES);
    uint8_t *bytes = nullptr;
    CN_CHECK(plan_arena_pin(arena, big, (void **)&bytes) == CN_OK);
    for (uint32_t i = 0; i < PLAN_OBJECT_MAX; i++) CN_CHECK(bytes[i] == 0);
    for (uint32_t i = 0; i < PLAN_OBJECT_MAX; i++) bytes[i] = (uint8_t)(i * 7 + 1);
    plan_arena_unpin(arena, big);
    // Eight pages pinned at once, a second pin of a pinned page shares its slot.
    plan_ref refs[PLAN_PIN_MAX];
    for (uint32_t i = 0; i < PLAN_PIN_MAX; i++) {
        CN_CHECK(plan_arena_alloc(arena, PLAN_OBJECT_MAX, &refs[i]) == CN_OK);
        void *page = nullptr;
        CN_CHECK(plan_arena_pin(arena, refs[i], &page) == CN_OK);
    }
    void *again = nullptr;
    CN_CHECK(plan_arena_pin(arena, refs[3], &again) == CN_OK);
    plan_arena_unpin(arena, refs[3]);
    if (strcmp(buf_test_mode(), "ninth") == 0) {
        void *ninth = nullptr;
        (void)plan_arena_pin(arena, big, &ninth);
        tmp_test_no_trap();
    }
    plan_arena_unpin_all(arena);
    CN_CHECK(plan_arena_pin(arena, big, (void **)&bytes) == CN_OK);
    for (uint32_t i = 0; i < PLAN_OBJECT_MAX; i++) CN_CHECK(bytes[i] == (uint8_t)(i * 7 + 1));
    plan_arena_unpin(arena, big);
    // A reference that names no page of the arena.
    void *none = nullptr;
    CN_CHECK(plan_arena_pin(arena, big + 1000ull * FMT_PAGE_SIZE, &none) == CN_ERR_CORRUPT_TEMP && none == nullptr);
    CN_CHECK(plan_arena_pin(arena, big - FMT_PAGE_HDR_BYTES, &none) == CN_ERR_CORRUPT_TEMP);
    // A list of a million references, read back at its ends and inside.
    plan_ref list = 0;
    for (uint64_t i = 0; i < 1000000; i++) CN_CHECK(plan_list_append(arena, &list, i * 3 + 1) == CN_OK);
    uint64_t count = 0;
    CN_CHECK(plan_list_count(arena, list, &count) == CN_OK && count == 1000000);
    for (uint64_t i = 0; i < 1000000; i += 997) {
        plan_ref item = 0;
        CN_CHECK(plan_list_get(arena, list, i, &item) == CN_OK && item == i * 3 + 1);
    }
    plan_ref item = 0;
    CN_CHECK(plan_list_get(arena, list, 999999, &item) == CN_OK && item == 999999 * 3 + 1);
    CN_CHECK(plan_list_get(arena, list, 1000000, &item) == CN_ERR_ARGUMENT && item == 0);
    CN_CHECK(plan_list_get(arena, 0, 0, &item) == CN_ERR_ARGUMENT);
}

CN_TEST(u_plan_arena_bounds)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, bounds_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
    CN_CHECK(buf_test_child("u_plan_arena_bounds", "ninth") != 0);
}

static void past_4g_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct plan_arena *arena = &test->arena;
    const uint64_t extents_per_4g = (1ull << 32) / TMP_EXTENT_BYTES;
    // The first extent ends just below byte 2^32 of the reference space.
    plan_arena_skip_extents(arena, extents_per_4g - 1);
    plan_ref low = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, PLAN_ID_ANY));
    CN_CHECK(low != 0 && low < (1ull << 32));
    // The next extent sits exactly 2^32 bytes further: its first node differs from low in bit 32 only.
    plan_arena_skip_extents(arena, extents_per_4g - 1);
    plan_ref high = plan_test_node(test, PLAN_OP_ARGUMENT, 0, 0);
    CN_CHECK(high == (low | 1ull << 32));
    plan_arena_skip_extents(arena, extents_per_4g);
    plan_ref create = plan_test_node(test, PLAN_OP_CREATE, 1, 1, low, PT_WRITE(NODE_EXISTENCE, PLAN_ID_ANY));
    CN_CHECK(create > (1ull << 33));
    plan_ref apply = plan_test_node(test, PLAN_OP_APPLY, 2, 0, create, high);
    plan_ref root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, apply);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Apply 2Create 3Eager3 4Scan 2Argument"));
    struct plan_node *node = nullptr;
    CN_CHECK(plan_node_pin(&test->arena, high, &node) == CN_OK && node->op == PLAN_OP_ARGUMENT);
    plan_node_unpin(&test->arena, high);
    CN_CHECK(plan_node_pin(&test->arena, low, &node) == CN_OK && node->op == PLAN_OP_SCAN);
    plan_node_unpin(&test->arena, low);
}

CN_TEST(u_plan_ref_past_4g)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, past_4g_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

struct close_fixes {
    struct plan_test *test;
    uint64_t fixes;
};

static void close_fixes_body(void *arg, uint32_t, int *failed)
{
    struct close_fixes *run = arg;
    plan_ref small = 0;
    CN_CHECK(plan_arena_alloc(&run->test->arena, 1, &small) == CN_OK);
    struct buf_stats before, after;
    buf_stats_read(run->test->base.ctx.pool, &before);
    plan_arena_close(&run->test->arena);
    buf_stats_read(run->test->base.ctx.pool, &after);
    run->fixes = after.hits + after.misses - before.hits - before.misses;
}

/* Closing an arena of one extent reads its one directory entry, not every slot of the directory page. */
CN_TEST(u_plan_arena_close_reads)
{
    struct plan_test test;
    struct close_fixes run = {.test = &test};
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, close_fixes_body, &run));
    if (run.fixes != 1) printf("  the close fixed %llu pages\n", (unsigned long long)run.fixes);
    CN_CHECK(run.fixes == 1 && tmp_test_balanced(&test.base, 0));
    plan_test_stop(&test);
}
