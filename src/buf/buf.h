/* Layer 4: frames, page table, CLOCK, cleaning, epochs and the copy-on-write rule. Engine workers only. */
#ifndef CN_BUF_H
#define CN_BUF_H

#include "base.h"
#include "fmt.h"
#include "mem.h"
#include "os.h"
#include "sch.h"

enum : uint32_t { BUF_PIN_MAX = 12, BUF_PREFETCH_MAX = 64 };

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

/* Host thread. Tables come from MEM_ACC_FIXED, frames from MEM_ACC_CACHE, stable copies from MEM_ACC_RES_CLEAN, and
 * the frames set aside for commit and checkpoint from one slab of MEM_ACC_RES_COMMIT and two of MEM_ACC_RES_CKPT.
 * CN_ERR_ARGUMENT for a page size other than FMT_PAGE_SIZE or a worker count outside 1 to 256. */
[[nodiscard]] cn_status buf_pool_init(mem_runtime *runtime, const struct buf_config *config, buf_pool **out);
/* Host thread, after every file was discarded. */
void buf_pool_deinit(buf_pool *pool);

/* `file` everywhere is the slot (0-63) this call binds an open database or temp file to, until buf_discard_file.
 * db_seed is the low 32 bits of the database's db_id; temp pages check only their checksum and page id. CN_ERR_BUSY
 * when every slot is bound. */
[[nodiscard]] cn_status buf_file_attach(buf_pool *pool, os_file *file, bool temp, uint32_t db_seed, uint8_t *out);

/* Pin and latch; a miss waits serving I/O, so the caller holds no latch. Errors: CN_ERR_IO and the other read
 * errors of os_io, CN_ERR_CORRUPT_PAGE, CN_ERR_NO_FRAME, CN_ERR_IO_HALTED, and on a temp file the status of a failed
 * write for the page it lost, or for any miss once one of its lost pages was evicted. */
[[nodiscard]] cn_status buf_fix(buf_pool *pool, uint8_t file, fmt_pref expect, uint8_t expect_type,
                                uint32_t expect_tree, enum buf_mode mode, buf_frame **out);
/* Never waits: false when the page is missing, still being read, or read ahead and not yet checked by a buf_fix. */
bool buf_try_fix_resident(buf_pool *pool, uint8_t file, fmt_pref expect, enum buf_mode mode, buf_frame **out);
/* Pins the frame of a temp page that a failed write lost, so its owner reads the bytes before it drops the page; false
 * when the page has no such frame. Unfix with BUF_PIN. */
bool buf_fix_lost(buf_pool *pool, uint8_t file, uint64_t page_id, buf_frame **out);
/* mode is what the caller holds now: the mode it fixed with, or the one buf_latch added. */
void buf_unfix(buf_pool *pool, buf_frame *frame, enum buf_mode mode);
/* Latches a frame fixed with BUF_PIN, ranked like any latch. */
void buf_latch(buf_pool *pool, buf_frame *frame, enum buf_mode mode);
/* Page size bytes, valid while fixed. */
uint8_t *buf_data(buf_frame *frame);

/* Zeroed frame in the file's epoch, exclusive, dirty, header prefilled. The caller may hold latches: then a frame
 * that cleaning or a read in flight would free gives CN_ERR_NO_FRAME. Errors as buf_fix, or for a temp file whose
 * pages a failed write lost, that write's status until the file's owner dropped them. */
[[nodiscard]] cn_status buf_new(buf_pool *pool, uint8_t file, uint64_t page_id, uint8_t type, uint32_t tree,
                                buf_frame **out);
/* Copy of old under new_page_id, exclusive, dirty; old stays fixed and unchanged, the caller frees its id in sm. */
[[nodiscard]] cn_status buf_cow(buf_pool *pool, buf_frame *old, uint64_t new_page_id, buf_frame **out);
/* Runs body(arg) in the calling turn, whose buf_fix, buf_new and buf_cow inside it take one of the 8 frames set aside
 * for MEM_ACC_RES_COMMIT or the 24 for MEM_ACC_RES_CKPT when the cache has none. Returns body's status. */
[[nodiscard]] cn_status buf_with_reserve(buf_pool *pool, mem_account account, cn_status (*body)(void *arg), void *arg);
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
 * CN_ERR_IO_HALTED once a write of the file failed. */
[[nodiscard]] cn_status buf_flush_gen(buf_pool *pool, uint8_t file, uint64_t max_gen);
/* One bounded cleaning batch, after the previous batch completed; holding no latch. Also gives back the cache slabs
 * mem asked for. */
[[nodiscard]] cn_status buf_clean_step(buf_pool *pool, uint32_t max_pages);
/* False if a frame of the run is pinned, being read or written; else unlinks every frame of it. A frame that a
 * cleaner pins while the call runs may leave the run partly unlinked, and false. */
bool buf_pages_detach(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n);
/* Holding no latch: buf_pages_detach that waits for the reads, writes and pins holding the run. */
void buf_pages_detach_wait(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n);
/* Before the slot's os_file_close, with no frame of it fixed: waits for its I/O, drops its frames, frees the slot. */
void buf_discard_file(buf_pool *pool, uint8_t file);
void buf_stats_read(buf_pool *pool, struct buf_stats *out);

#endif
