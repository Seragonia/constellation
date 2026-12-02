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
    out->len = 0;
    return out->status;
}

static void cli_out_byte(struct cli_out *out, uint8_t byte)
{
    cli_out_bytes(out, &byte, 1);
}

static void cli_out_hex_escape(struct cli_out *out, const char *open, uint32_t value)
{
    static const char digits[] = "0123456789ABCDEF";
    char text[16];
    uint32_t n = 0;
    for (const char *ch = open; *ch != '\0'; ch++) text[n++] = *ch;
    uint32_t shift = 28;
    while (shift > 4 && (value >> shift) == 0) shift -= 4;
    for (;; shift -= 4) {
        text[n++] = digits[value >> shift & 15];
        if (shift == 0) break;
    }
    text[n++] = '}';
    cli_out_bytes(out, text, n);
}

/* Length and code point of the well-formed UTF-8 sequence at p (overlongs, surrogates and values past U+10FFFF
 * refused), or 0. */
static uint32_t cli_utf8_next(const uint8_t *src, uint64_t n, uint32_t *code_point)
{
    uint8_t lead = src[0];
    uint32_t len = lead < 0x80                    ? 1
                   : lead >= 0xC2 && lead <= 0xDF ? 2
                   : lead >= 0xE0 && lead <= 0xEF ? 3
                   : lead >= 0xF0 && lead <= 0xF4 ? 4
                                                  : 0;
    if (len == 0 || len > n) return 0;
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

static bool cli_hidden(uint32_t code)
{
    return code < 0x20 || (code >= 0x7F && code <= 0x9F) || code == 0x061C || (code >= 0x200B && code <= 0x200F) ||
           (code >= 0x2028 && code <= 0x202E) || (code >= 0x2060 && code <= 0x2069) || code == 0xFEFF;
}

void cli_out_terminal(struct cli_out *out, const uint8_t *text, uint64_t n)
{
    uint64_t start = 0, i = 0;
    while (i < n) {
        uint32_t code = 0;
        uint32_t len = cli_utf8_next(text + i, n - i, &code);
        if (len != 0 && !cli_hidden(code)) {
            i += len;
            continue;
        }
        cli_out_bytes(out, text + start, i - start);
        if (len == 0)
            cli_out_hex_escape(out, "\\x{", text[i]);
        else
            cli_out_hex_escape(out, "\\u{", code);
        i += len == 0 ? 1 : len;
        start = i;
    }
    cli_out_bytes(out, text + start, n - start);
}

void cli_out_csv(struct cli_out *out, const uint8_t *text, uint64_t n, uint8_t delimiter, bool null)
{
    if (null) return;
    bool quote = n == 0;
    for (uint64_t i = 0; i < n && !quote; i++)
        quote = text[i] == delimiter || text[i] == '"' || text[i] == '\r' || text[i] == '\n';
    if (!quote) {
        cli_out_bytes(out, text, n);
        return;
    }
    cli_out_byte(out, '"');
    uint64_t start = 0;
    for (uint64_t i = 0; i < n; i++) {
        if (text[i] != '"') continue;
        cli_out_bytes(out, text + start, i + 1 - start); // the quote, then its double
        start = i;
    }
    cli_out_bytes(out, text + start, n - start);
    cli_out_byte(out, '"');
}

void cli_out_json_string(struct cli_out *out, const uint8_t *text, uint64_t n)
{
    cli_out_byte(out, '"');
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
    cli_out_byte(out, '"');
}
