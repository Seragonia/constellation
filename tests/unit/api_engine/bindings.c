/* What the Java and Python bindings met first on the real engine: a commit before any statement, and fixed-size cells
 * read through cn_batch_value. */
#include "engine_test.h"

/* A transaction that ran no statement commits like a read-only one: CN_OK and no commit sequence. */
CN_TEST(u_api_engine_empty_commit)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_commit_info info = {.struct_size = sizeof info};
    scratch_path(path, sizeof path, "empty_commit");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK && info.csn == 0);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:T {x: 1})") == CN_OK);
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK && info.csn != 0);
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_ERR_MISUSE);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A duration holds raw bytes where a string holds its pointer. Reading it must not take those bytes for a pointer (the
 * debug build trapped on the pointer arithmetic). */
CN_TEST(u_api_engine_fixed_cells)
{
    static const char text[] = "RETURN duration({months: 14, days: -3, seconds: 7, nanoseconds: 500}) AS d, "
                               "date('2024-02-29') AS t";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    scratch_path(path, sizeof path, "fixed_cells");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_DURATION);
    CN_CHECK(value.u.duration.months == 14 && value.u.duration.days == -3 && value.u.duration.seconds == 7 &&
             value.u.duration.nanos == 500);
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && value.type == CN_TYPE_DATE);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
