/* The node passes. Ids: the sorted keyed nodes take ids from the node sequence in key order, a duplicate key is refused, and
 * each node goes to the stream NODES as (id, length, payload) and to KEYS as (key, id). The unkeyed nodes follow, in their
 * input order. The build: KS_NODE from NODES, with the property and label records written for their own sorts, and the
 * counts. */
#include <stdio.h>
#include <string.h>

#include "ld_internal.h"

/* One node into NODES: its id, the payload's length, the payload. */
static cn_status node_record(struct ld_state *st, uint64_t id, cn_slice payload)
{
    uint8_t *head = (uint8_t *)st->cells.ptr + CELLS_HEAD_AT;
    put_u64le(head, id);
    put_u32le(head + 8, (uint32_t)payload.len);
    CN_TRY(ld_stream_put(st, LD_S_NODES, head, 12));
    return ld_stream_put(st, LD_S_NODES, payload.ptr, (uint32_t)payload.len);
}

/* The lob refs of a node record's properties: a row that is not kept releases its temp large values here. */
static cn_status release_lobs(struct ld_state *st, const uint8_t *payload, uint32_t len)
{
    if (len == 8) return CN_OK;
    uint64_t pos = get_u64le(payload + LD_NODE_PROPS_AT);
    const uint64_t end = get_u64le(payload + LD_NODE_PROPS_AT + 8);
    while (pos < end) {
        struct ld_field field;
        CN_TRY(ld_next_field(st, &pos, end, &field));
        if (field.bytes[0] == FMT_TAG_LOB_REF) {
            lob_loc loc;
            memcpy(&loc, field.bytes + 1, sizeof loc);
            lob_drop_temp(&st->exec->run, &loc);
        }
    }
    return CN_OK;
}

/* The candidate of a key is the row kept so far: its key in aux, its payload in pay. Emitted when the next key comes. */
static cn_status emit_candidate(struct ld_state *st)
{
    uint8_t id_bytes[8];
    if (st->group_existing) {
        put_u64le(id_bytes, get_u64le(st->pay.ptr) | 1ull << 63);
        CN_TRY(ld_put_var(st, LD_S_KEYS, st->aux.ptr, st->rec_len, id_bytes, 8));
    } else {
        const uint64_t id = st->base_id + st->result.nodes_loaded + st->result.nodes_created;
        // A row replacing a node of the graph keeps the rank its properties are staged under; its ends are that node.
        put_u64le(id_bytes, st->group_ex != 0 ? st->group_ex : id);
        CN_TRY(ld_put_var(st, LD_S_KEYS, st->aux.ptr, st->rec_len, id_bytes, 8));
        put_u64le((uint8_t *)st->pay.ptr + 8, st->group_ex);
        if (st->group_created) {
            st->result.nodes_created++;
        } else {
            st->result.nodes_loaded++;
        }
        CN_TRY(node_record(st, id, (cn_slice){st->pay.ptr, st->cand_len}));
    }
    st->n_keys++;
    return CN_OK;
}

static void hold(struct ld_state *st, cn_slice key, cn_slice payload, uint64_t seq, bool existing, bool created)
{
    memcpy(st->aux.ptr, key.ptr, key.len);
    memcpy(st->pay.ptr, payload.ptr, payload.len);
    st->rec_len = (uint32_t)key.len;
    st->cand_len = (uint32_t)payload.len;
    st->prev_seq = seq;
    st->group_existing = existing;
    st->group_created = created;
    st->group_load = !existing && !created;
    st->group_ex = 0;
    if (st->group_load)
        st->group_seq = seq;
}

/* The duplicate policy error: a load row repeating a load row, or a load row and an existing node of one key. */
static cn_status duplicate_error(struct ld_state *st, uint64_t seq, bool existing)
{
    char message[160];
    uint8_t pos[12];
    CN_TRY(ld_position_at(st, existing ? st->group_seq : seq, pos));
    const unsigned long long row = get_u64be(pos + 4), source = get_u64be(pos) >> 32;
    if (!existing && st->group_load) {
        CN_TRY(ld_position_at(st, st->prev_seq, pos));
        snprintf(message, sizeof message, "duplicate key: row %llu of source %llu repeats row %llu of source %llu",
                 row, source, (unsigned long long)get_u64be(pos + 4), (unsigned long long)(get_u64be(pos) >> 32));
    } else {
        snprintf(message, sizeof message, "duplicate key: row %llu of source %llu: the key already exists in the graph",
                 row, source);
    }
    return ld_fail(st, CN_ERR_CONSTRAINT, message);
}

cn_status ld_pass_node_ids(struct ld_state *st)
{
    if (!st->append && st->nmap.elem) {
        CN_TRY(txn_seq_take(st->exec->txn, FMT_SEQ_NODE, st->instance, st->n_nodes, &st->wait, &st->base_id));
        st->n_keys = st->result.nodes_loaded = st->n_nodes;
        return CN_OK;
    }
    uint8_t *aux = st->aux.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_sort_finish(st));
        CN_TRY(ld_stream_open(st, LD_S_KEYS));
        st->sub = 1;
    }
    if (st->sub == 1) {
        // The ids run from the instance's first id. One is taken here, the rest after the pass: a dropped row takes none.
        if ((st->n_nodes != 0 || st->rels_parsed) && !st->append)
            CN_TRY(txn_seq_take(st->exec->txn, FMT_SEQ_NODE, st->instance, 1, &st->wait, &st->base_id));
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
            const bool created = !existing && get_u64le(payload.ptr + 8) == LD_CANDIDATE;
            const uint64_t seq = existing ? 0 : get_u64le(payload.ptr);
            // A group is the adjacent records of one key, in input order. Two existing nodes of one key are not grouped.
            int order = 1;
            if (st->rec_len) CN_TRY(ld_key_order(st, key, (cn_slice){aux, st->rec_len}, &order));
            const bool same = !order && !(existing && (st->group_existing || st->group_ex != 0));
            if (!same) {
                if (st->rec_len != 0)
                    CN_TRY(emit_candidate(st));
                hold(st, key, payload, seq, existing, created);
                continue;
            }
            // A created end is a node only where nothing else holds its key: it is no duplicate, and is dropped.
            if (created) {
                CN_TRY(release_lobs(st, payload.ptr, (uint32_t)payload.len));
                continue;
            }
            if (st->group_created) {
                CN_TRY(release_lobs(st, st->pay.ptr, st->cand_len));
                hold(st, key, payload, seq, existing, false);
                continue;
            }
            if (st->spec.duplicates == LD_DUP_ERROR)
                return duplicate_error(st, seq, existing);
            if (st->spec.duplicates == LD_DUP_LAST) {
                // The later row replaces the held one; the key's node in the graph stays, and takes the last row.
                if (existing) {
                    st->group_ex = get_u64le(payload.ptr) | 1ull << 63;
                    continue;
                }
                const uint64_t ex = st->group_existing ? get_u64le(st->pay.ptr) | 1ull << 63 : st->group_ex;
                if (!st->group_existing) {
                    CN_TRY(release_lobs(st, st->pay.ptr, st->cand_len));
                    st->result.duplicates_dropped++;
                }
                hold(st, key, payload, seq, false, false);
                st->group_ex = ex;
            } else if (existing) {
                // FIRST: the existing node was there first, so it replaces the held load row, which is dropped.
                CN_TRY(release_lobs(st, st->pay.ptr, st->cand_len));
                st->result.duplicates_dropped++;
                hold(st, key, payload, seq, true, false);
            } else {
                CN_TRY(release_lobs(st, payload.ptr, (uint32_t)payload.len));
                st->result.duplicates_dropped++;
            }
        }
        if (st->rec_len != 0)
            CN_TRY(emit_candidate(st));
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
            const uint64_t id = st->base_id + st->result.nodes_loaded + st->result.nodes_created;
            CN_TRY(node_record(st, id, (cn_slice){pay, plen}));
            st->result.nodes_loaded++;
        }
        ld_reader_close(st, 0);
        ld_stream_drop(st, LD_S_NOKEY);
        CN_TRY(ld_stream_seal(st, LD_S_NODES));
        CN_TRY(ld_stream_seal(st, LD_S_KEYS));
        st->sub = 4;
    }
    if (st->sub == 4) {
        // The instance's sequence then ends after the ids kept, as the ids are the rank from the first one.
        const uint64_t nodes = st->result.nodes_loaded + st->result.nodes_created;
        if (nodes > 1 && !st->append) {
            uint64_t next = 0;
            CN_TRY(txn_seq_take(st->exec->txn, FMT_SEQ_NODE, st->instance, nodes - 1, &st->wait, &next));
            if (next != st->base_id + 1)
                return CN_ERR_INTERNAL;
        }
    }
    return CN_OK;
}

cn_status ld_node_labels(struct ld_state *st)
{
    const uint8_t *payload = st->pay.ptr;
    uint32_t n = 0;
    for (uint32_t off = LD_NODE_LABELS_AT; off <= LD_NODE_DATA_AT; off += 32) {
        const uint64_t end = get_u64le(payload + off + 8);
        for (uint64_t at = get_u64le(payload + off); at < end; at += 8) {
            uint64_t index;
            struct ld_count lab;
            CN_TRY(ld_vec_read(&st->side, at, sizeof index, &index));
            CN_TRY(ld_vec_get(&st->labels, index, &lab));
            CN_TRY(ld_vec_put(&st->label_ids, n++, &lab.id));
        }
    }
    CN_TRY(ld_ids_sort(&st->label_ids, n));
    uint64_t last = 0;
    st->nlab = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t id;
        CN_TRY(ld_vec_get(&st->label_ids, i, &id));
        if (i && last == id) continue;
        last = id;
        if (i != st->nlab) CN_TRY(ld_vec_put(&st->label_ids, st->nlab, &id));
        st->nlab++;
    }
    return CN_OK;
}

cn_status ld_node_set(struct ld_state *st)
{
    const uint8_t *payload = st->pay.ptr;
    uint64_t pos = get_u64le(payload + LD_NODE_PROPS_AT);
    const uint64_t end = get_u64le(payload + LD_NODE_PROPS_AT + 8);
    st->set_len = 0;
    while (pos < end) {
        struct ld_field field;
        struct ld_prop prop;
        CN_TRY(ld_next_field(st, &pos, end, &field));
        CN_TRY(ld_vec_get(&st->props, field.index, &prop));
        CN_TRY(ld_vec_put(&st->prop_ids, st->set_len++, &prop.id));
    }
    return ld_ids_sort(&st->prop_ids, st->set_len);
}

/* The current node's label set, interned once per distinct set, as the property sets are. Waits like ld_intern_set. */
cn_status ld_node_label_set(struct ld_state *st)
{
    uint64_t *ids = st->cells.ptr;
    if (st->nlab <= LD_SET_CACHE_MAX) CN_TRY(ld_vec_read(&st->label_ids, 0, st->nlab, ids));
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
    uint64_t pos = get_u64le(pay + LD_NODE_PROPS_AT);
    const uint64_t end = get_u64le(pay + LD_NODE_PROPS_AT + 8);
    uint64_t last = 0;
    bool sorted = true;
    if (!st->append) st->set_len = 0;
    while (pos < end) {
        struct ld_field field;
        CN_TRY(ld_next_field(st, &pos, end, &field));
        struct ld_prop prop = {0};
        CN_TRY(ld_vec_get(&st->props, field.index, &prop));
        if (!st->append) {
            CN_TRY(ld_vec_put(&st->prop_ids, st->set_len++, &prop.id));
            sorted &= last <= prop.id;
            last = prop.id;
        }
        prop.count++;
        CN_TRY(ld_vec_put(&st->props, field.index, &prop));
        uint8_t key[16];
        put_u64be(key, prop.id);
        put_u64be(key + 8, st->cur_id);
        CN_TRY(ld_put_var(st, LD_S_PROPS, key, sizeof key, field.bytes, field.len));
    }
    return sorted ? CN_OK : ld_ids_sort(&st->prop_ids, st->set_len);
}

cn_status ld_pass_node_build(struct ld_state *st)
{
    struct txn *txn = st->exec->txn;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        if (!st->nmap.elem) CN_TRY(ld_reader_open(st, 0, LD_S_NODES));
        st->at = 0;
        CN_TRY(ld_stream_open(st, LD_S_PROPS));
        CN_TRY(ld_stream_open(st, LD_S_LABELS));
        if (st->parallel) {
            CN_TRY(ld_stream_open(st, LD_S_NODE_INDEX));
        } else {
            CN_TRY(store_tree_build_open(txn, FMT_KS_NODE, st->instance, 0, &st->build));
            st->build_open = true;
        }
        st->sub = 1;
    }
    while (st->sub != 6) {
        if (!st->rec_loaded && st->nmap.elem) {
            if (st->at == st->n_nodes) break;
            CN_TRY(ld_vec_get(&st->nmap, st->at, pay + LD_NODE_LABELS_AT));
            memcpy(pay + LD_NODE_PROPS_AT + 8, pay + LD_NODE_PROPS_AT, 8);
            memcpy(pay + LD_NODE_PROPS_AT, pay + LD_NODE_LABELS_AT + 8, 8);
            memset(pay + LD_NODE_DATA_AT, 0, 16);
            st->cur_id = st->base_id + st->at++;
            st->rec_loaded = true;
            st->sub = 2;
        }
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
            CN_TRY(ld_node_props(st));
            // Interning can wait. The property stream must see the row only once.
            st->sub = 7;
        }
        if (st->sub == 7) {
            // The last set's ids are the cache: a node whose set equals it reuses its id, with no store read.
            uint64_t *ids = st->aux.ptr;
            if (st->set_len <= LD_SET_CACHE_MAX) CN_TRY(ld_vec_read(&st->prop_ids, 0, st->set_len, ids));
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
            if (st->parallel)
                CN_TRY(ld_put_var(st, LD_S_NODE_INDEX, key + 10, 8, value, sizeof value));
            else
                CN_TRY(store_tree_build_add(&st->build, &st->wait, (cn_slice){key, sizeof key},
                                            (cn_slice){value, sizeof value}, false));
            st->sub = 4;
        }
        if (st->sub == 4) {
            // Label records: (label, node).
            for (uint32_t i = 0; i < st->nlab; i++) {
                uint64_t id, index;
                CN_TRY(ld_vec_get(&st->label_ids, i, &id));
                CN_TRY(ld_label_index(st, id, &index));
                uint8_t key[16];
                put_u64be(key, id);
                put_u64be(key + 8, st->cur_id);
                CN_TRY(ld_put_var(st, LD_S_LABELS, key, sizeof key, pay, 0));
                CN_TRY(ld_count_at(&st->labels, index));
            }
            st->rec_loaded = false;
            st->sub = 2;
        }
    }
    if (st->parallel) {
        if (st->sub != 6) {
            ld_reader_close(st, 0);
            CN_TRY(ld_stream_seal(st, LD_S_NODE_INDEX));
            CN_TRY(ld_radix_sort(st, LD_S_NODE_INDEX, 8));
            st->sub = 6;
        }
        CN_TRY(ld_build_tree(st, LD_S_NODE_INDEX, FMT_KS_NODE, 8, false, 0));
    } else {
        CN_TRY(store_tree_build_end(&st->build, &st->wait, &st->refs[0]));
        st->build_open = false;
        ld_reader_close(st, 0);
    }
    ld_vec_close(&st->nmap);
    if (!st->rels_early) {
        ld_vec_close(&st->side);
        st->side_len = 0;
        CN_TRY(ld_vec_open(st, &st->side, 1));
    }
    CN_TRY(ld_stream_seal(st, LD_S_PROPS));
    CN_TRY(ld_stream_seal(st, LD_S_LABELS));
    return CN_OK;
}

/* missing 'create': each relationship end joins the node sorter as a candidate, a node row of its key label holding the
 * key columns as the label's key properties, which the ids pass keeps only when no row of the load and no node of the
 * graph holds the key. A key label whose key properties the graph does not know (append mode) gets none: its ends stay
 * missing and fail as such. */
static cn_status end_candidates(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *vals = st->pay.ptr;
    uint8_t *out = st->aux.ptr;
    // The key labels' label indexes and key property indexes, a label at a time: a wait runs the same one again.
    for (; st->at < st->n_keylabels; st->at++) {
        struct ld_keylabel kl = {0};
        CN_TRY(ld_vec_get(&st->keylabels, st->at, &kl));
        uint64_t id = 0;
        CN_TRY(ld_intern_name(st, FMT_NAME_LABEL, kl.name, &id));
        CN_TRY(ld_label_index(st, id, &kl.label_index));
        CN_TRY(ld_vec_put(&st->keylabels, st->at, &kl));
        for (uint64_t k = 0; k < kl.props_n; k++) {
            uint64_t prop = 0, index = 0;
            CN_TRY(ld_vec_get(&st->kprops, kl.props_at + k, &prop));
            CN_TRY(ld_prop_index(st, prop, &index));
            CN_TRY(ld_vec_put(&st->kpidx, kl.props_at + k, &index));
        }
    }
    CN_TRY(ld_reader_open(st, 0, LD_S_ENDS));
    for (;;) {
        uint32_t klen = 0, vlen = 0;
        const cn_status status = ld_read_var(st, 0, work, &klen, vals, &vlen, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF)
            break;
        CN_TRY(status);
        if (klen < 8 || vlen != 16) return CN_ERR_CORRUPT_TEMP;
        struct ld_keylabel kl = {0};
        CN_TRY(ld_vec_get(&st->keylabels, get_u64be(work), &kl));
        const bool skip = st->append && kl.props_n == 0;
        const uint64_t seq = LD_CANDIDATE - st->n_cands++;
        put_u64le(out, seq);
        put_u64le(out + 8, LD_CANDIDATE);
        put_u64le(out + LD_NODE_LABELS_AT, st->side_len);
        CN_TRY(ld_append_bytes(st, &kl.label_index, sizeof kl.label_index));
        put_u64le(out + LD_NODE_LABELS_AT + 8, st->side_len);
        memcpy(out + LD_NODE_PROPS_AT, vals, 16);
        memset(out + LD_NODE_DATA_AT, 0, 16);
        uint64_t at = get_u64le(vals), end = get_u64le(vals + 8);
        for (uint64_t k = 0; at < end; k++) {
            struct ld_field field;
            uint64_t start = at;
            CN_TRY(ld_next_field(st, &at, end, &field));
            if (k < kl.props_n) {
                uint64_t index;
                uint8_t bytes[8];
                CN_TRY(ld_vec_get(&st->kpidx, kl.props_at + k, &index));
                put_u64le(bytes, index);
                CN_TRY(pc_array_write_run(&st->side.arr, start, 8, bytes));
            } else {
                if (k == kl.props_n) put_u64le(out + LD_NODE_PROPS_AT + 8, start);
                if (field.bytes[0] == FMT_TAG_LOB_REF) {
                    lob_loc loc;
                    memcpy(&loc, field.bytes + 1, sizeof loc);
                    lob_drop_temp(&st->exec->run, &loc);
                }
            }
        }
        if (!skip) CN_TRY(ld_sort_add(st, work, klen, seq, out, LD_NODE_SIZE));
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_ENDS);
    return CN_OK;
}

// The rank map proves keys strictly increasing within each label. Scatter only the
// side ranges by label, in input order. Without data labels the two ranges touch.
static cn_status rank_nodes(struct ld_state *st)
{
    uint64_t count = 0;
    for (uint64_t i = 0; i < st->n_keylabels; i++) {
        struct ld_keylabel label;
        CN_TRY(ld_vec_get(&st->keylabels, i, &label));
        if (!label.count) return CN_OK;
        label.base = count;
        count += label.count;
        CN_TRY(ld_vec_put(&st->keylabels, i, &label));
    }
    if (count != st->n_nodes) return CN_OK;
    CN_TRY(ld_vec_open(st, &st->nmap, 24));
    CN_TRY(ld_reader_open(st, 0, LD_S_NROWS));
    uint8_t *key = st->work.ptr, *pay = st->pay.ptr;
    for (uint64_t i = 0; i < count; i++) {
        uint32_t klen, plen;
        CN_TRY(ld_read_var(st, 0, key, &klen, pay, &plen, SORT_RECORD_MAX, LD_NODE_DATA_AT));
        if (klen < 8 || plen != LD_NODE_DATA_AT) return CN_ERR_CORRUPT_TEMP;
        uint64_t rank = get_u64be(key);
        struct ld_keylabel label;
        CN_TRY(ld_vec_get(&st->keylabels, rank, &label));
        memcpy(pay + LD_NODE_PROPS_AT, pay + LD_NODE_PROPS_AT + 8, 8);
        CN_TRY(ld_vec_put(&st->nmap, label.base++, pay + LD_NODE_LABELS_AT));
        CN_TRY(ld_vec_put(&st->keylabels, rank, &label));
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_NROWS);
    ld_stream_drop(st, LD_S_IDS_SORTED);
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
        if (st->rank_map && st->n_nodes && !st->label_occ && !st->append) {
            CN_TRY(rank_nodes(st));
            if (st->nmap.elem) return CN_OK;
        }
        CN_TRY(ld_reader_open(st, 0, LD_S_NROWS));
        CN_TRY(ld_reader_open(st, 1, LD_S_IDS_SORTED));
        CN_TRY(ld_key_sort_open(st));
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
            if (plen != LD_NODE_DATA_AT) return CN_ERR_CORRUPT_TEMP;
            memcpy(out, pay, plen);
            put_u64le(out + LD_NODE_DATA_AT, st->side_len);
            if (st->have_ids && st->ids_seq < seq) return CN_ERR_CORRUPT_TEMP;
            while (st->have_ids && st->ids_seq == seq) {
                uint64_t index;
                CN_TRY(ld_label_index(st, st->ids_id, &index));
                CN_TRY(ld_append_bytes(st, &index, sizeof index));
                CN_TRY(ld_ids_advance(st));
            }
            put_u64le(out + LD_NODE_DATA_AT + 8, st->side_len);
            const uint32_t out_len = LD_NODE_SIZE;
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
        st->at = 0;
        st->sub = 3;
    }
    if (st->sub == 3 && st->stream_open[LD_S_ENDS])
        CN_TRY(end_candidates(st));
    st->sub = 4;
    return ld_stream_seal(st, LD_S_NOKEY);
}
