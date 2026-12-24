/* Helpers for the mem tests: runtimes a number of slabs above the minimum, and the arena invariants. */
#ifndef CN_MEM_TEST_H
#define CN_MEM_TEST_H

#include "cn_test.h"
#include "mem_internal.h"

static inline uint64_t mem_test_clamp(uint64_t value, uint64_t low, uint64_t high)
{
    return value < low ? low : value > high ? high : value;
}

/* The tables of T at this arena, as 01-memory.md lists them, with statements_max at its floor of 4 and one open
 * database. mem adds its own account table. */
static inline uint64_t mem_test_fixed_bytes(uint32_t arena_slabs, uint32_t n_workers, uint32_t, void *ctx)
{
    (void)ctx;
    uint64_t arena = (uint64_t)arena_slabs * MEM_SLAB_BYTES, statements = 4;
    uint64_t txn = mem_test_clamp(arena / 524288, 16, 1024), connections = mem_test_clamp(arena / 1048576, 4, 1024);
    uint64_t views = txn + statements + 2 + 4;
    return txn * 1024 + txn * 2 * 8 + (txn + statements) * 16 + views * 256 +
           mem_test_clamp(arena / 262144, 256, 65536) * 32 + 1024 * 4 + 64 * 32 +
           mem_test_clamp(arena / 65536, 256, 65536) * 256 + 32 * 512 + 3ull * MEM_SLAB_BYTES + 5ull * MEM_SLAB_BYTES +
           (connections + 4 * statements + 64) * 32 + 512 + connections * (256 + 256) + 2ull * MEM_SLAB_BYTES +
           mem_test_clamp(arena / 262144, 64, 4096) * 32 + (statements + 16) * 48 + 896ull * n_workers;
}

static const struct mem_terms mem_test_terms = {.fixed_bytes = mem_test_fixed_bytes};

static inline uint64_t mem_test_min_limit(const struct mem_terms *terms, uint32_t n_workers)
{
    uint32_t min_slabs = 0;
    if (!mem_min_arena_slabs(terms, n_workers, &min_slabs)) return 0;
    return CN_IMAGE_BYTES + (uint64_t)n_workers * MEM_STACK_BYTES + (uint64_t)min_slabs * MEM_SLAB_BYTES;
}

/* An engine-scope runtime for one worker, with extra_slabs above the minimum arena. */
static inline mem_runtime *mem_test_runtime(uint32_t extra_slabs)
{
    mem_runtime *runtime = nullptr;
    struct base_error err;
    uint64_t limit = mem_test_min_limit(&mem_test_terms, 1) + (uint64_t)extra_slabs * MEM_SLAB_BYTES;
    if (mem_runtime_init(limit, 1, MEM_SCOPE_ENGINE, &mem_test_terms, &runtime, &err) != CN_OK) return nullptr;
    return runtime;
}

static inline uint32_t mem_test_used(mem_runtime *runtime, mem_account account)
{
    return mem_word_used(atomic_load_explicit(&runtime->accounts[account].grant_used, memory_order_relaxed));
}

static inline uint32_t mem_test_granted(mem_runtime *runtime, mem_account account)
{
    return mem_word_granted(atomic_load_explicit(&runtime->accounts[account].grant_used, memory_order_relaxed));
}

/* The used slabs fit the commit, the commit fits the arena, no account is above its grant, the grants fit the arena,
 * the runtime's totals match the accounts, and exactly the used slabs are out of the free state. */
static inline bool mem_test_invariants(mem_runtime *runtime)
{
    uint64_t used_total = 0, granted_total = 0, admitted_total = 0, background_total = 0, wanted_total = 0,
             txn_total = 0;
    for (uint32_t id = 0; id < runtime->account_high; id++) {
        const struct mem_account_entry *entry = &runtime->accounts[id];
        if (entry->state == MEM_ACCOUNT_CLOSED) continue;
        uint32_t used = mem_test_used(runtime, (mem_account)id), granted = mem_test_granted(runtime, (mem_account)id);
        if (used > granted) return false;
        used_total += used;
        granted_total += granted;
        admitted_total += entry->state == MEM_ACCOUNT_ADMITTED || entry->state == MEM_ACCOUNT_BACKGROUND ||
                                  entry->state == MEM_ACCOUNT_TXN
                              ? granted
                              : 0;
        background_total += entry->state == MEM_ACCOUNT_BACKGROUND ? granted : 0;
        txn_total += entry->state == MEM_ACCOUNT_TXN ? granted : 0;
        wanted_total += atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    }
    if (admitted_total != runtime->admitted_total || background_total != runtime->background_granted ||
        txn_total != runtime->txn_granted || wanted_total != runtime->shrink_outstanding)
        return false;
    uint64_t taken = 0;
    for (uint32_t i = 0; i < runtime->slab_count; i++) taken += runtime->slab_state[i] != MEM_SLAB_FREE;
    struct mem_stats stats;
    mem_stats_read(runtime, &stats);
    return used_total * MEM_SLAB_BYTES <= stats.arena_committed && stats.arena_committed <= stats.arena_bytes &&
           granted_total == runtime->granted_total && granted_total <= runtime->slab_count && taken == used_total;
}

/* A small deterministic generator for random sequences. */
static inline uint32_t mem_test_next(uint64_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return (uint32_t)(*state >> 32);
}

static inline uint32_t mem_test_free(const mem_runtime *runtime)
{
    return runtime->slab_count - runtime->granted_total;
}

/* Admits min_slabs to want_slabs, which must succeed on the first call. 0 otherwise. */
static inline mem_account mem_test_admit_now(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs,
                                             uint32_t flags)
{
    struct mem_admission queue = {0};
    mem_account account = 0;
    if (mem_admit(runtime, min_slabs, want_slabs, flags, &queue, &account) != CN_OK) return 0;
    return account;
}

static inline void mem_test_put_all(mem_runtime *runtime, mem_account account, mem_slab *slabs, uint32_t *count)
{
    while (*count > 0) mem_slab_put(runtime, account, slabs[--*count]);
}

#endif
