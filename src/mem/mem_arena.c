/* The arena: runtime init and teardown, the minimum limit, the free-slab stack, slab get and put, and statistics. */
#include "mem_internal.h"

enum : uint32_t {
    MEM_PAGE_BYTES = 4096,
    MEM_OS_SLACK = 262144,
    /* What the OS keeps for a thread besides its stack (thread block, thread-local storage, C runtime data): 19 KiB per
     * worker observed on Windows 11, doubled and rounded up to 64 KiB, as for OS_SLACK. */
    MEM_OS_THREAD_BYTES = 65536,
    MEM_FRAME_TABLE_BYTES = 72, /* frame header and page-table entry per frame */
    MEM_SLAB_TABLE_BYTES = 7,   /* state byte, owning account and free-stack link per slab */
    MEM_ACCOUNTS_BASE = 64,
    MEM_STATEMENTS_FLOOR = 4,
    MEM_STATEMENTS_CAP = 4096,
    MEM_SIZING_ROUNDS = 256,
    /* What the OS charges the process for mapping a committed range, beside the range itself: 8 bytes per page in a
     * page table, 8 bytes per page table in a directory, and a partial page at each of the four levels. Windows
     * counts it under the job cap; a cap that does not is only stricter for it. */
    MEM_MAP_RANGE = 512 * 512,
    MEM_MAP_COST = 512 + 1,
    MEM_MAP_PARTIAL_BYTES = 4 * MEM_PAGE_BYTES,
};

static const uint32_t mem_reserve_grants[MEM_ACC_FIRST_DYNAMIC] = {
    [MEM_ACC_RES_COMMIT] = 3, [MEM_ACC_RES_CKPT] = 2,   [MEM_ACC_RES_CLEAN] = 1,
    [MEM_ACC_RES_ERROR] = 1,  [MEM_ACC_RES_SYSTXN] = 1,
};

static uint64_t mem_slabs_for(uint64_t bytes)
{
    return bytes / MEM_SLAB_BYTES + (bytes % MEM_SLAB_BYTES != 0);
}

/* T: the caller's fixed tables for this arena, plus the account table for statements_max. */
static uint64_t mem_table_slabs(const struct mem_terms *terms, uint32_t n_workers, uint32_t slab_count,
                                uint32_t statements_max)
{
    uint64_t bytes = terms->fixed_bytes(slab_count, n_workers, statements_max, terms->ctx);
    uint64_t accounts = (MEM_ACCOUNTS_BASE + 4ull * statements_max) * sizeof(struct mem_account_entry);
    return ckd_add(&bytes, bytes, accounts) ? UINT64_MAX / MEM_SLAB_BYTES : mem_slabs_for(bytes);
}

/* O: the frame headers, page-table entries, slab state and free-stack link of every slab. */
static uint64_t mem_overhead_slabs(uint64_t slab_count)
{
    return mem_slabs_for(slab_count * (MEM_SLAB_BYTES / MEM_PAGE_BYTES * MEM_FRAME_TABLE_BYTES + MEM_SLAB_TABLE_BYTES));
}

static uint32_t mem_cache_floor(uint32_t n_workers)
{
    return (uint32_t)mem_slabs_for((96ull + 16ull * n_workers) * MEM_PAGE_BYTES);
}

/* The slabs held besides T and O: the reserves, the cache floor, worker scratch, the admission and transaction floors,
 * the CLI, and the accounts of one open database. */
static uint64_t mem_floor_slabs(const struct mem_terms *terms, uint32_t n_workers)
{
    return (uint64_t)MEM_RESERVE_SLABS + mem_cache_floor(n_workers) + 2ull * n_workers + MEM_ADMISSION_FLOOR_SLABS +
           MEM_TXN_SLABS + terms->cli_slabs + terms->db_slabs;
}

bool mem_min_arena_slabs(const struct mem_terms *terms, uint32_t n_workers, uint32_t *out)
{
    *out = 0;
    uint64_t floor = mem_floor_slabs(terms, n_workers);
    uint64_t slab_count = 0;
    // T and O only grow with the arena, so the sequence rises from zero and stops at the smallest fixed point.
    for (uint32_t round = 0; round < MEM_SIZING_ROUNDS; round++) {
        uint64_t needed = mem_table_slabs(terms, n_workers, (uint32_t)slab_count, MEM_STATEMENTS_FLOOR) +
                          mem_overhead_slabs(slab_count) + floor;
        if (needed >= UINT32_MAX) return false;
        if (needed == slab_count) {
            *out = (uint32_t)slab_count;
            return true;
        }
        slab_count = needed;
    }
    return false;
}

static uint32_t mem_statements_for(const struct mem_terms *terms, uint32_t n_workers, uint32_t slab_count,
                                   uint64_t table_slabs)
{
    uint64_t held =
        table_slabs + mem_overhead_slabs(slab_count) + mem_floor_slabs(terms, n_workers) - MEM_PARKED_FLOOR_SLABS;
    uint64_t spare = slab_count > held ? (slab_count - held) / 3 : 0;
    return spare < MEM_STATEMENTS_FLOOR ? MEM_STATEMENTS_FLOOR
                                        : (uint32_t)(spare > MEM_STATEMENTS_CAP ? MEM_STATEMENTS_CAP : spare);
}

static cn_status mem_limit_error(struct base_error *err, uint64_t minimum)
{
    static const char prefix[] = "memory limit below the minimum of ";
    char message[sizeof(prefix) + 32];
    memcpy(message, prefix, sizeof(prefix) - 1);
    size_t offset = sizeof(prefix) - 1;
    char digits[20];
    uint32_t n = 0;
    do {
        digits[n++] = (char)('0' + minimum % 10);
        minimum /= 10;
    } while (minimum != 0);
    while (n > 0) message[offset++] = digits[--n];
    memcpy(message + offset, " bytes", sizeof(" bytes"));
    return base_error_set(err, CN_ERR_LIMIT_TOO_SMALL, 0, message);
}

static void mem_free_push(mem_runtime *runtime, uint32_t index)
{
    uint64_t head = atomic_load_explicit(&runtime->free_head, memory_order_relaxed);
    uint64_t replaced = 0;
    do {
        atomic_store_explicit(&runtime->free_next[index], (uint32_t)head, memory_order_relaxed);
        replaced = ((head >> 32) + 1) << 32 | (index + 1u);
    } while (!atomic_compare_exchange_weak_explicit(&runtime->free_head, &head, replaced, memory_order_release,
                                                    memory_order_relaxed));
}

// The tag in the high half changes on every pop and push, so the CAS fails for a head that was popped and pushed back.
static bool mem_free_pop(mem_runtime *runtime, uint32_t *index)
{
    uint64_t head = atomic_load_explicit(&runtime->free_head, memory_order_acquire);
    for (;;) {
        uint32_t top = (uint32_t)head;
        if (top == 0) return false;
        uint32_t next = atomic_load_explicit(&runtime->free_next[top - 1], memory_order_relaxed);
        uint64_t replaced = ((head >> 32) + 1) << 32 | next;
        if (atomic_compare_exchange_weak_explicit(&runtime->free_head, &head, replaced, memory_order_acquire,
                                                  memory_order_acquire)) {
            *index = top - 1;
            return true;
        }
    }
}

/* Commits the next slab above the high-water mark. CN_EOF when the whole arena is committed. */
static cn_status mem_commit_next(mem_runtime *runtime, uint32_t *index)
{
    os_mutex_lock(&runtime->budget_lock);
    uint32_t fresh = atomic_load_explicit(&runtime->fresh_slabs, memory_order_relaxed);
    cn_status status = CN_EOF;
    if (fresh < runtime->slab_count) {
        status = runtime->commit(runtime->base + (uint64_t)fresh * MEM_SLAB_BYTES, MEM_SLAB_BYTES);
        if (status == CN_OK) {
            *index = fresh;
            atomic_store_explicit(&runtime->fresh_slabs, fresh + 1, memory_order_relaxed);
        } else {
            atomic_fetch_add_explicit(&runtime->commit_failures, 1, memory_order_relaxed);
            status = runtime->scope == MEM_SCOPE_PROCESS ? CN_ERR_MEMORY_LIMIT : CN_ERR_OS_COMMIT;
        }
    }
    os_mutex_unlock(&runtime->budget_lock);
    return status;
}

cn_status mem_slab_take(mem_runtime *runtime, mem_account account, uint8_t state, mem_slab *out)
{
    out->ptr = nullptr;
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_relaxed);
    do {
        if (mem_word_used(word) >= mem_word_granted(word)) return CN_ERR_NO_GRANT;
    } while (!atomic_compare_exchange_weak_explicit(&entry->grant_used, &word, word + 1, memory_order_seq_cst,
                                                    memory_order_relaxed));
    uint32_t used = mem_word_used(word) + 1;
    // Grants never exceed the arena, and a slab is pushed before its use is dropped, so there is always a slab that is
    // free or above the high-water mark. Retrying waits out a pusher that is still in flight.
    uint32_t index = 0;
    for (;;) {
        if (mem_free_pop(runtime, &index)) break;
        cn_status status = mem_commit_next(runtime, &index);
        if (status == CN_OK) break;
        if (status != CN_EOF) {
            // Gives the use back as a put does, so that a shrink request it was holding up is met.
            atomic_fetch_sub_explicit(&entry->grant_used, 1, memory_order_seq_cst);
            if (atomic_load_explicit(&entry->shrink_wanted, memory_order_seq_cst) != 0)
                mem_grant_reclaim(runtime, account);
            return status;
        }
    }
    uint32_t peak = atomic_load_explicit(&entry->peak, memory_order_relaxed);
    while (peak < used && !atomic_compare_exchange_weak_explicit(&entry->peak, &peak, used, memory_order_relaxed,
                                                                 memory_order_relaxed));
    runtime->slab_state[index] = state;
    runtime->slab_owner[index] = account;
    out->ptr = runtime->base + (uint64_t)index * MEM_SLAB_BYTES;
    mem_unpoison(out->ptr, MEM_SLAB_BYTES);
    return CN_OK;
}

void mem_slab_give(mem_runtime *runtime, mem_account account, void *ptr, uint8_t state)
{
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    uint64_t offset = (uint64_t)((uint8_t *)ptr - runtime->base);
    CN_ASSERT((uint8_t *)ptr >= runtime->base && offset % MEM_SLAB_BYTES == 0);
    uint32_t index = (uint32_t)(offset / MEM_SLAB_BYTES);
    CN_ASSERT(index >= runtime->header_slabs && index < runtime->slab_count && runtime->slab_state[index] == state &&
              runtime->slab_owner[index] == account);
    runtime->slab_state[index] = MEM_SLAB_FREE;
    mem_poison(ptr, MEM_SLAB_BYTES);
    mem_free_push(runtime, index);
    uint64_t word = atomic_fetch_sub_explicit(&entry->grant_used, 1, memory_order_seq_cst);
    CN_ASSERT(mem_word_used(word) != 0);
    // Pairs with the store and reclaim of the shrink request: one of the two sides sees the other.
    if (atomic_load_explicit(&entry->shrink_wanted, memory_order_seq_cst) != 0) mem_grant_reclaim(runtime, account);
}

static uint8_t mem_slab_state_of(mem_account account)
{
    return account == MEM_ACC_CACHE ? MEM_SLAB_FRAMES : MEM_SLAB_OWNED;
}

#ifdef MEM_TEST_FAULTS
static _Atomic uint64_t calls, fail_at;

void mem_test_fail_nth(uint64_t nth)
{
    atomic_store(&fail_at, nth);
}
uint64_t mem_test_calls(void)
{
    return atomic_load(&calls);
}
bool mem_test_fail(void)
{
    return atomic_fetch_add(&calls, 1) + 1 == atomic_load(&fail_at);
}
#endif

cn_status mem_slab_get(mem_runtime *runtime, mem_account account, mem_slab *out)
{
    if (mem_test_fail()) {
        *out = (mem_slab){0};
        return CN_ERR_NO_GRANT;
    }
    return mem_slab_take(runtime, account, mem_slab_state_of(account), out);
}

void mem_slab_put(mem_runtime *runtime, mem_account account, mem_slab slab)
{
    mem_slab_give(runtime, account, slab.ptr, mem_slab_state_of(account));
}

static void mem_fixed_account_init(mem_runtime *runtime, mem_account account, uint32_t granted, uint32_t used,
                                   uint8_t state)
{
    struct mem_account_entry *entry = &runtime->accounts[account];
    atomic_init(&entry->grant_used, (uint64_t)granted << 32 | used);
    atomic_init(&entry->peak, used);
    entry->state = state;
    runtime->granted_total += granted;
}

/* Places the runtime and its tables in the first slabs, which the caller has committed. */
static mem_runtime *mem_runtime_place(uint8_t *base, uint32_t slab_count, uint32_t account_count)
{
    mem_runtime *runtime = (mem_runtime *)base;
    *runtime = (mem_runtime){.base = base, .slab_count = slab_count, .account_count = account_count};
    uint64_t offset = (sizeof(mem_runtime) + 63) / 64 * 64;
    runtime->accounts = (struct mem_account_entry *)(base + offset);
    offset += (uint64_t)account_count * sizeof(struct mem_account_entry);
    runtime->free_next = (_Atomic uint32_t *)(base + offset);
    offset += (uint64_t)slab_count * sizeof(uint32_t);
    runtime->slab_owner = (mem_account *)(base + offset);
    offset += (uint64_t)slab_count * sizeof(mem_account);
    runtime->slab_state = base + offset;
    memset(runtime->accounts, 0, (uint64_t)account_count * sizeof(struct mem_account_entry));
    memset(runtime->slab_state, MEM_SLAB_FREE, slab_count);
    memset(runtime->slab_owner, 0, (uint64_t)slab_count * sizeof(mem_account));
    for (uint32_t id = MEM_ACC_FIRST_DYNAMIC; id < account_count; id++)
        runtime->accounts[id].next_closed = (mem_account)(id + 1 < account_count ? id + 1 : 0);
    runtime->closed_head = MEM_ACC_FIRST_DYNAMIC;
    runtime->account_high = MEM_ACC_FIRST_DYNAMIC;
    return runtime;
}

static uint64_t mem_header_bytes(uint32_t slab_count, uint32_t account_count)
{
    return (sizeof(mem_runtime) + 63) / 64 * 64 + (uint64_t)account_count * sizeof(struct mem_account_entry) +
           (uint64_t)slab_count * (sizeof(uint32_t) + sizeof(mem_account) + 1);
}

cn_status mem_runtime_init(uint64_t limit, uint32_t n_workers, uint32_t scope, const struct mem_terms *terms,
                           mem_runtime **out, struct base_error *err)
{
    *out = nullptr;
    if (n_workers == 0 || n_workers > MEM_WORKERS_MAX || scope > MEM_SCOPE_PROCESS || terms->fixed_bytes == nullptr)
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "worker count, memory scope or sizing out of range");
    uint64_t engine_fixed_bytes = CN_IMAGE_BYTES + (uint64_t)n_workers * MEM_STACK_BYTES;
    uint64_t fixed_part = engine_fixed_bytes;
    if (scope == MEM_SCOPE_PROCESS) {
        uint64_t private_bytes = 0, peak_bytes = 0;
        cn_status status = os_process_memory(&private_bytes, &peak_bytes);
        if (status != CN_OK) return base_error_set(err, status, 0, "cannot read the process's private memory");
        // The workers start after the arena exists, so their stacks are not in the reading yet.
        if (ckd_add(&fixed_part, private_bytes,
                    MEM_OS_SLACK + MEM_MAP_PARTIAL_BYTES +
                        (uint64_t)n_workers * (MEM_STACK_BYTES + MEM_OS_THREAD_BYTES)))
            return base_error_set(err, CN_ERR_INTERNAL, 0, "process memory out of range");
    }
    uint32_t min_slabs = 0;
    uint64_t minimum = 0;
    bool sized = mem_min_arena_slabs(terms, n_workers, &min_slabs);
    uint64_t min_bytes = (uint64_t)min_slabs * MEM_SLAB_BYTES;
    if (scope == MEM_SCOPE_PROCESS) min_bytes += (min_bytes * MEM_MAP_COST + MEM_MAP_RANGE - 1) / MEM_MAP_RANGE;
    if (!sized || ckd_add(&minimum, fixed_part, min_bytes))
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "the fixed tables fit no arena");
    if (limit < minimum) return mem_limit_error(err, minimum);
    uint64_t usable = limit - fixed_part;
    // Under the cap, the arena and its mapping together fill what is left.
    if (scope == MEM_SCOPE_PROCESS && ckd_mul(&usable, usable, (uint64_t)MEM_MAP_RANGE))
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "memory limit above the largest arena");
    if (scope == MEM_SCOPE_PROCESS) usable /= MEM_MAP_RANGE + MEM_MAP_COST;
    uint32_t slab_count = 0;
    if (!base_narrow_u32(usable / MEM_SLAB_BYTES, &slab_count) || slab_count == UINT32_MAX)
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "memory limit above the largest arena");
    uint64_t arena_bytes = (uint64_t)slab_count * MEM_SLAB_BYTES;

    // T needs statements_max and statements_max needs T. The second pass never raises the count of the first.
    uint32_t first_statements = mem_statements_for(terms, n_workers, slab_count,
                                                   mem_table_slabs(terms, n_workers, slab_count, MEM_STATEMENTS_FLOOR));
    uint32_t statements_max = mem_statements_for(terms, n_workers, slab_count,
                                                 mem_table_slabs(terms, n_workers, slab_count, first_statements));
    uint32_t account_count = MEM_ACCOUNTS_BASE + 4 * statements_max;
    uint64_t fixed_slabs =
        mem_table_slabs(terms, n_workers, slab_count, statements_max) + mem_overhead_slabs(slab_count);
    if (fixed_slabs + mem_floor_slabs(terms, n_workers) > slab_count)
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "the fixed tables outgrow the arena");
    uint32_t header_slabs = (uint32_t)mem_slabs_for(mem_header_bytes(slab_count, account_count));
    CN_ASSERT(header_slabs <= fixed_slabs);

    void *reserved = nullptr;
    if (os_mem_reserve(arena_bytes, &reserved) != CN_OK)
        return base_error_set(err, CN_ERR_OS_COMMIT, 0, "the OS refused to reserve the memory arena");
    uint32_t committed_slabs = terms->commit_all ? slab_count : header_slabs;
    if (os_mem_commit(reserved, (uint64_t)committed_slabs * MEM_SLAB_BYTES) != CN_OK) {
        os_mem_release(reserved, arena_bytes);
        return base_error_set(err, CN_ERR_OS_COMMIT, 0, "the OS refused to commit the memory arena");
    }

    mem_runtime *runtime = mem_runtime_place(reserved, slab_count, account_count);
    os_mutex_init(&runtime->budget_lock, OS_RANK_MEMORY_BUDGET);
    runtime->limit = limit;
    runtime->arena_bytes = arena_bytes;
    runtime->engine_fixed_bytes = engine_fixed_bytes;
    runtime->header_slabs = header_slabs;
    runtime->scope = scope;
    runtime->commit = os_mem_commit;
    runtime->statements_max = statements_max;
    if (terms->db_fixed_bytes != nullptr)
        runtime->db_fixed_slabs =
            (uint32_t)mem_slabs_for(terms->db_fixed_bytes(slab_count, n_workers, statements_max, terms->ctx));
    runtime->cache_floor = mem_cache_floor(n_workers);
    for (uint32_t i = 0; i < header_slabs; i++) runtime->slab_state[i] = MEM_SLAB_OWNED;
    atomic_init(&runtime->fresh_slabs, committed_slabs);
    // Pushed from the top, so the lowest addresses come out first.
    for (uint32_t i = committed_slabs; i > header_slabs; i--) mem_free_push(runtime, i - 1);
    mem_poison(runtime->base + (uint64_t)header_slabs * MEM_SLAB_BYTES,
               (uint64_t)(committed_slabs - header_slabs) * MEM_SLAB_BYTES);
    mem_fixed_account_init(runtime, MEM_ACC_FIXED, (uint32_t)fixed_slabs, header_slabs, MEM_ACCOUNT_FIXED);
    mem_fixed_account_init(runtime, MEM_ACC_CACHE, runtime->cache_floor, 0, MEM_ACCOUNT_GROWABLE);
    runtime->accounts[MEM_ACC_CACHE].floor = runtime->cache_floor;
    for (mem_account id = MEM_ACC_RES_COMMIT; id < MEM_ACC_FIRST_DYNAMIC; id++)
        mem_fixed_account_init(runtime, id, mem_reserve_grants[id], 0, MEM_ACCOUNT_FIXED);
    runtime->admit_ceiling = slab_count - runtime->granted_total;
    CN_ASSERT(runtime->granted_total <= slab_count);
    *out = runtime;
    return CN_OK;
}

void mem_runtime_deinit(mem_runtime *runtime)
{
    if (runtime == nullptr) return;
    CN_ASSERT(runtime->queue_head[MEM_LANE_STATEMENT] == nullptr &&
              runtime->queue_head[MEM_LANE_BACKGROUND] == nullptr);
    for (uint32_t id = 0; id < runtime->account_count; id++) {
        uint64_t word = atomic_load_explicit(&runtime->accounts[id].grant_used, memory_order_relaxed);
        CN_ASSERT(id < MEM_ACC_FIRST_DYNAMIC ? mem_word_used(word) == (id == MEM_ACC_FIXED ? runtime->header_slabs : 0)
                                             : runtime->accounts[id].state == MEM_ACCOUNT_CLOSED);
    }
    uint8_t *base = runtime->base;
    uint64_t arena_bytes = runtime->arena_bytes;
    uint64_t committed = (uint64_t)atomic_load_explicit(&runtime->fresh_slabs, memory_order_relaxed) * MEM_SLAB_BYTES;
    os_mutex_deinit(&runtime->budget_lock);
    mem_unpoison(base, committed);
    os_mem_release(base, arena_bytes);
}

void mem_stats_read(mem_runtime *runtime, struct mem_stats *out)
{
    *out = (struct mem_stats){.limit = runtime->limit,
                              .arena_bytes = runtime->arena_bytes,
                              .image_bytes = CN_IMAGE_BYTES,
                              .scope = runtime->scope};
    os_mutex_lock(&runtime->budget_lock);
    out->arena_committed = (uint64_t)atomic_load_explicit(&runtime->fresh_slabs, memory_order_relaxed) * MEM_SLAB_BYTES;
    // Commits never shrink before the close, so the high-water mark is the peak.
    out->engine_peak = runtime->engine_fixed_bytes + out->arena_committed;
    out->commit_failures = atomic_load_explicit(&runtime->commit_failures, memory_order_relaxed);
    for (uint32_t id = 0; id < runtime->account_high; id++) {
        const struct mem_account_entry *entry = &runtime->accounts[id];
        if (entry->state == MEM_ACCOUNT_CLOSED) continue;
        uint32_t slot = id < MEM_ACC_FIRST_DYNAMIC ? id : MEM_ACC_FIRST_DYNAMIC;
        out->used_slabs[slot] += mem_word_used(atomic_load_explicit(&entry->grant_used, memory_order_relaxed));
        out->peak_slabs[slot] += atomic_load_explicit(&entry->peak, memory_order_relaxed);
    }
    out->admissions_waiting = runtime->waiting;
    os_mutex_unlock(&runtime->budget_lock);
}

uint32_t mem_statements_max(const mem_runtime *runtime)
{
    return runtime->statements_max;
}
