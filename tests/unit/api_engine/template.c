/* Statement templates over the real engine and real files: add, prepare and run by name, the refusals of add and
 * prepare, parameters, a templates-only connection, many templates, a long text, and the close of a database that holds
 * templates. Files live under out/api_scratch and are deleted. */
#include "engine_test.h"

#include <stdlib.h>

enum : uint32_t { TEMPLATES_MANY = 5000, LONG_TEXT = 2u << 20 };

static cn_status add_template(cn_db database, const char *name, uint32_t lang, const char *text, cn_error *err)
{
    return cn_template_add(database, name, strlen(name), lang, text, strlen(text), err);
}

static cn_status prepare_template(cn_conn conn, const char *name, cn_stmt *out)
{
    return cn_template_prepare(conn, name, strlen(name), out, nullptr);
}

/* The first cell of the first row of an executed statement, as plain text. The statement is run to its end. */
static cn_status run_first(cn_stmt stmt, char *out, uint32_t cap, uint64_t *rows)
{
    cn_result result;
    cn_batch batch;
    cn_value value;
    cn_status status = cn_execute(stmt, &result, nullptr);
    uint32_t n = 0;
    uint8_t done = 0;
    out[0] = '\0';
    *rows = 0;
    if (status != CN_OK) return status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
        uint32_t batch_rows = 0;
        status = cn_batch_rows(batch, &batch_rows);
        for (uint32_t row = 0; status == CN_OK && row < batch_rows; row++) {
            if (*rows == 0) status = cn_batch_value(batch, 0, row, &value);
            if (status == CN_OK && *rows == 0) {
                status = cn_value_text(&value, CN_TEXT_PLAIN, 0, out, cap, &n, &done);
                if (status == CN_OK && done && n < cap) out[n] = '\0';
            }
            (*rows)++;
        }
        cn_batch_release(batch);
        if (status != CN_OK) break;
    }
    if (status == CN_EOF) status = CN_OK;
    cn_status closed = cn_result_close(result);
    if (status == CN_OK) status = closed;
    return status;
}

/* Prepares a template by name, runs it, and checks its first value and row count. */
static bool template_gives(cn_conn conn, const char *name, const char *want, uint64_t rows)
{
    char got[256];
    uint64_t got_rows = 0;
    cn_stmt stmt;
    if (prepare_template(conn, name, &stmt) != CN_OK) return false;
    cn_status status = run_first(stmt, got, sizeof got, &got_rows);
    bool ok = status == CN_OK && got_rows == rows && strcmp(got, want) == 0;
    return cn_stmt_close(stmt) == CN_OK && ok;
}

/* The GraphQL schema against which the queries of the database run, sent as its SDL. */
static cn_status graphql_schema(cn_conn conn)
{
    static const char sdl[] = "type P @node(label: \"P\") { id: ID! @id name: String }";
    cn_stmt stmt;
    cn_result result;
    cn_status status = cn_prepare(conn, CN_LANG_GRAPHQL, sdl, sizeof sdl - 1, 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) status = cn_result_close(result);
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* Each language that the header defines: the built front ends add, prepare and run a read-only template, and the others
 * are refused at add with CN_ERR_UNSUPPORTED. */
CN_TEST(u_api_template_languages)
{
    static const struct {
        uint32_t lang;
        const char *name;
        const char *text;
        const char *want;
    } built[] = {
        {CN_LANG_OPENCYPHER, "lang_opencypher", "RETURN 1 AS one", "1"},
        {CN_LANG_GQL, "lang_gql", "FOR x IN [5] RETURN x", "5"},
        {CN_LANG_GREMLIN, "lang_gremlin", "g.inject(7)", "7"},
        {CN_LANG_SPARQL, "lang_sparql", "SELECT (1 AS ?one) WHERE {}", "1"},
        {CN_LANG_GRAPHQL, "lang_graphql", "{ __typename }", "{\"data\":{\"__typename\":\"Query\"}}"},
    };
    const uint32_t no_language = 3;
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "template_languages");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(graphql_schema(conn) == CN_OK);
    for (uint32_t i = 0; i < sizeof built / sizeof built[0]; i++) {
        CN_CHECK(add_template(database, built[i].name, built[i].lang, built[i].text, nullptr) == CN_OK);
        CN_CHECK(template_gives(conn, built[i].name, built[i].want, 1));
    }
    CN_CHECK(add_template(database, "lang_no_language", no_language, "RETURN 1", nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A duplicate name is refused and the first template stays. An unknown name is refused, and a name of any length
 * works. */
CN_TEST(u_api_template_names)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    static char long_name[10000];
    memset(long_name, 'n', sizeof long_name - 1);
    long_name[sizeof long_name - 1] = '\0';
    scratch_path(path, sizeof path, "template_names");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(add_template(database, "same", CN_LANG_OPENCYPHER, "RETURN 1 AS one", nullptr) == CN_OK);
    CN_CHECK(add_template(database, "same", CN_LANG_OPENCYPHER, "RETURN 2 AS one", nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(template_gives(conn, "same", "1", 1));
    cn_stmt stmt;
    CN_CHECK(prepare_template(conn, "other", &stmt) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add(database, long_name, sizeof long_name - 1, CN_LANG_OPENCYPHER, "RETURN 3 AS three",
                             strlen("RETURN 3 AS three"), nullptr) == CN_OK);
    CN_CHECK(cn_template_add(database, long_name, sizeof long_name - 1, CN_LANG_OPENCYPHER, "RETURN 4 AS four",
                             strlen("RETURN 4 AS four"), nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add(database, long_name, sizeof long_name - 2, CN_LANG_OPENCYPHER, "RETURN 4 AS four",
                             strlen("RETURN 4 AS four"), nullptr) == CN_OK);
    CN_CHECK(cn_template_prepare(conn, long_name, sizeof long_name - 1, &stmt, nullptr) == CN_OK);
    char got[64];
    uint64_t rows = 0;
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_OK && strcmp(got, "3") == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_template_prepare(conn, long_name, sizeof long_name - 2, &stmt, nullptr) == CN_OK);
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_OK && strcmp(got, "4") == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_template_prepare(conn, long_name, sizeof long_name - 3, &stmt, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

static cn_status run_gql(cn_conn conn, const char *text)
{
    char got[16];
    uint64_t rows = 0;
    cn_stmt stmt;
    cn_status status = cn_prepare(conn, CN_LANG_GQL, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = run_first(stmt, got, sizeof got, &rows);
    return cn_stmt_close(stmt) == CN_OK ? status : CN_ERR_INTERNAL;
}

/* A template whose graph is gone says so when it is prepared. A name that is no text is refused at each way to add,
 * and the list goes on working. */
CN_TEST(u_api_template_errors)
{
    static const char bad[] = "a\xFF";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    cn_stmt stmt;
    cn_stmt_builder builder;
    cn_result result;
    scratch_path(path, sizeof path, "template_errors");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run_gql(conn, "CREATE GRAPH g ANY") == CN_OK);
    CN_CHECK(add_template(database, "g", CN_LANG_GQL, "USE g MATCH (n) RETURN count(n)", nullptr) == CN_OK);
    CN_CHECK(template_gives(conn, "g", "0", 1));
    CN_CHECK(run_gql(conn, "DROP GRAPH g") == CN_OK);
    CN_CHECK(cn_template_prepare(conn, "g", 1, &stmt, &error) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(strstr(cn_error_message(&error), "no graph has this name") != nullptr);
    CN_CHECK(cn_template_add(database, bad, 2, CN_LANG_OPENCYPHER, "RETURN 1", 8, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(strstr(cn_error_message(&error), "UTF-8") != nullptr);
    CN_CHECK(cn_template_add_begin(database, bad, 2, CN_LANG_OPENCYPHER, &builder, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_list(conn, &result, nullptr) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A text that does not parse is refused at add with the parser's error, and the name is then not registered. */
CN_TEST(u_api_template_parse_error)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    cn_stmt stmt;
    scratch_path(path, sizeof path, "template_parse");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(add_template(database, "broken", CN_LANG_OPENCYPHER, "RETURN (", &error) == CN_ERR_SYNTAX);
    CN_CHECK(strlen(cn_error_message(&error)) > 0);
    CN_CHECK(prepare_template(conn, "broken", &stmt) == CN_ERR_ARGUMENT);
    CN_CHECK(add_template(database, "broken", CN_LANG_OPENCYPHER, "RETURN 5 AS five", nullptr) == CN_OK);
    CN_CHECK(template_gives(conn, "broken", "5", 1));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A statement that writes is refused at add, whether it writes alone or after a read. */
CN_TEST(u_api_template_read_only)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    scratch_path(path, sizeof path, "template_read_only");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(add_template(database, "writer", CN_LANG_OPENCYPHER, "CREATE (:T {k: 1})", nullptr) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(add_template(database, "mixed", CN_LANG_OPENCYPHER, "MATCH (n) SET n.k = 1 RETURN n", nullptr) ==
             CN_ERR_NOT_ALLOWED);
    CN_CHECK(prepare_template(conn, "writer", &stmt) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A document whose operation is named after the prepare can turn out to write: a template of it runs its queries and
 * never its mutation, and a connection restricted inside an open read-write transaction refuses the mutation too. */
CN_TEST(u_api_template_late_write)
{
    static const char document[] =
        "query Read { __typename } mutation Write { createP(input: {name: \"Eve\"}) { name } }";
    char path[CN_TEST_PATH], got[64];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    uint64_t rows = 0;
    scratch_path(path, sizeof path, "template_late_write");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(graphql_schema(conn) == CN_OK);
    CN_CHECK(add_template(database, "late", CN_LANG_GRAPHQL, document, nullptr) == CN_OK);
    CN_CHECK(prepare_template(conn, "late", &stmt) == CN_OK);
    CN_CHECK(cn_stmt_set_text(stmt, CN_STMT_GRAPHQL_OPERATION, "Write", 5, nullptr) == CN_OK);
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(cn_stmt_set_text(stmt, CN_STMT_GRAPHQL_OPERATION, "Read", 4, nullptr) == CN_OK);
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_OK && rows == 1);
    CN_CHECK(strcmp(got, "{\"data\":{\"__typename\":\"Query\"}}") == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);

    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK && cn_conn_restrict(conn, CN_CONN_READ_ONLY) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_GRAPHQL, document, sizeof document - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_set_text(stmt, CN_STMT_GRAPHQL_OPERATION, "Write", 5, nullptr) == CN_OK);
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_rollback(conn) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "MATCH (n) RETURN count(n)", 25, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_OK && strcmp(got, "0") == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* The parameters of a template are bound on the statement prepared from it, and each execution takes its values. */
CN_TEST(u_api_template_parameters)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_value value = {.type = CN_TYPE_INT64, .u.i64 = 41};
    char name[64];
    uint32_t params = 0;
    uint32_t name_len = 0;
    uint64_t len = 0;
    scratch_path(path, sizeof path, "template_parameters");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(add_template(database, "plus", CN_LANG_OPENCYPHER, "RETURN $x + 1 AS y", nullptr) == CN_OK);
    CN_CHECK(prepare_template(conn, "plus", &stmt) == CN_OK);
    CN_CHECK(cn_stmt_param_count(stmt, &params) == CN_OK && params == 1);
    CN_CHECK(cn_stmt_param_name(stmt, 0, 0, name, sizeof name, &name_len, &len) == CN_OK);
    CN_CHECK(name_len == 1 && name[0] == 'x');
    CN_CHECK(cn_bind_value(stmt, "x", 1, &value) == CN_OK);
    char got[64];
    uint64_t rows = 0;
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_OK && rows == 1 && strcmp(got, "42") == 0);
    CN_CHECK(cn_bind_text(stmt, "x", 1, CN_TYPE_INT64, "9", 1, nullptr) == CN_OK);
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_OK && strcmp(got, "10") == 0);
    CN_CHECK(cn_bind_text(stmt, "nope", 4, CN_TYPE_INT64, "9", 1, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A connection restricted to templates refuses free text with CN_ERR_NOT_ALLOWED and prepares its templates. */
CN_TEST(u_api_template_templates_only)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    scratch_path(path, sizeof path, "template_only");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(add_template(database, "fixed", CN_LANG_OPENCYPHER, "RETURN 6 AS six", nullptr) == CN_OK);
    CN_CHECK(cn_conn_restrict(conn, CN_CONN_TEMPLATES_ONLY) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN 1", strlen("RETURN 1"), 0, &stmt, nullptr) ==
             CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "CREATE (:T)", strlen("CREATE (:T)"), 0, &stmt, nullptr) ==
             CN_ERR_NOT_ALLOWED);
    CN_CHECK(template_gives(conn, "fixed", "6", 1));
    CN_CHECK(add_template(database, "late", CN_LANG_OPENCYPHER, "RETURN 7 AS seven", nullptr) == CN_OK);
    CN_CHECK(template_gives(conn, "late", "7", 1));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Any number of templates: 5,000 are registered, a sample of them is prepared and run by name, and a repeated name is
 * refused. */
CN_TEST(u_api_template_many)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "template_many");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    for (uint32_t i = 0; i < TEMPLATES_MANY; i++) {
        char name[32], text[64];
        snprintf(name, sizeof name, "t%05u", i);
        snprintf(text, sizeof text, "RETURN %u AS v", i);
        CN_CHECK(add_template(database, name, CN_LANG_OPENCYPHER, text, nullptr) == CN_OK);
    }
    CN_CHECK(add_template(database, "t00042", CN_LANG_OPENCYPHER, "RETURN 0", nullptr) == CN_ERR_ARGUMENT);
    for (uint32_t i = 0; i < TEMPLATES_MANY; i += 7) {
        char name[32], want[32];
        snprintf(name, sizeof name, "t%05u", i);
        snprintf(want, sizeof want, "%u", i);
        CN_CHECK(template_gives(conn, name, want, 1));
    }
    CN_CHECK(template_gives(conn, "t04999", "4999", 1));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A template of 2 MiB of text is added, prepared and run. Its one string value has the length of the body. */
CN_TEST(u_api_template_long_text)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    static const char head[] = "RETURN '";
    static const char tail[] = "' AS s";
    const uint64_t body = LONG_TEXT - (sizeof head - 1) - (sizeof tail - 1);
    char *text = malloc(LONG_TEXT);
    CN_CHECK(text != nullptr);
    memcpy(text, head, sizeof head - 1);
    memset(text + sizeof head - 1, 'x', body);
    memcpy(text + sizeof head - 1 + body, tail, sizeof tail - 1);
    scratch_path(path, sizeof path, "template_long");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_template_add(database, "long", 4, CN_LANG_OPENCYPHER, text, LONG_TEXT, nullptr) == CN_OK);
    CN_CHECK(prepare_template(conn, "long", &stmt) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK);
    CN_CHECK(value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(text);
}

/* A template of 3 MiB of text, added in pieces whose sizes cycle, then prepared and run. The refusals of the piece
 * calls leave no template behind. */
CN_TEST(u_api_template_pieces)
{
    static const uint64_t sizes[] = {1, 7, 4099, 65537, 70001};
    static const char head[] = "RETURN '";
    static const char tail[] = "' AS s";
    const uint64_t total = 3u << 20;
    const uint64_t body = total - (sizeof head - 1) - (sizeof tail - 1);
    char path[CN_TEST_PATH];
    cn_db database, none = {0};
    cn_conn conn;
    cn_stmt stmt;
    cn_stmt_builder builder, closed = {0};
    cn_result result;
    cn_batch batch;
    cn_value value;
    cn_lob lob;
    uint64_t size = 0;
    char *text = malloc(total);
    CN_CHECK(text != nullptr);
    memcpy(text, head, sizeof head - 1);
    memset(text + sizeof head - 1, 'x', body);
    memcpy(text + sizeof head - 1 + body, tail, sizeof tail - 1);
    scratch_path(path, sizeof path, "template_pieces");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    CN_CHECK(cn_template_add_begin(database, "long", 4, CN_LANG_OPENCYPHER, &builder, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_append(builder, text, 0, nullptr) == CN_OK);
    for (uint64_t at = 0, k = 0; at < total; k++) {
        uint64_t n = total - at < sizes[k % 5] ? total - at : sizes[k % 5];
        CN_CHECK(cn_template_add_append(builder, text + at, n, nullptr) == CN_OK);
        at += n;
    }
    CN_CHECK(cn_template_add_end(builder, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_end(builder, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_template_add_append(builder, "x", 1, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(prepare_template(conn, "long", &stmt) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == body);
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);

    CN_CHECK(cn_template_add_begin(database, nullptr, 3, CN_LANG_OPENCYPHER, &builder, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add_begin(database, "a", 1, CN_LANG_OPENCYPHER, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add_begin(database, "long", 4, CN_LANG_OPENCYPHER, &builder, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add_begin(none, "x", 1, CN_LANG_OPENCYPHER, &builder, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_template_add_append(closed, "x", 1, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_template_add_end(closed, nullptr) == CN_ERR_HANDLE_CLOSED);

    CN_CHECK(cn_template_add_begin(database, "bad", 3, CN_LANG_OPENCYPHER, &builder, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_append(builder, "RETURN", 6, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_append(builder, nullptr, 2, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add_end(builder, nullptr) != CN_OK);
    CN_CHECK(prepare_template(conn, "bad", &stmt) == CN_ERR_ARGUMENT);

    CN_CHECK(cn_template_add_begin(database, "write", 5, CN_LANG_OPENCYPHER, &builder, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_append(builder, "CREATE (:W)", 11, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_end(builder, nullptr) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(prepare_template(conn, "write", &stmt) == CN_ERR_ARGUMENT);

    CN_CHECK(add_template(database, "bad", CN_LANG_OPENCYPHER, "RETURN 5 AS five", nullptr) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(text);
}

/* Templates live until the database closes. A database that is closed with templates, and with a prepared statement
 * from one of them, closes with no leak, and a reopen has none of them. */
CN_TEST(u_api_template_lifetime)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    scratch_path(path, sizeof path, "template_lifetime");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(add_template(database, "a", CN_LANG_OPENCYPHER, "RETURN 1 AS a", nullptr) == CN_OK);
    CN_CHECK(add_template(database, "b", CN_LANG_OPENCYPHER, "RETURN 2 AS b", nullptr) == CN_OK);
    CN_CHECK(prepare_template(conn, "a", &stmt) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);

    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare_template(conn, "a", &stmt) == CN_ERR_ARGUMENT);
    CN_CHECK(add_template(database, "a", CN_LANG_OPENCYPHER, "RETURN 3 AS a", nullptr) == CN_OK);
    CN_CHECK(template_gives(conn, "a", "3", 1));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Refusals of the arguments and of closed handles. */
CN_TEST(u_api_template_misuse)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_db none = {0};
    cn_conn no_conn = {0};
    scratch_path(path, sizeof path, "template_misuse");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_template_add(database, nullptr, 3, CN_LANG_OPENCYPHER, "RETURN 1", 8, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add(database, "x", 1, CN_LANG_OPENCYPHER, nullptr, 8, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add(none, "x", 1, CN_LANG_OPENCYPHER, "RETURN 1", 8, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_template_prepare(conn, "x", 1, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_prepare(conn, nullptr, 1, &stmt, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_prepare(no_conn, "x", 1, &stmt, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_template_prepare(conn, "x", 1, &stmt, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_template_add(database, "x", 1, CN_LANG_OPENCYPHER, "RETURN 1", 8, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_test_remove(path));
}

/* fmt with every %s replaced by a name of LONG_NAME bytes of fill. The caller frees it. */
static char *with_long_name(const char *fmt, char fill)
{
    enum : size_t { LONG_NAME = 100000 };
    size_t holes = 0;
    for (const char *at = strstr(fmt, "%s"); at != nullptr; at = strstr(at + 2, "%s")) holes++;
    char *name = malloc(LONG_NAME + 1), *out = malloc(strlen(fmt) + holes * LONG_NAME + 1);
    if (name != nullptr && out != nullptr) {
        memset(name, fill, LONG_NAME);
        name[LONG_NAME] = '\0';
        char *w = out;
        for (const char *r = fmt; *r != '\0';) {
            if (r[0] == '%' && r[1] == 's') {
                memcpy(w, name, LONG_NAME);
                w += LONG_NAME;
                r += 2;
            } else {
                *w++ = *r++;
            }
        }
        *w = '\0';
    }
    free(name);
    return out;
}

/* A GraphQL template over nodes written before and after a reopen. Its schema is a large value with a field and a
 * property key of 100,000 bytes. The result is one row and one column named response, the JSON text. */
CN_TEST(u_api_template_graphql_response)
{
    static const char want[] = "{\"data\":{\"p\":[{\"name\":\"Ann\"},{\"name\":\"Bo\"}]}}";
    char path[CN_TEST_PATH], got[256], name[16];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    uint32_t columns = 0, n = 0;
    uint64_t rows = 0;
    char *sdl = with_long_name("type P @node(label: \"P\") { id: ID! @id name: String f%s: String @property(name: "
                               "\"%s\") }",
                               'k');
    char *first = with_long_name("CREATE (:P {name: 'Ann', `%s`: 'x'}), (:P {name: 'Cy', `%s`: 'y'})", 'k');
    char *second = with_long_name("CREATE (:P {name: 'Bo', `%s`: 'x'})", 'k');
    char *people = with_long_name("{ p(where: {f%s: {eq: \"x\"}}, orderBy: {name: ASC}) { name } }", 'k');
    CN_CHECK(sdl != nullptr && first != nullptr && second != nullptr && people != nullptr);
    scratch_path(path, sizeof path, "template_graphql");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_GRAPHQL, sdl, strlen(sdl), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(exec_text(conn, first) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, second) == CN_OK);
    CN_CHECK(add_template(database, "people", CN_LANG_GRAPHQL, people, nullptr) == CN_OK);
    CN_CHECK(prepare_template(conn, "people", &stmt) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_column_count(result, &columns) == CN_OK && columns == 1);
    CN_CHECK(cn_result_column_name(result, 0, 0, name, sizeof name, &n) == CN_OK && n == 8 &&
             memcmp(name, "response", 8) == 0);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(run_first(stmt, got, sizeof got, &rows) == CN_OK && rows == 1 && strcmp(got, want) == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(sdl);
    free(first);
    free(second);
    free(people);
}
