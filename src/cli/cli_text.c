#include <string.h>

#include "cli.h"

void cli_out_bytes(struct cli_out *out, const void *bytes, uint64_t n)
{
    const uint8_t *src = bytes;
    while (n > 0 && out->status == CN_OK) {
        if (out->len == out->cap && cli_out_flush(out) != CN_OK) return;
        uint32_t room = out->cap - out->len;
        uint32_t take = n < room ? (uint32_t)n : room;
        memcpy(out->buf + out->len, src, take);
        out->len += take;
        src += take;
        n -= take;
    }
}

cn_status cli_out_flush(struct cli_out *out)
{
    if (out->status == CN_OK && out->len > 0) out->status = out->flush(out->ctx, out->buf, out->len);
    if (out->len > 0) out->flushes++;
    out->len = 0;
    return out->status;
}

static void cli_out_byte(struct cli_out *out, uint8_t byte)
{
    cli_out_bytes(out, &byte, 1);
}

/* Writes the escape into text (16 bytes) and returns its length. */
static uint32_t cli_hex_escape(char *text, const char *open, uint32_t value)
{
    static const char digits[] = "0123456789ABCDEF";
    uint32_t n = 0;
    for (const char *ch = open; *ch != '\0'; ch++) text[n++] = *ch;
    uint32_t shift = 28;
    while (shift > 4 && (value >> shift) == 0) shift -= 4;
    for (;; shift -= 4) {
        text[n++] = digits[value >> shift & 15];
        if (shift == 0) break;
    }
    text[n++] = '}';
    return n;
}

/* The length of the UTF-8 sequence that a lead byte starts, 0 when no sequence starts with it. */
static uint32_t cli_utf8_lead(uint8_t lead)
{
    return lead < 0x80                    ? 1
           : lead >= 0xC2 && lead <= 0xDF ? 2
           : lead >= 0xE0 && lead <= 0xEF ? 3
           : lead >= 0xF0 && lead <= 0xF4 ? 4
                                          : 0;
}

/* The length and code point of the well-formed UTF-8 sequence at p, or 0. Overlongs, surrogates and values past
 * U+10FFFF are refused. */
static uint32_t cli_utf8_next(const uint8_t *src, uint64_t n, uint32_t *code_point)
{
    uint32_t len = cli_utf8_lead(src[0]);
    if (len == 0 || len > n) return 0;
    uint8_t lead = src[0];
    uint32_t value = len == 1 ? lead : lead & (0x7Fu >> len);
    for (uint32_t i = 1; i < len; i++) {
        if ((src[i] & 0xC0) != 0x80) return 0;
        value = value << 6 | (src[i] & 0x3Fu);
    }
    static const uint32_t smallest[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (value < smallest[len] || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) return 0;
    *code_point = value;
    return len;
}

/* How many of the last bytes of text start a sequence that the text does not finish. The piece ends before them, and
 * the next piece completes them. */
static uint32_t cli_utf8_tail(const uint8_t *text, uint64_t n)
{
    for (uint32_t back = 1; back <= 3 && back <= n; back++) {
        uint8_t byte = text[n - back];
        if ((byte & 0xC0) == 0x80) continue;
        uint32_t len = cli_utf8_lead(byte);
        return len > back ? back : 0;
    }
    return 0;
}

static bool cli_hidden(uint32_t code)
{
    return code < 0x20 || (code >= 0x7F && code <= 0x9F) || code == 0x061C || (code >= 0x200B && code <= 0x200F) ||
           (code >= 0x2028 && code <= 0x202E) || (code >= 0x2060 && code <= 0x2069) || code == 0xFEFF;
}

typedef void cli_body_fn(struct cli_out *out, const uint8_t *text, uint64_t n);

static void cli_raw_body(struct cli_out *out, const uint8_t *text, uint64_t n)
{
    cli_out_bytes(out, text, n);
}

/* Writes text with each hidden character and ill-formed byte replaced by a visible escape, and the runs between them by
 * body. In JSON text the escape is JSON's own \uXXXX: every hidden character is in the BMP, and an ill-formed byte is
 * U+FFFD. */
static void cli_escape_runs(struct cli_out *out, const uint8_t *text, uint64_t n, cli_body_fn *body, bool json)
{
    uint64_t start = 0, i = 0;
    while (i < n) {
        uint32_t code = 0;
        uint32_t len = cli_utf8_next(text + i, n - i, &code);
        if (len != 0 && !cli_hidden(code)) {
            i += len;
            continue;
        }
        body(out, text + start, i - start);
        char escape[16];
        uint32_t k = 0;
        if (json) {
            static const char digits[] = "0123456789abcdef";
            const uint32_t value = len == 0 ? 0xFFFD : code;
            const char json_escape[6] = {'\\',
                                         'u',
                                         digits[value >> 12 & 15],
                                         digits[value >> 8 & 15],
                                         digits[value >> 4 & 15],
                                         digits[value & 15]};
            memcpy(escape, json_escape, sizeof json_escape);
            k = sizeof json_escape;
        } else {
            k = len == 0 ? cli_hex_escape(escape, "\\x{", text[i]) : cli_hex_escape(escape, "\\u{", code);
        }
        body(out, (const uint8_t *)escape, k);
        i += len == 0 ? 1 : len;
        start = i;
    }
    body(out, text + start, n - start);
}

void cli_out_terminal(struct cli_out *out, const uint8_t *text, uint64_t n)
{
    cli_escape_runs(out, text, n, cli_raw_body, false);
}

/* The body of a CSV or TSV field: each quote doubled, without the quotes around the field. */
static void cli_out_csv_body(struct cli_out *out, const uint8_t *text, uint64_t n)
{
    uint64_t start = 0;
    for (uint64_t i = 0; i < n; i++) {
        if (text[i] != '"') continue;
        cli_out_bytes(out, text + start, i + 1 - start); // the quote, then its double
        start = i;
    }
    cli_out_bytes(out, text + start, n - start);
}

/* The body of a JSON string: its escapes, without the quotes around it. */
static void cli_out_json_body(struct cli_out *out, const uint8_t *text, uint64_t n)
{
    uint64_t start = 0, i = 0;
    while (i < n) {
        uint32_t code = 0;
        uint32_t len = cli_utf8_next(text + i, n - i, &code);
        if (len != 0 && code >= 0x20 && code != '"' && code != '\\') {
            i += len;
            continue;
        }
        cli_out_bytes(out, text + start, i - start);
        const char *escape = len == 0       ? "\\uFFFD"
                             : code == '"'  ? "\\\""
                             : code == '\\' ? "\\\\"
                             : code == '\n' ? "\\n"
                             : code == '\r' ? "\\r"
                             : code == '\t' ? "\\t"
                                            : nullptr;
        if (escape != nullptr) {
            cli_out_bytes(out, escape, strlen(escape));
        } else {
            static const char digits[] = "0123456789abcdef";
            char control[6] = {'\\', 'u', '0', '0', digits[code >> 4], digits[code & 15]};
            cli_out_bytes(out, control, sizeof control);
        }
        i += len == 0 ? 1 : len;
        start = i;
    }
    cli_out_bytes(out, text + start, n - start);
}

/* The writer of one piece: what is done with each run of decided text or, with scan, whether the run holds a CSV
 * special byte. */
struct piece_out {
    struct cli_out *out;
    bool escape;
    uint32_t mode;
    uint32_t cut;  /* 0: no cut */
    uint32_t left; /* characters still to write */
    bool cut_made;
    bool scan;
    bool special;
    uint8_t delimiter;
};

static void piece_emit(struct piece_out *w, const uint8_t *text, uint32_t n)
{
    if (w->scan) {
        for (uint32_t i = 0; i < n && !w->special; i++)
            w->special = text[i] == w->delimiter || text[i] == '"' || text[i] == '\r' || text[i] == '\n';
        return;
    }
    uint32_t k = n;
    if (w->cut != 0) {
        k = 0;
        while (k < n && w->left > 0) {
            uint32_t code = 0;
            uint32_t len = cli_utf8_next(text + k, n - k, &code);
            k += len != 0 ? len : 1;
            w->left--;
        }
        if (k < n) w->cut_made = true;
    }
    cli_body_fn *body = w->mode == CLI_OUT_JSON                            ? cli_out_json_body
                        : w->mode == CLI_OUT_CSV || w->mode == CLI_OUT_TSV ? cli_out_csv_body
                                                                           : cli_raw_body;
    if (w->mode == CLI_OUT_TERMINAL || w->escape)
        cli_escape_runs(w->out, text, k, body, w->mode == CLI_OUT_JSON_TEXT);
    else
        body(w->out, text, k);
}

static void hex_encode(const uint8_t *src, uint32_t n, uint8_t *dst)
{
    static const char digits[] = "0123456789abcdef";
    for (uint32_t i = 0; i < n; i++) {
        dst[2 * i] = (uint8_t)digits[src[i] >> 4];
        dst[2 * i + 1] = (uint8_t)digits[src[i] & 15];
    }
}

/* Reads the piece in order and emits its text in runs. The text of a read starts after the bytes of a UTF-8 sequence
 * held over from the previous read. Hex text takes the upper half of buf and reads a quarter of it at a time. */
static cn_status piece_run(struct cli_piece *piece, uint8_t *buf, uint32_t cap, struct piece_out *w)
{
    uint8_t *text = piece->hex ? buf + cap / 2 : buf;
    uint32_t room = piece->hex ? cap / 2 : cap;
    uint32_t raw_max = cap / 4 - 4;
    uint32_t carry = 0;
    uint64_t offset = 0;
    for (;;) {
        uint32_t chars = 0;
        cn_status status = CN_OK;
        if (piece->hex) {
            uint32_t raw = 0;
            status = piece->read(piece->ctx, offset, buf, raw_max, &raw);
            if (status != CN_OK) return status;
            hex_encode(buf, raw, text + carry);
            chars = 2 * raw;
            offset += raw;
        } else {
            status = piece->read(piece->ctx, offset, text + carry, room - carry, &chars);
            if (status != CN_OK) return status;
            offset += chars;
        }
        piece->total = offset;
        uint32_t have = carry + chars;
        uint32_t keep = chars == 0 ? 0 : cli_utf8_tail(text, have);
        piece_emit(w, text, have - keep);
        memmove(text, text + (have - keep), keep);
        carry = keep;
        if (chars == 0) return CN_OK;
    }
}

cn_status cli_out_piece(struct cli_out *out, struct cli_piece *piece, uint8_t *buf, uint32_t cap)
{
    struct piece_out w = {.out = out,
                          .escape = piece->escape,
                          .mode = piece->mode,
                          .cut = piece->cut,
                          .left = piece->cut != 0 ? piece->cut : UINT32_MAX};
    piece->cut_made = false;
    if (cap < 32) return CN_ERR_ARGUMENT;
    if (piece->mode == CLI_OUT_CSV || piece->mode == CLI_OUT_TSV) {
        struct piece_out scan = {.scan = true, .delimiter = piece->mode == CLI_OUT_TSV ? '\t' : ','};
        cn_status status = piece_run(piece, buf, cap, &scan);
        if (status != CN_OK) return status;
        bool quote = piece->total == 0 || scan.special;
        if (quote) cli_out_byte(out, '"');
        status = piece_run(piece, buf, cap, &w);
        if (quote) cli_out_byte(out, '"');
        return status;
    }
    if (piece->mode == CLI_OUT_JSON) cli_out_byte(out, '"');
    cn_status status = piece_run(piece, buf, cap, &w);
    if (piece->mode == CLI_OUT_JSON) cli_out_byte(out, '"');
    piece->cut_made = w.cut_made;
    return status;
}
