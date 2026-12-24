/* Bulk builds of base trees from sorted rows (06-model.md), published with the commit of the transaction. */
#include <string.h>

#include "store_internal.h"
#include "store_rebuild.h"

/* The rows of a packed keyspace gather in a block, whose value bytes follow it in the slab. */
struct build {
    struct bt_builder bld;
    struct txn *txn;
    const struct run_ctx *ctx; /* the statement's, whose account holds the slabs */
    mem_slab slab;
    uint64_t graph, sub_id;
    uint64_t owner, number;    /* the KS_STAGED build its runs go under; 0 once ended or reclaimed */
    struct store_dict_lob lob; /* the database copy of the row's large value, kept while the row waits */
    uint32_t used;
    uint16_t keyspace;
    bool packed, open;
};
static_assert(sizeof(struct build) <= STORE_BUILD_BYTES);
/* The slab: block, followed by value bytes. */
enum : uint32_t { BLOCK_BYTES = sizeof(struct fmt_block), VALUE_ROOM = MEM_SLAB_BYTES - BLOCK_BYTES };
static_assert(VALUE_ROOM >= STORE_DVAL_MAX);

void store_tree_emit(struct store_tree_build *builder, void (*emit)(void *, const struct fmt_inner_cell *), void *ctx)
{
    struct build *build = (struct build *)builder->opaque;
    build->bld.emit = emit;
    build->bld.emit_ctx = ctx;
}

static struct fmt_block *block_of(const struct build *build)
{
    return build->slab.ptr;
}

static cn_status wait_of(const struct build *build, cn_status status, struct sch_wait_desc *wait)
{
    if (status == CN_WAIT) *wait = build->bld.wait;
    return status;
}

cn_status store_tree_child(struct store_tree_build *builder, struct sch_wait_desc *wait, struct fmt_inner_cell cell)
{
    struct build *build = (struct build *)builder->opaque;
    return wait_of(build, bt_build_child(&build->bld, cell), wait);
}

/* For like scalars, the key order is the signed, float or binary text order, so canonical numeric keys are built only
 * for the two endpoints. NaNs and other types use single rows. */
cn_status store_bounds(const void *ctx, const struct fmt_value_ref *v, uint32_t *n, struct fmt_summary *out)
{
    uint32_t lo = 0, hi = 0, used = 0;
    int64_t imin = 0, imax = 0;
    double fmin = 0, fmax = 0;
    cn_slice smin = {0}, smax = {0};
    for (; used < *n && v[used].tag == v->tag; used++) {
        cn_slice body = v[used].body;
        if (v->tag == FMT_TAG_INTEGER && body.len == 8) {
            int64_t i;
            memcpy(&i, body.ptr, 8);
            if (!used || i < imin) {
                imin = i;
                lo = used;
            }
            if (!used || i > imax) {
                imax = i;
                hi = used;
            }
        } else if (v->tag == FMT_TAG_FLOAT && body.len == 8) {
            double f;
            memcpy(&f, body.ptr, 8);
            if (f != f) break;
            if (!used || f < fmin) {
                fmin = f;
                lo = used;
            }
            if (!used || f > fmax) {
                fmax = f;
                hi = used;
            }
        } else if (v->tag == FMT_TAG_STRING) {
            base_cursor cur = {body.ptr, body.ptr + body.len};
            uint64_t len;
            if (!base_rd_leb128(&cur, &len) || len != (uint64_t)(cur.end - cur.p)) return CN_ERR_CORRUPT_PAGE;
            cn_slice text = {cur.p, len};
            if (!used || store_key_cmp(text, smin) < 0) {
                smin = text;
                lo = used;
            }
            if (!used || store_key_cmp(text, smax) > 0) {
                smax = text;
                hi = used;
            }
        } else
            break;
    }
    *n = used ? used : 1;
    CN_TRY(store_row_summary(ctx, &v[lo], out));
    if (hi != lo) {
        struct fmt_summary upper;
        CN_TRY(store_row_summary(ctx, &v[hi], &upper));
        out->max = upper.max;
    }
    return CN_OK;
}

/* Hands the gathered block to the builder; the block stays until it is taken whole. */
static cn_status block_flush(struct build *build, struct sch_wait_desc *wait)
{
    struct fmt_block *block = block_of(build);
    if (block->n_rows == 0) return CN_OK;
    bt_bounds_fn *bounds = fmt_keyspace(build->keyspace)->summary == 1 ? store_bounds : nullptr;
    CN_TRY(wait_of(build, bt_build_packed(&build->bld, block, bounds, txn_env(build->txn), false), wait));
    block->n_rows = 0;
    build->used = 0;
    return CN_OK;
}

static void build_release(struct build *build)
{
    if (!build->open) return;
    if (build->lob.writer.started) lob_write_abort(&build->lob.writer);
    bt_build_abort(&build->bld);
    if (build->slab.ptr != nullptr) mem_slab_put(build->ctx->runtime, build->ctx->account, build->slab);
    build->slab.ptr = nullptr;
    build->open = false;
}

cn_status store_tree_build_abort(struct store_tree_build *builder, struct sch_wait_desc *wait)
{
    struct build *build = (struct build *)builder->opaque;
    build_release(build);
    if (build->number == 0) return CN_OK;
    // Each reclaim step opens its own edit, whose record is too large for the stack.
    static_assert(sizeof(struct sm_edit) <= MEM_SLAB_BYTES);
    mem_slab slab;
    CN_TRY(mem_slab_get(build->ctx->runtime, build->ctx->account, &slab));
    const struct txn_env *env = txn_env(build->txn);
    cn_status status = CN_OK;
    for (bool done = false; status == CN_OK && !done;)
        status = bt_meta_reclaim_build_step(env->meta, env->sm, slab.ptr, build->owner, build->number, 64, wait, &done);
    mem_slab_put(build->ctx->runtime, build->ctx->account, slab);
    if (status == CN_OK) build->number = 0;
    return status;
}

cn_status store_tree_build_open(struct txn *txn, uint16_t keyspace, uint64_t graph, uint64_t sub_id,
                                struct store_tree_build *builder)
{
    const struct fmt_keyspace_info *info = fmt_keyspace(keyspace);
    if (info == nullptr || info->ks_class == FMT_KS_CLASS_M || (sub_id != 0) != info->per_index ||
        (store_base_prefix(keyspace) == 2 && graph != 0))
        return CN_ERR_ARGUMENT;
    struct store_stmt *stmt = *txn_stmt_state(txn);
    if (stmt == nullptr) return CN_ERR_MISUSE;
    const struct txn_env *env = txn_env(txn);
    // One staging owner holds every tree of the transaction, so its commit publishes them in one edit.
    uint64_t owner = 0, n_trees = 0;
    txn_tree_fn *tree_fn = nullptr;
    void *tree_ctx = nullptr;
    txn_publish_get(txn, &owner, &n_trees, &tree_fn, &tree_ctx);
    if (owner == 0) {
        owner = txn_counter_next(((struct store *)env->store)->mgr, FMT_SEQ_STAGING_OWNER);
        CN_TRY(txn_publish_set(txn, owner, 0, nullptr, nullptr));
    }
    uint64_t number = txn_counter_next(((struct store *)env->store)->mgr, FMT_SEQ_STAGING_OWNER);
    return store_build_begin(txn, stmt->ctx, keyspace, graph, sub_id, owner, number, builder);
}

cn_status store_build_begin(struct txn *txn, const struct run_ctx *ctx, uint16_t keyspace, uint64_t graph,
                            uint64_t sub_id, uint64_t owner, uint64_t number, struct store_tree_build *builder)
{
    const struct txn_env *env = txn_env(txn);
    const struct fmt_keyspace_info *info = fmt_keyspace(keyspace);
    struct build *build = (struct build *)builder->opaque;
    *build = (struct build){.txn = txn, .ctx = ctx, .graph = graph, .sub_id = sub_id, .keyspace = keyspace};
    build->packed = info->leaf_kind == FMT_PAGE_LEAF_PACKED;
    if (build->packed) {
        CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &build->slab));
        build->open = true;
        struct fmt_block *block = block_of(build);
        block->n_rows = 0;
        block->keyspace = keyspace;
        block->arity = info->arity;
        block->key_cols = info->key_cols;
        block->has_value = info->has_value;
    }
    struct store_key dir;
    store_key_treedir(&dir, keyspace, graph, sub_id);
    cn_status status = bt_build_begin(&build->bld, ctx, env->meta, env->sm, owner, keyspace, info->leaf_kind,
                                      info->arity, info->key_cols, base_crc32c(0, dir.b, dir.len), false);
    build->open = true;
    if (status != CN_OK) {
        build_release(build);
        return status;
    }
    // A build of its own under the owner, so an abort frees its runs and leaves the other trees of the transaction.
    build->owner = owner;
    build->number = build->bld.build = number;
    return CN_OK;
}

/* The base prefix of the key must be the tag, graph and index of the build. */
static bool prefix_ok(const struct build *build, cn_slice key)
{
    struct store_key want;
    store_key_prefix(&want, build->keyspace, build->graph, build->sub_id);
    return key.len > want.len && memcmp(key.ptr, want.b, want.len) == 0;
}

/* Puts one packed row into the block: its key columns, then its other columns and value, as store_iter_next_rows gives
 * them. */
static cn_status block_row(struct build *build, cn_slice rest, cn_slice value, bool value_is_lob)
{
    const struct fmt_keyspace_info *info = fmt_keyspace(build->keyspace);
    struct fmt_block *block = block_of(build);
    const uint32_t row = block->n_rows, extra = (uint32_t)(info->arity - info->key_cols) * 8;
    uint32_t pos = 0;
    for (uint32_t col = 0; col < info->key_cols; col++) {
        const uint32_t width = store_col_bytes(build->keyspace, col);
        if (rest.len < pos + width) return CN_ERR_ARGUMENT;
        uint64_t val = 0;
        for (uint32_t i = 0; i < width; i++) val = val << 8 | rest.ptr[pos + i];
        block->columns[col][row] = val;
        pos += width;
    }
    if (pos != rest.len || value.len < extra || (info->has_value ? value.len == extra : value.len != extra))
        return CN_ERR_ARGUMENT;
    for (uint32_t col = info->key_cols; col < info->arity; col++)
        block->columns[col][row] = base_le64(value.ptr + (col - info->key_cols) * 8);
    if (info->has_value) {
        uint8_t *bytes = (uint8_t *)build->slab.ptr + BLOCK_BYTES + build->used;
        const uint32_t len = (uint32_t)value.len - extra;
        memcpy(bytes, value.ptr + extra, len);
        build->used += len;
        block->values[row] = value_is_lob ? (struct fmt_value_ref){.body = {bytes, len}, .tag = FMT_TAG_LOB_REF}
                                          : (struct fmt_value_ref){.body = {bytes + 1, len - 1}, .tag = bytes[0]};
    }
    block->n_rows++;
    return CN_OK;
}

/* Copies the temp large value at src into the database under the build, and resumes after a wait. */
static cn_status lob_copy(struct build *build, const lob_loc *src, struct sch_wait_desc *wait)
{
    const struct txn_env *env = txn_env(build->txn);
    struct store_dict_lob *lob = &build->lob;
    if (!lob->writer.started && lob->pos == 0) {
        const struct lob_target target = {.ctx = build->ctx, .meta = env->meta, .sm = env->sm, .owner = build->owner};
        CN_TRY(lob_write_begin(&lob->writer, &target, src->lob.inner_tag));
        lob->writer.build = build->number;
    }
    uint8_t chunk[1024];
    cn_status status = CN_OK;
    while (status == CN_OK && lob->pos < src->lob.len) {
        uint32_t n = 0;
        status = lob_read(env->pool, env->sm, src, lob->pos, chunk, sizeof chunk, &n);
        if (status == CN_OK) status = lob_write(&lob->writer, (cn_slice){chunk, n});
        if (status == CN_OK) lob->pos += n;
    }
    if (status == CN_OK) status = lob_write_end(&lob->writer, &lob->loc);
    if (status == CN_WAIT) *wait = lob->writer.wait;
    if (status == CN_OK) lob->ended = true;
    return status;
}

static cn_status row_add(struct build *build, struct sch_wait_desc *wait, cn_slice key, cn_slice value,
                         bool value_is_lob)
{
    const uint32_t prefix = store_base_prefix(build->keyspace);
    const cn_slice rest = {key.ptr + prefix, key.len - prefix};
    if (!build->packed) {
        uint8_t base[FMT_KEY_MAX];
        const uint32_t len = store_base_key(build->keyspace, false, rest, base);
        return wait_of(build, bt_build_add(&build->bld, (cn_slice){base, len}, value, value_is_lob), wait);
    }
    // A full block goes to the builder first, so after a wait there this row is left to the repeated call.
    if (block_of(build)->n_rows == FMT_BLOCK_ROWS_MAX || value.len > VALUE_ROOM - build->used)
        CN_TRY(block_flush(build, wait));
    return block_row(build, rest, value, value_is_lob);
}

cn_status store_tree_build_add(struct store_tree_build *builder, struct sch_wait_desc *wait, cn_slice key,
                               cn_slice value, bool value_is_lob)
{
    struct build *build = (struct build *)builder->opaque;
    if (!build->open || !prefix_ok(build, key) || value.len > STORE_DVAL_MAX - 1) return CN_ERR_ARGUMENT;
    if (!value_is_lob) return row_add(build, wait, key, value, false);
    const struct fmt_keyspace_info *info = fmt_keyspace(build->keyspace);
    const uint32_t extra = build->packed ? (uint32_t)(info->arity - info->key_cols) * 8 : 0;
    lob_loc src;
    if ((build->packed && !info->has_value) || value.len != extra + sizeof src) return CN_ERR_ARGUMENT;
    memcpy(&src, value.ptr + extra, sizeof src);
    if (!build->lob.ended) {
        const cn_status copied = lob_copy(build, &src, wait);
        if (copied == CN_WAIT) return copied;
        if (copied != CN_OK) {
            if (build->lob.writer.started) lob_write_abort(&build->lob.writer);
            build->lob = (struct store_dict_lob){0};
            return copied;
        }
    }
    uint8_t row[STORE_DVAL_MAX];
    base_wcursor out = {row + extra, row + sizeof row};
    memcpy(row, value.ptr, extra);
    if (!fmt_lob_encode(&build->lob.loc.lob, &out)) return CN_ERR_ARGUMENT;
    const cn_status status = row_add(build, wait, key, (cn_slice){row, (uint64_t)(out.p - row)}, true);
    // The copy is kept for the call that is repeated after a wait, and belongs to the tree once the row is in.
    if (status != CN_WAIT) build->lob = (struct store_dict_lob){0};
    return status;
}

cn_status store_tree_build_end(struct store_tree_build *builder, struct sch_wait_desc *wait, struct store_tree_ref *out)
{
    struct build *build = (struct build *)builder->opaque;
    if (!build->open) return CN_ERR_ARGUMENT;
    if (build->packed) CN_TRY(block_flush(build, wait));
    bt_tree tree;
    CN_TRY(wait_of(build, bt_build_end(&build->bld, &tree), wait));
    *out = (struct store_tree_ref){.keyspace = build->keyspace, .graph = build->graph, .sub_id = build->sub_id};
    out->ref = tree.ref;
    out->ref.n_pages = atomic_load_explicit(&tree.n_pages, memory_order_relaxed);
    out->ref.n_entries = atomic_load_explicit(&tree.n_entries, memory_order_relaxed);
    build_release(build);
    build->number = 0;
    return CN_OK;
}

static cn_status publish_tree(void *ctx, uint64_t nth, uint16_t *tag, uint64_t *graph, uint64_t *index,
                              struct fmt_tree_ref *ref)
{
    const struct store_tree_ref *refs = ctx;
    *tag = refs[nth].keyspace;
    *graph = refs[nth].graph;
    *index = refs[nth].sub_id;
    *ref = refs[nth].ref;
    return CN_OK;
}

cn_status store_tree_publish(struct txn *txn, const struct store_tree_ref *refs, uint64_t n)
{
    uint64_t owner = 0, n_trees = 0;
    txn_tree_fn *tree_fn = nullptr;
    void *tree_ctx = nullptr;
    txn_publish_get(txn, &owner, &n_trees, &tree_fn, &tree_ctx);
    // Only trees that this transaction built are published, under its owner.
    if (n == 0 || refs == nullptr || owner == 0) return CN_ERR_ARGUMENT;
    return txn_publish_set(txn, owner, n, publish_tree, (void *)refs);
}
