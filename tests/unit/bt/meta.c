/* The meta tree's freed rows: release order, busy and in-flight runs, the view window, the bound of the pending buffer,
 * and corruption records. */
#include "bt_test.h"
#include "buf_internal.h"

enum : uint32_t { TREE_ID = 93, KEY_BYTES = 64 };

static struct bt_test meta_test;

static cn_status new_page(struct bt_test *test, struct sm_edit *edit, fmt_pref *out)
{
    uint64_t page = sm_alloc(test->s.sm, edit, 0);
    buf_frame *frame = nullptr;
    CN_TRY(buf_new(bt_test_pool(test), test->s.file.slot, page, FMT_PAGE_LEAF_SLOTTED, 0, &frame));
    *out = (fmt_pref){page, buf_epoch(bt_test_pool(test), test->s.file.slot)};
    buf_unfix(bt_test_pool(test), frame, BUF_EXCLUSIVE);
    return CN_OK;
}

static cn_status alloc_page(struct bt_test *test, fmt_pref *out)
{
    struct sm_edit *edit = &test->s.edit;
    CN_TRY(bt_test_begin(test, edit, &test->meta.tree, 1));
    return bt_test_end(test, edit, new_page(test, edit, out));
}

/* Frees page in an edit of its own, which writes its KS_FREED row. */
static cn_status free_page(struct bt_test *test, fmt_pref page)
{
    struct sm_edit *edit = &test->s.edit;
    CN_TRY(bt_test_begin(test, edit, &test->meta.tree, 1));
    sm_free(edit, page.page_id, 1, page.write_gen);
    return bt_test_end(test, edit, CN_OK);
}

static cn_status release_once(struct bt_test *test, const uint64_t *views, uint32_t n_views)
{
    uint64_t epoch = buf_epoch(bt_test_pool(test), test->s.file.slot);
    return bt_meta_release_from(&test->meta, test->s.sm, &test->s.edit, epoch - 2, views, n_views, 64,
                                &(struct bt_release_pos){0}, &test->wait);
}

static cn_status release_all(struct bt_test *test, const uint64_t *views, uint32_t n_views)
{
    for (uint64_t rows = UINT64_MAX, free_pages = 0;
         rows != bt_meta_freed_rows(&test->meta) || free_pages != test->s.sm->free_pages;) {
        rows = bt_meta_freed_rows(&test->meta);
        free_pages = test->s.sm->free_pages;
        CN_TRY(release_once(test, views, n_views));
    }
    return CN_OK;
}

static bool freed_has(struct bt_test *test, uint64_t page)
{
    static bt_cursor cur;
    const uint8_t tag[2] = {0x80, 0x04};
    bool found = false;
    cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, &test->meta.tree, (cn_slice){tag, 2}, BT_GE);
    for (; status == CN_OK && !found; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        struct fmt_freed_row row;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK || key.len < 2 || memcmp(key.ptr, tag, 2) != 0) break;
        base_cursor src = {val.ptr, val.ptr + val.len};
        found = fmt_freed_row_decode(&src, &row) && row.kind == FMT_FREED_RUN && row.start_page <= page &&
                page < row.start_page + row.n_pages;
    }
    bt_cursor_close(&cur);
    return found;
}

static void publish_n(struct bt_test *test, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) bt_test_publish(test);
}

static void skip_busy_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    fmt_pref lhs, rhs;
    CN_CHECK(alloc_page(test, &lhs) == CN_OK && alloc_page(test, &rhs) == CN_OK);
    buf_frame *pin = nullptr;
    CN_CHECK(buf_try_fix_resident(bt_test_pool(test), test->s.file.slot, lhs, BUF_PIN, &pin));
    bt_test_publish(test);
    CN_CHECK(free_page(test, lhs) == CN_OK && free_page(test, rhs) == CN_OK);
    // Freed in the current epoch, so a root slot still reaches it.
    const uint64_t freed_at = buf_epoch(bt_test_pool(test), test->s.file.slot);
    CN_CHECK(bt_meta_release_from(&test->meta, test->s.sm, &test->s.edit, freed_at - 1, nullptr, 0, 64,
                                  &(struct bt_release_pos){0}, &test->wait) == CN_OK);
    CN_CHECK(freed_has(test, rhs.page_id));
    publish_n(test, 3);
    CN_CHECK(release_once(test, nullptr, 0) == CN_OK);
    CN_CHECK(freed_has(test, lhs.page_id) && !freed_has(test, rhs.page_id));
    buf_unfix(bt_test_pool(test), pin, BUF_PIN);
    CN_CHECK(release_once(test, nullptr, 0) == CN_OK);
    CN_CHECK(!freed_has(test, lhs.page_id));
}

CN_TEST(u_sm_release_skip_busy)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, skip_busy_body, test));
    bt_test_stop(test);
}

/* The single worker serves no I/O between the prefetch and the release step, so the read is still in flight. */
static void waits_io_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    buf_pool *pool = bt_test_pool(test);
    uint8_t slot = test->s.file.slot;
    fmt_pref pref;
    CN_CHECK(alloc_page(test, &pref) == CN_OK);
    bt_test_publish(test);
    CN_CHECK(buf_flush_gen(pool, slot, buf_epoch(pool, slot) - 1) == CN_OK);
    CN_CHECK(buf_test_evicts(pool, slot, pref.page_id));
    CN_CHECK(free_page(test, pref) == CN_OK);
    publish_n(test, 3);
    buf_prefetch(pool, slot, &pref, 1);
    buf_frame *frame = buf_test_lookup(pool, slot, pref.page_id);
    CN_CHECK(frame != nullptr && (atomic_load(&frame->state) & BUF_READING) != 0);
    CN_CHECK(release_once(test, nullptr, 0) == CN_OK);
    CN_CHECK(freed_has(test, pref.page_id));
    // A fix waits for the read; once it is done the run goes.
    CN_CHECK(buf_fix(pool, slot, pref, FMT_PAGE_LEAF_SLOTTED, 0, BUF_SHARED, &frame) == CN_OK);
    buf_unfix(pool, frame, BUF_SHARED);
    CN_CHECK(release_once(test, nullptr, 0) == CN_OK);
    CN_CHECK(!freed_has(test, pref.page_id) && buf_test_lookup(pool, slot, pref.page_id) == nullptr);
}

CN_TEST(u_sm_release_waits_for_io)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, waits_io_body, test));
    bt_test_stop(test);
}

/* A staged page is being written, and the only worker is the one that reclaims its run. */
static void reclaim_io_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    buf_pool *pool = bt_test_pool(test);
    const uint8_t slot = test->s.file.slot;
    const uint64_t owner = bt_test_owner(test);
    uint64_t first = 0;
    CN_CHECK(bt_meta_stage_run(&test->meta, test->s.sm, &test->s.edit, owner, 0, 4, SM_ORDINARY, &test->wait, &first) ==
             CN_OK);
    buf_frame *frame = nullptr;
    CN_CHECK(buf_new(pool, slot, first, FMT_PAGE_LEAF_SLOTTED, 0, &frame) == CN_OK);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    buf_clean_step(pool, BUF_BATCH);
    CN_CHECK((atomic_load(&frame->state) & BUF_IO) != 0);
    bool done = false;
    CN_CHECK(bt_meta_reclaim_step(&test->meta, test->s.sm, &test->s.edit, owner, 64, &test->wait, &done) == CN_OK);
    CN_CHECK(!done && buf_test_lookup(pool, slot, first) == nullptr);
    CN_CHECK(bt_meta_reclaim_step(&test->meta, test->s.sm, &test->s.edit, owner, 64, &test->wait, &done) == CN_OK);
    CN_CHECK(done);
}

CN_TEST(u_sm_reclaim_waits_for_io)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, reclaim_io_body, test));
    bt_test_stop(test);
}

static void window_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    uint8_t kbuf[KEY_BYTES], vbuf[16];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    cn_slice key = bt_test_key(kbuf, 1, 0, 0);
    // A job pins its input at the first epoch, then rewrites its state once per epoch.
    const uint64_t pinned = buf_epoch(bt_test_pool(test), test->s.file.slot);
    bt_test_publish(test);
    for (uint64_t i = 0; i < 20; i++) {
        CN_CHECK(bt_test_put(test, &tree, key, bt_test_val(vbuf, 1, i, 16), BT_PUT_UPSERT) == CN_OK);
        bt_test_publish(test);
        CN_CHECK(release_all(test, &pinned, 1) == CN_OK);
    }
    uint64_t rows = 0, lobs = 0;
    CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && rows <= 8);
    // A view inside [write_gen, e) holds the old copy. One before write_gen does not.
    fmt_pref old = tree.ref.root;
    bt_test_publish(test);
    CN_CHECK(bt_test_put(test, &tree, key, bt_test_val(vbuf, 1, 99, 16), BT_PUT_UPSERT) == CN_OK);
    publish_n(test, 3);
    const uint64_t inside = old.write_gen, before = old.write_gen - 1;
    CN_CHECK(release_all(test, &inside, 1) == CN_OK && freed_has(test, old.page_id));
    CN_CHECK(release_all(test, &before, 1) == CN_OK && !freed_has(test, old.page_id));
}

CN_TEST(u_sm_release_window)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, window_body, test));
    bt_test_stop(test);
}

enum : uint32_t { HELD = 70, FREE = 10, PASS_STEPS_MAX = 100 };

/* One pass as the maintenance task runs it, step after step from where the last one stopped. Returns false past the
 * bound. */
static bool release_pass(struct bt_test *test, const uint64_t *views, uint32_t n_views, uint32_t *steps)
{
    uint64_t epoch = buf_epoch(bt_test_pool(test), test->s.file.slot);
    struct bt_release_pos at = {0};
    for (*steps = 1; *steps <= PASS_STEPS_MAX; (*steps)++) {
        const cn_status status = bt_meta_release_from(&test->meta, test->s.sm, &test->s.edit, epoch - 2, views, n_views,
                                                      64, &at, &test->wait);
        if (status != CN_OK) {
            printf("  step %u: status %u\n", *steps, status);
            return false;
        }
        if (!at.set) return true;
    }
    return false;
}

static void held_front_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static fmt_pref held[HELD], loose[FREE];
    for (uint32_t i = 0; i < HELD; i++) CN_CHECK(alloc_page(test, &held[i]) == CN_OK);
    bt_test_publish(test);
    const uint64_t view = buf_epoch(bt_test_pool(test), test->s.file.slot);
    bt_test_publish(test);
    for (uint32_t i = 0; i < FREE; i++) CN_CHECK(alloc_page(test, &loose[i]) == CN_OK);
    bt_test_publish(test);
    for (uint32_t i = 0; i < HELD; i++) CN_CHECK(free_page(test, held[i]) == CN_OK);
    bt_test_publish(test);
    for (uint32_t i = 0; i < FREE; i++) CN_CHECK(free_page(test, loose[i]) == CN_OK);
    publish_n(test, 3);
    uint32_t steps = 0;
    CN_CHECK(release_pass(test, &view, 1, &steps) && steps >= 2);
    for (uint32_t i = 0; i < HELD; i++) CN_CHECK(freed_has(test, held[i].page_id));
    for (uint32_t i = 0; i < FREE; i++) CN_CHECK(!freed_has(test, loose[i].page_id));
    CN_CHECK(release_pass(test, nullptr, 0, &steps));
    for (uint32_t i = 0; i < HELD; i++) CN_CHECK(!freed_has(test, held[i].page_id));
}

/* 70 freed runs that a view still reads, in front of 10 that no view reads. A pass of 64-row steps goes on past the
 * held rows and releases the 10. Once the view is gone, the next pass releases the 70. */
CN_TEST(u_sm_release_held_front)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, held_front_body, test));
    bt_test_stop(test);
}

enum : uint32_t { SPREAD = 1500 };

static void merges_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static fmt_pref pages[SPREAD];
    for (uint32_t i = 0; i < SPREAD; i++) CN_CHECK(alloc_page(test, &pages[i]) == CN_OK);
    bt_test_publish(test);
    for (uint32_t i = 0; i < SPREAD; i++) CN_CHECK(free_page(test, pages[i]) == CN_OK);
    const uint64_t full = atomic_load_explicit(&test->meta.tree.n_pages, memory_order_relaxed);
    publish_n(test, 3);
    CN_CHECK(release_all(test, nullptr, 0) == CN_OK);
    CN_CHECK(!freed_has(test, pages[0].page_id) && !freed_has(test, pages[SPREAD - 1].page_id));
    const uint64_t left = atomic_load_explicit(&test->meta.tree.n_pages, memory_order_relaxed);
    if (left * 4 > full)
        printf("  %llu meta pages after the release, %llu before\n", (unsigned long long)left,
               (unsigned long long)full);
    CN_CHECK(left * 4 <= full);
}

/* 1,500 freed runs, each with its own row, are released. The leaves that their rows emptied merge as the rows go, so
 * the meta tree shrinks back and no seek across the released keys walks empty leaves. */
CN_TEST(u_sm_release_merges)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, merges_body, test));
    bt_test_stop(test);
}

/* A tree of small large values freed whole in one step: the pending buffer flushes as it goes, and every value gets
 * one KS_FREED row. */
static void pending_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct lob_writer writer;
    static struct bt_free_plan plan;
    static uint8_t bytes[FMT_INLINE_VALUE_MAX];
    uint8_t kbuf[KEY_BYTES];
    const uint32_t n = 1200;
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    uint64_t owner = bt_test_owner(test);
    const struct lob_target target = {&test->ctx, &test->meta, test->s.sm, owner, test->s.file.slot};
    for (uint32_t i = 0; i < n; i++) {
        lob_loc loc;
        memset(bytes, (int)i, sizeof bytes);
        CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_STRING) == CN_OK);
        CN_CHECK(lob_write(&writer, (cn_slice){bytes, sizeof bytes}) == CN_OK && lob_write_end(&writer, &loc) == CN_OK);
        uint8_t val[32];
        base_wcursor out = {val, val + 32};
        CN_CHECK(fmt_lob_encode(&loc.lob, &out));
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, i, 0, 0), (cn_slice){val, (uint64_t)(out.p - val)},
                             BT_PUT_LOB) == CN_OK);
    }
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    uint64_t rows = 0, lobs = 0;
    CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == 0);
    CN_CHECK(bt_free_tree_plan(&test->ctx, &tree, test->s.sm, 64, &plan) == CN_OK && plan.whole && plan.n_lobs == n);
    struct sm_edit *edit = &test->s.edit;
    bool done = false;
    CN_CHECK(bt_test_begin(test, edit, &tree, 4) == CN_OK);
    CN_CHECK(bt_test_end(test, edit,
                         bt_free_tree_step(bt_test_pool(test), test->s.sm, &test->meta, edit, &tree, &plan, &done)) ==
             CN_OK);
    bt_free_plan_drop(&plan);
    CN_CHECK(done && bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == n);
}

CN_TEST(u_sm_pending_bound)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, pending_body, test));
    bt_test_stop(test);
}

/* Writes page out, drops its frame, and flips one body byte on disk. */
static bool flip(struct bt_test *test, fmt_pref page)
{
    uint8_t *bytes = test->s.base.scratch;
    buf_pool *pool = bt_test_pool(test);
    bt_test_publish(test);
    if (buf_flush_gen(pool, test->s.file.slot, buf_epoch(pool, test->s.file.slot) - 1) != CN_OK ||
        !buf_test_evicts(pool, test->s.file.slot, page.page_id) ||
        buf_test_io(&test->s.base, test->s.file.file, OS_IO_READ, page.page_id, bytes) != CN_OK)
        return false;
    bytes[FMT_PAGE_SIZE - 7] ^= 0x10;
    return buf_test_io(&test->s.base, test->s.file.file, OS_IO_WRITE, page.page_id, bytes) == CN_OK;
}

static cn_status write_lob(struct bt_test *test, uint64_t owner, uint64_t len, lob_loc *out)
{
    static struct lob_writer writer;
    static uint8_t bytes[6000];
    const struct lob_target target = {&test->ctx, &test->meta, test->s.sm, owner, test->s.file.slot};
    CN_TRY(lob_write_begin(&writer, &target, FMT_TAG_STRING));
    CN_TRY(lob_write(&writer, (cn_slice){bytes, len}));
    return lob_write_end(&writer, out);
}

static void corruption_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static bt_cursor cur;
    static uint8_t buf[100];
    uint8_t kbuf[KEY_BYTES], vbuf[16];
    struct sm *map = test->s.sm;
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    cn_slice key = bt_test_key(kbuf, 1, 0, 0);
    CN_CHECK(bt_test_put(test, &tree, key, bt_test_val(vbuf, 1, 0, 16), BT_PUT_UPSERT) == CN_OK);
    uint64_t owner = bt_test_owner(test);
    lob_loc data, freed;
    CN_CHECK(write_lob(test, owner, 3000, &data) == CN_OK && data.lob.depth == 0);
    CN_CHECK(write_lob(test, owner, 6000, &freed) == CN_OK && freed.lob.depth == 1);
    // The second value goes into a tree, is published and then deleted, so its row is a freed large value.
    uint8_t val[32];
    base_wcursor out = {val, val + 32};
    CN_CHECK(fmt_lob_encode(&freed.lob, &out));
    cn_slice lob_key = bt_test_key(kbuf + 16, 2, 0, 0);
    CN_CHECK(bt_test_put(test, &tree, lob_key, (cn_slice){val, (uint64_t)(out.p - val)}, BT_PUT_LOB) == CN_OK);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    CN_CHECK(bt_test_del(test, &tree, lob_key) == CN_OK);
    fmt_pref leaf = tree.ref.root;
    uint64_t records = sm_corruption_mark(map);
    // A leaf read from the current root.
    CN_CHECK(flip(test, leaf));
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), map, &tree, key, BT_GE) == CN_ERR_CORRUPT_PAGE);
    bt_cursor_close(&cur);
    CN_CHECK(sm_corruption_mark(map) == records + 1);
    // A large value's page.
    CN_CHECK(flip(test, data.lob.root));
    uint32_t n = 0;
    CN_CHECK(lob_read(bt_test_pool(test), map, &data, 0, buf, sizeof buf, &n) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(sm_corruption_mark(map) == records + 2);
    // The index page of a freed large value: the release skips it.
    CN_CHECK(flip(test, freed.lob.root));
    publish_n(test, 2);
    CN_CHECK(release_once(test, nullptr, 0) == CN_OK);
    uint64_t rows = 0, lobs = 0;
    CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == 1);
    CN_CHECK(sm_corruption_mark(map) == records + 3);
    // A KS_FREED row whose first write generation is past its epoch is kept and recorded, again beside the value.
    const uint64_t now = buf_epoch(bt_test_pool(test), test->s.file.slot);
    uint8_t bad_key[18] = {0x80, 0x04}, bad_val[40];
    for (uint32_t i = 0; i < 8; i++) {
        bad_key[2 + i] = (uint8_t)((now - 2) >> (56 - 8 * i));
        bad_key[10 + i] = 0xff;
    }
    const struct fmt_freed_row bad = {
        .kind = FMT_FREED_RUN, .start_page = leaf.page_id, .n_pages = 1, .write_gen = now - 1};
    base_wcursor bad_out = {bad_val, bad_val + sizeof bad_val};
    CN_CHECK(fmt_freed_row_encode(&bad, &bad_out));
    CN_CHECK(bt_test_put(test, &test->meta.tree, (cn_slice){bad_key, 18},
                         (cn_slice){bad_val, (uint64_t)(bad_out.p - bad_val)}, BT_PUT_UPSERT) == CN_OK);
    CN_CHECK(release_once(test, nullptr, 0) == CN_OK);
    CN_CHECK(freed_has(test, leaf.page_id) && sm_corruption_mark(map) == records + 5);
    // The first record stays, and the next root carries it.
    struct fmt_root root = {0};
    sm_capture(map, &root);
    CN_CHECK(root.corruption_page == leaf.page_id && sm_corruption_page(map) == leaf.page_id);
    // A full check that began before the last record does not clear it. One that began after it does.
    sm_corruption_clear(map, records);
    CN_CHECK(sm_corruption_page(map) == leaf.page_id);
    sm_corruption_clear(map, sm_corruption_mark(map));
    CN_CHECK(sm_corruption_page(map) == 0);
}

CN_TEST(u_tree_corruption_seen)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, corruption_body, test));
    bt_test_stop(test);
}

/* A two-level large value is released step by step under a meta tree of height 3 or more. Every pin that a step takes
 * stays below the cap that buf_fix traps on. */
static void pins_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct lob_writer writer;
    static uint8_t bytes[65536];
    uint8_t kbuf[KEY_BYTES];
    struct sm_edit *edit = &test->s.edit;
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    uint64_t owner = bt_test_owner(test);
    const struct lob_target target = {&test->ctx, &test->meta, test->s.sm, owner, test->s.file.slot};
    lob_loc loc;
    CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_STRING) == CN_OK);
    for (uint32_t i = 0; i < 16; i++) CN_CHECK(lob_write(&writer, (cn_slice){bytes, sizeof bytes}) == CN_OK);
    CN_CHECK(lob_write(&writer, (cn_slice){bytes, 1}) == CN_OK && lob_write_end(&writer, &loc) == CN_OK &&
             loc.lob.depth == 2);
    uint8_t val[32];
    base_wcursor out = {val, val + 32};
    CN_CHECK(fmt_lob_encode(&loc.lob, &out));
    cn_slice key = bt_test_key(kbuf, 1, 0, 0);
    CN_CHECK(bt_test_put(test, &tree, key, (cn_slice){val, 32}, BT_PUT_LOB) == CN_OK);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    CN_CHECK(bt_test_del(test, &tree, key) == CN_OK);
    const uint64_t lob_epoch = buf_epoch(bt_test_pool(test), test->s.file.slot);
    // Rows of a later epoch, for every other page of a run, grow the meta tree.
    bt_test_publish(test);
    for (uint32_t round = 0; round < 400 && test->meta.tree.ref.height < 3; round++) {
        uint64_t pages[64];
        CN_CHECK(bt_test_begin(test, edit, &test->meta.tree, 8) == CN_OK);
        for (uint32_t i = 0; i < 64; i++) pages[i] = sm_alloc(test->s.sm, edit, 0);
        CN_CHECK(bt_test_end(test, edit, CN_OK) == CN_OK);
        CN_CHECK(bt_test_begin(test, edit, &test->meta.tree, 32) == CN_OK);
        uint64_t gen = buf_epoch(bt_test_pool(test), test->s.file.slot);
        for (uint32_t i = 0; i < 64; i += 2) sm_free(edit, pages[i], 1, gen);
        CN_CHECK(bt_test_end(test, edit, CN_OK) == CN_OK);
    }
    CN_CHECK(test->meta.tree.ref.height >= 3);
    publish_n(test, 2);
    uint64_t free_before = test->s.sm->free_pages, rows = 0, lobs = 1;
    for (uint32_t step = 0; step < 40 && lobs > 0; step++) {
        CN_CHECK(bt_meta_release_from(&test->meta, test->s.sm, edit, lob_epoch, nullptr, 0, 1,
                                      &(struct bt_release_pos){0}, &test->wait) == CN_OK);
        CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK);
    }
    // 262 pages come back, less the meta copies that the steps made.
    CN_CHECK(lobs == 0 && test->s.sm->free_pages >= free_before + 240);
    CN_CHECK(bt_meta_freed_rows(&test->meta) == rows);
}

CN_TEST(u_tree_release_pins)
{
    struct bt_test *test = &meta_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, pins_body, test));
    bt_test_stop(test);
}
