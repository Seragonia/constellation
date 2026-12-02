/* Workers, owners and tasks: stride scheduling over runnable owners under one run-queue mutex, and the I/O waits. */
#include "sch.h"

enum : uint32_t {
    SCH_WORKERS_MAX = 64,
    SCH_BACKGROUND_EVERY = 8,
    SCH_CLASSES = SCH_CLASS_HOUSEKEEPING + 1,
    SCH_COLLECT_BATCH = 64,
    SCH_OWNERS_EXTRA = 16,
    SCH_TIMEOUT_NONE = UINT32_MAX,
    SCH_NS_PER_MS = 1000000,
    SCH_HOUSEKEEPING_NS = 100 * SCH_NS_PER_MS,
    SCH_OVERRUN_NS = 50 * SCH_NS_PER_MS,
    SCH_IO_COST_NS = 100000,
};

struct sch_task {
    sch_turn_fn *turn;
    void *state;
    struct sch_owner *owner;
    struct sch_task *next; /* in its owner's run queue, the urgent queue or the parked list */
    struct sch_wait_desc wait;
    uint64_t due_ns; /* a housekeeping task waits for this time instead of a word */
    struct sch_request *request;
    cn_status status;
    uint8_t task_class;
};
static_assert(sizeof(struct sch_task) <= 128);

struct sch_owner {
    uint64_t pass;
    const _Atomic uint32_t *cancel;
    struct sch_task *run_head;
    struct sch_task *run_tail;
    struct sch_owner *next_runnable;
    _Atomic uint32_t tickets;
    uint32_t task_count;
};
static_assert(sizeof(struct sch_owner) <= 64);

struct sch_worker {
    alignas(64) struct sch *sch;
    mem_slab scratch[2];
    uint32_t index;
    uint32_t turn_io_requests; /* only its own thread touches it */
};

/* Every field below run_lock is guarded by it. */
struct sch {
    mem_runtime *runtime;
    mem_slab slab;
    uint32_t n_workers;
    uint32_t started_workers;
    _Atomic uint32_t collector; /* 1 while one thread is inside os_io_collect */
    _Atomic uint32_t io_event;  /* bumped each time the collector returns or gives up its role */
    os_mutex run_lock;
    mem_pool task_pool;
    mem_pool owner_pool;
    struct sch_owner *runnable;
    struct sch_task *urgent_head;
    struct sch_task *urgent_tail;
    struct sch_task *parked;
    uint64_t pass_floor;
    uint64_t idle_workers;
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

/* Serves completions while (*word & mask) == value, collecting itself when nobody else does. */
static void sch_serve_while(struct sch *sch, const _Atomic uint32_t *word, uint32_t mask, uint32_t value)
{
    CN_ASSERT(os_rank_held() == 0);
    for (;;) {
        uint32_t event = atomic_load_explicit(&sch->io_event, memory_order_acquire);
        if ((atomic_load_explicit(word, memory_order_acquire) & mask) != value) return;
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
}

static void sch_wake_idle_worker(struct sch *sch)
{
    if (sch->idle_workers == 0) return;
    uint32_t index = (uint32_t)__builtin_ctzll(sch->idle_workers);
    sch->idle_workers &= ~(1ull << index);
    os_io_wake(index);
}

static void sch_make_runnable(struct sch *sch, struct sch_task *task)
{
    task->next = nullptr;
    if (task->task_class == SCH_CLASS_COMMIT_LEADER) {
        if (sch->urgent_tail != nullptr)
            sch->urgent_tail->next = task;
        else
            sch->urgent_head = task;
        sch->urgent_tail = task;
    } else {
        struct sch_owner *owner = task->owner;
        if (owner->run_head == nullptr) {
            // An owner that slept does not bank the passes it missed.
            if (owner->pass < sch->pass_floor) owner->pass = sch->pass_floor;
            owner->run_head = task;
            owner->next_runnable = sch->runnable;
            sch->runnable = owner;
        } else {
            owner->run_tail->next = task;
        }
        owner->run_tail = task;
    }
    sch_wake_idle_worker(sch);
}

/* The commit leader first; otherwise the runnable owner with the smallest pass, or the smallest background one when
 * the last 7 turns were all foreground. */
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
        if (best == nullptr || owner->pass < (*best)->pass) best = link;
        if (want_background && sch_is_background(owner->run_head->task_class) &&
            (best_background == nullptr || owner->pass < (*best_background)->pass))
            best_background = link;
    }
    if (best == nullptr) return nullptr;
    if (best_background != nullptr) best = best_background;
    struct sch_owner *owner = *best;
    task = owner->run_head;
    owner->run_head = task->next;
    if (owner->run_head == nullptr) {
        owner->run_tail = nullptr;
        *best = owner->next_runnable;
    }
    sch->pass_floor = owner->pass;
    if (sch_is_background(task->task_class))
        sch->since_background = 0;
    else if (sch->since_background < SCH_BACKGROUND_EVERY)
        sch->since_background++;
    return task;
}

static bool sch_ready(const struct sch_task *task, uint64_t now)
{
    if (sch_cancelled(task->owner)) return true;
    if (task->wait.word == nullptr) return now >= task->due_ns;
    return atomic_load_explicit(task->wait.word, memory_order_acquire) != task->wait.value;
}

/* Words such as the admission word change without sch_wake, always inside a turn, so every turn end rechecks every
 * parked task; the task table, sized from statements_max, bounds the scan. Returns the earliest housekeeping time
 * still ahead. */
static uint64_t sch_recheck(struct sch *sch, uint64_t now)
{
    uint64_t next_due = UINT64_MAX;
    // shortcut: scans the whole parked list (at most tasks_max), index it by word if X12 shows the scan.
    for (struct sch_task **link = &sch->parked; *link != nullptr;) {
        struct sch_task *task = *link;
        if (sch_ready(task, now)) {
            *link = task->next;
            sch_make_runnable(sch, task);
            continue;
        }
        if (task->wait.word == nullptr && task->due_ns < next_due) next_due = task->due_ns;
        link = &task->next;
    }
    return next_due;
}

static void sch_turn_end(struct sch *sch, struct sch_task *task, enum sch_turn_result result, uint64_t start,
                         uint64_t end, uint32_t io_requests)
{
    struct sch_owner *owner = task->owner;
    // An I/O costs more than its wait shows, so an I/O-heavy owner cannot crowd out a CPU-bound one.
    uint64_t turn_cost = end - start + 1 + (uint64_t)io_requests * SCH_IO_COST_NS;
    owner->pass += turn_cost / atomic_load_explicit(&owner->tickets, memory_order_relaxed);
    if (end - start > SCH_OVERRUN_NS) sch->overruns[task->task_class]++;
    switch (result) {
    case SCH_AGAIN:
        if (task->task_class != SCH_CLASS_HOUSEKEEPING) {
            sch_make_runnable(sch, task);
            break;
        }
        task->due_ns = start + SCH_HOUSEKEEPING_NS;
        [[fallthrough]];
    case SCH_WAIT:
        CN_ASSERT(result == SCH_AGAIN || task->wait.word != nullptr);
        task->next = sch->parked;
        sch->parked = task;
        break;
    case SCH_DONE:
        if (task->request != nullptr) {
            task->request->status = task->status;
            atomic_store_explicit(&task->request->done, 1, memory_order_release);
            os_unpark_all(&task->request->done);
        }
        owner->task_count--;
        mem_pool_put(&sch->task_pool, task);
        break;
    default: CN_ASSERT(false);
    }
    (void)sch_recheck(sch, end);
}

static uint32_t sch_idle_timeout(uint64_t next_due, uint64_t now)
{
    if (next_due == UINT64_MAX) return SCH_TIMEOUT_NONE;
    uint64_t wait_ms = (next_due - now + SCH_NS_PER_MS - 1) / SCH_NS_PER_MS;
    return wait_ms < SCH_TIMEOUT_NONE ? (uint32_t)wait_ms : SCH_TIMEOUT_NONE - 1;
}

// cppcheck-suppress constParameterCallback ; os_thread_start fixes the entry's signature
static void sch_worker_main(void *arg)
{
    struct sch_worker *worker = arg;
    struct sch *sch = worker->sch;
    os_mutex_lock(&sch->run_lock);
    while (!sch->stopping) {
        struct sch_task *task = sch_pick(sch);
        if (task == nullptr) {
            uint64_t now = os_now_monotonic_ns();
            uint64_t next_due = sch_recheck(sch, now);
            if (sch->urgent_head != nullptr || sch->runnable != nullptr) continue;
            sch->idle_workers |= 1ull << worker->index;
            os_mutex_unlock(&sch->run_lock);
            uint32_t event = atomic_load_explicit(&sch->io_event, memory_order_acquire);
            if (sch_collector_take(sch))
                sch_collect(sch, sch_idle_timeout(next_due, now));
            else
                os_park(&sch->io_event, event, sch_idle_timeout(next_due, now));
            os_mutex_lock(&sch->run_lock);
            sch->idle_workers &= ~(1ull << worker->index);
            continue;
        }
        os_mutex_unlock(&sch->run_lock);
        task->wait = (struct sch_wait_desc){0};
        worker->turn_io_requests = 0;
        uint64_t start = os_now_monotonic_ns();
        enum sch_turn_result result = task->turn(task->state, &task->wait, &task->status);
        uint64_t end = os_now_monotonic_ns();
        CN_ASSERT(os_rank_held() == 0);
        os_mutex_lock(&sch->run_lock);
        sch_turn_end(sch, task, result, start, end, worker->turn_io_requests);
    }
    os_mutex_unlock(&sch->run_lock);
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
    os_mutex_init(&sch->run_lock, OS_RANK_RUN_QUEUE);
    cn_status status = mem_pool_init(runtime, MEM_ACC_FIXED, sizeof(struct sch_task),
                                     4 * statements_max + 4 * n_workers + 32, &sch->task_pool);
    if (status == CN_OK)
        status = mem_pool_init(runtime, MEM_ACC_FIXED, sizeof(struct sch_owner), statements_max + SCH_OWNERS_EXTRA,
                               &sch->owner_pool);
    for (uint32_t i = 0; status == CN_OK && i < n_workers; i++) {
        struct sch_worker *worker = &sch->workers[i];
        *worker = (struct sch_worker){.sch = sch, .index = i};
        for (uint32_t j = 0; status == CN_OK && j < 2; j++)
            status = mem_slab_get(runtime, MEM_ACC_FIXED, &worker->scratch[j]);
    }
    // The worker index is the os thread slot, which sch_wait_io and sch_worker_scratch read back.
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
    while (sch->idle_workers != 0) sch_wake_idle_worker(sch);
    os_mutex_unlock(&sch->run_lock);
    // The collector may be any worker, so one token per worker; the collector's return wakes the parked ones.
    for (uint32_t i = 0; i < sch->started_workers; i++) os_io_wake(i);
    atomic_fetch_add_explicit(&sch->io_event, 1, memory_order_release);
    os_unpark_all(&sch->io_event);
    for (uint32_t i = 0; i < sch->started_workers; i++) os_thread_join(i);
    for (uint32_t i = 0; i < sch->n_workers; i++)
        for (uint32_t j = 0; j < 2; j++)
            if (sch->workers[i].scratch[j].ptr != nullptr)
                mem_slab_put(sch->runtime, MEM_ACC_FIXED, sch->workers[i].scratch[j]);
    mem_pool_deinit(&sch->owner_pool);
    mem_pool_deinit(&sch->task_pool);
    os_mutex_deinit(&sch->run_lock);
    mem_runtime *runtime = sch->runtime;
    mem_slab slab = sch->slab;
    mem_slab_put(runtime, MEM_ACC_FIXED, slab);
}

cn_status sch_owner_open(struct sch *sch, uint32_t tickets, const _Atomic uint32_t *cancel, struct sch_owner **out)
{
    *out = nullptr;
    if (tickets < SCH_TICKETS_MIN || tickets > SCH_TICKETS_MAX) return CN_ERR_ARGUMENT;
    os_mutex_lock(&sch->run_lock);
    struct sch_owner *owner = mem_pool_get(&sch->owner_pool);
    if (owner != nullptr) {
        *owner = (struct sch_owner){.pass = sch->pass_floor, .cancel = cancel};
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
    os_mutex_lock(&sch->run_lock);
    CN_ASSERT(owner->task_count == 0);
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
    return owner->cancel != nullptr && atomic_load_explicit(owner->cancel, memory_order_acquire) != 0;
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
        owner->task_count++;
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

cn_status sch_request_run(struct sch *sch, struct sch_request *request)
{
    CN_ASSERT(os_thread_slot() == OS_THREAD_HOST);
    request->status = CN_OK;
    atomic_store_explicit(&request->done, 0, memory_order_relaxed);
    if (sch_task_add(sch, request->owner, SCH_CLASS_STATEMENT, request->turn, request->state, request) == nullptr)
        return CN_ERR_BUSY;
    while (atomic_load_explicit(&request->done, memory_order_acquire) == 0)
        os_park(&request->done, 0, SCH_TIMEOUT_NONE);
    return request->status;
}

// cppcheck-suppress constParameterPointer ; the frozen header's signature, the word is only compared
void sch_wake(struct sch *sch, _Atomic uint32_t *word)
{
    os_mutex_lock(&sch->run_lock);
    for (struct sch_task **link = &sch->parked; *link != nullptr;) {
        struct sch_task *task = *link;
        // A cancel wakes the owner's tasks through the connection's flag, so they see it at their next turn.
        if (task->wait.word == word || task->owner->cancel == word) {
            *link = task->next;
            sch_make_runnable(sch, task);
        } else {
            link = &task->next;
        }
    }
    os_mutex_unlock(&sch->run_lock);
}

void sch_wait_arm(struct sch_wait_desc *wait, _Atomic uint32_t *word, uint32_t value)
{
    wait->word = word;
    wait->value = value;
}

/* Cancellation is not checked here: the wait is bounded by the device, and the turn sees the flag when it ends. */
void sch_wait_io_many(struct sch *sch, os_io **reqs, uint32_t n)
{
    uint32_t slot = os_thread_slot();
    CN_ASSERT(slot < sch->n_workers);
    sch->workers[slot].turn_io_requests += n;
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
    uint32_t slot = os_thread_slot();
    CN_ASSERT(slot < sch->n_workers && which <= SCH_SCRATCH_DECODE);
    return sch->workers[slot].scratch[which];
}

uint32_t sch_turn_overruns(struct sch *sch, uint8_t task_class)
{
    CN_ASSERT(task_class < SCH_CLASSES);
    os_mutex_lock(&sch->run_lock);
    uint32_t overruns = sch->overruns[task_class];
    os_mutex_unlock(&sch->run_lock);
    return overruns;
}
