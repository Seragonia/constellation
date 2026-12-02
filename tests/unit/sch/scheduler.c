/* Workers, stride shares, the background share, cancellation with a full task table and housekeeping periods. */
#include "sch_test.h"

struct concurrency {
    _Atomic uint32_t start;
    _Atomic uint32_t running;
    _Atomic uint32_t peak;
    _Atomic uint32_t done;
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
    sch_test_busy(20000000);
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
        run = (struct concurrency){0};
        struct sch_owner *owner = nullptr;
        struct sch_task *task = nullptr;
        CN_CHECK(sch_test_start(&test, n_workers) == CN_OK);
        CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
        for (uint32_t j = 0; j < 3 * n_workers; j++)
            CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, concurrency_turn, &run, &task) == CN_OK);
        sch_test_open(test.sch, &run.start);
        CN_CHECK(sch_test_wait_count(&run.done, 3 * n_workers));
        CN_CHECK(run.peak == n_workers);
        sch_owner_close(test.sch, owner);
        sch_test_stop(&test);
    }
}

/* Each owner's turns add their measured time; the I/O-bound one waits most of its turn. */
struct share {
    _Atomic uint32_t *start;
    _Atomic uint32_t *stop;
    _Atomic uint32_t *done;
    uint64_t busy_ns;
    uint64_t wait_ms;
    uint64_t turn_ns;
};

static enum sch_turn_result share_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct share *share = state;
    if (sch_test_held(share->start, wait)) return SCH_WAIT;
    if (atomic_load_explicit(share->stop, memory_order_acquire) != 0) {
        atomic_fetch_add_explicit(share->done, 1, memory_order_release);
        *status = CN_OK;
        return SCH_DONE;
    }
    uint64_t begin = os_now_monotonic_ns();
    if (share->wait_ms != 0) {
        _Atomic uint32_t never = 0;
        os_park(&never, 0, (uint32_t)share->wait_ms);
    }
    sch_test_busy(share->busy_ns);
    share->turn_ns += os_now_monotonic_ns() - begin;
    return SCH_AGAIN;
}

CN_TEST(u_sch_stride_fair)
{
    static _Atomic uint32_t start, stop, done;
    static struct share cpu, io_bound, cpu_triple;
    static const uint32_t tickets[3] = {100, 100, 300};
    struct share *shares[3] = {&cpu, &io_bound, &cpu_triple};
    start = stop = done = 0;
    cpu = (struct share){.start = &start, .stop = &stop, .done = &done, .busy_ns = 200000};
    io_bound = (struct share){.start = &start, .stop = &stop, .done = &done, .wait_ms = 2, .busy_ns = 20000};
    cpu_triple = cpu;
    struct sch_test test;
    struct sch_owner *owners[3] = {nullptr};
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(sch_owner_open(test.sch, tickets[i], nullptr, &owners[i]) == CN_OK);
        CN_CHECK(sch_task_spawn(test.sch, owners[i], SCH_CLASS_STATEMENT, share_turn, shares[i], &task) == CN_OK);
    }
    sch_test_open(test.sch, &start);
    _Atomic uint32_t pause = 0;
    os_park(&pause, 0, 1500);
    atomic_store_explicit(&stop, 1, memory_order_release);
    CN_CHECK(sch_test_wait_count(&done, 3));
    for (uint32_t i = 0; i < 3; i++) sch_owner_close(test.sch, owners[i]);
    sch_test_stop(&test);
    // Equal tickets get equal time whatever the turn waits on; three times the tickets get three times the time.
    CN_CHECK(io_bound.turn_ns * 2 > cpu.turn_ns && cpu.turn_ns * 2 > io_bound.turn_ns);
    CN_CHECK(cpu_triple.turn_ns > 2 * cpu.turn_ns && cpu_triple.turn_ns < 4 * cpu.turn_ns);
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
    sch_test_busy(20000);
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
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_MAX, nullptr, &statement) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_MIN, nullptr, &background) == CN_OK);
    for (uint32_t i = 0; i < 2; i++)
        CN_CHECK(sch_task_spawn(test.sch, statement, SCH_CLASS_STATEMENT, foreground_turn, &log, &task) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, background, SCH_CLASS_BACKGROUND_JOB, background_turn, &log, &task) == CN_OK);
    sch_test_open(test.sch, &log.start);
    CN_CHECK(sch_test_wait_count(&log.done, 3));
    sch_owner_close(test.sch, statement);
    sch_owner_close(test.sch, background);
    sch_test_stop(&test);
    uint32_t since_background = 0, background_turns = 0;
    for (uint32_t i = 0; i < SHARE_TURNS; i++) {
        since_background = log.classes[i] == SCH_CLASS_BACKGROUND_JOB ? 0 : since_background + 1;
        background_turns += log.classes[i] == SCH_CLASS_BACKGROUND_JOB;
        CN_CHECK(since_background < 8);
    }
    // At 1,000 tickets against 10 the stride alone would give the background about 4 turns, not 50.
    CN_CHECK(background_turns >= SHARE_TURNS / 8 && background_turns < SHARE_TURNS / 4);
}

struct cancel_run {
    struct sch_owner *owner;
    _Atomic uint32_t never;
    _Atomic uint32_t cancelled;
};

static enum sch_turn_result cancellable_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct cancel_run *run = state;
    if (!sch_cancelled(run->owner)) {
        sch_wait_arm(wait, &run->never, 0);
        return SCH_WAIT;
    }
    atomic_fetch_add_explicit(&run->cancelled, 1, memory_order_release);
    *status = CN_ERR_CANCELLED;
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
    CN_CHECK(sch_test_wait_count(&run.cancelled, spawned));
    CN_CHECK(sch_task_spawn(test.sch, run.owner, SCH_CLASS_STATEMENT, cancellable_turn, &run, &task) == CN_OK);
    CN_CHECK(sch_test_wait_count(&run.cancelled, spawned + 1));
    sch_owner_close(test.sch, run.owner);
    sch_test_stop(&test);
}

struct housekeeping {
    uint64_t starts[3];
    uint32_t turns;
    _Atomic uint32_t done;
};

static enum sch_turn_result housekeeping_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct housekeeping *run = state;
    run->starts[run->turns++] = os_now_monotonic_ns();
    if (run->turns < 3) return SCH_AGAIN;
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
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_HOUSEKEEPING, housekeeping_turn, &run, &task) == CN_OK);
    CN_CHECK(sch_test_wait_count(&run.done, 1));
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
    for (uint32_t i = 1; i < 3; i++) {
        uint64_t period = run.starts[i] - run.starts[i - 1];
        CN_CHECK(period >= 100000000 && period < 1000000000);
    }
}

struct counted_turns {
    uint32_t turns;
    uint32_t overrun_ms;
};

static enum sch_turn_result three_turns(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct counted_turns *run = state;
    sch_test_busy((uint64_t)run->overrun_ms * 1000000);
    if (++run->turns < 3) return SCH_AGAIN;
    *status = CN_ERR_CANCELLED;
    return SCH_DONE;
}

CN_TEST(u_sch_request_run)
{
    static struct counted_turns run;
    run = (struct counted_turns){0};
    struct sch_test test;
    struct sch_request request = {.turn = three_turns, .state = &run};
    CN_CHECK(sch_test_start(&test, 2) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &request.owner) == CN_OK);
    // The host parks until the task's last turn, then gets the status that turn set.
    CN_CHECK(sch_request_run(test.sch, &request) == CN_ERR_CANCELLED);
    CN_CHECK(run.turns == 3 && request.done == 1);
    sch_owner_close(test.sch, request.owner);
    sch_test_stop(&test);
}

CN_TEST(u_sch_turn_watchdog)
{
    static struct counted_turns run;
    run = (struct counted_turns){.overrun_ms = 60};
    struct sch_test test;
    struct sch_request request = {.turn = three_turns, .state = &run};
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &request.owner) == CN_OK);
    CN_CHECK(sch_request_run(test.sch, &request) == CN_ERR_CANCELLED);
    CN_CHECK(sch_turn_overruns(test.sch, SCH_CLASS_STATEMENT) == 3);
    CN_CHECK(sch_turn_overruns(test.sch, SCH_CLASS_COMPILE) == 0);
    sch_owner_close(test.sch, request.owner);
    sch_test_stop(&test);
}

struct scratch_check {
    struct sch *sch;
    bool distinct;
};

static enum sch_turn_result scratch_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct scratch_check *check = state;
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
    CN_CHECK(sch_request_run(test.sch, &request) == CN_OK && check.distinct);
    sch_owner_close(test.sch, request.owner);
    sch_test_stop(&test);
}
