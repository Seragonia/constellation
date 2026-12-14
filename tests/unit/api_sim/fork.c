/* u_api_fork: the engine's handles in a forked child, on os_sim, whose process id changes as a fork's does. */
#include "cn_test.h"
#include "constellation.h"
#include "os_sim.h"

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

/* In the child every entry point refuses with CN_ERR_FORKED and touches nothing, cn_open included; the parent goes on
 * with the same handles. */
CN_TEST(u_api_fork)
{
    os_sim_reset(7);
    const cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                     .struct_size = sizeof options, .memory_limit = 32ull << 20, .threads = 2};
    const char path[] = "C:\\fork.cndb", other[] = "C:\\other.cndb", text[] = "CREATE (:A {i: 1})";
    cn_db db, db2;
    cn_conn conn, conn2;
    cn_stmt stmt, stmt2;
    cn_result result;
    CN_CHECK(cn_open(path, strlen(path), &options, &db, nullptr) == CN_OK);
    CN_CHECK(cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);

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

    os_sim_fork_child(false);
    cn_status first = run(stmt), second = run(stmt);
    if (first != CN_OK || second != CN_OK) printf("  parent: %u then %u\n", (unsigned)first, (unsigned)second);
    CN_CHECK(first == CN_OK && second == CN_OK);
    CN_CHECK(cn_db_health(db, &health) == CN_OK && health.halted == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
}
