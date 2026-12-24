/* u_fn_lists: size, head, last, tail, reverse, range and keys over short and large lists. u_fn_strings: substring,
 * left, right, the trims, replace, split, the string predicates and reverse, on multi-byte text and on strings past an
 * inline value. u_fn_case: toUpper and toLower with full case mapping (sharp s to SS, the digraph, Greek final sigma),
 * null and type errors, and a 3,000-byte string. u_fn_convert: toString, toInteger, toFloat and toBoolean, with the
 * type errors that 15-opencypher.md decides. u_fn_math: domain errors as null, rounding modes, sign and the constants.
 * u_fn_graph: id, startNode, endNode, the internal path call over nodes, relationships and runs, and nodes(),
 * relationships() and length() on a path past an inline value. u_fn_registry: every row resolves by name, ids
 * round-trip, and a CALL through the evaluator reaches the library. u_fn_signature_args: a registration signature keeps
 * its argument names and types. u_fn_vector: vector() of every element type, inline and large, and its refusals. */
#include "fn_test.h"

#include "lang.h"

static void lists_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref list, range_args[3] = {fn_i(1), fn_i(5), fn_i(2)}, big;
    CN_CHECK(fn_gives("range", range_args, 2, "[1, 2, 3, 4, 5]"));
    CN_CHECK(fn_gives("range", range_args, 3, "[1, 3, 5]"));
    range_args[2] = fn_i(-1);
    CN_CHECK(fn_gives("range", range_args, 3, "[]"));
    range_args[2] = fn_i(0);
    CN_CHECK(fn_fails("range", range_args, 3, CN_ERR_ARGUMENT));
    range_args[2] = fn_i(1);
    CN_CHECK(fn_call("range", range_args, 2, &list) == CN_OK);
    CN_CHECK(fn_gives("size", &list, 1, "5"));
    CN_CHECK(fn_gives("head", &list, 1, "1"));
    CN_CHECK(fn_gives("last", &list, 1, "5"));
    CN_CHECK(fn_gives("tail", &list, 1, "[2, 3, 4, 5]"));
    CN_CHECK(fn_gives("reverse", &list, 1, "[5, 4, 3, 2, 1]"));
    val_ref empty_args[2] = {fn_i(1), fn_i(0)};
    CN_CHECK(fn_call("range", empty_args, 2, &list) == CN_OK);
    CN_CHECK(fn_gives("head", &list, 1, "null") && fn_gives("tail", &list, 1, "[]"));
    /* 1,000 integers take 9,000 bytes: a temp large value through every list function */
    val_ref big_args[2] = {fn_i(1), fn_i(1000)};
    CN_CHECK(fn_call("range", big_args, 2, &big) == CN_OK && big.tag == FMT_TAG_LOB_REF);
    CN_CHECK(fn_gives("size", &big, 1, "1000") && fn_gives("last", &big, 1, "1000"));
    struct fn_iter iter;
    CN_CHECK(fn_iter_open(&iter, &fixture.ctx, &big) == CN_OK && iter.count == 1000);
    fn_iter_close(&iter);
    val_ref back;
    CN_CHECK(fn_call("reverse", &big, 1, &back) == CN_OK && fn_gives("head", &back, 1, "1000"));
    fn_drop(&back);
    CN_CHECK(fn_call("tail", &big, 1, &back) == CN_OK && fn_gives("size", &back, 1, "999"));
    fn_drop(&back);
    fn_drop(&big);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    /* keys of a map, in key order */
    static const uint8_t map_body[] = {2, 14, 1, 'a', 3, 1, 0, 0, 0, 0, 0, 0, 0, 1, 'b', 0}; /* {a: 1, b: null} */
    val_ref map = {.tag = FMT_TAG_MAP, .u.s = {map_body, sizeof map_body}};
    CN_CHECK(fn_gives("keys", &map, 1, "['a', 'b']"));
    CN_CHECK(fn_fails("size", &map, 1, CN_ERR_TYPE));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_lists)
{
    CN_CHECK(fn_run(lists_body));
}

static void strings_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref args[3] = {fn_s("h\xC3\xA9llo w\xC3\xB6rld"), fn_i(1), fn_i(3)};
    CN_CHECK(fn_gives("size", args, 1, "11"));
    CN_CHECK(fn_gives("substring", args, 3, "'\xC3\xA9ll'"));
    CN_CHECK(fn_gives("substring", args, 2, "'\xC3\xA9llo w\xC3\xB6rld'"));
    CN_CHECK(fn_gives("left", args, 2, "'h'"));
    CN_CHECK(fn_gives("right", (val_ref[]){args[0], fn_i(4)}, 2, "'\xC3\xB6rld'"));
    CN_CHECK(fn_gives("reverse", args, 1, "'dlr\xC3\xB6w oll\xC3\xA9h'"));
    args[1] = fn_i(-1);
    CN_CHECK(fn_fails("substring", args, 2, CN_ERR_ARGUMENT));
    CN_CHECK(fn_fails("left", (val_ref[]){args[0], (val_ref){.tag = FMT_TAG_NULL}}, 2, CN_ERR_ARGUMENT));
    CN_CHECK(fn_gives("left", (val_ref[]){(val_ref){.tag = FMT_TAG_NULL}, fn_i(2)}, 2, "null"));
    val_ref padded = fn_s(" \t\xE3\x80\x80 ab \n");
    CN_CHECK(fn_gives("trim", &padded, 1, "'ab'"));
    CN_CHECK(fn_gives("ltrim", &padded, 1, "'ab \n'") && fn_gives("rtrim", &padded, 1, "' \t\xE3\x80\x80 ab'"));
    CN_CHECK(fn_gives("trim", (val_ref[]){fn_s("   ")}, 1, "''"));
    CN_CHECK(fn_gives("replace", (val_ref[]){fn_s("abcabc"), fn_s("bc"), fn_s("X")}, 3, "'aXaX'"));
    CN_CHECK(fn_gives("replace", (val_ref[]){fn_s("ab"), fn_s(""), fn_s("-")}, 3, "'-a-b-'"));
    CN_CHECK(fn_gives("split", (val_ref[]){fn_s("a,b,,c"), fn_s(",")}, 2, "['a', 'b', '', 'c']"));
    CN_CHECK(fn_gives("split", (val_ref[]){fn_s("ab"), fn_s("")}, 2, "['a', 'b']"));
    val_ref emoji = fn_s("a\xF0\x9F\x98\x80"
                         "b");
    CN_CHECK(fn_gives("split", (val_ref[]){emoji, fn_s("")}, 2, "['a', '\xF0\x9F\x98\x80', 'b']"));
    CN_CHECK(fn_gives("replace", (val_ref[]){emoji, fn_s(""), fn_s("-")}, 3, "'-a-\xF0\x9F\x98\x80-b-'"));
    CN_CHECK(fn_gives("size", (val_ref[]){fn_s("\xF0\x9F\x98\x80")}, 1, "1"));
    CN_CHECK(fn_gives("reverse", (val_ref[]){fn_s("a\xF0\x9F\x98\x80")}, 1,
                      "'\xF0\x9F\x98\x80"
                      "a'"));
    CN_CHECK(fn_gives("left", (val_ref[]){fn_s("abc"), fn_i(INT64_MAX)}, 2, "'abc'"));
    CN_CHECK(fn_fails("substring", (val_ref[]){args[0], fn_i(0), fn_i(INT64_MIN)}, 3, CN_ERR_ARGUMENT));
    CN_CHECK(fn_fails("substring", (val_ref[]){args[0], fn_i(-1)}, 2, CN_ERR_ARGUMENT));
    CN_CHECK(fn_fails("left", (val_ref[]){args[0], fn_i(-1)}, 2, CN_ERR_ARGUMENT));
    CN_CHECK(fn_gives("starts_with", (val_ref[]){fn_s("abc"), fn_s("ab")}, 2, "true"));
    CN_CHECK(fn_gives("ends_with", (val_ref[]){fn_s("abc"), fn_s("ab")}, 2, "false"));
    CN_CHECK(fn_gives("contains", (val_ref[]){fn_s("abc"), fn_s("")}, 2, "true"));
    CN_CHECK(fn_gives("contains", (val_ref[]){fn_s("abc"), fn_i(1)}, 2, "null"));
    /* 3,000 bytes: past an inline value, read by offset */
    val_ref big, piece;
    CN_CHECK(fn_long_string("xy\xC3\xA9", 3000, &big) == CN_OK && big.tag == FMT_TAG_LOB_REF);
    CN_CHECK(fn_gives("size", &big, 1, "2250"));
    CN_CHECK(fn_gives("contains", (val_ref[]){big, fn_s("\xC3\xA9xy\xC3\xA9")}, 2, "true"));
    CN_CHECK(fn_gives("ends_with", (val_ref[]){big, fn_s("y\xC3\xA9")}, 2, "true"));
    CN_CHECK(fn_gives("substring", (val_ref[]){big, fn_i(2248), fn_i(5)}, 3, "'y\xC3\xA9'"));
    CN_CHECK(fn_call("reverse", &big, 1, &piece) == CN_OK &&
             fn_gives("left", (val_ref[]){piece, fn_i(3)}, 2, "'\xC3\xA9yx'"));
    fn_drop(&piece);
    CN_CHECK(fn_call("split", (val_ref[]){big, fn_s("\xC3\xA9")}, 2, &piece) == CN_OK);
    CN_CHECK(fn_gives("size", &piece, 1, "751"));
    fn_drop(&piece);
    fn_drop(&big);
    CN_CHECK(fn_long_string("a", 10u << 20, &big) == CN_OK);
    CN_CHECK(fn_call("split", (val_ref[]){big, fn_s(",")}, 2, &piece) == CN_OK);
    CN_CHECK(fn_gives("size", &piece, 1, "1"));
    fn_drop(&piece);
    fn_drop(&big);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_strings)
{
    CN_CHECK(fn_run(strings_body));
}

static void case_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref yes = {.tag = FMT_TAG_TRUE}, nothing = {.tag = FMT_TAG_NULL};
    CN_CHECK(fn_gives("toUpper", (val_ref[]){fn_s("abc XYZ 1")}, 1, "'ABC XYZ 1'"));
    CN_CHECK(fn_gives("toLower", (val_ref[]){fn_s("ABC xyz")}, 1, "'abc xyz'"));
    CN_CHECK(fn_gives("toUpper",
                      (val_ref[]){fn_s("stra\xC3\x9F"
                                       "e")},
                      1, "'STRASSE'"));
    CN_CHECK(fn_gives("toUpper", (val_ref[]){fn_s("\xC3\xA9t\xC3\xA9")}, 1, "'\xC3\x89T\xC3\x89'"));
    CN_CHECK(fn_gives("toLower",
                      (val_ref[]){fn_s("\xC3\x80"
                                       "B")},
                      1,
                      "'\xC3\xA0"
                      "b'"));
    CN_CHECK(fn_gives("toUpper", (val_ref[]){fn_s("\xC7\x86")}, 1, "'\xC7\x84'"));
    CN_CHECK(fn_gives("toLower", (val_ref[]){fn_s("\xC7\x84")}, 1, "'\xC7\x86'"));
    CN_CHECK(fn_gives("toUpper", (val_ref[]){fn_s("\xCE\xB1\xCE\xB2\xCF\x82")}, 1, "'\xCE\x91\xCE\x92\xCE\xA3'"));
    CN_CHECK(fn_gives("toLower", (val_ref[]){fn_s("\xCE\x91\xCE\xA3")}, 1, "'\xCE\xB1\xCF\x82'"));
    CN_CHECK(fn_gives("toLower", (val_ref[]){fn_s("ΟΔΟΣ Σ ΑΣ\u0301Α Α\u0301Σ")}, 1, "'οδος σ ασ\u0301α α\u0301ς'"));
    CN_CHECK(fn_gives("toUpper", (val_ref[]){fn_s("\xE4\xB8\xAD")}, 1, "'\xE4\xB8\xAD'"));
    CN_CHECK(fn_gives("toUpper", (val_ref[]){fn_s("")}, 1, "''"));
    CN_CHECK(fn_gives("toLower", &nothing, 1, "null"));
    CN_CHECK(fn_fails("toUpper", &yes, 1, CN_ERR_TYPE) && fn_fails("toLower", (val_ref[]){fn_i(1)}, 1, CN_ERR_TYPE));
    val_ref big, upper;
    CN_CHECK(fn_long_string("\xC3\x9F", 3000, &big) == CN_OK);
    CN_CHECK(fn_call("toUpper", &big, 1, &upper) == CN_OK && fn_gives("size", &upper, 1, "3000"));
    CN_CHECK(fn_gives("left", (val_ref[]){upper, fn_i(3)}, 2, "'SSS'"));
    fn_drop(&upper);
    fn_drop(&big);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_case)
{
    CN_CHECK(fn_run(case_body));
}

static void convert_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref yes = {.tag = FMT_TAG_TRUE};
    CN_CHECK(fn_gives("toString", (val_ref[]){fn_f(1.0)}, 1, "'1.0'"));
    CN_CHECK(fn_gives("toString", (val_ref[]){fn_f(1e20)}, 1, "'1.0E20'"));
    CN_CHECK(fn_gives("toString", (val_ref[]){fn_i(-7)}, 1, "'-7'") && fn_gives("toString", &yes, 1, "'true'"));
    CN_CHECK(fn_gives("toInteger", (val_ref[]){fn_s("2.5")}, 1, "2"));
    CN_CHECK(fn_gives("toInteger", (val_ref[]){fn_s("-42")}, 1, "-42"));
    CN_CHECK(fn_gives("toInteger", (val_ref[]){fn_s("-9223372036854775809")}, 1, "null"));
    CN_CHECK(fn_gives("toInteger", (val_ref[]){fn_s("-9223372036854775808")}, 1, "-9223372036854775808"));
    CN_CHECK(fn_gives("toInteger", (val_ref[]){fn_s("1e2")}, 1, "100"));
    CN_CHECK(fn_gives("toInteger", (val_ref[]){fn_s("x")}, 1, "null"));
    CN_CHECK(fn_gives("toInteger", (val_ref[]){fn_f(-3.9)}, 1, "-3"));
    CN_CHECK(fn_fails("toInteger", &yes, 1, CN_ERR_TYPE));
    CN_CHECK(fn_fails("toInteger", (val_ref[]){fn_f(1e19)}, 1, CN_ERR_ARGUMENT));
    CN_CHECK(fn_fails("toInteger", (val_ref[]){fn_f(NAN)}, 1, CN_ERR_ARGUMENT));
    CN_CHECK(fn_fails("toInteger", (val_ref[]){fn_f(1e30)}, 1, CN_ERR_ARGUMENT));
    CN_CHECK(fn_gives("toInteger", (val_ref[]){fn_s("9223372036854775808")}, 1, "null"));
    CN_CHECK(fn_gives("toFloat", (val_ref[]){fn_s("1e400")}, 1, "null"));
    CN_CHECK(fn_gives("toFloat", (val_ref[]){fn_s("1e3")}, 1, "1000.0"));
    CN_CHECK(fn_gives("toFloat", (val_ref[]){fn_s("one")}, 1, "null"));
    CN_CHECK(fn_gives("toBoolean", (val_ref[]){fn_s("TRUE")}, 1, "true"));
    CN_CHECK(fn_gives("toBoolean", (val_ref[]){fn_s("fAlse")}, 1, "false"));
    CN_CHECK(fn_gives("toBoolean", (val_ref[]){fn_s("yes")}, 1, "null"));
    CN_CHECK(fn_fails("toBoolean", (val_ref[]){fn_i(1)}, 1, CN_ERR_TYPE));
    CN_CHECK(fn_fails("toBoolean", (val_ref[]){fn_f(1)}, 1, CN_ERR_TYPE));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_convert)
{
    CN_CHECK(fn_run(convert_body));
}

static void math_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref negative;
    CN_CHECK(fn_call("duration", (val_ref[]){fn_s("-P1M")}, 1, &negative) == CN_OK);
    CN_CHECK(fn_gives("abs", &negative, 1, "P1M"));
    CN_CHECK(fn_fails("abs", (val_ref[]){fn_i(INT64_MIN)}, 1, CN_ERR_ARGUMENT));
    CN_CHECK(fn_fails("sign", (val_ref[]){fn_f(NAN)}, 1, CN_ERR_ARGUMENT));
    CN_CHECK(fn_gives("round", (val_ref[]){fn_f(9.3e18)}, 1, "9.3E18"));
    CN_CHECK(fn_gives("sqrt", (val_ref[]){fn_i(-1)}, 1, "null") && fn_gives("sqrt", (val_ref[]){fn_i(16)}, 1, "4.0"));
    CN_CHECK(fn_gives("log", (val_ref[]){fn_i(0)}, 1, "null") && fn_gives("log10", (val_ref[]){fn_i(100)}, 1, "2.0"));
    CN_CHECK(fn_gives("acos", (val_ref[]){fn_i(2)}, 1, "null") && fn_gives("cot", (val_ref[]){fn_i(0)}, 1, "null"));
    CN_CHECK(fn_gives("round", (val_ref[]){fn_f(2.5)}, 1, "3.0") &&
             fn_gives("round", (val_ref[]){fn_f(-2.5)}, 1, "-2.0"));
    CN_CHECK(fn_gives("round", (val_ref[]){fn_f(1.2345), fn_i(2)}, 2, "1.23"));
    CN_CHECK(fn_gives("round", (val_ref[]){fn_f(-1.5), fn_i(0)}, 2, "-2.0"));
    CN_CHECK(fn_gives("round", (val_ref[]){fn_f(2.5), fn_i(0), fn_s("HALF_EVEN")}, 3, "2.0"));
    CN_CHECK(fn_gives("round", (val_ref[]){fn_f(-2.5), fn_i(0), fn_s("half_down")}, 3, "-2.0"));
    CN_CHECK(fn_gives("round", (val_ref[]){fn_f(1.21), fn_i(1), fn_s("UP")}, 3, "1.3"));
    CN_CHECK(fn_fails("round", (val_ref[]){fn_f(1), fn_i(1), fn_s("SIDEWAYS")}, 3, CN_ERR_ARGUMENT));
    CN_CHECK(fn_gives("sign", (val_ref[]){fn_f(-0.5)}, 1, "-1") && fn_gives("sign", (val_ref[]){fn_i(0)}, 1, "0"));
    CN_CHECK(fn_gives("floor", (val_ref[]){fn_i(3)}, 1, "3.0") && fn_gives("ceil", (val_ref[]){fn_f(0.1)}, 1, "1.0"));
    CN_CHECK(fn_gives("pi", nullptr, 0, "3.141592653589793") && fn_gives("e", nullptr, 0, "2.718281828459045"));
    CN_CHECK(fn_gives("degrees", (val_ref[]){fn_f(1.0)}, 1, "57.29577951308232"));
    CN_CHECK(fn_gives("atan2", (val_ref[]){fn_i(1), fn_i(1)}, 2, "0.7853981633974483"));
    CN_CHECK(fn_fails("sqrt", (val_ref[]){fn_s("4")}, 1, CN_ERR_TYPE));
    val_ref first, second;
    CN_CHECK(fn_call("rand", nullptr, 0, &first) == CN_OK && fn_call("rand", nullptr, 0, &second) == CN_OK);
    CN_CHECK(first.tag == FMT_TAG_FLOAT && first.u.f >= 0 && first.u.f < 1 && first.u.f != second.u.f);
    /* a replayed evaluation restores the position and draws the same values */
    double drawn[3];
    uint64_t saved = fixture.ctx.rand_state;
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(fn_call("rand", nullptr, 0, &first) == CN_OK);
        drawn[i] = first.u.f;
    }
    fixture.ctx.rand_state = saved;
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(fn_call("rand", nullptr, 0, &first) == CN_OK && first.u.f == drawn[i]);
    CN_CHECK(drawn[0] != drawn[1] && drawn[1] != drawn[2]);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_math)
{
    CN_CHECK(fn_run(math_body));
}

static val_ref node(uint64_t id)
{
    const uint64_t ids[2] = {1, id};
    return exec_element(FMT_TAG_NODE, ids, 2);
}

static val_ref rel(uint64_t src, uint64_t dst, uint64_t rel_id)
{
    const uint64_t ids[5] = {1, src, 7, dst, rel_id};
    return exec_element(FMT_TAG_RELATIONSHIP, ids, 5);
}

struct items {
    const val_ref *items;
    uint32_t n;
};

static cn_status list_build(const void *arg, val_ref *out)
{
    const struct items *list = arg;
    struct fn_out result;
    fn_out_init(&result, &fixture.ctx, FMT_TAG_LIST);
    for (uint32_t i = 0; i < list->n; i++) {
        cn_status status = fn_out_item(&result, &list->items[i]);
        if (status != CN_OK) {
            fn_out_close(&result);
            return status;
        }
    }
    return fn_out_end(&result, out);
}

/* A list value of the given items, built through the result path. */
static cn_status list_of(const val_ref *items, uint32_t n, val_ref *out)
{
    struct items list = {items, n};
    return fn_in_eval(list_build, &list, out);
}

static void nested_path(const val_ref *path, int *failed)
{
    struct fn_out map;
    fn_out_init(&map, &fixture.ctx, FMT_TAG_VALUE_MAP);
    val_ref pairs, key, value;
    CN_CHECK(fn_out_item(&map, path) == CN_OK && fn_out_item(&map, path) == CN_OK);
    CN_CHECK(fn_out_end(&map, &pairs) == CN_OK);
    struct fn_iter iter;
    CN_CHECK(fn_iter_open(&iter, &fixture.ctx, &pairs) == CN_OK && iter.count == 1);
    CN_CHECK(fn_iter_next(&iter, &key, &value) == CN_OK);
    CN_CHECK(fn_gives("length", &key, 1, "40") && fn_gives("length", &value, 1, "40"));
    fn_drop(&key);
    fn_drop(&value);
    fn_iter_close(&iter);
    fn_drop(&pairs);
}

static void graph_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref edge = rel(2, 3, 9);
    CN_CHECK(fn_gives("id", (val_ref[]){node(5)}, 1, "5") && fn_gives("id", &edge, 1, "9"));
    CN_CHECK(fn_gives("startNode", &edge, 1, "n2") && fn_gives("endNode", &edge, 1, "n3"));
    CN_CHECK(fn_gives("elementId", (val_ref[]){node(5)}, 1, "'n1:5'"));
    CN_CHECK(fn_fails("id", (val_ref[]){fn_i(1)}, 1, CN_ERR_TYPE));
    /* (3)<-[9]-(2)-[11]->(4): the first step is walked backward */
    val_ref run_items[1] = {rel(2, 4, 11)}, run, elements[4], path, out;
    CN_CHECK(list_of(run_items, 1, &run) == CN_OK);
    elements[0] = node(3);
    elements[1] = edge;
    elements[2] = node(2);
    elements[3] = run;
    CN_CHECK(list_of(elements, 4, &elements[0]) == CN_OK);
    CN_CHECK(fn_call("path", elements, 1, &path) == CN_OK && path.tag == FMT_TAG_PATH);
    CN_CHECK(fn_gives("length", &path, 1, "2"));
    CN_CHECK(fn_gives("nodes", &path, 1, "[n3, n2, n4]") && fn_gives("relationships", &path, 1, "[r9, r11]"));
    val_ref with_null[2] = {node(3), {.tag = FMT_TAG_NULL}};
    CN_CHECK(list_of(with_null, 2, &elements[0]) == CN_OK && fn_gives("path", elements, 1, "null"));
    /* 40 steps = 2,300 bytes: large path. */
    val_ref steps[41];
    steps[0] = node(0);
    for (uint64_t i = 0; i < 40; i++) steps[i + 1] = rel(i, i + 1, 100 + i);
    CN_CHECK(list_of(steps, 41, &elements[0]) == CN_OK);
    CN_CHECK(fn_call("path", elements, 1, &path) == CN_OK && path.tag == FMT_TAG_LOB_REF);
    CN_CHECK(fn_gives("length", &path, 1, "40"));
    nested_path(&path, failed);
    CN_CHECK(fn_call("nodes", &path, 1, &out) == CN_OK && fn_gives("last", &out, 1, "n40"));
    fn_drop(&out);
    CN_CHECK(fn_call("relationships", &path, 1, &out) == CN_OK && fn_gives("head", &out, 1, "r100"));
    fn_drop(&out);
    fn_drop(&path);
    fn_drop(&elements[0]);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_graph)
{
    CN_CHECK(fn_run(graph_body));
}

static void registry_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const struct exec_funcs *funcs = fixture.ctx.funcs;
    uint32_t n_seen = 0;
    for (uint32_t id = 0;; id++) {
        const struct func_entry *entry = exec_func_get(funcs, id), *found = nullptr;
        if (entry == nullptr) break;
        n_seen++;
        uint32_t lang = 0;
        while (lang < 32 && (entry->langs & 1u << lang) == 0) lang++;
        CN_CHECK(entry->name_len == strlen(entry->name) && entry->argc_min <= entry->argc_max);
        CN_CHECK(exec_func_id(funcs, entry) == id);
        CN_CHECK(entry->kind == FUNC_PROCEDURE_OPERATOR || entry->impl != nullptr);
        // An entry of no language is the optimizer's own (row count sum), and no name finds it.
        if (entry->langs == 0) continue;
        CN_CHECK(exec_func_find(funcs, lang, (cn_slice){(const uint8_t *)entry->name, entry->name_len}, entry->argc_min,
                                &found) == CN_OK);
        CN_CHECK(found == entry);
    }
    CN_CHECK(n_seen > 60);
    /* size([1, 2]) through the evaluator */
    const struct func_entry *size = fn_find(1, "SIZE", 1);
    CN_CHECK(size != nullptr);
    static const uint8_t list_body[] = {2, 18, 3, 1, 0, 0, 0, 0, 0, 0, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0};
    val_ref list = {.tag = FMT_TAG_LIST, .u.s = {list_body, sizeof list_body}};
    plan_ref call =
        exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(funcs, size), 0, 1, exec_test_const(&fixture, &list));
    struct exec_expr compiled;
    val_ref value;
    CN_CHECK(exec_expr_open(&compiled, &fixture.ctx, call) == CN_OK);
    CN_CHECK(exec_expr_eval(&compiled, nullptr, 0, &value) == CN_OK && fn_is(&value, "2"));
    exec_expr_close(&compiled);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_registry)
{
    CN_CHECK(fn_run(registry_body));
}

CN_TEST(u_fn_signature_args)
{
    static const char text[] = "my.proc(name :: STRING, `limit` = 3 :: INTEGER?) :: (out :: STRING)";
    cn_slice bytes = {(const uint8_t *)text, sizeof text - 1};
    struct base_src src = base_src_slice(&bytes);
    struct func_column outputs[1], args[2];
    struct func_entry entry = {.outputs = outputs, .n_outputs = 1, .args = args, .argc_max = 2};
    struct base_error err = {0};
    CN_CHECK(lang_signature_parse(&src, &entry, &err) == CN_OK);
    CN_CHECK(entry.argc_min == 1 && entry.argc_max == 2 && entry.n_outputs == 1);
    CN_CHECK(args[0].name_len == 4 && memcmp(args[0].name, "name", 4) == 0 && args[0].types == 1u << FMT_TAG_STRING);
    CN_CHECK(args[1].name_len == 7 && (args[1].types & 1u << FMT_TAG_INTEGER) != 0);
    struct func_entry small = {.outputs = outputs, .n_outputs = 1, .args = args, .argc_max = 1};
    CN_CHECK(lang_signature_parse(&src, &small, &err) == CN_ERR_SYNTAX);
    struct func_entry dropped = {.outputs = outputs, .n_outputs = 1};
    CN_CHECK(lang_signature_parse(&src, &dropped, &err) == CN_OK && dropped.argc_max == 2);
}

static void vector_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    static val_ref items[200];
    val_ref args[2], out;
    items[0] = fn_i(1);
    items[1] = fn_f(-1.5);
    CN_CHECK(list_of(items, 2, &args[0]) == CN_OK);
    CN_CHECK(fn_call("vector", args, 1, &out) == CN_OK && out.tag == FMT_TAG_VECTOR && out.u.s.len == 21);
    CN_CHECK(out.u.s.ptr[0] == FMT_VEC_F64 && out.u.s.ptr[1] == 2 && out.u.s.ptr[19] == 0xF8 &&
             out.u.s.ptr[20] == 0xBF);
    args[1] = fn_s("F16");
    CN_CHECK(fn_call("vector", args, 2, &out) == CN_OK && out.u.s.len == 9 && out.u.s.ptr[0] == FMT_VEC_F16);
    CN_CHECK(out.u.s.ptr[5] == 0x00 && out.u.s.ptr[6] == 0x3C && out.u.s.ptr[7] == 0x00 && out.u.s.ptr[8] == 0xBE);
    args[1] = fn_s("i8");
    CN_CHECK(fn_fails("vector", args, 2, CN_ERR_ARGUMENT));
    items[1] = fn_i(-5);
    CN_CHECK(list_of(items, 2, &args[0]) == CN_OK);
    CN_CHECK(fn_call("vector", args, 2, &out) == CN_OK && out.u.s.len == 7 && out.u.s.ptr[6] == 0xFB);
    args[1] = fn_s("f8");
    CN_CHECK(fn_fails("vector", args, 2, CN_ERR_ARGUMENT));
    args[1] = fn_s("f32");
    items[1] = fn_f(1e300);
    CN_CHECK(list_of(items, 2, &args[0]) == CN_OK && fn_fails("vector", args, 2, CN_ERR_ARGUMENT));
    args[1] = fn_s("f16");
    items[1] = fn_f(65520);
    CN_CHECK(list_of(items, 2, &args[0]) == CN_OK && fn_fails("vector", args, 2, CN_ERR_ARGUMENT));
    items[1] = fn_f(65519);
    CN_CHECK(list_of(items, 2, &args[0]) == CN_OK && fn_call("vector", args, 2, &out) == CN_OK);
    CN_CHECK(out.u.s.ptr[7] == 0xFF && out.u.s.ptr[8] == 0x7B);
    items[1] = (val_ref){.tag = FMT_TAG_NULL};
    CN_CHECK(list_of(items, 2, &args[0]) == CN_OK && fn_fails("vector", args, 1, CN_ERR_ARGUMENT));
    CN_CHECK(fn_fails("vector", (val_ref[]){fn_i(1)}, 1, CN_ERR_TYPE));
    /* 200 f64 elements take 1,605 bytes: a temp large value */
    for (uint32_t i = 0; i < 200; i++) items[i] = fn_f(i);
    CN_CHECK(list_of(items, 200, &args[0]) == CN_OK && args[0].tag == FMT_TAG_LOB_REF);
    CN_CHECK(fn_call("vector", args, 1, &out) == CN_OK && out.tag == FMT_TAG_LOB_REF);
    fn_drop(&out);
    fn_drop(&args[0]);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_vector)
{
    CN_CHECK(fn_run(vector_body));
}

static void checks_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref nothing = {.tag = FMT_TAG_NULL}, yes = {.tag = FMT_TAG_TRUE}, empty, mixed, words;
    CN_CHECK(list_of(nullptr, 0, &empty) == CN_OK);
    CN_CHECK(list_of((val_ref[]){fn_i(1), nothing}, 2, &mixed) == CN_OK);
    CN_CHECK(list_of((val_ref[]){fn_s("1"), fn_s("x"), fn_f(2.5), yes}, 4, &words) == CN_OK);
    CN_CHECK(fn_gives("isEmpty", &empty, 1, "true") && fn_gives("isEmpty", (val_ref[]){fn_s("a")}, 1, "false"));
    CN_CHECK(fn_gives("isEmpty", &nothing, 1, "null"));
    CN_CHECK(fn_gives("isNaN", (val_ref[]){fn_f(0.0 / 0.0)}, 1, "true") &&
             fn_gives("isNaN", (val_ref[]){fn_i(1)}, 1, "false"));
    CN_CHECK(fn_gives("nullIf", (val_ref[]){fn_i(1), fn_i(1)}, 2, "null"));
    CN_CHECK(fn_gives("nullIf", (val_ref[]){fn_i(1), fn_f(2)}, 2, "1"));
    CN_CHECK(fn_gives("nullIf", (val_ref[]){nothing, fn_i(1)}, 2, "null"));
    CN_CHECK(fn_gives("toIntegerOrNull", (val_ref[]){fn_s("x")}, 1, "null"));
    CN_CHECK(fn_gives("toIntegerOrNull", (val_ref[]){fn_s("12")}, 1, "12"));
    CN_CHECK(fn_gives("toIntegerOrNull", &yes, 1, "null") && fn_gives("toIntegerOrNull", &empty, 1, "null"));
    CN_CHECK(fn_gives("toFloatOrNull", &mixed, 1, "null") && fn_gives("toFloatOrNull", (val_ref[]){fn_i(2)}, 1, "2.0"));
    CN_CHECK(fn_gives("toBooleanOrNull", (val_ref[]){fn_i(5)}, 1, "null"));
    CN_CHECK(fn_gives("toBooleanOrNull", (val_ref[]){fn_s("true")}, 1, "true"));
    CN_CHECK(fn_gives("toStringOrNull", &empty, 1, "null") &&
             fn_gives("toStringOrNull", (val_ref[]){fn_i(3)}, 1, "'3'"));
    CN_CHECK(fn_gives("toIntegerList", &words, 1, "[1, null, 2, null]"));
    CN_CHECK(fn_gives("toFloatList", &words, 1, "[1.0, null, 2.5, null]"));
    CN_CHECK(fn_gives("toStringList", &mixed, 1, "['1', null]"));
    CN_CHECK(fn_gives("toBooleanList", &words, 1, "[null, null, null, true]"));
    CN_CHECK(fn_gives("toIntegerList", &nothing, 1, "null"));
    CN_CHECK(fn_gives("valueType", (val_ref[]){fn_i(1)}, 1, "'INTEGER NOT NULL'"));
    CN_CHECK(fn_gives("valueType", &mixed, 1, "'LIST<INTEGER> NOT NULL'"));
    CN_CHECK(fn_gives("valueType", &words, 1, "'LIST<BOOLEAN NOT NULL | STRING NOT NULL | FLOAT NOT NULL> NOT NULL'"));
    CN_CHECK(fn_gives("valueType", &empty, 1, "'LIST<NOTHING> NOT NULL'") &&
             fn_gives("valueType", &nothing, 1, "'NULL'"));
    /* the codes that x IS :: T compiles to: 'O' members ';', each member a code letter and '1' for NOT NULL */
    CN_CHECK(fn_gives("type:is", (val_ref[]){fn_i(1), fn_s("OI0;")}, 2, "true"));
    CN_CHECK(fn_gives("type:is", (val_ref[]){nothing, fn_s("OI1;")}, 2, "false"));
    CN_CHECK(fn_gives("type:is", (val_ref[]){nothing, fn_s("OI0;")}, 2, "true"));
    CN_CHECK(fn_gives("type:is", (val_ref[]){mixed, fn_s("OLOI1;0;")}, 2, "false"));
    CN_CHECK(fn_gives("type:is", (val_ref[]){mixed, fn_s("OLOI0;0;")}, 2, "true"));
    CN_CHECK(fn_gives("type:is", (val_ref[]){fn_s("a"), fn_s("OI0S0;")}, 2, "true"));
    CN_CHECK(fn_gives("cosh", (val_ref[]){fn_i(0)}, 1, "1.0") && fn_gives("sinh", (val_ref[]){fn_i(0)}, 1, "0.0"));
    CN_CHECK(fn_gives("tanh", (val_ref[]){fn_i(0)}, 1, "0.0") && fn_gives("coth", (val_ref[]){fn_i(0)}, 1, "null"));
    CN_CHECK(fn_gives("lower", (val_ref[]){fn_s("AB")}, 1, "'ab'") &&
             fn_gives("upper", (val_ref[]){fn_s("ab")}, 1, "'AB'"));
    CN_CHECK(fn_gives("char_length", (val_ref[]){fn_s("h\xC3\xA9")}, 1, "2"));
    CN_CHECK(fn_gives("btrim", (val_ref[]){fn_s("xxaxx"), fn_s("x")}, 2, "'a'"));
    CN_CHECK(fn_gives("ltrim", (val_ref[]){fn_s("xyaxy"), fn_s("yx")}, 2, "'axy'"));
    CN_CHECK(fn_gives("rtrim", (val_ref[]){fn_s("xyaxy"), fn_s("yx")}, 2, "'xya'"));
    CN_CHECK(fn_gives("trim", (val_ref[]){fn_s("xa"), nothing}, 2, "null"));
    CN_CHECK(fn_gives("normalize", (val_ref[]){fn_s("e\xCC\x81")}, 1, "'\xC3\xA9'"));
    CN_CHECK(fn_gives("normalize:nfd", (val_ref[]){fn_s("\xC3\xA9")}, 1, "'e\xCC\x81'"));
    CN_CHECK(fn_gives("normalize:nfkc", (val_ref[]){fn_s("\xEF\xAC\x81")}, 1, "'fi'"));
    CN_CHECK(fn_gives("normalize:nfkd", (val_ref[]){fn_s("\xE2\x84\xAB")}, 1, "'A\xCC\x8A'"));
    /* s with a dot below and a dot above, with the marks in either order: one canonical form */
    CN_CHECK(fn_gives("normalize", (val_ref[]){fn_s("s\xCC\x87\xCC\xA3")}, 1, "'\xE1\xB9\xA9'"));
    CN_CHECK(fn_gives("normalize:nfd", (val_ref[]){fn_s("\xE1\xB9\xA9")}, 1, "'s\xCC\xA3\xCC\x87'"));
    /* 40 marks of two classes, past the short-run sort, stay in class order */
    CN_CHECK(
        fn_gives("size",
                 (val_ref[]){fn_s("a\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3"
                                  "\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3"
                                  "\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3"
                                  "\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3")},
                 1, "41"));
    val_ref marks, sorted;
    CN_CHECK(
        fn_call("normalize:nfd",
                (val_ref[]){fn_s("a\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3"
                                 "\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3"
                                 "\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3"
                                 "\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3\xCC\x81\xCC\xA3")},
                1, &marks) == CN_OK);
    CN_CHECK(fn_call("substring", (val_ref[]){marks, fn_i(20), fn_i(2)}, 3, &sorted) == CN_OK);
    CN_CHECK(fn_is(&sorted, "'\xCC\xA3\xCC\x81'"));
    fn_drop(&sorted);
    fn_drop(&marks);
    CN_CHECK(fn_gives("normalize", &nothing, 1, "null") && fn_fails("normalize", (val_ref[]){fn_i(1)}, 1, CN_ERR_TYPE));
    fn_drop(&words);
    fn_drop(&mixed);
    fn_drop(&empty);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_neo4j_checks)
{
    CN_CHECK(fn_run(checks_body));
}
