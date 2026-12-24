#include <string.h>

#include "cli.h"

bool cli_size_parse(const char *text, uint64_t *out)
{
    *out = 0;
    uint64_t value = 0;
    const char *ptr = text;
    if (*ptr < '0' || *ptr > '9') return false;
    for (; *ptr >= '0' && *ptr <= '9'; ptr++) {
        uint32_t digit = (uint32_t)(*ptr - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    uint32_t shift = 0;
    switch (*ptr | 0x20) {
    case 'k': shift = 10; break;
    case 'm': shift = 20; break;
    case 'g': shift = 30; break;
    case 't': shift = 40; break;
    default: shift = *ptr == '\0' ? 0 : 64;
    }
    if (shift == 64 || (shift != 0 && ptr[1] != '\0') || value == 0 || value > UINT64_MAX >> shift) return false;
    *out = value << shift;
    return true;
}

static bool cli_u32_parse(const char *text, uint32_t *out)
{
    uint64_t value = 0;
    *out = 0;
    for (const char *ptr = text; *ptr != '\0'; ptr++) {
        if (*ptr < '0' || *ptr > '9' || value > UINT32_MAX / 10) return false;
        value = value * 10 + (uint64_t)(*ptr - '0');
    }
    if (*text == '\0' || value > UINT32_MAX) return false;
    *out = (uint32_t)value;
    return true;
}

static bool cli_u64_parse(const char *text, uint64_t *out)
{
    uint64_t value = 0;
    *out = 0;
    for (const char *ptr = text; *ptr != '\0'; ptr++) {
        uint32_t digit = (uint32_t)(*ptr - '0');
        if (*ptr < '0' || *ptr > '9' || value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    if (*text == '\0') return false;
    *out = value;
    return true;
}

struct cli_name {
    const char *name;
    uint32_t value;
};

static uint32_t cli_lookup(const struct cli_name *names, uint32_t count, const char *name)
{
    for (uint32_t i = 0; i < count; i++)
        if (strcmp(names[i].name, name) == 0) return names[i].value;
    return 0;
}

uint32_t cli_format_parse(const char *name)
{
    static const struct cli_name formats[] = {
        {"table", CLI_FORMAT_TABLE}, {"csv", CLI_FORMAT_CSV},     {"tsv", CLI_FORMAT_TSV},
        {"json", CLI_FORMAT_JSON},   {"jsonl", CLI_FORMAT_JSONL},
    };
    return cli_lookup(formats, sizeof formats / sizeof formats[0], name);
}

uint32_t cli_lang_parse(const char *name)
{
    static const struct cli_name langs[] = {
        {"opencypher", CN_LANG_OPENCYPHER}, {"gql", CN_LANG_GQL},         {"gremlin", CN_LANG_GREMLIN},
        {"sparql", CN_LANG_SPARQL},         {"graphql", CN_LANG_GRAPHQL},
    };
    return cli_lookup(langs, sizeof langs / sizeof langs[0], name);
}

bool cli_param_parse(const char *text, const char **name, uint32_t *name_len, uint32_t *type, const char **value)
{
    static const struct cli_name types[] = {
        {"int", CN_TYPE_INT64},         {"float", CN_TYPE_FLOAT64},   {"bool", CN_TYPE_BOOL},
        {"string", CN_TYPE_STRING},     {"decimal", CN_TYPE_DECIMAL}, {"date", CN_TYPE_DATE},
        {"datetime", CN_TYPE_DATETIME}, {"json", CN_TYPE_JSON},       {"null", CN_TYPE_NULL},
        {"uuid", CN_TYPE_UUID},
    };
    *name = text;
    *name_len = 0;
    *type = 0;
    *value = nullptr;
    const char *equals = strchr(text, '=');
    if (equals == nullptr || equals == text) return false;
    const char *colon = strchr(equals + 1, ':');
    if (colon == nullptr || colon - equals - 1 >= 16) return false;
    char type_name[16];
    memcpy(type_name, equals + 1, (size_t)(colon - equals - 1));
    type_name[colon - equals - 1] = '\0';
    *type = cli_lookup(types, sizeof types / sizeof types[0], type_name);
    if (*type == 0 || (*type == CN_TYPE_NULL && colon[1] != '\0')) return false;
    *name_len = (uint32_t)(equals - text);
    *value = colon + 1;
    return true;
}

enum : uint32_t {
    CLI_OPT_MEMORY = 1,
    CLI_OPT_SCOPE,
    CLI_OPT_THREADS,
    CLI_OPT_TEMP_DIR,
    CLI_OPT_TEMP_LIMIT,
    CLI_OPT_LANGUAGE,
    CLI_OPT_OPERATION,
    CLI_OPT_FILE,
    CLI_OPT_FORMAT,
    CLI_OPT_OUTPUT,
    CLI_OPT_PARAM,
    CLI_OPT_ALLOW_READ,
    CLI_OPT_ALLOW_WRITE,
    CLI_OPT_TEMPLATE,
    CLI_OPT_BUSY,
    CLI_OPT_ACCEPT,
    CLI_OPT_FLAGS = 64, /* options without a value from here */
    CLI_OPT_READ_ONLY,
    CLI_OPT_CREATE,
    CLI_OPT_ALLOW_UNVERIFIED_FS,
    CLI_OPT_MUST_EXIST,
    CLI_OPT_IMAGE_ONLY,
    CLI_OPT_COMMIT_MEMORY,
    CLI_OPT_NO_FILES,
    CLI_OPT_CONTINUE,
    CLI_OPT_ESCAPE,
    CLI_OPT_RO_STATEMENTS,
    CLI_OPT_TEMPLATES_ONLY,
    CLI_OPT_EXPLAIN,
    CLI_OPT_PROFILE,
    CLI_OPT_NO_HISTORY,
    CLI_OPT_JSON_TYPED,
    CLI_OPT_VERSION,
    CLI_OPT_HELP,
};

static const struct cli_name cli_options_table[] = {
    {"-m", CLI_OPT_MEMORY},
    {"--memory", CLI_OPT_MEMORY},
    {"--memory-scope", CLI_OPT_SCOPE},
    {"-t", CLI_OPT_THREADS},
    {"--threads", CLI_OPT_THREADS},
    {"--temp-dir", CLI_OPT_TEMP_DIR},
    {"--temp-limit", CLI_OPT_TEMP_LIMIT},
    {"-l", CLI_OPT_LANGUAGE},
    {"--language", CLI_OPT_LANGUAGE},
    {"--operation", CLI_OPT_OPERATION},
    {"-f", CLI_OPT_FILE},
    {"--file", CLI_OPT_FILE},
    {"--format", CLI_OPT_FORMAT},
    {"-o", CLI_OPT_OUTPUT},
    {"--output", CLI_OPT_OUTPUT},
    {"--param", CLI_OPT_PARAM},
    {"--allow-read", CLI_OPT_ALLOW_READ},
    {"--allow-write", CLI_OPT_ALLOW_WRITE},
    {"--template", CLI_OPT_TEMPLATE},
    {"--busy-timeout", CLI_OPT_BUSY},
    {"--accept-log-loss", CLI_OPT_ACCEPT},
    {"--read-only", CLI_OPT_READ_ONLY},
    {"--create", CLI_OPT_CREATE},
    {"--allow-unverified-fs", CLI_OPT_ALLOW_UNVERIFIED_FS},
    {"--must-exist", CLI_OPT_MUST_EXIST},
    {"--image-only", CLI_OPT_IMAGE_ONLY},
    {"--commit-memory", CLI_OPT_COMMIT_MEMORY},
    {"--no-file-access", CLI_OPT_NO_FILES},
    {"--continue-on-error", CLI_OPT_CONTINUE},
    {"--escape-controls", CLI_OPT_ESCAPE},
    {"--read-only-statements", CLI_OPT_RO_STATEMENTS},
    {"--templates-only", CLI_OPT_TEMPLATES_ONLY},
    {"--explain", CLI_OPT_EXPLAIN},
    {"--profile", CLI_OPT_PROFILE},
    {"--no-history", CLI_OPT_NO_HISTORY},
    {"--json-typed", CLI_OPT_JSON_TYPED},
    {"--version", CLI_OPT_VERSION},
    {"--help", CLI_OPT_HELP},
};

/* One option with its value. False, with *message set, when the value is refused. */
static bool cli_option_value(struct cli_options *opts, uint32_t option, const char *value,
                             void (*repeat)(void *ctx, uint32_t kind, const char *value), void *ctx,
                             const char **message)
{
    static const struct cli_name scopes[] = {{"process", CN_LIMIT_PROCESS + 1}, {"engine", CN_LIMIT_ENGINE + 1}};
    uint32_t found = 0, repeat_kind = 0;
    const char *name = nullptr, *param_value = nullptr;
    uint32_t name_len = 0, type = 0;
    switch (option) {
    case CLI_OPT_MEMORY: *message = "a size such as 512m or 4g"; return cli_size_parse(value, &opts->memory);
    case CLI_OPT_TEMP_LIMIT: *message = "a size such as 512m or 4g"; return cli_size_parse(value, &opts->temp_limit);
    case CLI_OPT_SCOPE:
        *message = "process or engine";
        found = cli_lookup(scopes, 2, value);
        opts->scope = found - 1;
        return found != 0;
    case CLI_OPT_THREADS:
        *message = "a thread count from 1 to 64";
        return cli_u32_parse(value, &opts->threads) && opts->threads >= 1 && opts->threads <= 64;
    case CLI_OPT_BUSY:
        *message = "milliseconds";
        if (!cli_u32_parse(value, &opts->busy_timeout_ms)) return false;
        // The API reads 0 as its default wait; 0 here means no wait, and 1 ms is the shortest the API takes.
        if (opts->busy_timeout_ms == 0) opts->busy_timeout_ms = 1;
        return true;
    case CLI_OPT_ACCEPT:
        *message = "the log block a refused open printed";
        opts->open_flags |= CN_OPEN_ACCEPT_LOG_LOSS;
        return cli_u64_parse(value, &opts->accept_log_loss_block);
    case CLI_OPT_LANGUAGE:
        *message = "opencypher, gql, gremlin, sparql or graphql";
        opts->lang = cli_lang_parse(value);
        return opts->lang != 0;
    case CLI_OPT_FORMAT:
        *message = "table, csv, tsv, json or jsonl";
        opts->format = cli_format_parse(value);
        return opts->format != 0;
    case CLI_OPT_TEMP_DIR: opts->temp_dir = value; return true;
    case CLI_OPT_OPERATION: opts->operation = value; return true;
    case CLI_OPT_FILE: opts->file = value; return true;
    case CLI_OPT_OUTPUT: opts->output = value; return true;
    case CLI_OPT_PARAM:
        *message = "name=type:value with type int, float, bool, string, decimal, date, datetime, uuid, json or null";
        if (!cli_param_parse(value, &name, &name_len, &type, &param_value)) return false;
        repeat_kind = CLI_REPEAT_PARAM;
        break;
    case CLI_OPT_ALLOW_READ: repeat_kind = CLI_REPEAT_ALLOW_READ; break;
    case CLI_OPT_ALLOW_WRITE: repeat_kind = CLI_REPEAT_ALLOW_WRITE; break;
    case CLI_OPT_TEMPLATE:
        *message = "NAME=PATH";
        if (strchr(value, '=') == nullptr || value[0] == '=') return false;
        repeat_kind = CLI_REPEAT_TEMPLATE;
        break;
    default: return false;
    }
    if (repeat_kind == CLI_REPEAT_ALLOW_READ || repeat_kind == CLI_REPEAT_ALLOW_WRITE)
        opts->file_access = CN_FS_GRANTED_ONLY;
    if (repeat != nullptr) repeat(ctx, repeat_kind, value);
    return true;
}

static void cli_option_flag(struct cli_options *opts, uint32_t option)
{
    switch (option) {
    case CLI_OPT_READ_ONLY: opts->open_flags |= CN_OPEN_READ_ONLY; break;
    case CLI_OPT_CREATE: opts->open_flags |= CN_OPEN_CREATE; break;
    case CLI_OPT_ALLOW_UNVERIFIED_FS: opts->open_flags |= CN_OPEN_ALLOW_UNVERIFIED_FS; break;
    case CLI_OPT_MUST_EXIST: opts->open_flags |= CN_OPEN_MUST_EXIST; break;
    case CLI_OPT_IMAGE_ONLY: opts->open_flags |= CN_OPEN_IMAGE_ONLY | CN_OPEN_READ_ONLY; break;
    case CLI_OPT_COMMIT_MEMORY: opts->open_flags |= CN_OPEN_COMMIT_ARENA; break;
    case CLI_OPT_NO_FILES: opts->file_access = CN_FS_NONE; break;
    case CLI_OPT_CONTINUE: opts->continue_on_error = true; break;
    case CLI_OPT_ESCAPE: opts->escape_controls = true; break;
    case CLI_OPT_RO_STATEMENTS: opts->conn_restrict |= CN_CONN_READ_ONLY; break;
    case CLI_OPT_TEMPLATES_ONLY: opts->conn_restrict |= CN_CONN_TEMPLATES_ONLY | CN_CONN_READ_ONLY; break;
    case CLI_OPT_EXPLAIN: opts->statement_flags |= CN_EXPLAIN; break;
    case CLI_OPT_PROFILE: opts->statement_flags |= CN_PROFILE; break;
    case CLI_OPT_NO_HISTORY: opts->no_history = true; break;
    case CLI_OPT_JSON_TYPED: opts->json_typed = true; break;
    case CLI_OPT_VERSION: opts->version = true; break;
    default: opts->help = true; break;
    }
}

cn_status cli_args_parse(uint32_t argc, const char *const *argv, struct cli_options *out,
                         void (*repeat)(void *ctx, uint32_t kind, const char *value), void *ctx, const char **message,
                         const char **bad)
{
    *out = (struct cli_options){
        .lang = CN_LANG_OPENCYPHER, .scope = CN_LIMIT_PROCESS, .file_access = CN_FS_ALL, .busy_timeout_ms = 30000};
    *message = nullptr;
    *bad = nullptr;
    bool no_files = false, grants = false;
    uint32_t positional = 0;
    for (uint32_t i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] != '-' || arg[1] == '\0') {
            if (positional == 2) {
                *message = "unexpected argument after DB and STATEMENT";
                *bad = arg;
                return CN_ERR_ARGUMENT;
            }
            if (positional++ == 0)
                out->db = arg;
            else
                out->statement = arg;
            continue;
        }
        uint32_t option = cli_lookup(cli_options_table, sizeof cli_options_table / sizeof cli_options_table[0], arg);
        *bad = arg;
        if (option == 0) {
            *message = "unknown option";
            return CN_ERR_ARGUMENT;
        }
        if (option > CLI_OPT_FLAGS) {
            cli_option_flag(out, option);
            no_files |= option == CLI_OPT_NO_FILES;
            continue;
        }
        if (++i == argc) {
            *message = "the option needs a value";
            return CN_ERR_ARGUMENT;
        }
        grants |= option == CLI_OPT_ALLOW_READ || option == CLI_OPT_ALLOW_WRITE;
        if (!cli_option_value(out, option, argv[i], repeat, ctx, message)) {
            *bad = argv[i];
            return CN_ERR_ARGUMENT;
        }
    }
    *bad = nullptr;
    if (no_files && grants) {
        *message = "--no-file-access with --allow-read or --allow-write";
        return CN_ERR_ARGUMENT;
    }
    if (no_files) out->file_access = CN_FS_NONE;
    if ((out->open_flags & CN_OPEN_CREATE) && (out->open_flags & CN_OPEN_MUST_EXIST)) {
        *message = "--create with --must-exist";
        return CN_ERR_ARGUMENT;
    }
    if (out->db == nullptr && !out->version && !out->help) {
        *message = "no database: constellation [options] DB [STATEMENT]";
        return CN_ERR_ARGUMENT;
    }
    if (out->statement != nullptr && out->file != nullptr) {
        *message = "a STATEMENT argument with --file";
        return CN_ERR_ARGUMENT;
    }
    return CN_OK;
}
