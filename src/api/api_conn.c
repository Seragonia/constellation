#include "api_internal.h"
#include "api_stmt.h"
#include "txn.h"

cn_status cn_connect(cn_db handle, cn_conn *out, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null");
        return api_error_out(err, &error);
    }
    out->v = 0;
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    cn_status status =
        api_object_begin(handle.v, CN_KIND_DB, "the database handle is closed", &runtime, &object, &error);
    if (status != CN_OK) return api_error_out(err, &error);
    os_mutex_lock(&runtime->lock);
    struct api_conn *conn = mem_pool_get(&runtime->conns);
    os_mutex_unlock(&runtime->lock);
    if (conn == nullptr) {
        base_error_set(&error, CN_ERR_BUSY, 0, "every connection of the runtime is in use");
    } else {
        *conn = (struct api_conn){.db_slot = api_slot_of(handle.v)};
        status = api_handle_new(runtime, CN_KIND_CONN, conn, api_slot_of(handle.v), &out->v);
        if (status != CN_OK) {
            os_mutex_lock(&runtime->lock);
            mem_pool_put(&runtime->conns, conn);
            os_mutex_unlock(&runtime->lock);
            base_error_set(&error, status, 0, "the handle table is full");
        }
    }
    api_object_end(runtime, handle.v);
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

/* Cancels the call running now, never a later one: the swap fails once that call has ended or another has begun. */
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
    void *object = nullptr;
    CN_TRY(api_object_begin(handle.v, CN_KIND_CONN, nullptr, &runtime, &object, nullptr));
    api_conn_cancel(runtime, object);
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_object_begin(uint64_t handle, uint8_t kind, const char *closed, struct api_runtime **runtime,
                           void **object, struct base_error *error)
{
    cn_status status = api_enter(runtime);
    if (status != CN_OK) return base_error_set(error, status, 0, api_enter_text(status));
    status = api_acquire(*runtime, handle, kind, object);
    if (status == CN_OK) return CN_OK;
    api_leave();
    return base_error_set(error, status, 0, closed);
}

void api_object_end(struct api_runtime *runtime, uint64_t handle)
{
    api_release(runtime, api_slot_of(handle));
    api_leave();
}

/* Begins a call on the connection: one at a time, with a fresh call_seq and the cancel bit clear. */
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

cn_status api_call_open(struct api_call *call, uint64_t handle, uint8_t kind, struct base_error *error)
{
    *call = (struct api_call){.slot = api_slot_of(handle)};
    CN_TRY(api_object_begin(handle, kind, "the handle is closed", &call->runtime, &call->object, error));
    call->conn = kind == CN_KIND_CONN   ? call->object
                 : kind == CN_KIND_STMT ? ((struct api_stmt *)call->object)->conn
                                        : ((struct api_run *)call->object)->conn;
    const cn_status status = api_call_begin(call->conn);
    if (status == CN_OK) return CN_OK;
    api_object_end(call->runtime, handle);
    return base_error_set(error, status, 0, "another call runs on this connection");
}

void api_call_close(struct api_call *call)
{
    api_call_end(call->conn);
    api_release(call->runtime, call->slot);
    api_leave();
}

cn_status cn_conn_set_interrupt(cn_conn handle, uint32_t period_ms, cn_poll_fn poll, void *ctx)
{
    if (poll != nullptr && period_ms == 0) return CN_ERR_ARGUMENT;
    struct api_call call;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_CONN, nullptr));
    call.conn->interrupt_ms = poll == nullptr ? 0 : period_ms;
    call.conn->poll = poll;
    call.conn->poll_ctx = poll == nullptr ? nullptr : ctx;
    api_call_close(&call);
    return CN_OK;
}

cn_status cn_conn_restrict(cn_conn handle, uint32_t mode)
{
    if (mode == 0 || (mode & ~(CN_CONN_READ_ONLY | CN_CONN_TEMPLATES_ONLY)) != 0) return CN_ERR_ARGUMENT;
    if (mode & CN_CONN_TEMPLATES_ONLY) mode |= CN_CONN_READ_ONLY;
    struct api_call call;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_CONN, nullptr));
    // A transaction has an id from its first write on, and its writes would stay committable.
    const bool wrote = call.conn->txn != nullptr && txn_id(call.conn->txn) != 0;
    if (!wrote) atomic_fetch_or_explicit(&call.conn->restrict_mode, mode, memory_order_release);
    api_call_close(&call);
    return wrote ? CN_ERR_MISUSE : CN_OK;
}

cn_status cn_progress(cn_conn handle, struct cn_progress *out)
{
    uint32_t size = 0;
    CN_TRY(api_out_begin(out, &size));
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    CN_TRY(api_object_begin(handle.v, CN_KIND_CONN, nullptr, &runtime, &object, nullptr));
    const struct api_conn *conn = object;
    uint32_t word = atomic_load_explicit(&conn->cancel, memory_order_acquire);
    struct cn_progress filled = {
        .struct_size = sizeof filled,
        .state = atomic_load_explicit(&conn->state, memory_order_relaxed),
        .cancel_pending = (word & (API_RUNNING | API_CANCELLED)) == (API_RUNNING | API_CANCELLED),
    };
    if (word & API_RUNNING) {
        // Read before the clock: the next call may start meanwhile.
        const uint64_t start = atomic_load_explicit(&conn->call_start_ns, memory_order_relaxed);
        filled.elapsed_us = (os_now_monotonic_ns() - start) / 1000;
    }
    if (size > sizeof filled) size = sizeof filled;
    memcpy((uint8_t *)out + sizeof size, (const uint8_t *)&filled + sizeof size, size - sizeof size);
    api_object_end(runtime, handle.v);
    return CN_OK;
}
