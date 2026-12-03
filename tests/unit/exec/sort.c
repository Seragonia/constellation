#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint32_t { ROWS = 20, COLS = 40, TEXT_LEN = 990 };

static struct exec_test fixture;

/* ROWS rows of COLS 990-byte strings, more than a row holds inline, so the batch moves cells to temp large values;
 * column 0 is the row number, or 0 in every row when same_key. */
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
    /* Every row out, also when the stage's last spool read ended in the input slab; then one row kept by TopK and by
     * unique: the records the sorter dropped give their temp large values back. */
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

/* Nodes 1 to 4 with properties (1: 5, 9, 9, 1) and (2: their id), sorted by property 1 descending, then property 2:
 * each key reads the store, whose point reads reuse the worker's decode scratch. */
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
            store_dbl.prop[store_dbl.n_props++] = (struct sd_prop){
                .owner = {.kind = FMT_TAG_NODE, .graph = GRAPH, .node = id},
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
    /* Each key once, at its first row, in key order; with both columns every row stays. */
    CN_CHECK(exec_test_rows(&fixture, distinct_plan(1), 16, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "1,b;2,d;3,a;") == 0);
    CN_CHECK(exec_test_rows(&fixture, distinct_plan(2), 16, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "1,b;1,e;1.0,f;2,d;3,a;3,c;") == 0);
    /* No keys: the whole row is the key. */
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

/* TOPK_ROWS rows of (i * 7919 % TOPK_MOD, i): many equal keys, the id breaks no tie. */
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

/* TOPK_TEXT_ROWS rows of (key, id). Four in five keys are 600 bytes with a 500-byte common prefix, so they compare
 * past the sorter's prefix; the rest are short keys ("z" then three digits) that sort after them. */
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

/* The TopK output is the first limit rows of the full Sort's output, rows and order alike. */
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
