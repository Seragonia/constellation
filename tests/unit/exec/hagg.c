#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

#include <math.h>
#include <stdlib.h>

enum : uint32_t {
    SMALL_ROWS = 400,
    BIG_ROWS = 20000,
    BIG_KEYS = 6000,
    GROUP_KEYS_MAX = 17,
    GROUP_COLS_MAX = 32,
    ROWS_MAX = 16384,
    TEXT_MAX = 1u << 20,
    GRANT = 40,
    GRANT_SMALL = 32,
    GRANT_MIN = 20,
    GRANT_LARGE = 96,
};
enum : uint64_t { SEED = 0x9E3779B97F4A7C15ull };

static struct exec_test fixture;
static char want[TEXT_MAX];
static char got[TEXT_MAX];
static char again[TEXT_MAX];

static uint64_t next_rand(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

/* A key cell from 21 kinds: integers -2..5, floats (1 and 1.0 meet as one group, as do 0.0 and -0.0, and NaN with
 * itself), null, booleans and strings. */
static plan_ref key_cell(uint32_t k)
{
    static const double floats[] = {1.0, 2.0, -0.0, 0.0, 2.5, NAN};
    static const char *const strings[] = {"", "a", "b", "ab"};
    if (k < 8) return exec_test_int(&fixture, (int64_t)k - 2);
    if (k < 14) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = floats[k - 8]});
    if (k == 14) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
    if (k == 15) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_TRUE});
    if (k == 16) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FALSE});
    return exec_test_str(&fixture, strings[k - 17]);
}

/* A value cell: integers, small floats and null, so that sum and avg never meet a string. */
static plan_ref value_cell(uint32_t v)
{
    static const double floats[] = {1.0, 2.0, 2.5};
    if (v < 8) return exec_test_int(&fixture, (int64_t)v - 2);
    if (v < 11) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = floats[v - 8]});
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

/* SMALL_ROWS rows of n_cols key cells, the last one a value cell when value_last; the same rows on every call. */
static plan_ref small_input(uint32_t n_cols, bool value_last)
{
    static plan_ref cells[SMALL_ROWS * 3];
    static uint32_t tags[3];
    uint64_t state = SEED;
    for (uint32_t c = 0; c < n_cols; c++) tags[c] = PLAN_TYPE_ANY_TAGS;
    for (uint32_t r = 0; r < SMALL_ROWS; r++)
        for (uint32_t c = 0; c < n_cols; c++) {
            const bool is_value = value_last && c + 1 == n_cols;
            const uint32_t pick = (uint32_t)(next_rand(&state) % (is_value ? 12u : 21u));
            cells[r * n_cols + c] = is_value ? value_cell(pick) : key_cell(pick);
        }
    return exec_test_values(&fixture, SMALL_ROWS, n_cols, cells, tags);
}

static uint32_t builtin(const char *name, uint32_t argc)
{
    const struct func_entry *found = nullptr;
    const struct exec_funcs *funcs = fixture.ctx.funcs;
    if (exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, argc, &found) != CN_OK)
        return UINT32_MAX;
    return exec_func_id(funcs, found);
}

static const uint32_t *any_tags(void)
{
    static uint32_t tags[GROUP_COLS_MAX];
    for (uint32_t i = 0; i < GROUP_COLS_MAX; i++) tags[i] = PLAN_TYPE_ANY_TAGS;
    return tags;
}

static plan_ref item(uint32_t func, uint32_t n_args, const plan_ref *args)
{
    struct plan_agg_item spec = {.func = func, .args = exec_test_list(&fixture, n_args, args)};
    return exec_test_object(&fixture, &spec, sizeof spec);
}

static plan_ref sort_key_of(plan_ref expr)
{
    struct plan_sort_key key = {.expr = expr};
    return exec_test_object(&fixture, &key, sizeof key);
}

/* The grouping's output: an Aggregate over the n_keys group columns and the n_items items' states, then a Result. */
static plan_ref group_top(plan_ref child, uint32_t n_keys, uint32_t n_items, const plan_ref *items)
{
    plan_ref cols[GROUP_KEYS_MAX];
    for (uint32_t i = 0; i < n_keys; i++) cols[i] = exec_test_col(&fixture, i);
    struct plan_aggregate params = {.keys = exec_test_list(&fixture, n_keys, cols),
                                    .functions = exec_test_list(&fixture, n_items, items)};
    const uint32_t n = n_keys + n_items;
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, child, &params, sizeof params, n, any_tags());
    return exec_test_result(&fixture, node, n, any_tags());
}

/* group_top with each item's value shown by its size and the 12 characters from start: the text of a large value
 * does not show its content. */
static plan_ref group_view(plan_ref child, uint32_t n_keys, uint32_t n_items, const plan_ref *items, int64_t start)
{
    plan_ref cols[GROUP_COLS_MAX];
    for (uint32_t i = 0; i < n_keys; i++) cols[i] = exec_test_col(&fixture, i);
    struct plan_aggregate params = {.keys = exec_test_list(&fixture, n_keys, cols),
                                    .functions = exec_test_list(&fixture, n_items, items)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, child, &params, sizeof params, n_keys + n_items,
                                   any_tags());
    uint32_t n = n_keys;
    for (uint32_t i = 0; i < n_items; i++) {
        const plan_ref col = exec_test_col(&fixture, n_keys + i);
        cols[n++] = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("size", 1), 0, 1, col);
        cols[n++] = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("substring", 3), 0, 3, col,
                                   exec_test_int(&fixture, start), exec_test_int(&fixture, 12));
    }
    struct plan_project project = {.items = exec_test_list(&fixture, n, cols)};
    node = exec_test_node(&fixture, PLAN_OP_PROJECT, node, &project, sizeof project, n, any_tags());
    return exec_test_result(&fixture, node, n, any_tags());
}

/* Whether the Sort keys VALUE; without, its slot repeats the ordinal, as the optimizer plans items without DISTINCT or
 * ORDER BY. */
static bool value_keyed = true;

/* The sort-based grouping: AggFanout, a Sort that combines equal keys, then group_top. */
static plan_ref sort_group_view(plan_ref child, uint32_t n_keys, const plan_ref *keys, uint32_t n_items,
                                const plan_ref *items, int64_t view)
{
    static plan_ref sort_keys[GROUP_KEYS_MAX + PLAN_FANOUT_STATE];
    for (uint32_t i = 0; i < n_keys + PLAN_FANOUT_STATE; i++) {
        const bool ordinal = !value_keyed && i == n_keys + PLAN_FANOUT_VALUE;
        sort_keys[i] = sort_key_of(exec_test_col(&fixture, ordinal ? n_keys + PLAN_FANOUT_ORDINAL : i));
    }
    struct plan_aggregate params = {.keys = exec_test_list(&fixture, n_keys, keys),
                                    .functions = exec_test_list(&fixture, n_items, items)};
    const uint32_t n_fan = n_keys + PLAN_FANOUT_COLUMNS;
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGG_FANOUT, child, &params, sizeof params, n_fan, any_tags());
    struct plan_sort sort = {.keys = exec_test_list(&fixture, n_keys + PLAN_FANOUT_STATE, sort_keys),
                             .combine = exec_test_object(&fixture, &params, sizeof params)};
    node = exec_test_node(&fixture, PLAN_OP_SORT, node, &sort, sizeof sort, n_fan, any_tags());
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&fixture.arena, node, &pinned) != CN_OK) return 0;
    pinned->flags |= PLAN_NODE_SORT_COMBINE;
    plan_node_unpin(&fixture.arena, node);
    return view >= 0 ? group_view(node, n_keys, n_items, items, view) : group_top(node, n_keys, n_items, items);
}

/* The hash grouping: a HashAggregate with the same parameters as sort_group's AggFanout, then group_top. */
static plan_ref hash_group_view(plan_ref child, uint32_t n_keys, const plan_ref *keys, uint32_t n_items,
                                const plan_ref *items, int64_t view)
{
    struct plan_aggregate params = {.keys = exec_test_list(&fixture, n_keys, keys),
                                    .functions = exec_test_list(&fixture, n_items, items)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_HASH_AGG, child, &params, sizeof params,
                                   n_keys + PLAN_FANOUT_COLUMNS, any_tags());
    return view >= 0 ? group_view(node, n_keys, n_items, items, view) : group_top(node, n_keys, n_items, items);
}

/* The groupings without a view of their values. */
static plan_ref sort_group(plan_ref child, uint32_t n_keys, const plan_ref *keys, uint32_t n_items,
                           const plan_ref *items)
{
    return sort_group_view(child, n_keys, keys, n_items, items, -1);
}

static plan_ref hash_group(plan_ref child, uint32_t n_keys, const plan_ref *keys, uint32_t n_items,
                           const plan_ref *items)
{
    return hash_group_view(child, n_keys, keys, n_items, items, -1);
}

/* A Distinct over the whole row of n columns, sorted or hashed, and its Result. */
static plan_ref distinct_top(plan_ref child, uint32_t n, bool hashed)
{
    struct plan_distinct params = {0};
    plan_ref node = hashed ? exec_test_node(&fixture, PLAN_OP_HASH_DISTINCT, child, nullptr, 0, n, any_tags())
                           : exec_test_node(&fixture, PLAN_OP_DISTINCT, child, &params, sizeof params, n, any_tags());
    return exec_test_result(&fixture, node, n, any_tags());
}

/* Two columns, one row per integer 0 to BIG_ROWS - 1 from range(): the key mod BIG_KEYS, and that key mod 4, so a
 * whole row repeats as often as its key does. With ints, the range column is planned as integers, so its batches
 * are FIXED8. */
static plan_ref big_input(bool ints)
{
    const plan_ref zero = exec_test_int(&fixture, 0);
    plan_ref root = exec_test_values(&fixture, 1, 1, &zero, any_tags());
    const plan_ref list = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("range", 2), 0, 2,
                                         exec_test_int(&fixture, 0), exec_test_int(&fixture, BIG_ROWS - 1));
    struct plan_unwind unwind = {.list = list, .out_col = 1};
    const uint32_t int_tags[2] = {PLAN_TYPE_ANY_TAGS, 1u << FMT_TAG_INTEGER};
    root = exec_test_node(&fixture, PLAN_OP_UNWIND, root, &unwind, sizeof unwind, 2, ints ? int_tags : any_tags());
    const plan_ref key = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 0, 0, 2, exec_test_col(&fixture, 1),
                                        exec_test_int(&fixture, BIG_KEYS));
    const plan_ref half =
        exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 0, 0, 2, key, exec_test_int(&fixture, 4));
    const plan_ref items[] = {key, half};
    struct plan_project project = {.items = exec_test_list(&fixture, 2, items)};
    return exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 2, any_tags());
}

/* A row's text up to and including its ';'. */
static size_t row_len(const char *row)
{
    return (size_t)(strchr(row, ';') - row) + 1;
}

static int row_order(const void *a, const void *b)
{
    const char *x = *(const char *const *)a;
    const char *y = *(const char *const *)b;
    const size_t nx = row_len(x);
    const size_t ny = row_len(y);
    const int c = memcmp(x, y, nx < ny ? nx : ny);
    if (c != 0) return c;
    return nx < ny ? -1 : (nx > ny);
}

/* The rows of text, each a pointer to its first byte; ROWS_MAX + 1 when they do not fit. */
static size_t rows_split(const char *text, const char **rows)
{
    size_t n = 0;
    for (const char *row = text; *row != 0;) {
        const char *end = strchr(row, ';');
        if (end == nullptr || n == ROWS_MAX) return ROWS_MAX + 1;
        rows[n++] = row;
        row = end + 1;
    }
    return n;
}

/* Whether two texts hold the same rows, in any order, each as many times as the other. */
static bool bag_equal(const char *want_text, const char *got_text)
{
    static const char *want_rows[ROWS_MAX];
    static const char *got_rows[ROWS_MAX];
    const size_t n = rows_split(want_text, want_rows);
    const size_t m = rows_split(got_text, got_rows);
    if (n > ROWS_MAX || n != m) return false;
    qsort(want_rows, n, sizeof want_rows[0], row_order);
    qsort(got_rows, n, sizeof got_rows[0], row_order);
    for (size_t i = 0; i < n; i++)
        if (row_order(&want_rows[i], &got_rows[i]) != 0) return false;
    return true;
}

static void equal_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t count_star = builtin("count", 0);
    const uint32_t count = builtin("count", 1);
    const uint32_t sum = builtin("sum", 1);
    const uint32_t avg = builtin("avg", 1);
    CN_CHECK(count_star != UINT32_MAX && count != UINT32_MAX && sum != UINT32_MAX && avg != UINT32_MAX);
    const plan_ref value = exec_test_col(&fixture, 2);
    const plan_ref items[] = {item(count_star, 0, nullptr), item(count, 1, &value), item(sum, 1, &value),
                              item(avg, 1, &value)};
    const plan_ref keys[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1)};
    const plan_ref sorted = sort_group(small_input(3, true), 2, keys, 4, items);
    const plan_ref hashed = hash_group(small_input(3, true), 2, keys, 4, items);
    CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches) == CN_OK);
    CN_CHECK(exec_test_rows(&fixture, hashed, GRANT, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(bag_equal(want, got));
    CN_CHECK(exec_test_close(&fixture));
}

static void spill_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t count_star = builtin("count", 0);
    const uint32_t sum = builtin("sum", 1);
    CN_CHECK(count_star != UINT32_MAX && sum != UINT32_MAX);
    const plan_ref key = exec_test_col(&fixture, 0);
    const plan_ref items[] = {item(count_star, 0, nullptr), item(sum, 1, &key)};
    const plan_ref keys[] = {key};
    const plan_ref sorted = sort_group(big_input(false), 1, keys, 2, items);
    CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches) == CN_OK);
    exec_hg_test_fixed = true;
    const cn_status fixed =
        exec_test_rows(&fixture, hash_group(big_input(false), 1, keys, 2, items), GRANT, got, sizeof got, &batches);
    exec_hg_test_fixed = false;
    CN_CHECK(fixed == CN_OK && bag_equal(want, got));
    CN_CHECK(exec_test_rows(&fixture, hash_group(big_input(false), 1, keys, 2, items), GRANT, again, sizeof again,
                            &batches) == CN_OK);
    CN_CHECK(bag_equal(want, again) && strcmp(got, again) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

/* The grant above the stage's minimums reaches the table before the account is asked to grow: with growth switched
 * off the input spills at a small grant and stays in memory at a large one, with the same groups. */
static void grant_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t count_star = builtin("count", 0);
    CN_CHECK(count_star != UINT32_MAX);
    const plan_ref key = exec_test_col(&fixture, 0);
    const plan_ref items[] = {item(count_star, 0, nullptr)};
    const plan_ref keys[] = {key};
    exec_hg_test_fixed = true;
    uint64_t before = exec_hg_test_spilled;
    CN_CHECK(exec_test_rows(&fixture, hash_group(big_input(false), 1, keys, 1, items), GRANT_SMALL, want, sizeof want,
                            &batches) == CN_OK);
    CN_CHECK(exec_hg_test_spilled > before);
    before = exec_hg_test_spilled;
    CN_CHECK(exec_test_rows(&fixture, hash_group(big_input(false), 1, keys, 1, items), GRANT_LARGE, got, sizeof got,
                            &batches) == CN_OK);
    CN_CHECK(exec_hg_test_spilled == before);
    exec_hg_test_fixed = false;
    CN_CHECK(bag_equal(want, got));
    CN_CHECK(exec_test_close(&fixture));
}

/* At the smallest grant a partition read back fills the table as the input did, so it splits only when it is larger:
 * 6,000 groups end in a few partitions, not one per group. */
static void pass_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t count_star = builtin("count", 0);
    CN_CHECK(count_star != UINT32_MAX);
    const plan_ref key = exec_test_col(&fixture, 0);
    const plan_ref items[] = {item(count_star, 0, nullptr)};
    const plan_ref keys[] = {key};
    exec_hg_test_fixed = true;
    const uint64_t before = exec_hg_test_spilled;
    const cn_status status =
        exec_test_rows(&fixture, hash_group(big_input(false), 1, keys, 1, items), GRANT_MIN, got, sizeof got, &batches);
    exec_hg_test_fixed = false;
    CN_CHECK(status == CN_OK && exec_hg_test_spilled - before <= 64);
    CN_CHECK(exec_test_rows(&fixture, hash_group(big_input(false), 1, keys, 1, items), GRANT_LARGE, want, sizeof want,
                            &batches) == CN_OK);
    CN_CHECK(bag_equal(want, got));
    CN_CHECK(exec_test_close(&fixture));
}

static void distinct_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(exec_test_rows(&fixture, distinct_top(small_input(3, false), 3, false), GRANT, want, sizeof want,
                            &batches) == CN_OK);
    CN_CHECK(exec_test_rows(&fixture, distinct_top(small_input(3, false), 3, true), GRANT, got, sizeof got, &batches) ==
             CN_OK);
    CN_CHECK(bag_equal(want, got));
    CN_CHECK(exec_test_rows(&fixture, distinct_top(big_input(false), 2, false), GRANT, want, sizeof want, &batches) ==
             CN_OK);
    exec_hg_test_fixed = true;
    const cn_status fixed =
        exec_test_rows(&fixture, distinct_top(big_input(false), 2, true), GRANT, got, sizeof got, &batches);
    exec_hg_test_fixed = false;
    CN_CHECK(fixed == CN_OK && bag_equal(want, got));
    CN_CHECK(exec_test_rows(&fixture, distinct_top(big_input(false), 2, true), GRANT, again, sizeof again, &batches) ==
             CN_OK);
    CN_CHECK(bag_equal(want, again) && strcmp(got, again) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

static void limits_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    plan_ref keys[GROUP_KEYS_MAX];
    for (uint32_t i = 0; i < GROUP_KEYS_MAX; i++) keys[i] = exec_test_col(&fixture, 0);
    const plan_ref count_star = item(builtin("count", 0), 0, nullptr);
    const plan_ref zero = exec_test_int(&fixture, 0);
    const plan_ref input = exec_test_values(&fixture, 1, 1, &zero, any_tags());
    const plan_ref root = hash_group(input, GROUP_KEYS_MAX, keys, 1, &count_star);
    CN_CHECK(exec_test_rows(&fixture, root, GRANT, got, sizeof got, &batches) == CN_ERR_INTERNAL);
    CN_CHECK(exec_test_close(&fixture));
}

enum : uint32_t { TEXT_KEYS = 300, TEXT_PAD = 500 };

static plan_ref item_distinct(uint32_t func, plan_ref arg)
{
    struct plan_agg_item spec = {.func = func, .distinct = 1, .args = exec_test_list(&fixture, 1, &arg)};
    return exec_test_object(&fixture, &spec, sizeof spec);
}

static uint32_t sparql_builtin(const char *name)
{
    const struct func_entry *found = nullptr;
    if (exec_func_find(fixture.ctx.funcs, 5, (cn_slice){(const uint8_t *)name, strlen(name)}, 1, &found) != CN_OK)
        return UINT32_MAX;
    return exec_func_id(fixture.ctx.funcs, found);
}

/* One row per integer i from 0 to rows - 1: i mod TEXT_KEYS, and a string of TEXT_PAD bytes, i's digits and TEXT_PAD
 * bytes again, which passes the inline bound and so is a temp large value, then doubled the given number of times. */
static plan_ref text_input(uint32_t rows, uint32_t doublings)
{
    static char pad[TEXT_PAD + 1];
    memset(pad, 'p', TEXT_PAD);
    const plan_ref zero = exec_test_int(&fixture, 0);
    plan_ref root = exec_test_values(&fixture, 1, 1, &zero, any_tags());
    const plan_ref list = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("range", 2), 0, 2,
                                         exec_test_int(&fixture, 0), exec_test_int(&fixture, (int64_t)rows - 1));
    struct plan_unwind unwind = {.list = list, .out_col = 1};
    root = exec_test_node(&fixture, PLAN_OP_UNWIND, root, &unwind, sizeof unwind, 2, any_tags());
    const plan_ref i = exec_test_col(&fixture, 1);
    const plan_ref key = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 0, 0, 2, i,
                                        exec_test_int(&fixture, TEXT_KEYS));
    const plan_ref digits = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("toString", 1), 0, 1, i);
    plan_ref text = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 0, 0, 2, exec_test_str(&fixture, pad),
                                   digits);
    text = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 0, 0, 2, text, exec_test_str(&fixture, pad));
    const plan_ref items[] = {key, text};
    struct plan_project project = {.items = exec_test_list(&fixture, 2, items)};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 2, any_tags());
    for (uint32_t d = 0; d < doublings; d++) {
        const plan_ref twice[] = {exec_test_col(&fixture, 0),
                                  exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 0, 0, 2,
                                                 exec_test_col(&fixture, 1), exec_test_col(&fixture, 1))};
        project = (struct plan_project){.items = exec_test_list(&fixture, 2, twice)};
        root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 2, any_tags());
    }
    return root;
}

/* min and max in the hash plan give the sort plan's rows: over mixed types with equivalent values (1 and 1.0, 0.0 and
 * -0.0, NaN), with DISTINCT, in SPARQL's order, and over temp large values in a table that spills. */
static void choose_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t count_star = builtin("count", 0);
    const uint32_t min = builtin("min", 1);
    const uint32_t max = builtin("max", 1);
    const uint32_t sum = builtin("sum", 1);
    const uint32_t sp_min = sparql_builtin("MIN");
    const uint32_t sp_max = sparql_builtin("MAX");
    CN_CHECK(count_star != UINT32_MAX && min != UINT32_MAX && max != UINT32_MAX && sum != UINT32_MAX &&
             sp_min != UINT32_MAX && sp_max != UINT32_MAX);
    const plan_ref mixed = exec_test_col(&fixture, 1);
    const plan_ref value = exec_test_col(&fixture, 2);
    const plan_ref items[] = {item(min, 1, &mixed),    item(count_star, 0, nullptr), item(max, 1, &mixed),
                              item_distinct(min, value), item(sum, 1, &value),        item(max, 1, &value),
                              item(sp_min, 1, &mixed), item(sp_max, 1, &mixed)};
    const plan_ref keys[] = {exec_test_col(&fixture, 0)};
    CN_CHECK(exec_test_rows(&fixture, sort_group(small_input(3, true), 1, keys, 8, items), GRANT, want, sizeof want,
                            &batches) == CN_OK);
    CN_CHECK(exec_test_rows(&fixture, hash_group(small_input(3, true), 1, keys, 8, items), GRANT, got, sizeof got,
                            &batches) == CN_OK);
    CN_CHECK(want[0] != '\0' && bag_equal(want, got));

    const plan_ref text = exec_test_col(&fixture, 1);
    const plan_ref text_items[] = {item(min, 1, &text), item(max, 1, &text)};
    const plan_ref text_keys[] = {exec_test_col(&fixture, 0)};
    const plan_ref sorted = sort_group_view(text_input(3 * TEXT_KEYS, 0), 1, text_keys, 2, text_items, TEXT_PAD - 2);
    CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches) == CN_OK);
    CN_CHECK(strstr(want, "1001,pp0ppppppppp,1003,pp600ppppppp;") != nullptr);
    exec_hg_test_fixed = true;
    const uint64_t before = exec_hg_test_spilled;
    const plan_ref hashed = hash_group_view(text_input(3 * TEXT_KEYS, 0), 1, text_keys, 2, text_items, TEXT_PAD - 2);
    const cn_status spilled = exec_test_rows(&fixture, hashed, GRANT_SMALL, got, sizeof got, &batches);
    exec_hg_test_fixed = false;
    CN_CHECK(spilled == CN_OK && exec_hg_test_spilled > before && bag_equal(want, got));
    CN_CHECK(exec_test_close(&fixture));
}

/* An aggregate of two arguments through the fanout gives what it gives over its input directly: with a first argument
 * above 1,000 bytes, and above 32,000 bytes, the list of arguments is a temp large value. */
static void large_args_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const struct func_entry *found = nullptr;
    CN_CHECK(exec_func_find(fixture.ctx.funcs, 5, (cn_slice){(const uint8_t *)"GROUP_CONCAT", 12}, 2, &found) ==
             CN_OK);
    const uint32_t concat = exec_func_id(fixture.ctx.funcs, found);
    const plan_ref args[] = {exec_test_col(&fixture, 1), exec_test_str(&fixture, ",")};
    const plan_ref items[] = {item(concat, 2, args)};
    for (uint32_t doublings = 0; doublings <= 6; doublings += 6) {
        const int64_t at = ((int64_t)1000 << doublings) - 4;
        const plan_ref direct = group_view(text_input(3, doublings), 0, 1, items, at);
        CN_CHECK(exec_test_rows(&fixture, direct, GRANT, want, sizeof want, &batches) == CN_OK);
        value_keyed = false;
        const plan_ref sorted = sort_group_view(text_input(3, doublings), 0, nullptr, 1, items, at);
        value_keyed = true;
        CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, got, sizeof got, &batches) == CN_OK);
        CN_CHECK(strtoull(want, nullptr, 10) == 3 * (1001ull << doublings) + 2 && strcmp(want, got) == 0);
    }
    CN_CHECK(exec_test_close(&fixture));
}

/* Groupings over FIXED8 and cell columns: the hash plan gives the sort plan's rows, group for group. */
enum : uint32_t {
    VEC_ROWS = 5000,
    VEC_GROUPS = 37,
    VEC_SCAN_NODES = 3000,
    VEC_SCAN_PLAIN = 2000,
    INT_ONLY = 1u << FMT_TAG_INTEGER,
    FLOAT_ONLY = 1u << FMT_TAG_FLOAT,
    BOOL_ONLY = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE,
};
enum : uint64_t { VEC_GRAPH = 3, VEC_LABEL = 5, VEC_NUM = 61, VEC_EVERY = 63 };

static plan_ref vec_cell[VEC_ROWS * 4];
static uint32_t vec_width;
static uint8_t vec_txn;

static void vec_set(uint32_t row, uint32_t col, plan_ref cell)
{
    vec_cell[row * vec_width + col] = cell;
}

static plan_ref vec_int(int64_t v)
{
    return exec_test_int(&fixture, v);
}

static plan_ref vec_float(double v)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = v});
}

static plan_ref vec_null(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

/* The rows of vec_cell as a Values, under a Filter of the last column > 0 when filtered, so that its batches carry a
 * selection vector; the last column is a number in every case. */
static plan_ref vec_input(const uint32_t *tags, bool filtered)
{
    plan_ref root = exec_test_values(&fixture, VEC_ROWS, vec_width, vec_cell, tags);
    if (!filtered) return root;
    const plan_ref keep = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2,
                                         exec_test_col(&fixture, vec_width - 1), exec_test_int(&fixture, 0));
    struct plan_filter filter = {.predicate = keep};
    return exec_test_node(&fixture, PLAN_OP_FILTER, root, &filter, sizeof filter, vec_width, tags);
}

/* The sort plan and the hash plan of one grouping over the rows give the same rows, and there are some. */
static cn_status vec_group(const uint32_t *tags, bool filtered, uint32_t n_keys, const plan_ref *keys, uint32_t n_items,
                           const plan_ref *items)
{
    const plan_ref sorted = sort_group(vec_input(tags, filtered), n_keys, keys, n_items, items);
    const plan_ref hashed = hash_group(vec_input(tags, filtered), n_keys, keys, n_items, items);
    uint32_t batches = 0;
    const cn_status a = exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches);
    const cn_status b = exec_test_rows(&fixture, hashed, GRANT, got, sizeof got, &batches);
    return a == CN_OK && b == CN_OK && want[0] != 0 && bag_equal(want, got) ? CN_OK : CN_ERR_INTERNAL;
}

static plan_ref filtered_item(uint32_t func, uint32_t n_args, const plan_ref *args, plan_ref filter)
{
    struct plan_agg_item spec = {.func = func, .args = exec_test_list(&fixture, n_args, args), .filter = filter};
    return exec_test_object(&fixture, &spec, sizeof spec);
}

/* Integer keys with nulls, count(*), count(x), sum(x) and avg(x) over an integer argument with nulls. */
static cn_status vec_int_keys(bool filtered)
{
    vec_width = 2;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        vec_set(i, 0, i % 53 == 0 ? vec_null() : vec_int((int64_t)(i % VEC_GROUPS)));
        vec_set(i, 1, i % 11 == 0 ? vec_null() : vec_int((int64_t)(i * 7 % 1000) - 300));
    }
    const uint32_t tags[] = {INT_ONLY, INT_ONLY};
    const plan_ref key = exec_test_col(&fixture, 0);
    const plan_ref x = exec_test_col(&fixture, 1);
    const plan_ref keys[] = {key};
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr), item(builtin("count", 1), 1, &x),
                              item(builtin("sum", 1), 1, &x), item(builtin("avg", 1), 1, &x)};
    return vec_group(tags, filtered, 1, keys, 4, items);
}

/* Float keys, with 0.0 and -0.0, NaN and null, and an integer argument. */
static cn_status vec_float_keys(bool filtered)
{
    static const double key_values[] = {0.0, -0.0, 1.5, NAN, 2.0, 0.0};
    vec_width = 2;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        const uint32_t pick = i % 7;
        vec_set(i, 0, pick == 6 ? vec_null() : vec_float(key_values[pick]));
        vec_set(i, 1, i % 13 == 0 ? vec_null() : vec_int((int64_t)(i % 100)));
    }
    const uint32_t tags[] = {FLOAT_ONLY, INT_ONLY};
    const plan_ref x = exec_test_col(&fixture, 1);
    const plan_ref keys[] = {exec_test_col(&fixture, 0)};
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr), item(builtin("sum", 1), 1, &x)};
    return vec_group(tags, filtered, 1, keys, 2, items);
}

/* A boolean key, with null, and an integer argument. */
static cn_status vec_bool_keys(bool filtered)
{
    vec_width = 2;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        const val_ref flag = {.tag = i % 2 == 0 ? FMT_TAG_TRUE : FMT_TAG_FALSE};
        vec_set(i, 0, i % 9 == 0 ? vec_null() : exec_test_const(&fixture, &flag));
        vec_set(i, 1, vec_int((int64_t)(i % 50)));
    }
    const uint32_t tags[] = {BOOL_ONLY, INT_ONLY};
    const plan_ref x = exec_test_col(&fixture, 1);
    const plan_ref keys[] = {exec_test_col(&fixture, 0)};
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr), item(builtin("sum", 1), 1, &x)};
    return vec_group(tags, filtered, 1, keys, 2, items);
}

/* An integer key beside a cell string key, and an integer argument. */
static cn_status vec_text_key(bool filtered)
{
    static const char *const texts[] = {"", "a", "b", "ab"};
    vec_width = 3;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        vec_set(i, 0, i % 17 == 0 ? vec_null() : vec_int((int64_t)(i % 5)));
        vec_set(i, 1, i % 19 == 0 ? vec_null() : exec_test_str(&fixture, texts[i % 4]));
        vec_set(i, 2, vec_int((int64_t)(i % 97) - 40));
    }
    const uint32_t tags[] = {INT_ONLY, PLAN_TYPE_ANY_TAGS, INT_ONLY};
    const plan_ref x = exec_test_col(&fixture, 2);
    const plan_ref keys[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1)};
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr), item(builtin("sum", 1), 1, &x)};
    return vec_group(tags, filtered, 2, keys, 2, items);
}

/* A key that is an expression, k % 5, beside a plain key: the key values are written in the old order. */
static cn_status vec_expr_key(bool filtered)
{
    vec_width = 3;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        vec_set(i, 0, i % 41 == 0 ? vec_null() : vec_int((int64_t)(i % 23) - 11));
        vec_set(i, 1, i % 3 == 0 ? vec_null() : vec_int((int64_t)(i % 4)));
        vec_set(i, 2, vec_int((int64_t)(i % 1000)));
    }
    const uint32_t tags[] = {INT_ONLY, INT_ONLY, INT_ONLY};
    const plan_ref mod = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 0, 0, 2, exec_test_col(&fixture, 0),
                                        exec_test_int(&fixture, 5));
    const plan_ref x = exec_test_col(&fixture, 2);
    const plan_ref keys[] = {mod, exec_test_col(&fixture, 1)};
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr), item(builtin("sum", 1), 1, &x)};
    return vec_group(tags, filtered, 2, keys, 2, items);
}

/* count(*) with a filter beside sum without one. */
static cn_status vec_filter_item(bool filtered)
{
    vec_width = 3;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        vec_set(i, 0, vec_int((int64_t)(i % VEC_GROUPS)));
        vec_set(i, 1, i % 5 == 0 ? vec_null() : vec_int((int64_t)(i % 7) - 3));
        vec_set(i, 2, vec_int((int64_t)(i % 1000)));
    }
    const uint32_t tags[] = {INT_ONLY, INT_ONLY, INT_ONLY};
    const plan_ref positive = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2,
                                             exec_test_col(&fixture, 1), exec_test_int(&fixture, 0));
    const plan_ref x = exec_test_col(&fixture, 2);
    const plan_ref keys[] = {exec_test_col(&fixture, 0)};
    const plan_ref items[] = {filtered_item(builtin("count", 0), 0, nullptr, positive), item(builtin("sum", 1), 1, &x)};
    return vec_group(tags, filtered, 1, keys, 2, items);
}

/* Sum and avg of floats that are multiples of one half, so that every sum is exact in any order. */
static cn_status vec_float_sum(bool filtered)
{
    vec_width = 2;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        vec_set(i, 0, vec_int((int64_t)(i % VEC_GROUPS)));
        vec_set(i, 1, i % 6 == 0 ? vec_null() : vec_float((double)((int64_t)(i % 9) - 4) * 0.5));
    }
    const uint32_t tags[] = {INT_ONLY, FLOAT_ONLY};
    const plan_ref x = exec_test_col(&fixture, 1);
    const plan_ref keys[] = {exec_test_col(&fixture, 0)};
    const plan_ref items[] = {item(builtin("sum", 1), 1, &x), item(builtin("avg", 1), 1, &x),
                              item(builtin("count", 1), 1, &x)};
    return vec_group(tags, filtered, 1, keys, 3, items);
}

/* Integers whose running group sum passes INT64_MAX and comes back into range: each group's rows alternate +X and -X,
 * with X near INT64_MAX, so the sum is X or 0. Unfiltered, since a filter would keep the +X rows alone. */
static cn_status vec_big_sum(void)
{
    vec_width = 2;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        vec_set(i, 0, vec_int((int64_t)(i % 7)));
        const int64_t big = INT64_MAX - 3;
        vec_set(i, 1, vec_int(i / 7 % 2 == 0 ? big : -big));
    }
    const uint32_t tags[] = {INT_ONLY, INT_ONLY};
    const plan_ref x = exec_test_col(&fixture, 1);
    const plan_ref keys[] = {exec_test_col(&fixture, 0)};
    const plan_ref items[] = {item(builtin("sum", 1), 1, &x), item(builtin("avg", 1), 1, &x)};
    return vec_group(tags, false, 1, keys, 2, items);
}

/* Integers whose group sum leaves the int64 range: both plans raise the same error. */
static cn_status vec_overflow(void)
{
    vec_width = 2;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        vec_set(i, 0, vec_int((int64_t)(i % 7)));
        vec_set(i, 1, vec_int(INT64_MAX - (int64_t)(i % 5)));
    }
    const uint32_t tags[] = {INT_ONLY, INT_ONLY};
    const plan_ref x = exec_test_col(&fixture, 1);
    const plan_ref keys[] = {exec_test_col(&fixture, 0)};
    const plan_ref items[] = {item(builtin("sum", 1), 1, &x)};
    const plan_ref sorted = sort_group(vec_input(tags, false), 1, keys, 1, items);
    const plan_ref hashed = hash_group(vec_input(tags, false), 1, keys, 1, items);
    uint32_t batches = 0;
    const cn_status a = exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches);
    const cn_status b = exec_test_rows(&fixture, hashed, GRANT, got, sizeof got, &batches);
    return a != CN_OK && a == b ? CN_OK : CN_ERR_INTERNAL;
}

/* Three integer keys where many groups share their first two, and an integer argument: the new record's three key
 * values must all be right. */
static cn_status vec_three_keys(bool filtered)
{
    vec_width = 4;
    for (uint32_t i = 0; i < VEC_ROWS; i++) {
        vec_set(i, 0, vec_int((int64_t)(i % 3)));
        vec_set(i, 1, vec_int((int64_t)(i % 4)));
        vec_set(i, 2, i % 11 == 0 ? vec_null() : vec_int((int64_t)(i * 5 % 50)));
        vec_set(i, 3, vec_int((int64_t)(i % 9)));
    }
    const uint32_t tags[] = {INT_ONLY, INT_ONLY, INT_ONLY, INT_ONLY};
    const plan_ref x = exec_test_col(&fixture, 3);
    const plan_ref keys[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1), exec_test_col(&fixture, 2)};
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr), item(builtin("sum", 1), 1, &x)};
    return vec_group(tags, filtered, 3, keys, 2, items);
}

/* VEC_NUM of a node: integers up to VEC_SCAN_PLAIN, then integers and floats alternate, so the later batches of the
 * scan hold a cell column of both. */
static val_ref vec_num_value(uint64_t id)
{
    if (id <= VEC_SCAN_PLAIN || id % 2 == 1) return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)id};
    return (val_ref){.tag = FMT_TAG_FLOAT, .u.f = (double)id + 0.5};
}

static void vec_scan_prop(uint64_t id, uint64_t key, val_ref value)
{
    CN_ASSERT(store_dbl.n_props < SD_PROPS);
    store_dbl.prop[store_dbl.n_props++] =
        (struct sd_prop){.owner = {.kind = FMT_TAG_NODE, .graph = VEC_GRAPH, .node = id, .rel_id = id},
                         .key = key,
                         .v = value,
                         .live = true};
}

static void vec_scan_graph(void)
{
    sd_reset();
    for (uint64_t id = 1; id <= VEC_SCAN_NODES; id++) {
        sd_node_add(VEC_GRAPH, id);
        sd_node_labels(VEC_GRAPH, id, (const uint64_t[]){VEC_LABEL}, 1);
        vec_scan_prop(id, VEC_NUM, vec_num_value(id));
        vec_scan_prop(id, VEC_EVERY, (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(id % 7)});
    }
}

/* A node Scan: the node, VEC_NUM (a FIXED8 integer column in the first batches, a cell column later) and VEC_EVERY. */
static plan_ref vec_scan(void)
{
    const uint32_t tags[] = {1u << FMT_TAG_NODE, PLAN_TYPE_ANY_TAGS, INT_ONLY};
    const uint64_t keys[] = {VEC_NUM, VEC_EVERY};
    const plan_ref labels = exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, VEC_LABEL, 0, 0);
    struct plan_scan params = {.element = PLAN_ELEMENT_NODE, .graph = VEC_GRAPH, .labels = labels};
    for (uint32_t i = 0; i < 2; i++) CN_ASSERT(plan_list_append(&fixture.arena, &params.props, keys[i]) == CN_OK);
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &params, sizeof params, 3, tags);
    struct plan_physical physical = {.min_slabs = (uint16_t)(2 + 1 + 2 * 2)};
    struct plan_node *pinned = nullptr;
    CN_ASSERT(plan_node_pin(&fixture.arena, root, &pinned) == CN_OK);
    pinned->physical = exec_test_object(&fixture, &physical, sizeof physical);
    plan_node_unpin(&fixture.arena, root);
    return root;
}

/* The scan's batches, once FIXED8 and once cells, through count, count, sum and avg of VEC_NUM, by VEC_EVERY. */
static void mixed_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    vec_scan_graph();
    fixture.ctx.txn = (struct txn *)(void *)&vec_txn;
    const plan_ref num = exec_test_col(&fixture, 1);
    const plan_ref keys[] = {exec_test_col(&fixture, 2)};
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr), item(builtin("count", 1), 1, &num),
                              item(builtin("sum", 1), 1, &num), item(builtin("avg", 1), 1, &num)};
    const plan_ref sorted = sort_group(vec_scan(), 1, keys, 4, items);
    const plan_ref hashed = hash_group(vec_scan(), 1, keys, 4, items);
    uint32_t batches = 0;
    const cn_status a = exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches);
    const cn_status b = exec_test_rows(&fixture, hashed, GRANT, got, sizeof got, &batches);
    CN_CHECK(a == CN_OK && b == CN_OK && want[0] != 0 && bag_equal(want, got));
    sd_reset();
    for (uint64_t id = 1; id <= 240; id++) {
        sd_node_add(VEC_GRAPH, id);
        sd_node_labels(VEC_GRAPH, id, (const uint64_t[]){VEC_LABEL}, 1);
        cn_slice text = {(const uint8_t *)"abcdef", id % 6 + 1};
        vec_scan_prop(id, VEC_NUM, (val_ref){.tag = FMT_TAG_STRING, .u.s = text});
        vec_scan_prop(id, VEC_EVERY, (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(id % 7)});
    }
    const plan_ref cols[] = {num, keys[0]};
    const plan_ref funcs[] = {items[0], item(builtin("avg", 1), 1, &keys[0])};
    for (uint32_t n = 1; n <= 2; n++) {
        plan_ref root = hash_group(vec_scan(), n, cols, 3 - n, funcs);
        fixture.ctx.read_only = false;
        CN_CHECK(exec_test_rows(&fixture, root, GRANT, want, sizeof want, &batches) == CN_OK);
        fixture.ctx.read_only = true;
        CN_CHECK(exec_test_rows(&fixture, root, GRANT, got, sizeof got, &batches) == CN_OK && want[0] &&
                 bag_equal(want, got));
    }
    CN_CHECK(exec_test_close(&fixture));
}

/* At the small grant the table spills; the input is FIXED8, and the groups are the sort plan's. */
static cn_status vec_spill(void)
{
    const plan_ref key = exec_test_col(&fixture, 0);
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr), item(builtin("sum", 1), 1, &key)};
    const plan_ref keys[] = {key};
    const plan_ref sorted = sort_group(big_input(true), 1, keys, 2, items);
    const plan_ref hashed = hash_group(big_input(true), 1, keys, 2, items);
    uint32_t batches = 0;
    const cn_status a = exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches);
    exec_hg_test_fixed = true;
    const uint64_t before = exec_hg_test_spilled;
    const cn_status b = exec_test_rows(&fixture, hashed, GRANT_SMALL, got, sizeof got, &batches);
    const bool spilled = exec_hg_test_spilled > before;
    exec_hg_test_fixed = false;
    return a == CN_OK && b == CN_OK && spilled && bag_equal(want, got) ? CN_OK : CN_ERR_INTERNAL;
}

static void vectors_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    for (uint32_t f = 0; f < 2; f++) {
        const bool filtered = f != 0;
        CN_CHECK(vec_int_keys(filtered) == CN_OK);
        CN_CHECK(vec_float_keys(filtered) == CN_OK);
        CN_CHECK(vec_bool_keys(filtered) == CN_OK);
        CN_CHECK(vec_text_key(filtered) == CN_OK);
        CN_CHECK(vec_expr_key(filtered) == CN_OK);
        CN_CHECK(vec_filter_item(filtered) == CN_OK);
        CN_CHECK(vec_float_sum(filtered) == CN_OK);
        CN_CHECK(vec_three_keys(filtered) == CN_OK);
    }
    CN_CHECK(vec_big_sum() == CN_OK);
    CN_CHECK(vec_overflow() == CN_OK);
    CN_CHECK(vec_spill() == CN_OK);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_hagg_vectors_equal)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, vectors_body);
    ok = ok && exec_test_run(&fixture, mixed_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

CN_TEST(u_exec_hagg_equal)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, equal_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_hagg_spill)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, spill_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

CN_TEST(u_exec_hagg_grant)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, grant_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

CN_TEST(u_exec_hagg_pass)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, pass_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_hdistinct_equal)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, distinct_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

CN_TEST(u_exec_hagg_choose)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, choose_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

CN_TEST(u_exec_agg_large_args)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, large_args_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

enum : uint32_t { GROUP_PAIRS = 6000, GROUP_MAP_KEYS = 2000 };

/* Gremlin group() over GROUP_PAIRS pairs (toString(i % GROUP_MAP_KEYS), i), whose list passes the inline bound many
 * times: the map has every key once, with the last value given for it. */
static void group_map_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    static char out[256];
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const struct func_entry *found = nullptr;
    CN_CHECK(exec_func_find(fixture.ctx.funcs, 4, (cn_slice){(const uint8_t *)"group", 5}, 2, &found) == CN_OK);
    const plan_ref zero = exec_test_int(&fixture, 0);
    plan_ref root = exec_test_values(&fixture, 1, 1, &zero, any_tags());
    const plan_ref list = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("range", 2), 0, 2,
                                         exec_test_int(&fixture, 0), exec_test_int(&fixture, GROUP_PAIRS - 1));
    struct plan_unwind unwind = {.list = list, .out_col = 1};
    root = exec_test_node(&fixture, PLAN_OP_UNWIND, root, &unwind, sizeof unwind, 2, any_tags());
    const plan_ref i = exec_test_col(&fixture, 1);
    const plan_ref mod = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 0, 0, 2, i,
                                        exec_test_int(&fixture, GROUP_MAP_KEYS));
    plan_ref cols[3] = {exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("toString", 1), 0, 1, mod), i};
    struct plan_project pairs = {.items = exec_test_list(&fixture, 2, cols)};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &pairs, sizeof pairs, 2, any_tags());
    const plan_ref args[2] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1)};
    const plan_ref group = item(exec_func_id(fixture.ctx.funcs, found), 2, args);
    struct plan_aggregate params = {.functions = exec_test_list(&fixture, 1, &group)};
    root = exec_test_node(&fixture, PLAN_OP_AGGREGATE, root, &params, sizeof params, 1, any_tags());
    const plan_ref map = exec_test_col(&fixture, 0);
    cols[0] = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("size", 1), 0, 1,
                             exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("keys", 1), 0, 1, map));
    cols[1] = exec_test_expr(&fixture, PLAN_EXPR_INDEX, 0, 0, 0, 2, map, exec_test_str(&fixture, "0"));
    cols[2] = exec_test_expr(&fixture, PLAN_EXPR_INDEX, 0, 0, 0, 2, map, exec_test_str(&fixture, "1999"));
    struct plan_project view = {.items = exec_test_list(&fixture, 3, cols)};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &view, sizeof view, 3, any_tags());
    root = exec_test_result(&fixture, root, 3, any_tags());
    CN_CHECK(exec_test_rows(&fixture, root, GRANT_SMALL, out, sizeof out, &batches) == CN_OK);
    CN_CHECK(strcmp(out, "2000,4000,5999;") == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_agg_group_map)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, group_map_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_hagg_limits)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, limits_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
