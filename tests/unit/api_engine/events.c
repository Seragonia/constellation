/* u_api_events: the observation events that the api emits, read through cn_events_read over the real engine. Checks
 * STMT_END and COMMIT with their counters, a full ring counted in lost, no statement text in any event, and results
 * that do not depend on a reader. */
#include "engine_test.h"

enum : uint32_t { RING = 910, STATEMENTS = 1000 };

static cn_event events[RING + 8];

/* Every event in the ring, in order. *lost is what cn_events_read counts. */
static uint32_t drain(cn_db database, uint64_t *lost)
{
    uint32_t n = 0;
    *lost = 0;
    if (cn_events_read(database, events, RING + 8, &n, lost) != CN_OK) return UINT32_MAX;
    return n;
}

static const cn_event *find(uint32_t n, uint8_t kind, uint16_t outcome)
{
    for (uint32_t i = 0; i < n; i++)
        if (events[i].kind == kind && events[i].outcome == outcome) return &events[i];
    return nullptr;
}

/* The one value of a one-row, one-column statement, as an integer. */
static int64_t single(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    int64_t out = -1;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return -1;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        if (cn_result_next(result, &batch, nullptr) == CN_OK) {
            if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) out = value.u.i64;
            cn_batch_release(batch);
        }
        // Reads to the end, so the statement's STMT_END is a success and not a close.
        if (cn_result_next(result, &batch, nullptr) != CN_EOF) out = -1;
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return out;
}

CN_TEST(u_api_events)
{
    static const char marker[] = "zq_marker_zq";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint64_t lost = 0;
    uint32_t n = 0;
    scratch_path(path, sizeof path, "events");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_events_read(database, nullptr, 0, &n, &lost) == CN_OK && n == 0);
    CN_CHECK(cn_events_read(database, events, 1, nullptr, &lost) == CN_ERR_ARGUMENT);
    (void)drain(database, &lost);

    // An autocommit write: its COMMIT, then its STMT_END with the rows it returned.
    CN_CHECK(exec_text(conn, "CREATE (:E {name: 'zq_marker_zq'}) RETURN 1") == CN_OK);
    n = drain(database, &lost);
    const cn_event *commit = find(n, CN_EVENT_COMMIT, CN_OK);
    const cn_event *end = find(n, CN_EVENT_STMT_END, CN_OK);
    CN_CHECK(n == 2 && lost == 0 && commit != nullptr && end != nullptr && commit < end);
    CN_CHECK(commit->version == 1 && commit->counters[0] > 0 && commit->exec_id != 0);
    CN_CHECK(end->counters[0] == 1 && end->counters[4] >= 19 * 65536 && end->time_ns >= commit->time_ns);

    // A transaction's commit through cn_commit. A read emits no COMMIT.
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:E)") == CN_OK);
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_OK);
    n = drain(database, &lost);
    CN_CHECK(n == 2 && find(n, CN_EVENT_STMT_END, CN_OK) == &events[0] &&
             find(n, CN_EVENT_COMMIT, CN_OK) == &events[1]);
    CN_CHECK(single(conn, "MATCH (e:E) RETURN count(*)") == 2);
    n = drain(database, &lost);
    CN_CHECK(n == 1 && events[0].kind == CN_EVENT_STMT_END && events[0].counters[0] == 1);

    // A failed statement ends with its error as the outcome.
    CN_CHECK(exec_text(conn, "UNWIND [1, 0] AS x RETURN 1 / x") != CN_OK);
    n = drain(database, &lost);
    CN_CHECK(n == 1 && events[0].kind == CN_EVENT_STMT_END && events[0].outcome != CN_OK);

    // A full ring: the oldest events are overwritten and counted. The results are those of a run with a reader.
    const int64_t before = single(conn, "UNWIND range(1, 100) AS x RETURN sum(x)");
    for (uint32_t i = 0; i < STATEMENTS; i++) CN_CHECK(exec_text(conn, "RETURN 1") == CN_OK);
    CN_CHECK(single(conn, "UNWIND range(1, 100) AS x RETURN sum(x)") == before && before == 5050);
    n = drain(database, &lost);
    CN_CHECK(n <= RING && n + lost == STATEMENTS + 2);
    for (uint32_t i = 0; i < n; i++) CN_CHECK(events[i].kind == CN_EVENT_STMT_END && events[i].outcome == CN_OK);
    CN_CHECK(drain(database, &lost) == 0 && lost == 0);

    // No event holds the text or the values of its statement.
    CN_CHECK(exec_text(conn, "MATCH (e:E {name: 'zq_marker_zq'}) SET e.other = 'zq_marker_zq'") == CN_OK);
    n = drain(database, &lost);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *bytes = (const uint8_t *)&events[i];
        for (size_t at = 0; at + sizeof marker - 1 <= sizeof(cn_event); at++)
            CN_CHECK(memcmp(bytes + at, marker, 4) != 0);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_events_read(database, events, 1, &n, &lost) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_test_remove(path));
}
