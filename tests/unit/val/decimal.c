/* Decimal parse, text, sum, difference, product and order against Python's decimal, and scales past 2^32. */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "cn_test.h"
#include "val_lit.h"

static struct val_ctx ctx;

struct decimal_case {
    const char *left;
    const char *right;
    const char *left_text;
    const char *right_text;
    const char *sum;
    const char *difference;
    const char *product;
    int order;
};

static const struct decimal_case cases[] = {
#include "decimal_cases.inc"
};

static cn_status parse(const char *text, uint8_t *out, uint32_t cap, uint32_t *len)
{
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    struct test_sink sink = test_sink_of(out, cap);
    cn_status status = val_dec_parse(&src, &sink.sink);
    *len = sink.len;
    return status;
}

static val_ref decode(const uint8_t *bytes, uint32_t len)
{
    base_cursor cur = {bytes, bytes + len};
    val_ref value;
    bool ok = val_decode(&cur, &value) && cur.p == cur.end;
    CN_ASSERT(ok);
    return value;
}

/* The text of a decimal or integer matches want. */
static bool text_is(const val_ref *value, const char *want)
{
    static char text[4096];
    struct test_sink sink = test_sink_of((uint8_t *)text, sizeof text - 1);
    if (val_dec_text(value, &sink.sink) != CN_OK) return false;
    text[sink.len] = 0;
    if (strcmp(text, want) != 0) printf("  got %s\n  want %s\n", text, want);
    return strcmp(text, want) == 0;
}

static int64_t scale_of(const val_ref *value)
{
    int64_t scale = 0;
    memcpy(&scale, value->u.s.ptr + 1, sizeof scale);
    return scale;
}

static const struct {
    const char *left;
    const char *right;
    int64_t scale;
    uint8_t rounding;
    const char *quotient;
} divisions[] = {
#include "division_cases.inc"
};

/* left / right at scale is the encoding of want, scale included. */
static bool quotient_is(const char *left, const char *right, int64_t scale, uint8_t rounding, const char *want)
{
    static uint8_t left_bytes[LIT_BYTES];
    static uint8_t right_bytes[LIT_BYTES];
    static uint8_t want_bytes[LIT_BYTES];
    static uint8_t got[LIT_BYTES];
    uint32_t left_len = 0;
    uint32_t right_len = 0;
    uint32_t want_len = 0;
    if (parse(left, left_bytes, sizeof left_bytes, &left_len) != CN_OK ||
        parse(right, right_bytes, sizeof right_bytes, &right_len) != CN_OK ||
        parse(want, want_bytes, sizeof want_bytes, &want_len) != CN_OK)
        return false;
    val_ref first = decode(left_bytes, left_len);
    val_ref second = decode(right_bytes, right_len);
    struct test_sink sink = test_sink_of(got, sizeof got);
    cn_status status = val_dec_div(&first, &second, scale, rounding, &sink.sink);
    bool same = status == CN_OK && sink.len == want_len && memcmp(got, want_bytes, want_len) == 0;
    if (!same) printf("  %.40s / %.40s at %lld: status %d\n", left, right, (long long)scale, (int)status);
    return same;
}

static cn_status divide(const char *left, const char *right, int64_t scale)
{
    static uint8_t out[LIT_BYTES];
    val_ref first = lit(left);
    val_ref second = lit(right);
    struct test_sink sink = test_sink_of(out, sizeof out);
    return val_dec_div(&first, &second, scale, VAL_ROUND_HALF_EVEN, &sink.sink);
}

/* Quotients against exact integer division, ties under each rounding, and the limits. */
static void division_checks(int *failed)
{
    for (uint32_t i = 0; i < sizeof divisions / sizeof divisions[0]; i++)
        CN_CHECK(quotient_is(divisions[i].left, divisions[i].right, divisions[i].scale, divisions[i].rounding,
                             divisions[i].quotient));
    // Ties under each rounding, both signs.
    static const struct {
        const char *left;
        const char *right;
        const char *down;
        const char *half_up;
        const char *half_even;
    } ties[] = {
        {"5", "2", "2", "3", "2"},
        {"-5", "2", "-2", "-3", "-2"},
        {"7", "2", "3", "4", "4"},
        {"-7", "2", "-3", "-4", "-4"},
        {"1", "3", "0", "0", "0"},
        {"2", "3", "0", "1", "1"},
        {"1999999999.5", "1", "1999999999", "2000000000", "2000000000"},
        {"999999999.5", "1", "999999999", "1000000000", "1000000000"},
        {"1", "2000000000", "0", "0", "0"},
        {"1", "1999999999", "0", "0", "0"},
        {"0.5e-30", "1e-30", "0", "1", "0"},
    };
    for (uint32_t i = 0; i < sizeof ties / sizeof ties[0]; i++) {
        CN_CHECK(quotient_is(ties[i].left, ties[i].right, 0, VAL_ROUND_DOWN, ties[i].down));
        CN_CHECK(quotient_is(ties[i].left, ties[i].right, 0, VAL_ROUND_HALF_UP, ties[i].half_up));
        CN_CHECK(quotient_is(ties[i].left, ties[i].right, 0, VAL_ROUND_HALF_EVEN, ties[i].half_even));
    }
    // Long divisors, a quotient of 247 limbs, and one that needs paged arrays.
    static char long_text[2300];
    memset(long_text, '9', 2223);
    long_text[2223] = 0;
    CN_CHECK(quotient_is(long_text, long_text, 5, VAL_ROUND_DOWN, "100000e-5"));
    CN_CHECK(quotient_is("1", long_text, 2223, VAL_ROUND_DOWN, "1e-2223"));
    CN_CHECK(quotient_is("1", long_text, 2222, VAL_ROUND_DOWN, "0e-2222"));
    CN_CHECK(quotient_is("1", long_text, 2222, VAL_ROUND_HALF_UP, "0e-2222"));
    static char long_left[2300] = "d";
    static char long_right[2100] = "d1";
    memset(long_left + 1, '9', 2223);
    memset(long_right + 2, '0', 2000);
    CN_CHECK(divide(long_left, long_right, 3000) == CN_ERR_UNSUPPORTED);
    // The estimated quotient limb is one too large, and the divisor is added back.
    CN_CHECK(quotient_is("520601109511752620327497145228649402", "572136254611178002999999999", 0, VAL_ROUND_DOWN,
                         "909925048e0"));
    CN_CHECK(quotient_is("520601109511752620327497145228649402", "572136254611178002999999999", 0, VAL_ROUND_HALF_UP,
                         "909925049e0"));
    CN_CHECK(divide("1", "3", 2232) == CN_OK);
    CN_CHECK(divide("1", "3", 2233) == CN_ERR_UNSUPPORTED);
    CN_CHECK(divide("9", "1", 2231) == CN_OK);
    CN_CHECK(divide("10", "1", 2231) == CN_ERR_UNSUPPORTED);
    CN_CHECK(divide("1", "3", 9223372036854775807) == CN_ERR_UNSUPPORTED);
    CN_CHECK(divide("d1e-9223372036854775807", "d1e9223372036854775807", 9223372036854775807) == CN_OK);
    // Scales whose partial sums leave int64 while the shift does not.
    CN_CHECK(quotient_is("1e4611686018427387905", "1e9223372036854775807", 4611686018427387905, VAL_ROUND_DOWN,
                         "1000e-4611686018427387905"));
    CN_CHECK(
        quotient_is("1e-9223372036854775807", "1e-1", 9223372036854775807, VAL_ROUND_DOWN, "10e-9223372036854775807"));
    CN_CHECK(quotient_is("1e-9223372036854775807", "1e9223372036854775807", -9223372036854775807, VAL_ROUND_HALF_UP,
                         "0e9223372036854775807"));
    // Zero divisors, other roundings and scales, and other types.
    CN_CHECK(divide("1", "d0.00", 2) == CN_ERR_ARGUMENT);
    CN_CHECK(divide("1", "2", INT64_MIN) == CN_ERR_ARGUMENT);
    CN_CHECK(divide("'1'", "2", 0) == CN_ERR_TYPE);
    CN_CHECK(divide("1", "1.5", 0) == CN_ERR_TYPE);
    static uint8_t out[16];
    val_ref one = lit("1");
    struct test_sink sink = test_sink_of(out, sizeof out);
    CN_CHECK(val_dec_div(&one, &one, 0, VAL_ROUND_HALF_EVEN + 1, &sink.sink) == CN_ERR_ARGUMENT);
}

static bool result_is(uint8_t op, const val_ref *first, const val_ref *second, const char *want)
{
    static uint8_t bytes[LIT_BYTES];
    struct test_sink sink = test_sink_of(bytes, sizeof bytes);
    if (val_dec_eval(nullptr, op, first, second, 0, 0, &sink.sink) != CN_OK) return false;
    val_ref result = decode(bytes, sink.len);
    return result.tag == FMT_TAG_DECIMAL && text_is(&result, want);
}

CN_TEST(u_val_decimal)
{
    static uint8_t left_bytes[LIT_BYTES];
    static uint8_t right_bytes[LIT_BYTES];
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const struct decimal_case *test_case = &cases[i];
        uint32_t left_len = 0;
        uint32_t right_len = 0;
        CN_CHECK(parse(test_case->left, left_bytes, sizeof left_bytes, &left_len) == CN_OK);
        CN_CHECK(parse(test_case->right, right_bytes, sizeof right_bytes, &right_len) == CN_OK);
        val_ref first = decode(left_bytes, left_len);
        val_ref second = decode(right_bytes, right_len);
        CN_CHECK(text_is(&first, test_case->left_text) && text_is(&second, test_case->right_text));
        CN_CHECK(result_is(VAL_DEC_ADD, &first, &second, test_case->sum));
        CN_CHECK(result_is(VAL_DEC_SUB, &first, &second, test_case->difference));
        CN_CHECK(result_is(VAL_DEC_MUL, &first, &second, test_case->product));
        int8_t ord = 0;
        int8_t tri = 0;
        uint8_t rel = 0;
        CN_CHECK(val_compare(&first, &second, VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_OK && ord == test_case->order);
        CN_CHECK(val_equal(&first, &second, VAL_CMP_CYPHER, &ctx, &tri) == CN_OK && tri == (test_case->order == 0));
    }
    // Integers mix with decimals, int64 ends included.
    val_ref low = lit("-9223372036854775808");
    val_ref half = lit("d0.5");
    CN_CHECK(text_is(&low, "-9223372036854775808"));
    CN_CHECK(result_is(VAL_DEC_ADD, &low, &half, "-9223372036854775807.5"));
    CN_CHECK(result_is(VAL_DEC_MUL, &low, &low, "85070591730234615865843651857942052864"));
    CN_CHECK(result_is(VAL_DEC_SUB, &half, &half, "0.0"));
    val_ref nines = lit("d0.999999999");
    val_ref tick = lit("d0.000000001");
    val_ref billion_less = lit("999999999");
    val_ref one = lit("1");
    CN_CHECK(result_is(VAL_DEC_ADD, &nines, &tick, "1.000000000"));
    CN_CHECK(result_is(VAL_DEC_ADD, &billion_less, &one, "1000000000"));
    CN_CHECK(result_is(VAL_DEC_SUB, &tick, &nines, "-0.999999998"));
    // Zero limbs between the operands: crossed by a borrow, or left zero.
    val_ref high = lit("d1e20");
    val_ref low_part = lit("d1e-20");
    CN_CHECK(result_is(VAL_DEC_SUB, &high, &low_part, "99999999999999999999.99999999999999999999"));
    CN_CHECK(result_is(VAL_DEC_ADD, &high, &low_part, "100000000000000000000.00000000000000000001"));
    CN_CHECK(result_is(VAL_DEC_SUB, &low_part, &high, "-99999999999999999999.99999999999999999999"));
    val_ref limb_high = lit("d1e18");
    val_ref limb_low = lit("d1e-18");
    CN_CHECK(result_is(VAL_DEC_SUB, &limb_high, &limb_low, "999999999999999999.999999999999999999"));
    val_ref text = lit("'1'");
    static uint8_t out[64];
    struct test_sink sink = test_sink_of(out, sizeof out);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_ADD, &text, &half, 0, 0, &sink.sink) == CN_ERR_TYPE);
    CN_CHECK(val_dec_text(&text, &sink.sink) == CN_ERR_TYPE);
    // Text outside the grammar.
    static const char *const bad[] = {"",   "+",   ".",    "e5",  "1e",  "1e+",  "1.2.3", "1x",
                                      " 1", "--1", "1e5.", "1E-", ".e1", "0x10", "1e1e1", "1_0"};
    uint32_t len = 0;
    for (uint32_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CN_CHECK(parse(bad[i], out, sizeof out, &len) == CN_ERR_ARGUMENT);
    // Scales at and past +-(2^63 - 1).
    static const struct {
        const char *text;
        cn_status status;
    } scales[] = {
        {"1e-9223372036854775807", CN_OK},
        {"1e-9223372036854775808", CN_ERR_ARGUMENT},
        {"0.1e-9223372036854775806", CN_OK},
        {"0.1e-9223372036854775807", CN_ERR_ARGUMENT},
        {"1e9223372036854775807", CN_OK},
        {"1e9223372036854775808", CN_ERR_ARGUMENT},
        {"1.5e9223372036854775808", CN_OK},
        {"10.5e99999999999999999999", CN_ERR_ARGUMENT},
        {"0.1e-18446744073709551615", CN_ERR_ARGUMENT},
    };
    for (uint32_t i = 0; i < sizeof scales / sizeof scales[0]; i++)
        CN_CHECK(parse(scales[i].text, out, sizeof out, &len) == scales[i].status);
    // Products and sums whose scale or length leaves the range.
    static uint8_t tiny_bytes[64];
    static uint8_t huge_bytes[64];
    CN_CHECK(parse("1e-9223372036854775807", tiny_bytes, sizeof tiny_bytes, &len) == CN_OK);
    val_ref tiny = decode(tiny_bytes, len);
    CN_CHECK(parse("1e9223372036854775807", huge_bytes, sizeof huge_bytes, &len) == CN_OK);
    val_ref huge = decode(huge_bytes, len);
    sink = test_sink_of(out, sizeof out);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_MUL, &tiny, &half, 0, 0, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_MUL, &tiny, &huge, 0, 0, &sink.sink) == CN_OK);
    val_ref ten = lit("d1e1");
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_MUL, &huge, &ten, 0, 0, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_ADD, &tiny, &huge, 0, 0, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_ADD, &tiny, &half, 0, 0, &sink.sink) == CN_ERR_ARGUMENT);
    division_checks(failed);
}

/* "0." followed by 2,147,483,647 zeros followed by "1", constructed as it is read. */
enum : uint64_t { ZEROS = 2147483647, LONG_TEXT = ZEROS + 3 };

static cn_status long_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    CN_ASSERT(off <= src->len);
    uint64_t rest = src->len - off;
    *n = (uint32_t)(rest < cap ? rest : cap);
    for (uint32_t i = 0; i < *n; i++) {
        uint64_t pos = off + i;
        dst[i] = pos == 0 ? '0' : pos == 1 ? '.' : pos == LONG_TEXT - 1 ? '1' : '0';
    }
    return CN_OK;
}

static cn_status refusing_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    (void)sink;
    (void)bytes;
    (void)n;
    return CN_ERR_MEMORY_LIMIT;
}

struct counting_sink {
    struct val_sink sink;
    uint64_t len;
    uint8_t first[4];
    uint8_t last;
};

static cn_status count_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct counting_sink *out = (struct counting_sink *)(void *)sink;
    for (uint32_t i = 0; i < n && out->len + i < sizeof out->first; i++) out->first[out->len + i] = bytes[i];
    out->len += n;
    if (n > 0) out->last = bytes[n - 1];
    return CN_OK;
}

CN_TEST(u_val_decimal_scale_past_2_32)
{
    static uint8_t bytes[64];
    static uint8_t same_bytes[64];
    struct base_src src = {LONG_TEXT, long_read, nullptr};
    struct test_sink sink = test_sink_of(bytes, sizeof bytes);
    CN_CHECK(val_dec_parse(&src, &sink.sink) == CN_OK);
    val_ref tiny = decode(bytes, sink.len);
    CN_CHECK(tiny.tag == FMT_TAG_DECIMAL && scale_of(&tiny) == 2147483648);
    uint32_t len = 0;
    CN_CHECK(parse("1e-2147483648", same_bytes, sizeof same_bytes, &len) == CN_OK);
    val_ref same = decode(same_bytes, len);
    int8_t tri = 0;
    int8_t ord = 0;
    uint8_t rel = 0;
    CN_CHECK(val_equal(&tiny, &same, VAL_CMP_CYPHER, &ctx, &tri) == CN_OK && tri == 1);
    val_ref zero = lit("0");
    val_ref smallest_float = lit("4.9e-324");
    CN_CHECK(val_compare(&tiny, &zero, VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_OK && ord == 1 && rel == VAL_REL_GT);
    CN_CHECK(val_compare(&tiny, &smallest_float, VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_OK && ord == -1);
    // The text runs past 2^31 characters without being held.
    struct counting_sink counter = {{count_write}, 0, {0}, 0};
    CN_CHECK(val_dec_text(&tiny, &counter.sink) == CN_OK);
    CN_CHECK(counter.len == LONG_TEXT && memcmp(counter.first, "0.00", 4) == 0 && counter.last == '1');
    // A scale of 2^63 is refused.
    CN_CHECK(parse("1e-9223372036854775808", bytes, sizeof bytes, &len) == CN_ERR_ARGUMENT);
    // A sum 2^32 limbs long stops on a sink error; under b_val at once, as nothing runs over the gap before the first
    // write.
    CN_CHECK(parse("1e-38654705000", bytes, sizeof bytes, &len) == CN_OK);
    val_ref far = decode(bytes, len);
    val_ref one = lit("1");
    struct val_sink refusing = {refusing_write};
    clock_t start = clock();
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_ADD, &one, &far, 0, 0, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_dec_eval(nullptr, VAL_DEC_SUB, &far, &one, 0, 0, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(val_dec_text(&far, &refusing) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(!cn_test_timed() || clock() - start < CLOCKS_PER_SEC);
}
