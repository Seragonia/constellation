#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint32_t { ROWS = 20, COLS = 40, TEXT_LEN = 990 };

static struct exec_test fixture;

/* ROWS rows of COLS 990-byte strings, more than a row holds inline, so the batch moves cells to temp large values.
 * Column 0 is the row number, or 0 in every row when same_key. */
static plan_ref wide_input(bool same_key)
{
    static uint32_t tags[COLS + 1];
    static plan_ref cells[ROWS * (COLS + 1)];
    static char text[TEXT_LEN + 1];
    for (uint32_t col = 0; col <= COLS; col++) tags[col] = PLAN_TYPE_ANY_TAGS;
    for (uint32_t row = 0; row < ROWS; row++) {
        cells[(size_t)row * (COLS + 1)] = exec_test_int(&fixture, same_key ? 0 : ROWS - row);
        for (uint32_t col = 1; col <= COLS; col++) {
            memset(text, 'a' + (char)(col % 26), TEXT_LEN);
            snprintf(text, 8, "%03u%03u", row, col);
            text[6] = 'a';
            text[TEXT_LEN] = 0;
            cells[(size_t)row * (COLS + 1) + col] = exec_test_str(&fixture, text);
        }
    }
    return exec_test_values(&fixture, ROWS, COLS + 1, cells, tags);
}

enum : uint8_t { KEEP_ALL, KEEP_TOP, KEEP_UNIQUE };

/* A Sort on column 0 that keeps every row, the first (TopK 1), or one of equal keys (unique). */
static plan_ref sort_plan(uint8_t keep)
{
    bool unique = keep == KEEP_UNIQUE;
    static uint32_t tags[COLS + 1];
    for (uint32_t col = 0; col <= COLS; col++) tags[col] = PLAN_TYPE_ANY_TAGS;
    struct plan_sort_key key = {.expr = exec_test_col(&fixture, 0)};
    plan_ref key_ref = exec_test_object(&fixture, &key, sizeof key);
    struct plan_sort sort = {.keys = exec_test_list(&fixture, 1, &key_ref),
                             .limit = keep == KEEP_TOP ? exec_test_int(&fixture, 1) : 0};
    plan_ref node = exec_test_node(&fixture, keep == KEEP_TOP ? PLAN_OP_TOP_K : PLAN_OP_SORT, wide_input(unique), &sort,
                                   sizeof sort, COLS + 1, tags);
    struct plan_node *pinned = nullptr;
    if (unique && plan_node_pin(&fixture.arena, node, &pinned) == CN_OK) {
        pinned->flags |= PLAN_NODE_SORT_UNIQUE;
        plan_node_unpin(&fixture.arena, node);
    }
    return exec_test_result(&fixture, node, COLS + 1, tags);
}

static void drop_body(void *, uint32_t, int *failed)
{
    static char got[ROWS * COLS * (TEXT_LEN + 1)];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    /* Every row comes out, also when the last spool read of the stage ended in the input slab. Then one row is kept by
     * TopK and by unique, and the records that the sorter dropped give their temp large values back. */
    for (uint8_t keep = KEEP_ALL; keep <= KEEP_UNIQUE; keep++) {
        plan_ref root = sort_plan(keep);
        uint64_t before = exec_lobs_live(fixture.ctx.lobs);
        CN_CHECK(exec_test_rows(&fixture, root, 16, got, sizeof got, &batches) == CN_OK);
        CN_CHECK(strncmp(got, keep == KEEP_UNIQUE ? "0," : "1,", 2) == 0);
        CN_CHECK(keep == KEEP_ALL || strchr(got, ';') == strrchr(got, ';'));
        CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == before);
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_sort_drop_refs)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, drop_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Nodes 1 to 4 with properties (1: 5, 9, 9, 1) and (2: their id), sorted by property 1 descending, then property 2.
 * Each key reads the store, whose point reads reuse the worker's decode scratch. */
static void store_keys_body(void *, uint32_t, int *failed)
{
    enum : uint64_t { GRAPH = 1 };
    static const int64_t first[] = {5, 9, 9, 1};
    const uint32_t tags[] = {1u << FMT_TAG_NODE};
    char got[64];
    uint32_t batches = 0;
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    static uint8_t fake_txn;
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    for (uint64_t id = 1; id <= 4; id++) {
        sd_node_add(GRAPH, id);
        for (uint64_t key = 1; key <= 2; key++)
            store_dbl.prop[store_dbl.n_props++] =
                (struct sd_prop){.owner = {.kind = FMT_TAG_NODE, .graph = GRAPH, .node = id},
                                 .key = key,
                                 .v = {.tag = FMT_TAG_INTEGER, .u.i = key == 1 ? first[id - 1] : (int64_t)id},
                                 .live = true};
    }
    struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .graph = GRAPH};
    plan_ref input = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &scan, sizeof scan, 1, tags);
    plan_ref key_refs[2];
    for (uint32_t i = 0; i < 2; i++) {
        struct plan_sort_key key = {
            .expr = exec_test_expr(&fixture, PLAN_EXPR_PROP, 0, i + 1, 0, 1, exec_test_col(&fixture, 0)),
            .descending = i == 0};
        key_refs[i] = exec_test_object(&fixture, &key, sizeof key);
    }
    struct plan_sort sort = {.keys = exec_test_list(&fixture, 2, key_refs)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_SORT, input, &sort, sizeof sort, 1, tags);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, node, 1, tags), 16, got, sizeof got, &batches) ==
             CN_OK);
    CN_CHECK(strcmp(got, "n2;n3;n1;n4;") == 0);
    CN_CHECK(exec_test_close(&fixture));
    sd_reset();
}

CN_TEST(u_exec_sort_store_keys)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, store_keys_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* (k, v) rows with repeated keys, one of them the float 1.0, which equals 1. */
static plan_ref distinct_plan(uint32_t n_keys)
{
    static const uint32_t tags[] = {PLAN_TYPE_ANY_TAGS, 1u << FMT_TAG_STRING};
    static const int64_t keys[] = {3, 1, 3, 2, 1, 0};
    static const char *const names[] = {"a", "b", "c", "d", "e", "f"};
    plan_ref cells[12] = {0};
    for (uint32_t row = 0; row < 6; row++) {
        cells[(size_t)2 * row] = row == 5 ? exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = 1.0})
                                          : exec_test_int(&fixture, keys[row]);
        cells[(size_t)2 * row + 1] = exec_test_str(&fixture, names[row]);
    }
    const plan_ref exprs[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1)};
    struct plan_distinct params = {.keys = exec_test_list(&fixture, n_keys, exprs)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_DISTINCT, exec_test_values(&fixture, 6, 2, cells, tags), &params,
                                   sizeof params, 2, tags);
    return exec_test_result(&fixture, node, 2, tags);
}

static void distinct_body(void *, uint32_t, int *failed)
{
    char got[128];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    /* Each key once, at its first row, in key order. With both columns every row stays. */
    CN_CHECK(exec_test_rows(&fixture, distinct_plan(1), 16, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "1,b;2,d;3,a;") == 0);
    CN_CHECK(exec_test_rows(&fixture, distinct_plan(2), 16, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "1,b;1,e;1.0,f;2,d;3,a;3,c;") == 0);
    /* No keys: whole row is the key. */
    CN_CHECK(exec_test_rows(&fixture, distinct_plan(0), 16, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "1,b;1,e;1.0,f;2,d;3,a;3,c;") == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_distinct_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, distinct_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

enum : uint32_t { TOPK_ROWS = 5000, TOPK_MOD = 37, TOPK_TEXT_ROWS = 1000, TOPK_TEXT = 600, TOPK_PREFIX = 500 };
enum : uint8_t { TOPK_ASC, TOPK_DESC, TOPK_TWO };

static char topk_full[TOPK_TEXT_ROWS * (TOPK_TEXT + 16)];
static char topk_part[TOPK_TEXT_ROWS * (TOPK_TEXT + 16)];

/* TOPK_ROWS rows of (i * 7919 % TOPK_MOD, i): many keys are equal, and the id breaks no tie. */
static plan_ref topk_ints(void)
{
    static plan_ref cells[TOPK_ROWS * 2];
    static const uint32_t tags[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    for (uint32_t row = 0; row < TOPK_ROWS; row++) {
        cells[(size_t)2 * row] = exec_test_int(&fixture, (int64_t)((row * 7919u) % TOPK_MOD));
        cells[(size_t)2 * row + 1] = exec_test_int(&fixture, row);
    }
    return exec_test_values(&fixture, TOPK_ROWS, 2, cells, tags);
}

/* TOPK_TEXT_ROWS rows of (key, id). Four in five keys are 600 bytes with a 500-byte common prefix, so they compare past
 * the sorter's prefix. The rest are short keys ("z" then three digits) that sort after them. */
static plan_ref topk_text(void)
{
    static plan_ref cells[TOPK_TEXT_ROWS * 2];
    static const uint32_t tags[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    static char text[TOPK_TEXT + 1];
    for (uint32_t row = 0; row < TOPK_TEXT_ROWS; row++) {
        if (row % 5 == 0) {
            snprintf(text, sizeof text, "z%03u", (row * 7u) % TOPK_MOD);
        } else {
            memset(text, 'a', TOPK_TEXT);
            snprintf(text + TOPK_PREFIX, TOPK_TEXT - TOPK_PREFIX + 1, "%03u", (row * 7u) % TOPK_MOD);
            text[TOPK_TEXT] = 0;
        }
        cells[(size_t)2 * row] = exec_test_str(&fixture, text);
        cells[(size_t)2 * row + 1] = exec_test_int(&fixture, row);
    }
    return exec_test_values(&fixture, TOPK_TEXT_ROWS, 2, cells, tags);
}

/* A Sort (or TopK at limit) of input on its keys: ascending or descending on column 0, or column 0 ascending then
 * column 1 descending. */
static plan_ref topk_sort(plan_ref input, uint8_t order, uint64_t limit, bool top)
{
    static const uint32_t tags[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    struct plan_sort_key keys[2] = {{.expr = exec_test_col(&fixture, 0), .descending = order == TOPK_DESC},
                                    {.expr = exec_test_col(&fixture, 1), .descending = true}};
    plan_ref refs[2] = {exec_test_object(&fixture, &keys[0], sizeof keys[0]),
                        exec_test_object(&fixture, &keys[1], sizeof keys[1])};
    struct plan_sort sort = {.keys = exec_test_list(&fixture, order == TOPK_TWO ? 2 : 1, refs),
                             .limit = top ? exec_test_int(&fixture, (int64_t)limit) : 0};
    plan_ref node = exec_test_node(&fixture, top ? PLAN_OP_TOP_K : PLAN_OP_SORT, input, &sort, sizeof sort, 2, tags);
    return exec_test_result(&fixture, node, 2, tags);
}

static uint32_t topk_count(const char *s)
{
    uint32_t n = 0;
    for (; *s != 0; s++) n += *s == ';';
    return n;
}

/* The TopK output is the first limit rows of the full Sort's output, in rows and order alike. */
static void topk_match(int *failed, plan_ref (*input)(void), uint32_t rows, uint8_t order)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, topk_sort(input(), order, 0, false), 64, topk_full, sizeof topk_full, &batches) ==
             CN_OK);
    static const uint64_t limits[] = {1, 10, 300, 1000};
    for (uint32_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        uint64_t limit = limits[i];
        CN_CHECK(exec_test_rows(&fixture, topk_sort(input(), order, limit, true), 64, topk_part, sizeof topk_part,
                                &batches) == CN_OK);
        CN_CHECK(strncmp(topk_full, topk_part, strlen(topk_part)) == 0);
        CN_CHECK(topk_count(topk_part) == (limit < rows ? limit : rows));
    }
}

static void topk_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    for (uint8_t order = TOPK_ASC; order <= TOPK_TWO; order++) topk_match(failed, topk_ints, TOPK_ROWS, order);
    for (uint8_t order = TOPK_ASC; order <= TOPK_DESC; order++) topk_match(failed, topk_text, TOPK_TEXT_ROWS, order);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_topk_heap)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, topk_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A TopK over integer vectors keeps the same rows, in the same order, as over the same data in cell columns.
 * VEC_HEAP_SLOTS is HEAP_SLOTS of exec_ops.c: the largest limit that a sort keeps in its heap. */
enum : uint32_t {
    VEC_ROWS = 5000,
    VEC_COLS = 4,
    VEC_TEXT = 1 << 19,
    VEC_HEAP_SLOTS = (EXEC_KEY_WINDOW + 8 - EXEC_KEY_WINDOW / 4) / (192 + 1),
    VEC_CELL_LAYOUT = EXEC_COL_CELL,
    VEC_INT_LAYOUT = EXEC_COL_FIXED8 | (FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT) << 8
};
enum : uint8_t { VEC_TIES, VEC_FEW, VEC_EDGE, VEC_EQUAL, VEC_ASC, VEC_DESC, VEC_NULLS };
struct vec_case {
    uint8_t gen;
    uint8_t n_keys;
    uint8_t desc; /* bit i: key i descending */
    bool filtered;
};
static const struct vec_case vec_cases[] = {
    {VEC_TIES, 1, 0, false},  {VEC_TIES, 1, 1, false},  {VEC_FEW, 2, 1, false},   {VEC_FEW, 3, 2, false},
    {VEC_EDGE, 2, 1, false},  {VEC_NULLS, 2, 2, false}, {VEC_NULLS, 2, 1, false}, {VEC_NULLS, 1, 1, false},
    {VEC_EQUAL, 2, 1, false}, {VEC_ASC, 1, 0, false},   {VEC_DESC, 1, 0, false},  {VEC_TIES, 2, 2, true},
};
static plan_ref vec_cells[VEC_ROWS * VEC_COLS];

/* The integer of row in column col for gen. The last column is the row number. */
static int64_t vec_value(uint8_t gen, uint32_t col, uint32_t row, bool *null)
{
    static const uint32_t ties[3] = {37, 41, 13}, few[3] = {5, 97, 7};
    static const int64_t edges[5] = {INT64_MIN, INT64_MAX, -1, 0, 1};
    *null = false;
    if (col == VEC_COLS - 1) return row;
    switch (gen) {
    case VEC_TIES: return (int64_t)(row * (7919u + 1000u * col) % ties[col]);
    case VEC_FEW: return (int64_t)(row * (7919u + 1000u * col) % few[col]);
    case VEC_EDGE: return edges[(row * 7u + col) % 5];
    case VEC_ASC: return col == 0 ? (int64_t)row : (int64_t)(row * 31u % 41u);
    case VEC_DESC: return col == 0 ? (int64_t)(VEC_ROWS - row) : (int64_t)(row * 31u % 41u);
    case VEC_NULLS: *null = col == 0 && row % 3 == 0; return (int64_t)(row * 7919u % 37u);
    default: return 0;
    }
}

static void vec_fill(uint8_t gen)
{
    for (uint32_t row = 0; row < VEC_ROWS; row++)
        for (uint32_t col = 0; col < VEC_COLS; col++) {
            bool null = false;
            const int64_t value = vec_value(gen, col, row, &null);
            const val_ref cell =
                null ? (val_ref){.tag = FMT_TAG_NULL} : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = value};
            vec_cells[(size_t)row * VEC_COLS + col] = exec_test_const(&fixture, &cell);
        }
}

/* The cells as a Values: integer vectors, or cell columns when cells. When filtered, a Filter keeps every third row. */
static plan_ref vec_input(bool cells, bool filtered)
{
    uint32_t tags[VEC_COLS];
    for (uint32_t col = 0; col < VEC_COLS; col++)
        tags[col] = 1u << FMT_TAG_INTEGER | (cells ? 1u << FMT_TAG_STRING : 0);
    plan_ref root = exec_test_values(&fixture, VEC_ROWS, VEC_COLS, vec_cells, tags);
    if (!filtered) return root;
    plan_ref mod = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 0, 0, 2,
                                  exec_test_col(&fixture, VEC_COLS - 1), exec_test_int(&fixture, 3));
    struct plan_filter params = {.predicate = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, mod,
                                                             exec_test_int(&fixture, 0))};
    return exec_test_node(&fixture, PLAN_OP_FILTER, root, &params, sizeof params, VEC_COLS, tags);
}

/* A Sort (TopK when top) of input on n_keys columns from first_col, descending where desc has the bit. */
static plan_ref vec_sort(plan_ref input, uint32_t first_col, uint32_t n_keys, uint8_t desc, uint64_t limit, bool top,
                         uint32_t n_cols, const uint32_t *tags)
{
    plan_ref refs[3] = {0, 0, 0};
    for (uint32_t i = 0; i < n_keys; i++) {
        struct plan_sort_key key = {.expr = exec_test_col(&fixture, first_col + i),
                                    .descending = (uint8_t)((desc >> i) & 1u)};
        refs[i] = exec_test_object(&fixture, &key, sizeof key);
    }
    struct plan_sort sort = {.keys = exec_test_list(&fixture, n_keys, refs),
                             .limit = top ? exec_test_int(&fixture, (int64_t)limit) : 0};
    plan_ref node =
        exec_test_node(&fixture, top ? PLAN_OP_TOP_K : PLAN_OP_SORT, input, &sort, sizeof sort, n_cols, tags);
    return exec_test_result(&fixture, node, n_cols, tags);
}

/* The layouts (kind, then flags above 8 bits) of column col in the first n result batches of root. Returns their
 * number. */
static uint32_t vec_batch_layouts(plan_ref root, uint32_t col, uint32_t *layouts, uint32_t n)
{
    struct exec_stmt stmt;
    uint32_t got = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, 64);
    while (got < n && (status == CN_OK || status == CN_PENDING || status == CN_WAIT)) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        layouts[got++] = (uint32_t)exec_col_kind_of(slab.ptr, col) | (uint32_t)exec_col_flags_of(slab.ptr, col) << 8;
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    return got;
}

/* The cell reference is the full Sort of the cells, and a TopK is its first rows (u_exec_topk_heap). */
static void vec_case_check(const struct vec_case *c, int *failed)
{
    static char got[VEC_TEXT], want[VEC_TEXT];
    static const uint32_t tags[VEC_COLS] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS,
                                            PLAN_TYPE_ANY_TAGS};
    static const uint64_t limits[] = {1, 10, VEC_HEAP_SLOTS, 300};
    const uint64_t rows = c->filtered ? (VEC_ROWS + 2) / 3 : VEC_ROWS;
    uint32_t layouts[1] = {0};
    uint32_t batches = 0;
    vec_fill(c->gen);
    plan_ref vectors = vec_input(false, c->filtered), cells = vec_input(true, c->filtered);
    CN_CHECK(vec_batch_layouts(vectors, 0, layouts, 1) == 1 && layouts[0] == VEC_INT_LAYOUT);
    CN_CHECK(vec_batch_layouts(cells, 0, layouts, 1) == 1 && layouts[0] == VEC_CELL_LAYOUT);
    CN_CHECK(exec_test_rows(&fixture, vec_sort(cells, 0, c->n_keys, c->desc, 0, false, VEC_COLS, tags), 64, want,
                            sizeof want, &batches) == CN_OK);
    for (uint32_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        CN_CHECK(exec_test_rows(&fixture, vec_sort(vectors, 0, c->n_keys, c->desc, limits[i], true, VEC_COLS, tags), 64,
                                got, sizeof got, &batches) == CN_OK);
        CN_CHECK(strncmp(want, got, strlen(got)) == 0);
        CN_CHECK(topk_count(got) == (limits[i] < rows ? limits[i] : rows));
    }
}

static void vec_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    static char got[VEC_TEXT], want[VEC_TEXT];
    const uint32_t fixed[] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER};
    const uint32_t cells[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    for (int64_t i = 0; i < VEC_ROWS; i++) {
        vec_cells[2 * i] = exec_test_int(&fixture, i % 23 - 11);
        vec_cells[2 * i + 1] = exec_test_int(&fixture, i ? 2500 - i : INT64_MIN);
    }
    for (uint32_t n = 1; n <= 2; n++) {
        uint32_t batches = 0;
        plan_ref a = exec_test_values(&fixture, VEC_ROWS, 2, vec_cells, cells);
        plan_ref b = exec_test_values(&fixture, VEC_ROWS, 2, vec_cells, fixed);
        CN_CHECK(exec_test_rows(&fixture, vec_sort(a, 0, n, 1, 0, false, 2, cells), 64, want, sizeof want, &batches) ==
                 CN_OK);
        CN_CHECK(exec_test_rows(&fixture, vec_sort(b, 0, n, 1, 0, false, 2, cells), 64, got, sizeof got, &batches) ==
                     CN_OK &&
                 batches > 1 && strcmp(want, got) == 0);
    }
    for (uint32_t i = 0; i < sizeof vec_cases / sizeof vec_cases[0]; i++) vec_case_check(&vec_cases[i], failed);
    CN_CHECK(exec_test_close(&fixture));
}

/* Nodes 1 to VEC_NODES with an integer property 2 * id, except node VEC_FLOAT_NODE, whose property is the float 100.5.
 * The Scan gives that property as integer vectors in its first two batches and as cell columns from the third on. The
 * float, below the heap's largest integer, enters the heap without integer values. The TopK on it is the first rows of
 * a full Sort. */
enum : uint64_t { VEC_GRAPH = 7, VEC_NUM = 61, VEC_EVERY = 63, VEC_NODES = 3000, VEC_FLOAT_NODE = 1500 };
static uint8_t vec_txn;

static void vec_prop(uint64_t id, uint64_t key, val_ref v)
{
    store_dbl.prop[store_dbl.n_props++] = (struct sd_prop){
        .owner = {.kind = FMT_TAG_NODE, .graph = VEC_GRAPH, .node = id}, .key = key, .v = v, .live = true};
}

static plan_ref vec_scan(const uint32_t *tags)
{
    const uint64_t keys[] = {VEC_NUM, VEC_EVERY};
    struct plan_scan params = {.element = PLAN_ELEMENT_NODE, .graph = VEC_GRAPH};
    for (uint32_t i = 0; i < 2; i++) CN_ASSERT(plan_list_append(&fixture.arena, &params.props, keys[i]) == CN_OK);
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &params, sizeof params, 3, tags);
    struct plan_physical physical = {.min_slabs = (uint16_t)(2 + 1 + 2 * 2)};
    struct plan_node *pinned = nullptr;
    CN_ASSERT(plan_node_pin(&fixture.arena, root, &pinned) == CN_OK);
    pinned->physical = exec_test_object(&fixture, &physical, sizeof physical);
    plan_node_unpin(&fixture.arena, root);
    return root;
}

static void vec_scan_body(void *, uint32_t, int *failed)
{
    static char got[VEC_TEXT], want[VEC_TEXT];
    static const uint32_t tags[3] = {1u << FMT_TAG_NODE, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    static const uint64_t limits[] = {1, 10, VEC_HEAP_SLOTS, 300};
    uint32_t layouts[3] = {0, 0, 0};
    uint32_t batches = 0;
    sd_reset();
    for (uint64_t id = 1; id <= VEC_NODES; id++) {
        sd_node_add(VEC_GRAPH, id);
        vec_prop(id, VEC_EVERY, (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(7 * id)});
        vec_prop(id, VEC_NUM,
                 id == VEC_FLOAT_NODE ? (val_ref){.tag = FMT_TAG_FLOAT, .u.f = 100.5}
                                      : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(2 * id)});
    }
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&vec_txn;
    CN_CHECK(vec_batch_layouts(vec_scan(tags), 1, layouts, 3) == 3);
    CN_CHECK(layouts[0] == VEC_INT_LAYOUT && layouts[1] == VEC_INT_LAYOUT && layouts[2] == VEC_CELL_LAYOUT);
    CN_CHECK(exec_test_rows(&fixture, vec_sort(vec_scan(tags), 1, 1, 0, 0, false, 3, tags), 64, want, sizeof want,
                            &batches) == CN_OK);
    for (uint32_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        CN_CHECK(exec_test_rows(&fixture, vec_sort(vec_scan(tags), 1, 1, 0, limits[i], true, 3, tags), 64, got,
                                sizeof got, &batches) == CN_OK);
        CN_CHECK(strncmp(want, got, strlen(got)) == 0);
        CN_CHECK(topk_count(got) == (limits[i] < VEC_NODES ? limits[i] : VEC_NODES));
    }
    CN_CHECK(exec_test_close(&fixture));
    sd_reset();
}

CN_TEST(u_exec_topk_vectors_equal)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, vec_body);
    ok = ok && exec_test_run(&fixture, vec_scan_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Rows of (id, then KEY_COLS strings of KEY_TEXT bytes): the key is the list of those strings, 39,600 bytes, past the
 * sorter's window. Rows 0, 1 and 3 have equal keys; row 2 differs from them only in the last byte of the last string.
 */
enum : uint32_t { KEY_COLS = 40, KEY_TEXT = 990, KEY_ROWS = 4 };

static plan_ref long_key_plan(bool unique)
{
    static plan_ref cells[KEY_ROWS * (KEY_COLS + 1)];
    static uint32_t tags[KEY_COLS + 1];
    static char text[KEY_TEXT + 1];
    plan_ref items[KEY_COLS];
    for (uint32_t col = 0; col <= KEY_COLS; col++) tags[col] = PLAN_TYPE_ANY_TAGS;
    for (uint32_t row = 0; row < KEY_ROWS; row++) {
        cells[(size_t)row * (KEY_COLS + 1)] = exec_test_int(&fixture, row);
        for (uint32_t col = 1; col <= KEY_COLS; col++) {
            memset(text, 'a', KEY_TEXT);
            text[KEY_TEXT] = 0;
            if (row == 2 && col == KEY_COLS) text[KEY_TEXT - 1] = 'b';
            cells[(size_t)row * (KEY_COLS + 1) + col] = exec_test_str(&fixture, text);
        }
    }
    plan_ref input = exec_test_values(&fixture, KEY_ROWS, KEY_COLS + 1, cells, tags);
    for (uint32_t i = 0; i < KEY_COLS; i++) items[i] = exec_test_col(&fixture, i + 1);
    struct plan_expr list = {.kind = PLAN_EXPR_LIST, .child_count = KEY_COLS};
    list.children = exec_test_list(&fixture, KEY_COLS, items);
    struct plan_sort_key key = {.expr = exec_test_object(&fixture, &list, sizeof list)};
    plan_ref key_ref = exec_test_object(&fixture, &key, sizeof key);
    struct plan_sort sort = {.keys = exec_test_list(&fixture, 1, &key_ref)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_SORT, input, &sort, sizeof sort, KEY_COLS + 1, tags);
    struct plan_node *pinned = nullptr;
    if (unique && plan_node_pin(&fixture.arena, node, &pinned) == CN_OK) {
        pinned->flags |= PLAN_NODE_SORT_UNIQUE;
        plan_node_unpin(&fixture.arena, node);
    }
    return exec_test_result(&fixture, node, KEY_COLS + 1, tags);
}

static void long_key_body(void *, uint32_t, int *failed)
{
    static char got[KEY_ROWS * (KEY_COLS + 1) * (KEY_TEXT + 1) + 64];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    /* Unique keeps the first row of the equal keys (seq order) and the row whose key differs in its last byte. */
    CN_CHECK(exec_test_rows(&fixture, long_key_plan(true), 16, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(topk_count(got) == 2 && strncmp(got, "0,", 2) == 0 && strstr(got, ";2,") != nullptr);
    CN_CHECK(exec_test_rows(&fixture, long_key_plan(false), 16, got, sizeof got, &batches) == CN_OK);
    const char *second = strstr(got, ";1,"), *third = strstr(got, ";3,"), *last = strstr(got, ";2,");
    CN_CHECK(topk_count(got) == KEY_ROWS && strncmp(got, "0,", 2) == 0 && second != nullptr && third != nullptr &&
             last != nullptr && second < third && third < last);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_sort_long_keys)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, long_key_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
