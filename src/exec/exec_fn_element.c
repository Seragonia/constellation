#include "exec_internal.h"

enum : uint32_t {
    CY = 1u << 1 | 1u << 2, /* openCypher and GQL */
    T_NULL = 1u << FMT_TAG_NULL,
    T_STR = 1u << FMT_TAG_STRING,
    T_LIST = 1u << FMT_TAG_LIST,
    T_MAP = 1u << FMT_TAG_MAP,
    T_NODE = 1u << FMT_TAG_NODE,
    T_REL = 1u << FMT_TAG_RELATIONSHIP,
    NODE_BYTES = 16,
    REL_BYTES = 40,
};
enum : uint8_t { NN = FUNC_NULL_IN_NULL_OUT };

static struct store_owner owner_of(const val_ref *element)
{
    const uint8_t *raw = element->u.raw;
    struct store_owner owner = {.kind = element->tag, .graph = exec_u64_at(raw, 0), .node = exec_u64_at(raw, 1)};
    if (element->tag == FMT_TAG_RELATIONSHIP) {
        owner.type = exec_u64_at(raw, 2);
        owner.dst = exec_u64_at(raw, 3);
        owner.rel_id = exec_u64_at(raw, 4);
    }
    return owner;
}

static cn_status element_gone(struct exec_ctx *ctx, cn_status status)
{
    return status == CN_ERR_ENTITY_NOT_FOUND
               ? exec_error(ctx, CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY, nullptr, 0)
               : status;
}

/* The last short name a worker read in a statement: a label or key repeats from row to row, and a name id keeps its
 * name for the statement, so a repeat skips the store's lookup. */
enum : uint32_t { NAME_KEPT_MAX = 64 };
static _Thread_local struct {
    const struct exec_ctx *ctx;
    uint64_t closed, id;
    uint32_t len; /* UINT32_MAX: nothing kept */
    uint8_t kind;
    uint8_t bytes[NAME_KEPT_MAX];
} kept_name = {.len = UINT32_MAX};

struct name_sink {
    struct val_sink base;
    struct fn_out *text;
    uint32_t len;
};

static cn_status name_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct name_sink *name = (struct name_sink *)(void *)sink;
    bool fits = name->len != UINT32_MAX && n <= NAME_KEPT_MAX - name->len;
    if (fits) memcpy(kept_name.bytes + name->len, bytes, n);
    name->len = fits ? name->len + n : UINT32_MAX;
    return fn_out_add(name->text, bytes, n);
}

cn_status fn_element_name(struct exec_ctx *ctx, uint8_t kind, uint64_t id, val_ref *out)
{
    struct fn_out text;
    fn_out_init(&text, ctx, FMT_TAG_STRING);
    if (kept_name.ctx == ctx && kept_name.closed == ctx->closed && kept_name.kind == kind && kept_name.id == id &&
        kept_name.len != UINT32_MAX) {
        cn_status status = fn_out_add(&text, kept_name.bytes, kept_name.len);
        if (status == CN_OK) return fn_out_end(&text, out);
        fn_out_close(&text);
        return status;
    }
    struct name_sink sink = {{name_write}, &text, 0};
    kept_name.len = UINT32_MAX; // the read below overwrites the kept bytes
    cn_status status = store_name_get(ctx->txn, kind, id, &sink.base);
    if (status == CN_OK) {
        kept_name.ctx = ctx;
        kept_name.closed = ctx->closed;
        kept_name.kind = kind;
        kept_name.id = id;
        kept_name.len = sink.len;
        return fn_out_end(&text, out);
    }
    fn_out_close(&text);
    return status;
}

cn_status fn_element_labels(struct exec_ctx *ctx, const val_ref *element, cn_status (*label)(void *arg, uint64_t label),
                            void *arg)
{
    if (element->tag != FMT_TAG_NODE) return fn_type_error(ctx);
    const struct store_owner owner = owner_of(element);
    return element_gone(ctx, store_element_labels(ctx->txn, &owner, label, arg));
}

struct label_list {
    struct exec_ctx *ctx;
    struct fn_out *list;
};

static cn_status label_add(void *arg, uint64_t label)
{
    struct label_list *labels = arg;
    val_ref name;
    CN_TRY(fn_element_name(labels->ctx, FMT_NAME_LABEL, label, &name));
    return fn_out_item(labels->list, &name);
}

static cn_status fn_labels(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag != FMT_TAG_NODE) return fn_type_error(ctx);
    struct fn_out list;
    struct label_list walk = {ctx, &list};
    fn_out_init(&list, ctx, FMT_TAG_LIST);
    cn_status status = fn_element_labels(ctx, &args[0], label_add, &walk);
    if (status == CN_OK) return fn_out_end(&list, out);
    fn_out_close(&list);
    return status;
}

static cn_status fn_type(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    return fn_element_name(ctx, FMT_NAME_RTYPE, exec_u64_at(args[0].u.raw, 2), out);
}

static cn_status prop_value(struct exec_ctx *ctx, cn_slice enc, bool is_lob, val_ref *out)
{
    if (is_lob) {
        lob_loc loc;
        CN_TRY(store_row_lob(ctx->txn, enc, &loc));
        *out = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(out->u.raw, &loc, sizeof loc);
        return CN_OK;
    }
    base_cursor cur = {enc.ptr, enc.ptr + enc.len};
    if (!val_decode(&cur, out) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    if (exec_tag_body(out->tag) != EXEC_BODY_BYTES || out->u.s.len == 0) return CN_OK;
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, (uint32_t)out->u.s.len, &bytes));
    memcpy(bytes, out->u.s.ptr, out->u.s.len);
    out->u.s.ptr = bytes;
    return CN_OK;
}

static void put_u64(uint8_t *dst, uint64_t value)
{
    for (uint32_t byte = 0; byte < 8; byte++) dst[byte] = (uint8_t)(value >> (8 * byte));
}

static cn_status prop_item(struct exec_ctx *ctx, const val_ref *element, uint64_t key, uint64_t ordinal, val_ref *out)
{
    const uint32_t owner = element->tag == FMT_TAG_PROPERTY ? 33 : element->tag == FMT_TAG_RELATIONSHIP ? REL_BYTES : NODE_BYTES;
    uint8_t *body = nullptr;
    CN_TRY(exec_func_bytes(ctx, 1 + owner + 2 * sizeof(uint64_t), &body));
    body[0] = element->tag;
    memcpy(body + 1, element->tag == FMT_TAG_PROPERTY ? element->u.s.ptr : element->u.raw, owner);
    put_u64(body + 1 + owner, key);
    put_u64(body + 9 + owner, ordinal);
    *out = (val_ref){.tag = FMT_TAG_PROPERTY, .u.s = {body, 1 + owner + 2 * sizeof(uint64_t)}};
    return CN_OK;
}

struct prop_walk {
    struct exec_ctx *ctx;
    const val_ref *element;
    uint32_t n, at;
    val_ref *pairs;
    uint8_t mode;
    uint64_t ordinal;
};

/* The user-supplied id (@id, 06-model.md) is the element's id, read through Gremlin's id(), not one of its entries. */
static cn_status prop_count(void *arg, uint64_t prop, cn_slice, bool)
{
    uint64_t *count = arg;
    if (prop != FMT_PROP_USERID) (*count)++;
    return CN_OK;
}

static cn_status prop_fill(void *arg, uint64_t prop, cn_slice enc, bool is_lob)
{
    struct prop_walk *walk = arg;
    if (prop == FMT_PROP_USERID) return CN_OK;
    if (walk->at == walk->n) return CN_ERR_CORRUPT_PAGE;
    val_ref *pair = walk->pairs + 2 * walk->at;
    CN_TRY(fn_element_name(walk->ctx, FMT_NAME_PROPERTY, prop, &pair[0]));
    pair[1] = (val_ref){.tag = FMT_TAG_NULL};
    if (walk->mode == FN_ENTRY_VALUE) CN_TRY(prop_value(walk->ctx, enc, is_lob, &pair[1]));
    if (walk->mode == FN_ENTRY_ITEM) CN_TRY(prop_item(walk->ctx, walk->element, prop, walk->ordinal, &pair[1]));
    walk->at++;
    return CN_OK;
}

static cn_status sort_pairs(struct exec_ctx *ctx, val_ref *pairs, uint32_t n)
{
    int8_t ord = 0;
    uint8_t rel = 0;
    for (uint32_t i = 1; i < n; i++)
        for (uint32_t at = i; at > 0; at--) {
            CN_TRY(val_compare(&pairs[2 * (at - 1)], &pairs[2 * at], VAL_CMP_CYPHER, ctx->vals, &ord, &rel));
            if (ord <= 0) break;
            const val_ref swap[2] = {pairs[2 * at], pairs[2 * at + 1]};
            pairs[2 * at] = pairs[2 * (at - 1)];
            pairs[2 * at + 1] = pairs[2 * (at - 1) + 1];
            pairs[2 * (at - 1)] = swap[0];
            pairs[2 * (at - 1) + 1] = swap[1];
        }
    return CN_OK;
}

static cn_status extras(struct exec_ctx *ctx, const val_ref *element, uint64_t *count, struct prop_walk *walk)
{
    const bool meta = element->tag == FMT_TAG_PROPERTY;
    val_ref vertex = *element;
    uint64_t prop = 0, ordinal = 0;
    if (meta) {
        const uint8_t *body = element->u.s.ptr;
        if (body[0] != FMT_TAG_NODE) return CN_OK;
        vertex.tag = FMT_TAG_NODE;
        memcpy(vertex.u.raw, body + 1, NODE_BYTES);
        prop = exec_u64_at(body + 17, 0);
        ordinal = exec_u64_at(body + 17, 1);
    }
    if (vertex.tag != FMT_TAG_NODE) return CN_OK;
    const struct store_owner owner = owner_of(&vertex);
    struct store_pmeta row = {.prop = prop, .ordinal = ordinal};
    cn_status status;
    while ((status = store_pmeta_next(ctx->txn, &owner, &row)) == CN_OK) {
        if (meta && (row.prop != prop || row.ordinal != ordinal)) break;
        if (meta != (row.meta != 0)) continue;
        uint64_t key = meta ? row.meta : row.prop;
        if (walk == nullptr) {
            CN_TRY(prop_count(count, key, (cn_slice){0}, false));
        } else {
            walk->ordinal = meta ? 0 : row.ordinal;
            CN_TRY(prop_fill(walk, key, (cn_slice){row.bytes, row.len}, row.lob));
        }
    }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status entries(struct exec_ctx *ctx, const val_ref *element, uint8_t mode, uint32_t *n, val_ref **pairs,
                         bool multi)
{
    const struct store_owner owner = owner_of(element);
    uint64_t count = 0;
    cn_status status = CN_OK;
    if (element->tag != FMT_TAG_PROPERTY) status = store_element_props(ctx->txn, &owner, prop_count, &count);
    if (multi && status == CN_OK) status = extras(ctx, element, &count, nullptr);
    if (status != CN_OK) return element_gone(ctx, status);
    const uint64_t want = count * 2 * sizeof(val_ref) + alignof(val_ref);
    if (want > UINT32_MAX)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "too many properties for one element");
    uint8_t *raw = nullptr;
    CN_TRY(exec_func_bytes(ctx, (uint32_t)want, &raw));
    const size_t skip = (alignof(val_ref) - (uintptr_t)raw % alignof(val_ref)) % alignof(val_ref);
    struct prop_walk walk = {.ctx = ctx,
                             .element = element,
                             .n = (uint32_t)count,
                             .pairs = (val_ref *)(void *)(raw + skip),
                             .mode = mode};
    if (element->tag != FMT_TAG_PROPERTY) status = store_element_props(ctx->txn, &owner, prop_fill, &walk);
    if (multi && status == CN_OK) status = extras(ctx, element, nullptr, &walk);
    if (status == CN_OK && walk.at != walk.n) status = CN_ERR_CORRUPT_PAGE;
    if (status != CN_OK) return element_gone(ctx, status);
    CN_TRY(sort_pairs(ctx, walk.pairs, walk.n));
    *n = walk.n;
    *pairs = walk.pairs;
    return CN_OK;
}

cn_status fn_element_entries(struct exec_ctx *ctx, const val_ref *element, uint8_t mode, uint32_t *n, val_ref **pairs)
{
    return entries(ctx, element, mode, n, pairs, true);
}

cn_status fn_element_props(struct exec_ctx *ctx, const val_ref *element, bool values, val_ref *out)
{
    uint32_t n = 0;
    val_ref *pairs = nullptr;
    CN_TRY(entries(ctx, element, values ? FN_ENTRY_VALUE : FN_ENTRY_KEY, &n, &pairs, false));
    return exec_value_map(ctx, pairs, n, out);
}

cn_status fn_item_field(struct exec_ctx *ctx, const val_ref *item, uint64_t meta, val_ref *out)
{
    const uint8_t *body = item->u.s.ptr;
    if (body[0] == FMT_TAG_PROPERTY) {
        meta = exec_u64_at(body + 34, 0);
        body++;
    }
    const uint32_t owner = body[0] == FMT_TAG_RELATIONSHIP ? REL_BYTES : NODE_BYTES;
    val_ref element = {.tag = body[0]};
    memcpy(element.u.raw, body + 1, owner);
    const struct store_owner store = owner_of(&element);
    const uint64_t prop = exec_u64_at(body + 1 + owner, 0), ordinal = exec_u64_at(body + 1 + owner, 1);
    struct store_pmeta row = {.prop = prop, .ordinal = ordinal, .meta = meta};
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (ordinal || meta) {
        cn_status status = store_pmeta_next(ctx->txn, &store, &row);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (row.prop != prop || row.ordinal != ordinal || row.meta != meta) return CN_OK;
    } else {
        bool found = false;
        CN_TRY(element_gone(ctx, store_element_prop(ctx->txn, &store, prop, row.bytes, &row.len, &row.lob, &found)));
        if (!found) return CN_OK;
    }
    return prop_value(ctx, (cn_slice){row.bytes, row.len}, row.lob, out);
}

cn_status fn_item_value(struct exec_ctx *ctx, const val_ref *item, val_ref *out)
{
    return fn_item_field(ctx, item, 0, out);
}

static cn_status fn_properties(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_MAP) {
        *out = args[0];
        return CN_OK;
    }
    if (tag != FMT_TAG_NODE && tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    return fn_element_props(ctx, &args[0], true, out);
}

/* subject {.*, explicit...}: the subject's properties overlaid with the explicit entries, which win on a shared key. */
static cn_status fn_projection_all(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref props;
    CN_TRY(fn_properties(ctx, args, 1, &props));
    return exec_value_map_join(ctx, &props, &args[1], out);
}

#define ROW(fname, fn, arg0, result)                                                                                   \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn), /* NOLINT(performance-no-int-to-ptr): a function pointer by contract */    \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = CY,                                                                                                      \
     .arg_types = {(arg0)},                                                                                            \
     .result_types = (result) | T_NULL,                                                                                \
     .argc_min = 1,                                                                                                    \
     .argc_max = 1,                                                                                                    \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .side_effect = FUNC_FX_READS,                                                                                     \
     .flags = FUNC_DETERMINISTIC | NN}

static const struct func_entry rows[] = {
    ROW("labels", fn_labels, T_NODE, T_LIST),
    ROW("type", fn_type, T_REL, T_STR),
    ROW("properties", fn_properties, T_MAP | T_NODE | T_REL, T_MAP),
    {.name = "projection:all",
     .impl = (const void *)(uintptr_t)fn_projection_all, /* NOLINT(performance-no-int-to-ptr): a function pointer */
     .name_len = sizeof("projection:all") - 1,
     .langs = CY,
     .arg_types = {T_MAP | T_NODE | T_REL, T_MAP},
     .result_types = T_MAP | T_NULL,
     .argc_min = 2,
     .argc_max = 2,
     .kind = FUNC_SCALAR,
     .error_rule = FUNC_ERR_ON_ARGUMENT,
     .side_effect = FUNC_FX_READS,
     .flags = FUNC_DETERMINISTIC},
};

const struct func_entry *exec_fn_element_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
