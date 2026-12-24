/* Commit tokens: the token of a connection's transaction, and the outcome a token names in this database. */
#include "api_internal.h"
#include "txn.h"

/* The token of the transaction is db_id, txn_id, and nonce, as returned by cn_commit. */
static cn_status conn_token(struct api_runtime *runtime, const struct api_conn *conn, uint8_t token[32])
{
    if (conn->txn == nullptr || txn_id(conn->txn) == 0) return CN_ERR_MISUSE;
    const struct api_db *database = api_slot_at(runtime, conn->db_slot)->object;
    memcpy(token, database->engine->db_id, 16);
    base_wcursor wcur = {token + 16, token + 32};
    bool ok = base_wr_u64le(&wcur, txn_id(conn->txn)) && base_wr_u64le(&wcur, txn_nonce(conn->txn));
    CN_ASSERT(ok);
    return CN_OK;
}

cn_status cn_txn_token(cn_conn handle, uint8_t token[32])
{
    if (token == nullptr) return CN_ERR_ARGUMENT;
    struct api_call call;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_CONN, nullptr));
    const cn_status status = conn_token(call.runtime, call.conn, token);
    api_call_close(&call);
    return status;
}

/* The outcome reads the status tree through the buffer pool, so it runs as a worker task. */
struct outcome_job {
    struct ckpt *ckp;
    const uint8_t *token;
    uint32_t *outcome;
    uint64_t *csn;
};

static enum sch_turn_result outcome_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct outcome_job *job = state;
    *status = ckpt_commit_outcome(job->ckp, job->token, job->outcome, job->csn);
    return SCH_DONE;
}

cn_status cn_commit_outcome(cn_db handle, const uint8_t token[32], uint32_t *outcome, uint64_t *csn, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (token == nullptr || outcome == nullptr || csn == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "token, outcome or csn is null");
        return api_error_out(err, &error);
    }
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    cn_status status =
        api_object_begin(handle.v, CN_KIND_DB, "the database handle is closed", &runtime, &object, &error);
    if (status != CN_OK) return api_error_out(err, &error);
    const struct api_db *database = object;
    struct outcome_job job = {.ckp = database->engine->ckpt, .token = token, .outcome = outcome, .csn = csn};
    status = api_task_run(runtime->sch, outcome_turn, &job);
    api_object_end(runtime, handle.v);
    if (status != CN_OK)
        base_error_set(&error, status, 0,
                       status == CN_ERR_FOREIGN_TOKEN ? "the token belongs to another database"
                                                      : "the commit outcome could not be read");
    return api_error_out(err, &error);
}
