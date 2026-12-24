#include "fn_test.h"

#define GREMLIN 4

static bool gr_gives(const char *name, const val_ref *args, uint32_t n, const char *want)
{
    val_ref out;
    cn_status status = fn_call_in(GREMLIN, name, args, n, &out);
    if (status == CN_OK) return fn_is(&out, want);
    printf("  %s: status %u %s\n", name, status, fixture.base.error.message);
    return false;
}

static bool gr_fails(const char *name, const val_ref *args, uint32_t n, cn_status code)
{
    val_ref out;
    cn_status status = fn_call_in(GREMLIN, name, args, n, &out);
    if (status == code) return true;
    printf("  %s: status %u, want %u\n", name, status, code);
    return false;
}

struct gr_items {
    val_ref *items;
    uint32_t n;
};

static cn_status gr_list_body(const void *arg, val_ref *out)
{
    const struct gr_items *list = arg;
    struct fn_out result;
    cn_status status = CN_OK;
    fn_out_init(&result, &fixture.ctx, FMT_TAG_LIST);
    for (uint32_t i = 0; status == CN_OK && i < list->n; i++) status = fn_out_item(&result, &list->items[i]);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static val_ref gr_list(val_ref *items, uint32_t n)
{
    struct gr_items list = {items, n};
    val_ref out = {.tag = FMT_TAG_NULL};
    (void)fn_in_eval(gr_list_body, &list, &out);
    return out;
}

static void convert_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL}, yes = {.tag = FMT_TAG_TRUE}, nay = {.tag = FMT_TAG_FALSE};
    val_ref nan_value = fn_f(NAN), list_value;
    CN_CHECK(gr_gives("asString", (val_ref[]){fn_i(7)}, 1, "'7'"));
    CN_CHECK(gr_gives("asString", (val_ref[]){fn_s("ok")}, 1, "'ok'"));
    CN_CHECK(gr_gives("asString", (val_ref[]){yes}, 1, "'true'"));
    CN_CHECK(gr_fails("asString", (val_ref[]){null}, 1, CN_ERR_ARGUMENT));
    list_value = gr_list((val_ref[]){fn_i(1), fn_i(2)}, 2);
    CN_CHECK(gr_gives("asString", &list_value, 1, "'[1, 2]'"));
    CN_CHECK(gr_gives("asBool", (val_ref[]){fn_i(-1)}, 1, "true"));
    CN_CHECK(gr_gives("asBool", (val_ref[]){fn_i(0)}, 1, "false"));
    CN_CHECK(gr_gives("asBool", (val_ref[]){fn_f(0.0)}, 1, "false"));
    CN_CHECK(gr_gives("asBool", &nan_value, 1, "false"));
    CN_CHECK(gr_gives("asBool", (val_ref[]){fn_s("tRUe")}, 1, "true"));
    CN_CHECK(gr_fails("asBool", (val_ref[]){fn_s("hello")}, 1, CN_ERR_ARGUMENT));
    CN_CHECK(gr_gives("asBool", (val_ref[]){nay}, 1, "false"));
    CN_CHECK(gr_fails("asBool", (val_ref[]){null}, 1, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("asBool", &list_value, 1, CN_ERR_ARGUMENT));
    CN_CHECK(gr_gives("asNumber", (val_ref[]){fn_s("42")}, 1, "42"));
    CN_CHECK(gr_gives("asNumber", (val_ref[]){fn_s("-4.5")}, 1, "-4.5"));
    CN_CHECK(gr_gives("asNumber", (val_ref[]){fn_f(2.5)}, 1, "2.5"));
    CN_CHECK(gr_gives("asNumber", (val_ref[]){null}, 1, "null"));
    CN_CHECK(gr_fails("asNumber", (val_ref[]){fn_s("test")}, 1, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("asNumber", (val_ref[]){yes}, 1, CN_ERR_TYPE));
    val_ref big_text;
    CN_CHECK(fn_long_string("9", 3000, &big_text) == CN_OK);
    CN_CHECK(gr_fails("asNumber", &big_text, 1, CN_ERR_ARGUMENT));
    fn_drop(&big_text);
    CN_CHECK(exec_test_close(&fixture));
}

static void text_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    CN_CHECK(gr_gives("concat", (val_ref[]){fn_s("a"), fn_s("bc")}, 2, "'abc'"));
    CN_CHECK(gr_gives("concat", (val_ref[]){fn_i(1), fn_s("a")}, 2, "'1a'"));
    CN_CHECK(gr_gives("concat", (val_ref[]){fn_s("x")}, 1, "'x'"));
    CN_CHECK(gr_gives("concat", (val_ref[]){fn_s("x"), null}, 2, "'x'"));
    val_ref items[] = {fn_s("a"), null, fn_s("b")}, mixed[] = {fn_i(3), fn_s("three")};
    val_ref list = gr_list(items, 3), mixed_list = gr_list(mixed, 2), none = gr_list(nullptr, 0);
    CN_CHECK(gr_gives("conjoin", (val_ref[]){list, fn_s("xyz")}, 2, "'axyzb'"));
    CN_CHECK(gr_gives("conjoin", (val_ref[]){mixed_list, fn_s(";")}, 2, "'3;three'"));
    CN_CHECK(gr_gives("conjoin", (val_ref[]){none, fn_s(";")}, 2, "''"));
    CN_CHECK(gr_fails("conjoin", (val_ref[]){null, fn_s(";")}, 2, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("conjoin", (val_ref[]){fn_s("ab"), fn_s(";")}, 2, CN_ERR_TYPE));
    val_ref big_text, big_items[2];
    CN_CHECK(fn_long_string("ab", 3000, &big_text) == CN_OK);
    big_items[0] = big_text;
    big_items[1] = fn_s("z");
    val_ref big_list = gr_list(big_items, 2), joined;
    val_ref join_args[2] = {big_list, fn_s("-")};
    CN_CHECK(fn_call_in(GREMLIN, "conjoin", join_args, 2, &joined) == CN_OK && fn_is(&joined, "<3002 bytes>"));
    fn_drop(&joined);
    fn_drop(&big_list);
    CN_CHECK(gr_gives("substring", (val_ref[]){fn_s("test"), fn_i(1), fn_i(8)}, 3, "'est'"));
    CN_CHECK(gr_gives("substring", (val_ref[]){fn_s("marko"), fn_i(-3)}, 2, "'rko'"));
    CN_CHECK(gr_gives("substring", (val_ref[]){fn_s("lop"), fn_i(-4), fn_i(2)}, 3, "'lo'"));
    CN_CHECK(gr_gives("substring", (val_ref[]){fn_s("ripple"), fn_i(1), fn_i(-1)}, 3, "'ippl'"));
    CN_CHECK(gr_gives("substring", (val_ref[]){fn_s("abc"), fn_i(1), fn_i(0)}, 3, "''"));
    CN_CHECK(gr_gives("substring", (val_ref[]){fn_s("abc"), fn_i(5)}, 2, "''"));
    CN_CHECK(gr_gives("substring", (val_ref[]){null, fn_i(1)}, 2, "null"));
    CN_CHECK(gr_fails("substring", (val_ref[]){fn_i(5), fn_i(1)}, 2, CN_ERR_TYPE));
    val_ref big_sub[3] = {big_text, fn_i(1500), fn_i(1503)};
    CN_CHECK(gr_gives("substring", big_sub, 3, "'aba'"));
    fn_drop(&big_text);
    CN_CHECK(gr_gives("containing", (val_ref[]){fn_s("marko"), fn_s("ark")}, 2, "true"));
    CN_CHECK(gr_gives("containing", (val_ref[]){fn_s("marko"), fn_s("")}, 2, "true"));
    CN_CHECK(gr_gives("containing", (val_ref[]){fn_s("marko"), fn_s("zz")}, 2, "false"));
    CN_CHECK(gr_gives("notContaining", (val_ref[]){fn_s("marko"), fn_s("zz")}, 2, "true"));
    CN_CHECK(gr_gives("startingWith", (val_ref[]){fn_s("marko"), fn_s("ma")}, 2, "true"));
    CN_CHECK(gr_gives("notStartingWith", (val_ref[]){fn_s("marko"), fn_s("ma")}, 2, "false"));
    CN_CHECK(gr_gives("endingWith", (val_ref[]){fn_s("marko"), fn_s("ko")}, 2, "true"));
    CN_CHECK(gr_gives("notEndingWith", (val_ref[]){fn_s("marko"), fn_s("ko")}, 2, "false"));
    CN_CHECK(gr_gives("endingWith", (val_ref[]){fn_s("ko"), fn_s("marko")}, 2, "false"));
    CN_CHECK(gr_gives("containing", (val_ref[]){fn_i(5), fn_s("5")}, 2, "false"));
    CN_CHECK(gr_gives("notContaining", (val_ref[]){null, fn_s("a")}, 2, "false"));
    CN_CHECK(exec_test_close(&fixture));
}

static cn_status gr_counting_body(const void *arg, val_ref *out)
{
    uint32_t n = *(const uint32_t *)arg;
    struct fn_out result;
    cn_status status = CN_OK;
    fn_out_init(&result, &fixture.ctx, FMT_TAG_LIST);
    for (uint32_t i = 0; status == CN_OK && i < n; i++) {
        val_ref item = fn_i(i);
        status = fn_out_item(&result, &item);
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static val_ref gr_counting(uint32_t n)
{
    val_ref out = {.tag = FMT_TAG_NULL};
    (void)fn_in_eval(gr_counting_body, &n, &out);
    return out;
}

static cn_status gr_map_body(const void *, val_ref *out)
{
    struct fn_out result;
    val_ref one = fn_i(1);
    cn_status status = CN_OK;
    fn_out_init(&result, &fixture.ctx, FMT_TAG_MAP);
    status = fn_out_key(&result, (const uint8_t *)"k", 1);
    if (status == CN_OK) status = fn_out_item(&result, &one);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static val_ref gr_map(void)
{
    val_ref out = {.tag = FMT_TAG_NULL};
    (void)fn_in_eval(gr_map_body, nullptr, &out);
    return out;
}

static uint64_t gr_length(const val_ref *list)
{
    struct fn_iter iter = {0};
    if (fn_iter_open(&iter, &fixture.ctx, list) != CN_OK) return UINT64_MAX;
    uint64_t n = iter.count;
    fn_iter_close(&iter);
    return n;
}

CN_TEST(u_fn_gremlin_convert)
{
    CN_CHECK(fn_run(convert_body));
}

CN_TEST(u_fn_gremlin_text)
{
    CN_CHECK(fn_run(text_body));
}

static void collection_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref a_b[2] = {fn_s("a"), fn_s("b")}, ints[2] = {fn_i(1), fn_i(2)};
    val_ref list_ab = gr_list(a_b, 2), list_ints = gr_list(ints, 2), none = gr_list(nullptr, 0),
            list_one = gr_list(ints, 1);
    CN_CHECK(gr_gives("index", &list_ab, 1, "[['a', 0], ['b', 1]]"));
    CN_CHECK(gr_gives("index", &none, 1, "[]"));
    CN_CHECK(gr_gives("index", &null, 1, "null"));
    CN_CHECK(gr_gives("index", (val_ref[]){fn_i(1)}, 1, "[[1, 0]]"));
    CN_CHECK(gr_gives("combine", (val_ref[]){list_ints, list_one, fn_i(0)}, 3, "[1, 2, 1]"));
    CN_CHECK(gr_gives("combine", (val_ref[]){none, list_ints, fn_i(0)}, 3, "[1, 2]"));
    CN_CHECK(gr_fails("combine", (val_ref[]){list_ab, null, fn_i(0)}, 3, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("combine", (val_ref[]){fn_i(1), list_ints, fn_i(0)}, 3, CN_ERR_TYPE));
    CN_CHECK(gr_gives("unfold", &list_ints, 1, "[1, 2]"));
    CN_CHECK(gr_gives("unfold", (val_ref[]){fn_i(5)}, 1, "[5]"));
    CN_CHECK(gr_gives("unfold", (val_ref[]){null}, 1, "[null]"));
    val_ref map = gr_map();
    CN_CHECK(gr_gives("unfold", &map, 1, "[{k: 1}]"));
    CN_CHECK(gr_gives("select:keys", &map, 1, "['k']"));
    CN_CHECK(gr_gives("select:values", &map, 1, "[1]"));
    CN_CHECK(gr_gives("select:keys", &null, 1, "null"));
    CN_CHECK(gr_fails("select:values", &list_ints, 1, CN_ERR_TYPE));
    val_ref big = gr_counting(3000), big_second = gr_counting(2);
    CN_CHECK(gr_length(&big) == 3000);
    val_ref indexed;
    CN_CHECK(fn_call_in(GREMLIN, "index", &big, 1, &indexed) == CN_OK && gr_length(&indexed) == 3000);
    fn_drop(&indexed);
    val_ref merged;
    val_ref merge_args[3] = {big, big_second, fn_i(0)};
    CN_CHECK(fn_call_in(GREMLIN, "merge", merge_args, 3, &merged) == CN_OK && gr_length(&merged) == 3000);
    fn_drop(&merged);
    val_ref pairs;
    val_ref product_args[3] = {big, big_second, fn_i(0)};
    CN_CHECK(fn_call_in(GREMLIN, "product", product_args, 3, &pairs) == CN_OK && gr_length(&pairs) == 6000);
    fn_drop(&pairs);
    fn_drop(&big);
    fn_drop(&big_second);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_collection)
{
    CN_CHECK(fn_run(collection_body));
}

static void set_ops_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref a_b[2] = {fn_s("a"), fn_s("b")}, ab_null[3] = {fn_s("a"), null, fn_s("b")};
    val_ref a_c[2] = {fn_s("a"), fn_s("c")}, a_null_c[3] = {fn_s("a"), null, fn_s("c")};
    val_ref ints[2] = {fn_i(1), fn_i(2)}, one_one_two[3] = {fn_i(1), fn_i(1), fn_i(2)};
    val_ref list_ab = gr_list(a_b, 2), list_ab_null = gr_list(ab_null, 3), list_ac = gr_list(a_c, 2);
    val_ref list_a_null_c = gr_list(a_null_c, 3), list_ints = gr_list(ints, 2), list_112 = gr_list(one_one_two, 3);
    val_ref three = fn_i(3), three_f = fn_f(3.0), list_three = gr_list(&three, 1), list_three_f = gr_list(&three_f, 1);
    val_ref none = gr_list(nullptr, 0);
    CN_CHECK(gr_gives("difference", (val_ref[]){list_ab_null, list_ac, fn_i(0)}, 3, "[null, 'b']"));
    CN_CHECK(gr_gives("difference", (val_ref[]){list_ab_null, list_a_null_c, fn_i(0)}, 3, "['b']"));
    val_ref list_two = gr_list(&ints[1], 1);
    CN_CHECK(gr_gives("difference", (val_ref[]){list_112, list_two, fn_i(0)}, 3, "[1]"));
    CN_CHECK(gr_gives("difference", (val_ref[]){list_112, list_ints, fn_i(0)}, 3, "[]"));
    CN_CHECK(gr_gives("difference", (val_ref[]){none, list_ac, fn_i(0)}, 3, "[]"));
    CN_CHECK(gr_gives("intersect", (val_ref[]){list_ab_null, list_a_null_c, fn_i(0)}, 3, "[null, 'a']"));
    CN_CHECK(gr_gives("intersect", (val_ref[]){list_ab, list_ac, fn_i(0)}, 3, "['a']"));
    CN_CHECK(gr_gives("disjunct", (val_ref[]){list_ab_null, list_ac, fn_i(0)}, 3, "[null, 'b', 'c']"));
    CN_CHECK(gr_gives("disjunct", (val_ref[]){list_three, list_three_f, fn_i(0)}, 3, "[]"));
    CN_CHECK(gr_gives("merge", (val_ref[]){list_ab_null, list_ac, fn_i(0)}, 3, "[null, 'a', 'b', 'c']"));
    CN_CHECK(gr_gives("merge", (val_ref[]){list_ac, list_ab_null, fn_i(0)}, 3, "[null, 'a', 'b', 'c']"));
    CN_CHECK(gr_gives("merge", (val_ref[]){list_three, list_three_f, fn_i(0)}, 3, "[3]"));
    CN_CHECK(gr_gives("merge", (val_ref[]){none, none, fn_i(0)}, 3, "[]"));
    CN_CHECK(gr_fails("intersect", (val_ref[]){list_ab, fn_s("a"), fn_i(0)}, 3, CN_ERR_TYPE));
    CN_CHECK(
        gr_gives("product", (val_ref[]){list_ab, list_ints, fn_i(0)}, 3, "[['a', 1], ['a', 2], ['b', 1], ['b', 2]]"));
    CN_CHECK(gr_gives("product", (val_ref[]){list_ab, none, fn_i(0)}, 3, "[]"));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_set_ops)
{
    CN_CHECK(fn_run(set_ops_body));
}

static void local_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref ones[3] = {fn_i(1), null, fn_i(2)}, bad[1] = {fn_s("a")};
    val_ref one_two_null[3] = {fn_i(1), fn_i(2), null}, halves[2] = {fn_i(1), fn_f(2.5)};
    val_ref list_ones = gr_list(ones, 3), list_one_two_null = gr_list(one_two_null, 3);
    val_ref list_halves = gr_list(halves, 2), list_bad = gr_list(bad, 1), none = gr_list(nullptr, 0);
    val_ref three_one_two[3] = {fn_i(3), fn_i(1), fn_i(2)}, letters[2] = {fn_s("b"), fn_s("a")};
    val_ref list_312 = gr_list(three_one_two, 3), list_letters = gr_list(letters, 2);
    val_ref dup[5] = {fn_i(1), fn_i(1), fn_i(2), null, null}, list_dup = gr_list(dup, 5);
    val_ref seq[3] = {fn_i(1), fn_i(2), fn_i(3)}, list_seq = gr_list(seq, 3);
    val_ref seq4[4] = {fn_i(1), fn_i(2), fn_i(3), fn_i(4)}, list_seq4 = gr_list(seq4, 4);
    CN_CHECK(gr_gives("count:local", &list_ones, 1, "3"));
    CN_CHECK(gr_gives("count:local", &none, 1, "0"));
    CN_CHECK(gr_gives("count:local", &null, 1, "null"));
    CN_CHECK(gr_gives("count:local", (val_ref[]){fn_i(5)}, 1, "1"));
    CN_CHECK(gr_gives("sum:local", &list_ones, 1, "3"));
    CN_CHECK(gr_gives("sum:local", &list_halves, 1, "3.5"));
    CN_CHECK(gr_gives("sum:local", &none, 1, "null"));
    CN_CHECK(gr_fails("sum:local", &list_bad, 1, CN_ERR_TYPE));
    CN_CHECK(gr_gives("mean:local", &list_ones, 1, "1.5"));
    CN_CHECK(gr_gives("mean:local", &none, 1, "null"));
    CN_CHECK(gr_gives("min:local", &list_312, 1, "1"));
    CN_CHECK(gr_gives("max:local", &list_312, 1, "3"));
    CN_CHECK(gr_gives("min:local", &list_letters, 1, "'a'"));
    CN_CHECK(gr_gives("min:local", &list_one_two_null, 1, "1"));
    CN_CHECK(gr_gives("max:local", &none, 1, "null"));
    CN_CHECK(gr_gives("dedup:local", &list_dup, 1, "[null, 1, 2]"));
    CN_CHECK(gr_gives("limit:local", (val_ref[]){list_seq, fn_i(2)}, 2, "[1, 2]"));
    CN_CHECK(gr_gives("limit:local", (val_ref[]){list_seq, fn_i(0)}, 2, "[]"));
    CN_CHECK(gr_fails("limit:local", (val_ref[]){list_seq, fn_i(-1)}, 2, CN_ERR_ARGUMENT));
    CN_CHECK(gr_gives("skip:local", (val_ref[]){list_seq, fn_i(1)}, 2, "[2, 3]"));
    CN_CHECK(gr_gives("skip:local", (val_ref[]){list_seq, fn_i(5)}, 2, "[]"));
    CN_CHECK(gr_gives("range:local", (val_ref[]){list_seq4, fn_i(1), fn_i(3)}, 3, "[2, 3]"));
    CN_CHECK(gr_gives("range:local", (val_ref[]){list_seq4, fn_i(3), fn_i(1)}, 3, "[]"));
    CN_CHECK(gr_fails("range:local", (val_ref[]){list_seq4, fn_i(-1), fn_i(2)}, 3, CN_ERR_ARGUMENT));
    CN_CHECK(gr_gives("tail:local", (val_ref[]){list_seq, fn_i(2)}, 2, "[2, 3]"));
    CN_CHECK(gr_gives("tail:local", (val_ref[]){list_seq, fn_i(5)}, 2, "[1, 2, 3]"));
    CN_CHECK(gr_gives("sample:local", (val_ref[]){list_seq, fn_i(3)}, 2, "[1, 2, 3]"));
    CN_CHECK(gr_gives("sample:local", (val_ref[]){list_seq, fn_i(0)}, 2, "[]"));
    CN_CHECK(gr_gives("sample:local", (val_ref[]){list_seq, fn_i(9)}, 2, "[1, 2, 3]"));
    CN_CHECK(gr_gives("skip:local", (val_ref[]){null, fn_i(1)}, 2, "null"));
    CN_CHECK(exec_test_close(&fixture));
}

static void local_ops_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL}, yes_v = {.tag = FMT_TAG_TRUE}, nay_v = {.tag = FMT_TAG_FALSE};
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("sum"), fn_i(3), fn_i(4)}, 3, "7"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("minus"), fn_i(10), fn_i(4)}, 3, "6"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("mult"), fn_i(3), fn_f(2.5)}, 3, "7.5"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("div"), fn_i(7), fn_i(2)}, 3, "3"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("max"), fn_i(3), fn_i(9)}, 3, "9"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("min"), fn_i(3), fn_i(9)}, 3, "3"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("assign"), null, fn_i(5)}, 3, "5"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("sum"), null, fn_i(5)}, 3, "5"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("and"), yes_v, nay_v}, 3, "false"));
    CN_CHECK(gr_gives("operator", (val_ref[]){fn_s("or"), nay_v, yes_v}, 3, "true"));
    CN_CHECK(gr_fails("operator", (val_ref[]){fn_s("div"), fn_i(7), fn_i(0)}, 3, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("operator", (val_ref[]){fn_s("sum"), fn_i(INT64_MAX), fn_i(1)}, 3, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("operator", (val_ref[]){fn_s("nope"), fn_i(1), fn_i(2)}, 3, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("operator", (val_ref[]){fn_s("sum"), fn_s("a"), fn_i(1)}, 3, CN_ERR_TYPE));
    CN_CHECK(gr_gives("coin", (val_ref[]){fn_i(1), fn_f(0.0)}, 2, "false"));
    CN_CHECK(gr_gives("coin", (val_ref[]){fn_i(1), fn_f(1.0)}, 2, "true"));
    CN_CHECK(gr_fails("coin", (val_ref[]){fn_i(1), fn_f(2.0)}, 2, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("coin", (val_ref[]){fn_i(1), fn_s("x")}, 2, CN_ERR_TYPE));
    CN_CHECK(exec_test_close(&fixture));
}

static void local_path_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref none = gr_list(nullptr, 0);
    val_ref abc[3] = {fn_s("a"), fn_s("b"), fn_s("c")}, aba[3] = {fn_s("a"), fn_s("b"), fn_s("a")};
    val_ref list_abc = gr_list(abc, 3), list_aba = gr_list(aba, 3);
    CN_CHECK(gr_gives("simplePath", &list_abc, 1, "true"));
    CN_CHECK(gr_gives("simplePath", &list_aba, 1, "false"));
    CN_CHECK(gr_gives("simplePath", &none, 1, "true"));
    CN_CHECK(gr_gives("cyclicPath", &list_aba, 1, "true"));
    CN_CHECK(gr_gives("cyclicPath", &list_abc, 1, "false"));
    CN_CHECK(gr_gives("simplePath", &null, 1, "null"));
    CN_CHECK(gr_fails("cyclicPath", (val_ref[]){fn_i(1)}, 1, CN_ERR_TYPE));
    CN_CHECK(exec_test_close(&fixture));
}

static void local_large_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref big = gr_counting(3000), path = gr_counting(600), repeat = gr_counting(601);
    val_ref result;
    CN_CHECK(fn_call_in(GREMLIN, "sum:local", &big, 1, &result) == CN_OK && fn_is(&result, "4498500"));
    CN_CHECK(fn_call_in(GREMLIN, "count:local", &big, 1, &result) == CN_OK && fn_is(&result, "3000"));
    CN_CHECK(fn_call_in(GREMLIN, "dedup:local", &big, 1, &result) == CN_OK && gr_length(&result) == 3000);
    fn_drop(&result);
    CN_CHECK(fn_call_in(GREMLIN, "tail:local", (val_ref[]){big, fn_i(5)}, 2, &result) == CN_OK &&
             gr_length(&result) == 5);
    fn_drop(&result);
    CN_CHECK(fn_call_in(GREMLIN, "skip:local", (val_ref[]){big, fn_i(2990)}, 2, &result) == CN_OK &&
             gr_length(&result) == 10);
    fn_drop(&result);
    CN_CHECK(fn_call_in(GREMLIN, "sample:local", (val_ref[]){big, fn_i(3000)}, 2, &result) == CN_OK &&
             gr_length(&result) == 3000);
    fn_drop(&result);
    CN_CHECK(fn_call_in(GREMLIN, "simplePath", &path, 1, &result) == CN_OK && fn_is(&result, "true"));
    CN_CHECK(fn_call_in(GREMLIN, "cyclicPath", &repeat, 1, &result) == CN_OK && fn_is(&result, "false"));
    fn_drop(&big);
    fn_drop(&path);
    fn_drop(&repeat);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_local)
{
    CN_CHECK(fn_run(local_body));
}

CN_TEST(u_fn_gremlin_operator)
{
    CN_CHECK(fn_run(local_ops_body));
}

CN_TEST(u_fn_gremlin_path)
{
    CN_CHECK(fn_run(local_path_body));
}

CN_TEST(u_fn_gremlin_large)
{
    CN_CHECK(fn_run(local_large_body));
}

static _Alignas(16) uint8_t gr_state[4096];
static val_ref gr_rows[3000];

static cn_status gr_agg_run(const char *name, uint32_t argc, const val_ref *rows, uint32_t n_rows, val_ref *out)
{
    const struct func_entry *entry = fn_find(GREMLIN, name, argc);
    if (entry == nullptr || (entry->kind != FUNC_AGGREGATE && entry->kind != FUNC_AGGREGATE_COLLECTING))
        return CN_ERR_NOT_FOUND;
    const struct exec_agg_vtab *vtab = entry->impl;
    if (n_rows == 0) return vtab->empty(&fixture.ctx, out);
    vtab->init(&fixture.ctx, gr_state);
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n_rows && status == CN_OK; i++)
        status = vtab->step(&fixture.ctx, gr_state, &rows[(size_t)i * argc], argc);
    if (status == CN_OK) status = vtab->finalize(&fixture.ctx, gr_state, out);
    return status;
}

static bool gr_agg_gives(const char *name, uint32_t argc, const val_ref *rows, uint32_t n_rows, const char *want)
{
    val_ref out;
    cn_status status = gr_agg_run(name, argc, rows, n_rows, &out);
    bool good = status == CN_OK && fn_is(&out, want);
    if (status != CN_OK) printf("  %s: status %u %s\n", name, status, fixture.base.error.message);
    if (n_rows > 0) {
        const struct exec_agg_vtab *vtab = fn_find(GREMLIN, name, argc)->impl;
        if (vtab->close != nullptr) vtab->close(&fixture.ctx, gr_state);
    }
    fn_drop(&out);
    return good;
}

static void aggregate_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref rows[3] = {fn_i(1), null, fn_i(2)};
    CN_CHECK(gr_agg_gives("count", 1, rows, 3, "3"));
    CN_CHECK(gr_agg_gives("count", 1, rows, 0, "0"));
    CN_CHECK(gr_agg_gives("sum", 1, rows, 3, "3"));
    CN_CHECK(gr_agg_gives("sum", 1, rows, 0, "0"));
    CN_CHECK(gr_agg_gives("mean", 1, rows, 3, "1.5"));
    CN_CHECK(gr_agg_gives("mean", 1, rows, 0, "null"));
    CN_CHECK(gr_agg_gives("min", 1, rows, 3, "1"));
    CN_CHECK(gr_agg_gives("max", 1, rows, 3, "2"));
    CN_CHECK(gr_agg_gives("fold", 1, rows, 3, "[1, null, 2]"));
    CN_CHECK(gr_agg_gives("fold", 1, rows, 0, "[]"));
    for (uint32_t i = 0; i < 3000; i++) gr_rows[i] = fn_i(i);
    CN_CHECK(gr_agg_gives("count", 1, gr_rows, 3000, "3000"));
    CN_CHECK(gr_agg_gives("sum", 1, gr_rows, 3000, "4498500"));
    val_ref folded;
    cn_status status = gr_agg_run("fold", 1, gr_rows, 3000, &folded);
    const struct exec_agg_vtab *fold = fn_find(GREMLIN, "fold", 1)->impl;
    CN_CHECK(status == CN_OK && gr_length(&folded) == 3000);
    if (fold->close != nullptr) fold->close(&fixture.ctx, gr_state);
    fn_drop(&folded);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_aggregate)
{
    CN_CHECK(fn_run(aggregate_body));
}

static char gr_keys[40][8];
static val_ref gr_pairs[6000];

static void group_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref ann = gr_list((val_ref[]){fn_i(1), fn_i(3)}, 2), bob = gr_list((val_ref[]){fn_i(2)}, 1);
    /* group(key, value): the keys come out in key order, whatever order the rows came in */
    val_ref lists[4] = {fn_s("b"), bob, fn_s("a"), ann};
    CN_CHECK(gr_agg_gives("group", 2, lists, 2, "{a: [1, 3], b: [2]}"));
    val_ref counts[4] = {fn_s("L"), fn_i(1), fn_s("K"), fn_i(2)};
    CN_CHECK(gr_agg_gives("group", 2, counts, 2, "{K: 2, L: 1}"));
    val_ref one[2] = {fn_s("a"), fn_i(1)};
    CN_CHECK(gr_agg_gives("group", 2, one, 1, "{a: 1}"));
    CN_CHECK(gr_agg_gives("group", 2, counts, 0, "{}"));
    /* 40 distinct keys: there are 40 entries in the map */
    for (uint32_t i = 0; i < 40; i++) {
        (void)snprintf(gr_keys[i], sizeof gr_keys[i], "k%03u", i);
        gr_pairs[2 * i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)gr_keys[i], 4}};
        gr_pairs[2 * i + 1] = fn_i(i);
    }
    val_ref many, keys;
    CN_CHECK(gr_agg_run("group", 2, gr_pairs, 40, &many) == CN_OK);
    CN_CHECK(fn_call("keys", &many, 1, &keys) == CN_OK && fn_gives("size", &keys, 1, "40"));
    fn_drop(&keys);
    fn_drop(&many);
    const struct exec_agg_vtab *group = fn_find(GREMLIN, "group", 2)->impl;
    if (group->close != nullptr) group->close(&fixture.ctx, gr_state);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_group)
{
    CN_CHECK(fn_run(group_body));
}

static void tail_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    /* tail(value, n): the last n values in input order */
    val_ref five[10] = {fn_i(1), fn_i(1), fn_i(2), fn_i(1), fn_i(3), fn_i(1), fn_i(4), fn_i(1), fn_i(5), fn_i(1)};
    CN_CHECK(gr_agg_gives("tail", 2, five, 5, "[5]"));
    val_ref three[10] = {fn_i(1), fn_i(3), fn_i(2), fn_i(3), fn_i(3), fn_i(3), fn_i(4), fn_i(3), fn_i(5), fn_i(3)};
    CN_CHECK(gr_agg_gives("tail", 2, three, 5, "[3, 4, 5]"));
    val_ref more[10] = {fn_i(1), fn_i(10), fn_i(2), fn_i(10), fn_i(3), fn_i(10), fn_i(4), fn_i(10), fn_i(5), fn_i(10)};
    CN_CHECK(gr_agg_gives("tail", 2, more, 5, "[1, 2, 3, 4, 5]"));
    val_ref none[2] = {fn_i(1), fn_i(0)};
    CN_CHECK(gr_agg_gives("tail", 2, none, 1, "[]"));
    CN_CHECK(gr_agg_gives("tail", 2, five, 0, "[]"));
    /* 3,000 values with n = 2,000: a temp large list in the state, and a large result */
    for (uint32_t i = 0; i < 3000; i++) {
        gr_pairs[2 * i] = fn_i(i);
        gr_pairs[2 * i + 1] = fn_i(2000);
    }
    val_ref big;
    CN_CHECK(gr_agg_run("tail", 2, gr_pairs, 3000, &big) == CN_OK);
    CN_CHECK(fn_gives("size", &big, 1, "2000") && fn_gives("head", &big, 1, "1000") &&
             fn_gives("last", &big, 1, "2999"));
    fn_drop(&big);
    const struct exec_agg_vtab *tail = fn_find(GREMLIN, "tail", 2)->impl;
    if (tail->close != nullptr) tail->close(&fixture.ctx, gr_state);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_tail)
{
    CN_CHECK(fn_run(tail_body));
}

struct gr_path {
    val_ref edge, node;
};

static cn_status gr_path_body(const void *arg, val_ref *out)
{
    const struct gr_path *path = arg;
    struct fn_out result;
    cn_status status = CN_OK;
    fn_out_init(&result, &fixture.ctx, FMT_TAG_LIST);
    for (uint32_t i = 0; status == CN_OK && i < 2999; i++) {
        val_ref item = fn_i(i);
        status = fn_out_item(&result, &item);
    }
    if (status == CN_OK) status = fn_out_item(&result, &path->node);
    if (status == CN_OK) status = fn_out_item(&result, &path->edge);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static void edge_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    const uint64_t edge_ids[5] = {7, 100, 0, 200, 9}, from_ids[2] = {1, 100}, to_ids[2] = {1, 200};
    val_ref edge = exec_element(FMT_TAG_RELATIONSHIP, edge_ids, 5);
    val_ref from = exec_element(FMT_TAG_NODE, from_ids, 2), to = exec_element(FMT_TAG_NODE, to_ids, 2);
    val_ref both[2] = {from, edge}, back[2] = {to, edge}, only[1] = {edge};
    val_ref from_edge = gr_list(both, 2), to_edge = gr_list(back, 2), edge_only = gr_list(only, 1);
    CN_CHECK(gr_gives("outV", &edge, 1, "n100"));
    CN_CHECK(gr_gives("inV", &edge, 1, "n200"));
    CN_CHECK(gr_gives("bothV", &edge, 1, "[n100, n200]"));
    CN_CHECK(gr_gives("otherV", (val_ref[]){edge, from_edge}, 2, "n200"));
    CN_CHECK(gr_gives("otherV", (val_ref[]){edge, to_edge}, 2, "n100"));
    CN_CHECK(gr_fails("otherV", (val_ref[]){edge, edge_only}, 2, CN_ERR_ARGUMENT));
    CN_CHECK(gr_gives("outV", &null, 1, "null"));
    CN_CHECK(gr_fails("inV", (val_ref[]){fn_i(5)}, 1, CN_ERR_TYPE));
    CN_CHECK(gr_fails("bothV", (val_ref[]){from}, 1, CN_ERR_TYPE));
    struct gr_path path = {edge, from};
    val_ref long_path, result;
    CN_CHECK(fn_in_eval(gr_path_body, &path, &long_path) == CN_OK);
    CN_CHECK(fn_call_in(GREMLIN, "otherV", (val_ref[]){edge, long_path}, 2, &result) == CN_OK);
    CN_CHECK(fn_is(&result, "n200"));
    fn_drop(&long_path);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_edge)
{
    CN_CHECK(fn_run(edge_body));
}

static bool gr_size(const char *name, const val_ref *args, uint32_t n, uint64_t want)
{
    val_ref out;
    cn_status status = fn_call_in(GREMLIN, name, args, n, &out);
    bool good = status == CN_OK && gr_length(&out) == want;
    if (!good) printf("  %s: status %u, want %llu items\n", name, status, (unsigned long long)want);
    fn_drop(&out);
    return good;
}

static void large_text_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref text;
    CN_CHECK(fn_long_string("ab", 3000, &text) == CN_OK);
    CN_CHECK(gr_gives("asString", &text, 1, "<3000 bytes>"));
    CN_CHECK(gr_fails("asBool", &text, 1, CN_ERR_ARGUMENT));
    val_ref joined, join_args[2] = {text, fn_s("x")};
    CN_CHECK(fn_call_in(GREMLIN, "concat", join_args, 2, &joined) == CN_OK && fn_is(&joined, "<3001 bytes>"));
    fn_drop(&joined);
    CN_CHECK(gr_gives("containing", (val_ref[]){text, fn_s("ba")}, 2, "true"));
    CN_CHECK(gr_gives("notContaining", (val_ref[]){text, fn_s("zz")}, 2, "true"));
    CN_CHECK(gr_gives("startingWith", (val_ref[]){text, fn_s("ab")}, 2, "true"));
    CN_CHECK(gr_gives("notStartingWith", (val_ref[]){text, fn_s("ab")}, 2, "false"));
    CN_CHECK(gr_gives("endingWith", (val_ref[]){text, fn_s("ab")}, 2, "true"));
    CN_CHECK(gr_gives("notEndingWith", (val_ref[]){text, fn_s("ab")}, 2, "false"));
    CN_CHECK(gr_gives("substring", (val_ref[]){text, fn_i(2998), fn_i(3000)}, 3, "'ab'"));
    fn_drop(&text);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

static void large_list_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref big = gr_counting(3000), second = gr_counting(2);
    val_ref pair[3] = {big, second, fn_i(0)};
    val_ref unfolded;
    CN_CHECK(fn_call_in(GREMLIN, "unfold", &big, 1, &unfolded) == CN_OK && gr_length(&unfolded) == 3000);
    CN_CHECK(gr_size("combine", pair, 3, 3002));
    CN_CHECK(gr_size("difference", pair, 3, 2998));
    CN_CHECK(gr_size("intersect", pair, 3, 2));
    CN_CHECK(gr_size("disjunct", pair, 3, 2998));
    CN_CHECK(gr_gives("min:local", &big, 1, "0"));
    CN_CHECK(gr_gives("max:local", &big, 1, "2999"));
    CN_CHECK(gr_gives("mean:local", &big, 1, "1499.5"));
    CN_CHECK(gr_size("limit:local", (val_ref[]){big, fn_i(2)}, 2, 2));
    CN_CHECK(gr_size("range:local", (val_ref[]){big, fn_i(10), fn_i(20)}, 3, 10));
    fn_drop(&big);
    fn_drop(&second);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_large_text)
{
    CN_CHECK(fn_run(large_text_body));
}

CN_TEST(u_fn_gremlin_large_list)
{
    CN_CHECK(fn_run(large_list_body));
}

struct gr_entries {
    const char *keys[2];
    val_ref values[2];
};

static cn_status gr_entries_body(const void *arg, val_ref *out)
{
    const struct gr_entries *entries = arg;
    struct fn_out map;
    cn_status status = CN_OK;
    fn_out_init(&map, &fixture.ctx, FMT_TAG_MAP);
    for (uint32_t i = 0; status == CN_OK && i < 2 && entries->keys[i] != nullptr; i++) {
        status = fn_out_key(&map, (const uint8_t *)entries->keys[i], strlen(entries->keys[i]));
        if (status == CN_OK) status = fn_out_item(&map, &entries->values[i]);
    }
    if (status == CN_OK) return fn_out_end(&map, out);
    fn_out_close(&map);
    return status;
}

static val_ref gr_map2(const char *k0, val_ref v0, const char *k1, val_ref v1)
{
    struct gr_entries entries = {{k0, k1}, {v0, v1}};
    val_ref out = {.tag = FMT_TAG_NULL};
    (void)fn_in_eval(gr_entries_body, &entries, &out);
    return out;
}

static void merge_map_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref left = gr_map2("a", fn_i(1), "b", fn_i(2)), right = gr_map2("b", fn_i(3), "c", fn_i(4));
    val_ref pair[3] = {left, right, fn_i(0)};
    /* merge over maps: the value of the second map wins for a key that both have, and the keys come in key order */
    CN_CHECK(gr_gives("merge", pair, 3, "{a: 1, b: 3, c: 4}"));
    val_ref empty[3] = {gr_map2("x", fn_i(0), "y", fn_i(0)), gr_map2("x", fn_i(5), "y", fn_i(6)), fn_i(0)};
    CN_CHECK(gr_gives("merge", empty, 3, "{x: 5, y: 6}"));
    CN_CHECK(gr_fails("merge", (val_ref[]){left, fn_i(1), fn_i(0)}, 3, CN_ERR_TYPE));
    CN_CHECK(exec_test_close(&fixture));
}

static void local_forms_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref nums[3] = {fn_i(1), null, fn_i(2)}, texts[2] = {fn_s("test"), fn_s("hello")};
    val_ref list_nums = gr_list(nums, 3), list_texts = gr_list(texts, 2);
    val_ref one_text[1] = {fn_s("a-b")}, list_dash = gr_list(one_text, 1);
    val_ref spaced[1] = {fn_s("  x ")}, list_spaced = gr_list(spaced, 1);
    val_ref hi[2] = {fn_s("ab"), null}, list_hi = gr_list(hi, 2);
    val_ref zeros[2] = {fn_i(0), fn_s("true")}, list_bools = gr_list(zeros, 2);
    /* each :local form applies the scalar to every item, and a null item stays null */
    CN_CHECK(gr_fails("asString:local", &list_nums, 1, CN_ERR_ARGUMENT));
    CN_CHECK(gr_gives("substring:local", (val_ref[]){list_texts, fn_i(1), fn_i(3)}, 3, "['es', 'el']"));
    CN_CHECK(gr_gives("length:local", &list_texts, 1, "[4, 5]"));
    CN_CHECK(gr_gives("split:local", (val_ref[]){list_dash, fn_s("-")}, 2, "[['a', 'b']]"));
    CN_CHECK(gr_gives("toUpper:local", &list_hi, 1, "['AB', null]"));
    CN_CHECK(gr_gives("replace:local", (val_ref[]){list_texts, fn_s("t"), fn_s("T")}, 3, "['TesT', 'hello']"));
    CN_CHECK(gr_gives("trim:local", &list_spaced, 1, "['x']"));
    CN_CHECK(gr_gives("asBool:local", &list_bools, 1, "[false, true]"));
    CN_CHECK(gr_fails("asNumber:local", &list_texts, 1, CN_ERR_ARGUMENT));
    CN_CHECK(gr_fails("length:local", (val_ref[]){fn_i(5)}, 1, CN_ERR_TYPE));
    CN_CHECK(gr_fails("substring:local", (val_ref[]){list_texts, fn_s("x")}, 2, CN_ERR_TYPE));
    /* 3,000 items: a list of 3,000 texts, then their lengths */
    val_ref counting = gr_counting(3000), texts_big;
    val_ref as_text_args[1] = {counting};
    CN_CHECK(fn_call_in(GREMLIN, "asString:local", as_text_args, 1, &texts_big) == CN_OK &&
             gr_length(&texts_big) == 3000);
    val_ref lengths;
    CN_CHECK(fn_call_in(GREMLIN, "length:local", &texts_big, 1, &lengths) == CN_OK && gr_length(&lengths) == 3000);
    fn_drop(&lengths);
    fn_drop(&texts_big);
    fn_drop(&counting);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_merge_map)
{
    CN_CHECK(fn_run(merge_map_body));
}

CN_TEST(u_fn_gremlin_local_forms)
{
    CN_CHECK(fn_run(local_forms_body));
}

static bool gr_math(const char *text, const val_ref *vars, const char *want)
{
    val_ref args[2] = {fn_s(text), *vars};
    return gr_gives("math", args, 2, want);
}

static bool gr_math_fails(const char *text, const val_ref *vars)
{
    val_ref args[2] = {fn_s(text), *vars};
    return gr_fails("math", args, 2, CN_ERR_ARGUMENT);
}

static bool gr_math_value(const char *text, const val_ref *vars, double *out)
{
    val_ref args[2] = {fn_s(text), *vars}, value;
    if (fn_call_in(GREMLIN, "math", args, 2, &value) != CN_OK || value.tag != FMT_TAG_FLOAT) return false;
    *out = value.u.f;
    return true;
}

/* c1 n1 times, mid, c2 n2 times, then tail: a text of any length built in pieces. */
struct math_text {
    char c1;
    uint64_t n1;
    const char *mid;
    char c2;
    uint64_t n2;
    const char *tail;
};

static cn_status math_text_body(const void *arg, val_ref *out)
{
    const struct math_text *spec = arg;
    struct fn_out result;
    cn_status status = CN_OK;
    fn_out_init(&result, &fixture.ctx, FMT_TAG_STRING);
    for (uint64_t i = 0; status == CN_OK && i < spec->n1; i++)
        status = fn_out_add(&result, (const uint8_t *)&spec->c1, 1);
    if (status == CN_OK) status = fn_out_add(&result, (const uint8_t *)spec->mid, strlen(spec->mid));
    for (uint64_t i = 0; status == CN_OK && i < spec->n2; i++)
        status = fn_out_add(&result, (const uint8_t *)&spec->c2, 1);
    if (status == CN_OK) status = fn_out_add(&result, (const uint8_t *)spec->tail, strlen(spec->tail));
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static val_ref math_text_value(const struct math_text *spec)
{
    val_ref out = {.tag = FMT_TAG_NULL};
    (void)fn_in_eval(math_text_body, spec, &out);
    return out;
}

static void math_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref vars = gr_map2("_", fn_i(30), "a", fn_i(4));
    val_ref pair = gr_map2("a", fn_i(4), "b", fn_i(5));
    val_ref names = gr_map2("log", fn_i(2), "_", fn_i(0));
    val_ref bad = gr_map2("a", fn_s("x"), "_", fn_i(1));
    val_ref pi_var = gr_map2("pi", fn_i(7), "_", fn_i(1));
    double value = 0;
    /* the operators, their precedence and associativity: ^ binds tighter than a sign and is right-associative, and *
     * and % bind alike */
    CN_CHECK(gr_math("1 + 2 * 3", &vars, "7.0"));
    CN_CHECK(gr_math("(1 + 2) * 3", &vars, "9.0"));
    CN_CHECK(gr_math("7 - 2 - 1", &vars, "4.0"));
    CN_CHECK(gr_math("8 / 4 / 2", &vars, "1.0"));
    CN_CHECK(gr_math("7 % 4", &vars, "3.0"));
    CN_CHECK(gr_math("-7 % 4", &vars, "-3.0"));
    CN_CHECK(gr_math("1 + 2 * 3 ^ 2 % 5", &vars, "4.0"));
    CN_CHECK(gr_math("2 ^ 3 ^ 2", &vars, "512.0"));
    CN_CHECK(gr_math("2 ^ -1", &vars, "0.5"));
    CN_CHECK(gr_math("-2 ^ 2", &vars, "-4.0"));
    CN_CHECK(gr_math("2 ^ -2", &vars, "0.25"));
    CN_CHECK(gr_math("2 ^ -2 * 4", &vars, "1.0"));
    CN_CHECK(gr_math("- - 3", &vars, "3.0"));
    CN_CHECK(gr_math("+4 - -2", &vars, "6.0"));
    CN_CHECK(gr_math("-2 * 3", &vars, "-6.0"));
    /* each builtin once, and a space before the parenthesis */
    CN_CHECK(gr_math("abs(-2.5)", &vars, "2.5"));
    CN_CHECK(gr_math("abs (-2)", &vars, "2.0"));
    CN_CHECK(gr_math("acos(1)", &vars, "0.0"));
    CN_CHECK(gr_math("asin(0)", &vars, "0.0"));
    CN_CHECK(gr_math("atan(0)", &vars, "0.0"));
    CN_CHECK(gr_math("cbrt(27)", &vars, "3.0"));
    CN_CHECK(gr_math("ceil(1.2)", &vars, "2.0"));
    CN_CHECK(gr_math("cos(0)", &vars, "1.0"));
    CN_CHECK(gr_math("cosh(0)", &vars, "1.0"));
    CN_CHECK(gr_math("exp(0)", &vars, "1.0"));
    CN_CHECK(gr_math("expm1(0)", &vars, "0.0"));
    CN_CHECK(gr_math("floor(1.8)", &vars, "1.0"));
    CN_CHECK(gr_math("log(1)", &vars, "0.0"));
    CN_CHECK(gr_math("log10(1000)", &vars, "3.0"));
    CN_CHECK(gr_math("log1p(0)", &vars, "0.0"));
    CN_CHECK(gr_math("log2(8)", &vars, "3.0"));
    CN_CHECK(gr_math("sin(0)", &vars, "0.0"));
    CN_CHECK(gr_math("sinh(0)", &vars, "0.0"));
    CN_CHECK(gr_math("sqrt(16)", &vars, "4.0"));
    CN_CHECK(gr_math("tan(0)", &vars, "0.0"));
    CN_CHECK(gr_math("tanh(0)", &vars, "0.0"));
    CN_CHECK(gr_math("signum(-3)", &vars, "-1.0"));
    CN_CHECK(gr_math("signum(2.5)", &vars, "1.0"));
    CN_CHECK(gr_math("signum(0)", &vars, "0.0"));
    CN_CHECK(gr_math("toradian(0)", &vars, "0.0"));
    CN_CHECK(gr_math("todegree(0)", &vars, "0.0"));
    CN_CHECK(gr_math("pow(2, 10)", &vars, "1024.0"));
    CN_CHECK(gr_math("pow(2, 3 ^ 2)", &vars, "512.0"));
    CN_CHECK(gr_math("pow(2, 3) ^ 2", &vars, "64.0"));
    CN_CHECK(gr_math("pow(_, 2) - abs(-1)", &vars, "899.0"));
    /* IEEE results of the functions: only / and % by zero are errors */
    CN_CHECK(gr_math_value("log(0)", &vars, &value) && isinf(value) && value < 0);
    CN_CHECK(gr_math_value("sqrt(-1)", &vars, &value) && isnan(value));
    /* a builtin without parentheses takes the operand after it, at unary level and up */
    CN_CHECK(gr_math("abs -_ * 2", &vars, "60.0"));
    CN_CHECK(gr_math("sqrt 16 * 2", &vars, "8.0"));
    CN_CHECK(gr_math("sqrt 16 ^ 0.5", &vars, "2.0"));
    /* implicit multiplication: a number before a variable, a function or a group */
    CN_CHECK(gr_math("2_", &vars, "60.0"));
    CN_CHECK(gr_math("2_ ^ 2", &vars, "1800.0"));
    CN_CHECK(gr_math("2(3)", &vars, "6.0"));
    CN_CHECK(gr_math("2 (_)", &vars, "60.0"));
    CN_CHECK(gr_math("2 sqrt 16", &vars, "8.0"));
    /* the variables and the constants: the map wins over a constant of the same name */
    CN_CHECK(gr_math("_ * 2", &vars, "60.0"));
    CN_CHECK(gr_math("_ + a", &vars, "34.0"));
    CN_CHECK(gr_math("a * b", &pair, "20.0"));
    CN_CHECK(gr_math("log + _", &names, "2.0"));
    CN_CHECK(gr_math("log(1) + log", &names, "2.0"));
    CN_CHECK(gr_math("floor(pi)", &pi_var, "7.0"));
    CN_CHECK(gr_math("floor(pi)", &vars, "3.0"));
    CN_CHECK(gr_math("floor(e)", &vars, "2.0"));
    CN_CHECK(gr_math("floor(phi)", &vars, "1.0"));
    CN_CHECK(gr_math("floor(\xcf\x80)", &vars, "3.0"));
    CN_CHECK(gr_math("floor(\xcf\x86)", &vars, "1.0"));
    CN_CHECK(gr_math("pi * 0", &vars, "0.0"));
    /* spaces, scientific notation and decimals */
    CN_CHECK(gr_math("  1\t+\n2 ", &vars, "3.0"));
    CN_CHECK(gr_math("1e3", &vars, "1000.0"));
    CN_CHECK(gr_math("1.5E+2 - 2.5e-1", &vars, "149.75"));
    CN_CHECK(gr_math(".5 + 1.", &vars, "1.5"));
    CN_CHECK(gr_math("((((1))))+(((2)))", &vars, "3.0"));
    /* a 3,000-character sum */
    val_ref long_sum;
    CN_CHECK(fn_long_string("+1 ", 3000, &long_sum) == CN_OK);
    val_ref long_args[2] = {long_sum, vars};
    CN_CHECK(gr_gives("math", long_args, 2, "1000.0"));
    fn_drop(&long_sum);
    /* nesting is limited only by memory: 100,000 parentheses and 100,000 unary minuses */
    val_ref nest = math_text_value(&(struct math_text){'(', 100000, "1", ')', 100000, ""});
    val_ref nest_args[2] = {nest, vars};
    CN_CHECK(gr_gives("math", nest_args, 2, "1.0"));
    fn_drop(&nest);
    val_ref minus = math_text_value(&(struct math_text){'-', 99999, "1", ' ', 0, ""});
    val_ref minus_args[2] = {minus, vars};
    CN_CHECK(gr_gives("math", minus_args, 2, "-1.0"));
    fn_drop(&minus);
    /* number literals of any length: 5,000 integer digits overflow to infinity, and 5,000 fraction digits round to 1 */
    val_ref digits = math_text_value(&(struct math_text){'1', 5000, "", ' ', 0, ""});
    val_ref digit_args[2] = {digits, vars}, out;
    CN_CHECK(fn_call_in(GREMLIN, "math", digit_args, 2, &out) == CN_OK && out.tag == FMT_TAG_FLOAT && isinf(out.u.f));
    fn_drop(&digits);
    val_ref fraction = math_text_value(&(struct math_text){'0', 0, "1.", '0', 4999, "5"});
    val_ref fraction_args[2] = {fraction, vars};
    CN_CHECK(gr_gives("math", fraction_args, 2, "1.0"));
    fn_drop(&fraction);
    /* division and modulo by zero are errors, as exp4j reports them */
    CN_CHECK(gr_math_fails("1 / 0", &vars));
    CN_CHECK(gr_math_fails("0 / 0", &vars));
    CN_CHECK(gr_math_fails("1 % 0", &vars));
    CN_CHECK(gr_math_fails("1 / (2 - 2)", &vars));
    /* syntax, arities, unknown names, and a non-numeric variable. */
    CN_CHECK(gr_math_fails("", &vars));
    CN_CHECK(gr_math_fails("()", &vars));
    CN_CHECK(gr_math_fails("1 +", &vars));
    CN_CHECK(gr_math_fails("1 2", &vars));
    CN_CHECK(gr_math_fails("2 3", &vars));
    CN_CHECK(gr_math_fails("(1", &vars));
    CN_CHECK(gr_math_fails("1)", &vars));
    CN_CHECK(gr_math_fails("1 $ 2", &vars));
    CN_CHECK(gr_math_fails("1..2", &vars));
    CN_CHECK(gr_math_fails("2e", &vars));
    CN_CHECK(gr_math_fails("abs(1", &vars));
    CN_CHECK(gr_math_fails("abs(1, 2)", &vars));
    CN_CHECK(gr_math_fails("pow(1)", &vars));
    CN_CHECK(gr_math_fails("1, 2", &vars));
    CN_CHECK(gr_math_fails("pow 2", &vars));
    CN_CHECK(gr_math_fails("foo(1)", &vars));
    CN_CHECK(gr_math_fails("zz + 1", &vars));
    CN_CHECK(gr_math_fails("_ + nope", &vars));
    CN_CHECK(gr_math_fails("a + 1", &bad));
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_gremlin_math)
{
    CN_CHECK(fn_run(math_body));
}
