#include "exec_internal.h"

/* The statement's adjacency sets: one slab of them, taken at the first build and kept until the statement closes. */
enum : uint32_t { SETS_MAX = MEM_SLAB_BYTES / sizeof(struct exec_adj), CHUNK = 64 };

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

struct fill {
    struct exec_adj *adj;
    struct exec_adj_entry entries[CHUNK];
    struct exec_adj_span spans[CHUNK];
    uint64_t total;      /* entries taken so far */
    uint64_t span_first; /* the node of spans[0] */
    uint32_t n_entries, n_spans;
};

static cn_status entries_flush(struct fill *fill)
{
    const uint32_t held = fill->n_entries;
    fill->n_entries = 0;
    return held == 0 ? CN_OK : pc_array_write_run(&fill->adj->entries, fill->total - held, held, fill->entries);
}

static cn_status spans_flush(struct fill *fill)
{
    const uint32_t held = fill->n_spans;
    fill->n_spans = 0;
    return held == 0 ? CN_OK : pc_array_write_run(&fill->adj->spans, fill->span_first, held, fill->spans);
}

/* The held relationships of a block go to the entry array as they come; a node's span starts at its first one. Spans
 * of consecutive nodes are written together. */
static cn_status fill_block(struct fill *fill, const struct fmt_block *block)
{
    const uint64_t *near = block->columns[0], *type = block->columns[1];
    for (uint32_t i = 0; i < block->n_rows; i++) {
        if (!type_held(fill->adj, type[i])) continue;
        const bool first = fill->total == 0;
        if (first || near[i] != fill->adj->last) {
            if (fill->n_spans == CHUNK || (!first && near[i] != fill->adj->last + 1)) CN_TRY(spans_flush(fill));
            if (fill->n_spans == 0) fill->span_first = near[i];
            fill->spans[fill->n_spans++] = (struct exec_adj_span){fill->total, 0};
            fill->adj->last = near[i];
        }
        fill->spans[fill->n_spans - 1].count++;
        fill->entries[fill->n_entries++] = (struct exec_adj_entry){type[i], block->columns[2][i], block->columns[3][i]};
        fill->total++;
        if (fill->n_entries == CHUNK) CN_TRY(entries_flush(fill));
    }
    return CN_OK;
}

/* One ordered scan of the side's keyspace, a decoded block at a time. */
static cn_status set_fill(struct exec_ctx *ctx, struct exec_adj *adj, struct store_iter *iter, struct fmt_block *block)
{
    struct fill fill = {.adj = adj};
    uint8_t low[EXEC_KEY_HEAD];
    const uint16_t tag = adj->side == 0 ? FMT_KS_OUT : FMT_KS_IN;
    const uint32_t len = exec_key_make(low, tag, adj->graph, nullptr, 0);
    CN_TRY(store_iter_open(iter, ctx->txn, &ctx->run, tag, adj->graph, 0, (cn_slice){low, len}, (cn_slice){low, 0},
                           nullptr));
    cn_status status = CN_OK;
    while (status == CN_OK) {
        if (ctx->run.cancel != nullptr && atomic_load(ctx->run.cancel) != 0) {
            status = CN_ERR_CANCELLED;
            break;
        }
        status = store_iter_next_block(iter, block);
        if (status == CN_OK && (block->key_cols != 4 || block->n_rows > FMT_BLOCK_ROWS_MAX))
            status = CN_ERR_CORRUPT_PAGE;
        if (status == CN_OK) status = fill_block(&fill, block);
    }
    store_iter_close(iter);
    if (status != CN_EOF) return status;
    CN_TRY(entries_flush(&fill));
    CN_TRY(spans_flush(&fill));
    adj->any = fill.total != 0;
    return CN_OK;
}

cn_status exec_adj_get(struct exec_ctx *ctx, uint64_t graph, uint32_t side, const uint64_t *types, uint32_t n_types,
                       struct store_iter *iter, struct fmt_block *block, struct exec_adj **out)
{
    mem_slab *home = exec_stmt_adj(ctx);
    *out = nullptr;
    if (n_types > EXEC_ADJ_TYPES) n_types = 0;
    if (home->ptr == nullptr) {
        if (iter == nullptr) return CN_OK;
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
    if (idx == SETS_MAX || iter == nullptr) return CN_OK;
    struct exec_adj *adj = &sets[idx];
    *adj = (struct exec_adj){.graph = graph, .side = (uint8_t)side, .n_types = n_types};
    for (uint32_t i = 0; i < n_types; i++) adj->types[i] = types[i];
    CN_TRY(pc_array_open(&adj->spans, &ctx->run, sizeof(struct exec_adj_span), PC_HINT_GROW));
    cn_status status = pc_array_open(&adj->entries, &ctx->run, sizeof(struct exec_adj_entry), PC_HINT_GROW);
    if (status == CN_OK) {
        status = set_fill(ctx, adj, iter, block);
        if (status != CN_OK) pc_array_close(&adj->entries);
    }
    if (status != CN_OK) {
        pc_array_close(&adj->spans);
        memset(adj, 0, sizeof *adj);
        return status;
    }
    adj->built = 1;
    *out = adj;
    return CN_OK;
}

cn_status exec_adj_span_of(struct exec_adj *adj, uint64_t node, struct exec_adj_span *span)
{
    *span = (struct exec_adj_span){0};
    return adj->any && node <= adj->last ? pc_array_get(&adj->spans, node, span) : CN_OK;
}

cn_status exec_adj_seek(struct exec_adj *adj, const struct exec_adj_span *span, uint64_t type, uint64_t far_node,
                        uint64_t *pos)
{
    uint64_t low = 0, high = span->count;
    while (low < high) {
        const uint64_t mid = low + (high - low) / 2;
        struct exec_adj_entry entry;
        CN_TRY(pc_array_get(&adj->entries, span->start + mid, &entry));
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
        pc_array_close(&sets[idx].spans);
        pc_array_close(&sets[idx].entries);
    }
    mem_slab_put(ctx->run.runtime, ctx->run.account, *home);
    *home = (mem_slab){0};
}
