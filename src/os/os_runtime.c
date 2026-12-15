/* The os layer's process-wide state, its counters, pools and error classes. */
#include "os_internal.h"

struct os_state os_state = {
    .port_once = INIT_ONCE_STATIC_INIT,
    .term_once = INIT_ONCE_STATIC_INIT,
    .paths = {{.lock = SRWLOCK_INIT}, {.lock = SRWLOCK_INIT}},
    .refused_lock = SRWLOCK_INIT,
    .file_pool = {.first.slots = (uint8_t *)os_state.files, .size = sizeof(struct os_file)},
    .dir_pool = {.first.slots = (uint8_t *)os_state.dirs, .size = sizeof(struct os_dir)},
};
thread_local struct os_thread_local os_tls;

static_assert(OS_PATH_SLOTS == 2, "initialise every path slot lock");
static_assert(sizeof(((struct os_counters *)nullptr)->lock_waits) == OS_RANKS * sizeof(uint64_t));

// An engine thread is the only writer of its block, so a plain load and store suffice; host threads share one.
static void os_counter_add(_Atomic uint64_t *own, _Atomic uint64_t *shared, uint64_t value)
{
    if (os_tls.counters == nullptr) {
        atomic_fetch_add_explicit(shared, value, memory_order_relaxed);
        return;
    }
    atomic_store_explicit(own, atomic_load_explicit(own, memory_order_relaxed) + value, memory_order_relaxed);
}

bool os_fault(enum os_fault fault)
{
    if ((atomic_load_explicit(&os_state.faults, memory_order_relaxed) & fault) == 0) return false;
    return (atomic_fetch_and_explicit(&os_state.faults, ~(uint32_t)fault, memory_order_relaxed) & fault) != 0;
}

void os_count(enum os_call_kind kind)
{
    struct os_counter_block *own = os_tls.counters;
    os_counter_add(own ? &own->calls[kind] : nullptr, &os_state.host_counters.calls[kind], 1);
}

void os_counter_lock_wait(enum os_lock_rank rank, uint64_t nanoseconds)
{
    CN_ASSERT(rank >= 1 && rank <= OS_RANKS);
    struct os_counter_block *own = os_tls.counters;
    uint32_t slot = rank - 1u;
    os_counter_add(own ? &own->lock_waits[slot] : nullptr, &os_state.host_counters.lock_waits[slot], 1);
    os_counter_add(own ? &own->lock_wait_ns[slot] : nullptr, &os_state.host_counters.lock_wait_ns[slot], nanoseconds);
}

static void os_counters_sum(struct os_counters *sum, const struct os_counter_block *block)
{
    for (uint32_t i = 0; i < 8; i++) sum->calls[i] += atomic_load_explicit(&block->calls[i], memory_order_relaxed);
    for (uint32_t i = 0; i < OS_RANKS; i++) {
        sum->lock_waits[i] += atomic_load_explicit(&block->lock_waits[i], memory_order_relaxed);
        sum->lock_wait_ns[i] += atomic_load_explicit(&block->lock_wait_ns[i], memory_order_relaxed);
    }
}

void os_counters_read(struct os_counters *sum)
{
    *sum = (struct os_counters){0};
    os_counters_sum(sum, &os_state.host_counters);
    for (uint32_t i = 0; i < OS_THREADS_MAX; i++) os_counters_sum(sum, &os_state.threads[i].counters);
}

static BOOL CALLBACK os_port_create(PINIT_ONCE once, PVOID param, PVOID *context)
{
    (void)once;
    (void)param;
    (void)context;
    os_count(OS_CALL_OTHER);
    os_state.port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    return os_state.port != nullptr;
}

HANDLE os_port(void)
{
    if (!InitOnceExecuteOnce(&os_state.port_once, os_port_create, nullptr, nullptr)) return nullptr;
    return os_state.port;
}

static bool os_block_take(struct os_pool_block *block, uint32_t *index)
{
    uint64_t now = atomic_load_explicit(&block->used, memory_order_relaxed);
    while (now != UINT64_MAX) {
        uint32_t free_bit = (uint32_t)__builtin_ctzll(~now);
        if (atomic_compare_exchange_weak_explicit(&block->used, &now, now | 1ull << free_bit, memory_order_acquire,
                                                  memory_order_relaxed)) {
            *index = free_bit;
            return true;
        }
    }
    return false;
}

void *os_pool_take(struct os_pool *pool)
{
    static_assert(OS_POOL_SLOTS == 64, "one used bit per slot");
    for (struct os_pool_block *block = &pool->first;;) {
        uint32_t index = 0;
        if (os_block_take(block, &index)) return block->slots + (size_t)index * pool->size;
        struct os_pool_block *next = atomic_load_explicit(&block->next, memory_order_acquire);
        if (next == nullptr) {
            os_count(OS_CALL_OTHER);
            struct os_pool_block *grown = VirtualAlloc(nullptr, sizeof *grown + (size_t)OS_POOL_SLOTS * pool->size,
                                                       MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (grown == nullptr) return nullptr;
            grown->slots = (uint8_t *)(grown + 1);
            // Another thread may have chained its block first: that one is used and this one goes back.
            if (!atomic_compare_exchange_strong_explicit(&block->next, &next, grown, memory_order_acq_rel,
                                                         memory_order_acquire)) {
                VirtualFree(grown, 0, MEM_RELEASE);
            } else {
                next = grown;
            }
        }
        block = next;
    }
}

void os_pool_give(struct os_pool *pool, void *object)
{
    const uint8_t *at = object;
    struct os_pool_block *block = &pool->first;
    while (at < block->slots || at >= block->slots + (size_t)OS_POOL_SLOTS * pool->size)
        block = atomic_load_explicit(&block->next, memory_order_acquire);
    const uint32_t index = (uint32_t)((size_t)(at - block->slots) / pool->size);
    atomic_fetch_and_explicit(&block->used, ~(1ull << index), memory_order_release);
}

cn_status os_io_status(DWORD err)
{
    switch (err) {
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
    case ERROR_DISK_QUOTA_EXCEEDED: return CN_ERR_DISK_FULL;
    default: return CN_ERR_IO;
    }
}

cn_status os_open_status(DWORD err)
{
    switch (err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return CN_ERR_NOT_FOUND;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION: return CN_ERR_LOCKED;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: return CN_ERR_FILE_EXISTS;
    case ERROR_WRITE_PROTECT:
    case ERROR_ACCESS_DENIED:
    case ERROR_CANT_ACCESS_FILE: return CN_ERR_FILE_ACCESS_DENIED;
    case ERROR_DIR_NOT_EMPTY: return CN_ERR_BUSY;
    case ERROR_INVALID_NAME:
    case ERROR_DIRECTORY: return CN_ERR_ARGUMENT;
    default: return os_io_status(err);
    }
}

cn_status os_nt_status(NTSTATUS status, DWORD *err)
{
    *err = RtlNtStatusToDosError(status);
    return os_open_status(*err);
}

cn_status os_error_set(struct base_error *err, cn_status code, DWORD os_err, const char *utf8_path)
{
    base_error_set(err, code, 0, utf8_path);
    if (err != nullptr) err->os_error = os_err;
    return code;
}

struct os_path_slot *os_path_slot_take(void)
{
    for (uint32_t i = 0; i < OS_PATH_SLOTS; i++)
        if (TryAcquireSRWLockExclusive(&os_state.paths[i].lock)) return &os_state.paths[i];
    struct os_path_slot *slot = &os_state.paths[GetCurrentThreadId() % OS_PATH_SLOTS];
    AcquireSRWLockExclusive(&slot->lock);
    return slot;
}

void os_path_slot_give(struct os_path_slot *slot)
{
    ReleaseSRWLockExclusive(&slot->lock);
}
