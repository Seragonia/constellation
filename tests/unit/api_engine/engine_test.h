/* Helpers of the api tests over real files: a scratch database path, opens, one statement run to its end, and the leak
 * check. Shared by the api_engine test files. */
#ifndef CN_API_ENGINE_TEST_H
#define CN_API_ENGINE_TEST_H

#include "cn_test.h"
#include "constellation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

cn_status check_rows(cn_conn conn, uint32_t level, uint32_t *rows);

/* A fresh database path for this process. No file of that name is left from an earlier run. */
static inline void scratch_path(char *out, size_t cap, const char *name)
{
    cn_test_mkdir(CN_SCRATCH_DIR);
    snprintf(out, cap, "%s/%s_%lu.cndb", CN_SCRATCH_DIR, name, cn_test_pid());
    cn_test_remove(out);
}

/* The smallest limit that cn_open accepts with N workers, read from the refusal of a smaller one. */
static inline uint64_t api_minimum_memory(uint32_t threads)
{
    char path[CN_TEST_PATH];
    cn_error error;
    cn_db database;
    scratch_path(path, sizeof path, "operators_smallest");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = 1u << 20,
                               .threads = threads};
    if (cn_open(path, strlen(path), &options, &database, &error) != CN_ERR_LIMIT_TOO_SMALL) return 0;
    const char *digits = strpbrk(cn_error_message(&error), "0123456789");
    cn_test_remove(path);
    return digits == nullptr ? 0 : strtoull(digits, nullptr, 10);
}

static inline cn_status db_open_at(const char *path, cn_db *out)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = 256ull << 20,
                               .threads = 2};
    return cn_open(path, strlen(path), &options, out, nullptr);
}

cn_status api_db_maint_busy(cn_db handle, bool *busy); /* api's test hook */

/* Waits for the end of the maintenance task, whose memory cn_memory_stats counts with the statements'. */
static inline bool maint_ended(cn_db database)
{
    bool busy = true;
    while (api_db_maint_busy(database, &busy) == CN_OK && busy) cn_test_sleep(1);
    return !busy;
}

/* Every handle under the database is closed. */
static inline bool all_closed(cn_db database)
{
    uint32_t counts[CN_KINDS];
    if (cn_db_open_handles(database, counts, CN_KINDS) != CN_OK) return false;
    for (uint32_t kind = CN_KIND_CONN; kind < CN_KINDS; kind++)
        if (counts[kind] != 0) return false;
    return true;
}

static inline int64_t query_i64(cn_conn conn, const char *text)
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

/* Runs one statement to its end and closes it. Returns the status of the first call that failed. */
static inline cn_status exec_text(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* A limit at which one statement's grant leaves too little memory for another. */
static inline cn_status one_grant_open(const char *path, uint32_t threads, cn_db *database)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = api_minimum_memory(threads) + 24 * 65536,
                               .threads = threads};
    return cn_open(path, strlen(path), &options, database, nullptr);
}

/* A statement that runs, with its whole grant, for as long as its host source makes it wait. */
struct holder {
    cn_conn conn;
    cn_stmt stmt;
    cn_test_thread *thread;
    cn_test_event *inside, *go;
    bool sent;
    cn_status status;
};

static inline cn_status holder_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    static const char rows[] = "id\n1\n";
    struct holder *h = ctx;
    *n = h->sent ? 0 : sizeof rows - 1;
    if (h->sent) return CN_OK;
    if (cap < *n) return CN_ERR_INTERNAL;
    cn_test_event_set(h->inside);
    (void)cn_test_event_wait(h->go, UINT32_MAX);
    memcpy(dst, rows, *n);
    h->sent = true;
    return CN_OK;
}

static inline int holder_run(void *arg)
{
    struct holder *h = arg;
    cn_result result;
    h->status = cn_execute(h->stmt, &result, nullptr);
    if (h->status == CN_OK) h->status = cn_result_close(result);
    return 0;
}

/* True once the statement holds its grant. */
static inline bool holder_start(cn_db database, struct holder *h)
{
    static const char text[] = "COPY H FROM $rows {key: 'id', header: true}";
    const cn_source source = {.struct_size = sizeof source, .read = holder_read, .ctx = h};
    h->inside = cn_test_event_new();
    h->go = cn_test_event_new();
    if (h->inside == nullptr || h->go == nullptr || cn_connect(database, &h->conn, nullptr) != CN_OK ||
        cn_prepare(h->conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &h->stmt, nullptr) != CN_OK ||
        cn_bind_source(h->stmt, "rows", 4, &source) != CN_OK)
        return false;
    h->thread = cn_test_thread_start(holder_run, h);
    while (h->thread != nullptr && !cn_test_event_wait(h->inside, 1))
        if (cn_test_thread_wait(h->thread, 0, nullptr)) h->thread = nullptr;
    return h->thread != nullptr;
}

static inline bool holder_end(struct holder *h)
{
    cn_test_event_set(h->go);
    const bool ended = cn_test_thread_wait(h->thread, UINT32_MAX, nullptr);
    cn_test_event_free(h->inside);
    cn_test_event_free(h->go);
    return ended && h->status == CN_OK && cn_stmt_close(h->stmt) == CN_OK && cn_disconnect(h->conn) == CN_OK;
}

#endif
