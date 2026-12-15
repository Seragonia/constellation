/* Operator rules of 10-operators.md through the public API: visibility of a statement's own writes, early stops,
 * exact aggregates, error identity, cancellation and streaming, at several worker counts and limits. */
#include "engine_test.h"

#include <float.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>

enum : uint32_t { TEXT_MAX = 1u << 12 };

static cn_error error;
static char got[TEXT_MAX];
static size_t got_len;

static void put(const char *bytes, size_t n)
{
    if (n > sizeof got - 1 - got_len) n = sizeof got - 1 - got_len;
    memcpy(got + got_len, bytes, n);
    got_len += n;
    got[got_len] = 0;
}

/* Runs text and keeps its rows in got: scalar cells joined by ',', rows ended by ';', null as '-'. */
static cn_status run(cn_conn conn, uint32_t lang, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    got_len = 0;
    got[0] = 0;
    cn_status status = cn_prepare(conn, lang, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        uint32_t n_cols = 0;
        cn_result_column_count(result, &n_cols);
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
            uint32_t rows = 0;
            cn_batch_rows(batch, &rows);
            for (uint32_t row = 0; row < rows; row++)
                for (uint32_t col = 0; col < n_cols; col++) {
                    cn_value value;
                    char buf[256];
                    uint32_t n = 0;
                    uint8_t done = 0;
                    if (cn_batch_value(batch, col, row, &value) == CN_OK &&
                        (value.type == CN_TYPE_NULL || value.type == CN_TYPE_UNBOUND))
                        put("-", 1);
                    else if (cn_value_text(&value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) == CN_OK && done)
                        put(buf, n);
                    else
                        put("?", 1);
                    put(col + 1 == n_cols ? ";" : ",", 1);
                }
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The statement succeeds with exactly these rows, in the order it gives them. */
static bool gives_in(cn_conn conn, uint32_t lang, const char *text, const char *rows)
{
    const cn_status status = run(conn, lang, text);
    if (status == CN_OK && strcmp(got, rows) == 0) return true;
    printf("  %.300s\n  status %u %s\n  rows %s\n  want %s\n", text, status, status ? cn_error_message(&error) : "", got,
           rows);
    return false;
}

static bool gives(cn_conn conn, const char *text, const char *rows)
{
    return gives_in(conn, CN_LANG_OPENCYPHER, text, rows);
}

/* A fresh database at N workers and this limit, with one connection. */
static bool open_at(const char *name, uint32_t threads, uint64_t limit, char *path, cn_db *database, cn_conn *conn)
{
    char tagged[64];
    snprintf(tagged, sizeof tagged, "%s_%u_%llu", name, threads, (unsigned long long)(limit >> 20));
    scratch_path(path, MAX_PATH, tagged);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options, .memory_limit = limit, .threads = threads};
    cn_status status = cn_open(path, strlen(path), &options, database, &error);
    if (status != CN_OK) {
        printf("  open %s at N=%u: %u %s\n", tagged, threads, status, cn_error_message(&error));
        return false;
    }
    return cn_connect(*database, conn, nullptr) == CN_OK;
}

static bool close_at(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && DeleteFileA(path);
}

static const uint32_t every_n[] = {1, 4, 16};

/* A statement's own writes and the reads before them: TCK Create3[3, 4], Merge1[14], List12[1, 2]. */
CN_TEST(u_op_eager_visibility)
{
    for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
        char path[MAX_PATH];
        cn_db database;
        cn_conn conn;
        CN_CHECK(open_at("eager", every_n[i], 256ull << 20, path, &database, &conn));
        CN_CHECK(gives(conn, "CREATE (), ()", ""));
        CN_CHECK(gives(conn, "MATCH () CREATE () WITH * MATCH () CREATE ()", ""));
        CN_CHECK(gives(conn, "MATCH (n) RETURN count(n)", "12;"));
        CN_CHECK(gives(conn, "MATCH (n) DELETE n", ""));

        CN_CHECK(gives(conn, "CREATE ()", ""));
        CN_CHECK(gives(conn, "MATCH () CREATE ()", ""));
        CN_CHECK(gives(conn, "MATCH (n) RETURN count(n)", "2;"));
        CN_CHECK(gives(conn, "MATCH (n) DELETE n", ""));

        CN_CHECK(gives(conn, "CREATE (:A {num: 1}), (:A {num: 2})", ""));
        CN_CHECK(gives(conn, "MATCH (a:A) DELETE a MERGE (a2:A) RETURN a2.num", "-;-;"));
        CN_CHECK(gives(conn, "MATCH (n) RETURN count(n), count(n.num)", "1,0;"));
        CN_CHECK(gives(conn, "MATCH (n) DELETE n", ""));

        CN_CHECK(gives(conn, "CREATE (:Label1 {name: 'original'})", ""));
        CN_CHECK(gives(conn,
                       "MATCH (a:Label1) WITH collect(a) AS nodes WITH nodes, [x IN nodes | x.name] AS oldNames "
                       "UNWIND nodes AS n SET n.name = 'newName' RETURN n.name, oldNames = ['original']",
                       "newName,true;"));
        CN_CHECK(gives(conn, "MATCH (n:Label1) SET n.name = 'original'", ""));
        CN_CHECK(gives(conn,
                       "MATCH (a:Label1) WITH collect(a) AS nodes "
                       "WITH nodes, [x IN nodes WHERE x.name = 'original'] AS noopFiltered "
                       "UNWIND nodes AS n SET n.name = 'newName' RETURN n.name, size(noopFiltered)",
                       "newName,1;"));
        CN_CHECK(close_at(path, database, conn));
    }
}

/* A LIMIT above a write stops the rows, not the writes. */
CN_TEST(u_exec_early_stop_write)
{
    for (uint32_t i = 0; i < 2; i++) {
        char path[MAX_PATH];
        cn_db database;
        cn_conn conn;
        CN_CHECK(open_at("early_stop", every_n[i], 256ull << 20, path, &database, &conn));
        CN_CHECK(gives(conn, "UNWIND range(1, 5000) AS i CREATE (:Src {i: i})", ""));
        CN_CHECK(gives(conn, "MATCH (s:Src) CREATE (:E {i: s.i}) RETURN count(*) > 0 LIMIT 1", "true;"));
        CN_CHECK(gives(conn, "MATCH (s:Src) CREATE (:F {i: s.i}) RETURN s.i > 0 LIMIT 1", "true;"));
        CN_CHECK(gives(conn, "MATCH (e:E) RETURN count(e), sum(e.i)", "5000,12502500;"));
        CN_CHECK(gives(conn, "MATCH (f:F) RETURN count(f), sum(f.i)", "5000,12502500;"));
        CN_CHECK(close_at(path, database, conn));
    }
}

/* Percentiles of groups of 1, 2 and 10^6 values in one statement. */
CN_TEST(u_op_percentile_one_pass)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("percentile", 4, 256ull << 20, path, &database, &conn));
    static const char groups[] = "WITH CASE WHEN i = 1 THEN 'a' WHEN i <= 3 THEN 'b' ELSE 'c' END AS g, "
                                 "CASE WHEN i = 1 THEN 5 WHEN i <= 3 THEN 2 * i - 3 ELSE i - 3 END AS x ";
    char text[512];
    snprintf(text, sizeof text, "UNWIND range(1, 1000003) AS i %s"
             "RETURN g, percentileCont(x, 0.5), percentileDisc(x, 0.5) ORDER BY g", groups);
    CN_CHECK(gives(conn, text, "a,5.0,5;b,2.0,1;c,500000.5,500000;"));
    snprintf(text, sizeof text, "UNWIND range(1, 13) AS i %s"
             "RETURN g, percentileCont(x, 0.25), percentileDisc(x, 0.9), percentileCont(x, 0.0), "
             "percentileDisc(x, 1.0) ORDER BY g", groups);
    CN_CHECK(gives(conn, text, "a,5.0,5,5.0,5;b,1.5,3,1.0,3;c,3.25,9,1.0,10;"));
    CN_CHECK(close_at(path, database, conn));
}

/* Writes value, rounded to the nearest binary64 and read back exactly, as a Cypher float literal. */
static void float_literal(char *out, size_t cap, double value)
{
    if (isnan(value))
        snprintf(out, cap, "(0.0 / 0.0)");
    else if (isinf(value))
        snprintf(out, cap, "(%s1.0e308 * 10.0)", value < 0 ? "-" : "");
    else
        snprintf(out, cap, "%.17g", value);
}

/* Each group's floats, a count of zeros spread across the input, and the correctly rounded sum and average. */
struct float_group {
    double values[3];
    uint32_t n;
    double sum, avg;
};

static bool float_sums_exact(cn_conn conn)
{
    const double tiny = 4.9406564584124654e-324;
    const uint32_t zeros = 20000;
    const struct float_group groups[] = {
        {{DBL_MAX, DBL_MAX, -DBL_MAX}, 3, DBL_MAX, DBL_MAX / (zeros + 3)},
        {{1e100, 1.0, -1e100}, 3, 1.0, 1.0 / (zeros + 3)},
        {{tiny, tiny, tiny}, 3, 3 * tiny, 0.0},
        {{INFINITY, -INFINITY}, 2, NAN, NAN},
        {{INFINITY, 1.0}, 2, INFINITY, INFINITY},
        {{NAN, 1.0}, 2, NAN, NAN},
    };
    char text[256], a[64], b[64];
    bool ok = gives(conn, "MATCH (n) DELETE n", "");
    for (uint32_t g = 0; g < sizeof groups / sizeof groups[0]; g++) {
        snprintf(text, sizeof text, "UNWIND range(1, %u) AS i CREATE (:F {g: %u, x: 0.0})", zeros / 2, g);
        ok &= gives(conn, text, "");
        for (uint32_t i = 0; i < groups[g].n; i++) {
            float_literal(a, sizeof a, groups[g].values[i]);
            snprintf(text, sizeof text, "CREATE (:F {g: %u, x: %s})", g, a);
            ok &= gives(conn, text, "");
        }
        snprintf(text, sizeof text, "UNWIND range(1, %u) AS i CREATE (:F {g: %u, x: 0.0})", zeros - zeros / 2, g);
        ok &= gives(conn, text, "");
    }
    for (uint32_t g = 0; g < sizeof groups / sizeof groups[0]; g++) {
        const double sum = groups[g].sum, avg = groups[g].avg;
        float_literal(a, sizeof a, sum);
        float_literal(b, sizeof b, avg);
        snprintf(text, sizeof text, "MATCH (n:F {g: %u}) WITH sum(n.x) AS s, avg(n.x) AS a RETURN %s%s, %s%s", g,
                 isnan(sum) ? "s <> s" : "s = ", isnan(sum) ? "" : a, isnan(avg) ? "a <> a" : "a = ",
                 isnan(avg) ? "" : b);
        ok &= gives(conn, text, "true,true;");
    }
    return ok;
}

/* Sums and averages of adversarial floats equal the correctly rounded exact ones at every N and limit. */
CN_TEST(u_op_float_order)
{
    for (uint32_t l = 0; l < 2; l++)
        for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
            char path[MAX_PATH];
            cn_db database;
            cn_conn conn;
            const uint64_t limit = l == 0 ? 1ull << 30 : api_minimum_memory(every_n[i]);
            CN_CHECK(limit != 0 && open_at("float_order", every_n[i], limit, path, &database, &conn));
            CN_CHECK(float_sums_exact(conn));
            CN_CHECK(close_at(path, database, conn));
        }
}

/* Of two failing rows in different morsels, the one with the smaller identity is reported, in every run. */
CN_TEST(u_exec_smallest_error)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("smallest_error", 16, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "UNWIND range(1, 40000) AS i CREATE (:R {i: i, s: 'x'})", ""));
    for (uint32_t run_i = 0; run_i < 5; run_i++) {
        CN_CHECK(run(conn, CN_LANG_OPENCYPHER,
                     "MATCH (n:R) RETURN CASE WHEN n.i = 7 THEN 1 / 0 WHEN n.i = 39000 THEN n.s - 1 END") ==
                 CN_ERR_ARGUMENT);
        CN_CHECK(run(conn, CN_LANG_OPENCYPHER,
                     "MATCH (n:R) RETURN CASE WHEN n.i = 39000 THEN 1 / 0 WHEN n.i = 7 THEN n.s - 1 END") ==
                 CN_ERR_TYPE);
    }
    CN_CHECK(close_at(path, database, conn));
}

/* A statement of 1,000 nested CALL subqueries runs, and no internal status reaches the API. */
CN_TEST(u_exec_call_status)
{
    enum : uint32_t { DEPTH = 1000 };
    static char text[DEPTH * 40 + 64];
    char head[16];
    size_t len = 0;
    for (uint32_t i = 0; i < DEPTH; i++) len += (size_t)snprintf(text + len, sizeof text - len, "CALL { ");
    len += (size_t)snprintf(text + len, sizeof text - len, "RETURN 1 AS x0 ");
    for (uint32_t i = 1; i <= DEPTH; i++)
        len += (size_t)snprintf(text + len, sizeof text - len, "} RETURN x%u AS x%u ", i - 1, i);
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("call_status", 4, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, text, "1;"));
    for (uint32_t depth = 1; depth <= 64; depth *= 2) {
        len = 0;
        for (uint32_t i = 0; i < depth; i++) len += (size_t)snprintf(text + len, sizeof text - len, "CALL { ");
        len += (size_t)snprintf(text + len, sizeof text - len, "UNWIND range(1, 3) AS x0 RETURN x0 ");
        for (uint32_t i = 1; i <= depth; i++)
            len += (size_t)snprintf(text + len, sizeof text - len, "} RETURN x%u AS x%u ", i - 1, i);
        snprintf(head, sizeof head, "%u", depth);
        const cn_status status = run(conn, CN_LANG_OPENCYPHER, text);
        if (status != CN_OK || strcmp(got, "1;2;3;") != 0) printf("  depth %s: %u %s\n", head, status, got);
        CN_CHECK(status == CN_OK && strcmp(got, "1;2;3;") == 0);
    }
    CN_CHECK(close_at(path, database, conn));
}

struct canceller {
    cn_db database;
    cn_conn conn;
    _Atomic ULONGLONG at; /* the tick count of the cancel */
};

/* Cancels the connection's call half a second after the statement starts. */
static DWORD WINAPI cancel_later(void *arg)
{
    struct canceller *c = arg;
    Sleep(500);
    atomic_store(&c->at, GetTickCount64());
    cn_cancel(c->conn);
    return 0;
}

/* The statement is cancelled within a second of cn_cancel. */
static bool cancelled_soon(struct canceller *c, const char *text)
{
    atomic_store(&c->at, 0);
    HANDLE thread = CreateThread(nullptr, 0, cancel_later, c, 0, nullptr);
    if (thread == nullptr) return false;
    const cn_status status = run(c->conn, CN_LANG_OPENCYPHER, text);
    const ULONGLONG end = GetTickCount64();
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    const ULONGLONG at = atomic_load(&c->at);
    if (status == CN_ERR_CANCELLED && at != 0 && end - at < 1000) return true;
    printf("  %.60s: status %u, %lld ms after the cancel\n", text, status, (long long)(end - at));
    fflush(stdout);
    return false;
}

/* Statements that each keep their result, and so their grant, open, until one waits for admission. */
struct holders {
    cn_db database;
    cn_conn conns[64];
    cn_stmt stmts[64];
    cn_result results[64];
    _Atomic uint32_t held; /* results[0 .. held) are open */
    uint32_t prepared;     /* stmts[0 .. prepared) are open: the wait may come at prepare or at execute */
    cn_status last;        /* what the waiting statement ended with */
};

static DWORD WINAPI hold_until_wait(void *arg)
{
    struct holders *h = arg;
    static const char text[] = "UNWIND range(1, 100000) AS i RETURN i";
    for (uint32_t i = 0; i < 64; i++) {
        h->last = cn_connect(h->database, &h->conns[i], nullptr);
        if (h->last == CN_OK)
            h->last = cn_prepare(h->conns[i], CN_LANG_OPENCYPHER, text, strlen(text), 0, &h->stmts[i], nullptr);
        if (h->last == CN_OK) h->prepared = i + 1;
        if (h->last == CN_OK) h->last = cn_execute(h->stmts[i], &h->results[i], nullptr);
        if (h->last != CN_OK) break;
        atomic_store(&h->held, i + 1);
    }
    return 0;
}

/* Cancels a long expression, a 1 GiB value, a sort's merge and an admission wait. */
CN_TEST(u_exec_cancel)
{
    char path[MAX_PATH];
    static struct canceller c;
    CN_CHECK(open_at("cancel", 4, 256ull << 20, path, &c.database, &c.conn));
    // Each runs for tens of seconds when nothing stops it.
    CN_CHECK(cancelled_soon(&c, "RETURN reduce(s = 0, x IN range(1, 30000000) | s + x)"));
    CN_CHECK(cancelled_soon(&c, "UNWIND range(1, 20000000) AS i WITH i ORDER BY (i * 7919) % 20000003 "
                                "RETURN count(*)"));
    CN_CHECK(close_at(path, c.database, c.conn));

    static struct holders h;
    CN_CHECK(open_at("cancel_wait", 2, 32ull << 20, path, &h.database, &c.conn));
    HANDLE thread = CreateThread(nullptr, 0, hold_until_wait, &h, 0, nullptr);
    CN_CHECK(thread != nullptr);
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    const ULONGLONG until = GetTickCount64() + 60000;
    while (cn_memory_stats(h.database, &stats) == CN_OK && stats.admissions_waiting == 0 &&
           WaitForSingleObject(thread, 1) == WAIT_TIMEOUT && GetTickCount64() < until) {
    }
    const uint32_t held = atomic_load(&h.held);
    CN_CHECK(stats.admissions_waiting == 1 && held < 64);
    if (held == 64 || stats.admissions_waiting != 1) return;
    const ULONGLONG at = GetTickCount64();
    CN_CHECK(cn_cancel(h.conns[held]) == CN_OK);
    CN_CHECK(WaitForSingleObject(thread, 60000) == WAIT_OBJECT_0 && CloseHandle(thread));
    CN_CHECK(h.last == CN_ERR_CANCELLED && GetTickCount64() - at < 1000);
    for (uint32_t i = 0; i < held; i++) CN_CHECK(cn_result_close(h.results[i]) == CN_OK);
    for (uint32_t i = 0; i < h.prepared; i++) CN_CHECK(cn_stmt_close(h.stmts[i]) == CN_OK);
    for (uint32_t i = 0; i <= held; i++) CN_CHECK(cn_disconnect(h.conns[i]) == CN_OK);
    CN_CHECK(close_at(path, h.database, c.conn));

    // Last, as a cancel that does not land leaves this one running for minutes.
    CN_CHECK(open_at("cancel", 4, 256ull << 20, path, &c.database, &c.conn));
    CN_CHECK(cancelled_soon(&c, "RETURN size(reduce(s = 'a', x IN range(1, 30) | s + s))"));
    CN_CHECK(close_at(path, c.database, c.conn));
}

/* The rows of each statement at the smallest limit, which the same statements must give again at 4 GiB. */
static const char *const grant_statements[] = {
    "UNWIND [9223372036854775807, 1, -1] AS x RETURN sum(x)",
    "UNWIND [1, 9223372036854775807, -1] AS x RETURN sum(x)",
    "UNWIND [1, 1.0] AS x RETURN min(x), max(x)",
    "UNWIND [1.0, 1] AS x RETURN min(x), max(x)",
    ("UNWIND range(0, 199999) AS i WITH i % 50000 AS g, "
     "CASE i / 50000 WHEN 0 THEN 9223372036854775807 WHEN 1 THEN 1 WHEN 2 THEN -1 ELSE 0 END AS x "
     "WITH g, sum(x) AS s RETURN count(*), min(s), max(s)"),
    ("UNWIND range(0, 99999) AS i WITH i % 50000 AS g, CASE i / 50000 WHEN 0 THEN 1 ELSE 1.0 END AS x "
     "WITH g, min(x) AS m RETURN count(*), sum(CASE WHEN toString(m) = '1' THEN 1 ELSE 0 END)"),
};

/* sum over MAX, 1, -1 and min over 1, 1.0 give the same answer at the smallest limit and at 4 GiB. */
CN_TEST(u_op_aggregate_grant_independent)
{
    enum : uint32_t { STATEMENTS = sizeof grant_statements / sizeof grant_statements[0] };
    static char first[STATEMENTS][256];
    const uint64_t limits[] = {api_minimum_memory(2), 4ull << 30};
    CN_CHECK(limits[0] != 0);
    for (uint32_t l = 0; l < 2; l++) {
        char path[MAX_PATH];
        cn_db database;
        cn_conn conn;
        CN_CHECK(open_at("grant_independent", 2, limits[l], path, &database, &conn));
        for (uint32_t i = 0; i < STATEMENTS; i++) {
            const cn_status status = run(conn, CN_LANG_OPENCYPHER, grant_statements[i]);
            if (status != CN_OK) printf("  %s\n  status %u %s\n", grant_statements[i], status, cn_error_message(&error));
            CN_CHECK(status == CN_OK);
            if (l == 0) snprintf(first[i], sizeof first[i], "%s", got);
            if (l == 1 && strcmp(first[i], got) != 0)
                printf("  %s\n  %s at the smallest limit, %s at 4 GiB\n", grant_statements[i], first[i], got);
            CN_CHECK(strcmp(first[i], got) == 0);
        }
        CN_CHECK(strcmp(first[0], "9223372036854775807;") == 0 && strcmp(first[1], first[0]) == 0);
        CN_CHECK(strcmp(first[4], "50000,9223372036854775807,9223372036854775807;") == 0);
        CN_CHECK(close_at(path, database, conn));
    }
}

/* The temp bytes the last statement wrote, from its STMT_END. */
static bool temp_written(cn_db database, uint64_t *bytes)
{
    static cn_event events[910];
    uint32_t n = 0;
    uint64_t lost = 0;
    if (cn_events_read(database, events, 910, &n, &lost) != CN_OK || lost != 0) return false;
    for (uint32_t i = n; i-- > 0;)
        if (events[i].kind == CN_EVENT_STMT_END) {
            *bytes = events[i].counters[2];
            return true;
        }
    return false;
}

CN_TEST(u_op_hagg_temp_volume)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    uint64_t bytes = 0;
    CN_CHECK(open_at("hagg_volume", 1, api_minimum_memory(1), path, &database, &conn));
    temp_written(database, &bytes);
    CN_CHECK(gives(conn, "UNWIND range(1, 2000000) AS i RETURN i % 1000000 AS g, count(*), sum(i) "
                         "ORDER BY g LIMIT 1", "0,2,3000000;"));
    CN_CHECK(temp_written(database, &bytes));
    printf("  hash aggregate wrote %llu temp bytes\n", (unsigned long long)bytes);
    CN_CHECK(bytes > 0 && bytes <= 12ull * 2000000 * 48);
    CN_CHECK(close_at(path, database, conn));
}

/* Ungrouped aggregates and a count grouped on ordered input stream without temp; an unordered grouping sorts. */
CN_TEST(u_op_aggregate_stream)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    uint64_t bytes = 1;
    scratch_path(path, sizeof path, "aggregate_stream");
    cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
        .struct_size = sizeof options, .memory_limit = api_minimum_memory(2), .threads = 2, .temp_max_bytes = 64ull << 20};
    CN_CHECK(options.memory_limit != 0 && cn_open(path, strlen(path), &options, &database, &error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    temp_written(database, &bytes); // drops the events of the open
    CN_CHECK(gives(conn, "UNWIND range(1, 4000000) AS x RETURN count(*), sum(x), min(x)", "4000000,8000002000000,1;"));
    CN_CHECK(temp_written(database, &bytes) && bytes == 0);
    CN_CHECK(gives(conn, "UNWIND range(1, 2000000) AS g WITH g, count(*) AS c RETURN count(*), sum(c)",
                   "2000000,2000000;"));
    CN_CHECK(temp_written(database, &bytes) && bytes == 0);
    // Unordered groups spill from the hash table; 2,000,000 of them, 80 bytes each, would not fit 64 MiB of temp.
    CN_CHECK(gives(conn,
                   "UNWIND range(1, 200000) AS i WITH (i * 7919) % 200003 AS g, count(*) AS c "
                   "RETURN count(*), sum(c)",
                   "200000,200000;"));
    CN_CHECK(temp_written(database, &bytes) && bytes > 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* Inserts the triples <x:s{i}> <x:p> <x:o{i}> for i in [from, to), as many statements as the text needs. */
static bool insert_pairs(cn_conn conn, uint32_t from, uint32_t to)
{
    static char text[1u << 20];
    for (uint32_t i = from; i < to;) {
        size_t len = (size_t)snprintf(text, sizeof text, "PREFIX x: <http://x/> INSERT DATA { ");
        for (; i < to && len + 64 < sizeof text; i++)
            len += (size_t)snprintf(text + len, sizeof text - len, "x:s%u x:p x:o%u . ", i, i);
        snprintf(text + len, sizeof text - len, "}");
        if (!gives_in(conn, CN_LANG_SPARQL, text, "")) return false;
    }
    return true;
}

/* DELETE/INSERT swapping subject and object leaves both triples of a pair that swap into each other. */
CN_TEST(u_op_update_quads_swap)
{
    for (uint32_t l = 0; l < 2; l++)
        for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
            char path[MAX_PATH];
            cn_db database;
            cn_conn conn;
            // Read before the open: api_minimum_memory opens a database of its own.
            const uint64_t limit = l == 0 ? api_minimum_memory(every_n[i]) : 256ull << 20;
            CN_CHECK(open_at("quads_swap", every_n[i], 256ull << 20, path, &database, &conn));
            CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                              "PREFIX x: <http://x/> INSERT DATA { x:a x:p x:b . x:b x:p x:a }", ""));
            // Rows past the smallest grant make the solution spool go to temp.
            CN_CHECK(insert_pairs(conn, 0, 5000));
            // The update runs at the smallest limit, so its spool goes to temp, and at 256 MiB.
            cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                       .struct_size = sizeof options, .memory_limit = limit, .threads = every_n[i]};
            CN_CHECK(limit != 0 && cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
            CN_CHECK(cn_open(path, strlen(path), &options, &database, &error) == CN_OK &&
                     cn_connect(database, &conn, nullptr) == CN_OK);
            CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                              "PREFIX x: <http://x/> DELETE { ?s x:p ?o } INSERT { ?o x:p ?s } WHERE { ?s x:p ?o }",
                              ""));
            uint64_t bytes = 0;
            if (l == 0) CN_CHECK(temp_written(database, &bytes) && bytes > 0);
            CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                              "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { x:a x:p x:b . x:b x:p x:a }",
                              "1;"));
            CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                              "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { ?s x:p ?o }", "5002;"));
            CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                              "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { x:o7 x:p x:s7 . x:o4999 x:p x:s4999 }",
                              "1;"));
            CN_CHECK(close_at(path, database, conn));
        }
}

/* MINUS of two 10^5-row bound results ends in merge time; unbound cases follow the definition of MINUS. */
CN_TEST(u_op_minus_merge)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("minus_merge", 4, 256ull << 20, path, &database, &conn));
    CN_CHECK(insert_pairs(conn, 0, 100000));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX x: <http://x/> INSERT { ?s x:q ?o } WHERE { ?s x:p ?o FILTER(STRLEN(STR(?s)) < 15) }",
                      ""));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL, "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { ?s x:q ?o }",
                      "10000;"));
    const ULONGLONG start = GetTickCount64();
    // 10^5 - 10^4 subjects have no x:q twin: s0 to s9999 are 14 characters or fewer.
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { ?s x:p ?o MINUS { ?s x:q ?o } }",
                      "90000;"));
    CN_CHECK(GetTickCount64() - start < 120000);
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "SELECT ?x ?y WHERE { VALUES (?x ?y) { (1 UNDEF) (2 2) (3 UNDEF) (UNDEF 4) } "
                      "MINUS { VALUES (?x ?y) { (1 9) (UNDEF 2) (5 UNDEF) } } } ORDER BY ?x ?y",
                      "-,4;3,-;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "SELECT ?x WHERE { VALUES ?x { 1 2 } MINUS { VALUES ?y { 1 2 } } } ORDER BY ?x", "1;2;"));
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_op_in_long_list)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("in_long", 2, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "UNWIND range(1,100000) AS i CREATE (:N {k:i})", ""));
    static char q[800000];
    size_t len = (size_t)snprintf(q, sizeof q, "MATCH (n:N) WHERE n.k IN [");
    for (uint32_t i = 0; i < 100000; i++)
        len += (size_t)snprintf(q + len, sizeof q - len, "%u,", i * 2);
    snprintf(q + len - 1, sizeof q - len + 1, "] RETURN count(*)");
    for (int indexed = 0; indexed <= 1; indexed++) {
        if (indexed) CN_CHECK(gives(conn, "CREATE INDEX FOR (n:N) ON (n.k)", ""));
        ULONGLONG start = GetTickCount64();
        CN_CHECK(gives(conn, q, "50000;"));
        CN_CHECK(GetTickCount64() - start < 10000);
        CN_CHECK(gives(conn, "MATCH (n:N) WHERE n.k = 3 AND NOT n.k IN [1,null] RETURN count(*)", "0;"));
    }
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_op_batch_set)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("batch_set", 2, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "UNWIND range(1,100) AS i CREATE (:N {k:i})", ""));
    CN_CHECK(gives(conn, "MATCH (a:N) SET a.k = a.k + 1 RETURN sum(a.k)", "5150;"));
    CN_CHECK(gives(conn, "MATCH (a:N) WITH a ORDER BY a.k DESC SET a.k = a.k - 1", ""));
    CN_CHECK(gives(conn, "MATCH (a:N) RETURN sum(a.k)", "5050;"));
    CN_CHECK(gives(conn, "MATCH (a:N {k: 1}) UNWIND [1,2] AS i SET a.k = a.k + 1", ""));
    CN_CHECK(gives(conn, "MATCH (a:N) RETURN sum(a.k)", "5052;"));
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_op_optional_columns)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("optional_columns", 2, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "CREATE (:D {k: 1})-[:R]->(:D {k: 2}), (:D {k: 3})", ""));
    const char *query = "EXPLAIN MATCH (a:D) WHERE a.k < 3 OPTIONAL MATCH (a)-[:R]->(b:D) "
                        "WHERE b.k > a.k RETURN count(*), count(b)";
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, query) == CN_OK);
    const char *scan = strstr(got, ",Scan,");
    CN_CHECK(scan != nullptr && strstr(scan, ",5,") != nullptr);
    CN_CHECK(gives(conn, query + 8, "2,1;"));
    CN_CHECK(gives(conn, "CREATE (a:X {s:'', ok:false}), (b:X {s:'', ok:true}), (c:X {s:'x'}), "
                         "(d:Y {s:'', ok:true}), (a)-[:R]->(b), (a)-[:R]->(b), (a)-[:R]->(c), (a)-[:R]->(d)", ""));
    query = "EXPLAIN MATCH (a:X)-[:R]->(b:X) WHERE a.s = b.s RETURN count(*)";
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, query) == CN_OK);
    CN_CHECK(strstr(got, ",Expand,") && !strstr(got, ",Filter,"));
    CN_CHECK(gives(conn, query + 8, "2;"));
    CN_CHECK(gives(conn, "UNWIND range(1,100) AS i CREATE (:X {s:'z', ok:false})", ""));
    const char *distinct = "EXPLAIN MATCH (a:X)-[:R]->(b:X) WHERE a.s = b.s RETURN count(DISTINCT a)";
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, distinct) == CN_OK && !strstr(got, ",HashDistinct,"));
    CN_CHECK(gives(conn, distinct + 8, "1;"));
    CN_CHECK(gives(conn, query + 8, "2;"));
    CN_CHECK(gives(conn, "MATCH (a:X) OPTIONAL MATCH (a)-[:R]->(b:X) WHERE b.ok = true RETURN count(*), count(b)",
                   "104,2;"));
    CN_CHECK(gives(conn, "CREATE (:X {s:4})-[:R]->(:X {s:4.0})", ""));
    CN_CHECK(gives(conn, query + 8, "3;"));
    CN_CHECK(gives(conn, distinct + 8, "2;"));
    CN_CHECK(gives(conn, "CREATE (a:J)-[:P]->(a), (a)-[:P]->(a), (a)-[:P]->(b:J), (b)-[:P]->(:Y)", ""));
    const char *pairs = "MATCH (:J)-[:P]->()-[:P]->(:J) RETURN count(*)";
    CN_CHECK(gives(conn, pairs, "4;") && gives(conn, pairs, "4;"));
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(gives(conn, "MATCH (a:J) CREATE (a)-[:P]->(a)", ""));
    CN_CHECK(gives(conn, pairs, "10;"));
    CN_CHECK(cn_rollback(conn) == CN_OK && gives(conn, pairs, "4;"));
    CN_CHECK(gives(conn, "MATCH (a:J) CREATE (a)-[:P]->(a)", ""));
    CN_CHECK(gives(conn, pairs, "10;") && gives(conn, pairs, "10;"));
    CN_CHECK(gives(conn, "MATCH (a:X) WHERE a.ok = true OPTIONAL MATCH (a)-[r:R]->(b:X) WHERE b.ok = true "
                         "RETURN count(b), count(*), count(r)", "0,1,0;"));
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_op_ordered_edges)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("ordered_edges", 2, 32ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "CREATE (a:J)-[:P]->(b:J)-[:P]->(c:J), (a)-[:P]->(:K)-[:P]->(c)", ""));
    const char *path_count = "MATCH (:J)-[:P]->(:J)-[:P]->(:J) RETURN count(*)";
    CN_CHECK(gives(conn, path_count, "1;") && gives(conn, path_count, "1;"));
    CN_CHECK(gives(conn, "MATCH (:J)-[:P]->()-[:P]->(:J) RETURN count(*)", "2;"));
    CN_CHECK(gives(conn, "MATCH (:J)-[:P]->(:K)-[:P]->(:J) RETURN count(*)", "1;"));
    CN_CHECK(gives(conn, "MATCH (:J)-[:P]->(:J) RETURN count(*)", "2;"));
    CN_CHECK(gives(conn, "MATCH (a:J)-[:P]->(b) WHERE id(a) = 1 RETURN count(*)", "2;"));
    CN_CHECK(gives(conn, "MATCH (:J)-[:P]->(b) RETURN count(*)", "3;"));
    CN_CHECK(gives(conn, "MATCH (a:J)-[]->(b) RETURN sum(1)", "3;"));
    CN_CHECK(gives(conn, "CREATE (:S)", ""));
    CN_CHECK(gives(conn, "MATCH (s:S) UNWIND range(1,1100) AS i CREATE (s)-[:E]->(:T {v:i})", ""));
    CN_CHECK(gives(conn, "MATCH (s:S)-[:E]->(t:T) RETURN sum(t.v)", "605550;"));
    CN_CHECK(gives(conn, "MATCH (s:S)-[:E]->(t:T) RETURN count(*)", "1100;"));
    CN_CHECK(gives(conn, "MATCH (t:T)<-[:E]-(s:S) RETURN count(*)", "1100;"));
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_op_date_bounds)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("date_bounds", 2, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "CREATE (:D {d: date('2020-02-29')}), (:D {d: date('2020-03-01')}), (:D)", ""));
    const char *query = "EXPLAIN MATCH (n:D) WHERE n.d >= date('2020-02-29') AND n.d < date('2020-03-01') "
                        "RETURN count(*)";
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, query) == CN_OK);
    CN_CHECK(strstr(got, ",Scan,") != nullptr && strstr(got, ",Filter,") == nullptr);
    CN_CHECK(gives(conn, query + 8, "1;"));
    CN_CHECK(gives(conn, "MATCH (n:Empty) WHERE n.d < date('2021-02-29') RETURN count(*)", "0;"));
    CN_CHECK(gives(conn, "CREATE (:D {s:'abc', k:1}), (:D {s:'abd', k:2}), (:D {s:'a', k:1})", ""));
    query = "EXPLAIN MATCH (n:D) WHERE n.s STARTS WITH 'ab' AND n.k < 2 RETURN n.s";
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, query) == CN_OK);
    CN_CHECK(strstr(got, ",Scan,") != nullptr && strstr(got, ",Filter,") == nullptr);
    CN_CHECK(gives(conn, query + 8, "abc;"));
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_op_path_start)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("path_start", 2, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "CREATE (:C {i: 0})-[:NEXT]->(:C {i: 1})-[:NEXT]->(:C {i: 2})-[:NEXT]->(:C {i: 3})", ""));
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, "EXPLAIN MATCH p = (a:C {i: 0})-[:NEXT*2]->(b:C) RETURN p") == CN_OK);
    const char *search = strstr(got, ",PathSearch,");
    CN_CHECK(search != nullptr && strstr(search, ",Filter,") != nullptr);
    CN_CHECK(gives(conn, "MATCH p = (a:C {i: 0})-[:NEXT*2]->(b:C) RETURN length(p), b.i", "2,2;"));
    CN_CHECK(gives(conn, "MATCH p = (a:C)-[:NEXT*2]->(b:C) WHERE p IS NOT NULL RETURN count(*)", "2;"));
    const char *bound = "EXPLAIN MATCH (a:C {i: 0}), (b:C {i: 3}) "
                        "MATCH p = shortestPath((a)-[:NEXT*]->(b)) RETURN length(p)";
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, bound) == CN_OK);
    search = strstr(got, ",PathSearch,");
    const char *filter = strstr(got, ",Filter,");
    const char *join = strstr(got, ",Join,");
    CN_CHECK(search != nullptr && join != nullptr && search < join);
    CN_CHECK(filter != nullptr && filter > join && strstr(filter + 1, ",Filter,") != nullptr);
    CN_CHECK(strstr(join, ",Project,") != nullptr);
    CN_CHECK(gives(conn, bound + 8, "3;"));
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_exec_no_pin_return)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("no_pin", 4, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "CREATE (:A {k: 1})-[:R]->()-[:R]->()-[:R]->()-[:R]->()-[:R]->()-[:R]->()"
                         "-[:R]->()-[:R]->(:B {k: 2})", ""));
    CN_CHECK(gives(conn, "MATCH (a:A)-[:R]->()-[:R]->()-[:R]->()-[:R]->()-[:R]->()-[:R]->()"
                         "-[:R]->()-[:R]->(b:B) RETURN b.k ORDER BY b.k", "2;"));
    CN_CHECK(close_at(path, database, conn));
}

/* A stage of 64 operators and a plan of 5,000 stages run within the stack bound. */
CN_TEST(u_exec_emit_stack)
{
    enum : uint32_t { STAGES = 5000, CHAIN = 64 };
    static char text[STAGES * 64 + 256];
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("emit_stack", 4, 256ull << 20, path, &database, &conn));
    size_t len = (size_t)snprintf(text, sizeof text, "UNWIND [3, 1, 2] AS x0 ");
    for (uint32_t i = 1; i <= CHAIN; i++)
        len += (size_t)snprintf(text + len, sizeof text - len, "WITH x%u + 1 AS x%u WHERE x%u > %u ", i - 1, i, i, i);
    snprintf(text + len, sizeof text - len, "RETURN sum(x%u)", CHAIN);
    CN_CHECK(gives(conn, text, "198;"));
    // Every ORDER BY between two projections is a stage cut.
    len = (size_t)snprintf(text, sizeof text, "UNWIND [3, 1, 2] AS x0 ");
    for (uint32_t i = 1; i <= STAGES; i++)
        len += (size_t)snprintf(text + len, sizeof text - len, "WITH x%u %% 1000 + 1 AS x%u ORDER BY x%u%s ", i - 1, i,
                                i, i % 2 != 0 ? " DESC" : "");
    snprintf(text + len, sizeof text - len, "RETURN sum(x%u)", STAGES);
    CN_CHECK(gives(conn, text, "6;"));
    CN_CHECK(close_at(path, database, conn));
}

/* A 2,000-byte value fanned out to 10^5 rows, joined and sorted, is counted once per row and freed once; a stream of
 * large values passes through a temp limit far below their total size. */
CN_TEST(u_exec_lob_refcount)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "lob_refcount");
    cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
        .struct_size = sizeof options, .memory_limit = 96ull << 20, .threads = 4, .temp_max_bytes = 64ull << 20};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, &error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(gives(conn,
                   "CREATE (a:Big {big: reduce(s = '', x IN range(1, 100) | s + 'abcdefghijklmnopqrst')}) "
                   "WITH a UNWIND range(1, 100000) AS k CREATE (a)-[:R]->(:B {k: k})",
                   ""));
    CN_CHECK(gives(conn,
                   "MATCH (a:Big)-[:R]->(b:B) WITH a.big AS v, b ORDER BY b.k DESC "
                   "MATCH (b)<-[:R]-(c:Big) RETURN count(*), sum(size(v)), min(v = c.big)",
                   "100000,200000000,true;"));
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.temp_bytes == 0);
    CN_CHECK(gives(conn,
                   "UNWIND range(1, 200000) AS i "
                   "WITH reduce(s = toString(i), x IN range(1, 40) | s + 'abcdefghijklmnopqrstuvwxyz0123456789-_+=') AS v "
                   "RETURN count(*), sum(size(v))",
                   "200000,321088895;"));
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.temp_bytes == 0);
    // A string joined piece by piece: 6,000 values of 180 MB in all, of which only the last two are held.
    CN_CHECK(gives(conn, "RETURN size(reduce(s = '', x IN range(1, 6000) | s + 'abcdefghij'))", "60000;"));
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.temp_bytes == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}
