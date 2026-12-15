#include "exec_internal.h"

cn_status exec_adj_key(cn_slice key)
{
    if (key.len != EXEC_KEY_HEAD + 32) return CN_ERR_CORRUPT_PAGE;
    for (uint32_t i = 0; i < 4; i++)
        if (!exec_id_valid(exec_key_col(key.ptr, i))) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

cn_status exec_adj_block(struct exec_ctx *ctx, struct store_iter *iter, struct fmt_block *block)
{
    if (ctx->run.cancel && atomic_load(ctx->run.cancel)) return CN_ERR_CANCELLED;
    CN_TRY(store_iter_next_block(iter, block));
    if (block->key_cols != 4 || block->has_value || !block->n_rows || block->n_rows > FMT_BLOCK_ROWS_MAX)
        return CN_ERR_CORRUPT_PAGE;
    for (uint32_t col = 0; col < 4; col++)
        if (!exec_ids_valid(block->columns[col], block->n_rows)) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

/* The statement's adjacency sets: one slab of them, taken at the first build and kept until the statement closes. */
enum : uint32_t { SETS_MAX = MEM_SLAB_BYTES / sizeof(struct exec_adj) };

static bool set_is(const struct exec_adj *adj, uint64_t graph, uint32_t side, const uint64_t *types, uint32_t n_types)
{
    if (adj->graph != graph || adj->side != side || adj->n_types != n_types) return false;
    for (uint32_t i = 0; i < n_types; i++)
        if (adj->types[i] != types[i]) return false;
    return true;
}

static bool type_held(const struct exec_adj *adj, uint64_t type)
{
    for (uint32_t i = 0; i < adj->n_types; i++)
        if (adj->types[i] == type) return true;
    return adj->n_types == 0;
}

cn_status exec_adj_get(struct exec_ctx *ctx, uint64_t graph, uint32_t side, const uint64_t *types, uint32_t n_types,
                       bool build, struct exec_adj **out)
{
    mem_slab *home = exec_stmt_adj(ctx);
    *out = nullptr;
    if (n_types > EXEC_ADJ_TYPES) n_types = 0;
    if (home->ptr == nullptr) {
        if (!build) return CN_OK;
        cn_status status = mem_slab_get(ctx->run.runtime, ctx->run.account, home);
        if (status == CN_ERR_NO_GRANT && mem_grant_grow(ctx->run.runtime, ctx->run.account, 1))
            status = mem_slab_get(ctx->run.runtime, ctx->run.account, home);
        if (status == CN_ERR_NO_GRANT) return CN_OK;
        CN_TRY(status);
        memset(home->ptr, 0, MEM_SLAB_BYTES);
    }
    struct exec_adj *sets = home->ptr;
    uint32_t idx = 0;
    while (idx < SETS_MAX && sets[idx].built) {
        if (set_is(&sets[idx], graph, side, types, n_types)) {
            *out = &sets[idx];
            return CN_OK;
        }
        idx++;
    }
    if (!build || idx == SETS_MAX) return CN_OK;
    struct exec_adj *adj = &sets[idx];
    *adj = (struct exec_adj){.graph = graph, .side = (uint8_t)side, .n_types = n_types};
    for (uint32_t i = 0; i < n_types; i++) adj->types[i] = types[i];
    CN_TRY(pc_array_open(&adj->spans, &ctx->run, sizeof(struct exec_adj_span), PC_HINT_GROW));
    cn_status status = pc_array_open(&adj->entries, &ctx->run, sizeof(struct exec_adj_entry), PC_HINT_GROW);
    if (status != CN_OK) pc_array_close(&adj->spans);
    CN_TRY(status);
    adj->built = 1;
    *out = adj;
    return CN_OK;
}

static cn_status span_save(struct exec_adj *adj, uint64_t node, const struct exec_adj_span *span)
{
    const struct exec_adj_span saved = {span->start + 1, span->count};
    return pc_array_set(&adj->spans, node, &saved);
}

/* Reads node's range and keeps the sources that end in its last block with it. Node 0 reads every source, for as long
 * as the entries stay in memory. */
static cn_status spans_read(struct exec_ctx *ctx, struct exec_adj *adj, uint64_t node, struct store_iter *iter,
                            struct fmt_block *block)
{
    struct exec_adj_span cur = {pc_array_size(&adj->entries), 0};
    uint64_t at = node;
    bool saved = !node;
    for (bool done = false; !done;) {
        cn_status status = exec_adj_block(ctx, iter, block);
        if (status == CN_EOF) {
            adj->full |= !node;
            return saved ? CN_OK : span_save(adj, at, &cur);
        }
        CN_TRY(status);
        struct exec_adj_entry entries[FMT_BLOCK_ROWS_MAX];
        for (uint32_t row = 0; row < block->n_rows;) {
            const uint64_t near = block->columns[0][row];
            if (near != at) {
                if (!saved) CN_TRY(span_save(adj, at, &cur));
                done |= at == node;
                at = near;
                CN_TRY(pc_array_get(&adj->spans, at, &cur));
                saved = cur.start != 0;
                cur = (struct exec_adj_span){pc_array_size(&adj->entries), 0};
            }
            uint64_t type = 0;
            uint32_t n = 0;
            for (; row < block->n_rows && block->columns[0][row] == near; row++) {
                type = block->columns[1][row];
                if (type_held(adj, type))
                    entries[n++] = (struct exec_adj_entry){type, block->columns[2][row], block->columns[3][row]};
            }
            if (saved) continue;
            if (n) CN_TRY(pc_array_write_run(&adj->entries, cur.start + cur.count, n, entries));
            cur.count += n;
            if (adj->n_types == 1 && type > adj->types[0]) {
                CN_TRY(span_save(adj, at, &cur));
                saved = true;
                done |= at == node;
            }
        }
        done = node ? done : !exec_adj_entries_resident(adj);
    }
    return CN_OK;
}

static int team_slot(struct exec_adj_team *team, const struct exec_adj *adj, uint8_t least)
{
    for (uint32_t i = 0; i < sizeof team->slots / sizeof team->slots[0]; i++)
        if (atomic_load(&team->slots[i].state) >= least &&
            set_is(&team->slots[i].set, adj->graph, adj->side, adj->types, adj->n_types))
            return (int)i;
    return -1;
}

/* Whether this instance is the one that reads the whole set. A slot being taken at this moment counts as a refusal. */
static bool team_take(struct exec_ctx *ctx, const struct exec_adj *adj)
{
    struct exec_adj_team *team = ctx->adj_team;
    if (team == nullptr) return true;
    if (team_slot(team, adj, ADJ_READING) >= 0) return false;
    for (uint32_t i = 0; i < sizeof team->slots / sizeof team->slots[0]; i++) {
        uint8_t state = ADJ_FREE;
        if (atomic_compare_exchange_strong(&team->slots[i].state, &state, ADJ_TAKEN)) {
            team->slots[i].set = *adj;
            atomic_store(&team->slots[i].state, ADJ_READING);
            return true;
        }
        if (state == ADJ_TAKEN ||
            (state >= ADJ_READING && set_is(&team->slots[i].set, adj->graph, adj->side, adj->types, adj->n_types)))
            return false;
    }
    return false;
}

static void team_publish(struct exec_ctx *ctx, struct exec_adj *adj)
{
    struct exec_adj_team *team = ctx->adj_team;
    if (team == nullptr || !adj->full || !exec_adj_entries_resident(adj) || !pc_array_slabs(&adj->spans)) return;
    const int i = team_slot(team, adj, ADJ_READING);
    if (i < 0) return;
    team->slots[i].set.entries = adj->entries;
    team->slots[i].set.spans = adj->spans;
    atomic_store(&team->slots[i].state, ADJ_READY);
}

void exec_adj_borrow(struct exec_ctx *ctx, struct exec_adj *adj)
{
    if (ctx->adj_team == nullptr || adj->full || adj->borrowed) return;
    const int i = team_slot(ctx->adj_team, adj, ADJ_READY);
    if (i < 0) return;
    pc_array_close(&adj->entries);
    pc_array_close(&adj->spans);
    adj->entries = ctx->adj_team->slots[i].set.entries;
    adj->spans = ctx->adj_team->slots[i].set.spans;
    adj->full = adj->borrowed = 1;
}

void exec_adj_return(struct exec_ctx *ctx)
{
    struct exec_adj *sets = exec_stmt_adj(ctx)->ptr;
    ctx->adj_team = nullptr;
    // No set has this many types: the slot is never found again.
    for (uint32_t idx = 0; sets != nullptr && idx < SETS_MAX && sets[idx].built; idx++)
        if (sets[idx].borrowed) sets[idx].n_types = UINT32_MAX;
}

/* A zero start denotes an unseen source. Publish even empty ranges, only after their last block. */
cn_status exec_adj_span_of(struct exec_ctx *ctx, struct exec_adj *adj, uint64_t node, struct store_iter *iter,
                           struct fmt_block *block, struct exec_adj_span *span)
{
    CN_TRY(pc_array_get(&adj->spans, node, span));
    const uint16_t tag = adj->side ? FMT_KS_IN : FMT_KS_OUT;
    while (!span->start && !adj->full) {
        // A seek costs about as much as reading SEEK_ROWS rows in order: past that many seeks, one pass reads the rest.
        enum : uint32_t { SEEK_ROWS = 512 };
        const bool around = exec_adj_entries_resident(adj);
        bool all = false;
        if (around && ++adj->seeks % 64 == 0) {
            struct store_shape shape;
            CN_TRY(store_tree_shape(ctx->txn, tag, adj->graph, 0, &shape));
            all = adj->seeks > shape.entries / SEEK_ROWS && team_take(ctx, adj);
        }
        uint8_t low[EXEC_KEY_HEAD + 16], high[sizeof low];
        const uint64_t cols[] = {node, adj->types[0]};
        const uint32_t len = exec_key_make(low, tag, adj->graph, cols, all ? 0 : 1 + (adj->n_types == 1));
        const uint32_t upper = exec_key_after_prefix(low, around ? EXEC_KEY_HEAD : len, high);
        CN_TRY(store_iter_open(iter, ctx->txn, &ctx->run, tag, adj->graph, 0, (cn_slice){low, len},
                               (cn_slice){high, upper}, nullptr));
        cn_status status = spans_read(ctx, adj, all ? 0 : node, iter, block);
        store_iter_close(iter);
        CN_TRY(status);
        if (all) team_publish(ctx, adj);
        CN_TRY(pc_array_get(&adj->spans, node, span));
    }
    if (span->start) span->start--;
    return CN_OK;
}

cn_status exec_adj_read(struct exec_adj *adj, uint64_t start, uint32_t n, struct exec_adj_entry *out)
{
    return pc_array_read_run(&adj->entries, start, n, out);
}

cn_status exec_adj_seek(struct exec_adj *adj, const struct exec_adj_span *span, uint64_t type, uint64_t far_node,
                        uint64_t *pos)
{
    uint64_t low = 0, high = span->count;
    while (low < high) {
        const uint64_t mid = low + (high - low) / 2;
        struct exec_adj_entry entry;
        CN_TRY(exec_adj_read(adj, span->start + mid, 1, &entry));
        if (entry.type < type || (entry.type == type && entry.far_node < far_node))
            low = mid + 1;
        else
            high = mid;
    }
    *pos = low;
    return CN_OK;
}

void exec_adj_close(struct exec_ctx *ctx)
{
    mem_slab *home = exec_stmt_adj(ctx);
    if (home->ptr == nullptr) return;
    struct exec_adj *sets = home->ptr;
    for (uint32_t idx = 0; idx < SETS_MAX && sets[idx].built; idx++) {
        if (sets[idx].borrowed) continue;
        pc_array_close(&sets[idx].entries);
        pc_array_close(&sets[idx].spans);
    }
    mem_slab_put(ctx->run.runtime, ctx->run.account, *home);
    *home = (mem_slab){0};
}

void exec_adj_cache_close(struct exec_adj_cache *cache)
{
    if (!cache->degrees) return;
    pc_array_close(cache->degrees);
    mem_slab_put(cache->owner.runtime, cache->owner.account, (mem_slab){cache->degrees});
    mem_account_close(cache->owner.runtime, cache->owner.account);
    cache->degrees = nullptr;
}

void exec_adj_evict(struct exec_adj_cache *cache)
{
    if (atomic_exchange(&cache->busy, true)) return;
    exec_adj_cache_close(cache);
    atomic_store(&cache->busy, false);
}
