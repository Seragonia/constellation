/* Layer 2: the arena, slabs, accounts, grants, admission, chunks and pools. */
#ifndef CN_MEM_H
#define CN_MEM_H

#include "base.h"

#ifdef MEM_TEST_FAULTS
void mem_test_fail_nth(uint64_t nth);
uint64_t mem_test_calls(void);
#endif

enum : uint32_t {
    MEM_SLAB_BYTES = 65536,
    MEM_CHUNK_ALLOC_MAX = 65472,
    MEM_STACK_BYTES = 262144,
    MEM_STATEMENT_MIN_SLABS = 19,
    MEM_BACKGROUND_MIN_SLABS = 8,
    MEM_PARKED_SLABS = 3, /* what a parked statement holds, and keeps unused where it goes on without resuming */
    MEM_PARKED_FLOOR_SLABS = 4 * MEM_PARKED_SLABS,
    MEM_TXN_SLABS = 3, /* X: one read-write transaction's account at its serializable size */
};

enum : uint32_t { MEM_SCOPE_ENGINE = 0, MEM_SCOPE_PROCESS = 1 };
enum : uint32_t { MEM_ADMIT_BACKGROUND = 1, MEM_ADMIT_TXN = 2, MEM_ADMIT_RESUME = 4 };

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
    MEM_ACC_FIRST_DYNAMIC
};

/* The slabs of one account, with a bump pointer. Each slab starts with a 64-byte header that holds the runtime pointer
 * and the next-slab link, hence MEM_CHUNK_ALLOC_MAX. */
typedef struct mem_chunk {
    void *first;
    void *current;
    uint32_t offset;
    mem_account account;
} mem_chunk;

/* stride is object_size rounded up to a multiple of 16, the distance between objects. */
typedef struct mem_pool {
    mem_runtime *runtime;
    void *slabs;
    void *free_objects;
    uint32_t object_size;
    uint32_t stride;
    mem_account account;
} mem_pool;

/* The place of an admission in the FIFO queue; zero before the first call. After CN_WAIT, the caller parks until *word
 * != value, then calls mem_admit again with the same object, or mem_admit_cancel. The queue links the object in place
 * until then. */
struct mem_admission {
    _Atomic uint32_t *word;
    struct mem_admission *prev;
    struct mem_admission *next;
    uint32_t value;
    bool queued;
    bool background;
};

/* What the caller sizes for the minimum limit. fixed_bytes returns the bytes of every fixed table except mem's own, for
 * an arena of arena_slabs with statements_max open statements; the result is never less for a larger arena or count.
 * db_fixed_bytes is the part of it that one open database takes. cli_slabs is the account of the CLI, 0 for a library.
 * db_slabs are the accounts that the open of one database and its first prepared statement open, 0 below the api.
 * commit_all commits the whole arena at init, so that no later slab get can fail on its commit. Without it, only the
 * address range of the arena is reserved, and each slab is committed when it is first taken. */
struct mem_terms {
    uint64_t (*fixed_bytes)(uint32_t arena_slabs, uint32_t n_workers, uint32_t statements_max, void *ctx);
    /* the part of fixed_bytes that one open database takes; nullptr for none */
    uint64_t (*db_fixed_bytes)(uint32_t arena_slabs, uint32_t n_workers, uint32_t statements_max, void *ctx);
    void *ctx;
    uint32_t cli_slabs;
    uint32_t db_slabs;
    bool commit_all;
};

/* used_slabs and peak_slabs are per fixed account. The last entry is the sum of every dynamic account. */
struct mem_stats {
    uint64_t limit;
    uint64_t arena_bytes;
    uint64_t arena_committed;
    uint64_t engine_peak;
    uint64_t image_bytes;
    uint64_t commit_failures;
    uint32_t used_slabs[MEM_ACC_FIRST_DYNAMIC + 1];
    uint32_t peak_slabs[MEM_ACC_FIRST_DYNAMIC + 1];
    uint32_t scope;
    uint32_t admissions_waiting;
};

/* Any thread unless stated otherwise. terms is read only during the call. */
[[nodiscard]] cn_status mem_runtime_init(uint64_t limit, uint32_t n_workers, uint32_t scope,
                                         const struct mem_terms *terms, mem_runtime **out, struct base_error *err);
/* Single owner, after every worker stopped. */
void mem_runtime_deinit(mem_runtime *runtime);

/* One open database's share of MEM_ACC_RES_COMMIT, MEM_ACC_RES_CKPT and MEM_ACC_RES_SYSTXN (each database runs its own
 * system transaction), taken at its open. The first share is granted at init with the floors. Each later one grows the
 * three accounts, and grows MEM_ACC_FIXED by its share of db_fixed_bytes. It is all or nothing and never waits:
 * CN_ERR_NO_GRANT while an admission waits, CN_ERR_MEMORY_LIMIT when the free slabs above the admission and background
 * floors cannot hold it. */
enum : uint32_t { MEM_DB_RES_COMMIT_SLABS = 3, MEM_DB_RES_CKPT_SLABS = 2, MEM_DB_RES_SYSTXN_SLABS = 1 };
[[nodiscard]] cn_status mem_reserve_db_add(mem_runtime *runtime);
/* Gives back the share of one database at its close, including its part of MEM_ACC_FIXED. Traps when slabs of the share
 * are still in use. */
void mem_reserve_db_remove(mem_runtime *runtime);

/* Never waits: CN_ERR_NO_GRANT while an admission waits, CN_ERR_MEMORY_LIMIT below min, and CN_ERR_BUSY when the
 * account table is full. */
[[nodiscard]] cn_status mem_account_open(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs,
                                         mem_account *out);
/* Returns every slab; traps if any is still in use. */
void mem_account_close(mem_runtime *runtime, mem_account account);
/* For a holder that leaves while its slabs are still out, such as the exported result batches of a closed statement.
 * The unused grant comes back at once and the account never grows again. Each put returns the grant of its slab, and
 * the last put closes the account. Afterwards the holder may only put its remaining slabs to the account. Not for
 * transaction accounts. */
void mem_account_retire(mem_runtime *runtime, mem_account account);

/* CN_ERR_NO_GRANT when the account is at its grant. When the OS refuses to commit a new slab, CN_ERR_OS_COMMIT, or
 * CN_ERR_MEMORY_LIMIT under the process scope, because there the refusal comes from the cap set at the limit. A put
 * traps unless that account holds the slab. */
[[nodiscard]] cn_status mem_slab_get(mem_runtime *runtime, mem_account account, mem_slab *out);
void mem_slab_put(mem_runtime *runtime, mem_account account, mem_slab slab);
/* Never waits; false means spill. */
bool mem_grant_grow(mem_runtime *runtime, mem_account account, uint32_t extra_slabs);
/* Grows a grant below slabs toward it, as far as mem_grant_grow allows. */
void mem_grant_fill(mem_runtime *runtime, mem_account account, uint32_t slabs);
/* The holder of the account gives back up to slabs of its unused grant, never going below its min, and wakes the
 * admission queue. Returns the number of slabs given back. Not for fixed or transaction accounts. */
uint32_t mem_grant_shrink(mem_runtime *runtime, mem_account account, uint32_t slabs);
/* The account's grant in slabs; never waits. */
uint32_t mem_grant_of(mem_runtime *runtime, mem_account account);
/* The account's slabs in use; never waits. */
uint32_t mem_used_of(mem_runtime *runtime, mem_account account);
/* Slabs the scheduler asks the account to give back at its next morsel boundary. */
uint32_t mem_grant_shrink_request(mem_runtime *runtime, mem_account account);
/* An idle statement gives back its unused grant but keep slabs, below its min too, and drops its shrink request.
 * Returns the slabs given back. */
uint32_t mem_grant_park(mem_runtime *runtime, mem_account account, uint32_t keep);
/* The grant of from, an admitted account with no slab in use, becomes part of account's, and from closes. */
void mem_grant_join(mem_runtime *runtime, mem_account account, mem_account from);

/* Chunk and pool calls that take a slab fail as mem_slab_get does. */
[[nodiscard]] cn_status mem_chunk_init(mem_runtime *runtime, mem_account account, mem_chunk *chunk);
/* size is at most MEM_CHUNK_ALLOC_MAX, and align is a power of two up to 64. Every start is aligned to at least 8
 * bytes. The memory lives until the chunk is reset. */
[[nodiscard]] cn_status mem_chunk_alloc(mem_chunk *chunk, uint32_t size, uint32_t align, void **out);
/* Returns every slab but the first. */
void mem_chunk_reset(mem_chunk *chunk);
void mem_chunk_deinit(mem_chunk *chunk);

/* Sized once, never grows. Callers serialize get and put. */
[[nodiscard]] cn_status mem_pool_init(mem_runtime *runtime, mem_account account, uint32_t object_size, uint32_t count,
                                      mem_pool *pool);
/* nullptr when empty. */
void *mem_pool_get(mem_pool *pool);
void mem_pool_put(mem_pool *pool, void *object);
void mem_pool_deinit(mem_pool *pool);
/* The number of slabs that mem_pool_init takes for count objects of object_size; 0 when object_size is out of range. */
uint32_t mem_pool_slabs(uint32_t object_size, uint32_t count);

/* zlib-style hooks on a mem_chunk of the calling statement; nullptr above MEM_CHUNK_ALLOC_MAX or over the grant. */
void *mem_tp_alloc(void *opaque_chunk, uint32_t items, uint32_t size);
void mem_tp_free(void *opaque_chunk, void *ptr);

/* A whole grant between min and want, or CN_ERR_MEMORY_LIMIT, CN_ERR_BUSY when the account table is full, or CN_WAIT
 * with the queue armed; never blocks. A background min is at most MEM_BACKGROUND_MIN_SLABS. MEM_ADMIT_TXN asks for a
 * transaction's account of at most MEM_TXN_SLABS: while no other transaction holds one it is granted at once from that
 * floor and never queued, else it queues like a statement.  MEM_ADMIT_RESUME asks for what a parked statement gave
 * back: served from its place in the queue as soon as the slabs are free.  Call holding no latch, pin or grant. */
[[nodiscard]] cn_status mem_admit(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, uint32_t flags,
                                  struct mem_admission *queue, mem_account *out);
/* Leaves the queue without a grant and wakes the next waiter. Nothing happens if queue is not queued. */
void mem_admit_cancel(mem_runtime *runtime, struct mem_admission *queue);
/* owner is whoever alone ends or resumes the account's holder; none at first. */
void mem_account_owner(mem_runtime *runtime, mem_account account, const void *owner);
/* After CN_WAIT, for a statement: only accounts of owner could still give the head of the queue min_slabs. */
bool mem_admit_blocked(mem_runtime *runtime, const struct mem_admission *queue, uint32_t min_slabs, const void *owner);
/* The grant an admission would get now. */
uint32_t mem_admit_preview(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs);
/* The slabs one account's growth would get now. */
uint32_t mem_grow_preview(mem_runtime *runtime);
void mem_stats_read(mem_runtime *runtime, struct mem_stats *out);
/* The number of open statements and cursors that the arena holds at their parked floor, fixed at init. */
uint32_t mem_statements_max(const mem_runtime *runtime);

#endif
