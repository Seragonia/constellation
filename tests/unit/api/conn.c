#include "api_test.h"

static struct api_conn *api_test_conn(cn_conn handle)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    if (api_enter(&runtime) != CN_OK) return nullptr;
    if (api_acquire(runtime, handle.v, CN_KIND_CONN, &object) == CN_OK) api_release(runtime, api_slot_of(handle.v));
    api_leave();
    return object;
}

static bool api_test_cancel_pending(cn_conn conn)
{
    struct cn_progress progress = {.struct_size = sizeof progress};
    return cn_progress(conn, &progress) == CN_OK && progress.cancel_pending == 1;
}

CN_TEST(u_api_cancel_scope)
{
    cn_db database = {0};
    CN_CHECK(api_test_open(&database) == CN_OK);
    cn_conn handle = {0};
    CN_CHECK(cn_connect(database, &handle, nullptr) == CN_OK);
    struct api_conn *conn = api_test_conn(handle);
    CN_CHECK(conn != nullptr);
    // Between calls a cancel does nothing.
    CN_CHECK(cn_cancel(handle) == CN_OK);
    CN_CHECK(api_call_begin(conn) == CN_OK);
    CN_CHECK(!api_test_cancel_pending(handle));
    CN_CHECK(api_call_begin(conn) == CN_ERR_BUSY_CONNECTION);
    // During a call it cancels that call, and the end of the call clears it.
    CN_CHECK(cn_cancel(handle) == CN_OK);
    CN_CHECK(api_test_cancel_pending(handle));
    api_call_end(conn);
    CN_CHECK(!api_test_cancel_pending(handle));
    CN_CHECK(api_call_begin(conn) == CN_OK);
    CN_CHECK(!api_test_cancel_pending(handle));
    api_call_end(conn);
    // call_seq wraps inside its 30 bits without touching the flags.
    atomic_store(&conn->cancel, (UINT32_MAX >> API_SEQ_SHIFT) << API_SEQ_SHIFT);
    CN_CHECK(api_call_begin(conn) == CN_OK);
    CN_CHECK(atomic_load(&conn->cancel) == API_RUNNING);
    api_call_end(conn);
    CN_CHECK(cn_disconnect(handle) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
}

struct api_test_cancel_race {
    cn_conn handle;
    struct api_conn *conn;
    _Atomic uint32_t started, stop;
};

static int api_test_cancel_loop(void *arg)
{
    struct api_test_cancel_race *race = arg;
    atomic_store(&race->started, 1);
    while (atomic_load(&race->stop) == 0)
        if (cn_cancel(race->handle) != CN_OK) return 1;
    return 0;
}

/* Cancels racing the ends of calls: each lands in a running call or nowhere, and every call ends with the bit clear. */
CN_TEST(u_api_cancel_race)
{
    cn_db database = {0};
    CN_CHECK(api_test_open(&database) == CN_OK);
    struct api_test_cancel_race race = {0};
    CN_CHECK(cn_connect(database, &race.handle, nullptr) == CN_OK);
    race.conn = api_test_conn(race.handle);
    cn_test_thread *thread = cn_test_thread_start(api_test_cancel_loop, &race);
    CN_CHECK(thread != nullptr);
    while (atomic_load(&race.started) == 0) cn_test_yield();
    uint32_t cancelled = 0;
    // Past 200,000 calls, keep going until a cancel lands, as the canceller may be descheduled that long.
    for (uint32_t i = 0; i < 200000 || (cancelled == 0 && i < 20000000); i++) {
        CN_CHECK(api_call_begin(race.conn) == CN_OK);
        for (volatile uint32_t spin = 0; spin < 20; spin++) {
        }
        cancelled += atomic_load(&race.conn->cancel) & API_CANCELLED;
        api_call_end(race.conn);
        CN_CHECK((atomic_load(&race.conn->cancel) & (API_CANCELLED | API_RUNNING)) == 0);
    }
    atomic_store(&race.stop, 1);
    int result = -1;
    CN_CHECK(cn_test_thread_wait(thread, UINT32_MAX, &result) && result == 0);
    CN_CHECK(cancelled > 0);
    CN_CHECK(cn_disconnect(race.handle) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
}

static uint32_t api_test_poll(void *)
{
    return 0;
}

CN_TEST(u_api_conn_calls)
{
    cn_db database = {0};
    CN_CHECK(api_test_open(&database) == CN_OK);
    cn_conn handle = {0};
    CN_CHECK(cn_connect(database, &handle, nullptr) == CN_OK);
    struct api_conn *conn = api_test_conn(handle);
    CN_CHECK(cn_conn_set_interrupt(handle, 0, api_test_poll, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_conn_set_interrupt(handle, 50, api_test_poll, &handle) == CN_OK);
    CN_CHECK(conn->interrupt_ms == 50 && conn->poll == api_test_poll && conn->poll_ctx == &handle);
    CN_CHECK(api_call_begin(conn) == CN_OK);
    CN_CHECK(cn_conn_set_interrupt(handle, 0, nullptr, nullptr) == CN_ERR_BUSY_CONNECTION);
    api_call_end(conn);
    CN_CHECK(cn_conn_set_interrupt(handle, 7, nullptr, &handle) == CN_OK);
    CN_CHECK(conn->interrupt_ms == 0 && conn->poll == nullptr && conn->poll_ctx == nullptr);
    // Restrictions accumulate and are never lifted. templates-only implies read-only.
    CN_CHECK(cn_conn_restrict(handle, 0) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_conn_restrict(handle, 4) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_conn_restrict(handle, CN_CONN_TEMPLATES_ONLY) == CN_OK);
    CN_CHECK(atomic_load(&conn->restrict_mode) == (CN_CONN_READ_ONLY | CN_CONN_TEMPLATES_ONLY));
    CN_CHECK(cn_conn_restrict(handle, CN_CONN_READ_ONLY) == CN_OK);
    CN_CHECK(atomic_load(&conn->restrict_mode) == (CN_CONN_READ_ONLY | CN_CONN_TEMPLATES_ONLY));
    struct cn_progress progress = {.struct_size = 8};
    CN_CHECK(cn_progress(handle, &progress) == CN_OK && progress.state == CN_PROGRESS_IDLE);
    CN_CHECK(cn_progress(handle, nullptr) == CN_ERR_ARGUMENT);
    cn_conn none = {.v = 1};
    CN_CHECK(cn_connect(database, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_connect((cn_db){handle.v}, &none, nullptr) == CN_ERR_HANDLE_CLOSED && none.v == 0);
    CN_CHECK(cn_disconnect(handle) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
}

static int api_test_from_callback(void *arg)
{
    (void)arg;
    api_t_callback_depth = 1;
    cn_db database = {0};
    cn_error error;
    cn_status open = cn_open(nullptr, 0, nullptr, &database, &error);
    cn_status cancel = cn_cancel((cn_conn){1});
    api_t_callback_depth = 0;
    return open == CN_ERR_MISUSE && cancel == CN_ERR_MISUSE && database.v == 0 ? 0 : 1;
}

/* Entry points called from inside a host callback refuse with CN_ERR_MISUSE. */
CN_TEST(u_api_callback_misuse)
{
    cn_test_thread *thread = cn_test_thread_start(api_test_from_callback, nullptr);
    CN_CHECK(thread != nullptr);
    int result = -1;
    CN_CHECK(cn_test_thread_wait(thread, UINT32_MAX, &result) && result == 0);
}
