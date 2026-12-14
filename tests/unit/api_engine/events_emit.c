/* Observation events of waits and spills: GRANT_WAIT from an admission that queued, SPILL from a sorter that wrote a
 * run, and the STMT_END counters of temp bytes written. */
#include "engine_test.h"

#include <stdatomic.h>

enum : uint32_t { HOLDERS = 32, RING = 910 };

static cn_event events[RING];

static const cn_event *find(uint32_t n, uint8_t kind)
{
    for (uint32_t i = 0; i < n; i++)
        if (events[i].kind == kind) return &events[i];
    return nullptr;
}

/* Statements that each keep their result, and so their grant, open until the main thread closes them. */
struct holders {
    cn_db database;
    cn_conn conns[HOLDERS];
    cn_stmt stmts[HOLDERS];
    cn_result results[HOLDERS];
    _Atomic uint32_t held;  /* results[0 .. held) are open */
    _Atomic bool stop;
    cn_status last;
};

static DWORD WINAPI hold(void *arg)
{
    struct holders *h = arg;
    static const char text[] = "UNWIND range(1, 100000) AS i RETURN i";
    for (uint32_t i = 0; i < HOLDERS && !atomic_load(&h->stop); i++) {
        h->last = cn_connect(h->database, &h->conns[i], nullptr);
        if (h->last != CN_OK) break;
        h->last = cn_prepare(h->conns[i], CN_LANG_OPENCYPHER, text, strlen(text), 0, &h->stmts[i], nullptr);
        if (h->last != CN_OK) break;
        h->last = cn_execute(h->stmts[i], &h->results[i], nullptr);
        if (h->last != CN_OK) break;
        atomic_store(&h->held, i + 1);
    }
    return 0;
}

/* A statement queued behind others' grants: once one of them closes, it runs, and its wait is a GRANT_WAIT. */
CN_TEST(u_api_engine_events_grant_wait)
{
    char path[MAX_PATH];
    static struct holders h;
    uint32_t n = 0;
    uint64_t lost = 0;
    scratch_path(path, sizeof path, "events_grant_wait");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options, .memory_limit = 32ull << 20, .threads = 2};
    CN_CHECK(cn_open(path, strlen(path), &options, &h.database, nullptr) == CN_OK);
    CN_CHECK(cn_events_read(h.database, events, RING, &n, &lost) == CN_OK);
    HANDLE thread = CreateThread(nullptr, 0, hold, &h, 0, nullptr);
    CN_CHECK(thread != nullptr);
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    const ULONGLONG until = GetTickCount64() + 60000;
    while (cn_memory_stats(h.database, &stats) == CN_OK && stats.admissions_waiting == 0 &&
           WaitForSingleObject(thread, 0) == WAIT_TIMEOUT && GetTickCount64() < until)
        SwitchToThread();
    CN_CHECK(stats.admissions_waiting == 1);
    atomic_store(&h.stop, true);
    const uint32_t held = atomic_load(&h.held);
    CN_CHECK(held > 0 && cn_result_close(h.results[0]) == CN_OK);
    CN_CHECK(WaitForSingleObject(thread, 60000) == WAIT_OBJECT_0 && CloseHandle(thread));
    CN_CHECK(h.last == CN_OK && atomic_load(&h.held) == held + 1);
    for (uint32_t i = 1; i <= held; i++) CN_CHECK(cn_result_close(h.results[i]) == CN_OK);
    for (uint32_t i = 0; i <= held; i++)
        CN_CHECK(cn_stmt_close(h.stmts[i]) == CN_OK && cn_disconnect(h.conns[i]) == CN_OK);

    CN_CHECK(cn_events_read(h.database, events, RING, &n, &lost) == CN_OK && lost == 0);
    const cn_event *wait = find(n, CN_EVENT_GRANT_WAIT);
    CN_CHECK(wait != nullptr && wait->outcome == CN_OK && wait->version == 1);
    CN_CHECK(wait->counters[1] >= 19 * 65536 && wait->counters[2] == wait->counters[1]);
    uint32_t waits = 0;
    for (uint32_t i = 0; i < n; i++) waits += events[i].kind == CN_EVENT_GRANT_WAIT;
    CN_CHECK(waits == 1);
    CN_CHECK(all_closed(h.database) && cn_close(h.database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* A sort past its grant writes runs: one SPILL, naming the same execution as its STMT_END; a sort that fits, none. */
CN_TEST(u_api_engine_events_spill)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    uint32_t n = 0;
    uint64_t lost = 0;
    scratch_path(path, sizeof path, "events_spill");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options, .memory_limit = 32ull << 20, .threads = 2};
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
    CN_CHECK(DeleteFileA(path));
}

/* Writes past a 256 KiB log: each checkpoint gives a CHECKPOINT at its C1 start and one at its end, with the pages it
 * wrote; after a reopen, a statement reading the nodes counts the pages it read. */
CN_TEST(u_api_engine_events_checkpoint)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    uint32_t n = 0;
    uint64_t lost = 0;
    scratch_path(path, sizeof path, "events_checkpoint");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options, .memory_limit = 256ull << 20, .threads = 2,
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
    CN_CHECK(DeleteFileA(path));
}
