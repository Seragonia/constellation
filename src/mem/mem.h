/* Layer 2: the arena, slabs, accounts, grants, admission, chunks, pools, and the engine's lock ranks. */
#ifndef CN_MEM_H
#define CN_MEM_H

#include "base.h"

enum : uint32_t {
    MEM_SLAB_BYTES = 65536,
    MEM_CHUNK_ALLOC_MAX = 65472,
    MEM_STACK_BYTES = 262144,
    MEM_STATEMENT_MIN_SLABS = 13,
    MEM_BACKGROUND_MIN_SLABS = 8,
};

/* Locks are taken only in increasing rank; os_mutex_init, the latches and the gates take these. */
enum mem_lock_rank : uint8_t {
    MEM_RANK_KEY_GUARD = 1,
    MEM_RANK_FREEZE_GATE = 2,
    MEM_RANK_TREE_LATCH = 3,
    MEM_RANK_SPACE_MAP_LATCH = 4,
    MEM_RANK_PAGE_TABLE_STRIPE = 5,
    MEM_RANK_CLOCK = 6,
    MEM_RANK_SM_STATE = 7,
    MEM_RANK_COMMIT_QUEUE = 8,
    MEM_RANK_TXN_TABLES = 9,
    MEM_RANK_MEMORY_BUDGET = 10,
    MEM_RANK_RUN_QUEUE = 11,
    MEM_RANK_IO_POOL = 12,
};

enum : uint32_t { MEM_SCOPE_ENGINE = 0, MEM_SCOPE_PROCESS = 1 };
enum : uint32_t { MEM_ADMIT_BACKGROUND = 1 };

typedef struct mem_runtime mem_runtime;
typedef uint16_t mem_account;
typedef struct mem_slab {
    void *ptr;
} mem_slab;

enum : mem_account {
    MEM_ACC_FIXED,
    MEM_ACC_CACHE,
    MEM_ACC_RES_COMMIT,
    MEM_ACC_RES_CKPT,
    MEM_ACC_RES_CLEAN,
    MEM_ACC_RES_ERROR,
    MEM_ACC_RES_SYSTXN,
    MEM_ACC_PLANCACHE,
    MEM_ACC_FIRST_DYNAMIC
};

/* Slabs of one account with a bump pointer; each slab starts with a 64-byte header holding the runtime pointer and
 * the next-slab link, hence MEM_CHUNK_ALLOC_MAX. */
typedef struct mem_chunk {
    void *first;
    void *current;
    uint32_t offset;
    mem_account account;
} mem_chunk;

typedef struct mem_pool {
    mem_runtime *runtime;
    void *slabs;
    void *free_objects;
    uint32_t object_size;
    uint32_t count;
    mem_account account;
} mem_pool;

/* An admission's place in the FIFO queue: zero before the first call. After CN_WAIT the caller parks until
 * *word != value, then calls again with the same object. */
struct mem_admission {
    _Atomic uint32_t *word;
    uint32_t value;
    uint64_t ticket;
};

/* used_slabs and peak_slabs are per fixed account; the last entry sums every dynamic account. */
struct mem_stats {
    uint64_t limit;
    uint64_t arena_bytes;
    uint64_t arena_committed;
    uint64_t engine_peak;
    uint64_t commit_failures;
    uint64_t os_cap_hits;
    uint32_t used_slabs[MEM_ACC_FIRST_DYNAMIC + 1];
    uint32_t peak_slabs[MEM_ACC_FIRST_DYNAMIC + 1];
    uint32_t scope;
    uint32_t admissions_waiting;
};

/* Any thread unless stated. */
[[nodiscard]] cn_status mem_runtime_init(uint64_t limit, uint32_t n_workers, uint32_t scope, mem_runtime **out,
                                         struct base_error *err);
/* Single owner, after every worker stopped. */
void mem_runtime_deinit(mem_runtime *runtime);

[[nodiscard]] cn_status mem_account_open(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs,
                                         mem_account *out);
/* Returns every slab; traps if any is still in use. */
void mem_account_close(mem_runtime *runtime, mem_account account);

/* CN_ERR_NO_GRANT when the account is at its grant. */
[[nodiscard]] cn_status mem_slab_get(mem_runtime *runtime, mem_account account, mem_slab *out);
void mem_slab_put(mem_runtime *runtime, mem_account account, mem_slab slab);
/* Never waits; false means spill. */
bool mem_grant_grow(mem_runtime *runtime, mem_account account, uint32_t extra_slabs);
/* Slabs the scheduler asks the account to give back at its next morsel boundary. */
uint32_t mem_grant_shrink_request(mem_runtime *runtime, mem_account account);

[[nodiscard]] cn_status mem_chunk_init(mem_runtime *runtime, mem_account account, mem_chunk *chunk);
/* size at most MEM_CHUNK_ALLOC_MAX; the memory lives until the chunk is reset. */
[[nodiscard]] cn_status mem_chunk_alloc(mem_chunk *chunk, uint32_t size, uint32_t align, void **out);
/* Returns every slab but the first. */
void mem_chunk_reset(mem_chunk *chunk);
void mem_chunk_deinit(mem_chunk *chunk);

/* Sized once; never grows. The caller serializes get and put. */
[[nodiscard]] cn_status mem_pool_init(mem_runtime *runtime, mem_account account, uint32_t object_size, uint32_t count,
                                      mem_pool *pool);
/* nullptr when empty. */
void *mem_pool_get(mem_pool *pool);
void mem_pool_put(mem_pool *pool, void *object);
void mem_pool_deinit(mem_pool *pool);

/* zlib-style hooks on a mem_chunk of the calling statement: nullptr above MEM_CHUNK_ALLOC_MAX or over grant. */
void *mem_tp_alloc(void *opaque_chunk, uint32_t items, uint32_t size);
void mem_tp_free(void *opaque_chunk, void *ptr);

/* All of a grant between min and want, CN_ERR_MEMORY_LIMIT, or CN_WAIT with queue armed; never blocks. Call
 * holding no latch, pin or grant. */
[[nodiscard]] cn_status mem_admit(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, uint32_t flags,
                                  struct mem_admission *queue, mem_account *out);
/* The grant an admission would get now. */
uint32_t mem_admit_preview(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs);
void mem_stats_read(mem_runtime *runtime, struct mem_stats *out);

#endif
