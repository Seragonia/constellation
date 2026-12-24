/* u_sparql_lower_shapes: queries and updates lower to the algebra's operators; a case that needs a SPARQL function
 * the registry lacks is refused naming it, and turns into its shape check when the function lands.
 * u_sparql_update_request: the operations of one update request are the ordered branches of one Union, in text order.
 * u_sparql_refusals: SERVICE without SILENT, SPARQL 1.2 syntax, closures outside the default graph, EXISTS in an
 * OPTIONAL filter, LIMIT beyond int64, a BIND to a variable already in scope and a blank node label in two groups are
 * refused by name; '<' before an IRI stays SPARQL 1.1.
 * u_sparql_big_integer_token: an integer beyond int64, one of 10,000 digits and one with 2,000 leading zeros compile
 * to an xsd:integer literal of the token.
 * u_sparql_escape_prepass: \u escapes in names and IRIs, and error offsets in the original bytes.
 * u_sparql_lang_case: "a"@en and "a"@EN compile to one plan.
 * u_sparql_iri_base: IRI() and URI() take the BASE IRI as a second argument when the query declares one; a BASE
 * resolves against the one before it as RFC 3986 5.4's examples show.
 * u_sparql_bound_graph: the Scan, PathSearch and UpdateQuads of a statement carry its bound graph.
 * u_sparql_bnode_template: a template's blank node labels and BNODE strings read one column each, placed below their
 * operator; BNODE of a value reads the node of its string per solution; a blank node in a DELETE template is refused.
 * u_sparql_long_names: variables, prefixes and blank node labels above 1,000 bytes compile as short ones do. */
#include "sparql_test.h"

struct lower_case_row {
    const char *text;
    const char *shape; /* the plan's shape once every function it calls is registered */
};

static void shapes_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const struct lower_case_row cases[] = {
        {"SELECT * { ?s ?p ?o }", "0Result 1Project 2Scan"},
        {"SELECT ?s { ?s <p> ?o . ?o <q> 1 }", "0Result 1Project 2Project 3Join 4Scan 4Scan"},
        {"SELECT ?s { ?s <p> ?o OPTIONAL { ?o <q> ?x } }", "0Result 1Project 2Project 3Join 4Scan 4Scan"},
        {"SELECT ?s { { ?s <p> ?o } UNION { ?s <q> ?o } }", "0Result 1Project 2Union 3Scan 3Scan"},
        {"SELECT ?s { ?s <p> ?o MINUS { ?s <q> ?o } }", "0Result 1Project 2Minus 3Scan 3Scan"},
        {"SELECT ?s { ?s <p> ?o FILTER (?o > 1) }", "0Result 1Project 2Filter 3Scan"},
        {"SELECT ?s { ?s <p>* ?o }", "0Result 1Project 2PathSearch 3Distinct 4Union 5Scan 5Scan"},
        {"SELECT ?s { ?s <p>/<q> ?o }", "0Result 1Project 2Project 3Join 4Scan 4Scan"},
        {"SELECT ?s { ?s ^<p> ?o }", "0Result 1Project 2Scan"},
        {"SELECT ?s { ?s !<p> ?o }", "0Result 1Project 2Filter 3Scan"},
        {"SELECT ?s (COUNT(?o) AS ?n) { ?s <p> ?o } GROUP BY ?s", "0Result 1Project 2Project 3Aggregate 4Scan"},
        {"SELECT ?s { ?s <p> ?o } ORDER BY ?o LIMIT 2 OFFSET 1", "0Result 1Limit 2Project 3Sort 4Scan"},
        {"SELECT DISTINCT ?s { ?s <p> ?o }", "0Result 1Distinct 2Project 3Scan"},
        {"SELECT ?s { ?s <p> ?o BIND (?o AS ?x) }", "0Result 1Project 2Project 3Scan"},
        {"SELECT ?s { VALUES ?s { <a> <b> } ?s <p> ?o }", "0Result 1Project 2Project 3Join 4Values 4Scan"},
        {"SELECT * { ?s <p> ?o } VALUES ?o { 1 }", "0Result 1Project 2Project 3Join 4Scan 4Values"},
        {"SELECT ?s { GRAPH ?g { ?s <p> ?o } }", "0Result 1Project 2Scan"},
        {"SELECT ?s { ?s <p> ?o FILTER EXISTS { ?o <q> ?s } }",
         "0Result 1Project 2Filter 3Apply 4Scan 4Project 5Join 6Argument 6Scan"},
        {"SELECT * { { SELECT ?s { ?s <p> ?o } LIMIT 1 } }", "0Result 1Project 2Limit 3Project 4Scan"},
        {"SELECT ?s { ?s ?p [ <q> ?o ] }", "0Result 1Project 2Project 3Join 4Scan 4Scan"},
        {"SELECT * { SERVICE SILENT <http://x/> { ?s ?p ?o } }", "0Result 1Project 2Values"},
        {"ASK { ?s <p> ?o }", "0Result 1Project 2Aggregate 3Limit 4Scan"},
        {"CONSTRUCT { ?s <q> ?o } WHERE { ?s <p> ?o }", "0Result 1Distinct 2ConstructGraph 3Scan"},
        {"CONSTRUCT WHERE { ?s <p> ?o }", "0Result 1Distinct 2ConstructGraph 3Scan"},
        {"DESCRIBE <a>",
         "0Result 1Distinct 2ConstructGraph 3Project 4Join 5PathSearch 6Distinct 7Project 8Project 9Values "
         "5Scan"},
        {"INSERT DATA { <a> <b> <c> }", "0Result 1UpdateQuads 2Values"},
        {"DELETE DATA { <a> <b> <c> }", "0Result 1UpdateQuads 2Values"},
        {"DELETE WHERE { ?s <p> ?o }", "0Result 1UpdateQuads 2Eager3 3Scan"},
        {"DELETE { ?s <p> ?o } INSERT { ?s <q> ?o } WHERE { ?s <p> ?o }", "0Result 1UpdateQuads 2Eager3 3Scan"},
        {"WITH <g> DELETE { ?s <p> ?o } WHERE { ?s <p> ?o }", "0Result 1UpdateQuads 2Eager3 3Scan"},
        {"LOAD <file:x.ttl> INTO GRAPH <g>", "0Result 1CopyFrom"},
        {"ADD <a> TO <b>", "0Result 1Union 2Catalog 2UpdateQuads 3Eager3 4Scan"},
        {"MOVE SILENT <a> TO <b>", "0Result 1Union 2Catalog 2Eager5 3Catalog 2UpdateQuads 3Eager3 4Scan 2Catalog"},
        {"COPY DEFAULT TO <b>", "0Result 1Union 2Eager5 3Catalog 2UpdateQuads 3Eager3 4Scan"},
        {"SELECT ?s { ?s <p> ?o OPTIONAL { ?o <q> ?x FILTER EXISTS { ?x <r> ?s } } }",
         "0Result 1Project 2Project 3Apply 4Scan 4Filter 5Apply 6Project 7Join 8Argument 8Scan 6Project 7Join "
         "8Argument "
         "8Scan"},
        {"SELECT ?s { GRAPH ?g { ?s <p>* ?o } }", "0Result 1Project 2PathSearch 3Distinct 4Union 5Scan 5Scan"},
        {"SELECT ?o { GRAPH ?g { <a> <p>+ ?o } }", "0Result 1Project 2PathSearch 3Distinct 4Project 5Scan"},
        {"SELECT ?o { GRAPH <g> { <a> <p>* ?o } }",
         "0Result 1Project 2Project 3Join 4PathSearch 5Values 4Distinct 5Project 6Scan"},
        {"SELECT ?s FROM <g> { ?s <p>* ?o }", "0Result 1Project 2PathSearch 3Distinct 4Union 5Scan 5Scan"},
        {"SELECT ?s FROM NAMED <g> { GRAPH <g> { ?s <p>* ?o } }",
         "0Result 1Project 2PathSearch 3Distinct 4Union 5Scan 5Scan"},
        {"COPY <a> TO <a>", "0Result 1Values"},
        {"SELECT * { ?s <p> \"x\"@EN , \"x\"^^<http://e/t> }", "0Result 1Project 2Project 3Join 4Scan 4Scan"},
    };
    uint32_t stubbed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        plan_ref root = 0;
        uint32_t stubs = 0;
        cn_status status =
            sparql_test_compile_stubbed(test, funcs, cases[i].text, strlen(cases[i].text), &root, &stubs);
        stubbed += stubs;
        bool ok = status == CN_OK && plan_test_shape_is(test, root, cases[i].shape);
        if (!ok) printf("  %s: status %u %s\n", cases[i].text, status, test->base.error.message);
        CN_CHECK(ok);
    }
    printf("  %u SPARQL functions stood in for until exec registers them\n", stubbed);
    exec_funcs_close(funcs);
}

static void update_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    plan_ref root = 0, branches = 0;
    const char *text = "CLEAR ALL ; CREATE GRAPH <g> ; DROP SILENT GRAPH <g>";
    CN_CHECK(sparql_test_compile(test, nullptr, text, strlen(text), &root, nullptr) == CN_OK);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Union 2Catalog 2Catalog 2Catalog"));
    struct plan_node *node = nullptr;
    CN_CHECK(plan_node_pin(&test->arena, root, &node) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, node->children, 0, &branches) == CN_OK);
    plan_node_unpin(&test->arena, root);
    CN_CHECK(plan_node_pin(&test->arena, branches, &node) == CN_OK);
    CN_CHECK(node->op == PLAN_OP_UNION && node->child_count == 3 && (node->flags & PLAN_NODE_ORDERED_BRANCHES));
    plan_ref children = node->children;
    plan_node_unpin(&test->arena, branches);
    static const uint16_t want[] = {PLAN_CATALOG_CLEAR_GRAPH, PLAN_CATALOG_CREATE_GRAPH, PLAN_CATALOG_DROP_GRAPH};
    for (uint32_t i = 0; i < 3; i++) {
        plan_ref child = 0;
        struct plan_catalog catalog;
        CN_CHECK(plan_list_get(&test->arena, children, i, &child) == CN_OK);
        CN_CHECK(plan_node_pin(&test->arena, child, &node) == CN_OK);
        plan_ref params = node->params;
        plan_node_unpin(&test->arena, child);
        void *bytes = nullptr;
        CN_CHECK(plan_arena_pin(&test->arena, params, &bytes) == CN_OK);
        memcpy(&catalog, bytes, sizeof catalog);
        plan_arena_unpin(&test->arena, params);
        CN_CHECK(catalog.op == want[i]);
    }
}

static void refusals_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static const struct {
        const char *text;
        cn_status code;
        const char *want;
    } cases[] = {
        {"SELECT * { SERVICE <http://x/> { ?s ?p ?o } }", CN_ERR_UNSUPPORTED, "network access is disabled"},
        {"SELECT * { << <a> <b> <c> >> <p> ?o }", CN_ERR_UNSUPPORTED, "triple terms '<<'"},
        {"SELECT * { <a> <b> <c> {| <p> 1 |} }", CN_ERR_UNSUPPORTED, "annotations '{|'"},
        {"SELECT * { <a> <b> <c> ~ <r> }", CN_ERR_UNSUPPORTED, "reifiers '~'"},
        {"VERSION \"1.2\" SELECT * {}", CN_ERR_UNSUPPORTED, "SPARQL 1.2 keywords"},
        {"SELECT * { ?s ?p \"a\"@en--ltr }", CN_ERR_UNSUPPORTED, "base directions"},
        {"SELECT * { ?s <p> ?o } LIMIT 9223372036854775808", CN_ERR_UNSUPPORTED, "LIMIT and OFFSET above"},
        {"SELECT * { VALUES (?x $x) { (1 2) } }", CN_ERR_SEMANTIC, "twice in the VALUES header"},
        {"SELECT * {} VALUES (?x ?x) { (1 2) }", CN_ERR_SEMANTIC, "twice in the VALUES header"},
        {"SELECT * { ?s <e:p> ?o BIND (1 AS ?o) }", CN_ERR_SEMANTIC, "?o is already in scope"},
        {"SELECT * { { _:b <e:p> ?o } UNION { _:b <e:q> ?o } }", CN_ERR_SEMANTIC, "already used in another graph"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        plan_ref root = 0;
        cn_status status = sparql_test_compile(test, nullptr, cases[i].text, strlen(cases[i].text), &root, nullptr);
        bool ok = status == cases[i].code && strstr(test->base.error.message, cases[i].want) != nullptr && root == 0;
        if (!ok) printf("  %s: status %u '%s'\n", cases[i].text, status, test->base.error.message);
        CN_CHECK(ok);
    }
    plan_ref root = 0;
    const char *less = "SELECT * { ?s ?p ?o FILTER (?o<<http://e/x>) }";
    cn_status status = sparql_test_compile(test, nullptr, less, strlen(less), &root, nullptr);
    CN_CHECK(status == CN_OK || strstr(test->base.error.message, "SPARQL 1.2") == nullptr);
}

/* Whether an expression of a Project under root is a constant of tag. The fixed stacks are large enough for test
 * statements. */
static bool has_const_tag(struct plan_test *test, plan_ref root, uint8_t tag)
{
    enum { STACK = 256 };
    static plan_ref nodes[STACK], exprs[STACK]; // larger than a test frame may be; tests run on one worker
    uint32_t n_nodes = 0, n_exprs = 0;
    nodes[n_nodes++] = root;
    while (n_nodes > 0) {
        plan_ref ref = nodes[--n_nodes];
        struct plan_node *node = nullptr;
        if (plan_node_pin(&test->arena, ref, &node) != CN_OK) return false;
        struct plan_node copy = *node;
        plan_node_unpin(&test->arena, ref);
        for (uint32_t i = 0; i < copy.child_count && n_nodes < STACK; i++)
            if (plan_list_get(&test->arena, copy.children, i, &nodes[n_nodes++]) != CN_OK) return false;
        if (copy.op != PLAN_OP_PROJECT) continue;
        struct plan_project *project = nullptr;
        if (plan_arena_pin(&test->arena, copy.params, (void **)&project) != CN_OK) return false;
        plan_ref items = project->items;
        plan_arena_unpin(&test->arena, copy.params);
        for (uint64_t i = 0; n_exprs < STACK && plan_list_get(&test->arena, items, i, &exprs[n_exprs]) == CN_OK; i++)
            n_exprs++;
    }
    while (n_exprs > 0) {
        plan_ref ref = exprs[--n_exprs];
        struct plan_expr *expr = nullptr;
        if (plan_arena_pin(&test->arena, ref, (void **)&expr) != CN_OK) return false;
        struct plan_expr copy = *expr;
        plan_arena_unpin(&test->arena, ref);
        if (copy.kind == PLAN_EXPR_CONST && (copy.flags & PLAN_EXPR_CONST_LOB)) {
            if (tag == FMT_TAG_LOB_REF) return true;
        } else if (copy.kind == PLAN_EXPR_CONST) {
            const uint8_t *bytes = nullptr;
            if (plan_arena_pin(&test->arena, copy.arg, (void **)&bytes) != CN_OK) return false;
            bool found = bytes[0] == tag;
            plan_arena_unpin(&test->arena, copy.arg);
            if (found) return true;
        }
        for (uint32_t i = 0; i < copy.child_count && n_exprs < STACK; i++)
            if (plan_list_get(&test->arena, copy.children, i, &exprs[n_exprs++]) != CN_OK) return false;
    }
    return false;
}

static void big_integer_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static char digits[10100], zeros[2100];
    size_t n = (size_t)snprintf(digits, sizeof digits, "SELECT (");
    for (uint32_t i = 0; i < 10000; i++) digits[n++] = (char)('1' + i % 9);
    (void)snprintf(digits + n, sizeof digits - n, " AS ?n) WHERE {}");
    // Leading zeros keep the token as its lexical form, even past one text buffer.
    n = (size_t)snprintf(zeros, sizeof zeros, "SELECT (-");
    for (uint32_t i = 0; i < 2000; i++) zeros[n++] = '0';
    (void)snprintf(zeros + n, sizeof zeros - n, "42 AS ?n) WHERE {}");
    const char *texts[] = {"SELECT (9223372036854775808 AS ?n) WHERE {}", digits, zeros};
    const uint8_t tags[] = {FMT_TAG_STRING, FMT_TAG_LOB_REF, FMT_TAG_LOB_REF};
    for (uint32_t i = 0; i < 3; i++) {
        plan_ref root = 0;
        uint32_t stubs = 0;
        cn_status status = sparql_test_compile_stubbed(test, funcs, texts[i], strlen(texts[i]), &root, &stubs);
        bool ok = status == CN_OK && has_const_tag(test, root, tags[i]);
        if (!ok) printf("  big integer %u: status %u %s\n", i, status, test->base.error.message);
        CN_CHECK(ok);
        plan_arena_unpin_all(&test->arena);
    }
    exec_funcs_close(funcs);
}

static void escape_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    plan_ref root = 0;
    const char *escaped = "SELECT ?\\u0061 { <http://e/\\u0061> ?p ?\\u0061 }";
    CN_CHECK(sparql_test_compile(test, nullptr, escaped, strlen(escaped), &root, nullptr) == CN_OK);
    // The stray '}' is reported at its offset in the text as written, past an escape that the view shortens.
    const char *bad = "SELECT * { <http://e/\\u0061> ?p ?o } } ";
    CN_CHECK(sparql_test_compile(test, nullptr, bad, strlen(bad), &root, nullptr) == CN_ERR_SYNTAX);
    CN_CHECK(test->base.error.position == (uint64_t)(strrchr(bad, '}') - bad));
}

static void lang_case_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    const char *texts[] = {"SELECT * { ?s ?p \"a\"@en }", "SELECT * { ?s ?p \"a\"@EN }"};
    struct plan_test_shape shapes[2] = {0};
    cn_status status[2];
    for (uint32_t i = 0; i < 2; i++) {
        plan_ref root = 0;
        status[i] = sparql_test_compile(test, funcs, texts[i], strlen(texts[i]), &root, nullptr);
        if (status[i] == CN_OK)
            CN_CHECK(plan_explain(&test->arena, root, 0, plan_test_shape_row, &shapes[i]) == CN_OK);
        else
            CN_CHECK(sparql_test_function_pending(test, funcs, status[i]));
    }
    CN_CHECK(status[0] == status[1] && strcmp(shapes[0].text, shapes[1].text) == 0);
    exec_funcs_close(funcs);
}

/* The first node of oper under root, breadth first, and a copy of its params. 0 when there is none. */
static plan_ref find_node(struct plan_test *test, plan_ref root, uint16_t oper, struct plan_node *out)
{
    enum { QUEUE = 256 };
    static plan_ref queue[QUEUE]; // larger than a test frame may be; tests run on one worker
    uint32_t head = 0, tail = 0;
    queue[tail++] = root;
    while (head < tail) {
        plan_ref ref = queue[head++];
        struct plan_node *node = nullptr;
        if (plan_node_pin(&test->arena, ref, &node) != CN_OK) return 0;
        *out = *node;
        plan_node_unpin(&test->arena, ref);
        if (out->op == oper) return ref;
        for (uint32_t i = 0; i < out->child_count && tail < QUEUE; i++)
            if (plan_list_get(&test->arena, out->children, i, &queue[tail++]) != CN_OK) return 0;
    }
    return 0;
}

static bool read_params(struct plan_test *test, const struct plan_node *node, void *out, size_t bytes)
{
    void *params = nullptr;
    if (plan_arena_pin(&test->arena, node->params, &params) != CN_OK) return false;
    memcpy(out, params, bytes);
    plan_arena_unpin(&test->arena, node->params);
    return true;
}

static uint8_t expr_kind(struct plan_test *test, plan_ref ref)
{
    struct plan_expr *expr = nullptr;
    if (ref == 0 || plan_arena_pin(&test->arena, ref, (void **)&expr) != CN_OK) return 0;
    uint8_t kind = expr->kind;
    plan_arena_unpin(&test->arena, ref);
    return kind;
}

/* Closures keep to their graph (GRAPH, FROM, WITH), an OPTIONAL filter with EXISTS is a left Apply, and ADD checks its
 * source graph first. */
static void graph_scope_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const struct {
        const char *text;
        uint8_t graph_kind; /* 0, PLAN_EXPR_CONST or PLAN_EXPR_COLUMN */
        bool dataset;
        uint32_t to_col;
    } cases[] = {
        {"SELECT ?s { ?s <p>* ?o }", 0, false, 1},
        {"SELECT ?s { GRAPH ?g { ?s <p>* ?o } }", PLAN_EXPR_COLUMN, false, 2},
        {"SELECT ?o { GRAPH ?g { <a> <p>+ ?o } }", PLAN_EXPR_COLUMN, false, 2},
        {"SELECT ?o { GRAPH <g> { <a> <p>* ?o } }", PLAN_EXPR_CONST, false, 1},
        {"SELECT ?s FROM <g> { ?s <p>* ?o }", 0, true, 1},
        {"SELECT ?s FROM NAMED <g> { GRAPH <g> { ?s <p>* ?o } }", PLAN_EXPR_COLUMN, false, 2},
        {"WITH <g> DELETE { ?s <p> ?o } WHERE { ?s <p>* ?o }", PLAN_EXPR_CONST, false, 1},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        plan_ref root = 0;
        uint32_t stubs = 0;
        struct plan_node node;
        struct plan_path_search search = {0};
        cn_status status =
            sparql_test_compile_stubbed(test, funcs, cases[i].text, strlen(cases[i].text), &root, &stubs);
        bool ok = status == CN_OK && find_node(test, root, PLAN_OP_PATH_SEARCH, &node) != 0 &&
                  read_params(test, &node, &search, sizeof search) &&
                  expr_kind(test, search.graph_expr) == cases[i].graph_kind &&
                  (search.dataset != 0) == cases[i].dataset && search.to_col == cases[i].to_col;
        if (!ok) printf("  %s: status %u, to_col %u\n", cases[i].text, status, search.to_col);
        CN_CHECK(ok);
    }
    plan_ref root = 0;
    uint32_t stubs = 0;
    struct plan_node node;
    const char *optional = "SELECT ?s { ?s <p> ?o OPTIONAL { ?o <q> ?x FILTER EXISTS { ?x <r> ?s } } }";
    CN_CHECK(sparql_test_compile_stubbed(test, funcs, optional, strlen(optional), &root, &stubs) == CN_OK);
    CN_CHECK(find_node(test, root, PLAN_OP_APPLY, &node) != 0 && node.join_kind == PLAN_JOIN_LEFT);
    const char *add = "ADD <a> TO <b>";
    struct plan_catalog check = {0};
    CN_CHECK(sparql_test_compile(test, funcs, add, strlen(add), &root, nullptr) == CN_OK);
    CN_CHECK(find_node(test, root, PLAN_OP_CATALOG, &node) != 0 && read_params(test, &node, &check, sizeof check));
    uint64_t writes = 1, reads = 0;
    CN_CHECK(plan_effect_count(&test->arena, &node.writes, &writes) == CN_OK);
    CN_CHECK(plan_effect_count(&test->arena, &node.reads, &reads) == CN_OK);
    CN_CHECK(check.op == PLAN_CATALOG_CHECK_GRAPH && writes == 0 && reads == 2);
    exec_funcs_close(funcs);
}

/* The instance of the default graph, in which a statement with no store to ask runs. */
enum : uint64_t { BOUND_GRAPH = 1 };

/* The Scan, PathSearch and UpdateQuads of three statements carry the statement's bound graph. */
static void bound_graph_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    plan_ref root = 0;
    uint32_t stubs = 0;
    struct plan_node node;
    struct plan_scan scan = {0};
    struct plan_path_search search = {0};
    struct plan_update_quads update = {0};
    const char *scan_text = "SELECT ?s { ?s <p> ?o }";
    CN_CHECK(sparql_test_compile_stubbed(test, funcs, scan_text, strlen(scan_text), &root, &stubs) == CN_OK);
    CN_CHECK(find_node(test, root, PLAN_OP_SCAN, &node) != 0 && read_params(test, &node, &scan, sizeof scan));
    CN_CHECK(scan.graph == BOUND_GRAPH);
    const char *path_text = "SELECT ?s { ?s <p>* ?o }";
    CN_CHECK(sparql_test_compile_stubbed(test, funcs, path_text, strlen(path_text), &root, &stubs) == CN_OK);
    CN_CHECK(find_node(test, root, PLAN_OP_PATH_SEARCH, &node) != 0 &&
             read_params(test, &node, &search, sizeof search));
    CN_CHECK(search.graph == BOUND_GRAPH);
    const char *update_text = "INSERT DATA { <a> <b> <c> }";
    CN_CHECK(sparql_test_compile(test, funcs, update_text, strlen(update_text), &root, nullptr) == CN_OK);
    CN_CHECK(find_node(test, root, PLAN_OP_UPDATE_QUADS, &node) != 0 &&
             read_params(test, &node, &update, sizeof update));
    CN_CHECK(update.graph == BOUND_GRAPH);
    exec_funcs_close(funcs);
}

/* The first call under ref, depth first, copied into out. */
static bool first_call(struct plan_test *test, plan_ref ref, struct plan_expr *out)
{
    struct plan_expr *expr = nullptr;
    if (ref == 0 || plan_arena_pin(&test->arena, ref, (void **)&expr) != CN_OK) return false;
    struct plan_expr copy = *expr;
    plan_arena_unpin(&test->arena, ref);
    if (copy.kind == PLAN_EXPR_CALL) {
        *out = copy;
        return true;
    }
    for (uint32_t i = 0; i < copy.child_count; i++) {
        plan_ref child = 0;
        if (plan_list_get(&test->arena, copy.children, i, &child) == CN_OK && first_call(test, child, out)) return true;
    }
    return false;
}

/* The first call under the projected items of ref, searching the Projects below ref, copied into out. */
static bool call_under(struct plan_test *test, plan_ref ref, struct plan_expr *out, uint32_t depth)
{
    struct plan_node *node = nullptr;
    if (depth == 0 || plan_node_pin(&test->arena, ref, &node) != CN_OK) return false;
    struct plan_node copy = *node;
    plan_node_unpin(&test->arena, ref);
    if (copy.op == PLAN_OP_PROJECT) {
        struct plan_project project;
        if (!read_params(test, &copy, &project, sizeof project)) return false;
        for (uint64_t i = 0;; i++) {
            plan_ref item = 0;
            if (plan_list_get(&test->arena, project.items, i, &item) != CN_OK) break;
            if (first_call(test, item, out)) return true;
        }
    }
    for (uint32_t i = 0; i < copy.child_count; i++) {
        plan_ref child = 0;
        if (plan_list_get(&test->arena, copy.children, i, &child) == CN_OK && call_under(test, child, out, depth - 1))
            return true;
    }
    return false;
}

/* Whether the second argument of the call is the IRI constant want. */
static bool second_arg_iri(struct plan_test *test, const struct plan_expr *call, const char *want)
{
    plan_ref ref = 0;
    struct plan_expr *expr = nullptr;
    if (plan_list_get(&test->arena, call->children, 1, &ref) != CN_OK) return false;
    if (plan_arena_pin(&test->arena, ref, (void **)&expr) != CN_OK) return false;
    struct plan_expr copy = *expr;
    plan_arena_unpin(&test->arena, ref);
    if (copy.kind != PLAN_EXPR_CONST) return false;
    const uint8_t *bytes = nullptr;
    if (plan_arena_pin(&test->arena, copy.arg, (void **)&bytes) != CN_OK) return false;
    base_cursor cur = {bytes, bytes + copy.aux};
    val_ref value;
    bool decoded = val_decode(&cur, &value);
    plan_arena_unpin(&test->arena, copy.arg);
    return decoded && value.tag == FMT_TAG_IRI && value.u.s.len == strlen(want) &&
           memcmp(value.u.s.ptr, want, strlen(want)) == 0;
}

/* IRI(x) and URI(x) take the BASE IRI as a second argument when the query declares one, and have only one argument
 * otherwise. */
static void iri_base_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const struct {
        const char *text;
        const char *base; /* nullptr when the query has no BASE */
    } cases[] = {
        {"BASE <http://example.org/dir/> SELECT (IRI(\"x\") AS ?v) WHERE {}", "http://example.org/dir/"},
        {"BASE <http://example.org/dir/> SELECT (URI(\"x\") AS ?v) WHERE {}", "http://example.org/dir/"},
        {"SELECT (IRI(\"x\") AS ?v) WHERE {}", nullptr},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        plan_ref root = 0;
        uint32_t stubs = 0;
        struct plan_expr call;
        cn_status status =
            sparql_test_compile_stubbed(test, funcs, cases[i].text, strlen(cases[i].text), &root, &stubs);
        bool ok = status == CN_OK && call_under(test, root, &call, 16) &&
                  call.child_count == (cases[i].base != nullptr ? 2u : 1u) &&
                  (cases[i].base == nullptr || second_arg_iri(test, &call, cases[i].base));
        if (!ok) printf("  %s: status %u %s\n", cases[i].text, status, test->base.error.message);
        CN_CHECK(ok);
    }
    // RFC 3986 5.4: a second BASE resolves against the first, and IRI() reads the result.
    static const char *const resolved[][2] = {
        {"g:h", "g:h"},
        {"g", "http://a/b/c/g"},
        {"./g", "http://a/b/c/g"},
        {"g/", "http://a/b/c/g/"},
        {"/g", "http://a/g"},
        {"//g", "http://g"},
        {"?y", "http://a/b/c/d;p?y"},
        {"g?y", "http://a/b/c/g?y"},
        {"#s", "http://a/b/c/d;p?q#s"},
        {"g#s", "http://a/b/c/g#s"},
        {"g?y#s", "http://a/b/c/g?y#s"},
        {";x", "http://a/b/c/;x"},
        {"g;x", "http://a/b/c/g;x"},
        {"g;x?y#s", "http://a/b/c/g;x?y#s"},
        {"", "http://a/b/c/d;p?q"},
        {".", "http://a/b/c/"},
        {"./", "http://a/b/c/"},
        {"..", "http://a/b/"},
        {"../", "http://a/b/"},
        {"../g", "http://a/b/g"},
        {"../..", "http://a/"},
        {"../../", "http://a/"},
        {"../../g", "http://a/g"},
        {"../../../g", "http://a/g"},
        {"../../../../g", "http://a/g"},
        {"/./g", "http://a/g"},
        {"/../g", "http://a/g"},
        {"g.", "http://a/b/c/g."},
        {".g", "http://a/b/c/.g"},
        {"g..", "http://a/b/c/g.."},
        {"..g", "http://a/b/c/..g"},
        {"./../g", "http://a/b/g"},
        {"./g/.", "http://a/b/c/g/"},
        {"g/./h", "http://a/b/c/g/h"},
        {"g/../h", "http://a/b/c/h"},
        {"g;x=1/./y", "http://a/b/c/g;x=1/y"},
        {"g;x=1/../y", "http://a/b/c/y"},
        {"g?y/./x", "http://a/b/c/g?y/./x"},
        {"g?y/../x", "http://a/b/c/g?y/../x"},
        {"g#s/./x", "http://a/b/c/g#s/./x"},
        {"g#s/../x", "http://a/b/c/g#s/../x"},
        {"http:g", "http:g"},
    };
    for (size_t i = 0; i < sizeof resolved / sizeof resolved[0]; i++) {
        char text[160];
        int n = snprintf(text, sizeof text, "BASE <http://a/b/c/d;p?q> BASE <%s> SELECT (IRI(\"x\") AS ?v) WHERE {}",
                         resolved[i][0]);
        plan_ref root = 0;
        uint32_t stubs = 0;
        struct plan_expr call;
        cn_status status = sparql_test_compile_stubbed(test, funcs, text, (size_t)n, &root, &stubs);
        bool ok = status == CN_OK && call_under(test, root, &call, 16) && call.child_count == 2 &&
                  second_arg_iri(test, &call, resolved[i][1]);
        if (!ok) printf("  %s: status %u %s\n", text, status, test->base.error.message);
        CN_CHECK(ok);
    }
    exec_funcs_close(funcs);
}

static void bnode_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const struct lower_case_row cases[] = {
        {"CONSTRUCT { _:x <e:p> ?o . _:x <e:q> ?s } WHERE { ?s <e:p> ?o }",
         "0Result 1Distinct 2ConstructGraph 3Project 4Scan"},
        {"CONSTRUCT { _:x <e:p> ?o . _:y <e:q> ?s } WHERE { ?s <e:p> ?o }",
         "0Result 1Distinct 2ConstructGraph 3Project 4Scan"},
        {"SELECT (BNODE(\"a\") AS ?x) (BNODE(\"a\") AS ?y) (BNODE(\"b\") AS ?z) WHERE {}",
         "0Result 1Project 2Project 3Project 4Project 5Project 6Project 7Project 8Values"},
        {"SELECT (BNODE() AS ?x) WHERE {}", "0Result 1Project 2Project 3Values"},
        {"SELECT (BNODE(?o) AS ?x) WHERE { ?s <e:p> ?o }", "0Result 1Project 2Project 3Project 4Scan"},
        {"SELECT ?s WHERE { ?s <e:p> ?o OPTIONAL { ?s <e:q> ?v FILTER(BNODE(?v) != BNODE(?o)) } }",
         "0Result 1Project 2Project 3Join 4Scan 4Project 5Project 6Scan"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        plan_ref root = 0;
        uint32_t stubs = 0;
        cn_status status =
            sparql_test_compile_stubbed(test, funcs, cases[i].text, strlen(cases[i].text), &root, &stubs);
        bool ok = status == CN_OK && plan_test_shape_is(test, root, cases[i].shape);
        if (!ok) printf("  %s: status %u %s\n", cases[i].text, status, test->base.error.message);
        CN_CHECK(ok);
    }
    static const struct {
        const char *text;
        const char *message; /* a part of the error message */
    } refused[] = {
        {"DELETE { _:x <e:p> ?o } WHERE { ?s <e:p> ?o }", "cannot appear in a DELETE"},
        {"DELETE DATA { _:x <e:p> <e:o> }", "cannot appear in a DELETE"},
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        plan_ref root = 0;
        cn_status status = sparql_test_compile(test, funcs, refused[i].text, strlen(refused[i].text), &root, nullptr);
        bool ok = status != CN_OK && strstr(test->base.error.message, refused[i].message) != nullptr;
        if (!ok) printf("  %s: status %u %s\n", refused[i].text, status, test->base.error.message);
        CN_CHECK(ok);
    }
    exec_funcs_close(funcs);
}

static void run(void (*body)(void *, uint32_t, int *), int *failed)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_sparql_lower_shapes)
{
    run(shapes_body, failed);
}

CN_TEST(u_sparql_update_request)
{
    run(update_body, failed);
}

CN_TEST(u_sparql_refusals)
{
    run(refusals_body, failed);
}

CN_TEST(u_sparql_big_integer_token)
{
    run(big_integer_body, failed);
}

CN_TEST(u_sparql_escape_prepass)
{
    run(escape_body, failed);
}

CN_TEST(u_sparql_lang_case)
{
    run(lang_case_body, failed);
}

CN_TEST(u_sparql_graph_scope)
{
    run(graph_scope_body, failed);
}

CN_TEST(u_sparql_iri_base)
{
    run(iri_base_body, failed);
}

CN_TEST(u_sparql_bound_graph)
{
    run(bound_graph_body, failed);
}

CN_TEST(u_sparql_bnode_template)
{
    run(bnode_body, failed);
}

struct name_bytes {
    const char *ptr;
    size_t len;
};

/* The pattern with each '#' replaced by a's bytes and each '@' by b's, in a malloc'd text of *len bytes. */
static char *expand(const char *pattern, struct name_bytes a, struct name_bytes b, size_t *len)
{
    size_t slots = 0;
    for (const char *p = pattern; *p != 0; p++) slots += *p == '#' || *p == '@';
    const size_t most = a.len > b.len ? a.len : b.len;
    char *text = malloc(strlen(pattern) + slots * most + 1);
    if (text == nullptr) return nullptr;
    size_t n = 0;
    for (const char *p = pattern; *p != 0; p++) {
        const struct name_bytes *name = *p == '#' ? &a : *p == '@' ? &b : nullptr;
        if (name == nullptr) {
            text[n++] = *p;
            continue;
        }
        memcpy(text + n, name->ptr, name->len);
        n += name->len;
    }
    text[n] = 0;
    *len = n;
    return text;
}

/* The column count of the Result and the length of its longest name. False when the plan has no Result. */
static bool result_names(struct plan_test *test, plan_ref root, uint64_t *count, uint64_t *longest)
{
    struct plan_node node;
    struct plan_result result;
    if (find_node(test, root, PLAN_OP_RESULT, &node) == 0 || !read_params(test, &node, &result, sizeof result))
        return false;
    *longest = 0;
    if (plan_list_count(&test->arena, result.names, count) != CN_OK) return false;
    for (uint64_t i = 0; i < *count; i++) {
        plan_ref ref = 0;
        void *bytes = nullptr;
        struct plan_name name;
        if (plan_list_get(&test->arena, result.names, i, &ref) != CN_OK) return false;
        if (plan_arena_pin(&test->arena, ref, &bytes) != CN_OK) return false;
        memcpy(&name, bytes, sizeof name);
        plan_arena_unpin(&test->arena, ref);
        if (name.len > *longest) *longest = name.len;
    }
    return true;
}

static bool compiles_with_names(struct plan_test *test, const char *text, size_t len, uint64_t count, uint64_t longest)
{
    plan_ref root = 0;
    uint64_t got_count = 0, got_longest = 0;
    cn_status status = sparql_test_compile(test, nullptr, text, len, &root, nullptr);
    return status == CN_OK && result_names(test, root, &got_count, &got_longest) && got_count == count &&
           got_longest == longest;
}

static bool refused_by_label_scope(struct plan_test *test, const char *text, size_t len)
{
    plan_ref root = 0;
    cn_status status = sparql_test_compile(test, nullptr, text, len, &root, nullptr);
    return status == CN_ERR_SEMANTIC && strstr(test->base.error.message, "already used") != nullptr;
}

struct long_case {
    const char *pattern; /* '#' stands for a and '@' for b */
    struct name_bytes a, b;
    uint64_t count, longest; /* the Result's column count and its longest name, for a request that compiles */
    bool refused;            /* a blank node label shared by two graph patterns, refused */
};

/* Names above 1,000 bytes are variables, prefixes and labels: two uses of one name share its column, names that
 * differ only in their last byte stay apart, a prefixed name reads its long prefix, and a label shared by two graph
 * patterns is refused as a short one is. */
static void long_names_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    enum : size_t { LONG = 100000 };
    char *v = malloc(LONG), *w = malloc(LONG), *z = malloc(LONG), *p = malloc(LONG), *b = malloc(LONG);
    bool ok = v != nullptr && w != nullptr && z != nullptr && p != nullptr && b != nullptr;
    if (ok) {
        memset(v, 'v', LONG);
        memset(p, 'p', LONG);
        memset(b, 'b', LONG);
        memset(w, 'a', LONG - 1);
        memset(z, 'a', LONG - 1);
        w[LONG - 1] = 'x';
        z[LONG - 1] = 'y';
    }
    const struct name_bytes var = {v, LONG}, last_x = {w, LONG}, last_y = {z, LONG}, prefix = {p, LONG},
                            label = {b, LONG}, short_label = {"bb", 2};
    const struct long_case cases[] = {
        {"SELECT * { ?# <p> ?o . ?# <q> ?x }", var, var, 3, LONG, false},
        {"SELECT * { ?# <p> ?o . ?@ <q> ?o }", last_x, last_y, 3, LONG, false},
        {"PREFIX #: <http://e/> SELECT * { #:x <p> ?o }", prefix, prefix, 1, 1, false},
        {"SELECT * { _:# <p> ?o . _:# <q> ?x }", label, label, 2, 1, false},
        {"SELECT * { { _:# <p> ?o } UNION { _:# <q> ?x } }", label, label, 0, 0, true},
        {"SELECT * { { _:# <p> ?o } UNION { _:# <q> ?x } }", short_label, short_label, 0, 0, true},
    };
    for (size_t i = 0; ok && i < sizeof cases / sizeof cases[0]; i++) {
        size_t len = 0;
        char *text = expand(cases[i].pattern, cases[i].a, cases[i].b, &len);
        ok = text != nullptr;
        if (ok && cases[i].refused)
            ok = refused_by_label_scope(test, text, len);
        else if (ok)
            ok = compiles_with_names(test, text, len, cases[i].count, cases[i].longest);
        if (!ok) printf("  %s\n", cases[i].pattern);
        free(text);
    }
    free(v);
    free(w);
    free(z);
    free(p);
    free(b);
    CN_CHECK(ok);
}

CN_TEST(u_sparql_long_names)
{
    run(long_names_body, failed);
}

static uint32_t linear_n;
static uint8_t linear_form;
static uint64_t linear_peak;

/* Compiles linear_n repeats of one triple pattern (form 0) or one update operation (form 1), and keeps the peak temp
 * extents in linear_peak. */
static void linear_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static char text[1 << 18];
    static const char *const forms[2][3] = {{"SELECT * { ?s ?p ?o", " . ?s ?p ?o", " }"},
                                            {"INSERT DATA { <a> <b> <c> }", " ; INSERT DATA { <a> <b> <c> }", ""}};
    const char *const *form = forms[linear_form];
    size_t n = (size_t)snprintf(text, sizeof text, "%s", form[0]);
    for (uint32_t i = 1; i < linear_n; i++) n += (size_t)snprintf(text + n, sizeof text - n, "%s", form[1]);
    n += (size_t)snprintf(text + n, sizeof text - n, "%s", form[2]);
    plan_ref root = 0;
    CN_CHECK(sparql_test_compile(test, nullptr, text, n, &root, nullptr) == CN_OK);
    struct tmp_stats stats;
    tmp_space_stats(test->base.space, &stats);
    linear_peak = stats.extents_peak;
}

/* Four times the repeats of a right-recursive rule ('.' in a basic graph pattern, ';' between updates) take at most
 * about four times the temp, because no level copies the items of the levels inside it. */
CN_TEST(u_sparql_temp_linear)
{
    for (linear_form = 0; linear_form < 2; linear_form++) {
        uint64_t peaks[2] = {0};
        for (uint32_t i = 0; i < 2; i++) {
            linear_n = i == 0 ? 400 : 1600;
            run(linear_body, failed);
            peaks[i] = linear_peak;
        }
        if (peaks[1] > 9 * peaks[0] / 2)
            printf("  form %u: %llu then %llu extents\n", linear_form, (unsigned long long)peaks[0],
                   (unsigned long long)peaks[1]);
        CN_CHECK(peaks[1] <= 9 * peaks[0] / 2);
    }
}
