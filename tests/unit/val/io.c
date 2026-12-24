/* Values across interfaces: the encoder against the decoder, builders in a temp page, readers and sources. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "tmp/tmp_test.h"
#include "val_lit.h"

/* Every value that the decoder reads encodes back to the bytes it was read from. */
CN_TEST(u_val_encode)
{
    static const char *const texts[] = {
        "null",
        "true",
        "false",
        "12",
        "-3",
        "1.5",
        "-0.0",
        "NaN",
        "d1.50",
        "d0",
        "''",
        "'text'",
        "b'\\0a'",
        "i'x'",
        "[]",
        "[1, 'a', [2]]",
        "{a: 1, b: []}",
        "N(1,2)",
        "R(1,2,3,4,5)",
        "P(N(1,1) R(1,1,7,2,0) N(1,2))",
        "date(-1)",
        "lt(5)",
        "t(0,3600)",
        "ldt(-1,5)",
        "dt(0,0,0)",
        "dt(0,0,3600,1)",
        "dur(1,2,3,4)",
        "U(1,2)",
        "bn(3)",
        "L('a',5,'en',1)",
        "unbound",
    };
    static uint8_t want[LIT_BYTES];
    static uint8_t got[LIT_BYTES];
    for (uint32_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
        uint32_t len = 0;
        CN_CHECK(lit_encode(texts[i], want, sizeof want, &len));
        base_cursor cur = {want, want + len};
        val_ref value;
        CN_CHECK(val_decode(&cur, &value));
        struct test_sink sink = test_sink_of(got, sizeof got);
        cn_status status = val_encode(&value, &sink.sink);
        if (status != CN_OK || sink.len != len || memcmp(got, want, len) != 0)
            printf("  %s: %d\n", texts[i], (int)status);
        CN_CHECK(status == CN_OK && sink.len == len && memcmp(got, want, len) == 0);
    }
    // Values that the decoder refuses, the length of an inline value, a large value, and a sink error.
    static uint8_t long_text[2 * FMT_INLINE_VALUE_MAX];
    memset(long_text, 'a', sizeof long_text);
    struct test_sink sink = test_sink_of(got, sizeof got);
    val_ref bad_utf8 = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"\xFF", 1}};
    val_ref bad_tag = {.tag = 0x7F};
    val_ref bad_list = {.tag = FMT_TAG_LIST, .u.s = {(const uint8_t *)"\x01\x01\x7F", 3}};
    val_ref bad_date = {.tag = FMT_TAG_DATE};
    memset(bad_date.u.raw, 0x7F, 8);
    CN_CHECK(val_encode(&bad_utf8, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_encode(&bad_tag, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_encode(&bad_list, &sink.sink) == CN_ERR_ARGUMENT);
    CN_CHECK(val_encode(&bad_date, &sink.sink) == CN_ERR_ARGUMENT && sink.len == 0);
    val_ref fits = {.tag = FMT_TAG_STRING, .u.s = {long_text, FMT_INLINE_VALUE_MAX - 3}};
    val_ref past = {.tag = FMT_TAG_STRING, .u.s = {long_text, FMT_INLINE_VALUE_MAX - 2}};
    val_ref huge = {.tag = FMT_TAG_STRING, .u.s = {long_text, sizeof long_text}};
    val_ref large = {.tag = FMT_TAG_LOB_REF};
    CN_CHECK(val_encode(&fits, &sink.sink) == CN_OK && sink.len == FMT_INLINE_VALUE_MAX);
    sink = test_sink_of(got, sizeof got);
    CN_CHECK(val_encode(&past, &sink.sink) == CN_ERR_UNSUPPORTED && sink.len == 0);
    CN_CHECK(val_encode(&huge, &sink.sink) == CN_ERR_UNSUPPORTED &&
             val_encode(&large, &sink.sink) == CN_ERR_UNSUPPORTED);
    sink = test_sink_of(got, 3);
    CN_CHECK(val_encode(&fits, &sink.sink) != CN_OK);
}

/* A large value of len content bytes, after their LEB128 length. */
static bool large_is(const val_ref *value, uint8_t inner_tag, uint64_t len)
{
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    uint64_t head = len < 128 ? 1 : len < 1u << 14 ? 2 : 3;
    return value->tag == FMT_TAG_LOB_REF && loc->lob.inner_tag == inner_tag && loc->lob.len == head + len;
}

static void builder_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    // A string in pieces that split a character, read back through a reader and a source.
    struct val_builder builder;
    val_ref out;
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_STRING) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){(const uint8_t *)"ab\xC3", 3}) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){(const uint8_t *)"\xA9z", 2}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && out.tag == FMT_TAG_STRING && out.u.s.len == 5 &&
             memcmp(out.u.s.ptr, "ab\xC3\xA9z", 5) == 0);
    struct val_reader reader;
    uint8_t piece[4];
    uint32_t n = 0;
    CN_CHECK(val_reader_open(&reader, &out, &test->ctx) == CN_OK);
    CN_CHECK(val_reader_read(&reader, piece, 3, &n) == CN_OK && n == 3 && memcmp(piece, "ab\xC3", 3) == 0);
    CN_CHECK(val_reader_read(&reader, piece, 4, &n) == CN_OK && n == 2 && memcmp(piece, "\xA9z", 2) == 0);
    CN_CHECK(val_reader_read(&reader, piece, 4, &n) == CN_EOF && n == 0);
    CN_CHECK(val_reader_read(&reader, piece, 0, &n) == CN_OK && n == 0);
    struct base_src src;
    CN_CHECK(val_src_open(&src, &reader, &out, &test->ctx) == CN_OK && src.len == 5);
    CN_CHECK(src.read_at(&src, 4, piece, 4, &n) == CN_OK && n == 1 && piece[0] == 'z');
    CN_CHECK(src.read_at(&src, 5, piece, 4, &n) == CN_OK && n == 0);
    // Kept past the turn: the value moves to the bytes of the caller, and the worker holds no pin.
    static uint8_t kept[FMT_INLINE_VALUE_MAX];
    CN_CHECK(buf_pins_held(test->ctx.pool) == 1);
    val_builder_keep(&builder, &out, kept);
    CN_CHECK(buf_pins_held(test->ctx.pool) == 0);
    CN_CHECK(out.u.s.ptr == kept && out.u.s.len == 5 && memcmp(kept, "ab\xC3\xA9z", 5) == 0);
    val_builder_close(&builder);
    // A list from item encodings split across appends. Its count comes from the items.
    static uint8_t items[64];
    uint32_t first = 0;
    uint32_t second = 0;
    CN_CHECK(lit_encode("7", items, sizeof items, &first) && lit_encode("'xy'", items + first, 32, &second));
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_LIST) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){items, 4}) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){items + 4, first + second - 4}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && out.tag == FMT_TAG_LIST);
    static uint8_t key[64];
    static uint8_t want_key[64];
    val_ref want = lit("[7, 'xy']");
    CN_CHECK(lit_key(&out, key, sizeof key) == lit_key(&want, want_key, sizeof want_key));
    CN_CHECK(memcmp(key, want_key, lit_key(&want, want_key, sizeof want_key)) == 0);
    CN_CHECK(val_reader_open(&reader, &out, &test->ctx) == CN_ERR_TYPE);
    val_builder_close(&builder);
    // Both halves of a value map can outlive the window, including a container key.
    static struct val_items rows;
    static const uint8_t pair[] = {FMT_TAG_OBJECT_PATH, 1, 9, FMT_TAG_INTEGER, 0, 0, 0, 0, 0, 0, 0, 0, FMT_TAG_TRUE};
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_VALUE_MAP) == CN_OK);
    for (uint8_t i = 0; i < 200; i++) {
        uint8_t bytes[sizeof pair];
        memcpy(bytes, pair, sizeof pair);
        bytes[4] = i;
        CN_CHECK(val_builder_append(&builder, (cn_slice){bytes, sizeof bytes}) == CN_OK);
    }
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && out.tag == FMT_TAG_LOB_REF);
    CN_CHECK(val_items_open(&rows, &out, test->ctx.pool) == CN_OK);
    val_ref object, flag;
    for (uint8_t i = 0; i < 200; i++) {
        CN_CHECK(val_items_next(&rows, &object, &flag) == CN_OK && object.tag == FMT_TAG_OBJECT_PATH &&
                 object.u.s.ptr[3] == i && flag.tag == FMT_TAG_TRUE);
    }
    CN_CHECK(val_items_next(&rows, &object, &flag) == CN_EOF);
    val_builder_close(&builder);
    lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)out.u.raw);
    // Broken content, the length of an inline value, and other tags. The page is freed every time.
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_STRING) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){(const uint8_t *)"\xC3", 1}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_ERR_ARGUMENT && out.tag == 0);
    val_builder_close(&builder);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_LIST) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){items, 4}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_ERR_ARGUMENT);
    val_builder_close(&builder);
    static uint8_t long_text[FMT_INLINE_VALUE_MAX + 1];
    memset(long_text, 'a', sizeof long_text);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_BYTES) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){long_text, FMT_INLINE_VALUE_MAX - 3}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && out.u.s.len == FMT_INLINE_VALUE_MAX - 3);
    val_builder_close(&builder);
    // Past an inline value: a temp large value, whether the head or an append crosses the limit.
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_BYTES) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){long_text, FMT_INLINE_VALUE_MAX - 2}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && large_is(&out, FMT_TAG_BYTES, FMT_INLINE_VALUE_MAX - 2));
    val_builder_close(&builder);
    lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)out.u.raw);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_IRI) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){long_text, FMT_INLINE_VALUE_MAX}) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){long_text, 1}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && large_is(&out, FMT_TAG_IRI, FMT_INLINE_VALUE_MAX + 1));
    val_builder_close(&builder);
    lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)out.u.raw);
    // A string of 3-byte runs "a\xC3\xA9" in 7-byte pieces: its characters are split by appends and by the window of
    // the check.
    static uint8_t text[3 * 3334];
    for (uint32_t i = 0; i < sizeof text; i += 3) memcpy(text + i, "a\xC3\xA9", 3);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_STRING) == CN_OK);
    for (uint32_t at = 0; at < sizeof text; at += 7) {
        uint32_t take = sizeof text - at < 7 ? (uint32_t)sizeof text - at : 7;
        CN_CHECK(val_builder_append(&builder, (cn_slice){text + at, take}) == CN_OK);
    }
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && large_is(&out, FMT_TAG_STRING, sizeof text));
    val_builder_close(&builder);
    static uint8_t back[sizeof text];
    uint32_t got = 0;
    CN_CHECK(val_reader_open(&reader, &out, &test->ctx) == CN_OK);
    for (uint32_t at = 0; at < sizeof back; at += n)
        CN_CHECK(val_reader_read(&reader, back + at, 1000, &n) == CN_OK &&
                 n == (sizeof back - at < 1000 ? sizeof back - at : 1000));
    CN_CHECK(val_reader_read(&reader, piece, 4, &n) == CN_EOF && n == 0 && memcmp(back, text, sizeof text) == 0);
    CN_CHECK(val_src_open(&src, &reader, &out, &test->ctx) == CN_OK && src.len == sizeof text);
    CN_CHECK(src.read_at(&src, 4063, piece, 4, &got) == CN_OK && got == 4 && memcmp(piece, text + 4063, 4) == 0);
    CN_CHECK(src.read_at(&src, sizeof text, piece, 4, &got) == CN_OK && got == 0);
    lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)out.u.raw);
    // Bad UTF-8 inside a large string, and a character cut at its end.
    text[2000] = 0xFF;
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_STRING) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){text, sizeof text}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_ERR_ARGUMENT && out.tag == 0);
    val_builder_close(&builder);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_STRING) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){text, 2000}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_ERR_ARGUMENT);
    val_builder_close(&builder);
    // A large list: its value is the head after the tag, then the items. A cut last item is refused.
    static uint8_t list[200 * 9 + 4];
    uint32_t item = 0;
    CN_CHECK(lit_encode("123456789012", list, 9, &item) && item == 9);
    for (size_t i = 1; i < 200; i++) memcpy(list + 9 * i, list, 9);
    memcpy(list + 1800, list, 4);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_LIST) == CN_OK);
    for (uint32_t at = 0; at < 1800; at += 5) CN_CHECK(val_builder_append(&builder, (cn_slice){list + at, 5}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && out.tag == FMT_TAG_LOB_REF &&
             ((const lob_loc *)(const void *)out.u.raw)->lob.len == 4 + 1800);
    val_builder_close(&builder);
    static uint8_t body[4 + 1800];
    CN_CHECK(lob_read(test->ctx.pool, nullptr, (const lob_loc *)(const void *)out.u.raw, 0, body, sizeof body, &got) ==
                 CN_OK &&
             got == sizeof body);
    CN_CHECK(memcmp(body, "\xC8\x01\x88\x0E", 4) == 0 && memcmp(body + 4, list, 1800) == 0);
    CN_CHECK(val_reader_open(&reader, &out, &test->ctx) == CN_ERR_TYPE);
    lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)out.u.raw);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_LIST) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){list, sizeof list}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_ERR_ARGUMENT);
    val_builder_close(&builder);
    // An item longer than an inline value is checked whole: bad UTF-8 in its last byte is refused.
    static uint8_t wide[3 + 1005] = {FMT_TAG_STRING, 0xED, 0x07};
    memset(wide + 3, 'a', 1005);
    wide[sizeof wide - 1] = 0xFF;
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_LIST) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){wide, sizeof wide}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_ERR_ARGUMENT);
    val_builder_close(&builder);
    // An unfinished large value, discarded at close.
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_BYTES) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){text, sizeof text}) == CN_OK);
    val_builder_close(&builder);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_SET) == CN_ERR_TYPE);
    val_builder_close(&builder);
    val_ref large = {.tag = FMT_TAG_LOB_REF};
    val_ref number = lit("1");
    CN_CHECK(val_reader_open(&reader, &large, &test->ctx) == CN_ERR_TYPE);
    CN_CHECK(val_src_open(&src, &reader, &number, &test->ctx) == CN_ERR_TYPE && src.len == 0);
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(u_val_builder)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    test.ctx.runtime = test.base.runtime;
    CN_CHECK(buf_test_run(&test.base, 1, builder_body, &test));
    tmp_test_stop(&test);
}

/* An encoding written into an encoded builder after its tag, which the sink drops. */
struct encoded_sink {
    struct val_sink base;
    struct val_builder *builder;
    bool tag_seen;
};

static cn_status encoded_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct encoded_sink *out = (struct encoded_sink *)sink;
    if (!out->tag_seen && n > 0) {
        out->tag_seen = true;
        bytes++;
        n--;
    }
    return val_builder_append(out->builder, (cn_slice){bytes, n});
}

struct text_sink {
    struct val_sink base;
    uint8_t *text;
    uint32_t len, cap;
};

static cn_status text_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct text_sink *out = (struct text_sink *)sink;
    if (n > out->cap - out->len) return CN_ERR_ARGUMENT;
    memcpy(out->text + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static cn_status slice_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    uint64_t left = src->len - off;
    *n = left < cap ? (uint32_t)left : cap;
    memcpy(dst, (const uint8_t *)src->ctx + off, *n);
    return CN_OK;
}

/* The decimal text is parsed into an encoded builder and finished: a small one prints back the same, and a large one
 * holds the encoding that the parser writes, after its tag. */
static bool decimal_round_trip(struct tmp_test *test, const char *text, uint64_t len, bool large)
{
    static uint8_t printed[8192], stored[8192];
    struct val_builder builder;
    struct encoded_sink sink = {.base.write = encoded_write, .builder = &builder};
    const struct base_src src = {len, slice_read, (void *)text};
    val_ref out;
    bool ok = val_builder_init_encoded(&builder, &test->ctx, FMT_TAG_DECIMAL) == CN_OK &&
              val_dec_parse(&src, &sink.base) == CN_OK && val_builder_finish(&builder, &out) == CN_OK &&
              (out.tag == FMT_TAG_LOB_REF) == large;
    struct text_sink back = {.base.write = text_write, .text = printed, .cap = sizeof printed};
    if (ok && !large) {
        ok = val_dec_text(&out, &back.base) == CN_OK && back.len == len && memcmp(printed, text, len) == 0;
    } else if (ok) {
        const lob_loc *loc = (const lob_loc *)(const void *)out.u.raw;
        uint32_t got = 0;
        ok = val_dec_parse(&src, &back.base) == CN_OK && loc->lob.len == back.len - 1 &&
             lob_read(test->ctx.pool, nullptr, loc, 0, stored, (uint32_t)loc->lob.len, &got) == CN_OK &&
             got == loc->lob.len && memcmp(stored, printed + 1, got) == 0;
        lob_drop_temp(&test->ctx, loc);
    }
    val_builder_close(&builder);
    return ok;
}

enum : uint32_t { DEEP_LEVELS = 20000, VEC_DIM = 300 };

/* A large value of an encoded builder: the encoding after the tag, with no length head. */
static bool encoded_is(const val_ref *value, uint8_t inner_tag, uint64_t len)
{
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    return value->tag == FMT_TAG_LOB_REF && loc->lob.inner_tag == inner_tag && loc->lob.len == len;
}

static void encoded_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    struct val_builder builder;
    val_ref out;
    // Decimals inline and of 3,000 digits, printed back the same.
    CN_CHECK(decimal_round_trip(test, "12.5", 4, false));
    static char digits[3001];
    for (uint32_t i = 0; i < 3000; i++) digits[i] = (char)('1' + i % 9);
    CN_CHECK(decimal_round_trip(test, digits, 3000, true));
    // A limb of 10^9 is refused, both inline and large.
    static const uint8_t bad[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x00, 0xCA, 0x9A, 0x3B};
    CN_CHECK(val_builder_init_encoded(&builder, &test->ctx, FMT_TAG_DECIMAL) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){bad, sizeof bad}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_ERR_ARGUMENT);
    val_builder_close(&builder);
    // A vector of 300 float64 elements, past an inline value.
    static uint8_t vector[5 + 8 * VEC_DIM];
    vector[0] = FMT_VEC_F64;
    const uint32_t dim = VEC_DIM;
    memcpy(vector + 1, &dim, 4);
    for (uint32_t i = 0; i < VEC_DIM; i++) {
        double x = 1.5 * i;
        memcpy(vector + 5 + 8 * i, &x, 8);
    }
    CN_CHECK(val_builder_init_encoded(&builder, &test->ctx, FMT_TAG_VECTOR) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){vector, sizeof vector}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && encoded_is(&out, FMT_TAG_VECTOR, sizeof vector));
    val_builder_close(&builder);
    lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)out.u.raw);
    // Lists nested 20,000 deep around one integer, written outermost first in one pass.
    static uint32_t body_len[DEEP_LEVELS];
    uint8_t item[16];
    uint32_t item_len = 0;
    CN_CHECK(lit_encode("7", item, sizeof item, &item_len));
    uint64_t inner = item_len;
    for (uint32_t level = DEEP_LEVELS; level-- > 0;) {
        body_len[level] = (uint32_t)inner;
        uint8_t head[24];
        base_wcursor cur = {head, head + sizeof head};
        CN_CHECK(
            fmt_value_head_encode(&(struct fmt_value_head){.count = 1, .byte_len = inner, .tag = FMT_TAG_LIST}, &cur));
        inner += (uint64_t)(cur.p - head);
    }
    CN_CHECK(val_builder_init_encoded(&builder, &test->ctx, FMT_TAG_LIST) == CN_OK);
    for (uint32_t level = 0; level < DEEP_LEVELS; level++) {
        uint8_t head[24];
        base_wcursor cur = {head, head + sizeof head};
        CN_CHECK(fmt_value_head_encode(
            &(struct fmt_value_head){.count = 1, .byte_len = body_len[level], .tag = FMT_TAG_LIST}, &cur));
        const uint32_t skip = level == 0 ? 1 : 0;
        CN_CHECK(val_builder_append(&builder, (cn_slice){head + skip, (uint64_t)(cur.p - head) - skip}) == CN_OK);
    }
    CN_CHECK(val_builder_append(&builder, (cn_slice){item, item_len}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && encoded_is(&out, FMT_TAG_LIST, inner - 1));
    val_builder_close(&builder);
    lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)out.u.raw);
    // Tags without body use no encoded builder.
    CN_CHECK(val_builder_init_encoded(&builder, &test->ctx, FMT_TAG_PROPERTY) == CN_ERR_TYPE);
    val_builder_close(&builder);
    CN_CHECK(val_builder_init_encoded(&builder, &test->ctx, FMT_TAG_INTEGER) == CN_ERR_TYPE);
    val_builder_close(&builder);
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(u_val_builder_encoded)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    test.ctx.runtime = test.base.runtime;
    CN_CHECK(buf_test_run(&test.base, 1, encoded_body, &test));
    tmp_test_stop(&test);
}

/* A temp large value of what u.s holds of a value of inner_tag, as val_builder writes one: a string, bytes or IRI after
 * its length. */
static val_ref large_of(struct tmp_test *test, uint8_t inner_tag, cn_slice content)
{
    struct lob_writer writer;
    lob_loc loc;
    val_ref out = {.tag = FMT_TAG_LOB_REF};
    uint8_t head[10];
    base_wcursor head_end = {head, head + sizeof head};
    bool counted = inner_tag == FMT_TAG_STRING || inner_tag == FMT_TAG_BYTES || inner_tag == FMT_TAG_IRI;
    cn_status status = lob_write_begin(&writer, &(struct lob_target){.ctx = &test->ctx}, inner_tag);
    if (status == CN_OK && counted && base_wr_leb128(&head_end, content.len))
        status = lob_write(&writer, (cn_slice){head, (uint64_t)(head_end.p - head)});
    if (status == CN_OK) status = lob_write(&writer, content);
    if (status == CN_OK) status = lob_write_end(&writer, &loc);
    CN_ASSERT(status == CN_OK);
    memcpy(out.u.raw, &loc, sizeof loc);
    return out;
}

static void large_drop(struct tmp_test *test, const val_ref *large)
{
    lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)large->u.raw);
}

static struct val_ctx large_ctx;
static uint8_t left_key[3 << 16];
static uint8_t right_key[3 << 16];

/* In every mode, large has the key status and bytes of twin, and val_equal and val_compare against other answer as
 * those of twin do, on either side and with large on both. */
static bool same_as(struct tmp_test *test, const val_ref *large, const val_ref *twin, const val_ref *other)
{
    const val_ref *got[3][2] = {{large, other}, {other, large}, {large, large}};
    const val_ref *want[3][2] = {{twin, other}, {other, twin}, {twin, twin}};
    bool same = true;
    for (uint8_t mode = VAL_CMP_CYPHER; mode <= VAL_CMP_SPARQL_VALUE; mode++) {
        struct test_sink left = test_sink_of(left_key, sizeof left_key);
        struct test_sink right = test_sink_of(right_key, sizeof right_key);
        cn_status status = val_key(large, mode, test->ctx.pool, &left.sink);
        same = same && status == val_key(twin, mode, nullptr, &right.sink) && left.len == right.len &&
               memcmp(left_key, right_key, left.len) == 0;
        for (uint32_t i = 0; i < 3; i++) {
            int8_t tri[2] = {0};
            int8_t ord[2] = {0};
            uint8_t rel[2] = {0};
            cn_status equal = val_equal(want[i][0], want[i][1], mode, &large_ctx, &tri[0]);
            cn_status order = val_compare(want[i][0], want[i][1], mode, &large_ctx, &ord[0], &rel[0]);
            same = same && val_equal(got[i][0], got[i][1], mode, &large_ctx, &tri[1]) == equal && tri[0] == tri[1];
            same = same && val_compare(got[i][0], got[i][1], mode, &large_ctx, &ord[1], &rel[1]) == order &&
                   ord[0] == ord[1] && rel[0] == rel[1];
        }
    }
    return same;
}

/* value written as a large value keys and compares as value itself. */
static bool twin(struct tmp_test *test, const val_ref *value, const char *other)
{
    val_ref large = large_of(test, value->tag, value->u.s);
    val_ref against = lit(other);
    bool same = same_as(test, &large, value, &against);
    large_drop(test, &large);
    return same;
}

/* A large value that holds content is corrupt to val_key and to val_compare against itself in mode. */
static bool broken(struct tmp_test *test, uint8_t mode, uint8_t tag, cn_slice content)
{
    val_ref large = large_of(test, tag, content);
    struct test_sink sink = test_sink_of(left_key, sizeof left_key);
    int8_t ord = 0;
    uint8_t rel = 0;
    bool same = val_key(&large, mode, test->ctx.pool, &sink.sink) == CN_ERR_CORRUPT_PAGE &&
                val_compare(&large, &large, mode, &large_ctx, &ord, &rel) == CN_ERR_CORRUPT_PAGE;
    large_drop(test, &large);
    return same;
}

enum { LONG_BYTES = 120000 };

struct long_value {
    uint8_t bytes[LONG_BYTES];
    uint32_t len;
    uint8_t key[3 << 16];
    uint32_t key_len;
};

static void put_bytes(uint8_t *out, uint32_t *len, const void *bytes, uint32_t n)
{
    memcpy(out + *len, bytes, n);
    *len += n;
}

static void put_leb(uint8_t *out, uint32_t *len, uint64_t value)
{
    base_wcursor cur = {out + *len, out + LONG_BYTES};
    bool ok = base_wr_leb128(&cur, value);
    CN_ASSERT(ok);
    *len = (uint32_t)(cur.p - out);
}

/* A list of n copies of the string text. Its key is the list rank, the key of each item after an item mark, then the
 * end mark. */
static void long_list(struct long_value *out, uint32_t n, const char *text)
{
    static uint8_t item[FMT_INLINE_VALUE_MAX];
    static uint8_t item_key[2 * FMT_INLINE_VALUE_MAX];
    uint32_t item_len = 0;
    bool ok = lit_encode(text, item, sizeof item, &item_len);
    CN_ASSERT(ok);
    val_ref value = lit(text);
    uint32_t item_key_len = lit_key(&value, item_key, sizeof item_key);
    out->len = 0;
    out->key_len = 0;
    put_leb(out->bytes, &out->len, n);
    put_leb(out->bytes, &out->len, (uint64_t)item_len * n);
    put_bytes(out->key, &out->key_len, (const uint8_t[]){FMT_RANK_LIST}, 1);
    for (uint32_t i = 0; i < n; i++) {
        put_bytes(out->bytes, &out->len, item, item_len);
        put_bytes(out->key, &out->key_len, (const uint8_t[]){0x01}, 1);
        put_bytes(out->key, &out->key_len, item_key, item_key_len);
    }
    put_bytes(out->key, &out->key_len, (const uint8_t[]){0x00}, 1);
}

/* A map of n keys k00000 up, each to 7. Its key is the map rank, each key escaped after an item mark with the key of
 * its value, then the end mark. */
static void long_map(struct long_value *out, uint32_t n)
{
    uint8_t number[16];
    uint8_t number_key[32];
    uint32_t number_len = 0;
    bool ok = lit_encode("7", number, sizeof number, &number_len);
    CN_ASSERT(ok);
    val_ref seven = lit("7");
    uint32_t number_key_len = lit_key(&seven, number_key, sizeof number_key);
    out->len = 0;
    out->key_len = 0;
    put_leb(out->bytes, &out->len, n);
    put_leb(out->bytes, &out->len, (uint64_t)(7 + number_len) * n);
    put_bytes(out->key, &out->key_len, (const uint8_t[]){FMT_RANK_MAP}, 1);
    for (uint32_t i = 0; i < n; i++) {
        char name[8];
        (void)snprintf(name, sizeof name, "k%05u", i);
        put_bytes(out->bytes, &out->len, (const uint8_t[]){6}, 1);
        put_bytes(out->bytes, &out->len, name, 6);
        put_bytes(out->bytes, &out->len, number, number_len);
        put_bytes(out->key, &out->key_len, (const uint8_t[]){0x01}, 1);
        put_bytes(out->key, &out->key_len, name, 6);
        put_bytes(out->key, &out->key_len, (const uint8_t[]){0x00, 0x00}, 2);
        put_bytes(out->key, &out->key_len, number_key, number_key_len);
    }
    put_bytes(out->key, &out->key_len, (const uint8_t[]){0x00}, 1);
}

/* A path of n steps around one loop. Its key is the key of no step with the key part of the step repeated n times. */
static void long_path(struct long_value *out, uint32_t n)
{
    uint8_t none_key[256];
    uint8_t one_key[256];
    val_ref none = lit("P(N(1,1))");
    val_ref one = lit("P(N(1,1) R(1,1,2,1,0) N(1,1))");
    uint32_t none_len = lit_key(&none, none_key, sizeof none_key);
    uint32_t one_len = lit_key(&one, one_key, sizeof one_key);
    CN_ASSERT(none.u.s.len == 17 && one.u.s.ptr[0] == 1);
    out->len = 0;
    out->key_len = 0;
    put_leb(out->bytes, &out->len, n);
    put_bytes(out->bytes, &out->len, one.u.s.ptr + 1, 16);
    put_bytes(out->key, &out->key_len, none_key, none_len - 1);
    for (uint32_t i = 0; i < n; i++) {
        put_bytes(out->bytes, &out->len, one.u.s.ptr + 17, (uint32_t)one.u.s.len - 17);
        put_bytes(out->key, &out->key_len, one_key + none_len - 1, one_len - none_len);
    }
    put_bytes(out->key, &out->key_len, none_key + none_len - 1, 1);
}

/* A value past 100 KB keys as built, equals a copy, sorts after its twin that is one item shorter, and is skipped whole
 * against a string. */
static bool long_pair(struct tmp_test *test, uint8_t tag, const struct long_value *value,
                      const struct long_value *shorter)
{
    val_ref large = large_of(test, tag, (cn_slice){value->bytes, value->len});
    val_ref copy = large_of(test, tag, (cn_slice){value->bytes, value->len});
    val_ref first = large_of(test, tag, (cn_slice){shorter->bytes, shorter->len});
    struct test_sink sink = test_sink_of(left_key, sizeof left_key);
    int8_t tri = 0;
    int8_t ord = 0;
    int8_t back = 0;
    uint8_t rel = 0;
    bool same = value->len > 100000 && val_key(&large, VAL_CMP_CYPHER, test->ctx.pool, &sink.sink) == CN_OK &&
                sink.len == value->key_len && memcmp(left_key, value->key, value->key_len) == 0;
    same = same && val_equal(&large, &copy, VAL_CMP_CYPHER, &large_ctx, &tri) == CN_OK && tri == 1;
    same = same && val_compare(&large, &first, VAL_CMP_CYPHER, &large_ctx, &ord, &rel) == CN_OK && ord == 1;
    same = same && val_compare(&first, &large, VAL_CMP_CYPHER, &large_ctx, &back, &rel) == CN_OK && back == -1;
    same = same && val_equal(&first, &large, VAL_CMP_CYPHER, &large_ctx, &tri) == CN_OK && tri == 0;
    val_ref word = lit("'x'");
    same = same && val_compare(&large, &word, VAL_CMP_CYPHER, &large_ctx, &ord, &rel) == CN_OK && ord != 0;
    same = same && val_compare(&word, &large, VAL_CMP_CYPHER, &large_ctx, &back, &rel) == CN_OK && back == -ord;
    large_drop(test, &large);
    large_drop(test, &copy);
    large_drop(test, &first);
    return same;
}

static void large_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    large_ctx.zones = val_tz_table();
    large_ctx.pool = test->ctx.pool;
    // Every kind that a large value holds, short enough for an inline twin, against itself and a value just after it.
    static const char *const pairs[][2] = {
        {"'a\\0b'", "'a\\0c'"},
        {"b'x\\0y'", "b'x\\0z'"},
        {"i'http://example.org/a'", "i'http://example.org/b'"},
        {"L('chat',7,'fr',0)", "L('chat',7,'fr',1)"},
        {"d-123456789012345678901234567890.123456789", "d-123456789012345678901234567890.12345678"},
        {"[1, 'two', [3, null], {a: 1}]", "[1, 'two', [3, null], {a: 2}]"},
        {"{a: 1, b: [2], c: 'x'}", "{a: 1, b: [2], c: 'y'}"},
        {"P(N(1,1) R(1,1,2,2,0) N(1,2))", "P(N(1,1) R(1,1,2,3,0) N(1,3))"},
    };
    for (uint32_t i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
        val_ref value = lit(pairs[i][0]);
        CN_CHECK(twin(test, &value, pairs[i][0]) && twin(test, &value, pairs[i][1]));
    }
    val_ref set = lit("[1, 2]");
    set.tag = FMT_TAG_SET;
    CN_CHECK(twin(test, &set, "[1, 2]"));
    // 100 KB of text, then of bytes with zeros, against a twin in memory and one whose last byte is greater.
    static uint8_t text[100000];
    static uint8_t later[sizeof text];
    for (uint32_t i = 0; i < sizeof text; i++) text[i] = (uint8_t)('a' + i % 26);
    for (uint8_t tag = FMT_TAG_STRING; tag != 0; tag = tag == FMT_TAG_STRING ? FMT_TAG_BYTES : 0) {
        if (tag == FMT_TAG_BYTES)
            for (uint32_t i = 0; i < sizeof text; i += 7) text[i] = 0;
        memcpy(later, text, sizeof text);
        later[sizeof later - 1]++;
        val_ref value = {.tag = tag, .u.s = {text, sizeof text}};
        val_ref after = {.tag = tag, .u.s = {later, sizeof later}};
        val_ref large = large_of(test, tag, value.u.s);
        CN_CHECK(same_as(test, &large, &value, &value) && same_as(test, &large, &value, &after));
        large_drop(test, &large);
    }
    // Containers past 100 KB, read through the window in many fills.
    static struct long_value value;
    static struct long_value shorter;
    long_list(&value, 9000, "'abcdefghij'");
    long_list(&shorter, 8999, "'abcdefghij'");
    CN_CHECK(long_pair(test, FMT_TAG_LIST, &value, &shorter));
    // Items close to the length of an inline value, so the window refills before most items.
    static char wide[1000];
    memset(wide, 'b', sizeof wide);
    wide[0] = '\'';
    wide[996] = '\'';
    wide[997] = 0;
    long_list(&value, 110, wide);
    long_list(&shorter, 109, wide);
    CN_CHECK(long_pair(test, FMT_TAG_LIST, &value, &shorter));
    long_map(&value, 7000);
    long_map(&shorter, 6999);
    CN_CHECK(long_pair(test, FMT_TAG_MAP, &value, &shorter));
    // The last value of the longer map is null, so against the shorter one the relation is null, as for inline maps.
    long_map(&value, 7000);
    uint32_t number_len = (value.len - 5) / 7000 - 7;
    value.len -= number_len - 1;
    value.bytes[value.len - 1] = FMT_TAG_NULL;
    uint32_t head_len = 2;
    put_leb(value.bytes, &head_len, value.len - 5);
    val_ref with_null = large_of(test, FMT_TAG_MAP, (cn_slice){value.bytes, value.len});
    val_ref without = large_of(test, FMT_TAG_MAP, (cn_slice){shorter.bytes, shorter.len});
    val_ref small_with = lit("{a: 7, b: null}");
    val_ref small_without = lit("{a: 7}");
    int8_t small_ord = 0;
    int8_t big_ord = 0;
    uint8_t small_rel = 0;
    uint8_t big_rel = 0;
    CN_CHECK(val_compare(&small_with, &small_without, VAL_CMP_CYPHER, &large_ctx, &small_ord, &small_rel) == CN_OK &&
             small_rel == VAL_REL_NULL);
    CN_CHECK(val_compare(&with_null, &without, VAL_CMP_CYPHER, &large_ctx, &big_ord, &big_rel) == CN_OK &&
             big_ord == small_ord && big_rel == small_rel);
    large_drop(test, &with_null);
    large_drop(test, &without);
    long_path(&value, 1800);
    long_path(&shorter, 1799);
    CN_CHECK(long_pair(test, FMT_TAG_PATH, &value, &shorter));
    // Content that breaks its layout: map keys out of order or twice near the end, a key that is not UTF-8, the byte
    // length of a list, a byte after the last item or step, a long item or key that passes the end of its container, a
    // key length that starts in a long map and ends past it, a string length that disagrees with its content, the sign
    // of a decimal, and a literal with a byte after its direction.
    static const char *const swaps[][2] = {{"k06998", "k99999"}, {"k06999", "k06998"}};
    for (uint32_t i = 0; i < 2; i++) {
        long_map(&value, 7000);
        uint8_t *late = value.bytes + value.len;
        while (memcmp(--late, swaps[i][0], 6) != 0) {
        }
        memcpy(late, swaps[i][1], 6);
        CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_MAP, (cn_slice){value.bytes, value.len}));
    }
    long_map(&value, 7000);
    value.bytes[value.len - number_len - 1] = 0xC0;
    CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_MAP, (cn_slice){value.bytes, value.len}));
    val_ref list = lit("[1]");
    memcpy(text, list.u.s.ptr, list.u.s.len);
    text[1]++;
    CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_LIST, (cn_slice){text, list.u.s.len}));
    text[list.u.s.len] = FMT_TAG_NULL;
    CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_LIST, (cn_slice){text, list.u.s.len + 1}));
    val_ref path = lit("P(N(1,1))");
    memcpy(text, path.u.s.ptr, path.u.s.len);
    text[path.u.s.len] = 0;
    CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_PATH, (cn_slice){text, path.u.s.len + 1}));
    uint32_t len = 0;
    put_leb(text, &len, 1);
    put_leb(text, &len, 3 + 1004);
    put_bytes(text, &len, (const uint8_t[]){FMT_TAG_STRING, 0xED, 0x07}, 3);
    memset(text + len, 'a', 1004);
    CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_LIST, (cn_slice){text, len + 1004}));
    len = 0;
    put_leb(text, &len, 1);
    put_leb(text, &len, 2 + 1099 + 1);
    put_leb(text, &len, 1100);
    memset(text + len, 'k', 1099);
    text[len + 1099] = FMT_TAG_NULL;
    CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_MAP, (cn_slice){text, len + 1100}));
    len = 0;
    put_leb(text, &len, 1);
    put_leb(text, &len, 4 + 1006 + 9);
    put_bytes(text, &len, (const uint8_t[]){FMT_TAG_MAP, 2, 0xEE, 0x07, 1, 'a', FMT_TAG_STRING, 0xE8, 0x07}, 9);
    memset(text + len, 'x', 1000);
    len += 1000;
    put_leb(text, &len, 1 - (uint64_t)(len + 10));
    CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_LIST, (cn_slice){text, len}));
    len = 0;
    put_leb(text, &len, 2000);
    memset(text + len, 'a', 1999);
    val_ref cut = large_of(test, FMT_TAG_LIST, (cn_slice){text, len + 1999});
    ((lob_loc *)(void *)cut.u.raw)->lob.inner_tag = FMT_TAG_STRING;
    struct test_sink cut_sink = test_sink_of(left_key, sizeof left_key);
    struct val_reader reader;
    CN_CHECK(val_key(&cut, VAL_CMP_CYPHER, test->ctx.pool, &cut_sink.sink) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(val_reader_open(&reader, &cut, &test->ctx) == CN_ERR_CORRUPT_PAGE);
    large_drop(test, &cut);
    val_ref decimal = lit("d1.5");
    memcpy(text, decimal.u.s.ptr, decimal.u.s.len);
    text[0] = 2;
    CN_CHECK(broken(test, VAL_CMP_CYPHER, FMT_TAG_DECIMAL, (cn_slice){text, decimal.u.s.len}));
    val_ref literal = lit("L('chat',7,'fr',0)");
    memcpy(text, literal.u.s.ptr, literal.u.s.len);
    text[literal.u.s.len] = 0;
    CN_CHECK(broken(test, VAL_CMP_SPARQL_TERM, FMT_TAG_RDF_LITERAL, (cn_slice){text, literal.u.s.len + 1}));
    // UUIDs, read as 16-byte spans, differ in their last byte.
    val_ref low = {.tag = FMT_TAG_UUID};
    val_ref high = {.tag = FMT_TAG_UUID};
    high.u.raw[15] = 1;
    int8_t ord = 0;
    uint8_t rel = 0;
    CN_CHECK(val_compare(&low, &high, VAL_CMP_GREMLIN, &large_ctx, &ord, &rel) == CN_OK && ord == -1);
    CN_CHECK(tmp_test_balanced(test, 0));
}

/* Large values of every kind key and compare as their inline twins, past 100 KB too. Broken content is corrupt. */
CN_TEST(s_val_large)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    test.ctx.runtime = test.base.runtime;
    CN_CHECK(buf_test_run(&test.base, 1, large_body, &test));
    tmp_test_stop(&test);
}

/* Reads every item of value: the keys k00000 up of a map, each to 7, or the integers of a list from base up. Returns
 * the count, or UINT32_MAX at the first item that differs. */
static uint32_t items_read(struct tmp_test *test, const val_ref *value, bool keys, int64_t base)
{
    static struct val_items items;
    val_ref key;
    val_ref item;
    uint32_t n = 0;
    cn_status status = val_items_open(&items, value, test->ctx.pool);
    for (; status == CN_OK; n++) {
        status = val_items_next(&items, &key, &item);
        if (status != CN_OK) break;
        char name[8];
        (void)snprintf(name, sizeof name, "k%05u", n);
        bool key_ok = keys ? key.tag == FMT_TAG_STRING && key.u.s.len == 6 && memcmp(key.u.s.ptr, name, 6) == 0
                           : key.tag == FMT_TAG_NULL;
        int64_t want = keys ? 7 : base + n;
        if (!key_ok || item.tag != FMT_TAG_INTEGER || item.u.i != want) return UINT32_MAX;
    }
    return status == CN_EOF && val_items_next(&items, &key, &item) == CN_EOF ? n : UINT32_MAX;
}

static void items_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static struct val_items items;
    val_ref key;
    val_ref item;
    // Inline: list, map, container, nested, whole.
    val_ref list = lit("[0, 1, 2]");
    val_ref map = lit("{k00000: 7, k00001: 7}");
    CN_CHECK(items_read(test, &list, false, 0) == 3 && items_read(test, &map, true, 0) == 2);
    val_ref nested = lit("{a: [1, [2]], b: {c: 3}}");
    CN_CHECK(val_items_open(&items, &nested, nullptr) == CN_OK);
    CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.u.s.len == 1 && key.u.s.ptr[0] == 'a');
    val_ref inner = lit("[1, [2]]");
    CN_CHECK(item.tag == FMT_TAG_LIST && item.u.s.len == inner.u.s.len &&
             memcmp(item.u.s.ptr, inner.u.s.ptr, inner.u.s.len) == 0);
    CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.u.s.ptr[0] == 'b' && item.tag == FMT_TAG_MAP);
    CN_CHECK(val_items_next(&items, &key, &item) == CN_EOF);
    // A large list of 100,000 integers and a large map past 100 KB, through the window.
    static uint8_t ints[100000 * 9 + 16];
    uint32_t len = 0;
    put_leb(ints, &len, 100000);
    put_leb(ints, &len, (uint64_t)100000 * 9);
    for (int64_t i = 0; i < 100000; i++) {
        struct test_sink sink = test_sink_of(ints + len, 9);
        CN_CHECK(val_encode(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1000 + i}, &sink.sink) == CN_OK && sink.len == 9);
        len += 9;
    }
    val_ref large = large_of(test, FMT_TAG_LIST, (cn_slice){ints, len});
    CN_CHECK(items_read(test, &large, false, 1000) == 100000);
    large_drop(test, &large);
    static struct long_value long_one;
    long_map(&long_one, 7000);
    large = large_of(test, FMT_TAG_MAP, (cn_slice){long_one.bytes, long_one.len});
    CN_CHECK(items_read(test, &large, true, 0) == 7000);
    CN_CHECK(val_items_open(&items, &large, nullptr) == CN_ERR_ARGUMENT);
    large_drop(test, &large);
    val_ref text = lit("'a'");
    CN_CHECK(val_items_open(&items, &text, nullptr) == CN_ERR_TYPE);
    CN_CHECK(tmp_test_balanced(test, 0));
}

/* Items of inline and large lists and maps, one per call, a 100,000-item list among them. */
CN_TEST(s_val_items)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    test.ctx.runtime = test.base.runtime;
    CN_CHECK(buf_test_run(&test.base, 1, items_body, &test));
    tmp_test_stop(&test);
}

/* Big buffers for values past an inline one, their keys, and keys read back. */
enum { HUGE_TEXT = 2 << 20, BIG_BYTES = HUGE_TEXT + (1 << 16) };
static uint8_t big_value[BIG_BYTES];
static uint8_t big_want[BIG_BYTES];
static uint8_t big_got[BIG_BYTES];

static void leb_put(uint8_t *out, uint64_t *len, uint64_t value)
{
    base_wcursor cur = {out + *len, out + *len + 10};
    bool ok = base_wr_leb128(&cur, value);
    CN_ASSERT(ok);
    *len = (uint64_t)(cur.p - out);
}

/* Rank byte of value's key start. */
static uint8_t rank_of(const char *text)
{
    uint8_t key[16];
    val_ref value = lit(text);
    uint32_t len = lit_key(&value, key, sizeof key);
    CN_ASSERT(len > 0);
    return key[0];
}

/* Appends the encoding of a string of n - 1 'a' then last, in pieces. */
static bool string_append(struct val_builder *builder, uint64_t n, uint8_t last)
{
    static uint8_t piece[1 << 16];
    uint8_t head[16];
    base_wcursor cur = {head, head + sizeof head};
    if (!fmt_value_head_encode(&(struct fmt_value_head){.count = n, .tag = FMT_TAG_STRING}, &cur) ||
        val_builder_append(builder, (cn_slice){head, (uint64_t)(cur.p - head)}) != CN_OK)
        return false;
    for (uint64_t done = 0; done < n;) {
        uint32_t take = n - done < sizeof piece ? (uint32_t)(n - done) : (uint32_t)sizeof piece;
        memset(piece, 'a', take);
        if (done + take == n) piece[take - 1] = last;
        if (val_builder_append(builder, (cn_slice){piece, take}) != CN_OK) return false;
        done += take;
    }
    return true;
}

/* The key of that string: its rank, its bytes, then 0x00 0x00. */
static void string_key(uint8_t *key, uint64_t *len, uint64_t n, uint8_t last)
{
    key[(*len)++] = rank_of("'a'");
    memset(key + *len, 'a', n);
    *len += n;
    key[*len - 1] = last;
    key[(*len)++] = 0;
    key[(*len)++] = 0;
}

static void lit_append(struct val_builder *builder, const char *text, uint8_t *key, uint64_t *key_len, int *failed)
{
    uint8_t bytes[64];
    uint32_t len = 0;
    val_ref value = lit(text);
    CN_CHECK(lit_encode(text, bytes, sizeof bytes, &len) &&
             val_builder_append(builder, (cn_slice){bytes, len}) == CN_OK);
    *key_len += lit_key(&value, key + *key_len, 64);
}

static void key_append(struct val_builder *builder, const char *name, uint8_t *key, uint64_t *key_len, int *failed)
{
    uint8_t bytes[16];
    uint64_t len = 0;
    leb_put(bytes, &len, strlen(name));
    memcpy(bytes + len, name, strlen(name));
    CN_CHECK(val_builder_append(builder, (cn_slice){bytes, len + strlen(name)}) == CN_OK);
    key[(*key_len)++] = 0x01;
    memcpy(key + *key_len, name, strlen(name));
    *key_len += strlen(name);
    key[(*key_len)++] = 0;
    key[(*key_len)++] = 0;
}

/* A list of three 50 KB strings that end in last, last + 1 and last + 2, and its key. */
static void three_texts(struct tmp_test *test, uint8_t last, val_ref *out, uint64_t *key_len, int *failed)
{
    struct val_builder builder;
    *key_len = 0;
    big_want[(*key_len)++] = rank_of("[]");
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_LIST) == CN_OK);
    for (uint8_t i = 0; i < 3; i++) {
        CN_CHECK(string_append(&builder, 50000, (uint8_t)(last + i)));
        big_want[(*key_len)++] = 0x01;
        string_key(big_want, key_len, 50000, (uint8_t)(last + i));
    }
    big_want[(*key_len)++] = 0;
    CN_CHECK(val_builder_finish(&builder, out) == CN_OK && out->tag == FMT_TAG_LOB_REF);
    val_builder_close(&builder);
}

/* A map {a: 1, big: a 2 MB string ending in last, m: [two 1,500-byte strings], z: [1]} and its key. */
static void huge_map(struct tmp_test *test, uint8_t last, val_ref *out, uint64_t *key_len, int *failed)
{
    struct val_builder builder;
    *key_len = 0;
    big_want[(*key_len)++] = rank_of("{}");
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_MAP) == CN_OK);
    key_append(&builder, "a", big_want, key_len, failed);
    lit_append(&builder, "1", big_want, key_len, failed);
    key_append(&builder, "big", big_want, key_len, failed);
    CN_CHECK(string_append(&builder, HUGE_TEXT, last));
    string_key(big_want, key_len, HUGE_TEXT, last);
    key_append(&builder, "m", big_want, key_len, failed);
    uint8_t head[16];
    uint64_t head_len = 0;
    head[head_len++] = FMT_TAG_LIST;
    leb_put(head, &head_len, 2);
    leb_put(head, &head_len, (uint64_t)2 * (3 + 1500));
    CN_CHECK(val_builder_append(&builder, (cn_slice){head, head_len}) == CN_OK);
    big_want[(*key_len)++] = rank_of("[]");
    for (uint8_t i = 0; i < 2; i++) {
        CN_CHECK(string_append(&builder, 1500, (uint8_t)('b' + i)));
        big_want[(*key_len)++] = 0x01;
        string_key(big_want, key_len, 1500, (uint8_t)('b' + i));
    }
    big_want[(*key_len)++] = 0;
    key_append(&builder, "z", big_want, key_len, failed);
    lit_append(&builder, "[1]", big_want, key_len, failed);
    big_want[(*key_len)++] = 0;
    CN_CHECK(val_builder_finish(&builder, out) == CN_OK && out->tag == FMT_TAG_LOB_REF);
    val_builder_close(&builder);
}

/* A map of four 1,530-byte keys, each to a 10-byte string: the first key sits in the window, and the others run past
 * its end. */
static void long_keys(struct tmp_test *test, val_ref *out, int *failed)
{
    static uint8_t entry[1532 + 12];
    uint32_t len = 0;
    struct val_builder builder;
    put_leb(entry, &len, 1530);
    memset(entry + len, '~', 1530);
    len += 1530;
    put_bytes(entry, &len, (const uint8_t[]){FMT_TAG_STRING, 10}, 2);
    put_bytes(entry, &len, "0123456789", 10);
    CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_MAP) == CN_OK);
    for (uint8_t i = 0; i < 4; i++) {
        entry[1531] = (uint8_t)('a' + i);
        CN_CHECK(val_builder_append(&builder, (cn_slice){entry, len}) == CN_OK);
    }
    CN_CHECK(val_builder_finish(&builder, out) == CN_OK && out->tag == FMT_TAG_LOB_REF);
    val_builder_close(&builder);
}

/* A decimal item of n limbs, where the top one is top and the others are low. */
static void decimal_put(uint8_t *out, uint32_t *len, uint32_t n, uint32_t low, uint32_t top)
{
    put_bytes(out, len, (const uint8_t[]){FMT_TAG_DECIMAL, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 10);
    put_leb(out, len, n);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t limb = i + 1 < n ? low : top;
        put_bytes(out, len,
                  (const uint8_t[]){(uint8_t)limb, (uint8_t)(limb >> 8), (uint8_t)(limb >> 16), (uint8_t)(limb >> 24)},
                  4);
    }
}

/* What a builder of kind tag that holds bytes finishes with. */
static cn_status built(struct tmp_test *test, uint8_t tag, const uint8_t *bytes, uint32_t len)
{
    struct val_builder builder;
    val_ref out;
    cn_status status = val_builder_init(&builder, &test->ctx, tag);
    CN_ASSERT(status == CN_OK);
    status = val_builder_append(&builder, (cn_slice){bytes, len});
    if (status == CN_OK) status = val_builder_finish(&builder, &out);
    if (status == CN_OK && out.tag == FMT_TAG_LOB_REF) large_drop(test, &out);
    val_builder_close(&builder);
    return status;
}

/* The Cypher key of value matches big_want. */
static bool key_is(struct tmp_test *test, const val_ref *value, uint64_t want_len)
{
    struct test_sink sink = test_sink_of(big_got, sizeof big_got);
    return val_key(value, VAL_CMP_CYPHER, test->ctx.pool, &sink.sink) == CN_OK && sink.len == want_len &&
           memcmp(big_got, big_want, want_len) == 0;
}

/* The last value read is a string of n - 1 'a' then last, read back in pieces of piece bytes. */
static bool text_is(const struct val_items *items, uint64_t n, uint8_t last, uint32_t piece)
{
    uint64_t off = 0;
    for (uint32_t got = 1; got != 0; off += got) {
        if (val_items_read(items, false, off, big_got, piece, &got) != CN_OK) return false;
        for (uint32_t i = 0; i < got; i++)
            if (big_got[i] != (off + i + 1 == n ? last : 'a')) return false;
    }
    return off == n;
}

/* Reads the whole content of a string through a reader. */
static uint64_t read_all(struct tmp_test *test, const val_ref *value)
{
    struct val_reader reader;
    uint64_t len = 0;
    uint32_t got = 0;
    if (val_reader_open(&reader, value, &test->ctx) != CN_OK) return UINT64_MAX;
    for (cn_status status = CN_OK; status == CN_OK; len += got) {
        status = val_reader_read(&reader, big_got + len, 1 << 16, &got);
        if (status != CN_OK && status != CN_EOF) return UINT64_MAX;
    }
    return len;
}

static void long_items_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    large_ctx.pool = test->ctx.pool;
    static struct val_items items;
    static struct val_items child;
    val_ref key;
    val_ref item;
    uint64_t key_len = 0;
    uint64_t other_len = 0;
    int8_t tri = 0;
    int8_t ord = 0;
    uint8_t rel = 0;
    // Three 50 KB strings: built, read back in pieces, keyed, equal to a copy and ordered by their last byte.
    val_ref texts;
    val_ref copy;
    val_ref other;
    three_texts(test, 'b', &texts, &key_len, failed);
    CN_CHECK(key_is(test, &texts, key_len));
    CN_CHECK(val_items_open(&items, &texts, test->ctx.pool) == CN_OK);
    for (uint8_t i = 0; i < 3; i++) {
        CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.tag == FMT_TAG_NULL);
        CN_CHECK(item.tag == FMT_TAG_STRING && item.u.s.ptr == nullptr && item.u.s.len == 50000);
        CN_CHECK(text_is(&items, 50000, (uint8_t)('b' + i), 4096));
    }
    CN_CHECK(val_items_next(&items, &key, &item) == CN_EOF);
    three_texts(test, 'b', &copy, &other_len, failed);
    three_texts(test, 'c', &other, &other_len, failed);
    CN_CHECK(val_equal(&texts, &copy, VAL_CMP_CYPHER, &large_ctx, &tri) == CN_OK && tri == 1);
    CN_CHECK(val_compare(&texts, &other, VAL_CMP_CYPHER, &large_ctx, &ord, &rel) == CN_OK && ord == -1 &&
             rel == VAL_REL_LT);
    large_drop(test, &texts);
    large_drop(test, &copy);
    large_drop(test, &other);
    // A map with a 2 MB value and a long nested list, which opens as its own items.
    val_ref map;
    huge_map(test, 'z', &map, &key_len, failed);
    CN_CHECK(key_is(test, &map, key_len));
    CN_CHECK(val_items_open(&items, &map, test->ctx.pool) == CN_OK);
    CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.u.s.len == 1 && item.u.i == 1);
    CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.u.s.len == 3 && memcmp(key.u.s.ptr, "big", 3) == 0);
    CN_CHECK(item.tag == FMT_TAG_STRING && item.u.s.ptr == nullptr && item.u.s.len == HUGE_TEXT);
    CN_CHECK(text_is(&items, HUGE_TEXT, 'z', 1 << 16));
    uint32_t got = 0;
    CN_CHECK(val_items_read(&items, true, 1, big_got, 8, &got) == CN_OK && got == 2 && memcmp(big_got, "ig", 2) == 0);
    CN_CHECK(val_items_read(&items, false, HUGE_TEXT + 1, big_got, 8, &got) == CN_ERR_ARGUMENT);
    CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.u.s.ptr[0] == 'm' && item.tag == FMT_TAG_LIST &&
             item.u.s.ptr == nullptr);
    CN_CHECK(val_items_open_item(&child, &items) == CN_OK);
    for (uint8_t i = 0; i < 2; i++) {
        CN_CHECK(val_items_next(&child, &key, &item) == CN_OK && item.u.s.ptr == nullptr && item.u.s.len == 1500);
        CN_CHECK(text_is(&child, 1500, (uint8_t)('b' + i), 700));
    }
    CN_CHECK(val_items_next(&child, &key, &item) == CN_EOF);
    CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.u.s.ptr[0] == 'z' && item.tag == FMT_TAG_LIST);
    CN_CHECK(val_items_open_item(&child, &items) == CN_OK);
    CN_CHECK(val_items_next(&child, &key, &item) == CN_OK && item.u.i == 1 &&
             val_items_next(&child, &key, &item) == CN_EOF);
    CN_CHECK(val_items_read(&items, true, 0, big_got, 8, &got) == CN_OK && got == 1 && big_got[0] == 'z');
    CN_CHECK(val_items_next(&items, &key, &item) == CN_EOF);
    CN_CHECK(val_items_read(&items, true, 0, big_got, 8, &got) == CN_ERR_TYPE);
    huge_map(test, 'z', &copy, &other_len, failed);
    huge_map(test, 'y', &other, &other_len, failed);
    CN_CHECK(val_equal(&map, &copy, VAL_CMP_CYPHER, &large_ctx, &tri) == CN_OK && tri == 1);
    CN_CHECK(val_compare(&map, &other, VAL_CMP_CYPHER, &large_ctx, &ord, &rel) == CN_OK && ord == 1 &&
             rel == VAL_REL_GT);
    large_drop(test, &map);
    large_drop(test, &copy);
    large_drop(test, &other);
    // Two long decimals in one list each read their own limbs. A limb of 10^9, a literal's direction past right to left
    // and long map keys out of order are refused.
    static uint8_t built_items[4000];
    uint32_t used = 0;
    decimal_put(built_items, &used, 301, 0, 1);
    decimal_put(built_items, &used, 280, 1, 1);
    CN_CHECK(built(test, FMT_TAG_LIST, built_items, used) == CN_OK);
    used = 0;
    decimal_put(built_items, &used, 280, 1000000000, 1);
    CN_CHECK(built(test, FMT_TAG_LIST, built_items, used) == CN_ERR_ARGUMENT);
    used = 0;
    put_bytes(built_items, &used, (const uint8_t[]){FMT_TAG_RDF_LITERAL}, 1);
    put_leb(built_items, &used, 1100);
    memset(built_items + used, 'a', 1100);
    used += 1100;
    put_bytes(built_items, &used, (const uint8_t[]){7, 0, 0, 0, 0, 0, 0, 0, 2, 'f', 'r', FMT_DIR_RTL + 1}, 12);
    CN_CHECK(built(test, FMT_TAG_LIST, built_items, used) == CN_ERR_ARGUMENT);
    used = 0;
    put_bytes(built_items, &used, (const uint8_t[]){1, 'b', FMT_TAG_STRING}, 3);
    put_leb(built_items, &used, 1100);
    memset(built_items + used, 'a', 1100);
    used += 1100;
    put_bytes(built_items, &used, (const uint8_t[]){1, 'a', FMT_TAG_NULL}, 3);
    CN_CHECK(built(test, FMT_TAG_MAP, built_items, used) == CN_ERR_ARGUMENT);
    long_keys(test, &map, failed);
    CN_CHECK(val_items_open(&items, &map, test->ctx.pool) == CN_OK);
    for (uint8_t i = 0; i < 4; i++) {
        CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.u.s.ptr == nullptr && key.u.s.len == 1530 &&
                 item.u.s.len == 10);
        CN_CHECK(val_items_read(&items, true, 1529, big_got, 8, &got) == CN_OK && got == 1 && big_got[0] == 'a' + i);
    }
    CN_CHECK(val_items_next(&items, &key, &item) == CN_EOF);
    large_drop(test, &map);
    // 300 short keys, one append each: a map that is large only by its number of entries.
    struct val_builder many;
    CN_CHECK(val_builder_init(&many, &test->ctx, FMT_TAG_MAP) == CN_OK);
    for (uint32_t i = 0; i < 300; i++) {
        const uint8_t entry[6] = {
            3, (uint8_t)('0' + i / 100), (uint8_t)('0' + i / 10 % 10), (uint8_t)('0' + i % 10), FMT_TAG_STRING, 0};
        CN_CHECK(val_builder_append(&many, (cn_slice){entry, sizeof entry}) == CN_OK);
    }
    CN_CHECK(val_builder_finish(&many, &map) == CN_OK && map.tag == FMT_TAG_LOB_REF);
    val_builder_close(&many);
    CN_CHECK(val_items_open(&items, &map, test->ctx.pool) == CN_OK);
    for (uint32_t i = 0; i < 300; i++)
        CN_CHECK(val_items_next(&items, &key, &item) == CN_OK && key.u.s.len == 3 && item.tag == FMT_TAG_STRING);
    CN_CHECK(val_items_next(&items, &key, &item) == CN_EOF);
    large_drop(test, &map);
    // At 04's threshold: 999 encoded bytes after the tag stay inline, while 1,000 and 3,010 are large, each being the
    // encoding after its tag. A large string written this way reads back.
    static const uint64_t sizes[] = {997, 998, 3008};
    for (uint32_t i = 0; i < 3; i++) {
        struct val_builder builder;
        val_ref out;
        CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_STRING) == CN_OK);
        memset(big_value, 'a', sizes[i]);
        CN_CHECK(val_builder_append(&builder, (cn_slice){big_value, sizes[i]}) == CN_OK);
        CN_CHECK(val_builder_finish(&builder, &out) == CN_OK && (out.tag == FMT_TAG_LOB_REF) == (i > 0));
        if (i > 0) {
            const lob_loc *loc = (const lob_loc *)(const void *)out.u.raw;
            uint8_t head[4] = {FMT_TAG_STRING};
            CN_CHECK(loc->lob.len == sizes[i] + 2 &&
                     lob_read(test->ctx.pool, nullptr, loc, 0, head + 1, 2, &got) == CN_OK && got == 2);
            base_cursor cur = {head, head + 3};
            struct fmt_value_head vhead;
            CN_CHECK(fmt_value_head_decode(&cur, &vhead) && vhead.count == sizes[i] && cur.p == head + 3);
            CN_CHECK(read_all(test, &out) == sizes[i] && memcmp(big_got, big_value, sizes[i]) == 0);
            lob_drop_temp(&test->ctx, loc);
        }
        val_builder_close(&builder);
        val_ref written = large_of(test, FMT_TAG_STRING, (cn_slice){big_value, sizes[i]});
        CN_CHECK(read_all(test, &written) == sizes[i]);
        large_drop(test, &written);
    }
    CN_CHECK(tmp_test_balanced(test, 0));
}

/* Lists and maps of items past an inline value: built, read in pieces, keyed and compared; and 04's threshold. */
CN_TEST(s_val_long_items)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    test.ctx.runtime = test.base.runtime;
    CN_CHECK(buf_test_run(&test.base, 1, long_items_body, &test));
    tmp_test_stop(&test);
}

/* Lists nested depth deep: each level holds width items from item, with its child at child_at among them, and the
 * innermost one holds a string of leaf bytes that ends in last when leaf is not 0. */
struct nest {
    uint32_t depth;
    uint32_t width;
    uint32_t child_at;
    uint64_t leaf;
    uint8_t last;
    uint8_t variant;
    val_ref (*item)(uint32_t level, uint32_t index, uint8_t variant);
};

static uint64_t leb_size(uint64_t value)
{
    uint64_t size = 1;
    for (; value >= 128; value >>= 7) size++;
    return size;
}

static void item_put(const struct nest *nest, uint32_t level, uint32_t index, uint64_t *len, uint64_t *key_len)
{
    val_ref value = nest->item(level, index, nest->variant);
    struct test_sink sink = test_sink_of(big_value + *len, 16);
    cn_status status = val_encode(&value, &sink.sink);
    CN_ASSERT(status == CN_OK);
    *len += sink.len;
    big_want[(*key_len)++] = 0x01;
    *key_len += lit_key(&value, big_want + *key_len, 64);
}

/* Writes the nest into big_value as the content of a large list, and its key into big_want. */
static val_ref nest_of(struct tmp_test *test, const struct nest *nest, uint64_t *key_len)
{
    static uint64_t bodies[1024];
    uint64_t len = 0;
    uint64_t inner = nest->leaf == 0 ? 0 : 1 + leb_size(nest->leaf) + nest->leaf;
    for (uint32_t level = nest->depth; level-- > 0;) {
        uint64_t body = inner;
        for (uint32_t i = 0; i < nest->width; i++) {
            val_ref value = nest->item(level, i, nest->variant);
            struct test_sink sink = test_sink_of(big_value, 16);
            cn_status status = val_encode(&value, &sink.sink);
            CN_ASSERT(status == CN_OK);
            body += sink.len;
        }
        bodies[level] = body;
        inner = 1 + leb_size(nest->width + (inner != 0)) + leb_size(body) + body;
    }
    *key_len = 0;
    for (uint32_t level = 0; level < nest->depth; level++) {
        bool inner_item = level + 1 < nest->depth || nest->leaf != 0;
        if (level > 0) {
            big_value[len++] = FMT_TAG_LIST;
            big_want[(*key_len)++] = 0x01;
        }
        leb_put(big_value, &len, nest->width + inner_item);
        leb_put(big_value, &len, bodies[level]);
        big_want[(*key_len)++] = rank_of("[]");
        for (uint32_t i = 0; i < nest->child_at; i++) item_put(nest, level, i, &len, key_len);
    }
    if (nest->leaf != 0) {
        big_value[len++] = FMT_TAG_STRING;
        leb_put(big_value, &len, nest->leaf);
        memset(big_value + len, 'a', nest->leaf);
        len += nest->leaf;
        big_value[len - 1] = nest->last;
        big_want[(*key_len)++] = 0x01;
        string_key(big_want, key_len, nest->leaf, nest->last);
    }
    for (uint32_t level = nest->depth; level-- > 0;) {
        for (uint32_t i = nest->child_at; i < nest->width; i++) item_put(nest, level, i, &len, key_len);
        big_want[(*key_len)++] = 0;
    }
    return large_of(test, FMT_TAG_LIST, (cn_slice){big_value, len});
}

static val_ref counted(uint32_t level, uint32_t index, uint8_t)
{
    return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)level * 10000 + index};
}

/* Null at even levels and variant at odd ones, or the other way round for variants above 2. */
static val_ref alternating(uint32_t level, uint32_t, uint8_t variant)
{
    bool null = (level % 2 == 0) == (variant <= 2);
    return null ? (val_ref){.tag = FMT_TAG_NULL} : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = variant % 3 + 1};
}

/* The page fixes of keying value, or 0 unless the key matches big_want. */
static uint64_t key_fixes(struct tmp_test *test, const val_ref *value, uint64_t want_len)
{
    struct buf_stats before;
    struct buf_stats after;
    buf_stats_read(test->ctx.pool, &before);
    bool same = key_is(test, value, want_len);
    buf_stats_read(test->ctx.pool, &after);
    return same ? after.hits + after.misses - before.hits - before.misses : 0;
}

static void deep_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    uint64_t key_len = 0;
    uint64_t other_len = 0;
    int8_t tri = 0;
    int8_t ord = 0;
    uint8_t rel = 0;
    large_ctx.pool = test->ctx.pool;
    // 200 deep around a 5 KB string: keyed, equal to a copy, ordered by the last byte of the string.
    struct nest chain = {.depth = 200, .width = 1, .leaf = 5000, .last = 'q', .item = counted};
    val_ref deep = nest_of(test, &chain, &key_len);
    CN_CHECK(key_fixes(test, &deep, key_len) > 0);
    val_ref copy = nest_of(test, &chain, &other_len);
    chain.last = 'r';
    val_ref later = nest_of(test, &chain, &other_len);
    CN_CHECK(val_equal(&deep, &copy, VAL_CMP_CYPHER, &large_ctx, &tri) == CN_OK && tri == 1);
    CN_CHECK(val_compare(&deep, &later, VAL_CMP_CYPHER, &large_ctx, &ord, &rel) == CN_OK && ord == -1 &&
             rel == VAL_REL_LT);
    large_drop(test, &deep);
    large_drop(test, &copy);
    large_drop(test, &later);
    // Wide and deep: 100 levels of 1,000 items rescan the 68 levels above the kept frames three times, so keying reads
    // the value at most 1 + 99 / 32 = 4 times, against once for 25 levels of 4,000 items of the same size.
    struct nest wide = {.depth = 100, .width = 999, .child_at = 500, .item = counted};
    struct nest flat = {.depth = 25, .width = 3999, .child_at = 2000, .item = counted};
    deep = nest_of(test, &wide, &key_len);
    uint64_t deep_fixes = key_fixes(test, &deep, key_len);
    large_drop(test, &deep);
    val_ref shallow = nest_of(test, &flat, &key_len);
    uint64_t flat_fixes = key_fixes(test, &shallow, key_len);
    large_drop(test, &shallow);
    CN_CHECK(flat_fixes > 0 && deep_fixes <= 4 * flat_fixes + flat_fixes / 10);
    // 1,000 levels whose outcomes alternate: null pairs, then 1 against 2. Equality is false, the order follows the
    // first unequal pair, and the relation the first decided pair, null here; with 1 against 2 first it is less.
    static const uint8_t variants[2][2] = {{0, 1}, {3, 4}};
    static const uint8_t rels[2] = {VAL_REL_NULL, VAL_REL_LT};
    for (uint32_t i = 0; i < 2; i++) {
        struct nest left = {.depth = 1000, .width = 1, .child_at = 1, .variant = variants[i][0], .item = alternating};
        struct nest right = left;
        right.variant = variants[i][1];
        val_ref first = nest_of(test, &left, &key_len);
        CN_CHECK(key_fixes(test, &first, key_len) > 0);
        val_ref second = nest_of(test, &right, &other_len);
        CN_CHECK(val_equal(&first, &second, VAL_CMP_CYPHER, &large_ctx, &tri) == CN_OK && tri == 0);
        CN_CHECK(val_compare(&first, &second, VAL_CMP_CYPHER, &large_ctx, &ord, &rel) == CN_OK && ord == -1 &&
                 rel == rels[i]);
        CN_CHECK(val_compare(&second, &first, VAL_CMP_GREMLIN, &large_ctx, &ord, &rel) == CN_OK && ord == 1 &&
                 rel == VAL_REL_NULL);
        large_drop(test, &first);
        large_drop(test, &second);
    }
    CN_CHECK(tmp_test_balanced(test, 0));
}

/* Large values nested past the kept deep frames: 200 deep, wide and deep within its read bound, and 1,000 levels of
 * alternating outcomes. */
CN_TEST(s_val_deep)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    test.ctx.runtime = test.base.runtime;
    CN_CHECK(buf_test_run(&test.base, 1, deep_body, &test));
    tmp_test_stop(&test);
}

extern uint32_t val_test_refuse;

/* A builder refused a page anywhere: the refusal once, then the end of the statement, never a value with a hole. */
static void refused_body(void *arg, uint32_t, int *failed)
{
    enum : uint32_t { PIECE = 400, PIECES = 6 };
    struct tmp_test *test = arg;
    static uint8_t text[PIECE];
    memset(text, 'a', sizeof text);
    uint32_t ended = 0;
    bool refused = true;
    for (uint32_t at = 1; refused; at++) {
        struct val_builder builder;
        val_ref out = {0};
        val_test_refuse = 0;
        CN_CHECK(val_builder_init(&builder, &test->ctx, FMT_TAG_STRING) == CN_OK);
        val_test_refuse = at;
        cn_status status = CN_OK;
        for (uint32_t i = 0; i < PIECES && status == CN_OK; i++) {
            status = val_builder_append(&builder, (cn_slice){text, PIECE});
            if (status == CN_ERR_NO_FRAME) status = val_builder_append(&builder, (cn_slice){text, PIECE});
        }
        if (status == CN_OK) status = val_builder_finish(&builder, &out);
        if (status == CN_ERR_NO_FRAME) status = val_builder_finish(&builder, &out);
        refused = val_test_refuse == 0;
        CN_CHECK(refused ? status == CN_ERR_MEMORY_LIMIT : status == CN_OK);
        ended += refused;
        val_test_refuse = 0;
        val_builder_close(&builder);
        if (status == CN_OK) {
            CN_CHECK(large_is(&out, FMT_TAG_STRING, PIECE * PIECES));
            lob_drop_temp(&test->ctx, (const lob_loc *)(const void *)out.u.raw);
        }
    }
    CN_CHECK(ended > PIECES);
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(u_val_builder_refused)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    test.ctx.runtime = test.base.runtime;
    CN_CHECK(buf_test_run(&test.base, 1, refused_body, &test));
    tmp_test_stop(&test);
}
