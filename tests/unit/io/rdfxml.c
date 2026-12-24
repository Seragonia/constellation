/* io_conv_rdfxml: the W3C RDF 1.1 XML suite, read to the expected N-Triples graph (blank nodes by isomorphism) with its
 * negative cases refused. A generated document of a 5 MB literal, a 2 MB relative IRI, 100,000 nested node elements and
 * 1,000,000 property elements, whose output is compared byte by byte with the N-Quads it must produce. Documents
 * refused with their reason and offset. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "io_conv.h"
#include "io_test.h"

#define EXPECT(cond)                                                                                                   \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("  %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                        \
            *failed = 1;                                                                                               \
        }                                                                                                              \
    } while (0)

#define RDF_NS          "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
#define W3C_RDFXML_BASE "https://w3c.github.io/rdf-tests/rdf/rdf11/rdf-xml/"
#define CHUNK           65536u
#define RX_FILE         (1u << 20)
#define RX_OUT          (4u << 20)
#define RX_ARENA        (2u << 20)
#define RX_TRIPLES      16384u
#define RX_SCRATCH      (64u << 10)
#define RX_STEPS        5000000u

#define LONG_LEN    (5ull << 20)
#define REL_LEN     (2ull << 20)
#define NEST_LEVELS 100000ull
#define FLAT_COUNT  1000000ull
#define GEN_BASE    "http://example.org/base/"

struct mem_src {
    const uint8_t *p;
    uint64_t left;
    uint32_t piece;
};

static cn_status mem_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    struct mem_src *m = ctx;
    uint64_t n = m->left < m->piece ? m->left : m->piece;
    if (n > cap) n = cap;
    memcpy(dst, m->p, n);
    m->p += n;
    m->left -= n;
    *got = (uint32_t)n;
    return CN_OK;
}

static cn_status convert(struct io_test *test, const uint8_t *doc, uint64_t len, const char *base,
                         struct tmp_stream *out, struct io_conv_error *err)
{
    struct mem_src src = {doc, len, 4096};
    struct io_conv_in in = {mem_read, &src};
    struct io_options options = {0};
    if (base != nullptr) options.base_iri = base_src_slice(&(cn_slice){(const uint8_t *)base, strlen(base)});
    CN_TRY(tmp_stream_create(&test->base.ctx, TMP_REWINDABLE, out));
    return io_conv_rdfxml(&test->base.ctx, &options, &in, out, err);
}

/* ---- the generated document and the N-Quads it must produce, both made in pieces ---- */

#define HEAD_DOC       "<?xml version=\"1.0\"?><rdf:RDF xmlns:rdf=\"" RDF_NS "\" xmlns:ex=\"http://example.org/\">\n"
#define LONG_DOC_OPEN  "<rdf:Description rdf:about=\"http://example.org/long\"><ex:text>"
#define LONG_EXP_OPEN  "<http://example.org/long> <http://example.org/text> \""
#define LONG_DOC_CLOSE "</ex:text></rdf:Description>\n"
#define LONG_EXP_CLOSE "\" .\n"
#define REL_DOC_OPEN   "<rdf:Description rdf:about=\""
#define REL_EXP_OPEN   "<http://example.org/base/"
#define REL_DOC_CLOSE  "\"><ex:p>1</ex:p></rdf:Description>\n"
#define REL_EXP_CLOSE  "> <http://example.org/p> \"1\" .\n"
#define NEST_DOC       "<rdf:Description rdf:about=\"http://example.org/n%llu\"><ex:child>"
#define NEST_EXP       "<http://example.org/n%llu> <http://example.org/child> <http://example.org/n%llu> .\n"
#define LEAF_DOC       "<rdf:Description rdf:about=\"http://example.org/n%llu\"/>"
#define UNNEST_DOC     "</ex:child></rdf:Description>"
#define FLAT_DOC       "<rdf:Description rdf:about=\"http://example.org/t%llu\"><ex:p>%llu</ex:p></rdf:Description>\n"
#define FLAT_EXP       "<http://example.org/t%llu> <http://example.org/p> \"%llu\" .\n"
#define FOOT_DOC       "</rdf:RDF>\n"

enum gen_phase : uint8_t {
    G_HEAD,
    G_LONG_OPEN,
    G_LONG_RUN,
    G_LONG_CLOSE,
    G_REL_OPEN,
    G_REL_RUN,
    G_REL_CLOSE,
    G_NEST_OPEN,
    G_NEST_LEAF,
    G_NEST_CLOSE,
    G_FLAT,
    G_FOOT,
    G_DONE,
};

struct gen {
    bool doc;
    uint8_t phase;
    uint64_t i;
    char pend[256];
    uint32_t plen, ppos;
    uint8_t run_c;
    uint64_t run_left;
};

static void gen_init(struct gen *g, bool doc)
{
    memset(g, 0, sizeof *g);
    g->doc = doc;
}

static void set_text(struct gen *g, const char *s)
{
    g->plen = (uint32_t)strlen(s);
    memcpy(g->pend, s, g->plen);
    g->ppos = 0;
    g->run_left = 0;
}

static void set_num(struct gen *g, const char *fmt, uint64_t a, uint64_t b)
{
    int n = snprintf(g->pend, sizeof g->pend, fmt, (unsigned long long)a, (unsigned long long)b);
    g->plen = (uint32_t)n;
    g->ppos = 0;
    g->run_left = 0;
}

static void set_run(struct gen *g, uint8_t c, uint64_t n)
{
    g->plen = 0;
    g->ppos = 0;
    g->run_c = c;
    g->run_left = n;
}

static bool gen_next(struct gen *g)
{
    for (;;) {
        switch (g->phase) {
        case G_HEAD:
            g->phase = G_LONG_OPEN;
            set_text(g, g->doc ? HEAD_DOC : "");
            return true;
        case G_LONG_OPEN:
            g->phase = G_LONG_RUN;
            set_text(g, g->doc ? LONG_DOC_OPEN : LONG_EXP_OPEN);
            return true;
        case G_LONG_RUN:
            g->phase = G_LONG_CLOSE;
            set_run(g, 'x', LONG_LEN);
            return true;
        case G_LONG_CLOSE:
            g->phase = G_REL_OPEN;
            set_text(g, g->doc ? LONG_DOC_CLOSE : LONG_EXP_CLOSE);
            return true;
        case G_REL_OPEN:
            g->phase = G_REL_RUN;
            set_text(g, g->doc ? REL_DOC_OPEN : REL_EXP_OPEN);
            return true;
        case G_REL_RUN:
            g->phase = G_REL_CLOSE;
            set_run(g, 'a', REL_LEN);
            return true;
        case G_REL_CLOSE:
            g->phase = G_NEST_OPEN;
            g->i = 0;
            set_text(g, g->doc ? REL_DOC_CLOSE : REL_EXP_CLOSE);
            return true;
        case G_NEST_OPEN:
            if (g->i < NEST_LEVELS) {
                set_num(g, g->doc ? NEST_DOC : NEST_EXP, g->i, g->i + 1);
                g->i++;
                return true;
            }
            g->phase = G_NEST_LEAF;
            break;
        case G_NEST_LEAF:
            g->phase = G_NEST_CLOSE;
            g->i = 0;
            if (g->doc) {
                set_num(g, LEAF_DOC, NEST_LEVELS, 0);
            } else {
                set_text(g, "");
            }
            return true;
        case G_NEST_CLOSE:
            if (g->i < NEST_LEVELS) {
                g->i++;
                set_text(g, g->doc ? UNNEST_DOC : "");
                return true;
            }
            g->phase = G_FLAT;
            g->i = 0;
            break;
        case G_FLAT:
            if (g->i < FLAT_COUNT) {
                set_num(g, g->doc ? FLAT_DOC : FLAT_EXP, g->i, g->i);
                g->i++;
                return true;
            }
            g->phase = G_FOOT;
            break;
        case G_FOOT:
            g->phase = G_DONE;
            set_text(g, g->doc ? FOOT_DOC : "");
            return true;
        default: return false;
        }
    }
}

static uint32_t gen_fill(struct gen *g, uint8_t *dst, uint32_t cap)
{
    uint32_t n = 0;
    while (n < cap) {
        if (g->ppos < g->plen) {
            uint32_t k = g->plen - g->ppos;
            if (k > cap - n) k = cap - n;
            memcpy(dst + n, g->pend + g->ppos, k);
            g->ppos += k;
            n += k;
            continue;
        }
        if (g->run_left > 0) {
            uint64_t k = g->run_left < cap - n ? g->run_left : cap - n;
            memset(dst + n, g->run_c, k);
            g->run_left -= k;
            n += (uint32_t)k;
            continue;
        }
        if (!gen_next(g)) break;
    }
    return n;
}

/* A converter input that generates the document and samples the converter's working slabs at each read. */
struct feed {
    struct gen gen;
    const struct tmp_test *test;
    uint32_t base_slabs, peak_slabs;
};

static cn_status feed_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    struct feed *f = ctx;
    uint32_t slabs = tmp_test_slabs(f->test) - f->base_slabs;
    if (slabs > f->peak_slabs) f->peak_slabs = slabs;
    *got = gen_fill(&f->gen, dst, cap);
    return CN_OK;
}

/* Compares the sealed output chunk by chunk with the expected bytes: the same length and the same bytes. */
static cn_status compare_out(struct tmp_stream *out, struct gen *want, int *failed)
{
    static uint8_t got[CHUNK], exp[CHUNK];
    CN_TRY(tmp_stream_seal(out));
    struct tmp_reader reader = {0};
    CN_TRY(tmp_reader_open(out, &reader));
    cn_status status = CN_OK;
    uint64_t pos = 0;
    for (;;) {
        uint32_t n = 0;
        status = tmp_stream_read(&reader, got, sizeof got, &n);
        if (status == CN_EOF) {
            status = CN_OK;
            break;
        }
        if (status != CN_OK) break;
        if (gen_fill(want, exp, n) != n || memcmp(got, exp, n) != 0) {
            printf("  output differs at byte %llu\n", (unsigned long long)pos);
            *failed = 1;
            break;
        }
        pos += n;
    }
    if (status == CN_OK && gen_fill(want, exp, 1) != 0) {
        printf("  output ends before the expected bytes\n");
        *failed = 1;
    }
    tmp_reader_close(&reader);
    return status;
}

static void long_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct feed feed;
    memset(&feed, 0, sizeof feed);
    gen_init(&feed.gen, true);
    feed.test = &test->base;
    feed.base_slabs = tmp_test_slabs(&test->base);
    struct io_conv_in in = {feed_read, &feed};
    struct io_options options = {0};
    options.base_iri = base_src_slice(&(cn_slice){(const uint8_t *)GEN_BASE, sizeof GEN_BASE - 1});
    struct io_conv_error err = {0};
    struct tmp_stream out = {0};
    cn_status s = tmp_stream_create(&test->base.ctx, TMP_REWINDABLE, &out);
    EXPECT(s == CN_OK);
    if (s == CN_OK) {
        s = io_conv_rdfxml(&test->base.ctx, &options, &in, &out, &err);
        if (s != CN_OK) printf("  status %d at %llu: %s\n", (int)s, (unsigned long long)err.offset, err.reason);
        EXPECT(s == CN_OK);
    }
    if (s == CN_OK) {
        static struct gen want;
        gen_init(&want, false);
        s = compare_out(&out, &want, failed);
        EXPECT(s == CN_OK);
    }
    printf("  peak working slabs %u\n", feed.peak_slabs);
    EXPECT(feed.peak_slabs <= 10);
    tmp_stream_drop(&out);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_rdfxml_long)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 256ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, long_body, &test));
    io_test_stop(&test);
}

/* ---- refused documents ---- */

#define ERR_BASE  "http://example.org/doc"
#define DOC_OPEN  "<rdf:RDF xmlns:rdf=\"" RDF_NS "\" xmlns:ex=\"http://example.org/\">"
#define DOC_CLOSE "</rdf:RDF>"

struct bad_doc {
    const char *doc;
    const char *base;
    const char *reason;
    uint64_t offset;
};

static const struct bad_doc g_bad[] = {
    {DOC_OPEN "<rdf:Description rdf:about=\"http://example.org/a\"></rdf:RDF>", ERR_BASE, "a mismatched end tag", 146},
    {DOC_OPEN "<rdf:Description rdf:about=\"a\"/>" DOC_CLOSE, nullptr, "a relative IRI and no base IRI", 96},
    {DOC_OPEN "<rdf:Description rdf:ID=\"1a\"/>" DOC_CLOSE, ERR_BASE, "rdf:ID that is not an XML name", 96},
    {DOC_OPEN "<rdf:Description rdf:ID=\"x\"/><rdf:Description rdf:ID=\"x\"/>" DOC_CLOSE, ERR_BASE,
     "the same rdf:ID twice under one base IRI", 125},
    {DOC_OPEN "<rdf:li rdf:about=\"http://example.org/a\"/>" DOC_CLOSE, ERR_BASE,
     "a name rdf:RDF does not allow as a node element", 96},
    {DOC_OPEN "<rdf:RDF/>" DOC_CLOSE, ERR_BASE, "rdf:RDF inside rdf:RDF", 96},
    {DOC_OPEN "text<rdf:Description/>" DOC_CLOSE, ERR_BASE, "text where only elements may be", 96},
    {DOC_OPEN "<rdf:Description foo=\"bar\"/>" DOC_CLOSE, ERR_BASE, "an attribute with no namespace", 96},
    {DOC_OPEN "<rdf:Description rdf:about=\"http://example.org/a\"><rdf:Description>x</rdf:Description>"
              "</rdf:Description>" DOC_CLOSE,
     ERR_BASE, "a name rdf:RDF does not allow as a property element", 146},
    {DOC_OPEN "<rdf:Description rdf:about=\"http://example.org/a\"><ex:p rdf:about=\"http://example.org/b\">x</ex:p>"
              "</rdf:Description>" DOC_CLOSE,
     ERR_BASE, "rdf:about on a property element", 146},
    {DOC_OPEN "<rdf:Description rdf:parseType=\"Literal\"/>" DOC_CLOSE, ERR_BASE,
     "an rdf: property attribute on a node element", 96},
    {DOC_OPEN "<rdf:Description rdf:resource=\"http://example.org/r\"/>" DOC_CLOSE, ERR_BASE,
     "an rdf: property attribute on a node element", 96},
    {DOC_OPEN "<rdf:Description rdf:bagID=\"b\"/>" DOC_CLOSE, ERR_BASE,
     "an rdf: name that is not allowed as an attribute", 96},
    {DOC_OPEN "<rdf:Description rdf:aboutEach=\"http://example.org/e\"/>" DOC_CLOSE, ERR_BASE,
     "an rdf: name that is not allowed as an attribute", 96},
    {DOC_OPEN "<rdf:Description rdf:nodeID=\"1 x\"/>" DOC_CLOSE, ERR_BASE, "rdf:nodeID that is not an XML name", 96},
    {DOC_OPEN "<rdf:Description rdf:about=\"http://example.org/a\"><ex:p rdf:resource=\"http://example.org/r\">x</ex:p>"
              "</rdf:Description>" DOC_CLOSE,
     ERR_BASE, "text in a property element with no literal value", 188},
    {DOC_OPEN "<rdf:Description rdf:about=\"http://example.org/a\">" DOC_CLOSE, ERR_BASE, "a mismatched end tag", 146},
    {DOC_OPEN "<rdf:Description rdf:about=\"http://example.org/a\"><zz:p>x</zz:p></rdf:Description>" DOC_CLOSE,
     ERR_BASE, "an unbound prefix", 146},
    {DOC_OPEN
     "<rdf:Description rdf:about=\"http://example.org/a\"><ex:p rdf:ID=\"2b\">x</ex:p></rdf:Description>" DOC_CLOSE,
     ERR_BASE, "rdf:ID that is not an XML name", 146},
    {DOC_OPEN "<rdf:Description rdf:about=\"http://example.org/a\" rdf:nodeID=\"b\"/>" DOC_CLOSE, ERR_BASE,
     "rdf:ID, rdf:about and rdf:nodeID given together", 96},
};

static void errors_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    for (uint32_t k = 0; k < sizeof g_bad / sizeof g_bad[0]; k++) {
        const struct bad_doc *b = &g_bad[k];
        const uint64_t len = strlen(b->doc);
        struct tmp_stream out = {0};
        struct io_conv_error err = {0};
        cn_status s = convert(test, (const uint8_t *)b->doc, len, b->base, &out, &err);
        printf("  %2u: %s at %llu\n", k, err.reason != nullptr ? err.reason : "(no reason)",
               (unsigned long long)err.offset);
        EXPECT(s == CN_ERR_IMPORT_CORRUPT);
        EXPECT(err.reason != nullptr);
        EXPECT(err.offset <= len);
        if (b->reason != nullptr) EXPECT(err.reason != nullptr && strcmp(err.reason, b->reason) == 0);
        if (b->offset != UINT64_MAX) EXPECT(err.offset == b->offset);
        tmp_stream_drop(&out);
    }
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_rdfxml_errors)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, errors_body, &test));
    io_test_stop(&test);
}

/* rdf:type names a class as an attribute of a property element too. */
static void type_attribute_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static const char doc[] = DOC_OPEN "<rdf:Description rdf:about=\"http://example.org/a\">"
                                       "<ex:p rdf:type=\"C\" ex:q=\"v\"/><ex:p rdf:resource=\"r\" rdf:type=\"D\"/>"
                                       "</rdf:Description>" DOC_CLOSE;
    static const char want[] = "<http://example.org/a> <http://example.org/p> _:x0 .\n"
                               "_:x0 <" RDF_NS "type> <http://example.org/C> .\n"
                               "_:x0 <http://example.org/q> \"v\" .\n"
                               "<http://example.org/a> <http://example.org/p> <http://example.org/r> .\n"
                               "<http://example.org/r> <" RDF_NS "type> <http://example.org/D> .\n";
    struct tmp_stream out = {0};
    struct io_conv_error err = {0};
    uint8_t got[sizeof want] = {0};
    CN_CHECK(convert(test, (const uint8_t *)doc, sizeof doc - 1, ERR_BASE, &out, &err) == CN_OK);
    CN_CHECK(out.length == sizeof want - 1 && tmp_stream_seal(&out) == CN_OK);
    CN_CHECK(tmp_stream_read_exact(&out, 0, got, sizeof want - 1) == CN_OK && memcmp(got, want, sizeof want) == 0);
    tmp_stream_drop(&out);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_rdfxml_type_attribute)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, type_attribute_body, &test));
    io_test_stop(&test);
}

/* ---- the W3C suite: N-Triples read into arrays and compared by blank node isomorphism ---- */

struct gterm {
    uint32_t off, len;
};

struct gtri {
    struct gterm t[3];
};

static uint8_t g_in[RX_FILE];
static uint8_t g_out[RX_OUT];
static uint8_t g_exp_text[RX_FILE];
static char g_arena[RX_ARENA];
static uint32_t g_arena_len;
static char g_scratch[RX_SCRATCH];
static struct gtri g_a[RX_TRIPLES], g_b[RX_TRIPLES];
static uint32_t g_na, g_nb;

static bool arena_put(const char *bytes, uint32_t n, struct gterm *out)
{
    if (n > RX_ARENA - g_arena_len) return false;
    memcpy(g_arena + g_arena_len, bytes, n);
    out->off = g_arena_len;
    out->len = n;
    g_arena_len += n;
    return true;
}

static uint32_t utf8_put(uint32_t cp, char *dst)
{
    if (cp < 0x80) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    dst[0] = (char)(0xF0 | (cp >> 18));
    dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    dst[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int hex_val(uint8_t b)
{
    if (b >= '0' && b <= '9') return b - '0';
    if (b >= 'a' && b <= 'f') return b - 'a' + 10;
    if (b >= 'A' && b <= 'F') return b - 'A' + 10;
    return -1;
}

/* The code point of the escape whose 'u' or 'U' is at *p; *p moves past its digits. */
static bool unicode_at(const uint8_t *t, uint64_t n, uint64_t *p, uint32_t *cp)
{
    const uint32_t digits = t[*p] == 'u' ? 4 : 8;
    if (*p + digits >= n) return false;
    uint32_t v = 0;
    for (uint32_t i = 0; i < digits; i++) {
        const int h = hex_val(t[*p + 1 + i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    *p += digits + 1;
    *cp = v;
    return true;
}

static bool nt_chars(const uint8_t *t, uint64_t n, uint64_t *p, uint8_t until, uint32_t *len)
{
    while (*p < n && t[*p] != until) {
        if (*len + 8 >= RX_SCRATCH) return false;
        if (t[*p] != '\\') {
            g_scratch[(*len)++] = (char)t[(*p)++];
            continue;
        }
        if (*p + 1 >= n) return false;
        const uint8_t e = t[*p + 1];
        *p += 2;
        const char *simple = e == 't'    ? "\t"
                             : e == 'b'  ? "\b"
                             : e == 'n'  ? "\n"
                             : e == 'r'  ? "\r"
                             : e == 'f'  ? "\f"
                             : e == '"'  ? "\""
                             : e == '\'' ? "'"
                             : e == '\\' ? "\\"
                                         : nullptr;
        if (simple != nullptr) {
            g_scratch[(*len)++] = simple[0];
            continue;
        }
        if (e != 'u' && e != 'U') return false;
        *p -= 1;
        uint32_t cp = 0;
        if (!unicode_at(t, n, p, &cp)) return false;
        *len += utf8_put(cp, g_scratch + *len);
    }
    return *p < n;
}

static void skip_blank(const uint8_t *t, uint64_t n, uint64_t *p)
{
    while (*p < n && (t[*p] == ' ' || t[*p] == '\t')) (*p)++;
}

static bool nt_term(const uint8_t *t, uint64_t n, uint64_t *p, struct gterm *out)
{
    uint32_t len = 0;
    skip_blank(t, n, p);
    if (*p >= n) return false;
    if (t[*p] == '<') {
        (*p)++;
        g_scratch[len++] = '<';
        if (!nt_chars(t, n, p, '>', &len)) return false;
        (*p)++;
        g_scratch[len++] = '>';
    } else if (t[*p] == '_') {
        while (*p < n && t[*p] != ' ' && t[*p] != '\t' && t[*p] != '\n' && t[*p] != '\r') {
            if (len + 8 >= RX_SCRATCH) return false;
            g_scratch[len++] = (char)t[(*p)++];
        }
    } else if (t[*p] == '"') {
        (*p)++;
        g_scratch[len++] = '"';
        if (!nt_chars(t, n, p, '"', &len)) return false;
        (*p)++;
        g_scratch[len++] = '"';
        if (*p + 1 < n && t[*p] == '^' && t[*p + 1] == '^') {
            *p += 3;
            g_scratch[len++] = '^';
            g_scratch[len++] = '^';
            g_scratch[len++] = '<';
            if (!nt_chars(t, n, p, '>', &len)) return false;
            (*p)++;
            g_scratch[len++] = '>';
        } else if (*p < n && t[*p] == '@') {
            (*p)++;
            g_scratch[len++] = '@';
            while (*p < n && t[*p] != ' ' && t[*p] != '\t' && t[*p] != '.' && t[*p] != '\n') {
                if (len + 8 >= RX_SCRATCH) return false;
                const uint8_t c = t[(*p)++];
                g_scratch[len++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
            }
        }
    } else {
        return false;
    }
    return arena_put(g_scratch, len, out);
}

static bool nt_parse(const uint8_t *t, uint64_t n, struct gtri *tris, uint32_t *count)
{
    uint64_t p = 0;
    *count = 0;
    while (p < n) {
        skip_blank(t, n, &p);
        if (p < n && t[p] == '#') {
            while (p < n && t[p] != '\n') p++;
        }
        if (p >= n) break;
        if (t[p] == '\n' || t[p] == '\r') {
            p++;
            continue;
        }
        if (*count == RX_TRIPLES) return false;
        struct gtri *tri = &tris[*count];
        if (!nt_term(t, n, &p, &tri->t[0]) || !nt_term(t, n, &p, &tri->t[1]) || !nt_term(t, n, &p, &tri->t[2]))
            return false;
        skip_blank(t, n, &p);
        if (p >= n || t[p] != '.') return false;
        p++;
        (*count)++;
    }
    return true;
}

static bool is_blank(struct gterm t)
{
    return t.len >= 2 && g_arena[t.off] == '_';
}

static bool term_same(struct gterm a, struct gterm b)
{
    return a.len == b.len && memcmp(g_arena + a.off, g_arena + b.off, a.len) == 0;
}

struct iso {
    struct gtri *a, *b;
    uint32_t na, nb;
    struct gterm from[3 * RX_TRIPLES], to[3 * RX_TRIPLES];
    uint32_t n_map;
    bool used[RX_TRIPLES];
    uint64_t steps;
};

static struct iso g_iso;

static bool map_term(struct iso *z, struct gterm x, struct gterm y, uint32_t *added)
{
    if (!is_blank(x) || !is_blank(y)) return is_blank(x) == is_blank(y) && term_same(x, y);
    for (uint32_t i = 0; i < z->n_map; i++) {
        const bool f = term_same(z->from[i], x), t = term_same(z->to[i], y);
        if (f || t) return f && t;
    }
    if (z->n_map == 3 * RX_TRIPLES) return false;
    z->from[z->n_map] = x;
    z->to[z->n_map++] = y;
    (*added)++;
    return true;
}

static bool iso_step(struct iso *z, uint32_t i)
{
    if (i == z->na) return true;
    for (uint32_t j = 0; j < z->nb; j++) {
        if (z->used[j] || ++z->steps > RX_STEPS) continue;
        uint32_t added = 0;
        bool same = true;
        for (uint32_t c = 0; c < 3 && same; c++) same = map_term(z, z->a[i].t[c], z->b[j].t[c], &added);
        if (same) {
            z->used[j] = true;
            if (iso_step(z, i + 1)) return true;
            z->used[j] = false;
        }
        z->n_map -= added;
    }
    return false;
}

static bool isomorphic(struct gtri *a, uint32_t na, struct gtri *b, uint32_t nb)
{
    struct iso *z = &g_iso;
    memset(z, 0, sizeof *z);
    z->a = a;
    z->b = b;
    z->na = na;
    z->nb = nb;
    return na == nb && iso_step(z, 0);
}

/* Reads the sealed output whole into g_out, with its length in *len. */
static cn_status read_out(struct tmp_stream *out, uint64_t *len)
{
    CN_TRY(tmp_stream_seal(out));
    struct tmp_reader reader = {0};
    CN_TRY(tmp_reader_open(out, &reader));
    cn_status status = CN_OK;
    *len = 0;
    for (;;) {
        uint32_t n = 0;
        status = tmp_stream_read(&reader, g_out + *len, (uint32_t)(RX_OUT - *len), &n);
        if (status == CN_EOF) {
            status = CN_OK;
            break;
        }
        if (status != CN_OK) break;
        *len += n;
        if (*len == RX_OUT) {
            status = CN_ERR_INTERNAL;
            break;
        }
    }
    tmp_reader_close(&reader);
    return status;
}

static bool read_file(const char *path, uint8_t *dst, uint64_t cap, uint64_t *len)
{
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return false;
    *len = fread(dst, 1, cap, file);
    const bool whole = feof(file) != 0 && ferror(file) == 0;
    fclose(file);
    return whole;
}

/* One W3C case: kind '-' is refused, and the others read to the expected graph. The base IRI is the base of the suite
 * plus the case's own directory and file name, as the manifest reads it. */
static bool w3c_case(struct io_test *test, const char *input, const char *expected, char kind, const char *name)
{
    uint64_t in_len = 0;
    if (!read_file(input, g_in, RX_FILE, &in_len)) {
        printf("  %s: input not read\n", name);
        return false;
    }
    const char *rel = strstr(input, "/rdf-xml/");
    char base[512];
    snprintf(base, sizeof base, "%s%s", W3C_RDFXML_BASE, rel != nullptr ? rel + strlen("/rdf-xml/") : "");
    struct tmp_stream out = {0};
    struct io_conv_error err = {0};
    const cn_status status = convert(test, g_in, in_len, base, &out, &err);
    if (kind == '-') {
        const bool refused = status == CN_ERR_IMPORT_CORRUPT;
        if (!refused) printf("  %s: status %d, want a refusal\n", name, (int)status);
        tmp_stream_drop(&out);
        return refused;
    }
    if (status != CN_OK) {
        printf("  %s: status %d at %llu (%s)\n", name, (int)status, (unsigned long long)err.offset,
               err.reason != nullptr ? err.reason : "");
        tmp_stream_drop(&out);
        return false;
    }
    uint64_t out_len = 0, exp_len = 0;
    const cn_status read = read_out(&out, &out_len);
    tmp_stream_drop(&out);
    if (read != CN_OK || !read_file(expected, g_exp_text, RX_FILE, &exp_len)) {
        printf("  %s: output or expected not read\n", name);
        return false;
    }
    g_arena_len = 0;
    if (!nt_parse(g_out, out_len, g_b, &g_nb) || !nt_parse(g_exp_text, exp_len, g_a, &g_na)) {
        printf("  %s: a graph did not parse\n", name);
        return false;
    }
    const bool same = isomorphic(g_b, g_nb, g_a, g_na);
    if (!same) printf("  %s: %u triples, %u expected\n", name, g_nb, g_na);
    return same;
}

static uint32_t split_tabs(char *line, char **fields, uint32_t max)
{
    uint32_t n = 0;
    char *p = line;
    while (n < max) {
        fields[n++] = p;
        char *tab = strchr(p, '\t');
        if (tab == nullptr) break;
        *tab = '\0';
        p = tab + 1;
    }
    return n;
}

static void suite_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
#ifdef CN_W3C_RDFXML_LIST
    static char line[4096];
    FILE *list = fopen(CN_W3C_RDFXML_LIST, "rb");
    uint32_t cases = 0, failures = 0;
    if (list == nullptr) {
        *failed = 1;
        return;
    }
    while (fgets(line, sizeof line, list) != nullptr) {
        char *fields[5];
        if (split_tabs(line, fields, 5) < 5) continue;
        fields[4][strcspn(fields[4], "\r\n")] = '\0';
        cases++;
        if (!w3c_case(test, fields[1], fields[2], fields[0][0], fields[4])) {
            failures++;
            printf("  failed: %s\n", fields[4]);
        }
        EXPECT(tmp_test_balanced(&test->base, 0));
    }
    fclose(list);
    printf("  %u RDF/XML cases, %u failing\n", cases, failures);
    EXPECT(cases > 0);
    EXPECT(failures == 0);
#else
    (void)test;
    *failed = 1;
#endif
}

CN_TEST(u_io_rdfxml_w3c)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, suite_body, &test));
    io_test_stop(&test);
}
