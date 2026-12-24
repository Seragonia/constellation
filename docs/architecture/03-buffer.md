# Buffer and page table

## Responsibilities

- Cache pages of the database file and of the temp file in fixed frames taken from the arena.
- Translate `(file, page id)` to a frame, for resident pages only.
- Latch frames, pin them, read them in batches, write dirty ones, and evict them.
- Apply the copy-on-write rule: a page whose `write_gen` is older than the epoch of its database file is never modified in place.
- Verify every page read from disk before any caller sees it.

## Interface

```c
/* Layer 4: frames, page table, CLOCK, cleaning, epochs and the copy-on-write rule. Engine workers only. */
#ifndef CN_BUF_H
#define CN_BUF_H

#include "base.h"
#include "fmt.h"
#include "mem.h"
#include "os.h"
#include "sch.h"

enum : uint32_t { BUF_PIN_MAX = 16, BUF_PREFETCH_MAX = 64, BUF_BLOCK_MARKS = 24 };

/* BUF_PIN is a residency pin with no latch. */
enum buf_mode : uint8_t { BUF_PIN = 0, BUF_SHARED = 1, BUF_EXCLUSIVE = 2 };

typedef struct buf_pool buf_pool;
typedef struct buf_frame buf_frame;

struct buf_config {
    struct sch *sch;
    uint32_t page_size;
    uint32_t n_workers;
};

struct buf_stats {
    uint64_t hits;
    uint64_t misses;
    uint64_t pages_read;
    uint64_t pages_written;
    uint64_t evictions;
    uint64_t frames_resident;
    uint64_t frames_dirty;
};

/* One file's share: its dirty frames, its pages written since it was attached, and its halt status (CN_OK if none). */
struct buf_file_stats {
    uint64_t dirty;
    uint64_t written;
    cn_status halted;
};

/* Host thread. Tables come from MEM_ACC_FIXED, frames from MEM_ACC_CACHE and stable copies from MEM_ACC_RES_CLEAN.
 * CN_ERR_ARGUMENT for a page size other than FMT_PAGE_SIZE or a worker count outside 1 to 256. */
[[nodiscard]] cn_status buf_pool_init(mem_runtime *runtime, const struct buf_config *config, buf_pool **out);
/* Host thread, after every file was discarded; waits for the completions still running for the pool's own requests. */
void buf_pool_deinit(buf_pool *pool);

/* `file` everywhere is the slot (0-63) this call binds an open database or temp file to, until buf_discard_file.
 * db_seed is the low 32 bits of the database's db_id; temp pages check only their checksum and page id. A database
 * takes its share of the reserves (mem_reserve_db_add) and sets aside its frames for commit and checkpoint, from one
 * slab of MEM_ACC_RES_COMMIT and two of MEM_ACC_RES_CKPT. CN_ERR_BUSY when every slot is bound; for a database, the
 * errors of mem_reserve_db_add and mem_slab_get, and CN_ERR_LIMIT_TOO_SMALL when the frame table is full. */
[[nodiscard]] cn_status buf_file_attach(buf_pool *pool, os_file *file, bool temp, uint32_t db_seed, uint8_t *out);
/* Gives a database's slot the identity of its file, until buf_discard_file. */
void buf_file_identify(buf_pool *pool, uint8_t file, const os_file_id *id);
/* Whether id is the file of a database open in this process. */
bool buf_file_is_database(buf_pool *pool, const os_file_id *id);
/* The binding's lease, which a reference to a page of it keeps; a discard advances it. */
uint32_t buf_file_lease(buf_pool *pool, uint8_t file);
/* Stops the file's writes with status, which its new pages, cleaning and buf_flush_gen return from then on, until
 * buf_discard_file. The first halt wins; a later one changes nothing. */
void buf_file_halt(buf_pool *pool, uint8_t file, cn_status status);

/* Pin and latch; a miss waits serving I/O, so the caller holds no latch. Errors: CN_ERR_IO and the other read
 * errors of os_io, CN_ERR_CORRUPT_PAGE, CN_ERR_NO_FRAME, CN_ERR_IO_HALTED, and on a temp file the status of a failed
 * write for the page it lost, also once its frame was evicted, or for any miss of the file, until it is discarded,
 * once more than 64 of its lost pages were evicted at once. buf only returns CN_ERR_CORRUPT_PAGE: a stale reference
 * gets it on a healthy database, so the caller judges whether it is corruption. */
[[nodiscard]] cn_status buf_fix(buf_pool *pool, uint8_t file, fmt_pref expect, uint8_t expect_type,
                                uint32_t expect_tree, enum buf_mode mode, buf_frame **out);
/* buf_fix through a reference that may outlive its file's binding: CN_ERR_HANDLE_CLOSED once the slot's lease is no
 * longer lease, also when the slot was discarded or bound again. */
[[nodiscard]] cn_status buf_fix_leased(buf_pool *pool, uint8_t file, uint32_t lease, fmt_pref expect,
                                       uint8_t expect_type, uint32_t expect_tree, enum buf_mode mode, buf_frame **out);
/* Never waits: false when the page is missing, still being read, or read ahead and not yet checked by a buf_fix. */
bool buf_try_fix_resident(buf_pool *pool, uint8_t file, fmt_pref expect, enum buf_mode mode, buf_frame **out);
/* Pins the frame of a temp page that a failed write lost, so its owner reads the bytes before it drops the page; false
 * when the page has no such frame. Unfix with BUF_PIN. */
bool buf_fix_lost(buf_pool *pool, uint8_t file, uint64_t page_id, buf_frame **out);
/* mode is what the caller holds now: the mode it fixed with, or the one buf_latch added. */
void buf_unfix(buf_pool *pool, buf_frame *frame, enum buf_mode mode);
/* The pins the calling worker holds. A statement's turn ends with none (api asserts it), so a pin is never given back by
 * another worker. */
uint32_t buf_pins_held(buf_pool *pool);
/* Latches a frame fixed with BUF_PIN, ranked like any latch. */
void buf_latch(buf_pool *pool, buf_frame *frame, enum buf_mode mode);
/* Page size bytes, valid while fixed. */
uint8_t *buf_data(buf_frame *frame);
/* A mark that the page's owner sets once it has checked the layout of the fixed frame's bytes. It lasts until the frame
 * takes other bytes from disk or another page, so the owner checks once per load instead of once per fix. */
bool buf_shape_checked(buf_frame *frame);
void buf_shape_set(buf_frame *frame);
/* The same for each part of the page (a packed leaf's block), for its first BUF_BLOCK_MARKS parts. A later part is
 * never marked, so its owner checks it every time. */
bool buf_part_checked(buf_frame *frame, uint32_t part);
void buf_part_set(buf_frame *frame, uint32_t part);

/* Zeroed frame in the file's epoch, exclusive, dirty, header prefilled. The caller may hold latches: then a frame
 * that cleaning or a read in flight would free gives CN_ERR_NO_FRAME. Errors as buf_fix, or for a temp file whose
 * pages a failed write lost, that write's status until the file's owner dropped them, or until it is discarded once
 * more than 64 of them were evicted. */
[[nodiscard]] cn_status buf_new(buf_pool *pool, uint8_t file, uint64_t page_id, uint8_t type, uint32_t tree,
                                buf_frame **out);
/* Copy of old under new_page_id, exclusive, dirty; old stays fixed and unchanged, the caller frees its id in sm. */
[[nodiscard]] cn_status buf_cow(buf_pool *pool, buf_frame *old, uint64_t new_page_id, buf_frame **out);
/* Runs body(arg) in the calling turn, whose buf_fix, buf_new and buf_cow of the database file inside it take one of
 * its 8 frames set aside for MEM_ACC_RES_COMMIT or its 24 for MEM_ACC_RES_CKPT when the cache has none. Returns
 * body's status. */
[[nodiscard]] cn_status buf_with_reserve(buf_pool *pool, uint8_t file, mem_account account,
                                         cn_status (*body)(void *arg), void *arg);
/* write_gen is below the epoch of the frame's file slot. */
bool buf_needs_cow(buf_pool *pool, buf_frame *frame);
/* Caller holds the exclusive latch; traps when the frame needs a copy. */
void buf_mark_dirty(buf_pool *pool, buf_frame *frame);

/* prefs sorted by page id, n at most BUF_PREFETCH_MAX; holding no latch. */
void buf_prefetch(buf_pool *pool, uint8_t file, const fmt_pref *prefs, uint32_t n);

uint64_t buf_epoch(buf_pool *pool, uint8_t file);
/* Only while that database's open sets its epoch from the root. */
void buf_epoch_set(buf_pool *pool, uint8_t file, uint64_t epoch);
/* Caller holds that database's freeze gate exclusively. */
void buf_epoch_advance(buf_pool *pool, uint8_t file);
/* Database files, max_gen below the epoch. Returns when every frame of the file with write_gen <= max_gen is clean;
 * the halt's status once the file halted, CN_ERR_IO_HALTED when a write of it failed. */
[[nodiscard]] cn_status buf_flush_gen(buf_pool *pool, uint8_t file, uint64_t max_gen);
/* One bounded cleaning batch, after the previous batch completed; holding no latch. Also gives back the cache slabs
 * mem asked for. */
void buf_clean_step(buf_pool *pool, uint32_t max_pages);
/* mem_account_open for a holder that never waits; holding no latch or pin. When too few slabs are free, the cache
 * first gives back unpinned clean frames above its floor, and on a worker thread it writes its dirty pages first, so
 * the slabs it grew into never refuse the account. A host thread that gets CN_ERR_MEMORY_LIMIT calls again from a
 * worker task. */
[[nodiscard]] cn_status buf_account_open(buf_pool *pool, uint32_t min_slabs, uint32_t want_slabs, mem_account *out);
/* False if a frame of the run is pinned, being read or written; else unlinks every frame of it. A frame that a
 * cleaner pins while the call runs may leave the run partly unlinked, and false. */
bool buf_pages_detach(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n);
/* Holding no latch and no pin of the run: buf_pages_detach that waits for the run's reads and writes and for the pins
 * of tasks on other workers. With one worker a pin alone can only be the caller's, so it traps. */
void buf_pages_detach_wait(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n);
/* Before the slot's os_file_close, with no frame of it fixed: advances its lease, waits for its I/O, drops its frames,
 * gives back a database's reserves and frees the slot. */
void buf_discard_file(buf_pool *pool, uint8_t file);
void buf_stats_read(buf_pool *pool, struct buf_stats *out);
void buf_file_stats(buf_pool *pool, uint8_t file, struct buf_file_stats *out);

#endif
```

`buf_config` carries the scheduler the pool waits through, the page size and `N` (for the floor of `16 × N + 24` frames); `buf_stats` counts hits, misses, pages read and written, evictions, and resident and dirty frames; `buf_file_stats` gives one file's dirty frames, pages written and halt status, so a checkpoint measures and watches its own file while other databases share the pool. `buf_frame` stays opaque: its 64-byte layout below is private to `buf`.

Errors: `CN_ERR_IO` (also for a short transfer) and the other read errors of `os_io`, such as `CN_ERR_CORRUPT_TRUNCATED` past the end of the file; `CN_ERR_CORRUPT_PAGE` (a checksum, id, type, tree or generation mismatch: the frame is never returned, and the next fix of the page reads it again); `CN_ERR_NO_FRAME` (every frame is pinned and the caller is at its pin limit: the caller releases its pins and retries, see invariant 6); `CN_ERR_IO_HALTED` or the status that a `buf_file_halt` gave; and `CN_ERR_HANDLE_CLOSED` (from `buf_fix_leased` after its file's binding ended).

## Data structures

| Structure | Size | Notes |
|---|---|---|
| Frame data | `PS` bytes, 16 frames per `FRAMES` slab at `PS` = 4,096 | Taken from and returned to `mem` slab by slab as the cache grows and shrinks |
| `buf_frame` | 64 bytes, one cache line | Atomic `page_id` and `write_gen` (u64); the `data` pointer; atomic `latch`, `pins`, `state`, `file` and `error` (u32); `index`, `hash_next`, `free_prev` and `tree` (u32); `type`, `listed` and `list` (u8) |
| Frame table | `64 × frames_max` bytes in `ACC_FIXED`, `frames_max = arena_bytes / PS`, at most 2^23 (a 32 GiB cache: one directory slab of frame-table slabs) | 464 KiB at a 29 MiB arena; the pool object, the slot table and the directory take one slab each of `T` |
| Page table | Open-chained hash, 4-byte buckets, the power of two at or above `frames_max` | Key `(file slot, page_id)`, the hash is a multiply-shift, as the engine chooses the page ids |
| Slot table | 64 entries, one per attached file: its epoch (database files), its halt status, its lease (the `lease` of `lob_loc`, 05-tree.md), the first frames of its database's reserve slabs, and for a temp file the ids of up to 64 evicted lost pages (512 bytes) | One slab of `ACC_FIXED`, apart from the pool object; an epoch is written only under its database's exclusive freeze gate, read with acquire. The first `buf_file_halt` wins. A discard advances the lease, then locks and unlocks every stripe before it scans, and `buf_fix_leased` compares the lease under the stripe it pins or links the frame under, so the discard sees every frame such a fix made with the old lease |
| Page-table locks | 64 mutexes (stripes by bucket) | Rank 5 |
| Clock hand and free list | 1 mutex, rank 6 | Takes no frame latch |
| Cleaning batch and its copies | 1 mutex, rank 4, below the stripes the batch takes to pin its pages | `try`-only against frame latches |
| Latch park table | Uses `os_park` on the frame's latch word | No OS object per frame |

Frame state is one atomic 32-bit word: a residency value in bits 0–1 (`FREE`, `READING`, `VALID`, `DOOMED`), the flags `DIRTY` (bit 2), `IO` (bit 3) and `LOST` (bit 6, a temp page whose write failed), the CLOCK hint `REF` (bit 4), `CHECKED` (bit 5, a fix has compared the page's type and tree), and the owner's layout marks (bits 7 to 31). `READING`: a read is in flight; nobody holds its latch; whoever needs the page waits in `sch_wait_frame`, which serves I/O completions until the state changes. `DIRTY`: the frame bytes differ from the page on disk. `IO`: a write of this page is in flight from a stable copy or from the frozen frame itself; the frame can still be fixed and, if it belongs to the current epoch, modified. `DOOMED`: the read or its verification failed. Waiters pass the word and a mask to `sch_wait_frame`: `(0x3, READING)` for a read in flight, `(IO, IO)` for a write in flight. A frame is clean when it is `VALID` with neither flag. Only a holder of the exclusive latch sets `DIRTY` (`fetch_or`, release); only a holder of the latch, shared or exclusive, clears it together with setting `IO`, in one compare-exchange (acq_rel); the completion of a successful write only clears `IO` (`fetch_and`, release). Every read of the state that decides residency, cleanliness or eviction uses acquire. `REF` is a hint: a hit sets it with `fetch_or` and the hand clears it with `fetch_and`, both relaxed, so a lost or late hint changes only which frame is evicted, never correctness. No access to the word of a frame in the page table is a plain store. No latch is ever held across an I/O.

Latch word: bit 31 means exclusive held, bit 30 waiters present, bit 29 a writer waits, and bits 0 to 28 hold the shared count (`SCH_LATCH_*` in `sch.h`). Frames are latched through the `sch_latch_*` calls, which take the rank on acquire and on release. Acquire and release are single compare-exchange loops with `memory_order_acquire`/`release`.

- A shared acquire succeeds only when bits 31 and 29 are both clear. While a writer is parked, bit 29 or bit 31 is set, so no reader can enter. Readers can pass a waiting writer only between a release that wakes it and its retry, and a retry that fails sets bit 29 again. A stream of overlapping readers therefore cannot keep a writer out. Every descent latches the root of a tree shared, so without this bit a steady stream of readers would keep the tree's writers out.
- An exclusive acquire succeeds only when bit 31 is clear and the count is 0. It clears bit 29 in the same compare-exchange. Other waiting writers set it again when they wake.
- A failed acquire sets bit 30 (and bit 29 for a writer) in one compare-exchange and calls `os_park(word, value it stored)`. `os_park` compares the word with that value under the park table's lock and returns at once if it differs, so a release that lands between the compare-exchange and the park is never missed.
- A release whose new word has no holder clears bit 30 in the same compare-exchange and, if bit 30 was set, calls `os_unpark_all`. Every woken thread retries from the start. A release that leaves holders wakes nobody: no waiter could proceed.
- Nobody has a hard bound on how often others pass them: readers can be passed by writers, and writers by each other, as in PostgreSQL's LWLock and the shared mutexes DuckDB uses. Latches are never held across an I/O or a turn, so a wait is short next to a turn of about 1 ms (09-scheduler.md): under contention, in each mode 99% of waits stay under 100 µs and 99.9% under 1 ms. The longest wait has no bound, because Windows can keep a woken waiter, or a holder in the middle of its hold, off the CPU for milliseconds. Measured on Windows with 8 cores, 16 tasks, a 1 µs hold and 1 writer in 8: the longest wait was 0.8 to 17 ms, and 0.04% to 0.3% of waits lasted 100 µs or more. Windows' SRW lock in the same loop had a longest wait of 5 to 10 ms, and 17% to 24% of its exclusive waits lasted 100 µs or more.

Model M7 checks exclusion, no lost wake-up, and that a parked writer always has bit 29 or bit 31 set.

## Read verification

A page read from the database file is accepted only if all hold, in this order: CRC32C over bytes 4 to `PS − 1` seeded with the low 32 bits of `db_id`; `page_id` field equals the requested id; `write_gen` equals `expect.write_gen`; `page_type == expect_type`; `tree_id == expect_tree`; `write_gen ≤` the epoch of the page's file slot. Any failure is `CN_ERR_CORRUPT_PAGE`. Temp-file pages check CRC and page id only.

## Miss protocol

1. `buf_fix` looks up the page table under the stripe lock. A resident frame is pinned and the lock is dropped. If the frame is `READING` (another task's miss, or a prefetch), the caller must hold no latch, exactly as for a miss, and waits in `sch_wait_frame`: the worker collects and handles I/O completions, its own or anyone's, until the frame leaves `READING`. It never parks on a word that only an uncollected completion can change, so one worker is enough. Then the latch is taken (blocking on a latch is allowed: a latch is held only by a task that is running on another worker, never across a turn or an I/O).
2. On a miss, the caller must hold no page latch. `bt` calls `buf_try_fix_resident` for children while it holds the parent latch. The call returns false for a missing page, for a `READING` one, and for a read-ahead page that no `buf_fix` has yet compared with its expected type and tree (a read-ahead does not know them, so its read checks only the checksum, id and generation). When it returns false, `bt` unlatches the parent, calls `buf_fix` on the child with no latch held, unfixes it, and restarts the descent from the root. The restart finds the child resident unless it was evicted in between, in which case the loop repeats. Each iteration performs one read, so progress is guaranteed.
3. On a miss, `buf_fix` takes a frame (from the free list, else from the clock), inserts it as `READING`, drops the stripe lock, submits the read and calls `sch_wait_io`, which serves completions until this one arrives. Other tasks that need the same page wait as in step 1.
4. The completion handler (`os_io.complete`, run inside `os_io_collect` before the request's `done` word is set) verifies the page and sets the frame to `VALID` or `DOOMED`. Any worker may run the handler, and it takes no latch.

## Replacement

- Plain CLOCK with one reference bit, the same for all page types and all access patterns. A hit sets `REF` in the state word (relaxed `fetch_or`). New pages enter with `REF` clear. The hand skips pinned frames and frames in `READING` or with `IO`, and gives frames with `REF` a second pass, clearing the bit.
- Inner pages have no extra weight, and sequential scans have no private frames.
- The reader skips dirty frames and takes the next clean victim. When the cache is full, it asks the cleaner for a batch, without waiting or holding a lock, if the sweep passed a dirty temp frame or every frame, or if more than half of the attached cache frames are dirty. This keeps room for reads between checkpoints, including the reads needed to drain the delta.
- Read-ahead is paused when the free frames plus the clean unreferenced frames would fall below the cache floor, once the cache holds at least that floor. The number of clean unreferenced frames is the resident frames minus the dirty ones, the frames being written, the pins that tasks hold, the reserve frames in use and the lost temp pages. A frame that is both pinned and dirty counts twice, so the estimate errs toward pausing.

## Cleaning and write-back

- Claiming a frame for a write is one transition, the only one that sets `IO`: under the latch, shared or exclusive, a compare-exchange from a word with `DIRTY` set and `IO` clear to the same word with `DIRTY` clear and `IO` set (acq_rel). It fails, changing nothing, if `IO` is set or `DIRTY` is clear; the caller then skips the frame. So at most one write of a frame is in flight.
- `buf_clean_step` walks the frames in clock order from its own hand and claims up to one slab of dirty pages (`65,536 / PS`, 16 at `PS = 4,096`). It pins the candidates and sorts them by file and page before copying. For each dirty frame it takes the shared latch with `try`, copies the page into the stable-copy slab `ACC_RES_CLEAN`, stamps the checksum in the copy, claims the frame and releases the latch. A frame whose latch is busy or whose claim fails is skipped. Consecutive pages of the same file share one transfer, whose completion settles every frame separately before releasing the slab. A contiguous read-ahead can also borrow the idle slab for one transfer, checking each page independently. No latch is held while a write is in flight.
- The completion handler of a successful write clears `IO` and leaves `DIRTY` alone. A writer that changes the page during its write must take the exclusive latch, so its `DIRTY` lands strictly after the cleaner's copy and clear and survives the completion, and the page is written again later. There is no sequence number and no compare at completion, so no completion can overwrite a later `DIRTY`.
- The stable-copy slab holds one batch. A second `buf_clean_step` waits in `sch_wait_frame` for the completions of the first batch.
- A dirty page is written to its own page id. That id was allocated in the current or an earlier unsynced epoch and is not reachable from a durable root, so the overwrite is safe (invariant 2).
- Any worker that fails to find a clean victim runs cleaning batches itself, waiting for each one, until a frame frees up or the cleaning hand has passed every frame once. There is no cleaner thread.
- `buf_flush_gen(max_gen)` runs passes over the frame table until one pass finds no frame with `write_gen ≤ max_gen` that has `DIRTY` or `IO`. In a pass it waits for every such frame with `IO` (a cleaner write that started before the freeze may carry an older image; the frame keeps `DIRTY` if it changed after that copy), and writes every such frame with `DIRTY` and no `IO` directly from the frame, 16 at a time, taking the latch exclusive to stamp the checksum in place and claim the frame, then releasing it before the write; a shared latch would let readers see the checksum bytes change. Such frames are frozen: nobody may modify them (writers copy them), so the frame bytes are the frozen image and the next pass finds them clean. A frozen frame is written at most twice: once by the old cleaner write, once from the frozen bytes. It returns once a pass finds no such frame, or the halt's status once the file halted (`CN_ERR_IO_HALTED` when a write of it failed); a batch it claimed before the halt is not written, its frames stay dirty, and the call wakes the collector, which may be waiting for one of them and would get no completion. Pages of that generation that were evicted earlier are already on disk.

## Copy-on-write rule

- Each open database file has its own 64-bit epoch in its slot of the slot table. The epoch is set when the file is opened (08-log-recovery.md: R10 step 1 when pages were replayed, then R11). It advances only under that database's exclusive freeze gate, by a checkpoint freeze or the publication of a new view (07-mvcc.md). Opening or recovering another database never changes it: with A at live epoch `e + 1` and B opened from a root of epoch `e − 1`, A's page of generation `e` still needs a copy before it is changed.
- A frame may be modified in place only if its `write_gen` equals the epoch of its own file slot. Otherwise the caller obtains a new page id from `sm`, calls `buf_cow`, redirects the parent reference to the new `fmt_pref`, and reports the old id to `sm_free`.
- A dirty frame with an older `write_gen` (frozen by a checkpoint and not yet written) is immutable until it is written. A writer that needs it copies it, and the frozen frame stays for `buf_flush_gen`.
- Readers that hold a view of an older epoch read old frames or re-read old pages from disk. Those pages are not reused while the view is pinned (05-tree.md, space map).

## Invariants

1. A `(file slot, page id)` maps to at most one frame. A slot is free again only after `buf_discard_file` has dropped its frames and collected its I/O, so a frame never outlives the file it caches, and two open copies of one database never share a frame.
2. No write is issued to a page id that is reachable from either durable root slot or from a referenced frozen view.
3. A frame is modified only under its exclusive latch, and only if its `write_gen` equals its file slot's epoch.
4. If a frame has `pins > 0`, it is never evicted or reused.
5. Between morsels, a task holds no pin, and no latch.
6. A task holds at most `PIN_MAX = 16` frames at once, of which the plan arena keeps up to 6 fixed between its pins (12-plan.md). The pool keeps `16 × N + 24` frames beyond the reserves, so a task below its pin limit always finds a frame once the cleaning hand has passed every frame.
7. The size of the metadata depends only on `arena_bytes`. A database of any size adds no bytes.
8. The same disk bytes are never cached twice: there is one page size per file and one frame per page.

## Memory and spill

- Frames are `ACC_CACHE`. The cache gives slabs back to `mem` when an admission needs them: it evicts 16 clean frames that share a slab, or cleans them first. To keep that cheap, frames are handed out slab by slab. `buf_clean_step` walks the groups from a rotating start and gives back each group whose 16 frames are free or clean and unpinned. Every account that the engine opens after start (a database's engine object, name interning, the job table, a prepared statement) goes through `buf_account_open`, which has the cache give back such groups above its floor until the account fits or none is left, since `mem_account_open` never asks a holder. When every such group holds dirty pages, as after a large write, a worker writes them a batch at a time and tries again, until the account fits or the cleaning hand has passed every frame. A host thread (`cn_prepare`, a statement builder) runs that as a worker task, because only workers wait for writes.
- Temp-file pages hold operator state that needs random access (paged containers, 10-operators.md). Like any other page they are evictable, and eviction writes them to the temp file. That is the spill path for paged state.
- The floor and the reserves are in 01-memory.md. Each database file takes its share of the reserves when `buf_file_attach` binds it, through `mem_reserve_db_add`, which fails the attach rather than waits. The share is one slab of `ACC_RES_COMMIT` and two of `ACC_RES_CKPT`, with 8 and 24 of their frames on two free lists of that slot. `buf_discard_file` gives them back. Inside `buf_with_reserve` for that slot and one of those accounts, the calling turn takes from that slot's list when the cache has no frame left, whether or not it holds latches, and only for pages of that database. Every reserve frame is therefore back on its list once the database's frames are dropped. The account lives on the worker only for the call, and the outer one comes back when the call returns, so it never outlives the task that asked for it or follows the task to another worker. Reserve frames are cached, cleaned and evicted like any frame. An evicted one goes back to its own list, never to the cache, and the cache never gives their slabs back to `mem`.

## Failure modes

| Failure | Result |
|---|---|
| Read fails or page fails verification | Error to every waiter; the frame is never returned, and the next fix reads the page again. buf only returns `CN_ERR_CORRUPT_PAGE`: a stale saved reference gets it on a healthy database too (05-tree.md), so the caller that can tell records it with `sm_corruption_seen` (05-tree.md, Corruption); the next checkpoint's root carries it, and the next read-write open starts a background full check (08-log-recovery.md, R11) |
| Write of a dirty database page fails | Engine halts writes (08-log-recovery.md): the completion halts the file with `CN_ERR_IO_HALTED` unless `buf_file_halt` came first, and sets `DIRTY` again before it clears `IO`, so the frame is never dropped while the process lives |
| Write of a temp page fails | Temp data needs no durability. Unless the page changed after its copy was taken, the frame becomes lost: it stays unwritten, its fixes return the write's status, and the file counts it. While the count is above zero, every new page of that file returns the status, so a spill on a full disk stops with `CN_ERR_DISK_FULL`; the file's other pages are still read. The owner reads a lost page from its frame with `buf_fix_lost` and drops it with `buf_pages_detach`, which clears its count. The normal hand skips lost frames; a caller of another file that finds no other frame takes one as a last resort and lists its page id in the file's slot, under the stripe it unlinks under, and the page stays counted. A miss of a listed page fails with the write's status, and read-ahead, which checks again under the stripe it links under, skips it, so the stale page on disk is never read back; the file's other pages still read. Detaching the page clears its entry and its count. With all 64 entries in use, the next evicted lost page fails every miss of the file, and stays counted, until the file is discarded. Other files go on |
| All frames pinned | `CN_ERR_NO_FRAME` to a caller at its pin limit; never a spin |
| A reference outlives its file's binding | `buf_fix_leased` returns `CN_ERR_HANDLE_CLOSED`, also once the slot is bound to another file, and leaves no frame |
| Slab cannot be reclaimed because one frame stays pinned | The admission takes another slab; the pinned frame's slab is skipped |

## Tests

- `b_buf_latch_wait`: 16 tasks (fewer when the machine has fewer hardware threads), 1 writer in 8, on one frame for 10 s; in each mode at most 1% of waits last 100 µs or more and at most 0.1% last 1 ms or more. A run that misses is repeated, at most 3 runs, because another process can load every core for a while. Without bit 29 every run fails, with 17% of exclusive waits at 100 µs or more.
- `u_buf_fix_miss_hit`, `u_buf_verify_each_field` (one test per verification rule, with a recomputed checksum so the later checks are reached), `u_buf_latch` and `m_frame_latch`.
- `u_buf_cow_rule`: after an epoch advance, an in-place write to an old frame traps; a `buf_cow` copy succeeds and the old bytes are unchanged.
- `f_buf_overwrite_reachable`: saves a root, modifies pages, applies every crash and torn-write outcome; the old root still verifies.
- `s_buf_metadata_by_ram`: sparse images with page ids at 1 TiB and 10 TiB; resident metadata equals the small-file case.
- `s_buf_all_pinned`: `N = 1`, every read pauses, a second task needs the same page; no deadlock and the rank checker stays silent.
- `u_buf_temp_extent` reads a contiguous 16-page temp extent in one transfer using the idle cleaning slab. Each frame passes its own checksum and page id checks. A busy cleaner or scattered misses use separate reads.
- `s_buf_prefetch_n1`: `N = 1`; a turn prefetches page `p`, then fixes `p` while its read is still in flight: the worker collects the completion itself and continues. The same with a cleaning batch in flight on the page being fixed for writing. `buf_try_fix_resident` refuses a read-ahead page until a fix compared its type and tree, and a page of the wrong type reaches no caller. Read-ahead pauses at the floor, counting pinned frames and frames being written as not clean.
- `u_buf_clean_no_latch`: the rank checker traps if any latch is held when a write is submitted; a page modified during its write ends `DIRTY` and is written again.
- `u_buf_clean_redirty_race`: a scripted scheduler runs every order of a cleaner copy, a write completion and a writer's exclusive modify on one frame, including the completion arriving between the writer's change and its release; the frame always ends `DIRTY` unless its last change is on disk, and eviction never drops a changed frame. Model M7 has the same three actors on the state word.
- `u_buf_flush_gen_inflight`: a cleaner write of an older image of a frozen page is in flight when `buf_flush_gen` starts, and completes before and after the pass visits the frame; on return the page on disk holds the frozen image.
- `f_buf_write_fail_halts`: a failed database write halts the file, counts a page changed during it once, and stops a `buf_flush_gen` waiting for it from writing more; a failed temp write fails its page's fixes and the file's new pages, not its other pages' misses and read-ahead; the owner reads the lost page through `buf_fix_lost`, and once it detached the page the file's next spill works.
- `f_buf_temp_disk_full`: a spill on a full temp disk stops with `CN_ERR_DISK_FULL`, not `CN_ERR_NO_FRAME`; a database fix and new page holding no other pin still get frames, from lost pages; a miss of a page so evicted fails; once the lost pages are detached the file spills again, and so does the next temp file.
- `f_buf_temp_lost_list`: 66 lost temp pages. With 64 of them evicted, a miss on a listed page fails, an unlisted page still reads, and the file's new pages fail. Detaching a listed page frees its entry and count, and the next evicted page takes the entry. The next one past a full list fails every miss of the file, and detaching the listed pages leaves it counted.
- `f_buf_read_fail`: every failed read, including one a scanner still pins, is read again by the next fix.
- `s_buf_frame_below_pin_limit`: with every resident page dirty and the 16 at the cleaning hand pinned by others, a task that holds no pin gets a frame. Frames that other tasks hold latched do not shrink a batch.
- `u_buf_hit_no_clock`: fixing a resident page in each mode never reads the clock (`os_sim_clock_reads`). The fix waits for a read only while the frame is being read, since the wait times itself with two clock reads.
- `u_buf_shape_mark`: the owner's layout mark stays over unfix and fix of the resident frame, and is clear after the page is read again from disk and on a page made new. The mark (`buf_shape_set`, read by `buf_shape_checked`) is a state bit that buf itself never reads. `buf_part_set` and `buf_part_checked` handle 24 more such bits, cleared with it: bt gives the first 23 to a packed leaf's first 23 blocks and the last to all its later blocks together (05-tree.md).
- `u_store_drain_dirty_pool` (in `unit_store`): 300 commits, each drained before the next, in a pool nothing cleans; once every frame but one is dirty, a point read that misses two pages of one descent still returns.
- `u_buf_reserve_frames`: with every cache frame pinned by others, commit takes its 8 reserve frames and no more, and takes them again once they have been written and evicted. Checkpoint takes its own, and the cache never gets them. No account outlives the `buf_with_reserve` that set it, even one whose body fails early or nests another. A second database takes its own 8 frames, never the first one's, and its discard gives its share back.
- `u_buf_file_halt`: the first `buf_file_halt` wins. The file's new pages, cleaning and `buf_flush_gen` then return its status and write nothing, and `buf_file_stats` reports it.
- `u_buf_file_stats`: with two databases in one pool, each file's dirty and written counts are its own, cleaning moves them, and a slot bound to a new file starts at zero.
- `s_buf_flush_halted_wake`: two tasks over 100 seeds. One flushes while the other halts the file once a write is claimed and waits for that write as the collector. The wait ends.
- `u_buf_file_lease`: over 50 seeds, a reference fixes its page while the file is being discarded, and again after the slot is bound to another file. It gets `CN_ERR_HANDLE_CLOSED`, never the new file's page, and no frame of the slot is left.
- `f_buf_attach_fail`: a second database's attach fails at each of its three slab commits in turn, and when mem has no room for its share. Each time the slot stays free, the reserve slabs and frames go back, and the next attach and its discard work.
- `s_buf_deinit_waits`: `buf_pool_deinit` returns only after a collector has stored the done words of a cleaning write and of a read-ahead whose handlers it ran.
- `s_buf_two_cleaners`: two tasks clean the same dirty pages at the same time over 100 seeds, and every page reaches the disk whole and with its own bytes.
- `s_buf_prefetch_lost_race`: over 200 seeds, a read-ahead of a temp page races the eviction of that page, which was lost after a failed write, for a database caller. The stale image on disk is never linked, and the next fix gets the write's status.
- `u_buf_file_slots`: two writable copies of one database (same `db_id`) open at once write different bytes to the same page id and generation; each reads back its own. Two temp files with overlapping page numbers do the same. Then one copy closes while a cleaner write of it is in flight, its slot is reused by a third file, and no frame or completion of the closed file reaches the new one.
- `u_buf_epoch_per_file`: database A at live epoch `e + 1` holds a durable page of generation `e`; database B is opened and recovered from a root of epoch `e − 1` while A runs: A's next write of the page copies it, a torn cleaner write never touches a page that A's durable roots reach, and `buf_epoch` of each slot is unchanged by the other's opens, checkpoints and closes.
- `u_buf_claim_once`: two cleaners and `buf_flush_gen` race to claim one dirty frame. Exactly one claim succeeds and exactly one write is in flight. A frame with `IO` set is skipped by the cleaner and waited for by `buf_flush_gen`.
- `u_buf_shrink_grow`: admissions take slabs from the cache and return them. No frame is lost, and invariant 1 holds.
- `u_buf_pages_detach`: a pinned frame makes `buf_pages_detach` refuse the run and change nothing, both through id lookups and through a frame scan. An idle run is unlinked, including its dirty frames, and its ids can be created again. `buf_pages_detach_wait` waits out a write and a read-ahead in flight and then unlinks the run. With one worker, a caller that holds a pin of the run traps instead of waiting for itself.
- `u_buf_header`: the pin, shared and exclusive buffer states are in order, and at most 16 pins are allowed.
- `u_buf_account_open_dirty`: a 16 MiB pool whose cache grew into every free slab with dirty pages opens an account of 4 slabs. The cache writes its pages and gives 4 groups back, and every page reads back.
- `u_buf_temp_dirty_clean` and `u_buf_db_dirty_clean` fill a 16 MiB pool with dirty temp or database pages, then read a set a quarter of the size of the cache 8 times without a checkpoint. The last pass misses on fewer than 1 read in 10.

## Lessons applied

5 (never write a reachable page), 13 (metadata sized by RAM), 21 (release stream buffers early), 32 (no lock held across I/O).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X11 replacement policy on the page traces kept by X6, X7a, X8 and X9 | Replace CLOCK only if another policy reads at least 5% fewer bytes on several workloads, counting its history memory | Plain CLOCK |
| X11 inner-page weight (a 2-bit `REF` count of 3 for `INNER` and `SM_INDEX`) | Add the weight if 2-hop p99 at 32 MiB improves by more than the noise band (35%) or reads per hop drop | No weight |
| X11 scan rings (one slab of private frames per sequential scan) | Add rings if a full scan beside a hop workload cuts that workload's p99 by more than the noise band | No rings |
| X12 page-table stripes and latch | Change only if a lock takes more than 2% of active time at 16 threads. Optimistic reads only with an atomics-correct proof and a 10% gain | 64 stripes, shared latches |
| X6 page size | See 04-format.md. 4,096 is the only size | 4,096 |
