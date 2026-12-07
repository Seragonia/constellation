/* Vector search at scale through the public API: identical vectors in an approximate index, the update cycle with
 * reopen, a build with an oversized cluster, the exact search against a C oracle, and a large exact search
 * (18-search.md, Tests). */
#include <math.h>
#include <stdlib.h>

#include "engine_test.h"

/* The rows of one statement as text, as search.c writes them: cells joined by '|', each row ended by ';'. */
static cn_status vec_rows_text(cn_conn conn, const char *text, const cn_value *param, char *out, size_t cap)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    size_t used = 0;
    out[0] = 0;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    if (param != nullptr) status = cn_bind_value(stmt, "p", 1, param);
    if (status == CN_OK) status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        uint32_t cols = 0;
        status = cn_result_column_count(result, &cols);
        while (status == CN_OK && (status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
            uint32_t rows = 0;
            status = cn_batch_rows(batch, &rows);
            for (uint32_t row = 0; status == CN_OK && row < rows; row++)
                for (uint32_t col = 0; status == CN_OK && col < cols; col++) {
                    cn_value v;
                    status = cn_batch_value(batch, col, row, &v);
                    if (status != CN_OK) break;
                    const char *end = col + 1 == cols ? ";" : "|";
                    int n = 0;
                    if (v.type == CN_TYPE_STRING)
                        n = snprintf(out + used, cap - used, "%.*s%s", (int)v.u.bytes.len, (const char *)v.u.bytes.ptr,
                                     end);
                    else if (v.type == CN_TYPE_INT64)
                        n = snprintf(out + used, cap - used, "%lld%s", (long long)v.u.i64, end);
                    else if (v.type == CN_TYPE_FLOAT64)
                        n = snprintf(out + used, cap - used, "%.6g%s", v.u.f64, end);
                    else if (v.type == CN_TYPE_BOOL)
                        n = snprintf(out + used, cap - used, "%s%s", v.u.boolean ? "true" : "false", end);
                    else if (v.type == CN_TYPE_NULL)
                        n = snprintf(out + used, cap - used, "null%s", end);
                    else
                        n = snprintf(out + used, cap - used, "#%llu%s", (unsigned long long)v.u.container.count, end);
                    if (n < 0 || (size_t)n >= cap - used)
                        status = CN_ERR_INTERNAL;
                    else
                        used += (size_t)n;
                }
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* Whether a statement's rows equal expected; the buffer is static so the frame stays small. */
static bool vec_expect(cn_conn conn, const char *text, const cn_value *param, const char *expected)
{
    static char got[1 << 16];
    const cn_status status = vec_rows_text(conn, text, param, got, sizeof got);
    if (status == CN_OK && strcmp(got, expected) == 0) return true;
    fprintf(stderr, "%.200s\n  status %u, rows [%.200s], expected [%.200s]\n", text, status, got, expected);
    return false;
}

static cn_status vec_reopen(const char *path, cn_db *database, cn_conn *conn)
{
    cn_status status = cn_disconnect(*conn);
    if (status == CN_OK) status = cn_close(*database);
    if (status == CN_OK) status = db_open_at(path, database);
    if (status == CN_OK) status = cn_connect(*database, conn, nullptr);
    return status;
}

static const char vec_approx_options[] = "{nprobe: 100000}";

/* 2,001 identical vectors and three others: the nearest three to a query near them are the three others, and
 * every row is returned up to k, the identical ones included. */
CN_TEST(u_vec_identical)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "vec_identical");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 2001) AS i CREATE (:I {k: i, v: vector([1.0, 2.0], 'f32')})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:I {k: 2002, v: vector([10.0, 10.0], 'f32')}), "
                             "(:I {k: 2003, v: vector([10.0, 11.0], 'f32')}), "
                             "(:I {k: 2004, v: vector([11.0, 10.0], 'f32')})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX idx FOR (n:I) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: 2, "
                             "`vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(vec_expect(conn,
                        "CALL vector.search_approx('idx', [10.0, 10.5], 10) YIELD node, distance "
                        "WITH node, distance ORDER BY distance LIMIT 3 RETURN node.k >= 2002",
                        nullptr, "true;true;true;"));
    CN_CHECK(vec_expect(conn, "CALL vector.search_approx('idx', [10.0, 10.5], 10) YIELD node RETURN count(*)", nullptr,
                        "10;"));
    CN_CHECK(vec_expect(conn, "CALL vector.search_approx('idx', [10.0, 10.5], 2100) YIELD node RETURN count(*)",
                        nullptr, "2004;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* Whether the approximate search (every list probed) equals the exact one, for a query vector text. */
static bool cycle_matches_exact(cn_conn conn, const char *query)
{
    static char approx[4096], exact[4096], text[512];
    snprintf(text, sizeof text,
             "CALL vector.search_approx('uidx', %s, 10, %s) YIELD node, distance RETURN node.k, distance", query,
             vec_approx_options);
    if (vec_rows_text(conn, text, nullptr, approx, sizeof approx) != CN_OK) return false;
    snprintf(text, sizeof text,
             "CALL vector.search_exact('U', 'v', %s, 10, 'l2') YIELD node, distance RETURN node.k, distance", query);
    if (vec_rows_text(conn, text, nullptr, exact, sizeof exact) != CN_OK) return false;
    if (strcmp(approx, exact) == 0 && approx[0] != 0) return true;
    fprintf(stderr, "%s\n  approx [%s]\n  exact  [%s]\n", query, approx, exact);
    return false;
}

static bool create_cycle_nodes(cn_conn conn)
{
    return exec_text(conn, "UNWIND range(1, 2000) AS i CREATE (:U {k: i, v: vector([toFloat(i % 97), "
                           "toFloat((i * 7) % 89)], 'f32')})") == CN_OK;
}

/* An approximate index over 2,000 nodes through delete all, insert again, a rolled back transaction and a reopen: each
 * search equals the exact search, and the empty index returns no rows. */
CN_TEST(u_vec_update_cycle)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "vec_update_cycle");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(create_cycle_nodes(conn));
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX uidx FOR (n:U) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: 2, "
                             "`vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(cycle_matches_exact(conn, "[3.0, 4.0]"));

    CN_CHECK(exec_text(conn, "MATCH (n:U) DETACH DELETE n") == CN_OK);
    CN_CHECK(vec_expect(conn, "CALL vector.search_approx('uidx', [3.0, 4.0], 10) YIELD node RETURN node.k", nullptr,
                        ""));
    CN_CHECK(create_cycle_nodes(conn));
    CN_CHECK(cycle_matches_exact(conn, "[3.0, 4.0]"));
    CN_CHECK(cycle_matches_exact(conn, "[50.0, 20.0]"));

    // The transaction sees its own vector, placed where no other node is, and the rollback takes it away.
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:U {k: 5000, v: vector([200.0, 300.0], 'f32')})") == CN_OK);
    CN_CHECK(vec_expect(conn, "CALL vector.search_approx('uidx', [200.0, 300.0], 1) YIELD node RETURN node.k", nullptr,
                        "5000;"));
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(cycle_matches_exact(conn, "[200.0, 300.0]"));
    CN_CHECK(cycle_matches_exact(conn, "[3.0, 4.0]"));

    CN_CHECK(vec_reopen(path, &database, &conn) == CN_OK);
    CN_CHECK(cycle_matches_exact(conn, "[3.0, 4.0]"));
    CN_CHECK(cycle_matches_exact(conn, "[96.0, 88.0]"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

enum { BIG_QUERIES = 5 };

/* Approximate search with every list probed equals the exact one for one query of the bounded build. */
static bool big_query_exact(cn_conn conn, uint32_t q)
{
    static char approx[4096], exact[4096], text[1024];
    snprintf(text, sizeof text,
             "WITH [x IN range(0, 299) | toFloat((%u * 13 + x * 7) %% 103)] AS qv "
             "CALL vector.search_approx('bigidx', qv, 10, %s) YIELD node, distance RETURN node.k, distance",
             q, vec_approx_options);
    if (vec_rows_text(conn, text, nullptr, approx, sizeof approx) != CN_OK) return false;
    snprintf(text, sizeof text,
             "WITH [x IN range(0, 299) | toFloat((%u * 13 + x * 7) %% 103)] AS qv "
             "CALL vector.search_exact('Big', 'v', qv, 10, 'l2') YIELD node, distance RETURN node.k, distance",
             q);
    if (vec_rows_text(conn, text, nullptr, exact, sizeof exact) != CN_OK) return false;
    if (strcmp(approx, exact) == 0 && approx[0] != 0) return true;
    fprintf(stderr, "query %u\n  approx [%.200s]\n  exact  [%.200s]\n", q, approx, exact);
    return false;
}

/* An approximate index over 5,000 vectors of 300 dimensions, 2,000 of them identical: the build ends, and searches
 * probing every list equal the exact search. */
CN_TEST(s_vec_ivf_build_32mb)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    static const uint32_t queries[BIG_QUERIES] = {0, 17, 100, 2001, 4999};
    scratch_path(path, sizeof path, "vec_ivf_build");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 5000) AS i WITH i, CASE WHEN i <= 2000 THEN 0 ELSE i END AS b "
                             "CREATE (:Big {k: i, v: vector([x IN range(0, 299) | toFloat((b * 31 + x * 17) % 101)], "
                             "'f32')})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX bigidx FOR (n:Big) ON n.v OPTIONS {indexConfig: "
                             "{`vector.dimensions`: 300, `vector.similarity_function`: 'l2', "
                             "`vector.approximate`: true}}") == CN_OK);
    for (uint32_t i = 0; i < BIG_QUERIES; i++) CN_CHECK(big_query_exact(conn, queries[i]));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* The oracle's data: 500 nodes of 8 coordinates, each an integer from -9 to 9 by a formula. */
enum { ORACLE_N = 500, ORACLE_DIMS = 8, ORACLE_K = 20, ORACLE_METRICS = 4, ORACLE_TYPES = 3 };

static int oracle_coord(uint32_t i, uint32_t x)
{
    return (int)((i * 37 + x * 11) % 19) - 9;
}

static const int oracle_query[ORACLE_DIMS] = {3, -2, 5, 0, 1, -4, 7, 2};

struct oracle_hit {
    long long key;
    uint32_t k;
};

static int oracle_order(const void *a, const void *b)
{
    const struct oracle_hit *x = a, *y = b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    return x->k < y->k ? -1 : (x->k > y->k);
}

static double oracle_distance(const char *metric, uint32_t i)
{
    double dot = 0, aa = 0, bb = 0, l1 = 0, l2 = 0;
    for (uint32_t x = 0; x < ORACLE_DIMS; x++) {
        const double c = oracle_coord(i, x), q = oracle_query[x];
        const double diff = fabs(c - q);
        dot += c * q;
        aa += c * c;
        bb += q * q;
        l1 += diff;
        l2 += diff * diff;
    }
    if (strcmp(metric, "l2") == 0) return l2;
    if (strcmp(metric, "l1") == 0) return l1;
    if (strcmp(metric, "ip") == 0) return -dot;
    return 1.0 - dot / (sqrt(aa) * sqrt(bb));
}

/* The expected rows of one metric's top ORACLE_K: node and distance, or node alone for cosine, whose distances are
 * compared in order only. Cosine distances within 1e-9 count as tied and the smaller node comes first. */
static void oracle_expected(const char *metric, char *out, size_t cap)
{
    static struct oracle_hit hits[ORACLE_N];
    static double dist[ORACLE_N + 1];
    const bool cosine = strcmp(metric, "cosine") == 0;
    for (uint32_t i = 1; i <= ORACLE_N; i++) {
        dist[i] = oracle_distance(metric, i);
        hits[i - 1] = (struct oracle_hit){(long long)floor(dist[i] * 1e9 + 0.5), i};
    }
    qsort(hits, ORACLE_N, sizeof hits[0], oracle_order);
    size_t used = 0;
    out[0] = 0;
    for (uint32_t r = 0; r < ORACLE_K; r++) {
        const uint32_t k = hits[r].k;
        if (cosine)
            used += (size_t)snprintf(out + used, cap - used, "%u;", k);
        else
            used += (size_t)snprintf(out + used, cap - used, "%u|%.6g;", k, dist[k]);
    }
}

/* vector.search_exact over 500 integer vectors for l2, l1, inner product and cosine, stored as f64, f32 and i8, equals
 * the C oracle's order and distances. */
CN_TEST(x_vec_exact_oracle)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    static const char *const labels[ORACLE_TYPES] = {"Xf64", "Xf32", "Xi8"};
    static const char *const metrics[ORACLE_METRICS] = {"l2", "l1", "ip", "cosine"};
    static char expected[1024], text[512];
    scratch_path(path, sizeof path, "vec_exact_oracle");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 500) AS i CREATE (:Xf64 {k: i, v: vector([x IN range(0, 7) | "
                             "toFloat((i * 37 + x * 11) % 19 - 9)], 'f64')})") == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 500) AS i CREATE (:Xf32 {k: i, v: vector([x IN range(0, 7) | "
                             "toFloat((i * 37 + x * 11) % 19 - 9)], 'f32')})") == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 500) AS i CREATE (:Xi8 {k: i, v: vector([x IN range(0, 7) | "
                             "(i * 37 + x * 11) % 19 - 9], 'i8')})") == CN_OK);
    for (uint32_t m = 0; m < ORACLE_METRICS; m++) {
        const bool cosine = strcmp(metrics[m], "cosine") == 0;
        oracle_expected(metrics[m], expected, sizeof expected);
        for (uint32_t t = 0; t < ORACLE_TYPES; t++) {
            snprintf(text, sizeof text,
                     "CALL vector.search_exact('%s', 'v', [3.0, -2.0, 5.0, 0.0, 1.0, -4.0, 7.0, 2.0], %u, '%s') "
                     "YIELD node, distance RETURN node.k%s",
                     labels[t], ORACLE_K, metrics[m], cosine ? "" : ", distance");
            CN_CHECK(vec_expect(conn, text, nullptr, expected));
        }
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* Exact search over 20,000 vectors of 64 dimensions, top 1,000: 1,000 rows and distances in non-decreasing order. */
CN_TEST(s_vec_exact_big)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    static char out[64 * 1024];
    scratch_path(path, sizeof path, "vec_exact_big");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 20000) AS i CREATE (:Huge {k: i, v: vector([x IN range(0, 63) | "
                             "toFloat((i * 31 + x * 17) % 251)], 'f32')})") == CN_OK);
    CN_CHECK(vec_rows_text(conn,
                           "WITH [x IN range(0, 63) | toFloat((x * 5) % 97)] AS qv "
                           "CALL vector.search_exact('Huge', 'v', qv, 1000, 'l2') YIELD node, distance "
                           "RETURN node.k, distance",
                           nullptr, out, sizeof out) == CN_OK);
    uint32_t rows = 0;
    bool sorted = true;
    double prev = -1e300;
    for (char *p = out; *p != 0; rows++) {
        char *bar = nullptr, *end = nullptr;
        (void)strtoull(p, &bar, 10);
        CN_CHECK(bar != nullptr && *bar == '|');
        const double d = strtod(bar + 1, &end);
        CN_CHECK(end != nullptr && *end == ';');
        if (d < prev) sorted = false;
        prev = d;
        p = end + 1;
    }
    fprintf(stderr, "s_vec_exact_big: %u rows\n", rows);
    CN_CHECK(rows == 1000);
    CN_CHECK(sorted);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}
