/* Cypher equality, comparison and order against the openCypher TCK, and keys that agree with the order. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "val_lit.h"

static struct val_ctx ctx;

static int8_t eq_of(const char *left, const char *right)
{
    val_ref first = lit(left);
    val_ref second = lit(right);
    int8_t tri = 2;
    cn_status status = val_equal(&first, &second, VAL_CMP_CYPHER, &ctx, &tri);
    CN_ASSERT(status == CN_OK);
    return tri;
}

static uint8_t rel_of(const char *left, const char *right)
{
    val_ref first = lit(left);
    val_ref second = lit(right);
    int8_t ord = 0;
    uint8_t rel = 0;
    cn_status status = val_compare(&first, &second, VAL_CMP_CYPHER, &ctx, &ord, &rel);
    CN_ASSERT(status == CN_OK);
    return rel;
}

/* The order of a and b, checked against the order of their keys and with the sides swapped. */
static int ord_of(const char *left, const char *right)
{
    static uint8_t left_key[LIT_BYTES];
    static uint8_t right_key[LIT_BYTES];
    val_ref first = lit(left);
    val_ref second = lit(right);
    int8_t ord = 0;
    int8_t back = 0;
    uint8_t rel = 0;
    cn_status status = val_compare(&first, &second, VAL_CMP_CYPHER, &ctx, &ord, &rel);
    CN_ASSERT(status == CN_OK);
    status = val_compare(&second, &first, VAL_CMP_CYPHER, &ctx, &back, &rel);
    CN_ASSERT(status == CN_OK);
    uint32_t left_len = lit_key(&first, left_key, sizeof left_key);
    uint32_t right_len = lit_key(&second, right_key, sizeof right_key);
    int key_order = lit_bytes_order(left_key, left_len, right_key, right_len);
    if (key_order != ord || back != -ord) {
        printf("  %s vs %s: order %d, swapped %d, keys %d\n", left, right, ord, back, key_order);
        return 9;
    }
    return ord;
}

/* What a >= b answers: 1 true, 0 false, -1 null. */
static int8_t at_least(uint8_t rel)
{
    return (int8_t)(rel == VAL_REL_NULL ? -1 : rel == VAL_REL_EQ || rel == VAL_REL_GT);
}

static int8_t less(uint8_t rel)
{
    return (int8_t)(rel == VAL_REL_NULL ? -1 : rel == VAL_REL_LT);
}

struct case3 {
    const char *left;
    const char *right;
    int8_t want;
};

CN_TEST(u_val_cypher_nan)
{
    // Comparison1[8]: NaN = x is false and NaN <> x true against 1, 1.0, NaN and 'a'; null stays null.
    static const char *const others[] = {"1", "1.0", "NaN", "'a'"};
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(eq_of("NaN", others[i]) == 0);
        CN_CHECK(eq_of(others[i], "NaN") == 0);
    }
    CN_CHECK(eq_of("NaN", "null") == -1);
    // Comparison2[5]: every relational test false against numbers, null against a string or null.
    CN_CHECK(rel_of("NaN", "1") == VAL_REL_UNORDERED);
    CN_CHECK(rel_of("NaN", "1.0") == VAL_REL_UNORDERED);
    CN_CHECK(rel_of("1", "NaN") == VAL_REL_UNORDERED);
    CN_CHECK(rel_of("NaN", "NaN") == VAL_REL_UNORDERED);
    CN_CHECK(rel_of("NaN", "d2.5") == VAL_REL_UNORDERED);
    CN_CHECK(rel_of("NaN", "'a'") == VAL_REL_NULL);
    CN_CHECK(rel_of("NaN", "null") == VAL_REL_NULL);
    // ReturnOrderBy1[11]: map, node, relationship, list, path, string, boolean, numbers with NaN last, null.
    static const char *const ordered[] = {
        "{a: 'map'}", "N(1,1)", "R(1,1,7,2,0)", "['list']", "P(N(1,1) R(1,1,7,2,0) N(1,2))", "'text'", "false", "true",
        "1.5",        "Inf",    "NaN",          "null",
    };
    enum { N_ORDERED = sizeof ordered / sizeof ordered[0] };
    for (uint32_t i = 0; i < N_ORDERED; i++)
        for (uint32_t j = 0; j < N_ORDERED; j++) CN_CHECK(ord_of(ordered[i], ordered[j]) == (i > j) - (i < j));
    // DISTINCT: NaN is one group, with every NaN payload.
    CN_CHECK(ord_of("NaN", "NaN") == 0);
    CN_CHECK(ord_of("[NaN]", "[NaN]") == 0);
    CN_CHECK(eq_of("[NaN]", "[NaN]") == 0);
}

static uint64_t rng_next(uint64_t *state)
{
    uint64_t mixed = (*state += 0x9E3779B97F4A7C15);
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EB;
    return mixed ^ (mixed >> 31);
}

static const char *const scalars[] = {
    "null",
    "true",
    "false",
    "0",
    "1",
    "-1",
    "1.0",
    "1.5",
    "-0.0",
    "NaN",
    "Inf",
    "-Inf",
    "d1.00",
    "d-2.5",
    "d1e3",
    "9007199254740993",
    "9007199254740992.0",
    "-9223372036854775808",
    "''",
    "'a'",
    "'ab'",
    "'a\\0b'",
    "'b'",
    "date(-1)",
    "date(0)",
    "lt(5)",
    "t(0,3600)",
    "t(3600000000000,7200)",
    "ldt(-1,5)",
    "dt(0,0,0)",
    "dt(-3600,0,3600)",
    "dur(0,1,0,0)",
    "dur(0,0,86400,0)",
    "dur(1,0,0,0)",
    "dur(0,0,-1,500000000)",
    "N(1,1)",
    "N(1,2)",
    "R(1,1,7,2,0)",
    "P(N(1,1) R(1,1,7,2,0) N(1,2))",
    "P(N(1,1))",
    "P(N(1,2) <R(1,1,7,2,0) N(1,1))",
};
enum { N_SCALARS = sizeof scalars / sizeof scalars[0], TEXT_MAX = 512 };

static void append(char *text, const char *part)
{
    strncat(text, part, TEXT_MAX - 1 - strlen(text));
}

/* A scalar, a list or a map of up to three items, each a scalar or a list of scalars. */
static void random_value(uint64_t *rng, char *text)
{
    static const char *const keys[] = {"a: ", "b: ", "c: "};
    text[0] = 0;
    uint64_t shape = rng_next(rng) % 4;
    if (shape < 2) {
        append(text, scalars[rng_next(rng) % N_SCALARS]);
        return;
    }
    bool map = shape == 3;
    append(text, map ? "{" : "[");
    uint32_t items = 0;
    for (uint32_t i = 0; i < 3; i++) {
        if (rng_next(rng) % 2 == 0) continue;
        if (items++ > 0) append(text, ", ");
        if (map) append(text, keys[i]);
        if (rng_next(rng) % 3 != 0) {
            append(text, scalars[rng_next(rng) % N_SCALARS]);
            continue;
        }
        append(text, "[");
        for (uint64_t j = 0, count = rng_next(rng) % 3; j < count; j++) {
            if (j > 0) append(text, ", ");
            append(text, scalars[rng_next(rng) % N_SCALARS]);
        }
        append(text, "]");
    }
    append(text, map ? "}" : "]");
}

/* Random values: the order agrees with the keys and with itself swapped, equality implies the same place, and a decided
 * relation agrees with the order. */
static void random_agreement(int *failed)
{
    enum { N_VALUES = 120 };
    static char texts[N_VALUES][TEXT_MAX];
    uint64_t rng = 7;
    for (uint32_t i = 0; i < N_VALUES; i++) random_value(&rng, texts[i]);
    for (uint32_t i = 0; i < N_VALUES; i++) {
        for (uint32_t j = 0; j < N_VALUES; j++) {
            int ord = ord_of(texts[i], texts[j]);
            CN_CHECK(ord != 9);
            int8_t tri = eq_of(texts[i], texts[j]);
            uint8_t rel = rel_of(texts[i], texts[j]);
            CN_CHECK(tri != 1 || ord == 0);
            CN_CHECK(rel != VAL_REL_EQ || ord == 0);
            CN_CHECK(rel != VAL_REL_LT || ord < 0);
            CN_CHECK(rel != VAL_REL_GT || ord > 0);
            CN_CHECK(eq_of(texts[j], texts[i]) == tri);
        }
    }
}

static val_ref raw_value(const uint8_t *bytes, uint32_t len)
{
    base_cursor cur = {bytes, bytes + len};
    val_ref value;
    bool ok = val_decode(&cur, &value);
    CN_ASSERT(ok && cur.p == cur.end);
    return value;
}

static cn_status refusing_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    (void)sink;
    (void)bytes;
    (void)n;
    return CN_ERR_MEMORY_LIMIT;
}

/* Types Cypher does not order are refused wherever they sit, large values wait for lob, sink errors pass through. */
static void refusals(int *failed)
{
    static const uint8_t uuid[] = {FMT_TAG_UUID, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    static const uint8_t bytes[] = {FMT_TAG_BYTES, 2, 0xFF, 0x00};
    static const uint8_t set[] = {FMT_TAG_SET, 1, 9, FMT_TAG_INTEGER, 1, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t list[] = {FMT_TAG_LIST, 2, 11, FMT_TAG_INTEGER, 2, 0, 0, 0, 0, 0, 0, 0, FMT_TAG_BYTES, 0};
    static uint8_t key[256];
    val_ref refused[] = {raw_value(uuid, sizeof uuid), raw_value(bytes, sizeof bytes), raw_value(set, sizeof set),
                         raw_value(list, sizeof list)};
    val_ref one = lit("[1]");
    int8_t tri = 0;
    int8_t ord = 0;
    uint8_t rel = 0;
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        struct test_sink sink = test_sink_of(key, sizeof key);
        CN_CHECK(val_key(&refused[i], VAL_CMP_CYPHER, &sink.sink) == CN_ERR_TYPE);
        CN_CHECK(val_equal(&refused[i], &one, VAL_CMP_CYPHER, &ctx, &tri) == CN_ERR_TYPE && tri == -1);
        CN_CHECK(val_compare(&one, &refused[i], VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_ERR_TYPE);
        CN_CHECK(ord == 0 && rel == VAL_REL_NULL);
    }
    // shortcut: until lob lands a large value is refused; its test moves to s_val_large then.
    val_ref large = {.tag = FMT_TAG_LOB_REF};
    struct test_sink sink = test_sink_of(key, sizeof key);
    CN_CHECK(val_key(&large, VAL_CMP_CYPHER, &sink.sink) == CN_ERR_UNSUPPORTED);
    CN_CHECK(val_equal(&large, &one, VAL_CMP_CYPHER, &ctx, &tri) == CN_ERR_UNSUPPORTED);
    CN_CHECK(val_compare(&one, &large, VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_ERR_UNSUPPORTED);
    struct val_sink refusing = {refusing_write};
    val_ref short_value = lit("1");
    val_ref long_value =
        lit("['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', 2]");
    CN_CHECK(val_key(&short_value, VAL_CMP_CYPHER, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_key(&long_value, VAL_CMP_CYPHER, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_dec_text(&short_value, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_dec_add(&short_value, &short_value, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_dec_mul(&short_value, &short_value, &refusing) == CN_ERR_MEMORY_LIMIT);
}

CN_TEST(u_val_modes)
{
    // Comparison1[6], [7], [9], [14], [15]: equality of lists, maps, numbers and strings, paths in either direction.
    static const struct case3 equal[] = {
        {"[1, 2]", "[1]", 0},
        {"[null]", "[1]", -1},
        {"['a']", "[1]", 0},
        {"[[1]]", "[[1], [null]]", 0},
        {"[[1], [2]]", "[[1], [null]]", -1},
        {"[[1], [2, 3]]", "[[1], [null]]", 0},
        {"{}", "{}", 1},
        {"{k: true}", "{k: true}", 1},
        {"{k: 1}", "{k: 1}", 1},
        {"{k: 1.0}", "{k: 1.0}", 1},
        {"{k: 'abc'}", "{k: 'abc'}", 1},
        {"{k: 'a', l: 2}", "{k: 'a', l: 2}", 1},
        {"{}", "{k: null}", 0},
        {"{k: null}", "{}", 0},
        {"{k: 1}", "{k: 1, l: null}", 0},
        {"{k: null, l: 1}", "{l: 1}", 0},
        {"{k: null}", "{k: null, l: null}", 0},
        {"{k: null}", "{k: null}", -1},
        {"{k: 1}", "{k: null}", -1},
        {"{k: 1, l: null}", "{k: null, l: null}", -1},
        {"{k: 1, l: null}", "{k: null, l: 1}", -1},
        {"{k: 1, l: null}", "{k: 1, l: 1}", -1},
        {"{k: 1}", "{l: 1}", 0},
        {"1.0", "1.0", 1},
        {"1", "1.0", 1},
        {"'1.0'", "1.0", 0},
        {"'1'", "1", 0},
        {"4611686018427387905", "4611686018427387905", 1},
        {"4611686018427387905", "4611686018427387900", 0},
        {"null", "null", -1},
        {"P(N(1,1) R(1,1,7,1,0) N(1,1))", "P(N(1,1) <R(1,1,7,1,0) N(1,1))", 1},
        {"N(1,1)", "N(1,1)", 1},
        {"N(1,1)", "N(2,1)", 0},
        {"R(1,1,7,2,0)", "R(1,1,7,2,0)", 1},
        {"R(1,1,7,2,0)", "R(1,1,7,2,1)", 0},
        {"dur(0,1,0,0)", "dur(0,0,86400,0)", 0},
        {"dur(1,2,3,4)", "dur(1,2,3,4)", 1},
        {"dt(0,0,3600)", "dt(0,0,0)", 1},
        {"t(3600000000000,3600)", "t(0,0)", 1},
        {"t(3600000000000,3600)", "t(1,0)", 0},
        {"d1.50", "1.5", 1},
        {"d-0.0", "0", 1},
        {"-0.0", "0", 1},
    };
    for (uint32_t i = 0; i < sizeof equal / sizeof equal[0]; i++) {
        int8_t got = eq_of(equal[i].left, equal[i].right);
        if (got != equal[i].want) printf("  %s = %s gave %d\n", equal[i].left, equal[i].right, got);
        CN_CHECK(got == equal[i].want);
        int8_t back = eq_of(equal[i].right, equal[i].left);
        if (back != got) printf("  %s = %s gave %d\n", equal[i].right, equal[i].left, back);
        CN_CHECK(back == got);
    }
    // Comparison2[4] (>=) and [6] (<): lists and mixed types.
    static const struct case3 at_least_cases[] = {
        {"[1, 0]", "[1]", 1},          {"[1, null]", "[1]", 1},     {"[1, 2]", "[1, null]", -1},
        {"[1, 'a']", "[1, null]", -1}, {"[1, 2]", "[3, null]", 0},  {"3.14", "1", 1},
        {"{k: 2}", "{k: 1}", 1},       {"{k: null}", "{k: 1}", -1}, {"dur(1,0,0,0)", "dur(0,0,0,0)", -1},
    };
    for (uint32_t i = 0; i < sizeof at_least_cases / sizeof at_least_cases[0]; i++)
        CN_CHECK(at_least(rel_of(at_least_cases[i].left, at_least_cases[i].right)) == at_least_cases[i].want);
    static const struct case3 less_cases[] = {
        {"1.0", "1.0", 0},
        {"1", "1.0", 0},
        {"'1.0'", "1.0", -1},
        {"'1'", "1", -1},
        {"1", "3.14", 1},
        {"'a'", "'b'", 1},
        {"'ab'", "'a'", 0},
        {"date(-1)", "date(0)", 1},
        {"N(1,1)", "N(1,2)", 1},
        {"[1]", "[1, null]", 1},
        {"[1]", "[1, 0]", 1},
        {"{a: 1}", "{a: 1, b: null}", -1},
        {"{a: {b: null}}", "{a: {b: 1}}", -1},
        {"[{a: null}]", "[{a: null}, 1]", -1},
        {"'a\\0'", "'a\\0b'", 1},
        {"'a'", "'a\\0'", 1},
        {"{a: 1, b: null}", "{a: 2, b: 1}", -1},
    };
    for (uint32_t i = 0; i < sizeof less_cases / sizeof less_cases[0]; i++)
        CN_CHECK(less(rel_of(less_cases[i].left, less_cases[i].right)) == less_cases[i].want);
    random_agreement(failed);
    if (*failed) return;
    refusals(failed);
}
