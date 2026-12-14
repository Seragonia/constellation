#include "exec_internal.h"

#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Gremlin's GType tokens and the conversions around them: typeOf, asNumber(type), asDate, datetime, dateAdd, dateDiff,
 * UUID and fail.
 * Gremlin integers of every width are int64 and BigInteger and BigDecimal are decimals (16-languages.md), so a width
 * token matches every integer, and asNumber checks the width's range and keeps the value in the wider type. */

enum : uint32_t { LANG_CYPHER = 1, LANG_GREMLIN = 4 };

enum gtype : uint8_t {
    G_NONE,
    G_BIGDECIMAL,
    G_BIGINT,
    G_BINARY,
    G_BOOLEAN,
    G_BYTE,
    G_CHAR,
    G_DATETIME,
    G_DOUBLE,
    G_DURATION,
    G_EDGE,
    G_FLOAT,
    G_GRAPH,
    G_INT,
    G_LIST,
    G_LONG,
    G_MAP,
    G_NULL,
    G_NUMBER,
    G_PATH,
    G_PROPERTY,
    G_SET,
    G_SHORT,
    G_STRING,
    G_TREE,
    G_UUID,
    G_VERTEX,
    G_VPROPERTY,
};

/* The GType token and the Java type name typeOf('name') takes, which errors also print. */
static const struct {
    const char *token;
    const char *name;
    uint8_t type;
} gtypes[] = {
    {"BIGDECIMAL", "BigDecimal", G_BIGDECIMAL},
    {"BIGINT", "BigInteger", G_BIGINT},
    {"BINARY", "byte[]", G_BINARY},
    {"BOOLEAN", "Boolean", G_BOOLEAN},
    {"BYTE", "Byte", G_BYTE},
    {"CHAR", "Character", G_CHAR},
    {"DATETIME", "OffsetDateTime", G_DATETIME},
    {"DOUBLE", "Double", G_DOUBLE},
    {"DURATION", "Duration", G_DURATION},
    {"EDGE", "Edge", G_EDGE},
    {"FLOAT", "Float", G_FLOAT},
    {"GRAPH", "Graph", G_GRAPH},
    {"INT", "Integer", G_INT},
    {"LIST", "List", G_LIST},
    {"LONG", "Long", G_LONG},
    {"MAP", "Map", G_MAP},
    {"NULL", "null", G_NULL},
    {"NUMBER", "Number", G_NUMBER},
    {"PATH", "Path", G_PATH},
    {"PROPERTY", "Property", G_PROPERTY},
    {"SET", "Set", G_SET},
    {"SHORT", "Short", G_SHORT},
    {"STRING", "String", G_STRING},
    {"TREE", "Tree", G_TREE},
    {"UUID", "UUID", G_UUID},
    {"VERTEX", "Vertex", G_VERTEX},
    {"VPROPERTY", "VertexProperty", G_VPROPERTY},
};

static bool slice_is(cn_slice text, const char *word)
{
    size_t len = strlen(word);
    return text.len == len && memcmp(text.ptr, word, len) == 0;
}

/* GType.X, X or a Java type name; G_NONE for anything else. */
static uint8_t gtype_of(const val_ref *value, uint32_t *index)
{
    if (value->tag != FMT_TAG_STRING) return G_NONE;
    cn_slice text = value->u.s;
    bool token = text.len > 6 && memcmp(text.ptr, "GType.", 6) == 0;
    if (token) text = (cn_slice){text.ptr + 6, text.len - 6};
    for (uint32_t i = 0; i < sizeof gtypes / sizeof gtypes[0]; i++)
        if (slice_is(text, gtypes[i].token) || (!token && slice_is(text, gtypes[i].name))) {
            *index = i;
            return gtypes[i].type;
        }
    return G_NONE;
}

static bool gtype_matches(uint8_t type, uint8_t tag)
{
    switch (type) {
    case G_NULL: return tag == FMT_TAG_NULL || tag == FMT_TAG_UNBOUND;
    case G_BOOLEAN: return tag == FMT_TAG_TRUE || tag == FMT_TAG_FALSE;
    case G_BYTE:
    case G_SHORT: return false; // no stored integer is narrower than an Int
    case G_INT:
    case G_LONG: return tag == FMT_TAG_INTEGER;
    case G_FLOAT:
    case G_DOUBLE: return tag == FMT_TAG_FLOAT;
    case G_BIGINT:
    case G_BIGDECIMAL: return tag == FMT_TAG_DECIMAL;
    case G_NUMBER: return tag == FMT_TAG_INTEGER || tag == FMT_TAG_FLOAT || tag == FMT_TAG_DECIMAL;
    case G_STRING: return tag == FMT_TAG_STRING;
    case G_BINARY: return tag == FMT_TAG_BYTES;
    case G_DATETIME: return tag == FMT_TAG_DATETIME;
    case G_DURATION: return tag == FMT_TAG_DURATION;
    case G_UUID: return tag == FMT_TAG_UUID;
    case G_LIST: return tag == FMT_TAG_LIST;
    case G_SET: return tag == FMT_TAG_SET;
    case G_MAP: return tag == FMT_TAG_MAP || tag == FMT_TAG_VALUE_MAP;
    case G_VERTEX: return tag == FMT_TAG_NODE;
    case G_EDGE: return tag == FMT_TAG_RELATIONSHIP;
    case G_PATH: return tag == FMT_TAG_PATH || tag == FMT_TAG_OBJECT_PATH;
    case G_PROPERTY:
    case G_VPROPERTY: return tag == FMT_TAG_PROPERTY;
    default: return false; // no value is a char, a graph or a tree
    }
}

/* typeOf(value, type[, declared]): declared is the GType the step that made the value gives it, which the value format
 * does not keep: the integer width of asNumber(width), or GRAPH for the list subgraph() makes. */
static cn_status fn_type_of(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    uint32_t index = 0;
    uint8_t type = gtype_of(&args[1], &index);
    if (type == G_NONE) return fn_value_error(ctx);
    bool match = gtype_matches(type, fn_tag(&args[0]));
    if (n > 2 && !fn_is_null(&args[0])) match = type == gtype_of(&args[2], &index) || (type == G_NUMBER && match);
    *out = (val_ref){.tag = match ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    return CN_OK;
}

static cn_status call_entry(struct exec_ctx *ctx, uint32_t lang, const char *name, const val_ref *args, uint32_t n,
                            val_ref *out)
{
    const struct func_entry *entry = nullptr;
    CN_TRY(exec_func_find(ctx->funcs, lang, (cn_slice){(const uint8_t *)name, strlen(name)}, n, &entry));
    return ((exec_func_fn *)(uintptr_t)entry->impl)(ctx, args, n, out);
}

/* The decimal encoded in enc as a value the evaluation holds. */
static cn_status enc_value(struct exec_ctx *ctx, const struct fn_enc_sink *enc, val_ref *out)
{
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, enc->len, &bytes));
    memcpy(bytes, enc->bytes, enc->len);
    base_cursor cur = {bytes, bytes + enc->len};
    return val_decode(&cur, out) ? CN_OK : CN_ERR_INTERNAL;
}

static cn_status dec_from_chars(struct exec_ctx *ctx, const char *chars, val_ref *out)
{
    const cn_slice text = {(const uint8_t *)chars, strlen(chars)};
    struct base_src src = base_src_slice(&text);
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    CN_TRY(fn_dec_status(ctx, val_dec_parse(&src, &enc.base)));
    return enc_value(ctx, &enc, out);
}

/* A decimal cut toward zero to its integer part. */
static cn_status dec_trunc(struct exec_ctx *ctx, const val_ref *value, val_ref *out)
{
    static const val_ref one = {.tag = FMT_TAG_INTEGER, .u.i = 1};
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    CN_TRY(fn_dec_status(ctx, val_dec_div(value, &one, 0, VAL_ROUND_DOWN, &enc.base)));
    return enc_value(ctx, &enc, out);
}

/* A decimal's integer part as int64; *fits false past the int64 range. */
static cn_status dec_to_int(struct exec_ctx *ctx, const val_ref *value, int64_t *whole, bool *fits)
{
    val_ref cut;
    CN_TRY(dec_trunc(ctx, value, &cut));
    struct fn_enc_sink text = {{fn_enc_write}, 0, {0}};
    CN_TRY(fn_dec_status(ctx, val_dec_text(&cut, &text.base)));
    *fits = text.len < 21;
    if (!*fits) return CN_OK;
    text.bytes[text.len] = 0;
    char *end = nullptr;
    errno = 0;
    *whole = strtoll((const char *)text.bytes, &end, 10);
    *fits = errno == 0 && *end == 0;
    return CN_OK;
}

static cn_status overflow(struct exec_ctx *ctx, const val_ref *number, uint32_t target)
{
    const char *from = number->tag == FMT_TAG_FLOAT     ? "Double"
                       : number->tag == FMT_TAG_DECIMAL ? "BigDecimal"
                       : number->u.i >= INT32_MIN && number->u.i <= INT32_MAX ? "Integer"
                                                                             : "Long";
    const cn_slice names[2] = {{(const uint8_t *)from, strlen(from)},
                               {(const uint8_t *)gtypes[target].name, strlen(gtypes[target].name)}};
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_NUMBER_OUT_OF_RANGE, names, 2);
}

static cn_status to_width(struct exec_ctx *ctx, const val_ref *number, uint8_t type, uint32_t target, val_ref *out)
{
    int64_t whole = 0;
    bool fits = true;
    if (number->tag == FMT_TAG_INTEGER) {
        whole = number->u.i;
    } else if (number->tag == FMT_TAG_FLOAT) {
        double cut = trunc(number->u.f);
        fits = isfinite(cut) && cut >= -0x1p63 && cut < 0x1p63;
        if (fits) whole = (int64_t)cut;
    } else {
        CN_TRY(dec_to_int(ctx, number, &whole, &fits));
    }
    int64_t low = type == G_BYTE ? INT8_MIN : type == G_SHORT ? INT16_MIN : type == G_INT ? INT32_MIN : INT64_MIN;
    int64_t high = type == G_BYTE ? INT8_MAX : type == G_SHORT ? INT16_MAX : type == G_INT ? INT32_MAX : INT64_MAX;
    if (!fits || whole < low || whole > high) return overflow(ctx, number, target);
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = whole};
    return CN_OK;
}

/* asNumber(value, type): asNumber(value) first, then the type's conversion. */
static cn_status fn_as_number_typed(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint32_t target = 0;
    uint8_t type = gtype_of(&args[1], &target);
    val_ref number = args[0];
    if (fn_tag(&number) != FMT_TAG_DECIMAL) CN_TRY(call_entry(ctx, LANG_GREMLIN, "asNumber", &args[0], 1, &number));
    double real = 0;
    char text[400];
    switch (type) {
    case G_NUMBER: *out = number; return CN_OK;
    case G_BYTE:
    case G_SHORT:
    case G_INT:
    case G_LONG: return to_width(ctx, &number, type, target, out);
    case G_FLOAT:
    case G_DOUBLE:
        if (number.tag == FMT_TAG_INTEGER) real = (double)number.u.i;
        else if (number.tag == FMT_TAG_FLOAT) real = number.u.f;
        else if (!fn_number_of(ctx, &number, &real)) return fn_value_error(ctx);
        if (type == G_FLOAT && isfinite(real) && fabs(real) > FLT_MAX) return overflow(ctx, &number, target);
        *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = real};
        return CN_OK;
    case G_BIGINT:
    case G_BIGDECIMAL:
        if (fn_tag(&number) == FMT_TAG_DECIMAL) {
            if (type == G_BIGINT) return dec_trunc(ctx, &number, out);
            *out = number;
            return CN_OK;
        }
        if (number.tag == FMT_TAG_INTEGER) {
            (void)snprintf(text, sizeof text, "%lld", (long long)number.u.i);
        } else {
            if (!isfinite(number.u.f)) return fn_value_error(ctx);
            // %.17g reads back to the same double; BigInteger keeps the integer part.
            (void)snprintf(text, sizeof text, type == G_BIGINT ? "%.0f" : "%.17g",
                           type == G_BIGINT ? trunc(number.u.f) : number.u.f);
        }
        return dec_from_chars(ctx, text, out);
    default: return fn_value_error(ctx); // bind refuses other tokens
    }
}

/* The text an error names a value by, or its type when it has none. */
struct name_sink {
    struct val_sink base;
    uint32_t len;
    uint8_t bytes[200];
};

static cn_status name_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct name_sink *name = (struct name_sink *)(void *)sink;
    if (n > sizeof name->bytes - name->len) return CN_ERR_UNSUPPORTED;
    memcpy(name->bytes + name->len, bytes, n);
    name->len += n;
    return CN_OK;
}

static cn_status parse_error(struct exec_ctx *ctx, const val_ref *value)
{
    struct name_sink name = {{name_write}, 0, {0}};
    cn_slice arg = {(const uint8_t *)"null", 4};
    uint8_t tag = fn_tag(value);
    if (tag == FMT_TAG_LIST || tag == FMT_TAG_SET) {
        arg = (cn_slice){(const uint8_t *)"ArrayList", 9};
    } else if (tag == FMT_TAG_MAP) {
        arg = (cn_slice){(const uint8_t *)"LinkedHashMap", 13};
    } else if (!fn_is_null(value) && val_text(value, VAL_TEXT_PLAIN, &name.base) == CN_OK) {
        arg = (cn_slice){name.bytes, name.len};
    }
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, &arg, 1);
}

/* A date-time from ISO text: with an offset, without one (UTC), or a date alone (its midnight, UTC). */
static cn_status datetime_text(struct exec_ctx *ctx, const val_ref *value, val_ref *out)
{
    static const char *const suffixes[] = {"", "Z", "T00:00Z"};
    struct fn_text text;
    CN_TRY(fn_text_open(&text, ctx, value));
    char buf[96];
    if (text.large || text.len + 8 > sizeof buf) return parse_error(ctx, value);
    for (uint32_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++) {
        size_t extra = strlen(suffixes[i]);
        memcpy(buf, text.bytes, text.len);
        memcpy(buf + text.len, suffixes[i], extra);
        struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
        cn_status status =
            val_temporal_parse(FMT_TAG_DATETIME, (cn_slice){(const uint8_t *)buf, text.len + extra}, &enc.base);
        if (status == CN_OK) return enc_value(ctx, &enc, out);
        if (status != CN_ERR_ARGUMENT) return status;
    }
    return parse_error(ctx, value);
}

/* asDate(value): a date-time as it is, ISO text, or epoch milliseconds. */
static cn_status fn_as_date(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    switch (fn_tag(&args[0])) {
    case FMT_TAG_DATETIME: *out = args[0]; return CN_OK;
    case FMT_TAG_INTEGER: return call_entry(ctx, LANG_CYPHER, "datetime.fromepochmillis", args, 1, out);
    case FMT_TAG_STRING: return datetime_text(ctx, &args[0], out);
    default: return parse_error(ctx, &args[0]);
    }
}

/* datetime(text), or datetime() as null: the statement's time. */
static cn_status fn_datetime(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (fn_is_null(&args[0])) return call_entry(ctx, LANG_CYPHER, "datetime", args, 0, out);
    return datetime_text(ctx, &args[0], out);
}

static int hex_digit(uint8_t c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* UUID(text) in its 8-4-4-4-12 form, or UUID() as null: a random version 4 UUID. */
static cn_status fn_uuid(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_UUID};
    if (fn_is_null(&args[0])) {
        uint64_t halves[2] = {fn_rand_u64(ctx), fn_rand_u64(ctx)};
        memcpy(out->u.raw, halves, 16);
        out->u.raw[6] = (uint8_t)((out->u.raw[6] & 0x0F) | 0x40);
        out->u.raw[8] = (uint8_t)((out->u.raw[8] & 0x3F) | 0x80);
        return CN_OK;
    }
    if (args[0].tag != FMT_TAG_STRING || args[0].u.s.len != 36) return fn_value_error(ctx);
    const uint8_t *text = args[0].u.s.ptr;
    uint32_t at = 0;
    for (uint32_t i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-') return fn_value_error(ctx);
            continue;
        }
        int high = hex_digit(text[i]), low = hex_digit(text[i + 1]);
        if (high < 0 || low < 0) return fn_value_error(ctx);
        out->u.raw[at++] = (uint8_t)(high << 4 | low);
        i++;
    }
    return CN_OK;
}

/* dateAdd(value, unit, n): the date-time moved by n of DT.second, minute, hour or day, its offset kept. */
static cn_status fn_date_add(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (fn_tag(&args[0]) != FMT_TAG_DATETIME || args[2].tag != FMT_TAG_INTEGER || args[1].tag != FMT_TAG_STRING)
        return fn_type_error(ctx);
    cn_slice unit = args[1].u.s;
    for (uint64_t i = unit.len; i > 0; i--)
        if (unit.ptr[i - 1] == '.') {
            unit = (cn_slice){unit.ptr + i, unit.len - i};
            break;
        }
    static const char *const units[] = {"second", "minute", "hour", "day"};
    static const char *const forms[] = {"PT%lldS", "PT%lldM", "PT%lldH", "P%lldD"};
    for (uint32_t i = 0; i < 4; i++) {
        if (unit.len != strlen(units[i]) || memcmp(unit.ptr, units[i], unit.len) != 0) continue;
        char text[32];
        int len = snprintf(text, sizeof text, forms[i], (long long)args[2].u.i);
        val_ref spec = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, (uint32_t)len}}, duration;
        CN_TRY(call_entry(ctx, LANG_CYPHER, "duration", &spec, 1, &duration));
        return fn_temporal_add(ctx, &args[0], &duration, out);
    }
    return fn_value_error(ctx);
}

/* dateDiff(value, other): value minus other in milliseconds, a null other being the epoch. */
static cn_status fn_date_diff(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    static const cn_slice millis = {(const uint8_t *)"epochMillis", 11};
    val_ref left, right = {.tag = FMT_TAG_INTEGER};
    if (fn_tag(&args[0]) != FMT_TAG_DATETIME || (!fn_is_null(&args[1]) && fn_tag(&args[1]) != FMT_TAG_DATETIME))
        return fn_type_error(ctx);
    CN_TRY(fn_temporal_field(ctx, &args[0], millis, &left));
    if (!fn_is_null(&args[1])) CN_TRY(fn_temporal_field(ctx, &args[1], millis, &right));
    *out = (val_ref){.tag = FMT_TAG_INTEGER};
    return ckd_sub(&out->u.i, left.u.i, right.u.i) ? fn_value_error(ctx) : CN_OK;
}

/* fail() and fail(message): the statement stops with the message. */
static cn_status fn_fail(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *)
{
    cn_slice message = {(const uint8_t *)"fail() step triggered", 21};
    if (n > 1 && args[1].tag == FMT_TAG_STRING) message = args[1].u.s;
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, &message, 1);
}

#define ROW(fname, fn, low, high, arg0, result, bits)                                                                  \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn),                                                                            \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = 1u << LANG_GREMLIN,                                                                                      \
     .arg_types = {(arg0)},                                                                                            \
     .result_types = (result) | 1u << FMT_TAG_NULL,                                                                    \
     .argc_min = (low),                                                                                                \
     .argc_max = (high),                                                                                               \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .flags = (bits)}

enum : uint32_t {
    T_BOOL = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE,
    T_NUM = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT | 1u << FMT_TAG_DECIMAL,
    T_DT = 1u << FMT_TAG_DATETIME,
};
enum : uint8_t {
    DET = FUNC_DETERMINISTIC | FUNC_FOLDABLE,
    NN = FUNC_NULL_IN_NULL_OUT,
};

static const struct func_entry rows[] = {
    ROW("typeOf", fn_type_of, 2, 3, PLAN_TYPE_ANY_TAGS, T_BOOL, DET),
    ROW("asNumber", fn_as_number_typed, 2, 2, PLAN_TYPE_ANY_TAGS, T_NUM, DET | NN),
    ROW("asDate", fn_as_date, 1, 1, PLAN_TYPE_ANY_TAGS, T_DT, DET),
    ROW("datetime", fn_datetime, 1, 1, 1u << FMT_TAG_STRING, T_DT, FUNC_DETERMINISTIC | FUNC_READS_CLOCK),
    ROW("uuid", fn_uuid, 1, 1, 1u << FMT_TAG_STRING, 1u << FMT_TAG_UUID, FUNC_READS_RANDOM),
    ROW("dateAdd", fn_date_add, 3, 3, T_DT, T_DT, DET | NN),
    ROW("dateDiff", fn_date_diff, 2, 2, T_DT, 1u << FMT_TAG_INTEGER, DET),
    ROW("fail", fn_fail, 1, 2, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, 0),
};

const struct func_entry *exec_fn_gtype_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
