/* The operator rules of 10-operators.md through the public API: visibility of a statement's own writes, early stops,
 * exact aggregates, error identity, cancellation and streaming, at several worker counts and limits. */
#include "engine_test.h"

#include <float.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>

enum : uint32_t { TEXT_MAX = 1u << 13 };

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
    printf("  %.300s\n  status %u %s\n  rows %s\n  want %s\n", text, status, status ? cn_error_message(&error) : "",
           got, rows);
    return false;
}

static bool gives(cn_conn conn, const char *text, const char *rows)
{
    return gives_in(conn, CN_LANG_OPENCYPHER, text, rows);
}

/* A fresh database with N workers and this limit, with one connection. */
static bool open_at(const char *name, uint32_t threads, uint64_t limit, char *path, cn_db *database, cn_conn *conn)
{
    char tagged[64];
    snprintf(tagged, sizeof tagged, "%s_%u_%llu", name, threads, (unsigned long long)(limit >> 20));
    scratch_path(path, CN_TEST_PATH, tagged);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = limit,
                               .threads = threads};
    cn_status status = cn_open(path, strlen(path), &options, database, &error);
    if (status != CN_OK) {
        printf("  open %s at N=%u: %u %s\n", tagged, threads, status, cn_error_message(&error));
        return false;
    }
    return cn_connect(*database, conn, nullptr) == CN_OK;
}

static bool close_at(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && cn_test_remove(path);
}

static const uint32_t every_n[] = {1, 4, 16};

/* A statement's own writes and the reads before them: TCK Create3[3, 4], Merge1[14], List12[1, 2]. */
CN_TEST(u_op_eager_visibility)
{
    for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
        char path[CN_TEST_PATH];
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
        char path[CN_TEST_PATH];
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
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("percentile", 4, 256ull << 20, path, &database, &conn));
    static const char groups[] = "WITH CASE WHEN i = 1 THEN 'a' WHEN i <= 3 THEN 'b' ELSE 'c' END AS g, "
                                 "CASE WHEN i = 1 THEN 5 WHEN i <= 3 THEN 2 * i - 3 ELSE i - 3 END AS x ";
    char text[512];
    snprintf(text, sizeof text,
             "UNWIND range(1, 1000003) AS i %s"
             "RETURN g, percentileCont(x, 0.5), percentileDisc(x, 0.5) ORDER BY g",
             groups);
    CN_CHECK(gives(conn, text, "a,5.0,5;b,2.0,1;c,500000.5,500000;"));
    snprintf(text, sizeof text,
             "UNWIND range(1, 13) AS i %s"
             "RETURN g, percentileCont(x, 0.25), percentileDisc(x, 0.9), percentileCont(x, 0.0), "
             "percentileDisc(x, 1.0) ORDER BY g",
             groups);
    CN_CHECK(gives(conn, text, "a,5.0,5,5.0,5;b,1.5,3,1.0,3;c,3.25,9,1.0,10;"));
    CN_CHECK(close_at(path, database, conn));
}

/* Writes value as a Cypher float literal that is rounded to the nearest binary64 and read back exactly. */
static void float_literal(char *out, size_t cap, double value)
{
    if (isnan(value))
        snprintf(out, cap, "(0.0 / 0.0)");
    else if (isinf(value))
        snprintf(out, cap, "(%s1.0e308 * 10.0)", value < 0 ? "-" : "");
    else
        snprintf(out, cap, "%.17g", value);
}

/* The floats of each group, a count of zeros spread across the input, and the correctly rounded sum and average. */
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
                 isnan(sum) ? "s <> s" : "s = ", isnan(sum) ? "" : a,
                 isnan(avg) ? "a <> a" : "a = ", isnan(avg) ? "" : b);
        ok &= gives(conn, text, "true,true;");
    }
    return ok;
}

/* Sums and averages of adversarial floats equal the correctly rounded exact ones at every N and limit. */
CN_TEST(u_op_float_order)
{
    for (uint32_t l = 0; l < 2; l++)
        for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
            char path[CN_TEST_PATH];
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
    char path[CN_TEST_PATH];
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
    char path[CN_TEST_PATH];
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
    _Atomic uint64_t at; /* the tick count of the cancel */
};

/* Cancels the connection's call half a second after the statement starts. */
static int cancel_later(void *arg)
{
    struct canceller *c = arg;
    cn_test_sleep(500);
    atomic_store(&c->at, cn_test_ms());
    cn_cancel(c->conn);
    return 0;
}

/* The statement ends cancelled; under b_api_engine within a second of cn_cancel. */
static bool cancelled_soon(struct canceller *c, const char *text)
{
    atomic_store(&c->at, 0);
    cn_test_thread *thread = cn_test_thread_start(cancel_later, c);
    if (thread == nullptr) return false;
    const cn_status status = run(c->conn, CN_LANG_OPENCYPHER, text);
    const uint64_t end = cn_test_ms();
    cn_test_thread_wait(thread, UINT32_MAX, nullptr);
    const uint64_t at = atomic_load(&c->at);
    if (status == CN_ERR_CANCELLED && at != 0 && (!cn_test_timed() || end - at < 1000)) return true;
    printf("  %.60s: status %u, %lld ms after the cancel\n", text, status, (long long)(end - at));
    fflush(stdout);
    return false;
}

struct waiter {
    cn_conn conn;
    cn_stmt stmt;
    cn_status status;
};

static int execute_waiter(void *arg)
{
    struct waiter *w = arg;
    cn_result result;
    w->status = cn_execute(w->stmt, &result, nullptr);
    if (w->status == CN_OK) (void)cn_result_close(result);
    return 0;
}

/* Cancels a long expression, a 1 GiB value, a sort's merge and an admission wait. */
CN_TEST(u_exec_cancel)
{
    char path[CN_TEST_PATH];
    static struct canceller c;
    CN_CHECK(open_at("cancel", 4, 256ull << 20, path, &c.database, &c.conn));
    // Each runs for tens of seconds when nothing stops it.
    CN_CHECK(cancelled_soon(&c, "RETURN reduce(s = 0, x IN range(1, 30000000) | s + x)"));
    CN_CHECK(cancelled_soon(&c, "UNWIND range(1, 20000000) AS i WITH i ORDER BY (i * 7919) % 20000003 "
                                "RETURN count(*)"));
    CN_CHECK(close_at(path, c.database, c.conn));

    static struct holder holder;
    struct waiter waiter = {0};
    cn_db database;
    scratch_path(path, sizeof path, "cancel_wait");
    CN_CHECK(one_grant_open(path, 2, &database) == CN_OK && cn_connect(database, &waiter.conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(waiter.conn, CN_LANG_OPENCYPHER, "RETURN 1", 8, 0, &waiter.stmt, nullptr) == CN_OK);
    CN_CHECK(holder_start(database, &holder));
    cn_test_thread *thread = cn_test_thread_start(execute_waiter, &waiter);
    CN_CHECK(thread != nullptr);
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    bool ended = false;
    while (cn_memory_stats(database, &stats) == CN_OK && stats.admissions_waiting == 0 &&
           !(ended = cn_test_thread_wait(thread, 1, nullptr))) {
    }
    CN_CHECK(stats.admissions_waiting == 1);
    const uint64_t at = cn_test_ms();
    CN_CHECK(cn_cancel(waiter.conn) == CN_OK);
    CN_CHECK(ended || cn_test_thread_wait(thread, UINT32_MAX, nullptr));
    CN_CHECK(waiter.status == CN_ERR_CANCELLED && (!cn_test_timed() || cn_test_ms() - at < 1000));
    CN_CHECK(holder_end(&holder));
    CN_CHECK(cn_stmt_close(waiter.stmt) == CN_OK);
    CN_CHECK(close_at(path, database, waiter.conn));

    // This one comes last, because a cancel that does not land leaves it running for minutes.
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
        char path[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        CN_CHECK(open_at("grant_independent", 2, limits[l], path, &database, &conn));
        for (uint32_t i = 0; i < STATEMENTS; i++) {
            const cn_status status = run(conn, CN_LANG_OPENCYPHER, grant_statements[i]);
            if (status != CN_OK)
                printf("  %s\n  status %u %s\n", grant_statements[i], status, cn_error_message(&error));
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

/* The temp bytes that the last statement wrote, taken from its STMT_END. */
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
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint64_t bytes = 0;
    CN_CHECK(open_at("hagg_volume", 1, api_minimum_memory(1), path, &database, &conn));
    temp_written(database, &bytes);
    CN_CHECK(gives(conn,
                   "UNWIND range(1, 2000000) AS i RETURN i % 1000000 AS g, count(*), sum(i) "
                   "ORDER BY g LIMIT 1",
                   "0,2,3000000;"));
    CN_CHECK(temp_written(database, &bytes));
    printf("  hash aggregate wrote %llu temp bytes\n", (unsigned long long)bytes);
    CN_CHECK(bytes > 0 && bytes <= 12ull * 2000000 * 48);
    CN_CHECK(close_at(path, database, conn));
}

/* Ungrouped aggregates, and a count grouped on an ordered input, stream without temp; an unordered grouping spills. At
 * the smallest limit a statement leaves 12 slabs free for parked results, so the ordered one runs in two stages, and
 * the nested lists in several: their rows, too many for 64 MiB, go through temp a chunk at a time. */
CN_TEST(u_op_aggregate_stream)
{
    for (uint32_t spare = 0; spare <= 12; spare += 12) {
        char path[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        uint64_t bytes = 1;
        const uint64_t minimum = api_minimum_memory(2);
        scratch_path(path, sizeof path, "aggregate_stream");
        cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                   .struct_size = sizeof options,
                                   .busy_timeout_ms = UINT32_MAX,
                                   .memory_limit = minimum + spare * 65536ull,
                                   .threads = 2,
                                   .temp_max_bytes = 64ull << 20};
        CN_CHECK(minimum != 0 && cn_open(path, strlen(path), &options, &database, &error) == CN_OK);
        CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        temp_written(database, &bytes); // drops the events of the open
        CN_CHECK(
            gives(conn, "UNWIND range(1, 4000000) AS x RETURN count(*), sum(x), min(x)", "4000000,8000002000000,1;"));
        CN_CHECK(temp_written(database, &bytes) && bytes == 0);
        CN_CHECK(gives(conn, "UNWIND range(1, 2000000) AS g WITH g, count(*) AS c RETURN count(*), sum(c)",
                       "2000000,2000000;"));
        CN_CHECK(temp_written(database, &bytes) && (spare == 0 || bytes == 0));
        CN_CHECK(gives(conn,
                       "UNWIND range(1, 2) AS a UNWIND range(1, 500000) AS b UNWIND range(1, 2) AS c "
                       "UNWIND range(1, 1) AS d UNWIND range(1, 2) AS e UNWIND range(1, 1) AS f "
                       "RETURN count(*), sum(a * b * c * d * e * f)",
                       "4000000,3375006750000;"));
        temp_written(database, &bytes); // drops what the lists wrote
        // Unordered groups spill out of the hash table, 2,000,000 of them (80 bytes each) would not fit in 64 MiB.
        CN_CHECK(gives(conn,
                       "UNWIND range(1, 200000) AS i WITH (i * 7919) % 200003 AS g, count(*) AS c "
                       "RETURN count(*), sum(c)",
                       "200000,200000;"));
        CN_CHECK(temp_written(database, &bytes) && bytes > 0);
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
        CN_CHECK(cn_test_remove(path));
    }
}

/* Inserts the triples <x:s{i}> <x:p> <x:o{i}> for i in [from, to), in as many statements as the text needs. */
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

/* A DELETE/INSERT that swaps subject and object leaves both triples of a pair that swap into each other. */
CN_TEST(u_op_update_quads_swap)
{
    for (uint32_t l = 0; l < 2; l++)
        for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
            char path[CN_TEST_PATH];
            cn_db database;
            cn_conn conn;
            // Read before the open, because api_minimum_memory opens a database of its own.
            const uint64_t limit = l == 0 ? api_minimum_memory(every_n[i]) : 256ull << 20;
            CN_CHECK(open_at("quads_swap", every_n[i], 256ull << 20, path, &database, &conn));
            CN_CHECK(
                gives_in(conn, CN_LANG_SPARQL, "PREFIX x: <http://x/> INSERT DATA { x:a x:p x:b . x:b x:p x:a }", ""));
            // Rows past the smallest grant make the solution spool go to temp.
            CN_CHECK(insert_pairs(conn, 0, 5000));
            // The update runs at the smallest limit, where its spool goes to temp, and at 256 MiB.
            cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                       .struct_size = sizeof options,
                                       .busy_timeout_ms = UINT32_MAX,
                                       .memory_limit = limit,
                                       .threads = every_n[i]};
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
            CN_CHECK(gives_in(conn, CN_LANG_SPARQL, "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { ?s x:p ?o }",
                              "5002;"));
            CN_CHECK(gives_in(
                conn, CN_LANG_SPARQL,
                "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { x:o7 x:p x:s7 . x:o4999 x:p x:s4999 }", "1;"));
            CN_CHECK(close_at(path, database, conn));
        }
}

/* MINUS of two bound results of 10^5 rows ends in merge time. Unbound cases follow the definition of MINUS. */
CN_TEST(u_op_minus_merge)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("minus_merge", 4, 256ull << 20, path, &database, &conn));
    CN_CHECK(insert_pairs(conn, 0, 100000));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX x: <http://x/> INSERT { ?s x:q ?o } WHERE { ?s x:p ?o FILTER(STRLEN(STR(?s)) < 15) }",
                      ""));
    CN_CHECK(
        gives_in(conn, CN_LANG_SPARQL, "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { ?s x:q ?o }", "10000;"));
    const uint64_t start = cn_test_ms();
    // 10^5 - 10^4 subjects have no x:q twin: s0 to s9999 are 14 characters or fewer.
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX x: <http://x/> SELECT (COUNT(*) AS ?n) WHERE { ?s x:p ?o MINUS { ?s x:q ?o } }",
                      "90000;"));
    CN_CHECK(!cn_test_timed() || cn_test_ms() - start < 120000);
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
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("in_long", 2, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn, "UNWIND range(1,100000) AS i CREATE (:N {k:i})", ""));
    static char q[800000];
    size_t len = (size_t)snprintf(q, sizeof q, "MATCH (n:N) WHERE n.k IN [");
    for (uint32_t i = 0; i < 100000; i++) len += (size_t)snprintf(q + len, sizeof q - len, "%u,", i * 2);
    snprintf(q + len - 1, sizeof q - len + 1, "] RETURN count(*)");
    for (int indexed = 0; indexed <= 1; indexed++) {
        if (indexed) CN_CHECK(gives(conn, "CREATE INDEX FOR (n:N) ON (n.k)", ""));
        uint64_t start = cn_test_ms();
        CN_CHECK(gives(conn, q, "50000;"));
        CN_CHECK(!cn_test_timed() || cn_test_ms() - start < 10000);
        CN_CHECK(gives(conn, "MATCH (n:N) WHERE n.k = 3 AND NOT n.k IN [1,null] RETURN count(*)", "0;"));
    }
    CN_CHECK(close_at(path, database, conn));
}

/* Properties of one element past the cursors a Scan can hold and past the columns of a batch. The value of property i
 * of the element n: of the first the number n, of every fifth a text, one of them large, of every seventh nothing where
 * n is a multiple of 3, of number 60 a text in the odd elements only, else the number n + i. */
enum : uint32_t { PROPS_MOST = 1000, PROPS_LARGE = 36, PROPS_TEXT = PROPS_MOST * 100 };
static char props_text[PROPS_TEXT], props_want[PROPS_TEXT];

static uint32_t props_cell(uint32_t n, uint32_t i, char *out, size_t cap)
{
    int len = 0;
    if (i == 0)
        len = snprintf(out, cap, "%u", n);
    else if (i % 7 == 3 && n % 3 == 0)
        len = snprintf(out, cap, "-");
    else if (i == PROPS_LARGE && n == 5)
        len = snprintf(out, cap, "?"); // longer than run's buffer
    else if (i % 5 == 1 || (i == 60 && n % 2 == 1))
        len = snprintf(out, cap, "s%u", n + i);
    else
        len = snprintf(out, cap, "%u", n + i);
    return (uint32_t)len;
}

static bool props_make(cn_conn conn, const char *open, const char *end, uint32_t n, uint32_t props)
{
    size_t len = (size_t)snprintf(props_text, sizeof props_text, "UNWIND range(1, %u) AS n %s{p0: n", n, open);
    for (uint32_t i = 1; i < props; i++) {
        const char *form = i == PROPS_LARGE ? "CASE n WHEN 5 THEN reduce(s = '', x IN range(1, 5000) | s + 'l') "
                                              "ELSE 's' + toString(n + %u) END"
                           : i == 60        ? "CASE n %% 2 WHEN 1 THEN 's' + toString(n + %u) ELSE n + 60 END"
                           : i % 7 == 3 ? i % 5 == 1 ? "CASE n %% 3 WHEN 0 THEN null ELSE 's' + toString(n + %u) END"
                                                     : "CASE n %% 3 WHEN 0 THEN null ELSE n + %u END"
                           : i % 5 == 1 ? "'s' + toString(n + %u)"
                                        : "n + %u";
        len += (size_t)snprintf(props_text + len, sizeof props_text - len, ", p%u: ", i);
        len += (size_t)snprintf(props_text + len, sizeof props_text - len, form, i);
    }
    snprintf(props_text + len, sizeof props_text - len, "}%s", end);
    return gives(conn, props_text, "");
}

static cn_status props_rows(cn_conn conn, uint32_t props, uint32_t n)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    uint64_t seen[8] = {0};
    uint32_t total = 0;
    bool same = true;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, props_text, strlen(props_text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
            uint32_t rows = 0;
            cn_batch_rows(batch, &rows);
            for (uint32_t row = 0; row < rows; row++, total++) {
                cn_value value;
                cn_batch_value(batch, 0, row, &value);
                const uint32_t id = value.type == CN_TYPE_INT64 ? (uint32_t)value.u.i64 : 0;
                same = same && id >= 1 && id <= n && !(seen[id / 64] >> (id % 64) & 1);
                if (same) seen[id / 64] |= 1ull << (id % 64);
                for (uint32_t col = 1; col < props && same; col++) {
                    char want[32], buf[64];
                    uint32_t len = 0;
                    uint8_t done = 0;
                    const uint32_t want_len = props_cell(id, col, want, sizeof want);
                    same = cn_batch_value(batch, col, row, &value) == CN_OK;
                    if (value.type == CN_TYPE_NULL)
                        same = same && want[0] == '-';
                    else if (cn_value_text(&value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &len, &done) == CN_OK && done)
                        same = same && len == want_len && memcmp(buf, want, len) == 0;
                    else
                        same = same && want[0] == '?';
                    if (!same) printf("  element %u, property %u: %.*s, want %s\n", id, col, (int)len, buf, want);
                }
            }
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status == CN_OK && !(same && total == n) ? CN_ERR_INTERNAL : status;
}

/* The first props properties of the n elements of a pattern, returned, tested and aggregated. */
static bool props_read(cn_conn conn, const char *match, uint32_t n, uint32_t props)
{
    size_t len = (size_t)snprintf(props_text, sizeof props_text, "MATCH %s RETURN e.p0", match);
    for (uint32_t i = 1; i < props; i++)
        len += (size_t)snprintf(props_text + len, sizeof props_text - len, ", e.p%u", i);
    const cn_status status = props_rows(conn, props, n);
    if (status != CN_OK) printf("  %s, %u properties: status %u\n", match, props, status);
    len = (size_t)snprintf(props_text, sizeof props_text, "MATCH %s WHERE e.p0 < 5", match);
    for (uint32_t i = 1; i < props; i++)
        len += (size_t)snprintf(props_text + len, sizeof props_text - len,
                                i % 7 == 3 ? " AND (e.p%u IS NULL) = (e.p0 %% 3 = 0)" : " AND e.p%u IS NOT NULL", i);
    // The last property that is always a number: of the element 4 only.
    uint32_t last = props - 1;
    while (last > 0 && (last % 7 == 3 || last % 5 == 1 || last == 60)) last--;
    snprintf(props_text + len, sizeof props_text - len, " AND e.p%u = %u RETURN e.p0", last, last + 4);
    bool tested = gives(conn, props_text, "4;");
    // Each number compared, so that more properties have a bound than have a cursor.
    len = (size_t)snprintf(props_text, sizeof props_text, "MATCH %s WHERE e.p0 = 4", match);
    for (uint32_t i = 1; i < props; i++)
        if (i % 7 != 3 && i % 5 != 1 && i != 60)
            len += (size_t)snprintf(props_text + len, sizeof props_text - len, " AND e.p%u = %u", i, i + 4);
    snprintf(props_text + len, sizeof props_text - len, " RETURN e.p0");
    tested = gives(conn, props_text, "4;") && tested;
    len = (size_t)snprintf(props_text, sizeof props_text, "MATCH %s RETURN sum(e.p0)", match);
    size_t at = (size_t)snprintf(props_want, sizeof props_want, "%u", n * (n + 1) / 2);
    for (uint32_t i = 1; i < props; i++) {
        const bool number = i % 7 != 3 && i % 5 != 1 && i != 60;
        len += (size_t)snprintf(props_text + len, sizeof props_text - len, ", %s(e.p%u)", number ? "sum" : "count", i);
        at += (size_t)snprintf(props_want + at, sizeof props_want - at, ",%u",
                               number       ? n * (n + 1) / 2 + n * i
                               : i % 7 == 3 ? n - n / 3
                                            : n);
    }
    snprintf(props_want + at, sizeof props_want - at, ";");
    return gives(conn, props_text, props_want) && tested && status == CN_OK;
}

CN_TEST(u_op_wide_properties)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("wide_properties", 4, 1ull << 30, path, &database, &conn));
    CN_CHECK(props_make(conn, "CREATE (:W ", ")", 300, 100));
    CN_CHECK(props_make(conn, "CREATE (:X ", ")", 5, PROPS_MOST));
    CN_CHECK(props_make(conn, "CREATE (:E)-[:R ", "]->(:E)", 20, 100));
    CN_CHECK(props_make(conn, "CREATE (:E)-[:S ", "]->(:E)", 5, PROPS_MOST));
    for (uint32_t at = 0; at < 3; at++) {
        cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                   .struct_size = sizeof options,
                                   .busy_timeout_ms = UINT32_MAX,
                                   .memory_limit = at == 0   ? api_minimum_memory(1)
                                                   : at == 1 ? 64ull << 20
                                                             : 1ull << 30,
                                   .threads = at == 0 ? 1 : 4};
        CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
        CN_CHECK(cn_open(path, strlen(path), &options, &database, &error) == CN_OK);
        CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        static const uint32_t widths[] = {1, 3, 4, 25, 26, 50, 100};
        for (uint32_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
            CN_CHECK(props_read(conn, "(e:W)", 300, widths[i]));
            CN_CHECK(props_read(conn, "()-[e:R]->()", 20, widths[i]));
        }
        CN_CHECK(props_read(conn, "(e:X)", 5, PROPS_MOST));
        CN_CHECK(props_read(conn, "()-[e:S]->()", 5, PROPS_MOST));
    }
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_op_batch_set)
{
    char path[CN_TEST_PATH];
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
    char path[CN_TEST_PATH];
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
    CN_CHECK(gives(conn,
                   "CREATE (a:X {s:'', ok:false}), (b:X {s:'', ok:true}), (c:X {s:'x'}), "
                   "(d:Y {s:'', ok:true}), (a)-[:R]->(b), (a)-[:R]->(b), (a)-[:R]->(c), (a)-[:R]->(d)",
                   ""));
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
    CN_CHECK(gives(conn,
                   "MATCH (a:X) WHERE a.ok = true OPTIONAL MATCH (a)-[r:R]->(b:X) WHERE b.ok = true "
                   "RETURN count(b), count(*), count(r)",
                   "0,1,0;"));
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_op_ordered_edges)
{
    char path[CN_TEST_PATH];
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
    char path[CN_TEST_PATH];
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
    char path[CN_TEST_PATH];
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
    // A label or a property of an end not bound before, with and without a test of the path.
    CN_CHECK(gives(conn, "MATCH p = shortestPath((a:C {i: 0})-[:NEXT*]->(b:C {i: 3})) RETURN length(p), b.i", "3,3;"));
    CN_CHECK(gives(conn, "MATCH p = shortestPath((a:C {i: 0})-[:NEXT*]->(b:C {i: 9})) RETURN length(p)", ""));
    CN_CHECK(
        gives(conn, "MATCH p = shortestPath((a:C {i: 0})-[:NEXT*]->(b:C)) WHERE length(p) > 1 RETURN count(*)", "2;"));
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_exec_no_pin_return)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_at("no_pin", 4, 256ull << 20, path, &database, &conn));
    CN_CHECK(gives(conn,
                   "CREATE (:A {k: 1})-[:R]->()-[:R]->()-[:R]->()-[:R]->()-[:R]->()-[:R]->()"
                   "-[:R]->()-[:R]->(:B {k: 2})",
                   ""));
    CN_CHECK(gives(conn,
                   "MATCH (a:A)-[:R]->()-[:R]->()-[:R]->()-[:R]->()-[:R]->()-[:R]->()"
                   "-[:R]->()-[:R]->(b:B) RETURN b.k ORDER BY b.k",
                   "2;"));
    CN_CHECK(close_at(path, database, conn));
}

/* A stage of 64 operators and a plan of 5,000 stages run within the stack bound. */
CN_TEST(u_exec_emit_stack)
{
    enum : uint32_t { STAGES = 5000, CHAIN = 64 };
    static char text[STAGES * 64 + 256];
    char path[CN_TEST_PATH];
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
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "lob_refcount");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 96ull << 20,
                               .threads = 4,
                               .temp_max_bytes = 64ull << 20};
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
    CN_CHECK(
        gives(conn,
              "UNWIND range(1, 200000) AS i "
              "WITH reduce(s = toString(i), x IN range(1, 40) | s + 'abcdefghijklmnopqrstuvwxyz0123456789-_+=') AS v "
              "RETURN count(*), sum(size(v))",
              "200000,321088895;"));
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.temp_bytes == 0);
    // A string joined piece by piece: 6,000 values, 180 MB in all, of which only the last two are held.
    CN_CHECK(gives(conn, "RETURN size(reduce(s = '', x IN range(1, 6000) | s + 'abcdefghij'))", "60000;"));
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.temp_bytes == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
