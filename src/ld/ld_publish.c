/* The publish side: the sorted streams and their trees, the statistics, and the graph's descriptor with the tree references
 * for the commit. A sort reads a stream of (key, payload) records and writes them in key order; a build turns a sorted
 * stream into one tree. */
#include <string.h>

#include "ld_internal.h"

/* Sorts stream from into stream to by its keys, of key_len bytes or, with key_len 0, of any length; the payloads go along. */
cn_status ld_sort_stream(struct ld_state *st, uint32_t from, uint32_t to, uint32_t key_len, bool seq_first)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    CN_TRY(ld_reader_open(st, 0, from));
    CN_TRY(ld_sort_open(st, key_len != 0 ? key_len : SORT_RECORD_MAX));
    CN_TRY(ld_stream_open(st, to));
    for (;;) {
        uint32_t klen = 0, plen = 0;
        const cn_status status = ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &plen,
                                             SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF)
            break;
        CN_TRY(status);
        if (key_len != 0 && klen != key_len)
            return CN_ERR_CORRUPT_TEMP;
        const uint64_t seq = seq_first && plen >= 8 ? get_u64le(pay) : 0;
        CN_TRY(ld_sort_add(st, work + WORK_KEY_AT, klen, seq, pay, plen));
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, from);
    CN_TRY(ld_sort_finish(st));
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        bool eof = false;
        CN_TRY(ld_sort_next(st, &key, &payload, &eof));
        if (eof)
            break;
        CN_TRY(ld_put_var(st, to, key.ptr, (uint32_t)key.len, payload.ptr, (uint32_t)payload.len));
    }
    ld_sort_close(st);
    return ld_stream_seal(st, to);
}

cn_status ld_pass_sort_props(struct ld_state *st)
{
    return ld_sort_stream(st, LD_S_PROPS, LD_S_PROPS_SORTED, LD_KEY_BYTES, false);
}

cn_status ld_pass_sort_labels(struct ld_state *st)
{
    return ld_sort_stream(st, LD_S_LABELS, LD_S_LABELS_SORTED, LD_KEY_BYTES, false);
}

/* One tree from a sorted stream of (key, payload) records. The key is key_len bytes after the tag and the graph. props:
 * the payload is the row's value, else the records carry none. */
cn_status ld_build_tree(struct ld_state *st, uint32_t from, uint16_t keyspace, uint32_t key_len, bool props, uint32_t ref)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    uint8_t *aux = st->aux.ptr;
    if (!st->build_open) {
        CN_TRY(ld_reader_open(st, 0, from));
        CN_TRY(store_tree_build_open(st->exec->txn, keyspace, st->instance, 0, &st->build));
        st->build_open = true;
        st->rec_loaded = false;
    }
    for (;;) {
        if (!st->rec_loaded) {
            uint32_t klen = 0;
            const cn_status status = ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &st->rec_len,
                                                 SORT_RECORD_MAX, LD_PAYLOAD_MAX);
            if (status == CN_EOF)
                break;
            CN_TRY(status);
            if (klen != key_len)
                return CN_ERR_CORRUPT_TEMP;
            st->rec_loaded = true;
        }
        // The logical key: the tag, the graph, then the record's key.
        uint8_t *key = aux;
        key[0] = (uint8_t)(keyspace >> 8);
        key[1] = (uint8_t)keyspace;
        put_u64be(key + 2, st->instance);
        memcpy(key + 10, work + WORK_KEY_AT, key_len);
        const cn_slice key_slice = {key, 2 + 8 + key_len};
        // A large value's record holds its temp large value's locator, which the store copies in and this releases.
        const bool large = props && st->rec_len > 0 && pay[0] == FMT_TAG_LOB_REF;
        if (!large) {
            CN_TRY(store_tree_build_add(&st->build, &st->wait, key_slice,
                                        (cn_slice){pay, st->rec_len}, false));
        } else {
            if (!st->lob_held) {
                memcpy(st->lob.u.raw, pay + 1, sizeof(lob_loc));
                st->lob.tag = FMT_TAG_LOB_REF;
                st->lob_held = true;
            }
            const cn_status status = store_tree_build_add(&st->build, &st->wait, key_slice,
                                                          (cn_slice){(uint8_t *)st->lob.u.raw, sizeof(lob_loc)}, true);
            if (status == CN_WAIT)
                return CN_WAIT;
            lob_drop_temp(&st->exec->run, (const lob_loc *)(const void *)st->lob.u.raw);
            st->lob_held = false;
            CN_TRY(status);
        }
        st->rec_loaded = false;
    }
    CN_TRY(store_tree_build_end(&st->build, &st->wait, &st->refs[ref]));
    st->build_open = false;
    ld_reader_close(st, 0);
    return CN_OK;
}

cn_status ld_pass_build_props(struct ld_state *st)
{
    return ld_build_tree(st, LD_S_PROPS_SORTED, FMT_KS_NPROP, LD_KEY_BYTES, true, 1);
}

cn_status ld_pass_build_labels(struct ld_state *st)
{
    return ld_build_tree(st, LD_S_LABELS_SORTED, FMT_KS_LABEL, LD_KEY_BYTES, false, 2);
}

/* The statistic rows go to a stream keyed by (statistic, a, b), so a sort puts them in key order, whatever their count:
 * the node count, the count of each label, the count of each node property's values; with relationships, the
 * relationship count, the count of each type, and of each relationship property's values. A row of zero is absent. */
static cn_status stat_add(struct ld_state *st, uint8_t stat, uint64_t a, uint64_t b, uint64_t count)
{
    uint8_t key[17], value[8];
    key[0] = stat;
    put_u64be(key + 1, a);
    put_u64be(key + 9, b);
    put_u64le(value, count);
    return ld_put_var(st, LD_S_STATS, key, sizeof key, value, sizeof value);
}

static cn_status collect_stats(struct ld_state *st)
{
    if (st->result.nodes_loaded > 0)
        CN_TRY(stat_add(st, STAT_NODES, 0, 0, st->result.nodes_loaded));
    for (uint64_t i = 0; i < st->n_glabels; i++) {
        struct ld_count lab = {0};
        CN_TRY(ld_vec_get(&st->labels, i, &lab));
        if (lab.count != 0)
            CN_TRY(stat_add(st, STAT_NODES, lab.id, 0, lab.count));
    }
    for (uint64_t k = 0; k < st->n_props; k++) {
        struct ld_prop prop = {0};
        CN_TRY(ld_vec_get(&st->props, k, &prop));
        if (prop.count != 0)
            CN_TRY(stat_add(st, STAT_PROP_VALUES, prop.id, 1, prop.count));
    }
    if (st->n_rels > 0)
        CN_TRY(stat_add(st, STAT_RELS, 0, 0, st->n_rels));
    for (uint32_t t = 0; t < st->rel_types; t++) {
        struct ld_count type = {0};
        CN_TRY(ld_vec_get(&st->rtypes, t, &type));
        if (type.count != 0)
            CN_TRY(stat_add(st, STAT_RELS, type.id, 0, type.count));
    }
    for (uint32_t p = 0; p < st->rel_props; p++) {
        struct ld_count prop = {0};
        CN_TRY(ld_vec_get(&st->rprops, p, &prop));
        if (prop.count != 0)
            CN_TRY(stat_add(st, STAT_PROP_VALUES, prop.id, 2, prop.count));
    }
    return ld_stream_seal(st, LD_S_STATS);
}

/* KS_STATDELTA: each row a base pair (count, 0), keyed by (stat, a, b, 0), built from the sorted statistic rows. */
cn_status ld_pass_stats(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *aux = st->aux.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_stream_open(st, LD_S_STATS));
        CN_TRY(collect_stats(st));
        CN_TRY(ld_sort_stream(st, LD_S_STATS, LD_S_STATS_SORTED, 17, false));
        CN_TRY(ld_reader_open(st, 0, LD_S_STATS_SORTED));
        CN_TRY(store_tree_build_open(st->exec->txn, FMT_KS_STATDELTA, st->instance, 0, &st->build));
        st->build_open = true;
        st->rec_loaded = false;
        st->sub = 1;
    }
    for (;;) {
        if (!st->rec_loaded) {
            uint32_t klen = 0, plen = 0;
            const cn_status status = ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &plen, SORT_RECORD_MAX, 8);
            if (status == CN_EOF)
                break;
            CN_TRY(status);
            if (klen != 17 || plen != 8)
                return CN_ERR_CORRUPT_TEMP;
            st->rec_loaded = true;
        }
        // The logical key: the tag, the graph, the statistic, a, b and 0.
        aux[0] = (uint8_t)(FMT_KS_STATDELTA >> 8);
        aux[1] = (uint8_t)FMT_KS_STATDELTA;
        put_u64be(aux + 2, st->instance);
        aux[10] = work[WORK_KEY_AT];
        memcpy(aux + 11, work + WORK_KEY_AT + 1, 16);
        put_u64be(aux + 27, 0);
        uint8_t value[17];
        value[0] = FMT_TAG_MERGE_SUM;
        memcpy(value + 1, pay, 8);
        put_u64le(value + 9, 0);
        CN_TRY(store_tree_build_add(&st->build, &st->wait, (cn_slice){aux, 35}, (cn_slice){value, sizeof value}, false));
        st->rec_loaded = false;
    }
    CN_TRY(store_tree_build_end(&st->build, &st->wait, &st->refs[3]));
    st->build_open = false;
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_STATS_SORTED);
    return CN_OK;
}

cn_status ld_pass_publish(struct ld_state *st)
{
    // Sources with no rows load nothing and publish nothing.
    if (st->rows_read == 0)
        return CN_OK;
    struct txn *txn = st->exec->txn;
    if (st->sub == 0) {
        const struct base_src name = base_src_slice(&st->spec.graph);
        if (!st->wait_armed)
            memset(&st->wst, 0, sizeof st->wst);
        const cn_status status = store_graph_replace(txn, &st->wst, &st->wait, &name, st->instance);
        st->wait_armed = status == CN_WAIT;
        CN_TRY(status);
        st->sub = 1;
    }
    // The node trees, and the relationship trees when there are relationships.
    // A tree with no entry is not published: relationships without properties leave KS_EPROP empty.
    uint32_t n_refs = 0;
    for (uint32_t i = 0; i < (st->n_rels > 0 ? 8u : 4u); i++)
        if (st->refs[i].ref.n_entries != 0)
            st->refs[n_refs++] = st->refs[i];
    CN_TRY(store_tree_publish(txn, st->refs, n_refs));
    st->result.rels_loaded = st->n_rels;
    st->result.rows_read = st->rows_read;
    st->result.path = LD_PATH_FAST;
    return CN_OK;
}
