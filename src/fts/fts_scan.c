/* The elements an index covers, walked at the transaction's view; shared by the full-text and vector builds. */
#include "fts.h"

/* The range [tag ids, tag ids 0xFF...) of one keyspace prefix: every key with more columns after ids. */
static void range_of(uint8_t low[FTS_SCAN_KEY_MAX], uint8_t high[FTS_SCAN_KEY_MAX + 9], uint16_t keyspace,
                     const uint64_t *ids, uint32_t n, cn_slice *low_s, cn_slice *high_s)
{
    base_wcursor cur = {low, low + FTS_SCAN_KEY_MAX};
    CN_ASSERT(base_wr_u8(&cur, (uint8_t)(keyspace >> 8)) && base_wr_u8(&cur, (uint8_t)keyspace));
    for (uint32_t i = 0; i < n; i++) CN_ASSERT(base_wr_u64be(&cur, ids[i]));
    const size_t len = (size_t)(cur.p - low);
    memcpy(high, low, len);
    memset(high + len, 0xFF, 9);
    *low_s = (cn_slice){low, len};
    *high_s = (cn_slice){high, len + 9};
}

static uint64_t u64_at(cn_slice key, size_t from_end)
{
    uint64_t value = 0;
    for (size_t i = key.len - from_end; i < key.len - from_end + 8; i++) value = value << 8 | key.ptr[i];
    return value;
}

cn_status fts_owners_open(struct fts_owners *walk, struct txn *txn, const struct run_ctx *ctx,
                          const struct cat_index *index)
{
    memset(walk, 0, sizeof *walk);
    walk->txn = txn;
    walk->ctx = ctx;
    walk->graph = index->graph;
    walk->type = index->label;
    walk->rels = index->element == CAT_ELEM_REL;
    uint8_t low[FTS_SCAN_KEY_MAX], high[FTS_SCAN_KEY_MAX + 9];
    cn_slice low_s, high_s;
    const uint16_t keyspace = walk->rels ? FMT_KS_RTYPE : FMT_KS_LABEL;
    range_of(low, high, keyspace, (const uint64_t[]){index->graph, index->label}, 2, &low_s, &high_s);
    CN_TRY(store_iter_open(&walk->outer, txn, ctx, keyspace, index->graph, 0, low_s, high_s, nullptr));
    walk->outer_open = true;
    return CN_OK;
}

/* The relationships of one source and the index's type, from KS_OUT, which also gives their target. */
static cn_status inner_open(struct fts_owners *walk, uint64_t src)
{
    uint8_t low[FTS_SCAN_KEY_MAX], high[FTS_SCAN_KEY_MAX + 9];
    cn_slice low_s, high_s;
    range_of(low, high, FMT_KS_OUT, (const uint64_t[]){walk->graph, src, walk->type}, 3, &low_s, &high_s);
    CN_TRY(store_iter_open(&walk->inner, walk->txn, walk->ctx, FMT_KS_OUT, walk->graph, 0, low_s, high_s, nullptr));
    walk->inner_open = true;
    walk->inner_rows = nullptr;
    walk->inner_row = 0;
    walk->src = src;
    walk->have_src = true;
    return CN_OK;
}

cn_status fts_owners_next(struct fts_owners *walk, struct store_owner *out)
{
    for (;;) {
        if (walk->inner_open) {
            if (walk->inner_rows != nullptr && walk->inner_row < walk->inner_rows->n) {
                const cn_slice key = walk->inner_rows->row[walk->inner_row++].key;
                *out = (struct store_owner){.kind = FMT_TAG_RELATIONSHIP,
                                            .graph = walk->graph,
                                            .node = walk->src,
                                            .type = walk->type,
                                            .dst = u64_at(key, 16),
                                            .rel_id = u64_at(key, 8)};
                return CN_OK;
            }
            const cn_status status = store_iter_next_rows(&walk->inner, &walk->inner_rows);
            walk->inner_row = 0;
            if (status != CN_EOF) {
                CN_TRY(status);
                continue;
            }
            store_iter_close(&walk->inner);
            walk->inner_open = false;
        }
        if (walk->rows == nullptr || walk->row == walk->rows->n) {
            CN_TRY(store_iter_next_rows(&walk->outer, &walk->rows));
            walk->row = 0;
            continue;
        }
        const cn_slice key = walk->rows->row[walk->row++].key;
        if (!walk->rels) {
            *out = (struct store_owner){.kind = FMT_TAG_NODE, .graph = walk->graph, .node = u64_at(key, 8)};
            return CN_OK;
        }
        // KS_RTYPE holds (src, rel_id): one KS_OUT range per source gives every relationship of it.
        const uint64_t src = u64_at(key, 16);
        if (!walk->have_src || src != walk->src) CN_TRY(inner_open(walk, src));
    }
}

void fts_owners_close(struct fts_owners *walk)
{
    if (walk->inner_open) store_iter_close(&walk->inner);
    if (walk->outer_open) store_iter_close(&walk->outer);
    walk->inner_open = walk->outer_open = false;
}
