/* Accounts, grant growth and shrink requests, the FIFO admission queue, and random sequences over the invariants. */
#include "mem_test.h"

static uint32_t mem_test_free(const mem_runtime *runtime)
{
    return runtime->slab_count - runtime->granted_total;
}

CN_TEST(u_mem_account)
{
    mem_runtime *runtime = mem_test_runtime(0);
    CN_CHECK(runtime != nullptr);
    // At the minimum only the worker scratch is left beside the admission floors.
    CN_CHECK(mem_test_free(runtime) == 2 + MEM_ADMISSION_FLOOR_SLABS);
    mem_account scratch = 0, other = 0;
    CN_CHECK(mem_account_open(runtime, 3, 2, &scratch) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_account_open(runtime, 1, 9, &scratch) == CN_OK && mem_test_granted(runtime, scratch) == 2);
    CN_CHECK(mem_account_open(runtime, 1, 1, &other) == CN_ERR_MEMORY_LIMIT && other == 0);
    CN_CHECK(!mem_grant_grow(runtime, scratch, 1));
    mem_account_close(runtime, scratch);

    // Fixed tables and reserves never grow; the plan cache stays within 1/64 of the arena, 0 here.
    CN_CHECK(!mem_grant_grow(runtime, MEM_ACC_FIXED, 1));
    CN_CHECK(!mem_grant_grow(runtime, MEM_ACC_RES_COMMIT, 1));
    CN_CHECK(!mem_grant_grow(runtime, MEM_ACC_PLANCACHE, 1));
    CN_CHECK(mem_grant_grow(runtime, MEM_ACC_CACHE, 2) && !mem_grant_grow(runtime, MEM_ACC_CACHE, 1));
    CN_CHECK(mem_test_granted(runtime, MEM_ACC_CACHE) == runtime->cache_floor + 2);
    CN_CHECK(mem_grant_shrink_request(runtime, MEM_ACC_CACHE) == 0);

    // The account table is full after 64 + 4 x 4 - 8 dynamic accounts.
    mem_account accounts[80];
    uint32_t opened = 0;
    while (opened < 80 && mem_account_open(runtime, 0, 0, &accounts[opened]) == CN_OK) opened++;
    CN_CHECK(opened == 72);
    CN_CHECK(mem_account_open(runtime, 0, 0, &other) == CN_ERR_BUSY);
    while (opened > 0) mem_account_close(runtime, accounts[--opened]);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

/* Admits min_slabs to want_slabs that must succeed on the first call. */
static mem_account mem_test_admit_now(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, uint32_t flags)
{
    struct mem_admission queue = {0};
    mem_account account = 0;
    if (mem_admit(runtime, min_slabs, want_slabs, flags, &queue, &account) != CN_OK) return 0;
    return account;
}

static void mem_test_put_all(mem_runtime *runtime, mem_account account, mem_slab *slabs, uint32_t *count)
{
    while (*count > 0) mem_slab_put(runtime, account, slabs[--*count]);
}

CN_TEST(s_mem_two_queries)
{
    mem_runtime *runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    // A holder that cannot shrink leaves exactly 21 slabs to statements.
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    CN_CHECK(available > 21);
    mem_account filler = mem_test_admit_now(runtime, available - 21, available - 21, 0);
    CN_CHECK(filler != 0 && mem_admit_preview(runtime, 13, 13) == 13);

    struct mem_admission first_queue = {0}, second_queue = {0};
    mem_account first = 0, second = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &first_queue, &first) == CN_OK);
    CN_CHECK(mem_test_granted(runtime, first) == 13);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &second_queue, &second) == CN_WAIT && second == 0);
    CN_CHECK(second_queue.word != nullptr && second_queue.queued != 0);
    CN_CHECK(atomic_load_explicit(second_queue.word, memory_order_acquire) == second_queue.value);
    CN_CHECK(mem_admit_preview(runtime, 1, 1) == 0);
    struct mem_stats stats;
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.admissions_waiting == 1);

    // Calling again before anything changed keeps the place.
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &second_queue, &second) == CN_WAIT);
    mem_account_close(runtime, first);
    CN_CHECK(atomic_load_explicit(second_queue.word, memory_order_acquire) != second_queue.value);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &second_queue, &second) == CN_OK && second != 0);
    CN_CHECK(second_queue.queued == 0 && second_queue.word == nullptr);
    mem_account_close(runtime, second);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_fifo)
{
    mem_runtime *runtime = mem_test_runtime(40);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 13, UINT32_MAX);
    mem_account big = mem_test_admit_now(runtime, 13, UINT32_MAX, 0);
    CN_CHECK(big != 0 && mem_test_granted(runtime, big) == available);
    mem_slab held[128];
    uint32_t held_count = 0;
    while (held_count < 128 && mem_slab_get(runtime, big, &held[held_count]) == CN_OK) held_count++;
    CN_CHECK(held_count == available && held_count > 15);

    // Two waiters queue in order; the head asks the holder above its minimum to give back.
    struct mem_admission head = {0}, tail = {0};
    mem_account head_account = 0, tail_account = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &head, &head_account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT);
    CN_CHECK(head.next == &tail && tail.prev == &head);
    CN_CHECK(mem_grant_shrink_request(runtime, big) == 13);
    CN_CHECK(!mem_grant_grow(runtime, big, 1));

    // Each slab put shrinks the grant and moves the word; the tail cannot pass the head.
    mem_slab_put(runtime, big, held[--held_count]);
    CN_CHECK(atomic_load_explicit(head.word, memory_order_acquire) != head.value);
    CN_CHECK(mem_test_granted(runtime, big) == available - 1 && mem_grant_shrink_request(runtime, big) == 12);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT);
    for (uint32_t i = 0; i < 12; i++) mem_slab_put(runtime, big, held[--held_count]);
    CN_CHECK(mem_grant_shrink_request(runtime, big) == 0 && mem_test_granted(runtime, big) == available - 13);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &head, &head_account) == CN_OK);
    // Serving the head wakes the tail, which now asks for its own 2 slabs.
    CN_CHECK(atomic_load_explicit(tail.word, memory_order_acquire) != tail.value);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, big) == 2);
    mem_slab_put(runtime, big, held[--held_count]);
    mem_slab_put(runtime, big, held[--held_count]);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_OK);
    CN_CHECK(mem_test_invariants(runtime));

    mem_test_put_all(runtime, big, held, &held_count);
    mem_account_close(runtime, big);
    mem_account_close(runtime, head_account);
    mem_account_close(runtime, tail_account);
    CN_CHECK(runtime->shrink_outstanding == 0 && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_cancel)
{
    mem_runtime *runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(runtime, 1, available, 0);
    CN_CHECK(filler != 0);
    mem_slab held[64];
    uint32_t held_count = 0;
    while (held_count < 64 && mem_slab_get(runtime, filler, &held[held_count]) == CN_OK) held_count++;
    CN_CHECK(held_count == available && held_count > 15);

    struct mem_admission first = {0}, middle = {0}, last = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &first, &account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &middle, &account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &last, &account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 13);

    // Leaving from the middle keeps the order and wakes nobody.
    mem_admit_cancel(runtime, &middle);
    CN_CHECK(middle.queued == 0 && first.next == &last && last.prev == &first);
    CN_CHECK(atomic_load_explicit(last.word, memory_order_acquire) == last.value);
    struct mem_stats stats;
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.admissions_waiting == 2);
    mem_admit_cancel(runtime, &middle);

    // Leaving from the head wakes the next, which then asks for its own slabs.
    mem_admit_cancel(runtime, &first);
    CN_CHECK(atomic_load_explicit(last.word, memory_order_acquire) != last.value);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &last, &account) == CN_WAIT);

    // The last waiter leaving drops every shrink request.
    mem_admit_cancel(runtime, &last);
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.admissions_waiting == 0 && runtime->shrink_outstanding == 0);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 0);
    CN_CHECK(mem_test_granted(runtime, filler) == available);
    CN_CHECK(mem_test_invariants(runtime));
    mem_test_put_all(runtime, filler, held, &held_count);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &first, &account) == CN_OK);
    mem_account_close(runtime, account);
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_limit)
{
    mem_runtime *runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    struct mem_admission queue = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 0, 1, 0, &queue, &account) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_admit(runtime, 2, 1, 0, &queue, &account) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_admit(runtime, 1, 1, 2, &queue, &account) == CN_ERR_ARGUMENT);
    // Above the arena less fixed tables, reserves, cache floor and background floor: fails at once.
    uint32_t ceiling = runtime->admit_ceiling - MEM_BACKGROUND_MIN_SLABS;
    CN_CHECK(mem_admit(runtime, ceiling + 1, ceiling + 1, 0, &queue, &account) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(queue.queued == 0);

    // Statements leave the background floor; a background task takes it.
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    CN_CHECK(available == mem_test_free(runtime) - MEM_BACKGROUND_MIN_SLABS);
    mem_account statement = mem_test_admit_now(runtime, available, available, 0);
    CN_CHECK(statement != 0 && mem_admit_preview(runtime, 1, 1) == 0);
    mem_account task = mem_test_admit_now(runtime, MEM_BACKGROUND_MIN_SLABS, 100, MEM_ADMIT_BACKGROUND);
    CN_CHECK(task != 0 && mem_test_granted(runtime, task) == MEM_BACKGROUND_MIN_SLABS);
    mem_account_close(runtime, task);

    // Memory held by open accounts never returns to admissions, so a request above the rest fails at the head.
    mem_account_close(runtime, statement);
    mem_account held = 0;
    uint32_t spare = mem_test_free(runtime) - MEM_ADMISSION_FLOOR_SLABS;
    CN_CHECK(mem_account_open(runtime, spare, spare, &held) == CN_OK);
    uint32_t rest = mem_admit_preview(runtime, 1, UINT32_MAX);
    CN_CHECK(rest + 1 <= ceiling);
    CN_CHECK(mem_admit(runtime, rest + 1, rest + 1, 0, &queue, &account) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(queue.queued == 0 && account == 0);
    struct mem_stats stats;
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.admissions_waiting == 0);
    mem_account_close(runtime, held);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_grant_shrink)
{
    mem_runtime *runtime = mem_test_runtime(80);
    CN_CHECK(runtime != nullptr && runtime->plancache_max >= 1);
    CN_CHECK(mem_grant_grow(runtime, MEM_ACC_PLANCACHE, 1));
    CN_CHECK(!mem_grant_grow(runtime, MEM_ACC_PLANCACHE, runtime->plancache_max));
    CN_CHECK(mem_grant_grow(runtime, MEM_ACC_CACHE, 4));
    mem_slab plan, frames[16];
    uint32_t frame_count = 0;
    CN_CHECK(mem_slab_get(runtime, MEM_ACC_PLANCACHE, &plan) == CN_OK);
    while (frame_count < 16 && mem_slab_get(runtime, MEM_ACC_CACHE, &frames[frame_count]) == CN_OK) frame_count++;
    CN_CHECK(frame_count == runtime->cache_floor + 4 && frame_count > 2);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(runtime, available, available, 0);
    CN_CHECK(filler != 0);

    // The plan cache is asked first, then the cache above its floor, never below it.
    struct mem_admission queue = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, MEM_ACC_PLANCACHE) == 1);
    CN_CHECK(mem_grant_shrink_request(runtime, MEM_ACC_CACHE) == 2);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 0);
    mem_slab_put(runtime, MEM_ACC_PLANCACHE, plan);
    mem_slab_put(runtime, MEM_ACC_CACHE, frames[--frame_count]);
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_WAIT);
    mem_slab_put(runtime, MEM_ACC_CACHE, frames[--frame_count]);
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_OK);
    CN_CHECK(mem_test_granted(runtime, MEM_ACC_CACHE) == runtime->cache_floor + 2);
    CN_CHECK(mem_test_granted(runtime, MEM_ACC_PLANCACHE) == 0);
    mem_test_put_all(runtime, MEM_ACC_CACHE, frames, &frame_count);
    mem_account_close(runtime, account);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

enum { MEM_TEST_HOLDERS = 6, MEM_TEST_HELD_MAX = 64, MEM_TEST_STEPS = 4000 };

struct mem_test_holder {
    struct mem_admission queue;
    mem_account account;
    uint32_t min_slabs, want_slabs, flags;
    bool waiting;
    uint32_t held_count;
    mem_slab held[MEM_TEST_HELD_MAX];
};

static bool mem_test_holder_admit(mem_runtime *runtime, struct mem_test_holder *holder)
{
    cn_status status =
        mem_admit(runtime, holder->min_slabs, holder->want_slabs, holder->flags, &holder->queue, &holder->account);
    holder->waiting = status == CN_WAIT;
    return status == CN_OK || status == CN_WAIT || status == CN_ERR_MEMORY_LIMIT;
}

static void mem_test_holder_close(mem_runtime *runtime, struct mem_test_holder *holder)
{
    mem_test_put_all(runtime, holder->account, holder->held, &holder->held_count);
    mem_account_close(runtime, holder->account);
    holder->account = 0;
}

CN_TEST(u_mem_bound)
{
    mem_runtime *runtime = mem_test_runtime(5);
    CN_CHECK(runtime != nullptr);
    struct mem_test_holder holders[MEM_TEST_HOLDERS] = {0};
    uint64_t seed = 0x9E3779B97F4A7C15u;
    uint32_t waits = 0;
    for (uint32_t step = 0; step < MEM_TEST_STEPS; step++) {
        struct mem_test_holder *holder = &holders[mem_test_next(&seed) % MEM_TEST_HOLDERS];
        uint32_t action = mem_test_next(&seed) % 8;
        if (holder->waiting) {
            CN_CHECK(mem_test_holder_admit(runtime, holder));
        } else if (holder->account == 0) {
            holder->flags = action == 0 ? MEM_ADMIT_BACKGROUND : 0;
            holder->min_slabs = 1 + mem_test_next(&seed) % 13;
            holder->want_slabs = holder->min_slabs + mem_test_next(&seed) % 20;
            CN_CHECK(mem_test_holder_admit(runtime, holder));
            waits += holder->waiting;
        } else if (holder->held_count != 0 &&
                   (action == 4 || action == 5 || mem_grant_shrink_request(runtime, holder->account) != 0)) {
            // A holder asked to shrink gives back at its next boundary.
            mem_slab_put(runtime, holder->account, holder->held[--holder->held_count]);
        } else if (action < 4 && holder->held_count < MEM_TEST_HELD_MAX) {
            if (mem_slab_get(runtime, holder->account, &holder->held[holder->held_count]) == CN_OK)
                holder->held_count++;
        } else if (action == 6) {
            (void)mem_grant_grow(runtime, holder->account, 1 + mem_test_next(&seed) % 4);
        } else {
            mem_test_holder_close(runtime, holder);
        }
        CN_CHECK(mem_test_invariants(runtime));
    }
    CN_CHECK(waits > 10);
    // Closing every holder serves every waiter in turn.
    for (uint32_t round = 0; round < MEM_TEST_HOLDERS + 1; round++) {
        for (uint32_t i = 0; i < MEM_TEST_HOLDERS; i++) {
            if (holders[i].waiting) CN_CHECK(mem_test_holder_admit(runtime, &holders[i]));
            if (!holders[i].waiting && holders[i].account != 0) mem_test_holder_close(runtime, &holders[i]);
        }
    }
    for (uint32_t i = 0; i < MEM_TEST_HOLDERS; i++) CN_CHECK(!holders[i].waiting && holders[i].account == 0);
    CN_CHECK(runtime->shrink_outstanding == 0 && mem_test_free(runtime) == runtime->admit_ceiling);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}
