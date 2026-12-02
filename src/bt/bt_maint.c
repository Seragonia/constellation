/* Freeing a dead tree from its left: a plan read before the edit, then one edit that unlinks and frees it. */
#include "bt_internal.h"

enum : uint32_t {
    BLOCK_AT = MEM_SLAB_BYTES - ((uint32_t)sizeof(struct fmt_block) + 7) / 8 * 8,
    LOBS_MAX = BLOCK_AT / (uint32_t)sizeof(struct fmt_lob),
    PATH_MAX = 36,
};

static struct fmt_lob *plan_lobs(const struct bt_free_plan *plan)
{
    return (struct fmt_lob *)plan->slab.ptr;
}

void bt_free_plan_drop(struct bt_free_plan *plan)
{
    if (plan->slab.ptr != nullptr) mem_slab_put(plan->ctx->runtime, plan->ctx->account, plan->slab);
    plan->slab.ptr = nullptr;
}

static cn_status plan_fix(struct sm *map, const bt_tree *tree, fmt_pref pref, uint32_t level, buf_frame **out)
{
    uint8_t type = page_type_at(tree, level);
    cn_status status = buf_fix(map->pool, map->slot, pref, type, tree->tree_id, BUF_SHARED, out);
    if (status == CN_OK && !page_valid(buf_data(*out), type, tree->tree_id, level)) {
        buf_unfix(map->pool, *out, BUF_SHARED);
        *out = nullptr;
        status = CN_ERR_CORRUPT_PAGE;
    }
    if (status == CN_ERR_CORRUPT_PAGE) sm_corruption_seen(map, pref.page_id);
    return status;
}

/* The large values of one leaf appended to the plan; false when they do not all fit. */
static cn_status leaf_lobs(struct sm *map, const bt_tree *tree, const uint8_t *leaf, struct bt_free_plan *plan,
                           bool *fit)
{
    uint32_t n = plan->n_lobs;
    struct fmt_lob *lobs = plan_lobs(plan);
    bool valid = true;
    *fit = true;
    if (tree->ref.leaf_kind != FMT_PAGE_LEAF_PACKED) {
        for (uint32_t i = 0; valid && i < pg_n(leaf); i++) {
            struct fmt_leaf_cell cell;
            valid = leaf_cell(leaf, i, &cell);
            if (!valid || !cell.value_is_lob) continue;
            if (n == LOBS_MAX) {
                *fit = false;
                return CN_OK;
            }
            base_cursor cur = {cell.value.ptr + cell.value.len - LOB_BYTES, cell.value.ptr + cell.value.len};
            valid = cell.value.len >= LOB_BYTES && fmt_lob_decode(&cur, &lobs[n++]);
        }
    } else {
        const struct packed_form *form = packed_form_of(tree->keyspace);
        struct fmt_block *block = (struct fmt_block *)((uint8_t *)plan->slab.ptr + BLOCK_AT);
        for (uint32_t i = 0; valid && form != nullptr && form->has_value && i < pg_n(leaf); i++) {
            uint32_t off = 0, rows = 0, len = 0;
            valid = packed_block(leaf, i, &off, &rows, &len) &&
                    fmt_packed_block_decode((base_cursor){leaf + off, leaf + off + len}, tree->keyspace, rows,
                                            tree->ref.arity, tree->ref.key_cols, true, block, nullptr) == CN_OK;
            for (uint32_t row = 0; valid && row < rows; row++) {
                if (block->values[row].tag != FMT_TAG_LOB_REF) continue;
                if (n == LOBS_MAX) {
                    *fit = false;
                    return CN_OK;
                }
                base_cursor cur = {block->values[row].body.ptr,
                                   block->values[row].body.ptr + block->values[row].body.len};
                valid = fmt_lob_decode(&cur, &lobs[n++]);
            }
        }
    }
    if (!valid) {
        sm_corruption_seen(map, pg_pref(leaf).page_id);
        return CN_ERR_CORRUPT_PAGE;
    }
    plan->n_lobs = n;
    return CN_OK;
}

static cn_status plan_leaf(struct sm *map, const bt_tree *tree, fmt_pref pref, struct bt_free_plan *plan, bool *fit)
{
    buf_frame *frame = nullptr;
    CN_TRY(plan_fix(map, tree, pref, 0, &frame));
    cn_status status = leaf_lobs(map, tree, buf_data(frame), plan, fit);
    buf_unfix(map->pool, frame, BUF_SHARED);
    if (status == CN_OK && *fit) plan->pages[plan->n_pages++] = pref;
    return status;
}

/* The leftmost path; under its level-1 page, children from the left, and the pages that taking all of them empties. */
static cn_status plan_read(struct sm *map, const bt_tree *tree, uint32_t max_pages, struct bt_free_plan *out)
{
    fmt_pref root;
    uint32_t height = 0;
    tree_root(tree, &root, &height);
    if (root.page_id == 0) {
        out->whole = true;
        return CN_OK;
    }
    bool fit = true;
    if (height == 1) {
        CN_TRY(plan_leaf(map, tree, root, out, &fit));
        out->whole = true;
        return CN_OK;
    }
    if (height > PATH_MAX) return CN_ERR_CORRUPT_PAGE;
    fmt_pref path[PATH_MAX];
    uint32_t counts[PATH_MAX];
    path[height - 1] = root;
    // Children of the level-1 page, copied before its latch goes.
    fmt_pref children[BT_PLAN_PAGES];
    uint32_t n_children = 0;
    for (uint32_t level = height - 1; level >= 1; level--) {
        buf_frame *frame = nullptr;
        CN_TRY(plan_fix(map, tree, path[level], level, &frame));
        const uint8_t *page = buf_data(frame);
        counts[level] = pg_n(page);
        uint32_t take = level == 1 ? (counts[level] < max_pages ? counts[level] : max_pages) : 1;
        bool valid = true;
        for (uint32_t i = 0; valid && i < take; i++) {
            struct fmt_inner_cell cell;
            valid = inner_cell(page, i, &cell);
            if (level == 1) children[n_children++] = cell.child;
            if (i == 0) path[level - 1] = cell.child;
        }
        buf_unfix(map->pool, frame, BUF_SHARED);
        if (!valid) {
            sm_corruption_seen(map, path[level].page_id);
            return CN_ERR_CORRUPT_PAGE;
        }
    }
    for (uint32_t i = 0; i < n_children && fit; i++) CN_TRY(plan_leaf(map, tree, children[i], out, &fit));
    // Taking every child empties the level-1 page and each ancestor whose only child it was: all of them, or one child
    // stays.
    if (out->n_pages == counts[1]) {
        uint32_t top = 2;
        while (top < height && counts[top] == 1) top++;
        if (out->n_pages + top - 1 <= max_pages) {
            for (uint32_t level = 1; level < top; level++) out->pages[out->n_pages++] = path[level];
            out->n_parents_freed = top - 1;
            out->whole = top == height;
        } else {
            out->n_pages--;
        }
    }
    if (!out->whole) out->parent = path[1 + out->n_parents_freed];
    return out->n_pages == 0 && !out->whole ? CN_ERR_ARGUMENT : CN_OK;
}

cn_status bt_free_tree_plan(const struct run_ctx *ctx, const bt_tree *tree, struct sm *map, uint32_t max_pages,
                            struct bt_free_plan *out)
{
    memset(out, 0, sizeof *out);
    out->ctx = ctx;
    max_pages = max_pages < BT_PLAN_PAGES ? max_pages : BT_PLAN_PAGES;
    if (max_pages < 2) return CN_ERR_ARGUMENT;
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &out->slab));
    cn_status status = plan_read(map, tree, max_pages, out);
    if (status != CN_OK) bt_free_plan_drop(out);
    return status;
}

cn_status bt_free_tree_step(buf_pool *pool, struct sm *map, struct bt_meta *meta, struct sm_edit *edit, bt_tree *tree,
                            const struct bt_free_plan *plan, bool *done)
{
    *done = false;
    if (plan->whole) {
        sch_latch_excl(&tree->root_latch, OS_RANK_TREE_LATCH);
        tree->ref.root = (fmt_pref){0};
        tree->ref.height = 0;
        sch_latch_release_excl(&tree->root_latch, OS_RANK_TREE_LATCH);
        atomic_store_explicit(&tree->n_pages, 0, memory_order_relaxed);
        atomic_store_explicit(&tree->n_entries, 0, memory_order_relaxed);
    } else {
        CN_TRY(write_trim_left(pool, map, edit, tree, plan));
        atomic_fetch_sub_explicit(&tree->n_pages, plan->n_pages, memory_order_relaxed);
    }
    // One free at a time: a flush makes room whenever the buffer could not take the next one.
    for (uint32_t i = 0; i < plan->n_pages + plan->n_lobs; i++) {
        if (sm_pending_count(edit) + 1 >= SM_PENDING_MAX) CN_TRY(bt_meta_flush_frees(meta, map, edit));
        if (i < plan->n_pages) {
            sm_free(edit, plan->pages[i].page_id, 1, plan->pages[i].write_gen);
        } else {
            sm_free_lob(edit, &plan_lobs(plan)[i - plan->n_pages]);
        }
    }
    *done = plan->whole;
    return CN_OK;
}
