/* Simulated threads: schedules, parking on simulated time, mutex handoff, wake tokens and seed replay. */
#include "sim_test.h"

struct shared {
    os_mutex mutex;
    _Atomic uint32_t word;
    char log[16];
    uint32_t used;
};

static void append_thrice(struct shared *state, char mark)
{
    for (uint32_t i = 0; i < 3; i++) {
        os_mutex_lock(&state->mutex);
        state->log[state->used++] = mark;
        os_mutex_unlock(&state->mutex);
    }
}

static void writer_a(void *arg)
{
    append_thrice(arg, 'A');
}

static void writer_b(void *arg)
{
    append_thrice(arg, 'B');
}

/* Two writers under one schedule; returns the log they leave. */
static bool run_writers(const uint8_t *points, uint32_t n, char log[16])
{
    os_sim_reset(12);
    os_sim_schedule(points, n);
    static struct shared state;
    state = (struct shared){0};
    os_mutex_init(&state.mutex, OS_RANK_RUN_QUEUE);
    if (os_thread_start(0, writer_a, &state, 262144) != CN_OK) return false;
    if (os_thread_start(1, writer_b, &state, 262144) != CN_OK) return false;
    bool counted = os_thread_count() == 3;
    os_thread_join(0);
    os_thread_join(1);
    os_mutex_deinit(&state.mutex);
    memcpy(log, state.log, 16);
    return counted && os_thread_count() == 1 && state.used == 6;
}

static void park_until_set(void *arg)
{
    struct shared *state = arg;
    while (atomic_load_explicit(&state->word, memory_order_acquire) == 0) os_park(&state->word, 0, UINT32_MAX);
    state->used = os_thread_slot();
}

static void collect_once(void *arg)
{
    struct shared *state = arg;
    os_io *done = nullptr;
    state->used = os_io_collect(&done, 1, UINT32_MAX) + 100;
}

CN_TEST(u_os_sim_threads)
{
    char quiet[16], busy[16], again[16];
    uint8_t never[64] = {0}, always[64];
    memset(always, 1, sizeof(always));
    // Without switches each writer runs until it ends; switching at every point interleaves them, the same way twice.
    CN_CHECK(run_writers(never, sizeof(never), quiet) && memcmp(quiet, "AAABBB", 6) == 0);
    CN_CHECK(run_writers(always, sizeof(always), busy) && memcmp(busy, "AAABBB", 6) != 0);
    CN_CHECK(run_writers(always, sizeof(always), again) && memcmp(busy, again, 6) == 0);
    CN_CHECK(os_thread_slot() == OS_THREAD_HOST);

    // A timed park alone moves the simulated clock by its timeout, unless it wakes for no reason, as a real one may.
    os_sim_reset(13);
    static struct shared state;
    state = (struct shared){0};
    uint32_t timed_out = 0, spurious = 0;
    for (uint32_t i = 0; i < 64; i++) {
        uint64_t start = os_now_monotonic_ns();
        os_park(&state.word, 0, 50);
        uint64_t waited = os_now_monotonic_ns() - start;
        timed_out += waited >= 50000000;
        spurious += waited < 50000000;
    }
    CN_CHECK(timed_out > 0 && spurious > 0);
    CN_CHECK(os_thread_start(5, park_until_set, &state, 262144) == CN_OK);
    os_park(&state.word, 0, 10); // lets the thread run and park
    atomic_store_explicit(&state.word, 1, memory_order_release);
    os_unpark_all(&state.word);
    os_thread_join(5);
    CN_CHECK(state.used == 5);

    // A wake token ends a collect that has nothing to wait for.
    state.used = 0;
    CN_CHECK(os_thread_start(6, collect_once, &state, 262144) == CN_OK);
    os_park(&state.word, 1, 10);
    os_io_wake(0);
    os_thread_join(6);
    CN_CHECK(state.used == 100);
    CN_CHECK(os_io_queue_depth() == 32);

    // Taking a latch is a switch point, so another thread can run between a latch word and the code it guards.
    os_sim_reset(15);
    uint8_t switch_now[1] = {1};
    state = (struct shared){0};
    os_mutex_init(&state.mutex, OS_RANK_RUN_QUEUE);
    CN_CHECK(os_thread_start(0, writer_a, &state, 262144) == CN_OK);
    os_sim_schedule(switch_now, 1);
    os_rank_enter(OS_RANK_TREE_LATCH, true);
    CN_CHECK(state.used > 0);
    os_rank_leave(OS_RANK_TREE_LATCH);
    os_thread_join(0);
    os_mutex_deinit(&state.mutex);

    // Latches nest within a rank and show in the held set.
    os_rank_enter(OS_RANK_TREE_LATCH, true);
    os_rank_enter(OS_RANK_TREE_LATCH, true);
    os_rank_leave(OS_RANK_TREE_LATCH);
    CN_CHECK(os_rank_held() == 1u << OS_RANK_TREE_LATCH);
    os_rank_leave(OS_RANK_TREE_LATCH);
    CN_CHECK(os_rank_held() == 0);
}

// cppcheck-suppress constParameterCallback ; os_thread_start fixes the entry signature
static void spin(void *arg)
{
    const volatile uint32_t *flag = arg;
    while (*flag == 0) {
    }
}

CN_TEST(u_os_sim_budget)
{
    const char *mode = sim_test_mode();
    if (mode[0] != 0) {
        os_sim_reset(14);
        static volatile uint32_t never_set;
        if (strcmp(mode, "stall") == 0) {
            os_sim_budget(UINT64_MAX, 200);
            if (os_thread_start(0, spin, (void *)&never_set, 262144) != CN_OK) ExitProcess(2);
            os_thread_join(0); // traps: the spinning thread holds the baton without an os call
        }
        os_sim_budget(1000, 10000);
        uint32_t calls = strcmp(mode, "steps") == 0 ? 2000 : 100;
        for (uint32_t i = 0; i < calls; i++) (void)os_now_monotonic_ns();
        ExitProcess(0);
    }
    CN_CHECK(sim_test_child("u_os_sim_budget", "stall") != 0);
    CN_CHECK(sim_test_child("u_os_sim_budget", "steps") != 0);
    CN_CHECK(sim_test_child("u_os_sim_budget", "within") == 0);
}

struct workload {
    os_file *file;
    uint8_t *slab;
};

// cppcheck-suppress constParameterCallback ; os_thread_start fixes the entry signature
static void io_worker(void *arg)
{
    const struct workload *work = arg;
    for (size_t i = 0; i < 4; i++) {
        uint8_t random_byte = 0;
        if (os_random(&random_byte, 1) != CN_OK) return;
        memset(work->slab + i * 4096, random_byte, 4096);
        os_io req = {.file = work->file,
                     .offset = (uint64_t)i * 4096,
                     .buf = work->slab + i * 4096,
                     .len = 4096,
                     .op = OS_IO_WRITE};
        os_io *batch = &req, *done = nullptr;
        if (os_io_submit(&batch, 1) != CN_OK) return;
        while (atomic_load_explicit(&req.done, memory_order_acquire) == 0)
            if (os_io_collect(&done, 1, 5) == 0) os_park(&req.done, 0, 1);
    }
}

/* A run with two writing threads, random bytes and a crash; returns its trace hash. */
static uint64_t replay(uint64_t seed, uint64_t *content)
{
    os_sim_reset(seed);
    *content = 0;
    uint8_t *slab = sim_test_slab();
    os_file *file = sim_test_open("C:\\replay.db", true);
    // The durable name survives the crash; the unsynced writes are what the crash picks from.
    bool verified = false;
    if (slab == nullptr || file == nullptr || os_file_create_durable(file, "C:\\replay.db", &verified) != CN_OK)
        return 0;
    struct workload first = {file, slab}, second = {file, slab + 32768};
    if (os_thread_start(0, io_worker, &first, 262144) != CN_OK) return 0;
    if (os_thread_start(1, io_worker, &second, 262144) != CN_OK) return 0;
    os_thread_join(0);
    os_thread_join(1);
    os_sim_crash(OS_SIM_CRASH_RANDOM, seed);
    os_file_close(file);
    uint32_t got = 0;
    // The crash may cut the file on any sector, so it is read back buffered.
    if (os_file_open("C:\\replay.db", OS_READ, &file, nullptr) != CN_OK) return 0;
    if (os_file_read_at(file, 0, slab, 16384, &got) != CN_OK) return 0;
    for (uint32_t i = 0; i < got; i += 512) *content = *content * 31 + slab[i];
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
    return os_sim_trace_hash();
}

CN_TEST(u_os_sim_determinism)
{
    uint64_t content = 0, content_again = 0, content_other = 0;
    uint64_t trace = replay(42, &content);
    CN_CHECK(trace != 0 && trace == replay(42, &content_again) && content == content_again);
    CN_CHECK(replay(43, &content_other) != trace);
    uint8_t first[8], second[8];
    os_sim_reset(7);
    CN_CHECK(os_random(first, 8) == CN_OK && os_now_wall_ns() > 1767225600000000000ull);
    os_sim_reset(7);
    CN_CHECK(os_random(second, 8) == CN_OK && memcmp(first, second, 8) == 0);
}

/* Starts writer_a, then runs call with the schedule points; returns how many marks the writer left by then. */
static uint32_t marks_after(void (*call)(void), const uint8_t *points, uint32_t n)
{
    os_sim_reset(20);
    static struct shared state;
    state = (struct shared){0};
    os_mutex_init(&state.mutex, OS_RANK_RUN_QUEUE);
    if (os_thread_start(0, writer_a, &state, 262144) != CN_OK) return UINT32_MAX;
    os_sim_schedule(points, n);
    call();
    uint32_t marks = state.used;
    os_thread_join(0);
    os_mutex_deinit(&state.mutex);
    return marks;
}

static void latch_round_trip(void)
{
    os_rank_enter(OS_RANK_TREE_LATCH, true);
    os_rank_leave(OS_RANK_TREE_LATCH);
}

static void clock_read(void)
{
    (void)os_now_monotonic_ns();
}

CN_TEST(u_os_sim_switch_points)
{
    // Leaving a latch and reading the clock are switch points too: here the enter runs on and the leave switches.
    const uint8_t enter_then_leave[2] = {0, 1}, now[1] = {1};
    CN_CHECK(marks_after(latch_round_trip, enter_then_leave, 2) == 3);
    CN_CHECK(marks_after(clock_read, now, 1) == 3);
}

CN_TEST(u_os_sim_collect_early)
{
    // A collect may return 0 before its timeout with no completion and no wake token, as an alerted real one does.
    os_sim_reset(21);
    uint32_t early = 0;
    os_io *done = nullptr;
    for (uint32_t i = 0; i < 64; i++) {
        uint64_t start = os_now_monotonic_ns();
        CN_CHECK(os_io_collect(&done, 1, 50) == 0);
        early += os_now_monotonic_ns() - start < 50000000;
    }
    CN_CHECK(early > 0 && early < 64);
}

CN_TEST(u_os_sim_collect_late)
{
    // A collect with a timeout may end with requests still in flight, which later collects return; one collect takes
    // at most 64 completions, as from the real port.
    os_sim_reset(23);
    uint8_t *slab = sim_test_slab();
    os_file *file = sim_test_open("C:\\late.db", true);
    CN_CHECK(slab != nullptr && file != nullptr);
    static os_io reqs[100];
    static os_io *batch[100], *done[128];
    for (uint32_t i = 0; i < 100; i++) {
        reqs[i] = (os_io){.file = file, .offset = (uint64_t)i * 4096, .buf = slab, .len = 4096, .op = OS_IO_WRITE};
        batch[i] = &reqs[i];
    }
    CN_CHECK(os_io_submit(batch, 100) == CN_OK);
    uint32_t got = 0, late = 0, most = 0;
    for (uint32_t tries = 0; got < 100 && tries < 1000; tries++) {
        uint32_t n = os_io_collect(done, 128, 50);
        late += n == 0;
        most = n > most ? n : most;
        got += n;
    }
    CN_CHECK(got == 100 && late > 0 && most <= 64);
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
}

CN_TEST(u_os_sim_wall_jumps)
{
    // The wall clock is set back and forth now and then, while the monotonic one only moves forward.
    os_sim_reset(24);
    uint32_t back = 0, ahead = 0;
    uint64_t wall = os_now_wall_ns(), mono = os_now_monotonic_ns();
    for (uint32_t i = 0; i < 4096; i++) {
        uint64_t next_wall = os_now_wall_ns(), next_mono = os_now_monotonic_ns();
        CN_CHECK(next_mono > mono);
        back += next_wall < wall;
        ahead += next_wall > wall + 1000000000;
        wall = next_wall;
        mono = next_mono;
    }
    CN_CHECK(back > 0 && ahead > 0);
}

static void lock_and_mark(void *arg)
{
    struct shared *state = arg;
    os_mutex_lock(&state->mutex);
    state->log[state->used++] = 'B';
    os_mutex_unlock(&state->mutex);
}

/* The host holds the mutex while a worker blocks on it, then unlocks it and locks it again at once. The first two
 * points start the worker and let it block; the third is the relock's switch point, the first at which the woken
 * worker can run, and a fourth the host's next unlock. Writes the order the two took the mutex in. */
static bool relock_order(const uint8_t *points, uint32_t n, char order[2])
{
    os_sim_reset(22);
    static struct shared state;
    state = (struct shared){0};
    os_mutex_init(&state.mutex, OS_RANK_RUN_QUEUE);
    os_mutex_lock(&state.mutex);
    if (os_thread_start(0, lock_and_mark, &state, 262144) != CN_OK) return false;
    // The clock read switches to the worker, which runs on until it blocks on the held mutex.
    os_sim_schedule(points, n);
    (void)os_now_monotonic_ns();
    os_mutex_unlock(&state.mutex);
    os_mutex_lock(&state.mutex);
    state.log[state.used++] = 'H';
    os_mutex_unlock(&state.mutex);
    os_thread_join(0);
    os_mutex_deinit(&state.mutex);
    memcpy(order, state.log, 2);
    return state.used == 2;
}

CN_TEST(u_os_sim_mutex_barging)
{
    // As with an SRW lock, an unlock hands the mutex to nobody: the woken waiter retries, and the unlocker may take
    // it back first.
    // A woken waiter that runs while the host holds the mutex again blocks again.
    char order[2];
    const uint8_t host_first[3] = {1, 0, 0}, worker_first[3] = {1, 0, 1}, woken_meanwhile[4] = {1, 0, 0, 1};
    CN_CHECK(relock_order(host_first, 3, order) && memcmp(order, "HB", 2) == 0);
    CN_CHECK(relock_order(worker_first, 3, order) && memcmp(order, "BH", 2) == 0);
    CN_CHECK(relock_order(woken_meanwhile, 4, order) && memcmp(order, "HB", 2) == 0);
}
