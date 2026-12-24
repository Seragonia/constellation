/* u_exec_lang_match, u_exec_lang_paths: openCypher statements compiled by lang, planned by opt and run by exec over the
 * store double. The batch of every operator is laid out from the output columns that lang_columns gave its node. */
#include "cn_test.h"
#include "exec_test.h"
#include "lang.h"
#include "opt.h"
#include "store_double.h"

#include <stdlib.h>

enum : uint64_t { GRAPH = 1 };
enum : uint32_t { ROWS_MAX = 64 };

struct statement {
    const char *text;
    const char *rows; /* in sorted order, unless ordered */
    bool ordered;
    cn_status status; /* the error the statement ends with */
};

/* What the store holds before a list runs: the chain graph below, nothing, or the people that the first statement
 * makes. */
enum graph_kind : uint8_t { GRAPH_CHAIN, GRAPH_EMPTY, GRAPH_PEOPLE };

static struct exec_test fixture;
static uint8_t fake_txn;
static const struct statement *statements;
static uint32_t n_statements;
static enum graph_kind graph_kind;

static plan_ref last_plan; /* the physical plan of the last statement that reached exec, shown when it fails */
static bool no_scans;      /* every plan of the list reads its nodes by id: a Scan in one fails it */
static bool keyed_joins;   /* every MATCH of the list pairs its rows with a keyed Join: a plan without one fails it */

static bool (*plan_shape)(plan_ref); /* what every plan of the list is or holds */
extern _Atomic uint32_t exec_test_fixed_calls, exec_test_regexes;

static cn_status scan_row(void *found, const struct plan_explain_row *row)
{
    if (row->op == PLAN_OP_SCAN) *(bool *)found = true;
    return CN_OK;
}

/* Counts inner Joins and HashJoins up and every other Join down, so that a plan which pairs rows only by keys counts
 * above zero. */
static cn_status join_row(void *score, const struct plan_explain_row *row)
{
    if (row->op == PLAN_OP_HASH_JOIN) *(int *)score += 1;
    if (row->op == PLAN_OP_JOIN) *(int *)score += row->join_kind == PLAN_JOIN_INNER ? 1 : -100;
    return CN_OK;
}

static cn_status plan_row(void *, const struct plan_explain_row *row)
{
    printf("  %*s%.*s\n", (int)(2 * row->depth), "", (int)row->op_name.len, (const char *)row->op_name.ptr);
    return CN_OK;
}

/* Compiles text, plans it and runs it, with the rows as text in out. */
static cn_status query(const char *text, char *out, size_t cap)
{
    static struct lang_compile compile; // larger than a test frame may be
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    bool done = false;
    out[0] = 0;
    cn_status status = lang_compile_open(&compile, &fixture.ctx, CN_LANG_OPENCYPHER, &src, nullptr);
    while (status == CN_OK && !done) {
        status = lang_compile_step(&compile, &done);
        plan_arena_unpin_all(&fixture.arena);
    }
    plan_ref logical = status == CN_OK ? lang_compile_result(&compile) : 0;
    lang_compile_close(&compile);
    CN_TRY(status);
    static const struct opt_costs costs = {100, 3221.225472, 2147.483648, 0.05, 0.2};
    struct opt opt = {0};
    struct opt_env env = {
        .txn = fixture.ctx.txn, .run = &fixture.ctx.run, .graph = GRAPH, .costs = &costs, .funcs = fixture.ctx.funcs};
    status = opt_open(&opt, &fixture.arena, logical, &env);
    for (done = false; status == CN_OK && !done;) {
        status = opt_step(&opt, &done);
        plan_arena_unpin_all(&fixture.arena);
    }
    plan_ref physical = status == CN_OK ? opt_result(&opt) : 0;
    opt_close(&opt);
    CN_TRY(status);
    last_plan = physical;
    uint32_t batches = 0;
    return exec_test_rows(&fixture, physical, 40, out, cap, &batches);
}

static int row_cmp(const void *lhs, const void *rhs)
{
    return strcmp(*(const char *const *)lhs, *(const char *const *)rhs);
}

/* Sorts the rows of text, each of which ends in ';', so that a case does not depend on the order in which the plan
 * gives them. */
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

/* Parameters in order of first appearance: 26, then 'Ann'. */
static cn_status param_value(void *, uint32_t index, val_ref *out)
{
    if (index > 1) return CN_ERR_ARGUMENT;
    *out = index == 0 ? (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 26}
                      : (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"Ann", 3}};
    return CN_OK;
}

/* Ann 30 and Bob 25 are both P, Cid 35 is P and Q, and Dan is Q and has no age. Ann knows Bob (w 1), Bob knows Cid (w
 * 2), and Ann likes Cid. Nodes get ids from 100 and relationships from 500. */
static const char people[] = "CREATE (a:P {name: 'Ann', age: 30}), (b:P {name: 'Bob', age: 25}), "
                             "(c:P:Q {name: 'Cid', age: 35}), (d:Q {name: 'Dan'}), "
                             "(a)-[:K {w: 1}]->(b), (b)-[:K {w: 2}]->(c), (a)-[:L]->(c)";

static bool read_only_plans; /* the statements hold no write: exec_ctx.read_only */

/* The chain graph: nodes 1 to 6, with relationships 1-2, 2-3, 3-6, 1-4, 4-6, 2-5 and 5-4, all of type R, with ids from
 * 500. */
static void statements_body(void *, uint32_t, int *failed)
{
    static char got[1u << 12];
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    fixture.ctx.param = param_value;
    store_dbl.sch = fixture.ctx.sch;
    if (graph_kind == GRAPH_CHAIN) {
        for (uint64_t id = 1; id <= 6; id++) sd_node_add(GRAPH, id);
        struct sd_name *type = &store_dbl.name[store_dbl.n_names];
        *type = (struct sd_name){.kind = FMT_NAME_RTYPE, .len = 1, .text = "R"};
        uint64_t type_id = SD_NAME_BASE + store_dbl.n_names++;
        const uint64_t rels[][2] = {{1, 2}, {2, 3}, {3, 6}, {1, 4}, {4, 6}, {2, 5}, {5, 4}};
        for (uint32_t i = 0; i < sizeof rels / sizeof rels[0]; i++)
            (void)sd_rel_add(GRAPH, rels[i][0], type_id, rels[i][1]);
    } else if (graph_kind == GRAPH_PEOPLE) {
        CN_CHECK(query(people, got, sizeof got) == CN_OK && got[0] == 0);
    }
    fixture.ctx.read_only = read_only_plans;
    for (uint32_t i = 0; i < n_statements; i++) {
        fixture.base.error.message[0] = 0;
        last_plan = 0;
        cn_status status = query(statements[i].text, got, sizeof got);
        if (!statements[i].ordered) rows_sort(got);
        bool scans = false;
        if (no_scans && last_plan != 0) (void)plan_explain(&fixture.arena, last_plan, 0, scan_row, &scans);
        int joins = 1;
        if (keyed_joins && last_plan != 0 && strncmp(statements[i].text, "MATCH", 5) == 0) {
            joins = 0;
            (void)plan_explain(&fixture.arena, last_plan, 0, join_row, &joins);
        }
        const bool shaped = plan_shape == nullptr || (last_plan != 0 && plan_shape(last_plan));
        if (status == statements[i].status && strcmp(got, statements[i].rows) == 0 && !scans && joins > 0 && shaped)
            continue;
        if (!shaped) printf("  the plan has not the shape of its list\n");
        printf("  %s\n  status %u %s\n  rows %s\n  want %s\n", statements[i].text, status, fixture.base.error.message,
               got, statements[i].rows);
        if (last_plan != 0) (void)plan_explain(&fixture.arena, last_plan, 0, plan_row, nullptr);
        *failed = 1; // every statement reports
    }
    CN_CHECK(exec_test_close(&fixture));
}

static bool statements_run(const struct statement *list, uint32_t n, enum graph_kind kind)
{
    statements = list;
    n_statements = n;
    graph_kind = kind;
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
#define RUN(list, kind) CN_CHECK(statements_run(list, sizeof list / sizeof list[0], kind))

/* Scan, Expand, Filter, Project, Distinct, Aggregate, Sort and Limit, Apply (OPTIONAL MATCH, EXISTS), a sub-plan that a
 * Project runs inline, and a relationship column that holds null. */
CN_TEST(u_exec_lang_match)
{
    static const struct statement list[] = {
        S("MATCH (n) RETURN n", "n1;n2;n3;n4;n5;n6;"),
        S("MATCH (n) WHERE id(n) = 1 RETURN n, id(n) + 1", "n1,2;"),
        S("MATCH (a)-[r]->(b) RETURN a, b", "n1,n2;n1,n4;n2,n3;n2,n5;n3,n6;n4,n6;n5,n4;"),
        S("MATCH (a)-[r]->(b) WHERE id(a) = 1 RETURN r, b", "r500,n2;r503,n4;"),
        S("MATCH (a)-->(b)-->(c) RETURN a, c", "n1,n3;n1,n5;n1,n6;n2,n4;n2,n6;n5,n6;"),
        S("MATCH (n) WITH n WHERE id(n) > 4 RETURN n", "n5;n6;"),
        O("MATCH (n) RETURN n ORDER BY id(n) DESC LIMIT 2", "n6;n5;"),
        S("MATCH (a)-->(b) RETURN DISTINCT b", "n2;n3;n4;n5;n6;"),
        S("MATCH (n) RETURN count(n)", "6;"),
        S("MATCH (a)-->(b) RETURN a, count(b)", "n1,2;n2,2;n3,1;n4,1;n5,1;"),
        S("MATCH (a) OPTIONAL MATCH (a)-[r]->(b) RETURN a, r, b",
          "n1,r500,n2;n1,r503,n4;n2,r501,n3;n2,r505,n5;n3,r502,n6;n4,r504,n6;n5,r506,n4;n6,-,-;"),
        S("MATCH (a) OPTIONAL MATCH (a)-->(b)-->(c) RETURN a, c",
          "n1,n3;n1,n5;n1,n6;n2,n4;n2,n6;n3,-;n4,-;n5,n6;n6,-;"),
        S("MATCH (a) WHERE EXISTS { (a)-->()-->() } RETURN a", "n1;n2;n5;"),
        S("MATCH (a) RETURN a, size([x IN [1, 2] WHERE EXISTS { (a)-->() }])", "n1,2;n2,2;n3,2;n4,2;n5,2;n6,0;"),
    };
    RUN(list, GRAPH_CHAIN);
}

/* A row without columns: statements that begin on an Argument without a caller. */
CN_TEST(u_exec_lang_empty_row)
{
    static const struct statement list[] = {
        S("RETURN 1", "1;"),
        S("RETURN 1 AS a, 'x' AS b", "1,x;"),
        O("UNWIND [1, 2] AS x RETURN x", "1;2;"),
        S("WITH 1 AS a WITH a + 1 AS b RETURN b", "2;"),
        S("RETURN count(*)", "1;"),
        S("MATCH (n) WHERE id(n) > 6 RETURN count(*)", "0;"),
    };
    RUN(list, GRAPH_CHAIN);
}

/* CREATE of nodes and relationships, including labels and properties; read back by MATCH. A statement without RETURN
 * returns no rows. */
CN_TEST(u_exec_lang_create)
{
    static const struct statement list[] = {
        S("CREATE (n)", ""),
        S("CREATE (n:A {k: 1, s: 'x'}) RETURN n.k, n.s", "1,x;"),
        S("CREATE (a:A {k: 2})-[r:T {w: 5}]->(b:B {k: 3}) RETURN a.k, r.w, b.k", "2,5,3;"),
        S("MATCH (n:A) RETURN n.k", "1;2;"),
        S("MATCH (n) WHERE n:A RETURN n", "n101;n102;"),
        S("MATCH (n) RETURN n, labels(n)", "n100,[];n101,[A];n102,[A];n103,[B];"),
        S("MATCH (a)-[r:T]->(b) RETURN a.k, r.w, b.k, labels(b), type(r)", "2,5,3,[B],T;"),
        S("MATCH (n) RETURN count(*)", "4;"),
        S("UNWIND [10, 11] AS x CREATE (n:C {k: x}) RETURN n.k", "10;11;"),
        O("MATCH (n:C) RETURN n.k ORDER BY n.k DESC", "11;10;"),
        S("MATCH (a:A {k: 1}), (b:B) CREATE (a)-[:T]->(b)", ""),
        S("MATCH (a:A)-[:T]->(b:B) RETURN a.k, b.k", "1,3;2,3;"),
        S("CREATE (a)-[:T]->(b)<-[:T]-(c) RETURN id(a) < id(b), id(b) < id(c)", "t,t;"),
        S("MATCH ()-[r:T]->() RETURN count(r)", "4;"),
        S("CREATE (a:D {k: 7}), (:D {k: a.k + 1})-[:T {w: a.k}]->(a)", ""),
        S("MATCH (b:D)-[r:T]->(a:D) RETURN a.k, b.k, r.w", "7,8,7;"),
        S("MATCH (:D) CREATE (:E) WITH * MATCH (:D) CREATE (:F)", ""),
        S("MATCH (e:E), (f:F) RETURN count(DISTINCT e), count(DISTINCT f)", "2,4;"),
    };
    RUN(list, GRAPH_EMPTY);
}

/* WHERE on properties, labels, IN and the string tests, with label expressions and property maps in the pattern. */
CN_TEST(u_exec_lang_where)
{
    static const struct statement list[] = {
        S("MATCH (n:P) WHERE n.age > 26 RETURN n.name", "Ann;Cid;"),
        S("MATCH (n) WHERE n.age IS NULL RETURN n.name", "Dan;"),
        S("MATCH (n) WHERE n.age IS NOT NULL RETURN count(*)", "3;"),
        S("MATCH (n) WHERE n.name IN ['Ann', 'Dan'] RETURN n.name", "Ann;Dan;"),
        S("MATCH (n) WHERE n.name STARTS WITH 'C' RETURN n.name", "Cid;"),
        S("MATCH (n) WHERE n.name ENDS WITH 'n' RETURN n.name", "Ann;Dan;"),
        S("MATCH (n) WHERE n.name CONTAINS 'o' RETURN n.name", "Bob;"),
        S("MATCH (n) WHERE n:P AND NOT n:Q RETURN n.name", "Ann;Bob;"),
        S("MATCH (n:P:Q) RETURN n.name", "Cid;"),
        S("MATCH (n:P&Q) RETURN n.name", "Cid;"),
        S("MATCH (n:P|Q) RETURN count(n)", "4;"),
        S("MATCH (n:!P) RETURN n.name", "Dan;"),
        S("MATCH (n {name: 'Bob'}) RETURN n.age", "25;"),
        S("MATCH (n:P {age: 35, name: 'Cid'}) RETURN n.name", "Cid;"),
        S("MATCH (a)-[r:K]->(b) WHERE r.w >= 2 RETURN a.name, b.name", "Bob,Cid;"),
        S("MATCH (a)-[r:K {w: 1}]->(b) RETURN a.name, b.name", "Ann,Bob;"),
        S("MATCH (a)-[r:K|L]->(b) RETURN a.name, type(r), b.name", "Ann,K,Bob;Ann,L,Cid;Bob,K,Cid;"),
        S("MATCH (a)<-[r]-(b) RETURN a.name, b.name", "Bob,Ann;Cid,Ann;Cid,Bob;"),
        S("MATCH (a)-[r:K]-(b) RETURN a.name, b.name", "Ann,Bob;Bob,Ann;Bob,Cid;Cid,Bob;"),
        S("MATCH (n) WHERE n.age >= 25 AND n.age < 35 OR n.name = 'Dan' RETURN n.name", "Ann;Bob;Dan;"),
        S("MATCH (n) WHERE NOT n.age > 26 RETURN n.name", "Bob;"),
        S("MATCH (n) WHERE n.age = 30 XOR n.name = 'Bob' RETURN n.name", "Ann;Bob;"),
        S("MATCH (a), (b) WHERE a.age < b.age RETURN a.name, b.name", "Ann,Cid;Bob,Ann;Bob,Cid;"),
        S("MATCH (a:Q), (b:Q) WHERE a <> b RETURN a.name, b.name", "Cid,Dan;Dan,Cid;"),
        S("MATCH (a:Q), (b) WHERE b:P RETURN a.name, b.name", "Cid,Ann;Cid,Bob;Cid,Cid;Dan,Ann;Dan,Bob;Dan,Cid;"),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* RETURN expressions, aliases, DISTINCT, ORDER BY, SKIP and LIMIT, and CASE. */
CN_TEST(u_exec_lang_return)
{
    static const struct statement list[] = {
        S("RETURN 1 + 2 * 3, 7 / 2, 7 % 3, 2 ^ 3, -5, 1.5 + 1", "7,3,1,8.0,-5,2.5;"),
        S("RETURN 'a' + 'b', toUpper('x'), size('abc'), toString(12), toInteger('7')", "ab,X,3,12,7;"),
        S("RETURN null IS NULL, 1 = 1, 1 <> 2, null = 1, true AND null, false AND null, true OR null",
          "t,t,t,-,-,f,t;"),
        S("RETURN CASE WHEN true OR 1/0 > 0 THEN 1 ELSE 0 END AS x", "1;"),
        S("UNWIND [0] AS i WITH i WHERE false AND 1/i > 0 RETURN i", ""),
        S("RETURN 1 < 2, 'a' < 'b', 1 <= 1.0, coalesce(null, 3), abs(-2)", "t,t,t,3,2;"),
        O("MATCH (n:P) RETURN n.name AS who ORDER BY who", "Ann;Bob;Cid;"),
        O("MATCH (n:P) RETURN n.name ORDER BY n.age DESC", "Cid;Ann;Bob;"),
        O("MATCH (n:P) RETURN n.name ORDER BY n.age DESC SKIP 1 LIMIT 1", "Ann;"),
        O("MATCH (n) RETURN n.name ORDER BY n.age, n.name SKIP 2", "Cid;Dan;"),
        O("MATCH (n) RETURN n.name ORDER BY n.name LIMIT 0", ""),
        O("MATCH ()-[r]->(b) RETURN b.name, r.w ORDER BY b.name DESC, r.w", "Cid,2;Cid,-;Bob,1;"),
        O("MATCH (n) RETURN n.name AS x, n.age * 2 AS y ORDER BY y DESC, x LIMIT 3", "Dan,-;Cid,70;Ann,60;"),
        S("MATCH (n) RETURN DISTINCT labels(n)", "[P,Q];[P];[Q];"),
        S("MATCH (a)-[:K]->(b) RETURN DISTINCT a.age > 26", "f;t;"),
        O("MATCH (a)-->(b) RETURN DISTINCT a.name ORDER BY a.name DESC", "Bob;Ann;"),
        S("MATCH (n) RETURN *", "n100;n101;n102;n103;"),
        S("MATCH (n:P) RETURN n.name, properties(n).age, keys(n)",
          "Ann,30,[age,name];Bob,25,[age,name];Cid,35,[age,name];"),
        S("RETURN CASE WHEN 1 > 2 THEN 'a' ELSE 'b' END, CASE 3 WHEN 1 THEN 'x' WHEN 3 THEN 'y' END, "
          "CASE WHEN false THEN 1 END",
          "b,y,-;"),
        O("MATCH (n:P) RETURN n.name, CASE WHEN n.age > 28 THEN 'old' ELSE 'young' END AS c ORDER BY n.name",
          "Ann,old;Bob,young;Cid,old;"),
        O("MATCH (n) RETURN CASE n.name WHEN 'Dan' THEN 0 ELSE n.age END AS a ORDER BY a", "0;25;30;35;"),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* Aggregates with and without grouping, with DISTINCT inside, and over no row. */
CN_TEST(u_exec_lang_aggregate)
{
    static const struct statement list[] = {
        S("UNWIND range(1, 3000) AS i WITH toString(i % 3) AS s, i ORDER BY s, i DESC "
          "WITH collect(i) AS l RETURN l[0], l[999], l[1000]",
          "3000,3,2998;"),
        S("UNWIND range(1, 3000) AS i WITH toString(i % 3) AS s, i ORDER BY s, i DESC LIMIT 2 "
          "RETURN collect(i)",
          "[3000,2997];"),
        S("MATCH (n:P) RETURN count(n), sum(n.age), avg(n.age), min(n.age), max(n.age)", "3,90,30.0,25,35;"),
        S("MATCH (n) RETURN count(n.age), count(*)", "3,4;"),
        S("MATCH (n:P) WITH n ORDER BY n.name RETURN collect(n.name)", "[Ann,Bob,Cid];"),
        S("UNWIND range(1,5000) AS i WITH i%100 AS k, collect(i) AS v UNWIND v AS x RETURN count(x),sum(x)",
          "5000,12502500;"),
        S("MATCH (n) UNWIND labels(n) AS l RETURN l, count(*)", "P,3;Q,2;"),
        S("MATCH (n) RETURN n:Q AS q, count(*), max(n.age)", "f,2,30;t,2,35;"),
        S("MATCH (n:P) RETURN count(DISTINCT n.age > 26), count(DISTINCT n.name)", "2,3;"),
        S("MATCH (n) WHERE n.age > 100 RETURN count(n), sum(n.age), collect(n.name), min(n.age), avg(n.age)",
          "0,0,[],-,-;"),
        S("MATCH (n) WHERE n.age > 100 RETURN n.name, count(*)", ""),
        S("MATCH (a)-[r:K]->(b) RETURN a.name, sum(r.w) + 1", "Ann,2;Bob,3;"),
        S("MATCH (a)-[r]->(b) RETURN b.name, count(r), size(collect(type(r)))", "Bob,1,1;Cid,2,2;"),
        S("MATCH (n) RETURN min(n.name), max(n.name), sum(1.5)", "Ann,Dan,6.0;"),
        O("MATCH (n:P) RETURN n.age > 26 AS old, count(*) AS c ORDER BY c DESC", "t,2;f,1;"),
        S("MATCH (n) RETURN count(*) + 1, count(*) * 2", "5,8;"),
    };
    RUN(list, GRAPH_PEOPLE);
}

CN_TEST(u_exec_lang_count_rows)
{
    static const struct statement list[] = {
        S("MATCH (a)-[]->(b) RETURN sum(1)", "3;"),
        S("MATCH (a)-[]->(b) RETURN count(*)", "3;"),
        S("MATCH (a)-[:K]->(b) RETURN sum(1)", "2;"),
        S("MATCH (a)-[:K]->(b) RETURN count(*)", "2;"),
        S("MATCH (a)<-[:K]-(b) RETURN sum(1)", "2;"),
        S("MATCH (a)<-[:K]-(b) RETURN count(*)", "2;"),
        S("MATCH (a)-[:K]-(b) RETURN sum(1)", "4;"),
        S("MATCH (a)-[:K]-(b) RETURN count(*)", "4;"),
        S("MATCH (a:P)-[:K]->(b:Q) RETURN sum(1)", "1;"),
        S("MATCH (a:P)-[:K]->(b:Q) RETURN count(*)", "1;"),
        S("MATCH (a:P)-[:K*1..1]->(b:Q) RETURN count(*)", "1;"),
        S("MATCH (a:P)-[:K*1..1]->(b:Q) RETURN sum(1)", "1;"),
        S("MATCH (a)-[:K|L*1..1]->(b:Q) RETURN count(*)", "2;"),
        S("MATCH (a)-[:K|L*1..1]->(b:Q) RETURN sum(1)", "2;"),
        S("MATCH (n {name: 'Ann'})-[]->() RETURN count(*)", "2;"),
        S("MATCH (n {name: 'Ann'})-[]->() RETURN sum(1)", "2;"),
        S("MATCH (a)-[]->(b:Q) RETURN sum(1)", "2;"),
        S("MATCH (a)-[]->(b:Q) RETURN count(*)", "2;"),
        S("MATCH (a)-[:K|L]->(b) RETURN sum(1)", "3;"),
        S("MATCH (a)-[:K|L]->(b) RETURN count(*)", "3;"),
        S("MATCH (a)-[]->()-[]->(b) RETURN sum(1)", "1;"),
        S("MATCH (a)-[]->()-[]->(b) RETURN count(*)", "1;"),
        S("MATCH (a)-[]-()-[]-(b) RETURN sum(1)", "6;"),
        S("MATCH (a)-[]-()-[]-(b) RETURN count(*)", "6;"),
        S("MATCH (a:P)-[:K]->()-[:K]->(b:P) RETURN sum(1)", "1;"),
        S("MATCH (a:P)-[:K]->()-[:K]->(b:P) RETURN count(*)", "1;"),
        S("MATCH (a)-[]->()<-[]-(b) RETURN sum(1)", "2;"),
        S("MATCH (a)-[]->()<-[]-(b) RETURN count(*)", "2;"),
        S("MATCH (a)-[r]-()-[s]-(b:Q) RETURN sum(1)", "2;"),
        S("MATCH (a)-[r]-()-[s]-(b:Q) RETURN count(*)", "2;"),
        S("MATCH (a)-[]-()-[]-()-[]-(b) RETURN sum(1)", "6;"),
        S("MATCH (a)-[]-()-[]-()-[]-(b) RETURN count(*)", "6;"),
        S("MATCH (a)-[r]->(b) RETURN sum(1)", "3;"),
        S("MATCH (a)-[r]->(b) RETURN count(b)", "3;"),
        S("MATCH (a)-[r]->(b) RETURN count(r)", "3;"),
        S("MATCH (a)-[r]->(b) RETURN count(*), count(b)", "3,3;"),
        S("MATCH (a:Zzz)-[]->(b) RETURN sum(1)", "0;"),
        S("MATCH (a:Zzz)-[]->(b) RETURN count(*)", "0;"),
        S("MATCH ()-[:Missing]->() RETURN count(*)", "0;"),
        S("CREATE (a:U {k: 0})-[:E]->(b:U {k: 1}), (a)-[:E]->(b), (b)-[:E]->(a)", ""),
        S("MATCH (a:U)-[r1:E]-(b:U)-[r2:E]-(c:U) WHERE a.k = 1 AND b.k = 0 AND c.k = 1 RETURN count(*)", "6;"),
        S("MATCH (a:U)-[r1:E]-(b:U)-[r2:E]-(c:U) WHERE a.k = 1 AND b.k = 0 AND c.k = 1 RETURN sum(1)", "6;"),
        S("CREATE (a:X)-[:T]->(a), (a)-[:T]->(a), (a)-[:T]->(b:X), (b)-[:T]->(:Y)", ""),
        S("MATCH ()-[r:T]->() RETURN count(r)", "4;"),
        S("MATCH (:X)-[:T]->()-[:T]->(:X) RETURN count(*)", "4;"),
        S("MATCH (:X)<-[:T]-()<-[:T]-(:X) RETURN count(*)", "4;"),
        S("MATCH (:X)-[:T]->()-[:T]->(:Y) RETURN count(*)", "1;"),
        S("MATCH (:X)-[:T]->()-[:T]->() RETURN count(*)", "5;"),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* Counted Scan: counting a node Scan gives the same number as a sum over its rows. */
CN_TEST(u_exec_lang_count_scan)
{
    static const struct statement list[] = {
        S("MATCH (n) RETURN sum(1)", "4;"),
        S("MATCH (n) RETURN count(*)", "4;"),
        S("MATCH (n:P) RETURN sum(1)", "3;"),
        S("MATCH (n:P) RETURN count(*)", "3;"),
        S("MATCH (n:P) RETURN count(n)", "3;"),
        S("MATCH (n:Q) RETURN sum(1)", "2;"),
        S("MATCH (n:Q) RETURN count(*)", "2;"),
        S("MATCH (n:Zzz) RETURN count(*)", "0;"),
        S("MATCH (n:P) RETURN count(*), count(n)", "3,3;"),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* Counted HashJoin: counting the pairs of a keyed join with sum(1) or count(*) gives the number of its rows, in the
 * people graph (ages 30, 25, 35 and none, names all distinct). */
CN_TEST(u_exec_lang_count_join)
{
    static const struct statement list[] = {
        S("MATCH (a:P), (b:P) WHERE a.age = b.age RETURN sum(1)", "3;"),
        S("MATCH (a:P), (b:P) WHERE a.age = b.age RETURN count(*)", "3;"),
        S("MATCH (a), (b) WHERE a.age = b.age AND id(a) < id(b) RETURN sum(1)", "0;"),
        S("MATCH (a), (b) WHERE a.age = b.age AND id(a) < id(b) RETURN count(*)", "0;"),
        S("MATCH (a), (b) WHERE a.name = b.name AND id(a) <> id(b) RETURN sum(1)", "0;"),
        S("MATCH (a), (b) WHERE a.name = b.name AND id(a) <> id(b) RETURN count(*)", "0;"),
        S("MATCH (a:P), (b:Q) WHERE a.age = b.age AND a.name < b.name RETURN sum(1)", "0;"),
        S("MATCH (a:P), (b:Q) WHERE a.age = b.age AND a.name < b.name RETURN count(*)", "0;"),
        S("MATCH (a:P), (b:Q) WHERE a.age = b.age RETURN sum(1)", "1;"),
        S("MATCH (a:P), (b:Q) WHERE a.age = b.age RETURN count(*)", "1;"),
        S("MATCH (a:Q), (b:P) WHERE a.age = b.age RETURN count(*)", "1;"),
        S("MATCH (a), (b) WHERE a.age = b.age AND a.age > 26 RETURN sum(1)", "2;"),
        S("MATCH (a), (b) WHERE a.age = b.age AND a.age > 26 RETURN count(*)", "2;"),
    };
    keyed_joins = true;
    bool ran = statements_run(list, sizeof list / sizeof list[0], GRAPH_PEOPLE);
    keyed_joins = false;
    CN_CHECK(ran);
}

/* WITH chaining, UNWIND, OPTIONAL MATCH and parameters. */
CN_TEST(u_exec_lang_with)
{
    static const struct statement list[] = {
        O("MATCH (n:P) WITH n.age AS age WHERE age > 26 RETURN age ORDER BY age", "30;35;"),
        S("MATCH (n:P) WITH DISTINCT n.age AS a WITH DISTINCT CASE WHEN a > 26 THEN a ELSE 0 END AS v "
          "RETURN v",
          "0;30;35;"),
        S("MATCH (n:P) WITH n ORDER BY n.age DESC LIMIT 2 RETURN collect(n.name), sum(n.age)", "[Cid,Ann],65;"),
        S("MATCH (n:P) WITH count(n) AS c, max(n.age) AS m RETURN c + m", "38;"),
        S("MATCH (n:P) WITH n ORDER BY n.age LIMIT 2 MATCH (n)-[:K]->(m) RETURN n.name, m.name", "Ann,Bob;Bob,Cid;"),
        S("WITH 1 AS a, 2 AS b WITH a + b AS c, a RETURN c, a", "3,1;"),
        S("MATCH (n:P) WITH DISTINCT n.age > 26 AS old RETURN old", "f;t;"),
        S("MATCH (n:P) WITH n, n.age + 1 AS next WHERE next > 30 RETURN n.name, next", "Ann,31;Cid,36;"),
        O("MATCH (n) WITH n.name AS name ORDER BY name DESC SKIP 1 LIMIT 2 RETURN name", "Cid;Bob;"),
        S("MATCH (a)-->(b) WITH a, count(b) AS c WHERE c > 1 RETURN a.name, c", "Ann,2;"),
        O("UNWIND [1, 2, 3] AS x RETURN x * 2", "2;4;6;"),
        O("UNWIND [[1, 2], [3]] AS l UNWIND l AS x RETURN x", "1;2;3;"),
        S("UNWIND [] AS x RETURN x", ""),
        S("UNWIND null AS x RETURN x", ""),
        S("UNWIND range(1, 3) AS x RETURN sum(x)", "6;"),
        S("MATCH (n:Q) UNWIND [1, 2] AS x RETURN n.name, x", "Cid,1;Cid,2;Dan,1;Dan,2;"),
        S("WITH [1, 2, 3] AS l UNWIND l AS x WITH x WHERE x > 1 RETURN collect(x)", "[2,3];"),
        S("UNWIND [3, 1, 2] AS x WITH x ORDER BY x RETURN collect(x)", "[1,2,3];"),
        S("MATCH (n) OPTIONAL MATCH (n)-[:K]->(m) RETURN n.name, m.name", "Ann,Bob;Bob,Cid;Cid,-;Dan,-;"),
        S("OPTIONAL MATCH (n:Zzz) RETURN n", "-;"),
        S("MATCH (n:P) OPTIONAL MATCH (n)-[r:L]->(m) RETURN n.name, r IS NULL, count(m)", "Ann,f,1;Bob,t,0;Cid,t,0;"),
        S("MATCH (n:P) OPTIONAL MATCH (n)-[:K]->(m) WHERE m.age > 30 RETURN n.name, m.name", "Ann,-;Bob,Cid;Cid,-;"),
        S("MATCH (n:P) OPTIONAL MATCH (n)-[:K]->(m:Q) WHERE m.age > 30 RETURN n.name, m.name", "Ann,-;Bob,Cid;Cid,-;"),
        S("MATCH (n:P)-[:K]->(m:Q) RETURN n.name, m.name", "Bob,Cid;"),
        S("MATCH (n)-[:K]->(m:P) RETURN n.name, m.name", "Ann,Bob;Bob,Cid;"),
        S("MATCH (n:P), (m:Q) OPTIONAL MATCH (n)-[r:K]->(m) RETURN n.name, m.name, r IS NULL",
          "Ann,Cid,t;Ann,Dan,t;Bob,Cid,f;Bob,Dan,t;Cid,Cid,t;Cid,Dan,t;"),
        S("MATCH (n:Q) OPTIONAL MATCH (n)<-[:K]-(m)<-[:K]-(o) RETURN n.name, m.name, o.name", "Cid,Bob,Ann;Dan,-,-;"),
        S("MATCH (n:P) WHERE n.age > $min RETURN n.name", "Ann;Cid;"),
        S("MATCH (n:P) WHERE n.age > $min AND n.name <> $who RETURN n.name", "Cid;"),
        S("RETURN $a + 1, $b, $a", "27,Ann,26;"),
        E("RETURN $a, $b, $c", CN_ERR_ARGUMENT),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* List literals, map literals, indexing, slices, comprehensions, quantifiers, reduce. */
CN_TEST(u_exec_lang_lists)
{
    static const struct statement list[] = {
        S("RETURN [1, 2, 3], {a: 1, b: 'x'}, [], {}", "[1,2,3],{a:1,b:x},[],{};"),
        S("RETURN [1, 2, 3][0], [1, 2, 3][-1], [1, 2, 3][1..], [1, 2, 3][..2], {a: 1}.a, {a: 1}['a']",
          "1,3,[2,3],[1,2],1,1;"),
        S("RETURN [x IN [1, 2, 3] WHERE x > 1 | x * 10], [x IN [1, 2, 3] | x + 1], [x IN [1, 2, 3] WHERE x <> 2]",
          "[20,30],[2,3,4],[1,3];"),
        S("RETURN all(x IN [1, 2] WHERE x > 0), any(x IN [1, 2] WHERE x > 1), none(x IN [1, 2] WHERE x > 5), "
          "single(x IN [1, 2] WHERE x = 1)",
          "t,t,t,t;"),
        S("RETURN all(x IN [1, 2] WHERE x > 1), any(x IN [] WHERE true), none(x IN [1] WHERE x = 1), "
          "single(x IN [1, 1] WHERE x = 1)",
          "f,f,f,f;"),
        S("RETURN reduce(s = 0, x IN [1, 2, 3] | s + x), reduce(s = '', x IN ['a', 'b'] | s + x)", "6,ab;"),
        S("RETURN size([1, 2, 3]), head([1, 2]), last([1, 2]), tail([1, 2, 3]), range(0, 2), 2 IN [1, 2], [1] + [2]",
          "3,1,2,[2,3],[0,1,2],t,[1,2];"),
        S("RETURN keys({a: 1, b: 2}), [[1, 2], [3]][0][1], {a: {b: [5]}}.a.b[0], 3 IN [1, null], null IN []",
          "[a,b],2,5,-,f;"),
        S("MATCH (n:P) RETURN n.name, [(n)-[:K]->(m) | m.name]", "Ann,[Bob];Bob,[Cid];Cid,[];"),
        S("MATCH (n {name: 'Bob'}) RETURN n {.name, .age}, n {.name, x: 1}", "{age:25,name:Bob},{name:Bob,x:1};"),
        S("MATCH (n:P) WITH collect(n) AS ns RETURN [x IN ns WHERE x.age > 26 | x.name], size(ns)", "[Ann,Cid],3;"),
        S("MATCH (n:P) WITH collect(n.age) AS ages RETURN reduce(s = 0, a IN ages | s + a), any(a IN ages WHERE a > "
          "34)",
          "90,t;"),
        S("WITH {k: [1, 2]} AS m UNWIND m.k AS x RETURN x, m", "1,{k:[1,2]};2,{k:[1,2]};"),
        // Comprehensions without a filter or a mapping, and a slice without a bound, over the columns of a scan.
        S("MATCH (n:P) RETURN [l IN labels(n) | l], [x IN [1, 2] WHERE n.age > 26], "
          "reduce(s = 0, x IN [1, 2] | s + n.age), [0, n.age][1..]",
          "[P,Q],[1,2],70,[35];[P],[1,2],60,[30];[P],[],50,[25];"),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* EXISTS, COUNT and COLLECT subqueries; pattern predicates; CALL subqueries, with and without imports. */
CN_TEST(u_exec_lang_subquery)
{
    static const struct statement list[] = {
        S("MATCH (n:P) WHERE EXISTS { (n)-[:K]->() } RETURN n.name", "Ann;Bob;"),
        S("MATCH (m) WHERE EXISTS { MATCH (n) WHERE n.age = m.age } RETURN m.name", "Ann;Bob;Cid;"),
        S("MATCH (m) WHERE NOT EXISTS { MATCH (n) WHERE n.age = m.age } RETURN m.name", "Dan;"),
        S("MATCH (n:P) WHERE NOT EXISTS { MATCH (n)-[:K]->(m) WHERE m.age > 30 } RETURN n.name", "Ann;Cid;"),
        S("MATCH (n:P) WHERE (n)-[:L]->() RETURN n.name", "Ann;"),
        S("MATCH (n:P) RETURN n.name, COUNT { (n)-->() }", "Ann,2;Bob,1;Cid,0;"),
        S("MATCH (n:P) RETURN n.name, exists((n)-[:L]->())", "Ann,t;Bob,f;Cid,f;"),
        S("MATCH (n:P) WHERE COUNT { (n)-->() } > 1 RETURN n.name", "Ann;"),
        S("MATCH (n:P) RETURN n.name, COLLECT { MATCH (n)-->(m) RETURN m.name ORDER BY m.name }",
          "Ann,[Bob,Cid];Bob,[Cid];Cid,[];"),
        S("MATCH (n:P) CALL { WITH n MATCH (n)-[:K]->(m) RETURN m.name AS mn } RETURN n.name, mn", "Ann,Bob;Bob,Cid;"),
        S("MATCH (n:P) CALL { WITH n MATCH (n)-->(m) RETURN count(m) AS c } RETURN n.name, c", "Ann,2;Bob,1;Cid,0;"),
        S("CALL { RETURN 1 AS x } RETURN x", "1;"),
        S("CALL { MATCH (n:P) RETURN max(n.age) AS m } MATCH (n {age: m}) RETURN n.name", "Cid;"),
        S("MATCH (n:Q) CALL { MATCH (m:P) RETURN count(m) AS c } RETURN n.name, c", "Cid,3;Dan,3;"),
        S("MATCH (n:P) CALL { WITH n MATCH (n)-->(m) RETURN m ORDER BY m.age DESC LIMIT 1 } RETURN n.name, m.name",
          "Ann,Cid;Bob,Cid;"),
        S("UNWIND [1, 2] AS x CALL { WITH x RETURN x * 10 AS y } RETURN x, y", "1,10;2,20;"),
        S("MATCH (n:P) WHERE (n)-[:K]->() AND (n)-[:L]->() RETURN n.name", "Ann;"),
        S("MATCH (n:P) RETURN n.name, COUNT { (n)-->() }, COUNT { (n)<--() }, EXISTS { (n)-[:L]->() }",
          "Ann,2,0,t;Bob,1,1,f;Cid,0,2,f;"),
        S("RETURN date('1984-10-11').quarter, localtime('10:35').minute, duration('P1Y2M').months", "4,35,14;"),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* SET and REMOVE of properties, labels and whole maps, on nodes and relationships. */
CN_TEST(u_exec_lang_set)
{
    static const struct statement list[] = {
        S("MATCH (n {name: 'Ann'}) SET n.age = 31 RETURN n.age", "31;"),
        S("MATCH (n {name: 'Ann'}) SET (n).b = false OR n.age = 31 RETURN n.b", "t;"),
        S("MATCH (n {name: 'Ann'}) SET n.age = n.age + 1, n.x = 'y' RETURN n.age, n.x", "32,y;"),
        S("MATCH (n {name: 'Ann'}) SET n:Z:Y RETURN n:Z, n:Y, size(labels(n))", "t,t,3;"),
        S("MATCH (n:Z) RETURN n.name", "Ann;"),
        S("MATCH (n {name: 'Ann'}) REMOVE n:Z, n.x RETURN n:Z, n.x, n:Y", "f,-,t;"),
        S("MATCH (n:Z) RETURN n.name", ""),
        S("MATCH (n {name: 'Ann'}) SET n += {x: 1, age: 40} RETURN n.x, n.age, n.name", "1,40,Ann;"),
        S("MATCH (n {name: 'Ann'}) SET n = {name: 'Ann', z: 2} RETURN n.age, n.z, n.x", "-,2,-;"),
        S("MATCH (n {name: 'Ann'}) SET n.z = null RETURN n.z, properties(n)", "-,{name:Ann};"),
        S("MATCH ()-[r:K]->() SET r.w = r.w * 10 RETURN r.w", "10;20;"),
        S("MATCH (n:P) SET n.seen = true RETURN count(*)", "3;"),
        S("MATCH (n) WHERE n.seen RETURN count(n)", "3;"),
        S("MATCH (n:P) SET n.rank = n.age / 10", ""),
        S("MATCH (n:P) RETURN n.name, n.rank", "Ann,-;Bob,2;Cid,3;"),
        S("MATCH (a {name: 'Bob'}), (b {name: 'Cid'}) SET a.age = b.age, b.age = a.age RETURN a.age, b.age", "35,35;"),
        S("MATCH (n {name: 'Dan'}) SET n:P REMOVE n:Q RETURN labels(n)", "[P];"),
        S("MATCH (n:P) REMOVE n.seen RETURN count(n.seen)", "0;"),
        S("OPTIONAL MATCH (n:Zzz) SET n.k = 1 RETURN n", "-;"),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* DELETE and DETACH DELETE. Deleting a node while its relationships remain fails the statement. */
CN_TEST(u_exec_lang_delete)
{
    static const struct statement list[] = {
        S("MATCH (n {name: 'Dan'}) DELETE n", ""),
        S("MATCH (n) RETURN count(n)", "3;"),
        S("MATCH ()-[r:L]->() DELETE r", ""),
        S("MATCH ()-[r]->() RETURN count(r)", "2;"),
        S("MATCH (a {name: 'Ann'})-[r]->(b) DELETE r, a RETURN b.name", "Bob;"),
        S("MATCH (n) RETURN n.name", "Bob;Cid;"),
        S("MATCH (n {name: 'Cid'}) DETACH DELETE n", ""),
        S("MATCH (n) OPTIONAL MATCH (n)-[r]-() RETURN n.name, r", "Bob,-;"),
        S("OPTIONAL MATCH (n:Zzz) DELETE n", ""),
        S("CREATE (a:D)-[:T]->(b:D)", ""),
        S("MATCH (n:D) DETACH DELETE n", ""),
        S("MATCH (n) RETURN count(n)", "1;"),
        S("CREATE (a:D)-[:T]->(b:D)", ""),
        S("MATCH p = (:D)-->(:D) DELETE p RETURN count(*)", "1;"),
        S("MATCH (n:D) RETURN count(n)", "0;"),
        S("CREATE (a:D)-[:T]->(b:D)", ""),
        S("MATCH p = (:D)-->(:D) WITH [p] AS ps UNWIND ps AS q DELETE q", ""),
        S("MATCH (n:D) RETURN count(n)", "0;"),
        E("MATCH (n {name: 'Bob'}) SET n.k = [{a: 1}]", CN_ERR_TYPE),
        E("MATCH (n {name: 'Bob'}) SET n.k = {a: 1}", CN_ERR_TYPE),
        E("MATCH (n {name: 'Bob'}) SET n.k = [[1], [2, 3]] RETURN n.k[1][0]", CN_ERR_TYPE),
        S("CREATE (a:D)-[:T]->(b:D)", ""),
        E("MATCH (a:D)-->() DELETE a", CN_ERR_CONSTRAINT),
    };
    RUN(list, GRAPH_PEOPLE);
}

/* MERGE of nodes and relationships (with ON CREATE and ON MATCH), per input row. */
CN_TEST(u_exec_lang_merge)
{
    static const struct statement list[] = {
        S("UNWIND [1,1] AS i MERGE (n:A {id:i}) ON CREATE SET n.c=1 ON MATCH SET n.c=n.c+1 RETURN n.c", "2;2;"),
        S("MERGE (n:M {k: 1}) RETURN n.k", "1;"),
        S("MERGE (n:M {k: 1}) RETURN n.k", "1;"),
        S("MATCH (n:M) RETURN count(n)", "1;"),
        S("MERGE (n:M {k: 2}) ON CREATE SET n.c = 'new' ON MATCH SET n.c = 'old' RETURN n.c", "new;"),
        S("MERGE (n:M {k: 2}) ON CREATE SET n.c = 'new' ON MATCH SET n.c = 'old' RETURN n.c", "old;"),
        S("MATCH (a:M {k: 1}), (b:M {k: 2}) MERGE (a)-[r:R]->(b) RETURN type(r)", "R;"),
        S("MATCH (a:M {k: 1}), (b:M {k: 2}) MERGE (a)-[r:R]->(b) RETURN type(r)", "R;"),
        S("MATCH (:M)-[r:R]->(:M) RETURN count(r)", "1;"),
        S("UNWIND [1, 2, 3, 3] AS x MERGE (n:M {k: x}) ON CREATE SET n.made = x RETURN n.k, n.made",
          "1,-;2,-;3,3;3,3;"),
        S("MATCH (a:M {k: 1}) MERGE (a)-[:S]->(b:N {v: 9}) ON CREATE SET b.c = a.k ON MATCH SET b.m = 1 "
          "RETURN b.c, b.m",
          "1,-;"),
        S("MATCH (a:M {k: 1}) MERGE (a)-[:S]->(b:N {v: 9}) ON CREATE SET b.c = a.k ON MATCH SET b.m = 1 "
          "RETURN b.c, b.m",
          "1,1;"),
        S("MATCH (n:M) RETURN count(n)", "3;"),
        S("MERGE (n:M {k: 3}) ON MATCH SET n.hits = coalesce(n.hits, 0) + 1, n:Hit RETURN n.hits, n:Hit", "1,t;"),
        S("MERGE (a:M {k: 7})-[:R]->(b:M {k: 8}) RETURN a.k, b.k", "7,8;"),
        S("MATCH (n:M) RETURN count(n)", "5;"),
        S("MERGE (n:M) RETURN count(n)", "5;"),
        /* ON actions that run after the Merge, with a subquery or a computed subject, on the rows that their action
         * names. RETURN reads what the whole clause left. */
        S("UNWIND [20, 20] AS x MERGE (n:M {k: x}) ON CREATE SET n.c = COUNT { (n)-->() } + x "
          "ON MATCH SET n.d = COUNT { (:M) } + x RETURN x, n.c, n.d",
          "20,20,26;20,20,26;"),
        S("MATCH (a:M {k: 20}) MERGE (a)-[r:R]->(b:N {v: 1}) ON CREATE SET b.c = COUNT { (a)-->() }, (r).w = a.k "
          "RETURN b.c, r.w",
          "1,20;"),
        S("UNWIND [21, 21] AS x MERGE (n:M {k: x}) ON CREATE SET (n).c = x ON MATCH SET (n).c = n.c + 1 "
          "RETURN x, n.c",
          "21,22;21,22;"),
        S("MERGE (n:M {k: 22}) ON CREATE SET n.c = COUNT { (n)-->() } + 1 RETURN n.c", "1;"),
        S("MERGE (n:M {k: 22}) ON MATCH SET n.c = n.c + COUNT { (n)-->() } + 10 RETURN n.c", "11;"),
        S("CREATE (:S {k: 1})", ""),
        S("MATCH (a:S) MERGE (a)-[r:R {w: 1}]->(a) RETURN r.w", "1;"),
        S("MATCH (a:S) MERGE (a)-[r:R {w: 1}]->(a) RETURN r.w", "1;"),
        S("MATCH (a:S)-[r:R]->(b) RETURN count(r), a = b", "1,t;"),
    };
    RUN(list, GRAPH_EMPTY);
}

/* PathSearch: its end node, its path and its group lists, below and above other parts of the pattern. */
CN_TEST(u_exec_lang_paths)
{
    static const struct statement list[] = {
        S("MATCH p=shortestPath((a)-[*..4294967297]->(b)) WHERE id(a)=1 AND id(b)=3 RETURN length(p)", "2;"),
        S("MATCH (a)-[*4294967297]->(b) WHERE id(a)=1 RETURN b", ""),
        S("MATCH (a)-[*2]->(b) WHERE id(a) = 1 RETURN b", "n3;n5;n6;"),
        S("MATCH (a)-[:R|R*2]->(b) WHERE id(a) = 1 RETURN b", "n3;n5;n6;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE id(a) = 1 RETURN length(p), b", "1,n2;1,n4;2,n3;2,n5;2,n6;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE id(a) = 1 WITH p RETURN length(p)", "1;1;2;2;2;"),
        S("MATCH p = (a)-[*0..1]->(b) WHERE id(a) = 6 WITH p AS q RETURN length(q)", "0;"),
        S("MATCH p = allShortestPaths((a)-[*]->(b)) WHERE id(a) = 6 "
          "MATCH q = allShortestPaths((b)-[*]->(c)) RETURN count(*)",
          "0;"),
        S("MATCH p = allShortestPaths((a)-[*]->(b)) WHERE id(a) = 6 RETURN count(*)", "0;"),
        S("MATCH p = shortestPath((a)-[*]->(b)) WHERE id(a) = 1 RETURN b, length(p)", "n2,1;n3,2;n4,1;n5,2;n6,2;"),
        S("MATCH (x)-[q]->(a)-[*]->(b)-[r]->(c) WHERE id(x) = 1 RETURN a, b, c", "n2,n3,n6;n2,n4,n6;n2,n5,n4;"),
        S("MATCH SHORTEST 2 GROUPS (a)-->{1,3}(b) WHERE id(a) = 1 RETURN b", "n2;n3;n4;n4;n5;n6;n6;"),
        S("MATCH (a)-[rs*1..2]->(b) WHERE id(a) = 2 RETURN b, size(rs)", "n3,1;n4,2;n5,1;n6,2;"),
        S("MATCH (a)-[*0..1]->(b) WHERE id(a) = 1 RETURN b", "n1;n2;n4;"),
        S("MATCH (x)-[q]->(a) WHERE id(x) = 1 AND id(a) = 2 MATCH (b)-[*1]-(a)<-[q]-(x) RETURN b", "n3;n5;"),
        S("MATCH (a)-[:R*2..3]->(b) WHERE id(a) = 1 RETURN count(*)", "5;"),
        S("MATCH p = (a)-[*]->(b) WHERE id(a) = 1 AND id(b) = 6 RETURN length(p)", "2;3;4;"),
        S("MATCH (a)((x)-[:R]->(y)){2}(b) WHERE id(a) = 1 RETURN b", "n3;n5;n6;"),
        S("MATCH (a)-[:R]->+(b) WHERE id(a) = 2 RETURN b", "n3;n4;n5;n6;n6;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE id(a) = 1 RETURN [n IN nodes(p) | id(n)], size(relationships(p))",
          "[1,2,3],2;[1,2,5],2;[1,2],1;[1,4,6],2;[1,4],1;"),
        S("MATCH p = allShortestPaths((a)-[*]->(b)) WHERE id(a) = 1 AND id(b) = 6 RETURN length(p)", "2;"),
        S("MATCH (a)-[r*2]->(b) WHERE id(a) = 1 RETURN [x IN r | id(x)]", "[500,501];[500,505];[503,504];"),
        S("MATCH (a)-[*]->(b) WHERE id(b) = 4 RETURN DISTINCT a", "n1;n2;n5;"),
        S("MATCH (a)((x)-->(y) WHERE EXISTS { (y)-->() }){1,2}(b) WHERE id(a) = 1 RETURN b", "n2;n3;n4;n5;"),
        S("MATCH (a)-->{1,2}(b WHERE COUNT { (b)-->() } = 0) WHERE id(a) = 1 RETURN b", "n6;"),
        /* A subquery in a test of a search with a selector is applied before the selector picks the paths. */
        S("MATCH (a) WHERE id(a) = 1 RETURN [p = (a)-->+(b WHERE EXISTS { (b)-->(x) WHERE id(x) = 5 }) | id(b)]",
          "[2];"),
        S("MATCH (a) WHERE id(a) = 1 RETURN [p = (a)((x)-->(y) WHERE EXISTS { (y)-->(z) WHERE id(z) = 5 })+(b) "
          "| id(b)]",
          "[2];"),
        S("MATCH (a) WHERE id(a) = 1 RETURN [m IN [a] | COUNT { MATCH p = ANY SHORTEST "
          "(m)-->+(b WHERE EXISTS { (b)-->(x) WHERE id(x) = 6 }) RETURN p }]",
          "[2];"),
        S("MATCH p = ANY SHORTEST (a)-->+(m)-->(b) WHERE id(a) = 1 AND id(b) = 6 AND "
          "EXISTS { (m)<--(x) WHERE id(x) = 2 } RETURN [n IN nodes(p) | id(n)]",
          "[1,2,3,6];"),
        S("MATCH p = ANY SHORTEST (a)((x)-->(y) WHERE COUNT { (y)<--() } = 1 OR id(y) = 6)+(b) WHERE id(a) = 1 AND "
          "id(b) = 6 RETURN [n IN nodes(p) | id(n)]",
          "[1,2,3,6];"),
        S("MATCH p = ANY SHORTEST (a)-->+(b) WHERE id(a) = 1 AND EXISTS { (b)-->(c) WHERE id(c) = 6 } "
          "RETURN [n IN nodes(p) | id(n)]",
          "[1,2,3];[1,4];"),
        S("MATCH p = SHORTEST 1 GROUPS (a)-->+(m WHERE EXISTS { (m)-->(c) WHERE id(c) = 5 })-->+(b) "
          "WHERE id(a) = 1 AND id(b) = 6 RETURN [n IN nodes(p) | id(n)]",
          "[1,2,3,6];"),
        /* A group test whose subquery reads a later search runs after both. */
        S("MATCH (a)-->((x)-->(y) WHERE EXISTS { (y)-->(f) })+-->(b), (e)-->+(f WHERE id(f) = id(b)) WHERE id(a) = 1 "
          "RETURN id(b), id(e)",
          "4,1;6,1;6,2;6,4;6,5;"),
        /* Nested groups: a test reads the group around it at its current repetition, or the group nested in it as the
         * list of that repetition. When a group of groups may repeat zero times, the test then holds vacuously. */
        S("MATCH p = (a)((x)-->((y)-->(z) WHERE id(z) > id(x) + 2)+)+(b) WHERE id(a) = 1 AND id(b) = 6 "
          "RETURN [n IN nodes(p) | id(n)]",
          "[1,2,5,4,6];[1,4,6];"),
        S("MATCH p = (a)((x)-->((y)-->(z))+ WHERE size(z) > 1)+(b) WHERE id(a) = 1 AND id(b) = 6 "
          "RETURN [n IN nodes(p) | id(n)]",
          "[1,2,3,6];[1,2,5,4,6];"),
        S("MATCH p = (a)((()-->())+ WHERE id(b) = 6){0,2}(b) WHERE id(a) = 1 RETURN [n IN nodes(p) | id(n)]",
          "[1,2,3,6];[1,2,5,4,6];[1,4,6];[1];"),
        /* Group lists stay correct when hidden columns of the search lie between them. */
        S("MATCH p = ANY SHORTEST (a)((u)-[r]->(v))+(b) WHERE id(a) = 1 AND id(b) = 6 AND all(x IN nodes(p) WHERE "
          "id(x) > 0) RETURN [x IN u | id(x)], [x IN v | id(x)]",
          "[1,4],[4,6];"),
    };
    RUN(list, GRAPH_CHAIN);
}

/* Nested groups on a line of seven: a group reads a sibling group of the same repetition of the group around both. */
CN_TEST(u_exec_lang_nested_groups)
{
    static const struct statement list[] = {
        S("CREATE (:L {k: 1})-[:R]->(:L {k: 2})-[:R]->(:L {k: 3})-[:R]->(:L {k: 4})-[:R]->(:L {k: 5})-[:R]->"
          "(:L {k: 6})-[:R]->(:L {k: 7})",
          ""),
        S("MATCH (a)(((x)-->(y))+ -->((u)-->(v) WHERE size(y) = 1)+ WHERE size(v) = 1)+(b) WHERE a.k = 1 AND b.k = 7 "
          "RETURN [n IN y | n.k]",
          "[2,5];"),
        S("MATCH ANY SHORTEST (a)((x)-->((y)-->(z) WHERE EXISTS { (z)<--(w) WHERE w.k = x.k + 1 })+)+(b) WHERE a.k = 1 "
          "AND b.k = 7 RETURN [n IN x | n.k]",
          "[1,3,5];"),
    };
    RUN(list, GRAPH_EMPTY);
}

/* all and none test each element on its move. A null test drops the path, as false does. */
CN_TEST(u_exec_lang_path_quantifiers)
{
    static const struct statement list[] = {
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = 1 AND all(x IN nodes(p) WHERE id(x) <> 3) RETURN length(p), b",
          "1,n2;1,n4;2,n5;2,n6;3,n4;"),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = 1 AND none(x IN nodes(p) WHERE id(x) = 3) RETURN length(p), b",
          "1,n2;1,n4;2,n5;2,n6;3,n4;"),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = 1 AND all(x IN nodes(p) WHERE id(x) <> 6) RETURN length(p), b",
          "1,n2;1,n4;2,n3;2,n5;3,n4;"),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = 1 AND all(r IN relationships(p) WHERE id(r) <> 502) "
          "RETURN length(p), b",
          "1,n2;1,n4;2,n3;2,n5;2,n6;3,n4;"),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = 1 AND all(x IN nodes(p) WHERE id(x) <> 1) RETURN count(*)", "0;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE all(x IN nodes(p) WHERE id(x) <> 3) RETURN count(*)", "9;"),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = 1 AND any(x IN nodes(p) WHERE id(x) = 3) RETURN length(p), b",
          "2,n3;3,n6;"),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = 1 AND all(x IN nodes(p) WHERE id(x) <> 3 OR id(x) = id(a)) "
          "RETURN length(p), b",
          "1,n2;1,n4;2,n5;2,n6;3,n4;"),
        S("MATCH p = (a)((x)-->(y)){1,2}(b) WHERE id(a) = 1 AND all(n IN nodes(p) WHERE id(n) <> 6) RETURN b",
          "n2;n3;n4;n5;"),
        S("MATCH p = (a)((x)-->(y)){1,2}(z)-->(b) WHERE id(a) = 1 AND all(n IN nodes(p) WHERE id(n) <> 6) RETURN b",
          "n3;n4;n5;"),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = $min - 25 RETURN length(p), b",
          "1,n2;1,n4;2,n3;2,n5;2,n6;3,n4;3,n6;"),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = $min - 24 RETURN length(p), b", "1,n3;1,n5;2,n4;2,n6;3,n6;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE id(a) = 1 AND id(b) = 4 RETURN length(p)", "1;"),
        S("MATCH (x) WITH x MATCH p = (a)-[*1..2]->(x) WHERE id(x) = 6 RETURN a", "n1;n2;n3;n4;n5;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE id(a) = 1 AND all(x IN nodes(p) WHERE id(x) <> 3) RETURN count(*)", "4;"),
        S("MATCH (n) WHERE id(n) <> 3 SET n.flag = true", ""),
        S("MATCH p = (a)-[*1..3]->(b) WHERE id(a) = 1 AND all(x IN nodes(p) WHERE x.flag) RETURN length(p), b",
          "1,n2;1,n4;2,n5;2,n6;3,n4;"),
    };
    RUN(list, GRAPH_CHAIN);
    static const struct statement people_list[] = {
        S("MATCH p = (x)-[*1..2]->(y) WHERE all(n IN nodes(p) WHERE n.age > 26) RETURN count(*)", "1;"),
        S("MATCH p = (x)-[*1..2]->(y) WHERE all(r IN relationships(p) WHERE r.w = 1) RETURN count(*)", "1;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE a.name = 'Ann' RETURN b.name", "Bob;Cid;Cid;"),
        S("MATCH (a)-[*1..2]->(b) WHERE a.name = 'Ann' RETURN b.name", "Bob;Cid;Cid;"),
        S("MATCH (a)-[:K]->(b) WHERE a.name = 'Ann' RETURN b.name", "Bob;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE a.age > $min - 27 AND a.name = $who RETURN b.name", "Bob;Cid;Cid;"),
        S("MATCH p = (a {name: 'Ann'})-[*1..2]->(b) RETURN b.name", "Bob;Cid;Cid;"),
        S("MATCH p = (a {age: $min + 4})-[*1..2]->(b) WHERE all(x IN nodes(p) WHERE x.age > 20) RETURN b.name",
          "Bob;Cid;Cid;"),
        S("MATCH (c {name: 'Cid'}) MATCH p = (a)-[*1..2]->(c {name: 'Cid'}) WHERE all(x IN nodes(p) WHERE x.age > 20) "
          "RETURN a.name",
          "Ann;Ann;Bob;"),
        S("MATCH p = (a WHERE a.age > 26)-[*1..2]->(b) WHERE all(x IN nodes(p) WHERE x.age > 20) RETURN b.name",
          "Bob;Cid;Cid;"),
        S("MATCH (c) WHERE c.name = 'Cid' MATCH p = (a)-[*1..2]->(c WHERE c.age > 30) WHERE all(x IN nodes(p) WHERE "
          "x.age > 20) RETURN a.name",
          "Ann;Ann;Bob;"),
    };
    RUN(people_list, GRAPH_PEOPLE);
}

/* id(n) = value on the chain graph: every plan reads its nodes with a Seek by id and none with a Scan. The cases are a
 * constant on either side, a float that equals the id, each node of a cross product, the start or the end of an
 * expansion, and the start of a path. A value that is not an id gives no row. */
CN_TEST(u_exec_lang_id_seek)
{
    static const struct statement list[] = {
        S("MATCH (n) WITH n AS m WHERE id(m) = 3 RETURN m", "n3;"),
        S("MATCH (n) WHERE id(n) = 3 RETURN n", "n3;"),
        S("MATCH (n) WHERE 3.0 = id(n) RETURN n", "n3;"),
        S("MATCH (n) WHERE id(n) = 3.5 RETURN n", ""),
        S("MATCH (n) WHERE id(n) = 'x' RETURN n", ""),
        S("MATCH (n) WHERE id(n) = 99 RETURN n", ""),
        S("MATCH (n) WHERE id(n) = -1 RETURN n", ""),
        S("MATCH (n) WHERE id(n) = 3 AND id(n) = 4 RETURN n", ""),
        S("MATCH (a), (b), (c) WHERE id(a) = 1 AND id(b) = 6 AND id(c) = 2 RETURN a, b, c", "n1,n6,n2;"),
        S("MATCH (a) WHERE id(a) = 1 MATCH (b) WHERE id(b) = 6 RETURN a, b", "n1,n6;"),
        S("MATCH (a)-[r]->(b) WHERE id(a) = 2 RETURN b", "n3;n5;"),
        S("MATCH (a)-[r]->(b) WHERE id(b) = 6 RETURN a", "n3;n4;"),
        S("MATCH (a)-[r]->(b) WHERE id(a) = 1 AND id(b) = 4 RETURN r", "r503;"),
        S("MATCH (a)-[*1..2]->(b) WHERE id(a) = 2 RETURN b", "n3;n4;n5;n6;"),
    };
    no_scans = true;
    bool ran = statements_run(list, sizeof list / sizeof list[0], GRAPH_CHAIN);
    no_scans = false;
    CN_CHECK(ran);
}

/* A cycle of four relationships: a variable-length pattern takes at least one relationship and each one only once, so
 * the way round ends at its start after four. Only a lower bound of zero gives the empty path. */
CN_TEST(u_exec_lang_cycle)
{
    static const struct statement list[] = {
        S("CREATE (a:C {k: 1})-[:E]->(b:C {k: 2})-[:E]->(c:C {k: 3})-[:E]->(d:C {k: 4})-[:E]->(a)", ""),
        S("MATCH p = shortestPath((a)-[*]-(b)) WHERE a.k = 1 RETURN b.k, length(p)", "1,4;2,1;3,2;4,1;"),
        S("MATCH p = shortestPath((a)-[*]->(b)) WHERE a.k = 1 RETURN b.k, length(p)", "1,4;2,1;3,2;4,3;"),
        S("MATCH p = (a)-[*]-(b) WHERE a.k = 1 RETURN b.k, length(p)", "1,4;1,4;2,1;2,3;3,2;3,2;4,1;4,3;"),
        S("MATCH p = allShortestPaths((a)-[*]-(b)) WHERE a.k = 1 RETURN b.k, length(p)", "1,4;1,4;2,1;3,2;3,2;4,1;"),
        S("MATCH p = shortestPath((a)-[*0..]-(b)) WHERE a.k = 1 RETURN b.k, length(p)", "1,0;2,1;3,2;4,1;"),
        S("MATCH (a {k: 1}), (b {k: 3}) MATCH p = shortestPath((a)-[*]-(b)) RETURN length(p)", "2;"),
        S("MATCH (a {k: 1}), (b {k: 1}) MATCH p = shortestPath((a)-[*]-(b)) RETURN length(p)", "4;"),
        S("MATCH (a {k: 1})-[*2]-(b) RETURN b.k", "3;3;"),
    };
    RUN(list, GRAPH_EMPTY);
}

/* An equality between properties of two pattern nodes pairs them with a keyed Join, and the rest of the WHERE is its
 * predicate. 30 meets 30.0, and a node without the property meets nothing, not even another node without it. */
CN_TEST(u_exec_lang_equi_join)
{
    static const struct statement list[] = {
        S("CREATE (:A {k: 1, age: 30}), (:A {k: 2, age: 30.0}), (:A {k: 3, age: 25}), (:A {k: 4, age: 25}), "
          "(:A {k: 5}), (:A {k: 6}), (:A {k: 7, age: 40})",
          ""),
        S("MATCH (a:A), (b:A) WHERE a.age = b.age AND id(a) < id(b) RETURN a.k, b.k", "1,2;3,4;"),
        S("MATCH (a:A), (b:A) WHERE a.age = b.age AND id(a) < id(b) RETURN count(*)", "2;"),
        S("MATCH (a:A), (b:A) WHERE a.age = b.age RETURN count(*)", "9;"),
        S("MATCH (a:A), (b:A) WHERE b.age = a.age + 5 RETURN a.k, b.k", "3,1;3,2;4,1;4,2;"),
        S("MATCH (a:A), (b:A) WHERE a.age = b.age AND a.k <> b.k RETURN count(*)", "4;"),
        S("CREATE (:N {s: 'NaN'}), (:N {s: 'NaN'}), (:N {s: '1'})", ""),
        S("MATCH (a:N), (b:N) WHERE toFloat(a.s) = toFloat(b.s) RETURN count(*)", "1;"),
        S("MATCH (a:A), (b:A) WHERE [a.age] = [b.age] RETURN count(*)", "9;"),
        S("MATCH (a:A), (b:A) WHERE {v: a.k % 2, n: null} = {v: b.k % 2, n: null} RETURN count(*)", "0;"),
    };
    keyed_joins = true;
    bool ran = statements_run(list, sizeof list / sizeof list[0], GRAPH_EMPTY);
    keyed_joins = false;
    CN_CHECK(ran);
}

/* Two directed triangles of K (1 2 3 and 3 4 5), each found from its three starts, plus K edges and an L edge that
 * close none. A typed triangle by name, which is the shape of MultiwayExpand, counts 6. */
CN_TEST(u_exec_lang_triangles_named)
{
    static const struct statement list[] = {
        S("CREATE (a:N {k: 1}), (b:N {k: 2}), (c:N {k: 3}), (d:N {k: 4}), (e:N {k: 5}), (a)-[:K]->(b), (b)-[:K]->(c), "
          "(c)-[:K]->(a), (c)-[:K]->(d), (d)-[:K]->(e), (e)-[:K]->(c), (a)-[:K]->(d), (b)-[:K]->(d), (e)-[:L]->(a)",
          ""),
        S("MATCH (a:N)-[:K]->(b:N)-[:K]->(c:N), (c)-[:K]->(a) RETURN count(*)", "6;"),
        S("MATCH (a:N)-[:L]->(b:N)-[:K]->(c:N), (c)-[:K]->(a) RETURN count(*)", "1;"),
        S("MATCH (a:N)-[:K]->(b:N)-[:K]->(c:N), (c)-[:Z]->(a) RETURN count(*)", "0;"),
    };
    RUN(list, GRAPH_EMPTY);
}

/* Statements longer than a literal: a map of 1,000 keys with one given twice, a sum of 5,000 terms, an OR of 3,000
 * tests, and a list of 20,000 items. */
CN_TEST(u_exec_lang_long_expressions)
{
    enum : uint32_t { KEYS = 1000, TERMS = 5000, TESTS = 3000, ITEMS = 20000, CAP = 1u << 18 };
    static char map[CAP], sum[CAP], tests[CAP], items[CAP];
    int at = snprintf(map, CAP, "WITH {");
    for (uint32_t i = 0; i < KEYS; i++) at += snprintf(map + at, CAP - (size_t)at, "k%u: %u, ", KEYS - 1 - i, i);
    (void)snprintf(map + at, CAP - (size_t)at, "k5: -1} AS m RETURN size(keys(m)), m.k5, m.k999, m.k0");
    at = snprintf(sum, CAP, "RETURN 1");
    for (uint32_t i = 1; i < TERMS; i++) at += snprintf(sum + at, CAP - (size_t)at, " + 1");
    at = snprintf(tests, CAP, "MATCH (n) WHERE id(n) = 0");
    for (uint32_t i = 1; i < TESTS; i++) at += snprintf(tests + at, CAP - (size_t)at, " OR id(n) = %u", i);
    (void)snprintf(tests + at, CAP - (size_t)at, " RETURN count(n)");
    at = snprintf(items, CAP, "MATCH (n) WHERE id(n) + 10000 IN [0");
    for (uint32_t i = 1; i < ITEMS; i++) at += snprintf(items + at, CAP - (size_t)at, ", %u", i);
    (void)snprintf(items + at, CAP - (size_t)at, "] RETURN count(n)");
    const struct statement list[] = {S(map, "1000,-1,0,999;"), S(sum, "5000;"), S(tests, "6;"), S(items, "6;")};
    RUN(list, GRAPH_CHAIN);
}

/* UNWIND of a call to range counts the integers but doesn't build a list. */
CN_TEST(u_exec_lang_unwind_range)
{
    static const struct statement list[] = {
        O("UNWIND range(1, 1000000000, 250000000) AS i RETURN i", "1;250000001;500000001;750000001;"),
        O("UNWIND range(5, 1, -2) AS i RETURN i", "5;3;1;"),
        O("UNWIND range(9223372036854775806, 9223372036854775807) AS i RETURN i",
          "9223372036854775806;9223372036854775807;"),
        S("UNWIND range(3, 1) AS i RETURN i", ""),
        S("UNWIND range(1, null) AS i RETURN i", ""),
        S("MATCH (n) UNWIND range(1, id(n)) AS i RETURN count(i)", "21;"),
        S("UNWIND range(1, 100000) AS i RETURN count(i), sum(i)", "100000,5000050000;"),
        E("UNWIND range(1, 3, 0) AS i RETURN i", CN_ERR_ARGUMENT),
        E("UNWIND range(1, 'a') AS i RETURN i", CN_ERR_TYPE),
    };
    RUN(list, GRAPH_CHAIN);
}

/* A satisfied LIMIT ends its inputs. Each of these ranges would otherwise run for hours. */
CN_TEST(u_exec_lang_limit_stops)
{
    static const struct statement list[] = {
        O("UNWIND range(1, 1000000000000) AS i RETURN i LIMIT 3", "1;2;3;"),
        O("UNWIND range(1, 1000000000000) AS i RETURN i SKIP 2 LIMIT 2", "3;4;"),
        O("UNWIND range(1, 1000000000000) AS i RETURN i LIMIT 0", ""),
        S("UNWIND range(1, 1000000000000) AS i WITH i LIMIT 5 RETURN count(i), sum(i)", "5,15;"),
        S("UNWIND range(1, 1000000000000) AS i WITH i WHERE i % 1000 = 0 RETURN i LIMIT 2", "1000;2000;"),
        S("MATCH (n) UNWIND range(1, 1000000000000) AS i WITH n, i LIMIT 4 RETURN count(*)", "4;"),
        S("UNWIND range(1, 3000) AS i WITH i ORDER BY i DESC LIMIT 2 UNWIND range(1, 1000000000000) AS j "
          "RETURN i, j LIMIT 3",
          "3000,1;3000,2;3000,3;"),
        S("MATCH (n) CALL { WITH n UNWIND range(1, 1000000000000) AS i RETURN i LIMIT 2 } RETURN count(i)", "12;"),
    };
    read_only_plans = true;
    RUN(list, GRAPH_CHAIN);
    read_only_plans = false;
}

static bool node_of(plan_ref ref, struct plan_node *node)
{
    return ref != 0 && plan_arena_read(&fixture.arena, ref, node, sizeof *node) == CN_OK;
}

/* Whether some node of the plan under ref passes test. */
static bool plan_any(plan_ref ref, bool (*test)(const struct plan_node *))
{
    struct plan_node node;
    if (!node_of(ref, &node)) return false;
    if (test(&node)) return true;
    for (uint32_t i = 0; i < node.child_count; i++) {
        plan_ref child = 0;
        if (plan_list_get(&fixture.arena, node.children, i, &child) == CN_OK && plan_any(child, test)) return true;
    }
    return false;
}

static bool node_shortest(const struct plan_node *node)
{
    struct plan_path_search params;
    return node->op == PLAN_OP_PATH_SEARCH &&
           plan_arena_read(&fixture.arena, node->params, &params, sizeof params) == CN_OK &&
           params.selector == PLAN_SELECT_ANY_SHORTEST;
}

static bool node_all_paths(const struct plan_node *node)
{
    return node->op == PLAN_OP_PATH_SEARCH && !node_shortest(node);
}

static bool node_row_counts(const struct plan_node *node)
{
    struct plan_expand params;
    return node->op == PLAN_OP_EXPAND &&
           plan_arena_read(&fixture.arena, node->params, &params, sizeof params) == CN_OK &&
           params.count_of == PLAN_COUNT_PER_ROW;
}

static bool node_distinct(const struct plan_node *node)
{
    return node->op == PLAN_OP_DISTINCT || node->op == PLAN_OP_HASH_DISTINCT;
}

/* A Project that reads a property right above a TopK, a Limit or an Aggregate. */
static bool node_late(const struct plan_node *node)
{
    struct plan_project params;
    struct plan_node child;
    plan_ref ref = 0;
    uint64_t n = 0;
    if (node->op != PLAN_OP_PROJECT || plan_list_get(&fixture.arena, node->children, 0, &ref) != CN_OK ||
        !node_of(ref, &child) || plan_arena_read(&fixture.arena, node->params, &params, sizeof params) != CN_OK ||
        plan_list_count(&fixture.arena, params.items, &n) != CN_OK ||
        (child.op != PLAN_OP_TOP_K && child.op != PLAN_OP_LIMIT && child.op != PLAN_OP_AGGREGATE))
        return false;
    for (uint64_t at = 0; at < n; at++) {
        struct plan_expr expr;
        if (plan_list_get(&fixture.arena, params.items, at, &ref) == CN_OK &&
            plan_arena_read(&fixture.arena, ref, &expr, sizeof expr) == CN_OK && expr.kind == PLAN_EXPR_PROP)
            return true;
    }
    return false;
}

/* A Join whose right side gives every node of a Scan. */
static bool node_joins_all(const struct plan_node *node)
{
    struct plan_node right;
    plan_ref ref = 0;
    return node->op == PLAN_OP_JOIN && plan_list_get(&fixture.arena, node->children, 1, &ref) == CN_OK &&
           node_of(ref, &right) && right.op == PLAN_OP_SCAN;
}

static bool joins_all(plan_ref plan)
{
    return plan_any(plan, node_joins_all);
}

static bool joins_some(plan_ref plan)
{
    return !plan_any(plan, node_joins_all);
}

static bool has_shortest(plan_ref plan)
{
    return plan_any(plan, node_shortest);
}

static bool has_all_paths(plan_ref plan)
{
    return plan_any(plan, node_all_paths);
}

static bool has_row_counts(plan_ref plan)
{
    return plan_any(plan, node_row_counts);
}

static bool has_distinct(plan_ref plan)
{
    return plan_any(plan, node_distinct);
}

static bool no_distinct(plan_ref plan)
{
    return !plan_any(plan, node_distinct);
}

static bool has_late(plan_ref plan)
{
    return plan_any(plan, node_late);
}

static bool no_late(plan_ref plan)
{
    return !plan_any(plan, node_late);
}

#define SHAPED(list, kind, shape)                                                                                      \
    do {                                                                                                               \
        plan_shape = shape;                                                                                            \
        const bool ran_ = statements_run(list, sizeof list / sizeof list[0], kind);                                    \
        plan_shape = nullptr;                                                                                          \
        CN_CHECK(ran_);                                                                                                \
    } while (false)

/* The conditions on one node of a cross product are tested before the pairs are made; an error among them is raised
 * only by a pair. */
CN_TEST(u_exec_lang_cross_conditions)
{
    static const struct statement below[] = {
        S("MATCH (a:P), (b:P {name: 'Bob'}) WHERE a.age % 2 = 0 RETURN a.name, b.name", "Ann,Bob;"),
        S("MATCH (a:P {name: 'Bob'}), (b:P) WHERE b.age % 2 = 0 RETURN a.name, b.name", "Bob,Ann;"),
        S("MATCH (a:P), (b:P) WHERE a.age % 2 = 0 AND b.age % 7 = 0 RETURN a.name, b.name", "Ann,Cid;"),
        S("MATCH (a:P), (b:P) WHERE a.age < b.age AND a.name IN ['Ann', 'Bob'] AND b.name STARTS WITH 'C' "
          "RETURN a.name, b.name",
          "Ann,Cid;Bob,Cid;"),
        S("MATCH (a:P), (b) WHERE a.age = 30 AND b.age IS NULL RETURN a.name, b.name", "Ann,Dan;"),
        S("MATCH (a:Zzz), (b:P) WHERE a.age = 1 AND b.age / 0 = 1 RETURN a, b", ""),
        E("MATCH (a:P), (b:P) WHERE a.age = 30 AND b.age / 0 = 1 RETURN a, b", CN_ERR_ARGUMENT),
        S("MATCH (a:P {name: 'Ann'}), (b:P {name: 'Bob'}) CREATE (a)-[:X]->(b) RETURN a.name, b.name", "Ann,Bob;"),
        S("CREATE (a:Z {k: 1})-[r:X {k: reduce(s = 0, x IN [1, 2] | s + x)}]->(b:Z {k: a.k + 1}) RETURN r.k, b.k",
          "3,2;"),
        S("CREATE (a:Z)-[r:X {k: reduce(s = 0, x IN [1, 2] | s + x), n: COUNT { MATCH (p:P) }}]->(b:Z) RETURN r.k, r.n",
          "3,3;"),
    };
    static const struct statement all[] = {
        S("MATCH (a:Q), (b:Q) RETURN count(*)", "4;"),
    };
    SHAPED(below, GRAPH_PEOPLE, joins_some);
    SHAPED(all, GRAPH_PEOPLE, joins_all);
}

/* Where only the distinct ends of a variable-length pattern count, each is searched once per start; not where the path
 * is read, or where a way back over the same relationship would count as a path. */
CN_TEST(u_exec_lang_distinct_ends)
{
    static const struct statement once[] = {
        S("MATCH (a)-[*1..3]->(b) WHERE id(a) = 1 RETURN count(DISTINCT b)", "5;"),
        S("MATCH (a)-[*1..2]->(b) WHERE id(a) = 1 RETURN DISTINCT b", "n2;n3;n4;n5;n6;"),
        S("MATCH (a)-[*0..1]->(b) WHERE id(a) = 1 RETURN count(DISTINCT b)", "3;"),
        S("MATCH (a)-[*0..2]-(b) WHERE id(a) = 1 RETURN DISTINCT b", "n1;n2;n3;n4;n5;n6;"),
        S("MATCH (a)-[*1..2]->(b) RETURN DISTINCT id(a) * 10 + id(b)", "12;13;14;15;16;23;24;25;26;36;46;54;56;"),
        S("MATCH (a)-[*1..3]->(b) WHERE id(a) = 1 AND id(b) > 4 RETURN DISTINCT b", "n5;n6;"),
        S("MATCH (a)-[*]->(b) WHERE id(b) = 4 RETURN DISTINCT a", "n1;n2;n5;"),
        S("MATCH (x)-[q]->(a)-[*1..2]->(b) WHERE id(x) = 1 RETURN DISTINCT b", "n3;n4;n5;n6;"),
    };
    static const struct statement all[] = {
        S("MATCH (a)-[*1..2]-(b) WHERE id(a) = 6 RETURN DISTINCT b", "n1;n2;n3;n4;n5;"),
        S("MATCH (a)-[*2..3]->(b) WHERE id(a) = 1 RETURN DISTINCT b", "n3;n4;n5;n6;"),
        S("MATCH p = (a)-[*1..2]->(b) WHERE id(a) = 1 RETURN DISTINCT length(p)", "1;2;"),
        S("MATCH (a)-[r*1..2]->(b) WHERE id(a) = 1 RETURN DISTINCT size(r)", "1;2;"),
        S("MATCH (a)-[*1..2]->(b) WHERE id(a) = 1 RETURN count(DISTINCT b), count(*)", "5,5;"),
        S("MATCH (a)-[*1..2]->(b) WHERE id(a) = 2 RETURN b", "n3;n4;n5;n6;"),
    };
    static const struct statement cycle[] = {
        S("CREATE (a:C {k: 0})-[:E]->(b:C {k: 1})-[:E]->(a), (a)-[:E]->(a)", ""),
        S("MATCH (a:C {k: 0})-[:E*1..3]->(b) RETURN DISTINCT b.k", "0;1;"),
        S("MATCH (a:C {k: 1})-[:E*1..3]->(b) RETURN DISTINCT b.k", "0;1;"),
        S("MATCH (a:C {k: 1})-[:E*1..3]-(b) RETURN DISTINCT b.k", "0;1;"),
        S("MATCH (a {name: 'Bob'})-[:K*1..2]-(b) RETURN DISTINCT b.name", "Ann;Cid;"),
    };
    SHAPED(once, GRAPH_CHAIN, has_shortest);
    SHAPED(all, GRAPH_CHAIN, has_all_paths);
    RUN(cycle, GRAPH_PEOPLE);
}

/* Counts grouped by the node an expansion starts from take one number per node: none without a relationship, 0 under
 * OPTIONAL MATCH, a self-loop once in both directions. */
CN_TEST(u_exec_lang_grouped_counts)
{
    static const struct statement counted[] = {
        S("MATCH (a)-[r]->(b) RETURN a.name, count(*)", "Ann,2;Bob,1;"),
        S("MATCH (a)<-[r]-(b) RETURN a.name, count(r), count(*)", "Bob,1,1;Cid,2,2;"),
        S("MATCH (a)-[:K]-(b) RETURN a.name, count(b)", "Ann,1;Bob,2;Cid,1;"),
        S("MATCH (a:P)-[r]->(b) RETURN a.age > 26, count(*)", "f,1;t,2;"),
        S("MATCH (a:P)-[r]->(b) RETURN 1 AS one, count(*)", "1,3;"),
    };
    static const struct statement rows[] = {
        S("MATCH (n) OPTIONAL MATCH (n)-[r]->(m) RETURN n.name, count(r), count(*)",
          "Ann,2,2;Bob,1,1;Cid,0,1;Dan,0,1;"),
        S("MATCH (a)-[r]->(b) RETURN b.age > 30, a.name, count(*)", "f,Ann,1;t,Ann,1;t,Bob,1;"),
        S("MATCH (a)-[]->()-[]->(b) RETURN a.name, count(*)", "Ann,1;"),
        S("MATCH (a)-[r]->(b) RETURN a.name, count(DISTINCT b), min(b.name)", "Ann,2,Bob;Bob,1,Cid;"),
        S("CREATE (a:X {k: 1})-[:T]->(a), (a)-[:T]->(b:X {k: 2, up: true}), (b)-[:T]->(:Y {k: 3}), (a)-[:V]->(b), "
          "(a)-[:V]->(b)",
          ""),
        S("MATCH (a)-[:V]->(b) RETURN a.k, count(DISTINCT b)", "1,1;"),
        S("MATCH (a)-[:V]->(b) RETURN count(DISTINCT b), count(b)", "1,2;"),
        S("MATCH (a:X)-[:T]->(b:X) WHERE b.up = true RETURN a.k, count(*)", "1,1;"),
        S("MATCH (a:X)-[:T]->(b:X) WHERE a.k = b.k RETURN a.k, count(*)", "1,1;"),
        S("MATCH (a)-[:T]-(b) RETURN a.k, count(*)", "1,2;2,2;3,1;"),
        S("MATCH (a)-[:T]->(b) RETURN a.k, count(*)", "1,2;2,1;"),
    };
    SHAPED(counted, GRAPH_PEOPLE, has_row_counts);
    RUN(rows, GRAPH_PEOPLE);
}

/* A returned property nothing sorts by is read for the rows a LIMIT leaves, one of a grouped element once per group. */
CN_TEST(u_exec_lang_late_reads)
{
    static const struct statement late[] = {
        O("MATCH (a {name: 'Ann'})-[r]->(b) RETURN b.name, b.age ORDER BY b.age DESC LIMIT 1", "Cid,35;"),
        O("MATCH (a)-[r]->(b) RETURN b.age, a.name AS x, r.w ORDER BY x DESC, r.w LIMIT 2", "35,Bob,2;25,Ann,1;"),
        O("MATCH (a)-[r]->(b) RETURN b.age, r.w, r.w IS NULL AS none ORDER BY none, r.w SKIP 1 LIMIT 2",
          "35,2,f;35,-,t;"),
        O("MATCH (n) OPTIONAL MATCH (n)-[:K]->(m) RETURN m.age, n.name AS x ORDER BY x DESC LIMIT 3",
          "-,Dan;-,Cid;35,Bob;"),
        S("MATCH (a:P)-[r]->(m) RETURN a, a.name, count(m)", "n100,Ann,2;n101,Bob,1;"),
        S("MATCH (a:P)-[r]->(m) RETURN a.name, count(m), a, a.none", "Ann,2,n100,-;Bob,1,n101,-;"),
        S("MATCH (a)-[r:K]->(b) RETURN r.w, r, count(*)", "1,r500,1;2,r501,1;"),
    };
    static const struct statement early[] = {
        O("MATCH (a)-[r]->(b) RETURN b.name AS x, a.name AS y ORDER BY x, y LIMIT 2", "Bob,Ann;Cid,Ann;"),
        S("MATCH (a:P)-[r]->(m) RETURN a.name, a.age, count(m)", "Ann,30,2;Bob,25,1;"),
        S("MATCH (n:P) SET n.z = n.age + 1 RETURN n, n.z, count(*)", "n100,31,1;n101,26,1;n102,36,1;"),
        S("MATCH (a:P)-[r]->(m) WITH a, a.name AS x, count(m) AS c SET a.name = 'z' RETURN x, c", "Ann,2;Bob,1;"),
    };
    static const struct statement other[] = {
        S("MATCH (a:P)-[r]->(m) RETURN m, a.name, count(*)", "n101,Ann,1;n102,Ann,1;n102,Bob,1;"),
    };
    SHAPED(late, GRAPH_PEOPLE, has_late);
    SHAPED(early, GRAPH_PEOPLE, no_late);
    RUN(other, GRAPH_PEOPLE);
}

/* DISTINCT on rows that hold a scanned node, or every group key, is no operator. */
CN_TEST(u_exec_lang_distinct_rows)
{
    static const struct statement unique[] = {
        S("MATCH (n:P) RETURN DISTINCT n", "n100;n101;n102;"),
        S("MATCH (n:P) WHERE n.age > 26 RETURN DISTINCT n.age > 0, n", "t,n100;t,n102;"),
        S("MATCH (a)-[r]->(b) RETURN DISTINCT b.name, count(*)", "Bob,1;Cid,2;"),
        S("MATCH (n) RETURN DISTINCT count(*)", "4;"),
    };
    static const struct statement repeated[] = {
        S("MATCH (n) RETURN DISTINCT n.age > 26", "-;f;t;"),
        S("MATCH (a)-[r]->(b) RETURN DISTINCT b", "n101;n102;"),
        S("UNWIND [1, 1] AS i MATCH (n:Q) RETURN DISTINCT n", "n102;n103;"),
        S("MATCH (n:P), (m:P) RETURN DISTINCT n", "n100;n101;n102;"),
        S("UNWIND [3, 4] AS x WITH x, count(*) AS c RETURN DISTINCT c", "1;"),
    };
    SHAPED(unique, GRAPH_PEOPLE, no_distinct);
    SHAPED(repeated, GRAPH_PEOPLE, has_distinct);
}

/* A call no row changes is evaluated once, at the first row that needs it: never when there is none, and its error is
 * raised only then. rand() is another value for each row. */
CN_TEST(u_exec_lang_fixed_calls)
{
    static const struct statement once[] = {
        S("MATCH (n) WHERE n.name = left('Annabel', 3) RETURN n.age", "30;"),
    };
    static const struct statement none[] = {
        S("MATCH (n:Zzz) WHERE n.born > date('nope') RETURN n", ""),
        S("MATCH (n:Zzz) WHERE n.name = left('Annabel', -1) RETURN n", ""),
    };
    static const struct statement list[] = {
        S("MATCH (n) WHERE n.age > size(['a', 'b']) + 24 RETURN n.name", "Ann;Cid;"),
        S("MATCH (n) WHERE n.age > toInteger($p) RETURN n.name", "Ann;Cid;"),
        S("MATCH (n) WHERE n.age > toInteger('x') RETURN n.name", ""),
        S("MATCH (n:P) RETURN n.name, reverse([1, 2])", "Ann,[2,1];Bob,[2,1];Cid,[2,1];"),
        S("MATCH (n:P) WHERE date('2024-01-02') > date({year: 2024, month: 1, day: 1}) RETURN count(*)", "3;"),
        S("UNWIND range(1, 50) AS i WITH DISTINCT timestamp() AS t RETURN count(*)", "1;"),
        S("UNWIND range(1, 50) AS i WITH DISTINCT rand() AS r RETURN count(*) > 1", "t;"),
        S("UNWIND range(1, 50) AS i WITH DISTINCT rand() + 1 AS r RETURN count(*) > 1", "t;"),
        S("UNWIND [1, 20] AS i RETURN 'n' + toString(i)", "n1;n20;"),
        S("UNWIND [1, 20] AS i RETURN 1 + head([i, 5])", "2;21;"),
        S("UNWIND range(1, 3) AS i RETURN size([x IN [1, 2] WHERE x < size('abc') | x + i])", "2;2;2;"),
    };
    atomic_store(&exec_test_fixed_calls, 0);
    RUN(once, GRAPH_PEOPLE);
    CN_CHECK(atomic_load(&exec_test_fixed_calls) == 1);
    atomic_store(&exec_test_fixed_calls, 0);
    RUN(none, GRAPH_PEOPLE);
    CN_CHECK(atomic_load(&exec_test_fixed_calls) == 0);
    RUN(list, GRAPH_PEOPLE);
}

/* A pattern is compiled once for all the rows it is matched with, four of them side by side. */
CN_TEST(u_exec_lang_regex_kept)
{
    static const struct statement one[] = {
        S("UNWIND range(1, 100) AS i WITH i WHERE toString(i) =~ '1.' RETURN count(*)", "10;"),
    };
    static const struct statement four[] = {
        S("UNWIND range(1, 100) AS i WITH i WHERE toString(i) =~ ['1.', '2.', '3.', '(?i)4.'][i % 4] RETURN count(*)",
          "10;"),
    };
    static const struct statement more[] = {
        S("UNWIND range(0, 99) AS i WITH i WHERE 'a' + toString(i % 6) =~ 'a' + toString(i % 5) RETURN count(*)",
          "20;"),
        S("UNWIND ['a', null, 'A'] AS p WITH p WHERE 'a' =~ p RETURN p", "a;"),
    };
    atomic_store(&exec_test_regexes, 0);
    RUN(one, GRAPH_EMPTY);
    CN_CHECK(atomic_load(&exec_test_regexes) == 1);
    atomic_store(&exec_test_regexes, 0);
    RUN(four, GRAPH_EMPTY);
    CN_CHECK(atomic_load(&exec_test_regexes) == 4);
    RUN(more, GRAPH_EMPTY);
}
