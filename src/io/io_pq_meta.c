/* The Parquet footer: the schema's leaves and the column chunks of every row group, checked and spooled to temp. */
#include "io_parquet.h"

#include <string.h>

enum : int32_t {
    REP_REQUIRED = 0,
    REP_OPTIONAL = 1,
    REP_REPEATED = 2,
    LT_STRING = 1,
    LT_MAP = 2,
    LT_LIST = 3,
    LT_ENUM = 4,
    LT_DECIMAL = 5,
    LT_DATE = 6,
    LT_TIME = 7,
    LT_TIMESTAMP = 8,
    LT_INTEGER = 10,
    LT_UNKNOWN = 11,
    LT_JSON = 12,
    LT_BSON = 13,
    LT_UUID = 14,
    LT_FLOAT16 = 15,
    LT_VARIANT = 16,
    LT_GEOMETRY = 17,
    LT_GEOGRAPHY = 18,
};

/* One SchemaElement: the fields that this reader uses, and its place in the tree. */
struct element {
    uint64_t name_off;
    uint32_t name_len;
    int32_t type; /* -1: a group */
    int32_t type_length;
    int32_t repetition;
    int32_t children;
    int32_t converted; /* -1: none */
    int32_t scale;
    int32_t precision;
    int32_t logical; /* LogicalType's field id, 0: none */
    int32_t bits;
    uint32_t end;  /* the element after its subtree */
    uint32_t leaf; /* a primitive's leaf ordinal */
    uint8_t unit;  /* 0xFF: none given */
    bool is_signed;
    bool adjusted;
};

static cn_status source_fetch(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct io_source *src = ctx;
    return src->read_at(src->ctx, off, dst, cap, n);
}

void pq_thrift_open(struct io_reader_state *reader, struct io_thrift_reader *thrift, uint64_t begin, uint64_t end)
{
    io_thrift_reader_init(thrift, &reader->ctx->run, source_fetch, reader->src, begin, end,
                          pq_win(reader, PQ_WIN_THRIFT), PQ_THRIFT_BYTES);
}

cn_status pq_read_at(const struct pq_bytes *bytes, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    if (bytes->stream != nullptr) return tmp_stream_read_at(bytes->stream, off, dst, cap, n);
    return bytes->src->read_at(bytes->src->ctx, off, dst, cap, n);
}

static cn_status source_exact(struct io_reader_state *reader, uint64_t off, uint8_t *dst, uint32_t len)
{
    for (uint32_t done = 0, got = 0; done < len; done += got) {
        CN_TRY(reader->src->read_at(reader->src->ctx, off + done, dst + done, len - done, &got));
        if (got == 0) return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, off + done, "Parquet file ends early");
    }
    return CN_OK;
}

static cn_status time_unit(struct io_thrift_reader *thrift, struct element *element)
{
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) return CN_OK;
        if (type == IO_THRIFT_STRUCT && id >= 1 && id <= 3) element->unit = (uint8_t)(id - 1);
        CN_TRY(io_thrift_skip(thrift, type));
    }
}

static cn_status logical_params(struct io_thrift_reader *thrift, struct element *element)
{
    int32_t kind = element->logical;
    bool temporal = kind == LT_TIME || kind == LT_TIMESTAMP;
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) return CN_OK;
        if (kind == LT_DECIMAL && id == 1) {
            CN_TRY(io_thrift_i32(thrift, type, &element->scale));
        } else if (kind == LT_DECIMAL && id == 2) {
            CN_TRY(io_thrift_i32(thrift, type, &element->precision));
        } else if (temporal && id == 1) {
            CN_TRY(io_thrift_bool(thrift, type, &element->adjusted));
        } else if (temporal && id == 2 && type == IO_THRIFT_STRUCT) {
            CN_TRY(time_unit(thrift, element));
        } else if (kind == LT_INTEGER && id == 1) {
            CN_TRY(io_thrift_i32(thrift, type, &element->bits));
        } else if (kind == LT_INTEGER && id == 2) {
            CN_TRY(io_thrift_bool(thrift, type, &element->is_signed));
        } else {
            CN_TRY(io_thrift_skip(thrift, type));
        }
    }
}

static cn_status logical_type(struct io_thrift_reader *thrift, struct element *element)
{
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) return CN_OK;
        if (type != IO_THRIFT_STRUCT) {
            CN_TRY(io_thrift_skip(thrift, type));
            continue;
        }
        // A logical type newer than this reader is left out, so the column is read by its converted type, or else by
        // its physical type, as other readers do.
        if (id >= 1 && id <= LT_GEOGRAPHY && id != 9) element->logical = id;
        if (id == LT_DECIMAL || id == LT_TIME || id == LT_TIMESTAMP || id == LT_INTEGER)
            CN_TRY(logical_params(thrift, element));
        else
            CN_TRY(io_thrift_skip(thrift, type));
    }
}

static cn_status schema_element(struct io_thrift_reader *thrift, struct element *element)
{
    *element = (struct element){.type = -1, .converted = -1, .unit = 0xFF};
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) return CN_OK;
        switch (id) {
        case 1: CN_TRY(io_thrift_i32(thrift, type, &element->type)); break;
        case 2: CN_TRY(io_thrift_i32(thrift, type, &element->type_length)); break;
        case 3: CN_TRY(io_thrift_i32(thrift, type, &element->repetition)); break;
        case 4: CN_TRY(io_thrift_binary(thrift, type, &element->name_off, &element->name_len)); break;
        case 5: CN_TRY(io_thrift_i32(thrift, type, &element->children)); break;
        case 6: CN_TRY(io_thrift_i32(thrift, type, &element->converted)); break;
        case 7: CN_TRY(io_thrift_i32(thrift, type, &element->scale)); break;
        case 8: CN_TRY(io_thrift_i32(thrift, type, &element->precision)); break;
        case 10:
            if (type == IO_THRIFT_STRUCT) {
                CN_TRY(logical_type(thrift, element));
                break;
            }
            CN_TRY(io_thrift_skip(thrift, type));
            break;
        default: CN_TRY(io_thrift_skip(thrift, type));
        }
    }
}

/* The converted type's meaning as a logical type, for files that carry only the older annotation. */
static void from_converted(struct element *element)
{
    int32_t converted = element->converted;
    static const uint8_t logical[] = {LT_STRING, LT_MAP,  LT_MAP,  LT_LIST,      LT_ENUM,     LT_DECIMAL,
                                      LT_DATE,   LT_TIME, LT_TIME, LT_TIMESTAMP, LT_TIMESTAMP};
    if (converted < 0) return;
    if (converted <= 10) {
        element->logical = logical[converted];
        element->adjusted = true;
        if (converted >= 7) element->unit = converted % 2 == 1 ? PQ_MILLIS : PQ_MICROS;
    } else if (converted <= 18) {
        element->logical = LT_INTEGER;
        element->is_signed = converted >= 15;
        element->bits = 8 << ((converted - 11) % 4);
    } else if (converted == 19) {
        element->logical = LT_JSON;
    } else if (converted == 20) {
        element->logical = LT_BSON;
    } else if (converted == 21) {
        element->logical = -1; /* INTERVAL, which has no logical type */
    } else {
        element->logical = -2;
    }
}

/* The leaf that a primitive element makes; returns the name of the refused feature when it makes none. */
static const char *classify(struct element *element, struct pq_leaf *leaf)
{
    if (element->logical == 0) from_converted(element);
    if (element->logical == -2) element->logical = 0; /* a converted type newer than this reader */
    int32_t physical = element->type;
    *leaf = (struct pq_leaf){.name_off = element->name_off,
                             .name_len = element->name_len,
                             .type_length = element->type_length,
                             .scale = element->scale,
                             .physical = (uint8_t)physical,
                             .unit = element->unit,
                             .max_def = element->repetition == REP_OPTIONAL ? 1 : 0,
                             .bits = 64,
                             .is_signed = true};
    if (physical < PQ_BOOLEAN || physical > PQ_FIXED) return "unknown Parquet physical type";
    if (physical == PQ_FIXED && element->type_length <= 0) return "Parquet FIXED_LEN_BYTE_ARRAY without a length";
    static const uint8_t plain_tags[] = {FMT_TAG_TRUE,  FMT_TAG_INTEGER, FMT_TAG_INTEGER, FMT_TAG_LOCAL_DATETIME,
                                         FMT_TAG_FLOAT, FMT_TAG_FLOAT,   FMT_TAG_BYTES,   FMT_TAG_BYTES};
    leaf->tag = plain_tags[physical];
    leaf->kind = physical == PQ_INT96 ? PQ_K_INT96 : PQ_K_PLAIN;
    bool bytes = physical == PQ_BYTE_ARRAY;
    bool fits = true;
    switch (element->logical) {
    case 0: break;
    case LT_STRING:
    case LT_ENUM:
    case LT_JSON:
        leaf->kind = PQ_K_STRING;
        leaf->tag = FMT_TAG_STRING;
        fits = bytes;
        break;
    case LT_BSON:
    case LT_GEOMETRY:
    case LT_GEOGRAPHY: /* WKB */
        leaf->kind = PQ_K_BYTES;
        fits = bytes;
        break;
    case LT_DECIMAL:
        leaf->kind = PQ_K_DECIMAL;
        leaf->tag = FMT_TAG_DECIMAL;
        fits = physical == PQ_INT32 || physical == PQ_INT64 || bytes || physical == PQ_FIXED;
        break;
    case LT_DATE:
        leaf->kind = PQ_K_DATE;
        leaf->tag = FMT_TAG_DATE;
        fits = physical == PQ_INT32;
        break;
    case LT_TIME:
        leaf->kind = PQ_K_TIME;
        leaf->tag = element->adjusted ? FMT_TAG_TIME : FMT_TAG_LOCAL_TIME;
        fits = element->unit == PQ_MILLIS ? physical == PQ_INT32 : element->unit <= PQ_NANOS && physical == PQ_INT64;
        break;
    case LT_TIMESTAMP:
        leaf->kind = PQ_K_TIMESTAMP;
        leaf->tag = element->adjusted ? FMT_TAG_DATETIME : FMT_TAG_LOCAL_DATETIME;
        fits = element->unit <= PQ_NANOS && physical == PQ_INT64;
        break;
    case LT_INTEGER:
        leaf->kind = PQ_K_INT;
        leaf->bits = (uint8_t)element->bits;
        leaf->is_signed = element->is_signed;
        fits = (element->bits == 8 || element->bits == 16 || element->bits == 32 || element->bits == 64) &&
               physical == (element->bits == 64 ? PQ_INT64 : PQ_INT32);
        break;
    case LT_UNKNOWN:
        leaf->kind = PQ_K_NULL;
        leaf->tag = FMT_TAG_NULL;
        break;
    case LT_UUID:
        leaf->kind = PQ_K_UUID;
        leaf->tag = FMT_TAG_UUID;
        fits = physical == PQ_FIXED && element->type_length == 16;
        break;
    case LT_FLOAT16:
        leaf->kind = PQ_K_FLOAT16;
        leaf->tag = FMT_TAG_FLOAT;
        fits = physical == PQ_FIXED && element->type_length == 2;
        break;
    case -1:
        leaf->kind = PQ_K_INTERVAL;
        leaf->tag = FMT_TAG_DURATION;
        fits = physical == PQ_FIXED && element->type_length == 12;
        break;
    case LT_MAP:
    case LT_LIST: return "Parquet LIST or MAP annotation on a primitive column";
    case LT_VARIANT: return "Parquet VARIANT annotation on a primitive column";
    default: return "unknown Parquet logical type";
    }
    return fits ? nullptr : "Parquet logical type on a physical type it does not fit";
}
cn_status pq_slot_get(struct io_reader_state *reader, uint32_t leaf, struct pq_slot *out)
{
    union pq_entry entry;
    CN_TRY(pc_array_get(&pq_of(reader)->table, leaf, &entry));
    *out = entry.slot;
    return CN_OK;
}

cn_status pq_slot_put(struct io_reader_state *reader, uint32_t leaf, const struct pq_slot *slot)
{
    union pq_entry entry = {.slot = *slot};
    return pc_array_set(&pq_of(reader)->table, leaf, &entry);
}

cn_status pq_node_get(struct io_reader_state *reader, uint32_t node, struct pq_node *out)
{
    union pq_entry entry;
    CN_TRY(pc_array_get(&pq_of(reader)->table, (uint64_t)pq_of(reader)->n_leaves + node, &entry));
    *out = entry.node;
    return CN_OK;
}

static cn_status pq_node_put(struct io_reader_state *reader, uint32_t node, const struct pq_node *one)
{
    union pq_entry entry = {.node = *one};
    return pc_array_set(&pq_of(reader)->table, (uint64_t)pq_of(reader)->n_leaves + node, &entry);
}

static cn_status name_is(struct io_reader_state *reader, const struct element *element, const char *word, bool *out)
{
    uint32_t len = (uint32_t)strlen(word);
    uint8_t bytes[16];
    *out = false;
    if (element->name_len != len) return CN_OK;
    CN_TRY(source_exact(reader, element->name_off, bytes, len));
    *out = memcmp(bytes, word, len) == 0;
    return CN_OK;
}

enum : uint32_t { NAME_PIECE = 256 };

/* The order of two names in the source, by unsigned bytes, then by length. */
static cn_status names_order(struct io_reader_state *reader, uint64_t a_off, uint64_t a_len, uint64_t b_off,
                             uint64_t b_len, int *order)
{
    uint8_t left[NAME_PIECE];
    uint8_t right[NAME_PIECE];
    uint64_t common = a_len < b_len ? a_len : b_len;
    for (uint64_t done = 0; done < common;) {
        uint32_t want = common - done < NAME_PIECE ? (uint32_t)(common - done) : NAME_PIECE;
        CN_TRY(source_exact(reader, a_off + done, left, want));
        CN_TRY(source_exact(reader, b_off + done, right, want));
        int cmp = memcmp(left, right, want);
        if (cmp != 0) {
            *order = cmp;
            return CN_OK;
        }
        done += want;
    }
    *order = a_len < b_len ? -1 : a_len > b_len;
    return CN_OK;
}

/* A field name must be UTF-8, as a map key must be; a sequence cut by a read is read again whole. */
static cn_status name_utf8(struct io_reader_state *reader, uint64_t off, uint64_t len)
{
    uint8_t buf[NAME_PIECE];
    for (uint64_t done = 0; done < len;) {
        uint32_t want = len - done < NAME_PIECE ? (uint32_t)(len - done) : NAME_PIECE;
        CN_TRY(source_exact(reader, off + done, buf, want));
        uint32_t good = (uint32_t)base_utf8_check(buf, want);
        if (good == want)
            done += want;
        else if (done + want < len && want - good < 4 && good > 0)
            done += good;
        else
            return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, off, "Parquet field name is not UTF-8");
    }
    return CN_OK;
}

/* The two binaries of an unshredded VARIANT group, metadata and value in either order, as two leaves of one column;
 * *plain is false for any other VARIANT, which is read as a nested column. */
static cn_status variant_group(struct io_reader_state *reader, struct pc_array *elems, uint32_t place,
                               const struct element *group, uint32_t first, bool *plain)
{
    uint64_t start = group->name_off;
    *plain = group->children == 2 && group->repetition <= REP_OPTIONAL && group->end == place + 3;
    if (!*plain) return CN_OK;
    struct element parts[2];
    bool meta[2] = {false, false};
    bool value[2] = {false, false};
    for (uint32_t k = 0; k < 2; k++) {
        CN_TRY(pc_array_get(elems, place + 1 + k, &parts[k]));
        CN_TRY(name_is(reader, &parts[k], "metadata", &meta[k]));
        CN_TRY(name_is(reader, &parts[k], "value", &value[k]));
    }
    *plain = ((meta[0] && value[1]) || (meta[1] && value[0])) && parts[0].repetition == REP_REQUIRED &&
             parts[1].repetition == REP_REQUIRED;
    if (!*plain) return CN_OK;
    for (uint32_t k = 0; k < 2; k++) {
        if (parts[k].type != PQ_BYTE_ARRAY)
            return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet VARIANT fields are not binary");
        struct pq_slot slot = {.leaf = {.name_off = group->name_off,
                                        .name_len = group->name_len,
                                        .physical = PQ_BYTE_ARRAY,
                                        .kind = PQ_K_BYTES,
                                        .max_def = group->repetition == REP_OPTIONAL ? 1 : 0,
                                        .node = PQ_NONE,
                                        .span = 2,
                                        .bits = 64,
                                        .is_signed = true,
                                        .tag = FMT_TAG_BYTES,
                                        .nullable = group->repetition == REP_OPTIONAL,
                                        .variant = k == 1    ? PQ_V_SECOND
                                                   : meta[0] ? PQ_V_META_FIRST
                                                             : PQ_V_VALUE_FIRST}};
        CN_TRY(pq_slot_put(reader, first + k, &slot));
    }
    return CN_OK;
}

/* A VARIANT column declared as bytes is read raw. */
static cn_status variant_raw(struct io_reader_state *reader)
{
    const struct io_schema *declared = reader->options->schema;
    const struct io_read_parquet *pstate = pq_of(reader);
    if (declared == nullptr) return CN_OK;
    struct pq_slot slot;
    for (uint32_t leaf = 0, col = 0; leaf < pstate->n_leaves && col < declared->n_columns; leaf += slot.leaf.span) {
        CN_TRY(pq_slot_get(reader, leaf, &slot));
        if (slot.leaf.variant != PQ_V_NONE || slot.leaf.nested) {
            struct io_column column;
            CN_TRY(declared->column(declared->ctx, col, &column));
            slot.leaf.raw = column.tag == FMT_TAG_BYTES || (column.flags & IO_COL_RAW_BYTES) != 0;
            CN_TRY(pq_slot_put(reader, leaf, &slot));
        }
        col++;
    }
    return CN_OK;
}

struct open_group {
    uint32_t index;
    uint32_t left; /* children not yet seen */
};

/* Finds the end of each element's subtree and the leaf ordinal of each primitive, and checks the counts of the tree. */
static cn_status shape(struct io_reader_state *reader, struct pc_array *elems, uint32_t count, uint64_t where,
                       uint32_t *leaves)
{
    struct pc_stack open;
    CN_TRY(pc_stack_open(&open, &reader->ctx->run, sizeof(struct open_group)));
    cn_status status = CN_OK;
    struct open_group top = {0};
    for (uint32_t i = 0; i < count && status == CN_OK; i++) {
        struct element element;
        status = pc_array_get(elems, i, &element);
        if (status == CN_OK && i > 0) {
            status = pc_stack_pop(&open, &top);
            if (status == CN_EOF)
                status =
                    io_source_error(reader, CN_ERR_IMPORT_CORRUPT, where, "Parquet schema has elements after its root");
            top.left--;
            if (status == CN_OK) status = pc_stack_push(&open, &top);
        }
        if (status != CN_OK) break;
        bool group = element.type < 0;
        if ((element.logical == LT_DECIMAL || element.converted == 5) &&
            (element.precision <= 0 || element.scale < 0 || element.scale > element.precision)) {
            status = io_source_error(reader, CN_ERR_IMPORT_CORRUPT, element.name_off,
                                     "invalid Parquet DECIMAL precision or scale");
            break;
        }
        if (group != (element.children > 0) || (i == 0 && !group)) {
            status = io_source_error(reader, CN_ERR_IMPORT_CORRUPT, element.name_off,
                                     "Parquet schema group without fields, or a primitive with fields");
            break;
        }
        if (group) {
            status = pc_stack_push(&open, &(struct open_group){i, (uint32_t)element.children});
            continue;
        }
        element.leaf = (*leaves)++;
        element.end = i + 1;
        status = pc_array_set(elems, i, &element);
        // All groups whose last child this was.
        while (status == CN_OK && (status = pc_stack_pop(&open, &top)) == CN_OK) {
            if (top.left != 0) {
                status = pc_stack_push(&open, &top);
                break;
            }
            struct element done;
            status = pc_array_get(elems, top.index, &done);
            done.end = i + 1;
            if (status == CN_OK) status = pc_array_set(elems, top.index, &done);
        }
        if (status == CN_EOF) status = CN_OK;
    }
    if (status == CN_OK && pc_stack_pop(&open, &top) != CN_EOF)
        status = io_source_error(reader, CN_ERR_IMPORT_CORRUPT, where, "Parquet schema ends inside a group");
    pc_stack_close(&open);
    return status;
}

/* AS_VFIELD: a shredded field or element, which is a VARIANT without metadata; AS_VBIN: a VARIANT's metadata or value
 * binary; AS_TYPED: its typed_value. */
enum : uint8_t { AS_FIELD, AS_ITEM, AS_PAIR, AS_VFIELD, AS_VBIN, AS_TYPED };

/* An element to read as a node: a struct's field, a list's item (required, since its repetition is already taken), or a
 * map's key and value group. slot is the definition level at which its place exists; reps counts the lists above it. */
struct task {
    uint32_t elem;
    uint32_t node;
    uint32_t slot;
    uint32_t parent;
    uint32_t reps;
    uint8_t mode;
};

struct build {
    struct io_reader_state *reader;
    struct pc_array *elems;
    struct pc_stack tasks;
    uint32_t leaves;   /* made so far */
    uint64_t name_off; /* the column's name */
    uint32_t name_len;
};

static cn_status new_nodes(struct io_reader_state *reader, uint32_t n, uint32_t *first)
{
    struct io_read_parquet *pstate = pq_of(reader);
    if (n > UINT32_MAX - 1 - pstate->n_nodes)
        return io_source_error(reader, CN_ERR_IMPORT_LIMIT, 0, "Parquet schema too large");
    *first = pstate->n_nodes;
    pstate->n_nodes += n;
    return CN_OK;
}

static cn_status name_less(struct io_reader_state *reader, const struct pq_node *lhs, const struct pq_node *rhs,
                           bool *less)
{
    int order = 0;
    CN_TRY(names_order(reader, lhs->name_off, lhs->name_len, rhs->name_off, rhs->name_len, &order));
    *less = order < 0;
    return CN_OK;
}

static cn_status swap_nodes(struct io_reader_state *reader, uint32_t lhs_at, uint32_t rhs_at)
{
    struct pq_node lhs;
    struct pq_node rhs;
    CN_TRY(pq_node_get(reader, lhs_at, &lhs));
    CN_TRY(pq_node_get(reader, rhs_at, &rhs));
    CN_TRY(pq_node_put(reader, lhs_at, &rhs));
    return pq_node_put(reader, rhs_at, &lhs);
}

static cn_status sift(struct io_reader_state *reader, uint32_t first, uint32_t root, uint32_t end)
{
    for (;;) {
        uint32_t child = 2 * root + 1;
        if (child >= end) return CN_OK;
        struct pq_node lhs;
        struct pq_node rhs;
        bool less = false;
        if (child + 1 < end) {
            CN_TRY(pq_node_get(reader, first + child, &lhs));
            CN_TRY(pq_node_get(reader, first + child + 1, &rhs));
            CN_TRY(name_less(reader, &lhs, &rhs, &less));
            child += less;
        }
        CN_TRY(pq_node_get(reader, first + root, &lhs));
        CN_TRY(pq_node_get(reader, first + child, &rhs));
        CN_TRY(name_less(reader, &lhs, &rhs, &less));
        if (!less) return CN_OK;
        CN_TRY(swap_nodes(reader, first + root, first + child));
        root = child;
    }
}

/* Puts nodes [first, first + n) in name order: a heapsort in the table, whatever the count. */
static cn_status sort_fields(struct io_reader_state *reader, uint32_t first, uint32_t n)
{
    for (uint32_t start = n / 2; start-- > 0;) CN_TRY(sift(reader, first, start, n));
    for (uint32_t end = n; end > 1; end--) {
        CN_TRY(swap_nodes(reader, first, first + end - 1));
        CN_TRY(sift(reader, first, 0, end - 1));
    }
    return CN_OK;
}

/* The children of element elem as nodes awaiting their tasks; those of a struct are in name order, and each name must
 * be UTF-8 and appear once. */
static cn_status child_block(struct build *bld, const struct element *elt, const struct task *task, uint32_t slot,
                             bool fields, uint8_t mode, struct pq_node *node)
{
    struct io_reader_state *reader = bld->reader;
    uint32_t n = (uint32_t)elt->children;
    uint32_t first = 0;
    CN_TRY(new_nodes(reader, n, &first));
    for (uint32_t k = 0, place = task->elem + 1; k < n; k++) {
        struct element child;
        CN_TRY(pc_array_get(bld->elems, place, &child));
        struct pq_node placeholder = {.name_off = child.name_off, .name_len = child.name_len, .elem = place};
        CN_TRY(pq_node_put(reader, first + k, &placeholder));
        place = child.end;
    }
    if (fields) {
        CN_TRY(sort_fields(reader, first, n));
        struct pq_node prev = {0};
        for (uint32_t k = 0; k < n; k++) {
            struct pq_node field;
            CN_TRY(pq_node_get(reader, first + k, &field));
            CN_TRY(name_utf8(reader, field.name_off, field.name_len));
            int order = 1;
            if (k > 0)
                CN_TRY(names_order(reader, prev.name_off, prev.name_len, field.name_off, field.name_len, &order));
            if (order == 0)
                return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, field.name_off,
                                       "Parquet struct repeats a field name");
            prev = field;
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        struct pq_node field;
        CN_TRY(pq_node_get(reader, first + k, &field));
        CN_TRY(pc_stack_push(&bld->tasks, &(struct task){.elem = field.elem,
                                                         .node = first + k,
                                                         .slot = slot,
                                                         .parent = task->node,
                                                         .reps = task->reps,
                                                         .mode = mode}));
    }
    node->first_child = first;
    node->n_children = n;
    return CN_OK;
}

/* The repeated field of a LIST group is the element itself when it is named "array", or after the list with "_tuple"
 * added. */
static cn_status legacy_element(struct io_reader_state *reader, const struct element *list, const struct element *inner,
                                bool *out)
{
    CN_TRY(name_is(reader, inner, "array", out));
    if (*out || inner->name_len != list->name_len + 6) return CN_OK;
    int order = 1;
    CN_TRY(names_order(reader, inner->name_off, list->name_len, list->name_off, list->name_len, &order));
    uint8_t tail[6];
    CN_TRY(source_exact(reader, inner->name_off + list->name_len, tail, sizeof(tail)));
    *out = order == 0 && memcmp(tail, "_tuple", 6) == 0;
    return CN_OK;
}

static cn_status leaf_node(struct build *bld, struct element *elt, const struct task *task, struct pq_node *node)
{
    struct io_reader_state *reader = bld->reader;
    struct io_read_parquet *pstate = pq_of(reader);
    struct pq_slot slot = {0};
    const char *refused = classify(elt, &slot.leaf);
    if (refused != nullptr) return io_source_error(reader, CN_ERR_UNSUPPORTED, elt->name_off, refused);
    slot.leaf.vbin = task->mode == AS_VBIN;
    if (slot.leaf.vbin && elt->type != PQ_BYTE_ARRAY)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt->name_off, "Parquet VARIANT fields are not binary");
    slot.leaf.name_off = bld->name_off;
    slot.leaf.name_len = bld->name_len;
    slot.leaf.max_def = node->def;
    slot.leaf.max_rep = task->reps;
    slot.leaf.node = task->node;
    slot.leaf.nested = true;
    // The sort key: the row, then for each list the first leaf of the subtree and the item's index, then the leaf.
    uint64_t key = 12 + 12 * (uint64_t)task->reps;
    if (key > pstate->key_max) pstate->key_max = key;
    node->kind = PQ_N_LEAF;
    node->leaf = elt->leaf;
    bld->leaves++;
    return pq_slot_put(reader, elt->leaf, &slot);
}

/* A VARIANT group: its metadata (only for the outermost), value and typed_value as children, in that order. */
static cn_status variant_node(struct build *bld, const struct element *elt, const struct task *task,
                              struct pq_node *node)
{
    struct io_reader_state *reader = bld->reader;
    static const char *const names[3] = {"metadata", "value", "typed_value"};
    uint32_t parts[3] = {PQ_NONE, PQ_NONE, PQ_NONE};
    uint32_t place = task->elem + 1;
    for (int32_t k = 0; k < elt->children; k++) {
        struct element child;
        CN_TRY(pc_array_get(bld->elems, place, &child));
        bool known = false;
        for (uint32_t part = 0; part < 3; part++) {
            bool named = false;
            CN_TRY(name_is(reader, &child, names[part], &named));
            if (named && parts[part] != PQ_NONE)
                return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, child.name_off,
                                       "Parquet VARIANT repeats a field");
            if (named) parts[part] = place;
            known |= named;
        }
        if (!known)
            return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, child.name_off,
                                   "Parquet VARIANT field other than metadata, value and typed_value");
        place = child.end;
    }
    if ((parts[0] != PQ_NONE) != (task->mode != AS_VFIELD))
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt->name_off,
                               parts[0] == PQ_NONE ? "Parquet VARIANT without metadata"
                                                   : "Parquet shredded VARIANT field with its own metadata");
    if (parts[1] == PQ_NONE && parts[2] == PQ_NONE)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt->name_off,
                               "Parquet VARIANT without value or typed_value");
    node->kind = PQ_N_VARIANT;
    for (uint32_t part = 0; part < 3; part++) node->n_children += parts[part] != PQ_NONE;
    CN_TRY(new_nodes(reader, node->n_children, &node->first_child));
    for (uint32_t part = 0, id = node->first_child; part < 3; part++) {
        if (parts[part] == PQ_NONE) continue;
        node->vflags |= (uint8_t)(1U << part);
        CN_TRY(pc_stack_push(&bld->tasks, &(struct task){.elem = parts[part],
                                                         .node = id++,
                                                         .slot = node->def,
                                                         .parent = task->node,
                                                         .reps = task->reps,
                                                         .mode = part < 2 ? AS_VBIN : AS_TYPED}));
    }
    return CN_OK;
}

/* Builds the task's element as its node, and queues its children as tasks. */
static cn_status build_node(struct build *bld, const struct task *task)
{
    struct io_reader_state *reader = bld->reader;
    struct element elt;
    CN_TRY(pc_array_get(bld->elems, task->elem, &elt));
    bool group = elt.type < 0;
    if (group && elt.logical == 0) from_converted(&elt);
    if (elt.repetition < REP_REQUIRED || elt.repetition > REP_REPEATED)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt.name_off, "Parquet repetition unknown");
    int32_t repetition = task->mode == AS_ITEM || task->mode == AS_PAIR ? REP_REQUIRED : elt.repetition;
    uint32_t def = task->slot;
    struct pq_node node = {.name_off = elt.name_off,
                           .name_len = elt.name_len,
                           .elem = task->elem,
                           .parent = task->parent,
                           .def = def,
                           .slot = def,
                           .leaf = PQ_NONE};
    if (task->mode == AS_PAIR || (task->mode == AS_ITEM && group && elt.logical == LT_MAP)) {
        if (!group || elt.children > 2)
            return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt.name_off,
                                   "Parquet MAP entry is not a key and a value");
        node.kind = PQ_N_PAIR;
        CN_TRY(child_block(bld, &elt, task, def, false, AS_FIELD, &node));
    } else if (repetition == REP_REPEATED) {
        // A repeated field outside a LIST annotation is a list of that field.
        node.kind = PQ_N_LIST;
        node.item = def + 1;
        CN_TRY(new_nodes(reader, 1, &node.first_child));
        node.n_children = 1;
        CN_TRY(pc_stack_push(&bld->tasks, &(struct task){.elem = task->elem,
                                                         .node = node.first_child,
                                                         .slot = def + 1,
                                                         .parent = task->node,
                                                         .reps = task->reps + 1,
                                                         .mode = AS_ITEM}));
    } else {
        node.def = def + (repetition == REP_OPTIONAL);
        if (!group) {
            CN_TRY(leaf_node(bld, &elt, task, &node));
        } else if (task->mode == AS_TYPED && elt.logical == LT_VARIANT) {
            return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt.name_off,
                                   "Parquet VARIANT typed_value is a VARIANT");
        } else if (elt.logical == LT_VARIANT || task->mode == AS_VFIELD) {
            CN_TRY(variant_node(bld, &elt, task, &node));
        } else if (task->mode == AS_TYPED && elt.logical == LT_MAP) {
            return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt.name_off, "Parquet VARIANT typed_value is a MAP");
        } else if (elt.logical == LT_LIST || elt.logical == LT_MAP) {
            struct element inner;
            CN_TRY(pc_array_get(bld->elems, task->elem + 1, &inner));
            if (elt.children != 1 || inner.repetition != REP_REPEATED || (elt.logical == LT_MAP && inner.type >= 0))
                return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt.name_off,
                                       "Parquet LIST or MAP without one repeated field");
            node.kind = PQ_N_LIST;
            node.item = node.def + 1;
            struct task item = {.elem = task->elem + 1,
                                .slot = node.item,
                                .parent = task->node,
                                .reps = task->reps + 1,
                                .mode = elt.logical == LT_MAP ? AS_PAIR : AS_ITEM};
            // The backward-compatibility rules: the repeated group wraps the element only when it has one field and is
            // not named as a legacy element.
            if (elt.logical == LT_LIST && inner.type < 0 && inner.children == 1) {
                bool legacy = false;
                CN_TRY(legacy_element(reader, &elt, &inner, &legacy));
                if (!legacy) {
                    item.elem = task->elem + 2;
                    item.mode = AS_FIELD;
                }
            }
            if (task->mode == AS_TYPED) {
                if (item.mode != AS_FIELD)
                    return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, elt.name_off,
                                           "Parquet VARIANT typed_value list is not a 3-level list");
                item.mode = AS_VFIELD;
            }
            CN_TRY(new_nodes(reader, 1, &item.node));
            node.first_child = item.node;
            node.n_children = 1;
            CN_TRY(pc_stack_push(&bld->tasks, &item));
        } else {
            node.kind = PQ_N_STRUCT;
            node.vflags = task->mode == AS_TYPED ? PQ_VF_OBJECT : 0;
            CN_TRY(child_block(bld, &elt, task, node.def, true, task->mode == AS_TYPED ? AS_VFIELD : AS_FIELD, &node));
        }
    }
    return pq_node_put(reader, task->node, &node);
}

struct rank_frame {
    uint32_t node;
    uint32_t next; /* child */
};

/* Ranks the leaves from first in emit order, and sets each node's rank range and which lists are MAPs. */
static cn_status rank(struct io_reader_state *reader, uint32_t top, uint32_t first)
{
    struct pc_stack stack;
    CN_TRY(pc_stack_open(&stack, &reader->ctx->run, sizeof(struct rank_frame)));
    cn_status status = pc_stack_push(&stack, &(struct rank_frame){top, 0});
    uint32_t counter = first;
    struct rank_frame frame;
    while (status == CN_OK && (status = pc_stack_pop(&stack, &frame)) == CN_OK) {
        struct pq_node node;
        status = pq_node_get(reader, frame.node, &node);
        if (status != CN_OK) break;
        if (frame.next == 0) node.first_rank = counter;
        if (node.kind == PQ_N_LEAF) {
            counter++;
        } else if (frame.next < node.n_children) {
            status = pc_stack_push(&stack, &(struct rank_frame){frame.node, frame.next + 1});
            if (status == CN_OK) status = pc_stack_push(&stack, &(struct rank_frame){node.first_child + frame.next, 0});
            if (status == CN_OK && frame.next == 0) status = pq_node_put(reader, frame.node, &node);
            continue;
        } else if (node.kind == PQ_N_LIST) {
            struct pq_node item;
            struct pq_node key = {.kind = PQ_N_LIST};
            status = pq_node_get(reader, node.first_child, &item);
            if (status == CN_OK && item.kind == PQ_N_PAIR) status = pq_node_get(reader, item.first_child, &key);
            struct pq_slot slot = {0};
            if (status == CN_OK && key.kind == PQ_N_LEAF) status = pq_slot_get(reader, key.leaf, &slot);
            node.map = key.kind == PQ_N_LEAF && slot.leaf.kind == PQ_K_STRING;
        }
        node.n_ranks = counter - node.first_rank;
        if (status == CN_OK) status = pq_node_put(reader, frame.node, &node);
    }
    pc_stack_close(&stack);
    return status == CN_EOF ? CN_OK : status;
}

/* A column with lists, maps or structs: its tree of nodes and its leaves from first; *span is their number. */
static cn_status nested_column(struct io_reader_state *reader, struct pc_array *elems, uint32_t place,
                               const struct element *element, uint32_t first, uint32_t *span)
{
    struct build bld = {.reader = reader, .elems = elems, .name_off = element->name_off, .name_len = element->name_len};
    uint32_t top = 0;
    CN_TRY(new_nodes(reader, 1, &top));
    CN_TRY(pc_stack_open(&bld.tasks, &reader->ctx->run, sizeof(struct task)));
    cn_status status = pc_stack_push(&bld.tasks, &(struct task){.elem = place, .node = top, .parent = PQ_NONE});
    struct task task;
    while (status == CN_OK && (status = pc_stack_pop(&bld.tasks, &task)) == CN_OK) status = build_node(&bld, &task);
    pc_stack_close(&bld.tasks);
    if (status != CN_EOF) return status;
    CN_TRY(rank(reader, top, first));
    struct pq_node node;
    struct pq_slot slot;
    CN_TRY(pq_node_get(reader, top, &node));
    CN_TRY(pq_slot_get(reader, first, &slot));
    slot.leaf.span = bld.leaves;
    slot.leaf.top = top;
    slot.leaf.nullable = node.def > 0;
    // A VARIANT holds any type: null stands for "varies".
    slot.leaf.tag = node.kind == PQ_N_VARIANT              ? FMT_TAG_NULL
                    : node.kind == PQ_N_STRUCT || node.map ? FMT_TAG_MAP
                                                           : FMT_TAG_LIST;
    *span = bld.leaves;
    pq_of(reader)->has_nested = true;
    return pq_slot_put(reader, first, &slot);
}

/* Copies the names of struct fields into the table after the nodes, so that a row's maps never read the source. */
static cn_status field_names(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    uint64_t base = (uint64_t)pstate->n_leaves + pstate->n_nodes;
    union pq_entry chunk = {0};
    uint8_t *bytes = (uint8_t *)&chunk;
    uint64_t place = 0;
    uint8_t piece[256];
    for (uint32_t id = 0; id < pstate->n_nodes; id++) {
        struct pq_node node;
        struct pq_node parent;
        CN_TRY(pq_node_get(reader, id, &node));
        if (node.parent == PQ_NONE) continue;
        CN_TRY(pq_node_get(reader, node.parent, &parent));
        if (parent.kind != PQ_N_STRUCT) continue;
        node.name_at = place;
        CN_TRY(pq_node_put(reader, id, &node));
        for (uint32_t done = 0; done < node.name_len;) {
            uint32_t want = node.name_len - done < sizeof(piece) ? node.name_len - done : (uint32_t)sizeof(piece);
            CN_TRY(source_exact(reader, node.name_off + done, piece, want));
            for (uint32_t i = 0; i < want; i++) {
                bytes[place % sizeof(chunk)] = piece[i];
                if (++place % sizeof(chunk) == 0) {
                    CN_TRY(pc_array_set(&pstate->table, base + place / sizeof(chunk) - 1, &chunk));
                    chunk = (union pq_entry){0};
                }
            }
            done += want;
        }
    }
    if (place % sizeof(chunk) != 0) CN_TRY(pc_array_set(&pstate->table, base + place / sizeof(chunk), &chunk));
    return CN_OK;
}

static cn_status spool_schema(struct io_thrift_reader *thrift, struct pc_array *elems, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        struct element element;
        CN_TRY(schema_element(thrift, &element));
        element.end = 0;
        element.leaf = PQ_NONE;
        CN_TRY(pc_array_set(elems, i, &element));
    }
    return CN_OK;
}

static cn_status columns(struct io_reader_state *reader, struct pc_array *elems, uint32_t count)
{
    struct io_read_parquet *pstate = pq_of(reader);
    uint32_t leaf = 0;
    for (uint32_t place = 1; place < count;) {
        struct element element;
        CN_TRY(pc_array_get(elems, place, &element));
        if (++pstate->n_cols > PQ_COLS_MAX)
            return io_source_error(reader, CN_ERR_IMPORT_LIMIT, element.name_off, "more than 65,534 columns");
        bool plain = false;
        if (element.type < 0 && element.logical == LT_VARIANT)
            CN_TRY(variant_group(reader, elems, place, &element, leaf, &plain));
        if (plain) {
            leaf += 2;
        } else if (element.type >= 0 && element.repetition >= REP_REQUIRED && element.repetition <= REP_OPTIONAL) {
            struct pq_slot slot = {0};
            const char *refused = classify(&element, &slot.leaf);
            if (refused != nullptr) return io_source_error(reader, CN_ERR_UNSUPPORTED, element.name_off, refused);
            slot.leaf.node = PQ_NONE;
            slot.leaf.span = 1;
            slot.leaf.nullable = element.repetition == REP_OPTIONAL;
            CN_TRY(pq_slot_put(reader, leaf++, &slot));
        } else {
            uint32_t span = 0;
            CN_TRY(nested_column(reader, elems, place, &element, leaf, &span));
            leaf += span;
        }
        place = element.end;
    }
    return CN_OK;
}

static cn_status schema(struct io_reader_state *reader, struct io_thrift_reader *thrift, uint8_t type)
{
    struct io_read_parquet *pstate = pq_of(reader);
    uint8_t elem_type = 0;
    uint32_t count = 0;
    uint64_t start = io_thrift_pos(thrift);
    CN_TRY(io_thrift_list(thrift, type, &elem_type, &count));
    if (elem_type != IO_THRIFT_STRUCT || count < 2)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet schema without columns");
    // The elements go to a paged array first, because a LIST's layout is known only from its children.
    struct pc_array elems;
    CN_TRY(pc_array_open(&elems, &reader->ctx->run, sizeof(struct element), 0));
    uint32_t leaves = 0;
    cn_status status = spool_schema(thrift, &elems, count);
    if (status == CN_OK) status = shape(reader, &elems, count, start, &leaves);
    if (status == CN_OK && leaves == 0)
        status = io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet schema without columns");
    pstate->n_leaves = leaves;
    if (status == CN_OK) status = columns(reader, &elems, count);
    pc_array_close(&elems);
    CN_TRY(status);
    io_thrift_list_end(thrift);
    if (pstate->has_nested) CN_TRY(field_names(reader));
    return variant_raw(reader);
}

static cn_status column_meta(struct io_reader_state *reader, struct io_thrift_reader *thrift, struct pq_chunk *chunk,
                             const struct pq_leaf *leaf)
{
    int64_t data = -1;
    int64_t dict = 0;
    int64_t length = -1;
    int64_t values = -1;
    int32_t physical = -1;
    int32_t codec = -1;
    uint64_t start = io_thrift_pos(thrift);
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) break;
        switch (id) {
        case 1: CN_TRY(io_thrift_i32(thrift, type, &physical)); break;
        case 4: CN_TRY(io_thrift_i32(thrift, type, &codec)); break;
        case 5: CN_TRY(io_thrift_i64(thrift, type, &values)); break;
        case 7: CN_TRY(io_thrift_i64(thrift, type, &length)); break;
        case 9: CN_TRY(io_thrift_i64(thrift, type, &data)); break;
        case 11: CN_TRY(io_thrift_i64(thrift, type, &dict)); break;
        default: CN_TRY(io_thrift_skip(thrift, type));
        }
    }
    if (physical != leaf->physical || values < 0 || (values > 0 && (data < 4 || length <= 0)))
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet column chunk metadata is inconsistent");
    // Without values there is no page to point to, and writers leave the offsets at 0.
    if (values == 0) {
        *chunk = (struct pq_chunk){.codec = IO_CODEC_NONE};
        return CN_OK;
    }
    if (codec == IO_CODEC_LZO || codec == IO_CODEC_BROTLI)
        return io_source_error(reader, CN_ERR_UNSUPPORTED, start,
                               codec == IO_CODEC_LZO ? "Parquet codec LZO" : "Parquet codec BROTLI");
    if (codec < 0 || codec > IO_CODEC_LZ4_RAW)
        return io_source_error(reader, CN_ERR_UNSUPPORTED, start, "unknown Parquet codec");
    if (codec != IO_CODEC_NONE && codec != IO_CODEC_LZ4_HADOOP && !io_codec_available((uint8_t)codec, true))
        return io_source_error(reader, CN_ERR_UNSUPPORTED, start, "Parquet codec not available in this build");
    // Some writers set the dictionary offset to 0 when there is no dictionary.
    uint64_t first = dict > 3 && dict < data ? (uint64_t)dict : (uint64_t)data;
    *chunk = (struct pq_chunk){
        .start = first, .length = (uint64_t)length, .num_values = (uint64_t)values, .codec = (uint8_t)codec};
    return CN_OK;
}

static cn_status column_chunk(struct io_reader_state *reader, struct io_thrift_reader *thrift, uint32_t leaf)
{
    uint64_t start = io_thrift_pos(thrift);
    bool has_meta = false;
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) break;
        if (id == 1) {
            uint64_t off = 0;
            uint32_t len = 0;
            CN_TRY(io_thrift_binary(thrift, type, &off, &len));
            if (len > 0)
                return io_source_error(reader, CN_ERR_UNSUPPORTED, off,
                                       "Parquet column chunk in another file (file_path)");
        } else if (id == 3 && type == IO_THRIFT_STRUCT) {
            struct pq_slot slot;
            CN_TRY(pq_slot_get(reader, leaf, &slot));
            CN_TRY(column_meta(reader, thrift, &slot.chunk, &slot.leaf));
            CN_TRY(pq_slot_put(reader, leaf, &slot));
            has_meta = true;
        } else if (id == 8 || id == 9) {
            return io_source_error(reader, CN_ERR_UNSUPPORTED, start, "encrypted Parquet column");
        } else {
            CN_TRY(io_thrift_skip(thrift, type));
        }
    }
    if (!has_meta)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet column chunk without metadata");
    return CN_OK;
}

static cn_status row_group(struct io_reader_state *reader, struct io_thrift_reader *thrift, struct tmp_stream *meta,
                           uint64_t *total)
{
    const struct io_read_parquet *pstate = pq_of(reader);
    uint64_t start = io_thrift_pos(thrift);
    int64_t rows = -1;
    bool has_columns = false;
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) break;
        if (id == 1) {
            uint8_t elem_type = 0;
            uint32_t count = 0;
            CN_TRY(io_thrift_list(thrift, type, &elem_type, &count));
            if (elem_type != IO_THRIFT_STRUCT || count != pstate->n_leaves)
                return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start,
                                       "Parquet row group columns differ from the schema");
            for (uint32_t i = 0; i < count; i++) CN_TRY(column_chunk(reader, thrift, i));
            io_thrift_list_end(thrift);
            has_columns = true;
        } else if (id == 3) {
            CN_TRY(io_thrift_i64(thrift, type, &rows));
        } else {
            CN_TRY(io_thrift_skip(thrift, type));
        }
    }
    if (!has_columns || rows < 0)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet row group without columns or rows");
    uint64_t count = (uint64_t)rows;
    if (ckd_add(total, *total, count) || *total > INT64_MAX)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet row counts overflow");
    CN_TRY(tmp_stream_append(meta, (cn_slice){(const uint8_t *)&count, sizeof(count)}));
    for (uint32_t i = 0; i < pstate->n_leaves; i++) {
        struct pq_slot slot;
        CN_TRY(pq_slot_get(reader, i, &slot));
        // A nested leaf has at least one level entry for each row; its rows are counted when it is sorted.
        bool fits = slot.leaf.nested ? slot.chunk.num_values >= count : slot.chunk.num_values == count;
        if (!fits)
            return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start,
                                   "Parquet column chunk values differ from its row group's rows");
        CN_TRY(tmp_stream_append(meta, (cn_slice){(const uint8_t *)&slot.chunk, sizeof(slot.chunk)}));
    }
    return CN_OK;
}

static cn_status file_meta(struct io_reader_state *reader, struct io_thrift_reader *thrift, struct tmp_stream *meta)
{
    struct io_read_parquet *pstate = pq_of(reader);
    uint64_t start = io_thrift_pos(thrift);
    uint64_t total = 0;
    int64_t declared = -1;
    bool groups_seen = false;
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) break;
        // A repeated schema or row-group list would leave meta and the window in disagreement.
        if ((id == 2 && pstate->n_leaves != 0) || (id == 4 && groups_seen))
            return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet footer repeats a field");
        if (id == 2) {
            CN_TRY(schema(reader, thrift, type));
        } else if (id == 3) {
            CN_TRY(io_thrift_i64(thrift, type, &declared));
        } else if (id == 4) {
            if (pstate->n_leaves == 0)
                return io_source_error(reader, CN_ERR_UNSUPPORTED, start,
                                       "Parquet footer lists its row groups before its schema");
            uint8_t elem_type = 0;
            uint32_t count = 0;
            CN_TRY(io_thrift_list(thrift, type, &elem_type, &count));
            if (elem_type != IO_THRIFT_STRUCT)
                return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start, "Parquet row groups are not structs");
            for (uint32_t i = 0; i < count; i++) CN_TRY(row_group(reader, thrift, meta, &total));
            io_thrift_list_end(thrift);
            pstate->n_groups = count;
            groups_seen = true;
        } else if (id == 8) {
            return io_source_error(reader, CN_ERR_UNSUPPORTED, start, "encrypted Parquet file");
        } else {
            CN_TRY(io_thrift_skip(thrift, type));
        }
    }
    if (pstate->n_leaves == 0 || declared < 0 || (uint64_t)declared != total)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, start,
                               "Parquet footer rows differ from its row groups, or it has no schema");
    return CN_OK;
}

cn_status pq_footer(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    uint64_t size = 0;
    CN_TRY(reader->src->size(reader->src->ctx, &size));
    if (size < 12) return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, 0, "not a Parquet file");
    uint8_t head[4];
    uint8_t tail[8];
    CN_TRY(source_exact(reader, 0, head, sizeof(head)));
    CN_TRY(source_exact(reader, size - 8, tail, sizeof(tail)));
    if (memcmp(tail + 4, "PARE", 4) == 0)
        return io_source_error(reader, CN_ERR_UNSUPPORTED, size - 4, "encrypted Parquet file");
    if (memcmp(head, "PAR1", 4) != 0 || memcmp(tail + 4, "PAR1", 4) != 0)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, 0, "not a Parquet file");
    uint64_t footer = base_le32(tail);
    if (footer > size - 12)
        return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, size - 8, "Parquet footer length past the file");
    struct io_thrift_reader thrift;
    pq_thrift_open(reader, &thrift, size - 8 - footer, size - 8);
    struct tmp_stream meta;
    cn_status status = tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, &meta);
    if (status != CN_OK) return status;
    status = file_meta(reader, &thrift, &meta);
    if (status == CN_OK) status = tmp_stream_seal(&meta);
    if (status != CN_OK) {
        tmp_stream_drop(&meta);
        return status;
    }
    tmp_stream_save(&meta, pstate->meta_saved);
    return CN_OK;
}

cn_status pq_group_load(struct io_reader_state *reader, uint64_t group, uint64_t *rows)
{
    struct io_read_parquet *pstate = pq_of(reader);
    uint64_t each = sizeof(uint64_t) + pstate->n_leaves * sizeof(struct pq_chunk);
    struct tmp_stream meta;
    CN_TRY(tmp_stream_load(&reader->ctx->run, pstate->meta_saved, &meta));
    uint64_t off = group * each;
    cn_status status = CN_OK;
    struct pq_slot slot;
    for (uint64_t part = 0; part <= pstate->n_leaves && status == CN_OK; part++) {
        uint8_t *dst = part == 0 ? (uint8_t *)rows : (uint8_t *)&slot.chunk;
        uint32_t len = part == 0 ? sizeof(uint64_t) : sizeof(slot.chunk);
        if (part > 0) status = pq_slot_get(reader, (uint32_t)(part - 1), &slot);
        for (uint32_t done = 0; done < len && status == CN_OK;) {
            uint32_t got = 0;
            status = tmp_stream_read_at(&meta, off, dst + done, len - done, &got);
            if (status == CN_OK && got == 0) status = CN_ERR_CORRUPT_TEMP;
            done += got;
            off += got;
        }
        if (part > 0 && status == CN_OK) status = pq_slot_put(reader, (uint32_t)(part - 1), &slot);
    }
    // Saved again: only its bytes stay, and the cache slab is given back.
    tmp_stream_save(&meta, pstate->meta_saved);
    return status;
}
