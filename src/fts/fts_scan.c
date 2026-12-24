/* The elements that an index covers, walked at the transaction's view; shared by the full-text and vector builds. */
#include "fts.h"

/* The rows of keyspace under its first n ids, from the row at ids[n .. n_from) on. */
static cn_status range_open(const struct fts_owners *walk, struct store_iter *iter, uint16_t keyspace,
                            const uint64_t *ids, uint32_t n, uint32_t n_from)
{
    uint8_t low[FTS_SCAN_KEY_MAX], high[FTS_SCAN_KEY_MAX + 9];
    base_wcursor cur = {low, low + sizeof low};
    CN_ASSERT(base_wr_u8(&cur, (uint8_t)(keyspace >> 8)) && base_wr_u8(&cur, (uint8_t)keyspace));
    for (uint32_t i = 0; i < n_from; i++) CN_ASSERT(base_wr_u64be(&cur, ids[i]));
    const size_t len = 2 + 8 * (size_t)n;
    memcpy(high, low, len);
    memset(high + len, 0xFF, 9);
    return store_iter_open(iter, walk->txn, walk->ctx, keyspace, walk->graph, 0, (cn_slice){low, (size_t)(cur.p - low)},
                           (cn_slice){high, len + 9}, nullptr);
}

static uint64_t u64_at(cn_slice key, size_t from_end)
{
    return base_be64(key.ptr + key.len - from_end);
}

/* The next rows of iter, opened if it is not. An error drops the rows of its batch, so it closes iter: the next call
 * opens it past the last row used. */
static cn_status range_next(const struct fts_owners *walk, struct store_iter *iter, bool *open, uint16_t keyspace,
                            const uint64_t *ids, uint32_t n, uint32_t n_from, const struct store_rows **rows)
{
    *rows = nullptr;
    if (!*open) CN_TRY(range_open(walk, iter, keyspace, ids, n, n_from));
    const cn_status status = store_iter_next_rows(iter, rows);
    *open = status == CN_OK;
    if (!*open) store_iter_close(iter);
    return status;
}

/* The nodes of the label, or the sources of the type's relationships, from walk->from on. */
static cn_status outer_next(struct fts_owners *walk)
{
    walk->row = 0;
    return range_next(walk, &walk->outer, &walk->outer_open, walk->rels ? FMT_KS_RTYPE : FMT_KS_LABEL,
                      (const uint64_t[]){walk->graph, walk->type, walk->from}, 2, 3, &walk->rows);
}

/* The relationships of walk->src and the type of the index, from KS_OUT as well as their target. */
static cn_status inner_next(struct fts_owners *walk)
{
    walk->inner_row = 0;
    return range_next(walk, &walk->inner, &walk->inner_open, FMT_KS_OUT,
                      (const uint64_t[]){walk->graph, walk->src, walk->type, walk->dst, walk->rel_id}, 3, 5,
                      &walk->inner_rows);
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
    return CN_OK;
}

cn_status fts_owners_next(struct fts_owners *walk, struct store_owner *out)
{
    for (;;) {
        if (walk->in_src) {
            if (walk->inner_rows == nullptr || walk->inner_row == walk->inner_rows->n) {
                const cn_status status = inner_next(walk);
                walk->in_src = status != CN_EOF;
                if (status != CN_EOF) CN_TRY(status);
                continue;
            }
            const cn_slice key = walk->inner_rows->row[walk->inner_row++].key;
            const uint64_t dst = u64_at(key, 16), rel_id = u64_at(key, 8);
            *out = (struct store_owner){.kind = FMT_TAG_RELATIONSHIP,
                                        .graph = walk->graph,
                                        .node = walk->src,
                                        .type = walk->type,
                                        .dst = dst,
                                        .rel_id = rel_id};
            walk->dst = dst;
            walk->rel_id = rel_id + 1;
            return CN_OK;
        }
        if (walk->rows == nullptr || walk->row == walk->rows->n) {
            CN_TRY(outer_next(walk));
            continue;
        }
        const uint64_t id = u64_at(walk->rows->row[walk->row++].key, walk->rels ? 16 : 8);
        // KS_RTYPE holds (src, rel_id), so one KS_OUT range per source gives all of its relationships.
        if (id < walk->from) continue;
        walk->from = id + 1;
        if (!walk->rels) {
            *out = (struct store_owner){.kind = FMT_TAG_NODE, .graph = walk->graph, .node = id};
            return CN_OK;
        }
        walk->src = id;
        walk->dst = walk->rel_id = 0;
        walk->in_src = true;
        walk->inner_rows = nullptr;
    }
}

void fts_owners_close(struct fts_owners *walk)
{
    if (walk->inner_open) store_iter_close(&walk->inner);
    if (walk->outer_open) store_iter_close(&walk->outer);
    walk->inner_open = walk->outer_open = false;
}
