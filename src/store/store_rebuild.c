#include <string.h>

#include "store_internal.h"
#include "store_rebuild.h"

void (*store_rebuild_test_leaf)(void);

struct count {
    uint64_t id;
    int64_t n;
    uint8_t kind, element;
};

struct replacement {
    struct txn_rebuild base;
    struct count counts[256];
    uint32_t n_counts, done, item;
    struct store_wstate change;
};
static_assert(sizeof(struct replacement) <= MEM_SLAB_BYTES);

struct rewrite {
    struct txn *txn;
    const struct txn_env *env;
    struct run_ctx ctx;
    struct replacement *result;
    const uint8_t *bits;
    uint32_t limit, matched, count;
    uint64_t touched, leaves;
    bool sparse;
    uint64_t graph, prop, owner, build;
    struct sch_wait_desc *wait;
    uint32_t item;
    uint64_t old_set, new_set;
    bool cached, added;
    store_update_fn *apply;
    void *arg;
    mem_slab path, edges[32];
    uint32_t n_edges;
    bt_tree old;
    struct bt_builder builder;
    bt_cursor cursor;
    struct store_iter iter;
    bool merging;
    struct store_key low, high;
    struct fmt_block block;
    struct store_update updates[FMT_BLOCK_ROWS_MAX];
    uint8_t bytes[FMT_PAGE_SIZE];
};
static_assert(sizeof(struct rewrite) <= MEM_SLAB_BYTES);

static bool selected(const struct rewrite *w, uint64_t id)
{
    return id < w->limit && (w->bits[id / 8] & (1u << (id % 8)));
}

static cn_status removed(struct rewrite *w, uint8_t kind, uint64_t id, uint8_t element)
{
    struct replacement *r = w->result;
    for (uint32_t i = r->n_counts; i > 0; i--) {
        struct count *c = &r->counts[i - 1];
        if (c->kind == kind && c->id == id && c->element == element) {
            c->n++;
            return CN_OK;
        }
    }
    if (r->n_counts == sizeof r->counts / sizeof *r->counts) return CN_EOF;
    r->counts[r->n_counts++] = (struct count){id, 1, kind, element};
    return CN_OK;
}

static cn_status filter_block(struct rewrite *w)
{
    struct fmt_block *b = &w->block;
    uint32_t dst = 0;
    for (uint32_t i = 0; i < b->n_rows; i++) {
        uint64_t a = b->columns[0][i], second = b->columns[1][i];
        bool drop;
        switch (b->keyspace) {
        case FMT_KS_NODE:
            drop = selected(w, a);
            if (drop) {
                w->matched++;
                CN_TRY(removed(w, STAT_NODES, 0, 0));
            }
            break;
        case FMT_KS_LABEL:
            drop = selected(w, second);
            if (drop) CN_TRY(removed(w, STAT_NODES, a, 0));
            break;
        case FMT_KS_OUT:
        case FMT_KS_IN:
            drop = selected(w, a) || selected(w, b->columns[2][i]);
            if (drop && b->keyspace == FMT_KS_OUT) {
                uint64_t id = b->columns[3][i];
                if (id / 8 / MEM_SLAB_BYTES >= w->n_edges) return CN_EOF;
                uint8_t *bits = w->edges[id / 8 / MEM_SLAB_BYTES].ptr;
                bits[id / 8 % MEM_SLAB_BYTES] |= (uint8_t)(1u << (id % 8));
                CN_TRY(removed(w, STAT_RELS, second, 0));
                CN_TRY(removed(w, STAT_RELS, 0, 0));
            }
            break;
        case FMT_KS_RTYPE:
        case FMT_KS_EPROP: {
            uint64_t id = b->keyspace == FMT_KS_RTYPE ? b->columns[2][i] : second;
            const uint8_t *bits = id / 8 / MEM_SLAB_BYTES < w->n_edges ? w->edges[id / 8 / MEM_SLAB_BYTES].ptr : nullptr;
            drop = bits && (bits[id / 8 % MEM_SLAB_BYTES] & (1u << (id % 8)));
            if (drop && b->keyspace == FMT_KS_EPROP) CN_TRY(removed(w, STAT_PROP_VALUES, a, 2));
            break;
        }
        case FMT_KS_NPROP:
            drop = selected(w, second);
            if (drop) CN_TRY(removed(w, STAT_PROP_VALUES, a, 1));
            break;
        default: return CN_ERR_INTERNAL;
        }
        if ((drop || w->merging) && b->has_value && b->values[i].tag == FMT_TAG_LOB_REF) return CN_EOF;
        if (drop) continue;
        if (dst != i) {
            for (uint32_t col = 0; col < b->arity; col++) b->columns[col][dst] = b->columns[col][i];
            if (b->has_value) b->values[dst] = b->values[i];
        }
        dst++;
    }
    b->n_rows = dst;
    return CN_OK;
}

static cn_status update_block(struct rewrite *w)
{
    struct fmt_block *b = &w->block;
    uint32_t n = 0;
    uint8_t at[FMT_BLOCK_ROWS_MAX];
    for (uint32_t i = 0; i < b->n_rows; i++) {
        if (b->columns[0][i] != w->prop || !selected(w, b->columns[1][i])) continue;
        const struct fmt_value_ref *v = &b->values[i];
        if (v->tag != FMT_TAG_INTEGER && v->tag != FMT_TAG_FLOAT) return CN_EOF;
        if (v->body.len && v->body.len != 8) return CN_ERR_CORRUPT_PAGE;
        w->updates[n].node = b->columns[1][i];
        w->updates[n].value.tag = v->tag;
        memcpy(w->updates[n].value.u.raw, v->body.len ? v->body.ptr : (const uint8_t *)&v->scalar, 8);
        at[n++] = (uint8_t)i;
    }
    if (n) CN_TRY(w->apply(w->arg, w->updates, n));
    for (uint32_t i = 0; i < n; i++) {
        val_ref *value = &w->updates[i].value;
        if (value->tag != FMT_TAG_INTEGER && value->tag != FMT_TAG_FLOAT) return CN_EOF;
        b->values[at[i]] = (struct fmt_value_ref){.tag = value->tag, .body = {value->u.raw, 8}};
    }
    w->matched += n;
    return CN_OK;
}

/* Only nodes that gained or lost a value need a different property set. */
static cn_status update_sets(struct rewrite *w)
{
    struct store_stmt *stmt = *txn_stmt_state(w->txn);
    for (uint32_t i = 0; i < w->block.n_rows; i++) {
        uint64_t id = w->block.columns[0][i];
        if (!selected(w, id)) continue;
        uint8_t mask = (uint8_t)(1u << (id % 8));
        bool add = ((uint8_t *)w->edges[0].ptr)[id / 8] & mask;
        if (!add && !(((uint8_t *)w->edges[1].ptr)[id / 8] & mask)) continue;
        uint64_t *set = &w->block.columns[2][i];
        if (!w->cached || w->old_set != *set || w->added != add) {
            stmt->pending_props = *set;
            stmt->pending_add = add;
            cn_status status = store_change_set(w->txn, &stmt->pending_set, w->wait, *set, w->prop, add, &w->new_set);
            stmt->set_wait = status == CN_WAIT;
            CN_TRY(status);
            w->old_set = *set;
            w->added = add;
            w->cached = true;
        }
        *set = w->new_set;
    }
    return CN_OK;
}

static cn_status packed_rows(struct rewrite *w)
{
    struct fmt_block *b = &w->block;
    CN_TRY(w->item ? update_sets(w) : w->apply ? update_block(w) : filter_block(w));
    if (!b->n_rows) return CN_OK;
    if (b->keyspace == FMT_KS_NPROP) {
        for (uint32_t i = 0; i < b->n_rows; i++) {
            struct fmt_value_ref *v = &b->values[i];
            if (w->merging && v->tag == FMT_TAG_LOB_REF) return CN_EOF;
            if (!v->body.len && (v->tag == FMT_TAG_FLOAT || v->tag == FMT_TAG_INTEGER))
                v->body = (cn_slice){(const uint8_t *)&v->scalar, 8};
        }
    }
    return bt_build_packed(&w->builder, b, b->keyspace == FMT_KS_NPROP ? store_bounds : nullptr, w->env,
                           b->keyspace == FMT_KS_NPROP);
}

static cn_status secondary_row(void *ctx, const struct fmt_leaf_cell *cell)
{
    struct rewrite *w = ctx;
    cn_slice key = cell->key;
    if (cell->value_is_lob || key.len < 8) return CN_ERR_CORRUPT_PAGE;
    base_cursor src = {key.ptr + key.len - 8, key.ptr + key.len};
    uint64_t id;
    if (!base_rd_u64be(&src, &id)) return CN_ERR_CORRUPT_PAGE;
    return selected(w, id) ? CN_OK : bt_build_add(&w->builder, key, cell->value, false);
}

static cn_status retire(struct rewrite *w, fmt_pref page)
{
    struct txn_rebuild *r = &w->result->base;
    if (r->n_runs) {
        struct txn_old_run *run = &r->runs[r->n_runs - 1];
        if (run->first.page_id + run->count == page.page_id && run->first.write_gen == page.write_gen &&
            run->count < FMT_SM_LEAF_PAGES) {
            run->count++;
            return CN_OK;
        }
    }
    if (r->n_runs == sizeof r->runs / sizeof *r->runs) return CN_EOF;
    r->runs[r->n_runs++] = (struct txn_old_run){page, 1};
    return CN_OK;
}

/* Separators may be shortened. Zero extension gives the first possible id at the fence. */
static uint64_t fence_id(cn_slice key, size_t offset)
{
    uint64_t id = 0;
    for (size_t i = offset; i < offset + 8; i++) id = (id << 8) | (i < key.len ? key.ptr[i] : 0);
    return id;
}

static bool in_column(const struct rewrite *w, cn_slice lower, cn_slice upper)
{
    if (!w->apply || w->item) return true;
    if (fence_id(lower, 0) > w->prop) return false;
    if (!upper.len) return true;
    uint64_t end = fence_id(upper, 0);
    return end > w->prop || (end == w->prop && upper.len > 8);
}

static cn_status coverage(void *ctx, uint32_t level, struct fmt_inner_cell cell, cn_slice upper)
{
    struct rewrite *w = ctx;
    if (level || !in_column(w, cell.key, upper)) return CN_OK;
    if (w->apply) {
        if (!w->leaves) {
            store_key_ids(&w->low, FMT_KS_NPROP, &w->graph, 1);
            store_key_bytes(&w->low, cell.key);
        }
        w->high.len = 0;
        if (upper.len) {
            store_key_ids(&w->high, FMT_KS_NPROP, &w->graph, 1);
            store_key_bytes(&w->high, upper);
        }
    }
    w->leaves++;
    size_t off = w->apply ? 8 : 0;
    uint64_t first = off && fence_id(cell.key, 0) != w->prop ? 0 : fence_id(cell.key, off);
    uint64_t end = w->limit;
    if (upper.len && (!off || fence_id(upper, 0) == w->prop)) {
        uint64_t id = fence_id(upper, off);
        if (id < end) end = id + (upper.len > off + 8);
    }
    for (uint64_t id = first; id < end;) {
        if (selected(w, id)) {
            w->touched++;
            break;
        }
        id += w->bits[id / 8] ? 1 : 8 - id % 8;
    }
    return CN_OK;
}

static cn_status merged_rows(struct rewrite *w, uint64_t leaf)
{
    // Let the directory walk prefetch the next leaves as the merge reaches them.
    while (!leaf || store_iter_base_leaf(&w->iter) == leaf) {
        if (w->ctx.cancel && atomic_load(w->ctx.cancel)) return CN_ERR_CANCELLED;
        if (w->old.keyspace == FMT_KS_KEY) {
            const struct store_rows *rows;
            cn_status status = store_iter_next_rows(&w->iter, &rows);
            if (status == CN_EOF) return CN_OK;
            CN_TRY(status);
            for (uint32_t i = 0; i < rows->n; i++) {
                const struct store_row *row = &rows->row[i];
                const uint32_t prefix = store_base_prefix(FMT_KS_KEY);
                if (row->key.len < prefix) return CN_ERR_CORRUPT_PAGE;
                struct fmt_leaf_cell cell = {.key = {row->key.ptr + prefix, row->key.len - prefix},
                                             .value = row->value, .value_is_lob = row->value_is_lob};
                CN_TRY(secondary_row(w, &cell));
            }
        } else {
            cn_status status = store_iter_next_block(&w->iter, &w->block);
            if (status == CN_EOF) return CN_OK;
            CN_TRY(status);
            CN_TRY(packed_rows(w));
        }
        if (store_rebuild_test_leaf && w->builder.run_used) store_rebuild_test_leaf();
    }
    return CN_OK;
}

static cn_status visit(void *ctx, uint32_t level, struct fmt_inner_cell cell, cn_slice upper)
{
    struct rewrite *w = ctx;
    if (level) return retire(w, cell.child);
    if (w->ctx.cancel && atomic_load(w->ctx.cancel)) return CN_ERR_CANCELLED;
    if (!in_column(w, cell.key, upper)) return bt_build_child(&w->builder, cell);
    if (w->sparse) {
        uint64_t touched = w->touched;
        CN_TRY(coverage(w, level, cell, upper));
        if (w->touched == touched) return bt_build_child(&w->builder, cell);
    }
    CN_TRY(retire(w, cell.child));
    if (w->merging) {
        bool last = !upper.len || !in_column(w, upper, (cn_slice){0});
        return merged_rows(w, last ? 0 : cell.child.page_id);
    }
    if (w->old.keyspace == FMT_KS_KEY)
        return bt_walk_keys(&w->old, w->env->sm, cell.child, w->bytes, secondary_row, w);
    struct fmt_tree_ref ref = w->old.ref;
    ref.height = 1;
    ref.root = cell.child;
    bt_tree leaf;
    bt_tree_init(&leaf, &ref, w->old.tree_id, w->old.keyspace);
    cn_status status = bt_seek(&w->cursor, w->ctx.pool, w->env->sm, &leaf, (cn_slice){nullptr, 0}, BT_GE);
    while (status == CN_OK) {
        status = bt_block_copy(&w->cursor, &w->block, &(struct bt_copies){.bytes = {w->bytes, w->bytes}}, nullptr);
        if (status == CN_OK) status = packed_rows(w);
        if (status != CN_OK) {
            bt_cursor_close(&w->cursor);
            return status;
        }
        if (store_rebuild_test_leaf && w->builder.run_used) store_rebuild_test_leaf();
        status = bt_next(&w->cursor);
    }
    bt_cursor_close(&w->cursor);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status lookup(struct rewrite *w, uint16_t tag, uint64_t index, bool *found)
{
    return store_base_lookup(w->txn, &w->env->meta->tree, &w->cursor, tag, w->graph, index, &w->old, found);
}

static cn_status has_delta(struct rewrite *w, uint16_t tag, uint64_t index, bool *dirty)
{
    struct store_key key;
    store_key_ids(&key, tag, (uint64_t[]){w->graph, index}, tag == FMT_KS_KEY ? 2 : 1);
    if (w->apply && !w->item) store_key_u64(&key, w->prop);
    sch_gate_shared(w->env->gate);
    const bt_tree *delta = txn_view(w->txn)->delta;
    sch_gate_release(w->env->gate);
    cn_status status = bt_seek(&w->cursor, w->ctx.pool, w->env->sm, delta, store_key_slice(&key), BT_GE);
    *dirty = false;
    if (status == CN_OK) {
        cn_slice at, value;
        bool lob;
        status = bt_entry(&w->cursor, &at, &value, &lob);
        if (status == CN_OK) *dirty = at.len >= key.len && !memcmp(at.ptr, key.b, key.len);
    }
    bt_cursor_close(&w->cursor);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status rewrite_tree(struct rewrite *w, uint16_t tag, uint64_t index)
{
    bool found;
    CN_TRY(lookup(w, tag, index, &found));
    CN_TRY(has_delta(w, tag, index, &w->merging));
    if (!found && !w->merging) return CN_OK;
    if (!found) {
        struct store_key dir;
        store_key_treedir(&dir, tag, w->graph, index);
        const struct fmt_keyspace_info *info = fmt_keyspace(tag);
        struct fmt_tree_ref empty = {.leaf_kind = info->leaf_kind, .arity = info->arity, .key_cols = info->key_cols};
        bt_tree_init(&w->old, &empty, base_crc32c(0, dir.b, dir.len), tag);
    }
    struct txn_rebuild *r = &w->result->base;
    if (r->n_trees == sizeof r->trees / sizeof *r->trees) return CN_EOF;
    const struct fmt_tree_ref *ref = &w->old.ref;
    CN_TRY(bt_build_begin(&w->builder, &w->ctx, w->env->meta, w->env->sm, w->owner, tag, ref->leaf_kind,
                          ref->arity, ref->key_cols, w->old.tree_id, false));
    w->builder.build = w->build;
    cn_status status = CN_OK;
    if (w->merging) {
        r->folded = true;
        status = store_iter_open(&w->iter, w->txn, &w->ctx, tag, w->graph, index, store_key_slice(&w->low),
                                 store_key_slice(&w->high), nullptr);
        if (status == CN_OK) store_iter_retire(&w->iter, r);
    }
    if (status == CN_OK) status = found ? bt_walk(&w->old, w->env->sm, w->path, !w->apply, visit, w) : merged_rows(w, 0);
    if (w->merging) store_iter_close(&w->iter);
    bt_tree tree;
    if (status == CN_OK) status = bt_build_end(&w->builder, &tree);
    if (status == CN_OK && store_rebuild_test_leaf) store_rebuild_test_leaf();
    if (status != CN_OK) {
        bt_build_abort(&w->builder);
        return status;
    }
    uint32_t i = r->n_trees++;
    r->trees[i].graph = w->graph;
    r->trees[i].index = index;
    r->trees[i].tag = tag;
    r->trees[i].ref = bt_tree_ref(&tree);
    return CN_OK;
}

static cn_status indexes(struct rewrite *w)
{
    struct store_cat_cursor cur;
    struct cat_entry entry;
    store_constraints_open(w->txn, w->graph, &cur);
    cn_status status;
    while ((status = store_constraints_next(w->txn, &cur, &entry)) == CN_OK) {
        if (w->apply) {
            uint64_t props[CAT_PROPS_MAX];
            uint8_t n;
            CN_TRY(store_cat_props(&entry, props, &n));
            for (uint32_t j = 0; j < n; j++) if (props[j] == w->prop) return CN_EOF;
            continue;
        }
        uint64_t index;
        if (entry.kind == CAT_CONSTRAINT) {
            struct cat_constraint def;
            CN_TRY(store_cat_constraint_decode(&entry, &def));
            if (def.element != CAT_ELEM_NODE || (def.kind != CAT_CONSTRAINT_UNIQUE &&
                def.kind != CAT_CONSTRAINT_NODE_KEY)) return CN_EOF;
            index = def.key_index;
        } else if (entry.kind == CAT_INDEX) {
            struct cat_index def;
            CN_TRY(store_cat_index_decode(&entry, &def));
            if (def.element != CAT_ELEM_NODE || def.index_kind != CAT_INDEX_VALUE) return CN_EOF;
            index = def.key_index;
        } else return CN_EOF;
        // Truncated tuples maintain a separate counter.
        int64_t cut;
        CN_TRY(store_stat_read(w->txn, w->graph, STAT_INDEX_KEYS, (uint64_t[]){index, 0, 0}, &cut));
        if (cut) return CN_EOF;
        CN_TRY(rewrite_tree(w, FMT_KS_KEY, index));
    }
    return status == CN_EOF ? CN_OK : status;
}

enum : uint32_t { DELETE_PARTS = 4 };

static cn_status delete_part(struct rewrite *w, uint32_t part)
{
    switch (part) {
    case 0:
        CN_TRY(indexes(w));
        CN_TRY(rewrite_tree(w, FMT_KS_NODE, 0));
        return rewrite_tree(w, FMT_KS_LABEL, 0);
    case 1:
        // Only this worker writes and consumes the removed-edge bitmap.
        CN_TRY(rewrite_tree(w, FMT_KS_OUT, 0));
        CN_TRY(rewrite_tree(w, FMT_KS_RTYPE, 0));
        return rewrite_tree(w, FMT_KS_EPROP, 0);
    case 2: return rewrite_tree(w, FMT_KS_IN, 0);
    default: return rewrite_tree(w, FMT_KS_NPROP, 0);
    }
}

struct workers {
    struct rewrite *part[DELETE_PARTS];
    cn_status status[DELETE_PARTS];
};

static void delete_worker(void *arg, uint32_t i)
{
    struct workers *team = arg;
    team->status[i] = delete_part(team->part[i], i);
}

static cn_status combine(struct replacement *dst, const struct replacement *src)
{
    struct txn_rebuild *a = &dst->base;
    const struct txn_rebuild *b = &src->base;
    if (a->n_lobs + b->n_lobs > sizeof a->lobs / sizeof *a->lobs ||
        a->n_runs + b->n_runs > sizeof a->runs / sizeof *a->runs ||
        a->n_trees + b->n_trees > sizeof a->trees / sizeof *a->trees ||
        dst->n_counts + src->n_counts > sizeof dst->counts / sizeof *dst->counts) return CN_EOF;
    memcpy(a->runs + a->n_runs, b->runs, b->n_runs * sizeof *b->runs);
    memcpy(a->lobs + a->n_lobs, b->lobs, b->n_lobs * sizeof *b->lobs);
    a->n_lobs += b->n_lobs;
    memcpy(a->trees + a->n_trees, b->trees, b->n_trees * sizeof *b->trees);
    memcpy(dst->counts + dst->n_counts, src->counts, src->n_counts * sizeof *src->counts);
    a->folded |= b->folded;
    a->n_runs += b->n_runs;
    a->n_trees += b->n_trees;
    dst->n_counts += src->n_counts;
    return CN_OK;
}

static cn_status delete_trees(struct rewrite *w)
{
    const struct run_ctx *ctx = &w->ctx;
    const uint32_t extra = 6 * (DELETE_PARTS - 1);
    if (!mem_grant_grow(ctx->runtime, ctx->account, extra)) {
        for (uint32_t i = 0; i < DELETE_PARTS; i++) CN_TRY(delete_part(w, i));
        return CN_OK;
    }
    mem_slab pages[3 * (DELETE_PARTS - 1)];
    uint32_t n = 0;
    cn_status status = CN_OK;
    while (status == CN_OK && n < 3 * (DELETE_PARTS - 1)) {
        status = mem_slab_get(ctx->runtime, ctx->account, &pages[n]);
        if (status == CN_OK) n++;
    }
    if (status == CN_OK) {
        struct workers team = {.part = {w}};
        for (uint32_t i = 1; i < DELETE_PARTS; i++) {
            mem_slab *p = pages + 3 * (i - 1);
            struct rewrite *other = team.part[i] = p[0].ptr;
            *other = *w;
            other->result = p[1].ptr;
            memset(other->result, 0, sizeof *other->result);
            other->path = p[2];
        }
        sch_parallel(w->env->sch, DELETE_PARTS, delete_worker, &team);
        status = team.status[0];
        for (uint32_t i = 1; status == CN_OK && i < DELETE_PARTS; i++) {
            status = team.status[i];
            if (status == CN_OK) status = combine(w->result, team.part[i]->result);
        }
    }
    while (n) mem_slab_put(ctx->runtime, ctx->account, pages[--n]);
    (void)mem_grant_shrink(ctx->runtime, ctx->account, extra);
    return status;
}

static cn_status retire_page(void *ctx, uint32_t, struct fmt_inner_cell cell, cn_slice)
{
    return retire(ctx, cell.child);
}

static cn_status assign_rows(struct rewrite *w, struct store_tree_build *builder)
{
    struct store_key key;
    uint32_t id = 0;
    int64_t removed_count = 0;
    for (;;) {
        if (w->ctx.cancel && atomic_load(w->ctx.cancel)) return CN_ERR_CANCELLED;
        const struct store_rows *rows;
        cn_status status = store_iter_next_rows(&w->iter, &rows);
        if (status != CN_EOF) CN_TRY(status);
        uint32_t n = status == CN_OK ? rows->n : 1;
        for (uint32_t i = 0; i < n; i++) {
            const struct store_row *old = status == CN_OK ? &rows->row[i] : nullptr;
            bool replaced = false;
            while (id < w->limit) {
                if (!selected(w, id)) {
                    id++;
                    continue;
                }
                store_key_ids(&key, FMT_KS_NPROP, (uint64_t[]){w->graph, w->prop, id}, 3);
                int cmp = old ? store_key_cmp(store_key_slice(&key), old->key) : -1;
                if (cmp > 0) break;
                struct store_update row = {.node = id};
                CN_TRY(w->apply(w->arg, &row, 1));
                bool present = row.value.tag != FMT_TAG_NULL && row.value.tag != FMT_TAG_UNBOUND;
                if (present) CN_TRY(store_build_value(w->txn, builder, w->wait, store_key_slice(&key), &row.value));
                replaced = cmp == 0;
                if (replaced != present) {
                    uint8_t *bits = w->edges[present ? 0 : 1].ptr;
                    bits[id / 8] |= (uint8_t)(1u << (id % 8));
                    removed_count += present ? -1 : 1;
                }
                id++;
                if (replaced) break;
            }
            if (old && !replaced) {
                cn_slice value = old->value;
                lob_loc loc;
                if (old->value_is_lob) {
                    CN_TRY(store_row_lob(w->txn, value, &loc));
                    value = (cn_slice){(const uint8_t *)&loc, sizeof loc};
                }
                CN_TRY(store_tree_build_add(builder, w->wait, old->key, value, old->value_is_lob));
            }
        }
        if (status == CN_EOF) break;
    }
    if (removed_count)
        w->result->counts[w->result->n_counts++] = (struct count){w->prop, removed_count, STAT_PROP_VALUES, 1};
    return CN_OK;
}

static cn_status assignment(struct rewrite *w)
{
    CN_TRY(indexes(w));
    bool found, dirty;
    CN_TRY(lookup(w, FMT_KS_NPROP, 0, &found));
    CN_TRY(has_delta(w, FMT_KS_NPROP, 0, &dirty));
    if (found) CN_TRY(bt_walk(&w->old, w->env->sm, w->path, true, retire_page, w));
    struct store_tree_build builder;
    CN_TRY(store_build_begin(w->txn, &w->ctx, FMT_KS_NPROP, w->graph, 0, w->owner, w->build, &builder));
    cn_status status = store_iter_open(&w->iter, w->txn, &w->ctx, FMT_KS_NPROP, w->graph, 0,
                                       (cn_slice){0}, (cn_slice){0}, nullptr);
    if (status == CN_OK) {
        store_iter_retire(&w->iter, &w->result->base);
        status = assign_rows(w, &builder);
    }
    store_iter_close(&w->iter);
    struct store_tree_ref out;
    if (status == CN_OK) status = store_tree_build_end(&builder, w->wait, &out);
    if (status != CN_OK) {
        struct sch_wait_desc cleanup = {0};
        (void)store_tree_build_abort(&builder, &cleanup);
        return status;
    }
    if (store_rebuild_test_leaf) store_rebuild_test_leaf();
    struct txn_rebuild *r = &w->result->base;
    r->folded = dirty;
    r->n_trees = 1;
    r->trees[0].tag = FMT_KS_NPROP;
    r->trees[0].graph = w->graph;
    r->trees[0].ref = out.ref;
    return rewrite_tree(w, FMT_KS_NODE, 0);
}

/* A sparse terminal DETACH can rule out incoming property lookups with one pass over EPROP.
 * The statement has no registered indexes. Collisions still do the exact OUT lookup. */
static cn_status edge_filter(struct rewrite *w)
{
    struct store_stmt *stmt = *txn_stmt_state(w->txn);
    struct store_shape props;
    CN_TRY(store_tree_shape(w->txn, FMT_KS_EPROP, w->graph, 0, &props));
    if (!props.entries || props.entries > STORE_EDGE_BYTES * 8) return CN_EOF;
    uint8_t *bits = (void *)stmt->entries;
    memset(bits, 0, STORE_EDGE_BYTES);
    CN_TRY(store_iter_open(&w->iter, w->txn, &w->ctx, FMT_KS_EPROP, w->graph, 0,
                           (cn_slice){0}, (cn_slice){0}, nullptr));
    cn_status status;
    while ((status = store_iter_next_block(&w->iter, &w->block)) == CN_OK) {
        for (uint32_t i = 0; i < w->block.n_rows; i++) {
            uint64_t id = w->block.columns[1][i];
            bits[id / 8 % STORE_EDGE_BYTES] |= (uint8_t)(1u << (id % 8));
        }
        if (w->ctx.cancel && atomic_load(w->ctx.cancel)) {
            status = CN_ERR_CANCELLED;
            break;
        }
    }
    store_iter_close(&w->iter);
    stmt->edge_filter = status == CN_EOF;
    return status;
}

static cn_status rebuild_all(struct rewrite *w)
{
    // Count candidate leaves from inner fences only. For DETACH use the source runs of OUT.
    bool anchor;
    CN_TRY(lookup(w, w->apply ? FMT_KS_NPROP : FMT_KS_OUT, 0, &anchor));
    if (!anchor && !w->apply) CN_TRY(lookup(w, FMT_KS_NODE, 0, &anchor));
    if (!anchor) return CN_EOF;
    CN_TRY(bt_walk(&w->old, w->env->sm, w->path, false, coverage, w));
    if (!w->touched) return CN_EOF;
    if (w->apply && w->touched * 5 < w->leaves) {
        bool dirty;
        CN_TRY(has_delta(w, FMT_KS_NPROP, 0, &dirty));
        if (dirty || w->count < w->touched * 64) return CN_EOF;
        w->sparse = true;
    }
    if (!w->apply && w->touched * 4 < w->leaves * 3) return CN_EOF;
    if (!w->apply) {
        bool found;
        CN_TRY(has_delta(w, FMT_KS_PMETA, 0, &found));
        if (found) return CN_EOF;
        CN_TRY(lookup(w, FMT_KS_PMETA, 0, &found));
        if (found) return CN_EOF;
        CN_TRY(has_delta(w, FMT_KS_USERID, 0, &found));
        if (found) return CN_EOF;
        CN_TRY(lookup(w, FMT_KS_USERID, 0, &found));
        if (found) return CN_EOF;
        CN_TRY(delete_trees(w));
    } else {
        CN_TRY(indexes(w));
        CN_TRY(rewrite_tree(w, FMT_KS_NPROP, 0));
    }
    // A missing operand stays absent under the arithmetic transform.
    return w->apply || w->matched == w->count ? CN_OK : CN_EOF;
}

static void drop_claim(void *store, uint32_t slot)
{
    store_claim_drop(((struct store *)store)->claims, slot);
}

static cn_status counts_install(struct txn *txn, struct sch_wait_desc *wait, struct replacement *r)
{
    for (; r->done < r->n_counts; r->done++) {
        struct count *c = &r->counts[r->done];
        struct store_key key;
        store_key_ids(&key, FMT_KS_STATDELTA, &r->base.trees[0].graph, 1);
        store_key_u8(&key, c->kind);
        store_key_u64(&key, c->id);
        store_key_u64(&key, c->element);
        store_key_u64(&key, 0);
        CN_TRY(store_add(txn, &r->change, wait, store_key_slice(&key), -(int64_t)c->n));
        r->change = (struct store_wstate){0};
    }
    return CN_OK;
}

cn_status store_rebuild(struct txn *txn, struct sch_wait_desc *wait, uint64_t graph, uint64_t prop,
                        const uint8_t *bits, uint32_t limit, uint32_t count, store_update_fn *apply, void *arg,
                        uint32_t item)
{
    struct txn_rebuild *prev = txn_rebuild_get(txn);
    if (prev && prev->stmt == txn_stmt(txn) && ((struct replacement *)prev)->item == item)
        return counts_install(txn, wait, (void *)prev);
    // A following SET or DETACH replaces the staged property root as well as its original.
    if (prev && (prev->trees[0].tag != FMT_KS_NPROP || prev->trees[0].graph != graph ||
                 (prev->n_trees != 1 && (prev->n_trees != 2 || prev->trees[1].tag != FMT_KS_NODE)) ||
                 (apply && !item && prev->prop != prop)))
        return CN_EOF;
    const struct txn_env *env = txn_env(txn);
    struct store *store = env->store;
    struct store_stmt *stmt = *txn_stmt_state(txn);
    if (!stmt || stmt->n || (apply && (prop == FMT_PROP_USERID || prop == UINT64_MAX))) return CN_EOF;
    if (stmt->set_wait) {
        uint64_t ignored;
        CN_TRY(store_change_set(txn, &stmt->pending_set, wait, stmt->pending_props, prop, stmt->pending_add, &ignored));
        stmt->set_wait = false;
    }
    uint64_t owner, trees;
    txn_tree_fn *fn;
    void *ctx;
    txn_publish_get(txn, &owner, &trees, &fn, &ctx);
    if ((!prev && owner) || trees) return CN_EOF;
    struct store_shape nodes;
    CN_TRY(store_tree_shape(txn, FMT_KS_NODE, graph, 0, &nodes));
    // Scattered keys can cover most fences with very few edits.
    if (!nodes.entries || count < 256) return CN_EOF;
    bool sparse_delete = count * 1000ull < nodes.entries * 15u;
    if (apply && sparse_delete) return CN_EOF;
    // The highest id survives deletions. The remaining entry count can be much smaller.
    uint64_t next = 0;
    if (!apply && !sparse_delete) CN_TRY(env->seq_take(env->ckpt, FMT_SEQ_REL_ID, graph, 0, wait, &next));
    uint64_t slabs = (next + 8 * MEM_SLAB_BYTES - 1) / (8 * MEM_SLAB_BYTES);
    if (item) {
        if (count * 10ull < nodes.entries || limit > 8 * MEM_SLAB_BYTES) return CN_EOF;
        slabs = 2;
    }
    if (slabs > 32) return CN_EOF;
    uint32_t grant = (item ? 9u : 6u) + (uint32_t)slabs;
    mem_account account;
    if (buf_account_open(env->pool, grant, grant, &account) != CN_OK) return CN_EOF;
    mem_slab pages[35];
    uint32_t n = 0;
    cn_status status = CN_OK;
    while (n < 3 + slabs && status == CN_OK) {
        status = mem_slab_get(store->runtime, account, &pages[n]);
        if (status == CN_OK) memset(pages[n++].ptr, 0, MEM_SLAB_BYTES);
    }
    uint32_t slot = prev ? prev->claim : 0;
    bool held = status == CN_OK && (prev || store_claim_take(store->claims, store->n_claims, 0, graph, 0, &slot));
    if (held && txn_rebuild_fence(txn, false) != CN_OK) {
        if (!prev) drop_claim(store, slot);
        held = false;
    }
    if (!held) status = CN_EOF;
    if (held) {
        struct rewrite *w = pages[1].ptr;
        w->txn = txn;
        w->env = env;
        w->owner = prev ? owner : txn_counter_next(store->mgr, FMT_SEQ_STAGING_OWNER);
        w->ctx = *stmt->ctx;
        w->ctx.account = account;
        w->graph = graph;
        w->prop = prop;
        w->apply = apply;
        w->arg = arg;
        w->bits = bits;
        w->limit = limit;
        w->count = count;
        w->result = pages[0].ptr;
        w->result->base.prop = apply && !item ? prop : 0;
        w->item = w->result->item = item;
        w->wait = wait;
        w->build = txn_counter_next(store->mgr, FMT_SEQ_STAGING_OWNER);
        w->path = pages[2];
        w->n_edges = n - 3;
        memcpy(w->edges, pages + 3, w->n_edges * sizeof *pages);
        if (prev) {
            w->result->base.n_runs = prev->n_runs;
            w->result->base.n_lobs = prev->n_lobs;
            memcpy(w->result->base.lobs, prev->lobs, prev->n_lobs * sizeof *prev->lobs);
            memcpy(w->result->base.runs, prev->runs, prev->n_runs * sizeof *prev->runs);
        }
        status = sparse_delete ? edge_filter(w) : item ? assignment(w) : rebuild_all(w);
        if (status == CN_OK && w->result->base.n_lobs > sizeof w->result->base.lobs / sizeof *w->result->base.lobs)
            status = CN_EOF;
        if (status == CN_OK) {
            struct txn_rebuild *r = &w->result->base;
            r->stmt = txn_stmt(txn);
            r->folded |= r->n_lobs != 0;
            r->release = drop_claim;
            r->claim = slot;
            r->account = account;
            if (prev) {
                mem_account old = prev->account;
                mem_slab_put(store->runtime, old, (mem_slab){prev});
                mem_account_close(store->runtime, old);
            } else status = txn_publish_set(txn, w->owner, 0, nullptr, nullptr);
            if (status == CN_OK) txn_rebuild_set(txn, r);
        }
        if (status != CN_OK) {
            if (!prev) {
                drop_claim(store, slot);
                txn_rebuild_cancel(txn);
            }
            struct sch_wait_desc cleanup = {0};
            for (bool done = sparse_delete; !done;) {
                if (bt_meta_reclaim_build_step(env->meta, env->sm, w->path.ptr, w->owner, w->build,
                                               BT_STEP_ROWS, &cleanup, &done) != CN_OK)
                    break;
            }
            if (status == CN_WAIT && !stmt->set_wait) status = CN_EOF;
        }
    }
    while (n > (status == CN_OK ? 1u : 0u)) mem_slab_put(store->runtime, account, pages[--n]);
    if (status != CN_OK) {
        mem_account_close(store->runtime, account);
        return status;
    }
    (void)mem_grant_shrink(store->runtime, account, grant - (((struct replacement *)pages[0].ptr)->base.folded ? 5u : 1u));
    return counts_install(txn, wait, pages[0].ptr);
}
