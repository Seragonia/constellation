/* Bulk builds, slotted and packed, read back and checked full; leaves-only builds spliced into a tree; trees freed from
 * the left; large values in the database and in the temp file. */
#include "bt_test.h"

enum : uint32_t { TREE_ID = 91, KEY_BYTES = 600 };

static struct bt_test build_test;

static uint32_t rd16(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

/* The leaves of a tree in key order, by a walk of copies; calls leaf for each one with its next sibling's first
 * cell size, 0 for the last. */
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

// NOLINTNEXTLINE(misc-no-recursion): one call per tree level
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
        if (!fmt_inner_cell_decode(&cur, &cell)) return false;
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

/* ---- u_bt_build_full ---- */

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
    // Slotted, with keys of up to 512 bytes and values of up to 700.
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
    // Read back equal, forward and by seeks.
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
    // A point write into the built tree splits a full leaf; publication then retirement drops every staged row.
    CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, 77, 1, 0), bt_test_val(vbuf, 1, 0, 100), BT_PUT_UPSERT) ==
             CN_OK);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    CN_CHECK(bt_test_rows(test, 0x8005, owner) == 0 && bt_test_rows(test, 0x8007, owner) == 0);
    // An empty input gives the empty reference.
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner + 1, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0,
                            TREE_ID, false) == CN_OK);
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.root.page_id == 0 && tree.ref.n_entries == 0);
    // One leaf of input gives that leaf as the root.
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner + 2, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0,
                            TREE_ID, false) == CN_OK);
    for (uint64_t id = 0; id < 3; id++)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 10), false) == CN_OK);
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height == 1 && tree.ref.n_entries == 3);
}

/* KS_LABEL blocks of 128 rows: (label, node). */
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
        CN_CHECK(bt_build_add_block(&bld, &block) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.n_entries == n);
    struct leaves *lvs = &leaves_scratch;
    CN_CHECK(leaves_of(test, &tree, lvs) && lvs->not_full == 0 && lvs->min_children >= 3);
    // Every row once and in order, block by block.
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
    // A block out of order, or of another keyspace, is refused.
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_LABEL, FMT_PAGE_LEAF_PACKED, 2, 2,
                            TREE_ID, false) == CN_OK);
    label_block(&block, 1000, 10);
    CN_CHECK(bt_build_add_block(&bld, &block) == CN_OK);
    label_block(&block, 500, 10);
    CN_CHECK(bt_build_add_block(&bld, &block) == CN_ERR_ARGUMENT);
    block.keyspace = FMT_KS_NODE;
    CN_CHECK(bt_build_add_block(&bld, &block) == CN_ERR_ARGUMENT);
    bt_build_abort(&bld);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
}

/* KS_SPOG leaves carry a signature of their predicates: a probe for an absent predicate skips the leaf. */
static void skip_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static bt_cursor cur;
    static struct fmt_block block;
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_SPOG, FMT_PAGE_LEAF_PACKED, 4, 4,
                            TREE_ID, false) == CN_OK);
    // Subject s has predicates 2s and 2s + 1 only, and spans a leaf or two.
    const uint64_t n = 200000;
    for (uint64_t id = 0; id < n; id += 100) {
        memset(&block, 0, sizeof block);
        block.n_rows = 100;
        block.keyspace = FMT_KS_SPOG;
        block.arity = 4;
        block.key_cols = 4;
        for (uint32_t row = 0; row < 100; row++) {
            uint64_t i = id + row, sum = i / 20000;
            block.columns[0][row] = sum;
            block.columns[1][row] = 2 * sum + i % 20000 / 10000;
            block.columns[2][row] = i;
            block.columns[3][row] = 1;
        }
        CN_CHECK(bt_build_add_block(&bld, &block) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height >= 2);
    uint8_t zero[32] = {0}, page[8];
    const uint64_t probe = 10;
    for (uint32_t i = 0; i < 8; i++) page[i] = (uint8_t)(probe >> (56 - 8 * i));
    const struct bt_pred pred = {.column = 1, .low = {page, 8}, .high = {page, 8}};
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){zero, 32}, BT_GE) == CN_OK);
    uint32_t skipped = 0, kept = 0;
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

CN_TEST(u_bt_build_full)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, build_body, test));
    CN_CHECK(buf_test_run(&test->s.base, 1, packed_body, test));
    CN_CHECK(buf_test_run(&test->s.base, 1, skip_body, test));
    bt_test_stop(test);
}

/* ---- splice and free ---- */

/* The key of entry i of the root, copied. */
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

/* Replaces the leaves of [from, to), two old leaf boundaries, by leaves of every id step 5 in that range. */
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
    // A base tree of ids 0, 10, 20, ... built whole, of one inner page.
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
    // From the first entry, and from inside the page, where the first new leaf takes the old key.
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

/* ---- large values ---- */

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
    // Bases of the rightmost path, top down, then the pages bottom up.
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
    // Values that fill the temp file fail part way at different points; the abort gives back every extent.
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

/* An upsert and a delete over entries holding large values each free the old value once, in their edit; the release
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
        // The install and the publication of the value's owner in one edit.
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
    // Every page of both values came back, short of what the trees and the map still hold.
    CN_CHECK(test->s.sm->free_pages + 40 >= free_start);
}

CN_TEST(u_bt_lob_replace_frees)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, replace_body, test));
    bt_test_stop(test);
}

/* ---- u_bt_height_5_6 ---- */

/* Keys of cells first and last of the level-1 page that holds probe, copied; last stops at the page's last cell. */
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

/* Every id below n once, in order, with seed 1 inside [from, to) and 0 elsewhere. */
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

/* Keys whose separators keep their full length grow a tree to heights 5 and 6, root split by root split; at each a
 * drain splice replaces two children of a level-1 page, and every key reads back. */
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

CN_TEST(u_bt_height_5_6)
{
    struct bt_test *test = &build_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, tall_body, test));
    bt_test_stop(test);
}
