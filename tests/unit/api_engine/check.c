/* cn_check over the real engine: a clean report after writes and after a reopen, the misuse statuses, and the
 * restricted connections. */
#include "engine_test.h"

/* One check: its rows, and whether one of them is the notice that the database changed during the check. */
static cn_status check_once(cn_conn conn, uint32_t level, uint32_t *rows, bool *inexact)
{
    cn_result report;
    cn_batch batch;
    cn_status status = cn_check(conn, level, &report, nullptr);
    if (status != CN_OK) return status;
    *rows = 0;
    *inexact = false;
    while ((status = cn_result_next(report, &batch, nullptr)) == CN_OK) {
        uint32_t n = 0;
        status = cn_batch_rows(batch, &n);
        for (uint32_t row = 0; status == CN_OK && row < n; row++) {
            cn_value kind;
            char text[16] = {0};
            uint32_t len = 0;
            uint8_t done = 0;
            status = cn_batch_value(batch, 1, row, &kind);
            if (status == CN_OK) status = cn_value_text(&kind, CN_TEXT_PLAIN, 0, text, sizeof text - 1, &len, &done);
            if (status == CN_OK && strcmp(text, "inexact") == 0) *inexact = true;
        }
        *rows += n;
        cn_batch_release(batch);
        if (status != CN_OK) break;
    }
    if (status == CN_EOF) status = CN_OK;
    if (cn_result_close(report) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The rows of a check that ran over a database at rest. Background work after an open or a write (a drain, a
 * checkpoint) moves pages. A check that saw this says so in a row and is run again. */
cn_status check_rows(cn_conn conn, uint32_t level, uint32_t *rows)
{
    bool inexact = true;
    cn_status status = CN_OK;
    while (status == CN_OK && inexact) status = check_once(conn, level, rows, &inexact);
    return status;
}

/* The full check of an empty database, after CREATE, SET and DELETE, and after a reopen: no problem row. */
CN_TEST(u_api_check_clean)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint32_t rows = 1;
    scratch_path(path, sizeof path, "check_clean");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(exec_text(conn, "CREATE (:P {name: 'a'})-[:K {w: 1}]->(:P {name: 'b'})") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (p:P {name: 'a'}) SET p.age = 3") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (p:P {name: 'b'}) DETACH DELETE p") == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 2000) AS i CREATE (:Q {id: i})-[:L]->(:Q {id: i + 1})") == CN_OK);
    CN_CHECK(check_rows(conn, CN_CHECK_PAGES, &rows) == CN_OK && rows == 0);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);

    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(check_rows(conn, CN_CHECK_PAGES, &rows) == CN_OK && rows == 0);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A property stored as a large value: the checks report nothing before the close and after a reopen. */
CN_TEST(u_api_check_large_value)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint32_t rows = 1;
    scratch_path(path, sizeof path, "check_large_value");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:Big {s: reduce(s = '', x IN range(1, 300) | s + 'abcdefghij')})") == CN_OK);
    CN_CHECK(check_rows(conn, CN_CHECK_PAGES, &rows) == CN_OK && rows == 0);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(check_rows(conn, CN_CHECK_PAGES, &rows) == CN_OK && rows == 0);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(exec_text(conn, "MATCH (b:Big) RETURN size(b.s)") == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Declared indexes over nodes with updates, removals and a delete: the full check finds every index entry, and the
 * statistics agree with the data. */
CN_TEST(u_api_check_indexes)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint32_t rows = 1;
    scratch_path(path, sizeof path, "check_indexes");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE INDEX p_name FOR (n:P) ON (n.name)") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE INDEX p_pair FOR (n:P) ON (n.name, n.age)") == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 300) AS i CREATE (:P {name: 'n' + toString(i), age: i % 7})") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (p:P {name: 'n5'}) SET p.age = 99") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (p:P {name: 'n6'}) REMOVE p.age") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (p:P {name: 'n7'}) DETACH DELETE p") == CN_OK);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Null handles and out, an unknown level, the structure level that is not built yet, and a closed connection. */
CN_TEST(u_api_check_misuse)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_result report;
    scratch_path(path, sizeof path, "check_misuse");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_check(conn, CN_CHECK_FULL, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_check(conn, 3, &report, nullptr) == CN_ERR_ARGUMENT);
    uint32_t rows = 1;
    CN_CHECK(check_rows(conn, CN_CHECK_PAGES, &rows) == CN_OK && rows == 0);
    cn_conn none = {0};
    CN_CHECK(cn_check(none, CN_CHECK_FULL, &report, nullptr) != CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_check(conn, CN_CHECK_FULL, &report, nullptr) != CN_OK);
    CN_CHECK(all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A read-only connection may check. A templates-only one may not, as cn_prepare refuses it. */
CN_TEST(u_api_check_restricted)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn reader, templates;
    uint32_t rows = 1;
    scratch_path(path, sizeof path, "check_restricted");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_conn_restrict(reader, CN_CONN_READ_ONLY) == CN_OK);
    CN_CHECK(check_rows(reader, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_connect(database, &templates, nullptr) == CN_OK);
    CN_CHECK(cn_conn_restrict(templates, CN_CONN_TEMPLATES_ONLY) == CN_OK);
    CN_CHECK(check_rows(templates, CN_CHECK_FULL, &rows) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_disconnect(reader) == CN_OK);
    CN_CHECK(cn_disconnect(templates) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Both levels after a COPY from a granted file: the loaded nodes and their checks are clean. */
CN_TEST(u_api_check_after_copy)
{
    static char dir[CN_TEST_PATH], csv[CN_TEST_PATH], db_file[CN_TEST_PATH];
    char text[256];
    cn_db database;
    cn_conn conn;
    cn_error error;
    uint32_t rows = 1;
    cn_test_mkdir(CN_SCRATCH_DIR);
    snprintf(dir, sizeof dir, "%s/check_copy_%lu", CN_SCRATCH_DIR, cn_test_pid());
    cn_test_mkdir(dir);
    snprintf(csv, sizeof csv, "%s/persons.csv", dir);
    FILE *file = fopen(csv, "wb");
    CN_CHECK(file != nullptr);
    CN_CHECK(fputs("id,name\n1,Ann\n2,Bob\n3,Cy\n", file) >= 0);
    CN_CHECK(fclose(file) == 0);
    scratch_path(db_file, sizeof db_file, "check_copy");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 64ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    CN_CHECK(cn_open(db_file, strlen(db_file), &options, &database, &error) == CN_OK);
    CN_CHECK(cn_fs_grant(database, dir, strlen(dir), CN_FS_READ, &error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text, "COPY Person FROM '%s' {key: 'id', header: true}", csv);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(check_rows(conn, CN_CHECK_PAGES, &rows) == CN_OK && rows == 0);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    // After a reopen, the loaded trees are base trees named by the tree directory, and both levels walk them.
    CN_CHECK(cn_open(db_file, strlen(db_file), &options, &database, &error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    rows = 1;
    CN_CHECK(check_rows(conn, CN_CHECK_PAGES, &rows) == CN_OK && rows == 0);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(csv));
    CN_CHECK(cn_test_remove(db_file));
    cn_test_rmdir(dir);
}
