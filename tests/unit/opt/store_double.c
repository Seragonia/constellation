/* The store calls that the optimizer makes, until store's code lands: counts from a table, one fixed tree shape, a name
 * table of one name, a catalog of value indexes, and KS_HIST rows. Every call may be made to fail. */
#include "opt_test.h"
#include "store_rebuild.h"

#include <string.h>

struct ot_store ot_store;

static cn_status ot_call(void)
{
    if (++ot_store.calls == ot_store.fail_call) return ot_store.fail_status;
    return CN_OK;
}

cn_status store_stat_read(struct txn *, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value)
{
    *value = 0;
    CN_TRY(ot_call());
    CN_ASSERT(graph == 7);
    for (uint32_t i = 0; i < ot_store.n; i++)
        if (ot_store.counts[i].stat == stat && ot_store.counts[i].subject == subject[0] &&
            ot_store.counts[i].kind == subject[1])
            *value = ot_store.counts[i].value;
    return CN_OK;
}

cn_status store_stat_estimate(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value)
{
    return store_stat_read(txn, graph, stat, subject, value);
}

cn_status store_tree_shape(struct txn *, uint16_t, uint64_t, uint64_t, struct store_shape *out)
{
    *out = (struct store_shape){0};
    CN_TRY(ot_call());
    *out = (struct store_shape){.pages = 100, .entries = 10000, .height = 2};
    return CN_OK;
}

cn_status store_name_find(struct txn *, uint8_t kind, const struct base_src *name, bool *found, uint64_t *id)
{
    *id = 0;
    *found = false;
    CN_TRY(ot_call());
    uint8_t text[64];
    uint32_t n = 0;
    CN_ASSERT(name->len < sizeof text && name->read_at(name, 0, text, sizeof text, &n) == CN_OK);
    if (ot_store.known_name == nullptr || kind != ot_store.known_kind || n != strlen(ot_store.known_name) ||
        memcmp(text, ot_store.known_name, n) != 0)
        return CN_OK;
    *found = true;
    *id = 99;
    return CN_OK;
}

void store_constraints_open(struct txn *, uint64_t graph, struct store_cat_cursor *cur)
{
    *cur = (struct store_cat_cursor){.graph = graph};
}

cn_status store_constraints_next(struct txn *, struct store_cat_cursor *cur, struct cat_entry *out)
{
    *out = (struct cat_entry){0};
    CN_TRY(ot_call());
    if (cur->next_id >= ot_store.n_indexes + ot_store.n_constraints) return CN_EOF;
    out->kind = cur->next_id < ot_store.n_indexes ? CAT_INDEX : CAT_CONSTRAINT;
    out->id = cur->next_id++;
    return CN_OK;
}

cn_status store_cat_constraint_decode(const struct cat_entry *entry, struct cat_constraint *out)
{
    CN_ASSERT(entry->id >= ot_store.n_indexes && entry->id < ot_store.n_indexes + ot_store.n_constraints);
    *out = ot_store.constraints[entry->id - ot_store.n_indexes];
    return CN_OK;
}

cn_status store_cat_index_decode(const struct cat_entry *entry, struct cat_index *out)
{
    CN_ASSERT(entry->id < ot_store.n_indexes);
    *out = ot_store.indexes[entry->id];
    return CN_OK;
}

/* The iterator: the next row of the table and the rows of one call. */
struct ot_iter {
    uint8_t lo[OPT_HIST_KEY_BYTES], hi[OPT_HIST_KEY_BYTES];
    uint32_t lo_len, hi_len, next;
    struct store_rows rows;
};
static_assert(sizeof(struct ot_iter) <= STORE_ITER_BYTES);

static int ot_key_cmp(const uint8_t *lhs, uint32_t lhs_len, const uint8_t *rhs, uint32_t rhs_len)
{
    uint32_t n = lhs_len < rhs_len ? lhs_len : rhs_len;
    int cmp = memcmp(lhs, rhs, n);
    return cmp != 0 ? cmp : (lhs_len > rhs_len) - (lhs_len < rhs_len);
}

cn_status store_iter_open(struct store_iter *iter, struct txn *, const struct run_ctx *, uint16_t keyspace,
                          uint64_t graph, uint64_t, cn_slice low, cn_slice high, const struct bt_pred *)
{
    memset(iter, 0, sizeof *iter);
    CN_TRY(ot_call());
    CN_ASSERT(keyspace == FMT_KS_HIST && graph == 7 && low.len <= OPT_HIST_KEY_BYTES && high.len <= OPT_HIST_KEY_BYTES);
    struct ot_iter *fake = (struct ot_iter *)iter->opaque;
    memcpy(fake->lo, low.ptr, low.len);
    memcpy(fake->hi, high.ptr, high.len);
    fake->lo_len = (uint32_t)low.len;
    fake->hi_len = (uint32_t)high.len;
    return CN_OK;
}

cn_status store_iter_range(struct store_iter *iter, cn_slice low, cn_slice high)
{
    return store_iter_open(iter, nullptr, nullptr, FMT_KS_HIST, 7, 0, low, high, nullptr);
}

cn_status store_iter_node_end(struct store_iter *, cn_slice, uint64_t *)
{
    return CN_ERR_ARGUMENT; /* no packed keyspace here */
}

cn_status store_iter_next_column(struct store_iter *, struct fmt_block *, struct fmt_numbers *)
{
    return CN_ERR_ARGUMENT; /* no packed keyspace here */
}

cn_status store_iter_next_rows(struct store_iter *iter, const struct store_rows **out)
{
    struct ot_iter *fake = (struct ot_iter *)iter->opaque;
    fake->rows.n = 0;
    *out = &fake->rows;
    CN_TRY(ot_call());
    // The table is kept in key order. Each call gives one row, so a scan spans calls.
    while (fake->next < ot_store.n_hist) {
        const struct ot_hist *row = &ot_store.hist[fake->next++];
        if (ot_key_cmp(row->key, OPT_HIST_KEY_BYTES, fake->lo, fake->lo_len) < 0) continue;
        if (ot_key_cmp(row->key, OPT_HIST_KEY_BYTES, fake->hi, fake->hi_len) >= 0) break;
        fake->rows.row[0] = (struct store_row){.key = {row->key, OPT_HIST_KEY_BYTES}, .value = {row->value, row->len}};
        fake->rows.n = 1;
        return CN_OK;
    }
    return CN_EOF;
}

void store_iter_close(struct store_iter *iter)
{
    memset(iter, 0, sizeof *iter);
}

/* Exec's operator table links its write operators, and the optimizer never runs them. */
cn_status store_index_register(struct txn *, const struct run_ctx *, uint8_t, const struct cat_index *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_index_flush(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct run_ctx *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_catalog_get(struct txn *, uint8_t, uint64_t, struct cat_entry *out)
{
    *out = (struct cat_entry){0};
    return CN_ERR_INTERNAL;
}
cn_status store_pmeta_next(struct txn *, const struct store_owner *, struct store_pmeta *)
{
    return CN_EOF;
}

cn_status store_pmeta_put(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct store_owner *,
                          uint64_t, uint64_t, uint64_t, const val_ref *)
{
    return CN_ERR_INTERNAL;
}

cn_status store_pmeta_del(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct store_owner *,
                          uint64_t, uint64_t, uint64_t)
{
    return CN_ERR_INTERNAL;
}

cn_status store_rebuild(struct txn *, struct sch_wait_desc *, uint64_t, uint64_t, const uint8_t *, uint32_t, uint32_t,
                        store_update_fn *, void *, uint32_t)
{
    return CN_EOF;
}

cn_status store_prop_updates(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, uint64_t,
                             struct store_update *, uint32_t, store_update_fn *, void *)
{
    return CN_EOF;
}

cn_status store_prop_put(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct store_owner *,
                         uint64_t, const val_ref *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_node_create(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, uint64_t,
                            uint64_t *node)
{
    *node = 0;
    return CN_ERR_INTERNAL;
}
cn_status store_rel_create(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, uint64_t, uint64_t,
                           uint64_t, uint64_t *rel_id)
{
    *rel_id = 0;
    return CN_ERR_INTERNAL;
}
cn_status store_detach_edges(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t,
                             struct store_detach *group, uint32_t)
{
    group->complete = false;
    return CN_OK;
}

cn_status store_node_delete(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, uint64_t, bool)
{
    return CN_ERR_INTERNAL;
}
cn_status store_rel_delete(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, uint64_t, uint64_t,
                           uint64_t, uint64_t)
{
    return CN_ERR_INTERNAL;
}
cn_status store_put(struct txn *, struct store_wstate *, struct sch_wait_desc *, cn_slice, const val_ref *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_del(struct txn *, struct store_wstate *, struct sch_wait_desc *, cn_slice)
{
    return CN_ERR_INTERNAL;
}
cn_status store_row_lob(const struct txn *, cn_slice, lob_loc *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_quad_put(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, const uint64_t[4],
                         bool *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_quad_del(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, const uint64_t[4],
                         bool *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_element_labels(struct txn *, const struct store_owner *, cn_status (*)(void *, uint64_t), void *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_node_has_label(struct txn *, uint64_t, uint64_t, uint64_t, bool *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_node_set_labels(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, uint64_t,
                                uint64_t)
{
    return CN_ERR_INTERNAL;
}
cn_status store_intern_set_each(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint8_t, uint64_t,
                                store_id_fn *, void *, uint64_t *set_id)
{
    *set_id = 0;
    return CN_ERR_INTERNAL;
}
cn_status store_stmt_open(struct txn *, const struct run_ctx *)
{
    return CN_ERR_INTERNAL;
}
void store_stmt_count_into(struct txn *, _Atomic(uint64_t) *) {}
cn_status store_stmt_check(struct txn *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_intern_n(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint16_t, uint8_t, uint64_t,
                         uint64_t, const val_ref *, uint32_t, uint64_t *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_index_range(const struct txn *, uint64_t, uint64_t, const val_ref *, uint32_t, uint8_t *,
                            uint32_t *low_len, uint8_t *, uint32_t *high_len)
{
    *low_len = *high_len = 0;
    return CN_ERR_INTERNAL;
}
cn_status store_index_span(const struct txn *, uint64_t, uint64_t, const val_ref *, const val_ref *, bool, uint8_t *,
                           uint32_t *low_len, uint8_t *, uint32_t *high_len, bool *any)
{
    *low_len = *high_len = 0;
    *any = false;
    return CN_ERR_INTERNAL;
}
cn_status store_term_find(struct txn *, uint64_t, const val_ref *, bool *found, uint64_t *id)
{
    *found = false;
    *id = 0;
    return CN_ERR_INTERNAL;
}
cn_status store_term_value(struct txn *, uint64_t, uint64_t, uint8_t *, val_ref *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_element_props(struct txn *, const struct store_owner *, cn_status (*)(void *, uint64_t, cn_slice, bool),
                              void *)
{
    return CN_ERR_INTERNAL;
}

cn_status store_name_get(struct txn *, uint8_t, uint64_t, struct val_sink *)
{
    return CN_ERR_ENTITY_NOT_FOUND;
}

cn_status store_graph_default(struct txn *, uint64_t *, uint64_t *)
{
    return CN_ERR_ENTITY_NOT_FOUND;
}

cn_status store_named_graph_op(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t, uint64_t, uint8_t,
                               bool)
{
    return CN_ERR_INTERNAL;
}

cn_status store_graph_resolve(struct txn *, const struct base_src *, uint64_t *)
{
    return CN_ERR_ENTITY_NOT_FOUND;
}

cn_status store_graph_replace(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct base_src *,
                              uint64_t)
{
    return CN_ERR_INTERNAL;
}

cn_status store_userid_find(struct txn *, uint64_t, uint8_t, const val_ref *, bool *found, struct store_owner *)
{
    *found = false;
    return CN_OK;
}

cn_status store_catalog_read(struct txn *, uint8_t, uint64_t, uint8_t *, uint32_t, uint32_t *, bool *)
{
    return CN_ERR_ENTITY_NOT_FOUND;
}

struct sd_one_prop {
    uint64_t prop;
    uint8_t *val;
    uint32_t *len;
    bool *is_lob, *found;
};

static cn_status sd_one_prop_take(void *ctx, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    const struct sd_one_prop *one = ctx;
    if (prop != one->prop) return CN_OK;
    memcpy(one->val, value_enc.ptr, value_enc.len);
    *one->len = (uint32_t)value_enc.len;
    *one->is_lob = is_lob;
    *one->found = true;
    return CN_OK;
}

cn_status store_element_prop(struct txn *txn, const struct store_owner *owner, uint64_t prop, uint8_t *val,
                             uint32_t *len, bool *is_lob, bool *found)
{
    struct sd_one_prop one = {prop, val, len, is_lob, found};
    *found = false;
    return store_element_props(txn, owner, sd_one_prop_take, &one);
}

cn_status store_update_existing(struct txn *txn, uint64_t graph, uint64_t prop, struct store_update *rows, uint32_t n,
                                bool read)
{
    for (uint32_t i = 0; i < n; i++) {
        struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = graph, .node = rows[i].node};
        uint8_t bytes[FMT_INLINE_VALUE_MAX + 64];
        uint32_t len;
        bool lob, found;
        CN_TRY(store_element_prop(txn, &owner, prop, bytes, &len, &lob, &found));
        if (!found || lob) return CN_EOF;
        base_cursor cur = {bytes, bytes + len};
        if (read && (!val_decode(&cur, &rows[i].value) ||
                     (rows[i].value.tag != FMT_TAG_INTEGER && rows[i].value.tag != FMT_TAG_FLOAT)))
            return CN_EOF;
    }
    return CN_OK;
}

/* Index builds (exec_schema.c) never run against this double. */
cn_status store_add(struct txn *, struct store_wstate *, struct sch_wait_desc *, cn_slice, int64_t)
{
    return CN_ERR_INTERNAL;
}
cn_status store_key_entry(struct txn *, uint64_t, const uint64_t *, uint32_t, const struct store_owner *, uint8_t *,
                          uint32_t *, bool *, bool *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_key_same(struct txn *, const uint64_t *, uint32_t, const struct store_owner *,
                         const struct store_owner *, bool *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_tree_build_open(struct txn *, uint16_t, uint64_t, uint64_t, struct store_tree_build *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_tree_build_add(struct store_tree_build *, struct sch_wait_desc *, cn_slice, cn_slice, bool)
{
    return CN_ERR_INTERNAL;
}
cn_status store_tree_build_end(struct store_tree_build *, struct sch_wait_desc *, struct store_tree_ref *)
{
    return CN_ERR_INTERNAL;
}
cn_status store_tree_build_abort(struct store_tree_build *, struct sch_wait_desc *)
{
    return CN_OK;
}
cn_status store_tree_publish(struct txn *, const struct store_tree_ref *, uint64_t)
{
    return CN_ERR_INTERNAL;
}
