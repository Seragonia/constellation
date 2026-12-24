#include <string.h>

#include "store_internal.h"

cn_status store_pmeta_next(struct txn *txn, const struct store_owner *owner, struct store_pmeta *row)
{
    struct store_key low, found;
    store_key_pmeta(&low, owner);
    struct store_key high = low;
    store_key_after(&high);
    const uint16_t prefix = low.len;
    store_key_u64(&low, row->prop);
    store_key_u64(&low, row->ordinal);
    store_key_u64(&low, row->meta);
    if (row->after) store_key_u8(&low, 0);
    bool more = false;
    CN_TRY(store_first_row(txn, FMT_KS_PMETA, owner->graph, 0, store_key_slice(&low), store_key_slice(&high), &found,
                           row->bytes, &row->len, &row->lob, &more));
    if (!more) return CN_EOF;
    if (found.len != prefix + 24) return CN_ERR_CORRUPT_PAGE;
    row->prop = base_be64(found.b + prefix);
    row->ordinal = base_be64(found.b + prefix + 8);
    row->meta = base_be64(found.b + prefix + 16);
    row->after = true;
    return CN_OK;
}

/* The KS_NAMEID value of a name: inline in val or, with *lob, its large value bound in loc. */
static cn_status nameid_read(struct txn *txn, uint8_t kind, uint64_t id, uint8_t val[STORE_DVAL_MAX], uint32_t *len,
                             bool *lob, lob_loc *loc, bool *found)
{
    struct store_key key;
    store_key_kind(&key, FMT_KS_NAMEID, kind, id);
    CN_TRY(store_point_read(txn, FMT_KS_NAMEID, 0, 0, store_key_slice(&key), val, len, lob, found));
    return *found && *lob ? store_row_lob(txn, (cn_slice){val, *len}, loc) : CN_OK;
}

cn_status store_lob_read(buf_pool *pool, struct sm *map, const lob_loc *loc, uint64_t off, uint8_t *dst, uint32_t n)
{
    for (uint32_t got = 0, part = 0; got < n; got += part) {
        CN_TRY(lob_read(pool, map, loc, off + got, dst + got, n - got, &part));
        if (part == 0) return CN_ERR_CORRUPT_PAGE;
    }
    return CN_OK;
}

cn_status store_set_open(struct txn *txn, uint8_t kind, uint64_t set_id, struct store_set *set)
{
    *set = (struct store_set){0};
    if (set_id == 0) return CN_OK;
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool found = false;
    CN_TRY(nameid_read(txn, kind, set_id, val, &len, &set->lob, &set->loc, &found));
    // A set id in a record always has its committed dictionary entry.
    if (!found) return CN_ERR_CORRUPT_PAGE;
    base_cursor cur = {val, val + len};
    uint64_t total = len;
    if (set->lob) {
        // The content of a large value is its encoding after the tag: here, the count and length of the list, then the
        // items.
        if (set->loc.lob.inner_tag != FMT_TAG_LIST) return CN_ERR_CORRUPT_PAGE;
        const struct txn_env *env = txn_env(txn);
        total = set->loc.lob.len;
        len = total < 20U ? (uint32_t)total : 20U;
        CN_TRY(store_lob_read(env->pool, env->sm, &set->loc, 0, val, len));
        cur = (base_cursor){val, val + len};
    } else {
        uint8_t tag = 0;
        if (len > sizeof set->items || !base_rd_u8(&cur, &tag) || tag != FMT_TAG_LIST) return CN_ERR_CORRUPT_PAGE;
        memcpy(set->items, val, len);
    }
    uint64_t bytes = 0;
    if (!base_rd_leb128(&cur, &set->n) || !base_rd_leb128(&cur, &bytes) || bytes / 9 != set->n || bytes % 9 != 0)
        return CN_ERR_CORRUPT_PAGE;
    set->base = (uint64_t)(cur.p - val);
    return set->base + bytes == total ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

cn_status store_set_at(const struct txn *txn, const struct store_set *set, uint64_t pos, uint64_t *id)
{
    if (pos >= set->n) return CN_ERR_ARGUMENT;
    uint8_t item[9];
    const uint64_t off = set->base + 9 * pos;
    if (set->lob) {
        const struct txn_env *env = txn_env(txn);
        CN_TRY(store_lob_read(env->pool, env->sm, &set->loc, off, item, sizeof item));
    } else {
        memcpy(item, set->items + off, sizeof item);
    }
    *id = base_le64(item + 1);
    return item[0] == FMT_TAG_INTEGER && *id <= INT64_MAX ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

cn_status store_set_find(const struct txn *txn, const struct store_set *set, uint64_t id, uint64_t *pos, bool *has)
{
    uint64_t low = 0, high = set->n, item = 0;
    while (low < high) {
        const uint64_t mid = low + (high - low) / 2;
        CN_TRY(store_set_at(txn, set, mid, &item));
        if (item < id)
            low = mid + 1;
        else
            high = mid;
    }
    *pos = low;
    *has = false;
    if (low < set->n) {
        CN_TRY(store_set_at(txn, set, low, &item));
        *has = item == id;
    }
    return CN_OK;
}

cn_status store_src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t n)
{
    for (uint32_t got = 0, part = 0; got < n; got += part) {
        CN_TRY(src->read_at(src, off + got, dst + got, n - got, &part));
        if (part == 0) return CN_ERR_IO;
    }
    return CN_OK;
}

/* Up to cap bytes of the value of a large name, from its start: its tag, then its encoding. */
static cn_status lob_head(const struct txn *txn, const lob_loc *loc, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const uint64_t want = loc->lob.len < cap - 1 ? loc->lob.len : cap - 1;
    dst[0] = loc->lob.inner_tag;
    *n = (uint32_t)(1 + want);
    return store_lob_read(txn_env(txn)->pool, nullptr, loc, 0, dst + 1, (uint32_t)want);
}

cn_status store_name_prefix(struct txn *txn, uint8_t kind, uint64_t id, uint8_t *dst, uint32_t cap, uint32_t *n,
                            uint64_t *len)
{
    uint8_t val[STORE_DVAL_MAX];
    uint32_t val_len = 0;
    bool lob = false, found = false;
    lob_loc loc;
    CN_TRY(nameid_read(txn, kind, id, val, &val_len, &lob, &loc, &found));
    if (!found) return CN_ERR_CORRUPT_PAGE;
    uint8_t buf[STORE_NAME_HEAD + 512];
    const uint8_t *bytes = val;
    uint64_t total = 0;
    if (lob) {
        total = 1 + loc.lob.len;
        CN_TRY(lob_head(txn, &loc, buf, sizeof buf, &val_len));
        bytes = buf;
    }
    base_cursor cur = {bytes, bytes + val_len};
    struct fmt_value_head head;
    if (!fmt_value_head_decode(&cur, &head) || head.tag != FMT_TAG_STRING) return CN_ERR_CORRUPT_PAGE;
    // The text of a name runs to the end of its value; store_name_head leaves it out of the head.
    const size_t have = base_cursor_remaining(&cur);
    *len = lob ? total - (uint64_t)(cur.p - bytes) : have;
    *n = (uint32_t)(have < cap ? have : cap);
    memcpy(dst, cur.p, *n);
    return CN_OK;
}

cn_status store_name_get(struct txn *txn, uint8_t kind, uint64_t id, struct val_sink *out)
{
    if (store_name_is_set(kind)) return CN_ERR_ARGUMENT;
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0, n = 0;
    bool lob = false, found = false;
    lob_loc loc;
    CN_TRY(nameid_read(txn, kind, id, val, &len, &lob, &loc, &found));
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    uint8_t head[STORE_NAME_HEAD];
    n = len < sizeof head ? len : (uint32_t)sizeof head;
    memcpy(head, val, n);
    if (lob) CN_TRY(lob_head(txn, &loc, head, sizeof head, &n));
    base_cursor cur = {head, head + n};
    struct fmt_value_head vhead;
    if (!fmt_value_head_decode(&cur, &vhead) || vhead.tag != FMT_TAG_STRING) return CN_ERR_CORRUPT_PAGE;
    const uint32_t skip = (uint32_t)(cur.p - head);
    if (!lob) return out->write(out, val + skip, len - skip);
    // The large value holds the encoding after its tag.
    for (uint64_t off = skip - 1; off < loc.lob.len;) {
        uint32_t got = 0;
        CN_TRY(lob_read(txn_env(txn)->pool, nullptr, &loc, off, val, sizeof val, &got));
        if (got == 0) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(out->write(out, val, got));
        off += got;
    }
    return CN_OK;
}

uint32_t store_name_head(const struct store_name *name, uint8_t head[STORE_NAME_HEAD])
{
    const bool set = store_name_is_set(name->kind);
    const struct fmt_value_head vhead = {
        .tag = set ? FMT_TAG_LIST : FMT_TAG_STRING, .count = name->count, .byte_len = name->body.len};
    base_wcursor out = {head, head + STORE_NAME_HEAD};
    CN_ASSERT(fmt_value_head_encode(&vhead, &out));
    return (uint32_t)(out.p - head);
}

cn_status store_name_bytes(const struct store_name *name, const uint8_t *head, uint32_t head_len, uint64_t off,
                           uint8_t *dst, uint32_t n)
{
    uint32_t done = 0;
    for (; done < n && off + done < head_len; done++) dst[done] = head[off + done];
    if (done == n) return CN_OK;
    return store_src_read(&name->body, off + done - head_len, dst + done, n - done);
}

enum : uint32_t { SCAN_CHUNK = 56 * 9 };

void store_scan_emit(struct store_scan *scan, const uint8_t *bytes, uint32_t n)
{
    if (scan->len < FMT_KEY_CUT_PREFIX) {
        const uint64_t room = FMT_KEY_CUT_PREFIX - scan->len;
        memcpy(scan->head + scan->len, bytes, n < room ? n : room);
    }
    scan->len += n;
    if (scan->hash_key == nullptr) return;
    uint8_t unused[FMT_KEY_HASH_BYTES];
    fmt_key_hash(scan->hash_key, &scan->hash, (cn_slice){bytes, n}, false, unused);
}

/* The component. For a name, it is its bytes with 0x00 as 0x00 0xFF, then 0x00 0x00. For a set, it is each id as 0x01
 * and u64 BE, then 0x00. */
static cn_status name_scan(const struct store_name *name, struct store_scan *scan, uint8_t hash[FMT_KEY_HASH_BYTES])
{
    const bool set = store_name_is_set(name->kind);
    if (set && (name->count > UINT64_MAX / 9 || name->body.len != name->count * 9)) return CN_ERR_ARGUMENT;
    uint8_t buf[SCAN_CHUNK + 4], out[2 * (SCAN_CHUNK + 4)];
    uint32_t carry = 0;
    uint64_t prev = 0;
    for (uint64_t off = 0; off < name->body.len;) {
        const uint32_t want = (uint32_t)(name->body.len - off < SCAN_CHUNK ? name->body.len - off : SCAN_CHUNK);
        CN_TRY(store_src_read(&name->body, off, buf + carry, want));
        const uint32_t have = carry + want;
        off += want;
        uint32_t len = 0;
        if (set) {
            for (uint32_t i = 0; i < have; i += 9) {
                const uint64_t id = base_le64(buf + i + 1);
                if (buf[i] != FMT_TAG_INTEGER || id > INT64_MAX || (off - have + i > 0 && id <= prev))
                    return CN_ERR_ARGUMENT;
                prev = id;
                out[len++] = 1;
                base_put_be64(out + len, id);
                len += 8;
            }
        } else {
            const uint32_t valid = (uint32_t)base_utf8_check(buf, have);
            // A character cut by the end of the chunk is checked again with the next chunk.
            if (valid < have && (off == name->body.len || have - valid >= 4)) return CN_ERR_ARGUMENT;
            for (uint32_t i = 0; i < valid; i++) {
                out[len++] = buf[i];
                if (buf[i] == 0) out[len++] = 0xFF;
            }
            carry = have - valid;
            memmove(buf, buf + valid, carry);
        }
        store_scan_emit(scan, out, len);
    }
    static const uint8_t end[2] = {0, 0};
    store_scan_emit(scan, end, set ? 1 : 2);
    fmt_key_hash(scan->hash_key, &scan->hash, (cn_slice){end, 0}, true, hash);
    return CN_OK;
}

/* Whether the KS_NAMEID value of id holds name; a large value is compared in pieces. */
static cn_status name_is(struct txn *txn, const void *ctx, uint64_t id, const struct base_src *, bool *same)
{
    const struct store_name *name = ctx;
    *same = false;
    const struct txn_env *env = txn_env(txn);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    lob_loc loc;
    CN_TRY(nameid_read(txn, name->kind, id, val, &len, &lob, &loc, &found));
    if (!found) return CN_ERR_CORRUPT_PAGE;
    uint8_t head[STORE_NAME_HEAD];
    const uint32_t head_len = store_name_head(name, head);
    const uint64_t total = head_len + name->body.len;
    // The content of a large value is its encoding after the tag.
    if (lob ? loc.lob.inner_tag != head[0] || loc.lob.len != total - 1 : len != total) return CN_OK;
    uint8_t want[512], have[512];
    for (uint64_t off = lob ? 1 : 0; off < total;) {
        const uint32_t n = (uint32_t)(total - off < sizeof want ? total - off : sizeof want);
        CN_TRY(store_name_bytes(name, head, head_len, off, want, n));
        if (lob)
            CN_TRY(store_lob_read(env->pool, env->sm, &loc, off - 1, have, n));
        else
            memcpy(have, val + off, n);
        if (memcmp(want, have, n) != 0) return CN_OK;
        off += n;
    }
    *same = true;
    return CN_OK;
}

/* A dictionary value: its id, then the rest. Only a cut KS_FT_TERM entry is ever large, as a bytes value that holds its
 * inline form. */
static cn_status dict_value(const struct txn *txn, uint16_t tag, const uint8_t *val, uint32_t len, bool lob,
                            uint64_t *id, struct store_vsrc *tail)
{
    const struct txn_env *env = txn_env(txn);
    if (!lob) {
        base_cursor cur = {val, val + len};
        if (!base_rd_u64le(&cur, id)) return CN_ERR_CORRUPT_PAGE;
        return store_vsrc_open(env, val, len, false, false, 8, tail);
    }
    if (tag != FMT_KS_FT_TERM) return CN_ERR_CORRUPT_PAGE;
    CN_TRY(store_vsrc_open(env, val, len, true, true, 0, tail));
    if (tail->loc.lob.inner_tag != FMT_TAG_BYTES) return CN_ERR_CORRUPT_PAGE;
    uint8_t head[1 + 10 + 8];
    const uint32_t n = tail->src.len < sizeof head ? (uint32_t)tail->src.len : (uint32_t)sizeof head;
    CN_TRY(store_src_read(&tail->src, 0, head, n));
    base_cursor cur = {head, head + n};
    struct fmt_value_head vhead;
    if (!fmt_value_head_decode(&cur, &vhead) || vhead.count != tail->src.len - (uint64_t)(cur.p - head) ||
        !base_rd_u64le(&cur, id))
        return CN_ERR_CORRUPT_PAGE;
    // The content skips the tag that the tagged source adds.
    return store_vsrc_open(env, val, len, true, false, (uint64_t)(cur.p - head) - 1, tail);
}

cn_status store_dict_found(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, const struct store_scan *scan,
                           const uint8_t hash[FMT_KEY_HASH_BYTES], bool build_only, struct store_key *key,
                           uint32_t *disamb, bool *found, uint64_t *id, store_dict_same *same_fn, const void *ctx)
{
    const uint32_t pos = *disamb;
    *disamb = 0;
    uint8_t val[STORE_DVAL_MAX];
    uint32_t vlen = 0;
    bool lob = false;
    if (scan->len <= FMT_KEY_CUT_PREFIX) {
        store_key_bytes(key, (cn_slice){scan->head, scan->len});
        if (build_only) return CN_OK;
        CN_TRY(store_point_read(txn, tag, graph, index, store_key_slice(key), val, &vlen, &lob, found));
        if (!*found) return CN_OK;
        base_cursor cur = {val, val + vlen};
        if (lob || !base_rd_u64le(&cur, id) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
        return CN_OK;
    }
    // A cut key names its 400 bytes and hash. The candidates differ by disambiguator, and the full value decides.
    uint32_t cut = 0;
    CN_TRY(fmt_key_cut((cn_slice){scan->head, FMT_KEY_CUT_PREFIX}, hash, true, 0, key->b + key->len,
                       sizeof key->b - key->len, &cut));
    key->len = (uint16_t)(key->len + cut);
    const uint32_t stem = key->len - FMT_KEY_DISAMB_BYTES;
    struct store_key from = *key, got;
    for (*disamb = pos; !build_only;) {
        bool any = false;
        CN_TRY(store_first_row(txn, tag, graph, index, store_key_slice(&from), (cn_slice){nullptr, 0}, &got, val, &vlen,
                               &lob, &any));
        if (!any || got.len != key->len || memcmp(got.b, key->b, stem) != 0) break;
        uint64_t cand = 0;
        struct store_vsrc tail;
        CN_TRY(dict_value(txn, tag, val, vlen, lob, &cand, &tail));
        bool same = false;
        CN_TRY(same_fn(txn, ctx, cand, &tail.src, &same));
        *disamb = base_be32(got.b + stem) + 1;
        if (same) {
            *key = got;
            *id = cand;
            *found = true;
            return CN_OK;
        }
        from = got;
        from.b[from.len++] = 0;
    }
    // A new entry takes the next disambiguator.
    base_put_be32(key->b + stem, *disamb);
    return CN_OK;
}

cn_status store_name_key(struct txn *txn, const struct store_name *name, bool build_only, struct store_key *key,
                         uint32_t *disamb, bool *found, uint64_t *id)
{
    *found = false;
    if (name->kind < FMT_NAME_LABEL || name->kind > FMT_NAME_SCHEMA) return CN_ERR_ARGUMENT;
    const struct store *store = txn_env(txn)->store;
    struct store_scan scan = {.hash_key = store->hash_key};
    uint8_t hash[FMT_KEY_HASH_BYTES];
    CN_TRY(name_scan(name, &scan, hash));
    store_key_tag(key, FMT_KS_NAMES);
    store_key_u8(key, name->kind);
    return store_dict_found(txn, FMT_KS_NAMES, 0, 0, &scan, hash, build_only, key, disamb, found, id, name_is, name);
}

cn_status store_name_find(struct txn *txn, uint8_t kind, const struct base_src *name, bool *found, uint64_t *id)
{
    *found = false;
    if (kind < FMT_NAME_LABEL || kind > FMT_NAME_SCHEMA || store_name_is_set(kind)) return CN_ERR_ARGUMENT;
    const struct store_name sname = {.kind = kind, .body = *name};
    struct store_key key;
    uint32_t disamb = 0;
    CN_TRY(store_name_key(txn, &sname, false, &key, &disamb, found, id));
    // A name found never changes. One that is missing may be interned later, by this transaction too.
    if (!*found) txn_read_all(txn);
    return CN_OK;
}

cn_status store_graph_desc_get(struct txn *txn, uint64_t catalog_id, struct cat_entry *entry)
{
    CN_TRY(store_catalog_get(txn, CAT_GRAPH, catalog_id, entry));
    return entry->len < STORE_GRAPH_DESC_BYTES || base_le64(entry->body + 16) != 0 ? CN_ERR_CORRUPT_PAGE : CN_OK;
}

cn_status store_graph_resolve(struct txn *txn, const struct base_src *name, uint64_t *graph)
{
    bool found = false;
    uint64_t id = 0;
    CN_TRY(store_name_find(txn, FMT_NAME_GRAPH, name, &found, &id));
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    struct cat_entry entry;
    CN_TRY(store_graph_desc_get(txn, id, &entry));
    *graph = base_le64(entry.body + 8);
    return CN_OK;
}

cn_status store_graph_default(struct txn *txn, uint64_t *instance, uint64_t *catalog_id)
{
    const cn_slice text = {(const uint8_t *)"default", 7};
    const struct base_src name = base_src_slice(&text);
    bool found = false;
    CN_TRY(store_name_find(txn, FMT_NAME_GRAPH, &name, &found, catalog_id));
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    return store_graph_resolve(txn, &name, instance);
}

cn_status store_node_row(struct txn *txn, uint64_t graph, uint64_t node, bool *found, struct fmt_node_row *row)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_NODE, (const uint64_t[]){graph, node}, 2);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false;
    CN_TRY(store_point_read(txn, FMT_KS_NODE, graph, 0, store_key_slice(&key), val, &len, &lob, found));
    if (!*found) return CN_OK;
    base_cursor cur = {val, val + len};
    if (lob || !fmt_node_row_decode(&cur, row) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

cn_status store_rel_props(struct txn *txn, const struct store_owner *owner, bool *found, uint64_t *prop_set)
{
    struct store_key key;
    store_key_owner(&key, owner);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false;
    CN_TRY(store_point_read(txn, FMT_KS_OUT, owner->graph, 0, store_key_slice(&key), val, &len, &lob, found));
    if (!*found) return CN_OK;
    base_cursor cur = {val, val + len};
    if (lob || !base_rd_u64le(&cur, prop_set) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

cn_status store_owner_sets(struct txn *txn, const struct store_owner *owner, uint64_t *props, uint64_t *labels)
{
    bool found = false;
    struct fmt_node_row row = {0};
    if (owner->kind == FMT_TAG_RELATIONSHIP)
        CN_TRY(store_rel_props(txn, owner, &found, &row.prop_set));
    else
        CN_TRY(store_node_row(txn, owner->graph, owner->node, &found, &row));
    *props = row.prop_set;
    *labels = row.label_set;
    return found ? CN_OK : CN_ERR_ENTITY_NOT_FOUND;
}

cn_status store_element_labels(struct txn *txn, const struct store_owner *owner,
                               cn_status (*label)(void *ctx, uint64_t label), void *ctx)
{
    uint64_t props = 0, labels = 0;
    CN_TRY(store_owner_sets(txn, owner, &props, &labels));
    if (owner->kind == FMT_TAG_RELATIONSHIP) return label(ctx, owner->type);
    struct store_set set;
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, labels, &set));
    for (uint64_t i = 0; i < set.n; i++) {
        uint64_t id = 0;
        CN_TRY(store_set_at(txn, &set, i, &id));
        CN_TRY(label(ctx, id));
    }
    return CN_OK;
}

cn_status store_node_has_label(struct txn *txn, uint64_t graph, uint64_t node, uint64_t label, bool *has)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_LABEL, (const uint64_t[]){graph, label, node}, 3);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    CN_TRY(store_point_read(txn, FMT_KS_LABEL, graph, 0, store_key_slice(&key), val, &len, &lob, has));
    if (*has) return CN_OK;
    struct fmt_node_row row;
    CN_TRY(store_node_row(txn, graph, node, &found, &row));
    return found ? CN_OK : CN_ERR_ENTITY_NOT_FOUND;
}

cn_status store_element_props(struct txn *txn, const struct store_owner *owner,
                              cn_status (*prop)(void *ctx, uint64_t prop, cn_slice value_enc, bool is_lob), void *ctx)
{
    uint64_t set = 0, labels = 0;
    CN_TRY(store_owner_sets(txn, owner, &set, &labels));
    struct store_set keys;
    CN_TRY(store_set_open(txn, FMT_NAME_PROP_SET, set, &keys));
    for (uint64_t i = 0; i < keys.n; i++) {
        uint64_t id = 0;
        CN_TRY(store_set_at(txn, &keys, i, &id));
        struct store_key key;
        const uint16_t tag = store_key_prop(&key, owner, id);
        uint8_t val[STORE_DVAL_MAX];
        uint32_t len = 0;
        bool lob = false, has = false;
        CN_TRY(store_point_read(txn, tag, owner->graph, 0, store_key_slice(&key), val, &len, &lob, &has));
        // Invariant 2: every key of the set has its value.
        if (!has) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(prop(ctx, id, (cn_slice){val, len}, lob));
    }
    return CN_OK;
}

cn_status store_element_prop(struct txn *txn, const struct store_owner *owner, uint64_t prop, uint8_t *val,
                             uint32_t *len, bool *is_lob, bool *found)
{
    struct store_key key;
    const uint16_t tag = store_key_prop(&key, owner, prop);
    CN_TRY(store_point_read(txn, tag, owner->graph, 0, store_key_slice(&key), val, len, is_lob, found));
    if (*found) return CN_OK;
    // Invariant 2 gives a visible element every value of its set, so reading a value proves that the element exists;
    // finding none does not.
    uint64_t set = 0, labels = 0;
    return store_owner_sets(txn, owner, &set, &labels);
}

/* graph u64, label u64, key_index u64, kind u8, element u8, flags u8, n_props u8, props u64 x n, spec_len u16, spec. */
static cn_status cat_desc(const struct cat_entry *entry, uint64_t head[3], uint8_t *kind, uint8_t *element,
                          uint8_t *flags, uint64_t *props, uint8_t *n_props, cn_slice *spec)
{
    base_cursor cur = {entry->body, entry->body + entry->len};
    uint16_t spec_len = 0;
    bool ok = base_rd_u64le(&cur, &head[0]) && base_rd_u64le(&cur, &head[1]) && base_rd_u64le(&cur, &head[2]) &&
              base_rd_u8(&cur, kind) && base_rd_u8(&cur, element) && base_rd_u8(&cur, flags) &&
              base_rd_u8(&cur, n_props);
    // An endpoint rule names labels, not properties.
    const bool ends = entry->kind == CAT_CONSTRAINT && *kind == CAT_CONSTRAINT_ENDPOINT;
    ok = ok && (ends ? *n_props == 0 : *n_props >= 1 && *n_props <= CAT_PROPS_MAX) &&
         (*element == CAT_ELEM_NODE || *element == CAT_ELEM_REL);
    for (uint32_t i = 0; ok && i < *n_props; i++) ok = base_rd_u64le(&cur, &props[i]);
    ok = ok && base_rd_u16le(&cur, &spec_len) && spec_len == (size_t)(cur.end - cur.p);
    if (!ok) return CN_ERR_CORRUPT_PAGE;
    *spec = (cn_slice){cur.p, spec_len};
    return CN_OK;
}

cn_status store_cat_props(const struct cat_entry *entry, uint64_t props[CAT_PROPS_MAX], uint8_t *n)
{
    uint64_t head[3];
    uint8_t kind = 0, element = 0, flags = 0;
    cn_slice spec;
    return cat_desc(entry, head, &kind, &element, &flags, props, n, &spec);
}

cn_status store_cat_key_index(const struct cat_entry *entry, uint64_t *key_index)
{
    uint64_t head[3], props[CAT_PROPS_MAX];
    uint8_t kind = 0, element = 0, flags = 0, n = 0;
    cn_slice spec;
    CN_TRY(cat_desc(entry, head, &kind, &element, &flags, props, &n, &spec));
    *key_index = head[2];
    return CN_OK;
}

cn_status store_cat_index_decode(const struct cat_entry *entry, struct cat_index *out)
{
    if (entry->kind != CAT_INDEX && entry->kind != CAT_FT_INDEX && entry->kind != CAT_VEC_INDEX) return CN_ERR_ARGUMENT;
    *out = (struct cat_index){.id = entry->id};
    uint64_t head[3];
    uint8_t flags = 0;
    CN_TRY(cat_desc(entry, head, &out->index_kind, &out->element, &flags, out->props, &out->n_props, &out->spec));
    out->graph = head[0];
    out->label = head[1];
    out->key_index = head[2];
    if (out->index_kind < CAT_INDEX_VALUE || out->index_kind > CAT_INDEX_VEC || flags != 0) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

cn_status store_cat_constraint_decode(const struct cat_entry *entry, struct cat_constraint *out)
{
    if (entry->kind != CAT_CONSTRAINT) return CN_ERR_ARGUMENT;
    *out = (struct cat_constraint){.id = entry->id};
    uint64_t head[3];
    uint8_t flags = 0;
    CN_TRY(cat_desc(entry, head, &out->kind, &out->element, &flags, out->props, &out->n_props, &out->spec));
    out->graph = head[0];
    out->label = head[1];
    out->key_index = head[2];
    out->unique = (flags & 1) != 0;
    if (out->kind < CAT_CONSTRAINT_UNIQUE || out->kind > CAT_CONSTRAINT_FOREIGN_KEY || (flags & ~1u) != 0)
        return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}
