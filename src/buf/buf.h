/* Layer 4: frames, page table, CLOCK, cleaning, epochs and the copy-on-write rule. Engine workers only. */
#ifndef CN_BUF_H
#define CN_BUF_H

#include "base.h"
#include "fmt.h"
#include "mem.h"
#include "os.h"
#include "sch.h"

enum : uint32_t { BUF_PIN_MAX = 16, BUF_PREFETCH_MAX = 64, BUF_BLOCK_MARKS = 24 };

/* BUF_PIN: residency pin, no latch. */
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
/* Host thread, after every file was discarded. Waits for the completions still running for the pool's own requests. */
void buf_pool_deinit(buf_pool *pool);

/* `file` everywhere is the slot (0-63) this call binds an open database or temp file to, until buf_discard_file.
 * db_seed is the low 32 bits of the database's db_id, while temp pages check only their checksum and page id. A
 * database takes its share of the reserves (mem_reserve_db_add) and sets aside its frames for commit and checkpoint,
 * from one slab of MEM_ACC_RES_COMMIT and two of MEM_ACC_RES_CKPT. CN_ERR_BUSY when every slot is bound. For a
 * database, also the errors of mem_reserve_db_add and mem_slab_get, and CN_ERR_LIMIT_TOO_SMALL when the frame table is
 * full. */
[[nodiscard]] cn_status buf_file_attach(buf_pool *pool, os_file *file, bool temp, uint32_t db_seed, uint8_t *out);
/* Gives a database's slot the identity of its file, until buf_discard_file. */
void buf_file_identify(buf_pool *pool, uint8_t file, const os_file_id *id);
/* Whether id is the file of a database open in this process. */
bool buf_file_is_database(buf_pool *pool, const os_file_id *id);
/* The binding's lease, which a reference to a page of it keeps. A discard advances it. */
uint32_t buf_file_lease(buf_pool *pool, uint8_t file);
/* Stops the file's writes with status, which its new pages, cleaning and buf_flush_gen return from then on, until
 * buf_discard_file. The first halt wins, and a later one changes nothing. */
void buf_file_halt(buf_pool *pool, uint8_t file, cn_status status);

/* Pins and latches. A miss waits serving I/O, so the caller holds no latch. Errors: CN_ERR_IO and the other read errors
 * of os_io, CN_ERR_CORRUPT_PAGE, CN_ERR_NO_FRAME, CN_ERR_IO_HALTED. On a temp file, also the status of a failed write
 * for the page it lost, even once its frame was evicted. Once more than 64 of its lost pages were evicted at once, any
 * miss of the file gets that status until the file is discarded. buf only returns CN_ERR_CORRUPT_PAGE: a stale
 * reference gets it on a healthy database, so the caller judges whether it is corruption. */
[[nodiscard]] cn_status buf_fix(buf_pool *pool, uint8_t file, fmt_pref expect, uint8_t expect_type,
                                uint32_t expect_tree, enum buf_mode mode, buf_frame **out);
/* buf_fix through a reference that may outlive its file's binding. CN_ERR_HANDLE_CLOSED once the slot's lease is no
 * longer lease, also when the slot was discarded or bound again. */
[[nodiscard]] cn_status buf_fix_leased(buf_pool *pool, uint8_t file, uint32_t lease, fmt_pref expect,
                                       uint8_t expect_type, uint32_t expect_tree, enum buf_mode mode, buf_frame **out);
/* Never waits. False when the page is missing, still being read, or read ahead and not yet checked by a buf_fix. */
bool buf_try_fix_resident(buf_pool *pool, uint8_t file, fmt_pref expect, enum buf_mode mode, buf_frame **out);
/* Pins the frame of a temp page that a failed write lost, so its owner reads the bytes before it drops the page. False
 * when the page has no such frame. Unfix with BUF_PIN. */
bool buf_fix_lost(buf_pool *pool, uint8_t file, uint64_t page_id, buf_frame **out);
/* mode is what the caller holds now: the mode it fixed with, or the one buf_latch added. */
void buf_unfix(buf_pool *pool, buf_frame *frame, enum buf_mode mode);
/* The number of pins the calling worker holds. A task ends its turn holding none. */
uint32_t buf_pins_held(buf_pool *pool);
/* Latches a frame fixed with BUF_PIN. The latch is ranked like any other. */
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

/* A zeroed frame in the file's epoch, exclusive, dirty, with its header prefilled. The caller may hold latches, in
 * which case a frame that cleaning or a read in flight would free gives CN_ERR_NO_FRAME. Other errors are those of
 * buf_fix. For a temp file whose pages a failed write lost, that write's status is returned until the file's owner has
 * dropped them, or until the file is discarded once more than 64 of them were evicted. */
[[nodiscard]] cn_status buf_new(buf_pool *pool, uint8_t file, uint64_t page_id, uint8_t type, uint32_t tree,
                                buf_frame **out);
/* A copy of old under new_page_id, exclusive and dirty. old stays fixed and unchanged, and the caller frees its id in
 * sm. */
[[nodiscard]] cn_status buf_cow(buf_pool *pool, buf_frame *old, uint64_t new_page_id, buf_frame **out);
/* Runs body(arg) in the calling turn, whose buf_fix, buf_new and buf_cow of the database file inside it take one of
 * its 8 frames set aside for MEM_ACC_RES_COMMIT or its 24 for MEM_ACC_RES_CKPT when the cache has none. Returns
 * body's status. */
[[nodiscard]] cn_status buf_with_reserve(buf_pool *pool, uint8_t file, mem_account account,
                                         cn_status (*body)(void *arg), void *arg);
/* write_gen is below the epoch of the frame's file slot. */
bool buf_needs_cow(buf_pool *pool, buf_frame *frame);
/* The caller holds the exclusive latch. Traps when the frame needs a copy. */
void buf_mark_dirty(buf_pool *pool, buf_frame *frame);

/* prefs are sorted by page id, and n is at most BUF_PREFETCH_MAX. The caller holds no latch. */
void buf_prefetch(buf_pool *pool, uint8_t file, const fmt_pref *prefs, uint32_t n);

uint64_t buf_epoch(buf_pool *pool, uint8_t file);
/* Only while that database's open sets its epoch from the root. */
void buf_epoch_set(buf_pool *pool, uint8_t file, uint64_t epoch);
/* Caller holds that database's freeze gate exclusively. */
void buf_epoch_advance(buf_pool *pool, uint8_t file);
/* Database files only, with max_gen below the epoch. Returns when every frame of the file with write_gen <= max_gen is
 * clean. Returns the halt's status once the file has halted, and CN_ERR_IO_HALTED when a write of it failed. */
[[nodiscard]] cn_status buf_flush_gen(buf_pool *pool, uint8_t file, uint64_t max_gen);
/* One bounded cleaning batch, after the previous batch completed; holding no latch. Also gives back the cache slabs
 * mem asked for. */
void buf_clean_step(buf_pool *pool, uint32_t max_pages);
/* mem_account_open for a holder that never waits; holding no latch or pin. When too few slabs are free, the cache
 * first gives back unpinned clean frames above its floor, and on a worker thread it writes its dirty pages first, so
 * the slabs it grew into never refuse the account. A host thread that gets CN_ERR_MEMORY_LIMIT calls again from a
 * worker task. */
[[nodiscard]] cn_status buf_account_open(buf_pool *pool, uint32_t min_slabs, uint32_t want_slabs, mem_account *out);
/* False if a frame of the run is pinned, being read or being written. Otherwise unlinks every frame of it. A frame that
 * a cleaner pins while the call runs may leave the run partly unlinked, and the result is false. */
bool buf_pages_detach(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n);
/* Holding no latch and no pin of the run: buf_pages_detach that waits for the run's reads and writes and for the pins
 * of tasks on other workers. With one worker a pin alone can only be the caller's, so it traps. */
void buf_pages_detach_wait(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n);
/* Called before the slot's os_file_close, with no frame of the file fixed. Advances its lease, waits for its I/O, drops
 * its frames, gives back a database's reserves and frees the slot. */
void buf_discard_file(buf_pool *pool, uint8_t file);
void buf_stats_read(buf_pool *pool, struct buf_stats *out);
void buf_file_stats(buf_pool *pool, uint8_t file, struct buf_file_stats *out);

#endif
