/* The interactive line editor: takes keys from a terminal in raw mode with VT input, one byte at a time. */
#include <string.h>

#include "base.h"
#include "cli.h"

void cli_edit_init(struct cli_edit *edit, uint8_t *line, uint32_t cap)
{
    *edit = (struct cli_edit){.line = line, .cap = cap};
}

static bool continuation(uint8_t byte)
{
    return (byte & 0xC0) == 0x80;
}

static uint32_t prev_char(const struct cli_edit *edit, uint32_t at)
{
    while (at > 0 && continuation(edit->line[--at])) {
    }
    return at;
}

static uint32_t next_char(const struct cli_edit *edit, uint32_t at)
{
    if (at < edit->len) at++;
    while (at < edit->len && continuation(edit->line[at])) at++;
    return at;
}

/* Whether the line ends with a whole UTF-8 character. */
static bool ends_whole(const struct cli_edit *edit)
{
    const uint32_t lead = prev_char(edit, edit->len);
    const uint8_t b = edit->line[lead];
    const uint32_t want = b < 0xC0 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
    return edit->len - lead >= want;
}

static void erase(struct cli_edit *edit, uint32_t from, uint32_t to)
{
    memmove(edit->line + from, edit->line + to, edit->len - to);
    edit->len -= to - from;
    if (edit->cursor > to)
        edit->cursor -= to - from;
    else if (edit->cursor > from)
        edit->cursor = from;
}

void cli_edit_set(struct cli_edit *edit, const uint8_t *text, uint32_t len)
{
    if (len > edit->cap) {
        len = edit->cap;
        while (len > 0 && continuation(text[len])) len--;
    }
    if (len != 0) memcpy(edit->line, text, len);
    edit->len = edit->cursor = len;
}

/* The final byte of a CSI or SS3 sequence. The parameter bytes before it are in esc. */
static uint32_t escape(struct cli_edit *edit, uint8_t final)
{
    const uint8_t param = edit->esc_len > 2 ? edit->esc[2] : 0;
    edit->esc_len = 0;
    if (final == 'A') return CLI_EDIT_UP;
    if (final == 'B') return CLI_EDIT_DOWN;
    if (final == 'C') edit->cursor = next_char(edit, edit->cursor);
    if (final == 'D') edit->cursor = prev_char(edit, edit->cursor);
    if (final == 'H' || (final == '~' && (param == '1' || param == '7'))) edit->cursor = 0;
    if (final == 'F' || (final == '~' && (param == '4' || param == '8'))) edit->cursor = edit->len;
    if (final == '~' && param == '3' && edit->cursor < edit->len)
        erase(edit, edit->cursor, next_char(edit, edit->cursor));
    return CLI_EDIT_MORE;
}

uint32_t cli_edit_key(struct cli_edit *edit, uint8_t byte)
{
    const bool interrupted = edit->interrupted;
    edit->interrupted = false;
    if (edit->esc_len > 0) {
        if (edit->esc_len == 1 && byte != '[' && byte != 'O') {
            edit->esc_len = 0; // a lone ESC: dropped, the byte is a key of its own
        } else {
            if (edit->esc_len < sizeof edit->esc) edit->esc[edit->esc_len++] = byte;
            return edit->esc_len > 2 && byte >= 0x40 && byte <= 0x7E ? escape(edit, byte) : CLI_EDIT_MORE;
        }
    }
    switch (byte) {
    case 0x1B: edit->esc[0] = byte, edit->esc_len = 1; return CLI_EDIT_MORE;
    case '\r':
    case '\n': return CLI_EDIT_LINE;
    case 0x03: // Ctrl+C
        if (edit->len == 0 && interrupted) return CLI_EDIT_EXIT;
        edit->interrupted = edit->len == 0;
        edit->len = edit->cursor = 0;
        return CLI_EDIT_CLEARED;
    case 0x04: // Ctrl+D
        if (edit->len == 0) return CLI_EDIT_EOF;
        if (edit->cursor < edit->len) erase(edit, edit->cursor, next_char(edit, edit->cursor));
        return CLI_EDIT_MORE;
    case 0x7F:
    case 0x08:
        if (edit->cursor > 0) erase(edit, prev_char(edit, edit->cursor), edit->cursor);
        return CLI_EDIT_MORE;
    case 0x01: edit->cursor = 0; return CLI_EDIT_MORE;                     // Ctrl+A
    case 0x05: edit->cursor = edit->len; return CLI_EDIT_MORE;             // Ctrl+E
    case 0x0B: erase(edit, edit->cursor, edit->len); return CLI_EDIT_MORE; // Ctrl+K
    case 0x15: erase(edit, 0, edit->cursor); return CLI_EDIT_MORE;         // Ctrl+U
    default: break;
    }
    if ((byte < 0x20 && byte != '\t') || edit->len == edit->cap) return CLI_EDIT_MORE;
    memmove(edit->line + edit->cursor + 1, edit->line + edit->cursor, edit->len - edit->cursor);
    edit->line[edit->cursor++] = byte;
    edit->len++;
    // A nearly full buffer is passed on once its last character is whole, so typing at its end never stops.
    return edit->len + 4 > edit->cap && edit->cursor == edit->len && ends_whole(edit) ? CLI_EDIT_FULL : CLI_EDIT_MORE;
}

/* The terminal columns of the character at: two for East Asian wide characters and emoji, none for a combining mark. */
static uint32_t char_columns(const struct cli_edit *edit, uint32_t at)
{
    static const uint32_t wide[][2] = {{0x1100, 0x115F},   {0x2E80, 0xA4CF},  {0xAC00, 0xD7A3}, {0xF900, 0xFAFF},
                                       {0xFE30, 0xFE6F},   {0xFF00, 0xFF60},  {0xFFE0, 0xFFE6}, {0x1F300, 0x1F64F},
                                       {0x1F900, 0x1F9FF}, {0x20000, 0x3FFFD}};
    uint32_t c = 0;
    (void)base_utf8_next(edit->line + at, edit->len - at, &c);
    if ((c >= 0x0300 && c <= 0x036F) || c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F)) return 0;
    for (uint32_t i = 0; i < sizeof wide / sizeof wide[0]; i++)
        if (c >= wide[i][0] && c <= wide[i][1]) return 2;
    return 1;
}

static uint32_t put_count(uint8_t *out, uint32_t n)
{
    char digits[12];
    uint32_t k = 0;
    do digits[k++] = (char)('0' + n % 10);
    while ((n /= 10) != 0);
    for (uint32_t i = 0; i < k; i++) out[i] = (uint8_t)digits[k - 1 - i];
    return k;
}

uint32_t cli_edit_draw(const struct cli_edit *edit, const char *prompt, uint32_t columns, uint8_t *out)
{
    // The row's last column stays free: a character there would make the terminal wrap.
    const uint32_t head = (uint32_t)strlen(prompt) + 1;
    const uint32_t room = columns == 0 ? UINT32_MAX : columns > head ? columns - head : 0;
    uint32_t first = edit->cursor, last = edit->cursor, before = 0, back = 0;
    while (first > 0) {
        const uint32_t at = prev_char(edit, first), wide = char_columns(edit, at);
        if (before + wide > room) break;
        before += wide;
        first = at;
    }
    while (last < edit->len) {
        const uint32_t wide = char_columns(edit, last);
        if (before + back + wide > room) break;
        back += wide;
        last = next_char(edit, last);
    }
    uint32_t n = 0;
    out[n++] = '\r';
    memcpy(out + n, prompt, head - 1);
    n += head - 1;
    for (uint32_t at = first; at < last; at++) out[n++] = edit->line[at] == '\t' ? ' ' : edit->line[at];
    memcpy(out + n, "\x1b[K", 3);
    n += 3;
    if (back > 0) {
        out[n++] = 0x1B;
        out[n++] = '[';
        n += put_count(out + n, back);
        out[n++] = 'D';
    }
    return n;
}
