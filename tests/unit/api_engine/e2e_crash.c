/* Crash recovery end to end. A child process commits autocommit writes, then ends without a close, either right after a
 * commit or from a second thread while a commit may be in flight. The parent reopens the database and checks that every
 * acknowledged commit is there, that the rows form an unbroken run from 1, and that the full cn_check is clean. The
 * database then takes a new write and reads it back. */
#include "engine_test.h"

#include <errno.h>
#include <stdlib.h>

enum : uint32_t {
    CRASH_EXIT = 7,
    CHILD_ERROR_EXIT = 8,
    VARIANTS = 10,
    TIMED_FROM = 5,
    PAD = 200,
    DONE_MAX = 1u << 20,
    LOG_BYTES = 262144,
};

enum { PLAIN, INDEXES, FULLTEXT, BUILD };
static const char env_schema[] = "CN_E2E_SCHEMA";
static const char fulltext[] = "CREATE FULLTEXT INDEX pads FOR (n:T) ON EACH [n.pad]";
static const char env_child[] = "CN_E2E_CRASH_CHILD";
static const char env_kill_after[] = "CN_E2E_CRASH_KILL_AFTER";
static const char env_timed_ms[] = "CN_E2E_CRASH_TIMED_MS";
static const char test_id[] = "u_api_e2e_crash_commits";

static cn_error error;
static char done_bytes[DONE_MAX];

enum : uint32_t { TEXT_MAX = 1u << 12 };

static char got[TEXT_MAX];
static size_t got_len;

static void put(const char *bytes, size_t n)
{
    if (n > sizeof got - 1 - got_len) n = sizeof got - 1 - got_len;
    memcpy(got + got_len, bytes, n);
    got_len += n;
    got[got_len] = 0;
}

/* Runs text and keeps its rows in got: scalar cells joined by ',', rows ended by ';', null as '-'. */
static cn_status run(cn_conn conn, uint32_t lang, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    got_len = 0;
    got[0] = 0;
    cn_status status = cn_prepare(conn, lang, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        uint32_t n_cols = 0;
        cn_result_column_count(result, &n_cols);
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
            uint32_t rows = 0;
            cn_batch_rows(batch, &rows);
            for (uint32_t row = 0; row < rows; row++)
                for (uint32_t col = 0; col < n_cols; col++) {
                    cn_value value;
                    char buf[256];
                    uint32_t n = 0;
                    uint8_t done = 0;
                    if (cn_batch_value(batch, col, row, &value) == CN_OK && value.type == CN_TYPE_NULL)
                        put("-", 1);
                    else if (cn_value_text(&value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) == CN_OK && done)
                        put(buf, n);
                    else
                        put("?", 1);
                    put(col + 1 == n_cols ? ";" : ",", 1);
                }
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

static bool query_ok(cn_conn conn, const char *text)
{
    const cn_status status = run(conn, CN_LANG_OPENCYPHER, text);
    if (status != CN_OK) printf("  %.300s\n  status %u %s\n", text, status, cn_error_message(&error));
    return status == CN_OK;
}

static bool close_at(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && cn_test_remove(path);
}

static cn_status open_db(const char *path, uint64_t log_bytes, cn_db *database)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 128ull << 20,
                               .threads = 2,
                               .log_bytes = log_bytes};
    return cn_open(path, strlen(path), &options, database, &error);
}

static void done_path_of(char *out, size_t cap, const char *path)
{
    snprintf(out, cap, "%s.done", path);
}

static uint32_t env_u32(const char *name)
{
    return (uint32_t)strtoul(cn_test_env(name), nullptr, 10);
}

static uint32_t kill_build(void *)
{
    cn_test_crash(CRASH_EXIT);
}

static uint32_t timed_ms;
static cn_test_event *fifth_commit;

/* Ends the child from a second thread, timed_ms after the fifth acknowledged commit, while the next one may run. */
static int kill_mid_commit(void *)
{
    cn_test_event_wait(fifth_commit, UINT32_MAX);
    cn_test_sleep(timed_ms);
    cn_test_crash(CRASH_EXIT);
}

/* The child: commits one row per statement, appends each acknowledged k to the side file, and dies at its kill
 * point. */
[[noreturn]] static void child_run(const char *path)
{
    const uint32_t kill_after = env_u32(env_kill_after);
    timed_ms = env_u32(env_timed_ms);
    char done[CN_TEST_PATH + 8];
    done_path_of(done, sizeof done, path);
    cn_db database;
    cn_conn conn;
    uint32_t schema = env_u32(env_schema);
    if (open_db(path, schema ? 0 : LOG_BYTES, &database) != CN_OK || cn_connect(database, &conn, nullptr) != CN_OK)
        cn_test_crash(CHILD_ERROR_EXIT);
    if (schema == BUILD) {
        if (!query_ok(conn, "UNWIND range(1, 10000) AS i CREATE (:T {pad: 'word' + i})") ||
            cn_conn_set_interrupt(conn, 1, kill_build, nullptr) != CN_OK)
            cn_test_crash(CHILD_ERROR_EXIT);
        (void)query_ok(conn, fulltext);
        cn_test_crash(CHILD_ERROR_EXIT);
    }
    if (schema == INDEXES) {
        // With only 500 rows, a label scan costs less than a seek.
        if (!query_ok(conn, "UNWIND range(1, 5500) AS i CREATE (:T {k: -i})") ||
            !query_ok(conn, "CREATE INDEX k_idx FOR (n:T) ON (n.k)") ||
            !query_ok(conn, "CREATE CONSTRAINT unique_k FOR (n:T) REQUIRE n.k IS UNIQUE"))
            cn_test_crash(CHILD_ERROR_EXIT);
    }
    if (schema && !query_ok(conn, fulltext)) cn_test_crash(CHILD_ERROR_EXIT);
    FILE *file = fopen(done, "wb");
    if (file == nullptr) cn_test_crash(CHILD_ERROR_EXIT);
    if (timed_ms != 0) {
        fifth_commit = cn_test_event_new();
        if (fifth_commit == nullptr || cn_test_thread_start(kill_mid_commit, nullptr) == nullptr)
            cn_test_crash(CHILD_ERROR_EXIT);
    }
    char pad[PAD + 1];
    memset(pad, 'x', PAD);
    pad[PAD] = 0;
    char text[PAD + 64], line[16];
    for (uint32_t k = 1;; k++) {
        if (schema) snprintf(pad, sizeof pad, "w%u common été", k);
        snprintf(text, sizeof text, "CREATE (:T {k: %u, pad: '%s'})", k, pad);
        if (exec_text(conn, text) != CN_OK) cn_test_crash(CHILD_ERROR_EXIT);
        const int n = snprintf(line, sizeof line, "%u\n", k);
        // Flushed to the OS, which keeps it when the process dies.
        if (fwrite(line, 1, (size_t)n, file) != (size_t)n || fflush(file) != 0) cn_test_crash(CHILD_ERROR_EXIT);
        if (k == 5 && fifth_commit != nullptr) cn_test_event_set(fifth_commit);
        if (kill_after != 0 && k == kill_after) {
            if (schema && query_i64(conn, "CALL fts.count('pads', 'été') YIELD count RETURN count") != k)
                cn_test_crash(CHILD_ERROR_EXIT);
            cn_test_crash(CRASH_EXIT);
        }
    }
}

/* Starts this program as the child on the database path and waits for it; false if it could not start. */
static bool run_child(const char *path, uint32_t kill_after, uint32_t delay_ms, uint32_t *code)
{
    char value[32];
    cn_test_set_env(env_child, path);
    snprintf(value, sizeof value, "%u", kill_after);
    cn_test_set_env(env_kill_after, value);
    snprintf(value, sizeof value, "%u", delay_ms);
    cn_test_set_env(env_timed_ms, delay_ms == 0 ? nullptr : value);
    const bool finished = cn_test_child_wait(test_id, UINT32_MAX, code, nullptr);
    cn_test_set_env(env_child, nullptr);
    cn_test_set_env(env_kill_after, nullptr);
    cn_test_set_env(env_timed_ms, nullptr);
    return finished;
}

/* The side file holds 1, 2, ... with one number per line and one line per acknowledged commit. A missing file holds
 * none. */
static bool acknowledged(const char *done_path, uint64_t *count)
{
    *count = 0;
    FILE *file = fopen(done_path, "rb");
    if (file == nullptr) return errno == ENOENT;
    const size_t bytes = fread(done_bytes, 1, DONE_MAX, file);
    const bool got_bytes = !ferror(file) && bytes < DONE_MAX;
    fclose(file);
    if (!got_bytes) return false;
    uint64_t value = 0, lines = 0;
    bool in_line = false;
    for (size_t i = 0; i < bytes; i++) {
        const char c = done_bytes[i];
        if (c == '\n') {
            if (!in_line || value != lines + 1) return false;
            lines++;
            value = 0;
            in_line = false;
        } else if (c >= '0' && c <= '9') {
            value = value * 10 + (uint64_t)(c - '0');
            in_line = true;
        } else {
            return false;
        }
    }
    *count = lines;
    return true;
}

/* Reads the cells of the one row in got: integers, or null for '-'. */
static bool parse_row(int64_t *cells, bool *is_null, uint32_t n)
{
    const char *p = got;
    for (uint32_t i = 0; i < n; i++) {
        is_null[i] = *p == '-';
        if (is_null[i]) {
            cells[i] = 0;
            p++;
        } else {
            char *end = nullptr;
            cells[i] = strtoll(p, &end, 10);
            if (end == p) return false;
            p = end;
        }
        if (*p != (i + 1 == n ? ';' : ',')) return false;
        p++;
    }
    return true;
}

static void print_rows(cn_batch batch, uint32_t n, uint32_t cols)
{
    for (uint32_t row = 0; row < n; row++) {
        printf("  problem:");
        for (uint32_t col = 0; col < cols; col++) {
            cn_value value;
            char buf[256];
            uint32_t len = 0;
            uint8_t done = 0;
            if (cn_batch_value(batch, col, row, &value) != CN_OK)
                printf(" ?");
            else if (value.type == CN_TYPE_NULL)
                printf(" -");
            else if (cn_value_text(&value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &len, &done) == CN_OK && done)
                printf(" %.*s", (int)len, buf);
            else
                printf(" ?");
        }
        printf("\n");
    }
}

/* Prints every problem row of the full check and returns how many there are. *ok is false if the check did not run. */
static uint32_t check_problems(cn_conn conn, bool *ok)
{
    cn_result report;
    cn_batch batch;
    uint32_t rows = 0, cols = 0;
    cn_status status = cn_check(conn, CN_CHECK_FULL, &report, &error);
    *ok = status == CN_OK;
    if (!*ok) {
        printf("  cn_check: status %u %s\n", status, cn_error_message(&error));
        return 0;
    }
    cn_result_column_count(report, &cols);
    while ((status = cn_result_next(report, &batch, &error)) == CN_OK) {
        uint32_t n = 0;
        if (cn_batch_rows(batch, &n) == CN_OK) {
            print_rows(batch, n, cols);
            rows += n;
        }
        cn_batch_release(batch);
    }
    *ok = status == CN_EOF && cn_result_close(report) == CN_OK;
    return rows;
}

/* A process that dies after a commit or during one leaves every acknowledged commit, no hole in the rows, a clean
 * cn_check, and a database that takes a new write. */
CN_TEST(u_api_e2e_crash_commits)
{
    if (cn_test_env(env_child)[0] != 0) child_run(cn_test_env(env_child));

    char path[CN_TEST_PATH], done[CN_TEST_PATH + 8];
    scratch_path(path, sizeof path, "e2e_crash");
    done_path_of(done, sizeof done, path);
    for (uint32_t v = 0; v < VARIANTS; v++) {
        cn_test_remove(path);
        cn_test_remove(done);
        const bool timed = v >= TIMED_FROM;
        const uint32_t kill_after = timed ? 0 : 20u + v;
        const uint32_t delay_ms = timed ? v * 7 : 0;
        uint32_t code = 0;
        const bool finished = run_child(path, kill_after, delay_ms, &code);
        if (!finished || code != CRASH_EXIT)
            printf("  variant %u: finished %d, exit code %lu\n", v, finished, (unsigned long)code);
        CN_CHECK(finished && code == CRASH_EXIT);

        uint64_t acked = 0;
        CN_CHECK(acknowledged(done, &acked));

        cn_db database;
        cn_conn conn;
        const cn_status opened = open_db(path, 0, &database);
        if (opened != CN_OK) printf("  reopen: status %u %s\n", opened, cn_error_message(&error));
        CN_CHECK(opened == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);

        CN_CHECK(query_ok(conn, "MATCH (t:T) RETURN count(*), min(t.k), max(t.k), sum(t.k)"));
        int64_t c[4];
        bool is_null[4];
        const bool parsed = parse_row(c, is_null, 4);
        if (!parsed) printf("  variant %u: unreadable row %s\n", v, got);
        CN_CHECK(parsed);
        const int64_t count = c[0];
        const bool shape = !is_null[0] && count >= 0 &&
                           (count == 0 ? is_null[1] && is_null[2] && !is_null[3] && c[3] == 0
                                       : !is_null[1] && c[1] == 1 && !is_null[2] && c[2] == count && !is_null[3] &&
                                             c[3] == count * (count + 1) / 2);
        if (!shape) printf("  variant %u: rows %s, acknowledged %llu\n", v, got, (unsigned long long)acked);
        CN_CHECK(shape);
        const bool between = acked <= (uint64_t)count && (uint64_t)count <= acked + 1;
        if (!between) printf("  variant %u: rows %s, acknowledged %llu\n", v, got, (unsigned long long)acked);
        CN_CHECK(between);

        bool report_ok = false;
        const uint32_t problems = check_problems(conn, &report_ok);
        if (problems != 0) printf("  variant %u: cn_check reported %u problem rows\n", v, problems);
        CN_CHECK(report_ok && problems == 0);

        char text[128], want[64];
        snprintf(text, sizeof text, "CREATE (:T {k: %lld})", (long long)(count + 1));
        CN_CHECK(query_ok(conn, text));
        CN_CHECK(query_ok(conn, "MATCH (t:T) RETURN count(*), max(t.k)"));
        snprintf(want, sizeof want, "%lld,%lld;", (long long)(count + 1), (long long)(count + 1));
        if (strcmp(got, want) != 0) printf("  read back: rows %s, want %s\n", got, want);
        CN_CHECK(strcmp(got, want) == 0);

        CN_CHECK(close_at(path, database, conn));
        CN_CHECK(cn_test_remove(done));
    }
}

static bool crash_schema(const char *path, uint32_t schema, uint32_t commits)
{
    char value[16], done[CN_TEST_PATH + 8];
    snprintf(value, sizeof value, "%u", schema);
    cn_test_set_env(env_schema, value);
    uint32_t code;
    bool ok = run_child(path, commits, 0, &code) && code == CRASH_EXIT;
    cn_test_set_env(env_schema, nullptr);
    if (!ok || schema == BUILD) return ok;
    done_path_of(done, sizeof done, path);
    uint64_t count;
    return acknowledged(done, &count) && count == commits && cn_test_remove(done);
}

CN_TEST(u_api_e2e_crash_indexes)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "crash_indexes");
    CN_CHECK(crash_schema(path, INDEXES, 500));
    for (uint32_t pass = 0; pass < 2; pass++) {
        cn_db db;
        cn_conn conn;
        CN_CHECK(open_db(path, 0, &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
        struct cn_recovery_info info = {.struct_size = sizeof info};
        CN_CHECK(cn_db_recovery_info(db, &info) == CN_OK && (pass ? info.txns == 0 : info.txns > 0));
        CN_CHECK(query_ok(conn, "EXPLAIN MATCH (n:T {k: 250}) RETURN count(n)"));
        CN_CHECK(strstr(got, ",Seek,"));
        CN_CHECK(query_i64(conn, "MATCH (n:T {k: 250}) RETURN count(n)") == 1);
        CN_CHECK(exec_text(conn, "CREATE (:T {k: 250})") == CN_ERR_CONSTRAINT);
        CN_CHECK(query_i64(conn, "CALL fts.count('pads', 'w250') YIELD count RETURN count") == 1);
        bool ok;
        CN_CHECK(check_problems(conn, &ok) == 0 && ok);
        CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
    }
    CN_CHECK(cn_test_remove(path));
}

CN_TEST(u_api_e2e_crash_fulltext)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "crash_fulltext");
    CN_CHECK(crash_schema(path, FULLTEXT, 50));
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_db(path, 0, &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    const char *count = "CALL fts.count('pads', 'common') YIELD count RETURN count";
    CN_CHECK(query_i64(conn, count) == 50);
    CN_CHECK(query_i64(conn, "CALL fts.count('pads', 'été') YIELD count RETURN count") == 50);
    CN_CHECK(query_ok(conn, "MATCH (n:T {k: 10}) DETACH DELETE n") && query_i64(conn, count) == 49);
    CN_CHECK(close_at(path, db, conn));

    CN_CHECK(crash_schema(path, BUILD, 0));
    CN_CHECK(open_db(path, 0, &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(query_ok(conn, fulltext));
    CN_CHECK(query_i64(conn, "CALL fts.count('pads', 'word250') YIELD count RETURN count") == 1);
    CN_CHECK(close_at(path, db, conn));
}
