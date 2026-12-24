/* Simulated threads: real threads that run one at a time and pass a baton at os calls, in an order that the seed or a
 * schedule picks, with waits on simulated time. */
#include "os_sim_internal.h"

#ifndef _WIN32
#include <errno.h>
#include <time.h>
#endif

struct os_sim_mutex {
    uint32_t owner; /* slot + 1 of the holder, 0 when free */
    uint8_t rank;
};

// os_mutex is a byte array, so the state sits at the first 4-aligned byte inside it.
static_assert(sizeof(struct os_sim_mutex) + 3 <= sizeof(os_mutex));

static struct os_sim_mutex *os_sim_mutex_of(os_mutex *mutex)
{
    return (struct os_sim_mutex *)(mutex->bytes + ((4 - (uintptr_t)mutex->bytes % 4) % 4));
}

static struct os_sim_thread *os_sim_current(void)
{
    return &os_sim.threads[os_sim_self - 1];
}

// Outside os_sim, which a reset clears: a condition made again at the same address without a destroy is undefined, and
// macOS can then lose a wake.
#ifdef _WIN32
static SRWLOCK baton_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE baton_turn = CONDITION_VARIABLE_INIT;
#else
static pthread_mutex_t baton_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t baton_turn = PTHREAD_COND_INITIALIZER;
#endif

static void os_sim_baton_lock(void)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&baton_lock);
#else
    pthread_mutex_lock(&baton_lock);
#endif
}

static void os_sim_baton_unlock(void)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(&baton_lock);
#else
    pthread_mutex_unlock(&baton_lock);
#endif
}

/* Waits for a baton change or stall_ms of real time (OS_SIM_FOREVER waits for the change); false when the time
 * passed. */
static bool os_sim_baton_wait(uint32_t stall_ms)
{
#ifdef _WIN32
    if (SleepConditionVariableSRW(&baton_turn, &baton_lock, stall_ms, 0)) return true;
    CN_ASSERT(GetLastError() == ERROR_TIMEOUT);
    return false;
#else
    if (stall_ms == OS_SIM_FOREVER) return pthread_cond_wait(&baton_turn, &baton_lock) == 0;
    struct timespec at;
    clock_gettime(CLOCK_REALTIME, &at);
    at.tv_sec += stall_ms / 1000;
    at.tv_nsec += (long)(stall_ms % 1000) * 1000000;
    if (at.tv_nsec >= 1000000000) {
        at.tv_sec++;
        at.tv_nsec -= 1000000000;
    }
    int waited = pthread_cond_timedwait(&baton_turn, &baton_lock, &at);
    CN_ASSERT(waited == 0 || waited == ETIMEDOUT);
    return waited == 0;
#endif
}

static void os_sim_await(uint32_t slot)
{
    os_sim_baton_lock();
    uint64_t seen = atomic_load_explicit(&os_sim.heartbeat, memory_order_relaxed);
    uint32_t stall_ms = os_sim.stall_ms == 0 ? OS_SIM_FOREVER : os_sim.stall_ms;
    while (os_sim.running != slot) {
        if (os_sim_baton_wait(stall_ms)) continue;
        uint64_t now = atomic_load_explicit(&os_sim.heartbeat, memory_order_relaxed);
        if (now == seen)
            os_sim_trap("hang guard, timed in real time and not decided by the seed: the running simulated thread "
                        "made no os call within the stall limit, so every other simulated thread waits");
        seen = now;
    }
    os_sim_baton_unlock();
}

static void os_sim_hand(uint32_t slot)
{
    os_sim_baton_lock();
    os_sim.running = slot;
    os_sim_baton_unlock();
#ifdef _WIN32
    WakeAllConditionVariable(&baton_turn);
#else
    pthread_cond_broadcast(&baton_turn);
#endif
}

/* Passes the baton to slot and waits until the calling thread gets it back. */
static void os_sim_switch(uint32_t slot)
{
    uint32_t self = os_sim_self - 1;
    if (slot == self) return;
    os_sim_hand(slot);
    os_sim_await(self);
}

/* The n-th runnable slot after slot, in slot order, wrapping round so that slot itself comes last. */
static uint32_t os_sim_runnable_after(uint32_t slot, uint32_t n)
{
    for (uint32_t hop = 1; hop <= OS_SIM_SLOTS; hop++) {
        uint32_t candidate = (slot + hop) % OS_SIM_SLOTS;
        if (os_sim.threads[candidate].state != OS_SIM_RUNNABLE) continue;
        if (n == 0) return candidate;
        n--;
    }
    return OS_SIM_NONE;
}

/* The next thread to run once the caller blocks or ends. When all threads wait, time jumps to the earliest deadline. */
static uint32_t os_sim_pick(void)
{
    for (;;) {
        uint32_t runnable = 0;
        uint64_t earliest = UINT64_MAX;
        for (uint32_t i = 0; i < OS_SIM_SLOTS; i++) {
            const struct os_sim_thread *thread = &os_sim.threads[i];
            if (thread->state == OS_SIM_RUNNABLE) runnable++;
            if (thread->state == OS_SIM_BLOCKED && thread->deadline < earliest) earliest = thread->deadline;
        }
        if (runnable > 0) {
            uint32_t n = os_sim.scripted ? 0 : (uint32_t)(os_sim_random() % runnable);
            return os_sim_runnable_after(os_sim_self - 1, n);
        }
        CN_ASSERT(earliest != UINT64_MAX); // every thread waits for another one: a deadlock
        if (earliest > os_sim.clock_ns) os_sim.clock_ns = earliest;
        for (uint32_t i = 0; i < OS_SIM_SLOTS; i++) {
            struct os_sim_thread *thread = &os_sim.threads[i];
            if (thread->state != OS_SIM_BLOCKED || thread->deadline > os_sim.clock_ns) continue;
            thread->state = OS_SIM_RUNNABLE;
            thread->timed_out = true;
        }
    }
}

void os_sim_preempt(void)
{
    if (os_sim.live == 0) return;
    uint32_t self = os_sim_self - 1;
    uint32_t others = 0;
    for (uint32_t i = 0; i < OS_SIM_SLOTS; i++) others += i != self && os_sim.threads[i].state == OS_SIM_RUNNABLE;
    if (others == 0) return;
    uint32_t hop = 0;
    if (os_sim.scripted) {
        if (os_sim.schedule_pos == os_sim.schedule_len) return;
        hop = os_sim.schedule[os_sim.schedule_pos++];
    } else if (os_sim_random() % 8 == 0) {
        hop = 1 + (uint32_t)(os_sim_random() % others);
    }
    if (hop != 0) os_sim_switch(os_sim_runnable_after(self, (hop - 1) % others));
}

bool os_sim_block(uint8_t wait, const void *key, uint64_t deadline)
{
    struct os_sim_thread *self = os_sim_current();
    self->state = OS_SIM_BLOCKED;
    self->wait = wait;
    self->wait_key = key;
    self->deadline = deadline;
    self->wait_seq = ++os_sim.wait_seq;
    self->timed_out = false;
    os_sim_switch(os_sim_pick());
    return !self->timed_out;
}

uint32_t os_sim_wake(uint8_t wait, const void *key, bool all)
{
    uint32_t oldest = OS_SIM_NONE;
    for (uint32_t i = 0; i < OS_SIM_SLOTS; i++) {
        struct os_sim_thread *thread = &os_sim.threads[i];
        if (thread->state != OS_SIM_BLOCKED || thread->wait != wait || thread->wait_key != key) continue;
        if (all) thread->state = OS_SIM_RUNNABLE;
        if (oldest == OS_SIM_NONE || thread->wait_seq < os_sim.threads[oldest].wait_seq) oldest = i;
    }
    if (oldest != OS_SIM_NONE) os_sim.threads[oldest].state = OS_SIM_RUNNABLE;
    return oldest;
}

#ifdef _WIN32
static DWORD WINAPI os_sim_thread_main(void *param)
#else
static void *os_sim_thread_main(void *param)
#endif
{
    struct os_sim_thread *thread = param;
    uint32_t slot = (uint32_t)(thread - os_sim.threads);
    os_sim_self = slot + 1;
    os_sim_await(slot);
    thread->entry(thread->arg);
    thread->state = OS_SIM_DONE;
    os_sim.live--;
    os_sim.committed -= thread->stack_bytes;
    (void)os_sim_wake(OS_SIM_WAIT_JOIN, thread, true);
    // The baton goes on without this thread, which touches no simulated state after handing it over.
    os_sim_hand(os_sim_pick());
    return 0;
}

/* Starts the host thread of thread with a stack of stack_bytes; false when the host refuses. */
static bool os_sim_host_start(struct os_sim_thread *thread, uint32_t stack_bytes)
{
#ifdef _WIN32
    thread->handle =
        CreateThread(nullptr, stack_bytes, os_sim_thread_main, thread, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    return thread->handle != nullptr;
#else
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    bool started = pthread_attr_setstacksize(&attr, stack_bytes) == 0 &&
                   pthread_create(&thread->handle, &attr, os_sim_thread_main, thread) == 0;
    pthread_attr_destroy(&attr);
    return started;
#endif
}

cn_status os_thread_start(uint32_t index, void (*entry)(void *), void *arg, uint32_t stack_bytes)
{
    os_sim_step(OS_SIM_KIND_OTHER, index, true);
    os_sim_no_latch();
    if (index >= OS_SIM_THREADS_MAX) return CN_ERR_ARGUMENT;
    struct os_sim_thread *thread = &os_sim.threads[index + 1];
    CN_ASSERT(!thread->started);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_THREAD)));
    // The real layer commits the whole stack before the thread runs, so the stack counts against the cap.
    if (os_sim.cap != 0 && os_sim.committed + stack_bytes > os_sim.cap) return CN_ERR_OS_COMMIT;
    *thread = (struct os_sim_thread){.entry = entry, .arg = arg, .stack_bytes = stack_bytes, .state = OS_SIM_RUNNABLE};
    thread->started = os_sim_host_start(thread, stack_bytes);
    if (!thread->started) {
        thread->state = OS_SIM_IDLE;
        return CN_ERR_OS_COMMIT;
    }
    os_sim.live++;
    os_sim.committed += stack_bytes;
    if (os_sim.committed > os_sim.peak) os_sim.peak = os_sim.committed;
    return CN_OK;
}

void os_thread_join(uint32_t index)
{
    os_sim_step(OS_SIM_KIND_OTHER, index, true);
    CN_ASSERT(index < OS_SIM_THREADS_MAX);
    struct os_sim_thread *thread = &os_sim.threads[index + 1];
    CN_ASSERT(thread->started);
    while (thread->state != OS_SIM_DONE) (void)os_sim_block(OS_SIM_WAIT_JOIN, thread, UINT64_MAX);
    // The thread already handed the baton on, so it can end without it.
#ifdef _WIN32
    DWORD waited = WaitForSingleObject(thread->handle, INFINITE);
    CN_ASSERT(waited == WAIT_OBJECT_0);
    CloseHandle(thread->handle);
#else
    int joined = pthread_join(thread->handle, nullptr);
    CN_ASSERT(joined == 0);
#endif
    *thread = (struct os_sim_thread){0};
}

uint32_t os_thread_count(void)
{
    os_sim_step(OS_SIM_KIND_OTHER, 0, false);
    // A failed thread snapshot gives 0, never a count.
    if (os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)) != CN_OK) return 0;
    return 1 + os_sim.live;
}

uint32_t os_thread_slot(void)
{
    os_sim_enter();
    return os_sim_self == 1 ? OS_THREAD_HOST : os_sim_self - 2;
}

void os_sim_no_latch(void)
{
    CN_ASSERT(os_sim_current()->held_latches == 0);
}

static void os_sim_park(_Atomic uint32_t *addr, uint32_t expected, uint32_t timeout_ms)
{
    os_sim_step(OS_SIM_KIND_PARK, timeout_ms, true);
    // Only the baton holder runs, so the check and the wait are one atomic step.
    if (atomic_load_explicit(addr, memory_order_acquire) != expected || timeout_ms == 0) return;
    // A park may return without a wake, as the real one may, so callers recheck their word.
    if (os_sim_random() % 16 == 0) return;
    (void)os_sim_block(OS_SIM_WAIT_PARK, (const void *)addr, os_sim_deadline(timeout_ms));
}

void os_park(_Atomic uint32_t *addr, uint32_t expected, uint32_t timeout_ms)
{
    os_sim_enter();
    os_sim_no_latch();
    os_sim_park(addr, expected, timeout_ms);
}

void os_park_latch(_Atomic uint32_t *addr, uint32_t expected)
{
    os_sim_park(addr, expected, OS_SIM_FOREVER);
}

void os_unpark_all(_Atomic uint32_t *addr)
{
    os_sim_step(OS_SIM_KIND_WAKE, 0, true);
    (void)os_sim_wake(OS_SIM_WAIT_PARK, (const void *)addr, true);
}

void os_mutex_init(os_mutex *mutex, enum os_lock_rank rank)
{
    os_sim_enter();
    CN_ASSERT(rank >= 1 && rank <= OS_SIM_RANKS);
    *mutex = (os_mutex){0};
    os_sim_mutex_of(mutex)->rank = rank;
}

void os_mutex_lock(os_mutex *mutex)
{
    struct os_sim_mutex *state = os_sim_mutex_of(mutex);
    os_sim_step(OS_SIM_KIND_UNCOUNTED, state->rank, true);
    struct os_sim_thread *self = os_sim_current();
    CN_ASSERT(state->rank >= 1);
    // Ranks only increase: holding this rank or a higher one is a wrong order or a recursive acquire.
    CN_ASSERT(((self->held_ranks | self->held_latches) >> state->rank) == 0);
    uint64_t start = os_sim.clock_ns;
    bool waited = false;
    // A woken waiter retries, as on an SRW lock, and may find the mutex taken again.
    for (; state->owner != 0; waited = true) (void)os_sim_block(OS_SIM_WAIT_MUTEX, state, UINT64_MAX);
    if (waited) os_counter_lock_wait(state->rank, os_sim.clock_ns - start);
    state->owner = os_sim_self;
    self->held_ranks |= 1u << state->rank;
}

void os_mutex_unlock(os_mutex *mutex)
{
    struct os_sim_mutex *state = os_sim_mutex_of(mutex);
    os_sim_step(OS_SIM_KIND_UNCOUNTED, state->rank, true);
    CN_ASSERT(state->owner == os_sim_self);
    os_sim_current()->held_ranks &= ~(1u << state->rank);
    // The mutex goes to nobody. The next switch point decides whether the woken waiter, the unlocker or a newcomer gets
    // it.
    state->owner = 0;
    (void)os_sim_wake(OS_SIM_WAIT_MUTEX, state, false);
}

void os_mutex_deinit(os_mutex *mutex)
{
    *mutex = (os_mutex){0};
}

void os_rank_enter(enum os_lock_rank rank, bool blocking)
{
    // Switch points around latches let another thread run between a latch word and the code that it guards.
    os_sim_step(OS_SIM_KIND_UNCOUNTED, rank, true);
    struct os_sim_thread *self = os_sim_current();
    CN_ASSERT(rank >= OS_RANK_KEY_GUARD && rank <= OS_RANK_SPACE_MAP_LATCH);
    // Several tree latches (parent and child) or key guards are held at once, so only a higher latch is wrong.
    if (blocking) CN_ASSERT(((self->held_ranks >> rank) | (self->held_latches >> (rank + 1))) == 0);
    CN_ASSERT(self->latch_count[rank] < UINT8_MAX);
    self->latch_count[rank]++;
    self->held_latches |= 1u << rank;
}

void os_rank_leave(enum os_lock_rank rank)
{
    os_sim_step(OS_SIM_KIND_UNCOUNTED, rank, true);
    struct os_sim_thread *self = os_sim_current();
    CN_ASSERT(rank >= OS_RANK_KEY_GUARD && rank <= OS_RANK_SPACE_MAP_LATCH && self->latch_count[rank] > 0);
    if (--self->latch_count[rank] == 0) self->held_latches &= ~(1u << rank);
}

uint32_t os_rank_held(void)
{
    os_sim_enter();
    return os_sim_current()->held_ranks | os_sim_current()->held_latches;
}
