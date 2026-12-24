/* Point writes: an optimistic descent that changes a current leaf in place, else an exclusive one that copies and
 * splits on the way down. The entry changes once, at the end, so a restart never applies it twice. */
#include "bt_internal.h"

#include <stdckdint.h>

uint8_t page_type_at(const bt_tree *tree, uint32_t level)
{
    if (level > 0) return FMT_PAGE_INNER;
    return tree->ref.leaf_kind != 0 ? tree->ref.leaf_kind : FMT_PAGE_LEAF_SLOTTED;
}

void tree_root(const bt_tree *tree, fmt_pref *root, uint32_t *height)
{
    _Atomic uint32_t *latch = (_Atomic uint32_t *)&tree->root_latch;
    sch_latch_shared(latch, OS_RANK_TREE_LATCH);
    *root = tree->ref.root;
    *height = tree->ref.height;
    sch_latch_release_shared(latch, OS_RANK_TREE_LATCH);
}

static uint32_t write_pages(uint32_t height, const struct sm *map)
{
    return 2 * (height + 1) + 2 + 2u * (map->height == 0 ? 1u : map->height);
}

uint32_t bt_op_pages(const bt_tree *tree, const struct sm *map)
{
    // A split may add a level, so the height read here may be one below the height the write meets.
    return write_pages(tree->ref.height + 1u, map);
}

void bt_tree_init(bt_tree *tree, const struct fmt_tree_ref *ref, uint32_t tree_id, uint16_t keyspace)
{
    memset(tree, 0, sizeof *tree);
    tree->ref = *ref;
    tree->tree_id = tree_id;
    tree->keyspace = keyspace;
    atomic_store_explicit(&tree->n_pages, ref->n_pages, memory_order_relaxed);
    atomic_store_explicit(&tree->n_entries, ref->n_entries, memory_order_relaxed);
}

struct fmt_tree_ref bt_tree_ref(const bt_tree *tree)
{
    struct fmt_tree_ref ref = tree->ref;
    ref.n_pages = atomic_load_explicit(&tree->n_pages, memory_order_relaxed);
    ref.n_entries = atomic_load_explicit(&tree->n_entries, memory_order_relaxed);
    return ref;
}

/* After the first change of an edit, a failure halts writes, so no checkpoint captures the half-done edit. */
static cn_status fail_after(struct bt_fix *fix, cn_status status)
{
    if (fix->edit != nullptr && fix->edit->changed) buf_file_halt(fix->pool, fix->sm->slot, status);
    return status;
}

static cn_status corrupt(struct bt_fix *fix, fmt_pref pref)
{
    // A reference saved before a release may name a reused page. That calls for a re-seek and is not damage.
    if (sm_release_gen(fix->sm) != fix->release_gen) return BT_RESTART;
    sm_corruption_seen(fix->sm, pref.page_id);
    return fail_after(fix, CN_ERR_CORRUPT_PAGE);
}

cn_status fix_resident(struct bt_fix *fix, fmt_pref pref, uint32_t level, enum buf_mode mode, buf_frame **out,
                       bool *resident)
{
    *out = nullptr;
    *resident = buf_try_fix_resident(fix->pool, fix->sm->slot, pref, mode, out);
    if (!*resident) return CN_OK;
    if (frame_valid(*out, page_type_at(fix->tree, level), fix->tree->tree_id, level)) return CN_OK;
    buf_unfix(fix->pool, *out, mode);
    *out = nullptr;
    return corrupt(fix, pref);
}

cn_status fix_missing(struct bt_fix *fix, fmt_pref pref, uint32_t level)
{
    uint8_t type = page_type_at(fix->tree, level);
    // Under a key guard no I/O may start: bt_miss_wait reads the page once the caller holds nothing.
    if (fix->miss != nullptr) {
        cursor_set_miss(fix->miss, fix->pool, fix->sm, fix->tree, pref, type);
        return CN_MISS;
    }
    buf_frame *frame = nullptr;
    uint64_t gen = sm_release_gen(fix->sm);
    cn_status status = buf_fix(fix->pool, fix->sm->slot, pref, type, fix->tree->tree_id, BUF_PIN, &frame);
    if (status == CN_OK) {
        buf_unfix(fix->pool, frame, BUF_PIN);
        return BT_RESTART;
    }
    if (status == CN_ERR_CORRUPT_PAGE) return sm_release_gen(fix->sm) != gen ? BT_RESTART : corrupt(fix, pref);
    if (status == CN_ERR_NO_FRAME) return status; // The descent retries once the caller drops its latches.
    // A transient error must not stop every writer, so there is one more try once the edit has changed a page.
    if (status == CN_ERR_IO && fix->edit != nullptr && fix->edit->changed && fix->io_retries++ == 0) return BT_RESTART;
    return fail_after(fix, status);
}

enum wop_kind : uint8_t { WOP_ENTRY, WOP_SPLICE, WOP_TRIM_LEFT };

/* A point write, or an inner change at level stop: a splice of [key, to) or the left trim of a free plan. */
struct wop {
    struct bt_fix fx;
    bt_tree *tree;
    cn_slice key;
    cn_slice val;
    uint32_t flags;
    bool del;
    uint8_t kind;
    uint32_t stop;
    cn_slice to;
    const struct fmt_inner_cell *cells;
    uint32_t n_cells;
    const struct bt_free_plan *plan;
    const struct bt_update *items;
    uint32_t count, done;
    uint64_t aborted;
    uint8_t sep[KEY_BUF];
    uint32_t sep_len;
};

struct held {
    buf_frame *parent, *node, *extra;
    enum buf_mode parent_mode, node_mode;
    bool root_latch;
};

static void held_drop(struct wop *wop, struct held *held)
{
    buf_pool *pool = wop->fx.pool;
    if (held->extra != nullptr) buf_unfix(pool, held->extra, BUF_EXCLUSIVE);
    if (held->node != nullptr) buf_unfix(pool, held->node, held->node_mode);
    if (held->parent != nullptr) buf_unfix(pool, held->parent, held->parent_mode);
    if (held->root_latch) sch_latch_release_excl(&wop->tree->root_latch, OS_RANK_TREE_LATCH);
    *held = (struct held){0};
}

/* A new page from the reservation. Under latches, buf_new or buf_cow may refuse a frame, and the page then goes
 * back. */
static cn_status page_new(struct wop *wop, buf_frame *source, uint8_t type, uint64_t near, buf_frame **out)
{
    struct sm *map = wop->fx.sm;
    uint64_t page = sm_alloc(map, wop->fx.edit, near);
    cn_status status = source != nullptr ? buf_cow(wop->fx.pool, source, page, out)
                                         : buf_new(wop->fx.pool, map->slot, page, type, wop->tree->tree_id, out);
    if (status != CN_OK) sm_unalloc(map, wop->fx.edit, page);
    return status;
}

static cn_status make_current(struct wop *wop, buf_frame **frame, buf_frame *parent, uint32_t entry)
{
    if (!buf_needs_cow(wop->fx.pool, *frame)) return CN_OK;
    fmt_pref old = pg_pref(buf_data(*frame));
    buf_frame *fresh = nullptr;
    CN_TRY(page_new(wop, *frame, 0, old.page_id, &fresh));
    fmt_pref now = pg_pref(buf_data(fresh));
    if (parent != nullptr) {
        inner_set_child(buf_data(parent), entry, now);
        buf_mark_dirty(wop->fx.pool, parent);
    } else {
        wop->tree->ref.root = now;
    }
    buf_unfix(wop->fx.pool, *frame, BUF_EXCLUSIVE);
    *frame = fresh;
    sm_free(wop->fx.edit, old.page_id, 1, old.write_gen);
    return CN_OK;
}

/* Under root_latch held exclusive: makes a new root above node, whose one entry is node. */
static cn_status grow_root(struct wop *wop, struct held *held)
{
    buf_frame *root = nullptr;
    const uint8_t *node = buf_data(held->node);
    CN_TRY(page_new(wop, nullptr, FMT_PAGE_INNER, pg_pref(node).page_id, &root));
    inner_init(buf_data(root), pg_level(node) + 1);
    const struct fmt_inner_cell cell = {.child = pg_pref(node), .rows = pg_n(node)};
    inner_insert(buf_data(root), 0, &cell);
    wop->tree->ref.root = pg_pref(buf_data(root));
    wop->tree->ref.height++;
    atomic_fetch_add_explicit(&wop->tree->n_pages, 1, memory_order_relaxed);
    held->parent = root;
    held->parent_mode = BUF_EXCLUSIVE;
    return CN_OK;
}

static void set_rows(uint8_t *inner, uint32_t entry, uint64_t rows)
{
    base_put_le64(inner + pg_u16(inner + INNER_SLOTS_AT + (size_t)2 * entry) + 4 + 16, rows);
}

/* Splits the full inner node near its byte middle, each half keeping at least 3 children; the parent gains the
 * separator. The half that covers the key stays as node. */
static cn_status split_inner(struct wop *wop, struct held *held, uint32_t entry)
{
    uint8_t *node = buf_data(held->node);
    uint32_t n = pg_n(node), total = 0, best = 3, left = 0;
    for (uint32_t i = 0; i < n; i++) total += cell_size(node, i, true) + 2;
    uint32_t best_gap = UINT32_MAX;
    for (uint32_t cut_at = 1; cut_at < n; cut_at++) {
        left += cell_size(node, cut_at - 1, true) + 2;
        uint32_t gap = left > total / 2 ? left - total / 2 : total / 2 - left;
        if (cut_at >= 3 && n - cut_at >= 3 && gap < best_gap) {
            best_gap = gap;
            best = cut_at;
        }
    }
    buf_frame *sib = nullptr;
    CN_TRY(page_new(wop, nullptr, FMT_PAGE_INNER, pg_pref(node).page_id, &sib));
    uint8_t *right = buf_data(sib);
    inner_init(right, pg_level(node));
    struct fmt_inner_cell mid;
    bool decoded = inner_cell(node, best, &mid);
    CN_ASSERT(decoded);
    memcpy(wop->sep, mid.key.ptr, mid.key.len);
    wop->sep_len = (uint32_t)mid.key.len;
    // The middle cell becomes the right page's first entry, with the empty key.
    const struct fmt_inner_cell first = {.child = mid.child, .rows = mid.rows, .summary = mid.summary};
    inner_insert(right, 0, &first);
    uint64_t rows_right = mid.rows, rows_left = 0;
    for (uint32_t i = best + 1; i < n; i++) {
        struct fmt_inner_cell cell;
        decoded = inner_cell(node, i, &cell);
        rows_right += cell.rows;
        cell_append(right, node, i, true);
    }
    for (uint32_t i = 0; i < best; i++) {
        struct fmt_inner_cell cell = {0};
        decoded = decoded && inner_cell(node, i, &cell);
        rows_left += cell.rows;
    }
    CN_ASSERT(decoded);
    slots_truncate(node, best, true);
    bool compacted = page_compact(node, true);
    CN_ASSERT(compacted);
    uint8_t *parent = buf_data(held->parent);
    const struct fmt_inner_cell upper = {.child = pg_pref(right), .rows = rows_right, .key = {wop->sep, wop->sep_len}};
    inner_insert(parent, entry + 1, &upper);
    set_rows(parent, entry, rows_left);
    buf_mark_dirty(wop->fx.pool, held->node);
    buf_mark_dirty(wop->fx.pool, held->parent);
    atomic_fetch_add_explicit(&wop->tree->n_pages, 1, memory_order_relaxed);
    if (key_cmp(wop->key, (cn_slice){wop->sep, wop->sep_len}) >= 0) {
        buf_unfix(wop->fx.pool, held->node, BUF_EXCLUSIVE);
        held->node = sib;
    } else {
        buf_unfix(wop->fx.pool, sib, BUF_EXCLUSIVE);
    }
    return CN_OK;
}

struct new_cell {
    cn_slice val;
    bool lob;
    uint8_t sum[9];
};

static uint32_t new_size(const struct wop *wop, const struct new_cell *cell)
{
    return LEAF_CELL_HEAD + (uint32_t)wop->key.len + (uint32_t)cell->val.len;
}

/* Splits the leaf near its byte middle with the new cell placed among its cells, the one it replaces left out, and
 * installs the cell in its half. Virtual slot s is old cell s below pos, the new cell at pos, and above it old cell
 * s - 1, or s when the new cell replaces old cell pos. */
static uint32_t old_of(uint32_t slot, uint32_t pos, bool equal)
{
    return slot < pos ? slot : slot - 1 + equal;
}

static cn_status split_leaf(struct wop *wop, struct held *held, uint32_t entry, uint32_t pos, bool equal,
                            const struct new_cell *cell)
{
    uint8_t *leaf = buf_data(held->node);
    uint32_t n = pg_n(leaf) - equal + 1, total = 0, cut = 1, left = 0, best_gap = UINT32_MAX;
    for (uint32_t slot = 0; slot < n; slot++)
        total += (slot == pos ? new_size(wop, cell) : cell_size(leaf, old_of(slot, pos, equal), false)) + 2;
    for (uint32_t cut_at = 1; cut_at < n; cut_at++) {
        uint32_t slot = cut_at - 1;
        left += (slot == pos ? new_size(wop, cell) : cell_size(leaf, old_of(slot, pos, equal), false)) + 2;
        uint32_t gap = left > total / 2 ? left - total / 2 : total / 2 - left;
        if (left <= PS - LEAF_SLOTS_AT && total - left <= PS - LEAF_SLOTS_AT && gap < best_gap) {
            best_gap = gap;
            cut = cut_at;
        }
    }
    buf_frame *sib = nullptr;
    CN_TRY(page_new(wop, nullptr, page_type_at(wop->tree, 0), pg_pref(leaf).page_id, &sib));
    uint8_t *right = buf_data(sib);
    leaf_init(right);
    for (uint32_t slot = cut; slot < n; slot++) {
        if (slot == pos) {
            leaf_insert(right, pg_n(right), wop->key, cell->val, cell->lob);
        } else {
            cell_append(right, leaf, old_of(slot, pos, equal), false);
        }
    }
    uint32_t keep = pos >= cut ? cut : cut - 1 + equal;
    slots_truncate(leaf, keep, false);
    if (equal && pos < keep) slot_remove(leaf, pos, false);
    bool compacted = page_compact(leaf, false);
    CN_ASSERT(compacted);
    if (pos < cut) leaf_insert(leaf, pos, wop->key, cell->val, cell->lob);
    struct fmt_leaf_cell last, first;
    bool decoded = leaf_cell(leaf, pg_n(leaf) - 1, &last) && leaf_cell(right, 0, &first);
    CN_ASSERT(decoded);
    wop->sep_len = separator(last.key, first.key, wop->sep);
    uint8_t *parent = buf_data(held->parent);
    const struct fmt_inner_cell upper = {.child = pg_pref(right), .rows = pg_n(right), .key = {wop->sep, wop->sep_len}};
    inner_insert(parent, entry + 1, &upper);
    set_rows(parent, entry, pg_n(leaf));
    buf_mark_dirty(wop->fx.pool, held->parent);
    buf_unfix(wop->fx.pool, sib, BUF_EXCLUSIVE);
    atomic_fetch_add_explicit(&wop->tree->n_pages, 1, memory_order_relaxed);
    return CN_OK;
}

/* The lower bound is the only slot that may be reused: moving its suffix earlier cannot cross a separator or a live
 * key. */
static uint32_t reuse_aborted(struct wop *wop, uint8_t *leaf, uint32_t pos)
{
    uint32_t i = 0;
    for (; i < wop->count && pos < pg_n(leaf); pos++) {
        struct fmt_leaf_cell old;
        if (!leaf_cell(leaf, pos, &old)) break;
        cn_slice key = wop->items[i].key, value = wop->items[i].value;
        if (key_cmp(old.key, key) < 0) continue;
        if (old.value_is_lob || old.value.len != value.len || old.key.len != key.len ||
            key.len < FMT_VERSION_SUFFIX_BYTES)
            break;
        uint64_t prefix = key.len - FMT_VERSION_SUFFIX_BYTES;
        base_cursor suffix = {old.key.ptr + prefix, old.key.ptr + key.len};
        uint64_t writer;
        if (memcmp(old.key.ptr, key.ptr, prefix) || !base_rd_u64be(&suffix, &writer) || ~writer != wop->aborted) break;
        memcpy(leaf + (old.key.ptr - leaf) + prefix, key.ptr + prefix, FMT_VERSION_SUFFIX_BYTES);
        if (value.len) memcpy(leaf + (old.value.ptr - leaf), value.ptr, value.len);
        i++;
    }
    return i;
}

static bool lob_of(cn_slice value, struct fmt_lob *out)
{
    base_cursor cur = {value.ptr + value.len - LOB_BYTES, value.ptr + value.len};
    return fmt_lob_decode(&cur, out);
}

/* The delta's page count includes its large values, which its drain gives back. */
static void lob_added(struct wop *wop, const struct new_cell *cell)
{
    struct fmt_lob lob;
    if (cell->lob && wop->tree->tree_id == BT_TREE_ID_DELTA && lob_of(cell->val, &lob))
        atomic_fetch_add_explicit(&wop->tree->n_pages, lob_all_pages(&lob), memory_order_relaxed);
}

static void lob_removed(struct wop *wop, const struct fmt_lob *lob)
{
    sm_free_lob(wop->fx.edit, lob);
    if (wop->tree->tree_id == BT_TREE_ID_DELTA)
        atomic_fetch_sub_explicit(&wop->tree->n_pages, lob_all_pages(lob), memory_order_relaxed);
}

/* The change itself, on the latched current leaf. Nothing after it can miss or fail. */
static cn_status leaf_apply(struct wop *wop, struct held *held, uint32_t entry, bool pess)
{
    uint8_t *leaf = buf_data(held->node);
    uint32_t pos = 0;
    bool equal = false;
    struct fmt_leaf_cell old = {0};
    fmt_pref here = pg_pref(leaf);
    if (!leaf_find(leaf, wop->key, false, &pos, &equal) || (equal && !leaf_cell(leaf, pos, &old))) {
        held_drop(wop, held);
        return corrupt(&wop->fx, here);
    }
    if (!wop->done && wop->aborted && !equal && (wop->done = reuse_aborted(wop, leaf, pos)) != 0) {
        buf_mark_dirty(wop->fx.pool, held->node);
        return CN_OK;
    }
    struct fmt_lob old_lob = {0};
    bool free_old = false;
    if (equal && old.value_is_lob) {
        if (wop->done) return BT_PESSIMISTIC;
        free_old = lob_of(old.value, &old_lob);
        if (!free_old) {
            held_drop(wop, held);
            return corrupt(&wop->fx, here);
        }
    }
    if (wop->del) {
        if (!equal) return CN_EOF;
        uint32_t removed = 1;
        if (wop->items) {
            while (!free_old && removed < wop->count && pos + removed < pg_n(leaf)) {
                struct fmt_leaf_cell next;
                if (!leaf_cell(leaf, pos + removed, &next) || next.value_is_lob ||
                    key_cmp(next.key, wop->items[removed].key))
                    break;
                removed++;
            }
            wop->done = removed;
        }
        for (uint32_t i = removed; i; i--) slot_remove(leaf, pos + i - 1, false);
        buf_mark_dirty(wop->fx.pool, held->node);
        if (free_old) lob_removed(wop, &old_lob);
        atomic_fetch_sub_explicit(&wop->tree->n_entries, removed, memory_order_relaxed);
        return CN_OK;
    }
    struct new_cell cell = {.val = wop->val, .lob = wop->flags == BT_PUT_LOB};
    if (wop->flags == BT_PUT_ADD && equal) {
        int64_t lhs = 0, rhs = 0, sum = 0;
        if (old.value_is_lob || old.value.len != 9 || old.value.ptr[0] != DELTA_ADD) return CN_ERR_ARGUMENT;
        lhs = (int64_t)base_le64(old.value.ptr + 1);
        rhs = (int64_t)base_le64(wop->val.ptr + 1);
        if (ckd_add(&sum, lhs, rhs)) return CN_ERR_ARGUMENT;
        cell.sum[0] = DELTA_ADD;
        base_put_le64(cell.sum + 1, (uint64_t)sum);
        cell.val = (cn_slice){cell.sum, 9};
    }
    uint32_t room = page_room(leaf, false);
    if (room == UINT32_MAX) {
        held_drop(wop, held);
        return corrupt(&wop->fx, here);
    }
    uint32_t freed = equal ? LEAF_CELL_HEAD + (uint32_t)old.key.len + (uint32_t)old.value.len + 2 : 0;
    bool fits = room + freed >= new_size(wop, &cell) + 2;
    if (!fits && !pess) return BT_PESSIMISTIC;
    if (!pess && !equal && !wop->done && wop->count > 1 && pg_n(leaf) < SLOTS_MAX) {
        wop->done = leaf_insert_sorted(leaf, pos, wop->items, wop->count, room);
        buf_mark_dirty(wop->fx.pool, held->node);
        atomic_fetch_add_explicit(&wop->tree->n_entries, wop->done, memory_order_relaxed);
        return CN_OK;
    }
    if (!fits && held->parent == nullptr) CN_TRY(grow_root(wop, held));
    if (fits) {
        if (equal) slot_remove(leaf, pos, false);
        leaf_insert(leaf, pos, wop->key, cell.val, cell.lob);
    } else {
        CN_TRY(split_leaf(wop, held, entry, pos, equal, &cell));
    }
    buf_mark_dirty(wop->fx.pool, held->node);
    if (free_old) lob_removed(wop, &old_lob);
    lob_added(wop, &cell);
    if (!equal) atomic_fetch_add_explicit(&wop->tree->n_entries, 1, memory_order_relaxed);
    return CN_OK;
}

static cn_status first_leaf(struct wop *wop, struct held *held)
{
    buf_frame *leaf = nullptr;
    CN_TRY(page_new(wop, nullptr, FMT_PAGE_LEAF_SLOTTED, 0, &leaf));
    leaf_init(buf_data(leaf));
    struct new_cell cell = {.val = wop->val, .lob = wop->flags == BT_PUT_LOB};
    leaf_insert(buf_data(leaf), 0, wop->key, cell.val, cell.lob);
    lob_added(wop, &cell);
    wop->tree->ref =
        (struct fmt_tree_ref){.root = pg_pref(buf_data(leaf)), .height = 1, .leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    atomic_fetch_add_explicit(&wop->tree->n_pages, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&wop->tree->n_entries, 1, memory_order_relaxed);
    held->extra = leaf;
    return CN_OK;
}

static uint32_t room_wanted(const struct wop *wop, uint32_t level)
{
    // A left trim adds nothing, and a split on its way would move children of its plan out of the page it trims.
    if (wop->kind == WOP_TRIM_LEFT) return 0;
    // A splice splits its own page only once it knows where the replaced range lies.
    return wop->kind == WOP_SPLICE && level == wop->stop ? 0 : INNER_ROOM;
}

/* Gives inner cell i the key, which may point anywhere, the same page included. */
static void inner_rekey(uint8_t *page, uint32_t entry_at, cn_slice key)
{
    struct fmt_inner_cell cell;
    uint8_t copy[FMT_INNER_CELL_MAX], key_copy[KEY_BUF];
    bool done = inner_cell(page, entry_at, &cell);
    base_wcursor out = {copy, copy + sizeof copy};
    done = done && fmt_inner_cell_encode(&cell, &out);
    base_cursor src = {copy, out.p};
    done = done && fmt_inner_cell_decode(&src, &cell);
    CN_ASSERT(done && key.len <= sizeof key_copy);
    if (key.len > 0) memcpy(key_copy, key.ptr, key.len);
    cell.key = (cn_slice){key_copy, key.len};
    slot_remove(page, entry_at, true);
    inner_insert(page, entry_at, &cell);
}

/* Entry 0 of an inner page covers everything below entry 1, so its key is empty. */
static void first_key_clear(uint8_t *page)
{
    struct fmt_inner_cell cell;
    if (pg_n(page) > 0 && inner_cell(page, 0, &cell) && cell.key.len > 0) inner_rekey(page, 0, (cn_slice){nullptr, 0});
}

static uint32_t page_used(const uint8_t *page, bool inner)
{
    return PS - slots_at(inner) - page_room(page, inner);
}

static uint64_t rows_of(const uint8_t *page)
{
    if (pg_level(page) == 0) return pg_n(page);
    uint64_t rows = 0;
    for (uint32_t i = 0; i < pg_n(page); i++) {
        struct fmt_inner_cell cell = {0};
        if (inner_cell(page, i, &cell)) rows += cell.rows;
    }
    return rows;
}

static bool underfull(const uint8_t *page, bool packed_leaves)
{
    if (pg_level(page) > 0) return pg_n(page) < 3;
    return !packed_leaves && page_used(page, false) < (PS - LEAF_SLOTS_AT) / 4;
}

/* Moves the first k cells of the right page to the end of the left one, or the last k of the left to the front of the
 * right. The parent's separator follows. False, with nothing changed, when a page has no room. */
static bool cells_shift(uint8_t *parent, uint32_t left_at, uint8_t *left, uint8_t *right, uint32_t count, bool to_left)
{
    struct fmt_inner_cell sep_cell, edge;
    uint8_t sep[KEY_BUF], next[KEY_BUF];
    uint32_t n_left = pg_n(left), moved = 0;
    if (!inner_cell(parent, left_at + 1, &sep_cell)) return false;
    memcpy(sep, sep_cell.key.ptr, sep_cell.key.len);
    uint32_t sep_len = (uint32_t)sep_cell.key.len;
    const uint8_t *from = to_left ? right : left;
    uint32_t first = to_left ? 0 : n_left - count;
    for (uint32_t i = first; i < first + count; i++) moved += cell_size(from, i, true) + 2;
    // The cell that becomes the right page's first gives its key to the parent.
    if (!inner_cell(from, to_left ? count : first, &edge)) return false;
    memcpy(next, edge.key.ptr, edge.key.len);
    uint32_t next_len = (uint32_t)edge.key.len;
    const uint8_t *dst_page = to_left ? left : right;
    if (page_room(dst_page, true) < moved + sep_len || page_room(parent, true) + sep_len < next_len) return false;
    uint64_t rows = 0;
    if (to_left) {
        for (uint32_t i = 0; i < count; i++) {
            struct fmt_inner_cell cell;
            bool decoded = inner_cell(right, i, &cell);
            CN_ASSERT(decoded);
            if (i == 0) cell.key = (cn_slice){sep, sep_len};
            inner_insert(left, n_left + i, &cell);
            rows += cell.rows;
        }
        for (uint32_t i = count; i-- > 0;) slot_remove(right, i, true);
        first_key_clear(right);
    } else {
        inner_rekey(right, 0, (cn_slice){sep, sep_len});
        for (uint32_t i = 0; i < count; i++) {
            struct fmt_inner_cell cell;
            bool decoded = inner_cell(left, first + i, &cell);
            CN_ASSERT(decoded);
            inner_insert(right, i, &cell);
            rows += cell.rows;
        }
        slots_truncate(left, first, true);
        first_key_clear(right);
    }
    inner_rekey(parent, left_at + 1, (cn_slice){next, next_len});
    struct fmt_inner_cell left_cell = {0}, right_cell = {0};
    bool decoded = inner_cell(parent, left_at, &left_cell) && inner_cell(parent, left_at + 1, &right_cell);
    CN_ASSERT(decoded);
    set_rows(parent, left_at, to_left ? left_cell.rows + rows : left_cell.rows - rows);
    set_rows(parent, left_at + 1, to_left ? right_cell.rows - rows : right_cell.rows + rows);
    return true;
}

/* Children le and le + 1 of the parent, all latched exclusive and current. When one is underfull, the right page
 * merges into the left if both fit in one page, or inner pages trade cells until each has 3. *merged is set when the
 * right page went. That page is freed in the edit unchanged, so a cursor saved on it reads it as it was, like a
 * copied page. */
static void pair_balance(struct wop *wop, buf_frame *parent_frame, uint32_t left_at, buf_frame *left_frame,
                         buf_frame *right_frame, bool *merged)
{
    uint8_t *parent = buf_data(parent_frame), *left = buf_data(left_frame), *right = buf_data(right_frame);
    bool inner = pg_level(left) > 0, packed_leaves = wop->tree->ref.leaf_kind == FMT_PAGE_LEAF_PACKED;
    uint32_t n_left = pg_n(left), n_right = pg_n(right);
    struct fmt_inner_cell sep_cell, left_cell = {0}, right_cell = {0};
    *merged = false;
    if (!inner && packed_leaves) return;
    if (!underfull(left, packed_leaves) && !underfull(right, packed_leaves)) return;
    bool decoded = inner_cell(parent, left_at + 1, &sep_cell) && inner_cell(parent, left_at, &left_cell) &&
                   inner_cell(parent, left_at + 1, &right_cell);
    CN_ASSERT(decoded);
    uint32_t sep_len = inner ? (uint32_t)sep_cell.key.len : 0;
    if (page_used(left, inner) + page_used(right, inner) + sep_len <= PS - slots_at(inner) &&
        n_left + n_right <= SLOTS_MAX) {
        uint8_t sep[KEY_BUF];
        memcpy(sep, sep_cell.key.ptr, sep_len);
        for (uint32_t i = 0; i < n_right; i++) {
            if (!inner) {
                cell_append(left, right, i, false);
                continue;
            }
            struct fmt_inner_cell cell;
            decoded = inner_cell(right, i, &cell);
            CN_ASSERT(decoded);
            if (i == 0) cell.key = (cn_slice){sep, sep_len};
            inner_insert(left, n_left + i, &cell);
        }
        set_rows(parent, left_at, left_cell.rows + right_cell.rows);
        slot_remove(parent, left_at + 1, true);
        fmt_pref gone = pg_pref(right);
        sm_free(wop->fx.edit, gone.page_id, 1, gone.write_gen);
        atomic_fetch_sub_explicit(&wop->tree->n_pages, 1, memory_order_relaxed);
        *merged = true;
    } else if (inner && n_left < 3 && n_right >= 6 - n_left) {
        if (!cells_shift(parent, left_at, left, right, 3 - n_left, true)) return;
        buf_mark_dirty(wop->fx.pool, right_frame);
    } else if (inner && n_right < 3 && n_left >= 6 - n_right) {
        if (!cells_shift(parent, left_at, left, right, 3 - n_right, false)) return;
        buf_mark_dirty(wop->fx.pool, right_frame);
    } else {
        return;
    }
    buf_mark_dirty(wop->fx.pool, left_frame);
    buf_mark_dirty(wop->fx.pool, parent_frame);
}

/* The splice's result does not fit in its page, so a new right page takes the cells from a cut outside [ent0, ent1):
 * the one that balances bytes best and leaves both halves 3 children when it can. The node becomes the half that holds
 * the range, the other half goes to extra, and *left_entry is the left half's entry in the parent. */
static cn_status splice_split(struct wop *wop, struct held *held, uint32_t entry, uint32_t added, uint32_t *ent0,
                              uint32_t *ent1, uint32_t *left_entry)
{
    uint8_t *page = buf_data(held->node);
    uint32_t n = pg_n(page), cap = PS - INNER_SLOTS_AT, best = 0, best_score = UINT32_MAX;
    uint16_t size[SLOTS_MAX + 1] = {0};
    for (uint32_t j = 0; j < n; j++) {
        struct fmt_inner_cell cell;
        if (!inner_cell(page, j, &cell)) return CN_ERR_CORRUPT_PAGE;
        size[j + 1] = (uint16_t)(size[j] + cell_size(page, j, true) + 2);
    }
    for (uint32_t cut = 1; cut < n; cut++) {
        struct fmt_inner_cell cut_cell;
        if ((cut > *ent0 && cut < *ent1) || !inner_cell(page, cut, &cut_cell)) continue;
        uint32_t key_c = (uint32_t)cut_cell.key.len, left_bytes = 0, right_bytes = 0, left_n = 0, right_n = 0;
        if (cut <= *ent0) {
            left_bytes = size[cut];
            right_bytes =
                size[*ent0] - size[cut] + added + size[n] - size[*ent1] - (cut < *ent0 ? key_c : wop->sep_len);
            left_n = cut;
            right_n = *ent0 - cut + wop->n_cells + n - *ent1;
        } else {
            left_bytes = size[*ent0] + added + size[cut] - size[*ent1];
            right_bytes = size[n] - size[cut] - key_c;
            left_n = *ent0 + wop->n_cells + cut - *ent1;
            right_n = n - cut;
        }
        if (left_bytes > cap || right_bytes > cap || left_n == 0 || right_n == 0 || left_n > SLOTS_MAX ||
            right_n > SLOTS_MAX)
            continue;
        uint32_t score = (left_n < 3 || right_n < 3 ? cap + 1 : 0) +
                         (left_bytes > right_bytes ? left_bytes - right_bytes : right_bytes - left_bytes);
        if (score < best_score) {
            best_score = score;
            best = cut;
        }
    }
    if (best == 0) return CN_ERR_ARGUMENT;
    if (held->parent == nullptr) {
        CN_TRY(grow_root(wop, held));
        entry = 0;
    }
    uint8_t sep[KEY_BUF];
    uint32_t sep_len = 0;
    struct fmt_inner_cell cut;
    bool decoded = inner_cell(page, best, &cut);
    CN_ASSERT(decoded);
    if (best == *ent0) {
        memcpy(sep, wop->sep, wop->sep_len);
        sep_len = wop->sep_len;
    } else {
        memcpy(sep, cut.key.ptr, cut.key.len);
        sep_len = (uint32_t)cut.key.len;
    }
    buf_frame *sib = nullptr;
    CN_TRY(page_new(wop, nullptr, FMT_PAGE_INNER, pg_pref(page).page_id, &sib));
    uint8_t *right = buf_data(sib);
    inner_init(right, pg_level(page));
    cut.key = (cn_slice){nullptr, 0};
    inner_insert(right, 0, &cut);
    for (uint32_t j = best + 1; j < n; j++) cell_append(right, page, j, true);
    slots_truncate(page, best, true);
    bool compacted = page_compact(page, true);
    CN_ASSERT(compacted);
    const struct fmt_inner_cell upper = {.child = pg_pref(right), .key = {sep, sep_len}};
    inner_insert(buf_data(held->parent), entry + 1, &upper);
    buf_mark_dirty(wop->fx.pool, held->parent);
    atomic_fetch_add_explicit(&wop->tree->n_pages, 1, memory_order_relaxed);
    *left_entry = entry;
    if (best <= *ent0) {
        held->extra = held->node;
        held->node = sib;
        *ent0 -= best;
        *ent1 -= best;
    } else {
        held->extra = sib;
    }
    return CN_OK;
}

/* A splice or left trim on the latched, current page at level stop. entry is its entry in the held parent. Every check
 * comes before the first change. */
static cn_status inner_apply(struct wop *wop, struct held *held, uint32_t entry)
{
    uint8_t *page = buf_data(held->node);
    uint32_t n = pg_n(page), ent0 = 0, ent1 = 0, removed = 0;
    uint64_t rows_out = 0, rows_in = 0;
    fmt_pref here = pg_pref(page);
    uint32_t room = page_room(page, true);
    bool valid = room != UINT32_MAX;
    if (wop->kind == WOP_SPLICE) {
        valid = valid && inner_find(page, wop->key, false, &ent0);
        if (valid && wop->to.len == 0) {
            ent1 = n;
        } else if (valid) {
            valid = inner_find(page, wop->to, true, &ent1);
            ent1++;
        }
    } else {
        const struct bt_free_plan *plan = wop->plan;
        ent1 = plan->n_parents_freed > 0 ? 1 : plan->n_pages;
        if (ent1 >= n) return CN_ERR_ARGUMENT;
    }
    for (uint32_t i = ent0; valid && i < ent1; i++) {
        struct fmt_inner_cell cell;
        valid = inner_cell(page, i, &cell);
        if (!valid) break;
        removed += cell_size(page, i, true) + 2;
        rows_out += cell.rows;
        // A left trim removes exactly the children its plan read before the edit.
        if (wop->kind == WOP_TRIM_LEFT) {
            const struct bt_free_plan *plan = wop->plan;
            fmt_pref want = plan->n_parents_freed > 0 ? plan->pages[plan->n_pages - 1] : plan->pages[i];
            if (!pref_eq(cell.child, want)) return CN_ERR_ARGUMENT;
        }
    }
    if (!valid) {
        held_drop(wop, held);
        return corrupt(&wop->fx, here);
    }
    bool split = false, gone = false;
    uint32_t left_entry = 0;
    if (wop->kind == WOP_SPLICE) {
        uint32_t need = 0;
        for (uint32_t i = 0; i < wop->n_cells; i++) {
            uint32_t key = i == 0 ? 0 : (uint32_t)wop->cells[i].key.len;
            need += INNER_CELL_HEAD + key + (uint32_t)wop->cells[i].summary.len + 2;
            rows_in += wop->cells[i].rows;
        }
        // A splice that empties its page removes it from the parent. The root, or a parent's only child, stays.
        gone = n - (ent1 - ent0) + wop->n_cells == 0;
        if (ent1 <= ent0 || (gone && (held->parent == nullptr || pg_n(buf_data(held->parent)) < 2)))
            return CN_ERR_ARGUMENT;
        struct fmt_inner_cell first;
        bool decoded = inner_cell(page, ent0, &first);
        CN_ASSERT(decoded);
        wop->sep_len = (uint32_t)first.key.len;
        memcpy(wop->sep, first.key.ptr, first.key.len);
        if (room + removed < need + wop->sep_len) {
            cn_status status = splice_split(wop, held, entry, need + wop->sep_len, &ent0, &ent1, &left_entry);
            if (status == CN_ERR_CORRUPT_PAGE) {
                held_drop(wop, held);
                return corrupt(&wop->fx, here);
            }
            CN_TRY(status);
            split = true;
            page = buf_data(held->node);
        }
    }
    for (uint32_t i = ent1; i-- > ent0;) slot_remove(page, i, true);
    bool compacted = page_compact(page, true);
    CN_ASSERT(compacted);
    // The first new cell takes the key of the entry it replaces, which bounds it in the parent.
    for (uint32_t i = 0; i < wop->n_cells; i++) {
        struct fmt_inner_cell cell = wop->cells[i];
        if (i == 0) cell.key = (cn_slice){wop->sep, wop->sep_len};
        inner_insert(page, ent0 + i, &cell);
    }
    first_key_clear(page);
    buf_mark_dirty(wop->fx.pool, held->node);
    if (held->parent != nullptr) {
        uint8_t *parent = buf_data(held->parent);
        if (split) {
            buf_frame *left_frame = held->node, *right_frame = held->extra;
            uint32_t left_at = left_entry;
            struct fmt_inner_cell rcell;
            bool decoded = inner_cell(parent, left_at + 1, &rcell);
            CN_ASSERT(decoded);
            if (!pref_eq(rcell.child, pg_pref(buf_data(right_frame)))) {
                left_frame = held->extra;
                right_frame = held->node;
            }
            set_rows(parent, left_at, rows_of(buf_data(left_frame)));
            set_rows(parent, left_at + 1, rows_of(buf_data(right_frame)));
            bool merged = false;
            pair_balance(wop, held->parent, left_at, left_frame, right_frame, &merged);
        } else if (gone) {
            slot_remove(parent, entry, true);
            first_key_clear(parent);
            sm_free(wop->fx.edit, here.page_id, 1, here.write_gen);
            atomic_fetch_sub_explicit(&wop->tree->n_pages, 1, memory_order_relaxed);
        } else {
            set_rows(parent, entry, rows_of(page));
        }
        buf_mark_dirty(wop->fx.pool, held->parent);
    }
    atomic_fetch_add_explicit(&wop->tree->n_pages, wop->n_cells, memory_order_relaxed);
    atomic_fetch_sub_explicit(&wop->tree->n_pages, wop->kind == WOP_SPLICE ? ent1 - ent0 : 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&wop->tree->n_entries, rows_in, memory_order_relaxed);
    atomic_fetch_sub_explicit(&wop->tree->n_entries, rows_out, memory_order_relaxed);
    return CN_OK;
}

/* One descent. Optimistic: shared latches down to an exclusive leaf, which must be current and roomy. Exclusive:
 * root_latch until the root is settled, then exclusive coupling, copying and splitting before each step down. */
static cn_status write_try(struct wop *wop, bool pess)
{
    struct bt_fix *fix = &wop->fx;
    bt_tree *tree = wop->tree;
    struct held held = {0};
    if (pess) {
        sch_latch_excl(&tree->root_latch, OS_RANK_TREE_LATCH);
    } else {
        sch_latch_shared(&tree->root_latch, OS_RANK_TREE_LATCH);
    }
    fmt_pref root = tree->ref.root;
    uint32_t level = tree->ref.height > 0 ? tree->ref.height - 1u : 0;
    cn_status status = CN_OK;
    bool resident = false;
    if (root.page_id == 0) {
        if (!wop->del && pess) {
            held.root_latch = true;
            status = first_leaf(wop, &held);
            held_drop(wop, &held);
            return status;
        }
        if (pess) {
            sch_latch_release_excl(&tree->root_latch, OS_RANK_TREE_LATCH);
        } else {
            sch_latch_release_shared(&tree->root_latch, OS_RANK_TREE_LATCH);
        }
        return wop->del ? CN_EOF : BT_PESSIMISTIC;
    }
    held.node_mode = pess || level == 0 ? BUF_EXCLUSIVE : BUF_SHARED;
    status = fix_resident(fix, root, level, held.node_mode, &held.node, &resident);
    if (pess) {
        held.root_latch = true;
    } else {
        sch_latch_release_shared(&tree->root_latch, OS_RANK_TREE_LATCH);
    }
    if (status != CN_OK || !resident) {
        held_drop(wop, &held);
        return status != CN_OK ? status : fix_missing(fix, root, level);
    }
    uint32_t entry = 0;
    if (pess) {
        status = make_current(wop, &held.node, nullptr, 0);
        uint32_t room = status == CN_OK && level > 0 ? page_room(buf_data(held.node), true) : UINT32_MAX;
        if (status == CN_OK && room < room_wanted(wop, level)) {
            status = grow_root(wop, &held);
            if (status == CN_OK) status = split_inner(wop, &held, 0);
        }
        // Past the root, only a root leaf or a splice's own root page can still change the tree's reference.
        if (status == CN_OK && level > 0 && held.parent == nullptr &&
            !(wop->kind == WOP_SPLICE && level == wop->stop)) {
            sch_latch_release_excl(&tree->root_latch, OS_RANK_TREE_LATCH);
            held.root_latch = false;
        }
    }
    while (status == CN_OK && level > wop->stop) {
        const uint8_t *node = buf_data(held.node);
        struct fmt_inner_cell cell;
        fmt_pref here = pg_pref(node);
        if (!inner_find(node, wop->key, false, &entry) || !inner_cell(node, entry, &cell)) {
            held_drop(wop, &held);
            return corrupt(fix, here);
        }
        if (!pess && wop->count > 1 && entry + 1 < pg_n(node)) {
            struct fmt_inner_cell next;
            if (!inner_cell(node, entry + 1, &next)) {
                held_drop(wop, &held);
                return corrupt(fix, here);
            }
            while (wop->count > 1 && key_cmp(wop->items[wop->count - 1].key, next.key) >= 0) wop->count--;
        }
        enum buf_mode mode = pess || level == wop->stop + 1 ? BUF_EXCLUSIVE : BUF_SHARED;
        buf_frame *child = nullptr;
        status = fix_resident(fix, cell.child, level - 1, mode, &child, &resident);
        if (status != CN_OK || !resident) {
            held_drop(wop, &held);
            return status != CN_OK ? status : fix_missing(fix, cell.child, level - 1);
        }
        if (held.parent != nullptr) buf_unfix(fix->pool, held.parent, held.parent_mode);
        if (held.root_latch) {
            sch_latch_release_excl(&tree->root_latch, OS_RANK_TREE_LATCH);
            held.root_latch = false;
        }
        held.parent = held.node;
        held.parent_mode = held.node_mode;
        held.node = child;
        held.node_mode = mode;
        level--;
        if (pess) {
            status = make_current(wop, &held.node, held.parent, entry);
            if (status == CN_OK && level > 0 && page_room(buf_data(held.node), true) < room_wanted(wop, level))
                status = split_inner(wop, &held, entry);
        } else if (held.parent != nullptr) {
            buf_unfix(fix->pool, held.parent, held.parent_mode);
            held.parent = nullptr;
        }
    }
    if (status == CN_OK && !pess && buf_needs_cow(fix->pool, held.node)) status = BT_PESSIMISTIC;
    if (status == CN_OK && wop->kind != WOP_ENTRY) {
        status = inner_apply(wop, &held, entry);
    } else if (status == CN_OK) {
        // After a split of the parent, the key's entry may have moved one to the right.
        if (held.parent != nullptr) {
            bool found = inner_find(buf_data(held.parent), wop->key, false, &entry);
            CN_ASSERT(found);
        }
        status = leaf_apply(wop, &held, entry, pess);
        if (status == CN_OK && wop->items != nullptr && !wop->done) {
            wop->done = 1;
            while (!pess && wop->done < wop->count) {
                wop->key = wop->items[wop->done].key;
                wop->val = wop->items[wop->done].value;
                status = leaf_apply(wop, &held, entry, false);
                if (status == BT_PESSIMISTIC) {
                    status = CN_OK;
                    break;
                }
                if (status != CN_OK) break;
                wop->done++;
            }
        }
    }
    if (held.node != nullptr || held.parent != nullptr || held.root_latch) held_drop(wop, &held);
    return status;
}

/* No clean frame. Cleaning submits writes, which no key guard may be held across. Under one, the caller cleans in
 * bt_miss_wait once it holds nothing. */
static cn_status no_frame(struct bt_fix *fix)
{
    if (fix->miss == nullptr) {
        buf_clean_step(fix->pool, BT_CLEAN_BATCH);
        return BT_RESTART;
    }
    cursor_set_miss(fix->miss, fix->pool, fix->sm, fix->tree, (fmt_pref){0}, 0);
    return CN_MISS;
}

static cn_status write_run(struct wop *wop, bool pess)
{
    for (;;) {
        wop->fx.release_gen = sm_release_gen(wop->fx.sm);
        wop->sep_len = 0;
        cn_status status = write_try(wop, pess);
        // A stale frame of a reused id, or no clean frame: cleaning frees one, and the descent starts again.
        if (status == CN_ERR_NO_FRAME) status = no_frame(&wop->fx);
        if (status == BT_PESSIMISTIC) {
            pess = true;
        } else if (status != BT_RESTART) {
            return status;
        }
    }
}

/* Holds the key's path exclusive from the root down to level low and, bottom-up, balances each underfull page with a
 * sibling, then drops roots that have one child. A missing page is read once everything is released. */
/* Where a rebalance stopped: the page to read or judged corrupt, and its level. */
struct rebalance_at {
    fmt_pref want;
    uint32_t miss_level;
    bool resident;
    bool bad;
};

/* Holding root_latch exclusive: goes from the root down to level along the key, each page current, coupling so that
 * only the page at level and its parent stay fixed exclusive. *entry is the parent's entry of that page. */
static cn_status path_to(struct wop *wop, uint32_t level, buf_frame **upper, buf_frame **node, uint32_t *entry,
                         struct rebalance_at *where)
{
    struct bt_fix *fix = &wop->fx;
    uint32_t top = wop->tree->ref.height - 1u;
    where->want = wop->tree->ref.root;
    *upper = nullptr;
    *node = nullptr;
    for (uint32_t depth = top + 1; depth-- > level;) {
        buf_frame *next = nullptr;
        where->miss_level = depth;
        CN_TRY(fix_resident(fix, where->want, depth, BUF_EXCLUSIVE, &next, &where->resident));
        if (!where->resident) return CN_OK;
        cn_status status = make_current(wop, &next, *node, *entry);
        if (*upper != nullptr) buf_unfix(fix->pool, *upper, BUF_EXCLUSIVE);
        *upper = *node;
        *node = next;
        if (status != CN_OK) return status;
        struct fmt_inner_cell cell;
        if (depth == level) return CN_OK;
        if (!inner_find(buf_data(next), wop->key, false, entry) || !inner_cell(buf_data(next), *entry, &cell)) {
            where->bad = true;
            where->want = pg_pref(buf_data(next));
            return CN_OK;
        }
        where->want = cell.child;
    }
    return CN_OK;
}

static cn_status rebalance_try(struct wop *wop, uint32_t low)
{
    struct bt_fix *fix = &wop->fx;
    bt_tree *tree = wop->tree;
    sch_latch_excl(&tree->root_latch, OS_RANK_TREE_LATCH);
    CN_ASSERT(tree->ref.height >= 1 && tree->ref.height <= FMT_TREE_HEIGHT_MAX);
    uint32_t top = tree->ref.height - 1u;
    bool packed = tree->ref.leaf_kind == FMT_PAGE_LEAF_PACKED;
    struct rebalance_at where = {.want = tree->ref.root, .resident = true};
    cn_status status = CN_OK;
    // Bottom-up, with the path walked again for each level, so a level holds its parent and two children, never the
    // path. A level frees at most two pages and copies a few space-map pages. A pathologically tall tree stops before
    // the edit's pending-free buffer would overflow and keeps an underfull page.
    for (uint32_t level = low;
         status == CN_OK && where.resident && !where.bad && level < top && fix->edit->n_pending + 8 <= SM_PENDING_MAX;
         level++) {
        buf_frame *upper = nullptr, *node = nullptr, *sib = nullptr;
        uint32_t here = 0;
        status = path_to(wop, level, &upper, &node, &here, &where);
        uint32_t n = status == CN_OK && where.resident && !where.bad ? pg_n(buf_data(upper)) : 0;
        if (n >= 2 && underfull(buf_data(node), packed)) {
            uint32_t other = here + 1 < n ? here + 1 : here - 1;
            struct fmt_inner_cell cell;
            where.bad = !inner_cell(buf_data(upper), other, &cell);
            where.want = where.bad ? pg_pref(buf_data(upper)) : cell.child;
            where.miss_level = level;
            if (!where.bad) status = fix_resident(fix, where.want, level, BUF_EXCLUSIVE, &sib, &where.resident);
            if (status == CN_OK && sib != nullptr) status = make_current(wop, &sib, upper, other);
            if (status == CN_OK && sib != nullptr) {
                bool merged = false;
                uint32_t left_at = other < here ? other : here;
                pair_balance(wop, upper, left_at, other < here ? sib : node, other < here ? node : sib, &merged);
            }
        }
        if (sib != nullptr) buf_unfix(fix->pool, sib, BUF_EXCLUSIVE);
        if (node != nullptr) buf_unfix(fix->pool, node, BUF_EXCLUSIVE);
        if (upper != nullptr) buf_unfix(fix->pool, upper, BUF_EXCLUSIVE);
    }
    while (status == CN_OK && where.resident && !where.bad && top > low) {
        buf_frame *root = nullptr;
        where.want = tree->ref.root;
        where.miss_level = top;
        status = fix_resident(fix, where.want, top, BUF_EXCLUSIVE, &root, &where.resident);
        if (status != CN_OK || !where.resident) break;
        const uint8_t *page = buf_data(root);
        struct fmt_inner_cell cell;
        bool one = pg_n(page) == 1;
        where.bad = one && !inner_cell(page, 0, &cell);
        if (one && !where.bad) {
            fmt_pref old = pg_pref(page);
            tree->ref.root = cell.child;
            tree->ref.height--;
            sm_free(fix->edit, old.page_id, 1, old.write_gen);
            atomic_fetch_sub_explicit(&tree->n_pages, 1, memory_order_relaxed);
            top--;
        }
        buf_unfix(fix->pool, root, BUF_EXCLUSIVE);
        if (!one) break;
    }
    sch_latch_release_excl(&tree->root_latch, OS_RANK_TREE_LATCH);
    if (status != CN_OK) return status;
    if (where.bad) return corrupt(fix, where.want);
    return where.resident ? CN_OK : fix_missing(fix, where.want, where.miss_level);
}

static cn_status rebalance(struct wop *wop, uint32_t low)
{
    for (;;) {
        wop->fx.release_gen = sm_release_gen(wop->fx.sm);
        if (wop->tree->ref.height <= low + 1) return CN_OK;
        cn_status status = rebalance_try(wop, low);
        if (status == CN_ERR_NO_FRAME) status = no_frame(&wop->fx);
        if (status != BT_RESTART) return status;
    }
}

static cn_status bt_write(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice key,
                          cn_slice val, uint32_t flags, bool del, bt_cursor *miss)
{
    bool lob = flags == BT_PUT_LOB;
    bool val_ok = lob ? val.len == LOB_BYTES || val.len == LOB_BYTES + 1 : val.len <= VAL_MAX;
    if (flags == BT_PUT_ADD) val_ok = val.len == 9 && val.ptr[0] == DELTA_ADD;
    if (key.len == 0 || key.len > FMT_LEAF_KEY_MAX || (!del && (!val_ok || flags > BT_PUT_LOB))) return CN_ERR_ARGUMENT;
    CN_ASSERT(tree->ref.leaf_kind != FMT_PAGE_LEAF_PACKED);
    struct wop wop = {.fx = {.pool = pool, .sm = map, .tree = tree, .miss = miss, .edit = edit},
                      .tree = tree,
                      .key = key,
                      .val = val,
                      .flags = flags,
                      .del = del};
    return write_run(&wop, false);
}

cn_status bt_put(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice key, cn_slice val,
                 uint32_t flags, bt_cursor *miss)
{
    return bt_write(pool, map, edit, tree, key, val, flags, false, miss);
}

cn_status bt_put_leaf(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree,
                      const struct bt_update *items, uint32_t count, uint64_t aborted, bt_cursor *miss, uint32_t *done)
{
    *done = 0;
    if (!count || tree->ref.leaf_kind != FMT_PAGE_LEAF_SLOTTED) return CN_ERR_ARGUMENT;
    for (uint32_t i = 0; i < count; i++) {
        if (!items[i].key.len || items[i].key.len > FMT_LEAF_KEY_MAX || items[i].value.len > VAL_MAX ||
            (i && key_cmp(items[i - 1].key, items[i].key) >= 0))
            return CN_ERR_ARGUMENT;
    }
    struct wop wop = {.fx = {.pool = pool, .sm = map, .tree = tree, .miss = miss, .edit = edit},
                      .tree = tree,
                      .key = items[0].key,
                      .val = items[0].value,
                      .flags = BT_PUT_UPSERT,
                      .items = items,
                      .count = count,
                      .aborted = aborted};
    CN_TRY(write_run(&wop, false));
    *done = wop.done ? wop.done : 1;
    return CN_OK;
}

cn_status bt_del_leaf(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree,
                      const struct bt_update *items, uint32_t count, uint32_t *done)
{
    CN_ASSERT(count && items && tree->ref.leaf_kind == FMT_PAGE_LEAF_SLOTTED);
    struct wop wop = {.fx = {.pool = pool, .sm = map, .tree = tree, .edit = edit},
                      .tree = tree,
                      .key = items[0].key,
                      .del = true,
                      .items = items,
                      .count = count};
    CN_TRY(write_run(&wop, false));
    *done = wop.done;
    return CN_OK;
}

cn_status bt_del(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice key, bt_cursor *miss)
{
    return bt_write(pool, map, edit, tree, key, (cn_slice){0}, 0, true, miss);
}

/* A tree of one leaf, or none, gets a new root over the cells. The old leaf is the caller's to free. */
static cn_status splice_root(struct wop *wop, const struct fmt_inner_cell *cells, uint32_t n)
{
    struct held held = {0};
    sch_latch_excl(&wop->tree->root_latch, OS_RANK_TREE_LATCH);
    held.root_latch = true;
    buf_frame *root = nullptr;
    cn_status status = page_new(wop, nullptr, FMT_PAGE_INNER, 0, &root);
    if (status == CN_OK) {
        uint8_t *page = buf_data(root);
        inner_init(page, 1);
        uint64_t rows = 0;
        for (uint32_t i = 0; i < n; i++) {
            struct fmt_inner_cell cell = cells[i];
            if (i == 0) cell.key = (cn_slice){nullptr, 0};
            inner_insert(page, i, &cell);
            rows += cell.rows;
        }
        bt_tree *tree = wop->tree;
        tree->ref.root = pg_pref(page);
        tree->ref.height = 2;
        atomic_store_explicit(&tree->n_pages, n + 1u, memory_order_relaxed);
        atomic_store_explicit(&tree->n_entries, rows, memory_order_relaxed);
        held.extra = root;
    }
    held_drop(wop, &held);
    return status;
}

static_assert(BT_SPLICE_ROOM == (PS - INNER_SLOTS_AT) / 2 && BT_SPLICE_CELL == INNER_CELL_HEAD + 3);

cn_status bt_splice(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice from, cn_slice dst,
                    const struct fmt_inner_cell *cells, uint32_t n)
{
    uint32_t need = 0;
    for (uint32_t i = 0; i < n; i++)
        need += BT_SPLICE_CELL + (uint32_t)cells[i].key.len + (uint32_t)cells[i].summary.len;
    if (need > BT_SPLICE_ROOM) return CN_ERR_ARGUMENT;
    struct wop wop = {.fx = {.pool = pool, .sm = map, .tree = tree, .edit = edit},
                      .tree = tree,
                      .key = from,
                      .kind = WOP_SPLICE,
                      .stop = 1,
                      .to = dst,
                      .cells = cells,
                      .n_cells = n};
    if (tree->ref.height <= 1) {
        if (n == 0) return CN_ERR_ARGUMENT;
        cn_status status;
        do {
            status = splice_root(&wop, cells, n);
            if (status == CN_ERR_NO_FRAME) status = no_frame(&wop.fx);
        } while (status == BT_RESTART);
        return status;
    }
    CN_TRY(write_run(&wop, true));
    return rebalance(&wop, 1);
}

cn_status bt_rebalance(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice key)
{
    struct wop wop = {.fx = {.pool = pool, .sm = map, .tree = tree, .edit = edit}, .tree = tree, .key = key};
    return rebalance(&wop, tree->ref.leaf_kind == FMT_PAGE_LEAF_PACKED ? 1 : 0);
}

cn_status write_trim_left(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree,
                          const struct bt_free_plan *plan)
{
    struct wop wop = {.fx = {.pool = pool, .sm = map, .tree = tree, .edit = edit},
                      .tree = tree,
                      .kind = WOP_TRIM_LEFT,
                      .stop = 1 + plan->n_parents_freed,
                      .plan = plan};
    return write_run(&wop, true);
}
