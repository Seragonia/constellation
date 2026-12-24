# Memory budget and allocation

## Responsibilities

- Own every byte the engine uses: a single arena per process, shared by all open databases.
- Enforce the limit `L` on engine memory with an exact bound, and state separately what can be claimed for the whole process and under which condition.
- Give each owner an account, each statement an all-or-nothing grant, and each must-not-fail path a permanent reserve.
- Refuse a limit lower than the computed minimum, and state what that minimum is.

## What the limit covers

The limit is per process. The first `cn_open` creates the runtime with `(L, N)`. Later opens in the same process share it and fail with `CN_ERR_RUNTIME_MISMATCH` if their resolved `(L, N, scope)` differs. Defaults are resolved before the comparison. A second copy of the engine in the same process (a library loaded twice from two different paths) would hold a second limit. The first `cn_open` of each copy therefore claims a process-wide marker (`os_runtime_claim`, 02-os.md). A copy that finds the marker held fails with `CN_ERR_RUNTIME_MISMATCH`, and the message names the other copy. When a copy's runtime ends, at the close of its last database, it releases the marker (`os_runtime_release`), so a library that is unloaded and loaded again opens like a first copy. The arena and the buffer pool are shared by all open databases. Everything in them that depends on one database is keyed by its `os_file` slot: the frames and page-table entries, the epoch of the copy-on-write rule (03-buffer.md) and the runtime reference of a large value (05-tree.md). Per-database state (the catalog and status caches, key guards, the freeze gate, `fold_gen`) lives in the database's own pools.

| Memory | Controlled by the engine | Charged against `L` as |
|---|---|---|
| Arena (all heap use, buffer frames, operator state, plans, results, I/O request objects, CLI buffers, codec workspaces) | Yes | `arena_bytes`, fixed at runtime init |
| Worker stacks | Yes | `N × STACK_BYTES` (262,144 each), reserved at exactly 262,144 bytes, committed and touched at thread creation (02-os.md) |
| Engine image (code, read-only data, writable data, embedded tables) | Yes | `CN_IMAGE_BYTES` = 6,291,456, a ceiling on the image each shipped binary maps (the library and the CLI), rounded up to 64 KiB; `u_mem_image_budget` reads the section tables (PE) or program headers (ELF) of the release binaries and fails when one exceeds it. A host program that links the engine in is charged the same amount. Reported as `image_bytes` in `cn_memory_stats` |
| Exported result and Arrow batches not yet released | Yes | Inside the arena, on the statement's account, retired at its close |
| Host heap, JVM, Python objects, host thread stacks | No | Excluded. Reported as not covered |
| What the process holds before runtime init: loader, C runtime start-up, system libraries, default heap | No | Engine bound: excluded. Process claim: measured at init and subtracted |
| Memory the OS allocates inside its own calls on the engine's behalf; kernel memory for threads, files and in-flight I/O | No | Excluded |
| OS file cache | No | Avoided by direct I/O (02-os.md). In buffered fallback mode: excluded and reported |

- Engine bound, always: `arena_committed + N × STACK_BYTES + CN_IMAGE_BYTES ≤ L` at every instant. The arena is one address range of exactly `arena_bytes = L − CN_IMAGE_BYTES − N × STACK_BYTES` (rounded down to 64 KiB) and commits never leave it. This is the meaning of the limit for a library (`CN_LIMIT_ENGINE`).
- Process claim, only under an OS-enforced cap (`CN_LIMIT_PROCESS`, the CLI's default): the process's private memory stays at or below `L` because the OS refuses to give it more. At start the CLI sets the cap (`os_process_cap_set(L)`: a Job Object with `JOB_OBJECT_LIMIT_PROCESS_MEMORY` on Windows, `RLIMIT_DATA` on Linux 4.7 and later). Then, after every start-up allocation of the CLI is done, the runtime reads the process's private memory `B` and reserves the whole arena: `arena_bytes = L − B − OS_SLACK`, rounded down to 64 KiB, with `OS_SLACK = 262,144`. `B` is read before the workers start, because the scheduler's tables live in the arena, and the OS charges the page tables of a committed range to the process (measured on Windows 11: 8 bytes per 4,096-byte page under the Job Object cap), so the runtime also takes off `N × (STACK_BYTES + 65,536)`, where 65,536 covers what the OS keeps per thread beside its stack (19 KiB observed, doubled and rounded up), and the arena's mapping, 513/262,144 of the arena plus 16,384 bytes. If the cap cannot be set (macOS, or a platform call that fails), the CLI stops with exit code 3 and says so, unless the user passed `--memory-scope engine`, which runs under the engine bound only. D-LIMITSCOPE gives the reasons. `RLIMIT_DATA` counts every private writable mapping, touched or not, and on Linux `B` is that same count (`VmData`, 02-os.md), so the cap is stricter than `L` on private memory, never looser. A library open with `CN_LIMIT_PROCESS` succeeds only if `os_process_cap_get` reports a cap at or below `L` already in place, set by the CLI or by the host; otherwise `CN_ERR_UNSUPPORTED` naming `limit_scope`.

Under the cap, an allocation that the engine does not control and that would exceed `L` fails inside the OS call that made it; the engine receives an error from that call and handles it like any OS error. In both scopes the arena's address range is reserved at init and a slab is committed when it is first taken, so starting costs no more memory than the engine uses; a slab the OS refuses to commit fails the `mem_slab_get` that asked, with `CN_ERR_MEMORY_LIMIT` under the process claim (the refusal is the cap) and `CN_ERR_OS_COMMIT` under the engine bound, and the caller handles it like a failed grant. `CN_OPEN_COMMIT_ARENA` (20-c-api.md; the CLI's `--commit-memory`) commits the whole arena at init instead, for a host that wants no later commit to fail: the engine's own memory is then never the one that fails later. `OS_SLACK` is the room left for such allocations; it is an assumption checked by tests, and the cap, not the assumption, is what keeps the process under `L`.

Proof obligations for the engine bound, each a test or a lint:

1. No allocation outside of the arena after runtime initialization: `u_sec_imports` checks that no library of the engine calls the C library's heap and that only `os` calls the system.
2. Stack use never exceeds `STACK_BYTES`: no VLA, max 4,096 bytes per frame (`-Wframe-larger-than`), and a function calls itself only to a fixed depth. `x_stackcheck` (`tools/stackcheck.py`) adds up the frames (`-fstack-usage`) along the heaviest path of direct calls in the Windows release build and fails above 196,608 bytes. The tool lists each function that calls itself with its depth and the line of source that ensures it, and fails on any other cycle. It leaves out calls through function pointers: scheduler turns, operators, frontends, visitors. `u_api_stack_high_water` measures those for the statements it runs.
3. No thread creation, library load or mapping after init: the OS-import lint, plus `u_os_thread_count`.
4. Third-party code and the CLI allocate only through `mem_tp_alloc` and `cn_cli_alloc`, from grants.

## Minimum limit

The page size `PS` is 4,096 (04-format.md). The minimum is computed from the pools that exist at the minimum, with each arena-scaled table at the size it has there:

`L_MIN(N, PS) = fixed_part + A(N, PS) × 65,536`

- Engine bound: `fixed_part = CN_IMAGE_BYTES + N × STACK_BYTES`.
- Process claim: `fixed_part = B + OS_SLACK + 16,384 + N × (STACK_BYTES + 65,536)`, with `B` read before the workers start, and the arena's mapping (513/262,144 of it) is added to `A × 65,536`.
- `A(N, PS) = T + O + R + K + 2 × N + G_MIN + 4 × 3 + 8 + X + c`, the smallest arena in slabs for which the sum holds; `T` and `O` grow with the arena, so `u_mem_min_formula` iterates to the fixed point.
- `mem` cannot see the other modules' tables, so the caller passes `struct mem_terms` to `mem_runtime_init`. `fixed_bytes(arena_slabs, N, statements_max)` returns the bytes of every table of `T` except `mem`'s own account table (the api sums the sizing call of each module, such as `sch_fixed_bytes`), `db_fixed_bytes` returns the part of them that one open database takes, and `cli_slabs` is `c`. `fixed_bytes` never returns less for a larger arena or a larger `statements_max`; the minimum limit sizes it at the floor of 4 statements, and the open sizes it at the `statements_max` it then fixes, which `mem_statements_max` returns. `mem` adds its account table, starts `A` at zero and repeats the sum until it stops changing, at most 256 rounds. No fixed point, or tables that outgrow the arena the limit gives, fails with `CN_ERR_ARGUMENT`.
- `statements_max` is the formula of 09-scheduler.md, computed once at init and read with `mem_statements_max`. `T` holds the account table, whose size follows `statements_max`, so init computes `statements_max` twice: once with `T` at the floor of 4 statements, and once with `T` at that first count. The second count is never above the first, and the account table is sized from it.

| Term | Content | Slabs |
|---|---|---|
| `T` | Fixed tables of `ACC_FIXED` at their sizes at this arena, with `txn_max = clamp(arena_bytes / 524,288, 16, 1,024)`, `conn_max = clamp(arena_bytes / 1,048,576, 4, 1,024)` and `S` = `statements_max`: transaction table (`txn_max` × 1,024), transaction index (`2 × txn_max` slots of 8 bytes), snapshot table (`(txn_max + S)` × 16), views (`(txn_max + S + 2 + 4)` × 256), status cache (`clamp(arena_bytes / 262,144, 256, 65,536)` × 32), key guards (1,024 × 4), catalog cache (`clamp(arena_bytes / 65,536, 256, 65,536)` × 256), directory grants (32 × 512), commit queue (3 slabs: the queue ring and two slabs of 64-byte commit records, 08-log-recovery.md), the buffer pool object, its slot table, the frame-table directory and the last partial slab of the frame and page tables (5 slabs, 03-buffer.md), handle table (`(conn_max + 4 × S + 64)` × 32), database object (512), connection objects and their request slots (`conn_max` × (512 + 256)), one temp-space slab per open database (10-operators.md), one observation event ring per open database (1,024 × 64 bytes, one slab, 00-overview.md), the sequence table (`clamp(arena_bytes / 262,144, 64, 4,096)` entries of 32 bytes, 08-log-recovery.md), owners (`(S + 16)` × 48), `mem`'s account table; per worker 896 bytes (task entries 512, `os_io` requests 128, worker record 256) | `⌈table_bytes / 65,536⌉` |
| `O` | Per arena slab: 16 frame headers of 64 bytes and 16 page-table entries of 8 bytes at `PS = 4,096` (`65,536 / PS × 72`), slab state 1 byte, owning account 2 bytes, free stack 4 bytes | `⌈A × (65,536 / PS × 72 + 7) / 65,536⌉` |
| `R` | Reserves: `ACC_RES_COMMIT` 3 (2 group buffers, 8 frames), `ACC_RES_CKPT` 2 (24 frames), `ACC_RES_CLEAN` 1, `ACC_RES_ERROR` 1, `ACC_RES_SYSTXN` 1 | 8 |
| `K` | Cache floor `96 + 16 × N` frames, which holds every worker's `PIN_MAX` pins | `⌈(96 + 16 × N) × PS / 65,536⌉` |
| `2 × N` | Worker scratch: expression scratch and a decode buffer per worker (09-scheduler.md) | `2 × N` |
| `G_MIN` | One running statement | 19 |
| `4 × 3` | `statements_max` at its floor of 4, each parked at 3 slabs | 12 |
| `8` | One background task | 8 |
| `X` | One read-write transaction's account at its serializable size (07-mvcc.md): redo tail, the leader's read window, read ranges | 3 |
| `c` | The CLI's account (22-cli.md); 0 for a library | 4 |

| `N` | `T` | `O` | `R` | `K` | `2N` | `G_MIN` | Parked | Task | `X` | `c` | `A` | `L_MIN`, engine bound |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 | 13 (786,944 bytes) | 2 | 8 | 7 | 2 | 19 | 12 | 8 | 3 | 4 | 78 | 11,665,408 |
| 8 | 13 (794,304 bytes) | 2 | 8 | 14 | 16 | 19 | 12 | 8 | 3 | 4 | 99 | 14,876,672 |
| 64 | 14 (869,056 bytes) | 5 | 8 | 70 | 128 | 19 | 12 | 8 | 3 | 4 | 271 | 40,828,928 |

Without the CLI, `A` is 74, 95 and 267. `T` is here the sum of the entries of its row. The pools of the other modules take whole slabs, so the `T` that the api passes is larger. The api also adds `mem_terms.db_slabs`, 15 slabs for the accounts that one database's open and its first prepared statement open (the engine's 8, name interning's 3, the job table's 2, the statement's 1 and 1 for the builder that holds its text while `cn_prepare_begin` to `cn_prepare_end` prepare it in pieces). `u_api_engine_open_small` opens a database at the minimum that `cn_open` reports.

`L_MIN` is the minimum with one open database. The pools split in two. Process-wide, created once at runtime init: workers and their scratch, task entries, `os_io` requests, the handle table, request slots, the account table, the cache floor, the statement and background floors (`G_MIN`, parked statements, one background task), one transaction account (`X`) and `c`. Per open database, charged at `cn_open` before recovery and given back at the last close: `D_db(arena) = ⌈T_db(arena) / 65,536⌉ + R` slabs, where `T_db` is that database's share of `T` (`db_fixed_bytes`: recovery and the commit queue, the sequence table, the transaction tables, the catalog cache), computed from the sizes those pools take at this arena, and `R` its reserves (`ACC_RES_COMMIT` 3, `ACC_RES_CKPT` 2 and `ACC_RES_SYSTXN` 1: 6 slabs). The transaction tables and the catalog cache grow with the arena, so `D_db` does too: 23 slabs (1,507,328 bytes) at `L_MIN`, about 37 slabs at a 128 MiB arena, where the catalog cache alone (2,048 × 264) takes 9. `k` databases open at once need `L_MIN + (k − 1) × D_db(arena) × 65,536` bytes, with `L_MIN` taken at the same arena. An open whose `D_db` would cut into the process-wide floors fails with `CN_ERR_MEMORY_LIMIT`, after `cn_open` has retried it until the busy timeout; a 33rd open fails with `CN_ERR_BUSY`.

If the limit is below `L_MIN(N, PS)`, `cn_open` fails with `CN_ERR_LIMIT_TOO_SMALL` and the message carries the value. The supported minimum is 32 MiB with `N = 1`.

## Interface

```c
/* mem.h — layer 2. */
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

/* Slabs of one account with a bump pointer; each slab starts with a 64-byte header holding the runtime pointer and
 * the next-slab link, hence MEM_CHUNK_ALLOC_MAX. */
typedef struct mem_chunk {
    void *first;
    void *current;
    uint32_t offset;
    mem_account account;
} mem_chunk;

/* stride is object_size rounded up to 16 bytes, the distance between objects. */
typedef struct mem_pool {
    mem_runtime *runtime;
    void *slabs;
    void *free_objects;
    uint32_t object_size;
    uint32_t stride;
    mem_account account;
} mem_pool;

/* An admission's place in the FIFO queue: zero before the first call. After CN_WAIT the caller parks until
 * *word != value, then calls mem_admit again with the same object, or mem_admit_cancel; the queue links it in place
 * until then. */
struct mem_admission {
    _Atomic uint32_t *word;
    struct mem_admission *prev;
    struct mem_admission *next;
    uint32_t value;
    bool queued;
    bool background;
};

/* What the caller sizes for the minimum limit: fixed_bytes returns the bytes of every fixed table but mem's own at an
 * arena of arena_slabs with statements_max open statements, never less for a larger arena or count; db_fixed_bytes is
 * the part of it that one open database takes; cli_slabs is the CLI's account, 0 for a library; commit_all commits the
 * whole arena at init. */
struct mem_terms {
    uint64_t (*fixed_bytes)(uint32_t arena_slabs, uint32_t n_workers, uint32_t statements_max, void *ctx);
    uint64_t (*db_fixed_bytes)(uint32_t arena_slabs, uint32_t n_workers, uint32_t statements_max, void *ctx);
    void *ctx;
    uint32_t cli_slabs;
    uint32_t db_slabs; /* accounts of one open database and its first prepared statement; 0 below the api */
    bool commit_all;
};

/* used_slabs and peak_slabs are per fixed account; the last entry sums every dynamic account. */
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

/* Any thread unless stated. terms is read during the call only. */
[[nodiscard]] cn_status mem_runtime_init(uint64_t limit, uint32_t n_workers, uint32_t scope,
                                         const struct mem_terms *terms, mem_runtime **out, struct base_error *err);
/* Single owner, after every worker stopped. */
void mem_runtime_deinit(mem_runtime *runtime);

/* One open database's share of the reserves and of MEM_ACC_FIXED. Never waits: CN_ERR_NO_GRANT while an admission waits,
 * CN_ERR_MEMORY_LIMIT when the free slabs cannot hold it. */
[[nodiscard]] cn_status mem_reserve_db_add(mem_runtime *runtime);
void mem_reserve_db_remove(mem_runtime *runtime);

/* Never waits: CN_ERR_NO_GRANT while an admission waits, CN_ERR_MEMORY_LIMIT below min, CN_ERR_BUSY when the
 * account table is full. */
[[nodiscard]] cn_status mem_account_open(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs,
                                         mem_account *out);
/* Returns every slab; traps if any is still in use. */
void mem_account_close(mem_runtime *runtime, mem_account account);
/* For a holder that leaves while its slabs are still out, such as a closed statement's exported result batches: the
 * unused grant comes back at once, the account never grows again, each put returns its slab's grant, and the last put
 * closes the account. The holder only puts its remaining slabs to it afterwards. Not for transaction accounts. */
void mem_account_retire(mem_runtime *runtime, mem_account account);

/* CN_ERR_NO_GRANT when the account is at its grant. When the OS refuses to commit a new slab: CN_ERR_OS_COMMIT, or
 * CN_ERR_MEMORY_LIMIT under the process scope. A put traps unless the slab is held by that account. */
[[nodiscard]] cn_status mem_slab_get(mem_runtime *runtime, mem_account account, mem_slab *out);
void mem_slab_put(mem_runtime *runtime, mem_account account, mem_slab slab);
/* Never waits; false means spill. */
bool mem_grant_grow(mem_runtime *runtime, mem_account account, uint32_t extra_slabs);
/* Grows a grant below slabs toward it, as far as mem_grant_grow allows. */
void mem_grant_fill(mem_runtime *runtime, mem_account account, uint32_t slabs);
/* The account's holder gives back up to slabs of its unused grant, never below its min, and wakes the admission queue;
 * returns the slabs given back. Not for fixed or transaction accounts. */
uint32_t mem_grant_shrink(mem_runtime *runtime, mem_account account, uint32_t slabs);
/* The account's grant and its slabs in use; never wait. */
uint32_t mem_grant_of(mem_runtime *runtime, mem_account account);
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
/* size at most MEM_CHUNK_ALLOC_MAX, align a power of two up to 64; every start is aligned to at least 8 bytes. The
 * memory lives until the chunk is reset. */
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
/* The slabs mem_pool_init takes for count objects of object_size; 0 when object_size is out of range. */
uint32_t mem_pool_slabs(uint32_t object_size, uint32_t count);

/* zlib-style hooks on a mem_chunk of the calling statement: nullptr above MEM_CHUNK_ALLOC_MAX or over grant. */
void *mem_tp_alloc(void *opaque_chunk, uint32_t items, uint32_t size);
void mem_tp_free(void *opaque_chunk, void *ptr);

/* All of a grant between min and want, CN_ERR_MEMORY_LIMIT, CN_ERR_BUSY when the account table is full, or CN_WAIT
 * with queue armed; never blocks. A background min is at most MEM_BACKGROUND_MIN_SLABS. MEM_ADMIT_TXN asks for a
 * transaction account of at most MEM_TXN_SLABS: while no other transaction holds the transaction floor it is granted
 * at once from that floor, never queued; else it queues as a statement. MEM_ADMIT_RESUME asks for what a parked
 * statement gave back: served from its place in the queue as soon as the slabs are free. Call holding no latch, pin or
 * grant. */
[[nodiscard]] cn_status mem_admit(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, uint32_t flags,
                                  struct mem_admission *queue, mem_account *out);
/* Leaves the queue without a grant and wakes the next waiter; nothing happens if queue is not queued. */
void mem_admit_cancel(mem_runtime *runtime, struct mem_admission *queue);
/* Names the one whose calls serve the account, for mem_admit_blocked. */
void mem_account_owner(mem_runtime *runtime, mem_account account, const void *owner);
/* True if queue is the head of the statement lane and min_slabs cannot be served before an admitted account of owner
 * gives back what it holds. */
bool mem_admit_blocked(mem_runtime *runtime, const struct mem_admission *queue, uint32_t min_slabs, const void *owner);
/* The grant an admission would get now. */
uint32_t mem_admit_preview(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs);
/* The slabs mem_grant_grow could give now. */
uint32_t mem_grow_preview(mem_runtime *runtime);
void mem_stats_read(mem_runtime *runtime, struct mem_stats *out);
/* Open statements and cursors the arena holds at their parked floor, fixed at init. */
uint32_t mem_statements_max(const mem_runtime *runtime);
```

`mem.h` spells every name in this file with its module prefix: `ACC_FIXED` is `MEM_ACC_FIXED`, `G_MIN` is `MEM_STATEMENT_MIN_SLABS`, and `STACK_BYTES` is `MEM_STACK_BYTES`.

Errors: `CN_ERR_NO_GRANT` (the caller must spill or shrink), `CN_ERR_BUSY` (the account table is full), `CN_ERR_ARGUMENT` (sizes or flags are out of range), `CN_WAIT` (from `mem_admit` only: the admission is queued, see "Admission"), `CN_ERR_MEMORY_LIMIT` (the admission cannot succeed), `CN_ERR_LIMIT_TOO_SMALL`, and `CN_ERR_OS_COMMIT` (the OS refused to reserve or commit; under the process claim a refused slab is `CN_ERR_MEMORY_LIMIT`). When `CN_ERR_OS_COMMIT` happens at init, the open fails. Later, a caller with a disk path for that slab treats it as `CN_ERR_NO_GRANT`, and a caller at its minimum, such as a sorter at its fixed slab count, fails with it.

## Data structures

| Structure | Size | Notes |
|---|---|---|
| Arena | `arena_bytes`, one reserved address range | Windows: `VirtualAlloc(MEM_RESERVE)` then `MEM_COMMIT`. POSIX: anonymous private mapping, then `mprotect` plus a touch of every page (Linux also `MADV_NOHUGEPAGE` and `MADV_DONTFORK`, macOS `minherit(VM_INHERIT_NONE)`, so a forked child never shares an arena page with an in-flight direct I/O; 02-os.md). Slabs are committed in address order on first use, as a high-water mark, never decommitted before close; with `CN_OPEN_COMMIT_ARENA` the whole arena is committed at init |
| Slab state array | 1 byte per slab, inside the first slabs of the arena | `FREE`, `FRAMES` (16 buffer frames), `OWNED` (one account), `POOL` |
| Slab owner array | 2 bytes per slab, beside the state array | The account that holds the slab, set at get; a put by any other account traps |
| Free-slab stack | 4 bytes per slab and one 64-bit head | Lock-free LIFO linked through the 4-byte entries. The head holds the top index and a 32-bit tag that changes on every push and pop, so a pop that read a stale head fails its compare-and-swap. A slab above the high-water mark is committed only when the stack is empty; with `CN_OPEN_COMMIT_ARENA` every slab is on the stack from init, and low addresses come out first. A slab is pushed before its account's use count drops, so a get whose count fits the grant always finds a slab on the stack or above the high-water mark |
| Account table | 32 bytes per account, `64 + 4 × statements_max` entries | `{granted and used in one 64-bit atomic, peak, shrink request, min, state, retired, free-list link, owner}`. Slab get and put change `used` by compare-and-swap against `granted` in the same word, without a lock; grants change only under the budget lock, with the same compare-and-swap, so `used ≤ granted` holds at every instant. A full table fails `mem_account_open` and `mem_admit` with `CN_ERR_BUSY` |
| `mem_chunk` | 24 bytes | `{first, current, offset, account}` |
| Chunk slab header | 64 bytes at the start of every slab of a chunk | The runtime pointer and the next-slab link, so `mem_chunk_alloc` and `mem_tp_alloc` reach the runtime from the chunk alone. This is why one allocation is at most 65,472 bytes (`MEM_CHUNK_ALLOC_MAX`) |
| `mem_pool` | 40 bytes, caller memory | `{runtime, slabs, free_objects, object_size, stride, account}`, `stride` being `object_size` rounded up to 16 bytes. Objects never straddle a slab. The caller serializes `mem_pool_get` and `mem_pool_put` (each pool is used under its owner's lock or by one owner); `mem_pool_deinit` returns the slabs |
| Admission queue | One `_Atomic uint32_t` park word, a head and a tail pointer per lane | Two FIFO lanes, statements and background tasks, linked through the callers' `struct mem_admission` (`prev`, `next`), so they need no memory of their own; under the budget lock |
| Budget lock | 1 OS mutex, rank `OS_RANK_MEMORY_BUDGET` | Guards grant changes, account open and close, the admission queue and commits above the high-water mark. Slab get and put take it only to commit a new slab, or when the account has a shrink request |

The runtime with its slab arrays and account table is placed in the first slabs of the arena at init and charged to `ACC_FIXED`. Slab sub-allocation is a bump pointer per chunk. There is no general-purpose free list and there are no size classes: every variable-size object lives in a chunk that is reset as a whole (at statement end, batch end or transaction end).

## Accounts and reserves

| Account | Content | Size rule |
|---|---|---|
| `ACC_FIXED` | Frame table, page table, scheduler and transaction tables, key guards, views, catalog cache, status cache, handle table | `T + O` at init, from `struct mem_terms` at this arena. Never grows |
| `ACC_CACHE` | Buffer frames | Granted its floor of `96 + 16 × N` frames, rounded up to slabs, at init; grows into free slabs with `mem_grant_grow` and gives back above the floor when asked |
| `ACC_RES_COMMIT` | Per open database: two log group buffers (1 slab each) and 8 frames for the status path. During recovery R2 reads root slot A into group buffer 0 and slot B into group buffer 1, the log scan uses group buffer 1 as its block buffer until `log_open`, and R10 encodes the root in group buffer 0 (08-log-recovery.md) | 2 slabs + 8 frames per database, 3 slabs; the first database's share is granted at init, each later one by `mem_reserve_db_add` at its open, all or nothing without waiting, and given back at its close. The same call grows `ACC_FIXED` by one database's fixed tables (`mem_terms.db_fixed_bytes`, the part of `fixed_bytes` a database takes: recovery, transactions, the store) for each database after the first, and the close gives that back |
| `ACC_RES_CKPT` | Per open database: 16 frames for copied paths, 8 frames for space-map pages; the root record is encoded in group buffer 0 of `ACC_RES_COMMIT`, idle while the checkpoint holds the queue | 24 frames per database, 2 slabs, granted as `ACC_RES_COMMIT` |
| `ACC_RES_CLEAN` | Stable copies of one cleaning batch (16 pages) | 1 slab |
| `ACC_RES_ERROR` | Error objects, cancellation | 1 slab |
| `ACC_RES_SYSTXN` | Per open database: the one system transaction that may run at a time in it (catalog ids, label creation; 07-mvcc.md); two databases intern at once | 1 slab per database, granted as `ACC_RES_COMMIT` |
| Dynamic | One per statement, transaction or background task | See "Admission". Codec workspaces, the CLI's buffers and exported batches are inside the statement's or the CLI's own account |

Recovery runs before any statement and uses `ACC_RES_COMMIT`, `ACC_RES_CKPT`, the cache, and one background-task grant.

The CLI's account (`c`, 4 slabs) is opened at runtime init if the CLI enabled it, before the first database opens. It grows with `mem_grant_grow` while the engine allows it, gives back the slabs it grew beyond its grant when they are freed, and is closed at runtime end, after the last database.

The OS layer's account is opened at runtime init with no grant. Each block the OS layer's file or directory pool needs beyond its first 64 objects is one slab of it, granted with `mem_grant_grow` and given back with its grant when the runtime ends (`os_pool_source`, 02-os.md); an open that finds no slab fails with `CN_ERR_OS_COMMIT`.

## Admission

- Every statement and every background task (drain, trim, purge, index build, algorithm, bulk load) calls `mem_admit(min, want)` once, before it holds a latch, a pin or any other grant. It gets a grant `G` with `min ≤ G ≤ want`, all at once, or nothing.
- For a statement, `min` is `G_MIN = 19 slabs`: control 1, compile window 2, result credit 2 (two batches, the default), and one execution stage 14 (9 for the largest single-operator minimum, then 1 each for the input batch, spool reader, output batch, spool writer and spill writer). For a background task, `min` is at most 8 slabs, and a larger one fails with `CN_ERR_ARGUMENT`. A transaction's control block (1,024 bytes) comes from a fixed pool at `BEGIN` and is not a grant.
- A request with `min > arena_bytes − fixed − reserves − cache_floor` fails at once with `CN_ERR_MEMORY_LIMIT`. The transaction floor `X` is subtracted too, and for a statement so is the background floor of 8 slabs.
- A request that finds the account table full fails at once with `CN_ERR_BUSY`, without queueing or asking any holder.
- Otherwise the request queues FIFO in its lane and `mem_admit` returns `CN_WAIT` without blocking: it links the caller's `struct mem_admission` at the tail of the lane and stores in it the queue's park word and the word's current value. The caller parks until the word changes, a task through its wait descriptor and `SCH_WAIT` (09-scheduler.md), and then calls `mem_admit` again with the same object, which keeps its place. The object stays linked, at the same address, until `mem_admit` returns something other than `CN_WAIT` (any other result, an error included, unlinks it) or the caller calls `mem_admit_cancel`, which a cancelled or failed statement must do before it frees the object. Every release that may serve a head increments the word and calls `os_unpark_all` on it; a head that leaves, served or cancelled, does the same, a cancel from further back wakes nobody. While it waits the request holds nothing.
- `flags` is 0 for a statement, `MEM_ADMIT_TXN` for a read-write transaction's account and `MEM_ADMIT_BACKGROUND` for a background task, which queues in the background lane and is admitted against the one background floor of 8 slabs. `MEM_ADMIT_RESUME` queues in the statement lane and is served from any place in it once its slabs are free: a head that needs what a parked statement still holds waits for that statement to end, which must not wait behind it. A call with the other lane's flag for an object already queued fails with `CN_ERR_ARGUMENT`. The scheduler serves the head of each lane as soon as `min` slabs are free, taking memory in this order: free slabs, cache frames above the floor (evicted clean, or cleaned first), slabs that running statements above their `min` give back at their next morsel boundary (`mem_grant_shrink_request`), slabs that idle statements give back when they are parked (below).
- `mem_stats_read` fills `struct mem_stats` (limit, scope in force, arena size and commit, engine peak, image bytes, failed commits, used and peak slabs per fixed account and summed over dynamic ones, waiting admissions); the API copies it into the public `cn_memory_stats`.
- A parked statement (an open cursor the host is not reading) shrinks to its parked floor: 1 control slab plus its outstanding result batches, at most 3 slabs with the default credit, and the batches made ahead (11-values-api.md), at most 8. Its operators write their state to the temp file through the same path they use under pressure (10-operators.md); an operator with no such path keeps the slabs it uses. `mem_grant_park` then takes back the unused grant, also below the account's `min`. Two kinds of result keep up to 3 unused slabs, since nothing would admit them again: one whose batches the host holds, because the values, typed columns and readers of these batches take memory from its grant, and one whose statement has ended and which still delivers its last batches. The first gives them back at a later park, once the batches are released. A close takes no memory. The next `cn_result_next` first admits the slabs given back, all of them, with `MEM_ADMIT_RESUME`, and `mem_grant_join` adds them to its account.
- If no release can ever serve the head of the queue, admission returns `CN_ERR_MEMORY_LIMIT` at once (Grant rules). Otherwise a statement waits at most `busy_timeout_ms` (20-c-api.md) and then returns `CN_ERR_BUSY`, since a result the host neither reads nor closes keeps its grant: a host thread that holds such results and runs one more statement gets an error. Calls on one connection exclude each other, so while a statement of a connection waits, none of that connection's other statements runs: once their results are parked with nothing left to give, and what they hold is what the head of the queue lacks (`mem_admit_blocked`), it returns `CN_ERR_BUSY` at once, whatever the timeout. Results that the same thread left open on another connection cannot be told from those of another thread: the statement waits for them until the timeout, and without end if there is none.
- The first execution of a statement asks for at most what leaves the parked floor of 12 slabs free, and at least `G_MIN`: a grant of everything could not be had again while any other result is parked.
- At `L_MIN`, 31 slabs can be admitted to statements. Each prepared statement after the first holds one, and a parked cursor holds the slabs of its state: 3 for a scan or an `UNWIND` (the run, the table of large values, the runner's control), 4 for a `LOAD CSV`. The next statement needs its own slab and 19: it runs with 3 such scan cursors parked, or with 2 `LOAD CSV` cursors.
- An account the api opens for a statement's text or a builder is first asked of `mem_account_open`; when that returns `CN_ERR_NO_GRANT` or `CN_ERR_MEMORY_LIMIT`, it is admitted through the statement queue within the same bound, so it waits its turn behind queued admissions and asks running statements to give slabs back, instead of failing while they hold the memory.
- A background task never waits for another background task while it holds its grant. An append-path bulk load checks the index gates of its graph and registers its snapshot in one hold of the snapshot-table lock before it calls `mem_admit` (19-import-export.md). An inline algorithm is an operator of its statement's plan and runs on the statement's grant, never as a background task (17-algorithms.md). An index build waits in its step 2 without holding a grant (07-mvcc.md). One background grant is therefore enough at `N = 1`.
- Growth after admission uses `mem_grant_grow`, which never waits and never evicts below the floors. A result of `false` means that the operator spills. Each slab an admitted account takes lowers what the admission floor keeps free of the next, so a request for several slabs can be refused where single ones pass: `mem_grant_fill` grows a grant toward a total one slab at a time.
- One statement's plan is executed as stages and sub-plans that each fit the statement's grant, with temp-file handoffs and parked continuations (10-operators.md), so neither the sum of the operator minimums of a plan nor its nesting determines whether the statement can run.
- Compilation runs inside the statement's grant, in a paged arena (13-parser-binder.md) with at most 8 pages pinned. A plan, a stage list or a query text larger than the grant pages out to the temp file.

## Grant rules

- Free slabs are the arena minus all grants. The background floor is 8 slabs minus what background tasks hold. A statement admission always leaves the floor free. A background admission takes slabs from the floor, and takes from the other free slabs only while no statement is waiting.
- The transaction floor is `X` = 3 slabs minus what transaction accounts hold. Statement and background admissions, `mem_account_open` and `mem_grant_grow` always leave it free, so one transaction account can always be granted. A `MEM_ADMIT_TXN` request whose `min` fits the transaction floor takes from it at once and never queues; otherwise it queues as a statement. A transaction account never grows.
- The two lanes are served independently. While a statement is waiting, the head of the background lane takes only the background floor and asks no holder, so a background task never waits behind statements for floor slabs and never takes slabs that the head of the statement lane is waiting for. Once no statement is waiting, it is served like a statement head, from every free slab.
- `mem_account_open` (worker scratch, the CLI, each database's share) and `mem_grant_grow` follow the same rules. They never wait, take nothing while any admission is waiting, take only free slabs above the admission floors (`G_MIN + 4 × 3 + 8 + X = 42` slabs, minus what admitted accounts already hold), and never take the background floor. `mem_account_open` grants up to `want`. It fails with `CN_ERR_NO_GRANT` while an admission is waiting, so it cannot pass the queue, and with `CN_ERR_MEMORY_LIMIT` when fewer than `min` slabs are left. Because the cache grows into every free slab, the layers above `mem` open accounts through `buf_account_open`, which first has the cache give back clean frames above its floor (03-buffer.md). `mem_grant_grow` returns `false` for the fixed account and the reserves, while any admission is waiting, while the account has a shrink request, and for the plan cache above 1/64 of the arena.
- `mem_grant_shrink` is called only by the holder of a growable, opened or admitted account, while it holds no latch, to give back growth it no longer needs. An example is the grant that `pc_array` grew for a shortfall, given back at its close. The call takes back only unused slabs, never below the account's `min`, and wakes the admission queue like a release. A shrink request needs no call: the requested slabs are taken back as the holder puts them.
- A statement closed while the host still holds exported batches calls `mem_account_retire` on its account instead of `mem_account_close`. The unused grant comes back at once and the account never grows again. Each batch the host releases puts its slab and returns that slab's grant, and the last put closes the account. The batches stay on the account that the statement was admitted with, so no second admission is needed, and a waiting admission is woken like any release. The api retires the account when the host closes a result whose batches it still holds. A retired grant comes back only through the host's releases, so it does not count among the slabs a release can still give the head of the queue, and a head that leaves keeps a retired account's request.
- When the head of the queue lacks slabs and some release can still serve it (see the next rule), `mem_admit` asks for the missing ones, beyond those already asked, in this order: the cache down to its floor, then admitted accounts in id order down to their `min`. A request is first met at once from the account's unused grant, and when that gives anything back the park word moves, since the slabs may serve the other lane's head (a background grant taken back raises the background floor); the rest shrinks the grant by one slab at each `mem_slab_put` on that account, and at each `mem_slab_get` that fails to commit its slab, which gives its use back like a put. Accounts opened with `mem_account_open` are never asked. When a head that asked leaves, served or cancelled, every request is dropped and the new head asks for what it lacks on its next call.
- `mem` cannot tell a parked statement or one waiting on the host from a running one. The head of the queue fails with `CN_ERR_MEMORY_LIMIT` when free slabs, every admitted grant and the cache above its floor, less the transaction floor and, for a statement, the background floor, are still below its `min`: then no release can ever serve it. This check, and the account-table check, run before any holder is asked, so a failing head never cuts a grant. A statement's `min` is its whole grant, and an idle one runs no task that could answer a request: the host thread whose admission waits parks idle results itself, one at a time, until it is served (20-c-api.md).
- A pool slab begins with a 16-byte link to the next slab, and objects are rounded up to a 16-byte `stride`, so a slab holds `⌊65,520 / stride⌋` objects: 63 objects of 1,024 bytes.
- A chunk allocation takes any size up to `MEM_CHUNK_ALLOC_MAX`, 0 included, and an alignment that is a power of two up to 64. In every build each allocation starts on 8 bytes and 16 bytes follow it, so sanitizer and release builds use the same slabs and the gap stays poisoned whole (the sanitizer tracks 8-byte granules). An allocation needs at least one byte of the current slab, so a zero-size allocation never returns the next slab's address.
- In sanitizer builds, every byte that no caller owns is poisoned: free slabs (committed or not), chunk slab headers, the 16 bytes after each chunk allocation, unused chunk space, pool slab links, entire free pool objects, and the padding between an object and its stride. `mem` opens only the bytes it reads or writes, and only while it does so.
- Slabs of `ACC_CACHE` are in state `FRAMES`, pool slabs are in `POOL`, and every other taken slab is in `OWNED`. A put with the wrong state, or by an account that does not hold the slab, traps (invariant 2).
- A `mem_slab_get` whose commit fails is counted in `commit_failures` and does not raise the peak, since the peak counts only slabs that are handed out.
- `mem_runtime_deinit` traps if an admission is still queued, a dynamic account is still open, or a fixed account other than the runtime's own tables still uses a slab.

## Invariants

1. `Σ account.used × 65,536 ≤ arena_committed ≤ arena_bytes`.
2. A slab has exactly one state and, if it is `OWNED`, exactly one account.
3. At every moment `account.used ≤ account.granted`, and `Σ granted ≤ arena_bytes / 65,536`.
4. A waiter in the admission queue holds no latch, pin, grant or transaction-table lock.
5. No reserve account ever lends a slab to a dynamic account.
6. No object is larger than one slab. A value, key, row or buffer that can be larger is a chain of chunks, a paged structure or a temp-file stream.
7. `mem_account_close` verifies that `used == 0`. In every build, a leak fails the test that was running.

## Progress proof sketch

Let `W` be the admission queue. Every member of `W` holds nothing (invariant 4). A running holder has at least its `min`, so by the operator contract it reaches a morsel boundary in bounded work, where it either finishes, gives memory back, or parks. Commit, checkpoint, cleaning and error paths use reserves that `W` never touches (invariant 5), so they finish without `W`. I/O needs no engine resource, and a worker waiting for I/O serves completions itself (09-scheduler.md). So either some holder releases memory, or all holders are parked at their floors or waiting on the host, and then the head of `W` gets `CN_ERR_BUSY`, at once if its own connection holds the memory, else at its busy timeout. FIFO order prevents starvation among admitted sizes. A background task waits in its own lane: while statements wait, its head is served from the background floor, which no statement, open or growth takes, so it waits only for an earlier background grant to end, which holds no wait on statements ("Admission"); once no statement waits, it is served like a statement head. A statement head never counts the background floor as releasable, so a background task cannot hold up a statement beyond its 8 slabs. Model M6 checks this with a deep plan, nested `Apply`, an idle cursor, a host holding two result batches during a resume, and a writer at the minimum with one worker.

## Memory and spill

This module itself spills nothing. It is the reason that others spill: `CN_ERR_NO_GRANT` and a `false` from `mem_grant_grow` are the only two signals, and both mean "use your disk path now".

## Failure modes

| Failure | Result |
|---|---|
| Limit below `L_MIN(N, PS)` | `cn_open` fails with `CN_ERR_LIMIT_TOO_SMALL`, nothing is created |
| OS refuses to reserve the arena, or (`CN_OPEN_COMMIT_ARENA`) to commit it at init | `cn_open` fails with `CN_ERR_OS_COMMIT` |
| OS refuses to commit a slab later (never under `CN_OPEN_COMMIT_ARENA`) | `CN_ERR_OS_COMMIT`, or `CN_ERR_MEMORY_LIMIT` under the process claim; the caller spills or fails like on a failed grant; the event is counted in `mem_stats.commit_failures` |
| Thread creation fails at init | `cn_open` fails, already-created workers stop |
| The CLI cannot set the process cap | Exit code 3 unless `--memory-scope engine` is given (D-LIMITSCOPE) |
| An OS call fails under the cap because the process is at `L` | The error of that call, handled by its caller; a refused slab commit is counted in `commit_failures` |
| Account closed with slabs in use | `CN_ASSERT` trap (a bug, caught by tests) |

## Tests

- `u_mem_bound`: random sequences of admit, grow, shrink, cancel and release, checking invariants 1 to 3 and the runtime totals after each step. Then six threads admit, park, cancel, grow and give back at once, beside a cache thread and a checker that reads the totals under the budget lock: no slab is held twice, no wake-up is lost, and every total is consistent. Every slab a statement may take is held until one thread has waited and one has cancelled, and each thread cancels its first wait, so both happen on any schedule.
- `u_mem_terms_statements`: the last sizing call that `mem_runtime_init` makes passes the same `statements_max` that `mem_statements_max` then returns.
- `u_api_cli_chain`: the CLI's slabs over a real runtime: the chains of slabs in which the CLI keeps values, bump allocation in them, and the slabs its account takes beyond the initial grant.
- `u_api_cli_grow_connected`: the CLI's account grows while a connection is open, as in the program.
- `u_mem_account_retire`: a retired account gives back its unused grant at once, never grows, returns one slab of grant per put, and closes at its last put. An account retired with nothing out closes at once. When the last two slabs are put from two threads at once, the account closes exactly once, and a put's late reclaim finds it closed. The last put serves a waiting admission. An admission that only a retired grant could serve fails with `CN_ERR_MEMORY_LIMIT` instead of waiting. A head that leaves keeps the retired account's request, so each later put still returns its slab and the account never grows.
- `u_mem_park`: a holder of the whole grant is asked nothing by a waiting admission; parked, it keeps the slabs it uses and those it is told to keep, the park word moves and the admission is served; a second park that keeps none gives the rest. An admission of what it gave back waits for the other holder to close, then joins the holder's account. Of two parked statements the first queued to resume lacks what the other keeps; the other is served behind it, a new statement is not.
- `u_mem_admit_blocked`: an owner's idle account holds what the head of the queue lacks: the head is blocked for that owner, not for another one, nor for a need the other accounts could serve, nor once the account closes; a waiter behind the head is not blocked.
- `u_mem_grant_give_back`: `mem_grant_shrink` gives back only unused slabs above the account's `min`. Growth given back by an opened account moves the park word and lets a waiting admission in.
- `u_mem_txn_floor`: with every statement slab held, a statement waits, while the first transaction account is granted at once from the transaction floor and cannot grow. A second one queues, and is admitted when the first one closes.
- `u_mem_min_formula`: for `N` = 1…64 computes `A(N, 4,096)` and compares it with a brute-force search, for the table's sizes, with and without the CLI, and for tables that grow with the arena; checks that open succeeds at `L_MIN` and fails at `L_MIN − 65,536`; checks the table of "Minimum limit" at 1, 8 and 64.
- `f_mem_alloc_fail`: counts every `mem_` call in a scenario, then reruns the scenario once per call with that call failing, and once per call with all later calls failing. It checks the result, handles, temp files and account counters. In `mem`, the failing call is the slab commit: slabs, a chunk and a pool on one account return `CN_OK` or `CN_ERR_OS_COMMIT`, give everything back and count each failure. A failed get does not raise the peak, and it answers a shrink request that arrived while it was committing, waking the waiter.
- `u_os_thread_count`.
- `f_mem_process_cap`: the CLI under its own cap of 64 MiB (Job Object on Windows, `RLIMIT_DATA` on Linux) runs the CLI scripts, a load, two sorts, a streamed result and an in-memory database larger than the cap. The process peak stays at or below the cap, and `commit_failures` is zero.
- `s_mem_two_queries`: two statements each requiring 13 slabs with 21 free. One runs and then the other.
- `s_mem_idle_cursor`: one host thread opens a cursor, holds two batches, stops reading and starts a second statement. The cursor's grant leaves too little for a second one and there is no busy timeout; the second statement completes. The cursor then reads its remaining rows in order, or closes while parked; once with a scan and once with a sort below the cursor.
- `m_resource_waits`: model M6 (24-testing.md).
- `u_mem_slab`: slabs are aligned, handed out in address order, and refused past the account's grant. A second put, or a put by another account, traps.
- `u_mem_process_scope`: a runtime scoped to the process counts the process's memory and commits only its own header at init. A slab whose commit is refused returns `CN_ERR_MEMORY_LIMIT` and is counted. With `commit_all`, the whole arena is committed at init, its untaken slabs stay poisoned, and the lowest slab is handed out first.
- `u_mem_slab_threads`: four threads that get and put slabs at the same time never hold the same slab.
- `u_mem_chunk`: chunk allocations keep their alignment and size, headers and whole gaps stay poisoned, and starts are 8-byte aligned. A zero-size allocation on a full slab moves to a new slab, the slab counts are those of the 16-byte gap, and a reset gives back all but the first slab.
- `u_mem_tp`: the `mem_tp` allocator returns aligned memory, and null for a size above the chunk limit or past the grant.
- `u_mem_pool`: a pool returns each object once, never lets an object straddle a slab, keeps free objects and padding poisoned (including objects smaller than the free-list link), and frees its slabs on deinit.
- `u_mem_reserve_db`: the minimum arena holds the reserve share of one database and refuses a second with `CN_ERR_MEMORY_LIMIT`. With room, two databases hold two shares, each including a system transaction slab, and every slab of them can be taken. No later share is taken while an admission is waiting. Each close gives its share back.
- `u_mem_db_fixed_share`: a second database grows `ACC_FIXED` by `mem_terms.db_fixed_bytes` along with its reserve shares, and its close gives all of it back. With fewer free slabs than that, the add returns `CN_ERR_MEMORY_LIMIT` and nothing changes.
- `u_mem_account`: opening accounts stops at the floor left by the minimum limit, at the background floor and at the account table size, and fails with `CN_ERR_NO_GRANT` while an admission is waiting. Growth takes nothing while an admission is waiting.
- `u_mem_admit_fifo`: waiting admissions are served in order, a call that fails leaves the queue, and the head asks a holder above its minimum to give slabs back.
- `u_mem_admit_cancel`: a waiter that leaves from the middle or the tail preserves the order of the others and the head's requests. A head that leaves drops its requests, and the next head asks again. The last one out leaves no request.
- `u_mem_admit_cancel_threads`: waiters join and cancel from both ends while a holder gives back and takes slabs on another thread. The queue and the requests are empty at the end.
- `u_mem_admit_background`: while a statement is waiting, a background task gets its floor at once, and only the floor even if more slabs are free, without asking holders. A second one waits in its lane, asks no holder, and is served when the first one ends.
- `u_mem_admit_background_wake`: a statement head's ask that takes back a background task's unused grant moves the park word, so that the waiting background head is served.
- `u_mem_admit_busy`: with a full account table, admissions fail with `CN_ERR_BUSY` at once, a newcomer does not queue, a head fails the same way and drops its requests, and no holder is asked.
- `u_mem_model`: a random model over admit, cancel, get, put, grow, open, close, cache traffic and a table filled with empty accounts, for six seeds, with opens of `min` up to 20 and statements of `min` up to 70. After every step it checks FIFO per lane, the lane rules, grant bounds, no request with an empty queue and no head left servable with its word unmoved. `CN_ERR_MEMORY_LIMIT` comes only when no release could ever serve the request, `CN_ERR_BUSY` only with a full table, and neither cuts a grant or adds a request; a waiting head can still be served; a background head behind statements and a waiter behind a head ask nobody. Every outcome, `CN_ERR_MEMORY_LIMIT` at the head and `CN_ERR_BUSY` included, must occur.
- `u_mem_admit_limit`: a request above the admission ceiling fails at once, a background `min` above 8 is refused, a background task may use the reserved floor, and a head that can never be served fails without cutting any grant.
- `u_mem_grant_fill`: beside one statement at the minimum arena, growth of several slabs at once is refused, and `mem_grant_fill` reaches the same total; it never lowers a grant and never takes the background or the transaction floor.
- `u_mem_grant_shrink`: shrink requests ask the frame cache for what is above its floor, and never for more.
- `x_stackcheck`: the heaviest path of direct calls stays within 196,608 bytes, and each cycle in the call graph has a listed bound.
- `u_api_stack_high_water`: statements of every language, with sorts, joins, aggregates, path searches, index builds and algorithms, run on one worker; its stack, which starts as zero bytes, is then read down to the last byte that is not zero, and that mark is below 196,608 bytes.
- `u_api_stack_deep_statements`: statements of every language nested 20 times run, and nested 5,000 times compile, with the stack below the same mark.
- `u_api_stack_deep_values`: lists and maps nested 200 deep are written as text and as JSON, and 2,000 deep end with `CN_ERR_MEMORY_LIMIT`, with the stack below the same mark.
- `u_mem_header`: the chunk limit is below the slab size, and the slab size is 65,536 bytes.

## Lessons applied

1 (reserve before allocating, no exempt path), 2 (grants are all-or-nothing, and a failed grant never means no limit), 13 and 14 (tables are sized by RAM, not by data), 28 (compilation has a budget), 38 (codec windows are inside the budget).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X2 base RAM: `B`, allocations made by the OS after init, loader threads, per `N` and per target | `OS_SLACK` = worst observed amount × 2, rounded up to 64 KiB. If `B + OS_SLACK + A(1, 4,096) × 65,536` > 32 MiB, cut `CN_IMAGE_BYTES` first | `OS_SLACK` = 262,144 |
| X2 stack size | Lower `STACK_BYTES` only if `x_stackcheck` and `u_api_stack_high_water` both show at least 25% unused at the new size | 262,144 |
| X12 budget lock | Split the lock per account class only if it takes more than 2% of active time at 16 threads | One mutex |
| X14 operator minimums | `G_MIN` is the smallest value at which every operator test in 10-operators.md passes at 32 MiB, `N = 1` | 19 slabs |
