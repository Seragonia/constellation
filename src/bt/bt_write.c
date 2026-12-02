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

uint32_t write_pages(uint32_t height, const struct sm *map)
{
    return 2 * (height + 1) + 2 + 2u * (map->height == 0 ? 1u : map->height);
}

uint32_t bt_op_pages(const bt_tree *tree, const struct sm *map)
{
    // A split may add a level, and the height read here may be one below the one the write meets.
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

/* After the first change of an edit a failure halts writes, so no checkpoint captures the half-done edit. */
static cn_status fail_after(struct bt_fix *fix, cn_status status)
{
    if (fix->edit != nullptr && fix->edit->changed) buf_file_halt(fix->pool, fix->sm->slot, status);
    return status;
}

static cn_status corrupt(struct bt_fix *fix, fmt_pref pref)
{
    // A reference saved before a release may name a reused page: that is a re-seek, not damage.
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
    if (page_valid(buf_data(*out), page_type_at(fix->tree, level), fix->tree->tree_id, level)) return CN_OK;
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
    // A transient error must not stop every writer: one more try once the edit changed a page.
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
    uint32_t need; /* bytes the splice adds at its level */
    cn_slice to;
    const struct fmt_inner_cell *cells;
    uint32_t n_cells;
    const struct bt_free_plan *plan;
    uint8_t sep[KEY_BUF];
    uint32_t sep_len;
};

/* Frames a descent holds: the parent, the node, and a new page in flight. */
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

/* A new page from the reservation; under latches buf_new or buf_cow may refuse a frame, and the page goes back. */
static cn_status page_new(struct wop *wop, buf_frame *source, uint8_t type, uint64_t near, buf_frame **out)
{
    struct sm *map = wop->fx.sm;
    uint64_t page = sm_alloc(map, wop->fx.edit, near);
    cn_status status = source != nullptr ? buf_cow(wop->fx.pool, source, page, out)
                                         : buf_new(wop->fx.pool, map->slot, page, type, wop->tree->tree_id, out);
    if (status != CN_OK) sm_unalloc(map, wop->fx.edit, page);
    return status;
}

/* Copies a page of an older epoch into this one and links the copy from its parent, or from the tree. */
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

/* Under root_latch held exclusive: a new root above node, whose one entry is node. */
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
    pg_put64(inner + pg_u16(inner + INNER_SLOTS_AT + (size_t)2 * entry) + 4 + 16, rows);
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

/* The cell this write installs: its value, after the increment of BT_PUT_ADD. */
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

/* The change itself, on the latched current leaf: nothing after it can miss or fail. */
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
    struct fmt_lob old_lob = {0};
    bool free_old = false;
    if (equal && old.value_is_lob) {
        base_cursor cur = {old.value.ptr + old.value.len - LOB_BYTES, old.value.ptr + old.value.len};
        free_old = fmt_lob_decode(&cur, &old_lob);
        if (!free_old) {
            held_drop(wop, held);
            return corrupt(&wop->fx, here);
        }
    }
    if (wop->del) {
        if (!equal) return CN_EOF;
        slot_remove(leaf, pos, false);
        buf_mark_dirty(wop->fx.pool, held->node);
        if (free_old) sm_free_lob(wop->fx.edit, &old_lob);
        atomic_fetch_sub_explicit(&wop->tree->n_entries, 1, memory_order_relaxed);
        return CN_OK;
    }
    struct new_cell cell = {.val = wop->val, .lob = wop->flags == BT_PUT_LOB};
    if (wop->flags == BT_PUT_ADD && equal) {
        int64_t lhs = 0, rhs = 0, sum = 0;
        if (old.value_is_lob || old.value.len != 9 || old.value.ptr[0] != DELTA_ADD) return CN_ERR_ARGUMENT;
        lhs = (int64_t)pg_u64(old.value.ptr + 1);
        rhs = (int64_t)pg_u64(wop->val.ptr + 1);
        if (ckd_add(&sum, lhs, rhs)) return CN_ERR_ARGUMENT;
        cell.sum[0] = DELTA_ADD;
        pg_put64(cell.sum + 1, (uint64_t)sum);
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
    if (!fits && held->parent == nullptr) CN_TRY(grow_root(wop, held));
    if (fits) {
        if (equal) slot_remove(leaf, pos, false);
        leaf_insert(leaf, pos, wop->key, cell.val, cell.lob);
    } else {
        CN_TRY(split_leaf(wop, held, entry, pos, equal, &cell));
    }
    buf_mark_dirty(wop->fx.pool, held->node);
    if (free_old) sm_free_lob(wop->fx.edit, &old_lob);
    if (!equal) atomic_fetch_add_explicit(&wop->tree->n_entries, 1, memory_order_relaxed);
    return CN_OK;
}

/* An empty tree gets a root leaf holding the entry. */
static cn_status first_leaf(struct wop *wop, struct held *held)
{
    buf_frame *leaf = nullptr;
    CN_TRY(page_new(wop, nullptr, FMT_PAGE_LEAF_SLOTTED, 0, &leaf));
    leaf_init(buf_data(leaf));
    struct new_cell cell = {.val = wop->val, .lob = wop->flags == BT_PUT_LOB};
    leaf_insert(buf_data(leaf), 0, wop->key, cell.val, cell.lob);
    wop->tree->ref =
        (struct fmt_tree_ref){.root = pg_pref(buf_data(leaf)), .height = 1, .leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    atomic_fetch_add_explicit(&wop->tree->n_pages, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&wop->tree->n_entries, 1, memory_order_relaxed);
    held->extra = leaf;
    return CN_OK;
}

static uint32_t room_wanted(const struct wop *wop, uint32_t level)
{
    return wop->kind == WOP_SPLICE && level == wop->stop && wop->need > INNER_ROOM ? wop->need : INNER_ROOM;
}

/* Entry 0 of an inner page covers everything below entry 1, so its key is empty. */
static void first_key_clear(uint8_t *page)
{
    struct fmt_inner_cell cell;
    if (pg_n(page) == 0 || !inner_cell(page, 0, &cell) || cell.key.len == 0) return;
    uint8_t copy[FMT_INNER_CELL_MAX];
    base_wcursor out = {copy, copy + sizeof copy};
    bool done = fmt_inner_cell_encode(&cell, &out);
    base_cursor src = {copy, out.p};
    done = done && fmt_inner_cell_decode(&src, &cell);
    CN_ASSERT(done);
    cell.key = (cn_slice){nullptr, 0};
    slot_remove(page, 0, true);
    inner_insert(page, 0, &cell);
}

/* Splice or left trim on the latched, current page at level stop. Every check comes before the first change. */
static cn_status inner_apply(struct wop *wop, struct held *held)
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
    if (wop->kind == WOP_SPLICE) {
        uint32_t need = 0;
        for (uint32_t i = 0; i < wop->n_cells; i++) {
            uint32_t key = i == 0 ? 0 : (uint32_t)wop->cells[i].key.len;
            need +=
                INNER_CELL_HEAD + key + (wop->cells[i].summary.len == 0 ? 1 : (uint32_t)wop->cells[i].summary.len) + 2;
            rows_in += wop->cells[i].rows;
        }
        if (ent1 <= ent0 || room + removed < need + KEY_BUF || n - (ent1 - ent0) + wop->n_cells == 0)
            return CN_ERR_ARGUMENT;
        struct fmt_inner_cell first;
        bool decoded = inner_cell(page, ent0, &first);
        CN_ASSERT(decoded);
        wop->sep_len = (uint32_t)first.key.len;
        memcpy(wop->sep, first.key.ptr, first.key.len);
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
        if (status == CN_OK && room < room_wanted(wop, level) && pg_n(buf_data(held.node)) >= 6) {
            status = grow_root(wop, &held);
            if (status == CN_OK) status = split_inner(wop, &held, 0);
        }
        // Past the root only a root leaf can still change the tree's reference, through its split.
        if (status == CN_OK && level > 0 && held.parent == nullptr) {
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
            if (status == CN_OK && level > 0 && page_room(buf_data(held.node), true) < room_wanted(wop, level) &&
                pg_n(buf_data(held.node)) >= 6)
                status = split_inner(wop, &held, entry);
        } else if (held.parent != nullptr) {
            buf_unfix(fix->pool, held.parent, held.parent_mode);
            held.parent = nullptr;
        }
    }
    if (status == CN_OK && !pess && buf_needs_cow(fix->pool, held.node)) status = BT_PESSIMISTIC;
    if (status == CN_OK && wop->kind != WOP_ENTRY) {
        status = inner_apply(wop, &held);
    } else if (status == CN_OK) {
        // After a split of the parent the key's entry may have moved one to the right.
        if (held.parent != nullptr) {
            bool found = inner_find(buf_data(held.parent), wop->key, false, &entry);
            CN_ASSERT(found);
        }
        status = leaf_apply(wop, &held, entry, pess);
    }
    if (held.node != nullptr || held.parent != nullptr || held.root_latch) held_drop(wop, &held);
    return status;
}

static cn_status write_run(struct wop *wop, bool pess)
{
    for (;;) {
        wop->fx.release_gen = sm_release_gen(wop->fx.sm);
        wop->sep_len = 0;
        cn_status status = write_try(wop, pess);
        if (status == CN_ERR_NO_FRAME) {
            // A stale frame of a reused id, or no clean frame: cleaning frees one, and the descent starts again.
            status = buf_clean_step(wop->fx.pool, 16) == CN_ERR_IO_HALTED ? CN_ERR_IO_HALTED : BT_RESTART;
        }
        if (status == BT_PESSIMISTIC) {
            pess = true;
        } else if (status != BT_RESTART) {
            return status;
        }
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

cn_status bt_del(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice key, bt_cursor *miss)
{
    return bt_write(pool, map, edit, tree, key, (cn_slice){0}, 0, true, miss);
}

/* A tree of one leaf, or none, gets a new root over the cells; the old leaf is the caller's to free. */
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

cn_status bt_splice(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice from, cn_slice dst,
                    const struct fmt_inner_cell *cells, uint32_t n)
{
    uint32_t need = 0;
    for (uint32_t i = 0; i < n; i++)
        need += INNER_CELL_HEAD + (uint32_t)cells[i].key.len + (uint32_t)cells[i].summary.len + 3;
    if (need > (PS - INNER_SLOTS_AT) / 2) return CN_ERR_ARGUMENT;
    struct wop wop = {.fx = {.pool = pool, .sm = map, .tree = tree, .edit = edit},
                      .tree = tree,
                      .key = from,
                      .kind = WOP_SPLICE,
                      .stop = 1,
                      .need = need + KEY_BUF,
                      .to = dst,
                      .cells = cells,
                      .n_cells = n};
    if (tree->ref.height <= 1) return n == 0 ? CN_ERR_ARGUMENT : splice_root(&wop, cells, n);
    return write_run(&wop, true);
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
