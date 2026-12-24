/* Float text to bits and bits to text, against Python's correctly rounded conversions. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "val_lit.h"

#include "float_cases.inc"

static const struct {
    const char *text;
    uint64_t bits;
    cn_status status;
} parse_cases[] = {FLOAT_PARSE_CASES};

static const struct {
    uint64_t bits;
    const char *text;
} print_cases[] = {FLOAT_PRINT_CASES};

static cn_status parse(const char *text, uint64_t *bits)
{
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    double value = 0;
    cn_status status = val_float_parse(&src, &value);
    memcpy(bits, &value, sizeof *bits);
    return status;
}

static bool prints(uint64_t bits, const char *want)
{
    static char text[64];
    double value = 0;
    memcpy(&value, &bits, sizeof value);
    struct test_sink sink = test_sink_of((uint8_t *)text, sizeof text - 1);
    if (val_float_text(value, &sink.sink) != CN_OK) return false;
    text[sink.len] = 0;
    if (strcmp(text, want) != 0) printf("  %016llx: got %s, want %s\n", (unsigned long long)bits, text, want);
    return strcmp(text, want) == 0;
}

/* "0." then 10^6 zeros then "1e1000000": one tenth, read in pieces. */
static cn_status long_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    static const char tail[] = "1e1000000";
    *n = 0;
    for (; *n < cap && off < src->len; off++, (*n)++) {
        uint64_t tail_at = src->len - (sizeof tail - 1);
        dst[*n] = off == 0 ? '0' : off == 1 ? '.' : off < tail_at ? '0' : (uint8_t)tail[off - tail_at];
    }
    return CN_OK;
}

CN_TEST(u_val_float_text)
{
    for (uint32_t i = 0; i < sizeof parse_cases / sizeof parse_cases[0]; i++) {
        uint64_t bits = 0;
        cn_status status = parse(parse_cases[i].text, &bits);
        if (status != parse_cases[i].status || bits != parse_cases[i].bits)
            printf("  %.60s: got %016llx\n", parse_cases[i].text, (unsigned long long)bits);
        CN_CHECK(status == parse_cases[i].status && bits == parse_cases[i].bits);
    }
    for (uint32_t i = 0; i < sizeof print_cases / sizeof print_cases[0]; i++)
        CN_CHECK(prints(print_cases[i].bits, print_cases[i].text));
    // Every printed text reads back to its bits.
    for (uint32_t i = 0; i < sizeof print_cases / sizeof print_cases[0]; i++) {
        uint64_t bits = 0;
        uint64_t want = print_cases[i].bits;
        bool nan = (want >> 52 & 0x7FF) == 0x7FF && (want & ((1ull << 52) - 1)) != 0;
        CN_CHECK(parse(print_cases[i].text, &bits) == CN_OK &&
                 (nan ? bits >> 52 == 0x7FF && bits << 12 != 0 : bits == want));
    }
    // The special words, and text outside the grammar.
    static const char *const words[] = {"NaN", "INF", "+INF", "-INF", "Infinity", "-Infinity"};
    static const uint64_t word_bits[] = {0x7FF8000000000000ull, 0x7FF0000000000000ull, 0x7FF0000000000000ull,
                                         0xFFF0000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull};
    for (uint32_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        uint64_t bits = 0;
        CN_CHECK(parse(words[i], &bits) == CN_OK && bits == word_bits[i]);
    }
    static const char *const bad[] = {"",     "+",    ".",   "e5",  "1e",  "1e+",      "1.2.3", "1x",  " 1",    "--1",
                                      "1e5.", "-NaN", "nan", "inf", "Inf", "INFINITY", "0x10",  "1_0", "1e1e1", "NaN1"};
    for (uint32_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        uint64_t bits = 0;
        CN_CHECK(parse(bad[i], &bits) == CN_ERR_ARGUMENT);
    }
    // Halfway between 1 and the next double: a 1 past the 800th digit rounds up even with zeros after it.
    static char halfway[1000] = "1.00000000000000011102230246251565404236316680908203125";
    size_t halfway_len = strlen(halfway);
    memset(halfway + halfway_len, '0', 900 - halfway_len);
    uint64_t tie = 0;
    CN_CHECK(parse(halfway, &tie) == CN_OK && tie == 0x3FF0000000000000ull);
    memcpy(halfway + 900, "10", 3);
    CN_CHECK(parse(halfway, &tie) == CN_OK && tie == 0x3FF0000000000001ull);
    // A text of a million digits is read in pieces, and huge exponents saturate.
    struct base_src source = {.len = 2 + 1000000 + 9, .read_at = long_read};
    double value = 0;
    CN_CHECK(val_float_parse(&source, &value) == CN_OK && value == 0.1);
    uint64_t bits = 0;
    CN_CHECK(parse("1e99999999999999999999999999", &bits) == CN_ERR_ARGUMENT && bits == 0x7FF0000000000000ull);
    CN_CHECK(parse("-1e-99999999999999999999999999", &bits) == CN_OK && bits == 0x8000000000000000ull);
    CN_CHECK(parse("0.0000000000000000000000000000000000000000001e99999999999999999999", &bits) == CN_ERR_ARGUMENT);
}
