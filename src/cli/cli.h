/* The parts of the command-line program that need no engine: options, statement ends and output text. */
#ifndef CN_CLI_H
#define CN_CLI_H

#include <stdint.h>

#include "constellation.h"

/* Buffered output with a sticky status: after a failed flush nothing more is written. */
struct cli_out {
    uint8_t *buf;
    uint32_t cap, len;
    cn_status (*flush)(void *ctx, const uint8_t *bytes, uint32_t n);
    void *ctx;
    cn_status status;
    uint64_t flushes; /* buffers handed to flush, so a caller can tell whether bytes it wrote are still in buf */
};
void cli_out_bytes(struct cli_out *out, const void *bytes, uint64_t n);
cn_status cli_out_flush(struct cli_out *out);

/* Writes UTF-8 text for a terminal. Every C0 and C1 control, DEL, and bidirectional or zero-width control is shown as
 * \u{XX}, and a byte that is not well-formed UTF-8 as \x{XX}. */
void cli_out_terminal(struct cli_out *out, const uint8_t *text, uint64_t n);

/* The text of a value, read in pieces. The modes are: the bytes as they are, terminal-safe, a JSON string with its
 * quotes, a CSV or TSV field (quoted when its text needs it, found by reading the piece twice), or JSON text the engine
 * wrote, as it is (escaped with JSON's escapes under escape). */
enum : uint32_t { CLI_OUT_RAW = 1, CLI_OUT_TERMINAL, CLI_OUT_JSON, CLI_OUT_CSV, CLI_OUT_TSV, CLI_OUT_JSON_TEXT };
/* Copies at most cap bytes from offset into dst and sets *n to the count, 0 at the end. */
typedef cn_status (*cli_read_fn)(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n);
struct cli_piece {
    cli_read_fn read;
    void *ctx;
    bool hex;       /* the bytes are written as hex digits */
    bool escape;    /* --escape-controls: controls become terminal escapes before the format's own encoding */
    uint32_t mode;  /* CLI_OUT_* */
    uint32_t cut;   /* 0: all; else only the first cut characters are written, the rest is counted */
    uint64_t total; /* out: the bytes read */
    bool cut_made;  /* out: characters were left out */
};
/* Writes one piece through buf (cap bytes). A UTF-8 sequence cut between two reads is held until it is whole, so the
 * output is the same whatever the read sizes. */
cn_status cli_out_piece(struct cli_out *out, struct cli_piece *piece, uint8_t *buf, uint32_t cap);

/* Finds statement ends. For openCypher and GQL the end is a ';' outside strings, names and comments. For Gremlin,
 * GraphQL and SPARQL, where ';' is inside one request, it is a blank line outside a triple-quoted string. */
struct cli_split {
    uint32_t lang;
    uint8_t state;
    uint8_t quote;
    uint8_t run;  /* quote characters seen in a row, for triple quotes */
    uint8_t prev; /* the character before, for two-character comment marks */
    bool line_text;
    bool statement_text;
    bool after_backslash;
};
void cli_split_init(struct cli_split *split, uint32_t lang);
/* Scan bytes[0,len) to continue the statement so far. Return true at a statement end, *body the bytes of this call
 * that belong to the statement, and *used the bytes consumed (the terminator included); false with both len when the
 * statement is continued, and with both at the end of a comment that comes before any statement text. A statement that
 * consists only of blanks and comments is reported like any other statement. */
bool cli_split_scan(struct cli_split *split, const uint8_t *bytes, uint64_t len, uint64_t *body, uint64_t *used);
/* At the end of input: true when text is pending, which is the last statement. */
bool cli_split_pending(const struct cli_split *split);
/* Pending, or inside a comment or string, or after a byte that may open a comment: the next byte is the splitter's,
 * not a blank to skip or a dot command's. */
bool cli_split_busy(const struct cli_split *split);

enum : uint32_t { CLI_FORMAT_TABLE = 1, CLI_FORMAT_CSV, CLI_FORMAT_TSV, CLI_FORMAT_JSON, CLI_FORMAT_JSONL };
enum : uint32_t { CLI_REPEAT_PARAM = 1, CLI_REPEAT_ALLOW_READ, CLI_REPEAT_ALLOW_WRITE, CLI_REPEAT_TEMPLATE };

struct cli_options {
    const char *db;
    const char *statement;
    const char *file;
    const char *output;
    const char *temp_dir;
    const char *operation; /* the operation a GraphQL document runs */
    uint64_t memory;       /* 0: 1/4 of RAM */
    uint64_t temp_limit;   /* 0: the disk */
    uint64_t accept_log_loss_block;
    uint32_t threads;
    uint32_t scope; /* CN_LIMIT_* */
    uint32_t open_flags;
    uint32_t lang;
    uint32_t format; /* 0: table on a terminal, jsonl otherwise */
    uint32_t file_access;
    uint32_t busy_timeout_ms;
    uint32_t statement_flags; /* CN_EXPLAIN, CN_PROFILE */
    uint32_t conn_restrict;   /* CN_CONN_* */
    bool continue_on_error, escape_controls, no_history, json_typed, version, help;
};

/* Parses argv[1..argc). repeat, when set, is called for each repeatable option in order with its value. Returns CN_OK,
 * or CN_ERR_ARGUMENT with *message a static sentence and *bad the argument it is about (exit code 2). */
cn_status cli_args_parse(uint32_t argc, const char *const *argv, struct cli_options *out,
                         void (*repeat)(void *ctx, uint32_t kind, const char *value), void *ctx, const char **message,
                         const char **bad);
/* Parses a size of at least 1, with an optional k, m, g or t suffix (powers of 1,024). */
bool cli_size_parse(const char *text, uint64_t *out);
/* The CN_LANG_* of a language name, 0 when unknown. */
uint32_t cli_lang_parse(const char *name);
/* The CLI_FORMAT_* of a format name, 0 when unknown. */
uint32_t cli_format_parse(const char *name);

/* The dot commands of the interactive input. CLI_DOT_UNKNOWN is any other word. */
enum : uint32_t {
    CLI_DOT_HELP = 1,
    CLI_DOT_PARAM,
    CLI_DOT_PARAMS,
    CLI_DOT_RUN,
    CLI_DOT_FORMAT,
    CLI_DOT_LANGUAGE,
    CLI_DOT_OPERATION,
    CLI_DOT_TIMER,
    CLI_DOT_MEMORY,
    CLI_DOT_OPEN,
    CLI_DOT_READ,
    CLI_DOT_QUIT,
    CLI_DOT_TEMPLATES,
    CLI_DOT_SCHEMA,
    CLI_DOT_GRAMMAR,
    CLI_DOT_OUTPUT,
    CLI_DOT_UNKNOWN,
};
struct cli_dot {
    uint32_t kind;
    const char *word; /* the word after the dot */
    char *arg;        /* the rest of the line, blanks trimmed at both ends */
};
/* Parses a dot command line, which is NUL-terminated and has a dot as its first non-blank character. It is cut in
 * place, so word and arg point into line. */
void cli_dot_parse(char *line, struct cli_dot *out);
/* name=type:value: the name, the CN_TYPE_* the engine parses the value as, and the value. */
bool cli_param_parse(const char *text, const char **name, uint32_t *name_len, uint32_t *type, const char **value);

/* The interactive line editor, fed one byte at a time. The caller reads the terminal in raw mode and draws. */
enum : uint32_t {
    CLI_EDIT_MORE = 0, /* nothing to do but draw */
    CLI_EDIT_LINE,     /* Enter: the line is complete */
    CLI_EDIT_FULL,     /* the buffer is full: pass the line on as a piece and go on */
    CLI_EDIT_CLEARED,  /* Ctrl+C: the line was cleared */
    CLI_EDIT_EXIT,     /* Ctrl+C a second time at an empty line */
    CLI_EDIT_EOF,      /* Ctrl+D at an empty line */
    CLI_EDIT_UP,       /* the caller loads an older history entry through cli_edit_set */
    CLI_EDIT_DOWN,     /* a newer one, or an empty line past the newest */
};
struct cli_edit {
    uint8_t *line;
    uint32_t cap, len, cursor; /* bytes; the cursor sits on a character boundary */
    uint8_t esc[8];
    uint32_t esc_len; /* an escape sequence being read */
    bool interrupted; /* the last key was Ctrl+C at an empty line */
};
void cli_edit_init(struct cli_edit *edit, uint8_t *line, uint32_t cap);
uint32_t cli_edit_key(struct cli_edit *edit, uint8_t byte);
/* Replaces the line and puts the cursor at its end. Text past cap is dropped at a character boundary. */
void cli_edit_set(struct cli_edit *edit, const uint8_t *text, uint32_t len);
/* Bytes to redraw the prompt and the line on the terminal's current row and place the cursor: at most 32 +
 * strlen(prompt) + len bytes. A line longer than the row of columns is drawn as the part that ends or begins near the
 * cursor; columns 0 draws it whole. */
uint32_t cli_edit_draw(const struct cli_edit *edit, const char *prompt, uint32_t columns, uint8_t *out);

/* The history file: CLI_HISTORY_SLOTS slots of CLI_HISTORY_SLOT bytes, used as a ring and written in place. A slot is
 * its sequence number (0 for empty) and length, 4 bytes each, little-endian, then the entry. */
enum : uint32_t { CLI_HISTORY_SLOTS = 1000, CLI_HISTORY_SLOT = 1024, CLI_HISTORY_ENTRY_MAX = CLI_HISTORY_SLOT - 8 };
struct os_file;
struct cli_history {
    struct os_file *file;
    uint32_t seq[CLI_HISTORY_SLOTS];
    uint32_t newest;                /* the highest sequence number */
    uint8_t slot[CLI_HISTORY_SLOT]; /* one slot's bytes being read or written */
};
/* Opens or creates the file `history` in dir; it is never followed by a link. A shorter file, whose creation was cut
 * off, is completed, and a longer one is not used. */
cn_status cli_history_open(struct cli_history *history, const char *dir);
void cli_history_close(struct cli_history *history);
/* Saves an entry in the oldest slot. An entry above CLI_HISTORY_ENTRY_MAX bytes is not saved. */
cn_status cli_history_add(struct cli_history *history, const uint8_t *text, uint32_t len);
/* The sequence number of the newest entry older than before (UINT32_MAX for the newest of all), or 0 when there is
 * none. */
uint32_t cli_history_older(const struct cli_history *history, uint32_t before);
/* The entry newer than after, 0 when after is the newest. */
uint32_t cli_history_newer(const struct cli_history *history, uint32_t after);
/* Reads the entry of a sequence number into history->slot from byte 8, *len bytes long. */
cn_status cli_history_read(struct cli_history *history, uint32_t seq, uint32_t *len);

#endif
