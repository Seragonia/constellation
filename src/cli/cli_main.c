/* The constellation program: opens a database, runs the statements of its argument, a file or standard input, and
 * prints their rows. It is a client of constellation.h. From os it uses the standard streams, the set-up and its own
 * files. Its memory is the CLI's own account (api_cli.h): values, the parameter table, dot lines and read blocks are
 * slabs. */
#include <math.h>
#include <string.h>

#include "api_cli.h"
#include "cli.h"
#include "os.h"

enum : uint32_t {
    CLI_EXIT_OK = 0,
    CLI_EXIT_STATEMENT = 1,
    CLI_EXIT_USAGE = 2,
    CLI_EXIT_OPEN = 3,
    CLI_EXIT_INTERRUPT = 130,
    CLI_OUT_BYTES = 65536,
    CLI_PIECE_BYTES = 65536,
    CLI_STRING_BIND_MIN = 1000, /* a string above this is bound through the value writer, in pieces */
};

/* A list of slabs of fixed-size elements. Each slab holds whole elements after its link. */
struct slab_list {
    uint8_t *first, *last;
    uint32_t slabs;
};

/* One parameter. Its text is the name, then the value, len bytes at `at` in the shared parameter chain. */
struct cli_param {
    uint64_t at, len;
    uint64_t hash; /* of the name, so a statement's names are matched without reading every parameter's */
    uint32_t name_len, type;
    char type_name[16];
};

/* One input being read: standard input, a -f file, or a file that a .read started. */
struct feed {
    struct cli_split split;
    cn_stmt_builder builder;
    struct cli_chain line; /* the dot line being read */
    uint64_t started_ns;   /* when the open statement began, for .timer */
    uint64_t at_line;      /* the line of the next byte of a file or a piped input, from 1; 0 for the terminal */
    uint64_t stmt_line;    /* the line of the open statement's first byte */
    bool in_dot;           /* a dot line is being read */
    bool line_start;       /* only blanks since the last line end */
    bool open;             /* a statement builder is open */
    bool skipping;         /* the open statement failed while it was added: its bytes are dropped up to its end */
    bool stopped;          /* the input ended early */
    bool suspend;          /* a .read started a file: this input waits until that file ends */
};

struct input {
    struct feed feed;
    os_file *file; /* null for standard input */
    uint8_t *block;
    uint64_t offset;
    uint32_t pos, len;
    bool eof;
};

/* The file of -o or .output: staged under a name of its own, then published under the final name when it ends. */
struct output {
    os_dir *dir;
    os_file *file;
    uint64_t offset;
    struct cli_chain final_name, staged_name;
    bool open;
};

/* The interactive terminal: the editor's line, the keys read and not yet taken, and the drawing, each in a slab, and
 * the history. This struct has a slab of its own. */
struct cli_term {
    struct cli_edit edit;
    struct cli_history history;
    bool history_on;
    uint32_t browse; /* the history entry shown, 0 for the line being typed */
    uint8_t *keys, *draw;
    uint32_t keys_pos, keys_len;
};

struct cli {
    struct cli_options opts;
    struct cli_term *term; /* null unless both standard streams are a terminal and no statement or file is given */
    struct cli_out out;    /* standard output, or the output file */
    struct slab_list params;
    struct cli_chain param_bytes; /* every parameter's text; a replaced one stays as dead bytes until a compaction */
    uint64_t param_dead;
    struct slab_list inputs;
    uint32_t n_params;
    uint32_t depth;
    uint64_t stmt_line; /* the input line of the statement being reported, 0 when it came from no numbered input */
    uint32_t argc;
    const char *const *argv;
    struct output output;
    struct cli_chain operation; /* the name --operation or .operation gave */
    bool bad_param;
    bool reported; /* a failed cell has been reported on standard error */
    bool terminal;
    bool err_terminal; /* standard error is a terminal */
    bool json_open;    /* the json array of this output has begun */
    bool json_first;   /* no result row printed yet in the json array */
    bool rows_only;    /* print_rows continues the previous result's rows: no column header */
    bool timer, quit, cap_set, argv_params_done;
    bool out_lost; /* a write to standard output failed: the reader is gone, so nothing more is reported */
    cn_status first_error;
    cn_db database;
    cn_conn conn;
    _Atomic uint32_t interrupts;
};

static struct cli cli;
static uint8_t out_buf[CLI_OUT_BYTES], piece_buf[CLI_PIECE_BYTES];

static cn_status out_flush(void *, const uint8_t *bytes, uint32_t n)
{
    cn_status status = os_std_write(1, bytes, n);
    if (status != CN_OK) cli.out_lost = true;
    return status;
}

static void err_text(const char *text)
{
    (void)os_std_write(2, text, (uint32_t)strlen(text));
}

static cn_status err_flush(void *, const uint8_t *bytes, uint32_t n)
{
    return os_std_write(2, bytes, n);
}

/* Text from data, the engine or the user (a message, a name, a path): escaped when standard error is a terminal. */
static void err_bytes(const void *bytes, uint64_t n)
{
    if (!cli.err_terminal) {
        for (const uint8_t *at = bytes; n > 0;) {
            const uint32_t k = n < UINT32_MAX ? (uint32_t)n : UINT32_MAX;
            (void)os_std_write(2, at, k);
            at += k;
            n -= k;
        }
        return;
    }
    uint8_t buf[256];
    struct cli_out out = {.buf = buf, .cap = sizeof buf, .flush = err_flush};
    cli_out_terminal(&out, bytes, n);
    (void)cli_out_flush(&out);
}

static void err_data(const char *text)
{
    err_bytes(text, strlen(text));
}

static void err_number(uint64_t value)
{
    char digits[24];
    uint32_t at = sizeof digits;
    do digits[--at] = (char)('0' + value % 10);
    while ((value /= 10) != 0);
    (void)os_std_write(2, digits + at, (uint32_t)(sizeof digits - at));
}

/* Reports the error of a refused call on standard error: its code, its message, and the offset in the statement. */
static void err_report(const char *what, cn_status status, const cn_error *error)
{
    if (cli.out_lost) return;
    if (cli.stmt_line != 0 && strcmp(what, "statement") == 0) {
        err_text("line ");
        err_number(cli.stmt_line);
        err_text(": ");
    }
    err_data(what);
    err_text(": error ");
    err_number(status);
    err_text(": ");
    err_data(cn_error_message(error));
    if (cn_error_position(error) != UINT64_MAX) {
        err_text(cn_error_phase(error) == CN_PHASE_OPEN ? " (log block " : " (at byte ");
        err_number(cn_error_position(error));
        err_text(")");
    }
    err_text("\n");
    // The offending name and the suggestions. A name is at most 64 bytes.
    char name[72];
    uint32_t n = 0;
    if (cn_error_name(error, name, sizeof name - 1, &n) == CN_OK && n != 0) {
        name[n] = 0;
        err_text("  near: ");
        err_data(name);
        err_text("\n");
    }
    for (uint32_t i = 0; cn_error_suggestion(error, i, name, sizeof name - 1, &n) == CN_OK; i++) {
        name[n] = 0;
        err_text(i == 0 ? "  did you mean: " : ", ");
        err_data(name);
        if (cn_error_suggestion(error, i + 1, name, sizeof name - 1, &n) != CN_OK) err_text("\n");
    }
}

/* A failure of the input: it is recorded for the exit code, and the input stops unless --continue-on-error is given. */
static bool feed_failed(cn_status status)
{
    if (status == CN_OK) return true;
    if (cli.first_error == CN_OK) cli.first_error = status;
    if (cli.opts.continue_on_error || cli.term != nullptr) return true;
    cli.quit = true;
    return false;
}

static void put(struct cli_out *out, const char *text)
{
    cli_out_bytes(out, text, strlen(text));
}

/* Each output, standard output or a file, holds one json array of its rows. */
static void json_begin(void)
{
    if (cli.json_open) return;
    put(&cli.out, "[");
    cli.json_open = cli.json_first = true;
}

static void json_end(void)
{
    if (cli.json_open) put(&cli.out, "]\n");
    cli.json_open = false;
}

static void put_u64(struct cli_out *out, uint64_t value)
{
    char digits[24];
    uint32_t at = sizeof digits;
    do digits[--at] = (char)('0' + value % 10);
    while ((value /= 10) != 0);
    cli_out_bytes(out, digits + at, sizeof digits - at);
}

/* Reports a failed cell or column: its code, and the engine's message when it gave one. Sets the flag that keeps
 * print_rows from reporting the same failure again. */
static void err_cell(cn_status status, const char *message)
{
    cli.reported = true;
    if (cli.out_lost) return;
    err_text("statement: error ");
    err_number(status);
    if (message != nullptr && message[0] != '\0') {
        err_text(": ");
        err_data(message);
    }
    err_text("\n");
}

/* A cell or a column name is written in pieces. Each piece is read from its source at an offset, so a value of any size
 * streams through piece_buf. */
struct bytes_src {
    const uint8_t *ptr;
    uint64_t len;
};

static cn_status read_bytes(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct bytes_src *src = ctx;
    uint64_t left = src->len - offset;
    *n = left < cap ? (uint32_t)left : cap;
    if (*n > 0) memcpy(dst, src->ptr + offset, *n);
    return CN_OK;
}

struct text_src {
    const cn_value *value;
    uint32_t style;
};

static cn_status read_text(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct text_src *src = ctx;
    uint8_t done = 0;
    cn_status status = cn_value_text(src->value, src->style, offset, (char *)dst, cap, n, &done);
    if (status != CN_OK) err_cell(status, nullptr);
    return status;
}

static cn_status read_chain(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct cli_chain *chain = ctx;
    uint64_t left = chain->len - offset;
    uint32_t want = left < cap ? (uint32_t)left : cap;
    *n = 0;
    while (*n < want) {
        const uint8_t *piece = nullptr;
        uint32_t k = cli_chain_at(chain, offset + *n, &piece);
        if (k > want - *n) k = want - *n;
        memcpy(dst + *n, piece, k);
        *n += k;
    }
    return CN_OK;
}

struct lob_src {
    cn_lob lob;
    cn_error error;
};

static cn_status read_lob(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct lob_src *src = ctx;
    cn_status status = cn_lob_read(src->lob, offset, dst, cap, n, &src->error);
    if (status != CN_OK) err_cell(status, cn_error_message(&src->error));
    return status;
}

struct column_src {
    cn_result result;
    uint32_t col;
    uint64_t len;
};

static cn_status read_column(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct column_src *src = ctx;
    *n = 0;
    if (offset >= src->len) return CN_OK;
    return cn_result_column_name(src->result, src->col, offset, (char *)dst, cap, n);
}

/* The mode of a text in the format: JSON for the JSON formats, and the field of csv and tsv. For a table it is the text
 * as the terminal shows it, or as it is when the output is not a terminal. */
static uint32_t text_mode(uint32_t format)
{
    if (format == CLI_FORMAT_CSV) return CLI_OUT_CSV;
    if (format == CLI_FORMAT_TSV) return CLI_OUT_TSV;
    if (format == CLI_FORMAT_JSON || format == CLI_FORMAT_JSONL) return CLI_OUT_JSON;
    return cli.terminal || cli.opts.escape_controls ? CLI_OUT_TERMINAL : CLI_OUT_RAW;
}

/* A table shows the first characters of a cell and says how long the cell is. */
enum : uint32_t { CLI_TABLE_CHARS = 256 };

static uint32_t cell_cut(uint32_t format)
{
    return format == CLI_FORMAT_TABLE ? CLI_TABLE_CHARS : 0;
}

static cn_status put_piece(struct cli_out *out, uint32_t mode, uint32_t cut, bool hex, cli_read_fn read, void *ctx)
{
    struct cli_piece piece = {
        .read = read, .ctx = ctx, .hex = hex, .escape = cli.opts.escape_controls, .mode = mode, .cut = cut};
    cn_status status = cli_out_piece(out, &piece, piece_buf, sizeof piece_buf);
    if (status != CN_OK) return status;
    if (piece.cut_made) {
        put(out, " ... (");
        put_u64(out, piece.total);
        put(out, " bytes)");
    }
    return CN_OK;
}

/* The text of a large vector, made in runs of VEC_RUN elements. The lob holds the element kind, the dimension and the
 * elements, and each run is printed as a small vector whose brackets are dropped. */
enum : uint32_t { VEC_RUN = 32 };

struct vector_src {
    struct lob_src lob;
    uint32_t style;
    uint8_t element;
    uint32_t size, dim, next; /* element bytes, elements, the next element to print */
    uint32_t len, pos;        /* the run's text in text, and how much of it is written */
    char text[VEC_RUN * 32];
};

/* The text of the next run: "[" before the first, the separator before the others, "]" after the last. */
static cn_status vector_fill(struct vector_src *src)
{
    uint8_t elements[VEC_RUN * 8];
    uint32_t k = src->dim - src->next < VEC_RUN ? src->dim - src->next : VEC_RUN;
    for (uint32_t done = 0; done < k * src->size;) {
        uint32_t n = 0;
        CN_TRY(cn_lob_read(src->lob.lob, 5 + (uint64_t)src->next * src->size + done, elements + done,
                           k * src->size - done, &n, &src->lob.error));
        if (n == 0) return CN_ERR_CORRUPT_PAGE;
        done += n;
    }
    const char *sep = src->style == CN_TEXT_JSON ? "," : ", ";
    uint32_t head = src->next == 0 ? 0 : (uint32_t)strlen(sep) - 1;
    if (src->next != 0) memcpy(src->text, sep, head);
    cn_value run = {.type = CN_TYPE_VECTOR, .u.vector = {.element = src->element, .dim = k, .data = elements}};
    uint32_t n = 0;
    uint8_t whole = 0;
    CN_TRY(cn_value_text(&run, src->style, 0, src->text + head, sizeof src->text - head, &n, &whole));
    if (!whole || n < 2) return CN_ERR_INTERNAL;
    // The run's "[" becomes the last byte of the separator, and its "]" stays only after the last run.
    if (src->next != 0) src->text[head] = sep[head];
    src->next += k;
    src->len = head + n - (src->next == src->dim ? 0 : 1);
    src->pos = 0;
    return CN_OK;
}

static cn_status read_vector(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct vector_src *src = ctx;
    *n = 0;
    if (offset == 0) src->next = src->len = src->pos = 0;
    cn_status status = CN_OK;
    while (status == CN_OK && *n < cap) {
        if (src->pos == src->len) {
            if (src->next == src->dim) break;
            status = vector_fill(src);
            continue;
        }
        uint32_t take = src->len - src->pos < cap - *n ? src->len - src->pos : cap - *n;
        memcpy(dst + *n, src->text + src->pos, take);
        src->pos += take, *n += take;
    }
    if (status != CN_OK) err_cell(status, cn_error_message(&src->lob.error));
    return status;
}

/* A large string, bytes or vector value, read through its lob. */
static cn_status put_large(struct cli_out *out, uint32_t format, uint32_t type, cn_lob lob)
{
    bool json = format == CLI_FORMAT_JSON || format == CLI_FORMAT_JSONL;
    if (type == CN_TYPE_VECTOR) {
        struct vector_src src = {.lob.lob = lob, .style = json ? CN_TEXT_JSON : CN_TEXT_PLAIN};
        uint8_t head[5];
        uint32_t n = 0;
        cn_status status = cn_lob_read(lob, 0, head, sizeof head, &n, &src.lob.error);
        if (status == CN_OK && n != sizeof head) status = CN_ERR_CORRUPT_PAGE;
        if (status != CN_OK) {
            err_cell(status, cn_error_message(&src.lob.error));
            return status;
        }
        src.element = head[0];
        memcpy(&src.dim, head + 1, 4);
        src.size = src.element == CN_VEC_F64 ? 8 : src.element == CN_VEC_F32 ? 4 : src.element == CN_VEC_F16 ? 2 : 1;
        return put_piece(out, json ? CLI_OUT_JSON_TEXT : text_mode(format), cell_cut(format), false, read_vector, &src);
    }
    // The lob of a large decimal is its text, and that of a large RDF literal is its lexical form.
    struct lob_src src = {.lob = lob};
    return put_piece(out, text_mode(format), cell_cut(format), type == CN_TYPE_BYTES, read_lob, &src);
}

/* The $type of a value that JSON gives as a string, typed under --json-typed: a decimal, NaN or an infinity, and a date
 * or datetime whose year is outside 0 to 9999, which its text writes with a sign. nullptr for the others. */
static const char *json_wrapper(const cn_value *value)
{
    if (value->flags != 0) return nullptr;
    if (value->type == CN_TYPE_DECIMAL) return "decimal";
    if (value->type == CN_TYPE_FLOAT64) return isfinite(value->u.f64) ? nullptr : "float";
    if (value->type != CN_TYPE_DATE && value->type != CN_TYPE_LOCAL_DATETIME && value->type != CN_TYPE_DATETIME)
        return nullptr;
    char first = 0;
    uint32_t n = 0;
    uint8_t done = 0;
    if (cn_value_text(value, CN_TEXT_PLAIN, 0, &first, 1, &n, &done) != CN_OK || (first != '-' && first != '+'))
        return nullptr;
    return value->type == CN_TYPE_DATE ? "date" : value->type == CN_TYPE_DATETIME ? "datetime" : "localdatetime";
}

static cn_status put_json_element(struct cli_out *out, cn_batch batch, const cn_value *value);

/* A value that is no list, map or path, as JSON: a string, bytes (as hex), a node, a relationship or a scalar's text.
 */
static cn_status put_json_scalar(struct cli_out *out, cn_batch batch, const cn_value *value)
{
    if (value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES) {
        struct bytes_src src = {.ptr = value->u.bytes.ptr, .len = value->u.bytes.len};
        return put_piece(out, CLI_OUT_JSON, 0, value->type == CN_TYPE_BYTES, read_bytes, &src);
    }
    if (value->type == CN_TYPE_NODE || value->type == CN_TYPE_RELATIONSHIP) return put_json_element(out, batch, value);
    const char *wrap = json_wrapper(value);
    if (wrap != nullptr) {
        if (value->type == CN_TYPE_FLOAT64 && !cli.opts.json_typed) {
            err_cell(CN_ERR_TYPE_UNREPRESENTABLE, "NaN and the infinities need --json-typed in JSON");
            return CN_ERR_TYPE_UNREPRESENTABLE;
        }
        if (cli.opts.json_typed) {
            put(out, "{\"$type\":\"");
            put(out, wrap);
            put(out, "\",\"value\":");
        }
        struct text_src src = {.value = value, .style = CN_TEXT_PLAIN};
        cn_status status = put_piece(out, CLI_OUT_JSON, 0, false, read_text, &src);
        if (cli.opts.json_typed) put(out, "}");
        return status;
    }
    struct text_src src = {.value = value, .style = CN_TEXT_JSON};
    return put_piece(out, CLI_OUT_JSON_TEXT, 0, false, read_text, &src);
}

static bool is_container(const cn_value *value)
{
    return value->type == CN_TYPE_LIST || value->type == CN_TYPE_SET || value->type == CN_TYPE_MAP ||
           value->type == CN_TYPE_PATH;
}

static cn_status chain_flush(void *ctx, const uint8_t *bytes, uint32_t n)
{
    return cli_chain_append(ctx, bytes, n);
}

/* Per open container, one byte in a chain used as a stack: a list or path, a map before a key, a map before a value.
 * The chain keeps its deepest length, and a level is rewritten in place. */
enum : uint8_t { LEVEL_LIST, LEVEL_KEY, LEVEL_VALUE };

static uint8_t *level_at(struct cli_chain *levels, uint64_t depth)
{
    const uint8_t *at = nullptr;
    (void)cli_chain_at(levels, depth, &at);
    return (uint8_t *)at;
}

static cn_status level_push(struct cli_chain *levels, uint64_t depth, uint8_t level)
{
    if (depth == levels->len) return cli_chain_append(levels, &level, 1);
    *level_at(levels, depth) = level;
    return CN_OK;
}

/* The value a reader walks, as JSON: a list, map or path (as an array of nodes and relationships), or a scalar. An
 * item has a comma unless the event before it opened a container or key. A JSON key is a string, so a typed key
 * (Gremlin's group of numbers, dates, vertices or lists) is written as the string of its text. The reader is closed. */
static cn_status put_json_reader(struct cli_out *out, cn_batch batch, cn_value_reader reader)
{
    cn_value_event event = 0;
    cn_value scalar;
    cn_error error = {0};
    bool opened = true;
    struct cli_chain levels = {0}, key_text = {0};
    uint8_t stage[1024];
    struct cli_out key_out = {.buf = stage, .cap = sizeof stage, .flush = chain_flush, .ctx = &key_text};
    struct cli_out *to = out;
    uint64_t depth = 0, key_depth = 0;
    cn_status status = CN_OK;
    while ((status = cn_value_reader_next(reader, &event, &scalar, &error)) == CN_OK && event != CN_VE_END) {
        bool begin = event == CN_VE_LIST_BEGIN || event == CN_VE_PATH_BEGIN || event == CN_VE_MAP_BEGIN;
        uint8_t *parent = depth == 0 ? nullptr : level_at(&levels, depth - 1);
        if (event == CN_VE_LIST_END || event == CN_VE_PATH_END || event == CN_VE_MAP_END) {
            put(to, event == CN_VE_MAP_END ? "}" : "]");
            opened = false;
            depth--;
            parent = depth == 0 ? nullptr : level_at(&levels, depth - 1);
            if (depth != 0 && depth == key_depth) {
                key_depth = 0;
                to = out;
                status = cli_out_flush(&key_out);
                if (status == CN_OK) status = put_piece(out, CLI_OUT_JSON, 0, false, read_chain, &key_text);
                cli_chain_free(&key_text);
                put(out, ":");
                opened = true;
                *parent = LEVEL_VALUE;
            } else if (parent != nullptr && *parent == LEVEL_VALUE) {
                *parent = LEVEL_KEY;
            }
            if (status != CN_OK) break;
            continue;
        }
        if (!opened) put(to, ",");
        opened = event == CN_VE_MAP_KEY || begin;
        if (begin && parent != nullptr && *parent == LEVEL_KEY && key_depth == 0) {
            key_depth = depth;
            key_out.status = CN_OK;
            to = &key_out;
        }
        if (begin) {
            put(to, event == CN_VE_MAP_BEGIN ? "{" : "[");
            status = level_push(&levels, depth++, event == CN_VE_MAP_BEGIN ? LEVEL_KEY : LEVEL_LIST);
        } else if (event == CN_VE_MAP_KEY && !(scalar.flags & CN_VALUE_LARGE)) {
            struct bytes_src key = {.ptr = scalar.u.bytes.ptr, .len = scalar.u.bytes.len};
            struct text_src typed = {.value = &scalar, .style = CN_TEXT_PLAIN};
            if (scalar.type == CN_TYPE_STRING) {
                status = put_piece(to, CLI_OUT_JSON, 0, false, read_bytes, &key);
            } else if (scalar.type == CN_TYPE_NODE || scalar.type == CN_TYPE_RELATIONSHIP) {
                struct cli_chain element = {0};
                uint8_t piece[256];
                struct cli_out element_out = {.buf = piece, .cap = sizeof piece, .flush = chain_flush, .ctx = &element};
                status = put_json_scalar(&element_out, batch, &scalar);
                if (status == CN_OK) status = cli_out_flush(&element_out);
                if (status == CN_OK) status = put_piece(to, CLI_OUT_JSON, 0, false, read_chain, &element);
                cli_chain_free(&element);
            } else {
                status = put_piece(to, CLI_OUT_JSON, 0, false, read_text, &typed);
            }
            put(to, ":");
            *parent = LEVEL_VALUE;
        } else if (event == CN_VE_LARGE_SCALAR || event == CN_VE_MAP_KEY) {
            cn_lob lob = {0};
            status = cn_value_reader_lob(reader, &lob);
            if (status == CN_OK) {
                status = put_large(to, CLI_FORMAT_JSONL, scalar.type, lob);
                (void)cn_lob_close(lob);
            }
            if (event == CN_VE_MAP_KEY) {
                put(to, ":");
                *parent = LEVEL_VALUE;
            } else if (parent != nullptr && *parent == LEVEL_VALUE) {
                *parent = LEVEL_KEY;
            }
        } else {
            status = put_json_scalar(to, batch, &scalar);
            if (parent != nullptr && *parent == LEVEL_VALUE) *parent = LEVEL_KEY;
        }
        if (status != CN_OK) break;
    }
    cli_chain_free(&levels);
    cli_chain_free(&key_text);
    cn_status closed = cn_value_reader_close(reader);
    if (status == CN_OK) status = closed;
    if (status != CN_OK && !cli.reported) err_cell(status, cn_error_message(&error));
    return status;
}

static cn_status put_json_container(struct cli_out *out, cn_batch batch, uint32_t col, uint32_t row)
{
    cn_value_reader reader = {0};
    cn_error error = {0};
    cn_status status = cn_value_reader_open(batch, col, row, &reader, &error);
    if (status != CN_OK) {
        err_cell(status, cn_error_message(&error));
        return status;
    }
    return put_json_reader(out, batch, reader);
}

/* A part of a node or relationship through cn_element_open: its labels, its properties, or with type the first
 * label alone, which is a relationship's type. */
static cn_status put_json_part(struct cli_out *out, cn_batch batch, const cn_value *value, uint32_t part, bool type)
{
    cn_value_reader reader = {0};
    cn_error error = {0};
    cn_status status = cn_element_open(batch, value, part, nullptr, 0, &reader, &error);
    if (status != CN_OK) {
        err_cell(status, cn_error_message(&error));
        return status;
    }
    if (!type) return put_json_reader(out, batch, reader);
    cn_value_event event = 0;
    cn_value label = {0};
    while ((status = cn_value_reader_next(reader, &event, &label, &error)) == CN_OK && event != CN_VE_END &&
           !(event == CN_VE_SCALAR && label.type == CN_TYPE_STRING));
    if (status == CN_OK) status = event == CN_VE_END ? CN_ERR_INTERNAL : put_json_scalar(out, batch, &label);
    cn_status closed = cn_value_reader_close(reader);
    if (status == CN_OK) status = closed;
    if (status != CN_OK && !cli.reported) err_cell(status, cn_error_message(&error));
    return status;
}

/* A node as {"id", "labels", "properties"}, a relationship as {"id", "start", "end", "type", "properties"}. */
static cn_status put_json_element(struct cli_out *out, cn_batch batch, const cn_value *value)
{
    bool node = value->type == CN_TYPE_NODE;
    put(out, "{\"id\":");
    put_u64(out, node ? value->u.node.id : value->u.relationship.id);
    if (!node) {
        put(out, ",\"start\":");
        put_u64(out, value->u.relationship.start);
        put(out, ",\"end\":");
        put_u64(out, value->u.relationship.end);
    }
    put(out, node ? ",\"labels\":" : ",\"type\":");
    cn_status status = put_json_part(out, batch, value, CN_PART_LABELS, !node);
    put(out, ",\"properties\":");
    if (status == CN_OK) status = put_json_part(out, batch, value, CN_PART_PROPERTIES, false);
    put(out, "}");
    return status;
}

/* A node, relationship, list, map or path in a plain format. Its JSON is collected first, then written as a field of
 * the format, because the field's quotes depend on its text. */
static cn_status put_collected(struct cli_out *out, uint32_t format, cn_batch batch, uint32_t col, uint32_t row,
                               const cn_value *value)
{
    struct cli_chain text = {0};
    uint8_t stage[1024];
    struct cli_out collect = {.buf = stage, .cap = sizeof stage, .flush = chain_flush, .ctx = &text};
    cn_status status =
        is_container(value) ? put_json_container(&collect, batch, col, row) : put_json_scalar(&collect, batch, value);
    if (status == CN_OK) status = cli_out_flush(&collect);
    if (status == CN_OK) status = put_piece(out, text_mode(format), cell_cut(format), false, read_chain, &text);
    cli_chain_free(&text);
    return status;
}

/* A large cell: its lob is opened on the batch, read in pieces, and closed. */
static cn_status put_large_cell(struct cli_out *out, uint32_t format, cn_batch batch, uint32_t col, uint32_t row,
                                const cn_value *value)
{
    cn_lob lob = {0};
    cn_error error = {0};
    cn_status status = cn_lob_open(batch, col, row, &lob, &error);
    if (status != CN_OK) {
        err_cell(status, cn_error_message(&error));
        return status;
    }
    status = put_large(out, format, value->type, lob);
    (void)cn_lob_close(lob);
    return status;
}

/* One cell of a row, as its format writes it: the JSON value for a JSON format, otherwise the field of csv, tsv or
 * table, where a null is an empty field. */
static cn_status put_cell(struct cli_out *out, uint32_t format, cn_batch batch, uint32_t col, uint32_t row,
                          const cn_value *value)
{
    bool json = format == CLI_FORMAT_JSON || format == CLI_FORMAT_JSONL;
    if ((value->flags & CN_VALUE_LARGE) && !is_container(value))
        return put_large_cell(out, format, batch, col, row, value);
    if (json) {
        if (is_container(value)) return put_json_container(out, batch, col, row);
        return put_json_scalar(out, batch, value);
    }
    if (value->type == CN_TYPE_NULL || value->type == CN_TYPE_UNBOUND) return CN_OK;
    if (is_container(value) || value->type == CN_TYPE_NODE || value->type == CN_TYPE_RELATIONSHIP)
        return put_collected(out, format, batch, col, row, value);
    if (value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES) {
        struct bytes_src src = {.ptr = value->u.bytes.ptr, .len = value->u.bytes.len};
        return put_piece(out, text_mode(format), cell_cut(format), value->type == CN_TYPE_BYTES, read_bytes, &src);
    }
    struct text_src src = {.value = value, .style = CN_TEXT_PLAIN};
    return put_piece(out, text_mode(format), cell_cut(format), false, read_text, &src);
}

/* A column's name, written as a cell of the format. */
static cn_status put_column(struct cli_out *out, cn_result result, uint32_t col, uint32_t format)
{
    struct column_src src = {.result = result, .col = col};
    uint32_t type = 0;
    cn_status status = cn_result_column(result, col, &src.len, &type);
    if (status != CN_OK) return status;
    return put_piece(out, text_mode(format), 0, false, read_column, &src);
}

static void put_separator(uint32_t format, bool last)
{
    if (format == CLI_FORMAT_CSV || format == CLI_FORMAT_TSV)
        put(&cli.out, last ? "\r\n" : format == CLI_FORMAT_CSV ? "," : "\t");
    else
        put(&cli.out, last ? "\n" : " | ");
}

/* Whether print_rows prints a row. ctx is the caller's. */
typedef bool row_filter(cn_batch batch, uint32_t row, const void *ctx);

/* ---- The table format: widths from the first batch, wider cells wrapped onto further lines ---- */

static cn_status list_at(struct slab_list *list, uint32_t index, uint32_t size, void **out);
static void list_free(struct slab_list *list);

/* A cell's text seen through a window: the characters from `from` to `to` go to dst, and all are counted. */
struct cell_window {
    struct cli_out *dst;
    uint64_t from, to;
    uint64_t chars, shown;
    bool taking; /* the last character is passed on: its bytes may go on in the next flush */
};

static cn_status window_flush(void *ctx, const uint8_t *bytes, uint32_t n)
{
    struct cell_window *w = ctx;
    uint32_t run = 0;
    bool taking = w->taking;
    for (uint32_t i = 0; i < n; i++) {
        // A continuation byte belongs to the character before it.
        if ((bytes[i] & 0xC0) != 0x80) {
            bool take = w->chars >= w->from && w->chars < w->to;
            w->chars++;
            w->shown += take;
            if (take != taking) {
                if (taking) cli_out_bytes(w->dst, bytes + run, i - run);
                run = i;
                taking = take;
            }
        }
    }
    if (taking) cli_out_bytes(w->dst, bytes + run, n - run);
    w->taking = taking;
    return CN_OK;
}

/* The row a table line comes from: the column names when batch is null. */
struct table_row {
    cn_result result;
    cn_batch batch;
    uint32_t row;
};

static cn_status table_render(const struct table_row *src, uint32_t col, struct cell_window *w)
{
    uint8_t stage[256];
    struct cli_out view = {.buf = stage, .cap = sizeof stage, .flush = window_flush, .ctx = w};
    cn_status status = CN_OK;
    if (src->batch.v == 0) {
        status = put_column(&view, src->result, col, CLI_FORMAT_TABLE);
    } else {
        cn_value value;
        status = cn_batch_value(src->batch, col, src->row, &value);
        if (status == CN_OK) status = put_cell(&view, CLI_FORMAT_TABLE, src->batch, col, src->row, &value);
    }
    return status == CN_OK ? cli_out_flush(&view) : status;
}

static uint32_t *width_at(struct slab_list *widths, uint32_t col)
{
    void *at = nullptr;
    (void)list_at(widths, col, sizeof(uint32_t), &at); // table_layout took every slab
    return at;
}

/* One row in as many lines as its widest cell needs: line k shows characters k * width to (k + 1) * width of each. */
static cn_status table_print(const struct table_row *src, uint32_t n_cols, struct slab_list *widths)
{
    uint64_t lines = 1;
    for (uint64_t line = 0; line < lines; line++) {
        for (uint32_t col = 0; col < n_cols; col++) {
            uint32_t width = *width_at(widths, col);
            struct cell_window w = {.dst = &cli.out, .from = line * width, .to = (line + 1) * width};
            CN_TRY(table_render(src, col, &w));
            if (line == 0 && (w.chars + width - 1) / width > lines) lines = (w.chars + width - 1) / width;
            if (col + 1 == n_cols) {
                put(&cli.out, "\n");
                break;
            }
            for (uint64_t pad = w.shown; pad < width; pad++) put(&cli.out, " ");
            put(&cli.out, " | ");
        }
    }
    return CN_OK;
}

/* Each column is as wide as the widest of its name and its cells in the batch's printed rows, at least 1. The column
 * names are then printed at those widths. Row 0 stands for the names. */
static cn_status table_layout(cn_result result, cn_batch batch, uint32_t n_cols, row_filter *keep, const void *ctx,
                              struct slab_list *widths)
{
    uint32_t rows = 0;
    if (batch.v != 0) CN_TRY(cn_batch_rows(batch, &rows));
    for (uint32_t col = 0; col < n_cols; col++) {
        void *at = nullptr;
        CN_TRY(list_at(widths, col, sizeof(uint32_t), &at));
        uint32_t width = 1;
        for (uint32_t row = 0; row <= rows; row++) {
            if (row != 0 && keep != nullptr && !keep(batch, row - 1, ctx)) continue;
            struct table_row src = {.result = result, .batch = row == 0 ? (cn_batch){0} : batch, .row = row - 1};
            struct cell_window w = {.dst = &cli.out};
            CN_TRY(table_render(&src, col, &w));
            if (w.chars > width) width = w.chars > UINT32_MAX ? UINT32_MAX : (uint32_t)w.chars;
        }
        memcpy(at, &width, sizeof width);
    }
    if (cli.rows_only) return CN_OK;
    struct table_row names = {.result = result};
    return table_print(&names, n_cols, widths);
}

static cn_status print_rows(cn_result result, uint32_t format, row_filter *keep, const void *ctx)
{
    cn_batch batch;
    cn_error error = {0};
    uint32_t n_cols = 0;
    struct cli_out *out = &cli.out;
    bool json = format == CLI_FORMAT_JSON || format == CLI_FORMAT_JSONL;
    bool table = format == CLI_FORMAT_TABLE, laid = false;
    struct slab_list widths = {0};
    bool next_failed = false;
    cli.reported = false;
    if (format == CLI_FORMAT_JSON) json_begin();
    cn_status status = cn_result_column_count(result, &n_cols);
    for (uint32_t col = 0; status == CN_OK && !json && !table && !cli.rows_only && col < n_cols; col++) {
        status = put_column(out, result, col, format);
        if (status == CN_OK) put_separator(format, col + 1 == n_cols);
    }
    while (status == CN_OK) {
        status = cn_result_next(result, &batch, &error);
        if (table && !laid && (status == CN_OK || status == CN_EOF)) {
            laid = true;
            cn_status made = table_layout(result, status == CN_OK ? batch : (cn_batch){0}, n_cols, keep, ctx, &widths);
            if (made != CN_OK) {
                if (status == CN_OK) (void)cn_batch_release(batch);
                status = made;
                break;
            }
        }
        if (status != CN_OK) {
            next_failed = true;
            break;
        }
        uint32_t rows = 0;
        status = cn_batch_rows(batch, &rows);
        for (uint32_t row = 0; status == CN_OK && row < rows; row++) {
            // Queued batches come back without a turn of the engine, so its interrupt poll never runs while rows
            // stream: they stop here, and closing the result cancels the run.
            if (atomic_load(&cli.interrupts) != 0) {
                status = CN_ERR_CANCELLED;
                err_cell(status, "the statement was cancelled");
                break;
            }
            if (keep != nullptr && !keep(batch, row, ctx)) continue;
            // A row whose cell fails is taken back while its bytes are still in the buffer.
            const uint32_t row_at = out->len;
            const uint64_t row_flushes = out->flushes;
            const bool row_first = cli.json_first;
            if (format == CLI_FORMAT_JSON) put(out, cli.json_first ? "" : ",\n");
            cli.json_first = false;
            if (json) put(out, "{");
            if (table) {
                struct table_row src = {.result = result, .batch = batch, .row = row};
                status = table_print(&src, n_cols, &widths);
            }
            for (uint32_t col = 0; status == CN_OK && !table && col < n_cols; col++) {
                cn_value value;
                status = cn_batch_value(batch, col, row, &value);
                if (status != CN_OK) break;
                if (json) {
                    status = put_column(out, result, col, format);
                    put(out, ":");
                    if (status == CN_OK) status = put_cell(out, format, batch, col, row, &value);
                    put(out, col + 1 == n_cols ? "" : ",");
                } else {
                    status = put_cell(out, format, batch, col, row, &value);
                    if (status == CN_OK) put_separator(format, col + 1 == n_cols);
                }
            }
            if (status == CN_OK && json) put(out, format == CLI_FORMAT_JSONL ? "}\n" : "}");
            if (status != CN_OK && out->flushes == row_flushes) {
                out->len = row_at;
                cli.json_first = row_first;
            }
        }
        (void)cn_batch_release(batch);
        // Rows leave as they arrive, one batch at a time.
        if (status == CN_OK) status = cli_out_flush(out);
    }
    list_free(&widths);
    if (status == CN_EOF) return CN_OK;
    if (!cli.reported) {
        if (next_failed)
            err_report("statement", status, &error);
        else
            err_cell(status, nullptr);
    }
    return status;
}

/* ---- Slab lists: the parameter table and the stack of inputs ---- */

static uint8_t *list_next(const uint8_t *slab)
{
    uint8_t *next = nullptr;
    memcpy(&next, slab, sizeof next);
    return next;
}

static void list_link(uint8_t *slab, uint8_t *next)
{
    memcpy(slab, &next, sizeof next);
}

/* The element at index, of size bytes, in the list. Its slabs are taken as the index needs them. */
static cn_status list_at(struct slab_list *list, uint32_t index, uint32_t size, void **out)
{
    uint32_t per = CLI_SLAB_PAYLOAD / size;
    uint32_t need = index / per + 1;
    while (list->slabs < need) {
        uint8_t *slab = nullptr;
        CN_TRY(cn_cli_slab_get(&slab));
        list_link(slab, nullptr);
        if (list->last == nullptr)
            list->first = slab;
        else
            list_link(list->last, slab);
        list->last = slab;
        list->slabs++;
    }
    uint8_t *slab = list->first;
    for (uint32_t k = index / per; k > 0; k--) slab = list_next(slab);
    *out = slab + 8 + (index % per) * size;
    return CN_OK;
}

static void list_free(struct slab_list *list)
{
    for (uint8_t *slab = list->first; slab != nullptr;) {
        uint8_t *next = list_next(slab);
        cn_cli_slab_put(slab);
        slab = next;
    }
    *list = (struct slab_list){0};
}

static struct cli_param *param_at(uint32_t index)
{
    void *out = nullptr;
    (void)list_at(&cli.params, index, sizeof(struct cli_param), &out);
    return out;
}

enum : uint64_t { NAME_HASH_SEED = 0xcbf29ce484222325u };

/* FNV-1a over the pieces of a parameter name. The names are the user's own, so no seed is kept secret. */
static uint64_t name_hash(uint64_t hash, const uint8_t *bytes, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) hash = (hash ^ bytes[i]) * 0x100000001b3u;
    return hash;
}

/* The parameter's text from off: returns how many bytes are contiguous at *ptr, up to the end of its text. */
static uint32_t param_piece(const struct cli_param *param, uint64_t off, const uint8_t **ptr)
{
    uint32_t k = cli_chain_at(&cli.param_bytes, param->at + off, ptr);
    return k > param->len - off ? (uint32_t)(param->len - off) : k;
}

/* The bytes of a chain from `from` to `to` appended to dst. */
static cn_status chain_copy(struct cli_chain *dst, const struct cli_chain *src, uint64_t from, uint64_t to)
{
    for (uint64_t at = from; at < to;) {
        const uint8_t *piece = nullptr;
        uint32_t k = cli_chain_at(src, at, &piece);
        if (k > to - at) k = (uint32_t)(to - at);
        CN_TRY(cli_chain_append(dst, piece, k));
        at += k;
    }
    return CN_OK;
}

/* Rewrites the parameter chain with only the live texts, once the dead bytes outweigh them. A failure keeps the old
 * chain, which stays correct. */
static void param_compact(void)
{
    if (cli.param_dead < CLI_SLAB_PAYLOAD || cli.param_dead * 2 < cli.param_bytes.len) return;
    struct cli_chain fresh = {0};
    for (uint32_t i = 0; i < cli.n_params; i++) {
        const struct cli_param *param = param_at(i);
        if (chain_copy(&fresh, &cli.param_bytes, param->at, param->at + param->len) != CN_OK) {
            cli_chain_free(&fresh);
            return;
        }
    }
    uint64_t at = 0;
    for (uint32_t i = 0; i < cli.n_params; i++) {
        struct cli_param *param = param_at(i);
        param->at = at;
        at += param->len;
    }
    cli_chain_free(&cli.param_bytes);
    cli.param_bytes = fresh;
    cli.param_dead = 0;
}

/* Stores a parameter whose text is built. An entry of the same name is replaced only once the new text is stored, so a
 * refusal leaves the old value. Frees the chain in every case. */
static cn_status param_put(struct cli_chain *text, uint32_t name_len, uint32_t type, const char *type_name)
{
    uint64_t hash = NAME_HASH_SEED;
    for (uint64_t at = 0; at < name_len;) {
        const uint8_t *piece = nullptr;
        uint32_t k = cli_chain_at(text, at, &piece);
        if (k > name_len - at) k = (uint32_t)(name_len - at);
        hash = name_hash(hash, piece, k);
        at += k;
    }
    uint32_t found = UINT32_MAX;
    for (uint32_t i = 0; i < cli.n_params && found == UINT32_MAX; i++) {
        const struct cli_param *param = param_at(i);
        if (param->name_len != name_len || param->hash != hash) continue;
        // The names are compared through the new text, which starts with the name.
        bool same = true;
        for (uint64_t at = 0; same && at < name_len;) {
            const uint8_t *a = nullptr, *b = nullptr;
            uint32_t ka = param_piece(param, at, &a);
            uint32_t kb = cli_chain_at(text, at, &b);
            uint64_t k2 = name_len - at;
            if (ka > k2) ka = (uint32_t)k2;
            if (kb > ka) kb = ka;
            if (memcmp(a, b, kb) != 0) same = false;
            at += kb;
        }
        if (same) found = i;
    }
    uint64_t start = cli.param_bytes.len;
    cn_status status = chain_copy(&cli.param_bytes, text, 0, text->len);
    struct cli_param *slot = nullptr;
    if (status == CN_OK && found == UINT32_MAX) {
        status = list_at(&cli.params, cli.n_params, sizeof(struct cli_param), (void **)&slot);
        if (status == CN_OK) {
            *slot = (struct cli_param){0};
            cli.n_params++;
        }
    } else if (status == CN_OK) {
        slot = param_at(found);
        cli.param_dead += slot->len;
    }
    cli_chain_free(text);
    if (status != CN_OK) {
        cli.param_dead += cli.param_bytes.len - start;
        return status;
    }
    slot->at = start;
    slot->len = cli.param_bytes.len - start;
    slot->hash = hash;
    slot->name_len = name_len;
    slot->type = type;
    memset(slot->type_name, 0, sizeof slot->type_name);
    memcpy(slot->type_name, type_name, strlen(type_name) < 15 ? strlen(type_name) : 15);
    param_compact();
    return CN_OK;
}

/* Copies the len bytes of a chain that start at `from` to dst. */
static cn_status chain_copy_to(void *dst, const struct cli_chain *chain, uint64_t from, uint64_t len)
{
    uint8_t *out = dst;
    for (uint64_t at = 0; at < len;) {
        const uint8_t *piece = nullptr;
        uint32_t k = cli_chain_at(chain, from + at, &piece);
        if (k > len - at) k = (uint32_t)(len - at);
        memcpy(out + at, piece, k);
        at += k;
    }
    return CN_OK;
}

/* The byte of a chain at offset. */
static uint8_t chain_byte(const struct cli_chain *chain, uint64_t offset)
{
    const uint8_t *piece = nullptr;
    (void)cli_chain_at(chain, offset, &piece);
    return *piece;
}

/* The offset of the first byte ch in [from, to), or to when there is none. */
static uint64_t chain_find(const struct cli_chain *chain, uint64_t from, uint64_t to, uint8_t ch)
{
    for (uint64_t at = from; at < to;) {
        const uint8_t *piece = nullptr;
        uint32_t k = cli_chain_at(chain, at, &piece);
        if (k > to - at) k = (uint32_t)(to - at);
        const uint8_t *hit = memchr(piece, ch, k);
        if (hit != nullptr) return at + (uint64_t)(hit - piece);
        at += k;
    }
    return to;
}

static bool is_blank(uint8_t c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* .param NAME=TYPE:VALUE from the dot line. The value is streamed into its own chain, with trailing blanks dropped. */
static cn_status dot_param(const struct cli_chain *line, uint64_t start)
{
    uint64_t end = line->len;
    while (end > start && is_blank(chain_byte(line, end - 1))) end--;
    uint64_t eq = chain_find(line, start, end, '=');
    uint64_t colon = eq < end ? chain_find(line, eq + 1, end, ':') : end;
    if (eq == end || eq == start || colon == end) {
        err_text(".param takes name=type:value\n");
        return CN_ERR_ARGUMENT;
    }
    if (colon - eq - 1 > 15) {
        err_text(".param: an unknown type\n");
        return CN_ERR_ARGUMENT;
    }
    char probe[32] = "x=";
    char type_name[16] = "";
    for (uint64_t i = eq + 1; i < colon; i++) type_name[i - eq - 1] = (char)chain_byte(line, i);
    memcpy(probe + 2, type_name, colon - eq - 1);
    probe[colon - eq + 1] = ':';
    probe[colon - eq + 2] = '\0';
    const char *name = nullptr, *value = nullptr;
    uint32_t name_len = 0, type = 0;
    if (!cli_param_parse(probe, &name, &name_len, &type, &value) || (type == CN_TYPE_NULL && colon + 1 != end)) {
        err_text(".param takes name=type:value with a known type\n");
        return CN_ERR_ARGUMENT;
    }
    struct cli_chain text = {0};
    cn_status status = chain_copy(&text, line, start, eq);
    if (status == CN_OK) status = chain_copy(&text, line, colon + 1, end);
    if (status != CN_OK) {
        cli_chain_free(&text);
        return status;
    }
    return param_put(&text, (uint32_t)(eq - start), type, type_name);
}

/* --param from the command line, validated when the arguments were read. The text is contiguous. */
static cn_status argv_param(const char *value)
{
    const char *name = nullptr, *text = nullptr;
    uint32_t name_len = 0, type = 0;
    if (!cli_param_parse(value, &name, &name_len, &type, &text)) return CN_ERR_ARGUMENT;
    const char *colon = text - 1;
    const char *eq = value + name_len;
    char type_name[16] = "";
    memcpy(type_name, eq + 1, (size_t)(colon - eq - 1));
    struct cli_chain chain = {0};
    cn_status status = cli_chain_append(&chain, (const uint8_t *)value, name_len);
    if (status == CN_OK) status = cli_chain_append(&chain, (const uint8_t *)text, strlen(text));
    if (status != CN_OK) {
        cli_chain_free(&chain);
        return status;
    }
    return param_put(&chain, name_len, type, type_name);
}

static void param_keep(void *, uint32_t kind, const char *value)
{
    if (kind != CLI_REPEAT_PARAM) return;
    const char *name = nullptr, *text = nullptr;
    uint32_t name_len = 0, type = 0;
    if (!cli_param_parse(value, &name, &name_len, &type, &text)) cli.bad_param = true;
}

struct param_pass {
    cn_status status;
};

static void argv_param_keep(void *ctx, uint32_t kind, const char *value)
{
    struct param_pass *pass = ctx;
    if (pass->status != CN_OK || kind != CLI_REPEAT_PARAM) return;
    pass->status = argv_param(value);
}

struct grant_pass {
    cn_db database;
    cn_error *error;
    cn_status status;
};

/* The second walk of the arguments, after the open: each --allow-read and --allow-write directory is granted. */
static void grant_keep(void *ctx, uint32_t kind, const char *value)
{
    struct grant_pass *pass = ctx;
    if (pass->status != CN_OK || (kind != CLI_REPEAT_ALLOW_READ && kind != CLI_REPEAT_ALLOW_WRITE)) return;
    pass->status = cn_fs_grant(pass->database, value, strlen(value),
                               kind == CLI_REPEAT_ALLOW_READ ? CN_FS_READ : CN_FS_WRITE, pass->error);
    if (pass->status != CN_OK) err_report(value, pass->status, pass->error);
}

struct under_pass {
    os_file *file;
    uint32_t kind;
    bool allowed;
};

/* A granted directory that owns the file by its canonical path. */
static void under_keep(void *ctx, uint32_t kind, const char *value)
{
    struct under_pass *pass = ctx;
    if (kind != pass->kind || pass->allowed) return;
    os_dir *dir = nullptr;
    char canonical[512];
    if (os_dir_open(value, &dir, nullptr) != CN_OK) return;
    if (os_dir_canonical(dir, canonical, sizeof canonical) == CN_OK) {
        bool under = false;
        if (os_file_under(pass->file, canonical, (uint32_t)strlen(canonical), &under) == CN_OK) pass->allowed = under;
    }
    os_dir_close(dir);
}

/* Whether the open file is under a directory of --allow-read or --allow-write, as kind says. */
static bool file_granted(os_file *file, uint32_t kind)
{
    struct under_pass pass = {.file = file, .kind = kind};
    struct cli_options again;
    const char *message = nullptr, *bad = nullptr;
    (void)cli_args_parse(cli.argc, cli.argv, &again, under_keep, &pass, &message, &bad);
    return pass.allowed;
}

/* A file the user named, opened for reading. Under --no-file-access none is read. Under --allow-read directories, only
 * a file that lies under one of them is read. The check is on the opened file, so a link cannot lead out of a
 * directory. */
static cn_status file_read_open(const char *path, os_file **out)
{
    if (cli.opts.file_access == CN_FS_NONE) {
        err_text("--no-file-access: no file can be read\n");
        return CN_ERR_NOT_ALLOWED;
    }
    cn_status status = os_file_open(path, OS_READ, out, nullptr);
    if (status != CN_OK) {
        err_text("the file could not be opened for reading\n");
        return status;
    }
    if (cli.opts.file_access == CN_FS_ALL || file_granted(*out, CLI_REPEAT_ALLOW_READ)) return CN_OK;
    os_file_close(*out);
    *out = nullptr;
    err_text("the file is not under an --allow-read directory\n");
    return CN_ERR_FILE_ACCESS_DENIED;
}

/* The bytes of a UTF-8 byte order mark, which editors put at the start of a file: no text of the statement. */
static uint32_t bom_bytes(uint64_t offset, const uint8_t *block, uint32_t n)
{
    return offset == 0 && n >= 3 && memcmp(block, "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
}

/* Calls take with each block of the file, read into a slab, until take returns false: the status of the open or read.
 */
static cn_status file_blocks(const char *path, bool (*take)(void *ctx, const uint8_t *bytes, uint32_t n), void *ctx)
{
    uint8_t *block = nullptr;
    CN_TRY(cn_cli_slab_get(&block));
    os_file *file = nullptr;
    cn_status status = file_read_open(path, &file);
    if (status != CN_OK) {
        cn_cli_slab_put(block);
        return status;
    }
    bool more = true;
    for (uint64_t offset = 0; more;) {
        uint32_t n = 0;
        status = os_file_read_at(file, offset, block, CLI_SLAB_BYTES, &n);
        if (status != CN_OK || n == 0) break;
        const uint32_t mark = bom_bytes(offset, block, n);
        more = take(ctx, block + mark, n - mark);
        offset += n;
    }
    os_file_close(file);
    cn_cli_slab_put(block);
    return status;
}

/* Registers one NAME=PATH template: the file is appended to a builder in blocks, then the builder is ended. A failure
 * while the file is read or appended aborts the builder, because ending it would register the part read so far. */
struct template_feed {
    cn_stmt_builder builder;
    cn_error *error;
    cn_status status;
};

static bool template_take(void *ctx, const uint8_t *bytes, uint32_t n)
{
    struct template_feed *feed = ctx;
    feed->status = cn_template_add_append(feed->builder, (const char *)bytes, n, feed->error);
    return feed->status == CN_OK;
}

static cn_status template_add_file(const char *spec, cn_error *error)
{
    const char *path = strchr(spec, '=') + 1;
    uint64_t name_len = (uint64_t)(path - spec - 1);
    cn_stmt_builder builder;
    cn_status status = cn_template_add_begin(cli.database, spec, name_len, cli.opts.lang, &builder, error);
    if (status != CN_OK) {
        err_report(spec, status, error);
        return status;
    }
    struct template_feed feed = {.builder = builder, .error = error, .status = CN_OK};
    cn_status read = file_blocks(path, template_take, &feed);
    if (read != CN_OK) {
        (void)cn_stmt_builder_abort(builder);
        err_data(spec);
        err_text(": error ");
        err_number(read);
        err_text(": the template file could not be read\n");
        return read;
    }
    if (feed.status != CN_OK) {
        (void)cn_stmt_builder_abort(builder);
        err_report(spec, feed.status, error);
        return feed.status;
    }
    status = cn_template_add_end(builder, error);
    if (status != CN_OK) err_report(spec, status, error);
    return status;
}

struct template_pass {
    cn_error *error;
    cn_status status;
};

/* The --template options, in order, after the open and before the connection. */
static void template_keep(void *ctx, uint32_t kind, const char *value)
{
    struct template_pass *pass = ctx;
    if (pass->status != CN_OK || kind != CLI_REPEAT_TEMPLATE) return;
    pass->status = template_add_file(value, pass->error);
}

static void timer_report(uint64_t start)
{
    if (!cli.timer) return;
    err_text("time: ");
    err_number((os_now_monotonic_ns() - start) / 1000);
    err_text(" us\n");
}

/* Writes the parameter's name on standard error, from its chain. */
static void err_param(const struct cli_param *param)
{
    err_text("parameter ");
    for (uint64_t at = 0; at < param->name_len;) {
        const uint8_t *piece = nullptr;
        uint32_t k = param_piece(param, at, &piece);
        if (k > param->name_len - at) k = (uint32_t)(param->name_len - at);
        err_bytes(piece, k);
        at += k;
    }
}

/* Binds one parameter to the statement's parameter at index. JSON and a string above CLI_STRING_BIND_MIN are read from
 * the pieces of their chain. The other values are bound from one contiguous copy, which a slab holds. *printed is set
 * when the failure has been reported. */
static cn_status bind_entry(cn_stmt stmt, uint32_t index, const struct cli_param *param, cn_error *error, bool *printed)
{
    uint64_t value_at = param->name_len;
    uint64_t value_len = param->len - param->name_len;
    if (param->type == CN_TYPE_JSON || (param->type == CN_TYPE_STRING && value_len > CLI_STRING_BIND_MIN)) {
        cn_status status = CN_OK;
        if (param->type == CN_TYPE_JSON) {
            status = cn_cli_bind_json_at(stmt, index, &cli.param_bytes, param->at + value_at, value_len);
        } else {
            cn_value_writer writer = {0};
            status = cn_cli_bind_value_begin_at(stmt, index, &writer);
            if (status == CN_OK)
                status = cn_value_writer_scalar(
                    writer, &(cn_value){.type = CN_TYPE_STRING, .flags = CN_VALUE_LARGE, .u.bytes.len = value_len});
            for (uint64_t off = 0; status == CN_OK && off < value_len;) {
                const uint8_t *piece = nullptr;
                uint32_t k = param_piece(param, value_at + off, &piece);
                status = cn_value_writer_bytes(writer, piece, k);
                off += k;
            }
            if (status == CN_OK)
                status = cn_value_writer_end(writer);
            else
                (void)cn_value_writer_close(writer);
        }
        if (status != CN_OK) {
            err_param(param);
            err_text(": error ");
            err_number(status);
            err_text("\n");
            *printed = true;
        }
        return status;
    }
    void *copy = nullptr;
    cn_status status = value_len >= CLI_SLAB_PAYLOAD ? CN_ERR_ARGUMENT : cn_cli_alloc((uint32_t)value_len + 1, &copy);
    if (status != CN_OK) {
        err_param(param);
        err_text(": its value is too large for this build's contiguous binding\n");
        *printed = true;
        return status;
    }
    char *text = copy;
    status = chain_copy_to(text, &cli.param_bytes, param->at + value_at, value_len);
    text[value_len] = '\0';
    if (status != CN_OK) return status;
    return cn_cli_bind_text_at(stmt, index, param->type, text, value_len, error);
}

/* Whether the name of the statement's parameter at index, of len bytes, is the parameter's name. It is read in
 * pieces. */
[[gnu::noinline]]
static cn_status param_name_is(cn_stmt stmt, uint32_t index, uint64_t len, const struct cli_param *param, bool *same)
{
    char piece[2048];
    *same = param->name_len == len;
    for (uint64_t off = 0; *same && off < len;) {
        uint32_t n = 0;
        uint64_t total = 0;
        CN_TRY(cn_stmt_param_name(stmt, index, off, piece, sizeof piece, &n, &total));
        if (n == 0) return CN_ERR_INTERNAL;
        for (uint32_t at = 0; *same && at < n;) {
            const uint8_t *held = nullptr;
            uint32_t k = param_piece(param, off + at, &held);
            if (k > n - at) k = n - at;
            *same = memcmp(held, piece + at, k) == 0;
            at += k;
        }
        off += n;
    }
    return CN_OK;
}

/* Binds each parameter the statement names, matching names of any length in pieces. */
static cn_status bind_params(cn_stmt stmt, cn_error *error, bool *printed)
{
    uint32_t count = 0;
    CN_TRY(cn_stmt_param_count(stmt, &count));
    for (uint32_t index = 0; index < count; index++) {
        uint32_t n = 0;
        uint64_t len = 0;
        CN_TRY(cn_stmt_param_name(stmt, index, 0, nullptr, 0, &n, &len));
        uint64_t hash = NAME_HASH_SEED;
        char piece[2048];
        for (uint64_t off = 0; off < len; off += n) {
            uint64_t total = 0;
            CN_TRY(cn_stmt_param_name(stmt, index, off, piece, sizeof piece, &n, &total));
            if (n == 0) return CN_ERR_INTERNAL;
            hash = name_hash(hash, (const uint8_t *)piece, n);
        }
        for (uint32_t i = 0; i < cli.n_params; i++) {
            const struct cli_param *param = param_at(i);
            if (param->name_len != len || param->hash != hash) continue;
            bool same = false;
            CN_TRY(param_name_is(stmt, index, len, param, &same));
            if (same) CN_TRY(bind_entry(stmt, index, param, error, printed));
        }
    }
    return CN_OK;
}

/* Binds, runs and prints a prepared statement. It is closed in every case. */
static cn_status run_prepared(cn_stmt stmt)
{
    cn_error error = {0};
    cn_result result;
    bool printed = false;
    uint32_t format = cli.opts.format != 0 ? cli.opts.format : cli.terminal ? CLI_FORMAT_TABLE : CLI_FORMAT_JSONL;
    cn_status status = bind_params(stmt, &error, &printed);
    if (status == CN_OK && cli.operation.len > 0) {
        void *name = nullptr;
        status = cn_cli_alloc((uint32_t)cli.operation.len, &name);
        if (status == CN_OK) status = chain_copy_to(name, &cli.operation, 0, cli.operation.len);
        if (status != CN_OK) {
            err_text("no memory for the operation's name\n");
            printed = true;
        } else {
            status = cn_stmt_set_text(stmt, CN_STMT_GRAPHQL_OPERATION, name, cli.operation.len, &error);
            // The statement, which may be a template of any language, is not GraphQL: it has no operation to name.
            if (status == CN_ERR_ARGUMENT) status = CN_OK;
        }
    }
    if (status == CN_OK) status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) {
        if (!printed) err_report("statement", status, &error);
    } else {
        status = print_rows(result, format, nullptr, nullptr);
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

/* Runs one statement given as the argument, whose text is contiguous. A statement of blanks only is skipped. */
static cn_status run_statement(const uint8_t *text, uint64_t len)
{
    uint64_t at = 0;
    while (at < len && is_blank(text[at])) at++;
    if (at == len) return CN_OK;
    uint64_t start = os_now_monotonic_ns();
    cn_error error;
    cn_stmt stmt;
    cn_status status =
        cn_prepare(cli.conn, cli.opts.lang, (const char *)text, len, cli.opts.statement_flags, &stmt, &error);
    if (status != CN_OK)
        err_report("statement", status, &error);
    else
        status = run_prepared(stmt);
    timer_report(start);
    return status;
}

/* .run NAME: runs the template's statement with the bound parameters. */
static cn_status run_template(const char *name)
{
    if (*name == '\0') {
        err_text(".run takes the name of a template\n");
        return CN_ERR_ARGUMENT;
    }
    uint64_t start = os_now_monotonic_ns();
    cn_error error;
    cn_stmt stmt;
    cn_status status = cn_template_prepare(cli.conn, name, strlen(name), &stmt, &error);
    if (status != CN_OK)
        err_report("template", status, &error);
    else
        status = run_prepared(stmt);
    timer_report(start);
    return status;
}

/* .templates: the templates registered on the database, as rows (name, language, text). */
static cn_status dot_templates(void)
{
    uint32_t format = cli.opts.format != 0 ? cli.opts.format : cli.terminal ? CLI_FORMAT_TABLE : CLI_FORMAT_JSONL;
    cn_error error;
    cn_result result;
    cn_status status = cn_template_list(cli.conn, &result, &error);
    if (status != CN_OK) {
        err_report("templates", status, &error);
        return status;
    }
    status = print_rows(result, format, nullptr, nullptr);
    (void)cn_result_close(result);
    return status;
}

/* Whether the string cell (col, row) holds exactly the len bytes of text. A large one is read in pieces. */
static bool cell_is(cn_batch batch, uint32_t col, uint32_t row, const char *text, uint64_t len)
{
    cn_value value;
    if (cn_batch_value(batch, col, row, &value) != CN_OK || value.type != CN_TYPE_STRING || value.u.bytes.len != len)
        return false;
    if (!(value.flags & CN_VALUE_LARGE)) return len == 0 || memcmp(value.u.bytes.ptr, text, len) == 0;
    cn_lob lob;
    if (cn_lob_open(batch, col, row, &lob, nullptr) != CN_OK) return false;
    char piece[2048];
    bool same = true;
    for (uint64_t at = 0; same && at < len;) {
        uint32_t n = 0;
        same = cn_lob_read(lob, at, piece, sizeof piece, &n, nullptr) == CN_OK && n > 0 && at + n <= len &&
               memcmp(piece, text + at, n) == 0;
        at += n;
    }
    return cn_lob_close(lob) == CN_OK && same;
}

/* .schema keeps the catalog rows, and only those of the name it was given. */
static bool schema_row(cn_batch batch, uint32_t row, const void *ctx)
{
    const char *name = ctx;
    return !cell_is(batch, 0, row, "production", 10) && (*name == '\0' || cell_is(batch, 1, row, name, strlen(name)));
}

/* .schema [NAME] and .grammar [LANGUAGE]: the grammar export of the statement language, or of LANGUAGE. */
static cn_status dot_grammar(bool schema, const char *arg)
{
    uint32_t lang = cli.opts.lang;
    if (!schema && *arg != '\0' && (lang = cli_lang_parse(arg)) == 0) {
        err_text(".grammar takes opencypher, gql, gremlin, sparql or graphql\n");
        return CN_ERR_ARGUMENT;
    }
    uint32_t format = cli.opts.format != 0 ? cli.opts.format : cli.terminal ? CLI_FORMAT_TABLE : CLI_FORMAT_JSONL;
    cn_error error;
    cn_result result;
    cn_status status = cn_grammar_export(cli.conn, lang, &result, &error);
    if (status != CN_OK) {
        err_report(schema ? "schema" : "grammar", status, &error);
        return status;
    }
    status = print_rows(result, format, schema ? schema_row : nullptr, arg);
    (void)cn_result_close(result);
    if (status != CN_OK || !schema) return status;
    // The indexes of every kind follow, as rows of the same shape. db.indexes is an openCypher procedure.
    static const char indexes[] =
        "CALL db.indexes() YIELD name, type, entityType, labelsOrTypes, properties "
        "RETURN 'index' AS kind, name, type + ' ' + entityType + ' ' + labelsOrTypes[0] + ' (' + "
        "reduce(s = '', p IN properties | s + CASE s WHEN '' THEN '' ELSE ', ' END + p) + ')' AS text";
    cn_stmt stmt;
    status = cn_prepare(cli.conn, CN_LANG_OPENCYPHER, indexes, sizeof indexes - 1, 0, &stmt, &error);
    if (status != CN_OK) {
        err_report("schema", status, &error);
        return status;
    }
    status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) {
        err_report("schema", status, &error);
    } else {
        cli.rows_only = true;
        status = print_rows(result, format, schema_row, arg);
        cli.rows_only = false;
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

static void dot_help(void)
{
    put(&cli.out, ".help                       this list\n");
    put(&cli.out, ".param NAME=TYPE:VALUE      bind a parameter for .run and for statements\n");
    put(&cli.out, ".params                     the parameters bound\n");
    put(&cli.out, ".run NAME                   run a template with the parameters bound\n");
    put(&cli.out, ".templates                  the templates of the database\n");
    put(&cli.out, ".schema [NAME]              the labels, types, property keys and indexes, or those named NAME\n");
    put(&cli.out, ".grammar [LANGUAGE]         the grammar export of the statement language or of LANGUAGE\n");
    put(&cli.out, ".format NAME                table, csv, tsv, json or jsonl\n");
    put(&cli.out, ".language NAME              the statement language\n");
    put(&cli.out, ".operation [NAME]           the operation a GraphQL document runs, or none\n");
    put(&cli.out, ".timer on|off               print the time of each statement on standard error\n");
    put(&cli.out, ".memory                     the memory statistics\n");
    put(&cli.out, ".open PATH                  open another database with the same options\n");
    put(&cli.out, ".read PATH                  run the statements of a file\n");
    put(&cli.out, ".output [PATH]              write the results to a file, or back to standard output\n");
    put(&cli.out, ".quit                       end the input\n");
}

static void usage(void)
{
    put(&cli.out,
        "usage: constellation [options] DB [STATEMENT]\n\n"
        "DB is a file, or :memory:. Without STATEMENT or --file, statements come from standard input.\n"
        "A SIZE takes k, m, g or t.\n\n"
        "-m, --memory SIZE           the memory limit; default a quarter of the machine's memory\n"
        "--memory-scope SCOPE        process (default): the whole process; engine: the engine only\n"
        "-t, --threads N             worker threads, 1 to 64\n"
        "--temp-dir DIR              where temp files go\n"
        "--temp-limit SIZE           the most bytes of temp files\n"
        "--commit-memory             commit the memory at the open\n"
        "--create                    create the database; it must not exist\n"
        "--must-exist                open an existing database only\n"
        "--read-only                 open for reading\n"
        "--image-only                read the last checkpoint without the log; implies --read-only\n"
        "--accept-log-loss BLOCK     repair: drop the log from BLOCK, which a refused open printed\n"
        "--allow-unverified-fs       create on a file system without verified durability\n"
        "--busy-timeout MS           how long to wait for a lock; default 30000, 0 for no wait\n"
        "-l, --language NAME         opencypher (default), gql, gremlin, sparql or graphql\n"
        "--operation NAME            the operation to run of a GraphQL document with several\n"
        "-f, --file PATH             run the statements of a file\n"
        "--param NAME=TYPE:VALUE     bind a parameter; TYPE is int, float, bool, string, decimal, date,\n"
        "                            datetime, uuid, json or null\n"
        "--template NAME=PATH        register the statement in PATH as a template, for .run\n"
        "--explain, --profile        print the plan of each statement, or its plan and counters\n"
        "--continue-on-error         go on after a failed statement\n"
        "--format NAME               table, csv, tsv, json or jsonl; default table on a terminal, else jsonl\n"
        "--json-typed                decimals, NaN, infinities and out-of-range dates as typed JSON\n"
        "--escape-controls           escape control characters in files and pipes too\n"
        "-o, --output PATH           write the results to a new file\n"
        "--read-only-statements      refuse statements that write\n"
        "--templates-only            refuse statements that are not templates\n"
        "--no-file-access            statements read and write no file\n"
        "--allow-read DIR            statements read files under DIR only; repeatable\n"
        "--allow-write DIR           statements write files under DIR only; repeatable\n"
        "--no-history                keep no history file\n"
        "--version, --help           print the version, or this text\n"
        "\nCommands, each on a line of its own among the statements:\n\n");
    dot_help();
}

static cn_status dot_memory(void)
{
    struct cn_memory_stats s = {.struct_size = sizeof s};
    cn_status status = cn_memory_stats(cli.database, &s);
    if (status != CN_OK) return status;
    const struct {
        const char *name;
        uint64_t value;
    } rows[] = {
        {"scope", s.scope},
        {"limit", s.limit},
        {"arena_bytes", s.arena_bytes},
        {"arena_committed", s.arena_committed},
        {"engine_peak", s.engine_peak},
        {"image_bytes", s.image_bytes},
        {"stack_bytes", s.stack_bytes},
        {"cache_bytes", s.cache_bytes},
        {"result_bytes", s.result_bytes},
        {"statement_bytes", s.statement_bytes},
        {"reserve_bytes", s.reserve_bytes},
        {"commit_failures", s.commit_failures},
        {"admissions_waiting", s.admissions_waiting},
        {"process_private_bytes", s.process_private_bytes},
        {"process_peak_bytes", s.process_peak_bytes},
        {"temp_bytes", s.temp_bytes},
        {"temp_max_bytes", s.temp_max_bytes},
        {"oldest_view_age_ms", s.oldest_view_age_ms},
        {"oldest_view_held_bytes", s.oldest_view_held_bytes},
        {"oldest_txn_age_ms", s.oldest_txn_age_ms},
        {"durable_pins", s.durable_pins},
    };
    for (uint32_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        put(&cli.out, rows[i].name);
        put(&cli.out, "=");
        put_u64(&cli.out, rows[i].value);
        put(&cli.out, "\n");
    }
    return CN_OK;
}

/* One parameter as name=type:value, its bytes streamed in pieces. */
static void dot_params(void)
{
    for (uint32_t i = 0; i < cli.n_params; i++) {
        const struct cli_param *param = param_at(i);
        for (uint64_t at = 0; at < param->name_len;) {
            const uint8_t *piece = nullptr;
            uint32_t k = param_piece(param, at, &piece);
            if (k > param->name_len - at) k = (uint32_t)(param->name_len - at);
            cli_out_terminal(&cli.out, piece, k);
            at += k;
        }
        put(&cli.out, "=");
        put(&cli.out, param->type_name);
        put(&cli.out, ":");
        for (uint64_t at = param->name_len; at < param->len;) {
            const uint8_t *piece = nullptr;
            uint32_t k = param_piece(param, at, &piece);
            cli_out_terminal(&cli.out, piece, k);
            at += k;
        }
        put(&cli.out, "\n");
    }
}

static cn_status open_database(const char *path, cn_db *database, cn_error *error);

static uint32_t attach(bool first);

/* .open PATH: the new database is opened with the same options, grants and templates before the current one closes, so
 * the runtime, which holds the CLI's memory, stays up. On any failure the current database stays in use. */
static cn_status dot_open(const char *path)
{
    if (*path == '\0') {
        err_text(".open takes a database path\n");
        return CN_ERR_ARGUMENT;
    }
    cn_error error;
    cn_db next;
    cn_status status = open_database(path, &next, &error);
    if (status != CN_OK) return status;
    cn_db old_db = cli.database;
    cn_conn old_conn = cli.conn;
    cli.database = next;
    cli.conn = (cn_conn){0};
    if (attach(false) != CLI_EXIT_OK) {
        if (cli.conn.v != 0) (void)cn_disconnect(cli.conn);
        (void)cn_close(next);
        cli.database = old_db;
        cli.conn = old_conn;
        return CN_ERR_ARGUMENT;
    }
    (void)cn_disconnect(old_conn);
    (void)cn_close(old_db);
    return CN_OK;
}

/* ---- Output files: -o and .output ---- */

static cn_status output_flush(void *ctx, const uint8_t *bytes, uint32_t n)
{
    struct output *out = ctx;
    cn_status status = os_file_write_at(out->file, out->offset, bytes, n);
    if (status == CN_OK) out->offset += n;
    return status;
}

/* Publishes the output file under its final name and makes standard output the target of the results again. */
static cn_status output_close(void)
{
    if (!cli.output.open) return CN_OK;
    json_end();
    cn_status status = cli_out_flush(&cli.out);
    cli.out.flush = out_flush;
    cli.out.ctx = nullptr;
    cli.out.status = CN_OK;
    struct output *out = &cli.output;
    if (status == CN_OK) status = os_file_sync(out->file);
    void *final_copy = nullptr;
    bool published = false;
    if (status == CN_OK) status = cn_cli_alloc((uint32_t)out->final_name.len + 1, &final_copy);
    if (status == CN_OK) {
        chain_copy_to(final_copy, &out->final_name, 0, out->final_name.len);
        ((char *)final_copy)[out->final_name.len] = '\0';
        status = os_dir_publish(out->dir, out->file, final_copy, &published);
    }
    if (status != CN_OK && !published) {
        void *staged_copy = nullptr;
        if (cn_cli_alloc((uint32_t)out->staged_name.len + 1, &staged_copy) == CN_OK) {
            chain_copy_to(staged_copy, &out->staged_name, 0, out->staged_name.len);
            ((char *)staged_copy)[out->staged_name.len] = '\0';
            (void)os_dir_remove(out->dir, staged_copy);
        }
    }
    os_file_close(out->file);
    os_dir_close(out->dir);
    cli_chain_free(&out->final_name);
    cli_chain_free(&out->staged_name);
    *out = (struct output){0};
    if (status != CN_OK) err_text("the output file could not be written\n");
    return status;
}

/* Opens path (NUL-terminated) for output. The directory is pinned, the final name must not exist, and the file is
 * written under a staging name until output_close publishes it. */
static cn_status output_open(const char *path)
{
    if (cli.output.open) {
        cn_status closed = output_close();
        if (closed != CN_OK) return closed;
    }
    if (cli.opts.file_access == CN_FS_NONE) {
        err_text("--no-file-access: no output file\n");
        return CN_ERR_NOT_ALLOWED;
    }
    size_t n = strlen(path);
    size_t sep = n;
    while (sep > 0 && !os_path_sep(path[sep - 1])) sep--;
    const char *name = path + sep;
    size_t name_len = n - sep;
    if (name_len == 0 || (name_len == 1 && name[0] == '.') || (name_len == 2 && name[0] == '.' && name[1] == '.')) {
        err_text("the output file needs a file name\n");
        return CN_ERR_ARGUMENT;
    }
    void *dir_copy = nullptr;
    cn_status status = cn_cli_alloc((uint32_t)sep + 1, &dir_copy);
    if (status != CN_OK) return status;
    // The separator stays: "C:" without it is the drive's current directory.
    memcpy(dir_copy, path, sep);
    ((char *)dir_copy)[sep] = '\0';
    os_dir *dir = nullptr;
    status = os_dir_open(sep > 0 ? dir_copy : ".", &dir, nullptr);
    if (status != CN_OK) {
        err_text("the output directory could not be opened\n");
        return status;
    }
    os_file_id existing;
    if (os_dir_entry_identity(dir, name, &existing) == CN_OK) {
        os_dir_close(dir);
        err_text("the output file exists; it is not replaced\n");
        return CN_ERR_FILE_EXISTS;
    }
    struct output *out = &cli.output;
    *out = (struct output){.dir = dir, .open = true};
    status = cli_chain_append(&out->final_name, (const uint8_t *)name, name_len);
    if (status == CN_OK) status = cli_chain_append(&out->staged_name, (const uint8_t *)name, name_len);
    static const char staging[] = ".partial";
    if (status == CN_OK) status = cli_chain_append(&out->staged_name, (const uint8_t *)staging, sizeof staging - 1);
    void *staged_copy = nullptr;
    if (status == CN_OK) status = cn_cli_alloc((uint32_t)out->staged_name.len + 1, &staged_copy);
    if (status == CN_OK) {
        chain_copy_to(staged_copy, &out->staged_name, 0, out->staged_name.len);
        ((char *)staged_copy)[out->staged_name.len] = '\0';
        status = os_dir_create_file(dir, staged_copy, OS_WRITE | OS_CREATE_NEW, &out->file, nullptr);
    }
    const bool created = status == CN_OK;
    if (created && cli.opts.file_access == CN_FS_GRANTED_ONLY && !file_granted(out->file, CLI_REPEAT_ALLOW_WRITE)) {
        os_file_close(out->file);
        (void)os_dir_remove(dir, staged_copy);
        status = CN_ERR_NOT_ALLOWED;
    }
    if (status != CN_OK) {
        err_text(created ? "the output directory is not granted for writing\n"
                         : "the staging file, the output's name and .partial, could not be created: delete it if an "
                           "earlier run left it\n");
        cli_chain_free(&out->final_name);
        cli_chain_free(&out->staged_name);
        os_dir_close(dir);
        *out = (struct output){0};
        return status;
    }
    json_end();
    cli_out_flush(&cli.out);
    cli.out.flush = output_flush;
    cli.out.ctx = out;
    cli.out.status = CN_OK;
    return CN_OK;
}

static cn_status dot_output(const char *path)
{
    if (*path == '\0') return output_close();
    return output_open(path);
}

/* ---- The input: statements, dot lines and the stack of inputs ---- */

static cn_status statement_error(cn_status status, cn_error *error)
{
    err_report("statement", status, error);
    return status;
}

/* Records the statement's failure. The input continues or stops as the options say. */
static bool feed_text(struct feed *feed, const uint8_t *bytes, uint64_t n)
{
    if (feed->skipping) return true;
    cn_error error;
    cn_status status = CN_OK;
    if (!feed->open) {
        feed->stmt_line = feed->at_line;
        status = cn_prepare_begin(cli.conn, cli.opts.lang, cli.opts.statement_flags, &feed->builder, &error);
        if (status != CN_OK) {
            cli.stmt_line = feed->stmt_line;
            (void)statement_error(status, &error);
            cli.stmt_line = 0;
            feed->skipping = true;
            return feed_failed(status);
        }
        feed->open = true;
        feed->started_ns = os_now_monotonic_ns();
    }
    status = cn_prepare_append(feed->builder, (const char *)bytes, n, &error);
    if (status != CN_OK) {
        cli.stmt_line = feed->stmt_line;
        (void)statement_error(status, &error);
        cli.stmt_line = 0;
        (void)cn_stmt_builder_abort(feed->builder);
        feed->open = false;
        feed->skipping = true;
        return feed_failed(status);
    }
    return true;
}

/* The end of a statement: it is compiled and run, unless it failed while it was added, which was reported then. */
static bool feed_end_statement(struct feed *feed)
{
    bool skipped = feed->skipping;
    feed->skipping = false;
    if (skipped || !feed->open) {
        feed->open = false;
        return true;
    }
    feed->open = false;
    cn_error error;
    cn_stmt stmt;
    cli.stmt_line = feed->stmt_line;
    cn_status status = cn_prepare_end(feed->builder, &stmt, &error);
    if (status != CN_OK)
        (void)statement_error(status, &error);
    else
        status = run_prepared(stmt);
    cli.stmt_line = 0;
    timer_report(feed->started_ns);
    cn_cli_reset();
    return feed_failed(status);
}

/* Starts the file of a .read: its input is pushed, and the feed that asked waits until it ends. */
static cn_status push_input(os_file *file)
{
    struct input *in = nullptr;
    uint8_t *block = nullptr;
    cn_status status = list_at(&cli.inputs, cli.depth, sizeof(struct input), (void **)&in);
    if (status == CN_OK) status = cn_cli_slab_get(&block);
    if (status != CN_OK) {
        if (file != nullptr) os_file_close(file);
        return status;
    }
    *in = (struct input){.file = file, .block = block};
    cli_split_init(&in->feed.split, cli.opts.lang);
    in->feed.line_start = true;
    in->feed.at_line = file != nullptr || cli.term == nullptr ? 1 : 0;
    cli.depth++;
    return CN_OK;
}

static void feed_end(struct feed *feed);

static void pop_input(void)
{
    struct input *in = nullptr;
    (void)list_at(&cli.inputs, cli.depth - 1, sizeof(struct input), (void **)&in);
    feed_end(&in->feed);
    if (in->file != nullptr) os_file_close(in->file);
    cn_cli_slab_put(in->block);
    cli_chain_free(&in->feed.line);
    cli.depth--;
}

static cn_status start_read(const char *path, struct feed *feed)
{
    if (*path == '\0') {
        err_text(".read takes a file path\n");
        return CN_ERR_ARGUMENT;
    }
    os_file *file = nullptr;
    cn_status status = file_read_open(path, &file);
    if (status != CN_OK) return status;
    status = push_input(file);
    if (status != CN_OK) {
        err_text(".read: the file could not be opened: error ");
        err_number(status);
        err_text("\n");
        return status;
    }
    feed->suspend = true;
    return CN_OK;
}

/* The operation the next GraphQL statements run; none when name is empty. */
static cn_status dot_operation(const char *name)
{
    cli_chain_free(&cli.operation);
    cn_status status = cli_chain_append(&cli.operation, (const uint8_t *)name, strlen(name));
    if (status != CN_OK) err_text("no memory for the operation's name\n");
    return status;
}

static cn_status run_dot(const struct cli_dot *dot, struct feed *feed)
{
    const char *arg = dot->arg;
    switch (dot->kind) {
    case CLI_DOT_HELP: dot_help(); return CN_OK;
    case CLI_DOT_PARAMS: dot_params(); return CN_OK;
    case CLI_DOT_RUN: return run_template(arg);
    case CLI_DOT_FORMAT: {
        uint32_t format = cli_format_parse(arg);
        if (format == 0) {
            err_text(".format takes table, csv, tsv, json or jsonl\n");
            return CN_ERR_ARGUMENT;
        }
        if (format != CLI_FORMAT_JSON) json_end();
        cli.opts.format = format;
        return CN_OK;
    }
    case CLI_DOT_LANGUAGE: {
        uint32_t lang = cli_lang_parse(arg);
        if (lang == 0) {
            err_text(".language takes opencypher, gql, gremlin, sparql or graphql\n");
            return CN_ERR_ARGUMENT;
        }
        cli.opts.lang = lang;
        // No statement is pending at a dot line, so the next one is scanned by the new language's rule.
        cli_split_init(&feed->split, lang);
        return CN_OK;
    }
    case CLI_DOT_OPERATION: return dot_operation(arg);
    case CLI_DOT_TIMER:
        if (strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0) {
            cli.timer = strcmp(arg, "on") == 0;
            return CN_OK;
        }
        err_text(".timer takes on or off\n");
        return CN_ERR_ARGUMENT;
    case CLI_DOT_MEMORY: return dot_memory();
    case CLI_DOT_OPEN: return dot_open(arg);
    case CLI_DOT_READ: return start_read(arg, feed);
    case CLI_DOT_OUTPUT: return dot_output(arg);
    case CLI_DOT_QUIT: cli.quit = true; return CN_OK;
    case CLI_DOT_TEMPLATES: return dot_templates();
    case CLI_DOT_SCHEMA: return dot_grammar(true, arg);
    case CLI_DOT_GRAMMAR: return dot_grammar(false, arg);
    default:
        err_text(".");
        err_data(dot->word);
        err_text(": unknown dot command, see .help\n");
        return CN_ERR_ARGUMENT;
    }
}

/* Runs the dot line in the feed's chain. Its word and argument are copied to a slab. A .param value is read from the
 * chain, so it may be of any length. Any other argument must fit in the slab. */
static cn_status dot_line(struct feed *feed)
{
    uint64_t n = feed->line.len;
    uint32_t prefix = n < CLI_SLAB_PAYLOAD - 1 ? (uint32_t)n : CLI_SLAB_PAYLOAD - 1;
    void *copy = nullptr;
    cn_status status = cn_cli_alloc(prefix + 1, &copy);
    if (status != CN_OK) return status;
    char *buf = copy;
    status = chain_copy_to(buf, &feed->line, 0, prefix);
    buf[prefix] = '\0';
    if (status != CN_OK) return status;
    struct cli_dot dot;
    cli_dot_parse(buf, &dot);
    if (dot.kind == CLI_DOT_PARAM) {
        status = dot_param(&feed->line, (uint64_t)(dot.arg - buf));
        // A malformed line has been named already, so this is a refused allocation.
        if (status != CN_OK && status != CN_ERR_ARGUMENT) {
            err_text(".param: error ");
            err_number(status);
            err_text("\n");
        }
    } else if (n > prefix) {
        err_text("a dot command line other than .param is at most 65,528 bytes, one slab\n");
        status = CN_ERR_ARGUMENT;
    } else {
        status = run_dot(&dot, feed);
    }
    cli_chain_free(&feed->line);
    cn_cli_reset();
    return status;
}

static bool feed_dot(struct feed *feed)
{
    return feed_failed(dot_line(feed));
}

static void feed_track(struct feed *feed, const uint8_t *bytes, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) {
        if (bytes[i] == '\n') {
            feed->line_start = true;
            if (feed->at_line != 0) feed->at_line++;
        } else if (bytes[i] != ' ' && bytes[i] != '\t' && bytes[i] != '\r') {
            feed->line_start = false;
        }
    }
}

/* Feeds bytes to the splitter and runs each statement it ends. Returns false when the input must stop. *used is the
 * number of bytes taken, which is fewer when a .read suspended the feed. */
static bool feed_bytes(struct feed *feed, const uint8_t *bytes, uint64_t len, uint64_t *used)
{
    uint64_t total = len;
    bool ok = true;
    while (len > 0 && !cli.quit) {
        if (feed->in_dot) {
            uint64_t n = 0;
            while (n < len && bytes[n] != '\n') n++;
            cn_status status = cli_chain_append(&feed->line, bytes, n);
            if (status != CN_OK) {
                ok = feed_failed(status);
                break;
            }
            bytes += n;
            len -= n;
            if (len == 0) break; // the line goes on in the next block
            bytes += 1;
            len -= 1;
            feed->in_dot = false;
            feed->line_start = true;
            if (feed->at_line != 0) feed->at_line++;
            if (!feed_dot(feed)) {
                ok = false;
                break;
            }
            if (feed->suspend) break;
            continue;
        }
        if (!cli_split_busy(&feed->split)) {
            while (len > 0 && is_blank(bytes[0])) {
                if (bytes[0] == '\n') feed->line_start = true;
                if (bytes[0] == '\n' && feed->at_line != 0) feed->at_line++;
                bytes++;
                len--;
            }
            if (len == 0) break;
            if (bytes[0] == '.' && feed->line_start) {
                feed->in_dot = true;
                continue;
            }
        }
        uint64_t body = 0, taken = 0;
        bool ended = cli_split_scan(&feed->split, bytes, len, &body, &taken);
        // Comments before any statement text are not sent: the statement starts at its text.
        if (body > 0 && (ended || cli_split_pending(&feed->split)) && !feed_text(feed, bytes, body)) {
            ok = false;
            break;
        }
        feed_track(feed, bytes, taken);
        bytes += taken;
        len -= taken;
        if (ended && !feed_end_statement(feed)) {
            ok = false;
            break;
        }
        if (atomic_load(&cli.interrupts) != 0 && cli.term == nullptr) {
            ok = false;
            break;
        }
    }
    *used = total - len;
    return ok && !cli.quit;
}

/* The end of the input: the statement that was left open. An open statement in a stopped input will be aborted, so its
 * builder will be freed. */
static void feed_end(struct feed *feed)
{
    if (!feed->stopped && !cli.quit && cli_split_pending(&feed->split)) (void)feed_end_statement(feed);
    if (feed->open) {
        (void)cn_stmt_builder_abort(feed->builder);
        feed->open = false;
    }
}

/* Starts the editor and the history. Without the memory for them, the input is read as from a pipe. */
static void term_open(void)
{
    uint8_t *slabs[4] = {nullptr};
    uint32_t got = 0;
    while (got < 4 && cn_cli_slab_get(&slabs[got]) == CN_OK) got++;
    static_assert(sizeof(struct cli_term) <= CLI_SLAB_BYTES);
    if (got < 4) {
        while (got > 0) cn_cli_slab_put(slabs[--got]);
        return;
    }
    struct cli_term *term = (struct cli_term *)(void *)slabs[0];
    memset(term, 0, sizeof *term);
    term->keys = slabs[1];
    term->draw = slabs[2];
    // The drawing holds the prompt, the line and the cursor moves in one slab.
    cli_edit_init(&term->edit, slabs[3], CLI_SLAB_BYTES - 64);
    char *dir = (char *)term->draw;
    term->history_on = !cli.opts.no_history && os_state_dir(dir, CLI_SLAB_BYTES) == CN_OK &&
                       cli_history_open(&term->history, dir) == CN_OK;
    cli.term = term;
}

static void term_close(void)
{
    struct cli_term *term = cli.term;
    if (term == nullptr) return;
    if (term->history_on) cli_history_close(&term->history);
    cn_cli_slab_put(term->edit.line);
    cn_cli_slab_put(term->draw);
    cn_cli_slab_put(term->keys);
    cn_cli_slab_put((uint8_t *)(void *)term);
    cli.term = nullptr;
}

/* Shows history entry seq in the editor, or an empty line for 0. */
static void term_show(struct cli_term *term, uint32_t seq)
{
    uint32_t len = 0;
    if (seq != 0 && cli_history_read(&term->history, seq, &len) != CN_OK) return;
    term->browse = seq;
    cli_edit_set(&term->edit, term->history.slot + 8, len);
}

/* Whether a line is a .param command, which history never keeps. */
static bool is_param_line(const uint8_t *line, uint32_t len)
{
    uint32_t at = 0;
    while (at < len && (line[at] == ' ' || line[at] == '\t')) at++;
    return len - at >= 6 && memcmp(line + at, ".param", 6) == 0;
}

/* Reads one line typed at the prompt, with its line end, into block. *n is 0 at the end of input, on Ctrl+D at an empty
 * line or on a second Ctrl+C there. A line longer than the editor holds is passed on in pieces. */
static cn_status term_line(const struct feed *feed, uint8_t *block, uint32_t *n)
{
    struct cli_term *term = cli.term;
    const char *prompt = feed->open || cli_split_busy(&feed->split) ? "...> " : "cn> ";
    *n = 0;
    CN_TRY(os_term_raw(true));
    cn_status status = CN_OK;
    for (;;) {
        (void)os_std_write(1, term->draw, cli_edit_draw(&term->edit, prompt, os_term_columns(), term->draw));
        if (term->keys_pos == term->keys_len) {
            term->keys_pos = term->keys_len = 0;
            status = os_std_read(term->keys, CLI_SLAB_BYTES, &term->keys_len);
            if (status != CN_OK || term->keys_len == 0) break;
        }
        uint32_t event = CLI_EDIT_MORE;
        while (event == CLI_EDIT_MORE && term->keys_pos < term->keys_len)
            event = cli_edit_key(&term->edit, term->keys[term->keys_pos++]);
        if (event == CLI_EDIT_UP && term->history_on) {
            const uint32_t seq = cli_history_older(&term->history, term->browse == 0 ? UINT32_MAX : term->browse);
            if (seq != 0) term_show(term, seq);
        } else if (event == CLI_EDIT_DOWN && term->history_on && term->browse != 0) {
            term_show(term, cli_history_newer(&term->history, term->browse));
        } else if (event == CLI_EDIT_CLEARED) {
            (void)os_std_write(1, "^C\r\n", 4);
            term->browse = 0;
        } else if (event == CLI_EDIT_EXIT || event == CLI_EDIT_EOF) {
            (void)os_std_write(1, "\r\n", 2);
            break;
        } else if (event == CLI_EDIT_LINE || event == CLI_EDIT_FULL) {
            // The line leaves the editor whole, over as many rows as it takes.
            term->edit.cursor = term->edit.len;
            (void)os_std_write(1, term->draw, cli_edit_draw(&term->edit, prompt, 0, term->draw));
            (void)os_std_write(1, "\r\n", 2);
            const struct cli_edit *edit = &term->edit;
            memcpy(block, edit->line, edit->len);
            *n = edit->len;
            if (event == CLI_EDIT_LINE) block[(*n)++] = '\n';
            if (event == CLI_EDIT_LINE && term->history_on && !is_param_line(edit->line, edit->len))
                (void)cli_history_add(&term->history, edit->line, edit->len);
            cli_edit_set(&term->edit, nullptr, 0);
            term->browse = 0;
            break;
        }
    }
    (void)os_term_raw(false);
    return status;
}

/* Reads the inputs on the stack until none is left. Each block is fed, and a .read pushes its file above the input that
 * asked for it. An input ends when it has no more blocks or the program stops. */
static void run_inputs(void)
{
    while (cli.depth > 0) {
        struct input *top = nullptr;
        (void)list_at(&cli.inputs, cli.depth - 1, sizeof(struct input), (void **)&top);
        // At the prompt, a Ctrl+C only cancels the statement it interrupted.
        if (cli.term != nullptr)
            atomic_store(&cli.interrupts, 0);
        else if (atomic_load(&cli.interrupts) != 0)
            cli.quit = true;
        if (cli.quit) {
            top->feed.stopped = true;
            pop_input();
            continue;
        }
        if (top->len > 0) {
            uint64_t used = 0;
            bool more = feed_bytes(&top->feed, top->block + top->pos, top->len, &used);
            top->pos += (uint32_t)used;
            top->len -= (uint32_t)used;
            if (!more) top->feed.stopped = true;
            top->feed.suspend = false;
            continue;
        }
        if (top->eof) {
            pop_input();
            continue;
        }
        uint32_t n = 0;
        cn_status status = top->file != nullptr
                               ? os_file_read_at(top->file, top->offset, top->block, CLI_SLAB_BYTES, &n)
                           : cli.term != nullptr ? term_line(&top->feed, top->block, &n)
                                                 : os_std_read(top->block, CLI_SLAB_BYTES, &n);
        // A failed read is not the end of the input: the statement it left open is dropped, never run.
        if (status != CN_OK) {
            err_report("read", status, nullptr);
            (void)feed_failed(status);
            top->feed.stopped = true;
            n = 0;
        }
        const uint32_t mark = bom_bytes(top->offset, top->block, n);
        top->offset += n;
        // A last dot line without its line end gets one here, not once the input is closed: it may start a file.
        if (n == 0 && status == CN_OK && top->feed.in_dot) top->block[n++] = '\n';
        top->eof = n == 0;
        top->pos = mark;
        top->len = n - mark;
    }
}

static cn_status run_input(void)
{
    if (cli.opts.statement != nullptr) {
        cn_status status = run_statement((const uint8_t *)cli.opts.statement, strlen(cli.opts.statement));
        return status;
    }
    os_file *file = nullptr;
    if (cli.opts.file != nullptr) CN_TRY(file_read_open(cli.opts.file, &file));
    CN_TRY(push_input(file));
    run_inputs();
    return cli.first_error;
}

static uint32_t poll_interrupt(void *)
{
    return atomic_load(&cli.interrupts);
}

static cn_status open_database(const char *path, cn_db *database, cn_error *error)
{
    const struct cli_options *opts = &cli.opts;
    cn_open_options options = {.struct_size = sizeof options,
                               .flags = opts->open_flags,
                               .memory_limit = opts->memory,
                               .threads = opts->threads,
                               .limit_scope = opts->scope,
                               .temp_dir = opts->temp_dir,
                               .temp_dir_len = opts->temp_dir != nullptr ? strlen(opts->temp_dir) : 0,
                               .temp_max_bytes = opts->temp_limit,
                               .accept_log_loss_block = opts->accept_log_loss_block,
                               .file_access = opts->file_access,
                               .busy_timeout_ms = opts->busy_timeout_ms};
    if (opts->scope == CN_LIMIT_PROCESS) {
        // The process claim needs the cap in place first. The limit is then the cap, set once for the process.
        uint64_t physical = 0;
        uint32_t cores = 0;
        // Read before the cap, which can leave the process no room for the calls that read the machine.
        if (os_machine(&physical, &cores) == CN_OK && options.memory_limit == 0) options.memory_limit = physical / 4;
        if (!cli.cap_set) {
            // A cap under what the process already holds leaves it no memory at all, not even to say so.
            uint64_t used = 0, peak = 0;
            if (os_process_memory(&used, &peak) == CN_OK && options.memory_limit != 0 && options.memory_limit <= used) {
                err_text("--memory is below the minimum: the program alone holds ");
                err_number(used);
                err_text(" bytes\n");
                return CN_ERR_LIMIT_TOO_SMALL;
            }
            if (options.memory_limit == 0 || os_process_cap_set(options.memory_limit) != CN_OK) {
                err_text("no memory cap could be set on this process: pass --memory-scope engine to run without one\n");
                return CN_ERR_UNSUPPORTED;
            }
            cli.cap_set = true;
        }
    }
    bool memory = strcmp(path, ":memory:") == 0;
    cn_status status = cn_open(memory ? nullptr : path, memory ? 0 : strlen(path), &options, database, error);
    if (status != CN_OK) {
        err_report(path, status, error);
        if (cn_error_phase(error) == CN_PHASE_OPEN && cn_error_position(error) != UINT64_MAX)
            err_text("repair with --accept-log-loss BLOCK, or read the checkpointed image with --image-only\n");
    }
    return status;
}

/* Sets up the grants, the templates and the connection, in that order, on the open database, and the --param options on
 * the first open. Returns the exit code of the first failure, or CLI_EXIT_OK when all succeed. */
static uint32_t attach(bool first)
{
    cn_error error;
    const char *message = nullptr, *bad = nullptr;
    struct cli_options again;
    struct grant_pass grants = {.database = cli.database, .error = &error, .status = CN_OK};
    (void)cli_args_parse(cli.argc, cli.argv, &again, grant_keep, &grants, &message, &bad);
    if (grants.status != CN_OK) return CLI_EXIT_OPEN;
    if (first && !cli.argv_params_done) {
        struct param_pass params = {.status = CN_OK};
        (void)cli_args_parse(cli.argc, cli.argv, &again, argv_param_keep, &params, &message, &bad);
        if (params.status != CN_OK) {
            err_text("the parameters could not be stored: error ");
            err_number(params.status);
            err_text("\n");
            return CLI_EXIT_STATEMENT;
        }
        cli.argv_params_done = true;
    }
    struct template_pass templates = {.error = &error, .status = CN_OK};
    (void)cli_args_parse(cli.argc, cli.argv, &again, template_keep, &templates, &message, &bad);
    if (templates.status != CN_OK) return CLI_EXIT_STATEMENT;
    cn_status status = cn_connect(cli.database, &cli.conn, &error);
    if (status == CN_OK && cli.opts.conn_restrict != 0) status = cn_conn_restrict(cli.conn, cli.opts.conn_restrict);
    if (status == CN_OK) status = cn_conn_set_interrupt(cli.conn, 100, poll_interrupt, nullptr);
    if (status != CN_OK) {
        err_report("connection", status, &error);
        return CLI_EXIT_STATEMENT;
    }
    return CLI_EXIT_OK;
}

/* The CLI's memory goes back to its account, before the last database closes and the account with it. */
static void release_memory(void)
{
    while (cli.depth > 0) pop_input();
    list_free(&cli.inputs);
    term_close();
    cli_chain_free(&cli.param_bytes);
    cli.param_dead = 0;
    list_free(&cli.params);
    cli.n_params = 0;
    cli_chain_free(&cli.output.final_name);
    cli_chain_free(&cli.output.staged_name);
    cli_chain_free(&cli.operation);
    cn_cli_reset();
}

int main(int argc, char **argv)
{
    const char *message = nullptr, *bad = nullptr;
    cn_error error;
    (void)os_cli_init(&cli.interrupts);
#ifdef CN_CLI_TEST_ASSERT
    // u_cli_no_dialog's build of the program: an assertion that fails right after the process set-up.
    CN_ASSERT(argc < 0);
#endif
    cli.err_terminal = os_std_is_terminal(2);
    cli.out = (struct cli_out){.buf = out_buf, .cap = sizeof out_buf, .flush = out_flush};
    cn_status status =
        cli_args_parse((uint32_t)argc, (const char *const *)argv, &cli.opts, param_keep, nullptr, &message, &bad);
    if (status != CN_OK || cli.bad_param) {
        err_text(status != CN_OK ? message : "--param takes name=type:value");
        if (bad != nullptr) {
            err_text(": ");
            err_data(bad);
        }
        err_text("\n");
        return CLI_EXIT_USAGE;
    }
    if (cli.opts.version || cli.opts.help) {
        if (cli.opts.version) {
            put(&cli.out, cn_version_string());
            put(&cli.out, "\n");
        } else {
            usage();
        }
        return cli_out_flush(&cli.out) == CN_OK ? CLI_EXIT_OK : CLI_EXIT_STATEMENT;
    }
    cli.terminal = os_std_is_terminal(1);
    cli.argc = (uint32_t)argc;
    cli.argv = (const char *const *)argv;
    api_runtime_cli_enable();
    if (open_database(cli.opts.db, &cli.database, &error) != CN_OK) return CLI_EXIT_OPEN;
    uint32_t code = attach(true);
    if (code != CLI_EXIT_OK) {
        release_memory();
        (void)cn_close(cli.database);
        return (int)code;
    }
    if (cli.opts.operation != nullptr) status = dot_operation(cli.opts.operation);
    if (status == CN_OK && cli.opts.output != nullptr) status = output_open(cli.opts.output);
    if (status != CN_OK) {
        release_memory();
        (void)cn_disconnect(cli.conn);
        (void)cn_close(cli.database);
        return CLI_EXIT_STATEMENT;
    }
    if (cli.opts.format == CLI_FORMAT_JSON) json_begin();
    if (cli.opts.statement == nullptr && cli.opts.file == nullptr && os_std_is_terminal(0) && cli.terminal) term_open();
    status = run_input();
    json_end();
    cn_status closed = output_close();
    if (cli_out_flush(&cli.out) != CN_OK && status == CN_OK) status = CN_ERR_IO;
    if (status == CN_OK) status = closed;
    (void)cn_disconnect(cli.conn);
    release_memory();
    (void)cn_close(cli.database);
    if (atomic_load(&cli.interrupts) != 0) return CLI_EXIT_INTERRUPT;
    return status == CN_OK ? CLI_EXIT_OK : CLI_EXIT_STATEMENT;
}
