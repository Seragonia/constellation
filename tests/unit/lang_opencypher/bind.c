/* c_cypher_tck_bind: every TCK statement compiles through the core driver, or fails with the TCK's exact error, or
 * waits for a function or procedure exec has not registered yet.
 * u_cypher_bind_shapes: the plan shape of each clause family.
 * u_cypher_bind_deep: 20,000-deep expressions and subqueries bind without recursion, in bounded turns.
 * u_cypher_bind_graph: every read and write of the plan names the statement's graph.
 * u_cypher_bind_operator: an operator procedure becomes its own node with its write effects.
 * u_cypher_bind_merge: subqueries in MERGE's values and ON actions on expressions, with their columns.
 * u_cypher_bind_grouping: subqueries beside an aggregate group on their value and read only grouping keys.
 * u_cypher_bind_inline: subqueries that read comprehension variables run inline, in a Project of their own.
 * u_cypher_bind_search: selectors, shortestPath and quantified paths lower into one PathSearch automaton, whose
 *   tests, subqueries among them, run in the search before its selection.
 * u_cypher_copy_parse: COPY ... FROM forms lower to CopyFrom with their items and options; COPY, OPTIONS and FROM stay
 * names. u_cypher_copy_errors: each bind error of COPY is CN_ERR_SEMANTIC and names its key. */
#include "cypher_test.h"

#include "exec.h"

#include <stdio.h>

static uint32_t last_turns; // turns the last compile_n took

/* Compiles len bytes of text with the registry funcs. *root is the plan on success. */
static cn_status compile_n(struct plan_test *test, const struct exec_funcs *funcs, const char *text, size_t len,
                           plan_ref *root)
{
    static struct lang_compile compile; // holds the scanner and parser, larger than a test frame may be
    struct exec_ctx ctx = {.run = test->base.ctx, .arena = &test->arena, .funcs = funcs};
    cn_slice bytes = {(const uint8_t *)text, len};
    struct base_src src = base_src_slice(&bytes);
    test->base.error = (struct base_error){0};
    cn_status status = exec_lobs_open(&ctx.lobs, &test->base.ctx);
    if (status == CN_OK) status = lang_compile_open(&compile, &ctx, CN_LANG_OPENCYPHER, &src, nullptr);
    bool done = false;
    last_turns = 0;
    while (status == CN_OK && !done) {
        last_turns++;
        status = lang_compile_step(&compile, &done);
        plan_arena_unpin_all(&test->arena);
    }
    *root = status == CN_OK ? lang_compile_result(&compile) : 0;
    lang_compile_close(&compile);
    if (ctx.lobs != nullptr) exec_lobs_close(ctx.lobs);
    return status;
}

static bool blocked(const struct base_error *error)
{
    return strcmp(error->language_code, "SyntaxError.UnknownFunction") == 0 ||
           strcmp(error->language_code, "ProcedureError.ProcedureNotFound") == 0 ||
           strstr(error->message, "not registered yet") != nullptr;
}

/* Compiles text and compares the shape of the plan with want. */
static bool shape_of(struct plan_test *test, const struct exec_funcs *funcs, const char *text, const char *want)
{
    plan_ref root = 0;
    cn_status status = compile_n(test, funcs, text, strlen(text), &root);
    if (status != CN_OK) {
        printf("  %s: status %u %s\n", text, status, test->base.error.message);
        return false;
    }
    if (plan_test_shape_is(test, root, want)) return true;
    printf("  for %s\n", text);
    return false;
}

struct row_flags {
    uint16_t op;
    uint8_t row_order;
    uint8_t null_target;
    bool seen;
};

static cn_status flags_row(void *ctx, const struct plan_explain_row *row)
{
    struct row_flags *flags = ctx;
    if (row->op != flags->op || flags->seen) return CN_OK;
    flags->seen = true;
    flags->row_order = row->row_order;
    flags->null_target = row->null_target;
    return CN_OK;
}

/* Compiles text. The first node of oper must have row_order and null_target. */
static bool flags_of(struct plan_test *test, const struct exec_funcs *funcs, const char *text, uint16_t oper,
                     uint8_t row_order, uint8_t null_target)
{
    plan_ref root = 0;
    struct row_flags flags = {.op = oper};
    if (compile_n(test, funcs, text, strlen(text), &root) != CN_OK) return false;
    if (plan_explain(&test->arena, root, 0, flags_row, &flags) != CN_OK) return false;
    if (flags.seen && flags.row_order == row_order && flags.null_target == null_target) return true;
    printf("  %s: row order %u, null target %u\n", text, flags.row_order, flags.null_target);
    return false;
}

/* Opens the registry with count(x) as an aggregate, which the binder needs but exec may not register yet. */
static cn_status funcs_with_count(struct plan_test *test, struct exec_funcs **funcs)
{
    static const struct exec_agg_vtab never = {0};
    const struct func_entry count = {.name = "count",
                                     .impl = &never,
                                     .name_len = 5,
                                     .langs = 1u << CN_LANG_OPENCYPHER,
                                     .argc_min = 1,
                                     .argc_max = 1,
                                     .kind = FUNC_AGGREGATE};
    CN_TRY(exec_funcs_open(funcs, test->base.ctx.runtime, test->base.ctx.account));
    cn_status status = exec_func_register(*funcs, &count);
    if (status == CN_OK || status == CN_ERR_ARGUMENT) return CN_OK;
    exec_funcs_close(*funcs);
    return status;
}

static void shapes_body(void *arg, uint32_t, int *failed)
{
    static const char *const cases[][2] = {
        {"MATCH (n:L) RETURN n.p AS p", "0Result 1Project 2Scan"},
        {"MATCH p = shortestPath((a)-[*]-(b)) RETURN p", "0Result 1Project 2PathSearch 3Scan"},
        {"MATCH ((a)-->(b))+ RETURN a", "0Result 1Project 2PathSearch 3Scan"},
        {"MATCH (a)-[r:T]->(b) WHERE a.x = 1 RETURN b", "0Result 1Project 2Filter 3Expand 4Scan"},
        {"OPTIONAL MATCH (n) RETURN n", "0Result 1Project 2Apply 3Argument 3Project 4Scan 5Argument"},
        {"UNWIND [1, 2] AS x WITH x WHERE x > 1 RETURN x ORDER BY x LIMIT 1",
         "0Result 1Project 2Limit 3Sort 4Project 5Project 6Filter 7Project 8Unwind 9Argument"},
        {"MATCH (n) RETURN DISTINCT n.k AS k ORDER BY k", "0Result 1Sort 2Distinct 3Project 4Scan"},
        // Inside a sub-plan, an aggregation without a grouping key gives a row for every outer row: its Aggregate has
        // no key and is under an Apply that puts the outer row in front. With a key, it groups on the outer row too.
        {"MATCH (n) CALL { WITH n MATCH (n)-->(m) RETURN count(m) AS c } RETURN c",
         "0Result 1Project 2Apply 3Scan 3Project 4Project 5Apply 6Argument 6Aggregate 7Expand 8Project 9Argument"},
        {"MATCH (n) CALL { WITH n MATCH (n)-->(m) RETURN m.k AS k, count(m) AS c } RETURN c",
         "0Result 1Project 2Apply 3Scan 3Project 4Project 5Aggregate 6Expand 7Project 8Argument"},
        {"RETURN 1 AS x UNION RETURN 2 AS x", "0Result 1Distinct 2Union 3Project 4Argument 3Project 4Argument"},
        {"MATCH (n) WHERE EXISTS { (n)-->() } RETURN n", "0Result 1Project 2Filter 3Apply 4Scan 4Expand 5Argument"},
        {"CALL { MATCH (n) RETURN n } RETURN n", "0Result 1Project 2Apply 3Argument 3Project 4Scan 5Argument"},
        {"CREATE (a:A {k: 1})-[:T]->(b) RETURN a", "0Result 1Project 2Create 3Argument"},
        {"MERGE (n:L {k: 1}) ON CREATE SET n.c = 1 RETURN n",
         "0Result 1Project 2Apply 3Argument 3Merge 4Eager3 5Project 6Filter 7Scan 8Argument"},
        {"MATCH (a), (b) MERGE (a)-[r:T]->(b) RETURN r",
         "0Result 1Project 2Apply 3Eager3 4Scan 5Scan 3Merge 4Eager3 5Project 6Expand 7Argument"},
        {"MATCH (n) SET n.k = 1, n:L REMOVE n.j DETACH DELETE n",
         "0Result 1Delete 2Eager3 3RemoveProperty 4Eager3 5SetLabels 6Eager3 7SetProperty 8Eager3 9Scan"},
        {"MATCH (a)-[r:T* {k: a.k}]->(b) RETURN b", "0Result 1Project 2Filter 3PathSearch 4Scan"},
        {"MATCH (a)-[:T]->(b) SET (CASE WHEN a.k = 1 THEN a ELSE b END).k = 1, [b][0]:L",
         "0Result 1SetLabels 2Eager3 3SetProperty 4Eager3 5Project 6Expand 7Scan"},
        {"MATCH (n) CREATE (a {k: EXISTS { (n)-->() }})-[:T {j: n.k}]->(b) RETURN a, b",
         "0Result 1Project 2Project 3Create 4Eager3 5Apply 6Scan 6Expand 7Argument"},
        // The relationship reads a property of a, which the same clause makes, so a second Create runs over the first.
        {"MATCH (n) CREATE (a {k: EXISTS { (n)-->() }})-[:T {j: a.k}]->(b) RETURN a, b",
         "0Result 1Project 2Project 3Create 4Eager3 5Create 6Eager3 7Apply 8Scan 8Expand 9Argument"},
        {"MATCH (n) RETURN n.k AS k ORDER BY EXISTS { (n)-->() }",
         "0Result 1Project 2Sort 3Apply 4Project 5Scan 4Expand 5Argument"},
        {"MATCH (n) RETURN DISTINCT n AS m ORDER BY EXISTS { (m)-->() }",
         "0Result 1Project 2Sort 3Apply 4Distinct 5Project 6Scan 4Expand 5Argument"},
        {"FOREACH (x IN [1] | CREATE (:L {k: x}))", "0Result 1Apply 2Argument 2Aggregate 3Create 4Unwind 5Argument"},
        {"MATCH (a) MERGE (n:L {k: EXISTS { (a)-->() }}) RETURN n",
         "0Result 1Project 2Apply 3Eager3 4Apply 5Scan 5Expand 6Argument 3Merge 4Eager3 5Project 6Filter 7Apply 8Scan "
         "9Argument 8Expand 9Argument"},
        {"MERGE (n:L) ON CREATE SET n.c = EXISTS { (n)-->() } RETURN n",
         "0Result 1Project 2Apply 3Argument 3SetProperty 4Eager3 5Apply 6Eager1 7Project 8Merge 9Eager3 10Project "
         "11Scan "
         "12Argument 6Expand 7Argument"},
        {"MATCH (a) MERGE (n:L) ON MATCH SET (CASE WHEN a.k = 1 THEN a ELSE n END).k = 1",
         "0Result 1Apply 2Eager3 3Scan 2Project 3SetProperty 4Eager3 5Project 6Eager1 7Apply 8Argument 8Merge 9Eager3 "
         "10Project 11Scan 12Argument"},
        {"MATCH (n) RETURN n, count(n) > 0 AND EXISTS { (n)-->() } AS x",
         "0Result 1Project 2Aggregate 3Apply 4Scan 4Expand 5Argument"},
        {"MATCH (n) RETURN [x IN [1, 2] WHERE EXISTS { (n)-[{k: x}]->() }] AS l",
         "0Result 1Project 2Project 3Scan 3Filter 4Expand 5Argument"},
    };
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    if (funcs_with_count(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (!shape_of(test, funcs, cases[i][0], cases[i][1])) *failed = 1;
    if (!flags_of(test, funcs, "MERGE (n:L {k: 1}) RETURN n", PLAN_OP_MERGE, PLAN_ROW_ORDER_SEQUENCE,
                  PLAN_NULL_ERROR) ||
        !flags_of(test, funcs, "MATCH (n) SET n.k = 1", PLAN_OP_SET_PROPERTY, PLAN_ROW_ORDER_SEQUENCE, 0) ||
        !flags_of(test, funcs, "MANDATORY MATCH (n) RETURN n", PLAN_OP_APPLY, 0, PLAN_NULL_ERROR))
        *failed = 1;
    exec_funcs_close(funcs);
}

struct text_buf {
    char *bytes;
    size_t len;
};

static void append(struct text_buf *buf, const char *text, uint32_t times)
{
    for (uint32_t i = 0; i < times; i++)
        for (const char *chr = text; *chr != 0; chr++) buf->bytes[buf->len++] = *chr;
}

/* Lists, sums and EXISTS subqueries 20,000 deep bind with no recursion. */
static void deep_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    enum : uint32_t { DEPTH = 20000, FORM_BYTES = 64 };
    static const char *const forms[][5] = {
        {"RETURN ", "[", "1", "]", " AS x"},
        {"RETURN ", "1 + (", "1", ")", " AS x"},
        {"MATCH (n) WHERE ", "EXISTS { MATCH (n) WHERE ", "true", " }", " RETURN n"},
    };
    struct exec_funcs *funcs = nullptr;
    if (exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) != CN_OK) {
        *failed = 1;
        return;
    }
    for (uint32_t form = 0; form < sizeof forms / sizeof forms[0]; form++) {
        struct text_buf buf = {malloc((size_t)DEPTH * FORM_BYTES), 0};
        if (buf.bytes == nullptr) {
            *failed = 1;
            break;
        }
        append(&buf, forms[form][0], 1);
        append(&buf, forms[form][1], DEPTH);
        append(&buf, forms[form][2], 1);
        append(&buf, forms[form][3], DEPTH);
        append(&buf, forms[form][4], 1);
        plan_ref root = 0;
        cn_status status = compile_n(test, funcs, buf.bytes, buf.len, &root);
        free(buf.bytes);
        if (status != CN_OK || last_turns < 3) {
            printf("  form %u, %u turns: status %u %s\n", form, last_turns, status, test->base.error.message);
            *failed = 1;
        }
    }
    // String literals past the inline limit and just under it go through val's builder.
    static const uint32_t lengths[] = {DEPTH, FMT_INLINE_VALUE_MAX - 4};
    for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; i++) {
        struct text_buf buf = {malloc((size_t)lengths[i] + FORM_BYTES), 0};
        if (buf.bytes == nullptr) {
            *failed = 1;
            break;
        }
        append(&buf, "RETURN '", 1);
        append(&buf, "a", lengths[i]);
        append(&buf, "' AS x", 1);
        plan_ref root = 0;
        cn_status status = compile_n(test, funcs, buf.bytes, buf.len, &root);
        free(buf.bytes);
        if (status != CN_OK) {
            printf("  string of %u: status %u %s\n", lengths[i], status, test->base.error.message);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

/* The graph that each node of the plan under root reads or writes. The fixed stack is large enough for tests. */
static bool graphs_are(struct plan_test *test, plan_ref root, uint64_t want, uint32_t *checked)
{
    enum { STACK = 256 };
    plan_ref stack[STACK];
    uint32_t depth = 0;
    stack[depth++] = root;
    while (depth > 0) {
        plan_ref ref = stack[--depth];
        struct plan_node *pinned = nullptr;
        if (plan_node_pin(&test->arena, ref, &pinned) != CN_OK) return false;
        struct plan_node node = *pinned;
        plan_node_unpin(&test->arena, ref);
        uint64_t graph = want;
        void *params = nullptr;
        bool has_graph = node.op == PLAN_OP_SCAN || node.op == PLAN_OP_EXPAND || node.op == PLAN_OP_PATH_SEARCH ||
                         node.op == PLAN_OP_CREATE || node.op == PLAN_OP_SET_PROPERTY || node.op == PLAN_OP_DELETE ||
                         node.op == PLAN_OP_MERGE || node.op == PLAN_OP_PROCEDURE_CALL;
        if (has_graph && plan_arena_pin(&test->arena, node.params, &params) == CN_OK) {
            switch (node.op) {
            case PLAN_OP_SCAN: graph = ((struct plan_scan *)params)->graph; break;
            case PLAN_OP_EXPAND: graph = ((struct plan_expand *)params)->graph; break;
            case PLAN_OP_PATH_SEARCH: graph = ((struct plan_path_search *)params)->graph; break;
            case PLAN_OP_DELETE: graph = ((struct plan_delete *)params)->graph; break;
            case PLAN_OP_MERGE: graph = ((struct plan_merge *)params)->graph; break;
            case PLAN_OP_PROCEDURE_CALL: graph = ((struct plan_procedure_call *)params)->graph; break;
            default: graph = ((struct plan_writes *)params)->graph; break;
            }
            plan_arena_unpin(&test->arena, node.params);
            ++*checked;
        }
        if (graph != want) {
            printf("  op %u reads graph %llu\n", node.op, (unsigned long long)graph);
            return false;
        }
        for (uint32_t i = 0; i < node.child_count && depth < STACK; i++)
            if (plan_list_get(&test->arena, node.children, i, &stack[depth++]) != CN_OK) return false;
    }
    return true;
}

static void graph_body(void *arg, uint32_t, int *failed)
{
    static const char *const texts[] = {
        "MATCH (a)-[r:T]->(b), (b)-[*1..2]->(c) SET a.k = 1 CREATE (a)-[:U]->(c) DELETE r",
        "MERGE (n:L {k: 1}) RETURN n",
    };
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    if (exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) != CN_OK) {
        *failed = 1;
        return;
    }
    for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
        plan_ref root = 0;
        uint32_t checked = 0;
        cn_status status = compile_n(test, funcs, texts[i], strlen(texts[i]), &root);
        if (status != CN_OK || !graphs_are(test, root, 1, &checked) || checked < 2) {
            printf("  %s: status %u, %u nodes checked\n", texts[i], status, checked);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

static cn_status operator_row(void *ctx, const struct plan_explain_row *row)
{
    if (row->op == PLAN_OP_ANALYZE && row->writes > 0) *(bool *)ctx = true;
    return CN_OK;
}

static void operator_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    plan_ref root = 0;
    bool found = false;
    if (exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) != CN_OK) {
        *failed = 1;
        return;
    }
    cn_status status = compile_n(test, funcs, "CALL db.analyze()", strlen("CALL db.analyze()"), &root);
    if (status == CN_OK) status = plan_explain(&test->arena, root, 0, operator_row, &found);
    if (status != CN_OK || !found) {
        printf("  CALL db.analyze(): status %u %s, Analyze with writes %d\n", status, test->base.error.message, found);
        *failed = 1;
    }
    // A procedure that reads the graph sees the statement's earlier writes, so an Eager stands between them.
    static const struct func_entry reads = {.name = "t.reads",
                                            .impl = &reads,
                                            .name_len = 7,
                                            .langs = 1u << CN_LANG_OPENCYPHER,
                                            .kind = FUNC_PROCEDURE_TABLE,
                                            .error_rule = FUNC_ERR_ANY,
                                            .side_effect = FUNC_FX_READS};
    if (exec_func_register(funcs, &reads) != CN_OK ||
        !shape_of(test, funcs, "CREATE (:X) WITH 1 AS one CALL t.reads() RETURN one",
                  "0Result 1Project 2ProcedureCall 3Eager1 4Project 5Create 6Argument")) {
        printf("  the reading procedure does not wait for the CREATE\n");
        *failed = 1;
    }
    exec_funcs_close(funcs);
}

/* The first oper node that a pre-order walk under root meets, or 0, with the reference of its parameters in *params. */
static plan_ref node_of(struct plan_test *test, plan_ref root, uint16_t oper, plan_ref *params)
{
    enum { STACK = 64 };
    plan_ref stack[STACK];
    uint32_t depth = 0;
    stack[depth++] = root;
    while (depth > 0) {
        plan_ref ref = stack[--depth];
        struct plan_node *pinned = nullptr;
        if (plan_node_pin(&test->arena, ref, &pinned) != CN_OK) return 0;
        struct plan_node node = *pinned;
        plan_node_unpin(&test->arena, ref);
        *params = node.params;
        if (node.op == oper) return ref;
        for (uint32_t i = 0; i < node.child_count && depth < STACK; i++)
            if (plan_list_get(&test->arena, node.children, i, &stack[depth++]) != CN_OK) return 0;
    }
    return 0;
}

/* The parameters of that node, copied into out. */
static bool params_of(struct plan_test *test, plan_ref root, uint16_t oper, void *out, size_t bytes)
{
    plan_ref record = 0;
    void *params = nullptr;
    if (node_of(test, root, oper, &record) == 0 || plan_arena_pin(&test->arena, record, &params) != CN_OK) return false;
    memcpy(out, params, bytes);
    plan_arena_unpin(&test->arena, record);
    return true;
}

static bool read_obj(struct plan_test *test, plan_ref ref, void *out, size_t bytes)
{
    void *pinned = nullptr;
    if (plan_arena_pin(&test->arena, ref, &pinned) != CN_OK) return false;
    memcpy(out, pinned, bytes);
    plan_arena_unpin(&test->arena, ref);
    return true;
}

/* Item index of the write list of the first oper node under root, copied into out. */
static bool write_item(struct plan_test *test, plan_ref root, uint16_t oper, uint64_t index, void *out, size_t bytes)
{
    struct plan_writes writes;
    plan_ref item = 0;
    return params_of(test, root, oper, &writes, sizeof writes) &&
           plan_list_get(&test->arena, writes.items, index, &item) == CN_OK && read_obj(test, item, out, bytes);
}

static bool first_write(struct plan_test *test, plan_ref root, struct plan_write_item *out)
{
    return write_item(test, root, PLAN_OP_SET_PROPERTY, 0, out, sizeof *out);
}

/* Whether the expression under root reads column col. */
static bool reads_col(struct plan_test *test, plan_ref root, uint64_t col)
{
    enum { STACK = 64 };
    plan_ref stack[STACK];
    uint32_t depth = 0;
    stack[depth++] = root;
    while (depth > 0) {
        plan_ref ref = stack[--depth];
        struct plan_expr *pinned = nullptr;
        if (ref == 0 || plan_arena_pin(&test->arena, ref, (void **)&pinned) != CN_OK) continue;
        struct plan_expr expr = *pinned;
        plan_arena_unpin(&test->arena, ref);
        if (expr.kind == PLAN_EXPR_COLUMN && expr.arg == col) return true;
        for (uint32_t i = 0; i < expr.child_count && depth < STACK; i++)
            if (plan_list_get(&test->arena, expr.children, i, &stack[depth++]) != CN_OK) return false;
    }
    return false;
}

/* A subquery in CREATE's values takes column 1, after n. a, the relationship and b move past it, and the relationship's
 * a.k follows a. */
static bool create_cols_ok(struct plan_test *test, plan_ref root)
{
    struct plan_create_item items[3];
    const struct plan_create_item *rel = nullptr, *from = nullptr;
    for (uint64_t i = 0; i < 3; i++) {
        if (!write_item(test, root, PLAN_OP_CREATE, i, &items[i], sizeof items[i]) || items[i].out_col < 2 ||
            items[i].out_col > 4)
            return false;
        if (items[i].element == PLAN_ELEMENT_RELATIONSHIP) rel = &items[i];
    }
    for (uint64_t i = 0; i < 3 && rel != nullptr; i++)
        if (items[i].out_col == rel->from_col) from = &items[i];
    return rel != nullptr && from != nullptr && reads_col(test, from->properties, 1) &&
           reads_col(test, rel->properties, 0);
}

/* SET n[k] = v writes the property whose key k gives per row. SET (expr).k writes to the element that expr gives,
 * projected into a column. k must be a string and expr an element. */
static void writes_body(void *arg, uint32_t, int *failed)
{
    static const char good[] = "MATCH (n) SET n['k' + 'x'] = 1";
    static const char subject[] = "MATCH (a) SET (CASE WHEN a.k = 1 THEN a END).k = 1";
    static const char create[] = "MATCH (n) CREATE (a {k: EXISTS { (n)-->() }})-[:T {j: n.k}]->(b)";
    static const char *const bad[] = {"MATCH (n) SET n[1] = 2", "MATCH (n) SET (1).k = 2"};
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    struct plan_write_item item = {0};
    plan_ref root = 0;
    if (exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) != CN_OK) {
        *failed = 1;
        return;
    }
    cn_status status = compile_n(test, funcs, good, strlen(good), &root);
    if (status != CN_OK || !first_write(test, root, &item) || item.key != PLAN_ID_ANY || item.key_expr == 0 ||
        item.value == 0) {
        printf("  %s: status %u %s, key_expr %llu\n", good, status, test->base.error.message,
               (unsigned long long)item.key_expr);
        *failed = 1;
    }
    // a is column 0, so the projected subject is column 1.
    status = compile_n(test, funcs, subject, strlen(subject), &root);
    if (status != CN_OK || !first_write(test, root, &item) || item.target_col != 1) {
        printf("  %s: status %u %s, target %u\n", subject, status, test->base.error.message, item.target_col);
        *failed = 1;
    }
    status = compile_n(test, funcs, create, strlen(create), &root);
    if (status != CN_OK || !create_cols_ok(test, root)) {
        printf("  %s: status %u %s, created columns wrong\n", create, status, test->base.error.message);
        *failed = 1;
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        status = compile_n(test, funcs, bad[i], strlen(bad[i]), &root);
        if (status == CN_OK || strstr(test->base.error.language_code, "InvalidArgumentType") == nullptr) {
            printf("  %s: status %u %s\n", bad[i], status, test->base.error.language_code);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

/* The status of compiling text. On success, *root holds the plan. */
static cn_status compile_text(struct plan_test *test, const struct exec_funcs *funcs, const char *text, plan_ref *root)
{
    return compile_n(test, funcs, text, strlen(text), root);
}

/* Whether the first Project under root starts with CASE mark WHEN created THEN, as the subject of an ON action does. */
static bool marks_rows(struct plan_test *test, plan_ref root, uint64_t mark, bool created)
{
    struct plan_project project;
    struct plan_expr item, tested, when;
    plan_ref item_ref = 0, tested_ref = 0, when_ref = 0;
    void *bytes = nullptr;
    if (!params_of(test, root, PLAN_OP_PROJECT, &project, sizeof project) ||
        plan_list_get(&test->arena, project.items, 0, &item_ref) != CN_OK ||
        !read_obj(test, item_ref, &item, sizeof item) || item.kind != PLAN_EXPR_CASE || item.op != PLAN_CASE_SIMPLE ||
        item.child_count != 3 || plan_list_get(&test->arena, item.children, 0, &tested_ref) != CN_OK ||
        plan_list_get(&test->arena, item.children, 1, &when_ref) != CN_OK ||
        !read_obj(test, tested_ref, &tested, sizeof tested) || !read_obj(test, when_ref, &when, sizeof when) ||
        tested.kind != PLAN_EXPR_COLUMN || tested.arg != mark || when.kind != PLAN_EXPR_CONST ||
        plan_arena_pin(&test->arena, when.arg, &bytes) != CN_OK)
        return false;
    base_cursor input = {bytes, (const uint8_t *)bytes + when.aux};
    val_ref value;
    bool ok = val_decode(&input, &value) && value.tag == (created ? FMT_TAG_TRUE : FMT_TAG_FALSE);
    plan_arena_unpin(&test->arena, when.arg);
    return ok;
}

/* The created values of MERGE run their subqueries before it, in columns after the row before it. ON actions with a
 * subquery, or with an expression as subject, run after it, on the rows that its created mark selects. */
static void merge_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    struct plan_merge merge = {0};
    struct plan_create_item made = {0};
    struct plan_write_item item = {0};
    struct plan_project project = {0};
    uint64_t n_items = 0;
    plan_ref root = 0, made_ref = 0;
    if (exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) != CN_OK) {
        *failed = 1;
        return;
    }
    // a is column 0, the subquery 1 and n 2. The match projects n alone.
    const char *text = "MATCH (a) MERGE (n:L {k: EXISTS { (a)-->() }})";
    if (compile_text(test, funcs, text, &root) != CN_OK ||
        !params_of(test, root, PLAN_OP_MERGE, &merge, sizeof merge) || merge.flags != 0 ||
        merge.created_col != PLAN_COL_NONE || plan_list_get(&test->arena, merge.pattern, 0, &made_ref) != CN_OK ||
        !read_obj(test, made_ref, &made, sizeof made) || made.out_col != 2 || !reads_col(test, made.properties, 1) ||
        !params_of(test, root, PLAN_OP_PROJECT, &project, sizeof project) ||
        plan_list_count(&test->arena, project.items, &n_items) != CN_OK || n_items != 1) {
        printf("  %s: %s, flags %u, out %u\n", text, test->base.error.message, merge.flags, made.out_col);
        *failed = 1;
    }
    // n is column 0, the created mark 1, the projected subject 2 and the subquery 3.
    text = "MERGE (n:L) ON CREATE SET n.c = EXISTS { (n)-->() }";
    if (compile_text(test, funcs, text, &root) != CN_OK ||
        !params_of(test, root, PLAN_OP_MERGE, &merge, sizeof merge) || merge.flags != PLAN_MERGE_MARK ||
        merge.created_col != 1 || merge.on_create != 0 || !first_write(test, root, &item) || item.target_col != 2 ||
        !marks_rows(test, root, 1, true) || !reads_col(test, item.value, 3)) {
        printf("  %s: %s, mark %u, target %u\n", text, test->base.error.message, merge.created_col, item.target_col);
        *failed = 1;
    }
    // a is column 0. An Apply under the writes puts it back before n, and a Project above them takes it out again.
    text = "MATCH (a) MERGE (n:L) ON MATCH SET (CASE WHEN a.k = 1 THEN a ELSE n END).k = 1";
    if (compile_text(test, funcs, text, &root) != CN_OK ||
        !params_of(test, root, PLAN_OP_MERGE, &merge, sizeof merge) || merge.created_col != 2 ||
        !first_write(test, root, &item) || item.target_col != 3 ||
        !marks_rows(test, node_of(test, root, PLAN_OP_SET_PROPERTY, &made_ref), 2, false)) {
        printf("  %s: %s, mark %u, target %u\n", text, test->base.error.message, merge.created_col, item.target_col);
        *failed = 1;
    }
    text = "MERGE (n:L) ON CREATE SET n.c = 1";
    if (compile_text(test, funcs, text, &root) != CN_OK ||
        !params_of(test, root, PLAN_OP_MERGE, &merge, sizeof merge) || merge.flags != 0 || merge.on_create == 0) {
        printf("  %s: %s, flags %u\n", text, test->base.error.message, merge.flags);
        *failed = 1;
    }
    const char *const reads_own[] = {"MERGE (a:A)-[:T {k: EXISTS { (a)-->() }}]->(b)",
                                     "MERGE (n:L {k: EXISTS { (n)-->() }})"};
    for (size_t i = 0; i < sizeof reads_own / sizeof reads_own[0]; i++) {
        if (compile_text(test, funcs, reads_own[i], &root) == CN_OK ||
            strstr(test->base.error.language_code, "UndefinedVariable") == nullptr) {
            printf("  %s: %s\n", reads_own[i], test->base.error.language_code);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

/* The number of grouping keys of the first Aggregate under root, the last of which must read a column. */
static bool group_keys(struct plan_test *test, plan_ref root, uint64_t *count)
{
    struct plan_aggregate group;
    struct plan_expr last;
    plan_ref last_ref = 0;
    if (!params_of(test, root, PLAN_OP_AGGREGATE, &group, sizeof group) ||
        plan_list_count(&test->arena, group.keys, count) != CN_OK || *count == 0 ||
        plan_list_get(&test->arena, group.keys, *count - 1, &last_ref) != CN_OK ||
        !read_obj(test, last_ref, &last, sizeof last))
        return false;
    return last.kind == PLAN_EXPR_COLUMN;
}

/* The columns, below 64, that item `index` of the first Project under root reads. */
/* The columns, below 64, that expression root reads. */
static uint64_t expr_columns(struct plan_test *test, plan_ref root)
{
    plan_ref todo[32] = {root};
    uint32_t n = 1;
    uint64_t mask = 0;
    while (n > 0) {
        struct plan_expr expr;
        if (!read_obj(test, todo[--n], &expr, sizeof expr)) return 0;
        if (expr.kind == PLAN_EXPR_COLUMN && expr.arg < 64) mask |= 1ull << expr.arg;
        for (uint32_t i = 0; i < expr.child_count && n < 32; i++)
            if (plan_list_get(&test->arena, expr.children, i, &todo[n++]) != CN_OK) return 0;
    }
    return mask;
}

static uint64_t item_columns(struct plan_test *test, plan_ref root, uint64_t index)
{
    struct plan_project project;
    plan_ref item = 0;
    if (!params_of(test, root, PLAN_OP_PROJECT, &project, sizeof project) ||
        plan_list_get(&test->arena, project.items, index, &item) != CN_OK)
        return 0;
    return expr_columns(test, item);
}

/* A subquery beside an aggregate adds a grouping key that the item reads. The subquery may read only grouping keys. */
static void grouping_body(void *arg, uint32_t, int *failed)
{
    static const struct {
        const char *text;
        uint64_t keys;
    } good[] = {
        {"MATCH (n) RETURN n, count(n) > 0 AND EXISTS { (n)-->() } AS x", 2},
        {"MATCH (n) RETURN n, count(n) > 0 AND EXISTS { (n)-->() } AND EXISTS { (n)<--() } AS x", 3},
        {"MATCH (n) WITH n RETURN count(n) > 0 AND EXISTS { MATCH (m) RETURN m } AS x", 1},
        {"MATCH (o) RETURN o, count(o) > 0 AND EXISTS { MATCH (m) RETURN m, count(m) > 0 AND EXISTS { (o)-->() } AS y "
         "} AS x",
         2},
    };
    static const struct {
        const char *text;
        const char *code;
    } bad[] = {
        {"MATCH (n), (o) RETURN n, count(n) > 0 AND EXISTS { (o)-->() } AS x", "AmbiguousAggregationExpression"},
        {"MATCH (n), (o) RETURN n, count(n) > 0 AND EXISTS { MATCH (m) RETURN m, count(m) > 0 AND EXISTS { (o)-->() } "
         "AS y } AS x",
         "AmbiguousAggregationExpression"},
        {"MATCH (n) RETURN n.k AS k, count(n) > 0 AND EXISTS { (n)-->() } AS x", "AmbiguousAggregationExpression"},
        {"MATCH (n) RETURN EXISTS { (n)-->() } AS e, count(n) > 0 AND EXISTS { (n)-->() } AS x",
         "AmbiguousAggregationExpression"},
        {"MATCH (n) RETURN n.k AS k, count(n) AS c ORDER BY EXISTS { (n)-->() }", "UndefinedVariable"},
        {"MATCH (n) RETURN DISTINCT n.k AS k ORDER BY EXISTS { (n)-->() }", "UndefinedVariable"},
    };
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    plan_ref root = 0;
    if (funcs_with_count(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        uint64_t keys = 0;
        if (compile_text(test, funcs, good[i].text, &root) != CN_OK || !group_keys(test, root, &keys) ||
            keys != good[i].keys) {
            printf("  %s: %s, %llu keys\n", good[i].text, test->base.error.message, (unsigned long long)keys);
            *failed = 1;
        }
    }
    // n is key 0, the subquery is key 1 and count(n) is column 2.
    if (compile_text(test, funcs, good[0].text, &root) != CN_OK || item_columns(test, root, 1) != 0x6) {
        printf("  %s: x reads columns %llx\n", good[0].text, (unsigned long long)item_columns(test, root, 1));
        *failed = 1;
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (compile_text(test, funcs, bad[i].text, &root) == CN_OK ||
            strstr(test->base.error.language_code, bad[i].code) == nullptr) {
            printf("  %s: %s\n", bad[i].text, test->base.error.language_code);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

/* The first inline SUBQUERY under root, in the first item of a Project that holds sub-plans. *holder_children counts
 * the children of that Project. */
static bool inline_sub(struct plan_test *test, plan_ref root, struct plan_expr *sub, uint32_t *holder_children)
{
    enum { STACK = 64 };
    plan_ref nodes[STACK], exprs[STACK];
    uint32_t n_nodes = 0;
    nodes[n_nodes++] = root;
    while (n_nodes > 0) {
        struct plan_node node;
        struct plan_project project;
        plan_ref ref = nodes[--n_nodes];
        uint32_t n_exprs = 0;
        if (!read_obj(test, ref, &node, sizeof node)) return false;
        for (uint32_t i = 0; i < node.child_count && n_nodes < STACK; i++)
            if (plan_list_get(&test->arena, node.children, i, &nodes[n_nodes++]) != CN_OK) return false;
        if (node.op != PLAN_OP_PROJECT || node.child_count < 2 ||
            !read_obj(test, node.params, &project, sizeof project) ||
            plan_list_get(&test->arena, project.items, 0, &exprs[n_exprs++]) != CN_OK)
            continue;
        while (n_exprs > 0) {
            if (!read_obj(test, exprs[--n_exprs], sub, sizeof *sub)) return false;
            if (sub->kind == PLAN_EXPR_SUBQUERY) {
                *holder_children = node.child_count;
                return true;
            }
            for (uint32_t i = 0; i < sub->child_count && n_exprs < STACK; i++)
                if (plan_list_get(&test->arena, sub->children, i, &exprs[n_exprs]) == CN_OK && exprs[n_exprs] != 0)
                    n_exprs++;
        }
    }
    return false;
}

/* A subquery that reads a comprehension variable runs inline: its comprehension gets a Project that holds it, and the
 * variables that it reads follow the row in its Argument. */
static void inline_body(void *arg, uint32_t, int *failed)
{
    static const struct {
        const char *text;
        uint64_t aux;
        uint32_t imports;
    } good[] = {
        {"MATCH (n) RETURN [x IN [1, 2] WHERE EXISTS { (n)-[{k: x}]->({j: x}) }] AS l", 1, 1},
        {"MATCH (n) RETURN [x IN [n] WHERE (x)-->()] AS l", 1, 1},
        {"RETURN [x IN [1] WHERE EXISTS { MATCH (m) WITH m WITH m WHERE m.k = x RETURN m }] AS l", 0, 1},
        {"MATCH (n), (o) RETURN [x IN [1] | [y IN [2] WHERE EXISTS { (o)-[{k: x + y}]->() }]] AS l", 2, 2},
        {"RETURN reduce(s = 0, x IN [1, 2] | CASE WHEN EXISTS { MATCH (m) WHERE m.k = s + x } THEN s + 1 ELSE s END) "
         "AS r",
         0, 2},
        {"MATCH (n) RETURN n, count(n) > 0 AND any(x IN [1] WHERE EXISTS { (n)-[{k: x}]->() }) AS c", 1, 1},
    };
    static const struct {
        const char *text;
        const char *code;
    } bad[] = {
        {"MATCH (n), (o) RETURN n, count(n) > 0 AND any(x IN [1] WHERE EXISTS { (o)-[{k: x}]->() }) AS c",
         "AmbiguousAggregationExpression"},
        {"MATCH (n) RETURN n.k AS k, count(n) AS c ORDER BY any(x IN [1] WHERE EXISTS { (n)-[{k: x}]->() })",
         "UndefinedVariable"},
    };
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    plan_ref root = 0;
    if (funcs_with_count(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        struct plan_expr sub = {0}, first = {0};
        plan_ref first_ref = 0;
        uint32_t children = 0;
        if (compile_text(test, funcs, good[i].text, &root) != CN_OK || !inline_sub(test, root, &sub, &children) ||
            children != 2 || sub.arg != 1 || sub.aux != good[i].aux || sub.child_count != good[i].imports ||
            plan_list_get(&test->arena, sub.children, 0, &first_ref) != CN_OK ||
            !read_obj(test, first_ref, &first, sizeof first) || first.kind != PLAN_EXPR_LOCAL) {
            printf("  %s: %s, holder children %u, arg %llu, aux %llu, %u values\n", good[i].text,
                   test->base.error.message, children, (unsigned long long)sub.arg, (unsigned long long)sub.aux,
                   sub.child_count);
            *failed = 1;
        }
    }
    // x is column 0 of the inline plan and stays in front of what each WITH keeps, so the m of the second WITH is
    // column 2.
    struct plan_filter where = {0};
    if (compile_text(test, funcs, good[2].text, &root) != CN_OK ||
        !params_of(test, root, PLAN_OP_FILTER, &where, sizeof where) || expr_columns(test, where.predicate) != 0x5) {
        printf("  %s: the WHERE reads columns %llx\n", good[2].text,
               (unsigned long long)expr_columns(test, where.predicate));
        *failed = 1;
    }
    uint64_t keys = 0;
    if (compile_text(test, funcs, good[5].text, &root) != CN_OK || !group_keys(test, root, &keys) || keys != 2) {
        printf("  %s: %llu keys\n", good[5].text, (unsigned long long)keys);
        *failed = 1;
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (compile_text(test, funcs, bad[i].text, &root) == CN_OK ||
            strstr(test->base.error.language_code, bad[i].code) == nullptr) {
            printf("  %s: %s\n", bad[i].text, test->base.error.language_code);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

static cn_status never_called(struct exec_ctx *, const val_ref *, uint32_t, val_ref *)
{
    return CN_ERR_INTERNAL;
}

/* size and range, which a test over several moves of a group calls, and which exec has not registered yet. */
static cn_status funcs_with_lists(struct plan_test *test, struct exec_funcs **funcs)
{
    const struct func_entry entries[] = {
        {.name = "size",
         .impl = (const void *)(uintptr_t)never_called,
         .name_len = 4,
         .langs = 1u << CN_LANG_OPENCYPHER,
         .argc_min = 1,
         .argc_max = 1,
         .kind = FUNC_SCALAR},
        {.name = "range",
         .impl = (const void *)(uintptr_t)never_called,
         .name_len = 5,
         .langs = 1u << CN_LANG_OPENCYPHER,
         .argc_min = 2,
         .argc_max = 2,
         .kind = FUNC_SCALAR},
    };
    CN_TRY(exec_funcs_open(funcs, test->base.ctx.runtime, test->base.ctx.account));
    cn_status status = CN_OK;
    for (size_t i = 0; i < 2 && (status == CN_OK || status == CN_ERR_ARGUMENT); i++)
        status = exec_func_register(*funcs, &entries[i]);
    if (status == CN_OK || status == CN_ERR_ARGUMENT) return CN_OK;
    exec_funcs_close(*funcs);
    return status;
}

/* The n-th transition of search, and whether expression root reads column col (a PLAN_PATH_COL_* among them). */
static bool transition_at(struct plan_test *test, const struct plan_path_search *search, uint64_t n,
                          struct plan_path_transition *out)
{
    plan_ref ref = 0;
    return plan_list_get(&test->arena, search->transitions, n, &ref) == CN_OK && read_obj(test, ref, out, sizeof *out);
}

static bool expr_reads(struct plan_test *test, plan_ref root, uint64_t col)
{
    plan_ref todo[32] = {root};
    uint32_t n = root != 0 ? 1 : 0;
    while (n > 0) {
        struct plan_expr expr;
        if (!read_obj(test, todo[--n], &expr, sizeof expr)) return false;
        if (expr.kind == PLAN_EXPR_COLUMN && expr.arg == col) return true;
        for (uint32_t i = 0; i < expr.child_count && n < 32; i++)
            if (plan_list_get(&test->arena, expr.children, i, &todo[n++]) != CN_OK) return false;
    }
    return false;
}

static void search_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    plan_ref root = 0;
    struct plan_path_search search = {0};
    struct plan_path_transition step = {0};
    uint64_t n = 0, accept = 0;
    if (funcs_with_lists(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
#define SEARCH_OF(text)                                                                                                \
    (compile_text(test, funcs, text, &root) == CN_OK &&                                                                \
     params_of(test, root, PLAN_OP_PATH_SEARCH, &search, sizeof search) &&                                             \
     plan_list_count(&test->arena, search.transitions, &n) == CN_OK &&                                                 \
     plan_list_get(&test->arena, search.accepting, 0, &accept) == CN_OK)
    // * is one or more: one hop, then a loop back to the state after it, which accepts.
    const char *text = "MATCH p = shortestPath((a)-[*]-(b)) RETURN p";
    if (!SEARCH_OF(text) || search.selector != PLAN_SELECT_ANY_SHORTEST || search.path_col == PLAN_COL_NONE || n != 3 ||
        accept != 1 || !transition_at(test, &search, 0, &step) || step.direction != PLAN_DIR_BOTH) {
        printf("  %s: selector %u, %llu moves, accepts %llu\n", text, search.selector, (unsigned long long)n,
               (unsigned long long)accept);
        *failed = 1;
    }
    // q is bound below the search. r joins the relationships of the pattern after it, so it must not count.
    text = "MATCH (x)-[q]->(a)-[*]->(b)-[r]->(c) RETURN c";
    uint64_t n_bound = 1;
    if (!SEARCH_OF(text) || plan_list_count(&test->arena, search.bound_rels, &n_bound) != CN_OK || n_bound != 1) {
        printf("  %s: %llu bound relationships\n", text, (unsigned long long)n_bound);
        *failed = 1;
    }
    // {1,3}: one hop, then a loop with an upper bound.
    text = "MATCH SHORTEST 2 GROUPS (a)-->{1,3}(b) RETURN a";
    if (!SEARCH_OF(text) || search.selector != PLAN_SELECT_SHORTEST_K_GROUP || search.k != 2 || search.max_hops != 3 ||
        n != 3 || accept != 1) {
        printf("  %s: selector %u k %llu, %llu moves, accepts %llu\n", text, search.selector,
               (unsigned long long)search.k, (unsigned long long)n, (unsigned long long)accept);
        *failed = 1;
    }
    // The WHERE of the group reads the two ends of r, so it tests the move of r, as its FROM and TO.
    text = "MATCH (x)-->((a)-[r:R]->(b) WHERE a.k < b.k)+-->(y) RETURN r";
    bool on_move = false;
    if (SEARCH_OF(text))
        for (uint64_t i = 0; i < n && transition_at(test, &search, i, &step); i++)
            on_move |= step.rel_binding != 0 && expr_reads(test, step.row_predicate, PLAN_PATH_COL_FROM) &&
                       expr_reads(test, step.row_predicate, PLAN_PATH_COL_TO);
    if (!on_move || search.selector != PLAN_SELECT_ALL || search.predicate != 0) {
        printf("  %s: the group's WHERE is not on r's move\n", text);
        *failed = 1;
    }
    // Over two relationships, it must hold for every repetition, at the end.
    text = "MATCH ((a)-->(b)-->(c) WHERE a.k = c.k)+ RETURN a";
    struct plan_expr all = {0};
    if (!SEARCH_OF(text) || !read_obj(test, search.predicate, &all, sizeof all) || all.kind != PLAN_EXPR_QUANTIFIER ||
        all.op != PLAN_QUANT_ALL) {
        printf("  %s: the group's WHERE is not a test of every repetition\n", text);
        *failed = 1;
    }
    // A selector takes the WHERE parts on its pattern, and those on c filter after it.
    text = "MATCH ANY 2 (a)-[r]->(b), (c) WHERE r.w > 1 AND c.x = 1 RETURN b";
    if (!SEARCH_OF(text) || search.selector != PLAN_SELECT_ANY_K || search.k != 2 ||
        !expr_reads(test, search.predicate, search.from_col + 1) ||
        !shape_of(test, funcs, text, "0Result 1Project 2Filter 3PathSearch 4Scan 5Scan")) {
        printf("  %s: the WHERE did not split\n", text);
        *failed = 1;
    }
#undef SEARCH_OF
    static const struct {
        const char *text;
        const char *code;
    } bad[] = {
        {"MERGE (a)-->+(b)", "CreatingVarLength"},
        {"MATCH (x)-->((a)-->(b))+-->(a)-->(y) RETURN x", "VariableAlreadyBound"},
        {"MATCH ((a)-->(b))+ RETURN a.k", "InvalidArgumentType"},
        {"MATCH (a)-[r]->(b), shortestPath((b)-[r]->(c)) RETURN c", "RelationshipUniquenessViolation"},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (compile_text(test, funcs, bad[i].text, &root) == CN_OK ||
            strstr(test->base.error.language_code, bad[i].code) == nullptr) {
            printf("  %s: %s\n", bad[i].text, test->base.error.language_code);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

/* The first SUBQUERY under the expression root. */
static bool sub_under(struct plan_test *test, plan_ref root, struct plan_expr *out)
{
    plan_ref todo[32] = {root};
    uint32_t n = 1;
    while (n > 0) {
        plan_ref ref = todo[--n];
        if (ref == 0 || !read_obj(test, ref, out, sizeof *out)) continue;
        if (out->kind == PLAN_EXPR_SUBQUERY) return true;
        for (uint32_t i = 0; i < out->child_count && n < 32; i++)
            if (plan_list_get(&test->arena, out->children, i, &todo[n++]) != CN_OK) return false;
    }
    return false;
}

/* The child count of the first PathSearch under root, whose inline sub-plans come after its input. */
static uint32_t search_children(struct plan_test *test, plan_ref root)
{
    plan_ref stack[64] = {root};
    uint32_t depth = 1;
    while (depth > 0) {
        struct plan_node node;
        if (!read_obj(test, stack[--depth], &node, sizeof node)) return 0;
        if (node.op == PLAN_OP_PATH_SEARCH) return node.child_count;
        for (uint32_t i = 0; i < node.child_count && depth < 64; i++)
            if (plan_list_get(&test->arena, node.children, i, &stack[depth++]) != CN_OK) return 0;
    }
    return 0;
}

/* Tests of a selected path run in its search, before the selection. A subquery runs inline in the PathSearch, which
 * holds its sub-plan after its input and gives it the input row and the elements it reads. */
static void search_tests_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    plan_ref root = 0, value = 0;
    struct plan_path_search search = {0};
    struct plan_expr sub = {0}, got = {0};
    struct plan_filter filter;
    uint64_t n = 0;
    if (funcs_with_lists(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
#define SEARCH_OF(text)                                                                                                \
    (compile_text(test, funcs, text, &root) == CN_OK &&                                                                \
     params_of(test, root, PLAN_OP_PATH_SEARCH, &search, sizeof search) &&                                             \
     plan_list_count(&test->arena, search.transitions, &n) == CN_OK)
    // The EXISTS of the group tests the y of every repetition in the search, so a shorter path that fails it is not
    // selected.
    const char *text =
        "MATCH p = ANY SHORTEST (s:S)-->((x)-[r]->(y) WHERE NOT EXISTS { (y)-->(:Bad) })+-->(e:E) RETURN p";
    bool in_search = SEARCH_OF(text) && sub_under(test, search.predicate, &sub) && sub.arg == 1 &&
                     sub.aux == search.from_col + 1 && plan_list_get(&test->arena, sub.children, 0, &value) == CN_OK &&
                     read_obj(test, value, &got, sizeof got) && got.kind == PLAN_EXPR_INDEX;
    if (!in_search || !shape_of(test, funcs, text, "0Result 1Project 2PathSearch 3Scan 3Filter 4Expand 5Argument")) {
        printf("  %s: the EXISTS is not a test of every repetition in the search\n", text);
        *failed = 1;
    }
    // Over two relationships, the test runs at the end, for every repetition, and the subquery reads the elements at i.
    text = "MATCH ANY SHORTEST (s)-->((a)-->(b)-->(c) WHERE EXISTS { (a)-->(c) })+-->(e) RETURN e";
    if (!SEARCH_OF(text) || !read_obj(test, search.predicate, &got, sizeof got) || got.kind != PLAN_EXPR_QUANTIFIER ||
        !sub_under(test, search.predicate, &sub) || sub.child_count != 2 ||
        plan_list_get(&test->arena, sub.children, 0, &value) != CN_OK || !read_obj(test, value, &got, sizeof got) ||
        got.kind != PLAN_EXPR_INDEX || search_children(test, root) != 2) {
        printf("  %s: the EXISTS is not a test of every repetition (%u children, %s)\n", text,
               search_children(test, root), test->base.error.message);
        *failed = 1;
    }
    // A subquery over the input row alone still runs in the search, not in an Apply before it.
    text = "MATCH ANY SHORTEST (a)-->+(b WHERE EXISTS { (a)-->(:Bad) }) RETURN b";
    if (!SEARCH_OF(text) || search_children(test, root) != 2) {
        printf("  %s: the EXISTS is not a sub-plan of the search (%u children)\n", text, search_children(test, root));
        *failed = 1;
    }
    // The variable of another group is its whole list (column 2, r).
    text =
        "MATCH ANY SHORTEST (s)-->((a)-[r]->(b))+-->((c)-[q]->(d) WHERE any(x IN r WHERE x.k = c.k))+-->(e) RETURN e";
    if (!SEARCH_OF(text) || !expr_reads(test, search.predicate, search.from_col + 2)) {
        printf("  %s: %s\n", text, test->base.error.message);
        *failed = 1;
    }
    // The pattern of c comes first, so the test of b reads c in the search's input (column 0).
    text = "MATCH p = ANY SHORTEST (a)-[r]->+(b WHERE b.k = c.k), (c:C) RETURN p";
    if (!SEARCH_OF(text) || search.from_col != 1 || !expr_reads(test, search.predicate, 0) ||
        params_of(test, root, PLAN_OP_FILTER, &filter, sizeof filter)) {
        printf("  %s: the test of b does not read c in the search\n", text);
        *failed = 1;
    }
    // The second search comes first. The test of the first one reads d (column 2, after c's hidden relationships) in
    // its input.
    text = "MATCH ANY SHORTEST (a)-->+(b WHERE b.k = d.k), ANY SHORTEST (c)-->+(d) RETURN b";
    if (!SEARCH_OF(text) || search.from_col != 3 || !expr_reads(test, search.predicate, 2)) {
        printf("  %s: %s\n", text, test->base.error.message);
        *failed = 1;
    }
#undef SEARCH_OF
    exec_funcs_close(funcs);
}

/* Where the MATCH WHERE, the first node and juxtaposed groups land in a search, and what later searches avoid. */
static void search_where_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    plan_ref root = 0;
    struct plan_path_search search = {0};
    struct plan_expr got = {0};
    struct plan_filter filter;
    uint64_t n = 0;
    if (funcs_with_lists(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
#define SEARCH_OF(text)                                                                                                \
    (compile_text(test, funcs, text, &root) == CN_OK &&                                                                \
     params_of(test, root, PLAN_OP_PATH_SEARCH, &search, sizeof search))
    // A MATCH WHERE subquery on a selected pattern is a sub-plan of the search, not a filter after it. a.k = 1 reads
    // the start only.
    const char *text = "MATCH p = ANY SHORTEST (a)-[r]->+(b) WHERE EXISTS { (b)-->(:Bad) } AND a.k = 1 RETURN p";
    if (!SEARCH_OF(text) || search_children(test, root) != 2 ||
        !shape_of(test, funcs, text, "0Result 1Project 2PathSearch 3Filter 4Scan 3Filter 4Expand 5Argument")) {
        printf("  %s: the WHERE is not in the search (%u children)\n", text, search_children(test, root));
        *failed = 1;
    }
    // The test of the first node reads the list of r (column 1) at the end of each path.
    text = "MATCH ANY SHORTEST (a WHERE a.k = size(r))-[r]->+(b) RETURN b";
    if (!SEARCH_OF(text) || !expr_reads(test, search.predicate, 1) ||
        params_of(test, root, PLAN_OP_FILTER, &filter, sizeof filter)) {
        printf("  %s: the test of a is not in the search\n", text);
        *failed = 1;
    }
    // A group test that names none of the group's elements must hold over each repetition, so it holds when there is
    // none.
    text = "MATCH ANY SHORTEST (s)-->((x)-[r]->(y) WHERE e.k = 1){0,2}-->(e) RETURN e";
    if (!SEARCH_OF(text) || !read_obj(test, search.predicate, &got, sizeof got) || got.kind != PLAN_EXPR_QUANTIFIER) {
        printf("  %s: the test does not hold vacuously at zero repetitions\n", text);
        *failed = 1;
    }
    // The later search avoids the relationships of the earlier one, single or in a group.
    text = "MATCH ANY SHORTEST (a)-[r]->+(b)-[q]->(c), ANY SHORTEST (d)-[s]->+(e) RETURN e";
    if (!SEARCH_OF(text) || plan_list_count(&test->arena, search.bound_rels, &n) != CN_OK || n != 2) {
        printf("  %s: the later search avoids %llu relationship columns\n", text, (unsigned long long)n);
        *failed = 1;
    }
    // An unnamed group gets a binding of its own to count its repetitions.
    text = "MATCH ANY SHORTEST (s)-->(()-->() WHERE e.k = 1){0,2}-->(e) RETURN e";
    if (!SEARCH_OF(text) || !read_obj(test, search.predicate, &got, sizeof got) || got.kind != PLAN_EXPR_QUANTIFIER) {
        printf("  %s: %s\n", text, test->base.error.message);
        *failed = 1;
    }
    // Anonymous relationships of an earlier search, single or in a group, are avoided too.
    text = "MATCH ANY SHORTEST (a)-->(m)-->+(b), ANY SHORTEST (c)-->+(d) RETURN d";
    if (!SEARCH_OF(text) || plan_list_count(&test->arena, search.bound_rels, &n) != CN_OK || n != 2) {
        printf("  %s: the later search avoids %llu relationship columns\n", text, (unsigned long long)n);
        *failed = 1;
    }
    // Without selectors, searches that read each other filter after both, with a group's test applied over every
    // repetition.
    static const char *const mutual[] = {"MATCH (a)-->+(b WHERE b.k = d.k), (c)-->+(d WHERE d.k = b.k) RETURN b",
                                         "MATCH (a)-->((x)-->(y) WHERE y.k = f.k)+-->(b), (e)-->+(f WHERE f.k = b.k) "
                                         "RETURN a"};
    for (size_t i = 0; i < sizeof mutual / sizeof mutual[0]; i++) {
        if (!SEARCH_OF(mutual[i]) || !params_of(test, root, PLAN_OP_FILTER, &filter, sizeof filter)) {
            printf("  %s: %s\n", mutual[i], test->base.error.message);
            *failed = 1;
        }
    }
    // shortestPath as a value is the head of the collected paths of its search. allShortestPaths keeps the list.
    static const char *const values[][2] = {
        {"MATCH (a), (b) RETURN shortestPath((a)-[*]-(b)) AS p", "head"},
        {"MATCH (a), (b) RETURN allShortestPaths((a)-[*]-(b)) AS p", nullptr},
    };
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        struct plan_project project = {0};
        plan_ref item = 0;
        bool head = false;
        if (SEARCH_OF(values[i][0]) && search.path_col != PLAN_COL_NONE &&
            params_of(test, root, PLAN_OP_PROJECT, &project, sizeof project) &&
            plan_list_get(&test->arena, project.items, 0, &item) == CN_OK && read_obj(test, item, &got, sizeof got))
            head = got.kind == PLAN_EXPR_CALL;
        if (head != (values[i][1] != nullptr) || search.path_col == PLAN_COL_NONE) {
            printf("  %s: %s\n", values[i][0], test->base.error.message);
            *failed = 1;
        }
    }
    // A node next to a group is the first node of the group, with no relationship between them.
    text = "MATCH ANY SHORTEST (s)((x)-[r]->(y))+(e) RETURN e";
    if (!SEARCH_OF(text)) {
        printf("  %s: %s\n", text, test->base.error.message);
        *failed = 1;
    }
    // A group test whose subquery reads a later search filters after both, with the later element given as a value.
    text = "MATCH (a)-->((x)-->(y) WHERE EXISTS { (y)-->(f) })+-->(b), (e)-->+(f WHERE f.k = b.k) RETURN a";
    if (!SEARCH_OF(text) || !params_of(test, root, PLAN_OP_FILTER, &filter, sizeof filter)) {
        printf("  %s: %s\n", text, test->base.error.message);
        *failed = 1;
    }
    // A test that reads a group nested in its own or around it, and a group holding only another group, can tell the
    // repetitions apart by where they begin: both groups start on their positions; the test is the search's.
    static const char *const nested[] = {"MATCH ((a)-[r]->((b)-[s]->(c) WHERE c.k = a.k)+)+ RETURN a",
                                         "MATCH ANY SHORTEST (s)-->((()-->())+ WHERE e.k = 1){0,2}-->(e) RETURN e"};
    for (size_t i = 0; i < sizeof nested / sizeof nested[0]; i++) {
        uint64_t count = 0, entry = 0, marks = 0;
        bool ok = SEARCH_OF(nested[i]) && search.predicate != 0 &&
                  plan_list_count(&test->arena, search.bindings, &count) == CN_OK;
        for (uint64_t j = 0; ok && j < count; j++)
            if (plan_list_get(&test->arena, search.bindings, j, &entry) == CN_OK && (entry & PLAN_PATH_BIND_POS) != 0)
                marks++;
        if (!ok || marks != 2) {
            printf("  %s: %llu position bindings, %s\n", nested[i], (unsigned long long)marks,
                   test->base.error.message);
            *failed = 1;
        }
    }
#undef SEARCH_OF
    static const struct {
        const char *text;
        cn_status code;
        const char *message;
    } refused[] = {
        {"MATCH ANY SHORTEST (a)-->+(b WHERE b.k = d.k), ANY SHORTEST (c)-->+(d WHERE d.k = b.k) RETURN b",
         CN_ERR_SEMANTIC, "path searches with a selector whose tests read each other select nothing defined"},
        {"MATCH (a)(b) RETURN a", CN_ERR_SYNTAX, "expected '-' or '<' between two node patterns"},
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        if (compile_text(test, funcs, refused[i].text, &root) != refused[i].code ||
            strstr(test->base.error.message, refused[i].message) == nullptr) {
            printf("  %s: %s\n", refused[i].text, test->base.error.message);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

#ifdef CN_TCK_CORPUS
enum outcome { ACCEPTED, EXPECTED, BLOCKED, WRONG };

static enum outcome judge(cn_status status, const struct base_error *error, const char *want)
{
    bool exact = strcmp(want, "-") != 0 && want[0] != '~';
    const char *code = want[0] == '~' ? want + 1 : want;
    if (status != CN_OK && strcmp(want, "-") != 0 && strcmp(error->language_code, code) == 0) return EXPECTED;
    if (status != CN_OK && blocked(error)) return BLOCKED;
    if (status == CN_OK && !exact) return ACCEPTED;
    return WRONG;
}

static void corpus_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static const char path[] = CN_TCK_CORPUS;
    struct exec_funcs *funcs = nullptr;
    FILE *list = fopen(path, "rb");
    if (list == nullptr) {
        printf("  no corpus at %s\n", path);
        *failed = 1;
        return;
    }
    if (exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) != CN_OK) {
        fclose(list);
        *failed = 1;
        return;
    }
    static char line[1 << 20];
    uint32_t count[4] = {0}, shown = 0;
    while (fgets(line, sizeof line, list) != nullptr) {
        const char *kind = nullptr, *name = nullptr, *want = nullptr;
        char *text = nullptr;
        if (!cypher_test_split(line, &kind, &name, &text, &want)) continue;
        size_t len = cypher_test_unescape(text);
        plan_ref root = 0;
        cn_status status = compile_n(test, funcs, text, len, &root);
        enum outcome outcome = judge(status, &test->base.error, want);
        if (outcome == WRONG && shown++ < 60)
            printf("  %s: status %u %s (%s) want %s\n    %.300s\n", name, status, test->base.error.language_code,
                   status == CN_OK ? "" : test->base.error.message, want, text);
        count[outcome]++;
    }
    fclose(list);
    printf("  %u accepted, %u failed as expected, %u blocked by exec, %u wrong\n", count[ACCEPTED], count[EXPECTED],
           count[BLOCKED], count[WRONG]);
    exec_funcs_close(funcs);
    if (count[ACCEPTED] == 0 || count[WRONG] != 0) *failed = 1;
}
#endif

CN_TEST(c_cypher_tck_bind)
{
#ifndef CN_TCK_CORPUS
    printf("  the TCK corpus was not generated\n");
    CN_CHECK(false);
#else
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, corpus_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
#endif
}

CN_TEST(u_cypher_bind_shapes)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, shapes_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_bind_deep)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, deep_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_bind_graph)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, graph_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_bind_operator)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, operator_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_bind_writes)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, writes_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_bind_merge)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, merge_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_bind_grouping)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, grouping_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_bind_inline)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, inline_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_bind_search)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, search_body, &test));
    CN_CHECK(buf_test_run(&test.base.base, 1, search_tests_body, &test));
    CN_CHECK(buf_test_run(&test.base.base, 1, search_where_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static cn_status funcs_with_paths(struct plan_test *test, struct exec_funcs **funcs)
{
    const struct func_entry entries[] = {
        {.name = "id",
         .impl = (const void *)(uintptr_t)never_called,
         .name_len = 2,
         .langs = 1u << CN_LANG_OPENCYPHER,
         .argc_min = 1,
         .argc_max = 1,
         .kind = FUNC_SCALAR},
        {.name = "nodes",
         .impl = (const void *)(uintptr_t)never_called,
         .name_len = 5,
         .langs = 1u << CN_LANG_OPENCYPHER,
         .argc_min = 1,
         .argc_max = 1,
         .kind = FUNC_SCALAR},
        {.name = "relationships",
         .impl = (const void *)(uintptr_t)never_called,
         .name_len = 13,
         .langs = 1u << CN_LANG_OPENCYPHER,
         .argc_min = 1,
         .argc_max = 1,
         .kind = FUNC_SCALAR},
        {.name = "size",
         .impl = (const void *)(uintptr_t)never_called,
         .name_len = 4,
         .langs = 1u << CN_LANG_OPENCYPHER,
         .argc_min = 1,
         .argc_max = 1,
         .kind = FUNC_SCALAR},
        {.name = "range",
         .impl = (const void *)(uintptr_t)never_called,
         .name_len = 5,
         .langs = 1u << CN_LANG_OPENCYPHER,
         .argc_min = 2,
         .argc_max = 2,
         .kind = FUNC_SCALAR},
    };
    CN_TRY(exec_funcs_open(funcs, test->base.ctx.runtime, test->base.ctx.account));
    cn_status status = CN_OK;
    for (size_t i = 0; i < 5 && (status == CN_OK || status == CN_ERR_ARGUMENT); i++)
        status = exec_func_register(*funcs, &entries[i]);
    if (status == CN_OK || status == CN_ERR_ARGUMENT) return CN_OK;
    exec_funcs_close(*funcs);
    return status;
}

static bool search_tests(struct plan_test *test, const struct exec_funcs *funcs, const char *text, bool *found,
                         uint64_t *moves, bool *accepts)
{
    plan_ref root = 0;
    struct plan_path_search search = {0};
    uint64_t n = 0;
    *moves = 0;
    *accepts = false;
    if (compile_text(test, funcs, text, &root) != CN_OK) return false;
    *found = params_of(test, root, PLAN_OP_PATH_SEARCH, &search, sizeof search);
    if (!*found) return true;
    *accepts = search.predicate != 0;
    if (plan_list_count(&test->arena, search.transitions, &n) != CN_OK) return false;
    for (uint64_t i = 0; i < n; i++) {
        plan_ref ref = 0;
        struct plan_path_transition step = {0};
        if (plan_list_get(&test->arena, search.transitions, i, &ref) != CN_OK ||
            !read_obj(test, ref, &step, sizeof step))
            return false;
        *moves += step.row_predicate != 0;
    }
    return true;
}

static void path_quantifiers_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    uint64_t moves = 0;
    bool accepts = false, found = false;
    if (funcs_with_paths(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
    const char *moved[] = {
        "MATCH p = (a)-[:R*1..3]->(b) WHERE all(x IN nodes(p) WHERE x.points < 5000) RETURN b",
        "MATCH p = (a)-[:R*1..3]->(b) WHERE none(x IN nodes(p) WHERE x.points < 5000) RETURN b",
        "MATCH p = (a)-[:R*1..3]->(b) WHERE all(r IN relationships(p) WHERE r.w > 1) RETURN b",
    };
    for (uint32_t i = 0; i < 3; i++) {
        if (!shape_of(test, funcs, moved[i], "0Result 1Project 2PathSearch 3Scan") ||
            !search_tests(test, funcs, moved[i], &found, &moves, &accepts) || !found || moves == 0 || accepts) {
            printf("  %s: the test is not on the moves (%llu, accepts %d)\n", moved[i], (unsigned long long)moves,
                   (int)accepts);
            *failed = 1;
        }
    }
    const char *stays[] = {
        "MATCH p = (a)-[:R*1..3]->(b) WHERE any(x IN nodes(p) WHERE x.points < 5000) RETURN b",
        "MATCH p = (a)-[:R*1..3]->(b) WHERE single(x IN nodes(p) WHERE x.points < 5000) RETURN b",
        "MATCH p = (a)-[:R*1..3]->(b) WHERE all(x IN nodes(p) WHERE x.points < id(a)) RETURN b",
    };
    for (uint32_t i = 0; i < 3; i++) {
        if (!search_tests(test, funcs, stays[i], &found, &moves, &accepts) || (found && (moves != 0 || accepts))) {
            printf("  %s: a test moved onto the search (%llu moves, accepts %d)\n", stays[i], (unsigned long long)moves,
                   (int)accepts);
            *failed = 1;
        }
    }
    if (!search_tests(test, funcs, "MATCH p = (a)-[:R]->(b) WHERE all(x IN nodes(p) WHERE x.points < 5000) RETURN b",
                      &found, &moves, &accepts) ||
        found) {
        printf("  a fixed path became a search\n");
        *failed = 1;
    }
    exec_funcs_close(funcs);
}

CN_TEST(u_cypher_bind_path_quantifiers)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, path_quantifiers_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* The path column of the search that text compiles to, or PLAN_COL_NONE when no path value is built. */
static bool path_col_of(struct plan_test *test, const struct exec_funcs *funcs, const char *text, uint32_t *col)
{
    plan_ref root = 0;
    struct plan_path_search search = {0};
    if (compile_text(test, funcs, text, &root) != CN_OK ||
        !params_of(test, root, PLAN_OP_PATH_SEARCH, &search, sizeof search))
        return false;
    *col = search.path_col;
    return true;
}

/* A conjunct on the start or on a bound end goes below the search. One on both ends, or on an unbound end, stays
 * above. */
static void start_filters_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    uint64_t moves = 0;
    bool found = false, accepts = false;
    static const struct {
        const char *text;
        const char *want;
    } cases[] = {
        {"MATCH p = (a)-[:R*1..3]->(b) WHERE id(a) = 1 AND all(x IN nodes(p) WHERE x.points < 5000) RETURN count(*)",
         "0Result 1Project 2Aggregate 3PathSearch 4Filter 5Scan"},
        {"MATCH p = (a)-[:R*1..3]->(b) WHERE a.points < 5000 RETURN b", "0Result 1Project 2PathSearch 3Filter 4Scan"},
        {"MATCH p = (a)-[:R*1..3]->(b) WHERE a.points < 5000 AND all(x IN nodes(p) WHERE x.points < 5000) RETURN b",
         "0Result 1Project 2PathSearch 3Filter 4Scan"},
        {"MATCH p = (a)-[:R*1..3]->(b) WHERE id(a) = 1 AND id(b) = 6 RETURN b",
         "0Result 1Project 2Filter 3PathSearch 4Filter 5Scan"},
        {"MATCH p = (a)-[:R*1..3]->(b) WHERE id(b) = 6 RETURN a",
         "0Result 1Project 2Filter 3Project 4PathSearch 5Scan"},
        {"MATCH (x) WITH x MATCH p = (a)-[:R*1..3]->(x) WHERE id(x) = 6 RETURN a",
         "0Result 1Project 2PathSearch 3Scan 4Filter 5Project 6Scan"},
        {"MATCH p = (a)-[:R*1..3]->(b) WHERE id(a) = 1 AND id(b) = id(a) + 5 RETURN b",
         "0Result 1Project 2Filter 3PathSearch 4Filter 5Scan"},
        {"MATCH p = (a {points: 5})-[:R*1..3]->(b) WHERE all(x IN nodes(p) WHERE x.points < 5000) RETURN b",
         "0Result 1Project 2PathSearch 3Filter 4Scan"},
        {"MATCH (c {points: 5}) MATCH p = (a)-[:R*1..3]->(c {points: 5}) WHERE all(x IN nodes(p) WHERE x.points < "
         "5000) RETURN a",
         "0Result 1Project 2PathSearch 3Scan 4Filter 5Filter 6Scan"},
        {"MATCH p = (a WHERE a.points < 5000)-[:R*1..3]->(b) WHERE all(x IN nodes(p) WHERE x.points < 5000) RETURN b",
         "0Result 1Project 2PathSearch 3Filter 4Scan"},
        {"MATCH (c) MATCH p = (a)-[:R*1..3]->(c WHERE c.points < 5000) WHERE all(x IN nodes(p) WHERE x.points < 5000) "
         "RETURN a",
         "0Result 1Project 2PathSearch 3Scan 4Filter 5Scan"},
    };
    if (funcs_with_paths(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (!shape_of(test, funcs, cases[i].text, cases[i].want)) *failed = 1;
    }
    const char *moved =
        "MATCH p = (a)-[:R*1..3]->(b) WHERE a.points < 5000 AND all(x IN nodes(p) WHERE x.points < 5000) RETURN b";
    if (!search_tests(test, funcs, moved, &found, &moves, &accepts) || !found || moves == 0 || accepts) {
        printf("  %s: the quantifier is not on the moves (%llu, accepts %d)\n", moved, (unsigned long long)moves,
               (int)accepts);
        *failed = 1;
    }
    uint32_t col = 0;
    const char *unread =
        "MATCH p = (a)-[:R*1..3]->(b) WHERE id(a) = 1 AND all(x IN nodes(p) WHERE x.points < 5000) RETURN count(*)";
    if (!path_col_of(test, funcs, unread, &col) || col != PLAN_COL_NONE) {
        printf("  %s: the path value is built though no statement reads it (%u)\n", unread, col);
        *failed = 1;
    }
    const char *read = "MATCH p = (a)-[:R*1..3]->(b) WHERE id(a) = 1 RETURN p";
    if (!path_col_of(test, funcs, read, &col) || col == PLAN_COL_NONE) {
        printf("  %s: the path value is not built though it is read\n", read);
        *failed = 1;
    }
    const char *unnamed = "MATCH (a)-[:R*1..3]->(b) WHERE id(a) = 1 RETURN count(*)";
    if (!path_col_of(test, funcs, unnamed, &col) || col != PLAN_COL_NONE) {
        printf("  %s: a path with no variable builds a path value (%u)\n", unnamed, col);
        *failed = 1;
    }
    exec_funcs_close(funcs);
}

CN_TEST(u_cypher_bind_start_filters)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, start_filters_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* COPY ... FROM: the plan shape of each form, the record of its items and options, and identifiers named COPY. */
static void copy_body(void *arg, uint32_t, int *failed)
{
    static const char *const cases[][2] = {
        {"COPY Person FROM $people", "0Result 1CopyFrom"},
        {"COPY Person:Admin FROM 'p.csv' {format: 'csv', header: true} OPTIONS {bulk: false, duplicates: 'last'}",
         "0Result 1CopyFrom"},
        {"COPY KNOWS FROM $rels {from: 'a', to: 'b', from_label: 'P', to_label: 'Q'}", "0Result 1CopyFrom"},
        {"COPY Person FROM [$a, 'b'] {key: ['id', 'k'], properties: {id: 'pid'}, skip: ['x']}, Other FROM $o",
         "0Result 1CopyFrom"},
        {"COPY R FROM 'r.csv' {type_column: 'kind', from: 'a', to: 'b'} OPTIONS {reject_limit: 3, batch_rows: 10}",
         "0Result 1CopyFrom"},
        {"COPY Person FROM 'a' + 'b'", "0Result 1CopyFrom"},
        {"COPY Person FROM 'x' {delimiter: 'a' + 'b'}", "0Result 1CopyFrom"},
        {"COPY Person FROM 'x' {delimiter: '§'}", "0Result 1CopyFrom"},
        {"COPY Person FROM 'p.csv' {columns: ['a', 'b'], types: {a: 'INTEGER'}, delimiter: ';', comment: '#'} "
         "OPTIONS {reject_limit: -1, on_error: 'skip', graph: 'g'}",
         "0Result 1CopyFrom"},
        {"COPY Person FROM 'p.tsv' {format: $f, header: $h, null_text: 'NA', outer_codec: 'gzip', all_text: true, "
         "base_iri: 'x', encoding: 'utf-8', escape: '\\\\', quote: '\"', on_error: 'stop'} OPTIONS {graph: $g}",
         "0Result 1CopyFrom"},
    };
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    if (funcs_with_count(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (!shape_of(test, funcs, cases[i][0], cases[i][1])) *failed = 1;
    static const char *const plain[] = {
        "MATCH (copy) WITH copy AS options, 1 AS from RETURN options, from",
        "UNWIND [1] AS offset RETURN offset AS copy",
    };
    for (size_t i = 0; i < sizeof plain / sizeof plain[0]; i++) {
        plan_ref root = 0;
        if (compile_n(test, funcs, plain[i], strlen(plain[i]), &root) != CN_OK) {
            printf("  %s: %s\n", plain[i], test->base.error.message);
            *failed = 1;
        }
    }
    plan_ref root = 0;
    struct plan_copy_from record = {0};
    struct plan_copy_item item = {0};
    plan_ref first = 0;
    uint64_t n_items = 0, n_names = 0;
    cn_status status = compile_n(test, funcs, cases[3][0], strlen(cases[3][0]), &root);
    if (status != CN_OK || !params_of(test, root, PLAN_OP_COPY_FROM, &record, sizeof record) ||
        plan_list_count(&test->arena, record.items, &n_items) != CN_OK || n_items != 2 || record.options != 0 ||
        plan_list_get(&test->arena, record.items, 0, &first) != CN_OK || !read_obj(test, first, &item, sizeof item) ||
        plan_list_count(&test->arena, item.names, &n_names) != CN_OK || n_names != 1 || item.options == 0 ||
        item.source == 0) {
        printf("  %s: status %u %s, items %llu\n", cases[3][0], status, test->base.error.message,
               (unsigned long long)n_items);
        *failed = 1;
    }
    status = compile_n(test, funcs, cases[1][0], strlen(cases[1][0]), &root);
    if (status != CN_OK || !params_of(test, root, PLAN_OP_COPY_FROM, &record, sizeof record) || record.options == 0 ||
        plan_list_count(&test->arena, record.items, &n_items) != CN_OK || n_items != 1) {
        printf("  %s: status %u %s\n", cases[1][0], status, test->base.error.message);
        *failed = 1;
    }
    exec_funcs_close(funcs);
}

/* Each bind error of COPY is CN_ERR_SEMANTIC and names the key it is about. */
static void copy_errors_body(void *arg, uint32_t, int *failed)
{
    static const char *const bad[][2] = {
        {"COPY Person FROM 'x' {nope: 1}", "nope"},
        {"COPY Person FROM 'x' {null: 'NA'}", "null"},
        {"COPY Person FROM 'x' {compression: 'gzip'}", "compression"},
        {"COPY Person FROM 'x' {from: 'a'}", "from"},
        {"COPY KNOWS FROM 'x' {from: 'a', to: 'b', key: 'k'}", "key"},
        {"COPY Person FROM 'x' {header: 'yes'}", "header"},
        {"COPY KNOWS:OTHER FROM 'x' {from: 'a', to: 'b'}", "from"},
        {"COPY Person FROM 'x' {properties: 'p'}", "properties"},
        {"COPY Person FROM 'x' {format: $f, skip: [1]}", "skip"},
        {"COPY Person FROM 'x' {types: 'a'}", "types"},
        {"COPY Person FROM 'x' {delimiter: 'ab'}", "delimiter"},
        {"COPY Person FROM 'x' {quote: ''}", "quote"},
        {"COPY Person FROM 'x' {format: 'xml'}", "format"},
        {"COPY Person FROM 'x' {outer_codec: 'lz4'}", "outer_codec"},
        {"COPY Person FROM 'x' OPTIONS {bulk: 1}", "bulk"},
        {"COPY Person FROM 'x' OPTIONS {nope: 1}", "nope"},
        {"COPY Person FROM 'x' OPTIONS {key: 'k'}", "key"},
        {"COPY Person FROM 'x' OPTIONS {duplicates: 'maybe'}", "duplicates"},
        {"COPY Person FROM 'x' OPTIONS {missing: 'drop'}", "missing"},
        {"COPY Person FROM 'x' OPTIONS {on_error: 'explode'}", "on_error"},
        {"COPY Person FROM 'x' OPTIONS {graph: 1}", "graph"},
        {"COPY Person FROM 'x' OPTIONS {reject_limit: 'x'}", "reject_limit"},
        {"COPY Person FROM 'x' RETURN 1 AS one", "only clause"},
        {"MATCH (n) COPY Person FROM 'x'", "only clause"},
    };
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    if (funcs_with_count(test, &funcs) != CN_OK) {
        *failed = 1;
        return;
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        plan_ref root = 0;
        cn_status status = compile_n(test, funcs, bad[i][0], strlen(bad[i][0]), &root);
        if (status != CN_ERR_SEMANTIC || strstr(test->base.error.message, bad[i][1]) == nullptr) {
            printf("  %s: status %u %s\n", bad[i][0], status, test->base.error.message);
            *failed = 1;
        }
    }
    plan_ref root = 0;
    cn_status status = compile_n(test, funcs, "COPY Person FROM 'x' {header: EXISTS { MATCH (n) RETURN n }}",
                                 strlen("COPY Person FROM 'x' {header: EXISTS { MATCH (n) RETURN n }}"), &root);
    if (status != CN_ERR_SEMANTIC || strstr(test->base.error.message, "must be a constant or a parameter") == nullptr) {
        printf("  not a constant: status %u %s\n", status, test->base.error.message);
        *failed = 1;
    }
    exec_funcs_close(funcs);
    /* A label of 1,001 bytes. Names can have any length, so COPY and CREATE both compile. */
    static char label[1002];
    static char copy_text[1100], create_text[1100];
    memset(label, 'a', sizeof label - 1);
    (void)snprintf(copy_text, sizeof copy_text, "COPY %s FROM 'x'", label);
    (void)snprintf(create_text, sizeof create_text, "CREATE (:%s)", label);
    plan_ref long_root = 0;
    cn_status copy_status = compile_n(test, funcs, copy_text, strlen(copy_text), &long_root);
    cn_status create_status = compile_n(test, funcs, create_text, strlen(create_text), &long_root);
    if (copy_status != CN_OK || create_status != CN_OK) {
        printf("  long label: COPY %u, CREATE %u\n", copy_status, create_status);
        *failed = 1;
    }
}

CN_TEST(u_cypher_copy_parse)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, copy_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_cypher_copy_errors)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, copy_errors_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
