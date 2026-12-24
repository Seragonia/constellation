/* u_api_fork: the engine's handles in a forked child, on os_sim, whose process id changes as it does in a fork. */
#include "cn_arrow_abi.h"
#include "cn_test.h"
#include "constellation.h"
#include "constellation_arrow.h"
#include "os_sim.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static cn_status run(cn_stmt stmt)
{
    cn_result result;
    cn_batch batch;
    cn_status status = cn_execute(stmt, &result, nullptr);
    if (status != CN_OK) return status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
    (void)cn_result_close(result);
    return status == CN_EOF ? CN_OK : status;
}

/* In the child, every entry point refuses with CN_ERR_FORKED and touches nothing, cn_open included. The parent
 * continues with the same handles. */
CN_TEST(u_api_fork)
{
    os_sim_reset(7);
    const cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options, .memory_limit = 32ull << 20, .threads = 2};
    const char path[] = "C:\\fork.cndb", other[] = "C:\\other.cndb", text[] = "CREATE (:A {i: 1})";
    cn_db db, db2;
    cn_conn conn, conn2;
    cn_stmt stmt, stmt2;
    cn_result result;
    CN_CHECK(cn_open(path, strlen(path), &options, &db, nullptr) == CN_OK);
    CN_CHECK(cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    const char rows[] = "RETURN 1 AS x";
    cn_conn reader;
    cn_stmt query;
    cn_result cursor;
    struct ArrowArrayStream stream;
    struct ArrowSchema schema;
    struct ArrowArray array;
    CN_CHECK(cn_connect(db, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(reader, CN_LANG_OPENCYPHER, rows, strlen(rows), 0, &query, nullptr) == CN_OK);
    CN_CHECK(cn_execute(query, &cursor, nullptr) == CN_OK);
    CN_CHECK(cn_result_arrow_stream(cursor, nullptr, &stream, nullptr) == CN_OK);
    CN_CHECK(stream.get_schema(&stream, &schema) == 0 && stream.get_next(&stream, &array) == 0);

    os_sim_fork_child(true);
    struct cn_db_health health = {.struct_size = sizeof health};
    CN_CHECK(cn_open(other, strlen(other), &options, &db2, nullptr) == CN_ERR_FORKED);
    CN_CHECK(cn_connect(db, &conn2, nullptr) == CN_ERR_FORKED);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt2, nullptr) == CN_ERR_FORKED);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_ERR_FORKED);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_ERR_FORKED);
    CN_CHECK(cn_db_health(db, &health) == CN_ERR_FORKED);
    CN_CHECK(cn_stmt_close(stmt) == CN_ERR_FORKED);
    CN_CHECK(cn_disconnect(conn) == CN_ERR_FORKED);
    CN_CHECK(cn_close(db) == CN_ERR_FORKED);
    // The child's copies of the Arrow structs are released without a look at the engine's memory.
    struct ArrowArrayStream child_stream = stream;
    struct ArrowSchema child_schema = schema, no_schema;
    struct ArrowArray child_array = array, no_array;
    CN_CHECK(stream.get_next(&stream, &no_array) == EIO && no_array.release == nullptr);
    CN_CHECK(stream.get_schema(&stream, &no_schema) == EIO && no_schema.release == nullptr);
    CN_CHECK(strstr(stream.get_last_error(&stream), "forked") != nullptr);
    child_array.release(&child_array);
    child_schema.release(&child_schema);
    child_stream.release(&child_stream);
    CN_CHECK(child_array.release == nullptr && child_schema.release == nullptr && child_stream.release == nullptr);

    os_sim_fork_child(false);
    CN_CHECK(array.length == 1 && stream.get_next(&stream, &no_array) == 0 && no_array.release == nullptr);
    array.release(&array);
    schema.release(&schema);
    stream.release(&stream);
    CN_CHECK(cn_result_close(cursor) == CN_OK && cn_stmt_close(query) == CN_OK && cn_disconnect(reader) == CN_OK);
    cn_status first = run(stmt), second = run(stmt);
    if (first != CN_OK || second != CN_OK) printf("  parent: %u then %u\n", (unsigned)first, (unsigned)second);
    CN_CHECK(first == CN_OK && second == CN_OK);
    CN_CHECK(cn_db_health(db, &health) == CN_OK && health.halted == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
}
