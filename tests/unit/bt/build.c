/* Bulk builds, slotted and packed, read back and checked in full. Also leaves-only builds spliced into a tree, trees
 * freed from the left, and large values in the database and in the temp file. */
#include "bt_test.h"

enum : uint32_t { TREE_ID = 91, KEY_BYTES = 600 };

static struct bt_test build_test;

static uint32_t rd16(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

/* The leaves of a tree in key order, by a walk of copies. Calls leaf for each one with the size of the first cell of
 * its next sibling, or 0 for the last leaf. */
static uint8_t walk_copies[40][FMT_PAGE_SIZE];

struct leaves {
    uint64_t n;
    uint32_t not_full; /* leaves before the last that could take the next leaf's first entry */
    uint32_t min_children;
    uint8_t prev[FMT_PAGE_SIZE];
    bool have_prev;
    bool packed;
};

static uint32_t leaf_free(const uint8_t *page, bool packed)
{
    uint32_t n = rd16(page + 28);
    if (packed) return FMT_PAGE_SIZE - rd16(page + 30);
    uint32_t used = 34 + 2 * n;
    for (uint32_t i = 0; i < n; i++) {
        struct fmt_leaf_cell cell;
        base_cursor cur = {page + rd16(page + 34 + (size_t)2 * i), page + FMT_PAGE_SIZE};
        if (fmt_leaf_cell_decode(&cur, &cell)) used += 4 + (uint32_t)cell.key.len + (uint32_t)cell.value.len;
    }
    return FMT_PAGE_SIZE - used;
}

static uint32_t first_size(const uint8_t *page, bool packed)
{
    if (packed) return 4 + 12; /* a one-row block: its directory entry, two small LEB128s and two column bodies */
    struct fmt_leaf_cell cell;
    base_cursor cur = {page + rd16(page + 34), page + FMT_PAGE_SIZE};
    return fmt_leaf_cell_decode(&cur, &cell) ? 2 + 4 + (uint32_t)cell.key.len + (uint32_t)cell.value.len : 0;
}

static bool leaves_walk(struct bt_test *test, const bt_tree *tree, fmt_pref pref, uint32_t level, uint32_t height,
                        struct leaves *out)
{
    buf_frame *frame = nullptr;
    uint8_t type = level > 0 ? FMT_PAGE_INNER : tree->ref.leaf_kind;
    if (buf_fix(bt_test_pool(test), test->s.file.slot, pref, type, tree->tree_id, BUF_SHARED, &frame) != CN_OK)
        return false;
    uint8_t *page = walk_copies[level];
    memcpy(page, buf_data(frame), FMT_PAGE_SIZE);
    buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
    uint32_t n = rd16(page + 28);
    if (level == 0) {
        if (out->have_prev && leaf_free(out->prev, out->packed) >= first_size(page, out->packed)) out->not_full++;
        memcpy(out->prev, page, FMT_PAGE_SIZE);
        out->have_prev = true;
        out->n++;
        return true;
    }
    if (level + 1 < height && n < out->min_children) out->min_children = n;
    if (level + 1 == height && n < 2) return false;
    for (uint32_t i = 0; i < n; i++) {
        struct fmt_inner_cell cell;
        base_cursor cur = {page + rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
        // Entry 0 has an empty key (04-format.md).
        if (!fmt_inner_cell_decode(&cur, &cell) || (i == 0 && cell.key.len > 0)) return false;
        if (!leaves_walk(test, tree, cell.child, level - 1, height, out)) return false;
    }
    return true;
}

static bool leaves_of(struct bt_test *test, const bt_tree *tree, struct leaves *out)
{
    memset(out, 0, sizeof *out);
    out->min_children = UINT32_MAX;
    out->packed = tree->ref.leaf_kind == FMT_PAGE_LEAF_PACKED;
    return tree->ref.root.page_id == 0 ||
           leaves_walk(test, tree, tree->ref.root, tree->ref.height - 1u, tree->ref.height, out);
}

static struct leaves leaves_scratch;

enum : uint32_t { AHEAD_TEST_PAGES = 16 };

static uint32_t entry_len(uint64_t id)
{
    return (uint32_t)(id * 37 % 700);
}

static void build_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static bt_cursor cur;
    static uint8_t kbuf[KEY_BYTES], vbuf[1024];
    const uint32_t n = 20000;
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0, TREE_ID,
                            false) == CN_OK);
    for (uint64_t id = 0; id < n; id++)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, id % 5 == 0 ? 504 : 0),
                              bt_test_val(vbuf, id, 0, entry_len(id)), false) == CN_OK);
    CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, 5, 0, 0), bt_test_val(vbuf, 5, 0, 1), false) == CN_ERR_ARGUMENT);
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK);
    CN_CHECK(tree.ref.n_entries == n && atomic_load(&tree.n_entries) == n);
    struct leaves *lvs = &leaves_scratch;
    CN_CHECK(leaves_of(test, &tree, lvs) && lvs->not_full == 0 && lvs->min_children >= 3);
    CN_CHECK(lvs->n + 1 < tree.ref.n_pages && tree.ref.n_pages < lvs->n * 11 / 10 + 2);
    CN_CHECK(bt_test_rows(test, 0x8005, owner) > 0);
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){kbuf, 0}, BT_GE) == CN_OK);
    for (uint64_t id = 0; id < n; id++) {
        cn_slice key, val, got_key, got_val;
        bool lob = false;
        CN_CHECK(bt_entry(&cur, &key, &val, &lob) == CN_OK && !lob);
        got_key = bt_test_key(kbuf, id, 0, id % 5 == 0 ? 504 : 0);
        got_val = bt_test_val(vbuf, id, 0, entry_len(id));
        CN_CHECK(key.len == got_key.len && memcmp(key.ptr, got_key.ptr, got_key.len) == 0 && val.len == got_val.len);
        CN_CHECK(got_val.len == 0 || memcmp(val.ptr, got_val.ptr, got_val.len) == 0);
        CN_CHECK(bt_next(&cur) == (id + 1 < n ? CN_OK : CN_EOF));
    }
    bt_cursor_close(&cur);
    // A point write into the built tree splits a full leaf. Publication, then retirement, drops every staged row.
    CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, 77, 1, 0), bt_test_val(vbuf, 1, 0, 100), BT_PUT_UPSERT) ==
             CN_OK);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    CN_CHECK(bt_test_rows(test, 0x8005, owner) == 0 && bt_test_rows(test, 0x8007, owner) == 0);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner + 1, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0,
                            TREE_ID, false) == CN_OK);
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.root.page_id == 0 && tree.ref.n_entries == 0);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner + 2, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0,
                            TREE_ID, false) == CN_OK);
    for (uint64_t id = 0; id < 3; id++)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 10), false) == CN_OK);
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height == 1 && tree.ref.n_entries == 3);
}

static void label_block(struct fmt_block *block, uint64_t first, uint32_t rows)
{
    memset(block, 0, sizeof *block);
    block->n_rows = rows;
    block->keyspace = FMT_KS_LABEL;
    block->arity = 2;
    block->key_cols = 2;
    for (uint32_t row = 0; row < rows; row++) {
        uint64_t id = first + row;
        block->columns[0][row] = id / 5000;
        block->columns[1][row] = id * 3;
    }
}

static void packed_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static bt_cursor cur;
    static struct fmt_block block, out;
    const uint64_t n = 300000;
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_LABEL, FMT_PAGE_LEAF_PACKED, 2, 2,
                            TREE_ID, false) == CN_OK);
    for (uint64_t id = 0; id < n; id += 128) {
        label_block(&block, id, (uint32_t)(n - id < 128 ? n - id : 128));
        CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.n_entries == n);
    struct leaves *lvs = &leaves_scratch;
    CN_CHECK(leaves_of(test, &tree, lvs) && lvs->not_full == 0 && lvs->min_children >= 3);
    // Every row once, in order, block-by-block.
    uint8_t zero[16] = {0};
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){zero, 16}, BT_GE) == CN_OK);
    uint64_t id = 0;
    for (cn_status status = CN_OK; status == CN_OK; status = bt_next(&cur)) {
        CN_CHECK(bt_block(&cur, &out) == CN_OK);
        for (uint32_t row = 0; row < out.n_rows; row++, id++)
            CN_CHECK(out.columns[0][row] == id / 5000 && out.columns[1][row] == id * 3);
    }
    CN_CHECK(id == n);
    // A seek lands on the block that may hold the key.
    uint8_t key[16];
    uint64_t want = 123457;
    for (uint32_t i = 0; i < 8; i++) {
        key[i] = (uint8_t)((want / 5000) >> (56 - 8 * i));
        key[8 + i] = (uint8_t)((want * 3) >> (56 - 8 * i));
    }
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){key, 16}, BT_GE) == CN_OK);
    CN_CHECK(bt_block(&cur, &out) == CN_OK);
    bool found = false;
    for (uint32_t row = 0; row < out.n_rows; row++) found = found || out.columns[1][row] == want * 3;
    CN_CHECK(found);
    bt_cursor_close(&cur);
    // A block that is out of order, or of another keyspace, is refused.
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_LABEL, FMT_PAGE_LEAF_PACKED, 2, 2,
                            TREE_ID, false) == CN_OK);
    label_block(&block, 1000, 10);
    CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_OK);
    label_block(&block, 500, 10);
    CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_ERR_ARGUMENT);
    block.keyspace = FMT_KS_NODE;
    CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_ERR_ARGUMENT);
    bt_build_abort(&bld);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
}

/* A walk that copies its leaves and their parents stands on the same leaves, in the same order, as one that descends
 * for each leaf. The second column is random, so that the leaves need several parents. */
static void copied_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static bt_cursor cur, copied;
    static struct fmt_block block;
    static uint8_t pages[2][FMT_PAGE_SIZE];
    const uint64_t n = 128 * 1500;
    const uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_LABEL, FMT_PAGE_LEAF_PACKED, 2, 2,
                            TREE_ID, false) == CN_OK);
    for (uint64_t id = 0; id < n; id += 128) {
        label_block(&block, id, 128);
        for (uint32_t row = 0; row < 128; row++) {
            block.columns[0][row] = id + row;
            block.columns[1][row] = (id + row) * 0x9E3779B97F4A7C15u >> 8;
        }
        CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height >= 3);
    struct bt_copies copies = {.bytes = {pages[0], pages[0]}, .parent = pages[1]};
    const uint8_t zero[16] = {0};
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){zero, 16}, BT_GE) == CN_OK);
    CN_CHECK(bt_seek(&copied, bt_test_pool(test), test->s.sm, &tree, (cn_slice){zero, 16}, BT_GE) == CN_OK);
    uint64_t id = 0;
    for (cn_status status = CN_OK; status == CN_OK; status = bt_next(&copied)) {
        fmt_pref want_leaf, got_leaf;
        cn_slice want_upper, got_upper;
        bool want_last = false, got_last = false;
        // A release between step and decode must re-seek to this block, not to the last key from the descent.
        if (id == 2 * 128) atomic_fetch_add(&test->s.sm->release_gen, 1);
        CN_CHECK(bt_block_copy(&copied, &block, &copies, nullptr) == CN_OK);
        for (uint32_t row = 0; row < block.n_rows; row++, id++) CN_CHECK(block.columns[0][row] == id);
        CN_CHECK(bt_cursor_leaf_span(&cur, &want_leaf, &want_upper, &want_last) == CN_OK);
        CN_CHECK(bt_cursor_leaf_span(&copied, &got_leaf, &got_upper, &got_last) == CN_OK);
        CN_CHECK(want_leaf.page_id == got_leaf.page_id && want_last == got_last && want_upper.len == got_upper.len);
        CN_CHECK(want_upper.len == 0 || memcmp(want_upper.ptr, got_upper.ptr, want_upper.len) == 0);
        CN_CHECK(bt_next(&cur) == (id < n ? CN_OK : CN_EOF));
        if (id == 7 * 128) atomic_fetch_add(&test->s.sm->release_gen, 1);
    }
    CN_CHECK(id == n);
    bt_cursor_close(&cur);
    bt_cursor_close(&copied);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
}

CN_TEST(u_bt_walk_copied)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, copied_body, test));
    bt_test_stop(test);
}

static void check_signature(struct bt_test *test, uint16_t tag, int *failed)
{
    static struct bt_builder bld;
    static bt_cursor cur;
    static struct fmt_block block;
    uint64_t owner = bt_test_owner(test);
    const uint8_t arity = fmt_keyspace(tag)->arity;
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, tag, FMT_PAGE_LEAF_PACKED, arity, 4,
                            TREE_ID, false) == CN_OK);
    // Subject s has only the predicates 2s and 2s + 1, and spans a leaf or two.
    const uint64_t n = 200000;
    for (uint64_t id = 0; id < n; id += 100) {
        memset(&block, 0, sizeof block);
        block.n_rows = 100;
        block.keyspace = tag;
        block.arity = arity;
        block.key_cols = 4;
        for (uint32_t row = 0; row < 100; row++) {
            uint64_t i = id + row, sum = i / 20000;
            block.columns[0][row] = sum;
            block.columns[1][row] = 2 * sum + i % 20000 / 10000;
            block.columns[2][row] = i;
            block.columns[3][row] = 1;
        }
        CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height >= 2);
    uint8_t zero[32] = {0}, page[8];
    const uint64_t probe = 10;
    for (uint32_t i = 0; i < 8; i++) page[i] = (uint8_t)(probe >> (56 - 8 * i));
    const struct bt_pred pred = {.column = 1, .low = {page, 8}, .high = {page, 8}};
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){zero, 32}, BT_GE) == CN_OK);
    uint32_t skipped = 0, kept = 0;
    // NOLINTNEXTLINE(bugprone-infinite-loop): the increment's bt_next sets status
    for (cn_status status = CN_OK; status == CN_OK; status = bt_next(&cur)) {
        if (bt_skip_child(&cur, &pred)) {
            skipped++;
        } else {
            kept++;
        }
    }
    CN_CHECK(skipped > 0 && kept > 0);
    bt_cursor_close(&cur);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
}

static void skip_body(void *arg, uint32_t, int *failed)
{
    check_signature(arg, FMT_KS_SPOG, failed);
    check_signature(arg, FMT_KS_OUT, failed);
    check_signature(arg, FMT_KS_IN, failed);
}

/* KS_NPROP rows: property 0 has kind 1 row summaries, 1 kind 3, 2 both in turn; values and node ids equal the row id.
 */
static void nprop_block(struct fmt_block *block, struct fmt_summary *sums, uint64_t first, uint32_t rows)
{
    memset(block, 0, sizeof *block);
    block->n_rows = rows;
    block->keyspace = FMT_KS_NPROP;
    block->arity = 2;
    block->key_cols = 2;
    block->has_value = true;
    for (uint32_t row = 0; row < rows; row++) {
        uint64_t id = first + row, prop = id / 20000;
        block->columns[0][row] = prop;
        block->columns[1][row] = id;
        block->values[row] = (struct fmt_value_ref){{nullptr, 0}, id, FMT_TAG_INTEGER};
        bool prefix = prop == 1 || (prop == 2 && id % 2 == 1);
        sums[row] = (struct fmt_summary){.kind = prefix ? FMT_SUMMARY_PREFIX : FMT_SUMMARY_INT,
                                         .type_mask = FMT_CLASS_INTEGER,
                                         .min = id,
                                         .max = id};
    }
}

/* A probe for value v over the whole tree: the row that holds v is never skipped. */
static bool probe_value(struct bt_test *test, const bt_tree *tree, uint64_t want, uint16_t column, uint32_t *skipped)
{
    static bt_cursor cur;
    static struct fmt_block out;
    uint8_t zero[16] = {0}, bound[8];
    for (uint32_t i = 0; i < 8; i++) bound[i] = (uint8_t)(want >> (56 - 8 * i));
    const struct bt_pred pred = {.column = column, .low = {bound, 8}, .high = {bound, 8}};
    bool found = false;
    *skipped = 0;
    if (bt_seek(&cur, bt_test_pool(test), test->s.sm, tree, (cn_slice){zero, 16}, BT_GE) != CN_OK) return false;
    // NOLINTNEXTLINE(bugprone-infinite-loop): the increment's bt_next sets status
    for (cn_status status = CN_OK; status == CN_OK; status = bt_next(&cur)) {
        if (bt_skip_child(&cur, &pred)) {
            (*skipped)++;
            continue;
        }
        if (bt_block(&cur, &out) != CN_OK) return false;
        for (uint32_t row = 0; row < out.n_rows; row++) found = found || out.columns[1][row] == want;
    }
    bt_cursor_close(&cur);
    return found;
}

static void value_summary_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static struct fmt_block block;
    static struct fmt_summary sums[FMT_BLOCK_ROWS_MAX];
    const uint64_t n = 60000;
    uint64_t owner = bt_test_owner(test);
    // The caller's summaries are required for KS_NPROP and refused elsewhere, and must be of kinds 0 to 3 that encode.
    for (uint32_t bad = 0; bad < 4; bad++) {
        uint16_t keyspace = bad == 1 ? FMT_KS_LABEL : FMT_KS_NPROP;
        CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, keyspace, FMT_PAGE_LEAF_PACKED, 2, 2,
                                TREE_ID, false) == CN_OK);
        nprop_block(&block, sums, 0, 10);
        if (bad == 1) {
            label_block(&block, 0, 10);
        } else if (bad == 2) {
            sums[3].kind = FMT_SUMMARY_SIGNATURE;
        } else if (bad == 3) {
            sums[3].type_mask = 1u << 13;
        }
        CN_CHECK(bt_build_add_block(&bld, &block, bad == 0 ? nullptr : sums) == CN_ERR_ARGUMENT);
        bt_build_abort(&bld);
    }
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_NPROP, FMT_PAGE_LEAF_PACKED, 2, 2,
                            TREE_ID + 1, false) == CN_OK);
    for (uint64_t id = 0; id < n; id += 100) {
        nprop_block(&block, sums, id, 100);
        CN_CHECK(bt_build_add_block(&bld, &block, sums) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.n_entries == n && tree.ref.height >= 2);
    // Kind 3 skips every leaf of property 1 except the one that holds v, and skips nothing on another column.
    uint32_t skipped = 0;
    CN_CHECK(probe_value(test, &tree, 31234, 2, &skipped) && skipped > 0);
    uint32_t prop1_skips = skipped;
    CN_CHECK(probe_value(test, &tree, 31234, 1, &skipped) && skipped == 0);
    // Only the leaves of property 1 are skipped: the bounds of kind 1 are not read, and a leaf of both kinds has no
    // summary.
    CN_CHECK(probe_value(test, &tree, 5000, 2, &skipped) && skipped == prop1_skips + 1);
    CN_CHECK(probe_value(test, &tree, 45000, 2, &skipped) && skipped == prop1_skips + 1);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
}

CN_TEST(u_bt_value_summary)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, value_summary_body, test));
    bt_test_stop(test);
}

/* A freeze pending at the end of a build: the call made again after the wait returns the tree of the first. */
static void end_wait_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static uint8_t kbuf[KEY_BYTES], vbuf[1024];
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, bt_test_owner(test), 0, FMT_PAGE_LEAF_SLOTTED, 0,
                            0, TREE_ID, false) == CN_OK);
    for (uint64_t id = 0; id < 60; id++)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 200), false) == CN_OK);
    bt_tree tree;
    atomic_store(&test->s.gate.freeze_pending, 1);
    CN_CHECK(bt_build_end(&bld, &tree) == CN_WAIT && bld.wait.word == &test->s.gate.freeze_pending);
    atomic_store(&test->s.gate.freeze_pending, 0);
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height == 2 && tree.ref.n_entries == 60);
    static bt_cursor cur;
    uint32_t rows = 0;
    cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, bt_test_key(kbuf, 0, 0, 0), BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) rows++;
    bt_cursor_close(&cur);
    CN_CHECK(status == CN_EOF && rows == 60);
}

CN_TEST(u_bt_build_end_wait)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, end_wait_body, test));
    bt_test_stop(test);
}

/* The KS_STAGED runs of one build of owner: their count and their pages. */
static uint64_t staged_pages(struct bt_test *test, uint64_t owner, uint64_t build, uint64_t *runs)
{
    static bt_cursor cur;
    uint8_t prefix[18] = {0x80, 0x05};
    for (uint32_t i = 0; i < 8; i++) {
        prefix[2 + i] = (uint8_t)(owner >> (56 - 8 * i));
        prefix[10 + i] = (uint8_t)(build >> (56 - 8 * i));
    }
    uint64_t pages = 0;
    *runs = 0;
    cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, &test->meta.tree, (cn_slice){prefix, 18}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK || key.len != 26 || memcmp(key.ptr, prefix, 18) != 0) break;
        pages += (uint64_t)val.ptr[0] | (uint64_t)val.ptr[1] << 8;
        (*runs)++;
    }
    bt_cursor_close(&cur);
    return pages;
}

/* Two builds under one owner: reclaiming the aborted one frees its runs and leaves the other's tree whole. */
static void build_reclaim_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static uint8_t kbuf[KEY_BYTES], vbuf[1024];
    const uint32_t n = 3000;
    uint64_t owner = bt_test_owner(test);
    bt_tree kept;
    for (uint64_t build = 1; build <= 2; build++) {
        CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0,
                                TREE_ID, false) == CN_OK);
        bld.build = build;
        for (uint64_t id = 0; id < n; id++)
            CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, build, 600), false) ==
                     CN_OK);
        if (build == 1) {
            CN_CHECK(bt_build_end(&bld, &kept) == CN_OK && kept.ref.n_entries == n);
        } else {
            bt_build_abort(&bld);
        }
    }
    uint64_t runs_kept = 0, runs_gone = 0;
    uint64_t kept_pages = staged_pages(test, owner, 1, &runs_kept),
             gone_pages = staged_pages(test, owner, 2, &runs_gone);
    CN_CHECK(kept_pages > 0 && gone_pages > 0 && runs_gone > 1);
    bt_test_publish(test);
    uint64_t free_before = test->s.sm->free_pages;
    struct sch_wait_desc wait = {0};
    for (bool done = false; !done;)
        CN_CHECK(bt_meta_reclaim_build_step(&test->meta, test->s.sm, &test->s.edit, owner, 2, 4, &wait, &done) ==
                 CN_OK);
    uint64_t runs = 0, freed = test->s.sm->free_pages - free_before;
    CN_CHECK(staged_pages(test, owner, 2, &runs) == 0 && runs == 0);
    CN_CHECK(staged_pages(test, owner, 1, &runs) == kept_pages && runs == runs_kept);
    // The edit of each run may copy a meta path. No more than the build's pages come back.
    CN_CHECK(freed <= gone_pages && freed + runs_gone * (test->meta.tree.ref.height + 2) >= gone_pages);
    // New writes take the freed pages again, and the kept tree still reads back.
    bt_tree other;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&other, &empty, TREE_ID + 1, 0);
    for (uint64_t id = 0; id < gone_pages * 3; id++)
        CN_CHECK(bt_test_put(test, &other, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 9, 900), BT_PUT_UPSERT) ==
                 CN_OK);
    static bt_cursor cur;
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &kept, (cn_slice){kbuf, 0}, BT_GE) == CN_OK);
    for (uint64_t id = 0; id < n; id++) {
        cn_slice key, val;
        bool lob = false;
        cn_slice want = bt_test_val(vbuf, id, 1, 600);
        CN_CHECK(bt_entry(&cur, &key, &val, &lob) == CN_OK && val.len == want.len &&
                 memcmp(val.ptr, want.ptr, want.len) == 0);
        CN_CHECK(bt_next(&cur) == (id + 1 < n ? CN_OK : CN_EOF));
    }
    bt_cursor_close(&cur);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
}

/* A forward walk reads ahead from the second leaf it leaves: at each leaf that it enters after that, the next leaf of
 * the same parent is in the pool or being read before the cursor reaches it. Leaving a single leaf, or seeking, reads
 * nothing ahead. */
static void ahead_body(void *arg, uint32_t, int *failed)
{
    enum : uint32_t { LEAVES_MAX = 1024 };
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static bt_cursor cur;
    static uint8_t kbuf[KEY_BYTES], vbuf[1024];
    static uint64_t leaf[LEAVES_MAX];
    static bool last[LEAVES_MAX];
    const uint32_t n = 8000;
    buf_pool *pool = bt_test_pool(test);
    const uint8_t slot = test->s.file.slot;
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0, TREE_ID,
                            false) == CN_OK);
    for (uint64_t id = 0; id < n; id++)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 300), false) == CN_OK);
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height >= 3);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    bt_test_publish(test);
    CN_CHECK(buf_flush_gen(pool, slot, buf_epoch(pool, slot) - 1) == CN_OK);
    uint32_t n_leaves = 0;
    cn_status status = bt_seek(&cur, pool, test->s.sm, &tree, (cn_slice){kbuf, 0}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        const uint64_t here = bt_cursor_leaf(&cur);
        if (n_leaves != 0 && leaf[n_leaves - 1] == here) continue;
        fmt_pref pref;
        cn_slice upper;
        CN_CHECK(n_leaves < LEAVES_MAX && bt_cursor_leaf_span(&cur, &pref, &upper, &last[n_leaves]) == CN_OK);
        leaf[n_leaves++] = here;
    }
    bt_cursor_close(&cur);
    CN_CHECK(status == CN_EOF && n_leaves > 3 * AHEAD_TEST_PAGES && !last[1] && !last[2]);
    for (uint32_t i = 0; i < n_leaves; i++) CN_CHECK(buf_test_evicts(pool, slot, leaf[i]));
    uint32_t at = 0, ahead_seen = 0;
    uint64_t rows = 0;
    status = bt_seek(&cur, pool, test->s.sm, &tree, (cn_slice){kbuf, 0}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur), rows++) {
        if (bt_cursor_leaf(&cur) == leaf[at]) continue;
        at++;
        CN_CHECK(at < n_leaves && bt_cursor_leaf(&cur) == leaf[at]);
        if (at + 1 == n_leaves) continue;
        const bool present = buf_test_lookup(pool, slot, leaf[at + 1]) != nullptr;
        if (at == 1) CN_CHECK(!present);
        if (at >= 2 && !last[at]) CN_CHECK(present);
        ahead_seen += at >= 2 && present;
    }
    bt_cursor_close(&cur);
    CN_CHECK(status == CN_EOF && rows == n + 0u && ahead_seen > n_leaves / 2);
    // A seek into the middle reads only its own leaf.
    for (uint32_t i = 0; i < n_leaves; i++) CN_CHECK(buf_test_evicts(pool, slot, leaf[i]));
    CN_CHECK(bt_seek(&cur, pool, test->s.sm, &tree, bt_test_key(kbuf, n / 2, 0, 0), BT_GE) == CN_OK);
    uint32_t resident = 0;
    for (uint32_t i = 0; i < n_leaves; i++) resident += buf_test_lookup(pool, slot, leaf[i]) != nullptr;
    CN_CHECK(resident == 1);
    bt_cursor_close(&cur);
}

CN_TEST(u_bt_walk_reads_ahead)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, ahead_body, test));
    bt_test_stop(test);
}

CN_TEST(u_bt_build_reclaim_one)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, build_reclaim_body, test));
    bt_test_stop(test);
}

CN_TEST(u_bt_build_full)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, build_body, test));
    CN_CHECK(buf_test_run(&test->s.base, 1, packed_body, test));
    CN_CHECK(buf_test_run(&test->s.base, 1, skip_body, test));
    bt_test_stop(test);
}

static cn_slice root_key(struct bt_test *test, const bt_tree *tree, uint32_t idx, uint8_t *buf)
{
    buf_frame *frame = nullptr;
    if (buf_fix(bt_test_pool(test), test->s.file.slot, tree->ref.root, FMT_PAGE_INNER, tree->tree_id, BUF_SHARED,
                &frame) != CN_OK)
        return (cn_slice){buf, 0};
    const uint8_t *page = buf_data(frame);
    struct fmt_inner_cell cell = {0};
    base_cursor cur = {page + rd16(page + 32 + (size_t)2 * idx), page + FMT_PAGE_SIZE};
    bool decoded = fmt_inner_cell_decode(&cur, &cell);
    if (decoded) memcpy(buf, cell.key.ptr, cell.key.len);
    buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
    return (cn_slice){buf, decoded ? cell.key.len : 0};
}

static int key_order(cn_slice lhs, cn_slice rhs)
{
    size_t len = lhs.len < rhs.len ? lhs.len : rhs.len;
    int cmp = len == 0 ? 0 : memcmp(lhs.ptr, rhs.ptr, len);
    return cmp != 0 ? cmp : (lhs.len < rhs.len ? -1 : lhs.len > rhs.len);
}

/* Replaces the leaves of [from, to), which are two old leaf boundaries, with leaves of every id in that range at step
 * 5. */
static void splice_range(struct bt_test *test, bt_tree *tree, cn_slice from, cn_slice dst, int *failed)
{
    static struct bt_builder bld;
    static uint8_t kbuf[KEY_BYTES], vbuf[1024];
    static struct fmt_inner_cell cells[64];
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0, TREE_ID,
                            true) == CN_OK);
    for (uint64_t id = 0; id < 20000; id += 5) {
        cn_slice key = bt_test_key(kbuf, id, 0, 0);
        if (key_order(key, from) >= 0 && key_order(key, dst) < 0)
            CN_CHECK(bt_build_add(&bld, key, bt_test_val(vbuf, id, 0, 200), false) == CN_OK);
    }
    bt_tree unused;
    CN_CHECK(bt_build_end(&bld, &unused) == CN_OK);
    uint32_t n = bt_build_take_cells(&bld, cells, 64);
    CN_CHECK(n >= 2 && cells[0].key.len == 0);
    struct sm_edit *edit = &test->s.edit;
    CN_CHECK(bt_test_begin(test, edit, tree, 2) == CN_OK);
    cn_status status = bt_splice(bt_test_pool(test), test->s.sm, edit, tree, from, dst, cells, n);
    if (status == CN_OK) status = bt_meta_publish(&test->meta, test->s.sm, edit, owner);
    CN_CHECK(bt_test_end(test, edit, status) == CN_OK);
    bt_build_abort(&bld);
    for (bool done = false; !done;)
        CN_CHECK(bt_meta_retire_step(&test->meta, test->s.sm, edit, owner, 16, &test->wait, &done) == CN_OK);
}

static void splice_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static uint8_t kbuf[KEY_BYTES], vbuf[1024], key4[KEY_BYTES], k10[KEY_BYTES], k14[KEY_BYTES];
    static bt_cursor cur;
    // A base tree of ids 0, 10, 20, ..., built whole, with one inner page.
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0, TREE_ID,
                            false) == CN_OK);
    for (uint64_t id = 0; id < 10000; id += 10)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 200), false) == CN_OK);
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height == 2);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    cn_slice key_b4 = root_key(test, &tree, 4, key4), b10 = root_key(test, &tree, 10, k10),
             b14 = root_key(test, &tree, 14, k14);
    CN_CHECK(key_b4.len > 0 && b10.len > 0 && b14.len > 0);
    // Splices from the first entry, and from inside the page, where the first new leaf takes the old key.
    splice_range(test, &tree, (cn_slice){kbuf, 0}, key_b4, failed);
    if (*failed) return;
    bt_test_publish(test);
    splice_range(test, &tree, b10, b14, failed);
    if (*failed) return;
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){kbuf, 0}, BT_GE) == CN_OK);
    for (uint64_t id = 0; id < 10000; id += 5) {
        cn_slice key = bt_test_key(kbuf, id, 0, 0);
        bool spliced = key_order(key, key_b4) < 0 || (key_order(key, b10) >= 0 && key_order(key, b14) < 0);
        if (!spliced && id % 10 != 0) continue;
        cn_slice got_key, val;
        bool lob = false;
        CN_CHECK(bt_entry(&cur, &got_key, &val, &lob) == CN_OK && key_order(got_key, key) == 0);
        cn_status next = bt_next(&cur);
        CN_CHECK(next == CN_OK || (next == CN_EOF && id == 9990));
    }
    bt_cursor_close(&cur);
}

static void free_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static uint8_t kbuf[KEY_BYTES], vbuf[1024];
    static struct bt_free_plan plan;
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0, TREE_ID,
                            false) == CN_OK);
    for (uint64_t id = 0; id < 60000; id++)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 300, 0), bt_test_val(vbuf, id, 0, 100), false) == CN_OK);
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height >= 3);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    bt_test_publish(test);
    uint64_t pages = tree.ref.n_pages, freed = 0;
    struct sm_edit *edit = &test->s.edit;
    for (bool done = false; !done;) {
        CN_CHECK(bt_free_tree_plan(&test->ctx, &tree, test->s.sm, 64, &plan) == CN_OK);
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        CN_CHECK(bt_test_end(test, edit,
                             bt_free_tree_step(bt_test_pool(test), test->s.sm, &test->meta, edit, &tree, &plan,
                                               &done)) == CN_OK);
        freed += plan.n_pages;
        bt_free_plan_drop(&plan);
        // What is left still reads in order from its first key.
        if (!done && freed % 640 == 0) {
            struct leaves *lvs = &leaves_scratch;
            CN_CHECK(leaves_of(test, &tree, lvs));
        }
    }
    CN_CHECK(tree.ref.root.page_id == 0 && freed >= pages);
    bt_test_publish(test);
    bt_test_publish(test);
    uint64_t free_before = test->s.sm->free_pages;
    CN_CHECK(bt_test_release(test) == CN_OK);
    CN_CHECK(test->s.sm->free_pages >= free_before + pages);
}

CN_TEST(u_bt_splice_free)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, splice_body, test));
    CN_CHECK(buf_test_run(&test->s.base, 1, free_body, test));
    bt_test_stop(test);
}

/* The rows of a tree until its root splits; that tree with one row less has a root too full to take one more child. */
static cn_status rows_put(struct bt_test *test, bt_tree *tree, uint64_t max, uint64_t *n)
{
    static uint8_t kbuf[KEY_BYTES], vbuf[1024];
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(tree, &empty, TREE_ID, 0);
    for (*n = 0; *n < max && tree->ref.height < 3; ++*n)
        CN_TRY(bt_test_put(test, tree, bt_test_key(kbuf, *n, 0, 0), bt_test_val(vbuf, *n, 0, 900), BT_PUT_UPSERT));
    return CN_OK;
}

static void free_full_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_free_plan plan;
    bt_tree tree;
    uint64_t split = 0, n = 0;
    CN_CHECK(rows_put(test, &tree, UINT64_MAX, &split) == CN_OK && tree.ref.height == 3);
    CN_CHECK(rows_put(test, &tree, split - 1, &n) == CN_OK && tree.ref.height == 2);
    const uint64_t pages = atomic_load(&tree.n_pages);
    uint64_t freed = 0;
    struct sm_edit *edit = &test->s.edit;
    for (bool done = false; !done;) {
        CN_CHECK(bt_free_tree_plan(&test->ctx, &tree, test->s.sm, 64, &plan) == CN_OK);
        CN_CHECK(freed != 0 || (plan.n_pages == 64 && !plan.whole));
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        CN_CHECK(bt_test_end(test, edit,
                             bt_free_tree_step(bt_test_pool(test), test->s.sm, &test->meta, edit, &tree, &plan,
                                               &done)) == CN_OK);
        freed += plan.n_pages;
        CN_CHECK(atomic_load(&tree.n_pages) == pages - freed);
        bt_free_plan_drop(&plan);
    }
    CN_CHECK(tree.ref.root.page_id == 0 && freed == pages);
}

CN_TEST(u_bt_free_full_root)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, free_full_body, test));
    bt_test_stop(test);
}

static uint8_t lob_byte(uint64_t off)
{
    return (uint8_t)(off * 2654435761u >> 13);
}

static cn_status lob_fill(struct lob_writer *writer, uint64_t len, uint64_t *rng)
{
    static uint8_t chunk[20000];
    for (uint64_t off = 0; off < len;) {
        uint64_t n = 1 + bt_test_rand(rng) % sizeof chunk;
        n = n < len - off ? n : len - off;
        for (uint64_t i = 0; i < n; i++) chunk[i] = lob_byte(off + i);
        cn_status status;
        while ((status = lob_write(writer, (cn_slice){chunk, n})) == CN_WAIT) {
        }
        CN_TRY(status);
        off += n;
    }
    return CN_OK;
}

static bool lob_check(struct bt_test *test, const lob_loc *loc, uint64_t *rng, uint8_t (*byte)(uint64_t, uint64_t))
{
    static uint8_t buf[30000];
    for (uint32_t k = 0; k < 40; k++) {
        uint64_t off = bt_test_rand(rng) % loc->lob.len, cap = 1 + bt_test_rand(rng) % sizeof buf;
        if (k == 0) off = 0;
        if (k == 1) off = loc->lob.len - 1;
        uint32_t n = 0;
        if (lob_read(bt_test_pool(test), test->s.sm, loc, off, buf, (uint32_t)cap, &n) != CN_OK) return false;
        uint64_t want = loc->lob.len - off < cap ? loc->lob.len - off : cap;
        if (n != want) return false;
        for (uint32_t i = 0; i < n; i++)
            if (buf[i] != byte(off + i, loc->lob.len)) return false;
    }
    uint32_t n = 1;
    return lob_read(bt_test_pool(test), test->s.sm, loc, loc->lob.len, buf, 1, &n) == CN_EOF && n == 0 &&
           lob_read(bt_test_pool(test), test->s.sm, loc, loc->lob.len + 1, buf, 1, &n) == CN_ERR_ARGUMENT;
}

static uint8_t written_byte(uint64_t off, uint64_t)
{
    return lob_byte(off);
}

/* Synthetic values past 2^32 bytes: one full data page D repeated, a last partial page E, and index pages that list
 * them, built by hand. */
enum : uint32_t { LOB_DATA = FMT_PAGE_SIZE - 32, FAN = LOB_DATA / 16 };

static uint8_t synth_byte(uint64_t off, uint64_t len)
{
    uint64_t last = (len - 1) / LOB_DATA * LOB_DATA, i = off % LOB_DATA;
    return off >= last ? (uint8_t)(i * 11 + 5) : (uint8_t)(i * 7 + 3);
}

static cn_status synth_page(struct bt_test *test, struct sm_edit *edit, uint8_t type, const uint8_t *body, uint32_t len,
                            uint32_t n, fmt_pref *out)
{
    uint64_t page = sm_alloc(test->s.sm, edit, 0);
    buf_frame *frame = nullptr;
    CN_TRY(buf_new(bt_test_pool(test), test->s.file.slot, page, type, 0, &frame));
    uint8_t *data = buf_data(frame);
    memcpy(data + 32, body, len);
    data[28] = (uint8_t)n;
    data[29] = (uint8_t)(n >> 8);
    data[30] = (uint8_t)(32 + len);
    data[31] = (uint8_t)((32 + len) >> 8);
    *out = (fmt_pref){page, buf_epoch(bt_test_pool(test), test->s.file.slot)};
    buf_unfix(bt_test_pool(test), frame, BUF_EXCLUSIVE);
    return CN_OK;
}

static cn_status synth_lob(struct bt_test *test, uint64_t len, uint8_t depth, lob_loc *out)
{
    static uint8_t body[FMT_PAGE_SIZE];
    struct sm_edit *edit = &test->s.edit;
    CN_TRY(bt_test_begin(test, edit, &test->meta.tree, 1));
    uint64_t n_data = (len + LOB_DATA - 1) / LOB_DATA, tail = len - (n_data - 1) * LOB_DATA;
    fmt_pref full[8], last[8];
    for (uint32_t i = 0; i < LOB_DATA; i++) body[i] = (uint8_t)(i * 7 + 3);
    CN_TRY(synth_page(test, edit, FMT_PAGE_LOB_DATA, body, LOB_DATA, 0, &full[0]));
    for (uint32_t i = 0; i < tail; i++) body[i] = (uint8_t)(i * 11 + 5);
    CN_TRY(synth_page(test, edit, FMT_PAGE_LOB_DATA, body, (uint32_t)tail, 0, &last[0]));
    // The bases of the rightmost path, top down, then the pages, bottom up.
    uint64_t base[9] = {0}, span = 1, count[9] = {0};
    for (uint32_t j = 1; j < depth; j++) span *= FAN;
    for (uint32_t j = depth; j >= 1; j--) {
        count[j] = (n_data - base[j] + span - 1) / span;
        if (j > 1) base[j - 1] = base[j] + (count[j] - 1) * span;
        span /= FAN;
    }
    for (uint32_t j = 1; j <= depth; j++) {
        for (uint32_t i = 0; i < FAN; i++) {
            memcpy(body + (size_t)16 * i, &full[j - 1].page_id, 8);
            memcpy(body + (size_t)16 * i + 8, &full[j - 1].write_gen, 8);
        }
        if (j < depth) CN_TRY(synth_page(test, edit, FMT_PAGE_LOB_INDEX, body, 16 * FAN, FAN, &full[j]));
        uint32_t cnt = (uint32_t)count[j];
        memcpy(body + (size_t)16 * (cnt - 1), &last[j - 1].page_id, 8);
        memcpy(body + (size_t)16 * (cnt - 1) + 8, &last[j - 1].write_gen, 8);
        CN_TRY(synth_page(test, edit, FMT_PAGE_LOB_INDEX, body, 16 * cnt, cnt, &last[j]));
    }
    *out = (lob_loc){.lob = {.root = last[depth], .len = len, .depth = depth, .inner_tag = FMT_TAG_STRING},
                     .file = test->s.file.slot,
                     .lease = buf_file_lease(bt_test_pool(test), test->s.file.slot)};
    return bt_test_end(test, edit, CN_OK);
}

static void random_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct lob_writer writer;
    uint64_t rng = 3;
    const uint64_t lens[] = {1000, 4064, 4065, 3 * 4064 + 17, (size_t)254 * 4064, 254 * 4064 + 1, 1200000};
    const uint8_t depths[] = {0, 0, 1, 1, 1, 2, 2};
    uint64_t owner = bt_test_owner(test);
    for (uint32_t i = 0; i < sizeof lens / sizeof lens[0]; i++) {
        const struct lob_target target = {&test->ctx, &test->meta, test->s.sm, owner, test->s.file.slot};
        lob_loc loc;
        CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_STRING) == CN_OK);
        CN_CHECK(lob_fill(&writer, lens[i], &rng) == CN_OK);
        cn_status status;
        while ((status = lob_write_end(&writer, &loc)) == CN_WAIT) {
        }
        CN_CHECK(status == CN_OK && loc.lob.len == lens[i] && loc.lob.depth == depths[i]);
        CN_CHECK(lob_check(test, &loc, &rng, written_byte));
        lob_loc again = lob_loc_of(bt_test_pool(test), test->s.sm, &loc.lob);
        CN_CHECK(again.file == loc.file && again.lease == loc.lease && lob_check(test, &again, &rng, written_byte));
    }
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    // Depths 3 and 4, past 2^32 bytes.
    const uint64_t big[] = {(1ull << 32) + 12345, 70000000003ull};
    for (uint32_t i = 0; i < 2; i++) {
        lob_loc loc;
        CN_CHECK(synth_lob(test, big[i], (uint8_t)(3 + i), &loc) == CN_OK);
        CN_CHECK(lob_check(test, &loc, &rng, synth_byte));
    }
}

CN_TEST(u_lob_random_access)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, random_body, test));
    bt_test_stop(test);
}

/* Large values written for two builds of one owner are staged under their build. Reclaiming the aborted build frees the
 * runs of its value, and the other value still reads back. */
static void lob_reclaim_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct lob_writer writer;
    const uint64_t len = 600000;
    uint64_t owner = bt_test_owner(test);
    lob_loc locs[3];
    for (uint64_t build = 1; build <= 2; build++) {
        const struct lob_target target = {&test->ctx, &test->meta, test->s.sm, owner, test->s.file.slot};
        CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_STRING) == CN_OK);
        writer.build = build;
        uint64_t rng = build;
        CN_CHECK(lob_fill(&writer, len, &rng) == CN_OK);
        cn_status status;
        while ((status = lob_write_end(&writer, &locs[build])) == CN_WAIT) {
        }
        CN_CHECK(status == CN_OK);
    }
    uint64_t runs[3] = {0};
    uint64_t pages[3];
    for (uint64_t build = 0; build <= 2; build++) pages[build] = staged_pages(test, owner, build, &runs[build]);
    CN_CHECK(runs[0] == 0 && pages[1] * FMT_PAGE_SIZE >= len && pages[2] * FMT_PAGE_SIZE >= len);
    // The last runs of each value were trimmed under its build, so the rows count only the pages written.
    CN_CHECK(pages[1] < runs[1] * 64 && pages[2] < runs[2] * 64);
    bt_test_publish(test);
    uint64_t free_before = test->s.sm->free_pages;
    struct sch_wait_desc wait = {0};
    for (bool done = false; !done;)
        CN_CHECK(bt_meta_reclaim_build_step(&test->meta, test->s.sm, &test->s.edit, owner, 2, 4, &wait, &done) ==
                 CN_OK);
    uint64_t left = 0;
    CN_CHECK(staged_pages(test, owner, 2, &left) == 0 && left == 0);
    CN_CHECK(test->s.sm->free_pages - free_before + runs[2] * (test->meta.tree.ref.height + 2) >= pages[2]);
    CN_CHECK(staged_pages(test, owner, 1, &left) == pages[1] && left == runs[1]);
    uint64_t rng = 1;
    CN_CHECK(lob_check(test, &locs[1], &rng, written_byte));
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
}

CN_TEST(u_lob_build_reclaim)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, lob_reclaim_body, test));
    bt_test_stop(test);
}

static void temp_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct lob_writer writer;
    uint64_t rng = 9;
    struct tmp_stats start;
    tmp_space_stats(test->temp, &start);
    const uint64_t lens[] = {10, 4064, 5000, 254 * 4064 + 1};
    const struct lob_target target = {.ctx = &test->ctx};
    for (uint32_t i = 0; i < 4; i++) {
        lob_loc loc;
        CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_BYTES) == CN_OK);
        CN_CHECK(lob_fill(&writer, lens[i], &rng) == CN_OK);
        CN_CHECK(lob_write_end(&writer, &loc) == CN_OK && loc.lob.depth == (i < 2 ? 0 : i == 2 ? 1 : 2));
        CN_CHECK(lob_check(test, &loc, &rng, written_byte));
        lob_drop_temp(&test->ctx, &loc);
        struct tmp_stats now;
        tmp_space_stats(test->temp, &now);
        CN_CHECK(now.extents_used == start.extents_used);
    }
    // Values that fill the temp file fail part way, at different points. The abort gives back every extent.
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_BYTES) == CN_OK);
        cn_status status = lob_fill(&writer, (3ull << 20) + (size_t)i * 300000, &rng);
        CN_CHECK(status == CN_ERR_TEMP_FULL);
        lob_write_abort(&writer);
        struct tmp_stats now;
        tmp_space_stats(test->temp, &now);
        CN_CHECK(now.extents_used == start.extents_used);
    }
}

CN_TEST(u_lob_temp_drop)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 2u << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, temp_body, test));
    bt_test_stop(test);
}

/* An upsert and a delete over entries that hold large values each free the old value once, in their edit. The release
 * then gives back every page of it. */
static void replace_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct lob_writer writer;
    static uint8_t kbuf[KEY_BYTES];
    uint64_t rng = 4;
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    uint64_t free_start = test->s.sm->free_pages;
    for (uint32_t round = 0; round < 2; round++) {
        uint64_t owner = bt_test_owner(test);
        const struct lob_target target = {&test->ctx, &test->meta, test->s.sm, owner, test->s.file.slot};
        lob_loc loc;
        CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_STRING) == CN_OK);
        CN_CHECK(lob_fill(&writer, 400000, &rng) == CN_OK);
        CN_CHECK(lob_write_end(&writer, &loc) == CN_OK);
        uint8_t val[32];
        base_wcursor out = {val, val + 32};
        CN_CHECK(fmt_lob_encode(&loc.lob, &out));
        // The install and the publication of the value's owner, in one edit.
        struct sm_edit *edit = &test->s.edit;
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        cn_status status = bt_put(bt_test_pool(test), test->s.sm, edit, &tree, bt_test_key(kbuf, 1, 0, 0),
                                  (cn_slice){val, 32}, BT_PUT_LOB, nullptr);
        if (status == CN_OK) status = bt_meta_publish(&test->meta, test->s.sm, edit, owner);
        CN_CHECK(bt_test_end(test, edit, status) == CN_OK);
        for (bool done = false; !done;)
            CN_CHECK(bt_meta_retire_step(&test->meta, test->s.sm, edit, owner, 16, &test->wait, &done) == CN_OK);
        uint64_t rows = 0, lobs = 0;
        CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == 0);
        uint8_t inline_val[4] = {1, 2, 3, 4};
        CN_CHECK((round == 0
                      ? bt_test_put(test, &tree, bt_test_key(kbuf, 1, 0, 0), (cn_slice){inline_val, 4}, BT_PUT_UPSERT)
                      : bt_test_del(test, &tree, bt_test_key(kbuf, 1, 0, 0))) == CN_OK);
        CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == 1);
        bt_test_publish(test);
        bt_test_publish(test);
        bt_test_publish(test);
        CN_CHECK(bt_test_release(test) == CN_OK);
        CN_CHECK(bt_test_freed(test, &rows, &lobs) == CN_OK && lobs == 0);
    }
    // Every page of both values came back, except for what the trees and the map still hold.
    CN_CHECK(test->s.sm->free_pages + 40 >= free_start);
}

CN_TEST(u_bt_lob_replace_frees)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, replace_body, test));
    bt_test_stop(test);
}

/* Copies the keys of cells first and last of the level-1 page that holds probe. last stops at the last cell of the
 * page. */
static bool level1_keys(struct bt_test *test, const bt_tree *tree, cn_slice probe, uint32_t first, uint32_t last,
                        uint8_t *from, cn_slice *lhs, uint8_t *dst, cn_slice *rhs)
{
    fmt_pref pref = tree->ref.root;
    for (uint32_t level = tree->ref.height - 1u; level >= 1; level--) {
        buf_frame *frame = nullptr;
        if (buf_fix(bt_test_pool(test), test->s.file.slot, pref, FMT_PAGE_INNER, tree->tree_id, BUF_SHARED, &frame) !=
            CN_OK)
            return false;
        const uint8_t *page = buf_data(frame);
        uint32_t n = rd16(page + 28);
        if (level == 1 && last >= n) last = n - 1;
        bool ok = level != 1 || n > first + 1;
        for (uint32_t i = 0; ok && i < n; i++) {
            struct fmt_inner_cell cell = {0};
            base_cursor cur = {page + rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
            ok = fmt_inner_cell_decode(&cur, &cell);
            if (ok && (i == 0 || key_order(cell.key, probe) <= 0)) pref = cell.child;
            if (ok && level == 1 && i == first)
                *lhs = (cn_slice){from, cell.key.len}, memcpy(from, cell.key.ptr, cell.key.len);
            if (ok && level == 1 && i == last)
                *rhs = (cn_slice){dst, cell.key.len}, memcpy(dst, cell.key.ptr, cell.key.len);
        }
        buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
        if (!ok) return false;
    }
    return true;
}

/* Every id below n appears once, in order, with seed 1 inside [from, to) and 0 elsewhere. */
static bool tall_reads(struct bt_test *test, const bt_tree *tree, uint64_t n, cn_slice from, cn_slice dst)
{
    static bt_cursor cur;
    static uint8_t kbuf[KEY_BYTES], vbuf[8];
    bool ok = bt_seek(&cur, bt_test_pool(test), test->s.sm, tree, (cn_slice){kbuf, 0}, BT_GE) == CN_OK;
    for (uint64_t id = 0; ok && id < n; id++) {
        cn_slice key = bt_test_key(kbuf, id, 504, 0), got_key, val;
        bool lob = false, inside = dst.len > 0 && key_order(key, from) >= 0 && key_order(key, dst) < 0;
        cn_slice want = bt_test_val(vbuf, id, inside ? 1 : 0, 1);
        ok = bt_entry(&cur, &got_key, &val, &lob) == CN_OK && key_order(got_key, key) == 0 && val.len == 1 &&
             val.ptr[0] == want.ptr[0];
        cn_status next = bt_next(&cur);
        ok = ok && (next == CN_OK || (next == CN_EOF && id + 1 == n));
    }
    bt_cursor_close(&cur);
    return ok;
}

/* Keys whose separators keep their full length grow a tree to heights 5 and 6, one root split after another. At each
 * height, a drain splice replaces two children of a level-1 page, and every key reads back. */
static void tall_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static struct fmt_inner_cell cells[64];
    static uint8_t kbuf[KEY_BYTES], vbuf[8], from_buf[KEY_BYTES], to_buf[KEY_BYTES];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    uint64_t n = 0;
    for (uint32_t height = 5; height <= 6; height++) {
        while (tree.ref.height < height && n < 200000) {
            uint32_t before = tree.ref.height;
            CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, n, 504, 0), bt_test_val(vbuf, n, 0, 1),
                                 BT_PUT_UPSERT) == CN_OK);
            CN_CHECK(tree.ref.height == before || tree.ref.height == before + 1);
            n++;
        }
        CN_CHECK(tree.ref.height == height);
        CN_CHECK(tall_reads(test, &tree, n, (cn_slice){from_buf, 0}, (cn_slice){to_buf, 0}));
        cn_slice from = {0}, dst = {0};
        CN_CHECK(level1_keys(test, &tree, bt_test_key(kbuf, n / 2, 504, 0), 1, 3, from_buf, &from, to_buf, &dst));
        uint64_t owner = bt_test_owner(test);
        CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0,
                                TREE_ID, true) == CN_OK);
        for (uint64_t id = 0; id < n; id++) {
            cn_slice key = bt_test_key(kbuf, id, 504, 0);
            if (key_order(key, from) >= 0 && key_order(key, dst) < 0)
                CN_CHECK(bt_build_add(&bld, key, bt_test_val(vbuf, id, 1, 1), false) == CN_OK);
        }
        bt_tree unused;
        CN_CHECK(bt_build_end(&bld, &unused) == CN_OK);
        uint32_t n_cells = bt_build_take_cells(&bld, cells, 64);
        struct sm_edit *edit = &test->s.edit;
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        cn_status status = bt_splice(bt_test_pool(test), test->s.sm, edit, &tree, from, dst, cells, n_cells);
        if (status == CN_OK) status = bt_meta_publish(&test->meta, test->s.sm, edit, owner);
        CN_CHECK(bt_test_end(test, edit, status) == CN_OK);
        bt_build_abort(&bld);
        CN_CHECK(tree.ref.height == height && tall_reads(test, &tree, n, from, dst));
        for (bool done = false; !done;)
            CN_CHECK(bt_meta_retire_step(&test->meta, test->s.sm, edit, owner, 16, &test->wait, &done) == CN_OK);
        // Later puts write seed 0 again over the spliced range.
        for (uint64_t id = 0; id < n; id++)
            if (key_order(bt_test_key(kbuf, id, 504, 0), from) >= 0 &&
                key_order(bt_test_key(kbuf, id, 504, 0), dst) < 0)
                CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 504, 0), bt_test_val(vbuf, id, 0, 1),
                                     BT_PUT_UPSERT) == CN_OK);
        bt_test_publish(test);
    }
}

enum : uint32_t { SHAPE_IDS = 20000 };

static struct {
    bool present[SHAPE_IDS];
    uint8_t seed[SHAPE_IDS];
    uint16_t len[SHAPE_IDS];
} shape_model;

static bool shape_reads(struct bt_test *test, const bt_tree *tree)
{
    static bt_cursor cur;
    static uint8_t kbuf[KEY_BYTES], vbuf[2048];
    cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, tree, (cn_slice){kbuf, 0}, BT_GE);
    bool ok = status == CN_OK;
    for (uint32_t id = 0; ok && id < SHAPE_IDS; id++) {
        if (!shape_model.present[id]) continue;
        cn_slice key = bt_test_key(kbuf, id, 504, 0), got_key, val;
        bool lob = false;
        cn_slice want = bt_test_val(vbuf, id, shape_model.seed[id], shape_model.len[id]);
        ok = status == CN_OK && bt_entry(&cur, &got_key, &val, &lob) == CN_OK && key_order(got_key, key) == 0 &&
             val.len == want.len && memcmp(val.ptr, want.ptr, want.len) == 0;
        status = bt_next(&cur);
    }
    bt_cursor_close(&cur);
    return ok && status == CN_EOF;
}

/* The level-1 page that holds probe: its number of children, the child that holds probe, and the key of the page after
 * it, which is empty for the last page. */
static bool level1_upper(struct bt_test *test, const bt_tree *tree, cn_slice probe, uint32_t *n_out, uint32_t *child,
                         uint8_t *buf, cn_slice *upper)
{
    fmt_pref pref = tree->ref.root;
    *upper = (cn_slice){buf, 0};
    for (uint32_t level = tree->ref.height - 1u; level >= 1; level--) {
        buf_frame *frame = nullptr;
        if (buf_fix(bt_test_pool(test), test->s.file.slot, pref, FMT_PAGE_INNER, tree->tree_id, BUF_SHARED, &frame) !=
            CN_OK)
            return false;
        const uint8_t *page = buf_data(frame);
        uint32_t n = rd16(page + 28);
        bool ok = true, past = false;
        *n_out = n;
        for (uint32_t i = 0; ok && i < n && !past; i++) {
            struct fmt_inner_cell cell = {0};
            base_cursor cur = {page + rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
            ok = fmt_inner_cell_decode(&cur, &cell);
            past = ok && i > 0 && key_order(cell.key, probe) > 0;
            if (ok && !past) pref = cell.child, *child = i;
            if (past && level > 1) *upper = (cn_slice){buf, cell.key.len}, memcpy(buf, cell.key.ptr, cell.key.len);
        }
        buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
        if (!ok) return false;
    }
    return true;
}

/* Splices that grow a level-1 page past full and that shrink it to one child, at random places of a tree of
 * full-length separators: the page splits outside the replaced range or merges with a neighbour, and the tree keeps
 * its fanout and every key. */
static void splice_shape_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static struct fmt_inner_cell cells[64];
    static uint8_t kbuf[KEY_BYTES], vbuf[2048], from_buf[KEY_BYTES], to_buf[KEY_BYTES], up_buf[KEY_BYTES];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    memset(&shape_model, 0, sizeof shape_model);
    // One id in 8, so that splices have new keys to add between them.
    for (uint32_t id = 0; id < SHAPE_IDS; id += 8) {
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 504, 0), bt_test_val(vbuf, id, 0, 1), BT_PUT_UPSERT) ==
                 CN_OK);
        shape_model.present[id] = true;
        shape_model.len[id] = 1;
    }
    uint64_t rng = 7;
    uint32_t split = 0, shrank = 0;
    for (uint32_t round = 1; round <= 160; round++) {
        bool grow = round <= 120;
        // Growing: the child that holds a key moving slowly through one region becomes three, so the level-1 pages
        // there fill up and split. Shrinking: all children but the first become one.
        uint64_t probe_id = grow ? 4000 + 24 * round : bt_test_rand(&rng) % SHAPE_IDS;
        cn_slice probe = bt_test_key(kbuf, probe_id, 504, 0), from = {0}, dst = {0}, upper = {0};
        uint32_t n = 0, child = 0;
        if (!level1_upper(test, &tree, probe, &n, &child, up_buf, &upper) || (grow && child == 0)) continue;
        // A range of two children puts the cut of a split next to it, on either side.
        uint32_t first = grow ? child : 1, last = first + 1 + (grow && round % 3 != 0 && first + 2 <= n);
        if (!level1_keys(test, &tree, probe, first, last, from_buf, &from, to_buf, &dst)) continue;
        if (!grow || last == n) dst = (cn_slice){to_buf, 0};
        cn_slice end = dst.len > 0 ? dst : upper;
        uint32_t removed = grow ? last - first : n - first, count = 0;
        for (uint32_t id = 0; id < SHAPE_IDS; id++) {
            cn_slice key = bt_test_key(kbuf, id, 504, 0);
            count += key_order(key, from) >= 0 && (end.len == 0 || key_order(key, end) < 0);
        }
        // Three new leaves of 2 large entries spread over the range, or one leaf with a single entry.
        uint32_t want = grow ? 6 : 1, step = count / want > 0 ? count / want : 1, seen = 0, len = grow ? 1000 : 1;
        uint64_t owner = bt_test_owner(test);
        CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0,
                                TREE_ID, true) == CN_OK);
        for (uint32_t id = 0; id < SHAPE_IDS; id++) {
            cn_slice key = bt_test_key(kbuf, id, 504, 0);
            if (key_order(key, from) < 0 || (end.len > 0 && key_order(key, end) >= 0)) continue;
            bool take = seen % step == 0 && seen / step < want;
            seen++;
            shape_model.present[id] = take;
            shape_model.seed[id] = (uint8_t)round;
            shape_model.len[id] = (uint16_t)len;
            if (take) CN_CHECK(bt_build_add(&bld, key, bt_test_val(vbuf, id, round, len), false) == CN_OK);
        }
        bt_tree unused;
        CN_CHECK(bt_build_end(&bld, &unused) == CN_OK);
        uint32_t n_cells = bt_build_take_cells(&bld, cells, 64);
        struct sm_edit *edit = &test->s.edit;
        uint64_t pages = atomic_load(&tree.n_pages);
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        cn_status status = bt_splice(bt_test_pool(test), test->s.sm, edit, &tree, from, dst, cells, n_cells);
        if (status == CN_OK) status = bt_meta_publish(&test->meta, test->s.sm, edit, owner);
        CN_CHECK(bt_test_end(test, edit, status) == CN_OK);
        bt_build_abort(&bld);
        for (bool done = false; !done;)
            CN_CHECK(bt_meta_retire_step(&test->meta, test->s.sm, edit, owner, 16, &test->wait, &done) == CN_OK);
        // More new pages than the leaves added means that an inner page split. Fewer than the leaves removed means a
        // merge.
        int64_t delta = (int64_t)atomic_load(&tree.n_pages) - (int64_t)pages, leaves = (int64_t)n_cells - removed;
        split += delta > leaves;
        shrank += delta < leaves;
        struct leaves *lvs = &leaves_scratch;
        CN_CHECK(leaves_of(test, &tree, lvs) && lvs->min_children >= 3);
        CN_CHECK(shape_reads(test, &tree));
        if (*failed) return;
        bt_test_publish(test);
    }
    CN_CHECK(split >= 3 && shrank >= 20);
}

CN_TEST(u_bt_splice_shape)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, splice_shape_body, test));
    bt_test_stop(test);
}

/* The page id of the level-1 page whose range holds key and, when kids is given, its children. */
static uint64_t level1_id(struct bt_test *test, const bt_tree *tree, cn_slice key, fmt_pref *kids, uint32_t *n_kids)
{
    fmt_pref pref = tree->ref.root;
    for (uint32_t level = tree->ref.height - 1u; level >= (kids != nullptr ? 1u : 2u); level--) {
        buf_frame *frame = nullptr;
        if (buf_fix(bt_test_pool(test), test->s.file.slot, pref, FMT_PAGE_INNER, tree->tree_id, BUF_SHARED, &frame) !=
            CN_OK)
            return 0;
        const uint8_t *page = buf_data(frame);
        bool ok = true;
        for (uint32_t i = 0; ok && i < rd16(page + 28); i++) {
            struct fmt_inner_cell cell = {0};
            base_cursor cur = {page + rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
            ok = fmt_inner_cell_decode(&cur, &cell);
            if (level == 1) kids[(*n_kids = i + 1) - 1] = cell.child;
            ok = ok && (level == 1 || i == 0 || key_order(cell.key, key) <= 0);
            if (ok && level > 1) pref = cell.child;
        }
        buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
    }
    return pref.page_id;
}

/* Frees the tree from its left, then releases until nothing changes. Gives the pages still in use, except those of
 * meta. */
static void used_after_free(struct bt_test *test, bt_tree *tree, uint64_t *used, int *failed)
{
    static struct bt_free_plan plan;
    struct sm_edit *edit = &test->s.edit;
    for (bool done = false; !done;) {
        CN_CHECK(bt_free_tree_plan(&test->ctx, tree, test->s.sm, 64, &plan) == CN_OK);
        CN_CHECK(bt_test_begin(test, edit, tree, 2) == CN_OK);
        CN_CHECK(bt_test_end(test, edit,
                             bt_free_tree_step(bt_test_pool(test), test->s.sm, &test->meta, edit, tree, &plan,
                                               &done)) == CN_OK);
        bt_free_plan_drop(&plan);
        if (*failed) return;
    }
    for (uint32_t round = 0; round < 3; round++) {
        bt_test_publish(test);
        bt_test_publish(test);
        CN_CHECK(bt_test_release(test) == CN_OK);
    }
    *used = test->s.sm->file_pages - test->s.sm->free_pages - atomic_load(&test->meta.tree.n_pages);
}

/* One full-length key in 8, as for the shape test. */
static void parent_tree(struct bt_test *test, bt_tree *tree, int *failed)
{
    static uint8_t kbuf[KEY_BYTES], vbuf[8];
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(tree, &empty, TREE_ID, 0);
    memset(&shape_model, 0, sizeof shape_model);
    for (uint32_t id = 0; id < SHAPE_IDS; id += 8) {
        CN_CHECK(bt_test_put(test, tree, bt_test_key(kbuf, id, 504, 0), bt_test_val(vbuf, id, 0, 1), BT_PUT_UPSERT) ==
                 CN_OK);
        shape_model.present[id] = true;
        shape_model.len[id] = 1;
    }
    bt_test_publish(test);
}

/* Splices with no cells that each empty a whole level-1 page, first the leftmost, then the rightmost, then random ones,
 * until the tree is two levels high. Each splice removes the page from its parent and frees it, and the tree keeps its
 * fanout and every other key. */
static void splice_parent_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES], from_buf[KEY_BYTES];
    static bool inside[SHAPE_IDS];
    static fmt_pref kids[FMT_PAGE_SIZE / 16];
    bt_tree tree;
    // The same tree freed with no splice gives the number of pages left in use when there is no leak.
    parent_tree(test, &tree, failed);
    uint64_t kept = 0, used = 0;
    used_after_free(test, &tree, &kept, failed);
    parent_tree(test, &tree, failed);
    CN_CHECK(tree.ref.height >= 4);
    uint64_t rng = 11;
    uint32_t removed = 0;
    for (uint32_t round = 0; tree.ref.height >= 3 && round < 200; round++) {
        // The first and the last present ids, then random ones.
        uint32_t probe = round == 1 ? SHAPE_IDS - 1 : round == 0 ? 0 : (uint32_t)(bt_test_rand(&rng) % SHAPE_IDS);
        while (!shape_model.present[probe]) probe = round == 1 ? probe - 1 : (probe + 1) % SHAPE_IDS;
        uint64_t page = level1_id(test, &tree, bt_test_key(kbuf, probe, 504, 0), nullptr, nullptr);
        cn_slice from = {0};
        for (uint32_t id = 0; id < SHAPE_IDS; id++) {
            cn_slice key = bt_test_key(kbuf, id, 504, 0);
            inside[id] = shape_model.present[id] && level1_id(test, &tree, key, nullptr, nullptr) == page;
            if (inside[id] && from.len == 0) from = (cn_slice){from_buf, key.len}, memcpy(from_buf, key.ptr, key.len);
        }
        uint32_t n_kids = 0;
        level1_id(test, &tree, from, kids, &n_kids);
        struct sm_edit *edit = &test->s.edit;
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        cn_status status = bt_splice(bt_test_pool(test), test->s.sm, edit, &tree, from, (cn_slice){0}, nullptr, 0);
        for (uint32_t i = 0; status == CN_OK && i < n_kids; i++) sm_free(edit, kids[i].page_id, 1, kids[i].write_gen);
        CN_CHECK(bt_test_end(test, edit, status) == CN_OK && status == CN_OK);
        for (uint32_t id = 0; id < SHAPE_IDS; id++) shape_model.present[id] &= !inside[id];
        removed++;
        struct leaves *lvs = &leaves_scratch;
        CN_CHECK(leaves_of(test, &tree, lvs) && lvs->min_children >= 3);
        CN_CHECK(shape_reads(test, &tree));
        CN_CHECK(tree.ref.height < 3 || level1_id(test, &tree, from, nullptr, nullptr) != page);
        if (*failed) return;
        bt_test_publish(test);
    }
    CN_CHECK(tree.ref.height == 2 && removed >= 3);
    used_after_free(test, &tree, &used, failed);
    CN_CHECK(used == kept);
}

CN_TEST(u_bt_splice_parent)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, splice_parent_body, test));
    bt_test_stop(test);
}

CN_TEST(u_bt_height_5_6)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, tall_body, test));
    bt_test_stop(test);
}
