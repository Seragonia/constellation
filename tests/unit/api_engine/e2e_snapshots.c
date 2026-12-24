/* Snapshot and conflict rules across connections of one database. A read transaction sees a whole write or none of it,
 * and keeps its snapshot while another connection commits. When two writers write one node from the same snapshot, the
 * second to write gets CN_ERR_CONFLICT. */
#include "engine_test.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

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

enum : uint32_t { READERS = 4, WRITER_TXNS = 200, SEED_ROWS = 1000 };

struct e2e_shared {
    _Atomic uint32_t writer_done;
    _Atomic uint32_t failures;
};

struct e2e_thread {
    struct e2e_shared *shared;
    cn_conn conn;
    cn_error err;
    uint32_t id;
    uint32_t loops;
    int64_t last;
};

/* The min, max and count of a.v over every A node, read in the transaction that the caller has open. */
static bool read_span(struct e2e_thread *t, int64_t span[3])
{
    static const char text[] = "MATCH (a:A) RETURN min(a.v), max(a.v), count(*)";
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    uint32_t rows = 0;
    bool typed = true;
    cn_status status = cn_prepare(t->conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &t->err);
    if (status == CN_OK) status = cn_execute(stmt, &result, &t->err);
    if (status != CN_OK) {
        printf("  reader %u: %s\n  status %u %s\n", t->id, text, status, cn_error_message(&t->err));
        return false;
    }
    while ((status = cn_result_next(result, &batch, &t->err)) == CN_OK) {
        uint32_t n = 0;
        cn_batch_rows(batch, &n);
        for (uint32_t row = 0; row < n; row++) {
            rows++;
            for (uint32_t col = 0; col < 3; col++) {
                cn_value cell;
                if (cn_batch_value(batch, col, row, &cell) == CN_OK && cell.type == CN_TYPE_INT64)
                    span[col] = cell.u.i64;
                else
                    typed = false;
            }
        }
        cn_batch_release(batch);
    }
    if (status == CN_EOF) status = CN_OK;
    if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    if (status != CN_OK) {
        printf("  reader %u: %s\n  status %u %s\n", t->id, text, status, cn_error_message(&t->err));
        return false;
    }
    return typed && rows == 1;
}

/* Each transaction sets every A node to its number, one commit at a time. */
static int e2e_writer(void *arg)
{
    struct e2e_thread *t = arg;
    cn_commit_info info = {.struct_size = sizeof info};
    for (uint32_t k = 1; k <= WRITER_TXNS; k++) {
        char text[64];
        snprintf(text, sizeof text, "MATCH (a:A) SET a.v = %u", k);
        cn_status status = cn_begin(t->conn, 0, &t->err);
        if (status == CN_OK) status = exec_text(t->conn, text);
        if (status == CN_OK) status = cn_commit(t->conn, &info, &t->err);
        if (status != CN_OK) {
            printf("  writer txn %u: %s\n  status %u %s\n", k, text, status, cn_error_message(&t->err));
            atomic_fetch_add(&t->shared->failures, 1);
            break;
        }
    }
    atomic_store(&t->shared->writer_done, 1);
    return 0;
}

/* Reads in a read-only transaction until the writer is done; every read is one whole value, never older than the
 * previous one of this reader. */
static int e2e_reader(void *arg)
{
    struct e2e_thread *t = arg;
    int64_t span[3] = {0, 0, 0};
    do {
        const bool began = cn_begin(t->conn, CN_TXN_READ_ONLY, &t->err) == CN_OK;
        const bool was_read = began && read_span(t, span);
        const bool ended = cn_rollback(t->conn) == CN_OK;
        if (!was_read || !ended || span[0] != span[1] || span[2] != SEED_ROWS || span[0] < t->last) {
            printf("  reader %u: began %d, read %d, ended %d, min %lld, max %lld, count %lld, previous %lld\n", t->id,
                   began, was_read, ended, (long long)span[0], (long long)span[1], (long long)span[2],
                   (long long)t->last);
            atomic_fetch_add(&t->shared->failures, 1);
            return 0;
        }
        t->last = span[0];
        t->loops++;
    } while (atomic_load(&t->shared->writer_done) == 0);
    return 0;
}

/* A reader never sees half of a write transaction, and never sees a value older than one it already read. */
CN_TEST(u_api_e2e_readers_one_writer)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn writer_conn;
    CN_CHECK(open_at("e2e_readers", READERS, 256ull << 20, path, &database, &writer_conn));
    CN_CHECK(gives(writer_conn, "UNWIND range(1, 1000) AS i CREATE (:A {i: i, v: 0})", ""));

    static struct e2e_shared shared;
    static struct e2e_thread threads[READERS + 1];
    static cn_test_thread *handles[READERS + 1];
    for (uint32_t i = 0; i <= READERS; i++) threads[i].shared = &shared;
    threads[0].conn = writer_conn;
    threads[0].id = 0;
    for (uint32_t i = 1; i <= READERS; i++) {
        threads[i].id = i;
        CN_CHECK(cn_connect(database, &threads[i].conn, nullptr) == CN_OK);
    }

    handles[0] = cn_test_thread_start(e2e_writer, &threads[0]);
    CN_CHECK(handles[0] != nullptr);
    for (uint32_t i = 1; i <= READERS; i++) {
        handles[i] = cn_test_thread_start(e2e_reader, &threads[i]);
        CN_CHECK(handles[i] != nullptr);
    }
    for (uint32_t i = 0; i <= READERS; i++) CN_CHECK(cn_test_thread_wait(handles[i], UINT32_MAX, nullptr));

    CN_CHECK(atomic_load(&shared.failures) == 0);
    for (uint32_t i = 1; i <= READERS; i++) {
        CN_CHECK(threads[i].loops >= 1);
        CN_CHECK(cn_disconnect(threads[i].conn) == CN_OK);
    }
    CN_CHECK(gives(writer_conn, "MATCH (a:A) RETURN min(a.v), max(a.v), count(*)", "200,200,1000;"));
    CN_CHECK(close_at(path, database, writer_conn));
}

/* A read transaction keeps its snapshot: a commit by another connection, and a node that it creates, stay out of it
 * until it ends. */
CN_TEST(u_api_e2e_snapshot_repeatable)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn reader, writer;
    CN_CHECK(open_at("e2e_snapshot", 2, 256ull << 20, path, &database, &reader));
    CN_CHECK(cn_connect(database, &writer, nullptr) == CN_OK);
    CN_CHECK(gives(reader, "UNWIND range(1, 1000) AS i CREATE (:A {i: i, v: 0})", ""));

    CN_CHECK(cn_begin(reader, CN_TXN_READ_ONLY, &error) == CN_OK);
    CN_CHECK(gives(reader, "MATCH (a:A) RETURN sum(a.v)", "0;"));
    CN_CHECK(gives(writer, "MATCH (a:A) SET a.v = a.v + 1", ""));
    CN_CHECK(gives(reader, "MATCH (a:A) RETURN sum(a.v)", "0;"));
    CN_CHECK(gives(reader, "MATCH (b:B) RETURN count(*)", "0;"));
    CN_CHECK(gives(writer, "CREATE (:B {k: 1})", ""));
    CN_CHECK(gives(reader, "MATCH (b:B) RETURN count(*)", "0;"));
    CN_CHECK(cn_rollback(reader) == CN_OK);

    CN_CHECK(gives(reader, "MATCH (a:A) RETURN sum(a.v)", "1000;"));
    CN_CHECK(gives(reader, "MATCH (b:B) RETURN count(*)", "1;"));
    CN_CHECK(cn_disconnect(writer) == CN_OK);
    CN_CHECK(close_at(path, database, reader));
}

/* cn_memory_stats gives the age of the oldest reader and the bytes it keeps allocated, and the age of the oldest
 * writer. */
CN_TEST(u_api_e2e_long_reader_reported)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn reader, writer;
    CN_CHECK(open_at("e2e_long_reader", 2, 256ull << 20, path, &database, &reader));
    CN_CHECK(cn_connect(database, &writer, nullptr) == CN_OK);
    CN_CHECK(gives(writer, "UNWIND range(1, 1000) AS i CREATE (:A {i: i, v: 0})", ""));
    struct cn_memory_stats s = {.struct_size = sizeof s};
    CN_CHECK(cn_memory_stats(database, &s) == CN_OK);
    CN_CHECK(s.oldest_view_age_ms == 0 && s.oldest_view_held_bytes == 0 && s.oldest_txn_age_ms == 0);

    CN_CHECK(cn_begin(reader, CN_TXN_READ_ONLY, &error) == CN_OK);
    CN_CHECK(gives(reader, "MATCH (a:A) RETURN sum(a.v)", "0;"));
    cn_test_sleep(30);
    // Pages are freed once checkpoints move the page epoch past the reader's view: about 1 MB of log a round.
    uint32_t rounds = 0;
    do {
        CN_CHECK(gives(writer,
                       "MATCH (a:A) SET a.v = a.v + 1, "
                       "a.p = reduce(s = '', x IN range(1, 100) | s + toString(x % 10) + 'bcdefghij')",
                       ""));
        CN_CHECK(cn_memory_stats(database, &s) == CN_OK);
    } while (++rounds < 200 && s.oldest_view_held_bytes == 0);
    CN_CHECK(cn_begin(writer, 0, &error) == CN_OK);
    cn_test_sleep(20);
    CN_CHECK(cn_memory_stats(database, &s) == CN_OK);
    if (s.oldest_view_age_ms < 30 || s.oldest_view_held_bytes == 0 || s.oldest_txn_age_ms < 20)
        printf("  %u rounds: view age %llu ms, held %llu bytes, txn age %llu ms\n", rounds,
               (unsigned long long)s.oldest_view_age_ms, (unsigned long long)s.oldest_view_held_bytes,
               (unsigned long long)s.oldest_txn_age_ms);
    CN_CHECK(s.oldest_view_age_ms >= 30 && s.oldest_view_held_bytes > 0 && s.oldest_txn_age_ms >= 20);

    CN_CHECK(cn_rollback(reader) == CN_OK && cn_rollback(writer) == CN_OK);
    // The drain reads through a view of its own while it runs.
    CN_CHECK(maint_ended(database) && cn_memory_stats(database, &s) == CN_OK);
    CN_CHECK(s.oldest_view_age_ms == 0 && s.oldest_view_held_bytes == 0 && s.oldest_txn_age_ms == 0);
    char sum[32];
    snprintf(sum, sizeof sum, "%u;", rounds * 1000);
    CN_CHECK(gives(reader, "MATCH (a:A) RETURN sum(a.v)", sum));
    CN_CHECK(cn_disconnect(writer) == CN_OK);
    CN_CHECK(close_at(path, database, reader));
}

/* When two transactions write one node from the same snapshot, the second to write gets CN_ERR_CONFLICT, at its write
 * or at its commit, and the first one's value stays. */
CN_TEST(u_api_e2e_write_conflict)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn first, second;
    CN_CHECK(open_at("e2e_conflict", 2, 256ull << 20, path, &database, &first));
    CN_CHECK(cn_connect(database, &second, nullptr) == CN_OK);
    CN_CHECK(gives(first, "UNWIND range(1, 1000) AS i CREATE (:A {i: i, v: 0})", ""));

    CN_CHECK(cn_begin(first, 0, &error) == CN_OK);
    CN_CHECK(cn_begin(second, 0, &error) == CN_OK);
    CN_CHECK(exec_text(first, "MATCH (a:A {i: 1}) SET a.v = 11") == CN_OK);
    cn_commit_info info = {.struct_size = sizeof info};
    CN_CHECK(cn_commit(first, &info, &error) == CN_OK);

    const cn_status second_write = exec_text(second, "MATCH (a:A {i: 1}) SET a.v = 22");
    cn_status second_outcome = second_write;
    if (second_write == CN_OK) second_outcome = cn_commit(second, &info, &error);
    if (second_outcome != CN_ERR_CONFLICT)
        printf("  second transaction: write status %u, then status %u %s\n", second_write, second_outcome,
               second_write == CN_OK ? cn_error_message(&error) : "");
    CN_CHECK(second_outcome == CN_ERR_CONFLICT);
    if (second_write != CN_OK) CN_CHECK(cn_rollback(second) == CN_OK);

    CN_CHECK(gives(first, "MATCH (a:A {i: 1}) RETURN a.v", "11;"));
    CN_CHECK(cn_disconnect(second) == CN_OK);
    CN_CHECK(close_at(path, database, first));
}

/* Two transactions from one snapshot each read a predicate and write what only its old answer allows; begin_flags
 * holds the isolation the caller asks for. The second to commit fails with CN_ERR_SERIALIZATION and rolls back. */
static void write_skew(cn_conn first, cn_conn second, uint32_t begin_flags, int *failed)
{
    cn_commit_info info = {.struct_size = sizeof info};
    // Both of two people on call, and each goes off call.
    CN_CHECK(gives(first, "CREATE (:P {id: 1, onCall: true}), (:P {id: 2, onCall: true})", ""));
    CN_CHECK(cn_begin(first, begin_flags, &error) == CN_OK && cn_begin(second, begin_flags, &error) == CN_OK);
    CN_CHECK(gives(first, "MATCH (p:P {onCall: true}) RETURN count(*)", "2;"));
    CN_CHECK(gives(second, "MATCH (p:P {onCall: true}) RETURN count(*)", "2;"));
    CN_CHECK(exec_text(first, "MATCH (p:P {id: 1}) SET p.onCall = false") == CN_OK);
    CN_CHECK(exec_text(second, "MATCH (p:P {id: 2}) SET p.onCall = false") == CN_OK);
    CN_CHECK(cn_commit(first, &info, &error) == CN_OK);
    CN_CHECK(cn_commit(second, &info, &error) == CN_ERR_SERIALIZATION);
    CN_CHECK(gives(second, "MATCH (p:P {onCall: true}) RETURN count(*)", "1;"));
    // An empty answer: each finds no Ghost and creates one.
    CN_CHECK(cn_begin(first, begin_flags, &error) == CN_OK && cn_begin(second, begin_flags, &error) == CN_OK);
    CN_CHECK(gives(first, "MATCH (g:Ghost) RETURN count(*)", "0;"));
    CN_CHECK(gives(second, "MATCH (g:Ghost) RETURN count(*)", "0;"));
    CN_CHECK(exec_text(first, "CREATE (:Ghost)") == CN_OK && exec_text(second, "CREATE (:Ghost)") == CN_OK);
    CN_CHECK(cn_commit(second, &info, &error) == CN_OK);
    CN_CHECK(cn_commit(first, &info, &error) == CN_ERR_SERIALIZATION);
    CN_CHECK(gives(first, "MATCH (g:Ghost) RETURN count(*)", "1;"));
}

/* first asks and writes node 4, second runs change and commits, then first commits with outcome. No two writes meet, so
 * only what first read can fail it. */
static void read_then_change(cn_conn first, cn_conn second, uint32_t begin_flags, const char *question,
                             const char *answer, const char *change, cn_status outcome, int *failed)
{
    cn_commit_info info = {.struct_size = sizeof info};
    CN_CHECK(cn_begin(first, begin_flags, &error) == CN_OK && cn_begin(second, begin_flags, &error) == CN_OK);
    CN_CHECK(gives(first, question, answer));
    CN_CHECK(exec_text(first, "MATCH (n:N {i: 4}) SET n.w = n.w + 1") == CN_OK);
    CN_CHECK(exec_text(second, change) == CN_OK);
    CN_CHECK(cn_commit(second, &info, &error) == CN_OK);
    const cn_status status = cn_commit(first, &info, &error);
    if (status != outcome) printf("  %s against %s: status %u\n", question, change, status);
    CN_CHECK(status == outcome);
}

/* Phantoms: rows that match only after the question was asked. Then writers that read nothing the other wrote. */
static void phantoms(cn_conn first, cn_conn second, uint32_t begin_flags, int *failed)
{
    CN_CHECK(gives(first, "UNWIND range(1, 4) AS i CREATE (:N {i: i, k: i, w: 0})", ""));
    CN_CHECK(gives(first, "MATCH (a:N {i: 1}), (b:N {i: 2}) CREATE (a)-[:R]->(b)", ""));
    CN_CHECK(gives(first, "CREATE (:M {z: 1})", ""));
    static const char range[] = "MATCH (n:N) WHERE n.k > 100 RETURN count(*)";
    read_then_change(first, second, begin_flags, range, "0;", "CREATE (:N {i: 5, k: 200, w: 0})", CN_ERR_SERIALIZATION,
                     failed);
    read_then_change(first, second, begin_flags, range, "1;", "MATCH (n:N {i: 3}) SET n.k = 300", CN_ERR_SERIALIZATION,
                     failed);
    static const char expand[] = "MATCH (:N {i: 1})-[:R]->(b) RETURN count(b)";
    read_then_change(first, second, begin_flags, expand, "1;", "MATCH (a:N {i: 1}), (b:N {i: 3}) CREATE (a)-[:R]->(b)",
                     CN_ERR_SERIALIZATION, failed);
    read_then_change(first, second, begin_flags, expand, "2;", "MATCH (:N {i: 1})-[r:R]->(:N {i: 2}) DELETE r",
                     CN_ERR_SERIALIZATION, failed);
    read_then_change(first, second, begin_flags, range, "2;", "MATCH (m:M) SET m.z = m.z + 1", CN_OK, failed);
    read_then_change(first, second, begin_flags, expand, "1;", "CREATE (:M {z: 2})", CN_OK, failed);
    CN_CHECK(gives(first, "MATCH (n:N {i: 4}) RETURN n.w", "2;") && gives(first, "MATCH (m:M) RETURN sum(m.z)", "4;"));
}

/* Two serializable writers of different nodes: both commit, though the second to commit began first. */
static void disjoint_writers(cn_conn first, cn_conn second, uint32_t begin_flags, int *failed)
{
    cn_commit_info info = {.struct_size = sizeof info};
    CN_CHECK(gives(first, "CREATE (:X {v: 0}), (:Y {v: 0, u: 0})", ""));
    CN_CHECK(cn_begin(first, begin_flags, &error) == CN_OK && cn_begin(second, begin_flags, &error) == CN_OK);
    CN_CHECK(exec_text(first, "MATCH (x:X) SET x.v = 1") == CN_OK);
    CN_CHECK(exec_text(second, "MATCH (y:Y) SET y.u = 1") == CN_OK);
    CN_CHECK(cn_commit(second, &info, &error) == CN_OK);
    CN_CHECK(cn_commit(first, &info, &error) == CN_OK);
    CN_CHECK(gives(first, "MATCH (x:X), (y:Y) RETURN x.v, y.u", "1,1;"));
}

CN_TEST(u_api_e2e_write_skew)
{
    for (uint32_t required = 0; required < 2 && *failed == 0; required++) {
        char path[CN_TEST_PATH];
        scratch_path(path, sizeof path, required ? "e2e_skew_required" : "e2e_skew");
        cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS | (required ? CN_OPEN_REQUIRE_SERIALIZABLE : 0),
                                   .struct_size = sizeof options,
                                   .memory_limit = 256ull << 20,
                                   .threads = 2};
        cn_db database;
        cn_conn first, second;
        CN_CHECK(cn_open(path, strlen(path), &options, &database, &error) == CN_OK);
        CN_CHECK(cn_connect(database, &first, nullptr) == CN_OK && cn_connect(database, &second, nullptr) == CN_OK);
        write_skew(first, second, required ? 0 : CN_TXN_SERIALIZABLE, failed);
        phantoms(first, second, required ? 0 : CN_TXN_SERIALIZABLE, failed);
        disjoint_writers(first, second, required ? 0 : CN_TXN_SERIALIZABLE, failed);
        CN_CHECK(*failed == 0 && cn_disconnect(second) == CN_OK && close_at(path, database, first));
    }
}
