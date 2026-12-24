/* u_gremlin_union_order: every step of the Gremlin section lowers to its plan shape, functions and aggregates through
 * registry entries (stand-ins until exec registers them); union() keeps branch order; refused steps are named.
 * u_gremlin_refusals: only what the section excludes is refused, by name.
 * u_gremlin_frontend_compile: the core driver finds the front end and compiles through it over several turns.
 * u_gremlin_bound_graph: every scan, expand and write of a lowered traversal carries the statement's graph.
 * u_gremlin_has_semantics: has(key, P), has(T.label, P) and choose(test, a, b) lower to the plan shapes they need.
 * u_gremlin_math_long: a math() expression of 100,000 bytes naming a 100,000-byte step label, and one of 20 variables,
 * lower to plans that validate.
 * u_gremlin_repeat_times: times() before repeat() sets the Repeat's flag to test the bound before each pass.
 * u_gremlin_branch_columns: branches of and, or, coalesce, optional and option() place their Expands past the columns
 * the Apply passes, and a Join's right Scan numbers its own row from 0.
 * u_gremlin_param_names: labels and keys given as parameters or null.
 * u_gremlin_big_literals: BigInteger and BigDecimal literals as decimals. */
#include "gremlin_test.h"

/* Whether text's plan, once validated, has the shape want. stand_ins counts the registry entries that were stood in
 * for. */
static bool shape_is(struct plan_test *test, struct exec_funcs *funcs, const char *text, const char *want,
                     uint32_t *stand_ins)
{
    struct gremlin_state state;
    uint32_t stubs = 0;
    cn_status status = gremlin_test_lower_stubbed(test, funcs, text, &state, &stubs);
    *stand_ins += stubs;
    if (status != CN_OK) {
        printf("  %s: status %u %s\n", text, status, test->base.error.message);
        return false;
    }
    struct base_error error;
    if (plan_place_eager(&test->arena, state.plan) != CN_OK ||
        lang_columns(&test->arena, &test->base.ctx, state.plan) != CN_OK ||
        plan_validate(&test->arena, state.plan, &error) != CN_OK) {
        printf("  %s: invalid plan: %s\n", text, error.message);
        return false;
    }
    bool ok = plan_test_shape_is(test, state.plan, want);
    if (!ok) printf("  for %s\n", text);
    return ok;
}

static void union_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const struct {
        const char *text;
        const char *shape;
    } cases[] = {
#include "lower_cases.inc"
    };
    uint32_t stand_ins = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (!shape_is(test, funcs, cases[i].text, cases[i].shape, &stand_ins)) *failed = 1; // every case reports
    printf("  %u Gremlin registry functions stood in for until exec registers them\n", stand_ins);
    // The Union keeps branch order.
    struct gremlin_state state;
    uint32_t stubs = 0;
    CN_CHECK(gremlin_test_lower_stubbed(test, funcs, "g.V().union(out(), in(), both())", &state, &stubs) == CN_OK);
    struct plan_node *result = nullptr, *apply = nullptr, *uni = nullptr;
    plan_ref apply_ref = 0, union_ref = 0;
    CN_CHECK(plan_node_pin(&test->arena, state.plan, &result) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, result->children, 0, &apply_ref) == CN_OK);
    plan_node_unpin(&test->arena, state.plan);
    CN_CHECK(plan_node_pin(&test->arena, apply_ref, &apply) == CN_OK);
    CN_CHECK(apply->op == PLAN_OP_APPLY && apply->join_kind == PLAN_JOIN_INNER);
    CN_CHECK(plan_list_get(&test->arena, apply->children, 1, &union_ref) == CN_OK);
    plan_node_unpin(&test->arena, apply_ref);
    CN_CHECK(plan_node_pin(&test->arena, union_ref, &uni) == CN_OK);
    CN_CHECK(uni->op == PLAN_OP_UNION && uni->child_count == 3 && (uni->flags & PLAN_NODE_ORDERED_BRANCHES));
    plan_node_unpin(&test->arena, union_ref);
    // mergeV's pattern is a list of one node item, like that of openCypher's MERGE.
    CN_CHECK(gremlin_test_lower_stubbed(test, funcs, "g.mergeV([name: 'marko'])", &state, &stubs) == CN_OK);
    struct plan_node *node = nullptr;
    plan_ref merge_ref = 0, item_ref = 0;
    uint64_t items = 0;
    CN_CHECK(plan_node_pin(&test->arena, state.plan, &result) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, result->children, 0, &apply_ref) == CN_OK);
    plan_node_unpin(&test->arena, state.plan);
    CN_CHECK(plan_node_pin(&test->arena, apply_ref, &node) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, node->children, 1, &merge_ref) == CN_OK);
    plan_node_unpin(&test->arena, apply_ref);
    CN_CHECK(plan_node_pin(&test->arena, merge_ref, &node) == CN_OK);
    CN_CHECK(node->op == PLAN_OP_MERGE);
    plan_ref params = node->params;
    plan_node_unpin(&test->arena, merge_ref);
    struct plan_merge *merge = nullptr;
    CN_CHECK(plan_arena_pin(&test->arena, params, (void **)&merge) == CN_OK);
    plan_ref pattern = merge->pattern;
    plan_arena_unpin(&test->arena, params);
    CN_CHECK(plan_list_count(&test->arena, pattern, &items) == CN_OK && items == 1);
    CN_CHECK(plan_list_get(&test->arena, pattern, 0, &item_ref) == CN_OK);
    struct plan_create_item *item = nullptr;
    CN_CHECK(plan_arena_pin(&test->arena, item_ref, (void **)&item) == CN_OK);
    CN_CHECK(item->element == PLAN_ELEMENT_NODE);
    plan_arena_unpin(&test->arena, item_ref);
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_union_order)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, union_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static void refusals_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct gremlin_state state;
    static const struct {
        const char *text;
        cn_status code;
        const char *want;
    } cases[] = {
        {"g.V().pageRank()", CN_ERR_UNSUPPORTED, "pageRank() needs a GraphComputer"},
        {"g.V().peerPressure()", CN_ERR_UNSUPPORTED, "peerPressure() needs a GraphComputer"},
        {"g.V().connectedComponent()", CN_ERR_UNSUPPORTED, "connectedComponent() needs a GraphComputer"},
        {"g.V().shortestPath()", CN_ERR_UNSUPPORTED, "shortestPath() needs a GraphComputer"},
        {"g.io('data.json').read()", CN_ERR_NOT_ALLOWED, "io() reads and writes files"},
        {"g.tx().commit()", CN_ERR_UNSUPPORTED, "tx() does not return traversal results"},
        {"g.V().barrier(-1)", CN_ERR_ARGUMENT, "barrier size must be positive"},
        {"g.V().barrier(0)", CN_ERR_ARGUMENT, "barrier size must be positive"},
        {"g.call('tinker.search')", CN_ERR_SEMANTIC, "call() names no procedure with these parameters"},
        {"g.inject(1).is(out())", CN_ERR_UNSUPPORTED, "out() is not a predicate here"},
        {"g.V().is(aggregate('x'))", CN_ERR_UNSUPPORTED, "aggregate() is not a predicate here"},
        {"g.V().where(is(constant(1)))", CN_ERR_UNSUPPORTED, "constant() is not a predicate here"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        cn_status status = gremlin_test_run(test, cases[i].text, true, &state);
        bool ok = status == cases[i].code && strstr(test->base.error.message, cases[i].want) != nullptr;
        if (!ok) printf("  %s: status %u '%s'\n", cases[i].text, status, test->base.error.message);
        CN_CHECK(ok);
    }
    // A step whose registry function is missing names the function, until exec registers it.
    cn_status status = gremlin_test_run(test, "g.V().count()", true, &state);
    CN_CHECK(status == CN_ERR_UNSUPPORTED || status == CN_OK);
    if (status != CN_OK) CN_CHECK(strstr(test->base.error.message, "registry function count") != nullptr);
}

CN_TEST(u_gremlin_refusals)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, refusals_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* Compiles text through the core driver in its own turns, which *turns counts. */
static cn_status compile_text(struct plan_test *test, const char *text, plan_ref *root, uint32_t *turns)
{
    static struct lang_compile compile; // holds the scanner and parser, larger than a test frame may be
    struct exec_funcs *funcs = nullptr;
    CN_TRY(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account));
    struct exec_ctx ctx = {.run = test->base.ctx, .arena = &test->arena, .funcs = funcs};
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    cn_status status = lang_compile_open(&compile, &ctx, CN_LANG_GREMLIN, &src, nullptr);
    bool done = false;
    *turns = 0;
    while (status == CN_OK && !done) {
        status = lang_compile_step(&compile, &done);
        (*turns)++;
    }
    *root = lang_compile_result(&compile);
    lang_compile_close(&compile);
    exec_funcs_close(funcs);
    return status;
}

static void frontend_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    CN_CHECK(lang_frontend_find(CN_LANG_GREMLIN) == &lang_gremlin_frontend);
    plan_ref root = 0;
    uint32_t turns = 0;
    CN_CHECK(compile_text(test, "g.V().out('knows').values('name')", &root, &turns) == CN_OK);
    CN_CHECK(plan_test_shape_is(test, root, "0Result 1Unwind 2Expand 3Scan"));
    static char long_text[64 * 1024];
    size_t n = (size_t)snprintf(long_text, sizeof long_text, "g.V()");
    for (uint32_t i = 0; i < 3000; i++) n += (size_t)snprintf(long_text + n, sizeof long_text - n, ".out()");
    CN_CHECK(compile_text(test, long_text, &root, &turns) == CN_OK);
    CN_CHECK(root != 0 && turns > 1);
    CN_CHECK(compile_text(test, "g.V().pageRank()", &root, &turns) == CN_ERR_UNSUPPORTED && root == 0);
}

CN_TEST(u_gremlin_frontend_compile)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, frontend_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* Whether a record of op carries a graph and, if so, its value in *graph. */
static bool record_graph(uint16_t op, const void *record, uint64_t *graph)
{
    switch (op) {
    case PLAN_OP_SCAN: *graph = ((const struct plan_scan *)record)->graph; return true;
    case PLAN_OP_EXPAND: *graph = ((const struct plan_expand *)record)->graph; return true;
    case PLAN_OP_CREATE:
    case PLAN_OP_SET_PROPERTY: *graph = ((const struct plan_writes *)record)->graph; return true;
    case PLAN_OP_DELETE: *graph = ((const struct plan_delete *)record)->graph; return true;
    case PLAN_OP_MERGE: *graph = ((const struct plan_merge *)record)->graph; return true;
    default: return false;
    }
}

/* Counts the records under ref that carry a graph in *records; false when one of them holds another graph. */
static bool graphs_are(struct plan_test *test, plan_ref ref, uint64_t graph, uint32_t *records)
{
    struct plan_node *node = nullptr;
    if (plan_node_pin(&test->arena, ref, &node) != CN_OK) return false;
    uint16_t op = node->op;
    plan_ref params = node->params, children = node->children;
    plan_node_unpin(&test->arena, ref);
    if (params != 0) {
        void *record = nullptr;
        uint64_t got = 0;
        if (plan_arena_pin(&test->arena, params, &record) != CN_OK) return false;
        bool carries = record_graph(op, record, &got);
        plan_arena_unpin(&test->arena, params);
        if (carries) {
            (*records)++;
            if (got != graph) return false;
        }
    }
    uint64_t count = 0;
    if (children != 0 && plan_list_count(&test->arena, children, &count) != CN_OK) return false;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref child = 0;
        if (plan_list_get(&test->arena, children, i, &child) != CN_OK) return false;
        if (!graphs_are(test, child, graph, records)) return false;
    }
    return true;
}

static void bound_graph_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const char *const statements[] = {"g.V()", "g.E()", "g.V().out()", "g.addV('X')",
                                             "g.V(1).addE('Y').to(V(2))"};
    for (size_t i = 0; i < sizeof statements / sizeof statements[0]; i++) {
        struct gremlin_state state;
        uint32_t stubs = 0;
        CN_CHECK(gremlin_test_lower_stubbed(test, funcs, statements[i], &state, &stubs) == CN_OK);
        uint32_t records = 0;
        CN_CHECK(graphs_are(test, state.plan, GREMLIN_TEST_GRAPH, &records));
        CN_CHECK(records > 0);
    }
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_bound_graph)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, bound_graph_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static void has_semantics_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const struct {
        const char *text;
        const char *shape;
    } cases[] = {
        {"g.V().has('age', P.neq(25))", "0Result 1Filter 2Scan"},
        {"g.V().has(T.label, P.within('Q', 'X'))", "0Result 1Filter 2Scan"},
        {"g.V().hasLabel(P.eq('Q'))", "0Result 1Filter 2Scan"},
        {"g.V().choose(hasLabel('Q'), values('name'), values('age'))",
         "0Result 1Apply 2Apply 3Scan 3Project 4Filter 5Argument 2Union 3Project 4Unwind 5Filter 6Argument "
         "3Project 4Unwind 5Filter 6Argument"},
        {"g.V().choose(values('age').is(gt(26)), values('name'), values('age'))",
         "0Result 1Apply 2Apply 3Scan 3Project 4Filter 5Unwind 6Argument 2Union 3Project 4Unwind 5Filter "
         "6Argument 3Project 4Unwind 5Filter 6Argument"},
        {"g.V().choose(hasLabel('Q'), values('name'))",
         "0Result 1Apply 2Apply 3Scan 3Project 4Filter 5Argument 2Union 3Project 4Unwind 5Filter 6Argument "
         "3Project 4Filter 5Argument"},
    };
    uint32_t stand_ins = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (!shape_is(test, funcs, cases[i].text, cases[i].shape, &stand_ins)) *failed = 1; // every case reports
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_has_semantics)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, has_semantics_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
static cn_status list_holds(struct plan_arena *arena, plan_ref list, uint64_t value, bool *out)
{
    uint64_t n = 0;
    *out = false;
    if (list == 0) return CN_OK;
    CN_TRY(plan_list_count(arena, list, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref item = 0;
        CN_TRY(plan_list_get(arena, list, i, &item));
        if (item == value) *out = true;
    }
    return CN_OK;
}

/* An Expand below an Apply writes its columns past the Apply's arguments. */
static cn_status clash_below(struct plan_arena *arena, plan_ref ref, plan_ref args, bool *out)
{
    struct plan_node *node = nullptr;
    *out = false;
    CN_TRY(plan_node_pin(arena, ref, &node));
    uint16_t op = node->op;
    uint32_t n = node->child_count;
    plan_ref children = node->children, params = node->params;
    plan_node_unpin(arena, ref);
    if (op == PLAN_OP_EXPAND) {
        struct plan_expand *expand = nullptr;
        CN_TRY(plan_arena_pin(arena, params, (void **)&expand));
        uint32_t rel = expand->rel_col, to = expand->to_col;
        plan_arena_unpin(arena, params);
        bool in_rel = false, in_to = false;
        CN_TRY(list_holds(arena, args, rel, &in_rel));
        CN_TRY(list_holds(arena, args, to, &in_to));
        if (in_rel || in_to) {
            *out = true;
            return CN_OK;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        plan_ref child = 0;
        CN_TRY(plan_list_get(arena, children, i, &child));
        CN_TRY(clash_below(arena, child, args, out));
        if (*out) return CN_OK;
    }
    return CN_OK;
}

/* Below an Apply, the Expands of the inner side avoid its arguments. The right Scan of a Join numbers its own row from
 * 0. */
static cn_status clash_any(struct plan_arena *arena, plan_ref ref, bool *out)
{
    struct plan_node *node = nullptr;
    *out = false;
    CN_TRY(plan_node_pin(arena, ref, &node));
    uint16_t op = node->op;
    uint32_t n = node->child_count;
    plan_ref children = node->children, params = node->params;
    plan_node_unpin(arena, ref);
    if (op == PLAN_OP_APPLY) {
        struct plan_apply *apply = nullptr;
        CN_TRY(plan_arena_pin(arena, params, (void **)&apply));
        plan_ref args = apply->arguments;
        plan_arena_unpin(arena, params);
        plan_ref inner = 0;
        CN_TRY(plan_list_get(arena, children, 1, &inner));
        CN_TRY(clash_below(arena, inner, args, out));
        if (*out) return CN_OK;
    }
    if (op == PLAN_OP_JOIN) {
        plan_ref inner = 0;
        struct plan_node *right = nullptr;
        CN_TRY(plan_list_get(arena, children, 1, &inner));
        CN_TRY(plan_node_pin(arena, inner, &right));
        uint16_t right_op = right->op;
        plan_ref right_params = right->params;
        plan_node_unpin(arena, inner);
        if (right_op == PLAN_OP_SCAN) {
            struct plan_scan *scan = nullptr;
            CN_TRY(plan_arena_pin(arena, right_params, (void **)&scan));
            *out = scan->out_col != 0;
            plan_arena_unpin(arena, right_params);
            if (*out) return CN_OK;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        plan_ref child = 0;
        CN_TRY(plan_list_get(arena, children, i, &child));
        CN_TRY(clash_any(arena, child, out));
        if (*out) return CN_OK;
    }
    return CN_OK;
}

static void branch_columns_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const struct {
        const char *text;
        const char *shape;
    } cases[] = {
        {"g.V().and(out('K'), in('K'))",
         "0Result 1Filter 2Apply 3Apply 4Scan 4Project 5Expand 6Argument 3Project 4Expand 5Argument"},
        {"g.V().or(out('L'), in('L'))",
         "0Result 1Filter 2Apply 3Apply 4Scan 4Project 5Expand 6Argument 3Project 4Expand 5Argument"},
        {"g.V(101).coalesce(out('L'), out('K'))",
         "0Result 1Apply 2Apply 3Filter 4Scan 3Project 4Expand 5Argument 2Union 3Project 4Expand 5Argument 3Project "
         "4Expand 5Filter 6Argument"},
        {"g.V().coalesce(out('K'), out('L'))",
         "0Result 1Apply 2Apply 3Scan 3Project 4Expand 5Argument 2Union 3Project 4Expand 5Argument 3Project 4Expand "
         "5Filter 6Argument"},
        {"g.V(101).choose(values('age')).option(25, out('K')).option(Pick.none, in('K'))",
         "0Result 1Apply 2Apply 3Filter 4Scan 3Limit 4Union 5Project 6Unwind 7Argument 5Values 2Union "
         "3Project 4Expand 5Filter 6Argument 3Project 4Expand 5Filter 6Argument 3Project 4Filter 5Argument"},
        {"g.V(100).optional(out('K'))", "0Result 1Project 2Apply 3Filter 4Scan 3Project 4Expand 5Argument"},
        {"g.V(103).optional(out())", "0Result 1Project 2Apply 3Filter 4Scan 3Project 4Expand 5Argument"},
        {"g.V().optional(out('L')).count()", "0Result 1Aggregate 2Project 3Apply 4Scan 4Project 5Expand 6Argument"},
        {"g.V().V()", "0Result 1Join 2Scan 2Scan"},
        {"g.V(100).addE('M').to(V(103)).property('w', 9).values('w')",
         "0Result 1Unwind 2SetProperty 3Create 4Project 5Apply 6Filter 7Scan 6Limit 7Union 8Project 9Filter "
         "10Join 11Argument 11Scan 8Values"},
        {"g.V().values('age').choose(gt(26), constant('old'), constant('young'))",
         "0Result 1Apply 2Project 3Unwind 4Scan 2Union 3Project 4Project 5Filter 6Argument 3Project 4Project "
         "5Filter 6Argument"},
    };
    uint32_t stand_ins = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct gremlin_state state;
        uint32_t stubs = 0;
        cn_status status = gremlin_test_lower_stubbed(test, funcs, cases[i].text, &state, &stubs);
        if (status != CN_OK) {
            printf("  %s: status %u %s\n", cases[i].text, status, test->base.error.message);
            *failed = 1;
            continue;
        }
        if (!shape_is(test, funcs, cases[i].text, cases[i].shape, &stand_ins)) *failed = 1; // every case reports
        bool clash = false;
        if (clash_any(&test->arena, state.plan, &clash) != CN_OK || clash) {
            printf("  %s: a column is numbered twice or a join side is not numbered from 0\n", cases[i].text);
            *failed = 1;
        }
    }
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_branch_columns)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, branch_columns_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static void math_long_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    enum : size_t { LABEL = 100000 };
    static char text[2 * LABEL + 1024];
    for (uint32_t round = 0; round < 2; round++) {
        size_t n = 0;
        if (round == 0) {
            // The expression is a temp large value, and its one variable is the long label.
            n = (size_t)snprintf(text, sizeof text, "g.V().as('");
            memset(text + n, 'k', LABEL);
            n += LABEL;
            n += (size_t)snprintf(text + n, sizeof text - n, "').values('age').math('");
            memset(text + n, 'k', LABEL);
            n += LABEL;
            (void)snprintf(text + n, sizeof text - n, " * _').by('age')");
        } else {
            n = (size_t)snprintf(text, sizeof text, "g.V()");
            for (uint32_t i = 0; i < 20; i++) n += (size_t)snprintf(text + n, sizeof text - n, ".as('v%u')", i);
            n += (size_t)snprintf(text + n, sizeof text - n, ".values('age').math('v0");
            for (uint32_t i = 1; i < 20; i++) n += (size_t)snprintf(text + n, sizeof text - n, " + v%u", i);
            (void)snprintf(text + n, sizeof text - n, "').by('age')");
        }
        struct gremlin_state state;
        uint32_t stubs = 0;
        struct base_error error;
        CN_CHECK(exec_lobs_open(&gremlin_test_lobs, &test->base.ctx) == CN_OK);
        CN_CHECK(gremlin_test_lower_stubbed(test, funcs, text, &state, &stubs) == CN_OK);
        CN_CHECK(plan_place_eager(&test->arena, state.plan) == CN_OK);
        CN_CHECK(lang_columns(&test->arena, &test->base.ctx, state.plan) == CN_OK);
        CN_CHECK(plan_validate(&test->arena, state.plan, &error) == CN_OK);
        exec_lobs_close(gremlin_test_lobs);
        gremlin_test_lobs = nullptr;
    }
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_math_long)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, math_long_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* The flags of the Repeat under the Result of a plan, whose shape is Result, Repeat. */
static cn_status repeat_flags(struct plan_arena *arena, plan_ref root, uint8_t *flags)
{
    struct plan_node *node = nullptr;
    plan_ref repeat = 0, params = 0;
    uint16_t op = 0;
    CN_TRY(plan_node_pin(arena, root, &node));
    cn_status status = plan_list_get(arena, node->children, 0, &repeat);
    plan_node_unpin(arena, root);
    CN_TRY(status);
    CN_TRY(plan_node_pin(arena, repeat, &node));
    op = node->op;
    params = node->params;
    plan_node_unpin(arena, repeat);
    if (op != PLAN_OP_REPEAT) return CN_ERR_INTERNAL;
    struct plan_repeat *record = nullptr;
    CN_TRY(plan_arena_pin(arena, params, (void **)&record));
    *flags = record->flags;
    plan_arena_unpin(arena, params);
    return CN_OK;
}

static void repeat_times_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    /* times() before repeat() tests before each pass, and after repeat() it tests after the pass */
    static const struct {
        const char *text;
        uint8_t flags;
    } cases[] = {
        {"g.V().times(2).repeat(out())", PLAN_REPEAT_TIMES_FIRST},
        {"g.V().times(0).repeat(out())", PLAN_REPEAT_TIMES_FIRST},
        {"g.V().repeat(out()).times(2)", 0},
        {"g.V().repeat(out()).times(0)", 0},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct gremlin_state state;
        uint32_t stubs = 0;
        uint8_t flags = 0xff;
        cn_status status = gremlin_test_lower_stubbed(test, funcs, cases[i].text, &state, &stubs);
        if (status == CN_OK) status = repeat_flags(&test->arena, state.plan, &flags);
        bool ok = status == CN_OK && flags == cases[i].flags;
        if (!ok) printf("  %s: status %u flags %u\n", cases[i].text, status, flags);
        if (!ok) *failed = 1; // every case reports
    }
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_repeat_times)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, repeat_times_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static cn_status param_text(void *, uint32_t index, val_ref *out)
{
    if (index == 0)
        *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"person", 6}};
    else
        *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1};
    return CN_OK;
}

/* Without values, a name parameter defers the compile, and every parameter is still learnt. With a string, the plan is
 * that of the literal and is keyed on the value. A non-string is refused. */
static void param_names_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    struct gremlin_state state;
    uint64_t count = 0;
    gremlin_test_param = nullptr;
    CN_CHECK(gremlin_test_run_funcs(test, funcs, "g.V().hasLabel(a).out(b).has('k', c)", true, &state) == CN_OK);
    CN_CHECK(state.deferred && plan_list_count(&test->arena, state.params, &count) == CN_OK && count == 3);
    gremlin_test_param = param_text;
    CN_CHECK(gremlin_test_run_funcs(test, funcs, "g.V().hasLabel(a)", true, &state) == CN_OK);
    CN_CHECK(!state.deferred && state.value_keyed && plan_test_shape_is(test, state.plan, "0Result 1Filter 2Scan"));
    CN_CHECK(gremlin_test_run_funcs(test, funcs, "g.V().hasLabel('person')", true, &state) == CN_OK);
    CN_CHECK(!state.value_keyed && plan_test_shape_is(test, state.plan, "0Result 1Filter 2Scan"));
    CN_CHECK(gremlin_test_run_funcs(test, funcs, "g.V().hasLabel(a, b)", true, &state) == CN_ERR_TYPE);
    CN_CHECK(gremlin_test_run_funcs(test, funcs, "g.V().out(null).hasLabel(null, 'x').has(null)", true, &state) ==
             CN_OK);
    CN_CHECK(gremlin_test_run_funcs(test, funcs, "g.V().values(a)", false, &state) == CN_ERR_SYNTAX);
    gremlin_test_param = nullptr;
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_param_names)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, param_names_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* BigInteger and BigDecimal literals lower to decimal constants, in every radix and with '_' separators. A hex
 * BigInteger beyond int64 is refused by name. */
static void big_literals_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const char *const lowered[] = {
        "g.V().has('a', 25n)",
        "g.V().has('a', -0x19N)",
        "g.V().has('a', 1_000.25m)",
        "g.V().has('a', -1.0000000000000000000000000000000000000000000000000000000000000000000001d)",
        "g.V().has('a', 1.5e-3M)",
        "g.V().has('a', 017n)",
        "g.V().has('a', 123456789012345678901234567890123456789012345678901234567890123456789n)",
    };
    struct gremlin_state state;
    for (size_t i = 0; i < sizeof lowered / sizeof lowered[0]; i++)
        if (gremlin_test_run_funcs(test, funcs, lowered[i], true, &state) != CN_OK) {
            printf("  %s: %s\n", lowered[i], test->base.error.message);
            *failed = 1;
        }
    CN_CHECK(gremlin_test_run_funcs(test, funcs, "g.V().has('a', 0xFFFFFFFFFFFFFFFFFFn)", true, &state) != CN_OK);
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_big_literals)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, big_literals_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
