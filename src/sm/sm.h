/* Layer 6: the space map, a copy-on-write bitmap of the pages of the database file. Engine workers. */
#ifndef CN_SM_H
#define CN_SM_H

#include "base.h"
#include "buf.h"
#include "fmt.h"
#include "sch.h"

enum : uint32_t {
    SM_PENDING_MAX = 80,
    /* An edit flushes its frees before a tree operation once more than this many are pending. */
    SM_PENDING_FLUSH_AT = 8,
    /* The most pages that one sm_reserve_pages may ask for: a few operations and flushes of at most 82 pages each. */
    SM_RESERVE_MAX = 1024,
    /* The part of the maintenance reserve that only release, reclaim and retirement may use. */
    SM_RELEASE_FLOOR = 64,
    SM_SLOTS_MAX = 1024,
};

/* Who reserves: ordinary writes stop above the maintenance reserve, maintenance stops above its last 64 pages, and
 * release, reclaim and retirement may use all of it. */
enum sm_class : uint8_t { SM_ORDINARY, SM_MAINTENANCE, SM_RELEASE };

/* One reservation or claim of an open edit in a leaf; kind 0 is a free slot. */
struct sm_slot {
    uint64_t leaf;
    uint64_t first;
    uint32_t pages;
    uint8_t kind;
};

/* Plain data in one MEM_ACC_FIXED slab. The fields belong to sm, and callers read them only where stated. */
struct sm {
    mem_runtime *runtime;
    buf_pool *pool;        /* read by bt */
    struct sch *sch;       /* read by bt */
    struct sch_gate *gate; /* read by bt */
    os_file *file;
    struct tmp_space *temp;
    cn_status (*resize_temp)(struct tmp_space *, os_file *, uint64_t);
    uint8_t slot; /* the pool slot of the database file; read by bt */
    /* One space-map copy, growth or hint change at a time: every SM_INDEX write and every leaf copy happens under it.
     */
    _Atomic uint32_t shape_latch;
    _Atomic uint64_t release_gen;
    _Atomic uint64_t frees_held; /* pending frees over all open edits, see sm_frees_held */
    os_mutex mutex;              /* rank 7, taken last: every field below */
    fmt_pref root;
    uint8_t height;
    uint64_t first_page; /* pages below it are the root slots and the log run */
    uint64_t file_pages;
    uint64_t max_pages;
    uint64_t free_pages; /* clear bits below file_pages */
    uint64_t reserved;   /* reservations and claims not yet used */
    uint64_t maint_reserve;
    uint64_t cursor;                  /* next-fit leaf */
    _Atomic uint64_t corruption_page; /* written under the mutex, read without it by sm_corruption_page */
    uint64_t corruption_records;
    struct sm_slot slots[SM_SLOTS_MAX];
};

/* One per open edit, in the task state of the caller, zeroed before first use: the reservation, the pins of at most two
 * SM_LEAF pages (the allocation leaf and the leaf that a clear or claim targets), and the pending frees. A refused
 * growth names its limit or target size in error. changed is set by the first page change of the edit, of any kind. */
struct sm_edit {
    struct base_error error;
    buf_frame *alloc_leaf;
    buf_frame *target_leaf;
    uint64_t alloc_index;
    uint64_t target_index;
    uint64_t claim_first;
    uint32_t claim_pages;
    uint32_t reserved;
    uint32_t slot;        /* reservation slot + 1 */
    uint32_t target_slot; /* target or claim slot + 1 */
    uint32_t n_pending;
    uint8_t cls;
    bool changed;
    struct sm *map; /* set by sm_reserve_pages: the map whose frees_held counts this edit's pending frees */
    struct fmt_freed_row pending[SM_PENDING_MAX];
};

/* The pages max_file_bytes (0 for none) lets the file reach, the limit growth stops at. */
uint64_t sm_max_pages(uint64_t max_file_bytes);
/* Host or worker thread; reads no page and takes the root's corruption_page as its record. A root whose sm_root is
 * page 0 is a new database: the first reservation lays out the map. max_file_bytes 0 means no limit. CN_ERR_NO_GRANT or
 * the slab errors of mem_slab_get. */
[[nodiscard]] cn_status sm_open(mem_runtime *runtime, buf_pool *pool, struct sch *sch, struct sch_gate *gate,
                                uint8_t slot, os_file *file, const struct fmt_root *root, uint64_t max_file_bytes,
                                struct sm **out);
/* After the last edit ended; never fails. */
void sm_close(struct sm *map);
/* C3, under the exclusive freeze gate: sm_root, sm_height, sm_free_pages, file_pages, maint_reserve_pages and the
 * corruption record. */
void sm_capture(struct sm *map, struct fmt_root *root);
/* The caller has judged a verification failure to be real; the first page recorded stays. Never fails. */
void sm_corruption_seen(struct sm *map, uint64_t page);
/* A counter of the records, which a full check takes at its start. */
uint64_t sm_corruption_mark(struct sm *map);
/* A clean full check that took mark at its start: clears the record only if none came since. */
void sm_corruption_clear(struct sm *map, uint64_t mark);
/* Any thread, no lock: the live record, which is the first corrupt page since the open or since the last clean full
 * check; 0 when there is none, UINT64_MAX for page 0. */
uint64_t sm_corruption_page(const struct sm *map);
/* Acquire. It is advanced (release) before any release or reclaim detaches a run. */
uint64_t sm_release_gen(const struct sm *map);
void sm_release_gen_advance(struct sm *map);

/* Inside the edit, before its first change, holding nothing, and once per edit. It may read and copy space-map pages
 * and grow the file. CN_ERR_DISK_FULL, the status of os_file_resize, or a read error, with nothing reserved and no bit
 * set. */
[[nodiscard]] cn_status sm_reserve_pages(struct sm *map, struct sm_edit *edit, uint32_t n, enum sm_class cls);
/* End of the edit, on every path: returns the unused part, drops a claim, and unpins. Never fails. */
void sm_unreserve_pages(struct sm *map, struct sm_edit *edit);
/* One page of the reservation, close to near_hint. Latches only the pinned allocation leaf, and never waits or
 * fails. */
uint64_t sm_alloc(struct sm *map, struct sm_edit *edit, uint64_t near_hint);
/* For a page that this edit allocated and never linked: its bit is cleared at once, and it goes back to the
 * reservation. */
void sm_unalloc(struct sm *map, struct sm_edit *edit, uint64_t page);
/* Pending, split at SM_LEAF boundaries and merged with the previous run inside one leaf. Touches no page. write_gen is
 * the oldest generation of the pages of the run. Traps past SM_PENDING_MAX. */
void sm_free(struct sm_edit *edit, uint64_t first_page, uint64_t n_pages, uint64_t write_gen);
/* One pending free that names every page of a large value. */
void sm_free_lob(struct sm_edit *edit, const struct fmt_lob *lob);
uint32_t sm_pending_count(const struct sm_edit *edit);
/* Moves up to max pending frees to the caller, oldest first. */
uint32_t sm_pending_take(struct sm_edit *edit, struct fmt_freed_row *out, uint32_t max);
/* Pending frees held by open edits of the map: zero when no edit holds one. Any thread. */
uint64_t sm_frees_held(const struct sm *map);
/* After the reservation, holding nothing: the SM_LEAF of page, copied into this epoch if needed and pinned as the
 * target of the edit in place of an earlier one, with the hints above it raised to the most that a clear can give.
 * Errors as buf_fix. */
[[nodiscard]] cn_status sm_pin_leaf(struct sm *map, struct sm_edit *edit, uint64_t page);
/* After the reservation, holding nothing: n_pages contiguous free pages are claimed in RAM, with no bit set, and other
 * allocators skip them. Pins their leaf as sm_pin_leaf does. CN_ERR_DISK_FULL as for sm_reserve_pages. */
[[nodiscard]] cn_status sm_claim_run(struct sm *map, struct sm_edit *edit, uint32_t n_pages, uint64_t *first_page);
/* Sets the claimed bits in the pinned leaf, which it latches. */
void sm_claim_commit(struct sm *map, struct sm_edit *edit);
/* Safe without a claim. */
void sm_claim_drop(struct sm *map, struct sm_edit *edit);
/* Release and reclaim: clears the bits of a run that lies in the pinned target leaf, which it latches. */
void sm_clear_run(struct sm *map, struct sm_edit *edit, uint64_t first_page, uint64_t n_pages);
/* The pages that ordinary writes can allocate now: the free pages less the reservations and the maintenance reserve. */
uint64_t sm_free_pages(struct sm *map);
/* The file's size in pages, growths included. */
uint64_t sm_file_pages(struct sm *map);
/* The pool slot of the database file, fixed at open. */
uint8_t sm_slot(const struct sm *map);

/* The walks of the map by the page check (sm_check.c), each from a zeroed cursor of its own. */
struct sm_check_node {
    fmt_pref pref;
    uint64_t first_leaf;
    uint32_t depth, next, n;
    bool entered, visited;
};
struct sm_check_cursor {
    struct sm_check_node stack[FMT_SM_HEIGHT_MAX + 1];
    fmt_pref leaf;
    uint64_t leaf_base, run_first, run_n, corrupt_page;
    uint32_t depth, pos;
    bool started, leaf_open, run_open;
};
/* Visits each page of the map, index and leaf, before it is read, with tree_id 0. CN_WAIT ends the call before the
 * visit of the page. */
typedef cn_status sm_check_visit_fn(void *ctx, uint64_t page, uint32_t tree_id);
/* One leaf of the map per call, with its pages visited on the way; done once the last leaf of the map was given. A
 * corrupt page is named in corrupt_page and its subtree is left out: the call returns CN_ERR_CORRUPT_PAGE, and the next
 * call goes on. */
[[nodiscard]] cn_status sm_check_pages(struct sm *map, struct sm_check_cursor *c, sm_check_visit_fn *visit, void *ctx,
                                       bool *done);
/* The next maximal run of allocated pages, in page order (*found), from the bits of each leaf. The pages below
 * first_page are allocated too. A leaf that cannot be read ends the run before it, as in sm_check_pages. */
[[nodiscard]] cn_status sm_check_runs(struct sm *map, struct sm_check_cursor *c, uint64_t *first, uint64_t *n,
                                      bool *found);

#endif
