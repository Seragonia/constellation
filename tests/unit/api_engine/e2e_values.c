/* End-to-end check of very wide and very deep values: a 50 KB string, a 20,000-element list, a list 200 levels deep, a
 * 50-key map and a map of the wide list and string each pass through scan, sort, join, collect, set and delete
 * unchanged, and read back the same after a close and reopen of the file. Distinct and grouping pass the values whose
 * key fits in 32,000 bytes and refuse the others; SET refuses the two maps, as openCypher does. */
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
    printf("  %.300s\n  status %u %s\n  rows %s\n  want %s\n", text, status, status ? cn_error_message(&error) : "", got,
           rows);
    return false;
}

static bool gives(cn_conn conn, const char *text, const char *rows)
{
    return gives_in(conn, CN_LANG_OPENCYPHER, text, rows);
}

/* A fresh database at N workers and this limit, with one connection. */
static bool open_at(const char *name, uint32_t threads, uint64_t limit, char *path, cn_db *database, cn_conn *conn)
{
    char tagged[64];
    snprintf(tagged, sizeof tagged, "%s_%u_%llu", name, threads, (unsigned long long)(limit >> 20));
    scratch_path(path, MAX_PATH, tagged);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options, .memory_limit = limit, .threads = threads};
    cn_status status = cn_open(path, strlen(path), &options, database, &error);
    if (status != CN_OK) {
        printf("  open %s at N=%u: %u %s\n", tagged, threads, status, cn_error_message(&error));
        return false;
    }
    return cn_connect(*database, conn, nullptr) == CN_OK;
}

static bool close_at(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && DeleteFileA(path);
}

static const char *const labels[VALUES] = {"W1", "W2", "W3", "W4", "W5"};

/* Each value's check over n.v, which must hold for every node that carries it. */
static const char *const fingerprints[VALUES] = {
    "size(n.v) = 50000 AND substring(n.v, 49990) = 'abcdefghij'",
    "size(n.v) = 20000 AND n.v[19999] = 20000",
    "size(n.v) = 1",
    "n.v.k1 = 1 AND n.v.k50 = 50",
    "size(n.v.l) = 20000 AND n.v.l[19999] = 20000 AND size(n.v.s) = 50000 AND substring(n.v.s, 49990) = 'abcdefghij'",
};

/* Values whose grouping key passes 32,000 bytes: 10-operators.md has grouping and DISTINCT refuse them. */
static const bool long_key[VALUES] = {true, true, false, false, true};

/* Maps: openCypher's SET refuses them as a property value (InvalidPropertyType, 06-model.md). */
static const bool is_map[VALUES] = {false, false, false, true, true};

static char exprs[VALUES][EXPR_MAX];

/* The statement fails with CN_ERR_UNSUPPORTED for a key longer than 32,000 bytes. */
static bool refused_long(cn_conn conn, const char *text)
{
    const cn_status status = run(conn, CN_LANG_OPENCYPHER, text);
    if (status == CN_ERR_UNSUPPORTED && strstr(cn_error_message(&error), "longer than 32,000 bytes") != nullptr)
        return true;
    printf("  %.300s\n  status %u %s\n  rows %s\n  want the long-key refusal\n", text, status,
           status ? cn_error_message(&error) : "", got);
    return false;
}

/* The openCypher text of each value; the map's 50 keys are written here, into the statement text. */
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

/* Fills label with 50 nodes holding the value, runs each operator over them, and deletes the top half. */
static bool check_value(cn_conn conn, uint32_t i)
{
    char text[STMT_MAX];
    const char *label = labels[i];
    const char *expr = exprs[i];
    bool ok = true;

    // The value is built once per statement (WITH ... AS w): built per row, the 5,000-step string join dominates.
    snprintf(text, sizeof text, "WITH %s AS w UNWIND range(1, 50) AS i CREATE (:%s {i: i, v: w})", expr, label);
    ok &= gives(conn, text, "");

    snprintf(text, sizeof text,
             "WITH %s AS w MATCH (n:%s) RETURN count(*), min(n.v = w)", expr, label);
    ok &= gives(conn, text, "50,true;");
    snprintf(text, sizeof text, "MATCH (n:%s) RETURN count(*), min(%s)", label, fingerprints[i]);
    ok &= gives(conn, text, "50,true;");
    snprintf(text, sizeof text,
             "WITH %s AS w MATCH (n:%s) WITH w, n ORDER BY n.i DESC RETURN collect(n.v = w)[0]",
             expr, label);
    ok &= gives(conn, text, "true;");
    snprintf(text, sizeof text,
             "WITH %s AS w MATCH (n:%s) WITH w, n.v AS v ORDER BY v RETURN v = w LIMIT 1", expr,
             label);
    ok &= gives(conn, text, "true;");
    snprintf(text, sizeof text, "MATCH (n:%s) WITH DISTINCT n.v AS v RETURN count(*)", label);
    ok &= long_key[i] ? refused_long(conn, text) : gives(conn, text, "1;");
    snprintf(text, sizeof text, "MATCH (n:%s) WITH n.v AS v, count(*) AS c RETURN c", label);
    ok &= long_key[i] ? refused_long(conn, text) : gives(conn, text, "50;");
    snprintf(text, sizeof text, "MATCH (a:%s), (b:%s) WHERE a.v = b.v AND a.i = 1 RETURN count(*)", label, label);
    ok &= gives(conn, text, "50;");
    snprintf(text, sizeof text,
             "MATCH (n:%s) WITH collect(n.v) AS l WITH %s AS w, l UNWIND l AS v "
             "RETURN count(*), min(v = w)",
             label, expr);
    ok &= gives(conn, text, "50,true;");
    snprintf(text, sizeof text,
             "WITH %s AS w MATCH (n:%s {i: 1}) SET n.u = n.v RETURN n.u = w", expr, label);
    ok &= is_map[i] ? run(conn, CN_LANG_OPENCYPHER, text) == CN_ERR_TYPE : gives(conn, text, "true;");

    snprintf(text, sizeof text, "MATCH (n:%s) WHERE n.i > 25 DELETE n", label);
    ok &= gives(conn, text, "");
    snprintf(text, sizeof text, "MATCH (n:%s) RETURN count(*)", label);
    ok &= gives(conn, text, "25;");
    return ok;
}

/* Wide and deep values, and maps holding them, come back unchanged from every operator and after a reopen. */
CN_TEST(u_api_e2e_wide_deep_values)
{
    char path[MAX_PATH];
    char text[STMT_MAX];
    cn_db database;
    cn_conn conn;
    build_exprs();
    CN_CHECK(open_at("e2e_wide_deep", 4, 256ull << 20, path, &database, &conn));
    for (uint32_t i = 0; i < VALUES; i++) CN_CHECK(check_value(conn, i));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);

    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options, .memory_limit = 256ull << 20, .threads = 4};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, &error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    for (uint32_t i = 0; i < VALUES; i++) {
        snprintf(text, sizeof text, "WITH %s AS w MATCH (n:%s) RETURN count(*), min(n.v = w)",
                 exprs[i], labels[i]);
        CN_CHECK(gives(conn, text, "25,true;"));
    }
    CN_CHECK(close_at(path, database, conn));
}
