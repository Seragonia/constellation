/* The SPARQL term scanner: prefixed names, keywords, blank node labels, language tags, numbers, NIL and ANON. IRIs,
 * strings, variables and punctuation come from the core scanner. */
#include "sparql_internal.h"

const struct lang_scan_table sparql_scan_table = SPARQL_SCAN_TABLE;

cn_status sparql_error(struct lang_scanner *scanner, cn_status code, uint32_t detail, uint8_t diag, uint64_t pos,
                       const char *message)
{
    struct base_error *error = scanner->ctx->error;
    uint64_t raw = pos;
    // The position names the original text; a failed mapping keeps the view offset rather than hide the error.
    if (lang_scan_raw_pos(scanner, pos, &raw) != CN_OK) raw = pos;
    (void)base_error_set(error, code, detail, message);
    if (error != nullptr) {
        error->position = raw;
        error->phase = CN_PHASE_COMPILE;
        base_error_set_diag(error, diag, (cn_slice){nullptr, 0});
    }
    return code;
}

cn_status sparql_syntax_error(struct lang_scanner *scanner, uint32_t detail, uint64_t pos, const char *message)
{
    return sparql_error(scanner, CN_ERR_SYNTAX, detail, CN_DIAG_SYNTAX, pos, message);
}

cn_status sparql_read_cp(struct sparql_reader *reader, uint64_t pos, uint32_t *code_point, uint32_t *n)
{
    *code_point = 0;
    *n = 0;
    if (pos < reader->start || pos - reader->start > reader->len || reader->len - (pos - reader->start) < 4) {
        uint32_t got = 0;
        CN_TRY(lang_scan_read(reader->scanner, pos, reader->bytes, SPARQL_READ_BYTES, &got));
        reader->start = pos;
        reader->len = got;
    }
    uint32_t offset = (uint32_t)(pos - reader->start);
    if (offset == reader->len) return CN_OK;
    *n = (uint32_t)base_utf8_next(reader->bytes + offset, reader->len - offset, code_point);
    if (*n == 0) return sparql_syntax_error(reader->scanner, LANG_DETAIL_INVALID_UTF8, pos, "invalid UTF-8");
    return CN_OK;
}

bool sparql_is_pn_chars_base(uint32_t code_point)
{
    if (code_point < 0x80) return (code_point >= 'A' && code_point <= 'Z') || (code_point >= 'a' && code_point <= 'z');
    return (code_point >= 0xC0 && code_point <= 0xD6) || (code_point >= 0xD8 && code_point <= 0xF6) ||
           (code_point >= 0xF8 && code_point <= 0x2FF) || (code_point >= 0x370 && code_point <= 0x37D) ||
           (code_point >= 0x37F && code_point <= 0x1FFF) || (code_point >= 0x200C && code_point <= 0x200D) ||
           (code_point >= 0x2070 && code_point <= 0x218F) || (code_point >= 0x2C00 && code_point <= 0x2FEF) ||
           (code_point >= 0x3001 && code_point <= 0xD7FF) || (code_point >= 0xF900 && code_point <= 0xFDCF) ||
           (code_point >= 0xFDF0 && code_point <= 0xFFFD) || (code_point >= 0x10000 && code_point <= 0xEFFFF);
}

static bool is_digit(uint32_t code_point)
{
    return code_point >= '0' && code_point <= '9';
}

static bool is_pn_chars_u(uint32_t code_point)
{
    return code_point == '_' || sparql_is_pn_chars_base(code_point);
}

bool sparql_is_pn_chars(uint32_t code_point)
{
    return is_pn_chars_u(code_point) || code_point == '-' || is_digit(code_point) || code_point == 0xB7 ||
           (code_point >= 0x300 && code_point <= 0x36F) || code_point == 0x203F || code_point == 0x2040;
}

static bool is_hex(uint32_t code_point)
{
    return is_digit(code_point) || (code_point >= 'A' && code_point <= 'F') || (code_point >= 'a' && code_point <= 'f');
}

static bool is_alpha(uint32_t code_point)
{
    return (code_point >= 'A' && code_point <= 'Z') || (code_point >= 'a' && code_point <= 'z');
}

/* PN_LOCAL_ESC: the characters a backslash may escape in a local name. */
static bool is_local_escape(uint32_t code_point)
{
    return code_point < 0x80 && code_point != 0 && strchr("_~.-!$&'()*+,;=/?#@%", (int)code_point) != nullptr;
}

enum : uint64_t { SCAN_CANCEL_BYTES = 1u << 20 };

/* Scans the code points of one term; checks cancellation every MiB of a long one. */
struct term_scan {
    struct sparql_parse *parse;
    uint64_t pos;
    uint64_t since_check;
    uint32_t code_point;
    uint32_t n;
};

static cn_status term_peek(struct term_scan *scan)
{
    return sparql_read_cp(&scan->parse->reader, scan->pos, &scan->code_point, &scan->n);
}

static cn_status term_take(struct term_scan *scan)
{
    scan->pos += scan->n;
    scan->since_check += scan->n;
    if (scan->since_check >= SCAN_CANCEL_BYTES) {
        scan->since_check = 0;
        const _Atomic(uint32_t) *cancel = scan->parse->ctx->cancel;
        if (cancel != nullptr && *cancel != 0)
            return base_error_set(scan->parse->ctx->error, CN_ERR_CANCELLED, 0, "statement cancelled");
    }
    return term_peek(scan);
}

static cn_status sparql12_refuse(struct sparql_parse *parse, uint64_t pos, const char *message)
{
    return sparql_error(parse->scanner, CN_ERR_UNSUPPORTED, LANG_DETAIL_UNEXPECTED_SYNTAX, CN_DIAG_UNSUPPORTED, pos,
                        message);
}

/* (PN_CHARS | '.')* PN_CHARS after the first character: the end leaves trailing dots out. With local, also ':', the
 * percent escapes and the backslash escapes of PN_LOCAL. */
static cn_status scan_name_tail(struct term_scan *scan, bool local, uint64_t *end)
{
    *end = scan->pos;
    for (;;) {
        if (sparql_is_pn_chars(scan->code_point) || (local && scan->code_point == ':')) {
            CN_TRY(term_take(scan));
            *end = scan->pos;
        } else if (scan->code_point == '.' && scan->n != 0) {
            CN_TRY(term_take(scan));
        } else if (local && scan->code_point == '%') {
            uint64_t offset = scan->pos;
            CN_TRY(term_take(scan));
            for (uint32_t i = 0; i < 2; i++) {
                if (!is_hex(scan->code_point))
                    return sparql_syntax_error(scan->parse->scanner, LANG_DETAIL_UNEXPECTED_SYNTAX, offset,
                                               "'%' in a local name needs two hexadecimal digits");
                CN_TRY(term_take(scan));
            }
            *end = scan->pos;
        } else if (local && scan->code_point == '\\') {
            uint64_t offset = scan->pos;
            CN_TRY(term_take(scan));
            if (!is_local_escape(scan->code_point))
                return sparql_syntax_error(scan->parse->scanner, LANG_DETAIL_UNEXPECTED_SYNTAX, offset,
                                           "invalid escape in a local name");
            CN_TRY(term_take(scan));
            *end = scan->pos;
        } else {
            return CN_OK;
        }
    }
}

/* The local part of a prefixed name, from the character after ':'; *end == start when it is empty. */
static cn_status scan_local(struct term_scan *scan, uint64_t *end)
{
    *end = scan->pos;
    if (!(is_pn_chars_u(scan->code_point) || scan->code_point == ':' || is_digit(scan->code_point) ||
          scan->code_point == '%' || scan->code_point == '\\'))
        return CN_OK;
    if (scan->code_point == '%' || scan->code_point == '\\') return scan_name_tail(scan, true, end);
    CN_TRY(term_take(scan));
    return scan_name_tail(scan, true, end);
}

static int keyword_compare(const uint8_t *word, uint32_t len, const char *keyword)
{
    for (uint32_t i = 0; i < len; i++) {
        uint8_t word_byte = word[i] >= 'a' && word[i] <= 'z' ? (uint8_t)(word[i] - 32) : word[i];
        uint8_t keyword_byte = (uint8_t)keyword[i];
        if (keyword_byte == 0 || word_byte != keyword_byte) return keyword_byte == 0 ? 1 : word_byte - keyword_byte;
    }
    return keyword[len] == 0 ? 0 : -1;
}

enum : uint32_t { KEYWORD_MAX = 16 };

/* A word with no ':' after it: 'a', or a keyword in any case. */
static cn_status word_kind(struct sparql_parse *parse, uint64_t start, uint64_t end, uint16_t *kind)
{
    *kind = 0;
    uint8_t word[KEYWORD_MAX];
    uint32_t len = 0;
    if (end - start <= KEYWORD_MAX) CN_TRY(lang_scan_read(parse->scanner, start, word, (uint32_t)(end - start), &len));
    if (len == 1 && word[0] == 'a') {
        *kind = SPARQL_T_A;
        return CN_OK;
    }
    uint32_t low = 0, high = SPARQL_KEYWORD_COUNT;
    while (len != 0 && low < high) {
        uint32_t mid = low + (high - low) / 2;
        int cmp = keyword_compare(word, len, sparql_keywords[mid].text);
        if (cmp == 0) {
            *kind = sparql_keywords[mid].token;
            return CN_OK;
        }
        if (cmp < 0)
            high = mid;
        else
            low = mid + 1;
    }
    static const char *const sparql12_words[] = {"VERSION", "TRIPLE",  "ISTRIPLE", "SUBJECT",    "PREDICATE",
                                                 "OBJECT",  "LANGDIR", "HASLANG",  "HASLANGDIR", "STRLANGDIR"};
    for (uint32_t i = 0; len != 0 && i < sizeof sparql12_words / sizeof sparql12_words[0]; i++)
        if (keyword_compare(word, len, sparql12_words[i]) == 0)
            return sparql12_refuse(parse, start, "SPARQL 1.2 keywords and functions are not supported");
    return sparql_syntax_error(parse->scanner, LANG_DETAIL_UNEXPECTED_SYNTAX, start, "unknown word: not a keyword");
}

/* SPARQL 1.2 syntax: triple terms '<<', annotations '{|', reifiers '~'. A '<<' that is '<' then an IRI stays 1.1. */
static cn_status sparql12_check(struct term_scan *scan, uint64_t start)
{
    uint32_t first = scan->code_point;
    CN_TRY(term_take(scan));
    if (first == '~') return sparql12_refuse(scan->parse, start, "SPARQL 1.2 reifiers '~' are not supported");
    if (first == '{') {
        if (scan->code_point == '|')
            return sparql12_refuse(scan->parse, start, "SPARQL 1.2 annotations '{|' are not supported");
        return CN_OK;
    }
    if (scan->code_point != '<') return CN_OK;
    CN_TRY(term_take(scan));
    while (scan->n != 0 && scan->code_point != '>') {
        if (scan->code_point <= 0x20 ||
            (scan->code_point < 0x80 && strchr("<\"{}|^`\\", (int)scan->code_point) != nullptr))
            break;
        CN_TRY(term_take(scan));
    }
    if (scan->n != 0 && scan->code_point == '>') return CN_OK;
    return sparql12_refuse(scan->parse, start, "SPARQL 1.2 triple terms '<<' are not supported");
}

/* INTEGER, DECIMAL or DOUBLE from t->pos; sign is 0, 1 for '+' or 2 for '-' already taken. *kind is 0 when no number
 * starts here. */
static cn_status scan_number(struct term_scan *scan, uint32_t sign, uint16_t *kind, uint64_t *end)
{
    static const uint16_t kinds[3][3] = {
        {LANG_TOK_INTEGER, SPARQL_T_DECIMAL, SPARQL_T_DOUBLE},
        {SPARQL_T_INTEGER_POSITIVE, SPARQL_T_DECIMAL_POSITIVE, SPARQL_T_DOUBLE_POSITIVE},
        {SPARQL_T_INTEGER_NEGATIVE, SPARQL_T_DECIMAL_NEGATIVE, SPARQL_T_DOUBLE_NEGATIVE},
    };
    *kind = 0;
    uint64_t whole = 0, fraction = 0;
    while (is_digit(scan->code_point)) {
        CN_TRY(term_take(scan));
        whole++;
    }
    *end = scan->pos;
    uint64_t dot = scan->pos;
    if (scan->code_point == '.') {
        CN_TRY(term_take(scan));
        while (is_digit(scan->code_point)) {
            CN_TRY(term_take(scan));
            fraction++;
        }
    }
    if ((scan->code_point == 'e' || scan->code_point == 'E') && whole + fraction != 0) {
        uint64_t exponent_at = scan->pos;
        CN_TRY(term_take(scan));
        if (scan->code_point == '+' || scan->code_point == '-') CN_TRY(term_take(scan));
        if (is_digit(scan->code_point)) {
            while (is_digit(scan->code_point)) CN_TRY(term_take(scan));
            *kind = kinds[sign][2];
            *end = scan->pos;
            return CN_OK;
        }
        // No exponent digits: the number ends before the 'e', which then starts a word.
        *end = fraction != 0 ? exponent_at : dot;
        *kind = fraction != 0 ? kinds[sign][1] : (whole != 0 ? kinds[sign][0] : 0);
        return CN_OK;
    }
    if (fraction != 0) {
        *kind = kinds[sign][1];
        *end = scan->pos;
    } else if (whole != 0) {
        *kind = kinds[sign][0];
        *end = dot;
    }
    return CN_OK;
}

static void token_set(struct lang_token *out, uint16_t kind, uint64_t start, uint64_t end)
{
    *out = (struct lang_token){.kind = kind, .offset = start, .len = end - start};
}

cn_status sparql_scan_next(struct sparql_parse *parse, struct lang_token *out)
{
    *out = (struct lang_token){0};
    uint64_t start = 0;
    CN_TRY(lang_scan_skip_space(parse->scanner, &start));
    struct term_scan scan = {.parse = parse, .pos = start};
    CN_TRY(term_peek(&scan));
    uint32_t first = scan.code_point;
    uint64_t end = start;
    uint16_t kind = 0;
    if (scan.n == 0) return lang_scan_next(parse->scanner, out);
    if (first == '_' || first == ':' || sparql_is_pn_chars_base(first)) {
        if (first == '_') {
            CN_TRY(term_take(&scan));
            if (scan.code_point != ':')
                return sparql_syntax_error(parse->scanner, LANG_DETAIL_UNEXPECTED_SYNTAX, start,
                                           "'_' starts a blank node label '_:name'");
            CN_TRY(term_take(&scan));
            if (!(is_pn_chars_u(scan.code_point) || is_digit(scan.code_point)))
                return sparql_syntax_error(parse->scanner, LANG_DETAIL_UNEXPECTED_SYNTAX, start,
                                           "a blank node label needs a name after '_:'");
            CN_TRY(term_take(&scan));
            CN_TRY(scan_name_tail(&scan, false, &end));
            kind = SPARQL_T_BLANK_NODE_LABEL;
        } else {
            uint64_t prefix_end = start;
            if (first != ':') {
                CN_TRY(term_take(&scan));
                CN_TRY(scan_name_tail(&scan, false, &prefix_end));
            }
            scan.pos = prefix_end;
            CN_TRY(term_peek(&scan));
            if (scan.code_point == ':') {
                CN_TRY(term_take(&scan));
                CN_TRY(scan_local(&scan, &end));
                kind = end == prefix_end + 1 ? SPARQL_T_PNAME_NS : SPARQL_T_PNAME_LN;
            } else {
                end = prefix_end;
                CN_TRY(word_kind(parse, start, end, &kind));
            }
        }
    } else if (first == '@') {
        CN_TRY(term_take(&scan));
        if (!is_alpha(scan.code_point)) return lang_scan_next(parse->scanner, out);
        while (is_alpha(scan.code_point)) CN_TRY(term_take(&scan));
        end = scan.pos;
        while (scan.code_point == '-') {
            CN_TRY(term_take(&scan));
            if (!(is_alpha(scan.code_point) || is_digit(scan.code_point))) break;
            while (is_alpha(scan.code_point) || is_digit(scan.code_point)) CN_TRY(term_take(&scan));
            end = scan.pos;
        }
        if (scan.code_point == '-')
            return sparql12_refuse(parse, start, "SPARQL 1.2 base directions '--ltr' and '--rtl' are not supported");
        kind = SPARQL_T_LANGTAG;
    } else if (is_digit(first) || first == '.' || first == '+' || first == '-') {
        uint32_t sign = first == '+' ? 1 : first == '-' ? 2 : 0;
        if (sign != 0) CN_TRY(term_take(&scan));
        CN_TRY(scan_number(&scan, sign, &kind, &end));
        if (kind == 0) return lang_scan_next(parse->scanner, out);
    } else if (first == '(' || first == '[') {
        uint64_t after = start + 1;
        lang_scan_set_pos(parse->scanner, after);
        CN_TRY(lang_scan_skip_space(parse->scanner, &after));
        scan.pos = after;
        CN_TRY(term_peek(&scan));
        lang_scan_set_pos(parse->scanner, start);
        if (scan.code_point != (first == '(' ? (uint32_t)')' : (uint32_t)']'))
            return lang_scan_next(parse->scanner, out);
        kind = first == '(' ? SPARQL_T_NIL : SPARQL_T_ANON;
        end = after + 1;
    } else {
        if (first == '<' || first == '{' || first == '~') CN_TRY(sparql12_check(&scan, start));
        return lang_scan_next(parse->scanner, out);
    }
    token_set(out, kind, start, end);
    lang_scan_set_pos(parse->scanner, end);
    return CN_OK;
}
