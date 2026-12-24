/* Point writes and cursors against a model, tree shape under adversarial orders, full-length separators, key groups,
 * restarts after misses, and cursors across same-epoch shifts and releases. */
#include "bt_internal.h"
#include "bt_test.h"

#include <math.h>

enum : uint32_t { OPS_IDS = 1500, TREE_ID = 77, KEY_BYTES = 600 };

static struct bt_test ops_test;

CN_TEST(u_bt_cell_overlap)
{
    static uint8_t page[FMT_PAGE_SIZE];
    static const uint8_t bytes[187] = {1};
    leaf_init(page);
    cn_slice key = {bytes, 1};
    leaf_insert(page, 0, key, (cn_slice){bytes, 59}, false);
    leaf_insert(page, 0, key, (cn_slice){bytes, sizeof bytes}, false);
    CN_CHECK(page_room(page, false) == FMT_PAGE_SIZE - LEAF_SLOTS_AT - 4 - 64 - 192);
    // Extend the second allocation by one byte into its neighbour.
    pg_put16(page + pg_u16(page + LEAF_SLOTS_AT) + 2, sizeof bytes + 1);
    CN_CHECK(page_room(page, false) == UINT32_MAX);
}

CN_TEST(u_bt_leaf_merge)
{
    static uint8_t page[FMT_PAGE_SIZE];
    static const uint8_t bytes[1000] = {0};
    static const uint8_t keys[] = {1, 2, 3, 4, 5};
    leaf_init(page);
    leaf_insert(page, 0, (cn_slice){keys + 1, 1}, (cn_slice){bytes, 1000}, false);
    leaf_insert(page, 1, (cn_slice){keys + 3, 1}, (cn_slice){bytes, 1000}, false);
    struct bt_update items[3];
    for (uint32_t i = 0; i < 3; i++) items[i] = (struct bt_update){{keys + 2 * i, 1}, {bytes, i == 2 ? 675 : 676}};
    CN_CHECK(leaf_insert_sorted(page, 0, items, 3, page_room(page, false)) == 3);
    CN_CHECK(page_room(page, false) == 0);
    for (uint32_t i = 0; i < 5; i++) {
        struct fmt_leaf_cell cell;
        CN_CHECK(leaf_cell(page, i, &cell) && cell.key.len == 1 && cell.key.ptr[0] == keys[i]);
    }
}

struct shape {
    uint64_t leaves, entries, pages;
    uint32_t min_children; /* of inner pages other than the root */
    uint32_t root_children;
    bool ordered;
    bool roomy; /* every inner page could take one more cell */
};

static uint8_t shape_copies[40][FMT_PAGE_SIZE];

static uint32_t rd16(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

/* Walks the tree from a copy of each page and checks the key order across leaves. */
static bool shape_walk(struct bt_test *test, const bt_tree *tree, fmt_pref pref, uint32_t level, uint32_t height,
                       struct shape *out, uint8_t *last, uint32_t *last_len)
{
    buf_frame *frame = nullptr;
    uint8_t type = level > 0 ? FMT_PAGE_INNER : tree->ref.leaf_kind;
    if (buf_fix(bt_test_pool(test), test->s.file.slot, pref, type, tree->tree_id, BUF_SHARED, &frame) != CN_OK)
        return false;
    uint8_t *page = shape_copies[level];
    memcpy(page, buf_data(frame), FMT_PAGE_SIZE);
    buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
    out->pages++;
    uint32_t n = rd16(page + 28);
    if (level == 0) {
        out->leaves++;
        if (type == FMT_PAGE_LEAF_PACKED) return true;
        for (uint32_t i = 0; i < n; i++) {
            struct fmt_leaf_cell cell;
            base_cursor cur = {page + rd16(page + 34 + (size_t)2 * i), page + FMT_PAGE_SIZE};
            if (!fmt_leaf_cell_decode(&cur, &cell)) return false;
            if (out->entries > 0) {
                size_t len = *last_len < cell.key.len ? *last_len : cell.key.len;
                int cmp = memcmp(last, cell.key.ptr, len);
                if (cmp > 0 || (cmp == 0 && *last_len >= cell.key.len)) out->ordered = false;
            }
            memcpy(last, cell.key.ptr, cell.key.len);
            *last_len = (uint32_t)cell.key.len;
            out->entries++;
        }
        return true;
    }
    if (level + 1 == height) {
        out->root_children = n;
    } else if (n < out->min_children) {
        out->min_children = n;
    }
    for (uint32_t i = 0; i < n; i++) {
        // The copy of this level stays while the children below reuse the lower copies.
        struct fmt_inner_cell cell;
        base_cursor cur = {page + rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
        if (!fmt_inner_cell_decode(&cur, &cell) || (i == 0) != (cell.key.len == 0)) return false;
        if (!shape_walk(test, tree, cell.child, level - 1, height, out, last, last_len)) return false;
    }
    return true;
}

static bool shape_of(struct bt_test *test, const bt_tree *tree, struct shape *out)
{
    static uint8_t last[KEY_BYTES];
    uint32_t last_len = 0;
    *out = (struct shape){.min_children = UINT32_MAX, .ordered = true, .roomy = true};
    if (tree->ref.root.page_id == 0) return true;
    return shape_walk(test, tree, tree->ref.root, tree->ref.height - 1u, tree->ref.height, out, last, &last_len);
}

/* ---- u_bt_ops ---- */

static struct {
    bool present[OPS_IDS];
    uint64_t seed[OPS_IDS];
    uint32_t len[OPS_IDS];
} model;

struct family {
    uint32_t prefix, pad_mod;
};

static cn_slice fam_key(uint8_t *buf, const struct family *fam, uint64_t id)
{
    return bt_test_key(buf, id, fam->prefix, fam->pad_mod == 0 ? 0 : (uint32_t)(id * 7 % fam->pad_mod));
}

/* The present id nearest to id in mode's direction, or -1. */
static int64_t model_find(int64_t id, uint8_t mode)
{
    int64_t step = mode == BT_GE || mode == BT_GT ? 1 : -1;
    int64_t i = mode == BT_GT ? id + 1 : mode == BT_LT ? id - 1 : id;
    for (; i >= 0 && i < OPS_IDS; i += step)
        if (model.present[i]) return i;
    return -1;
}

static bool entry_is(bt_cursor *cur, const struct family *fam, int64_t id)
{
    cn_slice key, val;
    bool lob = true;
    uint8_t want[KEY_BYTES], vbuf[1024];
    if (bt_entry(cur, &key, &val, &lob) != CN_OK || lob) return false;
    cn_slice want_key = fam_key(want, fam, (uint64_t)id),
             want_val = bt_test_val(vbuf, (uint64_t)id, model.seed[id], model.len[id]);
    return key.len == want_key.len && memcmp(key.ptr, want_key.ptr, want_key.len) == 0 && val.len == want_val.len &&
           (want_val.len == 0 || memcmp(val.ptr, want_val.ptr, want_val.len) == 0);
}

static void ops_run(struct bt_test *test, const struct family *fam, uint64_t rng, int *failed)
{
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    memset(&model, 0, sizeof model);
    static uint8_t kbuf[KEY_BYTES], vbuf[1024];
    static bt_cursor cur;
    for (uint32_t step = 0; step < 6000; step++) {
        uint64_t row = bt_test_rand(&rng);
        int64_t id = (int64_t)(row % OPS_IDS);
        cn_slice key = fam_key(kbuf, fam, (uint64_t)id);
        switch (row / OPS_IDS % 8) {
        case 0:
        case 1:
        case 2: {
            uint32_t len = (uint32_t)(row / 16384 % 1001);
            CN_CHECK(bt_test_put(test, &tree, key, bt_test_val(vbuf, (uint64_t)id, step, len), BT_PUT_UPSERT) == CN_OK);
            model.present[id] = true;
            model.seed[id] = step;
            model.len[id] = len;
            break;
        }
        case 3: {
            cn_status status = bt_test_del(test, &tree, key);
            CN_CHECK(status == (model.present[id] ? CN_OK : CN_EOF));
            model.present[id] = false;
            break;
        }
        case 4:
            if (row % 50 == 0) {
                bt_test_publish(test);
                CN_CHECK(bt_test_release(test) == CN_OK);
            }
            break;
        default: {
            uint8_t mode = (uint8_t)(row / 64 % 4);
            int64_t want = model_find(id, mode);
            cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, key, mode);
            CN_CHECK(status == (want < 0 ? CN_EOF : CN_OK));
            bool forward = mode == BT_GE || mode == BT_GT;
            for (uint32_t k = 0; want >= 0 && k < 6; k++) {
                CN_CHECK(entry_is(&cur, fam, want));
                bool next = (row >> (k + 20) & 1) != 0 ? !forward : forward;
                want = model_find(want, next ? BT_GT : BT_LT);
                status = next ? bt_next(&cur) : bt_prev(&cur);
                CN_CHECK(status == (want < 0 ? CN_EOF : CN_OK));
            }
            bt_cursor_close(&cur);
            break;
        }
        }
    }
    struct shape shape;
    uint64_t present = 0;
    for (uint32_t i = 0; i < OPS_IDS; i++) present += model.present[i];
    CN_CHECK(shape_of(test, &tree, &shape) && shape.ordered && shape.entries == present);
    CN_CHECK(atomic_load(&tree.n_entries) == present);
    CN_CHECK(tree.ref.height < 2 || (shape.min_children >= 3 && shape.root_children >= 2));
}

static void ops_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    const struct family short_keys = {0, 60}, long_keys = {504, 0};
    ops_run(test, &short_keys, 11, failed);
    if (*failed) return;
    ops_run(test, &long_keys, 12, failed);
}

CN_TEST(u_bt_ops)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, ops_body, test));
    bt_test_stop(test);
}

/* ---- u_bt_height_adversarial, u_bt_split_down ---- */

static void height_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    uint8_t kbuf[KEY_BYTES], vbuf[16];
    for (uint32_t order = 0; order < 3; order++) {
        bt_tree tree;
        const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
        bt_tree_init(&tree, &empty, TREE_ID + order, 0);
        const uint32_t n = 3000;
        for (uint32_t i = 0; i < n; i++) {
            // Ascending, descending, and alternating ends that meet in the middle.
            uint64_t id = order == 0 ? i : order == 1 ? n - 1 - i : i % 2 == 0 ? i / 2 : n - 1 - i / 2;
            uint64_t pages = atomic_load(&tree.n_pages);
            uint32_t height = tree.ref.height;
            CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 504, 0), bt_test_val(vbuf, id, 0, 16),
                                 BT_PUT_UPSERT) == CN_OK);
            // Splits happen on the way down: at most one page per level, and a new root.
            CN_CHECK(atomic_load(&tree.n_pages) <= pages + height + 1);
            if (i % 500 == 0) bt_test_publish(test);
        }
        struct shape shape;
        CN_CHECK(shape_of(test, &tree, &shape) && shape.ordered && shape.entries == n);
        CN_CHECK(shape.min_children >= 3 && shape.root_children >= 2);
        CN_CHECK(tree.ref.height <= 2 + log((double)shape.leaves / 2) / log(3.0) + 1e-9);
        // A delta trim: nine keys in ten go, each followed by the merges on its path.
        for (uint32_t id = 0; id < n; id++) {
            if (id % 10 == 0) continue;
            cn_slice key = bt_test_key(kbuf, id, 504, 0);
            CN_CHECK(bt_test_del(test, &tree, key) == CN_OK);
            struct sm_edit *edit = &test->s.edit;
            CN_CHECK(bt_test_begin(test, edit, &tree, 1) == CN_OK);
            CN_CHECK(bt_test_end(test, edit, bt_rebalance(bt_test_pool(test), test->s.sm, edit, &tree, key)) == CN_OK);
            if (id % 500 == 0) bt_test_publish(test);
        }
        CN_CHECK(shape_of(test, &tree, &shape) && shape.ordered && shape.entries == n / 10);
        CN_CHECK(shape.min_children >= 3 && (tree.ref.height == 1 || shape.root_children >= 2));
        CN_CHECK(shape.leaves <= shape.entries / 2 + 1 && atomic_load(&tree.n_pages) == shape.pages);
        CN_CHECK(tree.ref.height <= 2 + log((double)shape.leaves / 2) / log(3.0) + 1e-9);
        CN_CHECK(bt_test_release(test) == CN_OK);
    }
}

static uint32_t path_of(struct bt_test *test, const bt_tree *tree, cn_slice key, fmt_pref *path);
static bool value_is(struct bt_test *test, const bt_tree *tree, cn_slice key, cn_slice want);

static fmt_pref leaf_holding(struct bt_test *test, const bt_tree *tree, cn_slice key)
{
    fmt_pref path[FMT_TREE_HEIGHT_MAX];
    uint32_t n = path_of(test, tree, key, path);
    return n == 0 ? (fmt_pref){0} : path[n - 1];
}

/* Two leaves merge only when their bytes fit in one page: a one-key left leaf beside a full right one that loses a key
 * at a time, each step 22 bytes, below the 34 bytes of slot header that a careless fit test would count as room. */
static void merge_edge_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    uint8_t kbuf[KEY_BYTES], vbuf[16];
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    struct shape shape = {0};
    bt_tree probe, tree;
    bt_tree_init(&probe, &empty, TREE_ID + 5, 0);
    uint32_t n = 0;
    for (; shape.leaves < 3; n++) {
        CN_CHECK(bt_test_put(test, &probe, bt_test_key(kbuf, n, 0, 0), bt_test_val(vbuf, n, 0, 8), BT_PUT_UPSERT) ==
                 CN_OK);
        CN_CHECK(shape_of(test, &probe, &shape));
    }
    // The key that made the third leaf did not fit in the second one. Without it, that leaf is full.
    bt_tree_init(&tree, &empty, TREE_ID + 6, 0);
    for (uint32_t id = 0; id + 1 < n; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 8), BT_PUT_UPSERT) ==
                 CN_OK);
    CN_CHECK(shape_of(test, &tree, &shape) && shape.leaves == 2);
    fmt_pref left = leaf_holding(test, &tree, bt_test_key(kbuf, 0, 0, 0));
    uint32_t first_right = 1;
    for (; bt_test_pref_eq(leaf_holding(test, &tree, bt_test_key(kbuf, first_right, 0, 0)), left); first_right++)
        CN_CHECK(bt_test_del(test, &tree, bt_test_key(kbuf, first_right, 0, 0)) == CN_OK);
    uint32_t last = n - 2;
    for (;;) {
        struct sm_edit *edit = &test->s.edit;
        CN_CHECK(bt_test_begin(test, edit, &tree, 1) == CN_OK);
        CN_CHECK(bt_test_end(test, edit,
                             bt_rebalance(bt_test_pool(test), test->s.sm, edit, &tree, bt_test_key(kbuf, 0, 0, 0))) ==
                 CN_OK);
        CN_CHECK(shape_of(test, &tree, &shape) && shape.ordered && shape.entries == 2 + last - first_right);
        if (shape.leaves == 1 || last == first_right) break;
        CN_CHECK(bt_test_del(test, &tree, bt_test_key(kbuf, last--, 0, 0)) == CN_OK);
    }
    CN_CHECK(shape.leaves == 1 && last > first_right + 100);
    CN_CHECK(value_is(test, &tree, bt_test_key(kbuf, 0, 0, 0), bt_test_val(vbuf, 0, 0, 8)));
    for (uint32_t id = first_right; id <= last; id++)
        CN_CHECK(value_is(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 8)));
    CN_CHECK(bt_test_release(test) == CN_OK);
}

CN_TEST(u_bt_height_adversarial)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, height_body, test));
    CN_CHECK(buf_test_run(&test->s.base, 1, merge_edge_body, test));
    bt_test_stop(test);
}

/* A full path: every insert into a tree of full-length separators splits at most one page per level, before it
 * descends, and leaves no inner page that a split below would overflow. */
static void split_down_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES], vbuf[1000];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    uint64_t rng = 5;
    for (uint32_t i = 0; i < 4000; i++) {
        uint64_t id = bt_test_rand(&rng) % 100000;
        uint64_t pages = atomic_load(&tree.n_pages);
        uint32_t height = tree.ref.height;
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 504, 0), bt_test_val(vbuf, id, i, 1000),
                             BT_PUT_UPSERT) == CN_OK);
        CN_CHECK(atomic_load(&tree.n_pages) <= pages + height + 1);
    }
    struct shape shape;
    CN_CHECK(shape_of(test, &tree, &shape) && shape.ordered && shape.min_children >= 3);
}

CN_TEST(u_bt_split_down)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, split_down_body, test));
    bt_test_stop(test);
}

/* ---- u_bt_separator_full_length ---- */

/* 512-byte logical key and 12-byte version suffix. */
static cn_slice version_key(uint8_t *buf, uint32_t version)
{
    memset(buf, 'K', 512);
    memset(buf + 512, 0, 12);
    for (uint32_t i = 0; i < 4; i++) buf[520 + i] = (uint8_t)(version >> (24 - 8 * i));
    return (cn_slice){buf, 524};
}

static void separator_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    uint8_t kbuf[KEY_BYTES], vbuf[8];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    for (uint32_t ver = 0; ver < 10000; ver++) {
        uint32_t version = (ver * 7919) % 10000;
        CN_CHECK(bt_test_put(test, &tree, version_key(kbuf, version), bt_test_val(vbuf, version, 0, 8),
                             BT_PUT_UPSERT) == CN_OK);
    }
    struct shape shape;
    CN_CHECK(shape_of(test, &tree, &shape) && shape.ordered && shape.entries == 10000);
    CN_CHECK(shape.min_children >= 3 && shape.root_children >= 2);
    // Every version is found, and a walk from the first one reads them all in order.
    static bt_cursor cur;
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, version_key(kbuf, 0), BT_GE) == CN_OK);
    for (uint32_t ver = 0; ver < 10000; ver++) {
        cn_slice key, val;
        bool lob = false;
        CN_CHECK(bt_entry(&cur, &key, &val, &lob) == CN_OK && key.len == 524);
        CN_CHECK(memcmp(key.ptr, version_key(kbuf, ver).ptr, 524) == 0);
        CN_CHECK(bt_next(&cur) == (ver + 1 < 10000 ? CN_OK : CN_EOF));
    }
    for (uint32_t ver = 0; ver < 10000; ver += 97) {
        cn_slice key, val;
        bool lob = false;
        CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, version_key(kbuf, ver), BT_LE) == CN_OK);
        CN_CHECK(bt_entry(&cur, &key, &val, &lob) == CN_OK && memcmp(key.ptr, kbuf, 524) == 0);
    }
    bt_cursor_close(&cur);
}

CN_TEST(u_bt_separator_full_length)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, separator_body, test));
    bt_test_stop(test);
}

/* ---- u_bt_group_walk ---- */

static cn_slice group_key(uint8_t *buf, uint32_t group, uint32_t version)
{
    memset(buf, 'G', 200);
    for (uint32_t i = 0; i < 4; i++) buf[200 + i] = (uint8_t)(group >> (24 - 8 * i));
    memset(buf + 204, 0, 8);
    for (uint32_t i = 0; i < 4; i++) buf[212 + i] = (uint8_t)(version >> (24 - 8 * i));
    return (cn_slice){buf, 216};
}

static void group_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES], vbuf[1000];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    // Group 5 has 20 versions of 900-byte values, about four per leaf, so five leaves.
    for (uint32_t grp = 0; grp < 10; grp++)
        for (uint32_t ver = 0; ver < (grp == 5 ? 20u : 6u); ver++)
            CN_CHECK(bt_test_put(test, &tree, group_key(kbuf, grp, ver), bt_test_val(vbuf, grp, ver, 900),
                                 BT_PUT_UPSERT) == CN_OK);
    struct shape shape;
    CN_CHECK(shape_of(test, &tree, &shape) && shape.leaves >= 9);
    uint8_t prefix[204];
    memcpy(prefix, group_key(kbuf, 5, 0).ptr, 204);
    static bt_cursor cur;
    cn_status status = bt_group_first(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){prefix, 204});
    uint32_t seen = 0;
    for (; status == CN_OK; status = bt_group_next(&cur, (cn_slice){prefix, 204})) {
        cn_slice key, val;
        bool lob = false;
        CN_CHECK(bt_entry(&cur, &key, &val, &lob) == CN_OK);
        CN_CHECK(memcmp(key.ptr, group_key(kbuf, 5, seen).ptr, 216) == 0);
        seen++;
        // Other keys change between the steps: the neighbours of the group grow and shrink.
        uint32_t grp = seen % 2 == 0 ? 4 : 6;
        CN_CHECK(bt_test_put(test, &tree, group_key(kbuf, grp, 100 + seen), bt_test_val(vbuf, grp, seen, 900),
                             BT_PUT_UPSERT) == CN_OK);
        if (seen % 3 == 0) CN_CHECK(bt_test_del(test, &tree, group_key(kbuf, grp, seen % 6)) != CN_ERR_CORRUPT_PAGE);
    }
    CN_CHECK(status == CN_EOF && seen == 20);
    bt_cursor_close(&cur);
}

CN_TEST(u_bt_group_walk)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, group_body, test));
    bt_test_stop(test);
}

/* ---- misses ---- */

/* References from root to key's leaf. */
static uint32_t path_of(struct bt_test *test, const bt_tree *tree, cn_slice key, fmt_pref *path)
{
    fmt_pref pref = tree->ref.root;
    uint32_t n = 0;
    for (uint32_t level = tree->ref.height; level-- > 0;) {
        path[n++] = pref;
        if (level == 0) break;
        buf_frame *frame = nullptr;
        if (buf_fix(bt_test_pool(test), test->s.file.slot, pref, FMT_PAGE_INNER, tree->tree_id, BUF_SHARED, &frame) !=
            CN_OK)
            return 0;
        const uint8_t *page = buf_data(frame);
        uint32_t count = rd16(page + 28), pick = 0;
        for (uint32_t i = 1; i < count; i++) {
            struct fmt_inner_cell cell;
            base_cursor cur = {page + rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
            bool decoded = fmt_inner_cell_decode(&cur, &cell);
            size_t len = cell.key.len < key.len ? cell.key.len : key.len;
            int cmp = memcmp(cell.key.ptr, key.ptr, len);
            if (decoded && (cmp < 0 || (cmp == 0 && cell.key.len <= key.len))) pick = i;
        }
        struct fmt_inner_cell cell;
        base_cursor cur = {page + rd16(page + 32 + (size_t)2 * pick), page + FMT_PAGE_SIZE};
        bool decoded = fmt_inner_cell_decode(&cur, &cell);
        buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
        if (!decoded) return 0;
        pref = cell.child;
    }
    return n;
}

/* Writes every dirty page, then drops page's frame, so that its next fix misses. */
static bool evict(struct bt_test *test, fmt_pref page)
{
    bt_test_publish(test);
    uint64_t epoch = buf_epoch(bt_test_pool(test), test->s.file.slot);
    if (buf_flush_gen(bt_test_pool(test), test->s.file.slot, epoch - 1) != CN_OK) return false;
    return buf_test_evicts(bt_test_pool(test), test->s.file.slot, page.page_id);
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

static void restart_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES], vbuf[1000];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    for (uint64_t id = 0; id < 400; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id * 2, 300, 0), bt_test_val(vbuf, id, 0, 400),
                             BT_PUT_UPSERT) == CN_OK);
    CN_CHECK(tree.ref.height >= 3);
    uint32_t height = tree.ref.height;
    for (uint32_t level = 0; level < height; level++) {
        // One statement: k = 1 then k = 2, and +1 twice on a sum. The second of each comes after a miss at level.
        uint64_t kid = 101 + 2 * level, sid = 501 + 2 * level;
        uint8_t one[1] = {1}, two[1] = {2}, inc[9] = {0x02, 1}, sum[9] = {0x02, 2};
        cn_slice key = bt_test_key(kbuf, kid, 300, 0);
        uint8_t sbuf[KEY_BYTES];
        cn_slice skey = bt_test_key(sbuf, sid, 300, 0);
        CN_CHECK(bt_test_put(test, &tree, key, (cn_slice){one, 1}, BT_PUT_UPSERT) == CN_OK);
        CN_CHECK(bt_test_put(test, &tree, skey, (cn_slice){inc, 9}, BT_PUT_ADD) == CN_OK);
        fmt_pref path[40];
        CN_CHECK(path_of(test, &tree, key, path) == height);
        CN_CHECK(evict(test, path[height - 1 - level]));
        uint64_t misses = buf_test_stats(&test->s.base).misses;
        CN_CHECK(bt_test_put(test, &tree, key, (cn_slice){two, 1}, BT_PUT_UPSERT) == CN_OK);
        CN_CHECK(buf_test_stats(&test->s.base).misses > misses);
        CN_CHECK(path_of(test, &tree, skey, path) == height);
        CN_CHECK(evict(test, path[height - 1 - level]));
        CN_CHECK(bt_test_put(test, &tree, skey, (cn_slice){inc, 9}, BT_PUT_ADD) == CN_OK);
        CN_CHECK(value_is(test, &tree, key, (cn_slice){two, 1}));
        CN_CHECK(value_is(test, &tree, skey, (cn_slice){sum, 9}));
    }
    // An increment that would pass INT64_MAX is refused before any change.
    uint8_t big[9] = {0x02, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f}, one[9] = {0x02, 1};
    cn_slice key = bt_test_key(kbuf, 9001, 300, 0);
    CN_CHECK(bt_test_put(test, &tree, key, (cn_slice){big, 9}, BT_PUT_ADD) == CN_OK);
    CN_CHECK(bt_test_put(test, &tree, key, (cn_slice){one, 9}, BT_PUT_ADD) == CN_ERR_ARGUMENT);
    CN_CHECK(value_is(test, &tree, key, (cn_slice){big, 9}));
}

CN_TEST(u_bt_restart_no_double_apply)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, restart_body, test));
    bt_test_stop(test);
}

/* Under a key guard nothing waits. A missing leaf gives CN_MISS with no pin and no change, and the call works after
 * bt_miss_wait. */
static void guard_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES], vbuf[1000];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    for (uint64_t id = 0; id < 200; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 600), BT_PUT_UPSERT) ==
                 CN_OK);
    cn_slice key = bt_test_key(kbuf, 77, 0, 0);
    fmt_pref path[40];
    uint32_t height = path_of(test, &tree, key, path);
    CN_CHECK(height >= 2 && evict(test, path[height - 1]));
    static bt_cursor cur;
    uint64_t reads = buf_test_stats(&test->s.base).pages_read;
    // The caller's key guard is held across the miss: no I/O may start under it.
    static _Atomic uint32_t guard;
    sch_latch_excl(&guard, OS_RANK_KEY_GUARD);
    cn_status first = bt_group_first(&cur, bt_test_pool(test), test->s.sm, &tree, key);
    sch_latch_release_excl(&guard, OS_RANK_KEY_GUARD);
    CN_CHECK(first == CN_MISS);
    CN_CHECK(bt_miss_wait(&cur) == CN_OK);
    CN_CHECK(buf_test_stats(&test->s.base).pages_read > reads);
    CN_CHECK(bt_group_first(&cur, bt_test_pool(test), test->s.sm, &tree, key) == CN_OK);
    CN_CHECK(bt_group_next(&cur, key) == CN_EOF);
    bt_cursor_close(&cur);
    // A group that spans several leaves must not prefetch the evicted leaf under the guard.
    CN_CHECK(evict(test, path[height - 1]));
    cn_slice prefix = {kbuf, 7};
    sch_latch_excl(&guard, OS_RANK_KEY_GUARD);
    first = bt_group_first(&cur, bt_test_pool(test), test->s.sm, &tree, prefix);
    uint32_t seen = 0;
    while (first == CN_OK) {
        seen++;
        first = bt_group_next(&cur, prefix);
    }
    sch_latch_release_excl(&guard, OS_RANK_KEY_GUARD);
    CN_CHECK(first == CN_MISS && seen > 50);
    CN_CHECK(bt_miss_wait(&cur) == CN_OK);
    // An install under the guard: the miss changes no entry, and the retried call applies it once.
    height = path_of(test, &tree, key, path);
    CN_CHECK(evict(test, path[height - 1]));
    uint64_t entries = atomic_load(&tree.n_entries);
    struct sm_edit *edit = &test->s.edit;
    uint8_t one[1] = {9};
    CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
    cn_status status = bt_put(bt_test_pool(test), test->s.sm, edit, &tree, bt_test_key(kbuf, 1077, 0, 0),
                              (cn_slice){one, 1}, BT_PUT_UPSERT, &cur);
    bool missed = status == CN_MISS && atomic_load(&tree.n_entries) == entries;
    CN_CHECK(bt_test_end(test, edit, status == CN_MISS ? CN_OK : status) == CN_OK);
    CN_CHECK(missed || status == CN_OK);
    if (missed) {
        CN_CHECK(bt_miss_wait(&cur) == CN_OK);
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, 1077, 0, 0), (cn_slice){one, 1}, BT_PUT_UPSERT) == CN_OK);
    }
    CN_CHECK(atomic_load(&tree.n_entries) == entries + 1);
    static uint8_t keys[8][KEY_BYTES];
    struct bt_update items[8];
    for (uint32_t i = 0; i < 8; i++) items[i] = (struct bt_update){bt_test_key(keys[i], 1100 + i, 0, 0), {one, 1}};
    uint32_t done = 0;
    CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
    status = bt_put_leaf(bt_test_pool(test), test->s.sm, edit, &tree, items, 8, 0, &cur, &done);
    CN_CHECK(bt_test_end(test, edit, status) == CN_OK && done == 8);
    CN_CHECK(atomic_load(&tree.n_entries) == entries + 9);
    // Retrying an aborted batch changes its suffix without growing the tree.
    for (uint32_t i = 0; i < 8; i++) {
        cn_slice logical = bt_test_key(keys[i], 1200 + i, 0, 0);
        uint8_t *suffix = keys[i] + logical.len;
        memset(suffix, 0xff, FMT_VERSION_SUFFIX_BYTES);
        suffix[7] = 0xfa;
        items[i].key = (cn_slice){keys[i], logical.len + FMT_VERSION_SUFFIX_BYTES};
        CN_CHECK(bt_test_put(test, &tree, items[i].key, items[i].value, BT_PUT_UPSERT) == CN_OK);
        suffix[7] = 0xf9;
    }
    CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
    status = bt_put_leaf(bt_test_pool(test), test->s.sm, edit, &tree, items, 8, 5, &cur, &done);
    CN_CHECK(bt_test_end(test, edit, status) == CN_OK && done == 8);
    CN_CHECK(atomic_load(&tree.n_entries) == entries + 17);
    for (uint32_t i = 0; i < 8; i++) {
        CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, items[i].key, BT_GE) == CN_OK);
        cn_slice value;
        bool lob;
        CN_CHECK(bt_entry(&cur, &key, &value, &lob) == CN_OK && !lob && value.len == 1 && value.ptr[0] == 9);
        CN_CHECK(key.len == items[i].key.len && memcmp(key.ptr, items[i].key.ptr, key.len) == 0);
        bt_cursor_close(&cur);
    }
}

CN_TEST(u_bt_guard_miss)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, guard_body, test));
    bt_test_stop(test);
}

/* Under a key guard no page is written. With every frame dirty and the cache unable to grow, a write returns CN_MISS
 * with no change instead of cleaning. bt_miss_wait then cleans, and the retried write applies once. */
static void guard_frame_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES], vbuf[1000];
    static mem_slab held[1024];
    static bt_cursor cur;
    static _Atomic uint32_t guard;
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    for (uint64_t id = 0; id < 50; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 600), BT_PUT_UPSERT) ==
                 CN_OK);
    // The cache keeps the frames it has and takes no more.
    mem_runtime *runtime = test->s.base.runtime;
    mem_account hog = 0;
    uint32_t n_held = 0;
    CN_CHECK(mem_account_open(runtime, 0, 1024, &hog) == CN_OK);
    while (n_held < 1024 && mem_slab_get(runtime, hog, &held[n_held]) == CN_OK) n_held++;
    struct sm_edit *edit = &test->s.edit;
    uint64_t id = 1000;
    cn_status status = CN_OK;
    for (; id < 20000 && status == CN_OK; id++) {
        uint64_t entries = atomic_load(&tree.n_entries);
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        sch_latch_excl(&guard, OS_RANK_KEY_GUARD);
        status = bt_put(bt_test_pool(test), test->s.sm, edit, &tree, bt_test_key(kbuf, id, 0, 0),
                        bt_test_val(vbuf, id, 0, 600), BT_PUT_UPSERT, &cur);
        sch_latch_release_excl(&guard, OS_RANK_KEY_GUARD);
        CN_CHECK(bt_test_end(test, edit, status == CN_MISS ? CN_OK : status) == CN_OK);
        CN_CHECK(status == CN_OK || (status == CN_MISS && atomic_load(&tree.n_entries) == entries));
    }
    CN_CHECK(status == CN_MISS);
    id--;
    // The caller's loop: each turn holds nothing while bt_miss_wait cleans, then takes the guard again.
    uint32_t turns = 0;
    for (; status == CN_MISS && turns < 1000; turns++) {
        CN_CHECK(bt_miss_wait(&cur) == CN_OK);
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        sch_latch_excl(&guard, OS_RANK_KEY_GUARD);
        status = bt_put(bt_test_pool(test), test->s.sm, edit, &tree, bt_test_key(kbuf, id, 0, 0),
                        bt_test_val(vbuf, id, 0, 600), BT_PUT_UPSERT, &cur);
        sch_latch_release_excl(&guard, OS_RANK_KEY_GUARD);
        CN_CHECK(bt_test_end(test, edit, status == CN_MISS ? CN_OK : status) == CN_OK);
    }
    CN_CHECK(status == CN_OK);
    CN_CHECK(atomic_load(&tree.n_entries) == 50 + (id - 1000) + 1);
    CN_CHECK(value_is(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 600)));
    // After a publish, every page that a delete or a balance changes is copied first, into frames that the full cache
    // lacks.
    bt_test_publish(test);
    uint32_t missed = 0;
    for (uint64_t del = 1000; del <= id; del++) {
        status = CN_MISS;
        for (turns = 0; status == CN_MISS && turns < 1000; turns++) {
            if (turns > 0) CN_CHECK(bt_miss_wait(&cur) == CN_OK);
            CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
            sch_latch_excl(&guard, OS_RANK_KEY_GUARD);
            status = bt_del(bt_test_pool(test), test->s.sm, edit, &tree, bt_test_key(kbuf, del, 0, 0), &cur);
            sch_latch_release_excl(&guard, OS_RANK_KEY_GUARD);
            CN_CHECK(bt_test_end(test, edit, status == CN_MISS ? CN_OK : status) == CN_OK);
            missed += status == CN_MISS;
        }
        CN_CHECK(status == CN_OK);
    }
    CN_CHECK(missed > 0 && atomic_load(&tree.n_entries) == 50);
    for (uint32_t i = 0; i < n_held; i++) mem_slab_put(runtime, hog, held[i]);
    mem_account_close(runtime, hog);
    (void)failed;
}

CN_TEST(u_bt_guard_no_frame)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, guard_frame_body, test));
    bt_test_stop(test);
}

/* A resumed group check: after each key of a group over several cold leaves, one seek and the rest of the walk give the
 * same entries as one walk from the start. */
static void seek_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint8_t kbuf[KEY_BYTES], vbuf[1000], last[KEY_BYTES];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    for (uint32_t grp = 0; grp < 6; grp++)
        for (uint32_t ver = 0; ver < (grp == 3 ? 20u : 4u); ver++)
            CN_CHECK(bt_test_put(test, &tree, group_key(kbuf, grp, ver), bt_test_val(vbuf, grp, ver, 900),
                                 BT_PUT_UPSERT) == CN_OK);
    fmt_pref leaves[20], path[40];
    uint32_t n_leaves = 0;
    for (uint32_t ver = 0; ver < 20; ver++) {
        uint32_t height = path_of(test, &tree, group_key(kbuf, 3, ver), path);
        CN_CHECK(height >= 2);
        if (n_leaves == 0 || leaves[n_leaves - 1].page_id != path[height - 1].page_id)
            leaves[n_leaves++] = path[height - 1];
    }
    CN_CHECK(n_leaves >= 4);
    uint8_t prefix[204];
    memcpy(prefix, group_key(kbuf, 3, 0).ptr, 204);
    const cn_slice pre = {prefix, 204};
    static bt_cursor cur;
    cn_status status = bt_group_first(&cur, bt_test_pool(test), test->s.sm, &tree, pre);
    CN_CHECK(status == CN_OK);
    uint64_t misses = 0;
    for (int32_t i = -1; i < 20; i++) {
        for (uint32_t lvl = 0; lvl < n_leaves; lvl++) (void)evict(test, leaves[lvl]);
        cn_slice after = pre;
        if (i >= 0) {
            memcpy(last, group_key(kbuf, 3, (uint32_t)i).ptr, 216);
            after = (cn_slice){last, 216};
        }
        uint32_t want = (uint32_t)(i + 1);
        status = bt_group_seek(&cur, pre, after);
        while (status == CN_OK || status == CN_MISS) {
            if (status == CN_MISS) {
                misses++;
                CN_CHECK(bt_miss_wait(&cur) == CN_OK);
                status = bt_group_seek(&cur, pre, after);
                continue;
            }
            cn_slice key, val;
            bool lob = false;
            CN_CHECK(bt_entry(&cur, &key, &val, &lob) == CN_OK && key.len == 216);
            CN_CHECK(memcmp(key.ptr, group_key(kbuf, 3, want).ptr, 216) == 0);
            want++;
            memcpy(last, key.ptr, key.len);
            after = (cn_slice){last, key.len};
            status = bt_group_next(&cur, pre);
        }
        CN_CHECK(status == CN_EOF && want == 20);
    }
    CN_CHECK(misses >= 21);
    CN_CHECK(bt_group_seek(&cur, pre, group_key(kbuf, 4, 0)) == CN_ERR_ARGUMENT);
    bt_cursor_close(&cur);
}

CN_TEST(u_bt_group_seek)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, seek_body, test));
    bt_test_stop(test);
}

/* ---- cursors across changes ---- */

static void shift_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    uint8_t kbuf[KEY_BYTES], vbuf[16];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    for (uint64_t id = 0; id < 10; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 16), BT_PUT_UPSERT) ==
                 CN_OK);
    CN_CHECK(tree.ref.height == 1);
    static bt_cursor cur;
    cn_slice key, val;
    bool lob = false;
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, bt_test_key(kbuf, 5, 0, 0), BT_GE) == CN_OK);
    fmt_pref leaf = tree.ref.root;
    // The leaf is current: slot 2 goes in place, and the entry of slot 5 moves to slot 4.
    CN_CHECK(bt_test_del(test, &tree, bt_test_key(kbuf, 2, 0, 0)) == CN_OK);
    CN_CHECK(bt_test_pref_eq(tree.ref.root, leaf));
    for (uint64_t id = 6; id < 10; id++) {
        CN_CHECK(bt_next(&cur) == CN_OK && bt_entry(&cur, &key, &val, &lob) == CN_OK);
        CN_CHECK(memcmp(key.ptr, bt_test_key(kbuf, id, 0, 0).ptr, 8) == 0);
    }
    CN_CHECK(bt_next(&cur) == CN_EOF);
    bt_cursor_close(&cur);
}

CN_TEST(u_bt_cursor_same_gen_shift)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, shift_body, test));
    bt_test_stop(test);
}

/* The leaf that a cursor saved is copied, released and reused by another tree, so the next call seeks again. */
static void reuse_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    atomic_store(&test->s.sm->release_gen, UINT64_MAX - 1);
    uint8_t kbuf[KEY_BYTES], vbuf[16];
    bt_tree tree, other;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    bt_tree_init(&other, &empty, TREE_ID + 1, 0);
    for (uint64_t id = 0; id < 10; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 16), BT_PUT_UPSERT) ==
                 CN_OK);
    static bt_cursor cur;
    cn_slice key, val;
    bool lob = false;
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, bt_test_key(kbuf, 4, 0, 0), BT_GE) == CN_OK);
    fmt_pref leaf = tree.ref.root;
    bt_test_publish(test);
    CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, 100, 0, 0), bt_test_val(vbuf, 100, 0, 16), BT_PUT_UPSERT) ==
             CN_OK);
    CN_CHECK(!bt_test_pref_eq(tree.ref.root, leaf));
    bt_test_publish(test);
    bt_test_publish(test);
    CN_CHECK(bt_test_release(test) == CN_OK);
    // Another tree takes pages until it holds the id of the old leaf with a newer generation.
    bool reused = false;
    for (uint64_t id = 0; id < 3000 && !reused; id++) {
        CN_CHECK(bt_test_put(test, &other, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 1, 16), BT_PUT_UPSERT) ==
                 CN_OK);
        buf_frame *frame = nullptr;
        fmt_pref now = {leaf.page_id, buf_epoch(bt_test_pool(test), test->s.file.slot)};
        if (buf_try_fix_resident(bt_test_pool(test), test->s.file.slot, now, BUF_SHARED, &frame)) {
            reused = true;
            buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
        }
    }
    CN_CHECK(reused);
    uint64_t records = sm_corruption_mark(test->s.sm);
    CN_CHECK(bt_next(&cur) == CN_OK && bt_entry(&cur, &key, &val, &lob) == CN_OK);
    CN_CHECK(memcmp(key.ptr, bt_test_key(kbuf, 5, 0, 0).ptr, 8) == 0);
    // A stale saved reference is no corruption.
    CN_CHECK(sm_corruption_mark(test->s.sm) == records);
    bt_cursor_close(&cur);
}

/* A packed leaf is never changed in place, so its cursor sees the release only through the counter that it saved. */
static void packed_reuse_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static struct fmt_block block;
    static struct bt_free_plan plan;
    static bt_cursor cur;
    uint8_t kbuf[KEY_BYTES], vbuf[16], zero[16] = {0};
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_LABEL, FMT_PAGE_LEAF_PACKED, 2, 2,
                            TREE_ID + 2, false) == CN_OK);
    memset(&block, 0, sizeof block);
    block.n_rows = 100;
    block.keyspace = FMT_KS_LABEL;
    block.arity = 2;
    block.key_cols = 2;
    for (uint32_t row = 0; row < 100; row++) block.columns[1][row] = row;
    CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_OK);
    bt_tree tree, other;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height == 1);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    fmt_pref leaf = tree.ref.root;
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){zero, 16}, BT_GE) == CN_OK);
    CN_CHECK(bt_cursor_leaf(&cur) == leaf.page_id);
    // The tree goes and its leaf's id comes back in another tree with a newer generation.
    struct sm_edit *edit = &test->s.edit;
    for (bool done = false; !done;) {
        CN_CHECK(bt_free_tree_plan(&test->ctx, &tree, test->s.sm, 64, &plan) == CN_OK);
        CN_CHECK(bt_test_begin(test, edit, &tree, 2) == CN_OK);
        CN_CHECK(bt_test_end(test, edit,
                             bt_free_tree_step(bt_test_pool(test), test->s.sm, &test->meta, edit, &tree, &plan,
                                               &done)) == CN_OK);
        bt_free_plan_drop(&plan);
    }
    for (uint32_t i = 0; i < 3; i++) bt_test_publish(test);
    CN_CHECK(bt_test_release(test) == CN_OK);
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&other, &empty, TREE_ID + 3, 0);
    bool reused = false;
    for (uint64_t id = 0; id < 3000 && !reused; id++) {
        CN_CHECK(bt_test_put(test, &other, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 1, 16), BT_PUT_UPSERT) ==
                 CN_OK);
        buf_frame *frame = nullptr;
        fmt_pref now = {leaf.page_id, buf_epoch(bt_test_pool(test), test->s.file.slot)};
        reused = buf_try_fix_resident(bt_test_pool(test), test->s.file.slot, now, BUF_SHARED, &frame);
        if (reused) buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
    }
    CN_CHECK(reused);
    uint64_t records = sm_corruption_mark(test->s.sm);
    CN_CHECK(bt_block(&cur, &block) == CN_EOF && sm_corruption_mark(test->s.sm) == records);
    CN_CHECK(bt_next(&cur) == CN_EOF && sm_corruption_mark(test->s.sm) == records && bt_cursor_leaf(&cur) == 0);
    bt_cursor_close(&cur);
}

CN_TEST(u_bt_cursor_release_reuse)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, reuse_body, test));
    CN_CHECK(buf_test_run(&test->s.base, 1, packed_reuse_body, test));
    bt_test_stop(test);
}

/* A forward walk: the reference of each leaf, the separator that starts the next leaf, and whether the next leaf has
 * another level-1 parent. */
static void span_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static bt_cursor cur;
    static uint8_t kbuf[KEY_BYTES], vbuf[16], upper_copy[KEY_BYTES];
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID + 7, 0);
    const uint64_t n = 3000;
    for (uint64_t id = 0; id < n; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 300, 0), bt_test_val(vbuf, id, 0, 16), BT_PUT_UPSERT) ==
                 CN_OK);
    CN_CHECK(tree.ref.height >= 3);
    fmt_pref leaf = {0}, path[FMT_TREE_HEIGHT_MAX], parent = {0};
    cn_slice upper = {0};
    bool last = false, have = false;
    uint64_t leaves = 0, lasts = 0;
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){kbuf, 0}, BT_GE) == CN_OK);
    for (uint64_t id = 0; id < n; id++) {
        cn_slice key = bt_test_key(kbuf, id, 300, 0);
        uint32_t depth = path_of(test, &tree, key, path);
        CN_CHECK(depth == tree.ref.height);
        if (!have || !bt_test_pref_eq(path[depth - 1], leaf)) {
            // A new leaf: the upper bound of the previous one is at or below its first key, and its parent changed if
            // the previous one was the last child.
            CN_CHECK(!have || (upper.len > 0 && memcmp(upper_copy, key.ptr, upper.len) <= 0));
            CN_CHECK(!have || last == !bt_test_pref_eq(path[depth - 2], parent));
            CN_CHECK(bt_cursor_leaf_span(&cur, &leaf, &upper, &last) == CN_OK);
            CN_CHECK(bt_test_pref_eq(leaf, path[depth - 1]) && leaf.page_id == bt_cursor_leaf(&cur));
            memcpy(upper_copy, upper.ptr, upper.len);
            parent = path[depth - 2];
            have = true;
            leaves++;
            lasts += last;
        }
        // Every key of the leaf is below its upper bound.
        CN_CHECK(upper.len == 0 || memcmp(key.ptr, upper_copy, upper.len < key.len ? upper.len : key.len) < 0 ||
                 (memcmp(key.ptr, upper_copy, upper.len < key.len ? upper.len : key.len) == 0 && key.len < upper.len));
        CN_CHECK(bt_next(&cur) == (id + 1 < n ? CN_OK : CN_EOF));
    }
    CN_CHECK(upper.len == 0 && last && leaves > 10 && lasts > 2 && lasts < leaves);
    CN_CHECK(bt_cursor_leaf_span(&cur, &leaf, &upper, &last) == CN_ERR_ARGUMENT);
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, bt_test_key(kbuf, 5, 300, 0), BT_LT) == CN_OK);
    CN_CHECK(bt_cursor_leaf_span(&cur, &leaf, &upper, &last) == CN_ERR_ARGUMENT);
    // A root leaf has no parent. It counts as the last child, with no bound.
    bt_tree_init(&tree, &empty, TREE_ID + 8, 0);
    for (uint64_t id = 0; id < 3; id++)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 300, 0), bt_test_val(vbuf, id, 0, 16), BT_PUT_UPSERT) ==
                 CN_OK);
    CN_CHECK(tree.ref.height == 1);
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, (cn_slice){kbuf, 0}, BT_GE) == CN_OK);
    CN_CHECK(bt_cursor_leaf_span(&cur, &leaf, &upper, &last) == CN_OK && last && upper.len == 0 &&
             bt_test_pref_eq(leaf, tree.ref.root));
    bt_cursor_close(&cur);
}

CN_TEST(u_bt_cursor_leaf_span)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, span_body, test));
    bt_test_stop(test);
}

/* Ids, generations and row counts past 2^32. Page ids past 2^32 need a sparse file (the sim tests). */
static void ids_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    buf_epoch_set(bt_test_pool(test), test->s.file.slot, 5ull << 32);
    uint8_t kbuf[KEY_BYTES], vbuf[16];
    bt_tree tree;
    const struct fmt_tree_ref start = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED, .n_entries = 5ull << 32};
    bt_tree_init(&tree, &start, 0xFFFFFFF0u, 0);
    for (uint64_t i = 0; i < 300; i++) {
        uint64_t id = (7ull << 32) + i * 0x100000001ull;
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 16), BT_PUT_UPSERT) ==
                 CN_OK);
        if (i % 100 == 99) bt_test_publish(test);
    }
    CN_CHECK(atomic_load(&tree.n_entries) == (5ull << 32) + 300);
    CN_CHECK(tree.ref.root.write_gen > (5ull << 32));
    static bt_cursor cur;
    cn_slice key, val;
    bool lob = false;
    CN_CHECK(bt_seek(&cur, bt_test_pool(test), test->s.sm, &tree, bt_test_key(kbuf, 7ull << 32, 0, 0), BT_GE) == CN_OK);
    for (uint64_t i = 0; i < 300; i++) {
        CN_CHECK(bt_entry(&cur, &key, &val, &lob) == CN_OK);
        CN_CHECK(memcmp(key.ptr, bt_test_key(kbuf, (7ull << 32) + i * 0x100000001ull, 0, 0).ptr, 8) == 0);
        CN_CHECK(bt_next(&cur) == (i + 1 < 300 ? CN_OK : CN_EOF));
    }
    bt_cursor_close(&cur);
    CN_CHECK(bt_test_release(test) == CN_OK);
}

CN_TEST(u_tree_ids_past_2_32)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, ids_body, test));
    bt_test_stop(test);
}

static uint64_t pool_hits(struct bt_test *test)
{
    struct buf_stats stats;
    buf_stats_read(bt_test_pool(test), &stats);
    return stats.hits;
}

/* Forward seeks from the cursor's place against seeks from the root: the same entry or end every time, across leaves,
 * with entries put and deleted in place around the cursor, and with fewer page fixes. */
static void seek_from_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    enum : uint64_t { IDS = 60000 };
    static uint8_t kbuf[KEY_BYTES], vbuf[128];
    static bt_cursor finger, fresh;
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID, 0);
    for (uint64_t id = 0; id < IDS; id += 3)
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 1, 100), BT_PUT_UPSERT) ==
                 CN_OK);
    CN_CHECK(tree.ref.height >= 3);
    bool same = true;
    CN_CHECK(bt_seek_from(&finger, bt_test_key(kbuf, 0, 0, 0), BT_GE, &same) == CN_ERR_ARGUMENT);
    CN_CHECK(bt_seek(&finger, bt_test_pool(test), test->s.sm, &tree, bt_test_key(kbuf, 0, 0, 0), BT_GE) == CN_OK);
    CN_CHECK(bt_seek_from(&finger, bt_test_key(kbuf, 0, 0, 0), BT_LE, &same) == CN_ERR_ARGUMENT);
    uint64_t rng = 0x5eedf00d, finger_hits = 0, fresh_hits = 0, id = 0;
    for (uint32_t step = 0; id < IDS + 50; step++) {
        uint64_t row = bt_test_rand(&rng);
        id += row % 197 == 0 ? 2000 : row % 8;
        uint8_t mode = row / 128 % 2 == 0 ? BT_GE : BT_GT;
        if (step % 16 == 5 && id + 1 < IDS)
            CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, id + 1, 0, 0), bt_test_val(vbuf, id + 1, 1, 100),
                                 BT_PUT_UPSERT) == CN_OK);
        if (step % 16 == 11 && id < IDS) {
            cn_status gone = bt_test_del(test, &tree, bt_test_key(kbuf, id / 3 * 3, 0, 0));
            CN_CHECK(gone == CN_OK || gone == CN_ERR_NOT_FOUND);
        }
        cn_slice key = bt_test_key(kbuf, id, 0, 0);
        uint64_t before = pool_hits(test);
        cn_status got = bt_seek_from(&finger, key, mode, &same);
        finger_hits += pool_hits(test) - before;
        before = pool_hits(test);
        cn_status want = bt_seek(&fresh, bt_test_pool(test), test->s.sm, &tree, key, mode);
        fresh_hits += pool_hits(test) - before;
        CN_CHECK(got == want && (want == CN_OK || want == CN_EOF) && !same);
        if (want != CN_OK) break;
        cn_slice finger_key, fresh_key, finger_val, fresh_val;
        bool lob = false;
        CN_CHECK(bt_entry(&finger, &finger_key, &finger_val, &lob) == CN_OK);
        CN_CHECK(bt_entry(&fresh, &fresh_key, &fresh_val, &lob) == CN_OK);
        CN_CHECK(finger_key.len == fresh_key.len && memcmp(finger_key.ptr, fresh_key.ptr, fresh_key.len) == 0);
        CN_CHECK(finger_val.len == fresh_val.len && memcmp(finger_val.ptr, fresh_val.ptr, fresh_val.len) == 0);
        CN_CHECK(bt_cursor_leaf(&finger) == bt_cursor_leaf(&fresh));
    }
    CN_CHECK(id + 100 >= IDS && finger_hits * 3 < fresh_hits * 2);
    bt_cursor_close(&finger);
    bt_cursor_close(&fresh);
}

/* The same over packed leaves: a seek inside the block that bt_block decoded last keeps that block. */
static void seek_from_packed_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    enum : uint32_t { BLOCKS = 600, ROWS = 100 };
    static struct bt_builder bld;
    static struct fmt_block block, got;
    static bt_cursor finger, fresh;
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_LABEL, FMT_PAGE_LEAF_PACKED, 2, 2,
                            TREE_ID + 5, false) == CN_OK);
    for (uint32_t blk = 0; blk < BLOCKS; blk++) {
        memset(&block, 0, sizeof block);
        block.n_rows = ROWS;
        block.keyspace = FMT_KS_LABEL;
        block.arity = 2;
        block.key_cols = 2;
        for (uint32_t row = 0; row < ROWS; row++) block.columns[1][row] = (uint64_t)blk * ROWS + row;
        CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height >= 2);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    uint8_t key[16] = {0};
    bool same = true;
    CN_CHECK(bt_seek(&finger, bt_test_pool(test), test->s.sm, &tree, (cn_slice){key, 16}, BT_GE) == CN_OK);
    CN_CHECK(bt_seek_from(&finger, (cn_slice){key, 16}, BT_GE, &same) == CN_OK && !same);
    CN_CHECK(bt_block(&finger, &got) == CN_OK && got.n_rows == ROWS && got.columns[1][0] == 0);
    uint64_t finger_hits = 0, fresh_hits = 0, kept = 0, held_block = 0;
    for (uint64_t at = 7, step = 1; at < (uint64_t)BLOCKS * ROWS; at += step++ % 41 == 0 ? 2311 : 37) {
        for (uint32_t i = 0; i < 8; i++) key[8 + i] = (uint8_t)(at >> (56 - 8 * i));
        uint64_t before = pool_hits(test);
        CN_CHECK(bt_seek_from(&finger, (cn_slice){key, 16}, BT_GE, &same) == CN_OK);
        finger_hits += pool_hits(test) - before;
        CN_CHECK(same == (at / ROWS == held_block));
        kept += same;
        if (!same) CN_CHECK(bt_block(&finger, &got) == CN_OK);
        held_block = at / ROWS;
        CN_CHECK(got.n_rows == ROWS && got.columns[1][at % ROWS] == at);
        before = pool_hits(test);
        CN_CHECK(bt_seek(&fresh, bt_test_pool(test), test->s.sm, &tree, (cn_slice){key, 16}, BT_GE) == CN_OK);
        fresh_hits += pool_hits(test) - before;
        CN_CHECK(bt_cursor_leaf(&finger) == bt_cursor_leaf(&fresh));
        bt_cursor_close(&fresh);
    }
    CN_CHECK(kept > 100 && finger_hits * 3 < fresh_hits * 2);
    memset(key + 8, 0xff, 8);
    CN_CHECK(bt_seek_from(&finger, (cn_slice){key, 16}, BT_GE, &same) == CN_OK);
    if (!same) CN_CHECK(bt_block(&finger, &got) == CN_OK);
    CN_CHECK(got.columns[1][0] == (uint64_t)(BLOCKS - 1) * ROWS);
    CN_CHECK(bt_seek_from(&finger, (cn_slice){key, 16}, BT_GT, &same) == CN_EOF && !same);
    CN_CHECK(bt_seek(&fresh, bt_test_pool(test), test->s.sm, &tree, (cn_slice){key, 16}, BT_GT) == CN_EOF);
    bt_cursor_close(&finger);
}

CN_TEST(u_bt_seek_from)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, seek_from_body, test));
    CN_CHECK(buf_test_run(&test->s.base, 1, seek_from_packed_body, test));
    bt_test_stop(test);
}

/* A one-bit change in the first block of the leaf that a first decode refuses and that a decode of checked bytes does
 * not see. */
static bool spoil_find(const uint8_t *page, uint32_t *at, uint8_t *mask)
{
    static struct fmt_block probe;
    static uint8_t copy[FMT_PAGE_SIZE];
    const uint32_t off = rd16(page + 34), rows = rd16(page + 36), end = rd16(page + 38);
    for (uint32_t i = off; i < end; i++) {
        for (uint32_t bit = 0; bit < 8; bit++) {
            memcpy(copy, page, FMT_PAGE_SIZE);
            copy[i] ^= (uint8_t)(1u << bit);
            const base_cursor bytes = {copy + off, copy + end};
            if (fmt_packed_block_decode(bytes, FMT_KS_LABEL, rows, 2, 2, false, &probe, nullptr) ==
                    CN_ERR_CORRUPT_PAGE &&
                fmt_packed_block_decode_again(bytes, FMT_KS_LABEL, rows, 2, 2, false, &probe, nullptr) == CN_OK) {
                *at = i;
                *mask = (uint8_t)(1u << bit);
                return true;
            }
        }
    }
    return false;
}

static cn_status block_at(struct bt_test *test, const bt_tree *tree, uint64_t second, struct fmt_block *out)
{
    static bt_cursor cur;
    uint8_t key[16] = {0};
    for (uint32_t i = 0; i < 8; i++) key[8 + i] = (uint8_t)(second >> (56 - 8 * i));
    CN_TRY(bt_seek(&cur, bt_test_pool(test), test->s.sm, tree, (cn_slice){key, 16}, BT_GE));
    cn_status status = bt_block(&cur, out);
    bt_cursor_close(&cur);
    return status;
}

static void block_once_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_builder bld;
    static struct fmt_block block;
    buf_pool *pool = bt_test_pool(test);
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, FMT_KS_LABEL, FMT_PAGE_LEAF_PACKED, 2, 2,
                            TREE_ID + 6, false) == CN_OK);
    for (uint32_t blk = 0; blk < 30; blk++) {
        memset(&block, 0, sizeof block);
        block.n_rows = 100;
        block.keyspace = FMT_KS_LABEL;
        block.arity = 2;
        block.key_cols = 2;
        for (uint32_t row = 0; row < 100; row++) block.columns[1][row] = (uint64_t)blk * 1000 + row * 3 + (row & 1);
        CN_CHECK(bt_build_add_block(&bld, &block, nullptr) == CN_OK);
    }
    bt_tree tree;
    CN_CHECK(bt_build_end(&bld, &tree) == CN_OK && tree.ref.height == 1);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    const fmt_pref leaf = tree.ref.root;
    // Read from disk, no block is marked until its first decode, which marks that block alone.
    CN_CHECK(evict(test, leaf));
    buf_frame *frame = nullptr;
    CN_CHECK(buf_fix(pool, test->s.file.slot, leaf, FMT_PAGE_LEAF_PACKED, tree.tree_id, BUF_SHARED, &frame) == CN_OK);
    CN_CHECK(!buf_part_checked(frame, 0));
    uint32_t at = 0;
    uint8_t mask = 0;
    CN_CHECK(spoil_find(buf_data(frame), &at, &mask));
    buf_unfix(pool, frame, BUF_SHARED);
    CN_CHECK(block_at(test, &tree, 0, &block) == CN_OK && block.n_rows == 100);
    CN_CHECK(buf_try_fix_resident(pool, test->s.file.slot, leaf, BUF_SHARED, &frame));
    CN_CHECK(buf_part_checked(frame, 0) && !buf_part_checked(frame, 1) && !buf_part_checked(frame, BUF_BLOCK_MARKS));
    CN_CHECK(!buf_part_checked(frame, BUF_BLOCK_MARKS - 1));
    // The marked block is read again without the checks, so a change that only they would refuse goes unseen.
    buf_data(frame)[at] ^= mask;
    buf_unfix(pool, frame, BUF_SHARED);
    CN_CHECK(block_at(test, &tree, 0, &block) == CN_OK);
    // Loaded again, the frame has no mark, and the first decode refuses the same change.
    CN_CHECK(evict(test, leaf));
    CN_CHECK(buf_fix(pool, test->s.file.slot, leaf, FMT_PAGE_LEAF_PACKED, tree.tree_id, BUF_SHARED, &frame) == CN_OK);
    CN_CHECK(!buf_part_checked(frame, 0));
    buf_data(frame)[at] ^= mask;
    buf_unfix(pool, frame, BUF_SHARED);
    uint64_t records = sm_corruption_mark(test->s.sm);
    CN_CHECK(block_at(test, &tree, 0, &block) == CN_ERR_CORRUPT_PAGE && sm_corruption_mark(test->s.sm) > records);
    CN_CHECK(evict(test, leaf) && block_at(test, &tree, 0, &block) == CN_OK && block.columns[1][99] == 298);
    // A block past the marked ones is checked with all its like, under the last mark.
    CN_CHECK(block_at(test, &tree, 29000, &block) == CN_OK && block.columns[1][0] == 29000);
    CN_CHECK(buf_try_fix_resident(pool, test->s.file.slot, leaf, BUF_SHARED, &frame));
    CN_CHECK(buf_part_checked(frame, BUF_BLOCK_MARKS - 1) && !buf_part_checked(frame, 1));
    buf_unfix(pool, frame, BUF_SHARED);
    CN_CHECK(block_at(test, &tree, 25000, &block) == CN_OK && block.columns[1][99] == 25298);
}

CN_TEST(u_bt_block_checked_once)
{
    struct bt_test *test = &ops_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, block_once_body, test));
    bt_test_stop(test);
}
