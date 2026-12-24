/* Observation events of waits and spills: GRANT_WAIT from an admission that queued, SPILL from a sorter that wrote a
 * run, and the STMT_END counters of temp bytes written. */
#include "engine_test.h"

enum : uint32_t { RING = 910 };

static cn_event events[RING];

static const cn_event *find(uint32_t n, uint8_t kind)
{
    for (uint32_t i = 0; i < n; i++)
        if (events[i].kind == kind) return &events[i];
    return nullptr;
}

struct queued {
    cn_conn conn;
    cn_stmt stmt;
    cn_status status;
};

static int run_queued(void *arg)
{
    struct queued *q = arg;
    cn_result result;
    q->status = cn_execute(q->stmt, &result, nullptr);
    if (q->status == CN_OK) q->status = cn_result_close(result);
    return 0;
}

/* A statement queued behind the grant of one that runs: when that one ends, it runs, and the wait is a GRANT_WAIT. */
CN_TEST(u_api_engine_events_grant_wait)
{
    static const char text[] = "RETURN 1";
    char path[CN_TEST_PATH];
    cn_db database;
    static struct holder holder;
    struct queued queued = {0};
    uint32_t n = 0;
    uint64_t lost = 0;
    scratch_path(path, sizeof path, "events_grant_wait");
    CN_CHECK(one_grant_open(path, 2, &database) == CN_OK && cn_connect(database, &queued.conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(queued.conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &queued.stmt, nullptr) == CN_OK);
    CN_CHECK(holder_start(database, &holder));
    CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK);
    cn_test_thread *thread = cn_test_thread_start(run_queued, &queued);
    CN_CHECK(thread != nullptr);
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    bool ended = false;
    while (cn_memory_stats(database, &stats) == CN_OK && stats.admissions_waiting == 0 &&
           !(ended = cn_test_thread_wait(thread, 0, nullptr)))
        cn_test_yield();
    CN_CHECK(stats.admissions_waiting == 1);
    CN_CHECK(holder_end(&holder));
    CN_CHECK((ended || cn_test_thread_wait(thread, UINT32_MAX, nullptr)) && queued.status == CN_OK);
    CN_CHECK(cn_stmt_close(queued.stmt) == CN_OK && cn_disconnect(queued.conn) == CN_OK);

    CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK && lost == 0);
    const cn_event *wait = find(n, CN_EVENT_GRANT_WAIT);
    CN_CHECK(wait != nullptr && wait->outcome == CN_OK && wait->version == 1);
    CN_CHECK(wait->counters[1] >= 19 * 65536 && wait->counters[2] == wait->counters[1]);
    uint32_t waits = 0;
    for (uint32_t i = 0; i < n; i++) waits += events[i].kind == CN_EVENT_GRANT_WAIT;
    CN_CHECK(waits == 1);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A sort past its grant writes runs and gives one SPILL, naming the same execution as its STMT_END. A sort that fits
 * gives none. */
CN_TEST(u_api_engine_events_spill)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint32_t n = 0;
    uint64_t lost = 0;
    scratch_path(path, sizeof path, "events_spill");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 32ull << 20,
                               .threads = 2};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK);

    CN_CHECK(exec_text(conn, "UNWIND range(1, 10) AS i RETURN i ORDER BY i DESC") == CN_OK);
    CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK && lost == 0);
    CN_CHECK(n == 1 && find(n, CN_EVENT_SPILL) == nullptr && events[0].counters[2] == 0);

    CN_CHECK(exec_text(conn, "UNWIND range(1, 400000) AS i RETURN i, 'some padding of the row' AS p ORDER BY i DESC") ==
             CN_OK);
    CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK && lost == 0);
    const cn_event *spill = find(n, CN_EVENT_SPILL), *end = find(n, CN_EVENT_STMT_END);
    uint32_t spills = 0;
    for (uint32_t i = 0; i < n; i++) spills += events[i].kind == CN_EVENT_SPILL;
    CN_CHECK(spill != nullptr && end != nullptr && spill < end && spills == 1);
    CN_CHECK(spill->version == 1 && spill->outcome == CN_OK && spill->exec_id == end->exec_id);
    CN_CHECK(spill->counters[0] >= 65536 && spill->counters[1] >= 4 * 65536);
    CN_CHECK(end->counters[0] == 400000 && end->counters[2] >= 65536);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Writes past a 256 KiB log: each checkpoint gives one CHECKPOINT at its C1 start and one at its end, with the pages it
 * wrote. After a reopen, a statement that reads the nodes counts the pages it read. */
CN_TEST(u_api_engine_events_checkpoint)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint32_t n = 0;
    uint64_t lost = 0;
    scratch_path(path, sizeof path, "events_checkpoint");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .log_bytes = 262144};
    static cn_error error;
    cn_status opened = cn_open(path, strlen(path), &options, &database, &error);
    if (opened != CN_OK) printf("  open: %d %s\n", (int)opened, cn_error_message(&error));
    CN_CHECK(opened == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK);
    uint32_t starts = 0, ends = 0;
    uint64_t written = 0;
    for (uint32_t round = 0; round < 40; round++) {
        CN_CHECK(exec_text(conn, "UNWIND range(1, 50) AS i CREATE (:P {i: i, s: 'x' + toString(i) + "
                                 "'............................................................................"
                                 "....................................................................'})") == CN_OK);
        CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK && lost == 0);
        for (uint32_t i = 0; i < n; i++) {
            if (events[i].kind != CN_EVENT_CHECKPOINT) continue;
            CN_CHECK(events[i].version == 1 && events[i].outcome == CN_OK);
            if (events[i].counters[1] == 0 && events[i].counters[2] == 0) {
                starts++;
            } else {
                ends++;
                written += events[i].counters[1];
            }
        }
    }
    CN_CHECK(starts >= 1 && ends >= 1 && written > 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);

    options.log_bytes = 0;
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (p:P) RETURN count(p.s)") == CN_OK);
    CN_CHECK(cn_events_read(database, events, RING, &n, &lost) == CN_OK);
    const cn_event *end = find(n, CN_EVENT_STMT_END);
    CN_CHECK(end != nullptr && end->counters[1] > 0 && end->counters[2] == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
