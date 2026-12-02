/* Threads, parking, ranked mutexes and the per-thread counters. */
#include "os_test.h"

enum { THREAD_INDEX = 7, STACK = 262144 };

struct contender {
    os_mutex *mutexes;
    _Atomic uint32_t trying; /* rank the thread is about to lock */
};

static void contend(void *arg)
{
    struct contender *state = arg;
    for (uint32_t rank = 1; rank <= OS_RANKS; rank++) {
        atomic_store_explicit(&state->trying, rank, memory_order_release);
        os_unpark_all(&state->trying);
        os_mutex_lock(&state->mutexes[rank - 1]);
        os_mutex_unlock(&state->mutexes[rank - 1]);
    }
}

static void wait_for_word(_Atomic uint32_t *word, uint32_t value)
{
    uint32_t now = 0;
    while ((now = atomic_load_explicit(word, memory_order_acquire)) != value) os_park(word, now, 100);
}

CN_TEST(u_os_counters)
{
    const char *mode = os_test_mode();
    if (strcmp(mode, "order") == 0 || strcmp(mode, "recursive") == 0) {
        os_mutex high, low;
        os_mutex_init(&high, OS_RANK_PAGE_TABLE_STRIPE);
        os_mutex_init(&low, strcmp(mode, "order") == 0 ? OS_RANK_TREE_LATCH : OS_RANK_PAGE_TABLE_STRIPE);
        os_mutex_lock(&high);
        os_mutex_lock(strcmp(mode, "order") == 0 ? &low : &high); // traps
        ExitProcess(0);
    }
    // A wrong-order and a recursive acquire trap; an increasing order passes.
    CN_CHECK(os_test_child("u_os_counters", "order", "") != 0);
    CN_CHECK(os_test_child("u_os_counters", "recursive", "") != 0);

    struct os_counters before, after;
    os_counters_read(&before);
    _Atomic uint32_t word = 1;
    os_park(&word, 2, 0); // the word differs: returns at once
    os_unpark_one(&word);
    os_unpark_all(&word);
    os_io_wake(0);
    os_io *done[1];
    CN_CHECK(os_io_collect(done, 1, 1000) == 0);
    os_counters_read(&after);
    CN_CHECK(after.calls[OS_CALL_PARK] == before.calls[OS_CALL_PARK] + 1);
    CN_CHECK(after.calls[OS_CALL_WAKE] == before.calls[OS_CALL_WAKE] + 3);
    CN_CHECK(after.calls[OS_CALL_COLLECT] == before.calls[OS_CALL_COLLECT] + 1);
    CN_CHECK(after.calls[OS_CALL_SYNC] == before.calls[OS_CALL_SYNC]);

    // One forced contended acquire per rank, made by an engine thread: exactly one wait counted per rank.
    os_mutex mutexes[OS_RANKS];
    for (uint32_t rank = 1; rank <= OS_RANKS; rank++) {
        os_mutex_init(&mutexes[rank - 1], (enum os_lock_rank)rank);
        os_mutex_lock(&mutexes[rank - 1]);
    }
    struct contender state = {.mutexes = mutexes};
    os_counters_read(&before);
    CN_CHECK(os_thread_start(THREAD_INDEX, contend, &state, STACK) == CN_OK);
    for (uint32_t rank = 1; rank <= OS_RANKS; rank++) {
        wait_for_word(&state.trying, rank);
        Sleep(20); // lets the thread reach the held lock
        os_mutex_unlock(&mutexes[rank - 1]);
    }
    os_thread_join(THREAD_INDEX);
    os_counters_read(&after);
    for (uint32_t i = 0; i < OS_RANKS; i++) {
        CN_CHECK(after.lock_waits[i] == before.lock_waits[i] + 1);
        CN_CHECK(after.lock_wait_ns[i] > before.lock_wait_ns[i]);
        os_mutex_deinit(&mutexes[i]);
    }
    // The thread's own parks and wakes land in its block and are summed after it ended.
    CN_CHECK(after.calls[OS_CALL_WAKE] >= before.calls[OS_CALL_WAKE] + OS_RANKS);
    CN_CHECK(os_thread_start(OS_THREADS_MAX, contend, &state, STACK) == CN_ERR_ARGUMENT);
}

struct parker {
    _Atomic uint32_t word;
    _Atomic uint32_t woken;
};

static void park_until_set(void *arg)
{
    struct parker *state = arg;
    while (atomic_load_explicit(&state->word, memory_order_acquire) == 0) os_park(&state->word, 0, INFINITE);
    atomic_fetch_add_explicit(&state->woken, 1, memory_order_release);
    os_unpark_all(&state->woken);
}

CN_TEST(u_os_park)
{
    _Atomic uint32_t word = 0;
    uint64_t start = os_now_monotonic_ns();
    os_park(&word, 0, 30);
    CN_CHECK(os_now_monotonic_ns() - start >= 20000000ull);
    struct parker state = {0};
    for (uint32_t i = 0; i < 3; i++)
        CN_CHECK(os_thread_start(THREAD_INDEX + i, park_until_set, &state, STACK) == CN_OK);
    Sleep(20);
    CN_CHECK(atomic_load_explicit(&state.woken, memory_order_acquire) == 0);
    atomic_store_explicit(&state.word, 1, memory_order_release);
    os_unpark_all(&state.word);
    wait_for_word(&state.woken, 3);
    for (uint32_t i = 0; i < 3; i++) os_thread_join(THREAD_INDEX + i);
}

CN_TEST(u_os_thread_count)
{
    struct parker state = {0};
    uint64_t private_before = 0, private_after = 0, peak = 0;
    // Loader worker threads of the process may end at any time, so a changed baseline is measured again.
    bool exact = false;
    for (uint32_t attempt = 0; attempt < 5 && !exact; attempt++) {
        atomic_store_explicit(&state.word, 0, memory_order_relaxed);
        uint32_t before = os_thread_count();
        CN_CHECK(os_process_memory(&private_before, &peak) == CN_OK);
        CN_CHECK(os_thread_start(THREAD_INDEX, park_until_set, &state, STACK) == CN_OK);
        CN_CHECK(os_process_memory(&private_after, &peak) == CN_OK);
        uint32_t during = os_thread_count();
        atomic_store_explicit(&state.word, 1, memory_order_release);
        os_unpark_all(&state.word);
        os_thread_join(THREAD_INDEX);
        uint32_t after = os_thread_count();
        exact = during == before + 1 && after == before;
    }
    CN_CHECK(exact);
    // The stack is committed when the thread starts.
    CN_CHECK(private_after >= private_before + STACK * 3 / 4);
}

static void record_slot(void *arg)
{
    _Atomic uint32_t *slot = arg;
    atomic_store_explicit(slot, os_thread_slot(), memory_order_release);
}

CN_TEST(u_os_thread_slot)
{
    _Atomic uint32_t slot = 0;
    CN_CHECK(os_thread_slot() == OS_THREAD_HOST);
    CN_CHECK(os_thread_start(THREAD_INDEX, record_slot, &slot, STACK) == CN_OK);
    os_thread_join(THREAD_INDEX);
    CN_CHECK(slot == THREAD_INDEX);
}

CN_TEST(u_os_rank)
{
    const char *mode = os_test_mode();
    if (mode[0] != 0 && strncmp(mode, "rank_", 5) == 0) {
        _Atomic uint32_t word = 0;
        os_mutex stripe;
        os_mutex_init(&stripe, OS_RANK_PAGE_TABLE_STRIPE);
        os_rank_enter(OS_RANK_SPACE_MAP_LATCH, true);
        if (strcmp(mode, "rank_lower_latch") == 0) os_rank_enter(OS_RANK_TREE_LATCH, true); // traps
        if (strcmp(mode, "rank_park") == 0) os_park(&word, 1, 0);                           // traps
        if (strcmp(mode, "rank_submit") == 0) (void)os_io_submit(nullptr, 0);               // traps
        os_rank_leave(OS_RANK_SPACE_MAP_LATCH);
        os_mutex_lock(&stripe);
        if (strcmp(mode, "rank_latch_under_mutex") == 0) os_rank_enter(OS_RANK_TREE_LATCH, true); // traps
        ExitProcess(0);
    }
    CN_CHECK(os_test_child("u_os_rank", "rank_lower_latch", "") != 0);
    CN_CHECK(os_test_child("u_os_rank", "rank_park", "") != 0);
    CN_CHECK(os_test_child("u_os_rank", "rank_submit", "") != 0);
    CN_CHECK(os_test_child("u_os_rank", "rank_latch_under_mutex", "") != 0);
    CN_CHECK(os_test_child("u_os_rank", "rank_none", "") == 0);

    // Parent and child latches of one rank, a higher one after them, a try acquire toward a lower rank.
    os_rank_enter(OS_RANK_TREE_LATCH, true);
    os_rank_enter(OS_RANK_TREE_LATCH, true);
    os_rank_enter(OS_RANK_SPACE_MAP_LATCH, true);
    os_rank_enter(OS_RANK_KEY_GUARD, false);
    CN_CHECK(os_rank_held() == (1u << OS_RANK_KEY_GUARD | 1u << OS_RANK_TREE_LATCH | 1u << OS_RANK_SPACE_MAP_LATCH));
    os_rank_leave(OS_RANK_KEY_GUARD);
    os_rank_leave(OS_RANK_SPACE_MAP_LATCH);
    os_rank_leave(OS_RANK_TREE_LATCH);
    CN_CHECK(os_rank_held() == 1u << OS_RANK_TREE_LATCH);
    os_rank_leave(OS_RANK_TREE_LATCH);
    CN_CHECK(os_rank_held() == 0);
}
