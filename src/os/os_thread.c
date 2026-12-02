/* Threads with committed stacks, address parking and ranked mutexes. */
#include "os_internal.h"

enum { OS_PAGE = 4096 };

struct os_mutex_state {
    SRWLOCK lock;
    enum os_lock_rank rank;
};

// os_mutex is a byte array, so the lock sits at the first 8-aligned byte inside it.
static_assert(sizeof(struct os_mutex_state) + 7 <= sizeof(os_mutex));

// cppcheck-suppress constParameterCallback ; the lock is written through the result
static struct os_mutex_state *os_mutex_state(os_mutex *mutex)
{
    return (struct os_mutex_state *)(mutex->bytes + ((8 - (uintptr_t)mutex->bytes % 8) % 8));
}

static DWORD WINAPI os_thread_main(void *param)
{
    struct os_thread_slot *slot = param;
    // Commit the whole reservation below this frame now, so a short commit fails the start instead of a later
    // stack growth; the lowest page stays reserved so an overflow faults inside the reservation.
    MEMORY_BASIC_INFORMATION stack = {0};
    os_count(OS_CALL_OTHER);
    cn_status committed = CN_ERR_OS_COMMIT;
    if (VirtualQuery(&stack, &stack, sizeof(stack)) != 0 && stack.AllocationBase != nullptr) {
        const uint8_t *frame_page = (uint8_t *)&stack - (uintptr_t)&stack % OS_PAGE;
        uint8_t *bottom = (uint8_t *)stack.AllocationBase + OS_PAGE;
        committed = os_mem_commit(bottom, (uint64_t)(frame_page - bottom));
        // The commit also clears the guard page, whose faults are what move the TEB stack limit down; left at the first
        // pages, the limit makes an exception raised deeper in the stack, such as an ASan shadow fault, corrupt it.
        if (committed == CN_OK) ((NT_TIB *)NtCurrentTeb())->StackLimit = bottom;
    }
    if (committed != CN_OK) {
        atomic_store_explicit(&slot->start_state, OS_THREAD_FAILED, memory_order_release);
        os_unpark_all(&slot->start_state);
        return 0;
    }
    os_tls.counters = &slot->counters;
    os_tls.slot = (uint32_t)(slot - os_state.threads);
    atomic_store_explicit(&slot->start_state, OS_THREAD_READY, memory_order_release);
    os_unpark_all(&slot->start_state);
    slot->entry(slot->arg);
    return 0;
}

cn_status os_thread_start(uint32_t index, void (*entry)(void *), void *arg, uint32_t stack_bytes)
{
    if (index >= OS_THREADS_MAX) return CN_ERR_ARGUMENT;
    struct os_thread_slot *slot = &os_state.threads[index];
    CN_ASSERT(slot->handle == nullptr);
    slot->entry = entry;
    slot->arg = arg;
    atomic_store_explicit(&slot->start_state, OS_THREAD_STARTING, memory_order_relaxed);
    os_count(OS_CALL_OTHER);
    HANDLE handle =
        CreateThread(nullptr, stack_bytes, os_thread_main, slot, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (handle == nullptr) return CN_ERR_OS_COMMIT;
    uint32_t state = OS_THREAD_STARTING;
    while ((state = atomic_load_explicit(&slot->start_state, memory_order_acquire)) == OS_THREAD_STARTING)
        os_park(&slot->start_state, OS_THREAD_STARTING, INFINITE);
    if (state == OS_THREAD_READY) {
        slot->handle = handle;
        return CN_OK;
    }
    os_count(OS_CALL_OTHER);
    DWORD waited = WaitForSingleObject(handle, INFINITE);
    CN_ASSERT(waited == WAIT_OBJECT_0);
    CloseHandle(handle);
    return CN_ERR_OS_COMMIT;
}

void os_thread_join(uint32_t index)
{
    CN_ASSERT(index < OS_THREADS_MAX);
    struct os_thread_slot *slot = &os_state.threads[index];
    CN_ASSERT(slot->handle != nullptr);
    os_count(OS_CALL_OTHER);
    DWORD waited = WaitForSingleObject(slot->handle, INFINITE);
    CN_ASSERT(waited == WAIT_OBJECT_0);
    CloseHandle(slot->handle);
    slot->handle = nullptr;
}

// WaitOnAddress compares the word after registering the waiter, so a wake between the caller's check and the
// wait is never lost.
uint32_t os_thread_slot(void)
{
    return os_tls.counters == nullptr ? OS_THREAD_HOST : os_tls.slot;
}

static void os_park_any(_Atomic uint32_t *addr, uint32_t expected, uint32_t timeout_ms)
{
    os_count(OS_CALL_PARK);
    if (!WaitOnAddress((volatile void *)addr, &expected, sizeof(expected), timeout_ms)) {
        DWORD err = GetLastError();
        CN_ASSERT(err == ERROR_TIMEOUT);
    }
}

void os_park(_Atomic uint32_t *addr, uint32_t expected, uint32_t timeout_ms)
{
    CN_ASSERT(os_tls.held_latches == 0);
    os_park_any(addr, expected, timeout_ms);
}

void os_park_latch(_Atomic uint32_t *addr, uint32_t expected)
{
    os_park_any(addr, expected, INFINITE);
}

void os_unpark_one(_Atomic uint32_t *addr)
{
    os_count(OS_CALL_WAKE);
    WakeByAddressSingle((void *)addr);
}

void os_unpark_all(_Atomic uint32_t *addr)
{
    os_count(OS_CALL_WAKE);
    WakeByAddressAll((void *)addr);
}

void os_mutex_init(os_mutex *mutex, enum os_lock_rank rank)
{
    CN_ASSERT(rank >= 1 && rank <= OS_RANKS);
    *mutex = (os_mutex){0};
    struct os_mutex_state *state = os_mutex_state(mutex);
    InitializeSRWLock(&state->lock);
    state->rank = rank;
}

void os_mutex_lock(os_mutex *mutex)
{
    struct os_mutex_state *state = os_mutex_state(mutex);
    CN_ASSERT(state->rank >= 1);
    // Ranks only increase: holding this rank or a higher one is a wrong order or a recursive acquire.
    CN_ASSERT(((os_tls.held_ranks | os_tls.held_latches) >> state->rank) == 0);
    if (!TryAcquireSRWLockExclusive(&state->lock)) {
        uint64_t start = os_now_monotonic_ns();
        AcquireSRWLockExclusive(&state->lock);
        os_counter_lock_wait(state->rank, os_now_monotonic_ns() - start);
    }
    os_tls.held_ranks |= 1u << state->rank;
}

void os_mutex_unlock(os_mutex *mutex)
{
    struct os_mutex_state *state = os_mutex_state(mutex);
    os_tls.held_ranks &= ~(1u << state->rank);
    ReleaseSRWLockExclusive(&state->lock);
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
    return os_tls.held_ranks | os_tls.held_latches;
}
