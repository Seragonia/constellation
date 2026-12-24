#include <string.h>

#include "mem.h"
#include "sch.h"
#include "store_internal.h"

/* Iterator state. With a packed base, the slab starts with the decoded block, then the rows and their bytes. */
struct iter {
    struct store_merge m;
    bt_tree base;
    const bt_tree *meta; /* the view's meta at open: the live tree while it was current */
    struct txn *txn;
    mem_runtime *runtime;
    mem_slab slab;
    struct store_block *block;
    struct store_rows *rows;
    uint8_t *bytes;
    uint32_t cap;
    mem_account account;
    uint64_t graph, index;
    uint16_t tag;
    uint8_t low_len;
    bool open, packed, dict, eof, pending, pending_lob;
    bool records; /* what it reads decides an answer of a serializable transaction */
    uint8_t low[TXN_RANGE_KEY];
    cn_slice pending_key, pending_value;
    uint64_t pending_leaf;
    uint64_t block_rows; /* rows next_block took whole from base blocks */
};
static_assert(sizeof(struct iter) <= STORE_ITER_BYTES);
static_assert(sizeof(struct store_block) + sizeof(struct store_rows) + FMT_KEY_MAX + STORE_DVAL_MAX +
                  2 * FMT_PAGE_SIZE <=
              MEM_SLAB_BYTES);

uint64_t store_fixed_bytes(uint32_t claim_slots, uint32_t cat_entries)
{
    const uint64_t segments = (cat_entries + STORE_CAT_SEGMENT - 1) / STORE_CAT_SEGMENT;
    const uint64_t head = sizeof(struct store) + (uint64_t)claim_slots * sizeof(struct store_claim) + segments * 8 +
                          sizeof(struct store_intern) + 64;
    // Each segment fills a slab of its own; the head shares the first one.
    return (segments + (head + MEM_CHUNK_ALLOC_MAX - 1) / MEM_CHUNK_ALLOC_MAX) * MEM_SLAB_BYTES;
}

cn_status store_open(mem_runtime *runtime, struct txn_mgr *mgr, const uint8_t hash_key[FMT_KEY_HASH_BYTES],
                     uint32_t claim_slots, uint32_t cat_entries, struct store **out)
{
    if (claim_slots == 0 || cat_entries == 0 || (cat_entries & (cat_entries - 1)) != 0 ||
        (uint64_t)claim_slots * sizeof(struct store_claim) > MEM_CHUNK_ALLOC_MAX)
        return CN_ERR_ARGUMENT;
    mem_chunk chunk;
    CN_TRY(mem_chunk_init(runtime, MEM_ACC_FIXED, &chunk));
    const uint32_t segments = (cat_entries + STORE_CAT_SEGMENT - 1) / STORE_CAT_SEGMENT;
    struct store *store = nullptr;
    void *claims = nullptr, *table = nullptr;
    cn_status status = mem_chunk_alloc(&chunk, sizeof *store, 8, (void **)&store);
    if (status == CN_OK)
        status = mem_chunk_alloc(&chunk, claim_slots * (uint32_t)sizeof(struct store_claim), 8, &claims);
    if (status == CN_OK) status = mem_chunk_alloc(&chunk, segments * (uint32_t)sizeof(void *), 8, &table);
    struct store_cat_slot **segs = (struct store_cat_slot **)table;
    for (uint32_t i = 0; status == CN_OK && i < segments; i++) {
        const uint32_t n = i + 1 < segments ? STORE_CAT_SEGMENT : cat_entries - i * STORE_CAT_SEGMENT;
        status = mem_chunk_alloc(&chunk, n * (uint32_t)sizeof(struct store_cat_slot), 8, (void **)&segs[i]);
        if (status == CN_OK) memset(segs[i], 0, n * sizeof(struct store_cat_slot));
    }
    if (status != CN_OK) {
        mem_chunk_deinit(&chunk);
        return status;
    }
    memset(claims, 0, claim_slots * sizeof(struct store_claim));
    *store = (struct store){.runtime = runtime,
                            .mgr = mgr,
                            .chunk = chunk,
                            .claims = claims,
                            .n_claims = claim_slots,
                            .cat = {segs, cat_entries}};
    memcpy(store->hash_key, hash_key, FMT_KEY_HASH_BYTES);
    status = store_intern_open(store);
    if (status != CN_OK) {
        chunk = store->chunk;
        mem_chunk_deinit(&chunk);
        return status;
    }
    *out = store;
    return CN_OK;
}

void store_close(struct store *store)
{
    store_intern_close(store);
    mem_chunk chunk = store->chunk;
    mem_chunk_deinit(&chunk);
}

/* The base tree of (tag, graph, index) from KS_TREEDIR in meta; *found is false when it has none. */
cn_status store_base_lookup(struct txn *txn, const bt_tree *meta, bt_cursor *cur, uint16_t tag, uint64_t graph,
                            uint64_t index, bt_tree *out, bool *found)
{
    const struct txn_env *env = txn_env(txn);
    struct store_key kbuf;
    store_key_treedir(&kbuf, tag, graph, index);
    const struct txn_rebuild *build = txn_rebuild_get(txn);
    for (uint32_t i = 0; build && txn_stmt(txn) >= build->stmt && i < build->n_trees; i++) {
        if (build->trees[i].tag != tag || build->trees[i].graph != graph || build->trees[i].index != index) continue;
        bt_tree_init(out, &build->trees[i].ref, base_crc32c(0, kbuf.b, kbuf.len), tag);
        *found = out->ref.root.page_id != 0;
        return CN_OK;
    }
    // A freeze can happen between choosing the live directory and seeking in it. A reader then has a private directory
    // for the rest of its snapshot. Retry against that copy.
    *found = false;
    cn_status status = bt_seek(cur, env->pool, env->sm, meta, store_key_slice(&kbuf), BT_GE);
    if (!txn_id(txn)) {
        sch_gate_shared(env->gate);
        const bt_tree *pinned = txn_view(txn)->meta;
        sch_gate_release(env->gate);
        if (pinned != meta) {
            bt_cursor_close(cur);
            status = bt_seek(cur, env->pool, env->sm, pinned, store_key_slice(&kbuf), BT_GE);
        }
    }
    if (status == CN_OK) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(cur, &key, &val, &lob);
        if (status == CN_OK && store_key_cmp(key, store_key_slice(&kbuf)) == 0) {
            struct fmt_tree_ref ref;
            base_cursor cursor = {val.ptr, val.ptr + val.len};
            if (lob || !fmt_tree_ref_decode(&cursor, &ref) || cursor.p != cursor.end) {
                status = CN_ERR_CORRUPT_PAGE;
            } else {
                bt_tree_init(out, &ref, base_crc32c(0, kbuf.b, kbuf.len), tag);
                *found = ref.root.page_id != 0;
            }
        }
    }
    bt_cursor_close(cur);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status vis_d(void *ctx, uint64_t writer, uint32_t stmt, bool *visible, uint64_t *csn)
{
    struct iter *iter = ctx;
    const struct txn_rebuild *r = txn_rebuild_get(iter->txn);
    if (r && r->folded && txn_stmt(iter->txn) >= r->stmt && (writer != txn_id(iter->txn) || stmt < r->stmt)) {
        for (uint32_t i = 0; i < r->n_trees; i++) {
            if (r->trees[i].tag != iter->tag || r->trees[i].graph != iter->graph || r->trees[i].index != iter->index)
                continue;
            if (r->prop) {
                base_cursor key = {iter->m.d_key + iter->m.prefix_len, iter->m.d_key + iter->m.d_len};
                uint64_t prop;
                if (!base_rd_u64be(&key, &prop)) return CN_ERR_CORRUPT_PAGE;
                if (prop != r->prop) break;
            }
            *visible = false;
            *csn = 0;
            return CN_OK;
        }
    }
    if (!iter->dict) return txn_version_visible(iter->txn, writer, stmt, false, visible, csn);
    // Dictionary rule 3: any committed version is visible, whatever the snapshot, and an interning sees its own.
    if (writer != 0 && writer == txn_id(iter->txn)) {
        *visible = true;
        *csn = 0;
        return CN_OK;
    }
    struct txn_status tstat;
    CN_TRY(txn_status_get(iter->txn, writer, false, &tstat));
    *visible = tstat.state == TXN_COMMITTED;
    *csn = *visible ? tstat.csn : 0;
    return CN_OK;
}

/* Opens the merged stream. An empty low starts at the base prefix. block is needed for a packed keyspace. */
static cn_status iter_rebase(void *ctx, const bt_tree **base)
{
    struct iter *iter = ctx;
    // The live trees may have folded versions that are above a pinned snapshot.
    const struct txn_env *env = txn_env(iter->txn);
    sch_gate_shared(env->gate);
    const struct view *view = txn_view(iter->txn);
    if (view->frozen) {
        iter->m.delta_tree = view->delta;
        iter->meta = view->meta;
        iter->m.fold_gen = nullptr;
        iter->m.rebase = nullptr;
    }
    sch_gate_release(env->gate);
    bool found = false;
    CN_TRY(store_base_lookup(iter->txn, iter->meta, &iter->m.base, iter->tag, iter->graph, iter->index, &iter->base,
                             &found));
    *base = found ? &iter->base : nullptr;
    return CN_OK;
}

static void iter_low(struct iter *iter, cn_slice low)
{
    iter->low_len = (uint8_t)(low.len < TXN_RANGE_KEY ? low.len : TXN_RANGE_KEY);
    memcpy(iter->low, low.ptr, iter->low_len);
}

/* Records what the stream told since its low end: that nothing more comes, or the keys up to the last it gave. */
static void iter_record(struct iter *iter)
{
    const struct store_merge *m = &iter->m;
    if (!iter->records) return;
    const cn_slice low = {iter->low, iter->low_len};
    if (m->d_eof && m->b_eof) {
        const bool bound = m->hi_len != 0;
        txn_read_range(iter->txn, low, bound ? (cn_slice){m->hi, m->hi_len} : (cn_slice){m->b_key, m->prefix_len},
                       !bound);
    } else if (m->emitted) {
        txn_read_range(iter->txn, low, (cn_slice){m->last, m->last_len}, true);
    }
}

static cn_status iter_range(struct iter *iter, cn_slice low, cn_slice high)
{
    iter_record(iter);
    iter_low(iter, low);
    return store_merge_range(&iter->m, low, high);
}

static void iter_close(struct iter *iter)
{
    if (!iter->open) return;
    iter_record(iter);
    store_merge_close(&iter->m);
}

static cn_status iter_start(struct iter *iter, struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index,
                            cn_slice low, cn_slice high, struct store_block *block, const struct bt_pred *pred)
{
    const struct fmt_keyspace_info *info = fmt_keyspace(tag);
    if (info == nullptr || info->ks_class == FMT_KS_CLASS_M) return CN_ERR_ARGUMENT;
    struct store_key prefix;
    store_key_prefix(&prefix, tag, graph, index);
    if (low.len == 0) low = store_key_slice(&prefix);
    if (low.len < prefix.len || memcmp(low.ptr, prefix.b, prefix.len) != 0) return CN_ERR_ARGUMENT;
    iter->txn = txn;
    iter->tag = tag;
    iter->graph = graph;
    iter->index = index;
    iter->dict = info->ks_class == FMT_KS_CLASS_DICT;
    iter->packed = info->leaf_kind == FMT_PAGE_LEAF_PACKED;
    // Histograms choose a plan, never an answer. Whoever looks a dictionary up says what a miss means.
    iter->records = txn_records(txn) && !iter->dict && tag != FMT_KS_HIST;
    if (iter->records) iter_low(iter, low);
    bool found = false;
    const struct txn_env *env = txn_env(txn);
    // No freeze runs under the gate: a transaction without a view of its own gets the current one, live trees and all,
    // never a frozen slot to which it holds no reference.
    sch_gate_shared(env->gate);
    const struct view *view = txn_view(txn);
    const bool frozen = view->frozen;
    const bt_tree *delta = view->delta;
    iter->meta = view->meta;
    sch_gate_release(env->gate);
    // On the current view, a base read before fold_gen could be one that a drain has since replaced and trimmed.
    if (frozen) CN_TRY(store_base_lookup(txn, iter->meta, &iter->m.base, tag, graph, index, &iter->base, &found));
    CN_TRY(store_merge_open(&iter->m, env->pool, env->sm, delta, found ? &iter->base : nullptr, block, low, high,
                            info->merge_sum, pred, vis_d, iter, frozen ? nullptr : env->fold_gen,
                            frozen ? nullptr : iter_rebase, iter));
    iter->open = true;
    return CN_OK;
}

cn_status store_iter_open(struct store_iter *iter, struct txn *txn, const struct run_ctx *ctx, uint16_t keyspace,
                          uint64_t graph, uint64_t index, cn_slice low, cn_slice high, const struct bt_pred *pred)
{
    struct iter *state = (struct iter *)iter->opaque;
    memset(state, 0, sizeof *state);
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &state->slab));
    state->runtime = ctx->runtime;
    state->account = ctx->account;
    uint8_t *ptr = state->slab.ptr;
    const struct fmt_keyspace_info *info = fmt_keyspace(keyspace);
    if (info != nullptr && info->leaf_kind == FMT_PAGE_LEAF_PACKED) {
        state->block = (struct store_block *)ptr;
        ptr += sizeof(struct store_block);
    }
    state->rows = (struct store_rows *)ptr;
    ptr += sizeof(struct store_rows);
    state->bytes = ptr;
    state->cap = (uint32_t)((uint8_t *)state->slab.ptr + MEM_SLAB_BYTES - ptr);
    // The last pages hold copies: the parent of the leaves of a walk, and a second leaf where values borrow from the
    // first.
    if (state->block) state->cap -= FMT_PAGE_SIZE * (info->has_value ? 2 : 1);
    cn_status status = iter_start(state, txn, keyspace, graph, index, low, high, state->block, pred);
    if (state->block) state->m.copies.parent = state->bytes + state->cap;
    if (state->block && info->has_value) state->m.copies.bytes[1] = state->bytes + state->cap + FMT_PAGE_SIZE;
    if (state->dict) txn_read_all(txn);
    if (status != CN_OK) store_iter_close(iter);
    return status;
}

cn_status store_iter_node_end(struct store_iter *iter, cn_slice prefix, uint64_t *last)
{
    struct store_merge *m = &((struct iter *)iter->opaque)->m;
    const bool label = m->tag == FMT_KS_LABEL;
    struct store_key high = {0};
    store_key_bytes(&high, prefix);
    store_key_u64(&high, UINT64_MAX);
    if (!m->b_eof) {
        bt_cursor_close(&m->base);
        cn_slice end = {high.b + m->prefix_len, high.len - m->prefix_len};
        cn_status status = bt_seek(&m->base, m->pool, m->sm, m->base_tree, end, BT_LE);
        if (status == CN_OK) {
            CN_TRY(bt_block(&m->base, m->block));
            for (uint32_t i = m->block->n_rows; i-- > 0;) {
                if (label && m->block->columns[0][i] != base_be64(end.ptr)) continue;
                uint64_t id = m->block->columns[label][i];
                if (id > *last) *last = id;
                break;
            }
        } else if (status != CN_EOF)
            return status;
    }
    if (m->d_eof) return CN_OK;
    store_key_suffix(&high, 0, 0);
    bt_cursor_close(&m->delta);
    cn_status status = bt_seek(&m->delta, m->pool, m->sm, m->delta_tree, store_key_slice(&high), BT_LE);
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    cn_slice key, val;
    bool lob;
    CN_TRY(bt_entry(&m->delta, &key, &val, &lob));
    if (key.len == high.len && !memcmp(key.ptr, prefix.ptr, prefix.len)) {
        uint64_t id = base_be64(key.ptr + prefix.len);
        if (id > *last) *last = id;
    }
    return CN_OK;
}

cn_status store_iter_range(struct store_iter *iter, cn_slice low, cn_slice high)
{
    struct iter *state = (struct iter *)iter->opaque;
    if (!state->open) return CN_ERR_ARGUMENT;
    state->eof = state->pending = false;
    return iter_range(state, low, high);
}

/* The next visible row, kept when the caller could not take it until the following call. */
static cn_status iter_row(struct iter *iter, cn_slice *key, cn_slice *value, bool *lob, uint64_t *leaf)
{
    if (iter->pending) {
        iter->pending = false;
        *key = iter->pending_key;
        *value = iter->pending_value;
        *lob = iter->pending_lob;
        *leaf = iter->pending_leaf;
        return CN_OK;
    }
    if (iter->eof) return CN_EOF;
    cn_status status = store_merge_next(&iter->m, key, value, lob);
    if (status == CN_EOF) iter->eof = true;
    *leaf = iter->m.out_leaf;
    return status;
}

static void iter_keep(struct iter *iter, cn_slice key, cn_slice value, bool lob, uint64_t leaf)
{
    iter->pending_leaf = leaf;
    iter->pending = true;
    iter->pending_key = key;
    iter->pending_value = value;
    iter->pending_lob = lob;
}

cn_status store_iter_next_rows(struct store_iter *iter, const struct store_rows **out)
{
    struct iter *state = (struct iter *)iter->opaque;
    struct store_rows *rows = state->rows;
    rows->n = 0;
    uint32_t used = 0;
    cn_status status = CN_OK;
    while (rows->n < STORE_ROWS_MAX) {
        cn_slice key, value;
        bool lob = false;
        uint64_t leaf = 0;
        status = iter_row(state, &key, &value, &lob, &leaf);
        if (status != CN_OK) break;
        if (key.len + value.len > state->cap - used) {
            iter_keep(state, key, value, lob, leaf);
            break;
        }
        struct store_row *row = &rows->row[rows->n++];
        memcpy(state->bytes + used, key.ptr, key.len);
        row->key = (cn_slice){state->bytes + used, key.len};
        used += (uint32_t)key.len;
        memcpy(state->bytes + used, value.ptr, value.len);
        row->value = (cn_slice){state->bytes + used, value.len};
        used += (uint32_t)value.len;
        row->value_is_lob = lob;
        row->leaf = leaf;
    }
    // The rows read are given; the next call asks again for the page refused.
    if (status == CN_ERR_NO_FRAME && rows->n != 0) status = CN_OK;
    if (status != CN_OK && status != CN_EOF) return status;
    *out = rows;
    return rows->n == 0 ? CN_EOF : CN_OK;
}

/* A run of base rows that no delta row interrupts goes to out column by column, without the per-row merge. */
static cn_status block_take(struct iter *state, struct fmt_block *out, uint32_t first, uint32_t n,
                            struct fmt_numbers *numbers)
{
    const struct fmt_block *blk = state->m.block;
    if (out->has_value) {
        const struct fmt_numbers *v = &state->block->numbers;
        if (!v->tag) {
            memcpy(out->values, blk->values + first, n * sizeof *out->values);
        } else if (numbers) {
            *numbers = *v;
            numbers->first = first;
        } else {
            for (uint32_t i = 0; i < n; i++) out->values[i] = fmt_value_at(v, first + i);
        }
        // Keep the borrowed bodies of this block alive while the merge reads its lookahead.
        state->m.copies.next = state->m.copies.at ^ 1;
    }
    // An open-ended scan can span properties, so its leading columns are not implicit.
    for (uint32_t col = numbers && state->m.hi_len ? out->arity - 1 : 0; col < out->arity; col++)
        memcpy(out->columns[col], &blk->columns[col][first], (size_t)n * sizeof blk->columns[col][0]);
    out->n_rows = n;
    state->block_rows += n;
    return store_merge_block_skip(&state->m);
}

cn_status store_iter_next_column(struct store_iter *iter, struct fmt_block *out, struct fmt_numbers *numbers)
{
    if (numbers) numbers->tag = 0;
    struct iter *state = (struct iter *)iter->opaque;
    if (!state->packed) return CN_ERR_ARGUMENT;
    const struct fmt_keyspace_info *info = fmt_keyspace(state->tag);
    const uint32_t prefix = store_base_prefix(state->tag);
    out->n_rows = 0;
    out->keyspace = state->tag;
    out->arity = info->arity;
    out->key_cols = info->key_cols;
    out->has_value = info->has_value;
    if (!state->pending && !state->eof) {
        uint32_t first = 0, n = 0;
        CN_TRY(store_merge_block_rest(&state->m, &first, &n));
        if (n != 0) return block_take(state, out, first, n, numbers);
    }
    uint32_t used = 0;
    cn_status status = CN_OK;
    while (out->n_rows < FMT_BLOCK_ROWS_MAX) {
        cn_slice key, value;
        bool lob = false;
        uint64_t leaf = 0;
        status = iter_row(state, &key, &value, &lob, &leaf);
        if (status != CN_OK) break;
        const uint32_t extra = (uint32_t)(info->arity - info->key_cols) * 8;
        // Where a keyspace has no value at all, the delta keeps a null, as the log does, and the base keeps nothing.
        if (!info->has_value && extra == 0 && value.len == 1 && value.ptr[0] == FMT_TAG_NULL) value.len = 0;
        if (value.len < extra + (info->has_value ? 1u : 0u) || (!info->has_value && value.len != extra))
            return CN_ERR_CORRUPT_PAGE;
        if (value.len > state->cap - used) {
            iter_keep(state, key, value, lob, leaf);
            break;
        }
        const uint32_t rows = out->n_rows;
        uint32_t pos = prefix;
        for (uint32_t col = 0; col < info->key_cols; col++) {
            const uint32_t width = store_col_bytes(state->tag, col);
            if (key.len < pos + width) return CN_ERR_CORRUPT_PAGE;
            out->columns[col][rows] = width == 8 ? base_be64(key.ptr + pos) : key.ptr[pos];
            pos += width;
        }
        for (uint32_t col = info->key_cols; col < info->arity; col++)
            out->columns[col][rows] = base_le64(value.ptr + (size_t)(col - info->key_cols) * 8);
        if (info->has_value) {
            // Values move to the slab, because the next row reuses the merge's buffer.
            memcpy(state->bytes + used, value.ptr + extra, value.len - extra);
            const uint8_t *val = state->bytes + used;
            used += (uint32_t)(value.len - extra);
            struct fmt_value_ref *ref = &out->values[rows];
            *ref = lob ? (struct fmt_value_ref){.body = {val, value.len - extra}, .tag = FMT_TAG_LOB_REF}
                       : (struct fmt_value_ref){.body = {val + 1, value.len - extra - 1}, .tag = val[0]};
        }
        out->n_rows++;
    }
    if (status == CN_ERR_NO_FRAME && out->n_rows != 0) status = CN_OK;
    if (status != CN_OK && status != CN_EOF) return status;
    return out->n_rows == 0 ? CN_EOF : CN_OK;
}

uint64_t store_iter_block_rows(const struct store_iter *iter)
{
    return ((const struct iter *)iter->opaque)->block_rows;
}

uint64_t store_iter_base_leaf(const struct store_iter *iter)
{
    const struct store_merge *merge = &((const struct iter *)iter->opaque)->m;
    return merge->b_has ? bt_cursor_leaf(&merge->base) : 0;
}

void store_iter_retire(struct store_iter *iter, struct txn_rebuild *replacement)
{
    ((struct iter *)iter->opaque)->m.retire = replacement;
}

void store_iter_close(struct store_iter *iter)
{
    struct iter *state = (struct iter *)iter->opaque;
    iter_close(state);
    if (state->slab.ptr != nullptr) mem_slab_put(state->runtime, state->account, state->slab);
    memset(state, 0, sizeof *state);
}

/* A point read in the decode scratch slab of the worker: the visible value of key, copied to val (STORE_DVAL_MAX). */
struct point {
    struct iter it;
    struct store_block block;
};
static_assert(sizeof(struct point) <= MEM_SLAB_BYTES - STORE_WORK_BYTES);

static cn_status first_row(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, cn_slice low, cn_slice high,
                           struct store_key *key, uint8_t *val, uint32_t *len, bool *lob, bool *found, bool estimate)
{
    CN_ASSERT(sch_on_worker());
    struct point *point = sch_worker_scratch(txn_env(txn)->sch, 1).ptr;
    memset(&point->it, 0, sizeof point->it);
    cn_status status = iter_start(&point->it, txn, tag, graph, index, low, high, &point->block, nullptr);
    cn_slice ekey, value;
    *found = false;
    if (estimate) point->it.records = false;
    if (status == CN_OK) status = store_merge_next(&point->it.m, &ekey, &value, lob);
    if (status == CN_OK) {
        if (key != nullptr) {
            memcpy(key->b, ekey.ptr, ekey.len);
            key->len = (uint16_t)ekey.len;
        }
        memcpy(val, value.ptr, value.len);
        *len = (uint32_t)value.len;
        *found = true;
    }
    iter_close(&point->it);
    return status == CN_EOF ? CN_OK : status;
}

cn_status store_first_row(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, cn_slice low, cn_slice high,
                          struct store_key *key, uint8_t *val, uint32_t *len, bool *lob, bool *found)
{
    return first_row(txn, tag, graph, index, low, high, key, val, len, lob, found, false);
}

/* Checks a sorted update in two walks. A gap seeks directly to the next requested node. */
cn_status store_update_existing(struct txn *txn, uint64_t graph, uint64_t prop, struct store_update *rows, uint32_t n,
                                bool read)
{
    struct point *point = sch_worker_scratch(txn_env(txn)->sch, 1).ptr;
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint16_t tag = pass ? FMT_KS_NPROP : FMT_KS_NODE;
        struct store_key key, high;
        store_key_ids(&key, tag, (const uint64_t[]){graph, prop}, 1 + pass);
        high = key;
        store_key_u64(&high, rows[n - 1].node);
        store_key_u8(&high, 0);
        memset(&point->it, 0, sizeof point->it);
        cn_status status = CN_OK;
        for (uint32_t i = 0; i < n && status == CN_OK; i++) {
            store_key_u64(&key, rows[i].node);
            if (!i)
                status = iter_start(&point->it, txn, tag, graph, 0, store_key_slice(&key), store_key_slice(&high),
                                    &point->block, nullptr);
            else if (rows[i].node != rows[i - 1].node + 1)
                status = iter_range(&point->it, store_key_slice(&key), store_key_slice(&high));
            cn_slice at, value;
            bool lob;
            if (status == CN_OK) status = store_merge_next(&point->it.m, &at, &value, &lob);
            if (status != CN_OK) break;
            if (at.len != key.len || memcmp(at.ptr, key.b, key.len) || (pass && lob)) {
                status = CN_EOF;
                break;
            }
            base_cursor cur = {value.ptr, value.ptr + value.len};
            struct fmt_node_row node;
            val_ref old;
            if (lob || !(pass ? val_decode(&cur, &old) : fmt_node_row_decode(&cur, &node)) || cur.p != cur.end)
                status = CN_ERR_CORRUPT_PAGE;
            else if (pass && read) {
                if (old.tag != FMT_TAG_INTEGER && old.tag != FMT_TAG_FLOAT)
                    status = CN_EOF;
                else
                    rows[i].value = old;
            }
            key.len -= 8;
        }
        iter_close(&point->it);
        CN_TRY(status);
    }
    return CN_OK;
}

/* The next run of one type in one direction. after holds the last edge and direction across turns. */
cn_status store_incidents(struct txn *txn, uint64_t graph, uint64_t node, uint64_t *after, struct store_incidents *out)
{
    struct point *point = sch_worker_scratch(txn_env(txn)->sch, 1).ptr;
    out->n = out->phase = 0;
    for (uint16_t tag = FMT_KS_OUT; tag <= FMT_KS_IN; tag++) {
        if (tag < after[4]) continue;
        bool reverse = tag == FMT_KS_IN;
        struct store_key low, high;
        store_key_ids(&low, tag, (const uint64_t[]){graph, node}, 2);
        if (tag == after[4] && after[3]) {
            store_key_u64(&low, after[1]);
            store_key_u64(&low, after[reverse ? 0 : 2]);
            store_key_u64(&low, after[3]);
            store_key_u8(&low, 0);
        }
        store_key_ids(&high, tag, (const uint64_t[]){graph, node + 1}, 2);
        const cn_slice end = node == UINT64_MAX ? (cn_slice){nullptr, 0} : store_key_slice(&high);
        memset(&point->it, 0, sizeof point->it);
        cn_status status =
            iter_start(&point->it, txn, tag, graph, 0, store_key_slice(&low), end, &point->block, nullptr);
        while (status == CN_OK && out->n < STORE_INCIDENT_ROWS) {
            cn_slice key, value;
            bool lob;
            status = store_merge_next(&point->it.m, &key, &value, &lob);
            if (status != CN_OK) break;
            if (key.len != 42) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            uint64_t *rel = out->rel[out->n];
            for (uint32_t i = 0; i < 4; i++)
                rel[reverse && (i == 0 || i == 2) ? 2 - i : i] = base_be64(key.ptr + 10 + 8 * i);
            if (out->n && rel[1] != out->rel[0][1]) break;
            if (!reverse) {
                uint64_t props;
                base_cursor cur = {value.ptr, value.ptr + value.len};
                if (lob || !base_rd_u64le(&cur, &props) || cur.p != cur.end) {
                    status = CN_ERR_CORRUPT_PAGE;
                    break;
                }
                if (props) {
                    if (!out->n) out->n = 1;
                    break;
                }
            }
            out->n++;
        }
        iter_close(&point->it);
        if (status != CN_EOF) CN_TRY(status);
        if (out->n) {
            out->exhausted = status == CN_EOF;
            after[4] = tag;
            break;
        }
    }
    return CN_OK;
}

cn_status store_row_lob(const struct txn *txn, cn_slice value, lob_loc *out)
{
    struct fmt_lob lob;
    base_cursor cur = {value.ptr, value.ptr + value.len};
    if (!fmt_lob_decode(&cur, &lob) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    const struct txn_env *env = txn_env(txn);
    *out = lob_loc_of(env->pool, env->sm, &lob);
    return CN_OK;
}

cn_status store_point_read(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, cn_slice key, uint8_t *val,
                           uint32_t *len, bool *lob, bool *found)
{
    uint8_t high[FMT_KEY_MAX + 1];
    memcpy(high, key.ptr, key.len);
    high[key.len] = 0;
    return store_first_row(txn, tag, graph, index, key, (cn_slice){high, key.len + 1}, nullptr, val, len, lob, found);
}

static cn_status stat_read(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value,
                           bool estimate)
{
    struct store_key key;
    store_key_tag(&key, FMT_KS_STATDELTA);
    store_key_u64(&key, graph);
    store_key_u8(&key, stat);
    for (uint32_t i = 0; i < 3; i++) store_key_u64(&key, subject[i]);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    struct store_key high = key;
    store_key_u8(&high, 0);
    CN_TRY(first_row(txn, FMT_KS_STATDELTA, graph, 0, store_key_slice(&key), store_key_slice(&high), nullptr, val, &len,
                     &lob, &found, estimate));
    *value = 0;
    if (!found) return CN_OK;
    if (lob || len != 9 || val[0] != FMT_TAG_INTEGER) return CN_ERR_CORRUPT_PAGE;
    *value = (int64_t)base_le64(val + 1);
    return CN_OK;
}

cn_status store_stat_read(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value)
{
    return stat_read(txn, graph, stat, subject, value, false);
}

cn_status store_stat_estimate(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value)
{
    return stat_read(txn, graph, stat, subject, value, true);
}

/* A KS_CATALOG value of (kind, id) as a cat_entry of catalog version version. */
cn_status store_cat_value(uint8_t kind, uint64_t id, uint64_t version, const uint8_t *val, uint32_t len,
                          struct cat_entry *out)
{
    // A descriptor is a bytes value: state u8, then the body.
    val_ref value;
    base_cursor cur = {val, val + len};
    if (!val_decode(&cur, &value) || value.tag != FMT_TAG_BYTES || value.u.s.len < 1 ||
        value.u.s.len > 1 + sizeof out->body)
        return CN_ERR_CORRUPT_PAGE;
    *out = (struct cat_entry){.catalog_version = version,
                              .id = id,
                              .kind = kind,
                              .state = value.u.s.ptr[0],
                              .len = (uint16_t)(value.u.s.len - 1)};
    memcpy(out->body, value.u.s.ptr + 1, value.u.s.len - 1);
    return CN_OK;
}

void store_constraints_open(struct txn *, uint64_t graph, struct store_cat_cursor *cur)
{
    *cur = (struct store_cat_cursor){.graph = graph, .kind = CAT_CONSTRAINT};
}

cn_status store_constraints_next(struct txn *txn, struct store_cat_cursor *cur, struct cat_entry *out)
{
    // Every descriptor of the database is listed under its kind, so those of a graph are found by the graph in their
    // body.
    while (!cur->done) {
        struct store_key low, high, key;
        store_key_kind(&low, FMT_KS_CATALOG, cur->kind, cur->next_id);
        store_key_tag(&high, FMT_KS_CATALOG);
        store_key_u8(&high, (uint8_t)(cur->kind + 1));
        uint8_t val[STORE_DVAL_MAX];
        uint32_t len = 0;
        bool lob = false, found = false;
        CN_TRY(store_first_row(txn, FMT_KS_CATALOG, 0, 0, store_key_slice(&low), store_key_slice(&high), &key, val,
                               &len, &lob, &found));
        if (!found) {
            cur->next_id = 0;
            if (cur->kind == CAT_VEC_INDEX)
                cur->done = true;
            else
                cur->kind++;
            continue;
        }
        if (key.len != 11 || lob) return CN_ERR_CORRUPT_PAGE;
        const uint64_t id = base_be64(key.b + 3);
        cur->next_id = id + 1;
        CN_TRY(store_cat_value(cur->kind, id, txn_catalog_version(txn), val, len, out));
        if (out->len < 8) return CN_ERR_CORRUPT_PAGE;
        if (base_le_n(out->body, out->len < 8 ? out->len : 8) == cur->graph) return CN_OK;
    }
    return CN_EOF;
}

cn_status store_catalog_read(struct txn *txn, uint8_t kind, uint64_t id, uint8_t *val, uint32_t cap, uint32_t *len,
                             bool *is_lob)
{
    if (cap < STORE_DVAL_MAX) return CN_ERR_ARGUMENT;
    struct store_key key;
    store_key_kind(&key, FMT_KS_CATALOG, kind, id);
    bool found = false;
    CN_TRY(store_point_read(txn, FMT_KS_CATALOG, 0, 0, store_key_slice(&key), val, len, is_lob, &found));
    return found ? CN_OK : CN_ERR_ENTITY_NOT_FOUND;
}

cn_status store_catalog_get(struct txn *txn, uint8_t kind, uint64_t id, struct cat_entry *out)
{
    struct store *store = txn_env(txn)->store;
    const uint64_t version = txn_catalog_version(txn);
    if (store_cat_lookup(&store->cat, kind, id, version, out)) return CN_OK;
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false;
    CN_TRY(store_catalog_read(txn, kind, id, val, sizeof val, &len, &lob));
    if (lob) return CN_ERR_CORRUPT_PAGE;
    CN_TRY(store_cat_value(kind, id, version, val, len, out));
    // A transaction that has written may see its own descriptor, which other readers of this version must not see.
    if (txn_id(txn) == 0) store_cat_fill(&store->cat, out);
    return CN_OK;
}

cn_status store_tree_shape(struct txn *txn, uint16_t keyspace, uint64_t graph, uint64_t index, struct store_shape *out)
{
    CN_ASSERT(sch_on_worker());
    struct point *point = sch_worker_scratch(txn_env(txn)->sch, 1).ptr;
    bool found = false;
    CN_TRY(store_base_lookup(txn, txn_view(txn)->meta, &point->it.m.base, keyspace, graph, index, &point->it.base,
                             &found));
    *out = (struct store_shape){0};
    if (found)
        *out = (struct store_shape){.pages = point->it.base.ref.n_pages,
                                    .entries = point->it.base.ref.n_entries,
                                    .height = point->it.base.ref.height};
    return CN_OK;
}
