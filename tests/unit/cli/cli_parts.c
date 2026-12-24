#include <string.h>

#include "cli.h"
#include "cn_test.h"

/* Split the text that is fed in pieces of piece bytes and join the statements with '|', keeping a body as the CLI
 * does: only once the statement has text.  Blank lines are trimmed at both ends. */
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
        if (ended || cli_split_pending(&split)) {
            memcpy(current + current_len, text + at, body);
            current_len += body;
        }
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
    // Comments before a statement's text are not part of it, and leave nothing pending.
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "// a;\n/* b; */\nRETURN 1;", "RETURN 1|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "// a\n", ""));
    CN_CHECK(cli_test_split_is(CN_LANG_GQL, "-- a\nSELECT 1 - 2;", "SELECT 1 - 2|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "RETURN 8/2; RETURN 1 /*/; */;", "RETURN 8/2|RETURN 1 /*/; */|"));
    CN_CHECK(cli_test_split_is(CN_LANG_OPENCYPHER, "RETURN 1\n\nRETURN 2", "RETURN 1\n\nRETURN 2$"));
    CN_CHECK(cli_test_split_is(CN_LANG_GQL, "SELECT 1 -- ;\n;", "SELECT 1 -- ;|"));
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
                          "--operation",
                          "ByName",
                          "db.cn",
                          "ASK {}"};
    CN_CHECK(cli_args_parse(sizeof full / sizeof full[0], full, &opts, nullptr, nullptr, &message, &bad) == CN_OK);
    CN_CHECK(opts.memory == 512ull << 20 && opts.scope == CN_LIMIT_ENGINE && opts.threads == 4 &&
             opts.lang == CN_LANG_SPARQL);
    CN_CHECK(opts.format == CLI_FORMAT_CSV && opts.open_flags == (CN_OPEN_READ_ONLY | CN_OPEN_IMAGE_ONLY));
    CN_CHECK(opts.busy_timeout_ms == 250 && opts.json_typed && opts.no_history && opts.statement_flags == CN_EXPLAIN);
    CN_CHECK(opts.conn_restrict == (CN_CONN_READ_ONLY | CN_CONN_TEMPLATES_ONLY));
    CN_CHECK(strcmp(opts.operation, "ByName") == 0);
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
        {{"c", "-l", "cypher", "db"}, 4, "opencypher, gql, gremlin, sparql or graphql", "cypher"},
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
    CN_CHECK(cli_param_parse("id=uuid:00010203-0405-0607-0809-0a0b0c0d0e0f", &name, &name_len, &type, &value) &&
             type == CN_TYPE_UUID);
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

static cn_status cli_test_flush(void *ctx, const uint8_t *bytes, uint32_t n)
{
    if (ctx != nullptr) return CN_ERR_IO;
    memcpy(cli_test_sink + cli_test_sink_len, bytes, n);
    cli_test_sink_len += n;
    return CN_OK;
}

/* The bytes of a value, read through cli_out_piece in reads of at most step bytes. */
struct cli_test_src {
    const uint8_t *text;
    uint64_t n;
    uint32_t step;
};

static cn_status cli_test_read(void *ctx, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct cli_test_src *src = ctx;
    uint64_t left = src->n - offset;
    uint32_t take = left < src->step ? (uint32_t)left : src->step;
    if (take > cap) take = cap;
    memcpy(dst, src->text + offset, take);
    *n = take;
    return CN_OK;
}

static bool cli_test_escape; /* the pieces are written as under --escape-controls */

/* The piece written in mode, with cut and hex, read in reads of every size and written 3 bytes per flush. Every split
 * gives the same text. */
static bool cli_test_piece_is(uint32_t mode, bool hex, uint32_t cut, const char *text, uint64_t n, const char *expected)
{
    for (uint32_t step = 1; step <= n + 1; step++) {
        uint8_t buf[64];
        uint8_t stage[3];
        struct cli_out out = {.buf = stage, .cap = sizeof stage, .flush = cli_test_flush};
        struct cli_test_src src = {.text = (const uint8_t *)text, .n = n, .step = step};
        struct cli_piece piece = {
            .read = cli_test_read, .ctx = &src, .hex = hex, .escape = cli_test_escape, .mode = mode, .cut = cut};
        cli_test_sink_len = 0;
        cn_status status = cli_out_piece(&out, &piece, buf, sizeof buf);
        cli_out_flush(&out);
        cli_test_sink[cli_test_sink_len] = 0;
        if (status != CN_OK || strcmp((const char *)cli_test_sink, expected) != 0) {
            printf("  step %u: [%s] expected [%s]\n", step, cli_test_sink, expected);
            return false;
        }
    }
    return true;
}

CN_TEST(u_cli_output_text)
{
    // NOLINTBEGIN(misc-misleading-bidirectional): the inputs hold the controls the escapes must show
    CN_CHECK(cli_test_piece_is(CLI_OUT_TERMINAL, false, 0, "a\x1b]52;c;x\x07z", 11, "a\\u{1B}]52;c;x\\u{07}z"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_TERMINAL, false, 0,
                               "\xc2\x9b"
                               "1m\x7f\n",
                               6, "\\u{9B}1m\\u{7F}\\u{0A}"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_TERMINAL, false, 0,
                               "\xe2\x80\xae"
                               "abc\xe2\x81\xa6\xef\xbb\xbf",
                               12, "\\u{202E}abc\\u{2066}\\u{FEFF}"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_TERMINAL, false, 0,
                               "\xff\xc0\x80\xed\xa0\x80"
                               "caf\xc3\xa9",
                               11, "\\x{FF}\\x{C0}\\x{80}\\x{ED}\\x{A0}\\x{80}caf\xc3\xa9"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_TERMINAL, false, 0, "nul\0x", 5, "nul\\u{00}x"));
    // NOLINTEND(misc-misleading-bidirectional)
    CN_CHECK(cli_test_piece_is(CLI_OUT_RAW, false, 0, "a\x1b\xe2\x80\xae", 5, "a\x1b\xe2\x80\xae"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_CSV, false, 0, "plain", 5, "plain"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_CSV, false, 0, "a,\"b\"\n", 6, "\"a,\"\"b\"\"\n\""));
    CN_CHECK(cli_test_piece_is(CLI_OUT_CSV, false, 0, "", 0, "\"\""));
    CN_CHECK(cli_test_piece_is(CLI_OUT_CSV, false, 0, "a,b", 3, "\"a,b\""));
    CN_CHECK(cli_test_piece_is(CLI_OUT_TSV, false, 0, "a,b\tc", 5, "\"a,b\tc\""));
    CN_CHECK(cli_test_piece_is(CLI_OUT_TSV, false, 0, "a,b", 3, "a,b"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_JSON, false, 0, "q\"\\\n\x01\xe2\x80\xae\xff", 9,
                               "\"q\\\"\\\\\\n\\u0001\xe2\x80\xae\\uFFFD\""));
    CN_CHECK(cli_test_piece_is(CLI_OUT_JSON, false, 0, "", 0, "\"\""));
    // Under --escape-controls the escapes come first and the format then encodes them; JSON text keeps JSON's escapes.
    // NOLINTBEGIN(misc-misleading-bidirectional): as above
    cli_test_escape = true;
    CN_CHECK(cli_test_piece_is(CLI_OUT_CSV, false, 0,
                               "a\x1b"
                               "b",
                               3, "a\\u{1B}b"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_CSV, false, 0, "x\ny", 3, "\"x\\u{0A}y\""));
    CN_CHECK(cli_test_piece_is(CLI_OUT_JSON, false, 0, "\x1b\xe2\x80\xae", 4, "\"\\\\u{1B}\\\\u{202E}\""));
    CN_CHECK(cli_test_piece_is(CLI_OUT_JSON_TEXT, false, 0, "[\"\xe2\x80\xae\xff\"]", 8, "[\"\\u202e\\ufffd\"]"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_JSON_TEXT, false, 0, "[1]", 3, "[1]"));
    cli_test_escape = false;
    CN_CHECK(cli_test_piece_is(CLI_OUT_JSON_TEXT, false, 0, "[\"\xe2\x80\xae\"]", 7, "[\"\xe2\x80\xae\"]"));
    // NOLINTEND(misc-misleading-bidirectional)
    // Bytes are written as hex digits; the quotes and the CSV rule apply to the digits.
    const uint8_t bytes[] = {0x00, 0xff, 0x41};
    CN_CHECK(cli_test_piece_is(CLI_OUT_RAW, true, 0, (const char *)bytes, 3, "00ff41"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_JSON, true, 0, (const char *)bytes, 3, "\"00ff41\""));
    CN_CHECK(cli_test_piece_is(CLI_OUT_CSV, true, 0, "", 0, "\"\""));
    // A table cell shows its first characters. A character is a UTF-8 sequence or one ill-formed byte.
    CN_CHECK(cli_test_piece_is(CLI_OUT_RAW, false, 3, "abcdef", 6, "abc"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_TERMINAL, false, 2,
                               "\xc3\xa9\xff"
                               "z",
                               5, "\xc3\xa9\\x{FF}"));
    CN_CHECK(cli_test_piece_is(CLI_OUT_RAW, true, 4, (const char *)bytes, 3, "00ff"));

    uint8_t buf[64];
    struct cli_test_src six = {.text = (const uint8_t *)"abcdef", .n = 6, .step = 2};
    struct cli_piece cut = {.read = cli_test_read, .ctx = &six, .mode = CLI_OUT_RAW, .cut = 3};
    uint8_t stage[64];
    struct cli_out out = {.buf = stage, .cap = sizeof stage, .flush = cli_test_flush};
    cli_test_sink_len = 0;
    CN_CHECK(cli_out_piece(&out, &cut, buf, sizeof buf) == CN_OK && cut.cut_made && cut.total == 6);
    struct cli_test_src short_src = {.text = (const uint8_t *)"abc", .n = 3, .step = 3};
    struct cli_piece whole = {.read = cli_test_read, .ctx = &short_src, .mode = CLI_OUT_RAW, .cut = 3};
    CN_CHECK(cli_out_piece(&out, &whole, buf, sizeof buf) == CN_OK && !whole.cut_made && whole.total == 3);
    CN_CHECK(cli_out_piece(&out, &whole, buf, 16) == CN_ERR_ARGUMENT);

    // A failed flush is sticky: nothing reaches the sink afterwards.
    uint8_t small[4];
    struct cli_out failing = {.buf = small, .cap = sizeof small, .flush = cli_test_flush};
    cli_test_sink_len = 0;
    failing.ctx = &failing;
    cli_out_bytes(&failing, "abcdef", 6);
    CN_CHECK(failing.status == CN_ERR_IO);
    failing.ctx = nullptr;
    cli_out_bytes(&failing, "abcdef", 6);
    CN_CHECK(cli_out_flush(&failing) == CN_ERR_IO && cli_test_sink_len == 0);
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
    CN_CHECK(cli_test_dot(".operation ByName", CLI_DOT_OPERATION, "operation", "ByName"));
    CN_CHECK(cli_test_dot(".templates", CLI_DOT_TEMPLATES, "templates", ""));
    CN_CHECK(cli_test_dot(".", CLI_DOT_UNKNOWN, "", ""));
}
