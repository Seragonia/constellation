/* Helpers for the sm tests, on the real OS and on os_sim: a space map over the buf test pool, edits run whole, a
 * release done by hand, and a walk that checks the map against a model of the pages that the test owns. */
#ifndef CN_SM_TEST_H
#define CN_SM_TEST_H

#include "buf_test.h"
#include "sm.h"

enum : uint32_t { SM_TEST_PAGES_MAX = 1u << 23, SM_TEST_RUNS_MAX = 1u << 16 };

struct sm_test {
    struct buf_test base;
    struct buf_test_file file;
    struct sch_gate gate;
    struct fmt_root root;
    struct sm *sm;
    struct sm_edit edit;
    atomic_flag model; /* held over the model, when tasks share it */
    /* the model: pages the test allocated, and freed runs not yet released */
    uint8_t owned[SM_TEST_PAGES_MAX / 8];
    uint32_t n_runs;
    struct fmt_freed_row runs[SM_TEST_RUNS_MAX];
    uint64_t freed_epoch[SM_TEST_RUNS_MAX];
    /* filled by sm_test_walk */
    uint8_t map_pages[SM_TEST_PAGES_MAX / 8];
    uint64_t walk_free;
    uint64_t walk_pages;
};

static inline void sm_test_lock(struct sm_test *test)
{
    while (atomic_flag_test_and_set_explicit(&test->model, memory_order_acquire)) cn_test_yield();
}

static inline void sm_test_unlock(struct sm_test *test)
{
    atomic_flag_clear_explicit(&test->model, memory_order_release);
}

static inline bool sm_test_bit(const uint8_t *bits, uint64_t page)
{
    return page < SM_TEST_PAGES_MAX && (bits[page / 8] >> (page % 8) & 1) != 0;
}

static inline void sm_test_put(uint8_t *bits, uint64_t page, bool set)
{
    CN_ASSERT(page < SM_TEST_PAGES_MAX);
    bits[page / 8] = (uint8_t)(set ? bits[page / 8] | 1u << (page % 8) : bits[page / 8] & ~(1u << (page % 8)));
}

/* A new file and a new database root at epoch 1. */
static inline cn_status sm_test_start(struct sm_test *test, uint32_t n_workers, uint64_t max_file_bytes)
{
    memset(test, 0, sizeof *test);
    atomic_flag_clear(&test->model);
    setvbuf(stdout, nullptr, _IONBF, 0);
    CN_TRY(buf_test_start(&test->base, n_workers, 64ull << 20));
    if (!buf_test_file_open(&test->base, &test->file, "sm", false, BUF_TEST_SEED)) return CN_ERR_IO;
    buf_epoch_set(test->base.pool, test->file.slot, 1);
    return sm_open(test->base.runtime, test->base.pool, test->base.sch, &test->gate, test->file.slot, test->file.file,
                   &test->root, max_file_bytes, &test->sm);
}

static void sm_test_discard_body(void *arg, uint32_t, int *)
{
    struct sm_test *test = arg;
    buf_discard_file(test->base.pool, test->file.slot);
}

static inline void sm_test_stop(struct sm_test *test)
{
    if (test->sm != nullptr) sm_close(test->sm);
    if (test->file.file != nullptr) (void)buf_test_run(&test->base, 1, sm_test_discard_body, test);
    buf_test_file_close(&test->file);
    buf_test_stop(&test->base);
}

/* The pages that an edit reserves beside its own: the copies of the allocation path and of a target path. */
static inline uint32_t sm_test_extra(const struct sm_test *test)
{
    return 2u * (test->sm->height + 1u);
}

/* Moves the pending frees of the edit into the model, freed in the current epoch. */
static inline void sm_test_take_frees(struct sm_test *test, struct sm_edit *edit)
{
    struct fmt_freed_row row;
    uint64_t epoch = buf_epoch(test->base.pool, test->file.slot);
    sm_test_lock(test);
    while (sm_pending_take(edit, &row, 1) == 1) {
        CN_ASSERT(test->n_runs < SM_TEST_RUNS_MAX);
        test->freed_epoch[test->n_runs] = epoch;
        test->runs[test->n_runs++] = row;
    }
    sm_test_unlock(test);
}

/* Worker: one edit that allocates n pages near hint into the model. */
static inline cn_status sm_test_alloc_in(struct sm_test *test, struct sm_edit *edit, uint32_t n, enum sm_class cls,
                                         uint64_t hint, uint64_t *pages)
{
    memset(edit, 0, sizeof *edit);
    cn_status status = sm_reserve_pages(test->sm, edit, n + sm_test_extra(test), cls);
    for (uint32_t i = 0; status == CN_OK && i < n; i++) {
        uint64_t page = sm_alloc(test->sm, edit, hint);
        sm_test_lock(test);
        CN_ASSERT(!sm_test_bit(test->owned, page));
        sm_test_put(test->owned, page, true);
        sm_test_unlock(test);
        if (pages != nullptr) pages[i] = page;
    }
    sm_test_take_frees(test, edit);
    sm_unreserve_pages(test->sm, edit);
    return status;
}

static inline cn_status sm_test_alloc(struct sm_test *test, uint32_t n, enum sm_class cls, uint64_t hint,
                                      uint64_t *pages)
{
    return sm_test_alloc_in(test, &test->edit, n, cls, hint, pages);
}

/* Frees n owned pages from first, pending in a fresh edit that reserves nothing. */
static inline void sm_test_free_in(struct sm_test *test, struct sm_edit *edit, uint64_t first, uint64_t n)
{
    sm_test_lock(test);
    for (uint64_t page = first; page < first + n; page++) {
        CN_ASSERT(sm_test_bit(test->owned, page));
        sm_test_put(test->owned, page, false);
    }
    sm_test_unlock(test);
    memset(edit, 0, sizeof *edit);
    edit->map = test->sm;
    sm_free(edit, first, n, buf_epoch(test->base.pool, test->file.slot));
    sm_test_take_frees(test, edit);
}

static inline void sm_test_free(struct sm_test *test, uint64_t page)
{
    sm_test_free_in(test, &test->edit, page, 1);
}

/* Worker: releases a run as the release step does, without its KS_FREED row: detach, pin the leaf, clear. */
static inline cn_status sm_test_release_run(struct sm_test *test, struct sm_edit *edit, struct fmt_freed_row run)
{
    if (!buf_pages_detach(test->base.pool, test->file.slot, run.start_page, run.n_pages)) return CN_WAIT;
    memset(edit, 0, sizeof *edit);
    CN_TRY(sm_reserve_pages(test->sm, edit, sm_test_extra(test), SM_RELEASE));
    sm_release_gen_advance(test->sm);
    cn_status status = sm_pin_leaf(test->sm, edit, run.start_page);
    if (status == CN_OK) sm_clear_run(test->sm, edit, run.start_page, run.n_pages);
    sm_test_take_frees(test, edit);
    sm_unreserve_pages(test->sm, edit);
    return status;
}

static inline cn_status sm_test_release(struct sm_test *test, uint32_t idx)
{
    struct fmt_freed_row run = test->runs[idx];
    test->runs[idx] = test->runs[--test->n_runs];
    test->freed_epoch[idx] = test->freed_epoch[test->n_runs];
    cn_status status = sm_test_release_run(test, &test->edit, run);
    if (status != CN_OK) {
        test->freed_epoch[test->n_runs] = 0;
        test->runs[test->n_runs++] = run;
    }
    return status;
}

/* A simulated root publication: the epoch advances. */
static inline void sm_test_publish(struct sm_test *test)
{
    buf_epoch_advance(test->base.pool, test->file.slot);
}

/* Worker: releases every run freed two publications ago or earlier, as both root slots allow. */
static inline cn_status sm_test_release_old(struct sm_test *test)
{
    uint64_t epoch = buf_epoch(test->base.pool, test->file.slot);
    for (uint32_t i = test->n_runs; i-- > 0;) {
        if (test->freed_epoch[i] + 2 > epoch) continue;
        cn_status status = sm_test_release(test, i);
        if (status != CN_OK && status != CN_WAIT) return status;
    }
    return CN_OK;
}

static inline uint32_t sm_test_u32(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8 | (uint32_t)ptr[2] << 16 | (uint32_t)ptr[3] << 24;
}

/* Walks one map page: records it, checks each hint against what lies below, and returns the most free pages of a leaf
 * under it. False if any rule is broken. */
static inline bool sm_test_walk_page(struct sm_test *test, fmt_pref pref, uint32_t depth, uint32_t height,
                                     uint32_t *most)
{
    bool leaf = depth + 1 == height;
    buf_frame *frame = nullptr;
    if (buf_fix(test->base.pool, test->file.slot, pref, leaf ? FMT_PAGE_SM_LEAF : FMT_PAGE_SM_INDEX, 0, BUF_SHARED,
                &frame) != CN_OK)
        return false;
    sm_test_put(test->map_pages, pref.page_id, true);
    test->walk_pages++;
    // A copy, so that no latch is held while a child is read.
    static uint8_t copies[FMT_SM_HEIGHT_MAX][FMT_PAGE_SIZE];
    uint8_t *data = copies[depth];
    memcpy(data, buf_data(frame), FMT_PAGE_SIZE);
    buf_unfix(test->base.pool, frame, BUF_SHARED);
    bool ok = true;
    if (leaf) {
        *most = sm_test_u32(data + FMT_PAGE_HDR_BYTES);
    } else {
        uint32_t n = (uint32_t)data[28] | (uint32_t)data[29] << 8;
        *most = 0;
        for (uint32_t i = 0; i < n && ok; i++) {
            struct fmt_sm_index_entry entry;
            base_cursor cur = {data + FMT_PAGE_HDR_BYTES + (size_t)i * FMT_SM_INDEX_ENTRY_BYTES, data + FMT_PAGE_SIZE};
            ok = fmt_sm_index_entry_decode(&cur, &entry);
            uint32_t below = 0;
            ok = ok && sm_test_walk_page(test, entry.child, depth + 1, height, &below);
            ok = ok && entry.free_hint >= below;
            *most = below > *most ? below : *most;
        }
    }
    return ok;
}

/* Worker: the map against the model. Every page below the file is allocated exactly when the test owns it, a run holds
 * it, the map is made of it, or it lies below first_page. Free counts and hints agree. */
static inline bool sm_test_check(struct sm_test *test)
{
    struct sm *map = test->sm;
    memset(test->map_pages, 0, sizeof test->map_pages);
    test->walk_pages = 0;
    test->walk_free = 0;
    uint32_t most = 0;
    if (map->root.page_id == 0) return true;
    if (!sm_test_walk_page(test, map->root, 0, map->height, &most)) return false;
    static uint8_t held[SM_TEST_PAGES_MAX / 8];
    memset(held, 0, (map->file_pages + 7) / 8 < sizeof held ? (map->file_pages + 7) / 8 : sizeof held);
    for (uint32_t i = 0; i < test->n_runs; i++)
        for (uint64_t pg = test->runs[i].start_page; pg < test->runs[i].start_page + test->runs[i].n_pages; pg++) {
            if (sm_test_bit(test->owned, pg) || sm_test_bit(test->map_pages, pg) || sm_test_bit(held, pg)) return false;
            sm_test_put(held, pg, true);
        }
    // The leaves are read again by page id: the walk recorded them, in the order of their ranges.
    uint64_t leaves = (map->file_pages - 1) / FMT_SM_LEAF_PAGES + 1;
    for (uint64_t leaf_no = 0; leaf_no < leaves; leaf_no++) {
        struct {
            fmt_pref pref;
        } probe = {map->root};
        for (uint32_t depth = 0; depth + 1 < map->height; depth++) {
            uint64_t span = 1;
            for (uint32_t k = depth + 2; k < map->height; k++) span *= FMT_SM_INDEX_ENTRIES;
            buf_frame *frame = nullptr;
            if (buf_fix(test->base.pool, test->file.slot, probe.pref, FMT_PAGE_SM_INDEX, 0, BUF_SHARED, &frame) !=
                CN_OK)
                return false;
            struct fmt_sm_index_entry entry;
            base_cursor cur = {buf_data(frame) + FMT_PAGE_HDR_BYTES +
                                   leaf_no / span % FMT_SM_INDEX_ENTRIES * FMT_SM_INDEX_ENTRY_BYTES,
                               buf_data(frame) + FMT_PAGE_SIZE};
            bool decoded = fmt_sm_index_entry_decode(&cur, &entry);
            buf_unfix(test->base.pool, frame, BUF_SHARED);
            if (!decoded) return false;
            probe.pref = entry.child;
        }
        buf_frame *frame = nullptr;
        if (buf_fix(test->base.pool, test->file.slot, probe.pref, FMT_PAGE_SM_LEAF, 0, BUF_SHARED, &frame) != CN_OK)
            return false;
        const uint8_t *data = buf_data(frame);
        bool ok = true;
        for (uint64_t i = 0; i < FMT_SM_LEAF_PAGES && ok; i++) {
            uint64_t page_no = leaf_no * FMT_SM_LEAF_PAGES + i;
            bool set = (data[FMT_SM_LEAF_BITMAP_OFFSET + i / 8] >> (i % 8) & 1) != 0;
            bool want =
                page_no < map->file_pages && (page_no < map->first_page || sm_test_bit(test->owned, page_no) ||
                                              sm_test_bit(test->map_pages, page_no) || sm_test_bit(held, page_no));
            ok = set == want;
            if (!ok) printf("  page %llu set %d want %d\n", (unsigned long long)page_no, set, want);
            if (!set && page_no < map->file_pages) test->walk_free++;
        }
        buf_unfix(test->base.pool, frame, BUF_SHARED);
        if (!ok) return false;
    }
    return test->walk_free == map->free_pages;
}

#endif
