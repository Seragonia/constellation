#include "cn_test.h"
#include "exec_test.h"

#include <math.h>
#include <stdlib.h>

enum : uint32_t {
    INT_TAGS = 1u << FMT_TAG_INTEGER,
    JOIN_ROWS = 24,
    BIG_LEFT = 3000,
    BIG_RIGHT = 12000,
    BIG_KEYS = 4000,
    ONE_RIGHT = 9000,
    LONG_REPEAT = 101,
    LONG_TEXT = 990,
    MULTI_BUILD = 30000,
    MULTI_KEYS = 5000,
    SMALL_BUILD = 6000,
    SMALL_KEYS = 3,
    ROWS_MAX = 16384,
    COLS_MAX = 32,
    TEXT_MAX = 1u << 20,
    GRANT = 40,
    GRANT_SMALL = 32,
    GRANT_LARGE = 200,
};
enum : uint64_t { LEFT_SEED = 0x9E3779B97F4A7C15ull, RIGHT_SEED = 0xD1B54A32D192ED03ull };

static struct exec_test fixture;
static char want[TEXT_MAX];
static char got[TEXT_MAX];
static char again[TEXT_MAX];
static uint8_t multi_seen[MULTI_BUILD];

static uint64_t next_rand(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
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
    static uint32_t tags[COLS_MAX];
    for (uint32_t i = 0; i < COLS_MAX; i++) tags[i] = PLAN_TYPE_ANY_TAGS;
    return tags;
}

/* A join key cell from 11 kinds: integers 0 to 3, the float 1.0 (it meets the integer 1), 0.0, -0.0, NaN, null and the
 * strings "a" and "b". */
static plan_ref join_key(uint32_t k)
{
    static const double floats[] = {1.0, 0.0, -0.0, NAN};
    static const char *const strings[] = {"a", "b"};
    if (k < 4) return exec_test_int(&fixture, (int64_t)k);
    if (k < 8) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = floats[k - 4]});
    if (k == 8) return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
    return exec_test_str(&fixture, strings[k - 9]);
}

/* JOIN_ROWS rows of (key, key2, id): the keys from join_key, or integers 0 to 3 only; id is the row number. The same
 * rows on every call. */
static plan_ref join_input(uint64_t seed, bool ints_only)
{
    static plan_ref cells[JOIN_ROWS * 3];
    uint64_t state = seed;
    for (uint32_t r = 0; r < JOIN_ROWS; r++) {
        for (uint32_t c = 0; c < 2; c++) {
            const uint32_t pick = (uint32_t)(next_rand(&state) % 11);
            cells[r * 3 + c] = ints_only ? exec_test_int(&fixture, pick % 4) : join_key(pick);
        }
        cells[r * 3 + 2] = exec_test_int(&fixture, r);
    }
    return exec_test_values(&fixture, JOIN_ROWS, 3, cells, any_tags());
}

/* Rows of (key, id) with id = i and key = i mod keys + offset, from an Unwind over range(0, rows - 1). */
static plan_ref big_side(uint32_t rows, uint32_t keys, uint32_t offset)
{
    const plan_ref zero = exec_test_int(&fixture, 0);
    plan_ref root = exec_test_values(&fixture, 1, 1, &zero, any_tags());
    const plan_ref list = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("range", 2), 0, 2,
                                         exec_test_int(&fixture, 0), exec_test_int(&fixture, rows - 1));
    struct plan_unwind unwind = {.list = list, .out_col = 1};
    root = exec_test_node(&fixture, PLAN_OP_UNWIND, root, &unwind, sizeof unwind, 2, any_tags());
    const plan_ref mod = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 0, 0, 2, exec_test_col(&fixture, 1),
                                        exec_test_int(&fixture, keys));
    const plan_ref key =
        exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 0, 0, 2, mod, exec_test_int(&fixture, offset));
    const plan_ref items[] = {key, exec_test_col(&fixture, 1)};
    struct plan_project project = {.items = exec_test_list(&fixture, 2, items)};
    return exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 2, any_tags());
}

static plan_ref sort_key_of(plan_ref expr)
{
    struct plan_sort_key key = {.expr = expr};
    return exec_test_object(&fixture, &key, sizeof key);
}

/* A Sort of child, n_cols wide, on keys over its own columns: the sort-based Join's input. */
static plan_ref sorted_on(plan_ref child, uint32_t n_cols, uint32_t n_keys, const plan_ref *keys)
{
    plan_ref sort_keys[COLS_MAX];
    for (uint32_t i = 0; i < n_keys; i++) sort_keys[i] = sort_key_of(keys[i]);
    struct plan_sort sort = {.keys = exec_test_list(&fixture, n_keys, sort_keys)};
    return exec_test_node(&fixture, PLAN_OP_SORT, child, &sort, sizeof sort, n_cols, any_tags());
}

/* A Result over a join of op (PLAN_OP_HASH_JOIN, or PLAN_OP_JOIN with a Sort on each side). The keys of the Join are
 * over the pair's columns (the right ones from n_left on); right_own are the same keys over the right input's own
 * columns, for its Sort. */
static plan_ref join_of(uint16_t op, plan_ref left, plan_ref right, uint32_t n_left, uint32_t n_right, uint32_t n_keys,
                        const plan_ref *left_keys, const plan_ref *right_keys, const plan_ref *right_own,
                        plan_ref predicate, uint8_t rule)
{
    if (op == PLAN_OP_JOIN) {
        left = sorted_on(left, n_left, n_keys, left_keys);
        right = sorted_on(right, n_right, n_keys, right_own);
    }
    struct plan_join params = {.left_keys = exec_test_list(&fixture, n_keys, left_keys),
                               .right_keys = exec_test_list(&fixture, n_keys, right_keys),
                               .predicate = predicate,
                               .missing_rule = rule};
    const uint32_t n_out = n_left + n_right;
    plan_ref node = exec_test_node(&fixture, op, left, &params, sizeof params, n_out, any_tags());
    struct plan_node *pinned = nullptr;
    CN_ASSERT(plan_node_child_add(&fixture.arena, node, right) == CN_OK);
    CN_ASSERT(plan_node_pin(&fixture.arena, node, &pinned) == CN_OK);
    pinned->join_kind = PLAN_JOIN_INNER;
    plan_node_unpin(&fixture.arena, node);
    return exec_test_result(&fixture, node, n_out, any_tags());
}

/* The pair's left id (column 2) less than its right id (column 5), or no predicate. */
static plan_ref residual(bool on)
{
    if (!on) return 0;
    return exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, exec_test_col(&fixture, 2),
                          exec_test_col(&fixture, 5));
}

static plan_ref less(plan_ref a, plan_ref b)
{
    return exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, a, b);
}

static plan_ref plus_zero(uint32_t col)
{
    return exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 0, 0, 2, exec_test_col(&fixture, col),
                          exec_test_int(&fixture, 0));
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

static bool same_rows(const char *want_text, const char *got_text)
{
    const bool same = bag_equal(want_text, got_text);
    if (!same) printf("  want %s\n  got %s\n", want_text, got_text);
    return same;
}

struct equal_case {
    uint32_t n_keys;
    bool residual;
    uint8_t rule;
};

static const struct equal_case equal_cases[] = {
    {1, false, PLAN_NULL_NEVER_EQUAL},
    {2, false, PLAN_NULL_NEVER_EQUAL},
    {1, true, PLAN_NULL_NEVER_EQUAL},
    {1, false, PLAN_SQL_NOT_DISTINCT},
};

static void equal_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    for (size_t c = 0; c < sizeof equal_cases / sizeof equal_cases[0]; c++) {
        const struct equal_case *k = &equal_cases[c];
        const plan_ref lk[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1)};
        const plan_ref rk[] = {exec_test_col(&fixture, 3), exec_test_col(&fixture, 4)};
        const plan_ref own[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 1)};
        const plan_ref sorted = join_of(PLAN_OP_JOIN, join_input(LEFT_SEED, false), join_input(RIGHT_SEED, false), 3, 3,
                                        k->n_keys, lk, rk, own, residual(k->residual), k->rule);
        const plan_ref hashed = join_of(PLAN_OP_HASH_JOIN, join_input(LEFT_SEED, false), join_input(RIGHT_SEED, false),
                                        3, 3, k->n_keys, lk, rk, own, residual(k->residual), k->rule);
        CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches) == CN_OK);
        CN_CHECK(exec_test_rows(&fixture, hashed, GRANT, got, sizeof got, &batches) == CN_OK);
        CN_CHECK(want[0] != '\0' && same_rows(want, got));
    }
    CN_CHECK(exec_test_close(&fixture));
}

static void expr_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const plan_ref lk[] = {exec_test_col(&fixture, 0)};
    const plan_ref rk[] = {plus_zero(3)};
    const plan_ref own[] = {plus_zero(0)};
    const plan_ref sorted = join_of(PLAN_OP_JOIN, join_input(LEFT_SEED, true), join_input(RIGHT_SEED, true), 3, 3, 1,
                                    lk, rk, own, 0, PLAN_NULL_NEVER_EQUAL);
    const plan_ref hashed = join_of(PLAN_OP_HASH_JOIN, join_input(LEFT_SEED, true), join_input(RIGHT_SEED, true), 3, 3,
                                    1, lk, rk, own, 0, PLAN_NULL_NEVER_EQUAL);
    CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches) == CN_OK);
    CN_CHECK(exec_test_rows(&fixture, hashed, GRANT, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(want[0] != '\0' && same_rows(want, got));
    CN_CHECK(exec_test_close(&fixture));
}

static void spill_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const plan_ref lk[] = {exec_test_col(&fixture, 0)};
    const plan_ref rk[] = {exec_test_col(&fixture, 2)};
    const plan_ref own[] = {exec_test_col(&fixture, 0)};
    const plan_ref sorted = join_of(PLAN_OP_JOIN, big_side(BIG_LEFT, BIG_KEYS, 0), big_side(BIG_RIGHT, BIG_KEYS, 0), 2,
                                    2, 1, lk, rk, own, 0, PLAN_NULL_NEVER_EQUAL);
    CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches) == CN_OK);
    exec_hg_test_fixed = true;
    uint64_t before = exec_hg_test_spilled;
    const plan_ref small = join_of(PLAN_OP_HASH_JOIN, big_side(BIG_LEFT, BIG_KEYS, 0), big_side(BIG_RIGHT, BIG_KEYS, 0),
                                   2, 2, 1, lk, rk, own, 0, PLAN_NULL_NEVER_EQUAL);
    const cn_status small_status = exec_test_rows(&fixture, small, GRANT_SMALL, got, sizeof got, &batches);
    const bool grew = exec_hg_test_spilled > before;
    before = exec_hg_test_spilled;
    const plan_ref large = join_of(PLAN_OP_HASH_JOIN, big_side(BIG_LEFT, BIG_KEYS, 0), big_side(BIG_RIGHT, BIG_KEYS, 0),
                                   2, 2, 1, lk, rk, own, 0, PLAN_NULL_NEVER_EQUAL);
    const cn_status large_status = exec_test_rows(&fixture, large, GRANT_LARGE, again, sizeof again, &batches);
    const bool stayed = exec_hg_test_spilled == before;
    exec_hg_test_fixed = false;
    CN_CHECK(small_status == CN_OK && grew);
    CN_CHECK(large_status == CN_OK && stayed);
    CN_CHECK(same_rows(want, got) && same_rows(want, again));
    CN_CHECK(exec_test_close(&fixture));
}

/* Left: two rows of key 7 (ids 0 and 1). Right: ONE_RIGHT rows of key 7 (ids from 0). Residual: right id < 3. */
static plan_ref one_key_left(void)
{
    const plan_ref cells[] = {exec_test_int(&fixture, 7), exec_test_int(&fixture, 0), exec_test_int(&fixture, 7),
                              exec_test_int(&fixture, 1)};
    return exec_test_values(&fixture, 2, 2, cells, any_tags());
}

static const char one_key_want[] = "7,0,7,0;7,0,7,1;7,0,7,2;7,1,7,0;7,1,7,1;7,1,7,2;";

static void one_key_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const plan_ref lk[] = {exec_test_col(&fixture, 0)};
    const plan_ref rk[] = {exec_test_col(&fixture, 2)};
    const plan_ref own[] = {exec_test_col(&fixture, 0)};
    const plan_ref sorted =
        join_of(PLAN_OP_JOIN, one_key_left(), big_side(ONE_RIGHT, 1, 7), 2, 2, 1, lk, rk, own,
                less(exec_test_col(&fixture, 3), exec_test_int(&fixture, 3)), PLAN_NULL_NEVER_EQUAL);
    CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches) == CN_OK);
    exec_hg_test_fixed = true;
    const uint64_t before = exec_hg_test_spilled;
    const plan_ref hashed =
        join_of(PLAN_OP_HASH_JOIN, one_key_left(), big_side(ONE_RIGHT, 1, 7), 2, 2, 1, lk, rk, own,
                less(exec_test_col(&fixture, 3), exec_test_int(&fixture, 3)), PLAN_NULL_NEVER_EQUAL);
    const cn_status status = exec_test_rows(&fixture, hashed, GRANT_SMALL, got, sizeof got, &batches);
    const bool grew = exec_hg_test_spilled > before;
    exec_hg_test_fixed = false;
    CN_CHECK(status == CN_OK && grew);
    CN_CHECK(same_rows(one_key_want, want) && same_rows(one_key_want, got));
    CN_CHECK(exec_test_close(&fixture));
}

static plan_ref null_cell(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

/* JOIN_ROWS rows of (key, value, id) over integer columns only, keys 0 to 3 and values -2 to 2, a null in about one
 * row of five in each; id is the row number. The same rows on every call. */
static plan_ref int_input(uint64_t seed)
{
    static const uint32_t tags[] = {INT_TAGS, INT_TAGS, INT_TAGS};
    static plan_ref cells[JOIN_ROWS * 3];
    uint64_t state = seed;
    for (uint32_t r = 0; r < JOIN_ROWS; r++) {
        const uint64_t key = next_rand(&state) % 5, value = next_rand(&state) % 6;
        cells[r * 3] = key == 4 ? null_cell() : exec_test_int(&fixture, (int64_t)key);
        cells[r * 3 + 1] = value == 5 ? null_cell() : exec_test_int(&fixture, (int64_t)value - 2);
        cells[r * 3 + 2] = exec_test_int(&fixture, r);
    }
    return exec_test_values(&fixture, JOIN_ROWS, 3, cells, tags);
}

/* An equi-join on key, with the predicate left value < right value over integer columns (tested from the vectors),
 * and the same predicate with an arithmetic operand (not vector-shaped); each HashJoin equals the sort-based Join. */
static void int_predicate_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const plan_ref lk[] = {exec_test_col(&fixture, 0)};
    const plan_ref rk[] = {exec_test_col(&fixture, 3)};
    const plan_ref own[] = {exec_test_col(&fixture, 0)};
    const plan_ref preds[] = {less(exec_test_col(&fixture, 1), exec_test_col(&fixture, 4)),
                              less(plus_zero(1), exec_test_col(&fixture, 4))};
    for (uint32_t p = 0; p < sizeof preds / sizeof preds[0]; p++) {
        const plan_ref sorted = join_of(PLAN_OP_JOIN, int_input(LEFT_SEED), int_input(RIGHT_SEED), 3, 3, 1, lk, rk, own,
                                        preds[p], PLAN_NULL_NEVER_EQUAL);
        const plan_ref hashed = join_of(PLAN_OP_HASH_JOIN, int_input(LEFT_SEED), int_input(RIGHT_SEED), 3, 3, 1, lk, rk,
                                        own, preds[p], PLAN_NULL_NEVER_EQUAL);
        CN_CHECK(exec_test_rows(&fixture, sorted, GRANT, want, sizeof want, &batches) == CN_OK);
        CN_CHECK(exec_test_rows(&fixture, hashed, GRANT, got, sizeof got, &batches) == CN_OK);
        CN_CHECK(want[0] != '\0' && same_rows(want, got));
    }
    CN_CHECK(exec_test_close(&fixture));
}

/* A key of about 100 KB on both sides: the same 990-byte string 101 times, then a small tag, so rows differ only
 * past the key window. Cells above 1,000 bytes are large values, which val_key does not key yet; repeating a column
 * makes the long key from short values. */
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

static void long_key_body(void *, uint32_t, int *failed)
{
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    plan_ref lk[LONG_REPEAT + 1];
    plan_ref rk[LONG_REPEAT + 1];
    for (uint32_t i = 0; i < LONG_REPEAT; i++) {
        lk[i] = exec_test_col(&fixture, 1);
        rk[i] = exec_test_col(&fixture, 4);
    }
    lk[LONG_REPEAT] = exec_test_col(&fixture, 2);
    rk[LONG_REPEAT] = exec_test_col(&fixture, 5);
    const plan_ref joined =
        join_of(PLAN_OP_HASH_JOIN, long_side(3, (const uint32_t[]){1, 2, 3}, (const uint32_t[]){1, 2, 2}),
                long_side(3, (const uint32_t[]){12, 10, 11}, (const uint32_t[]){1, 2, 3}), 3, 3, LONG_REPEAT + 1, lk,
                rk, nullptr, 0, PLAN_NULL_NEVER_EQUAL);
    const plan_ref items[] = {exec_test_col(&fixture, 0), exec_test_col(&fixture, 3)};
    struct plan_project project = {.items = exec_test_list(&fixture, 2, items)};
    const uint32_t id_tags[] = {INT_TAGS, INT_TAGS};
    const plan_ref ids = exec_test_node(&fixture, PLAN_OP_PROJECT, joined, &project, sizeof project, 2, id_tags);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, ids, 2, id_tags), GRANT, got, sizeof got, &batches) ==
             CN_OK);
    CN_CHECK(same_rows("1,12;2,10;3,10;", got));
    CN_CHECK(exec_test_close(&fixture));
}

/* The multi table: build records of key i mod keys and body i, then probes of keys 0 to probes - 1, each probe's
 * matches enumerated with exec_hg_match. Each build record must come out exactly once. */
static cn_status multi_feed(struct exec_hg *hg, uint64_t build, uint64_t keys, bool *spilled)
{
    for (uint64_t i = 0; i < build; i++) {
        const uint64_t key = i % keys;
        struct exec_hg_rec *rec = nullptr;
        CN_TRY(exec_hg_insert(hg, exec_hg_hash((const uint8_t *)&key, 8), (const uint8_t *)&key, 8, 8, &rec));
        memcpy(exec_hg_body(rec), &i, sizeof i);
    }
    return exec_hg_built(hg, spilled);
}

static cn_status multi_defer(struct exec_hg *hg, uint64_t probes)
{
    for (uint64_t p = 0; p < probes; p++)
        CN_TRY(exec_hg_defer(hg, exec_hg_hash((const uint8_t *)&p, 8), (const uint8_t *)&p, 8));
    return exec_hg_finish(hg);
}

static cn_status multi_match(struct exec_hg *hg, uint64_t build, uint64_t keys, uint64_t *matched)
{
    struct exec_hg_rec *probe = nullptr;
    cn_status status = exec_hg_next_probe(hg, &probe);
    while (status == CN_OK) {
        uint64_t k = 0;
        memcpy(&k, exec_hg_body(probe), sizeof k);
        const uint64_t hash = probe->hash;
        uint64_t at = EXEC_HG_FIRST;
        for (;;) {
            struct exec_hg_rec *rec = nullptr;
            CN_TRY(exec_hg_match(hg, hash, &at, &rec));
            if (rec == nullptr) break;
            if (rec->key_len != 8) return CN_ERR_INTERNAL;
            uint64_t key = 0;
            uint64_t i = 0;
            memcpy(&key, exec_hg_key(rec), sizeof key);
            if (key != k) continue;
            memcpy(&i, exec_hg_body(rec), sizeof i);
            if (i >= build || i % keys != k || multi_seen[i] != 0) return CN_ERR_INTERNAL;
            multi_seen[i] = 1;
            (*matched)++;
        }
        status = exec_hg_next_probe(hg, &probe);
    }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status multi_pass(uint64_t build, uint64_t keys, uint64_t probes, bool *spilled, uint64_t *matched)
{
    struct exec_hg *hg = nullptr;
    const struct exec_hg_spec spec = {.min_slabs = EXEC_HG_MIN_SLABS, .multi = true};
    cn_status status = exec_hg_open(&hg, &fixture.ctx.run, &spec);
    if (status == CN_OK) status = multi_feed(hg, build, keys, spilled);
    if (status == CN_OK && *spilled) status = multi_defer(hg, probes);
    if (status == CN_OK && *spilled) status = multi_match(hg, build, keys, matched);
    exec_hg_close(hg);
    return status;
}

static void multi_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    bool spilled = false;
    uint64_t matched = 0;
    memset(multi_seen, 0, sizeof multi_seen);
    cn_status status = multi_pass(MULTI_BUILD, MULTI_KEYS, MULTI_KEYS, &spilled, &matched);
    CN_CHECK(status == CN_OK && spilled && matched == MULTI_BUILD);
    exec_hg_test_mask = 0;
    spilled = false;
    matched = 0;
    memset(multi_seen, 0, sizeof multi_seen);
    status = multi_pass(SMALL_BUILD, SMALL_KEYS, SMALL_KEYS, &spilled, &matched);
    exec_hg_test_mask = UINT64_MAX;
    CN_CHECK(status == CN_OK && spilled && matched == SMALL_BUILD);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_hjoin_equal)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, equal_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_hjoin_expr_key)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, expr_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_hjoin_spill)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, spill_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

CN_TEST(u_exec_hjoin_one_key)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, one_key_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

CN_TEST(u_exec_hjoin_int_predicate)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, int_predicate_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_hjoin_long_key)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, long_key_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_hg_multi)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    exec_hg_test_fixed = true;
    bool ok = exec_test_run(&fixture, multi_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    exec_hg_test_mask = UINT64_MAX;
    CN_CHECK(ok);
}
