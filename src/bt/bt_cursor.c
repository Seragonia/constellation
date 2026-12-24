/* Cursors: shared latch coupling from the root, a copy of the current entry, and the separator that bounds the leaf.
 * Leaving a leaf therefore re-seeks from the root and never follows a saved reference that may be stale. */
#include "bt_internal.h"

enum cur_state : uint8_t { CUR_NONE, CUR_ON, CUR_EOF };
/* A forward walk that leaves AHEAD_AFTER leaves in a row has the next AHEAD_PAGES children of the leaf's parent read
 * ahead, at that leaf and then at every AHEAD_STEP-th child it enters. The reads of a window's second half are thus
 * under way while the walk is in its first. */
enum : uint32_t { AHEAD_AFTER = 2, AHEAD_PAGES = BUF_PREFETCH_MAX, AHEAD_STEP = AHEAD_PAGES / 2 };
enum : uint8_t { AHEAD_NONE, AHEAD_STEPS, AHEAD_NOW };

struct bt_cur {
    buf_pool *pool;
    struct sm *sm;
    const bt_tree *tree;
    buf_frame *held;     /* the packed leaf whose block bt_block decoded */
    const uint8_t *page; /* bt_block_copy's last copy of a whole packed leaf, its blocks checked */
    uint8_t *parent;     /* the caller's page for a copy of the leaf's level-1 parent, or null */
    uint64_t release_gen;
    fmt_pref leaf;
    fmt_pref miss;
    uint16_t pos;
    uint16_t key_len;
    uint16_t bound_len;
    uint16_t val_len;
    uint16_t child;  /* the leaf's entry in parent, while has_parent */
    bool has_parent; /* a walk's descent filled parent, and no page was released since */
    uint8_t state;
    uint8_t miss_type;
    bool miss_clean; /* the last CN_MISS found no clean frame: bt_miss_wait cleans instead of reading */
    bool forward;
    bool has_bound; /* forward: the next leaf starts at bound; backward: the previous one ends below it */
    bool val_lob;
    bool decoded; /* the caller still has this block, pinned or copied */
    bool stepped; /* cur_step positioned it: a walk, which reads the rest of the leaf too */
    bool guard;
    bool resume_bound; /* bt_skip_child left the leaf: the next step starts at the bound */
    bool last_child;   /* the leaf is its level-1 parent's last child, or the root */
    uint8_t ahead;     /* the descent under way is a walk's: AHEAD_NOW at its first read-ahead, AHEAD_STEPS after */
    uint8_t walked;    /* leaves a forward walk left in a row, up to AHEAD_AFTER */
    uint8_t sum_len;
    uint8_t summary[FMT_INNER_SUMMARY_MAX];
    uint8_t key[KEY_BUF];
    uint8_t bound[KEY_BUF];
    uint8_t val[VAL_MAX + 1];
};

static_assert(sizeof(struct bt_cur) <= BT_CURSOR_BYTES);

static struct bt_cur *cur_of(bt_cursor *cursor)
{
    return (struct bt_cur *)cursor->opaque;
}

void cursor_set_miss(bt_cursor *cursor, buf_pool *pool, struct sm *map, const bt_tree *tree, fmt_pref pref,
                     uint8_t type)
{
    struct bt_cur *cur = cur_of(cursor);
    cur->pool = pool;
    cur->sm = map;
    cur->tree = tree;
    cur->miss = pref;
    cur->miss_type = type;
    cur->miss_clean = pref.page_id == 0;
}

static void cur_release(struct bt_cur *cur)
{
    if (cur->held != nullptr) buf_unfix(cur->pool, cur->held, BUF_PIN);
    cur->held = nullptr;
    cur->decoded = false;
}

static bool packed(const struct bt_cur *cur)
{
    return cur->tree->ref.leaf_kind == FMT_PAGE_LEAF_PACKED;
}

/* The key of position i in a leaf: a slotted entry's key, or the key of a packed block's first row. */
static bool leaf_key(const struct bt_cur *cur, const uint8_t *leaf, uint32_t idx, uint8_t *buf, cn_slice *key)
{
    if (packed(cur)) {
        uint32_t len = 0;
        if (!packed_first_key(leaf, idx, cur->tree->ref.key_cols, buf, &len)) return false;
        *key = (cn_slice){buf, len};
        return true;
    }
    struct fmt_leaf_cell cell;
    if (!leaf_cell(leaf, idx, &cell)) return false;
    *key = cell.key;
    return true;
}

/* Packed leaves are searched by block: the block that may hold key is the last whose first key is <= key. */
static bool leaf_position(const struct bt_cur *cur, const uint8_t *leaf, cn_slice key, uint8_t mode, int64_t *pos)
{
    uint32_t n = pg_n(leaf);
    if (!packed(cur)) {
        uint32_t slot = 0;
        bool equal = false;
        if (!leaf_find(leaf, key, mode == BT_GT || mode == BT_LE, &slot, &equal)) return false;
        *pos = mode == BT_GE || mode == BT_GT ? (int64_t)slot : (int64_t)slot - 1;
        return true;
    }
    // The first keys of the blocks ascend, so bisection finds the last one at or below key (below it for BT_LT).
    uint8_t buf[8 * FMT_ARITY_MAX];
    uint32_t low = 0, high = n;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        cn_slice here;
        if (!leaf_key(cur, leaf, mid, buf, &here)) return false;
        int cmp = key_cmp(here, key);
        if (mode == BT_LT ? cmp < 0 : cmp <= 0)
            low = mid + 1;
        else
            high = mid;
    }
    int64_t last = (int64_t)low - 1;
    *pos = mode == BT_GE ? (last < 0 ? 0 : last) : mode == BT_GT ? last + 1 : last;
    return true;
}

/* Copies position pos of the latched leaf into the cursor. */
/* Whether the caller's copy is the cursor's leaf and still current. */
static bool page_copied(const struct bt_cur *cur)
{
    if (cur->page == nullptr || sm_release_gen(cur->sm) != cur->release_gen) return false;
    const fmt_pref pref = pg_pref(cur->page);
    return pref.page_id == cur->leaf.page_id && pref.write_gen == cur->leaf.write_gen;
}

static bool cur_take(struct bt_cur *cur, const uint8_t *leaf, uint32_t pos)
{
    cur->leaf = pg_pref(leaf);
    cur->pos = (uint16_t)pos;
    cur->state = CUR_ON;
    if (packed(cur)) {
        uint32_t len = 0;
        if (!packed_first_key(leaf, pos, cur->tree->ref.key_cols, cur->key, &len)) return false;
        cur->key_len = (uint16_t)len;
        return true;
    }
    struct fmt_leaf_cell cell;
    if (!leaf_cell(leaf, pos, &cell)) return false;
    memcpy(cur->key, cell.key.ptr, cell.key.len);
    memcpy(cur->val, cell.value.ptr, cell.value.len);
    cur->key_len = (uint16_t)cell.key.len;
    cur->val_len = (uint16_t)cell.value.len;
    cur->val_lob = cell.value_is_lob;
    return true;
}

/* The children after entry in a level-1 page, at most AHEAD_PAGES, sorted by page id as buf_prefetch takes them. */
static uint32_t ahead_collect(const uint8_t *page, uint32_t entry, fmt_pref *out)
{
    uint32_t n = 0;
    for (uint32_t i = entry + 1; i < pg_n(page) && n < AHEAD_PAGES; i++) {
        struct fmt_inner_cell cell;
        if (!inner_cell(page, i, &cell)) break;
        uint32_t slot = n++;
        for (; slot > 0 && out[slot - 1].page_id > cell.child.page_id; slot--) out[slot] = out[slot - 1];
        out[slot] = cell.child;
    }
    return n;
}

/* One descent for key in mode, then the moves past empty or exhausted leaves through their bounds. */
static cn_status cur_seek(struct bt_cur *cur, cn_slice key, uint8_t mode)
{
    uint8_t want[KEY_BUF];
    memcpy(want, key.ptr, key.len);
    key.ptr = want;
    bool forward = mode == BT_GE || mode == BT_GT;
    for (;;) {
        struct bt_fix fix = {.pool = cur->pool,
                             .sm = cur->sm,
                             .tree = cur->tree,
                             .miss = cur->guard ? (bt_cursor *)cur : nullptr,
                             .release_gen = sm_release_gen(cur->sm)};
        cur->release_gen = fix.release_gen;
        cur->forward = forward;
        cur->has_bound = false;
        cur->last_child = true;
        cur->has_parent = false;
        cur->sum_len = 0;
        fmt_pref pref;
        fmt_pref ahead[AHEAD_PAGES];
        uint32_t height = 0, n_ahead = 0;
        _Atomic uint32_t *latch = (_Atomic uint32_t *)&cur->tree->root_latch;
        sch_latch_shared(latch, OS_RANK_TREE_LATCH);
        pref = cur->tree->ref.root;
        height = cur->tree->ref.height;
        if (pref.page_id == 0) {
            sch_latch_release_shared(latch, OS_RANK_TREE_LATCH);
            cur->state = CUR_EOF;
            return CN_EOF;
        }
        uint32_t level = height - 1;
        buf_frame *node = nullptr;
        bool resident = false;
        cn_status status = fix_resident(&fix, pref, level, BUF_SHARED, &node, &resident);
        sch_latch_release_shared(latch, OS_RANK_TREE_LATCH);
        while (status == CN_OK && resident && level > 0) {
            const uint8_t *page = buf_data(node);
            uint32_t entry = 0;
            struct fmt_inner_cell cell, edge;
            if (!inner_find(page, key, mode == BT_LT, &entry) || !inner_cell(page, entry, &cell)) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            // The deepest separator beside the chosen child bounds its leaf in the direction of travel.
            uint32_t side = forward ? entry + 1 : entry;
            if ((forward ? side < pg_n(page) : side > 0) && inner_cell(page, side, &edge)) {
                memcpy(cur->bound, edge.key.ptr, edge.key.len);
                cur->bound_len = (uint16_t)edge.key.len;
                cur->has_bound = true;
            }
            if (level == 1) {
                cur->last_child = entry + 1 == pg_n(page);
                memcpy(cur->summary, cell.summary.ptr, cell.summary.len);
                cur->sum_len = (uint8_t)cell.summary.len;
                if (cur->parent != nullptr && cur->stepped && forward && packed(cur)) {
                    memcpy(cur->parent, page, FMT_PAGE_SIZE);
                    cur->child = (uint16_t)entry;
                    cur->has_parent = true;
                }
                if (cur->ahead == AHEAD_NOW || (cur->ahead == AHEAD_STEPS && entry % AHEAD_STEP == 0))
                    n_ahead = ahead_collect(page, entry, ahead);
            }
            buf_frame *child = nullptr;
            status = fix_resident(&fix, cell.child, level - 1, BUF_SHARED, &child, &resident);
            if (status == CN_OK && !resident) pref = cell.child;
            buf_unfix(cur->pool, node, BUF_SHARED);
            node = child;
            level--;
        }
        if (status == CN_ERR_CORRUPT_PAGE && node != nullptr) {
            fmt_pref here = pg_pref(buf_data(node));
            buf_unfix(cur->pool, node, BUF_SHARED);
            node = nullptr;
            if (sm_release_gen(cur->sm) != cur->release_gen)
                status = BT_RESTART;
            else
                sm_corruption_seen(cur->sm, here.page_id);
        }
        if (status == CN_OK && !resident) {
            // Submitted with the missing page's own read, so the walk waits once for all of them.
            if (n_ahead != 0) buf_prefetch(cur->pool, cur->sm->slot, ahead, n_ahead);
            status = fix_missing(&fix, pref, level);
        }
        if (status == BT_RESTART) continue;
        if (status != CN_OK) return status;
        const uint8_t *leaf = buf_data(node);
        int64_t pos = 0;
        bool ok = leaf_position(cur, leaf, key, mode, &pos);
        bool inside = ok && pos >= 0 && pos < (int64_t)pg_n(leaf);
        if (inside) ok = cur_take(cur, leaf, (uint32_t)pos);
        fmt_pref here = pg_pref(leaf);
        buf_unfix(cur->pool, node, BUF_SHARED);
        if (!ok) {
            if (sm_release_gen(cur->sm) != cur->release_gen) continue;
            sm_corruption_seen(cur->sm, here.page_id);
            return CN_ERR_CORRUPT_PAGE;
        }
        if (inside) {
            if (n_ahead != 0) buf_prefetch(cur->pool, cur->sm->slot, ahead, n_ahead);
            return CN_OK;
        }
        if (!cur->has_bound) {
            cur->state = CUR_EOF;
            return CN_EOF;
        }
        // An empty or exhausted leaf: the next one starts at the bound, and the previous one ends below it.
        memcpy(want, cur->bound, cur->bound_len);
        key = (cn_slice){want, cur->bound_len};
        mode = forward ? BT_GE : BT_LT;
    }
}

static void cur_open(bt_cursor *cursor, buf_pool *pool, struct sm *map, const bt_tree *tree, bool guard)
{
    struct bt_cur *cur = cur_of(cursor);
    memset(cur, 0, offsetof(struct bt_cur, key));
    cur->pool = pool;
    cur->sm = map;
    cur->tree = tree;
    cur->guard = guard;
}

cn_status bt_seek(bt_cursor *cursor, buf_pool *pool, struct sm *map, const bt_tree *tree, cn_slice key, uint8_t mode)
{
    if (key.len > FMT_INNER_KEY_MAX || mode > BT_LT) return CN_ERR_ARGUMENT;
    cur_open(cursor, pool, map, tree, false);
    return cur_seek(cur_of(cursor), key, mode);
}

/* A forward seek that stays in the cursor's leaf. The leaf must still be resident under the reference and the release
 * counter that the cursor saved, and key must be at or after its first key and below the bound the descent kept. The
 * position is then found inside it. A slotted leaf split or merged in place since fails one of the three, and the
 * caller descends. */
static bool cur_seek_leaf(struct bt_cur *cur, cn_slice key, uint8_t mode, bool *same_block)
{
    if (cur->state != CUR_ON || !cur->forward || cur->resume_bound || mode > BT_GT) return false;
    if (cur->has_bound && key_cmp(key, (cn_slice){cur->bound, cur->bound_len}) >= 0) return false;
    buf_frame *frame = nullptr;
    if (sm_release_gen(cur->sm) != cur->release_gen ||
        !buf_try_fix_resident(cur->pool, cur->sm->slot, cur->leaf, BUF_SHARED, &frame))
        return false;
    const uint8_t *leaf = buf_data(frame);
    uint8_t buf[8 * FMT_ARITY_MAX];
    cn_slice first;
    int64_t pos = 0;
    bool ok = frame_valid(frame, page_type_at(cur->tree, 0), cur->tree->tree_id, 0) && pg_n(leaf) > 0 &&
              leaf_key(cur, leaf, 0, buf, &first) && key_cmp(first, key) <= 0 &&
              leaf_position(cur, leaf, key, mode, &pos) && pos >= 0 && pos < (int64_t)pg_n(leaf);
    bool same = ok && cur->decoded && pos == cur->pos;
    if (ok && !same) {
        cur_release(cur);
        ok = cur_take(cur, leaf, (uint32_t)pos);
        if (!ok) cur->state = CUR_NONE;
    }
    buf_unfix(cur->pool, frame, BUF_SHARED);
    *same_block = same;
    return ok;
}

cn_status bt_seek_from(bt_cursor *cursor, cn_slice key, uint8_t mode, bool *same_block)
{
    struct bt_cur *cur = cur_of(cursor);
    if (key.len > FMT_INNER_KEY_MAX || mode > BT_GT || cur->tree == nullptr) return CN_ERR_ARGUMENT;
    *same_block = false;
    if (cur_seek_leaf(cur, key, mode, same_block)) return CN_OK;
    cur_release(cur);
    cur->walked = 0;
    cur->stepped = false;
    return cur_seek(cur, key, mode);
}

/* The leaf after the cursor's, found in the copy of their parent. Packed leaves and their parents are replaced, never
 * changed under a reader, and while no page was released the references in the copy hold. False, with the cursor as it
 * was, when the parent has no separator after that leaf or the leaf is not resident: the descent then reads it. */
static bool cur_sibling(struct bt_cur *cur)
{
    struct fmt_inner_cell cell, edge;
    const uint32_t entry = (uint32_t)cur->child + 1;
    if (!cur->has_parent || !cur->forward || sm_release_gen(cur->sm) != cur->release_gen ||
        entry + 1 >= pg_n(cur->parent) || !inner_cell(cur->parent, entry, &cell) ||
        !inner_cell(cur->parent, entry + 1, &edge))
        return false;
    buf_frame *frame = nullptr;
    if (!buf_try_fix_resident(cur->pool, cur->sm->slot, cell.child, BUF_SHARED, &frame)) return false;
    const uint8_t *leaf = buf_data(frame);
    uint8_t buf[8 * FMT_ARITY_MAX];
    cn_slice first;
    const bool ok = frame_valid(frame, FMT_PAGE_LEAF_PACKED, cur->tree->tree_id, 0) && pg_n(leaf) > 0 &&
                    leaf_key(cur, leaf, 0, buf, &first) && cur_take(cur, leaf, 0);
    buf_unfix(cur->pool, frame, BUF_SHARED);
    if (!ok) return false;
    memcpy(cur->bound, edge.key.ptr, edge.key.len);
    cur->bound_len = (uint16_t)edge.key.len;
    memcpy(cur->summary, cell.summary.ptr, cell.summary.len);
    cur->sum_len = (uint8_t)cell.summary.len;
    cur->last_child = false;
    cur->child = (uint16_t)entry;
    if (cur->walked >= AHEAD_AFTER && entry % AHEAD_STEP == 0) {
        fmt_pref ahead[AHEAD_PAGES];
        const uint32_t n_ahead = ahead_collect(cur->parent, entry, ahead);
        if (n_ahead != 0) buf_prefetch(cur->pool, cur->sm->slot, ahead, n_ahead);
    }
    return true;
}

/* The next or previous position. It is inside the saved leaf when that leaf is still resident and unchanged in id and
 * generation, found again by the last key because a same-epoch change may shift slots. Otherwise it is a re-seek from
 * the root. */
static cn_status cur_step(struct bt_cur *cur, bool forward)
{
    cur_release(cur);
    if (cur->state == CUR_EOF) return CN_EOF;
    if (cur->state != CUR_ON) return CN_ERR_ARGUMENT;
    if (cur->resume_bound) {
        cur->resume_bound = false;
        if (!cur->has_bound || !cur->forward) {
            cur->state = CUR_EOF;
            return CN_EOF;
        }
        return cur_sibling(cur) ? CN_OK : cur_seek(cur, (cn_slice){cur->bound, cur->bound_len}, BT_GE);
    }
    cur->stepped = true;
    if (cur->forward == forward && page_copied(cur)) {
        const int64_t pos = (int64_t)cur->pos + (forward ? 1 : -1);
        if (pos >= 0 && pos < (int64_t)pg_n(cur->page)) {
            // The checked copy keeps the first key even across a release. Only a re-seek needs it.
            cur->pos = (uint16_t)pos;
            cur->key_len = 0;
            return CN_OK;
        }
    }
    if (cur->page && !cur->key_len && !cur_take(cur, cur->page, cur->pos)) return CN_ERR_CORRUPT_PAGE;
    cn_slice last = {cur->key, cur->key_len};
    buf_frame *frame = nullptr;
    bool same = cur->forward == forward && sm_release_gen(cur->sm) == cur->release_gen &&
                buf_try_fix_resident(cur->pool, cur->sm->slot, cur->leaf, BUF_SHARED, &frame);
    if (same) {
        const uint8_t *leaf = buf_data(frame);
        // A packed leaf never changes in place, so the neighbouring block is the next position.
        int64_t pos = (int64_t)cur->pos + (forward ? 1 : -1);
        bool ok = frame_valid(frame, page_type_at(cur->tree, 0), cur->tree->tree_id, 0) &&
                  (packed(cur) || leaf_position(cur, leaf, last, forward ? BT_GT : BT_LT, &pos));
        bool inside = ok && pos >= 0 && pos < (int64_t)pg_n(leaf);
        if (inside) ok = cur_take(cur, leaf, (uint32_t)pos);
        buf_unfix(cur->pool, frame, BUF_SHARED);
        if (inside && ok) return CN_OK;
    }
    // The cursor leaves its leaf. A forward walk reads ahead from the second leaf it leaves in a row.
    cur->ahead = cur->guard || !forward || cur->walked + 1 < AHEAD_AFTER ? AHEAD_NONE
                 : cur->walked < AHEAD_AFTER                             ? AHEAD_NOW
                                                                         : AHEAD_STEPS;
    cur->walked = forward ? (uint8_t)(cur->walked + (cur->walked < AHEAD_AFTER)) : 0;
    if (forward && cur_sibling(cur)) return CN_OK;
    cn_status status = cur_seek(cur, last, forward ? BT_GT : BT_LT);
    cur->ahead = AHEAD_NONE;
    return status;
}

cn_status bt_next(bt_cursor *cursor)
{
    return cur_step(cur_of(cursor), true);
}

cn_status bt_prev(bt_cursor *cursor)
{
    return cur_step(cur_of(cursor), false);
}

cn_status bt_entry(bt_cursor *cursor, cn_slice *key, cn_slice *val, bool *val_is_lob)
{
    struct bt_cur *cur = cur_of(cursor);
    if (cur->state != CUR_ON || packed(cur)) return cur->state == CUR_EOF ? CN_EOF : CN_ERR_ARGUMENT;
    *key = (cn_slice){cur->key, cur->key_len};
    *val = (cn_slice){cur->val, cur->val_len};
    *val_is_lob = cur->val_lob;
    return CN_OK;
}

cn_status bt_block(bt_cursor *cursor, struct fmt_block *out)
{
    return bt_block_copy(cursor, out, nullptr, nullptr);
}

cn_status bt_block_copy(bt_cursor *cursor, struct fmt_block *out, struct bt_copies *copy, struct fmt_numbers *numbers)
{
    if (numbers) numbers->tag = 0;
    struct bt_cur *cur = cur_of(cursor);
    cur_release(cur);
    if (cur->state != CUR_ON || !packed(cur)) return cur->state == CUR_EOF ? CN_EOF : CN_ERR_ARGUMENT;
    const uint16_t keyspace = cur->tree->keyspace;
    const struct fmt_tree_ref *ref = &cur->tree->ref;
    const struct fmt_keyspace_info *form = packed_form_of(keyspace);
    uint32_t off = 0, rows = 0, len = 0;
    if (copy != nullptr) cur->parent = copy->parent;
    if (copy != nullptr && page_copied(cur)) {
        if (!packed_block(cur->page, cur->pos, &off, &rows, &len)) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(fmt_packed_block_decode_again((base_cursor){cur->page + off, cur->page + off + len}, keyspace, rows,
                                             ref->arity, ref->key_cols, form->has_value, out, numbers));
        cur->decoded = true;
        return CN_OK;
    }
    for (;;) {
        // Packed leaves never change in place: either the saved reference is still the page, or a release makes the
        // cursor re-seek.
        uint64_t gen = sm_release_gen(cur->sm);
        buf_frame *frame = nullptr;
        cn_status status =
            buf_fix(cur->pool, cur->sm->slot, cur->leaf, FMT_PAGE_LEAF_PACKED, cur->tree->tree_id, BUF_PIN, &frame);
        bool moved = sm_release_gen(cur->sm) != gen || gen != cur->release_gen;
        if (status == CN_OK && moved) buf_unfix(cur->pool, frame, BUF_PIN);
        if (moved && (status == CN_OK || status == CN_ERR_CORRUPT_PAGE)) {
            if (cur->page && !cur->key_len && !cur_take(cur, cur->page, cur->pos)) return CN_ERR_CORRUPT_PAGE;
            CN_TRY(cur_seek(cur, (cn_slice){cur->key, cur->key_len}, BT_GE));
            continue;
        }
        if (status == CN_ERR_CORRUPT_PAGE) sm_corruption_seen(cur->sm, cur->leaf.page_id);
        CN_TRY(status);
        const uint8_t *leaf = buf_data(frame);
        status =
            form != nullptr && frame_valid(frame, FMT_PAGE_LEAF_PACKED, cur->tree->tree_id, 0) && cur->pos < pg_n(leaf)
                ? CN_OK
                : CN_ERR_CORRUPT_PAGE;
        // A packed leaf never changes in place, so a block checked once since the frame's load is not checked again.
        // The first BUF_BLOCK_MARKS - 1 blocks have a mark each. The last mark stands for all the others, which are
        // checked together when one of them is first read. A walk copies the leaf whole, so it needs every block
        // checked.
        const bool whole = copy != nullptr && cur->stepped;
        const uint32_t last = BUF_BLOCK_MARKS - 1, first = whole ? 0 : cur->pos < last ? cur->pos : last;
        const uint32_t end = status != CN_OK ? 0 : whole || first == last ? pg_n(leaf) : first + 1;
        for (uint32_t at = first; status == CN_OK && at < end; at++) {
            if (buf_part_checked(frame, at < last ? at : last)) continue;
            status = packed_block(leaf, at, &off, &rows, &len)
                         ? fmt_packed_block_decode((base_cursor){leaf + off, leaf + off + len}, keyspace, rows,
                                                   ref->arity, ref->key_cols, form->has_value, out, nullptr)
                         : CN_ERR_CORRUPT_PAGE;
            if (status == CN_OK && (at < last || at + 1 == end)) buf_part_set(frame, at < last ? at : last);
        }
        if (status == CN_OK && !packed_block(leaf, cur->pos, &off, &rows, &len)) status = CN_ERR_CORRUPT_PAGE;
        if (status == CN_OK) {
            const uint8_t *body = leaf + off;
            if (copy != nullptr) {
                uint8_t *to = copy->bytes[copy->next];
                copy->at = copy->next;
                body = whole ? (uint8_t *)memcpy(to, leaf, FMT_PAGE_SIZE) + off : memcpy(to, body, len);
                cur->page = whole ? to : nullptr;
            }
            status = fmt_packed_block_decode_again((base_cursor){body, body + len}, keyspace, rows, ref->arity,
                                                   ref->key_cols, form->has_value, out, numbers);
        }
        if (status != CN_OK) {
            buf_unfix(cur->pool, frame, BUF_PIN);
            sm_corruption_seen(cur->sm, cur->leaf.page_id);
            return CN_ERR_CORRUPT_PAGE;
        }
        cur->decoded = true;
        if (copy == nullptr)
            cur->held = frame;
        else
            buf_unfix(cur->pool, frame, BUF_PIN);
        return CN_OK;
    }
}

/* Kind 4 is a signature of the summarized column's ids mod 64. Kind 3 is the first 8 bytes of the value column's
 * normalized keys. Kinds 1 and 2 never skip, because the bounds are normalized keys, which bt cannot read as
 * numbers. */
bool bt_skip_child(bt_cursor *cursor, const struct bt_pred *pred)
{
    struct bt_cur *cur = cur_of(cursor);
    if (cur->state != CUR_ON || cur->sum_len == 0) return false;
    struct fmt_summary sum;
    base_cursor src = {cur->summary, cur->summary + cur->sum_len};
    if (!fmt_summary_decode(&src, &sum)) return false;
    const struct fmt_keyspace_info *form = packed_form_of(cur->tree->keyspace);
    if (form == nullptr || pred->column != (sum.kind == 4 ? form->summary_col : cur->tree->ref.key_cols)) return false;
    bool skip = false;
    if (sum.kind == 4 && pred->low.len == 8 && pred->high.len == 8 && memcmp(pred->low.ptr, pred->high.ptr, 8) == 0) {
        uint64_t id = 0;
        for (uint32_t i = 0; i < 8; i++) id = id << 8 | pred->low.ptr[i];
        skip = (sum.sig >> (id % 64) & 1) == 0;
    } else if (sum.kind == 3) {
        uint8_t low[8] = {0}, high[8] = {0}, min[8], max[8];
        for (uint32_t i = 0; i < 8; i++) {
            min[i] = (uint8_t)(sum.min >> (56 - 8 * i));
            max[i] = (uint8_t)(sum.max >> (56 - 8 * i));
        }
        memcpy(low, pred->low.ptr, pred->low.len < 8 ? pred->low.len : 8);
        memcpy(high, pred->high.ptr, pred->high.len < 8 ? pred->high.len : 8);
        // Only whole 8-byte prefixes order like their keys, so a shorter bound never skips.
        skip = (pred->high.len >= 8 && memcmp(high, min, 8) < 0) || (pred->low.len >= 8 && memcmp(low, max, 8) > 0);
    }
    if (skip) cur->resume_bound = true;
    return skip;
}

void bt_cursor_close(bt_cursor *cursor)
{
    struct bt_cur *cur = cur_of(cursor);
    cur_release(cur);
    cur->state = CUR_NONE;
}

uint64_t bt_cursor_leaf(const bt_cursor *cursor)
{
    const struct bt_cur *cur = (const struct bt_cur *)cursor->opaque;
    return cur->state == CUR_ON ? cur->leaf.page_id : 0;
}

cn_status bt_cursor_leaf_span(const bt_cursor *cursor, fmt_pref *leaf, cn_slice *upper, bool *last_in_parent)
{
    const struct bt_cur *cur = (const struct bt_cur *)cursor->opaque;
    if (cur->state != CUR_ON || !cur->forward) return CN_ERR_ARGUMENT;
    *leaf = cur->leaf;
    *upper = cur->has_bound ? (cn_slice){cur->bound, cur->bound_len} : (cn_slice){0};
    *last_in_parent = cur->last_child;
    return CN_OK;
}

static cn_status group_check(struct bt_cur *cur, cn_status status, cn_slice prefix)
{
    if (status != CN_OK) return status;
    if (cur->key_len < prefix.len || memcmp(cur->key, prefix.ptr, prefix.len) != 0) {
        cur->state = CUR_EOF;
        return CN_EOF;
    }
    return CN_OK;
}

cn_status bt_guard_seek(bt_cursor *cursor, buf_pool *pool, struct sm *map, const bt_tree *tree, cn_slice key)
{
    if (key.len > FMT_INNER_KEY_MAX) return CN_ERR_ARGUMENT;
    cur_open(cursor, pool, map, tree, true);
    return cur_seek(cur_of(cursor), key, BT_GE);
}

cn_status bt_group_first(bt_cursor *cursor, buf_pool *pool, struct sm *map, const bt_tree *tree, cn_slice prefix)
{
    return group_check(cur_of(cursor), bt_guard_seek(cursor, pool, map, tree, prefix), prefix);
}

cn_status bt_group_next(bt_cursor *cursor, cn_slice prefix)
{
    struct bt_cur *cur = cur_of(cursor);
    return group_check(cur, cur_step(cur, true), prefix);
}

cn_status bt_group_seek(bt_cursor *cursor, cn_slice prefix, cn_slice after_key)
{
    if (after_key.len > FMT_INNER_KEY_MAX || after_key.len < prefix.len ||
        memcmp(after_key.ptr, prefix.ptr, prefix.len) != 0)
        return CN_ERR_ARGUMENT;
    struct bt_cur *cur = cur_of(cursor);
    cur_release(cur);
    return group_check(cur, cur_seek(cur, after_key, BT_GT), prefix);
}

cn_status bt_miss_wait(bt_cursor *cursor)
{
    struct bt_cur *cur = cur_of(cursor);
    if (cur->miss_clean) {
        cur->miss_clean = false;
        buf_clean_step(cur->pool, BT_CLEAN_BATCH);
        return CN_OK;
    }
    if (cur->miss.page_id == 0) return CN_OK;
    uint64_t gen = sm_release_gen(cur->sm);
    buf_frame *frame = nullptr;
    cn_status status =
        buf_fix(cur->pool, cur->sm->slot, cur->miss, cur->miss_type, cur->tree->tree_id, BUF_PIN, &frame);
    cur->miss = (fmt_pref){0};
    if (status == CN_OK) buf_unfix(cur->pool, frame, BUF_PIN);
    // The retried call re-seeks from the current root. Only a failure that the counter does not explain is reported.
    if (status == CN_ERR_CORRUPT_PAGE && sm_release_gen(cur->sm) != gen) return CN_OK;
    return status;
}
