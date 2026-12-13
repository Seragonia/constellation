/* The Arrow C stream of a result (11-values-api.md, Arrow). The stream reads the result through the public batch,
 * value reader and lob calls on the consumer's thread; each exported array lives in one slab of the result's account
 * (its buffers, or with HOST only its structs) and holds the stream's state, which holds the result. */
#include "api_stmt.h"
#include "constellation_arrow.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* The kinds of value a column slot holds; each is one Arrow type, and a slot of several is a dense union. A date and a
 * local datetime are two kinds each, in and out of the range of date32 and timestamp[ns]. */
enum ax_kind : uint8_t {
    VK_NULL,
    VK_BOOL,
    VK_INT,
    VK_FLOAT,
    VK_DECIMAL,
    VK_STRING,
    VK_BYTES,
    VK_DATE32,
    VK_DATE64,
    VK_LTIME,
    VK_TIME,
    VK_LDT_NS,
    VK_LDT_WIDE,
    VK_DT,
    VK_DURATION,
    VK_UUID,
    VK_VECTOR,
    VK_NODE,
    VK_REL,
    VK_PATH,
    VK_LIST,
    VK_SET,
    VK_MAP,
    VK_RDF,
    VK_COUNT,
    VK_NONE = 0xFF
};

static const char *const kind_names[VK_COUNT] = {"null",
                                                 "boolean",
                                                 "int64",
                                                 "float64",
                                                 "decimal",
                                                 "string",
                                                 "bytes",
                                                 "date",
                                                 "date days",
                                                 "local time",
                                                 "time",
                                                 "local datetime",
                                                 "local datetime wide",
                                                 "datetime",
                                                 "duration",
                                                 "uuid",
                                                 "vector",
                                                 "node",
                                                 "relationship",
                                                 "path",
                                                 "list",
                                                 "set",
                                                 "map",
                                                 "rdf term"};

/* Arrow layouts. */
enum ax_layout : uint8_t {
    L_NULL,
    L_BOOL,
    L_FIXED,
    L_VAR32,
    L_VAR64,
    L_STRUCT,
    L_LIST32,
    L_LIST64,
    L_MAP,
    L_FSL,
    L_UNION
};

enum : uint32_t {
    AX_HEADER = 256,       /* the array header at the start of its slab */
    AX_SLOTS_MAX = 2048,   /* observation slots of one schema, in one chunk allocation */
    AX_HOST_PER_FIELD = 2, /* host buffers of one field: offsets or values, and data */
    AX_MESSAGE = 512
};

/* What the first batch showed, merged with the plan's types: the kinds of one slot and the slots of its parts. */
struct ax_slot {
    uint32_t mask;
    uint32_t list_item, set_item, map_value; /* slot indexes, 0 for none yet */
    uint32_t dim;
    uint8_t elem; /* CN_VEC_*, 0 before the first vector */
};

/* A field of the exported tree with its counters: entries, nulls and data bytes of the array being built. */
struct ax_field {
    uint8_t layout;
    uint8_t width; /* L_FIXED bytes */
    uint8_t kind;  /* the value kind it holds, VK_NONE for a member of a struct */
    bool nullable;
    bool reference; /* a REFERENCE column: struct {value, handle, length} */
    uint32_t id;    /* index of its counters */
    uint32_t dim;
    uint32_t n_kids;
    struct ax_field **kids;
    int8_t by_kind[VK_COUNT]; /* L_UNION: the child of each kind, -1 when none */
    const char *format, *name, *metadata;
    uint8_t *buf[3];
};

struct ax_count {
    int64_t len, nulls, bytes;
};

struct ax_state {
    struct api_runtime *runtime;
    mem_runtime *mem;
    mem_account account;
    mem_chunk chunk;
    uint64_t result_slot_handle; /* the result handle, whose reference the state holds */
    cn_result result;
    uint32_t large_values;
    cn_arrow_allocator allocator;
    _Atomic uint32_t refs;      /* the stream, its schemas and its arrays */
    _Atomic uint32_t live;      /* arrays not released */
    _Atomic uint64_t lob_batch; /* the batch whose one lob an unreleased array holds, 0 for none */
    uint32_t credit;
    uint32_t n_cols;
    uint32_t *col_tags, *col_element_tags;
    struct ax_slot *slots;
    uint32_t n_slots;
    struct ax_field **cols;
    struct ax_field **fields; /* by id */
    uint32_t n_fields;
    struct ax_count *counts, *saved, *row_start;
    uint64_t tree_bytes; /* the ArrowArray structs of one array, with their buffer and child pointers */
    bool schema_ready;
    /* the batch being exported */
    cn_batch batch;
    uint32_t batch_rows, cursor;
    bool have_batch, eof;
    /* the walk */
    cn_value_reader reader;
    bool reader_open;
    bool write;
    bool host;         /* the array's buffers are host memory */
    uint32_t col, row; /* the cell being walked */
    int64_t ref_col;   /* REFERENCE: the column of this row read through a lob handle, -1 for none */
    cn_lob ref_lob;
    int failed; /* the errno the stream ended with, 0 while it runs */
    int hint;   /* the errno of the last failure when its status does not say it: EINVAL, ENOMEM */
    cn_status code;
    char message[AX_MESSAGE];
};

/* The header at the start of an exported array's slab. */
struct ax_host {
    void *ptr;
    uint64_t bytes;
};
struct ax_array {
    struct ax_state *state;
    mem_slab slab;
    cn_lob lob;
    uint64_t lob_batch;
    uint32_t n_host;
    struct ax_host *host; /* host buffers to free, at the end of the struct area */
};

static void state_unref(struct ax_state *state);

static cn_status fail(struct ax_state *state, cn_status code, const char *format, ...)
    __attribute__((format(printf, 3, 4)));
static cn_status fail(struct ax_state *state, cn_status code, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(state->message, sizeof state->message, format, args);
    va_end(args);
    state->code = code;
    state->hint = 0;
    return code;
}

static cn_status fail_err(struct ax_state *state, cn_status code, const cn_error *err, const char *what)
{
    const char *message = err != nullptr ? cn_error_message(err) : "";
    return fail(state, code, "%s%s%s", what, message[0] != 0 ? ": " : "", message);
}

static void *chunk_alloc(struct ax_state *state, uint64_t bytes)
{
    void *out = nullptr;
    if (bytes > MEM_CHUNK_ALLOC_MAX) return nullptr;
    if (mem_chunk_alloc(&state->chunk, (uint32_t)(bytes == 0 ? 8 : bytes), 8, &out) != CN_OK) return nullptr;
    memset(out, 0, bytes == 0 ? 8 : bytes);
    return out;
}

static char *chunk_text(struct ax_state *state, const char *text, uint64_t len)
{
    char *out = chunk_alloc(state, len + 1);
    if (out != nullptr) memcpy(out, text, len);
    return out;
}

/* Arrow's metadata of one pair, cn:type=value. */
static const char *metadata(struct ax_state *state, const char *value)
{
    const char *key = "cn:type";
    const int32_t n = 1, key_len = (int32_t)strlen(key), value_len = (int32_t)strlen(value);
    char *out = chunk_alloc(state, 12 + (uint64_t)key_len + (uint64_t)value_len);
    if (out == nullptr) return nullptr;
    memcpy(out, &n, 4);
    memcpy(out + 4, &key_len, 4);
    memcpy(out + 8, key, (size_t)key_len);
    memcpy(out + 8 + key_len, &value_len, 4);
    memcpy(out + 12 + key_len, value, (size_t)value_len);
    return out;
}

/* Kinds */

static bool days_in_date32(int64_t days)
{
    return days >= INT32_MIN && days <= INT32_MAX;
}

static bool ldt_nanos(const cn_value *value, int64_t *out)
{
    int64_t ns = 0;
    return !__builtin_mul_overflow(value->u.temporal.days, 86400000000000ll, &ns) &&
           !__builtin_add_overflow(ns, value->u.temporal.nanos, out);
}

static uint8_t kind_of(const cn_value *value)
{
    switch (value->type) {
    case CN_TYPE_NULL:
    case CN_TYPE_UNBOUND: return VK_NULL;
    case CN_TYPE_BOOL: return VK_BOOL;
    case CN_TYPE_INT64: return VK_INT;
    case CN_TYPE_FLOAT64: return VK_FLOAT;
    case CN_TYPE_DECIMAL: return VK_DECIMAL;
    case CN_TYPE_STRING: return VK_STRING;
    case CN_TYPE_BYTES: return VK_BYTES;
    case CN_TYPE_DATE: return days_in_date32(value->u.temporal.days) ? VK_DATE32 : VK_DATE64;
    case CN_TYPE_LOCAL_TIME: return VK_LTIME;
    case CN_TYPE_TIME: return VK_TIME;
    case CN_TYPE_LOCAL_DATETIME: {
        int64_t ns = 0;
        return ldt_nanos(value, &ns) ? VK_LDT_NS : VK_LDT_WIDE;
    }
    case CN_TYPE_DATETIME: return VK_DT;
    case CN_TYPE_DURATION: return VK_DURATION;
    case CN_TYPE_UUID: return VK_UUID;
    case CN_TYPE_VECTOR: return VK_VECTOR;
    case CN_TYPE_NODE: return VK_NODE;
    case CN_TYPE_RELATIONSHIP: return VK_REL;
    case CN_TYPE_PATH: return VK_PATH;
    case CN_TYPE_LIST: return VK_LIST;
    case CN_TYPE_SET: return VK_SET;
    case CN_TYPE_MAP: return VK_MAP;
    case CN_TYPE_RDF_TERM: return VK_RDF;
    default: return VK_NONE;
    }
}

/* The kinds of a plan type, 0 for any. */
static uint32_t tags_mask(uint32_t tags)
{
    if (tags == PLAN_TYPE_ANY_TAGS) return 0;
    static const struct {
        uint8_t tag, kind;
    } map[] = {{FMT_TAG_NULL, VK_NULL},
               {FMT_TAG_UNBOUND, VK_NULL},
               {FMT_TAG_FALSE, VK_BOOL},
               {FMT_TAG_TRUE, VK_BOOL},
               {FMT_TAG_INTEGER, VK_INT},
               {FMT_TAG_FLOAT, VK_FLOAT},
               {FMT_TAG_STRING, VK_STRING},
               {FMT_TAG_BYTES, VK_BYTES},
               {FMT_TAG_LIST, VK_LIST},
               {FMT_TAG_MAP, VK_MAP},
               {FMT_TAG_NODE, VK_NODE},
               {FMT_TAG_RELATIONSHIP, VK_REL},
               {FMT_TAG_PATH, VK_PATH},
               {FMT_TAG_DATE, VK_DATE32},
               {FMT_TAG_LOCAL_TIME, VK_LTIME},
               {FMT_TAG_TIME, VK_TIME},
               {FMT_TAG_LOCAL_DATETIME, VK_LDT_NS},
               {FMT_TAG_DATETIME, VK_DT},
               {FMT_TAG_DURATION, VK_DURATION},
               {FMT_TAG_DECIMAL, VK_DECIMAL},
               {FMT_TAG_IRI, VK_RDF},
               {FMT_TAG_BLANK_NODE, VK_RDF},
               {FMT_TAG_RDF_LITERAL, VK_RDF},
               {FMT_TAG_UUID, VK_UUID},
               {FMT_TAG_VECTOR, VK_VECTOR},
               {FMT_TAG_SET, VK_SET}};
    uint32_t mask = 0;
    for (uint32_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (tags & 1u << map[i].tag) mask |= 1u << map[i].kind;
    return mask;
}

static uint32_t vec_width(uint8_t elem)
{
    return elem == CN_VEC_F16 ? 2 : elem == CN_VEC_F32 ? 4 : elem == CN_VEC_F64 ? 8 : elem == CN_VEC_I8 ? 1 : 0;
}

/* The walk: values come from the batch's cells, and containers and large scalars from a value reader. */

static cn_status reader_open(struct ax_state *state)
{
    cn_error err;
    if (cn_value_reader_open(state->batch, state->col, state->row, &state->reader, &err) != CN_OK)
        return fail_err(state, cn_error_code(&err), &err, "opening a value reader");
    state->reader_open = true;
    return CN_OK;
}

static void reader_close(struct ax_state *state)
{
    if (state->reader_open) (void)cn_value_reader_close(state->reader);
    state->reader_open = false;
}

static cn_status reader_next(struct ax_state *state, cn_value_event *event, cn_value *value)
{
    cn_error err;
    cn_status status = cn_value_reader_next(state->reader, event, value, &err);
    if (status == CN_EOF) return fail(state, CN_ERR_INTERNAL, "a value ended early");
    if (status != CN_OK) return fail_err(state, status, &err, "reading a value");
    return CN_OK;
}

/* Copies len bytes of the large scalar the reader is at to dst; dst null skips them. */
static cn_status lob_copy(struct ax_state *state, uint8_t *dst, uint64_t len)
{
    cn_lob lob;
    cn_error err;
    cn_status status = cn_value_reader_lob(state->reader, &lob);
    if (status != CN_OK)
        return fail(state, status, "opening a large value of column %u, row %u", state->col, state->row);
    uint64_t done = 0;
    while (status == CN_OK && done < len) {
        uint32_t n = 0, cap = len - done > UINT32_MAX ? UINT32_MAX : (uint32_t)(len - done);
        status = cn_lob_read(lob, done, dst + done, cap, &n, &err);
        if (status == CN_OK && n == 0)
            status = fail(state, CN_ERR_INTERNAL, "a large value ended early");
        else if (status != CN_OK)
            status = fail_err(state, status, &err, "reading a large value");
        done += n;
    }
    (void)cn_lob_close(lob);
    return status;
}

/* A large vector's element kind and dimension, from the head of its encoding. */
static cn_status vector_head(struct ax_state *state, cn_value *value)
{
    uint8_t head[5];
    cn_lob lob;
    cn_error err;
    uint32_t n = 0;
    cn_status status = cn_value_reader_lob(state->reader, &lob);
    if (status != CN_OK) return fail(state, status, "opening a large vector");
    status = cn_lob_read(lob, 0, head, sizeof head, &n, &err);
    (void)cn_lob_close(lob);
    if (status != CN_OK) return fail_err(state, status, &err, "reading a large vector");
    if (n != sizeof head) return fail(state, CN_ERR_INTERNAL, "a large vector without its head");
    value->u.vector.element = head[0];
    memcpy(&value->u.vector.dim, head + 1, 4);
    value->u.vector.data = nullptr;
    return CN_OK;
}

/* Observation of the first batch */

static cn_status slot_new(struct ax_state *state, uint32_t *out)
{
    if (state->n_slots == AX_SLOTS_MAX)
        return fail(state, CN_ERR_ARROW_SCHEMA, "the values nest too deeply for one schema");
    *out = state->n_slots++;
    state->slots[*out] = (struct ax_slot){0};
    return CN_OK;
}

static cn_status observe(struct ax_state *state, uint32_t slot, const cn_value *value);

/* The items of the container the reader just began, up to its end event. */
static cn_status observe_items(struct ax_state *state, uint32_t slot, cn_value_event end)
{
    for (;;) {
        cn_value_event event = 0;
        cn_value value;
        CN_TRY(reader_next(state, &event, &value));
        if (event == end) return CN_OK;
        if (event == CN_VE_MAP_KEY) continue;
        if (event == CN_VE_PATH_NODE || event == CN_VE_PATH_REL) continue;
        CN_TRY(observe(state, slot, &value));
    }
}

static cn_status observe(struct ax_state *state, uint32_t slot, const cn_value *value)
{
    uint8_t kind = kind_of(value);
    if (kind == VK_NONE)
        return fail(state, CN_ERR_ARROW_SCHEMA, "column %u holds a value of a type with no Arrow form (an RDF triple)",
                    state->col);
    state->slots[slot].mask |= 1u << kind;
    uint32_t *part = kind == VK_LIST  ? &state->slots[slot].list_item
                     : kind == VK_SET ? &state->slots[slot].set_item
                     : kind == VK_MAP ? &state->slots[slot].map_value
                                      : nullptr;
    if (part != nullptr) {
        if (*part == 0) {
            uint32_t made = 0;
            CN_TRY(slot_new(state, &made));
            state->slots[slot].list_item = kind == VK_LIST ? made : state->slots[slot].list_item;
            state->slots[slot].set_item = kind == VK_SET ? made : state->slots[slot].set_item;
            state->slots[slot].map_value = kind == VK_MAP ? made : state->slots[slot].map_value;
        }
        uint32_t item = kind == VK_LIST  ? state->slots[slot].list_item
                        : kind == VK_SET ? state->slots[slot].set_item
                                         : state->slots[slot].map_value;
        return observe_items(state, item, kind == VK_MAP ? CN_VE_MAP_END : CN_VE_LIST_END);
    }
    if (kind == VK_PATH) return observe_items(state, slot, CN_VE_PATH_END);
    if (kind == VK_VECTOR && state->slots[slot].elem == 0) {
        cn_value head = *value;
        if (head.flags & CN_VALUE_LARGE) CN_TRY(vector_head(state, &head));
        state->slots[slot].elem = (uint8_t)head.u.vector.element;
        state->slots[slot].dim = head.u.vector.dim;
    }
    return CN_OK;
}

static bool walks_reader(const cn_value *value)
{
    return value->type == CN_TYPE_LIST || value->type == CN_TYPE_SET || value->type == CN_TYPE_MAP ||
           value->type == CN_TYPE_PATH || (value->flags & CN_VALUE_LARGE);
}

/* The value of the current cell, the reader opened at it when walks_reader. */
static cn_status cell_open(struct ax_state *state, cn_value *value)
{
    cn_status status = cn_batch_value(state->batch, state->col, state->row, value);
    if (status != CN_OK) return fail(state, status, "reading column %u, row %u", state->col, state->row);
    if (!walks_reader(value)) return CN_OK;
    CN_TRY(reader_open(state));
    // The reader's first event begins the container or gives the large scalar; a container's type and count come
    // from the cell.
    cn_value_event event = 0;
    cn_value first;
    CN_TRY(reader_next(state, &event, &first));
    if (event == CN_VE_LARGE_SCALAR || event == CN_VE_SCALAR) *value = first;
    return CN_OK;
}

static cn_status cell_close(struct ax_state *state)
{
    if (!state->reader_open) return CN_OK;
    cn_value_event event = 0;
    cn_value value;
    cn_status status = reader_next(state, &event, &value);
    if (status == CN_OK && event != CN_VE_END) status = fail(state, CN_ERR_INTERNAL, "a value did not end");
    reader_close(state);
    return status;
}

static cn_status observe_batch(struct ax_state *state)
{
    for (uint32_t row = 0; row < state->batch_rows; row++)
        for (uint32_t col = 0; col < state->n_cols; col++) {
            cn_value value;
            state->col = col;
            state->row = row;
            cn_status status = cell_open(state, &value);
            if (status == CN_OK) status = observe(state, 1 + col, &value);
            if (status == CN_OK) status = cell_close(state);
            reader_close(state);
            CN_TRY(status);
        }
    return CN_OK;
}

/* The schema's fields */

static struct ax_field *field_new(struct ax_state *state, uint8_t layout, const char *format, const char *name,
                                  uint32_t n_kids)
{
    struct ax_field *field = chunk_alloc(state, sizeof *field);
    if (field == nullptr) return nullptr;
    field->layout = layout;
    field->format = format;
    field->name = name;
    field->kind = VK_NONE;
    field->nullable = true;
    field->n_kids = n_kids;
    field->kids = n_kids != 0 ? chunk_alloc(state, sizeof *field->kids * n_kids) : nullptr;
    if (n_kids != 0 && field->kids == nullptr) return nullptr;
    memset(field->by_kind, -1, sizeof field->by_kind);
    return field;
}

static struct ax_field *fixed(struct ax_state *state, const char *format, const char *name, uint8_t width)
{
    struct ax_field *field = field_new(state, width == 0 ? L_BOOL : L_FIXED, format, name, 0);
    if (field != nullptr) field->width = width;
    return field;
}

static struct ax_field *text(struct ax_state *state, const char *name)
{
    return field_new(state, L_VAR32, "u", name, 0);
}

static struct ax_field *labels_list(struct ax_state *state, const char *name)
{
    struct ax_field *field = field_new(state, L_LIST32, "+l", name, 1);
    if (field != nullptr && (field->kids[0] = text(state, "item")) == nullptr) return nullptr;
    return field;
}

/* A struct of the given members, every one built; null when memory ran out. */
static struct ax_field *record(struct ax_state *state, const char *name, uint32_t n, struct ax_field **members)
{
    struct ax_field *field = field_new(state, L_STRUCT, "+s", name, n);
    if (field == nullptr) return nullptr;
    for (uint32_t i = 0; i < n; i++) {
        if (members[i] == nullptr) return nullptr;
        field->kids[i] = members[i];
    }
    return field;
}

static struct ax_field *slot_field(struct ax_state *state, uint32_t slot, const char *name, bool top);

static struct ax_field *kind_field(struct ax_state *state, uint32_t slot, uint8_t kind, const char *name, bool top)
{
    struct ax_field *field = nullptr;
    const struct ax_slot *s = &state->slots[slot];
    switch ((enum ax_kind)kind) {
    case VK_NULL: field = field_new(state, L_NULL, "n", name, 0); break;
    case VK_BOOL: field = fixed(state, "b", name, 0); break;
    case VK_INT: field = fixed(state, "l", name, 8); break;
    case VK_FLOAT: field = fixed(state, "g", name, 8); break;
    case VK_DECIMAL:
        field = text(state, name);
        if (field != nullptr && (field->metadata = metadata(state, "decimal")) == nullptr) field = nullptr;
        break;
    case VK_STRING:
    case VK_BYTES: {
        const bool string = kind == VK_STRING;
        field = field_new(state, L_VAR64, string ? "U" : "Z",
                          top && state->large_values == CN_ARROW_REFERENCE ? "value" : name, 0);
        if (field != nullptr && top && state->large_values == CN_ARROW_REFERENCE) {
            field->kind = kind;
            struct ax_field *members[] = {field, fixed(state, "L", "handle", 8), fixed(state, "l", "length", 8)};
            field = record(state, name, 3, members);
            if (field != nullptr) field->reference = true;
        }
        break;
    }
    case VK_DATE32: field = fixed(state, "tdD", name, 4); break;
    case VK_DATE64:
        field = fixed(state, "l", name, 8);
        if (field != nullptr && (field->metadata = metadata(state, "date")) == nullptr) field = nullptr;
        break;
    case VK_LTIME: field = fixed(state, "ttn", name, 8); break;
    case VK_TIME: {
        struct ax_field *members[] = {fixed(state, "ttn", "time", 8), fixed(state, "i", "offset_seconds", 4),
                                      text(state, "zone")};
        field = record(state, name, 3, members);
        if (field != nullptr && (field->metadata = metadata(state, "time")) == nullptr) field = nullptr;
        break;
    }
    case VK_LDT_NS: field = fixed(state, "tsn:", name, 8); break;
    case VK_LDT_WIDE: {
        struct ax_field *members[] = {fixed(state, "l", "seconds", 8), fixed(state, "i", "nanos", 4)};
        field = record(state, name, 2, members);
        if (field != nullptr && (field->metadata = metadata(state, "local datetime")) == nullptr) field = nullptr;
        break;
    }
    case VK_DT: {
        struct ax_field *members[] = {fixed(state, "l", "seconds", 8), fixed(state, "i", "nanos", 4),
                                      fixed(state, "i", "offset_seconds", 4), text(state, "zone")};
        field = record(state, name, 4, members);
        if (field != nullptr && (field->metadata = metadata(state, "datetime")) == nullptr) field = nullptr;
        break;
    }
    case VK_DURATION: {
        struct ax_field *members[] = {fixed(state, "l", "months", 8), fixed(state, "l", "days", 8),
                                      fixed(state, "l", "seconds", 8), fixed(state, "i", "nanos", 4)};
        field = record(state, name, 4, members);
        if (field != nullptr && (field->metadata = metadata(state, "duration")) == nullptr) field = nullptr;
        break;
    }
    case VK_UUID:
        field = fixed(state, "w:16", name, 16);
        if (field != nullptr && (field->metadata = metadata(state, "uuid")) == nullptr) field = nullptr;
        break;
    case VK_VECTOR: {
        const uint8_t elem = s->elem != 0 ? s->elem : CN_VEC_F32;
        char format[24];
        snprintf(format, sizeof format, "+w:%u", s->dim);
        field = field_new(state, L_FSL, chunk_text(state, format, strlen(format)), name, 1);
        if (field == nullptr || field->format == nullptr) return nullptr;
        field->dim = s->dim;
        const char *item = elem == CN_VEC_F16 ? "e" : elem == CN_VEC_F32 ? "f" : elem == CN_VEC_F64 ? "g" : "c";
        if ((field->kids[0] = fixed(state, item, "item", (uint8_t)vec_width(elem))) == nullptr) return nullptr;
        field->kids[0]->nullable = false;
        field->kids[0]->kind = elem; /* the element kind, for the copy */
        break;
    }
    case VK_NODE: {
        struct ax_field *members[] = {fixed(state, "L", "graph", 8), fixed(state, "L", "id", 8),
                                      labels_list(state, "labels")};
        field = record(state, name, 3, members);
        break;
    }
    case VK_REL: {
        struct ax_field *members[] = {fixed(state, "L", "graph", 8), fixed(state, "L", "id", 8),
                                      fixed(state, "L", "start", 8), fixed(state, "L", "end", 8), text(state, "type")};
        field = record(state, name, 5, members);
        break;
    }
    case VK_PATH: {
        struct ax_field *members[] = {fixed(state, "L", "graph", 8), fixed(state, "L", "id", 8),
                                      fixed(state, "L", "start", 8), fixed(state, "L", "end", 8),
                                      labels_list(state, "labels"),  text(state, "type")};
        field = field_new(state, L_LIST32, "+l", name, 1);
        if (field != nullptr && (field->kids[0] = record(state, "item", 6, members)) == nullptr) return nullptr;
        break;
    }
    case VK_LIST:
    case VK_SET: {
        const uint32_t item = kind == VK_LIST ? s->list_item : s->set_item;
        field = field_new(state, L_LIST64, "+L", name, 1);
        if (field == nullptr) return nullptr;
        field->kids[0] = item != 0 ? slot_field(state, item, "item", false) : field_new(state, L_NULL, "n", "item", 0);
        if (field->kids[0] == nullptr) return nullptr;
        if (kind == VK_SET && (field->metadata = metadata(state, "set")) == nullptr) return nullptr;
        break;
    }
    case VK_MAP: {
        struct ax_field *members[] = {text(state, "key"), s->map_value != 0
                                                              ? slot_field(state, s->map_value, "value", false)
                                                              : field_new(state, L_NULL, "n", "value", 0)};
        struct ax_field *entries = record(state, "entries", 2, members);
        if (entries == nullptr) return nullptr;
        entries->nullable = false;
        entries->kids[0]->nullable = false;
        field = field_new(state, L_MAP, "+m", name, 1);
        if (field != nullptr) field->kids[0] = entries;
        break;
    }
    case VK_RDF: {
        struct ax_field *members[] = {fixed(state, "C", "kind", 1), text(state, "value"), text(state, "datatype"),
                                      text(state, "lang"), fixed(state, "C", "direction", 1)};
        field = record(state, name, 5, members);
        if (field != nullptr && (field->metadata = metadata(state, "rdf")) == nullptr) field = nullptr;
        break;
    }
    default: return nullptr;
    }
    if (field != nullptr) field->kind = kind;
    return field;
}

/* One kind: its own type; several: a dense union of them and null. */
static struct ax_field *slot_field(struct ax_state *state, uint32_t slot, const char *name, bool top)
{
    const uint32_t mask = state->slots[slot].mask & ~(1u << VK_NULL);
    if (mask == 0) return kind_field(state, slot, VK_NULL, name, top);
    if ((mask & (mask - 1)) == 0) return kind_field(state, slot, (uint8_t)__builtin_ctz(mask), name, top);
    const uint32_t n = (uint32_t)__builtin_popcount(mask) + 1;
    char format[128] = "+ud:";
    struct ax_field *field = field_new(state, L_UNION, nullptr, name, n);
    if (field == nullptr) return nullptr;
    uint32_t i = 0;
    for (uint8_t kind = 0; kind < VK_COUNT; kind++) {
        if (kind != VK_NULL && !(mask & 1u << kind)) continue;
        if ((field->kids[i] = kind_field(state, slot, kind, kind_names[kind], top)) == nullptr) return nullptr;
        field->by_kind[kind] = (int8_t)i;
        snprintf(format + strlen(format), sizeof format - strlen(format), i == 0 ? "%u" : ",%u", i);
        i++;
    }
    field->nullable = false;
    field->kind = VK_NONE;
    field->format = chunk_text(state, format, strlen(format));
    return field->format != nullptr ? field : nullptr;
}

static uint32_t field_buffers(const struct ax_field *field)
{
    switch ((enum ax_layout)field->layout) {
    case L_NULL: return 0;
    case L_STRUCT:
    case L_FSL: return 1;
    case L_VAR32:
    case L_VAR64: return 3;
    default: return 2;
    }
}

/* Numbers the fields and sums the struct bytes of one array. */
static cn_status fields_index(struct ax_state *state, struct ax_field *field, bool count_only)
{
    if (count_only) {
        field->id = state->n_fields++;
        state->tree_bytes += sizeof(struct ArrowArray) + 8ull * (field_buffers(field) + field->n_kids) +
                             AX_HOST_PER_FIELD * sizeof(struct ax_host);
    } else {
        state->fields[field->id] = field;
    }
    for (uint32_t i = 0; i < field->n_kids; i++) CN_TRY(fields_index(state, field->kids[i], count_only));
    return CN_OK;
}

static cn_status column_name(struct ax_state *state, uint32_t col, const char **out)
{
    uint64_t len = 0;
    uint32_t declared = 0, n = 0;
    CN_TRY(cn_result_column(state->result, col, &len, &declared));
    if (len > MEM_CHUNK_ALLOC_MAX - 1) return fail(state, CN_ERR_ARROW_SCHEMA, "column %u has a name too long", col);
    char *name = chunk_alloc(state, len + 1);
    if (name == nullptr) return fail(state, CN_ERR_RESULT_CREDIT, "no memory for the schema");
    for (uint64_t done = 0; done < len; done += n) {
        CN_TRY(cn_result_column_name(state->result, col, done, name + done, (uint32_t)(len - done), &n));
        if (n == 0) break;
    }
    *out = name;
    return CN_OK;
}

static cn_status batch_fetch(struct ax_state *state);

/* The schema, fixed at the first call: the plan's types, and where the plan says any, the types of the first batch. */
static cn_status schema_build(struct ax_state *state)
{
    if (state->schema_ready) return CN_OK;
    if (state->code != CN_OK) return state->code;
    state->slots = chunk_alloc(state, sizeof *state->slots * AX_SLOTS_MAX);
    state->cols = chunk_alloc(state, sizeof *state->cols * (state->n_cols + 1ull));
    if (state->slots == nullptr || state->cols == nullptr)
        return fail(state, CN_ERR_RESULT_CREDIT, "no memory for the schema");
    state->n_slots = 1 + state->n_cols;
    for (uint32_t col = 0; col < state->n_cols; col++) {
        struct ax_slot *slot = &state->slots[1 + col];
        *slot = (struct ax_slot){.mask = tags_mask(state->col_tags[col])};
        if (slot->mask & 1u << VK_LIST && tags_mask(state->col_element_tags[col]) != 0) {
            CN_TRY(slot_new(state, &slot->list_item));
            state->slots[slot->list_item].mask = tags_mask(state->col_element_tags[col]);
        }
    }
    CN_TRY(batch_fetch(state));
    if (state->have_batch) CN_TRY(observe_batch(state));
    for (uint32_t col = 0; col < state->n_cols; col++) {
        const char *name = nullptr;
        CN_TRY(column_name(state, col, &name));
        state->cols[col] = slot_field(state, 1 + col, name, true);
        if (state->cols[col] == nullptr) return fail(state, CN_ERR_RESULT_CREDIT, "no memory for the schema");
    }
    // The record batch: a struct of the columns.
    struct ax_field *root = field_new(state, L_STRUCT, "+s", "", state->n_cols);
    if (root == nullptr) return fail(state, CN_ERR_RESULT_CREDIT, "no memory for the schema");
    for (uint32_t col = 0; col < state->n_cols; col++) root->kids[col] = state->cols[col];
    root->nullable = false;
    state->cols[state->n_cols] = root;
    CN_TRY(fields_index(state, root, true));
    state->fields = chunk_alloc(state, sizeof *state->fields * state->n_fields);
    state->counts = chunk_alloc(state, sizeof *state->counts * state->n_fields);
    state->saved = chunk_alloc(state, sizeof *state->saved * state->n_fields);
    state->row_start = chunk_alloc(state, sizeof *state->row_start * state->n_fields);
    if (state->fields == nullptr || state->counts == nullptr || state->saved == nullptr || state->row_start == nullptr)
        return fail(state, CN_ERR_ARROW_SCHEMA, "%u columns need more than one slab of field state", state->n_cols);
    CN_TRY(fields_index(state, root, false));
    if (AX_HEADER + state->tree_bytes + 64ull * state->n_fields >= MEM_SLAB_BYTES)
        return fail(state, CN_ERR_ARROW_SCHEMA, "%u columns do not fit one Arrow array of one slab", state->n_cols);
    state->schema_ready = true;
    return CN_OK;
}

/* Writing values. In the measuring pass only the counters move; in the writing pass the same calls fill the buffers
 * the counters sized. */

static struct ax_count *count_of(struct ax_state *state, const struct ax_field *field)
{
    return &state->counts[field->id];
}

static void bit_set(uint8_t *bits, int64_t i)
{
    bits[i >> 3] |= (uint8_t)(1u << (i & 7));
}

static cn_status put_null(struct ax_state *state, struct ax_field *field);

/* Opens entry i of field as valid. */
static void valid(struct ax_state *state, struct ax_field *field)
{
    if (state->write && field->layout != L_NULL && field->layout != L_UNION)
        bit_set(field->buf[0], count_of(state, field)->len);
}

/* Ends the entry: the next offset of a var or list layout, and the length. */
static cn_status entry_end(struct ax_state *state, struct ax_field *field, int64_t end)
{
    struct ax_count *count = count_of(state, field);
    if (field->layout == L_VAR32 || field->layout == L_LIST32 || field->layout == L_MAP) {
        if (end > INT32_MAX)
            return fail(state, CN_ERR_ARROW_SCHEMA, "column %u, row %u: more than 2 GiB in one array", state->col,
                        state->row);
        if (state->write) ((int32_t *)(void *)field->buf[1])[count->len + 1] = (int32_t)end;
    } else if (field->layout == L_VAR64 || field->layout == L_LIST64) {
        if (state->write) ((int64_t *)(void *)field->buf[1])[count->len + 1] = end;
    }
    count->len++;
    return CN_OK;
}

static int64_t child_len(struct ax_state *state, const struct ax_field *field)
{
    return count_of(state, field->kids[0])->len;
}

static cn_status put_null(struct ax_state *state, struct ax_field *field)
{
    struct ax_count *count = count_of(state, field);
    if (field->layout == L_UNION) {
        struct ax_field *kid = field->kids[field->by_kind[VK_NULL]];
        if (state->write) {
            ((int8_t *)field->buf[0])[count->len] = field->by_kind[VK_NULL];
            ((int32_t *)(void *)field->buf[1])[count->len] = (int32_t)count_of(state, kid)->len;
        }
        count->len++;
        return put_null(state, kid);
    }
    if (!field->nullable) return fail(state, CN_ERR_INTERNAL, "a null where Arrow has none");
    count->nulls++;
    switch ((enum ax_layout)field->layout) {
    case L_STRUCT:
        for (uint32_t i = 0; i < field->n_kids; i++) {
            const bool nullable = field->kids[i]->nullable;
            field->kids[i]->nullable = true;
            cn_status status = put_null(state, field->kids[i]);
            field->kids[i]->nullable = nullable;
            CN_TRY(status);
        }
        break;
    case L_FSL:
        for (uint32_t i = 0; i < field->dim; i++) CN_TRY(entry_end(state, field->kids[0], 0));
        break;
    default: break;
    }
    const int64_t end = field->layout == L_VAR32 || field->layout == L_VAR64 ? count->bytes
                        : field->layout == L_LIST32 || field->layout == L_LIST64 || field->layout == L_MAP
                            ? child_len(state, field)
                            : 0;
    return entry_end(state, field, end);
}

static cn_status put_fixed(struct ax_state *state, struct ax_field *field, const void *bytes)
{
    valid(state, field);
    if (state->write) {
        if (field->layout == L_BOOL) {
            if (*(const uint8_t *)bytes) bit_set(field->buf[1], count_of(state, field)->len);
        } else {
            memcpy(field->buf[1] + count_of(state, field)->len * field->width, bytes, field->width);
        }
    }
    return entry_end(state, field, 0);
}

static cn_status put_i64(struct ax_state *state, struct ax_field *field, int64_t v)
{
    return put_fixed(state, field, &v);
}

static cn_status put_i32(struct ax_state *state, struct ax_field *field, int32_t v)
{
    return put_fixed(state, field, &v);
}

static cn_status put_u8(struct ax_state *state, struct ax_field *field, uint8_t v)
{
    return put_fixed(state, field, &v);
}

/* A var-size entry of len bytes: from bytes, or from the large scalar the reader is at when bytes is null. */
static cn_status put_var(struct ax_state *state, struct ax_field *field, const void *bytes, uint64_t len)
{
    struct ax_count *count = count_of(state, field);
    valid(state, field);
    if (state->write && len != 0) {
        uint8_t *dst = field->buf[2] + count->bytes;
        if (bytes != nullptr)
            memcpy(dst, bytes, len);
        else
            CN_TRY(lob_copy(state, dst, len));
    }
    count->bytes += (int64_t)len;
    return entry_end(state, field, count->bytes);
}

/* A decimal as its plain text, read in pieces, or from its lob when it is large. */
static cn_status put_decimal(struct ax_state *state, struct ax_field *field, const cn_value *value)
{
    if (value->flags & CN_VALUE_LARGE) {
        cn_lob lob;
        uint64_t len = 0;
        cn_status status = cn_value_reader_lob(state->reader, &lob);
        if (status != CN_OK) return fail(state, status, "opening a large decimal of column %u, row %u", state->col,
                                         state->row);
        status = cn_lob_size(lob, &len);
        (void)cn_lob_close(lob);
        if (status != CN_OK) return fail(state, status, "sizing a large decimal");
        return put_var(state, field, nullptr, len);
    }
    struct ax_count *count = count_of(state, field);
    char piece[256];
    uint64_t len = 0;
    valid(state, field);
    for (uint8_t done = 0; !done;) {
        uint32_t n = 0;
        if (cn_value_text(value, CN_TEXT_PLAIN, len, piece, sizeof piece, &n, &done) != CN_OK)
            return fail(state, CN_ERR_INTERNAL, "column %u, row %u: a decimal without its text", state->col,
                        state->row);
        if (state->write) memcpy(field->buf[2] + count->bytes + len, piece, n);
        len += n;
    }
    count->bytes += (int64_t)len;
    return entry_end(state, field, count->bytes);
}

static cn_status put_value(struct ax_state *state, struct ax_field *field, const cn_value *value);

/* The labels of a node, or the type of a relationship, read through cn_element_open. */
static cn_status put_labels(struct ax_state *state, struct ax_field *field, const cn_value *element, bool one)
{
    cn_value_reader reader;
    cn_error err;
    cn_status status = cn_element_open(state->batch, element, CN_PART_LABELS, nullptr, 0, &reader, &err);
    if (status != CN_OK) return fail_err(state, status, &err, "reading the labels of an element");
    struct ax_field *item = one ? field : field->kids[0];
    bool done = false;
    if (!one) valid(state, field);
    while (status == CN_OK && !done) {
        cn_value_event event = 0;
        cn_value value;
        status = cn_value_reader_next(reader, &event, &value, &err);
        if (status != CN_OK) {
            status =
                fail_err(state, status == CN_EOF ? CN_ERR_INTERNAL : status, &err, "reading the labels of an element");
        } else if (event == CN_VE_SCALAR && value.type == CN_TYPE_STRING) {
            status = put_var(state, item, value.u.bytes.ptr, value.u.bytes.len);
            done = one;
        } else if (event == CN_VE_END) {
            done = true;
        } else if (event != CN_VE_LIST_BEGIN && event != CN_VE_LIST_END) {
            status = fail(state, CN_ERR_INTERNAL, "a label that is not a string");
        }
    }
    (void)cn_value_reader_close(reader);
    CN_TRY(status);
    if (one) return done ? CN_OK : put_null(state, field);
    return entry_end(state, field, child_len(state, field));
}

/* A path step: a node or a relationship in the unified step struct. */
static cn_status put_step(struct ax_state *state, struct ax_field *step, const cn_value *value)
{
    const bool node = value->type == CN_TYPE_NODE;
    valid(state, step);
    CN_TRY(put_i64(state, step->kids[0], (int64_t)(node ? value->u.node.graph : value->u.relationship.graph)));
    CN_TRY(put_i64(state, step->kids[1], (int64_t)(node ? value->u.node.id : value->u.relationship.id)));
    if (node) {
        CN_TRY(put_null(state, step->kids[2]));
        CN_TRY(put_null(state, step->kids[3]));
        CN_TRY(put_labels(state, step->kids[4], value, false));
        CN_TRY(put_null(state, step->kids[5]));
    } else {
        CN_TRY(put_i64(state, step->kids[2], (int64_t)value->u.relationship.start));
        CN_TRY(put_i64(state, step->kids[3], (int64_t)value->u.relationship.end));
        CN_TRY(put_null(state, step->kids[4]));
        CN_TRY(put_labels(state, step->kids[5], value, true));
    }
    return entry_end(state, step, 0);
}

/* The items of the container the reader just began, into field's child, up to the end event. */
static cn_status put_items(struct ax_state *state, struct ax_field *field, cn_value_event end)
{
    struct ax_field *item = field->kids[0];
    valid(state, field);
    for (;;) {
        cn_value_event event = 0;
        cn_value value;
        CN_TRY(reader_next(state, &event, &value));
        if (event == end) break;
        if (event == CN_VE_PATH_NODE || event == CN_VE_PATH_REL) {
            CN_TRY(put_step(state, item, &value));
        } else if (event == CN_VE_MAP_KEY) {
            // The entry: its key, then its value at the next event.
            if (value.u.bytes.len > MEM_SLAB_BYTES) {
                fail(state, CN_ERR_ARGUMENT, "column %u, row %u: a map key above one slab", state->col, state->row);
                state->hint = EINVAL;
                return state->code;
            }
            valid(state, item);
            CN_TRY(put_var(state, item->kids[0], value.flags & CN_VALUE_LARGE ? nullptr : value.u.bytes.ptr,
                           value.u.bytes.len));
            CN_TRY(reader_next(state, &event, &value));
            CN_TRY(put_value(state, item->kids[1], &value));
            CN_TRY(entry_end(state, item, 0));
        } else {
            CN_TRY(put_value(state, item, &value));
        }
    }
    return entry_end(state, field, child_len(state, field));
}

static cn_status put_vector(struct ax_state *state, struct ax_field *field, const cn_value *value)
{
    cn_value v = *value;
    struct ax_field *item = field->kids[0];
    if ((v.flags & CN_VALUE_LARGE) && v.u.vector.dim == 0) CN_TRY(vector_head(state, &v));
    if (v.u.vector.element != item->kind || v.u.vector.dim != field->dim)
        return fail(state, CN_ERR_ARROW_SCHEMA, "column %u, row %u: a vector of another element type or dimension",
                    state->col, state->row);
    valid(state, field);
    const uint64_t bytes = (uint64_t)field->dim * item->width;
    struct ax_count *count = count_of(state, item);
    if (state->write && bytes != 0) {
        uint8_t *dst = item->buf[1] + count->len * item->width;
        if (v.u.vector.data != nullptr) {
            memcpy(dst, v.u.vector.data, bytes);
        } else {
            // The large encoding: the element kind, the dimension, then the elements.
            cn_lob lob;
            cn_error err;
            cn_status status = cn_value_reader_lob(state->reader, &lob);
            if (status != CN_OK) return fail(state, status, "opening a large vector");
            for (uint64_t done = 0; status == CN_OK && done < bytes;) {
                uint32_t n = 0;
                status = cn_lob_read(lob, 5 + done, dst + done, (uint32_t)(bytes - done), &n, &err);
                if (status != CN_OK)
                    status = fail_err(state, status, &err, "reading a large vector");
                else if (n == 0)
                    status = fail(state, CN_ERR_INTERNAL, "a large vector ended early");
                done += n;
            }
            (void)cn_lob_close(lob);
            CN_TRY(status);
        }
    }
    count->len += field->dim;
    return entry_end(state, field, 0);
}

static cn_status put_rdf(struct ax_state *state, struct ax_field *field, const cn_value *value)
{
    if (value->flags & CN_VALUE_LARGE)
        return fail(state, CN_ERR_ARROW_SCHEMA, "column %u, row %u: an RDF literal above 1,000 bytes has no Arrow form",
                    state->col, state->row);
    valid(state, field);
    CN_TRY(put_u8(state, field->kids[0], value->u.term.kind));
    CN_TRY(put_var(state, field->kids[1], value->u.term.lexical, value->u.term.lexical_len));
    if (value->u.term.datatype_len != 0)
        CN_TRY(put_var(state, field->kids[2], value->u.term.datatype, value->u.term.datatype_len));
    else
        CN_TRY(put_null(state, field->kids[2]));
    if (value->u.term.lang_len != 0)
        CN_TRY(put_var(state, field->kids[3], value->u.term.lang, value->u.term.lang_len));
    else
        CN_TRY(put_null(state, field->kids[3]));
    CN_TRY(put_u8(state, field->kids[4], value->u.term.direction));
    return entry_end(state, field, 0);
}

static cn_status put_zone(struct ax_state *state, struct ax_field *field, const cn_value *value)
{
    if (value->u.temporal.zone_len == 0) return put_null(state, field);
    return put_var(state, field, value->u.temporal.zone, value->u.temporal.zone_len);
}

static void seconds_of(const cn_value *value, int64_t *seconds, int32_t *nanos)
{
    *seconds = value->u.temporal.days * 86400 + value->u.temporal.nanos / 1000000000;
    *nanos = (int32_t)(value->u.temporal.nanos % 1000000000);
}

/* REFERENCE: a string or bytes column's cell, inline or through a lob handle of the batch. */
static cn_status put_reference(struct ax_state *state, struct ax_field *field, const cn_value *value)
{
    valid(state, field);
    if (state->ref_col == (int64_t)state->col) {
        CN_TRY(put_null(state, field->kids[0]));
        CN_TRY(put_i64(state, field->kids[1], (int64_t)state->ref_lob.v));
    } else {
        CN_TRY(put_var(state, field->kids[0], value->flags & CN_VALUE_LARGE ? nullptr : value->u.bytes.ptr,
                       value->u.bytes.len));
        CN_TRY(put_null(state, field->kids[1]));
    }
    CN_TRY(put_i64(state, field->kids[2], (int64_t)value->u.bytes.len));
    return entry_end(state, field, 0);
}

static cn_status put_value(struct ax_state *state, struct ax_field *field, const cn_value *value)
{
    const uint8_t kind = kind_of(value);
    if (field->layout == L_UNION) {
        const int8_t at = kind == VK_NONE ? -1 : field->by_kind[kind];
        if (at < 0)
            return fail(state, CN_ERR_ARROW_SCHEMA, "column %u, row %u: a %s value outside the column's Arrow types",
                        state->col, state->row, kind == VK_NONE ? "RDF triple" : kind_names[kind]);
        struct ax_count *count = count_of(state, field);
        if (state->write) {
            ((int8_t *)field->buf[0])[count->len] = at;
            ((int32_t *)(void *)field->buf[1])[count->len] = (int32_t)count_of(state, field->kids[at])->len;
        }
        count->len++;
        return put_value(state, field->kids[at], value);
    }
    if (kind == VK_NULL) return put_null(state, field);
    if (kind != field->kind)
        return fail(state, CN_ERR_ARROW_SCHEMA, "column %u, row %u: a %s value outside the column's Arrow type",
                    state->col, state->row, kind == VK_NONE ? "RDF triple" : kind_names[kind]);
    switch ((enum ax_kind)kind) {
    case VK_BOOL: return put_u8(state, field, value->u.boolean != 0);
    case VK_INT: return put_i64(state, field, value->u.i64);
    case VK_FLOAT: return put_fixed(state, field, &value->u.f64);
    case VK_DECIMAL: return put_decimal(state, field, value);
    case VK_STRING:
    case VK_BYTES:
        if (field->reference) return put_reference(state, field, value);
        return put_var(state, field, value->flags & CN_VALUE_LARGE ? nullptr : value->u.bytes.ptr, value->u.bytes.len);
    case VK_DATE32: return put_i32(state, field, (int32_t)value->u.temporal.days);
    case VK_DATE64: return put_i64(state, field, value->u.temporal.days);
    case VK_LTIME: return put_i64(state, field, value->u.temporal.nanos);
    case VK_TIME:
        valid(state, field);
        CN_TRY(put_i64(state, field->kids[0], value->u.temporal.nanos));
        CN_TRY(put_i32(state, field->kids[1], value->u.temporal.offset_seconds));
        CN_TRY(put_zone(state, field->kids[2], value));
        return entry_end(state, field, 0);
    case VK_LDT_NS: {
        int64_t ns = 0;
        (void)ldt_nanos(value, &ns);
        return put_i64(state, field, ns);
    }
    case VK_LDT_WIDE:
    case VK_DT: {
        int64_t seconds = 0;
        int32_t nanos = 0;
        seconds_of(value, &seconds, &nanos);
        valid(state, field);
        CN_TRY(put_i64(state, field->kids[0], seconds));
        CN_TRY(put_i32(state, field->kids[1], nanos));
        if (kind == VK_DT) {
            CN_TRY(put_i32(state, field->kids[2], value->u.temporal.offset_seconds));
            CN_TRY(put_zone(state, field->kids[3], value));
        }
        return entry_end(state, field, 0);
    }
    case VK_DURATION:
        valid(state, field);
        CN_TRY(put_i64(state, field->kids[0], value->u.duration.months));
        CN_TRY(put_i64(state, field->kids[1], value->u.duration.days));
        CN_TRY(put_i64(state, field->kids[2], value->u.duration.seconds));
        CN_TRY(put_i32(state, field->kids[3], value->u.duration.nanos));
        return entry_end(state, field, 0);
    case VK_UUID: return put_fixed(state, field, value->u.uuid);
    case VK_VECTOR: return put_vector(state, field, value);
    case VK_NODE:
        valid(state, field);
        CN_TRY(put_i64(state, field->kids[0], (int64_t)value->u.node.graph));
        CN_TRY(put_i64(state, field->kids[1], (int64_t)value->u.node.id));
        CN_TRY(put_labels(state, field->kids[2], value, false));
        return entry_end(state, field, 0);
    case VK_REL:
        valid(state, field);
        CN_TRY(put_i64(state, field->kids[0], (int64_t)value->u.relationship.graph));
        CN_TRY(put_i64(state, field->kids[1], (int64_t)value->u.relationship.id));
        CN_TRY(put_i64(state, field->kids[2], (int64_t)value->u.relationship.start));
        CN_TRY(put_i64(state, field->kids[3], (int64_t)value->u.relationship.end));
        CN_TRY(put_labels(state, field->kids[4], value, true));
        return entry_end(state, field, 0);
    case VK_PATH: return put_items(state, field, CN_VE_PATH_END);
    case VK_LIST:
    case VK_SET: return put_items(state, field, CN_VE_LIST_END);
    case VK_MAP: return put_items(state, field, CN_VE_MAP_END);
    case VK_RDF: return put_rdf(state, field, value);
    default: return fail(state, CN_ERR_INTERNAL, "no Arrow writer for this value");
    }
}

/* Sizes */

static uint64_t align8(uint64_t n)
{
    return (n + 7) & ~7ull;
}

/* The bytes of buffer b of field at count. */
static uint64_t buffer_bytes(const struct ax_field *field, const struct ax_count *count, uint32_t b)
{
    const uint64_t len = (uint64_t)count->len;
    switch ((enum ax_layout)field->layout) {
    case L_NULL: return 0;
    case L_UNION: return b == 0 ? len : len * 4;
    case L_BOOL: return (len + 7) / 8;
    case L_FIXED: return b == 0 ? (len + 7) / 8 : len * field->width;
    case L_STRUCT:
    case L_FSL: return (len + 7) / 8;
    case L_VAR32: return b == 0 ? (len + 7) / 8 : b == 1 ? (len + 1) * 4 : (uint64_t)count->bytes;
    case L_VAR64: return b == 0 ? (len + 7) / 8 : b == 1 ? (len + 1) * 8 : (uint64_t)count->bytes;
    case L_LIST32:
    case L_MAP: return b == 0 ? (len + 7) / 8 : (len + 1) * 4;
    case L_LIST64: return b == 0 ? (len + 7) / 8 : (len + 1) * 8;
    }
    return 0;
}

static uint64_t buffers_total(const struct ax_state *state)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < state->n_fields; i++) {
        const struct ax_field *field = state->fields[i];
        for (uint32_t b = 0; b < field_buffers(field); b++) total += align8(buffer_bytes(field, &state->counts[i], b));
    }
    return total;
}

/* Batches */

static cn_status batch_drop(struct ax_state *state)
{
    if (state->have_batch) (void)cn_batch_release(state->batch);
    state->have_batch = false;
    return CN_OK;
}

/* The next batch with rows, or eof. */
static cn_status batch_fetch(struct ax_state *state)
{
    while (!state->eof && (!state->have_batch || state->cursor == state->batch_rows)) {
        batch_drop(state);
        cn_error err;
        cn_status status = cn_result_next(state->result, &state->batch, &err);
        if (status == CN_EOF) {
            state->eof = true;
            return CN_OK;
        }
        if (status != CN_OK) return fail_err(state, status, &err, "reading the result");
        state->have_batch = true;
        state->cursor = 0;
        state->batch_rows = 0;
        CN_TRY(cn_batch_rows(state->batch, &state->batch_rows));
    }
    return CN_OK;
}

/* One row into the fields, measured or written. */
static cn_status put_row(struct ax_state *state, uint32_t row)
{
    struct ax_field *root = state->cols[state->n_cols];
    state->row = row;
    valid(state, root);
    for (uint32_t col = 0; col < state->n_cols; col++) {
        cn_value value;
        state->col = col;
        cn_status status = cell_open(state, &value);
        if (status == CN_OK) status = put_value(state, state->cols[col], &value);
        if (status == CN_OK) status = cell_close(state);
        reader_close(state);
        CN_TRY(status);
    }
    return entry_end(state, root, 0);
}

/* The column of row that holds the most bytes, measured alone. */
static uint32_t widest_column(struct ax_state *state)
{
    uint32_t widest = 0;
    uint64_t most = 0;
    for (uint32_t col = 0; col < state->n_cols; col++) {
        uint64_t bytes = 0;
        memcpy(state->saved, state->counts, sizeof *state->counts * state->n_fields);
        const uint64_t before = buffers_total(state);
        cn_value value;
        state->col = col;
        cn_status status = cell_open(state, &value);
        if (status == CN_OK) status = put_value(state, state->cols[col], &value);
        reader_close(state);
        if (status == CN_OK) bytes = buffers_total(state) - before;
        memcpy(state->counts, state->saved, sizeof *state->counts * state->n_fields);
        if (bytes > most) most = bytes, widest = col;
    }
    state->code = CN_OK;
    return widest;
}

/* REFERENCE: the string or bytes column of the row with the longest value, -1 when none. */
static int64_t reference_column(struct ax_state *state, uint32_t row)
{
    int64_t found = -1;
    uint64_t longest = 0;
    for (uint32_t col = 0; col < state->n_cols; col++) {
        cn_value value;
        if (!state->cols[col]->reference || cn_batch_value(state->batch, col, row, &value) != CN_OK) continue;
        if ((value.type == CN_TYPE_STRING || value.type == CN_TYPE_BYTES) && value.u.bytes.len > longest)
            longest = value.u.bytes.len, found = col;
    }
    return found;
}

/* Arrays */

static cn_status slab_take(struct ax_state *state, mem_slab *out)
{
    if (mem_slab_get(state->mem, state->account, out) != CN_OK &&
        (!mem_grant_grow(state->mem, state->account, 1) || mem_slab_get(state->mem, state->account, out) != CN_OK))
        return fail(state, CN_ERR_RESULT_CREDIT, "release earlier batches");
    atomic_fetch_add_explicit(&state->runtime->result_slabs, 1, memory_order_relaxed);
    return CN_OK;
}

static void slab_give(struct ax_state *state, mem_slab slab)
{
    mem_slab_put(state->mem, state->account, slab);
    atomic_fetch_sub_explicit(&state->runtime->result_slabs, 1, memory_order_relaxed);
}

static void array_child_release(struct ArrowArray *array)
{
    array->release = nullptr;
}

/* A batch has one lob: another oversized cell of the batch waits until the array holding it is released. */
static bool lob_held(struct ax_state *state)
{
    return state->batch.v != 0 && atomic_load_explicit(&state->lob_batch, memory_order_acquire) == state->batch.v;
}

static void lob_give(struct ax_state *state, const struct ax_array *header)
{
    (void)cn_lob_close(header->lob);
    uint64_t held = header->lob_batch;
    atomic_compare_exchange_strong_explicit(&state->lob_batch, &held, 0, memory_order_acq_rel, memory_order_acquire);
}

static void array_release(struct ArrowArray *array)
{
    struct ax_array *header = array->private_data;
    struct ax_state *state = header->state;
    for (uint32_t i = 0; i < header->n_host; i++)
        state->allocator.free(state->allocator.ctx, header->host[i].ptr, header->host[i].bytes);
    if (header->lob.v != 0) lob_give(state, header);
    array->release = nullptr;
    slab_give(state, header->slab);
    atomic_fetch_sub_explicit(&state->live, 1, memory_order_acq_rel);
    state_unref(state);
}

/* The ArrowArray of field and its children, laid out at *at in the slab. */
static struct ArrowArray *array_tree(struct ax_state *state, struct ax_field *field, uint8_t **at, bool root)
{
    struct ArrowArray *array = (struct ArrowArray *)(void *)*at;
    *at += sizeof *array;
    const uint32_t n_buffers = field_buffers(field);
    const void **buffers = (const void **)(void *)*at;
    *at += 8ull * n_buffers;
    struct ArrowArray **children = (struct ArrowArray **)(void *)*at;
    *at += 8ull * field->n_kids;
    const struct ax_count *count = count_of(state, field);
    *array = (struct ArrowArray){.length = count->len,
                                 .null_count = field->layout == L_NULL ? count->len : count->nulls,
                                 .n_buffers = n_buffers,
                                 .n_children = field->n_kids,
                                 .buffers = buffers,
                                 .children = field->n_kids != 0 ? children : nullptr,
                                 .release = root ? array_release : array_child_release};
    for (uint32_t b = 0; b < n_buffers; b++) buffers[b] = field->buf[b];
    for (uint32_t i = 0; i < field->n_kids; i++) children[i] = array_tree(state, field->kids[i], at, false);
    return array;
}

/* Builds the array of rows [first, first + rows) of the batch into out. */
static cn_status array_build(struct ax_state *state, uint32_t first, uint32_t rows, mem_slab slab,
                             struct ArrowArray *out)
{
    struct ax_array *header = slab.ptr;
    uint8_t *at = (uint8_t *)slab.ptr + AX_HEADER;
    uint8_t *tree = at;
    at += state->tree_bytes;
    *header = (struct ax_array){
        .state = state,
        .slab = slab,
        .host = (struct ax_host *)(void *)(at - state->n_fields * AX_HOST_PER_FIELD * sizeof(struct ax_host))};
    // Buffers at the measured sizes, from the slab, or with host from the host's allocator.
    for (uint32_t i = 0; i < state->n_fields; i++) {
        struct ax_field *field = state->fields[i];
        for (uint32_t b = 0; b < 3; b++) field->buf[b] = nullptr;
        for (uint32_t b = 0; b < field_buffers(field); b++) {
            const uint64_t bytes = buffer_bytes(field, &state->counts[i], b);
            if (bytes == 0) {
                // Arrow wants a valid pointer for offsets; an empty buffer points at zeroed slab bytes.
                field->buf[b] = at;
                continue;
            }
            if (state->host && b != 0) {
                void *ptr = state->allocator.alloc(state->allocator.ctx, bytes);
                if (ptr == nullptr) {
                    state->row = first;
                    const uint32_t col = widest_column(state);
                    fail(state, CN_ERR_MEMORY_LIMIT, "the host allocator returned null for column %u, row %u", col,
                         first);
                    state->hint = ENOMEM;
                    return state->code;
                }
                header->host[header->n_host].ptr = ptr;
                header->host[header->n_host++].bytes = bytes;
                memset(ptr, 0, bytes);
                field->buf[b] = ptr;
            } else {
                field->buf[b] = at;
                memset(at, 0, align8(bytes));
                at += align8(bytes);
            }
        }
    }
    memcpy(state->saved, state->counts, sizeof *state->counts * state->n_fields);
    memset(state->counts, 0, sizeof *state->counts * state->n_fields);
    state->write = true;
    cn_status status = CN_OK;
    for (uint32_t row = first; status == CN_OK && row < first + rows; row++) status = put_row(state, row);
    state->write = false;
    CN_TRY(status);
    if (memcmp(state->saved, state->counts, sizeof *state->counts * state->n_fields) != 0)
        return fail(state, CN_ERR_INTERNAL, "an array's values changed between their measure and their copy");
    uint8_t *walk = tree;
    struct ArrowArray *root = array_tree(state, state->cols[state->n_cols], &walk, true);
    *out = *root;
    out->private_data = header;
    // The root's children point into the slab; out is the caller's copy of the root.
    return CN_OK;
}

/* Errno of the last failure, as get_next returns it. */
static int errno_of(const struct ax_state *state)
{
    if (state->hint != 0) return state->hint;
    switch (state->code) {
    case CN_ERR_RESULT_CREDIT: return EAGAIN;
    case CN_ERR_BUSY_CONNECTION: return EBUSY;
    case CN_ERR_CANCELLED: return ECANCELED;
    default: return EIO;
    }
}

/* A failure that leaves the stream usable (credit, busy connection), or one that ends it. */
static int stream_error(struct ax_state *state)
{
    const int code = errno_of(state);
    if (code != EAGAIN && code != EBUSY) state->failed = code;
    return code;
}

/* The stream ends at a row of the current batch: the result hands it out again from there. While an array still
 * holds a lob of that batch the batch cannot go back yet, so the caller is asked to release first. */
static int stream_end(struct ax_state *state, uint32_t row)
{
    if (state->have_batch && lob_held(state)) {
        fail(state, CN_ERR_RESULT_CREDIT, "release earlier batches");
        return EAGAIN;
    }
    state->failed = errno_of(state);
    if (state->have_batch) {
        api_batch_resume(state->batch, row);
        batch_drop(state);
    }
    return state->failed;
}

static int stream_get_next(struct ArrowArrayStream *stream, struct ArrowArray *out)
{
    struct ax_state *state = stream->private_data;
    memset(out, 0, sizeof *out);
    if (state->failed != 0) return state->failed;
    state->code = CN_OK;
    state->hint = 0;
    if (schema_build(state) != CN_OK) return stream_error(state);
    if (batch_fetch(state) != CN_OK) return stream_error(state);
    if (state->eof) {
        batch_drop(state);
        return 0;
    }
    if (atomic_load_explicit(&state->live, memory_order_acquire) >= state->credit) {
        fail(state, CN_ERR_RESULT_CREDIT, "release earlier batches");
        return EAGAIN;
    }
    mem_slab slab = {0};
    if (slab_take(state, &slab) != CN_OK) return EAGAIN;
    // Measure rows while their buffers fit the slab beside the header and the structs.
    const uint64_t budget = MEM_SLAB_BYTES - AX_HEADER - state->tree_bytes;
    const uint32_t first = state->cursor;
    uint32_t rows = 0;
    cn_status status = CN_OK;
    memset(state->counts, 0, sizeof *state->counts * state->n_fields);
    state->host = false;
    state->ref_col = -1;
    while (first + rows < state->batch_rows) {
        memcpy(state->row_start, state->counts, sizeof *state->counts * state->n_fields);
        status = put_row(state, first + rows);
        if (status == CN_OK && buffers_total(state) <= budget) {
            rows++;
            continue;
        }
        memcpy(state->counts, state->row_start, sizeof *state->counts * state->n_fields);
        break;
    }
    if (rows == 0 && status == CN_OK) {
        // One row above a slab: by the stream's option for large values.
        const uint32_t row = first;
        if (state->large_values == CN_ARROW_HOST) {
            state->host = true;
            status = put_row(state, row);
            rows = status == CN_OK ? 1 : 0;
        } else if (state->large_values == CN_ARROW_REFERENCE && (state->ref_col = reference_column(state, row)) >= 0) {
            if (lob_held(state)) {
                slab_give(state, slab);
                fail(state, CN_ERR_RESULT_CREDIT, "release earlier batches");
                return EAGAIN;
            }
            status = put_row(state, row);
            if (status == CN_OK && buffers_total(state) <= budget)
                rows = 1;
            else if (status == CN_OK)
                memset(state->counts, 0, sizeof *state->counts * state->n_fields);
        }
        if (status == CN_OK && rows == 0) {
            state->row = row;
            const uint32_t col = widest_column(state);
            status = fail(state, CN_ERR_ARGUMENT, "column %u, row %u: a value above one slab (large_values is ERROR)",
                          col, row);
            state->hint = EINVAL;
        }
    }
    if (rows == 0) {
        slab_give(state, slab);
        return stream_end(state, first);
    }
    if (state->ref_col >= 0) {
        cn_error err;
        if (cn_lob_open(state->batch, (uint32_t)state->ref_col, first, &state->ref_lob, &err) != CN_OK) {
            fail_err(state, cn_error_code(&err), &err, "opening a lob handle");
            slab_give(state, slab);
            return stream_end(state, first);
        }
        atomic_store_explicit(&state->lob_batch, state->batch.v, memory_order_release);
    }
    status = array_build(state, first, rows, slab, out);
    struct ax_array *header = slab.ptr;
    if (state->ref_col >= 0) header->lob = state->ref_lob, header->lob_batch = state->batch.v;
    if (status != CN_OK) {
        for (uint32_t i = 0; i < header->n_host; i++)
            state->allocator.free(state->allocator.ctx, header->host[i].ptr, header->host[i].bytes);
        if (header->lob.v != 0) lob_give(state, header);
        slab_give(state, slab);
        memset(out, 0, sizeof *out);
        return stream_end(state, first);
    }
    atomic_fetch_add_explicit(&state->live, 1, memory_order_acq_rel);
    atomic_fetch_add_explicit(&state->refs, 1, memory_order_acq_rel);
    state->cursor = first + rows;
    if (state->cursor == state->batch_rows) batch_drop(state);
    return 0;
}

/* Schemas */

static void schema_child_release(struct ArrowSchema *schema)
{
    schema->release = nullptr;
}

static void schema_release(struct ArrowSchema *schema)
{
    struct ax_state *state = schema->private_data;
    schema->release = nullptr;
    state_unref(state);
}

static struct ArrowSchema *schema_tree(struct ax_state *state, const struct ax_field *field, bool root)
{
    struct ArrowSchema *schema = chunk_alloc(state, sizeof *schema);
    struct ArrowSchema **children = field->n_kids != 0 ? chunk_alloc(state, 8ull * field->n_kids) : nullptr;
    if (schema == nullptr || (field->n_kids != 0 && children == nullptr)) return nullptr;
    *schema = (struct ArrowSchema){.format = field->format,
                                   .name = field->name,
                                   .metadata = field->metadata,
                                   .flags = (field->nullable ? ARROW_FLAG_NULLABLE : 0) |
                                            (field->layout == L_MAP ? ARROW_FLAG_MAP_KEYS_SORTED : 0),
                                   .n_children = field->n_kids,
                                   .children = children,
                                   .release = root ? schema_release : schema_child_release,
                                   .private_data = state};
    for (uint32_t i = 0; i < field->n_kids; i++)
        if ((children[i] = schema_tree(state, field->kids[i], false)) == nullptr) return nullptr;
    return schema;
}

static int stream_get_schema(struct ArrowArrayStream *stream, struct ArrowSchema *out)
{
    struct ax_state *state = stream->private_data;
    memset(out, 0, sizeof *out);
    if (state->failed != 0) return state->failed;
    state->code = CN_OK;
    state->hint = 0;
    if (schema_build(state) != CN_OK) return stream_error(state);
    struct ArrowSchema *root = schema_tree(state, state->cols[state->n_cols], true);
    if (root == nullptr) {
        fail(state, CN_ERR_RESULT_CREDIT, "no memory for the schema");
        return ENOMEM;
    }
    *out = *root;
    atomic_fetch_add_explicit(&state->refs, 1, memory_order_acq_rel);
    return 0;
}

static const char *stream_last_error(struct ArrowArrayStream *stream)
{
    struct ax_state *state = stream->private_data;
    return state->message[0] != 0 ? state->message : nullptr;
}

static void state_unref(struct ax_state *state)
{
    if (atomic_fetch_sub_explicit(&state->refs, 1, memory_order_acq_rel) != 1) return;
    struct api_runtime *runtime = state->runtime;
    const uint32_t slot = api_slot_of(state->result.v);
    mem_chunk chunk = state->chunk;
    mem_chunk_deinit(&chunk);
    api_release(runtime, slot);
}

static void stream_release(struct ArrowArrayStream *stream)
{
    struct ax_state *state = stream->private_data;
    reader_close(state);
    batch_drop(state);
    stream->release = nullptr;
    state_unref(state);
}

cn_status cn_result_arrow_stream(cn_result handle, const cn_arrow_options *options, struct ArrowArrayStream *out,
                                 cn_error *err)
{
    struct base_error error;
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null");
        return api_error_out(err, &error);
    }
    memset(out, 0, sizeof *out);
    cn_arrow_options opts = {.large_values = CN_ARROW_ERROR};
    if (options != nullptr) {
        if (options->struct_size < offsetof(cn_arrow_options, large_values) + sizeof options->large_values) {
            base_error_set(&error, CN_ERR_ARGUMENT, 0, "options->struct_size is too small");
            return api_error_out(err, &error);
        }
        opts.large_values = options->large_values;
        if (options->struct_size >= offsetof(cn_arrow_options, allocator) + sizeof options->allocator)
            opts.allocator = options->allocator;
    }
    if (opts.large_values > CN_ARROW_HOST) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "large_values is not a CN_ARROW_* value");
        return api_error_out(err, &error);
    }
    if (opts.large_values == CN_ARROW_HOST &&
        (opts.allocator == nullptr || opts.allocator->alloc == nullptr || opts.allocator->free == nullptr)) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "CN_ARROW_HOST needs an allocator with alloc and free");
        return api_error_out(err, &error);
    }
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "a wrong thread called, or no database is open");
        return api_error_out(err, &error);
    }
    status = api_acquire(runtime, handle.v, CN_KIND_RESULT, &object);
    if (status != CN_OK) {
        api_leave();
        base_error_set(&error, status, 0, "the result handle is closed");
        return api_error_out(err, &error);
    }
    // The state keeps this reference on the result until its last array is released.
    struct api_run *run = object;
    mem_chunk chunk = {0};
    void *place = nullptr;
    status = mem_chunk_init(runtime->mem, run->account, &chunk);
    if (status == CN_OK) status = mem_chunk_alloc(&chunk, sizeof(struct ax_state), 16, &place);
    uint32_t *tags = nullptr;
    if (status == CN_OK && run->n_cols != 0) status = mem_chunk_alloc(&chunk, 8u * run->n_cols, 8, (void **)&tags);
    if (status != CN_OK) {
        if (chunk.first != nullptr) mem_chunk_deinit(&chunk);
        api_release(runtime, api_slot_of(handle.v));
        api_leave();
        base_error_set(&error, CN_ERR_RESULT_CREDIT, 0, "no memory for the stream; release earlier batches");
        return api_error_out(err, &error);
    }
    struct ax_state *state = place;
    memset(state, 0, sizeof *state);
    state->runtime = runtime;
    state->mem = runtime->mem;
    state->account = run->account;
    state->result = handle;
    state->large_values = opts.large_values;
    if (opts.allocator != nullptr) state->allocator = *opts.allocator;
    state->credit = run->credit != 0 ? run->credit : api_stmt_credit(run->stmt);
    state->n_cols = run->n_cols;
    state->col_tags = tags;
    state->col_element_tags = tags + run->n_cols;
    for (uint32_t col = 0; col < run->n_cols; col++) {
        tags[col] = API_COL(run, col).tags;
        tags[run->n_cols + col] = API_COL(run, col).element_tags;
    }
    atomic_store_explicit(&state->refs, 1, memory_order_relaxed);
    state->chunk = chunk;
    api_leave();
    *out = (struct ArrowArrayStream){.get_schema = stream_get_schema,
                                     .get_next = stream_get_next,
                                     .get_last_error = stream_last_error,
                                     .release = stream_release,
                                     .private_data = state};
    return api_error_out(err, &error);
}
