/* The append mode: a load into a graph that already holds nodes. Its rows go through the store's writes in the
 * statement's transaction. The node records keep their ranks. nmap takes the id that the store gives each node, and the
 * property and relationship writes use those ids. The store maintains the labels, the reverse and type entries, and the
 * statistics. */
#include <stdio.h>
#include <string.h>

#include "ld_internal.h"
#include "val.h"

/* The value of a record: its encoding at at, or the locator of a temp large value. A large value is held in lob until
 * its store call has completed, so that the store can copy it from there. */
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

/* Sets one property value on owner. The record stays loaded across a wait, so the same call can run again. */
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

/* node source names key label:   * key label's stored key columns are its key properties, in the same order.   * all
 * sources that name the label, name the same properties.   * parse, in append mode. */
cn_status ld_key_declare(struct ld_state *st)
{
    struct ld_keylabel kl = {0};
    CN_TRY(ld_vec_get(&st->keylabels, st->key_rank, &kl));
    kl.node_source = true;
    const bool first = kl.props_n == 0;
    const uint64_t at = st->n_kprops;
    uint64_t k = 0;
    for (uint64_t i = 0; i < st->n_cols; i++) {
        struct ld_col col = {0};
        CN_TRY(ld_vec_get(&st->cols, i, &col));
        if (!col.key) continue;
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

/* The graph's id of the key label's name. */
static cn_status label_find(struct ld_state *st, const struct ld_keylabel *kl, bool *found, uint64_t *label)
{
    struct val_reader reader;
    struct base_src name;
    CN_TRY(ld_text_src(&st->exec->run, &kl->name, &reader, &name));
    return store_name_find(st->exec->txn, FMT_NAME_LABEL, &name, found, label);
}

/* The next uniqueness or node key constraint of cur on label with n_props properties. */
static cn_status key_constraint_next(struct txn *txn, struct store_cat_cursor *cur, uint64_t label, uint64_t n_props,
                                     struct cat_constraint *con)
{
    struct cat_entry entry = {0};
    for (;;) {
        CN_TRY(store_constraints_next(txn, cur, &entry));
        if (entry.kind != CAT_CONSTRAINT) continue;
        CN_TRY(store_cat_constraint_decode(&entry, con));
        const bool keyed = con->kind == CAT_CONSTRAINT_UNIQUE || con->kind == CAT_CONSTRAINT_NODE_KEY;
        if (keyed && con->element == CAT_ELEM_NODE && con->label == label && con->n_props == n_props) return CN_OK;
    }
}

/* A key label that no node source of the load names. Its key properties come from the graph's only uniqueness or node
 * key constraint on the label that has as many properties as the key. With no such constraint, or several, the label
 * has no key. */
static cn_status constraint_key(struct ld_state *st, uint64_t rank)
{
    struct ld_keylabel kl = {0};
    CN_TRY(ld_vec_get(&st->keylabels, rank, &kl));
    if (kl.node_source || kl.props_n != 0) return CN_OK;
    struct txn *txn = st->exec->txn;
    bool found = false;
    uint64_t label = 0;
    CN_TRY(label_find(st, &kl, &found, &label));
    if (!found) return CN_OK;
    struct store_cat_cursor cur = {0};
    store_constraints_open(txn, st->instance, &cur);
    struct cat_constraint con, pick = {0};
    uint64_t matches = 0;
    cn_status status = CN_OK;
    while ((status = key_constraint_next(txn, &cur, label, kl.arity, &con)) == CN_OK) {
        pick = con;
        matches++;
    }
    if (status != CN_EOF) return status;
    if (matches != 1) return CN_OK;
    kl.props_at = st->n_kprops;
    for (uint64_t i = 0; i < pick.n_props; i++) CN_TRY(ld_vec_put(&st->kprops, st->n_kprops++, &pick.props[i]));
    kl.props_n = pick.n_props;
    return ld_vec_put(&st->keylabels, rank, &kl);
}

/* A node already in the graph under the key label of rank. Its key is built like that of a load row, from the rank and
 * then the value of each key property, through ld_encode_key. Its record is its real id. A node that lacks one of the
 * key's properties has no key. */
static cn_status existing_key(struct ld_state *st, const struct ld_keylabel *kl, uint64_t rank, uint64_t node)
{
    st->ex_read++;
    uint8_t *work = st->work.ptr;
    uint8_t *val = st->aux.ptr;
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = st->instance, .node = node};
    base_put_be64(work, rank);
    uint32_t key_len = 8;
    for (uint64_t k = 0; k < kl->props_n; k++) {
        uint64_t prop = 0;
        CN_TRY(ld_vec_get(&st->kprops, kl->props_at + k, &prop));
        uint32_t len = 0;
        bool is_lob = false, found = false;
        CN_TRY(store_element_prop(st->exec->txn, &owner, prop, val, &len, &is_lob, &found));
        if (!found) return CN_OK;
        val_ref value;
        CN_TRY(store_row_value(st->exec->txn, (cn_slice){val, len}, is_lob, &value));
        CN_TRY(ld_encode_key(st, &value, work, &key_len));
    }
    uint8_t id[8];
    base_put_le64(id, node);
    return ld_sort_add(st, work, key_len, 0, id, sizeof id);
}

/* The next probe of the key label of rank from *at on, its bytes in pay; CN_EOF after the last. */
static cn_status probe_next(struct ld_state *st, uint64_t rank, uint64_t *at, uint32_t *low_len, uint32_t *high_len)
{
    while (*at < st->probes_len) {
        uint8_t head[16];
        CN_TRY(ld_vec_read(&st->probes, *at, sizeof head, head));
        *low_len = base_le32(head + 8);
        *high_len = base_le32(head + 12);
        const uint64_t bytes = *at + sizeof head;
        *at = bytes + *low_len + *high_len;
        if (base_le64(head) == rank) return ld_vec_read(&st->probes, bytes, *low_len + *high_len, st->pay.ptr);
    }
    return CN_EOF;
}

struct mark_sink {
    struct val_sink sink;
    base_siphash sip;
    uint8_t head[8];
    uint32_t len;
};

static cn_status mark_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct mark_sink *out = (struct mark_sink *)(void *)sink;
    for (uint32_t i = 0; i < n && out->len < sizeof out->head; i++) out->head[out->len++] = bytes[i];
    base_siphash_update(&out->sip, bytes, n);
    return CN_OK;
}

/* The first 8 bytes of value's key, which the zone maps of KS_NPROP bound, and the hash of the whole key: the same for
 * equal values. CN_ERR_TYPE for a value no key has. */
static cn_status value_mark(struct ld_state *st, const val_ref *value, uint64_t *head, uint64_t *hash)
{
    static const uint8_t zero[16] = {0}; // two values of one hash cost the read of a node's key, nothing more
    struct mark_sink out = {.sink = {mark_write}};
    base_siphash_init(&out.sip, zero, 1, 3, false);
    CN_TRY(val_key(value, VAL_CMP_CYPHER, st->exec->run.pool, &out.sink));
    *head = base_be64(out.head);
    *hash = base_siphash_final(&out.sip, nullptr);
    return CN_OK;
}

/* The hashes of the load keys of an LD_KEYED_SCAN label, sorted, into found, and their lowest and highest head. */
static cn_status load_marks(struct ld_state *st, uint64_t rank, uint64_t *first, uint64_t *last)
{
    uint32_t low_len = 0, high_len = 0;
    cn_status status = CN_OK;
    st->n_found = 0;
    *first = UINT64_MAX;
    *last = 0;
    for (uint64_t at = 0; (status = probe_next(st, rank, &at, &low_len, &high_len)) == CN_OK;) {
        const uint64_t head = base_le64(st->pay.ptr), hash = base_le64((const uint8_t *)st->pay.ptr + 8);
        if (head < *first) *first = head;
        if (head > *last) *last = head;
        CN_TRY(ld_vec_put(&st->found, st->n_found++, &hash));
    }
    return status == CN_EOF ? ld_ids_sort(&st->found, st->n_found) : status;
}

/* Whether a KS_NPROP row's value is the first value of a load key. */
static cn_status value_wanted(struct ld_state *st, const struct store_row *row, uint64_t first, uint64_t last,
                              bool *wanted)
{
    *wanted = false;
    val_ref value;
    CN_TRY(store_row_value(st->exec->txn, row->value, row->value_is_lob, &value));
    uint64_t head = 0, hash = 0;
    const cn_status status = value_mark(st, &value, &head, &hash);
    if (status == CN_ERR_TYPE) return CN_OK;
    CN_TRY(status);
    if (head < first || head > last) return CN_OK;
    uint64_t low = 0, high = st->n_found;
    while (low < high && !*wanted) {
        const uint64_t mid = low + (high - low) / 2;
        uint64_t at = 0;
        CN_TRY(ld_vec_get(&st->found, mid, &at));
        *wanted = at == hash;
        if (at < hash)
            low = mid + 1;
        else
            high = mid;
    }
    return CN_OK;
}

/* The nodes of an LD_KEYED_SCAN label that the graph keeps and a load key may name, ex_node on. The values of the first
 * key property are walked, past the leaves whose zone map holds no load key; when the label has few of them, its nodes
 * are. */
static cn_status existing_nodes(struct ld_state *st, const struct ld_keylabel *kl, uint64_t rank)
{
    enum : int64_t { KEY_READ_ROWS = 32 }; // reading one node's key costs about as much as walking these
    struct txn *txn = st->exec->txn;
    bool found = false;
    uint64_t label = 0, prop = 0;
    CN_TRY(label_find(st, kl, &found, &label));
    if (!found) return CN_OK;
    CN_TRY(ld_vec_get(&st->kprops, kl->props_at, &prop));
    int64_t nodes = 0, values = 0;
    CN_TRY(store_stat_estimate(txn, st->instance, STAT_NODES, (const uint64_t[]){label, 0, 0}, &nodes));
    CN_TRY(store_stat_estimate(txn, st->instance, STAT_PROP_VALUES, (const uint64_t[]){prop, 1, 0}, &values));
    const bool by_value = kl->props_n <= CAT_PROPS_MAX && values / KEY_READ_ROWS <= nodes;
    const uint16_t keyspace = by_value ? FMT_KS_NPROP : FMT_KS_LABEL;
    uint64_t first = 0, last = 0;
    uint8_t least[8], most[8];
    const struct bt_pred pred = {.column = 2, .low = {least, sizeof least}, .high = {most, sizeof most}};
    if (by_value) {
        CN_TRY(load_marks(st, rank, &first, &last));
        base_put_be64(least, first);
        base_put_be64(most, last);
    }
    // Keys are tag, graph, label or property, node big-endian; the range is the label's or property's from ex_node on.
    uint8_t low[26], high[18];
    low[0] = (uint8_t)(keyspace >> 8);
    low[1] = (uint8_t)keyspace;
    base_put_be64(low + 2, st->instance);
    base_put_be64(low + 10, by_value ? prop : label);
    base_put_be64(low + 18, st->ex_node);
    memcpy(high, low, sizeof high);
    base_put_be64(high + 10, (by_value ? prop : label) + 1);
    struct store_iter *iter = (struct store_iter *)(void *)st->batch.ptr;
    CN_TRY(store_iter_open(iter, txn, &st->exec->run, keyspace, st->instance, 0, (cn_slice){low, sizeof low},
                           (cn_slice){high, sizeof high}, by_value ? &pred : nullptr));
    cn_status status = CN_OK;
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            const cn_slice key = rows->row[i].key;
            if (key.len != sizeof low) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            const uint64_t node = base_be64(key.ptr + 18);
            bool wanted = true;
            st->ex_node = node + 1;
            st->ex_rows++;
            if (by_value) status = value_wanted(st, &rows->row[i], first, last, &wanted);
            if (status == CN_OK && by_value && wanted)
                status = store_node_has_label(txn, st->instance, node, label, &wanted);
            if (status == CN_OK && wanted) status = existing_key(st, kl, rank, node);
        }
    }
    store_iter_close(iter);
    return status == CN_EOF ? CN_OK : status;
}

/* The KS_KEY index the graph keeps of exactly the key label's key properties, in their order: that of a uniqueness or
 * node key constraint or of a declared index; 0 when there is none. */
static cn_status key_index(struct ld_state *st, const struct ld_keylabel *kl, uint64_t *index)
{
    *index = 0;
    struct txn *txn = st->exec->txn;
    bool found = false;
    uint64_t label = 0;
    CN_TRY(label_find(st, kl, &found, &label));
    if (!found) return CN_OK;
    struct store_cat_cursor cur = {0};
    store_constraints_open(txn, st->instance, &cur);
    struct cat_entry entry = {0};
    cn_status status = CN_OK;
    while ((status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        struct cat_index idx = {0};
        if (entry.kind == CAT_CONSTRAINT) {
            struct cat_constraint con = {0};
            CN_TRY(store_cat_constraint_decode(&entry, &con));
            if (con.kind != CAT_CONSTRAINT_UNIQUE && con.kind != CAT_CONSTRAINT_NODE_KEY) continue;
            idx = (struct cat_index){
                .label = con.label, .key_index = con.key_index, .element = con.element, .n_props = con.n_props};
            memcpy(idx.props, con.props, sizeof idx.props);
        } else if (entry.kind == CAT_INDEX) {
            CN_TRY(store_cat_index_decode(&entry, &idx));
            if (idx.index_kind != CAT_INDEX_VALUE) continue;
        } else {
            continue;
        }
        if (idx.element != CAT_ELEM_NODE || idx.label != label || idx.n_props != kl->props_n || idx.key_index == 0)
            continue;
        bool same = true;
        for (uint64_t i = 0; i < kl->props_n && same; i++) {
            uint64_t prop = 0;
            CN_TRY(ld_vec_get(&st->kprops, kl->props_at + i, &prop));
            same = prop == idx.props[i];
        }
        if (same) {
            *index = idx.key_index;
            return CN_OK;
        }
    }
    return status == CN_EOF ? CN_OK : status;
}

cn_status ld_key_probe(struct ld_state *st, uint64_t rank, const val_ref *values, uint32_t n)
{
    struct ld_keylabel kl = {0};
    CN_TRY(ld_vec_get(&st->keylabels, rank, &kl));
    if (kl.keyed == LD_KEYED_NONE) {
        CN_TRY(constraint_key(st, rank));
        CN_TRY(ld_vec_get(&st->keylabels, rank, &kl));
        if (kl.props_n == n) CN_TRY(key_index(st, &kl, &kl.key_index));
        kl.keyed = kl.key_index != 0 ? LD_KEYED_PROBE : LD_KEYED_SCAN;
        CN_TRY(ld_vec_put(&st->keylabels, rank, &kl));
    }
    // A record: the rank, the lengths of the range's bounds, then the bounds; without an index, the
    // head and the hash of the key's first value.
    uint8_t record[16 + 2 * FMT_KEY_MAX];
    uint32_t low_len = 2 * sizeof(uint64_t), high_len = 0;
    if (kl.keyed == LD_KEYED_PROBE) {
        CN_TRY(store_index_range(st->exec->txn, st->instance, kl.key_index, values, n, record + 16, &low_len,
                                 record + 16 + FMT_KEY_MAX, &high_len));
    } else {
        uint64_t head = 0, hash = 0;
        CN_TRY(value_mark(st, &values[0], &head, &hash));
        base_put_le64(record + 16, head);
        base_put_le64(record + 24, hash);
    }
    base_put_le64(record, rank);
    base_put_le32(record + 8, low_len);
    base_put_le32(record + 12, high_len);
    memmove(record + 16 + low_len, record + 16 + FMT_KEY_MAX, high_len);
    const uint32_t len = 16 + low_len + high_len;
    CN_TRY(pc_array_write_run(&st->probes.arr, st->probes_len, len, record));
    st->probes_len += len;
    return CN_OK;
}

/* The existing nodes the probes of the key label of rank find, into found: every probe is read again after a wait. */
static cn_status probe_rank(struct ld_state *st, const struct ld_keylabel *kl, uint64_t rank)
{
    uint8_t *bounds = st->pay.ptr;
    struct store_iter *iter = (struct store_iter *)(void *)st->batch.ptr;
    st->n_found = 0;
    for (uint64_t at = 0;;) {
        uint32_t low_len = 0, high_len = 0;
        const cn_status next = probe_next(st, rank, &at, &low_len, &high_len);
        if (next == CN_EOF) return CN_OK;
        CN_TRY(next);
        CN_TRY(store_iter_open(iter, st->exec->txn, &st->exec->run, FMT_KS_KEY, st->instance, kl->key_index,
                               (cn_slice){bounds, low_len}, (cn_slice){bounds + low_len, high_len}, nullptr));
        cn_status status = CN_OK;
        for (;;) {
            const struct store_rows *rows = nullptr;
            status = store_iter_next_rows(iter, &rows);
            if (status != CN_OK) break;
            // The entry's owner, the node, ends the key.
            for (uint32_t i = 0; i < rows->n && status == CN_OK; i++) {
                const cn_slice key = rows->row[i].key;
                const uint64_t node = key.len < low_len + 8 ? 0 : base_be64(key.ptr + key.len - 8);
                status = key.len < low_len + 8 ? CN_ERR_CORRUPT_PAGE : ld_vec_put(&st->found, st->n_found++, &node);
            }
            if (status != CN_OK) break;
        }
        store_iter_close(iter);
        if (status != CN_EOF) return status;
    }
}

/* The existing nodes the probes found, a key label at a time from ex_probe on, each once: a node that several load
 * keys name is found by each, so the ids are sorted first. */
static cn_status probed_nodes(struct ld_state *st)
{
    for (; st->ex_probe < st->n_keylabels; st->ex_probe++) {
        struct ld_keylabel kl = {0};
        CN_TRY(ld_vec_get(&st->keylabels, st->ex_probe, &kl));
        if (kl.keyed != LD_KEYED_PROBE) continue;
        CN_TRY(probe_rank(st, &kl, st->ex_probe));
        CN_TRY(ld_ids_sort(&st->found, st->n_found));
        uint64_t last = 0;
        for (uint64_t i = 0; i < st->n_found; i++) {
            uint64_t node = 0;
            CN_TRY(ld_vec_get(&st->found, i, &node));
            if (i == 0 || node != last) CN_TRY(existing_key(st, &kl, st->ex_probe, node));
            last = node;
        }
    }
    return CN_OK;
}

/* The existing nodes of every key label with key properties whose keys the load holds, into the node sorter: those the
 * probes find where the graph keeps an index of the key, else those existing_nodes finds. */
cn_status ld_append_existing(struct ld_state *st)
{
    for (; st->ex_rank < st->n_keylabels; st->ex_rank++) {
        struct ld_keylabel kl = {0};
        CN_TRY(ld_vec_get(&st->keylabels, st->ex_rank, &kl));
        if (kl.props_n != 0 && kl.keyed == LD_KEYED_SCAN) CN_TRY(existing_nodes(st, &kl, st->ex_rank));
        st->ex_node = 0;
    }
    return probed_nodes(st);
}

/* A relationship row whose end has no node in the load. In append mode, a label with no key properties cannot be
 * matched with the nodes already in the graph, and the message says so. Otherwise, the message says that the end has no
 * node. */
cn_status ld_end_missing(struct ld_state *st, uint64_t rank, uint64_t seq, const char *end)
{
    struct ld_keylabel kl = {0};
    CN_TRY(ld_vec_get(&st->keylabels, rank, &kl));
    uint8_t pos[12];
    CN_TRY(ld_position_at(st, seq, pos));
    const unsigned long long row = base_be64(pos + 4), source = base_be64(pos) >> 32;
    char message[512];
    uint8_t head[256];
    uint32_t shown = 0;
    if (st->append && kl.props_n == 0) {
        CN_TRY(ld_text_head(&st->exec->run, kl.name, head, sizeof head, &shown));
        snprintf(
            message, sizeof message,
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

static cn_status prop_take(void *ctx, uint64_t prop, cn_slice, bool)
{
    struct ld_state *st = ctx;
    uint32_t low = 0, high = st->set_len;
    while (low < high) {
        const uint32_t mid = low + (high - low) / 2;
        uint64_t id;
        CN_TRY(ld_vec_get(&st->prop_ids, mid, &id));
        if (id == prop) return CN_OK;
        if (id < prop)
            low = mid + 1;
        else
            high = mid;
    }
    return id_take(st, prop);
}

/* The node's existing labels, then their union with those of the row, into set_ids. */
static cn_status replaced_labels(struct ld_state *st, const struct store_owner *owner, bool *adds)
{
    st->rep_n = 0;
    CN_TRY(store_element_labels(st->exec->txn, owner, id_take, st));
    const uint64_t had = st->rep_n;
    uint64_t i = 0;
    uint32_t j = 0;
    while (i < had || j < st->nlab) {
        uint64_t old = UINT64_MAX;
        if (i < had) CN_TRY(ld_vec_get(&st->set_ids, i, &old));
        uint64_t id = old;
        uint64_t next = 0;
        if (j < st->nlab) CN_TRY(ld_vec_get(&st->label_ids, j, &next));
        if (j < st->nlab && next <= old) {
            id = next;
            i += next == old;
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

static cn_status replaced_props(struct ld_state *st, const struct store_owner *owner)
{
    CN_TRY(ld_node_set(st));
    st->rep_n = 0;
    st->rep_at = 0;
    return store_element_props(st->exec->txn, owner, prop_take, st);
}

/* A row that replaces a node of the graph (duplicates 'last'). The node gains the labels of the row and loses the
 * properties that the row does not set; BUILD_PROPS then sets those of the row. Steps 6 to 10 of ld_append_nodes. */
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

/* NODE_BUILD: the store creates each node of NODES, in rank order, with its label set, and nmap takes its id. The
 * property records keep the rank, as those of the fast path's PROPS do. */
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
            const cn_status status = ld_node_next(st);
            if (status == CN_EOF) break;
            CN_TRY(status);
            st->rec_loaded = true;
            st->sub = 2;
        }
        if (st->sub == 2) {
            CN_TRY(ld_node_labels(st));
            st->sub = base_le64(pay + 8) >> 63 ? 6 : 5;
        }
        if (st->sub >= 6) {
            CN_TRY(replace_node(st, base_le64(pay + 8) & ~(1ull << 63)));
            st->sub = 4;
        }
        if (st->sub == 5) {
            CN_TRY(ld_intern_set(st, FMT_NAME_LABEL_SET, st->nlab, &st->node_labels));
            st->sub = 3;
        }
        if (st->sub == 3) {
            if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
            uint64_t node = 0;
            const cn_status status =
                store_node_create(st->exec->txn, &st->wst, &st->wait, st->instance, st->node_labels.set, &node);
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

/* The next record of the open stream, its key of key_len bytes at WORK_KEY_AT of work and its payload, of at least low
 * bytes, in pay. */
static cn_status record_next(struct ld_state *st, uint32_t key_len, uint32_t low)
{
    uint32_t klen = 0;
    CN_TRY(ld_read_var(st, 0, (uint8_t *)st->work.ptr + WORK_KEY_AT, &klen, st->pay.ptr, &st->rec_len, SORT_RECORD_MAX,
                       LD_PAYLOAD_MAX));
    if (klen != key_len || st->rec_len < low) return CN_ERR_CORRUPT_TEMP;
    st->rec_loaded = true;
    return CN_OK;
}

/* BUILD_PROPS: each record of PROPS_SORTED, which is (property, rank) and a value, is set on the node that the rank
 * names. */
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
            const cn_status status = record_next(st, LD_KEY_BYTES, 0);
            if (status == CN_EOF) break;
            CN_TRY(status);
        }
        uint64_t node = 0;
        CN_TRY(ld_vec_get(&st->nmap, base_be64(work + WORK_KEY_AT + 8), &node));
        const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = st->instance, .node = node};
        CN_TRY(put_prop(st, &owner, base_be64(work + WORK_KEY_AT), pay, st->rec_len));
        st->rec_loaded = false;
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_PROPS_SORTED);
    return CN_OK;
}

/* REL_BUILD_OUT: the store creates each relationship of END2_SORTED between its real ends. Its property records go to
 * EPROPS, with the owner's real ids in front of the value. */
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
            const cn_status status = record_next(st, 32, 0);
            if (status == CN_EOF) break;
            CN_TRY(status);
            st->sub = 3;
        }
        if (st->sub == 3) {
            uint64_t src = 0, dst = 0;
            CN_TRY(ld_append_node(st, base_be64(work + WORK_KEY_AT), &src));
            CN_TRY(ld_append_node(st, base_be64(work + WORK_KEY_AT + 16), &dst));
            if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
            const cn_status status = store_rel_create(st->exec->txn, &st->wst, &st->wait, st->instance, src,
                                                      base_be64(work + WORK_KEY_AT + 8), dst, &st->cur_id);
            st->wait_armed = status == CN_WAIT;
            CN_TRY(status);
            st->sub = 4;
        }
        if (st->sub == 4) {
            uint64_t src = 0, dst = 0;
            CN_TRY(ld_append_node(st, base_be64(work + WORK_KEY_AT), &src));
            CN_TRY(ld_append_node(st, base_be64(work + WORK_KEY_AT + 16), &dst));
            const uint64_t type = base_be64(work + WORK_KEY_AT + 8);
            uint64_t pos = base_le64(pay), end = base_le64(pay + 8);
            while (pos < end) {
                struct ld_field field;
                CN_TRY(ld_next_field(st, &pos, end, &field));
                struct ld_count prop = {0};
                CN_TRY(ld_vec_get(&st->rprops, field.index, &prop));
                const uint32_t enc_len = field.len;
                uint8_t key[16];
                base_put_be64(key, prop.id);
                base_put_be64(key + 8, st->cur_id);
                base_put_le64(aux, src);
                base_put_le64(aux + 8, type);
                base_put_le64(aux + 16, dst);
                memcpy(aux + 24, field.bytes, enc_len);
                CN_TRY(ld_put_var(st, LD_S_EPROPS, key, sizeof key, aux, 24 + enc_len));
            }
            st->rec_loaded = false;
            st->sub = 1;
        }
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_END2_SORTED);
    return ld_stream_seal(st, LD_S_EPROPS);
}

/* BUILD_EPROPS: each record of EPROPS_SORTED, which is (property, relationship id) with the real ends and the value of
 * the relationship, is set on the relationship. */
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
            const cn_status status = record_next(st, LD_KEY_BYTES, 24);
            if (status == CN_EOF) break;
            CN_TRY(status);
        }
        const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP,
                                          .graph = st->instance,
                                          .node = base_le64(pay),
                                          .type = base_le64(pay + 8),
                                          .dst = base_le64(pay + 16),
                                          .rel_id = base_be64(work + WORK_KEY_AT + 8)};
        CN_TRY(put_prop(st, &owner, base_be64(work + WORK_KEY_AT), pay + 24, st->rec_len - 24));
        st->rec_loaded = false;
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_EPROPS_SORTED);
    return CN_OK;
}
