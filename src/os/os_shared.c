/* The parts of the os layer that are the same on every OS: counters, faults, pools and error messages. */
#include <os_internal.h> // in angle brackets for the OS built for, not the Windows header beside this file

#include <string.h>

thread_local struct os_thread_local os_tls;

static_assert(sizeof(((struct os_counters *)nullptr)->lock_waits) == OS_RANKS * sizeof(uint64_t));

// An engine thread is the only writer of its block, so we can do a plain load and store; other threads share.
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

// A block a runtime's source gives is one 64 KiB slab.
static_assert(sizeof(struct os_pool_block) + OS_POOL_SLOTS * sizeof(struct os_file) <= 65536,
              "a file block fits a slab");
static_assert(sizeof(struct os_pool_block) + OS_POOL_SLOTS * sizeof(struct os_dir) <= 65536, "a dir block fits a slab");

/* A block of the source. The fork handler walks every block in the child, which gets no copy of the source's memory
 * otherwise, so the block is made inheritable before it is chained. */
static struct os_pool_block *os_source_take(const struct os_block_source *source)
{
    struct os_pool_block *block = source->take(source->ctx);
    if (block == nullptr || os_mem_inherit(block, source->block_bytes, true)) return block;
    source->give(source->ctx, block);
    return nullptr;
}

static void os_source_give(const struct os_block_source *source, struct os_pool_block *block)
{
    (void)os_mem_inherit(block, source->block_bytes, false);
    source->give(source->ctx, block);
}

void *os_pool_take(struct os_pool *pool)
{
    static_assert(OS_POOL_SLOTS == 64, "one used bit per slot");
    for (struct os_pool_block *block = &pool->first;;) {
        uint32_t index = 0;
        if (os_block_take(block, &index)) return block->slots + (size_t)index * pool->size;
        struct os_pool_block *next = atomic_load_explicit(&block->next, memory_order_acquire);
        if (next == nullptr) {
            const struct os_block_source *source = atomic_load_explicit(&os_state.source_set, memory_order_acquire);
            uint64_t bytes = sizeof *next + (uint64_t)OS_POOL_SLOTS * pool->size;
            struct os_pool_block *grown = nullptr;
            if (source != nullptr) {
                CN_ASSERT(bytes <= source->block_bytes);
                grown = os_source_take(source);
            } else {
                grown = os_block_alloc(bytes);
            }
            if (grown == nullptr) return nullptr;
            atomic_init(&grown->used, 0);
            atomic_init(&grown->next, nullptr);
            grown->slots = (uint8_t *)(grown + 1);
            grown->sourced = source != nullptr;
            // Another thread may have chained its block first: that one is used and this one goes back.
            if (!atomic_compare_exchange_strong_explicit(&block->next, &next, grown, memory_order_acq_rel,
                                                         memory_order_acquire)) {
                if (source != nullptr)
                    os_source_give(source, grown);
                else
                    os_block_free(grown, bytes);
            } else {
                next = grown;
            }
        }
        block = next;
    }
}

/* Unchains the sourced blocks of pool, which follow every block the OS gave, and gives each back unused. */
static void os_pool_unsource(struct os_pool *pool, const struct os_block_source *source)
{
    struct os_pool_block *prev = &pool->first;
    struct os_pool_block *block = atomic_load_explicit(&prev->next, memory_order_acquire);
    while (block != nullptr && !block->sourced) {
        prev = block;
        block = atomic_load_explicit(&prev->next, memory_order_acquire);
    }
    atomic_store_explicit(&prev->next, nullptr, memory_order_release);
    while (block != nullptr) {
        struct os_pool_block *next = atomic_load_explicit(&block->next, memory_order_acquire);
        CN_ASSERT(block->sourced && atomic_load_explicit(&block->used, memory_order_acquire) == 0);
        os_source_give(source, block);
        block = next;
    }
}

void os_pool_source(const struct os_block_source *source)
{
    const struct os_block_source *old = atomic_load_explicit(&os_state.source_set, memory_order_acquire);
    if (old != nullptr) {
        os_pool_unsource(&os_state.file_pool, old);
        os_pool_unsource(&os_state.dir_pool, old);
        atomic_store_explicit(&os_state.source_set, nullptr, memory_order_release);
    }
    if (source == nullptr) return;
    os_state.source = *source;
    atomic_store_explicit(&os_state.source_set, &os_state.source, memory_order_release);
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

/* The message is the reason, then the path when there is one, cut to the message's size. */
cn_status os_error_set(struct base_error *err, cn_status code, os_code os_err, const char *utf8_path)
{
    bool directory = code == CN_ERR_FILE_ACCESS_DENIED && os_err == OS_ERR_DIRECTORY;
    const char *reason = directory                           ? "a directory, not a file: "
                         : code == CN_ERR_NOT_FOUND          ? "no such file or directory: "
                         : code == CN_ERR_LOCKED             ? "the file is in use by another process: "
                         : code == CN_ERR_BUSY               ? "busy: "
                         : code == CN_ERR_NOT_LOCAL          ? "not on a local disk: "
                         : code == CN_ERR_FILE_EXISTS        ? "the file already exists: "
                         : code == CN_ERR_FILE_ACCESS_DENIED ? "access denied: "
                         : code == CN_ERR_ARGUMENT           ? "not a valid file name: "
                         : code == CN_ERR_DISK_FULL          ? "the disk is full: "
                         : code == CN_ERR_OS_COMMIT          ? "no memory to open: "
                                                             : "I/O error: ";
    // Twice the kept length, so base_error_set cuts the text at a character boundary. A path left out (a statement's
    // file named by a parameter) leaves the reason alone.
    char message[2 * BASE_ERROR_MESSAGE_BYTES];
    const size_t at = strlen(reason);
    size_t len = utf8_path != nullptr ? strlen(utf8_path) : 0;
    if (len > sizeof message - 1 - at) len = sizeof message - 1 - at;
    memcpy(message, reason, at);
    if (len != 0) memcpy(message + at, utf8_path, len);
    message[utf8_path != nullptr ? at + len : at - 2] = '\0';
    base_error_set(err, code, directory ? CN_DETAIL_NOT_REGULAR : 0, message);
    if (err != nullptr) err->os_error = os_err;
    return code;
}
