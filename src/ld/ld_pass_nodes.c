/* The node passes. Ids: the sorted keyed nodes take ids from the node sequence in key order, a duplicate key is refused, and
 * each node goes to the stream NODES as (id, length, payload) and to KEYS as (key, id). The unkeyed nodes follow, in their
 * input order. The build: KS_NODE from NODES, with the property and label records written for their own sorts, and the
 * counts. */
#include <stdio.h>
#include <string.h>

#include "ld_internal.h"

/* The node record's property area starts after its labels. */
static uint32_t props_at(const uint8_t *payload)
{
    return LD_NODE_LABELS_AT + 8 * get_u32le(payload + 16);
}

/* One node into NODES: its id, the payload's length, the payload. */
static cn_status node_record(struct ld_state *st, uint64_t id, cn_slice payload)
{
    uint8_t *head = (uint8_t *)st->cells.ptr + CELLS_HEAD_AT;
    put_u64le(head, id);
    put_u32le(head + 8, (uint32_t)payload.len);
    CN_TRY(ld_stream_put(st, LD_S_NODES, head, 12));
    return ld_stream_put(st, LD_S_NODES, payload.ptr, (uint32_t)payload.len);
}

cn_status ld_pass_node_ids(struct ld_state *st)
{
    uint8_t *aux = st->aux.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_sort_finish(st));
        CN_TRY(ld_stream_open(st, LD_S_KEYS));
        st->sub = 1;
    }
    if (st->sub == 1) {
        if (st->n_nodes != 0 && !st->append)
            CN_TRY(txn_seq_take(st->exec->txn, FMT_SEQ_NODE, st->instance, st->n_nodes, &st->wait, &st->base_id));
        // A new instance's ids are its sequence's first value plus the key rank.
        CN_TRY(ld_stream_open(st, LD_S_NODES));
        st->sub = 2;
    }
    if (st->sub == 2) {
        for (;;) {
            cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
            bool eof = false;
            CN_TRY(ld_sort_next(st, &key, &payload, &eof));
            if (eof)
                break;
            // An existing node's record is its real id alone (append mode); a load node's record starts with its sequence.
            const bool existing = payload.len == 8;
            const uint64_t seq = existing ? 0 : get_u64le(payload.ptr);
            // The key is the key label's rank, then the key's encodings: a duplicate has the same key.
            const bool same = st->rec_len != 0 && key.len == st->rec_len && memcmp(key.ptr, aux, key.len) == 0;
            if (!same) {
                st->group_load = false;
                st->group_existing = false;
            }
            if (same && !existing && st->group_load) {
                char message[160];
                snprintf(message, sizeof message, "duplicate key: row %llu of source %llu repeats row %llu of source %llu",
                         (unsigned long long)(seq & (LD_ROWS_PER_SOURCE_MAX - 1)), (unsigned long long)(seq >> 48),
                         (unsigned long long)(st->prev_seq & (LD_ROWS_PER_SOURCE_MAX - 1)),
                         (unsigned long long)(st->prev_seq >> 48));
                return ld_fail(st, CN_ERR_CONSTRAINT, message);
            }
            if (same && ((!existing && st->group_existing) || (existing && st->group_load))) {
                char message[160];
                const uint64_t row = existing ? st->group_seq : seq;
                snprintf(message, sizeof message, "duplicate key: row %llu of source %llu: the key already exists in the graph",
                         (unsigned long long)(row & (LD_ROWS_PER_SOURCE_MAX - 1)), (unsigned long long)(row >> 48));
                return ld_fail(st, CN_ERR_CONSTRAINT, message);
            }
            if (existing) {
                st->group_existing = true;
            } else if (!st->group_load) {
                st->group_load = true;
                st->group_seq = seq;
            }
            memcpy(aux, key.ptr, key.len);
            st->rec_len = (uint32_t)key.len;
            st->prev_seq = seq;
            uint8_t id_bytes[8];
            if (existing) {
                // The node exists: no rank and no node record; its key maps to its real id, marked with bit 63.
                put_u64le(id_bytes, get_u64le(payload.ptr) | 1ull << 63);
                CN_TRY(ld_put_var(st, LD_S_KEYS, key.ptr, (uint32_t)key.len, id_bytes, 8));
                st->n_keys++;
                continue;
            }
            const uint64_t id = st->base_id + st->result.nodes_loaded;
            put_u64le(id_bytes, id);
            CN_TRY(ld_put_var(st, LD_S_KEYS, key.ptr, (uint32_t)key.len, id_bytes, 8));
            st->n_keys++;
            CN_TRY(node_record(st, id, payload));
            st->result.nodes_loaded++;
        }
        ld_sort_close(st);
        CN_TRY(ld_reader_open(st, 0, LD_S_NOKEY));
        st->sub = 3;
    }
    if (st->sub == 3) {
        for (;;) {
            uint32_t klen = 0, plen = 0;
            const cn_status status = ld_read_var(st, 0, aux, &klen, pay, &plen, 0, LD_PAYLOAD_MAX);
            if (status == CN_EOF)
                break;
            CN_TRY(status);
            const uint64_t id = st->base_id + st->result.nodes_loaded;
            CN_TRY(node_record(st, id, (cn_slice){pay, plen}));
            st->result.nodes_loaded++;
        }
        ld_reader_close(st, 0);
        ld_stream_drop(st, LD_S_NOKEY);
        CN_TRY(ld_stream_seal(st, LD_S_NODES));
        CN_TRY(ld_stream_seal(st, LD_S_KEYS));
    }
    return CN_OK;
}

/* The current node's distinct label ids, sorted, into the cells slab: the constant labels and the data labels, which the
 * join appended to the payload. */
cn_status ld_node_labels(struct ld_state *st)
{
    uint64_t *ids = (uint64_t *)(void *)st->cells.ptr;
    const uint8_t *payload = st->pay.ptr;
    const uint32_t n = get_u32le(payload + 16);
    for (uint32_t i = 0; i < n; i++) {
        struct ld_count lab = {0};
        CN_TRY(ld_vec_get(&st->labels, get_u64le(payload + LD_NODE_LABELS_AT + 8 * (uint64_t)i), &lab));
        ids[i] = lab.id;
    }
    ld_ids_sort(ids, n);
    uint32_t distinct = 0;
    for (uint32_t i = 0; i < n; i++)
        if (distinct == 0 || ids[distinct - 1] != ids[i])
            ids[distinct++] = ids[i];
    st->nlab = distinct;
    return CN_OK;
}

/* The current node's property ids, sorted, into the aux slab: the payload's properties after its labels. The ids are staged
 * in set_ids (any count); the aux copy is one record's worth, so it always fits the slab. */
static cn_status node_set(struct ld_state *st)
{
    const uint8_t *payload = (uint8_t *)st->pay.ptr;
    uint32_t n = 0, pos = props_at(payload);
    while (pos < st->rec_len) {
        if (pos + 12 > st->rec_len)
            return CN_ERR_CORRUPT_TEMP;
        struct ld_prop prop = {0};
        CN_TRY(ld_vec_get(&st->props, get_u64le(payload + pos), &prop));
        CN_TRY(ld_vec_put(&st->set_ids, n++, &prop.id));
        pos += 12 + get_u32le(payload + pos + 8);
    }
    st->set_len = n;
    CN_TRY(ld_set_read(st, n));
    ld_ids_sort(ld_ids(st), n);
    return CN_OK;
}

/* The current node's label set, interned once per distinct set, as the property sets are. Waits like ld_intern_set. */
cn_status ld_node_label_set(struct ld_state *st)
{
    const uint64_t *ids = (const uint64_t *)(const void *)st->cells.ptr;
    bool same = st->lab_cached && st->nlab == st->lab_cache_len;
    for (uint32_t i = 0; same && i < st->nlab; i++)
        same = ids[i] == st->lab_cache[i];
    if (!same) {
        const bool cacheable = st->nlab <= LD_SET_CACHE_MAX;
        if (cacheable) {
            memcpy(st->lab_cache, ids, (uint64_t)st->nlab * sizeof(uint64_t));
            st->lab_cache_len = st->nlab;
        }
        st->lab_cached = false;
        CN_TRY(ld_intern_set(st, FMT_NAME_LABEL_SET, cacheable ? st->lab_cache : ids, st->nlab, &st->label_set));
        st->lab_cached = cacheable;
    }
    return CN_OK;
}

/* The current node's property records: (property, node) with the encoding, and the count of each property. */
cn_status ld_node_props(struct ld_state *st)
{
    const uint8_t *pay = st->pay.ptr;
    uint32_t pos = props_at(pay);
    while (pos < st->rec_len) {
        const uint64_t k = get_u64le(pay + pos);
        const uint32_t enc_len = get_u32le(pay + pos + 8);
        struct ld_prop prop = {0};
        CN_TRY(ld_vec_get(&st->props, k, &prop));
        prop.count++;
        CN_TRY(ld_vec_put(&st->props, k, &prop));
        uint8_t key[16];
        put_u64be(key, prop.id);
        put_u64be(key + 8, st->cur_id);
        CN_TRY(ld_put_var(st, LD_S_PROPS, key, sizeof key, pay + pos + 12, enc_len));
        pos += 12 + enc_len;
    }
    return CN_OK;
}

cn_status ld_pass_node_build(struct ld_state *st)
{
    struct txn *txn = st->exec->txn;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_NODES));
        CN_TRY(ld_stream_open(st, LD_S_PROPS));
        CN_TRY(ld_stream_open(st, LD_S_LABELS));
        CN_TRY(store_tree_build_open(txn, FMT_KS_NODE, st->instance, 0, &st->build));
        st->build_open = true;
        st->sub = 1;
    }
    for (;;) {
        if (!st->rec_loaded) {
            uint8_t head[12];
            cn_status status = ld_read(st, 0, head, sizeof head);
            if (status == CN_EOF)
                break;
            CN_TRY(status);
            const uint32_t len = get_u32le(head + 8);
            if (len > LD_PAYLOAD_MAX)
                return CN_ERR_CORRUPT_TEMP;
            CN_TRY(ld_read(st, 0, pay, len));
            st->cur_id = get_u64le(head);
            st->rec_len = len;
            st->rec_loaded = true;
            st->sub = 2;
        }
        if (st->sub == 2) {
            CN_TRY(ld_node_labels(st));
            CN_TRY(node_set(st));
            // The last set's ids are the cache: a node whose set equals it reuses its id, with no store read.
            const uint64_t *ids = ld_ids(st);
            bool same = st->set_cached && st->set_len == st->cache_len;
            for (uint32_t i = 0; same && i < st->set_len; i++)
                same = ids[i] == st->set_cache[i];
            if (!same) {
                // Sets longer than the cache are interned from the ids, each time.
                const bool cacheable = st->set_len <= LD_SET_CACHE_MAX;
                if (cacheable) {
                    memcpy(st->set_cache, ids, (uint64_t)st->set_len * sizeof(uint64_t));
                    st->cache_len = st->set_len;
                }
                st->set_cached = false;
                CN_TRY(ld_intern_set(st, FMT_NAME_PROP_SET, cacheable ? st->set_cache : ids, st->set_len, &st->set_id));
                st->set_cached = cacheable;
            }
            st->sub = 5;
        }
        if (st->sub == 5) {
            CN_TRY(ld_node_label_set(st));
            st->sub = 3;
        }
        if (st->sub == 3) {
            uint8_t key[2 + 8 + 8], value[16];
            key[0] = (uint8_t)(FMT_KS_NODE >> 8);
            key[1] = (uint8_t)FMT_KS_NODE;
            put_u64be(key + 2, st->instance);
            put_u64be(key + 10, st->cur_id);
            put_u64le(value, st->label_set);
            put_u64le(value + 8, st->set_id);
            CN_TRY(store_tree_build_add(&st->build, &st->wait, (cn_slice){key, sizeof key},
                                        (cn_slice){value, sizeof value}, false));
            st->sub = 4;
        }
        if (st->sub == 4) {
            CN_TRY(ld_node_props(st));
            // Label records: (label, node).
            const uint64_t *ids = (const uint64_t *)(const void *)st->cells.ptr;
            for (uint32_t i = 0; i < st->nlab; i++) {
                uint64_t index = 0;
                CN_TRY(ld_label_index(st, ids[i], &index));
                uint8_t key[16];
                put_u64be(key, ids[i]);
                put_u64be(key + 8, st->cur_id);
                CN_TRY(ld_put_var(st, LD_S_LABELS, key, sizeof key, pay, 0));
                CN_TRY(ld_count_at(&st->labels, index));
            }
            st->rec_loaded = false;
            st->sub = 2;
        }
    }
    CN_TRY(store_tree_build_end(&st->build, &st->wait, &st->refs[0]));
    st->build_open = false;
    ld_reader_close(st, 0);
    CN_TRY(ld_stream_seal(st, LD_S_PROPS));
    CN_TRY(ld_stream_seal(st, LD_S_LABELS));
    return CN_OK;
}

/* The node rows with their data labels: the occurrences of a row, in slot order, append their label indexes to the
 * constant ones. Keyed rows go to the node sorter, unkeyed rows to NOKEY, in input order. */
cn_status ld_pass_node_join(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    uint8_t *out = st->aux.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_NROWS));
        CN_TRY(ld_reader_open(st, 1, LD_S_IDS_SORTED));
        CN_TRY(ld_sort_open(st, SORT_RECORD_MAX));
        CN_TRY(ld_stream_open(st, LD_S_NOKEY));
        CN_TRY(ld_ids_advance(st));
        st->sub = 1;
    }
    if (st->sub == 1) {
        for (;;) {
            uint32_t klen = 0, plen = 0;
            const cn_status status = ld_read_var(st, 0, work, &klen, pay, &plen, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
            if (status == CN_EOF)
                break;
            CN_TRY(status);
            const uint64_t seq = get_u64le(pay);
            const uint32_t n = get_u32le(pay + 16);
            const uint32_t props = LD_NODE_LABELS_AT + 8 * n;
            if (props > plen)
                return CN_ERR_CORRUPT_TEMP;
            memcpy(out, pay, props);
            uint32_t total = n;
            if (st->have_ids && st->ids_seq < seq)
                return CN_ERR_CORRUPT_TEMP;
            while (st->have_ids && st->ids_seq == seq) {
                uint64_t index = 0;
                CN_TRY(ld_label_index(st, st->ids_id, &index));
                if (LD_NODE_LABELS_AT + 8 * (uint64_t)total + 8 > LD_PAYLOAD_MAX)
                    return ld_fail(st, CN_ERR_UNSUPPORTED, "a node row does not fit one sorter record");
                put_u64le(out + LD_NODE_LABELS_AT + 8 * (uint64_t)total, index);
                total++;
                CN_TRY(ld_ids_advance(st));
            }
            put_u32le(out + 16, total);
            const uint32_t out_props = LD_NODE_LABELS_AT + 8 * total;
            if (out_props + (plen - props) > LD_PAYLOAD_MAX)
                return ld_fail(st, CN_ERR_UNSUPPORTED, "a node row does not fit one sorter record");
            memcpy(out + out_props, pay + props, plen - props);
            const uint32_t out_len = out_props + (plen - props);
            if (klen != 0)
                CN_TRY(ld_sort_add(st, work, klen, seq, out, out_len));
            else
                CN_TRY(ld_put_var(st, LD_S_NOKEY, work, 0, out, out_len));
        }
        ld_reader_close(st, 0);
        ld_reader_close(st, 1);
        ld_stream_drop(st, LD_S_NROWS);
        ld_stream_drop(st, LD_S_IDS_SORTED);
        st->ex_rank = 0;
        st->ex_node = 0;
        st->sub = 2;
    }
    // Append mode: the nodes already in the graph under the key labels join the sorter, as records of their real ids.
    if (st->sub == 2) {
        if (st->append)
            CN_TRY(ld_append_existing(st));
        st->sub = 3;
    }
    return ld_stream_seal(st, LD_S_NOKEY);
}
