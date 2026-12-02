/* Layer 4: frames, page table, CLOCK, cleaning, epochs and the copy-on-write rule. Engine workers only. */
#ifndef CN_BUF_H
#define CN_BUF_H

#include "base.h"
#include "fmt.h"
#include "mem.h"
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

/* `file` everywhere is the os_file pool slot (0-63) of an open database or temp file. */
[[nodiscard]] cn_status buf_pool_init(mem_runtime *runtime, const struct buf_config *config, buf_pool **out);
void buf_pool_deinit(buf_pool *pool);

/* Pin and latch; a miss waits serving I/O, so the caller holds no latch. Errors: CN_ERR_IO, CN_ERR_CORRUPT_PAGE,
 * CN_ERR_NO_FRAME, CN_ERR_IO_HALTED. */
[[nodiscard]] cn_status buf_fix(buf_pool *pool, uint8_t file, fmt_pref expect, uint8_t expect_type,
                                uint32_t expect_tree, enum buf_mode mode, buf_frame **out);
/* Never waits: false when the page is missing or still being read. */
bool buf_try_fix_resident(buf_pool *pool, uint8_t file, fmt_pref expect, enum buf_mode mode, buf_frame **out);
void buf_unfix(buf_pool *pool, buf_frame *frame);
/* Latches a frame fixed with BUF_PIN, ranked like any latch. */
void buf_latch(buf_pool *pool, buf_frame *frame, enum buf_mode mode);
/* Page size bytes, valid while fixed. */
uint8_t *buf_data(buf_frame *frame);

/* Zeroed frame in the file's epoch, exclusive, dirty, header prefilled. */
[[nodiscard]] cn_status buf_new(buf_pool *pool, uint8_t file, uint64_t page_id, uint8_t type, uint32_t tree,
                                buf_frame **out);
/* Copy of old under new_page_id, exclusive, dirty; old stays fixed and unchanged, the caller frees its id in sm. */
[[nodiscard]] cn_status buf_cow(buf_pool *pool, buf_frame *old, uint64_t new_page_id, buf_frame **out);
/* write_gen is below the epoch of the frame's file slot. */
bool buf_needs_cow(buf_pool *pool, buf_frame *frame);
/* Caller holds the exclusive latch. */
void buf_mark_dirty(buf_pool *pool, buf_frame *frame);

/* prefs sorted by page id, n at most BUF_PREFETCH_MAX; takes no latch. */
void buf_prefetch(buf_pool *pool, uint8_t file, const fmt_pref *prefs, uint32_t n);

uint64_t buf_epoch(buf_pool *pool, uint8_t file);
/* Only while that database's open sets its epoch from the root. */
void buf_epoch_set(buf_pool *pool, uint8_t file, uint64_t epoch);
/* Caller holds that database's freeze gate exclusively. */
void buf_epoch_advance(buf_pool *pool, uint8_t file);
/* Returns when every frame of the file with write_gen <= max_gen is clean. */
[[nodiscard]] cn_status buf_flush_gen(buf_pool *pool, uint8_t file, uint64_t max_gen);
/* One bounded cleaning batch. */
[[nodiscard]] cn_status buf_clean_step(buf_pool *pool, uint32_t max_pages);
/* False, changing nothing, if a frame of the run is pinned, being read or written; else unlinks every frame of it. */
bool buf_pages_detach(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n);
/* Before the slot's os_file_close: waits for its I/O and drops its frames. */
void buf_discard_file(buf_pool *pool, uint8_t file);
void buf_stats_read(buf_pool *pool, struct buf_stats *out);

#endif
