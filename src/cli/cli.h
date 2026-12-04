/* The command-line program's parts that need no engine: options, statement ends, and output text. */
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
};
void cli_out_bytes(struct cli_out *out, const void *bytes, uint64_t n);
cn_status cli_out_flush(struct cli_out *out);

/* UTF-8 text with every C0 and C1 control, DEL, bidirectional and zero-width control shown as \u{XX}, and a byte that
 * is not well-formed UTF-8 as \x{XX}: for a terminal. */
void cli_out_terminal(struct cli_out *out, const uint8_t *text, uint64_t n);
/* The body of a JSON string: its escapes, without the quotes around it. */
void cli_out_json_body(struct cli_out *out, const uint8_t *text, uint64_t n);
/* The body of a CSV or TSV field: each quote doubled, without the quotes around the field. */
void cli_out_csv_body(struct cli_out *out, const uint8_t *text, uint64_t n);

/* The text of a value, read in pieces. The modes: the bytes as they are, terminal-safe, a JSON string with its quotes,
 * or a CSV or TSV field (quoted when its text needs it, found by reading the piece twice). */
enum : uint32_t { CLI_OUT_RAW = 1, CLI_OUT_TERMINAL, CLI_OUT_JSON, CLI_OUT_CSV, CLI_OUT_TSV };
/* Copies the bytes from offset into dst, at most cap, and sets *n to the count: 0 at the end. */
typedef cn_status (*cli_read_fn)(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n);
struct cli_piece {
    cli_read_fn read;
    void *ctx;
    bool hex;       /* the bytes are written as hex digits */
    uint32_t mode;  /* CLI_OUT_* */
    uint32_t cut;   /* 0: all; else only the first cut characters are written, the rest is counted */
    uint64_t total; /* out: the bytes read */
    bool cut_made;  /* out: characters were left out */
};
/* Writes one piece through buf (cap bytes). A UTF-8 sequence cut between two reads is held until it is whole, so the
 * output is the same whatever the read sizes. */
cn_status cli_out_piece(struct cli_out *out, struct cli_piece *piece, uint8_t *buf, uint32_t cap);

/* Statement ends. ';' outside strings, names and comments for openCypher, GQL and SQL/PGQ; a blank line outside a
 * triple-quoted string for Gremlin, GraphQL and SPARQL, where ';' is inside one request. */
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
/* Scans bytes[0, len) continuing the statement so far. Returns true at a statement end, with *body the bytes of this
 * call that belong to the statement and *used the bytes consumed (the terminator included); false with both len when
 * the statement goes on. A statement holding only blanks and comments is reported like any other. */
bool cli_split_scan(struct cli_split *split, const uint8_t *bytes, uint64_t len, uint64_t *body, uint64_t *used);
/* At the end of input: true when text is pending, which is the last statement. */
bool cli_split_pending(const struct cli_split *split);

enum : uint32_t { CLI_FORMAT_TABLE = 1, CLI_FORMAT_CSV, CLI_FORMAT_TSV, CLI_FORMAT_JSON, CLI_FORMAT_JSONL };
enum : uint32_t { CLI_REPEAT_PARAM = 1, CLI_REPEAT_ALLOW_READ, CLI_REPEAT_ALLOW_WRITE, CLI_REPEAT_TEMPLATE };

struct cli_options {
    const char *db;
    const char *statement;
    const char *file;
    const char *output;
    const char *temp_dir;
    uint64_t memory;     /* 0: 1/4 of RAM */
    uint64_t temp_limit; /* 0: the disk */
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

/* Parses argv[1..argc). repeat, when set, is called for each repeatable option in order with its value. CN_OK, or
 * CN_ERR_ARGUMENT with *message a static sentence and *bad the argument it is about (exit code 2). */
cn_status cli_args_parse(uint32_t argc, const char *const *argv, struct cli_options *out,
                         void (*repeat)(void *ctx, uint32_t kind, const char *value), void *ctx, const char **message,
                         const char **bad);
/* A size with an optional k, m, g or t suffix (powers of 1,024), at least 1. */
bool cli_size_parse(const char *text, uint64_t *out);
/* A language name to CN_LANG_*, 0 when unknown. */
uint32_t cli_lang_parse(const char *name);
/* A format name to CLI_FORMAT_*, 0 when unknown. */
uint32_t cli_format_parse(const char *name);

/* The dot commands of the interactive input. CLI_DOT_UNKNOWN is any other word. */
enum : uint32_t {
    CLI_DOT_HELP = 1,
    CLI_DOT_PARAM,
    CLI_DOT_PARAMS,
    CLI_DOT_RUN,
    CLI_DOT_FORMAT,
    CLI_DOT_LANGUAGE,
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
/* A dot command line: NUL-terminated, its first non-blank character a dot. It is cut in place, so word and arg point
 * into line. */
void cli_dot_parse(char *line, struct cli_dot *out);
/* name=type:value: the name, the CN_TYPE_* the engine parses the value as, and the value. */
bool cli_param_parse(const char *text, const char **name, uint32_t *name_len, uint32_t *type, const char **value);

#endif
