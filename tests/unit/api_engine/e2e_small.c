/* One workload run in full on a database at the smallest memory limit (16 MiB temp cap) and on one at 256 MiB, at one
 * and four workers: every statement must succeed on both and give the same rows, across writes, sorts, aggregates,
 * merges, subqueries, deletes and the SPARQL and Gremlin front ends. */
#include "engine_test.h"

#include <stdlib.h>
#include <stdatomic.h>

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
                    if (cn_batch_value(batch, col, row, &value) == CN_OK && value.type == CN_TYPE_NULL)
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

/* A fresh database at N workers, this limit and a 16 MiB temp cap at the smallest limit, with one connection. */
static bool open_capped(const char *name, uint32_t threads, uint64_t limit, char *path, cn_db *database, cn_conn *conn)
{
    char tagged[64];
    snprintf(tagged, sizeof tagged, "%s_%u_%llu", name, threads, (unsigned long long)(limit >> 20));
    scratch_path(path, MAX_PATH, tagged);
    cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
        .struct_size = sizeof options, .memory_limit = limit, .threads = threads, .temp_max_bytes = limit == (256ull << 20) ? 0 : 16ull << 20};
    if (cn_open(path, strlen(path), &options, database, &error) != CN_OK) {
        printf("  open %s at N=%u: %s\n", tagged, threads, cn_error_message(&error));
        return false;
    }
    if (cn_connect(*database, conn, nullptr) == CN_OK) return true;
    cn_close(*database);
    DeleteFileA(path);
    return false;
}

static bool close_at(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && DeleteFileA(path);
}

struct step {
    uint32_t lang;
    const char *text;
    const char *rows; /* the rows both databases must give, or nullptr to compare the two only */
};

static const struct step workload[] = {
    {CN_LANG_OPENCYPHER, "UNWIND range(1, 20000) AS i CREATE (:P {i: i, s: 'p' + toString(i), g: i % 100})", ""},
    {CN_LANG_OPENCYPHER,
     "MATCH (a:P), (b:P) WHERE b.i = a.i + 1 AND a.i % 2 = 0 CREATE (a)-[:N {w: a.i}]->(b)", ""},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) RETURN p.g AS g, count(*) AS c, sum(p.i) AS s ORDER BY g LIMIT 5", nullptr},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) RETURN p.s ORDER BY p.s DESC SKIP 100 LIMIT 3", nullptr},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) RETURN DISTINCT p.g ORDER BY p.g LIMIT 3", "0;1;2;"},
    {CN_LANG_OPENCYPHER, "MATCH (a:P)-[r:N]->(b:P) RETURN count(*), sum(r.w)", "9999,99990000;"},
    {CN_LANG_OPENCYPHER, "MATCH (a:P) WHERE a.i < 2000 OPTIONAL MATCH (a)-[:N]->(b) RETURN count(a), count(b)",
     "1999,999;"},
    {CN_LANG_OPENCYPHER, "MATCH (a:P) WITH a.g AS g, collect(a.i) AS l RETURN g, size(l) ORDER BY g LIMIT 3", nullptr},
    {CN_LANG_OPENCYPHER, "UNWIND range(1, 30000) AS i WITH i ORDER BY (i * 7919) % 30011 RETURN sum(i)",
     "450015000;"},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) WHERE p.i % 10 = 0 SET p.t = true", ""},
    {CN_LANG_OPENCYPHER, "MATCH (p:P {t: true}) RETURN count(*)", "2000;"},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) WHERE p.i > 19000 DETACH DELETE p", ""},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) RETURN count(*)", "19000;"},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) RETURN count(DISTINCT p.i % 1000), sum(p.i), count(DISTINCT p.s)",
     "1000,180509500,19000;"},
    {CN_LANG_OPENCYPHER, "MERGE (x:M {k: 1}) ON CREATE SET x.n = 1 ON MATCH SET x.n = x.n + 1 RETURN x.n", "1;"},
    {CN_LANG_OPENCYPHER, "MERGE (x:M {k: 1}) ON CREATE SET x.n = 1 ON MATCH SET x.n = x.n + 1 RETURN x.n", "2;"},
    {CN_LANG_OPENCYPHER, "CALL { MATCH (p:P) RETURN max(p.i) AS m } RETURN m", "19000;"},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) WHERE p.i <= 50 RETURN reduce(s = 0, x IN collect(p.i) | s + x)", "1275;"},
    {CN_LANG_SPARQL, "PREFIX x: <http://x/> INSERT DATA { x:a x:p x:b . x:b x:p x:c }", ""},
    {CN_LANG_SPARQL, "PREFIX x: <http://x/> SELECT ?s ?o WHERE { ?s x:p ?o } ORDER BY ?s", nullptr},
    {CN_LANG_GREMLIN, "g.V().hasLabel('P').count()", "19000;"},
};

enum : uint32_t { STEPS = sizeof workload / sizeof workload[0] };

static char rows_at[2][STEPS][TEXT_MAX];
static char msg_at[2][STEPS][256];
static cn_status status_at[2][STEPS];

/* The whole workload on a fresh database at this limit; each step's status, message and rows go to slot side. */
static bool run_workload(uint32_t side, uint32_t threads, uint64_t limit)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    if (!open_capped(side == 0 ? "e2e_small_a" : "e2e_small_b", threads, limit, path, &database, &conn)) return false;
    for (uint32_t i = 0; i < STEPS; i++) {
        status_at[side][i] = run(conn, workload[i].lang, workload[i].text);
        snprintf(msg_at[side][i], sizeof msg_at[side][i], "%s",
                 status_at[side][i] != CN_OK ? cn_error_message(&error) : "");
        snprintf(rows_at[side][i], sizeof rows_at[side][i], "%s", got);
    }
    return close_at(path, database, conn);
}

/* The workload at the smallest limit, then at 256 MiB, both at N workers; each step must agree. One process holds
 * databases of one limit at a time, so the two run one after the other. */
static bool compare_at(uint32_t threads)
{
    const uint64_t small = api_minimum_memory(threads);
    if (small == 0) {
        printf("  no smallest limit at N=%u\n", threads);
        return false;
    }
    bool ok = run_workload(0, threads, small);
    ok &= run_workload(1, threads, 256ull << 20);
    for (uint32_t i = 0; i < STEPS; i++) {
        const struct step *s = &workload[i];
        const bool same = status_at[0][i] == CN_OK && status_at[1][i] == CN_OK && strcmp(rows_at[0][i], rows_at[1][i]) == 0;
        if (same && (s->rows == nullptr || strcmp(rows_at[1][i], s->rows) == 0)) continue;
        ok = false;
        printf("  N=%u: %.300s\n  at the smallest limit: status %u %s\n  rows %s\n  at 256 MiB: status %u %s\n  rows %s\n",
               threads, s->text, status_at[0][i], msg_at[0][i], rows_at[0][i], status_at[1][i], msg_at[1][i],
               rows_at[1][i]);
        if (s->rows != nullptr) printf("  want %s\n", s->rows);
    }
    return ok;
}

CN_TEST(u_api_e2e_limit_sweep)
{
    const uint64_t min = api_minimum_memory(1);
    CN_CHECK(min && min <= (64ull << 20));
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_capped("sweep", 1, min, path, &database, &conn));
    CN_CHECK(run(conn, workload[0].lang, workload[0].text) == CN_OK);
    for (uint64_t limit = min;;) {
        if (limit != min) {
            cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options,
                                       .memory_limit = limit, .threads = 1, .temp_max_bytes = 16ull << 20};
            cn_status opened = cn_open(path, strlen(path), &options, &database, &error);
            // Larger limits admit more statements, whose temp floor can pass 16 MiB: take the floor then.
            if (opened == CN_ERR_ARGUMENT && strstr(cn_error_message(&error), "temp_max_bytes") != nullptr) {
                options.temp_max_bytes = strtoull(strpbrk(cn_error_message(&error), "0123456789"), nullptr, 10);
                opened = cn_open(path, strlen(path), &options, &database, &error);
            }
            CN_CHECK(opened == CN_OK);
            CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        }
        cn_status status = run(conn, CN_LANG_OPENCYPHER,
                               "MATCH (a:P), (b:P) WHERE b.i = a.i + 1 WITH a.s AS s, b.g AS g "
                               "ORDER BY s DESC RETURN count(*), min(s), max(g)");
        if (status != CN_OK || strcmp(got, "19999,p1,99;"))
            printf("  limit %llu: %u %s\n", (unsigned long long)limit, status, got);
        CN_CHECK(status == CN_OK && !strcmp(got, "19999,p1,99;"));
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
        if (limit == (64ull << 20)) break;
        limit += 2ull << 20;
        if (limit > (64ull << 20)) limit = 64ull << 20;
    }
    CN_CHECK(DeleteFileA(path));
}

/* At the smallest limit every statement succeeds with the rows it gives at 256 MiB, at 1 and 4 workers. */
CN_TEST(u_api_e2e_smallest_limit)
{
    bool ok = compare_at(1);
    ok &= compare_at(4);
    CN_CHECK(ok);
}

CN_TEST(u_api_e2e_sparse_sum_spill)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_capped("sparse_sum", 1, api_minimum_memory(1), path, &database, &conn));
    cn_status status = run(conn, CN_LANG_OPENCYPHER,
                           "UNWIND range(1, 20000) AS i RETURN i % 100 AS g, count(*) AS c, sum(i) AS s "
                           "ORDER BY g LIMIT 2");
    CN_CHECK(close_at(path, database, conn));
    CN_CHECK(status == CN_OK && strcmp(got, "0,200,2010000;1,200,1990200;") == 0);
}

extern _Atomic uint32_t exec_test_instances;
extern _Atomic uint32_t exec_test_progress;

static uint32_t cancel_scan(void *)
{
    return atomic_load(&exec_test_progress) != 0;
}

CN_TEST(u_api_parallel_scan)
{
    static const char *const queries[] = {
        "MATCH (n:P) WHERE n.id >= 23 RETURN count(*)",
        "MATCH (n) RETURN sum(n.x), avg(n.x), min(n.x), max(n.x)",
        "MATCH (n:P) WITH n.id AS i WHERE i % 3 = 0 RETURN sum(i), avg(i)",
        "MATCH (n:P) RETURN n.g, count(*), avg(n.id), min(n.id), max(n.id)",
        "MATCH (n:P) RETURN DISTINCT n.g",
        "MATCH (n:P) RETURN count(DISTINCT n.g)",
        "MATCH (n:P) RETURN n.id AS i, n.g AS g ORDER BY g LIMIT 13",
        "MATCH (n:P)-[:R]->(m:P) RETURN count(*)",
        "MATCH (n:P) OPTIONAL MATCH (n)-[:R]->(m:P) RETURN count(m)",
        "MATCH (a:P)-[:C]->(b:P)-[:C]->(c:P)-[:C]->(a) RETURN count(*), sum(a.id + 2 * b.id + 3 * c.id)",
        "MATCH (n:P) WHERE n.id <= 5 RETURN collect(n.id)[2]",
        "MATCH (n:P) WHERE rand() < 1.0 RETURN count(*)",
        "MATCH (n:P) RETURN sum(CASE WHEN n.id < 1000 THEN 1 / (n.id % 997) ELSE 9223372036854775807 + n.id END)",
    };
    enum { NQ = sizeof queries / sizeof queries[0] };
    static char expected[NQ][TEXT_MAX];
    char path[MAX_PATH], nodes[MAX_PATH], edges[MAX_PATH], cycles[MAX_PATH], copy[2048];
    scratch_path(path, sizeof path, "parallel");
    scratch_path(nodes, sizeof nodes, "parallel_nodes");
    scratch_path(edges, sizeof edges, "parallel_edges");
    scratch_path(cycles, sizeof cycles, "parallel_cycles");
    FILE *a = fopen(nodes, "wb"), *b = fopen(edges, "wb"), *c = fopen(cycles, "wb");
    CN_CHECK(a && b && c);
    for (uint32_t i = 1; i <= 262144; i++) {
        fprintf(a, "%u,%u,%s\n", i, i % 13, i % 3 == 0 ? "1.0" : i % 3 == 1 ? "1e25" : "-1e25");
        if (!(i % 5)) fprintf(b, "%u,%u\n", i, i - 1);
        // Three nodes in a row make a cycle, and each has a relationship that closes none.
        fprintf(c, "%u,%u\n%u,%u\n", i, i % 3 ? i % 262144 + 1 : i - 2, i, (i + 8999) % 262144 + 1);
    }
    CN_CHECK(fclose(a) == 0 && fclose(b) == 0 && fclose(c) == 0);
    snprintf(copy, sizeof copy,
             "COPY P FROM '%s' {format:'csv',key:'id',header:false,columns:['id','g','x']}, "
             "R FROM '%s' {format:'csv',from:'src',to:'dst',from_label:'P',to_label:'P',header:false,"
             "columns:['src','dst']}, "
             "C FROM '%s' {format:'csv',from:'src',to:'dst',from_label:'P',to_label:'P',header:false,"
             "columns:['src','dst']}", nodes, edges, cycles);
    const uint32_t workers[] = {1, 4, 16, 4};
    for (uint32_t j = 0; j < 4; j++) {
        cn_db db;
        cn_conn conn;
        cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options,
                                   .file_access = CN_FS_GRANTED_ONLY,
                                   .threads = workers[j], .memory_limit = (j == 3 ? 32ull : 256ull) << 20};
        CN_CHECK(cn_open(path, strlen(path), &options, &db, &error) == CN_OK);
        CN_CHECK(cn_connect(db, &conn, &error) == CN_OK);
        if (!j) {
            CN_CHECK(cn_fs_grant(db, CN_SCRATCH_DIR, strlen(CN_SCRATCH_DIR), CN_FS_READ, &error) == CN_OK);
            cn_status loaded = run(conn, CN_LANG_OPENCYPHER, copy);
            if (loaded != CN_OK) printf("load %u %s\n", loaded, cn_error_message(&error));
            CN_CHECK(loaded == CN_OK);
            CN_CHECK(DeleteFileA(nodes) && DeleteFileA(edges) && DeleteFileA(cycles));
        }
        for (uint32_t i = 0; i < NQ; i++) {
            atomic_store(&exec_test_instances, 0);
            cn_status status = run(conn, CN_LANG_OPENCYPHER, queries[i]);
            if (i == NQ - 1) {
                CN_CHECK(status != CN_OK);
                snprintf(got, sizeof got, "%u/%u/%u/%llu/%s", status, cn_error_detail(&error), cn_error_phase(&error),
                         (unsigned long long)cn_error_position(&error), cn_error_message(&error));
            } else {
                CN_CHECK(status == CN_OK && got_len && got_len < TEXT_MAX - 1 && !strchr(got, '?'));
                // The count of query 7 is kept for the next run, which takes one operator over the whole scan.
                if (i >= NQ - 3) CN_CHECK(atomic_load(&exec_test_instances) == 0);
                else if (j == 1 || j == 2) CN_CHECK(atomic_load(&exec_test_instances) == (i == 7 ? 0 : workers[j]));
            }
            if (!j) strcpy(expected[i], got);
            else CN_CHECK(strcmp(expected[i], got) == 0);
        }
        if (j == 1) {
            atomic_store(&exec_test_progress, 0);
            CN_CHECK(cn_conn_set_interrupt(conn, 1, cancel_scan, nullptr) == CN_OK);
            CN_CHECK(run(conn, CN_LANG_OPENCYPHER, "MATCH (n:P) OPTIONAL MATCH (n)-[:R]->(m:P) "
                         "RETURN sum(n.id + coalesce(m.id, 0))") == CN_ERR_CANCELLED);
            CN_CHECK(cn_conn_set_interrupt(conn, 0, nullptr, nullptr) == CN_OK);
            CN_CHECK(run(conn, CN_LANG_OPENCYPHER, queries[0]) == CN_OK && !strcmp(got, expected[0]));
        }
        CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
    }
    CN_CHECK(DeleteFileA(path));
}

