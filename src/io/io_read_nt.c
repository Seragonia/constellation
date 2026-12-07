/* N-Triples and N-Quads statements (W3C RDF 1.1): each line is checked whole, then its terms go into the batch. */
#include "io_read.h"

#include <string.h>

/* A line's byte at pos, -1 past its end or after a read error, which stays in line->status. */
int io_nt_at(struct io_nt_line *line, uint64_t pos)
{
    if (pos >= line->len || line->status != CN_OK) return -1;
    if (line->mem != nullptr) return line->mem[pos];
    if (pos < line->buf_pos || pos >= line->buf_pos + line->buf_len) {
        uint64_t want = line->len - pos < sizeof line->buf ? line->len - pos : sizeof line->buf;
        line->buf_pos = pos;
        line->buf_len = 0;
        while (line->buf_len < want) {
            uint32_t got = 0;
            cn_status status = tmp_stream_read_at(line->stream, line->off + pos + line->buf_len,
                                                  line->buf + line->buf_len, (uint32_t)(want - line->buf_len), &got);
            if (status == CN_OK && got == 0) status = CN_ERR_CORRUPT_TEMP;
            if (status != CN_OK) {
                line->status = status;
                return -1;
            }
            line->buf_len += got;
        }
    }
    return line->buf[pos - line->buf_pos];
}

/* The well-formed UTF-8 character at pos: its code point and length. */
bool io_nt_char(struct io_nt_line *line, uint64_t pos, uint32_t *cp, uint32_t *len)
{
    static const uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
    int first = io_nt_at(line, pos);
    if (first < 0) return false;
    if (first < 0x80) {
        *cp = (uint32_t)first;
        *len = 1;
        return true;
    }
    uint32_t n = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC2 ? 2 : 0;
    if (n == 0 || first > 0xF4) return false;
    uint32_t value = (uint32_t)first & (0x3Fu >> (n - 1));
    for (uint32_t i = 1; i < n; i++) {
        int next = io_nt_at(line, pos + i);
        if (next < 0 || (next & 0xC0) != 0x80) return false;
        value = value << 6 | ((uint32_t)next & 0x3F);
    }
    if (value < least[n] || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) return false;
    *cp = value;
    *len = n;
    return true;
}

static int hex_value(int digit)
{
    if (digit >= '0' && digit <= '9') return digit - '0';
    if ((digit | 0x20) >= 'a' && (digit | 0x20) <= 'f') return (digit | 0x20) - 'a' + 10;
    return -1;
}

/* \uXXXX or \UXXXXXXXX at pos, the backslash, giving a Unicode scalar value. */
static bool nt_uchar(struct io_nt_line *line, uint64_t pos, uint32_t *cp, uint32_t *len)
{
    int kind = io_nt_at(line, pos + 1);
    uint32_t digits = kind == 'u' ? 4 : kind == 'U' ? 8 : 0;
    if (digits == 0) return false;
    uint32_t value = 0;
    for (uint32_t i = 0; i < digits; i++) {
        int digit = hex_value(io_nt_at(line, pos + 2 + i));
        if (digit < 0) return false;
        value = value << 4 | (uint32_t)digit;
    }
    if (value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) return false;
    *cp = value;
    *len = 2 + digits;
    return true;
}

/* The next character of a term's raw content at pos, an escape decoded: its code point and raw length. */
bool io_nt_unit(struct io_nt_line *line, uint8_t kind, uint64_t pos, uint32_t *cp, uint32_t *len)
{
    if (io_nt_at(line, pos) != '\\') return io_nt_char(line, pos, cp, len);
    if (kind == IO_NT_LITERAL) {
        static const char from[] = "tbnrf\"'\\";
        static const char to[] = "\t\b\n\r\f\"'\\";
        int escaped = io_nt_at(line, pos + 1);
        for (uint32_t i = 0; i < sizeof from - 1; i++)
            if (escaped == from[i]) {
                *cp = (uint8_t)to[i];
                *len = 2;
                return true;
            }
    }
    return kind != IO_NT_BLANK && kind != IO_NT_LANG && nt_uchar(line, pos, cp, len);
}

static uint32_t utf8_len(uint32_t cp)
{
    return cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
}

static cn_status fail(struct io_nt_cursor *cur, const char *reason)
{
    cur->reason = reason;
    return CN_ERR_IMPORT_CORRUPT;
}

static cn_status refuse(struct io_nt_cursor *cur, const char *reason)
{
    cur->reason = reason;
    return CN_ERR_UNSUPPORTED_RDF12;
}

static bool is_alpha(uint32_t cp)
{
    return cp < 0x80 && (cp | 0x20) >= 'a' && (cp | 0x20) <= 'z';
}

cn_status io_nt_iri(struct io_nt_cursor *cur, struct io_nt_term *term, bool *absolute)
{
    struct io_nt_line *line = cur->line;
    uint64_t pos = cur->pos + 1;
    *term = (struct io_nt_term){.kind = IO_NT_IRI, .begin = pos};
    bool in_scheme = true;
    bool has_scheme = false;
    for (;;) {
        int byte = io_nt_at(line, pos);
        if (byte < 0) return fail(cur, "IRI not closed");
        if (byte == '>') break;
        uint32_t cp = 0;
        uint32_t len = 0;
        if (!io_nt_unit(line, IO_NT_IRI, pos, &cp, &len))
            return fail(cur, byte == '\\' ? "bad escape in an IRI" : "invalid UTF-8");
        if (cp <= 0x20 || (cp < 0x80 && strchr("<>\"{}|^`\\", (int)cp) != nullptr))
            return fail(cur, "character not allowed in an IRI");
        if (in_scheme) {
            bool first = pos == term->begin;
            if (cp == ':' && !first) {
                has_scheme = true;
                in_scheme = false;
            } else if (byte == '\\' || !(is_alpha(cp) || (!first && ((cp >= '0' && cp <= '9') || cp == '+' ||
                                                                       cp == '-' || cp == '.')))) {
                in_scheme = false;
            }
        }
        term->decoded += utf8_len(cp);
        pos += len;
    }
    *absolute = has_scheme;
    term->end = pos;
    cur->pos = pos + 1;
    return CN_OK;
}

static cn_status nt_iri(struct io_nt_cursor *cur, struct io_nt_term *term)
{
    bool absolute = false;
    CN_TRY(io_nt_iri(cur, term, &absolute));
    return absolute ? CN_OK : fail(cur, "relative IRI");
}

static bool pn_base(uint32_t c)
{
    return is_alpha(c) || (c >= 0xC0 && c <= 0xD6) || (c >= 0xD8 && c <= 0xF6) || (c >= 0xF8 && c <= 0x2FF) ||
           (c >= 0x370 && c <= 0x37D) || (c >= 0x37F && c <= 0x1FFF) || (c >= 0x200C && c <= 0x200D) ||
           (c >= 0x2070 && c <= 0x218F) || (c >= 0x2C00 && c <= 0x2FEF) || (c >= 0x3001 && c <= 0xD7FF) ||
           (c >= 0xF900 && c <= 0xFDCF) || (c >= 0xFDF0 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0xEFFFF);
}

bool io_pn_u(uint32_t c)
{
    return pn_base(c) || c == '_';
}

bool io_pn_chars(uint32_t c)
{
    return io_pn_u(c) || c == '-' || (c >= '0' && c <= '9') || c == 0xB7 || (c >= 0x300 && c <= 0x36F) ||
           (c >= 0x203F && c <= 0x2040);
}

/* N-Triples lets a label hold ':', Turtle does not. */
static bool pn_u(uint32_t c, bool colon)
{
    return io_pn_u(c) || (colon && c == ':');
}

static bool pn_chars(uint32_t c, bool colon)
{
    return io_pn_chars(c) || (colon && c == ':');
}

cn_status io_nt_blank(struct io_nt_cursor *cur, struct io_nt_term *term, bool colon)
{
    struct io_nt_line *line = cur->line;
    uint64_t pos = cur->pos + 2;
    *term = (struct io_nt_term){.kind = IO_NT_BLANK, .begin = pos};
    uint32_t cp = 0;
    uint32_t len = 0;
    if (!io_nt_char(line, pos, &cp, &len) || !(pn_u(cp, colon) || (cp >= '0' && cp <= '9')))
        return fail(cur, "bad blank node label");
    pos += len;
    uint64_t last = pos;
    while (io_nt_char(line, pos, &cp, &len) && (pn_chars(cp, colon) || cp == '.')) {
        pos += len;
        if (cp != '.') last = pos;
    }
    term->end = last;
    term->decoded = last - term->begin;
    cur->pos = last;
    return CN_OK;
}

/* A literal from the quote at cur->pos, with its language tag or datatype IRI. */
static cn_status nt_literal(struct io_nt_cursor *cur, struct io_nt_term *lexical, struct io_nt_term *datatype,
                            struct io_nt_term *lang)
{
    struct io_nt_line *line = cur->line;
    uint64_t pos = cur->pos + 1;
    *lexical = (struct io_nt_term){.kind = IO_NT_LITERAL, .begin = pos};
    for (;;) {
        int byte = io_nt_at(line, pos);
        if (byte < 0 || byte == '\n' || byte == '\r') return fail(cur, "literal not closed");
        if (byte == '"') break;
        uint32_t cp = 0;
        uint32_t len = 0;
        if (!io_nt_unit(line, IO_NT_LITERAL, pos, &cp, &len))
            return fail(cur, byte == '\\' ? "bad escape in a literal" : "invalid UTF-8");
        lexical->decoded += utf8_len(cp);
        pos += len;
    }
    lexical->end = pos++;
    int next = io_nt_at(line, pos);
    if (next == '^') {
        if (io_nt_at(line, pos + 1) != '^' || io_nt_at(line, pos + 2) != '<') return fail(cur, "bad datatype");
        cur->pos = pos + 2;
        cur->column = 4;
        return nt_iri(cur, datatype);
    }
    cur->pos = pos;
    if (next != '@') return CN_OK;
    cur->column = 5;
    return io_nt_lang(cur, lang);
}

cn_status io_nt_lang(struct io_nt_cursor *cur, struct io_nt_term *lang)
{
    struct io_nt_line *line = cur->line;
    uint64_t pos = cur->pos;
    *lang = (struct io_nt_term){.kind = IO_NT_LANG, .begin = ++pos};
    uint64_t part = 0;
    bool first = true;
    for (;;) {
        int byte = io_nt_at(line, pos);
        bool letter = byte >= 0 && is_alpha((uint32_t)byte);
        if (letter || (!first && byte >= '0' && byte <= '9')) {
            part++;
            pos++;
        } else if (byte == '-' && part > 0) {
            if (io_nt_at(line, pos + 1) == '-') return refuse(cur, "RDF 1.2 base directions are not available");
            first = false;
            part = 0;
            pos++;
        } else {
            break;
        }
    }
    if (part == 0) return fail(cur, "bad language tag");
    lang->end = pos;
    lang->decoded = pos - lang->begin;
    cur->pos = pos;
    return CN_OK;
}

/* An IRI or a blank node at cur->pos; what names the position when it is neither. */
static cn_status nt_node(struct io_nt_cursor *cur, struct io_nt_term *term, const char *what)
{
    int byte = io_nt_at(cur->line, cur->pos);
    int next = io_nt_at(cur->line, cur->pos + 1);
    if (byte == '<' && next == '<') return refuse(cur, "RDF 1.2 triple terms are not available");
    if (byte == '<') return nt_iri(cur, term);
    if (byte == '_' && next == ':') return io_nt_blank(cur, term, true);
    return fail(cur, what);
}

static void nt_space(struct io_nt_cursor *cur)
{
    for (int byte = io_nt_at(cur->line, cur->pos); byte == ' ' || byte == '\t'; byte = io_nt_at(cur->line, ++cur->pos)) {}
}

static bool line_end(int byte)
{
    return byte < 0 || byte == '#' || byte == '\n' || byte == '\r';
}

static cn_status nt_statement(struct io_nt_cursor *cur, bool quads, struct io_nt_statement *out)
{
    struct io_nt_line *line = cur->line;
    nt_space(cur);
    if (line_end(io_nt_at(line, cur->pos))) {
        out->empty = true;
        return CN_OK;
    }
    cur->column = 1;
    CN_TRY(nt_node(cur, &out->terms[0], "subject is not an IRI or a blank node"));
    nt_space(cur);
    cur->column = 2;
    if (io_nt_at(line, cur->pos) != '<') return fail(cur, "predicate is not an IRI");
    CN_TRY(nt_iri(cur, &out->terms[1]));
    nt_space(cur);
    cur->column = 3;
    if (io_nt_at(line, cur->pos) == '"')
        CN_TRY(nt_literal(cur, &out->terms[2], &out->terms[3], &out->terms[4]));
    else
        CN_TRY(nt_node(cur, &out->terms[2], "object is not an IRI, a blank node or a literal"));
    nt_space(cur);
    int byte = io_nt_at(line, cur->pos);
    if (byte == '<' || byte == '_') {
        cur->column = 6;
        if (!quads) return fail(cur, "graph label in N-Triples");
        CN_TRY(nt_node(cur, &out->terms[5], "graph label is not an IRI or a blank node"));
        nt_space(cur);
    }
    cur->column = 0;
    if (io_nt_at(line, cur->pos) != '.') return fail(cur, "no '.' at the end of the statement");
    cur->pos++;
    nt_space(cur);
    return line_end(io_nt_at(line, cur->pos)) ? CN_OK : fail(cur, "text after the statement's '.'");
}

cn_status io_nt_parse(struct io_nt_line *line, bool quads, struct io_nt_statement *out, uint32_t *column,
                      const char **reason)
{
    struct io_nt_cursor cur = {.line = line};
    *out = (struct io_nt_statement){0};
    cn_status status = nt_statement(&cur, quads, out);
    if (line->status != CN_OK) return line->status;
    *column = cur.column;
    *reason = cur.reason;
    return status;
}

/* The term's content unescaped, a language tag lower-cased, in pieces of whole characters through buf. */
cn_status io_nt_decode(struct io_nt_line *line, const struct io_nt_term *term, uint8_t *buf, uint32_t cap,
                           io_piece_fn *piece, void *ctx)
{
    uint32_t have = 0;
    for (uint64_t pos = term->begin; pos < term->end;) {
        uint32_t cp = 0;
        uint32_t len = 0;
        if (!io_nt_unit(line, term->kind, pos, &cp, &len)) return line->status != CN_OK ? line->status : CN_ERR_INTERNAL;
        if (have + 4 > cap) {
            CN_TRY(piece(ctx, (cn_slice){buf, have}));
            have = 0;
        }
        if (term->kind == IO_NT_LANG && cp >= 'A' && cp <= 'Z') cp |= 0x20;
        have += io_utf8_put(cp, buf + have);
        pos += len;
    }
    return have > 0 ? piece(ctx, (cn_slice){buf, have}) : CN_OK;
}

struct nt_emit {
    struct io_nt_line *line;
    const struct io_nt_term *term;
    cn_slice text;
};

static cn_status nt_keep(void *ctx, cn_slice piece)
{
    ((struct nt_emit *)ctx)->text = piece;
    return CN_OK;
}

static cn_status nt_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    const struct nt_emit *emit = ctx;
    uint8_t buf[512];
    return io_nt_decode(emit->line, emit->term, buf, sizeof buf, piece, piece_ctx);
}

cn_status io_nt_set(struct io_reader_state *reader, struct exec_batch *batch, struct io_nt_line *line,
                    const struct io_nt_statement *statement, uint8_t *scratch)
{
    static const uint8_t tags[] = {[IO_NT_NONE] = FMT_TAG_NULL,
                                   [IO_NT_IRI] = FMT_TAG_IRI,
                                   [IO_NT_BLANK] = FMT_TAG_BYTES,
                                   [IO_NT_LITERAL] = FMT_TAG_STRING,
                                   [IO_NT_LANG] = FMT_TAG_STRING};
    for (uint32_t i = 0; i < IO_NT_COLS; i++) {
        const struct io_nt_term *term = &statement->terms[i];
        struct nt_emit emit = {line, term, {scratch, 0}};
        if (term->decoded > FMT_INLINE_VALUE_MAX) {
            CN_TRY(io_set_long(reader, batch, i + 1, tags[term->kind], nt_pieces, &emit));
            continue;
        }
        if (term->kind != IO_NT_NONE) CN_TRY(io_nt_decode(line, term, scratch, IO_NT_SCRATCH, nt_keep, &emit));
        val_ref value = {.tag = tags[term->kind], .u.s = emit.text};
        CN_TRY(exec_batch_cell_set(reader->ctx, batch, i + 1, &value));
    }
    return CN_OK;
}
