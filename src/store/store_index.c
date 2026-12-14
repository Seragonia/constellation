#include <string.h>

#include "mem.h"
#include "store_internal.h"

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
    if (stmt->n == STORE_STMT_INDEXES) return CN_ERR_MEMORY_LIMIT;
    struct store_stmt_index *ent = &stmt->entries[stmt->n++];
    memset(ent, 0, sizeof *ent);
    ent->index = index;
    ent->id = index->id;
    ent->kind = index_kind;
    return CN_OK;
}

void store_stmt_clear(void *store, void *state)
{
    struct store_stmt *stmt = state;
    if (stmt->ticket != 0) store_intern_cancel(store, stmt->ticket);
    lob_write_abort(&stmt->lob.writer);
    tmp_stream_drop(&stmt->deferred);
    for (uint32_t i = 0; i < stmt->n; i++) kinds[stmt->entries[i].kind]->stmt_drop(&stmt->entries[i].state);
    mem_slab_put(stmt->runtime, stmt->account, stmt->slab);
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
    // A statement flushes again after more writes (an Eager barrier, then its end): the next flush starts over.
    *pos = 0;
    return CN_OK;
}
