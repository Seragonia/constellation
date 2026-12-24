#include "exec_internal.h"
#include "exec_regex.h"

#include <math.h>
#include <stdio.h>

/* openCypher's scalar functions over lists, strings, numbers, conversions, graph values and paths. */

enum : uint32_t {
    CY = 1u << 1 | 1u << 2, /* openCypher and GQL */
    GQ = 1u << 6,           /* GraphQL */
    GR = 1u << 4,           /* Gremlin */
    T_NUM = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT,
    T_INT = 1u << FMT_TAG_INTEGER,
    T_FLOAT = 1u << FMT_TAG_FLOAT,
    T_STR = 1u << FMT_TAG_STRING,
    T_LIST = 1u << FMT_TAG_LIST,
    T_MAP = 1u << FMT_TAG_MAP,
    T_BOOL = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE,
    T_NODE = 1u << FMT_TAG_NODE,
    T_REL = 1u << FMT_TAG_RELATIONSHIP,
    T_PATH = 1u << FMT_TAG_PATH,
    T_NULL = 1u << FMT_TAG_NULL,
    T_ANY = PLAN_TYPE_ANY_TAGS,
    NODE_BYTES = 16,
    REL_BYTES = 40,
    STEP_BYTES = REL_BYTES + 1 + NODE_BYTES,
};

/* A large list's or map's item count, read from its head. */
static cn_status item_count(struct exec_ctx *ctx, const val_ref *value, uint64_t *count)
{
    if (value->tag != FMT_TAG_LOB_REF) {
        base_cursor cur = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
        return base_rd_leb128(&cur, count) ? CN_OK : CN_ERR_INTERNAL;
    }
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    uint8_t head[10];
    uint32_t got = 0;
    CN_TRY(lob_read(ctx->run.pool, nullptr, loc, 0, head, loc->lob.len < 10 ? (uint32_t)loc->lob.len : 10, &got));
    base_cursor cur = {head, head + got};
    return base_rd_leb128(&cur, count) ? CN_OK : CN_ERR_CORRUPT_TEMP;
}

static cn_status fn_size(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint64_t count = 0;
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_LIST) {
        CN_TRY(item_count(ctx, &args[0], &count));
    } else if (tag == FMT_TAG_STRING) {
        struct fn_text text;
        CN_TRY(fn_text_open(&text, ctx, &args[0]));
        CN_TRY(fn_cp_count(&text, &count));
    } else {
        return fn_type_error(ctx);
    }
    *out = val_int((int64_t)count);
    return CN_OK;
}

static cn_status path_steps(struct exec_ctx *ctx, const val_ref *path, uint64_t *steps)
{
    return item_count(ctx, path, steps);
}

static cn_status fn_length(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    if (fn_tag(&args[0]) != FMT_TAG_PATH) return fn_size(ctx, args, n, out);
    uint64_t steps = 0;
    CN_TRY(path_steps(ctx, &args[0], &steps));
    *out = val_int((int64_t)steps);
    return CN_OK;
}

/* head, last: the first or last item, or null for an empty list. */
static cn_status list_end(struct exec_ctx *ctx, const val_ref *list, bool last, val_ref *out)
{
    struct fn_iter iter;
    val_ref key, item;
    cn_status status = fn_iter_open(&iter, ctx, list);
    if (status == CN_ERR_TYPE || iter.tag != FMT_TAG_LIST) return fn_type_error(ctx);
    CN_TRY(status);
    *out = val_null();
    while ((status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        *out = item;
        if (!last) break;
    }
    if (status == CN_EOF || status == CN_OK) status = iter.items != nullptr ? exec_value_keep(ctx, out) : CN_OK;
    fn_iter_close(&iter);
    return status;
}

static cn_status fn_head(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return list_end(ctx, &args[0], false, out);
}

static cn_status fn_last(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return list_end(ctx, &args[0], true, out);
}

static cn_status fn_tail(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter iter;
    struct fn_out result;
    val_ref key, item;
    cn_status status = fn_iter_open(&iter, ctx, &args[0]);
    if (status == CN_ERR_TYPE || iter.tag != FMT_TAG_LIST) return fn_type_error(ctx);
    CN_TRY(status);
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    for (uint64_t i = 0; status == CN_OK; i++) {
        status = fn_iter_next(&iter, &key, &item);
        if (status == CN_OK && i >= 1) status = fn_out_item(&result, &item);
    }
    fn_iter_close(&iter);
    if (status == CN_OK || status == CN_EOF) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* A list in backward order. Each item i of n is read by its own walk, so any length works in fixed memory; short lists
 * are walked once. */
static cn_status list_reverse(struct exec_ctx *ctx, const val_ref *list, val_ref *out)
{
    uint64_t count = 0;
    CN_TRY(item_count(ctx, list, &count));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (uint64_t i = count; i-- > 0 && status == CN_OK;) {
        struct fn_iter iter;
        val_ref key, item;
        status = fn_iter_open(&iter, ctx, list);
        for (uint64_t k = 0; k <= i && status == CN_OK; k++) status = fn_iter_next(&iter, &key, &item);
        if (status == CN_OK) status = fn_out_item(&result, &item);
        fn_iter_close(&iter);
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status string_reverse(struct exec_ctx *ctx, const val_ref *value, val_ref *out)
{
    struct fn_text text;
    CN_TRY(fn_text_open(&text, ctx, value));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = CN_OK;
    uint8_t window[260];
    for (uint64_t end = text.len; end > 0 && status == CN_OK;) {
        uint32_t n = end < 256 ? (uint32_t)end : 256;
        status = fn_text_at(&text, end - n, window, n);
        uint32_t stop = 0; /* a cut character is read again with the next window */
        if (end - n > 0)
            while (stop < n && stop < 4 && (window[stop] & 0xC0) == 0x80) stop++;
        for (uint32_t pos = n; pos > stop && status == CN_OK;) {
            uint32_t start = pos - 1;
            while (start > stop && (window[start] & 0xC0) == 0x80) start--;
            status = fn_out_add(&result, window + start, pos - start);
            pos = start;
        }
        end -= n - stop;
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_reverse(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_LIST) return list_reverse(ctx, &args[0], out);
    if (tag == FMT_TAG_STRING) return string_reverse(ctx, &args[0], out);
    return fn_type_error(ctx);
}

/* Gremlin's length() accepts only a string; a list is an error. */
static cn_status gr_length(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    if (fn_tag(&args[0]) != FMT_TAG_STRING) return fn_type_error(ctx);
    return fn_size(ctx, args, n, out);
}

/* Gremlin's reverse() leaves any other value unchanged. */
static cn_status gr_reverse(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_OBJECT_PATH) return list_reverse(ctx, args, out);
    if (tag == FMT_TAG_LIST || tag == FMT_TAG_STRING) return fn_reverse(ctx, args, n, out);
    *out = args[0];
    return CN_OK;
}

cn_status fn_range(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    for (uint32_t i = 0; i < n; i++)
        if (args[i].tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
    int64_t from = args[0].u.i, upto = args[1].u.i, step = n == 3 ? args[2].u.i : 1;
    if (step == 0) return fn_value_error(ctx);
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (int64_t value = from; status == CN_OK && (step > 0 ? value <= upto : value >= upto);) {
        val_ref item = val_int(value);
        status = fn_out_item(&result, &item);
        if (ckd_add(&value, value, step)) break;
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status key_list(struct exec_ctx *ctx, const val_ref *map, val_ref *out)
{
    struct fn_iter iter;
    struct fn_out result;
    val_ref key, item;
    CN_TRY(fn_iter_open(&iter, ctx, map));
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    while (status == CN_OK) {
        status = fn_iter_next(&iter, &key, &item);
        if (status == CN_OK) status = fn_out_item(&result, &key);
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_keys(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_NODE || tag == FMT_TAG_RELATIONSHIP) {
        val_ref props = {.tag = FMT_TAG_NULL};
        CN_TRY(fn_element_props(ctx, &args[0], false, &props));
        return key_list(ctx, &props, out);
    }
    if (tag != FMT_TAG_MAP) return fn_type_error(ctx);
    return key_list(ctx, &args[0], out);
}

/* Conversions */

struct out_sink {
    struct val_sink base;
    struct fn_out *out;
};

static cn_status out_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return fn_out_add(((struct out_sink *)(void *)sink)->out, bytes, n);
}

static cn_status fn_to_string(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_STRING) {
        *out = args[0];
        return CN_OK;
    }
    if (tag == FMT_TAG_LIST || tag == FMT_TAG_MAP || tag == FMT_TAG_NODE || tag == FMT_TAG_RELATIONSHIP ||
        tag == FMT_TAG_PATH || args[0].tag == FMT_TAG_LOB_REF)
        return fn_type_error(ctx);
    struct fn_out result;
    struct out_sink sink = {{out_write}, &result};
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = val_text(&args[0], VAL_TEXT_PLAIN, &sink.base);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status == CN_ERR_TYPE ? fn_type_error(ctx) : status;
}

/* The content of a string when it is short enough to parse as a number; longer text is never accepted as a number. */
static bool short_text(const val_ref *value, cn_slice *text)
{
    if (value->tag != FMT_TAG_STRING) return false;
    *text = value->u.s;
    return true;
}

/* Whether a float truncates to an int64; NaN, the infinities and values beyond the int64 range do not. */
static bool float_fits_int(double value)
{
    static const double bound = 9223372036854775808.0;
    double whole = trunc(value);
    return whole >= -bound && whole < bound;
}

static cn_status float_to_int(struct exec_ctx *ctx, double value, val_ref *out)
{
    double whole = trunc(value);
    if (!float_fits_int(whole)) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_NUMBER_OUT_OF_RANGE, nullptr, 0);
    *out = val_int((int64_t)whole);
    return CN_OK;
}

static cn_status fn_to_integer(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    cn_slice text;
    int64_t whole = 0;
    double value = 0;
    if (args[0].tag == FMT_TAG_INTEGER) {
        *out = args[0];
        return CN_OK;
    }
    if (args[0].tag == FMT_TAG_FLOAT) return float_to_int(ctx, args[0].u.f, out);
    if (fn_tag(&args[0]) != FMT_TAG_STRING) return fn_type_error(ctx);
    *out = val_null();
    if (!short_text(&args[0], &text)) return CN_OK;
    if (fn_parse_integer(text, &whole)) {
        *out = val_int(whole);
        return CN_OK;
    }
    // An overflowing integer can round back into range as a double.
    if (!memchr(text.ptr, '.', text.len) && !memchr(text.ptr, 'e', text.len) && !memchr(text.ptr, 'E', text.len))
        return CN_OK;
    if (fn_parse_float(text, &value) && float_fits_int(value)) *out = val_int((int64_t)trunc(value));
    return CN_OK;
}

static cn_status fn_to_float(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    cn_slice text;
    double value = 0;
    if (fn_number(&args[0], &value)) {
        *out = val_float(value);
        return CN_OK;
    }
    if (fn_tag(&args[0]) != FMT_TAG_STRING) return fn_type_error(ctx);
    *out = val_null();
    if (short_text(&args[0], &text) && fn_parse_float(text, &value)) *out = val_float(value);
    return CN_OK;
}

static bool word_is(cn_slice text, const char *word)
{
    size_t len = strlen(word);
    if (text.len != len) return false;
    for (size_t i = 0; i < len; i++)
        if ((text.ptr[i] | 0x20) != word[i]) return false;
    return true;
}

static cn_status fn_to_boolean(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    cn_slice text;
    if (args[0].tag == FMT_TAG_TRUE || args[0].tag == FMT_TAG_FALSE) {
        *out = args[0];
        return CN_OK;
    }
    if (fn_tag(&args[0]) != FMT_TAG_STRING) return fn_type_error(ctx);
    *out = val_null();
    if (short_text(&args[0], &text) && (word_is(text, "true") || word_is(text, "false")))
        *out = val_bool(word_is(text, "true"));
    return CN_OK;
}

/* Strings */

static cn_status two_texts(struct exec_ctx *ctx, const val_ref *args, struct fn_text *first, struct fn_text *second,
                           bool *okay)
{
    *okay = fn_tag(&args[0]) == FMT_TAG_STRING && fn_tag(&args[1]) == FMT_TAG_STRING;
    if (!*okay) return CN_OK;
    CN_TRY(fn_text_open(first, ctx, &args[0]));
    return fn_text_open(second, ctx, &args[1]);
}

enum : uint8_t { STARTS, ENDS, CONTAINS };

static cn_status string_test(struct exec_ctx *ctx, const val_ref *args, uint8_t kind, val_ref *out)
{
    struct fn_text hay, needle;
    bool okay = false, found = false;
    uint64_t pos = 0;
    CN_TRY(two_texts(ctx, args, &hay, &needle, &okay));
    *out = val_null();
    if (!okay) return CN_OK;
    if (kind == CONTAINS) {
        CN_TRY(fn_text_find(&hay, &needle, 0, &pos));
        found = pos != UINT64_MAX;
    } else if (needle.len <= hay.len) {
        CN_TRY(fn_text_equal_at(&hay, kind == STARTS ? 0 : hay.len - needle.len, &needle, &found));
    }
    *out = val_bool(found);
    return CN_OK;
}

static cn_status fn_starts_with(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return string_test(ctx, args, STARTS, out);
}

static cn_status fn_ends_with(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return string_test(ctx, args, ENDS, out);
}

static cn_status fn_contains(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return string_test(ctx, args, CONTAINS, out);
}

/* openCypher's =~: the whole string matches the pattern, which uses Java's syntax. */
static cn_status fn_regex_match(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_text subject, pattern;
    bool found = false;
    if (fn_tag(&args[0]) != FMT_TAG_STRING || fn_tag(&args[1]) != FMT_TAG_STRING) return fn_type_error(ctx);
    CN_TRY(fn_text_open(&subject, ctx, &args[0]));
    CN_TRY(fn_text_open(&pattern, ctx, &args[1]));
    CN_TRY(exec_regex_test(ctx, EXEC_REGEX_JAVA, &pattern, nullptr, &subject, EXEC_REGEX_FULL, false, &found));
    *out = val_bool(found);
    return CN_OK;
}

/* Code points [start, start + len) of a string; len is INT64_MAX for the rest. */
static cn_status substring_of(struct exec_ctx *ctx, const val_ref *value, uint64_t start, uint64_t len, val_ref *out)
{
    struct fn_text text;
    uint64_t from = 0, upto = 0;
    CN_TRY(fn_text_open(&text, ctx, value));
    CN_TRY(fn_cp_offset(&text, start, &from));
    struct fn_cps cps;
    uint32_t code_point = 0, step = 0;
    cn_status status = CN_OK;
    fn_cps_open(&cps, &text, from);
    for (uint64_t i = 0; i < len && (status = fn_cps_next(&cps, &code_point, &step)) == CN_OK; i++) {
    }
    if (status != CN_OK && status != CN_EOF) return status;
    upto = cps.pos;
    return fn_text_piece(ctx, &text, from, upto, out);
}

static cn_status fn_substring(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    if (fn_tag(&args[0]) != FMT_TAG_STRING || args[1].tag != FMT_TAG_INTEGER ||
        (n == 3 && args[2].tag != FMT_TAG_INTEGER))
        return fn_type_error(ctx);
    if (args[1].u.i < 0 || (n == 3 && args[2].u.i < 0)) return fn_value_error(ctx);
    return substring_of(ctx, &args[0], (uint64_t)args[1].u.i, n == 3 ? (uint64_t)args[2].u.i : UINT64_MAX, out);
}

/* left and right: a null string gives null, and a null length fails (15-opencypher.md). */
static cn_status side_args(struct exec_ctx *ctx, const val_ref *args, bool *null_out)
{
    *null_out = false;
    if (args[1].tag != FMT_TAG_INTEGER) return fn_is_null(&args[1]) ? fn_value_error(ctx) : fn_type_error(ctx);
    if (args[1].u.i < 0) return fn_value_error(ctx);
    if (fn_is_null(&args[0]))
        *null_out = true;
    else if (fn_tag(&args[0]) != FMT_TAG_STRING)
        return fn_type_error(ctx);
    return CN_OK;
}

static cn_status fn_left(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool is_null = false;
    CN_TRY(side_args(ctx, args, &is_null));
    *out = val_null();
    return is_null ? CN_OK : substring_of(ctx, &args[0], 0, (uint64_t)args[1].u.i, out);
}

static cn_status fn_right(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool is_null = false;
    uint64_t count = 0;
    CN_TRY(side_args(ctx, args, &is_null));
    *out = val_null();
    if (is_null) return CN_OK;
    struct fn_text text;
    CN_TRY(fn_text_open(&text, ctx, &args[0]));
    CN_TRY(fn_cp_count(&text, &count));
    uint64_t want = (uint64_t)args[1].u.i;
    return substring_of(ctx, &args[0], want < count ? count - want : 0, UINT64_MAX, out);
}

static cn_status case_of(struct exec_ctx *ctx, const val_ref *args, bool upper, val_ref *out)
{
    struct fn_text text;
    uint64_t bytes = 0;
    if (fn_tag(&args[0]) != FMT_TAG_STRING) return fn_type_error(ctx);
    CN_TRY(fn_text_open(&text, ctx, &args[0]));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = fn_case_copy(&result, &text, upper, &bytes);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_to_upper(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return case_of(ctx, args, true, out);
}

static cn_status fn_to_lower(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return case_of(ctx, args, false, out);
}

enum : uint8_t { TRIM_LEFT = 1, TRIM_RIGHT = 2 };

/* Whether the code point is one of the trim characters, or white space when no trim characters are given. */
static cn_status trimmed(const struct fn_text *chars, uint32_t code_point, bool *out)
{
    *out = chars == nullptr && base_ucd_is_space(code_point);
    if (chars == nullptr) return CN_OK;
    struct fn_cps cps;
    uint32_t each = 0, len = 0;
    cn_status status = CN_OK;
    fn_cps_open(&cps, chars, 0);
    while (!*out && (status = fn_cps_next(&cps, &each, &len)) == CN_OK) *out = each == code_point;
    return status == CN_EOF ? CN_OK : status;
}

/* The string without the trim characters on the given sides; a nullptr chars trims white space. */
static cn_status trim(struct exec_ctx *ctx, const val_ref *value, const val_ref *chars, uint8_t sides, val_ref *out)
{
    struct fn_text text, set;
    struct fn_cps cps;
    uint32_t code_point = 0, len = 0;
    cn_status status = CN_OK;
    if (fn_tag(value) != FMT_TAG_STRING) return fn_type_error(ctx);
    if (chars != nullptr) {
        if (fn_is_null(chars)) {
            *out = val_null();
            return CN_OK;
        }
        if (fn_tag(chars) != FMT_TAG_STRING) return fn_type_error(ctx);
        CN_TRY(fn_text_open(&set, ctx, chars));
    }
    CN_TRY(fn_text_open(&text, ctx, value));
    uint64_t from = text.len, upto = 0;
    bool seen = false;
    fn_cps_open(&cps, &text, 0);
    for (uint64_t pos = 0; (status = fn_cps_next(&cps, &code_point, &len)) == CN_OK; pos = cps.pos) {
        bool skip = false;
        CN_TRY(trimmed(chars != nullptr ? &set : nullptr, code_point, &skip));
        if (skip) continue;
        if (!seen) from = pos;
        seen = true;
        upto = cps.pos;
    }
    if (status != CN_EOF) return status;
    if (!seen) return fn_text_piece(ctx, &text, 0, 0, out);
    if (!(sides & TRIM_LEFT)) from = 0;
    if (!(sides & TRIM_RIGHT)) upto = text.len;
    return fn_text_piece(ctx, &text, from, upto, out);
}

static cn_status fn_trim(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return trim(ctx, &args[0], n > 1 ? &args[1] : nullptr, TRIM_LEFT | TRIM_RIGHT, out);
}

static cn_status fn_ltrim(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return trim(ctx, &args[0], n > 1 ? &args[1] : nullptr, TRIM_LEFT, out);
}

static cn_status fn_rtrim(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return trim(ctx, &args[0], n > 1 ? &args[1] : nullptr, TRIM_RIGHT, out);
}

static cn_status fn_replace(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_text text, search, with;
    for (uint32_t i = 0; i < 3; i++)
        if (fn_tag(&args[i]) != FMT_TAG_STRING) return fn_type_error(ctx);
    CN_TRY(fn_text_open(&text, ctx, &args[0]));
    CN_TRY(fn_text_open(&search, ctx, &args[1]));
    CN_TRY(fn_text_open(&with, ctx, &args[2]));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = CN_OK;
    uint64_t from = 0, pos = 0;
    struct fn_cps cps;
    uint32_t code_point = 0, len = 0;
    while (status == CN_OK) {
        status = fn_text_find(&text, &search, from, &pos);
        if (status != CN_OK || pos == UINT64_MAX) break;
        status = fn_text_copy(&result, &text, from, pos);
        if (status == CN_OK) status = fn_text_copy(&result, &with, 0, with.len);
        from = pos + search.len;
        if (search.len != 0 || status != CN_OK) continue;
        /* an empty search matches between characters: copy one and go on */
        fn_cps_open(&cps, &text, from);
        status = fn_cps_next(&cps, &code_point, &len);
        if (status == CN_EOF) {
            status = CN_OK;
            from = text.len + 1;
            break;
        }
        if (status == CN_OK) status = fn_text_copy(&result, &text, from, cps.pos);
        from = cps.pos;
    }
    if (status == CN_OK && from < text.len) status = fn_text_copy(&result, &text, from, text.len);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status split_add(struct fn_out *result, const struct fn_text *text, uint64_t from, uint64_t upto)
{
    val_ref piece;
    CN_TRY(fn_text_piece(result->ctx, text, from, upto, &piece));
    cn_status status = fn_out_item(result, &piece);
    if (piece.tag == FMT_TAG_LOB_REF) exec_lob_unref(result->ctx->lobs, (const lob_loc *)(const void *)piece.u.raw);
    return status;
}

static cn_status fn_split(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_text text, delim;
    bool okay = false;
    CN_TRY(two_texts(ctx, args, &text, &delim, &okay));
    if (!okay) return fn_type_error(ctx);
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    uint64_t from = 0, pos = 0;
    if (delim.len == 0) {
        struct fn_cps cps;
        uint32_t code_point = 0, len = 0;
        fn_cps_open(&cps, &text, 0);
        while (status == CN_OK && (status = fn_cps_next(&cps, &code_point, &len)) == CN_OK) {
            status = split_add(&result, &text, from, cps.pos);
            from = cps.pos;
        }
        if (status == CN_EOF) status = CN_OK;
    } else {
        while (status == CN_OK && (status = fn_text_find(&text, &delim, from, &pos)) == CN_OK && pos != UINT64_MAX) {
            status = split_add(&result, &text, from, pos);
            from = pos + delim.len;
        }
        if (status == CN_OK) status = split_add(&result, &text, from, text.len);
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* Gremlin's split(): a null delimiter splits at white space, and a null text gives null. */
static cn_status fn_split_gremlin(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    if (fn_is_null(&args[0])) {
        *out = val_null();
        return CN_OK;
    }
    if (!fn_is_null(&args[1])) return fn_split(ctx, args, n, out);
    if (fn_tag(&args[0]) != FMT_TAG_STRING) return fn_type_error(ctx);
    struct fn_text text;
    CN_TRY(fn_text_open(&text, ctx, &args[0]));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    struct fn_cps cps;
    uint32_t code_point = 0, len = 0;
    uint64_t begin = 0;
    bool in_word = false;
    cn_status status = CN_OK;
    fn_cps_open(&cps, &text, 0);
    for (uint64_t pos = 0; status == CN_OK && (status = fn_cps_next(&cps, &code_point, &len)) == CN_OK; pos = cps.pos) {
        bool space = base_ucd_is_space(code_point);
        if (!space && !in_word) {
            begin = pos;
            in_word = true;
        } else if (space && in_word) {
            status = split_add(&result, &text, begin, pos);
            in_word = false;
        }
    }
    if (status == CN_EOF) status = CN_OK;
    if (status == CN_OK && in_word) status = split_add(&result, &text, begin, text.len);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* Numbers. Domain errors give null (15-opencypher.md). */

static cn_status math1(struct exec_ctx *ctx, const val_ref *arg, double (*func)(double), double low, double high,
                       val_ref *out)
{
    double value = 0;
    if (!fn_number(arg, &value)) return fn_type_error(ctx);
    *out = value >= low && value <= high ? val_float(func(value)) : val_null();
    if (isnan(value)) *out = val_float(value);
    return CN_OK;
}

#define MATH1(name, func, low, high)                                                                                   \
    static cn_status name(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)                           \
    {                                                                                                                  \
        return math1(ctx, &args[0], func, low, high, out);                                                             \
    }

static double degrees_of(double value)
{
    return value * (180.0 / 3.14159265358979323846);
}

static double radians_of(double value)
{
    return value * (3.14159265358979323846 / 180.0);
}

static double haversin_of(double value)
{
    return (1.0 - cos(value)) / 2.0;
}

static double cot_of(double value)
{
    return 1.0 / tan(value);
}

MATH1(fn_sqrt, sqrt, 0.0, INFINITY)
MATH1(fn_exp, exp, -INFINITY, INFINITY)
MATH1(fn_log, log, 0x1p-1074, INFINITY)
MATH1(fn_log10, log10, 0x1p-1074, INFINITY)
MATH1(fn_sin, sin, -INFINITY, INFINITY)
MATH1(fn_cos, cos, -INFINITY, INFINITY)
MATH1(fn_tan, tan, -INFINITY, INFINITY)
MATH1(fn_asin, asin, -1.0, 1.0)
MATH1(fn_acos, acos, -1.0, 1.0)
MATH1(fn_atan, atan, -INFINITY, INFINITY)
MATH1(fn_degrees, degrees_of, -INFINITY, INFINITY)
MATH1(fn_radians, radians_of, -INFINITY, INFINITY)
MATH1(fn_haversin, haversin_of, -INFINITY, INFINITY)
MATH1(fn_floor, floor, -INFINITY, INFINITY)
MATH1(fn_ceil, ceil, -INFINITY, INFINITY)
MATH1(fn_sinh, sinh, -INFINITY, INFINITY)
MATH1(fn_cosh, cosh, -INFINITY, INFINITY)
MATH1(fn_tanh, tanh, -INFINITY, INFINITY)

static cn_status fn_coth(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    double value = 0;
    if (!fn_number(&args[0], &value)) return fn_type_error(ctx);
    *out = value == 0 ? val_null() : val_float(1.0 / tanh(value));
    return CN_OK;
}

static cn_status fn_cot(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    double value = 0;
    if (!fn_number(&args[0], &value)) return fn_type_error(ctx);
    *out = value == 0 ? val_null() : val_float(cot_of(value));
    return CN_OK;
}

static cn_status fn_atan2(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    double rise = 0, run = 0;
    if (!fn_number(&args[0], &rise) || !fn_number(&args[1], &run)) return fn_type_error(ctx);
    *out = val_float(atan2(rise, run));
    return CN_OK;
}

static cn_status fn_e(struct exec_ctx *, const val_ref *, uint32_t, val_ref *out)
{
    *out = val_float(2.71828182845904523536);
    return CN_OK;
}

static cn_status fn_pi(struct exec_ctx *, const val_ref *, uint32_t, val_ref *out)
{
    *out = val_float(3.14159265358979323846);
    return CN_OK;
}

static cn_status fn_sign(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    double value = 0;
    if (!fn_number(&args[0], &value)) return fn_type_error(ctx);
    if (isnan(value)) return fn_value_error(ctx);
    *out = val_int(value > 0 ? 1 : value < 0 ? -1 : 0);
    return CN_OK;
}

/* The rounding modes of round(x, precision, mode), under their Java names. */
static const char *const round_modes[] = {"HALF_UP", "HALF_DOWN", "HALF_EVEN", "UP", "DOWN", "CEILING", "FLOOR"};

static double round_whole(double value, uint32_t mode)
{
    double low = floor(value), frac = value - low;
    bool positive = value > 0, rounds_up = false;
    switch (mode) {
    case 0: rounds_up = frac > 0.5 || (frac == 0.5 && positive); break;  /* HALF_UP: ties away from zero */
    case 1: rounds_up = frac > 0.5 || (frac == 0.5 && !positive); break; /* HALF_DOWN: ties toward zero */
    case 2: rounds_up = frac > 0.5 || (frac == 0.5 && fmod(low, 2.0) != 0); break;
    case 3: rounds_up = frac > 0 && positive; break;  /* UP: away from zero */
    case 4: rounds_up = frac > 0 && !positive; break; /* DOWN: toward zero */
    case 5: rounds_up = frac > 0; break;              /* CEILING */
    default: break;                                   /* FLOOR */
    }
    return rounds_up ? low + 1 : low;
}

static bool same_word(cn_slice text, const char *word)
{
    size_t len = strlen(word);
    if (text.len != len) return false;
    for (size_t i = 0; i < len; i++) {
        uint8_t chr = text.ptr[i];
        if ((chr >= 'a' && chr <= 'z' ? (uint8_t)(chr - 32) : chr) != (uint8_t)word[i]) return false;
    }
    return true;
}

static cn_status fn_round(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    double value = 0;
    uint32_t mode = 0;
    if (!fn_number(&args[0], &value)) return fn_type_error(ctx);
    if (n >= 2 && args[1].tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
    if (n == 3) {
        cn_slice text;
        if (!short_text(&args[2], &text)) return fn_type_error(ctx);
        while (mode < 7 && !same_word(text, round_modes[mode])) mode++;
        if (mode == 7) return fn_value_error(ctx);
    }
    if (n == 1) {
        /* ties toward positive infinity, as Java's Math.round */
        double low = floor(value);
        *out = val_float(isfinite(value) ? (value - low >= 0.5 ? low + 1 : low) : value);
        return CN_OK;
    }
    int64_t precision = args[1].u.i;
    if (!isfinite(value) || precision > 308) {
        *out = val_float(value);
        return CN_OK;
    }
    if (precision < -308) precision = -308;
    double scale = pow(10.0, (double)(precision < 0 ? -precision : precision));
    double scaled = precision >= 0 ? value * scale : value / scale;
    double whole = round_whole(scaled, mode);
    *out = val_float(precision >= 0 ? whole / scale : whole * scale);
    return CN_OK;
}

static uint64_t splitmix(uint64_t *state)
{
    uint64_t mix = (*state += 0x9E3779B97F4A7C15ull);
    mix = (mix ^ (mix >> 30)) * 0xBF58476D1CE4E5B9ull;
    mix = (mix ^ (mix >> 27)) * 0x94D049BB133111EBull;
    return mix ^ (mix >> 31);
}

uint64_t fn_rand_u64(struct exec_ctx *ctx)
{
    return splitmix(&ctx->rand_state);
}

static cn_status fn_rand(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    *out = val_float((double)(fn_rand_u64(ctx) >> 11) * 0x1p-53);
    return CN_OK;
}

/* Graph values */

static cn_status fn_id(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag == FMT_TAG_NODE)
        *out = val_int((int64_t)exec_u64_at(args[0].u.raw, 1));
    else if (args[0].tag == FMT_TAG_RELATIONSHIP)
        *out = val_int((int64_t)exec_u64_at(args[0].u.raw, 4));
    else
        return fn_type_error(ctx);
    return CN_OK;
}

static cn_status fn_element_id(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    char text[48];
    int len = 0;
    if (args[0].tag == FMT_TAG_NODE)
        len = snprintf(text, sizeof text, "n%llu:%llu", (unsigned long long)exec_u64_at(args[0].u.raw, 0),
                       (unsigned long long)exec_u64_at(args[0].u.raw, 1));
    else if (args[0].tag == FMT_TAG_RELATIONSHIP)
        len = snprintf(text, sizeof text, "r%llu:%llu", (unsigned long long)exec_u64_at(args[0].u.raw, 0),
                       (unsigned long long)exec_u64_at(args[0].u.raw, 4));
    else
        return fn_type_error(ctx);
    return fn_string(ctx, (const uint8_t *)text, (uint64_t)len, out);
}

static cn_status rel_end(struct exec_ctx *ctx, const val_ref *rel, uint32_t which, val_ref *out)
{
    if (rel->tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    const uint64_t ids[2] = {exec_u64_at(rel->u.raw, 0), exec_u64_at(rel->u.raw, which)};
    *out = exec_element(FMT_TAG_NODE, ids, 2);
    return CN_OK;
}

static cn_status fn_start_node(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return rel_end(ctx, &args[0], 1, out);
}

static cn_status fn_end_node(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return rel_end(ctx, &args[0], 3, out);
}

/* Reads bytes [off, off + n) of a path's body, counted from after its step count. */
struct path_reader {
    struct exec_ctx *ctx;
    const val_ref *path;
    uint64_t steps;
    uint32_t body; /* offset of the first node */
};

static cn_status path_open(struct path_reader *reader, struct exec_ctx *ctx, const val_ref *path)
{
    *reader = (struct path_reader){.ctx = ctx, .path = path};
    if (fn_tag(path) != FMT_TAG_PATH) return fn_type_error(ctx);
    CN_TRY(path_steps(ctx, path, &reader->steps));
    reader->body = base_leb128_size(reader->steps);
    return CN_OK;
}

static cn_status path_at(const struct path_reader *reader, uint64_t off, uint8_t *dst, uint32_t n)
{
    off += reader->body;
    if (reader->path->tag != FMT_TAG_LOB_REF) {
        if (off > reader->path->u.s.len || n > reader->path->u.s.len - off) return CN_ERR_INTERNAL;
        memcpy(dst, reader->path->u.s.ptr + off, n);
        return CN_OK;
    }
    const lob_loc *loc = (const lob_loc *)(const void *)reader->path->u.raw;
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        CN_TRY(lob_read(reader->ctx->run.pool, nullptr, loc, off + done, dst + done, n - done, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        done += got;
    }
    return CN_OK;
}

/* nodes(p) or relationships(p). */
/* Appends the path's nodes, or its relationships, to result. */
static cn_status path_items(struct exec_ctx *ctx, const val_ref *path, bool nodes, struct fn_out *result)
{
    struct path_reader reader;
    CN_TRY(path_open(&reader, ctx, path));
    cn_status status = CN_OK;
    val_ref item = {.tag = FMT_TAG_NODE};
    if (nodes) status = path_at(&reader, 0, item.u.raw, NODE_BYTES);
    if (status == CN_OK && nodes) status = fn_out_item(result, &item);
    for (uint64_t i = 0; i < reader.steps && status == CN_OK; i++) {
        uint64_t step = NODE_BYTES + i * STEP_BYTES;
        item = (val_ref){.tag = nodes ? FMT_TAG_NODE : FMT_TAG_RELATIONSHIP};
        status = nodes ? path_at(&reader, step + REL_BYTES + 1, item.u.raw, NODE_BYTES)
                       : path_at(&reader, step, item.u.raw, REL_BYTES);
        if (status == CN_OK) status = fn_out_item(result, &item);
    }
    return status;
}

static cn_status path_list(struct exec_ctx *ctx, const val_ref *path, bool nodes, val_ref *out)
{
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = path_items(ctx, path, nodes, &result);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* What DELETE removes for a value: the relationships of a path and then its nodes, or any other value by itself. */
static cn_status fn_delete_items(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    if (fn_tag(&args[0]) == FMT_TAG_PATH) {
        status = path_items(ctx, &args[0], false, &result);
        if (status == CN_OK) status = path_items(ctx, &args[0], true, &result);
    } else {
        status = fn_out_item(&result, &args[0]);
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* Lists and object paths have identical bodies. */
static void path_retag(const val_ref *value, uint8_t tag, val_ref *out)
{
    *out = *value;
    if (out->tag == FMT_TAG_LOB_REF)
        ((lob_loc *)(void *)out->u.raw)->lob.inner_tag = tag;
    else
        out->tag = tag;
}

static cn_status fn_object_path(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (fn_tag(args) != FMT_TAG_LIST) return fn_type_error(ctx);
    path_retag(args, FMT_TAG_OBJECT_PATH, out);
    return CN_OK;
}

/* Gremlin's unfold() of a path: the traversed objects in order. */
static cn_status fn_path_elements(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (fn_tag(args) == FMT_TAG_OBJECT_PATH) {
        path_retag(args, FMT_TAG_LIST, out);
        return CN_OK;
    }
    if (fn_tag(&args[0]) != FMT_TAG_PATH) {
        *out = args[0];
        return CN_OK;
    }
    struct path_reader reader;
    CN_TRY(path_open(&reader, ctx, &args[0]));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    val_ref item = {.tag = FMT_TAG_NODE};
    cn_status status = path_at(&reader, 0, item.u.raw, NODE_BYTES);
    if (status == CN_OK) status = fn_out_item(&result, &item);
    for (uint64_t i = 0; i < reader.steps && status == CN_OK; i++) {
        uint64_t step = NODE_BYTES + i * STEP_BYTES;
        item = (val_ref){.tag = FMT_TAG_RELATIONSHIP};
        status = path_at(&reader, step, item.u.raw, REL_BYTES);
        if (status == CN_OK) status = fn_out_item(&result, &item);
        item = (val_ref){.tag = FMT_TAG_NODE};
        if (status == CN_OK) status = path_at(&reader, step + REL_BYTES + 1, item.u.raw, NODE_BYTES);
        if (status == CN_OK) status = fn_out_item(&result, &item);
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_nodes(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return path_list(ctx, &args[0], true, out);
}

static cn_status fn_relationships(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return path_list(ctx, &args[0], false, out);
}

/* The internal path(elements): builds a path from a node, relationships and nodes in walk order. A list stands for a
 * variable-length run of relationships, and a path stands for its steps. Any null element makes the path null. */
struct path_build {
    struct exec_ctx *ctx;
    struct fn_out body;
    uint64_t steps;
    uint64_t pos[2]; /* graph and id of the current node */
    bool started;
    bool null;
};

static cn_status build_step(struct path_build *build, const uint8_t *rel)
{
    uint64_t src = exec_u64_at(rel, 1), dst = exec_u64_at(rel, 3);
    uint8_t reversed = src != build->pos[1] && dst == build->pos[1];
    if (!build->started || (src != build->pos[1] && dst != build->pos[1])) return CN_ERR_INTERNAL;
    build->pos[1] = reversed ? src : dst;
    val_ref next = exec_element(FMT_TAG_NODE, build->pos, 2);
    CN_TRY(fn_out_add(&build->body, rel, REL_BYTES));
    CN_TRY(fn_out_add(&build->body, &reversed, 1));
    build->steps++;
    return fn_out_add(&build->body, next.u.raw, NODE_BYTES);
}

static cn_status build_path(struct path_build *build, const val_ref *path)
{
    struct path_reader reader;
    uint8_t node[NODE_BYTES], rel[REL_BYTES];
    CN_TRY(path_open(&reader, build->ctx, path));
    CN_TRY(path_at(&reader, 0, node, NODE_BYTES));
    if (!build->started) {
        build->pos[0] = exec_u64_at(node, 0);
        build->pos[1] = exec_u64_at(node, 1);
        build->started = true;
        CN_TRY(fn_out_add(&build->body, node, NODE_BYTES));
    }
    for (uint64_t i = 0; i < reader.steps; i++) {
        CN_TRY(path_at(&reader, NODE_BYTES + i * STEP_BYTES, rel, REL_BYTES));
        CN_TRY(build_step(build, rel));
    }
    return CN_OK;
}

/* A node, relationship or path; a list is a run of these, one level deep. */
static cn_status build_item(struct path_build *build, const val_ref *element)
{
    if (fn_is_null(element)) {
        build->null = true;
        return CN_OK;
    }
    switch (fn_tag(element)) {
    case FMT_TAG_NODE:
        if (build->started) return CN_OK; /* the node after a relationship, already reached */
        build->pos[0] = exec_u64_at(element->u.raw, 0);
        build->pos[1] = exec_u64_at(element->u.raw, 1);
        build->started = true;
        return fn_out_add(&build->body, element->u.raw, NODE_BYTES);
    case FMT_TAG_RELATIONSHIP: return build_step(build, element->u.raw);
    case FMT_TAG_PATH: return build_path(build, element);
    default: return CN_ERR_INTERNAL;
    }
}

static cn_status build_element(struct path_build *build, const val_ref *element)
{
    if (fn_tag(element) != FMT_TAG_LIST) return build_item(build, element);
    struct fn_iter iter;
    val_ref key, item;
    cn_status status = fn_iter_open(&iter, build->ctx, element);
    while (status == CN_OK && !build->null && (status = fn_iter_next(&iter, &key, &item)) == CN_OK)
        status = build_item(build, &item);
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status fn_path(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct path_build build = {.ctx = ctx};
    struct fn_iter iter;
    val_ref key, item;
    fn_out_init(&build.body, ctx, FMT_TAG_PATH);
    cn_status status = fn_iter_open(&iter, ctx, &args[0]);
    while (status == CN_OK && !build.null && (status = fn_iter_next(&iter, &key, &item)) == CN_OK)
        status = build_element(&build, &item);
    fn_iter_close(&iter);
    if (status == CN_EOF || (status == CN_OK && build.null)) status = CN_OK;
    if (status == CN_OK && (build.null || !build.started)) {
        fn_out_close(&build.body);
        *out = val_null();
        return CN_OK;
    }
    /* The step count comes first in the body, so it is written into a result of its own, followed by the steps. */
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_PATH);
    if (status == CN_OK) status = fn_out_leb(&result, build.steps);
    if (status == CN_OK) status = fn_out_end(&build.body, &item);
    if (status != CN_OK) {
        fn_out_close(&build.body);
        fn_out_close(&result);
        return status == CN_ERR_INTERNAL
                   ? base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "path elements do not join")
                   : status;
    }
    struct fn_text body;
    cn_status copied = CN_OK;
    if (item.tag == FMT_TAG_LOB_REF) {
        /* a large body: its bytes follow the path tag in its temp value */
        const lob_loc *loc = (const lob_loc *)(const void *)item.u.raw;
        uint8_t window[256];
        for (uint64_t off = 0; copied == CN_OK && off < loc->lob.len;) {
            uint32_t got = 0;
            copied = lob_read(ctx->run.pool, nullptr, loc, off, window, sizeof window, &got);
            if (copied == CN_OK && got == 0) copied = CN_ERR_CORRUPT_TEMP;
            if (copied == CN_OK) copied = fn_out_add(&result, window, got);
            off += got;
        }
        exec_lob_unref(ctx->lobs, loc);
    } else {
        body = (struct fn_text){.ctx = ctx, .bytes = item.u.s.ptr, .len = item.u.s.len};
        copied = fn_text_copy(&result, &body, 0, body.len);
    }
    if (copied == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return copied;
}

/* vector(list [, type]): a VECTOR of f64 elements, or of 'f32', 'f16' or 'i8'. Every item must be a finite number that
 * the element type can hold (an integer in [-128, 127] for i8). */
static bool vector_elem(cn_slice name, uint8_t *elem)
{
    static const char *const names[] = {
        [FMT_VEC_F16] = "F16", [FMT_VEC_F32] = "F32", [FMT_VEC_F64] = "F64", [FMT_VEC_I8] = "I8"};
    for (uint8_t i = FMT_VEC_F16; i <= FMT_VEC_I8; i++)
        if (same_word(name, names[i])) {
            *elem = i;
            return true;
        }
    return false;
}

/* The IEEE binary16 bits of value, rounded to nearest even; false past the largest half. Scaling by powers of two is
 * exact, so nearbyint does the only rounding. */
static bool to_half(double value, uint16_t *out)
{
    double mag = fabs(value);
    uint16_t sign = signbit(value) ? 0x8000 : 0;
    int exp = 0;
    if (mag < 0x1p-14) {
        *out = sign | (uint16_t)nearbyint(mag * 0x1p24);
        return true;
    }
    (void)frexp(mag, &exp);
    double mant = nearbyint(ldexp(mag, 11 - exp));
    if (mant == 2048) {
        mant = 1024;
        exp++;
    }
    if (exp + 14 > 30) return false;
    *out = sign | (uint16_t)((exp + 14) << 10) | (uint16_t)(mant - 1024);
    return true;
}

static cn_status vector_item(struct exec_ctx *ctx, uint8_t elem, const val_ref *item, uint64_t index, uint8_t *bytes,
                             uint32_t *len)
{
    double value = 0;
    bool fits = fn_number(item, &value) && isfinite(value);
    if (fits && elem == FMT_VEC_F64) {
        memcpy(bytes, &value, sizeof value);
        *len = sizeof value;
    } else if (fits && elem == FMT_VEC_F32) {
        float narrow = (float)value;
        fits = isfinite(narrow);
        memcpy(bytes, &narrow, sizeof narrow);
        *len = sizeof narrow;
    } else if (fits && elem == FMT_VEC_F16) {
        uint16_t half = 0;
        fits = to_half(value, &half);
        bytes[0] = (uint8_t)half;
        bytes[1] = (uint8_t)(half >> 8);
        *len = 2;
    } else if (fits) {
        fits = value == trunc(value) && value >= -128 && value <= 127;
        bytes[0] = (uint8_t)(int8_t)value;
        *len = 1;
    }
    if (fits) return CN_OK;
    char text[24];
    int n = snprintf(text, sizeof text, "%llu", (unsigned long long)index);
    cn_slice arg = {(const uint8_t *)text, (uint64_t)n};
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, &arg, 1);
}

static cn_status fn_vector(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    uint8_t elem = FMT_VEC_F64;
    cn_slice name;
    if (n > 1 && (fn_tag(&args[1]) != FMT_TAG_STRING || !short_text(&args[1], &name))) return fn_type_error(ctx);
    if (n > 1 && !vector_elem(name, &elem)) return fn_value_error(ctx);
    struct fn_iter iter;
    struct fn_out result;
    val_ref key, item;
    cn_status status = fn_iter_open(&iter, ctx, &args[0]);
    if (status == CN_ERR_TYPE || iter.tag != FMT_TAG_LIST) return fn_type_error(ctx);
    CN_TRY(status);
    if (iter.count > UINT32_MAX) {
        fn_iter_close(&iter);
        return fn_value_error(ctx);
    }
    uint8_t head[5] = {elem};
    base_put_le32(head + 1, (uint32_t)iter.count);
    fn_out_init(&result, ctx, FMT_TAG_VECTOR);
    status = fn_out_add(&result, head, sizeof head);
    for (uint64_t index = 0; status == CN_OK; index++) {
        uint8_t bytes[8];
        uint32_t len = 0;
        status = fn_iter_next(&iter, &key, &item);
        if (status == CN_OK) status = vector_item(ctx, elem, &item, index, bytes, &len);
        if (status == CN_OK) status = fn_out_add(&result, bytes, len);
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* Neo4j's checks and lenient conversions */

static cn_status fn_is_empty(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint64_t count = 0;
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_LIST || tag == FMT_TAG_MAP) {
        CN_TRY(item_count(ctx, &args[0], &count));
    } else if (tag == FMT_TAG_STRING) {
        struct fn_text text;
        CN_TRY(fn_text_open(&text, ctx, &args[0]));
        count = text.len;
    } else {
        return fn_type_error(ctx);
    }
    *out = val_bool(count == 0);
    return CN_OK;
}

static cn_status fn_is_nan(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    double value = 0;
    if (!fn_number(&args[0], &value)) return fn_type_error(ctx);
    *out = val_bool(isnan(value));
    return CN_OK;
}

static cn_status fn_null_if(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    int8_t equal = -1;
    CN_TRY(val_equal(&args[0], &args[1], VAL_CMP_CYPHER, ctx->vals, &equal));
    *out = equal == 1 ? val_null() : args[0];
    return CN_OK;
}

/* The result of the conversion, or null when it fails on the value because of an unconvertible type or a number out of
 * range. */
static cn_status or_null(cn_status status, val_ref *out)
{
    if (status == CN_ERR_TYPE || status == CN_ERR_ARGUMENT) {
        *out = val_null();
        return CN_OK;
    }
    return status;
}

static cn_status fn_to_string_or_null(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return or_null(fn_to_string(ctx, args, n, out), out);
}

static cn_status fn_to_integer_or_null(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return or_null(fn_to_integer(ctx, args, n, out), out);
}

static cn_status fn_to_float_or_null(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return or_null(fn_to_float(ctx, args, n, out), out);
}

static cn_status fn_to_boolean_or_null(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return or_null(fn_to_boolean(ctx, args, n, out), out);
}

/* toIntegerList and the similar functions: each item is converted, or null where it does not convert. */
static cn_status convert_list(struct exec_ctx *ctx, const val_ref *list, exec_func_fn *convert, val_ref *out)
{
    struct fn_iter iter;
    struct fn_out result;
    val_ref key, item, converted;
    if (fn_tag(list) != FMT_TAG_LIST) return fn_type_error(ctx);
    CN_TRY(fn_iter_open(&iter, ctx, list));
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        converted = val_null();
        if (!fn_is_null(&item)) status = or_null(convert(ctx, &item, 1, &converted), &converted);
        if (status == CN_OK) status = fn_out_item(&result, &converted);
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_to_string_list(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return convert_list(ctx, &args[0], fn_to_string, out);
}

static cn_status fn_to_integer_list(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return convert_list(ctx, &args[0], fn_to_integer, out);
}

static cn_status fn_to_float_list(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return convert_list(ctx, &args[0], fn_to_float, out);
}

static cn_status fn_to_boolean_list(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return convert_list(ctx, &args[0], fn_to_boolean, out);
}

/* Value types: valueType() and the type predicate x IS :: T. The kinds are in the order in which Neo4j writes a union,
 * and each has the code letter that the binder uses to write a type. */
static const struct {
    uint8_t tag;
    char code;
    const char *name;
} value_kinds[] = {
    {FMT_TAG_TRUE, 'B', "BOOLEAN"},
    {FMT_TAG_STRING, 'S', "STRING"},
    {FMT_TAG_INTEGER, 'I', "INTEGER"},
    {FMT_TAG_FLOAT, 'F', "FLOAT"},
    {FMT_TAG_DECIMAL, 'd', "DECIMAL"},
    {FMT_TAG_DATE, 'D', "DATE"},
    {FMT_TAG_LOCAL_TIME, 't', "LOCAL TIME"},
    {FMT_TAG_TIME, 'T', "ZONED TIME"},
    {FMT_TAG_LOCAL_DATETIME, 'l', "LOCAL DATETIME"},
    {FMT_TAG_DATETIME, 'Z', "ZONED DATETIME"},
    {FMT_TAG_DURATION, 'U', "DURATION"},
    {FMT_TAG_BYTES, 'Y', "BYTES"},
    {FMT_TAG_VECTOR, 'v', "VECTOR"},
    {FMT_TAG_NODE, 'n', "NODE"},
    {FMT_TAG_RELATIONSHIP, 'r', "RELATIONSHIP"},
    {FMT_TAG_MAP, 'M', "MAP"},
    {FMT_TAG_LIST, 'L', "LIST"},
    {FMT_TAG_PATH, 'p', "PATH"},
};
enum : uint32_t {
    KIND_COUNT = sizeof value_kinds / sizeof value_kinds[0],
    KIND_OTHER = KIND_COUNT, /* any other value: ANY */
    KIND_NULL_BIT = 1u << 30,
};

static uint32_t kind_of(const val_ref *value)
{
    uint8_t tag = fn_tag(value);
    if (tag == FMT_TAG_FALSE) tag = FMT_TAG_TRUE;
    if (tag == FMT_TAG_VALUE_MAP) tag = FMT_TAG_MAP;
    for (uint32_t i = 0; i < KIND_COUNT; i++)
        if (value_kinds[i].tag == tag) return i;
    return KIND_OTHER;
}

static uint32_t list_kind(void)
{
    uint32_t i = 0;
    while (value_kinds[i].tag != FMT_TAG_LIST) i++;
    return i;
}

/* Writes the members of one level of a valueType union, from kind first up to past; *more is set when a member was
 * written before. */
static cn_status members_text(struct fn_out *text, uint32_t kinds, uint32_t first, uint32_t past, bool *more)
{
    const bool nullable = (kinds & KIND_NULL_BIT) != 0;
    for (uint32_t i = first; i < past && i <= KIND_OTHER; i++) {
        if (!(kinds & 1u << i)) continue;
        const char *name = i == KIND_OTHER ? "ANY" : value_kinds[i].name;
        if (*more) CN_TRY(fn_out_add(text, (const uint8_t *)" | ", 3));
        CN_TRY(fn_out_add(text, (const uint8_t *)name, strlen(name)));
        if (i == list_kind()) CN_TRY(fn_out_add(text, (const uint8_t *)"<", 1));
        if (!nullable && i != list_kind()) CN_TRY(fn_out_add(text, (const uint8_t *)" NOT NULL", 9));
        *more = true;
    }
    return CN_OK;
}

/* valueType(): the kinds met at each depth of the value are merged, so a list's element type is the union of what its
 * items hold, nested lists included. Each depth is written once on the way down and closed on the way up. */
static cn_status fn_value_type(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct pc_array levels;
    struct pc_stack walks;
    struct fn_iter iter = {0};
    struct fn_out text;
    uint64_t depth = 0, deepest = 0;
    val_ref key, item = args[0];
    const uint32_t list = list_kind();
    CN_TRY(pc_array_open(&levels, &ctx->run, sizeof(uint32_t), PC_HINT_GROW));
    cn_status status = pc_stack_open(&walks, &ctx->run, sizeof iter);
    bool walks_open = status == CN_OK, open = false;
    for (bool have = true; status == CN_OK;) {
        if (have) {
            uint32_t kinds = 0;
            status = pc_array_get(&levels, depth, &kinds);
            kinds |= fn_is_null(&item) ? KIND_NULL_BIT : 1u << kind_of(&item);
            if (status == CN_OK) status = pc_array_set(&levels, depth, &kinds);
            if (depth > deepest) deepest = depth;
            if (status == CN_OK && !fn_is_null(&item) && kind_of(&item) == list) {
                if (open) status = pc_stack_push(&walks, &iter);
                if (status == CN_OK) status = fn_iter_open(&iter, ctx, &item);
                open = status == CN_OK;
                depth++;
            }
        }
        if (status != CN_OK || !open) break;
        status = fn_iter_next(&iter, &key, &item);
        have = status == CN_OK;
        if (status != CN_EOF) continue;
        fn_iter_close(&iter);
        depth--;
        status = depth == 0 ? CN_OK : pc_stack_pop(&walks, &iter);
        open = depth > 0 && status == CN_OK;
        if (depth == 0) break;
    }
    if (open) fn_iter_close(&iter);
    while (walks_open && status != CN_OK && pc_stack_pop(&walks, &iter) == CN_OK) fn_iter_close(&iter);
    if (walks_open) pc_stack_close(&walks);
    fn_out_init(&text, ctx, FMT_TAG_STRING);
    // On the way down, each level's members up to LIST<; at the bottom, the rest; on the way up, '>', the list's
    // nullability and the rest.
    for (uint64_t level = 0; status == CN_OK && level <= deepest + 1; level++) {
        uint32_t kinds = 0;
        bool more = false;
        status = pc_array_get(&levels, level, &kinds);
        if (status != CN_OK) break;
        if (kinds == KIND_NULL_BIT) {
            status = fn_out_add(&text, (const uint8_t *)"NULL", 4);
            deepest = level;
            break;
        }
        if (kinds == 0) {
            status = fn_out_add(&text, (const uint8_t *)"NOTHING", 7);
            deepest = level;
            break;
        }
        status = members_text(&text, kinds, 0, (kinds & 1u << list) ? list + 1 : KIND_OTHER + 1, &more);
        if (!(kinds & 1u << list)) {
            deepest = level;
            break;
        }
    }
    for (uint64_t level = deepest; status == CN_OK && level-- > 0;) {
        uint32_t kinds = 0, below = 0;
        bool more = true;
        status = pc_array_get(&levels, level, &kinds);
        if (status == CN_OK) status = pc_array_get(&levels, level + 1, &below);
        if (status == CN_OK) status = fn_out_add(&text, (const uint8_t *)">", 1);
        if (status == CN_OK && !(kinds & KIND_NULL_BIT)) status = fn_out_add(&text, (const uint8_t *)" NOT NULL", 9);
        if (status == CN_OK) status = members_text(&text, kinds, list + 1, KIND_OTHER + 1, &more);
    }
    pc_array_close(&levels);
    if (status == CN_OK) return fn_out_end(&text, out);
    fn_out_close(&text);
    return status;
}

/* x IS :: T. T is given as codes. A union is 'O', its members, then ';'. A member is a kind's code letter or one of 'A'
 * (any value), 'N' (NULL), 'X' (NOTHING) or 'V' (a property value), followed by '1' when NOT NULL and by '0' otherwise.
 * A list is 'L', its element union, then its flag. */
struct type_frame {
    struct fn_iter iter; /* a list frame's items */
    val_ref value;       /* a union frame's value */
    uint64_t pos;        /* a union frame's next member; a list frame's element union */
    bool list;
};

static cn_status code_at(const struct fn_text *codes, uint64_t pos, uint8_t *out)
{
    if (pos >= codes->len) return CN_ERR_INTERNAL;
    return fn_text_at(codes, pos, out, 1);
}

/* The position past the member at pos. */
static cn_status member_end(const struct fn_text *codes, uint64_t pos, uint64_t *end)
{
    uint64_t lists = 0;
    for (;;) {
        uint8_t code = 0;
        CN_TRY(code_at(codes, pos, &code));
        pos += 2; // a code and its flag, 'L' and the 'O' of its union, or ';' and the list's flag
        if (code == 'L') lists++;
        if (code == ';') lists--;
        if (lists == 0) break;
    }
    *end = pos;
    return CN_OK;
}

/* A property value is a simple value, or a list of simple values without null. */
static cn_status property_value(struct exec_ctx *ctx, const val_ref *value, bool *out)
{
    static const uint32_t simple = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE | 1u << FMT_TAG_INTEGER |
                                   1u << FMT_TAG_FLOAT | 1u << FMT_TAG_STRING | 1u << FMT_TAG_DATE |
                                   1u << FMT_TAG_LOCAL_TIME | 1u << FMT_TAG_TIME | 1u << FMT_TAG_LOCAL_DATETIME |
                                   1u << FMT_TAG_DATETIME | 1u << FMT_TAG_DURATION | 1u << FMT_TAG_DECIMAL |
                                   1u << FMT_TAG_BYTES | 1u << FMT_TAG_VECTOR;
    uint8_t tag = fn_tag(value);
    *out = tag < 32 && (simple & 1u << tag);
    if (tag != FMT_TAG_LIST) return CN_OK;
    struct fn_iter iter;
    val_ref key, item;
    cn_status status = CN_OK;
    CN_TRY(fn_iter_open(&iter, ctx, value));
    *out = true;
    while (*out && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        uint8_t inner = fn_tag(&item);
        *out = inner < 32 && (simple & 1u << inner);
    }
    fn_iter_close(&iter);
    return status == CN_EOF || status == CN_OK ? CN_OK : status;
}

static cn_status atom_holds(struct exec_ctx *ctx, uint8_t code, const val_ref *value, bool *out)
{
    *out = false;
    switch (code) {
    case 'A': *out = true; return CN_OK;
    case 'N':
    case 'X': return CN_OK;
    case 'V': return property_value(ctx, value, out);
    default: break;
    }
    uint32_t kind = kind_of(value);
    *out = kind < KIND_COUNT && value_kinds[kind].code == (char)code;
    return CN_OK;
}

/* Walks the type and the value together: a union frame tries its members in turn on one value, and a list frame checks
 * its items against the element union. A frame passes its result to the frame under it. */
static cn_status type_holds(struct exec_ctx *ctx, const val_ref *value, const struct fn_text *codes, bool *out)
{
    struct pc_stack frames;
    struct type_frame top = {.value = *value, .pos = 1};
    uint64_t depth = 0;
    bool result = false, done = false;
    CN_TRY(pc_stack_open(&frames, &ctx->run, sizeof top));
    cn_status status = CN_OK;
    while (status == CN_OK) {
        if (done) {
            if (top.list) fn_iter_close(&top.iter);
            if (depth == 0) break;
            status = pc_stack_pop(&frames, &top);
            depth--;
            if (status != CN_OK) break;
            done = top.list ? !result : result;
            continue;
        }
        if (top.list) {
            val_ref key, item;
            status = fn_iter_next(&top.iter, &key, &item);
            if (status == CN_EOF) {
                status = CN_OK;
                result = done = true;
                continue;
            }
            if (status == CN_OK) status = pc_stack_push(&frames, &top);
            if (status != CN_OK) break;
            depth++;
            top = (struct type_frame){.value = item, .pos = top.pos + 1};
            continue;
        }
        uint8_t code = 0, flag = 0;
        uint64_t end = 0;
        status = code_at(codes, top.pos, &code);
        if (status == CN_OK && code == ';') {
            result = false;
            done = true;
            continue;
        }
        if (status == CN_OK) status = member_end(codes, top.pos, &end);
        if (status == CN_OK) status = code_at(codes, end - 1, &flag);
        if (status != CN_OK) break;
        const uint64_t member = top.pos;
        top.pos = end;
        if (fn_is_null(&top.value)) {
            done = result = code == 'N' || (flag == '0' && code != 'X');
            continue;
        }
        if (code != 'L') {
            status = atom_holds(ctx, code, &top.value, &result);
            done = result;
            continue;
        }
        if (fn_tag(&top.value) != FMT_TAG_LIST) continue;
        struct type_frame list = {.pos = member + 1, .list = true};
        status = fn_iter_open(&list.iter, ctx, &top.value);
        if (status != CN_OK) break;
        status = pc_stack_push(&frames, &top);
        if (status != CN_OK) {
            fn_iter_close(&list.iter);
            break;
        }
        depth++;
        top = list;
    }
    if (status != CN_OK) {
        if (top.list) fn_iter_close(&top.iter);
        while (depth-- > 0 && pc_stack_pop(&frames, &top) == CN_OK)
            if (top.list) fn_iter_close(&top.iter);
    }
    pc_stack_close(&frames);
    *out = result;
    return status;
}

static cn_status fn_type_is(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_text codes;
    bool holds = false;
    CN_TRY(fn_text_open(&codes, ctx, &args[1]));
    CN_TRY(type_holds(ctx, &args[0], &codes, &holds));
    *out = val_bool(holds);
    return CN_OK;
}

/* Unicode normalization of a string, in four steps over its code points in an array: the full decompositions, the
 * canonical order (a stable sort by combining class of each run of non-starters), the canonical composition for NFC and
 * NFKC, and then the UTF-8. */
enum : uint8_t { FORM_COMPOSE = 1, FORM_COMPAT = 2 };

/* Sorts the run [from, upto) of non-starters by class and keeps the order of equal classes. A short run uses insertion,
 * and a long one uses a counting sort through spare, beyond the end of the array. Kept out of line because of its
 * frame. */
[[gnu::noinline]] static cn_status order_run(struct pc_array *cps, uint64_t from, uint64_t upto, uint64_t spare)
{
    uint32_t local[32];
    if (upto - from <= 32) {
        const uint32_t n = (uint32_t)(upto - from);
        CN_TRY(pc_array_read_run(cps, from, n, local));
        for (uint32_t i = 1; i < n; i++) {
            const uint32_t each = local[i];
            uint32_t at = i;
            for (; at > 0 && base_ucd_class(local[at - 1]) > base_ucd_class(each); at--) local[at] = local[at - 1];
            local[at] = each;
        }
        return pc_array_write_run(cps, from, n, local);
    }
    uint64_t start[257] = {0};
    for (uint64_t at = from; at < upto; at++) {
        uint32_t each = 0;
        CN_TRY(pc_array_get(cps, at, &each));
        start[base_ucd_class(each) + 1]++;
    }
    for (uint32_t c = 1; c < 257; c++) start[c] += start[c - 1];
    for (uint64_t at = from; at < upto; at++) {
        uint32_t each = 0;
        CN_TRY(pc_array_get(cps, at, &each));
        CN_TRY(pc_array_set(cps, spare + start[base_ucd_class(each)]++, &each));
    }
    for (uint64_t at = from; at < upto; at++) {
        uint32_t each = 0;
        CN_TRY(pc_array_get(cps, spare + at - from, &each));
        CN_TRY(pc_array_set(cps, at, &each));
    }
    return CN_OK;
}

/* Canonical composition in place over [0, n): each code point joins the last starter when nothing between them blocks
 * it; *kept is the length that is left. */
static cn_status compose(struct pc_array *cps, uint64_t n, uint64_t *kept)
{
    uint64_t write = 0, starter_at = 0;
    uint32_t starter = 0;
    int last_class = -1; // no starter yet
    for (uint64_t read = 0; read < n; read++) {
        uint32_t each = 0;
        CN_TRY(pc_array_get(cps, read, &each));
        const int each_class = base_ucd_class(each);
        const uint32_t composite = last_class >= 0 ? base_ucd_compose(starter, each) : 0;
        if (composite != 0 && (last_class < each_class || last_class == 0)) {
            starter = composite;
            CN_TRY(pc_array_set(cps, starter_at, &starter));
            continue;
        }
        if (each_class == 0) {
            starter_at = write;
            starter = each;
        }
        if (each_class == 0 || last_class >= 0) last_class = each_class;
        CN_TRY(pc_array_set(cps, write++, &each));
    }
    *kept = write;
    return CN_OK;
}

static cn_status normalize_into(const struct fn_text *text, uint8_t form, struct pc_array *cps, struct fn_out *result)
{
    struct fn_cps walk;
    uint32_t code_point = 0, len = 0, parts[BASE_UCD_DECOMPOSITION_MAX];
    uint64_t n = 0, run = 0;
    cn_status status = CN_OK;
    fn_cps_open(&walk, text, 0);
    while ((status = fn_cps_next(&walk, &code_point, &len)) == CN_OK) {
        const size_t count = base_ucd_decompose(code_point, (form & FORM_COMPAT) != 0, parts);
        CN_TRY(pc_array_write_run(cps, n, count, parts));
        n += count;
    }
    if (status != CN_EOF) return status;
    for (uint64_t at = 0; at <= n; at++) {
        uint32_t each = 0;
        if (at < n) CN_TRY(pc_array_get(cps, at, &each));
        if (at < n && base_ucd_class(each) != 0) continue;
        if (at - run > 1) CN_TRY(order_run(cps, run, at, n));
        run = at + 1;
    }
    if (form & FORM_COMPOSE) CN_TRY(compose(cps, n, &n));
    for (uint64_t at = 0; at < n; at++) {
        uint8_t enc[4];
        CN_TRY(pc_array_get(cps, at, &code_point));
        CN_TRY(fn_out_add(result, enc, base_utf8_put(code_point, enc)));
    }
    return CN_OK;
}

static cn_status normalize(struct exec_ctx *ctx, const val_ref *value, uint8_t form, val_ref *out)
{
    struct fn_text text;
    struct pc_array cps;
    struct fn_out result;
    if (fn_tag(value) != FMT_TAG_STRING) return fn_type_error(ctx);
    CN_TRY(fn_text_open(&text, ctx, value));
    CN_TRY(pc_array_open(&cps, &ctx->run, sizeof(uint32_t), PC_HINT_GROW));
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = normalize_into(&text, form, &cps, &result);
    pc_array_close(&cps);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_nfc(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return normalize(ctx, &args[0], FORM_COMPOSE, out);
}

static cn_status fn_nfd(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return normalize(ctx, &args[0], 0, out);
}

static cn_status fn_nfkc(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return normalize(ctx, &args[0], FORM_COMPOSE | FORM_COMPAT, out);
}

static cn_status fn_nfkd(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return normalize(ctx, &args[0], FORM_COMPAT, out);
}

#define LROW(langs_, fname, fn, low, high, arg0, result, extra)                                                        \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn),                                                                            \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = (langs_),                                                                                                \
     .arg_types = {(arg0)},                                                                                            \
     .result_types = (result) | T_NULL,                                                                                \
     .argc_min = (low),                                                                                                \
     .argc_max = (high),                                                                                               \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .flags = FUNC_DETERMINISTIC | (extra)}

#define ROW(...) LROW(CY, __VA_ARGS__)
/* Two values to a boolean, null unless both are strings. */
#define TEST_ROW(langs_, fname, fn)                                                                                    \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn),                                                                            \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = (langs_),                                                                                                \
     .arg_types = {T_ANY},                                                                                             \
     .result_types = T_BOOL | T_NULL,                                                                                  \
     .argc_min = 2,                                                                                                    \
     .argc_max = 2,                                                                                                    \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_NEVER,                                                                                     \
     .flags = FUNC_DETERMINISTIC | FUNC_NULL_IN_NULL_OUT}

enum : uint8_t { NN = FUNC_NULL_IN_NULL_OUT };

/* Gremlin's replace() keeps the text when the search or the replacement is null, as Java's StringUtils does. */
static cn_status fn_replace_g(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    if (fn_is_null(&args[0]) || fn_is_null(&args[1]) || fn_is_null(&args[2])) {
        *out = args[0];
        return CN_OK;
    }
    return fn_replace(ctx, args, n, out);
}

static const struct func_entry rows[] = {
    ROW("size", fn_size, 1, 1, T_LIST | T_STR, T_INT, NN),
    ROW("length", fn_length, 1, 1, T_PATH | T_LIST | T_STR, T_INT, NN),
    ROW("head", fn_head, 1, 1, T_LIST, T_ANY, NN),
    ROW("last", fn_last, 1, 1, T_LIST, T_ANY, NN),
    ROW("tail", fn_tail, 1, 1, T_LIST, T_LIST, NN),
    ROW("reverse", fn_reverse, 1, 1, T_LIST | T_STR, T_LIST | T_STR, NN),
    ROW("range", fn_range, 2, 3, T_INT, T_LIST, NN),
    ROW("vector", fn_vector, 1, 2, T_LIST, 1u << FMT_TAG_VECTOR, NN),
    ROW("keys", fn_keys, 1, 1, T_MAP | T_NODE | T_REL, T_LIST, NN),
    ROW("toString", fn_to_string, 1, 1, T_ANY, T_STR, NN),
    ROW("toInteger", fn_to_integer, 1, 1, T_NUM | T_STR, T_INT, NN),
    ROW("toFloat", fn_to_float, 1, 1, T_NUM | T_STR, T_FLOAT, NN),
    ROW("toBoolean", fn_to_boolean, 1, 1, T_BOOL | T_STR, T_BOOL, NN),
    ROW("toStringOrNull", fn_to_string_or_null, 1, 1, T_ANY, T_STR, NN),
    ROW("toIntegerOrNull", fn_to_integer_or_null, 1, 1, T_ANY, T_INT, NN),
    ROW("toFloatOrNull", fn_to_float_or_null, 1, 1, T_ANY, T_FLOAT, NN),
    ROW("toBooleanOrNull", fn_to_boolean_or_null, 1, 1, T_ANY, T_BOOL, NN),
    ROW("toStringList", fn_to_string_list, 1, 1, T_LIST, T_LIST, NN),
    ROW("toIntegerList", fn_to_integer_list, 1, 1, T_LIST, T_LIST, NN),
    ROW("toFloatList", fn_to_float_list, 1, 1, T_LIST, T_LIST, NN),
    ROW("toBooleanList", fn_to_boolean_list, 1, 1, T_LIST, T_LIST, NN),
    ROW("isEmpty", fn_is_empty, 1, 1, T_LIST | T_MAP | T_STR, T_BOOL, NN),
    ROW("isNaN", fn_is_nan, 1, 1, T_NUM, T_BOOL, NN),
    ROW("nullIf", fn_null_if, 2, 2, T_ANY, T_ANY, 0),
    ROW("valueType", fn_value_type, 1, 1, T_ANY, T_STR, 0),
    ROW("type:is", fn_type_is, 2, 2, T_ANY, T_BOOL, 0),
    TEST_ROW(CY, "starts_with", fn_starts_with),
    TEST_ROW(CY, "ends_with", fn_ends_with),
    TEST_ROW(CY, "contains", fn_contains),
    ROW("regex_match", fn_regex_match, 2, 2, T_STR, T_BOOL, NN),
    ROW("substring", fn_substring, 2, 3, T_STR, T_STR, NN),
    ROW("left", fn_left, 2, 2, T_STR, T_STR, 0),
    ROW("right", fn_right, 2, 2, T_STR, T_STR, 0),
    ROW("trim", fn_trim, 1, 2, T_STR, T_STR, NN),
    ROW("ltrim", fn_ltrim, 1, 2, T_STR, T_STR, NN),
    ROW("rtrim", fn_rtrim, 1, 2, T_STR, T_STR, NN),
    ROW("btrim", fn_trim, 1, 2, T_STR, T_STR, NN),
    ROW("normalize", fn_nfc, 1, 1, T_STR, T_STR, NN),
    ROW("normalize:nfd", fn_nfd, 1, 1, T_STR, T_STR, NN),
    ROW("normalize:nfkc", fn_nfkc, 1, 1, T_STR, T_STR, NN),
    ROW("normalize:nfkd", fn_nfkd, 1, 1, T_STR, T_STR, NN),
    ROW("replace", fn_replace, 3, 3, T_STR, T_STR, NN),
    ROW("toUpper", fn_to_upper, 1, 1, T_STR, T_STR, NN),
    ROW("toLower", fn_to_lower, 1, 1, T_STR, T_STR, NN),
    ROW("upper", fn_to_upper, 1, 1, T_STR, T_STR, NN),
    ROW("lower", fn_to_lower, 1, 1, T_STR, T_STR, NN),
    ROW("char_length", fn_size, 1, 1, T_STR, T_INT, NN),
    ROW("character_length", fn_size, 1, 1, T_STR, T_INT, NN),
    ROW("split", fn_split, 2, 2, T_STR, T_LIST, NN),
    ROW("sqrt", fn_sqrt, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("exp", fn_exp, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("log", fn_log, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("log10", fn_log10, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("sin", fn_sin, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("cos", fn_cos, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("tan", fn_tan, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("cot", fn_cot, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("sinh", fn_sinh, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("cosh", fn_cosh, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("tanh", fn_tanh, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("coth", fn_coth, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("asin", fn_asin, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("acos", fn_acos, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("atan", fn_atan, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("atan2", fn_atan2, 2, 2, T_NUM, T_FLOAT, NN),
    ROW("degrees", fn_degrees, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("radians", fn_radians, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("haversin", fn_haversin, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("floor", fn_floor, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("ceil", fn_ceil, 1, 1, T_NUM, T_FLOAT, NN),
    ROW("round", fn_round, 1, 3, T_NUM, T_FLOAT, NN),
    ROW("sign", fn_sign, 1, 1, T_NUM, T_INT, NN),
    ROW("e", fn_e, 0, 0, T_ANY, T_FLOAT, 0),
    ROW("pi", fn_pi, 0, 0, T_ANY, T_FLOAT, 0),
    {.name = "rand",
     .impl = (const void *)(uintptr_t)fn_rand,
     .name_len = 4,
     .langs = CY | GR,
     .result_types = T_FLOAT,
     .kind = FUNC_SCALAR,
     .flags = FUNC_READS_RANDOM},
    ROW("id", fn_id, 1, 1, T_NODE | T_REL, T_INT, NN),
    /* Gremlin's steps of the same meaning */
    LROW(GR, "path", fn_object_path, 1, 1, T_LIST, 1u << FMT_TAG_OBJECT_PATH, NN),
    LROW(GR, "path:elements", fn_path_elements, 1, 1, T_ANY, T_ANY, NN),
    LROW(GR, "length", gr_length, 1, 1, T_STR, T_INT, NN),
    LROW(GR, "reverse", gr_reverse, 1, 1, T_ANY, T_ANY, NN),
    LROW(GR, "trim", fn_trim, 1, 1, T_STR, T_STR, NN),
    LROW(GR, "ltrim", fn_ltrim, 1, 1, T_STR, T_STR, NN),
    LROW(GR, "rtrim", fn_rtrim, 1, 1, T_STR, T_STR, NN),
    LROW(GR, "replace", fn_replace_g, 3, 3, T_STR, T_STR, 0),
    LROW(GR, "toUpper", fn_to_upper, 1, 1, T_STR, T_STR, NN),
    LROW(GR, "toLower", fn_to_lower, 1, 1, T_STR, T_STR, NN),
    LROW(GR, "split", fn_split_gremlin, 2, 2, T_STR, T_LIST, 0),
    /* GraphQL's element id and string filters */
    LROW(GQ, "id", fn_id, 1, 1, T_NODE | T_REL, T_INT, NN),
    TEST_ROW(GQ, "contains", fn_contains),
    TEST_ROW(GQ, "startsWith", fn_starts_with),
    TEST_ROW(GQ, "endsWith", fn_ends_with),
    ROW("elementId", fn_element_id, 1, 1, T_NODE | T_REL, T_STR, NN),
    ROW("startNode", fn_start_node, 1, 1, T_REL, T_NODE, NN),
    ROW("endNode", fn_end_node, 1, 1, T_REL, T_NODE, NN),
    ROW("nodes", fn_nodes, 1, 1, T_PATH, T_LIST, NN),
    ROW("relationships", fn_relationships, 1, 1, T_PATH, T_LIST, NN),
    ROW("path", fn_path, 1, 1, T_LIST, T_PATH, NN),
    ROW("delete:items", fn_delete_items, 1, 1, T_ANY, T_LIST, 0),
};

const struct func_entry *exec_fn_core_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
