#include <string.h>

#include "cli.h"
#include "cn_test.h"

/* Splits text fed in pieces of piece bytes and joins the statements with '|', blanks trimmed at both ends. */
static void cli_test_split(uint32_t lang, const char *text, uint64_t piece, char *joined)
{
    struct cli_split split;
    cli_split_init(&split, lang);
    char current[256];
    uint64_t current_len = 0, joined_len = 0, len = strlen(text);
    for (uint64_t at = 0; at < len;) {
        uint64_t n = len - at < piece ? len - at : piece;
        uint64_t body = 0, used = 0;
        bool ended = cli_split_scan(&split, (const uint8_t *)text + at, n, &body, &used);
        memcpy(current + current_len, text + at, body);
        current_len += body;
        at += used;
        if (!ended) continue;
        uint64_t start = 0, end = current_len;
        while (start < end && strchr(" \t\r\n", current[start]) != nullptr) start++;
        while (end > start && strchr(" \t\r\n", current[end - 1]) != nullptr) end--;
        memcpy(joined + joined_len, current + start, end - start);
        joined_len += end - start;
        joined[joined_len++] = '|';
        current_len = 0;
    }
    if (cli_split_pending(&split)) {
        uint64_t start = 0;
        uint64_t end = current_len;
        while (start < end && strchr(" \t\r\n", current[start]) != nullptr) start++;
        while (end > start && strchr(" \t\r\n", current[end - 1]) != nullptr) end--;
        memcpy(joined + joined_len, current + start, end - start);
        joined_len += end - start;
        joined[joined_len++] = '$';
    }
    joined[joined_len] = '\0';
}

static bool cli_test_split_is(uint32_t lang, const char *text, const char *expected)
{
    char joined[512];
    for (uint64_t piece = 1; piece <= strlen(text); piece++) {
        cli_test_split(lang, text, piece, joined);
        if (strcmp(joined, expected) != 0) {
            printf("  piece %llu: [%s] expected [%s]\n", (unsigned long long)piece, joined, expected);
            return false;
        }
    }
    return true;
}

CN_TEST(u_cli_statement_end)
{
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "RETURN 1; RETURN 2;", "RETURN 1|RETURN 2|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "RETURN ';' AS a; RETURN \"x;\\\";\";",
                               "RETURN ';' AS a|RETURN \"x;\\\";\"|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "MATCH (`a;b`) // c;\nRETURN 1 /* ; */;",
                               "MATCH (`a;b`) // c;\nRETURN 1 /* ; */|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "RETURN 'it''s;';", "RETURN 'it''s;'|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "RETURN 8/2; RETURN 1 /*/; */;", "RETURN 8/2|RETURN 1 /*/; */|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "RETURN 1\n\nRETURN 2", "RETURN 1\n\nRETURN 2$"));
    CN_CHECK(cli_test_split_is(CN_LANG_SQLPGQ, "SELECT 1 -- ;\n;", "SELECT 1 -- ;|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "RETURN 1 -- ;\n;", "RETURN 1 --||"));
    CN_CHECK(cli_test_split_is(CN_LANG_GREMLIN, "g.V().count();\ng.E()\n\n\n\ng.V()", "g.V().count();\ng.E()|g.V()$"));
    CN_CHECK(cli_test_split_is(CN_LANG_GRAPHQL, "{ a(x: \"\"\"\n\n\"\"\") }\r\n\r\n", "{ a(x: \"\"\"\n\n\"\"\") }|"));
    CN_CHECK(cli_test_split_is(CN_LANG_GREMLIN, "\n\n  \n", ""));
}

CN_TEST(u_cli_sparql_split)
{
    // ';' separates the operations of one update request, which runs as one transaction.
    CN_CHECK(cli_test_split_is(CN_LANG_SPARQL, "INSERT DATA { <a> <b> 1 } ;\nDELETE DATA { <a> <b> 2 }\n\nASK {}\n",
                               "INSERT DATA { <a> <b> 1 } ;\nDELETE DATA { <a> <b> 2 }|ASK {}$"));
    CN_CHECK(cli_test_split_is(CN_LANG_SPARQL, "SELECT * { ?s ?p \"\"\"a\n\n;b\"\"\" }\n \t\nASK {}\n\n",
                               "SELECT * { ?s ?p \"\"\"a\n\n;b\"\"\" }|ASK {}|"));
    CN_CHECK(
        cli_test_split_is(CN_LANG_SPARQL, "ASK { ?s ?p '''x\\'''\n\ny''' }\n\n", "ASK { ?s ?p '''x\\'''\n\ny''' }|"));
}

CN_TEST(u_cli_options)
{
    struct cli_options opts;
    const char *message = nullptr, *bad = nullptr;
    const char *full[] = {"constellation",
                          "-m",
                          "512m",
                          "--memory-scope",
                          "engine",
                          "-t",
                          "4",
                          "-l",
                          "sparql",
                          "--format",
                          "csv",
                          "--read-only",
                          "--image-only",
                          "--busy-timeout",
                          "250",
                          "--json-typed",
                          "--no-history",
                          "--explain",
                          "--templates-only",
                          "db.cn",
                          "ASK {}"};
    CN_CHECK(cli_args_parse(sizeof full / sizeof full[0], full, &opts, nullptr, nullptr, &message, &bad) == CN_OK);
    CN_CHECK(opts.memory == 512ull << 20 && opts.scope == CN_LIMIT_ENGINE && opts.threads == 4 &&
             opts.lang == CN_LANG_SPARQL);
    CN_CHECK(opts.format == CLI_FORMAT_CSV && opts.open_flags == (CN_OPEN_READ_ONLY | CN_OPEN_IMAGE_ONLY));
    CN_CHECK(opts.busy_timeout_ms == 250 && opts.json_typed && opts.no_history && opts.statement_flags == CN_EXPLAIN);
    CN_CHECK(opts.conn_restrict == (CN_CONN_READ_ONLY | CN_CONN_TEMPLATES_ONLY));
    CN_CHECK(strcmp(opts.db, "db.cn") == 0 && strcmp(opts.statement, "ASK {}") == 0);

    const char *defaults[] = {"constellation", "db"};
    CN_CHECK(cli_args_parse(2, defaults, &opts, nullptr, nullptr, &message, &bad) == CN_OK);
    CN_CHECK(opts.scope == CN_LIMIT_PROCESS && opts.file_access == CN_FS_ALL && opts.busy_timeout_ms == 30000);
    CN_CHECK(opts.lang == CN_LANG_OPENCYPHER && opts.format == 0 && opts.memory == 0);

    const char *repair[] = {"constellation", "--accept-log-loss", "18446744073709551615", "db"};
    CN_CHECK(cli_args_parse(4, repair, &opts, nullptr, nullptr, &message, &bad) == CN_OK);
    CN_CHECK(opts.open_flags == CN_OPEN_ACCEPT_LOG_LOSS && opts.accept_log_loss_block == UINT64_MAX);

    struct {
        const char *args[4];
        uint32_t n;
        const char *message;
        const char *bad;
    } refused[] = {
        {{"c", "--memory", "0"}, 3, "a size such as 512m or 4g", "0"},
        {{"c", "-m", "16x"}, 3, "a size such as 512m or 4g", "16x"},
        {{"c", "-t", "65", "db"}, 4, "a thread count from 1 to 64", "65"},
        {{"c", "--bogus", "db"}, 3, "unknown option", "--bogus"},
        {{"c", "db", "-m"}, 3, "the option needs a value", "-m"},
        {{"c", "-l", "cypher", "db"}, 4, "opencypher, gql, sqlpgq, gremlin, sparql or graphql", "cypher"},
        {{"c", "--accept-log-loss", "-1", "db"}, 4, "the log block a refused open printed", "-1"},
        {{"c", "--create", "--must-exist", "db"}, 4, "--create with --must-exist", nullptr},
        {{"c", "a", "b", "c"}, 4, "unexpected argument after DB and STATEMENT", "c"},
        {{"c"}, 1, "no database: constellation [options] DB [STATEMENT]", nullptr},
        {{"c", "--no-file-access", "--allow-read", "x"},
         4,
         "--no-file-access with --allow-read or --allow-write",
         nullptr},
    };
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        CN_CHECK(cli_args_parse(refused[i].n, refused[i].args, &opts, nullptr, nullptr, &message, &bad) ==
                 CN_ERR_ARGUMENT);
        CN_CHECK(strcmp(message, refused[i].message) == 0);
        CN_CHECK(refused[i].bad == nullptr ? bad == nullptr : strcmp(bad, refused[i].bad) == 0);
    }

    uint64_t size = 0;
    CN_CHECK(cli_size_parse("16777215t", &size) && size == ((1ull << 24) - 1) << 40);
    CN_CHECK(!cli_size_parse("16777216t", &size) && size == 0);
    CN_CHECK(!cli_size_parse("18446744073709551616", &size));
    CN_CHECK(cli_size_parse("18446744073709551615", &size) && size == UINT64_MAX);
    CN_CHECK(cli_size_parse("3K", &size) && size == 3072 && !cli_size_parse("3kb", &size) &&
             !cli_size_parse("", &size));
}

static void cli_test_collect(void *ctx, uint32_t kind, const char *value)
{
    char *log = ctx;
    size_t len = strlen(log);
    snprintf(log + len, 256 - len, "%c%s;", '0' + (int)kind, value);
}

CN_TEST(u_cli_param_parse)
{
    const char *name = nullptr, *value = nullptr;
    uint32_t name_len = 0, type = 0;
    CN_CHECK(cli_param_parse("when=datetime:2024-01-01T00:00:00Z", &name, &name_len, &type, &value));
    CN_CHECK(name_len == 4 && type == CN_TYPE_DATETIME && strcmp(value, "2024-01-01T00:00:00Z") == 0);
    CN_CHECK(cli_param_parse("s=string:a=b:c", &name, &name_len, &type, &value) && strcmp(value, "a=b:c") == 0);
    CN_CHECK(cli_param_parse("j=json:{\"a\":[1]}", &name, &name_len, &type, &value) && type == CN_TYPE_JSON);
    CN_CHECK(cli_param_parse("n=null:", &name, &name_len, &type, &value) && type == CN_TYPE_NULL);
    CN_CHECK(!cli_param_parse("n=null:x", &name, &name_len, &type, &value));
    CN_CHECK(!cli_param_parse("=int:1", &name, &name_len, &type, &value));
    CN_CHECK(!cli_param_parse("x=integer:1", &name, &name_len, &type, &value) && type == 0 && value == nullptr);
    CN_CHECK(!cli_param_parse("x=int", &name, &name_len, &type, &value));
    CN_CHECK(!cli_param_parse("x=averyveryverylongtype:1", &name, &name_len, &type, &value));

    char log[256] = "";
    struct cli_options opts;
    const char *message = nullptr, *bad = nullptr;
    const char *args[] = {"c",          "--param",    "a=int:1", "--allow-read", "R",
                          "--template", "t=q.cypher", "--param", "b=bool:true",  "db"};
    CN_CHECK(cli_args_parse(10, args, &opts, cli_test_collect, log, &message, &bad) == CN_OK);
    CN_CHECK(strcmp(log, "1a=int:1;2R;4t=q.cypher;1b=bool:true;") == 0 && opts.file_access == CN_FS_GRANTED_ONLY);
    const char *bad_param[] = {"c", "--param", "a=word:1", "db"};
    CN_CHECK(cli_args_parse(4, bad_param, &opts, nullptr, nullptr, &message, &bad) == CN_ERR_ARGUMENT);
    CN_CHECK(strcmp(bad, "a=word:1") == 0);
}

static uint8_t cli_test_sink[1024];
static uint32_t cli_test_sink_len;

// cppcheck-suppress constParameterCallback ; the type of cli_out.flush
static cn_status cli_test_flush(void *ctx, const uint8_t *bytes, uint32_t n)
{
    if (ctx != nullptr) return CN_ERR_IO;
    memcpy(cli_test_sink + cli_test_sink_len, bytes, n);
    cli_test_sink_len += n;
    return CN_OK;
}

static bool cli_test_text_is(void (*write)(struct cli_out *, const uint8_t *, uint64_t), const char *text, uint64_t n,
                             const char *expected)
{
    uint8_t buf[3]; // tiny, so every escape crosses a flush
    struct cli_out out = {.buf = buf, .cap = sizeof buf, .flush = cli_test_flush};
    cli_test_sink_len = 0;
    write(&out, (const uint8_t *)text, n);
    cli_out_flush(&out);
    cli_test_sink[cli_test_sink_len] = 0;
    if (strcmp((const char *)cli_test_sink, expected) == 0) return true;
    printf("  got [%s] expected [%s]\n", cli_test_sink, expected);
    return false;
}

static void cli_test_csv(struct cli_out *out, const uint8_t *text, uint64_t n)
{
    cli_out_csv(out, text, n, ',', false);
}

CN_TEST(u_cli_output_text)
{
    CN_CHECK(cli_test_text_is(cli_out_terminal, "a\x1b]52;c;x\x07z", 11, "a\\u{1B}]52;c;x\\u{07}z"));
    CN_CHECK(cli_test_text_is(cli_out_terminal,
                              "\xc2\x9b"
                              "1m\x7f\n",
                              6, "\\u{9B}1m\\u{7F}\\u{0A}"));
    // NOLINTBEGIN(misc-misleading-bidirectional): the inputs hold the controls the escapes must show
    CN_CHECK(cli_test_text_is(cli_out_terminal,
                              "\xe2\x80\xae"
                              "abc\xe2\x81\xa6\xef\xbb\xbf",
                              12, "\\u{202E}abc\\u{2066}\\u{FEFF}"));
    CN_CHECK(cli_test_text_is(cli_out_terminal,
                              "\xff\xc0\x80\xed\xa0\x80"
                              "caf\xc3\xa9",
                              11, "\\x{FF}\\x{C0}\\x{80}\\x{ED}\\x{A0}\\x{80}caf\xc3\xa9"));
    CN_CHECK(cli_test_text_is(cli_out_terminal, "nul\0x", 5, "nul\\u{00}x"));
    CN_CHECK(cli_test_text_is(cli_test_csv, "plain", 5, "plain"));
    CN_CHECK(cli_test_text_is(cli_test_csv, "a,\"b\"\n", 6, "\"a,\"\"b\"\"\n\""));
    CN_CHECK(cli_test_text_is(cli_test_csv, "", 0, "\"\""));
    CN_CHECK(cli_test_text_is(cli_out_json_string, "q\"\\\n\x01\xe2\x80\xae\xff", 9,
                              "\"q\\\"\\\\\\n\\u0001\xe2\x80\xae\\uFFFD\""));
    // NOLINTEND(misc-misleading-bidirectional)

    uint8_t buf[4];
    struct cli_out out = {.buf = buf, .cap = sizeof buf, .flush = cli_test_flush};
    cli_test_sink_len = 0;
    cli_out_csv(&out, nullptr, 0, '\t', true);
    CN_CHECK(cli_out_flush(&out) == CN_OK && cli_test_sink_len == 0);
    // A failed flush is sticky: nothing reaches the sink afterwards.
    out.ctx = &out;
    cli_out_bytes(&out, "abcdef", 6);
    CN_CHECK(out.status == CN_ERR_IO);
    out.ctx = nullptr;
    cli_out_bytes(&out, "abcdef", 6);
    CN_CHECK(cli_out_flush(&out) == CN_ERR_IO && cli_test_sink_len == 0);
}

static bool cli_test_dot(const char *text, uint32_t kind, const char *word, const char *arg)
{
    char line[64];
    struct cli_dot dot;
    strcpy(line, text);
    cli_dot_parse(line, &dot);
    return dot.kind == kind && strcmp(dot.word, word) == 0 && strcmp(dot.arg, arg) == 0;
}

CN_TEST(u_cli_dot_parse)
{
    CN_CHECK(cli_test_dot("  .param a=int:1  ", CLI_DOT_PARAM, "param", "a=int:1"));
    CN_CHECK(cli_test_dot(".run", CLI_DOT_RUN, "run", ""));
    CN_CHECK(cli_test_dot(".read   my file.cy   ", CLI_DOT_READ, "read", "my file.cy"));
    CN_CHECK(cli_test_dot(".quit   ", CLI_DOT_QUIT, "quit", ""));
    CN_CHECK(cli_test_dot(".format   csv", CLI_DOT_FORMAT, "format", "csv"));
    CN_CHECK(cli_test_dot(".RUN x", CLI_DOT_UNKNOWN, "RUN", "x"));
    CN_CHECK(cli_test_dot("..x", CLI_DOT_UNKNOWN, ".x", ""));
    CN_CHECK(cli_test_dot(".templates", CLI_DOT_TEMPLATES, "templates", ""));
    CN_CHECK(cli_test_dot(".", CLI_DOT_UNKNOWN, "", ""));
}
