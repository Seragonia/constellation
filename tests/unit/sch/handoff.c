/* A worker task and host threads in sch_request_run pass one slab back and forth: a stream, cancels around a
 * handover, a provider error, polls between handovers, a slot dropped while the host holds it, and several hosts. */
#include "sch_internal.h"
#include "sch_test.h"

static const uint8_t from_host[5] = {'g', 'r', 'a', 'p', 'h'};
static const uint8_t to_host[5] = {'n', 'o', 'd', 'e', 's'};

enum handoff_mode {
    HANDOFF_STREAM,
    HANDOFF_EARLY,
    HANDOFF_LATE,
    HANDOFF_DURING,
    HANDOFF_FAILING,
    HANDOFF_STUBBORN,
    HANDOFF_ENDLESS,
};
enum { ENDLESS_HANDOVERS = 300 };

struct handoff_run {
    struct sch *sch;
    struct sch_handoff slot;
    struct sch_owner *owner;
    enum handoff_mode mode;
    uint32_t phase;
    uint32_t provider_calls;
    uint32_t polls;
    uint32_t handed_word;  /* the slot's word while the host holds the slab */
    uint32_t resumed_word; /* and when the cancelled task resumed */
    uint32_t resumed_len;
    uint32_t bytes_after_error;
    bool received;
    bool matched;
    bool ended_in_provider;
    _Atomic uint32_t cancel;
    _Atomic uint32_t never;
    _Atomic uint32_t handed;
    _Atomic uint32_t ended;
};

static enum sch_turn_result stream_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct handoff_run *run = state;
    switch (run->phase++) {
    case 0: *status = sch_handoff(&run->slot, SCH_HANDOFF_FROM_HOST, wait); break;
    case 1:
        run->received = run->slot.len == 5 && memcmp(run->slot.slab.ptr, from_host, 5) == 0;
        memcpy(run->slot.slab.ptr, to_host, 5);
        run->slot.len = 5;
        *status = sch_handoff(&run->slot, SCH_HANDOFF_TO_HOST, wait);
        break;
    default: *status = CN_OK; return SCH_DONE;
    }
    return *status == CN_WAIT ? SCH_WAIT : SCH_DONE;
}

// cppcheck-suppress constParameterCallback ; sch_handoff_fn fixes the signature
static cn_status stream_provider(void *ctx, uint8_t *slab, uint32_t *len)
{
    struct handoff_run *run = ctx;
    if (run->provider_calls++ == 0) {
        memcpy(slab, from_host, 5);
        *len = 5;
    } else {
        run->matched = *len == 5 && memcmp(slab, to_host, 5) == 0;
        *len = 0;
    }
    return CN_OK;
}

/* Hands the slab over (once, or until cancelled for the endless stream), then waits until cancelled. */
static enum sch_turn_result cancelled_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct handoff_run *run = state;
    // A turn that ignores the cancel and keeps handing over gets empty slabs, never the provider again.
    if (run->mode == HANDOFF_STUBBORN) {
        if (run->phase != 0) run->bytes_after_error += run->slot.len;
        if (run->phase++ == 3) {
            *status = CN_OK;
            return SCH_DONE;
        }
        *status = sch_handoff(&run->slot, SCH_HANDOFF_FROM_HOST, wait);
        return SCH_WAIT;
    }
    if (run->mode == HANDOFF_EARLY || sch_cancelled(run->owner)) {
        run->resumed_word = atomic_load_explicit(&run->slot.word, memory_order_acquire);
        run->resumed_len = run->slot.len;
        atomic_store_explicit(&run->ended, 1, memory_order_release);
        *status = CN_ERR_CANCELLED;
        return SCH_DONE;
    }
    if (run->phase++ < (run->mode == HANDOFF_ENDLESS ? ENDLESS_HANDOVERS : 1)) {
        *status = sch_handoff(&run->slot, SCH_HANDOFF_FROM_HOST, wait);
        run->handed_word = wait->value;
        return SCH_WAIT;
    }
    if (run->mode == HANDOFF_ENDLESS) {
        *status = CN_OK;
        return SCH_DONE;
    }
    sch_wait_arm(wait, &run->never, 0);
    return SCH_WAIT;
}

/* During: cancels, then holds the slab 30 ms. Failing: fills the slab and fails. Endless: takes 1 ms per handover. */
// cppcheck-suppress constParameterCallback ; sch_handoff_fn fixes the signature
static cn_status cancel_provider(void *ctx, uint8_t *, uint32_t *len)
{
    struct handoff_run *run = ctx;
    run->provider_calls++;
    *len = 5;
    if (run->mode == HANDOFF_FAILING || run->mode == HANDOFF_STUBBORN) return CN_ERR_IO;
    if (run->mode == HANDOFF_DURING) {
        atomic_store_explicit(&run->cancel, 1, memory_order_release);
        sch_wake(run->sch, &run->cancel);
        sch_test_sleep(30);
        run->ended_in_provider = atomic_load_explicit(&run->ended, memory_order_acquire) != 0;
    }
    if (run->mode == HANDOFF_ENDLESS) sch_test_sleep(1);
    return CN_OK;
}

// cppcheck-suppress constParameterCallback ; sch_poll_fn fixes the signature
static int cancel_at_third_poll(void *ctx)
{
    struct handoff_run *run = ctx;
    return ++run->polls >= 3;
}

static cn_status handoff_case(struct sch_test *test, mem_account account, enum handoff_mode mode,
                              struct handoff_run *run)
{
    *run = (struct handoff_run){.sch = test->sch, .mode = mode};
    if (sch_handoff_init(test->runtime, account, &run->slot) != CN_OK ||
        sch_owner_open(test->sch, SCH_TICKETS_DEFAULT, &run->cancel, &run->owner) != CN_OK)
        return CN_ERR_INTERNAL;
    bool stream = mode == HANDOFF_STREAM, polled = mode == HANDOFF_LATE || mode == HANDOFF_ENDLESS;
    struct sch_request request = {.turn = stream ? stream_turn : cancelled_turn,
                                  .state = run,
                                  .owner = run->owner,
                                  .handoff = &run->slot,
                                  .provider = stream ? stream_provider : cancel_provider,
                                  .provider_ctx = run};
    cn_status status =
        sch_request_run(test->sch, &request, polled ? 5 : 0, polled ? cancel_at_third_poll : nullptr, run);
    sch_owner_close(test->sch, run->owner);
    return status;
}

static cn_status no_provider(void *, uint8_t *, uint32_t *)
{
    return CN_ERR_INTERNAL;
}

/* Hands the slab over once, then ends when woken, noting the word it woke to. */
static enum sch_turn_result dropped_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct handoff_run *run = state;
    if (run->phase++ == 0) {
        *status = sch_handoff(&run->slot, SCH_HANDOFF_FROM_HOST, wait);
        run->handed_word = wait->value;
        atomic_store_explicit(&run->handed, 1, memory_order_release);
        return SCH_WAIT;
    }
    run->resumed_word = atomic_load_explicit(&run->slot.word, memory_order_acquire);
    *status = sch_cancelled(run->owner) ? CN_ERR_CANCELLED : CN_OK;
    atomic_store_explicit(&run->ended, 1, memory_order_release);
    return SCH_DONE;
}

// cppcheck-suppress constParameterCallback ; sch_handoff_fn fixes the signature
static cn_status dropping_provider(void *ctx, uint8_t *, uint32_t *len)
{
    struct handoff_run *run = ctx;
    run->provider_calls++;
    sch_handoff_deinit(run->sch, &run->slot);
    *len = 5;
    return CN_OK;
}

CN_TEST(u_sch_handoff)
{
    static struct handoff_run run;
    struct sch_test test;
    struct sch_handoff spare;
    mem_account account = 0;
    CN_CHECK(sch_test_start(&test, 2) == CN_OK);
    CN_CHECK(mem_account_open(test.runtime, 1, 1, &account) == CN_OK);
    CN_CHECK(handoff_case(&test, account, HANDOFF_STREAM, &run) == CN_OK);
    CN_CHECK(run.received && run.matched && run.provider_calls == 2);
    // The account holds one slab, which the slot has until deinit.
    CN_CHECK(sch_handoff_init(test.runtime, account, &spare) == CN_ERR_NO_GRANT);
    sch_handoff_deinit(test.sch, &spare);
    sch_handoff_deinit(test.sch, &run.slot);

    // A slot deinitialised while handed over keeps its slab until the host takes it, which then returns it.
    struct sch_wait_desc wait = {0};
    CN_CHECK(sch_handoff_init(test.runtime, account, &spare) == CN_OK);
    CN_CHECK(sch_handoff(&spare, SCH_HANDOFF_FROM_HOST, &wait) == CN_WAIT && wait.ignores_cancel);
    sch_handoff_deinit(test.sch, &spare);
    CN_CHECK(spare.slab.ptr != nullptr);
    CN_CHECK(sch_handoff_host(test.sch, &spare, no_provider, nullptr) == CN_ERR_CANCELLED);
    CN_CHECK(sch_handoff_init(test.runtime, account, &spare) == CN_OK);
    sch_handoff_deinit(test.sch, &spare);

    // A slot dropped while its task is parked on it, before the host took the slab, wakes the task.
    struct sch_task *task = nullptr;
    run = (struct handoff_run){.sch = test.sch};
    CN_CHECK(sch_handoff_init(test.runtime, account, &run.slot) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, &run.cancel, &run.owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, run.owner, SCH_CLASS_STATEMENT, dropped_turn, &run, &task) == CN_OK);
    CN_CHECK(sch_test_wait_count(&run.handed, 1));
    sch_test_sleep(20);
    sch_handoff_deinit(test.sch, &run.slot);
    CN_CHECK(sch_test_wait_count(&run.ended, 1) && run.resumed_word != run.handed_word);
    sch_owner_close(test.sch, run.owner);
    CN_CHECK(sch_handoff_host(test.sch, &run.slot, no_provider, nullptr) == CN_ERR_CANCELLED);
    CN_CHECK(sch_handoff_init(test.runtime, account, &spare) == CN_OK);
    sch_handoff_deinit(test.sch, &spare);

    // Dropped while the host's provider runs: the task wakes cancelled, and the host returns the slab afterwards.
    run = (struct handoff_run){.sch = test.sch};
    CN_CHECK(sch_handoff_init(test.runtime, account, &run.slot) == CN_OK);
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, &run.cancel, &run.owner) == CN_OK);
    struct sch_request request = {.turn = dropped_turn,
                                  .state = &run,
                                  .owner = run.owner,
                                  .handoff = &run.slot,
                                  .provider = dropping_provider,
                                  .provider_ctx = &run};
    CN_CHECK(sch_request_run(test.sch, &request, 0, nullptr, nullptr) == CN_ERR_CANCELLED);
    CN_CHECK(run.provider_calls == 1 && run.ended == 1 && run.resumed_word != run.handed_word);
    sch_owner_close(test.sch, run.owner);
    CN_CHECK(sch_handoff_init(test.runtime, account, &spare) == CN_OK);
    sch_handoff_deinit(test.sch, &spare);
    mem_account_close(test.runtime, account);
    sch_test_stop(&test);
}

CN_TEST(u_sch_handoff_cancel)
{
    static struct handoff_run run;
    struct sch_test test;
    mem_account account = 0;
    CN_CHECK(sch_test_start(&test, 2) == CN_OK);
    CN_CHECK(mem_account_open(test.runtime, 1, 1, &account) == CN_OK);

    // Ended before any handover: the slot is closed, so a host that still waits on it returns.
    CN_CHECK(handoff_case(&test, account, HANDOFF_EARLY, &run) == CN_ERR_CANCELLED && run.provider_calls == 0);
    CN_CHECK(sch_handoff_host(test.sch, &run.slot, cancel_provider, &run) == CN_ERR_CANCELLED);
    sch_handoff_deinit(test.sch, &run.slot);

    // Cancelled by the host's poll after the last handover.
    CN_CHECK(handoff_case(&test, account, HANDOFF_LATE, &run) == CN_ERR_CANCELLED && run.provider_calls == 1);
    sch_handoff_deinit(test.sch, &run.slot);

    // A cancel while the host holds the slab ends the task only once the slab is back.
    CN_CHECK(handoff_case(&test, account, HANDOFF_DURING, &run) == CN_ERR_CANCELLED && run.provider_calls == 1);
    CN_CHECK(!run.ended_in_provider && run.resumed_word != run.handed_word);
    CN_CHECK(sch_handoff_host(test.sch, &run.slot, cancel_provider, &run) == CN_ERR_CANCELLED);
    sch_handoff_deinit(test.sch, &run.slot);

    // Polls keep their period while handovers are always pending.
    CN_CHECK(handoff_case(&test, account, HANDOFF_ENDLESS, &run) == CN_ERR_CANCELLED);
    CN_CHECK(run.polls >= 3 && run.provider_calls < ENDLESS_HANDOVERS);
    sch_handoff_deinit(test.sch, &run.slot);

    // After a provider error the task wakes already cancelled, with no bytes: never a short stream.
    for (uint32_t i = 0; i < 200; i++) {
        CN_CHECK(handoff_case(&test, account, HANDOFF_FAILING, &run) == CN_ERR_IO);
        CN_CHECK(run.phase == 1 && run.ended == 1 && run.resumed_len == 0);
        sch_handoff_deinit(test.sch, &run.slot);
    }
    CN_CHECK(handoff_case(&test, account, HANDOFF_STUBBORN, &run) == CN_ERR_IO);
    CN_CHECK(run.provider_calls == 1 && run.phase == 4 && run.bytes_after_error == 0);
    sch_handoff_deinit(test.sch, &run.slot);
    mem_account_close(test.runtime, account);
    sch_test_stop(&test);
}

/* Several hosts stream at once while a canceller thread cancels at random; each request may fail its provider, be
 * cancelled by a poll or drop its slot. */
enum { HOSTS = 4 };

struct host_conn {
    struct sch *sch;
    mem_runtime *runtime;
    mem_account account;
    struct sch_handoff slot;
    struct sch_owner *owner;
    _Atomic uint32_t cancel;
    _Atomic uint32_t in_request;
    uint32_t seed;
    uint32_t handovers_left;
    uint32_t drop_mode; /* 0: none, 1: drop the slot when cancelled, 2: drop it before the end */
    uint32_t fail_at;
    uint32_t provider_calls;
    uint32_t poll_cancel_at;
    uint32_t polls;
    uint32_t handed_word;
    bool failed;
    bool dropped;
    bool random;
    uint32_t requests;
    uint32_t anomalies;
};

static struct {
    _Atomic uint32_t stop;
    struct host_conn conns[HOSTS];
} hosts;

static uint32_t host_random(uint32_t *seed)
{
    *seed ^= *seed << 13;
    *seed ^= *seed >> 17;
    *seed ^= *seed << 5;
    return *seed;
}

static enum sch_turn_result host_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct host_conn *conn = state;
    bool cancelled = sch_cancelled(conn->owner);
    if (!conn->dropped && conn->provider_calls != 0) {
        // The task never runs while the host holds the slab, and a failed provider is seen as a cancel with no bytes.
        conn->anomalies += atomic_load_explicit(&conn->slot.word, memory_order_acquire) == conn->handed_word;
        conn->anomalies += conn->failed && (!cancelled || conn->slot.len != 0);
    }
    if (cancelled) {
        if (conn->drop_mode == 1 && !conn->dropped) sch_handoff_deinit(conn->sch, &conn->slot);
        conn->dropped |= conn->drop_mode == 1;
        *status = CN_ERR_CANCELLED;
        return SCH_DONE;
    }
    if (conn->dropped || conn->handovers_left == 0) {
        if (conn->drop_mode == 2 && !conn->dropped) sch_handoff_deinit(conn->sch, &conn->slot);
        conn->dropped |= conn->drop_mode == 2;
        *status = CN_OK;
        return SCH_DONE;
    }
    conn->handovers_left--;
    conn->slot.len = 16;
    *status = sch_handoff(&conn->slot, (conn->handovers_left & 1) ? SCH_HANDOFF_FROM_HOST : SCH_HANDOFF_TO_HOST, wait);
    conn->handed_word = wait->value;
    return SCH_WAIT;
}

// cppcheck-suppress constParameterCallback ; sch_handoff_fn fixes the signature
static cn_status host_provider(void *ctx, uint8_t *slab, uint32_t *len)
{
    struct host_conn *conn = ctx;
    conn->anomalies += conn->failed;
    uint32_t call = conn->provider_calls++;
    if ((host_random(&conn->seed) & 7) == 0) {
        sch_test_sleep(1);
    }
    memset(slab, (int)call, 16);
    *len = 16;
    conn->failed = call == conn->fail_at;
    return conn->failed ? CN_ERR_IO : CN_OK;
}

// cppcheck-suppress constParameterCallback ; sch_poll_fn fixes the signature
static int host_poll(void *ctx)
{
    struct host_conn *conn = ctx;
    return ++conn->polls == conn->poll_cancel_at;
}

static void host_request(struct host_conn *conn)
{
    uint32_t *seed = &conn->seed;
    atomic_store_explicit(&conn->cancel, 0, memory_order_relaxed);
    if (sch_handoff_init(conn->runtime, conn->account, &conn->slot) != CN_OK ||
        sch_owner_open(conn->sch, SCH_TICKETS_DEFAULT, &conn->cancel, &conn->owner) != CN_OK) {
        conn->anomalies++;
        return;
    }
    uint32_t drop = host_random(seed) % 4;
    conn->handovers_left = conn->random ? host_random(seed) % 5 : 8;
    conn->drop_mode = conn->random && drop >= 2 ? drop - 1 : 0;
    conn->fail_at = conn->random && host_random(seed) % 3 == 0 ? host_random(seed) % 4 : UINT32_MAX;
    conn->poll_cancel_at = conn->random && host_random(seed) % 3 == 0 ? 1 + host_random(seed) % 3 : UINT32_MAX;
    conn->provider_calls = conn->polls = 0;
    conn->failed = conn->dropped = false;
    struct sch_request request = {.turn = host_turn,
                                  .state = conn,
                                  .owner = conn->owner,
                                  .handoff = &conn->slot,
                                  .provider = host_provider,
                                  .provider_ctx = conn};
    atomic_store_explicit(&conn->in_request, 1, memory_order_release);
    cn_status status = sch_request_run(conn->sch, &request, 1, host_poll, conn);
    atomic_store_explicit(&conn->in_request, 0, memory_order_release);
    conn->anomalies += conn->failed != (status == CN_ERR_IO);
    conn->anomalies += !conn->random && status != CN_OK;
    // The slot is closed once the request returns: a host that serves it again returns at once.
    if (!conn->dropped)
        conn->anomalies += sch_handoff_host(conn->sch, &conn->slot, host_provider, conn) != CN_ERR_CANCELLED;
    sch_owner_close(conn->sch, conn->owner);
    sch_handoff_deinit(conn->sch, &conn->slot);
    conn->requests++;
}

static DWORD WINAPI host_main(void *arg)
{
    struct host_conn *conn = arg;
    while (atomic_load_explicit(&hosts.stop, memory_order_acquire) == 0) host_request(conn);
    return 0;
}

static DWORD WINAPI canceller_main(void *arg)
{
    struct sch *sch = arg;
    uint32_t seed = 12345;
    while (atomic_load_explicit(&hosts.stop, memory_order_acquire) == 0) {
        struct host_conn *conn = &hosts.conns[host_random(&seed) % HOSTS];
        if (atomic_load_explicit(&conn->in_request, memory_order_acquire) != 0) {
            atomic_store_explicit(&conn->cancel, 1, memory_order_release);
            sch_wake(sch, &conn->cancel);
        }
        sch_test_sleep(1 + host_random(&seed) % 3);
    }
    return 0;
}

/* Runs the hosts for run_ms; false when a thread did not start or did not finish. */
static bool hosts_run(struct sch_test *test, bool random, uint32_t run_ms)
{
    HANDLE threads[HOSTS + 1] = {nullptr};
    uint32_t started = 0;
    atomic_store_explicit(&hosts.stop, 0, memory_order_relaxed);
    for (uint32_t i = 0; i < HOSTS; i++) {
        struct host_conn *conn = &hosts.conns[i];
        *conn = (struct host_conn){
            .sch = test->sch, .runtime = test->runtime, .seed = 0x9e3779b9u * (i + 1), .random = random};
        if (mem_account_open(test->runtime, 1, 1, &conn->account) != CN_OK) break;
        threads[started] = CreateThread(nullptr, 1 << 20, host_main, conn, 0, nullptr);
        started += threads[started] != nullptr;
    }
    if (random && started == HOSTS) {
        threads[started] = CreateThread(nullptr, 1 << 20, canceller_main, test->sch, 0, nullptr);
        started += threads[started] != nullptr;
    }
    sch_test_sleep(run_ms);
    atomic_store_explicit(&hosts.stop, 1, memory_order_release);
    bool finished = WaitForMultipleObjects(started, threads, TRUE, 20000) == WAIT_OBJECT_0;
    for (uint32_t i = 0; i < started; i++) CloseHandle(threads[i]);
    for (uint32_t i = 0; finished && i < HOSTS; i++) mem_account_close(test->runtime, hosts.conns[i].account);
    return finished && started == HOSTS + (random ? 1 : 0);
}

CN_TEST(u_sch_handoff_hosts)
{
    for (uint32_t n_workers = 2; n_workers <= 3; n_workers++) {
        struct sch_test test;
        CN_CHECK(sch_test_start(&test, n_workers) == CN_OK);
        for (uint32_t random = 0; random < 2; random++) {
            CN_CHECK(hosts_run(&test, random != 0, 1000));
            for (uint32_t i = 0; i < HOSTS; i++) {
                CN_CHECK(hosts.conns[i].requests > 0);
                CN_CHECK(hosts.conns[i].anomalies == 0);
            }
        }
        sch_test_stop(&test);
    }
}
