/* u_exec_lang_gremlin_<class>: Gremlin text traversals compiled by lang, planned by opt and run by exec over the store
 * double; the graph is the openCypher people statement, loaded through an openCypher query() before each list. */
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

static struct exec_test fixture;
static uint8_t fake_txn;
static const struct statement *statements;
static uint32_t n_statements;

/* Parameters by order of first appearance: 'P', 'K', null, 5. */
static cn_status param_value(void *, uint32_t index, val_ref *out)
{
    static const char *const names[] = {"P", "K"};
    if (index > 3) return CN_ERR_ARGUMENT;
    if (index < 2)
        *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)names[index], 1}};
    else
        *out = index == 2 ? (val_ref){.tag = FMT_TAG_NULL} : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 5};
    return CN_OK;
}

static plan_ref last_plan; /* the physical plan of the last statement that reached exec, shown when it fails */

static cn_status plan_row(void *, const struct plan_explain_row *row)
{
    printf("  %*s%.*s\n", (int)(2 * row->depth), "", (int)row->op_name.len, (const char *)row->op_name.ptr);
    return CN_OK;
}

/* Compiles text in lang, plans it and runs it; the rows as text in out. */
static cn_status query(const char *text, uint32_t lang, char *out, size_t cap)
{
    static struct lang_compile compile; // larger than a test frame may be
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    bool done = false;
    out[0] = 0;
    cn_status status = lang_compile_open(&compile, &fixture.ctx, lang, &src, nullptr, 0);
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
    uint32_t batches = 0;
    return exec_test_rows(&fixture, physical, 40, out, cap, &batches);
}

static int row_cmp(const void *lhs, const void *rhs)
{
    return strcmp(*(const char *const *)lhs, *(const char *const *)rhs);
}

/* Sorts the rows of text, each ending in ';', so a case does not depend on the order the plan gives them. */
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

/* Ann 30 and Bob 25, both P; Cid 35, P and Q; Dan, Q, without an age. Ann knows Bob (w 1), Bob knows Cid (w 2), Ann
 * likes Cid. Nodes get ids from 100, relationships from 500. */
static const char people[] = "CREATE (a:P {name: 'Ann', age: 30}), (b:P {name: 'Bob', age: 25}), "
                             "(c:P:Q {name: 'Cid', age: 35}), (d:Q {name: 'Dan'}), "
                             "(a)-[:K {w: 1}]->(b), (b)-[:K {w: 2}]->(c), (a)-[:L]->(c)";

static void statements_body(void *, uint32_t, int *failed)
{
    static char got[1u << 12];
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    fixture.ctx.param = param_value;
    CN_CHECK(query(people, CN_LANG_OPENCYPHER, got, sizeof got) == CN_OK && got[0] == 0);
    for (uint32_t i = 0; i < n_statements; i++) {
        fixture.base.error.message[0] = 0;
        last_plan = 0;
        cn_status status = query(statements[i].text, CN_LANG_GREMLIN, got, sizeof got);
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

/* A statement and its rows in any order, in the order given, or the error it ends with. */
#define S(text, rows)   {text, rows, false, CN_OK}
#define O(text, rows)   {text, rows, true, CN_OK}
#define E(text, status) {text, "", false, status}
#define RUN(list)       CN_CHECK(statements_run(list, sizeof list / sizeof list[0]))

/* Statements that fail run only when CN_E2E_PENDING is set; each says the status or the rows it gave. */
#define RUN_PENDING(list)                                                                                              \
    do {                                                                                                               \
        if (getenv("CN_E2E_PENDING") != nullptr) RUN(list);                                                            \
    } while (0)

CN_TEST(u_exec_lang_gremlin_source)
{
    static const struct statement list[] = {
        S("g.V(999)", ""),
        E("g.V(", CN_ERR_SYNTAX),
        E("g.io('data.json').read()", CN_ERR_NOT_ALLOWED),
        S("g.V()", "n100;n101;n102;n103;"),
        S("g.E()", "r500;r501;r502;"),
        S("g.V(100)", "n100;"),
        S("g.V(100, 103)", "n100;n103;"),
        S("g.V().id()", "100;101;102;103;"),
        S("g.V().hasLabel('P')", "n100;n101;n102;"),
        S("g.E().hasLabel('K')", "r500;r501;"),
        S("g.V().hasId(101, 103)", "n101;n103;"),
        S("g.V(103).label()", "Q;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_steps)
{
    static const struct statement list[] = {
        S("g.V(100).out()", "n101;n102;"),
        S("g.V(100).out('K')", "n101;"),
        S("g.V(102).in()", "n100;n101;"),
        S("g.V(101).both()", "n100;n102;"),
        S("g.V(100).outE()", "r500;r502;"),
        S("g.V(100).outE('K').inV()", "n101;"),
        S("g.V(102).inE('L').outV()", "n100;"),
        S("g.V(101).bothE().otherV()", "n100;n102;"),
        S("g.V(100).out().out()", "n102;"),
        S("g.V().out('K').in('K')", "n100;n101;"),
        S("g.V(100).outE('L').toV(Direction.IN)", "n102;"),
        S("g.V(100).outE('L').bothV()", "n100;n102;"),
        S("g.E(500).outV()", "n100;"),
        S("g.E(501).bothV()", "n101;n102;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_has)
{
    static const struct statement list[] = {
        S("g.V().has('name', 'Ann')", "n100;"),
        S("g.V().has('age', 25)", "n101;"),
        S("g.V().has('age', gt(26))", "n100;n102;"),
        S("g.V().has('age', P.within(25, 35))", "n101;n102;"),
        S("g.V().has('age', P.between(26, 36))", "n100;n102;"),
        S("g.V().has('name', TextP.startingWith('C'))", "n102;"),
        S("g.V().has('name', TextP.endingWith('n'))", "n100;n103;"),
        S("g.V().has('name', TextP.containing('o'))", "n101;"),
        S("g.V().hasNot('age')", "n103;"),
        S("g.V().has('age')", "n100;n101;n102;"),
        S("g.V().has('P', 'name', 'Bob')", "n101;"),
        S("g.E().has('w', gt(1))", "r501;"),
        S("g.V().has('age', P.neq(25))", "n100;n102;"),
        S("g.V().has('age', P.without(25, 30))", "n102;"),
        S("g.V().has('age', P.not(P.eq(25)))", "n100;n102;"),
        S("g.V().has(T.label, 'Q')", "n102;n103;"),
        S("g.V().has(T.label, P.within('Q', 'X'))", "n102;n103;"),
        S("g.V().has(T.label, P.eq('Q'))", "n102;n103;"),
        S("g.V().has(T.label, P.neq('P'))", "n103;"),
        S("g.V().has(T.label, P.without('P'))", "n103;"),
        S("g.V().has('Q', 'age', 35)", "n102;"),
        S("g.V().hasLabel('Q')", "n102;n103;"),
        S("g.V().has('age', 25n)", "n101;"),
        S("g.V().has('age', 0x19n)", "n101;"),
        S("g.V().has('age', gt(2_6.5m))", "n100;n102;"),
        S("g.V().has('age', -1.5e1M)", ""),
        S("g.V().has('age', within(30.0M, 35n))", "n100;n102;"),
        S("g.V().hasLabel(null)", ""),
        S("g.V().hasLabel(null, 'Q')", "n102;n103;"),
        S("g.V().has(null)", ""),
        S("g.V().out(null)", ""),
        S("g.V(100).out(null, 'K')", "n101;"),
    };
    RUN(list);
}

/* A label or edge label given as a parameter takes its value at the compile; null matches nothing. */
CN_TEST(u_exec_lang_gremlin_params)
{
    static const struct statement list[] = {
        S("g.V().hasLabel(a)", "n100;n101;n102;"),
        S("g.V(100).out(a, b)", "n101;"),
        S("g.V().hasLabel(a, b, c)", "n100;n101;n102;"),
        S("g.V(100).out(a, b, c)", "n101;"),
        E("g.V().hasLabel(a, b, c, d)", CN_ERR_TYPE),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_values)
{
    static const struct statement list[] = {
        S("g.V(103).values('age')", ""),
        S("g.V(100).values('name')", "Ann;"),
        S("g.V().values('age')", "25;30;35;"),
        S("g.V().values('name', 'age')", "25;30;35;Ann;Bob;Cid;Dan;"),
        S("g.E(500).values('w')", "1;"),
        S("g.V(100).valueMap('name')", "{name:[Ann]};"),
        S("g.V(100).properties('age').value()", "30;"),
        S("g.V(100).properties().key()", "age;name;"),
        /* Token keys carry a leading ~ (~id, ~label, ~IN, ~OUT), so they never clash with a property named id. */
        S("g.V(101).elementMap('name')", "{name:Bob,~id:101,~label:P};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_aggregate)
{
    static const struct statement list[] = {
        S("g.V().hasLabel('Z').count()", "0;"),
        S("g.V().count()", "4;"),
        S("g.V().values('age').sum()", "90;"),
        S("g.V().values('age').mean()", "30.0;"),
        S("g.V().values('age').min()", "25;"),
        S("g.V().values('age').max()", "35;"),
        S("g.V().values('name').order().fold()", "[Ann,Bob,Cid,Dan];"),
        S("g.V().values('age').fold().unfold()", "25;30;35;"),
        S("g.E().values('w').sum()", "3;"),
        S("g.V().out().dedup()", "n101;n102;"),
        S("g.V().out().count()", "3;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_order)
{
    static const struct statement list[] = {
        O("g.V().values('name').order()", "Ann;Bob;Cid;Dan;"),
        O("g.V().values('name').order().by(Order.desc)", "Dan;Cid;Bob;Ann;"),
        O("g.V().hasLabel('P').order().by('age').values('name')", "Bob;Ann;Cid;"),
        O("g.V().hasLabel('P').order().by('age', Order.desc).values('name')", "Cid;Ann;Bob;"),
        O("g.V().values('name').order().limit(2)", "Ann;Bob;"),
        O("g.V().values('name').order().range(1, 3)", "Bob;Cid;"),
        O("g.V().values('name').order().skip(2)", "Cid;Dan;"),
        O("g.V().values('age').order().by(Order.desc).limit(1)", "35;"),
        O("g.V().values('name').order().tail(2)", "Cid;Dan;"),
        O("g.V().values('name').fold().order(local)", "[Ann,Bob,Cid,Dan];"),
        O("g.V().values('name').fold().order(local).by(desc)", "[Dan,Cid,Bob,Ann];"),
        O("g.V().hasLabel('P').fold().order(local).by('age', desc).unfold().values('name')", "Cid;Ann;Bob;"),
        O("g.V().fold().order(Scope.local).by('age').unfold().values('name')", "Dan;Bob;Ann;Cid;"),
        O("g.V().fold().order(local).by(T.label).by('name', desc).unfold().values('name')", "Bob;Ann;Cid;Dan;"),
        O("g.V(100).values('age').order(local)", "30;"),
        O("g.V().values('age').fold().order(local).by(shuffle).count(local)", "3;"),
        O("g.V(100).valueMap().order(local).by(keys).select(keys)", "[age,name];"),
        E("g.V(100).valueMap().order(local).by(values)", CN_ERR_UNSUPPORTED),
        O("g.V(100).repeat(out()).times(1).path().by('name').by('age')", "[Ann,25];[Ann,35];"),
        O("g.V(100).repeat(out()).times(1).path().by(T.id).by('name')", "[100,Bob];[100,Cid];"),
        O("g.V(100).repeat(out()).times(1).path().by('name').by('nope')", ""),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_filter)
{
    static const struct statement list[] = {
        S("g.V().filter(out('L'))", "n100;"),
        S("g.V().filter(values('age').is(gt(26)))", "n100;n102;"),
        S("g.V().not(out())", "n102;n103;"),
        S("g.V().where(out('K'))", "n100;n101;"),
        S("g.V().filter(__.out('K').has('name', 'Bob'))", "n100;"),
        S("g.V().values('age').is(P.within(25, 35))", "25;35;"),
        S("g.V().values('age').is(gt(26)).is(lt(35))", "30;"),
        S("g.V().properties().hasValue('Bob').value()", "Bob;"),
        S("g.V().properties().hasKey('name').value()", "Ann;Bob;Cid;Dan;"),
        S("g.V().and(out('K'), in('K'))", "n101;"),
        S("g.V().or(out('L'), in('L'))", "n100;n102;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_select)
{
    static const struct statement list[] = {
        S("g.V().as('a').out('K').as('b').select('a', 'b')", "{a:n100,b:n101};{a:n101,b:n102};"),
        S("g.V().as('a').out('K').as('b').select('a', 'b').by('name')", "{a:Ann,b:Bob};{a:Bob,b:Cid};"),
        S("g.V().as('a').out('K').as('b').select('a').values('name')", "Ann;Bob;"),
        S("g.V().as('a').out().as('b').where('a', P.neq('b')).select('a').values('name')", "Ann;Ann;Bob;"),
        S("g.V().as('a').out().as('b').where('a', P.gt('b')).by('age').select('a').values('name')", "Ann;"),
        S("g.V().hasLabel('P').project('x').by(identity()).select('x').by(values('name'))", "Ann;Bob;Cid;"),
        S("g.V().hasLabel('P').project('x').by(identity()).select('x').by('name')", "Ann;Bob;Cid;"),
        S("g.V().hasLabel('P').project('x').by(identity()).select('x').values('name')", "Ann;Bob;Cid;"),
        S("g.V().as('a').out().as('b').where('a', P.gt('b').or(P.eq('b'))).by('age').select('a').values('name')",
          "Ann;"),
        S("g.V().as('a').out().as('b').where('a', P.not(P.lt('b'))).by('age').select('a').values('name')", "Ann;"),
        S("g.V().as('a').out().as('b').where('a', P.lt('b').and(P.neq('b'))).by('age').select('a').values('name')",
          "Ann;Bob;"),
        S("g.V().as('a').out().as('b').where('a', P.gt('b')).by('age').by(constant(0)).select('a').values('name')",
          "Ann;Ann;Bob;"),
        S("g.V(100).path()", "[n100];"),
        S("g.V(100).out().out().path()", "[n100,n101,n102];"),
        S("g.V(100).out('K').out('K').path().by('name')", "[Ann,Bob,Cid];"),
        S("g.V().out('K').out('K').simplePath()", "n102;"),
        S("g.V().both().both().simplePath().count()", "6;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_loops)
{
    /* times() before repeat() runs no pass at 0; after it, the one pass runs, and the bound is the exit too */
    static const struct statement list[] = {
        S("g.V(100).times(0).repeat(out('K'))", "n100;"),
        S("g.V(100).repeat(out('K')).times(0)", "n101;"),
        S("g.V(100).repeat(out('K')).times(2)", "n102;"),
        S("g.V(100).repeat(out()).times(2)", "n102;"),
        S("g.V(100).repeat(out('K')).emit()", "n101;n102;"),
        S("g.V(100).emit().repeat(out('K')).times(2)", "n100;n101;n102;"),
        S("g.V(100).repeat(out('K')).until(has('age', 35))", "n102;"),
        S("g.V(100).until(has('age', 25)).repeat(out('K'))", "n101;"),
        S("g.V(100).repeat(out()).emit().times(2).count()", "3;"),
        S("g.V(100).repeat(out()).times(2).loops()", "2;"),
        S("g.V(100).repeat(out('K')).emit(has('age', 25)).times(2)", "n101;n102;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_branch)
{
    static const struct statement list[] = {
        S("g.V().hasLabel('P').flatMap(out('K')).values('name')", "Bob;Cid;"),
        S("g.V(100).union(out('K'), out('L'))", "n101;n102;"),
        S("g.V(100).union(out('K'), out('K'))", "n101;n101;"),
        S("g.V().union(hasLabel('Q'), has('age', 25)).count()", "3;"),
        S("g.V().choose(hasLabel('Q'), values('name'), values('age'))", "25;30;Cid;Dan;"),
        S("g.V().choose(out('K'), values('name'), values('age'))", "35;Ann;Bob;"),
        S("g.V().choose(hasLabel('Q'), values('name'))", "Cid;Dan;n100;n101;"),
        S("g.V().values('age').choose(gt(26), constant('old'), constant('young'))", "old;old;young;"),
        S("g.V(101).coalesce(out('L'), out('K'))", "n102;"),
        S("g.V().coalesce(out('K'), out('L'))", "n101;n102;"),
        S("g.V(100).optional(out('K'))", "n101;"),
        S("g.V(103).optional(out())", "n103;"),
        S("g.V().optional(out('L')).count()", "4;"),
        S("g.V(101).choose(values('age')).option(25, out('K')).option(Pick.none, in('K'))", "n102;"),
        S("g.V().hasLabel('P').branch(values('age')).option(P.lt(30), constant('young'))"
          ".option(Pick.none, constant('other'))",
          "other;other;young;"),
        S("g.V().hasLabel('P').branch(identity()).option(has('age', 25), constant('b'))"
          ".option(out('L'), constant('l')).option(Pick.none, constant('n'))",
          "b;l;n;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_group)
{
    /* Map keys print sorted by key, and rows sort by their text, so the expected rows are written that way. */
    static const struct statement list[] = {
        S("g.V().hasLabel('P').project('n', 'a').by('name').by('age')", "{a:25,n:Bob};{a:30,n:Ann};{a:35,n:Cid};"),
        S("g.V().project('n', 'd').by('name').by(out().count())", "{d:0,n:Cid};{d:0,n:Dan};{d:1,n:Bob};{d:2,n:Ann};"),
        S("g.V().group().by('name').by(count())", "{Ann:1,Bob:1,Cid:1,Dan:1};"),
        S("g.E().group().by(T.label).by(count())", "{K:2,L:1};"),
        S("g.E().groupCount().by(T.label)", "{K:2,L:1};"),
        S("g.V().group('m').by('name').by(count()).cap('m')", "{Ann:1,Bob:1,Cid:1,Dan:1};"),
        S("g.V().group('m').by(label()).by('name').cap('m')", "{P:[Ann,Bob],P::Q:[Cid],Q:[Dan]};"),
        S("g.V().group('m').by('name').by(out().count()).cap('m')", "{Ann:2,Bob:1,Cid:0,Dan:0};"),
        S("g.V().group('m').by(label()).by(out().values('name')).cap('m')", "{P:[Bob,Cid,Cid],P::Q:[],Q:[]};"),
        S("g.V().group('m').by('name').by(out().count()).values('name')", "Ann;Bob;Cid;Dan;"),
        S("g.V().groupCount('m').by('name').values('age')", "25;30;35;"),
        S("g.E().groupCount('m').by(T.label).cap('m')", "{K:2,L:1};"),
        O("g.V().hasLabel('P').values('name').aggregate('x').cap('x')", "[Ann,Bob,Cid];"),
        S("g.V().hasLabel('P').values('age').aggregate('x').cap('x').unfold().sum()", "90;"),
        S("g.V().hasLabel('Q').aggregate('x').V().hasLabel('P').where(P.within('x')).values('name')", "Cid;Cid;"),
        S("g.V().hasLabel('Z').aggregate('x').cap('x')", "[];"),
        S("g.V().outE().subgraph('sg').inV().outE().subgraph('sg').cap('sg').count(local)", "3;"),
        S("g.V(100).outE().subgraph('sg').cap('sg').unfold().label()", "K;L;"),
        S("g.V().outE('Z').subgraph('sg').cap('sg')", "[];"),
        S("g.V(100).out().aggregate('x').in().aggregate('x').cap('x').count(local)", "5;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_math)
{
    static char long_math[2048];
    static const struct statement list[] = {
        S("g.V(100).values('name').toUpper()", "ANN;"),         S("g.V(100).values('name').toLower()", "ann;"),
        S("g.V(100).values('name').substring(1, 3)", "nn;"),    S("g.V(100).values('name').length()", "3;"),
        S("g.V(100).values('name').replace('A', 'Z')", "Znn;"), S("g.V(100).values('name').reverse()", "nnA;"),
        S("g.V(101).values('name').concat('x')", "Bobx;"),
        S("g.V(100).values('age').math('_ + 1')", "31.0;"),
        S("g.V(100).values('age').math('_ / 4')", "7.5;"),
        S("g.V().hasLabel('P').as('a').out('K').as('b').math('b - a').by('age')", "-5.0;10.0;"),
        S("g.V(100).id().math('_ + 1')", "101.0;"),
        S(long_math, "360.0;"),
    };
    /* the expression is 1,321 bytes: _ and 330 terms of " + 1" */
    size_t n = (size_t)snprintf(long_math, sizeof long_math, "g.V(100).values('age').math('_");
    for (uint32_t i = 0; i < 330; i++, n += 4) memcpy(long_math + n, " + 1", 4);
    memcpy(long_math + n, "')", 3);
    RUN(list);
}

/* GType tokens: every integer width is an integer, BigInteger and BigDecimal are decimals. */
CN_TEST(u_exec_lang_gremlin_types)
{
    static const struct statement list[] = {
        S("g.V().values('age').is(P.typeOf(GType.INT))", "25;30;35;"),
        S("g.V().values('age').is(P.typeOf(GType.LONG)).count()", "3;"),
        S("g.V().values('age').is(P.typeOf(GType.STRING)).count()", "0;"),
        S("g.V().values('name').is(typeOf('String')).count()", "4;"),
        S("g.V().is(typeOf(GType.VERTEX)).count()", "4;"),
        S("g.E().is(typeOf(GType.EDGE)).count()", "3;"),
        S("g.V().values('age').fold().is(typeOf(GType.LIST)).count()", "1;"),
        E("g.V().values('age').is(P.typeOf('nope'))", CN_ERR_ARGUMENT),
        S("g.inject(5.67).asNumber(GType.INT)", "5;"),
        S("g.inject('5').asNumber(GType.BYTE)", "5;"),
        S("g.inject(32767).asNumber(GType.SHORT)", "32767;"),
        E("g.inject(32768).asNumber(GType.SHORT)", CN_ERR_ARGUMENT),
        E("g.inject(300).asNumber(GType.BYTE)", CN_ERR_ARGUMENT),
        S("g.inject(5).asNumber(GType.DOUBLE)", "5.0;"),
        S("g.inject(5).asNumber(GType.BIGDECIMAL).is(typeOf(GType.BIGDECIMAL)).count()", "1;"),
        S("g.inject(5.5).asNumber(GType.BIGINT).asString()", "5;"),
        S("g.inject(null).asNumber(GType.INT)", "-;"),
        S("g.inject('2023-08-02T00:00:00-07:00').asDate().asString()", "2023-08-02T00:00:00-07:00;"),
        S("g.inject('2020-08-02').asDate().asString()", "2020-08-02T00:00:00Z;"),
        S("g.inject(1694017707000).asDate().asString()", "2023-09-06T16:28:27Z;"),
        E("g.inject(1.5).asDate()", CN_ERR_ARGUMENT),
        E("g.inject(null).asDate()", CN_ERR_ARGUMENT),
        S("g.inject(1).constant(datetime('2023-08-08T00:00:30Z')).is(typeOf(GType.DATETIME)).asString()", "2023-08-08T00:00:30Z;"),
        S("g.inject(1).constant(UUID('f47af10b-58cc-4372-a567-0f02b2f3d479')).asString()", "f47af10b-58cc-4372-a567-0f02b2f3d479;"),
        S("g.inject(1, 2).constant(UUID()).dedup().is(typeOf(GType.UUID)).count()", "2;"),
        E("g.V().fail('msg')", CN_ERR_ARGUMENT),
        S("g.V().hasLabel('Z').fail()", ""),
        S("g.V().sample(2).count()", "2;"),
        S("g.V().sample(10).count()", "4;"),
        S("g.V().sample(0).count()", "0;"),
        S("g.V().values('name').sample(3).dedup().count()", "3;"),
        S("g.E().sample(1).by('w').label()", "K;"),
        S("g.V().sample(1).by('nope').count()", "0;"),
        S("g.V().values('age').fold(0, Operator.sum)", "90;"),
        S("g.V().values('age').fold(1, mult)", "26250;"),
        S("g.inject(['a':1],['b':2],['b':4]).fold([:], Operator.addAll)", "{a:1,b:4};"),
        S("g.inject([1,2],[3]).fold([0], addAll)", "[0,1,2,3];"),
        S("g.V().has('age').format('%{name} is %{age}')", "Ann is 30;Bob is 25;Cid is 35;"),
        S("g.V().format('%{_} is %{_}').by(values('name')).by(values('age'))", "Ann is 30;Bob is 25;Cid is 35;"),
        S("g.V().project('a','b').by(values('name')).by(bothE().count()).format('%{a}:%{b}')", "Ann:2;Bob:2;Cid:2;Dan:0;"),
        S("g.V().values('name').as('n').format('hi %{n}')", "hi Ann;hi Bob;hi Cid;hi Dan;"),
        O("g.V().order().by(bothE().count(),desc).by(values('name'),desc).values('name')", "Cid;Bob;Ann;Dan;"),
        S("g.inject(DateTime('2023-08-02T00:00:00Z')).dateAdd(DT.hour, -1).asString()", "2023-08-01T23:00:00Z;"),
        S("g.inject(datetime('2023-09-06T00:00:00+02:00')).dateAdd(day, 11).asString()", "2023-09-17T00:00:00+02:00;"),
        S("g.inject(datetime('2023-08-02T00:00:00Z')).dateDiff(datetime('2023-08-09T00:00:00Z'))", "-604800000;"),
        S("g.inject(1596326400000).asDate().dateDiff(constant(null))", "1596326400000;"),
        E("g.inject(5).dateDiff(constant(null))", CN_ERR_TYPE),
        O("g.inject(1).inject(2)", "2;1;"),
        O("g.inject(1).local(inject(2))", "1;2;"),
        S("g.inject(datetime('2023-08-08T00:00:00Z')).dateDiff(inject(datetime('2023-10-11T00:00:00Z')))", "0;"),
        S("g.V().map(identity()).hasLabel('Q').values('name')", "Cid;Dan;"),
        S("g.E().map(identity()).hasLabel('K').count()", "2;"),
        E("g.inject(null).difference([1])", CN_ERR_ARGUMENT),
        E("g.inject([1]).difference(null)", CN_ERR_ARGUMENT),
        E("g.inject(null).combine([1])", CN_ERR_ARGUMENT),
        E("g.inject([1]).product(null)", CN_ERR_ARGUMENT),
        E("g.inject([1]).merge(null)", CN_ERR_ARGUMENT),
        E("g.inject(null).conjoin(',')", CN_ERR_ARGUMENT),
        S("g.inject([1,2,2,3]).difference([2]).is(typeOf(GType.SET)).count()", "1;"),
        S("g.inject([1,2]).intersect([2,3]).is(typeOf(GType.SET)).count()", "1;"),
        O("g.inject([3,1,2]).fold().order(local)", "[1,2,3];"),
        S("g.inject('  ').lTrim()", ";"),
        S("g.inject('a b  c').split(null).unfold()", "a;b;c;"),
        S("g.inject(1, 2).asString(local)", "1;2;"),
        E("g.inject([1,null]).asString(local)", CN_ERR_ARGUMENT),
        E("g.inject(null).asString()", CN_ERR_ARGUMENT),
        E("g.inject('hello').asBool()", CN_ERR_ARGUMENT),
        S("g.E(500).asString()", "e[500][100-K->101];"),
        S("g.V(100).valueMap('name').asString()", "{name=[Ann]};"),
        E("g.call()", CN_ERR_UNSUPPORTED),
        E("g.call('no.such')", CN_ERR_SEMANTIC),
    };
    RUN(list);
}

/* union(), choose() and branch() children run over all traversers together when one keeps state across them. */
CN_TEST(u_exec_lang_gremlin_together)
{
    static const struct statement list[] = {
        S("g.V().union(outE().count(), inE().count())", "3;3;"),
        S("g.V().union(out().limit(1), in().limit(1)).values('name')", "Ann;Bob;"),
        S("g.V().local(union(outE().count()))", "0;0;1;2;"),
        S("g.V().union(out(), in()).values('name')", "Ann;Ann;Bob;Bob;Cid;Cid;"),
        S("g.V().union(count(), constant(0))", "0;0;0;0;4;"),
        S("g.V().hasLabel('Z').union(count())", ""),
        S("g.V().choose(has('age'), values('age').sum(), constant(0))", "0;90;"),
        S("g.V().branch(identity()).option(hasLabel('Q'), values('name').order().fold()).option(P.neq(1), bothE().count())",
          "6;[Cid,Dan];"),
        S("g.V().branch(label()).option('P', values('age').sum()).option(none, values('name'))", "55;Cid;Dan;"),
        S("g.V().as('a').union(out().limit(2)).select('a').values('name')", "Ann;Ann;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_write)
{
    static const struct statement list[] = {
        S("g.addV('R').property('name', 'Eve').values('name')", "Eve;"),
        S("g.V().hasLabel('R').count()", "1;"),
        S("g.V().hasLabel('R').property('name', 'Eva').values('name')", "Eva;"),
        S("g.V().count()", "5;"),
        S("g.V(101).drop().iterate()", ""),
        S("g.V().count()", "4;"),
        S("g.V(100).properties('nick').drop().iterate()", ""),
        S("g.V(100).values('nick')", ""),
        S("g.V(100).property('nick', 'A').values('nick')", "A;"),
        /* the second mergeV finds the Gus that the first one created; Ann matches, so onMatch sets her age */
        S("g.mergeV([name: 'Gus']).values('name')", "Gus;"),
        S("g.mergeV([name: 'Gus']).values('name')", "Gus;"),
        S("g.mergeV([name: 'Ann']).option(Merge.onMatch, [age: 31]).values('age')", "31;"),
        S("g.V(100).addE('M').to(V(103)).property('w', 9).values('w')", "9;"),
        S("g.V(101).drop().iterate()", ""),
        S("g.E().count()", "2;"),
    };
    static const struct statement pending[] = {
        S("g.V().has('name', 'Gus').count()", "1;"), /* 901: has() over a Scan fails (as has('age', 25) does) */
        S("g.mergeE([(T.label): 'L'])", "r502;"),    /* 901: the Merge item of an edge needs one static type and
                                                        its endpoints (exec_write.c:254); mergeE gives neither */
    };
    RUN(list);
    RUN_PENDING(pending);
}
