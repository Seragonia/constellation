/* Failed and damaged reads under bt on os_sim: a read retried inside an edit, a second failure that halts writes, an
 * I/O error that records no corruption, and a freed large value whose index page cannot be read. */
#include "bt_test.h"
#include "os_sim.h"

enum : uint32_t { TREE_ID = 95, KEY_BYTES = 320 };

static struct bt_test faults_test;

static bool faults_start(void)
{
    os_sim_reset(1);
    return bt_test_start(&faults_test, 1, 0) == CN_OK;
}

static void read_fails(bool twice)
{
    uint64_t next = os_sim_calls(OS_SIM_CALL_READ) + 1;
    os_sim_fail_nth(OS_SIM_CALL_READ, next, OS_SIM_FAIL, CN_ERR_IO, false);
    if (twice) os_sim_fail_nth(OS_SIM_CALL_READ, next + 1, OS_SIM_FAIL, CN_ERR_IO, false);
}

static uint32_t rd16(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

static fmt_pref leaf_of(struct bt_test *test, const bt_tree *tree, cn_slice key)
{
    fmt_pref pref = tree->ref.root;
    for (uint32_t level = tree->ref.height - 1u; level > 0; level--) {
        buf_frame *frame = nullptr;
        if (buf_fix(bt_test_pool(test), test->s.file.slot, pref, FMT_PAGE_INNER, tree->tree_id, BUF_SHARED, &frame) !=
            CN_OK)
            return (fmt_pref){0};
        const uint8_t *page = buf_data(frame);
        for (uint32_t i = 0; i < rd16(page + 28); i++) {
            struct fmt_inner_cell cell;
            base_cursor cur = {page + rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
            if (!fmt_inner_cell_decode(&cur, &cell)) break;
            size_t len = cell.key.len < key.len ? cell.key.len : key.len;
            int cmp = len == 0 ? 0 : memcmp(cell.key.ptr, key.ptr, len);
            if (i == 0 || cmp < 0 || (cmp == 0 && cell.key.len <= key.len)) pref = cell.child;
        }
        buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
    }
    return pref;
}

static bool evict(struct bt_test *test, fmt_pref page)
{
    buf_pool *pool = bt_test_pool(test);
    bt_test_publish(test);
    return buf_flush_gen(pool, test->s.file.slot, buf_epoch(pool, test->s.file.slot) - 1) == CN_OK &&
           buf_test_evicts(pool, test->s.file.slot, page.page_id);
}

static bool value_is(struct bt_test *test, const bt_tree *tree, cn_slice key, cn_slice want)
{
    static bt_cursor cur;
    cn_slice got_key, val;
    bool lob = false;
    bool ok = bt_seek(&cur, bt_test_pool(test), test->s.sm, tree, key, BT_GE) == CN_OK &&
              bt_entry(&cur, &got_key, &val, &lob) == CN_OK && got_key.len == key.len &&
              memcmp(got_key.ptr, key.ptr, key.len) == 0 && val.len == want.len &&
              memcmp(val.ptr, want.ptr, want.len) == 0;
    bt_cursor_close(&cur);
    return ok;
}

static void tree_fill(struct bt_test *test, bt_tree *tree, int *failed)
{
    static uint8_t kbuf[KEY_BYTES], vbuf[400];
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(tree, &empty, TREE_ID, 0);
    for (uint64_t id = 0; id < 400; id++)
        CN_CHECK(bt_test_put(test, tree, bt_test_key(kbuf, id, 300, 0), bt_test_val(vbuf, id, 0, 400), BT_PUT_UPSERT) ==
                 CN_OK);
    CN_CHECK(tree->ref.height >= 3);
}

/* One edit puts key first, then key second, whose leaf is not resident and whose read fails once or twice. */
static cn_status edit_two_puts(struct bt_test *test, bt_tree *tree, uint64_t first, uint64_t second, cn_status error,
                               bool twice)
{
    static uint8_t key_first[KEY_BYTES], key_second[KEY_BYTES], vbuf[400];
    cn_slice key_b = bt_test_key(key_second, second, 300, 0);
    if (!evict(test, leaf_of(test, tree, key_b))) return CN_ERR_ARGUMENT;
    struct sm_edit *edit = &test->s.edit;
    CN_TRY(bt_test_begin(test, edit, tree, 2));
    cn_status status = bt_put(bt_test_pool(test), test->s.sm, edit, tree, bt_test_key(key_first, first, 300, 0),
                              bt_test_val(vbuf, first, 1, 400), BT_PUT_UPSERT, nullptr);
    if (error == CN_ERR_IO)
        read_fails(twice);
    else
        os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 1, OS_SIM_FAIL, error, false);
    if (status == CN_OK)
        status = bt_put(bt_test_pool(test), test->s.sm, edit, tree, key_b, bt_test_val(vbuf, second, 1, 400),
                        BT_PUT_UPSERT, nullptr);
    return bt_test_end(test, edit, status);
}

static void read_retry_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES], vbuf[400];
    bt_tree tree;
    tree_fill(test, &tree, failed);
    if (*failed) return;
    // A frame shortage restarts the descent, even after the first page change.
    CN_CHECK(edit_two_puts(test, &tree, 5, 350, CN_ERR_NO_FRAME, false) == CN_OK);
    CN_CHECK(value_is(test, &tree, bt_test_key(kbuf, 350, 300, 0), bt_test_val(vbuf, 350, 1, 400)));
    // Once: the edit reads the leaf again and completes, and writes go on.
    CN_CHECK(edit_two_puts(test, &tree, 10, 300, CN_ERR_IO, false) == CN_OK);
    CN_CHECK(value_is(test, &tree, bt_test_key(kbuf, 300, 300, 0), bt_test_val(vbuf, 300, 1, 400)));
    bt_test_publish(test);
    CN_CHECK(buf_flush_gen(bt_test_pool(test), test->s.file.slot,
                           buf_epoch(bt_test_pool(test), test->s.file.slot) - 1) == CN_OK);
    // Twice: the edit fails after its first change and halts the writes of the file with the status of the read.
    CN_CHECK(edit_two_puts(test, &tree, 20, 200, CN_ERR_IO, true) == CN_ERR_IO);
    bt_test_publish(test);
    CN_CHECK(buf_flush_gen(bt_test_pool(test), test->s.file.slot,
                           buf_epoch(bt_test_pool(test), test->s.file.slot) - 1) == CN_ERR_IO);
}

CN_TEST(f_edit_read_retry)
{
    CN_CHECK(faults_start());
    CN_CHECK(buf_test_run(&faults_test.s.base, 1, read_retry_body, &faults_test));
    bt_test_stop(&faults_test);
}

/* Only dirty frames are left when the first splice needs its root under the tree latch. */
static void splice_frame_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static buf_frame *held[4096];
    buf_pool *pool = bt_test_pool(test);
    bt_tree tree;
    bt_tree_init(&tree, &(struct fmt_tree_ref){.leaf_kind = FMT_PAGE_LEAF_SLOTTED}, TREE_ID, 0);
    uint8_t byte = 1;
    cn_slice key = {&byte, 1};
    CN_CHECK(bt_test_put(test, &tree, key, key, BT_PUT_UPSERT) == CN_OK);
    struct fmt_inner_cell cell = {.child = tree.ref.root, .rows = 1};
    struct sm_edit *edit = &test->s.edit;
    CN_CHECK(bt_test_begin(test, edit, &tree, 1) == CN_OK);
    mem_account ballast = 0;
    CN_CHECK(mem_account_open(test->s.base.runtime, 1, UINT32_MAX, &ballast) == CN_OK);
    uint32_t n = 0;
    while (n < 4096 && buf_frame_take(pool, false, BUF_LIST_CACHE, &held[n]) == CN_OK) n++;
    cn_status status = bt_splice(pool, test->s.sm, edit, &tree, (cn_slice){0}, (cn_slice){0}, &cell, 1);
    uint32_t taken = n;
    while (n > 0) buf_frame_free(pool, held[--n]);
    mem_account_close(test->s.base.runtime, ballast);
    CN_CHECK(bt_test_end(test, edit, status) == CN_OK && taken < 4096);
    CN_CHECK(tree.ref.height == 2 && value_is(test, &tree, key, key));
}

CN_TEST(f_splice_root_frame)
{
    CN_CHECK(faults_start());
    CN_CHECK(buf_test_run(&faults_test.s.base, 1, splice_frame_body, &faults_test));
    bt_test_stop(&faults_test);
}

static void io_error_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES];
    static bt_cursor cur;
    bt_tree tree;
    tree_fill(test, &tree, failed);
    if (*failed) return;
    cn_slice key = bt_test_key(kbuf, 123, 300, 0);
    uint64_t records = sm_corruption_mark(test->s.sm);
    // A failed read, a short one and an empty one are I/O errors, never corruption.
    static const enum os_sim_fault kinds[] = {OS_SIM_FAIL, OS_SIM_SHORT, OS_SIM_ZERO};
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(evict(test, leaf_of(test, &tree, key)));
        os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 1, kinds[i], CN_ERR_IO, false);
        cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, key, BT_GE);
        bt_cursor_close(&cur);
        CN_CHECK(status == CN_ERR_IO && sm_corruption_mark(test->s.sm) == records);
        CN_CHECK(sm_corruption_page(test->s.sm) == 0);
    }
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, key, BT_GE) == CN_OK);
    bt_cursor_close(&cur);
    // A flipped temp page fails the read and records nothing: the record names only database pages.
    static struct lob_writer writer;
    static uint8_t bytes[3000];
    const struct lob_target target = {.ctx = &test->ctx};
    lob_loc loc;
    CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_BYTES) == CN_OK);
    CN_CHECK(lob_write(&writer, (cn_slice){bytes, sizeof bytes}) == CN_OK && lob_write_end(&writer, &loc) == CN_OK);
    bool evicted = false;
    for (uint32_t i = 0; i < 16 && !evicted; i++) {
        buf_clean_step(bt_test_pool(test), 64);
        evicted = buf_test_evicts(bt_test_pool(test), loc.file, loc.lob.root.page_id);
    }
    CN_CHECK(evicted);
    os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 1, OS_SIM_FLIP, CN_OK, false);
    uint32_t n = 0;
    CN_CHECK(lob_read(bt_test_pool(test), test->s.sm, &loc, 0, bytes, 100, &n) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(sm_corruption_mark(test->s.sm) == records && sm_corruption_page(test->s.sm) == 0);
    lob_drop_temp(&test->ctx, &loc);
}

CN_TEST(u_tree_corruption_seen)
{
    CN_CHECK(faults_start());
    CN_CHECK(buf_test_run(&faults_test.s.base, 1, io_error_body, &faults_test));
    bt_test_stop(&faults_test);
}

static cn_status release_once(struct bt_test *test)
{
    uint64_t epoch = buf_epoch(bt_test_pool(test), test->s.file.slot);
    return bt_meta_release_from(&test->meta, test->s.sm, &test->s.edit, epoch - 2, nullptr, 0, 64,
                                &(struct bt_release_pos){0}, &test->wait);
}

static void lob_fail_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct lob_writer writer;
    static uint8_t bytes[6000], kbuf[KEY_BYTES];
    buf_pool *pool = bt_test_pool(test);
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    // A two-level large value is put in a tree, published and deleted. Its KS_FREED row names it whole.
    uint64_t owner = bt_test_owner(test);
    const struct lob_target target = {&test->ctx, &test->meta, test->s.sm, owner, test->s.file.slot};
    lob_loc loc;
    CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_STRING) == CN_OK);
    CN_CHECK(lob_write(&writer, (cn_slice){bytes, sizeof bytes}) == CN_OK);
    CN_CHECK(lob_write_end(&writer, &loc) == CN_OK && loc.lob.depth == 1);
    uint8_t val[32];
    base_wcursor out = {val, val + sizeof val};
    CN_CHECK(fmt_lob_encode(&loc.lob, &out));
    cn_slice key = bt_test_key(kbuf, 1, 0, 0);
    CN_CHECK(bt_test_put(test, &tree, key, (cn_slice){val, (uint64_t)(out.p - val)}, BT_PUT_LOB) == CN_OK);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    CN_CHECK(bt_test_del(test, &tree, key) == CN_OK);
    // Pages copied beside it in a later epoch, which are released while the value is not.
    for (uint32_t id = 2; id < 40; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 0, 0), (cn_slice){bytes, 900}, BT_PUT_UPSERT) == CN_OK);
    bt_test_publish(test);
    for (uint32_t id = 2; id < 40; id++) CN_CHECK(bt_test_del(test, &tree, bt_test_key(kbuf, id, 0, 0)) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) bt_test_publish(test);
    CN_CHECK(buf_flush_gen(pool, test->s.file.slot, buf_epoch(pool, test->s.file.slot) - 1) == CN_OK);
    uint64_t rows = 0, lobs = 0, records = sm_corruption_mark(test->s.sm);
    CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == 1 && rows > 1);
    // The index page fails to read once, then reads flipped. Each step skips the value without halting.
    CN_CHECK(buf_test_evicts(pool, test->s.file.slot, loc.lob.root.page_id));
    read_fails(false);
    CN_CHECK(release_once(test) == CN_OK);
    uint64_t left = 0;
    CN_CHECK(bt_test_freed(test, &left, &lobs) == CN_OK && lobs == 1 && left < rows);
    CN_CHECK(sm_corruption_mark(test->s.sm) == records);
    os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 1, OS_SIM_FLIP, CN_OK, false);
    (void)buf_test_evicts(pool, test->s.file.slot, loc.lob.root.page_id);
    CN_CHECK(release_once(test) == CN_OK);
    CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == 1);
    CN_CHECK(sm_corruption_mark(test->s.sm) == records + 1);
    (void)buf_test_evicts(pool, test->s.file.slot, loc.lob.root.page_id);
    bt_test_publish(test);
    CN_CHECK(bt_test_release(test) == CN_OK);
    CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == 0);
    CN_CHECK(buf_flush_gen(pool, test->s.file.slot, buf_epoch(pool, test->s.file.slot) - 1) == CN_OK);
}

CN_TEST(f_sm_release_lob_read_fail)
{
    CN_CHECK(faults_start());
    CN_CHECK(buf_test_run(&faults_test.s.base, 1, lob_fail_body, &faults_test));
    bt_test_stop(&faults_test);
}
