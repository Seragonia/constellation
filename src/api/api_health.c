/* The background full check of a database whose root records corruption: an algo.check job submitted at open and read
 * back by cn_db_health. */
#include <stdio.h>
#include <string.h>

#include "api_engine.h"
#include "api_internal.h"
#include "ckpt.h"

/* Runs text on conn and copies out the first two values of the first row: an integer or a float into *number, the first
 * byte of a string into *letter. */
static cn_status run_first_row(cn_conn conn, const char *text, int len, uint64_t *number, char *letter)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, (uint64_t)len, 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
            cn_value value;
            for (uint32_t col = 0; col < 2; col++) {
                if (cn_batch_value(batch, col, 0, &value) != CN_OK) continue;
                if (value.type == CN_TYPE_INT64 && number != nullptr) *number = (uint64_t)value.u.i64;
                if (value.type == CN_TYPE_FLOAT64 && number != nullptr) *number = (uint64_t)value.u.f64;
                if (value.type == CN_TYPE_STRING && letter != nullptr && value.u.bytes.len != 0)
                    *letter = (char)value.u.bytes.ptr[0];
            }
            cn_batch_release(batch);
            number = nullptr;
            letter = nullptr;
        }
        if (status == CN_EOF) status = CN_OK;
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

void api_health_start(cn_db handle, struct api_db *database)
{
    if (database->engine->read_only || database->recovery.corruption_page == 0) return;
    cn_conn conn;
    if (cn_connect(handle, &conn, nullptr) != CN_OK) return;
#ifdef CKPT_CORRUPTION_CLEAR
    uint64_t mark = ckpt_corruption_mark(database->engine->ckpt);
#else
    uint64_t mark = 0;
#endif
    static const char text[] = "CALL algo.submit('check', {options: {level: 2, errors_only: 1}}, {}) YIELD job";
    uint64_t job = 0;
    // A refused submission (when four pins are held, for example) leaves the record and no check. The next open tries
    // again.
    if (run_first_row(conn, text, (int)strlen(text), &job, nullptr) == CN_OK && job != 0) {
        database->check_mark = mark;
        atomic_store_explicit(&database->check_job, job, memory_order_release);
        atomic_store_explicit(&database->check_state, CN_HEALTH_CHECK_RUNNING, memory_order_release);
    }
    (void)cn_disconnect(conn);
}

void api_health_read(cn_db handle, struct api_db *database, struct cn_db_health *out)
{
    out->check_state = atomic_load_explicit(&database->check_state, memory_order_acquire);
    out->check_problems = atomic_load_explicit(&database->check_problems, memory_order_acquire);
    uint64_t job = atomic_load_explicit(&database->check_job, memory_order_acquire);
    if (out->check_state != CN_HEALTH_CHECK_RUNNING || job == 0) return;
    cn_conn conn;
    if (cn_connect(handle, &conn, nullptr) != CN_OK) return;
    char text[96];
    int len = snprintf(text, sizeof text, "CALL algo.status(%llu) YIELD state, rows", (unsigned long long)job);
    uint64_t rows = 0;
    char state = 0;
    // RUNNING, WAIT_ACK, PAUSED_DISK_FULL => still running DONE => its rows are the problems FAILED, CANCELLED => no
    // verdict.
    if (run_first_row(conn, text, len, &rows, &state) == CN_OK && (state == 'D' || state == 'F' || state == 'C') &&
        atomic_compare_exchange_strong(&database->check_job, &job, 0)) {
        if (state == 'D') {
            atomic_store_explicit(&database->check_problems, rows, memory_order_release);
            out->check_problems = rows;
            out->check_state = rows == 0 ? CN_HEALTH_CHECK_CLEAN : CN_HEALTH_CHECK_PROBLEMS;
            // A clean pass that started after the last record clears it. The next checkpoint writes 0.
#ifdef CKPT_CORRUPTION_CLEAR
            if (rows == 0) ckpt_corruption_clear(database->engine->ckpt, database->check_mark);
#endif
        } else {
            out->check_state = CN_HEALTH_CHECK_NONE;
        }
        atomic_store_explicit(&database->check_state, out->check_state, memory_order_release);
        len = snprintf(text, sizeof text, "CALL algo.drop(%llu)", (unsigned long long)job);
        (void)run_first_row(conn, text, len, nullptr, nullptr);
    }
    (void)cn_disconnect(conn);
}
