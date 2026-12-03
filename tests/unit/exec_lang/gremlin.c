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
    };
    static const struct statement pending[] = {
        S("g.V().group('m').by('name').by(count()).cap('m')",
          "{Ann:1,Bob:1,Cid:1,Dan:1};"), /* 407: cap is not registered; group('m') needs a SideEffect operator */
    };
    RUN(list);
    RUN_PENDING(pending);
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
