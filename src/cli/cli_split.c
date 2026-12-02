#include "cli.h"

enum : uint8_t {
    CLI_SCAN_TEXT,
    CLI_SCAN_QUOTED, /* a string or a quoted name, closed by split->quote */
    CLI_SCAN_LINE_COMMENT,
    CLI_SCAN_BLOCK_COMMENT,
    CLI_SCAN_LONG_STRING, /* a triple-quoted string */
};

static bool cli_blank_line_ends(uint32_t lang)
{
    return lang == CN_LANG_GREMLIN || lang == CN_LANG_GRAPHQL || lang == CN_LANG_SPARQL;
}

void cli_split_init(struct cli_split *split, uint32_t lang)
{
    *split = (struct cli_split){.lang = lang};
}

bool cli_split_pending(const struct cli_split *split)
{
    return split->statement_text;
}

static bool cli_blank(uint8_t byte)
{
    return byte == ' ' || byte == '\t' || byte == '\r';
}

/* openCypher, GQL and SQL/PGQ: strings in ' and ", names in `, comments // and slash-star; SQL/PGQ also --. Pairs are
 * found by the previous character, so a block may end between the two. */
static bool cli_scan_semicolon(struct cli_split *split, const uint8_t *bytes, uint64_t len, uint64_t *body,
                               uint64_t *used)
{
    for (uint64_t i = 0; i < len; i++) {
        uint8_t byte = bytes[i], prev = split->prev;
        split->prev = byte;
        switch (split->state) {
        case CLI_SCAN_TEXT:
            if (byte == ';') {
                *body = i;
                *used = i + 1;
                split->statement_text = false;
                split->prev = 0;
                return true;
            }
            if (byte == '\'' || byte == '"' || byte == '`') {
                split->state = CLI_SCAN_QUOTED;
                split->quote = byte;
                split->after_backslash = false;
            } else if (prev == '/' && (byte == '/' || byte == '*')) {
                split->state = byte == '/' ? CLI_SCAN_LINE_COMMENT : CLI_SCAN_BLOCK_COMMENT;
                split->prev = 0;
            } else if (prev == '-' && byte == '-' && split->lang == CN_LANG_SQLPGQ) {
                split->state = CLI_SCAN_LINE_COMMENT;
            }
            if (!cli_blank(byte) && byte != '\n') split->statement_text = true;
            break;
        case CLI_SCAN_QUOTED:
            // A doubled quote closes and reopens, which needs no state of its own.
            if (split->after_backslash)
                split->after_backslash = false;
            else if (byte == '\\' && split->quote != '`')
                split->after_backslash = true;
            else if (byte == split->quote)
                split->state = CLI_SCAN_TEXT;
            split->prev = 0;
            break;
        case CLI_SCAN_LINE_COMMENT:
            if (byte == '\n') split->state = CLI_SCAN_TEXT;
            break;
        case CLI_SCAN_BLOCK_COMMENT:
            if (prev == '*' && byte == '/') {
                split->state = CLI_SCAN_TEXT;
                split->prev = 0;
            }
            break;
        default: break;
        }
    }
    *body = *used = len;
    return false;
}

/* Gremlin, GraphQL and SPARQL: a line holding only blanks ends the statement, except inside a triple-quoted string. */
static bool cli_scan_blank_line(struct cli_split *split, const uint8_t *bytes, uint64_t len, uint64_t *body,
                                uint64_t *used)
{
    for (uint64_t i = 0; i < len; i++) {
        uint8_t byte = bytes[i];
        bool quote = byte == '"' || (byte == '\'' && split->lang != CN_LANG_GRAPHQL);
        if (split->state == CLI_SCAN_LONG_STRING) {
            if (split->after_backslash) {
                split->after_backslash = false;
                split->run = 0;
            } else if (byte == '\\') {
                split->after_backslash = true;
            } else if (byte == split->quote && ++split->run == 3) {
                split->state = CLI_SCAN_TEXT;
                split->run = 0;
            } else if (byte != split->quote) {
                split->run = 0;
            }
            continue;
        }
        if (quote && (split->run == 0 || byte == split->quote)) {
            split->quote = byte;
            if (++split->run == 3) {
                split->state = CLI_SCAN_LONG_STRING;
                split->run = 0;
            }
        } else {
            split->run = 0;
        }
        if (byte == '\n') {
            if (!split->line_text && split->statement_text) {
                *body = i;
                *used = i + 1;
                split->statement_text = false;
                return true;
            }
            split->line_text = false;
        } else if (!cli_blank(byte)) {
            split->line_text = split->statement_text = true;
        }
    }
    *body = *used = len;
    return false;
}

bool cli_split_scan(struct cli_split *split, const uint8_t *bytes, uint64_t len, uint64_t *body, uint64_t *used)
{
    return cli_blank_line_ends(split->lang) ? cli_scan_blank_line(split, bytes, len, body, used)
                                            : cli_scan_semicolon(split, bytes, len, body, used);
}
