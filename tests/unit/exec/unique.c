#include "cn_test.h"
#include "exec_test.h"

static struct exec_test fixture;
enum : uint32_t { ROWS = 5, COLS = 4 };

/* A relationship of graph g with id rel_id between nodes 1 and 2. */
static plan_ref rel(uint64_t graph, uint64_t rel_id)
{
    const val_ref value = exec_element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){graph, 1, 9, 2, rel_id}, 5);
    return exec_test_const(&fixture, &value);
}

static plan_ref rels(uint32_t n, const plan_ref *items)
{
    struct plan_expr list = {.kind = PLAN_EXPR_LIST, .child_count = n, .children = exec_test_list(&fixture, n, items)};
    return exec_test_object(&fixture, &list, sizeof list);
}

enum : uint32_t { CHAIN_ROWS = 2500, CHAIN_TEXT = 1 << 16 };

/* UniqueRels and a Filter, neither the last operator of its stage: 2,500 rows (more than one batch) of an integer and
 * two relationships, the second the first in every third row, which UniqueRels drops; the Filter keeps the even ones.
 */
static void unique_chain(int *failed)
{
    static plan_ref cells[CHAIN_ROWS * 3];
    static char want[CHAIN_TEXT];
    static char got[CHAIN_TEXT];
    const uint32_t tags[3] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_RELATIONSHIP, 1u << FMT_TAG_RELATIONSHIP};
    for (uint32_t i = 0; i < CHAIN_ROWS; i++) {
        cells[3 * i] = exec_test_int(&fixture, i);
        cells[3 * i + 1] = rel(1, 1);
        cells[3 * i + 2] = rel(1, i % 3 == 0 ? 1u : 2u);
    }
    plan_ref root = exec_test_values(&fixture, CHAIN_ROWS, 3, cells, tags);
    struct plan_unique_rels unique = {.columns = exec_test_list(&fixture, 2, (const plan_ref[]){1, 2})};
    root = exec_test_node(&fixture, PLAN_OP_UNIQUE_RELS, root, &unique, sizeof unique, 3, tags);
    plan_ref parity = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 0, 0, 2, exec_test_col(&fixture, 0),
                                     exec_test_int(&fixture, 2));
    struct plan_filter filter = {.predicate = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, parity,
                                                             exec_test_int(&fixture, 0))};
    root = exec_test_node(&fixture, PLAN_OP_FILTER, root, &filter, sizeof filter, 3, tags);
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 3, tags), 40, got, sizeof got, &batches) ==
             CN_OK);
    size_t len = 0;
    for (uint32_t i = 0; i < CHAIN_ROWS; i++)
        if (i % 3 != 0 && i % 2 == 0) len += (size_t)snprintf(want + len, sizeof want - len, "%u,r1,r2;", i);
    CN_CHECK(strcmp(got, want) == 0 && len > 0);
}

static void unique_body(void *, uint32_t, int *failed)
{
    char text[64];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null_value = {.tag = FMT_TAG_NULL};
    const plan_ref none = exec_test_const(&fixture, &null_value);
    /* Row k: its number, then two relationships and a list of them. Rows 2, 3 and 4 repeat one. */
    const plan_ref cells[ROWS * COLS] = {
        exec_test_int(&fixture, 1), rel(1, 1), rel(1, 2), rels(1, (plan_ref[]){rel(1, 3)}),
        exec_test_int(&fixture, 2), rel(1, 1), rel(1, 1), rels(0, nullptr),
        exec_test_int(&fixture, 3), rel(1, 1), rel(1, 2), rels(2, (plan_ref[]){rel(1, 3), rel(1, 2)}),
        exec_test_int(&fixture, 4), rel(1, 1), none,      rels(2, (plan_ref[]){rel(1, 2), rel(1, 2)}),
        exec_test_int(&fixture, 5), rel(1, 7), rel(2, 7), none,
    };
    const uint32_t any = PLAN_TYPE_ANY_TAGS;
    const uint32_t tags[COLS] = {1u << FMT_TAG_INTEGER, any, any, any};
    plan_ref root = exec_test_values(&fixture, ROWS, COLS, cells, tags);
    struct plan_unique_rels unique = {.columns = exec_test_list(&fixture, 3, (const plan_ref[]){1, 2, 3})};
    root = exec_test_node(&fixture, PLAN_OP_UNIQUE_RELS, root, &unique, sizeof unique, COLS, tags);
    struct plan_project number = {.items = exec_test_list(&fixture, 1, (plan_ref[]){exec_test_col(&fixture, 0)})};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &number, sizeof number, 1, tags);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 1, tags), 40, text, sizeof text, &batches) ==
             CN_OK);
    CN_CHECK(strcmp(text, "1;5;") == 0);
    /* Three relationship columns, compared in place: row 2 repeats one, row 3 repeats one across the first and the
     * last, row 4 holds a null between two different ones, and row 5 holds the same id in two graphs. */
    const plan_ref typed[ROWS * COLS] = {
        exec_test_int(&fixture, 1), rel(1, 1), rel(1, 2), rel(1, 3),
        exec_test_int(&fixture, 2), rel(1, 1), rel(1, 1), rel(1, 3),
        exec_test_int(&fixture, 3), rel(1, 4), rel(1, 2), rel(1, 4),
        exec_test_int(&fixture, 4), rel(1, 1), none,      rel(1, 2),
        exec_test_int(&fixture, 5), rel(1, 7), rel(2, 7), rel(3, 7),
    };
    const uint32_t rel_tag = 1u << FMT_TAG_RELATIONSHIP | 1u << FMT_TAG_NULL;
    const uint32_t rel_tags[COLS] = {1u << FMT_TAG_INTEGER, rel_tag, rel_tag, rel_tag};
    root = exec_test_values(&fixture, ROWS, COLS, typed, rel_tags);
    root = exec_test_node(&fixture, PLAN_OP_UNIQUE_RELS, root, &unique, sizeof unique, COLS, rel_tags);
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &number, sizeof number, 1, tags);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 1, tags), 40, text, sizeof text, &batches) ==
             CN_OK);
    CN_CHECK(strcmp(text, "1;4;5;") == 0);
    unique_chain(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_unique_rels)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, unique_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
