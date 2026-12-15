#include <stdio.h>
#include <string.h>

#include "exec_internal.h"
#include "sort.h"

/* CREATE and DROP of indexes and constraints (07-mvcc.md, "Index and constraint builds"); full-text and vector
 * builds run through their kind's exec_index_kind. */

enum : uint32_t { KEY_CATALOG = 11, KEY_HEAD = 18, VALUE_BUF = FMT_INLINE_VALUE_MAX + 64 };
enum : uint8_t {
    ST_START,
    ST_NAME,
    ST_LABEL,
    ST_PROPS,
    ST_GRAPH,
    ST_SETTLE,
    ST_KEY_INDEX,
    ST_SEARCH,
    ST_SCAN,
    ST_SORTED,
    ST_BUILD,
    ST_END,
    ST_STAT,
    ST_PUT,
    ST_ABORT,
    ST_DONE
};

struct exec_schema {
    struct store_wstate ws;
    struct store_iter iter;
    struct store_update values[STORE_ROWS_MAX];
    struct sorter sorter;
    struct store_tree_build build;
    struct store_tree_ref ref;
    uint64_t graph, catalog_id, id, label, key_index, mark, n_cut;
    uint64_t props[CAT_PROPS_MAX];
    cn_status failed; /* the error an abort step returns once the build's pages are given back */
    uint32_t n_props, prev_len, row_len, entry_len;
    uint8_t step, cat, kind, element;
    bool unique, sorting, building;
    uint8_t prev[FMT_KEY_MAX], row[FMT_KEY_MAX], entry[FMT_KEY_MAX];
    uint8_t value[VALUE_BUF];
    struct cat_entry desc;  /* a full-text or vector index's descriptor while it builds */
    struct cat_index index; /* its spec borrows desc */
    uint32_t spec_len;
    bool searching;
    uint8_t spec[sizeof (struct cat_entry){0}.body];
    alignas(8) uint8_t search[EXEC_INDEX_BUILD_BYTES];
};
static_assert(sizeof(struct exec_schema) <= MEM_SLAB_BYTES);

size_t exec_schema_bytes(void)
{
    return sizeof(struct exec_schema);
}

static const struct exec_index_kind *index_kinds[CAT_INDEX_VEC + 1];

void exec_index_kind_set(uint8_t index_kind, const struct exec_index_kind *kind)
{
    index_kinds[index_kind] = kind;
}

static bool search_kind(const struct exec_schema *st)
{
    return st->cat == CAT_FT_INDEX || st->cat == CAT_VEC_INDEX;
}

static void catalog_key(uint8_t key[KEY_CATALOG], uint8_t kind, uint64_t id)
{
    key[0] = FMT_KS_CATALOG >> 8;
    key[1] = FMT_KS_CATALOG & 0xFF;
    key[2] = kind;
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
}

static cn_status named_error(struct exec_ctx *ctx, cn_status code, uint32_t detail, const char *message,
                             const val_ref *name)
{
    base_error_set(ctx->run.error, code, detail, message);
    // The diagnostic carries a name held inline; one stored as a large value is named by the statement.
    if (name->tag == FMT_TAG_STRING)
        base_error_set_diag(ctx->run.error, CN_DIAG_OTHER, (cn_slice){name->u.s.ptr, name->u.s.len});
    return code;
}

static bool entry_exists(struct exec_ctx *ctx, uint8_t kind, uint64_t id, cn_status *status)
{
    struct cat_entry entry;
    *status = store_catalog_get(ctx->txn, kind, id, &entry);
    if (*status == CN_ERR_ENTITY_NOT_FOUND)
        *status = CN_OK;
    else if (*status == CN_OK)
        return true;
    return false;
}

/* The name's catalog id, and whether an object of a kind in kinds (a bit per CAT_ kind) holds it now; st->cat is
 * then that kind. */
static cn_status name_taken(struct exec_ctx *ctx, struct exec_schema *st, const val_ref *name, uint32_t kinds_in,
                            bool *taken)
{
    struct val_reader reader;
    struct base_src src;
    bool found = false;
    *taken = false;
    CN_TRY(val_src_open(&src, &reader, name, &ctx->run));
    CN_TRY(store_name_find(ctx->txn, FMT_NAME_SCHEMA, &src, &found, &st->id));
    static const uint8_t kinds[] = {CAT_INDEX, CAT_CONSTRAINT, CAT_FT_INDEX, CAT_VEC_INDEX};
    for (uint32_t i = 0; found && !*taken && i < sizeof kinds; i++) {
        if (!(kinds_in >> kinds[i] & 1)) continue;
        cn_status status = CN_OK;
        *taken = entry_exists(ctx, kinds[i], st->id, &status);
        CN_TRY(status);
        if (*taken) st->cat = kinds[i];
    }
    return CN_OK;
}

enum : uint32_t {
    KINDS_INDEX = 1u << CAT_INDEX | 1u << CAT_FT_INDEX | 1u << CAT_VEC_INDEX,
    KINDS_ALL = KINDS_INDEX | 1u << CAT_CONSTRAINT
};

static cn_status drop_step(struct exec_ctx *ctx, struct exec_schema *st, const val_ref *args, bool index)
{
    if (st->step == ST_START) {
        bool taken = false;
        CN_TRY(name_taken(ctx, st, &args[0], index ? KINDS_INDEX : 1u << CAT_CONSTRAINT, &taken));
        if (!taken)
            return args[1].tag == FMT_TAG_TRUE
                       ? CN_OK
                       : named_error(ctx, CN_ERR_ENTITY_NOT_FOUND, 0,
                                     index ? "no index of this name" : "no constraint of this name", &args[0]);
        st->step = ST_PUT;
    }
    uint8_t key[KEY_CATALOG];
    catalog_key(key, st->cat, st->id);
    // shortcut: the dropped object's KS_KEY or KS_FT_* trees stay until a purge of unreferenced indexes exists.
    return store_del(ctx->txn, &st->ws, ctx->wait, (cn_slice){key, sizeof key});
}

/* A new version of the graph's catalog entry, same body: every writer of the graph checks that entry, so one that
 * overlaps the build conflicts and its retry sees the new object. */
static cn_status graph_touch(struct exec_ctx *ctx, struct exec_schema *st)
{
    uint32_t len = 0;
    bool is_lob = false;
    CN_TRY(store_catalog_read(ctx->txn, CAT_GRAPH, st->catalog_id, st->value, sizeof st->value, &len, &is_lob));
    val_ref body = {.tag = FMT_TAG_LOB_REF};
    if (is_lob) {
        CN_TRY(store_row_lob(ctx->txn, (cn_slice){st->value, len}, (lob_loc *)(void *)body.u.raw));
    } else {
        base_cursor cur = {st->value, st->value + len};
        if (!val_decode(&cur, &body) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    }
    uint8_t key[KEY_CATALOG];
    catalog_key(key, CAT_GRAPH, st->catalog_id);
    return store_put(ctx->txn, &st->ws, ctx->wait, (cn_slice){key, sizeof key}, &body);
}

static struct store_owner owner_at(const struct exec_schema *st, const uint8_t *tail)
{
    struct store_owner owner = {.kind = st->element == CAT_ELEM_REL ? FMT_TAG_RELATIONSHIP : FMT_TAG_NODE,
                                .graph = st->graph};
    uint64_t cols[4] = {0};
    for (uint32_t c = 0; c < (st->element == CAT_ELEM_REL ? 4u : 1u); c++)
        for (uint32_t i = 0; i < 8; i++) cols[c] = cols[c] << 8 | tail[8 * c + i];
    owner.node = cols[0];
    owner.type = cols[1];
    owner.dst = cols[2];
    owner.rel_id = cols[3];
    return owner;
}

static uint32_t owner_bytes(const struct exec_schema *st)
{
    return st->element == CAT_ELEM_REL ? 32 : 8;
}

static void owner_text(const struct store_owner *owner, char *out, size_t cap)
{
    if (owner->kind == FMT_TAG_RELATIONSHIP)
        snprintf(out, cap, "relationship %llu", (unsigned long long)owner->rel_id);
    else
        snprintf(out, cap, "node %llu", (unsigned long long)owner->node);
}

/* One element of the scan: its entry, when it holds every property, goes to the sorter. */
static cn_status scan_owner(struct exec_ctx *ctx, struct exec_schema *st, const struct store_owner *owner,
                            const val_ref *numeric)
{
    bool present = false, cut = false;
    if (st->cat == CAT_CONSTRAINT && st->kind == CAT_CONSTRAINT_NOT_NULL) {
        bool lob = false;
        uint32_t len = 0;
        uint8_t bytes[VALUE_BUF];
        CN_TRY(store_element_prop(ctx->txn, owner, st->props[0], bytes, &len, &lob, &present));
        return present && (lob || (len && bytes[0] != FMT_TAG_NULL)) ? CN_OK : CN_ERR_CONSTRAINT;
    }
    if (numeric) {
        uint32_t high_len;
        CN_TRY(store_index_range(ctx->txn, st->graph, st->key_index, numeric, 1, st->entry, &st->entry_len,
                                 st->row, &high_len));
        base_wcursor tail = {st->entry + st->entry_len, st->entry + sizeof st->entry};
        if (!base_wr_u64be(&tail, owner->node)) return CN_ERR_INTERNAL;
        st->entry_len += 8;
        present = true;
    } else {
        CN_TRY(store_key_entry(ctx->txn, st->key_index, st->props, st->n_props, owner, st->entry, &st->entry_len,
                               &present, &cut));
    }
    if (!present)
        return st->cat == CAT_CONSTRAINT && st->kind == CAT_CONSTRAINT_NODE_KEY ? CN_ERR_CONSTRAINT : CN_OK;
    st->n_cut += cut;
    for (;;) {
        bool stored = false;
        CN_TRY(sort_add(&st->sorter, st->entry + KEY_HEAD, st->entry_len - KEY_HEAD, 0, nullptr, 0, &stored));
        if (stored) return CN_OK;
        for (bool done = false; !done;) CN_TRY(sort_spill_step(&st->sorter, &done));
    }
}

/* Every element of the label (nodes) or type (relationships): KS_LABEL's range of the label, or KS_OUT filtered. */
static cn_status scan(struct exec_ctx *ctx, struct exec_schema *st)
{
    const struct sort_spec spec = {
        .slabs = SORT_SLABS_LONG_MIN, .prefix_len = SORT_PREFIX_MAX, .long_keys = true, .limit = UINT64_MAX};
    CN_TRY(sort_open(&st->sorter, &ctx->run, &spec));
    st->sorting = true;
    const bool rels = st->element == CAT_ELEM_REL;
    uint8_t low[EXEC_KEY_HEAD + 8], high[EXEC_KEY_HEAD + 8];
    const uint32_t n_low = exec_key_make(low, rels ? FMT_KS_OUT : FMT_KS_LABEL, st->graph, &st->label, rels ? 0 : 1);
    const uint32_t n_high = exec_key_after_prefix(low, n_low, high);
    CN_TRY(store_iter_open(&st->iter, ctx->txn, &ctx->run, rels ? FMT_KS_OUT : FMT_KS_LABEL, st->graph, 0,
                           (cn_slice){low, n_low}, (cn_slice){high, n_high}, nullptr));
    const struct store_rows *rows = nullptr;
    cn_status status = store_iter_next_rows(&st->iter, &rows);
    for (; status == CN_OK; status = status == CN_OK ? store_iter_next_rows(&st->iter, &rows) : status) {
        bool numeric = !rels && st->n_props == 1 && !(st->cat == CAT_CONSTRAINT && st->kind == CAT_CONSTRAINT_NOT_NULL);
        if (numeric) {
            for (uint32_t i = 0; i < rows->n; i++) st->values[i].node = exec_key_col(rows->row[i].key.ptr, 1);
            status = store_update_existing(ctx->txn, st->graph, st->props[0], st->values, rows->n, true);
            if (status == CN_EOF) {
                numeric = false;
                status = CN_OK;
            }
        }
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            const uint8_t *key = rows->row[i].key.ptr;
            struct store_owner owner = {.kind = rels ? FMT_TAG_RELATIONSHIP : FMT_TAG_NODE, .graph = st->graph};
            if (!rels) {
                owner.node = exec_key_col(key, 1);
            } else {
                if (exec_key_col(key, 1) != st->label) continue;
                owner.node = exec_key_col(key, 0);
                owner.type = st->label;
                owner.dst = exec_key_col(key, 2);
                owner.rel_id = exec_key_col(key, 3);
            }
            status = scan_owner(ctx, st, &owner, numeric ? &st->values[i].value : nullptr);
        }
    }
    store_iter_close(&st->iter);
    return status == CN_EOF ? CN_OK : status;
}

/* Adjacent sorted entries with one value component hold equal tuples unless a cut hides a difference. */
static cn_status unique_check(struct exec_ctx *ctx, struct exec_schema *st, const val_ref *name)
{
    const uint32_t tail = owner_bytes(st);
    if (!st->unique || st->prev_len == 0 || st->prev_len != st->row_len ||
        memcmp(st->prev, st->row, st->row_len - tail) != 0)
        return CN_OK;
    const struct store_owner first = owner_at(st, st->prev + st->prev_len - tail);
    const struct store_owner second = owner_at(st, st->row + st->row_len - tail);
    bool same = false;
    CN_TRY(store_key_same(ctx->txn, st->props, st->n_props, &first, &second, &same));
    if (!same) return CN_OK;
    char text[200], one[64], two[64];
    owner_text(&first, one, sizeof one);
    owner_text(&second, two, sizeof two);
    snprintf(text, sizeof text, "constraint build: %s and %s hold the same value", one, two);
    return named_error(ctx, CN_ERR_CONSTRAINT, EXEC_DETAIL_UNIQUE, text, name);
}

/* The sorted entries into the KS_KEY tree; a CN_WAIT keeps the row for the next call. */
static cn_status build(struct exec_ctx *ctx, struct exec_schema *st, const val_ref *name)
{
    static const uint8_t null_value = FMT_TAG_NULL;
    if (!st->building) {
        CN_TRY(store_tree_build_open(ctx->txn, FMT_KS_KEY, st->graph, st->key_index, &st->build));
        st->building = true;
    }
    for (;;) {
        if (st->row_len == 0) {
            cn_slice key, payload;
            cn_status status = sort_next(&st->sorter, &key, &payload);
            if (status == CN_EOF) return CN_OK;
            CN_TRY(status);
            if (key.len + KEY_HEAD > sizeof st->row) return CN_ERR_INTERNAL;
            memcpy(st->row, st->entry, KEY_HEAD);
            memcpy(st->row + KEY_HEAD, key.ptr, key.len);
            st->row_len = (uint32_t)key.len + KEY_HEAD;
            CN_TRY(unique_check(ctx, st, name));
        }
        CN_TRY(store_tree_build_add(&st->build, ctx->wait, (cn_slice){st->row, st->row_len}, (cn_slice){&null_value, 1},
                                    false));
        memcpy(st->prev, st->row, st->row_len);
        st->prev_len = st->row_len;
        st->row_len = 0;
    }
}

/* The KS_CATALOG value: the state byte, then the descriptor's body. */
static cn_status descriptor_value(const struct exec_schema *st, uint8_t body[1 + sizeof st->desc.body], uint32_t *len)
{
    base_wcursor out = {body, body + 1 + sizeof st->desc.body};
    bool ok = base_wr_u8(&out, 0) && base_wr_u64le(&out, st->graph) && base_wr_u64le(&out, st->label) &&
              base_wr_u64le(&out, st->key_index) && base_wr_u8(&out, st->kind) && base_wr_u8(&out, st->element) &&
              base_wr_u8(&out, st->unique ? 1 : 0) && base_wr_u8(&out, (uint8_t)st->n_props);
    for (uint32_t i = 0; ok && i < st->n_props; i++) ok = base_wr_u64le(&out, st->props[i]);
    if (!ok || !base_wr_u16le(&out, (uint16_t)st->spec_len) || !base_wr_bytes(&out, st->spec, st->spec_len))
        return CN_ERR_INTERNAL;
    *len = (uint32_t)(out.p - body);
    return CN_OK;
}

static cn_status descriptor_put(struct exec_ctx *ctx, struct exec_schema *st)
{
    uint8_t body[1 + sizeof st->desc.body];
    uint32_t len = 0;
    CN_TRY(descriptor_value(st, body, &len));
    uint8_t key[KEY_CATALOG];
    catalog_key(key, st->cat, st->id);
    const val_ref value = {.tag = FMT_TAG_BYTES, .u.s = {body, len}};
    return store_put(ctx->txn, &st->ws, ctx->wait, (cn_slice){key, sizeof key}, &value);
}

static void search_close(struct exec_schema *st)
{
    if (st->searching) index_kinds[st->kind]->build_close(st->search);
    st->searching = false;
}

/* A full-text or vector index's build over the existing elements, from the descriptor it will commit. */
static cn_status search_build(struct exec_ctx *ctx, struct exec_schema *st)
{
    const struct exec_index_kind *kind = index_kinds[st->kind];
    if (!st->searching) {
        uint8_t body[1 + sizeof st->desc.body];
        uint32_t len = 0;
        CN_TRY(descriptor_value(st, body, &len));
        st->desc = (struct cat_entry){.id = st->id, .kind = st->cat, .len = (uint16_t)(len - 1)};
        memcpy(st->desc.body, body + 1, len - 1);
        CN_TRY(store_cat_index_decode(&st->desc, &st->index));
        CN_TRY(kind->build_open(st->search, ctx, &st->index));
        st->searching = true;
    }
    for (bool done = false; !done;) {
        const cn_status status = kind->build_step(st->search, ctx->wait, &done);
        if (status == CN_WAIT) return status;
        if (status != CN_OK) {
            search_close(st);
            return status;
        }
    }
    search_close(st);
    return CN_OK;
}

/* A full-text or vector index's spec bytes from its OPTIONS, within the descriptor's room. */
static cn_status search_spec(struct exec_ctx *ctx, struct exec_schema *st, const val_ref *options)
{
    const uint32_t head = 8 * 3 + 4 + 8 * st->n_props + 2;
    return index_kinds[st->kind]->spec(ctx, options, st->spec, (uint32_t)sizeof st->spec - head, &st->spec_len);
}

static void stat_key(uint8_t *key, uint64_t graph, uint64_t index)
{
    uint32_t n = 0;
    key[n++] = FMT_KS_STATDELTA >> 8;
    key[n++] = FMT_KS_STATDELTA & 0xFF;
    for (uint32_t i = 0; i < 8; i++) key[n++] = (uint8_t)(graph >> (56 - 8 * i));
    key[n++] = STAT_INDEX_KEYS;
    for (uint32_t i = 0; i < 8; i++) key[n++] = (uint8_t)(index >> (56 - 8 * i));
    memset(key + n, 0, 16);
}

/* args: [name, label, kind, element, if_not_exists, prop...], then the options for a full-text or vector index. */
static cn_status create_step(struct exec_ctx *ctx, struct exec_schema *st, const val_ref *args, uint32_t n_args)
{
    for (;;) {
        cn_status status = CN_OK;
        switch (st->step) {
        case ST_START: {
            if (!ctx->autocommit)
                return base_error_set(ctx->run.error, CN_ERR_SEMANTIC, 0,
                                      "an index or constraint is created only by an autocommit statement");
            bool taken = false;
            const uint8_t cat = st->cat;
            CN_TRY(store_graph_default(ctx->txn, &st->graph, &st->catalog_id));
            CN_TRY(name_taken(ctx, st, &args[0], KINDS_ALL, &taken));
            if (taken)
                return args[4].tag == FMT_TAG_TRUE
                           ? CN_OK
                           : named_error(ctx, CN_ERR_SEMANTIC, 0, "an index or constraint of this name exists",
                                         &args[0]);
            st->cat = cat;
            st->kind = (uint8_t)args[2].u.i;
            if (st->cat == CAT_INDEX && (st->kind == CAT_INDEX_FTS || st->kind == CAT_INDEX_VEC)) {
                if (index_kinds[st->kind] == nullptr || n_args < 7) return CN_ERR_INTERNAL;
                st->cat = st->kind == CAT_INDEX_FTS ? CAT_FT_INDEX : CAT_VEC_INDEX;
                n_args--;
                if (st->kind == CAT_INDEX_VEC && n_args != 6) return CN_ERR_INTERNAL;
            }
            st->element = (uint8_t)args[3].u.i;
            st->n_props = n_args - 5;
            if (st->n_props > CAT_PROPS_MAX) return CN_ERR_INTERNAL;
            const bool index = st->cat != CAT_CONSTRAINT;
            st->unique = !index && st->kind != CAT_CONSTRAINT_NOT_NULL;
            if (search_kind(st)) status = search_spec(ctx, st, &args[n_args]);
            break;
        }
        case ST_NAME:
            status =
                store_intern_n(ctx->txn, &st->ws, ctx->wait, FMT_KS_NAMES, FMT_NAME_SCHEMA, 0, 0, &args[0], 1, &st->id);
            break;
        case ST_LABEL:
            status = store_intern_n(ctx->txn, &st->ws, ctx->wait, FMT_KS_NAMES,
                                    st->element == CAT_ELEM_REL ? FMT_NAME_RTYPE : FMT_NAME_LABEL, 0, 0, &args[1], 1,
                                    &st->label);
            break;
        case ST_PROPS:
            status = store_intern_n(ctx->txn, &st->ws, ctx->wait, FMT_KS_NAMES, FMT_NAME_PROPERTY, 0, 0, &args[5],
                                    st->n_props, st->props);
            break;
        case ST_GRAPH: status = graph_touch(ctx, st); break;
        case ST_SETTLE: status = txn_build_settle(ctx->txn, &st->mark, ctx->wait); break;
        case ST_KEY_INDEX:
            if (st->cat == CAT_CONSTRAINT && st->kind == CAT_CONSTRAINT_NOT_NULL) break;
            // Full-text and approximate vector indexes key their trees by this id, new for each creation.
            status = txn_seq_take(ctx->txn, FMT_SEQ_CATALOG, 0, 1, ctx->wait, &st->key_index);
            break;
        case ST_SEARCH:
            if (!search_kind(st)) break;
            status = search_build(ctx, st);
            if (status == CN_OK) {
                st->step = ST_PUT;
                continue;
            }
            break;
        case ST_SCAN:
            status = scan(ctx, st);
            if (status == CN_ERR_CONSTRAINT)
                return named_error(ctx, status, 0, "an element lacks a required property", &args[0]);
            if (status == CN_OK && st->cat == CAT_CONSTRAINT && st->kind == CAT_CONSTRAINT_NOT_NULL) {
                st->step = ST_PUT;
                continue;
            }
            break;
        case ST_SORTED:
            for (bool ready = false; status == CN_OK && !ready;) status = sort_finish_step(&st->sorter, &ready);
            break;
        case ST_BUILD: status = build(ctx, st, &args[0]); break;
        case ST_END:
            // No rows: no tree to publish; the first write makes the keyspace's entries.
            if (st->prev_len == 0) {
                status = store_tree_build_abort(&st->build, ctx->wait);
                if (status == CN_OK) st->building = false;
                break;
            }
            status = store_tree_build_end(&st->build, ctx->wait, &st->ref);
            if (status == CN_OK) {
                st->building = false;
                status = store_tree_publish(ctx->txn, &st->ref, 1);
            }
            break;
        case ST_STAT:
            if (st->n_cut != 0) {
                uint8_t key[2 + 8 + 1 + 24];
                stat_key(key, st->graph, st->key_index);
                status = store_add(ctx->txn, &st->ws, ctx->wait, (cn_slice){key, sizeof key}, (int64_t)st->n_cut);
            }
            break;
        case ST_PUT: status = descriptor_put(ctx, st); break;
        case ST_ABORT:
            CN_TRY(store_tree_build_abort(&st->build, ctx->wait));
            st->building = false;
            return st->failed;
        default: return CN_OK;
        }
        if (status == CN_WAIT) return status;
        if (status != CN_OK) {
            if (!st->building) return status;
            st->failed = status;
            st->step = ST_ABORT;
            continue;
        }
        memset(&st->ws, 0, sizeof st->ws);
        st->step++;
    }
}

cn_status exec_schema_step(struct exec_ctx *ctx, struct exec_schema *st, uint16_t op, const val_ref *args,
                           uint32_t n_args)
{
    if (op == PLAN_CATALOG_DROP_INDEX || op == PLAN_CATALOG_DROP_CONSTRAINT)
        return drop_step(ctx, st, args, op == PLAN_CATALOG_DROP_INDEX);
    if (st->cat == 0) st->cat = op == PLAN_CATALOG_CREATE_INDEX ? CAT_INDEX : CAT_CONSTRAINT;
    return create_step(ctx, st, args, n_args);
}

void exec_schema_reset(struct exec_schema *st)
{
    // A cancelled build that meets a pending freeze leaves its staged pages to the reclaim after the next open.
    struct sch_wait_desc wait = {0};
    if (st->building) (void)store_tree_build_abort(&st->build, &wait);
    if (st->sorting) sort_close(&st->sorter);
    search_close(st);
    store_iter_close(&st->iter);
    memset(st, 0, sizeof *st);
}
