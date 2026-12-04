/* cn_check over the real engine: a clean report after writes and after a reopen, the misuse statuses, and the
 * restricted connections. */
#include "engine_test.h"

static cn_status check_rows(cn_conn conn, uint32_t level, uint32_t *rows)
{
    cn_result report;
    cn_batch batch;
    cn_status status = cn_check(conn, level, &report, nullptr);
    if (status != CN_OK) return status;
    *rows = 0;
    while ((status = cn_result_next(report, &batch, nullptr)) == CN_OK) {
        uint32_t n = 0;
        status = cn_batch_rows(batch, &n);
        *rows += n;
        cn_batch_release(batch);
        if (status != CN_OK) break;
    }
    if (status == CN_EOF) status = CN_OK;
    if (cn_result_close(report) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The full check of an empty database, after CREATE, SET and DELETE, and after a reopen: no problem row. */
CN_TEST(u_api_check_clean)
{
    char path[MAX_PATH];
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
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);

    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* Null handles and out, an unknown level, the structure level that is not built yet, and a closed connection. */
CN_TEST(u_api_check_misuse)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_result report;
    scratch_path(path, sizeof path, "check_misuse");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_check(conn, CN_CHECK_FULL, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_check(conn, 3, &report, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_check(conn, CN_CHECK_PAGES, &report, nullptr) == CN_ERR_UNSUPPORTED);
    cn_conn none = {0};
    CN_CHECK(cn_check(none, CN_CHECK_FULL, &report, nullptr) != CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_check(conn, CN_CHECK_FULL, &report, nullptr) != CN_OK);
    CN_CHECK(all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* A read-only connection may check; a templates-only one may not, as cn_prepare refuses it. */
CN_TEST(u_api_check_restricted)
{
    char path[MAX_PATH];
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
    CN_CHECK(DeleteFileA(path));
}
