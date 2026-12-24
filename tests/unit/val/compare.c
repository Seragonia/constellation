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

/* What a >= b answers: 1 for true, 0 for false, -1 for null. */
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
    // Comparison1[8]: NaN = x is false and NaN <> x is true against 1, 1.0, NaN and 'a', and null stays null.
    static const char *const others[] = {"1", "1.0", "NaN", "'a'"};
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(eq_of("NaN", others[i]) == 0);
        CN_CHECK(eq_of(others[i], "NaN") == 0);
    }
    CN_CHECK(eq_of("NaN", "null") == -1);
    // Comparison2[5]: relational tests => false against numbers; null => false against a string or null.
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
    // A relationship is its graph and rel_id: its endpoints and type never decide its order, equality or key.
    CN_CHECK(ord_of("R(1,9,7,9,5)", "R(1,1,3,2,5)") == 0 && eq_of("R(1,9,7,9,5)", "R(1,1,3,2,5)") == 1);
    CN_CHECK(ord_of("R(1,9,7,9,4)", "R(1,1,3,2,5)") == -1);
    CN_CHECK(ord_of("R(2,1,1,1,0)", "R(1,9,9,9,9)") == 1);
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

/* A scalar, or a list or a map of up to three items, each a scalar or a list of scalars. */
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

CN_TEST(u_val_gremlin_containers)
{
    static const uint8_t pairs[] = {
        FMT_TAG_VALUE_MAP,   2, 9, FMT_TAG_FALSE, FMT_TAG_NULL, FMT_TAG_LIST, 1, 1, FMT_TAG_TRUE,
        FMT_TAG_OBJECT_PATH, 0, 0};
    static const uint8_t broken[] = {FMT_TAG_VALUE_MAP, 1, 1, FMT_TAG_TRUE};
    static const uint8_t strings[] = {FMT_TAG_MAP, 1, 3, 1, 'a', FMT_TAG_NULL};
    static const uint8_t walk[18] = {FMT_TAG_PATH, 0};
    static const uint8_t objects[20] = {FMT_TAG_OBJECT_PATH, 1, 17, FMT_TAG_NODE};
    static struct val_items items;
    val_ref map = raw_value(pairs, sizeof pairs), other = raw_value(strings, sizeof strings);
    val_ref path = raw_value(objects, sizeof objects), step = raw_value(walk, sizeof walk);
    val_ref key, value;
    base_cursor bad = {broken, broken + sizeof broken};
    CN_CHECK(!val_decode(&bad, &value) && bad.p == broken);
    CN_CHECK(val_items_open(&items, &map, nullptr) == CN_OK);
    CN_CHECK(val_items_next(&items, &key, &value) == CN_OK && key.tag == FMT_TAG_FALSE && value.tag == FMT_TAG_NULL);
    CN_CHECK(val_items_next(&items, &key, &value) == CN_OK && key.tag == FMT_TAG_LIST &&
             value.tag == FMT_TAG_OBJECT_PATH);
    CN_CHECK(val_items_next(&items, &key, &value) == CN_EOF);
    int8_t ord = 0, eq = 0;
    uint8_t rel = 0;
    CN_CHECK(val_compare(&map, &other, VAL_CMP_GREMLIN, &ctx, &ord, &rel) == CN_OK && ord < 0);
    CN_CHECK(val_compare(&other, &map, VAL_CMP_GREMLIN, &ctx, &ord, &rel) == CN_OK && ord > 0);
    CN_CHECK(val_equal(&path, &step, VAL_CMP_GREMLIN, &ctx, &eq) == CN_OK && eq == 1);
    uint8_t a[128], b[128];
    struct test_sink lhs = test_sink_of(a, sizeof a), rhs = test_sink_of(b, sizeof b);
    CN_CHECK(val_key(&path, VAL_CMP_GREMLIN, nullptr, &lhs.sink) == CN_OK);
    CN_CHECK(val_key(&step, VAL_CMP_GREMLIN, nullptr, &rhs.sink) == CN_OK);
    CN_CHECK(lhs.len == rhs.len && memcmp(a, b, lhs.len) == 0);
    CN_CHECK(val_key(&map, VAL_CMP_CYPHER, nullptr, &lhs.sink) == CN_ERR_TYPE);
    CN_CHECK(val_key(&path, VAL_CMP_SQL, nullptr, &lhs.sink) == CN_ERR_TYPE);
    static const uint8_t nested[] = {FMT_TAG_VALUE_MAP, 1, 8, FMT_TAG_SET,  1,           4,
                                     FMT_TAG_SET,       1, 1, FMT_TAG_TRUE, FMT_TAG_NULL};
    val_ref keyed = raw_value(nested, sizeof nested);
    CN_CHECK(val_items_open(&items, &keyed, nullptr) == CN_OK);
    CN_CHECK(val_items_next(&items, &key, &value) == CN_OK && key.tag == FMT_TAG_SET);
    CN_CHECK(val_compare(&path, &key, VAL_CMP_GREMLIN, &ctx, &ord, &rel) == CN_OK && ord < 0);
    val_ref list = lit("[]");
    CN_CHECK(val_compare(&key, &list, VAL_CMP_GREMLIN, &ctx, &ord, &rel) == CN_OK && ord < 0);
    CN_CHECK(val_key(&keyed, VAL_CMP_GREMLIN, nullptr, &lhs.sink) == CN_OK);
}

static cn_status refusing_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    (void)sink;
    (void)bytes;
    (void)n;
    return CN_ERR_MEMORY_LIMIT;
}

/* Types that Cypher does not order are refused wherever they sit, large values wait for lob, and sink errors pass
 * through. */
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
        CN_CHECK(val_key(&refused[i], VAL_CMP_CYPHER, nullptr, &sink.sink) == CN_ERR_TYPE);
        CN_CHECK(val_equal(&refused[i], &one, VAL_CMP_CYPHER, &ctx, &tri) == CN_ERR_TYPE && tri == -1);
        CN_CHECK(val_compare(&one, &refused[i], VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_ERR_TYPE);
        CN_CHECK(ord == 0 && rel == VAL_REL_NULL);
    }
    // A large value needs a pool to be read, and ctx has none.
    val_ref large = {.tag = FMT_TAG_LOB_REF};
    struct test_sink sink = test_sink_of(key, sizeof key);
    CN_CHECK(val_key(&large, VAL_CMP_CYPHER, nullptr, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_equal(&large, &one, VAL_CMP_CYPHER, &ctx, &tri) == CN_ERR_ARGUMENT);
    CN_CHECK(val_compare(&one, &large, VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_ERR_ARGUMENT);
    val_ref two = lit("2");
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_ADD, &large, &two, 0, 0, &sink.sink) == CN_ERR_UNSUPPORTED);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_SUB, &two, &large, 0, 0, &sink.sink) == CN_ERR_UNSUPPORTED);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_MUL, &large, &two, 0, 0, &sink.sink) == CN_ERR_UNSUPPORTED);
    CN_CHECK(val_dec_div(&two, &large, 0, VAL_ROUND_DOWN, &sink.sink) == CN_ERR_UNSUPPORTED);
    CN_CHECK(val_dec_text(&large, &sink.sink) == CN_ERR_UNSUPPORTED);
    struct val_sink refusing = {refusing_write};
    val_ref short_value = lit("1");
    val_ref long_value =
        lit("['aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', 2]");
    CN_CHECK(val_key(&short_value, VAL_CMP_CYPHER, nullptr, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_key(&long_value, VAL_CMP_CYPHER, nullptr, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_dec_text(&short_value, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_ADD, &short_value, &short_value, 0, 0, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_MUL, &short_value, &short_value, 0, 0, &refusing) == CN_ERR_MEMORY_LIMIT);
}

struct mode_case {
    const char *left;
    const char *right;
    int8_t eq;
    uint8_t rel;
};

/* The eq and rel of a mode. The key order agrees with the order, and swapped sides agree. */
static bool mode_case_holds(uint8_t mode, const struct mode_case *test_case)
{
    static uint8_t left_key[LIT_BYTES];
    static uint8_t right_key[LIT_BYTES];
    val_ref first = lit(test_case->left);
    val_ref second = lit(test_case->right);
    int8_t tri = 2;
    int8_t back_tri = 2;
    int8_t ord = 0;
    int8_t back = 0;
    uint8_t rel = 0;
    uint8_t back_rel = 0;
    bool ok = val_equal(&first, &second, mode, &ctx, &tri) == CN_OK &&
              val_equal(&second, &first, mode, &ctx, &back_tri) == CN_OK &&
              val_compare(&first, &second, mode, &ctx, &ord, &rel) == CN_OK &&
              val_compare(&second, &first, mode, &ctx, &back, &back_rel) == CN_OK;
    uint32_t left_len = ok ? lit_key_in(mode, &first, left_key, sizeof left_key) : 0;
    uint32_t right_len = ok ? lit_key_in(mode, &second, right_key, sizeof right_key) : 0;
    static const uint8_t mirror[] = {VAL_REL_GT, VAL_REL_EQ, VAL_REL_LT, VAL_REL_UNORDERED, VAL_REL_NULL};
    ok = ok && tri == test_case->eq && back_tri == tri && rel == test_case->rel && back_rel == mirror[rel] &&
         back == -ord && lit_bytes_order(left_key, left_len, right_key, right_len) == ord;
    if (!ok)
        printf("  mode %u: %s vs %s: eq %d rel %u ord %d\n", mode, test_case->left, test_case->right, tri, rel, ord);
    return ok;
}

/* The values are listed in the total order of the mode, and ties are equivalent. */
static bool ordered_in(uint8_t mode, const char *const *texts, const int8_t *group, uint32_t n)
{
    static uint8_t left_key[LIT_BYTES];
    static uint8_t right_key[LIT_BYTES];
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t j = 0; j < n; j++) {
            val_ref first = lit(texts[i]);
            val_ref second = lit(texts[j]);
            int8_t ord = 0;
            uint8_t rel = 0;
            if (val_compare(&first, &second, mode, &ctx, &ord, &rel) != CN_OK) return false;
            uint32_t left_len = lit_key_in(mode, &first, left_key, sizeof left_key);
            uint32_t right_len = lit_key_in(mode, &second, right_key, sizeof right_key);
            int want = (group[i] > group[j]) - (group[i] < group[j]);
            if (ord != want || lit_bytes_order(left_key, left_len, right_key, right_len) != want) {
                printf("  mode %u: %s vs %s: ord %d\n", mode, texts[i], texts[j], ord);
                return false;
            }
        }
    }
    return true;
}

static cn_status status_in(uint8_t mode, const char *left, const char *right)
{
    static uint8_t key[LIT_BYTES];
    val_ref first = lit(left);
    val_ref second = lit(right);
    int8_t tri = 0;
    int8_t ord = 0;
    uint8_t rel = 0;
    struct test_sink sink = test_sink_of(key, sizeof key);
    cn_status key_status = val_key(&first, mode, nullptr, &sink.sink);
    cn_status eq_status = val_equal(&first, &second, mode, &ctx, &tri);
    cn_status cmp_status = val_compare(&first, &second, mode, &ctx, &ord, &rel);
    if (eq_status != cmp_status) return CN_ERR_INTERNAL;
    return eq_status != CN_OK ? eq_status : key_status;
}

enum : uint8_t { LT = VAL_REL_LT, EQ = VAL_REL_EQ, GT = VAL_REL_GT, UN = VAL_REL_UNORDERED, NL = VAL_REL_NULL };

/* SQL: numbers by value, with NaN equal to itself and above every number, intervals by class, and other families
 * refused. */
static void sql_mode(int *failed)
{
    static const struct mode_case cases[] = {
        {"1", "1.0", 1, EQ},
        {"d1.00", "1", 1, EQ},
        {"NaN", "NaN", 1, EQ},
        {"NaN", "Inf", 0, GT},
        {"null", "1", -1, NL},
        {"null", "null", -1, NL},
        {"'a'", "'b'", 0, LT},
        {"b'a'", "b'a\\0'", 0, LT},
        {"[1, null]", "[1, null]", -1, NL},
        {"[1, 2]", "[1, 3]", 0, LT},
        {"[1]", "[1, 0]", 0, LT},
        {"t(3600000000000,3600)", "t(0,0)", 1, EQ},
        {"dt(0,0,3600)", "dt(0,0,0)", 1, EQ},
        {"dur(0,1,0,0)", "dur(0,0,86400,0)", 1, EQ},
        {"dur(0,0,-1,0)", "dur(0,0,0,0)", 0, LT},
        {"dur(12,0,0,0)", "dur(13,0,0,0)", 0, LT},
        {"dur(-1,0,0,0)", "dur(0,0,0,0)", 0, LT},
        {"N(1,1)", "N(1,1)", 1, NL},
        {"N(1,1)", "N(1,2)", 0, NL},
        {"false", "true", 0, LT},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) CN_CHECK(mode_case_holds(VAL_CMP_SQL, &cases[i]));
    static const char *const refused[][2] = {
        {"1", "'1'"},
        {"true", "1"},
        {"date(0)", "ldt(0,0)"},
        {"t(0,0)", "lt(0)"},
        {"dur(1,0,0,0)", "dur(0,1,0,0)"},
        {"dur(1,1,0,0)", "dur(1,1,0,0)"},
        {"[1]", "['a']"},
        {"{a: 1}", "{a: 1}"},
        {"P(N(1,1))", "P(N(1,1))"},
        {"U(1,2)", "U(1,2)"},
    };
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++)
        CN_CHECK(status_in(VAL_CMP_SQL, refused[i][0], refused[i][1]) == CN_ERR_TYPE);
    // An interval with both parts has no SQL key, as it compares with nothing.
    static uint8_t key[LIT_BYTES];
    static const char *const keyless[] = {"dur(1,1,0,0)", "[1, dur(-1,0,0,1)]"};
    for (uint32_t i = 0; i < sizeof keyless / sizeof keyless[0]; i++) {
        val_ref value = lit(keyless[i]);
        struct test_sink sink = test_sink_of(key, sizeof key);
        CN_CHECK(val_key(&value, VAL_CMP_SQL, nullptr, &sink.sink) == CN_ERR_TYPE);
    }
    val_ref decided_early = lit("[1, dur(1,1,0,0)]");
    val_ref two = lit("[2]");
    int8_t ord = 0;
    uint8_t rel = 0;
    CN_CHECK(val_compare(&decided_early, &two, VAL_CMP_SQL, &ctx, &ord, &rel) == CN_ERR_TYPE);
    // Year-month and day-time intervals each sort around zero.
    static const char *const months[] = {"dur(-2,0,0,0)", "dur(-1,0,0,0)", "dur(0,0,0,0)", "dur(1,0,0,0)"};
    static const int8_t month_groups[] = {0, 1, 2, 3};
    CN_CHECK(ordered_in(VAL_CMP_SQL, months, month_groups, 4));
    static const char *const day_times[] = {"dur(0,-1,0,0)", "dur(0,0,-1,0)", "dur(0,0,0,0)",
                                            "dur(0,0,1,0)",  "dur(0,1,0,0)",  "dur(0,0,86400,0)"};
    static const int8_t day_time_groups[] = {0, 1, 2, 3, 4, 4};
    CN_CHECK(ordered_in(VAL_CMP_SQL, day_times, day_time_groups, 6));
}

/* Gremlin: equality is by value across number types, and equivalence is by type. null equals null. NaN equals nothing,
 * yet forms one group. Collections and elements are equal or not, never less or greater. */
static void gremlin_mode(int *failed)
{
    static const struct mode_case cases[] = {
        {"1", "1.0", 1, EQ},
        {"1", "d1.00", 1, EQ},
        {"d1.0", "d1.00", 1, EQ},
        {"-0.0", "0.0", 1, EQ},
        {"NaN", "NaN", 0, UN},
        {"NaN", "1", 0, UN},
        {"null", "null", 1, EQ},
        {"null", "1", 0, NL},
        {"'a'", "1", 0, NL},
        {"'a'", "'b'", 0, LT},
        {"[1, null]", "[1, null]", 1, NL},
        {"[1]", "[2]", 0, NL},
        {"{a: null}", "{a: null}", 1, NL},
        {"N(1,1)", "N(1,1)", 1, NL},
        {"N(1,1)", "N(1,2)", 0, NL},
        {"U(1,2)", "U(1,3)", 0, LT},
        {"b'a'", "b'b'", 0, NL},
        {"date(0)", "date(1)", 0, LT},
        {"date(0)", "ldt(0,0)", 0, NL},
        {"dur(0,1,0,0)", "dur(0,2,0,0)", 0, NL},
        {"P(N(1,1))", "P(N(1,1))", 1, NL},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) CN_CHECK(mode_case_holds(VAL_CMP_GREMLIN, &cases[i]));
    // TinkerPop's type order: equal numbers of other types are apart, with an integer first.
    static const char *const texts[] = {"null",      "false",        "true",    "1",      "1.0",    "d1.0",
                                        "d1.00",     "NaN",          "date(0)", "lt(0)",  "t(0,0)", "ldt(0,0)",
                                        "dt(0,0,0)", "dur(0,0,0,0)", "'a'",     "U(0,0)", "N(1,1)", "R(1,1,7,2,0)",
                                        "P(N(1,1))", "[1]",          "{a: 1}",  "b'a'"};
    static const int8_t groups[] = {0, 1, 2, 3, 4, 5, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    CN_CHECK(ordered_in(VAL_CMP_GREMLIN, texts, groups, sizeof texts / sizeof texts[0]));
    CN_CHECK(status_in(VAL_CMP_GREMLIN, "unbound", "1") == CN_ERR_TYPE);
}

/* SPARQL terms: one term per datatype and lexical form, with blank nodes, IRIs and literals in the order of ORDER
 * BY. */
static void sparql_term_mode(int *failed)
{
    static const struct mode_case cases[] = {
        {"1", "d1", 0, LT},
        {"d1.0", "d1.00", 0, LT},
        {"d1.0", "d1.0", 1, EQ},
        {"-0.0", "0.0", 0, LT},
        {"NaN", "NaN", 1, EQ},
        {"'a'", "L('a',5,'en',0)", 0, LT},
        {"i'x'", "i'x'", 1, EQ},
        {"bn(1)", "bn(2)", 0, LT},
        {"unbound", "unbound", -1, NL},
        {"unbound", "bn(1)", -1, NL},
        {"dt(0,0,0)", "dt(0,0,3600)", 0, LT},
        {"t(0,0)", "t(0,3600)", 0, LT},
        {"dur(0,1,0,0)", "dur(0,0,86400,0)", 1, EQ},
        {"L('a',5,'en',0)", "L('a',5,'en',1)", 0, LT},
        {"L('a',5,'en',0)", "L('a',6,'en',0)", 0, LT},
        {"L('a',5,'en',0)", "L('a',5,'fr',0)", 0, LT},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        CN_CHECK(mode_case_holds(VAL_CMP_SPARQL_TERM, &cases[i]));
    static const char *const texts[] = {"unbound", "bn(1)", "i'a'",    "false", "1",
                                        "d1",      "1.0",   "date(0)", "'a'",   "L('a',1,'',0)"};
    static const int8_t groups[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    CN_CHECK(ordered_in(VAL_CMP_SPARQL_TERM, texts, groups, sizeof texts / sizeof texts[0]));
    static const char *const refused[] = {"null", "[1]", "{a: 1}", "N(1,1)", "U(1,2)", "b'a'"};
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        CN_CHECK(status_in(VAL_CMP_SPARQL_TERM, refused[i], "1") == CN_ERR_TYPE);
        CN_CHECK(status_in(VAL_CMP_SPARQL_VALUE, refused[i], "1") == CN_ERR_TYPE);
    }
}

/* SPARQL values: the operators of XPath, RDFterm-equal for the rest, and a zoned and a local time at least 14 hours
 * apart. */
static void sparql_value_mode(int *failed)
{
    static const struct mode_case cases[] = {
        {"1", "d1.0", 1, EQ},
        {"1", "1.0", 1, EQ},
        {"NaN", "NaN", 0, UN},
        {"'a'", "'a'", 1, EQ},
        {"'a'", "'b'", 0, LT},
        {"'a'", "1", -1, NL},
        {"true", "1", -1, NL},
        {"i'x'", "i'y'", 0, NL},
        {"i'x'", "1", 0, NL},
        {"bn(1)", "bn(1)", 1, NL},
        {"L('chat',5,'en',0)", "L('chat',5,'en',0)", 1, NL},
        {"L('chat',5,'en',0)", "L('chat',5,'fr',0)", -1, NL},
        {"L('chat',5,'en',0)", "'chat'", -1, NL},
        {"L('chat',5,'en',0)", "i'chat'", 0, NL},
        {"unbound", "1", -1, NL},
        {"unbound", "unbound", -1, NL},
        {"dt(0,0,0)", "dt(0,0,3600)", 1, EQ},
        {"dt(0,0,0)", "ldt(0,0)", -1, NL},
        {"dt(-50400,0,0)", "ldt(0,0)", -1, NL},
        {"dt(-50400,0,0)", "ldt(0,1)", 0, LT},
        {"dt(-50401,0,0)", "ldt(0,0)", 0, LT},
        {"ldt(0,0)", "dt(50401,0,0)", 0, LT},
        {"dt(50400,1,0)", "ldt(0,0)", 0, GT},
        {"t(0,0)", "lt(0)", -1, NL},
        {"t(0,0)", "lt(50401000000000)", 0, LT},
        {"t(0,0)", "lt(3600000000000)", -1, NL},
        {"t(3600000000000,3600)", "t(0,0)", 1, EQ},
        {"date(0)", "date(1)", 0, LT},
        {"date(0)", "ldt(0,0)", -1, NL},
        {"dur(0,1,0,0)", "dur(0,0,86400,0)", 1, EQ},
        {"dur(1,0,0,0)", "dur(0,30,0,0)", 0, NL},
        {"dur(1,0,0,0)", "dur(2,0,0,0)", 0, LT},
        {"dur(0,1,0,0)", "dur(0,2,0,0)", 0, LT},
        {"dur(1,1,0,0)", "dur(1,1,0,0)", 1, NL},
        {"false", "true", 0, LT},
        {"d0.1", "0.1", 1, EQ},
        {"9007199254740993", "9007199254740992.0", 1, EQ},
        {"9007199254740993", "9007199254740994.0", 0, LT},
        {"d0.1", "d0.10000000000000001", 0, LT},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        CN_CHECK(mode_case_holds(VAL_CMP_SPARQL_VALUE, &cases[i]));
    // Equal after promotion to double, yet the keys stay exact and differ, so SPARQL = never goes through keys.
    static uint8_t integer_key[LIT_BYTES];
    static uint8_t double_key[LIT_BYTES];
    val_ref integer = lit("9007199254740993");
    val_ref promoted = lit("9007199254740992.0");
    uint32_t integer_len = lit_key_in(VAL_CMP_SPARQL_VALUE, &integer, integer_key, sizeof integer_key);
    uint32_t double_len = lit_key_in(VAL_CMP_SPARQL_VALUE, &promoted, double_key, sizeof double_key);
    CN_CHECK(lit_bytes_order(integer_key, integer_len, double_key, double_len) == 1);
    // ORDER BY: unbound, blank nodes, IRIs, then literals.
    static const char *const texts[] = {"unbound", "bn(1)",        "i'a'",    "false",        "1",
                                        "d1.0",    "1.5",          "date(0)", "dt(0,0,0)",    "ldt(0,0)",
                                        "lt(0)",   "dur(0,0,0,0)", "'a'",     "L('a',1,'',0)"};
    static const int8_t groups[] = {0, 1, 2, 3, 4, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    CN_CHECK(ordered_in(VAL_CMP_SPARQL_VALUE, texts, groups, sizeof texts / sizeof texts[0]));
}

/* Random scalars of each mode: the key order is the order, swapped sides agree, and a decided relation agrees with
 * it. */
static void modes_random(int *failed)
{
    static const char *const values[] = {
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
        "'a'",
        "'ab'",
        "b'a'",
        "i'a'",
        "bn(3)",
        "unbound",
        "U(1,2)",
        "L('a',5,'en',0)",
        "L('a',5,'',0)",
        "date(-1)",
        "date(0)",
        "lt(5)",
        "t(0,3600)",
        "t(3600000000000,7200)",
        "ldt(-1,5)",
        "ldt(3600,0)",
        "dt(0,0,0)",
        "dt(-3600,0,3600)",
        "dt(60000,0,0)",
        "dur(0,1,0,0)",
        "dur(0,0,86400,0)",
        "dur(1,0,0,0)",
        "dur(-1,0,0,0)",
        "dur(0,0,-1,500000000)",
        "dur(1,1,0,0)",
        "N(1,1)",
        "R(1,1,7,2,0)",
        "[1, null]",
        "[1.0]",
        "{a: 1}",
        "P(N(1,1))",
    };
    enum { N_VALUES = sizeof values / sizeof values[0] };
    static uint8_t left_key[LIT_BYTES];
    static uint8_t right_key[LIT_BYTES];
    for (uint8_t mode = VAL_CMP_SQL; mode <= VAL_CMP_SPARQL_VALUE; mode++) {
        for (uint32_t i = 0; i < N_VALUES; i++) {
            val_ref first = lit(values[i]);
            struct test_sink sink = test_sink_of(left_key, sizeof left_key);
            if (val_key(&first, mode, nullptr, &sink.sink) != CN_OK) continue;
            for (uint32_t j = 0; j < N_VALUES; j++) {
                first = lit(values[i]);
                val_ref second = lit(values[j]);
                int8_t ord = 0;
                int8_t back = 0;
                int8_t tri = 0;
                uint8_t rel = 0;
                uint8_t back_rel = 0;
                struct test_sink right_sink = test_sink_of(right_key, sizeof right_key);
                if (val_key(&second, mode, nullptr, &right_sink.sink) != CN_OK) continue;
                cn_status status = val_compare(&first, &second, mode, &ctx, &ord, &rel);
                if (status == CN_ERR_TYPE && mode == VAL_CMP_SQL) continue;
                if (status != CN_OK) printf("  mode %u: %s vs %s: %d\n", mode, values[i], values[j], (int)status);
                CN_CHECK(status == CN_OK && val_compare(&second, &first, mode, &ctx, &back, &back_rel) == CN_OK);
                CN_CHECK(val_equal(&first, &second, mode, &ctx, &tri) == CN_OK);
                int key_order = lit_bytes_order(left_key, sink.len, right_key, right_sink.len);
                if (key_order != ord || back != -ord) printf("  mode %u: %s vs %s\n", mode, values[i], values[j]);
                CN_CHECK(key_order == ord && back == -ord);
                // Gremlin's equality crosses number types that its order keeps apart.
                if (mode != VAL_CMP_GREMLIN) CN_CHECK((tri != 1 && rel != VAL_REL_EQ) || ord == 0);
                CN_CHECK(rel != VAL_REL_LT || ord < 0);
                CN_CHECK(rel != VAL_REL_GT || ord > 0);
            }
        }
    }
    static uint8_t key[16];
    val_ref one = lit("1");
    int8_t tri = 0;
    struct test_sink sink = test_sink_of(key, sizeof key);
    CN_CHECK(val_key(&one, 0, nullptr, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_key(&one, VAL_CMP_SPARQL_VALUE + 1, nullptr, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_equal(&one, &one, VAL_CMP_SPARQL_VALUE + 1, &ctx, &tri) == CN_ERR_ARGUMENT);
}

/* Gremlin's property values are equal by owner, key and ordinal, and never less or greater. */
static void property_values(int *failed)
{
    static const uint8_t node_owned[] = {FMT_TAG_PROPERTY,
                                         FMT_TAG_NODE,
                                         1,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         2,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         5,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0,
                                         0};
    static const uint8_t later[] = {FMT_TAG_PROPERTY,
                                    FMT_TAG_NODE,
                                    1,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    2,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    5,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    1,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0};
    val_ref first = raw_value(node_owned, sizeof node_owned);
    val_ref second = raw_value(later, sizeof later);
    int8_t tri = 0;
    int8_t ord = 0;
    uint8_t rel = 0;
    CN_CHECK(val_equal(&first, &first, VAL_CMP_GREMLIN, &ctx, &tri) == CN_OK && tri == 1);
    CN_CHECK(val_equal(&first, &second, VAL_CMP_GREMLIN, &ctx, &tri) == CN_OK && tri == 0);
    CN_CHECK(val_compare(&first, &second, VAL_CMP_GREMLIN, &ctx, &ord, &rel) == CN_OK && ord == -1 && rel == NL);
    static uint8_t left_key[64];
    static uint8_t right_key[64];
    uint32_t left_len = lit_key_in(VAL_CMP_GREMLIN, &first, left_key, sizeof left_key);
    uint32_t right_len = lit_key_in(VAL_CMP_GREMLIN, &second, right_key, sizeof right_key);
    CN_CHECK(lit_bytes_order(left_key, left_len, right_key, right_len) == -1);
    CN_CHECK(val_equal(&first, &first, VAL_CMP_CYPHER, &ctx, &tri) == CN_ERR_TYPE);

    // A property of a relationship belongs to its graph and rel_id, whatever endpoints the owner value carries.
    static const uint64_t owners[3][5] = {{1, 9, 7, 9, 5}, {1, 1, 3, 2, 5}, {1, 9, 9, 9, 4}};
    static uint8_t rel_owned[3][2 + 40 + 16];
    val_ref owned[3];
    for (uint32_t i = 0; i < 3; i++) {
        rel_owned[i][0] = FMT_TAG_PROPERTY;
        rel_owned[i][1] = FMT_TAG_RELATIONSHIP;
        for (uint32_t id = 0; id < 5; id++)
            for (uint32_t byte = 0; byte < 8; byte++)
                rel_owned[i][2 + 8 * id + byte] = (uint8_t)(owners[i][id] >> (8 * byte));
        rel_owned[i][42] = 2;
        owned[i] = raw_value(rel_owned[i], sizeof rel_owned[i]);
    }
    CN_CHECK(val_equal(&owned[0], &owned[1], VAL_CMP_GREMLIN, &ctx, &tri) == CN_OK && tri == 1);
    left_len = lit_key_in(VAL_CMP_GREMLIN, &owned[0], left_key, sizeof left_key);
    right_len = lit_key_in(VAL_CMP_GREMLIN, &owned[1], right_key, sizeof right_key);
    CN_CHECK(lit_bytes_order(left_key, left_len, right_key, right_len) == 0);
    CN_CHECK(val_compare(&owned[2], &owned[0], VAL_CMP_GREMLIN, &ctx, &ord, &rel) == CN_OK && ord == -1);
    right_len = lit_key_in(VAL_CMP_GREMLIN, &owned[2], right_key, sizeof right_key);
    CN_CHECK(lit_bytes_order(left_key, left_len, right_key, right_len) == 1);
}

CN_TEST(u_val_modes)
{
    sql_mode(failed);
    gremlin_mode(failed);
    sparql_term_mode(failed);
    sparql_value_mode(failed);
    modes_random(failed);
    property_values(failed);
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
        {"[[1], {a: null}]", "[[2], {a: null}]", 1},
    };
    for (uint32_t i = 0; i < sizeof less_cases / sizeof less_cases[0]; i++)
        CN_CHECK(less(rel_of(less_cases[i].left, less_cases[i].right)) == less_cases[i].want);
    random_agreement(failed);
    if (*failed) return;
    refusals(failed);
}

/* Composite sort keys concatenate value keys and a descending column complements its key: both need prefix-free keys.
 */
CN_TEST(u_val_key_prefix_free)
{
    static const char *const values[] = {
        "null",
        "unbound",
        "true",
        "false",
        "0",
        "1",
        "-1",
        "1.5",
        "-0.0",
        "NaN",
        "Inf",
        "-Inf",
        "d1.00",
        "d-2.5",
        "''",
        "'a'",
        "'a\\0'",
        "'a\\0\\0'",
        "'a\\0b'",
        "'ab'",
        "b''",
        "b'\xff'",
        "b'\\0\xff'",
        "b'\xff\\0'",
        "b'a\xff'",
        "i'a'",
        "i'a\\0'",
        "bn(3)",
        "U(1,2)",
        "L('a',5,'en',0)",
        "L('a\\0',5,'',0)",
        "L('a',5,'',0)",
        "date(0)",
        "lt(5)",
        "t(0,3600)",
        "ldt(-1,5)",
        "dt(0,0,0)",
        "dur(0,1,0,0)",
        "dur(1,0,0,0)",
        "dur(0,0,-1,0)",
        "dur(0,0,0,0)",
        "N(1,1)",
        "R(1,1,7,2,0)",
        "P(N(1,1))",
        "[]",
        "[1]",
        "[1, 2]",
        "[[1], 'a']",
        "[[]]",
        "[['a']]",
        "['a\\0']",
        "['a', null]",
        "{}",
        "{a: 1}",
        "{a: 1, b: 2}",
        "{a: [1]}",
        "{ab: 1}",
    };
    enum { N_VALUES = sizeof values / sizeof values[0] };
    static uint8_t keys[N_VALUES][256];
    static uint32_t lens[N_VALUES];
    for (uint8_t mode = VAL_CMP_CYPHER; mode <= VAL_CMP_SPARQL_VALUE; mode++) {
        uint32_t keyed = 0;
        for (uint32_t i = 0; i < N_VALUES; i++) {
            val_ref value = lit(values[i]);
            struct test_sink sink = test_sink_of(keys[i], sizeof keys[i]);
            lens[i] = val_key(&value, mode, nullptr, &sink.sink) == CN_OK ? sink.len : 0;
            keyed += lens[i] != 0;
        }
        CN_CHECK(keyed >= 20);
        for (uint32_t i = 0; i < N_VALUES; i++) {
            for (uint32_t j = 0; j < N_VALUES; j++) {
                if (lens[i] == 0 || lens[j] == 0 || lens[i] >= lens[j]) continue;
                bool prefix = memcmp(keys[i], keys[j], lens[i]) == 0;
                if (prefix) printf("  mode %u: key of %s prefixes key of %s\n", mode, values[i], values[j]);
                CN_CHECK(!prefix);
            }
        }
        // Complemented keys order in reverse.
        static uint8_t left[256];
        static uint8_t right[256];
        for (uint32_t i = 0; i < N_VALUES; i++) {
            for (uint32_t j = 0; j < N_VALUES; j++) {
                if (lens[i] == 0 || lens[j] == 0) continue;
                for (uint32_t k = 0; k < lens[i]; k++) left[k] = (uint8_t)~keys[i][k];
                for (uint32_t k = 0; k < lens[j]; k++) right[k] = (uint8_t)~keys[j][k];
                CN_CHECK(lit_bytes_order(left, lens[i], right, lens[j]) ==
                         -lit_bytes_order(keys[i], lens[i], keys[j], lens[j]));
            }
        }
    }
}
