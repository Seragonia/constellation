#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint64_t { GRAPH = 3 };

static struct exec_test fixture;
static uint8_t fake_txn;

static plan_ref expr(uint8_t kind, uint8_t oper, uint32_t n, plan_ref first, plan_ref second)
{
    return n == 0   ? exec_test_expr(&fixture, kind, oper, 0, 0, 0)
           : n == 1 ? exec_test_expr(&fixture, kind, oper, 0, 0, 1, first)
                    : exec_test_expr(&fixture, kind, oper, 0, 0, 2, first, second);
}

static plan_ref ints(uint32_t n, const int64_t *values)
{
    plan_ref items[16] = {0};
    for (uint32_t i = 0; i < n; i++) items[i] = exec_test_int(&fixture, values[i]);
    struct plan_expr list = {.kind = PLAN_EXPR_LIST, .child_count = n, .children = exec_test_list(&fixture, n, items)};
    return exec_test_object(&fixture, &list, sizeof list);
}

static plan_ref name_rec(const char *text)
{
    struct plan_name name = {.len = strlen(text), .bytes = exec_test_object(&fixture, text, (uint32_t)strlen(text))};
    return exec_test_object(&fixture, &name, sizeof name);
}

static plan_ref prop(const char *key, plan_ref subject)
{
    return exec_test_expr(&fixture, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name_rec(key), 1, subject);
}

static plan_ref local(uint64_t depth)
{
    return exec_test_expr(&fixture, PLAN_EXPR_LOCAL, 0, depth, 0, 0);
}

static plan_ref null_v(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

/* Appends a value as text: lists [a,b], maps {k:v}, - for null, t and f. */
// NOLINTNEXTLINE(misc-no-recursion): test values nest a few levels
static void text_of(const val_ref *value, char *out, size_t cap, size_t *len)
{
    int n = 0;
    switch (value->tag) {
    case FMT_TAG_INTEGER: n = snprintf(out + *len, cap - *len, "%lld", (long long)value->u.i); break;
    case FMT_TAG_STRING: n = snprintf(out + *len, cap - *len, "%.*s", (int)value->u.s.len, value->u.s.ptr); break;
    case FMT_TAG_NULL: n = snprintf(out + *len, cap - *len, "-"); break;
    case FMT_TAG_UNBOUND: n = snprintf(out + *len, cap - *len, "u"); break;
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: n = snprintf(out + *len, cap - *len, value->tag == FMT_TAG_TRUE ? "t" : "f"); break;
    case FMT_TAG_LIST:
    case FMT_TAG_MAP: {
        bool map = value->tag == FMT_TAG_MAP;
        base_cursor cur = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
        uint64_t count = 0, bytes = 0;
        if (!base_rd_leb128(&cur, &count) || !base_rd_leb128(&cur, &bytes)) return;
        *len += (size_t)snprintf(out + *len, cap - *len, map ? "{" : "[");
        for (uint64_t i = 0; i < count; i++) {
            if (i > 0) *len += (size_t)snprintf(out + *len, cap - *len, ",");
            if (map) {
                uint64_t key_len = 0;
                const uint8_t *key = nullptr;
                if (!base_rd_leb128(&cur, &key_len) || !base_rd_bytes(&cur, key_len, &key)) return;
                *len += (size_t)snprintf(out + *len, cap - *len, "%.*s:", (int)key_len, key);
            }
            val_ref item;
            if (!val_decode(&cur, &item)) return;
            text_of(&item, out, cap, len);
        }
        n = snprintf(out + *len, cap - *len, map ? "}" : "]");
        break;
    }
    default: n = snprintf(out + *len, cap - *len, "?%u", value->tag); break;
    }
    *len += (size_t)n;
}

static cn_status eval(plan_ref expr_ref, const struct exec_batch *batch, val_ref *out)
{
    struct exec_expr compiled;
    CN_TRY(exec_expr_open(&compiled, &fixture.ctx, expr_ref));
    cn_status status = exec_expr_eval(&compiled, batch, 0, out);
    exec_expr_close(&compiled);
    return status;
}

static const struct exec_batch *row_batch;

static bool gives(plan_ref expr_ref, const char *want)
{
    val_ref value;
    char got[512];
    size_t len = 0;
    if (eval(expr_ref, row_batch, &value) != CN_OK) return false;
    text_of(&value, got, sizeof got, &len);
    if (strcmp(got, want) == 0) return true;
    fprintf(stderr, "VALUE got %s want %s\n", got, want);
    return false;
}

static bool fails(plan_ref expr_ref, cn_status code, uint32_t detail)
{
    val_ref value;
    return eval(expr_ref, row_batch, &value) == code && fixture.ctx.run.error->detail == detail;
}

static plan_ref pair(const char *key, plan_ref value)
{
    return prop(key, value);
}

static plan_ref map3(plan_ref first, plan_ref second, plan_ref third)
{
    return exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 3, first, second, third);
}

static void lists_and_maps(int *failed)
{
    const int64_t five[] = {1, 2, 3, 4, 5};
    const plan_ref list = ints(5, five), none = null_v();
    const plan_ref two = exec_test_int(&fixture, 2), minus = exec_test_int(&fixture, -2);
    CN_CHECK(gives(list, "[1,2,3,4,5]") && gives(ints(0, five), "[]"));
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, list, two), "3") &&
             gives(expr(PLAN_EXPR_INDEX, 0, 2, list, minus), "4"));
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, list, exec_test_int(&fixture, 5)), "-") &&
             gives(expr(PLAN_EXPR_INDEX, 0, 2, list, exec_test_int(&fixture, INT64_MIN)), "-"));
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, none, two), "-") && gives(expr(PLAN_EXPR_INDEX, 0, 2, list, none), "-"));
    CN_CHECK(fails(expr(PLAN_EXPR_INDEX, 0, 2, list, exec_test_str(&fixture, "a")), CN_ERR_TYPE,
                   EXEC_DETAIL_INDEX_NOT_INTEGER));
    // Slices: an absent bound is child 0; negative bounds count from the end and clamp.
    CN_CHECK(
        gives(exec_test_expr(&fixture, PLAN_EXPR_SLICE, 0, 0, 0, 3, list, exec_test_int(&fixture, 1), minus), "[2,3]"));
    CN_CHECK(gives(exec_test_expr(&fixture, PLAN_EXPR_SLICE, 0, 0, 0, 3, list, (plan_ref)0, two), "[1,2]"));
    CN_CHECK(gives(exec_test_expr(&fixture, PLAN_EXPR_SLICE, 0, 0, 0, 3, list, minus, (plan_ref)0), "[4,5]"));
    CN_CHECK(gives(exec_test_expr(&fixture, PLAN_EXPR_SLICE, 0, 0, 0, 3, list, exec_test_int(&fixture, -9),
                                  exec_test_int(&fixture, 9)),
                   "[1,2,3,4,5]"));
    CN_CHECK(gives(exec_test_expr(&fixture, PLAN_EXPR_SLICE, 0, 0, 0, 3, list, two, exec_test_int(&fixture, 1)), "[]"));
    CN_CHECK(gives(exec_test_expr(&fixture, PLAN_EXPR_SLICE, 0, 0, 0, 3, list, none, (plan_ref)0), "-"));
    // IN: null when a comparison is unknown and nothing matched.
    const int64_t with_two[] = {1, 2};
    const plan_ref has_null =
        exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 2, exec_test_int(&fixture, 1), null_v());
    CN_CHECK(gives(expr(PLAN_EXPR_IN, 0, 2, two, ints(2, with_two)), "t") &&
             gives(expr(PLAN_EXPR_IN, 0, 2, minus, ints(2, with_two)), "f"));
    CN_CHECK(gives(expr(PLAN_EXPR_IN, 0, 2, two, has_null), "-") &&
             gives(expr(PLAN_EXPR_IN, 0, 2, exec_test_int(&fixture, 1), has_null), "t"));
    CN_CHECK(gives(expr(PLAN_EXPR_IN, 0, 2, none, ints(0, five)), "f") &&
             gives(expr(PLAN_EXPR_IN, 0, 2, two, none), "-"));
    CN_CHECK(fails(expr(PLAN_EXPR_IN, 0, 2, two, two), CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE));
    // Maps: keys in byte order, the last of equal keys kept; .key and ['key'] read them.
    const plan_ref map = map3(pair("zeta", two), pair("alpha", list), pair("zeta", minus));
    CN_CHECK(gives(map, "{alpha:[1,2,3,4,5],zeta:-2}"));
    CN_CHECK(gives(prop("zeta", map), "-2") && gives(prop("beta", map), "-"));
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, map, exec_test_str(&fixture, "alpha")), "[1,2,3,4,5]"));
    CN_CHECK(fails(expr(PLAN_EXPR_INDEX, 0, 2, map, two), CN_ERR_TYPE, EXEC_DETAIL_MAP_KEY_NOT_STRING));
    CN_CHECK(fails(prop("a", two), CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE));
    // A list past an inline value is a counted temp large value, and indexing reads it back.
    plan_ref items[40];
    char text[64];
    for (uint32_t i = 0; i < 40; i++) {
        snprintf(text, sizeof text, "%02u-padding-padding-padding-padding-padding", i);
        items[i] = exec_test_str(&fixture, text);
    }
    struct plan_expr big = {.kind = PLAN_EXPR_LIST, .child_count = 40, .children = exec_test_list(&fixture, 40, items)};
    const plan_ref big_list = exec_test_object(&fixture, &big, sizeof big);
    val_ref value;
    uint64_t live = exec_lobs_live(fixture.ctx.lobs);
    CN_CHECK(eval(big_list, nullptr, &value) == CN_OK && value.tag == FMT_TAG_LOB_REF);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == live + 1);
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, big_list, exec_test_int(&fixture, 37)),
                   "37-padding-padding-padding-padding-padding"));
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, big_list, exec_test_int(&fixture, -3)),
                   "37-padding-padding-padding-padding-padding"));
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, big_list, exec_test_int(&fixture, 40)), "-") &&
             gives(expr(PLAN_EXPR_INDEX, 0, 2, big_list, exec_test_int(&fixture, -41)), "-"));
    CN_CHECK(
        gives(exec_test_expr(&fixture, PLAN_EXPR_SLICE, 0, 0, 0, 3, big_list, exec_test_int(&fixture, -2), (plan_ref)0),
              "[38-padding-padding-padding-padding-padding,"
              "39-padding-padding-padding-padding-padding]"));
    CN_CHECK(gives(exec_test_expr(&fixture, PLAN_EXPR_SLICE, 0, 0, 0, 3, big_list, exec_test_int(&fixture, 39),
                                  exec_test_int(&fixture, 99)),
                   "[39-padding-padding-padding-padding-padding]"));
    CN_CHECK(
        gives(expr(PLAN_EXPR_IN, 0, 2, exec_test_str(&fixture, "39-padding-padding-padding-padding-padding"), big_list),
              "t"));
    // A comprehension over it builds a large list too.
    const plan_ref copy =
        exec_test_expr(&fixture, PLAN_EXPR_COMPREHENSION, PLAN_COMPREHEND_LIST, 0, 0, 3, big_list, 0, 0);
    CN_CHECK(eval(copy, nullptr, &value) == CN_OK && value.tag == FMT_TAG_LOB_REF);
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, copy, exec_test_int(&fixture, -1)),
                   "39-padding-padding-padding-padding-padding"));
}

static plan_ref int_v(int64_t value)
{
    return exec_test_int(&fixture, value);
}

static plan_ref unbound_on_miss(plan_ref case_ref)
{
    struct plan_expr *node = nullptr;
    if (plan_arena_pin(fixture.ctx.arena, case_ref, (void **)&node) != CN_OK) return 0;
    node->flags = PLAN_CASE_UNBOUND_ON_MISS;
    plan_arena_unpin(fixture.ctx.arena, case_ref);
    return case_ref;
}

/* + on two values that are not both numbers: lists append on either side, strings join, anything else is refused. */
static void plus(int *failed)
{
    const int64_t two[] = {1, 2};
    const plan_ref list = ints(2, two), text = exec_test_str(&fixture, "ab");
    CN_CHECK(gives(expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, list, list), "[1,2,1,2]"));
    CN_CHECK(gives(expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, list, int_v(3)), "[1,2,3]"));
    CN_CHECK(gives(expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, text, list), "[ab,1,2]"));
    CN_CHECK(gives(expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, text, exec_test_str(&fixture, "c")), "abc"));
    CN_CHECK(gives(expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, list, null_v()), "-"));
    // A string and a number join, the number as its text, on either side; a boolean does not.
    CN_CHECK(gives(expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, text, int_v(1)), "ab1"));
    CN_CHECK(gives(expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, int_v(1), text), "1ab"));
    CN_CHECK(gives(expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, text, null_v()), "-"));
    CN_CHECK(fails(expr(PLAN_EXPR_ARITH, PLAN_ARITH_SUB, 2, text, text), CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE));
    CN_CHECK(fails(expr(PLAN_EXPR_ARITH, PLAN_ARITH_MOD, 2, list, list), CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE));
}

static void branches(int *failed)
{
    const plan_ref yes = expr(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 2, int_v(1), int_v(1));
    const plan_ref falsy = expr(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 2, int_v(1), int_v(2));
    const plan_ref div0 = expr(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, 2, int_v(1), int_v(0));
    CN_CHECK(fails(div0, CN_ERR_ARGUMENT, EXEC_DETAIL_DIV_ZERO));
    // Only the branch taken runs: the division by zero in the others never does.
    CN_CHECK(gives(
        exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, 5, falsy, div0, yes, int_v(2), div0), "2"));
    CN_CHECK(
        gives(exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, 3, null_v(), div0, int_v(3)), "3"));
    const plan_ref miss = exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, 2, falsy, int_v(1));
    CN_CHECK(gives(miss, "-"));
    CN_CHECK(gives(
        unbound_on_miss(exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, 2, falsy, int_v(1))), "u"));
    const plan_ref simple = exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SIMPLE, 0, 0, 6, int_v(2), int_v(1),
                                           div0, int_v(2), int_v(20), div0);
    CN_CHECK(gives(simple, "20"));
    CN_CHECK(gives(
        exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SIMPLE, 0, 0, 4, int_v(5), int_v(1), int_v(10), int_v(7)),
        "7"));
    CN_CHECK(gives(
        exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SIMPLE, 0, 0, 4, null_v(), null_v(), int_v(1), int_v(2)),
        "2"));
    CN_CHECK(gives(unbound_on_miss(exec_test_expr(&fixture, PLAN_EXPR_CASE, PLAN_CASE_SIMPLE, 0, 0, 3, int_v(5),
                                                  int_v(1), int_v(10))),
                   "u"));
    // Each form leaves one value: the CASE results sit in a list beside a constant.
    CN_CHECK(
        gives(exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 4, simple, miss, int_v(9), simple), "[20,-,9,20]"));
}

static plan_ref comprehend(plan_ref list, plan_ref filter, plan_ref mapping)
{
    return exec_test_expr(&fixture, PLAN_EXPR_COMPREHENSION, PLAN_COMPREHEND_LIST, 0, 0, 3, list, filter, mapping);
}

static plan_ref reduce(plan_ref init, plan_ref list, plan_ref body)
{
    return exec_test_expr(&fixture, PLAN_EXPR_COMPREHENSION, PLAN_COMPREHEND_REDUCE, 0, 0, 4, init, list, (plan_ref)0,
                          body);
}

static void comprehensions(int *failed)
{
    const int64_t values[] = {1, 2, 3}, pair_values[] = {10, 20}, zero[] = {0};
    const plan_ref list = ints(3, values), tens = ints(2, pair_values);
    const plan_ref gt1 = expr(PLAN_EXPR_COMPARE, PLAN_CMP_GT, 2, local(0), int_v(1));
    const plan_ref times10 = expr(PLAN_EXPR_ARITH, PLAN_ARITH_MUL, 2, local(0), int_v(10));
    CN_CHECK(gives(comprehend(list, gt1, times10), "[20,30]") && gives(comprehend(list, 0, 0), "[1,2,3]") &&
             gives(comprehend(list, gt1, 0), "[2,3]") && gives(comprehend(list, 0, times10), "[10,20,30]") &&
             gives(comprehend(null_v(), gt1, times10), "-"));
    const plan_ref sums = comprehend(tens, 0, expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, local(0), local(1)));
    CN_CHECK(gives(comprehend(ints(2, values), 0, sums), "[[11,21],[12,22]]"));
    const plan_ref eq_x = expr(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 2, local(1), local(0));
    CN_CHECK(
        gives(comprehend(list, expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ANY, 2, ints(2, values + 1), eq_x), 0), "[2,3]"));
    const plan_ref acc = exec_test_expr(&fixture, PLAN_EXPR_LOCAL, 0, 0, 1, 0);
    CN_CHECK(gives(reduce(int_v(0), list, expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, acc, local(0))), "6"));
    // The accumulator is a list rebuilt from itself at each item, so its bytes move while the next one is built.
    const plan_ref shift = comprehend(acc, 0, expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, local(1), local(0)));
    CN_CHECK(gives(reduce(ints(1, zero), list, shift), "[6]"));
    CN_CHECK(gives(reduce(int_v(0), null_v(), acc), "-"));
    // A failing body ends the loop, and the next evaluation starts clean.
    const plan_ref div0 = expr(PLAN_EXPR_ARITH, PLAN_ARITH_DIV, 2, local(0), int_v(0));
    CN_CHECK(fails(comprehend(list, 0, div0), CN_ERR_ARGUMENT, EXEC_DETAIL_DIV_ZERO));
    CN_CHECK(gives(comprehend(list, gt1, times10), "[20,30]"));
}

static void quantifiers(int *failed)
{
    const int64_t values[] = {1, 2, 3};
    const plan_ref list = ints(3, values), none = null_v();
    const plan_ref gt1 = expr(PLAN_EXPR_COMPARE, PLAN_CMP_GT, 2, local(0), exec_test_int(&fixture, 1));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ALL, 2, list, gt1), "f") &&
             gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ANY, 2, list, gt1), "t"));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_NONE, 2, list, gt1), "f") &&
             gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_SINGLE, 2, list, gt1), "f"));
    const plan_ref gt2 = expr(PLAN_EXPR_COMPARE, PLAN_CMP_GT, 2, local(0), exec_test_int(&fixture, 2));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_SINGLE, 2, list, gt2), "t") &&
             gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ALL, 2, ints(0, values), gt2), "t"));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ANY, 2, none, gt2), "-"));
    // A null item leaves the answer unknown unless another decides it.
    const plan_ref with_null = exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 2, exec_test_int(&fixture, 3), none);
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ALL, 2, with_null, gt2), "-") &&
             gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ANY, 2, with_null, gt2), "t"));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_SINGLE, 2, with_null, gt2), "-") &&
             gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_NONE, 2, with_null, gt1), "f"));
    // A decided quantifier stops: the string after the false item is never compared.
    const plan_ref mixed =
        exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 2,
                       exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FALSE}), exec_test_str(&fixture, "x"));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ALL, 2, mixed, local(0)), "f"));
    CN_CHECK(
        fails(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ANY, 2, mixed, local(0)), CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE));
    // Nested: any(x IN [1,2,3] WHERE all(y IN [1,2,3] WHERE y <= x)), the inner one at depth 1.
    const plan_ref y_le_x = expr(PLAN_EXPR_COMPARE, PLAN_CMP_LE, 2, local(1), local(0));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ANY, 2, list,
                        expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ALL, 2, list, y_le_x)),
                   "t"));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_NONE, 2, list,
                        expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ALL, 2, list, y_le_x)),
                   "f"));
    // A body of 300 steps puts the loop's jumps across instruction blocks.
    plan_ref sum = local(0);
    for (uint32_t i = 0; i < 150; i++) sum = expr(PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 2, sum, exec_test_int(&fixture, 1));
    const plan_ref long_body = expr(PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 2, sum, exec_test_int(&fixture, 153));
    CN_CHECK(gives(expr(PLAN_EXPR_QUANTIFIER, PLAN_QUANT_SINGLE, 2, list, long_body), "t"));
}

static cn_status set_prop(const struct store_owner *owner, uint64_t key, const val_ref *value)
{
    struct store_wstate wstate = {0};
    return store_prop_set(nullptr, &wstate, nullptr, owner, key, value);
}

static uint64_t intern(uint8_t kind, const char *text)
{
    struct store_wstate wstate = {0};
    val_ref name = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
    uint64_t id = 0;
    return store_intern_n(nullptr, &wstate, nullptr, FMT_KS_NAMES, kind, 0, 0, &name, 1, &id) == CN_OK ? id : 0;
}

static plan_ref label(uint8_t kind, const char *text)
{
    struct plan_name name = {
        .len = strlen(text), .kind = kind, .bytes = exec_test_object(&fixture, text, (uint32_t)strlen(text))};
    return exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, exec_test_object(&fixture, &name, sizeof name), 0);
}

static void repeated_prop(const val_ref *node, int *failed)
{
    const uint32_t tags[] = {1u << FMT_TAG_INTEGER};
    static plan_ref cells[128];
    for (uint32_t i = 0; i < 128; i++) cells[i] = prop("age", exec_test_const(&fixture, node));
    plan_ref input = exec_test_values(&fixture, 128, 1, cells, tags);
    plan_ref root = exec_test_result(&fixture, input, 1, tags);
    for (uint32_t mode = 0; mode < 2; mode++) {
        static char rows[512];
        uint32_t batches = 0, before = store_dbl.prop_reads;
        fixture.ctx.read_only = (uint8_t)mode;
        CN_CHECK(exec_test_rows(&fixture, root, 40, rows, sizeof rows, &batches) == CN_OK);
        fixture.ctx.read_only = 0;
        CN_CHECK(strlen(rows) == 128 * 3);
        for (uint32_t i = 0; i < 128; i++) CN_CHECK(memcmp(rows + i * 3, "41;", 3) == 0);
        CN_CHECK(mode ? store_dbl.prop_reads - before < 128 : store_dbl.prop_reads - before == 128);
    }
}

static void elements(struct exec_batch *batch, int *failed)
{
    sd_reset();
    const uint64_t person = intern(FMT_NAME_LABEL, "Person"), knows = intern(FMT_NAME_RTYPE, "KNOWS");
    const uint64_t age = intern(FMT_NAME_PROPERTY, "age");
    struct store_wstate wstate = {0};
    uint64_t set = 0, node = 0, other = 0, rel = 0;
    CN_CHECK(store_intern_set(nullptr, &wstate, nullptr, FMT_NAME_LABEL_SET, &person, 1, &set) == CN_OK);
    CN_CHECK(store_node_create(nullptr, &wstate, nullptr, GRAPH, set, &node) == CN_OK &&
             store_node_create(nullptr, &wstate, nullptr, GRAPH, 0, &other) == CN_OK);
    CN_CHECK(store_rel_create(nullptr, &wstate, nullptr, GRAPH, node, knows, other, &rel) == CN_OK);
    const struct store_owner node_owner = {.kind = FMT_TAG_NODE, .graph = GRAPH, .node = node};
    const struct store_owner rel_owner = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = GRAPH, .node = node, .type = knows, .dst = other, .rel_id = rel};
    CN_CHECK(set_prop(&node_owner, age, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 41}) == CN_OK);
    CN_CHECK(set_prop(&rel_owner, age, &(val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"old", 3}}) == CN_OK);
    const struct exec_col_def cols[] = {{EXEC_COL_CELL, 0, 0}, {EXEC_COL_CELL, 0, 1}, {EXEC_COL_CELL, 0, 2}};
    const val_ref row[] = {exec_element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, node}, 2),
                           exec_element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){GRAPH, node, knows, other, rel}, 5),
                           exec_element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, other}, 2)};
    CN_CHECK(exec_batch_init(batch, cols, 3, 0, 0) == CN_OK && exec_row_append(&fixture.ctx, batch, row, 3) == CN_OK);
    repeated_prop(&row[0], failed);
    row_batch = batch;
    const plan_ref start = exec_test_col(&fixture, 0), rel_col = exec_test_col(&fixture, 1),
                   end = exec_test_col(&fixture, 2);
    CN_CHECK(gives(prop("age", start), "41") && gives(prop("age", rel_col), "old") && gives(prop("age", end), "-"));
    CN_CHECK(gives(expr(PLAN_EXPR_INDEX, 0, 2, start, exec_test_str(&fixture, "age")), "41") &&
             gives(expr(PLAN_EXPR_INDEX, 0, 2, start, exec_test_str(&fixture, "nope")), "-"));
    // A name the database lacks is looked up once, then again only after the statement interns a name.
    struct exec_expr compiled;
    val_ref value;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, prop("born", start)) == CN_OK);
    uint32_t finds = store_dbl.name_finds;
    for (uint32_t i = 0; i < 3; i++)
        CN_CHECK(exec_expr_eval(&compiled, batch, 0, &value) == CN_OK && value.tag == FMT_TAG_NULL);
    CN_CHECK(store_dbl.name_finds == finds + 1);
    const uint64_t born = intern(FMT_NAME_PROPERTY, "born");
    CN_CHECK(set_prop(&node_owner, born, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1984}) == CN_OK);
    fixture.ctx.names_added++;
    for (uint32_t i = 0; i < 2; i++)
        CN_CHECK(exec_expr_eval(&compiled, batch, 0, &value) == CN_OK && value.tag == FMT_TAG_INTEGER &&
                 value.u.i == 1984);
    CN_CHECK(store_dbl.name_finds == finds + 2);
    exec_expr_close(&compiled);
    // Label tests: names, the wildcard, AND and NOT; a relationship answers with its type.
    const plan_ref is_person = expr(PLAN_EXPR_HAS_LABELS, 0, 2, start, label(FMT_NAME_LABEL, "Person"));
    const plan_ref m_any = expr(PLAN_EXPR_HAS_LABELS, 0, 2, end, expr(PLAN_EXPR_WILDCARD, 0, 0, 0, 0));
    const plan_ref not_both =
        expr(PLAN_EXPR_HAS_LABELS, 0, 2, start,
             expr(PLAN_EXPR_NOT, 0, 1,
                  expr(PLAN_EXPR_AND, 0, 2, label(FMT_NAME_LABEL, "Person"), label(FMT_NAME_LABEL, "Ghost")), 0));
    CN_CHECK(gives(is_person, "t") && gives(m_any, "f") && gives(not_both, "t"));
    CN_CHECK(gives(expr(PLAN_EXPR_HAS_LABELS, 0, 2, rel_col, label(FMT_NAME_RTYPE, "KNOWS")), "t") &&
             gives(expr(PLAN_EXPR_HAS_LABELS, 0, 2, rel_col, label(FMT_NAME_RTYPE, "LIKES")), "f"));
    CN_CHECK(gives(expr(PLAN_EXPR_HAS_LABELS, 0, 2, null_v(), label(FMT_NAME_LABEL, "Person")), "-"));
    CN_CHECK(fails(expr(PLAN_EXPR_HAS_LABELS, 0, 2, exec_test_int(&fixture, 1), label(FMT_NAME_LABEL, "Person")),
                   CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE));
    // A deleted element's property or label read is an error, not null.
    CN_CHECK(store_node_delete(nullptr, &wstate, nullptr, GRAPH, other, true) == CN_OK);
    CN_CHECK(fails(prop("age", end), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));
    CN_CHECK(fails(expr(PLAN_EXPR_HAS_LABELS, 0, 2, end, label(FMT_NAME_LABEL, "Person")), CN_ERR_ENTITY_NOT_FOUND,
                   EXEC_DETAIL_DELETED_ENTITY));
    uint8_t *bytes = nullptr;
    CN_CHECK(exec_func_bytes(&fixture.ctx, 1, &bytes) == CN_ERR_INTERNAL);
    row_batch = nullptr;
}

static void values_body(void *, uint32_t, int *failed)
{
    mem_slab slab = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    lists_and_maps(failed);
    quantifiers(failed);
    branches(failed);
    plus(failed);
    comprehensions(failed);
    elements(slab.ptr, failed);
    exec_batch_clear(slab.ptr);
    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_expr_values)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, values_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
