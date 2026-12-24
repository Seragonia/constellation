/* Threads, parking, ranked mutexes, per-thread counters. */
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

/* The OS lock inside an os_mutex, at its first 8-aligned byte: its word changes from the held value once a thread
 * waits for it. */
static volatile uintptr_t *mutex_word(os_mutex *mutex)
{
    return (volatile uintptr_t *)(mutex->bytes + ((8 - (uintptr_t)mutex->bytes % 8) % 8));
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
        os_test_exit(0);
    }
    // A wrong-order acquire and a recursive one trap, and an increasing order passes.
    CN_CHECK(os_test_child("u_os_counters", "order", "") != 0);
    CN_CHECK(os_test_child("u_os_counters", "recursive", "") != 0);

    // A scripted sequence on this host thread gives exact counts for every call kind.
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("counters", dir);
    os_test_join(path, dir, "plain.db");
    os_file *plain = nullptr, *direct = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &plain, nullptr) == CN_OK);
    os_test_join(path, dir, "direct.db");
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, &direct, nullptr) == CN_OK);
    void *slab = nullptr;
    CN_CHECK(os_mem_reserve(65536, &slab) == CN_OK && os_mem_commit(slab, 65536) == CN_OK);
    struct os_counters before, after;
    os_counters_read(&before);
    uint32_t got = 0;
    uint64_t size = 0;
    CN_CHECK(os_file_write_at(plain, 0, "counted", 7) == CN_OK); // write
    CN_CHECK(os_file_read_at(plain, 0, slab, 7, &got) == CN_OK); // read
    CN_CHECK(os_file_sync(plain) == CN_OK);                      // sync
    CN_CHECK(os_file_size(plain, &size) == CN_OK);               // other
    _Atomic uint32_t word = 1;
    os_park(&word, 2, 0); // park; the word differs
    os_unpark_all(&word); // wake
    os_io_wake(0);        // wake
    os_io *done[1];
    CN_CHECK(os_io_collect(done, 1, 1000) == 0); // collect: the token
    os_io req = {.file = direct, .buf = slab, .len = 4096, .op = OS_IO_WRITE};
    os_io *batch = &req;
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK);                               // submit and write
    CN_CHECK(os_io_collect(done, 1, UINT32_MAX) == 1 && req.status == CN_OK); // collect, and a wake for done
    os_counters_read(&after);
    static const uint64_t expected[8] = {
        [OS_CALL_READ] = 1,    [OS_CALL_WRITE] = 2, [OS_CALL_SYNC] = 1, [OS_CALL_SUBMIT] = 1,
        [OS_CALL_COLLECT] = 2, [OS_CALL_PARK] = 1,  [OS_CALL_WAKE] = 3, [OS_CALL_OTHER] = 1,
    };
    for (uint32_t kind = 0; kind < 8; kind++) CN_CHECK(after.calls[kind] - before.calls[kind] == expected[kind]);
    os_file_close(plain);
    os_file_close(direct);
    os_mem_release(slab, 65536);
    os_test_remove(dir);

    // One forced contended acquire per rank, made by an engine thread: exactly one wait is counted per rank.
    os_mutex mutexes[OS_RANKS];
    uintptr_t held[OS_RANKS];
    for (uint32_t rank = 1; rank <= OS_RANKS; rank++) {
        os_mutex_init(&mutexes[rank - 1], (enum os_lock_rank)rank);
        os_mutex_lock(&mutexes[rank - 1]);
        held[rank - 1] = *mutex_word(&mutexes[rank - 1]);
    }
    struct contender state = {.mutexes = mutexes};
    os_counters_read(&before);
    CN_CHECK(os_thread_start(THREAD_INDEX, contend, &state, STACK) == CN_OK);
    for (uint32_t rank = 1; rank <= OS_RANKS; rank++) {
        wait_for_word(&state.trying, rank);
        while (*mutex_word(&mutexes[rank - 1]) == held[rank - 1]) cn_test_yield();
        os_mutex_unlock(&mutexes[rank - 1]);
    }
    os_thread_join(THREAD_INDEX);
    os_counters_read(&after);
    for (uint32_t i = 0; i < OS_RANKS; i++) {
        CN_CHECK(after.lock_waits[i] == before.lock_waits[i] + 1);
        CN_CHECK(after.lock_wait_ns[i] > before.lock_wait_ns[i]);
        os_mutex_deinit(&mutexes[i]);
    }
    // The thread's own parks and wakes land in its block and are summed after it has ended.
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
    while (atomic_load_explicit(&state->word, memory_order_acquire) == 0) os_park(&state->word, 0, UINT32_MAX);
    atomic_fetch_add_explicit(&state->woken, 1, memory_order_release);
    os_unpark_all(&state->woken);
}

CN_TEST(u_os_park)
{
    _Atomic uint32_t word = 0;
    // A park may return early, so one of several has to last until its timeout.
    uint64_t longest = 0;
    for (uint32_t i = 0; i < 10 && longest < 20000000ull; i++) {
        uint64_t start = os_now_monotonic_ns();
        os_park(&word, 0, 30);
        uint64_t waited = os_now_monotonic_ns() - start;
        if (waited > longest) longest = waited;
    }
    CN_CHECK(longest >= 20000000ull);
    struct parker state = {0};
    for (uint32_t i = 0; i < 3; i++)
        CN_CHECK(os_thread_start(THREAD_INDEX + i, park_until_set, &state, STACK) == CN_OK);
    cn_test_sleep(20);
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
        // macOS may list a thread for a moment after its join.
        for (uint32_t i = 0; i < 100 && os_thread_count() > before; i++) cn_test_sleep(10);
        exact = during == before + 1 && os_thread_count() == before;
    }
    CN_CHECK(exact);
    // The stack is committed when the thread starts.
    CN_CHECK(private_after >= private_before + STACK * 3 / 4);
    // A snapshot that the OS refuses gives 0, which no live process has.
    os_test_fault(OS_FAULT_SNAPSHOT);
    CN_CHECK(os_thread_count() == 0 && os_test_fault_used(OS_FAULT_SNAPSHOT));
    CN_CHECK(os_thread_count() > 0);
}

#ifdef _WIN32
struct stack_seen {
    void *base;  /* the reservation */
    void *limit; /* the TEB stack limit */
};

static void record_stack_limit(void *arg)
{
    struct stack_seen *seen = arg;
    MEMORY_BASIC_INFORMATION stack = {0};
    CN_ASSERT(VirtualQuery(&stack, &stack, sizeof(stack)) != 0);
    seen->base = stack.AllocationBase;
    seen->limit = ((NT_TIB *)NtCurrentTeb())->StackLimit;
}

CN_TEST(u_os_thread_stack_limit)
{
    // The whole committed stack counts as the thread's own, so an exception raised deep in it is dispatched normally.
    struct stack_seen seen = {0};
    CN_CHECK(os_thread_start(THREAD_INDEX, record_stack_limit, &seen, STACK) == CN_OK);
    os_thread_join(THREAD_INDEX);
    CN_CHECK(seen.base != nullptr && seen.limit == (uint8_t *)seen.base + 4096);
}
#else
struct stack_seen {
    uint8_t *mapped, *local; /* the stack's mapping, a local of the thread */
    uint64_t length;
};

static void record_stack(void *arg)
{
    struct stack_seen *seen = arg;
    uint8_t local = 0;
    seen->local = &local;
    seen->mapped = os_state.threads[THREAD_INDEX].stack;
    seen->length = os_state.threads[THREAD_INDEX].stack_map;
    // In the child, a write to the lowest page, the guard, ends the process.
    if (strcmp(os_test_mode(), "guard") == 0) *(volatile uint8_t *)seen->mapped = 1;
}

CN_TEST(u_os_thread_stack_guard)
{
    // The thread runs on the stack the start mapped, above a guard page that no write passes.
    struct stack_seen seen = {0};
    CN_CHECK(os_thread_start(THREAD_INDEX, record_stack, &seen, STACK) == CN_OK);
    os_thread_join(THREAD_INDEX);
    if (strcmp(os_test_mode(), "guard") == 0) os_test_exit(0);
    CN_CHECK(seen.mapped != nullptr && seen.length >= STACK);
    CN_CHECK(seen.local > seen.mapped + 4096 && seen.local < seen.mapped + seen.length);
    CN_CHECK(os_test_child("u_os_thread_stack_guard", "guard", "") != 0);
}
#endif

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
        os_test_exit(0);
    }
    CN_CHECK(os_test_child("u_os_rank", "rank_lower_latch", "") != 0);
    CN_CHECK(os_test_child("u_os_rank", "rank_park", "") != 0);
    CN_CHECK(os_test_child("u_os_rank", "rank_submit", "") != 0);
    CN_CHECK(os_test_child("u_os_rank", "rank_latch_under_mutex", "") != 0);
    CN_CHECK(os_test_child("u_os_rank", "rank_none", "") == 0);

    // Parent and child latches of one rank, a higher rank after them, and a try acquire toward a lower rank.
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
