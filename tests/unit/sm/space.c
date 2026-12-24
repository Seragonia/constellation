/* The space map on the real OS: allocation, frees and releases against a model, leaf boundaries, a full file, a file
 * left larger by a crash, and edits on several workers. */
#include "sm_test.h"

enum : uint32_t { SPACE_TASKS = 4, SPACE_ROUNDS = 40, SPACE_TASK_PAGES = 4096 };

static uint64_t space_rand(uint64_t *state)
{
    *state = *state * 6364136223846793005ull + 1442695040888963407ull;
    return *state >> 33;
}

/* The first owned page at or after from, wrapping around, or 0. */
static uint64_t space_owned_from(struct sm_test *test, uint64_t from)
{
    uint64_t end = test->sm->file_pages;
    for (uint64_t k = 0; k < end; k++) {
        uint64_t page = (from + k) % end;
        if (sm_test_bit(test->owned, page)) return page;
    }
    return 0;
}

/* Every page that the model owns lies in a run that the page check's walk of the map reports. */
static bool space_runs_cover(struct sm_test *test)
{
    struct sm_check_cursor cur = {0};
    uint64_t first = 0, n = 0, from = 0;
    for (bool found = true;; from = first + n) {
        if (sm_check_runs(test->sm, &cur, &first, &n, &found) != CN_OK) return false;
        if (!found) first = test->sm->file_pages;
        for (uint64_t page = from; page < first && page < test->sm->file_pages; page++)
            if (sm_test_bit(test->owned, page)) return false;
        if (!found) return true;
    }
}

static struct sm_test alloc_test;

static void alloc_free_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    uint64_t rng = 7;
    // Past two leaves, so that the map has an index page and allocations pick among leaves.
    while (test->sm->file_pages < 2 * FMT_SM_LEAF_PAGES + 1000)
        CN_CHECK(sm_test_alloc(test, 1000, SM_ORDINARY, 0, nullptr) == CN_OK);
    CN_CHECK(test->sm->height == 2 && sm_test_check(test) && space_runs_cover(test));
    for (uint32_t step = 0; step < 600; step++) {
        uint64_t row = space_rand(&rng);
        switch (row % 6) {
        case 0:
        case 1:
            CN_CHECK(sm_test_alloc(test, 1 + (uint32_t)(row / 8 % 300), row % 12 == 0 ? SM_MAINTENANCE : SM_ORDINARY,
                                   row / 4096 % test->sm->file_pages, nullptr) == CN_OK);
            break;
        case 2: {
            // A run of owned pages, split by sm_free at leaf boundaries.
            uint64_t first = space_owned_from(test, row / 16 % test->sm->file_pages), cnt = 0;
            while (cnt < 1 + row % 70 && sm_test_bit(test->owned, first + cnt)) cnt++;
            if (first != 0) sm_test_free_in(test, &test->edit, first, cnt);
            break;
        }
        case 3: sm_test_publish(test); break;
        default: CN_CHECK(sm_test_release_old(test) == CN_OK); break;
        }
        if (step % 20 == 0) CN_CHECK(sm_test_check(test));
    }
    // Everything freed and released: only the map and the area below first_page stay allocated.
    for (uint64_t page = space_owned_from(test, 0), cnt = 0; page != 0; page = space_owned_from(test, page + cnt)) {
        for (cnt = 0; sm_test_bit(test->owned, page + cnt);) cnt++;
        sm_test_free_in(test, &test->edit, page, cnt);
    }
    for (uint32_t k = 0; k < 3 && test->n_runs > 0; k++) {
        sm_test_publish(test);
        sm_test_publish(test);
        CN_CHECK(sm_test_release_old(test) == CN_OK);
    }
    CN_CHECK(sm_test_check(test));
}

CN_TEST(u_sm_alloc_free_release)
{
    struct sm_test *test = &alloc_test;
    CN_CHECK(sm_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->base, 1, alloc_free_body, test));
    sm_test_stop(test);
}

static void boundary_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    struct sm_edit *edit = &test->edit;
    const uint64_t pages = FMT_SM_LEAF_PAGES;
    // Pending frees split at a leaf boundary and merge inside one leaf only.
    memset(edit, 0, sizeof *edit);
    edit->map = test->sm;
    sm_free(edit, pages - 1, 2, 5);
    CN_CHECK(edit->n_pending == 2 && edit->pending[0].start_page == pages - 1 && edit->pending[0].n_pages == 1 &&
             edit->pending[1].start_page == pages && edit->pending[1].n_pages == 1);
    sm_free(edit, pages + 1, 3, 4);
    CN_CHECK(edit->n_pending == 2 && edit->pending[1].n_pages == 4 && edit->pending[1].write_gen == 4);
    sm_free(edit, pages - 2, 1, 6);
    CN_CHECK(edit->n_pending == 3);
    sm_free(edit, 3 * pages - 5, 2 * pages + 10, 7);
    CN_CHECK(edit->n_pending == 7 && edit->pending[3].n_pages == 5 && edit->pending[4].n_pages == pages &&
             edit->pending[5].n_pages == pages && edit->pending[6].start_page == 5 * pages &&
             edit->pending[6].n_pages == 5);
    struct fmt_freed_row rows[8];
    CN_CHECK(sm_pending_take(edit, rows, 2) == 2 && edit->n_pending == 5 && edit->pending[0].start_page == pages - 2);
    CN_CHECK(sm_pending_take(edit, rows, 8) == 5 && sm_pending_count(edit) == 0);
    // Fill leaf 0, then free and release a 40-page run at its end: no claim crosses into leaf 1.
    while (test->sm->file_pages < pages + 2000) CN_CHECK(sm_test_alloc(test, 1000, SM_ORDINARY, 0, nullptr) == CN_OK);
    uint64_t end = pages;
    while (!sm_test_bit(test->owned, end - 1)) end--;
    uint64_t first = end;
    while (first > end - 40 && sm_test_bit(test->owned, first - 1)) first--;
    sm_test_free_in(test, edit, first, end - first);
    sm_test_publish(test);
    sm_test_publish(test);
    CN_CHECK(sm_test_release_old(test) == CN_OK && sm_test_check(test));
    static const uint32_t sizes[] = {64, 30, 1, 64, 17};
    for (uint32_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        memset(edit, 0, sizeof *edit);
        uint64_t claimed = 0;
        CN_CHECK(sm_reserve_pages(test->sm, edit, sm_test_extra(test), SM_ORDINARY) == CN_OK);
        CN_CHECK(sm_claim_run(test->sm, edit, sizes[i], &claimed) == CN_OK);
        CN_CHECK(claimed / pages == (claimed + sizes[i] - 1) / pages);
        if (i % 2 == 0) {
            sm_claim_commit(test->sm, edit);
            for (uint64_t page = claimed; page < claimed + sizes[i]; page++) {
                CN_CHECK(!sm_test_bit(test->owned, page));
                sm_test_put(test->owned, page, true);
            }
        } else {
            sm_claim_drop(test->sm, edit);
        }
        sm_test_take_frees(test, edit);
        sm_unreserve_pages(test->sm, edit);
        CN_CHECK(sm_test_check(test));
    }
}

CN_TEST(u_sm_run_leaf_boundary)
{
    struct sm_test *test = &alloc_test;
    CN_CHECK(sm_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->base, 1, boundary_body, test));
    sm_test_stop(test);
}

/* Claims held at once: each is a run free in the model, apart from the others, in one leaf, and one that follows a held
 * claim in its leaf takes the first free pages after it. */
static void claims_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    const uint64_t pages = FMT_SM_LEAF_PAGES;
    while (test->sm->file_pages < pages + 2000) CN_CHECK(sm_test_alloc(test, 1000, SM_ORDINARY, 0, nullptr) == CN_OK);
    static struct sm_edit edits[3];
    static const uint32_t sizes[3] = {10, 64, 64};
    uint64_t first[3] = {0};
    for (uint32_t i = 0; i < 3; i++) {
        memset(&edits[i], 0, sizeof edits[i]);
        CN_CHECK(sm_reserve_pages(test->sm, &edits[i], sm_test_extra(test), SM_ORDINARY) == CN_OK);
        CN_CHECK(sm_claim_run(test->sm, &edits[i], sizes[i], &first[i]) == CN_OK);
        CN_CHECK(first[i] / pages == (first[i] + sizes[i] - 1) / pages);
        for (uint64_t page = first[i]; page < first[i] + sizes[i]; page++) CN_CHECK(!sm_test_bit(test->owned, page));
        for (uint32_t j = 0; j < i; j++) {
            CN_CHECK(first[i] + sizes[i] <= first[j] || first[j] + sizes[j] <= first[i]);
            bool free_after = first[j] / pages == first[i] / pages && first[j] < first[i];
            for (uint64_t page = first[j] + sizes[j]; free_after && page < first[j] + sizes[j] + sizes[i]; page++)
                free_after = !sm_test_bit(test->owned, page);
            if (free_after && j == i - 1) CN_CHECK(first[i] == first[j] + sizes[j]);
        }
    }
    for (uint32_t i = 0; i < 3; i++) {
        sm_claim_drop(test->sm, &edits[i]);
        sm_test_take_frees(test, &edits[i]);
        sm_unreserve_pages(test->sm, &edits[i]);
    }
    CN_CHECK(sm_test_check(test));
}

CN_TEST(u_sm_run_held_claims)
{
    struct sm_test *test = &alloc_test;
    CN_CHECK(sm_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->base, 1, claims_body, test));
    sm_test_stop(test);
}

/* Fills the file to max_file_bytes: ordinary writes stop above the reserve, maintenance above its last 64 pages. */
static void full_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    cn_status status = CN_OK;
    while ((status = sm_test_alloc(test, 200, SM_ORDINARY, 0, nullptr)) == CN_OK) {
    }
    CN_CHECK(status == CN_ERR_DISK_FULL);
    CN_CHECK(strstr(test->edit.error.message, "size limit of 1048576000 bytes") != nullptr);
    while (sm_test_alloc(test, 1, SM_ORDINARY, 0, nullptr) == CN_OK) {
    }
    CN_CHECK(test->sm->free_pages <= test->sm->maint_reserve + sm_test_extra(test));
    while (sm_test_alloc(test, 1, SM_MAINTENANCE, 0, nullptr) == CN_OK) {
    }
    CN_CHECK(test->sm->free_pages <= SM_RELEASE_FLOOR + sm_test_extra(test) && sm_test_check(test));
    // Pages inside full leaves are freed and released over and over, and every copy of the map finds a page.
    uint64_t rng = 3;
    for (uint32_t round = 0; round < 30; round++) {
        for (uint32_t k = 0; k < 20; k++) {
            uint64_t page = space_owned_from(test, space_rand(&rng) % test->sm->file_pages);
            if (page != 0) sm_test_free(test, page);
        }
        sm_test_publish(test);
        CN_CHECK(sm_test_release_old(test) == CN_OK);
        while (sm_test_alloc(test, 1, SM_MAINTENANCE, 0, nullptr) == CN_OK) {
        }
        CN_CHECK(sm_test_check(test));
    }
}

CN_TEST(f_sm_self_reference)
{
    struct sm_test *test = &alloc_test;
    CN_CHECK(sm_test_start(test, 1, 1000ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test->base, 1, full_body, test));
    sm_test_stop(test);
}

static void no_shrink_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    CN_CHECK(sm_test_alloc(test, 100, SM_ORDINARY, 0, nullptr) == CN_OK);
    sm_capture(test->sm, &test->root);
    sm_close(test->sm);
    // A crash left the file 3,000 pages past the file_pages of the root.
    uint64_t big = (test->root.file_pages + 3000) * FMT_PAGE_SIZE, size = 0;
    CN_CHECK(os_file_resize(test->file.file, big) == CN_OK);
    CN_CHECK(sm_open(test->base.runtime, test->base.pool, test->base.sch, &test->gate, test->file.slot, test->file.file,
                     &test->root, 0, &test->sm) == CN_OK);
    CN_CHECK(sm_file_pages(test->sm) == test->root.file_pages && sm_test_check(test));
    CN_CHECK(sm_slot(test->sm) == test->file.slot);
    while (sm_file_pages(test->sm) == test->root.file_pages)
        CN_CHECK(sm_test_alloc(test, 500, SM_ORDINARY, 0, nullptr) == CN_OK);
    CN_CHECK(sm_file_pages(test->sm) == test->sm->file_pages && test->sm->file_pages * FMT_PAGE_SIZE >= big);
    CN_CHECK(os_file_size(test->file.file, &size) == CN_OK && size == test->sm->file_pages * FMT_PAGE_SIZE);
    CN_CHECK(sm_test_check(test));
}

CN_TEST(u_sm_growth_no_shrink)
{
    struct sm_test *test = &alloc_test;
    CN_CHECK(sm_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->base, 1, no_shrink_body, test));
    sm_test_stop(test);
}

static struct {
    struct sm_edit edits[SPACE_TASKS];
    uint64_t pages[SPACE_TASKS][SPACE_TASK_PAGES];
    uint32_t n_pages[SPACE_TASKS];
} latch_tasks;

/* One round of one task: an edit that allocates, frees of its own pages, and the release of old runs. */
static void latch_body(void *arg, uint32_t index, int *failed)
{
    struct sm_test *test = arg;
    struct sm_edit *edit = &latch_tasks.edits[index];
    uint64_t *mine = latch_tasks.pages[index];
    uint32_t *n_mine = &latch_tasks.n_pages[index];
    uint64_t got[64];
    uint32_t n = 1 + index * 13 % 60;
    CN_CHECK(*n_mine + n <= SPACE_TASK_PAGES);
    cn_status status = sm_test_alloc_in(test, edit, n, SM_ORDINARY, mine[0] + (size_t)index * 5000, got);
    if (status != CN_OK) printf("  status %d: %s\n", status, edit->error.message);
    CN_CHECK(status == CN_OK);
    for (uint32_t i = 0; i < n; i++) mine[(*n_mine)++] = got[i];
    for (uint32_t i = 0; i < n / 2; i++) sm_test_free_in(test, edit, mine[--(*n_mine)], 1);
    for (;;) {
        sm_test_lock(test);
        uint64_t epoch = buf_epoch(test->base.pool, test->file.slot);
        uint32_t pick = UINT32_MAX;
        for (uint32_t i = 0; i < test->n_runs && pick == UINT32_MAX; i++)
            if (test->freed_epoch[i] + 2 <= epoch && test->freed_epoch[i] != 0) pick = i;
        struct fmt_freed_row run = {0};
        if (pick != UINT32_MAX) {
            run = test->runs[pick];
            test->runs[pick] = test->runs[--test->n_runs];
            test->freed_epoch[pick] = test->freed_epoch[test->n_runs];
        }
        sm_test_unlock(test);
        if (pick == UINT32_MAX) break;
        status = sm_test_release_run(test, edit, run);
        if (status == CN_WAIT) {
            sm_test_lock(test);
            test->freed_epoch[test->n_runs] = 0;
            test->runs[test->n_runs++] = run;
            sm_test_unlock(test);
        }
        CN_CHECK(status == CN_OK || status == CN_WAIT);
    }
}

static void latch_check_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    // A run left waiting is retried from its epoch on.
    for (uint32_t i = 0; i < test->n_runs; i++)
        if (test->freed_epoch[i] == 0) test->freed_epoch[i] = 1;
    CN_CHECK(sm_test_check(test));
}

CN_TEST(u_sm_latch_order)
{
    struct sm_test *test = &alloc_test;
    CN_CHECK(sm_test_start(test, SPACE_TASKS, 0) == CN_OK);
    memset(&latch_tasks, 0, sizeof latch_tasks);
    for (uint32_t round = 0; round < SPACE_ROUNDS; round++) {
        CN_CHECK(buf_test_run(&test->base, SPACE_TASKS, latch_body, test));
        // Every map page that each edit copies came from the previous epoch, so the copies race on the same path.
        sm_test_publish(test);
        if (round % 8 == 7) CN_CHECK(buf_test_run(&test->base, 1, latch_check_body, test));
    }
    CN_CHECK(buf_test_run(&test->base, 1, latch_check_body, test));
    sm_test_stop(test);
}

static struct sm_test frees_test;
static struct sm_edit frees_edit;

static void frees_body(void *arg, uint32_t, int *failed)
{
    struct sm_test *test = arg;
    struct sm_edit *edit = &frees_edit;
    uint64_t pages[6];
    const uint64_t epoch = buf_epoch(test->base.pool, test->file.slot);
    struct fmt_freed_row row;
    CN_CHECK(sm_frees_held(test->sm) == 0);
    CN_CHECK(sm_test_alloc(test, 6, SM_ORDINARY, 0, pages) == CN_OK);
    memset(edit, 0, sizeof *edit);
    CN_CHECK(sm_reserve_pages(test->sm, edit, 1, SM_ORDINARY) == CN_OK);
    for (uint32_t i = 0; i < 6; i += 2) sm_free(edit, pages[i], 1, epoch);
    const uint32_t held = sm_pending_count(edit);
    CN_CHECK(held > 0 && sm_frees_held(test->sm) == held);
    CN_CHECK(sm_pending_take(edit, &row, 1) == 1);
    CN_CHECK(sm_frees_held(test->sm) == held - 1);
    sm_test_take_frees(test, edit);
    CN_CHECK(sm_frees_held(test->sm) == 0);
    sm_unreserve_pages(test->sm, edit);

    // Frees stay counted until they are taken, even across the reservation of the edit.
    memset(edit, 0, sizeof *edit);
    CN_CHECK(sm_reserve_pages(test->sm, edit, 1, SM_ORDINARY) == CN_OK);
    sm_free(edit, pages[1], 1, epoch);
    sm_free(edit, pages[3], 1, epoch);
    CN_CHECK(sm_pending_count(edit) > 0 && sm_frees_held(test->sm) == sm_pending_count(edit));
    sm_test_take_frees(test, edit);
    CN_CHECK(sm_frees_held(test->sm) == 0);
    sm_unreserve_pages(test->sm, edit);
}

CN_TEST(u_sm_frees_held)
{
    struct sm_test *test = &frees_test;
    CN_CHECK(sm_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->base, 1, frees_body, test));
    sm_test_stop(test);
}
