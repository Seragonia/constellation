#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint32_t { TAG_INT = 1u << FMT_TAG_INTEGER };
enum : uint64_t { GRAPH = 1 };

static struct exec_test fixture;
static uint8_t fake_txn;

static plan_ref iri(const char *text)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)text, strlen(text)}});
}

static plan_ref word(const char *text)
{
    return exec_test_str(&fixture, text);
}

static plan_ref flag(bool silent)
{
    return exec_test_const(&fixture, &(val_ref){.tag = silent ? FMT_TAG_TRUE : FMT_TAG_FALSE});
}

static cn_status run_catalog(uint16_t op, const plan_ref *args, uint32_t n, uint32_t n_rows, char *text, size_t cap)
{
    const plan_ref cells[] = {exec_test_int(&fixture, 1), exec_test_int(&fixture, 2), exec_test_int(&fixture, 3)};
    const uint32_t tags[] = {TAG_INT};
    plan_ref child = exec_test_values(&fixture, n_rows, 1, cells, tags);
    struct plan_catalog params = {.args = exec_test_list(&fixture, n, args), .op = op};
    plan_ref root = exec_test_node(&fixture, PLAN_OP_CATALOG, child, &params, sizeof params, 1, tags);
    uint32_t batches = 0;
    return exec_test_rows(&fixture, root, 40, text, cap, &batches);
}

static cn_status run_leaf(uint16_t op, const plan_ref *args, uint32_t n, char *text, size_t cap)
{
    struct plan_catalog params = {.args = exec_test_list(&fixture, n, args), .op = op};
    plan_ref root = exec_test_node(&fixture, PLAN_OP_CATALOG, 0, &params, sizeof params, 0, nullptr);
    uint32_t batches = 0;
    return exec_test_rows(&fixture, root, 40, text, cap, &batches);
}

static cn_status graph_op(uint16_t op, plan_ref target, bool silent, char *text, size_t cap)
{
    const plan_ref args[] = {target, flag(silent)};
    return run_catalog(op, args, 2, 1, text, cap);
}

static void graphs(bool wait, int *failed)
{
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    char text[64];
    const plan_ref g = iri("ex:g");
    const plan_ref h = iri("ex:h");
    CN_CHECK(graph_op(PLAN_CATALOG_CREATE_GRAPH, g, false, text, sizeof text) == CN_OK && strcmp(text, "1;") == 0);
    CN_CHECK(store_dbl.n_graphs == 1 && store_dbl.graph[0].named == 1 && store_dbl.graph[0].graph == GRAPH);
    CN_CHECK(store_dbl.graph[0].row.flags == FMT_GRAPHS_EXPLICIT && store_dbl.n_terms == 1);
    CN_CHECK(graph_op(PLAN_CATALOG_CREATE_GRAPH, g, false, text, sizeof text) == CN_ERR_SEMANTIC);
    CN_CHECK(graph_op(PLAN_CATALOG_CREATE_GRAPH, g, true, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.n_graphs == 1 && store_dbl.graph[0].row.generation == 1);
    const plan_ref check_args[] = {g, flag(false)};
    CN_CHECK(run_catalog(PLAN_CATALOG_CHECK_GRAPH, check_args, 2, 3, text, sizeof text) == CN_OK);
    CN_CHECK(strcmp(text, "1;2;3;") == 0);
    CN_CHECK(graph_op(PLAN_CATALOG_CHECK_GRAPH, h, false, text, sizeof text) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(graph_op(PLAN_CATALOG_CHECK_GRAPH, h, true, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.n_terms == 1 && store_dbl.n_graphs == 1);
    sd_quad_add(GRAPH, 2, 3, 4, 1);
    sd_quad_add(GRAPH, 2, 3, 4, 0);
    CN_CHECK(graph_op(PLAN_CATALOG_CLEAR_GRAPH, g, false, text, sizeof text) == CN_OK && strcmp(text, "1;") == 0);
    CN_CHECK(store_dbl.n_quads == 1 && store_dbl.quad[0][4] == 0);
    CN_CHECK(graph_op(PLAN_CATALOG_CHECK_GRAPH, g, false, text, sizeof text) == CN_OK);
    CN_CHECK(graph_op(PLAN_CATALOG_DROP_GRAPH, g, false, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.graph[0].row.flags == FMT_GRAPHS_DROPPED);
    CN_CHECK(graph_op(PLAN_CATALOG_CHECK_GRAPH, g, false, text, sizeof text) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(graph_op(PLAN_CATALOG_DROP_GRAPH, g, false, text, sizeof text) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(graph_op(PLAN_CATALOG_DROP_GRAPH, g, true, text, sizeof text) == CN_OK);
    CN_CHECK(graph_op(PLAN_CATALOG_CREATE_GRAPH, g, false, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.graph[0].row.generation == 2 && store_dbl.graph[0].row.flags == FMT_GRAPHS_EXPLICIT);
    CN_CHECK(graph_op(PLAN_CATALOG_CLEAR_GRAPH, word("DEFAULT"), false, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.n_quads == 0);
    CN_CHECK(graph_op(PLAN_CATALOG_CLEAR_GRAPH, h, false, text, sizeof text) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(graph_op(PLAN_CATALOG_CLEAR_GRAPH, h, true, text, sizeof text) == CN_OK);
    CN_CHECK(graph_op(PLAN_CATALOG_CREATE_GRAPH, word("DEFAULT"), false, text, sizeof text) == CN_ERR_ARGUMENT);
    CN_CHECK(graph_op(PLAN_CATALOG_CLEAR_GRAPH, word("NAMED"), false, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.n_quads == 0 && store_dbl.graph[0].row.flags == FMT_GRAPHS_EXPLICIT);
    const plan_ref leaf_args[] = {iri("ex:leaf"), flag(false)};
    CN_CHECK(run_leaf(PLAN_CATALOG_CREATE_GRAPH, leaf_args, 2, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.n_graphs == 2);
    CN_CHECK(run_leaf(PLAN_CATALOG_CREATE_GRAPH, leaf_args, 2, text, sizeof text) == CN_ERR_SEMANTIC);
    CN_CHECK(wait == (store_dbl.waits > 0));
    CN_CHECK(exec_test_close(&fixture));
}

static void add_named_quads(void)
{
    sd_quad_add(GRAPH, 2, 3, 4, 0);
    sd_quad_add(GRAPH, 2, 3, 5, 0);
    sd_quad_add(GRAPH, 2, 3, 4, 7);
    sd_quad_add(GRAPH, 2, 3, 5, 8);
    sd_quad_add(GRAPH, 2, 3, 4, 9);
    sd_quad_add(GRAPH, 2, 3, 6, 9);
}

/* Whether every quad is in the default graph (name 0), or else every named graph's row is dropped. */
static bool only_default(void)
{
    for (uint32_t i = 0; i < store_dbl.n_quads; i++)
        if (store_dbl.quad[i][4] != 0) return false;
    return true;
}

static bool named_rows(uint32_t flags)
{
    for (uint32_t i = 0; i < store_dbl.n_graphs; i++)
        if (store_dbl.graph[i].named != 0 && store_dbl.graph[i].row.flags != flags) return false;
    return true;
}

/* CLEAR NAMED empties the three named graphs and keeps their rows and the default graph; DROP ALL then drops them and
 * clears the default graph. Zero named graphs: CLEAR NAMED does nothing, DROP ALL clears the default graph only. */
static void walks(bool wait, int *failed)
{
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    char text[64];
    add_named_quads();
    CN_CHECK(graph_op(PLAN_CATALOG_CLEAR_GRAPH, word("NAMED"), false, text, sizeof text) == CN_OK);
    CN_CHECK(strcmp(text, "1;") == 0 && store_dbl.n_quads == 2 && only_default());
    CN_CHECK(store_dbl.n_graphs == 3 && named_rows(0));
    CN_CHECK(store_dbl.waits == (wait ? 3u : 0u));
    sd_quad_add(GRAPH, 2, 3, 4, 7);
    sd_quad_add(GRAPH, 2, 3, 5, 8);
    sd_quad_add(GRAPH, 2, 3, 4, 9);
    CN_CHECK(graph_op(PLAN_CATALOG_DROP_GRAPH, word("ALL"), false, text, sizeof text) == CN_OK);
    CN_CHECK(strcmp(text, "1;") == 0 && store_dbl.n_quads == 0);
    CN_CHECK(named_rows(FMT_GRAPHS_DROPPED));
    CN_CHECK(wait == (store_dbl.waits > 0));
    CN_CHECK(graph_op(PLAN_CATALOG_CHECK_GRAPH, word("NAMED"), false, text, sizeof text) == CN_ERR_UNSUPPORTED);
    CN_CHECK(exec_test_close(&fixture));
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    sd_quad_add(GRAPH, 2, 3, 4, 0);
    CN_CHECK(graph_op(PLAN_CATALOG_CLEAR_GRAPH, word("NAMED"), false, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.n_quads == 1 && strcmp(text, "1;") == 0);
    CN_CHECK(graph_op(PLAN_CATALOG_DROP_GRAPH, word("ALL"), false, text, sizeof text) == CN_OK);
    CN_CHECK(store_dbl.n_quads == 0 && store_dbl.n_graphs == 0);
    CN_CHECK(exec_test_close(&fixture));
}

static void schema(bool wait, int *failed)
{
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    static const char sdl[] = "type A { x: Int }";
    const plan_ref args[] = {
        exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_BYTES, .u.s = {(const uint8_t *)sdl, sizeof sdl - 1}})};
    char text[64];
    CN_CHECK(run_catalog(PLAN_CATALOG_GRAPHQL_SCHEMA, args, 1, 1, text, sizeof text) == CN_OK);
    CN_CHECK(strcmp(text, "1;") == 0 && store_dbl.n_catalogs == 1);
    uint8_t got[64];
    uint32_t len = 0;
    bool is_lob = true;
    CN_CHECK(store_catalog_read(nullptr, CAT_GRAPHQL_SCHEMA, SD_DEFAULT_CATALOG, got, sizeof got, &len, &is_lob) ==
             CN_OK);
    base_cursor cur = {got, got + len};
    val_ref value;
    CN_CHECK(!is_lob && val_decode(&cur, &value) && cur.p == cur.end && value.tag == FMT_TAG_BYTES);
    CN_CHECK(value.u.s.len == sizeof sdl - 1 && memcmp(value.u.s.ptr, sdl, value.u.s.len) == 0);
    CN_CHECK(wait == (store_dbl.waits > 0));
    CN_CHECK(exec_test_close(&fixture));
}

/* SHOW is refused by name; an index or constraint operation whose arguments do not fit its layout (12-plan.md) is a
 * malformed plan. Builds and drops run in u_api_engine_schema, over the real store. */
static void refused(int *failed)
{
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    static const uint16_t ops[] = {PLAN_CATALOG_CREATE_INDEX, PLAN_CATALOG_DROP_INDEX, PLAN_CATALOG_CREATE_CONSTRAINT,
                                   PLAN_CATALOG_DROP_CONSTRAINT};
    char text[64];
    for (uint32_t i = 0; i < sizeof ops / sizeof ops[0]; i++)
        CN_CHECK(run_catalog(ops[i], nullptr, 0, 1, text, sizeof text) == CN_ERR_INTERNAL);
    CN_CHECK(run_catalog(PLAN_CATALOG_SHOW, nullptr, 0, 1, text, sizeof text) == CN_ERR_UNSUPPORTED);
    CN_CHECK(strstr(fixture.base.error.message, "SHOW") != nullptr);
    CN_CHECK(exec_test_close(&fixture));
}

static void catalog_body(void *, uint32_t, int *failed)
{
    graphs(false, failed);
    if (!*failed) graphs(true, failed);
    if (!*failed) walks(false, failed);
    if (!*failed) walks(true, failed);
    if (!*failed) schema(false, failed);
    if (!*failed) schema(true, failed);
    if (!*failed) refused(failed);
}

CN_TEST(u_exec_catalog_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, catalog_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
