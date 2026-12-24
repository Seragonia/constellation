/* The structure walk of one tree: clean trees of three heights, resumable calls, and one fault at a time (a flipped
 * byte, swapped entries with the checksum resealed, a separator that excludes its child's keys, wrong counts in the
 * reference). */
#include "bt_test.h"

enum : uint32_t { CHECK_SMALL = 40, CHECK_MID = 300, CHECK_DEEP = 1500, CHECK_TREE_ID = 201, CHECK_SEEN = 64 };
enum : uint32_t { CHECK_SLOTS_AT = 34, CHECK_INNER_CELL_KEY_AT = 28, CHECK_INNER_SLOTS_AT = 32 };

static struct bt_test check_test;
static struct bt_check walk_state;

struct seen_problem {
    uint8_t kind, level;
    uint64_t page;
    cn_status status;
    uint64_t expected, found;
};
static struct seen_problem seen[CHECK_SEEN];
static uint32_t n_seen, n_visit;
static bool pause_sink;
static uint16_t walk_keyspace; /* the packed keyspace of the walked tree, 0 for a slotted one */

static cn_status check_sink(void *ctx, const struct bt_check_problem *problem)
{
    (void)ctx;
    if (n_seen < CHECK_SEEN) {
        seen[n_seen] = (struct seen_problem){.kind = problem->kind,
                                             .level = problem->level,
                                             .page = problem->page,
                                             .status = problem->status,
                                             .expected = problem->expected,
                                             .found = problem->found};
    }
    n_seen++;
    return pause_sink ? CN_PENDING : CN_OK;
}

static cn_status check_visit(void *ctx, uint64_t page, uint32_t tree_id)
{
    (void)ctx;
    (void)page;
    (void)tree_id;
    n_visit++;
    return CN_OK;
}

/* Walks the tree in calls of budget pages each until it is done. */
static cn_status walk(struct bt_test *test, const struct fmt_tree_ref *ref, uint32_t budget)
{
    n_seen = n_visit = 0;
    memset(&walk_state, 0, sizeof walk_state);
    bool done = false;
    cn_status status = CN_OK;
    while (!done && (status == CN_OK || status == CN_PENDING))
        status = bt_check_tree(bt_test_pool(test), test->s.sm, ref, CHECK_TREE_ID, walk_keyspace, budget, &walk_state,
                               check_visit, check_sink, nullptr, &done);
    return status;
}

static bool seen_is(uint32_t i, uint8_t kind, uint64_t page)
{
    return i < n_seen && i < CHECK_SEEN && seen[i].kind == kind && seen[i].page == page;
}

static cn_status put_keys(struct bt_test *test, bt_tree *tree, uint32_t n, uint32_t val_len)
{
    uint8_t kbuf[64], vbuf[1200];
    for (uint32_t id = 0; id < n; id++) {
        cn_status status =
            bt_test_put(test, tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, val_len), BT_PUT_UPSERT);
        if (status != CN_OK) return status;
    }
    return CN_OK;
}

static cn_status build(struct bt_test *test, bt_tree *tree, uint32_t n, uint32_t val_len)
{
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(tree, &empty, CHECK_TREE_ID, 0);
    return put_keys(test, tree, n, val_len);
}

/* The leaf that holds the entry at id, found by a cursor. */
static uint64_t leaf_of(struct bt_test *test, const bt_tree *tree, uint64_t id)
{
    static bt_cursor cur;
    uint8_t kbuf[64];
    uint64_t leaf = 0;
    if (bt_seek(&cur, bt_test_pool(test), test->s.sm, tree, bt_test_key(kbuf, id, 0, 0), BT_GE) == CN_OK)
        leaf = bt_cursor_leaf(&cur);
    bt_cursor_close(&cur);
    return leaf;
}

/* Writes page out, drops its frame, and reads it back to edit. change edits the bytes, then the page is written,
 * resealed when reseal is set and as edited otherwise. */
static bool edit_page(struct bt_test *test, uint64_t page, bool reseal, void (*change)(uint8_t *bytes))
{
    uint8_t *bytes = test->s.base.scratch;
    buf_pool *pool = bt_test_pool(test);
    bt_test_publish(test);
    if (buf_flush_gen(pool, test->s.file.slot, buf_epoch(pool, test->s.file.slot) - 1) != CN_OK ||
        !buf_test_evicts(pool, test->s.file.slot, page) ||
        buf_test_io(&test->s.base, test->s.file.file, OS_IO_READ, page, bytes) != CN_OK)
        return false;
    change(bytes);
    if (reseal) fmt_page_seal(bytes, FMT_PAGE_SIZE, BUF_TEST_SEED);
    return buf_test_io(&test->s.base, test->s.file.file, OS_IO_WRITE, page, bytes) == CN_OK;
}

static void flip_body_byte(uint8_t *bytes)
{
    bytes[FMT_PAGE_SIZE - 7] ^= 0x10;
}

static void swap_first_entries(uint8_t *bytes)
{
    const uint32_t a = CHECK_SLOTS_AT, b = CHECK_SLOTS_AT + 2;
    const uint8_t lo = bytes[a], hi = bytes[a + 1];
    bytes[a] = bytes[b];
    bytes[a + 1] = bytes[b + 1];
    bytes[b] = lo;
    bytes[b + 1] = hi;
}

/* The last separator of an inner page becomes 0xFF bytes of the same length, so every key of its child falls below
 * it. */
static void raise_last_separator(uint8_t *bytes)
{
    const uint32_t n = (uint32_t)bytes[28] | (uint32_t)bytes[29] << 8;
    const uint32_t off = (uint32_t)bytes[CHECK_INNER_SLOTS_AT + 2 * (n - 1)] |
                         (uint32_t)bytes[CHECK_INNER_SLOTS_AT + 2 * (n - 1) + 1] << 8;
    const uint32_t len = (uint32_t)bytes[off] | (uint32_t)bytes[off + 1] << 8;
    memset(bytes + off + CHECK_INNER_CELL_KEY_AT, 0xFF, len);
}

static cn_status clean_body(struct bt_test *test, uint32_t n, uint32_t val_len, struct fmt_tree_ref *ref)
{
    bt_tree tree;
    CN_TRY(build(test, &tree, n, val_len));
    *ref = bt_tree_ref(&tree);
    CN_TRY(walk(test, ref, 5));
    return n_seen == 0 && n_visit == ref->n_pages ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

static void clean_trees_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    struct fmt_tree_ref ref;
    CN_CHECK(clean_body(test, CHECK_SMALL, 8, &ref) == CN_OK && ref.height == 1);
    CN_CHECK(clean_body(test, CHECK_MID, 16, &ref) == CN_OK && ref.height == 2);
    CN_CHECK(clean_body(test, CHECK_DEEP, 600, &ref) == CN_OK && ref.height >= 3);
}

CN_TEST(u_bt_check_clean)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, clean_trees_body, test));
    bt_test_stop(test);
}

static void empty_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    CN_CHECK(walk(test, &empty, 1) == CN_OK && n_seen == 0 && n_visit == 0);
}

CN_TEST(u_bt_check_empty)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, empty_body, test));
    bt_test_stop(test);
}

/* A walk in calls of one page, paused every other problem, reports the same problems as one whole call, in the same
 * order. */
static void resume_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    bt_tree tree;
    CN_CHECK(build(test, &tree, CHECK_MID, 16) == CN_OK);
    struct fmt_tree_ref ref = bt_tree_ref(&tree);
    const uint64_t leaf = leaf_of(test, &tree, 0);
    CN_CHECK(edit_page(test, leaf, true, swap_first_entries));
    CN_CHECK(walk(test, &ref, UINT32_MAX) == CN_OK && n_seen == 1);
    const uint32_t whole_visits = n_visit;
    pause_sink = true;
    CN_CHECK(walk(test, &ref, 1) == CN_OK && n_seen == 1 && n_visit == whole_visits);
    pause_sink = false;
}

CN_TEST(u_bt_check_resume)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, resume_body, test));
    bt_test_stop(test);
}

static void checksum_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    bt_tree tree;
    CN_CHECK(build(test, &tree, CHECK_MID, 16) == CN_OK);
    struct fmt_tree_ref ref = bt_tree_ref(&tree);
    const uint64_t leaf = leaf_of(test, &tree, 0);
    CN_CHECK(edit_page(test, leaf, false, flip_body_byte));
    CN_CHECK(walk(test, &ref, 5) == CN_OK);
    CN_CHECK(n_seen == 1 && seen_is(0, BT_CHECK_CORRUPT, leaf) && seen[0].status == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(n_visit == ref.n_pages);
}

CN_TEST(u_bt_check_checksum)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, checksum_body, test));
    bt_test_stop(test);
}

static void order_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    bt_tree tree;
    CN_CHECK(build(test, &tree, CHECK_MID, 16) == CN_OK);
    struct fmt_tree_ref ref = bt_tree_ref(&tree);
    const uint64_t leaf = leaf_of(test, &tree, 0);
    CN_CHECK(edit_page(test, leaf, true, swap_first_entries));
    CN_CHECK(walk(test, &ref, 5) == CN_OK);
    CN_CHECK(n_seen == 1 && seen_is(0, BT_CHECK_ORDER, leaf));
}

CN_TEST(u_bt_check_order)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, order_body, test));
    bt_test_stop(test);
}

static void separator_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    bt_tree tree;
    CN_CHECK(build(test, &tree, CHECK_MID, 16) == CN_OK);
    struct fmt_tree_ref ref = bt_tree_ref(&tree);
    const uint64_t last = leaf_of(test, &tree, CHECK_MID - 1);
    CN_CHECK(last != 0 && last != ref.root.page_id);
    CN_CHECK(edit_page(test, ref.root.page_id, true, raise_last_separator));
    CN_CHECK(walk(test, &ref, 5) == CN_OK && n_visit == ref.n_pages);
    CN_CHECK(n_seen > 0 && n_seen < CHECK_MID);
    for (uint32_t i = 0; i < n_seen && i < CHECK_SEEN; i++) CN_CHECK(seen_is(i, BT_CHECK_BOUND, last));
}

CN_TEST(u_bt_check_separator)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, separator_body, test));
    bt_test_stop(test);
}

static void counts_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    bt_tree tree;
    CN_CHECK(build(test, &tree, CHECK_MID, 16) == CN_OK);
    struct fmt_tree_ref ref = bt_tree_ref(&tree);
    struct fmt_tree_ref wrong = ref;
    wrong.n_entries++;
    CN_CHECK(walk(test, &wrong, 5) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == BT_CHECK_COUNT && seen[0].expected == CHECK_MID + 1 &&
             seen[0].found == CHECK_MID);
    wrong = ref;
    wrong.n_pages += 2;
    CN_CHECK(walk(test, &wrong, 5) == CN_OK);
    CN_CHECK(n_seen == 1 && seen[0].kind == BT_CHECK_PAGES && seen[0].expected == ref.n_pages + 2);
    CN_CHECK(walk(test, &ref, 5) == CN_OK && n_seen == 0);
}

CN_TEST(u_bt_check_counts)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, counts_body, test));
    bt_test_stop(test);
}

static cn_status write_value(struct bt_test *test, uint64_t owner, uint64_t len, lob_loc *out)
{
    static struct lob_writer writer;
    static uint8_t bytes[6000];
    const struct lob_target target = {&test->ctx, &test->meta, test->s.sm, owner, test->s.file.slot};
    CN_TRY(lob_write_begin(&writer, &target, FMT_TAG_STRING));
    CN_TRY(lob_write(&writer, (cn_slice){bytes, len}));
    return lob_write_end(&writer, out);
}

/* A tree whose one entry is a large value of depth 1 (an index page and two data pages), then one of depth 0. */
static void lobs_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    bt_tree tree;
    CN_CHECK(build(test, &tree, 3, 16) == CN_OK);
    const uint64_t owner = bt_test_owner(test);
    lob_loc deep, flat;
    CN_CHECK(write_value(test, owner, 6000, &deep) == CN_OK && deep.lob.depth == 1);
    CN_CHECK(write_value(test, owner, 3000, &flat) == CN_OK && flat.lob.depth == 0);
    uint8_t val[32], kbuf[64];
    base_wcursor out = {val, val + 32};
    CN_CHECK(fmt_lob_encode(&deep.lob, &out));
    CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, 10, 0, 0), (cn_slice){val, (uint64_t)(out.p - val)},
                         BT_PUT_LOB) == CN_OK);
    out = (base_wcursor){val, val + 32};
    CN_CHECK(fmt_lob_encode(&flat.lob, &out));
    CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, 11, 0, 0), (cn_slice){val, (uint64_t)(out.p - val)},
                         BT_PUT_LOB) == CN_OK);
    struct fmt_tree_ref ref = bt_tree_ref(&tree);
    CN_CHECK(walk(test, &ref, 4) == CN_OK && n_seen == 0);
    CN_CHECK(n_visit == ref.n_pages + 3 + 1);
    CN_CHECK(edit_page(test, deep.lob.root.page_id, false, flip_body_byte));
    CN_CHECK(walk(test, &ref, 4) == CN_OK && n_seen == 1 && seen_is(0, BT_CHECK_CORRUPT, deep.lob.root.page_id));
    CN_CHECK(edit_page(test, flat.lob.root.page_id, false, flip_body_byte));
    CN_CHECK(walk(test, &ref, 4) == CN_OK && n_seen == 2 && seen_is(1, BT_CHECK_CORRUPT, flat.lob.root.page_id));
}

CN_TEST(u_bt_check_lobs)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, lobs_body, test));
    bt_test_stop(test);
}

/* A packed tree of 300 rows, where rows 5 and 150 are references to a large value of depth 1 and to one of depth 0. */
static void packed_lobs_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static struct fmt_block block;
    const uint64_t owner = bt_test_owner(test);
    lob_loc deep, flat;
    CN_CHECK(write_value(test, owner, 6000, &deep) == CN_OK && deep.lob.depth == 1);
    CN_CHECK(write_value(test, owner, 3000, &flat) == CN_OK && flat.lob.depth == 0);
    uint8_t refs[2][32];
    base_wcursor out = {refs[0], refs[0] + 32};
    CN_CHECK(fmt_lob_encode(&deep.lob, &out));
    out = (base_wcursor){refs[1], refs[1] + 32};
    CN_CHECK(fmt_lob_encode(&flat.lob, &out));
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_EPROP, FMT_PAGE_LEAF_PACKED, 2, 2,
                            CHECK_TREE_ID, false) == CN_OK);
    for (uint32_t first = 0; first < 300; first += 100) {
        memset(&block, 0, sizeof block);
        block.n_rows = 100;
        block.keyspace = FMT_KS_EPROP;
        block.arity = block.key_cols = 2;
        block.has_value = true;
        for (uint32_t row = 0; row < 100; row++) {
            const uint32_t id = first + row;
            block.columns[1][row] = id;
            const bool large = id == 5 || id == 150;
            block.values[row] = large ? (struct fmt_value_ref){{refs[id == 150], 32}, 0, FMT_TAG_LOB_REF}
                                      : (struct fmt_value_ref){{nullptr, 0}, id, FMT_TAG_INTEGER};
        }
        CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.n_entries == 300);
    struct fmt_tree_ref ref = bt_tree_ref(&tree);
    walk_keyspace = FMT_KS_EPROP;
    CN_CHECK(walk(test, &ref, 1) == CN_OK && n_seen == 0);
    CN_CHECK(n_visit == ref.n_pages + 3 + 1);
    CN_CHECK(edit_page(test, deep.lob.root.page_id, false, flip_body_byte));
    CN_CHECK(walk(test, &ref, 4) == CN_OK && n_seen == 1 && seen_is(0, BT_CHECK_CORRUPT, deep.lob.root.page_id));
    CN_CHECK(edit_page(test, flat.lob.root.page_id, false, flip_body_byte));
    CN_CHECK(walk(test, &ref, 4) == CN_OK && n_seen == 2 && seen_is(1, BT_CHECK_CORRUPT, flat.lob.root.page_id));
    walk_keyspace = 0;
}

CN_TEST(u_bt_check_packed_lobs)
{
    struct bt_test *test = &check_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, packed_lobs_body, test));
    bt_test_stop(test);
}
