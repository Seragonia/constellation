/* u_exec_lang_gremlin_<class>: Gremlin text traversals compiled by lang, planned by opt and run by exec over the store
 * double. The graph is the openCypher people statement, loaded through an openCypher query() before each list. */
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

struct id_sink {
    struct val_sink base;
    uint8_t *ptr;
    uint32_t len;
};

static cn_status id_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct id_sink *out = (struct id_sink *)sink;
    memcpy(out->ptr + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* The list of the ids 100 and 103 in out (64 bytes): its count, its byte length, then the items as val_encode writes
 * them. */
static val_ref ids_list(uint8_t *out)
{
    static const int64_t ids[] = {100, 103};
    uint8_t items[32];
    struct id_sink sink = {{id_sink_write}, items, 0};
    for (uint32_t i = 0; i < 2; i++) {
        val_ref item = {.tag = FMT_TAG_INTEGER, .u.i = ids[i]};
        CN_ASSERT(val_encode(&item, &sink.base) == CN_OK);
    }
    base_wcursor cur = {out, out + 64};
    CN_ASSERT(base_wr_leb128(&cur, 2) && base_wr_leb128(&cur, sink.len));
    memcpy(cur.p, items, sink.len);
    return (val_ref){.tag = FMT_TAG_LIST, .u.s = {out, (uint64_t)(cur.p - out) + sink.len}};
}

/* Parameters in order of first appearance: 'P', 'K', null, 5. list_first makes the first one the list of ids 100 and
 * 103. */
static bool list_first;
static uint8_t list_bytes[64];

static cn_status param_value(void *, uint32_t index, val_ref *out)
{
    static const char *const names[] = {"P", "K"};
    if (index > 3) return CN_ERR_ARGUMENT;
    if (list_first && index == 0) {
        *out = ids_list(list_bytes);
        return CN_OK;
    }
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

/* Compiles text in lang, plans it and runs it, with the rows as text in out. */
static cn_status query(const char *text, uint32_t lang, char *out, size_t cap)
{
    static struct lang_compile compile; // larger than a test frame may be
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    bool done = false;
    out[0] = 0;
    cn_status status = lang_compile_open(&compile, &fixture.ctx, lang, &src, nullptr);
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

/* Sorts the rows of text (each ending with ';'), so that a case does not depend on the order in which the plan gives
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

/* Ann 30 and Bob 25 are both P, Cid 35 is P and Q, and Dan is Q and has no age. Ann knows Bob (w 1), Bob knows Cid (w
 * 2), and Ann likes Cid. Nodes get ids from 100 and relationships from 500. */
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

/* A statement with its rows in any order, its rows in the order given, or the error it ends with. */
#define S(text, rows)   {text, rows, false, CN_OK}
#define O(text, rows)   {text, rows, true, CN_OK}
#define E(text, status) {text, "", false, status}
#define RUN(list)       CN_CHECK(statements_run(list, sizeof list / sizeof list[0]))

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
        S("g.V([100, 103])", "n100;n103;"),
        S("g.E([500, 502])", "r500;r502;"),
        S("g.V().hasId([101, 103])", "n101;n103;"),
        S("g.V().id()", "100;101;102;103;"),
        S("g.V().hasLabel('P')", "n100;n101;n102;"),
        S("g.E().hasLabel('K')", "r500;r501;"),
        S("g.V().hasId(101, 103)", "n101;n103;"),
        S("g.V(103).label()", "Q;"),
    };
    RUN(list);
}

/* A list parameter holds ids. g.V(list) takes the vertices of its items, as TinkerPop flattens a list of ids. */
CN_TEST(u_exec_lang_gremlin_list_param)
{
    static const struct statement list[] = {
        S("g.V(L)", "n100;n103;"),
        S("g.V().hasId(L)", "n100;n103;"),
    };
    list_first = true;
    bool ran = statements_run(list, sizeof list / sizeof list[0]);
    list_first = false;
    CN_CHECK(ran);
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

/* A label or an edge label given as a parameter takes its value at compile time, and null matches nothing. */
CN_TEST(u_exec_lang_gremlin_params)
{
    static const struct statement list[] = {
        S("g.V().hasLabel(a)", "n100;n101;n102;"),       S("g.V(100).out(a, b)", "n101;"),
        S("g.V().hasLabel(a, b, c)", "n100;n101;n102;"), S("g.V(100).out(a, b, c)", "n101;"),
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
        S("g.V(100).properties('age').element()", "n100;"),
        /* a host service returns the element where TinkerPop returns its property */
        S("g.V(100).element()", "n100;"),
        S("g.E(500).element()", "r500;"),
        /* Token keys have a leading ~ (~id, ~label, ~in, ~out), so they never clash with a property named id. */
        S("g.V(101).elementMap('name')", "{name:Bob,~id:101,~label:P};"),
        S("g.V(101).elementMap('name', null)", "{name:Bob,~id:101,~label:P};"),
        S("g.V(101).valueMap(true)", "{age:[25],name:[Bob],~id:101,~label:P};"),
        S("g.V(101).valueMap(true, 'name')", "{name:[Bob],~id:101,~label:P};"),
        S("g.V(101).valueMap('name').with(WithOptions.tokens)", "{name:[Bob],~id:101,~label:P};"),
        S("g.V(101).valueMap('name').with(WithOptions.tokens, WithOptions.labels)", "{name:[Bob],~label:P};"),
        S("g.V(101).valueMap('name').by(unfold())", "{name:Bob};"),
        S("g.V(101).valueMap('name', 'age', null)", "{age:[25],name:[Bob]};"),
        S("g.V(101).values('name', null)", "Bob;"),
        S("g.V(101).properties('name', null).value()", "Bob;"),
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
        S("g.inject(null, 1).fold()", "[-,1];"),
        S("g.inject([1:'one',2:'two']).select(keys).unfold().sum()", "3;"),
        S("g.inject(1); g.inject(2, 3)", "2;3;"),
        S("g.V(100).values('a','b','c','d','e','f','g','h','i','j','k','l','m','n','o','p','name')", "Ann;"),
        S("g.V(100).valueMap('a','b','c','d','e','f','g','h','i','j','k','l','m','n','o','p','name')"
          ".select('name').unfold()",
          "Ann;"),
        S("g.E().values('w').sum()", "3;"),
        S("g.V().out().dedup()", "n101;n102;"),
        /* Dan has no age: a by() with no key drops him from the dedup */
        S("g.V().hasLabel('Q').dedup().by('age').values('name')", "Cid;"),
        S("g.V().out().count()", "3;"),
        S("g.V(100).values('age').sum(local)", "30;"),
        S("g.V(100).values('age').mean(local)", "30.0;"),
        S("g.V(100).values('age').min(local)", "30;"),
        S("g.V(100).values('age').range(local, 20, 30)", "30;"),
        S("g.V(100).values('age').tail(local, 50)", "30;"),
        S("g.V(100).values('age').inject(1000n).sum().asString()", "1030;"),
        S("g.V(100).values('age').inject(1000n).fold().sum(local).asString()", "1030;"),
        S("g.inject([30, 25]).all(P.gt(20))", "[30,25];"),
        S("g.inject([30, 25]).any(P.gt(29))", "[30,25];"),
        S("g.inject([30, 25]).none(P.gt(29))", ""),
        S("g.V(100).values('age').all(P.gt(20))", ""),
        S("g.V(100).values('age').any(P.gt(20))", ""),
        S("g.V(100).values('age').none(P.gt(20))", ""),
        O("g.V().values('age').order().tail(Scope.global, 2)", "30;35;"),
        S("g.V(100).values('foo').fold().sum(local)", ""),
        S("g.V(100).values('foo').fold().min(local)", ""),
        S("g.inject([null, null]).sum(local)", "-;"),
        S("g.inject(null, null).sum()", "-;"),
        S("g.inject([29, 0.5]).max(local)", "29.0;"),
        S("g.inject([27]).max(local)", "27;"),
        S("g.V().values('age').fold().dedup(local).is(typeOf(GType.SET)).count()", "1;"),
        S("g.V(100).aggregate('a').by('foo').cap('a').count(local)", "0;"),
        S("g.withStrategies(ProductiveByStrategy).V(100).aggregate('a').by('foo').cap('a').count(local)", "1;"),
        S("g.V().aggregate('x').by('age').cap('x').count(local)", "3;"),
        S("g.V().sack(assign).by('age').sack()", "25;30;35;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_order)
{
    static const struct statement list[] = {
        O("g.V().values('name').order()", "Ann;Bob;Cid;Dan;"),
        O("g.V().values('name').order().by(Order.desc)", "Dan;Cid;Bob;Ann;"),
        O("g.inject(1,null,2).order().by(desc)", "2;1;-;"),
        O("g.inject(1,null,2).order().by(asc)", "-;1;2;"),
        S("g.inject(null,1,null).dedup().by()", "-;1;"),
        O("g.V().hasLabel('P').order().by('age').values('name')", "Bob;Ann;Cid;"),
        O("g.V().order().by('age').values('name')", "Bob;Ann;Cid;"),
        O("g.V().hasLabel('P').order().by('age', Order.desc).values('name')", "Cid;Ann;Bob;"),
        O("g.V().values('name').order().limit(2)", "Ann;Bob;"),
        /* dedup() keeps the order of its traversers */
        O("g.V().values('name').order().by(desc).dedup()", "Dan;Cid;Bob;Ann;"),
        O("g.V().order().by('name', desc).dedup().by(T.label).values('name')", "Dan;Cid;Bob;"),
        O("g.V().order().by('name', desc).values('name').dedup().limit(2)", "Dan;Cid;"),
        O("g.V().values('name').order().range(1, 3)", "Bob;Cid;"),
        O("g.V().values('name').order().skip(2)", "Cid;Dan;"),
        O("g.V().values('age').order().by(Order.desc).limit(1)", "35;"),
        O("g.V().values('name').order().tail(2)", "Cid;Dan;"),
        O("g.V().values('name').fold().order(local)", "[Ann,Bob,Cid,Dan];"),
        O("g.V().values('name').fold().order(local).by(desc)", "[Dan,Cid,Bob,Ann];"),
        O("g.V().hasLabel('P').fold().order(local).by('age', desc).unfold().values('name')", "Cid;Ann;Bob;"),
        /* Dan has no age, so order(local) by('age') leaves him out */
        O("g.V().fold().order(Scope.local).by('age').unfold().values('name')", "Bob;Ann;Cid;"),
        O("g.V().fold().order(Scope.local).by('age', desc).unfold().values('name')", "Cid;Ann;Bob;"),
        O("g.V(100).elementMap().order(Scope.local).by(Column.keys, Order.asc).unfold().select(Column.keys)",
          "age;~id;~label;name;"),
        O("g.V(100).elementMap().order(Scope.local).by(Column.keys, Order.desc).unfold().select(Column.keys)",
          "name;~label;~id;age;"),
        O("g.V(100).elementMap().order(Scope.local).by(Column.values).count(local)", "4;"),
        O("g.V().fold().order(local).by(T.label).by('name', desc).unfold().values('name')", "Bob;Ann;Cid;Dan;"),
        O("g.V(100).values('age').order(local)", "30;"),
        O("g.V().values('age').fold().order(local).by(shuffle).count(local)", "3;"),
        O("g.V(100).valueMap().order(local).by(keys).select(keys)", "[age,name];"),
        O("g.V(100).valueMap().unfold().order().by(keys, desc)", "{name:[Ann]};{age:[30]};"),
        O("g.V(100).valueMap('name').unfold().project('k','v').by(keys).by(values)", "{k:name,v:[Ann]};"),
        O("g.V(100).valueMap().order(local).by(values).count(local)", "2;"),
        O("g.V(100).repeat(out()).times(1).path().by('name').by('age')", "p[Ann,25];p[Ann,35];"),
        O("g.V(100).repeat(out()).times(1).path().by(T.id).by('name')", "p[100,Bob];p[100,Cid];"),
        O("g.V(100).repeat(out()).times(1).path().by('name').by('nope')", ""),
        /* two K-like edges share the weight 1: properties are equal when key and value are, and order by key, then
         * value */
        S("g.V(100).addE('M').to(V(103)).property('w', 1).iterate()", ""),
        S("g.E().properties('w').dedup().count()", "2;"),
        O("g.E().properties('w').order().value()", "1;1;2;"),
        O("g.E().properties('w').order().by(desc).value()", "2;1;1;"),
    };
    RUN(list);
}

/* A by() that gives null has a value; one that gives nothing (a property the element lacks, a traversal with no
 * result) has none. */
CN_TEST(u_exec_lang_gremlin_null_by)
{
    static const struct statement list[] = {
        S("g.V().project('a').by(constant(null))", "{a:-};{a:-};{a:-};{a:-};"),
        S("g.V(103).project('a').by('age')", "{};"),
        S("g.V(103).project('a').by(values('age'))", "{};"),
        S("g.V().project('a').by(constant(null)).select('a')", "-;-;-;-;"),
        S("g.V().groupCount().by(constant(null)).select(values).unfold()", "4;"),
        S("g.V().groupCount().by(values('age')).count(local)", "3;"),
        S("g.inject(null).groupCount().by().select(values).unfold()", "1;"),
        S("g.inject(null, 1).group().by(constant('k'))", "{k:[-,1]};"),
        S("g.V().group().by(constant('k')).by('age').select('k').unfold()", "25;30;35;"),
        S("g.V().as('v').select('v').by(constant(null))", "-;-;-;-;"),
        S("g.V().as('v').select('v').by(values('age'))", "25;30;35;"),
        S("g.V().as('v').out('K').as('w').select('v', 'w').by(constant(null))", "{v:-,w:-};{v:-,w:-};"),
        S("g.V().as('v').out('K').as('w').select('v', 'w').by(values('age'))", "{v:25,w:35};{v:30,w:25};"),
        S("g.V().dedup().by(constant(null)).count()", "1;"),
        S("g.V().dedup().by(values('age')).count()", "3;"),
        S("g.V().order().by(constant(null)).count()", "4;"),
        S("g.V().order().by(values('age')).count()", "3;"),
        S("g.V().as('v').out().where(eq('v')).by(constant(null)).count()", "3;"),
        S("g.V().sack(assign).by(constant(null)).sack()", "-;-;-;-;"),
        S("g.V().sack(assign).by(values('age')).sack()", "25;30;35;"),
        S("g.V().aggregate('x').by(constant(null)).cap('x').count(local)", "4;"),
        S("g.V().aggregate('x').by(values('age')).cap('x').count(local)", "3;"),
        S("g.inject(null, 1).aggregate('x').cap('x').count(local)", "2;"),
        S("g.V().math('_ + 1').by(values('age'))", "26.0;31.0;36.0;"),
        S("g.V().hasLabel('Q').path().by(constant(null)).count()", "2;"),
        S("g.V().hasLabel('Q').path().by(values('age')).unfold()", "35;"),
        /* group('x') lets a traverser pass whose key by() gives nothing, and such a value adds nothing to its key */
        S("g.V().group('x').by('age').count()", "4;"),
        S("g.V().group('x').by('age').cap('x').count(local)", "3;"),
        S("g.V().group('x').by(constant('k')).by('age').cap('x').select('k').unfold()", "25;30;35;"),
        /* a map gives null for a key it lacks */
        O("g.V().project('n', 'a').by('name').by('age').order().by('a').select('n')", "Dan;Bob;Ann;Cid;"),
        O("g.V().project('n', 'a').by('name').by('age').fold().order(local).by('a').unfold().select('n')",
          "Dan;Bob;Ann;Cid;"),
        S("g.V(103).project('n', 'a').by('name').by('age').project('x').by('a')", "{x:-};"),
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
        S("g.V().as('a').out('K').as('b').select('a', 'b').by('name').limit(local, 1)", "{a:Ann};{a:Bob};"),
        S("g.V().as('a').out('K').as('b').select('a', 'b').by('name').range(local, 1, 2)", "{b:Bob};{b:Cid};"),
        S("g.V().as('a').out('K').as('b').select('a', 'b').by('name').tail(local, 1)", "{b:Bob};{b:Cid};"),
        S("g.V(100).as('a').out('K').as('a').select(Pop.all, 'a').by(__.unfold().values('name').fold())", "[Ann,Bob];"),
        S("g.V(100).as('a').out('K').as('a').select(Pop.mixed, 'a').by(__.unfold().values('name').fold())",
          "[Ann,Bob];"),
        /* where() names a map entry, or a side effect that a later step of the repeat() body adds to */
        S("g.V().hasLabel('P').project('a', 'b').by('name').by(constant('Bob')).where('a', P.eq('b')).select('a')",
          "Bob;"),
        S("g.V(100).repeat(out().where(P.without('s')).aggregate('s')).emit().values('name')", "Bob;Cid;"),
        /* a label bound by a repeat() body outlives its round */
        S("g.V(100).as('a').repeat(out('K').as('a')).times(2).select(last, 'a').values('name')", "Cid;"),
        S("g.V(100).repeat(out('K').as('x')).times(1).select('x').values('name')", "Bob;"),
        /* from() and to() test the part of a path between two labels */
        S("g.V(100).as('a').out('K').as('b').in('K').as('c').cyclicPath().from('a').to('b').count()", "0;"),
        S("g.V(100).as('a').out('K').as('b').in('K').as('c').simplePath().from('b').to('c').count()", "1;"),
        /* a key computed per traverser names a step label, which the pop reads */
        S("g.V(100).as('a').out('K').as('a').select(Pop.all, __.constant('a'))", "[n100,n101];"),
        S("g.V(100).as('a').out('K').as('a').select(__.constant('a'))", "n101;"),
        S("g.V(100).as('a').out('K').as('a').select(Pop.mixed, 'a').by(__.unfold().values('name').fold()).tail(local, "
          "1).unfold()",
          "Bob;"),
        S("g.V(100).as('a').out('K').as('a').select(Pop.mixed, 'a').by(__.limit(local, 0)).tail(local, 1)", "[];"),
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
        S("g.V().select('a')", ""),
        S("g.V().select('a').count()", "0;"),
        S("g.V().as('a').select('a', 'z')", ""),
        S("g.V().valueMap().select('a')", ""),
        S("g.inject(['a':1,'b':null]).select('a','b').count()", "1;"),
        S("g.inject(['b':null]).select('b').count()", "1;"),
        S("g.V().as('a').select('a').by('age')", "25;30;35;"),
        S("g.V().as('a').select(all, 'a').count(local)", "1;1;1;1;"),
        S("g.V().as('a').select(all, 'a')", "[n100];[n101];[n102];[n103];"),
        /* A path has no text form in the test helper, which shows its tag, 11. */
        S("g.V(100).path()", "p[n100];"),
        S("g.V(100).out().out().path()", "p[n100,n101,n102];"),
        S("g.V(100).optional(out().out()).path()", "p[n100,n101,n102];"),
        S("g.V(100).union(out().out(), identity()).path()", "p[n100,n101,n102];p[n100];"),
        S("g.V(100).out('K').out('K').path().by('name')", "p[Ann,Bob,Cid];"),
        S("g.V(100).as('a','b').out('K').as('c').path().select(keys)", "[[a,b],[c]];"),
        S("g.V(100).as('v').repeat(out('K').as('v')).times(2).select(Pop.all,'v')", "[n100,n101,n102];"),
        S("g.V(100).repeat(out('K').as('v')).times(2).select(Pop.first,'v')", "n101;"),
        S("g.V(100).repeat(out('K').as('v')).times(2).select(Pop.mixed,'v')", "[n101,n102];"),
        S("g.V(100).repeat(out('K').as('v').out('K').as('v')).times(1).select(Pop.all,'v')", "[n101,n102];"),
        S("g.V(100).out('K').as('b').out('K').as('c').path().from('b').to('c').by('name')", "p[Bob,Cid];"),
        S("g.inject(1).constant(null).path()", "p[1,-];"),
        S("g.V().out('K').out('K').simplePath()", "n102;"),
        S("g.V().both().both().simplePath().count()", "6;"),
        S("g.V(100).group('a').by(constant('a')).by(values('name')).select('a').select('a')", "Ann;"),
        S("g.V().as('a', 'n').select('a', 'n').by('age').by('name')", "{a:25,n:Bob};{a:30,n:Ann};{a:35,n:Cid};"),
        S("g.V(103).as('a').V().as('b').where('a', eq('b')).by('age').count()", "0;"),
        S("g.V().as('a').out().as('b').where('a', gt('b').or(lt('b')).and(gt('b'))).by('age').by('age').by('name')"
          ".by('age').select('a').values('name')",
          "Ann;"),
        S("g.V().as('a').out().as('b').where(__.and(__.as('a').out('K').as('b'), __.not(__.as('b').out())))"
          ".select('a', 'b').by('name')",
          "{a:Bob,b:Cid};"),
        S("g.V(100).values('name').as('x').constant(1).as('x').select(first, 'x')", "Ann;"),
        S("g.V(100).as('a').out('K').as('a').select(all, 'a', 'a')", "{a:[n100,n101]};"),
        S("g.V(100).outE('K').inV().path().unfold().count()", "3;"),
        S("g.V(100).project('x', 'y').by('name').by(out('K')).select('x', 'y').by().by('name')", "{x:Ann,y:Bob};"),
        S("g.V(100).local(out('K').as('b')).select('b').values('name')", "Bob;"),
        S("g.V().union(__.as('a'), out('K').as('b')).select('b').values('name')", "Bob;Cid;"),
        S("g.V().choose(out().count().is(0L), __.as('a'), __.as('b')).select('a').values('name')", "Cid;Dan;"),
        S("g.withBulk(false).withSack(1, Operator.sum).V().out().barrier().sack()", "1;2;"),
        S("g.withSack(1, Operator.sum).V().out().barrier().sack()", "1;2;2;"),
        S("g.withSack(1.0d, Operator.sum).V(100).local(out().barrier(Barrier.normSack)).sack()", "0.5;0.5;"),
        S("g.withSideEffect('a', 5).inject(['a': 2]).select('a')", "2;"),
        S("g.withSack(10n).V(100).local(out().barrier(Barrier.normSack)).sack().is(0.5).count()", "2;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_loops)
{
    /* times(0) before repeat() runs no pass. After repeat(), one pass runs, and the bound is also the exit */
    static const struct statement list[] = {
        S("g.V(100).times(0).repeat(out('K'))", "n100;"),
        S("g.V(100).repeat(out('K')).times(0)", "n101;"),
        S("g.V(100).repeat(out('K')).times(2)", "n102;"),
        S("g.V(100).repeat(out('K').as('a')).times(2).where(neq('a')).by(values('name')).select(last,'a')", "n102;"),
        S("g.V(100).repeat(out()).times(2)", "n102;"),
        S("g.V(100).repeat(out('K')).emit()", "n101;n102;"),
        S("g.V(100).emit().repeat(out('K')).times(2)", "n100;n101;n102;"),
        S("g.V(100).repeat(out('K')).until(has('age', 35))", "n102;"),
        S("g.V(100).until(has('age', 25)).repeat(out('K'))", "n101;"),
        S("g.V(100).repeat(out()).emit().times(2).count()", "3;"),
        S("g.V(100).repeat(out()).times(2).loops()", "2;"),
        S("g.V(100).repeat(out('K')).emit(has('age', 25)).times(2)", "n101;n102;"),
        S("g.V(100).repeat(values('name')).times(1)", "Ann;"),
        S("g.V(100).repeat(loops()).times(3)", "2;"),
        S("g.V().repeat(dedup()).times(2).count()", "0;"),
        S("g.V().emit().repeat(dedup()).times(2).count()", "8;"),
        S("g.V(100).emit().repeat('a', out().filter(loops('a').is(0))).values('name')", "Ann;Bob;Cid;"),
        S("g.V(100).repeat('a', out('K').as('a').filter(loops('a').is(0))).emit().values('name')", "Bob;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_bulk)
{
    /* Ann, Bob and Cid are a triangle under both(), so 2^n walks of n steps leave a node. They only finish when each
     * round runs once per node with a count. From Ann, (2^n + 2) / 3 of them end at Ann for an even n. */
    static const struct statement list[] = {
        S("g.V(100).repeat(both()).times(40).count()", "1099511627776;"),
        S("g.V(100).repeat(both()).times(20).repeat(both()).times(20).count()", "1099511627776;"),
        S("g.V(100).repeat(both()).times(62).count()", "4611686018427387904;"),
        E("g.V(100).repeat(both()).times(63).count()", CN_ERR_ARGUMENT),
        S("g.V().repeat(both()).times(40).groupCount().by('name')",
          "{Ann:1099511627776,Bob:1099511627776,Cid:1099511627776};"),
        S("g.V().repeat(both()).times(40).group().by('name').by(count())",
          "{Ann:1099511627776,Bob:1099511627776,Cid:1099511627776};"),
        S("g.V().repeat(both()).times(40).group('m').by('name').by(count()).cap('m')",
          "{Ann:1099511627776,Bob:1099511627776,Cid:1099511627776};"),
        S("g.V().repeat(both()).times(40).groupCount('m').by('name').cap('m')",
          "{Ann:1099511627776,Bob:1099511627776,Cid:1099511627776};"),
        S("g.V(100).repeat(both()).times(40).values('age').sum()", "32985348833280;"),
        S("g.V(100).repeat(both()).times(40).values('age').max()", "35;"),
        S("g.V(100).repeat(both()).times(40).dedup().values('name')", "Ann;Bob;Cid;"),
        S("g.V(100).repeat(both()).times(40).as('a').out('K').as('b').select('a', 'b').count()", "733007751851;"),
        S("g.V(100).repeat(both()).times(40).hasLabel('Q').count()", "366503875925;"),
        S("g.V(100).repeat(both().has('age', P.lt(35))).times(40).count()", "1;"),
        S("g.V(100).repeat(outE().inV()).emit().count()", "3;"),
        S("g.V(100).repeat(both()).emit().times(3).count()", "14;"),
        S("g.V(100).emit().repeat(both()).times(3).count()", "15;"),
        S("g.V(100).repeat(both()).until(loops().is(40)).emit(has('age', 25)).dedup().values('name')", "Ann;Bob;Cid;"),
        S("g.V(100).repeat(both()).until(loops().is(40)).emit(has('age', 25)).count()", "1466015503701;"),
        /* a nested traversal runs for one traverser, whatever the bulk */
        S("g.V(100).repeat(both()).times(40).dedup().by(out().count()).count()", "3;"),
        S("g.V().repeat(both()).times(40).group().by(values('name')).by(count())",
          "{Ann:1099511627776,Bob:1099511627776,Cid:1099511627776};"),
        /* merged rows that reach the end of the statement come out once per unit of bulk */
        S("g.V(100).repeat(both()).times(2)", "n100;n100;n101;n102;"),
        S("g.V(100).repeat(both()).times(3).values('name')", "Ann;Ann;Bob;Bob;Bob;Cid;Cid;Cid;"),
        S("g.V(100).repeat(both()).times(3).hasLabel('Q').toList()", "n102;n102;n102;"),
        S("g.V(100).repeat(both()).emit().times(2).values('name')", "Ann;Ann;Bob;Bob;Cid;Cid;"),
        S("g.V(100).repeat(both()).times(2).as('a').out('K').as('b').select('a', 'b').count()", "3;"),
        S("g.V(100).repeat(both()).times(40).hasId(999)", ""),
        S("g.V(100).repeat(both()).times(40).iterate()", ""),
        /* rows that go on to a step which takes them one by one are not merged */
        S("g.V(100).repeat(both()).times(2).limit(4).count()", "4;"),
        S("g.V(100).repeat(both()).times(2).values('name').fold().count(local)", "4;"),
        S("g.withBulk(false).V(100).repeat(both()).times(4).count()", "16;"),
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
        /* A label on a null is set; one of another branch is not. */
        S("g.inject(null).union(identity().as('a'), constant(1)).select('a').count()", "1;"),
        S("g.inject(1).optional(constant(null))", "-;"),
        S("g.inject(1, 2).group().by(constant('k')).by(constant(null).fold())", "{k:[-,-]};"),
        S("g.V().hasLabel('P').group().by(constant('k')).by(out('K').values('name').fold())", "{k:[Bob,Cid]};"),
        S("g.V().optional(out('L')).count()", "4;"),
        S("g.V(101).choose(values('age')).option(25, out('K')).option(Pick.none, in('K'))", "n102;"),
        S("g.V().choose(values('age')).option(between(20, 30), constant('x')).option(between(20, 40), constant('y'))"
          ".option(Pick.none, constant('z'))",
          "n103;x;y;y;"),
        S("g.V().choose(values('age')).option(gt(31), constant('old')).option(Pick.none, constant('young'))"
          ".option(Pick.unproductive, constant('unknown'))",
          "old;unknown;young;young;"),
        S("g.V().choose(values('age')).option(gt(31), constant('old')).option(Pick.none, constant('young'))",
          "n103;old;young;young;"),
        /* A value of null is a value: it can be an option's key, and is Pick.none's when it is not. */
        S("g.inject(1).choose(constant(null)).option(null, constant('null')).option(Pick.unproductive, constant('u'))",
          "null;"),
        S("g.inject(1).choose(constant(null)).option(1, constant('one')).option(Pick.none, constant('none'))"
          ".option(Pick.unproductive, constant('u'))",
          "none;"),
        S("g.V().hasLabel('P').branch(values('age')).option(P.lt(30), constant('young'))"
          ".option(Pick.none, constant('other'))",
          "other;other;young;"),
        S("g.V().hasLabel('P').branch(identity()).option(has('age', 25), constant('b'))"
          ".option(out('L'), constant('l')).option(Pick.none, constant('n'))",
          "b;l;n;"),
        /* optional() runs its write once. The vertex that it adds stays in this group's graph, so it comes last */
        S("g.V(100).optional(addV('Z')).V().hasLabel('Z').count()", "1;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_group)
{
    /* Map keys are printed in sorted order and rows are sorted by their text, so the expected rows are written that
     * way. */
    static const struct statement list[] = {
        S("g.V().hasLabel('P').project('n', 'a').by('name').by('age')", "{a:25,n:Bob};{a:30,n:Ann};{a:35,n:Cid};"),
        S("g.V().project('n', 'd').by('name').by(out().count())", "{d:0,n:Cid};{d:0,n:Dan};{d:1,n:Bob};{d:2,n:Ann};"),
        S("g.V(103).project('n', 'a').by('name').by('age')", "{n:Dan};"),
        S("g.V().group().by('name').by(count())", "{Ann:1,Bob:1,Cid:1,Dan:1};"),
        S("g.V().group().by('name').by(out().count())", "{Ann:2,Bob:1,Cid:0,Dan:0};"),
        S("g.V().group().by('name').by(values('age').count())", "{Ann:1,Bob:1,Cid:1,Dan:0};"),
        S("g.E().group().by(T.label).by(count())", "{K:2,L:1};"),
        S("g.E().groupCount().by(T.label)", "{K:2,L:1};"),
        S("g.V().groupCount().by(out().count()).select(keys).unfold()", "0;1;2;"),
        S("g.V().out().groupCount().select(values).unfold()", "1;2;"),
        S("g.V(100).out().tree().by('name')", "{Ann:{Bob:{},Cid:{}}};"),
        S("g.V(100).out().tree('t').cap('t').select(keys).unfold()", "n100;"),
        S("g.V().group().by('name').by('age')", "{Ann:[30],Bob:[25],Cid:[35],Dan:[]};"),
        S("g.V().group().by('name').by(out('K').fold())", "{Ann:[n101],Bob:[n102],Cid:[],Dan:[]};"),
        S("g.V().group('m').by('name').by(count()).cap('m')", "{Ann:1,Bob:1,Cid:1,Dan:1};"),
        S("g.V().group('m').by(label()).by('name').cap('m')", "{P:[Ann,Bob],P::Q:[Cid],Q:[Dan]};"),
        S("g.V().group('m').by('name').by(out().count()).cap('m')", "{Ann:2,Bob:1,Cid:0,Dan:0};"),
        S("g.V().group('m').by(label()).by(out().values('name')).cap('m')", "{P:Cid};"),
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
        S("g.V().outE().subgraph('sg').cap('sg').is(typeOf(GType.GRAPH)).count()", "1;"),
        S("g.V().outE().subgraph('sg').cap('sg').is(typeOf(GType.LIST)).count()", "0;"),
        S("g.V().values('age').aggregate('x').cap('x').is(typeOf(GType.SET)).count(local)", "3;"),
        S("g.withSideEffect('x', []).V().values('age').aggregate('x').cap('x').is(typeOf(GType.SET))", ""),
        S("g.V(100).out().aggregate('x').in().aggregate('x').cap('x').count(local)", "5;"),
        S("g.V().group().by(label()).by(values('name').fold().unfold())", "{P:Ann,P::Q:Cid,Q:Dan};"),
        S("g.V().group().by(label()).by(out().fold().count(local).is(P.gt(0)))", "{P:3};"),
        S("g.V().group().by(label()).by(constant(1))", "{P:1,P::Q:1,Q:1};"),
        S("g.V().group().by(label()).by(values('age').sum())", "{P:55,P::Q:35};"),
        S("g.V().group().by(label()).by(out().values('name').dedup().fold())", "{P:[Bob,Cid],P::Q:[],Q:[]};"),
        S("g.V().group().by(label()).by(values('name').order().by(desc).fold())", "{P:[Bob,Ann],P::Q:[Cid],Q:[Dan]};"),
        S("g.V().match(__.as('b').out('K').as('c'), __.as('a').out('K').as('b')).select('a', 'b', 'c').by('name')",
          "{a:Ann,b:Bob,c:Cid};"),
        S("g.V().as('a').out().as('b').match(__.as('a').out().count().as('c'), __.as('b').in().count().as('c'))"
          ".select('b').values('name')",
          "Cid;"),
        /* an infix and() in a pattern joins its sides before their labels are read */
        S("g.V(100).as('a').out().as('b').match(__.as('a').out().count().as('c'), __.or(__.as('a').out('K').as('b'), "
          "__.as('b').in().count().as('c').and().as('c').is(P.gt(1)))).select('b').values('name')",
          "Bob;Cid;"),
        S("g.V().match(__.as('a').out().as('b'), __.not(__.as('a').out('L').as('b'))).select('a', 'b').by('name')",
          "{a:Ann,b:Bob};{a:Bob,b:Cid};"),
        S("g.V().group().by(label()).count(local)", "3;"),
        /* a group() in the group() value traversal sees all traversers of the key including labels */
        S("g.V().hasLabel('P').values('name').as('n').constant('k').group().by().by(__.group().by(__.select('n'))"
          ".by(count()))",
          "{k:{Ann:1,Bob:1,Cid:1}};"),
        S("g.V().group('a').by('name').by().select('a').count(local)", "4;4;4;4;"),
        S("g.V(100).repeat(out('K').group('m').by('name').by(count())).times(1).cap('m')", "{Bob:1};"),
        S("g.V().choose(hasLabel('P'), values('name').groupCount('m'), values('name').groupCount('n')).cap('m')",
          "{Ann:1,Bob:1,Cid:1};"),
        /* a vertex property's label is its key */
        S("g.V().properties().groupCount().by(T.label)", "{age:3,name:4};"),
        S("g.V().group().by(label()).by(bothE().group().by(label()).by(values('w').sum()))",
          "{P:{K:4},P::Q:{K:2},Q:{}};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_math)
{
    static char long_math[2048];
    static const struct statement list[] = {
        S("g.V(100).values('name').toUpper()", "ANN;"),
        S("g.V(100).values('name').toLower()", "ann;"),
        S("g.V(100).values('name').substring(1, 3)", "nn;"),
        S("g.V(100).values('name').length()", "3;"),
        S("g.V(100).values('name').replace('A', 'Z')", "Znn;"),
        S("g.V(100).values('name').reverse()", "nnA;"),
        S("g.V(100).values('age').reverse()", "30;"),
        S("g.V(101).values('name').concat('x')", "Bobx;"),
        S("g.V(101).values('name').concat(null, 'x')", "Bobx;"),
        S("g.V(100).values('name').replace(null, 'Z')", "Ann;"),
        S("g.V(100).values('age').math('_ + 1')", "31.0;"),
        S("g.V(100).values('age').math('_ / 4')", "7.5;"),
        S("g.V().hasLabel('P').as('a').out('K').as('b').math('b - a').by('age')", "-5.0;10.0;"),
        S("g.V(100).id().math('_ + 1')", "101.0;"),
        S("g.withSideEffect('x', 100).V(100).values('age').math('_ + x')", "130.0;"),
        S("g.withSideEffect('a', 1, Operator.sum).inject(2, 3).aggregate('a').cap('a')", "6;"),
        S("g.withSideEffect('a', true, Operator.and).inject(false).aggregate('a').cap('a')", "f;"),
        S("g.withSideEffect('a', [1], Operator.addAll).inject(2).aggregate('a').cap('a')", "[1,2];"),
        S("g.withSideEffect('a', [1], Operator.assign).inject(2, 3).aggregate('a').cap('a')", "[2,3];"),
        S("g.V(100).bothE().sample(1).otherV().count()", "1;"),
        S("g.withSideEffect('a', {1}).inject(1, 2).aggregate('a').cap('a').unfold().count()", "2;"),
        S("g.withSideEffect('a', 5).inject(1).limit(0).aggregate('a').cap('a')", "5;"),
        S("g.V(100).math('_ + _').by('age')", "60.0;"),
        S("g.V().math('_ + _').by('age')", "50.0;60.0;70.0;"),
        S(long_math, "360.0;"),
    };
    /* expression size: 1,321 bytes (_ and 330 terms of " + 1") */
    size_t n = (size_t)snprintf(long_math, sizeof long_math, "g.V(100).values('age').math('_");
    for (uint32_t i = 0; i < 330; i++, n += 4) memcpy(long_math + n, " + 1", 4);
    memcpy(long_math + n, "')", 3);
    RUN(list);
}

/* GType tokens: an integer is an Int and a Long, and is a Byte or a Short only when asNumber made it one. BigInteger
 * and BigDecimal are decimals. */
CN_TEST(u_exec_lang_gremlin_types)
{
    static const struct statement list[] = {
        S("g.V().values('age').is(P.typeOf(GType.INT))", "25;30;35;"),
        S("g.V().values('age').is(P.typeOf(GType.LONG)).count()", "3;"),
        S("g.V().values('age').is(P.typeOf(GType.BYTE)).count()", "0;"),
        S("g.V().values('age').asNumber(GType.BYTE).is(P.typeOf(GType.BYTE)).is(lt(30))", "25;"),
        S("g.V().values('age').asNumber(GType.SHORT).is(P.typeOf(GType.INT)).count()", "0;"),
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
        S("g.inject('0x5').asNumber()", "5;"),
        S("g.inject(1596326400000).asDate().asNumber()", "1596326400000;"),
        E("g.inject(['a']).length()", CN_ERR_TYPE),
        S("g.V(100).properties().hasLabel(null).count()", "0;"),
        O("g.V(100).values('age').index().unfold().unfold()", "30;0;"),
        O("g.inject([9,7]).index().with(WithOptions.indexer, WithOptions.map).select(values)", "[9,7];"),
        S("g.V(100).project('a','b').by(values('age')).by(constant(5)).math('a / b')", "6.0;"),
        S("g.inject(1).constant(datetime('2023-08-08T00:00:30Z')).is(typeOf(GType.DATETIME)).asString()",
          "2023-08-08T00:00:30Z;"),
        S("g.inject(1).constant(UUID('f47af10b-58cc-4372-a567-0f02b2f3d479')).asString()",
          "f47af10b-58cc-4372-a567-0f02b2f3d479;"),
        S("g.inject(1, 2).constant(UUID()).dedup().is(typeOf(GType.UUID)).count()", "2;"),
        E("g.V().fail('msg')", CN_ERR_ARGUMENT),
        S("g.V().hasLabel('Z').fail()", ""),
        S("g.V().sample(2).count()", "2;"),
        // SeedStrategy draws as java.util.Random(999999) does: nextDouble 0.378, 0.794, 0.887, 0.617; nextInt(4) 1,
        // then nextInt(3) 2; nextInt(3) 2, then nextInt(2) 0.
        O("g.withStrategies(new SeedStrategy(seed: 999999)).V().order().by('name').coin(0.5).values('name')", "Ann;"),
        O("g.withStrategies(SeedStrategy(seed:99999)).inject(1,2,3,4).order().by(shuffle)", "4;1;2;3;"),
        O("g.withStrategies(SeedStrategy(seed:99999)).inject(3,1,3,2).dedup().fold()", "[3,1,2];"),
        O("g.withStrategies(new SeedStrategy(seed: 999999)).V().values('name').order().fold().sample(local, 2)",
          "[Bob,Dan];"),
        O("g.withStrategies(new SeedStrategy(seed: 999999)).V().values('age').order().fold().sample(local, 2)",
          "[35,25];"),
        // SampleGlobalStep's passes: nextDouble 0.378 > 1/3 and 0.794 > 1/2 and 0.887 <= 1 takes 35; then nextDouble
        // 0.617 > 1/3 and nextDouble <= 1/2 takes 30.
        O("g.withStrategies(new SeedStrategy(seed: 999999)).V().values('age').order().sample(2)", "35;30;"),
        // the stream continues from key to key in the order that java.util.HashMap orders its buckets: p (bucket 0),
        // then a (bucket 1)
        S("g.withStrategies(new SeedStrategy(seed: 999999)).inject('pb','ab','pa','aa').group().by(substring(0, 1))"
          ".by(order().sample(1).fold())",
          "{a:[ab],p:[pa]};"),
        S("g.V().sample(10).count()", "4;"),
        S("g.V().sample(0).count()", "0;"),
        S("g.V().values('name').sample(3).dedup().count()", "3;"),
        S("g.E().sample(1).by('w').label()", "K;"),
        S("g.V().sample(1).by('nope').count()", "0;"),
        /* No more traversers than asked for all pass whatever their weight; a weight of 0 comes last. */
        S("g.V().sample(10).by(constant(0)).count()", "4;"),
        S("g.V().sample(10).by(constant(null)).count()", "4;"),
        S("g.V().sample(2).by(constant(0)).count()", "2;"),
        S("g.withStrategies(new SeedStrategy(seed: 999999)).V().sample(2).by(constant(0)).count()", "2;"),
        E("g.V().sample(1).by(constant(null))", CN_ERR_TYPE),
        S("g.V().values('age').fold(0, Operator.sum)", "90;"),
        S("g.V().values('age').fold(1, mult)", "26250;"),
        S("g.inject(['a':1],['b':2],['b':4]).fold([:], Operator.addAll)", "{a:1,b:4};"),
        S("g.inject([1,2],[3]).fold([0], addAll)", "[0,1,2,3];"),
        S("g.V().has('age').format('%{name} is %{age}')", "Ann is 30;Bob is 25;Cid is 35;"),
        S("g.V().format('%{_} is %{_}').by(values('name')).by(values('age'))", "Ann is 30;Bob is 25;Cid is 35;"),
        S("g.V().project('a','b').by(values('name')).by(bothE().count()).format('%{a}:%{b}')",
          "Ann:2;Bob:2;Cid:2;Dan:0;"),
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
        O("g.inject(3,1,2).fold().order(local)", "[1,2,3];"),
        S("g.inject('  ').lTrim()", ";"),
        S("g.inject('a b  c').split(null).unfold()", "a;b;c;"),
        S("g.inject(1, 2).asString(local)", "1;2;"),
        S("g.inject(2.5M).asNumber().is(gt(2)).count()", "1;"),
        E("g.inject([1]).asNumber()", CN_ERR_TYPE),
        E("g.inject('x').asNumber()", CN_ERR_ARGUMENT),
        E("g.inject([1,null]).asString(local)", CN_ERR_ARGUMENT),
        E("g.inject(null).asString()", CN_ERR_ARGUMENT),
        E("g.inject('hello').asBool()", CN_ERR_ARGUMENT),
        S("g.E(500).asString()", "e[500][100-K->101];"),
        S("g.V(100).valueMap('name').asString()", "{name=[Ann]};"),
        S("g.inject([1, [2, ['a':[3, 4], 'b':[]]], []]).asString()", "[1, [2, {a=[3, 4], b=[]}], []];"),
        S("g.inject(['a':1,'b':2]).merge(['b':3,'c':4])", "{a:1,b:3,c:4};"),
        S("g.inject([1,2]).merge([2,3]).unfold().fold().order(local)", "[1,2,3];"),
        S("g.call().count()", "0;"),
        S("g.call('--list').with('service', __.constant('no.such')).count()", "0;"),
        S("g.inject(1).call('--list', ['service': 'no.such']).count()", "0;"),
        S("g.inject(1).call('--list', __.project('service').by(__.constant('no.such'))).count()", "0;"),
        S("g.inject(1).call('--list', ['x': 'y'], __.project('service').by(__.constant('no.such'))).count()", "0;"),
        E("g.call('--list', 'x')", CN_ERR_SYNTAX),
        E("g.call('--list', ['x': 'y'], 'z')", CN_ERR_SYNTAX),
        E("g.call('no.such')", CN_ERR_SEMANTIC),
    };
    RUN(list);
}

/* The children of union(), choose() and branch() run over all traversers together when one of them keeps state across
 * traversers. */
CN_TEST(u_exec_lang_gremlin_strategy)
{
    static const struct statement list[] = {
        S("g.withStrategies(SubgraphStrategy(vertices: __.has('name', within('Ann', 'Bob')))).V().values('name')",
          "Ann;Bob;"),
        S("g.withStrategies(SubgraphStrategy(vertices: __.has('name', within('Ann', 'Bob')))).V().out().values('name')",
          "Bob;"),
        S("g.withStrategies(SubgraphStrategy(edges: __.hasLabel('L'))).E().label()", "L;"),
        S("g.withStrategies(SubgraphStrategy(edges: __.hasLabel('L'))).V().has('name', 'Ann').out().values('name')",
          "Cid;"),
        S("g.withStrategies(SubgraphStrategy(vertices: __.has('name', within('Ann', 'Cid')))).E().label()", "L;"),
        S("g.withStrategies(PartitionStrategy(partitionKey: 'p', writePartition: 'a', readPartitions: ['a']))"
          ".V().count()",
          "0;"),
        S("g.withStrategies(PartitionStrategy(partitionKey: 'p', writePartition: 'a', readPartitions: ['a']))"
          ".addV('Z').values('p')",
          "a;"),
        S("g.withStrategies(ConnectiveStrategy).V().has('name', 'Ann').or()"
          ".where(out('K').has('name', 'Bob')).values('name')",
          "n100;"),
        E("g.withStrategies(ReservedKeysVerificationStrategy(throwException: true)).addV('Z').property('id', 1)",
          CN_ERR_ARGUMENT),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_together)
{
    static const struct statement list[] = {
        S("g.V().union(outE().count(), inE().count())", "3;3;"),
        S("g.V().union(out().limit(1), in().limit(1)).values('name')", "Ann;Bob;"),
        S("g.V().local(union(outE().count()))", "0;0;1;2;"),
        S("g.V().union(out(), in()).values('name')", "Ann;Ann;Bob;Bob;Cid;Cid;"),
        S("g.V().union(count(), constant(0))", "0;0;0;0;4;"),
        S("g.V().hasLabel('Z').union(count())", ""),
        S("g.inject(1, 2).union(union(union(fold()), identity()), identity())", "1;1;2;2;[1,2];"),
        S("g.inject(1, 2).union(aggregate('a').aggregate('b').aggregate('c'), identity()).cap('b').count(local)", "2;"),
        S("g.V().choose(has('age'), values('age').sum(), constant(0))", "0;90;"),
        S("g.V().branch(identity()).option(hasLabel('Q'), values('name').order().fold()).option(P.neq(1), "
          "bothE().count())",
          "6;[Cid,Dan];"),
        S("g.V().branch(label()).option('P', values('age').sum()).option(none, values('name'))", "55;Cid;Dan;"),
        S("g.V().as('a').union(out().limit(2)).select('a').values('name')", "Ann;Ann;"),
        /* an option that no traverser reaches emits no row, even a reducing one */
        S("g.inject(1).choose(__.is(1), __.constant(10).fold(), __.constant(5).fold())", "[10];"),
        S("g.inject(1, 2).choose(__.is(1), __.constant(10).fold(), __.constant(5).fold())", "[10];[5];"),
        S("g.V().hasLabel('P').map(choose(values('age')).option(between(26, 30), values('name').fold())"
          ".option(Pick.none, values('name').fold()))",
          "[Ann];[Bob];[Cid];"),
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
        S("g.V(100).properties('nick').drop().iterate()", ""),
        S("g.V(100).values('nick')", ""),
        /* the second mergeV finds the Gus that the first one created. Ann matches, so onMatch sets her age */
        S("g.mergeV([name: 'Gus']).values('name')", "Gus;"),
        S("g.mergeV([name: 'Gus']).values('name')", "Gus;"),
        S("g.V().has('name', 'Gus').count()", "1;"),
        S("g.mergeV([name: 'Ann']).option(Merge.onMatch, [age: 31]).values('age')", "31;"),
        S("g.V(100).addE('M').to(V(103)).property('w', 9).values('w')", "9;"),
        S("g.V(101).drop().iterate()", ""),
        S("g.E().count()", "2;"),
        E("g.mergeV([name: 'Ann']).option(Merge.onCreate, [age: 1]).option(Merge.onCreate, [age: 2])", CN_ERR_SEMANTIC),
        S("g.mergeV([(T.label): 'Q', name: 'Zed']).label()", "Q;"),
        S("g.mergeE([(T.label): 'L', (Direction.OUT): 100, (Direction.IN): 103]).label()", "L;"),
        S("g.mergeE([(T.label): 'L', (Direction.OUT): 100, (Direction.IN): 103]).label()", "L;"),
        S("g.E().count()", "3;"),
        S("g.mergeE([(T.label): 'L'])", "r502;r504;"), /* a match needs no endpoints */
        E("g.mergeE([(T.label): 'X'])", CN_ERR_ARGUMENT),
        /* a string key in the hidden namespace is refused, and T.id is not such a key */
        E("g.mergeV(['~id': '1'])", CN_ERR_ARGUMENT),
        E("g.mergeV([name: 'Ann']).option(Merge.onCreate, ['~label': 'Q'])", CN_ERR_ARGUMENT),
        /* label in hidden namespace: refused */
        E("g.mergeV([(T.label): '~vertex'])", CN_ERR_ARGUMENT),
        /* a constant onMatch with a token key is refused even when the Merge creates */
        E("g.mergeV([name: 'Nobody']).option(Merge.onMatch, [(T.label): 'Q'])", CN_ERR_ARGUMENT),
        /* a constant onCreate overriding the search is refused, even if the Merge matches Zed */
        E("g.mergeV([(T.label): 'Q', name: 'Zed']).option(Merge.onCreate, [(T.label): 'R'])", CN_ERR_ARGUMENT),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_add)
{
    static const struct statement list[] = {
        /* property(T.label, v) after addV() names the label of the new vertex, and a label that comes from a traversal
         * is written per row */
        S("g.addV().property(T.label, 'Q').label()", "Q;"),
        S("g.addV(V(100).values('name')).label()", "Ann;"),
        /* a property key from a traversal, and a value read from the traverser that addV was given */
        S("g.withSideEffect('a', 'nick').addV('Z').property(select('a'), 'v').values('nick')", "v;"),
        S("g.inject(5).addV('Z').property('p', identity()).values('p')", "5;"),
        S("g.addV('Y').property('k',null).has('k',null).count()", "1;"),
        /* A property stored as null is a value of by(), one that is not there is nothing. */
        S("g.V().hasLabel('Y').order().by('k').count()", "1;"),
        S("g.V().hasLabel('Y').order().by('nope').count()", "0;"),
        S("g.V().hasLabel('Y').project('a', 'b').by('k').by('nope')", "{a:-};"),
        S("g.V().hasLabel('Y').groupCount().by('k').select(values).unfold()", "1;"),
        S("g.V().hasLabel('Y').group().by(T.label).by('k')", "{Y:[-]};"),
        S("g.V().hasLabel('Y').group().by(T.label).by(values('k').fold())", "{Y:[-]};"),
        S("g.V().hasLabel('Y').group().by(T.label).by(values('nope').fold())", "{Y:[]};"),
        S("g.V().hasLabel('Y').fold().order(local).by('k').count(local)", "1;"),
        S("g.V().hasLabel('Y').path().by('k').count()", "1;"),
        S("g.with('gremlin.tinkergraph.allowNullPropertyValues',false).addV('Y').property('k',null).hasNot('k').count("
          ")",
          "1;"),
        /* Set cardinality keeps a value once. */
        S("g.addV('Y').property(set, null).count()", "1;"),
        S("g.addV('Y').property(set, 'k', 'v').property(set, 'k', 'v').values('k')", "v;"),
        /* to(direction, labels) walks out or in. The addE() modulator to(vertex) is a different step */
        S("g.V(100).to(Direction.OUT, 'K').values('name')", "Bob;"),
        S("g.V(100).to(Direction.IN).count()", "0;"),
        /* a self-loop is found from both of its ends, as bothE() counts it */
        S("g.addV('L2').as('s').addE('X').from('s').to('s').iterate()", ""),
        S("g.V().hasLabel('L2').bothE().count()", "2;"),
        /* a relationship type from a traversal, and a side-effect end named by its label */
        S("g.V(100).addE(V(101).label()).to(V(103)).label()", "P;"),
        S("g.withSideEffect('b', 101).V(100).addE('K').to('b').count()", "1;"),
        E("g.V(100).addE('M').to(V(101).outE())", CN_ERR_ARGUMENT),
        /* an infix or() joins the steps around it. Without ConnectiveStrategy it is a filter over no traversal */
        S("g.V(100).has('name', 'Zed').or().has('name', 'Ann')", "n100;"),
        S("g.withoutStrategies(ConnectiveStrategy).V(100).has('name', 'Ann').or().has('name', 'Ann').count()", "0;"),
        /* from() and to() after property() still modulate addE */
        S("g.V(100).as('a').V(103).addE('N').property('w', 1).from('a').outV().values('name')", "Ann;"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_gremlin_user_ids)
{
    static const struct statement list[] = {
        /* a user-provided id is the id of the element; "7" names the long 7, like TinkerGraph */
        S("g.addV('U').property(T.id, 7).property('name', 'Uma').id()", "7;"),
        S("g.V(7).values('name')", "Uma;"),
        S("g.V('7').values('name')", "Uma;"),
        S("g.V().hasId('7').values('name')", "Uma;"),
        S("g.V().has(T.id, within(7, 8)).values('name')", "Uma;"),
        S("g.V(7).valueMap()", "{name:[Uma]};"),
        S("g.V(7).asString()", "v[7];"),
        E("g.addV('U').property(T.id, 7)", CN_ERR_CONSTRAINT),
        /* a mergeE end and a mergeV match on the user id, and the new vertex keeps the id that it was given */
        S("g.mergeE([(T.label): 'W', (Direction.OUT): 7, (Direction.IN): 100]).outV().values('name')", "Uma;"),
        S("g.mergeV([(T.id): 9, name: 'Ida']).id()", "9;"),
        S("g.mergeV([(T.id): 9]).values('name')", "Ida;"),
        /* an onMatch traversal starts from the matched element and runs only on a match */
        S("g.mergeV([name: 'Uma']).option(Merge.onMatch, sideEffect(property('seen', 1)).constant([:])).values('seen')",
          "1;"),
        S("g.mergeV([name: 'New']).option(Merge.onMatch, sideEffect(property('seen', 1)).constant([:])).values('seen')",
          ""),
        S("g.mergeV([name: 'Uma']).option(Merge.onMatch, values('seen').project('seen2')).values('seen2')", "1;"),
        /* the second traverser matches what the first one created */
        S("g.inject([name: 'Two'], [name: 'Two']).mergeV().option(Merge.onMatch, sideEffect(property('hit', 1))"
          ".constant([:])).iterate()",
          ""),
        S("g.V().has('name', 'Two').values('hit')", "1;"),
        /* each traverser's onMatch reads the result written by the earlier traverser's onMatch */
        S("g.inject([name: 'Two'], [name: 'Two'], [name: 'Two']).mergeV().option(Merge.onMatch, "
          "project('hit').by(V().has('name', 'Two').values('hit').math('_ + 1'))).iterate()",
          ""),
        S("g.V().has('name', 'Two').values('hit')", "4.0;"),
        /* an element without a user id keeps the id that the store gave it */
        S("g.V(100).id()", "100;"),
    };
    RUN(list);
}
