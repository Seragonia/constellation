/* Threads with committed stacks, address parking and ranked mutexes. */
#include "os_internal.h"

#include <sys/mman.h>
#include <time.h>
#ifdef __APPLE__
#include <os/lock.h>
#else
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

#if defined(__APPLE__) && defined(__aarch64__)
enum { OS_GUARD_BYTES = 16384 }; /* one page of an ARM64 Mac */
#else
enum { OS_GUARD_BYTES = 4096 };
#endif

/* Parked threads counted per address hash, so a wake with no thread parked on the hash makes no system call: the
 * waker's fence after its store and the parker's count before its compare leave one of them seeing the other. */
enum { OS_PARK_PAIRS = 256 };
static _Atomic uint32_t os_park_waiters[OS_PARK_PAIRS];

static uint32_t os_park_hash(const void *addr)
{
    return (uint32_t)(((uintptr_t)addr >> 2) * 0x9E3779B97F4A7C15ull >> 56) % OS_PARK_PAIRS;
}

#ifdef __APPLE__
/* macOS has no public wait on an address before 14.4, so parking goes through a fixed table of mutex and condition
 * pairs hashed by address; a wake broadcasts, since two addresses can share a pair. */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t turn;
} os_park_table[OS_PARK_PAIRS];
static pthread_once_t os_park_once = PTHREAD_ONCE_INIT;

static void os_park_init(void)
{
    for (uint32_t i = 0; i < OS_PARK_PAIRS; i++) {
        pthread_mutex_init(&os_park_table[i].lock, nullptr);
        pthread_cond_init(&os_park_table[i].turn, nullptr);
    }
}
#endif

struct os_mutex_state {
#ifdef __APPLE__
    os_unfair_lock lock;
#else
    _Atomic uint32_t word; /* 0 free, 1 held, 2 held with waiters */
#endif
    enum os_lock_rank rank;
};

static_assert(sizeof(struct os_mutex_state) + 7 <= sizeof(os_mutex));

static struct os_mutex_state *os_mutex_state(os_mutex *mutex)
{
    return (struct os_mutex_state *)(mutex->bytes + ((8 - (uintptr_t)mutex->bytes % 8) % 8));
}

static void *os_thread_main(void *param)
{
    struct os_thread_slot *slot = param;
    os_tls.counters = &slot->counters;
    os_tls.slot = (uint32_t)(slot - os_state.threads);
    atomic_store_explicit(&slot->start_state, OS_THREAD_READY, memory_order_release);
    os_unpark_all(&slot->start_state);
    slot->entry(slot->arg);
    return nullptr;
}

/* The stack is mapped and committed here, guard pages below it, before the thread exists: a short commit fails the
 * start, and the stack can never grow past stack_bytes. */
cn_status os_thread_start(uint32_t index, void (*entry)(void *), void *arg, uint32_t stack_bytes)
{
    if (index >= OS_THREADS_MAX) return CN_ERR_ARGUMENT;
    struct os_thread_slot *slot = &os_state.threads[index];
    CN_ASSERT(!slot->running);
    uint64_t stack = ((uint64_t)stack_bytes + OS_GUARD_BYTES - 1) / OS_GUARD_BYTES * OS_GUARD_BYTES;
    uint64_t mapped = stack + OS_GUARD_BYTES;
    void *base = nullptr;
    CN_TRY(os_mem_reserve(mapped, &base));
    // The C library keeps its record of the thread on this stack, and a forked child walks the records of all threads.
    uint8_t *low = (uint8_t *)base + OS_GUARD_BYTES;
    if (!os_mem_inherit(low, stack, true) || os_mem_commit(low, stack) != CN_OK) {
        os_mem_release(base, mapped);
        return CN_ERR_OS_COMMIT;
    }
    slot->entry = entry;
    slot->arg = arg;
    slot->stack = base;
    slot->stack_map = mapped;
    atomic_store_explicit(&slot->start_state, OS_THREAD_STARTING, memory_order_relaxed);
    pthread_attr_t attr;
    bool made = pthread_attr_init(&attr) == 0;
    made = made && pthread_attr_setstack(&attr, low, stack) == 0;
    os_count(OS_CALL_OTHER);
    made = made && pthread_create(&slot->thread, &attr, os_thread_main, slot) == 0;
    pthread_attr_destroy(&attr);
    if (!made) {
        os_mem_release(base, mapped);
        slot->stack = nullptr;
        return CN_ERR_OS_COMMIT;
    }
    while (atomic_load_explicit(&slot->start_state, memory_order_acquire) == OS_THREAD_STARTING)
        os_park(&slot->start_state, OS_THREAD_STARTING, UINT32_MAX);
    slot->running = true;
    return CN_OK;
}

void os_thread_join(uint32_t index)
{
    CN_ASSERT(index < OS_THREADS_MAX);
    struct os_thread_slot *slot = &os_state.threads[index];
    CN_ASSERT(slot->running);
    os_count(OS_CALL_OTHER);
    int joined = pthread_join(slot->thread, nullptr);
    CN_ASSERT(joined == 0);
    os_mem_release(slot->stack, slot->stack_map);
    slot->stack = nullptr;
    slot->running = false;
}

uint32_t os_thread_slot(void)
{
    return os_tls.counters == nullptr ? OS_THREAD_HOST : os_tls.slot;
}

// The kernel compares the word after registering the waiter, so a wake between the caller's check and the wait is
// never lost.
static void os_park_any(_Atomic uint32_t *addr, uint32_t expected, uint32_t timeout_ms)
{
    os_count(OS_CALL_PARK);
    uint32_t hash = os_park_hash(addr);
#ifdef __APPLE__
    // Before the count, so a waker that sees the count finds the table made.
    pthread_once(&os_park_once, os_park_init);
#endif
    atomic_fetch_add_explicit(&os_park_waiters[hash], 1, memory_order_seq_cst);
#ifdef __APPLE__
    pthread_mutex_lock(&os_park_table[hash].lock);
    if (atomic_load_explicit(addr, memory_order_seq_cst) == expected) {
        if (timeout_ms == UINT32_MAX) {
            pthread_cond_wait(&os_park_table[hash].turn, &os_park_table[hash].lock);
        } else {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            uint64_t ns = (uint64_t)until.tv_nsec + (uint64_t)(timeout_ms % 1000) * 1000000;
            until.tv_sec += (time_t)(timeout_ms / 1000 + ns / 1000000000);
            until.tv_nsec = (long)(ns % 1000000000);
            (void)pthread_cond_timedwait(&os_park_table[hash].turn, &os_park_table[hash].lock, &until);
        }
    }
    pthread_mutex_unlock(&os_park_table[hash].lock);
#else
    struct timespec wait = {.tv_sec = (time_t)(timeout_ms / 1000), .tv_nsec = (long)(timeout_ms % 1000) * 1000000};
    long waited =
        syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, timeout_ms == UINT32_MAX ? nullptr : &wait, nullptr, 0);
    CN_ASSERT(waited == 0 || errno == EAGAIN || errno == EINTR || errno == ETIMEDOUT);
#endif
    atomic_fetch_sub_explicit(&os_park_waiters[hash], 1, memory_order_relaxed);
}

void os_unpark_all(_Atomic uint32_t *addr)
{
    os_count(OS_CALL_WAKE);
    uint32_t hash = os_park_hash(addr);
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&os_park_waiters[hash], memory_order_acquire) == 0) return;
#ifdef __APPLE__
    pthread_mutex_lock(&os_park_table[hash].lock);
    pthread_cond_broadcast(&os_park_table[hash].turn);
    pthread_mutex_unlock(&os_park_table[hash].lock);
#else
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
#endif
}

void os_park(_Atomic uint32_t *addr, uint32_t expected, uint32_t timeout_ms)
{
    CN_ASSERT(os_tls.held_latches == 0);
    os_park_any(addr, expected, timeout_ms);
}

void os_park_latch(_Atomic uint32_t *addr, uint32_t expected)
{
    os_park_any(addr, expected, UINT32_MAX);
}

static bool os_lock_try(struct os_mutex_state *state)
{
#ifdef __APPLE__
    return os_unfair_lock_trylock(&state->lock);
#else
    uint32_t free_word = 0;
    return atomic_compare_exchange_strong_explicit(&state->word, &free_word, 1, memory_order_acquire,
                                                   memory_order_relaxed);
#endif
}

static void os_lock_wait(struct os_mutex_state *state)
{
#ifdef __APPLE__
    os_unfair_lock_lock(&state->lock);
#else
    // A waiter marks the word contended before it sleeps, so the unlock that sees 2 knows to wake one.
    while (atomic_exchange_explicit(&state->word, 2, memory_order_acquire) != 0) {
        syscall(SYS_futex, &state->word, FUTEX_WAIT_PRIVATE, 2, nullptr, nullptr, 0);
    }
#endif
}

void os_mutex_init(os_mutex *mutex, enum os_lock_rank rank)
{
    CN_ASSERT(rank >= 1 && rank <= OS_RANKS);
    *mutex = (os_mutex){0};
    struct os_mutex_state *state = os_mutex_state(mutex);
#ifdef __APPLE__
    state->lock = OS_UNFAIR_LOCK_INIT;
#endif
    state->rank = rank;
}

void os_mutex_lock(os_mutex *mutex)
{
    struct os_mutex_state *state = os_mutex_state(mutex);
    CN_ASSERT(state->rank >= 1);
    // Ranks only increase: holding this rank or a higher one is a wrong order or a recursive acquire.
    CN_ASSERT(((os_tls.held_ranks | os_tls.held_latches) >> state->rank) == 0);
    if (!os_lock_try(state)) {
        uint64_t start = os_now_monotonic_ns();
        os_lock_wait(state);
        os_counter_lock_wait(state->rank, os_now_monotonic_ns() - start);
    }
    os_tls.held_ranks |= 1u << state->rank;
}

void os_mutex_unlock(os_mutex *mutex)
{
    struct os_mutex_state *state = os_mutex_state(mutex);
    os_tls.held_ranks &= ~(1u << state->rank);
#ifdef __APPLE__
    os_unfair_lock_unlock(&state->lock);
#else
    if (atomic_exchange_explicit(&state->word, 0, memory_order_release) == 2)
        syscall(SYS_futex, &state->word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
#endif
}

void os_mutex_deinit(os_mutex *mutex)
{
    *mutex = (os_mutex){0};
}

void os_rank_enter(enum os_lock_rank rank, bool blocking)
{
    CN_ASSERT(rank >= OS_RANK_KEY_GUARD && rank <= OS_RANK_SPACE_MAP_LATCH);
    // Several tree latches (parent and child) or key guards are held at once, so only a higher latch is wrong.
    if (blocking) CN_ASSERT(((os_tls.held_ranks >> rank) | (os_tls.held_latches >> (rank + 1))) == 0);
    CN_ASSERT(os_tls.latch_count[rank] < UINT8_MAX);
    os_tls.latch_count[rank]++;
    os_tls.held_latches |= 1u << rank;
}

void os_rank_leave(enum os_lock_rank rank)
{
    CN_ASSERT(rank >= OS_RANK_KEY_GUARD && rank <= OS_RANK_SPACE_MAP_LATCH && os_tls.latch_count[rank] > 0);
    if (--os_tls.latch_count[rank] == 0) os_tls.held_latches &= ~(1u << rank);
}

uint32_t os_rank_held(void)
{
    return os_tls.held_latches | os_tls.held_ranks;
}
