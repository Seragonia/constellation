/* In-memory databases over the real engine: separate per open, held in the temp file, gone at close. */
#include "engine_test.h"

#include "os_internal.h"

/* The number of entries in dir, "." and ".." aside. */
static uint32_t entries(const char *dir)
{
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s/*", dir);
    WIN32_FIND_DATAA found;
    HANDLE find = FindFirstFileA(pattern, &found);
    if (find == INVALID_HANDLE_VALUE) return 0;
    uint32_t n = 0;
    do n += strcmp(found.cFileName, ".") != 0 && strcmp(found.cFileName, "..") != 0;
    while (FindNextFileA(find, &found));
    FindClose(find);
    return n;
}

static int64_t count_of(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    int64_t got = -1;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return -1;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        if (cn_result_next(result, &batch, nullptr) == CN_OK) {
            if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) got = value.u.i64;
            cn_batch_release(batch);
        }
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return got;
}

/* Creates n nodes, each with an 8,000-byte string, in one statement. */
static cn_status load(cn_conn conn, uint32_t n)
{
    static char text[8200];
    memset(text, 0, sizeof text);
    int k = snprintf(text, sizeof text, "UNWIND range(1, %u) AS i CREATE (:N {i: i, s: i + '", n);
    memset(text + k, 'x', 8000);
    memcpy(text + k + 8000, "'})", 4);
    return exec_text(conn, text);
}

/* A null path, an empty path and ":memory:" are three separate databases in the temp directory, gone at close; a
 * graph ten times the memory limit is loaded and read through the temp file; temp_max_bytes fails a load cleanly. */
CN_TEST(u_api_in_memory)
{
    char dir[MAX_PATH];
    snprintf(dir, sizeof dir, "%s/inmem_%lu", CN_SCRATCH_DIR, GetCurrentProcessId());
    CreateDirectoryA(CN_SCRATCH_DIR, nullptr);
    CreateDirectoryA(dir, nullptr);
    cn_open_options options = {.struct_size = sizeof options,
                               .memory_limit = 32ull << 20,
                               .threads = 2,
                               .temp_dir = dir,
                               .temp_dir_len = strlen(dir)};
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
    CN_CHECK(entries(dir) != 0);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(count_of(conn[i], "MATCH (a:A) RETURN count(a)") == i + 1);

    // Ten times the memory limit: 40 loads of 1,000 nodes of 8 KB, read back.
    for (uint32_t i = 0; i < 40; i++) CN_CHECK(load(conn[0], 1000) == CN_OK);
    CN_CHECK(count_of(conn[0], "MATCH (n:N) RETURN count(n)") == 40000);
    CN_CHECK(count_of(conn[0], "MATCH (n:N) WHERE n.i = 777 RETURN sum(size(n.s))") == 40 * 8003);
    os_counters_read(&after);
    CN_CHECK(after.calls[OS_CALL_SYNC] == before.calls[OS_CALL_SYNC]); // nothing of an in-memory database is synced
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(cn_disconnect(conn[i]) == CN_OK);
        CN_CHECK(cn_close(db[i]) == CN_OK);
    }
    CN_CHECK(entries(dir) == 0);

    // Past temp_max_bytes a load fails with CN_ERR_TEMP_FULL and the database stays usable.
    options.temp_max_bytes = 24ull << 20;
    CN_CHECK(cn_open(nullptr, 0, &options, &db[0], nullptr) == CN_OK);
    CN_CHECK(cn_connect(db[0], &conn[0], nullptr) == CN_OK);
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < 20 && status == CN_OK; i++) status = load(conn[0], 500);
    CN_CHECK(status == CN_ERR_TEMP_FULL);
    CN_CHECK(count_of(conn[0], "MATCH (n:N) RETURN count(n)") >= 0);
    CN_CHECK(cn_disconnect(conn[0]) == CN_OK && cn_close(db[0]) == CN_OK);
    CN_CHECK(entries(dir) == 0);
    RemoveDirectoryA(dir);
}
