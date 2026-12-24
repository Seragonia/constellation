/* io_json: the check of JSON text (accepted and refused, in memory and in a temp stream), the values that it reads into
 * builders and scalars, the members of an object, and the string decoder at several piece sizes. */
#include <stdlib.h>
#include <string.h>

#include "io_json.h"
#include "io_test.h"

#define EXPECT(cond)                                                                                                   \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("  %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                        \
            *failed = 1;                                                                                               \
        }                                                                                                              \
    } while (0)

/* An accepted text and where its value ends (0: the whole text). */
struct accept {
    const char *text;
    uint64_t end;
};

/* A refused text, its offending byte and the reason (UINT64_MAX and nullptr: not checked). */
struct refuse {
    const char *text;
    uint64_t pos;
    const char *reason;
};

static const struct accept accepted[] = {
    {"null", 0},
    {"true", 0},
    {"false", 0},
    {"0", 0},
    {"-0", 0},
    {"1", 0},
    {"-1", 0},
    {"9223372036854775807", 0},
    {"-9223372036854775808", 0},
    {"1.5", 0},
    {"-2.25", 0},
    {"1e5", 0},
    {"1E+2", 0},
    {"0.5e-3", 0},
    {"1e-0", 0},
    {"123.456e+7", 0},
    {"0e0", 0},
    {"-0.0", 0},
    {"\"\"", 0},
    {"\"abc\"", 0},
    {"\"a\\\"b\"", 0},
    {"\"\\\\\"", 0},
    {"\"\\/\"", 0},
    {"\"\\b\\f\\n\\r\\t\"", 0},
    {"\"\\u0041\"", 0},
    {"\"\\u00e9\"", 0},
    {"\"\\ud83d\\ude00\"", 0},
    {"\"\\ud800\\udc00\"", 0},
    {"\"h\xc3\xa9\"", 0},
    {"\"\xe2\x82\xac\"", 0},
    {"\"\xf0\x9f\x98\x80\"", 0},
    {"\"\x7f\"", 0},
    {"[]", 0},
    {"{}", 0},
    {"[ ]", 0},
    {"{ }", 0},
    {"[1,2,3]", 0},
    {"[1, \"a\", null, true, false, {}, []]", 0},
    {"{\"a\":1,\"b\":[2,3]}", 0},
    {"{\"b\":1,\"a\":2}", 0},
    {"[1]", 0},
    {"[1 ,2]", 0},
    {"[[[[]]]]", 0},
    {"{\"x\":{\"y\":{\"z\":null}}}", 0},
    {"[0.0,-0.0]", 0},
    {"{\"\":1}", 0},
    {"{\"a\":1,\"ab\":2,\"b\":3}", 0},
    {"1 2", 1},
    {"[1]]", 3},
    {"true]", 4},
    {"\"a\"b", 3},
    {"1.5.5", 3},
    {"null,", 4},
};

static const struct refuse refused[] = {
    {"[1,]", 3, "not a JSON value"},
    {"{\"a\":1,}", 7, "object key expected"},
    {"{\"a\" 1}", 5, "':' expected after an object key"},
    {"{1:2}", 1, "object key expected"},
    {"tru", 3, "not a JSON value"},
    {"nul", 3, "not a JSON value"},
    {"\"\\x\"", 2, "bad escape"},
    {"\"\\u12\"", 5, "bad \\u escape"},
    {"01", 1, "leading zero in a number"},
    {"[01]", 2, "leading zero in a number"},
    {"1.", 2, "digit expected after the point"},
    {".5", 0, "not a JSON value"},
    {"+1", 0, "not a JSON value"},
    {"--1", 1, "digit expected in a number"},
    {"[-]", 2, "digit expected in a number"},
    {"1e", 2, "digit expected in the exponent"},
    {"NaN", 0, "not a JSON value"},
    {"Infinity", 0, "not a JSON value"},
    {"[1 2]", 3, "',' or ']' expected"},
    {"[1.5.5]", 4, "',' or ']' expected"},
    {"[truefalse]", 5, "',' or ']' expected"},
    {"{\"a\":1 \"b\":2}", 7, "',' or '}' expected"},
    {"[\"a\" \"b\"]", 5, "',' or ']' expected"},
    {"{\"a\":1,\"b\":2 ,}", 14, "object key expected"},
    {"{\"a\":1,\"a\":2}", 7, "repeated key"},
    {"{\"a\":1,\"\\u0061\":2}", 7, "repeated key"},
    {"{\"\\u00e9\":1,\"\xc3\xa9\":2}", 12, "repeated key"},
    {"{\"\\ud83d\\ude00\":1,\"\xf0\x9f\x98\x80\":2}", UINT64_MAX, "repeated key"},
    {"\"\\ud800\"", 1, "lone surrogate"},
    {"\"\\udc00\"", 1, "lone surrogate"},
    {"\"\\ud800\\u0041\"", 1, "lone surrogate"},
    {"\"\\ud83d\\ud83d\"", 1, "lone surrogate"},
    {"[\"\\ud800\"]", 2, "lone surrogate"},
    {"\"a\x01\"", 2, "control character in a string"},
    {"\"\xff\"", 1, "invalid UTF-8"},
    {"\"\xc0\xaf\"", 1, "invalid UTF-8"},
    {"\"\xed\xa0\x80\"", 1, "invalid UTF-8"},
    {"\"\xe2\x82\"", 1, "invalid UTF-8"},
    {"\"abc", 4, "string not closed"},
    {"\"\\", 2, "string not closed"},
    {"[", 1, "not a JSON value"},
    {"{", 1, "object key expected"},
    {"", 0, "not a JSON value"},
    {"[\"a\"", 4, "',' or ']' expected"},
    {"[1,2", 4, "',' or ']' expected"},
    {"{\"a\":", 5, "not a JSON value"},
    {"{\"a\"", 4, "':' expected after an object key"},
    {"{\"a\":1", 6, "',' or '}' expected"},
    {"[1", 2, "',' or ']' expected"},
    {"1e400", 0, "number out of range"},
    {"{\"a\":[1,-2.5e999]}", 8, "number out of range"},
};

static uint8_t g_scratch[IO_JSON_SCRATCH];

/* A line over text, in memory or in a sealed temp stream that the caller drops. */
static bool stream_line(struct io_test *test, const char *text, struct tmp_stream *stream, struct io_nt_line *line)
{
    const uint64_t n = strlen(text);
    if (tmp_stream_create(&test->base.ctx, TMP_REWINDABLE, stream) != CN_OK) return false;
    if (n > 0 && tmp_stream_append(stream, (cn_slice){(const uint8_t *)text, n}) != CN_OK) return false;
    if (tmp_stream_seal(stream) != CN_OK) return false;
    *line = (struct io_nt_line){.stream = stream, .len = n};
    return true;
}

static void expect_accept(struct io_json_work *w, struct io_nt_line *line, uint64_t want_end, const char *text,
                          int *failed)
{
    uint64_t end = 0, err = 0;
    uint8_t kind = 0;
    const char *reason = nullptr;
    cn_status status = io_json_check(line, w, 0, &end, &kind, &err, &reason);
    if (status != CN_OK || end != want_end) {
        printf("  accept %s: status %d end %llu want %llu\n", text, (int)status, (unsigned long long)end,
               (unsigned long long)want_end);
        *failed = 1;
    }
}

static void expect_refuse(struct io_json_work *w, struct io_nt_line *line, const struct refuse *want, int *failed)
{
    uint64_t end = 0, err = UINT64_MAX;
    uint8_t kind = 0;
    const char *reason = nullptr;
    cn_status status = io_json_check(line, w, 0, &end, &kind, &err, &reason);
    bool ok = status == CN_ERR_IMPORT_CORRUPT;
    if (want->pos != UINT64_MAX) ok = ok && err == want->pos;
    if (want->reason != nullptr) ok = ok && reason != nullptr && strcmp(reason, want->reason) == 0;
    if (!ok) {
        printf("  refuse %s: status %d pos %llu reason %s\n", want->text, (int)status, (unsigned long long)err,
               reason != nullptr ? reason : "(none)");
        *failed = 1;
    }
}

static void check_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct io_json_work w = {0};
    EXPECT(io_json_work_open(&w, &test->base.ctx) == CN_OK);
    for (uint32_t i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        const char *text = accepted[i].text;
        const uint64_t want = accepted[i].end != 0 ? accepted[i].end : strlen(text);
        struct io_nt_line line = {.mem = (const uint8_t *)text, .len = strlen(text)};
        expect_accept(&w, &line, want, text, failed);
        struct tmp_stream stream = {0};
        struct io_nt_line sline = {0};
        EXPECT(stream_line(test, text, &stream, &sline));
        expect_accept(&w, &sline, want, text, failed);
        tmp_stream_drop(&stream);
    }
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        const char *text = refused[i].text;
        struct io_nt_line line = {.mem = (const uint8_t *)text, .len = strlen(text)};
        expect_refuse(&w, &line, &refused[i], failed);
        struct tmp_stream stream = {0};
        struct io_nt_line sline = {0};
        EXPECT(stream_line(test, text, &stream, &sline));
        expect_refuse(&w, &sline, &refused[i], failed);
        tmp_stream_drop(&stream);
    }
    // Long texts, built on the heap: nesting 10,000 deep, a string of 100,000 bytes, and unclosed nesting.
    enum : uint32_t { DEEP = 10000, LONG = 100000 };
    char *text = malloc(6 * DEEP + 2);
    EXPECT(text != nullptr);
    if (text != nullptr) {
        size_t n = 0;
        for (uint32_t i = 0; i < DEEP; i++) text[n++] = '[';
        for (uint32_t i = 0; i < DEEP; i++) text[n++] = ']';
        struct io_nt_line line = {.mem = (const uint8_t *)text, .len = n};
        expect_accept(&w, &line, n, "[ x 10000 ]", failed);
        n = 0;
        for (uint32_t i = 0; i < DEEP; i++) n += (size_t)sprintf(text + n, "{\"a\":");
        text[n++] = '1';
        for (uint32_t i = 0; i < DEEP; i++) text[n++] = '}';
        line = (struct io_nt_line){.mem = (const uint8_t *)text, .len = n};
        expect_accept(&w, &line, n, "{\"a\": x 10000 }", failed);
        n = 0;
        for (uint32_t i = 0; i < DEEP; i++) text[n++] = '[';
        line = (struct io_nt_line){.mem = (const uint8_t *)text, .len = n};
        struct refuse unclosed = {text, UINT64_MAX, nullptr};
        expect_refuse(&w, &line, &unclosed, failed);
        free(text);
    }
    char *string = malloc(LONG + 2);
    EXPECT(string != nullptr);
    if (string != nullptr) {
        string[0] = '"';
        memset(string + 1, 'a', LONG);
        string[LONG + 1] = '"';
        struct io_nt_line line = {.mem = (const uint8_t *)string, .len = LONG + 2};
        expect_accept(&w, &line, LONG + 2, "a string of 100,000 bytes", failed);
        free(string);
    }
    io_json_work_close(&w);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_json_check)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, check_body, &test));
    io_test_stop(&test);
}

/* Values */

static void reset(struct val_builder *b)
{
    val_builder_close(b);
    *b = (struct val_builder){0};
}

static cn_status value_of(struct io_test *test, struct io_json_work *w, const char *text, struct val_builder *b,
                          bool *built, val_ref *out)
{
    struct io_nt_line line = {.mem = (const uint8_t *)text, .len = strlen(text)};
    return io_json_value(&test->base.ctx, &line, w, 0, g_scratch, b, built, out);
}

/* The items of a list or map value, up to cap: keys (null for a list) and values. */
static cn_status items_of(struct run_ctx *ctx, const val_ref *value, val_ref *keys, val_ref *vals, uint32_t cap,
                          uint32_t *n)
{
    struct val_items *items = malloc(sizeof *items);
    if (items == nullptr) return CN_ERR_MEMORY_LIMIT;
    cn_status status = val_items_open(items, value, ctx->pool);
    *n = 0;
    while (status == CN_OK) {
        val_ref key = {0}, val = {0};
        status = val_items_next(items, &key, &val);
        if (status != CN_OK) break;
        if (*n == cap) {
            status = CN_ERR_INTERNAL;
            break;
        }
        keys[*n] = key;
        vals[*n] = val;
        (*n)++;
    }
    free(items);
    return status == CN_EOF ? CN_OK : status;
}

static bool is_text(const val_ref *v, const char *text)
{
    return v->tag == FMT_TAG_STRING && v->u.s.len == strlen(text) && memcmp(v->u.s.ptr, text, v->u.s.len) == 0;
}

static void values_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct run_ctx *ctx = &test->base.ctx;
    struct io_json_work w = {0};
    EXPECT(io_json_work_open(&w, ctx) == CN_OK);
    struct val_builder b = {0};
    bool built = false;
    val_ref out = {0};

    EXPECT(value_of(test, &w, "null", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_NULL && !built);
    EXPECT(value_of(test, &w, "false", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_FALSE);
    EXPECT(value_of(test, &w, "true", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_TRUE);
    EXPECT(value_of(test, &w, "0", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_INTEGER && out.u.i == 0);
    EXPECT(value_of(test, &w, "-0", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_INTEGER && out.u.i == 0);
    EXPECT(value_of(test, &w, "-42", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_INTEGER && out.u.i == -42);
    EXPECT(value_of(test, &w, "9223372036854775807", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_INTEGER &&
           out.u.i == INT64_MAX);
    EXPECT(value_of(test, &w, "-9223372036854775808", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_INTEGER &&
           out.u.i == INT64_MIN);
    EXPECT(value_of(test, &w, "9223372036854775808", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_DECIMAL &&
           out.u.s.len > 0);
    reset(&b);
    EXPECT(value_of(test, &w, "-9223372036854775809", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_DECIMAL);
    reset(&b);
    EXPECT(value_of(test, &w, "1.5", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_FLOAT && out.u.f == 1.5);
    EXPECT(value_of(test, &w, "1e300", &b, &built, &out) == CN_OK && out.tag == FMT_TAG_FLOAT && out.u.f == 1e300);
    EXPECT(value_of(test, &w, "1e400", &b, &built, &out) == CN_ERR_IMPORT_CORRUPT);
    EXPECT(strcmp(test->base.error.message, "number out of range") == 0);
    test->base.error = (struct base_error){0};
    EXPECT(value_of(test, &w, "{\"a\":[1,1e400]}", &b, &built, &out) == CN_ERR_IMPORT_CORRUPT && !built);
    EXPECT(strcmp(test->base.error.message, "number out of range") == 0);
    reset(&b);
    char *digits = malloc(4001);
    EXPECT(digits != nullptr);
    if (digits != nullptr) {
        memset(digits, '7', 4000);
        digits[4000] = '\0';
        // Past the scratch area a decimal is built, here as a temp large value of 4,000 digits.
        EXPECT(value_of(test, &w, digits, &b, &built, &out) == CN_OK && built && out.tag == FMT_TAG_LOB_REF &&
               ((const lob_loc *)(const void *)out.u.raw)->lob.inner_tag == FMT_TAG_DECIMAL);
        if (out.tag == FMT_TAG_LOB_REF) lob_drop_temp(ctx, (const lob_loc *)(const void *)out.u.raw);
        reset(&b);
        free(digits);
    }
    EXPECT(value_of(test, &w, "\"abc\"", &b, &built, &out) == CN_OK && is_text(&out, "abc") && !built);
    EXPECT(value_of(test, &w, "\"\\u00e9\"", &b, &built, &out) == CN_OK && out.u.s.len == 2 && out.u.s.ptr[0] == 0xC3 &&
           out.u.s.ptr[1] == 0xA9);

    // A string past the inline size and a list past it are temp large values.
    char *long_string = malloc(1103);
    EXPECT(long_string != nullptr);
    if (long_string != nullptr) {
        long_string[0] = '"';
        memset(long_string + 1, 'a', 1100);
        long_string[1101] = '"';
        long_string[1102] = '\0';
        reset(&b);
        EXPECT(value_of(test, &w, long_string, &b, &built, &out) == CN_OK && built && out.tag == FMT_TAG_LOB_REF);
        if (out.tag == FMT_TAG_LOB_REF) lob_drop_temp(ctx, (const lob_loc *)(const void *)out.u.raw);
        free(long_string);
    }
    reset(&b);

    // Lists and maps, inline, decoded through val_items.
    val_ref keys[8], vals[8];
    uint32_t n = 0;
    EXPECT(value_of(test, &w, "[1,\"a\",[2],{\"k\":null}]", &b, &built, &out) == CN_OK && built);
    EXPECT(items_of(ctx, &out, keys, vals, 8, &n) == CN_OK && n == 4);
    EXPECT(n == 4 && vals[0].tag == FMT_TAG_INTEGER && vals[0].u.i == 1 && is_text(&vals[1], "a") &&
           vals[2].tag == FMT_TAG_LIST && vals[3].tag == FMT_TAG_MAP);
    reset(&b);
    EXPECT(value_of(test, &w, "{\"b\":1,\"a\":2,\"aa\":3}", &b, &built, &out) == CN_OK && built);
    EXPECT(items_of(ctx, &out, keys, vals, 8, &n) == CN_OK && n == 3);
    EXPECT(n == 3 && is_text(&keys[0], "a") && is_text(&keys[1], "aa") && is_text(&keys[2], "b"));
    EXPECT(n == 3 && vals[0].u.i == 2 && vals[1].u.i == 3 && vals[2].u.i == 1);
    reset(&b);
    EXPECT(value_of(test, &w, "[9223372036854775808,1.5,\"x\"]", &b, &built, &out) == CN_OK && built);
    EXPECT(items_of(ctx, &out, keys, vals, 8, &n) == CN_OK && n == 3);
    EXPECT(n == 3 && vals[0].tag == FMT_TAG_DECIMAL && vals[1].tag == FMT_TAG_FLOAT && vals[1].u.f == 1.5 &&
           is_text(&vals[2], "x"));
    reset(&b);

    // A list of 300 strings is past an inline value, so it is a temp large value, read back with val_items_open.
    enum : uint32_t { ITEMS = 300 };
    char *big = malloc(ITEMS * 9 + 4);
    EXPECT(big != nullptr);
    if (big != nullptr) {
        size_t len = 0;
        big[len++] = '[';
        for (uint32_t i = 0; i + 1 < ITEMS; i++) len += (size_t)sprintf(big + len, "\"abcdef\",");
        len += (size_t)sprintf(big + len, "\"x\"]");
        EXPECT(value_of(test, &w, big, &b, &built, &out) == CN_OK && built && out.tag == FMT_TAG_LOB_REF);
        static val_ref big_keys[ITEMS], big_vals[ITEMS];
        uint32_t got = 0;
        EXPECT(items_of(ctx, &out, big_keys, big_vals, ITEMS, &got) == CN_OK && got == ITEMS);
        EXPECT(got == ITEMS && big_vals[0].u.s.len == 6 && big_vals[ITEMS - 1].u.s.len == 1);
        if (out.tag == FMT_TAG_LOB_REF) lob_drop_temp(ctx, (const lob_loc *)(const void *)out.u.raw);
        free(big);
    }
    reset(&b);

    // Nesting 10,000 deep, lists then maps, both built and temp.
    enum : uint32_t { DEEP = 10000 };
    char *deep = malloc(6 * DEEP + 2);
    EXPECT(deep != nullptr);
    if (deep != nullptr) {
        size_t len = 0;
        for (uint32_t i = 0; i < DEEP; i++) deep[len++] = '[';
        for (uint32_t i = 0; i < DEEP; i++) deep[len++] = ']';
        deep[len] = '\0';
        EXPECT(value_of(test, &w, deep, &b, &built, &out) == CN_OK && built);
        if (out.tag == FMT_TAG_LOB_REF) lob_drop_temp(ctx, (const lob_loc *)(const void *)out.u.raw);
        reset(&b);
        len = 0;
        for (uint32_t i = 0; i < DEEP; i++) len += (size_t)sprintf(deep + len, "{\"a\":");
        deep[len++] = '1';
        for (uint32_t i = 0; i < DEEP; i++) deep[len++] = '}';
        deep[len] = '\0';
        EXPECT(value_of(test, &w, deep, &b, &built, &out) == CN_OK && built);
        if (out.tag == FMT_TAG_LOB_REF) lob_drop_temp(ctx, (const lob_loc *)(const void *)out.u.raw);
        free(deep);
    }
    reset(&b);

    io_json_work_close(&w);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_json_values)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, values_body, &test));
    io_test_stop(&test);
}

/* Members */

struct seen {
    uint64_t key[8], value[8], end[8];
    uint32_t n;
};

static cn_status note_member(void *ctx, uint64_t key_pos, uint64_t value_pos, uint64_t value_end)
{
    struct seen *s = ctx;
    if (s->n == 8) return CN_ERR_INTERNAL;
    s->key[s->n] = key_pos;
    s->value[s->n] = value_pos;
    s->end[s->n] = value_end;
    s->n++;
    return CN_OK;
}

static void members_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct io_json_work w = {0};
    EXPECT(io_json_work_open(&w, &test->base.ctx) == CN_OK);
    static const char five[] = "{\"a\":1,\"bb\":\"x\",\"c\":[1,2],\"d\":{},\"e\":null}";
    struct io_nt_line line = {.mem = (const uint8_t *)five, .len = strlen(five)};
    struct seen s = {0};
    EXPECT(io_json_members(&line, &w, 0, note_member, &s) == CN_OK);
    static const uint64_t keys[] = {1, 7, 16, 26, 33}, values[] = {5, 12, 20, 30, 37}, ends[] = {6, 15, 25, 32, 41};
    EXPECT(s.n == 5);
    for (uint32_t i = 0; i < 5 && i < s.n; i++)
        EXPECT(s.key[i] == keys[i] && s.value[i] == values[i] && s.end[i] == ends[i]);
    static const char none[] = "{ }";
    line = (struct io_nt_line){.mem = (const uint8_t *)none, .len = strlen(none)};
    s = (struct seen){0};
    EXPECT(io_json_members(&line, &w, 0, note_member, &s) == CN_OK && s.n == 0);
    io_json_work_close(&w);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_json_members)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, members_body, &test));
    io_test_stop(&test);
}

/* Strings */

struct decoded {
    uint8_t bytes[64];
    uint64_t n;
    uint32_t largest;
};

static cn_status gather(void *ctx, cn_slice piece)
{
    struct decoded *d = ctx;
    if (piece.len > d->largest) d->largest = (uint32_t)piece.len;
    memcpy(d->bytes + d->n, piece.ptr, piece.len);
    d->n += piece.len;
    return CN_OK;
}

static void strings_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    (void)test;
    // "a \" \\ \/ BS FF LF CR TAB A U+1F600 e-acute euro U+1F600 (23 bytes)
    static const char text[] =
        "\"a\\\"\\\\\\/\\b\\f\\n\\r\\t\\u0041\\ud83d\\ude00\\u00e9\xe2\x82\xac\xf0\x9f\x98\x80\"";
    static const uint8_t want[] = {'a',  '"',  '\\', '/',  0x08, 0x0C, '\n', '\r', '\t', 'A',  0xF0, 0x9F,
                                   0x98, 0x80, 0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80};
    const uint32_t caps[] = {1, 3, 4096};
    static uint8_t buf[4096];
    for (uint32_t i = 0; i < sizeof caps / sizeof caps[0]; i++) {
        struct io_nt_line line = {.mem = (const uint8_t *)text, .len = strlen(text)};
        struct decoded d = {0};
        uint64_t len = 0;
        cn_status status = io_json_string(&line, 0, buf, caps[i], gather, &d, &len);
        EXPECT(status == CN_OK && len == sizeof want && d.n == sizeof want);
        EXPECT(d.n == sizeof want && memcmp(d.bytes, want, sizeof want) == 0);
        EXPECT(d.largest <= caps[i]);
    }
    static const char empty[] = "\"\"";
    struct io_nt_line line = {.mem = (const uint8_t *)empty, .len = strlen(empty)};
    struct decoded d = {0};
    uint64_t len = 9;
    EXPECT(io_json_string(&line, 0, buf, 4, gather, &d, &len) == CN_OK && len == 0 && d.n == 0);
    EXPECT(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_json_strings)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, strings_body, &test));
    io_test_stop(&test);
}
