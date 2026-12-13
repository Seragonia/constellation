#include <string.h>

#include "mem.h"
#include "sch.h"
#include "store_internal.h"

/* Iterator state; with a packed base the slab starts with the decoded block, then the rows and their bytes. */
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
    bool open, packed, dict, eof, pending, pending_lob;
    cn_slice pending_key, pending_value;
    uint64_t pending_leaf;
    uint64_t block_rows; /* rows next_block took whole from base blocks */
};
static_assert(sizeof(struct iter) <= STORE_ITER_BYTES);
static_assert(sizeof(struct store_block) + sizeof(struct store_rows) + FMT_KEY_MAX + STORE_DVAL_MAX <= MEM_SLAB_BYTES);

uint64_t store_fixed_bytes(uint32_t claim_slots, uint32_t cat_entries)
{
    const uint64_t segments = (cat_entries + STORE_CAT_SEGMENT - 1) / STORE_CAT_SEGMENT;
    const uint64_t head = sizeof(struct store) + (uint64_t)claim_slots * sizeof(struct store_claim) + segments * 8 +
                          sizeof(struct store_intern) + 64;
    // Each segment fills a slab of its own; the head shares the first.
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

static void key_prefix(struct store_key *key, uint16_t tag, uint64_t graph, uint64_t index)
{
    store_key_tag(key, tag);
    const uint32_t prefix = store_base_prefix(tag);
    if (prefix >= 10) store_key_u64(key, graph);
    if (prefix == 18) store_key_u64(key, index);
}

/* The base tree of (tag, graph, index) from KS_TREEDIR in meta; *found false when it has none. */
static cn_status base_lookup(struct txn *txn, const bt_tree *meta, bt_cursor *cur, uint16_t tag, uint64_t graph,
                             uint64_t index, bt_tree *out, bool *found)
{
    const struct txn_env *env = txn_env(txn);
    struct store_key kbuf;
    store_key_treedir(&kbuf, tag, graph, index);
    *found = false;
    cn_status status = bt_seek(cur, env->pool, env->sm, meta, store_key_slice(&kbuf), BT_GE);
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
    if (!iter->dict) return txn_version_visible(iter->txn, writer, stmt, false, visible, csn);
    // Dictionary rule 3: any committed version, whatever the snapshot; an interning sees its own.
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

/* Opens the merged stream; low empty starts at the base prefix. block is needed for a packed keyspace. */
static cn_status iter_rebase(void *ctx, const bt_tree **base)
{
    struct iter *iter = ctx;
    // A read-only transaction's view that a freeze passed keeps the trees of its snapshot, while the live ones may
    // since fold versions above it: the scan goes on in the frozen trees.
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
    CN_TRY(base_lookup(iter->txn, iter->meta, &iter->m.base, iter->tag, iter->graph, iter->index, &iter->base, &found));
    *base = found ? &iter->base : nullptr;
    return CN_OK;
}

static cn_status iter_start(struct iter *iter, struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index,
                            cn_slice low, cn_slice high, struct store_block *block, const struct bt_pred *pred)
{
    const struct fmt_keyspace_info *info = fmt_keyspace(tag);
    if (info == nullptr || info->ks_class == FMT_KS_CLASS_M) return CN_ERR_ARGUMENT;
    struct store_key prefix;
    key_prefix(&prefix, tag, graph, index);
    if (low.len == 0) low = store_key_slice(&prefix);
    if (low.len < prefix.len || memcmp(low.ptr, prefix.b, prefix.len) != 0) return CN_ERR_ARGUMENT;
    iter->txn = txn;
    iter->tag = tag;
    iter->graph = graph;
    iter->index = index;
    iter->dict = info->ks_class == FMT_KS_CLASS_DICT;
    iter->packed = info->leaf_kind == FMT_PAGE_LEAF_PACKED;
    bool found = false;
    const struct txn_env *env = txn_env(txn);
    // Under the gate no freeze runs: a transaction without a view of its own gets the current one, live trees and all,
    // never a frozen slot it holds no reference to.
    sch_gate_shared(env->gate);
    const struct view *view = txn_view(txn);
    const bool frozen = view->frozen;
    const bt_tree *delta = view->delta;
    iter->meta = view->meta;
    sch_gate_release(env->gate);
    // On the current view a base read before fold_gen could be one a drain has since replaced and trimmed. A read-write
    // transaction keeps the live delta after a freeze, so its base comes from the live meta too (iter_rebase).
    if (frozen) CN_TRY(base_lookup(txn, iter->meta, &iter->m.base, tag, graph, index, &iter->base, &found));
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
    cn_status status = iter_start(state, txn, keyspace, graph, index, low, high, state->block, pred);
    if (status != CN_OK) store_iter_close(iter);
    return status;
}

cn_status store_iter_range(struct store_iter *iter, cn_slice low, cn_slice high)
{
    struct iter *state = (struct iter *)iter->opaque;
    if (!state->open) return CN_ERR_ARGUMENT;
    state->eof = state->pending = false;
    return store_merge_range(&state->m, low, high);
}

/* The next visible row, kept by a caller that could not take it until the following call. */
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
    if (status != CN_OK && status != CN_EOF) return status;
    *out = rows;
    return rows->n == 0 ? CN_EOF : CN_OK;
}

static uint64_t rd_le(const uint8_t *ptr)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val |= (uint64_t)ptr[i] << (8 * i);
    return val;
}

/* A run of base rows that no delta row interrupts goes to out column by column, without the per-row merge. */
static cn_status block_take(struct iter *state, struct fmt_block *out, uint32_t first, uint32_t n)
{
    const struct fmt_block *blk = state->m.block;
    uint32_t take = 0, used = 0;
    for (; take < n && out->has_value; take++) {
        const struct fmt_value_ref *val = &blk->values[first + take];
        const bool scalar = val->body.len == 0 && (val->tag == FMT_TAG_INTEGER || val->tag == FMT_TAG_FLOAT);
        const uint32_t len = scalar ? 8 : (uint32_t)val->body.len;
        if (1 + len > state->cap - used) break;
        uint8_t *bytes = state->bytes + used;
        // The same bytes the row-at-a-time path gives: the tag, then the body, a scalar as its 8 LE bytes.
        if (val->tag == FMT_TAG_LOB_REF) {
            memcpy(bytes, val->body.ptr, len);
            out->values[take] = (struct fmt_value_ref){.body = {bytes, len}, .tag = FMT_TAG_LOB_REF};
            used += len;
            continue;
        }
        bytes[0] = val->tag;
        if (scalar)
            for (uint32_t i = 0; i < 8; i++) bytes[1 + i] = (uint8_t)(val->scalar >> (8 * i));
        else if (len != 0)
            memcpy(bytes + 1, val->body.ptr, len);
        out->values[take] = (struct fmt_value_ref){.body = {bytes + 1, len}, .tag = val->tag};
        used += 1 + len;
    }
    if (!out->has_value) take = n;
    if (take == 0) return CN_OK;
    for (uint32_t col = 0; col < out->arity; col++)
        memcpy(out->columns[col], &blk->columns[col][first], (size_t)take * sizeof blk->columns[col][0]);
    out->n_rows = take;
    state->block_rows += take;
    return store_merge_block_skip(&state->m, first + take - 1);
}

cn_status store_iter_next_block(struct store_iter *iter, struct fmt_block *out)
{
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
        if (n != 0) {
            CN_TRY(block_take(state, out, first, n));
            if (out->n_rows != 0) return CN_OK;
        }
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
        // The delta keeps a null where a keyspace has no value at all, as the log does; the base keeps nothing.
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
            uint64_t val = 0;
            for (uint32_t i = 0; i < width; i++) val = val << 8 | key.ptr[pos + i];
            out->columns[col][rows] = val;
            pos += width;
        }
        for (uint32_t col = info->key_cols; col < info->arity; col++)
            out->columns[col][rows] = rd_le(value.ptr + (size_t)(col - info->key_cols) * 8);
        if (info->has_value) {
            // Values move to the slab, since the next row reuses the merge's buffer.
            memcpy(state->bytes + used, value.ptr + extra, value.len - extra);
            const uint8_t *val = state->bytes + used;
            used += (uint32_t)(value.len - extra);
            struct fmt_value_ref *ref = &out->values[rows];
            *ref = lob ? (struct fmt_value_ref){.body = {val, value.len - extra}, .tag = FMT_TAG_LOB_REF}
                       : (struct fmt_value_ref){.body = {val + 1, value.len - extra - 1}, .tag = val[0]};
        }
        out->n_rows++;
    }
    if (status != CN_OK && status != CN_EOF) return status;
    return out->n_rows == 0 ? CN_EOF : CN_OK;
}

uint64_t store_iter_block_rows(const struct store_iter *iter)
{
    return ((const struct iter *)iter->opaque)->block_rows;
}

void store_iter_close(struct store_iter *iter)
{
    struct iter *state = (struct iter *)iter->opaque;
    if (state->open) store_merge_close(&state->m);
    if (state->slab.ptr != nullptr) mem_slab_put(state->runtime, state->account, state->slab);
    memset(state, 0, sizeof *state);
}

/* A point read in the worker's decode scratch slab: the visible value of key, copied to val (STORE_DVAL_MAX). */
struct point {
    struct iter it;
    struct store_block block;
};
static_assert(sizeof(struct point) <= MEM_SLAB_BYTES - STORE_WORK_BYTES);

cn_status store_first_row(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, cn_slice low, cn_slice high,
                          struct store_key *key, uint8_t *val, uint32_t *len, bool *lob, bool *found)
{
    CN_ASSERT(sch_on_worker());
    struct point *point = sch_worker_scratch(txn_env(txn)->sch, 1).ptr;
    memset(&point->it, 0, sizeof point->it);
    cn_status status = iter_start(&point->it, txn, tag, graph, index, low, high, &point->block, nullptr);
    cn_slice ekey, value;
    *found = false;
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
    if (point->it.open) store_merge_close(&point->it.m);
    return status == CN_EOF ? CN_OK : status;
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

cn_status store_stat_read(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value)
{
    struct store_key key;
    store_key_tag(&key, FMT_KS_STATDELTA);
    store_key_u64(&key, graph);
    store_key_u8(&key, stat);
    for (uint32_t i = 0; i < 3; i++) store_key_u64(&key, subject[i]);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    CN_TRY(store_point_read(txn, FMT_KS_STATDELTA, graph, 0, store_key_slice(&key), val, &len, &lob, &found));
    *value = 0;
    if (!found) return CN_OK;
    if (lob || len != 9 || val[0] != FMT_TAG_INTEGER) return CN_ERR_CORRUPT_PAGE;
    *value = (int64_t)rd_le(val + 1);
    return CN_OK;
}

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
    // Every descriptor of the database is listed under its kind, so a graph's are found by their body's graph.
    while (!cur->done) {
        struct store_key low, high, key;
        store_key_tag(&low, FMT_KS_CATALOG);
        store_key_u8(&low, cur->kind);
        store_key_u64(&low, cur->next_id);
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
        uint64_t id = 0;
        for (uint32_t i = 3; i < 11; i++) id = id << 8 | key.b[i];
        cur->next_id = id + 1;
        CN_TRY(store_cat_value(cur->kind, id, txn_catalog_version(txn), val, len, out));
        uint64_t graph = 0;
        for (uint32_t i = 0; i < 8 && i < out->len; i++) graph |= (uint64_t)out->body[i] << (8 * i);
        if (out->len < 8) return CN_ERR_CORRUPT_PAGE;
        if (graph == cur->graph) return CN_OK;
    }
    return CN_EOF;
}

cn_status store_catalog_read(struct txn *txn, uint8_t kind, uint64_t id, uint8_t *val, uint32_t cap, uint32_t *len,
                             bool *is_lob)
{
    if (cap < STORE_DVAL_MAX) return CN_ERR_ARGUMENT;
    struct store_key key;
    store_key_tag(&key, FMT_KS_CATALOG);
    store_key_u8(&key, kind);
    store_key_u64(&key, id);
    bool found = false;
    CN_TRY(store_point_read(txn, FMT_KS_CATALOG, 0, 0, store_key_slice(&key), val, len, is_lob, &found));
    return found ? CN_OK : CN_ERR_ENTITY_NOT_FOUND;
}

cn_status store_catalog_get(struct txn *txn, uint8_t kind, uint64_t id, struct cat_entry *out)
{
    struct store *store = txn_env(txn)->store;
    const uint64_t version = txn_catalog_version(txn);
    if (store_cat_lookup(&store->cat, kind, id, version, out)) return CN_OK;
    struct store_key key;
    store_key_tag(&key, FMT_KS_CATALOG);
    store_key_u8(&key, kind);
    store_key_u64(&key, id);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    CN_TRY(store_point_read(txn, FMT_KS_CATALOG, 0, 0, store_key_slice(&key), val, &len, &lob, &found));
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    if (lob) return CN_ERR_CORRUPT_PAGE;
    CN_TRY(store_cat_value(kind, id, version, val, len, out));
    // A transaction that has written may see its own descriptor, which other readers of this version must not.
    if (txn_id(txn) == 0) store_cat_fill(&store->cat, out);
    return CN_OK;
}

cn_status store_tree_shape(struct txn *txn, uint16_t keyspace, uint64_t graph, uint64_t index, struct store_shape *out)
{
    CN_ASSERT(sch_on_worker());
    struct point *point = sch_worker_scratch(txn_env(txn)->sch, 1).ptr;
    bool found = false;
    CN_TRY(base_lookup(txn, txn_view(txn)->meta, &point->it.m.base, keyspace, graph, index, &point->it.base, &found));
    *out = (struct store_shape){0};
    if (found)
        *out = (struct store_shape){.pages = point->it.base.ref.n_pages,
                                    .entries = point->it.base.ref.n_entries,
                                    .height = point->it.base.ref.height};
    return CN_OK;
}
