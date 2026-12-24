/* In-memory databases over the real engine: separate for each open, held in the temp file, and gone at close. */
#include "engine_test.h"

#include "ckpt.h"
#include "os_internal.h"
#include "tmp.h"
#include <stdlib.h>

/* The number of entries in dir (aside from "." and ".."). */
static uint32_t entries(const char *dir)
{
    return cn_test_entries(dir, "", true, nullptr, 0) + cn_test_entries(dir, "", false, nullptr, 0);
}

/* Creates n nodes in one statement, each with a string of its number then 900 bytes. Strings this short stay inline,
 * which loads much faster than large values in a debug build. */
static cn_status load(cn_conn conn, uint32_t n)
{
    static char text[1100];
    memset(text, 0, sizeof text);
    int k = snprintf(text, sizeof text, "UNWIND range(1, %u) AS i CREATE (:N {i: i, s: i + '", n);
    memset(text + k, 'x', 900);
    memcpy(text + k + 900, "'})", 4);
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error error = {0};
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) cn_batch_release(batch);
        if (status == CN_EOF) status = CN_OK;
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    if (status != CN_OK && status != CN_ERR_TEMP_FULL) printf("  load: %s\n", cn_error_message(&error));
    return status;
}

/* A null path, an empty path and ":memory:" are three separate databases in the temp directory, gone at close. A graph
 * ten times the memory limit is loaded and read through the temp file. temp_max_bytes fails a load cleanly. */
CN_TEST(u_api_in_memory)
{
    char dir[CN_TEST_PATH];
    snprintf(dir, sizeof dir, "%s/inmem_%lu", CN_SCRATCH_DIR, cn_test_pid());
    cn_test_mkdir(CN_SCRATCH_DIR);
    cn_test_mkdir(dir);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 32ull << 20,
                               .threads = 2,
                               .temp_dir = dir,
                               .temp_dir_len = strlen(dir)};
    // A crashed in-memory database: its directory, its owner record with no opener left, and a file in it.
    static char dead[CN_TEST_PATH], file[CN_TEST_PATH];
    snprintf(dead, sizeof dead, "%s/cn-%032d-%032d", dir, 7, 9);
    CN_CHECK(cn_test_mkdir(dead));
    uint8_t record[64] = {[15] = 7, [31] = 9};
    for (uint32_t i = 0; i < 2; i++) {
        snprintf(file, sizeof file, "%s/%s", dead, i == 0 ? "owner" : "data");
        FILE *made = fopen(file, "wbx");
        CN_CHECK(made != nullptr);
        const bool put = i == 1 || fwrite(record, 1, sizeof record, made) == sizeof record;
        CN_CHECK(fclose(made) == 0 && put);
    }
    const char *paths[3] = {nullptr, "", ":memory:"};
    struct os_counters before, after;
    os_counters_read(&before);
    cn_db db[3];
    cn_conn conn[3];
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(cn_open(paths[i], paths[i] == nullptr ? 0 : strlen(paths[i]), &options, &db[i], nullptr) == CN_OK);
        CN_CHECK(cn_connect(db[i], &conn[i], nullptr) == CN_OK);
        char text[64];
        snprintf(text, sizeof text, "UNWIND range(1, %u) AS i CREATE (:A)", i + 1);
        CN_CHECK(exec_text(conn[i], text) == CN_OK);
    }
    CN_CHECK(!cn_test_exists(dead)); // the first open swept it
    CN_CHECK(entries(dir) == 3);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(query_i64(conn[i], "MATCH (a:A) RETURN count(a)") == i + 1);

    // Ten times the memory limit: 36 loads of 10,000 nodes of about 900 bytes, read back.
    for (uint32_t i = 0; i < 36; i++) {
        cn_status loaded = load(conn[0], 10000);
        if (loaded != CN_OK) printf("  load %u of 10,000 nodes: status %u\n", i, (unsigned)loaded);
        CN_CHECK(loaded == CN_OK);
    }
    CN_CHECK(query_i64(conn[0], "MATCH (n:N) RETURN count(n)") == 360000);
    CN_CHECK(query_i64(conn[0], "MATCH (n:N) WHERE n.i = 777 RETURN sum(size(n.s))") == 36 * 903);
    os_counters_read(&after);
    CN_CHECK(after.calls[OS_CALL_SYNC] == before.calls[OS_CALL_SYNC]); // nothing of an in-memory database is synced
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(cn_disconnect(conn[i]) == CN_OK);
        CN_CHECK(cn_close(db[i]) == CN_OK);
    }
    CN_CHECK(entries(dir) == 0);

    // Past temp_max_bytes, a load fails with CN_ERR_TEMP_FULL and the database stays usable.
    options.temp_max_bytes = 24ull << 20;
    CN_CHECK(cn_open(nullptr, 0, &options, &db[0], nullptr) == CN_OK);
    CN_CHECK(cn_connect(db[0], &conn[0], nullptr) == CN_OK);
    cn_status status = CN_OK;
    uint32_t loads = 0;
    for (; loads < 100 && status == CN_OK; loads++) status = load(conn[0], 5000);
    if (status != CN_ERR_TEMP_FULL) printf("  load %u of 5,000 nodes: status %u\n", loads, (unsigned)status);
    CN_CHECK(status == CN_ERR_TEMP_FULL);
#ifdef CKPT_TEMP_SHARES_FILE
    // One budget for the file and the temp streams together, with the file's bytes counted in temp_bytes.
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    CN_CHECK(cn_memory_stats(db[0], &stats) == CN_OK);
    CN_CHECK(stats.temp_bytes <= options.temp_max_bytes && stats.temp_bytes >= options.temp_max_bytes / 2);
#endif
    CN_CHECK(query_i64(conn[0], "MATCH (n:N) RETURN count(n)") >= 0);
    CN_CHECK(cn_disconnect(conn[0]) == CN_OK && cn_close(db[0]) == CN_OK);
    CN_CHECK(entries(dir) == 0);
    cn_test_rmdir(dir);
}

CN_TEST(u_api_in_memory_cwd)
{
    char old[CN_TEST_PATH], dir[CN_TEST_PATH];
    CN_CHECK(cn_test_cwd(old, sizeof old));
    scratch_path(dir, sizeof dir, "cwd");
    CN_CHECK(cn_test_mkdir(dir) && cn_test_chdir(dir));
    cn_open_options opts = {
        .struct_size = sizeof opts, .busy_timeout_ms = UINT32_MAX, .memory_limit = 64ull << 20, .threads = 2};
    cn_db db;
    cn_conn conn;
    bool ok = cn_open(nullptr, 0, &opts, &db, nullptr) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK &&
              exec_text(conn, "CREATE (:A)") == CN_OK && entries(".") == 0;
    CN_CHECK(cn_test_chdir(old));
    CN_CHECK(cn_close(db) == CN_OK && cn_test_rmdir(dir) && ok);
}

CN_TEST(u_api_temp_cap_floor)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "cap_floor");
    cn_db db;
    cn_error error;
    cn_open_options opts = {.struct_size = sizeof opts,
                            .busy_timeout_ms = UINT32_MAX,
                            .threads = 2,
                            .memory_limit = 64ull << 20,
                            .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                            .temp_max_bytes = 100000};
    CN_CHECK(cn_open(path, strlen(path), &opts, &db, &error) == CN_ERR_ARGUMENT);
    const char *msg = cn_error_message(&error);
    CN_CHECK(strstr(msg, "temp_max_bytes") && strstr(msg, "minimum"));
    opts.temp_max_bytes = strtoull(msg + strcspn(msg, "0123456789"), nullptr, 10);
    CN_CHECK(opts.temp_max_bytes >= 8 * TMP_EXTENT_BYTES && opts.temp_max_bytes % (2 * TMP_EXTENT_BYTES) == 0);
    CN_CHECK(cn_open(path, strlen(path), &opts, &db, &error) == CN_OK);
    cn_conn conn[4];
    cn_stmt stmt[4];
    cn_result result[4];
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(cn_connect(db, &conn[i], nullptr) == CN_OK);
        CN_CHECK(cn_prepare(conn[i], CN_LANG_OPENCYPHER, "RETURN 1", 8, 0, &stmt[i], nullptr) == CN_OK);
        CN_CHECK(cn_execute(stmt[i], &result[i], nullptr) == CN_OK);
    }
    for (uint32_t i = 0; i < 4; i++) {
        cn_batch batch;
        cn_value value;
        CN_CHECK(cn_result_next(result[i], &batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.u.i64 == 1 && cn_batch_release(batch) == CN_OK);
        CN_CHECK(cn_result_close(result[i]) == CN_OK && cn_stmt_close(stmt[i]) == CN_OK &&
                 cn_disconnect(conn[i]) == CN_OK);
    }
    CN_CHECK(cn_close(db) == CN_OK && cn_test_remove(path));
}

/* The blocks past the file pool's first: those from the runtime's memory account, returned, and those the OS gave, in
 * *from_os. */
static uint32_t sourced_blocks(uint32_t *from_os)
{
    uint32_t sourced = 0;
    *from_os = 0;
    for (struct os_pool_block *block = atomic_load(&os_state.file_pool.first.next); block != nullptr;
         block = atomic_load(&block->next))
        block->sourced ? sourced++ : (*from_os)++;
    return sourced;
}

CN_TEST(u_api_file_pool_budget)
{
    // 32 in-memory databases hold more files than the first block of the OS layer's file pool: the blocks past it are
    // slabs of the runtime's memory account, and the runtime's end gives every one back.
    enum { HELD = 32 };
    static cn_db held[HELD];
    const cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options};
    uint32_t os_before = 0, os_during = 0, os_after = 0;
    CN_CHECK(sourced_blocks(&os_before) == 0);
    for (uint32_t i = 0; i < HELD; i++) CN_CHECK(cn_open(nullptr, 0, &options, &held[i], nullptr) == CN_OK);
    const uint32_t during = sourced_blocks(&os_during);
    for (uint32_t i = 0; i < HELD; i++) CN_CHECK(cn_close(held[i]) == CN_OK);
    const uint32_t after = sourced_blocks(&os_after);
    CN_CHECK(during != 0 && os_during == os_before && after == 0 && os_after == os_before);
}
