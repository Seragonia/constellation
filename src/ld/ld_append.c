/* The append mode: a load into a graph that holds nodes. Its rows go through the store's writes in the statement's
 * transaction. The node records keep their ranks; nmap takes the id the store gives each node, and the property and
 * relationship writes use those ids. The store keeps the labels, the reverse and type entries and the statistics. */
#include <stdio.h>
#include <string.h>

#include "ld_internal.h"
#include "val.h"

/* A record's value: its encoding at at, or a temp large value's locator. A large value is held in lob until its store
 * call completed, so the store copies it from there. */
static cn_status record_value(struct ld_state *st, const uint8_t *at, uint32_t n, val_ref *out)
{
    if (n > 0 && at[0] == FMT_TAG_LOB_REF) {
        if (n != 1 + sizeof(lob_loc)) return CN_ERR_CORRUPT_TEMP;
        if (!st->lob_held) {
            memcpy(st->lob.u.raw, at + 1, sizeof(lob_loc));
            st->lob.tag = FMT_TAG_LOB_REF;
            st->lob_held = true;
        }
        *out = st->lob;
        return CN_OK;
    }
    base_cursor cur = {at, at + n};
    if (!val_decode(&cur, out)) return CN_ERR_CORRUPT_TEMP;
    return CN_OK;
}

/* One property value set on owner. The record stays loaded across a wait, so the same call runs again. */
static cn_status put_prop(struct ld_state *st, const struct store_owner *owner, uint64_t prop, const uint8_t *at,
                          uint32_t n)
{
    val_ref value = {0};
    CN_TRY(record_value(st, at, n, &value));
    if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
    const cn_status status = store_prop_set(st->exec->txn, &st->wst, &st->wait, owner, prop, &value);
    st->wait_armed = status == CN_WAIT;
    CN_TRY(status);
    if (st->lob_held) {
        lob_drop_temp(&st->exec->run, (const lob_loc *)(const void *)st->lob.u.raw);
        st->lob_held = false;
    }
    return CN_OK;
}

/* A node source names its key label: its stored key columns are the label's key properties, in column order. A key column
 * that is not stored makes the label one that no existing node matches. Every source naming the label names the same
 * properties. Parse, in append mode. */
cn_status ld_key_declare(struct ld_state *st)
{
    struct ld_keylabel kl = {0};
    CN_TRY(ld_vec_get(&st->keylabels, st->key_rank, &kl));
    if (kl.key_only)
        return CN_OK;
    kl.node_source = true;
    uint64_t stored = 0;
    for (uint64_t i = 0; i < st->n_cols; i++) {
        struct ld_col col = {0};
        CN_TRY(ld_vec_get(&st->cols, i, &col));
        if (col.role == LD_COL_KEY)
            stored++;
    }
    if (stored < st->n_keycols) {
        kl.key_only = true;
        kl.props_n = 0;
        return ld_vec_put(&st->keylabels, st->key_rank, &kl);
    }
    const bool first = kl.props_n == 0;
    const uint64_t at = st->n_kprops;
    uint64_t k = 0;
    for (uint64_t i = 0; i < st->n_cols; i++) {
        struct ld_col col = {0};
        CN_TRY(ld_vec_get(&st->cols, i, &col));
        if (col.role != LD_COL_KEY)
            continue;
        struct ld_prop prop = {0};
        CN_TRY(ld_vec_get(&st->props, col.prop, &prop));
        if (first) {
            CN_TRY(ld_vec_put(&st->kprops, st->n_kprops++, &prop.id));
        } else {
            uint64_t id = 0;
            if (k >= kl.props_n)
                return ld_fail(st, CN_ERR_ARGUMENT, "the node sources of one key label name different key properties");
            CN_TRY(ld_vec_get(&st->kprops, kl.props_at + k, &id));
            if (id != prop.id)
                return ld_fail(st, CN_ERR_ARGUMENT, "the node sources of one key label name different key properties");
        }
        k++;
    }
    if (first) {
        kl.props_at = at;
        kl.props_n = k;
    } else if (k != kl.props_n) {
        return ld_fail(st, CN_ERR_ARGUMENT, "the node sources of one key label name different key properties");
    }
    return ld_vec_put(&st->keylabels, st->key_rank, &kl);
}

/* A key label that no node source of the load names: the graph's one uniqueness or node key constraint on the label, with
 * as many properties as the key has, gives its key properties; with none or several, the label has no key. */
static cn_status constraint_key(struct ld_state *st, uint64_t rank)
{
    struct ld_keylabel kl = {0};
    CN_TRY(ld_vec_get(&st->keylabels, rank, &kl));
    if (kl.node_source)
        return CN_OK;
    struct txn *txn = st->exec->txn;
    struct val_reader reader;
    struct base_src name;
    CN_TRY(ld_text_src(&st->exec->run, &kl.name, &reader, &name));
    bool found = false;
    uint64_t label = 0;
    CN_TRY(store_name_find(txn, FMT_NAME_LABEL, &name, &found, &label));
    if (!found)
        return CN_OK;
    struct store_cat_cursor cur = {0};
    store_constraints_open(txn, st->instance, &cur);
    struct cat_entry entry = {0};
    struct cat_constraint pick = {0};
    uint64_t matches = 0;
    cn_status status = CN_OK;
    while ((status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        if (entry.kind != CAT_CONSTRAINT)
            continue;
        struct cat_constraint con = {0};
        CN_TRY(store_cat_constraint_decode(&entry, &con));
        const bool keyed = con.kind == CAT_CONSTRAINT_UNIQUE || con.kind == CAT_CONSTRAINT_NODE_KEY;
        if (!keyed || con.element != CAT_ELEM_NODE || con.label != label || (uint64_t)con.n_props != kl.arity)
            continue;
        pick = con;
        matches++;
    }
    if (status != CN_EOF)
        return status;
    if (matches != 1)
        return CN_OK;
    kl.props_at = st->n_kprops;
    for (uint64_t i = 0; i < pick.n_props; i++)
        CN_TRY(ld_vec_put(&st->kprops, st->n_kprops++, &pick.props[i]));
    kl.props_n = pick.n_props;
    return ld_vec_put(&st->keylabels, rank, &kl);
}

/* A node already in the graph under the key label of rank: its key as a load row's key is built, the rank and then each
 * key property's value through ld_encode_key, and its record is its real id. A node without one of the key's properties
 * has no key. */
static cn_status existing_key(struct ld_state *st, const struct ld_keylabel *kl, uint64_t rank, uint64_t node)
{
    uint8_t *work = st->work.ptr;
    uint8_t *val = st->aux.ptr;
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = st->instance, .node = node};
    put_u64be(work, rank);
    uint32_t key_len = 8;
    for (uint64_t k = 0; k < kl->props_n; k++) {
        uint64_t prop = 0;
        CN_TRY(ld_vec_get(&st->kprops, kl->props_at + k, &prop));
        uint32_t len = 0;
        bool is_lob = false, found = false;
        CN_TRY(store_element_prop(st->exec->txn, &owner, prop, val, &len, &is_lob, &found));
        if (!found)
            return CN_OK;
        if (is_lob)
            return ld_fail(st, CN_ERR_UNSUPPORTED, "a key property above 1,000 bytes of a node in the graph is not available yet");
        base_cursor cur = {val, val + len};
        val_ref value = {0};
        if (!val_decode(&cur, &value))
            return CN_ERR_CORRUPT_PAGE;
        uint32_t part = 0;
        CN_TRY(ld_encode_key(st, &value, work + key_len, SORT_RECORD_MAX - key_len, &part));
        key_len += part;
    }
    uint8_t id[8];
    put_u64le(id, node);
    return ld_sort_add(st, work, key_len, 0, id, sizeof id);
}

/* The nodes of the key label of rank that the graph holds, from ex_node on: the rows of KS_LABEL for the label's id. */
static cn_status existing_nodes(struct ld_state *st, const struct ld_keylabel *kl, uint64_t rank)
{
    struct txn *txn = st->exec->txn;
    const struct base_src name = base_src_slice(&kl->name);
    bool found = false;
    uint64_t label = 0;
    CN_TRY(store_name_find(txn, FMT_NAME_LABEL, &name, &found, &label));
    if (!found)
        return CN_OK;
    // Keys are the tag, the graph, the label and the node, all big-endian; the range is the label's from ex_node on.
    uint8_t low[26], high[18];
    low[0] = (uint8_t)(FMT_KS_LABEL >> 8);
    low[1] = (uint8_t)FMT_KS_LABEL;
    put_u64be(low + 2, st->instance);
    put_u64be(low + 10, label);
    put_u64be(low + 18, st->ex_node);
    memcpy(high, low, sizeof high);
    put_u64be(high + 10, label + 1);
    struct store_iter *iter = (struct store_iter *)(void *)st->batch.ptr;
    CN_TRY(store_iter_open(iter, txn, &st->exec->run, FMT_KS_LABEL, st->instance, 0, (cn_slice){low, sizeof low},
                           (cn_slice){high, sizeof high}, nullptr));
    cn_status status = CN_OK;
    for (;;) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(iter, &rows);
        if (status != CN_OK)
            break;
        for (uint32_t i = 0; i < rows->n; i++) {
            const cn_slice key = rows->row[i].key;
            if (key.len != sizeof low) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            const uint64_t node = get_u64be(key.ptr + 18);
            st->ex_node = node + 1;
            status = existing_key(st, kl, rank, node);
            if (status != CN_OK)
                break;
        }
        if (status != CN_OK)
            break;
    }
    store_iter_close(iter);
    return status == CN_EOF ? CN_OK : status;
}

/* The existing nodes of every key label with key properties, into the node sorter. A label no node source names takes its
 * key from the graph's constraint first. */
cn_status ld_append_existing(struct ld_state *st)
{
    for (; st->ex_rank < st->n_keylabels; st->ex_rank++) {
        CN_TRY(constraint_key(st, st->ex_rank));
        struct ld_keylabel kl = {0};
        CN_TRY(ld_vec_get(&st->keylabels, st->ex_rank, &kl));
        if (kl.props_n != 0)
            CN_TRY(existing_nodes(st, &kl, st->ex_rank));
        st->ex_node = 0;
    }
    return CN_OK;
}

/* A relationship row whose end has no node of the load: in append mode, a label with no key properties cannot be matched
 * with the nodes already in the graph, which the message says; otherwise the end has no node. */
cn_status ld_end_missing(struct ld_state *st, uint64_t rank, uint64_t seq, const char *end)
{
    struct ld_keylabel kl = {0};
    CN_TRY(ld_vec_get(&st->keylabels, rank, &kl));
    const unsigned long long row = seq & (LD_ROWS_PER_SOURCE_MAX - 1), source = seq >> 48;
    char message[512];
    uint8_t head[256];
    uint32_t shown = 0;
    if (st->append && kl.props_n == 0) {
        CN_TRY(ld_text_head(&st->exec->run, kl.name, head, sizeof head, &shown));
        snprintf(message, sizeof message,
                 "relationship row %llu of source %llu: its end's label %.*s has no declared key in the graph, so nodes "
                 "already in the graph cannot be matched",
                 row, source, (int)shown, (const char *)head);
    } else {
        snprintf(message, sizeof message, "relationship row %llu of source %llu has no %s node", row, source, end);
    }
    return ld_fail(st, CN_ERR_CONSTRAINT, message);
}

static cn_status id_take(void *ctx, uint64_t id)
{
    struct ld_state *st = ctx;
    return ld_vec_put(&st->set_ids, st->rep_n++, &id);
}

static cn_status id_at(void *ctx, uint64_t idx, uint64_t *id)
{
    struct ld_state *st = ctx;
    return ld_vec_get(&st->set_ids, st->rep_at + idx, id);
}

/* The properties of the replaced node that its row does not set: the row's ids are sorted in the aux slab. */
struct prop_keep {
    struct ld_state *st;
    const uint64_t *ids;
    uint32_t n;
};

static cn_status prop_take(void *ctx, uint64_t prop, cn_slice, bool)
{
    const struct prop_keep *keep = ctx;
    uint32_t low = 0, high = keep->n;
    while (low < high) {
        const uint32_t mid = low + (high - low) / 2;
        if (keep->ids[mid] < prop)
            low = mid + 1;
        else
            high = mid;
    }
    return low < keep->n && keep->ids[low] == prop ? CN_OK : id_take(keep->st, prop);
}

/* The node's existing labels, then their union with the row's (sorted in cells), into set_ids; whether it adds any. */
static cn_status replaced_labels(struct ld_state *st, const struct store_owner *owner, bool *adds)
{
    st->rep_n = 0;
    CN_TRY(store_element_labels(st->exec->txn, owner, id_take, st));
    const uint64_t had = st->rep_n;
    const uint64_t *row = (const uint64_t *)(const void *)st->cells.ptr;
    uint64_t i = 0;
    uint32_t j = 0;
    while (i < had || j < st->nlab) {
        uint64_t old = UINT64_MAX;
        if (i < had)
            CN_TRY(ld_vec_get(&st->set_ids, i, &old));
        uint64_t id = old;
        if (j < st->nlab && row[j] <= old) {
            id = row[j];
            i += row[j] == old;
            j++;
        } else {
            i++;
        }
        CN_TRY(id_take(st, id));
    }
    st->rep_at = had;
    *adds = st->rep_n - had != had;
    return CN_OK;
}

/* The ids of the row's properties, sorted into aux, then the node's other properties into set_ids. */
static cn_status replaced_props(struct ld_state *st, const struct store_owner *owner)
{
    uint64_t *ids = (uint64_t *)(void *)st->aux.ptr;
    const uint8_t *pay = st->pay.ptr;
    uint32_t n = 0;
    for (uint32_t pos = LD_NODE_LABELS_AT + 8 * get_u32le(pay + 16); pos + 12 <= st->rec_len;
         pos += 12 + get_u32le(pay + pos + 8)) {
        struct ld_prop prop = {0};
        CN_TRY(ld_vec_get(&st->props, get_u64le(pay + pos), &prop));
        ids[n++] = prop.id;
    }
    ld_ids_sort(ids, n);
    struct prop_keep keep = {st, ids, n};
    st->rep_n = 0;
    st->rep_at = 0;
    return store_element_props(st->exec->txn, owner, prop_take, &keep);
}

/* A row that replaces a node of the graph (duplicates 'last'): the node gets the row's labels added and loses the
 * properties the row does not set; BUILD_PROPS then sets the row's. Steps 6 to 10 of ld_append_nodes. */
static cn_status replace_node(struct ld_state *st, uint64_t node)
{
    struct txn *txn = st->exec->txn;
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = st->instance, .node = node};
    if (st->sub == 6) {
        bool adds = false;
        CN_TRY(replaced_labels(st, &owner, &adds));
        st->sub = adds ? 7 : 9;
    }
    if (st->sub == 7) {
        if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
        const cn_status status = store_intern_set_each(txn, &st->wst, &st->wait, FMT_NAME_LABEL_SET,
                                                       st->rep_n - st->rep_at, id_at, st, &st->label_set);
        st->wait_armed = status == CN_WAIT;
        CN_TRY(status);
        st->sub = 8;
    }
    if (st->sub == 8) {
        if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
        const cn_status status = store_node_set_labels(txn, &st->wst, &st->wait, st->instance, node, st->label_set);
        st->wait_armed = status == CN_WAIT;
        CN_TRY(status);
        st->sub = 9;
    }
    if (st->sub == 9) {
        CN_TRY(replaced_props(st, &owner));
        st->sub = 10;
    }
    const val_ref null = {.tag = FMT_TAG_NULL};
    for (; st->rep_at < st->rep_n; st->rep_at++) {
        uint64_t prop = 0;
        CN_TRY(ld_vec_get(&st->set_ids, st->rep_at, &prop));
        if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
        const cn_status status = store_prop_set(txn, &st->wst, &st->wait, &owner, prop, &null);
        st->wait_armed = status == CN_WAIT;
        CN_TRY(status);
    }
    return ld_vec_put(&st->nmap, st->cur_id, &node);
}

/* NODE_BUILD: each node of NODES, in rank order, is created by the store with its label set; nmap takes its id. The
 * property records keep the rank, as the fast path's PROPS do. */
cn_status ld_append_nodes(struct ld_state *st)
{
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_NODES));
        CN_TRY(ld_stream_open(st, LD_S_PROPS));
        st->rec_loaded = false;
        st->sub = 1;
    }
    for (;;) {
        if (!st->rec_loaded) {
            uint8_t head[12];
            cn_status status = ld_read(st, 0, head, sizeof head);
            if (status == CN_EOF) break;
            CN_TRY(status);
            const uint32_t len = get_u32le(head + 8);
            if (len > LD_PAYLOAD_MAX) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(ld_read(st, 0, pay, len));
            st->cur_id = get_u64le(head);
            st->rec_len = len;
            st->rec_loaded = true;
            st->sub = 2;
        }
        if (st->sub == 2) {
            CN_TRY(ld_node_labels(st));
            st->sub = get_u64le(pay + 8) >> 63 ? 6 : 5;
        }
        if (st->sub >= 6) {
            CN_TRY(replace_node(st, get_u64le(pay + 8) & ~(1ull << 63)));
            st->sub = 4;
        }
        if (st->sub == 5) {
            CN_TRY(ld_node_label_set(st));
            st->sub = 3;
        }
        if (st->sub == 3) {
            if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
            uint64_t node = 0;
            const cn_status status =
                store_node_create(st->exec->txn, &st->wst, &st->wait, st->instance, st->label_set, &node);
            st->wait_armed = status == CN_WAIT;
            CN_TRY(status);
            CN_TRY(ld_vec_put(&st->nmap, st->cur_id, &node));
            st->sub = 4;
        }
        if (st->sub == 4) {
            CN_TRY(ld_node_props(st));
            st->rec_loaded = false;
            st->sub = 1;
        }
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_NODES);
    return ld_stream_seal(st, LD_S_PROPS);
}

/* BUILD_PROPS: each record of PROPS_SORTED, (property, rank) and its value, is set on the node the rank names. */
cn_status ld_append_props(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_PROPS_SORTED));
        st->rec_loaded = false;
        st->sub = 1;
    }
    for (;;) {
        if (!st->rec_loaded) {
            uint32_t klen = 0;
            const cn_status status =
                ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &st->rec_len, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
            if (status == CN_EOF) break;
            CN_TRY(status);
            if (klen != LD_KEY_BYTES) return CN_ERR_CORRUPT_TEMP;
            st->rec_loaded = true;
        }
        uint64_t node = 0;
        CN_TRY(ld_vec_get(&st->nmap, get_u64be(work + WORK_KEY_AT + 8), &node));
        const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = st->instance, .node = node};
        CN_TRY(put_prop(st, &owner, get_u64be(work + WORK_KEY_AT), pay, st->rec_len));
        st->rec_loaded = false;
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_PROPS_SORTED);
    return CN_OK;
}

/* REL_BUILD_OUT: each relationship of END2_SORTED is created by the store between its real ends. Its property records
 * go to EPROPS with the owner's real ids in front of the value. */
cn_status ld_append_rels(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    uint8_t *aux = st->aux.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_END2_SORTED));
        CN_TRY(ld_stream_open(st, LD_S_EPROPS));
        st->rec_loaded = false;
        st->sub = 1;
    }
    for (;;) {
        if (!st->rec_loaded) {
            uint32_t klen = 0;
            const cn_status status =
                ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &st->rec_len, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
            if (status == CN_EOF) break;
            CN_TRY(status);
            if (klen != 32) return CN_ERR_CORRUPT_TEMP;
            st->rec_loaded = true;
            st->sub = 3;
        }
        if (st->sub == 3) {
            uint64_t src = 0, dst = 0;
            CN_TRY(ld_append_node(st, get_u64be(work + WORK_KEY_AT), &src));
            CN_TRY(ld_append_node(st, get_u64be(work + WORK_KEY_AT + 16), &dst));
            if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
            const cn_status status = store_rel_create(st->exec->txn, &st->wst, &st->wait, st->instance, src,
                                                      get_u64be(work + WORK_KEY_AT + 8), dst, &st->cur_id);
            st->wait_armed = status == CN_WAIT;
            CN_TRY(status);
            st->sub = 4;
        }
        if (st->sub == 4) {
            uint64_t src = 0, dst = 0;
            CN_TRY(ld_append_node(st, get_u64be(work + WORK_KEY_AT), &src));
            CN_TRY(ld_append_node(st, get_u64be(work + WORK_KEY_AT + 16), &dst));
            const uint64_t type = get_u64be(work + WORK_KEY_AT + 8);
            uint32_t pos = 0;
            while (pos < st->rec_len) {
                struct ld_count prop = {0};
                CN_TRY(ld_vec_get(&st->rprops, get_u64le(pay + pos), &prop));
                const uint32_t enc_len = get_u32le(pay + pos + 8);
                uint8_t key[16];
                put_u64be(key, prop.id);
                put_u64be(key + 8, st->cur_id);
                put_u64le(aux, src);
                put_u64le(aux + 8, type);
                put_u64le(aux + 16, dst);
                memcpy(aux + 24, pay + pos + 12, enc_len);
                CN_TRY(ld_put_var(st, LD_S_EPROPS, key, sizeof key, aux, 24 + enc_len));
                pos += 12 + enc_len;
            }
            st->rec_loaded = false;
            st->sub = 1;
        }
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_END2_SORTED);
    return ld_stream_seal(st, LD_S_EPROPS);
}

/* BUILD_EPROPS: each record of EPROPS_SORTED, (property, relationship id) with the relationship's real ends and its
 * value, is set on the relationship. */
cn_status ld_append_eprops(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_EPROPS_SORTED));
        st->rec_loaded = false;
        st->sub = 1;
    }
    for (;;) {
        if (!st->rec_loaded) {
            uint32_t klen = 0;
            const cn_status status =
                ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &st->rec_len, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
            if (status == CN_EOF) break;
            CN_TRY(status);
            if (klen != LD_KEY_BYTES || st->rec_len < 24) return CN_ERR_CORRUPT_TEMP;
            st->rec_loaded = true;
        }
        const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP,
                                          .graph = st->instance,
                                          .node = get_u64le(pay),
                                          .type = get_u64le(pay + 8),
                                          .dst = get_u64le(pay + 16),
                                          .rel_id = get_u64be(work + WORK_KEY_AT + 8)};
        CN_TRY(put_prop(st, &owner, get_u64be(work + WORK_KEY_AT), pay + 24, st->rec_len - 24));
        st->rec_loaded = false;
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_EPROPS_SORTED);
    return CN_OK;
}
