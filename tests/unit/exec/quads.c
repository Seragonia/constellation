#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

/* UpdateQuads over the terms and quads of the store double. The double interns only strings, so IRIs are added
 * first. */

enum : uint64_t { GRAPH = 3 };
enum : uint32_t { TERM_TAGS = 1u << FMT_TAG_IRI | 1u << FMT_TAG_STRING };

static struct exec_test fixture;
static uint8_t fake_txn;

static plan_ref iri(const char *text)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)text, strlen(text)}});
}

static plan_ref quad(plan_ref s, plan_ref p, plan_ref o, plan_ref g)
{
    struct plan_quad q = {.s = s, .p = p, .o = o, .g = g};
    return exec_test_object(&fixture, &q, sizeof q);
}

static bool has(uint64_t s, uint64_t p, uint64_t o, uint64_t g)
{
    return sd_quad_find(GRAPH, (const uint64_t[]){s, p, o, g}) != UINT32_MAX;
}

/* Runs root, parking the statement after every turn. *parks counts the parks that gave back slabs. */
static cn_status run_parked(plan_ref root, uint32_t *parks)
{
    struct exec_stmt stmt;
    *parks = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, 40);
    while (status == CN_OK || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_OK && status != CN_WAIT) break;
        uint32_t before = tmp_test_slabs(&fixture.base);
        for (bool done = false; !done && status == CN_OK;) status = exec_stmt_park_step(&stmt, &done);
        if (tmp_test_slabs(&fixture.base) < before) (*parks)++;
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

/* DELETE { ?x :p ?y } INSERT { ?y :p ?x } over (a, b), (b, a), ("lit", a), (null, a). Row by row, the second row would
 * delete what the first inserted. With every delete first, both swapped quads stay. A string subject and a null value
 * skip their quad. "lit" is interned as the insert's object. */
static void swap(bool wait, bool park, int *failed)
{
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    const uint64_t a = sd_term_add(FMT_TAG_IRI, "ex:a");
    const uint64_t b = sd_term_add(FMT_TAG_IRI, "ex:b");
    const uint64_t p = sd_term_add(FMT_TAG_IRI, "ex:p");
    sd_quad_add(GRAPH, a, p, b, 0);
    sd_quad_add(GRAPH, b, p, a, 0);
    const plan_ref null = exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
    // Parked: enough rows that skip their quads follow for the write passes to take several turns.
    enum : uint32_t { FILL = 2500 };
    static plan_ref cells[2 * (4 + FILL)];
    const plan_ref head[] = {iri("ex:a"), iri("ex:b"), iri("ex:b"), iri("ex:a"), exec_test_str(&fixture, "lit"),
                             iri("ex:a"), null,        iri("ex:a")};
    const uint32_t n_rows = park ? 4 + FILL : 4;
    memcpy(cells, head, sizeof head);
    for (uint32_t i = 8; i < 2 * n_rows; i++) cells[i] = i % 2 == 0 ? null : head[0];
    const uint32_t tags[] = {TERM_TAGS, TERM_TAGS};
    plan_ref root = exec_test_values(&fixture, n_rows, 2, cells, tags);
    plan_ref x = exec_test_col(&fixture, 0);
    plan_ref y = exec_test_col(&fixture, 1);
    struct plan_update_quads params = {
        .delete_template = exec_test_list(&fixture, 1, (plan_ref[]){quad(x, iri("ex:p"), y, 0)}),
        .insert_template = exec_test_list(&fixture, 1, (plan_ref[]){quad(y, iri("ex:p"), x, 0)}),
        .graph = GRAPH};
    root = exec_test_node(&fixture, PLAN_OP_UPDATE_QUADS, root, &params, sizeof params, 2, tags);
    char text[64];
    uint32_t batches = 0;
    uint32_t parks = 0;
    CN_CHECK((park ? run_parked(root, &parks) : exec_test_rows(&fixture, root, 40, text, sizeof text, &batches)) ==
             CN_OK);
    bool found = false;
    uint64_t lit = 0;
    CN_CHECK(store_term_find(nullptr, GRAPH, &(val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"lit", 3}},
                             &found, &lit) == CN_OK);
    CN_CHECK(found && store_dbl.n_terms == 4);
    CN_CHECK(store_dbl.n_quads == 3 && has(a, p, b, 0) && has(b, p, a, 0) && has(a, p, lit, 0));
    CN_CHECK(wait == (store_dbl.waits > 0));
    CN_CHECK(!park || parks > 0);
    CN_CHECK(store_dbl.stmt_opens == 1);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

/* INSERT { GRAPH :g { ?x :p ?x } }, one template: rows are written as they come, with the graph slot interned. A DELETE
 * of a quad with a term that the dictionary lacks interns nothing and deletes nothing. */
static void named(bool wait, int *failed)
{
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    const uint64_t a = sd_term_add(FMT_TAG_IRI, "ex:a");
    const uint64_t p = sd_term_add(FMT_TAG_IRI, "ex:p");
    const uint64_t g = sd_term_add(FMT_TAG_IRI, "ex:g");
    sd_quad_add(GRAPH, a, p, a, 0);
    const uint32_t tags[] = {TERM_TAGS};
    plan_ref x = exec_test_col(&fixture, 0);
    plan_ref root = exec_test_values(&fixture, 1, 1, (plan_ref[]){iri("ex:a")}, tags);
    struct plan_update_quads ins = {.insert_template =
                                        exec_test_list(&fixture, 1, (plan_ref[]){quad(x, iri("ex:p"), x, iri("ex:g"))}),
                                    .graph = GRAPH};
    root = exec_test_node(&fixture, PLAN_OP_UPDATE_QUADS, root, &ins, sizeof ins, 1, tags);
    char text[64];
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    root = exec_test_values(&fixture, 1, 1, (plan_ref[]){iri("ex:a")}, tags);
    struct plan_update_quads del = {
        .delete_template =
            exec_test_list(&fixture, 1, (plan_ref[]){quad(x, iri("ex:p"), exec_test_str(&fixture, "none"), 0)}),
        .graph = GRAPH};
    root = exec_test_node(&fixture, PLAN_OP_UPDATE_QUADS, root, &del, sizeof del, 1, tags);
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    CN_CHECK(store_dbl.n_terms == 3 && store_dbl.n_quads == 2 && has(a, p, a, 0) && has(a, p, a, g));
    CN_CHECK(wait == (store_dbl.waits > 0));
    CN_CHECK(exec_test_close(&fixture));
}

static void quads_body(void *, uint32_t, int *failed)
{
    swap(false, false, failed);
    if (!*failed) swap(true, false, failed);
    if (!*failed) swap(false, true, failed);
    if (!*failed) named(false, failed);
    if (!*failed) named(true, failed);
}

CN_TEST(u_exec_update_quads)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, quads_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
