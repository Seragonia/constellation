/* The scanner core: a window over the text, UTF-8, white space and comments, names, keywords, numbers, strings,
 * parameters, the scan ahead over parentheses, and the SPARQL escape prepass. The table of one language drives all of
 * it. */
#include "lang.h"

enum : uint32_t { SCAN_CANCEL_BYTES = 1u << 20, SCAN_KEYWORD_MAX = 64, SCAN_AHEAD_TOKENS = 2 };

/* One escape that the prepass replaced: where it was, where its code point is in the view, and the bytes of that code
 * point. */
struct scan_span {
    uint64_t raw_off;
    uint64_t view_off;
    uint8_t raw_len;
    uint8_t view_len;
    uint8_t utf8[4];
    uint8_t pad[2];
};

static cn_status prepass(struct lang_scanner *scan);

void lang_scan_open(struct lang_scanner *scan, struct run_ctx *ctx, struct plan_arena *arena,
                    const struct base_src *text, const struct lang_scan_table *table)
{
    memset(scan, 0, offsetof(struct lang_scanner, window));
    scan->text = *text;
    scan->raw = *text;
    scan->table = table;
    scan->ctx = ctx;
    scan->arena = arena;
}

void lang_scan_close(struct lang_scanner *scan)
{
    if (scan->parens_open) pc_array_close(&scan->parens);
    scan->parens_open = 0;
}

static bool scan_flag(const struct lang_scanner *scan, uint32_t flag)
{
    return (scan->table->flags & flag) != 0;
}

static cn_status scan_ready(struct lang_scanner *scan)
{
    if (scan->prepass_done || !scan_flag(scan, LANG_SCAN_ESCAPE_PREPASS)) return CN_OK;
    CN_TRY(prepass(scan));
    scan->prepass_done = 1;
    return CN_OK;
}

static cn_status scan_error(struct lang_scanner *scan, uint32_t detail, uint64_t pos, const char *message)
{
    uint64_t raw = pos;
    CN_TRY(lang_scan_raw_pos(scan, pos, &raw));
    struct base_error *error = scan->ctx->error;
    (void)base_error_set(error, CN_ERR_SYNTAX, detail, message);
    if (error != nullptr) {
        error->position = raw;
        error->phase = CN_PHASE_COMPILE;
        base_error_set_diag(error, CN_DIAG_SYNTAX, (cn_slice){nullptr, 0});
    }
    return CN_ERR_SYNTAX;
}

/* Makes [pos, pos + need) resident, cut at the end of the text; *have is how many of those bytes exist. */
static cn_status scan_need(struct lang_scanner *scan, uint64_t pos, uint32_t need, const uint8_t **bytes,
                           uint32_t *have)
{
    uint64_t left = pos < scan->text.len ? scan->text.len - pos : 0;
    *have = left < need ? (uint32_t)left : need;
    if (pos < scan->window_start || pos + *have > scan->window_start + scan->window_len) {
        scan->window_start = pos;
        scan->window_len = 0;
        while (scan->window_len < LANG_WINDOW_BYTES && pos + scan->window_len < scan->text.len) {
            uint32_t n = 0;
            // A read error of the text is reported as the statement's error, never as a syntax error or the end of the
            // text.
            CN_TRY(scan->text.read_at(&scan->text, pos + scan->window_len, scan->window + scan->window_len,
                                      LANG_WINDOW_BYTES - scan->window_len, &n));
            if (n == 0) return base_error_set(scan->ctx->error, CN_ERR_IO, 0, "statement text ended early");
            scan->window_len += n;
        }
    }
    *bytes = scan->window + (pos - scan->window_start);
    return CN_OK;
}

/* The byte at pos; -1 past end. */
static cn_status scan_at(struct lang_scanner *scan, uint64_t pos, int32_t *out)
{
    const uint8_t *bytes = nullptr;
    uint32_t have = 0;
    CN_TRY(scan_need(scan, pos, 1, &bytes, &have));
    *out = have == 1 && bytes != nullptr ? bytes[0] : -1;
    return CN_OK;
}

/* The code point at pos and its length, which is 0 at the end of the text. Invalid UTF-8 is a syntax error at its first
 * byte. */
static cn_status scan_cp_at(struct lang_scanner *scan, uint64_t pos, uint32_t *code_point, uint32_t *len)
{
    const uint8_t *bytes = nullptr;
    uint32_t have = 0;
    CN_TRY(scan_need(scan, pos, 4, &bytes, &have));
    *code_point = 0;
    *len = 0;
    if (have == 0) return CN_OK;
    *len = (uint32_t)base_utf8_next(bytes, have, code_point);
    if (*len == 0) return scan_error(scan, LANG_DETAIL_INVALID_UTF8, pos, "invalid UTF-8 in the statement");
    return CN_OK;
}

static cn_status check_cancel(struct lang_scanner *scan)
{
    if (scan->ctx->cancel != nullptr && atomic_load_explicit(scan->ctx->cancel, memory_order_relaxed) != 0)
        return base_error_set(scan->ctx->error, CN_ERR_CANCELLED, 0, "statement cancelled");
    return CN_OK;
}

static cn_status scan_advance(struct lang_scanner *scan, uint64_t n)
{
    scan->pos += n;
    scan->work += n;
    if (scan->work < SCAN_CANCEL_BYTES) return CN_OK;
    scan->work = 0;
    return check_cancel(scan);
}

static bool is_ascii_alpha(uint32_t chr)
{
    return (chr >= 'a' && chr <= 'z') || (chr >= 'A' && chr <= 'Z');
}

static bool is_digit(int32_t chr, uint32_t radix)
{
    if (chr >= '0' && chr <= '9') return (uint32_t)(chr - '0') < radix;
    return radix == 16 && ((chr >= 'a' && chr <= 'f') || (chr >= 'A' && chr <= 'F'));
}

static uint32_t hex_value(int32_t chr)
{
    return (uint32_t)(chr <= '9' ? chr - '0' : (chr | 0x20) - 'a' + 10);
}

static bool valid_scalar(uint32_t code_point)
{
    return code_point <= 0x10FFFF && (code_point < 0xD800 || code_point > 0xDFFF);
}

bool lang_is_pn_base(uint32_t chr)
{
    return is_ascii_alpha(chr) || (chr >= 0xC0 && chr <= 0xD6) || (chr >= 0xD8 && chr <= 0xF6) ||
           (chr >= 0xF8 && chr <= 0x2FF) || (chr >= 0x370 && chr <= 0x37D) || (chr >= 0x37F && chr <= 0x1FFF) ||
           (chr >= 0x200C && chr <= 0x200D) || (chr >= 0x2070 && chr <= 0x218F) || (chr >= 0x2C00 && chr <= 0x2FEF) ||
           (chr >= 0x3001 && chr <= 0xD7FF) || (chr >= 0xF900 && chr <= 0xFDCF) || (chr >= 0xFDF0 && chr <= 0xFFFD) ||
           (chr >= 0x10000 && chr <= 0xEFFFF);
}

static bool is_pn_extra(uint32_t chr)
{
    return (chr >= '0' && chr <= '9') || chr == 0xB7 || (chr >= 0x300 && chr <= 0x36F) ||
           (chr >= 0x203F && chr <= 0x2040);
}

static bool name_start(const struct lang_scanner *scan, uint32_t chr)
{
    switch (scan->table->ident_class) {
    case LANG_IDENT_SPARQL_PN: return chr == '_' || lang_is_pn_base(chr);
    case LANG_IDENT_ASCII: return chr == '_' || is_ascii_alpha(chr);
    case LANG_IDENT_GREMLIN:
        return chr == '_' || chr == '$' || is_ascii_alpha(chr) || (chr >= 0x80 && base_ucd_is_xid_start(chr));
    default: return chr == '_' || base_ucd_is_xid_start(chr);
    }
}

static bool name_part(const struct lang_scanner *scan, uint32_t chr)
{
    switch (scan->table->ident_class) {
    case LANG_IDENT_SPARQL_PN: return chr == '_' || chr == '-' || lang_is_pn_base(chr) || is_pn_extra(chr);
    case LANG_IDENT_ASCII: return chr == '_' || is_ascii_alpha(chr) || (chr >= '0' && chr <= '9');
    case LANG_IDENT_GREMLIN:
        return chr == '_' || chr == '$' || is_ascii_alpha(chr) || (chr >= '0' && chr <= '9') ||
               (chr >= 0x80 && base_ucd_is_xid_continue(chr));
    default: return base_ucd_is_xid_continue(chr);
    }
}

static bool is_space(const struct lang_scanner *scan, uint32_t chr)
{
    if (scan_flag(scan, LANG_SCAN_SPACE_GRAPHQL))
        return chr == ' ' || chr == '\t' || chr == '\r' || chr == '\n' || chr == ',';
    if (scan_flag(scan, LANG_SCAN_SPACE_PLAIN))
        return chr == ' ' || chr == '\t' || chr == '\r' || chr == '\n' || chr == '\f';
    return base_ucd_is_space(chr);
}

static cn_status skip_to_line_end(struct lang_scanner *scan)
{
    for (;;) {
        uint32_t code_point = 0, len = 0;
        CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
        if (len == 0 || code_point == '\n' || code_point == '\r') return CN_OK;
        CN_TRY(scan_advance(scan, len));
    }
}

/* White space and comments; *blank is set when a blank line ended the run under LANG_SCAN_BLANK_LINE_END. */
static cn_status scan_skip(struct lang_scanner *scan, bool *blank)
{
    *blank = false;
    uint32_t newlines = 0;
    bool slash = scan_flag(scan, LANG_SCAN_COMMENT_SLASH);
    for (;;) {
        int32_t chr = 0, next = 0;
        CN_TRY(scan_at(scan, scan->pos, &chr));
        CN_TRY(scan_at(scan, scan->pos + 1, &next));
        if ((slash && chr == '/' && next == '/') ||
            (scan_flag(scan, LANG_SCAN_COMMENT_DASH) && chr == '-' && next == '-') ||
            (scan_flag(scan, LANG_SCAN_COMMENT_HASH) && chr == '#')) {
            newlines = 0;
            CN_TRY(skip_to_line_end(scan));
            continue;
        }
        if (slash && chr == '/' && next == '*' && !scan_flag(scan, LANG_SCAN_SPACE_PLAIN)) {
            newlines = 0;
            uint64_t start = scan->pos;
            CN_TRY(scan_advance(scan, 2));
            for (;;) {
                CN_TRY(scan_at(scan, scan->pos, &chr));
                CN_TRY(scan_at(scan, scan->pos + 1, &next));
                if (chr == '*' && next == '/') break;
                uint32_t code_point = 0, len = 0;
                CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
                if (len == 0) return scan_error(scan, LANG_DETAIL_UNEXPECTED_SYNTAX, start, "unterminated comment");
                CN_TRY(scan_advance(scan, len));
            }
            CN_TRY(scan_advance(scan, 2));
            continue;
        }
        uint32_t code_point = 0, len = 0;
        CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
        bool bom = scan->pos == 0 && code_point == 0xFEFF && scan_flag(scan, LANG_SCAN_BOM);
        if (len == 0 || (!bom && !is_space(scan, code_point))) return CN_OK;
        if (code_point == '\n' && scan_flag(scan, LANG_SCAN_BLANK_LINE_END) && ++newlines == 2) {
            *blank = true;
            return CN_OK;
        }
        CN_TRY(scan_advance(scan, len));
    }
}

static cn_status scan_name_rest(struct lang_scanner *scan)
{
    for (;;) {
        uint32_t code_point = 0, len = 0;
        CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
        if (len == 0 || !name_part(scan, code_point)) return CN_OK;
        CN_TRY(scan_advance(scan, len));
    }
}

/* \u followed at pos by exactly as many hex digits as digits says; *value or false. */
static cn_status hex_run(struct lang_scanner *scan, uint64_t pos, uint32_t digits, uint32_t *value, uint32_t *count)
{
    *value = 0;
    for (*count = 0; *count < digits; (*count)++) {
        int32_t digit = 0;
        CN_TRY(scan_at(scan, pos + *count, &digit));
        if (!is_digit(digit, 16)) break;
        *value = *value << 4 | hex_value(digit);
    }
    return CN_OK;
}

static cn_status bad_unicode(struct lang_scanner *scan, uint64_t pos)
{
    return scan_error(scan, LANG_DETAIL_INVALID_UNICODE_LITERAL, pos, "invalid unicode escape");
}

/* A UTF-16 escape pair encodes one scalar. Only GraphQL also accepts the braced spelling. */
static cn_status escape_u(struct lang_scanner *scan, uint64_t pos, uint32_t *span, int64_t *code_point)
{
    int32_t chr = 0;
    uint32_t value = 0, count = 0;
    CN_TRY(scan_at(scan, pos + 2, &chr));
    if (chr == '{' && scan_flag(scan, LANG_SCAN_ESCAPE_GRAPHQL)) {
        for (uint64_t i = pos + 3;; i++) {
            CN_TRY(scan_at(scan, i, &chr));
            if (chr == '}' && count > 0) {
                if (!valid_scalar(value)) return bad_unicode(scan, pos);
                *span = (uint32_t)(i + 1 - pos);
                *code_point = value;
                return CN_OK;
            }
            if (!is_digit(chr, 16) || value > 0x10FFFF) return bad_unicode(scan, pos);
            value = value << 4 | hex_value(chr);
            count++;
        }
    }
    CN_TRY(hex_run(scan, pos + 2, 4, &value, &count));
    if (count != 4) return bad_unicode(scan, pos);
    *span = 6;
    *code_point = value;
    if (value < 0xD800 || value > 0xDFFF) return CN_OK;
    int32_t backslash = 0, u_chr = 0;
    CN_TRY(scan_at(scan, pos + 6, &backslash));
    CN_TRY(scan_at(scan, pos + 7, &u_chr));
    uint32_t low = 0;
    if (value <= 0xDBFF && backslash == '\\' && u_chr == 'u') CN_TRY(hex_run(scan, pos + 8, 4, &low, &count));
    if (value > 0xDBFF || backslash != '\\' || u_chr != 'u' || count != 4 || low < 0xDC00 || low > 0xDFFF)
        return bad_unicode(scan, pos);
    *span = 12;
    *code_point = 0x10000 + ((value - 0xD800) << 10) + (low - 0xDC00);
    return CN_OK;
}

/* One escape at `pos` (the backslash): the bytes it spans, and the code point it stands for, or -1 when there is none
 * (a Java line join). The scan and lang_token_text share this, so both agree on every escape. */
static cn_status scan_escape(struct lang_scanner *scan, uint64_t pos, uint32_t *span, int64_t *code_point)
{
    int32_t next = 0;
    CN_TRY(scan_at(scan, pos + 1, &next));
    bool java = scan_flag(scan, LANG_SCAN_ESCAPE_JAVA);
    bool graphql = scan_flag(scan, LANG_SCAN_ESCAPE_GRAPHQL);
    static const char simple[] = "\\\\''\"\"b\bf\fn\nr\rt\t";
    *span = 2;
    for (uint32_t i = 0; next > 0 && simple[i] != 0; i += 2) {
        if (simple[i] == next && !(graphql && next == '\'')) {
            *code_point = (uint8_t)simple[i + 1];
            return CN_OK;
        }
    }
    if (graphql && next == '/') {
        *code_point = '/';
        return CN_OK;
    }
    if (next == 'u' && !java) return escape_u(scan, pos, span, code_point);
    if (java && (next == '\n' || next == '\r')) {
        int32_t after = 0;
        CN_TRY(scan_at(scan, pos + 2, &after));
        if (next == '\r' && after == '\n') *span = 3;
        *code_point = -1;
        return CN_OK;
    }
    if (java && next >= '0' && next <= '7') {
        uint32_t value = (uint32_t)(next - '0'), max = next <= '3' ? 3 : 2;
        for (; *span - 1 < max; (*span)++) {
            int32_t digit = 0;
            CN_TRY(scan_at(scan, pos + *span, &digit));
            if (!is_digit(digit, 8)) break;
            value = value * 8 + (uint32_t)(digit - '0');
        }
        *code_point = value;
        return CN_OK;
    }
    const bool gql = scan_flag(scan, LANG_SCAN_GQL_FORMS);
    uint32_t digits = next == 'u' ? 4 : next == 'U' && !java && !graphql ? (gql ? 6 : 8) : 0;
    if (digits == 0) return scan_error(scan, LANG_DETAIL_UNEXPECTED_SYNTAX, pos, "invalid escape sequence");
    uint64_t first = pos + 2;
    // Java permits any number of u's before the four digits.
    for (int32_t u_chr = 0; java; first++) {
        CN_TRY(scan_at(scan, first, &u_chr));
        if (u_chr != 'u') break;
    }
    uint32_t value = 0, count = 0;
    CN_TRY(hex_run(scan, first, digits, &value, &count));
    // \U takes 8 hex digits, or 6 when fewer than 8 follow.
    if (digits == 8 && count >= 6 && count < 8) {
        value >>= 4 * (count - 6);
        count = 6;
    }
    if ((count != digits && !(digits == 8 && count == 6)) || !valid_scalar(value)) return bad_unicode(scan, pos);
    *span = (uint32_t)(first - pos) + count;
    *code_point = value;
    return CN_OK;
}

/* The width of the quote run that opens at pos: 1, or 3 for a triple quote under LANG_SCAN_QUOTE_TRIPLE. */
static cn_status quote_width(struct lang_scanner *scan, uint64_t pos, int32_t quote, uint32_t *width)
{
    int32_t chr1 = 0, chr2 = 0;
    CN_TRY(scan_at(scan, pos + 1, &chr1));
    CN_TRY(scan_at(scan, pos + 2, &chr2));
    *width = scan_flag(scan, LANG_SCAN_QUOTE_TRIPLE) && quote != '`' && chr1 == quote && chr2 == quote ? 3 : 1;
    return CN_OK;
}

/* The only escape in a GraphQL block string is \""" (4 bytes). */
static cn_status block_escape(struct lang_scanner *scan, uint64_t pos, bool *is_escape)
{
    int32_t chr1 = 0, chr2 = 0, chr3 = 0;
    CN_TRY(scan_at(scan, pos + 1, &chr1));
    CN_TRY(scan_at(scan, pos + 2, &chr2));
    CN_TRY(scan_at(scan, pos + 3, &chr3));
    *is_escape = chr1 == '"' && chr2 == '"' && chr3 == '"';
    return CN_OK;
}

/* A quoted name or string, from pos through its closing quote. */
static cn_status scan_quoted(struct lang_scanner *scan, int32_t quote, uint64_t start)
{
    bool escapes = quote != '`';
    bool doubled = !escapes || !scan_flag(scan, LANG_SCAN_NO_DOUBLED_QUOTE);
    uint32_t width = 1;
    CN_TRY(quote_width(scan, scan->pos, quote, &width));
    bool block = width == 3 && scan_flag(scan, LANG_SCAN_ESCAPE_GRAPHQL);
    if (width == 3) doubled = false;
    CN_TRY(scan_advance(scan, width));
    for (;;) {
        int32_t chr = 0, next = 0;
        CN_TRY(scan_at(scan, scan->pos, &chr));
        if (chr < 0) return scan_error(scan, LANG_DETAIL_UNEXPECTED_SYNTAX, start, "unterminated quote");
        if (chr == quote) {
            if (width == 3) {
                int32_t chr1 = 0, chr2 = 0;
                CN_TRY(scan_at(scan, scan->pos + 1, &chr1));
                CN_TRY(scan_at(scan, scan->pos + 2, &chr2));
                if (chr1 == quote && chr2 == quote) return scan_advance(scan, 3);
                CN_TRY(scan_advance(scan, 1));
                continue;
            }
            CN_TRY(scan_at(scan, scan->pos + 1, &next));
            if (!doubled || next != quote) return scan_advance(scan, 1);
            CN_TRY(scan_advance(scan, 2));
            continue;
        }
        if (chr == '\\' && block) {
            bool is_escape = false;
            CN_TRY(block_escape(scan, scan->pos, &is_escape));
            CN_TRY(scan_advance(scan, is_escape ? 4 : 1));
            continue;
        }
        if (chr == '\\' && escapes) {
            uint32_t span = 0;
            int64_t code_point = 0;
            CN_TRY(scan_escape(scan, scan->pos, &span, &code_point));
            CN_TRY(scan_advance(scan, span));
            continue;
        }
        uint32_t code_point = 0, len = 0;
        CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
        CN_TRY(scan_advance(scan, len));
    }
}

static cn_status scan_digits(struct lang_scanner *scan, uint32_t radix, uint64_t start, uint32_t *count)
{
    *count = 0;
    for (;;) {
        int32_t chr = 0;
        CN_TRY(scan_at(scan, scan->pos, &chr));
        if (is_digit(chr, radix)) {
            (*count)++;
            CN_TRY(scan_advance(scan, 1));
            continue;
        }
        if (chr != '_' || !scan_flag(scan, LANG_SCAN_NUMBER_UNDERSCORE) || *count == 0) return CN_OK;
        uint64_t after = scan->pos;
        do CN_TRY(scan_at(scan, ++after, &chr));
        while (chr == '_');
        if (!is_digit(chr, radix))
            return scan_error(scan, LANG_DETAIL_INVALID_NUMBER_LITERAL, start, "invalid number literal");
        CN_TRY(scan_advance(scan, after - scan->pos));
    }
}

static bool is_int_suffix(int32_t chr)
{
    return chr > 0 && strchr("bBsSnNiIlL", chr) != nullptr;
}

static bool is_float_suffix(int32_t chr)
{
    return chr > 0 && strchr("fFdDmM", chr) != nullptr;
}

/* Integer and float forms, without a range check; the binder reads the digits again. */
static cn_status scan_number(struct lang_scanner *scan, struct lang_token *token)
{
    uint64_t start = scan->pos;
    int32_t chr = 0, next = 0, after = 0;
    CN_TRY(scan_at(scan, scan->pos, &chr));
    CN_TRY(scan_at(scan, scan->pos + 1, &next));
    uint32_t count = 0;
    token->kind = LANG_TOK_INTEGER;
    const bool lower_only = scan_flag(scan, LANG_SCAN_GQL_FORMS);
    bool hex = (next == 'x' || (next == 'X' && !lower_only)) && scan_flag(scan, LANG_SCAN_NUMBER_HEX);
    bool octal_o = (next == 'o' || (next == 'O' && !lower_only)) && scan_flag(scan, LANG_SCAN_NUMBER_OCTAL_0O);
    bool leading_zero = false;
    if (chr == '0' && (hex || octal_o)) {
        token->flags = hex ? LANG_NUM_HEX : LANG_NUM_OCTAL;
        CN_TRY(scan_advance(scan, 2));
        CN_TRY(scan_digits(scan, hex ? 16 : 8, start, &count));
    } else {
        if (chr != '.') CN_TRY(scan_digits(scan, 10, start, &count));
        leading_zero = chr == '0' && scan->pos - start > 1;
        CN_TRY(scan_at(scan, scan->pos, &chr));
        CN_TRY(scan_at(scan, scan->pos + 1, &next));
        if (chr == '.' && is_digit(next, 10)) {
            token->kind = LANG_TOK_FLOAT;
            token->flags |= LANG_NUM_FRACTION;
            CN_TRY(scan_advance(scan, 1));
            uint32_t fraction = 0;
            CN_TRY(scan_digits(scan, 10, start, &fraction));
            count += fraction;
        }
        CN_TRY(scan_at(scan, scan->pos, &chr));
        CN_TRY(scan_at(scan, scan->pos + 1, &next));
        CN_TRY(scan_at(scan, scan->pos + 2, &after));
        bool sign = next == '+' || next == '-';
        if ((chr == 'e' || chr == 'E') && is_digit(sign ? after : next, 10)) {
            token->kind = LANG_TOK_FLOAT;
            token->flags |= LANG_NUM_EXPONENT;
            CN_TRY(scan_advance(scan, sign ? 2 : 1));
            uint32_t exponent = 0;
            CN_TRY(scan_digits(scan, 10, start, &exponent));
        }
    }
    CN_TRY(scan_at(scan, scan->pos, &chr));
    if (scan_flag(scan, LANG_SCAN_NUMBER_SUFFIX) && count > 0 &&
        (is_float_suffix(chr) || (is_int_suffix(chr) && token->kind == LANG_TOK_INTEGER))) {
        token->flags |= LANG_NUM_SUFFIX;
        if (is_float_suffix(chr)) token->kind = LANG_TOK_FLOAT;
        CN_TRY(scan_advance(scan, 1));
    }
    if (scan_flag(scan, LANG_SCAN_NUMBER_GRAPHQL) && (leading_zero || chr == '.'))
        return scan_error(scan, LANG_DETAIL_INVALID_NUMBER_LITERAL, start, "invalid number literal");
    if (leading_zero && token->kind == LANG_TOK_INTEGER) {
        if (!scan_flag(scan, LANG_SCAN_NUMBER_OCTAL_0))
            return scan_error(scan, LANG_DETAIL_INVALID_NUMBER_LITERAL, start, "a decimal literal starts with 0");
        // The digits were read as decimal; a C-style octal literal holds 0 to 7 only.
        token->flags |= LANG_NUM_OCTAL;
        for (uint64_t at = start + 1; at < scan->pos; at++) {
            int32_t digit = 0;
            CN_TRY(scan_at(scan, at, &digit));
            if (digit == '8' || digit == '9')
                return scan_error(scan, LANG_DETAIL_INVALID_NUMBER_LITERAL, start, "invalid octal literal");
        }
    }
    uint32_t code_point = 0, len = 0;
    CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
    if (count == 0 || (len != 0 && (name_part(scan, code_point) || code_point == '_')))
        return scan_error(scan, LANG_DETAIL_INVALID_NUMBER_LITERAL, start, "invalid number literal");
    return CN_OK;
}

/* Appends [pos, pos + len) of the text at dst, in upper case when keywords fold; *fits is false when there is no room
 * or a byte is not ASCII. */
static cn_status keyword_text(struct lang_scanner *scan, uint64_t pos, uint64_t len, char *dst, uint32_t cap,
                              bool *fits)
{
    *fits = false;
    if (len >= cap) return CN_OK;
    const uint8_t *bytes = nullptr;
    uint32_t have = 0;
    CN_TRY(scan_need(scan, pos, (uint32_t)len, &bytes, &have));
    bool fold = scan_flag(scan, LANG_SCAN_KEYWORDS_FOLD);
    for (uint32_t i = 0; i < have; i++) {
        if (bytes[i] >= 0x80) return CN_OK;
        dst[i] = (char)(fold && bytes[i] >= 'a' && bytes[i] <= 'z' ? bytes[i] - 32 : bytes[i]);
    }
    dst[have] = 0;
    *fits = true;
    return CN_OK;
}

/* The first keyword at or after text in sort order. */
static uint32_t keyword_lower_bound(const struct lang_scan_table *table, const char *text)
{
    uint32_t low = 0, high = table->keyword_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (strcmp(table->keywords[mid].text, text) < 0)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

/* After a name: the longest keyword that begins with it, its words joined across white space and comments. */
static cn_status scan_keyword(struct lang_scanner *scan, uint64_t start, struct lang_token *out)
{
    const struct lang_scan_table *table = scan->table;
    char text[SCAN_KEYWORD_MAX];
    bool ok = false;
    uint64_t name_end = scan->pos;
    CN_TRY(keyword_text(scan, start, name_end - start, text, sizeof text, &ok));
    if (!ok || table->keyword_count == 0) return CN_OK;
    for (;;) {
        size_t used = strlen(text);
        uint32_t i = keyword_lower_bound(table, text);
        if (i < table->keyword_count && strcmp(table->keywords[i].text, text) == 0) {
            out->kind = table->keywords[i].token;
            out->flags = table->keywords[i].reserved ? LANG_TOKF_RESERVED : 0;
            out->len = scan->pos - start;
        }
        // Another word is read only as long as some keyword continues the current text with a space.
        if (used + 2 >= sizeof text) break;
        text[used] = ' ';
        text[used + 1] = 0;
        i = keyword_lower_bound(table, text);
        if (i >= table->keyword_count || strncmp(table->keywords[i].text, text, used + 1) != 0) break;
        bool blank = false;
        CN_TRY(scan_skip(scan, &blank));
        uint32_t code_point = 0, len = 0;
        CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
        uint64_t word = scan->pos;
        if (blank || len == 0 || !name_start(scan, code_point)) break;
        CN_TRY(scan_advance(scan, len));
        CN_TRY(scan_name_rest(scan));
        CN_TRY(keyword_text(scan, word, scan->pos - word, text + used + 1, (uint32_t)(sizeof text - used - 1), &ok));
        if (!ok) break;
    }
    scan->pos = out->kind == LANG_TOK_NAME ? name_end : start + out->len;
    return CN_OK;
}

/* An IRI <...> under LANG_SCAN_IRI_MODE; when *found is false, pos stays at the '<'. With the prepass, \u and \U
 * escapes are part of the IRI. */
static cn_status scan_iri(struct lang_scanner *scan, bool *found)
{
    *found = false;
    for (uint64_t at = scan->pos + 1;;) {
        uint32_t code_point = 0, len = 0;
        CN_TRY(scan_cp_at(scan, at, &code_point, &len));
        if (code_point == '\\' && scan_flag(scan, LANG_SCAN_ESCAPE_PREPASS)) {
            int32_t u_chr = 0;
            CN_TRY(scan_at(scan, at + 1, &u_chr));
            if (u_chr != 'u' && u_chr != 'U') return CN_OK;
            uint32_t span = 0;
            int64_t value = 0;
            CN_TRY(scan_escape(scan, at, &span, &value));
            at += span;
            continue;
        }
        if (len == 0 || code_point <= 0x20 || (code_point < 0x80 && strchr("<\"{}|^`\\", (int)code_point) != nullptr))
            return CN_OK;
        if (code_point == '>') {
            *found = true;
            return scan_advance(scan, at + 1 - scan->pos);
        }
        at += len;
    }
}

static cn_status scan_punct(struct lang_scanner *scan, struct lang_token *out, const char **text)
{
    const struct lang_scan_table *table = scan->table;
    for (uint32_t i = 0; i < table->punct_count; i++) {
        size_t n = strlen(table->puncts[i].text);
        const uint8_t *bytes = nullptr;
        uint32_t have = 0;
        CN_TRY(scan_need(scan, scan->pos, (uint32_t)n, &bytes, &have));
        if (have == n && memcmp(bytes, table->puncts[i].text, n) == 0) {
            out->kind = table->puncts[i].kind;
            *text = table->puncts[i].text;
            return scan_advance(scan, n);
        }
    }
    return CN_OK;
}

static bool is_var_char(uint32_t chr)
{
    return chr == '_' || lang_is_pn_base(chr) || is_pn_extra(chr);
}

/* One token, without the parenthesis decision; *punct names the punctuation text that matched. */
static cn_status scan_token(struct lang_scanner *scan, struct lang_token *out, const char **punct)
{
    *out = (struct lang_token){0};
    *punct = nullptr;
    bool blank = false;
    CN_TRY(scan_skip(scan, &blank));
    uint64_t start = scan->pos;
    out->offset = start;
    if (blank) {
        out->kind = LANG_TOK_BLANK_LINE;
        out->len = 1;
        return scan_advance(scan, 1);
    }
    int32_t chr = 0, next = 0;
    CN_TRY(scan_at(scan, scan->pos, &chr));
    CN_TRY(scan_at(scan, scan->pos + 1, &next));
    uint32_t code_point = 0, len = 0, next_cp = 0, next_len = 0;
    CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
    if (len != 0) CN_TRY(scan_cp_at(scan, scan->pos + len, &next_cp, &next_len));
    bool dollar_sigil =
        chr == '$' && (scan_flag(scan, LANG_SCAN_PARAM_DOLLAR) || scan_flag(scan, LANG_SCAN_VAR_QUESTION));
    if (len == 0) {
        out->kind = LANG_TOK_END;
    } else if (name_start(scan, code_point) && !dollar_sigil) {
        out->kind = LANG_TOK_NAME;
        CN_TRY(scan_advance(scan, len));
        CN_TRY(scan_name_rest(scan));
        out->len = scan->pos - start;
        CN_TRY(scan_keyword(scan, start, out));
    } else if (chr == '`' && scan_flag(scan, LANG_SCAN_QUOTE_BACKTICK)) {
        out->kind = LANG_TOK_QUOTED_NAME;
        CN_TRY(scan_quoted(scan, '`', start));
    } else if ((chr >= '0' && chr <= '9') ||
               (chr == '.' && next >= '0' && next <= '9' && !scan_flag(scan, LANG_SCAN_NUMBER_GRAPHQL))) {
        CN_TRY(scan_number(scan, out));
    } else if ((chr == '\'' && scan_flag(scan, LANG_SCAN_QUOTE_SINGLE)) ||
               (chr == '"' && scan_flag(scan, LANG_SCAN_QUOTE_DOUBLE))) {
        out->kind = LANG_TOK_STRING;
        CN_TRY(scan_quoted(scan, chr, start));
    } else if ((chr == '?' || chr == '$') && scan_flag(scan, LANG_SCAN_VAR_QUESTION) && next_len != 0 &&
               is_var_char(next_cp)) {
        out->kind = LANG_TOK_VARIABLE;
        CN_TRY(scan_advance(scan, 1));
        for (;;) {
            CN_TRY(scan_cp_at(scan, scan->pos, &code_point, &len));
            if (len == 0 || !is_var_char(code_point)) break;
            CN_TRY(scan_advance(scan, len));
        }
    } else if ((chr == '$' && scan_flag(scan, LANG_SCAN_PARAM_DOLLAR)) ||
               (chr == ':' && scan_flag(scan, LANG_SCAN_PARAM_COLON) && next_len != 0 && name_start(scan, next_cp))) {
        out->kind = LANG_TOK_PARAMETER;
        CN_TRY(scan_advance(scan, 1));
        CN_TRY(scan_at(scan, scan->pos, &chr));
        if (chr == '`' && scan_flag(scan, LANG_SCAN_QUOTE_BACKTICK)) {
            CN_TRY(scan_quoted(scan, '`', start));
        } else {
            // Parameter names may start with a digit.
            CN_TRY(scan_name_rest(scan));
            if (scan->pos == start + 1)
                return scan_error(scan, LANG_DETAIL_UNEXPECTED_SYNTAX, start, "a parameter needs a name");
        }
    } else {
        bool iri = false;
        if (chr == '<' && scan_flag(scan, LANG_SCAN_IRI_MODE)) CN_TRY(scan_iri(scan, &iri));
        if (iri) {
            out->kind = LANG_TOK_IRI;
        } else {
            CN_TRY(scan_punct(scan, out, punct));
            if (out->kind == 0) return scan_error(scan, LANG_DETAIL_UNEXPECTED_SYNTAX, start, "unexpected character");
        }
    }
    if (out->len == 0) out->len = scan->pos - start;
    return CN_OK;
}

static bool punct_is(const char *punct, const char *text)
{
    return punct != nullptr && strcmp(punct, text) == 0;
}

static bool punct_in(const char *punct, const char *const *set)
{
    for (; *set != nullptr; set++)
        if (punct_is(punct, *set)) return true;
    return false;
}

/* After a ')', a pattern continues with an edge or with a juxtaposed path group that starts with '(('. */
static cn_status paren_decision(struct lang_scanner *scan, uint8_t *decision)
{
    static const char *const dash[] = {"-", "~", nullptr};
    static const char *const dash_next[] = {"[", "-", "~", ">", "->", "-[", "--", "-->", nullptr};
    static const char *const lt_next[] = {"-", "~", "--", "-[", nullptr};
    static const char *const joined[] = {"->", "-[", "--", "-->", "<-", "<--", "<-[", "~[", "~>", "<~", nullptr};
    uint64_t saved = scan->pos, work = scan->work;
    const char *punct[SCAN_AHEAD_TOKENS] = {nullptr, nullptr};
    struct lang_token token;
    for (uint32_t i = 0; i < SCAN_AHEAD_TOKENS; i++) CN_TRY(scan_token(scan, &token, &punct[i]));
    scan->pos = saved;
    scan->work = work;
    bool edge = (punct_in(punct[0], dash) && punct_in(punct[1], dash_next)) || punct_in(punct[0], joined) ||
                (punct_is(punct[0], "<") && punct_in(punct[1], lt_next));
    bool group = punct_is(punct[0], "(") && punct_is(punct[1], "(");
    *decision = edge || group ? LANG_PAREN_PATTERN : LANG_PAREN_EXPRESSION;
    return CN_OK;
}

/* Whether the text after a '(' can only start an expression: a number, a string or a sign, or a name followed by an
 * operator, a property, a call or an index, none of which a node pattern holds. So `(n.x) < -3` compares. */
static cn_status paren_content_expression(struct lang_scanner *scan, bool *expression)
{
    static const char *const after_name[] = {".", "+",  "-",  "*",  "/", "%", "^",    "<",
                                             ">", "<=", ">=", "<>", "(", "[", nullptr};
    uint64_t saved = scan->pos, work = scan->work;
    const char *punct[2] = {nullptr, nullptr};
    struct lang_token first, second;
    CN_TRY(scan_token(scan, &first, &punct[0]));
    CN_TRY(scan_token(scan, &second, &punct[1]));
    scan->pos = saved;
    scan->work = work;
    *expression = first.kind == LANG_TOK_INTEGER || first.kind == LANG_TOK_FLOAT || first.kind == LANG_TOK_STRING ||
                  punct_is(punct[0], "-") || punct_is(punct[0], "+") ||
                  (first.kind == LANG_TOK_NAME && punct_in(punct[1], after_name));
    return CN_OK;
}

/* Decides every '(' between the one just scanned and its matching ')' in one pass; one is never closed, so it is an
 * expression. A stack entry is the ordinal of an open '(', its top bit set when its content is an expression. */
static cn_status paren_scan_ahead(struct lang_scanner *scan, uint64_t first)
{
    if (!scan->parens_open) {
        CN_TRY(pc_array_open(&scan->parens, scan->ctx, 1, 64));
        scan->parens_open = 1;
    }
    struct pc_stack open = {0};
    CN_TRY(pc_stack_open(&open, scan->ctx, sizeof(uint64_t)));
    const uint64_t expression_bit = 1ull << 63;
    uint64_t saved = scan->pos, work = scan->work, ordinal = first + 1, entry = first;
    bool expression = false;
    cn_status status = paren_content_expression(scan, &expression);
    if (expression) entry |= expression_bit;
    if (status == CN_OK) status = pc_stack_push(&open, &entry);
    while (status == CN_OK) {
        struct lang_token token;
        const char *punct = nullptr;
        status = scan_token(scan, &token, &punct);
        if (status != CN_OK || token.kind == LANG_TOK_END) break;
        if (punct_is(punct, "(")) {
            entry = ordinal++;
            status = paren_content_expression(scan, &expression);
            if (expression) entry |= expression_bit;
            if (status == CN_OK) status = pc_stack_push(&open, &entry);
        } else if (punct_is(punct, ")")) {
            uint64_t closed = 0;
            uint8_t decision = LANG_PAREN_EXPRESSION;
            status = pc_stack_pop(&open, &closed);
            if (status == CN_OK && !(closed & expression_bit)) status = paren_decision(scan, &decision);
            closed &= ~expression_bit;
            if (status == CN_OK) status = pc_array_set(&scan->parens, closed, &decision);
            if (status == CN_OK && closed == first) break;
        }
    }
    pc_stack_close(&open);
    CN_TRY(status);
    scan->paren_decided = ordinal;
    scan->pos = saved;
    scan->work = work;
    return CN_OK;
}

cn_status lang_scan_next(struct lang_scanner *scan, struct lang_token *out)
{
    CN_TRY(scan_ready(scan));
    const char *punct = nullptr;
    CN_TRY(scan_token(scan, out, &punct));
    if (punct_is(punct, "(") && scan_flag(scan, LANG_SCAN_PAREN_DECIDE)) {
        uint64_t ordinal = scan->paren_next++;
        if (ordinal >= scan->paren_decided) CN_TRY(paren_scan_ahead(scan, ordinal));
        uint8_t decision = 0;
        CN_TRY(pc_array_get(&scan->parens, ordinal, &decision));
        out->paren = decision == 0 ? LANG_PAREN_EXPRESSION : decision;
    }
    return CN_OK;
}

cn_status lang_scan_skip_space(struct lang_scanner *scan, uint64_t *pos)
{
    CN_TRY(scan_ready(scan));
    bool blank = false;
    CN_TRY(scan_skip(scan, &blank));
    *pos = scan->pos;
    return CN_OK;
}

void lang_scan_set_pos(struct lang_scanner *scan, uint64_t pos)
{
    CN_ASSERT(pos <= scan->text.len);
    scan->pos = pos;
}

cn_status lang_scan_read(struct lang_scanner *scan, uint64_t pos, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    CN_TRY(scan_ready(scan));
    *n = 0;
    while (*n < cap) {
        const uint8_t *bytes = nullptr;
        uint32_t want = cap - *n < LANG_WINDOW_BYTES ? cap - *n : LANG_WINDOW_BYTES, have = 0;
        CN_TRY(scan_need(scan, pos + *n, want, &bytes, &have));
        if (have == 0) break;
        memcpy(dst + *n, bytes, have);
        *n += have;
    }
    return CN_OK;
}

/* The prepass. The spans are arena objects, listed in the order of text; the view reads the raw bytes between spans. */

static cn_status span_get(struct lang_scanner *scan, uint64_t index, struct scan_span *out)
{
    plan_ref ref = 0;
    CN_TRY(plan_list_get(scan->arena, scan->spans, index, &ref));
    return plan_arena_read(scan->arena, ref, out, sizeof *out);
}

/* The number of spans whose view offset is at most pos. */
static cn_status span_rank(struct lang_scanner *scan, uint64_t pos, uint64_t *rank)
{
    uint64_t low = 0, high = scan->span_count;
    while (low < high) {
        uint64_t mid = low + (high - low) / 2;
        struct scan_span span;
        CN_TRY(span_get(scan, mid, &span));
        if (span.view_off <= pos)
            low = mid + 1;
        else
            high = mid;
    }
    *rank = low;
    return CN_OK;
}

cn_status lang_scan_raw_pos(struct lang_scanner *scan, uint64_t pos, uint64_t *raw)
{
    *raw = pos;
    if (scan->span_count == 0) return CN_OK;
    uint64_t rank = 0;
    CN_TRY(span_rank(scan, pos, &rank));
    if (rank == 0) return CN_OK;
    struct scan_span span;
    CN_TRY(span_get(scan, rank - 1, &span));
    *raw = pos < span.view_off + span.view_len ? span.raw_off
                                               : span.raw_off + span.raw_len + (pos - span.view_off - span.view_len);
    return CN_OK;
}

static cn_status view_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct lang_scanner *scan = src->ctx;
    CN_ASSERT(off <= src->len);
    *n = 0;
    uint64_t rank = 0;
    CN_TRY(span_rank(scan, off, &rank));
    struct scan_span span = {0};
    if (rank > 0) CN_TRY(span_get(scan, rank - 1, &span));
    // Within a replaced code point, its remaining bytes first.
    while (rank > 0 && off + *n < span.view_off + span.view_len && *n < cap) {
        dst[*n] = span.utf8[off + *n - span.view_off];
        (*n)++;
    }
    while (*n < cap && off + *n < src->len) {
        uint64_t pos = off + *n;
        uint64_t raw = rank == 0 ? pos : span.raw_off + span.raw_len + (pos - span.view_off - span.view_len);
        struct scan_span next = {0};
        bool more = rank < scan->span_count;
        if (more) CN_TRY(span_get(scan, rank, &next));
        uint64_t gap_end = more ? next.view_off : src->len;
        if (pos < gap_end) {
            uint64_t left = gap_end - pos;
            uint32_t want = left < cap - *n ? (uint32_t)left : cap - *n, got = 0;
            CN_TRY(scan->raw.read_at(&scan->raw, raw, dst + *n, want, &got));
            if (got == 0) return base_error_set(scan->ctx->error, CN_ERR_IO, 0, "statement text ended early");
            *n += got;
            continue;
        }
        for (uint32_t i = 0; i < next.view_len && *n < cap; i++) dst[(*n)++] = next.utf8[i];
        span = next;
        rank++;
    }
    return CN_OK;
}

/* One pass over the raw text: \u and \U escapes outside strings, IRIs and comments become spans. A malformed escape
 * stays as it is, and the scanner rejects its backslash. */
static cn_status prepass(struct lang_scanner *scan)
{
    CN_ASSERT(scan->arena != nullptr);
    uint64_t shrink = 0, pos = 0;
    int32_t quote = 0;
    uint32_t width = 0;
    bool comment = false;
    while (pos < scan->text.len) {
        if ((pos & (SCAN_CANCEL_BYTES - 1)) == 0) CN_TRY(check_cancel(scan));
        int32_t chr = 0;
        CN_TRY(scan_at(scan, pos, &chr));
        if (comment) {
            comment = chr != '\n' && chr != '\r';
            pos++;
            continue;
        }
        if (quote != 0) {
            if (chr == '\\') {
                pos += 2;
                continue;
            }
            int32_t chr1 = 0, chr2 = 0;
            CN_TRY(scan_at(scan, pos + 1, &chr1));
            CN_TRY(scan_at(scan, pos + 2, &chr2));
            if (chr == quote && (width == 1 || (chr1 == quote && chr2 == quote))) {
                pos += width;
                quote = 0;
                continue;
            }
            pos++;
            continue;
        }
        if (chr == '#') {
            comment = true;
            pos++;
            continue;
        }
        if (chr == '\'' || chr == '"') {
            quote = chr;
            CN_TRY(quote_width(scan, pos, chr, &width));
            pos += width;
            continue;
        }
        if (chr == '<') {
            uint64_t saved = scan->pos;
            bool found = false;
            scan->pos = pos;
            CN_TRY(scan_iri(scan, &found));
            pos = found ? scan->pos : pos + 1;
            scan->pos = saved;
            continue;
        }
        int32_t u_chr = 0;
        if (chr == '\\') CN_TRY(scan_at(scan, pos + 1, &u_chr));
        if (chr != '\\' || (u_chr != 'u' && u_chr != 'U')) {
            pos++;
            continue;
        }
        uint32_t digits = u_chr == 'u' ? 4 : 8, value = 0, count = 0;
        CN_TRY(hex_run(scan, pos + 2, digits, &value, &count));
        if (count != digits || !valid_scalar(value)) {
            pos++;
            continue;
        }
        struct scan_span span = {.raw_off = pos, .view_off = pos - shrink, .raw_len = (uint8_t)(2 + digits)};
        span.view_len = (uint8_t)base_utf8_put(value, span.utf8);
        plan_ref ref = 0;
        void *ptr = nullptr;
        CN_TRY(plan_arena_alloc(scan->arena, sizeof span, &ref));
        CN_TRY(plan_arena_pin(scan->arena, ref, &ptr));
        memcpy(ptr, &span, sizeof span);
        plan_arena_unpin(scan->arena, ref);
        CN_TRY(plan_list_append(scan->arena, &scan->spans, ref));
        scan->span_count++;
        shrink += span.raw_len - span.view_len;
        pos += span.raw_len;
    }
    if (scan->span_count == 0) return CN_OK;
    scan->text = (struct base_src){.len = scan->raw.len - shrink, .read_at = view_read_at, .ctx = scan};
    scan->window_start = 0;
    scan->window_len = 0;
    return CN_OK;
}

/* Decoded bytes go to dst from byte skip onward. It is full once cap of them are written, if stop is set. */
struct text_out {
    uint8_t *dst;
    uint32_t cap;
    bool stop;
    uint64_t skip;
    uint64_t len;
};

static void out_byte(struct text_out *out, uint8_t byte)
{
    if (out->len >= out->skip && out->len - out->skip < out->cap) out->dst[out->len - out->skip] = byte;
    out->len++;
}

static void out_cp(struct text_out *out, uint32_t code_point)
{
    uint8_t bytes[4];
    uint32_t n = base_utf8_put(code_point, bytes);
    for (uint32_t i = 0; i < n; i++) out_byte(out, bytes[i]);
}

static bool out_full(const struct text_out *out)
{
    return out->stop && out->len >= out->skip + out->cap;
}

/* The value of a GraphQL block string: the common indentation is removed from every line but the first, blank first and
 * last lines are dropped, lines are joined with \n, and \""" is read as """. The first pass finds the indentation and
 * the lines to keep. The second pass writes, starting from state when it holds a later point of that pass. */
static cn_status block_text(struct lang_scanner *scan, uint64_t pos, uint64_t end, struct text_out *out,
                            struct lang_text_resume *state)
{
    if (state->pos == 0) {
        uint64_t indent = UINT64_MAX, first = UINT64_MAX, last = 0, line = 0, lead = 0;
        bool content = false;
        for (uint64_t i = pos; i <= end;) {
            int32_t chr = -1;
            if (i < end) CN_TRY(scan_at(scan, i, &chr));
            if (chr == -1 || chr == '\n' || chr == '\r') {
                if (content) {
                    if (line > 0 && lead < indent) indent = lead;
                    if (first == UINT64_MAX) first = line;
                    last = line;
                }
                if (chr == -1) break;
                int32_t next_chr = 0;
                CN_TRY(scan_at(scan, i + 1, &next_chr));
                i += chr == '\r' && next_chr == '\n' ? 2 : 1;
                line++;
                lead = 0;
                content = false;
                continue;
            }
            if (!content && (chr == ' ' || chr == '\t'))
                lead++;
            else
                content = true;
            bool is_escape = false;
            if (chr == '\\') CN_TRY(block_escape(scan, i, &is_escape));
            i += is_escape ? 4 : 1;
        }
        *state = (struct lang_text_resume){.pos = pos, .indent = indent, .first = first, .last = last};
    }
    if (state->first == UINT64_MAX) return CN_OK;
    for (uint64_t i = state->pos; i < end && !out_full(out);) {
        struct lang_text_resume unit = *state;
        unit.pos = i;
        unit.out = out->len;
        int32_t chr = 0;
        CN_TRY(scan_at(scan, i, &chr));
        if (chr == '\n' || chr == '\r') {
            int32_t next_chr = 0;
            CN_TRY(scan_at(scan, i + 1, &next_chr));
            i += chr == '\r' && next_chr == '\n' ? 2 : 1;
            state->line++;
            state->lead = 0;
            state->content = 0;
            if (state->line > state->first && state->line <= state->last) out_byte(out, '\n');
        } else {
            bool space = !state->content && (chr == ' ' || chr == '\t');
            if (space)
                state->lead++;
            else
                state->content = 1;
            bool is_escape = false;
            if (chr == '\\') CN_TRY(block_escape(scan, i, &is_escape));
            bool cut = space && state->line > 0 && state->lead <= state->indent;
            if (state->line >= state->first && state->line <= state->last && !cut) {
                if (is_escape)
                    for (int rep = 0; rep < 3; rep++) out_byte(out, '"');
                else
                    out_byte(out, (uint8_t)chr);
            }
            i += is_escape ? 4 : 1;
        }
        state->pos = i;
        state->out = out->len;
        if (out_full(out)) *state = unit;
    }
    return CN_OK;
}

/* Decodes the content of the token into out, starting from state when it holds a later point of the same token. */
static cn_status token_decode(struct lang_scanner *scan, const struct lang_token *token, struct text_out *out,
                              struct lang_text_resume *state)
{
    uint64_t pos = token->offset, end = token->offset + token->len;
    int32_t quote = -1;
    uint32_t width = 1;
    if (token->kind == LANG_TOK_PARAMETER || token->kind == LANG_TOK_VARIABLE) pos++;
    int32_t chr = 0;
    CN_TRY(scan_at(scan, pos, &chr));
    if (token->kind == LANG_TOK_IRI) {
        pos++;
        end--;
    } else if (token->kind == LANG_TOK_STRING ||
               ((token->kind == LANG_TOK_QUOTED_NAME || token->kind == LANG_TOK_PARAMETER) && chr == '`')) {
        quote = chr;
        CN_TRY(quote_width(scan, pos, quote, &width));
        pos += width;
        end -= width;
    }
    if (width == 3 && scan_flag(scan, LANG_SCAN_ESCAPE_GRAPHQL)) return block_text(scan, pos, end, out, state);
    bool escapes = token->kind == LANG_TOK_STRING || token->kind == LANG_TOK_IRI;
    bool fold = token->kind == LANG_TOK_NAME && scan_flag(scan, LANG_SCAN_NAMES_FOLD);
    if (state->pos != 0) pos = state->pos;
    uint64_t steps = 0;
    while (pos < end && !out_full(out)) {
        if ((++steps & (SCAN_CANCEL_BYTES - 1)) == 0) CN_TRY(check_cancel(scan));
        uint64_t unit_pos = pos, unit_out = out->len;
        CN_TRY(scan_at(scan, pos, &chr));
        if (chr == quote && width == 1) {
            // Inside the token, a quote is always the first of a doubled pair.
            out_byte(out, (uint8_t)chr);
            pos += 2;
        } else if (chr == '\\' && escapes) {
            uint32_t span = 0;
            int64_t code_point = 0;
            CN_TRY(scan_escape(scan, pos, &span, &code_point));
            if (code_point >= 0) out_cp(out, (uint32_t)code_point);
            pos += span;
        } else {
            uint32_t code_point = 0, n = 0;
            CN_TRY(scan_cp_at(scan, pos, &code_point, &n));
            if (fold) {
                out_cp(out, base_ucd_fold(code_point));
            } else {
                const uint8_t *bytes = nullptr;
                uint32_t have = 0;
                CN_TRY(scan_need(scan, pos, n, &bytes, &have));
                for (uint32_t i = 0; i < have; i++) out_byte(out, bytes[i]);
            }
            pos += n;
        }
        // The next piece starts at the unit that crossed the end of this one.
        state->pos = out_full(out) ? unit_pos : pos;
        state->out = out_full(out) ? unit_out : out->len;
    }
    return CN_OK;
}

cn_status lang_token_text(struct lang_scanner *scan, const struct lang_token *token, uint8_t *dst, uint32_t cap,
                          uint64_t *len)
{
    struct text_out out = {.dst = dst, .cap = cap};
    struct lang_text_resume state = {0};
    *len = 0;
    CN_TRY(token_decode(scan, token, &out, &state));
    *len = out.len;
    return CN_OK;
}

cn_status lang_token_text_at(struct lang_scanner *scan, const struct lang_token *token, uint64_t off, uint8_t *dst,
                             uint32_t cap, uint32_t *n)
{
    *n = 0;
    if (cap == 0) return CN_OK;
    struct lang_text_resume *state = &scan->resume;
    if (state->token != token->offset + 1 || state->out > off) *state = (struct lang_text_resume){0};
    struct text_out out = {.dst = dst, .cap = cap, .stop = true, .skip = off, .len = state->out};
    CN_TRY(token_decode(scan, token, &out, state));
    state->token = token->offset + 1;
    if (out.len > off) *n = (uint32_t)(out.len - off < cap ? out.len - off : cap);
    return CN_OK;
}

static cn_status token_src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct lang_token_source *text = src->ctx;
    if (!text->raw) return lang_token_text_at(text->scanner, &text->token, off, dst, cap, n);
    const uint32_t want = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    return lang_scan_read(text->scanner, text->token.offset + off, dst, want, n);
}

cn_status lang_token_src(struct lang_token_source *text, struct base_src *out)
{
    *out = (struct base_src){.len = text->token.len, .read_at = token_src_read, .ctx = text};
    return text->raw ? CN_OK : lang_token_text(text->scanner, &text->token, nullptr, 0, &out->len);
}

bool lang_token_is(struct lang_scanner *scan, const struct lang_token *token, const char *word)
{
    const size_t n = strlen(word);
    uint8_t text[32];
    uint64_t len = 0;
    if ((token->kind != LANG_TOK_NAME && token->kind < LANG_TOK_KEYWORD) || n > sizeof text) return false;
    if (lang_token_text(scan, token, text, sizeof text, &len) != CN_OK || len != n) return false;
    for (size_t i = 0; i < n; i++)
        if ((text[i] | 0x20) != (word[i] | 0x20)) return false;
    return true;
}
