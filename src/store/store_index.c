#include <string.h>

#include "mem.h"
#include "store_internal.h"

enum : uint32_t { SEARCH_FLUSH_SLABS = 8 };

/* Filled before workers start, read only afterwards. */
static const struct store_index_ops *kinds[STORE_INDEX_KINDS];

cn_status store_index_ops_set(uint8_t index_kind, const struct store_index_ops *ops)
{
    if (index_kind >= STORE_INDEX_KINDS || ops == nullptr || kinds[index_kind] != nullptr) return CN_ERR_ARGUMENT;
    kinds[index_kind] = ops;
    return CN_OK;
}

const struct store_index_ops *store_index_ops(uint8_t index_kind)
{
    return kinds[index_kind];
}

cn_status store_stmt_open(struct txn *txn, const struct run_ctx *ctx)
{
    void **slot = txn_stmt_state(txn);
    if (*slot != nullptr) return CN_OK;
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    struct store_stmt *stmt = slab.ptr;
    *stmt = (struct store_stmt){.runtime = ctx->runtime, .slab = slab, .account = ctx->account, .ctx = ctx};
    *slot = stmt;
    return CN_OK;
}

void store_stmt_count_into(struct txn *txn, _Atomic(uint64_t) *counts)
{
    struct store_stmt *stmt = *txn_stmt_state(txn);
    if (stmt != nullptr) stmt->counts = counts;
}

/* Whether the slab holds n entries and n_searches descriptors. */
static bool stmt_fits(uint64_t n, uint64_t n_searches)
{
    return sizeof(struct store_stmt) + n * sizeof(struct store_stmt_index) + n_searches * sizeof(struct store_search) <=
           MEM_SLAB_BYTES;
}

cn_status store_index_register(struct txn *txn, const struct run_ctx *ctx, uint8_t index_kind,
                               const struct cat_index *index)
{
    if (index_kind >= STORE_INDEX_KINDS || kinds[index_kind] == nullptr) return CN_ERR_ARGUMENT;
    CN_TRY(store_stmt_open(txn, ctx));
    struct store_stmt *stmt = *txn_stmt_state(txn);
    for (uint32_t i = 0; i < stmt->n; i++)
        if (stmt->entries[i].id == index->id && stmt->entries[i].kind == index_kind) {
            stmt->entries[i].index = index;
            return CN_OK;
        }
    if (!stmt_fits(stmt->n + 1, stmt->n_searches)) return CN_ERR_MEMORY_LIMIT;
    struct store_stmt_index *ent = &stmt->entries[stmt->n++];
    memset(ent, 0, sizeof *ent);
    ent->index = index;
    ent->id = index->id;
    ent->kind = index_kind;
    return CN_OK;
}

cn_status store_search_register(struct txn *txn, const struct run_ctx *ctx, uint64_t graph)
{
    CN_TRY(store_stmt_open(txn, ctx));
    struct store_stmt *stmt = *txn_stmt_state(txn);
    if (stmt->searched) return CN_OK;
    struct store_search *end = (struct store_search *)(void *)((uint8_t *)stmt + MEM_SLAB_BYTES);
    struct store_cat_cursor cur;
    struct cat_entry entry;
    store_constraints_open(txn, graph, &cur);
    cn_status status;
    while ((status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        if (entry.kind != CAT_FT_INDEX && entry.kind != CAT_VEC_INDEX) continue;
        if (!stmt_fits(stmt->n + 1, stmt->n_searches + 1)) return CN_ERR_MEMORY_LIMIT;
        struct store_search *def = end - ++stmt->n_searches;
        def->entry = entry;
        CN_TRY(store_cat_index_decode(&def->entry, &def->index));
        CN_TRY(store_index_register(txn, ctx, def->index.index_kind, &def->index));
    }
    if (status != CN_EOF) return status;
    stmt->searched = true;
    // A slab per index for its state, and the flush's sorter with its streams, beside what the caller holds.
    if (stmt->n_searches != 0)
        mem_grant_fill(ctx->runtime, ctx->account,
                       mem_used_of(ctx->runtime, ctx->account) + stmt->n_searches + SEARCH_FLUSH_SLABS);
    return CN_OK;
}

void store_stmt_clear(void *store, void *state)
{
    struct store_stmt *stmt = state;
    if (stmt->ticket != 0) store_intern_cancel(store, stmt->ticket);
    lob_write_abort(&stmt->lob.writer);
    tmp_stream_drop(&stmt->deferred);
    for (uint32_t i = 0; i < stmt->n; i++) kinds[stmt->entries[i].kind]->stmt_drop(&stmt->entries[i].state);
    mem_runtime *runtime = stmt->runtime;
    const mem_account account = stmt->account;
    const mem_slab slab = stmt->slab;
    const uint64_t staged = stmt->lob.installed ? 0 : stmt->lob.owner;
    const struct txn_env *env = txn_mgr_env(((struct store *)store)->mgr);
    // The state has ended: its slab holds the edit, so no grant can refuse it.
    if (staged != 0) bt_meta_reclaim_all(env->meta, env->sm, slab.ptr, staged);
    mem_slab_put(runtime, account, slab);
}

cn_status store_index_flush(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                            const struct run_ctx *ctx)
{
    struct store_stmt *stmt = *txn_stmt_state(txn);
    if (stmt == nullptr) return CN_OK;
    // The resume point is the entry being flushed, kept in the first word of the caller's state.
    uint32_t *pos = (uint32_t *)wst->opaque;
    for (; *pos < stmt->n; ++*pos) {
        struct store_stmt_index *ent = &stmt->entries[*pos];
        for (bool done = false; !done;)
            CN_TRY(kinds[ent->kind]->flush_step(txn, ent->index, &ent->state, ctx, &ent->ws, wait, &done));
    }
    // A statement flushes again after more writes (at an Eager barrier, then at its end), so the next flush starts
    // over.
    *pos = 0;
    return CN_OK;
}
