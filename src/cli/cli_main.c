/* The constellation program: opens a database, runs the statements of its argument, a file or standard input, and
 * prints their rows. A client of constellation.h; from os it uses the standard streams, the set-up and its own files.
 */
#include <string.h>

#include "cli.h"
#include "os.h"

enum : uint32_t {
    CLI_EXIT_OK = 0,
    CLI_EXIT_STATEMENT = 1,
    CLI_EXIT_USAGE = 2,
    CLI_EXIT_OPEN = 3,
    CLI_EXIT_INTERRUPT = 130,
    CLI_OUT_BYTES = 65536,
    CLI_FIELD_BYTES = 65536,
    CLI_TEXT_BYTES = 1u << 20,
    CLI_READ_BYTES = 65536,
    CLI_READ_NEST = 4, /* the top input and the .read files it runs, each with a block of its own */
    CLI_PARAMS_MAX = 64,
};

struct cli_param {
    const char *name, *value, *text; /* text: name=type:value as given */
    uint32_t name_len, type;
};

struct cli {
    struct cli_options opts;
    struct cli_out out;   /* standard output */
    struct cli_out field; /* one CSV or table cell */
    struct cli_param params[CLI_PARAMS_MAX];
    uint32_t n_params;
    uint32_t argc;
    const char *const *argv;
    uint64_t param_used; /* bytes of param_text taken by .param */
    bool bad_param;
    bool terminal;
    bool json_first; /* no result row printed yet in the json array */
    bool timer, quit, cap_set;
    cn_db database;
    cn_conn conn;
    _Atomic uint32_t interrupts;
};

static struct cli cli;
static uint8_t out_buf[CLI_OUT_BYTES], field_buf[CLI_FIELD_BYTES], text_buf[CLI_TEXT_BYTES];
static uint8_t read_pool[CLI_READ_NEST][CLI_READ_BYTES];
static char param_text[CLI_TEXT_BYTES];
static uint32_t read_depth;

static cn_status out_flush(void *, const uint8_t *bytes, uint32_t n)
{
    return os_std_write(1, bytes, n);
}

/* A cell longer than the field buffer is cut there. */
static cn_status field_flush(void *, const uint8_t *, uint32_t)
{
    return CN_ERR_UNSUPPORTED;
}

static void err_text(const char *text)
{
    (void)os_std_write(2, text, (uint32_t)strlen(text));
}

static void err_number(uint64_t value)
{
    char digits[24];
    uint32_t at = sizeof digits;
    do digits[--at] = (char)('0' + value % 10);
    while ((value /= 10) != 0);
    (void)os_std_write(2, digits + at, (uint32_t)(sizeof digits - at));
}

/* The error of a refused call on standard error: its code, its message, and the offset in the statement. */
static void err_report(const char *what, cn_status status, const cn_error *error)
{
    err_text(what);
    err_text(": error ");
    err_number(status);
    err_text(": ");
    err_text(cn_error_message(error));
    if (cn_error_position(error) != UINT64_MAX) {
        err_text(cn_error_phase(error) == CN_PHASE_OPEN ? " (log block " : " (at byte ");
        err_number(cn_error_position(error));
        err_text(")");
    }
    err_text("\n");
}

static void put(struct cli_out *out, const char *text)
{
    cli_out_bytes(out, text, strlen(text));
}

static void put_u64(struct cli_out *out, uint64_t value)
{
    char digits[24];
    uint32_t at = sizeof digits;
    do digits[--at] = (char)('0' + value % 10);
    while ((value /= 10) != 0);
    cli_out_bytes(out, digits + at, sizeof digits - at);
}

/* A scalar's text from the engine, in pieces. */
static void put_text(struct cli_out *out, const cn_value *value, uint32_t style)
{
    char piece[256];
    uint64_t offset = 0;
    uint32_t n = 0;
    uint8_t done = 0;
    while (!done && cn_value_text(value, style, offset, piece, sizeof piece, &n, &done) == CN_OK) {
        cli_out_bytes(out, piece, n);
        offset += n;
        if (n == 0 && !done) break;
    }
    if (!done) put(out, style == CN_TEXT_JSON ? "null" : "?");
}

/* A value that is no list, map or path, as JSON. */
static void put_json_scalar(struct cli_out *out, const cn_value *value)
{
    if (value->type == CN_TYPE_STRING) {
        cli_out_json_string(out, value->u.bytes.ptr, value->u.bytes.len);
    } else if (value->type == CN_TYPE_NODE) {
        put(out, "{\"id\":");
        put_u64(out, value->u.node.id);
        put(out, "}");
    } else if (value->type == CN_TYPE_RELATIONSHIP) {
        put(out, "{\"id\":");
        put_u64(out, value->u.relationship.id);
        put(out, ",\"start\":");
        put_u64(out, value->u.relationship.start);
        put(out, ",\"end\":");
        put_u64(out, value->u.relationship.end);
        put(out, "}");
    } else {
        put_text(out, value, CN_TEXT_JSON);
    }
}

static bool is_container(const cn_value *value)
{
    return value->type == CN_TYPE_LIST || value->type == CN_TYPE_SET || value->type == CN_TYPE_MAP ||
           value->type == CN_TYPE_PATH;
}

/* A list, map or path as JSON, a path as the array of its nodes and relationships. One bit per open container says
 * whether it has an item yet. */
static bool put_json_container(struct cli_out *out, cn_batch batch, uint32_t col, uint32_t row)
{
    static uint8_t has_item[512];
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_value scalar;
    uint32_t depth = 0;
    bool after_key = false;
    if (cn_value_reader_open(batch, col, row, &reader, nullptr) != CN_OK) return false;
    has_item[0] = 0;
    while (cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event != CN_VE_END) {
        if (event == CN_VE_LIST_END || event == CN_VE_PATH_END || event == CN_VE_MAP_END) {
            put(out, event == CN_VE_MAP_END ? "}" : "]");
            depth--;
            continue;
        }
        if (!after_key && has_item[depth]) put(out, ",");
        has_item[depth] = 1;
        after_key = event == CN_VE_MAP_KEY;
        if (event == CN_VE_LIST_BEGIN || event == CN_VE_PATH_BEGIN || event == CN_VE_MAP_BEGIN) {
            put(out, event == CN_VE_MAP_BEGIN ? "{" : "[");
            if (++depth == sizeof has_item) break;
            has_item[depth] = 0;
        } else if (event == CN_VE_MAP_KEY) {
            cli_out_json_string(out, scalar.u.bytes.ptr, scalar.u.bytes.len);
            put(out, ":");
        } else {
            put_json_scalar(out, &scalar);
        }
    }
    return cn_value_reader_close(reader) == CN_OK && event == CN_VE_END;
}

static bool put_json_cell(struct cli_out *out, cn_batch batch, uint32_t col, uint32_t row, const cn_value *value)
{
    if (is_container(value)) return put_json_container(out, batch, col, row);
    put_json_scalar(out, value);
    return true;
}

/* A cell of the csv, tsv and table formats: plain text for scalars, JSON for the rest. */
static bool put_plain_cell(struct cli_out *out, cn_batch batch, uint32_t col, uint32_t row, const cn_value *value)
{
    if (value->type == CN_TYPE_NULL || value->type == CN_TYPE_UNBOUND) return true;
    if (value->type == CN_TYPE_STRING) {
        cli_out_bytes(out, value->u.bytes.ptr, value->u.bytes.len);
        return true;
    }
    if (is_container(value) || value->type == CN_TYPE_NODE || value->type == CN_TYPE_RELATIONSHIP)
        return put_json_cell(out, batch, col, row, value);
    put_text(out, value, CN_TEXT_PLAIN);
    return true;
}

/* One finished cell or column name on standard output, quoted or escaped as the format and the terminal ask. */
static void field_out(uint32_t format, bool null, bool last)
{
    struct cli_out *out = &cli.out;
    if (format == CLI_FORMAT_CSV || format == CLI_FORMAT_TSV) {
        cli_out_csv(out, cli.field.buf, cli.field.len, format == CLI_FORMAT_CSV ? ',' : '\t', null);
        put(out, last ? "\r\n" : format == CLI_FORMAT_CSV ? "," : "\t");
    } else {
        if (cli.terminal || cli.opts.escape_controls)
            cli_out_terminal(out, cli.field.buf, cli.field.len);
        else
            cli_out_bytes(out, cli.field.buf, cli.field.len);
        put(out, last ? "\n" : " | ");
    }
    cli.field.len = 0;
    cli.field.status = CN_OK;
}

static cn_status column_name(cn_result result, uint32_t col, struct cli_out *out)
{
    char piece[256];
    uint64_t len = 0, offset = 0;
    uint32_t n = 0, type = 0;
    CN_TRY(cn_result_column(result, col, &len, &type));
    while (offset < len) {
        CN_TRY(cn_result_column_name(result, col, offset, piece, sizeof piece, &n));
        cli_out_bytes(out, piece, n);
        offset += n;
    }
    return CN_OK;
}

static cn_status print_rows(cn_result result, uint32_t format)
{
    cn_batch batch;
    cn_error error;
    uint32_t n_cols = 0;
    struct cli_out *out = &cli.out;
    bool json = format == CLI_FORMAT_JSON || format == CLI_FORMAT_JSONL;
    CN_TRY(cn_result_column_count(result, &n_cols));
    for (uint32_t col = 0; !json && col < n_cols; col++) {
        CN_TRY(column_name(result, col, &cli.field));
        field_out(format, false, col + 1 == n_cols);
    }
    cn_status status = CN_OK;
    while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
        uint32_t rows = 0;
        status = cn_batch_rows(batch, &rows);
        for (uint32_t row = 0; status == CN_OK && row < rows; row++) {
            if (format == CLI_FORMAT_JSON) put(out, cli.json_first ? "" : ",\n");
            cli.json_first = false;
            if (json) put(out, "{");
            for (uint32_t col = 0; status == CN_OK && col < n_cols; col++) {
                cn_value value;
                status = cn_batch_value(batch, col, row, &value);
                if (status != CN_OK) break;
                bool whole = true;
                if (json) {
                    CN_TRY(column_name(result, col, &cli.field));
                    cli_out_json_string(out, cli.field.buf, cli.field.len);
                    cli.field.len = 0;
                    put(out, ":");
                    whole = put_json_cell(out, batch, col, row, &value);
                    put(out, col + 1 == n_cols ? "" : ",");
                } else {
                    whole = put_plain_cell(&cli.field, batch, col, row, &value);
                    field_out(format, value.type == CN_TYPE_NULL || value.type == CN_TYPE_UNBOUND, col + 1 == n_cols);
                }
                if (!whole) status = CN_ERR_UNSUPPORTED;
            }
            if (json) put(out, format == CLI_FORMAT_JSONL ? "}\n" : "}");
        }
        (void)cn_batch_release(batch);
        // Rows leave as they arrive, one batch at a time.
        if (status == CN_OK) status = cli_out_flush(out);
        if (status != CN_OK) break;
    }
    if (status == CN_EOF) return CN_OK;
    if (status == CN_ERR_UNSUPPORTED)
        err_text("a value of this result cannot be printed yet\n");
    else
        err_report("statement", status, &error);
    return status;
}

static void param_keep(void *, uint32_t kind, const char *value)
{
    if (kind != CLI_REPEAT_PARAM) return;
    struct cli_param *param = &cli.params[cli.n_params];
    if (cli.n_params == CLI_PARAMS_MAX ||
        !cli_param_parse(value, &param->name, &param->name_len, &param->type, &param->value)) {
        cli.bad_param = true;
        return;
    }
    param->text = value;
    cli.n_params++;
}

/* .param NAME=TYPE:VALUE: the text is copied, since the line it came in is reused. A name already bound is replaced. */
static cn_status dot_param(const char *text)
{
    const char *name = nullptr, *value = nullptr;
    uint32_t name_len = 0, type = 0;
    if (!cli_param_parse(text, &name, &name_len, &type, &value)) {
        err_text(".param takes name=type:value\n");
        return CN_ERR_ARGUMENT;
    }
    uint64_t len = strlen(text);
    if (len + 1 > CLI_TEXT_BYTES - cli.param_used) {
        err_text(".param: the parameter values take more than 1 MiB\n");
        return CN_ERR_UNSUPPORTED;
    }
    char *copy = param_text + cli.param_used;
    memcpy(copy, text, len + 1);
    cli.param_used += len + 1;
    (void)cli_param_parse(copy, &name, &name_len, &type, &value);
    uint32_t i = 0;
    while (i < cli.n_params && (cli.params[i].name_len != name_len || memcmp(cli.params[i].name, copy, name_len) != 0))
        i++;
    if (i == cli.n_params) {
        if (cli.n_params == CLI_PARAMS_MAX) {
            err_text(".param: at most 64 parameters\n");
            return CN_ERR_ARGUMENT;
        }
        cli.n_params++;
    }
    cli.params[i] = (struct cli_param){.name = name, .value = value, .text = copy, .name_len = name_len, .type = type};
    return CN_OK;
}

struct grant_pass {
    cn_db database;
    cn_error *error;
    cn_status status;
};

/* Second walk of the arguments, after the open: each --allow-read and --allow-write directory is granted. */
static void grant_keep(void *ctx, uint32_t kind, const char *value)
{
    struct grant_pass *pass = ctx;
    if (pass->status != CN_OK || (kind != CLI_REPEAT_ALLOW_READ && kind != CLI_REPEAT_ALLOW_WRITE)) return;
    pass->status = cn_fs_grant(pass->database, value, strlen(value),
                               kind == CLI_REPEAT_ALLOW_READ ? CN_FS_READ : CN_FS_WRITE, pass->error);
    if (pass->status != CN_OK) err_report(value, pass->status, pass->error);
}

/* Calls take with each block of the file, read into block, until take returns false. The status of the open or read. */
static cn_status file_blocks(const char *path, uint8_t *block,
                             bool (*take)(void *ctx, const uint8_t *bytes, uint32_t n), void *ctx)
{
    os_file *file = nullptr;
    cn_status status = os_file_open(path, OS_READ, &file, nullptr);
    if (status != CN_OK) return status;
    bool more = true;
    for (uint64_t offset = 0; more;) {
        uint32_t n = 0;
        status = os_file_read_at(file, offset, block, CLI_READ_BYTES, &n);
        if (status != CN_OK || n == 0) break;
        more = take(ctx, block, n);
        offset += n;
    }
    os_file_close(file);
    return status;
}

/* Registers one NAME=PATH template: the file is appended to a builder in blocks, then the builder is ended. A read
 * failure leaves the builder open, since ending it would register the part of the file read so far. */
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
    if (read_depth == CLI_READ_NEST) {
        err_text(spec);
        err_text(": the template is read inside .read files nested 4 deep\n");
        return CN_ERR_UNSUPPORTED;
    }
    cn_stmt_builder builder;
    cn_status status = cn_template_add_begin(cli.database, spec, name_len, cli.opts.lang, &builder, error);
    if (status != CN_OK) {
        err_report(spec, status, error);
        return status;
    }
    struct template_feed feed = {.builder = builder, .error = error, .status = CN_OK};
    cn_status read = file_blocks(path, read_pool[read_depth], template_take, &feed);
    if (read != CN_OK) {
        err_text(spec);
        err_text(": error ");
        err_number(read);
        err_text(": the template file could not be read\n");
        return read;
    }
    if (feed.status != CN_OK) {
        err_report(spec, feed.status, error);
        return feed.status;
    }
    status = cn_template_add_end(builder, error);
    if (status != CN_OK) err_report(spec, status, error);
    return status;
}

struct template_pass {
    cn_db database;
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

/* Binds each --param the statement names. */
static cn_status bind_params(cn_stmt stmt, cn_error *error)
{
    uint32_t count = 0;
    CN_TRY(cn_stmt_param_count(stmt, &count));
    for (uint32_t index = 0; index < count; index++) {
        char name[256];
        uint32_t n = 0;
        uint64_t len = 0;
        CN_TRY(cn_stmt_param_name(stmt, index, 0, name, sizeof name, &n, &len));
        for (uint32_t i = 0; i < cli.n_params; i++) {
            const struct cli_param *param = &cli.params[i];
            if (param->name_len != len || len != n || memcmp(param->name, name, n) != 0) continue;
            CN_TRY(cn_bind_text(stmt, name, n, param->type, param->value, strlen(param->value), error));
        }
    }
    return CN_OK;
}

static void timer_report(uint64_t start)
{
    if (!cli.timer) return;
    err_text("time: ");
    err_number((os_now_monotonic_ns() - start) / 1000);
    err_text(" us\n");
}

/* Binds, runs and prints a prepared statement; it is closed in every case. */
static cn_status run_prepared(cn_stmt stmt)
{
    cn_error error;
    cn_result result;
    uint32_t format = cli.opts.format != 0 ? cli.opts.format : cli.terminal ? CLI_FORMAT_TABLE : CLI_FORMAT_JSONL;
    cn_status status = bind_params(stmt, &error);
    if (status == CN_OK) status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) {
        err_report("statement", status, &error);
    } else {
        status = print_rows(result, format);
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

/* Runs one statement; a statement of blanks only is skipped. */
static cn_status run_statement(const uint8_t *text, uint64_t len)
{
    uint64_t at = 0;
    while (at < len && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')) at++;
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

/* .run NAME: the template's statement with the bound parameters. */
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

static void dot_help(void)
{
    put(&cli.out, ".help                       this list\n");
    put(&cli.out, ".param NAME=TYPE:VALUE      bind a parameter for .run and for statements\n");
    put(&cli.out, ".params                     the parameters bound\n");
    put(&cli.out, ".run NAME                   run a template with the parameters bound\n");
    put(&cli.out, ".format NAME                table, csv, tsv, json or jsonl\n");
    put(&cli.out, ".language NAME              the statement language\n");
    put(&cli.out, ".timer on|off               print the time of each statement on standard error\n");
    put(&cli.out, ".memory                     the memory statistics\n");
    put(&cli.out, ".open PATH                  open another database with the same options\n");
    put(&cli.out, ".read PATH                  run the statements of a file\n");
    put(&cli.out, ".quit                       end the input\n");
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
        {"plan_cache_bytes", s.plan_cache_bytes},
        {"statement_bytes", s.statement_bytes},
        {"reserve_bytes", s.reserve_bytes},
        {"commit_failures", s.commit_failures},
        {"os_cap_hits", s.os_cap_hits},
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

static void dot_params(void)
{
    for (uint32_t i = 0; i < cli.n_params; i++) {
        cli_out_terminal(&cli.out, (const uint8_t *)cli.params[i].text, strlen(cli.params[i].text));
        put(&cli.out, "\n");
    }
}

static cn_status open_database(const char *path, cn_db *database, cn_error *error);
static uint32_t attach(void);

/* .open PATH: the database in place of the open one, with the same options, grants and templates. */
static cn_status dot_open(const char *path)
{
    cn_error error;
    if (*path == '\0') {
        err_text(".open takes a database path\n");
        return CN_ERR_ARGUMENT;
    }
    (void)cn_disconnect(cli.conn);
    (void)cn_close(cli.database);
    cli.conn = (cn_conn){0};
    cli.database = (cn_db){0};
    cn_status status = open_database(path, &cli.database, &error);
    if (status != CN_OK) return status;
    if (attach() != CLI_EXIT_OK) {
        (void)cn_close(cli.database);
        cli.database = (cn_db){0};
        return CN_ERR_IO;
    }
    return CN_OK;
}

static cn_status dot_missing(const char *word, const char *reason)
{
    err_text(".");
    err_text(word);
    err_text(": not implemented in this build: ");
    err_text(reason);
    err_text("\n");
    return CN_ERR_UNSUPPORTED;
}

static cn_status run_file(const char *path);

/* One dot command, run from the input. A failed one stops the input unless --continue-on-error is given. */
static cn_status run_dot(const struct cli_dot *dot)
{
    const char *arg = dot->arg;
    switch (dot->kind) {
    case CLI_DOT_HELP: dot_help(); return CN_OK;
    case CLI_DOT_PARAM: return dot_param(arg);
    case CLI_DOT_PARAMS: dot_params(); return CN_OK;
    case CLI_DOT_RUN: return run_template(arg);
    case CLI_DOT_FORMAT: {
        uint32_t format = cli_format_parse(arg);
        if (format == 0) {
            err_text(".format takes table, csv, tsv, json or jsonl\n");
            return CN_ERR_ARGUMENT;
        }
        cli.opts.format = format;
        return CN_OK;
    }
    case CLI_DOT_LANGUAGE: {
        uint32_t lang = cli_lang_parse(arg);
        if (lang == 0) {
            err_text(".language takes opencypher, gql, sqlpgq, gremlin, sparql or graphql\n");
            return CN_ERR_ARGUMENT;
        }
        cli.opts.lang = lang;
        return CN_OK;
    }
    case CLI_DOT_TIMER:
        if (strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0) {
            cli.timer = strcmp(arg, "on") == 0;
            return CN_OK;
        }
        err_text(".timer takes on or off\n");
        return CN_ERR_ARGUMENT;
    case CLI_DOT_MEMORY: return dot_memory();
    case CLI_DOT_OPEN: return dot_open(arg);
    case CLI_DOT_READ:
        if (*arg == '\0') {
            err_text(".read takes a file path\n");
            return CN_ERR_ARGUMENT;
        }
        return run_file(arg);
    case CLI_DOT_QUIT: cli.quit = true; return CN_OK;
    case CLI_DOT_TEMPLATES: return dot_missing("templates", "the C API has no cn_template_list yet");
    case CLI_DOT_SCHEMA: return dot_missing("schema", "the C API has no cn_grammar_export yet");
    case CLI_DOT_GRAMMAR: return dot_missing("grammar", "the C API has no cn_grammar_export yet");
    case CLI_DOT_OUTPUT: return dot_missing("output", "the output file is not written by this build");
    default:
        err_text(".");
        err_text(dot->word);
        err_text(": unknown dot command, see .help\n");
        return CN_ERR_ARGUMENT;
    }
}

/* Feeds bytes to the splitter and runs each statement it ends; the unfinished one stays in text_buf. */
struct feed {
    struct cli_split split;
    uint64_t pending; /* bytes of the open statement, or of the dot line, in text_buf */
    cn_status first_error;
    bool in_dot;     /* a dot line is being read */
    bool line_start; /* only blanks since the last line end */
    bool stopped;    /* the input ended early: a quit, an interrupt or a refused statement */
};

static bool feed_statement(struct feed *feed)
{
    cn_status status = run_statement(text_buf, feed->pending);
    feed->pending = 0;
    if (status != CN_OK && feed->first_error == CN_OK) feed->first_error = status;
    return status == CN_OK || cli.opts.continue_on_error;
}

/* The dot line in text_buf, run. False stops the input. */
static bool feed_dot(struct feed *feed)
{
    text_buf[feed->pending] = '\0';
    feed->pending = 0;
    struct cli_dot dot;
    cli_dot_parse((char *)text_buf, &dot);
    cn_status status = run_dot(&dot);
    if (status != CN_OK && feed->first_error == CN_OK) feed->first_error = status;
    return status == CN_OK || cli.opts.continue_on_error;
}

static void feed_track(struct feed *feed, const uint8_t *bytes, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) {
        if (bytes[i] == '\n')
            feed->line_start = true;
        else if (bytes[i] != ' ' && bytes[i] != '\t' && bytes[i] != '\r')
            feed->line_start = false;
    }
}

static bool feed_bytes(struct feed *feed, const uint8_t *bytes, uint64_t len)
{
    while (len > 0 && !cli.quit) {
        if (feed->in_dot) {
            uint64_t n = 0;
            while (n < len && bytes[n] != '\n') n++;
            if (n > CLI_TEXT_BYTES - 1 - feed->pending) {
                err_text("a dot command above 1 MiB is not supported by this build of the program\n");
                feed->first_error = CN_ERR_UNSUPPORTED;
                return false;
            }
            memcpy(text_buf + feed->pending, bytes, n);
            feed->pending += n;
            if (n == len) break;
            bytes += n + 1;
            len -= n + 1;
            feed->in_dot = false;
            feed->line_start = true;
            if (!feed_dot(feed)) return false;
            continue;
        }
        if (!cli_split_pending(&feed->split)) {
            while (len > 0 && (bytes[0] == ' ' || bytes[0] == '\t' || bytes[0] == '\r' || bytes[0] == '\n')) {
                if (bytes[0] == '\n') feed->line_start = true;
                bytes++;
                len--;
            }
            if (len == 0) break;
            if (bytes[0] == '.' && feed->line_start) {
                feed->in_dot = true;
                feed->pending = 0;
                continue;
            }
        }
        uint64_t body = 0, used = 0;
        bool ended = cli_split_scan(&feed->split, bytes, len, &body, &used);
        if (body > CLI_TEXT_BYTES - feed->pending) {
            err_text("a statement above 1 MiB is not supported by this build of the program\n");
            feed->first_error = CN_ERR_UNSUPPORTED;
            return false;
        }
        memcpy(text_buf + feed->pending, bytes, body);
        feed->pending += body;
        feed_track(feed, bytes, used);
        bytes += used;
        len -= used;
        if (ended && !feed_statement(feed)) return false;
        if (atomic_load(&cli.interrupts) != 0) return false;
    }
    return !cli.quit;
}

static bool feed_block(void *ctx, const uint8_t *bytes, uint32_t n)
{
    struct feed *feed = ctx;
    bool more = feed_bytes(feed, bytes, n);
    feed->stopped = !more;
    return more;
}

/* The end of an input: a dot line without its line end, then the statement left open. */
static cn_status feed_end(struct feed *feed)
{
    if (!feed->stopped && feed->in_dot) {
        feed->in_dot = false;
        (void)feed_dot(feed);
    }
    if (!feed->stopped && !cli.quit && cli_split_pending(&feed->split)) (void)feed_statement(feed);
    return feed->first_error;
}

/* The statements and dot commands of a file, read in blocks of the buffer of its depth. */
static cn_status run_file(const char *path)
{
    if (read_depth == CLI_READ_NEST) {
        err_text(".read: files nest at most 4 deep\n");
        return CN_ERR_UNSUPPORTED;
    }
    struct feed feed = {0};
    cli_split_init(&feed.split, cli.opts.lang);
    feed.line_start = true;
    uint8_t *block = read_pool[read_depth];
    read_depth++;
    cn_status status = file_blocks(path, block, feed_block, &feed);
    read_depth--;
    if (status != CN_OK) {
        err_text("the statement file could not be read\n");
        return status;
    }
    return feed_end(&feed);
}

static cn_status run_stdin(void)
{
    struct feed feed = {0};
    cli_split_init(&feed.split, cli.opts.lang);
    feed.line_start = true;
    uint8_t *block = read_pool[read_depth];
    read_depth++;
    while (!feed.stopped) {
        uint32_t n = 0;
        if (os_std_read(block, CLI_READ_BYTES, &n) != CN_OK || n == 0) break;
        (void)feed_block(&feed, block, n);
    }
    read_depth--;
    return feed_end(&feed);
}

static cn_status run_input(void)
{
    if (cli.opts.statement != nullptr)
        return run_statement((const uint8_t *)cli.opts.statement, strlen(cli.opts.statement));
    if (cli.opts.file != nullptr) return run_file(cli.opts.file);
    return run_stdin();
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
        // The process claim needs the cap in place first; the limit is then the cap, set once for the process.
        uint64_t physical = 0;
        uint32_t cores = 0;
        if (options.memory_limit == 0 && os_machine(&physical, &cores) == CN_OK) options.memory_limit = physical / 4;
        if (!cli.cap_set) {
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

/* The grants, the templates and the connection, in that order, on the open database. The exit code of the first
 * failure, CLI_EXIT_OK when all succeed. */
static uint32_t attach(void)
{
    cn_error error;
    const char *message = nullptr, *bad = nullptr;
    struct cli_options again;
    struct grant_pass grants = {.database = cli.database, .error = &error, .status = CN_OK};
    (void)cli_args_parse(cli.argc, cli.argv, &again, grant_keep, &grants, &message, &bad);
    if (grants.status != CN_OK) return CLI_EXIT_OPEN;
    struct template_pass templates = {.database = cli.database, .error = &error, .status = CN_OK};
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

int main(int argc, char **argv)
{
    const char *message = nullptr, *bad = nullptr;
    cn_error error;
    (void)os_cli_init(&cli.interrupts);
    cli.out = (struct cli_out){.buf = out_buf, .cap = sizeof out_buf, .flush = out_flush};
    cli.field = (struct cli_out){.buf = field_buf, .cap = sizeof field_buf, .flush = field_flush};
    cli.json_first = true;
    cn_status status =
        cli_args_parse((uint32_t)argc, (const char *const *)argv, &cli.opts, param_keep, nullptr, &message, &bad);
    if (status != CN_OK || cli.bad_param) {
        err_text(status != CN_OK ? message : "--param takes name=type:value, at most 64 times");
        if (bad != nullptr) {
            err_text(": ");
            err_text(bad);
        }
        err_text("\n");
        return CLI_EXIT_USAGE;
    }
    if (cli.opts.version || cli.opts.help) {
        put(&cli.out, cli.opts.version ? cn_version_string() : "usage: constellation [options] DB [STATEMENT]");
        put(&cli.out, "\n");
        return cli_out_flush(&cli.out) == CN_OK ? CLI_EXIT_OK : CLI_EXIT_STATEMENT;
    }
    cli.terminal = os_std_is_terminal(1);
    cli.argc = (uint32_t)argc;
    cli.argv = (const char *const *)argv;
    if (open_database(cli.opts.db, &cli.database, &error) != CN_OK) return CLI_EXIT_OPEN;
    uint32_t code = attach();
    if (code != CLI_EXIT_OK) {
        (void)cn_close(cli.database);
        return (int)code;
    }
    bool array = cli.opts.format == CLI_FORMAT_JSON;
    if (array) put(&cli.out, "[");
    status = run_input();
    if (array) put(&cli.out, "]\n");
    if (cli_out_flush(&cli.out) != CN_OK && status == CN_OK) status = CN_ERR_IO;
    (void)cn_disconnect(cli.conn);
    (void)cn_close(cli.database);
    if (atomic_load(&cli.interrupts) != 0) return CLI_EXIT_INTERRUPT;
    return status == CN_OK ? CLI_EXIT_OK : CLI_EXIT_STATEMENT;
}
