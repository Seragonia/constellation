/* Helpers of the api tests over real files: a scratch database path, opens, one statement run to its end, and the
 * leak check. Shared by the api_engine test files. */
#ifndef CN_API_ENGINE_TEST_H
#define CN_API_ENGINE_TEST_H

#include "cn_test.h"
#include "constellation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

cn_status check_rows(cn_conn conn, uint32_t level, uint32_t *rows);

/* A fresh database path for this process; no file of the name is left from an earlier run. */
static inline void scratch_path(char *out, size_t cap, const char *name)
{
    CreateDirectoryA(CN_SCRATCH_DIR, nullptr);
    snprintf(out, cap, "%s/%s_%lu.cndb", CN_SCRATCH_DIR, name, GetCurrentProcessId());
    DeleteFileA(out);
}

/* The smallest limit cn_open accepts at N workers, read from the refusal of a smaller one. */
static inline uint64_t api_minimum_memory(uint32_t threads)
{
    char path[MAX_PATH];
    cn_error error;
    cn_db database;
    scratch_path(path, sizeof path, "operators_smallest");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options, .memory_limit = 1u << 20, .threads = threads};
    if (cn_open(path, strlen(path), &options, &database, &error) != CN_ERR_LIMIT_TOO_SMALL) return 0;
    const char *digits = strpbrk(cn_error_message(&error), "0123456789");
    DeleteFileA(path);
    return digits == nullptr ? 0 : strtoull(digits, nullptr, 10);
}

static inline cn_status db_open_at(const char *path, cn_db *out)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options, .memory_limit = 256ull << 20, .threads = 2};
    return cn_open(path, strlen(path), &options, out, nullptr);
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

/* Runs one statement to its end and closes it: the status of the first call that failed. */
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

#endif
