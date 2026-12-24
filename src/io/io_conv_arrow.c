/* The Arrow IPC converter: a stream or file is read by position from a seekable source and written in the arrow_c byte
 * form of io_arrow.h. The cells of a row are measured before its first byte is written, so a value that the engine
 * cannot hold becomes a reject record, as in api_arrow_in.c. Every length and offset read from the file is checked
 * against the message body and the source before use; compressed bodies are decoded into temp, one for each batch or
 * dictionary. */
#include "io_conv.h"

#include "io_arrow.h"
#include "io_internal.h"
#include "pc.h"
#include "val.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

enum : uint32_t {
    CV_LANE_BYTES = 8192,
    CV_LANES = 8,
    CV_PIECE_BYTES = 4096,
    CV_REASON_BYTES = 256,
    CV_DEC_TEXT_BYTES = 128,
    CV_SMALL_BYTES = 64,
    CV_NONE = UINT32_MAX,
};
enum : uint64_t { CV_CONTINUATION = 0xFFFFFFFFu, CV_FILE_HEAD = 8, CV_FILE_TAIL = 10 };
/* The IPC RDF term kinds (the engine's CN_RDF_IRI and CN_RDF_BLANK). */
enum : uint64_t { RDF_IRI = 1, RDF_BLANK = 2 };

/* The value kinds of the walk, in the order of api_arrow_in.c: the ones after CV_STRUCT are structs. */
enum cv_kind : uint8_t {
    CV_NULL,
    CV_BOOL,
    CV_INT,
    CV_HALF,
    CV_FLOAT,
    CV_DECIMAL,
    CV_DECIMAL_TEXT,
    CV_TEXT,
    CV_TEXT_VIEW,
    CV_FIXED_BYTES,
    CV_UUID,
    CV_DATE32,
    CV_DATE64,
    CV_DATE_DAYS,
    CV_TIME,
    CV_TIMESTAMP,
    CV_DURATION,
    CV_MONTHS,
    CV_DAY_TIME,
    CV_MONTH_DAY_NANO,
    CV_LIST,
    CV_LIST_VIEW,
    CV_FIXED_LIST,
    CV_VECTOR,
    CV_MAP,
    CV_STRUCT,
    CV_S_TIME,
    CV_S_LDT,
    CV_S_DT,
    CV_S_DURATION,
    CV_S_RDF,
    CV_UNION,
    CV_RUN_END,
    CV_DICT,
};

/* The cn:type values in a field's metadata that the engine reads. */
enum cv_ct : uint8_t {
    CT_NONE,
    CT_DATE,
    CT_DECIMAL,
    CT_UUID,
    CT_SET,
    CT_TIME,
    CT_LDT,
    CT_DT,
    CT_DURATION,
    CT_RDF,
    CT_OTHER
};

/* The format of a struct field, as the struct checks read it. */
enum cv_code : uint8_t { CODE_NONE, CODE_I32, CODE_I64, CODE_U8, CODE_TTN, CODE_UTF8, CODE_UTF8_LARGE };

/* Flatbuffer Type union ids (Schema.fbs). */
enum cv_type_id : uint8_t {
    TY_NONE,
    TY_NULL,
    TY_INT,
    TY_FLOAT,
    TY_BINARY,
    TY_UTF8,
    TY_BOOL,
    TY_DECIMAL,
    TY_DATE,
    TY_TIME,
    TY_TIMESTAMP,
    TY_INTERVAL,
    TY_LIST,
    TY_STRUCT,
    TY_UNION,
    TY_FIXED_BINARY,
    TY_FIXED_LIST,
    TY_MAP,
    TY_DURATION,
    TY_LARGE_BINARY,
    TY_LARGE_UTF8,
    TY_LARGE_LIST,
    TY_RUN_END,
    TY_BINARY_VIEW,
    TY_UTF8_VIEW,
    TY_LIST_VIEW,
    TY_LARGE_LIST_VIEW,
};

struct cv_node {
    uint64_t name; /* the field name's bytes in the source */
    uint64_t name_len;
    int64_t scale;
    int64_t per_second;
    uint32_t first, n_kids;
    uint32_t width;
    uint32_t values; /* CV_DICT: the dictionary's values */
    uint32_t order;  /* CV_STRUCT: its fields in name order, from here in orders */
    uint32_t union_ix;
    uint32_t slot;  /* CV_DICT: its dictionary */
    int32_t offset; /* CV_TIMESTAMP: a fixed offset */
    uint16_t zone;
    uint8_t kind, tag, elem, code, ct;
    bool is_signed, zoned, dense, nullable;
};

struct cv_union {
    int8_t ids[128]; /* type id to child, -1 for none */
};

/* One node's array in one record batch or dictionary: its length, its nulls, and its buffers from buf. */
struct cv_view {
    int64_t length;
    int64_t nulls;
    uint32_t buf, n_bufs;
};

/* A buffer: the len bytes at abs of body (0 is the source, anything else a temp body). */
struct cv_buf {
    uint64_t abs;
    uint64_t len;
    uint32_t body;
};

struct cv_seg {
    uint64_t start, len, vbase;
    uint32_t next, values;
};

struct cv_slot {
    int64_t id;
    uint64_t total;
    uint32_t values, first, last, cur;
};

/* A message: its flatbuffer, its body and where the next message starts. */
struct cv_msg {
    uint64_t header; /* the header table, absolute */
    uint64_t body, body_len, next;
    uint8_t type;
};

/* A record batch's flatbuffer fields. */
struct cv_rb {
    int64_t length;
    uint64_t nodes_at, n_nodes;
    uint64_t bufs_at, n_bufs;
    uint64_t vars_at, n_vars;
    int32_t codec; /* -1: none */
};

struct cv_batch {
    uint64_t next_node, next_buf, next_var;
    uint64_t n_nodes, n_bufs, n_vars, nodes_at, vars_at;
    uint64_t vbase, bbase;
    uint32_t body;
};

struct cv_lane {
    uint64_t abs;
    uint64_t stamp;
    uint32_t body, len;
};

struct cv_cache {
    mem_slab slab;
    struct cv_lane lane[CV_LANES];
    uint64_t clock;
};

/* A text value: its tag and its bytes, in a body or inline in tmp. */
struct cv_text {
    uint64_t abs;
    uint64_t len;
    uint32_t body;
    uint8_t tag;
    bool inl;
    uint8_t tmp[16];
};

/* A value's place: a node, the base of its record's views, and its logical index. */
struct cv_at {
    uint32_t node;
    uint64_t vbase;
    int64_t i;
};

/* A value's encoding in progress: its size, the bytes written, and whether it is a LONG cell. */
struct cv_emit_state {
    uint64_t size, written;
    bool long_cell, first;
};

struct cv_items {
    uint32_t node;
    uint64_t vbase;
    int64_t start, count;
};

struct cv_state {
    struct run_ctx *ctx;
    struct io_source *src;
    struct tmp_stream *out;
    struct io_conv_error *err;
    uint64_t size;
    uint64_t lo, hi; /* the flatbuffer being read: its bounds in the source */
    uint64_t body_at;
    uint64_t views_end, bufs_end, orders_end, unions_end;
    uint64_t ord_top;
    uint32_t n_nodes, n_cols, n_slots, n_segs, n_bodies, top_body;
    bool bad, bad_fatal, has_schema;
    const char *bad_static;
    char reason[CV_REASON_BYTES];
    struct cv_cache body, meta;
    struct pc_array nodes, views, bufs, orders, unions, slots, segs, bodies, ord;
    struct pc_array work, frames;
    uint64_t n_work, n_frames;
    uint8_t cmp_a[CV_PIECE_BYTES];
    uint8_t dec_out[CV_PIECE_BYTES];
};
static_assert(sizeof(struct cv_state) <= MEM_SLAB_BYTES);
static_assert(sizeof(struct tmp_stream) <= PC_ELEM_MAX);

typedef struct cv_state conv;

static cn_status corrupt(conv *c, uint64_t at, const char *why)
{
    c->err->offset = at;
    c->err->reason = why;
    return CN_ERR_IMPORT_CORRUPT;
}

/* A value that the engine cannot hold: writes a reject record for its row. */
static cn_status reject(conv *c, cn_status code, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(c->reason, sizeof c->reason, fmt, args);
    va_end(args);
    c->bad = true;
    c->bad_fatal = false;
    return code;
}

/* A layout from which the row cannot be read: the conversion ends. */
static cn_status fatal_row(conv *c, const char *why)
{
    c->bad = true;
    c->bad_fatal = true;
    c->bad_static = why;
    return CN_ERR_IMPORT_CORRUPT;
}

static cn_status unsupported(conv *c, const char *fmt, ...)
{
    char message[CV_REASON_BYTES];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof message, fmt, args);
    va_end(args);
    c->err->reason = nullptr;
    return base_error_set(c->ctx->error, CN_ERR_UNSUPPORTED, 0, message);
}

static int64_t sign_extend(uint64_t v, uint32_t n)
{
    if (n >= 8) return (int64_t)v;
    const uint64_t bit = (uint64_t)1 << (8 * n - 1);
    return (int64_t)((v ^ bit) - bit);
}

static int64_t int_of(const uint8_t *p, uint32_t width, bool is_signed)
{
    const uint64_t v = base_le_n(p, width);
    return is_signed ? sign_extend(v, width) : (int64_t)v;
}

/* The source and the temp bodies: body 0 is the source, and body k is the temp stream at index k - 1 of c->bodies. */

static cn_status body_get(conv *c, uint32_t body, struct tmp_stream *s)
{
    return pc_array_get(&c->bodies, body - 1, s);
}

static cn_status body_size(conv *c, uint32_t body, uint64_t *size)
{
    if (body == 0) {
        *size = c->size;
        return CN_OK;
    }
    struct tmp_stream s;
    CN_TRY(body_get(c, body, &s));
    *size = s.length;
    return CN_OK;
}

/* Reads n bytes at pos of body into dst; reaching the source's end means that the file is corrupt. */
static cn_status source_read(conv *c, uint32_t body, uint64_t pos, uint8_t *dst, uint32_t n)
{
    uint32_t done = 0;
    while (done < n) {
        uint32_t got = 0;
        cn_status status = CN_OK;
        if (body == 0) {
            status = c->src->read_at(c->src->ctx, pos + done, dst + done, n - done, &got);
        } else {
            struct tmp_stream s;
            CN_TRY(body_get(c, body, &s));
            status = tmp_stream_read_at(&s, pos + done, dst + done, n - done, &got);
            CN_TRY(pc_array_set(&c->bodies, body - 1, &s));
        }
        if (status == CN_EOF || (status == CN_OK && got == 0)) break;
        CN_TRY(status);
        done += got;
    }
    if (done < n) return corrupt(c, pos + done, "a read past the end of the source");
    return CN_OK;
}

static cn_status cache_open(conv *c, struct cv_cache *k)
{
    *k = (struct cv_cache){0};
    return mem_slab_get(c->ctx->runtime, c->ctx->account, &k->slab);
}

static void cache_close(conv *c, struct cv_cache *k)
{
    if (k->slab.ptr != nullptr) mem_slab_put(c->ctx->runtime, c->ctx->account, k->slab);
    k->slab = (mem_slab){0};
}

/* The n bytes at abs of body, in a lane of the cache; the pointer is valid until the next read that takes that lane. */
static cn_status fetch(conv *c, struct cv_cache *k, uint32_t body, uint64_t abs, uint32_t n, const uint8_t **p)
{
    if (n > CV_LANE_BYTES) return CN_ERR_INTERNAL;
    uint8_t *base = k->slab.ptr;
    for (uint32_t i = 0; i < CV_LANES; i++) {
        const struct cv_lane *l = &k->lane[i];
        if (l->len != 0 && l->body == body && abs >= l->abs && abs - l->abs + n <= l->len) {
            k->lane[i].stamp = ++k->clock;
            *p = base + (uint64_t)i * CV_LANE_BYTES + (abs - l->abs);
            return CN_OK;
        }
    }
    uint64_t size = 0;
    CN_TRY(body_size(c, body, &size));
    if (abs > size || n > size - abs) return corrupt(c, abs, "a read past the end of the source");
    uint32_t pick = 0;
    for (uint32_t i = 0; i < CV_LANES; i++) {
        if (k->lane[i].len == 0) {
            pick = i;
            break;
        }
        if (k->lane[i].stamp < k->lane[pick].stamp) pick = i;
    }
    const uint64_t left = size - abs;
    const uint32_t want = left < CV_LANE_BYTES ? (uint32_t)left : CV_LANE_BYTES;
    uint8_t *dst = base + (uint64_t)pick * CV_LANE_BYTES;
    k->lane[pick].len = 0;
    CN_TRY(source_read(c, body, abs, dst, want));
    k->lane[pick] = (struct cv_lane){.abs = abs, .stamp = ++k->clock, .body = body, .len = want};
    *p = dst;
    return CN_OK;
}

/* Reads from the source's metadata; flatbuffer offsets are checked against the message bounds first. */
static cn_status fb_bytes(conv *c, uint64_t at, uint32_t n, const uint8_t **p)
{
    if (at < c->lo || at > c->hi || n > c->hi - at) return corrupt(c, at, "a flatbuffer offset past its message");
    return fetch(c, &c->meta, 0, at, n, p);
}

static cn_status fb_u32(conv *c, uint64_t at, uint32_t *v)
{
    const uint8_t *p = nullptr;
    CN_TRY(fb_bytes(c, at, 4, &p));
    *v = (uint32_t)base_le_n(p, 4);
    return CN_OK;
}

/* Field idx of a table: its absolute position, or 0 when the table leaves it out. */
static cn_status fb_field(conv *c, uint64_t table, uint32_t idx, uint64_t *at)
{
    *at = 0;
    const uint8_t *p = nullptr;
    CN_TRY(fb_bytes(c, table, 4, &p));
    const int64_t vt = (int64_t)table - (int32_t)base_le_n(p, 4);
    if (vt < (int64_t)c->lo || vt >= (int64_t)c->hi) return corrupt(c, table, "a flatbuffer table with a bad vtable");
    const uint64_t vtable = (uint64_t)vt;
    CN_TRY(fb_bytes(c, vtable, 2, &p));
    const uint32_t vsize = (uint32_t)base_le_n(p, 2);
    if (vsize < 4 || vsize > c->hi - vtable || (vsize & 1) != 0)
        return corrupt(c, vtable, "a flatbuffer vtable of a bad size");
    if (4 + 2 * (uint64_t)idx + 2 > vsize) return CN_OK;
    CN_TRY(fb_bytes(c, vtable + 4 + 2 * (uint64_t)idx, 2, &p));
    const uint32_t off = (uint32_t)base_le_n(p, 2);
    if (off != 0) *at = table + off;
    return CN_OK;
}

/* Scalar of field idx: zero if absent. */
static cn_status fb_scalar(conv *c, uint64_t table, uint32_t idx, uint32_t n, int64_t *v, int64_t dflt)
{
    uint64_t at = 0;
    CN_TRY(fb_field(c, table, idx, &at));
    *v = dflt;
    if (at == 0) return CN_OK;
    const uint8_t *p = nullptr;
    CN_TRY(fb_bytes(c, at, n, &p));
    *v = int_of(p, n, true);
    return CN_OK;
}

/* The absolute position of the table that a field refers to; 0 when it is absent. */
static cn_status fb_ref(conv *c, uint64_t table, uint32_t idx, uint64_t *target)
{
    *target = 0;
    uint64_t at = 0;
    CN_TRY(fb_field(c, table, idx, &at));
    if (at == 0) return CN_OK;
    uint32_t off = 0;
    CN_TRY(fb_u32(c, at, &off));
    *target = at + off;
    if (*target < c->lo || *target >= c->hi) return corrupt(c, at, "a flatbuffer reference past its message");
    return CN_OK;
}

/* A vector of count elements of esize bytes each, at elems. */
static cn_status fb_vector(conv *c, uint64_t table, uint32_t idx, uint32_t esize, uint64_t *elems, uint64_t *count)
{
    uint64_t target = 0;
    *count = 0;
    *elems = 0;
    CN_TRY(fb_ref(c, table, idx, &target));
    if (target == 0) return CN_OK;
    uint32_t n = 0;
    CN_TRY(fb_u32(c, target, &n));
    if ((uint64_t)n > (c->hi - (target + 4)) / esize) return corrupt(c, target, "a flatbuffer vector past its message");
    *count = n;
    *elems = target + 4;
    return CN_OK;
}

/* A string field: the position and length of its bytes; an absent field is empty. */
static cn_status fb_string(conv *c, uint64_t table, uint32_t idx, uint64_t *pos, uint64_t *len)
{
    uint64_t target = 0;
    *pos = 0;
    *len = 0;
    CN_TRY(fb_ref(c, table, idx, &target));
    if (target == 0) return CN_OK;
    uint32_t n = 0;
    CN_TRY(fb_u32(c, target, &n));
    if ((uint64_t)n > c->hi - (target + 4)) return corrupt(c, target, "a flatbuffer string past its message");
    *pos = target + 4;
    *len = n;
    return CN_OK;
}

/* Element i of a vector of tables, as an absolute position. */
static cn_status fb_elem(conv *c, uint64_t elems, uint64_t i, uint64_t *table)
{
    uint32_t off = 0;
    CN_TRY(fb_u32(c, elems + 4 * i, &off));
    *table = elems + 4 * i + off;
    if (*table < c->lo || *table >= c->hi) return corrupt(c, elems + 4 * i, "a flatbuffer element past its message");
    return CN_OK;
}

/* Whether the bytes of a string at pos are s. */
static cn_status bytes_are(conv *c, uint64_t pos, uint64_t len, const char *s, bool *eq)
{
    *eq = len == strlen(s);
    if (!*eq) return CN_OK;
    const uint8_t *p = nullptr;
    CN_TRY(fetch(c, &c->meta, 0, pos, (uint32_t)len, &p));
    *eq = memcmp(p, s, (size_t)len) == 0;
    return CN_OK;
}

/* The message at pos: its encapsulation, then its flatbuffer, with the bounds set to it. *eos is set at the end
 * marker. */
static cn_status message_read(conv *c, uint64_t pos, struct cv_msg *m, bool *eos)
{
    *eos = false;
    const uint8_t *p = nullptr;
    if (pos > c->size || c->size - pos < 4) return corrupt(c, pos, "a message cut short");
    CN_TRY(fetch(c, &c->meta, 0, pos, 4, &p));
    uint64_t at = pos + 4;
    uint32_t len = (uint32_t)base_le_n(p, 4);
    if (len == CV_CONTINUATION) {
        if (c->size - pos < 8) return corrupt(c, pos, "a message cut short");
        CN_TRY(fetch(c, &c->meta, 0, pos + 4, 4, &p));
        len = (uint32_t)base_le_n(p, 4);
        at = pos + 8;
    }
    if (len == 0) {
        m->next = at;
        *eos = true;
        return CN_OK;
    }
    if (len > INT32_MAX || len > c->size - at) return corrupt(c, pos, "a message past the end of the source");
    c->lo = at;
    c->hi = at + len;
    uint32_t root = 0;
    CN_TRY(fb_u32(c, at, &root));
    if (root > len) return corrupt(c, at, "a message whose root is past its end");
    const uint64_t table = at + root;
    int64_t version = 0, type = 0, body_len = 0;
    CN_TRY(fb_scalar(c, table, 0, 2, &version, 0));
    CN_TRY(fb_scalar(c, table, 1, 1, &type, 0));
    CN_TRY(fb_ref(c, table, 2, &m->header));
    CN_TRY(fb_scalar(c, table, 3, 8, &body_len, 0));
    (void)version;
    m->type = (uint8_t)type;
    m->body = at + len;
    if (body_len < 0 || (uint64_t)body_len > c->size - m->body)
        return corrupt(c, pos, "a message body past the end of the source");
    m->body_len = (uint64_t)body_len;
    m->next = m->body + m->body_len;
    c->body_at = m->body;
    return CN_OK;
}

/* Field records of a Field table. */
struct cv_field {
    uint64_t name, name_len;
    uint64_t type_tbl, dict, kids, meta;
    uint64_t n_kids, n_meta;
    uint8_t type_id;
    bool nullable;
};

static cn_status field_read(conv *c, uint64_t f, struct cv_field *out)
{
    *out = (struct cv_field){0};
    CN_TRY(fb_string(c, f, 0, &out->name, &out->name_len));
    int64_t nullable = 0, type_id = 0;
    CN_TRY(fb_scalar(c, f, 1, 1, &nullable, 0));
    CN_TRY(fb_scalar(c, f, 2, 1, &type_id, 0));
    out->nullable = nullable != 0;
    out->type_id = (uint8_t)type_id;
    CN_TRY(fb_ref(c, f, 3, &out->type_tbl));
    CN_TRY(fb_ref(c, f, 4, &out->dict));
    CN_TRY(fb_vector(c, f, 5, 4, &out->kids, &out->n_kids));
    CN_TRY(fb_vector(c, f, 6, 4, &out->meta, &out->n_meta));
    return CN_OK;
}

/* The cn:type metadata of a field. */
static cn_status ct_of(conv *c, const struct cv_field *fd, uint8_t *ct)
{
    *ct = CT_NONE;
    for (uint64_t i = 0; i < fd->n_meta; i++) {
        uint64_t kv = 0, key = 0, key_len = 0, value = 0, value_len = 0;
        CN_TRY(fb_elem(c, fd->meta, i, &kv));
        CN_TRY(fb_string(c, kv, 0, &key, &key_len));
        bool is = false;
        CN_TRY(bytes_are(c, key, key_len, "cn:type", &is));
        if (!is) {
            CN_TRY(bytes_are(c, key, key_len, "ARROW:extension:name", &is));
            if (!is) continue;
            CN_TRY(fb_string(c, kv, 1, &value, &value_len));
            CN_TRY(bytes_are(c, value, value_len, "arrow.uuid", &is));
            if (!is) continue;
            *ct = CT_UUID;
            return CN_OK;
        }
        CN_TRY(fb_string(c, kv, 1, &value, &value_len));
        static const char *const names[] = {"date",           "decimal",  "uuid",     "set", "time",
                                            "local datetime", "datetime", "duration", "rdf"};
        static const uint8_t codes[] = {CT_DATE, CT_DECIMAL, CT_UUID,     CT_SET, CT_TIME,
                                        CT_LDT,  CT_DT,      CT_DURATION, CT_RDF};
        *ct = CT_OTHER;
        for (uint32_t k = 0; k < sizeof codes; k++) {
            CN_TRY(bytes_are(c, value, value_len, names[k], &is));
            if (is) {
                *ct = codes[k];
                break;
            }
        }
        return CN_OK;
    }
    return CN_OK;
}

static cn_status node_get(conv *c, uint32_t idx, struct cv_node *n)
{
    return pc_array_get(&c->nodes, idx, n);
}

static cn_status node_put(conv *c, uint32_t idx, const struct cv_node *n)
{
    return pc_array_set(&c->nodes, idx, n);
}

/* A field takes at least 8 bytes of the schema and makes at most two nodes. More come from children lists that name one
 * field many times, which a few levels multiply without end. */
static cn_status node_new(conv *c, uint32_t *idx)
{
    if (c->n_nodes > c->hi - c->lo) return corrupt(c, c->lo, "an Arrow schema that repeats its fields");
    *idx = c->n_nodes++;
    return node_put(c, *idx, &(struct cv_node){0});
}

/* Slots: one per dictionary id. */
static cn_status slot_of(conv *c, int64_t id, uint32_t *slot)
{
    for (uint32_t s = 0; s < c->n_slots; s++) {
        struct cv_slot sl;
        CN_TRY(pc_array_get(&c->slots, s, &sl));
        if (sl.id == id) {
            *slot = s;
            return CN_OK;
        }
    }
    *slot = c->n_slots++;
    return pc_array_set(
        &c->slots, *slot,
        &(struct cv_slot){.id = id, .values = CV_NONE, .first = CV_NONE, .last = CV_NONE, .cur = CV_NONE});
}

/* The slot's values node: the first dictionary column with its id names it, and the dictionary messages walk it. */
static cn_status slot_values(conv *c, uint32_t slot, uint32_t values)
{
    struct cv_slot sl;
    CN_TRY(pc_array_get(&c->slots, slot, &sl));
    if (sl.values != CV_NONE) return CN_OK;
    sl.values = values;
    return pc_array_set(&c->slots, slot, &sl);
}

/* The Int table of an index or a run end: its width and sign. */
static cn_status int_type(conv *c, uint64_t table, uint32_t *width, bool *is_signed, bool *ok)
{
    *ok = false;
    int64_t bits = 0, sign = 0;
    CN_TRY(fb_scalar(c, table, 0, 4, &bits, 0));
    CN_TRY(fb_scalar(c, table, 1, 1, &sign, 0));
    *ok = bits == 8 || bits == 16 || bits == 32 || bits == 64;
    *width = (uint32_t)bits / 8;
    *is_signed = sign != 0;
    return CN_OK;
}

/* Format code of field for struct checks. */
static cn_status code_of(conv *c, uint64_t f, uint8_t *code)
{
    struct cv_field fd;
    *code = CODE_NONE;
    CN_TRY(field_read(c, f, &fd));
    if (fd.dict != 0) return CN_OK;
    if (fd.type_id == TY_INT) {
        uint32_t width = 0;
        bool is_signed = false, ok = false;
        CN_TRY(int_type(c, fd.type_tbl, &width, &is_signed, &ok));
        if (width == 8 && is_signed) *code = CODE_I64;
        if (width == 4 && is_signed) *code = CODE_I32;
        if (width == 1 && !is_signed) *code = CODE_U8;
    } else if (fd.type_id == TY_TIME) {
        int64_t unit = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 2, &unit, 1));
        if (unit == 3) *code = CODE_TTN;
    } else if (fd.type_id == TY_UTF8) {
        *code = CODE_UTF8;
    } else if (fd.type_id == TY_LARGE_UTF8) {
        *code = CODE_UTF8_LARGE;
    }
    return CN_OK;
}

static uint8_t code_matches(uint8_t want, uint8_t got)
{
    return want == got || (want == CODE_UTF8 && got == CODE_UTF8_LARGE);
}

/* The struct kind as which a struct of this cn:type is read, when its fields have the names and formats of that
 * kind. */
static cn_status struct_kind(conv *c, const struct cv_field *fd, uint8_t *kind)
{
    static const char *const time_names[] = {"time", "offset_seconds", "zone"};
    static const uint8_t time_codes[] = {CODE_TTN, CODE_I32, CODE_UTF8};
    static const char *const ldt_names[] = {"seconds", "nanos"};
    static const uint8_t ldt_codes[] = {CODE_I64, CODE_I32};
    static const char *const dt_names[] = {"seconds", "nanos", "offset_seconds", "zone"};
    static const uint8_t dt_codes[] = {CODE_I64, CODE_I32, CODE_I32, CODE_UTF8};
    static const char *const dur_names[] = {"months", "days", "seconds", "nanos"};
    static const uint8_t dur_codes[] = {CODE_I64, CODE_I64, CODE_I64, CODE_I32};
    static const char *const rdf_names[] = {"kind", "value", "datatype", "lang", "direction"};
    static const uint8_t rdf_codes[] = {CODE_U8, CODE_UTF8, CODE_UTF8, CODE_UTF8, CODE_U8};
    const char *const *names = nullptr;
    const uint8_t *codes = nullptr;
    uint32_t n = 0;
    uint8_t want = 0, ct = CT_NONE;
    *kind = CV_STRUCT;
    CN_TRY(ct_of(c, fd, &ct));
    switch (ct) {
    case CT_TIME: want = CV_S_TIME, names = time_names, codes = time_codes, n = 3; break;
    case CT_LDT: want = CV_S_LDT, names = ldt_names, codes = ldt_codes, n = 2; break;
    case CT_DT: want = CV_S_DT, names = dt_names, codes = dt_codes, n = 4; break;
    case CT_DURATION: want = CV_S_DURATION, names = dur_names, codes = dur_codes, n = 4; break;
    case CT_RDF: want = CV_S_RDF, names = rdf_names, codes = rdf_codes, n = 5; break;
    default: return CN_OK;
    }
    if (fd->n_kids != n) return CN_OK;
    for (uint32_t k = 0; k < n; k++) {
        uint64_t kid = 0;
        CN_TRY(fb_elem(c, fd->kids, k, &kid));
        struct cv_field kf;
        CN_TRY(field_read(c, kid, &kf));
        bool eq = false;
        CN_TRY(bytes_are(c, kf.name, kf.name_len, names[k], &eq));
        if (!eq) return CN_OK;
        uint8_t code = 0;
        CN_TRY(code_of(c, kid, &code));
        if (!code_matches(codes[k], code)) return CN_OK;
    }
    *kind = want;
    return CN_OK;
}

/* Compares two field names as byte strings; gives -1, 0 or 1. */
static cn_status names_order(conv *c, uint64_t a, uint64_t a_len, uint64_t b, uint64_t b_len, int *order)
{
    uint64_t done = 0;
    const uint64_t common = a_len < b_len ? a_len : b_len;
    while (done < common) {
        const uint32_t n = common - done < CV_PIECE_BYTES ? (uint32_t)(common - done) : CV_PIECE_BYTES;
        const uint8_t *pa = nullptr, *pb = nullptr;
        CN_TRY(fetch(c, &c->meta, 0, a + done, n, &pa));
        memcpy(c->cmp_a, pa, n);
        CN_TRY(fetch(c, &c->meta, 0, b + done, n, &pb));
        const int cmp = memcmp(c->cmp_a, pb, n);
        if (cmp != 0) {
            *order = cmp < 0 ? -1 : 1;
            return CN_OK;
        }
        done += n;
    }
    *order = a_len < b_len ? -1 : a_len > b_len ? 1 : 0;
    return CN_OK;
}

/* The number of bytes of a text before a cut that does not split a UTF-8 sequence. */
static uint32_t utf8_cut(const uint8_t *p, uint32_t n)
{
    for (uint32_t k = 1; k <= 3 && k <= n; k++) {
        const uint8_t b = p[n - k];
        if ((b & 0xC0) == 0x80) continue;
        const uint32_t need = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
        return need > k && n - k > 0 ? n - k : n;
    }
    return n;
}

/* A name's bytes as UTF-8 in pieces. */
static cn_status name_utf8(conv *c, uint64_t pos, uint64_t len, bool *ok)
{
    uint64_t done = 0;
    *ok = true;
    while (done < len) {
        uint32_t n = len - done < CV_PIECE_BYTES ? (uint32_t)(len - done) : CV_PIECE_BYTES;
        const uint8_t *p = nullptr;
        CN_TRY(fetch(c, &c->meta, 0, pos + done, n, &p));
        n = utf8_cut(p, n);
        if (base_utf8_check(p, n) != n) {
            *ok = false;
            return CN_OK;
        }
        done += n;
    }
    return CN_OK;
}

/* A timestamp's zone: empty means unzoned, +HH:MM is a fixed offset, and anything else is a zone name. */
static cn_status zone_parse(conv *c, struct cv_node *n, uint64_t pos, uint64_t len)
{
    n->zoned = len != 0;
    if (len == 0) return CN_OK;
    const uint8_t *zone = nullptr;
    if (len <= CV_LANE_BYTES) CN_TRY(fetch(c, &c->meta, 0, pos, (uint32_t)len, &zone));
    if (len == 6 && (zone[0] == '+' || zone[0] == '-') && zone[3] == ':') {
        for (uint32_t i = 1; i < 6; i++)
            if (i != 3 && (zone[i] < '0' || zone[i] > '9')) goto unknown;
        const int32_t h = (zone[1] - '0') * 10 + zone[2] - '0';
        const int32_t m = (zone[4] - '0') * 10 + zone[5] - '0';
        const int32_t offset = h * 3600 + m * 60;
        if (m >= 60 || offset > VAL_OFFSET_SECONDS_MAX) goto unknown;
        n->offset = zone[0] == '-' ? -offset : offset;
        return CN_OK;
    }
    if (zone != nullptr && val_tz_find(val_tz_table(), (cn_slice){zone, len}, &n->zone)) return CN_OK;
unknown:
    c->err->reason = nullptr;
    return base_error_set(c->ctx->error, CN_ERR_UNKNOWN_ZONE, 0, "unknown time zone in an Arrow timestamp");
}

enum cv_work_kind { WK_BUILD, WK_VALUES, WK_WALK };

/* A pending step of a schema build or a batch walk. The stack pops the steps in the order in which a recursive build or
 * walk would reach them, so nesting depth costs heap, not C stack. */
struct cv_work {
    uint32_t idx;
    uint8_t kind;
    uint64_t f;
    struct cv_batch *b;
};

static cn_status node_build(conv *c, uint32_t idx, uint64_t f, bool values);
static cn_status walk_one(conv *c, struct cv_batch *b, uint32_t idx);

static cn_status work_push(conv *c, uint8_t kind, uint32_t idx, uint64_t f, struct cv_batch *b)
{
    const struct cv_work w = {.idx = idx, .kind = kind, .f = f, .b = b};
    CN_TRY(pc_array_set(&c->work, c->n_work, &w));
    c->n_work++;
    return CN_OK;
}

/* Runs the pending steps above floor. */
static cn_status work_drain(conv *c, uint64_t floor)
{
    while (c->n_work > floor) {
        c->n_work--;
        struct cv_work w;
        CN_TRY(pc_array_get(&c->work, c->n_work, &w));
        if (w.kind == WK_WALK)
            CN_TRY(walk_one(c, w.b, w.idx));
        else
            CN_TRY(node_build(c, w.idx, w.f, w.kind == WK_VALUES));
    }
    return CN_OK;
}

static cn_status struct_order(conv *c, struct cv_node *n, const struct cv_field *fd)
{
    const uint64_t base = c->orders_end;
    n->order = (uint32_t)base;
    c->orders_end += n->n_kids;
    for (uint32_t k = 0; k < n->n_kids; k++) {
        uint64_t kid = 0;
        CN_TRY(fb_elem(c, fd->kids, k, &kid));
        struct cv_field kf;
        CN_TRY(field_read(c, kid, &kf));
        bool ok = false;
        CN_TRY(name_utf8(c, kf.name, kf.name_len, &ok));
        if (!ok) return unsupported(c, "a struct field name is not UTF-8");
        uint32_t j = k;
        CN_TRY(pc_array_set(&c->orders, base + k, &k));
        while (j > 0) {
            uint32_t prev = 0;
            CN_TRY(pc_array_get(&c->orders, base + j - 1, &prev));
            uint64_t pid = 0;
            struct cv_field pf;
            CN_TRY(fb_elem(c, fd->kids, prev, &pid));
            CN_TRY(field_read(c, pid, &pf));
            int order = 0;
            CN_TRY(names_order(c, pf.name, pf.name_len, kf.name, kf.name_len, &order));
            if (order == 0) return unsupported(c, "a struct field name twice");
            if (order < 0) break;
            CN_TRY(pc_array_set(&c->orders, base + j, &prev));
            j--;
        }
        CN_TRY(pc_array_set(&c->orders, base + j, &k));
    }
    return CN_OK;
}

/* Builds the node of the field at f into idx. values: the field stands for the dictionary's values of a
 * dictionary-encoded field. */
static cn_status node_build(conv *c, uint32_t idx, uint64_t f, bool values)
{
    struct cv_field fd;
    CN_TRY(field_read(c, f, &fd));
    struct cv_node n = {.name = fd.name, .name_len = fd.name_len, .nullable = fd.nullable};
    CN_TRY(ct_of(c, &fd, &n.ct));
    if (fd.dict != 0 && !values) {
        uint64_t id_table = fd.dict;
        int64_t id = 0;
        CN_TRY(fb_scalar(c, id_table, 0, 8, &id, 0));
        uint64_t index_tbl = 0;
        CN_TRY(fb_ref(c, id_table, 1, &index_tbl));
        bool ok = false;
        if (index_tbl != 0) CN_TRY(int_type(c, index_tbl, &n.width, &n.is_signed, &ok));
        if (!ok) return unsupported(c, "a dictionary index that is not an integer type");
        n.kind = CV_DICT;
        CN_TRY(slot_of(c, id, &n.slot));
        CN_TRY(node_new(c, &n.values));
        CN_TRY(slot_values(c, n.slot, n.values));
        CN_TRY(node_put(c, idx, &n));
        return work_push(c, WK_VALUES, n.values, f, NULL);
    }
    switch (fd.type_id) {
    case TY_NULL: n.kind = CV_NULL; break;
    case TY_INT: {
        uint32_t width = 0;
        bool is_signed = false, ok = false;
        CN_TRY(int_type(c, fd.type_tbl, &width, &is_signed, &ok));
        if (!ok) return unsupported(c, "an integer of a width no engine type takes");
        n.width = width;
        n.is_signed = is_signed;
        n.kind = n.ct == CT_DATE && width == 8 ? CV_DATE_DAYS : CV_INT;
        break;
    }
    case TY_FLOAT: {
        int64_t precision = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 2, &precision, 0));
        n.kind = CV_FLOAT;
        n.width = precision == 0 ? 2 : precision == 1 ? 4 : 8;
        if (precision == 0) n.kind = CV_HALF;
        break;
    }
    case TY_BINARY:
    case TY_LARGE_BINARY:
        n.kind = CV_TEXT;
        n.width = fd.type_id == TY_BINARY ? 4 : 8;
        n.tag = FMT_TAG_BYTES;
        break;
    case TY_UTF8:
    case TY_LARGE_UTF8:
        n.kind = n.ct == CT_DECIMAL ? CV_DECIMAL_TEXT : CV_TEXT;
        n.width = fd.type_id == TY_UTF8 ? 4 : 8;
        n.tag = FMT_TAG_STRING;
        break;
    case TY_BOOL: n.kind = CV_BOOL; break;
    case TY_DECIMAL: {
        int64_t scale = 0, bits = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 1, 4, &scale, 0));
        CN_TRY(fb_scalar(c, fd.type_tbl, 2, 4, &bits, 128));
        if (bits != 32 && bits != 64 && bits != 128 && bits != 256)
            return unsupported(c, "a decimal of %lld bits", (long long)bits);
        n.kind = CV_DECIMAL;
        n.scale = scale;
        n.width = (uint32_t)bits / 8;
        break;
    }
    case TY_DATE: {
        int64_t unit = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 2, &unit, 1));
        n.kind = unit == 0 ? CV_DATE32 : CV_DATE64;
        break;
    }
    case TY_TIME: {
        int64_t unit = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 2, &unit, 1));
        static const int64_t scales[] = {1, 1000, 1000000, 1000000000};
        if (unit < 0 || unit > 3) return unsupported(c, "a time unit no engine type takes");
        n.kind = CV_TIME;
        n.per_second = scales[unit];
        n.width = unit <= 1 ? 4 : 8;
        break;
    }
    case TY_TIMESTAMP: {
        int64_t unit = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 2, &unit, 0));
        static const int64_t scales[] = {1, 1000, 1000000, 1000000000};
        if (unit < 0 || unit > 3) return unsupported(c, "a timestamp unit no engine type takes");
        n.kind = CV_TIMESTAMP;
        n.per_second = scales[unit];
        uint64_t zpos = 0, zlen = 0;
        CN_TRY(fb_string(c, fd.type_tbl, 1, &zpos, &zlen));
        CN_TRY(zone_parse(c, &n, zpos, zlen));
        break;
    }
    case TY_INTERVAL: {
        int64_t unit = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 2, &unit, 0));
        n.kind = unit == 0 ? CV_MONTHS : unit == 1 ? CV_DAY_TIME : CV_MONTH_DAY_NANO;
        break;
    }
    case TY_DURATION: {
        int64_t unit = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 2, &unit, 1));
        static const int64_t scales[] = {1, 1000, 1000000, 1000000000};
        if (unit < 0 || unit > 3) return unsupported(c, "a duration unit no engine type takes");
        n.kind = CV_DURATION;
        n.per_second = scales[unit];
        break;
    }
    case TY_LIST:
    case TY_LARGE_LIST:
    case TY_LIST_VIEW:
    case TY_LARGE_LIST_VIEW: {
        const bool view = fd.type_id == TY_LIST_VIEW || fd.type_id == TY_LARGE_LIST_VIEW;
        if (fd.n_kids != 1) return unsupported(c, "a list of %llu children", (unsigned long long)fd.n_kids);
        n.kind = view ? CV_LIST_VIEW : CV_LIST;
        n.width = fd.type_id == TY_LIST || fd.type_id == TY_LIST_VIEW ? 4 : 8;
        n.tag = n.ct == CT_SET ? FMT_TAG_SET : FMT_TAG_LIST;
        break;
    }
    case TY_FIXED_LIST: {
        int64_t size = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 4, &size, 0));
        if (fd.n_kids != 1) return unsupported(c, "a fixed-size list of %llu children", (unsigned long long)fd.n_kids);
        if (size < 0) return corrupt(c, fd.type_tbl, "a fixed-size list of negative width");
        n.width = (uint32_t)size;
        n.tag = FMT_TAG_LIST;
        n.kind = CV_FIXED_LIST;
        uint64_t item = 0;
        CN_TRY(fb_elem(c, fd.kids, 0, &item));
        struct cv_field itf;
        CN_TRY(field_read(c, item, &itf));
        if (itf.dict == 0 && itf.type_id == TY_FLOAT) {
            int64_t precision = 0;
            CN_TRY(fb_scalar(c, itf.type_tbl, 0, 2, &precision, 0));
            n.elem = precision == 0 ? FMT_VEC_F16 : precision == 1 ? FMT_VEC_F32 : FMT_VEC_F64;
            n.kind = CV_VECTOR;
        } else if (itf.dict == 0 && itf.type_id == TY_INT) {
            uint32_t width = 0;
            bool is_signed = false, ok = false;
            CN_TRY(int_type(c, itf.type_tbl, &width, &is_signed, &ok));
            if (ok && width == 1 && is_signed) {
                n.elem = FMT_VEC_I8;
                n.kind = CV_VECTOR;
            }
        }
        break;
    }
    case TY_MAP:
        if (fd.n_kids != 1) return unsupported(c, "a map of %llu children", (unsigned long long)fd.n_kids);
        {
            uint64_t entries = 0;
            CN_TRY(fb_elem(c, fd.kids, 0, &entries));
            struct cv_field ef;
            CN_TRY(field_read(c, entries, &ef));
            if (ef.n_kids != 2) return unsupported(c, "a map whose entries are not key and value");
        }
        n.kind = CV_MAP;
        n.tag = FMT_TAG_MAP;
        break;
    case TY_STRUCT: {
        n.kind = CV_STRUCT;
        n.tag = FMT_TAG_MAP;
        uint8_t kind = CV_STRUCT;
        CN_TRY(struct_kind(c, &fd, &kind));
        n.kind = kind;
        break;
    }
    case TY_UNION: {
        int64_t mode = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 2, &mode, 0));
        uint64_t ids = 0, n_ids = 0;
        CN_TRY(fb_vector(c, fd.type_tbl, 1, 4, &ids, &n_ids));
        if (n_ids != 0 && n_ids != fd.n_kids) return unsupported(c, "a union whose type ids and children differ");
        n.kind = CV_UNION;
        n.dense = mode == 1;
        n.union_ix = (uint32_t)c->unions_end++;
        struct cv_union u;
        memset(u.ids, -1, sizeof u.ids);
        for (uint64_t k = 0; k < fd.n_kids; k++) {
            int64_t id = (int64_t)k;
            if (n_ids != 0) {
                uint32_t raw = 0;
                CN_TRY(fb_u32(c, ids + 4 * k, &raw));
                id = (int32_t)raw;
            }
            if (id < 0 || id > 127) return unsupported(c, "a union type id above 127");
            u.ids[id] = (int8_t)k;
        }
        CN_TRY(pc_array_set(&c->unions, n.union_ix, &u));
        break;
    }
    case TY_FIXED_BINARY: {
        int64_t width = 0;
        CN_TRY(fb_scalar(c, fd.type_tbl, 0, 4, &width, 0));
        if (width <= 0) return unsupported(c, "a fixed-size binary of no width");
        n.width = (uint32_t)width;
        n.kind = width == 16 && n.ct == CT_UUID ? CV_UUID : CV_FIXED_BYTES;
        break;
    }
    case TY_RUN_END: {
        if (fd.n_kids != 2) return unsupported(c, "a run-end encoding of %llu children", (unsigned long long)fd.n_kids);
        uint64_t ends = 0;
        CN_TRY(fb_elem(c, fd.kids, 0, &ends));
        struct cv_field ef;
        CN_TRY(field_read(c, ends, &ef));
        bool ok = false;
        if (ef.type_id != TY_INT) return unsupported(c, "a run-end encoding whose run ends are not integers");
        CN_TRY(int_type(c, ef.type_tbl, &n.width, &n.is_signed, &ok));
        if (!ok) return unsupported(c, "a run-end encoding whose run ends are not integers");
        n.kind = CV_RUN_END;
        break;
    }
    case TY_BINARY_VIEW:
    case TY_UTF8_VIEW:
        n.kind = CV_TEXT_VIEW;
        n.tag = fd.type_id == TY_UTF8_VIEW ? FMT_TAG_STRING : FMT_TAG_BYTES;
        break;
    default: return unsupported(c, "an Arrow type no engine type takes");
    }
    if (fd.n_kids > 0) {
        n.first = c->n_nodes;
        n.n_kids = (uint32_t)fd.n_kids;
        for (uint32_t k = 0; k < n.n_kids; k++) {
            uint32_t child = 0;
            CN_TRY(node_new(c, &child));
        }
        if (n.kind == CV_STRUCT) CN_TRY(struct_order(c, &n, &fd));
        for (uint32_t k = n.n_kids; k-- > 0;) {
            uint64_t kid = 0;
            CN_TRY(fb_elem(c, fd.kids, k, &kid));
            CN_TRY(work_push(c, WK_BUILD, n.first + k, kid, NULL));
        }
    }
    return node_put(c, idx, &n);
}

/* The schema: the column nodes under the root, then the header of the arrow_c byte form. */

static cn_status out_put(conv *c, const uint8_t *p, uint64_t n)
{
    if (n == 0) return CN_OK;
    return tmp_stream_append(c->out, (cn_slice){p, n});
}

static uint8_t column_tag(conv *c, uint32_t idx)
{
    struct cv_node n;
    for (;;) {
        if (node_get(c, idx, &n) != CN_OK) return FMT_TAG_NULL;
        if (n.kind == CV_RUN_END)
            idx = n.first + 1;
        else if (n.kind == CV_DICT)
            idx = n.values;
        else
            break;
    }
    switch ((enum cv_kind)n.kind) {
    case CV_BOOL: return FMT_TAG_TRUE;
    case CV_INT: return FMT_TAG_INTEGER;
    case CV_HALF:
    case CV_FLOAT: return FMT_TAG_FLOAT;
    case CV_DECIMAL:
    case CV_DECIMAL_TEXT: return FMT_TAG_DECIMAL;
    case CV_TEXT:
    case CV_TEXT_VIEW: return n.tag;
    case CV_FIXED_BYTES: return FMT_TAG_BYTES;
    case CV_UUID: return FMT_TAG_UUID;
    case CV_DATE32:
    case CV_DATE64:
    case CV_DATE_DAYS: return FMT_TAG_DATE;
    case CV_TIME: return FMT_TAG_LOCAL_TIME;
    case CV_TIMESTAMP: return n.zoned ? FMT_TAG_DATETIME : FMT_TAG_LOCAL_DATETIME;
    case CV_DURATION:
    case CV_MONTHS:
    case CV_DAY_TIME:
    case CV_MONTH_DAY_NANO:
    case CV_S_DURATION: return FMT_TAG_DURATION;
    case CV_LIST:
    case CV_LIST_VIEW:
    case CV_FIXED_LIST: return n.tag;
    case CV_VECTOR: return FMT_TAG_VECTOR;
    case CV_MAP:
    case CV_STRUCT: return FMT_TAG_MAP;
    case CV_S_TIME: return FMT_TAG_TIME;
    case CV_S_LDT: return FMT_TAG_LOCAL_DATETIME;
    case CV_S_DT: return FMT_TAG_DATETIME;
    case CV_S_RDF: return FMT_TAG_IRI;
    default: return FMT_TAG_NULL;
    }
}

static cn_status header_write(conv *c)
{
    CN_TRY(out_put(c, (const uint8_t *)IO_ARROW_MAGIC, IO_ARROW_MAGIC_BYTES));
    uint8_t word[4];
    base_put_le32(word, c->n_cols);
    CN_TRY(out_put(c, word, 4));
    for (uint32_t col = 0; col < c->n_cols; col++) {
        struct cv_node n;
        CN_TRY(node_get(c, 1 + col, &n));
        if (n.name_len > IO_ARROW_NAME_MAX) return corrupt(c, n.name, "an Arrow column name above 1,024 bytes");
        const uint8_t *name = nullptr;
        if (n.name_len > 0) CN_TRY(fetch(c, &c->meta, 0, n.name, (uint32_t)n.name_len, &name));
        if (n.name_len > 0 && base_utf8_check(name, (size_t)n.name_len) != n.name_len)
            return corrupt(c, n.name, "an Arrow column name that is not UTF-8");
        base_put_le32(word, (uint32_t)n.name_len);
        CN_TRY(out_put(c, word, 4));
        CN_TRY(out_put(c, name, n.name_len));
        const uint8_t tail[2] = {column_tag(c, 1 + col), n.nullable ? 0 : IO_COL_NOT_NULL};
        CN_TRY(out_put(c, tail, 2));
    }
    return CN_OK;
}

static cn_status schema_endian(conv *c, uint64_t schema)
{
    int64_t endian = 0;
    CN_TRY(fb_scalar(c, schema, 0, 2, &endian, 0));
    return endian == 0 ? CN_OK : unsupported(c, "a big-endian Arrow schema");
}

static cn_status schema_build(conv *c, const struct cv_msg *m)
{
    CN_TRY(schema_endian(c, m->header));
    uint64_t elems = 0, count = 0;
    CN_TRY(fb_vector(c, m->header, 1, 4, &elems, &count));
    if (count > UINT32_MAX) return corrupt(c, m->header, "an Arrow schema with too many columns");
    uint32_t root = 0;
    CN_TRY(node_new(c, &root));
    c->n_cols = (uint32_t)count;
    for (uint32_t k = 0; k < c->n_cols; k++) {
        uint32_t child = 0;
        CN_TRY(node_new(c, &child));
    }
    CN_TRY(node_put(c, 0, &(struct cv_node){.kind = CV_STRUCT, .first = 1, .n_kids = c->n_cols}));
    const uint64_t floor = c->n_work;
    for (uint32_t k = c->n_cols; k-- > 0;) {
        uint64_t field = 0;
        CN_TRY(fb_elem(c, elems, k, &field));
        CN_TRY(work_push(c, WK_BUILD, 1 + k, field, NULL));
    }
    CN_TRY(work_drain(c, floor));
    return header_write(c);
}

/* Record batches and dictionaries: their buffers, which are decompressed into one temp stream per body when
 * compressed. */

static cn_status body_new(conv *c, uint32_t *id)
{
    struct tmp_stream s;
    CN_TRY(tmp_stream_create(c->ctx, TMP_REWINDABLE, &s));
    *id = c->n_bodies + 1;
    c->n_bodies++;
    return pc_array_set(&c->bodies, *id - 1, &s);
}

static cn_status body_append(conv *c, uint32_t id, const uint8_t *p, uint32_t n)
{
    struct tmp_stream s;
    CN_TRY(body_get(c, id, &s));
    cn_status status = tmp_stream_append(&s, (cn_slice){p, n});
    CN_TRY(pc_array_set(&c->bodies, id - 1, &s));
    return status;
}

static cn_status body_seal(conv *c, uint32_t id)
{
    struct tmp_stream s;
    CN_TRY(body_get(c, id, &s));
    cn_status status = tmp_stream_seal(&s);
    CN_TRY(pc_array_set(&c->bodies, id - 1, &s));
    return status;
}

static void body_drop(conv *c, uint32_t id)
{
    if (id == 0) return;
    struct tmp_stream s;
    if (body_get(c, id, &s) != CN_OK) return;
    tmp_stream_drop(&s);
    (void)pc_array_set(&c->bodies, id - 1, &(struct tmp_stream){0});
}

static cn_status rb_read(conv *c, uint64_t table, struct cv_rb *rb)
{
    *rb = (struct cv_rb){.codec = -1};
    CN_TRY(fb_scalar(c, table, 0, 8, &rb->length, 0));
    uint64_t elems = 0;
    CN_TRY(fb_vector(c, table, 1, 16, &elems, &rb->n_nodes));
    rb->nodes_at = elems;
    CN_TRY(fb_vector(c, table, 2, 16, &elems, &rb->n_bufs));
    rb->bufs_at = elems;
    CN_TRY(fb_vector(c, table, 4, 8, &elems, &rb->n_vars));
    rb->vars_at = elems;
    uint64_t comp = 0;
    CN_TRY(fb_ref(c, table, 3, &comp));
    if (comp != 0) {
        int64_t codec = 0, method = 0;
        CN_TRY(fb_scalar(c, comp, 0, 1, &codec, 0));
        CN_TRY(fb_scalar(c, comp, 1, 1, &method, 0));
        if (method != 0) return unsupported(c, "an Arrow body compression method other than per buffer");
        if (codec == 0)
            rb->codec = IO_CODEC_LZ4_FRAME;
        else if (codec == 1)
            rb->codec = IO_CODEC_ZSTD;
        else
            return unsupported(c, "an Arrow body compression no codec reads");
        if (!io_codec_available((uint8_t)rb->codec, true))
            return unsupported(c, "an Arrow body compression the codecs lack");
    }
    if (rb->length < 0) return corrupt(c, table, "a record batch of a negative length");
    return CN_OK;
}

/* Appends the uncompressed bytes of one buffer of a compressed body to body, and gives their length. */
static cn_status buffer_decode(conv *c, uint64_t abs, uint64_t len, uint32_t body, uint8_t codec, uint64_t *out_len)
{
    *out_len = 0;
    if (len == 0) return CN_OK;
    if (len < 8) return corrupt(c, abs, "a compressed buffer shorter than its length");
    const uint8_t *p = nullptr;
    CN_TRY(fetch(c, &c->body, 0, abs, 8, &p));
    const int64_t prefix = sign_extend(base_le_n(p, 8), 8);
    const uint64_t payload = abs + 8, n = len - 8;
    if (prefix == -1) {
        for (uint64_t done = 0; done < n;) {
            const uint32_t k = n - done < CV_LANE_BYTES ? (uint32_t)(n - done) : CV_LANE_BYTES;
            CN_TRY(fetch(c, &c->body, 0, payload + done, k, &p));
            CN_TRY(body_append(c, body, p, k));
            done += k;
        }
        *out_len = n;
        return CN_OK;
    }
    if (prefix < 0) return corrupt(c, abs, "a compressed buffer with a negative length");
    if (prefix == 0) {
        if (n != 0) return corrupt(c, abs, "a compressed buffer with an empty length and bytes");
        return CN_OK;
    }
    struct io_codec h;
    CN_TRY(io_codec_open(&h, c->ctx, codec, true, (uint64_t)prefix));
    uint64_t at = payload, left = n;
    bool done = false;
    uint32_t stalls = 0;
    cn_status status = CN_OK;
    while (!done && status == CN_OK) {
        const uint32_t want = left < CV_LANE_BYTES ? (uint32_t)left : CV_LANE_BYTES;
        const uint8_t *in = (const uint8_t *)"";
        if (want > 0) status = fetch(c, &c->body, 0, at, want, &in);
        if (status != CN_OK) break;
        uint32_t used = 0, got = 0;
        bool finished = false;
        status =
            io_codec_run(&h, (cn_slice){in, want}, left == want, c->dec_out, CV_PIECE_BYTES, &used, &got, &finished);
        if (status != CN_OK) break;
        status = body_append(c, body, c->dec_out, got);
        if (status != CN_OK) break;
        at += used;
        left -= used;
        done = finished;
        if (used == 0 && got == 0 && !done && ++stalls > 2) {
            status = corrupt(c, at, "a compressed buffer that ends early");
            break;
        }
        if (used != 0 || got != 0) stalls = 0;
    }
    io_codec_close(&h);
    if (status != CN_OK) return status;
    if (left != 0) return corrupt(c, at, "bytes after the end of a compressed buffer");
    *out_len = (uint64_t)prefix;
    return CN_OK;
}

/* Reads the batch's buffers into bufs from bbase: positions in the message body, or in a new temp body when it is
 * compressed. */
static cn_status buffers_prepare(conv *c, const struct cv_msg *m, const struct cv_rb *rb, uint64_t bbase,
                                 uint32_t *body)
{
    *body = 0;
    if (rb->codec >= 0) CN_TRY(body_new(c, body));
    for (uint64_t q = 0; q < rb->n_bufs; q++) {
        const uint8_t *p = nullptr;
        CN_TRY(fb_bytes(c, rb->bufs_at + 16 * q, 16, &p));
        const int64_t off = sign_extend(base_le_n(p, 8), 8), len = sign_extend(base_le_n(p + 8, 8), 8);
        if (off < 0 || len < 0 || (uint64_t)off > m->body_len || (uint64_t)len > m->body_len - (uint64_t)off)
            return corrupt(c, m->body, "a buffer past the end of its message body");
        struct cv_buf b = {.abs = m->body + (uint64_t)off, .len = (uint64_t)len, .body = 0};
        if (*body != 0) {
            uint64_t start = 0;
            uint64_t size = 0;
            CN_TRY(body_size(c, *body, &size));
            start = size;
            uint64_t uncompressed = 0;
            CN_TRY(buffer_decode(c, b.abs, b.len, *body, (uint8_t)rb->codec, &uncompressed));
            b = (struct cv_buf){.abs = start, .len = uncompressed, .body = *body};
        }
        CN_TRY(pc_array_set(&c->bufs, bbase + q, &b));
    }
    if (*body != 0) CN_TRY(body_seal(c, *body));
    return CN_OK;
}

static uint32_t buffer_count(const struct cv_node *n)
{
    switch ((enum cv_kind)n->kind) {
    case CV_NULL:
    case CV_RUN_END: return 0;
    case CV_UNION: return n->dense ? 2 : 1;
    case CV_TEXT:
    case CV_DECIMAL_TEXT: return 3;
    case CV_LIST:
    case CV_MAP: return 2;
    case CV_LIST_VIEW: return 3;
    case CV_FIXED_LIST:
    case CV_VECTOR:
    case CV_STRUCT:
    case CV_S_TIME:
    case CV_S_LDT:
    case CV_S_DT:
    case CV_S_DURATION:
    case CV_S_RDF: return 1;
    default: return 2;
    }
}

static cn_status walk_one(conv *c, struct cv_batch *b, uint32_t idx)
{
    struct cv_node n;
    CN_TRY(node_get(c, idx, &n));
    if (b->next_node >= b->n_nodes) return corrupt(c, c->body_at, "a record batch with fewer nodes than its schema");
    const uint8_t *p = nullptr;
    CN_TRY(fb_bytes(c, b->nodes_at + 16 * b->next_node, 16, &p));
    struct cv_view v = {.length = sign_extend(base_le_n(p, 8), 8), .nulls = sign_extend(base_le_n(p + 8, 8), 8)};
    b->next_node++;
    if (v.length < 0 || v.nulls < 0 || v.nulls > v.length)
        return corrupt(c, c->body_at, "a record batch node of a bad length");
    uint32_t nb = buffer_count(&n);
    if (n.kind == CV_TEXT_VIEW) {
        if (b->next_var >= b->n_vars)
            return corrupt(c, c->body_at, "a record batch with fewer variadic counts than views");
        CN_TRY(fb_bytes(c, b->vars_at + 8 * b->next_var, 8, &p));
        const int64_t count = sign_extend(base_le_n(p, 8), 8);
        if (count < 0 || (uint64_t)count > b->n_bufs)
            return corrupt(c, c->body_at, "a variadic buffer count past the batch");
        nb = 2 + (uint32_t)count;
        b->next_var++;
    }
    if (b->next_buf + nb > b->n_bufs)
        return corrupt(c, c->body_at, "a record batch with fewer buffers than its schema");
    v.buf = (uint32_t)(b->bbase + b->next_buf);
    v.n_bufs = nb;
    b->next_buf += nb;
    CN_TRY(pc_array_set(&c->views, b->vbase + idx, &v));
    for (uint32_t k = n.n_kids; k-- > 0;) CN_TRY(work_push(c, WK_WALK, n.first + k, 0, b));
    return CN_OK;
}

/* A record batch, or a dictionary's values as one column: its views, its buffers and its length. */
static cn_status batch_views(conv *c, const struct cv_msg *m, uint64_t table, uint32_t first, uint32_t count,
                             uint64_t *vbase, uint32_t *body, int64_t *length)
{
    struct cv_rb rb;
    CN_TRY(rb_read(c, table, &rb));
    *length = rb.length;
    struct cv_batch b = {.n_nodes = rb.n_nodes,
                         .n_bufs = rb.n_bufs,
                         .n_vars = rb.n_vars,
                         .nodes_at = rb.nodes_at,
                         .vars_at = rb.vars_at};
    b.vbase = c->views_end;
    c->views_end += c->n_nodes;
    b.bbase = c->bufs_end;
    c->bufs_end += rb.n_bufs;
    CN_TRY(buffers_prepare(c, m, &rb, b.bbase, body));
    const uint64_t floor = c->n_work;
    for (uint32_t k = count; k-- > 0;) CN_TRY(work_push(c, WK_WALK, first + k, 0, &b));
    CN_TRY(work_drain(c, floor));
    if (b.next_node != b.n_nodes || b.next_buf != b.n_bufs || b.next_var != b.n_vars)
        return corrupt(c, c->body_at, "a record batch that does not match its schema");
    *vbase = b.vbase;
    return CN_OK;
}

/* A dictionary message: its values are appended as a segment of its slot; a replacement starts the slot over. */
static cn_status dict_message(conv *c, const struct cv_msg *m)
{
    int64_t id = 0, delta = 0;
    CN_TRY(fb_scalar(c, m->header, 0, 8, &id, 0));
    CN_TRY(fb_scalar(c, m->header, 2, 1, &delta, 0));
    uint64_t data = 0;
    CN_TRY(fb_ref(c, m->header, 1, &data));
    if (data == 0) return corrupt(c, m->header, "a dictionary batch without its data");
    uint32_t slot_ix = CV_NONE;
    for (uint32_t s = 0; s < c->n_slots && slot_ix == CV_NONE; s++) {
        struct cv_slot sl;
        CN_TRY(pc_array_get(&c->slots, s, &sl));
        if (sl.id == id) slot_ix = s;
    }
    if (slot_ix == CV_NONE) return CN_OK;
    struct cv_slot sl;
    CN_TRY(pc_array_get(&c->slots, slot_ix, &sl));
    if (delta == 0)
        sl = (struct cv_slot){.id = id, .values = sl.values, .first = CV_NONE, .last = CV_NONE, .cur = CV_NONE};
    uint64_t vbase = 0;
    uint32_t body = 0;
    int64_t length = 0;
    CN_TRY(batch_views(c, m, data, sl.values, 1, &vbase, &body, &length));
    const uint32_t seg_ix = c->n_segs++;
    struct cv_seg seg = {
        .start = sl.total, .len = (uint64_t)length, .vbase = vbase, .next = CV_NONE, .values = sl.values};
    CN_TRY(pc_array_set(&c->segs, seg_ix, &seg));
    if (sl.first == CV_NONE) {
        sl.first = seg_ix;
    } else {
        struct cv_seg last;
        CN_TRY(pc_array_get(&c->segs, sl.last, &last));
        last.next = seg_ix;
        CN_TRY(pc_array_set(&c->segs, sl.last, &last));
    }
    sl.last = seg_ix;
    sl.total += (uint64_t)length;
    return pc_array_set(&c->slots, slot_ix, &sl);
}

/* The segment that holds the value at logical index j of a dictionary slot, searched from the last one used. */
static cn_status seg_for(conv *c, uint32_t slot_ix, uint64_t j, struct cv_seg *seg, uint32_t *ix)
{
    struct cv_slot sl;
    CN_TRY(pc_array_get(&c->slots, slot_ix, &sl));
    if (sl.cur != CV_NONE) {
        CN_TRY(pc_array_get(&c->segs, sl.cur, seg));
        if (j >= seg->start && j - seg->start < seg->len) {
            *ix = sl.cur;
            return CN_OK;
        }
    }
    for (uint32_t s = sl.first; s != CV_NONE;) {
        CN_TRY(pc_array_get(&c->segs, s, seg));
        if (j >= seg->start && j - seg->start < seg->len) {
            sl.cur = s;
            *ix = s;
            return pc_array_set(&c->slots, slot_ix, &sl);
        }
        s = seg->next;
    }
    return fatal_row(c, "a dictionary index past its dictionary");
}

/* Value access: views and buffers of the current record or segment. */

static cn_status view_at(conv *c, uint64_t vbase, uint32_t node, struct cv_view *v)
{
    return pc_array_get(&c->views, vbase + node, v);
}

static cn_status buf_of(conv *c, const struct cv_view *v, uint32_t k, struct cv_buf *b)
{
    if (k >= v->n_bufs) return fatal_row(c, "an Arrow array breaks its layout");
    return pc_array_get(&c->bufs, v->buf + k, b);
}

static cn_status buf_bytes(conv *c, const struct cv_buf *b, uint64_t off, uint32_t n, const uint8_t **p)
{
    if (off > b->len || n > b->len - off) return fatal_row(c, "an Arrow array reads past its buffer");
    return fetch(c, &c->body, b->body, b->abs + off, n, p);
}

static cn_status is_null(conv *c, const struct cv_view *v, int64_t p, bool *null)
{
    *null = false;
    if (v->nulls == 0) return CN_OK;
    struct cv_buf b;
    CN_TRY(buf_of(c, v, 0, &b));
    if (b.len == 0) return fatal_row(c, "an Arrow array with nulls and no validity bitmap");
    const uint8_t *q = nullptr;
    CN_TRY(buf_bytes(c, &b, (uint64_t)p / 8, 1, &q));
    *null = ((q[0] >> ((uint64_t)p % 8)) & 1) == 0;
    return CN_OK;
}

/* Finds the value at at, through dictionaries, unions and run ends; *null is set when it is null. */
static cn_status resolve(conv *c, struct cv_at *at, bool *null)
{
    *null = false;
    for (;;) {
        struct cv_node n;
        CN_TRY(node_get(c, at->node, &n));
        struct cv_view v;
        CN_TRY(view_at(c, at->vbase, at->node, &v));
        if (at->i < 0 || at->i >= v.length) return fatal_row(c, "an Arrow array index past its length");
        if (n.kind == CV_NULL) {
            *null = true;
            return CN_OK;
        }
        if (n.kind == CV_UNION) {
            struct cv_buf types;
            CN_TRY(buf_of(c, &v, 0, &types));
            const uint8_t *t = nullptr;
            CN_TRY(buf_bytes(c, &types, (uint64_t)at->i, 1, &t));
            struct cv_union u;
            CN_TRY(pc_array_get(&c->unions, n.union_ix, &u));
            const int8_t k = u.ids[t[0] & 0x7F];
            if (k < 0 || t[0] > 127) return fatal_row(c, "an Arrow union type id with no child");
            int64_t child_i = at->i;
            if (n.dense) {
                struct cv_buf offs;
                CN_TRY(buf_of(c, &v, 1, &offs));
                const uint8_t *o = nullptr;
                CN_TRY(buf_bytes(c, &offs, (uint64_t)at->i * 4, 4, &o));
                child_i = sign_extend(base_le_n(o, 4), 4);
            }
            at->node = n.first + (uint32_t)k;
            at->i = child_i;
            continue;
        }
        if (n.kind == CV_RUN_END) {
            struct cv_view ends;
            CN_TRY(view_at(c, at->vbase, n.first, &ends));
            struct cv_buf eb;
            CN_TRY(buf_of(c, &ends, 1, &eb));
            int64_t lo = 0, hi = ends.length;
            while (lo < hi) {
                const int64_t mid = lo + (hi - lo) / 2;
                const uint8_t *q = nullptr;
                CN_TRY(buf_bytes(c, &eb, (uint64_t)mid * n.width, n.width, &q));
                if (int_of(q, n.width, true) > at->i)
                    hi = mid;
                else
                    lo = mid + 1;
            }
            at->node = n.first + 1;
            at->i = lo;
            continue;
        }
        bool bit = false;
        CN_TRY(is_null(c, &v, at->i, &bit));
        if (bit) {
            *null = true;
            return CN_OK;
        }
        if (n.kind != CV_DICT) return CN_OK;
        struct cv_buf idx;
        CN_TRY(buf_of(c, &v, 1, &idx));
        const uint8_t *q = nullptr;
        CN_TRY(buf_bytes(c, &idx, (uint64_t)at->i * n.width, n.width, &q));
        const int64_t j = int_of(q, n.width, n.is_signed);
        if (j < 0) return fatal_row(c, "a dictionary index below zero");
        struct cv_seg seg;
        uint32_t seg_ix = 0;
        CN_TRY(seg_for(c, n.slot, (uint64_t)j, &seg, &seg_ix));
        // Not n.values: columns of one dictionary id share the arrays, walked under the first one's node.
        at->node = seg.values;
        at->vbase = seg.vbase;
        at->i = (int64_t)((uint64_t)j - seg.start);
    }
}

/* A text: its bytes in a body, or inline in tmp. */
static cn_status text_of(conv *c, const struct cv_node *n, const struct cv_view *v, int64_t p, struct cv_text *t)
{
    *t = (struct cv_text){.tag = n->tag};
    if (n->kind == CV_FIXED_BYTES || n->kind == CV_UUID) {
        struct cv_buf b;
        CN_TRY(buf_of(c, v, 1, &b));
        if ((uint64_t)p >= b.len / n->width) return fatal_row(c, "a fixed-size binary past its data buffer");
        t->tag = n->kind == CV_FIXED_BYTES ? FMT_TAG_BYTES : n->tag;
        t->abs = b.abs + (uint64_t)p * n->width;
        t->len = n->width;
        t->body = b.body;
        return CN_OK;
    }
    if (n->kind == CV_TEXT_VIEW) {
        struct cv_buf vb;
        CN_TRY(buf_of(c, v, 1, &vb));
        const uint8_t *view = nullptr;
        CN_TRY(buf_bytes(c, &vb, (uint64_t)p * 16, 16, &view));
        const int64_t size = sign_extend(base_le_n(view, 4), 4);
        if (size < 0) return fatal_row(c, "an Arrow string view of a negative length");
        if (size <= 12) {
            t->inl = true;
            t->len = (uint64_t)size;
            memcpy(t->tmp, view + 4, (size_t)size);
            return CN_OK;
        }
        const int64_t index = sign_extend(base_le_n(view + 8, 4), 4), offset = sign_extend(base_le_n(view + 12, 4), 4);
        if (index < 0 || offset < 0 || v->n_bufs < 2 || (uint64_t)index >= v->n_bufs - 2)
            return fatal_row(c, "an Arrow string view past its data buffers");
        struct cv_buf db;
        CN_TRY(buf_of(c, v, 2 + (uint32_t)index, &db));
        if ((uint64_t)offset > db.len || (uint64_t)size > db.len - (uint64_t)offset)
            return fatal_row(c, "an Arrow string view past its data buffer");
        t->abs = db.abs + (uint64_t)offset;
        t->len = (uint64_t)size;
        t->body = db.body;
        return CN_OK;
    }
    struct cv_buf ob;
    CN_TRY(buf_of(c, v, 1, &ob));
    const uint8_t *o = nullptr;
    CN_TRY(buf_bytes(c, &ob, (uint64_t)p * n->width, 2 * n->width, &o));
    const int64_t start = int_of(o, n->width, true), end = int_of(o + n->width, n->width, true);
    if (start < 0 || end < start) return fatal_row(c, "an Arrow string whose offsets run backwards");
    struct cv_buf db;
    CN_TRY(buf_of(c, v, 2, &db));
    if ((uint64_t)end > db.len) return fatal_row(c, "an Arrow string past its data buffer");
    t->abs = db.abs + (uint64_t)start;
    t->len = (uint64_t)(end - start);
    t->body = db.body;
    return CN_OK;
}

static cn_status text_piece(conv *c, const struct cv_text *t, uint64_t off, uint32_t n, const uint8_t **p)
{
    if (t->inl) {
        *p = t->tmp + off;
        return CN_OK;
    }
    return fetch(c, &c->body, t->body, t->abs + off, n, p);
}

static cn_status text_utf8(conv *c, const struct cv_text *t, bool *ok)
{
    uint64_t done = 0;
    *ok = true;
    while (done < t->len) {
        const uint32_t want = t->len - done < CV_PIECE_BYTES ? (uint32_t)(t->len - done) : CV_PIECE_BYTES;
        const uint8_t *p = nullptr;
        CN_TRY(text_piece(c, t, done, want, &p));
        const uint32_t safe = utf8_cut(p, want);
        if (base_utf8_check(p, safe) != safe) {
            *ok = false;
            return CN_OK;
        }
        done += safe;
    }
    return CN_OK;
}

static cn_status text_cmp(conv *c, const struct cv_text *a, const struct cv_text *b, int *order)
{
    const uint64_t common = a->len < b->len ? a->len : b->len;
    for (uint64_t done = 0; done < common;) {
        const uint32_t k = common - done < CV_PIECE_BYTES ? (uint32_t)(common - done) : CV_PIECE_BYTES;
        const uint8_t *pa = nullptr, *pb = nullptr;
        CN_TRY(text_piece(c, a, done, k, &pa));
        memcpy(c->cmp_a, pa, k);
        CN_TRY(text_piece(c, b, done, k, &pb));
        const int cmp = memcmp(c->cmp_a, pb, k);
        if (cmp != 0) {
            *order = cmp < 0 ? -1 : 1;
            return CN_OK;
        }
        done += k;
    }
    *order = a->len < b->len ? -1 : a->len > b->len ? 1 : 0;
    return CN_OK;
}

static uint32_t text_kind(uint8_t kind)
{
    return kind == CV_TEXT || kind == CV_TEXT_VIEW || kind == CV_FIXED_BYTES;
}

/* An integer or text field of the struct at at: zero or empty when it is null. */
static cn_status field_int(conv *c, const struct cv_node *n, const struct cv_at *at, uint32_t k, uint32_t width,
                           int64_t *out)
{
    *out = 0;
    struct cv_view v;
    CN_TRY(view_at(c, at->vbase, n->first + k, &v));
    if (at->i >= v.length) return fatal_row(c, "an Arrow struct field past its length");
    const int64_t q = at->i;
    bool bit = false;
    CN_TRY(is_null(c, &v, q, &bit));
    if (bit) return CN_OK;
    struct cv_buf b;
    CN_TRY(buf_of(c, &v, 1, &b));
    const uint8_t *p = nullptr;
    CN_TRY(buf_bytes(c, &b, (uint64_t)q * width, width, &p));
    *out = int_of(p, width, width != 1);
    return CN_OK;
}

static cn_status field_text(conv *c, const struct cv_node *n, const struct cv_at *at, uint32_t k, struct cv_text *t)
{
    *t = (struct cv_text){0};
    struct cv_view v;
    CN_TRY(view_at(c, at->vbase, n->first + k, &v));
    if (at->i >= v.length) return fatal_row(c, "an Arrow struct field past its length");
    bool bit = false;
    CN_TRY(is_null(c, &v, at->i, &bit));
    if (bit) return CN_OK;
    struct cv_node kn;
    CN_TRY(node_get(c, n->first + k, &kn));
    return text_of(c, &kn, &v, at->i, t);
}

/* The text of the value at at; for an RDF term that is an IRI, its lexical form. */
static cn_status text_value(conv *c, const struct cv_node *n, const struct cv_at *at, const struct cv_view *v,
                            struct cv_text *t)
{
    if (n->kind != CV_S_RDF) return text_of(c, n, v, at->i, t);
    int64_t kind = 0;
    CN_TRY(field_int(c, n, at, 0, 1, &kind));
    if (kind != RDF_IRI)
        return reject(c, CN_ERR_TYPE_UNREPRESENTABLE, "an RDF %s term has no form in a COPY cell",
                      kind == RDF_BLANK ? "blank node" : "literal");
    CN_TRY(field_text(c, n, at, 1, t));
    t->tag = FMT_TAG_IRI;
    return CN_OK;
}

/* Map items: entry k of a map's items, with its key and its value. */
static cn_status items_of(conv *c, const struct cv_node *n, const struct cv_view *v, uint64_t vbase, int64_t p,
                          struct cv_items *out)
{
    struct cv_view child;
    CN_TRY(view_at(c, vbase, n->first, &child));
    *out = (struct cv_items){.node = n->first, .vbase = vbase};
    if (n->kind == CV_FIXED_LIST || n->kind == CV_VECTOR) {
        if (n->width != 0 && p > child.length / n->width) return fatal_row(c, "an Arrow list outside its child");
        out->start = p * (int64_t)n->width;
        out->count = n->width;
    } else {
        struct cv_buf ob;
        CN_TRY(buf_of(c, v, 1, &ob));
        const uint32_t width = n->kind == CV_MAP ? 4 : n->width;
        const uint8_t *o = nullptr;
        const uint32_t bytes = n->kind == CV_LIST_VIEW ? width : 2 * width;
        CN_TRY(buf_bytes(c, &ob, (uint64_t)p * width, bytes, &o));
        out->start = int_of(o, width, true);
        if (out->start < 0) return fatal_row(c, "an Arrow list outside its child");
        if (n->kind == CV_LIST_VIEW) {
            struct cv_buf sb;
            CN_TRY(buf_of(c, v, 2, &sb));
            const uint8_t *s = nullptr;
            CN_TRY(buf_bytes(c, &sb, (uint64_t)p * width, width, &s));
            out->count = int_of(s, width, true);
        } else {
            int64_t end = int_of(o + width, width, true);
            if (end < out->start) return fatal_row(c, "an Arrow list whose offsets run backwards");
            out->count = end - out->start;
        }
    }
    if (out->count < 0 || out->start > child.length - out->count)
        return fatal_row(c, "an Arrow list outside its child");
    if (n->kind == CV_MAP && child.nulls != 0) return fatal_row(c, "an Arrow map with a null entry");
    return CN_OK;
}

static cn_status key_at(conv *c, const struct cv_items *items, int64_t k, struct cv_at *at)
{
    struct cv_node entries;
    CN_TRY(node_get(c, items->node, &entries));
    *at = (struct cv_at){.node = entries.first, .vbase = items->vbase, .i = items->start + k};
    return CN_OK;
}

static cn_status value_at(conv *c, const struct cv_items *items, int64_t k, struct cv_at *at)
{
    struct cv_node entries;
    CN_TRY(node_get(c, items->node, &entries));
    *at = (struct cv_at){.node = entries.first + 1, .vbase = items->vbase, .i = items->start + k};
    return CN_OK;
}

/* A map key: a string, not null. */
static cn_status key_text(conv *c, const struct cv_items *items, int64_t k, struct cv_text *t)
{
    struct cv_at at;
    CN_TRY(key_at(c, items, k, &at));
    bool null = false;
    CN_TRY(resolve(c, &at, &null));
    if (null) return reject(c, CN_ERR_IMPORT_CORRUPT, "a map with a null key");
    struct cv_node n;
    CN_TRY(node_get(c, at.node, &n));
    if (!text_kind(n.kind) || n.tag != FMT_TAG_STRING)
        return fatal_row(c, "an Arrow map key of a type that is not a string");
    struct cv_view v;
    CN_TRY(view_at(c, at.vbase, at.node, &v));
    return text_of(c, &n, &v, at.i, t);
}

static cn_status key_cmp(conv *c, const struct cv_items *items, uint32_t x, uint32_t y, int *order)
{
    struct cv_text a, b;
    CN_TRY(key_text(c, items, x, &a));
    CN_TRY(key_text(c, items, y, &b));
    return text_cmp(c, &a, &b, order);
}

static cn_status sift(conv *c, const struct cv_items *items, uint64_t base, uint64_t root, uint64_t n)
{
    for (;;) {
        uint64_t child = 2 * root + 1;
        if (child >= n) return CN_OK;
        uint32_t cidx = 0, ridx = 0, nxt = 0;
        CN_TRY(pc_array_get(&c->ord, base + child, &cidx));
        if (child + 1 < n) {
            CN_TRY(pc_array_get(&c->ord, base + child + 1, &nxt));
            int order = 0;
            CN_TRY(key_cmp(c, items, cidx, nxt, &order));
            if (order < 0) {
                child++;
                cidx = nxt;
            }
        }
        CN_TRY(pc_array_get(&c->ord, base + root, &ridx));
        int order = 0;
        CN_TRY(key_cmp(c, items, ridx, cidx, &order));
        if (order >= 0) return CN_OK;
        CN_TRY(pc_array_set(&c->ord, base + root, &cidx));
        CN_TRY(pc_array_set(&c->ord, base + child, &ridx));
        root = child;
    }
}

/* Puts a map's entries into ord from base, in key order, with a heapsort; keys are UTF-8 and distinct. */
static cn_status keys_sort(conv *c, const struct cv_items *items, uint64_t base)
{
    const uint64_t n = (uint64_t)items->count;
    for (uint64_t k = 0; k < n; k++) {
        const uint32_t e = (uint32_t)k;
        CN_TRY(pc_array_set(&c->ord, base + k, &e));
        struct cv_text t;
        CN_TRY(key_text(c, items, (int64_t)k, &t));
        bool ok = false;
        CN_TRY(text_utf8(c, &t, &ok));
        if (!ok) return reject(c, CN_ERR_IMPORT_CORRUPT, "a string that is not UTF-8");
    }
    for (uint64_t root = n / 2; root-- > 0;) CN_TRY(sift(c, items, base, root, n));
    for (uint64_t end = n; end > 1; end--) {
        uint32_t first = 0, last = 0;
        CN_TRY(pc_array_get(&c->ord, base, &first));
        CN_TRY(pc_array_get(&c->ord, base + end - 1, &last));
        CN_TRY(pc_array_set(&c->ord, base, &last));
        CN_TRY(pc_array_set(&c->ord, base + end - 1, &first));
        CN_TRY(sift(c, items, base, 0, end - 1));
    }
    for (uint64_t k = 1; k < n; k++) {
        uint32_t prev = 0, cur = 0;
        CN_TRY(pc_array_get(&c->ord, base + k - 1, &prev));
        CN_TRY(pc_array_get(&c->ord, base + k, &cur));
        int order = 0;
        CN_TRY(key_cmp(c, items, prev, cur, &order));
        if (order == 0) {
            return reject(c, CN_ERR_IMPORT_CORRUPT, "a map with a key twice");
        }
    }
    return CN_OK;
}

/* Leaves the key order of the items in ord from ord_top; the caller restores ord_top. */
static cn_status map_order(conv *c, const struct cv_items *items, uint64_t *base)
{
    *base = c->ord_top;
    c->ord_top += (uint64_t)items->count;
    return keys_sort(c, items, *base);
}

/* Scalars and their decimal text. */

void io_arrow_duration(uint8_t *dst, uint32_t *len, int64_t months, int64_t days, int64_t seconds, int64_t nanos)
{
    int32_t rest = (int32_t)base_floor_mod(nanos, 1000000000);
    // Nanoseconds no duration has: the value is refused where it is decoded.
    if (ckd_add(&seconds, seconds, base_floor_div(nanos, 1000000000))) rest = -1;
    dst[0] = FMT_TAG_DURATION;
    memcpy(dst + 1, &months, 8);
    memcpy(dst + 9, &days, 8);
    memcpy(dst + 17, &seconds, 8);
    memcpy(dst + 25, &rest, 4);
    *len = 29;
}

double io_arrow_half(uint16_t h)
{
    const int sign = h >> 15, exp = (h >> 10) & 31, frac = h & 1023;
    const double v = exp == 0    ? frac / 1024.0 / 16384.0
                     : exp == 31 ? (frac ? __builtin_nan("") : __builtin_inf())
                                 : (1 + frac / 1024.0) * (double)(1u << exp) / 32768.0;
    return sign ? -v : v;
}

uint32_t io_arrow_digits(const uint8_t *bytes, uint32_t width, char *out, bool *negative)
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

/* The decimal text of a stored decimal, [-]digits E -scale, as val_dec_parse reads it. */
static uint32_t dec_text(const uint8_t *raw, uint32_t width, int64_t scale, char *text)
{
    char digits[96];
    bool negative = false;
    const uint32_t dl = io_arrow_digits(raw, width, digits, &negative);
    uint32_t n = 0;
    if (negative) text[n++] = '-';
    memcpy(text + n, digits, dl);
    n += dl;
    text[n++] = 'E';
    const int64_t exponent = -scale;
    uint64_t magnitude = exponent < 0 ? (uint64_t)0 - (uint64_t)exponent : (uint64_t)exponent;
    if (exponent < 0) text[n++] = '-';
    char back[24];
    uint32_t b = 0;
    do back[b++] = (char)('0' + magnitude % 10);
    while ((magnitude /= 10) != 0);
    while (b > 0) text[n++] = back[--b];
    return n;
}

static cn_status text_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n);

struct cv_src {
    conv *c;
    struct cv_text t;
};

static cn_status text_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct cv_src *s = src->ctx;
    *n = 0;
    if (off >= s->t.len) return CN_OK;
    const uint64_t left = s->t.len - off;
    uint32_t k = left < cap ? (uint32_t)left : cap;
    if (k > CV_LANE_BYTES) k = CV_LANE_BYTES;
    const uint8_t *p = nullptr;
    CN_TRY(text_piece(s->c, &s->t, off, k, &p));
    memcpy(dst, p, k);
    *n = k;
    return CN_OK;
}

/* The value encoding of a decimal text: its size, and its bytes into dst when dst is given. */
static cn_status decimal_stream(conv *c, const struct cv_text *t, struct cv_src *src, struct base_src *bs,
                                struct val_dec_stream *dec, uint64_t *size)
{
    src->c = c;
    src->t = *t;
    *bs = (struct base_src){.len = t->len, .read_at = text_read_at, .ctx = src};
    if (val_dec_stream_open(dec, bs, size) != CN_OK)
        return reject(c, CN_ERR_IMPORT_CORRUPT, "a decimal column that is not a decimal");
    return CN_OK;
}

static cn_status zoned_put(conv *c, uint16_t zone, int32_t offset, int64_t seconds, uint32_t nanos, uint8_t *dst,
                           uint32_t *len)
{
    if (zone != 0) {
        int32_t o = 0;
        if (val_tz_offset(val_tz_table(), zone, seconds, &o) != CN_OK)
            return reject(c, CN_ERR_IMPORT_CORRUPT, "a timestamp outside the engine's range");
        offset = o;
    }
    dst[0] = FMT_TAG_DATETIME;
    memcpy(dst + 1, &seconds, 8);
    memcpy(dst + 9, &nanos, 4);
    memcpy(dst + 13, &offset, 4);
    memcpy(dst + 17, &zone, 2);
    *len = 19;
    return CN_OK;
}

/* The data bytes of element p in a fixed-width buffer 1. */
static cn_status data_at(conv *c, const struct cv_view *v, int64_t p, uint32_t width, const uint8_t **q)
{
    struct cv_buf b;
    CN_TRY(buf_of(c, v, 1, &b));
    return buf_bytes(c, &b, (uint64_t)p * width, width, q);
}

/* The text of a struct's zone field, looked up in the zone names; a longer name is not a zone. */
static cn_status zone_id(conv *c, const struct cv_node *n, const struct cv_at *at, uint16_t *id)
{
    *id = 0;
    struct cv_text t;
    CN_TRY(field_text(c, n, at, 3, &t));
    if (t.len == 0) return CN_OK;
    char name[CV_DEC_TEXT_BYTES];
    const uint64_t copy = t.len < sizeof name - 1 ? t.len : sizeof name - 1;
    const uint8_t *p = nullptr;
    CN_TRY(text_piece(c, &t, 0, (uint32_t)copy, &p));
    memcpy(name, p, (size_t)copy);
    name[copy] = 0;
    if (t.len > copy || !val_tz_find(val_tz_table(), (cn_slice){(const uint8_t *)name, copy}, id))
        return reject(c, CN_ERR_UNKNOWN_ZONE, "unknown time zone '%.60s'", name);
    return CN_OK;
}

/* Writes a scalar's whole encoding into dst (CV_SMALL_BYTES), or a reject when the engine cannot hold it. */
static cn_status small(conv *c, const struct cv_node *n, const struct cv_at *at, const struct cv_view *v, uint8_t *dst,
                       uint32_t *len)
{
    const int64_t p = at->i;
    const uint8_t *q = nullptr;
    switch ((enum cv_kind)n->kind) {
    case CV_BOOL: {
        struct cv_buf b;
        CN_TRY(buf_of(c, v, 1, &b));
        CN_TRY(buf_bytes(c, &b, (uint64_t)p / 8, 1, &q));
        dst[0] = ((q[0] >> ((uint64_t)p % 8)) & 1) != 0 ? FMT_TAG_TRUE : FMT_TAG_FALSE;
        *len = 1;
        return CN_OK;
    }
    case CV_INT: {
        CN_TRY(data_at(c, v, p, n->width, &q));
        const int64_t x = int_of(q, n->width, n->is_signed);
        if (n->width == 8 && !n->is_signed && x < 0)
            return reject(c, CN_ERR_IMPORT_CORRUPT, "a uint64 value above the integer range");
        dst[0] = FMT_TAG_INTEGER;
        memcpy(dst + 1, &x, 8);
        *len = 9;
        return CN_OK;
    }
    case CV_HALF: {
        CN_TRY(data_at(c, v, p, 2, &q));
        const double f = io_arrow_half((uint16_t)base_le_n(q, 2));
        dst[0] = FMT_TAG_FLOAT;
        memcpy(dst + 1, &f, 8);
        *len = 9;
        return CN_OK;
    }
    case CV_FLOAT: {
        double f = 0;
        CN_TRY(data_at(c, v, p, n->width, &q));
        if (n->width == 4) {
            float x = 0;
            memcpy(&x, q, 4);
            f = x;
        } else {
            memcpy(&f, q, 8);
        }
        dst[0] = FMT_TAG_FLOAT;
        memcpy(dst + 1, &f, 8);
        *len = 9;
        return CN_OK;
    }
    case CV_DECIMAL: {
        CN_TRY(data_at(c, v, p, n->width, &q));
        char text[CV_DEC_TEXT_BYTES];
        const uint32_t tl = dec_text(q, n->width, n->scale, text);
        cn_slice slice = {(const uint8_t *)text, tl};
        struct base_src bs = base_src_slice(&slice);
        struct val_dec_stream dec;
        uint64_t size = 0;
        if (val_dec_stream_open(&dec, &bs, &size) != CN_OK || size > CV_SMALL_BYTES)
            return reject(c, CN_ERR_IMPORT_CORRUPT, "a bad decimal");
        uint32_t got = 0;
        CN_TRY(val_dec_stream_next(&dec, dst, (uint32_t)size, &got));
        *len = got;
        return CN_OK;
    }
    case CV_UUID:
        CN_TRY(data_at(c, v, p, 16, &q));
        dst[0] = FMT_TAG_UUID;
        memcpy(dst + 1, q, 16);
        *len = 17;
        return CN_OK;
    case CV_DATE32:
    case CV_DATE64:
    case CV_DATE_DAYS: {
        const uint32_t width = n->kind == CV_DATE32 ? 4 : 8;
        CN_TRY(data_at(c, v, p, width, &q));
        const int64_t raw = int_of(q, width, true);
        const int64_t days = n->kind == CV_DATE64 ? base_floor_div(raw, 86400000) : raw;
        dst[0] = FMT_TAG_DATE;
        memcpy(dst + 1, &days, 8);
        *len = 9;
        return CN_OK;
    }
    case CV_TIME: {
        CN_TRY(data_at(c, v, p, n->width, &q));
        int64_t nanos = int_of(q, n->width, true);
        if (__builtin_mul_overflow(nanos, 1000000000 / n->per_second, &nanos)) nanos = -1;
        dst[0] = FMT_TAG_LOCAL_TIME;
        memcpy(dst + 1, &nanos, 8);
        *len = 9;
        return CN_OK;
    }
    case CV_TIMESTAMP: {
        CN_TRY(data_at(c, v, p, 8, &q));
        const int64_t raw = int_of(q, 8, true);
        const int64_t seconds = base_floor_div(raw, n->per_second);
        const uint32_t nanos = (uint32_t)(base_floor_mod(raw, n->per_second) * (1000000000 / n->per_second));
        if (n->zoned) return zoned_put(c, n->zone, n->offset, seconds, nanos, dst, len);
        dst[0] = FMT_TAG_LOCAL_DATETIME;
        memcpy(dst + 1, &seconds, 8);
        memcpy(dst + 9, &nanos, 4);
        *len = 13;
        return CN_OK;
    }
    case CV_DURATION: {
        CN_TRY(data_at(c, v, p, 8, &q));
        const int64_t raw = int_of(q, 8, true);
        io_arrow_duration(dst, len, 0, 0, base_floor_div(raw, n->per_second),
                          base_floor_mod(raw, n->per_second) * (1000000000 / n->per_second));
        return CN_OK;
    }
    case CV_MONTHS:
        CN_TRY(data_at(c, v, p, 4, &q));
        io_arrow_duration(dst, len, int_of(q, 4, true), 0, 0, 0);
        return CN_OK;
    case CV_DAY_TIME: {
        CN_TRY(data_at(c, v, p, 8, &q));
        const int64_t days = int_of(q, 4, true), ms = int_of(q + 4, 4, true);
        io_arrow_duration(dst, len, 0, days, base_floor_div(ms, 1000), base_floor_mod(ms, 1000) * 1000000);
        return CN_OK;
    }
    case CV_MONTH_DAY_NANO: {
        CN_TRY(data_at(c, v, p, 16, &q));
        io_arrow_duration(dst, len, int_of(q, 4, true), int_of(q + 4, 4, true), 0, int_of(q + 8, 8, true));
        return CN_OK;
    }
    case CV_S_TIME: {
        int64_t nanos = 0, offset = 0;
        CN_TRY(field_int(c, n, at, 0, 8, &nanos));
        CN_TRY(field_int(c, n, at, 1, 4, &offset));
        dst[0] = FMT_TAG_TIME;
        memcpy(dst + 1, &nanos, 8);
        const int32_t o = (int32_t)offset;
        memcpy(dst + 9, &o, 4);
        *len = 13;
        return CN_OK;
    }
    case CV_S_LDT: {
        int64_t seconds = 0, nanos = 0;
        CN_TRY(field_int(c, n, at, 0, 8, &seconds));
        CN_TRY(field_int(c, n, at, 1, 4, &nanos));
        const uint32_t ns = (uint32_t)nanos;
        dst[0] = FMT_TAG_LOCAL_DATETIME;
        memcpy(dst + 1, &seconds, 8);
        memcpy(dst + 9, &ns, 4);
        *len = 13;
        return CN_OK;
    }
    case CV_S_DT: {
        int64_t local = 0, nanos = 0, offset = 0;
        CN_TRY(field_int(c, n, at, 0, 8, &local));
        CN_TRY(field_int(c, n, at, 1, 4, &nanos));
        CN_TRY(field_int(c, n, at, 2, 4, &offset));
        uint16_t id = 0;
        CN_TRY(zone_id(c, n, at, &id));
        const uint32_t ns = (uint32_t)nanos;
        const int32_t o = (int32_t)offset;
        int64_t seconds = 0;
        if (ckd_sub(&seconds, local, offset)) seconds = INT64_MAX; // refused as any instant out of range
        return zoned_put(c, id, o, seconds, ns, dst, len);
    }
    case CV_S_DURATION: {
        int64_t months = 0, days = 0, seconds = 0, nanos = 0;
        CN_TRY(field_int(c, n, at, 0, 8, &months));
        CN_TRY(field_int(c, n, at, 1, 8, &days));
        CN_TRY(field_int(c, n, at, 2, 8, &seconds));
        CN_TRY(field_int(c, n, at, 3, 4, &nanos));
        io_arrow_duration(dst, len, months, days, seconds, nanos);
        return CN_OK;
    }
    default: return fatal_row(c, "an Arrow array breaks its layout");
    }
}

/* Measuring and encoding: a value's size is known before its first byte is written. */

enum { SHAPE_SMALL, SHAPE_TEXT, SHAPE_VECTOR, SHAPE_DECIMAL, SHAPE_CONTAINER };

static uint8_t shape_of(uint8_t kind)
{
    switch ((enum cv_kind)kind) {
    case CV_TEXT:
    case CV_TEXT_VIEW:
    case CV_FIXED_BYTES:
    case CV_S_RDF: return SHAPE_TEXT;
    case CV_VECTOR: return SHAPE_VECTOR;
    case CV_DECIMAL_TEXT: return SHAPE_DECIMAL;
    case CV_LIST:
    case CV_LIST_VIEW:
    case CV_FIXED_LIST:
    case CV_MAP:
    case CV_STRUCT: return SHAPE_CONTAINER;
    default: return SHAPE_SMALL;
    }
}

static uint32_t elem_width(uint8_t elem)
{
    return elem == FMT_VEC_F16 ? 2 : elem == FMT_VEC_F32 ? 4 : elem == FMT_VEC_F64 ? 8 : 1;
}

/* A container in progress. The frame stack c->frames holds the containers on the way down, so a value of any depth is
 * measured and encoded without recursion. */
struct cv_frame {
    struct cv_at at;
    struct cv_node n;
    struct cv_items items;
    uint64_t cursor;   /* the next child */
    uint64_t sum;      /* the children's bytes so far */
    uint64_t base;     /* a map's key order, from c->ord at base */
    uint64_t overhead; /* the key bytes written before this container in its parent */
};

enum { VE_NULL, VE_LEAF, VE_CONTAINER };

/* A container's encoding: a tag, a count and the byte length of its children, then the children. */
static uint64_t box_len(int64_t count, uint64_t sum)
{
    return 1 + base_leb128_size((uint64_t)count) + base_leb128_size(sum) + sum;
}

static cn_status leaf_size(conv *c, struct cv_node *n, struct cv_at *at, uint64_t *size)
{
    struct cv_view v;
    CN_TRY(view_at(c, at->vbase, at->node, &v));
    switch (shape_of(n->kind)) {
    case SHAPE_SMALL: {
        uint8_t enc[CV_SMALL_BYTES];
        uint32_t len = 0;
        CN_TRY(small(c, n, at, &v, enc, &len));
        base_cursor cur = {enc, enc + len};
        val_ref value;
        if (!val_decode(&cur, &value)) return reject(c, CN_ERR_IMPORT_CORRUPT, "a value outside the engine's range");
        *size = len;
        return CN_OK;
    }
    case SHAPE_TEXT: {
        struct cv_text t;
        CN_TRY(text_value(c, n, at, &v, &t));
        if (t.tag != FMT_TAG_BYTES) {
            bool ok = false;
            CN_TRY(text_utf8(c, &t, &ok));
            if (!ok) return reject(c, CN_ERR_IMPORT_CORRUPT, "a string that is not UTF-8");
        }
        *size = 1 + base_leb128_size(t.len) + t.len;
        return CN_OK;
    }
    case SHAPE_VECTOR: {
        struct cv_items items;
        CN_TRY(items_of(c, n, &v, at->vbase, at->i, &items));
        struct cv_view child;
        CN_TRY(view_at(c, at->vbase, n->first, &child));
        for (int64_t k = 0; k < items.count; k++) {
            bool bit = false;
            CN_TRY(is_null(c, &child, items.start + k, &bit));
            if (bit) return reject(c, CN_ERR_IMPORT_CORRUPT, "a vector with a null element");
        }
        *size = 6 + (uint64_t)items.count * elem_width(n->elem);
        return CN_OK;
    }
    case SHAPE_DECIMAL: {
        struct cv_text t;
        CN_TRY(text_of(c, n, &v, at->i, &t));
        struct cv_src src;
        struct base_src bs;
        struct val_dec_stream dec;
        CN_TRY(decimal_stream(c, &t, &src, &bs, &dec, size));
        return CN_OK;
    }
    default: return fatal_row(c, "an Arrow array breaks its layout");
    }
}

static cn_status frame_open(conv *c, struct cv_at at, struct cv_node *n, struct cv_view *v, struct cv_frame *f)
{
    *f = (struct cv_frame){.at = at, .n = *n};
    if (n->kind == CV_STRUCT) {
        f->items.count = n->n_kids;
        return CN_OK;
    }
    CN_TRY(items_of(c, n, v, at.vbase, at.i, &f->items));
    if (n->kind == CV_MAP) CN_TRY(map_order(c, &f->items, &f->base));
    return CN_OK;
}

/* Child k of a container is a field of a struct (its index in c->orders), a map entry (its index in c->ord) or a list
 * element. The index names the child for child_place, key_size and key_out. */
static cn_status child_index(conv *c, struct cv_frame *f, uint64_t k, uint64_t *idx)
{
    if (f->n.kind == CV_STRUCT) {
        uint32_t field = 0;
        CN_TRY(pc_array_get(&c->orders, f->n.order + k, &field));
        *idx = field;
        return CN_OK;
    }
    if (f->n.kind == CV_MAP) {
        uint32_t entry = 0;
        CN_TRY(pc_array_get(&c->ord, f->base + k, &entry));
        *idx = entry;
        return CN_OK;
    }
    *idx = k;
    return CN_OK;
}

static cn_status child_place(conv *c, struct cv_frame *f, uint64_t idx, struct cv_at *child)
{
    if (f->n.kind == CV_STRUCT) {
        *child = (struct cv_at){.node = f->n.first + (uint32_t)idx, .vbase = f->at.vbase, .i = f->at.i};
        return CN_OK;
    }
    if (f->n.kind == CV_MAP) return value_at(c, &f->items, (int64_t)idx, child);
    *child = (struct cv_at){.node = f->items.node, .vbase = f->items.vbase, .i = f->items.start + (int64_t)idx};
    return CN_OK;
}

static cn_status key_size(conv *c, struct cv_frame *f, uint64_t idx, uint64_t *size)
{
    *size = 0;
    if (f->n.kind == CV_STRUCT) {
        struct cv_node kn;
        CN_TRY(node_get(c, f->n.first + (uint32_t)idx, &kn));
        *size = base_leb128_size(kn.name_len) + kn.name_len;
    } else if (f->n.kind == CV_MAP) {
        struct cv_text key;
        CN_TRY(key_text(c, &f->items, (int64_t)idx, &key));
        *size = base_leb128_size(key.len) + key.len;
    }
    return CN_OK;
}

/* The child's size or, for a child that is a container (VE_CONTAINER), the frame that the caller walks. */
static cn_status value_enter(conv *c, struct cv_at *at, uint8_t *kind, uint64_t *size, struct cv_frame *f)
{
    bool null = false;
    CN_TRY(resolve(c, at, &null));
    if (null) {
        *kind = VE_NULL;
        *size = 1;
        return CN_OK;
    }
    struct cv_node n;
    CN_TRY(node_get(c, at->node, &n));
    if (shape_of(n.kind) != SHAPE_CONTAINER) {
        *kind = VE_LEAF;
        return leaf_size(c, &n, at, size);
    }
    struct cv_view v;
    CN_TRY(view_at(c, at->vbase, at->node, &v));
    *kind = VE_CONTAINER;
    return frame_open(c, *at, &n, &v, f);
}

/* The total bytes of root's children; each container below it is entered and left on the frame stack. */
static cn_status frame_sum(conv *c, struct cv_frame *root, uint64_t *sum)
{
    const uint64_t floor = c->n_frames;
    CN_TRY(pc_array_set(&c->frames, floor, root));
    c->n_frames = floor + 1;
    while (c->n_frames > floor) {
        // A list of nulls has a count and no bytes, so one row can be any number of steps.
        CN_TRY(io_cancelled(c->ctx));
        const uint64_t top = c->n_frames - 1;
        struct cv_frame cur;
        CN_TRY(pc_array_get(&c->frames, top, &cur));
        if (cur.cursor == (uint64_t)cur.items.count) {
            c->n_frames--;
            if (top == floor) {
                *sum = cur.sum;
                continue;
            }
            struct cv_frame parent;
            CN_TRY(pc_array_get(&c->frames, top - 1, &parent));
            parent.sum += cur.overhead + box_len(cur.items.count, cur.sum);
            CN_TRY(pc_array_set(&c->frames, top - 1, &parent));
            continue;
        }
        uint64_t idx = 0;
        CN_TRY(child_index(c, &cur, cur.cursor, &idx));
        cur.cursor++;
        CN_TRY(pc_array_set(&c->frames, top, &cur));
        uint64_t key = 0;
        CN_TRY(key_size(c, &cur, idx, &key));
        struct cv_at child = {0};
        CN_TRY(child_place(c, &cur, idx, &child));
        uint8_t kind = VE_NULL;
        uint64_t leaf = 0;
        struct cv_frame next;
        CN_TRY(value_enter(c, &child, &kind, &leaf, &next));
        if (kind == VE_CONTAINER) {
            next.overhead = key;
            CN_TRY(pc_array_set(&c->frames, c->n_frames, &next));
            c->n_frames++;
        } else {
            cur.sum += key + leaf;
            CN_TRY(pc_array_set(&c->frames, top, &cur));
        }
    }
    return CN_OK;
}

/* The encoded size of a value. Map keys are ordered in c->ord from c->ord_top, which only grows within a cell. */
static cn_status measure(conv *c, struct cv_at at, uint64_t *size)
{
    uint8_t kind = VE_NULL;
    struct cv_frame root;
    CN_TRY(value_enter(c, &at, &kind, size, &root));
    if (kind != VE_CONTAINER) return CN_OK;
    uint64_t sum = 0;
    CN_TRY(frame_sum(c, &root, &sum));
    *size = box_len(root.items.count, sum);
    return CN_OK;
}

/* Writes: a value's bytes go out as they are encoded; a large value is a LONG cell, with its tag first. */

static cn_status enc_put(conv *c, struct cv_emit_state *e, const uint8_t *p, uint64_t n)
{
    if (n == 0) return CN_OK;
    e->written += n;
    if (e->long_cell && e->first) {
        uint8_t head[10];
        head[0] = IO_ARROW_LONG;
        head[1] = p[0];
        base_put_le64(head + 2, e->size - 1);
        CN_TRY(out_put(c, head, 10));
        e->first = false;
        p++;
        n--;
    }
    e->first = false;
    return out_put(c, p, n);
}

static cn_status enc_leb(conv *c, struct cv_emit_state *e, uint64_t v)
{
    uint8_t b[10];
    uint32_t n = 0;
    do {
        uint8_t x = (uint8_t)(v & 0x7F);
        v >>= 7;
        if (v != 0) x |= 0x80;
        b[n++] = x;
    } while (v != 0);
    return enc_put(c, e, b, n);
}

static cn_status text_out(conv *c, struct cv_emit_state *e, const struct cv_text *t)
{
    for (uint64_t done = 0; done < t->len;) {
        const uint32_t k = t->len - done < CV_PIECE_BYTES ? (uint32_t)(t->len - done) : CV_PIECE_BYTES;
        const uint8_t *p = nullptr;
        CN_TRY(text_piece(c, t, done, k, &p));
        CN_TRY(enc_put(c, e, p, k));
        done += k;
    }
    return CN_OK;
}

static cn_status name_out(conv *c, struct cv_emit_state *e, uint64_t pos, uint64_t len)
{
    for (uint64_t done = 0; done < len;) {
        const uint32_t k = len - done < CV_PIECE_BYTES ? (uint32_t)(len - done) : CV_PIECE_BYTES;
        const uint8_t *p = nullptr;
        CN_TRY(fetch(c, &c->meta, 0, pos + done, k, &p));
        CN_TRY(enc_put(c, e, p, k));
        done += k;
    }
    return CN_OK;
}

static cn_status vector_out(conv *c, const struct cv_node *n, const struct cv_at *at, const struct cv_view *v,
                            struct cv_emit_state *e)
{
    struct cv_items items;
    CN_TRY(items_of(c, n, v, at->vbase, at->i, &items));
    struct cv_view child;
    CN_TRY(view_at(c, at->vbase, n->first, &child));
    struct cv_buf b;
    CN_TRY(buf_of(c, &child, 1, &b));
    const uint32_t w = elem_width(n->elem);
    const uint32_t dim = (uint32_t)items.count;
    const uint8_t head[6] = {FMT_TAG_VECTOR,      n->elem, (uint8_t)dim, (uint8_t)(dim >> 8), (uint8_t)(dim >> 16),
                             (uint8_t)(dim >> 24)};
    CN_TRY(enc_put(c, e, head, 6));
    const uint64_t total = (uint64_t)dim * w;
    for (uint64_t done = 0; done < total;) {
        const uint32_t k = total - done < CV_PIECE_BYTES ? (uint32_t)(total - done) : CV_PIECE_BYTES;
        const uint8_t *p = nullptr;
        CN_TRY(buf_bytes(c, &b, (uint64_t)items.start * w + done, k, &p));
        CN_TRY(enc_put(c, e, p, k));
        done += k;
    }
    return CN_OK;
}

static cn_status decimal_out(conv *c, const struct cv_node *n, const struct cv_at *at, const struct cv_view *v,
                             struct cv_emit_state *e)
{
    struct cv_text t;
    CN_TRY(text_of(c, n, v, at->i, &t));
    struct cv_src src;
    struct base_src bs;
    struct val_dec_stream dec;
    uint64_t size = 0;
    CN_TRY(decimal_stream(c, &t, &src, &bs, &dec, &size));
    for (;;) {
        uint32_t got = 0;
        CN_TRY(val_dec_stream_next(&dec, c->dec_out, CV_PIECE_BYTES, &got));
        CN_TRY(enc_put(c, e, c->dec_out, got));
        if (got < CV_PIECE_BYTES) break;
    }
    return CN_OK;
}

/* A leaf's whole encoding. */
static cn_status leaf_emit(conv *c, struct cv_at *at, struct cv_emit_state *e)
{
    struct cv_node n;
    CN_TRY(node_get(c, at->node, &n));
    struct cv_view v;
    CN_TRY(view_at(c, at->vbase, at->node, &v));
    switch (shape_of(n.kind)) {
    case SHAPE_SMALL: {
        uint8_t enc[CV_SMALL_BYTES];
        uint32_t len = 0;
        CN_TRY(small(c, &n, at, &v, enc, &len));
        return enc_put(c, e, enc, len);
    }
    case SHAPE_TEXT: {
        struct cv_text t;
        CN_TRY(text_value(c, &n, at, &v, &t));
        const uint8_t tag = t.tag;
        CN_TRY(enc_put(c, e, &tag, 1));
        CN_TRY(enc_leb(c, e, t.len));
        return text_out(c, e, &t);
    }
    case SHAPE_VECTOR: return vector_out(c, &n, at, &v, e);
    case SHAPE_DECIMAL: return decimal_out(c, &n, at, &v, e);
    default: return fatal_row(c, "an Arrow array breaks its layout");
    }
}

static cn_status key_out(conv *c, struct cv_emit_state *e, struct cv_frame *f, uint64_t idx)
{
    if (f->n.kind == CV_STRUCT) {
        struct cv_node kn;
        CN_TRY(node_get(c, f->n.first + (uint32_t)idx, &kn));
        CN_TRY(enc_leb(c, e, kn.name_len));
        return name_out(c, e, kn.name, kn.name_len);
    }
    if (f->n.kind == CV_MAP) {
        struct cv_text key;
        CN_TRY(key_text(c, &f->items, (int64_t)idx, &key));
        CN_TRY(enc_leb(c, e, key.len));
        return text_out(c, e, &key);
    }
    return CN_OK;
}

/* A container's header, which its children follow in order. */
static cn_status header_put(conv *c, struct cv_node *n, int64_t count, uint64_t sum, struct cv_emit_state *e)
{
    const uint8_t tag = (n->kind == CV_MAP || n->kind == CV_STRUCT) ? FMT_TAG_MAP : n->tag;
    CN_TRY(enc_put(c, e, &tag, 1));
    CN_TRY(enc_leb(c, e, (uint64_t)count));
    return enc_leb(c, e, sum);
}

/* Writes a value's whole encoding. A container's children are walked on the frame stack, and each container's size is
 * taken before its header is written. */
static cn_status encode(conv *c, struct cv_at at, struct cv_emit_state *e)
{
    uint8_t kind = VE_NULL;
    uint64_t leaf = 0;
    struct cv_frame root;
    CN_TRY(value_enter(c, &at, &kind, &leaf, &root));
    if (kind == VE_NULL) {
        const uint8_t tag = FMT_TAG_NULL;
        return enc_put(c, e, &tag, 1);
    }
    if (kind == VE_LEAF) return leaf_emit(c, &at, e);
    uint64_t sum = 0;
    CN_TRY(frame_sum(c, &root, &sum));
    CN_TRY(header_put(c, &root.n, root.items.count, sum, e));
    const uint64_t floor = c->n_frames;
    CN_TRY(pc_array_set(&c->frames, floor, &root));
    c->n_frames = floor + 1;
    while (c->n_frames > floor) {
        const uint64_t top = c->n_frames - 1;
        struct cv_frame cur;
        CN_TRY(pc_array_get(&c->frames, top, &cur));
        if (cur.cursor == (uint64_t)cur.items.count) {
            c->n_frames--;
            continue;
        }
        uint64_t idx = 0;
        CN_TRY(child_index(c, &cur, cur.cursor, &idx));
        cur.cursor++;
        CN_TRY(pc_array_set(&c->frames, top, &cur));
        CN_TRY(key_out(c, e, &cur, idx));
        struct cv_at child = {0};
        CN_TRY(child_place(c, &cur, idx, &child));
        uint8_t child_kind = VE_NULL;
        uint64_t child_leaf = 0;
        struct cv_frame next;
        CN_TRY(value_enter(c, &child, &child_kind, &child_leaf, &next));
        if (child_kind == VE_NULL) {
            const uint8_t tag = FMT_TAG_NULL;
            CN_TRY(enc_put(c, e, &tag, 1));
        } else if (child_kind == VE_LEAF) {
            CN_TRY(leaf_emit(c, &child, e));
        } else {
            uint64_t child_sum = 0;
            CN_TRY(frame_sum(c, &next, &child_sum));
            CN_TRY(header_put(c, &next.n, next.items.count, child_sum, e));
            CN_TRY(pc_array_set(&c->frames, c->n_frames, &next));
            c->n_frames++;
        }
    }
    return CN_OK;
}

/* The rows: the cells of each row are measured, then the row is written, or a reject record in its place. */

static cn_status cell_write(conv *c, struct cv_at at, uint64_t size)
{
    c->ord_top = 0;
    struct cv_emit_state e = {.size = size, .long_cell = size > FMT_INLINE_VALUE_MAX, .first = true};
    if (!e.long_cell) {
        const uint8_t head[3] = {IO_ARROW_INLINE, (uint8_t)size, (uint8_t)(size >> 8)};
        CN_TRY(out_put(c, head, 3));
    }
    CN_TRY(encode(c, at, &e));
    return e.written == size ? CN_OK : fatal_row(c, "an Arrow value whose encoding differs from its measure");
}

static cn_status row_emit(conv *c, uint64_t vbase, int64_t row)
{
    for (uint32_t col = 0; col < c->n_cols; col++) {
        c->ord_top = 0;
        uint64_t size = 0;
        const struct cv_at at = {.node = 1 + col, .vbase = vbase, .i = row};
        const cn_status status = measure(c, at, &size);
        if (status == CN_OK) continue;
        if (!c->bad) return status;
        if (c->bad_fatal) {
            c->bad = false;
            return corrupt(c, c->body_at, c->bad_static);
        }
        c->bad = false;
        const size_t text_len = strlen(c->reason);
        const uint32_t reason_len =
            (uint32_t)base_utf8_keep(c->reason, text_len < IO_ARROW_REASON_MAX ? text_len : IO_ARROW_REASON_MAX);
        const uint32_t code = (uint32_t)status, column = col + 1;
        const uint8_t head[11] = {
            IO_ARROW_REJECT,         (uint8_t)code,       (uint8_t)(code >> 8),      (uint8_t)(code >> 16),
            (uint8_t)(code >> 24),   (uint8_t)column,     (uint8_t)(column >> 8),    (uint8_t)(column >> 16),
            (uint8_t)(column >> 24), (uint8_t)reason_len, (uint8_t)(reason_len >> 8)};
        CN_TRY(out_put(c, head, 11));
        return out_put(c, (const uint8_t *)c->reason, reason_len);
    }
    const uint8_t row_kind = IO_ARROW_ROW;
    CN_TRY(out_put(c, &row_kind, 1));
    for (uint32_t col = 0; col < c->n_cols; col++) {
        const struct cv_at at = {.node = 1 + col, .vbase = vbase, .i = row};
        uint64_t size = 0;
        CN_TRY(measure(c, at, &size));
        CN_TRY(cell_write(c, at, size));
    }
    return CN_OK;
}

static cn_status batch_message(conv *c, const struct cv_msg *m)
{
    if (!c->has_schema) return corrupt(c, m->body, "a record batch before the schema");
    body_drop(c, c->top_body);
    c->top_body = 0;
    // Only a dictionary's views and buffers are read after its message.
    const uint64_t views = c->views_end, bufs = c->bufs_end;
    uint64_t vbase = 0;
    uint32_t body = 0;
    int64_t length = 0;
    CN_TRY(batch_views(c, m, m->header, 1, c->n_cols, &vbase, &body, &length));
    c->top_body = body;
    for (uint32_t col = 0; col < c->n_cols; col++) {
        struct cv_view v;
        CN_TRY(view_at(c, vbase, 1 + col, &v));
        if (v.length != length) return corrupt(c, m->body, "a record batch whose columns differ in length");
    }
    for (int64_t r = 0; r < length; r++) {
        CN_TRY(io_cancelled(c->ctx));
        CN_TRY(row_emit(c, vbase, r));
    }
    c->views_end = views;
    c->bufs_end = bufs;
    return CN_OK;
}

static cn_status open_all(conv *c)
{
    CN_TRY(pc_array_open(&c->nodes, c->ctx, sizeof(struct cv_node), 0));
    CN_TRY(pc_array_open(&c->work, c->ctx, sizeof(struct cv_work), 0));
    CN_TRY(pc_array_open(&c->frames, c->ctx, sizeof(struct cv_frame), 0));
    CN_TRY(pc_array_open(&c->views, c->ctx, sizeof(struct cv_view), 0));
    CN_TRY(pc_array_open(&c->bufs, c->ctx, sizeof(struct cv_buf), 0));
    CN_TRY(pc_array_open(&c->orders, c->ctx, sizeof(uint32_t), 0));
    CN_TRY(pc_array_open(&c->unions, c->ctx, sizeof(struct cv_union), 0));
    CN_TRY(pc_array_open(&c->slots, c->ctx, sizeof(struct cv_slot), 0));
    CN_TRY(pc_array_open(&c->segs, c->ctx, sizeof(struct cv_seg), 0));
    CN_TRY(pc_array_open(&c->bodies, c->ctx, sizeof(struct tmp_stream), 0));
    CN_TRY(pc_array_open(&c->ord, c->ctx, sizeof(uint32_t), 0));
    CN_TRY(cache_open(c, &c->body));
    return cache_open(c, &c->meta);
}

static void close_all(conv *c)
{
    for (uint32_t i = 0; i < c->n_bodies; i++) body_drop(c, i + 1);
    pc_array_close(&c->nodes);
    pc_array_close(&c->views);
    pc_array_close(&c->bufs);
    pc_array_close(&c->orders);
    pc_array_close(&c->unions);
    pc_array_close(&c->slots);
    pc_array_close(&c->segs);
    pc_array_close(&c->bodies);
    pc_array_close(&c->ord);
    pc_array_close(&c->work);
    pc_array_close(&c->frames);
    cache_close(c, &c->body);
    cache_close(c, &c->meta);
}

static cn_status convert(conv *c, bool file)
{
    if (c->src->size != nullptr)
        CN_TRY(c->src->size(c->src->ctx, &c->size));
    else
        c->size = UINT64_MAX;
    static const uint8_t end_kind = IO_ARROW_END;
    uint64_t pos = 0, footer = c->size;
    uint64_t blocks[2] = {0}, left[2] = {0}, fields = 0;
    if (file) {
        if (c->size < CV_FILE_HEAD + CV_FILE_TAIL) return corrupt(c, 0, "an Arrow file too short for its magic");
        const uint8_t *t = nullptr;
        CN_TRY(fetch(c, &c->meta, 0, 0, 6, &t));
        if (memcmp(t, "ARROW1", 6) != 0) return corrupt(c, 0, "an Arrow file without its opening magic");
        CN_TRY(fetch(c, &c->meta, 0, c->size - CV_FILE_TAIL, CV_FILE_TAIL, &t));
        const int64_t footer_len = sign_extend(base_le_n(t, 4), 4);
        if (memcmp(t + 4, "ARROW1", 6) != 0) return corrupt(c, c->size - 6, "an Arrow file without its trailing magic");
        if (footer_len < 0 || (uint64_t)footer_len > c->size - CV_FILE_HEAD - CV_FILE_TAIL)
            return corrupt(c, c->size - CV_FILE_TAIL, "an Arrow file footer past its start");
        footer = c->size - CV_FILE_TAIL - (uint64_t)footer_len;
        c->lo = footer;
        c->hi = c->size - CV_FILE_TAIL;
        uint32_t root;
        CN_TRY(fb_u32(c, footer, &root));
        uint64_t schema, columns;
        CN_TRY(fb_ref(c, footer + root, 1, &schema));
        if (schema == 0) return corrupt(c, footer, "an Arrow footer without a schema");
        CN_TRY(schema_endian(c, schema));
        CN_TRY(fb_vector(c, schema, 1, 4, &columns, &fields));
        for (uint32_t i = 0; i < 2; i++) CN_TRY(fb_vector(c, footer + root, 2 + i, 24, &blocks[i], &left[i]));
        pos = CV_FILE_HEAD;
    }
    for (;;) {
        if (file && pos >= footer) break;
        if (!file && pos == c->size) return corrupt(c, pos, "an Arrow stream without its end marker");
        struct cv_msg m;
        memset(&m, 0, sizeof m);
        bool eos = false;
        CN_TRY(message_read(c, pos, &m, &eos));
        if (eos) {
            if (m.next != footer) return corrupt(c, pos, "bytes after the Arrow end marker");
            break;
        }
        if (m.next > footer) return corrupt(c, pos, "an Arrow message past the footer");
        // The footer stores the dictionary blocks and the record blocks in two separate vectors.
        if (file && (m.type == 2 || m.type == 3)) {
            const uint32_t i = m.type - 2;
            if (left[i] == 0) return corrupt(c, pos, "an Arrow batch missing from the footer");
            const uint8_t *block;
            CN_TRY(fetch(c, &c->meta, 0, blocks[i], 24, &block));
            if (base_le_n(block, 8) != pos || base_le_n(block + 8, 4) != m.body - pos ||
                base_le_n(block + 16, 8) != m.body_len)
                return corrupt(c, blocks[i], "an Arrow footer block differs from its batch");
            blocks[i] += 24;
            left[i]--;
        }
        switch (m.type) {
        case 1:
            if (c->has_schema) return corrupt(c, pos, "an Arrow stream with a second schema");
            CN_TRY(schema_build(c, &m));
            c->has_schema = true;
            break;
        case 2:
            if (!c->has_schema) return corrupt(c, pos, "a dictionary before the schema");
            CN_TRY(dict_message(c, &m));
            break;
        case 3: CN_TRY(batch_message(c, &m)); break;
        default: return unsupported(c, "an Arrow IPC message the reader does not take");
        }
        pos = m.next;
    }
    if (!c->has_schema) return corrupt(c, 0, "an Arrow stream without its schema");
    if (file && (left[0] || left[1] || fields != c->n_cols))
        return corrupt(c, footer, "an Arrow footer differs from its messages");
    return out_put(c, &end_kind, 1);
}

cn_status io_conv_arrow_ipc(struct run_ctx *ctx, struct io_source *src, bool file, struct tmp_stream *out,
                            struct io_conv_error *err)
{
    err->offset = 0;
    err->reason = nullptr;
    mem_slab slab = {0};
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    conv *c = slab.ptr;
    memset(c, 0, sizeof *c);
    c->ctx = ctx;
    c->src = src;
    c->out = out;
    c->err = err;
    cn_status status = open_all(c);
    if (status == CN_OK) status = convert(c, file);
    if (status == CN_ERR_IMPORT_CORRUPT && err->reason == nullptr && c->bad) {
        err->offset = c->body_at;
        err->reason = c->bad_static != nullptr ? c->bad_static : "an Arrow record that breaks its layout";
    }
    close_all(c);
    mem_slab_put(ctx->runtime, ctx->account, slab);
    return status;
}
