/* Statements and maintenance on the whole engine over os_sim. */
#ifndef CN_SIM_TEST_H
#define CN_SIM_TEST_H

#include "cn_test.h"
#include "constellation.h"
#include "os_sim.h"

#include <stdio.h>
#include <string.h>

cn_status api_db_delta(cn_db handle, uint64_t *bytes, uint64_t *cap, uint64_t *tasks); /* api's test hooks */
cn_status api_db_maint_busy(cn_db handle, bool *busy);
cn_status api_db_pages(cn_db handle, uint64_t *file_pages, uint64_t *free_pages);

static inline cn_status run_as(cn_conn conn, uint32_t lang, const char *query)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    CN_TRY(cn_prepare(conn, lang, query, strlen(query), 0, &stmt, nullptr));
    cn_status status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
        (void)cn_result_close(result);
        if (status == CN_EOF) status = CN_OK;
    }
    (void)cn_stmt_close(stmt);
    return status;
}

static inline cn_status run(cn_conn conn, const char *query)
{
    return run_as(conn, CN_LANG_OPENCYPHER, query);
}

/* Parks the host 10 ms of simulated time at a time until no maintenance task runs. */
static inline bool maint_idle(cn_db db)
{
    static _Atomic uint32_t never;
    bool busy = true;
    for (uint32_t i = 0; i < 100000 && busy; i++) {
        if (api_db_maint_busy(db, &busy) != CN_OK) return false;
        if (busy) os_park(&never, 0, 10);
    }
    return !busy;
}

struct sim {
    cn_db db;
    cn_conn conn;
    bool open;
};

static const cn_open_options sim_options = {
    .struct_size = sizeof sim_options, .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .memory_limit = 32ull << 20, .threads = 2};

static inline bool sim_open(struct sim *sim)
{
    const char path[] = "C:\\sim.cndb";
    if (cn_open(path, strlen(path), &sim_options, &sim->db, nullptr) != CN_OK) return false;
    sim->open = true;
    return cn_connect(sim->db, &sim->conn, nullptr) == CN_OK;
}

static inline bool sim_close(struct sim *sim)
{
    if (!sim->open) return false;
    sim->open = false;
    const bool ended = cn_disconnect(sim->conn) == CN_OK;
    return cn_close(sim->db) == CN_OK && ended;
}

/* The full check finds nothing, once the drain that an open may start has ended: a check beside it is not exact. */
static inline bool whole(struct sim *sim)
{
    cn_result result;
    cn_batch batch;
    if (!maint_idle(sim->db) || cn_check(sim->conn, CN_CHECK_FULL, &result, nullptr) != CN_OK) return false;
    const cn_status status = cn_result_next(result, &batch, nullptr);
    if (status == CN_OK) cn_batch_release(batch);
    return cn_result_close(result) == CN_OK && status == CN_EOF;
}

#endif
