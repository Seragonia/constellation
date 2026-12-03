/* The constellation program: opens a database, runs the statements of its argument, a file or standard input, and
 * prints their rows. A client of constellation.h; from os it uses the standard streams, the set-up and its own files. */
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
    CLI_PARAMS_MAX = 64,
};

struct cli_param {
    const char *name, *value;
    uint32_t name_len, type;
};

struct cli {
    struct cli_options opts;
    struct cli_out out;   /* standard output */
    struct cli_out field; /* one CSV or table cell */
    struct cli_param params[CLI_PARAMS_MAX];
    uint32_t n_params;
    bool bad_param;
    bool terminal;
    bool json_first; /* no result row printed yet in the json array */
    cn_conn conn;
    _Atomic uint32_t interrupts;
};

static struct cli cli;
static uint8_t out_buf[CLI_OUT_BYTES], field_buf[CLI_FIELD_BYTES], text_buf[CLI_TEXT_BYTES], read_buf[CLI_READ_BYTES];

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
    cli.n_params++;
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

/* Runs one statement; a statement of blanks only is skipped. */
static cn_status run_statement(const uint8_t *text, uint64_t len)
{
    cn_error error;
    cn_stmt stmt;
    cn_result result;
    uint64_t at = 0;
    while (at < len && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')) at++;
    if (at == len) return CN_OK;
    uint32_t format = cli.opts.format != 0 ? cli.opts.format : cli.terminal ? CLI_FORMAT_TABLE : CLI_FORMAT_JSONL;
    cn_status status = cn_prepare(cli.conn, cli.opts.lang, (const char *)text, len, cli.opts.statement_flags, &stmt, &error);
    if (status == CN_OK) {
        status = bind_params(stmt, &error);
        if (status == CN_OK) status = cn_execute(stmt, &result, &error);
        if (status != CN_OK) {
            err_report("statement", status, &error);
        } else {
            status = print_rows(result, format);
            (void)cn_result_close(result);
        }
        (void)cn_stmt_close(stmt);
    } else {
        err_report("statement", status, &error);
    }
    return status;
}

/* Feeds bytes to the splitter and runs each statement it ends; the unfinished one stays in text_buf. */
struct feed {
    struct cli_split split;
    uint64_t pending; /* bytes of the open statement in text_buf */
    cn_status first_error;
};

static bool feed_statement(struct feed *feed)
{
    cn_status status = run_statement(text_buf, feed->pending);
    feed->pending = 0;
    if (status != CN_OK && feed->first_error == CN_OK) feed->first_error = status;
    return status == CN_OK || cli.opts.continue_on_error;
}

static bool feed_bytes(struct feed *feed, const uint8_t *bytes, uint64_t len)
{
    while (len > 0) {
        uint64_t body = 0, used = 0;
        bool ended = cli_split_scan(&feed->split, bytes, len, &body, &used);
        if (body > CLI_TEXT_BYTES - feed->pending) {
            err_text("a statement above 1 MiB is not supported by this build of the program\n");
            feed->first_error = CN_ERR_UNSUPPORTED;
            return false;
        }
        memcpy(text_buf + feed->pending, bytes, body);
        feed->pending += body;
        bytes += used;
        len -= used;
        if (ended && !feed_statement(feed)) return false;
        if (atomic_load(&cli.interrupts) != 0) return false;
    }
    return true;
}

static uint32_t poll_interrupt(void *)
{
    return atomic_load(&cli.interrupts);
}

static cn_status run_input(void)
{
    struct feed feed = {0};
    cli_split_init(&feed.split, cli.opts.lang);
    if (cli.opts.statement != nullptr) return run_statement((const uint8_t *)cli.opts.statement, strlen(cli.opts.statement));
    bool more = true;
    if (cli.opts.file != nullptr) {
        os_file *file = nullptr;
        cn_status status = os_file_open(cli.opts.file, OS_READ, &file, nullptr);
        if (status != CN_OK) {
            err_text("the statement file could not be opened\n");
            return status;
        }
        for (uint64_t offset = 0; more;) {
            uint32_t n = 0;
            status = os_file_read_at(file, offset, read_buf, sizeof read_buf, &n);
            if (status != CN_OK || n == 0) break;
            more = feed_bytes(&feed, read_buf, n);
            offset += n;
        }
        os_file_close(file);
        if (status != CN_OK) return status;
    } else {
        while (more) {
            uint32_t n = 0;
            if (os_std_read(read_buf, sizeof read_buf, &n) != CN_OK || n == 0) break;
            more = feed_bytes(&feed, read_buf, n);
        }
    }
    if (more && cli_split_pending(&feed.split)) (void)feed_statement(&feed);
    return feed.first_error;
}

static cn_status open_database(cn_db *database, cn_error *error)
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
        // The process claim needs the cap in place first; the limit is then the cap.
        uint64_t physical = 0;
        uint32_t cores = 0;
        if (options.memory_limit == 0 && os_machine(&physical, &cores) == CN_OK) options.memory_limit = physical / 4;
        if (options.memory_limit == 0 || os_process_cap_set(options.memory_limit) != CN_OK) {
            err_text("no memory cap could be set on this process: pass --memory-scope engine to run without one\n");
            return CN_ERR_UNSUPPORTED;
        }
    }
    bool memory = strcmp(opts->db, ":memory:") == 0;
    cn_status status = cn_open(memory ? nullptr : opts->db, memory ? 0 : strlen(opts->db), &options, database, error);
    if (status != CN_OK) {
        err_report(opts->db, status, error);
        if (cn_error_phase(error) == CN_PHASE_OPEN && cn_error_position(error) != UINT64_MAX)
            err_text("repair with --accept-log-loss BLOCK, or read the checkpointed image with --image-only\n");
    }
    return status;
}

int main(int argc, char **argv)
{
    const char *message = nullptr, *bad = nullptr;
    cn_error error;
    cn_db database;
    (void)os_cli_init(&cli.interrupts);
    cli.out = (struct cli_out){.buf = out_buf, .cap = sizeof out_buf, .flush = out_flush};
    cli.field = (struct cli_out){.buf = field_buf, .cap = sizeof field_buf, .flush = field_flush};
    cli.json_first = true;
    cn_status status = cli_args_parse((uint32_t)argc, (const char *const *)argv, &cli.opts, param_keep, nullptr, &message, &bad);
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
    if (open_database(&database, &error) != CN_OK) return CLI_EXIT_OPEN;
    struct grant_pass grants = {.database = database, .error = &error};
    struct cli_options again;
    (void)cli_args_parse((uint32_t)argc, (const char *const *)argv, &again, grant_keep, &grants, &message, &bad);
    if (grants.status != CN_OK) {
        (void)cn_close(database);
        return CLI_EXIT_OPEN;
    }
    status = cn_connect(database, &cli.conn, &error);
    if (status == CN_OK && cli.opts.conn_restrict != 0) status = cn_conn_restrict(cli.conn, cli.opts.conn_restrict);
    if (status == CN_OK) status = cn_conn_set_interrupt(cli.conn, 100, poll_interrupt, nullptr);
    if (status != CN_OK) {
        err_report("connection", status, &error);
    } else {
        bool array = cli.opts.format == CLI_FORMAT_JSON;
        if (array) put(&cli.out, "[");
        status = run_input();
        if (array) put(&cli.out, "]\n");
        if (cli_out_flush(&cli.out) != CN_OK && status == CN_OK) status = CN_ERR_IO;
    }
    (void)cn_disconnect(cli.conn);
    (void)cn_close(database);
    if (atomic_load(&cli.interrupts) != 0) return CLI_EXIT_INTERRUPT;
    return status == CN_OK ? CLI_EXIT_OK : CLI_EXIT_STATEMENT;
}
