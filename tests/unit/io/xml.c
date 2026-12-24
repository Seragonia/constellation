/* io_xml: the event list of documents read one byte and 64 KiB at a time, the encodings and their refusals, the
 * entities and their limits, refused documents with their offset and reason, and a 3 MB attribute, a 5 MB text and
 * 100,000 nested elements read from a temp stream. */
#include <stdlib.h>
#include <string.h>

#include "io_test.h"
#include "io_xml.h"

#define EXPECT(cond)                                                                                                   \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("  %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                        \
            *failed = 1;                                                                                               \
        }                                                                                                              \
    } while (0)

/* A document in memory, given in pieces of piece bytes. */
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

/* A document in a sealed temp stream, read through a reader. */
static cn_status reader_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    return tmp_stream_read(ctx, dst, cap, got);
}

/* The event list as text: S{ns}local[a=v,...] for a start tag, E{ns}local for an end tag, T"text" for text (consecutive
 * TEXT events are joined), and D for the end of the document. Attribute names without a namespace have no braces. */
struct listing {
    char *buf;
    uint32_t cap;
    uint32_t len;
    bool ok;
    bool text_open;
};

static void put(struct listing *ls, const void *p, uint64_t n)
{
    if (!ls->ok || n > ls->cap - ls->len) {
        ls->ok = false;
        return;
    }
    memcpy(ls->buf + ls->len, p, n);
    ls->len += (uint32_t)n;
}

static void put_str(struct listing *ls, const char *s)
{
    put(ls, s, strlen(s));
}

static void put_span(struct listing *ls, struct io_nt_line *text, struct io_xml_span s)
{
    for (uint64_t i = 0; i < s.len && ls->ok; i++) {
        int b = io_nt_at(text, s.pos + i);
        if (b < 0) {
            ls->ok = false;
            return;
        }
        char c = (char)b;
        put(ls, &c, 1);
    }
}

static void sep(struct listing *ls)
{
    if (ls->text_open) {
        put_str(ls, "\"");
        ls->text_open = false;
    }
    if (ls->len > 0) put_str(ls, " ");
}

static void put_qname(struct listing *ls, struct io_nt_line *text, struct io_xml_span ns, struct io_xml_span local,
                      bool braces)
{
    if (braces || ns.len > 0) {
        put_str(ls, "{");
        put_span(ls, text, ns);
        put_str(ls, "}");
    }
    put_span(ls, text, local);
}

static void render(struct listing *ls, struct io_xml *x, const struct io_xml_event *ev)
{
    struct io_nt_line *text = io_xml_text(x);
    if (ev->kind == IO_XML_TEXT) {
        if (!ls->text_open) {
            sep(ls);
            put_str(ls, "T\"");
            ls->text_open = true;
        }
        put_span(ls, text, ev->text);
        return;
    }
    sep(ls);
    switch (ev->kind) {
    case IO_XML_START:
        put_str(ls, "S");
        put_qname(ls, text, ev->ns, ev->local, true);
        put_str(ls, "[");
        for (uint32_t i = 0; i < ev->n_attrs; i++) {
            struct io_xml_attr a;
            if (io_xml_attr(x, i, &a) != CN_OK) {
                ls->ok = false;
                return;
            }
            if (i > 0) put_str(ls, ",");
            put_qname(ls, text, a.ns, a.local, false);
            put_str(ls, "=");
            put_span(ls, text, a.value);
        }
        put_str(ls, "]");
        return;
    case IO_XML_END:
        put_str(ls, "E");
        put_qname(ls, text, ev->ns, ev->local, true);
        return;
    case IO_XML_DONE: put_str(ls, "D"); return;
    default: ls->ok = false;
    }
}

/* Reads every event of the document into ls. *peak, when given, takes the most slabs in use above the start. */
static cn_status run_doc(struct io_test *test, struct io_xml *x, struct io_conv_in *in,
                         const struct io_options *options, struct listing *ls, struct io_conv_error *err,
                         uint32_t *peak)
{
    uint32_t base = tmp_test_slabs(&test->base);
    cn_status s = io_xml_open(x, &test->base.ctx, options, in);
    for (bool done = false; s == CN_OK && !done;) {
        struct io_xml_event ev;
        s = io_xml_next(x, &ev, err);
        if (s != CN_OK) break;
        render(ls, x, &ev);
        done = ev.kind == IO_XML_DONE;
        uint32_t now = tmp_test_slabs(&test->base);
        if (peak != nullptr && now > base && now - base > *peak) *peak = now - base;
    }
    io_xml_close(x);
    return s == CN_EOF ? CN_ERR_INTERNAL : s;
}

static bool same_listing(const struct listing *ls, const char *want)
{
    uint32_t n = (uint32_t)strlen(want);
    return ls->ok && ls->len == n && memcmp(ls->buf, want, n) == 0;
}

/* Reads a document in memory piece bytes at a time and compares its event list with want. */
static void expect_doc(struct io_test *test, struct io_xml *x, const uint8_t *doc, uint64_t n, uint32_t piece,
                       const char *want, char *buf, uint32_t cap, int *failed)
{
    struct listing ls = {buf, cap, 0, true, false};
    struct mem_src src = {doc, n, piece};
    struct io_conv_in in = {mem_read, &src};
    struct io_conv_error err = {0};
    cn_status s = run_doc(test, x, &in, nullptr, &ls, &err, nullptr);
    if (s != CN_OK || !same_listing(&ls, want)) {
        printf("  status %d at %llu (%s), head %02x %02x %02x %02x, got %.*s\n  want %s\n", (int)s,
               (unsigned long long)err.offset, err.reason ? err.reason : "", doc[0], doc[1], doc[2], doc[3],
               (int)ls.len, buf, want);
        *failed = 1;
    }
}

/* A refused document: its status, the offset of the offending byte (UINT64_MAX: not checked), and the reason. */
static void expect_refused(struct io_test *test, struct io_xml *x, const char *doc, uint32_t piece, cn_status status,
                           uint64_t offset, const char *reason, const struct io_options *options, int *failed)
{
    static char buf[256];
    struct listing ls = {buf, sizeof buf, 0, true, false};
    struct mem_src src = {(const uint8_t *)doc, strlen(doc), piece};
    struct io_conv_in in = {mem_read, &src};
    struct io_conv_error err = {0};
    cn_status s = run_doc(test, x, &in, options, &ls, &err, nullptr);
    bool reason_ok = err.reason != nullptr && strcmp(err.reason, reason) == 0;
    if (s != status || !reason_ok || (offset != UINT64_MAX && err.offset != offset)) {
        printf("  refused \"%s\" piece %u: status %d want %d; offset %llu reason %s\n", doc, piece, (int)s, (int)status,
               (unsigned long long)err.offset, err.reason ? err.reason : "(none)");
        *failed = 1;
    }
}

/* Copies a document, which is ASCII text, as UTF-16, with a byte order mark when bom is set. */
static uint32_t utf16(const char *s, bool be, bool bom, uint8_t *dst)
{
    uint32_t n = 0;
    if (bom) {
        dst[n++] = be ? 0xFE : 0xFF;
        dst[n++] = be ? 0xFF : 0xFE;
    }
    for (const char *p = s; *p != 0; p++) {
        uint8_t c = (uint8_t)*p;
        dst[n++] = be ? 0 : c;
        dst[n++] = be ? c : 0;
    }
    return n;
}

/* Events */

static const char events_doc[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><!-- lead --><!DOCTYPE r [<!ENTITY e \"E&#x41;\">]><?pi data?>"
    "<r xmlns=\"urn:d\" xmlns:p=\"urn:p\" p:id=\"1\" xml:lang=\"en\"><p:a x=\"&e;&amp;&#65;\" y='  s  '/>"
    "<c xmlns=\"\"><d><![CDATA[<raw>&]]></d></c>text &amp; more<b>bold</b>tail</r><!-- trailing -->";

static const char events_want[] =
    "S{urn:d}r[{urn:p}id=1,{http://www.w3.org/XML/1998/namespace}lang=en] S{urn:p}a[x=EA&A,y=  s  ] E{urn:p}a "
    "S{}c[] S{}d[] T\"<raw>&\" E{}d E{}c T\"text & more\" S{urn:d}b[] T\"bold\" E{urn:d}b T\"tail\" E{urn:d}r D";

static void events_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct io_xml x;
    static char buf[4096];
    // Pieces that end at, just after and well before the end tag of the root, with the last one short.
    static const uint32_t pieces[] = {1, 7, 100, 377, 378, 65536};
    for (uint32_t i = 0; i < sizeof pieces / sizeof pieces[0]; i++)
        expect_doc(test, &x, (const uint8_t *)events_doc, sizeof events_doc - 1, pieces[i], events_want, buf,
                   sizeof buf, failed);
    // A nested element closing inside a run of siblings, an entity, and a trailing line end after the root.
    static const char graph_doc[] = "<g xmlns='urn:g' xmlns:y='urn:y'>\n<k id='d0'><default>green</default></k>\n"
                                    "<n id='a'><d k='d1'> 42 </d><d k='d5'>\n  <y:S><y:G/></y:S></d></n>\n"
                                    "<n id='b'><desc>s</desc><d k='d3'>x&amp;y</d><p name='p'/></n>\n"
                                    "<n id='d'><gr id='i'><n id='i1'/><e s='i1' t='i1'/></gr></n>\n</g>\n";
    static const char graph_want[] =
        "S{urn:g}g[] T\"\n\" S{urn:g}k[id=d0] S{urn:g}default[] T\"green\" E{urn:g}default E{urn:g}k T\"\n\" "
        "S{urn:g}n[id=a] S{urn:g}d[k=d1] T\" 42 \" E{urn:g}d S{urn:g}d[k=d5] T\"\n  \" S{urn:y}S[] S{urn:y}G[] "
        "E{urn:y}G E{urn:y}S E{urn:g}d E{urn:g}n T\"\n\" S{urn:g}n[id=b] S{urn:g}desc[] T\"s\" E{urn:g}desc "
        "S{urn:g}d[k=d3] T\"x&y\" E{urn:g}d S{urn:g}p[name=p] E{urn:g}p E{urn:g}n T\"\n\" S{urn:g}n[id=d] "
        "S{urn:g}gr[id=i] S{urn:g}n[id=i1] E{urn:g}n S{urn:g}e[s=i1,t=i1] E{urn:g}e E{urn:g}gr E{urn:g}n T\"\n\" "
        "E{urn:g}g D";
    static const uint32_t graph_pieces[] = {1, 77, 200, 65536};
    for (uint32_t i = 0; i < sizeof graph_pieces / sizeof graph_pieces[0]; i++)
        expect_doc(test, &x, (const uint8_t *)graph_doc, sizeof graph_doc - 1, graph_pieces[i], graph_want, buf,
                   sizeof buf, failed);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_xml_events)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, events_body, &test));
    io_test_stop(&test);
}

/* Encodings */

static const char small_want[] = "S{}r[a=1] T\"x&y\" E{}r D";

static void encodings_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct io_xml x;
    static char buf[512];
    static uint8_t doc[256];
    static const char small[] = "<r a=\"1\">x&amp;y</r>";

    uint32_t n = 0;
    doc[n++] = 0xEF;
    doc[n++] = 0xBB;
    doc[n++] = 0xBF;
    memcpy(doc + n, small, strlen(small));
    n += (uint32_t)strlen(small);
    expect_doc(test, &x, doc, n, 1, small_want, buf, sizeof buf, failed);

    n = utf16(small, false, true, doc);
    expect_doc(test, &x, doc, n, 1, small_want, buf, sizeof buf, failed);
    n = utf16(small, true, true, doc);
    expect_doc(test, &x, doc, n, 1, small_want, buf, sizeof buf, failed);
    /* Without a mark, the encoding is found from a leading "<?", so these documents start with the declaration. */
    static const char declared[] = "<?xml version=\"1.0\" encoding=\"UTF-16\"?><r a=\"1\">x&amp;y</r>";
    n = utf16(declared, false, false, doc);
    expect_doc(test, &x, doc, n, 1, small_want, buf, sizeof buf, failed);
    n = utf16(declared, true, false, doc);
    expect_doc(test, &x, doc, n, 1, small_want, buf, sizeof buf, failed);

    static const char latin[] = "<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><r a=\"1\">\xE9</r>";
    expect_doc(test, &x, (const uint8_t *)latin, sizeof latin - 1, 1, "S{}r[a=1] T\"\xC3\xA9\" E{}r D", buf, sizeof buf,
               failed);

    static const char crlf[] = "<r>a\r\nb\rc</r>";
    expect_doc(test, &x, (const uint8_t *)crlf, sizeof crlf - 1, 1, "S{}r[] T\"a\nb\nc\" E{}r D", buf, sizeof buf,
               failed);

    static const char lowercase[] = "<?xml version=\"1.0\" encoding=\"iso-8859-1\"?><r>\xE9</r>";
    expect_doc(test, &x, (const uint8_t *)lowercase, sizeof lowercase - 1, 1, "S{}r[] T\"\xC3\xA9\" E{}r D", buf,
               sizeof buf, failed);

    expect_refused(test, &x, "<?xml version=\"1.0\" encoding=\"EBCDIC\"?><r/>", 1, CN_ERR_UNSUPPORTED, UINT64_MAX,
                   "an XML encoding other than UTF-8, UTF-16, US-ASCII or ISO-8859-1", nullptr, failed);
    expect_refused(test, &x, "<r>\xC3\x28</r>", 1, CN_ERR_IMPORT_CORRUPT, 3, "invalid UTF-8", nullptr, failed);
    expect_refused(test, &x, "<r>\xFF</r>", 1, CN_ERR_IMPORT_CORRUPT, 3, "invalid UTF-8", nullptr, failed);

    /* A high surrogate with an ASCII unit after it, in UTF-16LE with its mark. The surrogate is at byte 8. */
    n = 0;
    doc[n++] = 0xFF;
    doc[n++] = 0xFE;
    n += utf16("<r>", false, false, doc + n);
    doc[n++] = 0x00;
    doc[n++] = 0xD8;
    doc[n++] = 0x61;
    doc[n++] = 0x00;
    struct listing ls = {buf, sizeof buf, 0, true, false};
    struct mem_src src = {doc, n, 1};
    struct io_conv_in in = {mem_read, &src};
    struct io_conv_error err = {0};
    cn_status s = run_doc(test, &x, &in, nullptr, &ls, &err, nullptr);
    EXPECT(s == CN_ERR_IMPORT_CORRUPT);
    EXPECT(err.offset == 8);
    EXPECT(err.reason != nullptr && strcmp(err.reason, "a lone surrogate in UTF-16") == 0);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_xml_encodings)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, encodings_body, &test));
    io_test_stop(&test);
}

/* Entities */

static const char laughs[] = "<!DOCTYPE r [<!ENTITY l0 \"ha\">"
                             "<!ENTITY l1 \"&l0;&l0;&l0;&l0;&l0;&l0;&l0;&l0;&l0;&l0;\">"
                             "<!ENTITY l2 \"&l1;&l1;&l1;&l1;&l1;&l1;&l1;&l1;&l1;&l1;\">"
                             "<!ENTITY l3 \"&l2;&l2;&l2;&l2;&l2;&l2;&l2;&l2;&l2;&l2;\">"
                             "<!ENTITY l4 \"&l3;&l3;&l3;&l3;&l3;&l3;&l3;&l3;&l3;&l3;\">"
                             "<!ENTITY l5 \"&l4;&l4;&l4;&l4;&l4;&l4;&l4;&l4;&l4;&l4;\">"
                             "<!ENTITY l6 \"&l5;&l5;&l5;&l5;&l5;&l5;&l5;&l5;&l5;&l5;\">"
                             "<!ENTITY l7 \"&l6;&l6;&l6;&l6;&l6;&l6;&l6;&l6;&l6;&l6;\">"
                             "<!ENTITY l8 \"&l7;&l7;&l7;&l7;&l7;&l7;&l7;&l7;&l7;&l7;\">"
                             "<!ENTITY l9 \"&l8;&l8;&l8;&l8;&l8;&l8;&l8;&l8;&l8;&l8;\">]><r>&l9;</r>";

static void entities_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct io_xml x;
    static char buf[1024];

    {
        static const char doc[] = "<!DOCTYPE r [<!ENTITY c \"C\"><!ENTITY a \"x&c;y\">]><r t=\"&a;\">&a;</r>";
        expect_doc(test, &x, (const uint8_t *)doc, sizeof doc - 1, 1, "S{}r[t=xCy] T\"xCy\" E{}r D", buf, sizeof buf,
                   failed);
    }
    {
        static const char doc[] = "<!DOCTYPE r [<!ENTITY m \"<i>M</i>\">]><r>&m;</r>";
        expect_doc(test, &x, (const uint8_t *)doc, sizeof doc - 1, 1, "S{}r[] S{}i[] T\"M\" E{}i E{}r D", buf,
                   sizeof buf, failed);
    }
    {
        static const char doc[] = "<!DOCTYPE r [<!ENTITY % p \"<!ENTITY q 'Q'>\"> %p; ]><r>&q;</r>";
        expect_doc(test, &x, (const uint8_t *)doc, sizeof doc - 1, 1, "S{}r[] T\"Q\" E{}r D", buf, sizeof buf, failed);
    }
    {
        static const char doc[] = "<!DOCTYPE r [<!ATTLIST r k CDATA \"dv\" j CDATA #IMPLIED>]><r j=\"given\"/>";
        expect_doc(test, &x, (const uint8_t *)doc, sizeof doc - 1, 1, "S{}r[j=given,k=dv] E{}r D", buf, sizeof buf,
                   failed);
    }
    {
        static const char doc[] = "<!DOCTYPE a [<!ATTLIST a xmlns CDATA \"urn:x\">]><a/>";
        expect_doc(test, &x, (const uint8_t *)doc, sizeof doc - 1, 1, "S{urn:x}a[] E{urn:x}a D", buf, sizeof buf,
                   failed);
    }
    {
        static const char doc[] = "<!DOCTYPE a [<!ATTLIST a xmlns CDATA \"urn:x\">]><a xmlns=\"urn:y\"/>";
        expect_doc(test, &x, (const uint8_t *)doc, sizeof doc - 1, 1, "S{urn:y}a[] E{urn:y}a D", buf, sizeof buf,
                   failed);
    }
    {
        static const char doc[] = "<!DOCTYPE a [<!ATTLIST a xmlns:p CDATA \"urn:p\">]><a p:b=\"1\"/>";
        expect_doc(test, &x, (const uint8_t *)doc, sizeof doc - 1, 1, "S{}a[{urn:p}b=1] E{}a D", buf, sizeof buf,
                   failed);
    }
    expect_refused(test, &x, "<!DOCTYPE r [<!ATTLIST r p: CDATA \"v\">]><r/>", 1, CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
                   "a qualified name with a misplaced colon", nullptr, failed);
    expect_refused(test, &x, "<!DOCTYPE r [<!ENTITY x SYSTEM \"x.ent\">]><r>&x;</r>", 1, CN_ERR_UNSUPPORTED, UINT64_MAX,
                   "an external entity", nullptr, failed);
    expect_refused(test, &x, "<!DOCTYPE r [<!ENTITY x SYSTEM \"x.ent\">]><r t=\"&x;\"/>", 1, CN_ERR_UNSUPPORTED,
                   UINT64_MAX, "an external entity", nullptr, failed);
    expect_refused(test, &x, "<!DOCTYPE r [ ]><r>&nope;</r>", 1, CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
                   "an undeclared entity", nullptr, failed);
    expect_refused(test, &x, "<r>&nope;</r>", 1, CN_ERR_IMPORT_CORRUPT, 3, "an undeclared entity", nullptr, failed);
    expect_refused(test, &x, "<!DOCTYPE r SYSTEM \"r.dtd\"><r>&nope;</r>", 1, CN_ERR_UNSUPPORTED, UINT64_MAX,
                   "an entity declared outside the document", nullptr, failed);
    expect_refused(test, &x, "<!DOCTYPE r [<!ENTITY a \"&a;\">]><r>&a;</r>", 1, CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
                   "a recursive entity", nullptr, failed);

    {
        struct io_options o = {0};
        o.xml_entities_max = 3;
        static const char doc[] = "<!DOCTYPE r [<!ENTITY a \"x\">]><r>&a;&a;&a;</r>";
        expect_doc(test, &x, (const uint8_t *)doc, sizeof doc - 1, 1, "S{}r[] T\"xxx\" E{}r D", buf, sizeof buf,
                   failed);
        expect_refused(test, &x, "<!DOCTYPE r [<!ENTITY a \"x\">]><r>&a;&a;&a;&a;</r>", 1, CN_ERR_IMPORT_LIMIT,
                       UINT64_MAX, "more entity references than xml_entities_max", &o, failed);
    }
    {
        struct io_options o = {0};
        o.xml_depth_max = 2;
        expect_refused(test, &x, "<!DOCTYPE r [<!ENTITY a \"&b;\"><!ENTITY b \"&c;\"><!ENTITY c \"c\">]><r>&a;</r>", 1,
                       CN_ERR_IMPORT_LIMIT, UINT64_MAX, "entity nesting deeper than xml_depth_max", &o, failed);
    }
    {
        struct io_options o = {0};
        o.xml_expansion_max = 100;
        static const char doc[] =
            "<!DOCTYPE r [<!ENTITY a \"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\">]><r>&a;&a;</r>";
        expect_refused(test, &x, doc, 1, CN_ERR_IMPORT_LIMIT, UINT64_MAX, "replacement text past xml_expansion_max", &o,
                       failed);
    }
    {
        static uint8_t doc[1024];
        memcpy(doc, laughs, sizeof laughs - 1);
        struct listing ls = {buf, sizeof buf, 0, true, false};
        struct mem_src src = {doc, sizeof laughs - 1, 1 << 20};
        struct io_conv_in in = {mem_read, &src};
        struct io_conv_error err = {0};
        uint32_t peak = 0;
        cn_status s = run_doc(test, &x, &in, nullptr, &ls, &err, &peak);
        EXPECT(s == CN_ERR_IMPORT_LIMIT);
        EXPECT(peak <= 6);
    }
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_xml_entities)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, entities_body, &test));
    io_test_stop(&test);
}

/* Errors */

struct bad {
    const char *doc;
    cn_status status;
    uint64_t offset;
    const char *reason;
};

static const struct bad bad_docs[] = {
    {"<a></b>", CN_ERR_IMPORT_CORRUPT, 3, "a mismatched end tag"},
    {"<a>", CN_ERR_IMPORT_CORRUPT, 3, "the document ends inside an element"},
    {"<a/><b/>", CN_ERR_IMPORT_CORRUPT, 4, "a second root element"},
    {"<a/>x", CN_ERR_IMPORT_CORRUPT, 4, "text after the root element"},
    {"<a x='1' x='2'/>", CN_ERR_IMPORT_CORRUPT, 9, "a duplicate attribute"},
    {"<p:a/>", CN_ERR_IMPORT_CORRUPT, 0, "an unbound prefix"},
    {"<a x=\"<\"/>", CN_ERR_IMPORT_CORRUPT, 6, "'<' in an attribute value"},
    {"<a x=1/>", CN_ERR_IMPORT_CORRUPT, 5, "an attribute value without its quotes"},
    {"<a>]]></a>", CN_ERR_IMPORT_CORRUPT, 3, "']]>' in character data"},
    {"<a><!-- x -- y --></a>", CN_ERR_IMPORT_CORRUPT, 10, "'--' inside a comment"},
    {"<a>&#0;</a>", CN_ERR_IMPORT_CORRUPT, 3, "a character reference to a character not allowed in XML"},
    {"<a>&#x110000;</a>", CN_ERR_IMPORT_CORRUPT, 3, "a character reference to a character not allowed in XML"},
    {"<a>&#xD800;</a>", CN_ERR_IMPORT_CORRUPT, 3, "a character reference to a character not allowed in XML"},
    {"<a>&#x;</a>", CN_ERR_IMPORT_CORRUPT, 3, "a bad character reference"},
    {"<a>&#xZZ;</a>", CN_ERR_IMPORT_CORRUPT, 3, "a bad character reference"},
    {"<1a/>", CN_ERR_IMPORT_CORRUPT, 0, "'<' not followed by a name"},
    {"", CN_ERR_IMPORT_CORRUPT, 0, "the document has no root element"},
    {"   ", CN_ERR_IMPORT_CORRUPT, 3, "the document has no root element"},
    {"<?pi x?>", CN_ERR_IMPORT_CORRUPT, 8, "the document has no root element"},
    {"<a><?xml x?></a>", CN_ERR_IMPORT_CORRUPT, 3, "a processing instruction named xml"},
    {"<a/><?xml version='1.0'?>", CN_ERR_IMPORT_CORRUPT, 4, "a processing instruction named xml"},
    {"<!DOCTYPE a><!DOCTYPE a><a/>", CN_ERR_IMPORT_CORRUPT, 12, "a second DOCTYPE"},
    {"<a x=\"1\"y=\"2\"/>", CN_ERR_IMPORT_CORRUPT, 8, "attributes not separated by spaces"},
    {"<a xmlns:p='u' xmlns:p='v'/>", CN_ERR_IMPORT_CORRUPT, 15, "a duplicate namespace declaration"},
    {"<a xmlns:xmlns='u'/>", CN_ERR_IMPORT_CORRUPT, 3, "the xmlns prefix cannot be declared"},
    {"<a xmlns:p=''/>", CN_ERR_IMPORT_CORRUPT, 3, "a prefix bound to an empty name"},
    {"<a xmlns:xml='urn:x'/>", CN_ERR_IMPORT_CORRUPT, 3, "the xml prefix bound to another name"},
    {"<a xmlns='http://www.w3.org/XML/1998/namespace'/>", CN_ERR_IMPORT_CORRUPT, 3,
     "the XML namespace bound to another prefix or as the default namespace"},
    {"<a xmlns:p='http://www.w3.org/XML/1998/namespace'/>", CN_ERR_IMPORT_CORRUPT, 3,
     "the XML namespace bound to another prefix or as the default namespace"},
    {"<a xmlns:p='http://www.w3.org/2000/xmlns/'/>", CN_ERR_IMPORT_CORRUPT, 3, "the xmlns namespace bound"},
    {"<a>&a;</a>", CN_ERR_IMPORT_CORRUPT, 3, "an undeclared entity"},
    {"<a><b></a>", CN_ERR_IMPORT_CORRUPT, 6, "a mismatched end tag"},
    {"<a><b/></a><a/>", CN_ERR_IMPORT_CORRUPT, 11, "a second root element"},
    {"<a><![CDATA[x", CN_ERR_IMPORT_CORRUPT, 13, "the document ends inside a CDATA section"},
    {"<a>\x01</a>", CN_ERR_IMPORT_CORRUPT, 3, "a character not allowed in XML"},
    {"<a>\xFF</a>", CN_ERR_IMPORT_CORRUPT, 3, "invalid UTF-8"},
    {"<!DOCTYPE a [<!ENTITY e \"</a><a>\">]><a>&e;</a>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
     "an entity's markup is not balanced"},
    {"<!DOCTYPE a [<!ENTITY e \"<![CDATA[x\">]><a>&e;]]></a>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
     "a CDATA section not ended in the entity where it started"},
    {"<!DOCTYPE a [<--x-->]><a/>", CN_ERR_IMPORT_CORRUPT, 13, "a bad markup declaration in the internal subset"},
    {"<!DOCTYPE a [<!ENTITY % p \"]\">%p;]><a/>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
     "a ']' from a parameter entity text closes no subset"},
    {"<!DOCTYPE a [<!ENTITY e \"50%\">]><a/>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX, "'%' in an entity value"},
    {"<!DOCTYPE a [<!ENTITY e \"a & b\">]><a/>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
     "'&' in an entity value not starting a reference"},
    {"<!DOCTYPE a [<!ENTITY % p \"x\"><!ENTITY e \"%p;\">]><a/>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
     "'%' in an entity value"},
    {"<?xml version=\"1.0\" standalone=\"no\" encoding=\"UTF-8\"?><a/>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
     "an XML declaration pseudo-attribute out of order or repeated"},
    {"<?xml version=\"1.0\" encoding=\"UTF-8\" encoding=\"UTF-8\"?><a/>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX,
     "an XML declaration pseudo-attribute out of order or repeated"},
    {"<!DOCTYPE a [<!ENTITY a:b \"x\">]><a/>", CN_ERR_IMPORT_CORRUPT, UINT64_MAX, "a colon in an entity name"},
    {"<!DOCTYPE a [<!NOTATION n SYSTEM \"x\"><!ENTITY e SYSTEM \"x\" NDATA a:b>]><a/>", CN_ERR_IMPORT_CORRUPT,
     UINT64_MAX, "a colon in a notation name"},
    {"<?a:b x?><a/>", CN_ERR_IMPORT_CORRUPT, 0, "a colon in a processing instruction target"},
};

static void errors_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct io_xml x;
    static const uint32_t pieces[] = {1, 65536};
    for (uint32_t p = 0; p < sizeof pieces / sizeof pieces[0]; p++)
        for (uint32_t i = 0; i < sizeof bad_docs / sizeof bad_docs[0]; i++)
            expect_refused(test, &x, bad_docs[i].doc, pieces[p], bad_docs[i].status, bad_docs[i].offset,
                           bad_docs[i].reason, nullptr, failed);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_xml_errors)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, errors_body, &test));
    io_test_stop(&test);
}

/* Long documents */

/* What a long document walk. */
struct walk {
    uint64_t starts, ends, text_bytes, text_max, attr_len, temp_peak;
    uint32_t n_attrs, peak;
    bool done, first_text_ok, attr_ok;
};

/* The temp extents in use by the test's space. */
static uint64_t temp_used(struct io_test *test)
{
    struct tmp_stats stats;
    tmp_space_stats(test->base.ctx.temp, &stats);
    return stats.extents_used;
}

static cn_status walk(struct io_test *test, struct io_xml *x, struct io_conv_in *in, struct walk *w)
{
    uint32_t base = tmp_test_slabs(&test->base);
    uint64_t temp_base = temp_used(test);
    cn_status s = io_xml_open(x, &test->base.ctx, nullptr, in);
    while (s == CN_OK && !w->done) {
        struct io_xml_event ev;
        struct io_conv_error err = {0};
        s = io_xml_next(x, &ev, &err);
        if (s != CN_OK) break;
        uint32_t now = tmp_test_slabs(&test->base);
        if (now > base && now - base > w->peak) w->peak = now - base;
        uint64_t temp = temp_used(test);
        if (temp > temp_base && temp - temp_base > w->temp_peak) w->temp_peak = temp - temp_base;
        struct io_nt_line *text = io_xml_text(x);
        switch (ev.kind) {
        case IO_XML_START: {
            w->starts++;
            w->n_attrs = ev.n_attrs;
            if (ev.n_attrs == 1) {
                struct io_xml_attr a;
                s = io_xml_attr(x, 0, &a);
                w->attr_len = a.value.len;
                w->attr_ok = s == CN_OK && io_nt_at(text, a.value.pos) == 'a' &&
                             io_nt_at(text, a.value.pos + a.value.len / 2) == 'a' &&
                             io_nt_at(text, a.value.pos + a.value.len - 1) == 'a';
            }
            break;
        }
        case IO_XML_END: w->ends++; break;
        case IO_XML_TEXT:
            w->text_bytes += ev.text.len;
            if (ev.text.len > w->text_max) w->text_max = ev.text.len;
            w->first_text_ok = w->first_text_ok && io_nt_at(text, ev.text.pos) == 'x';
            break;
        case IO_XML_DONE: w->done = true; break;
        default: break;
        }
    }
    io_xml_close(x);
    return s == CN_EOF ? CN_ERR_INTERNAL : s;
}

static cn_status append_fill(struct tmp_stream *stream, uint8_t c, uint64_t n)
{
    uint8_t chunk[1024];
    memset(chunk, c, sizeof chunk);
    while (n > 0) {
        uint32_t k = n < sizeof chunk ? (uint32_t)n : sizeof chunk;
        CN_TRY(tmp_stream_append(stream, (cn_slice){chunk, k}));
        n -= k;
    }
    return CN_OK;
}

static cn_status append_str(struct tmp_stream *stream, const char *text)
{
    return tmp_stream_append(stream, (cn_slice){(const uint8_t *)text, (uint32_t)strlen(text)});
}

/* <r a="aaa..."(3 MB)>xxx...(5 MB)</r> */
static cn_status build_wide(struct run_ctx *ctx, struct tmp_stream *s)
{
    CN_TRY(tmp_stream_create(ctx, TMP_REWINDABLE, s));
    CN_TRY(append_str(s, "<r a=\""));
    CN_TRY(append_fill(s, 'a', 3ull << 20));
    CN_TRY(append_str(s, "\">"));
    CN_TRY(append_fill(s, 'x', 5ull << 20));
    CN_TRY(append_str(s, "</r>"));
    return tmp_stream_seal(s);
}

/* One hundred thousand nested <e> elements, closed in turn. */
static cn_status build_deep(struct run_ctx *ctx, struct tmp_stream *s)
{
    CN_TRY(tmp_stream_create(ctx, TMP_REWINDABLE, s));
    for (uint32_t i = 0; i < 100000; i++) CN_TRY(append_str(s, "<e>"));
    for (uint32_t i = 0; i < 100000; i++) CN_TRY(append_str(s, "</e>"));
    return tmp_stream_seal(s);
}

static void long_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct io_xml x;
    struct tmp_stream src = {0};
    struct tmp_reader reader = {0};

    cn_status s = build_wide(&test->base.ctx, &src);
    EXPECT(s == CN_OK);
    if (s == CN_OK) {
        s = tmp_reader_open(&src, &reader);
        EXPECT(s == CN_OK);
    }
    if (s == CN_OK) {
        struct io_conv_in in = {reader_read, &reader};
        struct walk w = {.first_text_ok = true};
        s = walk(test, &x, &in, &w);
        EXPECT(s == CN_OK);
        EXPECT(w.starts == 1 && w.ends == 1 && w.done);
        EXPECT(w.attr_len == (3ull << 20) && w.attr_ok);
        EXPECT(w.text_bytes == (5ull << 20) && w.text_max <= 32768 && w.first_text_ok);
        EXPECT(w.peak <= 8);
    }
    tmp_reader_close(&reader);
    tmp_stream_drop(&src);

    struct tmp_stream deep = {0};
    struct tmp_reader deep_reader = {0};
    s = build_deep(&test->base.ctx, &deep);
    EXPECT(s == CN_OK);
    if (s == CN_OK) {
        s = tmp_reader_open(&deep, &deep_reader);
        EXPECT(s == CN_OK);
    }
    if (s == CN_OK) {
        struct io_conv_in in = {reader_read, &deep_reader};
        struct walk w = {.first_text_ok = true};
        s = walk(test, &x, &in, &w);
        EXPECT(s == CN_OK);
        EXPECT(w.starts == 100000 && w.ends == 100000 && w.done);
        EXPECT(w.peak <= 8);
    }
    tmp_reader_close(&deep_reader);
    tmp_stream_drop(&deep);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

/* Walks a sealed temp stream. */
static cn_status walk_stream(struct io_test *test, struct io_xml *x, struct tmp_stream *src, struct walk *w)
{
    struct tmp_reader reader = {0};
    cn_status s = tmp_reader_open(src, &reader);
    if (s != CN_OK) return s;
    struct io_conv_in in = {reader_read, &reader};
    s = walk(test, x, &in, w);
    tmp_reader_close(&reader);
    return s;
}

/* One root element holding a million sibling elements, each named with 30 letters, or each declaring a namespace
 * prefix. */
static cn_status build_siblings(struct run_ctx *ctx, struct tmp_stream *s, bool long_names)
{
    char el[64];
    memset(el, 'n', sizeof el);
    if (long_names) {
        el[0] = '<';
        memset(el + 1, 'n', 30);
        el[31] = '/';
        el[32] = '>';
        el[33] = 0;
    } else {
        strcpy(el, "<e xmlns:p=\"urn:p\"/>");
    }
    CN_TRY(tmp_stream_create(ctx, TMP_REWINDABLE, s));
    CN_TRY(append_str(s, "<r>"));
    for (uint32_t i = 0; i < 1000000; i++) CN_TRY(append_str(s, el));
    CN_TRY(append_str(s, "</r>"));
    return tmp_stream_seal(s);
}

/* One tag with 100,000 attributes of distinct names and, when dup is set, one more attribute with the first name
 * again. */
static cn_status build_attrs(struct run_ctx *ctx, struct tmp_stream *s, bool dup)
{
    CN_TRY(tmp_stream_create(ctx, TMP_REWINDABLE, s));
    CN_TRY(append_str(s, "<a"));
    for (uint32_t i = 0; i < 100000; i++) {
        char at[24];
        int n = snprintf(at, sizeof at, " a%u=\"1\"", i);
        CN_TRY(tmp_stream_append(s, (cn_slice){(const uint8_t *)at, (uint32_t)n}));
    }
    if (dup) CN_TRY(append_str(s, " a0=\"2\""));
    CN_TRY(append_str(s, "/>"));
    return tmp_stream_seal(s);
}

static void many_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct io_xml x;
    struct tmp_stream src = {0};
    struct walk w = {.first_text_ok = true};

    cn_status s = build_siblings(&test->base.ctx, &src, true);
    EXPECT(s == CN_OK);
    if (s == CN_OK) {
        s = walk_stream(test, &x, &src, &w);
        EXPECT(s == CN_OK && w.starts == 1000001 && w.ends == 1000001 && w.done);
        EXPECT(w.temp_peak <= 8);
    }
    tmp_stream_drop(&src);
    src = (struct tmp_stream){0};

    struct walk ns = {.first_text_ok = true};
    s = build_siblings(&test->base.ctx, &src, false);
    EXPECT(s == CN_OK);
    if (s == CN_OK) {
        s = walk_stream(test, &x, &src, &ns);
        EXPECT(s == CN_OK && ns.starts == 1000001 && ns.ends == 1000001 && ns.done);
        EXPECT(ns.temp_peak <= 8);
    }
    tmp_stream_drop(&src);
    src = (struct tmp_stream){0};

    struct walk attrs = {.first_text_ok = true};
    s = build_attrs(&test->base.ctx, &src, false);
    EXPECT(s == CN_OK);
    if (s == CN_OK) {
        s = walk_stream(test, &x, &src, &attrs);
        EXPECT(s == CN_OK && attrs.n_attrs == 100000 && attrs.done);
    }
    tmp_stream_drop(&src);
    src = (struct tmp_stream){0};

    struct walk dup = {.first_text_ok = true};
    s = build_attrs(&test->base.ctx, &src, true);
    EXPECT(s == CN_OK);
    if (s == CN_OK) {
        s = walk_stream(test, &x, &src, &dup);
        EXPECT(s == CN_ERR_IMPORT_CORRUPT && !dup.done);
    }
    tmp_stream_drop(&src);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_xml_long_many)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 256ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, many_body, &test));
    io_test_stop(&test);
}

CN_TEST(u_io_xml_long)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, long_body, &test));
    io_test_stop(&test);
}
