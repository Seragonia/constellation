/* One run of full workload on db at smallest limit (16 MiB temp cap) and on db at 256 MiB, on one and four workers.
 * Each statement must succeed on both runs and give the same rows, on writes, sorts, aggregates, merges, subqueries,
 * deletes, index builds, constraints, graphs, SPARQL and Gremlin front ends. */
#include "engine_test.h"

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

/* The database at path, N workers, this limit, 16 MiB temp cap, at the smallest limit, one connection. */
static bool open_at(const char *path, uint32_t threads, uint64_t limit, cn_db *database, cn_conn *conn)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = limit,
                               .threads = threads,
                               .temp_max_bytes = limit == (256ull << 20) ? 0 : 16ull << 20};
    if (cn_open(path, strlen(path), &options, database, &error) != CN_OK) {
        printf("  open %s at N=%u: %s\n", path, threads, cn_error_message(&error));
        return false;
    }
    if (cn_connect(*database, conn, nullptr) == CN_OK) return true;
    cn_close(*database);
    cn_test_remove(path);
    return false;
}

/* A new database. */
static bool open_capped(const char *name, uint32_t threads, uint64_t limit, char *path, cn_db *database, cn_conn *conn)
{
    char tagged[64];
    snprintf(tagged, sizeof tagged, "%s_%u_%llu", name, threads, (unsigned long long)(limit >> 20));
    scratch_path(path, CN_TEST_PATH, tagged);
    return open_at(path, threads, limit, database, conn);
}

static bool close_at(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && cn_test_remove(path);
}

struct step {
    uint32_t lang;
    const char *text;
    const char *rows; /* the rows both databases must give, or nullptr to compare the two only */
};

static const struct step workload[] = {
    {CN_LANG_OPENCYPHER, "UNWIND range(1, 20000) AS i CREATE (:P {i: i, s: 'p' + toString(i), g: i % 100})", ""},
    {CN_LANG_OPENCYPHER, "MATCH (a:P), (b:P) WHERE b.i = a.i + 1 AND a.i % 2 = 0 CREATE (a)-[:N {w: a.i}]->(b)", ""},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) RETURN p.g AS g, count(*) AS c, sum(p.i) AS s ORDER BY g LIMIT 5", nullptr},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) RETURN p.s ORDER BY p.s DESC SKIP 100 LIMIT 3", nullptr},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) RETURN DISTINCT p.g ORDER BY p.g LIMIT 3", "0;1;2;"},
    {CN_LANG_OPENCYPHER, "MATCH (a:P)-[r:N]->(b:P) RETURN count(*), sum(r.w)", "9999,99990000;"},
    {CN_LANG_OPENCYPHER, "MATCH (a:P) WHERE a.i < 2000 OPTIONAL MATCH (a)-[:N]->(b) RETURN count(a), count(b)",
     "1999,999;"},
    {CN_LANG_OPENCYPHER, "MATCH (a:P) WITH a.g AS g, collect(a.i) AS l RETURN g, size(l) ORDER BY g LIMIT 3", nullptr},
    {CN_LANG_OPENCYPHER, "UNWIND range(1, 30000) AS i WITH i ORDER BY (i * 7919) % 30011 RETURN sum(i)", "450015000;"},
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
    {CN_LANG_OPENCYPHER, "CREATE INDEX p_i FOR (p:P) ON (p.i)", ""},
    {CN_LANG_OPENCYPHER, "CREATE INDEX p_g_s FOR (p:P) ON (p.g, p.s)", ""},
    {CN_LANG_OPENCYPHER, "CREATE CONSTRAINT p_s FOR (p:P) REQUIRE p.s IS UNIQUE", ""},
    {CN_LANG_OPENCYPHER, "CREATE FULLTEXT INDEX words FOR (p:P) ON EACH [p.s]", ""},
    {CN_LANG_OPENCYPHER, "MATCH (p:P) SET p.v = vector([toFloat(p.g), toFloat(p.i % 7)])", ""},
    {CN_LANG_OPENCYPHER,
     "CREATE VECTOR INDEX near FOR (p:P) ON p.v OPTIONS {indexConfig: {`vector.dimensions`: 2, "
     "`vector.similarity_function`: 'l2', `vector.approximate`: true}}",
     ""},
    {CN_LANG_OPENCYPHER, "CALL db.indexes() YIELD name RETURN name ORDER BY name", nullptr},
    {CN_LANG_OPENCYPHER, "MATCH (p:P {i: 17}) RETURN p.s", "p17;"},
    {CN_LANG_OPENCYPHER, "MATCH (p:P {g: 17, s: 'p117'}) RETURN p.i", "117;"},
    {CN_LANG_OPENCYPHER, "CALL fts.count('words', 'p17') YIELD count RETURN count", "1;"},
    {CN_LANG_OPENCYPHER, "CALL vector.search_approx('near', [3.0, 2.0], 5) YIELD node RETURN count(node)", "5;"},
    {CN_LANG_OPENCYPHER, "DROP INDEX p_i", ""},
    {CN_LANG_OPENCYPHER, "DROP INDEX words", ""},
    {CN_LANG_OPENCYPHER, "DROP INDEX near", ""},
    {CN_LANG_OPENCYPHER, "DROP CONSTRAINT p_s", ""},
    {CN_LANG_SPARQL, "CREATE GRAPH <http://x/g>", ""},
    {CN_LANG_SPARQL, "INSERT DATA { GRAPH <http://x/g> { <http://x/a> <http://x/p> <http://x/c> } }", ""},
    {CN_LANG_SPARQL, "CLEAR NAMED", ""},
    {CN_LANG_SPARQL, "SELECT (COUNT(*) AS ?c) WHERE { ?s ?p ?o }", "2;"},
    {CN_LANG_SPARQL, "DROP ALL", ""},
    {CN_LANG_SPARQL, "SELECT (COUNT(*) AS ?c) WHERE { ?s ?p ?o }", "0;"},
    {CN_LANG_GQL, "CREATE GRAPH g ANY", ""},
    {CN_LANG_GQL, "DROP GRAPH g", ""},
};

enum : uint32_t { STEPS = sizeof workload / sizeof workload[0] };

static char rows_at[2][STEPS][TEXT_MAX];
static char msg_at[2][STEPS][256];
static cn_status status_at[2][STEPS];

/* The whole workload on a fresh database at this limit. The status, message and rows of each step go to slot side. */
static bool run_workload(uint32_t side, uint32_t threads, uint64_t limit)
{
    char path[CN_TEST_PATH];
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

/* The workload at the smallest limit, then at 256 MiB, both with N workers. Each step must agree. One process holds
 * databases of only one limit at a time, so the two run one after the other. */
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
        const bool same =
            status_at[0][i] == CN_OK && status_at[1][i] == CN_OK && strcmp(rows_at[0][i], rows_at[1][i]) == 0;
        if (same && (s->rows == nullptr || strcmp(rows_at[1][i], s->rows) == 0)) continue;
        ok = false;
        printf(
            "  N=%u: %.300s\n  at the smallest limit: status %u %s\n  rows %s\n  at 256 MiB: status %u %s\n  rows %s\n",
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
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_capped("sweep", 1, min, path, &database, &conn));
    CN_CHECK(run(conn, workload[0].lang, workload[0].text) == CN_OK);
    for (uint64_t limit = min;;) {
        if (limit != min) {
            cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                       .struct_size = sizeof options,
                                       .busy_timeout_ms = UINT32_MAX,
                                       .memory_limit = limit,
                                       .threads = 1,
                                       .temp_max_bytes = 16ull << 20};
            cn_status opened = cn_open(path, strlen(path), &options, &database, &error);
            // Larger limits admit more statements, whose temp floor can exceed 16 MiB. In that case, take the floor.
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
    CN_CHECK(cn_test_remove(path));
}

/* At the smallest limit, every statement succeeds with the rows it gives at 256 MiB, with 1 and 4 workers. */
CN_TEST(u_api_e2e_smallest_limit)
{
    bool ok = compare_at(1);
    ok &= compare_at(4);
    CN_CHECK(ok);
}

static const char *const search_setup[] = {
    "UNWIND range(1, 20000) AS i CREATE (:D {k: i, t: 'common a' + toString(i % 7) + ' b' + toString(i * 31 % 97), "
    "u: 'extra c' + toString(i % 5), v: vector([toFloat(i % 50 + 1), toFloat(i % 7)])})",
    "MATCH (a:D), (b:D) WHERE b.k = a.k + 1 CREATE (a)-[:N]->(b)",
    "CREATE FULLTEXT INDEX one FOR (n:D) ON EACH [n.t]",
    "CREATE FULLTEXT INDEX two FOR (n:D) ON EACH [n.t, n.u]",
    "CREATE VECTOR INDEX near FOR (n:D) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: 2, "
    "`vector.similarity_function`: 'l2', `vector.approximate`: true}}",
};

/* Each search is joined through a relationship and by a key, and its rows sorted. */
#define JOINED(value)                                                                                                  \
    " MATCH (node)-[:N]->(b), (c:D) WHERE c.k = node.k + 2 WITH node.k AS k, b.k + c.k AS s, " value                   \
    " AS x ORDER BY x DESC, k WITH collect(k) AS l, sum(s) AS s RETURN size(l), s, l[0], l[1], l[100], l[size(l) - 1]"
static const char *const searches[] = {
    "CALL fts.search('one', 'common', 9000) YIELD node, score" JOINED("score"),
    "CALL fts.search('one', 'a1 a2 a3 b4 b5 b6 b7 b8 b9', 3000) YIELD node, score" JOINED("score"),
    "CALL fts.query('one', '(a1 OR a2 OR b1* OR \"common a3\"*) NOT b7', 3000) YIELD node, score" JOINED("score"),
    "CALL fts.query('two', 'c1 OR a2 OR b1* OR \"extra c3\"', 9000) YIELD node, score" JOINED("score"),
    "CALL vector.search_exact('D', 'v', [3.0, 2.0], 9000, 'l2') YIELD node, distance" JOINED("distance"),
    "CALL vector.search_exact('D', 'v', [3.0, 2.0], 500, 'cosine') YIELD node, distance" JOINED("distance"),
    "CALL vector.search_approx('near', [3.0, 2.0], 9000) YIELD node, distance" JOINED("distance"),
};

/* A search joined and sorted in one statement gives at the smallest limit, on 1 and 4 workers, its rows at 256 MiB. */
CN_TEST(u_api_e2e_search_smallest_limit)
{
    enum : uint32_t { SEARCHES = sizeof searches / sizeof searches[0] };
    static char want[SEARCHES][TEXT_MAX];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    CN_CHECK(open_capped("search", 1, 256ull << 20, path, &database, &conn));
    for (uint32_t i = 0; i < sizeof search_setup / sizeof search_setup[0]; i++)
        CN_CHECK(run(conn, CN_LANG_OPENCYPHER, search_setup[i]) == CN_OK);
    for (uint32_t i = 0; i < SEARCHES; i++) {
        const cn_status status = run(conn, CN_LANG_OPENCYPHER, searches[i]);
        if (status != CN_OK) printf("  at 256 MiB: %.200s: %u %s\n", searches[i], status, cn_error_message(&error));
        CN_CHECK(status == CN_OK && got[0] != 0 && got[0] != '0');
        snprintf(want[i], sizeof want[i], "%s", got);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    bool ok = true;
    for (uint32_t threads = 1; threads <= 4; threads += 3) {
        CN_CHECK(open_at(path, threads, api_minimum_memory(threads), &database, &conn));
        for (uint32_t i = 0; i < SEARCHES; i++) {
            const cn_status status = run(conn, CN_LANG_OPENCYPHER, searches[i]);
            if (status == CN_OK && strcmp(got, want[i]) == 0) continue;
            ok = false;
            printf("  N=%u: %.200s: status %u %s\n  rows %s\n  want %s\n", threads, searches[i], status,
                   status != CN_OK ? cn_error_message(&error) : "", got, want[i]);
        }
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    }
    CN_CHECK(cn_test_remove(path));
    CN_CHECK(ok);
}

CN_TEST(u_api_e2e_sparse_sum_spill)
{
    char path[CN_TEST_PATH];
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
    static char path[CN_TEST_PATH], nodes[CN_TEST_PATH], edges[CN_TEST_PATH], cycles[CN_TEST_PATH];
    char copy[2048];
    scratch_path(path, sizeof path, "parallel");
    scratch_path(nodes, sizeof nodes, "parallel_nodes");
    scratch_path(edges, sizeof edges, "parallel_edges");
    scratch_path(cycles, sizeof cycles, "parallel_cycles");
    FILE *a = fopen(nodes, "wb"), *b = fopen(edges, "wb"), *c = fopen(cycles, "wb");
    CN_CHECK(a && b && c);
    for (uint32_t i = 1; i <= 262144; i++) {
        fprintf(a, "%u,%u,%s\n", i, i % 13, i % 3 == 0 ? "1.0" : i % 3 == 1 ? "1e25" : "-1e25");
        if (!(i % 5)) fprintf(b, "%u,%u\n", i, i - 1);
        // Three nodes in a row make a cycle, and each also has a relationship that closes none.
        fprintf(c, "%u,%u\n%u,%u\n", i, i % 3 ? i % 262144 + 1 : i - 2, i, (i + 8999) % 262144 + 1);
    }
    CN_CHECK(fclose(a) == 0 && fclose(b) == 0 && fclose(c) == 0);
    snprintf(copy, sizeof copy,
             "COPY P FROM '%s' {format:'csv',key:'id',header:false,columns:['id','g','x']}, "
             "R FROM '%s' {format:'csv',from:'src',to:'dst',from_label:'P',to_label:'P',header:false,"
             "columns:['src','dst']}, "
             "C FROM '%s' {format:'csv',from:'src',to:'dst',from_label:'P',to_label:'P',header:false,"
             "columns:['src','dst']}",
             nodes, edges, cycles);
    const uint32_t workers[] = {1, 4, 16, 4};
    for (uint32_t j = 0; j < 4; j++) {
        cn_db db;
        cn_conn conn;
        cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                   .struct_size = sizeof options,
                                   .busy_timeout_ms = UINT32_MAX,
                                   .file_access = CN_FS_GRANTED_ONLY,
                                   .threads = workers[j],
                                   .memory_limit = (j == 3 ? 32ull : 256ull) << 20};
        CN_CHECK(cn_open(path, strlen(path), &options, &db, &error) == CN_OK);
        CN_CHECK(cn_connect(db, &conn, &error) == CN_OK);
        if (!j) {
            CN_CHECK(cn_fs_grant(db, CN_SCRATCH_DIR, strlen(CN_SCRATCH_DIR), CN_FS_READ, &error) == CN_OK);
            cn_status loaded = run(conn, CN_LANG_OPENCYPHER, copy);
            if (loaded != CN_OK) printf("load %u %s\n", loaded, cn_error_message(&error));
            CN_CHECK(loaded == CN_OK);
            CN_CHECK(cn_test_remove(nodes) && cn_test_remove(edges) && cn_test_remove(cycles));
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
                if (i >= NQ - 3)
                    CN_CHECK(atomic_load(&exec_test_instances) == 0);
                else if (j == 1 || j == 2)
                    CN_CHECK(atomic_load(&exec_test_instances) == (i == 7 ? 0 : workers[j]));
            }
            if (!j)
                strcpy(expected[i], got);
            else
                CN_CHECK(strcmp(expected[i], got) == 0);
        }
        if (j == 1) {
            atomic_store(&exec_test_progress, 0);
            CN_CHECK(cn_conn_set_interrupt(conn, 1, cancel_scan, nullptr) == CN_OK);
            CN_CHECK(run(conn, CN_LANG_OPENCYPHER,
                         "MATCH (n:P) OPTIONAL MATCH (n)-[:R]->(m:P) "
                         "RETURN sum(n.id + coalesce(m.id, 0))") == CN_ERR_CANCELLED);
            CN_CHECK(cn_conn_set_interrupt(conn, 0, nullptr, nullptr) == CN_OK);
            CN_CHECK(run(conn, CN_LANG_OPENCYPHER, queries[0]) == CN_OK && !strcmp(got, expected[0]));
        }
        CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
    }
    CN_CHECK(cn_test_remove(path));
}
