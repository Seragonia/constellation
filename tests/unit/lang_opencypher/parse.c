/* The openCypher parser: the tree shapes of each form, refusals, resumption across turns, and every TCK statement. */
#include "cypher_test.h"

#include <stdlib.h>

struct shape {
    const char *text;
    uint16_t kind;
    uint16_t oper;
    uint32_t count;
};

static const struct shape shapes[] = {
    {"MATCH (a:A)-[r:T*1..3]->(b) WHERE a.x > 1 RETURN a, b.y AS y", CY_AST_REL, CY_DIR_RIGHT, 1},
    {"MATCH (a)<-[:T|:U]-(b)--(c) RETURN *", CY_AST_REL, CY_DIR_LEFT, 1},
    {"MATCH (a)<-[:T|:U]-(b)--(c) RETURN *", CY_AST_LABEL_OR, 0, 1},
    {"OPTIONAL MATCH (n:A:B {k: 1}) RETURN n", CY_AST_LABEL_AND, 0, 1},
    {"MATCH (n:(A|B)&!C) RETURN n", CY_AST_LABEL_NOT, 0, 1},
    {"MATCH p = (a)-->(b) RETURN p", CY_AST_PATH, 0, 1},
    {"MATCH p = shortestPath((a)-[*]-(b)) RETURN p", CY_AST_CLAUSE, CY_KW_ANY, 1},
    {"MATCH ((a)-[:R]->(b) WHERE a.x < b.x)+ RETURN 1", CY_AST_QUANTIFIED, 0, 1},
    {"MATCH SHORTEST 2 GROUPS (a)-->{1,3}(b) RETURN a", CY_AST_RANGE, CY_P_LBRACE, 1},
    {"UNWIND [1, 2, 3] AS x WITH x WHERE x > 1 RETURN x ORDER BY x DESC SKIP 1 LIMIT 2", CY_AST_SORT_ITEM, CY_KW_DESC,
     1},
    {"RETURN [x IN range(1, 10) WHERE x % 2 = 0 | x * x] AS l", CY_AST_LIST_COMPREHENSION, 0, 1},
    {"MATCH (a) RETURN [(a)-->(b:B) WHERE b.x | b.y] AS l", CY_AST_PATTERN_COMPREHENSION, 0, 1},
    {"MATCH (a) RETURN [p = (a)-->() | p] AS l", CY_AST_PATTERN_COMPREHENSION, 0, 1},
    {"RETURN CASE WHEN 1 = 1 THEN 'a' ELSE 'b' END, CASE 2 WHEN 1, 2 THEN 'x' END", CY_AST_CASE, 0, 2},
    {"RETURN reduce(s = 0, x IN [1, 2] | s + x) AS r", CY_AST_REDUCE, 0, 1},
    {"RETURN all(x IN [1] WHERE x > 0), none(x IN [] WHERE true)", CY_AST_QUANTIFIER, 0, 2},
    {"MATCH (n) RETURN n {.name, .*, k: 1, n} AS m", CY_AST_MAP_SELECTOR, 0, 4},
    {"MATCH (n) WHERE EXISTS { (n)-->(:B) } AND COUNT { MATCH (n)-->() RETURN 1 } > 1 RETURN n", CY_AST_SUBQUERY, 0, 2},
    {"MATCH (n) WHERE (n)-->() RETURN count(*), count(DISTINCT n), n:A", CY_AST_COUNT_STAR, 0, 1},
    {"MATCH (n) WHERE (n)-->() RETURN count(*), count(DISTINCT n), n:A", CY_AST_LABEL_TEST, 0, 1},
    {"RETURN [1, 2, 3][1..], [1, 2][0], 'abc'[..2]", LANG_AST_SLICE, 0, 2},
    {"MERGE (a:A {k: 1}) ON CREATE SET a.c = 1 ON MATCH SET a.m = 2, a += {x: 1} RETURN a", CY_AST_SET_ITEM, 0, 3},
    {"MATCH (a) SET a:B, a.x = 1 REMOVE a:C, a.y DETACH DELETE a", CY_AST_CLAUSE, CY_KW_DELETE, 1},
    {"CALL db.labels() YIELD label AS l WHERE l <> 'x' RETURN l", CY_AST_PROCEDURE, 0, 1},
    {"CALL test.proc", CY_AST_PROCEDURE, 0, 1},
    {"MATCH (a) CALL { WITH a RETURN a.x AS x } RETURN x UNION ALL RETURN 1 AS x", CY_AST_UNION, 0, 1},
    {"FOREACH (x IN [1, 2] | CREATE (:N {v: x}))", CY_AST_CLAUSE, CY_KW_CREATE, 1},
    {"LOAD CSV WITH HEADERS FROM 'file:///a.csv' AS row FIELDTERMINATOR ';' RETURN row", CY_AST_CLAUSE, CY_KW_LOAD, 1},
    {"COPY Person:Admin FROM 'p.csv' {header: true}, Other FROM $o OPTIONS {bulk: false}", CY_AST_CLAUSE, CY_KW_COPY,
     1},
    {"COPY Person FROM $a, Other FROM [$b, 'c'] {key: 'id'}", CY_AST_COPY_ITEM, 0, 2},
    {"RETURN toUpper('a') + 1, a.b.c(1), $p, -1 ^ 2, NOT true IS NULL;", LANG_AST_CALL, 0, 2},
};

/* One node at a child index path. Kind 0 means an empty slot, and flags must all be set. */
struct probe {
    const char *text;
    const char *path;
    uint16_t kind;
    uint16_t oper;
    uint32_t flags;
};

static const struct probe probes[] = {
    {"MATCH (n:A|B&C) RETURN n", "0.0.0.2.1", CY_AST_LABEL_OR, 0, 0},
    {"MATCH (a)-->{2}(b) RETURN a", "0.0.0.3.1.1", LANG_AST_LITERAL, 0, 0},
    {"MATCH (a)-[*2]->(b) RETURN a", "0.0.0.3.4.1", LANG_AST_LITERAL, 0, 0},
    {"RETURN 1 OFFSET 2", "0.1", CY_AST_CLAUSE, CY_KW_SKIP, 0},
    {"MERGE (a) ON CREATE SET a.x = 1 ON MATCH SET a.y = 2", "0.1", CY_AST_CLAUSE, CY_KW_ON, CY_FLAG_ON_CREATE},
    {"MERGE (a) ON CREATE SET a.x = 1 ON MATCH SET a += {y: 2}", "0.2.0", CY_AST_SET_ITEM, CY_P_PLUS_EQ, 0},
    {"MATCH (a) DETACH DELETE a", "1", CY_AST_CLAUSE, CY_KW_DELETE, CY_FLAG_DETACH},
    {"RETURN [1][..2]", "0.0.0.1", 0, 0, 0},
    {"RETURN [1][..2]", "0.0.0.2", LANG_AST_LITERAL, 0, 0},
    {"RETURN [x IN l | x]", "0.0.0.2", 0, 0, 0},
    {"RETURN [x IN l | x]", "0.0.0.3", LANG_AST_VARIABLE, 0, 0},
    {"WITH ALL 1 AS x RETURN ALL x", "1.0.0", LANG_AST_VARIABLE, 0, 0},
    {"RETURN all(x IN [1] WHERE x > 0) AS a", "0.0.0", CY_AST_QUANTIFIER, CY_KW_ALL, 0},
    {"RETURN ALL all(x IN [1] WHERE x > 0)", "0.0.0", CY_AST_QUANTIFIER, CY_KW_ALL, 0},
    {"RETURN count(ALL all(x IN [1] WHERE true))", "0.0.0.0", CY_AST_QUANTIFIER, CY_KW_ALL, 0},
    {"RETURN count(ALL 1)", "0.0.0.0", LANG_AST_LITERAL, 0, 0},
};

static const char *const refused[] = {
    "MATCH (n) SET (n.x) = 5",
    "MATCH (n) SET (n):L",
    "",
    "RETURN",
    "MATCH (a RETURN a",
    "MATCH (a)-[r]-(b RETURN 1",
    "RETURN [1, 2",
    "RETURN {a 1}",
    "RETURN {, }",
    "RETURN [, ]",
    "RETURN {1}",
    "RETURN [[[]] AS x",
    "RETURN 1 RETURN",
    "MATCH (a)-[:]->(b) RETURN 1",
    "RETURN CASE END",
    "MATCH (n) RETURN n ORDER n",
    "UNION RETURN 1",
    "RETURN 1 +",
    "RETURN reduce(s, x IN l | s)",
    "MATCH (n {a: 1}:A) RETURN n",
    "MATCH ($p:A) RETURN 1",
    "MATCH ()-[r {}:R]->() RETURN 1",
    "CREATE (n {a: 1} + {b: 2})",
    "MERGE (n $p.x)",
};

static void shapes_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    for (uint32_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++) {
        plan_ref root = 0;
        cn_status status = cypher_test_parse(test, shapes[i].text, &root);
        uint32_t count = status == CN_OK ? cypher_test_count(test, root, shapes[i].kind, shapes[i].oper) : 0;
        if (status != CN_OK || count != shapes[i].count) {
            printf("  status %u at %llu %s, %u of kind %u: %s\n", status, (unsigned long long)test->base.error.position,
                   status == CN_OK ? "" : test->base.error.message, count, shapes[i].kind, shapes[i].text);
            *failed = 1;
        }
    }
    for (uint32_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        const struct probe *probe = &probes[i];
        plan_ref root = 0, ref = 0;
        struct lang_ast node;
        bool found = cypher_test_parse(test, probe->text, &root) == CN_OK &&
                     cypher_test_at(test, root, probe->path, &ref, &node);
        if (!found || node.kind != probe->kind || node.op != probe->oper ||
            (node.flags & probe->flags) != probe->flags) {
            printf("  at %s: kind %u op %u flags %u: %s\n", probe->path, node.kind, node.op, node.flags, probe->text);
            *failed = 1;
        }
    }
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        plan_ref root = 0;
        cn_status status = cypher_test_parse(test, refused[i], &root);
        if (status != CN_ERR_SYNTAX || test->base.error.phase != CN_PHASE_COMPILE) {
            printf("  accepted (status %u): %s\n", status, refused[i]);
            *failed = 1;
        }
    }
}

CN_TEST(u_cypher_parse)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, shapes_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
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

/* Nesting deeper than any stack: lists, parentheses and subqueries 20,000 deep parse in many bounded turns. */
static void deep_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    enum : uint32_t { DEPTH = 20000, FORM_BYTES = 64 };
    static const char *const forms[][5] = {
        {"RETURN ", "[", "1", "]", ""},
        {"RETURN ", "(", "1", ")", ""},
        {"MATCH (n) WHERE ", "EXISTS { MATCH (n) WHERE ", "true", " }", " RETURN n"},
    };
    for (uint32_t form = 0; form < sizeof forms / sizeof forms[0]; form++) {
        struct text_buf buf = {malloc((size_t)DEPTH * FORM_BYTES), 0};
        if (buf.bytes == nullptr) {
            *failed = 1;
            return;
        }
        append(&buf, forms[form][0], 1);
        append(&buf, forms[form][1], DEPTH);
        append(&buf, forms[form][2], 1);
        append(&buf, forms[form][3], DEPTH);
        append(&buf, forms[form][4], 1);
        plan_ref root = 0;
        uint32_t turns = 0;
        cn_status status = cypher_test_parse_n(test, buf.bytes, buf.len, &root, &turns);
        free(buf.bytes);
        if (status != CN_OK || turns < 2) {
            printf("  form %u: status %u %s after %u turns\n", form, status, test->base.error.message, turns);
            *failed = 1;
        }
    }
}

CN_TEST(u_cypher_parse_deep)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, deep_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

#ifdef CN_TCK_CORPUS
/* A statement that the parser accepts although the TCK expects a syntax error. The binder owns the check when the tree
 * holds a pattern used as a value or a procedure call (in-query YIELD *). */
static bool binder_owns(struct plan_test *test, plan_ref root)
{
    uint32_t subqueries = cypher_test_count(test, root, CY_AST_SUBQUERY, 0);
    return subqueries > cypher_test_count(test, root, CY_AST_SUBQUERY, CY_KW_EXISTS) ||
           cypher_test_count(test, root, CY_AST_PROCEDURE, 0) > 0;
}

static bool corpus_ok(const char *kind, cn_status status, struct plan_test *test, plan_ref root)
{
    if (strcmp(kind, "accept") == 0) return status == CN_OK;
    if (strcmp(kind, "reject") == 0) return status == CN_ERR_SYNTAX || (status == CN_OK && binder_owns(test, root));
    return status == CN_OK || status == CN_ERR_SYNTAX;
}

static void corpus_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static const char path[] = CN_TCK_CORPUS;
    FILE *list = fopen(path, "rb");
    if (list == nullptr) {
        printf("  no corpus at %s\n", path);
        *failed = 1;
        return;
    }
    static char line[1 << 20];
    uint32_t cases = 0, wrong = 0;
    while (fgets(line, sizeof line, list) != nullptr) {
        const char *kind = nullptr, *name = nullptr, *error = nullptr;
        char *text = nullptr;
        if (!cypher_test_split(line, &kind, &name, &text, &error)) continue;
        cases++;
        size_t len = cypher_test_unescape(text);
        plan_ref root = 0;
        cn_status status = cypher_test_parse_n(test, text, len, &root, nullptr);
        if (corpus_ok(kind, status, test, root)) continue;
        if (wrong < 60)
            printf("  %s %s: status %u at %llu %s\n    %s\n", kind, name, status,
                   (unsigned long long)test->base.error.position, status == CN_OK ? "" : test->base.error.message,
                   text);
        wrong++;
    }
    fclose(list);
    printf("  %u TCK statements, %u wrong\n", cases, wrong);
    if (cases == 0 || wrong != 0) *failed = 1;
}
#endif

CN_TEST(c_cypher_tck_parse)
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
