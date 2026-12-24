#include "store_double.h"
#include "store_rebuild.h"
#include "txn.h"

struct store_double store_dbl;

void sd_reset(void)
{
    struct sch *sch = store_dbl.sch;
    memset(&store_dbl, 0, sizeof store_dbl);
    store_dbl.sch = sch;
}

static bool sd_refused(void)
{
    return store_dbl.refuse_at != 0 && --store_dbl.refuse_at == 0;
}

/* Every store call that reads or writes a key works in the worker's decode scratch slab, so each one here fills it. */
static void scratch_overwrite(void)
{
    if (store_dbl.sch != nullptr)
        memset(sch_worker_scratch(store_dbl.sch, SCH_SCRATCH_DECODE).ptr, 0xA5, MEM_SLAB_BYTES);
}

/* The first call of a change waits when the double is asked to, and the first byte of st marks the wait as taken. */
static bool waits(struct store_wstate *wstate)
{
    if (!store_dbl.wait || wstate->opaque[0] != 0) return false;
    wstate->opaque[0] = 1;
    store_dbl.waits++;
    return true;
}

static struct sd_node *node_find(uint64_t graph, uint64_t id)
{
    for (uint32_t i = 0; i < store_dbl.n_nodes; i++)
        if (store_dbl.node[i].live && store_dbl.node[i].graph == graph && store_dbl.node[i].id == id)
            return &store_dbl.node[i];
    return nullptr;
}

static uint64_t owner_id(const struct store_owner *owner)
{
    return owner->kind == FMT_TAG_NODE ? owner->node : owner->rel_id;
}

const struct sd_prop *sd_prop_get(uint8_t kind, uint64_t id, uint64_t key)
{
    for (uint32_t i = 0; i < store_dbl.n_props; i++) {
        const struct sd_prop *prop = &store_dbl.prop[i];
        if (prop->live && prop->owner.kind == kind && owner_id(&prop->owner) == id && prop->key == key) return prop;
    }
    return nullptr;
}

uint32_t sd_live_nodes(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < store_dbl.n_nodes; i++) n += store_dbl.node[i].live;
    return n;
}

uint32_t sd_live_rels(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < store_dbl.n_rels; i++) n += store_dbl.rel[i].live;
    return n;
}

static uint64_t name_find(uint8_t kind, const uint8_t *bytes, uint64_t len)
{
    if (kind == FMT_NAME_PROPERTY && len == 3 && memcmp(bytes, "@id", 3) == 0) return FMT_PROP_USERID;
    for (uint32_t i = 0; i < store_dbl.n_names; i++)
        if (store_dbl.name[i].kind == kind && store_dbl.name[i].len == len &&
            memcmp(store_dbl.name[i].text, bytes, len) == 0)
            return SD_NAME_BASE + i;
    return 0;
}

/* The bytes of a large string: its content is the LEB128 length, then the bytes. */
static cn_status lob_string(const val_ref *value, uint8_t *buf, uint32_t cap, cn_slice *out)
{
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    if (loc->lob.inner_tag != FMT_TAG_STRING || loc->lob.len > cap) return CN_ERR_TYPE;
    uint32_t got = 0;
    for (uint32_t done = 0; done < loc->lob.len; done += got) {
        CN_TRY(lob_read(store_dbl.stmt_ctx->pool, nullptr, loc, done, buf + done, (uint32_t)loc->lob.len - done, &got));
        if (got == 0) return CN_ERR_INTERNAL;
    }
    uint32_t head = 0;
    while (head < loc->lob.len && (buf[head] & 0x80u) != 0) head++;
    *out = (cn_slice){buf + head + 1, loc->lob.len - head - 1};
    return CN_OK;
}

uint64_t sd_name_id(uint8_t kind, const char *name)
{
    return name_find(kind, (const uint8_t *)name, strlen(name));
}

/* Ids counted up from 1 across all sequences. With wait set, the first call returns CN_WAIT and the replay takes. */
cn_status txn_seq_take(struct txn *, uint16_t seq, uint64_t graph, uint64_t n, struct sch_wait_desc *, uint64_t *first)
{
    if (store_dbl.wait && !store_dbl.seq_waiting) {
        store_dbl.seq_waiting = true;
        store_dbl.waits++;
        return CN_WAIT;
    }
    store_dbl.seq_waiting = false;
    store_dbl.seq_calls++;
    store_dbl.seq_last = seq;
    store_dbl.seq_graph = graph;
    *first = store_dbl.seq_next + 1;
    store_dbl.seq_next += n;
    return CN_OK;
}

/* The bytes of a term: its text, or the raw id of a blank node. */
static cn_slice term_bytes(const val_ref *term)
{
    return term->tag == FMT_TAG_BLANK_NODE ? (cn_slice){term->u.raw, sizeof(uint64_t)} : term->u.s;
}

bool txn_can_write(const struct txn *)
{
    return !store_dbl.read_only;
}

cn_status store_intern_n(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint16_t dict_keyspace,
                         uint8_t kind, uint64_t graph, uint64_t index, const val_ref *entries, uint32_t n,
                         uint64_t *ids)
{
    scratch_overwrite();
    if (dict_keyspace == FMT_KS_TERM2ID && kind == 0 && index == 0) {
        if (waits(wstate)) return CN_WAIT;
        for (uint32_t i = 0; i < n; i++) {
            bool found = false;
            CN_TRY(store_term_find(nullptr, graph, &entries[i], &found, &ids[i]));
            if (found) continue;
            const cn_slice bytes = term_bytes(&entries[i]);
            if ((entries[i].tag != FMT_TAG_STRING && entries[i].tag != FMT_TAG_IRI &&
                 entries[i].tag != FMT_TAG_BLANK_NODE) ||
                bytes.len >= sizeof store_dbl.term[0].text || store_dbl.n_terms == SD_TERMS)
                return CN_ERR_INTERNAL;
            struct sd_term *term = &store_dbl.term[store_dbl.n_terms];
            *term = (struct sd_term){.tag = entries[i].tag, .len = (uint32_t)bytes.len};
            memcpy(term->text, bytes.ptr, bytes.len);
            ids[i] = ++store_dbl.n_terms;
        }
        return CN_OK;
    }
    if (dict_keyspace != FMT_KS_NAMES || kind < FMT_NAME_LABEL || kind > FMT_NAME_PROPERTY || graph != 0 || index != 0)
        return CN_ERR_ARGUMENT;
    if (waits(wstate)) return CN_WAIT;
    static uint8_t text[sizeof store_dbl.name[0].text];
    for (uint32_t i = 0; i < n; i++) {
        cn_slice name_s = entries[i].u.s;
        if (entries[i].tag == FMT_TAG_LOB_REF)
            CN_TRY(lob_string(&entries[i], text, sizeof text, &name_s));
        else if (entries[i].tag != FMT_TAG_STRING || name_s.len > sizeof text)
            return CN_ERR_TYPE;
        ids[i] = name_find(kind, name_s.ptr, name_s.len);
        if (ids[i] != 0) continue;
        if (store_dbl.n_names == SD_NAMES) return CN_ERR_INTERNAL;
        struct sd_name *name = &store_dbl.name[store_dbl.n_names];
        *name = (struct sd_name){.kind = kind, .len = (uint32_t)name_s.len};
        memcpy(name->text, name_s.ptr, name->len);
        ids[i] = SD_NAME_BASE + store_dbl.n_names++;
    }
    return CN_OK;
}

cn_status store_intern_set_each(struct txn *txn, struct store_wstate *wstate, struct sch_wait_desc *wait, uint8_t kind,
                                uint64_t n, store_id_fn *id_at, void *ctx, uint64_t *set_id)
{
    uint64_t ids[SD_SET_IDS];
    if (n > SD_SET_IDS) return CN_ERR_ARGUMENT;
    for (uint64_t i = 0; i < n; i++) CN_TRY(id_at(ctx, i, &ids[i]));
    return store_intern_set(txn, wstate, wait, kind, ids, (uint32_t)n, set_id);
}

cn_status store_intern_set(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint8_t kind,
                           const uint64_t *ids, uint32_t n, uint64_t *set_id)
{
    scratch_overwrite();
    if (kind != FMT_NAME_LABEL_SET || n == 0 || n > SD_SET_IDS) return CN_ERR_ARGUMENT;
    for (uint32_t i = 1; i < n; i++)
        if (ids[i] <= ids[i - 1]) return CN_ERR_ARGUMENT;
    if (waits(wstate)) return CN_WAIT;
    for (uint32_t set_i = 0; set_i < store_dbl.n_sets; set_i++)
        if (store_dbl.set[set_i].n == n && memcmp(store_dbl.set[set_i].ids, ids, n * sizeof *ids) == 0) {
            *set_id = set_i + 1;
            return CN_OK;
        }
    if (store_dbl.n_sets == SD_SETS) return CN_ERR_INTERNAL;
    memcpy(store_dbl.set[store_dbl.n_sets].ids, ids, n * sizeof *ids);
    store_dbl.set[store_dbl.n_sets].n = n;
    *set_id = ++store_dbl.n_sets;
    return CN_OK;
}

cn_status store_node_create(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *wait, uint64_t graph,
                            uint64_t label_set, uint64_t *node)
{
    scratch_overwrite();
    if (store_dbl.before_create != nullptr) CN_TRY(store_dbl.before_create(wait));
    if (label_set > store_dbl.n_sets || store_dbl.n_nodes == SD_NODES) return CN_ERR_INTERNAL;
    if (waits(wstate)) return CN_WAIT;
    *node = 100 + store_dbl.n_nodes;
    store_dbl.node[store_dbl.n_nodes++] = (struct sd_node){graph, *node, label_set, true};
    return CN_OK;
}

cn_status store_node_set_labels(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint64_t graph,
                                uint64_t node, uint64_t label_set)
{
    scratch_overwrite();
    struct sd_node *n = node_find(graph, node);
    if (n == nullptr) return CN_ERR_ENTITY_NOT_FOUND;
    if (label_set > store_dbl.n_sets) return CN_ERR_INTERNAL;
    if (waits(wstate)) return CN_WAIT;
    n->set = label_set;
    return CN_OK;
}

cn_status store_detach_edges(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t,
                             struct store_detach *group, uint32_t)
{
    group->complete = false;
    return CN_OK;
}

cn_status store_node_delete(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint64_t graph,
                            uint64_t node, bool detach)
{
    scratch_overwrite();
    struct sd_node *n = node_find(graph, node);
    if (n == nullptr || !n->live) return CN_ERR_ENTITY_NOT_FOUND;
    if (waits(wstate)) return CN_WAIT;
    n->live = false;
    /* Without DETACH the relationships stay, for the statement's end to check, as store does. */
    for (uint32_t i = 0; i < store_dbl.n_rels && detach; i++)
        if (store_dbl.rel[i].src == node || store_dbl.rel[i].dst == node) store_dbl.rel[i].live = false;
    return CN_OK;
}

cn_status store_rel_create(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint64_t graph,
                           uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel_id)
{
    scratch_overwrite();
    if (node_find(graph, src) == nullptr || node_find(graph, dst) == nullptr) return CN_ERR_ENTITY_NOT_FOUND;
    if (store_dbl.n_rels == SD_RELS) return CN_ERR_INTERNAL;
    if (waits(wstate)) return CN_WAIT;
    *rel_id = 500 + store_dbl.n_rels;
    store_dbl.rel[store_dbl.n_rels++] = (struct sd_rel){graph, src, type, dst, *rel_id, true};
    return CN_OK;
}

cn_status store_rel_delete(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint64_t graph,
                           uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id)
{
    scratch_overwrite();
    for (uint32_t i = 0; i < store_dbl.n_rels; i++) {
        struct sd_rel *rel = &store_dbl.rel[i];
        if (!rel->live || rel->graph != graph || rel->id != rel_id) continue;
        if (rel->src != src || rel->type != type || rel->dst != dst) return CN_ERR_INTERNAL;
        if (waits(wstate)) return CN_WAIT;
        rel->live = false;
        return CN_OK;
    }
    return CN_ERR_ENTITY_NOT_FOUND;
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
    store_dbl.update_batches++;
    return CN_EOF;
}

cn_status store_prop_put(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *,
                         const struct store_owner *owner, uint64_t prop, const val_ref *value)
{
    scratch_overwrite();
    if (owner->kind == FMT_TAG_NODE && node_find(owner->graph, owner->node) == nullptr) return CN_ERR_ENTITY_NOT_FOUND;
    if (waits(wstate)) return CN_WAIT;
    if (prop == FMT_PROP_USERID && value != nullptr) {
        bool found = false;
        struct store_owner other;
        CN_TRY(store_userid_find(nullptr, owner->graph, owner->kind, value, &found, &other));
        if (found && owner_id(&other) != owner_id(owner)) return CN_ERR_CONSTRAINT;
    }
    struct sd_prop *prop_p = (struct sd_prop *)(uintptr_t)sd_prop_get(owner->kind, owner_id(owner), prop);
    if (value == nullptr) {
        if (prop_p != nullptr) prop_p->live = false;
        return CN_OK;
    }
    if (prop_p == nullptr) {
        if (store_dbl.n_props == SD_PROPS) return CN_ERR_INTERNAL;
        prop_p = &store_dbl.prop[store_dbl.n_props++];
    }
    *prop_p = (struct sd_prop){.owner = *owner, .key = prop, .v = *value, .live = true};
    if (value->tag == FMT_TAG_STRING) {
        if (value->u.s.len >= sizeof prop_p->text) return CN_ERR_INTERNAL;
        memcpy(prop_p->text, value->u.s.ptr, value->u.s.len);
        prop_p->v.u.s.ptr = (const uint8_t *)prop_p->text;
    }
    return CN_OK;
}

cn_status store_element_labels(struct txn *, const struct store_owner *owner,
                               cn_status (*label)(void *ctx, uint64_t label), void *ctx)
{
    if (sd_refused()) return CN_ERR_NO_FRAME;
    scratch_overwrite();
    const struct sd_node *n = node_find(owner->graph, owner->node);
    if (owner->kind != FMT_TAG_NODE || n == nullptr) return CN_ERR_ENTITY_NOT_FOUND;
    for (uint32_t i = 0; n->set != 0 && i < store_dbl.set[n->set - 1].n; i++)
        CN_TRY(label(ctx, store_dbl.set[n->set - 1].ids[i]));
    return CN_OK;
}

cn_status store_node_has_label(struct txn *, uint64_t graph, uint64_t node, uint64_t label, bool *has)
{
    if (sd_refused()) return CN_ERR_NO_FRAME;
    scratch_overwrite();
    const struct sd_node *n = node_find(graph, node);
    if (n == nullptr) return CN_ERR_ENTITY_NOT_FOUND;
    *has = false;
    for (uint32_t i = 0; n->set != 0 && i < store_dbl.set[n->set - 1].n; i++)
        *has = *has || store_dbl.set[n->set - 1].ids[i] == label;
    return CN_OK;
}

cn_status store_catalog_get(struct txn *, uint8_t kind, uint64_t id, struct cat_entry *out)
{
    scratch_overwrite();
    uint64_t known = kind == CAT_INDEX        ? store_dbl.index_id
                     : kind == CAT_CONSTRAINT ? store_dbl.constraint_id
                     : kind == CAT_FT_INDEX   ? store_dbl.fts_id
                                              : 0;
    if (kind == CAT_FT_INDEX && id == store_dbl.second_fts_id) known = id;
    if (id == 0 || id != known) return CN_ERR_ENTITY_NOT_FOUND;
    *out = (struct cat_entry){.id = id, .kind = kind};
    return CN_OK;
}

cn_status store_cat_constraint_decode(const struct cat_entry *entry, struct cat_constraint *out)
{
    *out = (struct cat_constraint){.id = entry->id,
                                   .key_index = entry->id + SD_KEY_INDEX_BASE,
                                   .props = {SD_INDEX_PROP},
                                   .kind = CAT_CONSTRAINT_UNIQUE,
                                   .element = CAT_ELEM_NODE,
                                   .n_props = 1,
                                   .unique = true};
    return CN_OK;
}

cn_status store_cat_index_decode(const struct cat_entry *entry, struct cat_index *out)
{
    *out = (struct cat_index){.id = entry->id,
                              .key_index = entry->id + SD_KEY_INDEX_BASE,
                              .props = {SD_INDEX_PROP},
                              .index_kind = entry->kind == CAT_FT_INDEX ? CAT_INDEX_FTS : CAT_INDEX_VALUE,
                              .element = CAT_ELEM_NODE,
                              .n_props = 1};
    return CN_OK;
}

cn_status store_index_register(struct txn *, const struct run_ctx *, uint8_t index_kind, const struct cat_index *index)
{
    if (index_kind != CAT_INDEX_FTS || (index->id != store_dbl.fts_id && index->id != store_dbl.second_fts_id))
        return CN_ERR_INTERNAL;
    uint32_t i = 0;
    while (i < store_dbl.registered && store_dbl.held_id[i] != index->id) i++;
    if (i == 4) return CN_ERR_INTERNAL;
    if (i == store_dbl.registered) store_dbl.held_id[store_dbl.registered++] = index->id;
    store_dbl.held[i] = index;
    return CN_OK;
}

cn_status store_index_flush(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, const struct run_ctx *)
{
    scratch_overwrite();
    if (waits(wstate)) return CN_WAIT;
    for (uint32_t i = 0; i < store_dbl.registered; i++)
        if (store_dbl.held[i]->id != store_dbl.held_id[i] || store_dbl.held[i]->index_kind != CAT_INDEX_FTS)
            return CN_ERR_INTERNAL;
    store_dbl.flushed++;
    return CN_OK;
}

void sd_node_add(uint64_t graph, uint64_t id)
{
    CN_ASSERT(store_dbl.n_nodes < SD_NODES);
    store_dbl.node[store_dbl.n_nodes++] = (struct sd_node){.graph = graph, .id = id, .live = true};
}

uint64_t sd_rel_add(uint64_t graph, uint64_t src, uint64_t type, uint64_t dst)
{
    CN_ASSERT(store_dbl.n_rels < SD_RELS);
    uint64_t rel_id = 500 + store_dbl.n_rels;
    store_dbl.rel[store_dbl.n_rels++] = (struct sd_rel){graph, src, type, dst, rel_id, true};
    return rel_id;
}

/* Iterators over the keys that the double's records imply, a few rows per call so that callers cross row blocks:
 * KS_NODE, KS_LABEL, KS_RTYPE, KS_OUT, KS_IN, KS_KEY, KS_GRAPHS and the node properties of KS_NPROP. */
enum : uint32_t { SD_KEY_MAX = 64, SD_ITER_ROWS = 5, SD_VAL_MAX = 512 };
static_assert(FMT_GRAPHS_ROW_BYTES <= SD_VAL_MAX);
struct sd_iter {
    uint16_t tag;
    uint64_t index;
    uint8_t low[SD_KEY_MAX], high[SD_KEY_MAX];
    uint32_t low_len, high_len;
    bool open, inclusive;
    uint8_t keys[SD_ITER_ROWS][SD_KEY_MAX];
    uint8_t vals[SD_ITER_ROWS][SD_VAL_MAX];
    struct store_rows rows;
};
static_assert(sizeof(struct sd_iter) <= STORE_ITER_BYTES);

static uint32_t sd_put(uint8_t *out, uint16_t tag, const uint64_t *cols, uint32_t n)
{
    out[0] = (uint8_t)(tag >> 8);
    out[1] = (uint8_t)tag;
    for (uint32_t col = 0; col < n; col++)
        for (uint32_t byte = 0; byte < 8; byte++) out[2 + 8 * col + byte] = (uint8_t)(cols[col] >> (56 - 8 * byte));
    return 2 + 8 * n;
}

/* The idx-th key of tag, any order, or 0 if past the last. */
static uint32_t sd_entry(uint16_t tag, uint64_t index, uint32_t idx, uint8_t *out)
{
    if (tag == FMT_KS_GRAPHS) {
        if (idx >= store_dbl.n_graphs) return 0;
        const struct sd_graph *graph = &store_dbl.graph[idx];
        if (!graph->live) return 1;
        return sd_put(out, tag, (const uint64_t[]){graph->graph, graph->named}, 2);
    }
    if (tag == FMT_KS_OUT || tag == FMT_KS_IN || tag == FMT_KS_RTYPE) {
        if (idx >= store_dbl.n_rels) return 0;
        const struct sd_rel *rel = &store_dbl.rel[idx];
        if (!rel->live) return 1;
        if (tag == FMT_KS_IN && rel->id == store_dbl.missing_in) return 1;
        if (tag == FMT_KS_RTYPE)
            return sd_put(out, tag, (const uint64_t[]){rel->graph, rel->type, rel->src, rel->id}, 4);
        const bool fwd = tag == FMT_KS_OUT;
        return sd_put(
            out, tag,
            (const uint64_t[]){rel->graph, fwd ? rel->src : rel->dst, rel->type, fwd ? rel->dst : rel->src, rel->id},
            5);
    }
    if (tag == FMT_KS_SPOG || tag == FMT_KS_POSG || tag == FMT_KS_OSPG) {
        if (idx >= store_dbl.n_quads) return 0;
        const uint64_t *quad = store_dbl.quad[idx];
        static const uint8_t orders[3][3] = {{1, 2, 3}, {2, 3, 1}, {3, 1, 2}};
        const uint8_t *order = orders[tag == FMT_KS_SPOG ? 0 : tag == FMT_KS_POSG ? 1 : 2];
        return sd_put(out, tag, (const uint64_t[]){quad[0], quad[order[0]], quad[order[1]], quad[order[2]], quad[4]},
                      5);
    }
    if (tag == FMT_KS_KEY) {
        if (idx >= store_dbl.n_keys) return 0;
        const struct sd_key_entry *entry = &store_dbl.key[idx];
        if (entry->index != index) return 1;
        return sd_put(
            out, tag,
            (const uint64_t[]){entry->graph, entry->index, (uint64_t)entry->value ^ (1ull << 63), entry->node}, 4);
    }
    if (tag == FMT_KS_NPROP) {
        if (idx >= store_dbl.n_props) return 0;
        const struct sd_prop *prop = &store_dbl.prop[idx];
        if (!prop->live || prop->owner.kind != FMT_TAG_NODE) return 1;
        return sd_put(out, tag, (const uint64_t[]){prop->owner.graph, prop->key, prop->owner.node}, 3);
    }
    // KS_NODE: one key per node. KS_LABEL: SD_SET_IDS slots per node.
    uint32_t per = tag == FMT_KS_LABEL ? SD_SET_IDS : 1;
    if (idx >= store_dbl.n_nodes * per) return 0;
    const struct sd_node *node = &store_dbl.node[idx / per];
    if (!node->live) return 1;
    if (tag == FMT_KS_NODE) return sd_put(out, tag, (const uint64_t[]){node->graph, node->id}, 2);
    if (node->set == 0 || idx % per >= store_dbl.set[node->set - 1].n) return 1;
    return sd_put(out, tag, (const uint64_t[]){node->graph, store_dbl.set[node->set - 1].ids[idx % per], node->id}, 3);
}

static int sd_cmp(const uint8_t *key, uint32_t len, const uint8_t *other, uint32_t other_len)
{
    uint32_t common = len < other_len ? len : other_len;
    int order = memcmp(key, other, common);
    return order != 0 ? order : (int)(len > other_len) - (int)(len < other_len);
}

cn_status store_iter_open(struct store_iter *iter, struct txn *, const struct run_ctx *, uint16_t keyspace, uint64_t,
                          uint64_t index, cn_slice low, cn_slice high, const struct bt_pred *pred)
{
    if (sd_refused()) return CN_ERR_NO_FRAME;
    struct sd_iter *state = (struct sd_iter *)iter->opaque;
    bool known = keyspace == FMT_KS_OUT || keyspace == FMT_KS_IN || keyspace == FMT_KS_RTYPE ||
                 keyspace == FMT_KS_NODE || keyspace == FMT_KS_LABEL || keyspace == FMT_KS_KEY ||
                 keyspace == FMT_KS_SPOG || keyspace == FMT_KS_POSG || keyspace == FMT_KS_OSPG ||
                 keyspace == FMT_KS_GRAPHS || keyspace == FMT_KS_NPROP;
    if (!known || (index != 0) != (keyspace == FMT_KS_KEY) || low.len > SD_KEY_MAX || high.len > SD_KEY_MAX)
        return CN_ERR_INTERNAL;
    memset(state, 0, sizeof *state);
    state->tag = keyspace;
    state->index = index;
    memcpy(state->low, low.ptr, low.len);
    state->low_len = (uint32_t)low.len;
    if (high.len != 0) memcpy(state->high, high.ptr, high.len);
    state->high_len = (uint32_t)high.len;
    state->open = state->inclusive = true;
    store_dbl.open_iters++;
    store_dbl.nprop_opens += keyspace == FMT_KS_NPROP;
    store_dbl.side_scans += (keyspace == FMT_KS_OUT || keyspace == FMT_KS_IN) && low.len == 10;
    if (keyspace == FMT_KS_NPROP && pred != nullptr) {
        store_dbl.nprop_preds++;
        store_dbl.pred_low_len = (uint32_t)pred->low.len;
        store_dbl.pred_high_len = (uint32_t)pred->high.len;
        if (pred->low.len == 8) memcpy(store_dbl.pred_low, pred->low.ptr, 8);
        if (pred->high.len == 8) memcpy(store_dbl.pred_high, pred->high.ptr, 8);
    }
    return CN_OK;
}

cn_status store_iter_node_end(struct store_iter *iter, cn_slice prefix, uint64_t *last)
{
    const struct store_rows *rows;
    cn_status status;
    while ((status = store_iter_next_rows(iter, &rows)) == CN_OK)
        *last = base_be64(rows->row[rows->n - 1].key.ptr + prefix.len);
    return status == CN_EOF ? CN_OK : status;
}

cn_status store_iter_range(struct store_iter *iter, cn_slice low, cn_slice high)
{
    const struct sd_iter *state = (const struct sd_iter *)iter->opaque;
    if (!state->open) return CN_ERR_ARGUMENT;
    if (sd_refused()) return CN_ERR_NO_FRAME;
    const uint16_t tag = state->tag;
    const uint64_t index = state->index;
    store_dbl.open_iters--;
    store_dbl.iter_ranges++;
    const uint32_t refuse_at = store_dbl.refuse_at;
    store_dbl.refuse_at = 0;
    const cn_status status = store_iter_open(iter, nullptr, nullptr, tag, 0, index, low, high, nullptr);
    store_dbl.refuse_at = refuse_at;
    return status;
}

/* The KS_GRAPHS row of a key (graph, named) as its encoded value in out, empty when there is none. */
static cn_slice sd_graph_value(const uint8_t *key, uint8_t *out)
{
    uint64_t graph = 0, named = 0;
    for (uint32_t i = 0; i < 8; i++) {
        graph = graph << 8 | key[2 + i];
        named = named << 8 | key[10 + i];
    }
    for (uint32_t i = 0; i < store_dbl.n_graphs; i++) {
        const struct sd_graph *row = &store_dbl.graph[i];
        if (!row->live || row->graph != graph || row->named != named) continue;
        base_wcursor cur = {out, out + FMT_GRAPHS_ROW_BYTES};
        CN_ASSERT(fmt_graphs_row_encode(&row->row, &cur));
        return (cn_slice){out, (uint64_t)(cur.p - out)};
    }
    return (cn_slice){out, 0};
}

static cn_slice sd_prop_value(const uint8_t *key, uint8_t *out);

cn_status store_iter_next_rows(struct store_iter *iter, const struct store_rows **out)
{
    if (sd_refused()) return CN_ERR_NO_FRAME;
    struct sd_iter *state = (struct sd_iter *)iter->opaque;
    store_dbl.iter_calls++;
    state->rows.n = 0;
    while (state->rows.n < SD_ITER_ROWS) {
        uint8_t best[SD_KEY_MAX];
        uint32_t best_len = 0;
        uint8_t key[SD_KEY_MAX];
        uint32_t len = 0;
        for (uint32_t i = 0; (len = sd_entry(state->tag, state->index, i, key)) != 0; i++) {
            if (len == 1) continue;
            // An unbounded range still ends at the graph's tree boundary.
            if (state->low_len >= 10 && memcmp(key, state->low, 10) != 0) continue;
            int from = sd_cmp(key, len, state->low, state->low_len);
            if (from < 0 || (from == 0 && !state->inclusive)) continue;
            if (state->high_len != 0 && sd_cmp(key, len, state->high, state->high_len) >= 0) continue;
            if (best_len == 0 || sd_cmp(key, len, best, best_len) < 0) {
                memcpy(best, key, len);
                best_len = len;
            }
        }
        if (best_len == 0) break;
        memcpy(state->keys[state->rows.n], best, best_len);
        state->rows.row[state->rows.n] = (struct store_row){.key = {state->keys[state->rows.n], best_len}};
        if (state->tag == FMT_KS_GRAPHS)
            state->rows.row[state->rows.n].value = sd_graph_value(best, state->vals[state->rows.n]);
        if (state->tag == FMT_KS_NPROP)
            state->rows.row[state->rows.n].value = sd_prop_value(best, state->vals[state->rows.n]);
        state->rows.n++;
        memcpy(state->low, best, best_len);
        state->low_len = best_len;
        state->inclusive = false;
    }
    if (state->rows.n == 0) return CN_EOF;
    *out = &state->rows;
    return CN_OK;
}

/* A block of what store_iter_next_rows gives, so it holds at most SD_ITER_ROWS rows. The payload columns are 0. */
cn_status store_iter_next_column(struct store_iter *iter, struct fmt_block *out, struct fmt_numbers *numbers)
{
    if (numbers) numbers->tag = 0;
    struct sd_iter *state = (struct sd_iter *)iter->opaque;
    const struct fmt_keyspace_info *info = fmt_keyspace(state->tag);
    if (info == nullptr || info->leaf_kind != FMT_PAGE_LEAF_PACKED) return CN_ERR_ARGUMENT;
    const struct store_rows *rows = nullptr;
    CN_TRY(store_iter_next_rows(iter, &rows));
    memset(out, 0, sizeof *out);
    out->n_rows = rows->n;
    out->keyspace = state->tag;
    out->arity = info->arity;
    out->key_cols = info->key_cols;
    out->has_value = info->has_value;
    for (uint32_t i = 0; i < rows->n; i++) {
        const uint8_t *key = rows->row[i].key.ptr;
        for (uint32_t col = 0; col < info->key_cols; col++)
            for (uint32_t b = 0; b < 8; b++) out->columns[col][i] = out->columns[col][i] << 8 | key[10 + 8 * col + b];
        const cn_slice value = rows->row[i].value;
        if (info->has_value)
            out->values[i] = (struct fmt_value_ref){.body = {value.ptr + 1, value.len - 1}, .tag = value.ptr[0]};
        if (info->has_value && value.ptr[0] == FMT_TAG_STRING) {
            out->values[i].scalar = i + 1;
            for (uint32_t j = 0; j < i; j++)
                if (rows->row[j].value.len == value.len && !memcmp(rows->row[j].value.ptr, value.ptr, value.len))
                    out->values[i].scalar = out->values[j].scalar;
        }
    }
    return CN_OK;
}

void store_iter_close(struct store_iter *iter)
{
    struct sd_iter *state = (struct sd_iter *)iter->opaque;
    if (state->open) store_dbl.open_iters--;
    state->open = false;
}

void sd_node_labels(uint64_t graph, uint64_t id, const uint64_t *labels, uint32_t n)
{
    struct sd_node *node = node_find(graph, id);
    CN_ASSERT(node != nullptr && n <= SD_SET_IDS && store_dbl.n_sets < SD_SETS);
    memcpy(store_dbl.set[store_dbl.n_sets].ids, labels, n * sizeof *labels);
    store_dbl.set[store_dbl.n_sets].n = n;
    node->set = ++store_dbl.n_sets;
}

void sd_key_add(uint64_t graph, uint64_t index, int64_t value, uint64_t node)
{
    CN_ASSERT(store_dbl.n_keys < SD_KEYS);
    store_dbl.key[store_dbl.n_keys++] = (struct sd_key_entry){graph, index, value, node};
}

/* One integer: the value component of the double's KS_KEY is the integer, sign bit flipped, big-endian. */
cn_status store_index_range(const struct txn *, uint64_t graph, uint64_t index, const val_ref *values, uint32_t n,
                            uint8_t *low, uint32_t *low_len, uint8_t *high, uint32_t *high_len)
{
    if (n != 1 || values[0].tag != FMT_TAG_INTEGER) return CN_ERR_ARGUMENT;
    *low_len = sd_put(low, FMT_KS_KEY, (const uint64_t[]){graph, index, (uint64_t)values[0].u.i ^ (1ull << 63)}, 3);
    memcpy(high, low, *low_len);
    *high_len = *low_len;
    for (uint32_t i = *low_len; i > 2; i--)
        if (++high[i - 1] != 0) return CN_OK;
    *high_len = 0;
    return CN_OK;
}

cn_status store_index_span(const struct txn *txn, uint64_t graph, uint64_t index, const val_ref *from,
                           const val_ref *to, bool prefix, uint8_t *low, uint32_t *low_len, uint8_t *high,
                           uint32_t *high_len, bool *any)
{
    const val_ref least = {.tag = FMT_TAG_INTEGER, .u.i = INT64_MIN}, most = {.tag = FMT_TAG_INTEGER, .u.i = INT64_MAX};
    uint8_t other[FMT_KEY_MAX];
    uint32_t other_len = 0;
    if (prefix) return CN_ERR_ARGUMENT;
    *any = true;
    CN_TRY(store_index_range(txn, graph, index, from != nullptr ? from : &least, 1, low, low_len, other, &other_len));
    return store_index_range(txn, graph, index, to != nullptr ? to : &most, 1, other, &other_len, high, high_len);
}

static struct sd_rel *rel_find(uint64_t graph, uint64_t rel_id)
{
    for (uint32_t i = 0; i < store_dbl.n_rels; i++)
        if (store_dbl.rel[i].live && store_dbl.rel[i].graph == graph && store_dbl.rel[i].id == rel_id)
            return &store_dbl.rel[i];
    return nullptr;
}

struct sd_sink {
    struct val_sink base;
    uint8_t buf[FMT_INLINE_VALUE_MAX + 16];
    uint32_t len;
};

static cn_status sd_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct sd_sink *out = (struct sd_sink *)sink;
    if (n > sizeof out->buf - out->len) return CN_ERR_INTERNAL;
    memcpy(out->buf + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* The value encoding of a KS_NPROP key (graph, key, node). */
static cn_slice sd_prop_value(const uint8_t *key, uint8_t *out)
{
    uint64_t prop_key = 0, node = 0;
    for (uint32_t i = 0; i < 8; i++) {
        prop_key = prop_key << 8 | key[10 + i];
        node = node << 8 | key[18 + i];
    }
    const struct sd_prop *prop = sd_prop_get(FMT_TAG_NODE, node, prop_key);
    CN_ASSERT(prop != nullptr);
    struct sd_sink enc = {{sd_sink_write}, {0}, 0};
    cn_status status = val_encode(&prop->v, &enc.base);
    CN_ASSERT(status == CN_OK && enc.len <= SD_VAL_MAX);
    memcpy(out, enc.buf, enc.len);
    return (cn_slice){out, enc.len};
}

cn_status store_element_props(struct txn *, const struct store_owner *owner,
                              cn_status (*prop)(void *ctx, uint64_t prop, cn_slice value_enc, bool is_lob), void *ctx)
{
    if (sd_refused()) return CN_ERR_NO_FRAME;
    scratch_overwrite();
    bool node = owner->kind == FMT_TAG_NODE;
    if (node ? node_find(owner->graph, owner->node) == nullptr : rel_find(owner->graph, owner->rel_id) == nullptr)
        return CN_ERR_ENTITY_NOT_FOUND;
    store_dbl.prop_reads++;
    for (uint32_t i = 0; i < store_dbl.n_props; i++) {
        const struct sd_prop *row = &store_dbl.prop[i];
        if (!row->live || row->owner.kind != owner->kind || owner_id(&row->owner) != owner_id(owner)) continue;
        static struct sd_sink enc;
        enc = (struct sd_sink){{sd_sink_write}, {0}, 0};
        CN_TRY(val_encode(&row->v, &enc.base));
        CN_TRY(prop(ctx, row->key, (cn_slice){enc.buf, enc.len}, false));
    }
    return CN_OK;
}

cn_status store_row_lob(const struct txn *, cn_slice, lob_loc *)
{
    return CN_ERR_INTERNAL; /* the double stores no large values */
}

cn_status store_name_find(struct txn *, uint8_t kind, const struct base_src *name, bool *found, uint64_t *id)
{
    if (sd_refused()) return CN_ERR_NO_FRAME;
    static uint8_t text[sizeof store_dbl.name[0].text];
    scratch_overwrite();
    store_dbl.name_finds++;
    *found = false;
    if (name->len > sizeof text) return CN_OK;
    uint32_t got = 0;
    for (uint64_t done = 0; done < name->len; done += got) {
        CN_TRY(name->read_at(name, done, text + done, (uint32_t)(name->len - done), &got));
        if (got == 0) return CN_ERR_INTERNAL;
    }
    *id = name_find(kind, text, name->len);
    *found = *id != 0;
    return CN_OK;
}

cn_status store_name_get(struct txn *, uint8_t kind, uint64_t id, struct val_sink *out)
{
    scratch_overwrite();
    if (id < SD_NAME_BASE || id - SD_NAME_BASE >= store_dbl.n_names || store_dbl.name[id - SD_NAME_BASE].kind != kind)
        return CN_ERR_ENTITY_NOT_FOUND;
    const struct sd_name *name = &store_dbl.name[id - SD_NAME_BASE];
    return out->write(out, (const uint8_t *)name->text, name->len);
}

cn_status store_stmt_open(struct txn *, const struct run_ctx *ctx)
{
    store_dbl.stmt_opens++;
    store_dbl.stmt_ctx = ctx;
    return CN_OK;
}
void store_stmt_count_into(struct txn *, _Atomic(uint64_t) *) {}

cn_status store_stmt_check(struct txn *)
{
    scratch_overwrite();
    store_dbl.stmt_checks++;
    if (!store_dbl.orphan) return CN_OK;
    return base_error_set(store_dbl.stmt_ctx->error, CN_ERR_CONSTRAINT, 0, "foreign key");
}

uint64_t sd_term_add(uint8_t tag, const char *text)
{
    CN_ASSERT(store_dbl.n_terms < SD_TERMS && strlen(text) < sizeof store_dbl.term[0].text);
    struct sd_term *term = &store_dbl.term[store_dbl.n_terms++];
    term->tag = tag;
    term->len = (uint32_t)strlen(text);
    memcpy(term->text, text, strlen(text) + 1);
    return store_dbl.n_terms;
}

/* The first quad of an unlisted named graph writes its KS_GRAPHS row without the flag (06-model.md). */
static void graph_touch(uint64_t graph, uint64_t named)
{
    if (named == 0) return;
    for (uint32_t i = 0; i < store_dbl.n_graphs; i++)
        if (store_dbl.graph[i].graph == graph && store_dbl.graph[i].named == named) return;
    CN_ASSERT(store_dbl.n_graphs < SD_GRAPH_ROWS);
    store_dbl.graph[store_dbl.n_graphs++] = (struct sd_graph){.graph = graph, .named = named, .live = true};
}

void sd_quad_add(uint64_t graph, uint64_t subject, uint64_t predicate, uint64_t object, uint64_t name)
{
    CN_ASSERT(store_dbl.n_quads < SD_QUADS);
    memcpy(store_dbl.quad[store_dbl.n_quads++], (const uint64_t[]){graph, subject, predicate, object, name},
           5 * sizeof(uint64_t));
    graph_touch(graph, name);
}

uint32_t sd_quad_find(uint64_t graph, const uint64_t spog[4])
{
    for (uint32_t i = 0; i < store_dbl.n_quads; i++)
        if (store_dbl.quad[i][0] == graph && memcmp(&store_dbl.quad[i][1], spog, 4 * sizeof(uint64_t)) == 0) return i;
    return UINT32_MAX;
}

cn_status store_quad_put(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint64_t graph,
                         const uint64_t spog[4], bool *was_new)
{
    scratch_overwrite();
    if (waits(wstate)) return CN_WAIT;
    *was_new = sd_quad_find(graph, spog) == UINT32_MAX;
    if (*was_new) sd_quad_add(graph, spog[0], spog[1], spog[2], spog[3]);
    return CN_OK;
}

cn_status store_quad_del(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint64_t graph,
                         const uint64_t spog[4], bool *existed)
{
    scratch_overwrite();
    if (waits(wstate)) return CN_WAIT;
    uint32_t at = sd_quad_find(graph, spog);
    *existed = at != UINT32_MAX;
    if (*existed) memcpy(store_dbl.quad[at], store_dbl.quad[--store_dbl.n_quads], sizeof store_dbl.quad[0]);
    return CN_OK;
}

cn_status store_term_find(struct txn *, uint64_t, const val_ref *term, bool *found, uint64_t *id)
{
    scratch_overwrite();
    *found = false;
    const cn_slice bytes = term_bytes(term);
    for (uint32_t i = 0; i < store_dbl.n_terms && !*found; i++) {
        const struct sd_term *known = &store_dbl.term[i];
        *found = known->tag == term->tag && bytes.len == known->len && memcmp(known->text, bytes.ptr, bytes.len) == 0;
        *id = i + 1;
    }
    return CN_OK;
}

cn_status store_graph_default(struct txn *, uint64_t *instance, uint64_t *catalog_id)
{
    scratch_overwrite();
    *instance = SD_DEFAULT_GRAPH;
    *catalog_id = SD_DEFAULT_CATALOG;
    return CN_OK;
}

static uint32_t lpg_find(const struct base_src *name, char *text, uint32_t *len)
{
    *len = 0;
    if (name->len >= sizeof store_dbl.lpg[0].name ||
        name->read_at(name, 0, (uint8_t *)text, (uint32_t)name->len, len) != CN_OK)
        return UINT32_MAX - 1;
    for (uint32_t i = 0; i < store_dbl.n_lpg; i++)
        if (store_dbl.lpg[i].len == *len && memcmp(store_dbl.lpg[i].name, text, *len) == 0) return i;
    return UINT32_MAX;
}

cn_status store_graph_resolve(struct txn *, const struct base_src *name, uint64_t *graph)
{
    char text[32];
    uint32_t len = 0;
    const uint32_t at = lpg_find(name, text, &len);
    if (len == 7 && memcmp(text, "default", 7) == 0) {
        *graph = SD_DEFAULT_GRAPH;
        return CN_OK;
    }
    if (at >= store_dbl.n_lpg || store_dbl.lpg[at].instance == 0) return CN_ERR_ENTITY_NOT_FOUND;
    *graph = store_dbl.lpg[at].instance;
    return CN_OK;
}

/* Names only: the instance that a name points at, 0 once dropped. With wait set, the first call returns CN_WAIT. */
cn_status store_graph_replace(struct txn *, struct store_wstate *wst, struct sch_wait_desc *,
                              const struct base_src *name, uint64_t new_graph)
{
    char text[32];
    uint32_t len = 0;
    uint32_t at = lpg_find(name, text, &len);
    if (at == UINT32_MAX - 1) return CN_ERR_ARGUMENT;
    if (at == UINT32_MAX && new_graph == 0) return CN_ERR_ENTITY_NOT_FOUND;
    if (waits(wst)) return CN_WAIT;
    if (at == UINT32_MAX) {
        if (store_dbl.n_lpg == SD_LPG_NAMES) return CN_ERR_CATALOG_FULL;
        at = store_dbl.n_lpg++;
        memcpy(store_dbl.lpg[at].name, text, len);
        store_dbl.lpg[at].len = len;
    }
    store_dbl.lpg[at].instance = new_graph;
    return CN_OK;
}

static struct sd_graph *graph_row(uint64_t graph, uint64_t named)
{
    for (uint32_t i = 0; i < store_dbl.n_graphs; i++)
        if (store_dbl.graph[i].graph == graph && store_dbl.graph[i].named == named) return &store_dbl.graph[i];
    return nullptr;
}

static uint32_t named_quads(uint64_t graph, uint64_t named)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < store_dbl.n_quads; i++)
        if (store_dbl.quad[i][0] == graph && store_dbl.quad[i][4] == named) n++;
    return n;
}

static void named_quads_delete(uint64_t graph, uint64_t named)
{
    for (uint32_t i = 0; i < store_dbl.n_quads;) {
        if (store_dbl.quad[i][0] == graph && store_dbl.quad[i][4] == named)
            memcpy(store_dbl.quad[i], store_dbl.quad[--store_dbl.n_quads], sizeof store_dbl.quad[0]);
        else
            i++;
    }
}

/* Store's rules (06-model.md): CREATE needs an absent graph, and DROP and CLEAR a present one, unless silent. The
 * default graph (0) always exists, and only CLEAR applies to it. */
cn_status store_named_graph_op(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, uint64_t graph,
                               uint64_t named, uint8_t action, bool silent)
{
    scratch_overwrite();
    if (action < STORE_GRAPH_CREATE || action > STORE_GRAPH_DROP || (named == 0 && action != STORE_GRAPH_CLEAR))
        return CN_ERR_ARGUMENT;
    struct sd_graph *row = graph_row(graph, named);
    const bool listed = row != nullptr && (row->row.flags & FMT_GRAPHS_DROPPED) == 0;
    const bool exists =
        named == 0 || (listed && ((row->row.flags & FMT_GRAPHS_EXPLICIT) != 0 || named_quads(graph, named) > 0));
    if (action == STORE_GRAPH_CREATE ? exists : !exists) {
        if (silent) return CN_OK;
        return action == STORE_GRAPH_CREATE ? CN_ERR_SEMANTIC : CN_ERR_ENTITY_NOT_FOUND;
    }
    if (waits(wstate)) return CN_WAIT;
    if (action != STORE_GRAPH_CREATE) named_quads_delete(graph, named);
    if (action == STORE_GRAPH_DROP) row->row.flags = FMT_GRAPHS_DROPPED;
    if (action == STORE_GRAPH_CREATE) {
        if (row == nullptr) {
            if (store_dbl.n_graphs == SD_GRAPH_ROWS) return CN_ERR_INTERNAL;
            row = &store_dbl.graph[store_dbl.n_graphs++];
            *row = (struct sd_graph){.graph = graph, .named = named, .live = true};
        }
        row->row = (struct fmt_graphs_row){.generation = row->row.generation + 1, .flags = FMT_GRAPHS_EXPLICIT};
    }
    return CN_OK;
}

cn_status store_tree_shape(struct txn *, uint16_t, uint64_t, uint64_t, struct store_shape *out)
{
    *out = (struct store_shape){.pages = 1, .entries = 16, .height = 1};
    return CN_OK;
}

cn_status store_stat_read(struct txn *, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value)
{
    if (sd_refused()) return CN_ERR_NO_FRAME;
    scratch_overwrite();
    *value = 0;
    if (stat == STAT_QUADS && subject[0] == 0 && subject[1] != 0) *value = named_quads(graph, subject[1]);
    for (uint32_t i = 0; stat == STAT_RELS && i < store_dbl.n_rels; i++) {
        const struct sd_rel *rel = &store_dbl.rel[i];
        *value += rel->live && rel->graph == graph && (!subject[0] || rel->type == subject[0]);
    }
    // The live nodes of the graph, or those with the label subject[0], as the store counts them.
    for (uint32_t i = 0; stat == STAT_NODES && i < store_dbl.n_nodes; i++) {
        const struct sd_node *node = &store_dbl.node[i];
        bool counts = node->live && node->graph == graph && subject[0] == 0;
        for (uint32_t k = 0; node->live && node->graph == graph && node->set != 0 && k < store_dbl.set[node->set - 1].n;
             k++)
            counts = counts || store_dbl.set[node->set - 1].ids[k] == subject[0];
        *value += counts;
    }
    return CN_OK;
}

cn_status store_stat_estimate(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value)
{
    return store_stat_read(txn, graph, stat, subject, value);
}

static struct sd_catalog *catalog_slot(uint8_t kind, uint64_t id)
{
    for (uint32_t i = 0; i < store_dbl.n_catalogs; i++)
        if (store_dbl.catalog[i].kind == kind && store_dbl.catalog[i].id == id) return &store_dbl.catalog[i];
    return nullptr;
}

/* The double keeps the catalog descriptors (KS_CATALOG keys of kind and id) as their value encodings. */
cn_status store_put(struct txn *, struct store_wstate *wstate, struct sch_wait_desc *, cn_slice key,
                    const val_ref *value)
{
    scratch_overwrite();
    if (key.len != 11 || key.ptr[0] != FMT_KS_CATALOG >> 8 || key.ptr[1] != (FMT_KS_CATALOG & 0xFF) ||
        value->tag == FMT_TAG_LOB_REF)
        return CN_ERR_INTERNAL;
    uint64_t id = 0;
    for (uint32_t i = 0; i < 8; i++) id = id << 8 | key.ptr[3 + i];
    struct sd_sink enc = {{sd_sink_write}, {0}, 0};
    CN_TRY(val_encode(value, &enc.base));
    if (waits(wstate)) return CN_WAIT;
    struct sd_catalog *entry = catalog_slot(key.ptr[2], id);
    if (entry == nullptr) {
        if (store_dbl.n_catalogs == SD_CATALOGS) return CN_ERR_INTERNAL;
        entry = &store_dbl.catalog[store_dbl.n_catalogs++];
        *entry = (struct sd_catalog){.kind = key.ptr[2], .id = id};
    }
    entry->len = enc.len;
    memcpy(entry->val, enc.buf, enc.len);
    return CN_OK;
}

cn_status store_catalog_read(struct txn *, uint8_t kind, uint64_t id, uint8_t *val, uint32_t cap, uint32_t *len,
                             bool *is_lob)
{
    scratch_overwrite();
    const struct sd_catalog *entry = catalog_slot(kind, id);
    if (entry == nullptr) return CN_ERR_ENTITY_NOT_FOUND;
    if (cap < entry->len) return CN_ERR_ARGUMENT;
    memcpy(val, entry->val, entry->len);
    *len = entry->len;
    *is_lob = false;
    return CN_OK;
}

cn_status store_term_get(struct txn *, uint64_t, uint64_t id, struct val_sink *out)
{
    scratch_overwrite();
    if (id == 0 || id > store_dbl.n_terms) return CN_ERR_ENTITY_NOT_FOUND;
    const struct sd_term *term = &store_dbl.term[id - 1];
    val_ref value = {.tag = term->tag};
    if (term->tag == FMT_TAG_BLANK_NODE)
        memcpy(value.u.raw, term->text, sizeof(uint64_t));
    else
        value.u.s = (cn_slice){(const uint8_t *)term->text, term->len};
    return val_encode(&value, out);
}

cn_status store_term_value(struct txn *txn, uint64_t graph, uint64_t id, uint8_t *buf, val_ref *out)
{
    struct sd_sink enc = {{sd_sink_write}, {0}, 0};
    CN_TRY(store_term_get(txn, graph, id, &enc.base));
    memcpy(buf, enc.buf, enc.len);
    base_cursor cur = {buf, buf + enc.len};
    return val_decode(&cur, out) ? CN_OK : CN_ERR_CORRUPT_PAGE;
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
    scratch_overwrite();
    return CN_ERR_INTERNAL;
}
cn_status store_key_entry(struct txn *, uint64_t, const uint64_t *, uint32_t, const struct store_owner *, uint8_t *,
                          uint32_t *, bool *, bool *)
{
    scratch_overwrite();
    return CN_ERR_INTERNAL;
}
cn_status store_key_same(struct txn *, const uint64_t *, uint32_t, const struct store_owner *,
                         const struct store_owner *, bool *)
{
    scratch_overwrite();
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
cn_status store_del(struct txn *, struct store_wstate *, struct sch_wait_desc *, cn_slice)
{
    scratch_overwrite();
    return CN_ERR_INTERNAL;
}
cn_status txn_build_settle(struct txn *, uint64_t *, struct sch_wait_desc *)
{
    return CN_ERR_INTERNAL;
}

/* The element whose @id encodes as id does. */
cn_status store_userid_find(struct txn *, uint64_t graph, uint8_t kind, const val_ref *id, bool *found,
                            struct store_owner *out)
{
    static struct sd_sink want, have;
    want = (struct sd_sink){{sd_sink_write}, {0}, 0};
    CN_TRY(val_encode(id, &want.base));
    *found = false;
    for (uint32_t i = 0; i < store_dbl.n_props && !*found; i++) {
        const struct sd_prop *row = &store_dbl.prop[i];
        if (!row->live || row->key != FMT_PROP_USERID || row->owner.kind != kind || row->owner.graph != graph) continue;
        have = (struct sd_sink){{sd_sink_write}, {0}, 0};
        CN_TRY(val_encode(&row->v, &have.base));
        *found = have.len == want.len && memcmp(have.buf, want.buf, want.len) == 0;
        if (*found) *out = row->owner;
    }
    return CN_OK;
}
