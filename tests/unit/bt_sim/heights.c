/* Space-map bookkeeping at the tall end of the format: a large value with a 4-level index path released under meta
 * trees of height 4 to 7, then edits at height 35 and a drain step that free as much as one operation can. */
#include <stdlib.h>

#include "bt_internal.h"
#include "bt_test.h"
#include "os_sim.h"

enum : uint32_t {
    TREE_ID = 97,
    FILL_TAG = 0x7ff0,
    FILL_KEY = 510,
    ROW_KEY_BYTES = 18,
    DATA_BYTES_PER_PAGE = FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES,
    LOB_LEFT = DATA_BYTES_PER_PAGE / 16,
    LOB_RIGHT = 60,
    LOB_STEPS = 5,
    DUMMIES = 7,
    CHAINS = 3,
    TALL = FMT_TREE_HEIGHT_MAX,
    TALL_PAGES = CHAINS * (TALL - 1) + 1,
    LOB_LEN = 2000,
    PAGES_MAX = 1u << 16,
};

static struct bt_test heights_test;

static bool heights_start(void)
{
    os_sim_reset(1);
    return bt_test_start(&heights_test, 1, 0) == CN_OK;
}

static int page_order(const void *lhs, const void *rhs)
{
    uint64_t left = *(const uint64_t *)lhs, right = *(const uint64_t *)rhs;
    return (left > right) - (left < right);
}

static bool same_pages(uint64_t *lhs, uint32_t n_lhs, uint64_t *rhs, uint32_t n_rhs)
{
    if (n_lhs != n_rhs) return false;
    qsort(lhs, n_lhs, sizeof *lhs, page_order);
    qsort(rhs, n_rhs, sizeof *rhs, page_order);
    return n_lhs == 0 || memcmp(lhs, rhs, sizeof *lhs * n_lhs) == 0;
}

static cn_slice freed_key(uint8_t *buf, uint64_t epoch, uint64_t seq)
{
    buf[0] = 0x80;
    buf[1] = 0x04;
    for (uint32_t i = 0; i < 8; i++) {
        buf[2 + i] = (uint8_t)(epoch >> (56 - 8 * i));
        buf[10 + i] = (uint8_t)(seq >> (56 - 8 * i));
    }
    return (cn_slice){buf, ROW_KEY_BYTES};
}

static cn_status alloc_begin(struct bt_test *test, uint32_t n)
{
    struct sm_edit *edit = &test->s.edit;
    memset(edit, 0, sizeof *edit);
    CN_TRY(sch_edit_begin(test->s.base.sch, &test->s.gate, &test->wait));
    cn_status status =
        sm_reserve_pages(test->s.sm, edit, n + 3 * bt_op_pages(&test->meta.tree, test->s.sm), SM_ORDINARY);
    if (status != CN_OK) sch_edit_end(test->s.base.sch, &test->s.gate);
    return status;
}

static cn_status page_make(struct bt_test *test, uint8_t type, uint32_t tree, buf_frame **out)
{
    uint64_t page = sm_alloc(test->s.sm, &test->s.edit, 0);
    return buf_new(bt_test_pool(test), test->s.file.slot, page, type, tree, out);
}

static cn_status data_page(struct bt_test *test, uint32_t used, fmt_pref *out)
{
    buf_frame *frame = nullptr;
    CN_TRY(page_make(test, FMT_PAGE_LOB_DATA, 0, &frame));
    uint8_t *page = buf_data(frame);
    memset(page + FMT_PAGE_HDR_BYTES, 0x5a, used);
    pg_put16(page + HDR_FREE_AT, FMT_PAGE_HDR_BYTES + used);
    *out = pg_pref(page);
    buf_unfix(bt_test_pool(test), frame, BUF_EXCLUSIVE);
    return CN_OK;
}

static cn_status index_page(struct bt_test *test, const fmt_pref *kids, uint32_t n, fmt_pref *out)
{
    buf_frame *frame = nullptr;
    CN_TRY(page_make(test, FMT_PAGE_LOB_INDEX, 0, &frame));
    uint8_t *page = buf_data(frame);
    for (uint32_t i = 0; i < n; i++) {
        base_put_le64(page + FMT_PAGE_HDR_BYTES + (size_t)16 * i, kids[i].page_id);
        base_put_le64(page + FMT_PAGE_HDR_BYTES + (size_t)16 * i + 8, kids[i].write_gen);
    }
    pg_put16(page + HDR_N_AT, n);
    pg_put16(page + HDR_FREE_AT, FMT_PAGE_HDR_BYTES + 16 * n);
    *out = pg_pref(page);
    buf_unfix(bt_test_pool(test), frame, BUF_EXCLUSIVE);
    return CN_OK;
}

/* Rows of 510-byte keys below KS_FREED until meta has height rows. Full-length separators keep its fan-out near 3. */
static cn_status meta_grow(struct bt_test *test, uint32_t height, uint64_t *next_id)
{
    static uint8_t key[FILL_KEY];
    const uint8_t val = 1;
    key[0] = (uint8_t)(FILL_TAG >> 8);
    key[1] = (uint8_t)FILL_TAG;
    memset(key + 2, 'P', FILL_KEY - 10);
    while (test->meta.tree.ref.height < height) {
        for (uint32_t i = 0; i < 8; i++) key[FILL_KEY - 8 + i] = (uint8_t)(*next_id >> (56 - 8 * i));
        (*next_id)++;
        CN_TRY(bt_test_put(test, &test->meta.tree, (cn_slice){key, FILL_KEY}, (cn_slice){&val, 1}, BT_PUT_UPSERT));
    }
    return CN_OK;
}

/* The pages on key's path that were written before epoch, root first. UINT32_MAX when a page does not read. */
static uint32_t old_path(struct bt_test *test, const bt_tree *tree, cn_slice key, uint64_t epoch, uint64_t *out)
{
    fmt_pref pref = tree->ref.root;
    uint32_t n = 0;
    for (uint32_t level = pref.page_id == 0 ? 0 : tree->ref.height; level-- > 0;) {
        buf_frame *frame = nullptr;
        if (buf_fix(bt_test_pool(test), test->s.file.slot, pref, page_type_at(tree, level), tree->tree_id, BUF_SHARED,
                    &frame) != CN_OK)
            return UINT32_MAX;
        if (pref.write_gen < epoch) out[n++] = pref.page_id;
        struct fmt_inner_cell cell = {0};
        uint32_t entry = 0;
        bool ok = level == 0 ||
                  (inner_find(buf_data(frame), key, false, &entry) && inner_cell(buf_data(frame), entry, &cell));
        buf_unfix(bt_test_pool(test), frame, BUF_SHARED);
        if (!ok) return UINT32_MAX;
        pref = cell.child;
    }
    return n;
}

static uint64_t lob_left(struct bt_test *test, uint64_t *n_lobs)
{
    static bt_cursor cur;
    const uint8_t tag[2] = {0x80, 0x04};
    uint64_t len = 0;
    *n_lobs = 0;
    cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, &test->meta.tree, (cn_slice){tag, 2}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        struct fmt_freed_row row;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK || key.len < 2 || memcmp(key.ptr, tag, 2) != 0) break;
        base_cursor src = {val.ptr, val.ptr + val.len};
        if (!fmt_freed_row_decode(&src, &row) || row.kind != FMT_FREED_LOB) continue;
        len = *n_lobs == 0 ? row.lob.len : len;
        (*n_lobs)++;
    }
    bt_cursor_close(&cur);
    return len;
}

/* The state that a depth-4 value of over 60 GiB reaches once its release has come down to its first 314 data pages:
 * root, level 3 and level 2 pages of one path, and level-1 pages of 254 and 60 data pages, all distinct, freed in one
 * KS_FREED row. */
static cn_status lob_build(struct bt_test *test, struct fmt_lob *out)
{
    static fmt_pref data[LOB_LEFT + LOB_RIGHT];
    const uint32_t n_data = LOB_LEFT + LOB_RIGHT;
    CN_TRY(alloc_begin(test, n_data + 5));
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < n_data; i++)
        status = data_page(test, i + 1 < n_data ? DATA_BYTES_PER_PAGE : 1000, &data[i]);
    fmt_pref level1[2] = {0}, level2 = {0}, level3 = {0}, root = {0};
    if (status == CN_OK) status = index_page(test, data, LOB_LEFT, &level1[0]);
    if (status == CN_OK) status = index_page(test, data + LOB_LEFT, LOB_RIGHT, &level1[1]);
    if (status == CN_OK) status = index_page(test, level1, 2, &level2);
    if (status == CN_OK) status = index_page(test, &level2, 1, &level3);
    if (status == CN_OK) status = index_page(test, &level3, 1, &root);
    *out = (struct fmt_lob){.root = root,
                            .len = (uint64_t)(n_data - 1) * DATA_BYTES_PER_PAGE + 1000,
                            .depth = 4,
                            .inner_tag = FMT_TAG_STRING};
    if (status == CN_OK) sm_free_lob(&test->s.edit, out);
    return bt_test_end(test, &test->s.edit, status);
}

static uint32_t pins_held(struct bt_test *test)
{
    return atomic_load(&bt_test_pool(test)->workers[os_thread_slot()].pins);
}

static void release_pins_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static fmt_pref dummies[DUMMIES];
    buf_pool *pool = bt_test_pool(test);
    uint8_t slot = test->s.file.slot;
    CN_CHECK(alloc_begin(test, DUMMIES) == CN_OK);
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < DUMMIES; i++) {
        buf_frame *frame = nullptr;
        status = page_make(test, FMT_PAGE_LEAF_SLOTTED, 0, &frame);
        if (status != CN_OK) break;
        dummies[i] = pg_pref(buf_data(frame));
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
    }
    CN_CHECK(bt_test_end(test, &test->s.edit, status) == CN_OK);
    struct fmt_lob lob;
    uint64_t n_lobs = 0, next_id = 0;
    CN_CHECK(lob_build(test, &lob) == CN_OK);
    CN_CHECK(lob_left(test, &n_lobs) == lob.len && n_lobs == 1);
    bt_test_publish(test);
    bt_test_publish(test);
    // The 60-page level-1 page goes first, then 64 data pages per step, then the last 62 with the whole index path.
    static const uint64_t pages_left[LOB_STEPS] = {254, 190, 126, 62, 0};
    static const uint32_t meta_height[LOB_STEPS] = {4, 5, 6, 7, 7};
    for (uint32_t step = 0; step < LOB_STEPS; step++) {
        CN_CHECK(meta_grow(test, meta_height[step], &next_id) == CN_OK);
        CN_CHECK(test->meta.tree.ref.height == meta_height[step]);
        uint32_t extra = BUF_PIN_MAX - (meta_height[step] + 5);
        // With 7 - h pins held, buf_fix traps the moment the step itself holds more than h + 5.
        buf_frame *held[DUMMIES] = {0};
        for (uint32_t i = 0; i < extra && status == CN_OK; i++)
            status = buf_fix(pool, slot, dummies[i], FMT_PAGE_LEAF_SLOTTED, 0, BUF_PIN, &held[i]);
        uint32_t before = pins_held(test), after = 0;
        if (status == CN_OK)
            status = bt_meta_release_from(&test->meta, test->s.sm, &test->s.edit, buf_epoch(pool, slot) - 2, nullptr, 0,
                                          1, &(struct bt_release_pos){0}, &test->wait);
        after = pins_held(test);
        for (uint32_t i = 0; i < extra; i++)
            if (held[i] != nullptr) buf_unfix(pool, held[i], BUF_PIN);
        CN_CHECK(status == CN_OK && before == extra && after == extra);
        CN_CHECK(lob_left(test, &n_lobs) == pages_left[step] * DATA_BYTES_PER_PAGE && n_lobs == (step + 1 < LOB_STEPS));
        bt_test_publish(test);
    }
    CN_CHECK(pins_held(test) == 0);
}

CN_TEST(u_tree_release_pins)
{
    CN_CHECK(heights_start());
    CN_CHECK(buf_test_run(&heights_test.s.base, 1, release_pins_body, &heights_test));
    bt_test_stop(&heights_test);
}

static bool row_eq(const struct fmt_freed_row *lhs, const struct fmt_freed_row *rhs)
{
    if (lhs->kind != rhs->kind || lhs->write_gen != rhs->write_gen) return false;
    if (lhs->kind == FMT_FREED_RUN) return lhs->start_page == rhs->start_page && lhs->n_pages == rhs->n_pages;
    return pref_eq(lhs->lob.root, rhs->lob.root) && lhs->lob.len == rhs->lob.len && lhs->lob.depth == rhs->lob.depth;
}

/* A flush checked row by row: the pending frees in order, then one row per meta page that the first insert copied, and
 * no other. So the inserts of the second round copied nothing, and the flush ended there. */
static uint32_t meta_copies;

static bool flush_two_rounds(struct bt_test *test)
{
    static struct fmt_freed_row pending[SM_PENDING_MAX];
    static uint64_t copied[FMT_TREE_HEIGHT_MAX], round2[PAGES_MAX];
    static bt_cursor cur;
    struct sm_edit *edit = &test->s.edit;
    uint32_t n = sm_pending_count(edit), n_round2 = 0;
    memcpy(pending, edit->pending, sizeof *pending * n);
    uint64_t epoch = buf_epoch(bt_test_pool(test), test->s.file.slot), seq0 = atomic_load(&test->meta.seq);
    uint8_t from[ROW_KEY_BYTES], want[ROW_KEY_BYTES];
    uint32_t n_old = old_path(test, &test->meta.tree, freed_key(from, epoch, seq0), epoch, copied);
    uint64_t rows0 = bt_meta_freed_rows(&test->meta), seen = 0;
    if (n_old == UINT32_MAX || bt_meta_flush_frees(&test->meta, test->s.sm, edit) != CN_OK ||
        sm_pending_count(edit) != 0)
        return false;
    uint64_t added = bt_meta_freed_rows(&test->meta) - rows0;
    bool ok = added >= n;
    cn_status status =
        bt_seek(&cur, bt_test_pool(test), test->s.sm, &test->meta.tree, (cn_slice){from, ROW_KEY_BYTES}, BT_GE);
    for (; ok && status == CN_OK && seen < added; status = bt_next(&cur), seen++) {
        cn_slice key, val;
        bool lob = false;
        struct fmt_freed_row row;
        ok = bt_entry(&cur, &key, &val, &lob) == CN_OK && key.len == ROW_KEY_BYTES &&
             memcmp(key.ptr, freed_key(want, epoch, seq0 + seen).ptr, ROW_KEY_BYTES) == 0;
        base_cursor src = {val.ptr, val.ptr + val.len};
        ok = ok && fmt_freed_row_decode(&src, &row);
        if (ok && seen < n) {
            ok = row_eq(&row, &pending[seen]);
        } else if (ok) {
            ok = row.kind == FMT_FREED_RUN && n_round2 + row.n_pages <= PAGES_MAX;
            for (uint64_t i = 0; ok && i < row.n_pages; i++) round2[n_round2++] = row.start_page + i;
        }
    }
    bt_cursor_close(&cur);
    meta_copies += n_old;
    return ok && seen == added && same_pages(round2, n_round2, copied, n_old);
}

static uint32_t pending_pages(const struct sm_edit *edit, uint64_t *out, uint32_t *lobs)
{
    uint32_t n = 0;
    *lobs = 0;
    for (uint32_t i = 0; i < edit->n_pending; i++) {
        const struct fmt_freed_row *row = &edit->pending[i];
        *lobs += row->kind == FMT_FREED_LOB;
        for (uint64_t page = 0; row->kind == FMT_FREED_RUN && page < row->n_pages && n < PAGES_MAX; page++)
            out[n++] = row->start_page + page;
    }
    qsort(out, n, sizeof *out, page_order);
    return n;
}

/* What one operation added to the pending frees, including runs merged with earlier ones: exactly want's pages, and lob
 * alone when given. */
static bool frees_match(const struct sm_edit *edit, const uint64_t *before, uint32_t n_before, uint32_t lobs_before,
                        uint64_t *want, uint32_t n_want, const fmt_pref *lob)
{
    static uint64_t got[PAGES_MAX];
    uint32_t lobs = 0, n_got = pending_pages(edit, got, &lobs), n_new = 0, j = 0;
    for (uint32_t i = 0; i < n_got; i++) {
        while (j < n_before && before[j] < got[i]) j++;
        if (j < n_before && before[j] == got[i]) continue;
        got[n_new++] = got[i];
    }
    const struct fmt_freed_row *last = &edit->pending[edit->n_pending - 1];
    bool lob_ok = lob == nullptr
                      ? lobs == lobs_before
                      : lobs == lobs_before + 1 && last->kind == FMT_FREED_LOB && pref_eq(last->lob.root, *lob);
    return lob_ok && same_pages(got, n_new, want, n_want);
}

/* Height 35 with one page per level on each of three paths below a shared root: every operation copies a whole path,
 * which no tree of this many entries could have and which the format still allows. Levels are allocated across the
 * paths in turn so that the first upsert's frees stay separate pending entries. */
static cn_status tall_build(struct bt_test *test, bt_tree *tree, fmt_pref *lobs)
{
    fmt_pref below[CHAINS];
    uint8_t kbuf[16], val[32];
    CN_TRY(alloc_begin(test, TALL_PAGES + CHAINS));
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < CHAINS; i++) status = data_page(test, LOB_LEN, &lobs[i]);
    for (uint32_t level = 0; status == CN_OK && level < TALL; level++) {
        for (uint32_t i = 0; status == CN_OK && i < (level + 1 < TALL ? CHAINS : 1); i++) {
            buf_frame *frame = nullptr;
            status = page_make(test, level == 0 ? FMT_PAGE_LEAF_SLOTTED : FMT_PAGE_INNER, TREE_ID, &frame);
            if (status != CN_OK) break;
            uint8_t *page = buf_data(frame);
            if (level == 0) {
                const struct fmt_lob lob = {.root = lobs[i], .len = LOB_LEN, .inner_tag = FMT_TAG_STRING};
                base_wcursor out = {val, val + sizeof val};
                leaf_init(page);
                if (fmt_lob_encode(&lob, &out))
                    leaf_insert(page, 0, bt_test_key(kbuf, 100ull * (i + 1), 0, 0), (cn_slice){val, sizeof val}, true);
                else
                    status = CN_ERR_ARGUMENT;
            } else {
                inner_init(page, level);
                for (uint32_t j = 0; j < (level + 1 < TALL ? 1 : CHAINS); j++) {
                    uint32_t kid = level + 1 < TALL ? i : j;
                    const struct fmt_inner_cell cell = {.child = below[kid],
                                                        .rows = 1,
                                                        .key = j == 0 ? (cn_slice){0}
                                                                      : bt_test_key(kbuf, 100ull * (j + 1), 0, 0)};
                    inner_insert(page, j, &cell);
                }
            }
            below[i] = pg_pref(page);
            buf_unfix(bt_test_pool(test), frame, BUF_EXCLUSIVE);
        }
    }
    const struct fmt_tree_ref ref = {.root = below[0],
                                     .height = TALL,
                                     .leaf_kind = FMT_PAGE_LEAF_SLOTTED,
                                     .n_pages = TALL_PAGES,
                                     .n_entries = CHAINS};
    bt_tree_init(tree, &ref, TREE_ID, 0);
    return bt_test_end(test, &test->s.edit, status);
}

static uint64_t row_pages[PAGES_MAX];
static uint32_t n_row_pages;

/* Every page that KS_FREED names, with a large value named by its root, sorted. Returns false when one is named
 * twice. */
static bool freed_pages_unique(struct bt_test *test)
{
    static bt_cursor cur;
    const uint8_t tag[2] = {0x80, 0x04};
    bool ok = true;
    n_row_pages = 0;
    cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, &test->meta.tree, (cn_slice){tag, 2}, BT_GE);
    for (; ok && status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        struct fmt_freed_row row;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK || key.len < 2 || memcmp(key.ptr, tag, 2) != 0) break;
        base_cursor src = {val.ptr, val.ptr + val.len};
        ok = fmt_freed_row_decode(&src, &row);
        uint64_t first = row.kind == FMT_FREED_RUN ? row.start_page : row.lob.root.page_id;
        uint64_t n = row.kind == FMT_FREED_RUN ? row.n_pages : 1;
        ok = ok && n_row_pages + n <= PAGES_MAX;
        for (uint64_t i = 0; ok && i < n; i++) row_pages[n_row_pages++] = first + i;
    }
    bt_cursor_close(&cur);
    qsort(row_pages, n_row_pages, sizeof *row_pages, page_order);
    for (uint32_t i = 1; ok && i < n_row_pages; i++) ok = row_pages[i] != row_pages[i - 1];
    return ok;
}

static bool freed_once(uint64_t page)
{
    return bsearch(&page, row_pages, n_row_pages, sizeof *row_pages, page_order) != nullptr;
}

static void edits_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static uint64_t want[CHAINS][TALL + 1], all_old[2][TALL_PAGES];
    static fmt_pref lobs[CHAINS];
    static uint64_t before[PAGES_MAX];
    uint8_t kbuf[16], vbuf[16];
    uint32_t most = 0;
    struct sm_edit *edit = &test->s.edit;
    bt_tree tall;
    uint64_t next_id = 0;
    // A meta tree of three levels, already old at the epoch of the edits, so a flush has a path to copy.
    CN_CHECK(meta_grow(test, 3, &next_id) == CN_OK);
    CN_CHECK(tall_build(test, &tall, lobs) == CN_OK);
    bt_test_publish(test);
    for (uint32_t round = 0; round < 2; round++) {
        uint64_t epoch = buf_epoch(bt_test_pool(test), test->s.file.slot);
        uint32_t n_all = 0;
        CN_CHECK(bt_test_begin(test, edit, &tall, CHAINS) == CN_OK);
        for (uint32_t i = 0; i < CHAINS; i++) {
            if (sm_pending_count(edit) > SM_PENDING_FLUSH_AT) CN_CHECK(flush_two_rounds(test));
            cn_slice key = bt_test_key(kbuf, 100ull * (i + 1), 0, 0);
            uint32_t n_want = old_path(test, &tall, key, epoch, want[i]);
            CN_CHECK(n_want == (i == 0 ? TALL : TALL - 1));
            memcpy(all_old[round] + n_all, want[i], sizeof(uint64_t) * n_want);
            n_all += n_want;
            uint32_t lobs_before = 0, n_before = pending_pages(edit, before, &lobs_before);
            cn_status status = round == 0 ? bt_put(bt_test_pool(test), test->s.sm, edit, &tall, key,
                                                   bt_test_val(vbuf, i, round, sizeof vbuf), BT_PUT_UPSERT, nullptr)
                                          : bt_del(bt_test_pool(test), test->s.sm, edit, &tall, key, nullptr);
            CN_CHECK(status == CN_OK && sm_pending_count(edit) <= SM_PENDING_MAX);
            most = sm_pending_count(edit) > most ? sm_pending_count(edit) : most;
            CN_CHECK(
                frees_match(edit, before, n_before, lobs_before, want[i], n_want, round == 0 ? &lobs[i] : nullptr));
        }
        CN_CHECK(flush_two_rounds(test));
        CN_CHECK(bt_test_end(test, edit, CN_OK) == CN_OK && n_all == TALL_PAGES && tall.ref.height == TALL);
        bt_test_publish(test);
    }
    // The first upsert's 35 copies and its large value, each as its own entry.
    CN_CHECK(most >= TALL + 1 && meta_copies >= 2 * 3 && freed_pages_unique(test));
    for (uint32_t round = 0; round < 2; round++)
        for (uint32_t i = 0; i < TALL_PAGES; i++) CN_CHECK(freed_once(all_old[round][i]));
    for (uint32_t i = 0; i < CHAINS; i++) CN_CHECK(freed_once(lobs[i].page_id));
    // A rebalance of the emptied chains at height 35 holds a parent and two children, never the path.
    uint64_t pages = atomic_load(&tall.n_pages);
    CN_CHECK(bt_test_begin(test, edit, &tall, 2) == CN_OK);
    CN_CHECK(bt_test_end(test, edit,
                         bt_rebalance(bt_test_pool(test), test->s.sm, edit, &tall, bt_test_key(kbuf, 100, 0, 0))) ==
             CN_OK);
    CN_CHECK(pins_held(test) == 0 && atomic_load(&tall.n_pages) < pages && tall.ref.height == TALL);
}

/* A tree of large values whose first leaves hold more than one slab of them. The plan of a drain step fills the slab,
 * and its edit frees every value, flushing as the buffer fills. */
static void drain_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static struct bt_free_plan plan;
    static fmt_pref values[2048];
    const uint32_t slab_lobs =
        (MEM_SLAB_BYTES - ((uint32_t)sizeof(struct fmt_block) + 7) / 8 * 8) / (uint32_t)sizeof(struct fmt_lob);
    const uint32_t n = slab_lobs + 200, batch = 400;
    uint8_t kbuf[16], val[32];
    struct sm_edit *edit = &test->s.edit;
    CN_CHECK(n <= 2048);
    for (uint32_t first = 0; first < n; first += batch) {
        CN_CHECK(alloc_begin(test, batch) == CN_OK);
        cn_status status = CN_OK;
        for (uint32_t i = first; status == CN_OK && i < n && i < first + batch; i++)
            status = data_page(test, LOB_LEN, &values[i]);
        CN_CHECK(bt_test_end(test, edit, status) == CN_OK);
    }
    bt_tree tree;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&tree, &empty, TREE_ID + 1, 0);
    for (uint32_t i = 0; i < n; i++) {
        const struct fmt_lob lob = {.root = values[i], .len = LOB_LEN, .inner_tag = FMT_TAG_STRING};
        base_wcursor out = {val, val + sizeof val};
        CN_CHECK(fmt_lob_encode(&lob, &out));
        CN_CHECK(bt_test_put(test, &tree, bt_test_key(kbuf, i, 0, 0), (cn_slice){val, sizeof val}, BT_PUT_LOB) ==
                 CN_OK);
    }
    bt_test_publish(test);
    CN_CHECK(bt_free_tree_plan(&test->ctx, &tree, test->s.sm, BT_PLAN_PAGES, &plan) == CN_OK);
    CN_CHECK(!plan.whole && plan.n_lobs <= slab_lobs && plan.n_lobs + 128 > slab_lobs);
    bool done = true;
    CN_CHECK(bt_test_begin(test, edit, &tree, 8) == CN_OK);
    cn_status status = bt_free_tree_step(bt_test_pool(test), test->s.sm, &test->meta, edit, &tree, &plan, &done);
    uint32_t left = sm_pending_count(edit);
    CN_CHECK(bt_test_end(test, edit, status) == CN_OK && !done && left <= SM_PENDING_MAX);
    CN_CHECK(freed_pages_unique(test));
    for (uint32_t i = 0; i < plan.n_pages; i++) CN_CHECK(freed_once(plan.pages[i].page_id));
    for (uint32_t i = 0; i < plan.n_lobs; i++) CN_CHECK(freed_once(values[i].page_id));
    CN_CHECK(!freed_once(values[plan.n_lobs].page_id));
    bt_free_plan_drop(&plan);
}

CN_TEST(u_sm_pending_bound)
{
    CN_CHECK(heights_start());
    CN_CHECK(buf_test_run(&heights_test.s.base, 1, edits_body, &heights_test));
    CN_CHECK(buf_test_run(&heights_test.s.base, 1, drain_body, &heights_test));
    bt_test_stop(&heights_test);
}
