#include "cn_test.h"
#include "exec_test.h"

#include <stdlib.h>

static struct exec_test fixture;

static plan_ref null_v(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

static plan_ref bool_v(bool rhs)
{
    return exec_test_const(&fixture, &(val_ref){.tag = rhs ? FMT_TAG_TRUE : FMT_TAG_FALSE});
}

static plan_ref two(uint8_t kind, uint8_t oper, plan_ref lhs, plan_ref rhs)
{
    return exec_test_expr(&fixture, kind, oper, 0, 0, 2, lhs, rhs);
}

/* Evaluates e against one row of in. */
static cn_status eval(plan_ref expr_ref, const struct exec_batch *batch, val_ref *out)
{
    struct exec_expr compiled;
    CN_TRY(exec_expr_open(&compiled, &fixture.ctx, expr_ref));
    cn_status status = exec_expr_eval(&compiled, batch, 0, out);
    exec_expr_close(&compiled);
    return status;
}

static bool is_int(plan_ref expr_ref, int64_t want)
{
    val_ref value;
    return eval(expr_ref, nullptr, &value) == CN_OK && value.tag == FMT_TAG_INTEGER && value.u.i == want;
}

static bool is_tag(plan_ref expr_ref, uint8_t tag)
{
    val_ref value;
    return eval(expr_ref, nullptr, &value) == CN_OK && value.tag == tag;
}

static bool fails(plan_ref expr_ref, cn_status code, uint32_t detail)
{
    val_ref value;
    return eval(expr_ref, nullptr, &value) == code && fixture.ctx.run.error->detail == detail;
}

static void logic(int *failed)
{
    const plan_ref true_v = bool_v(true), false_v = bool_v(false), none = null_v();
    CN_CHECK(is_tag(two(PLAN_EXPR_AND, 0, true_v, none), FMT_TAG_NULL) &&
             is_tag(two(PLAN_EXPR_AND, 0, false_v, none), FMT_TAG_FALSE));
    CN_CHECK(is_tag(two(PLAN_EXPR_AND, 0, none, false_v), FMT_TAG_FALSE) &&
             is_tag(two(PLAN_EXPR_OR, 0, none, true_v), FMT_TAG_TRUE));
    CN_CHECK(is_tag(two(PLAN_EXPR_OR, 0, false_v, none), FMT_TAG_NULL) &&
             is_tag(two(PLAN_EXPR_XOR, 0, true_v, false_v), FMT_TAG_TRUE));
    CN_CHECK(is_tag(two(PLAN_EXPR_XOR, 0, true_v, none), FMT_TAG_NULL));
    CN_CHECK(is_tag(exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, none), FMT_TAG_NULL));
    CN_CHECK(is_tag(exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, false_v), FMT_TAG_TRUE));
    CN_CHECK(is_tag(exec_test_expr(&fixture, PLAN_EXPR_IS_NULL, 0, 0, 0, 1, none), FMT_TAG_TRUE));
    CN_CHECK(is_tag(exec_test_expr(&fixture, PLAN_EXPR_IS_NULL, 1, 0, 0, 1, none), FMT_TAG_FALSE));
}

static void compare(int *failed)
{
    const plan_ref one = exec_test_int(&fixture, 1), two_v = exec_test_int(&fixture, 2), n = null_v();
    CN_CHECK(is_tag(two(PLAN_EXPR_COMPARE, PLAN_CMP_LT, one, two_v), FMT_TAG_TRUE));
    CN_CHECK(is_tag(two(PLAN_EXPR_COMPARE, PLAN_CMP_GE, one, two_v), FMT_TAG_FALSE));
    CN_CHECK(is_tag(two(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, one, n), FMT_TAG_NULL));
    CN_CHECK(is_tag(two(PLAN_EXPR_COMPARE, PLAN_CMP_NE, exec_test_str(&fixture, "a"), exec_test_str(&fixture, "b")),
                    FMT_TAG_TRUE));
}

static void arith(int *failed)
{
    const plan_ref seven = exec_test_int(&fixture, 7), two_v = exec_test_int(&fixture, 2),
                   zero = exec_test_int(&fixture, 0);
    const plan_ref max = exec_test_int(&fixture, INT64_MAX), min = exec_test_int(&fixture, INT64_MIN);
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, seven, two_v), 9));
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_SUB, two_v, seven), -5));
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, seven, two_v), 14));
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, seven, two_v), 3));
    CN_CHECK(is_int(two(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, seven, two_v), 1));
    CN_CHECK(is_int(exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_NEG, 0, 0, 1, seven), -7));
    CN_CHECK(is_tag(two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, seven, null_v()), FMT_TAG_NULL));
    CN_CHECK(fails(two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, max, two_v), CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW));
    CN_CHECK(fails(two(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, min, exec_test_int(&fixture, -1)), CN_ERR_ARGUMENT,
                   EXEC_DETAIL_INT_OVERFLOW));
    CN_CHECK(fails(exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_NEG, 0, 0, 1, min), CN_ERR_ARGUMENT,
                   EXEC_DETAIL_INT_OVERFLOW));
    const plan_ref div_zero = two(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, seven, zero);
    CN_CHECK(is_tag(two(PLAN_EXPR_AND, 0, bool_v(false), div_zero), FMT_TAG_FALSE));
    CN_CHECK(is_tag(two(PLAN_EXPR_OR, 0, bool_v(true), div_zero), FMT_TAG_TRUE));
    CN_CHECK(fails(two(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, seven, zero), CN_ERR_ARGUMENT, EXEC_DETAIL_DIV_ZERO));
    CN_CHECK(fails(two(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, seven, zero), CN_ERR_ARGUMENT, EXEC_DETAIL_DIV_ZERO));
}

/* Columns, a deep tree within the compile stack, and kinds this version refuses at compile. */
static void columns_and_shape(struct exec_batch *batch, int *failed)
{
    const struct exec_col_def cols[] = {{EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0},
                                        {EXEC_COL_CELL, 0, 1}};
    const val_ref row[] = {{.tag = FMT_TAG_INTEGER, .u.i = 40},
                           {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"x", 1}}};
    CN_CHECK(exec_batch_init(batch, cols, 2, 0, 0) == CN_OK && exec_row_append(&fixture.ctx, batch, row, 2) == CN_OK);
    val_ref value;
    CN_CHECK(eval(two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, exec_test_col(&fixture, 0), exec_test_int(&fixture, 2)), batch,
                  &value) == CN_OK);
    CN_CHECK(value.tag == FMT_TAG_INTEGER && value.u.i == 42);
    CN_CHECK(eval(exec_test_col(&fixture, 1), batch, &value) == CN_OK && value.tag == FMT_TAG_STRING &&
             value.u.s.ptr[0] == 'x');
    plan_ref deep = exec_test_int(&fixture, 0);
    for (uint32_t i = 0; i < 200; i++) deep = two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, deep, exec_test_int(&fixture, 1));
    CN_CHECK(is_int(deep, 200));
    struct exec_expr compiled;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, exec_test_expr(&fixture, PLAN_EXPR_SUBQUERY, 0, 0, 0, 0)) ==
             CN_ERR_UNSUPPORTED);
    int8_t tri = 0;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, exec_test_int(&fixture, 3)) == CN_OK);
    CN_CHECK(exec_expr_test(&compiled, nullptr, 0, &tri) == CN_ERR_TYPE &&
             fixture.ctx.run.error->detail == EXEC_DETAIL_OPERAND_TYPE);
    exec_expr_close(&compiled);
}

/* A constant held as a counted temp large value comes out as its LOB_REF. */
static void const_lob(int *failed)
{
    static uint8_t text[2000];
    memset(text, 'q', sizeof text);
    val_ref big = {.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}};
    val_ref stored;
    CN_CHECK(exec_lob_spill(&fixture.ctx, &big, &stored) == CN_OK);
    plan_ref loc = exec_test_object(&fixture, stored.u.raw, sizeof(lob_loc));
    plan_ref expr_ref = exec_test_expr(&fixture, PLAN_EXPR_CONST, 0, loc, sizeof text, 0);
    struct plan_expr *pinned = nullptr;
    CN_CHECK(plan_arena_pin(&fixture.arena, expr_ref, (void **)&pinned) == CN_OK);
    pinned->flags = PLAN_EXPR_CONST_LOB;
    plan_arena_unpin(&fixture.arena, expr_ref);
    val_ref value;
    CN_CHECK(eval(expr_ref, nullptr, &value) == CN_OK && value.tag == FMT_TAG_LOB_REF &&
             memcmp(value.u.raw, stored.u.raw, sizeof(lob_loc)) == 0);
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)stored.u.raw);
}

enum : uint32_t { VEC_ROWS = 200, VEC_COLS = 5, VEC_PAIRINGS = 6, VEC_OPS = 6 };
static const uint8_t vec_ops[VEC_OPS] = {PLAN_CMP_EQ, PLAN_CMP_NE, PLAN_CMP_LT, PLAN_CMP_LE, PLAN_CMP_GT, PLAN_CMP_GE};
static uint64_t vec_id_func;

static uint64_t vec_func(const char *name, uint32_t argc)
{
    const struct func_entry *entry = nullptr;
    if (exec_func_find(fixture.ctx.funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, argc, &entry) != CN_OK)
        return UINT64_MAX;
    return exec_func_id(fixture.ctx.funcs, entry);
}

static plan_ref vec_id_of(plan_ref arg)
{
    return exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, vec_id_func, 0, 1, arg);
}

/* The comparison of operand pairing p over the batch's columns: int0 with int1, int0 with 1, -1 with int1, id(node2)
 * with id(node3), id(node2) with 2, and id(node2) with int1. */
static plan_ref vec_pairing(uint32_t p, uint8_t oper)
{
    const plan_ref int0 = exec_test_col(&fixture, 0), int1 = exec_test_col(&fixture, 1);
    const plan_ref node2 = exec_test_col(&fixture, 2), node3 = exec_test_col(&fixture, 3);
    switch (p) {
    case 0: return two(PLAN_EXPR_COMPARE, oper, int0, int1);
    case 1: return two(PLAN_EXPR_COMPARE, oper, int0, exec_test_int(&fixture, 1));
    case 2: return two(PLAN_EXPR_COMPARE, oper, exec_test_int(&fixture, -1), int1);
    case 3: return two(PLAN_EXPR_COMPARE, oper, vec_id_of(node2), vec_id_of(node3));
    case 4: return two(PLAN_EXPR_COMPARE, oper, vec_id_of(node2), exec_test_int(&fixture, 2));
    default: return two(PLAN_EXPR_COMPARE, oper, vec_id_of(node2), int1);
    }
}

static plan_ref vec_and(uint32_t n, const plan_ref *t)
{
    switch (n) {
    case 2: return exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 2, t[0], t[1]);
    case 3: return exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 3, t[0], t[1], t[2]);
    case 4: return exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 4, t[0], t[1], t[2], t[3]);
    case 5: return exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 5, t[0], t[1], t[2], t[3], t[4]);
    default: return 0;
    }
}

static val_ref vec_node(uint64_t id)
{
    const struct exec_node node = {.graph = 1, .id = id};
    val_ref value = {.tag = FMT_TAG_NODE};
    memcpy(value.u.raw, &node, sizeof node);
    return value;
}

/* VEC_ROWS rows: integers from -2 to 2, node ids from 0 to 4 in graph 1, a string in the CELL column, and a null in
 * about one cell of eight. */
static void vec_fill(struct exec_batch *batch, const struct exec_col_def *cols, int *failed)
{
    uint32_t state = 12345;
    for (uint32_t row_i = 0; row_i < VEC_ROWS; row_i++) {
        val_ref row[VEC_COLS];
        for (uint32_t c = 0; c < VEC_COLS; c++) {
            state = state * 1664525u + 1013904223u;
            const uint32_t pick = state >> 16;
            if (pick % 8 == 0)
                row[c] = (val_ref){.tag = FMT_TAG_NULL};
            else if (cols[c].kind == EXEC_COL_FIXED8)
                row[c] = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(pick % 5) - 2};
            else if (cols[c].kind == EXEC_COL_NODE)
                row[c] = vec_node(pick % 5);
            else
                row[c] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"x", 1}};
        }
        CN_CHECK(exec_row_append(&fixture.ctx, batch, row, VEC_COLS) == CN_OK);
    }
}

/* The term count of expr_ref's vector, and whether batch holds the columns it reads; UINT32_MAX when it does not
 * compile. */
static uint32_t vec_shape(plan_ref expr_ref, const struct exec_batch *batch, bool *fits)
{
    struct exec_expr compiled;
    struct exec_vec vec;
    *fits = false;
    if (exec_expr_open(&compiled, &fixture.ctx, expr_ref) != CN_OK) return UINT32_MAX;
    const cn_status status = exec_expr_vec(&compiled, &vec);
    exec_expr_close(&compiled);
    if (status != CN_OK) return UINT32_MAX;
    *fits = exec_vec_fits(&vec, batch);
    return vec.n;
}

/* expr_ref is a vector of n terms that fits batch, and exec_vec_test is true on exactly the rows exec_expr_test gives
 * 1 for. */
static void vec_check(plan_ref expr_ref, struct exec_batch *batch, uint32_t n, uint32_t *hits, int *failed)
{
    struct exec_expr compiled;
    struct exec_vec vec;
    bool fits = false;
    CN_CHECK(vec_shape(expr_ref, batch, &fits) == n && fits);
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, expr_ref) == CN_OK);
    CN_CHECK(exec_expr_vec(&compiled, &vec) == CN_OK && vec.n == n);
    uint32_t bad = batch->rows;
    for (uint32_t row_i = 0; row_i < batch->rows && bad == batch->rows; row_i++) {
        int8_t tri = 0;
        CN_CHECK(exec_expr_test(&compiled, batch, row_i, &tri) == CN_OK);
        const bool vector = exec_vec_test(&vec, batch, row_i);
        if (vector) (*hits)++;
        if (vector != (tri == 1)) {
            printf("  row %u: exec_vec_test %d, exec_expr_test tri %d\n", row_i, vector, tri);
            bad = row_i;
        }
    }
    exec_expr_close(&compiled);
    CN_CHECK(bad == batch->rows);
}

/* Predicates the batch's vectors test: every comparison and AND of 2 to 4 of them over integer columns, id() of node
 * columns and integer constants, with nulls; then shapes that give no vector, and layouts the vector cannot read. */
static void vector_tests(struct exec_batch *batch, int *failed)
{
    static const struct exec_col_def cols[VEC_COLS] = {
        {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0},
        {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 1},
        {EXEC_COL_NODE, 0, 2},
        {EXEC_COL_NODE, 0, 3},
        {EXEC_COL_CELL, 0, 4},
    };
    vec_id_func = vec_func("id", 1);
    CN_CHECK(vec_id_func != UINT64_MAX);
    CN_CHECK(exec_batch_init(batch, cols, VEC_COLS, 0, 0) == CN_OK);
    vec_fill(batch, cols, failed);
    CN_CHECK(batch->rows == VEC_ROWS);
    uint32_t hits = 0;
    for (uint32_t p = 0; p < VEC_PAIRINGS; p++)
        for (uint32_t o = 0; o < VEC_OPS; o++) vec_check(vec_pairing(p, vec_ops[o]), batch, 1, &hits, failed);
    for (uint32_t k = 2; k <= 4; k++)
        for (uint32_t p = 0; p < VEC_PAIRINGS; p++)
            for (uint32_t o = 0; o < VEC_OPS; o++) {
                plan_ref terms[4];
                for (uint32_t j = 0; j < k; j++)
                    terms[j] = vec_pairing((p + j) % VEC_PAIRINGS, vec_ops[(o + j) % VEC_OPS]);
                vec_check(vec_and(k, terms), batch, k, &hits, failed);
            }
    CN_CHECK(hits > 0);

    const plan_ref int0 = exec_test_col(&fixture, 0), int1 = exec_test_col(&fixture, 1);
    const plan_ref lt = vec_pairing(0, PLAN_CMP_LT), eq = vec_pairing(1, PLAN_CMP_EQ);
    const plan_ref five[] = {lt, eq, lt, eq, lt};
    const plan_ref float_cmp = two(PLAN_EXPR_COMPARE, PLAN_CMP_LT, int0,
                                   exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = 1.5}));
    const plan_ref string_cmp = two(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, int0, exec_test_str(&fixture, "a"));
    const plan_ref arith_cmp = two(PLAN_EXPR_COMPARE, PLAN_CMP_LT,
                                   two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, int0, exec_test_int(&fixture, 1)), int1);
    const plan_ref abs_cmp = two(PLAN_EXPR_COMPARE, PLAN_CMP_LT,
                                 exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, vec_func("abs", 1), 0, 1, int0), int1);
    const plan_ref nested = exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 2, vec_and(2, five), lt);
    bool fits = false;
    CN_CHECK(vec_shape(float_cmp, batch, &fits) == 0);
    CN_CHECK(vec_shape(string_cmp, batch, &fits) == 0);
    CN_CHECK(vec_shape(arith_cmp, batch, &fits) == 0);
    CN_CHECK(vec_shape(two(PLAN_EXPR_OR, 0, lt, eq), batch, &fits) == 0);
    CN_CHECK(vec_shape(exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, lt), batch, &fits) == 0);
    CN_CHECK(vec_shape(vec_and(5, five), batch, &fits) == 0);
    CN_CHECK(vec_shape(nested, batch, &fits) == 0);
    CN_CHECK(vec_shape(abs_cmp, batch, &fits) == 0);

    const plan_ref cell_cmp =
        two(PLAN_EXPR_COMPARE, PLAN_CMP_LT, exec_test_col(&fixture, 4), exec_test_int(&fixture, 1));
    const plan_ref id_int = two(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, vec_id_of(int0), exec_test_int(&fixture, 1));
    CN_CHECK(vec_shape(cell_cmp, batch, &fits) == 1 && !fits);
    CN_CHECK(vec_shape(id_int, batch, &fits) == 1 && !fits);

    static const struct exec_col_def bitmap[2] = {
        {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT | EXEC_COL_BOUND_BITMAP, 0},
        {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 1},
    };
    CN_CHECK(exec_batch_init(batch, bitmap, 2, 0, 0) == CN_OK);
    CN_CHECK(vec_shape(two(PLAN_EXPR_COMPARE, PLAN_CMP_LT, int0, int1), batch, &fits) == 1 && !fits);
}

static void expr_body(void *, uint32_t, int *failed)
{
    mem_slab slab = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    logic(failed);
    compare(failed);
    arith(failed);
    columns_and_shape(slab.ptr, failed);
    vector_tests(slab.ptr, failed);
    const_lob(failed);
    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_expr_eval)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, expr_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A node of kind over the n children that child gives. */
static plan_ref wide(uint8_t kind, uint32_t n, plan_ref (*child)(uint32_t idx))
{
    struct plan_expr node = {.kind = kind, .child_count = n};
    for (uint32_t i = 0; i < n; i++)
        if (plan_list_append(&fixture.arena, &node.children, child(i)) != CN_OK) return 0;
    return exec_test_object(&fixture, &node, sizeof node);
}

static plan_ref int_at(uint32_t idx)
{
    return exec_test_int(&fixture, idx);
}

static plan_ref text_at(uint32_t idx)
{
    static char text[501];
    memset(text, 'a' + (int)(idx % 26), sizeof text - 1);
    return exec_test_str(&fixture, text);
}

static plan_ref size_of(plan_ref value)
{
    return exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, vec_func("size", 1), 0, 1, value);
}

/* The encoding of expr_ref's value, inline or large, in a buffer of the caller's to free; nullptr on an error. */
static uint8_t *encoding_of(plan_ref expr_ref, uint64_t *n)
{
    struct exec_expr compiled;
    val_ref value;
    uint8_t *bytes = nullptr;
    if (exec_expr_open(&compiled, &fixture.ctx, expr_ref) != CN_OK) return nullptr;
    if (exec_expr_eval(&compiled, nullptr, 0, &value) == CN_OK && value.tag == FMT_TAG_LOB_REF) {
        const lob_loc *loc = (const lob_loc *)(const void *)value.u.raw;
        *n = 1 + loc->lob.len;
        bytes = malloc(*n);
        if (bytes) bytes[0] = loc->lob.inner_tag;
        for (uint64_t off = 0; bytes && off < loc->lob.len;) {
            uint32_t got = 0;
            if (lob_read(fixture.ctx.run.pool, nullptr, loc, off, bytes + 1 + off, 1u << 20, &got) != CN_OK || !got) {
                free(bytes);
                bytes = nullptr;
            }
            off += got;
        }
    } else if (value.tag == FMT_TAG_LIST) {
        *n = 1 + value.u.s.len;
        bytes = malloc(*n);
        if (bytes) {
            bytes[0] = value.tag;
            memcpy(bytes + 1, value.u.s.ptr, value.u.s.len);
        }
    }
    exec_expr_close(&compiled);
    return bytes;
}

/* inner, wrapped in depth lists of one item as plan nodes, encodes as inner's encoding with a list head put in front
 * of it depth times. */
static bool wraps_as(plan_ref inner, uint32_t depth)
{
    uint64_t n = 0, got_n = 0;
    uint8_t *want = encoding_of(inner, &n);
    plan_ref nest = inner;
    for (uint32_t i = 0; i < depth; i++) nest = exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 1, nest);
    uint8_t *got = encoding_of(nest, &got_n);
    for (uint32_t i = 0; want && i < depth; i++) {
        uint8_t head[24] = {FMT_TAG_LIST};
        base_wcursor cur = {head + 1, head + sizeof head};
        if (!base_wr_leb128(&cur, 1) || !base_wr_leb128(&cur, n)) break;
        uint64_t head_n = (uint64_t)(cur.p - head);
        uint8_t *more = realloc(want, n + head_n);
        if (!more) break;
        want = more;
        memmove(want + head_n, want, n);
        memcpy(want, head, head_n);
        n += head_n;
    }
    bool same = want && got && n == got_n && memcmp(want, got, n) == 0;
    free(want);
    free(got);
    return same;
}

static plan_ref null_at(uint32_t)
{
    return null_v();
}

/* A list of one list of one list... is written outward in at once: the same bytes as built a level at a time, inline,
 * past an inline value, and around items that are themselves large. */
static void nested_lists(int *failed)
{
    CN_CHECK(wraps_as(wide(PLAN_EXPR_LIST, 1, int_at), 1));
    CN_CHECK(wraps_as(wide(PLAN_EXPR_LIST, 1, int_at), 2));
    CN_CHECK(wraps_as(wide(PLAN_EXPR_LIST, 2, text_at), 300));
    CN_CHECK(wraps_as(wide(PLAN_EXPR_LIST, 8, int_at), 3000));
    CN_CHECK(wraps_as(wide(PLAN_EXPR_LIST, 3, null_at), 40));
    CN_CHECK(wraps_as(wide(PLAN_EXPR_LIST, 0, int_at), 5));
    /* Around a long list, a large value: the levels over the one that holds it are one step. */
    CN_CHECK(wraps_as(exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 1, wide(PLAN_EXPR_LIST, 9, text_at)), 200));
    CN_CHECK(wraps_as(exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 2, wide(PLAN_EXPR_LIST, 9, text_at),
                                     exec_test_int(&fixture, 7)),
                      20));
}

/* An expression has no depth or width limit: the compile walk and the value stack continue in paged stacks, a long
 * list adds its items one by one, and each step gives back the bytes of what it popped. */
static void deep_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { TERMS = 100000, TEXTS = 600, ITEMS = 20000 };
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    plan_ref left = exec_test_int(&fixture, 1), right = left;
    for (uint32_t i = 1; i < TERMS; i++) {
        left = two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, left, exec_test_int(&fixture, 1));
        right = two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, exec_test_int(&fixture, 1), right);
    }
    CN_CHECK(is_int(left, TERMS));
    CN_CHECK(is_int(right, TERMS));
    /* 600 strings of 500 bytes joined: each join gives back the bytes of its sides. */
    plan_ref joined = text_at(0);
    for (uint32_t i = 1; i < TEXTS; i++) joined = two(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, joined, text_at(i));
    CN_CHECK(is_int(size_of(joined), 500 * TEXTS));
    plan_ref numbers = wide(PLAN_EXPR_LIST, ITEMS, int_at);
    CN_CHECK(is_int(size_of(numbers), ITEMS));
    CN_CHECK(is_tag(two(PLAN_EXPR_IN, 0, exec_test_int(&fixture, ITEMS - 1), numbers), FMT_TAG_TRUE));
    CN_CHECK(is_tag(two(PLAN_EXPR_IN, 0, exec_test_int(&fixture, ITEMS), numbers), FMT_TAG_FALSE));
    CN_CHECK(is_int(size_of(wide(PLAN_EXPR_LIST, TEXTS, text_at)), TEXTS));
    /* A long list of long lists, and one of 9 items, the shortest that takes the builder. */
    CN_CHECK(is_int(two(PLAN_EXPR_INDEX, 0, wide(PLAN_EXPR_LIST, 9, int_at), exec_test_int(&fixture, 8)), 8));
    plan_ref rows = exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 2, numbers, wide(PLAN_EXPR_LIST, TEXTS, text_at));
    CN_CHECK(is_int(size_of(two(PLAN_EXPR_INDEX, 0, rows, exec_test_int(&fixture, 1))), TEXTS));
    nested_lists(failed);
    CN_CHECK(exec_test_close(&fixture));
}

enum : uint32_t { ARENA_ROWS = 500, ARENA_RUNS = 100 };

/* ARENA_RUNS statements, each in its own arena as the engine runs them, of a Values node of ARENA_ROWS rows of two
 * integer cells. Every cell is compiled, so the temp file stays within 1 MiB only when a compiled cell takes the arena
 * bytes of its insns, and only when each statement gives its extents back for the next. */
static void arena_body(void *, uint32_t, int *failed)
{
    static const uint32_t tags[] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER};
    static plan_ref cells[2 * ARENA_ROWS];
    static char out[16 * ARENA_ROWS];
    for (uint32_t run = 0; run < ARENA_RUNS; run++) {
        CN_CHECK(exec_test_open(&fixture) == CN_OK);
        for (uint32_t i = 0; i < 2 * ARENA_ROWS; i++) cells[i] = exec_test_int(&fixture, i);
        const plan_ref values = exec_test_values(&fixture, ARENA_ROWS, 2, cells, tags);
        uint32_t batches = 0;
        CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, values, 2, tags), 40, out, sizeof out,
                                &batches) == CN_OK &&
                 batches > 0);
        CN_CHECK(exec_test_close(&fixture));
    }
    struct tmp_stats stats;
    tmp_space_stats(fixture.base.space, &stats);
    CN_CHECK(stats.file_extents <= 16);
}

CN_TEST(u_exec_expr_arena)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, arena_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_expr_deep)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, deep_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static cn_status fn_twice(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 2 * args[0].u.i};
    return CN_OK;
}

/* One adapter for many registrations: the entry its call runs for, as its registry id. */
static cn_status fn_which(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)exec_func_id(ctx->funcs, ctx->entry)};
    return CN_OK;
}

static void funcs_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    // NOLINTNEXTLINE(performance-no-int-to-ptr): the test registers into its own table
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const struct func_entry *entry = nullptr;
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"ABS", 3}, 1, &entry) == CN_OK && entry != nullptr);
    CN_CHECK(exec_func_get(funcs, exec_func_id(funcs, entry)) == entry);
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"abs", 3}, 2, &entry) == CN_ERR_NOT_FOUND);
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"db.analyze", 10}, 0, &entry) == CN_OK);
    CN_CHECK(entry->kind == FUNC_PROCEDURE_OPERATOR && entry->op_kind == PLAN_OP_ANALYZE &&
             entry->side_effect == FUNC_FX_WRITES);
    CN_CHECK(exec_func_find(funcs, 5, (cn_slice){(const uint8_t *)"db.analyze", 10}, 0, &entry) == CN_ERR_NOT_FOUND);

    const struct func_entry twice = {.name = "twice",
                                     // NOLINTNEXTLINE(performance-no-int-to-ptr): a function pointer by contract
                                     .impl = (const void *)(uintptr_t)fn_twice,
                                     .name_len = 5,
                                     .langs = 1u << 1,
                                     .arg_types = {1u << FMT_TAG_INTEGER},
                                     .result_types = 1u << FMT_TAG_INTEGER,
                                     .argc_min = 1,
                                     .argc_max = 1,
                                     .kind = FUNC_SCALAR,
                                     .flags = FUNC_DETERMINISTIC};
    CN_CHECK(exec_func_register(funcs, &twice) == CN_OK);
    CN_CHECK(exec_func_register(funcs, &twice) == CN_ERR_ARGUMENT);
    struct func_entry clash = twice;
    clash.name = "Coalesce";
    clash.name_len = 8;
    CN_CHECK(exec_func_register(funcs, &clash) == CN_ERR_ARGUMENT);
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"Twice", 5}, 1, &entry) == CN_OK);
    uint32_t id = exec_func_id(funcs, entry);
    CN_CHECK(exec_func_get(funcs, id) == entry && exec_func_get(funcs, id + 1) == nullptr);

    /* Registrations past one slab: every entry keeps its id and its place. */
    enum : uint32_t { MANY = 1500 };
    static char many_names[MANY][8];
    for (uint32_t i = 0; i < MANY; i++) {
        struct func_entry host = twice;
        (void)snprintf(many_names[i], sizeof many_names[i], "h%05u", i);
        host.name = many_names[i];
        host.name_len = 6;
        // NOLINTNEXTLINE(performance-no-int-to-ptr): a function pointer by contract
        host.impl = (const void *)(uintptr_t)fn_which;
        CN_CHECK(exec_func_register(funcs, &host) == CN_OK);
    }
    CN_CHECK(exec_func_get(funcs, id) == entry && exec_func_get(funcs, id + MANY + 1) == nullptr);
    for (uint32_t i = 0; i < MANY; i += 7) {
        const struct func_entry *host = nullptr;
        CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)many_names[i], 6}, 1, &host) == CN_OK);
        CN_CHECK(exec_func_id(funcs, host) == id + 1 + i && exec_func_get(funcs, id + 1 + i) == host);
    }

    /* A failing call names its function for the error tables. */
    CN_CHECK(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"abs", 3}, 1, &entry) == CN_OK);
    plan_ref abs_min = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(funcs, entry), 0, 1,
                                      exec_test_int(&fixture, INT64_MIN));
    struct exec_expr compiled;
    val_ref value;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, abs_min) == CN_OK);
    CN_CHECK(exec_expr_eval(&compiled, nullptr, 0, &value) == CN_ERR_ARGUMENT &&
             strcmp(fixture.ctx.error_func, "abs") == 0);
    CN_CHECK(fixture.ctx.func.len == 0);
    exec_expr_close(&compiled);

    /* A host function called through an expression. */
    plan_ref call = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, id, 0, 1, exec_test_int(&fixture, 21));
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, call) == CN_OK);
    CN_CHECK(exec_expr_eval(&compiled, nullptr, 0, &value) == CN_OK && value.tag == FMT_TAG_INTEGER && value.u.i == 42);
    exec_expr_close(&compiled);

    /* A call runs with its own entry in the context, and leaves none behind. */
    call = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, id + 1 + 1000, 0, 1, exec_test_int(&fixture, 0));
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, call) == CN_OK);
    CN_CHECK(exec_expr_eval(&compiled, nullptr, 0, &value) == CN_OK && value.tag == FMT_TAG_INTEGER &&
             value.u.i == (int64_t)id + 1 + 1000 && fixture.ctx.entry == nullptr);
    exec_expr_close(&compiled);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_func_registry)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, funcs_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
