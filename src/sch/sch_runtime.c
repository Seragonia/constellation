/* Workers, owners and tasks: stride scheduling over runnable owners under one run-queue mutex, and the I/O waits. */
#include "sch_internal.h"

enum : uint32_t {
    SCH_WORKERS_MAX = 64,
    SCH_BACKGROUND_EVERY = 8,
    SCH_CLASSES = SCH_CLASS_HOUSEKEEPING + 1,
    SCH_COLLECT_BATCH = 64,
    SCH_OWNERS_EXTRA = 16,
    SCH_TIMEOUT_NONE = UINT32_MAX,
    SCH_NS_PER_MS = 1000000,
    SCH_POLL_NS = SCH_NS_PER_MS,
    SCH_HOUSEKEEPING_NS = 100 * SCH_NS_PER_MS,
    SCH_OVERRUN_NS = 50 * SCH_NS_PER_MS,
    SCH_IO_COST_NS = 100000,
    SCH_PASS_SHIFT = 16,
};

/* Passes start just below the wrap, as Linux jiffies do, so every run crosses it; they are compared by difference,
 * which holds only while every stored pass stays at most SCH_PASS_WINDOW ahead of virtual time. */
enum : uint64_t { SCH_PASS_START = ~0ull << 32, SCH_PASS_WINDOW = 1ull << 52 };

struct sch_task {
    sch_turn_fn *turn;
    void *state;
    struct sch_owner *owner;
    struct sch_task *next; /* in its owner's run queue, the urgent queue, the parked or the polled list */
    struct sch_wait_desc wait;
    uint64_t due_ns; /* a housekeeping task waits for this time instead of a word */
    struct sch_request *request;
    cn_status status;
    uint8_t task_class;
    bool urgent;
    bool cancel_woken;
};
static_assert(sizeof(struct sch_task) == 72);

struct sch_owner {
    uint64_t pass;
    _Atomic uint32_t *cancel;
    struct sch_task *run_head;
    struct sch_task *run_tail;
    struct sch_owner *next_runnable;
    _Atomic uint32_t tickets;
    _Atomic uint32_t task_count; /* changed under run_lock; sch_owner_close parks on it */
};
static_assert(sizeof(struct sch_owner) == 48);

/* Only its own thread touches the turn counters. */
struct sch_worker {
    alignas(64) struct sch *sch;
    mem_slab scratch[2];
    uint64_t turn_parked_ns;
    uint32_t index;
    uint32_t turn_io_requests;
    uint32_t open_edits;
};
static_assert(sizeof(struct sch_worker) == 64);

struct sch_loop {
    void (*piece)(void *, uint32_t);
    void *ctx;
    uint32_t next;
    uint32_t count;
    _Atomic uint32_t active;
};

/* Every field below run_lock is guarded by it. */
struct sch {
    mem_runtime *runtime;
    mem_slab slab;
    uint32_t n_workers;
    uint32_t started_workers;
    mem_account scratch_account;   /* the workers' scratch: the 2 x N slabs of mem's floor, which no fixed table owns */
    _Atomic uint32_t collector;    /* 1 while one thread is inside os_io_collect */
    _Atomic uint32_t io_event;     /* bumped each time the collector returns or gives up its role */
    _Atomic uint64_t idle_workers; /* changed under run_lock, read by an idle worker that collects */
    os_mutex run_lock;
    mem_pool task_pool;
    mem_pool owner_pool;
    struct sch_owner *runnable;
    struct sch_loop *loop;
    struct sch_task *urgent_head;
    struct sch_task *urgent_tail;
    struct sch_task *parked; /* tasks that sch_wake makes runnable */
    struct sch_task *polled; /* polled waits and housekeeping timers */
    uint64_t poll_due_ns;
    uint64_t virtual_time;
    uint32_t since_background;
    uint32_t overruns[SCH_CLASSES];
    bool stopping;
    struct sch_worker workers[SCH_WORKERS_MAX];
};
static_assert(sizeof(struct sch) <= MEM_SLAB_BYTES);

static_assert(SCH_CLASS_CHECKPOINT > SCH_CLASS_COMMIT_LEADER && SCH_CLASS_HOUSEKEEPING > SCH_CLASS_CHECKPOINT);

static bool sch_is_background(uint8_t task_class)
{
    return task_class >= SCH_CLASS_CHECKPOINT;
}

static bool sch_pass_before(uint64_t pass, uint64_t other)
{
    return (int64_t)(pass - other) < 0;
}

static struct sch_worker *sch_this_worker(struct sch *sch)
{
    uint32_t slot = os_thread_slot();
    CN_ASSERT(slot < sch->n_workers);
    return &sch->workers[slot];
}

/* One thread at a time collects, and every other waiter parks on io_event, which the collector bumps whenever it
 * returns; so no completion or wake token is taken by a thread that would sleep on it. */
static bool sch_collector_take(struct sch *sch)
{
    uint32_t free_role = 0;
    return atomic_compare_exchange_strong_explicit(&sch->collector, &free_role, 1, memory_order_acquire,
                                                   memory_order_relaxed);
}

static void sch_collector_give(struct sch *sch)
{
    atomic_store_explicit(&sch->collector, 0, memory_order_release);
    atomic_fetch_add_explicit(&sch->io_event, 1, memory_order_release);
    os_unpark_all(&sch->io_event);
}

static void sch_collect(struct sch *sch, uint32_t timeout_ms)
{
    // os_io_collect runs each request's handler and publishes its done word; nothing is left to do here.
    os_io *done[SCH_COLLECT_BATCH];
    (void)os_io_collect(done, SCH_COLLECT_BATCH, timeout_ms);
    sch_collector_give(sch);
}

/* Serves completions while (*word & mask) == value, collecting itself when nobody else does. The time spent here is
 * not the turn's own, so the watchdog leaves it out. */
static void sch_serve_while(struct sch *sch, const _Atomic uint32_t *word, uint32_t mask, uint32_t value)
{
    CN_ASSERT(os_rank_held() == 0);
    struct sch_worker *worker = sch_this_worker(sch);
    uint64_t begin = os_now_monotonic_ns();
    for (;;) {
        uint32_t event = atomic_load_explicit(&sch->io_event, memory_order_acquire);
        if ((atomic_load_explicit(word, memory_order_acquire) & mask) != value) break;
        if (!sch_collector_take(sch)) {
            os_park(&sch->io_event, event, SCH_TIMEOUT_NONE);
            continue;
        }
        // The previous collector may have finished this wait just before giving up the role.
        if ((atomic_load_explicit(word, memory_order_acquire) & mask) == value)
            sch_collect(sch, SCH_TIMEOUT_NONE);
        else
            sch_collector_give(sch);
    }
    worker->turn_parked_ns += os_now_monotonic_ns() - begin;
}

/* Hands one idle worker a wake token; the token may reach another collector, which then wakes it through io_event. */
static void sch_post_wake_token(struct sch *sch)
{
    uint64_t idle = atomic_load_explicit(&sch->idle_workers, memory_order_relaxed);
    if (idle == 0) return;
    uint32_t index = (uint32_t)__builtin_ctzll(idle);
    atomic_fetch_and_explicit(&sch->idle_workers, ~(1ull << index), memory_order_acq_rel);
    os_io_wake(index);
}

void sch_parallel(struct sch *sch, uint32_t count, void (*piece)(void *, uint32_t), void *ctx)
{
    if (sch != nullptr && count > 1 && atomic_load_explicit(&sch->idle_workers, memory_order_relaxed)) {
        os_mutex_lock(&sch->run_lock);
        if (sch->loop == nullptr) {
            struct sch_loop loop = {.piece = piece, .ctx = ctx, .count = count};
            sch->loop = &loop;
            for (uint32_t i = 1; i < count && i < sch->n_workers; i++) sch_post_wake_token(sch);
            while (loop.next < count) {
                uint32_t index = loop.next++;
                os_mutex_unlock(&sch->run_lock);
                piece(ctx, index);
                os_mutex_lock(&sch->run_lock);
            }
            sch->loop = nullptr;
            // Only already executing callbacks remain. Never wait for a worker to become available.
            uint32_t active;
            while ((active = atomic_load_explicit(&loop.active, memory_order_acquire)) != 0) {
                os_mutex_unlock(&sch->run_lock);
                os_park(&loop.active, active, SCH_TIMEOUT_NONE);
                os_mutex_lock(&sch->run_lock);
            }
            os_mutex_unlock(&sch->run_lock);
            return;
        }
        os_mutex_unlock(&sch->run_lock);
    }
    for (uint32_t i = 0; i < count; i++) piece(ctx, i);
}

static void sch_make_runnable(struct sch *sch, struct sch_task *task)
{
    task->next = nullptr;
    if (task->urgent || task->task_class == SCH_CLASS_COMMIT_LEADER) {
        if (sch->urgent_tail != nullptr)
            sch->urgent_tail->next = task;
        else
            sch->urgent_head = task;
        sch->urgent_tail = task;
    } else {
        struct sch_owner *owner = task->owner;
        if (owner->run_head == nullptr) {
            // An owner that slept does not bank the passes it missed. Unsigned, so a pass left behind by more than half
            // the wrap, which a signed difference would read as ahead, is caught too.
            if (owner->pass - sch->virtual_time > SCH_PASS_WINDOW) owner->pass = sch->virtual_time;
            owner->run_head = task;
            owner->next_runnable = sch->runnable;
            sch->runnable = owner;
        } else {
            owner->run_tail->next = task;
        }
        owner->run_tail = task;
    }
    sch_post_wake_token(sch);
}

/* The urgent queue first; otherwise the runnable owner with the smallest pass, or the smallest background one when
 * the last 7 turns were all foreground. Virtual time follows the smallest pass, so a background pick never moves it. */
static struct sch_task *sch_pick(struct sch *sch)
{
    struct sch_task *task = sch->urgent_head;
    if (task != nullptr) {
        sch->urgent_head = task->next;
        if (sch->urgent_head == nullptr) sch->urgent_tail = nullptr;
        return task;
    }
    bool want_background = sch->since_background + 1 >= SCH_BACKGROUND_EVERY;
    struct sch_owner **best = nullptr, **best_background = nullptr;
    // shortcut: linear scan of the runnable owners, a heap if X12 shows the scan.
    for (struct sch_owner **link = &sch->runnable; *link != nullptr; link = &(*link)->next_runnable) {
        const struct sch_owner *owner = *link;
        if (best == nullptr || sch_pass_before(owner->pass, (*best)->pass)) best = link;
        if (want_background && sch_is_background(owner->run_head->task_class) &&
            (best_background == nullptr || sch_pass_before(owner->pass, (*best_background)->pass)))
            best_background = link;
    }
    if (best == nullptr) return nullptr;
    if (sch_pass_before(sch->virtual_time, (*best)->pass)) sch->virtual_time = (*best)->pass;
    if (best_background != nullptr) best = best_background;
    struct sch_owner *owner = *best;
    task = owner->run_head;
    owner->run_head = task->next;
    if (owner->run_head == nullptr) {
        owner->run_tail = nullptr;
        *best = owner->next_runnable;
    }
    if (sch_is_background(task->task_class))
        sch->since_background = 0;
    else if (sch->since_background < SCH_BACKGROUND_EVERY)
        sch->since_background++;
    return task;
}

/* Rechecks the polled list, then sets when it is due again: in 1 ms while a word is polled, else the next timer. */
static void sch_poll(struct sch *sch, uint64_t now)
{
    uint64_t due = UINT64_MAX;
    for (struct sch_task **link = &sch->polled; *link != nullptr;) {
        struct sch_task *task = *link;
        const struct sch_wait_desc *wait = &task->wait;
        bool ready = wait->word == nullptr ? now >= task->due_ns
                                           : atomic_load_explicit(wait->word, memory_order_acquire) != wait->value;
        if (ready) {
            *link = task->next;
            sch_make_runnable(sch, task);
            continue;
        }
        uint64_t task_due = wait->word == nullptr ? task->due_ns : now + SCH_POLL_NS;
        if (task_due < due) due = task_due;
        link = &task->next;
    }
    sch->poll_due_ns = due;
}

/* The cancel word wakes each task once, and never one whose wait the cancel does not end. */
static bool sch_cancel_wakes(const struct sch_task *task)
{
    return !task->cancel_woken && !task->wait.ignores_cancel && sch_cancelled(task->owner);
}

/* A word that changed, or a cancel that found the task still running, makes it runnable at once. */
static void sch_park(struct sch *sch, struct sch_task *task, uint64_t now)
{
    const struct sch_wait_desc *wait = &task->wait;
    if (wait->word != nullptr) {
        bool cancel = sch_cancel_wakes(task);
        if (cancel || atomic_load_explicit(wait->word, memory_order_acquire) != wait->value) {
            task->cancel_woken |= cancel;
            sch_make_runnable(sch, task);
            return;
        }
    }
    struct sch_task **list = wait->word == nullptr || wait->polled ? &sch->polled : &sch->parked;
    task->next = *list;
    *list = task;
    if (list == &sch->polled) {
        uint64_t due = wait->word == nullptr ? task->due_ns : now + SCH_POLL_NS;
        if (due < sch->poll_due_ns) sch->poll_due_ns = due;
    }
}

static void sch_request_finish(struct sch_request *request, cn_status status)
{
    request->status = status;
    // The last write to the request: the host may return as soon as it sees the bit.
    atomic_fetch_or_explicit(&request->host_word, SCH_REQUEST_DONE, memory_order_release);
    os_unpark_all(&request->host_word);
}

/* A turn's measured time plus 100 us per I/O request, so an I/O-heavy owner cannot crowd out a CPU-bound one. */
static uint64_t sch_turn_cost_measured(uint64_t turn_ns, uint32_t io_requests)
{
    return turn_ns + (uint64_t)io_requests * SCH_IO_COST_NS;
}

uint64_t (*sch_turn_cost)(uint64_t turn_ns, uint32_t io_requests) = sch_turn_cost_measured;

static void sch_turn_end(struct sch *sch, struct sch_task *task, enum sch_turn_result result, uint64_t start,
                         uint64_t end, const struct sch_worker *worker)
{
    struct sch_owner *owner = task->owner;
    // Fixed point, so a short turn of a many-ticket owner still costs something; capped, so a stride fits the window.
    uint64_t turn_cost = sch_turn_cost(end - start, worker->turn_io_requests);
    if (turn_cost > SCH_PASS_WINDOW >> SCH_PASS_SHIFT) turn_cost = SCH_PASS_WINDOW >> SCH_PASS_SHIFT;
    uint64_t stride = (turn_cost << SCH_PASS_SHIFT) / atomic_load_explicit(&owner->tickets, memory_order_relaxed);
    // Unsigned: a pass left behind during a long turn starts at virtual time, and forced background picks, which run an
    // owner ahead without bound, stop at the window's edge.
    if (owner->pass - sch->virtual_time > SCH_PASS_WINDOW) owner->pass = sch->virtual_time;
    owner->pass += stride == 0 ? 1 : stride;
    if (owner->pass - sch->virtual_time > SCH_PASS_WINDOW) owner->pass = sch->virtual_time + SCH_PASS_WINDOW;
    if (end - start - worker->turn_parked_ns > SCH_OVERRUN_NS) sch->overruns[task->task_class]++;
    switch (result) {
    case SCH_AGAIN:
        if (task->task_class != SCH_CLASS_HOUSEKEEPING) {
            sch_make_runnable(sch, task);
            break;
        }
        task->due_ns = start + SCH_HOUSEKEEPING_NS;
        sch_park(sch, task, end);
        break;
    case SCH_WAIT:
        CN_ASSERT(task->wait.word != nullptr);
        sch_park(sch, task, end);
        break;
    case SCH_DONE:
        // Booked before the request is told, and under run_lock, so the owner sch_owner_close frees outlives the wake.
        if (atomic_fetch_sub_explicit(&owner->task_count, 1, memory_order_release) == 1)
            os_unpark_all(&owner->task_count);
        if (task->request != nullptr) sch_request_finish(task->request, task->status);
        mem_pool_put(&sch->task_pool, task);
        break;
    default: CN_ASSERT(false);
    }
    if (end >= sch->poll_due_ns) sch_poll(sch, end);
}

static uint32_t sch_idle_timeout(uint64_t due_ns, uint64_t now)
{
    if (due_ns == UINT64_MAX) return SCH_TIMEOUT_NONE;
    uint64_t wait_ms = (due_ns - now + SCH_NS_PER_MS - 1) / SCH_NS_PER_MS;
    return wait_ms < SCH_TIMEOUT_NONE ? (uint32_t)wait_ms : SCH_TIMEOUT_NONE - 1;
}

static bool sch_still_idle(struct sch *sch, uint64_t own_bit)
{
    return (atomic_load_explicit(&sch->idle_workers, memory_order_acquire) & own_bit) != 0;
}

/* Outside run_lock. A wake token for this worker may have gone to a collector that already returned; the cleared idle
 * bit says so, and the worker then looks at the queue again instead of sleeping. */
static void sch_idle(struct sch *sch, uint64_t own_bit, uint32_t timeout_ms)
{
    uint32_t event = atomic_load_explicit(&sch->io_event, memory_order_acquire);
    if (!sch_still_idle(sch, own_bit)) return;
    if (!sch_collector_take(sch))
        os_park(&sch->io_event, event, timeout_ms);
    else if (!sch_still_idle(sch, own_bit))
        sch_collector_give(sch);
    else
        sch_collect(sch, timeout_ms);
}

// cppcheck-suppress constParameterCallback ; os_thread_start fixes the entry's signature
static void sch_worker_main(void *arg)
{
    struct sch_worker *worker = arg;
    struct sch *sch = worker->sch;
    uint64_t own_bit = 1ull << worker->index;
    os_mutex_lock(&sch->run_lock);
    while (!sch->stopping) {
        struct sch_task *task = sch_pick(sch);
        if (task == nullptr) {
            uint64_t now = os_now_monotonic_ns();
            if (now >= sch->poll_due_ns) sch_poll(sch, now);
            if (sch->urgent_head != nullptr || sch->runnable != nullptr) continue;
            struct sch_loop *loop = sch->loop;
            if (loop != nullptr && loop->next < loop->count) {
                uint32_t index = loop->next++;
                atomic_fetch_add_explicit(&loop->active, 1, memory_order_relaxed);
                os_mutex_unlock(&sch->run_lock);
                loop->piece(loop->ctx, index);
                os_mutex_lock(&sch->run_lock);
                if (atomic_fetch_sub_explicit(&loop->active, 1, memory_order_release) == 1)
                    os_unpark_all(&loop->active);
                continue;
            }
            uint32_t timeout_ms = sch_idle_timeout(sch->poll_due_ns, now);
            atomic_fetch_or_explicit(&sch->idle_workers, own_bit, memory_order_acq_rel);
            os_mutex_unlock(&sch->run_lock);
            sch_idle(sch, own_bit, timeout_ms);
            os_mutex_lock(&sch->run_lock);
            atomic_fetch_and_explicit(&sch->idle_workers, ~own_bit, memory_order_acq_rel);
            continue;
        }
        os_mutex_unlock(&sch->run_lock);
        task->wait = (struct sch_wait_desc){0};
        worker->turn_io_requests = 0;
        worker->turn_parked_ns = 0;
        uint64_t start = os_now_monotonic_ns();
        enum sch_turn_result result = task->turn(task->state, &task->wait, &task->status);
        uint64_t end = os_now_monotonic_ns();
        CN_ASSERT(os_rank_held() == 0 && worker->open_edits == 0);
        os_mutex_lock(&sch->run_lock);
        sch_turn_end(sch, task, result, start, end, worker);
    }
    os_mutex_unlock(&sch->run_lock);
}

static uint32_t sch_task_count(uint32_t n_workers, uint32_t statements_max)
{
    return 4 * statements_max + 4 * n_workers + 32;
}

uint64_t sch_fixed_bytes(uint32_t n_workers, uint32_t statements_max)
{
    uint64_t slabs = 1ull + mem_pool_slabs(sizeof(struct sch_task), sch_task_count(n_workers, statements_max)) +
                     mem_pool_slabs(sizeof(struct sch_owner), statements_max + SCH_OWNERS_EXTRA);
    return slabs * MEM_SLAB_BYTES;
}

cn_status sch_runtime_start(mem_runtime *runtime, uint32_t n_workers, struct sch **out)
{
    *out = nullptr;
    if (n_workers == 0 || n_workers > SCH_WORKERS_MAX) return CN_ERR_ARGUMENT;
    uint32_t statements_max = mem_statements_max(runtime);
    mem_slab slab = {0};
    CN_TRY(mem_slab_get(runtime, MEM_ACC_FIXED, &slab));
    struct sch *sch = slab.ptr;
    memset(sch, 0, sizeof(*sch));
    sch->runtime = runtime;
    sch->slab = slab;
    sch->n_workers = n_workers;
    sch->poll_due_ns = UINT64_MAX;
    sch->virtual_time = SCH_PASS_START;
    os_mutex_init(&sch->run_lock, OS_RANK_RUN_QUEUE);
    cn_status status = mem_pool_init(runtime, MEM_ACC_FIXED, sizeof(struct sch_task),
                                     sch_task_count(n_workers, statements_max), &sch->task_pool);
    if (status == CN_OK)
        status = mem_pool_init(runtime, MEM_ACC_FIXED, sizeof(struct sch_owner), statements_max + SCH_OWNERS_EXTRA,
                               &sch->owner_pool);
    if (status == CN_OK) status = mem_account_open(runtime, 2 * n_workers, 2 * n_workers, &sch->scratch_account);
    for (uint32_t i = 0; status == CN_OK && i < n_workers; i++) {
        struct sch_worker *worker = &sch->workers[i];
        *worker = (struct sch_worker){.sch = sch, .index = i};
        for (uint32_t j = 0; status == CN_OK && j < 2; j++)
            status = mem_slab_get(runtime, sch->scratch_account, &worker->scratch[j]);
    }
    // The worker index is the os thread slot, which the waits and sch_worker_scratch read back.
    for (uint32_t i = 0; status == CN_OK && i < n_workers; i++) {
        status = os_thread_start(i, sch_worker_main, &sch->workers[i], MEM_STACK_BYTES);
        if (status == CN_OK) sch->started_workers++;
    }
    if (status != CN_OK) {
        sch_runtime_stop(sch);
        return status;
    }
    *out = sch;
    return CN_OK;
}

void sch_runtime_stop(struct sch *sch)
{
    if (sch == nullptr) return;
    os_mutex_lock(&sch->run_lock);
    sch->stopping = true;
    while (atomic_load_explicit(&sch->idle_workers, memory_order_relaxed) != 0) sch_post_wake_token(sch);
    os_mutex_unlock(&sch->run_lock);
    // The collector may be any worker, so one token per worker; the collector's return wakes the parked ones.
    for (uint32_t i = 0; i < sch->started_workers; i++) os_io_wake(i);
    atomic_fetch_add_explicit(&sch->io_event, 1, memory_order_release);
    os_unpark_all(&sch->io_event);
    for (uint32_t i = 0; i < sch->started_workers; i++) os_thread_join(i);
    for (uint32_t i = 0; i < sch->n_workers; i++)
        for (uint32_t j = 0; j < 2; j++)
            if (sch->workers[i].scratch[j].ptr != nullptr)
                mem_slab_put(sch->runtime, sch->scratch_account, sch->workers[i].scratch[j]);
    if (sch->scratch_account != 0) mem_account_close(sch->runtime, sch->scratch_account);
    mem_pool_deinit(&sch->owner_pool);
    mem_pool_deinit(&sch->task_pool);
    os_mutex_deinit(&sch->run_lock);
    mem_runtime *runtime = sch->runtime;
    mem_slab slab = sch->slab;
    mem_slab_put(runtime, MEM_ACC_FIXED, slab);
}

#ifdef SCH_TEST_FAULTS
static _Atomic uint64_t calls, fail_at;

void sch_test_fail_nth(uint64_t nth) { atomic_store(&fail_at, nth); }
uint64_t sch_test_calls(void) { return atomic_load(&calls); }
static bool sch_test_fail(void) { return atomic_fetch_add(&calls, 1) + 1 == atomic_load(&fail_at); }
#else
static inline bool sch_test_fail(void) { return false; }
#endif

cn_status sch_owner_open(struct sch *sch, uint32_t tickets, _Atomic uint32_t *cancel, struct sch_owner **out)
{
    *out = nullptr;
    if (sch_test_fail()) return CN_ERR_BUSY;
    if (tickets < SCH_TICKETS_MIN || tickets > SCH_TICKETS_MAX) return CN_ERR_ARGUMENT;
    os_mutex_lock(&sch->run_lock);
    struct sch_owner *owner = mem_pool_get(&sch->owner_pool);
    if (owner != nullptr) {
        *owner = (struct sch_owner){.pass = sch->virtual_time, .cancel = cancel};
        atomic_store_explicit(&owner->tickets, tickets, memory_order_relaxed);
    }
    os_mutex_unlock(&sch->run_lock);
    if (owner == nullptr) return CN_ERR_BUSY;
    *out = owner;
    return CN_OK;
}

void sch_owner_close(struct sch *sch, struct sch_owner *owner)
{
    if (owner == nullptr) return;
    // A task may report its end from inside its last turn, so the owner goes only once that turn is booked.
    uint32_t tasks = 0;
    while ((tasks = atomic_load_explicit(&owner->task_count, memory_order_acquire)) != 0) {
        CN_ASSERT(os_thread_slot() == OS_THREAD_HOST);
        os_park(&owner->task_count, tasks, SCH_TIMEOUT_NONE);
    }
    os_mutex_lock(&sch->run_lock);
    mem_pool_put(&sch->owner_pool, owner);
    os_mutex_unlock(&sch->run_lock);
}

void sch_owner_set_tickets(struct sch_owner *owner, uint32_t tickets)
{
    CN_ASSERT(tickets >= SCH_TICKETS_MIN && tickets <= SCH_TICKETS_MAX);
    atomic_store_explicit(&owner->tickets, tickets, memory_order_relaxed);
}

bool sch_cancelled(const struct sch_owner *owner)
{
    return owner->cancel != nullptr && (atomic_load_explicit(owner->cancel, memory_order_acquire) & 1) != 0;
}

bool sch_on_worker(void)
{
    return os_thread_slot() != OS_THREAD_HOST;
}

static struct sch_task *sch_task_add(struct sch *sch, struct sch_owner *owner, uint8_t task_class, sch_turn_fn *turn,
                                     void *state, struct sch_request *request)
{
    CN_ASSERT(task_class <= SCH_CLASS_HOUSEKEEPING);
    os_mutex_lock(&sch->run_lock);
    struct sch_task *task = mem_pool_get(&sch->task_pool);
    if (task != nullptr) {
        *task = (struct sch_task){
            .turn = turn, .state = state, .owner = owner, .request = request, .task_class = task_class};
        atomic_fetch_add_explicit(&owner->task_count, 1, memory_order_relaxed);
        sch_make_runnable(sch, task);
    }
    os_mutex_unlock(&sch->run_lock);
    return task;
}

cn_status sch_task_spawn(struct sch *sch, struct sch_owner *owner, uint8_t task_class, sch_turn_fn *turn, void *state,
                         struct sch_task **out)
{
    *out = sch_task_add(sch, owner, task_class, turn, state, nullptr);
    return *out == nullptr ? CN_ERR_BUSY : CN_OK;
}

void sch_task_set_urgent(struct sch *sch, struct sch_task *task, bool urgent)
{
    os_mutex_lock(&sch->run_lock);
    task->urgent = urgent;
    os_mutex_unlock(&sch->run_lock);
}

static void sch_cancel(struct sch *sch, _Atomic uint32_t *cancel)
{
    atomic_fetch_or_explicit(cancel, 1, memory_order_release);
    sch_wake(sch, cancel);
}

static cn_status sch_refuse_handoff(void *, uint8_t *, uint32_t *len)
{
    *len = 0;
    return CN_ERR_CANCELLED;
}

cn_status sch_request_run(struct sch *sch, struct sch_request *request, uint32_t interrupt_ms, sch_poll_fn *poll,
                          void *poll_ctx)
{
    CN_ASSERT(os_thread_slot() == OS_THREAD_HOST);
    struct sch_handoff *slot = request->handoff;
    if (sch_test_fail()) return CN_ERR_BUSY;
    _Atomic uint32_t *cancel = request->owner->cancel;
    CN_ASSERT(cancel != nullptr || (poll == nullptr && slot == nullptr));
    request->status = CN_OK;
    atomic_store_explicit(&request->host_word, 0, memory_order_relaxed);
    if (slot != nullptr) {
        slot->host_word = &request->host_word;
        slot->cancel = cancel;
    }
    if (sch_task_add(sch, request->owner, SCH_CLASS_STATEMENT, request->turn, request->state, request) == nullptr) {
        if (slot != nullptr) slot->host_word = slot->cancel = nullptr;
        return CN_ERR_BUSY;
    }
    uint32_t timeout_ms = poll == nullptr || interrupt_ms == 0 ? SCH_TIMEOUT_NONE : interrupt_ms;
    uint64_t poll_at = os_now_monotonic_ns() + (uint64_t)interrupt_ms * SCH_NS_PER_MS;
    cn_status host_status = CN_OK;
    uint32_t word = 0;
    while (((word = atomic_load_explicit(&request->host_word, memory_order_acquire)) & SCH_REQUEST_DONE) == 0) {
        if (slot != nullptr && sch_handoff_pending(slot)) {
            // After a provider error the provider is not called again: the slab goes back empty.
            cn_status status = sch_handoff_host(
                sch, slot, host_status == CN_OK ? request->provider : sch_refuse_handoff, request->provider_ctx);
            if (host_status == CN_OK) host_status = status;
        } else {
            os_park(&request->host_word, word, timeout_ms);
        }
        uint64_t now = os_now_monotonic_ns();
        if (timeout_ms != SCH_TIMEOUT_NONE && now >= poll_at) {
            poll_at = now + (uint64_t)interrupt_ms * SCH_NS_PER_MS;
            if (poll(poll_ctx) != 0) sch_cancel(sch, cancel);
        }
    }
    if (slot != nullptr) {
        sch_handoff_close(slot);
        slot->host_word = slot->cancel = nullptr;
    }
    return host_status != CN_OK ? host_status : request->status;
}

/* Checked under run_lock: a wake that arrives after the word went back to the parked value is stale. */
// cppcheck-suppress constParameterPointer ; the header's signature, the word is only compared
void sch_wake(struct sch *sch, _Atomic uint32_t *word)
{
    os_mutex_lock(&sch->run_lock);
    struct sch_task **lists[2] = {&sch->parked, &sch->polled};
    for (uint32_t i = 0; i < 2; i++) {
        for (struct sch_task **link = lists[i]; *link != nullptr;) {
            struct sch_task *task = *link;
            bool cancel = task->owner->cancel == word && sch_cancel_wakes(task);
            bool changed =
                task->wait.word == word && atomic_load_explicit(word, memory_order_acquire) != task->wait.value;
            if (cancel || changed) {
                task->cancel_woken |= cancel;
                *link = task->next;
                sch_make_runnable(sch, task);
            } else {
                link = &task->next;
            }
        }
    }
    os_mutex_unlock(&sch->run_lock);
}

void sch_wait_arm(struct sch_wait_desc *wait, _Atomic uint32_t *word, uint32_t value)
{
    *wait = (struct sch_wait_desc){.word = word, .value = value};
}

void sch_wait_arm_polled(struct sch_wait_desc *wait, _Atomic uint32_t *word, uint32_t value)
{
    *wait = (struct sch_wait_desc){.word = word, .value = value, .polled = true};
}

void sch_count_edit(struct sch *sch, int32_t delta)
{
    uint32_t slot = os_thread_slot();
    if (slot == OS_THREAD_HOST) return;
    CN_ASSERT(slot < sch->n_workers);
    sch->workers[slot].open_edits += (uint32_t)delta;
}

/* Cancellation is not checked here: the wait is bounded by the device, and the turn sees the flag when it ends. */
void sch_wait_io_many(struct sch *sch, os_io **reqs, uint32_t n)
{
    sch_this_worker(sch)->turn_io_requests += n;
    for (uint32_t i = 0; i < n; i++) sch_serve_while(sch, &reqs[i]->done, 1, 0);
}

void sch_wait_io(struct sch *sch, os_io *req)
{
    sch_wait_io_many(sch, &req, 1);
}

void sch_wait_frame(struct sch *sch, const _Atomic uint32_t *state, uint32_t mask, uint32_t value)
{
    sch_serve_while(sch, state, mask, value);
}

mem_slab sch_worker_scratch(struct sch *sch, uint32_t which)
{
    CN_ASSERT(which <= SCH_SCRATCH_DECODE);
    return sch_this_worker(sch)->scratch[which];
}

void sch_turn_waits(struct sch *sch, uint64_t *parked_ns, uint32_t *io_requests)
{
    const struct sch_worker *worker = sch_this_worker(sch);
    *parked_ns = worker->turn_parked_ns;
    *io_requests = worker->turn_io_requests;
}

uint32_t sch_turn_overruns(struct sch *sch, uint8_t task_class)
{
    CN_ASSERT(task_class < SCH_CLASSES);
    os_mutex_lock(&sch->run_lock);
    uint32_t overruns = sch->overruns[task_class];
    os_mutex_unlock(&sch->run_lock);
    return overruns;
}
