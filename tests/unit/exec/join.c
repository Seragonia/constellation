#include "cn_test.h"
#include "exec_test.h"

#include <stdlib.h>

enum : uint32_t { INT_TAGS = 1u << FMT_TAG_INTEGER, NULL_KEY = UINT32_MAX, UNBOUND_KEY = UINT32_MAX - 1 };

static struct exec_test fixture;

static plan_ref cell(uint32_t value)
{
    if (value == NULL_KEY) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
    if (value == UNBOUND_KEY) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_UNBOUND});
    return exec_test_int(&fixture, value);
}

/* Lets every output column of node hold unbound. */
static void may_be_unbound(plan_ref node)
{
    struct plan_node copy;
    CN_ASSERT(exec_node_get(&fixture.ctx, node, &copy) == CN_OK);
    uint64_t count = 0;
    CN_ASSERT(plan_list_count(&fixture.arena, copy.columns, &count) == CN_OK);
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_column *col = nullptr;
        CN_ASSERT(plan_list_get(&fixture.arena, copy.columns, i, &ref) == CN_OK);
        CN_ASSERT(plan_arena_pin(&fixture.arena, ref, (void **)&col) == CN_OK);
        col->type.flags |= PLAN_TYPE_MAY_BE_UNBOUND;
        col->type.tags |= 1u << FMT_TAG_UNBOUND;
        plan_arena_unpin(&fixture.arena, ref);
    }
}

/* Values of (key, id) rows. */
static plan_ref side(uint32_t n_rows, const uint32_t *rows, bool unbound)
{
    const uint32_t tags[] = {INT_TAGS, INT_TAGS};
    plan_ref cells[2 * 8] = {0};
    for (uint32_t i = 0; i < 2 * n_rows; i++) cells[i] = cell(rows[i]);
    plan_ref node = exec_test_values(&fixture, n_rows, 2, cells, tags);
    if (unbound) may_be_unbound(node);
    return node;
}

/* Join of left and right on left column 0 = right column 0, then Result over its columns. */
static plan_ref join_plan(plan_ref left, plan_ref right, uint8_t kind, uint8_t rule, plan_ref predicate)
{
    const uint32_t tags[] = {INT_TAGS, INT_TAGS, INT_TAGS, INT_TAGS};
    bool pairs = kind == PLAN_JOIN_INNER || kind == PLAN_JOIN_LEFT || kind == PLAN_JOIN_FULL;
    bool marked = kind == PLAN_JOIN_MARK || kind == PLAN_JOIN_COUNT;
    uint32_t n_out = pairs ? 4 : marked ? 3 : 2;
    const uint32_t mark_tags[] = {INT_TAGS, INT_TAGS,
                                  kind == PLAN_JOIN_MARK ? 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE : INT_TAGS};
    const uint32_t *out_tags = marked ? mark_tags : tags;
    struct plan_join params = {.left_keys = exec_test_list(&fixture, 1, (plan_ref[]){exec_test_col(&fixture, 0)}),
                               .right_keys = exec_test_list(&fixture, 1, (plan_ref[]){exec_test_col(&fixture, 2)}),
                               .predicate = predicate,
                               .mark_col = 2,
                               .missing_rule = rule};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_JOIN, left, &params, sizeof params, n_out, out_tags);
    struct plan_node *pinned = nullptr;
    CN_ASSERT(plan_node_child_add(&fixture.arena, node, right) == CN_OK);
    CN_ASSERT(plan_node_pin(&fixture.arena, node, &pinned) == CN_OK);
    pinned->join_kind = kind;
    plan_node_unpin(&fixture.arena, node);
    plan_ref root = exec_test_result(&fixture, node, n_out, out_tags);
    if (rule == PLAN_UNBOUND_COMPATIBLE) {
        may_be_unbound(node);
        may_be_unbound(root);
    }
    return root;
}

static bool rows_are(plan_ref root, const char *want)
{
    char text[2048];
    uint32_t batches = 0;
    cn_status status = exec_test_rows(&fixture, root, 40, text, sizeof text, &batches);
    bool same = status == CN_OK && strcmp(text, want) == 0;
    if (!same) printf("  status %d got %s\n  want %s\n", (int)status, text, want);
    return same;
}

static const uint32_t left_rows[] = {1, 10, 2, 11, 2, 12, 4, 13, NULL_KEY, 14};
static const uint32_t right_rows[] = {2, 20, 2, 21, 3, 22, 4, 23, 4, 24, NULL_KEY, 25};

static plan_ref kind_plan(uint8_t kind, plan_ref predicate)
{
    return join_plan(side(5, left_rows, false), side(6, right_rows, false), kind, PLAN_NULL_NEVER_EQUAL, predicate);
}

static void kinds(int *failed)
{
    const char *pairs = "2,11,2,20;2,11,2,21;2,12,2,20;2,12,2,21;4,13,4,23;4,13,4,24;";
    CN_CHECK(rows_are(kind_plan(PLAN_JOIN_INNER, 0), pairs));
    char want[512];
    snprintf(want, sizeof want, "%s1,10,-,-;-,14,-,-;", pairs);
    CN_CHECK(rows_are(kind_plan(PLAN_JOIN_LEFT, 0), want));
    snprintf(want, sizeof want, "%s1,10,-,-;-,14,-,-;-,-,3,22;-,-,-,25;", pairs);
    CN_CHECK(rows_are(kind_plan(PLAN_JOIN_FULL, 0), want));
    CN_CHECK(rows_are(kind_plan(PLAN_JOIN_SEMI, 0), "2,11;2,12;4,13;"));
    CN_CHECK(rows_are(kind_plan(PLAN_JOIN_ANTI, 0), "1,10;-,14;"));
    CN_CHECK(rows_are(kind_plan(PLAN_JOIN_MARK, 0), "1,10,f;2,11,t;2,12,t;4,13,t;-,14,f;"));
    CN_CHECK(rows_are(kind_plan(PLAN_JOIN_COUNT, 0), "1,10,0;2,11,2;2,12,2;4,13,2;-,14,0;"));
    /* The predicate keeps right ids above 21: left row 11 and 12 lose their pairs and come out unmatched. */
    plan_ref above = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2, exec_test_col(&fixture, 3),
                                    exec_test_int(&fixture, 21));
    CN_CHECK(rows_are(kind_plan(PLAN_JOIN_LEFT, above), "4,13,4,23;4,13,4,24;1,10,-,-;2,11,-,-;2,12,-,-;-,14,-,-;"));
}

/* Rows with an unbound key pair with every compatible row, once: the merge pairs 1 with 1, the nested loop the rest. */
static void unbound(int *failed)
{
    const uint32_t left[] = {1, 10, 2, 11, UNBOUND_KEY, 12};
    const uint32_t right[] = {1, 20, 3, 21, UNBOUND_KEY, 22};
    plan_ref root = join_plan(side(3, left, true), side(3, right, true), PLAN_JOIN_INNER, PLAN_UNBOUND_COMPATIBLE, 0);
    CN_CHECK(rows_are(root, "1,10,1,20;1,10,?28,22;2,11,?28,22;?28,12,1,20;?28,12,3,21;?28,12,?28,22;"));
    root = join_plan(side(3, left, true), side(3, right, true), PLAN_JOIN_FULL, PLAN_UNBOUND_COMPATIBLE, 0);
    CN_CHECK(rows_are(root, "1,10,1,20;1,10,?28,22;2,11,?28,22;?28,12,1,20;?28,12,3,21;?28,12,?28,22;"));
    /* A bound left row whose only match is a right row with an unbound key comes out once, matched (neon 1). */
    const uint32_t one[] = {1, 10};
    const uint32_t others[] = {3, 21, UNBOUND_KEY, 22};
    const struct {
        uint8_t kind;
        const char *want;
    } cases[] = {{PLAN_JOIN_LEFT, "1,10,?28,22;"},
                 {PLAN_JOIN_FULL, "1,10,?28,22;-,-,3,21;"},
                 {PLAN_JOIN_SEMI, "1,10;"},
                 {PLAN_JOIN_ANTI, ""},
                 {PLAN_JOIN_MARK, "1,10,t;"}};
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        CN_CHECK(
            rows_are(join_plan(side(1, one, true), side(2, others, true), cases[i].kind, PLAN_UNBOUND_COMPATIBLE, 0),
                     cases[i].want));
}

/* A group of equal right keys larger than a batch is spilled and replayed for each left row. */
static void long_group(int *failed)
{
    enum : uint32_t { N = 3000 };
    const uint32_t tags[] = {INT_TAGS, INT_TAGS};
    static plan_ref cells[2 * N];
    for (uint32_t i = 0; i < N; i++) {
        cells[(size_t)2 * i] = exec_test_int(&fixture, 7);
        cells[(size_t)2 * i + 1] = exec_test_int(&fixture, i);
    }
    const uint32_t left[] = {7, 1, 7, 2, 8, 3};
    plan_ref right = exec_test_values(&fixture, N, 2, cells, tags);
    plan_ref root = join_plan(side(3, left, false), right, PLAN_JOIN_COUNT, PLAN_NULL_NEVER_EQUAL, 0);
    CN_CHECK(rows_are(root, "7,1,3000;7,2,3000;8,3,0;"));
    static char text[2 * N * 16];
    uint32_t batches = 0;
    root = join_plan(side(3, left, false), right, PLAN_JOIN_INNER, PLAN_NULL_NEVER_EQUAL, 0);
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    uint32_t rows = 0;
    for (const char *at = text; *at != 0; at++) rows += *at == ';';
    CN_CHECK(rows == 2 * N && batches > 1);
    CN_CHECK(strncmp(text, "7,1,7,0;7,1,7,1;", 16) == 0);
}

static void join_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    kinds(failed);
    unbound(failed);
    long_group(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_join_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, join_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Under PLAN_MISSING_UNBOUND the padded side of a LEFT or FULL join reads as unbound. */
static void padding_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    struct plan_sem sem = {.cmp_mode = VAL_CMP_SPARQL_TERM, .missing = PLAN_MISSING_UNBOUND};
    CN_CHECK(plan_sem_set(&fixture.arena, &sem) == CN_OK);
    const uint32_t left[] = {1, 10, 2, 11};
    const uint32_t right[] = {1, 20, 3, 21};
    CN_CHECK(rows_are(join_plan(side(2, left, true), side(2, right, true), PLAN_JOIN_LEFT, PLAN_UNBOUND_COMPATIBLE, 0),
                      "1,10,1,20;2,11,?28,?28;"));
    CN_CHECK(rows_are(join_plan(side(2, left, true), side(2, right, true), PLAN_JOIN_FULL, PLAN_UNBOUND_COMPATIBLE, 0),
                      "1,10,1,20;2,11,?28,?28;?28,?28,3,21;"));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_join_unbound_padding)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, padding_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* SPARQL pairs: two shared variables taking 1, 2 or unbound, with duplicates, checked against the nested loop. */
enum : uint32_t { PAIR_LEFT = 12, PAIR_RIGHT = 10, PAIR_TEXT = 8192 };
static const uint32_t pair_values[] = {1, 2, UNBOUND_KEY};

struct pair_row {
    uint32_t k1, k2, id;
};

static int pair_order(const void *one, const void *two)
{
    const struct pair_row *row_a = one;
    const struct pair_row *row_b = two;
    bool unbound_a = row_a->k1 == UNBOUND_KEY || row_a->k2 == UNBOUND_KEY;
    bool unbound_b = row_b->k1 == UNBOUND_KEY || row_b->k2 == UNBOUND_KEY;
    if (unbound_a != unbound_b) return unbound_a ? 1 : -1;
    if (row_a->k1 != row_b->k1) return row_a->k1 < row_b->k1 ? -1 : 1;
    if (row_a->k2 != row_b->k2) return row_a->k2 < row_b->k2 ? -1 : 1;
    return row_a->id < row_b->id ? -1 : row_a->id > row_b->id;
}

static plan_ref pair_side(const struct pair_row *rows, uint32_t n)
{
    const uint32_t tags[] = {INT_TAGS, INT_TAGS, INT_TAGS};
    plan_ref cells[3 * PAIR_LEFT] = {0};
    for (uint32_t i = 0; i < n; i++) {
        cells[(size_t)3 * i] = cell(rows[i].k1);
        cells[(size_t)3 * i + 1] = cell(rows[i].k2);
        cells[(size_t)3 * i + 2] = cell(rows[i].id);
    }
    plan_ref node = exec_test_values(&fixture, n, 3, cells, tags);
    may_be_unbound(node);
    return node;
}

static int text_cell(char *out, size_t cap, uint32_t value, const char *sep)
{
    if (value == UNBOUND_KEY) return snprintf(out, cap, "?28%s", sep);
    if (value == NULL_KEY) return snprintf(out, cap, "-%s", sep);
    return snprintf(out, cap, "%u%s", value, sep);
}

static void text_row(char *out, size_t cap, size_t *len, const struct pair_row *left, const struct pair_row *right,
                     const char *tail)
{
    const struct pair_row *sides[2] = {left, right};
    for (uint32_t side_i = 0; side_i < 2; side_i++) {
        if (sides[side_i] == nullptr) continue;
        const struct pair_row *row = sides[side_i];
        bool last = tail == nullptr && (side_i == 1 || right == nullptr);
        *len += (size_t)text_cell(out + *len, cap - *len, row->k1, ",");
        *len += (size_t)text_cell(out + *len, cap - *len, row->k2, ",");
        *len += (size_t)text_cell(out + *len, cap - *len, row->id, last ? ";" : ",");
    }
    if (tail != nullptr) *len += (size_t)snprintf(out + *len, cap - *len, "%s;", tail);
}

static bool compatible(const struct pair_row *left, const struct pair_row *right)
{
    return (left->k1 == UNBOUND_KEY || right->k1 == UNBOUND_KEY || left->k1 == right->k1) &&
           (left->k2 == UNBOUND_KEY || right->k2 == UNBOUND_KEY || left->k2 == right->k2);
}

/* The nested-loop answer of kind, rows as exec_test_text writes them. */
static void pair_oracle(uint8_t kind, const struct pair_row *left, const struct pair_row *right, char *out, size_t cap)
{
    static const struct pair_row none = {NULL_KEY, NULL_KEY, NULL_KEY};
    bool right_matched[PAIR_RIGHT] = {0};
    size_t len = 0;
    out[0] = 0;
    for (uint32_t i = 0; i < PAIR_LEFT; i++) {
        uint32_t count = 0;
        for (uint32_t j = 0; j < PAIR_RIGHT; j++) {
            if (!compatible(&left[i], &right[j])) continue;
            count++;
            right_matched[j] = true;
            if (kind == PLAN_JOIN_INNER || kind == PLAN_JOIN_LEFT || kind == PLAN_JOIN_FULL)
                text_row(out, cap, &len, &left[i], &right[j], nullptr);
        }
        char tail[24];
        snprintf(tail, sizeof tail, kind == PLAN_JOIN_COUNT ? "%u" : "%c",
                 kind == PLAN_JOIN_COUNT ? count : (count ? 't' : 'f'));
        if ((kind == PLAN_JOIN_LEFT || kind == PLAN_JOIN_FULL) && count == 0)
            text_row(out, cap, &len, &left[i], &none, nullptr);
        if ((kind == PLAN_JOIN_SEMI && count > 0) || (kind == PLAN_JOIN_ANTI && count == 0)) {
            text_row(out, cap, &len, &left[i], nullptr, nullptr);
        }
        if (kind == PLAN_JOIN_MARK || kind == PLAN_JOIN_COUNT) text_row(out, cap, &len, &left[i], nullptr, tail);
    }
    if (kind == PLAN_JOIN_FULL)
        for (uint32_t j = 0; j < PAIR_RIGHT; j++)
            if (!right_matched[j]) text_row(out, cap, &len, &none, &right[j], nullptr);
}

static int line_order(const void *one, const void *two)
{
    return strcmp(*(char *const *)one, *(char *const *)two);
}

/* Sorts the ';'-ended rows of text in place, so two answers compare as bags. */
static void bag(char *text)
{
    static char *lines[PAIR_TEXT / 4];
    uint32_t n = 0;
    for (char *at = text; *at != 0; at++) {
        if (at == text || at[-1] == 0) lines[n++] = at;
        if (*at == ';') *at = 0;
    }
    qsort((void *)lines, n, sizeof lines[0], line_order);
    static char sorted[PAIR_TEXT];
    size_t len = 0;
    for (uint32_t i = 0; i < n; i++) len += (size_t)snprintf(sorted + len, sizeof sorted - len, "%s;", lines[i]);
    memcpy(text, sorted, len + 1);
}

static void sparql_pairs_body(void *, uint32_t, int *failed)
{
    struct pair_row left[PAIR_LEFT] = {0};
    struct pair_row right[PAIR_RIGHT] = {0};
    for (uint32_t i = 0; i < PAIR_LEFT; i++)
        left[i] = (struct pair_row){pair_values[(i * 7) % 3], pair_values[(i * 5 + 1) % 3], 100 + i};
    for (uint32_t j = 0; j < PAIR_RIGHT; j++)
        right[j] = (struct pair_row){pair_values[(j * 4 + 2) % 3], pair_values[(j * 2) % 3], 200 + j};
    qsort(left, PAIR_LEFT, sizeof left[0], pair_order);
    qsort(right, PAIR_RIGHT, sizeof right[0], pair_order);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    static const uint8_t kinds_all[] = {PLAN_JOIN_INNER, PLAN_JOIN_LEFT, PLAN_JOIN_FULL, PLAN_JOIN_SEMI,
                                        PLAN_JOIN_ANTI,  PLAN_JOIN_MARK, PLAN_JOIN_COUNT};
    for (uint32_t k = 0; k < sizeof kinds_all; k++) {
        uint8_t kind = kinds_all[k];
        bool pairs = kind == PLAN_JOIN_INNER || kind == PLAN_JOIN_LEFT || kind == PLAN_JOIN_FULL;
        bool marked = kind == PLAN_JOIN_MARK || kind == PLAN_JOIN_COUNT;
        uint32_t n_out = pairs ? 6 : marked ? 4 : 3;
        const uint32_t out_tags[] = {
            INT_TAGS, INT_TAGS, INT_TAGS, kind == PLAN_JOIN_MARK ? 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE : INT_TAGS,
            INT_TAGS, INT_TAGS};
        const plan_ref left_keys[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1)};
        const plan_ref right_keys[] = {exec_test_col(&fixture, 3), exec_test_col(&fixture, 4)};
        struct plan_join params = {.left_keys = exec_test_list(&fixture, 2, left_keys),
                                   .right_keys = exec_test_list(&fixture, 2, right_keys),
                                   .mark_col = 3,
                                   .missing_rule = PLAN_UNBOUND_COMPATIBLE};
        plan_ref node =
            exec_test_node(&fixture, PLAN_OP_JOIN, pair_side(left, PAIR_LEFT), &params, sizeof params, n_out, out_tags);
        struct plan_node *pinned = nullptr;
        CN_CHECK(plan_node_child_add(&fixture.arena, node, pair_side(right, PAIR_RIGHT)) == CN_OK);
        CN_CHECK(plan_node_pin(&fixture.arena, node, &pinned) == CN_OK);
        pinned->join_kind = kind;
        plan_node_unpin(&fixture.arena, node);
        plan_ref root = exec_test_result(&fixture, node, n_out, out_tags);
        may_be_unbound(node);
        may_be_unbound(root);
        static char got[PAIR_TEXT];
        static char want[PAIR_TEXT];
        uint32_t batches = 0;
        CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK);
        pair_oracle(kind, left, right, want, sizeof want);
        bag(got);
        bag(want);
        if (strcmp(got, want) != 0) printf("  kind %u got %s\n  want %s\n", kind, got, want);
        CN_CHECK(strcmp(got, want) == 0);
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_op_sparql_join_pairs)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, sparql_pairs_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A source of one row (1) that records the statement's slabs when it runs. */
static uint32_t probe_slabs;

static cn_status probe_open(exec_op *, struct exec_ctx *)
{
    return CN_OK;
}

static cn_status probe_finish(exec_op *oper)
{
    struct exec_batch *out = exec_out(oper);
    if (oper->phase == 1) return CN_EOF;
    probe_slabs = tmp_test_slabs(&fixture.base);
    CN_TRY(exec_row_append(&fixture.ctx, out, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1}, 1));
    oper->phase = 1;
    return CN_EOF;
}

static cn_status probe_push(exec_op *, struct exec_batch *)
{
    return CN_ERR_INTERNAL;
}

static const exec_vtab probe_vtab = {probe_open,   probe_push,     probe_finish, exec_no_park,
                                     exec_no_park, exec_no_shrink, exec_no_close};

/* While a sub-plan runs, its caller's stage holds nothing but the join's state slab: three filters and the join's
 * batches are parked. */
static void subplan_park_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(exec_op_register(PLAN_OP_FILE_WRITE, &probe_vtab,
                              &(struct exec_op_decl){.min_slabs = 1, .want_slabs = 1}) == CN_OK);
    const uint32_t tags[] = {INT_TAGS, INT_TAGS, INT_TAGS};
    char text[256];
    uint32_t batches = 0;
    plan_ref probe = exec_test_node(&fixture, PLAN_OP_FILE_WRITE, 0, nullptr, 0, 1, tags);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, probe, 1, tags), 40, text, sizeof text, &batches) ==
             CN_OK);
    uint32_t alone = probe_slabs;

    struct plan_join params = {.left_keys = exec_test_list(&fixture, 1, (plan_ref[]){exec_test_col(&fixture, 0)}),
                               .right_keys = exec_test_list(&fixture, 1, (plan_ref[]){exec_test_col(&fixture, 1)}),
                               .missing_rule = PLAN_NULL_NEVER_EQUAL};
    const uint32_t row[] = {1, 5};
    plan_ref node =
        exec_test_node(&fixture, PLAN_OP_JOIN, exec_test_node(&fixture, PLAN_OP_FILE_WRITE, 0, nullptr, 0, 1, tags),
                       &params, sizeof params, 3, tags);
    struct plan_node *pinned = nullptr;
    CN_CHECK(plan_node_child_add(&fixture.arena, node, side(1, row, false)) == CN_OK);
    CN_CHECK(plan_node_pin(&fixture.arena, node, &pinned) == CN_OK);
    pinned->join_kind = PLAN_JOIN_INNER;
    plan_node_unpin(&fixture.arena, node);
    struct plan_filter keep = {.predicate = exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_TRUE})};
    for (uint32_t i = 0; i < 3; i++) node = exec_test_node(&fixture, PLAN_OP_FILTER, node, &keep, sizeof keep, 3, tags);
    CN_CHECK(rows_are(exec_test_result(&fixture, node, 3, tags), "1,1,5;"));
    /* The caller frame's control slab and the join's state slab. */
    if (probe_slabs > alone + 2) printf("  alone %u, under a join %u\n", alone, probe_slabs);
    CN_CHECK(probe_slabs <= alone + 2);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_subplan_park)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, subplan_park_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A join parked after every result batch, mid-merge and mid-group, gives back its batches and the same rows. */
static void join_park_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { N = 3000 };
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t tags[] = {INT_TAGS, INT_TAGS};
    static plan_ref cells[2 * N];
    for (uint32_t i = 0; i < N; i++) {
        cells[(size_t)2 * i] = exec_test_int(&fixture, 7);
        cells[(size_t)2 * i + 1] = exec_test_int(&fixture, i);
    }
    const uint32_t left[] = {7, 1, 7, 2, 8, 3};
    plan_ref root = join_plan(side(3, left, false), exec_test_values(&fixture, N, 2, cells, tags), PLAN_JOIN_LEFT,
                              PLAN_NULL_NEVER_EQUAL, 0);
    static char want[2 * N * 16];
    static char got[2 * N * 16];
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, root, 40, want, sizeof want, &batches) == CN_OK && batches > 2);

    struct exec_stmt stmt;
    size_t len = 0;
    uint32_t parks = 0;
    got[0] = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, 40);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        exec_test_text(&fixture.ctx, slab.ptr, got, sizeof got, &len);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
        uint32_t before = tmp_test_slabs(&fixture.base);
        for (bool done = false; !done && status == CN_OK;) status = exec_stmt_park_step(&stmt, &done);
        if (tmp_test_slabs(&fixture.base) + 5 <= before) parks++;
    }
    exec_stmt_close(&stmt);
    CN_CHECK(status == CN_EOF);
    CN_CHECK(parks > 0);
    CN_CHECK(strcmp(got, want) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_join_park)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, join_park_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A key of about 100 KB on both sides: the same 990-byte string 101 times, then a small tag, so rows differ only
 * past the key window. Cells above 1,000 bytes are large values, which val_key does not key yet; repeating a column
 * makes the long key from short values. */
enum : uint32_t { LONG_REPEAT = 101, LONG_TEXT = 990 };

static plan_ref long_side(uint32_t n, const uint32_t *ids, const uint32_t *tag)
{
    static char text[LONG_TEXT + 1];
    memset(text, 'a', LONG_TEXT);
    const uint32_t tags[] = {INT_TAGS, 1u << FMT_TAG_STRING, INT_TAGS};
    plan_ref cells[3 * 3] = {0};
    for (uint32_t i = 0; i < n; i++) {
        cells[(size_t)3 * i] = exec_test_int(&fixture, ids[i]);
        cells[(size_t)3 * i + 1] = exec_test_str(&fixture, text);
        cells[(size_t)3 * i + 2] = exec_test_int(&fixture, tag[i]);
    }
    return exec_test_values(&fixture, n, 3, cells, tags);
}

static plan_ref long_keys(uint32_t first)
{
    static plan_ref keys[LONG_REPEAT + 1];
    for (uint32_t i = 0; i < LONG_REPEAT; i++) keys[i] = exec_test_col(&fixture, first + 1);
    keys[LONG_REPEAT] = exec_test_col(&fixture, first + 2);
    return exec_test_list(&fixture, LONG_REPEAT + 1, keys);
}

static void long_key_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t tags[] = {INT_TAGS, 1u << FMT_TAG_STRING, INT_TAGS, INT_TAGS, 1u << FMT_TAG_STRING, INT_TAGS};
    struct plan_join params = {
        .left_keys = long_keys(0), .right_keys = long_keys(3), .missing_rule = PLAN_NULL_NEVER_EQUAL};
    plan_ref left = long_side(3, (const uint32_t[]){1, 2, 3}, (const uint32_t[]){1, 2, 2});
    plan_ref right = long_side(3, (const uint32_t[]){12, 10, 11}, (const uint32_t[]){1, 2, 3});
    plan_ref node = exec_test_node(&fixture, PLAN_OP_JOIN, left, &params, sizeof params, 6, tags);
    struct plan_node *pinned = nullptr;
    CN_CHECK(plan_node_child_add(&fixture.arena, node, right) == CN_OK);
    CN_CHECK(plan_node_pin(&fixture.arena, node, &pinned) == CN_OK);
    pinned->join_kind = PLAN_JOIN_INNER;
    plan_node_unpin(&fixture.arena, node);
    const plan_ref ids[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 3)};
    struct plan_project project = {.items = exec_test_list(&fixture, 2, ids)};
    const uint32_t id_tags[] = {INT_TAGS, INT_TAGS};
    node = exec_test_node(&fixture, PLAN_OP_PROJECT, node, &project, sizeof project, 2, id_tags);
    CN_CHECK(rows_are(exec_test_result(&fixture, node, 2, id_tags), "1,12;2,10;3,10;"));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_join_long_key)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, long_key_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
