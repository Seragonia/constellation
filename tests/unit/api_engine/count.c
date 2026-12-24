/* Counted Scan on the real engine: a node count read from the store's statistics must equal what a scan counts, at
 * every view. sum(1) always scans, so it is the reference, and count(*) and count(n) must agree with it. Files live
 * under out/api_scratch and are deleted. */
#include "engine_test.h"

/* The integer in the first cell of the statement. A null gives 0, and any failure gives -1. */
static int64_t one_int(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    int64_t out = -1;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return -1;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        if (cn_result_next(result, &batch, nullptr) == CN_OK) {
            if (cn_batch_value(batch, 0, 0, &value) == CN_OK)
                out = value.type == CN_TYPE_INT64 ? value.u.i64 : value.type == CN_TYPE_NULL ? 0 : -1;
            cn_batch_release(batch);
        }
        while (cn_result_next(result, &batch, nullptr) == CN_OK) cn_batch_release(batch);
        if (cn_result_close(result) != CN_OK) out = -1;
    }
    if (cn_stmt_close(stmt) != CN_OK) out = -1;
    return out;
}

static bool count_is(cn_conn conn, const char *text, int64_t want)
{
    int64_t got = one_int(conn, text);
    if (got == want) return true;
    printf("  %s\n  got %lld, want %lld\n", text, (long long)got, (long long)want);
    return false;
}

/* count(*), sum(1) and count(n) over the nodes of label, or over every node when label is nullptr, give one number. */
static bool counts_agree(cn_conn conn, const char *label)
{
    static const char *const forms[] = {"count(*)", "sum(1)", "count(n)"};
    const char *colon = label == nullptr ? "" : ":";
    const char *name = label == nullptr ? "" : label;
    char text[128];
    int64_t counts[3];
    for (uint32_t i = 0; i < 3; i++) {
        snprintf(text, sizeof text, "MATCH (n%s%s) RETURN %s", colon, name, forms[i]);
        counts[i] = one_int(conn, text);
        if (counts[i] < 0) {
            printf("  %s failed\n", text);
            return false;
        }
    }
    if (counts[0] == counts[1] && counts[1] == counts[2]) return true;
    printf("  label %s: count(*) %lld, sum(1) %lld, count(n) %lld\n", label == nullptr ? "(none)" : label,
           (long long)counts[0], (long long)counts[1], (long long)counts[2]);
    return false;
}

static bool all_agree(cn_conn conn)
{
    bool p = counts_agree(conn, "P");
    bool q = counts_agree(conn, "Q");
    bool every = counts_agree(conn, nullptr);
    return p && q && every;
}

/* The absolute counts of P, of Q and of every node. */
static bool numbers_are(cn_conn conn, int64_t p, int64_t q, int64_t every)
{
    bool p_ok = count_is(conn, "MATCH (n:P) RETURN count(*)", p);
    bool q_ok = count_is(conn, "MATCH (n:Q) RETURN count(*)", q);
    bool every_ok = count_is(conn, "MATCH (n) RETURN count(*)", every);
    return p_ok && q_ok && every_ok;
}

/* Creates 50 P nodes and deletes the 10 Q-only nodes with v <= 10. */
static bool churn(cn_conn conn)
{
    return exec_text(conn, "UNWIND range(1, 50) AS i CREATE (:P {v: 1000 + i})") == CN_OK &&
           exec_text(conn, "MATCH (n:Q) WHERE n.v <= 10 DELETE n") == CN_OK;
}

/* Counted Scan: the counts of a label's nodes, and of every node, match a scan through creates, deletes, label changes,
 * an open transaction with its own changes, a rollback, a second connection and a reopen. */
CN_TEST(u_api_engine_count_scan)
{
    cn_db database;
    cn_conn a, b;
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "count_scan");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &a, nullptr) == CN_OK && cn_connect(database, &b, nullptr) == CN_OK);

    // An empty database.
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 0, 0, 0));

    CN_CHECK(exec_text(a, "UNWIND range(1, 500) AS i CREATE (:P {v: i})") == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 500, 0, 500));
    CN_CHECK(exec_text(a, "UNWIND range(1, 300) AS i CREATE (:Q {v: i})") == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 500, 300, 800));
    CN_CHECK(exec_text(a, "UNWIND range(1, 200) AS i CREATE (:P:Q {v: i})") == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 700, 500, 1000));

    // Deletes the P-only and P:Q nodes with v <= 100: 200 nodes, 100 of them Q.
    CN_CHECK(exec_text(a, "MATCH (n:P) WHERE n.v <= 100 DELETE n") == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 500, 400, 800));

    // 50 Q-only nodes with v > 250 gain P, and 50 P-only nodes with v > 450 lose it.
    CN_CHECK(exec_text(a, "MATCH (n:Q) WHERE n.v > 250 SET n:P") == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 550, 400, 800));
    CN_CHECK(exec_text(a, "MATCH (n:P) WHERE n.v > 450 REMOVE n:P") == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 500, 400, 800));

    // An open transaction with its own changes: it sees them, but the other connection does not.
    CN_CHECK(cn_begin(a, 0, nullptr) == CN_OK);
    CN_CHECK(churn(a));
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 550, 390, 840));
    CN_CHECK(all_agree(b));
    CN_CHECK(numbers_are(b, 500, 400, 800));

    // A rollback brings the numbers back. The same changes, once committed, are seen by both connections.
    CN_CHECK(cn_rollback(a) == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 500, 400, 800));
    CN_CHECK(all_agree(b));
    CN_CHECK(numbers_are(b, 500, 400, 800));
    CN_CHECK(cn_begin(a, 0, nullptr) == CN_OK);
    CN_CHECK(churn(a));
    CN_CHECK(cn_commit(a, nullptr, nullptr) == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 550, 390, 840));
    CN_CHECK(all_agree(b));
    CN_CHECK(numbers_are(b, 550, 390, 840));

    // A reopen keeps the committed numbers.
    CN_CHECK(cn_disconnect(a) == CN_OK && cn_disconnect(b) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &a, nullptr) == CN_OK);
    CN_CHECK(all_agree(a));
    CN_CHECK(numbers_are(a, 550, 390, 840));
    CN_CHECK(cn_disconnect(a) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
