/* GraphML 1.0 as JSON Lines: one object per node, or with edges one per edge, in document order. The document is read
 * forward once. An object's members are written as its data arrives and its defaults at its end. A nested graph is
 * written to temp while it is open and copied after its node's object, which keeps the objects in document order.
 * Text a value must be checked whole for (numbers, booleans) and every key's text are kept in one temp stream. */
#include "io_conv.h"
#include "io_xml.h"
#include "mem.h"

#include <string.h>

#define GML_NS "http://graphml.graphdrawing.org/xmlns"

enum : uint32_t { BUCKETS = 1024, OBUF_BYTES = MEM_SLAB_BYTES, SCRATCH = 512 };
enum : uint8_t { K_NODE = 1, K_EDGE = 2, K_GRAPH = 4, K_ALL = 7, K_SKIPPED = 8 };
enum : uint8_t { T_STRING, T_BOOL, T_INT, T_FLOAT };
enum : uint8_t {
    EL_OTHER,
    EL_GRAPHML,
    EL_KEY,
    EL_GRAPH,
    EL_NODE,
    EL_EDGE,
    EL_HYPER,
    EL_DATA,
    EL_DEFAULT,
    EL_DESC,
    EL_PORT,
    EL_UNKNOWN,
};
enum : uint8_t { F_ROOT, F_GRAPH, F_NODE, F_EDGE, F_KEY, F_DATA, F_DEFAULT, F_SKIP };
enum : uint16_t {
    OP_XML = 1,
    OP_OBUF = 2,
    OP_VALS = 4,
    OP_FRAMES = 8,
    OP_KEYS = 16,
    OP_HEADS = 32,
    OP_HELD = 64,
    OP_PEND = 128,
    OP_CELLS = 256
};

/* A span of the vals stream, which holds every id, name, default and value that the converter keeps. */
struct vspan {
    uint64_t off;
    uint64_t len;
};

/* The value that one declared key got on the object numbered serial, held until the object is written. */
struct gcell {
    struct vspan text;
    uint64_t off;
    uint64_t serial;
};

struct gkey {
    struct vspan id, name, def;
    uint64_t hash, stamp, def_off;
    uint64_t next; /* index + 1 of the next key in the bucket; 0 at its end */
    uint8_t kind, type;
    bool has_def;
};

struct gframe {
    struct vspan id;   /* KEY */
    struct vspan name; /* KEY */
    struct vspan text; /* KEY: the default; DEFAULT: its text; DATA: the value */
    uint64_t off;      /* the element's first byte */
    uint64_t serial;   /* NODE, EDGE: the object's serial */
    uint64_t key;      /* DATA: the key's index */
    uint64_t pend;     /* NODE: the nested segments waiting before it */
    uint64_t def_off;  /* KEY: the default element's first byte */
    uint8_t kind;
    uint8_t type;     /* KEY, DATA */
    uint8_t for_kind; /* KEY */
    bool first;       /* NODE, EDGE: no member written yet */
    bool has_child;   /* DATA: an element inside it */
    bool nonws;       /* DATA: text other than white space */
    bool has_name;    /* KEY */
    bool has_def;     /* KEY */
    bool nested;      /* GRAPH inside a node */
};

struct gx {
    struct run_ctx *run;
    const struct io_options *opt;
    struct io_conv_error *err;
    struct tmp_stream *out;
    struct io_conv_in in;
    struct io_xml xml;
    struct tmp_stream vals; /* every span: ids, names, defaults, and the values of numbers and booleans */
    struct tmp_stream cur;  /* the nested segment being written, while depth > 0 */
    struct pc_array frames;
    struct pc_array keys;
    struct pc_array cells; /* one per declared key, indexed as keys are */
    struct pc_array heads;
    struct pc_stack held; /* the enclosing segments of cur, innermost last */
    struct pc_array pend; /* closed nested segments, TMP_SAVED_BYTES each, waiting for their node */
    mem_slab obuf;
    uint64_t serial, n_frames, n_keys, n_pend, depth;
    uint32_t olen;
    uint16_t open;
    bool edges;
    bool dry; /* output of the object being written is suppressed; its checks still run */
    bool graph_seen;
};

static_assert(sizeof(struct gframe) <= PC_ELEM_MAX);
static_assert(sizeof(struct gx) <= MEM_SLAB_BYTES);

/* A view of the len bytes of src from pos; io_nt_at reads it through its own buffer. */
static struct io_nt_line view(const struct io_nt_line *src, uint64_t pos, uint64_t len)
{
    struct io_nt_line v = *src;
    if (v.mem != nullptr)
        v.mem += pos;
    else
        v.off += pos;
    v.len = len;
    v.buf_pos = 0;
    v.buf_len = 0;
    return v;
}

static struct io_nt_line lit_line(const char *s)
{
    return (struct io_nt_line){.mem = (const uint8_t *)s, .len = strlen(s), .status = CN_OK};
}

static struct io_nt_line vals_line(struct gx *g, struct vspan s)
{
    return (struct io_nt_line){.stream = &g->vals, .off = s.off, .len = s.len, .status = CN_OK};
}

static cn_status byte_at(struct io_nt_line *v, uint64_t pos, int *b)
{
    *b = io_nt_at(v, pos);
    if (*b >= 0) return CN_OK;
    return v->status != CN_OK ? v->status : CN_ERR_CORRUPT_TEMP;
}

static bool is_space(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* Whether the bytes of v are lit; with fold, ASCII letters compare without case. */
static bool bytes_is(struct io_nt_line *v, const char *lit, bool fold)
{
    if (v->len != strlen(lit)) return false;
    for (uint64_t i = 0; i < v->len; i++) {
        int c = io_nt_at(v, i);
        if (fold && c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != (unsigned char)lit[i]) return false;
    }
    return true;
}

static cn_status same(struct io_nt_line *a, struct io_nt_line *b, bool *eq)
{
    *eq = a->len == b->len;
    for (uint64_t i = 0; *eq && i < a->len; i++) {
        int x = 0, y = 0;
        CN_TRY(byte_at(a, i, &x));
        CN_TRY(byte_at(b, i, &y));
        *eq = x == y;
    }
    return CN_OK;
}

static cn_status hash_of(struct io_nt_line *v, uint64_t *h)
{
    uint64_t x = 1469598103934665603ull;
    for (uint64_t i = 0; i < v->len; i++) {
        int c = 0;
        CN_TRY(byte_at(v, i, &c));
        x ^= (uint64_t)c;
        x *= 1099511628211ull;
    }
    *h = x;
    return CN_OK;
}

static cn_status fail(struct gx *g, uint64_t off, const char *why)
{
    *g->err = (struct io_conv_error){.offset = off, .reason = why};
    return CN_ERR_IMPORT_CORRUPT;
}

static cn_status fail_as(struct gx *g, cn_status code, uint64_t off, const char *why)
{
    *g->err = (struct io_conv_error){.offset = off, .reason = why};
    return code;
}

static struct tmp_stream *sink(struct gx *g)
{
    return g->depth > 0 ? &g->cur : g->out;
}

static cn_status flush(struct gx *g)
{
    if (g->olen == 0) return CN_OK;
    cn_status s = tmp_stream_append(sink(g), (cn_slice){(const uint8_t *)g->obuf.ptr, g->olen});
    g->olen = 0;
    return s;
}

static cn_status put(struct gx *g, uint8_t b)
{
    if (g->dry) return CN_OK;
    if (g->olen == OBUF_BYTES) CN_TRY(flush(g));
    ((uint8_t *)g->obuf.ptr)[g->olen++] = b;
    return CN_OK;
}

static cn_status put_lit(struct gx *g, const char *s)
{
    for (const char *p = s; *p != '\0'; p++) CN_TRY(put(g, (uint8_t)*p));
    return CN_OK;
}

static cn_status sep(struct gx *g, bool *first)
{
    if (!*first) CN_TRY(put(g, ','));
    *first = false;
    return CN_OK;
}

/* Writes the bytes of v as the inside of a JSON string. */
static cn_status put_escaped(struct gx *g, struct io_nt_line *v)
{
    static const char hex[] = "0123456789abcdef";
    for (uint64_t i = 0; i < v->len; i++) {
        int c = 0;
        CN_TRY(byte_at(v, i, &c));
        switch (c) {
        case '"': CN_TRY(put_lit(g, "\\\"")); break;
        case '\\': CN_TRY(put_lit(g, "\\\\")); break;
        case '\n': CN_TRY(put_lit(g, "\\n")); break;
        case '\r': CN_TRY(put_lit(g, "\\r")); break;
        case '\t': CN_TRY(put_lit(g, "\\t")); break;
        case '\b': CN_TRY(put_lit(g, "\\b")); break;
        case '\f': CN_TRY(put_lit(g, "\\f")); break;
        default:
            if (c < 0x20) {
                CN_TRY(put_lit(g, "\\u00"));
                CN_TRY(put(g, (uint8_t)hex[c >> 4]));
                CN_TRY(put(g, (uint8_t)hex[c & 15]));
            } else {
                CN_TRY(put(g, (uint8_t)c));
            }
        }
    }
    return CN_OK;
}

static cn_status trim(struct io_nt_line *v, uint64_t *from, uint64_t *to)
{
    int c = 0;
    *from = 0;
    *to = v->len;
    while (*from < *to) {
        CN_TRY(byte_at(v, *from, &c));
        if (!is_space(c)) break;
        (*from)++;
    }
    while (*to > *from) {
        CN_TRY(byte_at(v, *to - 1, &c));
        if (!is_space(c)) break;
        (*to)--;
    }
    return CN_OK;
}

static cn_status put_bool(struct gx *g, struct io_nt_line *w, const char **why)
{
    char word[6] = {0};
    if (w->len == 4 || w->len == 5) {
        for (uint64_t i = 0; i < w->len; i++) {
            int c = 0;
            CN_TRY(byte_at(w, i, &c));
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            word[i] = (char)c;
        }
    }
    if (strcmp(word, "true") == 0) return put_lit(g, "true");
    if (strcmp(word, "false") == 0) return put_lit(g, "false");
    *why = "a GraphML boolean that is not true or false";
    return CN_ERR_IMPORT_CORRUPT;
}

/* An optional sign and digits, written in decimal without leading zeros; a value outside the 64-bit range is
 * refused. */
static cn_status put_int(struct gx *g, struct io_nt_line *w, const char **why)
{
    static const char not_int[] = "a GraphML int or long that is not an integer";
    static const char range[] = "a GraphML integer out of the 64-bit range";
    uint64_t i = 0, mag = 0, n = 0;
    int c = 0;
    bool neg = false;
    if (w->len > 0) {
        CN_TRY(byte_at(w, 0, &c));
        if (c == '+' || c == '-') {
            neg = c == '-';
            i = 1;
        }
    }
    const uint64_t limit = neg ? (1ull << 63) : (1ull << 63) - 1;
    for (; i < w->len; i++, n++) {
        CN_TRY(byte_at(w, i, &c));
        if (c < '0' || c > '9') {
            *why = not_int;
            return CN_ERR_IMPORT_CORRUPT;
        }
        const uint64_t d = (uint64_t)(c - '0');
        if (mag > (limit - d) / 10) {
            *why = range;
            return CN_ERR_IMPORT_CORRUPT;
        }
        mag = mag * 10 + d;
    }
    if (n == 0) {
        *why = not_int;
        return CN_ERR_IMPORT_CORRUPT;
    }
    const bool zero = mag == 0;
    uint8_t digits[24];
    uint32_t k = 0;
    do {
        digits[k++] = (uint8_t)('0' + mag % 10);
        mag /= 10;
    } while (mag != 0);
    if (neg && !zero) CN_TRY(put(g, '-'));
    while (k > 0) CN_TRY(put(g, digits[--k]));
    return CN_OK;
}

/* A decimal float as a JSON number: the digits are kept, a leading zero is written where the integer part is empty, a
 * point is written only before a fraction digit, and the exponent stays as written. NaN, INF and values past the double
 * range have no JSON form. */
static cn_status put_float(struct gx *g, struct io_nt_line *w, const char **why)
{
    static const char not_decimal[] = "a GraphML float that is not a decimal number";
    static const char no_hold[] = "a GraphML float the JSON form cannot hold";
    enum : uint8_t { S_INT, S_FRAC, S_EXP };
    uint64_t i = 0;
    int c = 0;
    bool neg = false;
    if (w->len > 0) {
        CN_TRY(byte_at(w, 0, &c));
        if (c == '+' || c == '-') {
            neg = c == '-';
            i = 1;
        }
    }
    struct io_nt_line rest = view(w, i, w->len - i);
    if (bytes_is(&rest, "nan", true) || bytes_is(&rest, "inf", true) || bytes_is(&rest, "infinity", true)) {
        *why = no_hold;
        return CN_ERR_IMPORT_CORRUPT;
    }
    if (neg) CN_TRY(put(g, '-'));
    uint8_t st = S_INT;
    bool wrote = false, dot = false, after_e = false, exp_neg = false, any_nz = false;
    uint64_t nint = 0, nfrac = 0, int_nz = 0, lead0 = 0, nexp = 0, exp = 0;
    for (; i < w->len; i++) {
        CN_TRY(byte_at(w, i, &c));
        const bool was_e = after_e;
        after_e = false;
        if (c >= '0' && c <= '9') {
            if (st == S_EXP) {
                nexp++;
                if (exp < 1000000000u) exp = exp * 10 + (uint64_t)(c - '0');
                CN_TRY(put(g, (uint8_t)c));
            } else if (st == S_FRAC) {
                nfrac++;
                if (c != '0')
                    any_nz = true;
                else if (!any_nz)
                    lead0++;
                if (!dot) {
                    CN_TRY(put(g, '.'));
                    dot = true;
                }
                CN_TRY(put(g, (uint8_t)c));
            } else {
                nint++;
                if (!wrote && c == '0') continue;
                wrote = true;
                int_nz++;
                if (c != '0') any_nz = true;
                CN_TRY(put(g, (uint8_t)c));
            }
        } else if (c == '.' && st == S_INT) {
            if (!wrote) {
                CN_TRY(put(g, '0'));
                wrote = true;
            }
            st = S_FRAC;
        } else if ((c == 'e' || c == 'E') && st != S_EXP) {
            if (!wrote) {
                CN_TRY(put(g, '0'));
                wrote = true;
            }
            CN_TRY(put(g, 'e'));
            st = S_EXP;
            after_e = true;
        } else if ((c == '+' || c == '-') && was_e) {
            if (c == '-') {
                exp_neg = true;
                CN_TRY(put(g, '-'));
            }
        } else {
            *why = not_decimal;
            return CN_ERR_IMPORT_CORRUPT;
        }
    }
    if (nint + nfrac == 0 || (st == S_EXP && nexp == 0)) {
        *why = not_decimal;
        return CN_ERR_IMPORT_CORRUPT;
    }
    if (st == S_INT && !wrote) CN_TRY(put(g, '0'));
    // A JSON number without a fraction or exponent is an integer.
    if (st != S_EXP && !dot) CN_TRY(put_lit(g, ".0"));
    if (any_nz) {
        const int64_t e_int = int_nz > 0 ? (int64_t)int_nz - 1 : -(int64_t)lead0 - 1;
        const int64_t e = exp_neg ? -(int64_t)exp : (int64_t)exp;
        if (e_int + e > 308) {
            *why = no_hold;
            return CN_ERR_IMPORT_CORRUPT;
        }
    }
    return CN_OK;
}

/* into the output: a quoted escaped string, the others in JSON form. White space around is not part of number or
 * boolean. A value not fitting its type: CN_ERR_IMPORT_CORRUPT with *why. */
static cn_status put_value(struct gx *g, struct io_nt_line *v, uint8_t type, const char **why)
{
    if (type == T_STRING) {
        CN_TRY(put(g, '"'));
        CN_TRY(put_escaped(g, v));
        return put(g, '"');
    }
    uint64_t from = 0, to = 0;
    CN_TRY(trim(v, &from, &to));
    struct io_nt_line w = view(v, from, to - from);
    if (type == T_BOOL) return put_bool(g, &w, why);
    if (type == T_INT) return put_int(g, &w, why);
    return put_float(g, &w, why);
}

/* One member of the object: the separator, the name and the value. */
static cn_status member(struct gx *g, bool *first, struct io_nt_line *name, struct io_nt_line *v, uint8_t type,
                        uint64_t off)
{
    CN_TRY(sep(g, first));
    CN_TRY(put(g, '"'));
    CN_TRY(put_escaped(g, name));
    CN_TRY(put_lit(g, "\":"));
    const char *why = nullptr;
    cn_status s = put_value(g, v, type, &why);
    return s == CN_ERR_IMPORT_CORRUPT ? fail(g, off, why) : s;
}

/* A member whose value is JSON null: an absent attribute, read as an empty cell. */
static cn_status member_null(struct gx *g, bool *first, struct io_nt_line *name)
{
    CN_TRY(sep(g, first));
    CN_TRY(put(g, '"'));
    CN_TRY(put_escaped(g, name));
    return put_lit(g, "\":null");
}

/* The output of a node object is suppressed when edges are read, and that of an edge object when nodes are read. */
static bool muted(const struct gx *g, uint8_t kind)
{
    return (kind == F_NODE) == g->edges;
}

/* Writes every key declared for the object's kind, in declaration order: the value it was given, else its default, else
 * null. The first object therefore names every column. Then come the closing brace and the line end. */
static cn_status object_end(struct gx *g, struct gframe *f)
{
    const uint8_t obj = (uint8_t)(f->kind == F_NODE ? K_NODE : K_EDGE);
    g->dry = muted(g, f->kind);
    for (uint64_t i = 0; i < g->n_keys; i++) {
        struct gkey k;
        CN_TRY(pc_array_get(&g->keys, i, &k));
        if ((k.kind & obj) == 0) continue;
        struct gcell c;
        CN_TRY(pc_array_get(&g->cells, i, &c));
        struct io_nt_line name = vals_line(g, k.name);
        if (c.serial == f->serial) {
            struct io_nt_line value = vals_line(g, c.text);
            CN_TRY(member(g, &f->first, &name, &value, k.type, c.off));
        } else if (k.has_def) {
            struct io_nt_line def = vals_line(g, k.def);
            CN_TRY(member(g, &f->first, &name, &def, k.type, k.def_off));
        } else {
            CN_TRY(member_null(g, &f->first, &name));
        }
    }
    CN_TRY(put(g, '}'));
    CN_TRY(put(g, '\n'));
    g->dry = false;
    return CN_OK;
}

/* Appends text of the document to the vals stream; nonws tells whether any of it is not white space. */
static cn_status append_view(struct gx *g, struct io_nt_line *v, bool *nonws)
{
    uint8_t buf[SCRATCH];
    uint32_t n = 0;
    for (uint64_t i = 0; i < v->len; i++) {
        int c = 0;
        CN_TRY(byte_at(v, i, &c));
        if (!is_space(c)) *nonws = true;
        buf[n++] = (uint8_t)c;
        if (n == SCRATCH) {
            CN_TRY(tmp_stream_append(&g->vals, (cn_slice){buf, n}));
            n = 0;
        }
    }
    return n > 0 ? tmp_stream_append(&g->vals, (cn_slice){buf, n}) : CN_OK;
}

static cn_status keep(struct gx *g, struct io_nt_line *v, struct vspan *out)
{
    bool nonws = false;
    out->off = g->vals.length;
    out->len = v->len;
    return append_view(g, v, &nonws);
}

static cn_status top(struct gx *g, struct gframe *f)
{
    if (g->n_frames == 0) return CN_ERR_INTERNAL;
    return pc_array_get(&g->frames, g->n_frames - 1, f);
}

static cn_status set_top(struct gx *g, const struct gframe *f)
{
    return pc_array_set(&g->frames, g->n_frames - 1, f);
}

static cn_status push(struct gx *g, const struct gframe *f)
{
    CN_TRY(pc_array_set(&g->frames, g->n_frames, f));
    g->n_frames++;
    return CN_OK;
}

static cn_status find_key(struct gx *g, struct io_nt_line *v, uint64_t *idx, bool *found)
{
    uint64_t h = 0, at = 0;
    CN_TRY(hash_of(v, &h));
    CN_TRY(pc_array_get(&g->heads, h & (BUCKETS - 1), &at));
    *found = false;
    while (at != 0) {
        struct gkey k;
        CN_TRY(pc_array_get(&g->keys, at - 1, &k));
        if (k.hash == h) {
            struct io_nt_line id = vals_line(g, k.id);
            bool eq = false;
            CN_TRY(same(v, &id, &eq));
            if (eq) {
                *idx = at - 1;
                *found = true;
                return CN_OK;
            }
        }
        at = k.next;
    }
    return CN_OK;
}

static cn_status find_attr(struct gx *g, const struct io_xml_event *ev, const char *name, bool *found,
                           struct io_xml_span *val)
{
    struct io_nt_line *t = io_xml_text(&g->xml);
    *found = false;
    for (uint32_t i = 0; i < ev->n_attrs; i++) {
        struct io_xml_attr a;
        CN_TRY(io_xml_attr(&g->xml, i, &a));
        if (a.ns.len != 0) continue;
        struct io_nt_line local = view(t, a.local.pos, a.local.len);
        if (bytes_is(&local, name, false)) {
            *found = true;
            *val = a.value;
            return CN_OK;
        }
    }
    return CN_OK;
}

/* The value of the attribute name in the start tag, as a line of the document's text. */
static cn_status attr_line(struct gx *g, const struct io_xml_event *ev, const char *name, bool *found,
                           struct io_nt_line *out)
{
    struct io_xml_span sp = {0, 0};
    CN_TRY(find_attr(g, ev, name, found, &sp));
    if (*found) *out = view(io_xml_text(&g->xml), sp.pos, sp.len);
    return CN_OK;
}

static uint8_t element_kind(struct gx *g, const struct io_xml_event *ev)
{
    struct io_nt_line *t = io_xml_text(&g->xml);
    struct io_nt_line ns = view(t, ev->ns.pos, ev->ns.len);
    if (!bytes_is(&ns, GML_NS, false)) return EL_OTHER;
    struct io_nt_line local = view(t, ev->local.pos, ev->local.len);
    static const struct {
        const char *name;
        uint8_t kind;
    } names[] = {
        {"graphml", EL_GRAPHML}, {"key", EL_KEY},   {"graph", EL_GRAPH},     {"node", EL_NODE}, {"edge", EL_EDGE},
        {"hyperedge", EL_HYPER}, {"data", EL_DATA}, {"default", EL_DEFAULT}, {"desc", EL_DESC}, {"port", EL_PORT},
    };
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (bytes_is(&local, names[i].name, false)) return names[i].kind;
    return EL_UNKNOWN;
}

static uint8_t kind_of(struct io_nt_line *v)
{
    if (bytes_is(v, "node", false)) return K_NODE;
    if (bytes_is(v, "edge", false)) return K_EDGE;
    if (bytes_is(v, "graph", false)) return K_GRAPH;
    if (bytes_is(v, "all", false)) return K_ALL;
    // The data of these is in elements that are not read.
    static const char *const skipped[] = {"graphml", "port", "hyperedge", "endpoint"};
    for (uint32_t i = 0; i < sizeof skipped / sizeof skipped[0]; i++)
        if (bytes_is(v, skipped[i], false)) return K_SKIPPED;
    return 0;
}

static bool type_of(struct io_nt_line *v, uint8_t *type)
{
    if (bytes_is(v, "string", false))
        *type = T_STRING;
    else if (bytes_is(v, "boolean", false))
        *type = T_BOOL;
    else if (bytes_is(v, "int", false) || bytes_is(v, "long", false))
        *type = T_INT;
    else if (bytes_is(v, "float", false) || bytes_is(v, "double", false))
        *type = T_FLOAT;
    else
        return false;
    return true;
}

static cn_status check_edgedefault(struct gx *g, const struct io_xml_event *ev)
{
    bool has = false;
    struct io_nt_line v = {0};
    CN_TRY(attr_line(g, ev, "edgedefault", &has, &v));
    if (!has || bytes_is(&v, "directed", false) || bytes_is(&v, "undirected", false)) return CN_OK;
    return fail(g, ev->offset, "an edgedefault that is not directed or undirected");
}

static cn_status push_skip(struct gx *g, const struct io_xml_event *ev)
{
    struct gframe f = {.kind = F_SKIP, .off = ev->offset};
    return push(g, &f);
}

static cn_status start_key(struct gx *g, const struct io_xml_event *ev)
{
    if (g->graph_seen) return fail(g, ev->offset, "a key declared after the graph");
    struct gframe f = {.kind = F_KEY, .off = ev->offset, .for_kind = K_ALL, .type = T_STRING};
    bool has = false;
    struct io_nt_line v = {0};
    CN_TRY(attr_line(g, ev, "id", &has, &v));
    if (!has) return fail(g, ev->offset, "a key without an id");
    CN_TRY(keep(g, &v, &f.id));
    CN_TRY(attr_line(g, ev, "for", &has, &v));
    if (has) {
        f.for_kind = kind_of(&v);
        if (f.for_kind == 0) return fail(g, ev->offset, "a key for an unknown element kind");
    }
    CN_TRY(attr_line(g, ev, "attr.name", &has, &v));
    if (has) {
        CN_TRY(keep(g, &v, &f.name));
        f.has_name = true;
    }
    CN_TRY(attr_line(g, ev, "attr.type", &has, &v));
    if (has && !type_of(&v, &f.type)) return fail(g, ev->offset, "a key attr.type that GraphML does not know");
    return push(g, &f);
}

static cn_status start_default(struct gx *g, const struct io_xml_event *ev)
{
    struct gframe p;
    CN_TRY(top(g, &p));
    if (p.has_def) return fail(g, ev->offset, "a key with two defaults");
    struct gframe f = {.kind = F_DEFAULT, .off = ev->offset, .text = {g->vals.length, 0}};
    return push(g, &f);
}

static cn_status start_top_graph(struct gx *g, const struct io_xml_event *ev)
{
    CN_TRY(check_edgedefault(g, ev));
    g->graph_seen = true;
    struct gframe f = {.kind = F_GRAPH, .off = ev->offset};
    return push(g, &f);
}

/* A graph inside a node: its segment is written apart, so that the node's object can be written before it. */
static cn_status start_nested(struct gx *g, const struct io_xml_event *ev)
{
    CN_TRY(check_edgedefault(g, ev));
    CN_TRY(flush(g));
    struct tmp_stream fresh = {0};
    CN_TRY(tmp_stream_create(g->run, TMP_REWINDABLE, &fresh));
    if (g->depth > 0) {
        cn_status s = pc_stack_push(&g->held, &g->cur);
        if (s != CN_OK) {
            tmp_stream_drop(&fresh);
            return s;
        }
    }
    g->cur = fresh;
    g->depth++;
    struct gframe f = {.kind = F_GRAPH, .off = ev->offset, .nested = true};
    return push(g, &f);
}

static cn_status start_node(struct gx *g, const struct io_xml_event *ev)
{
    bool has = false;
    struct io_nt_line id = {0};
    CN_TRY(attr_line(g, ev, "id", &has, &id));
    if (!has) return fail(g, ev->offset, "a node without an id");
    struct io_nt_line name = lit_line("id");
    struct gframe f = {.kind = F_NODE, .off = ev->offset, .serial = ++g->serial, .pend = g->n_pend};
    g->dry = muted(g, F_NODE);
    bool first = true;
    cn_status s = put(g, '{');
    if (s == CN_OK) s = member(g, &first, &name, &id, T_STRING, ev->offset);
    g->dry = false;
    CN_TRY(s);
    f.first = false;
    return push(g, &f);
}

static cn_status start_edge(struct gx *g, const struct io_xml_event *ev)
{
    static const char *const names[] = {"id", "source", "target", "directed", "sourceport", "targetport"};
    bool has[6] = {false};
    struct io_nt_line val[6] = {{0}};
    for (uint32_t i = 0; i < 6; i++) CN_TRY(attr_line(g, ev, names[i], &has[i], &val[i]));
    if (!has[1]) return fail(g, ev->offset, "an edge without a source");
    if (!has[2]) return fail(g, ev->offset, "an edge without a target");
    struct gframe f = {.kind = F_EDGE, .off = ev->offset, .serial = ++g->serial, .first = true};
    g->dry = muted(g, F_EDGE);
    cn_status s = put(g, '{');
    for (uint32_t i = 0; i < 6 && s == CN_OK; i++) {
        struct io_nt_line name = lit_line(names[i]);
        s = has[i] ? member(g, &f.first, &name, &val[i], (uint8_t)(i == 3 ? T_BOOL : T_STRING), ev->offset)
                   : member_null(g, &f.first, &name);
    }
    g->dry = false;
    CN_TRY(s);
    return push(g, &f);
}

static cn_status start_data(struct gx *g, const struct io_xml_event *ev, uint8_t parent)
{
    bool has = false;
    struct io_nt_line kv = {0};
    CN_TRY(attr_line(g, ev, "key", &has, &kv));
    if (!has) return fail(g, ev->offset, "a data element without its key");
    uint64_t idx = 0;
    bool found = false;
    CN_TRY(find_key(g, &kv, &idx, &found));
    if (!found) return fail(g, ev->offset, "a data key that is not declared");
    struct gkey k;
    CN_TRY(pc_array_get(&g->keys, idx, &k));
    const uint8_t want = (uint8_t)(parent == F_NODE ? K_NODE : (parent == F_EDGE ? K_EDGE : K_GRAPH));
    if ((k.kind & want) == 0) return fail(g, ev->offset, "data for a key declared for the other kind");
    struct gframe f = {.kind = F_DATA, .off = ev->offset, .key = idx, .type = k.type, .text = {g->vals.length, 0}};
    return push(g, &f);
}

static cn_status start_element_in_data(struct gx *g, struct gframe *p, const struct io_xml_event *ev)
{
    p->has_child = true;
    CN_TRY(set_top(g, p));
    return push_skip(g, ev);
}

static cn_status refuse_element(struct gx *g, const struct io_xml_event *ev)
{
    return fail(g, ev->offset, "an element that GraphML does not allow here");
}

static cn_status on_start(struct gx *g, const struct io_xml_event *ev)
{
    const uint8_t el = element_kind(g, ev);
    if (g->n_frames == 0) {
        if (el != EL_GRAPHML) return fail(g, ev->offset, "the root element is not a GraphML graphml element");
        struct gframe f = {.kind = F_ROOT, .off = ev->offset};
        return push(g, &f);
    }
    struct gframe p;
    CN_TRY(top(g, &p));
    switch (p.kind) {
    case F_ROOT:
        switch (el) {
        case EL_KEY: return start_key(g, ev);
        case EL_GRAPH: return start_top_graph(g, ev);
        case EL_DATA:
        case EL_DESC:
        case EL_OTHER: return push_skip(g, ev);
        default: return refuse_element(g, ev);
        }
    case F_GRAPH:
        switch (el) {
        case EL_NODE: return start_node(g, ev);
        case EL_EDGE: return start_edge(g, ev);
        case EL_HYPER:
            return fail_as(g, CN_ERR_UNSUPPORTED, ev->offset, "a GraphML hyperedge has no relationship form");
        case EL_DATA: return start_data(g, ev, F_GRAPH);
        case EL_DESC:
        case EL_OTHER: return push_skip(g, ev);
        default: return refuse_element(g, ev);
        }
    case F_NODE:
        switch (el) {
        case EL_DATA: return start_data(g, ev, F_NODE);
        case EL_GRAPH: return start_nested(g, ev);
        case EL_PORT:
        case EL_DESC:
        case EL_OTHER: return push_skip(g, ev);
        default: return refuse_element(g, ev);
        }
    case F_EDGE:
        switch (el) {
        case EL_DATA: return start_data(g, ev, F_EDGE);
        case EL_DESC:
        case EL_OTHER: return push_skip(g, ev);
        default: return refuse_element(g, ev);
        }
    case F_KEY:
        switch (el) {
        case EL_DEFAULT: return start_default(g, ev);
        case EL_DESC:
        case EL_OTHER: return push_skip(g, ev);
        default: return refuse_element(g, ev);
        }
    case F_DATA: return start_element_in_data(g, &p, ev);
    case F_SKIP: return push_skip(g, ev);
    default: return fail(g, ev->offset, "an element inside a key default");
    }
}

static cn_status on_text(struct gx *g, const struct io_xml_event *ev)
{
    if (g->n_frames == 0) return CN_OK;
    struct gframe f;
    CN_TRY(top(g, &f));
    if (f.kind != F_DATA && f.kind != F_DEFAULT) return CN_OK;
    struct io_nt_line v = view(io_xml_text(&g->xml), ev->text.pos, ev->text.len);
    bool nonws = false;
    CN_TRY(append_view(g, &v, &nonws));
    f.text.len += ev->text.len;
    f.nonws = f.nonws || nonws;
    return set_top(g, &f);
}

static cn_status end_data(struct gx *g, struct gframe *f)
{
    struct gframe p;
    CN_TRY(top(g, &p));
    if (f->has_child) return f->nonws ? fail(g, f->off, "mixed element content in a data element") : CN_OK;
    if (p.kind == F_GRAPH) return CN_OK;
    struct gkey k;
    CN_TRY(pc_array_get(&g->keys, f->key, &k));
    if (k.stamp == p.serial) return fail(g, f->off, "a key given twice on one element");
    k.stamp = p.serial;
    CN_TRY(pc_array_set(&g->keys, f->key, &k));
    struct gcell c = {.text = f->text, .off = f->off, .serial = p.serial};
    return pc_array_set(&g->cells, f->key, &c);
}

static cn_status end_default(struct gx *g, struct gframe *f)
{
    struct gframe p;
    CN_TRY(top(g, &p));
    p.text = f->text;
    p.has_def = true;
    p.def_off = f->off;
    return set_top(g, &p);
}

static cn_status end_key(struct gx *g, struct gframe *f)
{
    struct io_nt_line id = vals_line(g, f->id);
    uint64_t h = 0, idx = 0;
    bool found = false;
    CN_TRY(hash_of(&id, &h));
    CN_TRY(find_key(g, &id, &idx, &found));
    if (found) return fail(g, f->off, "a key id declared twice");
    const struct vspan name = f->has_name ? f->name : f->id;
    struct io_nt_line nm = vals_line(g, name);
    if ((f->for_kind & K_NODE) && bytes_is(&nm, "id", false))
        return fail(g, f->off, "a key named id collides with the node id");
    if (f->for_kind & K_EDGE) {
        static const char *const reserved[] = {"id", "source", "target", "directed", "sourceport", "targetport"};
        for (uint32_t i = 0; i < 6; i++)
            if (bytes_is(&nm, reserved[i], false)) return fail(g, f->off, "a key named like an edge member");
    }
    for (uint64_t i = 0; i < g->n_keys; i++) {
        struct gkey k;
        CN_TRY(pc_array_get(&g->keys, i, &k));
        if ((k.kind & f->for_kind & (K_NODE | K_EDGE)) == 0) continue;
        struct io_nt_line kn = vals_line(g, k.name);
        bool eq = false;
        CN_TRY(same(&nm, &kn, &eq));
        if (eq) return fail(g, f->off, "two keys with one attribute name");
    }
    if (f->has_def && f->type != T_STRING) {
        struct io_nt_line dv = vals_line(g, f->text);
        const char *why = nullptr;
        g->dry = true;
        cn_status s = put_value(g, &dv, f->type, &why);
        g->dry = false;
        if (s == CN_ERR_IMPORT_CORRUPT) return fail(g, f->def_off, why);
        CN_TRY(s);
    }
    const uint64_t bucket = h & (BUCKETS - 1);
    struct gkey k = {.id = f->id,
                     .name = name,
                     .def = f->text,
                     .hash = h,
                     .def_off = f->def_off,
                     .kind = f->for_kind,
                     .type = f->type,
                     .has_def = f->has_def};
    CN_TRY(pc_array_get(&g->heads, bucket, &k.next));
    const uint64_t slot = g->n_keys + 1;
    CN_TRY(pc_array_set(&g->keys, g->n_keys, &k));
    CN_TRY(pc_array_set(&g->heads, bucket, &slot));
    g->n_keys++;
    return CN_OK;
}

/* Copies a closed nested segment into the sink; obuf is the buffer of the copy, and is flushed before it. */
static cn_status copy_saved(struct gx *g, const uint8_t blob[TMP_SAVED_BYTES])
{
    struct tmp_stream s = {0};
    CN_TRY(tmp_stream_load(g->run, blob, &s));
    struct tmp_reader r = {0};
    cn_status st = tmp_reader_open(&s, &r);
    if (st == CN_OK) {
        for (;;) {
            uint32_t n = 0;
            st = tmp_stream_read(&r, (uint8_t *)g->obuf.ptr, OBUF_BYTES, &n);
            if (st != CN_OK) break;
            st = tmp_stream_append(sink(g), (cn_slice){(const uint8_t *)g->obuf.ptr, n});
            if (st != CN_OK) break;
        }
        tmp_reader_close(&r);
        if (st == CN_EOF) st = CN_OK;
    }
    tmp_stream_drop(&s);
    return st;
}

/* Writes the segments that a node's nested graphs left, in document order, after the node's object. */
static cn_status drain_pend(struct gx *g, uint64_t from)
{
    CN_TRY(flush(g));
    for (uint64_t i = from; i < g->n_pend; i++) {
        uint8_t blob[TMP_SAVED_BYTES];
        CN_TRY(pc_array_get(&g->pend, i, blob));
        CN_TRY(copy_saved(g, blob));
    }
    g->n_pend = from;
    return CN_OK;
}

static cn_status end_node(struct gx *g, struct gframe *f)
{
    CN_TRY(object_end(g, f));
    return drain_pend(g, f->pend);
}

static cn_status end_edge(struct gx *g, struct gframe *f)
{
    return object_end(g, f);
}

static cn_status end_graph(struct gx *g, struct gframe *f)
{
    if (!f->nested) return CN_OK;
    CN_TRY(flush(g));
    CN_TRY(tmp_stream_seal(&g->cur));
    uint8_t blob[TMP_SAVED_BYTES];
    tmp_stream_save(&g->cur, blob);
    g->depth--;
    if (g->depth > 0) CN_TRY(pc_stack_pop(&g->held, &g->cur));
    cn_status s = pc_array_set(&g->pend, g->n_pend, blob);
    if (s != CN_OK) {
        struct tmp_stream dead = {0};
        if (tmp_stream_load(g->run, blob, &dead) == CN_OK) tmp_stream_drop(&dead);
        return s;
    }
    g->n_pend++;
    return CN_OK;
}

static cn_status on_end(struct gx *g)
{
    struct gframe f;
    CN_TRY(top(g, &f));
    g->n_frames--;
    switch (f.kind) {
    case F_DATA: return end_data(g, &f);
    case F_DEFAULT: return end_default(g, &f);
    case F_KEY: return end_key(g, &f);
    case F_NODE: return end_node(g, &f);
    case F_EDGE: return end_edge(g, &f);
    case F_GRAPH: return end_graph(g, &f);
    default: return CN_OK;
    }
}

static cn_status gx_run(struct gx *g)
{
    CN_TRY(mem_slab_get(g->run->runtime, g->run->account, &g->obuf));
    g->open |= OP_OBUF;
    CN_TRY(tmp_stream_create(g->run, TMP_REWINDABLE, &g->vals));
    g->open |= OP_VALS;
    CN_TRY(pc_array_open(&g->frames, g->run, sizeof(struct gframe), 0));
    g->open |= OP_FRAMES;
    CN_TRY(pc_array_open(&g->keys, g->run, sizeof(struct gkey), 0));
    g->open |= OP_KEYS;
    CN_TRY(pc_array_open(&g->cells, g->run, sizeof(struct gcell), 0));
    g->open |= OP_CELLS;
    CN_TRY(pc_array_open(&g->heads, g->run, sizeof(uint64_t), 0));
    g->open |= OP_HEADS;
    CN_TRY(pc_stack_open(&g->held, g->run, sizeof(struct tmp_stream)));
    g->open |= OP_HELD;
    CN_TRY(pc_array_open(&g->pend, g->run, TMP_SAVED_BYTES, 0));
    g->open |= OP_PEND;
    CN_TRY(io_xml_open(&g->xml, g->run, g->opt, &g->in));
    g->open |= OP_XML;
    for (;;) {
        struct io_xml_event ev;
        cn_status s = io_xml_next(&g->xml, &ev, g->err);
        if (s == CN_EOF) break;
        if (s != CN_OK) return s;
        struct io_nt_line *text = io_xml_text(&g->xml);
        if (text->status != CN_OK) return text->status;
        switch (ev.kind) {
        case IO_XML_START: CN_TRY(on_start(g, &ev)); break;
        case IO_XML_END: CN_TRY(on_end(g)); break;
        case IO_XML_TEXT: CN_TRY(on_text(g, &ev)); break;
        case IO_XML_DONE: return flush(g);
        }
    }
    return flush(g);
}

static void gx_close(struct gx *g)
{
    if (g->open & OP_XML) io_xml_close(&g->xml);
    tmp_stream_drop(&g->cur);
    if (g->open & OP_HELD) {
        struct tmp_stream s;
        while (pc_stack_pop(&g->held, &s) == CN_OK) tmp_stream_drop(&s);
        pc_stack_close(&g->held);
    }
    if (g->open & OP_PEND) {
        for (uint64_t i = 0; i < g->n_pend; i++) {
            uint8_t blob[TMP_SAVED_BYTES];
            if (pc_array_get(&g->pend, i, blob) != CN_OK) continue;
            struct tmp_stream s = {0};
            if (tmp_stream_load(g->run, blob, &s) == CN_OK) tmp_stream_drop(&s);
        }
        pc_array_close(&g->pend);
    }
    if (g->open & OP_KEYS) pc_array_close(&g->keys);
    if (g->open & OP_CELLS) pc_array_close(&g->cells);
    if (g->open & OP_HEADS) pc_array_close(&g->heads);
    if (g->open & OP_FRAMES) pc_array_close(&g->frames);
    if (g->open & OP_VALS) tmp_stream_drop(&g->vals);
    if (g->open & OP_OBUF) mem_slab_put(g->run->runtime, g->run->account, g->obuf);
}

cn_status io_conv_graphml(struct run_ctx *ctx, const struct io_options *options, bool edges, struct io_conv_in *in,
                          struct tmp_stream *out, struct io_conv_error *err)
{
    mem_slab slab = {nullptr};
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    struct gx *g = slab.ptr;
    memset(g, 0, sizeof *g);
    g->run = ctx;
    g->opt = options;
    g->edges = edges;
    g->in = *in;
    g->out = out;
    g->err = err;
    cn_status s = gx_run(g);
    gx_close(g);
    mem_slab_put(ctx->runtime, ctx->account, slab);
    return s;
}
