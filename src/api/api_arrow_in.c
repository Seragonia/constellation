/* The stream of cn_bind_arrow_source (11-values-api.md, Arrow), read on the host thread inside the statement's call:
 * each array the stream gives goes out in the arrow_c byte form (io_arrow.h), a slab at a time through the handoff
 * slot. A row's cells are measured, and checked, before its first byte goes out, so a value the engine cannot hold
 * rejects the row whole; the worker never sees a pointer into the caller's memory. */
#include "api_stmt.h"
#include "io_arrow.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The Arrow types read, each a way to find and encode a value. */
enum ai_kind : uint8_t {
    AI_NULL,
    AI_BOOL,
    AI_INT,
    AI_HALF,
    AI_FLOAT,
    AI_DECIMAL,
    AI_DECIMAL_TEXT, /* utf8 with cn:type=decimal */
    AI_TEXT,         /* utf8 and binary, 32- or 64-bit offsets */
    AI_TEXT_VIEW,
    AI_FIXED_BYTES,
    AI_UUID,
    AI_DATE32,
    AI_DATE64,
    AI_DATE_DAYS, /* int64 with cn:type=date */
    AI_TIME,
    AI_TIMESTAMP,
    AI_DURATION,
    AI_MONTHS,
    AI_DAY_TIME,
    AI_MONTH_DAY_NANO,
    AI_LIST,
    AI_LIST_VIEW,
    AI_FIXED_LIST,
    AI_VECTOR,
    AI_MAP,
    AI_STRUCT,
    AI_S_TIME, /* the export's structs, by their cn:type */
    AI_S_LDT,
    AI_S_DT,
    AI_S_DURATION,
    AI_S_RDF,
    AI_UNION,
    AI_RUN_END,
    AI_DICT,
};

/* One node of the caller's schema. Children are consecutive nodes from first. */
struct ai_node {
    const struct ArrowSchema *schema;
    const int8_t *ids; /* AI_UNION: type id to child, -1 for none */
    int64_t scale;     /* AI_DECIMAL */
    int64_t per_second;
    uint32_t first, n_kids;
    uint32_t values; /* AI_DICT: the dictionary's node */
    uint32_t order;  /* AI_STRUCT: its fields in name order, from here in the orders */
    uint32_t width;  /* bytes of a fixed value or index, a fixed list's size; AI_TEXT: offset bytes */
    int32_t offset;  /* AI_TIMESTAMP: a fixed offset */
    uint16_t zone;   /* AI_TIMESTAMP: a zone id */
    uint8_t kind;
    uint8_t tag; /* a text's or list's tag */
    uint8_t elem;
    bool is_signed, zoned, dense;
};

/* Fixed-size elements in slabs, the slabs listed in one slab. */
struct ai_vec {
    mem_slab table;
    uint32_t elem, per_page, pages;
};

/* A value's place: a node, an array of it and a logical index in the array. */
struct ai_at {
    uint32_t node;
    const struct ArrowArray *arr;
    int64_t i;
};

/* The items of a list or the entries of a map: item k is at index start + k of the child (a map's entries struct,
 * whose keys and values are its two children). */
struct ai_items {
    uint32_t node;
    const struct ArrowArray *arr;
    int64_t start, count;
};

enum : uint8_t { F_BYTES, F_LIST, F_MAP, F_STRUCT, F_DECIMAL };

/* A value being written: a run of bytes, or a container's items. */
struct ai_frame {
    struct ai_at at;
    struct ai_items items;
    const uint8_t *bytes;
    uint64_t left;
    int64_t next;
    struct ai_vec order; /* a map's entries in key order; also measure's at this depth */
    struct val_dec_stream dec; /* a decimal text's encoding, written in pieces from src over text */
    struct base_src src;
    cn_slice text;
    uint8_t type;
    bool key; /* a map's or struct's key is next */
};

enum : uint8_t { PH_START, PH_HEADER, PH_ROWS, PH_CELLS, PH_FINISH, PH_DONE };
enum : uint32_t { AI_PEND = FMT_INLINE_VALUE_MAX + 64, AI_SCRATCH = FMT_INLINE_VALUE_MAX + 24 };

struct api_arrow_in {
    struct api_run *run;
    struct ArrowArrayStream *stream;
    struct ArrowSchema schema;
    struct ArrowArray array;
    struct ai_vec nodes, orders, unions, frames;
    uint32_t n_nodes, n_orders, n_unions, n_cols, top;
    uint32_t param, col, step;
    int64_t row;
    uint8_t phase;
    uint8_t *out;
    uint32_t cap, len;
    uint32_t pend_len, pend_pos;
    bool fatal;
    cn_status status;
    uint32_t err_col;
    char reason[IO_ARROW_REASON_MAX + 1];
    uint8_t pend[AI_PEND];
    uint8_t scratch[AI_SCRATCH];
    char digits[96];
};
static_assert(sizeof(struct api_arrow_in) <= MEM_SLAB_BYTES);

/* Memory */

static cn_status vec_at(struct api_arrow_in *ai, struct ai_vec *v, uint64_t index, void **out)
{
    mem_runtime *mem = ai->run->runtime->mem;
    const uint64_t page = index / v->per_page;
    if (page >= MEM_SLAB_BYTES / sizeof(mem_slab))
        return base_error_set(&ai->run->error, CN_ERR_MEMORY_LIMIT, 0, "an Arrow value with too many items");
    if (v->table.ptr == nullptr) {
        CN_TRY(mem_slab_get(mem, ai->run->account, &v->table));
        v->pages = 0;
    }
    mem_slab *pages = v->table.ptr;
    while (v->pages <= page) {
        CN_TRY(mem_slab_get(mem, ai->run->account, &pages[v->pages]));
        memset(pages[v->pages].ptr, 0, MEM_SLAB_BYTES);
        v->pages++;
    }
    *out = (uint8_t *)pages[page].ptr + (index % v->per_page) * v->elem;
    return CN_OK;
}

static void vec_init(struct ai_vec *v, uint32_t elem)
{
    *v = (struct ai_vec){.elem = elem, .per_page = MEM_SLAB_BYTES / elem};
}

static void vec_free(struct api_arrow_in *ai, struct ai_vec *v)
{
    mem_runtime *mem = ai->run->runtime->mem;
    if (v->table.ptr == nullptr) return;
    mem_slab *pages = v->table.ptr;
    for (uint32_t i = 0; i < v->pages; i++) mem_slab_put(mem, ai->run->account, pages[i]);
    mem_slab_put(mem, ai->run->account, v->table);
    v->table.ptr = nullptr;
    v->pages = 0;
}

/* Elements already allocated. */
static void *vec_get(const struct ai_vec *v, uint64_t index)
{
    const mem_slab *pages = v->table.ptr;
    return (uint8_t *)pages[index / v->per_page].ptr + (index % v->per_page) * v->elem;
}

static struct ai_node *node_of(const struct api_arrow_in *ai, uint32_t index)
{
    return vec_get(&ai->nodes, index);
}

static struct ai_frame *frame_of(const struct api_arrow_in *ai, uint32_t index)
{
    return vec_get(&ai->frames, index);
}

/* Errors: fatal ones end the stream, the others reject the row. */

[[gnu::format(printf, 4, 5)]] static cn_status fail(struct api_arrow_in *ai, bool fatal, cn_status code,
                                                    const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(ai->reason, sizeof ai->reason, format, args);
    va_end(args);
    ai->fatal = fatal;
    ai->status = code;
    return code;
}

static cn_status broken(struct api_arrow_in *ai)
{
    return fail(ai, true, CN_ERR_IMPORT_CORRUPT, "an Arrow array of column %u breaks its layout", ai->col + 1);
}

/* The schema */

/* The value of key in Arrow metadata, a borrowed slice; empty when it is not there. */
static cn_slice metadata_find(const char *metadata, const char *key)
{
    if (metadata == nullptr) return (cn_slice){nullptr, 0};
    int32_t n = 0;
    const char *p = metadata;
    memcpy(&n, p, 4);
    p += 4;
    for (int32_t i = 0; i < n; i++) {
        int32_t key_len = 0, value_len = 0;
        memcpy(&key_len, p, 4);
        const char *k = p + 4;
        memcpy(&value_len, k + key_len, 4);
        const char *v = k + key_len + 4;
        if ((size_t)key_len == strlen(key) && memcmp(k, key, (size_t)key_len) == 0)
            return (cn_slice){(const uint8_t *)v, (uint64_t)value_len};
        p = v + value_len;
    }
    return (cn_slice){nullptr, 0};
}

static bool slice_is(cn_slice s, const char *text)
{
    return s.len == strlen(text) && memcmp(s.ptr, text, s.len) == 0;
}

static bool format_is(const struct ArrowSchema *schema, const char *format)
{
    return strcmp(schema->format, format) == 0;
}

/* Whether the children of schema have exactly these names and formats; a format "u" also takes "U". */
static bool fields_are(const struct ArrowSchema *schema, uint32_t n, const char *const *names,
                       const char *const *formats)
{
    if (schema->n_children != n) return false;
    for (uint32_t i = 0; i < n; i++) {
        const struct ArrowSchema *kid = schema->children[i];
        const bool text = strcmp(formats[i], "u") == 0;
        if (kid->name == nullptr || strcmp(kid->name, names[i]) != 0 || kid->dictionary != nullptr ||
            !(format_is(kid, formats[i]) || (text && format_is(kid, "U"))))
            return false;
    }
    return true;
}

static uint8_t struct_kind(const struct ArrowSchema *schema)
{
    const cn_slice type = metadata_find(schema->metadata, "cn:type");
    static const char *const time_names[] = {"time", "offset_seconds", "zone"};
    static const char *const time_formats[] = {"ttn", "i", "u"};
    static const char *const ldt_names[] = {"seconds", "nanos"};
    static const char *const ldt_formats[] = {"l", "i"};
    static const char *const dt_names[] = {"seconds", "nanos", "offset_seconds", "zone"};
    static const char *const dt_formats[] = {"l", "i", "i", "u"};
    static const char *const dur_names[] = {"months", "days", "seconds", "nanos"};
    static const char *const dur_formats[] = {"l", "l", "l", "i"};
    static const char *const rdf_names[] = {"kind", "value", "datatype", "lang", "direction"};
    static const char *const rdf_formats[] = {"C", "u", "u", "u", "C"};
    if (slice_is(type, "time") && fields_are(schema, 3, time_names, time_formats)) return AI_S_TIME;
    if (slice_is(type, "local datetime") && fields_are(schema, 2, ldt_names, ldt_formats)) return AI_S_LDT;
    if (slice_is(type, "datetime") && fields_are(schema, 4, dt_names, dt_formats)) return AI_S_DT;
    if (slice_is(type, "duration") && fields_are(schema, 4, dur_names, dur_formats)) return AI_S_DURATION;
    if (slice_is(type, "rdf") && fields_are(schema, 5, rdf_names, rdf_formats)) return AI_S_RDF;
    return AI_STRUCT;
}

static cn_status unknown_type(struct api_arrow_in *ai, const struct ArrowSchema *schema)
{
    return fail(ai, true, CN_ERR_ARROW_SCHEMA, "column %u: Arrow type '%.40s' has no engine type", ai->col + 1,
                schema->format);
}

/* Integer formats: width and sign; false for another format. */
static bool int_format(const char *format, uint32_t *width, bool *is_signed)
{
    if (format[0] == 0 || format[1] != 0) return false;
    static const char codes[] = "cCsSiIlL";
    const char *at = strchr(codes, format[0]);
    if (at == nullptr) return false;
    const uint32_t k = (uint32_t)(at - codes);
    *width = 1u << (k / 2);
    *is_signed = k % 2 == 0;
    return true;
}

static int64_t units_of(char unit)
{
    return unit == 's' ? 1 : unit == 'm' ? 1000 : unit == 'u' ? 1000000 : unit == 'n' ? 1000000000 : 0;
}

static cn_status zone_parse(struct api_arrow_in *ai, struct ai_node *n, const char *zone)
{
    const size_t len = strlen(zone);
    n->zoned = len != 0;
    if (len == 0) return CN_OK;
    // A fixed offset is +HH:MM or -HH:MM; anything else names a zone.
    if (len == 6 && (zone[0] == '+' || zone[0] == '-') && zone[3] == ':') {
        int h = 0, m = 0;
        if (sscanf(zone + 1, "%2d:%2d", &h, &m) == 2 && h <= 18 && m < 60) {
            n->offset = (zone[0] == '-' ? -1 : 1) * (h * 3600 + m * 60);
            return CN_OK;
        }
    }
    if (!val_tz_find(val_tz_table(), (cn_slice){(const uint8_t *)zone, len}, &n->zone))
        return fail(ai, true, CN_ERR_UNKNOWN_ZONE, "column %u: unknown time zone '%.60s'", ai->col + 1, zone);
    return CN_OK;
}

static cn_status node_build(struct api_arrow_in *ai, uint32_t index, const struct ArrowSchema *schema, uint32_t depth);

/* n children of schema as consecutive new nodes, built in turn. */
static cn_status kids_build(struct api_arrow_in *ai, struct ai_node *n, const struct ArrowSchema *schema,
                            uint32_t depth)
{
    if (schema->n_children < 0 || (schema->n_children > 0 && schema->children == nullptr))
        return fail(ai, true, CN_ERR_ARROW_SCHEMA, "column %u: an Arrow schema breaks its layout", ai->col + 1);
    n->n_kids = (uint32_t)schema->n_children;
    n->first = ai->n_nodes;
    for (uint32_t k = 0; k < n->n_kids; k++) {
        void *slot = nullptr;
        CN_TRY(vec_at(ai, &ai->nodes, ai->n_nodes++, &slot));
    }
    const uint32_t first = n->first;
    for (uint32_t k = 0; k < (uint32_t)schema->n_children; k++)
        CN_TRY(node_build(ai, first + k, schema->children[k], depth));
    return CN_OK;
}

static int name_order(const struct ArrowSchema *a, const struct ArrowSchema *b)
{
    return strcmp(a->name != nullptr ? a->name : "", b->name != nullptr ? b->name : "");
}

/* A struct's fields in name order, for the map it reads as; names must be UTF-8 and distinct. */
static cn_status struct_order(struct api_arrow_in *ai, struct ai_node *n, const struct ArrowSchema *schema)
{
    void *slot = nullptr;
    const uint32_t base = ai->n_orders;
    n->order = base;
    ai->n_orders += n->n_kids;
    for (uint32_t k = 0; k < n->n_kids; k++) {
        const char *name = schema->children[k]->name != nullptr ? schema->children[k]->name : "";
        const size_t len = strlen(name);
        if (base_utf8_check((const uint8_t *)name, len) != len)
            return fail(ai, true, CN_ERR_ARROW_SCHEMA, "column %u: a struct field name is not UTF-8", ai->col + 1);
        CN_TRY(vec_at(ai, &ai->orders, base + k, &slot));
        uint32_t j = k;
        // Insertion: field names are few next to the rows.
        while (j > 0) {
            const uint32_t prev = *(uint32_t *)vec_get(&ai->orders, base + j - 1);
            const int order = name_order(schema->children[prev], schema->children[k]);
            if (order == 0)
                return fail(ai, true, CN_ERR_ARROW_SCHEMA, "column %u: struct field '%.60s' twice", ai->col + 1, name);
            if (order < 0) break;
            *(uint32_t *)vec_get(&ai->orders, base + j) = prev;
            j--;
        }
        *(uint32_t *)vec_get(&ai->orders, base + j) = k;
    }
    return CN_OK;
}

static cn_status node_build(struct api_arrow_in *ai, uint32_t index, const struct ArrowSchema *schema, uint32_t depth)
{
    struct ai_node *n = node_of(ai, index);
    *n = (struct ai_node){.schema = schema};
    const char *f = schema->format;
    if (f == nullptr) return unknown_type(ai, schema);
    if (schema->dictionary != nullptr) {
        n->kind = AI_DICT;
        if (!int_format(f, &n->width, &n->is_signed)) return unknown_type(ai, schema);
        n->values = ai->n_nodes;
        void *slot = nullptr;
        CN_TRY(vec_at(ai, &ai->nodes, ai->n_nodes++, &slot));
        return node_build(ai, n->values, schema->dictionary, depth);
    }
    const cn_slice type = metadata_find(schema->metadata, "cn:type");
    if (int_format(f, &n->width, &n->is_signed)) {
        n->kind = slice_is(type, "date") && n->width == 8 ? AI_DATE_DAYS : AI_INT;
        return CN_OK;
    }
    if (format_is(schema, "n")) return n->kind = AI_NULL, CN_OK;
    if (format_is(schema, "b")) return n->kind = AI_BOOL, CN_OK;
    if (format_is(schema, "e")) return n->kind = AI_HALF, n->width = 2, CN_OK;
    if (format_is(schema, "f")) return n->kind = AI_FLOAT, n->width = 4, CN_OK;
    if (format_is(schema, "g")) return n->kind = AI_FLOAT, n->width = 8, CN_OK;
    if (format_is(schema, "u") || format_is(schema, "U")) {
        n->kind = slice_is(type, "decimal") ? AI_DECIMAL_TEXT : AI_TEXT;
        n->width = f[0] == 'u' ? 4 : 8;
        n->tag = FMT_TAG_STRING;
        return CN_OK;
    }
    if (format_is(schema, "z") || format_is(schema, "Z")) {
        n->kind = AI_TEXT;
        n->width = f[0] == 'z' ? 4 : 8;
        n->tag = FMT_TAG_BYTES;
        return CN_OK;
    }
    if (format_is(schema, "vu") || format_is(schema, "vz")) {
        n->kind = AI_TEXT_VIEW;
        n->tag = f[1] == 'u' ? FMT_TAG_STRING : FMT_TAG_BYTES;
        return CN_OK;
    }
    if (f[0] == 'w' && f[1] == ':') {
        n->width = (uint32_t)strtoul(f + 2, nullptr, 10);
        const bool uuid = slice_is(type, "uuid") ||
                          slice_is(metadata_find(schema->metadata, "ARROW:extension:name"), "arrow.uuid");
        n->kind = n->width == 16 && uuid ? AI_UUID : AI_FIXED_BYTES;
        return CN_OK;
    }
    if (f[0] == 'd' && f[1] == ':') {
        int precision = 0, scale = 0, bits = 128;
        if (sscanf(f + 2, "%d,%d,%d", &precision, &scale, &bits) < 2 ||
            (bits != 32 && bits != 64 && bits != 128 && bits != 256))
            return unknown_type(ai, schema);
        n->kind = AI_DECIMAL;
        n->scale = scale;
        n->width = (uint32_t)bits / 8;
        return CN_OK;
    }
    if (f[0] == 't' && f[1] != 0 && f[2] != 0) {
        const int64_t units = units_of(f[2]);
        n->per_second = units;
        if (f[1] == 'd' && (f[2] == 'D' || f[2] == 'm') && f[3] == 0) {
            n->kind = f[2] == 'D' ? AI_DATE32 : AI_DATE64;
            return CN_OK;
        }
        if (f[1] == 't' && units != 0 && f[3] == 0) {
            n->kind = AI_TIME;
            n->width = f[2] == 's' || f[2] == 'm' ? 4 : 8;
            return CN_OK;
        }
        if (f[1] == 's' && units != 0 && f[3] == ':') {
            n->kind = AI_TIMESTAMP;
            return zone_parse(ai, n, f + 4);
        }
        if (f[1] == 'D' && units != 0 && f[3] == 0) return n->kind = AI_DURATION, CN_OK;
        if (f[1] == 'i' && f[3] == 0 && (f[2] == 'M' || f[2] == 'D' || f[2] == 'n')) {
            n->kind = f[2] == 'M' ? AI_MONTHS : f[2] == 'D' ? AI_DAY_TIME : AI_MONTH_DAY_NANO;
            return CN_OK;
        }
        return unknown_type(ai, schema);
    }
    if (f[0] != '+') return unknown_type(ai, schema);
    if (format_is(schema, "+l") || format_is(schema, "+L") || format_is(schema, "+vl") || format_is(schema, "+vL")) {
        n->kind = f[1] == 'v' ? AI_LIST_VIEW : AI_LIST;
        n->width = f[strlen(f) - 1] == 'l' ? 4 : 8;
        n->tag = slice_is(type, "set") ? FMT_TAG_SET : FMT_TAG_LIST;
        if (schema->n_children != 1) return unknown_type(ai, schema);
        return kids_build(ai, n, schema, depth + 1);
    }
    if (f[1] == 'w' && f[2] == ':') {
        n->width = (uint32_t)strtoul(f + 3, nullptr, 10);
        if (schema->n_children != 1) return unknown_type(ai, schema);
        const struct ArrowSchema *item = schema->children[0];
        const char *e = item->format != nullptr && item->dictionary == nullptr ? item->format : "";
        n->elem = strcmp(e, "e") == 0   ? FMT_VEC_F16
                  : strcmp(e, "f") == 0 ? FMT_VEC_F32
                  : strcmp(e, "g") == 0 ? FMT_VEC_F64
                  : strcmp(e, "c") == 0 ? FMT_VEC_I8
                                        : 0;
        n->kind = n->elem != 0 ? AI_VECTOR : AI_FIXED_LIST;
        n->tag = FMT_TAG_LIST;
        return kids_build(ai, n, schema, depth + 1);
    }
    if (format_is(schema, "+m")) {
        n->kind = AI_MAP;
        if (schema->n_children != 1 || schema->children[0]->n_children != 2) return unknown_type(ai, schema);
        return kids_build(ai, n, schema, depth + 1);
    }
    if (format_is(schema, "+s")) {
        n->kind = struct_kind(schema);
        CN_TRY(kids_build(ai, n, schema, depth + 1));
        return n->kind == AI_STRUCT ? struct_order(ai, node_of(ai, index), schema) : CN_OK;
    }
    if (f[1] == 'u' && (f[2] == 'd' || f[2] == 's') && f[3] == ':') {
        n->kind = AI_UNION;
        n->dense = f[2] == 'd';
        void *slot = nullptr;
        CN_TRY(vec_at(ai, &ai->unions, ai->n_unions++, &slot));
        int8_t *ids = slot;
        memset(ids, -1, 128);
        const char *p = f + 4;
        for (int64_t k = 0; k < schema->n_children; k++) {
            char *end = nullptr;
            const long id = strtol(p, &end, 10);
            if (end == p || id < 0 || id > 127) return unknown_type(ai, schema);
            ids[id] = (int8_t)k;
            p = *end == ',' ? end + 1 : end;
        }
        n->ids = ids;
        return kids_build(ai, n, schema, depth);
    }
    if (format_is(schema, "+r")) {
        n->kind = AI_RUN_END;
        if (schema->n_children != 2 || !int_format(schema->children[0]->format, &n->width, &n->is_signed))
            return unknown_type(ai, schema);
        return kids_build(ai, n, schema, depth);
    }
    return unknown_type(ai, schema);
}

/* Reading arrays */

/* Buffer k of a, null when the array lacks it. */
static const void *buffer(struct api_arrow_in *ai, const struct ArrowArray *a, int64_t k)
{
    if (k >= a->n_buffers || a->buffers == nullptr || a->buffers[k] == nullptr) {
        (void)broken(ai);
        return nullptr;
    }
    return a->buffers[k];
}

static int64_t int_at(const void *bytes, int64_t p, uint32_t width, bool is_signed)
{
    switch (width) {
    case 1: return is_signed ? ((const int8_t *)bytes)[p] : ((const uint8_t *)bytes)[p];
    case 2: return is_signed ? ((const int16_t *)bytes)[p] : ((const uint16_t *)bytes)[p];
    case 4: return is_signed ? ((const int32_t *)bytes)[p] : ((const uint32_t *)bytes)[p];
    default: return ((const int64_t *)bytes)[p];
    }
}

static const struct ArrowArray *kid(struct api_arrow_in *ai, const struct ArrowArray *a, int64_t k)
{
    if (k >= a->n_children || a->children == nullptr || a->children[k] == nullptr) {
        (void)broken(ai);
        return nullptr;
    }
    return a->children[k];
}

/* The value at at, through dictionaries, unions and run ends; *null when it is null. */
static cn_status resolve(struct api_arrow_in *ai, struct ai_at *at, bool *null)
{
    for (;;) {
        const struct ai_node *n = node_of(ai, at->node);
        const struct ArrowArray *a = at->arr;
        *null = false;
        if (at->i < 0 || at->i >= a->length) return broken(ai);
        const int64_t p = a->offset + at->i;
        if (n->kind == AI_NULL) {
            *null = true;
            return CN_OK;
        }
        if (n->kind == AI_UNION) {
            const int8_t *types = buffer(ai, a, 0);
            const int32_t *offsets = n->dense ? buffer(ai, a, 1) : nullptr;
            if (types == nullptr || (n->dense && offsets == nullptr)) return ai->status;
            const int8_t k = types[p] >= 0 ? n->ids[types[p]] : -1;
            const struct ArrowArray *child = k >= 0 ? kid(ai, a, k) : nullptr;
            if (child == nullptr) return broken(ai);
            *at = (struct ai_at){n->first + (uint32_t)k, child, n->dense ? offsets[p] : p};
            continue;
        }
        if (n->kind == AI_RUN_END) {
            const struct ArrowArray *ends = kid(ai, a, 0), *values = kid(ai, a, 1);
            const void *bytes = ends != nullptr ? buffer(ai, ends, 1) : nullptr;
            if (values == nullptr || bytes == nullptr) return ai->status;
            int64_t lo = 0, hi = ends->length;
            while (lo < hi) {
                const int64_t mid = lo + (hi - lo) / 2;
                if (int_at(bytes, ends->offset + mid, n->width, true) > p)
                    hi = mid;
                else
                    lo = mid + 1;
            }
            *at = (struct ai_at){n->first + 1, values, lo};
            continue;
        }
        if (a->null_count != 0 && a->n_buffers > 0 && a->buffers != nullptr && a->buffers[0] != nullptr &&
            (((const uint8_t *)a->buffers[0])[p / 8] >> (p % 8) & 1) == 0) {
            *null = true;
            return CN_OK;
        }
        if (n->kind != AI_DICT) return CN_OK;
        const void *indexes = buffer(ai, a, 1);
        if (indexes == nullptr || a->dictionary == nullptr) return broken(ai);
        *at = (struct ai_at){n->values, a->dictionary, int_at(indexes, p, n->width, n->is_signed)};
    }
}

/* A text's bytes; a fixed-size binary's too. */
static cn_status text_of(struct api_arrow_in *ai, const struct ai_node *n, const struct ArrowArray *a, int64_t p,
                         const uint8_t **ptr, uint64_t *len)
{
    if (n->kind == AI_FIXED_BYTES || n->kind == AI_UUID) {
        const uint8_t *data = buffer(ai, a, 1);
        if (data == nullptr) return ai->status;
        *ptr = data + p * n->width;
        *len = n->width;
        return CN_OK;
    }
    if (n->kind == AI_TEXT_VIEW) {
        const uint8_t *views = buffer(ai, a, 1);
        if (views == nullptr) return ai->status;
        const uint8_t *view = views + p * 16;
        int32_t size = 0, index = 0, offset = 0;
        memcpy(&size, view, 4);
        if (size < 0) return broken(ai);
        *len = (uint64_t)size;
        if (size <= 12) {
            *ptr = view + 4;
            return CN_OK;
        }
        memcpy(&index, view + 8, 4);
        memcpy(&offset, view + 12, 4);
        // The data buffers follow the validity and views buffers; the last buffer holds their sizes.
        if (index < 0 || offset < 0 || 2 + (int64_t)index >= a->n_buffers - 1) return broken(ai);
        const uint8_t *data = buffer(ai, a, 2 + index);
        if (data == nullptr) return ai->status;
        *ptr = data + offset;
        return CN_OK;
    }
    const void *offsets = buffer(ai, a, 1);
    const uint8_t *data = buffer(ai, a, 2);
    if (offsets == nullptr) return ai->status;
    const int64_t start = int_at(offsets, p, n->width, true), end = int_at(offsets, p + 1, n->width, true);
    if (start < 0 || end < start) return broken(ai);
    if (end > start && data == nullptr) return ai->status;
    *ptr = data != nullptr ? data + start : (const uint8_t *)"";
    *len = (uint64_t)(end - start);
    return CN_OK;
}

static bool text_kind(uint8_t kind)
{
    return kind == AI_TEXT || kind == AI_TEXT_VIEW || kind == AI_FIXED_BYTES;
}

/* A map key or an RDF term's text: a string, through a dictionary or union, not null. */
static cn_status key_of(struct api_arrow_in *ai, struct ai_at at, const uint8_t **ptr, uint64_t *len)
{
    bool null = false;
    CN_TRY(resolve(ai, &at, &null));
    const struct ai_node *n = node_of(ai, at.node);
    if (null) return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a map with a null key");
    if (!text_kind(n->kind) || n->tag != FMT_TAG_STRING)
        return fail(ai, true, CN_ERR_ARROW_SCHEMA, "column %u: a map key of Arrow type '%.40s'", ai->col + 1,
                    n->schema->format);
    return text_of(ai, n, at.arr, at.arr->offset + at.i, ptr, len);
}

static cn_status utf8_check(struct api_arrow_in *ai, const uint8_t *ptr, uint64_t len)
{
    if (base_utf8_check(ptr, len) == len) return CN_OK;
    return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a string that is not UTF-8");
}

/* The items of the list, map or fixed list at physical index p of a. */
static cn_status items_of(struct api_arrow_in *ai, const struct ai_node *n, const struct ArrowArray *a, int64_t p,
                          struct ai_items *out)
{
    const struct ArrowArray *child = kid(ai, a, 0);
    if (child == nullptr) return ai->status;
    *out = (struct ai_items){.node = n->first, .arr = child};
    if (n->kind == AI_FIXED_LIST || n->kind == AI_VECTOR) {
        out->start = p * (int64_t)n->width;
        out->count = n->width;
    } else {
        const void *offsets = buffer(ai, a, 1);
        if (offsets == nullptr) return ai->status;
        const uint32_t width = n->kind == AI_MAP ? 4 : n->width;
        out->start = int_at(offsets, p, width, true);
        if (n->kind == AI_LIST_VIEW) {
            const void *sizes = buffer(ai, a, 2);
            if (sizes == nullptr) return ai->status;
            out->count = int_at(sizes, p, width, true);
        } else {
            out->count = int_at(offsets, p + 1, width, true) - out->start;
        }
    }
    if (out->start < 0 || out->count < 0 || out->start > child->length - out->count) return broken(ai);
    if (n->kind == AI_MAP && (kid(ai, child, 0) == nullptr || kid(ai, child, 1) == nullptr)) return ai->status;
    if (n->kind == AI_MAP && child->null_count != 0) {
        if (child->null_count > 0) return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a map with a null entry");
        for (int64_t k = 0; k < out->count; k++) {
            struct ai_at entry = {out->node, child, out->start + k};
            bool null = false;
            CN_TRY(resolve(ai, &entry, &null));
            if (null) return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a map with a null entry");
        }
    }
    return CN_OK;
}

/* Entry k of a map's items, in the order the caller gives. */
static struct ai_at map_key(const struct api_arrow_in *ai, const struct ai_items *items, int64_t k)
{
    const struct ai_node *entries = node_of(ai, items->node);
    return (struct ai_at){entries->first, items->arr->children[0], items->arr->offset + items->start + k};
}

static struct ai_at map_value(const struct api_arrow_in *ai, const struct ai_items *items, int64_t k)
{
    const struct ai_node *entries = node_of(ai, items->node);
    return (struct ai_at){entries->first + 1, items->arr->children[1], items->arr->offset + items->start + k};
}

/* Small values: whole encodings */

struct buf_sink {
    struct val_sink base;
    uint8_t *bytes;
    uint32_t len, cap;
};

static cn_status buf_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct buf_sink *out = (struct buf_sink *)sink;
    if (n > out->cap - out->len) return CN_ERR_IMPORT_LIMIT;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static uint32_t put_fixed(uint8_t *dst, uint8_t tag, const void *body, uint32_t len)
{
    dst[0] = tag;
    memcpy(dst + 1, body, len);
    return len + 1;
}

static int64_t floor_div(int64_t a, int64_t b)
{
    return a / b - (a % b != 0 && (a < 0) != (b < 0));
}

/* A 32- to 256-bit two's complement integer as decimal digits. */
static uint32_t decimal_digits(const uint8_t *bytes, uint32_t width, char *out, bool *negative)
{
    uint32_t limbs[8] = {0};
    const uint32_t n = width / 4;
    memcpy(limbs, bytes, width);
    *negative = (limbs[n - 1] >> 31) != 0;
    if (*negative) {
        uint64_t carry = 1;
        for (uint32_t i = 0; i < n; i++) {
            carry += (uint32_t)~limbs[i];
            limbs[i] = (uint32_t)carry;
            carry >>= 32;
        }
    }
    char reversed[80];
    uint32_t len = 0;
    for (bool zero = false; !zero;) {
        uint64_t rest = 0;
        zero = true;
        for (uint32_t i = n; i-- > 0;) {
            const uint64_t cur = rest << 32 | limbs[i];
            limbs[i] = (uint32_t)(cur / 10);
            rest = cur % 10;
            zero &= limbs[i] == 0;
        }
        reversed[len++] = (char)('0' + rest);
    }
    for (uint32_t i = 0; i < len; i++) out[i] = reversed[len - 1 - i];
    if (len == 1 && out[0] == '0') *negative = false;
    return len;
}

/* The datetime encoding of utc seconds and nanos in node n's zone or offset. */
static cn_status zoned(struct api_arrow_in *ai, uint16_t zone, int32_t offset, int64_t seconds, uint32_t nanos,
                       uint8_t *dst, uint32_t *len)
{
    if (zone != 0 && val_tz_offset(val_tz_table(), zone, seconds, &offset) != CN_OK)
        return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a timestamp outside the engine's range");
    dst[0] = FMT_TAG_DATETIME;
    memcpy(dst + 1, &seconds, 8);
    memcpy(dst + 9, &nanos, 4);
    memcpy(dst + 13, &offset, 4);
    memcpy(dst + 17, &zone, 2);
    *len = 19;
    return CN_OK;
}

static cn_status duration_put(uint8_t *dst, uint32_t *len, int64_t months, int64_t days, int64_t seconds, int64_t nanos)
{
    seconds += floor_div(nanos, 1000000000);
    const int32_t rest = (int32_t)(nanos - floor_div(nanos, 1000000000) * 1000000000);
    dst[0] = FMT_TAG_DURATION;
    memcpy(dst + 1, &months, 8);
    memcpy(dst + 9, &days, 8);
    memcpy(dst + 17, &seconds, 8);
    memcpy(dst + 25, &rest, 4);
    *len = 29;
    return CN_OK;
}

/* Child k of a struct at physical index p, 0 when null. */
static int64_t field_int(struct api_arrow_in *ai, const struct ArrowArray *a, int64_t p, int64_t k, uint32_t width)
{
    const struct ArrowArray *child = kid(ai, a, k);
    if (child == nullptr || p >= child->length) return 0;
    const int64_t q = child->offset + p;
    if (child->null_count != 0 && child->n_buffers > 0 && child->buffers[0] != nullptr &&
        (((const uint8_t *)child->buffers[0])[q / 8] >> (q % 8) & 1) == 0)
        return 0;
    const void *bytes = buffer(ai, child, 1);
    return bytes != nullptr ? int_at(bytes, q, width, width != 1) : 0;
}

/* A struct field's text, empty when null. */
static cn_status field_text(struct api_arrow_in *ai, const struct ai_node *n, const struct ArrowArray *a, int64_t p,
                            int64_t k, const uint8_t **ptr, uint64_t *len)
{
    *ptr = (const uint8_t *)"";
    *len = 0;
    const struct ArrowArray *child = kid(ai, a, k);
    if (child == nullptr) return ai->status;
    if (p >= child->length) return broken(ai);
    const int64_t q = child->offset + p;
    if (child->null_count != 0 && child->n_buffers > 0 && child->buffers[0] != nullptr &&
        (((const uint8_t *)child->buffers[0])[q / 8] >> (q % 8) & 1) == 0)
        return CN_OK;
    return text_of(ai, node_of(ai, n->first + (uint32_t)k), child, q, ptr, len);
}

static void half_value(uint16_t h, double *out)
{
    const int sign = h >> 15, exp = (h >> 10) & 31, frac = h & 1023;
    double v = exp == 0    ? frac / 1024.0 / 16384.0
               : exp == 31 ? (frac ? __builtin_nan("") : __builtin_inf())
                           : (1 + frac / 1024.0) * (double)(1u << exp) / 32768.0;
    *out = sign ? -v : v;
}

/* The whole encoding of a value that is neither a text, a vector nor a container, into dst (AI_SCRATCH bytes). */
static cn_status small(struct api_arrow_in *ai, const struct ai_node *n, const struct ArrowArray *a, int64_t p,
                       uint8_t *dst, uint32_t *len)
{
    // The struct forms read their children; the others, but booleans and decimal text, buffer 1.
    const bool plain = n->kind < AI_S_TIME && n->kind != AI_BOOL;
    const void *data = plain ? buffer(ai, a, 1) : nullptr;
    if (plain && data == nullptr) return ai->status;
    switch ((enum ai_kind)n->kind) {
    case AI_BOOL: {
        const uint8_t *bits = buffer(ai, a, 1);
        if (bits == nullptr) return ai->status;
        dst[0] = (bits[p / 8] >> (p % 8) & 1) != 0 ? FMT_TAG_TRUE : FMT_TAG_FALSE;
        *len = 1;
        return CN_OK;
    }
    case AI_INT: {
        const int64_t v = int_at(data, p, n->width, n->is_signed);
        if (n->width == 8 && !n->is_signed && v < 0)
            return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a uint64 value above the integer range");
        *len = put_fixed(dst, FMT_TAG_INTEGER, &v, 8);
        return CN_OK;
    }
    case AI_HALF:
    case AI_FLOAT: {
        double v = 0;
        if (n->kind == AI_HALF)
            half_value(((const uint16_t *)data)[p], &v);
        else
            v = n->width == 4 ? ((const float *)data)[p] : ((const double *)data)[p];
        *len = put_fixed(dst, FMT_TAG_FLOAT, &v, 8);
        return CN_OK;
    }
    case AI_DECIMAL: {
        bool negative = false;
        const uint32_t digits = decimal_digits((const uint8_t *)data + p * n->width, n->width, ai->digits, &negative);
        const cn_value value = {
            .type = CN_TYPE_DECIMAL,
            .u.decimal = {.digits = ai->digits, .digits_len = digits, .scale = n->scale, .negative = negative}};
        struct buf_sink sink = {.base.write = buf_write, .bytes = dst, .cap = AI_SCRATCH};
        if (api_value_encode(&value, &sink.base) != CN_OK)
            return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a bad decimal");
        *len = sink.len;
        return CN_OK;
    }
    case AI_UUID: *len = put_fixed(dst, FMT_TAG_UUID, (const uint8_t *)data + p * 16, 16); return CN_OK;
    case AI_DATE32:
    case AI_DATE64:
    case AI_DATE_DAYS: {
        const int64_t raw = n->kind == AI_DATE32 ? ((const int32_t *)data)[p] : ((const int64_t *)data)[p];
        const int64_t days = n->kind == AI_DATE64 ? floor_div(raw, 86400000) : raw;
        *len = put_fixed(dst, FMT_TAG_DATE, &days, 8);
        return CN_OK;
    }
    case AI_TIME: {
        int64_t nanos = int_at(data, p, n->width, true);
        if (__builtin_mul_overflow(nanos, 1000000000 / n->per_second, &nanos)) nanos = -1;
        *len = put_fixed(dst, FMT_TAG_LOCAL_TIME, &nanos, 8);
        return CN_OK;
    }
    case AI_TIMESTAMP: {
        const int64_t v = ((const int64_t *)data)[p];
        const int64_t seconds = floor_div(v, n->per_second);
        const uint32_t nanos = (uint32_t)((v - seconds * n->per_second) * (1000000000 / n->per_second));
        if (n->zoned) return zoned(ai, n->zone, n->offset, seconds, nanos, dst, len);
        dst[0] = FMT_TAG_LOCAL_DATETIME;
        memcpy(dst + 1, &seconds, 8);
        memcpy(dst + 9, &nanos, 4);
        *len = 13;
        return CN_OK;
    }
    case AI_DURATION: {
        const int64_t v = ((const int64_t *)data)[p];
        const int64_t seconds = floor_div(v, n->per_second);
        return duration_put(dst, len, 0, 0, seconds, (v - seconds * n->per_second) * (1000000000 / n->per_second));
    }
    case AI_MONTHS: return duration_put(dst, len, ((const int32_t *)data)[p], 0, 0, 0);
    case AI_DAY_TIME: {
        const int32_t *pair = (const int32_t *)data + 2 * p;
        return duration_put(dst, len, 0, pair[0], floor_div(pair[1], 1000),
                            (pair[1] - floor_div(pair[1], 1000) * 1000) * 1000000);
    }
    case AI_MONTH_DAY_NANO: {
        const uint8_t *at = (const uint8_t *)data + 16 * p;
        int32_t months = 0, days = 0;
        int64_t nanos = 0;
        memcpy(&months, at, 4);
        memcpy(&days, at + 4, 4);
        memcpy(&nanos, at + 8, 8);
        return duration_put(dst, len, months, days, 0, nanos);
    }
    case AI_S_TIME: {
        const int64_t nanos = field_int(ai, a, p, 0, 8);
        const int32_t offset = (int32_t)field_int(ai, a, p, 1, 4);
        dst[0] = FMT_TAG_TIME;
        memcpy(dst + 1, &nanos, 8);
        memcpy(dst + 9, &offset, 4);
        *len = 13;
        return ai->status == CN_OK ? CN_OK : ai->status;
    }
    case AI_S_LDT: {
        const int64_t seconds = field_int(ai, a, p, 0, 8);
        const uint32_t nanos = (uint32_t)field_int(ai, a, p, 1, 4);
        dst[0] = FMT_TAG_LOCAL_DATETIME;
        memcpy(dst + 1, &seconds, 8);
        memcpy(dst + 9, &nanos, 4);
        *len = 13;
        return ai->status == CN_OK ? CN_OK : ai->status;
    }
    case AI_S_DT: {
        // seconds is the local time, the engine keeps the instant.
        const int64_t local = field_int(ai, a, p, 0, 8);
        const uint32_t nanos = (uint32_t)field_int(ai, a, p, 1, 4);
        const int32_t offset = (int32_t)field_int(ai, a, p, 2, 4);
        const uint8_t *zone = nullptr;
        uint64_t zone_len = 0;
        uint16_t id = 0;
        CN_TRY(field_text(ai, n, a, p, 3, &zone, &zone_len));
        if (zone_len != 0 && !val_tz_find(val_tz_table(), (cn_slice){zone, zone_len}, &id))
            return fail(ai, false, CN_ERR_UNKNOWN_ZONE, "unknown time zone '%.*s'",
                        (int)(zone_len < 60 ? zone_len : 60), (const char *)zone);
        const int64_t seconds = local - offset;
        dst[0] = FMT_TAG_DATETIME;
        memcpy(dst + 1, &seconds, 8);
        memcpy(dst + 9, &nanos, 4);
        memcpy(dst + 13, &offset, 4);
        memcpy(dst + 17, &id, 2);
        *len = 19;
        return CN_OK;
    }
    case AI_S_DURATION: {
        const int64_t months = field_int(ai, a, p, 0, 8), days = field_int(ai, a, p, 1, 8);
        const int64_t seconds = field_int(ai, a, p, 2, 8), nanos = field_int(ai, a, p, 3, 4);
        return ai->status != CN_OK ? ai->status : duration_put(dst, len, months, days, seconds, nanos);
    }
    default: return broken(ai);
    }
}

/* Measuring and checking */

enum : uint8_t { SHAPE_SMALL, SHAPE_TEXT, SHAPE_VECTOR, SHAPE_LIST, SHAPE_MAP, SHAPE_STRUCT, SHAPE_DECIMAL };

static uint8_t shape_of(uint8_t kind)
{
    switch (kind) {
    case AI_TEXT:
    case AI_TEXT_VIEW:
    case AI_FIXED_BYTES:
    case AI_S_RDF: return SHAPE_TEXT;
    case AI_VECTOR: return SHAPE_VECTOR;
    case AI_DECIMAL_TEXT: return SHAPE_DECIMAL;
    case AI_LIST:
    case AI_LIST_VIEW:
    case AI_FIXED_LIST: return SHAPE_LIST;
    case AI_MAP: return SHAPE_MAP;
    case AI_STRUCT: return SHAPE_STRUCT;
    default: return SHAPE_SMALL;
    }
}

/* A text's tag and bytes: a string, bytes, or an RDF term that is an IRI. */
static cn_status text_value(struct api_arrow_in *ai, const struct ai_node *n, const struct ArrowArray *a, int64_t p,
                            uint8_t *tag, const uint8_t **ptr, uint64_t *len)
{
    if (n->kind != AI_S_RDF) {
        *tag = n->kind == AI_FIXED_BYTES ? FMT_TAG_BYTES : n->tag;
        return text_of(ai, n, a, p, ptr, len);
    }
    const int64_t kind = field_int(ai, a, p, 0, 1);
    if (ai->status != CN_OK) return ai->status;
    if (kind != CN_RDF_IRI)
        return fail(ai, false, CN_ERR_TYPE_UNREPRESENTABLE, "an RDF %s term has no form in a COPY cell",
                    kind == CN_RDF_BLANK ? "blank node" : "literal");
    *tag = FMT_TAG_IRI;
    return field_text(ai, n, a, p, 1, ptr, len);
}

static uint64_t head_bytes(uint64_t count, uint64_t byte_len)
{
    return 1 + base_leb128_size(count) + base_leb128_size(byte_len);
}

static int key_compare(const uint8_t *a, uint64_t a_len, const uint8_t *b, uint64_t b_len)
{
    const int order = memcmp(a, b, a_len < b_len ? a_len : b_len);
    return order != 0 ? order : a_len < b_len ? -1 : a_len > b_len ? 1 : 0;
}

/* Whether entry x's key sorts before entry y's. */
static cn_status key_less(struct api_arrow_in *ai, const struct ai_items *items, uint32_t x, uint32_t y, bool *less)
{
    const uint8_t *a = nullptr, *b = nullptr;
    uint64_t a_len = 0, b_len = 0;
    CN_TRY(key_of(ai, map_key(ai, items, x), &a, &a_len));
    CN_TRY(key_of(ai, map_key(ai, items, y), &b, &b_len));
    *less = key_compare(a, a_len, b, b_len) < 0;
    return CN_OK;
}

static cn_status sift(struct api_arrow_in *ai, struct ai_vec *order, const struct ai_items *items, uint64_t root,
                      uint64_t n)
{
    for (;;) {
        uint64_t child = 2 * root + 1;
        if (child >= n) return CN_OK;
        uint32_t *c = vec_get(order, child), *r = vec_get(order, root);
        bool less = false;
        if (child + 1 < n) {
            CN_TRY(key_less(ai, items, *c, *(uint32_t *)vec_get(order, child + 1), &less));
            if (less) c = vec_get(order, ++child);
        }
        CN_TRY(key_less(ai, items, *r, *c, &less));
        if (!less) return CN_OK;
        const uint32_t swap = *r;
        *r = *c;
        *c = swap;
        root = child;
    }
}

/* A map's entries in key order into order, by heapsort; keys are UTF-8 and distinct. */
static cn_status keys_sort(struct api_arrow_in *ai, struct ai_vec *order, const struct ai_items *items)
{
    const uint64_t n = (uint64_t)items->count;
    for (uint64_t k = 0; k < n; k++) {
        void *slot = nullptr;
        CN_TRY(vec_at(ai, order, k, &slot));
        *(uint32_t *)slot = (uint32_t)k;
        const uint8_t *key = nullptr;
        uint64_t len = 0;
        CN_TRY(key_of(ai, map_key(ai, items, (int64_t)k), &key, &len));
        CN_TRY(utf8_check(ai, key, len));
    }
    for (uint64_t root = n / 2; root-- > 0;) CN_TRY(sift(ai, order, items, root, n));
    for (uint64_t end = n; end > 1; end--) {
        uint32_t *first = vec_get(order, 0), *last = vec_get(order, end - 1);
        const uint32_t swap = *first;
        *first = *last;
        *last = swap;
        CN_TRY(sift(ai, order, items, 0, end - 1));
    }
    for (uint64_t k = 1; k < n; k++) {
        bool less = false;
        CN_TRY(key_less(ai, items, *(uint32_t *)vec_get(order, k - 1), *(uint32_t *)vec_get(order, k), &less));
        if (!less) {
            const uint8_t *key = nullptr;
            uint64_t len = 0;
            CN_TRY(key_of(ai, map_key(ai, items, *(uint32_t *)vec_get(order, k)), &key, &len));
            return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a map with key '%.*s' twice", (int)(len < 60 ? len : 60),
                        (const char *)key);
        }
    }
    return CN_OK;
}

static cn_status depth_frame(struct api_arrow_in *ai, uint32_t depth, struct ai_frame **out)
{
    void *slot = nullptr;
    CN_TRY(vec_at(ai, &ai->frames, depth, &slot));
    *out = slot;
    if ((*out)->order.elem == 0) vec_init(&(*out)->order, sizeof(uint32_t));
    return CN_OK;
}

static cn_status measure(struct api_arrow_in *ai, struct ai_at at, uint32_t depth, uint64_t *size);

/* A container's item count and the bytes of its items; a map's order left in its depth's frame. */
static cn_status content(struct api_arrow_in *ai, const struct ai_node *n, struct ai_at at, uint32_t depth,
                         uint64_t *count, uint64_t *byte_len)
{
    const int64_t p = at.arr->offset + at.i;
    uint64_t sum = 0, size = 0;
    if (n->kind == AI_STRUCT) {
        *count = n->n_kids;
        for (uint32_t k = 0; k < n->n_kids; k++) {
            const struct ArrowArray *child = kid(ai, at.arr, k);
            if (child == nullptr) return ai->status;
            const uint64_t name_len =
                strlen(n->schema->children[k]->name != nullptr ? n->schema->children[k]->name : "");
            CN_TRY(measure(ai, (struct ai_at){n->first + k, child, p}, depth + 1, &size));
            sum += base_leb128_size(name_len) + name_len + size;
        }
        *byte_len = sum;
        return CN_OK;
    }
    struct ai_items items;
    CN_TRY(items_of(ai, n, at.arr, p, &items));
    *count = (uint64_t)items.count;
    if (n->kind == AI_MAP) {
        struct ai_frame *frame = nullptr;
        CN_TRY(depth_frame(ai, depth, &frame));
        CN_TRY(keys_sort(ai, &frame->order, &items));
        for (int64_t k = 0; k < items.count; k++) {
            const uint8_t *key = nullptr;
            uint64_t len = 0;
            CN_TRY(key_of(ai, map_key(ai, &items, k), &key, &len));
            CN_TRY(measure(ai, map_value(ai, &items, k), depth + 1, &size));
            sum += base_leb128_size(len) + len + size;
        }
    } else {
        for (int64_t k = 0; k < items.count; k++) {
            CN_TRY(measure(ai, (struct ai_at){items.node, items.arr, items.start + k}, depth + 1, &size));
            sum += size;
        }
    }
    *byte_len = sum;
    return CN_OK;
}

/* A vector's elements: fixed width, none null. */
static cn_status vector_of(struct api_arrow_in *ai, const struct ai_node *n, struct ai_at at, const uint8_t **ptr,
                           uint64_t *len)
{
    struct ai_items items;
    CN_TRY(items_of(ai, n, at.arr, at.arr->offset + at.i, &items));
    const struct ArrowArray *child = items.arr;
    if (child->null_count != 0 && child->n_buffers > 0 && child->buffers[0] != nullptr)
        for (int64_t k = 0; k < items.count; k++) {
            const int64_t q = child->offset + items.start + k;
            if ((((const uint8_t *)child->buffers[0])[q / 8] >> (q % 8) & 1) == 0)
                return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a vector with a null element");
        }
    const uint32_t width = n->elem == FMT_VEC_F16 ? 2 : n->elem == FMT_VEC_F32 ? 4 : n->elem == FMT_VEC_F64 ? 8 : 1;
    const uint8_t *data = buffer(ai, child, 1);
    if (data == nullptr) return ai->status;
    *ptr = data + (child->offset + items.start) * width;
    *len = (uint64_t)items.count * width;
    return CN_OK;
}

/* A decimal text cell opened as the encoding it gives, of any length, and that encoding's size. */
static cn_status decimal_open(struct api_arrow_in *ai, const struct ai_node *n, struct ai_at at,
                              struct val_dec_stream *dec, struct base_src *src, cn_slice *text, uint64_t *size)
{
    const uint8_t *ptr = nullptr;
    uint64_t len = 0;
    CN_TRY(text_of(ai, n, at.arr, at.arr->offset + at.i, &ptr, &len));
    *text = (cn_slice){ptr, len};
    *src = base_src_slice(text);
    if (val_dec_stream_open(dec, src, size) != CN_OK)
        return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a decimal column holds '%.*s'", (int)(len < 40 ? len : 40), ptr);
    return CN_OK;
}

static cn_status measure(struct api_arrow_in *ai, struct ai_at at, uint32_t depth, uint64_t *size)
{
    bool null = false;
    CN_TRY(resolve(ai, &at, &null));
    if (null) {
        *size = 1;
        return CN_OK;
    }
    const struct ai_node *n = node_of(ai, at.node);
    const int64_t p = at.arr->offset + at.i;
    switch (shape_of(n->kind)) {
    case SHAPE_SMALL: {
        uint32_t len = 0;
        CN_TRY(small(ai, n, at.arr, p, ai->scratch, &len));
        base_cursor cur = {ai->scratch, ai->scratch + len};
        val_ref value;
        if (!val_decode(&cur, &value))
            return fail(ai, false, CN_ERR_IMPORT_CORRUPT, "a value outside the engine's range");
        *size = len;
        return CN_OK;
    }
    case SHAPE_TEXT: {
        uint8_t tag = 0;
        const uint8_t *ptr = nullptr;
        uint64_t len = 0;
        CN_TRY(text_value(ai, n, at.arr, p, &tag, &ptr, &len));
        if (tag != FMT_TAG_BYTES) CN_TRY(utf8_check(ai, ptr, len));
        *size = 1 + base_leb128_size(len) + len;
        return CN_OK;
    }
    case SHAPE_VECTOR: {
        const uint8_t *ptr = nullptr;
        uint64_t len = 0;
        CN_TRY(vector_of(ai, n, at, &ptr, &len));
        *size = 6 + len;
        return CN_OK;
    }
    case SHAPE_DECIMAL: {
        struct val_dec_stream dec;
        struct base_src src;
        cn_slice text;
        return decimal_open(ai, n, at, &dec, &src, &text, size);
    }
    default: {
        uint64_t count = 0, byte_len = 0;
        CN_TRY(content(ai, n, at, depth, &count, &byte_len));
        *size = head_bytes(count, byte_len) + byte_len;
        return CN_OK;
    }
    }
}

/* Writing */

static void pend_put(struct api_arrow_in *ai, const void *bytes, uint32_t n)
{
    memcpy(ai->pend + ai->pend_len, bytes, n);
    ai->pend_len += n;
}

static void pend_u32(struct api_arrow_in *ai, uint32_t v)
{
    const uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    pend_put(ai, b, 4);
}

static void pend_leb(struct api_arrow_in *ai, uint64_t v)
{
    base_wcursor cur = {ai->pend + ai->pend_len, ai->pend + AI_PEND};
    (void)base_wr_leb128(&cur, v);
    ai->pend_len = (uint32_t)(cur.p - ai->pend);
}

static cn_status push(struct api_arrow_in *ai, struct ai_frame **out)
{
    CN_TRY(depth_frame(ai, ai->top, out));
    ai->top++;
    return CN_OK;
}

static cn_status push_bytes(struct api_arrow_in *ai, const uint8_t *bytes, uint64_t len)
{
    if (len == 0) return CN_OK;
    struct ai_frame *frame = nullptr;
    CN_TRY(push(ai, &frame));
    frame->type = F_BYTES;
    frame->bytes = bytes;
    frame->left = len;
    return CN_OK;
}

/* Starts the value at at, of depth: its head, or all of it when small, into pend; a frame for the rest. */
static cn_status start(struct api_arrow_in *ai, struct ai_at at, uint32_t depth)
{
    bool null = false;
    CN_TRY(resolve(ai, &at, &null));
    if (null) {
        const uint8_t tag = FMT_TAG_NULL;
        pend_put(ai, &tag, 1);
        return CN_OK;
    }
    const struct ai_node *n = node_of(ai, at.node);
    const int64_t p = at.arr->offset + at.i;
    switch (shape_of(n->kind)) {
    case SHAPE_SMALL: {
        uint32_t len = 0;
        CN_TRY(small(ai, n, at.arr, p, ai->pend + ai->pend_len, &len));
        ai->pend_len += len;
        return CN_OK;
    }
    case SHAPE_TEXT: {
        uint8_t tag = 0;
        const uint8_t *ptr = nullptr;
        uint64_t len = 0;
        CN_TRY(text_value(ai, n, at.arr, p, &tag, &ptr, &len));
        pend_put(ai, &tag, 1);
        pend_leb(ai, len);
        return push_bytes(ai, ptr, len);
    }
    case SHAPE_VECTOR: {
        const uint8_t *ptr = nullptr;
        uint64_t len = 0;
        CN_TRY(vector_of(ai, n, at, &ptr, &len));
        const uint8_t head[2] = {FMT_TAG_VECTOR, n->elem};
        pend_put(ai, head, 2);
        pend_u32(ai, n->width);
        return push_bytes(ai, ptr, len);
    }
    case SHAPE_DECIMAL: {
        // The head goes to pend, where a large cell's tag is taken from; the limbs follow in pieces.
        struct ai_frame *frame = nullptr;
        uint64_t size = 0;
        uint32_t got = 0;
        CN_TRY(push(ai, &frame));
        frame->type = F_DECIMAL;
        CN_TRY(decimal_open(ai, n, at, &frame->dec, &frame->src, &frame->text, &size));
        CN_TRY(val_dec_stream_next(&frame->dec, ai->pend + ai->pend_len, frame->dec.head_len, &got));
        ai->pend_len += got;
        return CN_OK;
    }
    default: {
        uint64_t count = 0, byte_len = 0;
        CN_TRY(content(ai, n, at, depth, &count, &byte_len));
        const uint8_t tag = n->kind == AI_MAP || n->kind == AI_STRUCT ? FMT_TAG_MAP : n->tag;
        pend_put(ai, &tag, 1);
        pend_leb(ai, count);
        pend_leb(ai, byte_len);
        struct ai_frame *frame = nullptr;
        CN_TRY(push(ai, &frame));
        frame->at = at;
        frame->next = 0;
        frame->key = true;
        if (n->kind == AI_STRUCT) {
            frame->type = F_STRUCT;
            frame->items = (struct ai_items){.count = n->n_kids};
            return CN_OK;
        }
        CN_TRY(items_of(ai, n, at.arr, p, &frame->items));
        frame->type = n->kind == AI_MAP ? F_MAP : F_LIST;
        return CN_OK;
    }
    }
}

/* Writes what is started into the slab, starting the next item of each container in turn; *done once all is out. */
static cn_status pump(struct api_arrow_in *ai, bool *done)
{
    *done = false;
    for (;;) {
        const uint32_t room = ai->cap - ai->len;
        if (ai->pend_pos < ai->pend_len) {
            const uint32_t n = ai->pend_len - ai->pend_pos < room ? ai->pend_len - ai->pend_pos : room;
            if (n == 0) return CN_OK;
            memcpy(ai->out + ai->len, ai->pend + ai->pend_pos, n);
            ai->len += n;
            ai->pend_pos += n;
            continue;
        }
        ai->pend_len = ai->pend_pos = 0;
        if (ai->top == 0) {
            *done = true;
            return CN_OK;
        }
        struct ai_frame *f = frame_of(ai, ai->top - 1);
        if (f->type == F_BYTES) {
            if (f->left == 0) {
                ai->top--;
                continue;
            }
            if (room == 0) return CN_OK;
            const uint32_t n = f->left < room ? (uint32_t)f->left : room;
            memcpy(ai->out + ai->len, f->bytes, n);
            ai->len += n;
            f->bytes += n;
            f->left -= n;
            continue;
        }
        if (f->type == F_DECIMAL) {
            if (room == 0) return CN_OK;
            uint32_t n = 0;
            CN_TRY(val_dec_stream_next(&f->dec, ai->out + ai->len, room, &n));
            ai->len += n;
            if (n < room) ai->top--;
            continue;
        }
        if (f->next == f->items.count) {
            ai->top--;
            continue;
        }
        const uint32_t depth = ai->top;
        if (f->type == F_LIST) {
            CN_TRY(start(ai, (struct ai_at){f->items.node, f->items.arr, f->items.start + f->next++}, depth));
            continue;
        }
        const struct ai_node *n = node_of(ai, f->at.node);
        if (f->type == F_STRUCT) {
            const uint32_t field = *(uint32_t *)vec_get(&ai->orders, n->order + (uint64_t)f->next);
            if (f->key) {
                const char *name = n->schema->children[field]->name != nullptr ? n->schema->children[field]->name : "";
                const uint64_t len = strlen(name);
                pend_leb(ai, len);
                f->key = false;
                CN_TRY(push_bytes(ai, (const uint8_t *)name, len));
                continue;
            }
            f->key = true;
            f->next++;
            CN_TRY(start(ai, (struct ai_at){n->first + field, f->at.arr->children[field], f->at.arr->offset + f->at.i},
                         depth));
            continue;
        }
        const uint32_t entry = *(uint32_t *)vec_get(&f->order, (uint64_t)f->next);
        if (f->key) {
            const uint8_t *key = nullptr;
            uint64_t len = 0;
            CN_TRY(key_of(ai, map_key(ai, &f->items, entry), &key, &len));
            pend_leb(ai, len);
            f->key = false;
            CN_TRY(push_bytes(ai, key, len));
            continue;
        }
        f->key = true;
        f->next++;
        CN_TRY(start(ai, map_value(ai, &f->items, entry), depth));
    }
}

/* The stream */

static uint8_t column_tag(const struct api_arrow_in *ai, const struct ai_node *n)
{
    switch ((enum ai_kind)n->kind) {
    case AI_BOOL: return FMT_TAG_TRUE;
    case AI_INT: return FMT_TAG_INTEGER;
    case AI_HALF:
    case AI_FLOAT: return FMT_TAG_FLOAT;
    case AI_DECIMAL:
    case AI_DECIMAL_TEXT: return FMT_TAG_DECIMAL;
    case AI_TEXT:
    case AI_TEXT_VIEW: return n->tag;
    case AI_FIXED_BYTES: return FMT_TAG_BYTES;
    case AI_UUID: return FMT_TAG_UUID;
    case AI_DATE32:
    case AI_DATE64:
    case AI_DATE_DAYS: return FMT_TAG_DATE;
    case AI_TIME: return FMT_TAG_LOCAL_TIME;
    case AI_TIMESTAMP: return n->zoned ? FMT_TAG_DATETIME : FMT_TAG_LOCAL_DATETIME;
    case AI_DURATION:
    case AI_MONTHS:
    case AI_DAY_TIME:
    case AI_MONTH_DAY_NANO:
    case AI_S_DURATION: return FMT_TAG_DURATION;
    case AI_LIST:
    case AI_LIST_VIEW:
    case AI_FIXED_LIST: return n->tag;
    case AI_VECTOR: return FMT_TAG_VECTOR;
    case AI_MAP:
    case AI_STRUCT: return FMT_TAG_MAP;
    case AI_S_TIME: return FMT_TAG_TIME;
    case AI_S_LDT: return FMT_TAG_LOCAL_DATETIME;
    case AI_S_DT: return FMT_TAG_DATETIME;
    case AI_S_RDF: return FMT_TAG_IRI;
    case AI_RUN_END: return column_tag(ai, node_of(ai, n->first + 1));
    case AI_DICT: return column_tag(ai, node_of(ai, n->values));
    default: return FMT_TAG_NULL;
    }
}

/* A failure record from the reason fail kept. */
static void failure_put(struct api_arrow_in *ai, uint8_t kind)
{
    const uint32_t len = (uint32_t)strlen(ai->reason);
    pend_put(ai, &kind, 1);
    pend_u32(ai, (uint32_t)ai->status);
    pend_u32(ai, kind == IO_ARROW_REJECT ? ai->err_col : 0);
    const uint8_t n[2] = {(uint8_t)len, (uint8_t)(len >> 8)};
    pend_put(ai, n, 2);
    pend_put(ai, ai->reason, len);
    ai->status = CN_OK;
    ai->fatal = false;
}

static void stream_fail(struct api_arrow_in *ai, cn_status code, const char *what, int error)
{
    const char *detail = ai->stream->get_last_error != nullptr ? ai->stream->get_last_error(ai->stream) : nullptr;
    (void)fail(ai, true, code, "the Arrow stream's %s failed (%d)%s%.160s", what, error, detail != nullptr ? ": " : "",
               detail != nullptr ? detail : "");
}

static void array_drop(struct api_arrow_in *ai)
{
    if (ai->array.release != nullptr) ai->array.release(&ai->array);
    ai->array.release = nullptr;
}

/* The stream ends: everything of the caller's is released. */
static void stream_drop(struct api_arrow_in *ai)
{
    array_drop(ai);
    if (ai->schema.release != nullptr) ai->schema.release(&ai->schema);
    ai->schema.release = nullptr;
    if (ai->stream != nullptr && ai->stream->release != nullptr) ai->stream->release(ai->stream);
    if (ai->stream != nullptr) ai->stream->release = nullptr;
}

/* The schema read and its nodes built, the header put. */
static cn_status begin(struct api_arrow_in *ai)
{
    pend_put(ai, IO_ARROW_MAGIC, IO_ARROW_MAGIC_BYTES);
    if (ai->stream->release == nullptr) {
        pend_u32(ai, 0);
        return fail(ai, true, CN_ERR_ARGUMENT, "the Arrow stream of this parameter was read by an earlier execution");
    }
    const int error = ai->stream->get_schema(ai->stream, &ai->schema);
    if (error != 0) {
        ai->schema.release = nullptr;
        pend_u32(ai, 0);
        stream_fail(ai, CN_ERR_IO, "get_schema", error);
        return ai->status;
    }
    void *slot = nullptr;
    CN_TRY(vec_at(ai, &ai->nodes, 0, &slot));
    ai->n_nodes = 1;
    cn_status status = CN_OK;
    if (ai->schema.format == nullptr || strcmp(ai->schema.format, "+s") != 0)
        status = fail(ai, true, CN_ERR_ARROW_SCHEMA, "an Arrow stream of '%.40s', not of struct rows",
                      ai->schema.format != nullptr ? ai->schema.format : "");
    // Each column's nodes are built with col set, for the messages.
    struct ai_node *root = node_of(ai, 0);
    *root = (struct ai_node){.schema = &ai->schema, .kind = AI_STRUCT};
    if (status == CN_OK && (ai->schema.n_children < 0 || (ai->schema.n_children > 0 && ai->schema.children == nullptr)))
        status = fail(ai, true, CN_ERR_ARROW_SCHEMA, "an Arrow schema breaks its layout");
    if (status == CN_OK) {
        root->n_kids = (uint32_t)ai->schema.n_children;
        root->first = 1;
        for (uint32_t k = 0; k < root->n_kids; k++) CN_TRY(vec_at(ai, &ai->nodes, ai->n_nodes++, &slot));
        for (ai->col = 0; status == CN_OK && ai->col < root->n_kids; ai->col++) {
            const struct ArrowSchema *column = ai->schema.children[ai->col];
            const char *name = column->name != nullptr ? column->name : "";
            const size_t len = strlen(name);
            if (len > IO_ARROW_NAME_MAX || base_utf8_check((const uint8_t *)name, len) != len)
                status = fail(ai, true, CN_ERR_ARROW_SCHEMA, "column %u: a name above 1,024 bytes or not UTF-8",
                              ai->col + 1);
            else
                status = node_build(ai, 1 + ai->col, column, 0);
        }
    }
    if (status != CN_OK) {
        if (!ai->fatal) return status;
        pend_u32(ai, 0);
        return status;
    }
    ai->n_cols = node_of(ai, 0)->n_kids;
    pend_u32(ai, ai->n_cols);
    ai->col = 0;
    ai->step = 0;
    return CN_OK;
}

/* The next array; false at the end of the stream. */
static cn_status next_array(struct api_arrow_in *ai, bool *more)
{
    array_drop(ai);
    const int error = ai->stream->get_next(ai->stream, &ai->array);
    if (error != 0) {
        ai->array.release = nullptr;
        stream_fail(ai, CN_ERR_IO, "get_next", error);
        return ai->status;
    }
    *more = ai->array.release != nullptr;
    if (!*more) return CN_OK;
    if (ai->array.length < 0 || ai->array.offset < 0 || ai->array.n_children != ai->n_cols ||
        (ai->n_cols > 0 && ai->array.children == nullptr))
        return fail(ai, true, CN_ERR_IMPORT_CORRUPT, "an Arrow array does not match the stream's schema");
    for (uint32_t k = 0; k < ai->n_cols; k++)
        if (ai->array.children[k] == nullptr || ai->array.children[k]->length < ai->array.offset + ai->array.length)
            return fail(ai, true, CN_ERR_IMPORT_CORRUPT, "an Arrow array of column %u is shorter than its rows", k + 1);
    ai->row = 0;
    return CN_OK;
}

static struct ai_at cell_at(const struct api_arrow_in *ai, uint32_t col)
{
    return (struct ai_at){1 + col, ai->array.children[col], ai->array.offset + ai->row};
}

/* Every cell of the row measured; a failure rejects the row or ends the stream. */
static cn_status row_check(struct api_arrow_in *ai)
{
    for (ai->col = 0; ai->col < ai->n_cols; ai->col++) {
        uint64_t size = 0;
        cn_status status = measure(ai, cell_at(ai, ai->col), 0, &size);
        if (status != CN_OK) {
            ai->err_col = ai->col + 1;
            return status;
        }
    }
    ai->col = 0;
    return CN_OK;
}

/* A cell's head, then its value started: inline with its length, or long with its tag and the length after it. */
static cn_status cell_start(struct api_arrow_in *ai)
{
    uint64_t size = 0;
    const struct ai_at at = cell_at(ai, ai->col);
    CN_TRY(measure(ai, at, 0, &size));
    if (size <= FMT_INLINE_VALUE_MAX) {
        const uint8_t head[3] = {IO_ARROW_INLINE, (uint8_t)size, (uint8_t)(size >> 8)};
        pend_put(ai, head, 3);
        return start(ai, at, 0);
    }
    const uint32_t at_head = ai->pend_len;
    uint8_t head[10] = {IO_ARROW_LONG};
    pend_put(ai, head, sizeof head);
    CN_TRY(start(ai, at, 0));
    // The value's tag moves into the head: the body after it is what the large value holds.
    uint8_t *h = ai->pend + at_head;
    h[1] = h[10];
    const uint64_t body = size - 1;
    for (uint32_t i = 0; i < 8; i++) h[2 + i] = (uint8_t)(body >> (8 * i));
    memmove(h + 10, h + 11, ai->pend_len - at_head - 11);
    ai->pend_len--;
    return CN_OK;
}

static cn_status produce(struct api_arrow_in *ai)
{
    for (;;) {
        bool done = false;
        CN_TRY(pump(ai, &done));
        if (!done) return CN_OK;
        cn_status status = CN_OK;
        switch (ai->phase) {
        case PH_START:
            status = begin(ai);
            ai->phase = status == CN_OK ? PH_HEADER : PH_FINISH;
            break;
        case PH_HEADER: {
            if (ai->col == ai->n_cols) {
                ai->phase = PH_ROWS;
                break;
            }
            const struct ArrowSchema *column = ai->schema.children[ai->col];
            const char *name = column->name != nullptr ? column->name : "";
            if (ai->step == 0) {
                pend_u32(ai, (uint32_t)strlen(name));
                CN_TRY(push_bytes(ai, (const uint8_t *)name, strlen(name)));
                ai->step = 1;
                break;
            }
            const uint8_t tail[2] = {column_tag(ai, node_of(ai, 1 + ai->col)),
                                     (column->flags & ARROW_FLAG_NULLABLE) != 0 ? 0 : IO_COL_NOT_NULL};
            pend_put(ai, tail, 2);
            ai->step = 0;
            ai->col++;
            break;
        }
        case PH_ROWS: {
            if (ai->array.release == nullptr || ai->row == ai->array.length) {
                bool more = false;
                status = next_array(ai, &more);
                if (status == CN_OK && !more) {
                    const uint8_t end = IO_ARROW_END;
                    pend_put(ai, &end, 1);
                    ai->phase = PH_FINISH;
                }
                break;
            }
            status = row_check(ai);
            if (status != CN_OK) break;
            const uint8_t row = IO_ARROW_ROW;
            pend_put(ai, &row, 1);
            ai->phase = PH_CELLS;
            break;
        }
        case PH_CELLS:
            if (ai->col == ai->n_cols) {
                ai->row++;
                ai->phase = PH_ROWS;
                break;
            }
            status = cell_start(ai);
            ai->err_col = ++ai->col;
            break;
        case PH_FINISH:
            stream_drop(ai);
            ai->phase = PH_DONE;
            break;
        default: return CN_OK;
        }
        if (status == CN_OK) continue;
        // Engine errors (memory) fail the read; the stream's and the values' go out as records.
        if (ai->status != status) return status;
        ai->top = 0;
        if (ai->fatal || ai->phase == PH_CELLS) {
            ai->fatal = true;
            failure_put(ai, IO_ARROW_ERROR);
            ai->phase = PH_FINISH;
        } else {
            failure_put(ai, IO_ARROW_REJECT);
            ai->row++;
        }
    }
}

/* The state and the memory it holds, and its stream if it was not read to the end. */
static void state_free(struct api_arrow_in *ai)
{
    struct api_run *run = ai->run;
    stream_drop(ai);
    for (uint64_t i = 0; ai->frames.table.ptr != nullptr && i < (uint64_t)ai->frames.pages * ai->frames.per_page; i++)
        vec_free(ai, &((struct ai_frame *)vec_get(&ai->frames, i))->order);
    vec_free(ai, &ai->frames);
    vec_free(ai, &ai->unions);
    vec_free(ai, &ai->orders);
    vec_free(ai, &ai->nodes);
    mem_slab_put(run->runtime->mem, run->account, (mem_slab){ai});
    run->arrow_in = nullptr;
}

cn_status api_arrow_in_read(struct api_run *run, uint32_t param, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    struct api_arrow_in *ai = run->arrow_in;
    if (ai != nullptr && ai->param != param) {
        // Sources are read one after the other, each to its end.
        state_free(ai);
        ai = nullptr;
    }
    if (ai == nullptr) {
        mem_slab slab = {0};
        CN_TRY(mem_slab_get(run->runtime->mem, run->account, &slab));
        ai = slab.ptr;
        memset(ai, 0, sizeof *ai);
        ai->run = run;
        ai->param = param;
        ai->stream = &API_PARAM(run, param).host.arrow;
        vec_init(&ai->nodes, sizeof(struct ai_node));
        vec_init(&ai->orders, sizeof(uint32_t));
        vec_init(&ai->unions, 128);
        vec_init(&ai->frames, sizeof(struct ai_frame));
        run->arrow_in = ai;
    }
    ai->out = dst;
    ai->cap = cap;
    ai->len = 0;
    cn_status status = produce(ai);
    *n = ai->len;
    return status;
}

void api_arrow_in_close(struct api_run *run)
{
    if (run->arrow_in != nullptr) state_free(run->arrow_in);
    // A stream the run took but never read.
    for (uint32_t i = 0; i < run->n_params; i++)
        if (API_PARAM(run, i).host_kind == API_HOST_ARROW && API_PARAM(run, i).host.arrow.release != nullptr)
            API_PARAM(run, i).host.arrow.release(&API_PARAM(run, i).host.arrow);
}
