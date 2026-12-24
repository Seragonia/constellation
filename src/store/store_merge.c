#include <string.h>

#include "store_internal.h"

/* The cursors lost their place, by a fold that moved fold_gen or by an error: start again after last key emitted. */
enum : cn_status { RETRY = 0x7FFF };

static bool moved(struct store_merge *merge)
{
    if (merge->astray) return true;
    return merge->fold_gen != nullptr && atomic_load_explicit(merge->fold_gen, memory_order_acquire) != merge->gen;
}

static bool in_range(const struct store_merge *merge, cn_slice key)
{
    if (merge->hi_len != 0) return store_key_cmp(key, (cn_slice){merge->hi, merge->hi_len}) < 0;
    return key.len >= merge->prefix_len && memcmp(key.ptr, merge->b_key, merge->prefix_len) == 0;
}

/* Whether key is past the bound: after the last key emitted if there is one, otherwise at or after the start of the
 * range. */
static bool past_bound(const struct store_merge *merge, cn_slice key)
{
    int cmp = store_key_cmp(key, (cn_slice){merge->last, merge->last_len});
    return merge->emitted ? cmp > 0 : cmp >= 0;
}

/* Seeks the delta cursor to the first version of key, or past its versions, and returns the status of bt_seek. */
static cn_status delta_raw_seek(struct store_merge *merge, cn_slice key, bool first)
{
    uint8_t buf[STORE_DKEY_MAX];
    memcpy(buf, key.ptr, key.len);
    uint32_t len = (uint32_t)key.len;
    if (!first) {
        memset(buf + len, 0xFF, FMT_VERSION_SUFFIX_BYTES);
        len += FMT_VERSION_SUFFIX_BYTES;
    }
    return bt_seek(&merge->delta, merge->pool, merge->sm, merge->delta_tree, (cn_slice){buf, len},
                   first ? BT_GE : BT_GT);
}

/* Takes the entry of the delta cursor as the next group, after a read that returned status. */
static cn_status delta_take(struct store_merge *merge, cn_status status)
{
    merge->d_has = false;
    for (;;) {
        if (status == CN_EOF) {
            merge->d_eof = true;
            return CN_OK;
        }
        CN_TRY(status);
        cn_slice key, val, logical;
        bool lob = false;
        uint64_t writer = 0;
        uint32_t stmt = 0;
        CN_TRY(bt_entry(&merge->delta, &key, &val, &lob));
        if (!store_suffix_split(key, &logical, &writer, &stmt)) return CN_ERR_CORRUPT_PAGE;
        if (!in_range(merge, logical)) {
            merge->d_eof = true;
            return CN_OK;
        }
        // A seek lands on raw keys: a key below a low bound that extends it, like k + 0x00, sorts after it because of
        // its suffix, so it is passed over.
        if (past_bound(merge, logical)) {
            memcpy(merge->d_key, logical.ptr, logical.len);
            merge->d_len = (uint16_t)logical.len;
            merge->d_has = true;
            return CN_OK;
        }
        uint8_t skip[FMT_KEY_MAX];
        memcpy(skip, logical.ptr, logical.len);
        status = delta_raw_seek(merge, (cn_slice){skip, logical.len}, false);
    }
}

/* Seeks the delta past the versions of key, or to its first version when first is true. */
static cn_status delta_seek(struct store_merge *merge, cn_slice key, bool first)
{
    return delta_take(merge, delta_raw_seek(merge, key, first));
}

static cn_status packed_key(struct store_merge *merge)
{
    const struct fmt_block *blk = merge->block;
    uint8_t *key = merge->b_key + merge->prefix_len;
    uint32_t key_len = 0;
    for (uint32_t col = 0; col < blk->key_cols; col++) {
        const uint32_t width = store_col_bytes(merge->tag, col);
        uint64_t value = blk->columns[col][merge->b_row];
        if (width == 8)
            base_put_le64(key + key_len, __builtin_bswap64(value));
        else if (value <= UINT8_MAX)
            key[key_len] = (uint8_t)value;
        else
            return CN_ERR_CORRUPT_PAGE;
        key_len += width;
    }
    merge->b_len = (uint16_t)(merge->prefix_len + key_len);
    return CN_OK;
}

/* The base row under the cursor, as a full logical key and the value bytes that the delta would hold for it. */
static cn_status base_row(struct store_merge *merge)
{
    uint32_t val_len = 0;
    bool lob = false;
    uint8_t *key = merge->b_key + merge->prefix_len;
    if (merge->block == nullptr) {
        cn_slice ekey, val;
        CN_TRY(bt_entry(&merge->base, &ekey, &val, &lob));
        if (ekey.len > FMT_KEY_MAX - merge->prefix_len || val.len > FMT_INLINE_VALUE_MAX) return CN_ERR_CORRUPT_PAGE;
        memcpy(key, ekey.ptr, ekey.len);
        memcpy(merge->b_val, val.ptr, val.len);
        merge->b_len = (uint16_t)(merge->prefix_len + ekey.len);
        val_len = (uint32_t)val.len;
    } else {
        const struct fmt_block *blk = merge->block;
        CN_TRY(packed_key(merge));
        for (uint32_t col = blk->key_cols; col < blk->arity; col++, val_len += 8)
            base_put_le64(merge->b_val + val_len, blk->columns[col][merge->b_row]);
        if (blk->has_value) {
            const struct fmt_numbers *numbers = &merge->block_mem->numbers;
            struct fmt_value_ref scalar;
            const struct fmt_value_ref *val = &blk->values[merge->b_row];
            if (numbers->tag) {
                scalar = fmt_value_at(numbers, merge->b_row);
                val = &scalar;
            }
            lob = val->tag == FMT_TAG_LOB_REF;
            if (!lob) merge->b_val[val_len++] = val->tag;
            if (val->body.len > FMT_INLINE_VALUE_MAX - val_len) return CN_ERR_CORRUPT_PAGE;
            if (val->body.len != 0) {
                memcpy(merge->b_val + val_len, val->body.ptr, val->body.len);
                val_len += (uint32_t)val->body.len;
            } else if (val->tag == FMT_TAG_INTEGER || val->tag == FMT_TAG_FLOAT) {
                base_put_le64(merge->b_val + val_len, val->scalar);
                val_len += 8;
            }
        }
    }
    merge->b_val_len = (uint16_t)val_len;
    merge->b_lob = lob;
    return CN_OK;
}

/* Moves the base cursor by one row. For the first row, status is that of the cursor call that positioned it. */
static cn_status base_step(struct store_merge *merge, cn_status status)
{
    if (status == CN_OK && merge->block != nullptr) {
        if (!merge->b_block) {
            // A leaf whose zone map refuses pred is passed over; the caller filters what the delta still yields.
            while (status == CN_OK && merge->pred != nullptr && bt_skip_child(&merge->base, merge->pred))
                status = bt_next(&merge->base);
            if (status == CN_OK)
                status = bt_block_copy(&merge->base, merge->block, &merge->copies, &merge->block_mem->numbers);
            merge->b_row = 0;
            merge->b_block = status == CN_OK;
        }
        if (status == CN_OK && merge->block->n_rows == 0) return CN_ERR_CORRUPT_PAGE;
    }
    if (status == CN_EOF) {
        merge->b_eof = true;
        return CN_OK;
    }
    return status;
}

/* Fills the base lookahead with the first row past the bound, from the position of the cursor. */
static cn_status base_fill(struct store_merge *merge, cn_status status)
{
    merge->b_has = false;
    for (;;) {
        CN_TRY(base_step(merge, status));
        if (merge->b_eof) return CN_OK;
        CN_TRY(base_row(merge));
        cn_slice key = {merge->b_key, merge->b_len};
        if (!in_range(merge, key)) {
            merge->b_eof = true;
            return CN_OK;
        }
        if (past_bound(merge, key)) {
            merge->b_has = true;
            return CN_OK;
        }
        status = CN_OK;
        if (merge->block != nullptr) {
            // The rows of the block ascend, so the first one past the bound is found by bisection, not row by row.
            uint32_t low = merge->b_row + 1, high = merge->block->n_rows;
            while (low < high) {
                merge->b_row = low + (high - low) / 2;
                CN_TRY(base_row(merge));
                if (past_bound(merge, (cn_slice){merge->b_key, merge->b_len}))
                    high = merge->b_row;
                else
                    low = merge->b_row + 1;
            }
            merge->b_row = low;
        }
        if (merge->block == nullptr || merge->b_row == merge->block->n_rows) {
            merge->b_block = false;
            status = bt_next(&merge->base);
        }
    }
}

static cn_status base_next(struct store_merge *merge)
{
    // A replacement consumes even a base value that a newer version hides.
    struct txn_rebuild *r = merge->retire;
    if (r && merge->b_lob && r->n_lobs <= sizeof r->lobs / sizeof *r->lobs) {
        base_cursor cur = {merge->b_val, merge->b_val + merge->b_val_len};
        if (r->n_lobs < sizeof r->lobs / sizeof *r->lobs && !fmt_lob_decode(&cur, &r->lobs[r->n_lobs]))
            return CN_ERR_CORRUPT_PAGE;
        r->n_lobs++;
    }
    cn_status status = CN_OK;
    if (merge->block == nullptr || ++merge->b_row == merge->block->n_rows) {
        merge->b_block = false;
        status = bt_next(&merge->base);
    }
    return base_fill(merge, status);
}

static cn_status reseek(struct store_merge *merge)
{
    for (;;) {
        if (merge->fold_gen != nullptr) merge->gen = atomic_load_explicit(merge->fold_gen, memory_order_acquire);
        merge->d_has = merge->b_has = merge->d_eof = merge->b_eof = merge->b_block = merge->b_started = false;
        merge->astray = true;
        cn_slice bound = {merge->last, merge->last_len};
        bt_cursor_close(&merge->delta);
        bt_cursor_close(&merge->base);
        if (merge->rebase != nullptr) {
            CN_TRY(merge->rebase(merge->rebase_ctx, &merge->base_tree));
            const bool packed = merge->base_tree != nullptr && merge->base_tree->ref.leaf_kind == FMT_PAGE_LEAF_PACKED;
            if (packed && merge->block_mem == nullptr) return CN_ERR_CORRUPT_PAGE;
            merge->block = packed ? &merge->block_mem->decoded : nullptr;
        }
        CN_TRY(delta_seek(merge, bound, !merge->emitted));
        if (merge->base_tree == nullptr || merge->base_tree->ref.root.page_id == 0) {
            merge->b_eof = true;
        } else {
            uint8_t bkey[FMT_KEY_MAX];
            const uint32_t len =
                store_base_key(merge->tag, merge->block != nullptr,
                               (cn_slice){merge->last + merge->prefix_len, merge->last_len - merge->prefix_len}, bkey);
            merge->b_started = true;
            CN_TRY(base_fill(
                merge, bt_seek(&merge->base, merge->pool, merge->sm, merge->base_tree, (cn_slice){bkey, len}, BT_GE)));
        }
        merge->astray = false;
        if (!moved(merge)) return CN_OK;
    }
}

/* Decides the delta group at the cursor: kind 0 is nothing visible, 1 a value in out_val, 2 a tombstone. A sum keyspace
 * adds every visible increment newer than folded. Leaves the next group as the lookahead. */
static cn_status resolve(struct store_merge *merge, uint64_t folded, uint8_t *kind, int64_t *sum, bool *any)
{
    uint8_t group[FMT_KEY_MAX];
    const uint32_t group_len = merge->d_len;
    memcpy(group, merge->d_key, group_len);
    const cn_slice grp = {group, group_len};
    *kind = 0;
    for (;;) {
        cn_slice key, val, logical;
        bool lob = false;
        uint64_t writer = 0, csn = 0;
        uint32_t stmt = 0;
        CN_TRY(bt_entry(&merge->delta, &key, &val, &lob));
        if (!store_suffix_split(key, &logical, &writer, &stmt)) return CN_ERR_CORRUPT_PAGE;
        if (store_key_cmp(logical, grp) != 0) return delta_take(merge, CN_OK);
        if (val.len == 0) return CN_ERR_CORRUPT_PAGE;
        const uint8_t flag = val.ptr[0];
        bool visible = false;
        if (merge->sum) {
            if (flag != FMT_DELTA_INCREMENT || val.len != 9 || lob) return CN_ERR_CORRUPT_PAGE;
            const int64_t add = (int64_t)base_le64(val.ptr + 1);
            CN_TRY(merge->vis(merge->vis_ctx, writer, stmt, &visible, &csn));
            if (visible && (csn == 0 || csn > folded)) {
                if (ckd_add(sum, *sum, add)) return CN_ERR_CORRUPT_PAGE;
                *any = true;
            }
        } else {
            if (flag > FMT_DELTA_TOMBSTONE || (flag == FMT_DELTA_TOMBSTONE && val.len != 1) ||
                val.len - 1 > (lob ? sizeof(struct fmt_lob) : FMT_INLINE_VALUE_MAX))
                return CN_ERR_CORRUPT_PAGE;
            uint8_t copy[STORE_DVAL_MAX];
            memcpy(copy, val.ptr, val.len);
            const size_t copy_len = val.len;
            CN_TRY(merge->vis(merge->vis_ctx, writer, stmt, &visible, &csn));
            if (visible) {
                *kind = flag == FMT_DELTA_VALUE ? 1 : 2;
                memcpy(merge->out_val, copy + 1, copy_len - 1);
                merge->out_len = (uint16_t)(copy_len - 1);
                merge->out_lob = lob;
                // Single-version groups are common after a burst of ordinary writes.
                CN_TRY(delta_take(merge, bt_next(&merge->delta)));
                if (merge->d_has && !store_key_cmp((cn_slice){merge->d_key, merge->d_len}, grp))
                    return delta_seek(merge, grp, false);
                return CN_OK;
            }
        }
        cn_status status = bt_next(&merge->delta);
        if (moved(merge)) return RETRY;
        if (status == CN_EOF) {
            merge->d_has = false;
            merge->d_eof = true;
            return CN_OK;
        }
        CN_TRY(status);
    }
}

static void emit_last(struct store_merge *merge, const uint8_t *key, uint32_t len)
{
    memmove(merge->last, key, len);
    merge->last_len = (uint16_t)len;
    merge->emitted = true;
}

static void out_sum(struct store_merge *merge, int64_t sum)
{
    merge->out_val[0] = FMT_TAG_INTEGER;
    base_put_le64(merge->out_val + 1, (uint64_t)sum);
    merge->out_len = 9;
    merge->out_lob = false;
}

/* The sum of the base row and its folded commit number. */
static cn_status base_sum(const struct store_merge *merge, int64_t *sum, uint64_t *folded)
{
    if (merge->b_lob || merge->b_val_len != 17 || merge->b_val[0] != FMT_TAG_MERGE_SUM) return CN_ERR_CORRUPT_PAGE;
    *sum = (int64_t)base_le64(merge->b_val + 1);
    *folded = base_le64(merge->b_val + 9);
    return CN_OK;
}

static cn_status step(struct store_merge *merge, bool *out)
{
    *out = false;
    merge->out_leaf = 0;
    if (!merge->b_has && !merge->b_eof) CN_TRY(base_fill(merge, CN_OK));
    if (merge->d_eof && merge->b_eof) return CN_EOF;
    const int cmp = merge->d_eof ? 1
                    : merge->b_eof
                        ? -1
                        : store_key_cmp((cn_slice){merge->d_key, merge->d_len}, (cn_slice){merge->b_key, merge->b_len});
    if (cmp > 0) {
        if (merge->sum) {
            int64_t sum = 0;
            uint64_t folded = 0;
            CN_TRY(base_sum(merge, &sum, &folded));
            out_sum(merge, sum);
        } else {
            memcpy(merge->out_val, merge->b_val, merge->b_val_len);
            merge->out_len = merge->b_val_len;
            merge->out_lob = merge->b_lob;
        }
        merge->out_leaf = bt_cursor_leaf(&merge->base);
        emit_last(merge, merge->b_key, merge->b_len);
        *out = true;
        return base_next(merge);
    }
    uint8_t key[FMT_KEY_MAX];
    const uint32_t key_len = merge->d_len;
    memcpy(key, merge->d_key, key_len);
    int64_t sum = 0;
    uint64_t folded = 0;
    if (cmp == 0 && merge->sum) CN_TRY(base_sum(merge, &sum, &folded));
    uint8_t kind = 0;
    bool any = false;
    CN_TRY(resolve(merge, folded, &kind, &sum, &any));
    // Its first read of the delta found the group as it is now, beside a base row that was decoded before.
    if (moved(merge)) return RETRY;
    if (merge->sum) {
        *out = cmp == 0 || any;
        if (*out) out_sum(merge, sum);
    } else if (kind == 1) {
        *out = true;
    } else if (kind == 0 && cmp == 0) {
        memcpy(merge->out_val, merge->b_val, merge->b_val_len);
        merge->out_len = merge->b_val_len;
        merge->out_lob = merge->b_lob;
        merge->out_leaf = bt_cursor_leaf(&merge->base);
        *out = true;
    }
    emit_last(merge, key, key_len);
    if (cmp == 0) CN_TRY(base_next(merge));
    return CN_OK;
}

cn_status store_merge_open(struct store_merge *merge, buf_pool *pool, struct sm *space, const bt_tree *delta,
                           const bt_tree *base, struct store_block *block, cn_slice low, cn_slice high, bool sum,
                           const struct bt_pred *pred, store_vis_fn *vis, void *vis_ctx,
                           const _Atomic uint64_t *fold_gen, store_rebase_fn *rebase, void *rebase_ctx)
{
    if (low.len < 2 || low.len > FMT_KEY_MAX || high.len > FMT_KEY_MAX) return CN_ERR_ARGUMENT;
    const uint16_t tag = (uint16_t)(low.ptr[0] << 8 | low.ptr[1]);
    const uint32_t prefix_len = store_base_prefix(tag);
    const bool packed = base != nullptr && base->ref.leaf_kind == FMT_PAGE_LEAF_PACKED;
    if (low.len < prefix_len || (packed && block == nullptr)) return CN_ERR_ARGUMENT;
    if (high.len != 0 && (high.len < prefix_len || memcmp(high.ptr, low.ptr, prefix_len) != 0)) return CN_ERR_ARGUMENT;
    // Set field by field: a compound literal would put a second 9 KB copy of the state on the stack.
    memset(merge, 0, sizeof *merge);
    merge->pool = pool;
    merge->sm = space;
    merge->delta_tree = delta;
    merge->base_tree = base;
    merge->block = packed ? &block->decoded : nullptr;
    merge->block_mem = block;
    if (block) merge->copies.bytes[0] = merge->copies.bytes[1] = block->bytes;
    merge->vis = vis;
    merge->vis_ctx = vis_ctx;
    merge->fold_gen = fold_gen;
    merge->rebase = rebase;
    merge->rebase_ctx = rebase_ctx;
    merge->prefix_len = prefix_len;
    merge->tag = tag;
    merge->sum = sum;
    // A sum needs the base row of every increment, whatever its leaf holds.
    merge->pred = sum ? nullptr : pred;
    // Base rows lack the prefix; it stays in b_key ahead of each decoded row.
    memcpy(merge->b_key, low.ptr, prefix_len);
    memcpy(merge->last, low.ptr, low.len);
    merge->last_len = (uint16_t)low.len;
    memcpy(merge->hi, high.ptr, high.len);
    merge->hi_len = (uint16_t)high.len;
    return reseek(merge);
}

cn_status store_merge_range(struct store_merge *merge, cn_slice low, cn_slice high)
{
    const uint32_t prefix_len = merge->prefix_len;
    if (low.len < prefix_len || low.len > FMT_KEY_MAX || memcmp(low.ptr, merge->b_key, prefix_len) != 0)
        return CN_ERR_ARGUMENT;
    if (high.len > FMT_KEY_MAX ||
        (high.len != 0 && (high.len < prefix_len || memcmp(high.ptr, low.ptr, prefix_len) != 0)))
        return CN_ERR_ARGUMENT;
    memcpy(merge->last, low.ptr, low.len);
    merge->last_len = (uint16_t)low.len;
    memcpy(merge->hi, high.ptr, high.len);
    merge->hi_len = (uint16_t)high.len;
    merge->emitted = false;
    // The base cursor keeps its leaf only while no fold has replaced the tree on which it was started.
    if (moved(merge) || !merge->b_started) return reseek(merge);
    merge->d_has = merge->b_has = merge->d_eof = merge->b_eof = false;
    merge->astray = true;
    CN_TRY(delta_seek(merge, low, true));
    uint8_t bkey[FMT_KEY_MAX];
    const uint32_t len = store_base_key(merge->tag, merge->block != nullptr,
                                        (cn_slice){low.ptr + prefix_len, low.len - prefix_len}, bkey);
    bool same = false;
    const cn_status status = bt_seek_from(&merge->base, (cn_slice){bkey, len}, BT_GE, &same);
    merge->b_block = same;
    merge->b_row = 0;
    CN_TRY(base_fill(merge, status));
    merge->astray = false;
    return moved(merge) ? reseek(merge) : CN_OK;
}

/* The status of a step that gave a row or not: a refused page that only the row after it needs is the next call's. */
static cn_status step_end(struct store_merge *merge, cn_status status, bool out)
{
    if (status == CN_OK || status == CN_EOF) return status;
    merge->astray = true;
    return out && status == CN_ERR_NO_FRAME ? CN_OK : status;
}

cn_status store_merge_next(struct store_merge *merge, cn_slice *key, cn_slice *value, bool *is_lob)
{
    for (;;) {
        bool out = false;
        cn_status status = moved(merge) ? RETRY : step(merge, &out);
        if (status == RETRY) {
            CN_TRY(reseek(merge));
            continue;
        }
        CN_TRY(step_end(merge, status, out));
        if (out) {
            *key = (cn_slice){merge->last, merge->last_len};
            *value = (cn_slice){merge->out_val, merge->out_len};
            *is_lob = merge->out_lob;
            return CN_OK;
        }
    }
}

cn_status store_merge_block_rest(struct store_merge *merge, uint32_t *first, uint32_t *n)
{
    *n = 0;
    if (merge->block == nullptr || merge->sum || merge->b_eof || !merge->b_block || moved(merge)) return CN_OK;
    const uint32_t row = merge->b_row, last = merge->block->n_rows - 1;
    merge->b_row = last;
    if (merge->retire)
        CN_TRY(base_row(merge));
    else
        CN_TRY(packed_key(merge));
    const cn_slice key = {merge->b_key, merge->b_len};
    const bool take = (!merge->hi_len || in_range(merge, key)) &&
                      (merge->d_eof || store_key_cmp((cn_slice){merge->d_key, merge->d_len}, key) > 0);
    if (take) {
        *first = row;
        *n = last + 1 - row;
    } else {
        merge->b_row = row;
        CN_TRY(step_end(merge, base_fill(merge, CN_OK), false));
    }
    return CN_OK;
}

cn_status store_merge_block_skip(struct store_merge *merge)
{
    emit_last(merge, merge->b_key, merge->b_len);
    if (!merge->d_eof || merge->retire) return step_end(merge, base_next(merge), true);
    // The next block follows last. Leave its first row unmaterialized until a row read or a partial block.
    merge->b_has = merge->b_block = false;
    return step_end(merge, base_step(merge, bt_next(&merge->base)), true);
}

void store_merge_close(struct store_merge *merge)
{
    bt_cursor_close(&merge->delta);
    bt_cursor_close(&merge->base);
}
