/* Only the plain list and string can be stored. The other values pass through the operators in query rows. */
#include "engine_test.h"

enum : uint32_t { TEXT_MAX = 1u << 12, VALUES = 5, EXPR_MAX = 1024, STMT_MAX = 1024 };

static cn_error error;
static char got[TEXT_MAX];
static size_t got_len;

static void put(const char *bytes, size_t n)
{
    if (n > sizeof got - 1 - got_len) n = sizeof got - 1 - got_len;
    memcpy(got + got_len, bytes, n);
    got_len += n;
    got[got_len] = 0;
}

/* Runs text and keeps its rows in got: scalar cells joined by ',', rows ended by ';', null as '-'. */
static cn_status run(cn_conn conn, uint32_t lang, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    got_len = 0;
    got[0] = 0;
    cn_status status = cn_prepare(conn, lang, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        uint32_t n_cols = 0;
        cn_result_column_count(result, &n_cols);
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
            uint32_t rows = 0;
            cn_batch_rows(batch, &rows);
            for (uint32_t row = 0; row < rows; row++)
                for (uint32_t col = 0; col < n_cols; col++) {
                    cn_value value;
                    char buf[256];
                    uint32_t n = 0;
                    uint8_t done = 0;
                    if (cn_batch_value(batch, col, row, &value) == CN_OK && value.type == CN_TYPE_NULL)
                        put("-", 1);
                    else if (cn_value_text(&value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) == CN_OK && done)
                        put(buf, n);
                    else
                        put("?", 1);
                    put(col + 1 == n_cols ? ";" : ",", 1);
                }
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The statement succeeds with exactly these rows, in the order it gives them. */
static bool gives_in(cn_conn conn, uint32_t lang, const char *text, const char *rows)
{
    const cn_status status = run(conn, lang, text);
    if (status == CN_OK && strcmp(got, rows) == 0) return true;
    printf("  %.300s\n  status %u %s\n  rows %s\n  want %s\n", text, status, status ? cn_error_message(&error) : "",
           got, rows);
    return false;
}

static bool gives(cn_conn conn, const char *text, const char *rows)
{
    return gives_in(conn, CN_LANG_OPENCYPHER, text, rows);
}

/* A fresh database with N workers and this limit, with one connection. */
static bool open_at(const char *name, uint32_t threads, uint64_t limit, char *path, cn_db *database, cn_conn *conn)
{
    char tagged[64];
    snprintf(tagged, sizeof tagged, "%s_%u_%llu", name, threads, (unsigned long long)(limit >> 20));
    scratch_path(path, CN_TEST_PATH, tagged);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = limit,
                               .threads = threads};
    cn_status status = cn_open(path, strlen(path), &options, database, &error);
    if (status != CN_OK) {
        printf("  open %s at N=%u: %u %s\n", tagged, threads, status, cn_error_message(&error));
        return false;
    }
    return cn_connect(*database, conn, nullptr) == CN_OK;
}

static bool close_at(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && cn_test_remove(path);
}

static const char *const labels[VALUES] = {"W1", "W2", "W3", "W4", "W5"};

/* The check of each value over n.v, which must hold for every node that carries the value. */
static const char *const fingerprints[VALUES] = {
    "size(n.v) = 50000 AND substring(n.v, 49990) = 'abcdefghij'",
    "size(n.v) = 20000 AND n.v[19999] = 20000",
};
static char exprs[VALUES][EXPR_MAX];

/* The openCypher text of each value. The 50 keys of the map are written here, into the statement text. */
static void build_exprs(void)
{
    snprintf(exprs[0], EXPR_MAX, "reduce(s = '', x IN range(1, 5000) | s + 'abcdefghij')");
    snprintf(exprs[1], EXPR_MAX, "range(1, 20000)");
    snprintf(exprs[2], EXPR_MAX, "reduce(l = [1], x IN range(1, 199) | [l])");
    size_t len = (size_t)snprintf(exprs[3], EXPR_MAX, "{");
    for (uint32_t k = 1; k <= 50; k++)
        len += (size_t)snprintf(exprs[3] + len, EXPR_MAX - len, "%sk%u: %u", k == 1 ? "" : ", ", k, k);
    snprintf(exprs[3] + len, EXPR_MAX - len, "}");
    snprintf(exprs[4], EXPR_MAX, "{l: range(1, 20000), s: reduce(s = '', x IN range(1, 5000) | s + 'abcdefghij')}");
}

/* Fills label with 50 nodes that hold the value, runs each operator over them, and deletes the top half. */
static bool check_value(cn_conn conn, uint32_t i)
{
    char text[STMT_MAX];
    const char *label = labels[i];
    const char *expr = exprs[i];
    bool ok = true;
    if (i >= 2) {
        snprintf(text, sizeof text,
                 "WITH %s AS w UNWIND range(1,50) AS i WITH w, i ORDER BY w "
                 "WITH w, count(*) AS n, count(DISTINCT w) AS d, collect(w) AS l "
                 "RETURN n, d, l[0] = w",
                 expr);
        ok &= gives(conn, text, "50,1,true;");
        snprintf(text, sizeof text, "WITH %s AS w UNWIND range(1,50) AS i WITH DISTINCT w RETURN count(*)", expr);
        ok &= gives(conn, text, "1;");
        snprintf(text, sizeof text, "WITH %s AS w CREATE (:Bad {v:w})", expr);
        return ok && run(conn, CN_LANG_OPENCYPHER, text) == CN_ERR_TYPE;
    }

    // The value is built once per statement (WITH ... AS w), because the 5,000-step string join would dominate if it
    // were built per row.
    snprintf(text, sizeof text, "WITH %s AS w UNWIND range(1, 50) AS i CREATE (:%s {i: i, v: w})", expr, label);
    ok &= gives(conn, text, "");

    snprintf(text, sizeof text, "WITH %s AS w MATCH (n:%s) RETURN count(*), min(n.v = w)", expr, label);
    ok &= gives(conn, text, "50,true;");
    snprintf(text, sizeof text, "MATCH (n:%s) RETURN count(*), min(%s)", label, fingerprints[i]);
    ok &= gives(conn, text, "50,true;");
    snprintf(text, sizeof text, "WITH %s AS w MATCH (n:%s) WITH w, n ORDER BY n.i DESC RETURN collect(n.v = w)[0]",
             expr, label);
    ok &= gives(conn, text, "true;");
    snprintf(text, sizeof text, "WITH %s AS w MATCH (n:%s) WITH w, n.v AS v ORDER BY v RETURN v = w LIMIT 1", expr,
             label);
    ok &= gives(conn, text, "true;");
    snprintf(text, sizeof text, "MATCH (n:%s) WITH DISTINCT n.v AS v RETURN count(*)", label);
    ok &= gives(conn, text, "1;");
    snprintf(text, sizeof text, "MATCH (n:%s) WITH n.v AS v, count(*) AS c RETURN c", label);
    ok &= gives(conn, text, "50;");
    snprintf(text, sizeof text, "MATCH (a:%s), (b:%s) WHERE a.v = b.v AND a.i = 1 RETURN count(*)", label, label);
    ok &= gives(conn, text, "50;");
    snprintf(text, sizeof text,
             "MATCH (n:%s) WITH collect(n.v) AS l WITH %s AS w, l UNWIND l AS v "
             "RETURN count(*), min(v = w)",
             label, expr);
    ok &= gives(conn, text, "50,true;");
    snprintf(text, sizeof text, "WITH %s AS w MATCH (n:%s {i: 1}) SET n.u = n.v RETURN n.u = w", expr, label);
    ok &= gives(conn, text, "true;");

    snprintf(text, sizeof text, "MATCH (n:%s) WHERE n.i > 25 DELETE n", label);
    ok &= gives(conn, text, "");
    snprintf(text, sizeof text, "MATCH (n:%s) RETURN count(*)", label);
    ok &= gives(conn, text, "25;");
    return ok;
}

CN_TEST(u_api_e2e_wide_deep_values)
{
    char path[CN_TEST_PATH];
    char text[STMT_MAX];
    cn_db database;
    cn_conn conn;
    build_exprs();
    CN_CHECK(open_at("e2e_wide_deep", 4, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn,
                   "WITH reduce(s = '', i IN range(1, 4000) | s + 'abcdefghij') AS s "
                   "UNWIND [s + 'a', s + 'b', s + 'a', 'z'] AS v "
                   "WITH v, count(*) AS n, count(DISTINCT v) AS d RETURN count(*), sum(n), sum(d)",
                   "3,4,3;"));
    for (uint32_t i = 0; i < VALUES; i++) CN_CHECK(check_value(conn, i));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);

    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 4};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, &error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    for (uint32_t i = 0; i < 2; i++) {
        snprintf(text, sizeof text, "WITH %s AS w MATCH (n:%s) RETURN count(*), min(n.v = w)", exprs[i], labels[i]);
        CN_CHECK(gives(conn, text, "25,true;"));
    }
    CN_CHECK(close_at(path, database, conn));
}

/* The smallest integer literal comes back whole in every language that has 64-bit integers. One past the largest is an
 * overflow error, or a promotion that its language defines, but never a wrapped value. A float past the range does not
 * convert. GraphQL's Int is 32-bit and its bounds are lowering errors (u_graphql_lower_errors). */
CN_TEST(u_api_int_edges_all_langs)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("int_edges", 2, 64ull << 20, path, &database, &conn));
    static const struct {
        uint32_t lang;
        const char *text, *rows;
        cn_status status;
    } cases[] = {
        {CN_LANG_OPENCYPHER, "RETURN -9223372036854775808 AS a", "-9223372036854775808;", CN_OK},
        {CN_LANG_OPENCYPHER, "RETURN 9223372036854775807 + 1 AS a", "", CN_ERR_ARGUMENT},
        {CN_LANG_OPENCYPHER, "RETURN -9223372036854775807 - 2 AS a", "", CN_ERR_ARGUMENT},
        {CN_LANG_OPENCYPHER, "RETURN toInteger(9.3e18) AS a", "", CN_ERR_ARGUMENT},
        {CN_LANG_OPENCYPHER, "RETURN -9223372036854775808 / -1 AS a", "", CN_ERR_ARGUMENT},
        {CN_LANG_GQL, "RETURN -9223372036854775808 AS a", "-9223372036854775808;", CN_OK},
        {CN_LANG_GQL, "RETURN 9223372036854775807 + 1 AS a", "", CN_ERR_ARGUMENT},
        {CN_LANG_GQL, "FOR x IN [9223372036854775807, 1] RETURN sum(x) AS s", "", CN_ERR_ARGUMENT},
        {CN_LANG_SPARQL, "SELECT (-9223372036854775808 AS ?a) {}", "-9223372036854775808;", CN_OK},
        {CN_LANG_SPARQL, "SELECT (9223372036854775807 + 1 AS ?a) {}", "9.223372036854776E18;", CN_OK},
        {CN_LANG_SPARQL, "PREFIX xsd: <http://www.w3.org/2001/XMLSchema#> SELECT (xsd:integer(9.3e18) AS ?a) {}",
         "null;", CN_OK},
        {CN_LANG_GREMLIN, "g.inject(-9223372036854775808L)", "-9223372036854775808;", CN_OK},
        {CN_LANG_GREMLIN, "g.inject(9223372036854775807L).math('_ + 1')", "9.223372036854776E18;", CN_OK},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (cases[i].status == CN_OK) {
            CN_CHECK(gives_in(conn, cases[i].lang, cases[i].text, cases[i].rows));
            continue;
        }
        const cn_status status = run(conn, cases[i].lang, cases[i].text);
        if (status != cases[i].status) printf("  %s: status %u, want %u\n", cases[i].text, status, cases[i].status);
        CN_CHECK(status == cases[i].status);
    }
    CN_CHECK(close_at(path, database, conn));
}

static cn_status surrogate_string(cn_fn_ctx *ctx, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)ctx, (void)args, (void)n;
    static const uint8_t bytes[] = {0xED, 0xA0, 0x80};
    *out = (cn_value){.type = CN_TYPE_STRING};
    out->u.bytes.ptr = bytes;
    out->u.bytes.len = sizeof bytes;
    return CN_OK;
}

/* The same string appended in two pieces. */
static cn_status surrogate_appended(cn_fn_ctx *ctx, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)args, (void)n, (void)out;
    cn_status status = cn_fn_result_append(ctx, "\xED", 1);
    return status == CN_OK ? cn_fn_result_append(ctx, "\xA0\x80", 2) : status;
}

/* The status of CREATE (:T {s: $p}) with p bound to these bytes as a string. A refusal of the statement must carry a
 * message. */
static cn_status store_string(cn_conn conn, const uint8_t *bytes, uint64_t len)
{
    static const char text[] = "CREATE (:T {s: $p})";
    cn_stmt stmt;
    cn_result result;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, &error);
    if (status != CN_OK) return CN_ERR_INTERNAL;
    cn_value value = {.type = CN_TYPE_STRING};
    value.u.bytes.ptr = bytes;
    value.u.bytes.len = len;
    status = cn_bind_value(stmt, "p", 1, &value);
    if (status == CN_OK) {
        status = cn_execute(stmt, &result, &error);
        if (status == CN_OK) {
            cn_batch batch;
            while ((status = cn_result_next(result, &batch, &error)) == CN_OK) cn_batch_release(batch);
            if (status == CN_EOF) status = CN_OK;
            cn_result_close(result);
        }
        if (status != CN_OK && cn_error_message(&error)[0] == 0) status = CN_ERR_INTERNAL;
    }
    cn_stmt_close(stmt);
    return status;
}

/* Invalid UTF-8 that is bound inline, bound large or returned by a host function is refused, and nothing is stored. */
CN_TEST(u_api_bind_invalid_utf8)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("bind_invalid_utf8", 2, 256ull << 20, path, &database, &conn));
    static const uint8_t short_bad[] = {0xC3, 0x28};
    CN_CHECK(store_string(conn, short_bad, sizeof short_bad) == CN_ERR_ARGUMENT);
    static uint8_t long_bad[100 << 10];
    memset(long_bad, 'a', sizeof long_bad);
    long_bad[sizeof long_bad - 1] = 0xFF;
    CN_CHECK(store_string(conn, long_bad, sizeof long_bad) == CN_ERR_ARGUMENT);
    long_bad[sizeof long_bad - 1] = 'a';
    CN_CHECK(store_string(conn, long_bad, sizeof long_bad) == CN_OK);
    CN_CHECK(gives(conn, "MATCH (n:T) DELETE n", ""));

    static const char signature[] = "t.surrogate() :: STRING";
    const cn_function_def def = {.struct_size = sizeof def,
                                 .flags = CN_FN_DETERMINISTIC,
                                 .signature = signature,
                                 .signature_len = sizeof signature - 1,
                                 .call = surrogate_string};
    CN_CHECK(cn_register_function(database, &def, &error) == CN_OK);
    static const char appended[] = "t.appended() :: STRING";
    cn_function_def pieces = def;
    pieces.signature = appended;
    pieces.signature_len = sizeof appended - 1;
    pieces.call = surrogate_appended;
    CN_CHECK(cn_register_function(database, &pieces, &error) == CN_OK);
    static const char table[] = "t.rows() :: (s :: STRING)";
    const cn_value cell = {.type = CN_TYPE_STRING, .u.bytes = {short_bad, sizeof short_bad}};
    const cn_table_procedure_def procedure = {.struct_size = sizeof procedure,
                                              .signature = table,
                                              .signature_len = sizeof table - 1,
                                              .cells = &cell,
                                              .rows = 1};
    CN_CHECK(cn_register_table_procedure(database, &procedure, &error) == CN_ERR_ARGUMENT);
    static const char *const calls[] = {"CREATE (:T {s: t.surrogate()})", "RETURN t.surrogate()",
                                        "RETURN t.appended()"};
    for (size_t i = 0; i < 3; i++) {
        CN_CHECK(run(conn, CN_LANG_OPENCYPHER, calls[i]) == CN_ERR_ARGUMENT &&
                 strstr(cn_error_message(&error), "not UTF-8") != nullptr);
    }

    CN_CHECK(gives(conn, "MATCH (n:T) RETURN count(n)", "0;"));
    uint32_t rows = 1;
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(close_at(path, database, conn));
}
