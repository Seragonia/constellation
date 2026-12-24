/* u_api_drain_disk_full: a drain that found the disk full shuts out writers; once space is back, a writer's next begin
 * on the same handles gets through with no commit and no internal call to restart the drain. */
#include "sim_test.h"

extern cn_status store_drain_test_fail;

enum : uint32_t { NODES = 8000, PAD = 600, CYCLES_MAX = 8, BEGINS_MAX = 1000 };

static char text[PAD + 128];

/* Every node's pad set to PAD copies of c: one version more of each in the delta. */
static cn_status rewrite(cn_conn conn, char c)
{
    int at = snprintf(text, sizeof text, "MATCH (n:R) SET n.pad = '");
    memset(text + at, c, PAD);
    snprintf(text + at + PAD, sizeof text - (size_t)at - PAD, "'");
    return run(conn, text);
}

CN_TEST(u_api_drain_disk_full)
{
    os_sim_reset(31);
    const cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options, .memory_limit = 32ull << 20, .threads = 2};
    const char path[] = "C:\\full.cndb";
    cn_db db;
    cn_conn conn, holder;
    uint64_t bytes = 0, cap = 0, tasks = 0;
    CN_CHECK(cn_open(path, strlen(path), &options, &db, nullptr) == CN_OK);
    CN_CHECK(cn_connect(db, &conn, nullptr) == CN_OK && cn_connect(db, &holder, nullptr) == CN_OK);
    snprintf(text, sizeof text, "UNWIND range(1, %u) AS i CREATE (:R {k: i})", NODES);
    CN_CHECK(run(conn, text) == CN_OK);
    // A read-write transaction holds the horizon, so drains fold nothing while the delta grows past twice its cap.
    CN_CHECK(cn_begin(holder, 0, nullptr) == CN_OK && run(holder, "MATCH (n:R) RETURN count(n)") == CN_OK);
    for (uint32_t cycle = 0; cycle < CYCLES_MAX && bytes <= 2 * cap; cycle++) {
        CN_CHECK(rewrite(conn, (char)('a' + cycle)) == CN_OK && maint_idle(db));
        CN_CHECK(api_db_delta(db, &bytes, &cap, &tasks) == CN_OK);
    }
    CN_CHECK(bytes > 2 * cap);
    CN_CHECK(cn_rollback(holder) == CN_OK);
    // The commit starts a drain whose first step finds the disk full: it shuts the gate with that error and ends.
    store_drain_test_fail = CN_ERR_DISK_FULL;
    CN_CHECK(run(conn, "MATCH (n:R {k: 1}) SET n.k = 1") == CN_OK && maint_idle(db));
    CN_CHECK(store_drain_test_fail == CN_OK && cn_begin(conn, 0, nullptr) == CN_ERR_DISK_FULL);
    // Space is back: a refused begin starts the drain again, and a later one begins once the delta is below its cap.
    cn_status status = CN_ERR_DISK_FULL;
    for (uint32_t i = 0; i < BEGINS_MAX && status != CN_OK; i++) {
        status = cn_begin(conn, 0, nullptr);
        CN_CHECK(status == CN_OK || status == CN_ERR_DISK_FULL || status == CN_ERR_BUSY);
        if (status != CN_OK) CN_CHECK(maint_idle(db));
    }
    if (status != CN_OK) printf("  begin: %u\n", (unsigned)status);
    CN_CHECK(status == CN_OK && run(conn, "MATCH (n:R {k: 2}) SET n.k = 2") == CN_OK);
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_OK);
    CN_CHECK(cn_disconnect(holder) == CN_OK && cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
}
