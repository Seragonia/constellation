/* Growth of the space map on os_sim: the size limit, refused resizes, a full volume, and a large sparse map whose hints
 * lead a reservation straight to its one free leaf. */
#include "os_sim.h"
#include "sm_test.h"

static struct sm_test growth_test;

static bool growth_start(uint64_t max_file_bytes)
{
    os_sim_reset(1);
    return sm_test_start(&growth_test, 1, max_file_bytes) == CN_OK;
}

/* The counters and slots that an edit may hold, to compare before and after a refused one. */
struct growth_counts {
    uint64_t free_pages, reserved, file_pages;
    uint32_t slots;
};

static struct growth_counts growth_counts(const struct sm *map)
{
    struct growth_counts counts = {map->free_pages, map->reserved, map->file_pages, 0};
    for (uint32_t i = 0; i < SM_SLOTS_MAX; i++) counts.slots += map->slots[i].kind != 0;
    return counts;
}

static bool growth_same(struct growth_counts before, struct growth_counts after)
{
    return before.free_pages == after.free_pages && before.reserved == after.reserved &&
           before.file_pages == after.file_pages && before.slots == after.slots;
}

/* The edit holds nothing once sm_reserve_pages failed. */
static bool growth_edit_clear(const struct sm_edit *edit)
{
    return edit->alloc_leaf == nullptr && edit->target_leaf == nullptr && edit->slot == 0 && edit->reserved == 0 &&
           edit->target_slot == 0 && !edit->changed;
}

static void ceiling_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    cn_status status = CN_OK;
    uint64_t resizes = 0;
    while (status == CN_OK) {
        resizes = os_sim_calls(OS_SIM_CALL_RESIZE);
        status = sm_test_alloc(test, 1000, SM_ORDINARY, 0, nullptr);
    }
    // The growth that reached the limit succeeded. The next one fails before os_file_resize and names the limit.
    uint64_t limit = 3ull * FMT_SM_LEAF_PAGES * FMT_PAGE_SIZE;
    char want[96];
    snprintf(want, sizeof want, "the database file reached its size limit of %llu bytes", (unsigned long long)limit);
    CN_CHECK(status == CN_ERR_DISK_FULL && strcmp(test->edit.error.message, want) == 0);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_RESIZE) == resizes && test->sm->file_pages * FMT_PAGE_SIZE == limit);
    struct growth_counts before = growth_counts(test->sm);
    CN_CHECK(sm_test_alloc(test, 1000, SM_ORDINARY, 0, nullptr) == CN_ERR_DISK_FULL);
    CN_CHECK(growth_same(before, growth_counts(test->sm)) && growth_edit_clear(&test->edit) && sm_test_check(test));
}

CN_TEST(u_sm_file_ceiling)
{
    CN_CHECK(growth_start(3ull * FMT_SM_LEAF_PAGES * FMT_PAGE_SIZE + (size_t)5 * FMT_PAGE_SIZE));
    CN_CHECK(buf_test_run(&growth_test.base, 1, ceiling_body, &growth_test));
    sm_test_stop(&growth_test);
}

static void refused_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    CN_CHECK(sm_test_alloc(test, 100, SM_ORDINARY, 0, nullptr) == CN_OK);
    // The OS refuses the next resize, as NTFS refuses a file past its largest size: the result is that status, with the
    // target.
    struct growth_counts before = growth_counts(test->sm);
    uint64_t resizes = os_sim_calls(OS_SIM_CALL_RESIZE);
    os_sim_fail_nth(OS_SIM_CALL_RESIZE, resizes + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    cn_status status = CN_OK;
    while ((status = sm_test_alloc(test, 1000, SM_ORDINARY, 0, nullptr)) == CN_OK) before = growth_counts(test->sm);
    CN_CHECK(status == CN_ERR_IO && os_sim_calls(OS_SIM_CALL_RESIZE) == resizes + 1);
    CN_CHECK(strncmp(test->edit.error.message, "growing the database file failed at ", 36) == 0);
    CN_CHECK(growth_same(before, growth_counts(test->sm)) && growth_edit_clear(&test->edit) && sm_test_check(test));
    struct buf_file_stats stats;
    buf_file_stats(test->base.pool, test->file.slot, &stats);
    CN_CHECK(stats.halted == CN_OK);
    // The volume fills: the same happens with CN_ERR_DISK_FULL, and writes go on once there is room again.
    os_sim_disk_limit(test->sm->file_pages * FMT_PAGE_SIZE + (size_t)8 * FMT_PAGE_SIZE);
    while ((status = sm_test_alloc(test, 1000, SM_ORDINARY, 0, nullptr)) == CN_OK) before = growth_counts(test->sm);
    CN_CHECK(status == CN_ERR_DISK_FULL && growth_same(before, growth_counts(test->sm)));
    CN_CHECK(growth_edit_clear(&test->edit) && sm_test_check(test));
    buf_file_stats(test->base.pool, test->file.slot, &stats);
    CN_CHECK(stats.halted == CN_OK);
    os_sim_disk_limit(UINT64_MAX);
    for (uint32_t i = 0; i < 40; i++) CN_CHECK(sm_test_alloc(test, 1000, SM_ORDINARY, 0, nullptr) == CN_OK);
    CN_CHECK(sm_test_check(test));
}

CN_TEST(f_sm_growth_disk_full)
{
    CN_CHECK(growth_start(0));
    CN_CHECK(buf_test_run(&growth_test.base, 1, refused_body, &growth_test));
    sm_test_stop(&growth_test);
}

/* Fixes the map page at depth on the path to leaf_no, exclusive. Nothing else is latched. */
static buf_frame *hint_fix(struct sm_test *test, uint64_t leaf_no, uint32_t depth, uint32_t *entry)
{
    const struct sm *map = test->sm;
    fmt_pref pref = map->root;
    for (uint32_t lvl = 0;; lvl++) {
        bool leaf = lvl + 1 == map->height;
        buf_frame *frame = nullptr;
        cn_status status = buf_fix(test->base.pool, test->file.slot, pref, leaf ? FMT_PAGE_SM_LEAF : FMT_PAGE_SM_INDEX,
                                   0, BUF_EXCLUSIVE, &frame);
        if (status != CN_OK) return nullptr;
        uint64_t span = 1;
        for (uint32_t k = lvl + 2; k < map->height; k++) span *= FMT_SM_INDEX_ENTRIES;
        *entry = (uint32_t)(leaf_no / span % FMT_SM_INDEX_ENTRIES);
        if (lvl == depth) return frame;
        struct fmt_sm_index_entry ent;
        base_cursor cur = {buf_data(frame) + FMT_PAGE_HDR_BYTES + (size_t)*entry * FMT_SM_INDEX_ENTRY_BYTES,
                           buf_data(frame) + FMT_PAGE_SIZE};
        bool decoded = fmt_sm_index_entry_decode(&cur, &ent);
        buf_unfix(test->base.pool, frame, BUF_EXCLUSIVE);
        if (!decoded) return nullptr;
        pref = ent.child;
    }
}

/* Marks every page of leaf_no below the file as allocated, as a test can: the map stays exact, hints included. */
static bool hint_fill(struct sm_test *test, uint64_t leaf_no)
{
    struct sm *map = test->sm;
    uint32_t entry = 0;
    buf_frame *frame = hint_fix(test, leaf_no, map->height - 1u, &entry);
    if (frame == nullptr) return false;
    uint8_t *leaf = buf_data(frame);
    uint64_t start = leaf_no * FMT_SM_LEAF_PAGES, set = 0;
    for (uint64_t i = 0; i < FMT_SM_LEAF_PAGES && start + i < map->file_pages; i++) {
        uint8_t mask = (uint8_t)(1u << (i % 8));
        if ((leaf[FMT_SM_LEAF_BITMAP_OFFSET + i / 8] & mask) == 0) set++;
        leaf[FMT_SM_LEAF_BITMAP_OFFSET + i / 8] |= mask;
    }
    uint32_t free_count = sm_test_u32(leaf + FMT_PAGE_HDR_BYTES) - (uint32_t)set;
    uint32_t first = map->file_pages - start < FMT_SM_LEAF_PAGES ? (uint32_t)(map->file_pages - start) : 0;
    const struct fmt_sm_leaf_hdr hdr = {.free_count = free_count,
                                        .first_free = free_count == 0 ? FMT_SM_LEAF_PAGES : first};
    base_wcursor out = {leaf + FMT_PAGE_HDR_BYTES, leaf + FMT_SM_LEAF_BITMAP_OFFSET};
    bool encoded = fmt_sm_leaf_hdr_encode(&hdr, &out);
    buf_mark_dirty(test->base.pool, frame);
    buf_unfix(test->base.pool, frame, BUF_EXCLUSIVE);
    map->free_pages -= set;
    // Bottom-up, each entry on the path takes the most free pages below it.
    uint32_t hint = free_count;
    for (uint32_t depth = map->height - 1u; depth-- > 0;) {
        frame = hint_fix(test, leaf_no, depth, &entry);
        if (frame == nullptr) return false;
        uint8_t *page = buf_data(frame);
        struct fmt_sm_index_entry ent;
        base_cursor cur = {page + FMT_PAGE_HDR_BYTES + (size_t)entry * FMT_SM_INDEX_ENTRY_BYTES, page + FMT_PAGE_SIZE};
        encoded = encoded && fmt_sm_index_entry_decode(&cur, &ent);
        ent.free_hint = (uint16_t)hint;
        base_wcursor wcur = {page + FMT_PAGE_HDR_BYTES + (size_t)entry * FMT_SM_INDEX_ENTRY_BYTES,
                             page + FMT_PAGE_SIZE};
        encoded = encoded && fmt_sm_index_entry_encode(&ent, &wcur);
        uint32_t n = (uint32_t)page[28] | (uint32_t)page[29] << 8;
        hint = 0;
        for (uint32_t i = 0; i < n && encoded; i++) {
            base_cursor rcur = {page + FMT_PAGE_HDR_BYTES + (size_t)i * FMT_SM_INDEX_ENTRY_BYTES, page + FMT_PAGE_SIZE};
            encoded = fmt_sm_index_entry_decode(&rcur, &ent);
            hint = ent.free_hint > hint ? ent.free_hint : hint;
        }
        buf_mark_dirty(test->base.pool, frame);
        buf_unfix(test->base.pool, frame, BUF_EXCLUSIVE);
    }
    return encoded;
}

static void hint_random_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    // Random allocations, frees, releases and copies keep every hint at or above what lies below it.
    for (uint32_t step = 0; step < 60; step++) {
        CN_CHECK(sm_test_alloc(test, 1 + step * 37 % 900, SM_ORDINARY, (size_t)step * 7919, nullptr) == CN_OK);
        if (step % 3 == 0) {
            for (uint64_t page = (size_t)step * 101 % test->sm->file_pages, k = 0;
                 k < 50 && page < test->sm->file_pages; page++)
                if (sm_test_bit(test->owned, page)) {
                    sm_test_free(test, page);
                    k++;
                }
        }
        if (step % 5 == 0) sm_test_publish(test);
        CN_CHECK(sm_test_release_old(test) == CN_OK);
        CN_CHECK(sm_test_check(test));
    }
}

static void hint_large_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    // A map of height 3 with every leaf full but the last, built one growth at a time within one epoch.
    uint64_t filled = 0;
    CN_CHECK(sm_test_alloc(test, 1, SM_ORDINARY, 0, nullptr) == CN_OK);
    while (test->sm->height < 3) {
        uint64_t leaves = (test->sm->file_pages - 1) / FMT_SM_LEAF_PAGES + 1;
        // The last leaf again too, because a growth inside it added free pages.
        for (filled = filled > 0 ? filled - 1 : 0; filled < leaves; filled++) CN_CHECK(hint_fill(test, filled));
        CN_CHECK(sm_test_alloc(test, 1, SM_ORDINARY, 0, nullptr) == CN_OK);
    }
    uint64_t leaves = (test->sm->file_pages - 1) / FMT_SM_LEAF_PAGES + 1;
    for (filled = filled - 1; filled + 1 < leaves; filled++) CN_CHECK(hint_fill(test, filled));
    // Every frame of the map is written and dropped, so what a reservation reads now comes from the file.
    sm_test_publish(test);
    CN_CHECK(buf_flush_gen(test->base.pool, test->file.slot, buf_epoch(test->base.pool, test->file.slot) - 1) == CN_OK);
    uint32_t most = 0;
    memset(test->map_pages, 0, sizeof test->map_pages);
    CN_CHECK(sm_test_walk_page(test, test->sm->root, 0, test->sm->height, &most));
    for (uint64_t page = 0; page < SM_TEST_PAGES_MAX; page++)
        if (sm_test_bit(test->map_pages, page)) CN_CHECK(buf_test_evicts(test->base.pool, test->file.slot, page));
    uint64_t reads = os_sim_calls(OS_SIM_CALL_READ);
    CN_CHECK(sm_test_alloc(test, 10, SM_RELEASE, 0, nullptr) == CN_OK);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_READ) - reads == test->sm->height);
}

CN_TEST(u_sm_free_hint)
{
    CN_CHECK(growth_start(0));
    CN_CHECK(buf_test_run(&growth_test.base, 1, hint_random_body, &growth_test));
    sm_test_stop(&growth_test);
    CN_CHECK(growth_start(0));
    CN_CHECK(buf_test_run(&growth_test.base, 1, hint_large_body, &growth_test));
    sm_test_stop(&growth_test);
}

/* Writes one sealed map page of generation 1 at id: an SM_INDEX page of n entries, where every one but the last names
 * page 200 with hint 0, or, when n is 0, an SM_LEAF whose last free pages are clear. */
static cn_status max_page(struct sm_test *test, uint64_t id, uint32_t n, uint64_t last_child, uint32_t free,
                          uint32_t skew)
{
    uint8_t *page = test->base.scratch;
    memset(page, 0, FMT_PAGE_SIZE);
    struct fmt_page_hdr hdr = {
        .page_type = n == 0 ? FMT_PAGE_SM_LEAF : FMT_PAGE_SM_INDEX,
        .page_id = id,
        .write_gen = 1,
        .n_entries = (uint16_t)n,
        .free_off = (uint16_t)(n == 0 ? FMT_PAGE_SIZE : FMT_PAGE_HDR_BYTES + n * FMT_SM_INDEX_ENTRY_BYTES)};
    base_wcursor out = {page, page + FMT_PAGE_HDR_BYTES};
    bool encoded = fmt_page_hdr_encode(&hdr, &out);
    out = (base_wcursor){page + FMT_PAGE_HDR_BYTES, page + FMT_PAGE_SIZE};
    for (uint32_t i = 0; i < n && encoded; i++) {
        const struct fmt_sm_index_entry ent = {.child = {i + 1 == n ? last_child : 200, 1},
                                               .free_hint = (uint16_t)(i + 1 == n ? free : 0)};
        encoded = fmt_sm_index_entry_encode(&ent, &out);
    }
    if (n == 0) {
        const struct fmt_sm_leaf_hdr leaf = {.free_count = free, .first_free = FMT_SM_LEAF_PAGES - free + skew};
        encoded = encoded && fmt_sm_leaf_hdr_encode(&leaf, &out);
        memset(page + FMT_SM_LEAF_BITMAP_OFFSET, 0xff, (FMT_SM_LEAF_PAGES - free) / 8);
    }
    if (!encoded) return CN_ERR_ARGUMENT;
    fmt_page_seal(page, FMT_PAGE_SIZE, BUF_TEST_SEED);
    return buf_test_io(&test->base, test->file.file, OS_IO_WRITE, id, page);
}

static void size_max_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    // A map of height 4 over the largest file, where every leaf is full but the last, which is under the last entry of
    // every index.
    const uint32_t free = 200;
    CN_CHECK(max_page(test, 201, FMT_SM_INDEX_ENTRIES, 202, free, 0) == CN_OK);
    CN_CHECK(max_page(test, 202, FMT_SM_INDEX_ENTRIES, 203, free, 0) == CN_OK);
    CN_CHECK(max_page(test, 203, FMT_SM_INDEX_ENTRIES, 204, free, 0) == CN_OK);
    // First a last leaf whose first_free disagrees with its bits: corrupt, though its count is right.
    CN_CHECK(max_page(test, 204, 0, 0, free, 1) == CN_OK);
    sm_close(test->sm);
    test->root =
        (struct fmt_root){.sm_root = {201, 1}, .sm_height = 4, .sm_free_pages = free, .file_pages = FMT_SM_PAGES_MAX};
    CN_CHECK(sm_open(test->base.runtime, test->base.pool, test->base.sch, &test->gate, test->file.slot, test->file.file,
                     &test->root, 0, &test->sm) == CN_OK);
    struct sm_edit *edit = &test->edit;
    memset(edit, 0, sizeof *edit);
    CN_CHECK(sm_reserve_pages(test->sm, edit, 100, SM_RELEASE) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(sm_corruption_page(test->sm) == 204);
    sm_close(test->sm);
    (void)buf_test_evicts(test->base.pool, test->file.slot, 204);
    CN_CHECK(max_page(test, 204, 0, 0, free, 0) == CN_OK);
    CN_CHECK(sm_open(test->base.runtime, test->base.pool, test->base.sch, &test->gate, test->file.slot, test->file.file,
                     &test->root, 0, &test->sm) == CN_OK);
    uint64_t resizes = os_sim_calls(OS_SIM_CALL_RESIZE);
    memset(edit, 0, sizeof *edit);
    CN_CHECK(sm_reserve_pages(test->sm, edit, 100, SM_RELEASE) == CN_OK);
    for (uint32_t i = 0; i < 90; i++) CN_CHECK(sm_alloc(test->sm, edit, 0) >= FMT_SM_PAGES_MAX - free);
    sm_unreserve_pages(test->sm, edit);
    // The rest cannot cover the next reservation, so growth stops at the limit before os_file_resize.
    struct growth_counts before = growth_counts(test->sm);
    memset(edit, 0, sizeof *edit);
    char want[96];
    snprintf(want, sizeof want, "the database file reached its size limit of %llu bytes",
             (unsigned long long)FMT_SM_PAGES_MAX * FMT_PAGE_SIZE);
    CN_CHECK(sm_reserve_pages(test->sm, edit, 150, SM_RELEASE) == CN_ERR_DISK_FULL &&
             strcmp(edit->error.message, want) == 0);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_RESIZE) == resizes && growth_same(before, growth_counts(test->sm)) &&
             growth_edit_clear(edit));
}

CN_TEST(u_sm_file_size_max)
{
    CN_CHECK(growth_start(0));
    CN_CHECK(buf_test_run(&growth_test.base, 1, size_max_body, &growth_test));
    sm_test_stop(&growth_test);
}
