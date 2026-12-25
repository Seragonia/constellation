/* Workers, closing an owner, stride shares, the pass window, the wake bound, urgent tasks, the background share,
 * cancellation, host requests and their polls, the watchdog, frame waits and housekeeping periods. */
#include "sch_internal.h"
#include "sch_test.h"

struct concurrency {
    _Atomic uint32_t start;
    _Atomic uint32_t running;
    _Atomic uint32_t peak;
    _Atomic uint32_t done;
    uint32_t n_workers;
};

static enum sch_turn_result concurrency_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct concurrency *run = state;
    if (sch_test_held(&run->start, wait)) return SCH_WAIT;
    uint32_t running = atomic_fetch_add_explicit(&run->running, 1, memory_order_acq_rel) + 1;
    uint32_t peak = atomic_load_explicit(&run->peak, memory_order_relaxed);
    while (peak < running && !atomic_compare_exchange_weak_explicit(&run->peak, &peak, running, memory_order_relaxed,
                                                                    memory_order_relaxed)) {
    }
    // Every worker must hold a turn at once before any returns; a scheduler that ran fewer would never get here.
    while (atomic_load_explicit(&run->peak, memory_order_relaxed) < run->n_workers) {
    }
    atomic_fetch_sub_explicit(&run->running, 1, memory_order_acq_rel);
    atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_n_threads)
{
    static const uint32_t worker_counts[] = {1, 3};
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t n_workers = worker_counts[i];
        struct sch_test test;
        static struct concurrency run;
        run = (struct concurrency){.n_workers = n_workers};
        struct sch_owner *owner = nullptr;
        struct sch_task *task = nullptr;
        CN_CHECK(sch_test_start(&test, n_workers) == CN_OK);
        CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
        for (uint32_t j = 0; j < 3 * n_workers; j++)
            CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, concurrency_turn, &run, &task) == CN_OK);
        sch_test_open(test.sch, &run.start);
        sch_test_wait_count(&run.done, 3 * n_workers);
        CN_CHECK(run.peak == n_workers);
        sch_owner_close(test.sch, owner);
        sch_test_stop(&test);
    }
}

CN_TEST(u_sch_fixed_bytes)
{
    // The tables that sch takes from the fixed account are what sch_fixed_bytes reports. The scratch has its own
    // account.
    for (uint32_t n_workers = 1; n_workers <= 8; n_workers += 7) {
        struct sch_test test = {0};
        struct base_error error;
        const struct mem_terms terms = {.fixed_bytes = sch_test_fixed_bytes};
        CN_CHECK(mem_runtime_init(64ull << 20, n_workers, MEM_SCOPE_ENGINE, &terms, &test.runtime, &error) == CN_OK);
        struct mem_stats before, after;
        mem_stats_read(test.runtime, &before);
        CN_CHECK(sch_runtime_start(test.runtime, n_workers, &test.sch) == CN_OK);
        mem_stats_read(test.runtime, &after);
        uint64_t bytes = sch_fixed_bytes(n_workers, mem_statements_max(test.runtime));
        CN_CHECK(bytes % MEM_SLAB_BYTES == 0 && bytes >= 3ull * MEM_SLAB_BYTES);
        CN_CHECK(after.used_slabs[MEM_ACC_FIXED] - before.used_slabs[MEM_ACC_FIXED] == bytes / MEM_SLAB_BYTES);
        CN_CHECK(after.used_slabs[MEM_ACC_FIRST_DYNAMIC] - before.used_slabs[MEM_ACC_FIRST_DYNAMIC] == 2 * n_workers);
        sch_test_stop(&test);
    }
}

/* The task reports its end inside its last turn and keeps running for 30 ms. Closing its owner waits for that turn. */
struct late_end {
    _Atomic uint32_t reported;
    _Atomic uint32_t returning;
};

static enum sch_turn_result late_end_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct late_end *run = state;
    atomic_store_explicit(&run->reported, 1, memory_order_release);
    sch_test_busy(30000000);
    atomic_store_explicit(&run->returning, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_owner_close)
{
    static struct late_end run;
    run = (struct late_end){0};
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, late_end_turn, &run, &task) == CN_OK);
    sch_test_wait_count(&run.reported, 1);
    sch_owner_close(test.sch, owner);
    CN_CHECK(atomic_load_explicit(&run.returning, memory_order_acquire) == 1);
    sch_test_stop(&test);
}

/* Each owner adds its measured turn time. The I/O-bound one reads 4 pages per turn through sch_wait_io_many. */
/* With a constant turn cost, the passes move by known strides: fairness shows in the turn counts whatever the machine
 * load, and the passes drift past half the wrap in a few thousand turns. */
static _Atomic uint64_t pass_turn_cost;
static uint64_t (*measured_turn_cost)(uint64_t, uint32_t);

static uint64_t constant_turn_cost(uint64_t, uint32_t)
{
    return atomic_load_explicit(&pass_turn_cost, memory_order_relaxed);
}

// The constant plus the real charge for the I/O requests of the turn.
static uint64_t constant_io_turn_cost(uint64_t, uint32_t io_requests)
{
    return atomic_load_explicit(&pass_turn_cost, memory_order_relaxed) + measured_turn_cost(0, io_requests);
}

struct share {
    struct sch *sch;
    const struct sch_test_file *pages;
    _Atomic uint32_t *start;
    _Atomic uint32_t *stop;
    _Atomic uint32_t *done;
    uint32_t limit;
    uint32_t turns;
    uint32_t reads;
    bool read_failed;
    os_io reqs[4];
};

static void share_read(struct share *share)
{
    os_io *batch[4];
    for (uint32_t i = 0; i < 4; i++) {
        share->reqs[i] = sch_test_read(share->pages, i, nullptr, nullptr);
        batch[i] = &share->reqs[i];
    }
    if (os_io_submit(batch, 4) != CN_OK) {
        share->read_failed = true;
        return;
    }
    sch_wait_io_many(share->sch, batch, 4);
    for (uint32_t i = 0; i < 4; i++) share->read_failed |= share->reqs[i].status != CN_OK;
    share->reads += 4;
}

static enum sch_turn_result share_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct share *share = state;
    if (share->start != nullptr && sch_test_held(share->start, wait)) return SCH_WAIT;
    if (atomic_load_explicit(share->stop, memory_order_acquire) != 0) {
        atomic_fetch_add_explicit(share->done, 1, memory_order_release);
        *status = CN_OK;
        return SCH_DONE;
    }
    if (share->pages != nullptr && !share->read_failed) share_read(share);
    if (++share->turns == share->limit) atomic_store_explicit(share->stop, 1, memory_order_release);
    return SCH_AGAIN;
}

/* Runs one task per share until the first share reaches its turn limit. False when a task could not start or did not
 * stop. */
static bool share_run(struct sch *sch, struct share **shares, const uint32_t *tickets, uint32_t n)
{
    _Atomic uint32_t *start = shares[0]->start, *stop = shares[0]->stop, *done = shares[0]->done;
    struct sch_owner *owners[3] = {nullptr};
    struct sch_task *task = nullptr;
    uint32_t opened = 0, spawned = 0;
    *start = *stop = *done = 0;
    for (; opened < n && sch_owner_open(sch, tickets[opened], nullptr, &owners[opened]) == CN_OK; opened++)
        if (sch_task_spawn(sch, owners[opened], SCH_CLASS_STATEMENT, share_turn, shares[opened], &task) == CN_OK)
            spawned++;
    if (spawned < n) atomic_store_explicit(stop, 1, memory_order_release);
    sch_test_open(sch, start);
    sch_test_wait_count(done, spawned);
    for (uint32_t i = 0; i < opened; i++) sch_owner_close(sch, owners[i]);
    return spawned == n;
}

// True when part is within 5% of whole / ratio.
static bool share_near(uint32_t part, uint32_t whole, uint32_t ratio)
{
    uint64_t scaled = (uint64_t)part * ratio;
    return scaled * 20 >= (uint64_t)whole * 19 && scaled * 20 <= (uint64_t)whole * 21;
}

CN_TEST(u_sch_stride_fair)
{
    static _Atomic uint32_t start, stop, done;
    static struct share cpu, io_bound, cpu_triple, empty, short_turns;
    static struct sch_test_file pages;
    static const uint32_t tickets[3] = {100, 100, 300}, ticket_gap[2] = {1000, 100};
    struct sch_test test;
    CN_CHECK(sch_test_file_open(&pages, "sch_stride"));
    if (sch_test_start(&test, 1) != CN_OK) {
        sch_test_file_close(&pages);
        CN_CHECK(false);
    }
    measured_turn_cost = sch_turn_cost;
    sch_turn_cost = constant_io_turn_cost;
    // A turn costs 400 us and each read 100 us more, so four reads per turn halve the turns of the I/O-bound owner.
    atomic_store_explicit(&pass_turn_cost, 400000, memory_order_relaxed);
    cpu = (struct share){.sch = test.sch, .start = &start, .stop = &stop, .done = &done, .limit = 300};
    io_bound = (struct share){.sch = test.sch, .pages = &pages, .start = &start, .stop = &stop, .done = &done};
    cpu_triple = (struct share){.sch = test.sch, .start = &start, .stop = &stop, .done = &done};
    bool shared = share_run(test.sch, (struct share *[]){&cpu, &io_bound, &cpu_triple}, tickets, 3);
    // A 1 ns turn still moves the pass of a 1,000-ticket owner, so it gets 10 turns to each one of the 100-ticket
    // owner.
    atomic_store_explicit(&pass_turn_cost, 1, memory_order_relaxed);
    empty = (struct share){.sch = test.sch, .start = &start, .stop = &stop, .done = &done, .limit = 2000};
    short_turns = (struct share){.sch = test.sch, .start = &start, .stop = &stop, .done = &done};
    bool gap_shared = shared && share_run(test.sch, (struct share *[]){&empty, &short_turns}, ticket_gap, 2);
    sch_turn_cost = measured_turn_cost;
    sch_test_stop(&test);
    sch_test_file_close(&pages);
    CN_CHECK(shared && gap_shared);
    CN_CHECK(!io_bound.read_failed && io_bound.reads == 4 * io_bound.turns);
    CN_CHECK(share_near(io_bound.turns, cpu.turns, 2) && share_near(cpu.turns, cpu_triple.turns, 3));
    CN_CHECK(share_near(short_turns.turns, empty.turns, 10));
    CN_CHECK(measured_turn_cost(1000, 4) == 401000);
}

enum { WAKE_OPEN_TURN = 400 };

struct wake_bound {
    struct sch *sch;
    _Atomic uint32_t open;
    _Atomic uint32_t stop;
    _Atomic uint32_t done;
    uint32_t turns;
    uint32_t opened_turn;
    uint32_t first_turn;
};

static enum sch_turn_result bound_end(struct wake_bound *run, cn_status *status)
{
    atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

static enum sch_turn_result bound_background_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct wake_bound *run = state;
    run->turns++;
    if (atomic_load_explicit(&run->stop, memory_order_acquire) != 0) return bound_end(run, status);
    if (run->opened_turn == 0 && run->turns >= WAKE_OPEN_TURN) {
        run->opened_turn = run->turns;
        sch_test_open(run->sch, &run->open);
    }
    return SCH_AGAIN;
}

static enum sch_turn_result bound_busy_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct wake_bound *run = state;
    run->turns++;
    if (atomic_load_explicit(&run->stop, memory_order_acquire) != 0) return bound_end(run, status);
    return SCH_AGAIN;
}

static enum sch_turn_result bound_woken_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct wake_bound *run = state;
    run->turns++;
    if (sch_test_held(&run->open, wait)) return SCH_WAIT;
    run->first_turn = run->turns;
    atomic_store_explicit(&run->stop, 1, memory_order_release);
    return bound_end(run, status);
}

CN_TEST(u_sch_wake_bound)
{
    static struct wake_bound run;
    static sch_turn_fn *const turns[3] = {bound_woken_turn, bound_busy_turn, bound_background_turn};
    static const uint32_t tickets[3] = {SCH_TICKETS_DEFAULT, SCH_TICKETS_DEFAULT, SCH_TICKETS_MIN};
    static const uint8_t classes[3] = {SCH_CLASS_STATEMENT, SCH_CLASS_STATEMENT, SCH_CLASS_BACKGROUND_JOB};
    struct sch_test test;
    struct sch_owner *owners[3] = {nullptr};
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    run = (struct wake_bound){.sch = test.sch};
    // 1 ms turns, counted rather than measured, so the passes move the same way however busy the machine is.
    uint64_t (*measured_cost)(uint64_t, uint32_t) = sch_turn_cost;
    sch_turn_cost = constant_turn_cost;
    atomic_store_explicit(&pass_turn_cost, 1000000, memory_order_relaxed);
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(sch_owner_open(test.sch, tickets[i], nullptr, &owners[i]) == CN_OK);
        CN_CHECK(sch_task_spawn(test.sch, owners[i], classes[i], turns[i], &run, &task) == CN_OK);
    }
    sch_test_wait_count(&run.done, 3);
    for (uint32_t i = 0; i < 3; i++) sch_owner_close(test.sch, owners[i]);
    sch_test_stop(&test);
    sch_turn_cost = measured_cost;
    CN_CHECK(run.opened_turn != 0 && run.first_turn - run.opened_turn <= 3 * 8);
}

enum { SLEEPER_WAKE_TURN = 30720, SLEEPER_TURNS_MAX = SLEEPER_WAKE_TURN + 1000, RUNAWAY_TURNS = 4000 };
enum { LONG_TURN_TURNS_MAX = SLEEPER_WAKE_TURN + 2000 };

/* A 10-ticket owner runs virtual time 3/4 of the wrap past a sleeping owner, then wakes it. */
struct sleeper_run {
    struct sch *sch;
    _Atomic uint32_t wake;
    _Atomic uint32_t done;
    uint32_t busy_turns;
    uint32_t turns_before_sleeper;
    bool sleeper_ran;
};

static enum sch_turn_result sleeper_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct sleeper_run *run = state;
    if (sch_test_held(&run->wake, wait)) return SCH_WAIT;
    run->turns_before_sleeper = run->busy_turns - SLEEPER_WAKE_TURN;
    run->sleeper_ran = true;
    atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

static enum sch_turn_result drifting_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct sleeper_run *run = state;
    if (++run->busy_turns == SLEEPER_WAKE_TURN) sch_test_open(run->sch, &run->wake);
    if (!run->sleeper_ran && run->busy_turns < SLEEPER_TURNS_MAX) return SCH_AGAIN;
    atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

/* A 10-ticket background owner next to a 1,000-ticket one: every forced pick runs its pass further ahead. */
struct runaway_run {
    _Atomic uint32_t done;
    bool ran[2];
    uint32_t turns; /* once both owners ran, since the first may run alone until the second is spawned */
    uint32_t background_turns;
    uint32_t since[2]; /* turns since the foreground (0) and the background (1) owner last ran */
    uint32_t longest_wait[2];
};

static enum sch_turn_result runaway_turn(struct runaway_run *run, uint32_t self, cn_status *status)
{
    run->ran[self] = true;
    if (!run->ran[1 - self]) return SCH_AGAIN;
    if (run->turns == RUNAWAY_TURNS) {
        atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
        *status = CN_OK;
        return SCH_DONE;
    }
    run->turns++;
    run->background_turns += self;
    run->since[self] = 0;
    if (++run->since[1 - self] > run->longest_wait[1 - self]) run->longest_wait[1 - self] = run->since[1 - self];
    return SCH_AGAIN;
}

static enum sch_turn_result runaway_foreground_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    return runaway_turn(state, 0, status);
}

static enum sch_turn_result runaway_background_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    return runaway_turn(state, 1, status);
}

/* Spawns one task per owner at N = 1, with *sch set first, and waits for both to end. False when one did not. */
static bool pass_pair_run(sch_turn_fn *const turns[2], const uint32_t tickets[2], const uint8_t classes[2], void *state,
                          _Atomic uint32_t *done, struct sch **sch)
{
    struct sch_test test;
    struct sch_owner *owners[2] = {nullptr};
    struct sch_task *task = nullptr;
    bool ended = sch_test_start(&test, 1) == CN_OK;
    *sch = test.sch;
    for (uint32_t i = 0; i < 2 && ended; i++)
        ended = sch_owner_open(test.sch, tickets[i], nullptr, &owners[i]) == CN_OK &&
                sch_task_spawn(test.sch, owners[i], classes[i], turns[i], state, &task) == CN_OK;
    if (ended) sch_test_wait_count(done, 2);
    for (uint32_t i = 0; i < 2 && ended; i++) sch_owner_close(test.sch, owners[i]);
    sch_test_stop(&test);
    return ended;
}

/* At N = 2, one turn of a 100-ticket owner lasts while a 10-ticket owner's two tasks run virtual time 3/4 of the wrap
 * past it; then the turns get cheap, so a lead read wrongly would starve the long-turn owner for 655,360 turns. A
 * worker calls the cost hook under run_lock at each turn end and picks its next task in that same hold, so the log of
 * turn ends from the long turn's return on is the order of the picks. */
struct long_turn_run {
    _Atomic uint32_t busy_turns;
    _Atomic uint32_t done;
    _Atomic uint32_t long_turn_over; /* 1 once the long turn returned, 2 once the next one ran */
    _Atomic uint32_t workers_seen;
    uint32_t ends; /* under run_lock, as is the log */
    struct turn_end {
        uint8_t worker;
        bool long_task;
    } end_log[LONG_TURN_TURNS_MAX + 4];
};

static struct long_turn_run *long_turn_state;
static thread_local uint8_t worker_tag; /* 1 + the order of the worker's first turn end */
static thread_local bool long_turn_ending;

static uint64_t long_turn_cost(uint64_t turn_ns, uint32_t io_requests)
{
    struct long_turn_run *run = long_turn_state;
    if (worker_tag == 0)
        worker_tag = (uint8_t)(atomic_fetch_add_explicit(&run->workers_seen, 1, memory_order_relaxed) + 1);
    bool long_task = long_turn_ending;
    long_turn_ending = false;
    if ((run->ends > 0 || long_task) && run->ends < LONG_TURN_TURNS_MAX + 4)
        run->end_log[run->ends++] = (struct turn_end){.worker = worker_tag, .long_task = long_task};
    return constant_turn_cost(turn_ns, io_requests);
}

/* The picks that went to another task while the long-turn task waited: the long task's worker picked it right after
 * its last turn end before the long task's next one. */
static uint32_t long_turn_passed_over(const struct long_turn_run *run)
{
    uint32_t next = 1;
    while (next < run->ends && !run->end_log[next].long_task) next++;
    if (next >= run->ends) return UINT32_MAX;
    uint32_t pick = next - 1;
    while (pick > 0 && run->end_log[pick].worker != run->end_log[next].worker) pick--;
    return run->end_log[pick].worker == run->end_log[next].worker ? pick : UINT32_MAX;
}

static enum sch_turn_result long_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct long_turn_run *run = state;
    if (atomic_load_explicit(&run->long_turn_over, memory_order_acquire) == 0) {
        while (atomic_load_explicit(&run->busy_turns, memory_order_acquire) < SLEEPER_WAKE_TURN) {
        }
        atomic_store_explicit(&pass_turn_cost, 1ull << 20, memory_order_relaxed);
        atomic_store_explicit(&run->long_turn_over, 1, memory_order_release);
        long_turn_ending = true;
        return SCH_AGAIN;
    }
    atomic_store_explicit(&run->long_turn_over, 2, memory_order_release);
    long_turn_ending = true;
    atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

static enum sch_turn_result long_turn_busy(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct long_turn_run *run = state;
    uint32_t turns = atomic_fetch_add_explicit(&run->busy_turns, 1, memory_order_acq_rel) + 1;
    if (atomic_load_explicit(&run->long_turn_over, memory_order_acquire) != 2 && turns < LONG_TURN_TURNS_MAX)
        return SCH_AGAIN;
    atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

/* False when a task did not start or end. */
static bool long_turn_run(struct long_turn_run *run)
{
    struct sch_test test;
    struct sch_owner *owners[2] = {nullptr};
    struct sch_task *task = nullptr;
    long_turn_state = run;
    bool ended = sch_test_start(&test, 2) == CN_OK &&
                 sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owners[0]) == CN_OK &&
                 sch_owner_open(test.sch, SCH_TICKETS_MIN, nullptr, &owners[1]) == CN_OK &&
                 sch_task_spawn(test.sch, owners[0], SCH_CLASS_STATEMENT, long_turn, run, &task) == CN_OK;
    for (uint32_t i = 0; i < 2 && ended; i++)
        ended = sch_task_spawn(test.sch, owners[1], SCH_CLASS_STATEMENT, long_turn_busy, run, &task) == CN_OK;
    if (ended) sch_test_wait_count(&run->done, 3);
    for (uint32_t i = 0; i < 2 && ended; i++) sch_owner_close(test.sch, owners[i]);
    sch_test_stop(&test);
    return ended;
}

CN_TEST(u_sch_pass_window)
{
    static struct sleeper_run sleeper;
    static struct runaway_run runaway;
    static struct long_turn_run long_run;
    static sch_turn_fn *const sleeper_turns[2] = {sleeper_turn, drifting_turn};
    static sch_turn_fn *const runaway_turns[2] = {runaway_foreground_turn, runaway_background_turn};
    static const uint32_t sleeper_tickets[2] = {SCH_TICKETS_DEFAULT, SCH_TICKETS_MIN};
    static const uint32_t runaway_tickets[2] = {SCH_TICKETS_MAX, SCH_TICKETS_MIN};
    static const uint8_t sleeper_classes[2] = {SCH_CLASS_STATEMENT, SCH_CLASS_STATEMENT};
    static const uint8_t runaway_classes[2] = {SCH_CLASS_STATEMENT, SCH_CLASS_BACKGROUND_JOB};
    struct sch *sch = nullptr;
    uint64_t (*measured_cost)(uint64_t, uint32_t) = sch_turn_cost;
    sch_turn_cost = constant_turn_cost;
    sleeper = (struct sleeper_run){0};
    runaway = (struct runaway_run){0};
    memset(&long_run, 0, sizeof long_run);
    atomic_store_explicit(&pass_turn_cost, 1ull << 36, memory_order_relaxed);
    bool sleeper_ended =
        pass_pair_run(sleeper_turns, sleeper_tickets, sleeper_classes, &sleeper, &sleeper.done, &sleeper.sch);
    // A cost whose stride would overflow 64 bits, then a background lead that would pass the window in 10 picks.
    atomic_store_explicit(&pass_turn_cost, 1ull << 48, memory_order_relaxed);
    bool runaway_ended = pass_pair_run(runaway_turns, runaway_tickets, runaway_classes, &runaway, &runaway.done, &sch);
    atomic_store_explicit(&pass_turn_cost, 1ull << 36, memory_order_relaxed);
    sch_turn_cost = long_turn_cost;
    bool long_turn_ended = long_turn_run(&long_run);
    sch_turn_cost = measured_cost;
    // Invariant 4: each runnable owner gets a turn within owners x 8 turns.
    CN_CHECK(sleeper_ended && sleeper.sleeper_ran && sleeper.turns_before_sleeper <= 2 * 8);
    CN_CHECK(runaway_ended && runaway.longest_wait[0] <= 2 * 8 && runaway.longest_wait[1] <= 8);
    // At 10 tickets against 1,000, the background owner gets its forced share and no more.
    CN_CHECK(runaway.background_turns <= RUNAWAY_TURNS / 8 + 1);
    // A lead read wrongly would pass it over 655,360 times.
    CN_CHECK(long_turn_ended && long_turn_passed_over(&long_run) <= 2 * 8);
}

/* A task marked urgent runs before the turns already queued. A turn of the other task of its owner wakes it. */
struct urgent_run {
    struct sch *sch;
    _Atomic uint32_t go;
    _Atomic uint32_t done;
    uint32_t turns;
    uint32_t turns_after_wake;
    bool woken;
    bool urgent_ran;
};

static enum sch_turn_result urgent_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct urgent_run *run = state;
    if (sch_test_held(&run->go, wait)) return SCH_WAIT;
    run->urgent_ran = true;
    atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

static enum sch_turn_result queued_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct urgent_run *run = state;
    if (run->urgent_ran) {
        atomic_fetch_add_explicit(&run->done, 1, memory_order_release);
        *status = CN_OK;
        return SCH_DONE;
    }
    run->turns_after_wake += run->woken;
    if (++run->turns == 10) {
        sch_test_open(run->sch, &run->go);
        run->woken = true;
    }
    sch_test_busy(1000000);
    return SCH_AGAIN;
}

CN_TEST(u_sch_urgent)
{
    static struct urgent_run run;
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *urgent = nullptr, *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    run = (struct urgent_run){.sch = test.sch};
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, urgent_turn, &run, &urgent) == CN_OK);
    sch_task_set_urgent(test.sch, urgent);
    for (uint32_t i = 0; i < 2; i++)
        CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, queued_turn, &run, &task) == CN_OK);
    sch_test_wait_count(&run.done, 3);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
    // Without the mark, the other task, queued first, would take one more turn.
    CN_CHECK(run.urgent_ran && run.turns_after_wake == 0);
}

enum { SHARE_TURNS = 400 };

struct turn_log {
    _Atomic uint32_t start;
    _Atomic uint32_t done;
    uint32_t turns;
    uint8_t classes[SHARE_TURNS];
};

static enum sch_turn_result logged_turn(struct turn_log *log, uint8_t task_class, struct sch_wait_desc *wait,
                                        cn_status *status)
{
    if (sch_test_held(&log->start, wait)) return SCH_WAIT;
    if (log->turns == SHARE_TURNS) {
        atomic_fetch_add_explicit(&log->done, 1, memory_order_release);
        *status = CN_OK;
        return SCH_DONE;
    }
    log->classes[log->turns++] = task_class;
    return SCH_AGAIN;
}

static enum sch_turn_result foreground_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    return logged_turn(state, SCH_CLASS_STATEMENT, wait, status);
}

static enum sch_turn_result background_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    return logged_turn(state, SCH_CLASS_BACKGROUND_JOB, wait, status);
}

CN_TEST(u_sch_background_share)
{
    static struct turn_log log;
    log = (struct turn_log){0};
    struct sch_test test;
    struct sch_owner *statement = nullptr, *background = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    // 20 us turns, counted rather than measured, so a turn the OS delays does not move the passes.
    uint64_t (*measured_cost)(uint64_t, uint32_t) = sch_turn_cost;
    sch_turn_cost = constant_turn_cost;
    atomic_store_explicit(&pass_turn_cost, 20000, memory_order_relaxed);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_MAX, nullptr, &statement) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_MIN, nullptr, &background) == CN_OK);
    for (uint32_t i = 0; i < 2; i++)
        CN_CHECK(sch_task_spawn(test.sch, statement, SCH_CLASS_STATEMENT, foreground_turn, &log, &task) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, background, SCH_CLASS_BACKGROUND_JOB, background_turn, &log, &task) == CN_OK);
    sch_test_open(test.sch, &log.start);
    sch_test_wait_count(&log.done, 3);
    sch_owner_close(test.sch, statement);
    sch_owner_close(test.sch, background);
    sch_test_stop(&test);
    sch_turn_cost = measured_cost;
    uint32_t since_background = 0, background_turns = 0;
    for (uint32_t i = 0; i < SHARE_TURNS; i++) {
        since_background = log.classes[i] == SCH_CLASS_BACKGROUND_JOB ? 0 : since_background + 1;
        background_turns += log.classes[i] == SCH_CLASS_BACKGROUND_JOB;
        CN_CHECK(since_background < 8);
    }
    // At 1,000 tickets against 10, the stride alone would give the background about 4 turns (not 50).
    CN_CHECK(background_turns >= SHARE_TURNS / 8 && background_turns < SHARE_TURNS / 4);
}

struct cancel_run {
    struct sch_owner *owner;
    _Atomic uint32_t never;
    _Atomic uint32_t cancelled;
    _Atomic bool on_worker;
};

static enum sch_turn_result cancellable_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct cancel_run *run = state;
    atomic_store_explicit(&run->on_worker, sch_on_worker(), memory_order_relaxed);
    if (!sch_cancelled(run->owner)) {
        sch_wait_arm(wait, &run->never, 0);
        return SCH_WAIT;
    }
    atomic_fetch_add_explicit(&run->cancelled, 1, memory_order_release);
    *status = CN_ERR_CANCELLED;
    return SCH_DONE;
}

struct commit_wait {
    _Atomic uint32_t acknowledged;
    _Atomic uint32_t turns;
};

static enum sch_turn_result commit_wait_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct commit_wait *run = state;
    if (sch_test_held(&run->acknowledged, wait)) {
        atomic_fetch_add_explicit(&run->turns, 1, memory_order_release);
        return SCH_WAIT;
    }
    *status = CN_OK;
    atomic_fetch_add_explicit(&run->turns, 1, memory_order_release);
    return SCH_DONE;
}

static enum sch_turn_result empty_turn(void *, struct sch_wait_desc *, cn_status *status)
{
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_cancel_full_queue)
{
    static _Atomic uint32_t cancel;
    static struct cancel_run run;
    cancel = 0;
    run = (struct cancel_run){0};
    struct sch_test test;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, &cancel, &run.owner) == CN_OK);
    uint32_t spawned = 0;
    cn_status status = CN_OK;
    while ((status = sch_task_spawn(test.sch, run.owner, SCH_CLASS_STATEMENT, cancellable_turn, &run, &task)) == CN_OK)
        spawned++;
    CN_CHECK(status == CN_ERR_BUSY && task == nullptr);
    CN_CHECK(spawned >= 4 * 4 + 4 + 32);
    // The cancel takes no slot: the flag and one wake reach every parked task of the owner.
    atomic_store_explicit(&cancel, 1, memory_order_release);
    sch_wake(test.sch, &cancel);
    sch_test_wait_count(&run.cancelled, spawned);
    CN_CHECK(sch_task_spawn(test.sch, run.owner, SCH_CLASS_STATEMENT, cancellable_turn, &run, &task) == CN_OK);
    sch_test_wait_count(&run.cancelled, spawned + 1);
    sch_owner_close(test.sch, run.owner);

    // A task that keeps waiting after the cancel woke it, as a commit already queued does, stays parked.
    static _Atomic uint32_t commit_cancel;
    static struct commit_wait commit;
    commit_cancel = 0;
    commit = (struct commit_wait){0};
    struct sch_owner *owner = nullptr;
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, &commit_cancel, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, commit_wait_turn, &commit, &task) == CN_OK);
    sch_test_wait_count(&commit.turns, 1);
    atomic_store_explicit(&commit_cancel, 1, memory_order_release);
    sch_wake(test.sch, &commit_cancel);
    sch_test_wait_count(&commit.turns, 2);
    // Invariant 4: had the cancel left it runnable, it would get a turn among these 2 x 8 picks of the only worker.
    struct sch_owner *other = nullptr;
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &other) == CN_OK);
    for (uint32_t i = 0; i < 2 * 8; i++) {
        struct sch_request request = {.turn = empty_turn, .owner = other};
        CN_CHECK(sch_request_run(test.sch, &request, 0, nullptr, nullptr) == CN_OK);
    }
    sch_owner_close(test.sch, other);
    CN_CHECK(commit.turns == 2);
    sch_test_open(test.sch, &commit.acknowledged);
    sch_test_wait_count(&commit.turns, 3);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
}

/* before[i] is read before the scheduler can start turn i: at the spawn, then as turn i - 1 returns. */
struct housekeeping {
    uint64_t before[3];
    uint64_t starts[3];
    uint32_t turns;
    _Atomic uint32_t done;
};

static enum sch_turn_result housekeeping_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct housekeeping *run = state;
    run->starts[run->turns++] = os_now_monotonic_ns();
    if (run->turns < 3) {
        run->before[run->turns] = os_now_monotonic_ns();
        return SCH_AGAIN;
    }
    atomic_store_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_housekeeping_period)
{
    static struct housekeeping run;
    run = (struct housekeeping){0};
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    run.before[0] = os_now_monotonic_ns();
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_HOUSEKEEPING, housekeeping_turn, &run, &task) == CN_OK);
    sch_test_wait_count(&run.done, 1);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
    // A turn is due 100 ms after the previous one started, which was no earlier than before[i - 1].
    for (uint32_t i = 1; i < 3; i++) {
        CN_CHECK(run.starts[i] - run.before[i - 1] >= 100000000);
        CN_CHECK(!cn_test_timed() || run.starts[i] - run.starts[i - 1] < 1000000000);
    }
}

struct counted_turns {
    uint32_t turns;
};

static enum sch_turn_result three_turns(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct counted_turns *run = state;
    if (++run->turns < 3) return SCH_AGAIN;
    *status = CN_ERR_CANCELLED;
    return SCH_DONE;
}

static uint32_t cancel_at_third_poll(void *ctx)
{
    uint32_t *polls = ctx;
    return ++*polls == 3 ? 1 : 0;
}

CN_TEST(u_sch_request_run)
{
    static struct counted_turns run;
    run = (struct counted_turns){0};
    struct sch_test test;
    struct sch_request request = {.turn = three_turns, .state = &run};
    CN_CHECK(sch_test_start(&test, 2) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &request.owner) == CN_OK);
    // The host parks until the last turn of the task, then gets the status that this turn set.
    CN_CHECK(sch_request_run(test.sch, &request, 0, nullptr, nullptr) == CN_ERR_CANCELLED);
    CN_CHECK(run.turns == 3);
    sch_owner_close(test.sch, request.owner);

    // The host polls every 5 ms. The third answer cancels the waiting task, which then ends. The word's call sequence
    // above bit 0 is no cancel, and the cancel keeps it.
    static _Atomic uint32_t cancel;
    static struct cancel_run waiting;
    cancel = 7u << 1;
    waiting = (struct cancel_run){0};
    uint32_t polls = 0;
    struct sch_request cancelled = {.turn = cancellable_turn, .state = &waiting};
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, &cancel, &cancelled.owner) == CN_OK);
    waiting.owner = cancelled.owner;
    CN_CHECK(sch_request_run(test.sch, &cancelled, 5, cancel_at_third_poll, &polls) == CN_ERR_CANCELLED);
    CN_CHECK(polls >= 3 && waiting.cancelled == 1 && cancel == ((7u << 1) | 1));
    CN_CHECK(waiting.on_worker && !sch_on_worker());
    sch_owner_close(test.sch, cancelled.owner);
    sch_test_stop(&test);
}

struct frame_wait {
    struct sch *sch;
    _Atomic uint32_t frame;
    _Atomic uint32_t waiting;
    _Atomic uint32_t done;
    uint64_t parked_before_ns;
    uint64_t parked_ns;
};

static enum sch_turn_result frame_wait_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct frame_wait *run = state;
    uint32_t io_requests = 0;
    sch_turn_waits(run->sch, &run->parked_before_ns, &io_requests);
    atomic_store_explicit(&run->waiting, 1, memory_order_release);
    sch_wait_frame(run->sch, &run->frame, 1, 0);
    sch_turn_waits(run->sch, &run->parked_ns, &io_requests);
    atomic_store_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_turn_waits)
{
    static struct frame_wait frame;
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    frame = (struct frame_wait){.sch = test.sch};
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, frame_wait_turn, &frame, &task) == CN_OK);
    sch_test_wait_count(&frame.waiting, 1);
    sch_test_sleep(60);
    atomic_store_explicit(&frame.frame, 1, memory_order_release);
    os_io_wake(0);
    sch_test_wait_count(&frame.done, 1);
    CN_CHECK(frame.parked_before_ns == 0 && frame.parked_ns != 0);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
}

struct scratch_check {
    struct sch *sch;
    bool distinct;
    uint32_t slots[64];
};

static void mark_slot(void *state, uint32_t index)
{
    struct scratch_check *check = state;
    check->slots[index]++;
}

static enum sch_turn_result scratch_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct scratch_check *check = state;
    for (uint32_t i = 0; i < 100; i++) sch_parallel(check->sch, 64, mark_slot, check);
    mem_slab expression = sch_worker_scratch(check->sch, SCH_SCRATCH_EXPRESSION);
    mem_slab decode = sch_worker_scratch(check->sch, SCH_SCRATCH_DECODE);
    check->distinct = expression.ptr != nullptr && decode.ptr != nullptr && expression.ptr != decode.ptr;
    if (check->distinct) {
        memset(expression.ptr, 1, MEM_SLAB_BYTES);
        memset(decode.ptr, 2, MEM_SLAB_BYTES);
    }
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_worker_scratch)
{
    static struct scratch_check check;
    check = (struct scratch_check){0};
    struct sch_test test;
    struct sch_request request = {.turn = scratch_turn, .state = &check};
    CN_CHECK(sch_test_start(&test, 2) == CN_OK);
    check.sch = test.sch;
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &request.owner) == CN_OK);
    CN_CHECK(sch_request_run(test.sch, &request, 0, nullptr, nullptr) == CN_OK && check.distinct);
    for (uint32_t i = 0; i < 64; i++) CN_CHECK(check.slots[i] == 100);
    sch_owner_close(test.sch, request.owner);
    sch_test_stop(&test);
}

/* A prefetch handler sets the state bit of the frame, and the turn serves completions until it does. */
struct frame_read {
    struct sch *sch;
    os_io req;
    _Atomic uint32_t frame;
    _Atomic uint32_t done;
    cn_status status;
    bool loaded;
};

static void frame_read_complete(os_io *req)
{
    struct frame_read *read = req->owner;
    atomic_fetch_or_explicit(&read->frame, 1, memory_order_release);
}

static enum sch_turn_result frame_read_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct frame_read *read = state;
    os_io *batch = &read->req;
    read->status = os_io_submit(&batch, 1);
    if (read->status == CN_OK) {
        sch_wait_frame(read->sch, &read->frame, 1, 0);
        read->loaded = (atomic_load_explicit(&read->frame, memory_order_acquire) & 1) != 0;
        sch_wait_io(read->sch, &read->req);
        read->status = read->req.status;
    }
    atomic_store_explicit(&read->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_wait_frame)
{
    static struct sch_test_file pages;
    static struct frame_read read;
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_file_open(&pages, "sch_frame"));
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    read = (struct frame_read){.sch = test.sch, .req = sch_test_read(&pages, 0, frame_read_complete, &read)};
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, frame_read_turn, &read, &task) == CN_OK);
    sch_test_wait_count(&read.done, 1);
    CN_CHECK(read.status == CN_OK && read.loaded);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
    sch_test_file_close(&pages);
}

/* A word that changes without sch_wake, as the admission word does, still wakes a polled wait, under b_sch within
 * milliseconds. */
struct polled_run {
    _Atomic uint32_t word;
    _Atomic uint32_t armed;
    _Atomic uint32_t done;
    uint64_t resumed;
};

static enum sch_turn_result polled_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct polled_run *run = state;
    if (atomic_load_explicit(&run->word, memory_order_acquire) == 0) {
        sch_wait_arm_polled(wait, &run->word, 0);
        atomic_store_explicit(&run->armed, wait->polled, memory_order_release);
        return SCH_WAIT;
    }
    run->resumed = os_now_monotonic_ns();
    atomic_store_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_polled_wait)
{
    static struct polled_run run;
    run = (struct polled_run){0};
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 2) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, polled_turn, &run, &task) == CN_OK);
    sch_test_wait_count(&run.armed, 1);
    uint64_t changed = os_now_monotonic_ns();
    atomic_store_explicit(&run.word, 1, memory_order_release);
    sch_test_wait_count(&run.done, 1);
    CN_CHECK(!cn_test_timed() || run.resumed - changed < 200000000);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
}

/* A wait with a deadline on a word nobody changes resumes at the deadline; one whose word is woken resumes then. */
struct until_run {
    _Atomic uint32_t word;
    _Atomic uint32_t armed;
    _Atomic uint32_t done;
    uint64_t due;
    uint64_t resumed;
};

static enum sch_turn_result until_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct until_run *run = state;
    if (atomic_load_explicit(&run->armed, memory_order_acquire) == 0) {
        sch_wait_arm_until(wait, &run->word, 0, run->due);
        atomic_store_explicit(&run->armed, 1, memory_order_release);
        return SCH_WAIT;
    }
    run->resumed = os_now_monotonic_ns();
    atomic_store_explicit(&run->done, 1, memory_order_release);
    *status = CN_OK;
    return SCH_DONE;
}

CN_TEST(u_sch_wait_until)
{
    static struct until_run run;
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    run = (struct until_run){.due = os_now_monotonic_ns() + 50000000};
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_CHECKPOINT, until_turn, &run, &task) == CN_OK);
    sch_test_wait_count(&run.done, 1);
    CN_CHECK(run.resumed >= run.due && atomic_load(&run.word) == 0);
    // An hour away: only the wake can end it.
    run = (struct until_run){.due = os_now_monotonic_ns() + 3600ull * 1000000000};
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_CHECKPOINT, until_turn, &run, &task) == CN_OK);
    sch_test_wait_count(&run.armed, 1);
    atomic_store_explicit(&run.word, 1, memory_order_release);
    sch_wake(test.sch, &run.word);
    sch_test_wait_count(&run.done, 1);
    CN_CHECK(run.resumed < run.due);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
}
