/* u_exec_lang_sparql_*: SPARQL 1.1 statements compiled by lang, planned by opt and run by exec over the store double.
 * The default graph holds ten quads and the named graph e:g1 holds three. Terms are IRIs and plain strings. The
 * dictionary of the double takes no integers or language-tagged literals, so the ages are the plain strings '30' and
 * '25', and the integer and language-tag cases use constants in the query. */
#include "cn_test.h"
#include "exec_test.h"
#include "lang.h"
#include "opt.h"
#include "store_double.h"

#include <stdlib.h>

enum : uint64_t { GRAPH = 1 }; /* the statement's bound graph, which the optimizer environment names too */
enum : uint32_t { ROWS_MAX = 64 };

#define RDF_TYPE "http://www.w3.org/1999/02/22-rdf-syntax-ns#type"

struct statement {
    const char *text;
    const char *rows; /* in sorted order, unless ordered */
    bool ordered;
    cn_status status; /* the error the statement ends with */
};

static struct exec_test fixture;
static uint8_t fake_txn;
static const struct statement *statements;
static uint32_t n_statements;

static plan_ref last_plan; /* the physical plan of the last statement that reached exec, shown when it fails */

static cn_status plan_row(void *, const struct plan_explain_row *row)
{
    printf("  %*s%.*s\n", (int)(2 * row->depth), "", (int)row->op_name.len, (const char *)row->op_name.ptr);
    return CN_OK;
}

struct cell_sink {
    struct val_sink base;
    char *out;
    size_t cap, len;
};

static cn_status cell_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct cell_sink *cell = (struct cell_sink *)(void *)sink;
    if (n > cell->cap - cell->len) return CN_ERR_ARGUMENT;
    memcpy(cell->out + cell->len, bytes, n);
    cell->len += n;
    return CN_OK;
}

/* One value as text: an IRI in angle brackets, an unbound or null value as -, and anything else as val_text writes
 * it. */
static void cell_text(const val_ref *v, char *out, size_t cap, size_t *len)
{
    if (v->tag == FMT_TAG_IRI) {
        exec_test_put(out, cap, len, "<%.*s>", (int)v->u.s.len, (const char *)v->u.s.ptr);
        return;
    }
    if (v->tag == FMT_TAG_UNBOUND || v->tag == FMT_TAG_NULL) {
        exec_test_put(out, cap, len, "-");
        return;
    }
    struct cell_sink cell = {{cell_write}, out, cap, *len};
    if (val_text(v, VAL_TEXT_PLAIN, &cell.base) == CN_OK)
        *len = cell.len;
    else
        exec_test_put(out, cap, len, "?%u", v->tag);
}

/* The rows of one batch, as cells delimited by ',' and rows delimited by ';'; a row with no columns is a lone ';'. */
static void batch_text(struct exec_ctx *ctx, const struct exec_batch *b, char *out, size_t cap, size_t *len)
{
    for (uint32_t row = 0; row < b->rows; row++) {
        if (b->n_cols == 0) exec_test_put(out, cap, len, ";");
        for (uint32_t col = 0; col < b->n_cols; col++) {
            uint8_t buf[FMT_INLINE_VALUE_MAX];
            val_ref v;
            if (exec_cell_read(ctx, b, col, row, buf, &v) != CN_OK) v = (val_ref){.tag = FMT_TAG_LOB_REF};
            cell_text(&v, out, cap, len);
            exec_test_put(out, cap, len, col + 1 == b->n_cols ? ";" : ",");
        }
    }
}

/* Runs the plan to its end and gives the rows as text. exec_test_rows renders IRIs by tag number, so this function
 * renders them itself. */
static cn_status plan_rows(struct exec_test *t, plan_ref root, char *out, size_t cap)
{
    struct exec_stmt stmt;
    size_t len = 0;
    out[0] = 0;
    cn_status status = exec_stmt_open(&stmt, &t->ctx, root, 40);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        batch_text(&t->ctx, slab.ptr, out, cap, &len);
        exec_batch_unref(t->ctx.lobs, slab.ptr);
        mem_slab_put(t->ctx.run.runtime, t->ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

/* Compiles text, plans it and runs it, with the rows as text in out. */
static cn_status query(const char *text, char *out, size_t cap)
{
    static struct lang_compile compile; // larger than a test frame may be
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    bool done = false;
    out[0] = 0;
    cn_status status = lang_compile_open(&compile, &fixture.ctx, CN_LANG_SPARQL, &src, nullptr);
    while (status == CN_OK && !done) {
        status = lang_compile_step(&compile, &done);
        plan_arena_unpin_all(&fixture.arena);
    }
    plan_ref logical = status == CN_OK ? lang_compile_result(&compile) : 0;
    lang_compile_close(&compile);
    CN_TRY(status);
    static const struct opt_costs costs = {100, 3221.225472, 2147.483648, 0.05, 0.2};
    struct opt opt = {0};
    struct opt_env env = {.txn = fixture.ctx.txn, .run = &fixture.ctx.run, .graph = GRAPH, .costs = &costs};
    status = opt_open(&opt, &fixture.arena, logical, &env);
    for (done = false; status == CN_OK && !done;) {
        status = opt_step(&opt, &done);
        plan_arena_unpin_all(&fixture.arena);
    }
    plan_ref physical = status == CN_OK ? opt_result(&opt) : 0;
    opt_close(&opt);
    CN_TRY(status);
    last_plan = physical;
    return plan_rows(&fixture, physical, out, cap);
}

static int row_cmp(const void *lhs, const void *rhs)
{
    return strcmp(*(const char *const *)lhs, *(const char *const *)rhs);
}

/* Sorts the rows of text (each ending in ';'), so a case doesn't depend on the order in which the plan provides
 * them. */
static void rows_sort(char *text)
{
    static char sorted[1u << 12];
    char *row[ROWS_MAX] = {nullptr};
    uint32_t n = 0;
    size_t len = strlen(text), used = 0;
    if (len >= sizeof sorted) return;
    sorted[0] = 0;
    for (char *start = text, *end = strchr(text, ';'); end != nullptr && n < ROWS_MAX; end = strchr(start, ';')) {
        *end = 0;
        row[n++] = start;
        start = end + 1;
    }
    qsort((void *)row, n, sizeof row[0], row_cmp);
    for (uint32_t i = 0; i < n; i++) used += (size_t)snprintf(sorted + used, sizeof sorted - used, "%s;", row[i]);
    memcpy(text, sorted, len + 1);
}

/* The default graph is ten quads. The named graph e:g1 is three. Ages are plain strings: the double holds no
 * integers. */
static void load_dataset(void)
{
    const uint64_t ann = sd_term_add(FMT_TAG_IRI, "e:Ann");
    const uint64_t bob = sd_term_add(FMT_TAG_IRI, "e:Bob");
    const uint64_t cid = sd_term_add(FMT_TAG_IRI, "e:Cid");
    const uint64_t dan = sd_term_add(FMT_TAG_IRI, "e:Dan");
    const uint64_t person = sd_term_add(FMT_TAG_IRI, "e:Person");
    const uint64_t rdf_type = sd_term_add(FMT_TAG_IRI, RDF_TYPE);
    const uint64_t knows = sd_term_add(FMT_TAG_IRI, "e:knows");
    const uint64_t likes = sd_term_add(FMT_TAG_IRI, "e:likes");
    const uint64_t name = sd_term_add(FMT_TAG_IRI, "e:name");
    const uint64_t age = sd_term_add(FMT_TAG_IRI, "e:age");
    const uint64_t g1 = sd_term_add(FMT_TAG_IRI, "e:g1");
    const uint64_t s_ann = sd_term_add(FMT_TAG_STRING, "Ann");
    const uint64_t s_bob = sd_term_add(FMT_TAG_STRING, "Bob");
    const uint64_t s_cid = sd_term_add(FMT_TAG_STRING, "Cid");
    const uint64_t s_dan = sd_term_add(FMT_TAG_STRING, "Dan");
    const uint64_t s_30 = sd_term_add(FMT_TAG_STRING, "30");
    const uint64_t s_25 = sd_term_add(FMT_TAG_STRING, "25");
    sd_quad_add(GRAPH, ann, rdf_type, person, 0);
    sd_quad_add(GRAPH, bob, rdf_type, person, 0);
    sd_quad_add(GRAPH, cid, rdf_type, person, 0);
    sd_quad_add(GRAPH, ann, knows, bob, 0);
    sd_quad_add(GRAPH, bob, knows, cid, 0);
    sd_quad_add(GRAPH, ann, name, s_ann, 0);
    sd_quad_add(GRAPH, bob, name, s_bob, 0);
    sd_quad_add(GRAPH, cid, name, s_cid, 0);
    sd_quad_add(GRAPH, ann, age, s_30, 0);
    sd_quad_add(GRAPH, bob, age, s_25, 0);
    sd_quad_add(GRAPH, ann, likes, cid, g1);
    sd_quad_add(GRAPH, dan, knows, ann, g1);
    sd_quad_add(GRAPH, dan, name, s_dan, g1);
}

static void statements_body(void *, uint32_t, int *failed)
{
    static char got[1u << 12];
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    load_dataset();
    for (uint32_t i = 0; i < n_statements; i++) {
        fixture.base.error.message[0] = 0;
        last_plan = 0;
        cn_status status = query(statements[i].text, got, sizeof got);
        if (!statements[i].ordered) rows_sort(got);
        if (status == statements[i].status && strcmp(got, statements[i].rows) == 0) continue;
        printf("  %s\n  status %u %s\n  rows %s\n  want %s\n", statements[i].text, status, fixture.base.error.message,
               got, statements[i].rows);
        if (last_plan != 0) (void)plan_explain(&fixture.arena, last_plan, 0, plan_row, nullptr);
        *failed = 1; // every statement reports
    }
    CN_CHECK(exec_test_close(&fixture));
}

static bool statements_run(const struct statement *list, uint32_t n)
{
    statements = list;
    n_statements = n;
    if (exec_test_start(&fixture, 0) != CN_OK) return false;
    bool ok = exec_test_run(&fixture, statements_body);
    exec_test_stop(&fixture);
    sd_reset();
    return ok;
}

/* A statement with its rows in any order, its rows in the order given, or the error it ends with. */
#define S(text, rows)   {text, rows, false, CN_OK}
#define O(text, rows)   {text, rows, true, CN_OK}
#define E(text, status) {text, "", false, status}
#define RUN(list)       CN_CHECK(statements_run(list, sizeof list / sizeof list[0]))

/* Basic graph patterns over the default graph alone, with a constant or a repeated variable. */
CN_TEST(u_exec_lang_sparql_bgp)
{
    static const struct statement list[] = {
        S("SELECT ?s ?o WHERE { ?s <e:knows> ?o }", "<e:Ann>,<e:Bob>;<e:Bob>,<e:Cid>;"),
        S("SELECT ?p ?o WHERE { <e:Ann> ?p ?o }",
          "<e:age>,30;<e:knows>,<e:Bob>;<e:name>,Ann;<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>,<e:Person>;"),
        S("SELECT ?s WHERE { ?s a <e:Person> }", "<e:Ann>;<e:Bob>;<e:Cid>;"),
        S("SELECT ?n WHERE { ?p <e:name> ?n . ?p <e:age> ?a }", "Ann;Bob;"),
        S("SELECT ?x ?y WHERE { ?x <e:knows> ?y . ?y <e:knows> ?z }", "<e:Ann>,<e:Bob>;"),
        S("SELECT * WHERE { ?s <e:knows> ?o }", "<e:Ann>,<e:Bob>;<e:Bob>,<e:Cid>;"),
        S("SELECT * WHERE { <e:Ann> <e:knows> <e:Bob> }", ";"),
        S("SELECT * WHERE { <e:Ann> <e:knows> <e:Cid> }", ""),
        S("SELECT * WHERE { SERVICE SILENT <e:s> { ?x ?p ?o } }", ";"),
        S("SELECT * WHERE { }", ";"),
        S("SELECT ?s WHERE { ?s <e:name> 'Bob' }", "<e:Bob>;"),
        S("SELECT ?s WHERE { ?s <e:name> 'Nobody' }", ""),
        S("SELECT ?s WHERE { ?s <e:name> 'Dan' }", ""),
        S("SELECT ?x ?y WHERE { ?x <e:knows> ?x }", ""),
        S("SELECT ?s ?o FROM <e:g1> WHERE { ?s <e:knows> ?o }", "<e:Dan>,<e:Ann>;"),
    };
    RUN(list);
}

/* FILTER with comparisons, string functions, EXISTS, and IN. */
CN_TEST(u_exec_lang_sparql_filter)
{
    static const struct statement list[] = {
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (IF(?v,1,2) AS ?i) "
          "{ BIND('abc'^^xsd:integer AS ?v) FILTER(!?v && ('a' || 0)) }",
          "2;"),
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (?a=?b AS ?eq) (STR(?a-?b) AS ?diff) "
          "{ BIND('2020-01-01+14:00'^^xsd:date AS ?a) BIND('2019-12-31-10:00'^^xsd:date AS ?b) }",
          "true,PT0S;"),
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (STR(xsd:date(?a)-?b) AS ?diff) "
          "{ BIND(xsd:date('2020-01-02Z') AS ?a) BIND(xsd:date('2020-01-01+01:30') AS ?b) }",
          "P1DT1H30M;"),
        S("SELECT ?n WHERE { ?p <e:name> ?n FILTER (?n != 'Bob') }", "Ann;Cid;"),
        S("SELECT ?p WHERE { ?p <e:name> ?n FILTER STRSTARTS(?n, 'C') }", "<e:Cid>;"),
        S("SELECT ?p WHERE { ?p <e:age> ?a FILTER (?a > '26') }", "<e:Ann>;"),
        S("SELECT ?p WHERE { ?p <e:name> ?n FILTER NOT EXISTS { ?p <e:knows> ?q } }", "<e:Cid>;"),
        S("SELECT ?p WHERE { ?p <e:name> ?n FILTER EXISTS { ?p <e:knows> ?q } }", "<e:Ann>;<e:Bob>;"),
        S("SELECT ?n WHERE { ?p <e:name> ?n FILTER (STRLEN(?n) = 3 && isLiteral(?n)) }", "Ann;Bob;Cid;"),
        S("SELECT ?p WHERE { ?p <e:name> ?n FILTER (?n IN ('Ann', 'Cid')) }", "<e:Ann>;<e:Cid>;"),
        /* A filter of the EXISTS group sees the outer variables (8.3.3 of the specification). */
        S("SELECT ?x { VALUES (?x ?n) { (1 1) (2 3.0) } FILTER NOT EXISTS { VALUES (?x ?m) { (1 1.0) (1 2) (2 4) } "
          "FILTER (?n = ?m) } }",
          "2;"),
        S("SELECT ?n { VALUES ?n { 1 2 } FILTER EXISTS { FILTER (?n = 2) } }", "2;"),
        /* A variable that is bound nowhere is unbound in each part of the EXISTS group. */
        S("SELECT ?n { VALUES ?n { 1 2 } FILTER EXISTS { BIND (?u AS ?b) { FILTER (!BOUND(?u)) } "
          "FILTER (!BOUND(?u) && !BOUND(?b) && NOT EXISTS { FILTER BOUND(?u) }) } }",
          "1;2;"),
        S("SELECT ?n { VALUES ?n { 1 2 } FILTER EXISTS { VALUES ?m { 2 } BIND (?m AS ?n) } }", "2;"),
        S("SELECT ?n { VALUES ?n { 1 2 } FILTER EXISTS { VALUES ?n { 1 2 } FILTER EXISTS { "
          "VALUES (?n ?k) { (2 1) } } } }",
          "2;"),
        /* IN is = on each item: true for an equal one, or else an error if one is an error. */
        S("SELECT (2 IN (1 / 0, 2) AS ?a) (2 NOT IN (1 / 0, 2) AS ?b) (3 IN (1 / 0, 2) AS ?c) (3 IN (?u, 2) AS ?d) "
          "(3 NOT IN (1, 2) AS ?e) (3 IN () AS ?f) {}",
          "true,false,-,-,true,false;"),
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT ('01'^^xsd:integer IN (1) AS ?a) "
          "(1 IN ('1'^^xsd:float) AS ?b) {}",
          "true,true;"),
        S("SELECT ?p WHERE { ?p <e:name> ?n FILTER (?n = 'Ann' || ?n = 'Dan') }", "<e:Ann>;"),
        S("SELECT ?p WHERE { ?p <e:name> ?n FILTER (STR(?p) = 'e:Ann') }", "<e:Ann>;"),
        S("SELECT ?x WHERE { VALUES ?x { 1 2 3 } FILTER (?x > 1) }", "2;3;"),
        S("SELECT ?x WHERE { VALUES ?x { 1 2 3 } FILTER (?x > 1 && ?x < 3) }", "2;"),
    };
    RUN(list);
}

/* OPTIONAL with and without a filter inside, its unbound values, and the joins that fail inside it. */
CN_TEST(u_exec_lang_sparql_optional)
{
    static const struct statement list[] = {
        S("SELECT ?p ?a WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } }", "<e:Ann>,30;<e:Bob>,25;<e:Cid>,-;"),
        S("SELECT ?p ?n WHERE { ?p a <e:Person> OPTIONAL { ?p <e:name> ?n FILTER (?n = 'Bob') } }",
          "<e:Ann>,-;<e:Bob>,Bob;<e:Cid>,-;"),
        S("SELECT ?p ?x WHERE { ?p a <e:Person> OPTIONAL { ?p <e:likes> ?x } }", "<e:Ann>,-;<e:Bob>,-;<e:Cid>,-;"),
        S("SELECT ?p ?q WHERE { ?p a <e:Person> OPTIONAL { ?p <e:knows> ?q . ?q <e:name> 'Cid' } }",
          "<e:Ann>,-;<e:Bob>,<e:Cid>;<e:Cid>,-;"),
        S("SELECT ?p ?a ?n WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } OPTIONAL { ?p <e:knows> ?n } }",
          "<e:Ann>,30,<e:Bob>;<e:Bob>,25,<e:Cid>;<e:Cid>,-,-;"),
        S("SELECT ?p (BOUND(?a) AS ?b) WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } }",
          "<e:Ann>,true;<e:Bob>,true;<e:Cid>,false;"),
        S("SELECT ?p (!BOUND(?a) AS ?b) WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } }",
          "<e:Ann>,false;<e:Bob>,false;<e:Cid>,true;"),
        S("SELECT ?p (COALESCE(?a, 'none') AS ?x) WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } }",
          "<e:Ann>,30;<e:Bob>,25;<e:Cid>,none;"),
        /* An unmatched OPTIONAL means ?a is unbound: comparing with it is an error; a FILTER drops it and a projection
         * leaves ?a unbound. */
        S("SELECT ?p WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } FILTER (?a > '26') }", "<e:Ann>;"),
        S("SELECT ?p WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } FILTER (?a = ?a) }", "<e:Ann>;<e:Bob>;"),
        S("SELECT ?p (?a = 'x' AS ?t) WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } }",
          "<e:Ann>,false;<e:Bob>,false;<e:Cid>,-;"),
        S("SELECT ?p ?a WHERE { ?p a <e:Person> OPTIONAL { { ?p <e:age> ?a } FILTER (?a > '26') } }",
          "<e:Ann>,30;<e:Bob>,-;<e:Cid>,-;"),
    };
    RUN(list);
}

/* BIND of an expression over a variable, of a constant, and of a variable that a FILTER then reads. */
CN_TEST(u_exec_lang_sparql_bind)
{
    static const struct statement list[] = {
        S("SELECT ?u WHERE { ?p <e:name> ?n BIND (UCASE(?n) AS ?u) }", "ANN;BOB;CID;"),
        S("SELECT ?x WHERE { BIND (1 + 2 AS ?x) }", "3;"),
        S("SELECT ?p ?k WHERE { ?p a <e:Person> BIND (<e:Ann> AS ?k) FILTER (?p = ?k) }", "<e:Ann>,<e:Ann>;"),
        S("SELECT ?z WHERE { BIND ('a' AS ?z) }", "a;"),
        /* 1 / 0 in BIND leaves the variable unbound ("-"), and COALESCE takes its alternative. */
        S("SELECT ?e WHERE { BIND (1 / 0 AS ?e) }", "-;"),
        S("SELECT (1.0 / 0.0 AS ?e) WHERE {}", "-;"),
        S("SELECT (COALESCE(1.0 / 0, 'err') AS ?x) WHERE {}", "err;"),
        S("SELECT (COALESCE(?u, 'err') AS ?x) WHERE { BIND (1 / 0 AS ?u) }", "err;"),
    };
    RUN(list);
}

/* CONSTRUCT over the knows edges of the default graph (one triple per edge), and DESCRIBE of Cid, which gives its
 * triples in the default graph (its type and its name, as the named graph is not read). Rows come back as subject,
 * predicate, object. */
CN_TEST(u_exec_lang_sparql_construct)
{
    static const struct statement list[] = {
        S("CONSTRUCT { ?s <e:friend> ?o } WHERE { ?s <e:knows> ?o }",
          "<e:Ann>,<e:friend>,<e:Bob>;<e:Bob>,<e:friend>,<e:Cid>;"),
        S("DESCRIBE <e:Cid>",
          "<e:Cid>,<e:name>,Cid;<e:Cid>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>,<e:Person>;"),
        S("DESCRIBE * WHERE { <e:Ann> <e:knows> <e:Bob> }", ""),
        S("DESCRIBE * WHERE { ?p <e:name> 'Cid' }",
          "<e:Cid>,<e:name>,Cid;<e:Cid>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>,<e:Person>;"),
        /* A CONSTRUCT result is a set (a single triple coming from three solutions). */
        S("CONSTRUCT { <e:x> a <e:Person> } WHERE { ?p a <e:Person> }",
          "<e:x>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>,<e:Person>;"),
        /* GROUP BY and HAVING choose the solutions of every query form. */
        S("CONSTRUCT { ?s <e:few> ?s } WHERE { ?s ?p ?o } GROUP BY ?s HAVING (COUNT(*) < 3)",
          "<e:Cid>,<e:few>,<e:Cid>;"),
        S("DESCRIBE ?s WHERE { ?s ?p ?o } GROUP BY ?s HAVING (COUNT(*) < 3)",
          "<e:Cid>,<e:name>,Cid;<e:Cid>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>,<e:Person>;"),
    };
    RUN(list);
}

/* VALUES as a block of one variable, of several, with UNDEF, and joined with patterns. */
CN_TEST(u_exec_lang_sparql_values)
{
    static const struct statement list[] = {
        S("SELECT ?p ?n WHERE { VALUES ?p { <e:Ann> <e:Dan> } ?p <e:name> ?n }", "<e:Ann>,Ann;"),
        S("SELECT ?x ?y WHERE { VALUES (?x ?y) { (1 2) (UNDEF 3) } }", "-,3;1,2;"),
        S("SELECT ?x WHERE { VALUES ?x { } }", ""),
        S("SELECT ?n WHERE { VALUES ?p { <e:Bob> <e:Cid> } ?p <e:name> ?n } ORDER BY ?n", "Bob;Cid;"),
    };
    RUN(list);
}

/* ORDER BY, LIMIT, OFFSET over bound values. */
CN_TEST(u_exec_lang_sparql_order)
{
    static const struct statement list[] = {
        /* Literals are ordered by value, whatever their datatype and lexical form. */
        O("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (STR(?x) AS ?s) { VALUES ?x { 3 '2.50'^^xsd:float 2 "
          "'01'^^xsd:integer } } ORDER BY ?x",
          "01;2;2.50;3;"),
        O("SELECT ?n WHERE { ?p <e:name> ?n } ORDER BY DESC(?n)", "Cid;Bob;Ann;"),
        O("SELECT ?n WHERE { ?p <e:name> ?n } ORDER BY ?n LIMIT 2 OFFSET 1", "Bob;Cid;"),
        O("SELECT ?n WHERE { ?p <e:name> ?n } ORDER BY ?n LIMIT 0", ""),
        O("SELECT ?p WHERE { ?p a <e:Person> } ORDER BY DESC(?p) LIMIT 1", "<e:Cid>;"),
        O("SELECT ?p WHERE { ?p a <e:Person> } ORDER BY ?p OFFSET 5", ""),
        O("SELECT ?p ?a WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } } ORDER BY ?a",
          "<e:Cid>,-;<e:Bob>,25;<e:Ann>,30;"),
    };
    RUN(list);
}

/* DISTINCT with and without repeated solutions. */
CN_TEST(u_exec_lang_sparql_distinct)
{
    static const struct statement list[] = {
        S("SELECT ?t WHERE { ?s a ?t }", "<e:Person>;<e:Person>;<e:Person>;"),
        S("SELECT DISTINCT ?t WHERE { ?s a ?t }", "<e:Person>;"),
        S("SELECT DISTINCT ?s WHERE { ?s ?p ?o }", "<e:Ann>;<e:Bob>;<e:Cid>;"),
        O("SELECT DISTINCT ?p WHERE { ?p ?x ?y } ORDER BY DESC(?p)", "<e:Cid>;<e:Bob>;<e:Ann>;"),
        /* The order is that of the solutions, by what DISTINCT does not see too; a row is at its first solution. */
        O("SELECT DISTINCT ?p WHERE { ?p <e:name> ?n } ORDER BY DESC(?n)", "<e:Cid>;<e:Bob>;<e:Ann>;"),
        O("SELECT DISTINCT ?x WHERE { VALUES (?x ?y) { (1 1) (2 5) (3 4) (1 9) } } ORDER BY DESC(?y)", "1;2;3;"),
        O("SELECT DISTINCT ?x WHERE { VALUES (?x ?y) { (1 1) (2 5) (3 4) (1 9) } } ORDER BY DESC(?y) LIMIT 1", "1;"),
        O("SELECT DISTINCT ?x WHERE { VALUES (?x ?y) { (1 1) (2 5) (3 4) (1 9) } } GROUP BY ?x ORDER BY SUM(?y)",
          "3;2;1;"),
        S("SELECT DISTINCT (COUNT(*) AS ?c) WHERE { VALUES ?x { 3 4 } } GROUP BY ?x", "1;"),
        S("SELECT DISTINCT (COUNT(*) AS ?c) WHERE { VALUES ?x { 3 4 5 } } GROUP BY ?x VALUES ?x { 3 5 }", "1;"),
        S("SELECT DISTINCT ?s ?p WHERE { ?s ?p ?o }",
          "<e:Ann>,<e:age>;<e:Ann>,<e:knows>;<e:Ann>,<e:name>;"
          "<e:Ann>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>;<e:Bob>,<e:age>;<e:Bob>,<e:knows>;"
          "<e:Bob>,<e:name>;<e:Bob>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>;<e:Cid>,<e:name>;"
          "<e:Cid>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>;"),
        /* 1.0 and 1.00 are one value but two terms. */
        S("SELECT DISTINCT ?x WHERE { VALUES ?x { 1.0 1.00 } }", "1.0;1.00;"),
        S("SELECT (COUNT(DISTINCT ?x) AS ?c) WHERE { VALUES ?x { 1.0 1.00 } }", "2;"),
    };
    RUN(list);
}

/* Aggregates without grouping, over groups, with HAVING, and over no rows. The average of 2 and 4 is the decimal 3,
 * which renders as 3. */
CN_TEST(u_exec_lang_sparql_aggregate)
{
    static const struct statement list[] = {
        S("SELECT (COUNT(*) AS ?c) WHERE { ?s ?p ?o }", "10;"),
        S("SELECT (COUNT(?p) AS ?c) WHERE { ?p a <e:Person> }", "3;"),
        S("SELECT (MIN(?n) AS ?lo) (MAX(?n) AS ?hi) WHERE { ?p <e:name> ?n }", "Ann,Cid;"),
        S("SELECT (SUM(?x) AS ?t) (COUNT(?x) AS ?c) WHERE { VALUES ?x { 1 2 } }", "3,2;"),
        S("SELECT (SUM(?x) AS ?t) WHERE { VALUES ?x { } }", "0;"),
        S("SELECT (COUNT(*) AS ?c) WHERE { VALUES ?x { } }", "0;"),
        S("SELECT (MIN(?x) AS ?m) WHERE { VALUES ?x { } }", "-;"),
        S("SELECT (COUNT(*) AS ?c) WHERE { ?s <e:none> ?o }", "0;"),
        S("SELECT (AVG(?x) AS ?a) WHERE { VALUES ?x { 2 4 } }", "3;"),
        S("SELECT (COUNT(DISTINCT ?t) AS ?c) WHERE { ?s a ?t }", "1;"),
        S("SELECT ?s (COUNT(?o) AS ?c) WHERE { ?s ?p ?o } GROUP BY ?s", "<e:Ann>,4;<e:Bob>,4;<e:Cid>,2;"),
        S("SELECT ?s (SUM(?x) AS ?t) WHERE { VALUES (?s ?x) { (1 2) (1 3) (2 5) } } GROUP BY ?s", "1,5;2,5;"),
        S("SELECT ?p (SAMPLE(?n) AS ?one) WHERE { ?p <e:name> ?n } GROUP BY ?p",
          "<e:Ann>,Ann;<e:Bob>,Bob;<e:Cid>,Cid;"),
        S("SELECT ?p (GROUP_CONCAT(?n; SEPARATOR = '|') AS ?all) WHERE { ?p <e:name> ?n } GROUP BY ?p",
          "<e:Ann>,Ann;<e:Bob>,Bob;<e:Cid>,Cid;"),
        S("SELECT ?p (GROUP_CONCAT(?n) AS ?all) WHERE { ?p <e:name> ?n } GROUP BY ?p",
          "<e:Ann>,Ann;<e:Bob>,Bob;<e:Cid>,Cid;"),
        S("SELECT ?s (GROUP_CONCAT(DISTINCT ?x) AS ?t) WHERE { VALUES (?s ?x) { (1 'a') (1 'a') (1 'b') (2 'c') } } "
          "GROUP BY ?s",
          "1,a b;2,c;"),
        S("SELECT ?s (GROUP_CONCAT(?x; SEPARATOR = '|') AS ?t) WHERE { VALUES (?s ?x) { (1 'a') (1 'b') (2 'c') } } "
          "GROUP BY ?s",
          "1,a|b;2,c;"),
        S("SELECT ?s (COUNT(?o) AS ?c) WHERE { ?s ?p ?o } GROUP BY ?s HAVING (COUNT(?o) > 2)", "<e:Ann>,4;<e:Bob>,4;"),
        S("SELECT ?p ?c WHERE { { SELECT ?p (COUNT(?o) AS ?c) WHERE { ?p <e:knows> ?o } GROUP BY ?p } }",
          "<e:Ann>,1;<e:Bob>,1;"),
        /* A trailing VALUES is joined with the groups, not with the solutions they are made of. */
        S("SELECT ?s ?v (COUNT(?o) AS ?c) WHERE { ?s <e:knows> ?o } GROUP BY ?s VALUES ?v { 1 2 }",
          "<e:Ann>,1,1;<e:Ann>,2,1;<e:Bob>,1,1;<e:Bob>,2,1;"),
        S("SELECT ?s (COUNT(?o) AS ?c) WHERE { ?s <e:knows> ?o } GROUP BY ?s VALUES ?s { <e:Ann> <e:Dan> }",
          "<e:Ann>,1;"),
        /* A separator beside a DISTINCT item, and in one. */
        S("SELECT ?s (COUNT(DISTINCT ?x) AS ?d) (GROUP_CONCAT(?x; SEPARATOR = '|') AS ?t) WHERE { VALUES (?s ?x) "
          "{ (1 'a') (1 'a') (1 'b') (2 'c') } } GROUP BY ?s",
          "1,2,a|a|b;2,1,c;"),
        S("SELECT ?s (GROUP_CONCAT(DISTINCT ?x; SEPARATOR = '|') AS ?t) WHERE { VALUES (?s ?x) "
          "{ (1 'a') (1 'a') (1 'b') (2 'c') } } GROUP BY ?s",
          "1,a|b;2,c;"),
        /* COUNT skips the solution whose expression is an error (STR of the unbound ?a for Cid). */
        S("SELECT (COUNT(STR(?a)) AS ?c) WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } }", "2;"),
        /* GROUP_CONCAT of no row is the empty string, and of IRIs it is an error. */
        S("SELECT (GROUP_CONCAT(?n) AS ?all) WHERE { ?p <e:none> ?n }", ";"),
        S("SELECT (GROUP_CONCAT(?p) AS ?all) WHERE { ?p a <e:Person> }", "-;"),
        /* COUNT(DISTINCT *) counts solutions: an unbound variable is part of one, 1 and 1.0 are two terms. */
        S("SELECT ?s (COUNT(DISTINCT *) AS ?d) (COUNT(*) AS ?c) WHERE { VALUES (?s ?x ?y) "
          "{ (1 1 2) (1 1 2) (1 1.0 2) (1 1 UNDEF) (1 UNDEF 1) (2 5 5) } } GROUP BY ?s",
          "1,4,5;2,1,1;"),
        S("SELECT (COUNT(DISTINCT *) AS ?d) WHERE { { } UNION { } }", "1;"),
        S("SELECT (COUNT(DISTINCT *) AS ?d) WHERE { ?s <e:none> ?o }", "0;"),
        /* Aggregates read the value of a literal of any lexical form. */
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (SUM(?x) AS ?a) (AVG(?x) AS ?b) (STR(MIN(?x)) AS ?c) "
          "(STR(MAX(?x)) AS ?d) { VALUES ?x { '2.5e-1'^^xsd:double 0.75 '01'^^xsd:integer 0.5 } }",
          "2.5,0.625,2.5e-1,01;"),
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (STR(SUM(?x)) AS ?a) (DATATYPE(AVG(?x)) AS ?b) "
          "{ VALUES ?x { '1.5'^^xsd:float 2 } }",
          "3.5E0,<http://www.w3.org/2001/XMLSchema#float>;"),
        S("SELECT (STR(SUM(?x)) AS ?a) { VALUES ?x { 9223372036854775807 1 } }", "9223372036854775808;"),
    };
    RUN(list);
}

/* Subqueries: one with its own LIMIT; one inside a pattern; one that projects an aggregate; and EXISTS in the
 * projection. */
CN_TEST(u_exec_lang_sparql_subquery)
{
    static const struct statement list[] = {
        S("SELECT ?n WHERE { { SELECT ?p WHERE { ?p <e:knows> ?q } } ?p <e:name> ?n }", "Ann;Bob;"),
        S("SELECT ?p WHERE { ?p a <e:Person> { SELECT ?p WHERE { ?p <e:age> ?a } } }", "<e:Ann>;<e:Bob>;"),
        S("SELECT ?x WHERE { { SELECT (MAX(?v) AS ?x) WHERE { VALUES ?v { 1 5 3 } } } }", "5;"),
        S("SELECT ?p ?q WHERE { { SELECT * WHERE { ?p <e:knows> ?q } VALUES ?q { <e:Cid> <e:Zed> } } }",
          "<e:Bob>,<e:Cid>;"),
        S("SELECT ?n WHERE { { SELECT ?p WHERE { ?p a <e:Person> } ORDER BY ?p LIMIT 1 } ?p <e:name> ?n }", "Ann;"),
        S("SELECT ?p (EXISTS { ?p <e:knows> ?q } AS ?k) WHERE { ?p a <e:Person> }",
          "<e:Ann>,true;<e:Bob>,true;<e:Cid>,false;"),
    };
    RUN(list);
}

/* Property paths: sequence, alternative, the closures, inverse, negated set, and a path into a bound end. */
CN_TEST(u_exec_lang_sparql_path)
{
    static const struct statement list[] = {
        S("SELECT ?o WHERE { <e:Ann> <e:knows>/<e:knows> ?o }", "<e:Cid>;"),
        S("SELECT ?o WHERE { <e:Ann> <e:knows>* ?o }", "<e:Ann>;<e:Bob>;<e:Cid>;"),
        S("SELECT ?o WHERE { <e:Ann> <e:knows>+ ?o }", "<e:Bob>;<e:Cid>;"),
        S("SELECT ?o WHERE { <e:Ann> <e:knows>? ?o }", "<e:Ann>;<e:Bob>;"),
        S("SELECT ?o WHERE { <e:Ann> <e:knows>|<e:likes> ?o }", "<e:Bob>;"),
        S("SELECT ?s WHERE { <e:Cid> ^<e:knows> ?s }", "<e:Bob>;"),
        S("SELECT ?s ?o WHERE { ?s !(<e:knows>|<e:name>) ?o }",
          "<e:Ann>,30;<e:Ann>,<e:Person>;<e:Bob>,25;<e:Bob>,<e:Person>;<e:Cid>,<e:Person>;"),
        S("SELECT ?o WHERE { <e:Ann> (<e:knows>/<e:knows>)* ?o }", "<e:Ann>;<e:Cid>;"),
        S("SELECT ?o WHERE { <e:Ann> !a ?o }", "30;<e:Bob>;Ann;"),
        S("SELECT ?s WHERE { <e:Cid> !(^a|<e:name>) ?s }", "<e:Bob>;<e:Person>;"),
        S("SELECT ?o WHERE { <e:Dan> <e:knows>+ ?o }", ""),
        S("SELECT ?s WHERE { ?s <e:knows>+ <e:Cid> }", "<e:Ann>;<e:Bob>;"),
        S("SELECT ?s ?o WHERE { ?s <e:knows>* ?o FILTER (?s = <e:Cid>) }", "<e:Cid>,<e:Cid>;"),
        /* A constant end that is in no triple, or only a predicate, still reaches itself in zero steps. */
        S("SELECT ?x WHERE { ?x <e:knows>* <e:Zed> }", "<e:Zed>;"),
        S("SELECT ?x WHERE { ?x <e:knows>* <e:knows> }", "<e:knows>;"),
    };
    RUN(list);
}

/* UNION of two patterns: the rows of both branches, with duplicates kept. */
CN_TEST(u_exec_lang_sparql_union)
{
    static const struct statement list[] = {
        S("SELECT ?p WHERE { { ?p a <e:Person> } UNION { ?p <e:knows> ?q } }",
          "<e:Ann>;<e:Ann>;<e:Bob>;<e:Bob>;<e:Cid>;"),
    };
    RUN(list);
}

/* MINUS keeps the left rows that have no compatible right row sharing a bound variable. The shared variables are those
 * that both sides name. A left row with none is never removed, and an unbound shared variable only counts when another
 * one is bound on both sides. */
CN_TEST(u_exec_lang_sparql_minus)
{
    static const struct statement list[] = {
        /* Persons who know nobody: Ann and Bob know someone, Cid does not. */
        S("SELECT ?p WHERE { ?p a <e:Person> MINUS { ?p <e:knows> ?q } }", "<e:Cid>;"),
        /* No variable is shared (?x and ?y are not on the left), so nothing is removed. */
        S("SELECT ?p WHERE { ?p a <e:Person> MINUS { ?x <e:knows> ?y } }", "<e:Ann>;<e:Bob>;<e:Cid>;"),
        /* ?a is unbound for Cid (OPTIONAL). Ann and Bob share ?p and ?a with their name rows and differ on ?a, so they
         * stay. For Cid only ?p is shared, so the name row (Cid, 'Cid') removes it. */
        S("SELECT ?p ?a WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } MINUS { ?p <e:name> ?a } }",
          "<e:Ann>,30;<e:Bob>,25;"),
        /* The right side keeps only the knows rows whose object is Cid, so only Bob (who knows Cid) is removed. Ann and
         * Cid stay, and the FILTER of the outer group drops Cid. */
        S("SELECT ?p ?n WHERE { ?p <e:name> ?n MINUS { ?p <e:knows> ?q FILTER (?q = <e:Cid>) } FILTER (?n != 'Cid') }",
          "<e:Ann>,Ann;"),
        /* VALUES on left, subquery on right. */
        S("SELECT ?x WHERE { VALUES ?x { <e:Ann> <e:Bob> } MINUS { SELECT ?x WHERE { ?x <e:age> '25' } } }",
          "<e:Ann>;"),
    };
    RUN(list);
}

/* GRAPH with a constant and with a variable name, FROM, and ASK with and without a solution. */
CN_TEST(u_exec_lang_sparql_graph)
{
    static const struct statement list[] = {
        S("SELECT ?s ?p ?o WHERE { GRAPH <e:g1> { ?s ?p ?o } }",
          "<e:Ann>,<e:likes>,<e:Cid>;<e:Dan>,<e:knows>,<e:Ann>;<e:Dan>,<e:name>,Dan;"),
        S("SELECT ?g ?s WHERE { GRAPH ?g { ?s <e:name> 'Dan' } }", "<e:g1>,<e:Dan>;"),
        S("SELECT DISTINCT ?g WHERE { GRAPH ?g { ?s ?p ?o } }", "<e:g1>;"),
        S("SELECT ?g WHERE { GRAPH ?g {} }", "<e:g1>;"),
        S("ASK { GRAPH <e:nope> {} }", "false;"),
        S("SELECT ?s WHERE { GRAPH <e:g1> { ?s <e:knows> ?o } }", "<e:Dan>;"),
        S("SELECT ?x WHERE { GRAPH <e:nope> { ?s ?p ?x } }", ""),
        S("ASK { ?s <e:knows> <e:Cid> }", "true;"),
        S("ASK { ?s <e:knows> ?o } HAVING (COUNT(*) > 100)", "false;"),
        S("ASK { ?s <e:knows> ?o } GROUP BY ?s HAVING (COUNT(*) > 0)", "true;"),
        S("ASK { ?s <e:knows> ?o } OFFSET 100", "false;"),
        S("ASK { ?s <e:knows> ?o } LIMIT 0", "false;"),
        S("ASK { GRAPH <e:g1> { <e:Dan> <e:knows> <e:Ann> } }", "true;"),
        S("ASK { <e:Cid> <e:knows> ?x }", "false;"),
        S("ASK { <e:Dan> <e:knows> <e:Ann> }", "false;"),
        S("ASK { GRAPH <e:g2> { ?s ?p ?o } }", "false;"),
        /* ?g is bound only once the inner group is joined with the graph names. A group without triples binds it. */
        S("SELECT ?g WHERE { GRAPH ?g { ?s ?p ?o FILTER (BOUND(?g)) } }", ""),
        S("SELECT ?g ?x WHERE { GRAPH ?g { BIND (1 AS ?x) } }", "<e:g1>,1;"),
        S("SELECT ?g ?t WHERE { GRAPH ?g { VALUES (?g ?t) { (UNDEF 'a') (<e:g1> 'b') (<e:g2> 'c') } } }",
          "<e:g1>,a;<e:g1>,b;"),
        /* A group that does not read any quad still needs its graph. */
        S("SELECT ?x WHERE { GRAPH <e:nope> { BIND (1 AS ?x) } }", ""),
        S("SELECT ?o WHERE { GRAPH <e:nope> { <e:Ann> <e:knows>* ?o } }", ""),
        S("SELECT ?x WHERE { GRAPH <e:nope> { OPTIONAL { ?s <e:knows> ?x } } }", ""),
        S("SELECT ?x WHERE { GRAPH <e:g1> { OPTIONAL { ?s <e:nope> ?x } } }", "-;"),
        S("SELECT ?x WHERE { GRAPH <e:nope> { { ?s <e:knows> ?x } UNION { BIND (1 AS ?x) } } }", ""),
        S("SELECT ?x WHERE { GRAPH <e:g1> { { ?s <e:knows> ?x } UNION { BIND (1 AS ?x) } } }", "1;<e:Ann>;"),
        S("SELECT ?n WHERE { GRAPH <e:nope> { SELECT (COUNT(*) AS ?n) WHERE { ?s ?p ?o } } }", ""),
        S("SELECT ?n WHERE { GRAPH <e:g1> { SELECT (COUNT(*) AS ?n) WHERE { ?s ?p ?o } } }", "3;"),
        S("SELECT ?o WHERE { GRAPH <e:nope> { GRAPH <e:g1> { <e:Dan> <e:knows> ?o } } }", ""),
        S("SELECT ?o WHERE { GRAPH <e:g1> { GRAPH <e:nope> { <e:Dan> <e:knows> ?o } } }", ""),
        /* A dataset clause replaces the store's dataset: the side no clause names is empty. */
        S("SELECT ?s FROM NAMED <e:g1> WHERE { ?s <e:knows> ?o }", ""),
        S("SELECT ?s WHERE { ?s <e:knows> ?o }", "<e:Ann>;<e:Bob>;"),
        S("SELECT ?g FROM <e:g1> WHERE { GRAPH ?g { ?s ?p ?o } }", ""),
        S("SELECT ?g FROM <e:g1> WHERE { GRAPH ?g {} }", ""),
        S("ASK FROM <e:g1> { GRAPH <e:g1> { ?s ?p ?o } }", "false;"),
        S("SELECT ?o FROM NAMED <e:g1> WHERE { <e:Ann> <e:knows>+ ?o }", ""),
        S("SELECT ?o FROM <e:g1> WHERE { GRAPH ?g { ?s <e:knows>+ ?o } }", ""),
        S("SELECT ?s FROM <e:g1> FROM NAMED <e:g1> WHERE { ?s <e:knows> ?o }", "<e:Dan>;"),
        S("SELECT ?g ?s FROM <e:g1> FROM NAMED <e:g1> WHERE { GRAPH ?g { ?s <e:knows> ?o } }", "<e:g1>,<e:Dan>;"),
        S("SELECT ?g ?s FROM NAMED <e:g1> FROM NAMED <e:g1> WHERE { GRAPH ?g { ?s <e:knows> ?o } }", "<e:g1>,<e:Dan>;"),
    };
    RUN(list);
}

/* GRAPH ?g evaluates its group in each graph by itself: a subquery, an OPTIONAL, a UNION, a MINUS or an EXISTS over a
 * part of the group that reads no triple, too. */
CN_TEST(u_exec_lang_sparql_graph_each)
{
    static const struct statement list[] = {
        S("INSERT DATA { GRAPH <e:g2> { <e:Ann> <e:knows> <e:Bob> } }", ""),
        S("SELECT ?g ?c WHERE { GRAPH ?g { SELECT (COUNT(*) AS ?c) WHERE { ?s ?p ?o } } }", "<e:g1>,3;<e:g2>,1;"),
        S("SELECT ?g ?c WHERE { GRAPH ?g { SELECT (COUNT(*) AS ?c) WHERE { ?s <e:name> ?o } } }", "<e:g1>,1;<e:g2>,0;"),
        /* EXISTS over the groups reads the graph of the subquery. */
        S("SELECT ?g ?s WHERE { GRAPH ?g { SELECT ?s WHERE { ?s <e:knows> ?o } GROUP BY ?s "
          "HAVING EXISTS { ?x <e:name> 'Dan' } } }",
          "<e:g1>,<e:Dan>;"),
        S("SELECT ?g ?c WHERE { GRAPH ?g { SELECT (COUNT(*) AS ?c) WHERE { ?s <e:name> ?o } "
          "HAVING NOT EXISTS { ?x <e:name> ?y } } }",
          "<e:g2>,0;"),
        S("SELECT ?g ?s WHERE { GRAPH ?g { SELECT ?s WHERE { ?s <e:knows> ?o } } }", "<e:g1>,<e:Dan>;<e:g2>,<e:Ann>;"),
        S("SELECT ?g ?s WHERE { GRAPH ?g { SELECT ?s WHERE { ?s <e:knows> ?o } ORDER BY ?s LIMIT 1 } }",
          "<e:g1>,<e:Dan>;<e:g2>,<e:Ann>;"),
        S("SELECT ?g ?o WHERE { GRAPH ?g { OPTIONAL { ?s <e:name> ?o } } }", "<e:g1>,Dan;<e:g2>,-;"),
        S("SELECT ?g ?s ?x WHERE { GRAPH ?g { { ?s <e:name> ?n } UNION { VALUES ?x { 1 } } } }",
          "<e:g1>,-,1;<e:g1>,<e:Dan>,-;<e:g2>,-,1;"),
        S("SELECT ?g ?s WHERE { GRAPH ?g { ?s <e:name> 'Dan' MINUS { ?x <e:knows> ?y } } }", "<e:g1>,<e:Dan>;"),
        S("SELECT ?g ?s WHERE { GRAPH ?g { ?s <e:knows> ?o MINUS { ?s <e:name> ?n } } }", "<e:g2>,<e:Ann>;"),
        S("SELECT ?g ?s WHERE { GRAPH ?g { VALUES ?s { <e:Dan> } MINUS { ?s <e:name> ?n } } }", "<e:g2>,<e:Dan>;"),
        S("SELECT ?g ?s WHERE { GRAPH ?g { VALUES ?s { <e:Dan> } FILTER EXISTS { ?s <e:name> ?n } } }",
          "<e:g1>,<e:Dan>;"),
        /* A shared variable that is unbound on the right shares nothing, and the graph alone removes no row. */
        S("SELECT ?g ?s WHERE { GRAPH ?g { ?s <e:knows> ?o MINUS { ?x <e:knows> ?y OPTIONAL { ?x <e:none> ?s } } } }",
          "<e:g1>,<e:Dan>;<e:g2>,<e:Ann>;"),
        /* A ?g that the group leaves unbound takes the graph. */
        S("SELECT ?g ?s WHERE { GRAPH ?g { ?s <e:knows> ?o OPTIONAL { ?s <e:none> ?g } } }",
          "<e:g1>,<e:Dan>;<e:g2>,<e:Ann>;"),
    };
    RUN(list);
}

/* Built-in functions over constants and bound values: string functions, numeric functions, term tests, and the type of
 * a literal. */
CN_TEST(u_exec_lang_sparql_functions)
{
    static const struct statement list[] = {
        S("SELECT (STR(?p) AS ?s) WHERE { BIND (<e:Ann> AS ?p) }", "e:Ann;"),
        S("SELECT (LANG('chat'@fr) AS ?l) WHERE {}", "fr;"),
        S("SELECT (DATATYPE(5) AS ?d) WHERE {}", "<http://www.w3.org/2001/XMLSchema#integer>;"),
        S("SELECT (DATATYPE('x') AS ?d) WHERE {}", "<http://www.w3.org/2001/XMLSchema#string>;"),
        S("SELECT (STRLEN('abc') AS ?n) (CONCAT('a', 'b', 'c') AS ?x) WHERE {}", "3,abc;"),
        S("SELECT (UCASE('abc') AS ?x) (LCASE('ABC') AS ?y) WHERE {}", "ABC,abc;"),
        S("SELECT (IF(1 < 2, 'y', 'n') AS ?x) WHERE {}", "y;"),
        S("SELECT ?p (COALESCE(?a, 'none') AS ?x) WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } }",
          "<e:Ann>,30;<e:Bob>,25;<e:Cid>,none;"),
        S("SELECT ?p WHERE { ?p a <e:Person> OPTIONAL { ?p <e:age> ?a } FILTER (!BOUND(?a)) }", "<e:Cid>;"),
        S("SELECT ?o WHERE { <e:Ann> ?p ?o FILTER (isIRI(?o)) }", "<e:Bob>;<e:Person>;"),
        S("SELECT ?o WHERE { <e:Ann> <e:name> ?o FILTER (isLiteral(?o)) }", "Ann;"),
        S("SELECT (isBlank(<e:Ann>) AS ?b) (isIRI(<e:Ann>) AS ?i) WHERE {}", "false,true;"),
        S("SELECT (isNumeric(5) AS ?n) (isNumeric('5') AS ?m) WHERE {}", "true,false;"),
        S("SELECT (2 * 3 + 1 AS ?x) (-4 AS ?y) (ABS(-4) AS ?z) WHERE {}", "7,-4,4;"),
        S("SELECT (SUBSTR('abcde', 2, 3) AS ?x) WHERE {}", "bcd;"),
        S("SELECT (CONTAINS('hello', 'ell') AS ?c) (sameTerm(<e:Ann>, <e:Ann>) AS ?s) WHERE {}", "true,true;"),
        S("SELECT (ENCODE_FOR_URI('a b') AS ?x) WHERE {}", "a%20b;"),
        S("SELECT (IRI('e:Bob') AS ?x) WHERE {}", "<e:Bob>;"),
        S("SELECT (STR(3) AS ?x) WHERE {}", "3;"),
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (ROUND('-0.4'^^xsd:double) AS ?x) {}", "-0.0;"),
        /* Derived integer type: datatype preserved, compared by value. */
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (DATATYPE(STRDT('5', xsd:int)) AS ?d) {}",
          "<http://www.w3.org/2001/XMLSchema#int>;"),
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> ASK { FILTER (sameTerm(STRDT('5', xsd:int), 5)) }",
          "false;"),
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (STRDT('5', xsd:int) = 5 AS ?e) {}", "true;"),
        /* An integer token keeps its lexical form. */
        S("SELECT (STR(01) AS ?s) {}", "01;"),
        S("SELECT (01 = 1 AS ?e) {}", "true;"),
        /* So does a double token. */
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (STR(1.0e0) AS ?s) (sameTerm(1e0, '1e0'^^xsd:double) "
          "AS ?t) "
          "(sameTerm(1e0, 1.0E0) AS ?u) (1e0 = 1.0E0 AS ?e) (STR(1e0 + 1) AS ?a) (STR(-1e0) AS ?n) (DATATYPE(1e0) AS "
          "?d) {}",
          "1.0e0,true,false,true,2.0E0,-1e0,<http://www.w3.org/2001/XMLSchema#double>;"),
        /* Literals of other lexical forms take part in comparisons and casts by value. */
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT ('1'^^xsd:boolean = true AS ?b) "
          "(xsd:boolean('0'^^xsd:boolean) AS ?c) (xsd:integer('1E0'^^xsd:double) AS ?i) {}",
          "true,false,1;"),
        /* '-' and '/' group from the left, and "1 -2" is 1 plus the signed -2. */
        S("SELECT (10 - 2 - 3 AS ?a) (24 / 4 / 2 AS ?b) (1 -2 AS ?c) {}", "5,3,-1;"),
        /* Two integers are divided as decimals. */
        S("SELECT (6 / 4 AS ?a) (1 / 3 AS ?b) (DATATYPE(6 / 2) AS ?c) {}",
          "1.5,0.333333333333333333,<http://www.w3.org/2001/XMLSchema#decimal>;"),
        /* xsd:float arithmetic stays xsd:float beside a decimal or an integer, and is xsd:double beside a double. */
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (STR('1.5'^^xsd:float * 2.0) AS ?a) "
          "(DATATYPE('1'^^xsd:float + 1) AS ?b) (DATATYPE(-'1'^^xsd:float) AS ?c) (DATATYPE('1'^^xsd:float - 1e0) AS "
          "?d) "
          "(STR('16777217'^^xsd:float + 0) AS ?e) {}",
          "3.0E0,<http://www.w3.org/2001/XMLSchema#float>,<http://www.w3.org/2001/XMLSchema#float>,"
          "<http://www.w3.org/2001/XMLSchema#double>,1.6777216E7;"),
        /* xsd:string writes the value of a number, a boolean or a dateTime. */
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (xsd:string(1.50) AS ?a) (xsd:string(100.0) AS ?b) "
          "(xsd:string(1e0) AS ?c) (xsd:string(1.5e7) AS ?d) (xsd:string('0'^^xsd:boolean) AS ?e) "
          "(xsd:string('007'^^xsd:integer) AS ?f) (xsd:string('0.10'^^xsd:float) AS ?g) (xsd:string('a'@en) AS ?h) {}",
          "1.5,100,1,1.5E7,false,7,0.1,a;"),
        /* Hour 24 is the start of the day after. */
        S("PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT "
          "('1999-12-31T24:00:00'^^xsd:dateTime = '2000-01-01T00:00:00.0'^^xsd:dateTime AS ?a) "
          "('1999-12-31T24:00:00Z'^^xsd:dateTime < '2000-01-01T00:00:01Z'^^xsd:dateTime AS ?b) "
          "(xsd:dateTime('1999-12-31T24:00:01') AS ?c) {}",
          "true,true,-;"),
        /* Only a relative IRI is resolved against the base. */
        S("BASE <http://b/x/> SELECT (STR(<http://a/x/../y>) AS ?a) (STR(<../y>) AS ?b) (STR(IRI('http://a/x/../y')) "
          "AS ?c) "
          "{}",
          "http://a/x/../y,http://b/y,http://a/x/../y;"),
    };
    RUN(list);
}

/* Statements that fail to compile, with the status they end with. */
CN_TEST(u_exec_lang_sparql_errors)
{
    static const struct statement list[] = {
        E("SELECT ?x WHERE { ?x <e:p }", CN_ERR_SYNTAX),
        E("SELECT ?x WHERE { SERVICE <e:s> { ?x ?p ?o } }", CN_ERR_UNSUPPORTED),
        E("SELECT ?x WHERE { ?x ?p ?o } LIMIT 9223372036854775808", CN_ERR_UNSUPPORTED),
        E("SELECT (GROUP_CONCAT(?n ORDER BY ?n) AS ?all) WHERE { ?p <e:name> ?n }", CN_ERR_SYNTAX),
        /* An outer variable of an EXISTS in a BIND, in a filter of a nested group, and beside another EXISTS; and one
         * from two levels up, in a filter and in a pattern. */
        E("SELECT ?n { VALUES ?n { 1 2 } FILTER EXISTS { BIND (?n AS ?m) FILTER (?m = 2) } }", CN_ERR_UNSUPPORTED),
        E("SELECT ?n { VALUES ?n { 1 2 } FILTER NOT EXISTS { { FILTER (?n = 2) } } }", CN_ERR_UNSUPPORTED),
        E("SELECT ?n { VALUES ?n { 1 2 } FILTER EXISTS { VALUES ?m { 1 } FILTER (?n = 2 && EXISTS { VALUES ?m { 1 } }) "
          "} }",
          CN_ERR_UNSUPPORTED),
        E("SELECT ?n { VALUES ?n { 1 2 } FILTER EXISTS { VALUES ?m { 1 } FILTER EXISTS { FILTER (?n = 2) } } }",
          CN_ERR_UNSUPPORTED),
        E("SELECT ?n { VALUES ?n { 1 2 } FILTER EXISTS { VALUES ?m { 1 } FILTER EXISTS { VALUES ?n { 2 } } } }",
          CN_ERR_UNSUPPORTED),
    };
    RUN(list);
}

/* Updates in order, each followed by the SELECT that reads it. The dataset is reset once, before the sequence. */
CN_TEST(u_exec_lang_sparql_update)
{
    static const struct statement list[] = {
        S("INSERT DATA { <e:Dan> <e:age> '40' }", ""),
        S("SELECT ?a WHERE { <e:Dan> <e:age> ?a }", "40;"),
        S("DELETE DATA { <e:Dan> <e:age> '40' }", ""),
        S("SELECT ?a WHERE { <e:Dan> <e:age> ?a }", ""),
        S("INSERT { ?p <e:label> ?n } WHERE { ?p <e:name> ?n }", ""),
        S("SELECT ?p ?n WHERE { ?p <e:label> ?n }", "<e:Ann>,Ann;<e:Bob>,Bob;<e:Cid>,Cid;"),
        S("SELECT (COUNT(*) AS ?c) WHERE { ?p <e:label> ?n }", "3;"),
        S("INSERT DATA { GRAPH <e:g2> { <e:Ann> <e:knows> <e:Dan> } }", ""),
        S("SELECT ?s WHERE { GRAPH <e:g2> { ?s ?p ?o } }", "<e:Ann>;"),
        S("INSERT DATA { <e:Eve> <e:name> 'Eve' } ; INSERT DATA { <e:Eve> <e:name> 'Eve2' }", ""),
        S("SELECT ?n WHERE { <e:Eve> <e:name> ?n }", "Eve;Eve2;"),
    };
    RUN(list);
}

/* Whether the rows (cells separated by ',', rows by ';') are want rows whose first cells are blank nodes, all
 * different. */
static bool blank_subjects(const char *rows, uint32_t want)
{
    char seen[ROWS_MAX][32];
    uint32_t n = 0;
    const char *row = rows;
    while (*row != 0) {
        const char *end = strpbrk(row, ",;");
        if (end == nullptr || n == ROWS_MAX || end - row >= (ptrdiff_t)sizeof seen[0] || strncmp(row, "_:b", 3) != 0)
            return false;
        size_t len = (size_t)(end - row);
        for (uint32_t i = 0; i < n; i++)
            if (strncmp(seen[i], row, len) == 0 && seen[i][len] == 0) return false;
        memcpy(seen[n], row, len);
        seen[n++][len] = 0;
        row = strchr(row, ';');
        if (row == nullptr) break;
        row++;
    }
    return n == want;
}

static void bnode_body(void *, uint32_t, int *failed)
{
    static char got[1u << 12];
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    load_dataset();
    CN_CHECK(query("CONSTRUCT { _:b <e:about> ?s } WHERE { ?s <e:knows> ?o }", got, sizeof got) == CN_OK);
    CN_CHECK(blank_subjects(got, 2));
    CN_CHECK(exec_test_close(&fixture));
}

/* A blank node label in the template of a CONSTRUCT makes one node for each solution: a triple for each solution with
 * its own blank subject. */
/* Graph management: CREATE, CLEAR and DROP, with and without SILENT, on an IRI that is absent, explicit and emptied,
 * and on the default graph. An implicit graph ceases to exist when its last quad is deleted. */
CN_TEST(u_exec_lang_sparql_graphs)
{
    static const struct statement list[] = {
        E("CLEAR GRAPH <e:g2>", CN_ERR_ENTITY_NOT_FOUND),
        E("DROP GRAPH <e:g2>", CN_ERR_ENTITY_NOT_FOUND),
        S("CLEAR SILENT GRAPH <e:g2>", ""),
        S("CREATE GRAPH <e:g2>", ""),
        S("SELECT ?g WHERE { GRAPH ?g {} }", "<e:g1>;<e:g2>;"),
        S("ASK { GRAPH <e:g2> {} }", "true;"),
        E("CREATE GRAPH <e:g2>", CN_ERR_SEMANTIC),
        S("CREATE SILENT GRAPH <e:g2>", ""),
        S("INSERT DATA { GRAPH <e:g2> { <e:Ann> <e:knows> <e:Dan> } }", ""),
        S("SELECT ?s WHERE { GRAPH <e:g2> { ?s ?p ?o } }", "<e:Ann>;"),
        S("CLEAR GRAPH <e:g2>", ""),
        S("SELECT ?s WHERE { GRAPH <e:g2> { ?s ?p ?o } }", ""),
        S("DROP GRAPH <e:g2>", ""),
        E("DROP GRAPH <e:g2>", CN_ERR_ENTITY_NOT_FOUND),
        S("CLEAR GRAPH <e:g1>", ""),
        S("SELECT ?g WHERE { GRAPH ?g {} }", ""),
        E("DROP GRAPH <e:g1>", CN_ERR_ENTITY_NOT_FOUND),
        S("CLEAR DEFAULT", ""),
        S("SELECT (COUNT(*) AS ?c) WHERE { ?s ?p ?o }", "0;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_sparql_bnode)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, bnode_body);
    exec_test_stop(&fixture);
    sd_reset();
    CN_CHECK(ok);
}

/* A blank node label in an INSERT template makes one node per solution, so there is one new triple per solution. */
CN_TEST(u_exec_lang_sparql_bnode_insert)
{
    static const struct statement list[] = {
        S("INSERT { _:n <e:made> ?s } WHERE { ?s a <e:Person> }", ""),
        S("SELECT (COUNT(*) AS ?c) WHERE { ?n <e:made> ?s }", "3;"),
        S("SELECT (COUNT(DISTINCT ?n) AS ?c) WHERE { ?n <e:made> ?s }", "3;"),
    };
    RUN(list);
}

/* REGEX, REPLACE run by XPath regular expressions. */
CN_TEST(u_exec_lang_sparql_regex)
{
    static const struct statement list[] = {
        S("SELECT ?p WHERE { ?p <e:name> ?n FILTER REGEX(?n, '^[AB]') }", "<e:Ann>;<e:Bob>;"),
        S("SELECT (REPLACE('aXb', 'X', '-') AS ?y) WHERE {}", "a-b;"),
        S("SELECT ?p WHERE { ?p <e:name> ?n FILTER REGEX(?n, '(') }", ""),
        S("SELECT ?f WHERE { VALUES ?f { '' 'i' 's' } FILTER REGEX('ABC', 'abc', ?f) }", "i;"),
    };
    RUN(list);
}

/* CLEAR and DROP over every named graph: NAMED empties them and keeps the default graph, and ALL then drops the named
 * graphs and empties the default one. */
CN_TEST(u_exec_lang_sparql_all_graphs)
{
    static const struct statement list[] = {
        S("INSERT DATA { GRAPH <e:g2> { <e:Ann> <e:knows> <e:Dan> } }", ""),
        S("INSERT DATA { GRAPH <e:g3> { <e:Bob> <e:knows> <e:Dan> } }", ""),
        S("SELECT DISTINCT ?g WHERE { GRAPH ?g { ?s ?p ?o } }", "<e:g1>;<e:g2>;<e:g3>;"),
        S("CLEAR NAMED", ""),
        S("SELECT DISTINCT ?g WHERE { GRAPH ?g { ?s ?p ?o } }", ""),
        S("SELECT (COUNT(*) AS ?c) WHERE { ?s ?p ?o }", "10;"),
        S("INSERT DATA { GRAPH <e:g2> { <e:Ann> <e:knows> <e:Dan> } }", ""),
        S("DROP ALL", ""),
        S("SELECT (COUNT(*) AS ?c) WHERE { ?s ?p ?o }", "0;"),
        S("SELECT DISTINCT ?g WHERE { GRAPH ?g { ?s ?p ?o } }", ""),
        E("DROP GRAPH <e:g2>", CN_ERR_ENTITY_NOT_FOUND),
        S("CLEAR NAMED", ""),
        S("CLEAR ALL", ""),
        S("DROP NAMED", ""),
    };
    RUN(list);
}
