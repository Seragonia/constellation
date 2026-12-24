/* The logical keys of the index and the point reads of its rows, shared by maintenance, queries and builds. */
#include "fts_internal.h"

#include "store.h"

static base_wcursor key_start(uint8_t *buf, uint16_t keyspace, const struct cat_index *index)
{
    base_wcursor cur = {buf, buf + FTS_KEY_MAX};
    CN_ASSERT(base_wr_u8(&cur, (uint8_t)(keyspace >> 8)) && base_wr_u8(&cur, (uint8_t)keyspace) &&
              base_wr_u64be(&cur, index->graph) && base_wr_u64be(&cur, index->key_index));
    return cur;
}

static cn_slice key_end(const uint8_t *buf, const base_wcursor *cur)
{
    return (cn_slice){buf, (size_t)(cur->p - buf)};
}

cn_slice fts_key_owner(uint8_t *buf, const struct cat_index *index, const struct store_owner *owner, uint64_t prop)
{
    base_wcursor cur = key_start(buf, FMT_KS_FT_OWNER, index);
    uint64_t id = owner->kind == FMT_TAG_NODE ? owner->node : owner->rel_id;
    CN_ASSERT(base_wr_u8(&cur, owner->kind) && base_wr_u64be(&cur, id) && base_wr_u64be(&cur, prop));
    return key_end(buf, &cur);
}

cn_slice fts_key_doc(uint8_t *buf, const struct cat_index *index, uint64_t doc)
{
    base_wcursor cur = key_start(buf, FMT_KS_FT_DOC, index);
    CN_ASSERT(base_wr_u64be(&cur, doc));
    return key_end(buf, &cur);
}

cn_slice fts_key_post(uint8_t *buf, const struct cat_index *index, uint64_t term_id, uint64_t doc)
{
    base_wcursor cur = key_start(buf, FMT_KS_FT_POST, index);
    CN_ASSERT(base_wr_u64be(&cur, term_id) && base_wr_u64be(&cur, doc));
    return key_end(buf, &cur);
}

cn_slice fts_key_stat(uint8_t *buf, const struct cat_index *index, uint8_t stat, uint64_t term_id)
{
    base_wcursor cur = key_start(buf, FMT_KS_FT_STAT, index);
    CN_ASSERT(base_wr_u8(&cur, stat) && base_wr_u64be(&cur, term_id));
    return key_end(buf, &cur);
}

cn_slice fts_key_prefix(uint8_t *buf, uint16_t keyspace, const struct cat_index *index)
{
    base_wcursor cur = key_start(buf, keyspace, index);
    return key_end(buf, &cur);
}

cn_status fts_point_read(struct store_iter *iter, struct txn *txn, const struct run_ctx *ctx, uint16_t keyspace,
                         const struct cat_index *index, cn_slice key, uint8_t *out, uint32_t cap, uint32_t *len,
                         bool *found)
{
    uint8_t high[FTS_KEY_MAX + 1];
    memcpy(high, key.ptr, key.len);
    high[key.len] = 0;
    *found = false;
    CN_TRY(store_iter_open(iter, txn, ctx, keyspace, index->graph, index->key_index, key, (cn_slice){high, key.len + 1},
                           nullptr));
    const struct store_rows *rows = nullptr;
    cn_status status = store_iter_next_rows(iter, &rows);
    if (status == CN_OK && rows->n > 0) {
        const struct store_row *row = &rows->row[0];
        if (row->value_is_lob || row->value.len > cap) {
            status = CN_ERR_CORRUPT_PAGE;
        } else {
            memcpy(out, row->value.ptr, row->value.len);
            *len = (uint32_t)row->value.len;
            *found = true;
        }
    }
    store_iter_close(iter);
    return status == CN_EOF ? CN_OK : status;
}

cn_status fts_doc_decode(const uint8_t *value, uint32_t len, struct store_owner *owner, uint64_t *id, uint64_t *tokens)
{
    base_cursor cur = {value, value + len};
    val_ref body;
    if (!val_decode(&cur, &body) || body.tag != FMT_TAG_BYTES) return CN_ERR_CORRUPT_PAGE;
    cur = (base_cursor){body.u.s.ptr, body.u.s.ptr + body.u.s.len};
    uint8_t kind = 0;
    uint64_t ids[5] = {0};
    struct fmt_ft_doc_tail tail;
    bool ok = base_rd_u8(&cur, &kind) && (kind == FMT_TAG_NODE || kind == FMT_TAG_RELATIONSHIP);
    const uint32_t n = kind == FMT_TAG_NODE ? 2 : 5; // graph and node, or graph, src, type, dst and rel_id
    for (uint32_t i = 0; ok && i < n; i++) ok = base_rd_u64le(&cur, &ids[i]);
    if (!ok || !fmt_ft_doc_tail_decode(&cur, &tail)) return CN_ERR_CORRUPT_PAGE;
    *owner = kind == FMT_TAG_NODE
                 ? (struct store_owner){.kind = kind, .graph = ids[0], .node = ids[1]}
                 : (struct store_owner){
                       .kind = kind, .graph = ids[0], .node = ids[1], .type = ids[2], .dst = ids[3], .rel_id = ids[4]};
    *id = ids[n - 1];
    *tokens = tail.token_count;
    return CN_OK;
}

cn_status fts_stat_read(struct store_iter *iter, struct txn *txn, const struct run_ctx *ctx,
                        const struct cat_index *index, uint8_t stat, uint64_t term_id, uint64_t *out)
{
    uint8_t key[FTS_KEY_MAX], value[FMT_INLINE_VALUE_MAX];
    uint32_t len = 0;
    bool found = false;
    *out = 0;
    CN_TRY(fts_point_read(iter, txn, ctx, FMT_KS_FT_STAT, index, fts_key_stat(key, index, stat, term_id), value,
                          sizeof value, &len, &found));
    if (!found) return CN_OK;
    base_cursor cur = {value, value + len};
    val_ref sum;
    if (!val_decode(&cur, &sum) || sum.tag != FMT_TAG_INTEGER || sum.u.i < 0) return CN_ERR_CORRUPT_PAGE;
    *out = (uint64_t)sum.u.i;
    return CN_OK;
}
