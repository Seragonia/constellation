#include "exec_internal.h"
#include "exec_regex.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

/* SPARQL 1.1's functions on RDF terms, strings, numbers, dates and hashes (17.4). An error is the unbound value, so
 * BIND leaves its variable unbound, FILTER drops the row and COALESCE moves on. A plain string is the native string
 * (xsd:string); a language-tagged string is an RDF literal. */

enum : uint32_t {
    SP = 1u << 5,
    T_ANY = PLAN_TYPE_ANY_TAGS,
    SECOND_NANOS = 1000000000,
};

#define XSD             "http://www.w3.org/2001/XMLSchema#"
#define RDF_LANG_STRING "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString"

static cn_status error_value(val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_UNBOUND};
    return CN_OK;
}

static cn_status boolean(bool value, val_ref *out)
{
    *out = (val_ref){.tag = value ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    return CN_OK;
}

static cn_status integer(int64_t value, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = value};
    return CN_OK;
}

/* Literals */

/* A string, or the lexical form, language tag, datatype id and direction of an RDF literal. */
struct lit {
    struct fn_text lex;
    struct fn_text lang;
    uint64_t datatype;
    uint8_t dir;
    bool tagged;
};

static cn_status lit_open(struct exec_ctx *ctx, const val_ref *value, struct lit *lit)
{
    *lit = (struct lit){0};
    if (fn_tag(value) != FMT_TAG_RDF_LITERAL) return fn_text_open(&lit->lex, ctx, value);
    uint64_t lex_len = 0, lang_len = 0;
    if (value->tag != FMT_TAG_LOB_REF) {
        base_cursor cur = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
        if (!base_rd_leb128(&cur, &lex_len) || base_cursor_remaining(&cur) < lex_len) return CN_ERR_CORRUPT_TEMP;
        lit->lex = (struct fn_text){.ctx = ctx, .bytes = cur.p, .len = lex_len};
        cur.p += lex_len;
        if (!base_rd_u64le(&cur, &lit->datatype) || !base_rd_leb128(&cur, &lang_len) ||
            base_cursor_remaining(&cur) != lang_len + 1)
            return CN_ERR_CORRUPT_TEMP;
        lit->lang = (struct fn_text){.ctx = ctx, .bytes = cur.p, .len = lang_len};
        lit->dir = cur.p[lang_len];
    } else {
        uint8_t head[24];
        struct fn_text all = {.ctx = ctx, .large = true};
        memcpy(&all.loc, value->u.raw, sizeof all.loc);
        all.len = all.loc.lob.len;
        uint32_t n = all.len < 10 ? (uint32_t)all.len : 10;
        CN_TRY(fn_text_at(&all, 0, head, n));
        base_cursor cur = {head, head + n};
        if (!base_rd_leb128(&cur, &lex_len) || lex_len > all.len) return CN_ERR_CORRUPT_TEMP;
        uint64_t pos = (uint64_t)(cur.p - head);
        lit->lex = (struct fn_text){.ctx = ctx, .loc = all.loc, .head = pos, .len = lex_len, .large = true};
        pos += lex_len;
        if (pos > all.len) return CN_ERR_CORRUPT_TEMP;
        n = all.len - pos < sizeof head ? (uint32_t)(all.len - pos) : (uint32_t)sizeof head;
        CN_TRY(fn_text_at(&all, pos, head, n));
        cur = (base_cursor){head, head + n};
        if (!base_rd_u64le(&cur, &lit->datatype) || !base_rd_leb128(&cur, &lang_len)) return CN_ERR_CORRUPT_TEMP;
        pos += (uint64_t)(cur.p - head);
        if (lang_len >= all.len - pos || all.len - pos - lang_len != 1) return CN_ERR_CORRUPT_TEMP;
        lit->lang = (struct fn_text){.ctx = ctx, .loc = all.loc, .head = pos, .len = lang_len, .large = true};
        CN_TRY(fn_text_at(&all, pos + lang_len, &lit->dir, 1));
    }
    lit->tagged = lit->lang.len > 0;
    return CN_OK;
}

cn_status fn_lexical_text(struct exec_ctx *ctx, const val_ref *value, struct fn_text *lex)
{
    struct lit lit = {0};
    CN_TRY(lit_open(ctx, value, &lit));
    *lex = lit.lex;
    return CN_OK;
}

/* A string argument: a plain string or a language-tagged literal; *okay is false for any other value. */
static cn_status str_arg(struct exec_ctx *ctx, const val_ref *value, struct lit *lit, bool *okay)
{
    uint8_t tag = fn_tag(value);
    *okay = false;
    if (tag != FMT_TAG_STRING && tag != FMT_TAG_RDF_LITERAL) return CN_OK;
    CN_TRY(lit_open(ctx, value, lit));
    *okay = tag == FMT_TAG_STRING || lit->tagged;
    return CN_OK;
}

static cn_status texts_equal(const struct fn_text *left, const struct fn_text *right, bool *equal)
{
    *equal = left->len == right->len;
    return *equal ? fn_text_equal_at(left, 0, right, equal) : CN_OK;
}

/* 17.4.3.1.1: both plain, both with the same language tag, or a tagged first and a plain second. */
static cn_status compatible(const struct lit *first, const struct lit *second, bool *okay)
{
    *okay = !second->tagged;
    if (*okay || !first->tagged) return CN_OK;
    return texts_equal(&first->lang, &second->lang, okay);
}

/* After a tagged result's lexical form: model's datatype, language and direction. */
static cn_status lit_tail(struct fn_out *out, const struct lit *model)
{
    uint8_t datatype[8];
    base_put_le64(datatype, model->datatype);
    CN_TRY(fn_out_add(out, datatype, 8));
    CN_TRY(fn_out_leb(out, model->lang.len));
    CN_TRY(fn_text_copy(out, &model->lang, 0, model->lang.len));
    return fn_out_add(out, &model->dir, 1);
}

/* [from, upto) of text: a plain string, or a literal with the tag of model when model is tagged. */
static cn_status lit_piece(struct exec_ctx *ctx, const struct lit *model, const struct fn_text *text, uint64_t from,
                           uint64_t upto, val_ref *out)
{
    struct fn_out result;
    fn_out_init(&result, ctx, model->tagged ? FMT_TAG_RDF_LITERAL : FMT_TAG_STRING);
    cn_status status = model->tagged ? fn_out_leb(&result, upto - from) : CN_OK;
    if (status == CN_OK) status = fn_text_copy(&result, text, from, upto);
    if (status == CN_OK && model->tagged) status = lit_tail(&result, model);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status text_out(struct exec_ctx *ctx, uint8_t tag, const char *text, size_t n, val_ref *out)
{
    struct fn_out result;
    fn_out_init(&result, ctx, tag);
    cn_status status = fn_out_add(&result, (const uint8_t *)text, n);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* Terms */

static bool is_literal_tag(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_FALSE:
    case FMT_TAG_TRUE:
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
    case FMT_TAG_STRING:
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION:
    case FMT_TAG_DECIMAL:
    case FMT_TAG_RDF_LITERAL: return true;
    default: return false;
    }
}

static cn_status fn_isiri(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    return fn_is_null(&args[0]) ? error_value(out) : boolean(fn_tag(&args[0]) == FMT_TAG_IRI, out);
}

static cn_status fn_isblank(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    return fn_is_null(&args[0]) ? error_value(out) : boolean(args[0].tag == FMT_TAG_BLANK_NODE, out);
}

/* BNODE(): a fresh blank node on every call; the front end lowers the form with an argument. */
static cn_status fn_bnode(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    uint64_t id = 0;
    CN_TRY(exec_eval_blank_id(ctx, &id));
    *out = (val_ref){.tag = FMT_TAG_BLANK_NODE, .u.i = (int64_t)id};
    return CN_OK;
}

static cn_status fn_isliteral(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    return fn_is_null(&args[0]) ? error_value(out) : boolean(is_literal_tag(fn_tag(&args[0])), out);
}

static cn_status float_of(struct exec_ctx *ctx, const val_ref *value, double *num, bool *okay, bool *single);
static cn_status derived_integer(struct exec_ctx *ctx, const val_ref *value, val_ref *out, bool *okay);
static cn_status derived_canonical(struct exec_ctx *ctx, const val_ref *value, uint8_t **canon, uint32_t *n,
                                   bool *okay);
static bool canonical_int64(const uint8_t *canon, uint32_t n, int64_t *whole);

static cn_status fn_isnumeric(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref number;
    if (fn_is_null(&args[0])) return error_value(out);
    CN_TRY(fn_sparql_native(ctx, &args[0], &number));
    const uint8_t tag = fn_tag(&number);
    return boolean(tag == FMT_TAG_INTEGER || tag == FMT_TAG_FLOAT || tag == FMT_TAG_DECIMAL, out);
}

static cn_status fn_bound(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    return boolean(!fn_is_null(&args[0]), out);
}

static cn_status fn_sameterm(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    int8_t tri = 0;
    if (fn_is_null(&args[0]) || fn_is_null(&args[1])) return error_value(out);
    CN_TRY(val_equal(&args[0], &args[1], VAL_CMP_SPARQL_TERM, ctx->vals, &tri));
    return boolean(tri == 1, out);
}

static cn_status fn_coalesce(struct exec_ctx *, const val_ref *args, uint32_t n, val_ref *out)
{
    for (uint32_t i = 0; i < n; i++)
        if (!fn_is_null(&args[i])) {
            *out = args[i];
            return CN_OK;
        }
    return error_value(out);
}

/* The effective boolean value (17.2.2); *okay is false where it is an error. */
static cn_status literal_ebv(struct exec_ctx *ctx, const struct lit *lit, bool *truth, bool *okay);

cn_status fn_sparql_ebv(struct exec_ctx *ctx, const val_ref *value, bool *truth, bool *okay)
{
    *okay = true;
    switch (fn_tag(value)) {
    case FMT_TAG_TRUE: *truth = true; return CN_OK;
    case FMT_TAG_FALSE: *truth = false; return CN_OK;
    case FMT_TAG_INTEGER: *truth = value->u.i != 0; return CN_OK;
    case FMT_TAG_FLOAT: *truth = value->u.f != 0 && !isnan(value->u.f); return CN_OK;
    case FMT_TAG_DECIMAL: {
        int8_t tri = 0;
        const val_ref zero = {.tag = FMT_TAG_INTEGER};
        CN_TRY(val_equal(value, &zero, VAL_CMP_SPARQL_VALUE, ctx->vals, &tri));
        *truth = tri != 1;
        return CN_OK;
    }
    case FMT_TAG_STRING:
    case FMT_TAG_RDF_LITERAL: {
        struct lit lit = {0};
        CN_TRY(str_arg(ctx, value, &lit, okay));
        if (!*okay) return literal_ebv(ctx, &lit, truth, okay);
        *truth = *okay && lit.lex.len > 0;
        return CN_OK;
    }
    default: *okay = false; return CN_OK;
    }
}

static cn_status fn_if(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool truth = false, okay = false;
    CN_TRY(fn_sparql_ebv(ctx, &args[0], &truth, &okay));
    if (!okay) return error_value(out);
    *out = args[truth ? 1 : 2];
    return CN_OK;
}

struct sink_out {
    struct val_sink base;
    struct fn_out *out;
};

static cn_status sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return fn_out_add(((struct sink_out *)(void *)sink)->out, bytes, n);
}

/* The shortest digits that read back as value, as d.dddesnn with precision digits after the point; single: read back
 * as a float. */
static int shortest(double value, bool single, char digits[40])
{
    int precision = 0;
    for (; precision < (single ? 9 : 17); precision++) {
        (void)snprintf(digits, 40, "%.*e", precision, value);
        if (single ? strtof(digits, nullptr) == (float)value : strtod(digits, nullptr) == value) break;
    }
    return precision;
}

/* The canonical form of an xsd:double or xsd:float (single: the value is a float): the shortest digits that read back
 * to the same value, as d.dddEn. */
static int real_text(double value, bool single, char *text, size_t cap)
{
    if (isnan(value)) return snprintf(text, cap, "NaN");
    if (isinf(value)) return snprintf(text, cap, value < 0 ? "-INF" : "INF");
    char digits[40];
    (void)shortest(value, single, digits);
    char *exponent = strchr(digits, 'e');
    *exponent = 0;
    long power = strtol(exponent + 1, nullptr, 10);
    return snprintf(text, cap, "%s%sE%ld", digits, strchr(digits, '.') != nullptr ? "" : ".0", power);
}

/* XPath's cast of a double or float to a string: its canonical form, but plain digits from 0.000001 up to 1000000. */
static int xpath_text(double value, bool single, char *text, size_t cap)
{
    const double size = fabs(value);
    if (size != 0 && !(size >= 1e-6 && size < 1e6)) return real_text(value, single, text, cap);
    char digits[40];
    const int precision = shortest(value, single, digits);
    const int places = precision - (int)strtol(strchr(digits, 'e') + 1, nullptr, 10);
    return snprintf(text, cap, "%.*f", places > 0 ? places : 0, value);
}

static cn_status decimal_zeros(struct fn_out *out, uint64_t n)
{
    uint8_t zeros[128];
    memset(zeros, '0', sizeof zeros);
    while (n > 0) {
        uint64_t take = n < sizeof zeros ? n : sizeof zeros;
        CN_TRY(fn_out_add(out, zeros, take));
        n -= take;
    }
    return CN_OK;
}

/* Large decimals store the least significant limb first, so STR reads them backward in blocks. */
static cn_status decimal_large(struct exec_ctx *ctx, const val_ref *value, struct fn_out *out)
{
    struct fn_text body = {.ctx = ctx, .large = true};
    memcpy(&body.loc, value->u.raw, sizeof body.loc);
    body.len = body.loc.lob.len;
    uint8_t bytes[1024];
    uint32_t n = body.len < 19 ? (uint32_t)body.len : 19;
    CN_TRY(fn_text_at(&body, 0, bytes, n));
    base_cursor head = {bytes, bytes + n};
    uint8_t sign = 0;
    uint64_t scale = 0, limbs = 0;
    if (!base_rd_u8(&head, &sign) || !base_rd_u64le(&head, &scale) || !base_rd_leb128(&head, &limbs))
        return CN_ERR_CORRUPT_TEMP;
    uint64_t start = (uint64_t)(head.p - bytes);
    if ((body.len - start) % 4 || limbs != (body.len - start) / 4) return CN_ERR_CORRUPT_TEMP;
    if (sign) CN_TRY(fn_out_add(out, (const uint8_t *)"-", 1));
    bool first = true;
    uint64_t fraction = (int64_t)scale > 0 ? scale : 0;
    while (limbs) {
        uint32_t count = limbs < sizeof bytes / 4 ? (uint32_t)limbs : sizeof bytes / 4;
        CN_TRY(fn_text_at(&body, start + 4 * (limbs - count), bytes, 4 * count));
        while (count) {
            uint32_t limb = 0;
            memcpy(&limb, bytes + 4 * --count, 4);
            char digits[12];
            uint32_t width = (uint32_t)snprintf(digits, sizeof digits, first ? "%u" : "%09u", limb);
            uint64_t right = 9 * --limbs;
            if (first && fraction >= right + width) {
                CN_TRY(fn_out_add(out, (const uint8_t *)"0.", 2));
                CN_TRY(decimal_zeros(out, fraction - right - width));
            }
            first = false;
            if (fraction > right && fraction < right + width) {
                uint64_t split = right + width - fraction;
                CN_TRY(fn_out_add(out, (const uint8_t *)digits, split));
                CN_TRY(fn_out_add(out, (const uint8_t *)".", 1));
                CN_TRY(fn_out_add(out, (const uint8_t *)digits + split, width - split));
            } else {
                CN_TRY(fn_out_add(out, (const uint8_t *)digits, width));
                if (right && fraction == right) CN_TRY(fn_out_add(out, (const uint8_t *)".", 1));
            }
        }
    }
    if (fraction) return CN_OK;
    CN_TRY(decimal_zeros(out, 0 - scale));
    return fn_out_add(out, (const uint8_t *)".0", 2);
}

/* The lexical form of a literal value, or the text of an IRI; *okay is false for a blank node. */
static cn_status lexical(struct exec_ctx *ctx, const val_ref *value, val_ref *out, bool *okay)
{
    uint8_t tag = fn_tag(value);
    *okay = tag != FMT_TAG_BLANK_NODE && (tag == FMT_TAG_IRI || is_literal_tag(tag));
    if (!*okay || tag == FMT_TAG_STRING) {
        if (*okay) *out = *value;
        return CN_OK;
    }
    if (tag == FMT_TAG_IRI || tag == FMT_TAG_RDF_LITERAL) {
        struct lit lit = {0};
        CN_TRY(lit_open(ctx, value, &lit));
        return lit_piece(ctx, &(struct lit){0}, &lit.lex, 0, lit.lex.len, out);
    }
    if (tag == FMT_TAG_FLOAT) {
        char text[48];
        int n = real_text(value->u.f, false, text, sizeof text);
        return text_out(ctx, FMT_TAG_STRING, text, (size_t)n, out);
    }
    struct fn_out result;
    struct sink_out sink = {{sink_write}, &result};
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    bool large_decimal = tag == FMT_TAG_DECIMAL && value->tag == FMT_TAG_LOB_REF;
    cn_status status = large_decimal            ? decimal_large(ctx, value, &result)
                       : tag == FMT_TAG_DECIMAL ? val_dec_text(value, &sink.base)
                                                : val_text(value, VAL_TEXT_PLAIN, &sink.base);
    // xsd:decimal's canonical form always has a point
    if (status == CN_OK && tag == FMT_TAG_DECIMAL && !large_decimal) {
        struct fn_text text = {.ctx = ctx, .bytes = result.buf, .len = result.len};
        const struct fn_text point = {.ctx = ctx, .bytes = (const uint8_t *)".", .len = 1};
        uint64_t pos = 0;
        status = result.large ? CN_OK : fn_text_find(&text, &point, 0, &pos);
        if (status == CN_OK && !result.large && pos == UINT64_MAX)
            status = fn_out_add(&result, (const uint8_t *)".0", 2);
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_str(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool okay = false;
    CN_TRY(lexical(ctx, &args[0], out, &okay));
    return okay ? CN_OK : error_value(out);
}

static cn_status fn_lang(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (!is_literal_tag(tag)) return error_value(out);
    if (tag != FMT_TAG_RDF_LITERAL) return text_out(ctx, FMT_TAG_STRING, "", 0, out);
    struct lit lit = {0};
    CN_TRY(lit_open(ctx, &args[0], &lit));
    return lit_piece(ctx, &(struct lit){0}, &lit.lang, 0, lit.lang.len, out);
}

static cn_status text_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n);

struct iri_stack {
    struct pc_array pieces;
    uint64_t n;
};

static cn_status iri_push(void *ctx, const struct base_iri_piece *piece)
{
    struct iri_stack *stack = ctx;
    return pc_array_set(&stack->pieces, stack->n++, piece);
}

static cn_status iri_pop(void *ctx, struct base_iri_piece *piece)
{
    struct iri_stack *stack = ctx;
    if (stack->n == 0) return CN_ERR_INTERNAL;
    return pc_array_get(&stack->pieces, --stack->n, piece);
}

static cn_status iri_resolve(struct exec_ctx *ctx, struct fn_text *texts, struct fn_out *out)
{
    struct iri_stack stack = {0};
    const struct base_src ref = {texts[0].len, text_read_at, &texts[0]};
    const struct base_src base = {texts[1].len, text_read_at, &texts[1]};
    const struct base_iri_stack ops = {iri_push, iri_pop, &stack};
    uint64_t len = 0;
    bool absolute = false;
    CN_TRY(base_iri_absolute(&ref, &absolute));
    if (absolute) return fn_text_copy(out, &texts[0], 0, texts[0].len);
    CN_TRY(pc_array_open(&stack.pieces, &ctx->run, sizeof(struct base_iri_piece), PC_HINT_GROW));
    cn_status status = base_iri_resolve(&ref, &base, &ops, &len);
    for (uint64_t i = 0; status == CN_OK && i < stack.n; i++) {
        struct base_iri_piece piece;
        status = pc_array_get(&stack.pieces, i, &piece);
        if (status == CN_OK) status = fn_text_copy(out, &texts[piece.from], piece.start, piece.end);
    }
    pc_array_close(&stack.pieces);
    return status;
}

/* The bytes of a text value in the expression area. */
static cn_status text_bytes(struct exec_ctx *ctx, const val_ref *value, const uint8_t **bytes, uint32_t *len)
{
    struct fn_text text = {0};
    CN_TRY(fn_text_open(&text, ctx, value));
    if (!text.large) {
        *bytes = text.bytes;
        *len = (uint32_t)text.len;
        return CN_OK;
    }
    uint8_t *copy = nullptr;
    if (text.len > UINT32_MAX) return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "IRIs past 4 GB");
    CN_TRY(exec_func_bytes(ctx, (uint32_t)text.len, &copy));
    CN_TRY(fn_text_at(&text, 0, copy, (uint32_t)text.len));
    *bytes = copy;
    *len = (uint32_t)text.len;
    return CN_OK;
}

/* IRI(text [, base]): the IRI with that text, resolved against base (RFC 3986) when it is given; an IRI argument is
 * returned as it is. */
static cn_status fn_iri(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag != FMT_TAG_IRI && tag != FMT_TAG_STRING) return error_value(out);
    if (n == 1 && tag == FMT_TAG_IRI) {
        *out = args[0];
        return CN_OK;
    }
    if (n == 2 && fn_tag(&args[1]) != FMT_TAG_IRI && fn_tag(&args[1]) != FMT_TAG_STRING) return error_value(out);
    struct fn_text texts[3] = {[BASE_IRI_SLASH] = {.bytes = (const uint8_t *)"/", .len = 1}};
    CN_TRY(fn_text_open(&texts[0], ctx, args));
    if (n == 2) CN_TRY(fn_text_open(&texts[1], ctx, args + 1));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_IRI);
    cn_status status = n == 2 ? iri_resolve(ctx, texts, &result) : fn_text_copy(&result, texts, 0, texts[0].len);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* Strings */

static cn_status fn_strlen(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct lit lit = {0};
    bool okay = false;
    uint64_t count = 0;
    CN_TRY(str_arg(ctx, &args[0], &lit, &okay));
    if (!okay) return error_value(out);
    CN_TRY(fn_cp_count(&lit.lex, &count));
    return integer((int64_t)count, out);
}

/* UCASE and LCASE: the mapped text keeps the language tag. The length comes first in a tagged literal, so the mapped
 * text is counted beforehand. */
static cn_status case_of(struct exec_ctx *ctx, const val_ref *args, bool upper, val_ref *out)
{
    struct lit lit = {0};
    bool okay = false;
    uint64_t bytes = 0;
    CN_TRY(str_arg(ctx, &args[0], &lit, &okay));
    if (!okay) return error_value(out);
    CN_TRY(fn_case_copy(nullptr, &lit.lex, upper, &bytes));
    struct fn_out result;
    fn_out_init(&result, ctx, lit.tagged ? FMT_TAG_RDF_LITERAL : FMT_TAG_STRING);
    cn_status status = lit.tagged ? fn_out_leb(&result, bytes) : CN_OK;
    if (status == CN_OK) status = fn_case_copy(&result, &lit.lex, upper, &bytes);
    if (status == CN_OK && lit.tagged) status = lit_tail(&result, &lit);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_ucase(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return case_of(ctx, args, true, out);
}

static cn_status fn_lcase(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return case_of(ctx, args, false, out);
}

static cn_status two_strings(struct exec_ctx *ctx, const val_ref *args, struct lit *first, struct lit *second,
                             bool *okay)
{
    bool other = false;
    CN_TRY(str_arg(ctx, &args[0], first, okay));
    if (*okay) CN_TRY(str_arg(ctx, &args[1], second, &other));
    *okay = *okay && other;
    return *okay ? compatible(first, second, okay) : CN_OK;
}

enum : uint8_t { STARTS, ENDS, CONTAINS, BEFORE, AFTER };

static cn_status string_test(struct exec_ctx *ctx, const val_ref *args, uint8_t kind, val_ref *out)
{
    struct lit hay = {0}, needle = {0};
    bool okay = false, found = false;
    uint64_t pos = UINT64_MAX;
    CN_TRY(two_strings(ctx, args, &hay, &needle, &okay));
    if (!okay) return error_value(out);
    if (kind == CONTAINS || kind == BEFORE || kind == AFTER) {
        CN_TRY(fn_text_find(&hay.lex, &needle.lex, 0, &pos));
        found = pos != UINT64_MAX;
    } else if (needle.lex.len <= hay.lex.len) {
        CN_TRY(fn_text_equal_at(&hay.lex, kind == STARTS ? 0 : hay.lex.len - needle.lex.len, &needle.lex, &found));
    }
    if (kind < BEFORE) return boolean(found, out);
    if (!found) return text_out(ctx, FMT_TAG_STRING, "", 0, out);
    uint64_t from = kind == BEFORE ? 0 : pos + needle.lex.len, upto = kind == BEFORE ? pos : hay.lex.len;
    return lit_piece(ctx, &hay, &hay.lex, from, upto, out);
}

static cn_status fn_strstarts(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return string_test(ctx, args, STARTS, out);
}

static cn_status fn_strends(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return string_test(ctx, args, ENDS, out);
}

static cn_status fn_contains(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return string_test(ctx, args, CONTAINS, out);
}

static cn_status fn_strbefore(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return string_test(ctx, args, BEFORE, out);
}

static cn_status fn_strafter(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return string_test(ctx, args, AFTER, out);
}

/* A pattern, replacement or flags argument: a string without a language tag. */
static cn_status plain_arg(struct exec_ctx *ctx, const val_ref *value, struct lit *lit, bool *okay)
{
    CN_TRY(str_arg(ctx, value, lit, okay));
    *okay = *okay && !lit->tagged;
    return CN_OK;
}

/* REGEX(text, pattern [, flags]): XPath's syntax; a match may be anywhere in the text. */
static cn_status fn_regex(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct lit subject = {0}, pattern = {0}, flags = {0};
    bool okay = false, found = false;
    CN_TRY(two_strings(ctx, args, &subject, &pattern, &okay));
    if (!okay || pattern.tagged) return error_value(out);
    if (n == 3) {
        CN_TRY(plain_arg(ctx, &args[2], &flags, &okay));
        if (!okay) return error_value(out);
    }
    cn_status status = exec_regex_test(ctx, EXEC_REGEX_XPATH, &pattern.lex, n == 3 ? &flags.lex : nullptr, &subject.lex,
                                       EXEC_REGEX_SEARCH, true, &found);
    if (status == CN_ERR_ARGUMENT) return error_value(out);
    CN_TRY(status);
    return boolean(found, out);
}

/* REPLACE(text, pattern, replacement [, flags]): replaces every match; the result keeps the language tag of the
 * text. */
static cn_status fn_replace_regex(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct lit text = {0}, pattern = {0}, with = {0}, flags = {0};
    bool okay = false, failed = false;
    CN_TRY(two_strings(ctx, args, &text, &pattern, &okay));
    if (!okay || pattern.tagged) return error_value(out);
    CN_TRY(str_arg(ctx, &args[2], &with, &okay));
    if (okay) CN_TRY(compatible(&text, &with, &okay));
    if (!okay) return error_value(out);
    if (n == 4) {
        CN_TRY(plain_arg(ctx, &args[3], &flags, &okay));
        if (!okay) return error_value(out);
    }
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = exec_regex_replace(ctx, &pattern.lex, n == 4 ? &flags.lex : nullptr, &text.lex, &with.lex,
                                          &result, true, &failed);
    if (status == CN_ERR_ARGUMENT) {
        status = CN_OK;
        failed = true;
    }
    if (status != CN_OK || failed) {
        fn_out_close(&result);
        return status != CN_OK ? status : error_value(out);
    }
    val_ref piece;
    CN_TRY(fn_out_end(&result, &piece));
    if (!text.tagged) {
        *out = piece;
        return CN_OK;
    }
    struct fn_text replaced;
    CN_TRY(fn_text_open(&replaced, ctx, &piece));
    return lit_piece(ctx, &text, &replaced, 0, replaced.len, out);
}

/* XPath's round: half toward positive infinity. */
static double xpath_round(double value)
{
    if (isnan(value) || isinf(value) || fabs(value) >= 0x1p52) return value;
    double result = floor(value + 0.5);
    return result == 0 && signbit(value) ? -0.0 : result;
}

/* SUBSTR(text, start [, length]): XPath's fn:substring, 1-based, with rounded positions. */
static cn_status fn_substr(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct lit lit = {0};
    bool okay = false;
    double start = 0, length = INFINITY;
    CN_TRY(str_arg(ctx, &args[0], &lit, &okay));
    if (!okay || !fn_number_of(ctx, &args[1], &start) || (n == 3 && !fn_number_of(ctx, &args[2], &length)))
        return error_value(out);
    double first = xpath_round(start), last = n == 3 ? first + xpath_round(length) : INFINITY;
    uint64_t from = 0, upto = 0;
    if (!(last > first) || !(last > 1) || isnan(first)) return lit_piece(ctx, &lit, &lit.lex, 0, 0, out);
    double low = first < 1 ? 1 : first;
    CN_TRY(fn_cp_offset(&lit.lex, low - 1 >= 0x1p63 ? UINT64_MAX : (uint64_t)(low - 1), &from));
    if (last - low >= 0x1p63) {
        upto = lit.lex.len;
    } else {
        struct fn_cps cps;
        uint32_t code_point = 0, step = 0;
        cn_status status = CN_OK;
        fn_cps_open(&cps, &lit.lex, from);
        for (uint64_t i = (uint64_t)(last - low); i > 0 && (status = fn_cps_next(&cps, &code_point, &step)) == CN_OK;
             i--) {
        }
        if (status != CN_OK && status != CN_EOF) return status;
        upto = cps.pos;
    }
    return lit_piece(ctx, &lit, &lit.lex, from, upto, out);
}

static cn_status fn_concat(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct lit first = {0}, lit = {0};
    bool okay = true, same = n > 0;
    uint64_t total = 0;
    for (uint32_t i = 0; i < n && okay; i++) {
        CN_TRY(str_arg(ctx, &args[i], &lit, &okay));
        if (!okay) break;
        bool equal = lit.tagged;
        if (i == 0) first = lit;
        if (equal && i > 0) CN_TRY(texts_equal(&first.lang, &lit.lang, &equal));
        same = same && equal;
        total += lit.lex.len;
    }
    if (!okay) return error_value(out);
    struct fn_out result;
    fn_out_init(&result, ctx, same ? FMT_TAG_RDF_LITERAL : FMT_TAG_STRING);
    cn_status status = same ? fn_out_leb(&result, total) : CN_OK;
    for (uint32_t i = 0; i < n && status == CN_OK; i++) {
        status = lit_open(ctx, &args[i], &lit);
        if (status == CN_OK) status = fn_text_copy(&result, &lit.lex, 0, lit.lex.len);
    }
    if (status == CN_OK && same) status = lit_tail(&result, &first);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static cn_status fn_encode_for_uri(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    static const char hex[] = "0123456789ABCDEF";
    struct lit lit = {0};
    bool okay = false;
    CN_TRY(str_arg(ctx, &args[0], &lit, &okay));
    if (!okay) return error_value(out);
    struct fn_out result;
    uint8_t window[256], coded[3 * sizeof window];
    cn_status status = CN_OK;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    for (uint64_t off = 0; off < lit.lex.len && status == CN_OK;) {
        uint32_t n = lit.lex.len - off < sizeof window ? (uint32_t)(lit.lex.len - off) : (uint32_t)sizeof window;
        uint32_t len = 0;
        status = fn_text_at(&lit.lex, off, window, n);
        for (uint32_t i = 0; i < n && status == CN_OK; i++) {
            uint8_t byte = window[i];
            bool plain = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') ||
                         byte == '-' || byte == '_' || byte == '.' || byte == '~';
            if (plain) {
                coded[len++] = byte;
            } else {
                coded[len++] = '%';
                coded[len++] = (uint8_t)hex[byte >> 4];
                coded[len++] = (uint8_t)hex[byte & 15];
            }
        }
        if (status == CN_OK) status = fn_out_add(&result, coded, len);
        off += n;
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static uint8_t lower_ascii(uint8_t byte)
{
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + 32) : byte;
}

/* Whether text[0, n) equals range[0, n), ignoring ASCII case. */
static cn_status fold_equal(const struct fn_text *text, const struct fn_text *range, uint64_t n, bool *equal)
{
    uint8_t left[128], right[128];
    *equal = true;
    for (uint64_t off = 0; off < n && *equal;) {
        uint32_t step = n - off < sizeof left ? (uint32_t)(n - off) : (uint32_t)sizeof left;
        CN_TRY(fn_text_at(text, off, left, step));
        CN_TRY(fn_text_at(range, off, right, step));
        for (uint32_t i = 0; i < step && *equal; i++) *equal = lower_ascii(left[i]) == lower_ascii(right[i]);
        off += step;
    }
    return CN_OK;
}

/* LANGMATCHES(tag, range): RFC 4647 basic filtering; "*" matches any tag. */
static cn_status fn_langmatches(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_text tag = {0}, range = {0};
    if (fn_tag(&args[0]) != FMT_TAG_STRING || fn_tag(&args[1]) != FMT_TAG_STRING) return error_value(out);
    CN_TRY(fn_text_open(&tag, ctx, &args[0]));
    CN_TRY(fn_text_open(&range, ctx, &args[1]));
    uint8_t star = 0, next = 0;
    if (range.len == 1) CN_TRY(fn_text_at(&range, 0, &star, 1));
    if (star == '*') return boolean(tag.len > 0, out);
    if (range.len == 0 || tag.len < range.len) return boolean(false, out);
    if (tag.len > range.len) CN_TRY(fn_text_at(&tag, range.len, &next, 1));
    if (tag.len > range.len && next != '-') return boolean(false, out);
    bool equal = false;
    CN_TRY(fold_equal(&tag, &range, range.len, &equal));
    return boolean(equal, out);
}

/* Numbers */

static cn_status sign_of(struct exec_ctx *ctx, const val_ref *value, int8_t *sign)
{
    const val_ref zero = {.tag = FMT_TAG_INTEGER};
    uint8_t rel = 0;
    return val_compare(value, &zero, VAL_CMP_SPARQL_VALUE, ctx->vals, sign, &rel);
}

enum : uint8_t { R_ABS, R_CEIL, R_FLOOR, R_ROUND };

/* The floor, ceiling, XPath rounding, or absolute value of a decimal. */
static cn_status dec_round(struct exec_ctx *ctx, const val_ref *value, uint8_t how, val_ref *out)
{
    static const val_ref one = {.tag = FMT_TAG_INTEGER, .u.i = 1}, zero = {.tag = FMT_TAG_INTEGER};
    int8_t sign = 0;
    CN_TRY(sign_of(ctx, value, &sign));
    if (how == R_ABS) {
        if (sign >= 0) {
            *out = *value;
            return CN_OK;
        }
        return fn_decimal(ctx, VAL_DEC_SUB, &zero, value, 0, 0, out);
    }
    val_ref base = *value, cut;
    if (how == R_ROUND) {
        static const uint8_t half_text[] = "0.5";
        const cn_slice half_slice = {half_text, 3};
        struct base_src src = base_src_slice(&half_slice);
        struct fn_enc_sink half = {{fn_enc_write}, 0, {0}};
        val_ref half_value;
        CN_TRY(val_dec_parse(&src, &half.base));
        base_cursor cur = {half.bytes, half.bytes + half.len};
        if (!val_decode(&cur, &half_value)) return CN_ERR_INTERNAL;
        CN_TRY(fn_decimal(ctx, VAL_DEC_ADD, value, &half_value, 0, 0, &base));
        CN_TRY(sign_of(ctx, &base, &sign));
    }
    CN_TRY(fn_decimal(ctx, VAL_DEC_DIV, &base, &one, 0, VAL_ROUND_DOWN, &cut));
    int8_t tri = 0;
    CN_TRY(val_equal(&cut, &base, VAL_CMP_SPARQL_VALUE, ctx->vals, &tri));
    bool down = how != R_CEIL && sign < 0, raise = how == R_CEIL && sign > 0;
    if (tri == 1 || (!down && !raise)) {
        *out = cut;
        return CN_OK;
    }
    return fn_decimal(ctx, down ? VAL_DEC_SUB : VAL_DEC_ADD, &cut, &one, 0, 0, out);
}

static cn_status rounding(struct exec_ctx *ctx, const val_ref *value, uint8_t how, val_ref *out)
{
    if (fn_tag(value) == FMT_TAG_DECIMAL) return dec_round(ctx, value, how, out);
    if (value->tag == FMT_TAG_INTEGER) {
        if (how == R_ABS && value->u.i == INT64_MIN) {
            static const char digits[] = "9223372036854775808";
            return fn_xsd_out(ctx, "integer", (const uint8_t *)digits, sizeof digits - 1, out);
        }
        return integer(how == R_ABS && value->u.i < 0 ? -value->u.i : value->u.i, out);
    }
    if (value->tag == FMT_TAG_RDF_LITERAL) {
        uint8_t *canon = nullptr;
        uint32_t n = 0;
        int64_t whole = 0;
        bool okay = false;
        CN_TRY(derived_canonical(ctx, value, &canon, &n, &okay));
        if (okay && canonical_int64(canon, n, &whole)) {
            val_ref integer_value = {.tag = FMT_TAG_INTEGER, .u.i = whole};
            return rounding(ctx, &integer_value, how, out);
        }
        // Past int64 the value is an xsd:integer of its canonical digits: ABS drops a minus sign, and the other
        // roundings leave the value unchanged.
        if (okay) {
            if (how == R_ABS && canon[0] == '-') {
                canon++;
                n--;
            }
            return fn_xsd_out(ctx, "integer", canon, n, out);
        }
    }
    double num = 0;
    bool float_lit = false, single = false;
    if (value->tag == FMT_TAG_FLOAT)
        num = value->u.f;
    else
        CN_TRY(float_of(ctx, value, &num, &float_lit, &single));
    if (value->tag != FMT_TAG_FLOAT && !float_lit) return error_value(out);
    double result = how == R_ABS     ? fabs(num)
                    : how == R_CEIL  ? ceil(num)
                    : how == R_FLOOR ? floor(num)
                                     : xpath_round(num);
    if (!single) {
        *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = result};
        return CN_OK;
    }
    return fn_sparql_float(ctx, result, out);
}

static cn_status fn_abs(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return rounding(ctx, &args[0], R_ABS, out);
}

static cn_status fn_ceil(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return rounding(ctx, &args[0], R_CEIL, out);
}

static cn_status fn_floor(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return rounding(ctx, &args[0], R_FLOOR, out);
}

static cn_status fn_round(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return rounding(ctx, &args[0], R_ROUND, out);
}

static cn_status fn_rand(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = (double)(fn_rand_u64(ctx) >> 11) * 0x1p-53};
    return CN_OK;
}

/* Dates */

/* NOW(): the statement's clock, with its offset. */
static cn_status fn_now(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    int64_t nanos = ctx->clock_utc_ns, seconds = nanos / SECOND_NANOS, frac = nanos % SECOND_NANOS;
    if (frac < 0) {
        frac += SECOND_NANOS;
        seconds--;
    }
    *out = (val_ref){.tag = FMT_TAG_DATETIME};
    base_put_le_n(out->u.raw, (uint64_t)seconds, 8);
    base_put_le_n(out->u.raw + 8, (uint64_t)frac, 4);
    base_put_le_n(out->u.raw + 12, (uint64_t)(int64_t)ctx->clock_offset_s, 4);
    return CN_OK;
}

static bool has_date(uint8_t tag)
{
    return tag == FMT_TAG_DATE || tag == FMT_TAG_DATETIME || tag == FMT_TAG_LOCAL_DATETIME;
}

static bool has_time(uint8_t tag)
{
    return tag == FMT_TAG_TIME || tag == FMT_TAG_LOCAL_TIME || tag == FMT_TAG_DATETIME || tag == FMT_TAG_LOCAL_DATETIME;
}

/* One field of a date, time or dateTime; an error for a value that lacks the field. */
static cn_status field(struct exec_ctx *ctx, const val_ref *value, const char *name, bool date, val_ref *out)
{
    uint8_t tag = value->tag;
    if (date ? !has_date(tag) : !has_time(tag)) return error_value(out);
    cn_status status = fn_temporal_field(ctx, value, (cn_slice){(const uint8_t *)name, strlen(name)}, out);
    return status == CN_ERR_NOT_FOUND ? error_value(out) : status;
}

static cn_status fn_year(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return field(ctx, &args[0], "year", true, out);
}

static cn_status fn_month(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return field(ctx, &args[0], "month", true, out);
}

static cn_status fn_day(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return field(ctx, &args[0], "day", true, out);
}

static cn_status fn_hours(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return field(ctx, &args[0], "hour", false, out);
}

static cn_status fn_minutes(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return field(ctx, &args[0], "minute", false, out);
}

/* SECONDS: an xsd:decimal with the fraction. */
static cn_status fn_seconds(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref whole, nanos;
    CN_TRY(field(ctx, &args[0], "second", false, &whole));
    if (whole.tag == FMT_TAG_UNBOUND) return error_value(out);
    CN_TRY(field(ctx, &args[0], "nanosecond", false, &nanos));
    char text[40];
    int n = snprintf(text, sizeof text, "%lld.%09lld", (long long)whole.u.i, (long long)nanos.u.i);
    const cn_slice slice = {(const uint8_t *)text, (uint64_t)n};
    struct base_src src = base_src_slice(&slice);
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    CN_TRY(val_dec_parse(&src, &enc.base));
    return fn_enc_value(ctx, &enc, out);
}

static bool zoned(uint8_t tag)
{
    return tag == FMT_TAG_DATETIME || tag == FMT_TAG_TIME;
}

/* The canonical xsd:dayTimeDuration form of an offset in seconds: -PT5H, PT5H30M, PT0S. */
static int day_time_text(int64_t seconds, char *text)
{
    int64_t mag = seconds < 0 ? -seconds : seconds, hours = mag / 3600 % 24, minutes = mag / 60 % 60;
    if (mag == 0) return snprintf(text, 48, "PT0S");
    int n = snprintf(text, 48, "%sP", seconds < 0 ? "-" : "");
    if (mag >= 86400) n += snprintf(text + n, 48 - (size_t)n, "%lldD", (long long)(mag / 86400));
    if (hours || minutes) text[n++] = 'T';
    if (hours > 0) n += snprintf(text + n, 48 - (size_t)n, "%lldH", (long long)hours);
    if (minutes > 0) n += snprintf(text + n, 48 - (size_t)n, "%lldM", (long long)minutes);
    return n;
}

/* TIMEZONE: the offset as an xsd:dayTimeDuration literal; an error when the value has none. */
static cn_status fn_timezone(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref offset;
    char text[48];
    if (!zoned(args[0].tag)) return error_value(out);
    CN_TRY(fn_temporal_field(ctx, &args[0], (cn_slice){(const uint8_t *)"offsetSeconds", 13}, &offset));
    int n = day_time_text(offset.u.i, text);
    return fn_xsd_out(ctx, "dayTimeDuration", (const uint8_t *)text, (uint64_t)n, out);
}

/* TZ: the offset as text, "Z" for UTC, or "" when there is none. */
static cn_status fn_tz(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref offset;
    uint8_t tag = args[0].tag;
    if (!has_date(tag) && !has_time(tag)) return error_value(out);
    if (!zoned(tag)) return text_out(ctx, FMT_TAG_STRING, "", 0, out);
    CN_TRY(fn_temporal_field(ctx, &args[0], (cn_slice){(const uint8_t *)"offsetSeconds", 13}, &offset));
    int64_t seconds = offset.u.i < 0 ? -offset.u.i : offset.u.i;
    char text[16];
    int n = seconds == 0 ? snprintf(text, sizeof text, "Z")
                         : snprintf(text, sizeof text, "%c%02lld:%02lld", offset.u.i < 0 ? '-' : '+',
                                    (long long)(seconds / 3600), (long long)(seconds / 60 % 60));
    return text_out(ctx, FMT_TAG_STRING, text, (size_t)n, out);
}

/* Identifiers and hashes */

static void uuid_text(struct exec_ctx *ctx, char *text)
{
    uint8_t bytes[16];
    base_put_le_n(bytes, fn_rand_u64(ctx), 8);
    base_put_le_n(bytes + 8, fn_rand_u64(ctx), 8);
    bytes[6] = (uint8_t)(bytes[6] & 0x0F) | 0x40;
    bytes[8] = (uint8_t)(bytes[8] & 0x3F) | 0x80;
    static const char hex[] = "0123456789abcdef";
    for (uint32_t i = 0, at = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) text[at++] = '-';
        text[at++] = hex[bytes[i] >> 4];
        text[at++] = hex[bytes[i] & 15];
    }
    text[36] = 0;
}

static cn_status fn_uuid(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    char text[48] = "urn:uuid:";
    uuid_text(ctx, text + 9);
    return text_out(ctx, FMT_TAG_IRI, text, 45, out);
}

static cn_status fn_struuid(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    char text[40];
    uuid_text(ctx, text);
    return text_out(ctx, FMT_TAG_STRING, text, 36, out);
}

/* The hex digest of the UTF-8 bytes of a plain string. */
static cn_status hash_of(struct exec_ctx *ctx, const val_ref *value, uint8_t kind, val_ref *out)
{
    static const char hex[] = "0123456789abcdef";
    if (fn_tag(value) != FMT_TAG_STRING) return error_value(out);
    struct fn_text text = {0};
    struct fn_hash hash;
    uint8_t window[512], digest[64];
    char digits[128] = {0};
    CN_TRY(fn_text_open(&text, ctx, value));
    fn_hash_init(&hash, kind);
    for (uint64_t off = 0; off < text.len;) {
        uint32_t n = text.len - off < sizeof window ? (uint32_t)(text.len - off) : (uint32_t)sizeof window;
        CN_TRY(fn_text_at(&text, off, window, n));
        fn_hash_add(&hash, window, n);
        off += n;
    }
    uint32_t len = fn_hash_end(&hash, digest);
    for (uint32_t i = 0; i < len; i++) {
        digits[(size_t)2 * i] = hex[digest[i] >> 4];
        digits[(size_t)2 * i + 1] = hex[digest[i] & 15];
    }
    return text_out(ctx, FMT_TAG_STRING, digits, 2 * (size_t)len, out);
}

static cn_status fn_md5(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return hash_of(ctx, &args[0], FN_MD5, out);
}

static cn_status fn_sha1(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return hash_of(ctx, &args[0], FN_SHA1, out);
}

static cn_status fn_sha256(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return hash_of(ctx, &args[0], FN_SHA256, out);
}

static cn_status fn_sha384(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return hash_of(ctx, &args[0], FN_SHA384, out);
}

static cn_status fn_sha512(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return hash_of(ctx, &args[0], FN_SHA512, out);
}

/* Datatypes and casts */

static const double int64_edge = 9223372036854775808.0; /* 2^63 */

/* DATATYPE: the XSD type of a native value, rdf:langString for a tagged literal, and otherwise the literal's datatype
 * IRI from graph 0's dictionary. */
static cn_status fn_datatype(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    const char *name = nullptr;
    switch (fn_tag(&args[0])) {
    case FMT_TAG_INTEGER: name = XSD "integer"; break;
    case FMT_TAG_FLOAT: name = XSD "double"; break;
    case FMT_TAG_DECIMAL: name = XSD "decimal"; break;
    case FMT_TAG_STRING: name = XSD "string"; break;
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: name = XSD "boolean"; break;
    case FMT_TAG_DATE: name = XSD "date"; break;
    case FMT_TAG_DATETIME:
    case FMT_TAG_LOCAL_DATETIME: name = XSD "dateTime"; break;
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_TIME: name = XSD "time"; break;
    case FMT_TAG_DURATION: name = XSD "duration"; break;
    case FMT_TAG_RDF_LITERAL: break;
    default: return error_value(out);
    }
    if (name != nullptr) return text_out(ctx, FMT_TAG_IRI, name, strlen(name), out);
    struct lit lit = {0};
    CN_TRY(lit_open(ctx, &args[0], &lit));
    if (lit.tagged) {
        static const char lang_string[] = "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString";
        return text_out(ctx, FMT_TAG_IRI, lang_string, sizeof lang_string - 1, out);
    }
    if (ctx->txn == nullptr)
        return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "no transaction to read a datatype");
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, FMT_INLINE_VALUE_MAX + 1, &bytes));
    return store_term_value(ctx->txn, 0, lit.datatype, bytes, out);
}

static cn_status text_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct fn_text *text = src->ctx;
    uint64_t left = text->len - off;
    *n = left < cap ? (uint32_t)left : cap;
    return fn_text_at(text, off, dst, *n);
}

/* The lexical form of a plain string argument, the only literal that the casts read; *okay is false for any other
 * value. */
static cn_status cast_text(struct exec_ctx *ctx, const val_ref *value, struct fn_text *text, bool *okay)
{
    *okay = fn_tag(value) == FMT_TAG_STRING;
    if (!*okay) return CN_OK;
    CN_TRY(fn_text_open(text, ctx, value));
    // XML whitespace inside the lexical form of a non-string is still invalid.
    for (unsigned side = 0; side < 2; side++) {
        while (text->len != 0) {
            uint8_t c;
            CN_TRY(fn_text_at(text, side ? text->len - 1 : 0, &c, 1));
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
            if (!side && text->large) text->head++;
            if (!side && !text->large) text->bytes++;
            text->len--;
        }
    }
    return CN_OK;
}

/* Whether text is [+-]digits or, with point, [+-](digits[.digits]|.digits): XSD's integer and decimal forms. */
static cn_status digits_only(const struct fn_text *text, bool point, bool *okay)
{
    uint8_t window[256];
    uint64_t digits = 0, points = 0;
    *okay = text->len > 0;
    for (uint64_t off = 0; off < text->len && *okay;) {
        uint32_t n = text->len - off < sizeof window ? (uint32_t)(text->len - off) : (uint32_t)sizeof window;
        CN_TRY(fn_text_at(text, off, window, n));
        for (uint32_t i = 0; i < n && *okay; i++) {
            uint8_t byte = window[i];
            bool sign = off + i == 0 && (byte == '+' || byte == '-');
            digits += byte >= '0' && byte <= '9';
            points += byte == '.';
            *okay = sign || (byte >= '0' && byte <= '9') || (point && byte == '.' && points == 1);
        }
        off += n;
    }
    *okay = *okay && digits > 0;
    return CN_OK;
}

static cn_status dec_from_text(struct exec_ctx *ctx, const struct fn_text *text, val_ref *out)
{
    struct base_src src = {text->len, text_read_at, (void *)text};
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    CN_TRY(fn_dec_status(ctx, val_dec_parse(&src, &enc.base)));
    return fn_enc_value(ctx, &enc, out);
}

static cn_status dec_from_chars(struct exec_ctx *ctx, const char *chars, val_ref *out)
{
    const struct fn_text text = {.ctx = ctx, .bytes = (const uint8_t *)chars, .len = strlen(chars)};
    return dec_from_text(ctx, &text, out);
}

/* Reads the IRI of a datatype id in graph 0's dictionary into enc; iri is a view of enc's bytes. */
static cn_status datatype_iri(struct exec_ctx *ctx, uint64_t id, struct fn_enc_sink *enc, val_ref *iri)
{
    if (ctx->txn == nullptr)
        return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "no transaction to read a datatype");
    CN_TRY(store_term_value(ctx->txn, 0, id, enc->bytes, iri));
    return fn_tag(iri) == FMT_TAG_IRI ? CN_OK : CN_ERR_INTERNAL;
}

/* Whether iri is the XSD type with the local name local, such as "float". */
static bool is_xsd(const val_ref *iri, const char *local)
{
    const size_t prefix = sizeof XSD - 1, n = strlen(local);
    return iri->tag == FMT_TAG_IRI && iri->u.s.len == prefix + n && memcmp(iri->u.s.ptr, XSD, prefix) == 0 &&
           memcmp(iri->u.s.ptr + prefix, local, n) == 0;
}

/* The derived integer types, used to read the lexical forms of literals. A bounded type takes the values lo to hi,
 * inclusive; wide lets the values of unsignedLong go past int64, up to UINT64_MAX. An open type has no bound: lo and hi
 * are then the signs (-1, 0, 1) that its values may have. */
struct int_type {
    const char *local;
    int64_t lo, hi;
    bool open, wide;
};

static const struct int_type int_types[] = {
    {"int", INT32_MIN, INT32_MAX, false, false},    {"long", INT64_MIN, INT64_MAX, false, false},
    {"short", INT16_MIN, INT16_MAX, false, false},  {"byte", INT8_MIN, INT8_MAX, false, false},
    {"unsignedLong", 0, INT64_MAX, false, true},    {"unsignedInt", 0, UINT32_MAX, false, false},
    {"unsignedShort", 0, UINT16_MAX, false, false}, {"unsignedByte", 0, UINT8_MAX, false, false},
    {"nonNegativeInteger", 0, 1, true, false},      {"positiveInteger", 1, 1, true, false},
    {"nonPositiveInteger", -1, 0, true, false},     {"negativeInteger", -1, -1, true, false},
};

static const struct int_type *int_type_of(const val_ref *iri)
{
    for (size_t i = 0; i < sizeof int_types / sizeof int_types[0]; i++)
        if (is_xsd(iri, int_types[i].local)) return &int_types[i];
    return nullptr;
}

/* Writes the canonical text of an integer's lexical form to *bytes, *len bytes long: the sign if it is negative,
 * followed by the digits without leading zeros, so "-0" and "+0" become "0". *syntax is false unless the text is
 * [+-]digits. */
static cn_status int_canonical(struct exec_ctx *ctx, const struct fn_text *text, uint8_t **bytes, uint32_t *len,
                               bool *syntax)
{
    CN_TRY(digits_only(text, false, syntax));
    if (!*syntax) return CN_OK;
    if (text->len > UINT32_MAX) return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "integers past 4 GB");
    CN_TRY(exec_func_bytes(ctx, (uint32_t)text->len, bytes));
    uint32_t n = (uint32_t)text->len;
    CN_TRY(fn_text_at(text, 0, *bytes, n));
    uint8_t *digits = *bytes;
    bool negative = digits[0] == '-';
    uint32_t sign = digits[0] == '-' || digits[0] == '+' ? 1 : 0, first = sign;
    while (first < n && digits[first] == '0') first++;
    if (first == n) {
        digits[0] = '0';
        *len = 1;
        return CN_OK;
    }
    uint32_t count = n - first, offset = negative ? 1 : 0;
    memmove(digits + offset, digits + first, count);
    if (negative) digits[0] = '-';
    *len = offset + count;
    return CN_OK;
}

/* The value of a canonical integer of at most 19 digits, stored in whole if it fits int64. */
static bool canonical_int64(const uint8_t *canon, uint32_t n, int64_t *whole)
{
    bool negative = canon[0] == '-';
    uint32_t start = negative ? 1 : 0;
    if (n - start > 19) return false;
    uint64_t magnitude = 0;
    for (uint32_t i = start; i < n; i++) magnitude = magnitude * 10 + (uint64_t)(canon[i] - '0');
    if (negative) {
        if (magnitude > (uint64_t)INT64_MAX + 1) return false;
        *whole = magnitude == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)magnitude;
        return true;
    }
    if (magnitude > INT64_MAX) return false;
    *whole = (int64_t)magnitude;
    return true;
}

/* Whether a canonical non-negative integer is at most UINT64_MAX. */
static bool canonical_within_uint64(const uint8_t *canon, uint32_t n)
{
    static const char max[] = "18446744073709551615";
    return n < 20 || (n == 20 && memcmp(canon, max, 20) <= 0);
}

/* Whether a canonical integer is a value of the derived type. */
static bool canonical_in_type(const struct int_type *type, const uint8_t *canon, uint32_t n)
{
    int sign = n == 1 && canon[0] == '0' ? 0 : canon[0] == '-' ? -1 : 1;
    if (type->open) return sign >= type->lo && sign <= type->hi;
    int64_t whole = 0;
    if (canonical_int64(canon, n, &whole)) return whole >= type->lo && whole <= type->hi;
    return type->wide && sign > 0 && canonical_within_uint64(canon, n);
}

/* The canonical integer of a literal of a derived integer type, in canon with n bytes, when its lexical form is a value
 * of the type; *okay is false otherwise. */
static cn_status derived_canonical(struct exec_ctx *ctx, const val_ref *value, uint8_t **canon, uint32_t *n, bool *okay)
{
    struct lit lit = {0};
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    val_ref iri;
    bool syntax = false;
    *okay = false;
    CN_TRY(lit_open(ctx, value, &lit));
    if (lit.tagged) return CN_OK;
    CN_TRY(datatype_iri(ctx, lit.datatype, &enc, &iri));
    const struct int_type *type = int_type_of(&iri);
    if (type == nullptr) return CN_OK;
    CN_TRY(int_canonical(ctx, &lit.lex, canon, n, &syntax));
    *okay = syntax && canonical_in_type(type, *canon, *n);
    return CN_OK;
}

/* The integer of a literal of a derived integer type, stored in out: a native integer when it fits int64, otherwise an
 * xsd:integer literal of its canonical digits. */
static cn_status derived_integer(struct exec_ctx *ctx, const val_ref *value, val_ref *out, bool *okay)
{
    uint8_t *canon = nullptr;
    uint32_t n = 0;
    int64_t whole = 0;
    CN_TRY(derived_canonical(ctx, value, &canon, &n, okay));
    if (!*okay) return CN_OK;
    if (canonical_int64(canon, n, &whole)) return integer(whole, out);
    return fn_xsd_out(ctx, "integer", canon, n, out);
}

static cn_status cast_integer(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool okay = false;
    if (fn_tag(&args[0]) == FMT_TAG_RDF_LITERAL) {
        CN_TRY(derived_integer(ctx, &args[0], out, &okay));
        if (okay) return CN_OK;
    }
    val_ref native;
    CN_TRY(fn_sparql_native(ctx, &args[0], &native));
    const val_ref *value = &native;
    int64_t whole = 0;
    switch (fn_tag(value)) {
    case FMT_TAG_INTEGER: *out = *value; return CN_OK;
    case FMT_TAG_TRUE: return integer(1, out);
    case FMT_TAG_FALSE: return integer(0, out);
    case FMT_TAG_FLOAT: {
        double num = trunc(value->u.f);
        if (isnan(num) || num < -int64_edge || num >= int64_edge) return error_value(out);
        return integer((int64_t)num, out);
    }
    case FMT_TAG_DECIMAL: CN_TRY(fn_dec_int(ctx, value, &whole, &okay)); break;
    case FMT_TAG_STRING: {
        struct fn_text text = {0};
        val_ref parsed;
        CN_TRY(cast_text(ctx, value, &text, &okay));
        CN_TRY(digits_only(&text, false, &okay));
        if (!okay) return error_value(out);
        CN_TRY(dec_from_text(ctx, &text, &parsed));
        CN_TRY(fn_dec_int(ctx, &parsed, &whole, &okay));
        break;
    }
    default: return error_value(out);
    }
    return okay ? integer(whole, out) : error_value(out);
}

static cn_status cast_decimal(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref native;
    CN_TRY(fn_sparql_native(ctx, &args[0], &native));
    const val_ref *value = &native;
    char chars[40];
    switch (fn_tag(value)) {
    case FMT_TAG_DECIMAL: *out = *value; return CN_OK;
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: return dec_from_chars(ctx, value->tag == FMT_TAG_TRUE ? "1" : "0", out);
    case FMT_TAG_INTEGER:
        (void)snprintf(chars, sizeof chars, "%lld", (long long)value->u.i);
        return dec_from_chars(ctx, chars, out);
    case FMT_TAG_FLOAT:
        if (!isfinite(value->u.f)) return error_value(out);
        (void)snprintf(chars, sizeof chars, "%.17g", value->u.f);
        return dec_from_chars(ctx, chars, out);
    case FMT_TAG_STRING: {
        struct fn_text text = {0};
        bool okay = false;
        CN_TRY(cast_text(ctx, value, &text, &okay));
        CN_TRY(digits_only(&text, true, &okay));
        return okay ? dec_from_text(ctx, &text, out) : error_value(out);
    }
    default: return error_value(out);
    }
}

/* XSD's double forms: digits with an optional point and exponent, INF, +INF, -INF and NaN, but not Infinity. */
static cn_status double_from_text(const struct fn_text *text, double *num, bool *okay)
{
    static const char *const named[] = {"INF", "+INF", "-INF", "NaN"};
    uint8_t window[256];
    bool named_form = false, letters = false;
    for (uint32_t i = 0; i < 4 && !named_form; i++) {
        const struct fn_text name = {.bytes = (const uint8_t *)named[i], .len = strlen(named[i])};
        CN_TRY(texts_equal(text, &name, &named_form));
    }
    for (uint64_t off = 0; off < text->len && !named_form && !letters;) {
        uint32_t n = text->len - off < sizeof window ? (uint32_t)(text->len - off) : (uint32_t)sizeof window;
        CN_TRY(fn_text_at(text, off, window, n));
        for (uint32_t i = 0; i < n; i++)
            letters |= ((window[i] | 0x20) >= 'a' && (window[i] | 0x20) <= 'z') && (window[i] | 0x20) != 'e';
        off += n;
    }
    *okay = !letters;
    if (letters) return CN_OK;
    struct base_src src = {text->len, text_read_at, (void *)text};
    cn_status status = val_float_parse(&src, num);
    *okay = status == CN_OK || isinf(*num); // past the range of a double is INF in xsd
    return status == CN_ERR_ARGUMENT ? CN_OK : status;
}

static cn_status literal_ebv(struct exec_ctx *ctx, const struct lit *lit, bool *truth, bool *okay)
{
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    val_ref iri;
    CN_TRY(datatype_iri(ctx, lit->datatype, &enc, &iri));
    *okay = true;
    *truth = false;
    if (is_xsd(&iri, "boolean")) {
        const struct fn_text yes = {.bytes = (const uint8_t *)"true", .len = 4};
        const struct fn_text one = {.bytes = (const uint8_t *)"1", .len = 1};
        return texts_equal(&lit->lex, lit->lex.len == 1 ? &one : &yes, truth);
    }
    if (is_xsd(&iri, "double") || is_xsd(&iri, "float")) {
        double num = 0;
        bool valid = false;
        CN_TRY(double_from_text(&lit->lex, &num, &valid));
        *truth = valid && num != 0 && !isnan(num);
        return CN_OK;
    }
    const bool decimal = is_xsd(&iri, "decimal");
    if (!decimal && !is_xsd(&iri, "integer") && int_type_of(&iri) == nullptr) {
        *okay = is_xsd(&iri, "string");
        *truth = *okay && lit->lex.len != 0;
        return CN_OK;
    }
    bool dot = false, nonzero = false;
    struct fn_cps cps;
    fn_cps_open(&cps, &lit->lex, 0);
    while (cps.pos < lit->lex.len) {
        uint32_t cp = 0, step = 0;
        CN_TRY(fn_cps_next(&cps, &cp, &step));
        if (cps.pos == 1 && (cp == '+' || cp == '-')) continue;
        if (decimal && !dot && cp == '.')
            dot = true;
        else if (cp >= '0' && cp <= '9')
            nonzero |= cp != '0';
        else
            return CN_OK;
    }
    *truth = nonzero;
    return CN_OK;
}

static cn_status zoned_date(const uint8_t *bytes, uint32_t n, val_ref *midnight)
{
    *midnight = (val_ref){.tag = FMT_TAG_UNBOUND};
    if (n < 11 || n > 22) return CN_OK;
    uint32_t zone = bytes[n - 1] == 'Z' ? 1u : 6u;
    if (zone == 6 && bytes[n - 6] != '+' && bytes[n - 6] != '-') return CN_OK;
    uint8_t text[31];
    memcpy(text, bytes, n - zone);
    memcpy(text + n - zone, "T00:00:00", 9);
    memcpy(text + n - zone + 9, bytes + n - zone, zone);
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    cn_status status = val_temporal_parse(FMT_TAG_DATETIME, (cn_slice){text, n + 9}, &enc.base);
    if (status == CN_ERR_ARGUMENT) return CN_OK;
    CN_TRY(status);
    base_cursor cur = {enc.bytes, enc.bytes + enc.len};
    return val_decode(&cur, midnight) ? CN_OK : CN_ERR_INTERNAL;
}

cn_status fn_sparql_date(struct exec_ctx *ctx, const val_ref *value, val_ref *midnight)
{
    *midnight = (val_ref){.tag = FMT_TAG_UNBOUND};
    if (value->tag == FMT_TAG_DATE) {
        midnight->tag = FMT_TAG_LOCAL_DATETIME;
        base_put_le_n(midnight->u.raw, exec_u64_at(value->u.raw, 0) * 86400, 8);
        return CN_OK;
    }
    if (fn_tag(value) != FMT_TAG_RDF_LITERAL) return CN_OK;
    struct lit lit;
    CN_TRY(lit_open(ctx, value, &lit));
    if (lit.tagged || lit.lex.len < 11 || lit.lex.len > 22) return CN_OK;
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    val_ref iri;
    CN_TRY(datatype_iri(ctx, lit.datatype, &enc, &iri));
    if (!is_xsd(&iri, "date")) return CN_OK;
    uint8_t text[22];
    uint32_t n = (uint32_t)lit.lex.len;
    CN_TRY(fn_text_at(&lit.lex, 0, text, n));
    return zoned_date(text, n, midnight);
}

cn_status fn_sparql_date_diff(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out)
{
    val_ref a, b;
    CN_TRY(fn_sparql_date(ctx, left, &a));
    CN_TRY(fn_sparql_date(ctx, right, &b));
    if (fn_is_null(&a) || fn_is_null(&b)) return error_value(out);
    int64_t seconds = (int64_t)exec_u64_at(a.u.raw, 0) - (int64_t)exec_u64_at(b.u.raw, 0);
    char text[48];
    int n = day_time_text(seconds, text);
    return fn_xsd_out(ctx, "dayTimeDuration", (const uint8_t *)text, (uint64_t)n, out);
}

/* Noncanonical lexical forms of float and double remain RDF literals. */
static cn_status float_of(struct exec_ctx *ctx, const val_ref *value, double *num, bool *okay, bool *single)
{
    struct lit lit = {0};
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    val_ref iri;
    *okay = false;
    if (fn_tag(value) != FMT_TAG_RDF_LITERAL) return CN_OK;
    CN_TRY(lit_open(ctx, value, &lit));
    if (lit.tagged) return CN_OK;
    CN_TRY(datatype_iri(ctx, lit.datatype, &enc, &iri));
    bool narrow = is_xsd(&iri, "float");
    if (!narrow && !is_xsd(&iri, "double")) return CN_OK;
    if (single != nullptr) *single = narrow;
    return double_from_text(&lit.lex, num, okay);
}

cn_status fn_sparql_single(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, bool *single)
{
    double num = 0;
    bool okay = false, first = false, second = false;
    *single = false;
    if (left->tag == FMT_TAG_FLOAT || right->tag == FMT_TAG_FLOAT) return CN_OK;
    CN_TRY(float_of(ctx, left, &num, &okay, &first));
    const bool wide = okay && !first;
    CN_TRY(float_of(ctx, right, &num, &okay, &second));
    *single = !wide && !(okay && !second) && (first || second);
    return CN_OK;
}

/* An xsd:dateTime's value, an error value for other text. chars is overwritten: 24:00:00 is read as the 00:00:00 of the
 * day after. */
static cn_status datetime_from(struct exec_ctx *ctx, uint8_t *chars, uint32_t len, val_ref *out)
{
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    const cn_slice text = {chars, len};
    uint8_t *clock = memchr(chars, 'T', len);
    const bool midnight = clock != nullptr && len - (uint32_t)(clock - chars) >= 9 && !memcmp(clock, "T24:00:00", 9);
    if (midnight) memcpy(clock, "T00", 3);
    cn_status status = val_temporal_parse(FMT_TAG_DATETIME, text, &enc.base);
    if (status == CN_ERR_ARGUMENT) {
        enc.len = 0;
        status = val_temporal_parse(FMT_TAG_LOCAL_DATETIME, text, &enc.base);
    }
    if (status == CN_ERR_ARGUMENT) return error_value(out);
    CN_TRY(status);
    CN_TRY(fn_enc_value(ctx, &enc, out));
    if (!midnight) return CN_OK;
    if (memcmp(out->u.raw + 8, &(uint32_t){0}, 4) != 0) return error_value(out); // a fraction of a second
    base_put_le_n(out->u.raw, exec_u64_at(out->u.raw, 0) + 86400, 8);
    return CN_OK;
}

cn_status fn_sparql_native(struct exec_ctx *ctx, const val_ref *value, val_ref *out)
{
    struct lit lit = {0};
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    val_ref iri;
    bool okay = false;
    *out = *value;
    if (fn_tag(value) != FMT_TAG_RDF_LITERAL) return CN_OK;
    CN_TRY(lit_open(ctx, value, &lit));
    if (lit.tagged) return CN_OK;
    CN_TRY(datatype_iri(ctx, lit.datatype, &enc, &iri));
    if (is_xsd(&iri, "boolean")) {
        const struct fn_text one = {.bytes = (const uint8_t *)"1", .len = 1};
        const struct fn_text zero = {.bytes = (const uint8_t *)"0", .len = 1};
        bool truth = false, falsity = false;
        CN_TRY(texts_equal(&lit.lex, &one, &truth));
        CN_TRY(texts_equal(&lit.lex, &zero, &falsity));
        return truth || falsity ? boolean(truth, out) : CN_OK;
    }
    if (is_xsd(&iri, "double") || is_xsd(&iri, "float")) {
        double num = 0;
        CN_TRY(double_from_text(&lit.lex, &num, &okay));
        if (okay) *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = is_xsd(&iri, "float") ? (double)(float)num : num};
        return CN_OK;
    }
    if (is_xsd(&iri, "decimal")) {
        CN_TRY(digits_only(&lit.lex, true, &okay));
        return okay ? dec_from_text(ctx, &lit.lex, out) : CN_OK;
    }
    if (is_xsd(&iri, "dateTime")) {
        uint8_t chars[64];
        val_ref moment;
        if (lit.lex.len > sizeof chars) return CN_OK;
        CN_TRY(fn_text_at(&lit.lex, 0, chars, (uint32_t)lit.lex.len));
        CN_TRY(datetime_from(ctx, chars, (uint32_t)lit.lex.len, &moment));
        if (!fn_is_null(&moment)) *out = moment;
        return CN_OK;
    }
    const struct int_type *type = int_type_of(&iri);
    if (type == nullptr && !is_xsd(&iri, "integer")) return CN_OK;
    uint8_t *canon = nullptr;
    uint32_t n = 0;
    int64_t whole = 0;
    CN_TRY(int_canonical(ctx, &lit.lex, &canon, &n, &okay));
    if (!okay || (type != nullptr && !canonical_in_type(type, canon, n))) return CN_OK;
    if (canonical_int64(canon, n, &whole)) return integer(whole, out);
    const struct fn_text digits = {.ctx = ctx, .bytes = canon, .len = n};
    return dec_from_text(ctx, &digits, out);
}

struct native_use {
    const val_ref *left, *right;
    fn_native_use *use;
    void *arg;
};

static cn_status native_use_run(struct exec_ctx *ctx, void *arg)
{
    const struct native_use *call = arg;
    val_ref left, right;
    CN_TRY(fn_sparql_native(ctx, call->left, &left));
    CN_TRY(fn_sparql_native(ctx, call->right, &right));
    return call->use(ctx, &left, &right, call->arg);
}

cn_status fn_sparql_native_use(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, fn_native_use *use,
                               void *arg)
{
    struct native_use call = {left, right, use, arg};
    const uint64_t made = exec_lobs_mark(ctx->lobs);
    cn_status status = exec_scratch_run(ctx, native_use_run, &call);
    exec_lobs_made_drop(ctx->lobs, made, nullptr, 0);
    return status;
}

/* An xsd:float literal of value, rounded to single precision and in its canonical form. */
cn_status fn_sparql_float(struct exec_ctx *ctx, double value, val_ref *out)
{
    char text[48];
    int n = real_text((double)(float)value, true, text, sizeof text);
    return fn_xsd_out(ctx, "float", (const uint8_t *)text, (uint64_t)n, out);
}

static cn_status cast_double(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref native;
    CN_TRY(fn_sparql_native(ctx, &args[0], &native));
    const val_ref *value = &native;
    double num = 0;
    bool okay = fn_number_of(ctx, value, &num);
    if (value->tag == FMT_TAG_TRUE || value->tag == FMT_TAG_FALSE) {
        num = value->tag == FMT_TAG_TRUE;
        okay = true;
    } else if (fn_tag(value) == FMT_TAG_STRING) {
        struct fn_text text = {0};
        CN_TRY(cast_text(ctx, value, &text, &okay));
        CN_TRY(double_from_text(&text, &num, &okay));
    }
    if (!okay) return error_value(out);
    *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = num};
    return CN_OK;
}

static cn_status cast_float(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, val_ref *out)
{
    CN_TRY(cast_double(ctx, args, argc, out));
    return out->tag == FMT_TAG_FLOAT ? fn_sparql_float(ctx, out->u.f, out) : CN_OK;
}

static cn_status cast_boolean(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref native;
    CN_TRY(fn_sparql_native(ctx, &args[0], &native));
    const val_ref *value = &native;
    double num = 0;
    if (value->tag == FMT_TAG_TRUE || value->tag == FMT_TAG_FALSE) {
        *out = *value;
        return CN_OK;
    }
    if (fn_number_of(ctx, value, &num)) return boolean(num != 0 && !isnan(num), out);
    if (fn_tag(value) != FMT_TAG_STRING) return error_value(out);
    struct fn_text text = {0};
    uint8_t chars[5] = {0};
    bool okay = false;
    CN_TRY(cast_text(ctx, value, &text, &okay));
    if (text.len > 5) return error_value(out);
    CN_TRY(fn_text_at(&text, 0, chars, (uint32_t)text.len));
    if ((text.len == 4 && memcmp(chars, "true", 4) == 0) || (text.len == 1 && chars[0] == '1'))
        return boolean(true, out);
    if ((text.len == 5 && memcmp(chars, "false", 5) == 0) || (text.len == 1 && chars[0] == '0'))
        return boolean(false, out);
    return error_value(out);
}

/* xsd:dateTime: a dateTime as itself, text with or without an offset. */
static cn_status cast_datetime(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_DATETIME || tag == FMT_TAG_LOCAL_DATETIME) {
        *out = args[0];
        return CN_OK;
    }
    struct fn_text text = {0};
    uint8_t chars[64];
    bool okay = false;
    CN_TRY(cast_text(ctx, &args[0], &text, &okay));
    if (!okay || text.len > sizeof chars) return error_value(out);
    CN_TRY(fn_text_at(&text, 0, chars, (uint32_t)text.len));
    return datetime_from(ctx, chars, (uint32_t)text.len, out);
}

/* xsd:string: XPath's canonical form of a number, boolean or dateTime; the lexical form of any other literal, an IRI's
 * text. */
static cn_status cast_string(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, val_ref *out)
{
    val_ref native;
    CN_TRY(fn_sparql_native(ctx, &args[0], &native));
    if (native.tag == FMT_TAG_FLOAT) {
        bool single = false;
        char text[48];
        CN_TRY(fn_sparql_single(ctx, &args[0], &args[0], &single));
        const int n = xpath_text(native.u.f, single, text, sizeof text);
        return text_out(ctx, FMT_TAG_STRING, text, (size_t)n, out);
    }
    CN_TRY(fn_str(ctx, &native, argc, out));
    if (fn_tag(&native) != FMT_TAG_DECIMAL) return CN_OK;
    struct fn_text text;
    const struct fn_text point = {.bytes = (const uint8_t *)".", .len = 1};
    uint64_t end = 0;
    uint8_t last = '0';
    CN_TRY(fn_text_open(&text, ctx, out));
    CN_TRY(fn_text_find(&text, &point, 0, &end));
    if (end == UINT64_MAX) return CN_OK;
    for (end = text.len; last == '0'; end--) CN_TRY(fn_text_at(&text, end - 1, &last, 1));
    return fn_text_piece(ctx, &text, 0, last == '.' ? end : end + 1, out);
}

/* xsd:date: a date is returned as it is, a dateTime gives its date with the offset kept, and text is read as a date. */
static cn_status cast_date(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    val_ref midnight;
    if (tag == FMT_TAG_RDF_LITERAL) {
        CN_TRY(fn_sparql_date(ctx, args, &midnight));
        if (fn_is_null(&midnight)) return error_value(out);
        *out = args[0];
        return CN_OK;
    }
    if (tag == FMT_TAG_DATE) {
        *out = args[0];
        return CN_OK;
    }
    bool date_time = tag == FMT_TAG_DATETIME || tag == FMT_TAG_LOCAL_DATETIME;
    if (tag != FMT_TAG_STRING && !date_time) return error_value(out);
    val_ref source = args[0];
    bool okay = true;
    if (date_time) CN_TRY(lexical(ctx, &args[0], &source, &okay));
    const uint8_t *bytes = nullptr;
    uint32_t len = 0;
    CN_TRY(text_bytes(ctx, &source, &bytes, &len));
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    if (okay && date_time) {
        uint32_t at = 0;
        while (at < len && bytes[at] != 'T') at++;
        if (at == len) return error_value(out);
        const cn_slice day = {bytes, at};
        cn_status status = val_temporal_parse(FMT_TAG_DATE, day, &enc.base);
        if (status == CN_ERR_ARGUMENT) return error_value(out);
        CN_TRY(status);
        if (tag == FMT_TAG_LOCAL_DATETIME) return fn_enc_value(ctx, &enc, out);
        uint32_t zone = bytes[len - 1] == 'Z' ? 1u : 6u;
        if (zone > len - at) return error_value(out);
        uint8_t *lex = nullptr;
        CN_TRY(exec_func_bytes(ctx, at + zone, &lex));
        memcpy(lex, bytes, at);
        memcpy(lex + at, bytes + len - zone, zone);
        return fn_xsd_out(ctx, "date", lex, at + zone, out);
    }
    const cn_slice slice = {bytes, len};
    cn_status status = val_temporal_parse(FMT_TAG_DATE, slice, &enc.base);
    if (status == CN_ERR_ARGUMENT) {
        CN_TRY(zoned_date(bytes, len, &midnight));
        if (fn_is_null(&midnight)) return error_value(out);
        return fn_xsd_out(ctx, "date", bytes, len, out);
    }
    CN_TRY(status);
    return fn_enc_value(ctx, &enc, out);
}

static bool is_iri_text(const val_ref *iri, const char *text)
{
    return iri->tag == FMT_TAG_IRI && iri->u.s.len == strlen(text) && memcmp(iri->u.s.ptr, text, iri->u.s.len) == 0;
}

/* Casts a plain string to a native XSD type when the string is the canonical lexical form of a value of that type;
 * otherwise *native is false. */
static cn_status canonical_native(struct exec_ctx *ctx, const val_ref *lex, const val_ref *type, val_ref *out,
                                  bool *native)
{
    static const struct {
        const char *local;
        cn_status (*cast)(struct exec_ctx *, const val_ref *, uint32_t, val_ref *);
    } casts[] = {
        {"integer", cast_integer}, {"decimal", cast_decimal},   {"double", cast_double},
        {"boolean", cast_boolean}, {"dateTime", cast_datetime}, {"date", cast_date},
    };
    *native = false;
    for (size_t i = 0; i < sizeof casts / sizeof casts[0]; i++) {
        if (!is_xsd(type, casts[i].local)) continue;
        val_ref value = {.tag = FMT_TAG_UNBOUND}, back = {.tag = FMT_TAG_UNBOUND};
        bool okay = false, same = false;
        CN_TRY(casts[i].cast(ctx, lex, 1, &value));
        if (fn_is_null(&value)) return CN_OK;
        CN_TRY(lexical(ctx, &value, &back, &okay));
        if (!okay) return CN_OK;
        struct fn_text want = {0}, got = {0};
        CN_TRY(fn_text_open(&want, ctx, lex));
        CN_TRY(fn_text_open(&got, ctx, &back));
        CN_TRY(texts_equal(&got, &want, &same));
        if (same) {
            *out = value;
            *native = true;
        }
        return CN_OK;
    }
    return CN_OK;
}

/* STRDT(lexical, datatype): the native value when the engine stores the datatype and the lexical form is its canonical
 * one; an error when the value is out of range for a derived integer type; otherwise an RDF literal with the datatype's
 * id, so a derived integer type keeps its datatype and lexical form. */
static cn_status fn_strdt(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    const uint8_t *lex = nullptr, *iri_bytes = nullptr;
    uint32_t len = 0, iri_len = 0;
    if (fn_tag(&args[0]) != FMT_TAG_STRING || fn_tag(&args[1]) != FMT_TAG_IRI) return error_value(out);
    CN_TRY(text_bytes(ctx, &args[0], &lex, &len));
    CN_TRY(text_bytes(ctx, &args[1], &iri_bytes, &iri_len));
    const val_ref iri = {.tag = FMT_TAG_IRI, .u.s = {iri_bytes, iri_len}};
    const val_ref lexical_value = {.tag = FMT_TAG_STRING, .u.s = {lex, len}};
    if (is_iri_text(&iri, RDF_LANG_STRING)) return error_value(out);
    if (is_xsd(&iri, "string")) {
        *out = lexical_value;
        return CN_OK;
    }
    bool native = false;
    CN_TRY(canonical_native(ctx, &lexical_value, &iri, out, &native));
    if (native) return CN_OK;
    const struct int_type *type = int_type_of(&iri);
    if (type != nullptr) {
        const struct fn_text text = {.ctx = ctx, .bytes = lex, .len = len};
        uint8_t *canon = nullptr;
        uint32_t n = 0;
        bool syntax = false;
        CN_TRY(int_canonical(ctx, &text, &canon, &n, &syntax));
        if (syntax && !canonical_in_type(type, canon, n)) return error_value(out);
    }
    // datatype: the datatype as given: large IRI's are interned from their large value.
    return fn_literal_out(ctx, &args[1], lex, len, nullptr, 0, out);
}

/* STRLANG(simple lexical, language tag): a language-tagged literal, with the tag in lower case. */
static cn_status fn_strlang(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    static const val_ref lang_string = {.tag = FMT_TAG_IRI,
                                        .u.s = {(const uint8_t *)RDF_LANG_STRING, sizeof RDF_LANG_STRING - 1}};
    if (fn_tag(args) != FMT_TAG_STRING || fn_tag(args + 1) != FMT_TAG_STRING) return error_value(out);
    struct lit lit = {.tagged = true};
    CN_TRY(fn_text_open(&lit.lex, ctx, args));
    CN_TRY(fn_text_open(&lit.lang, ctx, args + 1));
    if (lit.lang.len == 0) return error_value(out);
    uint8_t bytes[256];
    bool upper = false;
    for (uint64_t off = 0; off < lit.lang.len;) {
        uint32_t take = lit.lang.len - off < sizeof bytes ? (uint32_t)(lit.lang.len - off) : sizeof bytes;
        CN_TRY(fn_text_at(&lit.lang, off, bytes, take));
        for (uint32_t i = 0; i < take; i++) {
            uint8_t c = lower_ascii(bytes[i]);
            if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '-') return error_value(out);
            upper |= c != bytes[i];
        }
        off += take;
    }
    CN_TRY(exec_eval_term_id(ctx, 0, &lang_string, &lit.datatype));
    if (!upper) return lit_piece(ctx, &lit, &lit.lex, 0, lit.lex.len, out);
    val_ref lower;
    CN_TRY(case_of(ctx, args + 1, false, &lower));
    CN_TRY(fn_text_open(&lit.lang, ctx, &lower));
    return lit_piece(ctx, &lit, &lit.lex, 0, lit.lex.len, out);
}

struct literal_args {
    val_ref args[2];
    bool tagged;
    val_ref *out;
};

static cn_status literal_run(struct exec_ctx *ctx, void *arg)
{
    struct literal_args *literal = arg;
    if (literal->tagged) return fn_strlang(ctx, literal->args, 2, literal->out);
    CN_TRY(fn_strdt(ctx, literal->args, 2, literal->out));
    if (literal->out->tag != FMT_TAG_UNBOUND) return CN_OK;
    const val_ref *lex = &literal->args[0];
    return fn_literal_out(ctx, &literal->args[1], lex->u.s.ptr, lex->u.s.len, nullptr, 0, literal->out);
}

cn_status exec_literal_term(struct exec_ctx *ctx, const val_ref *lexical, const val_ref *datatype, const val_ref *lang,
                            val_ref *out)
{
    bool tagged = fn_tag(lang) == FMT_TAG_STRING;
    if (!tagged && fn_tag(datatype) != FMT_TAG_IRI) {
        *out = *lexical;
        return CN_OK;
    }
    struct literal_args literal = {{*lexical, tagged ? *lang : *datatype}, tagged, out};
    return exec_scratch_run(ctx, literal_run, &literal);
}

struct key_sink {
    struct val_sink base;
    struct fn_out result;
};

static cn_status key_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    return fn_out_add(&((struct key_sink *)(void *)base)->result, bytes, n);
}

/* The term keys of a solution's values in one string: equal strings are equal solutions. */
static cn_status solution_key(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, val_ref *out)
{
    struct key_sink sink = {.base = {key_write}};
    fn_out_init(&sink.result, ctx, FMT_TAG_STRING);
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < argc && status == CN_OK; i++) {
        val_ref value = args[i];
        exec_mode_value(VAL_CMP_SPARQL_TERM, &value);
        status = val_key(&value, VAL_CMP_SPARQL_TERM, ctx->run.pool, &sink.base);
    }
    if (status == CN_OK) return fn_out_end(&sink.result, out);
    fn_out_close(&sink.result);
    return status;
}

#define SROW(fname, func, lo, hi, flags_)                                                                              \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(func),                                                                          \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = SP,                                                                                                      \
     .arg_types = {T_ANY},                                                                                             \
     .result_types = T_ANY,                                                                                            \
     .argc_min = (lo),                                                                                                 \
     .argc_max = (hi),                                                                                                 \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_NEVER,                                                                                     \
     .flags = (flags_)}

enum : uint8_t { DET = FUNC_DETERMINISTIC, RANDOM = FUNC_READS_RANDOM, CLOCK = FUNC_READS_CLOCK };

static const struct func_entry rows[] = {
    SROW("STR", fn_str, 1, 1, DET),
    SROW("LANG", fn_lang, 1, 1, DET),
    SROW("LANGMATCHES", fn_langmatches, 2, 2, DET),
    SROW("IRI", fn_iri, 1, 2, DET),
    SROW("STRDT", fn_strdt, 2, 2, DET),
    SROW("STRLANG", fn_strlang, 2, 2, DET),
    SROW("ISIRI", fn_isiri, 1, 1, DET),
    SROW("ISBLANK", fn_isblank, 1, 1, DET),
    SROW("BNODE", fn_bnode, 0, 0, RANDOM),
    SROW("ISLITERAL", fn_isliteral, 1, 1, DET),
    SROW("ISNUMERIC", fn_isnumeric, 1, 1, DET),
    SROW("BOUND", fn_bound, 1, 1, DET),
    SROW("SAMETERM", fn_sameterm, 2, 2, DET),
    SROW("COALESCE", fn_coalesce, 1, UINT16_MAX, DET),
    SROW("IF", fn_if, 3, 3, DET),
    SROW("STRLEN", fn_strlen, 1, 1, DET),
    SROW("REGEX", fn_regex, 2, 3, DET),
    SROW("REPLACE", fn_replace_regex, 3, 4, DET),
    SROW("UCASE", fn_ucase, 1, 1, DET),
    SROW("LCASE", fn_lcase, 1, 1, DET),
    SROW("SUBSTR", fn_substr, 2, 3, DET),
    SROW("STRSTARTS", fn_strstarts, 2, 2, DET),
    SROW("STRENDS", fn_strends, 2, 2, DET),
    SROW("CONTAINS", fn_contains, 2, 2, DET),
    SROW("STRBEFORE", fn_strbefore, 2, 2, DET),
    SROW("STRAFTER", fn_strafter, 2, 2, DET),
    SROW("CONCAT", fn_concat, 0, UINT16_MAX, DET),
    SROW("ENCODE_FOR_URI", fn_encode_for_uri, 1, 1, DET),
    SROW("ABS", fn_abs, 1, 1, DET),
    SROW("CEIL", fn_ceil, 1, 1, DET),
    SROW("FLOOR", fn_floor, 1, 1, DET),
    SROW("ROUND", fn_round, 1, 1, DET),
    SROW("RAND", fn_rand, 0, 0, RANDOM),
    SROW("NOW", fn_now, 0, 0, CLOCK),
    SROW("YEAR", fn_year, 1, 1, DET),
    SROW("MONTH", fn_month, 1, 1, DET),
    SROW("DAY", fn_day, 1, 1, DET),
    SROW("HOURS", fn_hours, 1, 1, DET),
    SROW("MINUTES", fn_minutes, 1, 1, DET),
    SROW("SECONDS", fn_seconds, 1, 1, DET),
    SROW("TIMEZONE", fn_timezone, 1, 1, DET),
    SROW("TZ", fn_tz, 1, 1, DET),
    SROW("UUID", fn_uuid, 0, 0, RANDOM),
    SROW("STRUUID", fn_struuid, 0, 0, RANDOM),
    /* openCypher's randomUUID() is the same text */
    {.name = "randomUUID",
     .impl = (const void *)(uintptr_t)fn_struuid,
     .name_len = sizeof("randomUUID") - 1,
     .langs = 1u << 1 | 1u << 2,
     .arg_types = {T_ANY},
     .result_types = 1u << FMT_TAG_STRING,
     .kind = FUNC_SCALAR,
     .error_rule = FUNC_ERR_NEVER,
     .flags = RANDOM},
    SROW("MD5", fn_md5, 1, 1, DET),
    SROW("SHA1", fn_sha1, 1, 1, DET),
    SROW("SHA256", fn_sha256, 1, 1, DET),
    SROW("SHA384", fn_sha384, 1, 1, DET),
    SROW("SHA512", fn_sha512, 1, 1, DET),
    SROW("DATATYPE", fn_datatype, 1, 1, DET),
    SROW(XSD "integer", cast_integer, 1, 1, DET),
    SROW(XSD "decimal", cast_decimal, 1, 1, DET),
    SROW(XSD "double", cast_double, 1, 1, DET),
    SROW(XSD "float", cast_float, 1, 1, DET),
    SROW(XSD "boolean", cast_boolean, 1, 1, DET),
    SROW(XSD "string", cast_string, 1, 1, DET),
    SROW(XSD "dateTime", cast_datetime, 1, 1, DET),
    SROW(XSD "date", cast_date, 1, 1, DET),
    SROW("SOLUTION KEY", solution_key, 0, UINT16_MAX, DET), /* no query can write a name with a space */
};

const struct func_entry *exec_fn_sparql_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
