/* io_conv_jsonld: JSON-LD documents and the N-Quads they give, compared as sets with blank nodes matched by
 * isomorphism; remote contexts through a host map; the spec's errors with their offsets; long documents. */
#include <stdlib.h>
#include <string.h>

#include "io_conv.h"
#include "io_json.h"
#include "io_test.h"

#define EXPECT(cond)                                                                                                   \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("  %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                        \
            *failed = 1;                                                                                               \
        }                                                                                                              \
    } while (0)

#define E "http://e/"
#define XSD "http://www.w3.org/2001/XMLSchema#"
#define RDF "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
#define FIRST " <" RDF "first> "
#define REST " <" RDF "rest> "
#define NIL "<" RDF "nil>"
#define TYPE " <" RDF "type> "

/* The input in pieces of piece bytes. */
struct mem_in {
    const char *p;
    size_t n, at;
    uint32_t piece;
};

static cn_status mem_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    struct mem_in *in = ctx;
    size_t take = in->n - in->at;
    if (take > cap) take = cap;
    if (in->piece != 0 && take > in->piece) take = in->piece;
    memcpy(dst, in->p + in->at, take);
    in->at += take;
    *got = (uint32_t)take;
    return CN_OK;
}

/* A host map over documents in memory. */
struct doc {
    const char *url, *text;
};

struct docs {
    const struct doc *list;
    uint32_t n;
    uint32_t found, closed;
    struct mem_in in;
};

static cn_status src_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct docs *d = ctx;
    if (d->in.at == d->in.n) {
        *n = 0;
        return CN_EOF;
    }
    return mem_read(&d->in, dst, cap, n);
}

static void src_close(void *ctx)
{
    ((struct docs *)ctx)->closed++;
}

static cn_status map_find(void *ctx, cn_slice url, struct io_source *out)
{
    struct docs *d = ctx;
    for (uint32_t i = 0; i < d->n; i++) {
        if (strlen(d->list[i].url) != url.len || memcmp(d->list[i].url, url.ptr, url.len) != 0) continue;
        d->in = (struct mem_in){d->list[i].text, strlen(d->list[i].text), 0, 5};
        d->found++;
        *out = (struct io_source){.read = src_read, .close = src_close, .ctx = d};
        return CN_OK;
    }
    return CN_ERR_NOT_FOUND;
}

struct result {
    cn_status status;
    struct io_conv_error err;
    char *text;
    size_t len;
    uint32_t peak;
};

static void convert(struct io_test *test, const char *doc, size_t len, struct docs *docs, const char *base,
                    struct result *r)
{
    struct io_context_map map = {map_find, docs};
    struct io_options opt = {.contexts = docs != nullptr ? &map : nullptr};
    if (base != nullptr) opt.base_iri = base_src_slice(&(cn_slice){(const uint8_t *)base, strlen(base)});
    struct mem_in mi = {doc, len, 0, 13};
    struct io_conv_in in = {mem_read, &mi};
    struct tmp_stream out = {0};
    *r = (struct result){0};
    uint32_t base_slabs = tmp_test_slabs(&test->base);
    r->status = tmp_stream_create(&test->base.ctx, TMP_REWINDABLE, &out);
    if (r->status == CN_OK) r->status = io_conv_jsonld(&test->base.ctx, &opt, &in, &out, &r->err);
    struct mem_stats stats;
    mem_stats_read(test->base.base.runtime, &stats);
    r->peak = stats.peak_slabs[MEM_ACC_FIRST_DYNAMIC] - test->base.scratch_slabs - base_slabs;
    if (r->status == CN_OK) r->status = tmp_stream_seal(&out);
    r->text = malloc(out.length + 1);
    if (r->status == CN_OK && r->text != nullptr) {
        struct tmp_reader reader;
        r->status = tmp_reader_open(&out, &reader);
        while (r->status == CN_OK && r->len < out.length) {
            uint32_t n = 0;
            uint64_t left = out.length - r->len;
            r->status = tmp_stream_read(&reader, (uint8_t *)r->text + r->len, left > (1u << 20) ? 1u << 20 : (uint32_t)left, &n);
            r->len += n;
        }
        if (r->status == CN_OK || r->status == CN_EOF) r->status = CN_OK;
        tmp_reader_close(&reader);
    }
    if (r->text != nullptr) r->text[r->len] = 0;
    tmp_stream_drop(&out);
}

/* N-Quads lines as terms, and a match of two sets of them with blank nodes renamed one to one. */
enum : uint32_t { QUADS_MAX = 64 };

struct quad {
    const char *t[4];
    uint32_t n[4];
    uint32_t line_len;
};

static const char *term_end(const char *p)
{
    if (*p == '<') {
        while (*p != 0 && *p != '>') p++;
        return *p != 0 ? p + 1 : p;
    }
    if (*p == '"') {
        for (p++; *p != 0 && *p != '"'; p++)
            if (*p == '\\' && p[1] != 0) p++;
        if (*p != 0) p++;
        if (*p == '@') {
            while (*p != 0 && *p != ' ') p++;
        } else if (p[0] == '^' && p[1] == '^') {
            while (*p != 0 && *p != '>') p++;
            if (*p != 0) p++;
        }
        return p;
    }
    while (*p != 0 && *p != ' ') p++;
    return p;
}

/* The quads of text, duplicates dropped; UINT32_MAX when a line does not parse or there are too many. */
static uint32_t parse_quads(const char *text, struct quad *q)
{
    uint32_t n = 0;
    for (const char *p = text; *p != 0;) {
        const char *eol = strchr(p, '\n');
        if (eol == nullptr) return UINT32_MAX;
        if (n == QUADS_MAX) return UINT32_MAX;
        struct quad cur = {.line_len = (uint32_t)(eol - p)};
        uint32_t k = 0;
        const char *s = p;
        while (s < eol && *s != '.') {
            if (k == 4) return UINT32_MAX;
            const char *e = term_end(s);
            cur.t[k] = s;
            cur.n[k++] = (uint32_t)(e - s);
            s = e;
            while (*s == ' ') s++;
        }
        if (k < 3) return UINT32_MAX;
        bool dup = false;
        for (uint32_t i = 0; i < n && !dup; i++)
            dup = q[i].line_len == cur.line_len && memcmp(q[i].t[0], p, cur.line_len) == 0;
        if (!dup) q[n++] = cur;
        p = eol + 1;
    }
    return n;
}

struct iso {
    const struct quad *got, *want;
    uint32_t n, nmap;
    bool used[QUADS_MAX];
    const char *gl[4 * QUADS_MAX], *wl[4 * QUADS_MAX];
    uint32_t gn[4 * QUADS_MAX], wn[4 * QUADS_MAX];
};

static bool blank(const char *t, uint32_t n)
{
    return n > 2 && t[0] == '_' && t[1] == ':';
}

static bool same(const char *a, uint32_t an, const char *b, uint32_t bn)
{
    return an == bn && memcmp(a, b, an) == 0;
}

static bool term_match(struct iso *s, const char *g, uint32_t gn, const char *w, uint32_t wn)
{
    if (blank(g, gn) != blank(w, wn)) return false;
    if (!blank(g, gn)) return same(g, gn, w, wn);
    for (uint32_t i = 0; i < s->nmap; i++) {
        if (same(s->gl[i], s->gn[i], g, gn)) return same(s->wl[i], s->wn[i], w, wn);
        if (same(s->wl[i], s->wn[i], w, wn)) return false;
    }
    s->gl[s->nmap] = g, s->gn[s->nmap] = gn, s->wl[s->nmap] = w, s->wn[s->nmap] = wn;
    s->nmap++;
    return true;
}

static bool solve(struct iso *s, uint32_t i)
{
    if (i == s->n) return true;
    const struct quad *g = &s->got[i];
    for (uint32_t j = 0; j < s->n; j++) {
        if (s->used[j]) continue;
        const struct quad *w = &s->want[j];
        const uint32_t mark = s->nmap;
        bool ok = true;
        for (uint32_t k = 0; k < 4 && ok; k++) ok = term_match(s, g->t[k], g->n[k], w->t[k], w->n[k]);
        if (ok) {
            s->used[j] = true;
            if (solve(s, i + 1)) return true;
            s->used[j] = false;
        }
        s->nmap = mark;
    }
    return false;
}

static struct quad g_got[QUADS_MAX], g_want[QUADS_MAX];
static struct iso g_iso;

static bool isomorphic(const char *got, const char *want)
{
    const uint32_t n = parse_quads(got, g_got), m = parse_quads(want, g_want);
    if (n == UINT32_MAX || n != m) return false;
    memset(&g_iso, 0, sizeof g_iso);
    g_iso.got = g_got, g_iso.want = g_want, g_iso.n = n;
    return solve(&g_iso, 0);
}

/* A document, its base and the quads it gives. */
struct ok_case {
    const char *doc;
    const char *want;
    const char *base;
};

static void expect_quads(struct io_test *test, const struct ok_case *c, struct docs *docs, int *failed)
{
    struct result r;
    convert(test, c->doc, strlen(c->doc), docs, c->base, &r);
    if (r.status != CN_OK || r.text == nullptr || !isomorphic(r.text, c->want)) {
        printf("  case %s\n  status %u reason %s at %llu\n  got:\n%s  want:\n%s", c->doc, (unsigned)r.status,
               r.status == CN_ERR_IMPORT_CORRUPT ? r.err.reason : "-", (unsigned long long)r.err.offset,
               r.text != nullptr ? r.text : "(none)\n", c->want);
        *failed = 1;
    }
    free(r.text);
}

/* A refused document: its reason, and the offset of the first occurrence of at in it. */
struct err_case {
    const char *doc;
    const char *reason;
    const char *at;
};

static void expect_error(struct io_test *test, const struct err_case *c, struct docs *docs, int *failed)
{
    struct result r;
    convert(test, c->doc, strlen(c->doc), docs, nullptr, &r);
    const char *hit = strstr(c->doc, c->at);
    const uint64_t want = hit != nullptr ? (uint64_t)(hit - c->doc) : UINT64_MAX;
    if (r.status != CN_ERR_IMPORT_CORRUPT || r.err.reason == nullptr || strcmp(r.err.reason, c->reason) != 0 ||
        r.err.offset != want) {
        printf("  case %s\n  status %u reason %s at %llu, want %s at %llu\n", c->doc, (unsigned)r.status,
               r.err.reason != nullptr ? r.err.reason : "-", (unsigned long long)r.err.offset, c->reason,
               (unsigned long long)want);
        *failed = 1;
    }
    free(r.text);
}

/* Expansion */

static const struct ok_case expand_cases[] = {
    /* terms, prefixes and @vocab */
    {"{\"@context\":{\"name\":\"" E "name\"},\"@id\":\"" E "a\",\"name\":\"Alice\"}",
     "<" E "a> <" E "name> \"Alice\" .\n", nullptr},
    {"{\"@context\":{\"ex\":\"" E "\"},\"@id\":\"ex:a\",\"ex:p\":\"v\"}", "<" E "a> <" E "p> \"v\" .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\"},\"@id\":\"" E "a\",\"p\":\"v\",\"@type\":\"T\"}",
     "<" E "a> <" E "p> \"v\" .\n<" E "a>" TYPE "<" E "T> .\n", nullptr},
    {"{\"@context\":{\"ex\":{\"@id\":\"" E "x\",\"@prefix\":false}},\"@id\":\"" E "a\",\"" E "p\":{\"@id\":\"ex:b\"}}",
     "<" E "a> <" E "p> <ex:b> .\n", nullptr},
    {"{\"@context\":{\"ex\":\"" E "\",\"ex:q\":{\"@type\":\"@id\"}},\"@id\":\"" E "a\",\"ex:q\":\"ex:b\"}",
     "<" E "a> <" E "q> <" E "b> .\n", nullptr},
    /* @base, the options' base and relative IRIs */
    {"{\"@context\":{\"@base\":\"" E "dir/\"},\"@id\":\"a\",\"" E "p\":{\"@id\":\"../b\"}}",
     "<" E "dir/a> <" E "p> <" E "b> .\n", nullptr},
    {"{\"@id\":\"#x\",\"" E "p\":\"v\"}", "<" E "doc#x> <" E "p> \"v\" .\n", E "doc"},
    {"{\"@id\":\"rel\",\"" E "p\":\"v\"}", "", nullptr},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@id\":\"rel\"},\"rel\":\"dropped\"}", "", nullptr},
    {"{\"@context\":{\"@base\":null},\"@id\":\"x\",\"" E "p\":\"v\"}", "", E "doc"},
    /* type coercion */
    {"{\"@context\":{\"knows\":{\"@id\":\"" E "knows\",\"@type\":\"@id\"}},\"@id\":\"" E "a\",\"knows\":\"" E "b\"}",
     "<" E "a> <" E "knows> <" E "b> .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\",\"k\":{\"@type\":\"@vocab\"}},\"@id\":\"" E "a\",\"k\":\"B\"}",
     "<" E "a> <" E "k> <" E "B> .\n", nullptr},
    {"{\"@context\":{\"d\":{\"@id\":\"" E "d\",\"@type\":\"" E "T\"}},\"@id\":\"" E "a\",\"d\":[\"x\",5]}",
     "<" E "a> <" E "d> \"x\"^^<" E "T> .\n<" E "a> <" E "d> \"5\"^^<" E "T> .\n", nullptr},
    /* languages */
    {"{\"@context\":{\"@language\":\"EN\"},\"@id\":\"" E "a\",\"" E "p\":\"hi\"}", "<" E "a> <" E "p> \"hi\"@en .\n",
     nullptr},
    {"{\"@context\":{\"@language\":\"en\",\"t\":{\"@id\":\"" E "t\",\"@language\":\"fr\"},\"n\":{\"@id\":\"" E
     "n\",\"@language\":null}},\"@id\":\"" E "a\",\"t\":\"x\",\"n\":\"y\"}",
     "<" E "a> <" E "t> \"x\"@fr .\n<" E "a> <" E "n> \"y\" .\n", nullptr},
    /* containers */
    {"{\"@context\":{\"l\":{\"@id\":\"" E "l\",\"@container\":\"@list\"}},\"@id\":\"" E "a\",\"l\":[\"x\",\"y\"]}",
     "<" E "a> <" E "l> _:l1 .\n_:l1" FIRST "\"x\" .\n_:l1" REST "_:l2 .\n_:l2" FIRST "\"y\" .\n_:l2" REST NIL " .\n",
     nullptr},
    {"{\"@context\":{\"l\":{\"@id\":\"" E "l\",\"@container\":\"@list\"}},\"@id\":\"" E "a\",\"l\":\"x\"}",
     "<" E "a> <" E "l> _:l1 .\n_:l1" FIRST "\"x\" .\n_:l1" REST NIL " .\n", nullptr},
    {"{\"@context\":{\"l\":{\"@id\":\"" E "l\",\"@container\":\"@list\"}},\"@id\":\"" E "a\",\"l\":{\"@id\":\"" E "b\"}}",
     "<" E "a> <" E "l> _:l1 .\n_:l1" FIRST "<" E "b> .\n_:l1" REST NIL " .\n", nullptr},
    {"{\"@context\":{\"s\":{\"@id\":\"" E "s\",\"@container\":\"@set\"}},\"@id\":\"" E "a\",\"s\":[\"x\",[\"y\"]]}",
     "<" E "a> <" E "s> \"x\" .\n<" E "a> <" E "s> \"y\" .\n", nullptr},
    {"{\"@context\":{\"lm\":{\"@id\":\"" E "lm\",\"@container\":\"@language\"}},\"@id\":\"" E
     "a\",\"lm\":{\"en\":\"hi\",\"fr\":[\"salut\",\"allo\",null],\"@none\":\"raw\"}}",
     "<" E "a> <" E "lm> \"hi\"@en .\n<" E "a> <" E "lm> \"salut\"@fr .\n<" E "a> <" E "lm> \"allo\"@fr .\n<" E
     "a> <" E "lm> \"raw\" .\n",
     nullptr},
    {"{\"@context\":{\"im\":{\"@id\":\"" E "im\",\"@container\":\"@index\"}},\"@id\":\"" E "a\",\"im\":{\"k1\":{\"@id\":\"" E
     "b\"},\"k2\":[\"v\"]}}",
     "<" E "a> <" E "im> <" E "b> .\n<" E "a> <" E "im> \"v\" .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\",\"im\":{\"@id\":\"" E "im\",\"@container\":\"@index\",\"@index\":\"tag\"}},\"@id\":\"" E
     "a\",\"im\":{\"t1\":{\"@id\":\"" E "b\"},\"@none\":{\"@id\":\"" E "c\"}}}",
     "<" E "a> <" E "im> <" E "b> .\n<" E "b> <" E "tag> \"t1\" .\n<" E "a> <" E "im> <" E "c> .\n", nullptr},
    {"{\"@context\":{\"idm\":{\"@id\":\"" E "idm\",\"@container\":\"@id\"}},\"@id\":\"" E "a\",\"idm\":{\"" E
     "b\":{\"" E "p\":\"v\"}}}",
     "<" E "a> <" E "idm> <" E "b> .\n<" E "b> <" E "p> \"v\" .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\",\"tm\":{\"@id\":\"" E "tm\",\"@container\":\"@type\"}},\"@id\":\"" E
     "a\",\"tm\":{\"T1\":{\"@id\":\"" E "b\"},\"T2\":\"" E "c\"}}",
     "<" E "a> <" E "tm> <" E "b> .\n<" E "b>" TYPE "<" E "T1> .\n<" E "a> <" E "tm> <" E "c> .\n<" E "c>" TYPE "<" E
     "T2> .\n",
     nullptr},
    {"{\"@context\":{\"g\":{\"@id\":\"" E "g\",\"@container\":\"@graph\"}},\"@id\":\"" E "a\",\"g\":{\"@id\":\"" E
     "b\",\"" E "p\":\"v\"}}",
     "<" E "a> <" E "g> _:g .\n<" E "b> <" E "p> \"v\" _:g .\n", nullptr},
    {"{\"@context\":{\"g\":{\"@id\":\"" E "g\",\"@container\":[\"@graph\",\"@id\"]}},\"@id\":\"" E "a\",\"g\":{\"" E
     "G1\":{\"@id\":\"" E "b\",\"" E "p\":\"v\"}}}",
     "<" E "a> <" E "g> <" E "G1> .\n<" E "b> <" E "p> \"v\" <" E "G1> .\n", nullptr},
    /* @nest and @included */
    {"{\"@context\":{\"@vocab\":\"" E "\",\"n\":\"@nest\"},\"@id\":\"" E "a\",\"n\":{\"p\":\"v\",\"n\":[{\"q\":\"w\"}]}}",
     "<" E "a> <" E "p> \"v\" .\n<" E "a> <" E "q> \"w\" .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\",\"n\":\"@nest\"},\"n\":{\"@id\":\"" E "a\"},\"p\":\"v\"}",
     "<" E "a> <" E "p> \"v\" .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\"},\"@id\":\"" E "a\",\"p\":\"v\",\"@included\":[{\"@id\":\"" E "b\",\"q\":\"w\"}]}",
     "<" E "a> <" E "p> \"v\" .\n<" E "b> <" E "q> \"w\" .\n", nullptr},
    /* @reverse */
    {"{\"@context\":{\"parent\":{\"@reverse\":\"" E "child\"}},\"@id\":\"" E "a\",\"parent\":{\"@id\":\"" E "b\"}}",
     "<" E "b> <" E "child> <" E "a> .\n", nullptr},
    {"{\"@id\":\"" E "a\",\"@reverse\":{\"" E "child\":[{\"@id\":\"" E "b\"},{\"@id\":\"" E "c\",\"" E "p\":\"v\"}]}}",
     "<" E "b> <" E "child> <" E "a> .\n<" E "c> <" E "child> <" E "a> .\n<" E "c> <" E "p> \"v\" .\n", nullptr},
    {"{\"@context\":{\"parent\":{\"@reverse\":\"" E "child\"}},\"@id\":\"" E "a\",\"@reverse\":{\"parent\":{\"@id\":\"" E
     "b\"}}}",
     "<" E "a> <" E "child> <" E "b> .\n", nullptr},
    /* scoped contexts */
    {"{\"@context\":{\"@vocab\":\"" E "\",\"p\":{\"@context\":{\"@vocab\":\"http://f/\"}}},\"@id\":\"" E
     "a\",\"p\":{\"@id\":\"" E "b\",\"q\":\"v\"}}",
     "<" E "a> <" E "p> <" E "b> .\n<" E "b> <http://f/q> \"v\" .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\",\"T\":{\"@context\":{\"q\":\"http://f/q\"}}},\"@id\":\"" E
     "a\",\"@type\":\"T\",\"q\":\"v\",\"r\":{\"@id\":\"" E "b\",\"q\":\"w\"}}",
     "<" E "a>" TYPE "<" E "T> .\n<" E "a> <http://f/q> \"v\" .\n<" E "a> <" E "r> <" E "b> .\n<" E "b> <" E
     "q> \"w\" .\n",
     nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\",\"T\":{\"@context\":{\"@propagate\":true,\"q\":\"http://f/q\"}}},\"@id\":\"" E
     "a\",\"@type\":\"T\",\"r\":{\"@id\":\"" E "b\",\"q\":\"w\"}}",
     "<" E "a>" TYPE "<" E "T> .\n<" E "a> <" E "r> <" E "b> .\n<" E "b> <http://f/q> \"w\" .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\",\"p\":{\"@context\":{\"@language\":\"de\"}}},\"@id\":\"" E "a\",\"p\":\"x\"}",
     "<" E "a> <" E "p> \"x\"@de .\n", nullptr},
    /* @protected, a late context, null contexts, term nulling, aliases */
    {"{\"@context\":[{\"@protected\":true,\"p\":\"" E "p\"},{\"p\":\"" E "p\"}],\"@id\":\"" E "a\",\"p\":\"v\"}",
     "<" E "a> <" E "p> \"v\" .\n", nullptr},
    {"{\"@context\":{\"@protected\":true,\"p\":\"" E "p\",\"s\":{\"@id\":\"" E "s\",\"@context\":{\"p\":\"http://f/p\"}}},\"@id\":\"" E
     "a\",\"s\":{\"@id\":\"" E "b\",\"p\":\"v\"}}",
     "<" E "a> <" E "s> <" E "b> .\n<" E "b> <http://f/p> \"v\" .\n", nullptr},
    {"{\"@id\":\"" E "a\",\"p\":\"v\",\"@context\":{\"p\":\"" E "p\"}}", "<" E "a> <" E "p> \"v\" .\n", nullptr},
    {"{\"@context\":{\"p\":\"" E "p\"},\"@id\":\"" E "a\",\"" E "q\":{\"@context\":null,\"@id\":\"" E "b\",\"p\":\"x\"}}",
     "<" E "a> <" E "q> <" E "b> .\n", nullptr},
    {"{\"@context\":[{\"p\":\"" E "p\"},{\"p\":null}],\"@id\":\"" E "a\",\"p\":\"v\"}", "", nullptr},
    {"{\"@context\":{\"id\":\"@id\",\"type\":\"@type\",\"val\":\"@value\"},\"id\":\"" E "a\",\"type\":\"" E "T\",\"" E
     "p\":{\"val\":\"x\"}}",
     "<" E "a>" TYPE "<" E "T> .\n<" E "a> <" E "p> \"x\" .\n", nullptr},
    {"{\"@id\":\"_:x\",\"" E "p\":{\"@id\":\"_:x\"},\"" E "q\":{\"@id\":\"_:y\"}}",
     "_:a <" E "p> _:a .\n_:a <" E "q> _:b .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\",\"@foo\":\"" E "ignored\"},\"@id\":\"" E "a\",\"@bar\":\"dropped\",\"p\":\"v\"}",
     "<" E "a> <" E "p> \"v\" .\n", nullptr},
};

static void expand_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    // The matcher itself: blank nodes map one to one, and other terms must be equal.
    EXPECT(isomorphic("_:x <p> _:y .\n_:y <p> \"v\" .\n", "_:b <p> _:a .\n_:a <p> \"v\" .\n"));
    EXPECT(!isomorphic("_:x <p> _:y .\n", "_:a <p> _:a .\n"));
    EXPECT(!isomorphic("_:x <p> _:x .\n", "_:a <p> _:b .\n"));
    EXPECT(!isomorphic("<a> <p> \"v\" .\n", "<a> <p> \"w\" .\n"));
    for (uint32_t i = 0; i < sizeof expand_cases / sizeof expand_cases[0]; i++)
        expect_quads(test, &expand_cases[i], nullptr, failed);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_jsonld_expand)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, expand_body, &test));
    io_test_stop(&test);
}

/* RDF */

static const struct ok_case rdf_cases[] = {
    /* numbers and booleans */
    {"{\"@id\":\"" E "a\",\"" E "i\":5,\"" E "d\":5.5,\"" E "n\":-0.25e2,\"" E "z\":0.001}",
     "<" E "a> <" E "i> \"5\"^^<" XSD "integer> .\n<" E "a> <" E "d> \"5.5E0\"^^<" XSD "double> .\n<" E "a> <" E
     "n> \"-25\"^^<" XSD "integer> .\n<" E "a> <" E "z> \"1.0E-3\"^^<" XSD "double> .\n",
     nullptr},
    {"{\"@id\":\"" E "a\",\"" E "p\":1.0,\"" E "q\":{\"@value\":2,\"@type\":\"" XSD "double\"},\"" E
     "r\":{\"@value\":2.5,\"@type\":\"" XSD "integer\"}}",
     "<" E "a> <" E "p> \"1\"^^<" XSD "integer> .\n<" E "a> <" E "q> \"2.0E0\"^^<" XSD "double> .\n<" E "a> <" E
     "r> \"2.5E0\"^^<" XSD "integer> .\n",
     nullptr},
    {"{\"@id\":\"" E "a\",\"" E "p\":1e21,\"" E "q\":12345678901234567890,\"" E "r\":-123456789012345678901234}",
     "<" E "a> <" E "p> \"1.0E21\"^^<" XSD "double> .\n<" E "a> <" E "q> \"12345678901234567168\"^^<" XSD
     "integer> .\n<" E "a> <" E "r> \"-1.2345678901234569E23\"^^<" XSD "double> .\n",
     nullptr},
    {"{\"@id\":\"" E "a\",\"" E "t\":true,\"" E "f\":[false]}",
     "<" E "a> <" E "t> \"true\"^^<" XSD "boolean> .\n<" E "a> <" E "f> \"false\"^^<" XSD "boolean> .\n", nullptr},
    /* @json */
    {"{\"@context\":{\"j\":{\"@id\":\"" E "j\",\"@type\":\"@json\"}},\"@id\":\"" E
     "a\",\"j\":{\"b\":[1,2.5,true,null,1.0,1e2,1e-7],\"a\":\"x\\\"y\\u0001\",\"\\u00e9\":{},\"\xf0\x9f\x98\x80\":0,\"\xef\xbd\xa1\":0}}",
     "<" E "a> <" E "j> \"{\\\"a\\\":\\\"x\\\\\\\"y\\\\u0001\\\",\\\"b\\\":[1,2.5,true,null,1,100,1e-7],\\\"\xc3\xa9\\\":{},"
     "\\\"\xf0\x9f\x98\x80\\\":0,\\\"\xef\xbd\xa1\\\":0}\"^^<" RDF "JSON> .\n",
     nullptr},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":[3,1E30,-0.5,\"s\"],\"@type\":\"@json\"}}",
     "<" E "a> <" E "p> \"[3,1e+30,-0.5,\\\"s\\\"]\"^^<" RDF "JSON> .\n", nullptr},
    {"{\"@context\":{\"j\":{\"@id\":\"" E "j\",\"@type\":\"@json\"}},\"@id\":\"" E "a\",\"j\":null}",
     "<" E "a> <" E "j> \"null\"^^<" RDF "JSON> .\n", nullptr},
    /* lists */
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@list\":[]}}", "<" E "a> <" E "p> " NIL " .\n", nullptr},
    {"{\"@context\":{\"l\":{\"@id\":\"" E "l\",\"@container\":\"@list\"}},\"@id\":\"" E "a\",\"l\":[[\"x\"],[]]}",
     "<" E "a> <" E "l> _:c1 .\n_:c1" FIRST "_:i1 .\n_:i1" FIRST "\"x\" .\n_:i1" REST NIL " .\n_:c1" REST
     "_:c2 .\n_:c2" FIRST NIL " .\n_:c2" REST NIL " .\n",
     nullptr},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@list\":[{\"@list\":[\"x\"]},null,\"y\"]}}",
     "<" E "a> <" E "p> _:c1 .\n_:c1" FIRST "_:i1 .\n_:i1" FIRST "\"x\" .\n_:i1" REST NIL " .\n_:c1" REST
     "_:c2 .\n_:c2" FIRST "\"y\" .\n_:c2" REST NIL " .\n",
     nullptr},
    {"{\"@id\":\"rel\",\"" E "p\":{\"@list\":[\"x\",{\"@id\":\"" E "b\",\"" E "q\":\"v\"}]}}",
     "<" E "b> <" E "q> \"v\" .\n", nullptr},
    /* graphs and blank nodes */
    {"{\"@id\":\"" E "G\",\"@graph\":[{\"@id\":\"" E "a\",\"" E "p\":\"v\"}],\"" E "q\":\"w\"}",
     "<" E "a> <" E "p> \"v\" <" E "G> .\n<" E "G> <" E "q> \"w\" .\n", nullptr},
    {"[{\"@graph\":{\"@id\":\"" E "a\",\"" E "p\":\"v\"}}]", "<" E "a> <" E "p> \"v\" _:g .\n", nullptr},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"" E "q\":\"v\"}}", "<" E "a> <" E "p> _:x .\n_:x <" E "q> \"v\" .\n", nullptr},
    {"[{\"@id\":\"" E "a\",\"" E "p\":\"1\"},{\"@id\":\"" E "b\",\"" E "p\":\"2\"}]",
     "<" E "a> <" E "p> \"1\" .\n<" E "b> <" E "p> \"2\" .\n", nullptr},
    {"{\"@context\":{\"@vocab\":\"" E "\"},\"@graph\":[{\"@id\":\"" E "a\",\"p\":\"v\"},{\"@id\":\"" E "b\"}]}",
     "<" E "a> <" E "p> \"v\" .\n", nullptr},
    {"[{\"@value\":\"x\"},\"str\",5,{\"@list\":[{\"@id\":\"" E "b\",\"" E "p\":\"v\"}]},{\"@id\":\"" E "a\"},{\"@set\":[{\"@id\":\"" E
     "c\",\"" E "p\":\"w\"}]}]",
     "<" E "c> <" E "p> \"w\" .\n", nullptr},
    /* literals */
    {"{\"@id\":\"" E "a\",\"" E "p\":\"q\\\"b\\\\s\\nn\\rr\\tt\\u00e9\"}",
     "<" E "a> <" E "p> \"q\\\"b\\\\s\\nn\\rr\tt\xc3\xa9\" .\n", nullptr},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":\"x\",\"@language\":\"en-US\"},\"" E
     "q\":{\"@value\":\"y\",\"@type\":\"" E "T\"},\"" E "r\":{\"@value\":\"z\",\"@language\":\"not a tag\"}}",
     "<" E "a> <" E "p> \"x\"@en-us .\n<" E "a> <" E "q> \"y\"^^<" E "T> .\n", nullptr},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":\"x\",\"@type\":\"" E "T\",\"@index\":\"i\"},\"" E
     "q\":{\"@value\":null},\"" E "r\":{\"@value\":\"y\",\"@language\":\"en\",\"@direction\":\"rtl\"}}",
     "<" E "a> <" E "p> \"x\"^^<" E "T> .\n<" E "a> <" E "r> \"y\"@en .\n", nullptr},
};

static void rdf_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    for (uint32_t i = 0; i < sizeof rdf_cases / sizeof rdf_cases[0]; i++) expect_quads(test, &rdf_cases[i], nullptr, failed);
    // A document's own labels are renamed to generated _:b<n> ones.
    struct result r;
    const char *doc = "{\"@id\":\"_:x\",\"" E "p\":{\"@id\":\"_:x\"}}";
    convert(test, doc, strlen(doc), nullptr, nullptr, &r);
    EXPECT(r.status == CN_OK && r.text != nullptr && strncmp(r.text, "_:b", 3) == 0 && strstr(r.text, "_:x") == nullptr);
    free(r.text);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_jsonld_rdf)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, rdf_body, &test));
    io_test_stop(&test);
}

/* Remote contexts */

static const struct doc remote_docs[] = {
    {"http://ctx/a", "{\"@context\":{\"p\":\"" E "p\"}}"},
    {"http://ctx/i", "{\"@context\":{\"p\":\"" E "p\",\"q\":\"" E "q\"}}"},
    {"http://ctx/c1", "{\"@context\":\"http://ctx/c2\"}"},
    {"http://ctx/c2", "{\"@context\":[{\"r\":\"" E "r\"},\"http://ctx/c1\"]}"},
    {"http://ctx/nest", "{\"@context\":[\"a\",{\"s\":\"" E "s\"}]}"},
    {"http://ctx/bad", "{\"context\":{}}"},
    {"http://ctx/notjson", "{\"@context\":"},
};

static const struct ok_case remote_cases[] = {
    {"{\"@context\":\"http://ctx/a\",\"@id\":\"" E "a\",\"p\":\"v\"}", "<" E "a> <" E "p> \"v\" .\n", nullptr},
    {"{\"@context\":\"a\",\"@id\":\"" E "a\",\"p\":\"v\"}", "<" E "a> <" E "p> \"v\" .\n", "http://ctx/doc"},
    {"[{\"@context\":\"http://ctx/a\",\"@id\":\"" E "a\",\"p\":\"1\"},{\"@context\":[\"http://ctx/a\"],\"@id\":\"" E
     "b\",\"p\":\"2\"}]",
     "<" E "a> <" E "p> \"1\" .\n<" E "b> <" E "p> \"2\" .\n", nullptr},
    {"{\"@context\":\"http://ctx/nest\",\"@id\":\"" E "a\",\"p\":\"1\",\"s\":\"2\"}",
     "<" E "a> <" E "p> \"1\" .\n<" E "a> <" E "s> \"2\" .\n", nullptr},
    {"{\"@context\":{\"@import\":\"http://ctx/i\",\"q\":\"" E "q2\"},\"@id\":\"" E "a\",\"p\":\"1\",\"q\":\"2\"}",
     "<" E "a> <" E "p> \"1\" .\n<" E "a> <" E "q2> \"2\" .\n", nullptr},
    /* A relative @vocab resolves against @base; aliases of @id and @type act as the keywords. */
    {"{\"@context\":{\"@base\":\"http://e/doc\",\"@vocab\":\"#\",\"id\":\"@id\",\"type\":\"@type\"},\"id\":\"x\","
     "\"type\":\"T\",\"name\":\"Ann\"}",
     "<http://e/x> <" RDF "type> <http://e/doc#T> .\n<http://e/x> <http://e/doc#name> \"Ann\" .\n", nullptr},
};

static void contexts_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct docs docs = {.list = remote_docs, .n = sizeof remote_docs / sizeof remote_docs[0]};
    for (uint32_t i = 0; i < sizeof remote_cases / sizeof remote_cases[0]; i++)
        expect_quads(test, &remote_cases[i], &docs, failed);
    EXPECT(docs.found == docs.closed);
    // The same context twice in one document is loaded once.
    docs.found = 0;
    expect_quads(test, &remote_cases[2], &docs, failed);
    EXPECT(docs.found == 1);
    static const struct err_case errors[] = {
        {"{\"@context\":\"http://ctx/missing\"}", "loading remote context failed", "\"http://ctx/missing\""},
        {"{\"@context\":\"http://ctx/bad\"}", "a remote context without an @context object (invalid remote context)",
         "\"http://ctx/bad\""},
        {"{\"@context\":\"http://ctx/notjson\"}", "a remote context without an @context object (invalid remote context)",
         "\"http://ctx/notjson\""},
        {"{\"@context\":{\"@import\":5}}", "an @import value that is not a string (invalid @import value)", "5"},
    };
    for (uint32_t i = 0; i < sizeof errors / sizeof errors[0]; i++) expect_error(test, &errors[i], &docs, failed);
    // No host map: every remote context fails.
    expect_error(test, &errors[0], nullptr, failed);
    struct err_case none = {"{\"@context\":\"http://ctx/a\"}", "loading remote context failed", "\"http://ctx/a\""};
    expect_error(test, &none, nullptr, failed);
    // A cycle: c1 loads c2, which loads c1 again; the offset is in the context documents, as loaded in order.
    struct result r;
    const char *cyc = "{\"@context\":\"http://ctx/c1\",\"@id\":\"" E "a\"}";
    convert(test, cyc, strlen(cyc), &docs, nullptr, &r);
    const uint64_t want = strlen(remote_docs[2].text) + (uint64_t)(strstr(remote_docs[3].text, "\"http://ctx/c1\"") - remote_docs[3].text);
    EXPECT(r.status == CN_ERR_IMPORT_CORRUPT);
    EXPECT(r.err.reason != nullptr && strcmp(r.err.reason, "a remote context that includes itself (recursive context inclusion)") == 0);
    EXPECT(r.err.offset == want);
    free(r.text);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_jsonld_contexts)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, contexts_body, &test));
    io_test_stop(&test);
}

/* Errors */

static const struct err_case error_cases[] = {
    {"{\"@id\":5}", "an @id value that is not a string (invalid @id value)", "5"},
    {"{\"@id\":\"" E "a\",\"@type\":5}", "an @type value that is not a string or an array of strings (invalid type value)",
     "5}"},
    {"{\"@id\":\"" E "a\",\"@type\":[\"" E "T\",{}]}",
     "an @type value that is not a string or an array of strings (invalid type value)", "{}"},
    {"{\"@context\":{\"id\":\"@id\"},\"@id\":\"" E "a\",\"id\":\"" E "b\"}",
     "two keys of one object that expand to the same keyword (colliding keywords)", "\"" E "b\""},
    {"{\"@context\":{\"t\":{\"@id\":5}}}", "a term that does not map to an IRI, a blank node or a keyword (invalid IRI mapping)",
     "5"},
    {"{\"@context\":{\"t\":{\"@id\":\"relative\"}}}",
     "a term that does not map to an IRI, a blank node or a keyword (invalid IRI mapping)", "\"relative\""},
    {"{\"@context\":{\"a\":\"b:x\",\"b\":\"a:y\"}}", "terms whose IRIs depend on each other (cyclic IRI mapping)", "\"b:x\""},
    {"{\"@context\":{\"t\":5}}", "a term definition that is not valid (invalid term definition)", "5"},
    {"{\"@context\":{\"t\":{\"@id\":\"" E "t\",\"@foo\":1}}}", "a term definition that is not valid (invalid term definition)",
     "\"@foo\""},
    {"{\"@context\":[{\"@protected\":true,\"p\":\"" E "p\"},{\"p\":\"" E "q\"}]}",
     "a protected term defined again differently (protected term redefinition)", "\"" E "q\""},
    {"{\"@id\":\"" E "a\",\"@reverse\":5}", "an @reverse value that is not an object (invalid @reverse value)", "5"},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@list\":[],\"" E "q\":1}}",
     "an @list or @set object with other keys (invalid set or list object)", "{\"@list\""},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":\"x\",\"@language\":5}}",
     "an @language value that is not a string (invalid language-tagged string)", "5}"},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":5,\"@language\":\"en\"}}",
     "a language-tagged value that is not a string (invalid language-tagged value)", "5,"},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":\"x\",\"" E "q\":1}}",
     "a value object with keys it cannot hold (invalid value object)", "{\"@value\""},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":\"x\",\"@type\":\"" E "T\",\"@language\":\"en\"}}",
     "a value object with keys it cannot hold (invalid value object)", "{\"@value\""},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":[1]}}",
     "an @value that is an object or an array (invalid value object value)", "[1]"},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":\"x\",\"@type\":\"_:b\"}}", "a value whose @type is not an IRI (invalid typed value)",
     "\"_:b\""},
    {"{\"@context\":{\"@id\":\"" E "x\"}}", "a keyword defined as a term (keyword redefinition)", "\"" E "x\""},
    {"{\"@context\":{\"t\":{\"@id\":\"" E "t\",\"@container\":\"@foo\"}}}",
     "an @container value that is not a valid container (invalid container mapping)", "\"@foo\""},
    {"{\"@context\":{\"t\":{\"@id\":\"" E "t\",\"@container\":[\"@list\",\"@set\"]}}}",
     "an @container value that is not a valid container (invalid container mapping)", "[\"@list\""},
    {"{\"@context\":{\"n\":\"@nest\"},\"@id\":\"" E "a\",\"n\":5}",
     "an @nest value that is not an object or that holds @value (invalid @nest value)", "5}"},
    {"{\"@context\":{\"n\":\"@nest\"},\"@id\":\"" E "a\",\"n\":{\"@value\":\"x\"}}",
     "an @nest value that is not an object or that holds @value (invalid @nest value)", "\"x\""},
    {"{\"@id\":\"" E "a\",\"@included\":5}", "an @included value that is not a node object (invalid @included value)", "5}"},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@included\":[{\"@value\":\"x\"}]}}",
     "an @included value that is not a node object (invalid @included value)", "\"x\""},
    {"{\"@context\":{\"t\":{\"@id\":\"" E "t\",\"@type\":\"relative\"}}}",
     "an @type mapping that is not an IRI, @id, @vocab, @json or @none (invalid type mapping)", "\"relative\""},
    {"{\"@context\":{\"r\":{\"@reverse\":\"" E "r\"}},\"@id\":\"" E "a\",\"r\":\"lit\"}",
     "a value of a reverse property that is not a node object (invalid reverse property value)", "\"lit\""},
    {"{\"@id\":\"" E "a\",\"@reverse\":{\"@id\":\"" E "b\"}}", "a keyword inside an @reverse object (invalid reverse property map)",
     "\"@id\":\"" E "b\""},
    {"{\"@context\":{\"r\":{\"@reverse\":\"" E "r\",\"@id\":\"" E "x\"}}}",
     "a reverse term with @id, @nest or a container other than @set or @index (invalid reverse property)", "{\"@reverse\""},
    {"{\"@context\":{\"c\":\"@context\"}}", "a term that aliases @context (invalid keyword alias)", "\"@context\"}"},
    {"{\"@context\":5}", "a context that is not an object, a string, an array or null (invalid local context)", "5"},
    {"{\"@context\":[{\"@protected\":true,\"p\":\"" E "p\"},null]}",
     "a null context over protected terms (invalid context nullification)", "null"},
    {"{\"@context\":{\"@vocab\":5}}", "an @vocab value that is not an IRI or a blank node (invalid vocab mapping)", "5"},
    {"{\"@context\":{\"@base\":5}}", "an @base value that is not an IRI (invalid base IRI)", "5"},
    {"{\"@context\":{\"@base\":\"rel\"}}", "an @base value that is not an IRI (invalid base IRI)", "\"rel\""},
    {"{\"@context\":{\"@language\":5}}", "an @language default that is not a string (invalid default language)", "5"},
    {"{\"@id\":\"" E "a\",\"" E "p\":{\"@value\":\"x\",\"@direction\":\"up\"}}",
     "an @direction value other than ltr or rtl (invalid base direction)", "\"up\""},
    {"{\"@id\":\"" E "a\",\"@index\":5}", "an @index value that is not a string (invalid @index value)", "5"},
    {"{\"@context\":{\"@version\":1.0}}", "an @version value other than 1.1 (invalid @version value)", "1.0"},
    {"{\"@context\":{\"@propagate\":\"yes\"}}", "an @propagate value that is not a boolean (invalid @propagate value)",
     "\"yes\""},
    {"{\"@context\":{\"@protected\":1}}", "an @protected value that is not a boolean (invalid @protected value)", "1"},
    {"{\"@context\":{\"t\":{\"@id\":\"" E "t\",\"@prefix\":1}}}", "an @prefix value that is not a boolean (invalid @prefix value)",
     "1}"},
    {"{\"@context\":{\"t\":{\"@id\":\"" E "t\",\"@language\":5}}}",
     "an @language mapping that is not a string or null (invalid language mapping)", "5"},
    {"{\"@context\":{\"lm\":{\"@id\":\"" E "lm\",\"@container\":\"@language\"}},\"@id\":\"" E "a\",\"lm\":{\"en\":5}}",
     "a language map value that is not a string (invalid language map value)", "5}"},
    {"{\"@context\":{\"t\":{\"@id\":\"" E "t\",\"@context\":5}}}", "a scoped @context that is not a context (invalid scoped context)",
     "5"},
    {"{\"@context\":{\"t\":{\"@id\":\"" E "t\",\"@index\":\"p\"}}}", "a term definition that is not valid (invalid term definition)",
     "\"p\""},
    {"{\"@id\":\"" E "a\"} x", "text after the JSON value", " x"},
};

static void errors_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    for (uint32_t i = 0; i < sizeof error_cases / sizeof error_cases[0]; i++)
        expect_error(test, &error_cases[i], nullptr, failed);
    // Text that is not JSON keeps the JSON check's offset and reason.
    static const char *const bad[] = {"{\"a\":}", "[1,2", "", "{\"a\":1,\"a\":2}"};
    for (uint32_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        struct result r;
        convert(test, bad[i], strlen(bad[i]), nullptr, nullptr, &r);
        struct io_nt_line line = {.mem = (const uint8_t *)bad[i], .len = strlen(bad[i])};
        struct io_json_work w = {0};
        uint64_t end = 0, pos = 0;
        uint8_t kind = 0;
        const char *reason = nullptr;
        EXPECT(io_json_work_open(&w, &test->base.ctx) == CN_OK);
        EXPECT(io_json_check(&line, &w, 0, &end, &kind, &pos, &reason) == CN_ERR_IMPORT_CORRUPT);
        io_json_work_close(&w);
        EXPECT(r.status == CN_ERR_IMPORT_CORRUPT && r.err.offset == pos && r.err.reason == reason);
        free(r.text);
    }
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_jsonld_errors)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, errors_body, &test));
    io_test_stop(&test);
}

/* Long documents */

static void long_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    enum : uint32_t { DEEP = 100000, LONG = 3u << 20, NODES = 200000 };
    static const char head[] = "{\"@id\":\"" E "s\",\"" E "p\":";
    struct result r;
    // An array nested 100,000 deep inside a value.
    char *doc = malloc(sizeof head + 2 * DEEP + 8);
    EXPECT(doc != nullptr);
    if (doc != nullptr) {
        size_t n = strlen(head);
        memcpy(doc, head, n);
        memset(doc + n, '[', DEEP);
        n += DEEP;
        memcpy(doc + n, "\"x\"", 3);
        n += 3;
        memset(doc + n, ']', DEEP);
        n += DEEP;
        doc[n++] = '}';
        convert(test, doc, n, nullptr, nullptr, &r);
        EXPECT(r.status == CN_OK && r.text != nullptr && strcmp(r.text, "<" E "s> <" E "p> \"x\" .\n") == 0);
        EXPECT(r.peak <= 10);
        printf("  deep: %u slabs at most\n", r.peak);
        free(r.text);
        free(doc);
    }
    // A string value of 3 MB.
    doc = malloc(sizeof head + LONG + 8);
    EXPECT(doc != nullptr);
    if (doc != nullptr) {
        size_t n = strlen(head);
        memcpy(doc, head, n);
        doc[n++] = '"';
        for (uint32_t i = 0; i < LONG; i++) doc[n++] = (char)('a' + i % 26);
        doc[n++] = '"';
        doc[n++] = '}';
        convert(test, doc, n, nullptr, nullptr, &r);
        const size_t want = strlen("<" E "s> <" E "p> \"") + LONG + strlen("\" .\n");
        bool same = r.status == CN_OK && r.text != nullptr && r.len == want;
        for (uint32_t i = 0; same && i < LONG; i++) same = r.text[strlen("<" E "s> <" E "p> \"") + i] == (char)('a' + i % 26);
        EXPECT(same);
        EXPECT(r.peak <= 10);
        printf("  long string: %u slabs at most\n", r.peak);
        free(r.text);
        free(doc);
    }
    // 200,000 nodes in a top-level array.
    doc = malloc((size_t)NODES * 64 + 8);
    char *want = malloc((size_t)NODES * 128 + 8);
    EXPECT(doc != nullptr && want != nullptr);
    if (doc != nullptr && want != nullptr) {
        size_t n = 0, w = 0;
        doc[n++] = '[';
        for (uint32_t i = 0; i < NODES; i++) {
            n += (size_t)sprintf(doc + n, "%s{\"@id\":\"" E "n%u\",\"" E "p\":%u}", i > 0 ? "," : "", i, i);
            w += (size_t)sprintf(want + w, "<" E "n%u> <" E "p> \"%u\"^^<" XSD "integer> .\n", i, i);
        }
        doc[n++] = ']';
        convert(test, doc, n, nullptr, nullptr, &r);
        EXPECT(r.status == CN_OK && r.text != nullptr && r.len == w && memcmp(r.text, want, w) == 0);
        EXPECT(r.peak <= 10);
        printf("  200,000 nodes: %u slabs at most\n", r.peak);
        free(r.text);
    }
    free(doc);
    free(want);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_jsonld_long)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 1ull << 30) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, long_body, &test));
    io_test_stop(&test);
}
