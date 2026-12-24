#include "api_test.h"

static void api_test_floor(int *failed);
static void api_test_foreign_close(int *failed);

CN_TEST(u_api_stale_handle)
{
    cn_db database = {0};
    CN_CHECK(api_test_open(&database) == CN_OK);
    cn_conn first = {0}, second = {0};
    CN_CHECK(cn_connect(database, &first, nullptr) == CN_OK);
    CN_CHECK(cn_disconnect(first) == CN_OK);
    CN_CHECK(cn_disconnect(first) == CN_OK); // idempotent
    CN_CHECK(cn_connect(database, &second, nullptr) == CN_OK);
    // Oldest freed first: the slot that was just freed is not the next one given out.
    CN_CHECK(api_slot_of(second.v) != api_slot_of(first.v));
    CN_CHECK(cn_cancel(first) == CN_ERR_HANDLE_CLOSED);
    // A connection handle is never accepted as a database handle, nor the reverse.
    CN_CHECK(cn_cancel((cn_conn){database.v}) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_close((cn_db){second.v}) == CN_ERR_HANDLE_CLOSED);
    uint32_t counts[CN_KINDS] = {0};
    CN_CHECK(cn_db_open_handles((cn_db){second.v}, counts, CN_KINDS) == CN_ERR_HANDLE_CLOSED);
    uint64_t seed = 7;
    for (uint32_t i = 0; i < 100000; i++) {
        // splitmix64: every bit of the value varies
        seed += 0x9E3779B97F4A7C15u;
        uint64_t value = (seed ^ seed >> 30) * 0xBF58476D1CE4E5B9u;
        value = (value ^ value >> 27) * 0x94D049BB133111EBu;
        value ^= value >> 31;
        if (value == second.v || value == database.v) continue;
        CN_CHECK(cn_cancel((cn_conn){value}) == CN_ERR_HANDLE_CLOSED);
    }
    CN_CHECK(cn_disconnect(second) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);

    // With a new runtime and table, every old handle value stays closed.
    cn_db again = {0};
    CN_CHECK(api_test_open(&again) == CN_OK);
    cn_conn fresh = {0};
    CN_CHECK(cn_connect(again, &fresh, nullptr) == CN_OK);
    CN_CHECK(cn_cancel(first) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_cancel(second) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_db_open_handles(database, counts, CN_KINDS) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_db_open_handles(again, counts, CN_KINDS) == CN_OK);
    CN_CHECK(counts[CN_KIND_DB] == 1 && counts[CN_KIND_CONN] == 1);
    CN_CHECK(cn_disconnect(fresh) == CN_OK);
    CN_CHECK(cn_close(again) == CN_OK);
    CN_CHECK(cn_cancel(fresh) == CN_ERR_HANDLE_CLOSED); // no runtime at all
    CN_CHECK(api_test_runtime() == nullptr && api_double.engines_open == 0);
    api_test_floor(failed);
}

/* Generations near 2^40: a slot at the last one retires, and the floor refuses a third runtime. */
static void api_test_floor(int *failed)
{
    uint64_t saved = api_gen_floor;
    api_gen_floor = API_GEN_MAX - 2;
    cn_db database = {0};
    CN_CHECK(api_test_open(&database) == CN_OK);
    CN_CHECK(database.v >> 24 == API_GEN_MAX - 1);
    cn_conn conn = {0};
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
    // Second runtime: slots start at the last generation, so every freed slot is retired.
    CN_CHECK(api_test_open(&database) == CN_OK);
    CN_CHECK(database.v >> 24 == API_GEN_MAX);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    uint32_t slot = api_slot_of(conn.v);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    struct api_runtime *runtime = api_test_runtime();
    CN_CHECK(runtime != nullptr && runtime->free_tail != slot);
    CN_CHECK(atomic_load(&api_slot_at(runtime, slot)->state) >> 24 == API_GEN_MAX);
    CN_CHECK(cn_close(database) == CN_OK);
    // Third runtime: the floor would pass 2^40.
    cn_error error;
    cn_open_options options = api_test_options();
    CN_CHECK(cn_open(nullptr, 0, &options, &database, &error) == CN_ERR_ID_SPACE);
    CN_CHECK(cn_error_code(&error) == CN_ERR_ID_SPACE && database.v == 0);
    CN_CHECK(api_test_runtime() == nullptr);
    api_gen_floor = saved;
}

CN_TEST(u_api_deferred_close)
{
    cn_db database = {0};
    CN_CHECK(api_test_open(&database) == CN_OK);
    cn_conn conn = {0};
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
    // Closing invalidates the existing children and refuses new ones.
    cn_conn refused = {0};
    CN_CHECK(cn_connect(database, &refused, nullptr) == CN_ERR_HANDLE_CLOSED && refused.v == 0);
    CN_CHECK(api_double.engines_open == 0 && api_test_runtime() == nullptr);
    CN_CHECK(cn_cancel(conn) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(api_double.engines_open == 0 && api_test_runtime() == nullptr);
    CN_CHECK(api_test_runtime() == nullptr);
    api_test_foreign_close(failed);
}

static int api_test_disconnect(void *arg)
{
    return (int)cn_disconnect(*(cn_conn *)arg);
}

/* A stale child can also be released on a thread that never called the API. */
static void api_test_foreign_close(int *failed)
{
    cn_db database = {0};
    CN_CHECK(api_test_open(&database) == CN_OK);
    cn_conn conn = {0};
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
    cn_test_thread *thread = cn_test_thread_start(api_test_disconnect, &conn);
    CN_CHECK(thread != nullptr);
    int result = -1;
    CN_CHECK(cn_test_thread_wait(thread, UINT32_MAX, &result) && result == CN_OK);
    CN_CHECK(api_double.engines_open == 0 && api_test_runtime() == nullptr);
    CN_CHECK(api_test_open(&database) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
}

struct api_test_race {
    cn_db db;
    _Atomic uint32_t go;
    uint32_t rounds;
};

static int api_test_connect_loop(void *arg)
{
    struct api_test_race *race = arg;
    while (atomic_load(&race->go) == 0) {
    }
    for (uint32_t i = 0; i < race->rounds; i++) {
        cn_conn conn = {0};
        if (cn_connect(race->db, &conn, nullptr) != CN_OK) return 1;
        if (cn_cancel(conn) != CN_OK) return 2;
        cn_conn closer = conn;
        if (cn_disconnect(closer) != CN_OK || cn_disconnect(conn) != CN_OK) return 3;
    }
    return 0;
}

CN_TEST(u_api_handle_threads)
{
    struct api_test_race race = {.rounds = 2000};
    CN_CHECK(api_test_open(&race.db) == CN_OK);
    cn_test_thread *threads[4];
    for (uint32_t i = 0; i < 4; i++)
        CN_CHECK((threads[i] = cn_test_thread_start(api_test_connect_loop, &race)) != nullptr);
    atomic_store(&race.go, 1);
    for (uint32_t i = 0; i < 4; i++) {
        int result = -1;
        CN_CHECK(cn_test_thread_wait(threads[i], UINT32_MAX, &result));
        CN_CHECK(result == 0);
    }
    uint32_t counts[CN_KINDS] = {0};
    CN_CHECK(cn_db_open_handles(race.db, counts, CN_KINDS) == CN_OK);
    CN_CHECK(counts[CN_KIND_CONN] == 0 && counts[CN_KIND_DB] == 1);
    CN_CHECK(cn_close(race.db) == CN_OK);
}
