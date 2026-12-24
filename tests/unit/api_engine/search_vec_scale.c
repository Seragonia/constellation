/* Vector search at scale through the public API: identical vectors in an approximate index, the update cycle with a
 * reopen, a build with an oversized cluster, the exact search against a C oracle, and a large exact search
 * (18-search.md, Tests). */
#include <math.h>
#include <stdlib.h>

#include "search_test.h"

static const char vec_approx_options[] = "{nprobe: 100000}";

/* 2,001 identical vectors and three others: the nearest three to a query near them are the three others, and
 * every row is returned up to k, the identical ones included. */
CN_TEST(u_vec_identical)
{
    char path[CN_TEST_PATH];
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
    CN_CHECK(search_rows_are(conn,
                             "CALL vector.search_approx('idx', [10.0, 10.5], 10) YIELD node, distance "
                             "WITH node, distance ORDER BY distance LIMIT 3 RETURN node.k >= 2002",
                             nullptr, "true;true;true;"));
    CN_CHECK(search_rows_are(conn, "CALL vector.search_approx('idx', [10.0, 10.5], 10) YIELD node RETURN count(*)",
                             nullptr, "10;"));
    CN_CHECK(search_rows_are(conn, "CALL vector.search_approx('idx', [10.0, 10.5], 2100) YIELD node RETURN count(*)",
                             nullptr, "2004;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Whether the approximate search equals the exact one for a query vector text. Every list is probed and k is
 * the 2,000 rows there are, so none is left out and any vector missing from the lists or listed twice shows. */
static bool cycle_matches_exact(cn_conn conn, const char *query)
{
    static char approx[65536], exact[65536], text[512];
    snprintf(text, sizeof text,
             "CALL vector.search_approx('uidx', %s, 2000, %s) YIELD node, distance RETURN node.k, distance", query,
             vec_approx_options);
    if (search_rows(conn, text, nullptr, approx, sizeof approx) != CN_OK) return false;
    snprintf(text, sizeof text,
             "CALL vector.search_exact('U', 'v', %s, 2000, 'l2') YIELD node, distance RETURN node.k, distance", query);
    if (search_rows(conn, text, nullptr, exact, sizeof exact) != CN_OK) return false;
    if (strcmp(approx, exact) == 0 && approx[0] != 0) return true;
    fprintf(stderr, "%s\n  approx [%.300s]\n  exact  [%.300s]\n", query, approx, exact);
    return false;
}

static bool create_cycle_nodes(cn_conn conn)
{
    return exec_text(conn, "UNWIND range(1, 2000) AS i CREATE (:U {k: i, v: vector([toFloat(i % 97), "
                           "toFloat((i * 7) % 89)], 'f32')})") == CN_OK;
}

/* An approximate index over 2,000 nodes through a delete of all, a new insert, a rolled back transaction and a reopen.
 * Each search equals the exact search, and the empty index returns no rows. */
CN_TEST(u_vec_update_cycle)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "vec_update_cycle");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(create_cycle_nodes(conn));
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX uidx FOR (n:U) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: 2, "
                             "`vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(cycle_matches_exact(conn, "[3.0, 4.0]"));
    CN_CHECK(cycle_matches_exact(conn, "[96.0, 88.0]"));

    CN_CHECK(exec_text(conn, "MATCH (n:U) DETACH DELETE n") == CN_OK);
    CN_CHECK(search_rows_are(conn, "CALL vector.search_approx('uidx', [3.0, 4.0], 10) YIELD node RETURN node.k",
                             nullptr, ""));
    CN_CHECK(create_cycle_nodes(conn));
    CN_CHECK(cycle_matches_exact(conn, "[3.0, 4.0]"));
    CN_CHECK(cycle_matches_exact(conn, "[50.0, 20.0]"));
    CN_CHECK(cycle_matches_exact(conn, "[96.0, 88.0]"));

    // The transaction sees its own vector, placed where no other node is, and the rollback takes it away.
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:U {k: 5000, v: vector([200.0, 300.0], 'f32')})") == CN_OK);
    CN_CHECK(search_rows_are(conn, "CALL vector.search_approx('uidx', [200.0, 300.0], 1) YIELD node RETURN node.k",
                             nullptr, "5000;"));
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(cycle_matches_exact(conn, "[200.0, 300.0]"));
    CN_CHECK(cycle_matches_exact(conn, "[3.0, 4.0]"));

    CN_CHECK(search_reopen(path, &database, &conn) == CN_OK);
    CN_CHECK(cycle_matches_exact(conn, "[3.0, 4.0]"));
    CN_CHECK(cycle_matches_exact(conn, "[96.0, 88.0]"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

CN_TEST(u_vec_recall_after_churn)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    for (uint32_t empty = 0; empty < 2; empty++) {
        scratch_path(path, sizeof path, "vec_churn");
        CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
        if (!empty) CN_CHECK(create_cycle_nodes(conn));
        CN_CHECK(exec_text(conn,
                           "CREATE VECTOR INDEX uidx FOR (n:U) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: "
                           "2, `vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
        if (empty) CN_CHECK(create_cycle_nodes(conn));
        for (uint32_t pass = 0; pass < 2; pass++) {
            if (pass) {
                CN_CHECK(exec_text(conn, "MATCH (n:U) WHERE n.k <= 1800 DETACH DELETE n") == CN_OK);
                CN_CHECK(exec_text(conn, "UNWIND range(1, 1800) AS i CREATE (:U {k: i, v: vector([1000.0 + i % 97, "
                                         "1000.0 + (i * 7) % 89], 'f32')})") == CN_OK);
            }
            for (uint32_t i = 0; i < 5; i++) {
                char query[384], approx[128], exact[128];
                uint32_t x = pass * 1000 + i * 19, y = pass * 1000 + i * 13;
                snprintf(query, sizeof query,
                         "CALL vector.search_approx('uidx', [%u.2, %u.4], 10) "
                         "YIELD node RETURN node.k",
                         x, y);
                CN_CHECK(search_rows(conn, query, nullptr, approx, sizeof approx) == CN_OK);
                snprintf(query, sizeof query,
                         "CALL vector.search_exact('U', 'v', [%u.2, %u.4], 10, 'l2') "
                         "YIELD node RETURN node.k",
                         x, y);
                CN_CHECK(search_rows(conn, query, nullptr, exact, sizeof exact) == CN_OK);
                CN_CHECK(exact[0] && !strcmp(approx, exact));
            }
        }
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
        CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(path));
    }
}

enum { BIG_QUERIES = 5 };

/* Approximate search equals the exact one for one query of the build: every list is probed and k is the 5,000
 * rows there are, so a vector the build left out or listed twice shows. */
static bool big_query_exact(cn_conn conn, uint32_t q)
{
    static char approx[131072], exact[131072], text[1024];
    snprintf(text, sizeof text,
             "WITH [x IN range(0, 299) | toFloat((%u * 13 + x * 7) %% 103)] AS qv "
             "CALL vector.search_approx('bigidx', qv, 5000, %s) YIELD node, distance RETURN node.k, distance",
             q, vec_approx_options);
    if (search_rows(conn, text, nullptr, approx, sizeof approx) != CN_OK) return false;
    snprintf(text, sizeof text,
             "WITH [x IN range(0, 299) | toFloat((%u * 13 + x * 7) %% 103)] AS qv "
             "CALL vector.search_exact('Big', 'v', qv, 5000, 'l2') YIELD node, distance RETURN node.k, distance",
             q);
    if (search_rows(conn, text, nullptr, exact, sizeof exact) != CN_OK) return false;
    if (strcmp(approx, exact) == 0 && approx[0] != 0) return true;
    fprintf(stderr, "query %u\n  approx [%.200s]\n  exact  [%.200s]\n", q, approx, exact);
    return false;
}

/* An approximate index over 5,000 vectors of 300 dimensions, 2,000 of them identical and 32 MiB: the build ends.
 * Searches that probe all lists and return all rows equal the exact search. */
CN_TEST(s_vec_ivf_build_32mb)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    static const uint32_t queries[BIG_QUERIES] = {0, 17, 100, 2001, 4999};
    scratch_path(path, sizeof path, "vec_ivf_build");
    CN_CHECK(db_open_limit(path, 32ull << 20, &database) == CN_OK);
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
    CN_CHECK(cn_test_remove(path));
}

/* The oracle's data: 500 nodes of 8 coordinates, each an integer from -9 to 9 given by a formula. */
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

/* The expected rows of the top ORACLE_K for one metric: node and distance, or only the node for cosine, whose distances
 * are compared only in order. Cosine distances within 1e-9 count as tied, and the smaller node comes first. */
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
 * the order and distances of the C oracle. */
CN_TEST(x_vec_exact_oracle)
{
    char path[CN_TEST_PATH];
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
            CN_CHECK(search_rows_are(conn, text, nullptr, expected));
        }
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Exact search over 20,000 vectors of 64 dimensions, top 1,000: gives 1,000 rows, with distances in non-decreasing
 * order. */
CN_TEST(s_vec_exact_big)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    static char out[64 * 1024];
    scratch_path(path, sizeof path, "vec_exact_big");
    CN_CHECK(db_open_limit(path, 32ull << 20, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 20000) AS i CREATE (:Huge {k: i, v: vector([x IN range(0, 63) | "
                             "toFloat((i * 31 + x * 17) % 251)], 'f32')})") == CN_OK);
    CN_CHECK(search_rows(conn,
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
    CN_CHECK(rows == 1000);
    CN_CHECK(sorted);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Vectors with 300 f32 coordinates are stored as large values; and the approximate index's centroids, which are 300 f64
 * coordinates, longer than a value's inline bytes (50 before the build, 50 after all that reach their lists): a search
 * that probes every list, and returns every row, is therefore exactly like the exact search. */
CN_TEST(u_vec_approx_wide)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    static char approx[8192], exact[8192];
    static const char create[] = "UNWIND range($p, $p + 49) AS i CREATE (:W {k: i, v: vector([x IN range(0, 299) | "
                                 "toFloat((i * 31 + x * 17) % 101)], 'f32')})";
    static const char probe[] =
        "WITH [x IN range(0, 299) | toFloat(x % 89)] AS qv CALL vector.search_approx('wide', qv, "
        "100, {nprobe: 100000}) YIELD node, distance RETURN node.k, distance";
    static const char scan[] =
        "WITH [x IN range(0, 299) | toFloat(x % 89)] AS qv CALL vector.search_exact('W', 'v', qv, "
        "100, 'l2') YIELD node, distance RETURN node.k, distance";
    scratch_path(path, sizeof path, "vec_approx_wide");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    const cn_value first = {.type = CN_TYPE_INT64, .u.i64 = 1}, second = {.type = CN_TYPE_INT64, .u.i64 = 51};
    CN_CHECK(search_rows_are(conn, create, &first, ""));
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX wide FOR (n:W) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: "
                             "300, `vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(search_rows_are(conn, create, &second, ""));
    CN_CHECK(search_rows(conn, probe, nullptr, approx, sizeof approx) == CN_OK);
    CN_CHECK(search_rows(conn, scan, nullptr, exact, sizeof exact) == CN_OK);
    CN_CHECK(exact[0] != 0 && strcmp(approx, exact) == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
