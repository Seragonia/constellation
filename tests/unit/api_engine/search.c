/* Full-text and vector indexes declared, maintained and searched through the API: CREATE FULLTEXT INDEX, CREATE VECTOR
 * INDEX, DROP INDEX and db.indexes (15-opencypher.md, 18-search.md). */
#include <stdlib.h>

#include "search_test.h"

cn_status search_rows(cn_conn conn, const char *text, const cn_value *param, char *out, size_t cap)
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

// The buffer is static so that the frame stays small.
bool search_rows_are(cn_conn conn, const char *text, const cn_value *param, const char *expected)
{
    static char got[1 << 16];
    const cn_status status = search_rows(conn, text, param, got, sizeof got);
    if (status == CN_OK && strcmp(got, expected) == 0) return true;
    fprintf(stderr, "%.300s\n  status %u, rows [%.300s], expected [%.300s]\n", text, status, got, expected);
    return false;
}

static bool rows_are(cn_conn conn, const char *text, const char *expected)
{
    return search_rows_are(conn, text, nullptr, expected);
}

/* Whether a statement fails with the status want and a message that holds part, naming name, with no suggestion. */
static bool fails_with(cn_conn conn, const char *text, cn_status want, const char *part, const char *name)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error error;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error);
    if (status == CN_OK) {
        status = cn_execute(stmt, &result, &error);
        if (status == CN_OK) {
            while ((status = cn_result_next(result, &batch, &error)) == CN_OK) cn_batch_release(batch);
            (void)cn_result_close(result);
        }
        (void)cn_stmt_close(stmt);
    }
    char got[96] = {0}, hint[96];
    uint32_t n = 0;
    const bool named = name == nullptr || (cn_error_name(&error, got, sizeof got - 1, &n) == CN_OK &&
                                           n == strlen(name) && memcmp(got, name, n) == 0);
    const bool ok = status == want && strstr(cn_error_message(&error), part) != nullptr && named &&
                    cn_error_suggestion(&error, 0, hint, sizeof hint, &n) == CN_EOF;
    if (!ok) fprintf(stderr, "%s\n  status %u, message [%s], name [%s]\n", text, status, cn_error_message(&error), got);
    return ok;
}

cn_status search_reopen(const char *path, cn_db *database, cn_conn *conn)
{
    cn_status status = cn_disconnect(*conn);
    if (status == CN_OK) status = cn_close(*database);
    if (status == CN_OK) status = db_open_at(path, database);
    if (status == CN_OK) status = cn_connect(*database, conn, nullptr);
    return status;
}

static const char ranked[] = "CALL fts.search('docs', 'quick fox', 10) YIELD node, score RETURN node.k, score > 0";

/* A full-text index created over existing nodes, kept up to date by writes, ranked by BM25 and kept across a reopen. It
 * is then dropped and created again under its name with another analyzer, which starts from the data alone. */
CN_TEST(u_api_engine_search_fulltext)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_fulltext");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:Doc {k: 1, t: 'the quick brown fox'}), (:Doc {k: 2, t: 'a lazy dog'}), "
                             "(:Doc {k: 3, t: 'quick quick fox jumps'}), (:Other {k: 4, t: 'quick fox'})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX docs FOR (n:Doc) ON EACH [n.t]") == CN_OK);
    // k 3 holds both terms more often in a shorter text: it ranks first; the other label stays out.
    CN_CHECK(rows_are(conn, ranked, "3|true;1|true;"));
    CN_CHECK(rows_are(conn, "CALL fts.query('docs', 'quick AND NOT brown', 10) YIELD node RETURN node.k", "3;"));
    CN_CHECK(rows_are(conn, "CALL fts.query('docs', '\"brown fox\"', 10) YIELD node RETURN node.k", "1;"));
    CN_CHECK(rows_are(conn, "CALL fts.count('docs', 'quick OR dog') YIELD count AS c RETURN c", "3;"));
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'quick fox', 1) YIELD node RETURN node.k", "3;"));
    // A search writes nothing, so it runs in a read-only transaction.
    CN_CHECK(cn_begin(conn, CN_TXN_READ_ONLY, nullptr) == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'quick fox', 1) YIELD node RETURN node.k", "3;"));
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_OK);

    // Writes keep it up to date: a new node, a changed text, a removed node, and a label taken away.
    CN_CHECK(exec_text(conn, "CREATE (:Doc {k: 5, t: 'fox fox fox'})") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:Doc {k: 1}) SET n.t = 'a brown bear'") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:Doc {k: 3}) DETACH DELETE n") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox', 10) YIELD node RETURN node.k", "5;"));
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'bear', 10) YIELD node RETURN node.k", "1;"));
    CN_CHECK(exec_text(conn, "MATCH (n:Doc {k: 5}) REMOVE n:Doc") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox', 10) YIELD node RETURN node.k", ""));
    // A search after a write in the same statement sees the write.
    CN_CHECK(rows_are(conn,
                      "CREATE (:Doc {k: 6, t: 'red fox'}) WITH 1 AS one "
                      "CALL fts.search('docs', 'fox', 10) YIELD node RETURN node.k",
                      "6;"));

    CN_CHECK(search_reopen(path, &database, &conn) == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox bear', 10) YIELD node RETURN node.k", "6;1;"));
    CN_CHECK(rows_are(conn, "CALL fts.count('docs', 'dog') YIELD count AS c RETURN c", "1;"));

    CN_CHECK(exec_text(conn, "DROP INDEX docs") == CN_OK);
    CN_CHECK(fails_with(conn, "CALL fts.search('docs', 'fox', 10) YIELD node RETURN node", CN_ERR_ARGUMENT,
                        "no full-text index of this name", "docs"));
    CN_CHECK(exec_text(conn, "CREATE (:Doc {k: 7, t: 'jumping foxes'})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX docs IF NOT EXISTS FOR (n:Doc) ON EACH [n.t] "
                             "OPTIONS {indexConfig: {`fulltext.analyzer`: 'porter'}}") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'jump fox', 10) YIELD node RETURN node.k", "7;6;"));
    CN_CHECK(rows_are(conn, "CALL fts.count('docs', 'fox OR dog OR bear') YIELD count AS c RETURN c", "4;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A full-text index on relationships, one on two properties, and one on a label that has no element yet. */
CN_TEST(u_api_engine_search_fulltext_shapes)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_shapes");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (a:P {k: 1})-[:R {k: 10, a: 'red apple', b: 'green'}]->(b:P {k: 2}), "
                             "(b)-[:R {k: 11, a: 'pear', b: 'red'}]->(a), (a)-[:S {k: 12, a: 'red'}]->(b)") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX notes FOR ()-[r:R]-() ON EACH [r.a, r.b]") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX FOR (n:Empty) ON EACH [n.t] "
                             "OPTIONS {indexConfig: {`fulltext.analyzer`: 'trigram'}}") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('notes', 'red', 10) YIELD node RETURN node.k ORDER BY node.k", "10;11;"));
    CN_CHECK(rows_are(conn, "CALL fts.search('notes', 'green', 10) YIELD node RETURN type(node), node.k", "R|10;"));
    CN_CHECK(exec_text(conn, "CREATE ()-[:R {k:13, a:'blue', b:'blue'}]->()") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('notes','blue',10) YIELD node RETURN node.k", "13;"));
    CN_CHECK(rows_are(conn, "CALL fts.count('notes','blue') YIELD count AS c RETURN c", "1;"));
    CN_CHECK(exec_text(conn, "CREATE (:Article {a:'blue', b:'red'})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX articles FOR (n:Article) ON EACH [n.a, n.b]") == CN_OK);
    CN_CHECK(rows_are(conn,
                      "CALL fts.search('articles','blue',1) YIELD score AS s "
                      "CALL fts.search('articles','blue red',10) YIELD score RETURN score = 2*s",
                      "true;"));
    CN_CHECK(exec_text(conn, "CREATE (:Empty {t: 'Constellation'})") == CN_OK);
    CN_CHECK(
        rows_are(conn, "CALL fts.search('fulltext_Empty_t', 'tell', 10) YIELD node RETURN node.t", "Constellation;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

struct text_source {
    const char *text;
    size_t len, pos;
};

static cn_status text_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct text_source *src = ctx;
    const size_t left = src->len - src->pos;
    *n = left < cap ? (uint32_t)left : cap;
    memcpy(dst, src->text + src->pos, *n);
    src->pos += *n;
    return CN_OK;
}

static cn_status copy_text(cn_conn conn, const char *text, const char *csv)
{
    struct text_source src = {.text = csv, .len = strlen(csv)};
    const cn_source source = {.struct_size = sizeof source, .read = text_read, .ctx = &src};
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_bind_source(stmt, "rows", 4, &source);
    if (status == CN_OK) status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status == CN_EOF ? CN_OK : status;
}

/* Writers without a plan keep the search indexes: COPY in one transaction and in batches, on nodes and relationships,
 * and a job that puts its values over an indexed text. */
CN_TEST(u_api_engine_search_loads)
{
    char path[CN_TEST_PATH], state[64] = {0};
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_loads");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    // Relationship rows match their ends in the graph by a declared key.
    CN_CHECK(exec_text(conn, "CREATE CONSTRAINT doc_key FOR (n:Doc) REQUIRE n.k IS KEY") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX docs FOR (n:Doc) ON EACH [n.t]") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX notes FOR ()-[r:R]-() ON EACH [r.t]") == CN_OK);
    CN_CHECK(copy_text(conn, "COPY Doc FROM $rows {key: 'k', header: true}", "k,t\n1,red fox\n2,dog\n") == CN_OK);
    CN_CHECK(copy_text(conn, "COPY Doc FROM $rows {key: 'k', header: true} OPTIONS {batch_rows: 1}",
                       "k,t\n3,grey fox\n4,brown bear\n5,wolf\n") == CN_OK);
    CN_CHECK(copy_text(conn, "COPY R FROM $rows {from: 'a', to: 'b', from_label: 'Doc', to_label: 'Doc', header: true}",
                       "a,b,t\n1,2,first note\n") == CN_OK);
    static const char fox[] = "CALL fts.query('docs', 'fox', 10) YIELD node RETURN node.k ORDER BY node.k";
    CN_CHECK(rows_are(conn, fox, "1;3;"));
    CN_CHECK(rows_are(conn, "CALL fts.count('docs', 'fox OR dog OR bear OR wolf') YIELD count AS c RETURN c", "5;"));
    CN_CHECK(rows_are(conn, "CALL fts.count('notes', 'note') YIELD count AS c RETURN c", "1;"));
    CN_CHECK(exec_text(conn, "MATCH (n:Doc {k: 3}) SET n.t = 'hare'") == CN_OK && rows_are(conn, fox, "1;"));
    CN_CHECK(search_reopen(path, &database, &conn) == CN_OK && rows_are(conn, fox, "1;"));

    char job[64], text[128];
    CN_CHECK(search_rows(conn, "CALL algo.submit('wcc', {}, {output: 'PROPERTY', property: 't'}) YIELD job RETURN job",
                         nullptr, job, sizeof job) == CN_OK);
    snprintf(text, sizeof text, "CALL algo.status(%.*s) YIELD state RETURN state", (int)strcspn(job, ";"), job);
    do CN_CHECK(search_rows(conn, text, nullptr, state, sizeof state) == CN_OK);
    while (strcmp(state, "RUNNING;") == 0);
    CN_CHECK(strcmp(state, "DONE;") == 0);
    CN_CHECK(rows_are(conn, "MATCH (n:Doc) WHERE n.t IS :: STRING RETURN count(*)", "0;"));
    CN_CHECK(
        rows_are(conn, "CALL fts.count('docs', 'fox OR dog OR bear OR wolf OR hare') YIELD count AS c RETURN c", "0;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(path));
}

static const char nearest[] = "CALL vector.search_approx('vecs', [1.0, 0.0], 10) YIELD node, distance "
                              "RETURN node.k, distance";

/* A vector index created over existing vectors, checked on every write, searched exactly and through the approximate
 * name, kept across a reopen and dropped. */
CN_TEST(u_api_engine_search_vector)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_vector");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND [[1, 1.0, 0.0], [2, 0.0, 1.0], [3, 0.5, 0.5]] AS r "
                             "CREATE (:V {k: r[0], v: vector([r[1], r[2]], 'f32')})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:V {k: 4, v: 'not a vector'}), (:V {k: 5})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX vecs FOR (n:V) ON n.v OPTIONS {indexConfig: "
                             "{`vector.dimensions`: 2, `vector.similarity_function`: 'euclidean'}}") == CN_OK);
    CN_CHECK(rows_are(conn, nearest, "1|0;3|0.5;2|2;"));
    CN_CHECK(rows_are(conn, "CALL vector.search_exact('V', 'v', [1.0, 2.0], 0, 'l2') YIELD node RETURN node.k", ""));
    CN_CHECK(fails_with(conn, "CALL vector.search_exact('V', 'v', [1.0, 2.0], -1, 'l2') YIELD node RETURN node",
                        CN_ERR_ARGUMENT, "k must be nonnegative", nullptr));
    CN_CHECK(fails_with(conn, "CALL vector.search_approx('vecs', [1.0, 2.0, 3.0], 1) YIELD node RETURN node",
                        CN_ERR_ARGUMENT, "the query has 3 dimensions, the index 2", nullptr));
    CN_CHECK(exec_text(conn, "CREATE (:V {v: [0.0/0.0, 1.0]})") == CN_ERR_ARGUMENT);
    // A refused row, metric or query says why.
    CN_CHECK(fails_with(conn, "CALL vector.search_exact('V', 'v', [1.0, 2.0, 3.0], 1, 'l2') YIELD node RETURN node",
                        CN_ERR_ARGUMENT, ": 2 dimensions, the query has 3", nullptr));
    CN_CHECK(fails_with(conn, "CALL vector.search_exact('V', 'v', [1.0, 2.0], 1, 'dot') YIELD node RETURN node",
                        CN_ERR_ARGUMENT, "metric is 'l2', 'cosine', 'ip' or 'l1', not 'dot'", nullptr));
    CN_CHECK(fails_with(conn, "CALL vector.search_exact('V', 'v', [0.0, 0.0], 1, 'cosine') YIELD node RETURN node",
                        CN_ERR_ARGUMENT, "the query is a zero vector", nullptr));
    CN_CHECK(rows_are(conn, "CALL vector.search_approx('vecs', [1.0, 0.0], 2, {nprobe: 4}) YIELD node RETURN node.k",
                      "1;3;"));
    CN_CHECK(
        rows_are(conn, "CALL vector.search_exact('V', 'v', [0.0, 1.0], 1, 'cosine') YIELD node RETURN node.k", "2;"));

    // Every write is checked against the index: another dimension fails, and a good vector enters.
    CN_CHECK(fails_with(conn, "CREATE (:V {k: 6, v: vector([1.0, 0.0, 0.0])})", CN_ERR_ARGUMENT,
                        ": 3 dimensions, the index has 2", nullptr));
    CN_CHECK(fails_with(conn, "MATCH (n:V {k: 2}) SET n.v = vector([1.0, 0.0, 0.0])", CN_ERR_ARGUMENT,
                        "invalid vector for the index on node ", nullptr));
    CN_CHECK(exec_text(conn, "CREATE (:V {k: 7, v: vector([0.9, 0.1])})") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:V {k: 3}) DETACH DELETE n") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:V {k: 2}) SET n.v = vector([2.0, 0.0])") == CN_OK);
    CN_CHECK(rows_are(conn, nearest, "1|0;7|0.02;2|1;"));

    CN_CHECK(search_reopen(path, &database, &conn) == CN_OK);
    CN_CHECK(rows_are(conn, nearest, "1|0;7|0.02;2|1;"));
    CN_CHECK(exec_text(conn, "CREATE (:V {k: 8, v: vector([1.0])})") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CALL vector.search_approx('vecs', [1.0, 0.0, 0.0], 1) YIELD node RETURN node") ==
             CN_ERR_ARGUMENT);

    // Creating an index over a vector that it refuses fails and leaves no entry.
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX wide FOR (n:V) ON (n.v) "
                             "OPTIONS {indexConfig: {`vector.dimensions`: 3}}") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CALL vector.search_approx('wide', [1.0, 0.0, 0.0], 1) YIELD node RETURN node") ==
             CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "DROP INDEX vecs") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:V {k: 9, v: vector([1.0, 2.0, 3.0])})") == CN_OK);
    CN_CHECK(exec_text(conn, "CALL vector.search_approx('vecs', [1.0, 0.0], 1) YIELD node RETURN node") ==
             CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Whether the approximate search equals the exact one for the query vector given as text. */
static bool approx_is_exact(cn_conn conn, const char *index, const char *query, uint32_t k, uint32_t nprobe)
{
    static char text[512], approx[2048], exact[2048];
    snprintf(text, sizeof text,
             "CALL vector.search_approx('%s', %s, %u, {nprobe: %u}) YIELD node, distance RETURN node.k, distance",
             index, query, k, nprobe);
    if (search_rows(conn, text, nullptr, approx, sizeof approx) != CN_OK) return false;
    snprintf(text, sizeof text,
             "CALL vector.search_exact('A', 'v', %s, %u, 'l2') YIELD node, distance RETURN node.k, distance", query, k);
    if (search_rows(conn, text, nullptr, exact, sizeof exact) != CN_OK) return false;
    if (strcmp(approx, exact) == 0 && approx[0] != 0) return true;
    fprintf(stderr, "%s\n  approx [%s]\n  exact  [%s]\n", query, approx, exact);
    return false;
}

/* An approximate index built over 3,000 nodes, so its tree has more than one level: searches that probe every list
 * equal the exact ones; writes, deletes and updates are kept, also across a reopen; an index created empty grows from
 * its first vector; identical vectors end as one leaf; a cosine one and bad nprobe values are refused. */
CN_TEST(u_api_engine_search_approx)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_approx");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    // The residues of 17, 13, 7 and 5 make 3,000 distinct vectors.
    CN_CHECK(exec_text(conn, "UNWIND range(1, 3000) AS i CREATE (:A {k: i, v: vector([toFloat(i % 17), "
                             "toFloat(i % 13), toFloat(i % 7), toFloat(i % 5)], 'f32')})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX near FOR (n:A) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: 4, "
                             "`vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(approx_is_exact(conn, "near", "[3.0, 4.0, 5.0, 1.0]", 5, 10000));
    CN_CHECK(approx_is_exact(conn, "near", "[16.5, 0.2, 6.0, 4.0]", 20, 10000));
    CN_CHECK(
        rows_are(conn, "CALL vector.search_approx('near', [1.0, 1.0, 1.0, 1.0], 1) YIELD node RETURN node.k", "1;"));

    CN_CHECK(exec_text(conn, "CREATE (:A {k: 9001, v: vector([100.0, 100.0, 100.0, 100.0])})") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:A {k: 1}) DETACH DELETE n") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:A {k: 2}) SET n.v = vector([-50.0, -50.0, -50.0, -50.0])") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:A {k: 3}) SET n.v = 'not a vector'") == CN_OK);
    static const char *const queries[] = {"[100.0, 99.0, 100.0, 100.0]", "[-49.0, -50.0, -50.0, -50.0]",
                                          "[1.0, 1.0, 1.0, 1.0]", "[3.0, 3.0, 3.0, 3.0]"};
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(approx_is_exact(conn, "near", queries[i], 3, 10000));
    CN_CHECK(search_reopen(path, &database, &conn) == CN_OK);
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(approx_is_exact(conn, "near", queries[i], 3, 10000));
    CN_CHECK(rows_are(conn,
                      "CALL vector.search_approx('near', [100.0, 100.0, 100.0, 100.0], 1) YIELD node "
                      "RETURN node.k",
                      "9001;"));

    // An index created empty grows from its first vector.
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX grown FOR (n:B) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: "
                             "2, `vector.similarity_function`: 'euclidean', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 5) AS i CREATE (:B {k: i, v: vector([toFloat(i), 0.0])})") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL vector.search_approx('grown', [4.2, 0.0], 3) YIELD node RETURN node.k", "4;5;3;"));
    CN_CHECK(exec_text(conn, "CREATE (:B {k: 6})") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:B {k: 6}) SET n.v = vector([9.0, 0.0])") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL vector.search_approx('grown', [9.0, 0.0], 1) YIELD node RETURN node.k", "6;"));
    CN_CHECK(exec_text(conn, "MATCH (n:B {k: 1}) SET n.v = null SET n.v = [1.0, 0.0]") == CN_OK);
    CN_CHECK(rows_are(conn,
                      "CALL vector.search_approx('grown', [1.0, 0.0], 6) YIELD node "
                      "WITH node WHERE node.k = 1 RETURN count(*)",
                      "1;"));
    CN_CHECK(exec_text(conn, "DROP INDEX grown") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX dotidx FOR (n:B) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: "
                             "2, `vector.similarity_function`: 'ip', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL vector.search_approx('dotidx', [1.0, 0.0], 1) YIELD node RETURN node.k", "6;"));

    // 2,001 identical vectors and one other: the split makes no progress, so they stay one leaf.
    CN_CHECK(exec_text(conn, "UNWIND range(1, 2001) AS i CREATE (:C {k: i, v: vector([1.0, 2.0])})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:C {k: 0, v: vector([5.0, 5.0])})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX same FOR (n:C) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: "
                             "2, `vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL vector.search_approx('same', [5.0, 5.0], 3) YIELD node RETURN node.k", "0;1;2;"));

    CN_CHECK(fails_with(conn,
                        "CREATE VECTOR INDEX bad FOR (n:A) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: 4, "
                        "`vector.approximate`: true}}",
                        CN_ERR_ARGUMENT, "needs vector.similarity_function 'euclidean' or 'l2'", nullptr));
    CN_CHECK(fails_with(conn,
                        "CALL vector.search_approx('near', [1.0, 1.0, 1.0, 1.0], 1, {nprobe: 0}) YIELD node "
                        "RETURN node",
                        CN_ERR_ARGUMENT, "nprobe must be a positive integer", "nprobe"));
    CN_CHECK(fails_with(conn,
                        "CALL vector.search_approx('near', [1.0, 1.0, 1.0, 1.0], 1, {lists: 2}) YIELD node "
                        "RETURN node",
                        CN_ERR_ARGUMENT, "unknown search option", "lists"));
    CN_CHECK(exec_text(conn, "DROP INDEX near") == CN_OK);
    CN_CHECK(exec_text(conn, "CALL vector.search_approx('near', [1.0, 0.0, 0.0, 0.0], 1) YIELD node RETURN node") ==
             CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Whether the rows of text hold part. */
static bool rows_hold(cn_conn conn, const char *text, const cn_value *param, const char *part)
{
    static char got[4096];
    const cn_status status = search_rows(conn, text, param, got, sizeof got);
    if (status == CN_OK && strstr(got, part) != nullptr) return true;
    fprintf(stderr, "%s\n  status %u, rows [%s], expected a part [%s]\n", text, status, got, part);
    return false;
}

/* EXPLAIN and PROFILE end each row with a detail: vector.search_approx names the approximate index and its nprobe, or
 * the exact scan of a plain index. An index that is unknown before the run leaves the detail null. */
CN_TEST(u_api_engine_search_explain)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_explain");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 5) AS i CREATE (:E {k: i, v: vector([toFloat(i), 0.0])})") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX near FOR (n:E) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: 2, "
                             "`vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX flat FOR (n:F) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: 2, "
                             "`vector.similarity_function`: 'l2'}}") == CN_OK);
    CN_CHECK(rows_hold(conn, "EXPLAIN CALL vector.search_approx('near', [1.0, 0.0], 3) YIELD node RETURN node.k",
                       nullptr, "|approximate index near, nprobe 32;"));
    CN_CHECK(rows_hold(conn,
                       "PROFILE CALL vector.search_approx('near', [1.0, 0.0], 3, {nprobe: 5}) YIELD node RETURN node.k",
                       nullptr, "|approximate index near, nprobe 5;"));
    CN_CHECK(rows_hold(conn, "EXPLAIN CALL vector.search_approx('flat', [1.0, 0.0], 3) YIELD node RETURN node.k",
                       nullptr, "|exact scan, index flat;"));
    const cn_value name = {.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)"near", 4}};
    CN_CHECK(rows_hold(conn, "EXPLAIN CALL vector.search_approx($p, [1.0, 0.0], 3) YIELD node RETURN node.k", &name,
                       "|approximate index near, nprobe 32;"));
    static char got[4096];
    CN_CHECK(search_rows(conn, "EXPLAIN CALL vector.search_approx('none', [1.0, 0.0], 3) YIELD node RETURN node.k",
                         nullptr, got, sizeof got) == CN_OK);
    CN_CHECK(strstr(got, "|ProcedureCall|") != nullptr && strstr(got, "index none") == nullptr);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

enum : uint32_t { RECALL_N = 20000, RECALL_N_FULL = 100000, RECALL_DIMS = 16, RECALL_QUERIES = 40, RECALL_K = 10 };

/* The test's random coordinates, as the statement below makes them: a MINSTD step, a square and another step. */
static float recall_coord(uint64_t i, uint32_t j)
{
    const uint64_t p = 2147483647, a = (i * RECALL_DIMS + j) * 48271 % p, b = a * a % p;
    return (float)((double)(b * 48271 % p) / 2147483647.0);
}

struct recall_hit {
    double d;
    uint32_t k;
};

/* The exact top RECALL_K of the query vector q over the generated vectors, by squared L2 and then by k. */
static void recall_truth(const float *q, const float *data, uint32_t n_data, uint32_t *out)
{
    static struct recall_hit best[RECALL_K + 1];
    uint32_t n = 0;
    for (uint32_t i = 1; i <= n_data; i++) {
        double d = 0;
        for (uint32_t j = 0; j < RECALL_DIMS; j++) {
            const double diff = (double)data[(size_t)(i - 1) * RECALL_DIMS + j] - q[j];
            d += diff * diff;
        }
        if (n == RECALL_K && d >= best[n - 1].d) continue;
        uint32_t at = n < RECALL_K ? n++ : RECALL_K - 1;
        while (at > 0 && best[at - 1].d > d) {
            best[at] = best[at - 1];
            at--;
        }
        best[at] = (struct recall_hit){d, i};
    }
    for (uint32_t i = 0; i < RECALL_K; i++) out[i] = best[i].k;
}

/* recall@10 of vector.search_approx against the exact top 10 over 20,000 random 16-dimension vectors, or 100,000 with
 * CN_VEC_RECALL_FULL set (the nightly form), reported per nprobe; at the default nprobe of 32 it is at least 0.95, it
 * never falls as nprobe grows, for any query, and with every list probed it is 1. A search asking for more rows than
 * its lists hold reads more lists, so it returns k rows whenever k exist. */
CN_TEST(x_vec_recall)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "vec_recall");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    const uint32_t n = getenv("CN_VEC_RECALL_FULL") != nullptr ? RECALL_N_FULL : RECALL_N;
    static char text[1024], got[512];
    snprintf(text, sizeof text,
             "UNWIND range(1, %u) AS i "
             "WITH i, [j IN range(0, 15) | (i * 16 + j) * 48271 %% 2147483647] AS a "
             "WITH i, [x IN a | x * x %% 2147483647] AS b "
             "CREATE (:R {k: i, v: vector([x IN b | toFloat(x * 48271 %% 2147483647) / 2147483647.0], "
             "'f32')})",
             n);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX recall FOR (n:R) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: "
                             "16, `vector.similarity_function`: 'l2', `vector.approximate`: true}}") == CN_OK);
    static float data[(size_t)RECALL_N_FULL * RECALL_DIMS];
    for (uint32_t i = 1; i <= n; i++)
        for (uint32_t j = 0; j < RECALL_DIMS; j++) data[(size_t)(i - 1) * RECALL_DIMS + j] = recall_coord(i, j);
    static const uint32_t probes[] = {1, 4, 8, 16, 32, 64, 100000};
    static uint32_t truth[RECALL_QUERIES][RECALL_K];
    static float queries[RECALL_QUERIES][RECALL_DIMS];
    for (uint32_t q = 0; q < RECALL_QUERIES; q++) {
        // Queries that are not in the data: they use the coordinates of vectors past the generated ones.
        for (uint32_t j = 0; j < RECALL_DIMS; j++) queries[q][j] = recall_coord(RECALL_N_FULL + 1 + q, j);
        recall_truth(queries[q], data, n, truth[q]);
    }
    uint32_t before[RECALL_QUERIES] = {0};
    for (uint32_t p = 0; p < sizeof probes / sizeof probes[0]; p++) {
        uint32_t found = 0;
        for (uint32_t q = 0; q < RECALL_QUERIES; q++) {
            uint32_t own = 0;
            int used = snprintf(text, sizeof text, "CALL vector.search_approx('recall', [");
            for (uint32_t j = 0; j < RECALL_DIMS; j++)
                used += snprintf(text + used, sizeof text - (size_t)used, "%s%.9g", j ? ", " : "", queries[q][j]);
            snprintf(text + used, sizeof text - (size_t)used, "], %u, {nprobe: %u}) YIELD node RETURN node.k", RECALL_K,
                     probes[p]);
            CN_CHECK(search_rows(conn, text, nullptr, got, sizeof got) == CN_OK);
            for (const char *row = got; *row != 0; row = strchr(row, ';') + 1) {
                const uint32_t k = (uint32_t)strtoul(row, nullptr, 10);
                for (uint32_t i = 0; i < RECALL_K; i++) own += truth[q][i] == k;
            }
            CN_CHECK(own >= before[q]);
            before[q] = own;
            found += own;
        }
        const double recall = (double)found / (RECALL_QUERIES * RECALL_K);
        fprintf(stderr, "x_vec_recall: nprobe %u recall@10 %.3f\n", probes[p], recall);
        if (probes[p] == 32) CN_CHECK(recall >= 0.95);
        if (probes[p] == 100000) CN_CHECK(recall == 1.0);
    }
    CN_CHECK(rows_are(conn,
                      "CALL vector.search_approx('recall', [0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, "
                      "0.5, 0.5, 0.5, 0.5, 0.5, 0.5], 2000, {nprobe: 1}) YIELD node RETURN count(*)",
                      "2000;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Searches inside an explicit transaction see its writes, and a rollback takes them away. Also a filter after YIELD,
 * every element type in one vector index, the exact metrics, and EXPLAIN of a search and of a write behind an Eager
 * stage. */
CN_TEST(u_api_engine_search_in_transaction)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_txn");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX docs FOR (n:Doc) ON EACH [n.t]") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX vecs FOR (n:V) ON n.v OPTIONS {indexConfig: "
                             "{`vector.dimensions`: 2, `vector.similarity_function`: 'l2'}}") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:Doc {k: 1, t: 'red fox'})") == CN_OK);

    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:Doc {k: 2, t: 'grey fox'}), (:V {k: 1, v: vector([0.5, 0.5], 'f16')})") ==
             CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:Doc {k: 1}) SET n.t = 'red hen'") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox', 10) YIELD node RETURN node.k", "2;"));
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'hen', 10) YIELD node RETURN node.k", "1;"));
    CN_CHECK(rows_are(conn, "CALL vector.search_approx('vecs', [1.0, 0.0], 5) YIELD node RETURN node.k", "1;"));
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox', 10) YIELD node RETURN node.k", "1;"));
    CN_CHECK(rows_are(conn, "CALL fts.count('docs', 'hen OR grey') YIELD count AS c RETURN c", "0;"));
    CN_CHECK(rows_are(conn, "CALL vector.search_approx('vecs', [1.0, 0.0], 5) YIELD node RETURN node.k", ""));

    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn,
                       "CREATE (:Doc {k: 3, t: 'fox fox'}), (:V {k: 1, v: vector([0.5, 0.5], 'f16')}), "
                       "(:V {k: 2, v: vector([2, 0], 'i8')}), (:V {k: 3, v: vector([0.0, 1.0], 'f64')})") == CN_OK);
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox', 10) YIELD node RETURN node.k", "3;1;"));
    // A filter after YIELD keeps the rows of the cut that pass it: the cut is the call's top k, before the filter.
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox', 10) YIELD node WHERE node.k < 3 RETURN node.k", "1;"));
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox', 1) YIELD node WHERE node.k < 3 RETURN node.k", ""));
    CN_CHECK(rows_are(conn, "CALL fts.search('docs', 'fox', 2) YIELD node WHERE node.k < 3 RETURN node.k", "1;"));
    CN_CHECK(rows_are(conn, "CALL fts.query('docs', 'fox', 1) YIELD node WHERE node.k < 3 RETURN node.k", ""));
    CN_CHECK(rows_are(conn,
                      "CALL vector.search_exact('V', 'v', [1.0, 0.0], 1, 'l2') YIELD node WHERE node.k > 1 "
                      "RETURN node.k",
                      ""));
    CN_CHECK(rows_are(conn,
                      "CALL vector.search_approx('vecs', [1.0, 0.0], 5) YIELD node, distance "
                      "RETURN node.k, distance",
                      "1|0.5;2|1;3|2;"));
    CN_CHECK(rows_are(conn,
                      "CALL vector.search_exact('V', 'v', [1.0, 0.0], 5, 'l1') YIELD node, distance "
                      "RETURN node.k, distance",
                      "1|1;2|1;3|2;"));
    CN_CHECK(rows_are(conn,
                      "CALL vector.search_exact('V', 'v', [1.0, 0.0], 5, 'ip') YIELD node, distance "
                      "RETURN node.k, distance",
                      "2|-2;1|-0.5;3|0;"));

    static char plan[4096];
    CN_CHECK(search_rows(conn, "EXPLAIN CALL vector.search_approx('vecs', [1.0, 0.0], 2) YIELD node RETURN node.k",
                         nullptr, plan, sizeof plan) == CN_OK);
    CN_CHECK(strstr(plan, "|ProcedureCall|") != nullptr && strstr(plan, "|Argument|") != nullptr);
    CN_CHECK(search_rows(conn, "EXPLAIN MATCH (n:Doc) SET n.t = 'x' WITH n MATCH (m:Doc) RETURN m.k", nullptr, plan,
                         sizeof plan) == CN_OK);
    CN_CHECK(strstr(plan, "|SetProperty|") != nullptr && strstr(plan, "|Eager|") != nullptr);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* The refusals of the declarations, each of which leaves the catalog as it was. */
CN_TEST(u_api_engine_search_refusals)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_refusals");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX docs FOR (n:Doc) ON EACH [n.t]") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX docs FOR (n:Doc) ON EACH [n.u]") == CN_ERR_SEMANTIC);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX docs FOR (n:Doc) ON n.v "
                             "OPTIONS {indexConfig: {`vector.dimensions`: 2}}") == CN_ERR_SEMANTIC);
    CN_CHECK(exec_text(conn, "CREATE INDEX docs FOR (n:Doc) ON (n.t)") == CN_ERR_SEMANTIC);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX v FOR (n:Doc) ON n.v") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX v FOR (n:Doc) ON n.v "
                             "OPTIONS {indexConfig: {`vector.dimensions`: 0}}") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX v FOR (n:Doc) ON n.v "
                             "OPTIONS {indexConfig: {`vector.dimensions`: 2, `vector.similarity_function`: 'l1'}}") ==
             CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn,
                       "CREATE VECTOR INDEX v FOR (n:Doc) ON n.v "
                       "OPTIONS {indexConfig: {`vector.dimensions`: 2, `vector.hnsw.m`: 16}}") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX v FOR (n:Doc) ON n.v OPTIONS {indexProvider: 'x'}") ==
             CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX v FOR (n:Doc) ON n.v OPTIONS 'dims'") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX f FOR (n:Doc) ON EACH [n.t] "
                             "OPTIONS {indexConfig: {`fulltext.analyzer`: 'english'}}") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX f FOR (n:Doc) ON EACH [n.t] "
                             "OPTIONS {indexConfig: {`fulltext.analyzer`: 'trigram', "
                             "`fulltext.tokenchars`: '-'}}") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX f FOR (n:Doc) ON EACH [n.t] "
                             "OPTIONS {indexConfig: {`fulltext.remove_diacritics`: 3}}") == CN_ERR_ARGUMENT);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX v FOR (n:Doc) ON (n.a, n.b) "
                             "OPTIONS {indexConfig: {`vector.dimensions`: 2}}") == CN_ERR_SEMANTIC);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX f FOR (n:Doc) ON (n.t)") == CN_ERR_SYNTAX);
    CN_CHECK(exec_text(conn, "CREATE INDEX f FOR (n:Doc) ON (n.t) OPTIONS {}") == CN_ERR_SYNTAX);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX f FOR (n:Doc) ON EACH [n.t] OPTIONS {indexConfig: {x: m.y}}") ==
             CN_ERR_SEMANTIC);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX f FOR (n:Doc) ON EACH [n.t]") == CN_ERR_SEMANTIC);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(exec_text(conn, "DROP INDEX missing") == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(exec_text(conn, "DROP INDEX missing IF EXISTS") == CN_OK);
    CN_CHECK(exec_text(conn, "DROP CONSTRAINT docs") == CN_ERR_ENTITY_NOT_FOUND);
    // A setting that comes from a parameter is read when the command runs.
    const cn_value dims = {.type = CN_TYPE_INT64, .u.i64 = 3};
    char got[256];
    CN_CHECK(search_rows(conn,
                         "CREATE VECTOR INDEX v FOR (n:Doc) ON n.v OPTIONS {indexConfig: {`vector.dimensions`: $p}}",
                         &dims, got, sizeof got) == CN_OK);
    CN_CHECK(rows_are(conn, "CALL db.indexes() YIELD name, type RETURN name, type", "docs|FULLTEXT;v|VECTOR;"));
    // Tokenizer options fill the body of the catalog entry. Options that exceed it are refused.
    static char text[2400], chars[2001];
    memset(chars, '-', sizeof chars - 1);
    chars[900] = '\0';
    snprintf(
        text, sizeof text,
        "CREATE FULLTEXT INDEX wide FOR (n:Doc) ON EACH [n.w] OPTIONS {indexConfig: {`fulltext.tokenchars`: '%s'}}",
        chars);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:Doc {w: 'red-green blue'})") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL fts.search('wide', 'red-green', 10) YIELD node RETURN node.w", "red-green blue;"));
    chars[900] = '-';
    chars[2000] = '\0';
    snprintf(
        text, sizeof text,
        "CREATE FULLTEXT INDEX wider FOR (n:Doc) ON EACH [n.w] OPTIONS {indexConfig: {`fulltext.tokenchars`: '%s'}}",
        chars);
    CN_CHECK(exec_text(conn, text) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* The settings that db.indexes prints create the same index: each analyzer, and each metric with and without the
 * approximate index, is created, dropped and created again from its printed settings. */
CN_TEST(u_api_engine_search_list_options)
{
    static const struct {
        const char *create;  /* up to the settings */
        const char *given;   /* the settings of the first CREATE */
        const char *printed; /* the settings in db.indexes, as Cypher */
    } cases[] = {
        {"FULLTEXT INDEX i FOR (n:D) ON EACH [n.t]", "`fulltext.tokenchars`: '-_', `fulltext.separators`: 'x'",
         "`fulltext.analyzer`: 'unicode61', `fulltext.case_sensitive`: false, `fulltext.remove_diacritics`: 1, "
         "`fulltext.separators`: 'x', `fulltext.tokenchars`: '-_'"},
        {"FULLTEXT INDEX i FOR (n:D) ON EACH [n.t]", "`fulltext.analyzer`: 'porter', `fulltext.remove_diacritics`: 2",
         "`fulltext.analyzer`: 'porter', `fulltext.case_sensitive`: false, `fulltext.remove_diacritics`: 2, "
         "`fulltext.separators`: '', `fulltext.tokenchars`: ''"},
        {"FULLTEXT INDEX i FOR (n:D) ON EACH [n.t]", "`fulltext.analyzer`: 'trigram', `fulltext.case_sensitive`: true",
         "`fulltext.analyzer`: 'trigram', `fulltext.case_sensitive`: true, `fulltext.remove_diacritics`: 0, "
         "`fulltext.separators`: '', `fulltext.tokenchars`: ''"},
        {"VECTOR INDEX i FOR (n:D) ON n.v", "`vector.dimensions`: 3",
         "`vector.approximate`: false, `vector.dimensions`: 3, `vector.similarity_function`: 'cosine'"},
        {"VECTOR INDEX i FOR (n:D) ON n.v", "`vector.dimensions`: 3, `vector.similarity_function`: 'l2'",
         "`vector.approximate`: false, `vector.dimensions`: 3, `vector.similarity_function`: 'l2'"},
        {"VECTOR INDEX i FOR (n:D) ON n.v",
         "`vector.dimensions`: 3, `vector.similarity_function`: 'euclidean', `vector.approximate`: true",
         "`vector.approximate`: true, `vector.dimensions`: 3, `vector.similarity_function`: 'l2'"},
        {"VECTOR INDEX i FOR (n:D) ON n.v",
         "`vector.dimensions`: 3, `vector.similarity_function`: 'ip', `vector.approximate`: true",
         "`vector.approximate`: true, `vector.dimensions`: 3, `vector.similarity_function`: 'ip'"},
    };
    char path[CN_TEST_PATH], text[1024];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_list_options");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char *settings[] = {cases[i].given, cases[i].printed};
        for (size_t round = 0; round < 2; round++) {
            snprintf(text, sizeof text, "CREATE %s OPTIONS {indexConfig: {%s}}", cases[i].create, settings[round]);
            CN_CHECK(exec_text(conn, text) == CN_OK);
            snprintf(text, sizeof text, "CALL db.indexes() YIELD options RETURN options = {indexConfig: {%s}}",
                     cases[i].printed);
            CN_CHECK(rows_are(conn, text, "true;"));
            CN_CHECK(exec_text(conn, "DROP INDEX i") == CN_OK);
        }
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* db.indexes: every kind with its element, names and settings. */
CN_TEST(u_api_engine_search_list)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "search_list");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE INDEX FOR (n:Doc) ON (n.a, n.b)") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX notes FOR ()-[r:R]-() ON EACH [r.t] OPTIONS {indexConfig: "
                             "{`FULLTEXT.Analyzer`: 'unicode61', `fulltext.tokenchars`: '-_', "
                             "`fulltext.remove_diacritics`: 2}}") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE VECTOR INDEX vecs FOR (n:Doc) ON n.v OPTIONS {indexConfig: "
                             "{`vector.dimensions`: 384, `vector.similarity_function`: 'IP'}}") == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE CONSTRAINT FOR (n:Doc) REQUIRE n.id IS UNIQUE") == CN_OK);
    static const char listed[] = "CALL db.indexes() YIELD name, type, entityType, labelsOrTypes, properties, options "
                                 "RETURN name, type, entityType, labelsOrTypes[0], size(properties), properties[-1], "
                                 "options.indexConfig.`fulltext.tokenchars`, "
                                 "options.indexConfig.`fulltext.remove_diacritics`, "
                                 "options.indexConfig.`vector.dimensions`, "
                                 "options.indexConfig.`vector.similarity_function`";
    static const char expected[] = "index_Doc_a_b|RANGE|NODE|Doc|2|b|null|null|null|null;"
                                   "notes|FULLTEXT|RELATIONSHIP|R|1|t|-_|2|null|null;"
                                   "vecs|VECTOR|NODE|Doc|1|v|null|null|384|ip;";
    CN_CHECK(rows_are(conn, listed, expected));
    CN_CHECK(search_reopen(path, &database, &conn) == CN_OK);
    CN_CHECK(rows_are(conn, listed, expected));
    CN_CHECK(exec_text(conn, "DROP INDEX notes") == CN_OK);
    CN_CHECK(rows_are(conn, "CALL db.indexes() YIELD name RETURN name", "index_Doc_a_b;vecs;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
