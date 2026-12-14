#include "api_internal.h"
#include "txn.h"

cn_status cn_connect(cn_db database, cn_conn *out, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null");
        return api_error_out(err, &error);
    }
    out->v = 0;
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no open database runs in this process, or a wrong thread called");
        return api_error_out(err, &error);
    }
    void *object = nullptr;
    status = api_acquire(runtime, database.v, CN_KIND_DB, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the database handle is closed");
    } else {
        os_mutex_lock(&runtime->lock);
        struct api_conn *conn = mem_pool_get(&runtime->conns);
        os_mutex_unlock(&runtime->lock);
        if (conn == nullptr) {
            base_error_set(&error, CN_ERR_BUSY, 0, "every connection of the runtime is in use");
        } else {
            *conn = (struct api_conn){.db_slot = api_slot_of(database.v)};
            status = api_handle_new(runtime, CN_KIND_CONN, conn, api_slot_of(database.v), &out->v);
            if (status != CN_OK) {
                os_mutex_lock(&runtime->lock);
                mem_pool_put(&runtime->conns, conn);
                os_mutex_unlock(&runtime->lock);
                base_error_set(&error, status, 0, "the handle table is full");
            }
        }
        api_release(runtime, api_slot_of(database.v));
    }
    api_leave();
    return api_error_out(err, &error);
}

void api_graph_clear(struct api_runtime *runtime, struct api_graph_name *name)
{
    if (!name->chunk.first) return;
    mem_account account = name->chunk.account;
    mem_chunk_deinit(&name->chunk);
    mem_account_close(runtime->mem, account);
    *name = (struct api_graph_name){0};
}

void api_conn_destroy(struct api_runtime *runtime, struct api_conn *conn)
{
    api_conn_txn_drop(runtime, conn);
    api_graph_clear(runtime, &conn->gql_graph);
    os_mutex_lock(&runtime->lock);
    mem_pool_put(&runtime->conns, conn);
    os_mutex_unlock(&runtime->lock);
}

/* Cancels the call running now, never a later one: the swap fails once that call ended or another began. */
static void api_conn_cancel(struct api_runtime *runtime, struct api_conn *conn)
{
    uint32_t word = atomic_load_explicit(&conn->cancel, memory_order_acquire);
    if (!(word & API_RUNNING) || (word & API_CANCELLED)) return;
    if (atomic_compare_exchange_strong_explicit(&conn->cancel, &word, word | API_CANCELLED, memory_order_acq_rel,
                                                memory_order_acquire))
        sch_wake(runtime->sch, &conn->cancel);
}

static void api_conn_on_close(struct api_runtime *runtime, void *object)
{
    api_conn_cancel(runtime, object);
}

cn_status cn_disconnect(cn_conn conn)
{
    return api_handle_close(conn.v, CN_KIND_CONN, api_conn_on_close);
}

cn_status cn_cancel(cn_conn handle)
{
    struct api_runtime *runtime = nullptr;
    CN_TRY(api_enter(&runtime));
    void *object = nullptr;
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_CONN, &object);
    if (status == CN_OK) {
        api_conn_cancel(runtime, object);
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return status;
}

/* A call on the connection: one at a time, with a fresh call_seq and the cancel bit clear. */
cn_status api_call_begin(struct api_conn *conn)
{
    uint32_t idle = 0;
    if (!atomic_compare_exchange_strong_explicit(&conn->busy, &idle, 1, memory_order_acquire, memory_order_relaxed))
        return CN_ERR_BUSY_CONNECTION;
    uint32_t seq = (atomic_load_explicit(&conn->cancel, memory_order_relaxed) >> API_SEQ_SHIFT) + 1;
    atomic_store_explicit(&conn->call_start_ns, os_now_monotonic_ns(), memory_order_relaxed);
    atomic_store_explicit(&conn->cancel, seq << API_SEQ_SHIFT | API_RUNNING, memory_order_release);
    return CN_OK;
}

void api_call_end(struct api_conn *conn)
{
    uint32_t seq = atomic_load_explicit(&conn->cancel, memory_order_relaxed) >> API_SEQ_SHIFT;
    atomic_store_explicit(&conn->cancel, seq << API_SEQ_SHIFT, memory_order_release);
    atomic_store_explicit(&conn->state, CN_PROGRESS_IDLE, memory_order_relaxed);
    atomic_store_explicit(&conn->busy, 0, memory_order_release);
}

cn_status cn_conn_set_interrupt(cn_conn handle, uint32_t period_ms, cn_poll_fn poll, void *ctx)
{
    if (poll != nullptr && period_ms == 0) return CN_ERR_ARGUMENT;
    struct api_runtime *runtime = nullptr;
    CN_TRY(api_enter(&runtime));
    void *object = nullptr;
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_CONN, &object);
    if (status == CN_OK) {
        struct api_conn *conn = object;
        status = api_call_begin(conn);
        if (status == CN_OK) {
            conn->interrupt_ms = poll == nullptr ? 0 : period_ms;
            conn->poll = poll;
            conn->poll_ctx = poll == nullptr ? nullptr : ctx;
            api_call_end(conn);
        }
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return status;
}

cn_status cn_conn_restrict(cn_conn handle, uint32_t mode)
{
    if (mode == 0 || (mode & ~(CN_CONN_READ_ONLY | CN_CONN_TEMPLATES_ONLY)) != 0) return CN_ERR_ARGUMENT;
    if (mode & CN_CONN_TEMPLATES_ONLY) mode |= CN_CONN_READ_ONLY;
    struct api_runtime *runtime = nullptr;
    CN_TRY(api_enter(&runtime));
    void *object = nullptr;
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_CONN, &object);
    if (status == CN_OK) {
        struct api_conn *conn = object;
        status = api_call_begin(conn);
        if (status == CN_OK) {
            // A transaction has an id from its first write on: its writes would stay committable.
            if (conn->txn != nullptr && txn_id(conn->txn) != 0)
                status = CN_ERR_MISUSE;
            else
                atomic_fetch_or_explicit(&conn->restrict_mode, mode, memory_order_release);
            api_call_end(conn);
        }
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return status;
}

cn_status cn_progress(cn_conn handle, struct cn_progress *out)
{
    uint32_t size = 0;
    CN_TRY(api_out_begin(out, &size));
    struct api_runtime *runtime = nullptr;
    CN_TRY(api_enter(&runtime));
    void *object = nullptr;
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_CONN, &object);
    if (status == CN_OK) {
        const struct api_conn *conn = object;
        uint32_t word = atomic_load_explicit(&conn->cancel, memory_order_acquire);
        struct cn_progress filled = {
            .struct_size = sizeof filled,
            .state = atomic_load_explicit(&conn->state, memory_order_relaxed),
            .cancel_pending = (word & (API_RUNNING | API_CANCELLED)) == (API_RUNNING | API_CANCELLED),
        };
        if (word & API_RUNNING)
            filled.elapsed_us =
                (os_now_monotonic_ns() - atomic_load_explicit(&conn->call_start_ns, memory_order_relaxed)) / 1000;
        if (size > sizeof filled) size = sizeof filled;
        memcpy((uint8_t *)out + sizeof size, (const uint8_t *)&filled + sizeof size, size - sizeof size);
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return status;
}
