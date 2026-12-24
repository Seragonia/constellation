/* Private to mem/: the runtime kept at the start of the arena and the helpers the mem files share. */
#ifndef CN_MEM_INTERNAL_H
#define CN_MEM_INTERNAL_H

#include "mem.h"
#include "os.h"

#ifdef MEM_TEST_FAULTS
bool mem_test_fail(void);
#else
static inline bool mem_test_fail(void)
{
    return false;
}
#endif

#ifdef __SANITIZE_ADDRESS__
#include <sanitizer/asan_interface.h>
#define MEM_ASAN 1
#else
#define MEM_ASAN 0
#endif

/* At least the mapped image of each shipped binary, the library and the CLI, rounded up to 64 KiB (u_mem_image_budget
 * checks the built ones). A program that links the engine in is charged the same. */
#define CN_IMAGE_BYTES 6291456u

enum : uint32_t {
    MEM_RESERVE_SLABS = 8,
    /* Slabs that only admissions may take: one running statement, the parked floors and one background task. */
    MEM_ADMISSION_FLOOR_SLABS = MEM_STATEMENT_MIN_SLABS + MEM_PARKED_FLOOR_SLABS + MEM_BACKGROUND_MIN_SLABS,
    MEM_CHUNK_HEADER_BYTES = MEM_SLAB_BYTES - MEM_CHUNK_ALLOC_MAX,
    MEM_CHUNK_ALIGN_MAX = MEM_CHUNK_HEADER_BYTES,
    MEM_WORKERS_MAX = 256,
};

enum : uint32_t { MEM_LANE_STATEMENT, MEM_LANE_BACKGROUND, MEM_LANES };

enum mem_slab_state : uint8_t { MEM_SLAB_FREE, MEM_SLAB_FRAMES, MEM_SLAB_OWNED, MEM_SLAB_POOL };

enum mem_account_state : uint8_t {
    MEM_ACCOUNT_CLOSED,
    MEM_ACCOUNT_FIXED,    /* the fixed tables and the reserves: never grow */
    MEM_ACCOUNT_GROWABLE, /* the cache */
    MEM_ACCOUNT_OPEN,
    MEM_ACCOUNT_ADMITTED,
    MEM_ACCOUNT_BACKGROUND,
    MEM_ACCOUNT_TXN, /* a transaction's account from the transaction floor: admitted, never shrunk */
};

struct mem_account_entry {
    /* granted << 32 | used, so that a lock-free get never goes past a grant that the budget lock is shrinking. */
    alignas(32) _Atomic uint64_t grant_used;
    _Atomic uint32_t peak;
    _Atomic uint32_t shrink_wanted; /* written under the budget lock */
    uint32_t floor;                 /* the grant never shrinks below it */
    mem_account next_closed;
    uint8_t state;
    bool retired;      /* mem_account_retire: closes itself at its last put */
    const void *owner; /* mem_account_owner, under the budget lock */
};
static_assert(sizeof(struct mem_account_entry) == 32);

struct mem_runtime {
    /* tag << 32 | (slab index + 1); 0 when empty. It is alone on its cache line, because every get and put swings
     * it. */
    alignas(64) _Atomic uint64_t free_head;
    uint8_t free_head_padding[56];
    os_mutex budget_lock;
    uint8_t *base;
    uint8_t *slab_state;
    mem_account *slab_owner;
    _Atomic uint32_t *free_next;
    struct mem_account_entry *accounts;
    uint64_t limit;
    uint64_t arena_bytes;
    uint64_t engine_fixed_bytes; /* image and worker stacks */
    _Atomic uint64_t commit_failures;
    cn_status (*commit)(void *addr, uint64_t bytes); /* os_mem_commit; tests make it fail */
    /* Under the budget lock: one FIFO lane for statements and one for background tasks, linked through the callers'
     * objects. */
    struct mem_admission *queue_head[MEM_LANES];
    struct mem_admission *queue_tail[MEM_LANES];
    uint32_t slab_count;
    uint32_t header_slabs;
    uint32_t account_count;
    uint32_t cache_floor;
    uint32_t admit_ceiling; /* arena less fixed tables, reserves and the cache floor */
    uint32_t scope;
    uint32_t statements_max;
    _Atomic uint32_t fresh_slabs; /* committed high-water mark; grows under the budget lock */
    _Atomic uint32_t admission_word;
    /* Under the budget lock. */
    uint32_t granted_total;
    uint32_t admitted_total;
    uint32_t background_granted;
    uint32_t txn_granted;     /* slabs of MEM_ACCOUNT_TXN accounts */
    uint32_t retired_granted; /* slabs of retired accounts, which only the host's batch releases give back */
    uint32_t shrink_outstanding;
    uint32_t waiting;
    uint32_t account_high;
    uint32_t db_shares;      /* databases holding their share of the commit and checkpoint reserves */
    uint32_t db_fixed_slabs; /* MEM_ACC_FIXED's share of each database after the first */
    mem_account closed_head;
};

static inline uint32_t mem_word_granted(uint64_t word)
{
    return (uint32_t)(word >> 32);
}

static inline uint32_t mem_word_used(uint64_t word)
{
    return (uint32_t)word;
}

/* The entry of an open account; traps on a closed or unknown one. */
static inline struct mem_account_entry *mem_account_entry(mem_runtime *runtime, mem_account account)
{
    CN_ASSERT(account < runtime->account_count && runtime->accounts[account].state != MEM_ACCOUNT_CLOSED);
    return &runtime->accounts[account];
}

static inline void mem_poison(const void *addr, size_t bytes)
{
#if MEM_ASAN
    __asan_poison_memory_region(addr, bytes);
#else
    (void)addr;
    (void)bytes;
#endif
}

static inline void mem_unpoison(const void *addr, size_t bytes)
{
#if MEM_ASAN
    __asan_unpoison_memory_region(addr, bytes);
#else
    (void)addr;
    (void)bytes;
#endif
}

/* The smallest arena, in slabs, for n_workers under terms: the A of the minimum limit. False when none fits. */
bool mem_min_arena_slabs(const struct mem_terms *terms, uint32_t n_workers, uint32_t *out);

/* mem_slab_get and mem_slab_put, with the slab state in which the caller holds the slab. */
[[nodiscard]] cn_status mem_slab_take(mem_runtime *runtime, mem_account account, uint8_t state, mem_slab *out);
void mem_slab_give(mem_runtime *runtime, mem_account account, void *ptr, uint8_t state);

/* Shrinks the unused grant of the account toward its shrink request, closes a retired account at its last slab, and
 * wakes the admission queue. Tolerates an account that a concurrent put has closed. */
void mem_grant_reclaim(mem_runtime *runtime, mem_account account);

#endif
