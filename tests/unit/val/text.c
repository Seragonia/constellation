/* Scalars as plain and JSON text, decimal digits, and temporal text read back. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "val_lit.h"

static bool text_is(const val_ref *value, uint8_t style, const char *want)
{
    static uint8_t got[LIT_BYTES];
    struct test_sink sink = test_sink_of(got, sizeof got);
    cn_status status = val_text(value, style, &sink.sink);
    bool ok = status == CN_OK && sink.len == strlen(want) && memcmp(got, want, sink.len) == 0;
    if (!ok) printf("  style %u: %d '%.*s', want '%s'\n", style, (int)status, (int)sink.len, (const char *)got, want);
    return ok;
}

/* A decimal of one limb with any scale, which no literal reaches. */
static val_ref decimal_of(uint8_t *bytes, bool negative, int64_t scale, uint32_t limb)
{
    uint8_t encoded[] = {FMT_TAG_DECIMAL, negative, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
    for (uint32_t i = 0; i < 8; i++) encoded[2 + i] = (uint8_t)((uint64_t)scale >> (8 * i));
    for (uint32_t i = 0; i < 4; i++) encoded[11 + i] = (uint8_t)(limb >> (8 * i));
    memcpy(bytes, encoded, sizeof encoded);
    base_cursor cur = {bytes, bytes + sizeof encoded};
    val_ref out;
    bool ok = val_decode(&cur, &out);
    CN_ASSERT(ok);
    return out;
}

static val_ref zoned(const char *zone, int64_t utc, int32_t offset)
{
    uint16_t id = 0;
    bool found = val_tz_find(val_tz_table(), (cn_slice){(const uint8_t *)zone, strlen(zone)}, &id);
    CN_ASSERT(found);
    char text[96];
    snprintf(text, sizeof text, "dt(%lld,0,%d,%u)", (long long)utc, offset, id);
    return lit(text);
}

CN_TEST(u_val_text)
{
    static const struct {
        const char *value;
        const char *plain;
        const char *json;
    } cases[] = {
        {"null", "null", "null"},
        {"unbound", "null", "null"},
        {"true", "true", "true"},
        {"false", "false", "false"},
        {"-3", "-3", "-3"},
        {"-9223372036854775808", "-9223372036854775808", "-9223372036854775808"},
        {"1.5", "1.5", "1.5"},
        {"-0.0", "-0.0", "-0.0"},
        {"10000000.0", "1.0E7", "1.0E7"},
        {"NaN", "NaN", "\"NaN\""},
        {"Inf", "Infinity", "\"Infinity\""},
        {"-Inf", "-Infinity", "\"-Infinity\""},
        {"d1.50", "1.50", "1.50"},
        {"d-2.5", "-2.5", "-2.5"},
        {"d0", "0", "0"},
        {"d0.000001", "0.000001", "0.000001"},
        {"d0.0000001", "1E-7", "1E-7"},
        {"d0.00000012", "1.2E-7", "1.2E-7"},
        {"d1e3", "1E+3", "1E+3"},
        {"d-12.5e3", "-1.25E+4", "-1.25E+4"},
        {"'a\"b\\c'", "a\"b\\c", "\"a\\\"b\\\\c\""},
        {"'a\\0b'", "a\0b", "\"a\\u0000b\""},
        {"''", "", "\"\""},
        {"i'x'", "x", "\"x\""},
        {"b'\\0a'", "0061", "\"0061\""},
        {"b''", "", "\"\""},
        {"U(1,2)", "01000000-0000-0000-0200-000000000000", "\"01000000-0000-0000-0200-000000000000\""},
        {"bn(3)", "_:b3", "\"_:b3\""},
        {"L('a\"',5,'en',1)", "a\"", "\"a\\\"\""},
        {"date(0)", "1970-01-01", "\"1970-01-01\""},
        {"date(-1)", "1969-12-31", "\"1969-12-31\""},
        {"date(-719529)", "-0001-12-31", "\"-0001-12-31\""},
        {"date(2932897)", "+10000-01-01", "\"+10000-01-01\""},
        {"lt(5)", "00:00:00.000000005", "\"00:00:00.000000005\""},
        {"lt(45296120000000)", "12:34:56.12", "\"12:34:56.12\""},
        {"t(0,3600)", "00:00:00+01:00", "\"00:00:00+01:00\""},
        {"t(0,-30)", "00:00:00-00:00:30", "\"00:00:00-00:00:30\""},
        {"t(0,0)", "00:00:00Z", "\"00:00:00Z\""},
        {"ldt(-1,5)", "1969-12-31T23:59:59.000000005", "\"1969-12-31T23:59:59.000000005\""},
        {"dt(0,0,0)", "1970-01-01T00:00:00Z", "\"1970-01-01T00:00:00Z\""},
        {"dt(0,500000000,-3600)", "1969-12-31T23:00:00.5-01:00", "\"1969-12-31T23:00:00.5-01:00\""},
        {"dur(0,0,0,0)", "PT0S", "\"PT0S\""},
        {"dur(14,0,0,0)", "P1Y2M", "\"P1Y2M\""},
        {"dur(-13,0,0,0)", "P-1Y-1M", "\"P-1Y-1M\""},
        {"dur(0,1,0,0)", "P1D", "\"P1D\""},
        {"dur(1,2,3,4)", "P1M2DT3.000000004S", "\"P1M2DT3.000000004S\""},
        {"dur(0,0,3661,0)", "PT1H1M1S", "\"PT1H1M1S\""},
        {"dur(0,0,3600,0)", "PT1H", "\"PT1H\""},
        {"dur(0,0,-1,500000000)", "PT-0.5S", "\"PT-0.5S\""},
        {"dur(0,0,-3661,0)", "PT-1H-1M-1S", "\"PT-1H-1M-1S\""},
    };
    static uint8_t bytes[64];
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        val_ref value = lit(cases[i].value);
        size_t plain_len = strlen(cases[i].plain) + (strcmp(cases[i].value, "'a\\0b'") == 0 ? 2 : 0);
        static uint8_t got[LIT_BYTES];
        struct test_sink sink = test_sink_of(got, sizeof got);
        CN_CHECK(val_text(&value, VAL_TEXT_PLAIN, &sink.sink) == CN_OK && sink.len == plain_len &&
                 memcmp(got, cases[i].plain, plain_len) == 0);
        CN_CHECK(text_is(&value, VAL_TEXT_JSON, cases[i].json));
    }
    // Every control character is escaped in JSON, and nothing above them is.
    val_ref controls = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"\x1F\x20\x7F", 3}};
    CN_CHECK(text_is(&controls, VAL_TEXT_JSON, "\"\\u001f \x7F\""));
    // Scales near the ends: the adjusted exponent passes 64 bits.
    val_ref tiny = decimal_of(bytes, false, INT64_C(1) << 62, 5);
    val_ref huge = decimal_of(bytes + 16, true, -(INT64_C(1) << 62), 123);
    val_ref top = decimal_of(bytes + 32, false, -INT64_MAX, 12);
    CN_CHECK(text_is(&tiny, VAL_TEXT_PLAIN, "5E-4611686018427387904"));
    CN_CHECK(text_is(&huge, VAL_TEXT_JSON, "-1.23E+4611686018427387906"));
    CN_CHECK(text_is(&top, VAL_TEXT_PLAIN, "1.2E+9223372036854775808"));
    // A named zone is written after the offset that it has at that instant.
    val_ref paris = zoned("Europe/Paris", 0, 3600);
    CN_CHECK(text_is(&paris, VAL_TEXT_PLAIN, "1970-01-01T01:00:00+01:00[Europe/Paris]"));
    CN_CHECK(text_is(&paris, VAL_TEXT_JSON, "\"1970-01-01T01:00:00+01:00[Europe/Paris]\""));
    // Values that are not scalars, a large value, a bad style, and a full sink.
    static const char *const refused[] = {"[1]", "{a: 1}", "N(1,1)", "R(1,1,7,2,0)", "P(N(1,1))"};
    static uint8_t got[8];
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        val_ref value = lit(refused[i]);
        struct test_sink sink = test_sink_of(got, sizeof got);
        CN_CHECK(val_text(&value, VAL_TEXT_PLAIN, &sink.sink) == CN_ERR_TYPE && sink.len == 0);
    }
    val_ref large = {.tag = FMT_TAG_LOB_REF};
    val_ref one = lit("1");
    val_ref when = lit("date(0)");
    struct test_sink sink = test_sink_of(got, sizeof got);
    CN_CHECK(val_text(&large, VAL_TEXT_JSON, &sink.sink) == CN_ERR_UNSUPPORTED);
    CN_CHECK(val_text(&one, 0, &sink.sink) == CN_ERR_ARGUMENT && val_text(&one, 3, &sink.sink) == CN_ERR_ARGUMENT);
    sink = test_sink_of(got, 4);
    CN_CHECK(val_text(&when, VAL_TEXT_JSON, &sink.sink) != CN_OK);
}

static bool digits_are(const char *text, bool negative, int64_t scale, const char *want)
{
    static uint8_t got[64];
    val_ref value = lit(text);
    struct test_sink sink = test_sink_of(got, sizeof got);
    bool got_negative = true;
    int64_t got_scale = 1;
    cn_status status = val_dec_digits(&value, &got_negative, &got_scale, &sink.sink);
    return status == CN_OK && got_negative == negative && got_scale == scale && sink.len == strlen(want) &&
           memcmp(got, want, sink.len) == 0;
}

CN_TEST(u_val_dec_digits)
{
    CN_CHECK(digits_are("d-12.30", true, 2, "1230"));
    CN_CHECK(digits_are("d0.00", false, 2, "0"));
    CN_CHECK(digits_are("d1e3", false, -3, "1"));
    CN_CHECK(digits_are("d1234567890123", false, 0, "1234567890123"));
    CN_CHECK(digits_are("-5", true, 0, "5"));
    CN_CHECK(digits_are("-9223372036854775808", true, 0, "9223372036854775808"));
    static uint8_t got[8];
    struct test_sink sink = test_sink_of(got, sizeof got);
    val_ref number = lit("1.5");
    val_ref large = {.tag = FMT_TAG_LOB_REF};
    bool negative = true;
    int64_t scale = 1;
    CN_CHECK(val_dec_digits(&number, &negative, &scale, &sink.sink) == CN_ERR_TYPE && !negative && scale == 0);
    CN_CHECK(val_dec_digits(&large, &negative, &scale, &sink.sink) == CN_ERR_UNSUPPORTED);
    val_ref long_digits = lit("d1234567890123");
    sink = test_sink_of(got, sizeof got);
    CN_CHECK(val_dec_digits(&long_digits, &negative, &scale, &sink.sink) != CN_OK);
}

/* text read as tag gives the encoding of want. */
static bool parses_to(uint8_t tag, const char *text, const val_ref *want)
{
    static uint8_t got[64];
    static uint8_t expected[64];
    struct test_sink sink = test_sink_of(got, sizeof got);
    struct test_sink wanted = test_sink_of(expected, sizeof expected);
    cn_status status = val_temporal_parse(tag, (cn_slice){(const uint8_t *)text, strlen(text)}, &sink.sink);
    bool ok = status == CN_OK && val_encode(want, &wanted.sink) == CN_OK && sink.len == wanted.len &&
              memcmp(got, expected, sink.len) == 0;
    if (!ok) printf("  %s: %d\n", text, (int)status);
    return ok;
}

static cn_status parse_status(uint8_t tag, const char *text)
{
    static uint8_t got[64];
    struct test_sink sink = test_sink_of(got, sizeof got);
    return val_temporal_parse(tag, (cn_slice){(const uint8_t *)text, strlen(text)}, &sink.sink);
}

CN_TEST(u_val_temporal_parse)
{
    // Every temporal text that val_text prints reads back to its value.
    static const char *const values[] = {
        "date(0)",
        "date(-1)",
        "date(-719529)",
        "date(2932897)",
        "lt(5)",
        "lt(0)",
        "lt(86399999999999)",
        "t(0,3600)",
        "t(0,-30)",
        "t(1,64800)",
        "ldt(-1,5)",
        "dt(0,0,0)",
        "dt(0,500000000,-3600)",
        "dur(0,0,0,0)",
        "dur(14,0,0,0)",
        "dur(-13,0,0,0)",
        "dur(1,2,3,4)",
        "dur(0,0,3661,0)",
        "dur(0,0,-1,500000000)",
        "dur(0,0,-3661,0)",
        "dur(0,-7,0,999999999)",
    };
    static uint8_t text[LIT_BYTES];
    for (uint32_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        val_ref value = lit(values[i]);
        struct test_sink sink = test_sink_of(text, sizeof text);
        CN_CHECK(val_text(&value, VAL_TEXT_PLAIN, &sink.sink) == CN_OK);
        text[sink.len] = 0;
        CN_CHECK(parses_to(value.tag, (const char *)text, &value));
    }
    val_ref paris = zoned("Europe/Paris", 0, 3600);
    val_ref summer = zoned("Europe/Paris", 331171200, 7200);
    CN_CHECK(parses_to(FMT_TAG_DATETIME, "1970-01-01T01:00:00+01:00[Europe/Paris]", &paris));
    CN_CHECK(parses_to(FMT_TAG_DATETIME, "1980-06-30T02:00:00+02:00[Europe/Paris]", &summer));
    // A zone with no offset takes the zone's: the earlier offset in an overlap, the time past a gap.
    val_ref after_gap = zoned("Europe/Paris", 1711848600, 7200);
    val_ref overlap = zoned("Europe/Paris", 1729989000, 7200);
    CN_CHECK(parses_to(FMT_TAG_DATETIME, "1980-06-30T02:00:00[Europe/Paris]", &summer));
    CN_CHECK(parses_to(FMT_TAG_DATETIME, "2024-03-31T02:30:00[Europe/Paris]", &after_gap));
    CN_CHECK(parses_to(FMT_TAG_DATETIME, "2024-10-27T02:30:00[Europe/Paris]", &overlap));
    // Other spellings of the same values.
    val_ref noon = lit("lt(45000000000000)");
    val_ref two_hours = lit("dur(0,0,7200,0)");
    val_ref half = lit("dur(0,0,1,500000000)");
    CN_CHECK(parses_to(FMT_TAG_LOCAL_TIME, "12:30", &noon) && parses_to(FMT_TAG_LOCAL_TIME, "12:30:00.000", &noon));
    CN_CHECK(parses_to(FMT_TAG_DURATION, "PT120M", &two_hours) && parses_to(FMT_TAG_DURATION, "PT1.5S", &half));
    val_ref hour = lit("dur(0,0,3600,0)");
    CN_CHECK(parses_to(FMT_TAG_DURATION, "PT1H60M-3600S", &hour));
    // Texts that are not one of the forms, or are out of range.
    static const struct {
        uint8_t tag;
        const char *text;
    } refused[] = {
        {FMT_TAG_DATE, "2015-02-29"},
        {FMT_TAG_DATE, "2016-13-01"},
        {FMT_TAG_DATE, "2016-00-01"},
        {FMT_TAG_DATE, "2016-01-00"},
        {FMT_TAG_DATE, "10000-01-01"},
        {FMT_TAG_DATE, "+1000000000-01-01"},
        {FMT_TAG_DATE, "2016-1-01"},
        {FMT_TAG_DATE, "2016-01-01 "},
        {FMT_TAG_DATE, ""},
        {FMT_TAG_LOCAL_TIME, "24:00:00"},
        {FMT_TAG_LOCAL_TIME, "12:60"},
        {FMT_TAG_LOCAL_TIME, "12:00:60"},
        {FMT_TAG_LOCAL_TIME, "12:00:00."},
        {FMT_TAG_LOCAL_TIME, "12:00:00.0000000001"},
        {FMT_TAG_LOCAL_TIME, "12"},
        {FMT_TAG_TIME, "12:00"},
        {FMT_TAG_TIME, "12:00+19:00"},
        {FMT_TAG_TIME, "12:00+01:60"},
        {FMT_TAG_TIME, "12:00+0100"},
        {FMT_TAG_LOCAL_DATETIME, "2016-01-01T24:00"},
        {FMT_TAG_LOCAL_DATETIME, "2016-01-01 12:00"},
        {FMT_TAG_LOCAL_DATETIME, "2016-01-01T12:00Z"},
        {FMT_TAG_DATETIME, "2016-01-01T12:00"},
        {FMT_TAG_DATETIME, "1970-01-01T01:00:00+02:00[Europe/Paris]"},
        {FMT_TAG_DATETIME, "1970-01-01T01:00:00+01:00[Nowhere/City]"},
        {FMT_TAG_DATETIME, "1970-01-01T01:00:00+01:00[Europe/Paris"},
        {FMT_TAG_DATETIME, "1970-01-01T01:00:00[Nowhere/City]"},
        {FMT_TAG_DATETIME, "1970-01-01T01:00:00[Europe/Paris"},
        {FMT_TAG_DATETIME, "1970-01-01T01:00:00[]"},
        {FMT_TAG_DURATION, "P"},
        {FMT_TAG_DURATION, "PT"},
        {FMT_TAG_DURATION, "P1H"},
        {FMT_TAG_DURATION, "PT1D"},
        {FMT_TAG_DURATION, "P1.5Y"},
        {FMT_TAG_DURATION, "P1M1Y"},
        {FMT_TAG_DURATION, "P1Y1Y"},
        {FMT_TAG_DURATION, "P1DT"},
        {FMT_TAG_DURATION, "1D"},
        {FMT_TAG_DURATION, "P999999999999999999Y"},
        {FMT_TAG_DURATION, "PT999999999999999999H"},
    };
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        cn_status status = parse_status(refused[i].tag, refused[i].text);
        if (status != CN_ERR_ARGUMENT) printf("  %s: %d\n", refused[i].text, (int)status);
        CN_CHECK(status == CN_ERR_ARGUMENT);
    }
    CN_CHECK(parse_status(FMT_TAG_INTEGER, "1") == CN_ERR_TYPE && parse_status(FMT_TAG_STRING, "x") == CN_ERR_TYPE);
}
