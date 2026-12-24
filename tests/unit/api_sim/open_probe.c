/* u_api_open_slot_reads, u_api_create_file_limit: what cn_open reads before it trusts a file, and how far a creation
 * may grow it, on os_sim. */
#include "cn_test.h"
#include "constellation.h"
#include "os_sim.h"

#include <string.h>

static const cn_open_options base = {
    .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof base, .memory_limit = 32ull << 20, .threads = 2};

static cn_status open_at(const char *path, const cn_open_options *options, cn_db *out)
{
    return cn_open(path, strlen(path), options, out, nullptr);
}

static int64_t count_nodes(cn_db database)
{
    static const char text[] = "MATCH (n) RETURN count(n)";
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    int64_t got = -1;
    if (cn_connect(database, &conn, nullptr) != CN_OK) return -1;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, nullptr) == CN_OK) {
        if (cn_execute(stmt, &result, nullptr) == CN_OK) {
            if (cn_result_next(result, &batch, nullptr) == CN_OK) {
                if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) got = value.u.i64;
                cn_batch_release(batch);
            }
            cn_result_close(result);
        }
        cn_stmt_close(stmt);
    }
    (void)cn_disconnect(conn);
    return got;
}

/* The slot reads that give the open its db_id follow recovery's rule: each slot is tried twice and a healthy slot
 * stands for an unreadable one. With both slots unreadable the open fails and writes nothing. */
CN_TEST(u_api_open_slot_reads)
{
    static const char path[] = "C:\\probe.cndb";
    os_sim_reset(17);
    cn_db database;
    CN_CHECK(open_at(path, &base, &database) == CN_OK && cn_close(database) == CN_OK);
    // Reads 1 and 2 are slot A, 3 slot B; recovery then reads A twice more when it fails, and B.
    static const uint64_t failing[4][4] = {{1}, {1, 2}, {1, 2, 4, 5}, {1}};
    for (uint32_t c = 0; c < 4; c++) {
        uint64_t reads = os_sim_calls(OS_SIM_CALL_READ);
        for (uint32_t i = 0; i < 4 && failing[c][i] != 0; i++)
            os_sim_fail_nth(OS_SIM_CALL_READ, reads + failing[c][i], OS_SIM_FAIL, CN_ERR_IO, c == 3);
        uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE), resizes = os_sim_calls(OS_SIM_CALL_RESIZE);
        cn_status status = open_at(path, &base, &database);
        os_sim_fail_clear();
        if (c == 3) {
            CN_CHECK(status == CN_ERR_IO);
            CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes && os_sim_calls(OS_SIM_CALL_RESIZE) == resizes);
            continue;
        }
        CN_CHECK(status == CN_OK);
        cn_recovery_info info = {.struct_size = sizeof info};
        CN_CHECK(cn_db_recovery_info(database, &info) == CN_OK);
        CN_CHECK(c < 2 ? info.slot_used == 0 && !info.slots_repaired : info.slot_used == 1 && info.slots_repaired);
        CN_CHECK(count_nodes(database) == 0 && cn_close(database) == CN_OK);
    }
    CN_CHECK(open_at(path, &base, &database) == CN_OK && count_nodes(database) == 0 && cn_close(database) == CN_OK);
}

/* One creation under max_file_bytes; *peak is the largest size any resize of the database file asked for. */
static cn_status create_capped(uint64_t log_bytes, uint64_t cap, uint64_t *peak)
{
    os_sim_reset(23);
    cn_open_options options = base;
    options.log_bytes = log_bytes;
    options.max_file_bytes = cap;
    cn_db database;
    cn_status status = open_at("C:\\capped.cndb", &options, &database);
    *peak = os_sim_resize_peak();
    if (status == CN_OK) status = cn_close(database);
    return status;
}

/* No resize of a creation passes max_file_bytes, whether the creation then fails or not. */
CN_TEST(u_api_create_file_limit)
{
    uint64_t peak = 0;
    CN_CHECK(create_capped(8ull << 20, 1ull << 20, &peak) == CN_ERR_DISK_FULL && peak == 0);
    // With the smallest log, the layout ends at 786,432 bytes: a limit there leaves no page beyond it.
    const uint64_t layout = 786432, page = 4096;
    CN_CHECK(create_capped(262144, layout, &peak) == CN_ERR_DISK_FULL && peak == 0);
    uint64_t low = layout, high = layout + (64ull << 20);
    CN_CHECK(create_capped(262144, high, &peak) == CN_OK && peak <= high);
    while (high - low > page) {
        uint64_t mid = low + (high - low) / page / 2 * page;
        cn_status status = create_capped(262144, mid, &peak);
        CN_CHECK((status == CN_OK || status == CN_ERR_DISK_FULL) && peak <= mid);
        *(status == CN_OK ? &high : &low) = mid;
        if (*failed) return;
    }
    CN_CHECK(create_capped(262144, high - page, &peak) == CN_ERR_DISK_FULL && peak <= high - page);
    CN_CHECK(create_capped(262144, high, &peak) == CN_OK && peak <= high);
    CN_CHECK(create_capped(262144, high + page, &peak) == CN_OK && peak <= high + page);
}
