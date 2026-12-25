/* Algorithm procedures called from openCypher: refused arguments name what they refuse, a submission checks the run's
 * options, no column needs quotes, and an estimate says that a small graph fits. Jobs beside other writers: a
 * submission that rolls back leaves no pin, and jobs end DONE when every other transaction is serializable. */
#include "engine_test.h"

/* The status of running text to its end, and its error message in message. */
static cn_status run_error(cn_conn conn, const char *text, char *message, size_t cap)
{
    cn_error error;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    message[0] = 0;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error);
    if (status == CN_OK) {
        status = cn_execute(stmt, &result, &error);
        if (status == CN_OK) {
            while ((status = cn_result_next(result, &batch, &error)) == CN_OK) cn_batch_release(batch);
            if (status == CN_EOF) status = CN_OK;
            cn_result_close(result);
        }
        cn_stmt_close(stmt);
    }
    if (status != CN_OK) snprintf(message, cap, "%s", cn_error_message(&error));
    return status;
}

static bool refused(cn_conn conn, const char *text, const char *named)
{
    char message[256];
    cn_status status = run_error(conn, text, message, sizeof message);
    if (status != CN_ERR_ARGUMENT || strstr(message, named) == nullptr) {
        printf("  %s: %d %s\n", text, status, message);
        return false;
    }
    return true;
}

CN_TEST(u_api_engine_algo_columns)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "algo_columns");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:N {id: 10})<-[:R]-(:N {id: 11})<-[:R]-(:N {id: 12})") == CN_OK);
    CN_CHECK(query_i64(conn, "CALL algo.topological_sort(null) YIELD node, position WITH node, position "
                             "WHERE position = 2 RETURN node.id") == 10);
    CN_CHECK(query_i64(conn, "CALL algo.estimate('pagerank', {}) YIELD fits WITH fits WHERE fits RETURN count(*)") ==
             1);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

CN_TEST(u_api_engine_algo_refusals)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "algo_refusals");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:N {id: 0})-[:R {w: 1.5}]->(:N {id: 1})") == CN_OK);
    CN_CHECK(refused(conn, "CALL algo.pagerank(['Nope']) YIELD node RETURN count(*)", "label 'Nope'"));
    CN_CHECK(refused(conn, "CALL algo.pagerank(null, ['NOPE']) YIELD node RETURN count(*)", "type 'NOPE'"));
    CN_CHECK(refused(conn, "MATCH (s:N {id: 0}) CALL algo.sssp(null, null, [s], null, 'nope') YIELD node RETURN *",
                     "property 'nope'"));
    CN_CHECK(refused(conn, "CALL algo.wcc(null, null, null, null, null, null, 'SIDEWAYS') YIELD node RETURN *",
                     "'SIDEWAYS'"));
    // Each algorithm that takes no weight says so under its own name, also where two share their code.
    CN_CHECK(
        refused(conn, "CALL algo.leiden(null, null, null, null, 'w') YIELD node RETURN *", "leiden takes no weight"));
    CN_CHECK(
        refused(conn, "CALL algo.louvain(null, null, null, null, 'w') YIELD node RETURN *", "louvain takes no weight"));
    CN_CHECK(refused(conn, "MATCH (s:N {id: 0}) CALL algo.random_walk(null, null, [s], null, 'w') YIELD node RETURN *",
                     "random_walk takes no weight"));
    CN_CHECK(refused(conn, "CALL algo.estimate('nope', {}) YIELD fits RETURN fits", "algorithm 'nope'"));
    CN_CHECK(refused(conn, "CALL algo.submit('nope', {}) YIELD job RETURN job", "algorithm 'nope'"));
    CN_CHECK(refused(conn, "CALL algo.submit('wcc', {bogus: 1}) YIELD job RETURN job", "argument 'bogus'"));
    CN_CHECK(refused(conn, "CALL algo.submit('wcc', {}, {output: 'WHAT'}) YIELD job RETURN job", "'WHAT'"));
    CN_CHECK(refused(conn, "CALL algo.status(999) YIELD state RETURN state", "no job 999"));
    CN_CHECK(refused(conn, "CALL algo.output(999) YIELD major, minor, row RETURN row", "no job 999"));
    CN_CHECK(refused(conn, "CALL algo.cancel(999)", "no job 999"));
    CN_CHECK(refused(conn, "CALL algo.ack(999, [0, 0])", "no job 999"));
    // The run's own checks refuse a submission, so no job is left running with arguments it cannot take.
    CN_CHECK(refused(conn, "CALL algo.submit('pagerank', {options: {max_iter: 3}}) YIELD job RETURN job",
                     "option 'max_iter'"));
    CN_CHECK(refused(conn, "CALL algo.submit('sssp', {}) YIELD job RETURN job", "source"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

static uint64_t durable_pins(cn_db database)
{
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    return cn_memory_stats(database, &stats) == CN_OK ? stats.durable_pins : UINT64_MAX;
}

static bool job_is(cn_conn conn, int64_t job, const char *state)
{
    char text[160];
    snprintf(text, sizeof text, "CALL algo.status(%lld) YIELD state WITH state WHERE state = '%s' RETURN count(*)",
             (long long)job, state);
    return query_i64(conn, text) == 1;
}

/* Commits of another connection until the n jobs are DONE and no pin is left. */
static bool jobs_done(cn_db database, cn_conn writer, const int64_t *jobs, uint32_t n)
{
    for (uint32_t tries = 0; tries < 100000; tries++) {
        if (exec_text(writer, "CREATE (:W)") != CN_OK) return false;
        uint32_t done = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (job_is(writer, jobs[i], "FAILED")) return false;
            done += job_is(writer, jobs[i], "DONE");
        }
        if (done == n && durable_pins(database) == 0) return true;
    }
    return false;
}

/* More failed submissions than there are pins, each followed by a commit that may reuse its transaction. */
CN_TEST(u_api_engine_algo_submit_rolled_back)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "algo_rolled_back");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:N {id: 0})-[:R]->(:N {id: 1})") == CN_OK);
    for (uint32_t i = 0; i < 6; i++) {
        CN_CHECK(refused(conn, "CALL algo.submit('wcc', {}) YIELD job RETURN 1 / (job - job)", "division by zero"));
        CN_CHECK(exec_text(conn, "CREATE (:W)") == CN_OK && durable_pins(database) == 0);
        if (i != 3) continue;
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
        CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
        CN_CHECK(durable_pins(database) == 0);
    }
    const int64_t job = query_i64(conn, "CALL algo.submit('wcc', {}) YIELD job RETURN job");
    CN_CHECK(job > 0 && jobs_done(database, conn, &job, 1));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

CN_TEST(u_api_engine_algo_jobs_serializable)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn, writer;
    scratch_path(path, sizeof path, "algo_serializable");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS | CN_OPEN_REQUIRE_SERIALIZABLE,
                               .struct_size = sizeof options,
                               .memory_limit = 256ull << 20,
                               .threads = 2};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK && cn_connect(database, &writer, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:W)") == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 20000) AS i CREATE (:N {id: i})-[:R]->(:N {id: -i})") == CN_OK);
    int64_t jobs[2];
    for (uint32_t i = 0; i < 2; i++) {
        jobs[i] = query_i64(conn, "CALL algo.submit('pagerank', {}) YIELD job RETURN job");
        CN_CHECK(jobs[i] > 0);
    }
    CN_CHECK(jobs_done(database, writer, jobs, 2));
    // A drop runs in the job's own transactions too.
    for (uint32_t i = 0; i < 2; i++) {
        char text[64];
        snprintf(text, sizeof text, "CALL algo.drop(%lld)", (long long)jobs[i]);
        CN_CHECK(exec_text(conn, text) == CN_OK);
    }
    CN_CHECK(cn_disconnect(writer) == CN_OK && cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(path) != 0);
}
