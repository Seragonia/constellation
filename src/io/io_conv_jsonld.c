/* JSON-LD 1.1 as N-Quads. The document is copied to temp with an index of where each container ends, checked, then
 * expanded by position: an explicit stack of frames walks it, and quads are written as soon as their terms are known,
 * as the node map would give them. Active contexts are layers of term definitions in paged arrays, found through one
 * hash table over the string pool, a temp stream every decoded or built string lives in. */
#include "io_conv.h"
#include "io_json.h"
#include "mem.h"

#include <string.h>

enum : uint64_t { NONE = UINT64_MAX, CTX_BIT = 1ull << 62, NESTED_BIT = 1ull << 63 };
enum : uint32_t { CHUNK = 256, WIN = 4096, OBUF = 16384, SBUF = 512, COPY = 16384, CANCEL_EVERY = 4096, JLD_NEED = 0x7E000001u };
enum : uint64_t { AUX_INTERN = 1, AUX_BLANK, AUX_URL, AUX_TERM };

/* Keywords; K_NULL marks a null mapping and T_IRI a type mapping that is an IRI. */
enum : uint8_t {
    K_NOT, K_BASE, K_CONTAINER, K_CONTEXT, K_DEFAULT, K_DIRECTION, K_EMBED, K_EXPLICIT, K_GRAPH, K_ID, K_IMPORT,
    K_INCLUDED, K_INDEX, K_JSON, K_LANGUAGE, K_LIST, K_NEST, K_NONE, K_OMIT_DEFAULT, K_PREFIX, K_PRESERVE, K_PROPAGATE,
    K_PROTECTED, K_REQUIRE_ALL, K_REVERSE, K_SET, K_TYPE, K_VALUE, K_VERSION, K_VOCAB, K_COUNT,
    K_NULL = K_COUNT,
    T_IRI = 0xFF,
};
static const char *const kw_names[K_COUNT] = {
    "", "@base", "@container", "@context", "@default", "@direction", "@embed", "@explicit", "@graph", "@id", "@import",
    "@included", "@index", "@json", "@language", "@list", "@nest", "@none", "@omitDefault", "@prefix", "@preserve",
    "@propagate", "@protected", "@requireAll", "@reverse", "@set", "@type", "@value", "@version", "@vocab"};

enum : uint16_t { C_LIST = 1, C_SET = 2, C_INDEX = 4, C_LANGUAGE = 8, C_ID = 16, C_TYPE = 32, C_GRAPH = 64 };

#define XSD "http://www.w3.org/2001/XMLSchema#"
#define RDF "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
enum : uint8_t { RDF_TYPE, RDF_FIRST, RDF_REST, RDF_NIL };
static const char *const rdf_names[] = {RDF "type", RDF "first", RDF "rest", RDF "nil"};

/* The reasons: the spec's error code in parentheses. */
#define E_ID_VALUE "an @id value that is not a string (invalid @id value)"
#define E_TYPE_VALUE "an @type value that is not a string or an array of strings (invalid type value)"
#define E_COLLIDING "two keys of one object that expand to the same keyword (colliding keywords)"
#define E_IRI_MAPPING "a term that does not map to an IRI, a blank node or a keyword (invalid IRI mapping)"
#define E_CYCLIC "terms whose IRIs depend on each other (cyclic IRI mapping)"
#define E_TERM_DEF "a term definition that is not valid (invalid term definition)"
#define E_PROTECTED "a protected term defined again differently (protected term redefinition)"
#define E_REVERSE_VALUE "an @reverse value that is not an object (invalid @reverse value)"
#define E_SET_LIST "an @list or @set object with other keys (invalid set or list object)"
#define E_LANG_STRING "an @language value that is not a string (invalid language-tagged string)"
#define E_LANG_VALUE "a language-tagged value that is not a string (invalid language-tagged value)"
#define E_VALUE_OBJECT "a value object with keys it cannot hold (invalid value object)"
#define E_VALUE_VALUE "an @value that is an object or an array (invalid value object value)"
#define E_TYPED_VALUE "a value whose @type is not an IRI (invalid typed value)"
#define E_KW_REDEF "a keyword defined as a term (keyword redefinition)"
#define E_CONTAINER "an @container value that is not a valid container (invalid container mapping)"
#define E_NEST "an @nest value that is not an object or that holds @value (invalid @nest value)"
#define E_INCLUDED "an @included value that is not a node object (invalid @included value)"
#define E_TYPE_MAPPING "an @type mapping that is not an IRI, @id, @vocab, @json or @none (invalid type mapping)"
#define E_REV_PROP_VALUE "a value of a reverse property that is not a node object (invalid reverse property value)"
#define E_REV_PROP_MAP "a keyword inside an @reverse object (invalid reverse property map)"
#define E_REV_PROP "a reverse term with @id, @nest or a container other than @set or @index (invalid reverse property)"
#define E_ALIAS "a term that aliases @context (invalid keyword alias)"
#define E_LOCAL_CTX "a context that is not an object, a string, an array or null (invalid local context)"
#define E_NULLIFY "a null context over protected terms (invalid context nullification)"
#define E_VOCAB "an @vocab value that is not an IRI or a blank node (invalid vocab mapping)"
#define E_BASE "an @base value that is not an IRI (invalid base IRI)"
#define E_DEFAULT_LANG "an @language default that is not a string (invalid default language)"
#define E_DIRECTION "an @direction value other than ltr or rtl (invalid base direction)"
#define E_INDEX_VALUE "an @index value that is not a string (invalid @index value)"
#define E_VERSION "an @version value other than 1.1 (invalid @version value)"
#define E_IMPORT "an @import value that is not a string (invalid @import value)"
#define E_PROPAGATE "an @propagate value that is not a boolean (invalid @propagate value)"
#define E_PROTECTED_VALUE "an @protected value that is not a boolean (invalid @protected value)"
#define E_PREFIX "an @prefix value that is not a boolean (invalid @prefix value)"
#define E_LANG_MAPPING "an @language mapping that is not a string or null (invalid language mapping)"
#define E_LANG_MAP "a language map value that is not a string (invalid language map value)"
#define E_SCOPED "a scoped @context that is not a context (invalid scoped context)"
#define E_REMOTE "a remote context without an @context object (invalid remote context)"
#define E_CONTEXT_ENTRY "an imported context with its own @import (invalid context entry)"
#define E_RECURSIVE "a remote context that includes itself (recursive context inclusion)"
#define E_LOADING "loading remote context failed"
#define E_TRAILING "text after the JSON value"

struct str {
    uint64_t off, len;
};

enum : uint8_t { N_NONE, N_BAD, N_IRI, N_BLANK, N_CONST };
struct node {
    struct str s;
    uint64_t n; /* a blank node's number, or a constant's */
    uint8_t kind;
};

enum : uint8_t { T_NONE, T_NODE, T_VALUE, T_LIST };
enum : uint8_t { L_JSTR, L_STR, L_NUM, L_TRUE, L_FALSE, L_JSON };
/* An object of a quad: a node, a list's head, or a literal whose lexical form is in the document or the pool. */
struct term {
    struct node nd;
    struct str lex, dt, lang;
    uint64_t pos;
    uint8_t what, lexk;
    bool has_dt, has_lang, bad;
};

/* Where the terms a frame produces go: R_PROP writes (a b term), R_REV (term b a), R_LIST appends to the list whose head
 * is a and last cell b. g is the graph. */
enum : uint8_t { R_DROP, R_PROP, R_REV, R_LIST, R_INCL };
struct recv {
    struct node a, b, g;
    uint64_t count;
    uint8_t kind;
    bool live;
};

enum : uint8_t { AP_NULL, AP_GRAPH, AP_PROP };
struct ap {
    struct str key;
    uint64_t def;
    uint16_t cont;
    uint8_t kind, tm;
};

/* What a container map adds to the node objects of its values. */
enum : uint8_t { X_ID = 1, X_TYPE = 2, X_IPROP = 4 };
struct extras {
    struct str id, type, ikey, index;
    uint8_t has;
};

enum : uint8_t { E_FROM_MAP = 1, E_GWRAP = 2, E_WRAP = 4, E_TOP = 8 };
struct env {
    struct ap ap;
    struct extras ex;
    uint64_t layer;
    uint8_t flags;
};

enum : uint8_t { F_ROOT, F_ARR, F_OBJ, F_MAP };
enum : uint8_t { M_FULL, M_PROPS, M_REV, M_NEST, M_LANG, M_IDX };
enum : uint8_t { P_INIT, P_PROPS, P_TAIL };
enum : uint8_t { CARRY_NONE, CARRY_RECV, CARRY_LST };
struct frame {
    struct env env;
    struct recv recv, lst;
    struct node id;
    uint64_t pos, it, tlayer;
    uint32_t adepth;
    uint8_t kind, mode, phase, carry;
    bool list;
};
static_assert(sizeof(struct frame) <= PC_ELEM_MAX);

struct layer {
    struct str base, vocab, lang;
    uint64_t parent, prev;
    bool has_base, has_vocab, has_lang, prot;
};

enum : uint8_t { S_PENDING, S_BUSY, S_DONE, S_SKIP };
struct tdef {
    struct str term, iri, type, lang, index, nest, base;
    uint64_t layer, vpos, cpos;
    uint16_t container;
    uint8_t state, iri_kw, type_kw, lang_set, dir;
    bool prefix, prot, reverse, has_index, has_nest, has_base;
};

struct hent {
    uint64_t h, aux, off, len, val;
};

struct kv {
    struct str k;
    uint64_t v;
};

struct citem {
    struct str base;
    uint64_t pos;
    bool has_base, remote, pop;
};

struct xiri {
    struct str s;
    uint8_t kw;
};

struct win {
    uint64_t pos;
    uint32_t len;
    uint8_t b[WIN];
};

struct jld {
    struct run_ctx *ctx;
    const struct io_options *opt;
    struct tmp_stream *out;
    struct io_conv_error *err;
    struct tmp_stream doc, cdoc, pool;
    struct io_nt_line dl, cl;
    struct io_json_work w;
    struct pc_array ends[2], ht, layers, defs, kv, astk, chain, pieces;
    struct pc_stack frames, cw, dstk;
    uint64_t n_ends[2], hint[2], ht_slots, ht_count, n_layers, n_defs, kv_top, astk_top, n_chain, n_pieces, depth, steps;
    uint64_t pool_len, blanks, need, def_layer, def_cur;
    struct str doc_base, map_base;
    cn_status sticky;
    bool has_doc_base, map_has_base, map_prot, override, cdoc_open;
    struct frame f;
    uint32_t olen;
    uint8_t way[2];
    struct win win[2][2];
    uint8_t obuf[OBUF];
    uint8_t sbuf[SBUF];
    uint8_t cbuf[COPY];
};
static_assert(sizeof(struct jld) <= MEM_SLAB_BYTES);

/* Storage. Reads and appends are sticky: the first failure is kept and later reads give zeros; the walk checks it after
 * each step. */

static void keep(struct jld *st, cn_status status)
{
    if (status != CN_OK && st->sticky == CN_OK) st->sticky = status;
}

static void aget(struct jld *st, struct pc_array *a, uint64_t i, void *dst, uint32_t size)
{
    cn_status status = st->sticky == CN_OK ? pc_array_get(a, i, dst) : CN_ERR_INTERNAL;
    if (status != CN_OK) memset(dst, 0, size);
    keep(st, status);
}

static void aset(struct jld *st, struct pc_array *a, uint64_t i, const void *src)
{
    if (st->sticky == CN_OK) keep(st, pc_array_set(a, i, src));
}

static uint64_t loc(uint64_t p)
{
    return p & ~CTX_BIT;
}

static struct io_nt_line *ln(struct jld *st, uint64_t p)
{
    return (p & CTX_BIT) != 0 ? &st->cl : &st->dl;
}

/* The byte at p, -1 past the end. Two aligned windows per text: the walk reads an item's start and its end in turn,
 * which lie far apart in a deep nest, and the temp stream reloads a whole extent each time it moves between them. */
static int at(struct jld *st, uint64_t p)
{
    const struct io_nt_line *l = ln(st, p);
    const uint64_t q = loc(p);
    if (q >= l->len) return -1;
    const uint32_t t = (p & CTX_BIT) != 0;
    struct win *w = &st->win[t][st->way[t]];
    if (q - w->pos >= w->len) {
        st->way[t] ^= 1;
        w = &st->win[t][st->way[t]];
    }
    if (q - w->pos >= w->len) {
        const uint64_t start = q & ~(uint64_t)(WIN - 1);
        const uint32_t n = (uint32_t)(l->len - start < WIN ? l->len - start : WIN);
        w->pos = start;
        w->len = 0;
        while (w->len < n) {
            uint32_t got = 0;
            cn_status status = st->sticky != CN_OK
                                   ? st->sticky
                                   : tmp_stream_read_at(l->stream, start + w->len, w->b + w->len, n - w->len, &got);
            if (status == CN_OK && got == 0) status = CN_ERR_CORRUPT_TEMP;
            if (status != CN_OK) {
                keep(st, status);
                w->len = 0;
                return -1;
            }
            w->len += got;
        }
    }
    return w->b[q - w->pos];
}

static uint64_t ws(struct jld *st, uint64_t p)
{
    for (int c = at(st, p); c == ' ' || c == '\t' || c == '\n' || c == '\r'; c = at(st, p)) p++;
    return p;
}

static cn_status fail(struct jld *st, uint64_t p, const char *reason)
{
    st->err->offset = loc(p);
    st->err->reason = reason;
    return CN_ERR_IMPORT_CORRUPT;
}

static uint64_t min64(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

static struct str pool_add(struct jld *st, const void *bytes, uint64_t n)
{
    struct str s = {st->pool_len, n};
    if (n > 0 && st->sticky == CN_OK) keep(st, tmp_stream_append(&st->pool, (cn_slice){bytes, n}));
    st->pool_len += n;
    return s;
}

static void pool_read(struct jld *st, uint64_t off, uint8_t *dst, uint32_t n)
{
    for (uint32_t done = 0; done < n && st->sticky == CN_OK;) {
        uint32_t got = 0;
        cn_status status = tmp_stream_read_at(&st->pool, off + done, dst + done, n - done, &got);
        if (status == CN_OK && got == 0) status = CN_ERR_CORRUPT_TEMP;
        keep(st, status);
        done += got;
    }
    if (st->sticky != CN_OK) memset(dst, 0, n);
}

/* A string's bytes in order, a chunk at a time. */
struct cur {
    struct jld *st;
    struct str s;
    uint64_t i, bo;
    uint32_t bn;
    uint8_t b[64];
};

static int cur_byte(struct cur *c)
{
    if (c->i >= c->s.len) return -1;
    if (c->i < c->bo || c->i >= c->bo + c->bn) {
        c->bo = c->i;
        c->bn = (uint32_t)min64(sizeof c->b, c->s.len - c->i);
        pool_read(c->st, c->s.off + c->i, c->b, c->bn);
    }
    return c->b[c->i++ - c->bo];
}

typedef void chunk_fn(struct jld *st, void *arg, const uint8_t *bytes, uint32_t n);

static void str_each(struct jld *st, struct str s, chunk_fn *fn, void *arg)
{
    uint8_t buf[CHUNK];
    for (uint64_t done = 0; done < s.len && st->sticky == CN_OK;) {
        uint32_t n = (uint32_t)min64(CHUNK, s.len - done);
        pool_read(st, s.off + done, buf, n);
        fn(st, arg, buf, n);
        done += n;
    }
}

static void copy_chunk(struct jld *st, void *arg, const uint8_t *bytes, uint32_t n)
{
    (void)arg;
    pool_add(st, bytes, n);
}

static struct str str_cat(struct jld *st, struct str a, struct str b)
{
    struct str out = {st->pool_len, a.len + b.len};
    str_each(st, a, copy_chunk, nullptr);
    str_each(st, b, copy_chunk, nullptr);
    return out;
}

static bool str_eq(struct jld *st, struct str a, struct str b)
{
    if (a.len != b.len) return false;
    if (a.off == b.off) return true;
    uint8_t x[CHUNK], y[CHUNK];
    for (uint64_t done = 0; done < a.len;) {
        uint32_t n = (uint32_t)min64(CHUNK, a.len - done);
        pool_read(st, a.off + done, x, n);
        pool_read(st, b.off + done, y, n);
        if (memcmp(x, y, n) != 0) return false;
        done += n;
    }
    return true;
}

static bool str_starts(struct jld *st, struct str s, const char *c)
{
    const uint64_t n = strlen(c);
    if (s.len < n) return false;
    struct cur k = {.st = st, .s = {s.off, n}};
    for (uint64_t i = 0; i < n; i++)
        if (cur_byte(&k) != (uint8_t)c[i]) return false;
    return true;
}

static bool str_eqc(struct jld *st, struct str s, const char *c)
{
    return s.len == strlen(c) && str_starts(st, s, c);
}

static uint64_t str_find(struct jld *st, struct str s, int ch)
{
    struct cur c = {.st = st, .s = s};
    for (int b; (b = cur_byte(&c)) >= 0;)
        if (b == ch) return c.i - 1;
    return NONE;
}

static bool is_alpha(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_digit(int c)
{
    return c >= '0' && c <= '9';
}

/* "@" then letters only: reserved for keywords, ignored with a warning in the spec. */
static bool kw_form(struct jld *st, struct str s)
{
    struct cur c = {.st = st, .s = s};
    if (s.len < 2 || cur_byte(&c) != '@') return false;
    for (int b; (b = cur_byte(&c)) >= 0;)
        if (!is_alpha(b)) return false;
    return true;
}

static uint8_t kw_of(struct jld *st, struct str s)
{
    uint8_t buf[16];
    if (s.len < 2 || s.len > 13) return K_NOT;
    pool_read(st, s.off, buf, (uint32_t)s.len);
    if (buf[0] != '@') return K_NOT;
    for (uint8_t k = 1; k < K_COUNT; k++)
        if (strlen(kw_names[k]) == s.len && memcmp(kw_names[k], buf, s.len) == 0) return k;
    return K_NOT;
}

/* A scheme and a colon: the form of an absolute IRI. */
static bool has_scheme(struct jld *st, struct str s)
{
    struct cur c = {.st = st, .s = s};
    int b = cur_byte(&c);
    if (!is_alpha(b)) return false;
    while ((b = cur_byte(&c)) >= 0) {
        if (b == ':') return true;
        if (!is_alpha(b) && !is_digit(b) && b != '+' && b != '-' && b != '.') return false;
    }
    return false;
}

/* An absolute IRI that N-Quads can write: no space, control or delimiter it forbids. */
static bool iri_ok(struct jld *st, struct str s)
{
    if (!has_scheme(st, s)) return false;
    struct cur c = {.st = st, .s = s};
    for (int b; (b = cur_byte(&c)) >= 0;)
        if (b <= 0x20 || strchr("<>\"{}|^`\\", b) != nullptr) return false;
    return true;
}

static bool is_blank(struct jld *st, struct str s)
{
    return str_starts(st, s, "_:");
}

/* A language tag of the BCP 47 form: letters, then subtags of letters and digits, each 1 to 8 long. */
static bool lang_ok(struct jld *st, struct str s)
{
    struct cur c = {.st = st, .s = s};
    uint32_t n = 0;
    bool first = true;
    for (int b; (b = cur_byte(&c)) >= 0;) {
        if (b == '-') {
            if (n == 0) return false;
            first = false;
            n = 0;
        } else if (is_alpha(b) || (!first && is_digit(b))) {
            if (++n > 8) return false;
        } else {
            return false;
        }
    }
    return n > 0;
}

static bool gen_delim_end(struct jld *st, struct str s)
{
    if (s.len == 0) return false;
    uint8_t b = 0;
    pool_read(st, s.off + s.len - 1, &b, 1);
    return strchr(":/?#[]@", b) != nullptr && b != 0;
}

/* The hash table: interned strings, blank node labels, loaded contexts and term definitions by layer. */

struct key {
    const uint8_t *mem; /* the bytes in memory, or nullptr: s in the pool */
    struct str s;
};

static const uint8_t sip_key[16] = {0};

static void hash_chunk(struct jld *st, void *arg, const uint8_t *bytes, uint32_t n)
{
    (void)st;
    base_siphash_update(arg, bytes, n);
}

static uint64_t hash_key(struct jld *st, const struct key *k)
{
    base_siphash h;
    base_siphash_init(&h, sip_key, 1, 3, false);
    if (k->mem != nullptr)
        base_siphash_update(&h, k->mem, k->s.len);
    else
        str_each(st, k->s, hash_chunk, &h);
    return base_siphash_final(&h, nullptr);
}

static uint64_t mix(uint64_t h, uint64_t aux)
{
    h ^= aux * 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
    return h | 1;
}

static bool key_eq(struct jld *st, const struct hent *e, const struct key *k)
{
    if (e->len != k->s.len) return false;
    if (k->mem == nullptr && e->off == k->s.off) return true;
    uint8_t a[CHUNK], b[CHUNK];
    for (uint64_t done = 0; done < e->len;) {
        uint32_t n = (uint32_t)min64(CHUNK, e->len - done);
        pool_read(st, e->off + done, a, n);
        if (k->mem != nullptr)
            memcpy(b, k->mem + done, n);
        else
            pool_read(st, k->s.off + done, b, n);
        if (memcmp(a, b, n) != 0) return false;
        done += n;
    }
    return true;
}

static bool ht_find(struct jld *st, uint64_t aux, const struct key *k, uint64_t h, uint64_t *val)
{
    if (st->ht_slots == 0) return false;
    const uint64_t m = mix(h, aux), mask = st->ht_slots - 1;
    for (uint64_t i = m & mask; st->sticky == CN_OK; i = (i + 1) & mask) {
        struct hent e;
        aget(st, &st->ht, i, &e, sizeof e);
        if (e.h == 0) return false;
        if (e.h == m && e.aux == aux && key_eq(st, &e, k)) {
            *val = e.val;
            return true;
        }
    }
    return false;
}

static void ht_insert(struct jld *st, struct pc_array *a, uint64_t slots, const struct hent *e)
{
    for (uint64_t i = e->h & (slots - 1); st->sticky == CN_OK; i = (i + 1) & (slots - 1)) {
        struct hent cur;
        aget(st, a, i, &cur, sizeof cur);
        if (cur.h == 0) {
            aset(st, a, i, e);
            return;
        }
    }
}

static void ht_put(struct jld *st, uint64_t aux, struct str s, uint64_t h, uint64_t val)
{
    if ((st->ht_count + 1) * 2 > st->ht_slots) {
        const uint64_t slots = st->ht_slots == 0 ? 1024 : st->ht_slots * 2;
        struct pc_array next;
        keep(st, pc_array_open(&next, st->ctx, sizeof(struct hent), 0));
        if (st->sticky != CN_OK) return;
        for (uint64_t i = 0; i < st->ht_slots; i++) {
            struct hent e;
            aget(st, &st->ht, i, &e, sizeof e);
            if (e.h != 0) ht_insert(st, &next, slots, &e);
        }
        pc_array_close(&st->ht);
        st->ht = next;
        st->ht_slots = slots;
    }
    const struct hent e = {mix(h, aux), aux, s.off, s.len, val};
    ht_insert(st, &st->ht, st->ht_slots, &e);
    st->ht_count++;
}

static struct str intern(struct jld *st, const uint8_t *bytes, uint64_t n)
{
    const struct key k = {bytes, {0, n}};
    const uint64_t h = hash_key(st, &k);
    uint64_t off = 0;
    if (ht_find(st, AUX_INTERN, &k, h, &off)) return (struct str){off, n};
    const struct str s = pool_add(st, bytes, n);
    ht_put(st, AUX_INTERN, s, h, s.off);
    return s;
}

/* A decoded document string: interned when short, else written to the pool as it is decoded. */
struct dec {
    struct jld *st;
    uint64_t start;
    uint32_t n;
    bool spilled;
};

static cn_status dec_piece(void *arg, cn_slice piece)
{
    struct dec *d = arg;
    if (!d->spilled && d->n + piece.len <= SBUF) {
        memcpy(d->st->sbuf + d->n, piece.ptr, piece.len);
        d->n += (uint32_t)piece.len;
        return CN_OK;
    }
    if (!d->spilled) pool_add(d->st, d->st->sbuf, d->n);
    d->spilled = true;
    pool_add(d->st, piece.ptr, piece.len);
    return CN_OK;
}

static struct str str_dec(struct jld *st, uint64_t p)
{
    struct dec d = {st, st->pool_len, 0, false};
    uint8_t buf[CHUNK];
    keep(st, io_json_string(ln(st, p), loc(p), buf, CHUNK, dec_piece, &d, nullptr));
    if (d.spilled) return (struct str){d.start, st->pool_len - d.start};
    return intern(st, st->sbuf, d.n);
}

/* The document: containers and their ends, values and iteration. */

struct span {
    uint64_t start, end;
};

/* Just after the value at p. */
static uint64_t value_end(struct jld *st, uint64_t p)
{
    const int c = at(st, p);
    if (c == '{' || c == '[') {
        // The walk mostly asks for a neighbour of the last container found, so that span is tried before a search.
        const uint32_t which = (p & CTX_BIT) != 0;
        const uint64_t h = st->hint[which], tries[3] = {h, h + 1, h - 1};
        uint64_t lo = 0, hi = st->n_ends[which];
        for (uint32_t i = 0; lo < hi; i++) {
            const uint64_t mid = i < 3 ? tries[i] : lo + (hi - lo) / 2;
            if (mid < lo || mid >= hi) continue;
            struct span e;
            aget(st, &st->ends[which], mid, &e, sizeof e);
            if (e.start == loc(p)) {
                st->hint[which] = mid;
                return e.end > loc(p) ? e.end | (p & CTX_BIT) : p + 1;
            }
            if (e.start < loc(p))
                lo = mid + 1;
            else
                hi = mid;
        }
        return p + 1;
    }
    uint64_t q = p + 1;
    if (c == '"') {
        for (int b; (b = at(st, q)) >= 0; q++) {
            if (b == '\\')
                q++;
            else if (b == '"')
                return q + 1;
        }
        return q;
    }
    for (int b; (b = at(st, q)) >= 0 && strchr(",]}: \t\r\n", b) == nullptr;) q++;
    return q;
}

/* Members of the object at obj: it is the next key, NONE after the last. */
static uint64_t mfirst(struct jld *st, uint64_t obj)
{
    const uint64_t p = ws(st, obj + 1);
    return at(st, p) == '"' ? p : NONE;
}

static bool mnext(struct jld *st, uint64_t *it, uint64_t *key, uint64_t *val)
{
    if (*it == NONE) return false;
    *key = *it;
    *val = ws(st, ws(st, value_end(st, *key)) + 1);
    const uint64_t p = ws(st, value_end(st, *val));
    *it = at(st, p) == ',' ? ws(st, p + 1) : NONE;
    return true;
}

static uint64_t afirst(struct jld *st, uint64_t arr)
{
    const uint64_t p = ws(st, arr + 1);
    const int c = at(st, p);
    return c == ']' || c < 0 ? NONE : p;
}

/* The array item after item, NONE after the last. */
static uint64_t after(struct jld *st, uint64_t item)
{
    const uint64_t p = ws(st, value_end(st, item));
    return at(st, p) == ',' ? ws(st, p + 1) : NONE;
}

static bool anext(struct jld *st, uint64_t *it, uint64_t *item)
{
    if (*it == NONE) return false;
    *item = *it;
    *it = after(st, *item);
    return true;
}

static bool mfind(struct jld *st, uint64_t obj, const char *name, uint64_t *val)
{
    uint64_t it = mfirst(st, obj), k = 0;
    while (mnext(st, &it, &k, val))
        if (str_eqc(st, str_dec(st, k), name)) return true;
    return false;
}

static bool is_true(struct jld *st, uint64_t p)
{
    return at(st, p) == 't';
}

static bool is_bool(struct jld *st, uint64_t p)
{
    const int c = at(st, p);
    return c == 't' || c == 'f';
}

/* Work stacks: kv holds strings to sort and collected items, astk positions. */

static void kv_push(struct jld *st, struct str k, uint64_t v)
{
    const struct kv e = {k, v};
    aset(st, &st->kv, st->kv_top++, &e);
}

static struct kv kv_get(struct jld *st, uint64_t i)
{
    struct kv e;
    aget(st, &st->kv, i, &e, sizeof e);
    return e;
}

static void apush(struct jld *st, uint64_t v)
{
    aset(st, &st->astk, st->astk_top++, &v);
}

static uint64_t apop(struct jld *st)
{
    uint64_t v = 0;
    aget(st, &st->astk, --st->astk_top, &v, sizeof v);
    return v;
}

/* The next UTF-16 code unit of a string, -1 at its end: object keys sort by code units (RFC 8785). */
static int32_t u16_next(struct cur *c, uint32_t *low)
{
    if (*low != 0) {
        const int32_t u = (int32_t)*low;
        *low = 0;
        return u;
    }
    int b = cur_byte(c);
    if (b < 0) return -1;
    uint32_t cp = (uint32_t)b, extra = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0;
    cp &= extra == 3 ? 0x07u : extra == 2 ? 0x0Fu : extra == 1 ? 0x1Fu : 0x7Fu;
    for (uint32_t i = 0; i < extra; i++) cp = cp << 6 | ((uint32_t)cur_byte(c) & 0x3F);
    if (cp < 0x10000) return (int32_t)cp;
    cp -= 0x10000;
    *low = 0xDC00 | (cp & 0x3FF);
    return (int32_t)(0xD800 | cp >> 10);
}

static int u16_cmp(struct jld *st, struct str a, struct str b)
{
    struct cur x = {.st = st, .s = a}, y = {.st = st, .s = b};
    uint32_t lx = 0, ly = 0;
    for (;;) {
        const int32_t u = u16_next(&x, &lx), v = u16_next(&y, &ly);
        if (u != v || u < 0) return u < v ? -1 : u > v ? 1 : 0;
    }
}

static void kv_sift(struct jld *st, uint64_t base, uint64_t n, uint64_t root)
{
    for (;;) {
        uint64_t child = 2 * root + 1;
        if (child >= n) return;
        if (child + 1 < n && u16_cmp(st, kv_get(st, base + child).k, kv_get(st, base + child + 1).k) < 0) child++;
        const struct kv r = kv_get(st, base + root), c = kv_get(st, base + child);
        if (u16_cmp(st, r.k, c.k) >= 0) return;
        aset(st, &st->kv, base + root, &c);
        aset(st, &st->kv, base + child, &r);
        root = child;
    }
}

static void kv_sort(struct jld *st, uint64_t base, uint64_t n)
{
    for (uint64_t i = n / 2; i > 0; i--) kv_sift(st, base, n, i - 1);
    for (uint64_t last = n; last > 1; last--) {
        const struct kv a = kv_get(st, base), b = kv_get(st, base + last - 1);
        aset(st, &st->kv, base, &b);
        aset(st, &st->kv, base + last - 1, &a);
        kv_sift(st, base, last - 1, 0);
    }
}

/* Layers and term definitions */

static struct layer lget(struct jld *st, uint64_t id)
{
    struct layer l;
    aget(st, &st->layers, id, &l, sizeof l);
    return l;
}

static void lset(struct jld *st, uint64_t id, const struct layer *l)
{
    aset(st, &st->layers, id, l);
}

/* A layer over parent with its values; NONE as parent: a fresh context. */
static uint64_t lnew(struct jld *st, uint64_t parent)
{
    struct layer l = {.base = st->doc_base, .has_base = st->has_doc_base, .parent = NONE, .prev = NONE};
    if (parent != NONE) {
        l = lget(st, parent);
        l.parent = parent;
    }
    lset(st, st->n_layers, &l);
    return st->n_layers++;
}

static struct tdef dget(struct jld *st, uint64_t i)
{
    struct tdef d;
    aget(st, &st->defs, i, &d, sizeof d);
    return d;
}

/* The definition of key in layer or the layers under it. While a context's terms are defined, a pending one of them is
 * JLD_NEED with st->need, the one being defined is absent, and another one being defined is a cycle. */
static cn_status term_find(struct jld *st, uint64_t layer, struct str key, bool *found, struct tdef *out,
                           uint64_t *idx)
{
    *found = false;
    const struct key k = {nullptr, key};
    const uint64_t h = hash_key(st, &k);
    for (uint64_t l = layer; l != NONE && st->sticky == CN_OK;) {
        uint64_t di = 0;
        if (ht_find(st, AUX_TERM + l, &k, h, &di)) {
            const struct tdef t = dget(st, di);
            if (l == st->def_layer && t.state == S_PENDING) {
                st->need = di;
                return JLD_NEED;
            }
            if (l == st->def_layer && t.state == S_BUSY) return di == st->def_cur ? CN_OK : fail(st, t.vpos, E_CYCLIC);
            if (t.state != S_SKIP) {
                *found = true;
                *out = t;
                if (idx != nullptr) *idx = di;
                return CN_OK;
            }
        }
        l = lget(st, l).parent;
    }
    return CN_OK;
}

/* IRI resolution against a base in the pool */

struct psrc {
    struct jld *st;
    uint64_t off;
};

static cn_status psrc_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct psrc *p = src->ctx;
    *n = (uint32_t)min64(cap, src->len - off);
    pool_read(p->st, p->off + off, dst, *n);
    return p->st->sticky;
}

static cn_status piece_push(void *ctx, const struct base_iri_piece *piece)
{
    struct jld *st = ctx;
    aset(st, &st->pieces, st->n_pieces++, piece);
    return st->sticky;
}

static cn_status piece_pop(void *ctx, struct base_iri_piece *piece)
{
    struct jld *st = ctx;
    aget(st, &st->pieces, --st->n_pieces, piece, sizeof *piece);
    return st->sticky;
}

static struct str resolve(struct jld *st, struct str ref, struct str base)
{
    struct psrc r = {st, ref.off}, b = {st, base.off};
    const struct base_src rs = {ref.len, psrc_read, &r}, bs = {base.len, psrc_read, &b};
    const struct base_iri_stack stack = {piece_push, piece_pop, st};
    uint64_t len = 0;
    st->n_pieces = 0;
    keep(st, base_iri_resolve(&rs, &bs, &stack, &len));
    const uint64_t start = st->pool_len;
    for (uint64_t i = 0; i < st->n_pieces && st->sticky == CN_OK; i++) {
        struct base_iri_piece piece;
        aget(st, &st->pieces, i, &piece, sizeof piece);
        if (piece.from == BASE_IRI_SLASH)
            pool_add(st, "/", 1);
        else
            str_each(st, (struct str){(piece.from == BASE_IRI_BASE ? base.off : ref.off) + piece.start,
                                      piece.end - piece.start},
                     copy_chunk, nullptr);
    }
    return (struct str){start, st->pool_len - start};
}

/* IRI Expansion */

enum : uint8_t { X_VOCAB = 1, X_DOCREL = 2 };

static cn_status iri_expand(struct jld *st, uint64_t layer, struct str v, uint8_t flags, struct xiri *x)
{
    *x = (struct xiri){.s = v};
    if ((x->kw = kw_of(st, v)) != K_NOT) return CN_OK;
    if (kw_form(st, v)) {
        x->kw = K_NULL;
        return CN_OK;
    }
    bool found = false;
    struct tdef d;
    CN_TRY(term_find(st, layer, v, &found, &d, nullptr));
    if (found && d.iri_kw != K_NOT && d.iri_kw != K_NULL) {
        x->kw = d.iri_kw;
        return CN_OK;
    }
    if (found && (flags & X_VOCAB) != 0) {
        if (d.iri_kw == K_NULL)
            x->kw = K_NULL;
        else
            x->s = d.iri;
        return CN_OK;
    }
    const uint64_t colon = str_find(st, v, ':');
    if (colon != NONE && colon > 0) {
        const struct str prefix = {v.off, colon}, suffix = {v.off + colon + 1, v.len - colon - 1};
        if (str_eqc(st, prefix, "_") || str_starts(st, suffix, "//")) return CN_OK;
        CN_TRY(term_find(st, layer, prefix, &found, &d, nullptr));
        if (found && d.iri_kw == K_NOT && d.prefix) {
            x->s = str_cat(st, d.iri, suffix);
            return CN_OK;
        }
        if (has_scheme(st, v)) return CN_OK;
    }
    const struct layer l = lget(st, layer);
    if ((flags & X_VOCAB) != 0 && l.has_vocab)
        x->s = str_cat(st, l.vocab, v);
    else if ((flags & X_DOCREL) != 0 && l.has_base)
        x->s = resolve(st, v, l.base);
    return CN_OK;
}

/* Remote contexts: each document is appended to cdoc whole, indexed and checked, and found again by its URL. */

typedef cn_status read_fn(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got);

/* Copies a document into dst, which starts at start, recording each container's span in ends[which]. */
static cn_status copy_in(struct jld *st, uint32_t which, struct tmp_stream *dst, uint64_t start, read_fn *rd,
                         void *rctx, uint64_t *end)
{
    uint64_t pos = start;
    const uint64_t base = st->kv_top;
    bool in_str = false, esc = false;
    for (;;) {
        uint32_t got = 0;
        cn_status status = rd(rctx, st->cbuf, COPY, &got);
        if (status == CN_EOF) {
            status = CN_OK;
            got = 0;
        }
        CN_TRY(status);
        if (got == 0) break;
        CN_TRY(tmp_stream_append(dst, (cn_slice){st->cbuf, got}));
        for (uint32_t i = 0; i < got; i++) {
            const uint8_t b = st->cbuf[i];
            if (in_str) {
                if (esc)
                    esc = false;
                else if (b == '\\')
                    esc = true;
                else if (b == '"')
                    in_str = false;
            } else if (b == '"') {
                in_str = true;
            } else if (b == '{' || b == '[') {
                kv_push(st, (struct str){pos + i, 0}, st->n_ends[which]++);
            } else if ((b == '}' || b == ']') && st->kv_top > base) {
                const struct kv open = kv_get(st, --st->kv_top);
                const struct span e = {open.k.off, pos + i + 1};
                aset(st, &st->ends[which], open.v, &e);
            }
        }
        pos += got;
        CN_TRY(st->sticky);
    }
    st->kv_top = base;
    *end = pos;
    return CN_OK;
}

static cn_status source_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    const struct io_source *src = ctx;
    return src->read(src->ctx, dst, cap, got);
}

/* The @context value of the remote document at url, at *ctxval; at is the referring value, for errors. */
static cn_status remote(struct jld *st, struct str url, uint64_t at_pos, uint64_t *ctxval)
{
    const struct key k = {nullptr, url};
    const uint64_t h = hash_key(st, &k);
    if (ht_find(st, AUX_URL, &k, h, ctxval)) return CN_OK;
    const struct io_context_map *map = st->opt->contexts;
    if (map == nullptr || map->find == nullptr || url.len > MEM_SLAB_BYTES) return fail(st, at_pos, E_LOADING);
    mem_slab slab = {nullptr};
    CN_TRY(mem_slab_get(st->ctx->runtime, st->ctx->account, &slab));
    pool_read(st, url.off, slab.ptr, (uint32_t)url.len);
    struct io_source src = {0};
    cn_status status = st->sticky != CN_OK ? st->sticky : map->find(map->ctx, (cn_slice){slab.ptr, url.len}, &src);
    mem_slab_put(st->ctx->runtime, st->ctx->account, slab);
    if (status == CN_ERR_NOT_FOUND) return fail(st, at_pos, E_LOADING);
    CN_TRY(status);
    if (!st->cdoc_open) {
        status = tmp_stream_create(st->ctx, TMP_REWINDABLE, &st->cdoc);
        st->cdoc_open = status == CN_OK;
    }
    uint64_t start = st->cl.len, end = start;
    if (status == CN_OK) status = copy_in(st, 1, &st->cdoc, start, source_read, &src, &end);
    if (src.close != nullptr) src.close(src.ctx);
    CN_TRY(status);
    st->cl.len = end;
    uint64_t vend = 0, err_pos = 0;
    uint8_t kind = 0;
    const char *reason = nullptr;
    const uint64_t first = io_json_ws(&st->cl, start);
    status = io_json_check(&st->cl, &st->w, first, &vend, &kind, &err_pos, &reason);
    if (status == CN_ERR_IMPORT_CORRUPT || (status == CN_OK && io_json_ws(&st->cl, vend) != end))
        return fail(st, at_pos, E_REMOTE);
    CN_TRY(status);
    if (kind != IO_JSON_OBJECT || !mfind(st, first | CTX_BIT, "@context", ctxval)) return fail(st, at_pos, E_REMOTE);
    ht_put(st, AUX_URL, url, h, *ctxval);
    return CN_OK;
}

/* Create Term Definition */

static uint16_t container_bit(struct jld *st, uint64_t p)
{
    if (at(st, p) != '"') return 0;
    switch (kw_of(st, str_dec(st, p))) {
    case K_LIST: return C_LIST;
    case K_SET: return C_SET;
    case K_INDEX: return C_INDEX;
    case K_LANGUAGE: return C_LANGUAGE;
    case K_ID: return C_ID;
    case K_TYPE: return C_TYPE;
    case K_GRAPH: return C_GRAPH;
    default: return 0;
    }
}

static cn_status container_of(struct jld *st, uint64_t p, uint16_t *out)
{
    uint16_t c = 0;
    if (at(st, p) == '[') {
        uint64_t it = afirst(st, p), item = 0;
        while (anext(st, &it, &item)) {
            const uint16_t bit = container_bit(st, item);
            if (bit == 0) return fail(st, item, E_CONTAINER);
            c |= bit;
        }
    } else if ((c = container_bit(st, p)) == 0) {
        return fail(st, p, E_CONTAINER);
    }
    const uint16_t rest = c & (uint16_t)~C_SET;
    const bool ok = (c & C_LIST) != 0 ? c == C_LIST
                                      : rest == 0 || rest == C_INDEX || rest == C_LANGUAGE || rest == C_ID ||
                                            rest == C_TYPE || rest == C_GRAPH || rest == (C_GRAPH | C_ID) ||
                                            rest == (C_GRAPH | C_INDEX);
    if (!ok) return fail(st, p, E_CONTAINER);
    *out = c;
    return CN_OK;
}

/* The scoped contexts of two definitions, compared as JSON text. */
static bool same_json(struct jld *st, uint64_t a, uint64_t b)
{
    if (a == NONE || b == NONE) return a == b;
    const uint64_t ea = value_end(st, a), eb = value_end(st, b);
    if (ea - a != eb - b) return false;
    for (uint64_t i = 0; i < ea - a; i++)
        if (at(st, a + i) != at(st, b + i)) return false;
    return true;
}

static bool same_str(struct jld *st, bool has, struct str a, struct str b)
{
    return !has || str_eq(st, a, b);
}

static bool same_def(struct jld *st, const struct tdef *a, const struct tdef *b)
{
    return a->iri_kw == b->iri_kw && same_str(st, a->iri_kw == K_NOT, a->iri, b->iri) && a->reverse == b->reverse &&
           a->type_kw == b->type_kw && same_str(st, a->type_kw == T_IRI, a->type, b->type) &&
           a->lang_set == b->lang_set && same_str(st, a->lang_set == 2, a->lang, b->lang) && a->dir == b->dir &&
           a->container == b->container && a->has_index == b->has_index &&
           same_str(st, a->has_index, a->index, b->index) && a->has_nest == b->has_nest &&
           same_str(st, a->has_nest, a->nest, b->nest) && a->prefix == b->prefix && same_json(st, a->cpos, b->cpos);
}

static cn_status term_skip(struct jld *st, uint64_t di, struct tdef *t)
{
    t->state = S_SKIP;
    aset(st, &st->defs, di, t);
    return CN_OK;
}

/* The IRI mapping of a definition without @id, or whose @id is the term itself. */
static cn_status implicit_iri(struct jld *st, struct tdef *n, uint64_t v)
{
    const struct str term = n->term;
    const uint64_t colon = str_find(st, term, ':');
    struct xiri x;
    if (colon != NONE && colon > 0) {
        const struct str prefix = {term.off, colon}, suffix = {term.off + colon + 1, term.len - colon - 1};
        n->iri = term;
        if (str_eqc(st, prefix, "_") || str_starts(st, suffix, "//")) return CN_OK;
        bool found = false;
        struct tdef pd;
        CN_TRY(term_find(st, n->layer, prefix, &found, &pd, nullptr));
        if (found && pd.iri_kw == K_NOT) n->iri = str_cat(st, pd.iri, suffix);
        return CN_OK;
    }
    if (str_find(st, term, '/') != NONE) {
        CN_TRY(iri_expand(st, n->layer, term, X_VOCAB, &x));
        if (x.kw != K_NOT || !has_scheme(st, x.s)) return fail(st, v, E_IRI_MAPPING);
        n->iri = x.s;
        return CN_OK;
    }
    const struct layer l = lget(st, n->layer);
    if (!l.has_vocab) return fail(st, v, E_IRI_MAPPING);
    n->iri = str_cat(st, l.vocab, term);
    return CN_OK;
}

/* The IRI mapping from @id at idp. */
static cn_status id_iri(struct jld *st, uint64_t di, struct tdef *n, uint64_t idp, bool simple, bool *skip)
{
    if (at(st, idp) == 'n') {
        n->iri_kw = K_NULL;
        return CN_OK;
    }
    if (at(st, idp) != '"') return fail(st, idp, E_IRI_MAPPING);
    const struct str s = str_dec(st, idp), term = n->term;
    if (kw_of(st, s) == K_NOT && kw_form(st, s)) {
        *skip = true;
        return CN_OK;
    }
    struct xiri x;
    CN_TRY(iri_expand(st, n->layer, s, X_VOCAB, &x));
    if (x.kw == K_CONTEXT) return fail(st, idp, E_ALIAS);
    if (x.kw == K_NULL) return fail(st, idp, E_IRI_MAPPING);
    if (x.kw != K_NOT)
        n->iri_kw = x.kw;
    else if (has_scheme(st, x.s) || is_blank(st, x.s))
        n->iri = x.s;
    else
        return fail(st, idp, E_IRI_MAPPING);
    const uint64_t colon = str_find(st, term, ':'), slash = str_find(st, term, '/');
    if ((colon != NONE && colon > 0 && colon + 1 < term.len) || slash != NONE) {
        struct xiri y;
        st->def_cur = di;
        CN_TRY(iri_expand(st, n->layer, term, X_VOCAB, &y));
        if (y.kw != n->iri_kw || (y.kw == K_NOT && !str_eq(st, y.s, n->iri))) return fail(st, idp, E_IRI_MAPPING);
    }
    if (colon == NONE && slash == NONE && simple && n->iri_kw == K_NOT &&
        (gen_delim_end(st, n->iri) || is_blank(st, n->iri)))
        n->prefix = true;
    return CN_OK;
}

/* The entries of an expanded term definition at v into p, by keyword. */
static cn_status def_entries(struct jld *st, uint64_t v, uint64_t p[K_COUNT])
{
    uint64_t it = mfirst(st, v), k = 0, val = 0;
    while (mnext(st, &it, &k, &val)) {
        const uint8_t kw = kw_of(st, str_dec(st, k));
        switch (kw) {
        case K_ID:
        case K_REVERSE:
        case K_CONTAINER:
        case K_CONTEXT:
        case K_DIRECTION:
        case K_INDEX:
        case K_LANGUAGE:
        case K_NEST:
        case K_PREFIX:
        case K_PROTECTED:
        case K_TYPE: p[kw] = val; break;
        default: return fail(st, k, E_TERM_DEF);
        }
    }
    return CN_OK;
}

/* The protected check against the definition the term had below this context, then the definition stored. */
static cn_status term_store(struct jld *st, uint64_t di, struct tdef *n, uint64_t v)
{
    struct layer l = lget(st, n->layer);
    if (!st->override && l.parent != NONE) {
        bool found = false;
        struct tdef prev;
        CN_TRY(term_find(st, l.parent, n->term, &found, &prev, nullptr));
        if (found && prev.prot) {
            if (!same_def(st, n, &prev)) return fail(st, v, E_PROTECTED);
            n->prot = true;
        }
    }
    n->state = S_DONE;
    aset(st, &st->defs, di, n);
    if (n->prot && !l.prot) {
        l.prot = true;
        lset(st, n->layer, &l);
    }
    return CN_OK;
}

/* Defines one term of the context being processed, or JLD_NEED when it needs another of them first. */
static cn_status term_try(struct jld *st, uint64_t di)
{
    struct tdef t = dget(st, di);
    if (t.state == S_DONE || t.state == S_SKIP) return CN_OK;
    t.state = S_BUSY;
    aset(st, &st->defs, di, &t);
    st->def_cur = di;
    const uint64_t v = t.vpos;
    struct tdef n = {.term = t.term, .layer = t.layer, .vpos = v, .cpos = NONE, .prot = st->map_prot};
    uint64_t p[K_COUNT];
    for (uint32_t i = 0; i < K_COUNT; i++) p[i] = NONE;
    const int c = at(st, v);
    const uint8_t kw = kw_of(st, t.term);
    if (kw == K_TYPE) {
        if (c != '{') return fail(st, v, E_KW_REDEF);
        CN_TRY(def_entries(st, v, p));
        for (uint32_t i = 0; i < K_COUNT; i++)
            if (p[i] != NONE && i != K_CONTAINER && i != K_PROTECTED) return fail(st, v, E_KW_REDEF);
        if (p[K_CONTAINER] != NONE && (container_of(st, p[K_CONTAINER], &n.container) != CN_OK || n.container != C_SET))
            return fail(st, v, E_KW_REDEF);
        if (p[K_PROTECTED] != NONE) {
            if (!is_bool(st, p[K_PROTECTED])) return fail(st, p[K_PROTECTED], E_PROTECTED_VALUE);
            n.prot = is_true(st, p[K_PROTECTED]);
        }
        n.iri_kw = K_TYPE;
        return term_store(st, di, &n, v);
    }
    if (kw != K_NOT) return fail(st, v, E_KW_REDEF);
    if (kw_form(st, t.term)) return term_skip(st, di, &t);
    if (t.term.len == 0) return fail(st, v, E_TERM_DEF);
    bool simple = false;
    if (c == 'n' || c == '"') {
        p[K_ID] = v;
        simple = c == '"';
    } else if (c == '{') {
        CN_TRY(def_entries(st, v, p));
    } else {
        return fail(st, v, E_TERM_DEF);
    }
    if (p[K_PROTECTED] != NONE) {
        if (!is_bool(st, p[K_PROTECTED])) return fail(st, p[K_PROTECTED], E_PROTECTED_VALUE);
        n.prot = is_true(st, p[K_PROTECTED]);
    }
    struct xiri x;
    if (p[K_TYPE] != NONE) {
        if (at(st, p[K_TYPE]) != '"') return fail(st, p[K_TYPE], E_TYPE_MAPPING);
        CN_TRY(iri_expand(st, n.layer, str_dec(st, p[K_TYPE]), X_VOCAB, &x));
        if (x.kw == K_ID || x.kw == K_VOCAB || x.kw == K_JSON || x.kw == K_NONE)
            n.type_kw = x.kw;
        else if (x.kw == K_NOT && has_scheme(st, x.s))
            n.type_kw = T_IRI, n.type = x.s;
        else
            return fail(st, p[K_TYPE], E_TYPE_MAPPING);
    }
    if (p[K_REVERSE] != NONE) {
        if (p[K_ID] != NONE || p[K_NEST] != NONE) return fail(st, v, E_REV_PROP);
        if (at(st, p[K_REVERSE]) != '"') return fail(st, p[K_REVERSE], E_IRI_MAPPING);
        const struct str s = str_dec(st, p[K_REVERSE]);
        if (kw_of(st, s) == K_NOT && kw_form(st, s)) return term_skip(st, di, &t);
        CN_TRY(iri_expand(st, n.layer, s, X_VOCAB, &x));
        if (x.kw != K_NOT || !(has_scheme(st, x.s) || is_blank(st, x.s))) return fail(st, p[K_REVERSE], E_IRI_MAPPING);
        n.iri = x.s;
        n.reverse = true;
        if (p[K_CONTAINER] != NONE && at(st, p[K_CONTAINER]) != 'n') {
            CN_TRY(container_of(st, p[K_CONTAINER], &n.container));
            if (n.container != C_SET && n.container != C_INDEX) return fail(st, p[K_CONTAINER], E_REV_PROP);
        }
        return term_store(st, di, &n, v);
    }
    bool skip = false;
    if (p[K_ID] != NONE && !(at(st, p[K_ID]) == '"' && str_eq(st, str_dec(st, p[K_ID]), t.term))) {
        CN_TRY(id_iri(st, di, &n, p[K_ID], simple, &skip));
        if (skip) return term_skip(st, di, &t);
    } else {
        CN_TRY(implicit_iri(st, &n, v));
    }
    if (p[K_CONTAINER] != NONE) {
        CN_TRY(container_of(st, p[K_CONTAINER], &n.container));
        if ((n.container & C_TYPE) != 0) {
            if (n.type_kw == 0) n.type_kw = K_ID;
            if (n.type_kw != K_ID && n.type_kw != K_VOCAB) return fail(st, p[K_CONTAINER], E_TYPE_MAPPING);
        }
    }
    if (p[K_INDEX] != NONE) {
        if ((n.container & C_INDEX) == 0 || at(st, p[K_INDEX]) != '"') return fail(st, p[K_INDEX], E_TERM_DEF);
        n.index = str_dec(st, p[K_INDEX]);
        CN_TRY(iri_expand(st, n.layer, n.index, X_VOCAB, &x));
        if (x.kw != K_NOT || !has_scheme(st, x.s)) return fail(st, p[K_INDEX], E_TERM_DEF);
        n.has_index = true;
    }
    if (p[K_CONTEXT] != NONE) {
        if (strchr("n\"[{", at(st, p[K_CONTEXT])) == nullptr) return fail(st, p[K_CONTEXT], E_SCOPED);
        n.cpos = p[K_CONTEXT];
        n.base = st->map_base;
        n.has_base = st->map_has_base;
    }
    if (p[K_LANGUAGE] != NONE && p[K_TYPE] == NONE) {
        const int lc = at(st, p[K_LANGUAGE]);
        if (lc != 'n' && lc != '"') return fail(st, p[K_LANGUAGE], E_LANG_MAPPING);
        n.lang_set = lc == 'n' ? 1 : 2;
        if (lc == '"') n.lang = str_dec(st, p[K_LANGUAGE]);
    }
    if (p[K_DIRECTION] != NONE && p[K_TYPE] == NONE) {
        const int dc = at(st, p[K_DIRECTION]);
        const struct str s = dc == '"' ? str_dec(st, p[K_DIRECTION]) : (struct str){0};
        n.dir = dc == 'n' ? 1 : str_eqc(st, s, "ltr") ? 2 : str_eqc(st, s, "rtl") ? 3 : 0;
        if (n.dir == 0 || (dc != 'n' && dc != '"')) return fail(st, p[K_DIRECTION], E_DIRECTION);
    }
    if (p[K_NEST] != NONE) {
        if (at(st, p[K_NEST]) != '"') return fail(st, p[K_NEST], E_NEST);
        n.nest = str_dec(st, p[K_NEST]);
        const uint8_t nk = kw_of(st, n.nest);
        if (nk != K_NOT && nk != K_NEST) return fail(st, p[K_NEST], E_NEST);
        n.has_nest = true;
    }
    if (p[K_PREFIX] != NONE) {
        if (str_find(st, t.term, ':') != NONE || str_find(st, t.term, '/') != NONE)
            return fail(st, p[K_PREFIX], E_TERM_DEF);
        if (!is_bool(st, p[K_PREFIX])) return fail(st, p[K_PREFIX], E_PREFIX);
        n.prefix = is_true(st, p[K_PREFIX]);
        if (n.prefix && n.iri_kw != K_NOT) return fail(st, p[K_PREFIX], E_TERM_DEF);
    }
    return term_store(st, di, &n, v);
}

/* Defines di and, first, every term of the same context it needs. */
static cn_status term_define(struct jld *st, uint64_t di)
{
    uint64_t n = 1;
    CN_TRY(pc_stack_push(&st->dstk, &di));
    while (n > 0) {
        uint64_t d = 0;
        CN_TRY(pc_stack_pop(&st->dstk, &d));
        const cn_status status = term_try(st, d);
        if (status == JLD_NEED) {
            CN_TRY(pc_stack_push(&st->dstk, &d));
            CN_TRY(pc_stack_push(&st->dstk, &st->need));
            n++;
            continue;
        }
        CN_TRY(status);
        n--;
    }
    return CN_OK;
}

/* Context Processing */

static bool cfind(struct jld *st, uint64_t local, uint64_t imp, const char *name, uint64_t *v)
{
    return mfind(st, local, name, v) || (imp != NONE && mfind(st, imp, name, v));
}

static bool ctx_keyword(uint8_t kw)
{
    return kw == K_BASE || kw == K_DIRECTION || kw == K_IMPORT || kw == K_LANGUAGE || kw == K_PROPAGATE ||
           kw == K_PROTECTED || kw == K_VERSION || kw == K_VOCAB;
}

/* Every term of the map as a pending definition of layer, unless the layer has it already. */
static void terms_pending(struct jld *st, uint64_t layer, uint64_t map)
{
    uint64_t it = mfirst(st, map), k = 0, v = 0;
    while (mnext(st, &it, &k, &v) && st->sticky == CN_OK) {
        const struct str term = str_dec(st, k);
        if (ctx_keyword(kw_of(st, term))) continue;
        const struct key key = {nullptr, term};
        const uint64_t h = hash_key(st, &key);
        uint64_t old = 0;
        if (ht_find(st, AUX_TERM + layer, &key, h, &old)) continue;
        const struct tdef d = {.term = term, .layer = layer, .vpos = v, .cpos = NONE, .state = S_PENDING};
        aset(st, &st->defs, st->n_defs, &d);
        ht_put(st, AUX_TERM + layer, term, h, st->n_defs++);
    }
}

static cn_status ctx_map(struct jld *st, uint64_t result, const struct citem *ci, uint64_t *out)
{
    const uint64_t m = ci->pos;
    uint64_t imp = NONE, v = 0;
    if (mfind(st, m, "@import", &v)) {
        if (at(st, v) != '"') return fail(st, v, E_IMPORT);
        const struct str s = str_dec(st, v);
        CN_TRY(remote(st, ci->has_base ? resolve(st, s, ci->base) : s, v, &imp));
        uint64_t again = 0;
        if (at(st, imp) != '{') return fail(st, v, E_REMOTE);
        if (mfind(st, imp, "@import", &again)) return fail(st, v, E_CONTEXT_ENTRY);
    }
    const uint64_t id = lnew(st, result);
    struct layer l = lget(st, id);
    if (cfind(st, m, imp, "@version", &v)) {
        double d = 0;
        const int c = at(st, v);
        if (!(c == '-' || is_digit(c)) || io_json_float(ln(st, v), loc(v), &d) != CN_OK || d != 1.1)
            return fail(st, v, E_VERSION);
    }
    if (!ci->remote && cfind(st, m, imp, "@base", &v)) {
        const int c = at(st, v);
        if (c == 'n') {
            l.has_base = false;
        } else if (c == '"') {
            const struct str s = str_dec(st, v);
            if (has_scheme(st, s))
                l.base = s;
            else if (l.has_base)
                l.base = resolve(st, s, l.base);
            else
                return fail(st, v, E_BASE);
            l.has_base = true;
        } else {
            return fail(st, v, E_BASE);
        }
        lset(st, id, &l);
    }
    if (cfind(st, m, imp, "@vocab", &v)) {
        const int c = at(st, v);
        if (c == 'n') {
            l.has_vocab = false;
        } else if (c == '"') {
            struct xiri x;
            CN_TRY(iri_expand(st, id, str_dec(st, v), X_DOCREL, &x));
            if (x.kw != K_NOT || !(has_scheme(st, x.s) || is_blank(st, x.s))) return fail(st, v, E_VOCAB);
            l.vocab = x.s;
            l.has_vocab = true;
        } else {
            return fail(st, v, E_VOCAB);
        }
    }
    if (cfind(st, m, imp, "@language", &v)) {
        const int c = at(st, v);
        if (c != 'n' && c != '"') return fail(st, v, E_DEFAULT_LANG);
        l.has_lang = c == '"';
        if (l.has_lang) l.lang = str_dec(st, v);
    }
    if (cfind(st, m, imp, "@direction", &v)) {
        const int c = at(st, v);
        const struct str s = c == '"' ? str_dec(st, v) : (struct str){0};
        if (c != 'n' && !(c == '"' && (str_eqc(st, s, "ltr") || str_eqc(st, s, "rtl")))) return fail(st, v, E_DIRECTION);
    }
    if (cfind(st, m, imp, "@propagate", &v) && !is_bool(st, v)) return fail(st, v, E_PROPAGATE);
    st->map_prot = false;
    if (cfind(st, m, imp, "@protected", &v)) {
        if (!is_bool(st, v)) return fail(st, v, E_PROTECTED_VALUE);
        st->map_prot = is_true(st, v);
    }
    lset(st, id, &l);
    const uint64_t first = st->n_defs;
    terms_pending(st, id, m);
    if (imp != NONE) terms_pending(st, id, imp);
    st->map_base = ci->base;
    st->map_has_base = ci->has_base;
    st->def_layer = id;
    for (uint64_t d = first; d < st->n_defs; d++) {
        const cn_status status = term_define(st, d);
        if (status != CN_OK) {
            st->def_layer = NONE;
            return status;
        }
    }
    st->def_layer = NONE;
    *out = id;
    return CN_OK;
}

/* The active context in that is local (at pos) processed over in. Remote and nested contexts go through a worklist. */
static cn_status ctx_process(struct jld *st, uint64_t in, uint64_t pos, struct str base, bool has_base, bool override,
                             bool propagate, uint64_t *out)
{
    uint64_t result = in, v = 0;
    if (at(st, pos) == '{' && mfind(st, pos, "@propagate", &v)) {
        if (!is_bool(st, v)) return fail(st, v, E_PROPAGATE);
        propagate = is_true(st, v);
    }
    if (!propagate && lget(st, in).prev == NONE) {
        result = lnew(st, in);
        struct layer l = lget(st, result);
        l.prev = in;
        lset(st, result, &l);
    }
    const bool saved_override = st->override;
    st->override = override;
    const struct citem first = {base, pos, has_base, false, false};
    CN_TRY(pc_stack_push(&st->cw, &first));
    uint64_t pending = 1;
    cn_status status = CN_OK;
    while (status == CN_OK && pending > 0) {
        struct citem ci;
        CN_TRY(pc_stack_pop(&st->cw, &ci));
        pending--;
        if (ci.pop) {
            st->n_chain--;
            continue;
        }
        const int c = at(st, ci.pos);
        if (c == 'n') {
            const struct layer r = lget(st, result);
            if (!override && r.prot) {
                status = fail(st, ci.pos, E_NULLIFY);
                break;
            }
            const uint64_t id = lnew(st, NONE);
            struct layer l = lget(st, id);
            l.prev = propagate ? NONE : r.prev != NONE ? r.prev : result;
            lset(st, id, &l);
            result = id;
        } else if (c == '[') {
            const uint64_t base0 = st->kv_top;
            uint64_t it = afirst(st, ci.pos), item = 0;
            while (anext(st, &it, &item)) kv_push(st, (struct str){0}, item);
            for (uint64_t i = st->kv_top; i > base0 && status == CN_OK; i--) {
                const struct citem e = {ci.base, kv_get(st, i - 1).v, ci.has_base, ci.remote, false};
                status = pc_stack_push(&st->cw, &e);
                pending++;
            }
            st->kv_top = base0;
        } else if (c == '"') {
            struct str url = str_dec(st, ci.pos);
            if (ci.has_base) url = resolve(st, url, ci.base);
            for (uint64_t i = 0; i < st->n_chain && status == CN_OK; i++) {
                struct str seen;
                aget(st, &st->chain, i, &seen, sizeof seen);
                if (str_eq(st, seen, url)) status = fail(st, ci.pos, E_RECURSIVE);
            }
            uint64_t ctxval = 0;
            if (status == CN_OK) status = remote(st, url, ci.pos, &ctxval);
            if (status != CN_OK) break;
            aset(st, &st->chain, st->n_chain++, &url);
            const struct citem pop = {.pop = true}, next = {url, ctxval, true, true, false};
            status = pc_stack_push(&st->cw, &pop);
            if (status == CN_OK) status = pc_stack_push(&st->cw, &next);
            pending += 2;
        } else if (c == '{') {
            status = ctx_map(st, result, &ci, &result);
        } else {
            status = fail(st, ci.pos, E_LOCAL_CTX);
        }
    }
    st->override = saved_override;
    CN_TRY(status);
    *out = result;
    return CN_OK;
}

/* Output: quads into out through a buffer. */

static void out_flush(struct jld *st)
{
    if (st->olen > 0 && st->sticky == CN_OK) keep(st, tmp_stream_append(st->out, (cn_slice){st->obuf, st->olen}));
    st->olen = 0;
}

static void out_bytes(struct jld *st, const void *p, uint64_t n)
{
    const uint8_t *b = p;
    while (n > 0) {
        if (st->olen == OBUF) out_flush(st);
        const uint32_t take = (uint32_t)min64(OBUF - st->olen, n);
        memcpy(st->obuf + st->olen, b, take);
        st->olen += take;
        b += take;
        n -= take;
    }
}

static void out_c(struct jld *st, const char *s)
{
    out_bytes(st, s, strlen(s));
}

static void out_u64(struct jld *st, uint64_t v)
{
    char buf[24];
    uint32_t i = sizeof buf;
    do {
        buf[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    out_bytes(st, buf + i, sizeof buf - i);
}

/* A literal's content as N-Quads escapes it. */
static void out_esc(struct jld *st, const uint8_t *b, uint64_t n)
{
    uint64_t run = 0;
    for (uint64_t i = 0; i < n; i++) {
        const char *e = b[i] == '"' ? "\\\"" : b[i] == '\\' ? "\\\\" : b[i] == '\n' ? "\\n" : b[i] == '\r' ? "\\r" : nullptr;
        if (e == nullptr) continue;
        out_bytes(st, b + run, i - run);
        out_c(st, e);
        run = i + 1;
    }
    out_bytes(st, b + run, n - run);
}

static void esc_chunk(struct jld *st, void *arg, const uint8_t *bytes, uint32_t n)
{
    (void)arg;
    out_esc(st, bytes, n);
}

static cn_status esc_piece(void *arg, cn_slice piece)
{
    out_esc(arg, piece.ptr, piece.len);
    return CN_OK;
}

static void raw_chunk(struct jld *st, void *arg, const uint8_t *bytes, uint32_t n)
{
    (void)arg;
    out_bytes(st, bytes, n);
}

static void lower_chunk(struct jld *st, void *arg, const uint8_t *bytes, uint32_t n)
{
    (void)arg;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t b = bytes[i] >= 'A' && bytes[i] <= 'Z' ? (uint8_t)(bytes[i] + 32) : bytes[i];
        out_bytes(st, &b, 1);
    }
}

static void out_node(struct jld *st, const struct node *n)
{
    if (n->kind == N_BLANK) {
        out_c(st, "_:b");
        out_u64(st, n->n);
        return;
    }
    out_c(st, "<");
    if (n->kind == N_CONST)
        out_c(st, rdf_names[n->n]);
    else
        str_each(st, n->s, raw_chunk, nullptr);
    out_c(st, ">");
}

/* Numbers: the shortest digits of a double, as val_float_text prints them. */

struct fsink {
    struct val_sink sink;
    char b[64];
    uint32_t n;
};

static cn_status fsink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct fsink *f = (struct fsink *)sink;
    if (n > sizeof f->b - f->n) return CN_ERR_INTERNAL;
    memcpy(f->b + f->n, bytes, n);
    f->n += n;
    return CN_OK;
}

/* d = 0.dig x 10^n with k digits, no leading or trailing zero; k 0 for zero. */
static void digits_of(struct jld *st, double d, char dig[24], uint32_t *k, int32_t *n, bool *neg)
{
    struct fsink f = {.sink = {fsink_write}};
    keep(st, val_float_text(d, &f.sink));
    uint32_t i = 0, nd = 0;
    int32_t point = -1, exp = 0;
    *neg = f.n > 0 && f.b[0] == '-';
    if (*neg) i++;
    for (; i < f.n && f.b[i] != 'E'; i++) {
        if (f.b[i] == '.')
            point = (int32_t)nd;
        else if (nd < 23)
            dig[nd++] = f.b[i];
    }
    if (point < 0) point = (int32_t)nd;
    bool eneg = false;
    for (i++; i < f.n; i++) {
        if (f.b[i] == '-')
            eneg = true;
        else if (is_digit(f.b[i]))
            exp = exp * 10 + (f.b[i] - '0');
    }
    *n = point + (eneg ? -exp : exp);
    uint32_t lead = 0;
    while (lead < nd && dig[lead] == '0') lead++;
    memmove(dig, dig + lead, nd - lead);
    nd -= lead;
    *n -= (int32_t)lead;
    while (nd > 0 && dig[nd - 1] == '0') nd--;
    *k = nd;
}

static void out_exp(struct jld *st, int32_t e)
{
    if (e < 0) out_c(st, "-");
    out_u64(st, (uint64_t)(e < 0 ? -(int64_t)e : e));
}

/* The canonical xsd:double form: 1.1E0, 1.0E21, -5.0E-3. */
static void out_double(struct jld *st, double d)
{
    char dig[24];
    uint32_t k = 0;
    int32_t n = 0;
    bool neg = false;
    digits_of(st, d, dig, &k, &n, &neg);
    if (k == 0) {
        out_c(st, neg ? "-0.0E0" : "0.0E0");
        return;
    }
    if (neg) out_c(st, "-");
    out_bytes(st, dig, 1);
    out_c(st, ".");
    if (k > 1)
        out_bytes(st, dig + 1, k - 1);
    else
        out_c(st, "0");
    out_c(st, "E");
    out_exp(st, n - 1);
}

/* An integral double's exact digits; |d| < 10^21 < 2^70. */
static void out_integer(struct jld *st, double d)
{
    uint64_t bits = 0;
    memcpy(&bits, &d, sizeof bits);
    const int32_t e = (int32_t)(bits >> 52 & 0x7FF);
    uint64_t m = bits & ((1ull << 52) - 1);
    if (e == 0) {
        out_c(st, "0");
        return;
    }
    m |= 1ull << 52;
    const int32_t shift = e - 1075;
    unsigned _BitInt(128) v = shift >= 0 ? (unsigned _BitInt(128))m << shift : (unsigned _BitInt(128))(m >> -shift);
    char buf[48];
    uint32_t i = sizeof buf;
    do {
        buf[--i] = (char)('0' + (uint32_t)(v % 10));
        v /= 10;
    } while (v != 0);
    if (bits >> 63) out_c(st, "-");
    out_bytes(st, buf + i, sizeof buf - i);
}

static bool integral(double d)
{
    uint64_t bits = 0;
    memcpy(&bits, &d, sizeof bits);
    const int32_t e = (int32_t)(bits >> 52 & 0x7FF) - 1023;
    if (e >= 52) return true;
    if (e < 0) return (bits & ~(1ull << 63)) == 0;
    return (bits & ((1ull << (52 - e)) - 1)) == 0;
}

/* ECMAScript's Number::toString, which RFC 8785 uses for numbers. */
static void out_es_number(struct jld *st, double d)
{
    char dig[24];
    uint32_t k = 0;
    int32_t n = 0;
    bool neg = false;
    digits_of(st, d, dig, &k, &n, &neg);
    if (k == 0) {
        out_esc(st, (const uint8_t *)"0", 1);
        return;
    }
    char buf[64];
    uint32_t len = 0;
    if (neg) buf[len++] = '-';
    if ((int32_t)k <= n && n <= 21) {
        memcpy(buf + len, dig, k), len += k;
        for (int32_t i = (int32_t)k; i < n; i++) buf[len++] = '0';
    } else if (0 < n && n <= 21) {
        memcpy(buf + len, dig, (uint32_t)n), len += (uint32_t)n;
        buf[len++] = '.';
        memcpy(buf + len, dig + n, k - (uint32_t)n), len += k - (uint32_t)n;
    } else if (-6 < n && n <= 0) {
        buf[len++] = '0', buf[len++] = '.';
        for (int32_t i = 0; i < -n; i++) buf[len++] = '0';
        memcpy(buf + len, dig, k), len += k;
    } else {
        buf[len++] = dig[0];
        if (k > 1) buf[len++] = '.', memcpy(buf + len, dig + 1, k - 1), len += k - 1;
        buf[len++] = 'e';
        buf[len++] = n - 1 < 0 ? '-' : '+';
        uint32_t e = (uint32_t)(n - 1 < 0 ? 1 - n : n - 1), start = len;
        do {
            buf[len++] = (char)('0' + e % 10);
            e /= 10;
        } while (e != 0);
        for (uint32_t a = start, b = len - 1; a < b; a++, b--) {
            const char t = buf[a];
            buf[a] = buf[b];
            buf[b] = t;
        }
    }
    out_esc(st, (const uint8_t *)buf, len);
}

/* RFC 8785, the JSON Canonicalization Scheme, of the value at pos, inside a literal. Containers open on astk. */

static void jcs_byte(struct jld *st, uint8_t b)
{
    static const char hex[] = "0123456789abcdef";
    char buf[8];
    const char *e = b == '"' ? "\\\"" : b == '\\' ? "\\\\" : b == 8 ? "\\b" : b == 12 ? "\\f" : b == '\n' ? "\\n"
                    : b == '\r' ? "\\r" : b == '\t' ? "\\t" : nullptr;
    if (e == nullptr && b < 0x20) {
        memcpy(buf, "\\u00", 4);
        buf[4] = hex[b >> 4];
        buf[5] = hex[b & 15];
        buf[6] = 0;
        e = buf;
    }
    if (e != nullptr)
        out_esc(st, (const uint8_t *)e, strlen(e));
    else
        out_esc(st, &b, 1);
}

static void jcs_chunk(struct jld *st, void *arg, const uint8_t *bytes, uint32_t n)
{
    (void)arg;
    for (uint32_t i = 0; i < n; i++) jcs_byte(st, bytes[i]);
}

static cn_status jcs_piece(void *arg, cn_slice piece)
{
    jcs_chunk(arg, nullptr, piece.ptr, (uint32_t)piece.len);
    return CN_OK;
}

enum : uint64_t { J_ARR = 1, J_ARR_NEXT, J_OBJ };

/* A scalar written, or a container opened: an array as (it, J_ARR), J_ARR_NEXT after its first item, an object as its
 * sorted members on kv and (base, next, J_OBJ). */
static void jcs_value(struct jld *st, uint64_t p)
{
    uint8_t buf[CHUNK];
    const int c = at(st, p);
    if (c == '"') {
        out_esc(st, (const uint8_t *)"\"", 1);
        keep(st, io_json_string(ln(st, p), loc(p), buf, CHUNK, jcs_piece, st, nullptr));
        out_esc(st, (const uint8_t *)"\"", 1);
    } else if (c == 't' || c == 'f' || c == 'n') {
        const char *w = c == 't' ? "true" : c == 'f' ? "false" : "null";
        out_bytes(st, w, strlen(w));
    } else if (c == '[') {
        out_c(st, "[");
        apush(st, afirst(st, p));
        apush(st, J_ARR);
    } else if (c == '{') {
        out_c(st, "{");
        const uint64_t base = st->kv_top;
        uint64_t it = mfirst(st, p), k = 0, v = 0;
        while (mnext(st, &it, &k, &v)) kv_push(st, str_dec(st, k), v);
        kv_sort(st, base, st->kv_top - base);
        apush(st, base);
        apush(st, base);
        apush(st, J_OBJ);
    } else {
        double d = 0;
        keep(st, io_json_float(ln(st, p), loc(p), &d));
        out_es_number(st, d);
    }
}

static void jcs(struct jld *st, uint64_t p)
{
    const uint64_t base = st->astk_top;
    jcs_value(st, p);
    while (st->astk_top > base && st->sticky == CN_OK) {
        const uint64_t kind = apop(st);
        if (kind == J_ARR || kind == J_ARR_NEXT) {
            uint64_t it = apop(st), item = 0;
            if (!anext(st, &it, &item)) {
                out_c(st, "]");
                continue;
            }
            if (kind == J_ARR_NEXT) out_c(st, ",");
            apush(st, it);
            apush(st, J_ARR_NEXT);
            jcs_value(st, item);
            continue;
        }
        const uint64_t next = apop(st), kbase = apop(st);
        if (next == st->kv_top) {
            st->kv_top = kbase;
            out_c(st, "}");
            continue;
        }
        if (next > kbase) out_c(st, ",");
        apush(st, kbase);
        apush(st, next + 1);
        apush(st, J_OBJ);
        const struct kv m = kv_get(st, next);
        out_esc(st, (const uint8_t *)"\"", 1);
        str_each(st, m.k, jcs_chunk, nullptr);
        out_esc(st, (const uint8_t *)"\":", 2);
        jcs_value(st, m.v);
    }
}

static void out_term(struct jld *st, const struct term *t)
{
    if (t->what != T_VALUE) {
        out_node(st, &t->nd);
        return;
    }
    uint8_t buf[CHUNK];
    bool as_double = false;
    out_c(st, "\"");
    switch (t->lexk) {
    case L_JSTR: keep(st, io_json_string(ln(st, t->pos), loc(t->pos), buf, CHUNK, esc_piece, st, nullptr)); break;
    case L_STR: str_each(st, t->lex, esc_chunk, nullptr); break;
    case L_TRUE: out_c(st, "true"); break;
    case L_FALSE: out_c(st, "false"); break;
    case L_JSON: jcs(st, t->pos); break;
    default: {
        double d = 0;
        keep(st, io_json_float(ln(st, t->pos), loc(t->pos), &d));
        as_double = !integral(d) || d >= 1e21 || d <= -1e21 || (t->has_dt && str_eqc(st, t->dt, XSD "double"));
        if (as_double)
            out_double(st, d);
        else
            out_integer(st, d);
    }
    }
    out_c(st, "\"");
    if (t->lexk == L_JSON) {
        out_c(st, "^^<" RDF "JSON>");
    } else if (t->has_lang) {
        out_c(st, "@");
        str_each(st, t->lang, lower_chunk, nullptr);
    } else if (t->has_dt) {
        out_c(st, "^^<");
        str_each(st, t->dt, raw_chunk, nullptr);
        out_c(st, ">");
    } else if (t->lexk == L_TRUE || t->lexk == L_FALSE) {
        out_c(st, "^^<" XSD "boolean>");
    } else if (t->lexk == L_NUM) {
        out_c(st, as_double ? "^^<" XSD "double>" : "^^<" XSD "integer>");
    }
}

/* Quads */

static bool subject_ok(const struct node *n)
{
    return n->kind == N_IRI || n->kind == N_BLANK;
}

static bool predicate_ok(const struct node *n)
{
    return n->kind == N_IRI || n->kind == N_CONST;
}

static bool graph_ok(const struct node *g)
{
    return g->kind == N_NONE || subject_ok(g);
}

static void emit(struct jld *st, const struct node *s, const struct node *p, const struct term *o,
                 const struct node *g)
{
    if (!subject_ok(s) || !predicate_ok(p) || !graph_ok(g)) return;
    if (o->what == T_VALUE ? o->bad : !(subject_ok(&o->nd) || o->nd.kind == N_CONST)) return;
    out_node(st, s);
    out_c(st, " ");
    out_node(st, p);
    out_c(st, " ");
    out_term(st, o);
    if (g->kind != N_NONE) {
        out_c(st, " ");
        out_node(st, g);
    }
    out_c(st, " .\n");
}

static struct node cnode(uint8_t which)
{
    return (struct node){.kind = N_CONST, .n = which};
}

static struct term node_term(struct node n, uint64_t pos)
{
    return (struct term){.what = T_NODE, .nd = n, .pos = pos};
}

static uint64_t blank_of(struct jld *st, struct str label)
{
    const struct key k = {nullptr, label};
    const uint64_t h = hash_key(st, &k);
    uint64_t n = 0;
    if (ht_find(st, AUX_BLANK, &k, h, &n)) return n;
    n = st->blanks++;
    ht_put(st, AUX_BLANK, label, h, n);
    return n;
}

static struct node fresh(struct jld *st)
{
    return (struct node){.kind = N_BLANK, .n = st->blanks++};
}

static struct node node_of(struct jld *st, struct str s)
{
    if (is_blank(st, s)) return (struct node){.kind = N_BLANK, .n = blank_of(st, s)};
    if (iri_ok(st, s)) return (struct node){.kind = N_IRI, .s = s};
    return (struct node){.kind = N_BAD};
}

static struct node node_x(struct jld *st, const struct xiri *x)
{
    return x->kw != K_NOT ? (struct node){.kind = N_BAD} : node_of(st, x->s);
}

static bool link_live(const struct recv *r)
{
    if (r->kind == R_LIST) return r->live;
    return r->kind == R_PROP && subject_ok(&r->a) && predicate_ok(&r->b) && graph_ok(&r->g);
}

static cn_status deliver(struct jld *st, struct recv *r, const struct term *t)
{
    if (t->what == T_NONE) return CN_OK;
    switch (r->kind) {
    case R_PROP: emit(st, &r->a, &r->b, t, &r->g); break;
    case R_REV: {
        if (t->what != T_NODE) return fail(st, t->pos, E_REV_PROP_VALUE);
        const struct term s = node_term(r->a, t->pos);
        emit(st, &t->nd, &r->b, &s, &r->g);
        break;
    }
    case R_INCL:
        if (t->what != T_NODE) return fail(st, t->pos, E_INCLUDED);
        break;
    case R_LIST: {
        if (r->live) {
            const struct node cell = fresh(st), first = cnode(RDF_FIRST), rest = cnode(RDF_REST);
            if (r->count == 0) {
                r->a = cell;
            } else {
                const struct term c = node_term(cell, t->pos);
                emit(st, &r->b, &rest, &c, &r->g);
            }
            emit(st, &cell, &first, t, &r->g);
            r->b = cell;
        }
        r->count++;
        break;
    }
    default: break;
    }
    return CN_OK;
}

static struct recv list_open(const struct recv *outer)
{
    return (struct recv){.kind = R_LIST, .live = link_live(outer), .g = outer->g};
}

/* The list's head, or rdf:nil, after its last rest. */
static struct term list_close(struct jld *st, const struct recv *l, uint64_t pos)
{
    struct term t = {.what = T_LIST, .pos = pos, .nd = {.kind = N_BAD}};
    if (!l->live) return t;
    t.nd = cnode(RDF_NIL);
    if (l->count == 0) return t;
    const struct node rest = cnode(RDF_REST);
    const struct term nil = node_term(cnode(RDF_NIL), pos);
    emit(st, &l->b, &rest, &nil, &l->g);
    t.nd = l->a;
    return t;
}

/* t as the only item of a list delivered to r. */
static cn_status list_one(struct jld *st, struct recv *r, const struct term *t)
{
    struct recv l = list_open(r);
    CN_TRY(deliver(st, &l, t));
    const struct term head = list_close(st, &l, t->pos);
    return deliver(st, r, &head);
}

/* Value Expansion and literals */

static void lit_check(struct jld *st, struct term *t)
{
    t->bad = (t->has_dt && !iri_ok(st, t->dt)) || (t->has_lang && !lang_ok(st, t->lang));
}

/* The scalar at pos, or the pool string *ps, under the term definition d (nullptr: none). */
static cn_status value_expand(struct jld *st, uint64_t layer, const struct tdef *d, uint64_t pos, const struct str *ps,
                              struct term *t)
{
    *t = (struct term){.what = T_VALUE, .pos = pos};
    const int c = ps != nullptr ? '"' : at(st, pos);
    const uint8_t tm = d != nullptr ? d->type_kw : 0;
    if (c == '"' && (tm == K_ID || tm == K_VOCAB)) {
        struct xiri x;
        CN_TRY(iri_expand(st, layer, ps != nullptr ? *ps : str_dec(st, pos),
                          tm == K_VOCAB ? X_VOCAB | X_DOCREL : X_DOCREL, &x));
        *t = node_term(node_x(st, &x), pos);
        return CN_OK;
    }
    t->lexk = ps != nullptr ? L_STR : c == '"' ? L_JSTR : c == 't' ? L_TRUE : c == 'f' ? L_FALSE : L_NUM;
    if (ps != nullptr) t->lex = *ps;
    if (tm == T_IRI) {
        t->has_dt = true;
        t->dt = d->type;
    } else if (c == '"') {
        const struct layer l = lget(st, layer);
        t->has_lang = d != nullptr && d->lang_set != 0 ? d->lang_set == 2 : l.has_lang;
        t->lang = d != nullptr && d->lang_set != 0 ? d->lang : l.lang;
    }
    lit_check(st, t);
    return CN_OK;
}

/* The triples a container map adds to a node: its type, or its index as a property value. */
static cn_status extras(struct jld *st, const struct env *e, const struct node *id, const struct node *g)
{
    if ((e->ex.has & X_TYPE) != 0) {
        const struct node type = cnode(RDF_TYPE);
        const struct term t = node_term(node_of(st, e->ex.type), 0);
        emit(st, id, &type, &t, g);
    }
    if ((e->ex.has & X_IPROP) != 0) {
        bool found = false;
        struct tdef d;
        struct xiri x;
        struct term t;
        CN_TRY(term_find(st, e->layer, e->ex.ikey, &found, &d, nullptr));
        CN_TRY(iri_expand(st, e->layer, e->ex.ikey, X_VOCAB, &x));
        if (x.kw != K_NOT) return CN_OK;
        const struct node p = node_of(st, x.s);
        CN_TRY(value_expand(st, e->layer, found ? &d : nullptr, 0, &e->ex.index, &t));
        emit(st, id, &p, &t, g);
    }
    return CN_OK;
}

/* A scalar under a property: its property-scoped context applied, then Value Expansion. */
static cn_status scalar(struct jld *st, const struct env *e, uint64_t pos, const struct node *g, struct term *t)
{
    uint64_t layer = e->layer;
    bool found = e->ap.def != NONE;
    struct tdef d = found ? dget(st, e->ap.def) : (struct tdef){0};
    if (found && d.cpos != NONE) {
        CN_TRY(ctx_process(st, layer, d.cpos, d.base, d.has_base, true, true, &layer));
        CN_TRY(term_find(st, layer, e->ap.key, &found, &d, nullptr));
    }
    CN_TRY(value_expand(st, layer, found ? &d : nullptr, pos, nullptr, t));
    if (t->what == T_NODE) return extras(st, e, &t->nd, g);
    if ((e->ex.has & X_IPROP) != 0) return fail(st, pos, E_VALUE_OBJECT);
    return CN_OK;
}

/* The walk */

static cn_status push(struct jld *st, const struct frame *child, uint8_t carry)
{
    st->f.carry = carry;
    CN_TRY(pc_stack_push(&st->frames, &st->f));
    st->f = *child;
    st->depth++;
    return CN_OK;
}

/* The value at pos expanded into rv: a scalar at once, a container as a new frame (*pushed). */
static cn_status expand_item(struct jld *st, uint64_t pos, const struct env *e, struct recv *rv, uint8_t carry,
                             bool *pushed)
{
    *pushed = false;
    const int c = at(st, pos);
    uint64_t unused = 0;
    if (c == 'n' || c < 0) return CN_OK;
    if ((e->flags & E_GWRAP) != 0 && c != '[' && !(c == '{' && mfind(st, pos, "@graph", &unused))) {
        const struct node g = (e->ex.has & X_ID) != 0 ? node_of(st, e->ex.id) : fresh(st);
        const struct term t = node_term(g, pos);
        CN_TRY(deliver(st, rv, &t));
        struct env inner = *e;
        inner.flags &= (uint8_t)~E_GWRAP;
        inner.ex.has &= (uint8_t)~X_ID;
        struct recv r = {.kind = R_DROP, .g = g};
        return expand_item(st, pos, &inner, &r, CARRY_NONE, pushed);
    }
    if (c == '[' || c == '{') {
        struct frame ch = {.kind = c == '[' ? F_ARR : F_OBJ, .pos = pos, .env = *e, .recv = *rv, .tlayer = e->layer};
        if (c == '[') ch.env.flags &= (uint8_t)~E_TOP;
        *pushed = true;
        return push(st, &ch, carry);
    }
    if (e->ap.kind != AP_PROP) return CN_OK;
    struct term t;
    CN_TRY(scalar(st, e, pos, &rv->g, &t));
    return deliver(st, rv, &t);
}

static bool listy(const struct env *e)
{
    return e->ap.kind == AP_PROP && (e->ap.cont & C_LIST) != 0;
}

/* An array, a list (list: its items into lst, its head into recv), or the maps of an @nest value (M_NEST). Nested arrays
 * that flatten keep their place on astk, so depth costs no frame. */
static cn_status step_arr(struct jld *st, bool *done)
{
    struct frame *f = &st->f;
    if (f->phase == P_INIT) {
        f->phase = P_PROPS;
        if (f->list) f->lst = list_open(&f->recv);
        if (at(st, f->pos) != '[') {
            f->it = NONE;
            bool pushed = false;
            CN_TRY(expand_item(st, f->pos, &f->env, &f->lst, CARRY_LST, &pushed));
            if (pushed) return CN_OK;
        } else {
            f->it = afirst(st, f->pos);
        }
    }
    struct recv *rv = f->list ? &f->lst : &f->recv;
    const uint8_t carry = f->list ? CARRY_LST : CARRY_RECV;
    // An item's successor is found only when the item is done, so a deep nest reads the text forward on the way down
    // and backward on the way up instead of jumping between both ends at every level.
    while (f->it != NONE || f->adepth > 0) {
        if (f->it == NONE) {
            const uint64_t nested = apop(st);
            f->adepth--;
            f->it = after(st, nested);
            continue;
        }
        const uint64_t item = f->it;
        const int c = at(st, item);
        if (c == '[' && f->mode != M_NEST && !listy(&f->env)) {
            apush(st, item);
            f->adepth++;
            f->it = afirst(st, item);
            continue;
        }
        f->it = after(st, item);
        bool pushed = false;
        if (f->mode == M_NEST) {
            const struct frame ch = {.kind = F_OBJ, .mode = M_PROPS, .phase = P_PROPS, .pos = item, .it = mfirst(st, item),
                                     .env = f->env, .recv = f->recv, .id = f->id, .tlayer = f->tlayer};
            return push(st, &ch, CARRY_NONE);
        }
        if (c == '[' && listy(&f->env)) {
            const struct frame ch = {.kind = F_ARR, .list = true, .pos = item, .env = f->env, .recv = *rv};
            return push(st, &ch, carry);
        }
        CN_TRY(expand_item(st, item, &f->env, rv, carry, &pushed));
        if (pushed) return CN_OK;
        CN_TRY(st->sticky);
    }
    if (f->list) {
        const struct term head = list_close(st, &f->lst, f->pos);
        CN_TRY(deliver(st, &f->recv, &head));
    }
    *done = true;
    return CN_OK;
}

/* The keywords of an object and its @nest maps, counted and checked. */
struct pre {
    uint64_t pos[K_COUNT];
    uint8_t cnt[K_COUNT];
    uint32_t props;
};

static bool only(const struct pre *pr, uint32_t allowed)
{
    for (uint32_t k = 1; k < K_COUNT; k++)
        if (pr->cnt[k] != 0 && (allowed & (1u << k)) == 0) return false;
    return true;
}

static cn_status prescan_key(struct jld *st, struct pre *pr, uint8_t kw, uint64_t v, bool nested, bool json)
{
    const int c = at(st, v);
    if (nested && kw == K_VALUE) return fail(st, v, E_NEST);
    if (pr->cnt[kw] < UINT8_MAX) pr->cnt[kw]++;
    if (pr->cnt[kw] > 1 && kw != K_TYPE && kw != K_INCLUDED && kw != K_NEST) return fail(st, v, E_COLLIDING);
    if (pr->pos[kw] == NONE) pr->pos[kw] = v;
    uint64_t it = NONE, item = 0;
    switch (kw) {
    case K_ID:
        if (c != '"') return fail(st, v, E_ID_VALUE);
        break;
    case K_TYPE:
        if (c == '[') {
            it = afirst(st, v);
            while (anext(st, &it, &item))
                if (at(st, item) != '"') return fail(st, item, E_TYPE_VALUE);
        } else if (c != '"') {
            return fail(st, v, E_TYPE_VALUE);
        }
        break;
    case K_LANGUAGE:
        if (c != '"') return fail(st, v, E_LANG_STRING);
        break;
    case K_INDEX:
        if (c != '"') return fail(st, v, E_INDEX_VALUE);
        break;
    case K_DIRECTION: {
        const struct str s = c == '"' ? str_dec(st, v) : (struct str){0};
        if (c != '"' || !(str_eqc(st, s, "ltr") || str_eqc(st, s, "rtl"))) return fail(st, v, E_DIRECTION);
        break;
    }
    case K_REVERSE:
        if (c != '{') return fail(st, v, E_REVERSE_VALUE);
        break;
    case K_VALUE:
        if (!json && (c == '[' || c == '{')) return fail(st, v, E_VALUE_VALUE);
        break;
    case K_INCLUDED:
        if (c != '{' && c != '[') return fail(st, v, E_INCLUDED);
        break;
    case K_NEST:
        if (c == '{') {
            apush(st, v | NESTED_BIT);
        } else if (c == '[') {
            it = afirst(st, v);
            while (anext(st, &it, &item)) {
                if (at(st, item) != '{') return fail(st, item, E_NEST);
                apush(st, item | NESTED_BIT);
            }
        } else {
            return fail(st, v, E_NEST);
        }
        break;
    default: break;
    }
    return CN_OK;
}

static cn_status prescan(struct jld *st, uint64_t layer, uint64_t obj, bool json, struct pre *pr)
{
    memset(pr, 0, sizeof *pr);
    for (uint32_t i = 0; i < K_COUNT; i++) pr->pos[i] = NONE;
    const uint64_t base = st->astk_top;
    apush(st, obj);
    cn_status status = CN_OK;
    while (st->astk_top > base && status == CN_OK) {
        const uint64_t m = apop(st);
        uint64_t it = mfirst(st, m & ~NESTED_BIT), k = 0, v = 0;
        while (status == CN_OK && mnext(st, &it, &k, &v)) {
            const struct str ks = str_dec(st, k);
            if (str_eqc(st, ks, "@context")) continue;
            struct xiri x;
            status = iri_expand(st, layer, ks, X_VOCAB, &x);
            if (status != CN_OK || x.kw == K_NULL) continue;
            if (x.kw == K_NOT) {
                if (str_find(st, x.s, ':') != NONE) pr->props++;
                continue;
            }
            status = prescan_key(st, pr, x.kw, v, (m & NESTED_BIT) != 0, json);
        }
    }
    st->astk_top = base;
    return status;
}

/* The frame's own term, delivered to its receiver, or as a one-item list when the frame wraps it. */
static cn_status own(struct jld *st, const struct term *t)
{
    return (st->f.env.flags & E_WRAP) != 0 ? list_one(st, &st->f.recv, t) : deliver(st, &st->f.recv, t);
}

static cn_status value_object(struct jld *st, const struct pre *pr, bool json, struct term *t)
{
    const struct frame *f = &st->f;
    const uint64_t vp = pr->pos[K_VALUE];
    const int c = at(st, vp);
    *t = (struct term){.what = T_VALUE, .pos = vp};
    if (json) {
        t->lexk = L_JSON;
        return CN_OK;
    }
    if (c == 'n') {
        t->what = T_NONE;
        return CN_OK;
    }
    if (pr->cnt[K_LANGUAGE] != 0) {
        if (c != '"') return fail(st, vp, E_LANG_VALUE);
        t->has_lang = true;
        t->lang = str_dec(st, pr->pos[K_LANGUAGE]);
    }
    if (pr->cnt[K_TYPE] != 0) {
        const uint64_t tp = pr->pos[K_TYPE];
        if (at(st, tp) != '"') return fail(st, tp, E_TYPED_VALUE);
        struct xiri x;
        CN_TRY(iri_expand(st, f->tlayer, str_dec(st, tp), X_VOCAB | X_DOCREL, &x));
        if (x.kw != K_NOT || !has_scheme(st, x.s) || is_blank(st, x.s)) return fail(st, tp, E_TYPED_VALUE);
        t->has_dt = true;
        t->dt = x.s;
    }
    t->lexk = c == '"' ? L_JSTR : c == 't' ? L_TRUE : c == 'f' ? L_FALSE : L_NUM;
    lit_check(st, t);
    return CN_OK;
}

#define BIT(k) (1u << (k))

/* Steps 7 to 12 of Expansion: the active context of the object, its type-scoped contexts, and whether its type is
 * @json. */
static cn_status obj_context(struct jld *st, bool *json)
{
    struct frame *f = &st->f;
    const uint64_t pos = f->pos;
    uint64_t layer = f->env.layer, it = 0, k = 0, v = 0, cp = 0;
    const struct layer l = lget(st, layer);
    if (l.prev != NONE && (f->env.flags & E_FROM_MAP) == 0) {
        bool value = false, id = false;
        uint32_t n = 0;
        for (it = mfirst(st, pos); mnext(st, &it, &k, &v); n++) {
            struct xiri x;
            CN_TRY(iri_expand(st, layer, str_dec(st, k), X_VOCAB, &x));
            value = value || x.kw == K_VALUE;
            id = id || x.kw == K_ID;
        }
        if (!value && !(n == 1 && id)) layer = l.prev;
    }
    if (f->env.ap.kind == AP_PROP && f->env.ap.def != NONE) {
        const struct tdef d = dget(st, f->env.ap.def);
        if (d.cpos != NONE) CN_TRY(ctx_process(st, layer, d.cpos, d.base, d.has_base, true, true, &layer));
    }
    if (mfind(st, pos, "@context", &cp))
        CN_TRY(ctx_process(st, layer, cp, st->doc_base, st->has_doc_base, false, true, &layer));
    f->tlayer = layer;
    const uint64_t base = st->kv_top;
    bool first = true;
    *json = false;
    for (it = mfirst(st, pos); mnext(st, &it, &k, &v);) {
        struct xiri x;
        CN_TRY(iri_expand(st, f->tlayer, str_dec(st, k), X_VOCAB, &x));
        if (x.kw != K_TYPE) continue;
        uint64_t last = NONE, tit = at(st, v) == '[' ? afirst(st, v) : NONE, item = v;
        if (at(st, v) == '"') kv_push(st, str_dec(st, v), 0), last = v;
        while (anext(st, &tit, &item))
            if (at(st, item) == '"') kv_push(st, str_dec(st, item), 0), last = item;
        if (first && last != NONE) {
            CN_TRY(iri_expand(st, f->tlayer, str_dec(st, last), X_VOCAB | X_DOCREL, &x));
            *json = x.kw == K_JSON;
        }
        first = false;
    }
    const uint64_t top = st->kv_top;
    kv_sort(st, base, top - base);
    for (uint64_t i = base; i < top; i++) {
        bool found = false;
        struct tdef d;
        CN_TRY(term_find(st, f->tlayer, kv_get(st, i).k, &found, &d, nullptr));
        if (found && d.cpos != NONE) CN_TRY(ctx_process(st, layer, d.cpos, d.base, d.has_base, false, false, &layer));
    }
    st->kv_top = base;
    f->env.layer = layer;
    return CN_OK;
}

/* An object, from its context to its kind: a value, a list or set, the top-level @graph, or a node. */
static cn_status obj_init(struct jld *st, bool *done)
{
    struct frame *f = &st->f;
    bool json = false, pushed = false;
    CN_TRY(obj_context(st, &json));
    struct pre pr;
    CN_TRY(prescan(st, f->env.layer, f->pos, json, &pr));
    if (pr.cnt[K_VALUE] != 0) {
        if (pr.props != 0 || !only(&pr, BIT(K_VALUE) | BIT(K_TYPE) | BIT(K_LANGUAGE) | BIT(K_INDEX) | BIT(K_DIRECTION)) ||
            (pr.cnt[K_TYPE] != 0 && pr.cnt[K_LANGUAGE] != 0))
            return fail(st, f->pos, E_VALUE_OBJECT);
        struct term t;
        CN_TRY(value_object(st, &pr, json, &t));
        if (t.what != T_NONE && (f->env.ex.has & X_IPROP) != 0) return fail(st, f->pos, E_VALUE_OBJECT);
        *done = true;
        return t.what == T_NONE ? CN_OK : own(st, &t);
    }
    struct env e = f->env;
    e.flags = 0;
    e.ex.has = 0;
    if (pr.cnt[K_LIST] != 0 || pr.cnt[K_SET] != 0) {
        if (pr.props != 0 || !only(&pr, BIT(K_LIST) | BIT(K_SET) | BIT(K_INDEX)) ||
            (pr.cnt[K_LIST] != 0 && pr.cnt[K_SET] != 0))
            return fail(st, f->pos, E_SET_LIST);
        f->phase = P_TAIL;
        if (pr.cnt[K_LIST] != 0) {
            if (f->env.ap.kind != AP_PROP) {
                *done = true;
                return CN_OK;
            }
            const struct frame ch = {.kind = F_ARR, .list = true, .pos = pr.pos[K_LIST], .env = e, .recv = f->recv};
            return push(st, &ch, CARRY_RECV);
        }
        if ((f->env.flags & E_WRAP) != 0) {
            f->lst = list_open(&f->recv);
            return expand_item(st, pr.pos[K_SET], &e, &f->lst, CARRY_LST, &pushed);
        }
        return expand_item(st, pr.pos[K_SET], &e, &f->recv, CARRY_RECV, &pushed);
    }
    if (pr.cnt[K_LANGUAGE] != 0 && pr.props == 0 && only(&pr, BIT(K_LANGUAGE))) {
        *done = true;
        return CN_OK;
    }
    if ((f->env.flags & E_TOP) != 0 && pr.cnt[K_GRAPH] != 0 && pr.props == 0 && only(&pr, BIT(K_GRAPH))) {
        f->phase = P_TAIL;
        e.ap = (struct ap){.kind = AP_GRAPH, .def = NONE};
        struct recv r = {.kind = R_DROP, .g = f->recv.g};
        return expand_item(st, pr.pos[K_GRAPH], &e, &r, CARRY_NONE, &pushed);
    }
    if (pr.cnt[K_ID] != 0) {
        struct xiri x;
        CN_TRY(iri_expand(st, f->env.layer, str_dec(st, pr.pos[K_ID]), X_DOCREL, &x));
        f->id = node_x(st, &x);
    } else if ((f->env.ex.has & X_ID) != 0) {
        f->id = node_of(st, f->env.ex.id);
    } else {
        f->id = fresh(st);
    }
    const struct term t = node_term(f->id, f->pos);
    CN_TRY(own(st, &t));
    CN_TRY(extras(st, &f->env, &f->id, &f->recv.g));
    f->phase = P_PROPS;
    f->it = mfirst(st, f->pos);
    return CN_OK;
}

static cn_status types(struct jld *st, uint64_t v)
{
    const struct frame *f = &st->f;
    const struct node type = cnode(RDF_TYPE);
    uint64_t it = at(st, v) == '[' ? afirst(st, v) : NONE, item = v;
    for (bool one = at(st, v) == '"'; one || anext(st, &it, &item); one = false) {
        if (at(st, item) != '"') continue;
        struct xiri x;
        CN_TRY(iri_expand(st, f->tlayer, str_dec(st, item), X_VOCAB | X_DOCREL, &x));
        const struct term t = node_term(node_x(st, &x), item);
        emit(st, &f->id, &type, &t, &f->recv.g);
    }
    return CN_OK;
}

/* A keyword member of a node, an @nest map or an @reverse map. */
static cn_status keyword(struct jld *st, uint8_t kw, uint64_t v, bool *pushed)
{
    const struct frame *f = &st->f;
    struct env e = {.layer = f->env.layer, .ap = f->env.ap};
    switch (kw) {
    case K_TYPE: return types(st, v);
    case K_GRAPH: {
        e.ap = (struct ap){.kind = AP_GRAPH, .def = NONE};
        struct recv r = {.kind = R_DROP, .g = f->id};
        return expand_item(st, v, &e, &r, CARRY_NONE, pushed);
    }
    case K_INCLUDED: {
        struct recv r = {.kind = R_INCL, .g = f->recv.g};
        return expand_item(st, v, &e, &r, CARRY_NONE, pushed);
    }
    case K_REVERSE:
    case K_NEST: {
        const bool arr = at(st, v) == '[';
        const struct frame ch = {.kind = arr ? F_ARR : F_OBJ, .mode = kw == K_REVERSE ? M_REV : arr ? M_NEST : M_PROPS,
                                 .phase = arr ? P_INIT : P_PROPS, .pos = v, .it = arr ? NONE : mfirst(st, v), .env = e,
                                 .recv = {.kind = R_DROP, .g = f->recv.g}, .id = f->id, .tlayer = f->tlayer};
        *pushed = true;
        return push(st, &ch, CARRY_NONE);
    }
    default: return CN_OK;
    }
}

static cn_status property(struct jld *st, struct str key, const struct xiri *x, uint64_t v, bool *pushed)
{
    const struct frame *f = &st->f;
    bool found = false;
    struct tdef d = {0};
    uint64_t di = NONE;
    CN_TRY(term_find(st, f->env.layer, key, &found, &d, &di));
    if (!found) d = (struct tdef){0}, di = NONE;
    const bool rev = d.reverse != (f->mode == M_REV);
    struct recv r = {.kind = rev ? R_REV : R_PROP, .a = f->id, .b = node_of(st, x->s), .g = f->recv.g};
    struct env e = {.layer = f->env.layer,
                    .ap = {.kind = AP_PROP, .key = key, .def = di, .cont = d.container, .tm = d.type_kw}};
    const int c = at(st, v);
    if (d.type_kw == K_JSON) {
        const struct term t = {.what = T_VALUE, .lexk = L_JSON, .pos = v};
        return (d.container & C_LIST) != 0 ? list_one(st, &r, &t) : deliver(st, &r, &t);
    }
    if ((d.container & (C_LANGUAGE | C_INDEX | C_ID | C_TYPE)) != 0 && c == '{') {
        const struct frame ch = {.kind = F_MAP, .mode = (d.container & C_LANGUAGE) != 0 ? M_LANG : M_IDX, .pos = v,
                                 .env = e, .recv = r};
        *pushed = true;
        return push(st, &ch, CARRY_NONE);
    }
    if ((d.container & C_LIST) != 0 && c != '{') {
        if (c == 'n') return CN_OK;
        const struct frame ch = {.kind = F_ARR, .list = true, .pos = v, .env = e, .recv = r};
        *pushed = true;
        return push(st, &ch, CARRY_NONE);
    }
    if ((d.container & C_LIST) != 0) e.flags |= E_WRAP;
    if ((d.container & C_GRAPH) != 0) e.flags |= E_GWRAP;
    return expand_item(st, v, &e, &r, CARRY_NONE, pushed);
}

/* The members of a node, of an @nest map (M_PROPS) or of an @reverse map (M_REV), from f->it. */
static cn_status obj_props(struct jld *st, bool *done)
{
    struct frame *f = &st->f;
    uint64_t k = 0, v = 0;
    while (mnext(st, &f->it, &k, &v)) {
        const struct str ks = str_dec(st, k);
        if (str_eqc(st, ks, "@context")) continue;
        struct xiri x;
        bool pushed = false;
        CN_TRY(iri_expand(st, f->env.layer, ks, X_VOCAB, &x));
        if (x.kw == K_NULL) continue;
        if (x.kw != K_NOT) {
            if (f->mode == M_REV) return fail(st, k, E_REV_PROP_MAP);
            CN_TRY(keyword(st, x.kw, v, &pushed));
        } else if (str_find(st, x.s, ':') != NONE) {
            CN_TRY(property(st, ks, &x, v, &pushed));
        }
        if (pushed) return CN_OK;
        CN_TRY(st->sticky);
    }
    *done = true;
    return CN_OK;
}

static cn_status step_obj(struct jld *st, bool *done)
{
    struct frame *f = &st->f;
    if (f->phase == P_INIT) {
        const uint64_t depth = st->depth;
        CN_TRY(obj_init(st, done));
        if (*done || st->depth != depth) return CN_OK;
    }
    if (f->phase == P_TAIL) {
        if ((f->env.flags & E_WRAP) != 0 && f->lst.kind == R_LIST) {
            const struct term head = list_close(st, &f->lst, f->pos);
            CN_TRY(deliver(st, &f->recv, &head));
        }
        *done = true;
        return CN_OK;
    }
    return obj_props(st, done);
}

/* A language map's entry: each string a literal tagged with the key. */
static cn_status lang_entry(struct jld *st, struct str key, uint64_t v)
{
    struct frame *f = &st->f;
    struct xiri x;
    CN_TRY(iri_expand(st, f->env.layer, key, X_VOCAB, &x));
    uint64_t it = at(st, v) == '[' ? afirst(st, v) : NONE, item = v;
    for (bool one = at(st, v) != '['; one || anext(st, &it, &item); one = false) {
        const int c = at(st, item);
        if (c == 'n') continue;
        if (c != '"') return fail(st, item, E_LANG_MAP);
        struct term t = {.what = T_VALUE, .lexk = L_JSTR, .pos = item, .has_lang = x.kw != K_NONE, .lang = key};
        lit_check(st, &t);
        CN_TRY(deliver(st, &f->recv, &t));
    }
    return CN_OK;
}

/* A language, index, @id or @type map: each value expanded with what its key adds. */
static cn_status step_map(struct jld *st, bool *done)
{
    struct frame *f = &st->f;
    if (f->phase == P_INIT) {
        f->phase = P_PROPS;
        f->it = mfirst(st, f->pos);
    }
    const uint16_t cont = f->env.ap.cont;
    uint64_t k = 0, v = 0;
    while (mnext(st, &f->it, &k, &v)) {
        const struct str ks = str_dec(st, k);
        if (f->mode == M_LANG) {
            CN_TRY(lang_entry(st, ks, v));
            continue;
        }
        struct env e = f->env;
        e.flags = (uint8_t)(E_FROM_MAP | ((cont & C_GRAPH) != 0 ? E_GWRAP : 0));
        e.ex = (struct extras){0};
        if ((cont & C_TYPE) != 0) {
            const struct layer l = lget(st, e.layer);
            if (l.prev != NONE) e.layer = l.prev;
            bool found = false;
            struct tdef kd;
            CN_TRY(term_find(st, e.layer, ks, &found, &kd, nullptr));
            if (found && kd.cpos != NONE) CN_TRY(ctx_process(st, e.layer, kd.cpos, kd.base, kd.has_base, false, true, &e.layer));
        }
        struct xiri xi;
        CN_TRY(iri_expand(st, f->env.layer, ks, X_VOCAB, &xi));
        if (xi.kw != K_NONE) {
            if ((cont & C_ID) != 0) {
                struct xiri y;
                CN_TRY(iri_expand(st, f->env.layer, ks, X_DOCREL, &y));
                if (y.kw == K_NOT) e.ex.has = X_ID, e.ex.id = y.s;
            } else if ((cont & C_TYPE) != 0) {
                if (xi.kw == K_NOT) e.ex.has = X_TYPE, e.ex.type = xi.s;
            } else if ((cont & C_INDEX) != 0 && f->env.ap.def != NONE) {
                const struct tdef d = dget(st, f->env.ap.def);
                if (d.has_index) e.ex.has = X_IPROP, e.ex.ikey = d.index, e.ex.index = ks;
            }
        }
        bool pushed = false;
        CN_TRY(expand_item(st, v, &e, &f->recv, CARRY_RECV, &pushed));
        if (pushed) return CN_OK;
        CN_TRY(st->sticky);
    }
    *done = true;
    return CN_OK;
}

static cn_status step_root(struct jld *st, bool *done)
{
    struct frame *f = &st->f;
    if (f->phase == P_INIT) {
        f->phase = P_TAIL;
        bool pushed = false;
        CN_TRY(expand_item(st, f->pos, &f->env, &f->recv, CARRY_NONE, &pushed));
        if (pushed) return CN_OK;
    }
    *done = true;
    return CN_OK;
}

/* Past a UTF-8 byte order mark, which JSON readers may skip. */
static uint64_t text_start(struct io_nt_line *line)
{
    return line->len >= 3 && io_nt_at(line, 0) == 0xEF && io_nt_at(line, 1) == 0xBB && io_nt_at(line, 2) == 0xBF ? 3 : 0;
}

static cn_status walk(struct jld *st)
{
    st->f = (struct frame){.kind = F_ROOT, .pos = ws(st, text_start(&st->dl)), .env = {.layer = 0, .flags = E_TOP, .ap = {.def = NONE}},
                           .recv = {.kind = R_DROP}};
    st->depth = 1;
    while (st->depth > 0) {
        bool done = false;
        cn_status status;
        switch (st->f.kind) {
        case F_ARR: status = step_arr(st, &done); break;
        case F_OBJ: status = step_obj(st, &done); break;
        case F_MAP: status = step_map(st, &done); break;
        default: status = step_root(st, &done); break;
        }
        CN_TRY(st->sticky);
        CN_TRY(st->dl.status);
        CN_TRY(st->cl.status);
        CN_TRY(status);
        if ((++st->steps & (CANCEL_EVERY - 1)) == 0 && st->ctx->cancel != nullptr &&
            atomic_load_explicit(st->ctx->cancel, memory_order_relaxed) != 0)
            return base_error_set(st->ctx->error, CN_ERR_CANCELLED, 0, "cancelled");
        if (!done) continue;
        const struct recv carry = st->f.recv;
        if (--st->depth == 0) break;
        CN_TRY(pc_stack_pop(&st->frames, &st->f));
        if (st->f.carry == CARRY_RECV)
            st->f.recv = carry;
        else if (st->f.carry == CARRY_LST)
            st->f.lst = carry;
    }
    return CN_OK;
}

/* Setup: the arrays, the document in temp and checked, the root context. */

static cn_status conv_in_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    const struct io_conv_in *in = ctx;
    return in->read(in->ctx, dst, cap, got);
}

/* io_json's work arrays live on pages: one element set and parked, so they never grow into slabs again. */
static cn_status json_work_open(struct jld *st)
{
    static const uint8_t zeros[PC_ELEM_MAX] = {0};
    CN_TRY(io_json_work_open(&st->w, st->ctx));
    struct pc_array *arrays[] = {&st->w.frames, &st->w.sizes, &st->w.members};
    for (uint32_t i = 0; i < 3; i++) {
        CN_TRY(pc_array_set(arrays[i], 0, zeros));
        CN_TRY(pc_array_park(arrays[i]));
    }
    return CN_OK;
}

static cn_status run(struct jld *st, struct io_conv_in *in)
{
    struct pc_array *arrays[] = {&st->ends[0], &st->ends[1], &st->ht, &st->layers, &st->defs, &st->kv, &st->astk,
                                 &st->chain, &st->pieces};
    const uint32_t sizes[] = {sizeof(struct span), sizeof(struct span), sizeof(struct hent), sizeof(struct layer),
                              sizeof(struct tdef), sizeof(struct kv), sizeof(uint64_t), sizeof(struct str),
                              sizeof(struct base_iri_piece)};
    for (uint32_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) CN_TRY(pc_array_open(arrays[i], st->ctx, sizes[i], 0));
    CN_TRY(pc_stack_open(&st->frames, st->ctx, sizeof(struct frame)));
    CN_TRY(pc_stack_open(&st->cw, st->ctx, sizeof(struct citem)));
    CN_TRY(pc_stack_open(&st->dstk, st->ctx, sizeof(uint64_t)));
    CN_TRY(json_work_open(st));
    CN_TRY(tmp_stream_create(st->ctx, TMP_REWINDABLE, &st->pool));
    CN_TRY(tmp_stream_create(st->ctx, TMP_REWINDABLE, &st->doc));
    uint64_t len = 0;
    CN_TRY(copy_in(st, 0, &st->doc, 0, conv_in_read, in, &len));
    CN_TRY(tmp_stream_seal(&st->doc));
    st->dl = (struct io_nt_line){.stream = &st->doc, .len = len};
    st->cl = (struct io_nt_line){.stream = &st->cdoc, .len = 0};
    uint64_t end = 0, err_pos = 0;
    uint8_t kind = 0;
    const char *reason = nullptr;
    const cn_status status = io_json_check(&st->dl, &st->w, io_json_ws(&st->dl, text_start(&st->dl)), &end, &kind, &err_pos, &reason);
    if (status == CN_ERR_IMPORT_CORRUPT) return fail(st, err_pos, reason);
    CN_TRY(status);
    if (io_json_ws(&st->dl, end) != len) return fail(st, end, E_TRAILING);
    st->def_layer = NONE;
    st->def_cur = NONE;
    if (st->opt->base_iri.len > 0) {
        CN_TRY(io_conv_base(&st->opt->base_iri, &st->pool));
        st->doc_base = (struct str){st->pool_len, st->opt->base_iri.len};
        st->pool_len += st->doc_base.len;
        st->has_doc_base = true;
    }
    lnew(st, NONE);
    CN_TRY(st->sticky);
    return walk(st);
}

cn_status io_conv_jsonld(struct run_ctx *ctx, const struct io_options *options, struct io_conv_in *in,
                         struct tmp_stream *out, struct io_conv_error *err)
{
    mem_slab slab = {nullptr};
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    struct jld *st = slab.ptr;
    memset(st, 0, sizeof *st);
    st->ctx = ctx;
    st->opt = options;
    st->out = out;
    st->err = err;
    cn_status status = run(st, in);
    if (status == CN_OK) out_flush(st);
    if (st->sticky != CN_OK) status = st->sticky;
    struct pc_array *arrays[] = {&st->ends[0], &st->ends[1], &st->ht, &st->layers, &st->defs, &st->kv, &st->astk,
                                 &st->chain, &st->pieces};
    for (uint32_t i = 0; i < sizeof arrays / sizeof arrays[0]; i++) pc_array_close(arrays[i]);
    pc_stack_close(&st->frames);
    pc_stack_close(&st->cw);
    pc_stack_close(&st->dstk);
    io_json_work_close(&st->w);
    tmp_stream_drop(&st->pool);
    tmp_stream_drop(&st->doc);
    tmp_stream_drop(&st->cdoc);
    mem_slab_put(ctx->runtime, ctx->account, slab);
    return status;
}
