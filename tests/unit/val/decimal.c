/* Decimal parse, text, sum, difference, product and order against Python's decimal; scales past 2^32. */
#include <stdio.h>
#include <string.h>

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

typedef cn_status operation(const val_ref *, const val_ref *, struct val_sink *);

static bool result_is(operation *operate, const val_ref *first, const val_ref *second, const char *want)
{
    static uint8_t bytes[LIT_BYTES];
    struct test_sink sink = test_sink_of(bytes, sizeof bytes);
    if (operate(first, second, &sink.sink) != CN_OK) return false;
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
        CN_CHECK(result_is(val_dec_add, &first, &second, test_case->sum));
        CN_CHECK(result_is(val_dec_sub, &first, &second, test_case->difference));
        CN_CHECK(result_is(val_dec_mul, &first, &second, test_case->product));
        int8_t ord = 0;
        int8_t tri = 0;
        uint8_t rel = 0;
        CN_CHECK(val_compare(&first, &second, VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_OK && ord == test_case->order);
        CN_CHECK(val_equal(&first, &second, VAL_CMP_CYPHER, &ctx, &tri) == CN_OK && tri == (test_case->order == 0));
    }
    // Integers mix with decimals, the int64 ends included.
    val_ref low = lit("-9223372036854775808");
    val_ref half = lit("d0.5");
    CN_CHECK(text_is(&low, "-9223372036854775808"));
    CN_CHECK(result_is(val_dec_add, &low, &half, "-9223372036854775807.5"));
    CN_CHECK(result_is(val_dec_mul, &low, &low, "85070591730234615865843651857942052864"));
    CN_CHECK(result_is(val_dec_sub, &half, &half, "0.0"));
    val_ref nines = lit("d0.999999999");
    val_ref tick = lit("d0.000000001");
    val_ref billion_less = lit("999999999");
    val_ref one = lit("1");
    CN_CHECK(result_is(val_dec_add, &nines, &tick, "1.000000000"));
    CN_CHECK(result_is(val_dec_add, &billion_less, &one, "1000000000"));
    CN_CHECK(result_is(val_dec_sub, &tick, &nines, "-0.999999998"));
    val_ref text = lit("'1'");
    static uint8_t out[64];
    struct test_sink sink = test_sink_of(out, sizeof out);
    CN_CHECK(val_dec_add(&text, &half, &sink.sink) == CN_ERR_TYPE);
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
    CN_CHECK(val_dec_mul(&tiny, &half, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_dec_mul(&tiny, &huge, &sink.sink) == CN_OK);
    val_ref ten = lit("d1e1");
    CN_CHECK(val_dec_mul(&huge, &ten, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_dec_add(&tiny, &huge, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_dec_add(&tiny, &half, &sink.sink) == CN_ERR_ARGUMENT);
}

/* "0." then 2,147,483,647 zeros then "1", made as it is read. */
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
}
