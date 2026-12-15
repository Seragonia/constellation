/* Statements added in pieces: cn_prepare_begin opens a builder on a connection, cn_prepare_append adds the text in
 * order, and cn_prepare_end compiles it as cn_prepare does. The pieces are the builder's (api_builder.c), shared with
 * the template builder; each end refuses the other kind. */
#include "api_builder.h"

static enum sch_turn_result seal_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    *status = tmp_stream_seal(state);
    return SCH_DONE;
}

static cn_status prepare_begin_on(struct api_runtime *runtime, struct api_conn *conn, uint32_t conn_slot,
                                  uint64_t conn_handle, uint32_t lang, uint32_t flags, cn_stmt_builder *out,
                                  struct base_error *error)
{
    struct api_engine *engine = ((struct api_db *)api_slot_at(runtime, conn->db_slot)->object)->engine;
    struct api_builder *b = nullptr;
    cn_status status = api_builder_new(runtime, engine, API_BUILDER_PREPARE, &b, error);
    if (status != CN_OK) return status;
    b->lang = lang;
    b->flags = flags;
    b->conn = conn_handle;
    b->parent = conn_slot;
    status = api_handle_new(runtime, CN_KIND_STMT_BUILDER, b, conn_slot, &out->v);
    if (status != CN_OK) {
        api_builder_destroy(runtime, b);
        return base_error_set(error, status, 0, "the handle table is full");
    }
    return CN_OK;
}

cn_status cn_prepare_begin(cn_conn handle, uint32_t lang, uint32_t flags, cn_stmt_builder *out, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr || (flags & ~(CN_EXPLAIN | CN_PROFILE)) != 0) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null, or flags holds an unknown bit");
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
    status = api_acquire(runtime, handle.v, CN_KIND_CONN, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the connection handle is closed");
    } else {
        struct api_conn *conn = object;
        if (conn->dead)
            status = base_error_set(&error, CN_ERR_MISUSE, 0, "the connection's commit outcome is unknown: disconnect");
        else if (atomic_load_explicit(&conn->restrict_mode, memory_order_acquire) & CN_CONN_TEMPLATES_ONLY)
            status = base_error_set(&error, CN_ERR_NOT_ALLOWED, 0, "this connection runs templates only");
        if (status == CN_OK)
            status = prepare_begin_on(runtime, conn, api_slot_of(handle.v), handle.v, lang, flags, out, &error);
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return api_error_out(err, &error);
}

cn_status cn_prepare_append(cn_stmt_builder handle, const char *text, uint64_t len, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (text == nullptr && len != 0) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "text is null with a length");
        return api_error_out(err, &error);
    }
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no open database runs in this process, or a wrong thread called");
        return api_error_out(err, &error);
    }
    void *object = nullptr;
    status = api_acquire(runtime, handle.v, CN_KIND_STMT_BUILDER, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the statement builder is closed");
    } else {
        struct api_builder *b = object;
        if (b->kind != API_BUILDER_PREPARE)
            base_error_set(&error, CN_ERR_MISUSE, 0, "this builder adds a template: use cn_template_add_append");
        else if (b->failed)
            base_error_set(&error, CN_ERR_MISUSE, 0, "an earlier append of this statement failed");
        else
            status = api_builder_append(b, &b->text, (const uint8_t *)text, len, &error);
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return api_error_out(err, &error);
}

/* Under the connection's call, as cn_prepare: the text compiles against the connection's state. */
static cn_status prepare_end_on(struct api_runtime *runtime, struct api_builder *b, cn_stmt *out,
                                struct base_error *error)
{
    void *object = nullptr;
    cn_status status = api_acquire(runtime, b->conn, CN_KIND_CONN, &object);
    if (status != CN_OK) return base_error_set(error, status, 0, "the connection handle is closed");
    struct api_conn *conn = object;
    uint32_t conn_slot = api_slot_of(b->conn);
    if (b->failed)
        status = base_error_set(error, CN_ERR_MISUSE, 0, "an earlier append of this statement failed");
    else if (conn->dead)
        status = base_error_set(error, CN_ERR_MISUSE, 0, "the connection's commit outcome is unknown: disconnect");
    else if (atomic_load_explicit(&conn->restrict_mode, memory_order_acquire) & CN_CONN_TEMPLATES_ONLY)
        status = base_error_set(error, CN_ERR_NOT_ALLOWED, 0, "this connection runs templates only");
    else if ((status = api_call_begin(conn)) != CN_OK)
        base_error_set(error, status, 0, "another call runs on this connection");
    if (status == CN_OK) {
        atomic_store_explicit(&conn->state, CN_PROGRESS_COMPILING, memory_order_relaxed);
        struct api_pieces_cursor cursor;
        api_pieces_cursor_init(&cursor, &b->text);
        struct api_stmt *stmt = nullptr;
        if (b->tail.length) {
            b->tail.ctx.error = error;
            status = api_task_run(b->engine->sch, seal_turn, &b->tail);
            b->tail.ctx.error = nullptr;
            mem_grant_shrink(b->engine->mem, b->account, 1);
        }
        if (status == CN_OK)
            status = api_stmt_compile(runtime, conn, conn_slot, b->lang, b->flags, b->text.len + b->tail.length,
                                      api_pieces_fill, &cursor, b->tail.length ? &b->tail : nullptr, &stmt, error);
        if (status == CN_OK) {
            status = api_handle_new(runtime, CN_KIND_STMT, stmt, conn_slot, &out->v);
            if (status != CN_OK) {
                api_stmt_destroy(runtime, stmt);
                base_error_set(error, status, 0, "the handle table is full");
            }
        }
        api_call_end(conn);
    }
    api_release(runtime, conn_slot);
    return status;
}

cn_status cn_prepare_end(cn_stmt_builder handle, cn_stmt *out, cn_error *err)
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
    status = api_acquire(runtime, handle.v, CN_KIND_STMT_BUILDER, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the statement builder is closed");
        api_leave();
        return api_error_out(err, &error);
    }
    struct api_builder *b = object;
    if (b->kind != API_BUILDER_PREPARE) {
        // Not ours to end: the template builder stays open for its own end.
        base_error_set(&error, CN_ERR_MISUSE, 0, "this builder adds a template: end it with cn_template_add_end");
        api_release(runtime, api_slot_of(handle.v));
        api_leave();
        return api_error_out(err, &error);
    }
    status = prepare_end_on(runtime, b, out, &error);
    if (status != CN_OK && error.code != status)
        base_error_set(&error, status, 0, "the statement could not be prepared");
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    (void)api_handle_close(handle.v, CN_KIND_STMT_BUILDER, nullptr);
    return api_error_out(err, &error);
}

cn_status cn_stmt_builder_abort(cn_stmt_builder handle)
{
    return api_handle_close(handle.v, CN_KIND_STMT_BUILDER, nullptr);
}
