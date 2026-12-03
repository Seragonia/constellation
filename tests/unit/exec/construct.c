#include "cn_test.h"
#include "exec_test.h"

/* ConstructGraph over Values solutions, with the Distinct the language puts above it: one quad over several solutions
 * with a duplicate triple, two quads, template positions that do not fit (a literal or a null subject, a null object),
 * thousands of solutions parked after every turn, and a 1,500-byte literal object. */

enum : uint32_t { MANY = 3000, LARGE = 1500, TEXT = 1u << 17 };

static struct exec_test fixture;
static const uint32_t out3[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
static const uint32_t in2[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};

static plan_ref iri(const char *text)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)text, strlen(text)}});
}

static plan_ref col(uint32_t idx)
{
    return exec_test_col(&fixture, idx);
}

static plan_ref quad(plan_ref s, plan_ref p, plan_ref o)
{
    struct plan_quad q = {.s = s, .p = p, .o = o, .g = 0};
    return exec_test_object(&fixture, &q, sizeof q);
}

/* Result over Distinct over ConstructGraph of the input's rows through the template quads. */
static plan_ref triples(plan_ref input, uint32_t n_quads, const plan_ref *quads)
{
    struct plan_update_quads params = {.insert_template = exec_test_list(&fixture, n_quads, quads)};
    plan_ref c = exec_test_node(&fixture, PLAN_OP_CONSTRUCT_GRAPH, input, &params, sizeof params, 3, out3);
    struct plan_distinct keys = {0};
    plan_ref d = exec_test_node(&fixture, PLAN_OP_DISTINCT, c, &keys, sizeof keys, 3, out3);
    return d == 0 ? 0 : exec_test_result(&fixture, d, 3, out3);
}

/* A cell as text: an IRI in angle brackets, anything else as the test printer writes it. */
static void cell_out(struct exec_ctx *ctx, const val_ref *v, char *out, size_t cap, size_t *len)
{
    if (v->tag == FMT_TAG_IRI)
        exec_test_put(out, cap, len, "<%.*s>", (int)v->u.s.len, (const char *)v->u.s.ptr);
    else
        exec_test_value(ctx, v, 0, out, cap, len);
}

static void batch_text(struct exec_ctx *ctx, const struct exec_batch *b, char *out, size_t cap, size_t *len)
{
    for (uint32_t row = 0; row < b->rows; row++)
        for (uint32_t col = 0; col < b->n_cols; col++) {
            uint8_t buf[FMT_INLINE_VALUE_MAX];
            val_ref v;
            if (exec_cell_read(ctx, b, col, row, buf, &v) != CN_OK) v = (val_ref){.tag = FMT_TAG_LOB_REF};
            cell_out(ctx, &v, out, cap, len);
            exec_test_put(out, cap, len, col + 1 == b->n_cols ? ";" : ",");
        }
}

/* Runs root to its end, parking the statement after every result batch when park is set; the text of the rows and the
 * parks that gave back slabs. */
static cn_status run(plan_ref root, bool park, char *out, size_t cap, uint32_t *parks)
{
    struct exec_stmt stmt;
    size_t len = 0;
    out[0] = 0;
    *parks = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, 40);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        batch_text(&fixture.ctx, slab.ptr, out, cap, &len);
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
        uint32_t before = tmp_test_slabs(&fixture.base);
        if (park)
            for (bool done = false; !done && status == CN_OK;) status = exec_stmt_park_step(&stmt, &done);
        if (tmp_test_slabs(&fixture.base) < before) (*parks)++;
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

static bool text_is(plan_ref root, const char *want)
{
    static char text[TEXT];
    uint32_t parks = 0;
    cn_status status = run(root, false, text, sizeof text, &parks);
    bool same = status == CN_OK && strcmp(text, want) == 0;
    if (!same) printf("  status %d (%s) got %.300s\n  want %.300s\n", (int)status, fixture.base.error.message, text, want);
    return same;
}

/* Solutions (a, b), (a, b), (c, d): the triples of one quad, the duplicate once. */
static void one_quad(int *failed)
{
    plan_ref cells[6] = {iri("ex:a"), iri("ex:b"), iri("ex:a"), iri("ex:b"), iri("ex:c"), iri("ex:d")};
    plan_ref in = exec_test_values(&fixture, 3, 2, cells, in2);
    plan_ref q = quad(col(0), iri("ex:p"), col(1));
    plan_ref root = triples(in, 1, &q);
    CN_CHECK(root != 0 && text_is(root, "<ex:a>,<ex:p>,<ex:b>;<ex:c>,<ex:p>,<ex:d>;"));
}

/* Two quads over the same solutions: each solution gives both triples. */
static void two_quads(int *failed)
{
    plan_ref cells[4] = {iri("ex:a"), iri("ex:b"), iri("ex:c"), iri("ex:d")};
    plan_ref in = exec_test_values(&fixture, 2, 2, cells, in2);
    plan_ref quads[2] = {quad(col(0), iri("ex:p"), col(1)), quad(col(1), iri("ex:q"), col(0))};
    plan_ref root = triples(in, 2, quads);
    CN_CHECK(root != 0 &&
             text_is(root, "<ex:a>,<ex:p>,<ex:b>;<ex:b>,<ex:q>,<ex:a>;<ex:c>,<ex:p>,<ex:d>;<ex:d>,<ex:q>,<ex:c>;"));
}

/* A literal subject, a null subject and a null object skip their triples; a literal object is kept. */
static void skips(int *failed)
{
    plan_ref null = exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
    plan_ref cells[10] = {iri("ex:a"),
                          iri("ex:b"),
                          exec_test_str(&fixture, "x"),
                          iri("ex:b"),
                          null,
                          iri("ex:b"),
                          iri("ex:c"),
                          exec_test_str(&fixture, "y"),
                          iri("ex:a"),
                          null};
    plan_ref in = exec_test_values(&fixture, 5, 2, cells, in2);
    plan_ref q = quad(col(0), iri("ex:p"), col(1));
    plan_ref root = triples(in, 1, &q);
    CN_CHECK(root != 0 && text_is(root, "<ex:a>,<ex:p>,<ex:b>;<ex:c>,<ex:p>,y;"));
}

/* MANY solutions with distinct triples, run unparked and parked after every result batch: the same rows, and the
 * statement gives back slabs at the parks. */
static void many(int *failed)
{
    static plan_ref cells[2 * MANY];
    static char names[MANY][2][16];
    for (uint32_t i = 0; i < MANY; i++) {
        snprintf(names[i][0], sizeof names[i][0], "ex:s%u", i % 1000);
        snprintf(names[i][1], sizeof names[i][1], "ex:o%u", i % 3);
        cells[2 * i] = iri(names[i][0]);
        cells[2 * i + 1] = iri(names[i][1]);
    }
    plan_ref in = exec_test_values(&fixture, MANY, 2, cells, in2);
    plan_ref q = quad(col(0), iri("ex:p"), col(1));
    plan_ref root = triples(in, 1, &q);
    static char want[TEXT], got[TEXT];
    uint32_t parks = 0;
    CN_CHECK(root != 0);
    if (*failed) return;
    CN_CHECK(run(root, false, want, sizeof want, &parks) == CN_OK);
    CN_CHECK(run(root, true, got, sizeof got, &parks) == CN_OK);
    size_t rows = 0;
    for (const char *p = want; (p = strchr(p, ';')) != nullptr; p++) rows++;
    CN_CHECK(rows == MANY && strcmp(got, want) == 0);
    CN_CHECK(parks > 0);
}

/* A 1,500-byte literal object: its large value comes out as a reference, which the text shows as its tag. */
static plan_ref lob_const(val_ref *stored)
{
    static uint8_t text[LARGE];
    memset(text, 'x', sizeof text);
    val_ref whole = {.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}};
    if (exec_lob_spill(&fixture.ctx, &whole, stored) != CN_OK) return 0;
    plan_ref loc = exec_test_object(&fixture, stored->u.raw, sizeof(lob_loc));
    plan_ref expr = exec_test_expr(&fixture, PLAN_EXPR_CONST, 0, loc, sizeof text, 0);
    struct plan_expr *pinned = nullptr;
    if (plan_arena_pin(&fixture.arena, expr, (void **)&pinned) != CN_OK) return 0;
    pinned->flags = PLAN_EXPR_CONST_LOB;
    plan_arena_unpin(&fixture.arena, expr);
    return expr;
}

static void large(int *failed)
{
    val_ref stored = {0};
    plan_ref lob = lob_const(&stored);
    CN_CHECK(lob != 0);
    if (*failed) return;
    plan_ref cells[2] = {iri("ex:a"), lob};
    plan_ref in = exec_test_values(&fixture, 1, 2, cells, in2);
    plan_ref q = quad(col(0), iri("ex:p"), col(1));
    plan_ref root = triples(in, 1, &q);
    char want[64];
    snprintf(want, sizeof want, "<ex:a>,<ex:p>,?%u;", FMT_TAG_LOB_REF);
    CN_CHECK(root != 0 && text_is(root, want));
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)stored.u.raw);
}

static void construct_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    struct plan_sem sem = {.cmp_mode = VAL_CMP_SPARQL_TERM};
    CN_CHECK(plan_sem_set(&fixture.arena, &sem) == CN_OK);
    uint32_t slabs = tmp_test_slabs(&fixture.base);
    one_quad(failed);
    if (!*failed) two_quads(failed);
    if (!*failed) skips(failed);
    if (!*failed) many(failed);
    if (!*failed) large(failed);
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_construct_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, construct_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
