/* The GraphML reader: hand-written documents read as node and edge rows through the reader, the networkx files of
 * gen_graphml.py read to their expected rows, refused documents with their reasons and offsets, and a 3 MB value with
 * 200,000 nodes and 400,000 edges converted forward at no more than ten slabs at once. */
#include <stdlib.h>
#include <string.h>

#include "io_conv.h"
#include "io_read.h"
#include "io_test.h"

#define EXPECT(cond)                                                                                                   \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("  %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                        \
            *failed = 1;                                                                                               \
        }                                                                                                              \
    } while (0)

enum : uint32_t { TEXT_MAX = 1u << 20, PIECE = 777 };
enum : uint64_t { LONG_NODES = 200000, LONG_EDGES = 400000, LONG_BIG = 3u << 20 };
static const char gml_open[] = "<graphml xmlns='http://graphml.graphdrawing.org/xmlns'>";
static uint8_t g_file[IO_TEST_FILE_MAX];
static uint8_t g_expect[IO_TEST_FILE_MAX];
static char g_text[TEXT_MAX];
static char g_doc[8192];

/* A document in memory, given in pieces of at most PIECE bytes, or as a file source of a reader. */
struct mem_src {
    const uint8_t *p;
    uint64_t len;
    uint64_t pos;
};

static cn_status mem_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct mem_src *m = ctx;
    uint64_t left = m->len - m->pos;
    uint32_t give = cap < PIECE ? cap : PIECE;
    *n = left < give ? (uint32_t)left : give;
    memcpy(dst, m->p + m->pos, *n);
    m->pos += *n;
    return CN_OK;
}

static cn_status mem_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct mem_src *m = ctx;
    *n = 0;
    if (off >= m->len) return CN_OK;
    uint64_t left = m->len - off;
    uint32_t give = cap < PIECE ? cap : PIECE;
    *n = left < give ? (uint32_t)left : give;
    memcpy(dst, m->p + off, *n);
    return CN_OK;
}

static cn_status mem_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct mem_src *)ctx)->len;
    return CN_OK;
}

struct fixture {
    struct io_test *test;
    struct exec_ctx ctx;
    mem_slab batch;
};

static bool fixture_open(struct fixture *fix, struct io_test *test)
{
    *fix = (struct fixture){.test = test, .ctx = {.run = test->base.ctx}};
    if (exec_lobs_open(&fix->ctx.lobs, &fix->ctx.run) != CN_OK) return false;
    return mem_slab_get(test->base.ctx.runtime, test->base.ctx.account, &fix->batch) == CN_OK;
}

static void fixture_close(struct fixture *fix)
{
    mem_slab_put(fix->test->base.ctx.runtime, fix->test->base.ctx.account, fix->batch);
    exec_lobs_close(fix->ctx.lobs);
}

/* Rows as the expected files write them: the cells of a row joined by commas, a line end after each row. */
static size_t rows_text(struct exec_batch *batch, char *out, size_t cap, size_t len)
{
    for (uint32_t row = 0; row < batch->rows; row++) {
        for (uint32_t col = 1; col < batch->n_cols; col++) {
            val_ref value;
            exec_cell_get(batch, col, row, &value);
            int n = 0;
            if (value.tag == FMT_TAG_NULL) n = snprintf(out + len, cap - len, "-");
            else if (value.tag == FMT_TAG_TRUE) n = snprintf(out + len, cap - len, "t");
            else if (value.tag == FMT_TAG_FALSE) n = snprintf(out + len, cap - len, "f");
            else if (value.tag == FMT_TAG_INTEGER) n = snprintf(out + len, cap - len, "%lld", (long long)value.u.i);
            else if (value.tag == FMT_TAG_FLOAT) n = snprintf(out + len, cap - len, "%.17g", value.u.f);
            else if (value.tag == FMT_TAG_STRING)
                n = snprintf(out + len, cap - len, "%.*s", (int)value.u.s.len, (const char *)value.u.s.ptr);
            else n = snprintf(out + len, cap - len, "?");
            if (n > 0 && (size_t)n < cap - len) len += (size_t)n;
            if (col + 1 < batch->n_cols && len + 1 < cap) out[len++] = ',';
        }
        if (len + 1 < cap) out[len++] = '\n';
    }
    out[len] = '\0';
    return len;
}

/* A GraphML document read through a reader in format into g_text; the status that ended it. */
static cn_status graphml_read(struct fixture *fix, const struct io_options *options, const uint8_t *text, uint64_t len)
{
    struct mem_src ms = {.p = text, .len = len};
    struct io_source src = {.read = mem_read, .read_at = mem_read_at, .size = mem_size, .ctx = &ms, .ordinal = 3};
    struct io_reader reader;
    size_t used = 0;
    g_text[0] = '\0';
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_GRAPHML, options, &src, nullptr);
    while (status == CN_OK) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        used = rows_text(fix->batch.ptr, g_text, TEXT_MAX, used);
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

static void rows_body(struct io_test *test, struct fixture *fix, int *failed)
{
    static const char doc_a[] =
        "<graphml xmlns='http://graphml.graphdrawing.org/xmlns' xmlns:y='http://www.yworks.com/xml/graphml'>\n"
        "<key id='d0' for='node' attr.name='color' attr.type='string'><default>green</default></key>\n"
        "<key id='d1' for='node' attr.name='size' attr.type='int'/>\n"
        "<key id='d2' for='edge' attr.name='weight' attr.type='double'><default>0.5</default></key>\n"
        "<key id='d3' for='all' attr.name='tag' attr.type='string'/>\n"
        "<key id='d4' for='node' attr.type='boolean'/>\n"
        "<key id='d5' for='node' yfiles.type='nodegraphics'/>\n"
        "<key id='d6' for='graph' attr.name='title'/>\n"
        "<graph id='G' edgedefault='directed'>\n"
        "<data key='d6'>the title</data>\n"
        "<node id='a'><data key='d1'> 42 </data><data key='d0'>red</data><data key='d4'>TRUE</data><data key='d5'>\n"
        "  <y:ShapeNode><y:Geometry/></y:ShapeNode></data></node>\n"
        "<node id='b'><desc>skipped</desc><data key='d3'>x&amp;y</data><port name='p'/></node>\n"
        "<node id='c'/>\n"
        "<node id='d'><data key='d0'>blue</data><graph id='inner' edgedefault='undirected'>"
        "<node id='i1'><data key='d1'>7</data></node><edge source='i1' target='i1'/></graph></node>\n"
        "<edge id='e1' source='a' target='b'><data key='d2'>2.5</data><data key='d3'>t</data></edge>\n"
        "<edge source='b' target='c' directed='false' sourceport='p' targetport='q'/>\n"
        "<edge source='c' target='a'/>\n"
        "</graph>\n"
        "</graphml>\n";
    static const char nodes_a[] = "a,red,42,-,t,-\nb,green,-,x&y,-,-\nc,green,-,-,-,-\nd,blue,-,-,-,-\ni1,green,7,-,-,-\n";
    static const char edges_a[] = "-,i1,i1,-,-,-,0.5,-\ne1,a,b,-,-,-,2.5,t\n-,b,c,f,p,q,0.5,-\n-,c,a,-,-,-,0.5,-\n";
    static const char doc_b[] =
        "<graphml xmlns='http://graphml.graphdrawing.org/xmlns'>\n"
        "<key id='b' for='node' attr.name='flag' attr.type='boolean'/>\n"
        "<key id='f' for='node' attr.name='x' attr.type='float'><default>-1.5E+2</default></key>\n"
        "<key id='s' for='node' attr.name='text'><default>plain</default></key>\n"
        "<key id='n' for='node' attr.name='num' attr.type='long'/>\n"
        "<graph edgedefault='directed'>\n"
        "<node id='p'><data key='b'>False</data><data key='f'>1.25e3</data>"
        "<data key='s'>tab&#9;quote&quot;</data><data key='n'>-0009</data></node>\n"
        "<node id='q'><data key='f'>.5</data><data key='n'>9223372036854775807</data></node>\n"
        "<node id='r'/>\n"
        "</graph>\n"
        "</graphml>\n";
    static const char nodes_b[] = "p,f,1250,tab\tquote\",-9\nq,-,0.5,plain,9223372036854775807\nr,-,-150,plain,-\n";
    struct io_options options = {0};
    struct io_options edges = {.graphml_edges = true};
    CN_CHECK(fixture_open(fix, test));
    EXPECT(graphml_read(fix, &options, (const uint8_t *)doc_a, sizeof doc_a - 1) == CN_OK);
    EXPECT(strcmp(g_text, nodes_a) == 0);
    if (strcmp(g_text, nodes_a) != 0) printf("  nodes: got \"%s\"\n", g_text);
    EXPECT(graphml_read(fix, &edges, (const uint8_t *)doc_a, sizeof doc_a - 1) == CN_OK);
    EXPECT(strcmp(g_text, edges_a) == 0);
    if (strcmp(g_text, edges_a) != 0) printf("  edges: got \"%s\"\n", g_text);
    EXPECT(graphml_read(fix, &options, (const uint8_t *)doc_b, sizeof doc_b - 1) == CN_OK);
    EXPECT(strcmp(g_text, nodes_b) == 0);
    if (strcmp(g_text, nodes_b) != 0) printf("  types: got \"%s\"\n", g_text);
    // A graph with no nodes or edges has no rows.
    static const char empty_graph[] = "<graphml xmlns='http://graphml.graphdrawing.org/xmlns'><graph edgedefault='directed'/></graphml>";
    EXPECT(graphml_read(fix, &options, (const uint8_t *)empty_graph, sizeof empty_graph - 1) == CN_OK);
    EXPECT(g_text[0] == '\0');
    fixture_close(fix);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

static void rows_body_run(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct fixture fix;
    rows_body(test, &fix, failed);
}

CN_TEST(u_io_graphml_rows)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, rows_body_run, &test));
    io_test_stop(&test);
}

/* A key whose only data is on the last of 2,000 nodes: every object names every declared key, so the first row already
 * has the column and the value reads on the last row. */
static void late_body(struct io_test *test, struct fixture *fix, int *failed)
{
    static char doc[1 << 17];
    size_t n = (size_t)snprintf(doc, sizeof doc,
                                "<graphml xmlns='http://graphml.graphdrawing.org/xmlns'>"
                                "<key id='k' for='node' attr.name='first' attr.type='long'/>"
                                "<key id='z' for='node' attr.name='late' attr.type='string'/>"
                                "<graph edgedefault='directed'>");
    for (int i = 1; i <= 2000; i++)
        n += (size_t)snprintf(doc + n, sizeof doc - n, "<node id='n%d'><data key='k'>%d</data>%s</node>", i, i,
                              i == 2000 ? "<data key='z'>last</data>" : "");
    n += (size_t)snprintf(doc + n, sizeof doc - n, "</graph></graphml>");
    EXPECT(n < sizeof doc);
    struct io_options options = {0};
    CN_CHECK(fixture_open(fix, test));
    EXPECT(graphml_read(fix, &options, (const uint8_t *)doc, n) == CN_OK);
    EXPECT(strncmp(g_text, "n1,1,-\n", 7) == 0);
    EXPECT(strstr(g_text, "\nn1999,1999,-\n") != nullptr);
    EXPECT(strstr(g_text, "\nn2000,2000,last\n") != nullptr);
    fixture_close(fix);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

static void late_body_run(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct fixture fix;
    late_body(test, &fix, failed);
}

CN_TEST(u_io_graphml_late_key)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, late_body_run, &test));
    io_test_stop(&test);
}

/* The networkx files: each graph read as nodes and as edges, the rows compared with the files gen_graphml.py wrote. */
static cn_status expect_file(const char *name, uint8_t *dst, uint32_t cap, uint32_t *len)
{
    uint32_t n = io_test_file(name, dst, cap - 1);
    if (n == UINT32_MAX) return CN_ERR_IO;
    dst[n] = 0;
    *len = n;
    return CN_OK;
}

static void networkx_body(struct io_test *test, struct fixture *fix, int *failed)
{
    static const char *const graphs[] = {"graphml_nx_directed", "graphml_nx_undirected"};
    static const char *const kinds[] = {"nodes", "edges"};
    for (uint32_t gi = 0; gi < 2; gi++) {
        char name[96];
        snprintf(name, sizeof name, "%s.graphml", graphs[gi]);
        uint32_t size = io_test_file(name, g_file, sizeof g_file);
        EXPECT(size != UINT32_MAX);
        if (size == UINT32_MAX) continue;
        for (uint32_t ki = 0; ki < 2; ki++) {
            struct io_options options = {.graphml_edges = ki == 1};
            snprintf(name, sizeof name, "%s.%s.rows", graphs[gi], kinds[ki]);
            uint32_t want = 0;
            EXPECT(expect_file(name, g_expect, sizeof g_expect, &want) == CN_OK);
            cn_status status = graphml_read(fix, &options, g_file, size);
            bool same = status == CN_OK && strcmp(g_text, (const char *)g_expect) == 0;
            if (!same) printf("  %s %s: status %u, %zu bytes read, %u expected\n", graphs[gi], kinds[ki],
                              (unsigned)status, strlen(g_text), want);
            EXPECT(same);
        }
    }
    EXPECT(tmp_test_balanced(&test->base, 0));
}

static void networkx_body_run(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct fixture fix;
    CN_CHECK(fixture_open(&fix, test));
    networkx_body(test, &fix, failed);
    fixture_close(&fix);
}

CN_TEST(u_io_graphml_networkx)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, networkx_body_run, &test));
    io_test_stop(&test);
}

/* A refused document: keys and body inside one directed graph, or raw; marker finds the offset it is refused at. */
struct refusal {
    const char *keys;
    const char *body;
    const char *raw;
    const char *marker;
    const char *reason;
    cn_status status;
    bool edges;
};

static cn_status convert(struct io_test *test, const char *doc, bool edges, struct io_conv_error *err)
{
    struct mem_src ms = {.p = (const uint8_t *)doc, .len = strlen(doc)};
    struct io_conv_in in = {.read = mem_read, .ctx = &ms};
    struct io_options options = {0};
    struct tmp_stream out = {0};
    *err = (struct io_conv_error){0};
    cn_status status = tmp_stream_create(&test->base.ctx, TMP_REWINDABLE, &out);
    if (status == CN_OK) status = io_conv_graphml(&test->base.ctx, &options, edges, &in, &out, err);
    tmp_stream_drop(&out);
    return status;
}

static void errors_body(struct io_test *test, int *failed)
{
    static const struct refusal cases[] = {
        {"", "<node/>", nullptr, "<node/>", "a node without an id", CN_ERR_IMPORT_CORRUPT, false},
        {"", "<edge target='b'/>", nullptr, "<edge target", "an edge without a source", CN_ERR_IMPORT_CORRUPT, false},
        {"", "<edge source='a'/>", nullptr, "<edge source", "an edge without a target", CN_ERR_IMPORT_CORRUPT, false},
        {"", "<node id='a'><data key='zz'>1</data></node>", nullptr, "<data key='zz'>", "a data key that is not declared",
         CN_ERR_IMPORT_CORRUPT, false},
        {"", "<node id='a'><data>1</data></node>", nullptr, "<data>", "a data element without its key",
         CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node'/><key id='k' for='edge'/>", "", nullptr, "<key id='k' for='edge'/>",
         "a key id declared twice", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='edge'/>", "<node id='a'><data key='k'>1</data></node>", nullptr, "<data key='k'>",
         "data for a key declared for the other kind", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node'/>", "<node id='a'><data key='k'>text<x/>more</data></node>", nullptr,
         "<data key='k'>text", "mixed element content in a data element", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.type='boolean'/>", "<node id='a'><data key='k'>yes</data></node>", nullptr,
         "<data key='k'>yes", "a GraphML boolean that is not true or false", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.type='int'/>", "<node id='a'><data key='k'>9223372036854775808</data></node>",
         nullptr, "<data key='k'>9223", "a GraphML integer out of the 64-bit range", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.type='long'/>", "<node id='a'><data key='k'>1.5</data></node>", nullptr,
         "<data key='k'>1.5", "a GraphML int or long that is not an integer", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.type='float'/>", "<node id='a'><data key='k'>NaN</data></node>", nullptr,
         "<data key='k'>NaN", "a GraphML float the JSON form cannot hold", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.type='double'/>", "<node id='a'><data key='k'>-INF</data></node>", nullptr,
         "<data key='k'>-INF", "a GraphML float the JSON form cannot hold", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.type='double'/>", "<node id='a'><data key='k'>1,5</data></node>", nullptr,
         "<data key='k'>1,5", "a GraphML float that is not a decimal number", CN_ERR_IMPORT_CORRUPT, false},
        {"", "<hyperedge><endpoint node='a'/></hyperedge>", nullptr, "<hyperedge>",
         "a GraphML hyperedge has no relationship form", CN_ERR_UNSUPPORTED, false},
        {"<key id='k' for='node' attr.type='date'/>", "", nullptr, "<key id='k' for='node' attr.type='date'/>",
         "a key attr.type that GraphML does not know", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='port'/>", "", nullptr, "<key id='k' for='port'/>", "a key for an unknown element kind",
         CN_ERR_IMPORT_CORRUPT, false},
        {"<key for='node'/>", "", nullptr, "<key for='node'/>", "a key without an id", CN_ERR_IMPORT_CORRUPT, false},
        {"", "<node id='a'/></graph><key id='late' for='node'/><graph edgedefault='directed'>", nullptr,
         "<key id='late'", "a key declared after the graph", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node'/>", "<node id='a'><data key='k'>1</data><data key='k'>2</data></node>", nullptr,
         "<data key='k'>2", "a key given twice on one element", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.name='x'/><key id='j' for='node' attr.name='x'/>", "", nullptr,
         "<key id='j'", "two keys with one attribute name", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.name='id'/>", "", nullptr, "<key id='k'", "a key named id collides with the node id",
         CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node' attr.type='int'><default>x</default></key>", "", nullptr, "<default>x",
         "a GraphML int or long that is not an integer", CN_ERR_IMPORT_CORRUPT, false},
        {"<key id='k' for='node'><default>a</default><default>b</default></key>", "", nullptr, "<default>b",
         "a key with two defaults", CN_ERR_IMPORT_CORRUPT, false},
        {"", "<edge source='a' target='b' directed='maybe'/>", nullptr, "<edge source='a' target='b' directed='maybe'",
         "a GraphML boolean that is not true or false", CN_ERR_IMPORT_CORRUPT, true},
        {"", "<foo/>", nullptr, "<foo/>", "an element that GraphML does not allow here", CN_ERR_IMPORT_CORRUPT, false},
        {nullptr, nullptr, "<gml xmlns='http://graphml.graphdrawing.org/xmlns'/>", "<gml",
         "the root element is not a GraphML graphml element", CN_ERR_IMPORT_CORRUPT, false},
        {nullptr, nullptr, "<graphml xmlns='http://graphml.graphdrawing.org/xmlns'><graph edgedefault='sideways'/></graphml>",
         "<graph edgedefault='sideways'/>", "an edgedefault that is not directed or undirected", CN_ERR_IMPORT_CORRUPT,
         false},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const struct refusal *c = &cases[i];
        if (c->raw != nullptr) snprintf(g_doc, sizeof g_doc, "%s", c->raw);
        else snprintf(g_doc, sizeof g_doc, "%s%s<graph edgedefault='directed'>%s</graph></graphml>", gml_open, c->keys, c->body);
        const char *at = strstr(g_doc, c->marker);
        EXPECT(at != nullptr);
        if (at == nullptr) continue;
        struct io_conv_error err;
        cn_status status = convert(test, g_doc, c->edges, &err);
        bool same = status == c->status && err.reason != nullptr && strcmp(err.reason, c->reason) == 0 &&
                    err.offset == (uint64_t)(at - g_doc);
        if (!same) {
            printf("  case %u: status %u reason \"%s\" offset %llu, want status %u \"%s\" at %ld\n", i,
                   (unsigned)status, err.reason != nullptr ? err.reason : "", (unsigned long long)err.offset,
                   (unsigned)c->status, c->reason, (long)(at - g_doc));
        }
        EXPECT(same);
        EXPECT(tmp_test_balanced(&test->base, 0));
    }
    // A valid document converts with no error, in both modes.
    snprintf(g_doc, sizeof g_doc, "%s<key id='k' for='node'/><graph edgedefault='directed'><node id='a'/></graph></graphml>", gml_open);
    struct io_conv_error err = {0};
    EXPECT(convert(test, g_doc, false, &err) == CN_OK && err.reason == nullptr);
    EXPECT(convert(test, g_doc, true, &err) == CN_OK && err.reason == nullptr);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

static void errors_body_run(void *arg, uint32_t, int *failed)
{
    errors_body(arg, failed);
}

CN_TEST(u_io_graphml_errors)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, errors_body_run, &test));
    io_test_stop(&test);
}

/* 200,000 nodes and 400,000 edges, the first node holding a 3 MB value, written in pieces as the converter asks. */
struct gen {
    uint64_t stage;
    uint64_t i;
    uint64_t rep;
    uint64_t peak;
    struct tmp_test *base;
    uint32_t base_slabs;
    uint32_t len;
    uint32_t pos;
    uint8_t buf[8192];
};

enum : uint64_t { G_HEAD, G_BIG_OPEN, G_BIG, G_NODES, G_EDGES, G_TAIL, G_DONE };

static void gen_put(struct gen *g, const char *s)
{
    size_t n = strlen(s);
    memcpy(g->buf + g->len, s, n);
    g->len += (uint32_t)n;
}

static void gen_fill(struct gen *g)
{
    const uint32_t room_end = (uint32_t)sizeof g->buf - 512;
    g->len = g->pos = 0;
    char line[256];
    while (g->len < room_end && g->stage != G_DONE) {
        switch (g->stage) {
        case G_HEAD:
            gen_put(g, gml_open);
            gen_put(g, "<key id='d0' for='node' attr.name='name' attr.type='string'/>");
            gen_put(g, "<key id='d1' for='node' attr.name='big'/>");
            gen_put(g, "<key id='d2' for='edge' attr.name='w' attr.type='long'/><graph edgedefault='directed'>\n");
            g->stage = G_BIG_OPEN;
            break;
        case G_BIG_OPEN:
            gen_put(g, "<node id='n0'><data key='d1'>");
            g->rep = LONG_BIG;
            g->stage = G_BIG;
            break;
        case G_BIG: {
            uint64_t room = room_end - g->len;
            uint64_t n = g->rep < room ? g->rep : room;
            memset(g->buf + g->len, 'x', n);
            g->len += (uint32_t)n;
            g->rep -= n;
            if (g->rep == 0) {
                gen_put(g, "</data></node>\n");
                g->stage = G_NODES;
                g->i = 1;
            }
            break;
        }
        case G_NODES:
            if (g->i == LONG_NODES) {
                g->stage = G_EDGES;
                g->i = 0;
                break;
            }
            snprintf(line, sizeof line, "<node id='n%llu'><data key='d0'>name%llu</data></node>\n",
                     (unsigned long long)g->i, (unsigned long long)g->i);
            gen_put(g, line);
            g->i++;
            break;
        case G_EDGES:
            if (g->i == LONG_EDGES) {
                g->stage = G_TAIL;
                break;
            }
            snprintf(line, sizeof line, "<edge source='n%llu' target='n%llu'><data key='d2'>%llu</data></edge>\n",
                     (unsigned long long)(g->i % LONG_NODES), (unsigned long long)((g->i * 7 + 3) % LONG_NODES),
                     (unsigned long long)g->i);
            gen_put(g, line);
            g->i++;
            break;
        case G_TAIL:
            gen_put(g, "</graph></graphml>\n");
            g->stage = G_DONE;
            break;
        default: break;
        }
    }
}

static cn_status gen_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    struct gen *g = ctx;
    uint32_t slabs = tmp_test_slabs(g->base) - g->base_slabs;
    if (slabs > g->peak) g->peak = slabs;
    *got = 0;
    while (g->pos == g->len) {
        if (g->stage == G_DONE) return CN_OK;
        gen_fill(g);
    }
    uint32_t n = g->len - g->pos < cap ? g->len - g->pos : cap;
    memcpy(dst, g->buf + g->pos, n);
    g->pos += n;
    *got = n;
    return CN_OK;
}

/* The rows of a converted stream: the count of lines, the x bytes of the first line, and the last line's tail. */
struct scan {
    uint64_t lines;
    uint64_t first_x;
    uint64_t first_len;
    char cur[256];
    uint64_t cur_len;
    char last[257]; /* the last line's first 256 bytes, NUL-terminated */
};

static void scan_stream(struct tmp_stream *out, struct scan *sc)
{
    struct tmp_reader r = {0};
    static uint8_t buf[4096];
    if (tmp_reader_open(out, &r) != CN_OK) return;
    for (;;) {
        uint32_t n = 0;
        if (tmp_stream_read(&r, buf, sizeof buf, &n) != CN_OK || n == 0) break;
        for (uint32_t i = 0; i < n; i++) {
            if (buf[i] != '\n') {
                if (sc->lines == 0 && buf[i] == 'x') sc->first_x++;
                if (sc->cur_len < sizeof sc->cur) sc->cur[sc->cur_len] = (char)buf[i];
                sc->cur_len++;
                continue;
            }
            sc->lines++;
            if (sc->lines == 1) sc->first_len = sc->cur_len;
            uint64_t kept = sc->cur_len < sizeof sc->cur ? sc->cur_len : sizeof sc->cur;
            memcpy(sc->last, sc->cur, kept);
            sc->last[kept] = '\0';
            sc->cur_len = 0;
        }
    }
    tmp_reader_close(&r);
}

static void long_body(struct io_test *test, int *failed)
{
    static struct scan nodes, edges;
    memset(&nodes, 0, sizeof nodes);
    memset(&edges, 0, sizeof edges);
    for (uint32_t pass = 0; pass < 2; pass++) {
        static struct gen g;
        memset(&g, 0, sizeof g);
        g.base = &test->base;
        g.base_slabs = tmp_test_slabs(&test->base);
        struct io_conv_in in = {.read = gen_read, .ctx = &g};
        struct io_conv_error err = {0};
        struct io_options options = {0};
        struct tmp_stream out = {0};
        EXPECT(tmp_stream_create(&test->base.ctx, TMP_REWINDABLE, &out) == CN_OK);
        cn_status status = io_conv_graphml(&test->base.ctx, &options, pass == 1, &in, &out, &err);
        EXPECT(status == CN_OK);
        if (status != CN_OK) printf("  pass %u: status %u %s at %llu\n", pass, (unsigned)status,
                                    err.reason != nullptr ? err.reason : "", (unsigned long long)err.offset);
        EXPECT(tmp_stream_seal(&out) == CN_OK);
        EXPECT(g.peak <= 10);
        if (g.peak > 10) printf("  pass %u: %llu slabs at once\n", pass, (unsigned long long)g.peak);
        scan_stream(&out, pass == 0 ? &nodes : &edges);
        tmp_stream_drop(&out);
    }
    EXPECT(nodes.lines == LONG_NODES);
    EXPECT(nodes.first_len >= LONG_BIG && nodes.first_x == LONG_BIG);
    EXPECT(edges.lines == LONG_EDGES);
    EXPECT(strstr(edges.last, "\"w\":399999}") != nullptr);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

static void long_body_run(void *arg, uint32_t, int *failed)
{
    long_body(arg, failed);
}

CN_TEST(u_io_graphml_long)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, long_body_run, &test));
    io_test_stop(&test);
}
