/* The value writer has no nesting bound: lists nested 20,000 deep bind, in seconds under b_api_engine, and read back
 * level by level. */
#include "engine_test.h"

enum : uint32_t { DEEP = 20000 };

CN_TEST(u_api_engine_writer_deep)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_reader reader;
    cn_value value;
    cn_value_event event = 0;
    static cn_error error;
    static const char text[] = "RETURN $p AS v";
    scratch_path(path, sizeof path, "writer_deep");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_value_writer w = {0};
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    cn_status status = CN_OK;
    uint32_t depth = 0;
    const uint64_t start = cn_test_ms();
    for (; depth < DEEP && status == CN_OK; depth++) status = cn_value_writer_begin(w, CN_VE_LIST_BEGIN);
    if (status != CN_OK) printf("  begin at depth %u: status %d\n", depth, (int)status);
    CN_CHECK(status == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 7}) == CN_OK);
    for (uint32_t i = 0; i < DEEP && status == CN_OK; i++) status = cn_value_writer_end(w);
    CN_CHECK(status == CN_OK && (!cn_test_timed() || cn_test_ms() - start < 10000));
    status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) printf("  execute: %d %s\n", (int)status, cn_error_message(&error));
    CN_CHECK(status == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK);
    uint32_t begins = 0, ends = 0;
    int64_t leaf = 0;
    for (;;) {
        status = cn_value_reader_next(reader, &event, &value, &error);
        if (status != CN_OK) printf("  read after %u begins: %d %s\n", begins, (int)status, cn_error_message(&error));
        CN_CHECK(status == CN_OK);
        if (event == CN_VE_END) break;
        begins += event == CN_VE_LIST_BEGIN;
        ends += event == CN_VE_LIST_END;
        if (event == CN_VE_SCALAR) leaf = value.u.i64;
    }
    CN_CHECK(begins == DEEP && ends == DEEP && leaf == 7);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK && cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
