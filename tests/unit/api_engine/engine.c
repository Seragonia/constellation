/* The public API over the real engine and real files: statements through cn_execute, values through batches and
 * readers, commits, rollbacks, and recovery after a reopen. Files live under out/api_scratch and are deleted. */
#include "ckpt_internal.h"
#include "cn_test.h"
#include "constellation.h"
#include "fmt.h"
#include "os_internal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

enum : uint32_t { TEXT_MAX = 1u << 13, ROWS_MAX = 128 };

static char db_path[CN_TEST_PATH];
static cn_error last_error;

/* A test that failed half way leaves its handles open. The runtime keeps the options of the first database, so the next
 * test's open would fail on a mismatch. Every handle is therefore closed after a failure. */
void api_test_close_all(void);

[[gnu::constructor]] static void engine_tests_isolated(void)
{
    cn_test_after_failure(api_test_close_all);
}

/* A fresh database path for this process. No file of that name is left from an earlier run. */
static const char *scratch_path(const char *name)
{
    cn_test_mkdir(CN_SCRATCH_DIR);
    snprintf(db_path, sizeof db_path, "%s/%s_%lu.cndb", CN_SCRATCH_DIR, name, cn_test_pid());
    cn_test_remove(db_path);
    return db_path;
}

static cn_status db_open(const char *path, uint32_t flags, cn_db *out)
{
    cn_open_options options = {.struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .flags = flags | CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .memory_limit = 64ull << 20,
                               .threads = 2};
    cn_status status = cn_open(path, path == nullptr ? 0 : strlen(path), &options, out, &last_error);
    if (status != CN_OK) printf("  open: %u %s\n", status, cn_error_message(&last_error));
    return status;
}

struct text {
    char bytes[TEXT_MAX];
    size_t len;
};

static void put(struct text *out, const char *bytes, size_t n)
{
    if (n > sizeof out->bytes - 1 - out->len) n = sizeof out->bytes - 1 - out->len;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    out->bytes[out->len] = 0;
}

static void put_scalar(struct text *out, const cn_value *value)
{
    char buf[512];
    uint32_t n = 0;
    uint8_t done = 0;
    if (value->type == CN_TYPE_NULL) {
        put(out, "-", 1);
    } else if (value->type == CN_TYPE_BOOL) {
        put(out, value->u.boolean ? "t" : "f", 1);
    } else if (value->type == CN_TYPE_STRING) {
        put(out, (const char *)value->u.bytes.ptr, value->u.bytes.len);
    } else if (value->type == CN_TYPE_NODE) {
        put(out, "(node)", 6);
    } else if (value->type == CN_TYPE_RELATIONSHIP) {
        put(out, "[rel]", 5);
    } else if (cn_value_text(value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) == CN_OK && done) {
        put(out, buf, n);
    } else {
        put(out, "?", 1);
    }
}

/* The content of a large string through its lob: the lob of the cell or, with reader, of the item on which the reader
 * stands. */
static bool lob_text(struct text *out, cn_lob lob)
{
    char buf[512];
    uint32_t n = 0;
    bool ok = true;
    for (uint64_t at = 0; (ok = cn_lob_read(lob, at, buf, sizeof buf, &n, nullptr) == CN_OK) && n != 0; at += n)
        put(out, buf, n);
    return cn_lob_close(lob) == CN_OK && ok;
}

/* A scalar or map key on which the reader stands. A large one is read through its lob. */
static bool put_item(struct text *out, cn_value_reader reader, const cn_value *scalar)
{
    cn_lob lob;
    if ((scalar->flags & CN_VALUE_LARGE) == 0) {
        put_scalar(out, scalar);
        return true;
    }
    return cn_value_reader_lob(reader, &lob) == CN_OK && lob_text(out, lob);
}

/* A list as [a,b], a map as {k:a}, a path as <(node),[rel],(node)>. */
static bool put_container(struct text *out, cn_batch batch, uint32_t col, uint32_t row)
{
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_value scalar;
    bool first[64] = {true};
    uint32_t depth = 0;
    if (cn_value_reader_open(batch, col, row, &reader, nullptr) != CN_OK) return false;
    while (cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event != CN_VE_END) {
        bool closes = event == CN_VE_LIST_END || event == CN_VE_MAP_END || event == CN_VE_PATH_END;
        bool opens = event == CN_VE_LIST_BEGIN || event == CN_VE_MAP_BEGIN || event == CN_VE_PATH_BEGIN;
        if (closes) {
            put(out, event == CN_VE_LIST_END ? "]" : event == CN_VE_MAP_END ? "}" : ">", 1);
            depth--;
            continue;
        }
        if (event == CN_VE_MAP_KEY || !first[depth]) {
            if (!first[depth] && (event == CN_VE_MAP_KEY || out->bytes[out->len - 1] != ':')) put(out, ",", 1);
        }
        first[depth] = false;
        if (opens) {
            put(out, event == CN_VE_LIST_BEGIN ? "[" : event == CN_VE_MAP_BEGIN ? "{" : "<", 1);
            if (++depth == 64) return false;
            first[depth] = true;
        } else if (event == CN_VE_MAP_KEY) {
            if (!put_item(out, reader, &scalar)) return false;
            put(out, ":", 1);
        } else if (!put_item(out, reader, &scalar)) {
            return false;
        }
    }
    return cn_value_reader_close(reader) == CN_OK && event == CN_VE_END;
}

static int row_cmp(const void *lhs, const void *rhs)
{
    return strcmp(*(const char *const *)lhs, *(const char *const *)rhs);
}

/* Sorts the rows, each ending in ';'. */
static void rows_sort(struct text *text)
{
    static struct text sorted;
    char *row[ROWS_MAX] = {nullptr};
    uint32_t n = 0;
    sorted.len = 0;
    sorted.bytes[0] = 0;
    for (char *start = text->bytes, *end = strchr(start, ';'); end != nullptr && n < ROWS_MAX;
         end = strchr(start, ';')) {
        *end = 0;
        row[n++] = start;
        start = end + 1;
    }
    qsort((void *)row, n, sizeof row[0], row_cmp);
    for (uint32_t i = 0; i < n; i++) {
        put(&sorted, row[i], strlen(row[i]));
        put(&sorted, ";", 1);
    }
    *text = sorted;
}

/* The content of a large string, which the batch gives only through cn_lob. */
static bool put_large(struct text *out, cn_batch batch, uint32_t col, uint32_t row)
{
    cn_lob lob;
    return cn_lob_open(batch, col, row, &lob, nullptr) == CN_OK && lob_text(out, lob);
}

/* Every row of an open result as text: cells joined by ',', rows ended by ';'. */
static cn_status result_text(cn_result result, struct text *out)
{
    cn_batch batch;
    cn_status status = CN_OK;
    uint32_t n_cols = 0;
    out->len = 0;
    out->bytes[0] = 0;
    if (cn_result_column_count(result, &n_cols) != CN_OK) return CN_ERR_INTERNAL;
    while ((status = cn_result_next(result, &batch, &last_error)) == CN_OK) {
        uint32_t rows = 0;
        if (cn_batch_rows(batch, &rows) != CN_OK) return CN_ERR_INTERNAL;
        for (uint32_t row = 0; row < rows; row++)
            for (uint32_t col = 0; col < n_cols; col++) {
                cn_value value;
                if (cn_batch_value(batch, col, row, &value) != CN_OK) return CN_ERR_INTERNAL;
                bool container = value.type == CN_TYPE_LIST || value.type == CN_TYPE_MAP || value.type == CN_TYPE_PATH;
                bool large = value.type == CN_TYPE_STRING && (value.flags & CN_VALUE_LARGE) != 0;
                if (container && !put_container(out, batch, col, row)) return CN_ERR_INTERNAL;
                if (large && !put_large(out, batch, col, row)) return CN_ERR_INTERNAL;
                if (!container && !large) put_scalar(out, &value);
                put(out, col + 1 == n_cols ? ";" : ",", 1);
            }
        if (cn_batch_release(batch) != CN_OK) return CN_ERR_INTERNAL;
    }
    return status == CN_EOF ? CN_OK : status;
}

static struct text got;
static uint32_t run_lang = CN_LANG_OPENCYPHER; // the language run prepares in

/* Runs one statement and collects its rows in got. Returns the status of the first call that failed. */
static cn_status run(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    got.len = 0;
    got.bytes[0] = 0;
    cn_status status = cn_prepare(conn, run_lang, text, strlen(text), 0, &stmt, &last_error);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, &last_error);
    if (status == CN_OK) {
        status = result_text(result, &got);
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The statement gives exactly these rows, in any order unless ordered is set. */
static bool gives(cn_conn conn, const char *text, const char *rows, bool ordered)
{
    cn_status status = run(conn, text);
    if (status == CN_OK && !ordered) rows_sort(&got);
    if (status == CN_OK && strcmp(got.bytes, rows) == 0) return true;
    printf("  %s\n  status %u (detail %u, phase %u) %s\n  rows %s\n  want %s\n", text, status,
           cn_error_detail(&last_error), cn_error_phase(&last_error), cn_error_message(&last_error), got.bytes, rows);
    return false;
}

/* Every statement reports, and the test fails when one of them did. */
#define S(conn, text, rows) (*failed |= !gives(conn, text, rows, false))
#define O(conn, text, rows) (*failed |= !gives(conn, text, rows, true))

static const char people[] = "CREATE (a:P {name: 'Ann', age: 30}), (b:P {name: 'Bob', age: 25}), "
                             "(c:P:Q {name: 'Cid', age: 35}), (d:Q {name: 'Dan'}), "
                             "(a)-[:K {w: 1}]->(b), (b)-[:K {w: 2}]->(c), (a)-[:L]->(c)";

static bool all_closed(cn_db database)
{
    uint32_t counts[CN_KINDS];
    if (cn_db_open_handles(database, counts, CN_KINDS) != CN_OK) return false;
    for (uint32_t kind = CN_KIND_CONN; kind < CN_KINDS; kind++)
        if (counts[kind] != 0) return false;
    return true;
}

/* Reads, writes, aggregates, ordering, updates, MERGE, paths and every kind of value, each in its own autocommit
 * transaction. */
CN_TEST(u_api_engine_statements)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("statements"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "RETURN 1 + 2 AS a, 'x' AS b, 1.5 AS c, true AS d, null AS e", "3,x,1.5,t,-;");
    S(conn, people, "");
    CN_CHECK(run(conn, "MATCH ()-[r:K]->() DELETE r SET r.x = 1") == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(strstr(cn_error_message(&last_error), "relationship") != nullptr);
    CN_CHECK(run(conn, "MATCH (n:Q) DETACH DELETE n SET n.x = 1") == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(strstr(cn_error_message(&last_error), "node") != nullptr);
    S(conn, "MATCH (n:P) WHERE n.age > 26 RETURN n.name", "Ann;Cid;");
    S(conn, "MATCH (n) WHERE n.name STARTS WITH 'D' RETURN n.name, n.age", "Dan,-;");
    S(conn, "MATCH (n:P) RETURN count(n), sum(n.age), min(n.age), max(n.age)", "3,90,25,35;");
    S(conn, "MATCH (a)-[r:K]->(b) RETURN a.name, r.w, b.name", "Ann,1,Bob;Bob,2,Cid;");
    S(conn, "MATCH (n) UNWIND labels(n) AS l RETURN l, count(*)", "P,3;Q,2;");
    O(conn, "MATCH (n:P) RETURN n.name ORDER BY n.age DESC", "Cid;Ann;Bob;");
    O(conn, "MATCH (n) RETURN n.name ORDER BY n.name SKIP 1 LIMIT 2", "Bob;Cid;");
    S(conn, "MATCH (n {name: 'Bob'}) SET n.age = 26, n:Q RETURN n.age, labels(n)", "26,[P,Q];");
    S(conn, "MATCH (n:Q) RETURN n.name", "Bob;Cid;Dan;");
    S(conn, "MATCH (n {name: 'Dan'}) DELETE n", "");
    S(conn, "MATCH (n) RETURN count(*)", "3;");
    S(conn, "MERGE (n:P {name: 'Ann'}) ON MATCH SET n.seen = 1 ON CREATE SET n.seen = 0 RETURN n.seen", "1;");
    S(conn, "MERGE (n:P {name: 'Eve'}) ON MATCH SET n.seen = 1 ON CREATE SET n.seen = 0 RETURN n.seen", "0;");
    S(conn, "MATCH (a {name: 'Ann'})-[*1..2]->(b) RETURN b.name", "Bob;Cid;Cid;");
    S(conn, "MATCH p = shortestPath((a {name: 'Ann'})-[*]->(c {name: 'Cid'})) RETURN length(p)", "1;");
    S(conn, "MATCH p = (a {name: 'Ann'})-[:K]->(b) RETURN p, a, b.name", "<(node),[rel],(node)>,(node),Bob;");
    S(conn, "RETURN [1, 'a', [2.5, null]] AS l, {k: 1, m: {n: 'x'}} AS m", "[1,a,[2.5,-]],{k:1,m:{n:x}};");
    S(conn, "RETURN date('2015-07-21') AS d, duration('P1Y2M3DT4H') AS u", "2015-07-21,P1Y2M3DT4H;");
    S(conn, "MATCH (n:P) WITH n ORDER BY n.name RETURN collect(n.name)", "[Ann,Bob,Cid,Eve];");
    // collect() under a group key keeps the input order of each group, so an ORDER BY before it shows. DISTINCT does
    // not keep it.
    S(conn, "UNWIND [[1, 'c'], [2, 'z'], [1, 'a'], [1, 'b'], [2, 'y']] AS r RETURN r[0] AS k, collect(r[1])",
      "1,[c,a,b];2,[z,y];");
    S(conn, "MATCH (n:P) WITH n ORDER BY n.name DESC RETURN n:Q AS q, collect(n.name)", "f,[Eve,Ann];t,[Cid,Bob];");
    S(conn, "UNWIND [3, 1, 3, 2] AS x RETURN x > 0 AS k, collect(DISTINCT x), count(x)", "t,[1,2,3],4;");
    // A string and a number are joined, with the number as its text. null stays null.
    S(conn, "RETURN 'a' + 1, 1 + 'a', 'x' + 2.5, 'a' + null, null + 1", "a1,1a,x2.5,-,-;");
    S(conn, "RETURN (-9223372036854775807 - 1) % -1", "0;");
    S(conn, "UNWIND range(1, 200) AS i WITH collect(i) + [null] AS l RETURN 500 IN l, 5 IN l", "-,t;");
    S(conn, "UNWIND range(1, 100000) AS i WITH collect(i) + [null] AS l RETURN 100001 IN l, 5 IN l", "-,t;");
    S(conn, "CREATE (:A {k: 1})", "");
    S(conn,
      "MATCH (a:A) OPTIONAL MATCH (a)-->(b) WHERE COUNT { (b)-->() } = 0 "
      "OPTIONAL MATCH (a)-[:X]->(c) RETURN a.k, b, c",
      "1,-,-;");
    S(conn,
      "MATCH (a:A) OPTIONAL MATCH (a)-->(b) WHERE NOT EXISTS { (b)-->() } "
      "OPTIONAL MATCH (a)-[:X]->(c) RETURN a.k, b, c",
      "1,-,-;");
    S(conn,
      "MATCH (a:A) OPTIONAL MATCH (a)-->(b) WHERE EXISTS { (b)-->() } "
      "OPTIONAL MATCH (b)-->(c) RETURN a.k, b, c",
      "1,-,-;");
    S(conn, "MERGE (n:A {k: 0/0.0})", "");
    S(conn, "MERGE (n:A {k: 0/0.0})", "");
    S(conn, "MERGE (:A {k: 1}) MERGE (m:A {k: 1.0})", "");
    S(conn, "MATCH (n:A) RETURN count(*)", "3;");
    CN_CHECK(run(conn, "MERGE (n:A {k: null})") == CN_ERR_SEMANTIC);
    CN_CHECK(run(conn, "OPTIONAL MATCH (x:Nope) MERGE (x)-[:R]->(:B)") == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* Parameters by name and type, bound again between executions. Also a missing parameter, and a syntax error with its
 * position. */
CN_TEST(u_api_engine_parameters)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    uint32_t n = 0;
    char name[8];
    static const char text[] = "MATCH (n:P) WHERE n.age > $min AND n.name <> $skip RETURN n.name";
    CN_CHECK(db_open(scratch_path("parameters"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, people, "");
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(cn_stmt_param_count(stmt, &n) == CN_OK && n == 2);
    CN_CHECK(cn_stmt_param_name(stmt, 0, 0, name, sizeof name, &n, nullptr) == CN_OK && n == 3 &&
             memcmp(name, "min", 3) == 0);
    // Unbound: the statement refuses to run, and nothing stays open.
    CN_CHECK(cn_execute(stmt, &result, &last_error) != CN_OK && result.v == 0);
    const cn_value min = {.type = CN_TYPE_INT64, .u.i64 = 26};
    CN_CHECK(cn_bind_value(stmt, "min", 3, &min) == CN_OK);
    CN_CHECK(cn_bind_text(stmt, "skip", 4, CN_TYPE_STRING, "Cid", 3, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value(stmt, "nope", 4, &min) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_execute(stmt, &result, &last_error) == CN_OK);
    // One open result per statement.
    cn_result second;
    CN_CHECK(cn_execute(stmt, &second, nullptr) == CN_ERR_MISUSE);
    CN_CHECK(result_text(result, &got) == CN_OK && strcmp(got.bytes, "Ann;") == 0);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_bind_text(stmt, "min", 3, CN_TYPE_INT64, "20", 2, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, &last_error) == CN_OK);
    CN_CHECK(result_text(result, &got) == CN_OK);
    rows_sort(&got);
    CN_CHECK(strcmp(got.bytes, "Ann;Bob;") == 0);
    cn_summary summary = {.struct_size = sizeof summary};
    CN_CHECK(cn_result_summary(result, &summary) == CN_OK && summary.rows == 2);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);

    static const char broken[] = "MATCH (n) RETRUN n";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, broken, sizeof broken - 1, 0, &stmt, &last_error) == CN_ERR_SYNTAX);
    CN_CHECK(stmt.v == 0 && cn_error_position(&last_error) == 10 && cn_error_phase(&last_error) == CN_PHASE_COMPILE &&
             cn_error_message(&last_error)[0] != 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* Committed data is there after a close and a reopen. A file that must exist and does not is refused. */
CN_TEST(u_api_engine_reopen)
{
    cn_db database;
    cn_conn conn;
    const char *path = scratch_path("reopen");
    CN_CHECK(db_open(path, CN_OPEN_MUST_EXIST, &database) != CN_OK && database.v == 0);
    CN_CHECK(cn_error_phase(&last_error) == CN_PHASE_OPEN);
    CN_CHECK(db_open(path, CN_OPEN_CREATE, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, people, "");
    S(conn, "MATCH (n {name: 'Bob'}) SET n.age = 26", "");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    // A second creation finds the file.
    CN_CHECK(db_open(path, CN_OPEN_CREATE, &database) == CN_ERR_FILE_EXISTS);
    CN_CHECK(db_open(path, CN_OPEN_MUST_EXIST, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    O(conn, "MATCH (n:P) RETURN n.name, n.age ORDER BY n.name", "Ann,30;Bob,26;Cid,35;");
    S(conn, "MATCH (a)-[r:K]->(b) RETURN a.name, r.w, b.name", "Ann,1,Bob;Bob,2,Cid;");
    S(conn, "CREATE (:P {name: 'Eve', age: 1})", "");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(db_open(path, CN_OPEN_READ_ONLY, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "MATCH (n) RETURN count(*)", "5;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* The size of the file at path, -1 when it cannot be read. */
static long file_size(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return -1;
    const long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    fclose(file);
    return size;
}

/* Writes one byte at offset of a file that path names, created or emptied first; exclusive when it must be new. */
static bool write_byte_at(const char *path, bool new_file, long offset, char byte)
{
    FILE *file = fopen(path, new_file ? "wbx" : "wb");
    if (file == nullptr) return false;
    const bool wrote = fseek(file, offset, SEEK_SET) == 0 && fputc(byte, file) == byte;
    return fclose(file) == 0 && wrote;
}

static const char sentinel[] = "a user's record";

/* A new file of size bytes, zero but for the sentinel at offset `at` when the file has bytes. */
static bool sentinel_file(const char *path, uint32_t size, uint32_t at)
{
    FILE *file = fopen(path, "wbx");
    if (file == nullptr) return false;
    const bool ok = size == 0 || (fseek(file, (long)size - 1, SEEK_SET) == 0 && fputc(0, file) == 0 &&
                                  fseek(file, (long)at, SEEK_SET) == 0 &&
                                  fwrite(sentinel, 1, sizeof sentinel, file) == sizeof sentinel);
    return fclose(file) == 0 && ok;
}

/* The file still holds exactly what sentinel_file wrote. */
static bool sentinel_kept(const char *path, uint32_t size, uint32_t at)
{
    static uint8_t bytes[(1 << 20) + 1];
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return false;
    bool ok = fread(bytes, 1, sizeof bytes, file) == size;
    fclose(file);
    for (uint32_t i = 0; ok && i < size; i++)
        ok = bytes[i] == (i >= at && i - at < sizeof sentinel ? (uint8_t)sentinel[i - at] : 0);
    return ok;
}

/* A missing file is created by default, at the minimum's neighbourhood with more workers than the limit's tables were
 * first sized for; a creation that fails takes its file back; a file that holds no database is refused untouched. */
CN_TEST(u_api_engine_open_rules)
{
    cn_db database;
    const char *path = scratch_path("open_rules");
    cn_open_options options = {.struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 64ull << 20,
                               .threads = 16,
                               .temp_dir = "no_such_directory",
                               .temp_dir_len = 17};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, &last_error) == CN_ERR_IO && database.v == 0);
    CN_CHECK(cn_error_phase(&last_error) == CN_PHASE_OPEN && cn_error_message(&last_error)[0] != 0);
    CN_CHECK(!cn_test_exists(path));
    options.temp_dir = nullptr;
    options.temp_dir_len = 0;
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    // A file system whose directory flush proves nothing needs the flag.
    atomic_fetch_or(&os_state.faults, (uint32_t)OS_FAULT_FS_OTHER);
    CN_CHECK(cn_open(path, strlen(path), &options, &database, &last_error) == CN_ERR_FS_UNVERIFIED);
    CN_CHECK(database.v == 0 && !cn_test_exists(path));
    options.flags = CN_OPEN_ALLOW_UNVERIFIED_FS;
    atomic_fetch_or(&os_state.faults, (uint32_t)OS_FAULT_FS_OTHER);
    CN_CHECK(cn_open(path, strlen(path), &options, &database, &last_error) == CN_OK);
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.creation_unverified);
    char hard[CN_TEST_PATH];
    snprintf(hard, sizeof hard, "%s.alias", path);
#ifdef _WIN32
    CN_CHECK(CreateHardLinkA(hard, path, nullptr));
#else
    CN_CHECK(link(path, hard) == 0);
#endif
    cn_db alias;
    options.flags = CN_OPEN_READ_ONLY;
    CN_CHECK(cn_open(hard, strlen(hard), &options, &alias, &last_error) == CN_ERR_ALREADY_OPEN && !alias.v);
    CN_CHECK(cn_error_phase(&last_error) == CN_PHASE_OPEN);
    options.flags = CN_OPEN_MUST_EXIST;
    CN_CHECK(cn_open(hard, strlen(hard), &options, &alias, &last_error) == CN_OK && alias.v != database.v);
    cn_conn conn;
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "CREATE (:Shared)", "");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(cn_connect(alias, &conn, nullptr) == CN_OK);
    S(conn, "MATCH (n:Shared) RETURN count(n)", "1;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(alias) == CN_OK);
    CN_CHECK(cn_test_remove(hard));
    CN_CHECK(db_open(path, CN_OPEN_MUST_EXIST, &database) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    // The scratch drive's file system needs no flag.
    options.flags = 0;
    CN_CHECK(cn_open(path, strlen(path), &options, &database, &last_error) == CN_OK);
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && !stats.creation_unverified);
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(path));

    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(sentinel_file(path, 0, 0));
        CN_CHECK(db_open(path, CN_OPEN_READ_ONLY, &database) == CN_ERR_CORRUPT_ROOT);
        CN_CHECK(db_open(path, i == 0 ? 0 : CN_OPEN_CREATE, &database) == CN_OK);
        CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        S(conn, "MATCH (n) RETURN count(n)", "0;");
        CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK && cn_test_remove(path));
    }

    // Zeros in both slots are no proof that a creation was interrupted: a record anywhere else survives every open.
    static const uint32_t records[] = {0, 131072, 786432};
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(sentinel_file(path, 1 << 20, records[i]));
        static const uint32_t flags[] = {CN_OPEN_READ_ONLY, 0, CN_OPEN_MUST_EXIST, CN_OPEN_CREATE};
        for (uint32_t f = 0; f < 4; f++) {
            cn_status want = flags[f] == CN_OPEN_CREATE ? CN_ERR_FILE_EXISTS : CN_ERR_CORRUPT_ROOT;
            CN_CHECK(db_open(path, flags[f], &database) == want && database.v == 0);
            CN_CHECK(sentinel_kept(path, 1 << 20, records[i]));
        }
        CN_CHECK(cn_test_remove(path));
    }

    FILE *junk = fopen(path, "wbx");
    CN_CHECK(junk != nullptr);
    const bool wrote = fwrite("junk", 1, 4, junk) == 4;
    CN_CHECK(fclose(junk) == 0 && wrote);
    CN_CHECK(db_open(path, 0, &database) == CN_ERR_CORRUPT_ROOT && database.v == 0);
    CN_CHECK(file_size(path) == 4);
    const long last = FMT_SLOT_B_OFFSET + FMT_SLOT_SPAN - 1;
    CN_CHECK(write_byte_at(path, false, last, 'x'));
    CN_CHECK(db_open(path, 0, &database) == CN_ERR_CORRUPT_ROOT);
    CN_CHECK(db_open(path, CN_OPEN_CREATE, &database) == CN_ERR_FILE_EXISTS);
    CN_CHECK(file_size(path) == last + 1);
    CN_CHECK(cn_test_remove(path));
}

/* Refusals a user meets first: a database in a directory that does not exist or at a directory's path, a write on a
 * read-only open (autocommit and inside a transaction), and the statement after a failed write; each with its own code
 * and message. */
CN_TEST(u_api_engine_open_refusals)
{
    cn_db database;
    char missing[CN_TEST_PATH];
    snprintf(missing, sizeof missing, "%s/no_such_directory_%lu/x.cndb", CN_SCRATCH_DIR, cn_test_pid());
    CN_CHECK(db_open(missing, 0, &database) == CN_ERR_IO && database.v == 0);
    CN_CHECK(strcmp(cn_error_message(&last_error), "the directory of the database file does not exist") == 0);
    const char *path = scratch_path("open_refusals");
    // A directory is no file to wait for, even with no busy limit.
    CN_CHECK(db_open(CN_SCRATCH_DIR, 0, &database) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(cn_error_detail(&last_error) == CN_DETAIL_NOT_REGULAR);
    CN_CHECK(strncmp(cn_error_message(&last_error), "a directory, not a file: ", 25) == 0);
    cn_open_options small_log = {.struct_size = sizeof small_log,
                                 .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                 .memory_limit = 64ull << 20,
                                 .threads = 2,
                                 .log_bytes = 4096};
    CN_CHECK(cn_open(path, strlen(path), &small_log, &database, &last_error) == CN_ERR_ARGUMENT);
    CN_CHECK(strcmp(cn_error_message(&last_error), "log_bytes outside 262,144 bytes to 1 GiB") == 0);
    cn_conn conn;
    CN_CHECK(db_open(path, 0, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "CREATE (:T {k: 1})", "");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(db_open(path, CN_OPEN_READ_ONLY, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run(conn, "CREATE (:T {k: 2})") == CN_ERR_NOT_ALLOWED);
    CN_CHECK(strcmp(cn_error_message(&last_error), "the database is open read-only") == 0);
    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK);
    S(conn, "MATCH (n:T) RETURN n.k", "1;");
    CN_CHECK(run(conn, "MATCH (n:T) SET n.k = 3") == CN_ERR_NOT_ALLOWED);
    CN_CHECK(strcmp(cn_error_message(&last_error), "the database is open read-only") == 0);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    S(conn, "MATCH (n:T) RETURN n.k", "1;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);

    CN_CHECK(db_open(path, CN_OPEN_MUST_EXIST, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK);
    S(conn, "CREATE (:T {k: 4})", "");
    CN_CHECK(run(conn, "CREATE (:T {k: 1 / 0})") == CN_ERR_ARGUMENT);
    CN_CHECK(run(conn, "MATCH (n:T) RETURN count(n)") == CN_ERR_TXN_ABORTED);
    const char *aborted = "an earlier statement of the transaction failed: roll it back";
    CN_CHECK(strcmp(cn_error_message(&last_error), aborted) == 0);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    S(conn, "MATCH (n:T) RETURN n.k", "1;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* An explicit transaction over several statements sees its own writes and commits them together. A rolled-back one
 * leaves nothing. A failed write makes the transaction abort-only. */
CN_TEST(u_api_engine_transactions)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("transactions"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_ERR_MISUSE && cn_rollback(conn) == CN_OK);
    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK && cn_begin(conn, 0, nullptr) == CN_ERR_MISUSE);
    S(conn, "CREATE (:T {k: 1})", "");
    S(conn, "CREATE (:T {k: 2})", "");
    S(conn, "MATCH (n:T) RETURN n.k", "1;2;");
    S(conn, "MATCH (n:T {k: 1}) SET n.k = 10", "");
    cn_commit_info info = {.struct_size = sizeof info};
    CN_CHECK(cn_commit(conn, &info, &last_error) == CN_OK && info.csn != 0);
    S(conn, "MATCH (n:T) RETURN n.k", "10;2;");

    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK);
    S(conn, "CREATE (:T {k: 3})", "");
    S(conn, "MATCH (n:T {k: 2}) DELETE n", "");
    S(conn, "MATCH (n:T) RETURN n.k", "10;3;");
    CN_CHECK(cn_rollback(conn) == CN_OK);
    S(conn, "MATCH (n:T) RETURN n.k", "10;2;");

    // A read-only transaction refuses a write and still reads.
    CN_CHECK(cn_begin(conn, CN_TXN_READ_ONLY, &last_error) == CN_OK);
    CN_CHECK(run(conn, "CREATE (:T {k: 4})") == CN_ERR_NOT_ALLOWED);
    S(conn, "MATCH (n:T) RETURN count(*)", "2;");
    CN_CHECK(cn_commit(conn, nullptr, &last_error) == CN_OK);

    // Transaction left open by disconnect: rolls back.
    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK);
    S(conn, "CREATE (:T {k: 5})", "");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "MATCH (n:T) RETURN n.k", "10;2;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* Two connections: a reader does not see a write before its commit, and sees it afterwards. */
CN_TEST(u_api_engine_isolation)
{
    cn_db database;
    cn_conn writer, reader;
    CN_CHECK(db_open(scratch_path("isolation"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &writer, nullptr) == CN_OK && cn_connect(database, &reader, nullptr) == CN_OK);
    S(writer, "CREATE (:T {k: 1})", "");
    CN_CHECK(cn_begin(writer, 0, &last_error) == CN_OK);
    S(writer, "CREATE (:T {k: 2})", "");
    S(writer, "MATCH (n:T) RETURN n.k", "1;2;");
    S(reader, "MATCH (n:T) RETURN n.k", "1;");
    // A snapshot taken before the commit keeps its view after it.
    CN_CHECK(cn_begin(reader, CN_TXN_READ_ONLY, &last_error) == CN_OK);
    S(reader, "MATCH (n:T) RETURN n.k", "1;");
    CN_CHECK(cn_commit(writer, nullptr, &last_error) == CN_OK);
    S(reader, "MATCH (n:T) RETURN n.k", "1;");
    CN_CHECK(cn_commit(reader, nullptr, &last_error) == CN_OK);
    S(reader, "MATCH (n:T) RETURN n.k", "1;2;");
    CN_CHECK(cn_disconnect(writer) == CN_OK && cn_disconnect(reader) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* More rows than the credit holds: batches come in order while earlier ones are released, and a held batch stops the
 * next. Typed columns read a whole column, and a batch outlives its result. */
CN_TEST(u_api_engine_batches)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch[3];
    static const char text[] = "UNWIND range(1, 5000) AS x RETURN x, x * 0.5 AS h, x % 2 = 0 AS e ORDER BY x";
    CN_CHECK(db_open(nullptr, 0, &database) == CN_OK); // in memory
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, &last_error) == CN_OK);
    uint32_t n_cols = 0, type = 0;
    uint64_t name_len = 0;
    char name[4];
    CN_CHECK(cn_result_column_count(result, &n_cols) == CN_OK && n_cols == 3);
    CN_CHECK(cn_result_column(result, 1, &name_len, &type) == CN_OK && name_len == 1 && type == CN_TYPE_ANY);
    CN_CHECK(cn_result_column_name(result, 1, 0, name, sizeof name, &n_cols) == CN_OK && n_cols == 1 && name[0] == 'h');
    CN_CHECK(cn_result_next(result, &batch[0], &last_error) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch[1], &last_error) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch[2], &last_error) == CN_ERR_RESULT_CREDIT && batch[2].v == 0);
    int64_t next = 1;
    for (;;) {
        const int64_t *ints = nullptr;
        const double *halves = nullptr;
        const uint8_t *even = nullptr, *valid = nullptr;
        uint32_t rows = 0;
        CN_CHECK(cn_batch_rows(batch[0], &rows) == CN_OK && rows > 0);
        CN_CHECK(cn_batch_column_int64(batch[0], 0, &ints, &valid) == CN_OK);
        CN_CHECK(cn_batch_column_double(batch[0], 1, &halves, &valid) == CN_OK);
        CN_CHECK(cn_batch_column_bool(batch[0], 2, &even, &valid) == CN_OK);
        CN_CHECK(cn_batch_column_int64(batch[0], 1, &ints, &valid) == CN_ERR_TYPE_UNREPRESENTABLE);
        CN_CHECK(cn_batch_column_int64(batch[0], 0, &ints, &valid) == CN_OK);
        for (uint32_t row = 0; row < rows; row++, next++)
            CN_CHECK(valid[row] == 1 && ints[row] == next && halves[row] == (double)next * 0.5 &&
                     even[row] == (next % 2 == 0));
        CN_CHECK(cn_batch_release(batch[0]) == CN_OK && cn_batch_release(batch[0]) == CN_OK);
        batch[0] = batch[1];
        if (batch[0].v == 0) break;
        cn_status status = cn_result_next(result, &batch[1], &last_error);
        CN_CHECK(status == CN_OK || status == CN_EOF);
    }
    CN_CHECK(next == 5001);
    cn_summary summary = {.struct_size = sizeof summary};
    CN_CHECK(cn_result_summary(result, &summary) == CN_OK && summary.rows == 5000);
    CN_CHECK(cn_result_close(result) == CN_OK);

    // A batch held past its result, its statement and its connection still reads, and its release ends them.
    CN_CHECK(cn_execute(stmt, &result, &last_error) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch[0], &last_error) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK && cn_disconnect(conn) == CN_OK);
    cn_value value;
    CN_CHECK(cn_batch_value(batch[0], 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == 1);
    CN_CHECK(!all_closed(database));
    CN_CHECK(cn_batch_release(batch[0]) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
}

/* Every column of a wide batch reads as typed arrays at once, and a column refused for its type reads later as the
 * type it has. */
CN_TEST(u_api_engine_typed_columns)
{
    enum : uint32_t { COLS = 20 };
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    char text[512];
    int len = snprintf(text, sizeof text, "UNWIND range(1, 3000) AS x RETURN x");
    for (uint32_t col = 1; col < COLS; col++)
        len += snprintf(text + len, sizeof text - (size_t)len, ", x + %u AS c%u", col, col);
    len += snprintf(text + len, sizeof text - (size_t)len, " ORDER BY x");
    CN_CHECK(db_open(nullptr, 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, (uint64_t)len, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, &last_error) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, &last_error) == CN_OK);
    uint32_t rows = 0;
    CN_CHECK(cn_batch_rows(batch, &rows) == CN_OK && rows > 1);
    const int64_t *ints[COLS] = {0};
    const uint8_t *valid[COLS] = {0};
    for (uint32_t col = 0; col < COLS; col++) {
        const double *halves = nullptr;
        const uint8_t *set = nullptr;
        CN_CHECK(cn_batch_column_double(batch, col, &halves, &set) == CN_ERR_TYPE_UNREPRESENTABLE);
        CN_CHECK(cn_batch_column_int64(batch, col, &ints[col], &valid[col]) == CN_OK);
    }
    for (uint32_t col = 0; col < COLS && !*failed; col++) {
        const int64_t *same = nullptr;
        const uint8_t *set = nullptr;
        CN_CHECK(cn_batch_column_int64(batch, col, &same, &set) == CN_OK && same == ints[col] && set == valid[col]);
        for (uint32_t row = 0; row < rows; row++)
            CN_CHECK(valid[col][row] == 1 && ints[col][row] == (int64_t)row + 1 + col);
    }
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
}

/* Runs a prepared statement with its one parameter x bound from text of the given type. The rows go to got. */
static cn_status run_with(cn_stmt stmt, uint32_t type, const char *value)
{
    cn_result result;
    cn_status status = cn_bind_text(stmt, "x", 1, type, value, strlen(value), nullptr);
    if (status == CN_OK) status = cn_execute(stmt, &result, &last_error);
    if (status != CN_OK) return status;
    status = result_text(result, &got);
    if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* Nodes read by id: by a constant, and by a parameter bound as an integer, as a float that equals the id, as a string
 * and as an id that no node has. Also a label that the node lacks, a deleted node, and both ends of a relationship to
 * create. */
CN_TEST(u_api_engine_node_by_id)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    static const char text[] = "MATCH (n) WHERE id(n) = $x RETURN n.name";
    CN_CHECK(db_open(scratch_path("by_id"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, people, "");
    S(conn, "MATCH (n) RETURN id(n), n.name", "1,Ann;2,Bob;3,Cid;4,Dan;");
    S(conn, "MATCH (n) WHERE id(n) = 2 RETURN n.name", "Bob;");
    S(conn, "MATCH (n:Q) WHERE id(n) = 2 RETURN n.name", "");
    S(conn, "MATCH (n:Q) WHERE 3 = id(n) AND n.age > 30 RETURN n.name", "Cid;");
    S(conn, "MATCH (a)-[:K]->(b) WHERE id(b) = 3 RETURN a.name", "Bob;");
    S(conn, "MATCH (a)-[*]->(b) WHERE id(a) = 1 RETURN DISTINCT b.name", "Bob;Cid;");
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "3") == CN_OK && strcmp(got.bytes, "Cid;") == 0);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "2.0") == CN_OK && strcmp(got.bytes, "Bob;") == 0);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "2.5") == CN_OK && got.len == 0);
    CN_CHECK(run_with(stmt, CN_TYPE_STRING, "2") == CN_OK && got.len == 0);
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "99") == CN_OK && got.len == 0);
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "-1") == CN_OK && got.len == 0);
    S(conn, "MATCH (a), (b) WHERE id(a) = 4 AND id(b) = 1 CREATE (a)-[:M]->(b)", "");
    S(conn, "MATCH (a)-[:M]->(b) RETURN a.name, b.name", "Dan,Ann;");
    S(conn, "MATCH (n) WHERE id(n) = 4 DETACH DELETE n", "");
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "4") == CN_OK && got.len == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

cn_status api_stmt_compiles(cn_stmt handle, uint64_t *out); /* api's test hook */

static uint64_t compiles_of(cn_stmt stmt)
{
    uint64_t n = 0;
    return api_stmt_compiles(stmt, &n) == CN_OK ? n : UINT64_MAX;
}

/* A prepared statement keeps its plan: 10,000 executions compile once and each gives its own parameter's rows; a
 * parameter of another type, a catalog change in between and a catalog change inside the transaction compile
 * again; rows written between two executions show in the second. */
CN_TEST(u_api_engine_plan_kept)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt, ddl;
    cn_result result;
    static const char text[] = "MATCH (n:P) WHERE n.age > $x RETURN n.name";
    static const char make[] = "type P @node(label: \"P\") { id: ID! @id name: String age: Int }";
    static const char drop[] = "type P @node(label: \"P\") { id: ID! @id name: String }";
    CN_CHECK(db_open(scratch_path("plan_kept"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, people, "");
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(compiles_of(stmt) == 0);
    for (uint32_t i = 0; i < 10000; i++) {
        bool young = i % 2 == 0;
        CN_CHECK(run_with(stmt, CN_TYPE_INT64, young ? "26" : "30") == CN_OK);
        rows_sort(&got);
        CN_CHECK(strcmp(got.bytes, young ? "Ann;Cid;" : "Cid;") == 0);
    }
    CN_CHECK(compiles_of(stmt) == 1);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK && strcmp(got.bytes, "Cid;") == 0);
    CN_CHECK(compiles_of(stmt) == 2);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "29.5") == CN_OK && compiles_of(stmt) == 2);
    // The kept plan reads a row that was written in between.
    S(conn, "CREATE (:P {name: 'Eve', age: 40})", "");
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK);
    rows_sort(&got);
    CN_CHECK(strcmp(got.bytes, "Cid;Eve;") == 0 && compiles_of(stmt) == 2);
    // The catalog changed: the next execution binds and plans again, once.
    CN_CHECK(cn_prepare(conn, CN_LANG_GRAPHQL, make, sizeof make - 1, 0, &ddl, &last_error) == CN_OK);
    CN_CHECK(cn_execute(ddl, &result, &last_error) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(ddl) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK && compiles_of(stmt) == 3);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK && compiles_of(stmt) == 3);
    // Inside a transaction that changed the catalog, every execution compiles and nothing is kept from it.
    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK && compiles_of(stmt) == 3);
    CN_CHECK(cn_prepare(conn, CN_LANG_GRAPHQL, drop, sizeof drop - 1, 0, &ddl, &last_error) == CN_OK);
    CN_CHECK(cn_execute(ddl, &result, &last_error) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(ddl) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK && compiles_of(stmt) == 4);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK && compiles_of(stmt) == 5);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK && compiles_of(stmt) == 6);
    CN_CHECK(run_with(stmt, CN_TYPE_FLOAT64, "32.5") == CN_OK && compiles_of(stmt) == 6);
    rows_sort(&got);
    CN_CHECK(strcmp(got.bytes, "Cid;Eve;") == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

cn_status api_db_maint_busy(cn_db handle, bool *busy);
cn_status api_db_delta(cn_db handle, uint64_t *bytes, uint64_t *cap, uint64_t *tasks); /* api's test hook */

/* Writes until the delta exceeds its cap: a maintenance task starts and drains it under the cap while statements run.
 * What was written reads back before the close, and again after a close and a reopen. */
CN_TEST(u_api_engine_drain)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    static char text[1024], want[32], pad[601];
    uint64_t bytes = 0, cap = 0, tasks = 0, made = 0;
    memset(pad, 'x', sizeof pad - 1);
    CN_CHECK(db_open(scratch_path("drain"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text, "CREATE (:D {k: $x, pad: '%s'})-[:E]->(:T)", pad);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &last_error) == CN_OK);
    while (tasks == 0 && made < 40000) {
        char value[24];
        snprintf(value, sizeof value, "%llu", (unsigned long long)made);
        CN_CHECK(run_with(stmt, CN_TYPE_INT64, value) == CN_OK);
        made++;
        CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
    }
    CN_CHECK(tasks >= 1 && cap == 4u << 20);
    // The task ends on its own once the delta is drained; statements run beside it.
    while (bytes > cap) {
        cn_test_sleep(10);
        S(conn, "MATCH (n:D) WHERE n.k = 7 RETURN n.k", "7;");
        CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
    }
    snprintf(want, sizeof want, "%llu;", (unsigned long long)made);
    S(conn, "MATCH (n:D) RETURN count(n)", want);
    snprintf(want, sizeof want, "%llu;", (unsigned long long)(made * (made - 1) / 2));
    S(conn, "MATCH (n:D) RETURN sum(n.k)", want);
    S(conn, "MATCH (n:D) WHERE n.k = 0 RETURN size(n.pad)", "600;");
    // The relationships are drained too, in both directions. Node 2 is the :T of the first statement.
    S(conn, "MATCH (t:T) WHERE id(t) = 2 MATCH (t)<-[:E]-(d) RETURN d.k", "0;");
    S(conn, "MATCH (d:D) WHERE id(d) = 1 MATCH (d)-[r:E]->(t) RETURN labels(t), type(r)", "[T],E;");
    snprintf(want, sizeof want, "%llu;", (unsigned long long)made);
    S(conn, "MATCH (:D)-[r:E]->(:T) RETURN count(r)", want);
    snprintf(want, sizeof want, "%llu;", (unsigned long long)(made * (made - 1) / 2));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(db_open(db_path, CN_OPEN_MUST_EXIST, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "MATCH (n:D) RETURN sum(n.k)", want);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

cn_status api_db_pages(cn_db handle, uint64_t *file_pages, uint64_t *free_pages); /* api's test hooks */

enum : uint32_t { REUSE_CYCLES = 6 };

/* The same nodes rewritten past the delta's cap and drained, cycle after cycle: each maintenance task ends with a
 * checkpoint over its frees and gives the pages back, so after the second rewrite the file stops growing. */
static void release_reuse(bool hold, int *failed)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    static char pad[601];
    // Keeps the writes on the edit path, so this exercises delta maintenance.
    static const char text[] = "MATCH (n:R) SET n.pad = $x RETURN count(n)";
    char check[128];
    uint64_t pages[REUSE_CYCLES] = {0}, free_pages = 0, bytes = 0, cap = 0, tasks = 0;
    CN_CHECK(db_open(scratch_path("reuse"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "UNWIND range(1, 8000) AS i CREATE (:R {k: i})", "");
    cn_conn reader;
    if (hold) {
        CN_CHECK(cn_connect(database, &reader, nullptr) == CN_OK &&
                 cn_begin(reader, CN_TXN_READ_ONLY, nullptr) == CN_OK);
        S(reader, "MATCH (n:R) RETURN count(n.pad)", "0;");
    }
    for (uint32_t cycle = 0; cycle < REUSE_CYCLES && *failed == 0; cycle++) {
        if (hold && cycle == 3) {
            S(reader, "MATCH (n:R) RETURN count(n.pad)", "0;");
            CN_CHECK(cn_rollback(reader) == CN_OK && cn_disconnect(reader) == CN_OK);
        }
        memset(pad, 'a' + (int)cycle, sizeof pad - 1);
        CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
        // The rewrite's drain may start and even end before the statement returns: count the drains, not the delta.
        const uint64_t drains = tasks;
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &last_error) == CN_OK);
        CN_CHECK(run_with(stmt, CN_TYPE_STRING, pad) == CN_OK && strcmp(got.bytes, "8000;") == 0 &&
                 cn_stmt_close(stmt) == CN_OK);
        bool busy = true;
        do {
            cn_test_sleep(10);
            CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK &&
                     api_db_maint_busy(database, &busy) == CN_OK);
        } while ((bytes > cap || busy) && *failed == 0);
        CN_CHECK(tasks > drains && api_db_pages(database, &pages[cycle], &free_pages) == CN_OK);
        snprintf(check, sizeof check, "MATCH (n:R) WHERE substring(n.pad, 0, 1) = '%c' RETURN count(n)",
                 'a' + (int)cycle);
        S(conn, check, "8000;");
        if (!hold && cycle >= 2 && pages[cycle] > pages[1]) {
            printf("  cycle %u: %llu pages, %llu after the first rewrite\n", cycle, (unsigned long long)pages[cycle],
                   (unsigned long long)pages[1]);
            *failed = 1;
        }
    }
    if (hold) CN_CHECK(pages[5] <= pages[3]);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

CN_TEST(u_api_engine_release_reuse)
{
    release_reuse(false, failed);
}

CN_TEST(u_api_engine_reuse_after_reader)
{
    release_reuse(true, failed);
}

cn_status api_db_ckpt(cn_db handle, struct ckpt **out);

/* Whether a checkpoint for space was asked and not yet started. */
static bool space_asked(struct ckpt *ckp)
{
    os_mutex_lock(&ckp->queue_mutex);
    bool asked = (ckp->requested & CKPT_REASON_SPACE) != 0;
    os_mutex_unlock(&ckp->queue_mutex);
    return asked;
}

/* Sets every :R node's pad to 600 copies of c, 1,000 nodes a statement, so each commit takes the log path. */
static void pad_rewrite(cn_conn conn, char c, int *failed)
{
    static char text[800], pad[601];
    memset(pad, c, sizeof pad - 1);
    for (uint32_t lo = 0; lo < 8000; lo += 1000) {
        snprintf(text, sizeof text, "MATCH (n:R) WHERE n.k > %u AND n.k <= %u SET n.pad = '%s' RETURN count(n)", lo,
                 lo + 1000, pad);
        S(conn, text, "1000;");
    }
}

/* A commit that takes the delta past its cap while the maintenance task is past its drain is drained by that task
 * before it ends. With checkpoints held, the task waits for each checkpoint for space it asks for: the test lets those
 * of the drain run one at a time, and commits the second rewrite while the task waits for the one of its end. */
CN_TEST(u_api_engine_commit_after_drain)
{
    cn_db database;
    cn_conn conn;
    struct ckpt *ckp = nullptr;
    uint64_t bytes = 0, cap = 0, tasks = 0;
    bool busy = true, at_end = false;
    char c = 'a';
    // A log that holds the rewrites, so their commits need no checkpoint.
    const cn_open_options options = {.struct_size = sizeof options,
                                     .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                     .memory_limit = 64ull << 20,
                                     .threads = 2,
                                     .log_bytes = 256ull << 20};
    scratch_path("after_drain");
    CN_CHECK(cn_open(db_path, strlen(db_path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK && api_db_ckpt(database, &ckp) == CN_OK);
    S(conn, "UNWIND range(1, 8000) AS i CREATE (:R {k: i})", "");
    ckpt_test_hold(ckp, true);
    // A task that ran past its end between two looks, its last checkpoint let run, is started again by a rewrite.
    for (; !at_end && *failed == 0; c++) {
        pad_rewrite(conn, c, failed);
        for (;;) {
            const bool asked = space_asked(ckp);
            CN_CHECK(api_db_maint_busy(database, &busy) == CN_OK &&
                     api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
            if (!busy || *failed != 0) break;
            if (!asked) {
                cn_test_sleep(10);
                continue;
            }
            // Drained and trimmed, the delta is down to its root page.
            if (bytes <= FMT_PAGE_SIZE) {
                at_end = true;
                break;
            }
            ckpt_test_hold(ckp, false);
            while (space_asked(ckp)) cn_test_sleep(10);
            ckpt_test_hold(ckp, true);
        }
    }
    const uint64_t drains = tasks;
    pad_rewrite(conn, c, failed);
    CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK && bytes > cap && tasks == drains);
    CN_CHECK(api_db_maint_busy(database, &busy) == CN_OK && busy);
    ckpt_test_hold(ckp, false);
    while (busy && *failed == 0) {
        cn_test_sleep(10);
        CN_CHECK(api_db_maint_busy(database, &busy) == CN_OK);
    }
    CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK && bytes <= cap && tasks == drains + 1);
    char check[128];
    snprintf(check, sizeof check, "MATCH (n:R) WHERE substring(n.pad, 0, 1) = '%c' RETURN count(n)", c);
    S(conn, check, "8000;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

enum : uint32_t { SMALL_NODES = 13000, SMALL_CYCLES = 4, SMALL_PAD = 900, SMALL_FILLS = 100, SMALL_IN_USE = 80u << 20 };

/* A database whose pages in use outgrow the smallest limit. It is rewritten past the delta's cap so that the cache
 * fills the arena between statements, then closed and opened again at exactly that limit with one worker. Every account
 * that the open and a statement take is there, and a scan, a traversal and a write give the right rows. */
CN_TEST(u_api_engine_open_small)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    static char pad[SMALL_PAD + 1];
    // Exercises the drained edit pages even when the repeated value packs tightly.
    static const char text[] = "MATCH (n:R) SET n.pad = $x RETURN count(n)";
    char want[128];
    uint64_t bytes = 0, cap = 0, tasks = 0, file_pages = 0, free_pages = 0;
    CN_CHECK(db_open(scratch_path("open_small"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(want, sizeof want, "UNWIND range(1, %u) AS i CREATE (:R {k: i})-[:N {w: i}]->(:S {k: i})", SMALL_NODES);
    S(conn, want, "");
    snprintf(want, sizeof want, "%u;", SMALL_NODES);
    for (uint32_t cycle = 0; cycle < SMALL_CYCLES && *failed == 0; cycle++) {
        memset(pad, 'a' + (int)cycle, sizeof pad - 1);
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &last_error) == CN_OK);
        CN_CHECK(run_with(stmt, CN_TYPE_STRING, pad) == CN_OK && strcmp(got.bytes, want) == 0 &&
                 cn_stmt_close(stmt) == CN_OK);
        CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
        while (bytes > cap) {
            cn_test_sleep(10);
            CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
        }
    }
    // How much the drains leave in use depends on their timing, so text that does not pack makes up the rest.
    for (uint32_t fill = 0; fill < SMALL_FILLS && *failed == 0; fill++) {
        CN_CHECK(api_db_pages(database, &file_pages, &free_pages) == CN_OK);
        if ((file_pages - free_pages) * 4096 > SMALL_IN_USE) break;
        S(conn,
          "UNWIND range(1, 5000) AS i "
          "CREATE (:F {s: reduce(s = '', j IN range(1, 40) | s + toString(rand()))})",
          "");
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);

    // The smallest limit the API accepts is in the refusal of a smaller one.
    cn_open_options options = {.struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .flags = CN_OPEN_MUST_EXIST,
                               .memory_limit = 1u << 20,
                               .threads = 1};
    CN_CHECK(cn_open(db_path, strlen(db_path), &options, &database, &last_error) == CN_ERR_LIMIT_TOO_SMALL);
    const char *digits = strpbrk(cn_error_message(&last_error), "0123456789");
    options.memory_limit = digits == nullptr ? 0 : strtoull(digits, nullptr, 10);
    CN_CHECK(options.memory_limit != 0 && (file_pages - free_pages) * 4096 > options.memory_limit);
    cn_status opened = cn_open(db_path, strlen(db_path), &options, &database, &last_error);
    if (opened != CN_OK)
        printf("  open at %llu: %u %s\n", (unsigned long long)options.memory_limit, opened,
               cn_error_message(&last_error));
    CN_CHECK(opened == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(want, sizeof want, "%u,%llu;", SMALL_NODES, (unsigned long long)SMALL_NODES * (SMALL_NODES + 1) / 2);
    S(conn, "MATCH (n:R) WHERE substring(n.pad, 0, 1) = 'd' RETURN count(n), sum(n.k)", want);
    S(conn, "MATCH (a:R)-[r:N]->(b:S) WHERE a.k = 777 RETURN r.w, b.k", "777,777;");
    S(conn, "MATCH (a:R {k: 1}) CREATE (a)-[:N {w: 0}]->(:S {k: 0})", "");
    S(conn, "MATCH (a:R)-[r:N]->(b:S) WHERE a.k = 1 RETURN r.w, b.k", "0,0;1,1;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* 100 MiB, one worker, the whole arena committed: the image is charged and reported, and with the arena and the stack
 * it stays within the limit. */
CN_TEST(u_api_engine_image_charge)
{
    cn_db database;
    const char *path = scratch_path("image");
    const cn_open_options options = {.struct_size = sizeof options,
                                     .flags = CN_OPEN_ALLOW_UNVERIFIED_FS | CN_OPEN_COMMIT_ARENA,
                                     .memory_limit = 100ull << 20,
                                     .threads = 1};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, &last_error) == CN_OK);
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK);
    CN_CHECK(stats.image_bytes > 0 && stats.image_bytes % 65536 == 0);
    CN_CHECK(stats.arena_committed == stats.arena_bytes &&
             stats.arena_committed + stats.stack_bytes + stats.image_bytes <= stats.limit);
    CN_CHECK(stats.engine_peak == stats.arena_committed + stats.stack_bytes + stats.image_bytes);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

enum : uint32_t { DURING_CYCLES = 3, DURING_AFTER = 200 };

/* Reads one node and all of them, again and again, while the maintenance task drains and trims a rewrite of every node,
 * and for a while afterwards. Each read gives the rewrite, never a missing or an older value. */
CN_TEST(u_api_engine_read_during_drain)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    static char pad[601];
    static const char text[] = "MATCH (n:R) SET n.pad = $x";
    char one[128], all[128], want[16];
    uint64_t bytes = 0, cap = 0, tasks = 0;
    CN_CHECK(db_open(scratch_path("during"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "UNWIND range(1, 8000) AS i CREATE (:R {k: i})", "");
    for (uint32_t cycle = 0; cycle < DURING_CYCLES && *failed == 0; cycle++) {
        const char letter = (char)('a' + cycle);
        memset(pad, letter, sizeof pad - 1);
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &last_error) == CN_OK);
        CN_CHECK(run_with(stmt, CN_TYPE_STRING, pad) == CN_OK && cn_stmt_close(stmt) == CN_OK);
        snprintf(one, sizeof one, "MATCH (n:R) WHERE n.k = %u RETURN substring(n.pad, 0, 1)", 8000 - cycle);
        snprintf(want, sizeof want, "%c;", letter);
        snprintf(all, sizeof all, "MATCH (n:R) WHERE substring(n.pad, 0, 1) = '%c' RETURN count(n)", letter);
        CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
        for (uint32_t after = 0; after < DURING_AFTER && *failed == 0; after += bytes <= cap) {
            S(conn, one, want);
            if (after % 20 == 0) S(conn, all, "8000;");
            CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
        }
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* The statement fails with code and, when name is set, names that index or constraint. */
static bool refuses(cn_conn conn, const char *text, cn_status code, const char *name)
{
    char seen[65] = {0};
    uint32_t n = 0;
    cn_status status = run(conn, text);
    if (status == code && name == nullptr) return true;
    if (status == code && cn_error_name(&last_error, seen, sizeof seen - 1, &n) == CN_OK && strcmp(seen, name) == 0)
        return true;
    printf("  %s\n  status %u, want %u; name '%s', want '%s': %s\n", text, status, code, seen,
           name != nullptr ? name : "", cn_error_message(&last_error));
    return false;
}
#define F(conn, text, code, name) (*failed |= !refuses(conn, text, code, name))

CN_TEST(u_api_engine_guards)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("guards"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    O(conn, "UNWIND [0,5] AS x WITH x WHERE x <> 0 AND 10 / x > 1 RETURN x", "5;");
    O(conn, "UNWIND [0,5] AS x WITH x WHERE x = 0 OR 10 / x > 1 RETURN x", "0;5;");
    S(conn, "RETURN false AND 1/0 = 1, true OR 1/0 = 1, coalesce(1,1/0)", "f,t,1;");
    S(conn, "UNWIND range(0,2999) AS x WITH x WHERE x = 0 OR 10 / x > 1 RETURN count(*)", "6;");
    S(conn,
      "UNWIND range(0,2999) AS x RETURN count(false AND 1/x = 1), count(true OR 1/x = 1), "
      "sum(coalesce(1,1/x))",
      "3000,3000,3000;");
    S(conn, "RETURN null AND false AND 1/0 = 1, null OR true OR 1/0 = 1, coalesce(null,null)", "f,t,-;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

CN_TEST(u_api_engine_reduce_append)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("reduce_append"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    uint64_t start = cn_test_ms();
    S(conn, "RETURN size(reduce(a = [], i IN range(1,100000) | a + [i]))", "100000;");
    CN_CHECK(!cn_test_timed() || cn_test_ms() - start < 2000);
    start = cn_test_ms();
    S(conn, "RETURN size(reduce(a = [], i IN range(1,100000) | a + ['x' + i]))", "100000;");
    CN_CHECK(!cn_test_timed() || cn_test_ms() - start < 2000);
    S(conn, "RETURN reduce(a = [0], i IN range(1,3) | a + [size(a), i])", "[0,1,1,3,2,5,3];");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

/* The summary of one statement run to its end; zeros if it fails. */
static cn_summary changes(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_summary summary = {.struct_size = sizeof summary};
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return summary;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        while (cn_result_next(result, &batch, nullptr) == CN_OK) cn_batch_release(batch);
        if (cn_result_summary(result, &summary) != CN_OK) summary = (cn_summary){0};
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return summary;
}

CN_TEST(u_api_engine_summary_changes)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("summary_changes"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    cn_summary sum = changes(conn, "CREATE (:A:B {x: 1, y: 2})-[:R {w: 1}]->(:A)");
    CN_CHECK(sum.nodes_created == 2 && sum.relationships_created == 1 && sum.properties_set == 3 &&
             sum.labels_added == 3);
    sum = changes(conn, "MATCH (a:A) SET a.z = 3, a:C REMOVE a:B, a.missing");
    CN_CHECK(sum.properties_set == 2 && sum.labels_added == 2 && sum.labels_removed == 1 && sum.nodes_created == 0);
    sum = changes(conn, "UNWIND range(1, 10) AS i CREATE (:M)-[:L]->(:M)");
    CN_CHECK(sum.nodes_created == 20 && sum.relationships_created == 10);
    sum = changes(conn, "MATCH (n:M) DETACH DELETE n");
    CN_CHECK(sum.nodes_deleted == 20 && sum.relationships_deleted == 10);
    sum = changes(conn, "MATCH (a:A) DETACH DELETE a");
    CN_CHECK(sum.nodes_deleted == 2 && sum.relationships_deleted == 1 && sum.properties_set == 0);
    sum = changes(conn, "RETURN 1");
    CN_CHECK(sum.rows == 1 && sum.nodes_created == 0 && sum.properties_set == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

CN_TEST(u_api_engine_durations)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("durations"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "UNWIND [duration('P1D'),duration('PT1H')] AS v RETURN sum(v), avg(v), -duration('P1D')",
      "P1DT1H,PT12H30M,P-1D;");
    F(conn, "UNWIND [1,duration('P1D')] AS v RETURN avg(v)", CN_ERR_TYPE, nullptr);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

CN_TEST(u_api_engine_property_types)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("property_types"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    F(conn, "CREATE (m:B) CREATE (:A {p: m})", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (n:A)-[r:R]->(:B) SET n.p = r", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE p = (n:A)-[:R]->(:B) SET n.p = p", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (:A {p: {x: 1}})", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (n:A) SET n += {p: {x: 1}}", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (m:B) MERGE (:A {p: m})", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (n:A) SET n = {p: n}", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (n:A) SET n.l = [1, 'a']", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (n:A) SET n.l = [1, null]", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (n:A) SET n['k' + 'x'] = [1, null]", CN_ERR_TYPE, nullptr);
    S(conn, "CREATE (n:A) SET n['k' + 'x'] = 1 RETURN n.kx", "1;");
    F(conn, "CREATE (n:A) SET n.l = [[1]]", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (n:A) SET n.l = [n]", CN_ERR_TYPE, nullptr);
    F(conn, "CREATE (n:A) SET n.l = [date('2020-01-01'),1]", CN_ERR_TYPE, nullptr);
    S(conn, "CREATE (n:A) SET n.l = [1, 2.5] RETURN n.l", "[1.0,2.5];");
    S(conn, "CREATE (n:B) SET n.l = range(1, 2000) + [2.5] RETURN n.l[0], size(n.l)", "1.0,2001;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

/* Indexes and constraints declared, built over existing rows, refused, enforced and dropped. Covers names given or
 * made, IF NOT EXISTS and IF EXISTS, a build inside an explicit transaction, a uniqueness build that meets two owners
 * of one value, uniqueness of one and of two properties on writes, presence rules, which are refused, and indexes and
 * constraints on relationships. */
CN_TEST(u_api_engine_schema)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("schema"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, people, "");
    S(conn, "CREATE INDEX p_name FOR (n:P) ON (n.name)", "");
    F(conn, "CREATE INDEX p_name FOR (n:P) ON (n.age)", CN_ERR_SEMANTIC, "p_name");
    S(conn, "CREATE INDEX p_name IF NOT EXISTS FOR (n:P) ON (n.age)", "");
    S(conn, "CREATE INDEX IF NOT EXISTS FOR (n:P) ON (n.name, n.age)", "");
    S(conn, "DROP INDEX index_P_name_age", "");
    F(conn, "DROP INDEX index_P_name_age", CN_ERR_ENTITY_NOT_FOUND, "index_P_name_age");
    S(conn, "DROP INDEX index_P_name_age IF EXISTS", "");
    F(conn, "CREATE INDEX FOR (n:P) ON (m.name)", CN_ERR_SEMANTIC, nullptr);
    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK);
    F(conn, "CREATE INDEX p_age FOR (n:P) ON (n.age)", CN_ERR_SEMANTIC, nullptr);
    CN_CHECK(cn_rollback(conn) == CN_OK);

    // A uniqueness build meets two owners of one value and fails, naming the constraint.
    S(conn, "CREATE (:P {name: 'Eve', age: 30})", "");
    F(conn, "CREATE CONSTRAINT p_age FOR (n:P) REQUIRE n.age IS UNIQUE", CN_ERR_CONSTRAINT, "p_age");
    CN_CHECK(strstr(cn_error_message(&last_error), "node 1 and node 5") != nullptr);
    S(conn, "MATCH (n:P {name: 'Eve'}) SET n.age = 31", "");
    S(conn, "CREATE CONSTRAINT p_age FOR (n:P) REQUIRE n.age IS UNIQUE", "");
    F(conn, "CREATE (:P {name: 'Fay', age: 35})", CN_ERR_CONSTRAINT, "p_age");
    F(conn, "MATCH (n:P {name: 'Bob'}) SET n.age = 31", CN_ERR_CONSTRAINT, "p_age");
    S(conn, "CREATE (:P {name: 'Fay'})", "");
    F(conn, "CREATE CONSTRAINT p_age_set FOR (n:P) REQUIRE n.age IS NOT NULL", CN_ERR_CONSTRAINT, "p_age_set");
    F(conn, "CREATE CONSTRAINT p_key FOR (n:P) REQUIRE (n.name, n.age) IS NODE KEY", CN_ERR_CONSTRAINT, "p_key");
    S(conn, "MATCH (n:P {name: 'Fay'}) SET n.age = 36", "");
    S(conn, "CREATE CONSTRAINT p_age_set FOR (n:P) REQUIRE n.age IS NOT NULL", "");
    F(conn, "CREATE (:P)", CN_ERR_CONSTRAINT, "p_age_set");
    F(conn, "MATCH (n:P {name: 'Bob'}) REMOVE n.age", CN_ERR_CONSTRAINT, "p_age_set");
    S(conn, "DROP CONSTRAINT p_age_set", "");
    S(conn, "CREATE CONSTRAINT p_key FOR (n:P) REQUIRE (n.name, n.age) IS NODE KEY", "");
    F(conn, "CREATE (:P {age: 90})", CN_ERR_CONSTRAINT, "p_key");
    S(conn, "DROP CONSTRAINT p_key", "");
    S(conn, "DROP CONSTRAINT p_age", "");
    S(conn, "CREATE (:P {name: 'Gus', age: 35})", "");
    S(conn, "MATCH (n:P) WHERE n.age = 35 RETURN n.name", "Cid;Gus;");
    S(conn, "CREATE CONSTRAINT p_pair FOR (n:P) REQUIRE (n.name, n.age) IS UNIQUE", "");
    F(conn, "CREATE (:P {name: 'Gus', age: 35})", CN_ERR_CONSTRAINT, "p_pair");
    S(conn, "CREATE (:P {name: 'Gus', age: 36})", "");

    // Relationships: an index by type, and uniqueness of a relationship property.
    S(conn, "CREATE INDEX k_w FOR ()-[r:K]-() ON (r.w)", "");
    S(conn, "CREATE CONSTRAINT k_w_unique FOR ()-[r:K]->() REQUIRE r.w IS UNIQUE", "");
    F(conn, "MATCH (a {name: 'Gus', age: 36}), (b {name: 'Ann'}) CREATE (a)-[:K {w: 2}]->(b)", CN_ERR_CONSTRAINT,
      "k_w_unique");
    S(conn, "MATCH (a {name: 'Gus', age: 36}), (b {name: 'Ann'}) CREATE (a)-[:K {w: 3}]->(b)", "");
    S(conn, "MATCH ()-[r:K]->() RETURN r.w", "1;2;3;");
    S(conn, "CREATE CONSTRAINT k_req FOR ()-[r:K]->() REQUIRE r.w IS NOT NULL", "");
    F(conn, "CREATE ()-[:K]->()", CN_ERR_CONSTRAINT, "k_req");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* text with each property read of n (n.) turned into one of m (m.). */
static void as_m(const char *text, char *out, size_t cap)
{
    size_t len = 0;
    for (size_t i = 0; text[i] != 0 && len + 1 < cap; i++) {
        bool starts = i == 0 || !(isalnum((unsigned char)text[i - 1]) || text[i - 1] == '_');
        out[len++] = starts && text[i] == 'n' && text[i + 1] == '.' ? 'm' : text[i];
    }
    out[len] = 0;
}

/* The rows of a Scan whose operators read n's properties equal those of the same reads through m. These take one point
 * read per node, from a list that the Scan filled without reading a property. */
static bool scan_reads(cn_conn conn, const char *label, const char *where, const char *items)
{
    static char batched[1024], oracle[1024], m_where[256], m_items[512], want[TEXT_MAX];
    as_m(where, m_where, sizeof m_where);
    as_m(items, m_items, sizeof m_items);
    const char *with = *where != 0 ? "WHERE " : "";
    snprintf(batched, sizeof batched, "MATCH (n%s) %s%s RETURN %s", label, with, where, items);
    snprintf(oracle, sizeof oracle, "MATCH (n%s) WITH collect(n) AS ns UNWIND ns AS m WITH m %s%s RETURN %s", label,
             with, m_where, m_items);
    cn_status status = run(conn, oracle);
    if (status != CN_OK) {
        printf("  %s\n  status %u %s\n", oracle, status, cn_error_message(&last_error));
        return false;
    }
    rows_sort(&got);
    memcpy(want, got.bytes, got.len + 1);
    return gives(conn, batched, want, false);
}

#define R(conn, label, where, items) (*failed |= !scan_reads(conn, label, where, items))

static const char fingerprint[] = "count(*), sum(n.a), sum(n.i * n.a), count(n.b), sum(size(n.b)), max(n.b), "
                                  "sum(size(n.big)), count(n.nosuch), sum(size(n.pad))";

static void scan_reads_all(cn_conn conn, int *failed)
{
    R(conn, ":S", "", fingerprint);
    R(conn, ":S", "n.a > 5000 AND n.b IS NOT NULL", fingerprint);
    R(conn, "", "n.i < 40", "n.i, n.a, n.b, n.big");
    R(conn, ":S", "", "n.i AS i, n.a AS a ORDER BY a DESC, i LIMIT 10");
    R(conn, ":S", "n.i % 50 = 1", "n.i, size(n.big), substring(n.big, 1495)");
    // Bounds that let a cursor pass over base leaves: each side, equality, a float against integers, and a string.
    R(conn, ":S", "n.a < 3000", fingerprint);
    R(conn, ":S", "n.a >= 13000 AND 13500 > n.a", fingerprint);
    R(conn, ":S", "n.a = 4242 AND n.i > 0", fingerprint);
    R(conn, ":S", "n.a <= 2500.5", "count(*), sum(n.a), min(n.a), max(n.a)");
    R(conn, ":S", "n.b > 'v6'", "count(*), max(n.b), min(n.b)");
    R(conn, "", "n.a < 30", "n.i, n.a");
}

/* A node Scan reads the properties that its operators need with one cursor per property (u_api_engine_scan_props).
 * Covers base rows after a drain, undrained versions over them, removed properties, deleted and new nodes, a large
 * value, more properties than one Scan reads, a name that no node has, a label and no label, and a transaction's own
 * writes. Each is compared with one point read per node. */
CN_TEST(u_api_engine_scan_props)
{
    cn_db database;
    cn_conn conn;
    static char text[2048], pad[601], big[1501];
    uint64_t bytes = 0, cap = 0, tasks = 0;
    memset(pad, 'x', sizeof pad - 1);
    memset(big, 'y', sizeof big - 1);
    CN_CHECK(db_open(scratch_path("scan_props"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text, "UNWIND range(1, 7000) AS i CREATE (:S {i: i, a: i * 2, pad: '%s'})", pad);
    S(conn, text, "");
    S(conn, "MATCH (n:S) WHERE n.i % 3 <> 0 SET n.b = 'v' + n.i", "");
    S(conn, "UNWIND range(1, 50) AS i CREATE (:T {i: -i, a: i})", "");
    CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK && (bytes > cap || tasks >= 1));
    while (bytes > cap) {
        cn_test_sleep(10);
        CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK);
    }
    scan_reads_all(conn, failed);
    S(conn, "MATCH (n:S) WHERE n.i % 7 = 0 SET n.a = n.a + 1000", "");
    S(conn, "MATCH (n:S) WHERE n.i % 11 = 0 REMOVE n.b", "");
    S(conn, "MATCH (n:S) WHERE n.i % 13 = 0 DETACH DELETE n", "");
    S(conn, "MATCH (n:S) WHERE n.i % 6 = 0 SET n.b = 'w'", "");
    snprintf(text, sizeof text, "MATCH (n:S) WHERE n.i %% 50 = 1 SET n.big = '%s' + n.i", big);
    S(conn, text, "");
    S(conn, "UNWIND range(7001, 7100) AS i CREATE (:S {i: i, a: i, b: 'new'})", "");
    CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK && bytes > 0);
    scan_reads_all(conn, failed);
    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK);
    S(conn, "MATCH (n:S) WHERE n.i % 5 = 0 SET n.a = -n.a", "");
    S(conn, "MATCH (n:S) WHERE n.i % 17 = 0 REMOVE n.a, n.big", "");
    S(conn, "MATCH (n:S) WHERE n.i % 19 = 0 DETACH DELETE n", "");
    S(conn, "CREATE (:S {i: 9001, a: 1, b: 'txn'})", "");
    scan_reads_all(conn, failed);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    scan_reads_all(conn, failed);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

cn_status api_stmt_plan_has(cn_stmt handle, uint16_t op, bool *out); /* api's test hook */

enum : uint16_t { OP_SEEK = 4 }; /* PLAN_OP_SEEK */

/* The rows of n read through an index Seek on X.k equal those of a filter over every X node, and the Seek ran. */
static bool seek_same(cn_conn conn, const char *where, bool alias)
{
    static char sought[512], oracle[512], m_where[256], want[TEXT_MAX];
    cn_stmt stmt;
    cn_result result;
    bool seeks = false;
    as_m(where, m_where, sizeof m_where);
    if (alias)
        snprintf(sought, sizeof sought, "MATCH (n:X) WITH n AS m WHERE %s RETURN m.i", m_where);
    else
        snprintf(sought, sizeof sought, "MATCH (n:X) WHERE %s RETURN n.i", where);
    snprintf(oracle, sizeof oracle, "MATCH (n:X) WITH collect(n) AS ns UNWIND ns AS m WITH m WHERE %s RETURN m.i",
             m_where);
    cn_status status = run(conn, oracle);
    if (status != CN_OK) {
        printf("  %s\n  status %u %s\n", oracle, status, cn_error_message(&last_error));
        return false;
    }
    rows_sort(&got);
    memcpy(want, got.bytes, got.len + 1);
    status = cn_prepare(conn, CN_LANG_OPENCYPHER, sought, strlen(sought), 0, &stmt, &last_error);
    if (status == CN_OK) status = cn_execute(stmt, &result, &last_error);
    if (status == CN_OK) {
        status = result_text(result, &got);
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (status == CN_OK) status = api_stmt_plan_has(stmt, OP_SEEK, &seeks);
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    if (status == CN_OK) rows_sort(&got);
    if (status == CN_OK && seeks && strcmp(got.bytes, want) == 0) return true;
    printf("  %s\n  status %u %s; seek %d\n  rows %s\n  want %s\n", sought, status, cn_error_message(&last_error),
           seeks, got.bytes, want);
    return false;
}

#define K(conn, where) (*failed |= !seek_same(conn, where, false))

static void seeks_all(cn_conn conn, int *failed)
{
    K(conn, "n.k = 3");
    K(conn, "n.k = 'w'");
    K(conn, "n.k IN [0, 7, 7, null, 7.0, 'w', 41]");
}

/* An index on 6,000 nodes, where the Seek costs less than the Scan, answers as a filter over every node does after each
 * kind of write (u_api_engine_index_writes): CREATE, SET, REMOVE, DELETE, a label added and one removed. The writes are
 * committed and also read inside the writing transaction, with the index built before the rows and after them. */
CN_TEST(u_api_engine_index_writes)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("index_writes"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "UNWIND range(1, 6000) AS i CREATE (:X {i: i, k: i % 1200})", "");
    S(conn, "CREATE INDEX x_k FOR (n:X) ON (n.k)", "");
    CN_CHECK(seek_same(conn, "n.k = 5", true));
    seeks_all(conn, failed);
    S(conn, "UNWIND range(6001, 6300) AS i CREATE (:X {i: i, k: i % 1200})", "");
    S(conn, "CREATE (:X {i: 6301, k: 'w'}), (:Y {i: 6302, k: 3})", "");
    seeks_all(conn, failed);
    S(conn, "MATCH (n:X) WHERE n.i % 4 = 0 SET n.k = n.k + 1", "");
    S(conn, "MATCH (n:X) WHERE n.i = 5 SET n.k = 'w'", "");
    seeks_all(conn, failed);
    S(conn, "MATCH (n:X) WHERE n.i % 6 = 0 REMOVE n.k", "");
    seeks_all(conn, failed);
    S(conn, "MATCH (n:X) WHERE n.i % 9 = 0 DELETE n", "");
    seeks_all(conn, failed);
    S(conn, "MATCH (n:Y) SET n:X", "");
    S(conn, "MATCH (n:X) WHERE n.i % 7 = 0 REMOVE n:X", "");
    seeks_all(conn, failed);
    CN_CHECK(cn_begin(conn, 0, &last_error) == CN_OK);
    S(conn, "CREATE (:X {i: 70, k: 3})", "");
    S(conn, "MATCH (n:X) WHERE n.i = 13 SET n.k = 7", "");
    S(conn, "MATCH (n:X) WHERE n.i = 23 DETACH DELETE n", "");
    seeks_all(conn, failed);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    seeks_all(conn, failed);
    S(conn, "DROP INDEX x_k", "");
    S(conn, "MATCH (n:X) WHERE n.i % 500 = 0 SET n.k = 41", "");
    S(conn, "CREATE INDEX x_k FOR (n:X) ON (n.k)", "");
    seeks_all(conn, failed);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* A kept plan compiles again when an index on what it reads is created or dropped, and only the plan made with the
 * index seeks (u_api_engine_index_plan). */
CN_TEST(u_api_engine_index_plan)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    bool seeks = true;
    static const char text[] = "MATCH (n:P) WHERE n.age = $x RETURN n.name";
    CN_CHECK(db_open(scratch_path("index_plan"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "UNWIND range(1, 6000) AS i CREATE (:P {name: 'p' + i, age: i})", "");
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "30") == CN_OK && strcmp(got.bytes, "p30;") == 0);
    CN_CHECK(compiles_of(stmt) == 1 && api_stmt_plan_has(stmt, OP_SEEK, &seeks) == CN_OK && !seeks);
    S(conn, "CREATE INDEX p_age FOR (n:P) ON (n.age)", "");
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "35") == CN_OK && strcmp(got.bytes, "p35;") == 0);
    CN_CHECK(compiles_of(stmt) == 2 && api_stmt_plan_has(stmt, OP_SEEK, &seeks) == CN_OK && seeks);
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "25") == CN_OK && strcmp(got.bytes, "p25;") == 0);
    CN_CHECK(compiles_of(stmt) == 2);
    S(conn, "DROP INDEX p_age", "");
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "30") == CN_OK && strcmp(got.bytes, "p30;") == 0);
    CN_CHECK(compiles_of(stmt) == 3 && api_stmt_plan_has(stmt, OP_SEEK, &seeks) == CN_OK && !seeks);
    S(conn, "CREATE (a:Person {name: 'Ann'})-[:K]->(), (a)-[:K]->()", "");
    S(conn, "CREATE INDEX person_name FOR (n:Person) ON (n.name)", "");
    S(conn, "MATCH (n:Person {name: 'Ann'})-[]->() RETURN count(*)", "2;");
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* Runs a prepared statement twice, with the rows of each run in one and two. */
static cn_status run_twice(cn_stmt stmt, struct text *one, struct text *two)
{
    cn_result result;
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < 2 && status == CN_OK; i++) {
        status = cn_execute(stmt, &result, &last_error);
        if (status != CN_OK) break;
        status = result_text(result, i == 0 ? one : two);
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    return status;
}

static uint32_t rows_of(const char *rows);
static const char *cell_at(const char *rows, uint32_t row, uint32_t cell, size_t *len);
static bool cell_is(const char *rows, uint32_t row, uint32_t cell, const char *want);

/* EXPLAIN by the cn_prepare flag and by the openCypher keyword gives the same rows, the plan the statement runs: an id
 * equality reads by a Seek, a kept plan explains as the first run did, and an explained write changes nothing
 * (u_api_engine_explain). */
CN_TEST(u_api_engine_explain)
{
    static struct text flagged, worded, again;
    static const char text[] = "MATCH (n) WHERE id(n) = 2 RETURN n.name";
    static const char keyword[] = "  explain\nMATCH (n) WHERE id(n) = 2 RETURN n.name";
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    uint32_t n_cols = 0;
    CN_CHECK(db_open(scratch_path("explain"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, people, "");
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, CN_EXPLAIN, &stmt, &last_error) == CN_OK);
    CN_CHECK(run_twice(stmt, &flagged, &again) == CN_OK && compiles_of(stmt) == 1);
    CN_CHECK(strcmp(flagged.bytes, again.bytes) == 0 && strstr(flagged.bytes, ",Seek,") != nullptr);
    CN_CHECK(strncmp(flagged.bytes, "0,-,Result,", 11) == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, keyword, sizeof keyword - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(run_twice(stmt, &worded, &again) == CN_OK && strcmp(flagged.bytes, worded.bytes) == 0);
    cn_result result;
    CN_CHECK(cn_execute(stmt, &result, &last_error) == CN_OK);
    CN_CHECK(cn_result_column_count(result, &n_cols) == CN_OK && n_cols == 11);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    // A stated grant is the one of the dry run: it is printed in the first row, and every operator has a stage.
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, CN_EXPLAIN, &stmt, &last_error) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_EXPLAIN_GRANT_BYTES, 19 * 65536 + 1) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_EXPLAIN_GRANT_BYTES, 18 * 65536) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_EXPLAIN_GRANT_BYTES, 19 * 65536) == CN_OK);
    CN_CHECK(run_twice(stmt, &flagged, &again) == CN_OK && cell_is(flagged.bytes, 0, 9, "1245184"));
    for (uint32_t row = 0; row < rows_of(flagged.bytes); row++) {
        size_t len = 0;
        const char *stage = cell_at(flagged.bytes, row, 8, &len);
        CN_CHECK(stage != nullptr && len > 0 && isdigit((unsigned char)stage[0]));
        CN_CHECK(row == 0 || cell_is(flagged.bytes, row, 9, "-"));
    }
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    S(conn, text, "Bob;");
    CN_CHECK(run(conn, "EXPLAIN CREATE (:Z)") == CN_OK && strstr(got.bytes, ",Create,") != nullptr);
    S(conn, "MATCH (z:Z) RETURN count(*)", "0;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* The rows of a statement prepared with flags, as text, and its column count. */
static cn_status flagged_text(cn_conn conn, const char *text, uint32_t flags, struct text *out, uint32_t *n_cols)
{
    cn_stmt stmt;
    cn_result result;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), flags, &stmt, &last_error);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, &last_error);
    if (status == CN_OK) {
        status = cn_result_column_count(result, n_cols);
        if (status == CN_OK) status = result_text(result, out);
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The first failure of a statement run to its end, or CN_OK. */
static cn_status failure_of(cn_conn conn, const char *text, uint32_t flags, cn_error *err)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), flags, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, err);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, err)) == CN_OK) cn_batch_release(batch);
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

static uint32_t rows_of(const char *rows)
{
    uint32_t n = 0;
    for (const char *at = rows; (at = strchr(at, ';')) != nullptr; at++) n++;
    return n;
}

/* Whether two row texts agree on the first three cells of every row: id, parent and operator. */
static bool same_heads(const char *one, const char *two)
{
    while (*one != '\0' && *two != '\0') {
        for (uint32_t cell = 0; cell < 3; cell++) {
            size_t n = strcspn(one, ",;"), m = strcspn(two, ",;");
            if (n != m || strncmp(one, two, n) != 0) return false;
            one += n;
            two += m;
            if (*one == ',') one++;
            if (*two == ',') two++;
        }
        one += strcspn(one, ";");
        two += strcspn(two, ";");
        if (*one == ';') one++;
        if (*two == ';') two++;
    }
    return *one == *two;
}

/* Cell number cell of row number row in rows, and its length. */
static const char *cell_at(const char *rows, uint32_t row, uint32_t cell, size_t *len)
{
    for (uint32_t r = 0; r < row && rows != nullptr; r++) {
        rows = strchr(rows, ';');
        if (rows != nullptr) rows++;
    }
    for (uint32_t c = 0; c < cell && rows != nullptr; c++) {
        rows += strcspn(rows, ",;");
        if (*rows == ',') rows++;
    }
    *len = rows == nullptr ? 0 : strcspn(rows, ",;");
    return rows;
}

static bool cell_is(const char *rows, uint32_t row, uint32_t cell, const char *want)
{
    size_t len = 0;
    const char *at = cell_at(rows, row, cell, &len);
    return at != nullptr && strlen(want) == len && strncmp(at, want, len) == 0;
}

static bool cell_int(const char *rows, uint32_t row, uint32_t cell, uint64_t *out)
{
    size_t len = 0;
    const char *at = cell_at(rows, row, cell, &len);
    *out = 0;
    if (at == nullptr || len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)at[i])) return false;
        *out = *out * 10 + (uint64_t)(at[i] - '0');
    }
    return true;
}

/* The first row whose operator is op, or UINT32_MAX. */
static uint32_t find_row(const char *rows, const char *op)
{
    uint32_t n = rows_of(rows);
    for (uint32_t r = 0; r < n; r++)
        if (cell_is(rows, r, 2, op)) return r;
    return UINT32_MAX;
}

/* Rows without counts are null in all eight added cells, and a row with counts has them all. When a row has one child
 * and that child carries counts, the row's rows_in is the child's rows_out. */
static bool counts_consistent(const char *rows)
{
    uint32_t n = rows_of(rows);
    for (uint32_t r = 0; r < n; r++) {
        uint64_t value = 0, rows_in = 0, parent_of = 0;
        uint32_t kids = 0, kid = 0;
        if (!cell_int(rows, r, 8, &rows_in)) {
            for (uint32_t c = 8; c < 16; c++)
                if (!cell_is(rows, r, c, "-")) return false;
            continue;
        }
        for (uint32_t c = 8; c < 16; c++)
            if (!cell_int(rows, r, c, &value)) return false;
        for (uint32_t k = 0; k < n; k++)
            if (cell_int(rows, k, 1, &parent_of) && parent_of == r) {
                kids++;
                kid = k;
            }
        if (kids == 1 && cell_int(rows, kid, 9, &value) && value != rows_in) return false;
    }
    return true;
}

/* PROFILE runs the statement to its end, by the cn_prepare flag and by the leading word (u_api_engine_profile). Its
 * rows are the EXPLAIN rows with the actual figures of each operator, its writes apply, and a runtime error is the same
 * error as without it. */
CN_TEST(u_api_engine_profile)
{
    cn_db database;
    cn_conn conn;
    static struct text explained, profiled, worded, wrote;
    static const char text[] = "MATCH (n:P) RETURN n.name";
    static const char keyword[] = "PROFILE MATCH (n:P) RETURN n.name";
    static const char failing[] = "MATCH (n:P) RETURN 1 / (n.age - n.age)";
    cn_error plain_error, flagged_error;
    cn_status plain, flagged;
    uint32_t n_cols = 0;
    size_t len = 0;
    CN_CHECK(db_open(scratch_path("profile"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run(conn, people) == CN_OK);
    CN_CHECK(flagged_text(conn, text, CN_EXPLAIN, &explained, &n_cols) == CN_OK && n_cols == 11);
    CN_CHECK(flagged_text(conn, text, CN_PROFILE, &profiled, &n_cols) == CN_OK && n_cols == 17);
    CN_CHECK(same_heads(explained.bytes, profiled.bytes) && rows_of(profiled.bytes) == rows_of(explained.bytes));
    CN_CHECK(cell_is(profiled.bytes, 0, 2, "Result") && cell_is(profiled.bytes, 0, 9, "3"));
    CN_CHECK(cell_is(profiled.bytes, rows_of(profiled.bytes) - 1, 9, "3"));
    const char *cpu = cell_at(profiled.bytes, 0, 11, &len);
    CN_CHECK(cpu != nullptr && len > 0 && isdigit((unsigned char)cpu[0]));
    CN_CHECK(strstr(profiled.bytes, "Ann") == nullptr && strstr(profiled.bytes, "Bob") == nullptr);
    CN_CHECK(flagged_text(conn, keyword, 0, &worded, &n_cols) == CN_OK && n_cols == 17);
    CN_CHECK(same_heads(profiled.bytes, worded.bytes) && rows_of(worded.bytes) == rows_of(profiled.bytes));
    CN_CHECK(flagged_text(conn, "CREATE (:Z)", CN_PROFILE, &wrote, &n_cols) == CN_OK && n_cols == 17);
    CN_CHECK(strstr(wrote.bytes, ",Create,") != nullptr);
    CN_CHECK(run(conn, "MATCH (z:Z) RETURN count(*)") == CN_OK && strcmp(got.bytes, "1;") == 0);
    CN_CHECK(run(conn, "PROFILE CREATE (:Z)") == CN_OK && strstr(got.bytes, ",Create,") != nullptr);
    CN_CHECK(run(conn, "MATCH (z:Z) RETURN count(*)") == CN_OK && strcmp(got.bytes, "2;") == 0);
    // A sort past its grant writes its runs to temp and reads them back. The bytes are on its own row.
    CN_CHECK(flagged_text(conn,
                          "UNWIND range(1, 600000) AS x RETURN x, 'some padding of the row to fill the sort' AS p "
                          "ORDER BY -x",
                          CN_PROFILE, &wrote, &n_cols) == CN_OK);
    uint64_t sort_written = 0, sort_read = 0;
    const uint32_t sort_row = find_row(wrote.bytes, "Sort");
    CN_CHECK(sort_row != UINT32_MAX && cell_int(wrote.bytes, sort_row, 13, &sort_written) &&
             cell_int(wrote.bytes, sort_row, 14, &sort_read) && sort_written > 0 && sort_read > 0);
    plain = failure_of(conn, failing, 0, &plain_error);
    flagged = failure_of(conn, failing, CN_PROFILE, &flagged_error);
    CN_CHECK(plain != CN_OK && plain == flagged && cn_error_detail(&plain_error) == cn_error_detail(&flagged_error));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* PROFILE of a join and of a union (u_api_engine_profile_join): the counts are on every operator that ran, in the root
 * frame and in the sub-plan frames, and are consistent across the plan. The join's and the union's own rows carry the
 * rows that they produced. */
CN_TEST(u_api_engine_profile_join)
{
    cn_db database;
    cn_conn conn;
    static struct text joined, merged;
    static const char join[] = "MATCH (a:A), (b:B) WHERE a.k = b.k RETURN a.k, b.k";
    static const char union_all[] = "MATCH (a:A) RETURN a.k AS k UNION ALL MATCH (b:B) RETURN b.k AS k";
    uint32_t n_cols = 0, row = 0;
    uint64_t value = 0;
    CN_CHECK(db_open(scratch_path("profile_join"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(
        run(conn, "CREATE (:A {k: 1}), (:A {k: 1}), (:A {k: 2}), (:A {k: 3}), (:B {k: 1}), (:B {k: 2}), (:B {k: 2})") ==
        CN_OK);
    CN_CHECK(flagged_text(conn, join, CN_PROFILE, &joined, &n_cols) == CN_OK && n_cols == 17);
    CN_CHECK(counts_consistent(joined.bytes));
    row = find_row(joined.bytes, "HashJoin");
    CN_CHECK(row != UINT32_MAX && cell_int(joined.bytes, row, 9, &value) && value == 4);
    uint32_t scans = 0, counted = 0;
    for (uint32_t r = 0; r < rows_of(joined.bytes); r++)
        if (cell_is(joined.bytes, r, 2, "Scan")) {
            scans++;
            if (cell_int(joined.bytes, r, 9, &value)) {
                counted++;
                CN_CHECK(value == 3 || value == 4);
            }
        }
    CN_CHECK(scans == 2 && counted == 2);
    row = find_row(joined.bytes, "Result");
    CN_CHECK(row != UINT32_MAX && cell_int(joined.bytes, row, 9, &value) && value == 4);
    CN_CHECK(flagged_text(conn, union_all, CN_PROFILE, &merged, &n_cols) == CN_OK && n_cols == 17);
    CN_CHECK(counts_consistent(merged.bytes));
    row = find_row(merged.bytes, "Union");
    CN_CHECK(row != UINT32_MAX && cell_int(merged.bytes, row, 9, &value) && value == 7);
    row = find_row(merged.bytes, "Result");
    CN_CHECK(row != UINT32_MAX && cell_int(merged.bytes, row, 9, &value) && value == 7);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* Uniqueness holds between two writes of one statement and of one transaction, where the failed one leaves its
 * transaction abort-only. It also holds between two transactions that each wrote the value before either committed: the
 * second conflicts, and its retry after the commit fails on the constraint (u_api_engine_unique_writers). */
CN_TEST(u_api_engine_unique_writers)
{
    cn_db database;
    cn_conn one, two;
    CN_CHECK(db_open(scratch_path("unique_writers"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &one, nullptr) == CN_OK && cn_connect(database, &two, nullptr) == CN_OK);
    S(one, "CREATE CONSTRAINT u_v FOR (n:U) REQUIRE n.v IS UNIQUE", "");
    F(one, "CREATE (:U {v: 1}), (:U {v: 1})", CN_ERR_CONSTRAINT, "u_v");
    F(one, "UNWIND [2, 3, 2] AS v CREATE (:U {v: v})", CN_ERR_CONSTRAINT, "u_v");
    CN_CHECK(cn_begin(one, 0, &last_error) == CN_OK);
    S(one, "CREATE (:U {v: 4})", "");
    F(one, "CREATE (:U {v: 4})", CN_ERR_CONSTRAINT, "u_v");
    F(one, "CREATE (:U {v: 9})", CN_ERR_TXN_ABORTED, nullptr);
    CN_CHECK(cn_rollback(one) == CN_OK);
    CN_CHECK(cn_begin(one, 0, &last_error) == CN_OK);
    S(one, "CREATE (:U {v: 4})", "");
    S(one, "MATCH (n:U {v: 4}) SET n.v = 5", "");
    S(one, "CREATE (:U {v: 4})", "");
    CN_CHECK(cn_commit(one, nullptr, &last_error) == CN_OK);
    S(one, "MATCH (n:U) RETURN n.v", "4;5;");
    CN_CHECK(cn_begin(one, 0, &last_error) == CN_OK && cn_begin(two, 0, &last_error) == CN_OK);
    S(one, "CREATE (:U {v: 6})", "");
    // The other writer's version is active, so this is a conflict (07-mvcc.md, the KS_KEY rule). Its retry after the
    // commit meets the committed value.
    F(two, "CREATE (:U {v: 6})", CN_ERR_CONFLICT, nullptr);
    CN_CHECK(cn_error_retryable(&last_error) == 1);
    CN_CHECK(cn_rollback(two) == CN_OK && cn_commit(one, nullptr, &last_error) == CN_OK);
    F(two, "CREATE (:U {v: 6})", CN_ERR_CONSTRAINT, "u_v");
    CN_CHECK(cn_error_retryable(&last_error) == 0);
    S(one, "MATCH (n:U) RETURN n.v", "4;5;6;");
    CN_CHECK(cn_disconnect(one) == CN_OK && cn_disconnect(two) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* The statement gives these rows, in any order, and its plan holds a Seek. */
static bool gives_seek(cn_conn conn, const char *text, const char *rows)
{
    cn_stmt stmt;
    cn_result result;
    bool seeks = false;
    got.len = 0;
    got.bytes[0] = 0;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &last_error);
    if (status != CN_OK) return printf("  %s\n  prepare %u\n", text, status), false;
    status = cn_execute(stmt, &result, &last_error);
    if (status == CN_OK) {
        status = result_text(result, &got);
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (status == CN_OK) status = api_stmt_plan_has(stmt, OP_SEEK, &seeks);
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    if (status == CN_OK) rows_sort(&got);
    if (status == CN_OK && seeks && strcmp(got.bytes, rows) == 0) return true;
    printf("  %s\n  status %u %s; seek %d\n  rows %s\n  want %s\n", text, status, cn_error_message(&last_error), seeks,
           got.bytes, rows);
    return false;
}

#define G(conn, text, rows) (*failed |= !gives_seek(conn, text, rows))

CN_TEST(u_api_engine_index_agrees)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("index_agrees"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn,
      "UNWIND [0.0, -0.0, 0, 0/0.0, 9007199254740993, -9223372036854775807 - 1, [1,2], [], 1.0, 1] "
      "AS v CREATE (:A {v: v})",
      "");
    S(conn, "UNWIND range(1, 6000) AS i CREATE (:A)", "");
    static const char *const predicates[][2] = {{"= 0", "3;"},
                                                {"= 0.0", "3;"},
                                                {"= 1", "2;"},
                                                {"= 9007199254740992.0", "0;"},
                                                {"< -9223372036854775806", "1;"},
                                                {"= 0/0.0", "0;"},
                                                {"IN [[1, null]]", "0;"},
                                                {"> []", "1;"},
                                                {">= 0", "6;"}};
    for (uint32_t pass = 0; pass < 2; pass++) {
        if (pass) S(conn, "CREATE INDEX a_v FOR (n:A) ON (n.v)", "");
        for (size_t i = 0; i < sizeof predicates / sizeof predicates[0]; i++) {
            char query[160];
            snprintf(query, sizeof query, "MATCH (n:A) WHERE n.v %s RETURN count(*)", predicates[i][0]);
            if (pass && i < 4)
                G(conn, query, predicates[i][1]);
            else
                S(conn, query, predicates[i][1]);
        }
    }
    G(conn, "MATCH (n:A {v: 1}) RETURN n.v", "1;1.0;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

CN_TEST(u_api_engine_path_edges)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("path_edges"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "CREATE ({id: 1})-[:R]->({id: 2}), (c {id: 3})-[:R]->(c)", "");
    S(conn, "MATCH ()-[r]->() WITH r MATCH (x)-[r]-(x) RETURN count(*)", "1;");
    S(conn, "MATCH (a)-[*4294967297]->(b) RETURN count(*)", "0;");
    S(conn, "MATCH p = shortestPath((a {id:1})-[*0..]-(b {id:1})) RETURN length(p)", "0;");
    S(conn, "MATCH p = shortestPath((a {id:1})-[*]-(b {id:1})) RETURN length(p)", "");
    S(conn, "MATCH (n {id:3})-[r*]-(m) RETURN count(*)", "1;");
    S(conn, "MATCH (a {id:1}), (b {id:2}) CREATE (a)-[:X]->()-[:X]->(b)", "");
    S(conn, "MATCH p = shortestPath((a {id:1})-[*]->(b {id:2})) WHERE length(p) > 1 RETURN length(p)", "2;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

CN_TEST(u_api_engine_rerun_fresh)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("rerun_fresh"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    cn_stmt stmt;
    cn_result result;
    const char *query = "UNWIND range(1, 5) AS i RETURN i ORDER BY i SKIP $x LIMIT 2";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "0") == CN_OK && !strcmp(got.bytes, "1;2;"));
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "3") == CN_OK && !strcmp(got.bytes, "4;5;"));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    S(conn, "WITH rand() AS a, rand() AS b RETURN a <> b", "t;");
    query = "RETURN toString(datetime()), datetime() = datetime()";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK);
    char first[128];
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && result_text(result, &got) == CN_OK);
        CN_CHECK(cn_result_close(result) == CN_OK && strstr(got.bytes, ",t;") && got.len < sizeof first);
        if (i)
            CN_CHECK(strcmp(first, got.bytes) != 0);
        else {
            memcpy(first, got.bytes, got.len + 1);
            cn_test_sleep(2);
        }
    }
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

CN_TEST(u_api_engine_unique_merge)
{
    cn_db database;
    cn_conn one, two;
    CN_CHECK(db_open(scratch_path("unique_merge"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &one, nullptr) == CN_OK && cn_connect(database, &two, nullptr) == CN_OK);
    S(one, "CREATE CONSTRAINT u_v FOR (n:U) REQUIRE n.v IS UNIQUE", "");
    S(one, "CREATE CONSTRAINT u_ab FOR (n:U) REQUIRE (n.a, n.b) IS UNIQUE", "");
    for (uint32_t i = 0; i < 2; i++) {
        const char *merge = i ? "MERGE (:U {a: 1, b: 2})" : "MERGE (:U {v: 7})";
        CN_CHECK(cn_begin(one, 0, nullptr) == CN_OK);
        S(one, merge, "");
        CN_CHECK(cn_begin(two, 0, nullptr) == CN_OK);
        F(two, merge, CN_ERR_CONFLICT, nullptr);
        CN_CHECK(cn_rollback(two) == CN_OK && cn_commit(one, nullptr, nullptr) == CN_OK);
        S(two, merge, "");
    }
    S(one, "MATCH (n:U {v: 7}) RETURN count(n)", "1;");
    S(one, "MATCH (n:U {a: 1, b: 2}) RETURN count(n)", "1;");
    CN_CHECK(cn_disconnect(one) == CN_OK && cn_disconnect(two) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

CN_TEST(u_api_engine_in_parameters)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("in_parameters"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "CREATE (:L {v: 5}), (:L {v: 100001})", "");
    S(conn, "CREATE INDEX l_v FOR (n:L) ON (n.v)", "");
    static char list[700010];
    static const char *const queries[] = {"RETURN 100001 IN $x, 5 IN $x", "MATCH (n:L) WHERE n.v IN $x RETURN n.v"};
    for (uint32_t i = 0; i < 2; i++) {
        cn_stmt stmt;
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, queries[i], strlen(queries[i]), 0, &stmt, nullptr) == CN_OK);
        for (uint32_t n = 200; n <= 100000; n *= 500) {
            size_t len = 1;
            list[0] = '[';
            for (uint32_t j = 1; j <= n; j++) len += (size_t)snprintf(list + len, sizeof list - len, "%u,", j);
            memcpy(list + len, "null]", 6);
            CN_CHECK(run_with(stmt, CN_TYPE_JSON, list) == CN_OK && !strcmp(got.bytes, i ? "5;" : "-,t;"));
        }
        CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(db_path));
}

/* id(n) IN a list and elementId(n) = a value read nodes with a Seek on KS_NODE (u_api_engine_id_seek). Covers repeated,
 * null, float, string and missing items, a label that the node lacks, an element id that is malformed or of another
 * graph, a parameter, and an element id compared with id(n). */
CN_TEST(u_api_engine_id_seek)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    bool seeks = false;
    static const char text[] = "MATCH (n) WHERE elementId(n) = $x RETURN n.name";
    CN_CHECK(db_open(scratch_path("id_seek"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, people, "");
    G(conn, "MATCH (n) WHERE id(n) IN [3, 1, 3, null, 2.0, 'x', 99] RETURN n.name", "Ann;Bob;Cid;");
    G(conn, "MATCH (n:P) WHERE id(n) IN [1, 4] RETURN n.name", "Ann;");
    G(conn, "MATCH (n) WHERE id(n) IN [] RETURN n.name", "");
    S(conn, "MATCH (n) WHERE id(n) = 2 RETURN elementId(n)", "n1:2;");
    G(conn, "MATCH (n) WHERE elementId(n) = 'n1:2' RETURN n.name", "Bob;");
    G(conn, "MATCH (n:Q) WHERE 'n1:4' = elementId(n) RETURN n.name", "Dan;");
    G(conn, "MATCH (n) WHERE elementId(n) = 'n7:2' RETURN n.name", "");
    G(conn, "MATCH (n) WHERE elementId(n) = 'n1:2x' RETURN n.name", "");
    G(conn, "MATCH (n) WHERE id(n) = 'n1:2' RETURN n.name", "");
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_STRING, "n1:3") == CN_OK && strcmp(got.bytes, "Cid;") == 0);
    CN_CHECK(api_stmt_plan_has(stmt, OP_SEEK, &seeks) == CN_OK && seeks);
    CN_CHECK(run_with(stmt, CN_TYPE_STRING, "n1:99999999999999999999") == CN_OK && got.len == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

static const char persons_csv[] = "id,name,age\n1,Ann,30\n2,Bob,25\n3,Cid,35\n";
static const char knows_csv[] = "src,dst,since\n1,2,2020\n2,3,2021\n";
static char granted_dir[CN_TEST_PATH], outside_dir[CN_TEST_PATH], copy_text[TEXT_MAX];

static cn_status db_open_granted(const char *path, cn_db *out)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 64ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    return cn_open(path, strlen(path), &options, out, &last_error);
}

static bool write_text(const char *path, const char *bytes)
{
    FILE *file = fopen(path, "wb");
    if (file == nullptr) return false;
    const size_t n = strlen(bytes);
    const bool wrote = fwrite(bytes, 1, n, file) == n;
    return fclose(file) == 0 && wrote;
}

/* Two directories: the granted one with the two files, and one outside the grant with a copy of persons. */
static bool copy_files(void)
{
    char path[CN_TEST_PATH];
    cn_test_mkdir(CN_SCRATCH_DIR);
    snprintf(granted_dir, sizeof granted_dir, "%s/copy_%lu", CN_SCRATCH_DIR, cn_test_pid());
    snprintf(outside_dir, sizeof outside_dir, "%s/copy_%lu_out", CN_SCRATCH_DIR, cn_test_pid());
    cn_test_mkdir(granted_dir);
    cn_test_mkdir(outside_dir);
    snprintf(path, sizeof path, "%s/persons.csv", granted_dir);
    if (!write_text(path, persons_csv)) return false;
    snprintf(path, sizeof path, "%s/knows.csv", granted_dir);
    if (!write_text(path, knows_csv)) return false;
    snprintf(path, sizeof path, "%s/persons.csv", outside_dir);
    return write_text(path, persons_csv);
}

static void copy_files_remove(void)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/persons.csv", granted_dir);
    cn_test_remove(path);
    snprintf(path, sizeof path, "%s/knows.csv", granted_dir);
    cn_test_remove(path);
    snprintf(path, sizeof path, "%s/persons.csv", outside_dir);
    cn_test_remove(path);
    cn_test_rmdir(granted_dir);
    cn_test_rmdir(outside_dir);
}

static const char *copy_both(void)
{
    snprintf(copy_text, sizeof copy_text,
             "COPY Person FROM '%s/persons.csv' {key: 'id', header: true}, "
             "KNOWS FROM '%s/knows.csv' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', "
             "header: true}",
             granted_dir, granted_dir);
    return copy_text;
}

/* COPY through the C API under a granted directory (u_api_copy_from). One statement with a node item and a relationship
 * item gives the result row and the graph. A second COPY into the loaded graph, a file outside the grant, a missing
 * file and a label column that the file lacks each fail and load nothing. */
CN_TEST(u_api_copy_from)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(copy_files());
    CN_CHECK(db_open_granted(scratch_path("copy_from"), &database) == CN_OK);
    CN_CHECK(cn_fs_grant(database, granted_dir, strlen(granted_dir), CN_FS_READ, &last_error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_fs_grant(database, granted_dir, strlen(granted_dir), 0, &last_error) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_fs_revoke_all(database) == CN_OK);
    CN_CHECK(run(conn, copy_both()) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(cn_fs_grant(database, granted_dir, strlen(granted_dir), CN_FS_READ, &last_error) == CN_OK);
    cn_status copied = run(conn, copy_both());
    CN_CHECK(copied == CN_OK && strcmp(got.bytes, "5,3,2,0,0,0,0;") == 0);
    S(conn, "MATCH (n:Person) RETURN count(*)", "3;");
    S(conn, "MATCH ()-[r:KNOWS]->() RETURN count(*)", "2;");
    S(conn, "MATCH (n:Person {id: 2}) RETURN n.name", "Bob;");
    S(conn, "MATCH (a)-[r:KNOWS]->(b) RETURN a.id, r.since, b.id", "1,2020,2;2,2021,3;");
    S(conn, "MATCH (a:Person {id: 1})-[:KNOWS]->(b) RETURN b.name", "Bob;");
    CN_CHECK(run(conn, copy_both()) == CN_ERR_CONSTRAINT);
    S(conn, "MATCH (n) RETURN count(*)", "3;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));

    CN_CHECK(cn_fs_revoke_all(database) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_fs_grant(database, granted_dir, strlen(granted_dir), CN_FS_READ, &last_error) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(db_open_granted(scratch_path("copy_from_refused"), &database) == CN_OK);
    CN_CHECK(cn_fs_grant(database, granted_dir, strlen(granted_dir), CN_FS_READ, &last_error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s/persons.csv' {key: 'id', header: true}", outside_dir);
    CN_CHECK(run(conn, copy_text) == CN_ERR_FILE_ACCESS_DENIED);
    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s/nope.csv' {key: 'id', header: true}", granted_dir);
    CN_CHECK(run(conn, copy_text) != CN_OK);
    snprintf(copy_text, sizeof copy_text,
             "COPY Person FROM '%s/persons.csv' {key: 'id', header: true, label_column: 'nope'}", granted_dir);
    CN_CHECK(run(conn, copy_text) == CN_ERR_SEMANTIC && strstr(cn_error_message(&last_error), "nope") != nullptr);
    S(conn, "MATCH (n) RETURN count(*)", "0;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
    copy_files_remove();
}

static const char dated_csv[] = "id,name,born\n1,Ann,1990-05-17\n2,Bob,1992-03-01\n3,Cid,1988-11-30\n";

/* COPY with types through the C API (u_api_copy_types): a DATE column loads as dates, which a comparison with date()
 * counts; an unknown type name is CN_ERR_SEMANTIC and an unknown column fails as for properties, each loading nothing.
 */
CN_TEST(u_api_copy_types)
{
    cn_db database;
    cn_conn conn;
    char path[CN_TEST_PATH];
    CN_CHECK(copy_files());
    snprintf(path, sizeof path, "%s/dated.csv", granted_dir);
    CN_CHECK(write_text(path, dated_csv));
    CN_CHECK(db_open_granted(scratch_path("copy_types"), &database) == CN_OK);
    CN_CHECK(cn_fs_grant(database, granted_dir, strlen(granted_dir), CN_FS_READ, &last_error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(copy_text, sizeof copy_text,
             "COPY Person FROM '%s' {key: 'id', header: true, types: {born: 'DATE', id: 'INTEGER'}}", path);
    CN_CHECK(run(conn, copy_text) == CN_OK);
    S(conn, "MATCH (p:Person) WHERE p.born < date('1991-01-01') RETURN count(*)", "2;");
    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s' {key: 'id', header: true, types: {born: 'NOPE'}}",
             path);
    CN_CHECK(run(conn, copy_text) == CN_ERR_SEMANTIC);
    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s' {key: 'id', header: true, properties: {missing: 'x'}}",
             path);
    cn_status unknown = run(conn, copy_text);
    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s' {key: 'id', header: true, types: {missing: 'DATE'}}",
             path);
    CN_CHECK(unknown != CN_OK && run(conn, copy_text) == unknown);
    S(conn, "MATCH (n) RETURN count(*)", "3;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
    cn_test_remove(path);
    copy_files_remove();
}

static const char dup_csv[] = "id,name,age\n1,Ann,30\n2,Bob,40\n1,Ann2,31\n3,Cid,50\n1,Ann3,32\n";

/* COPY with duplicates through the C API (u_api_copy_duplicates): first keeps the first row of a repeated key, and last
 * keeps the last one. The result row counts the dropped rows, and the kept properties read back by MATCH. */
CN_TEST(u_api_copy_duplicates)
{
    cn_db database;
    cn_conn conn;
    char path[CN_TEST_PATH];
    CN_CHECK(copy_files());
    snprintf(path, sizeof path, "%s/dups.csv", granted_dir);
    CN_CHECK(write_text(path, dup_csv));
    CN_CHECK(db_open_granted(scratch_path("copy_dups"), &database) == CN_OK);
    CN_CHECK(cn_fs_grant(database, granted_dir, strlen(granted_dir), CN_FS_READ, &last_error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(copy_text, sizeof copy_text,
             "COPY Person FROM '%s' {key: 'id', header: true} OPTIONS {duplicates: 'first'}", path);
    S(conn, copy_text, "5,3,0,0,0,2,0;");
    snprintf(copy_text, sizeof copy_text, "COPY Pal FROM '%s' {key: 'id', header: true} OPTIONS {duplicates: 'last'}",
             path);
    S(conn, copy_text, "5,3,0,0,0,2,0;");
    S(conn, "MATCH (p:Person {id: 1}) RETURN p.name, p.age", "Ann,30;");
    S(conn, "MATCH (p:Pal {id: 1}) RETURN p.name, p.age", "Ann3,32;");
    S(conn, "MATCH (n) RETURN count(*)", "6;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
    cn_test_remove(path);
    copy_files_remove();
}

static const char kinds_csv[] = "id,name,kind\n1,Ann,A\n2,Bob,B\n3,Cid,A\n4,Dan,B\n5,Eve,A\n";
static const char typed_csv[] = "src,dst,t\n1,2,X\n2,3,Y\n1,3,X\n";

/* Running text fails with CN_ERR_SEMANTIC, and its message names word. */
static bool semantic_names(cn_conn conn, const char *text, const char *word)
{
    return run(conn, text) == CN_ERR_SEMANTIC && strstr(cn_error_message(&last_error), word) != nullptr;
}

/* COPY with label_column and type_column through the C API (u_api_copy_name_columns): a node column gives the labels of
 * its rows, and a relationship column gives the types. Each name that the statement cannot take fails as a semantic
 * error and loads nothing. */
CN_TEST(u_api_copy_name_columns)
{
    cn_db database;
    cn_conn conn;
    char kinds[CN_TEST_PATH], typed[CN_TEST_PATH];
    CN_CHECK(copy_files());
    snprintf(kinds, sizeof kinds, "%s/kinds.csv", granted_dir);
    snprintf(typed, sizeof typed, "%s/typed.csv", granted_dir);
    CN_CHECK(write_text(kinds, kinds_csv) && write_text(typed, typed_csv));
    CN_CHECK(db_open_granted(scratch_path("copy_names"), &database) == CN_OK);
    CN_CHECK(cn_fs_grant(database, granted_dir, strlen(granted_dir), CN_FS_READ, &last_error) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(copy_text, sizeof copy_text,
             "COPY Person FROM '%s' {key: 'id', header: true, label_column: 'kind'}, "
             "_ FROM '%s' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', header: true, "
             "type_column: 't'}",
             kinds, typed);
    S(conn, copy_text, "8,5,3,0,0,0,0;");
    S(conn, "MATCH (n:Person) RETURN count(*)", "5;");
    S(conn, "MATCH (n:A) RETURN count(*)", "3;");
    S(conn, "MATCH (n:B) RETURN count(*)", "2;");
    S(conn, "MATCH (n:B {id: 4}) RETURN n.name", "Dan;");
    S(conn, "MATCH (n:A) WHERE n.kind IS NULL RETURN count(*)", "3;");
    S(conn, "MATCH ()-[r:X]->() RETURN count(*)", "2;");
    S(conn, "MATCH ()-[r:Y]->() RETURN count(*)", "1;");
    S(conn, "MATCH (a)-[r:Y]->(b) RETURN a.id, b.id", "2,3;");

    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s' {key: 'id', header: true, label_column: 'nope'}",
             kinds);
    CN_CHECK(semantic_names(conn, copy_text, "'nope'"));
    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s' {key: 'id', header: true, label_column: 'id'}", kinds);
    CN_CHECK(semantic_names(conn, copy_text, "'id'"));
    snprintf(copy_text, sizeof copy_text,
             "COPY Person FROM '%s' {key: 'id', header: true, label_column: 'kind', properties: {kind: 'k'}}", kinds);
    CN_CHECK(semantic_names(conn, copy_text, "'kind'"));
    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s' {key: 'id', header: true, label_column: 5}", kinds);
    CN_CHECK(semantic_names(conn, copy_text, "label_column"));
    snprintf(copy_text, sizeof copy_text, "COPY Person FROM '%s' {key: 'id', header: true, type_column: 'kind'}",
             kinds);
    CN_CHECK(semantic_names(conn, copy_text, "type_column"));
    snprintf(copy_text, sizeof copy_text,
             "COPY X FROM '%s' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', header: true, "
             "type_column: 't'}",
             typed);
    CN_CHECK(semantic_names(conn, copy_text, "type_column"));
    snprintf(copy_text, sizeof copy_text,
             "COPY _ FROM '%s' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', header: true}",
             typed);
    CN_CHECK(semantic_names(conn, copy_text, "type_column"));
    snprintf(copy_text, sizeof copy_text,
             "COPY _ FROM '%s' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', header: true, "
             "label_column: 't'}",
             typed);
    CN_CHECK(semantic_names(conn, copy_text, "label_column"));
    S(conn, "MATCH (n) RETURN count(*)", "5;");
    S(conn, "MATCH ()-[r]->() RETURN count(*)", "3;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
    cn_test_remove(kinds);
    cn_test_remove(typed);
    copy_files_remove();
}

static cn_status open_1gib(const char *path, cn_db *out)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 1ull << 30,
                               .threads = 2};
    return cn_open(path, strlen(path), &options, out, &last_error);
}

/* Two databases open in one process at once, each with its own statements. They are reopened in either order, and a
 * third is opened while the second stays open. */
CN_TEST(u_api_engine_two_databases)
{
    static char path_a[CN_TEST_PATH], path_b[CN_TEST_PATH], path_c[CN_TEST_PATH];
    cn_db a, b, c;
    cn_conn conn_a, conn_b, conn_c;
    snprintf(path_a, sizeof path_a, "%s", scratch_path("two_a"));
    snprintf(path_b, sizeof path_b, "%s", scratch_path("two_b"));
    snprintf(path_c, sizeof path_c, "%s", scratch_path("two_c"));
    CN_CHECK(open_1gib(path_a, &a) == CN_OK);
    CN_CHECK(open_1gib(path_b, &b) == CN_OK);
    CN_CHECK(cn_connect(a, &conn_a, nullptr) == CN_OK && cn_connect(b, &conn_b, nullptr) == CN_OK);
    S(conn_a, "CREATE (:A {v: 1})", "");
    S(conn_b, "CREATE (:B {v: 1}), (:B {v: 2})", "");
    static const char text[] = "RETURN size($x)";
    char large[3001];
    memset(large, 'x', sizeof large - 1);
    large[sizeof large - 1] = 0;
    cn_stmt stmt;
    CN_CHECK(cn_prepare(conn_b, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_STRING, large) == CN_OK && strcmp(got.bytes, "3000;") == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    S(conn_a, "MATCH (n) RETURN count(*)", "1;");
    S(conn_b, "MATCH (n) RETURN count(*)", "2;");
    CN_CHECK(cn_disconnect(conn_a) == CN_OK && cn_disconnect(conn_b) == CN_OK);
    CN_CHECK(cn_close(a) == CN_OK && cn_close(b) == CN_OK);

    CN_CHECK(open_1gib(path_a, &a) == CN_OK);
    CN_CHECK(open_1gib(path_b, &b) == CN_OK);
    CN_CHECK(cn_connect(a, &conn_a, nullptr) == CN_OK && cn_connect(b, &conn_b, nullptr) == CN_OK);
    S(conn_a, "MATCH (n) RETURN count(*)", "1;");
    S(conn_b, "MATCH (n) RETURN count(*)", "2;");
    CN_CHECK(cn_disconnect(conn_b) == CN_OK && cn_close(b) == CN_OK);
    CN_CHECK(cn_disconnect(conn_a) == CN_OK && cn_close(a) == CN_OK);

    CN_CHECK(open_1gib(path_a, &a) == CN_OK);
    CN_CHECK(open_1gib(path_b, &b) == CN_OK);
    CN_CHECK(cn_connect(a, &conn_a, nullptr) == CN_OK && cn_connect(b, &conn_b, nullptr) == CN_OK);
    CN_CHECK(cn_disconnect(conn_a) == CN_OK && cn_close(a) == CN_OK);
    CN_CHECK(open_1gib(path_c, &c) == CN_OK);
    CN_CHECK(cn_connect(c, &conn_c, nullptr) == CN_OK);
    S(conn_c, "CREATE (:C {v: 3})", "");
    S(conn_c, "MATCH (n) RETURN count(*)", "1;");
    S(conn_b, "MATCH (n) RETURN count(*)", "2;");
    CN_CHECK(cn_disconnect(conn_c) == CN_OK && cn_close(c) == CN_OK);
    CN_CHECK(cn_disconnect(conn_b) == CN_OK && cn_close(b) == CN_OK);
    CN_CHECK(cn_test_remove(path_a));
    CN_CHECK(cn_test_remove(path_b));
    CN_CHECK(cn_test_remove(path_c));
}

CN_TEST(u_api_engine_many_databases)
{
    enum { HELD = 32 };
    cn_db held[HELD], extra;
    cn_conn conn;
    const cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options};
    for (uint32_t i = 0; i < HELD; i++) CN_CHECK(cn_open(nullptr, 0, &options, &held[i], &last_error) == CN_OK);
    CN_CHECK(cn_connect(held[HELD - 1], &conn, nullptr) == CN_OK);
    CN_CHECK(cn_open(nullptr, 0, &options, &extra, &last_error) == CN_ERR_BUSY);
    CN_CHECK(strstr(cn_error_message(&last_error), "close a database first") != nullptr);
    S(conn, "RETURN 1", "1;");
    CN_CHECK(cn_close(held[0]) == CN_OK && cn_open(nullptr, 0, &options, &extra, &last_error) == CN_OK);
    CN_CHECK(cn_close(extra) == CN_OK);
    for (uint32_t i = 1; i < HELD; i++) CN_CHECK(cn_close(held[i]) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
}

#ifdef _WIN32
/* Windows denies outside writes to the locked roots and log; POSIX locks are advisory. */
CN_TEST(u_api_database_write_lock)
{
    const char *path = scratch_path("write_lock");
    cn_db db;
    cn_conn conn;
    CN_CHECK(db_open(path, 0, &db) == CN_OK);
    HANDLE other =
        CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    CN_CHECK(other != INVALID_HANDLE_VALUE);
    static const DWORD offsets[] = {FMT_SLOT_A_OFFSET, FMT_SLOT_B_OFFSET, FMT_LOG_RUN_OFFSET,
                                    FMT_LOG_RUN_OFFSET + (8u << 20) - FMT_PAGE_SIZE};
    static const uint8_t bytes[FMT_PAGE_SIZE] = {0};
    bool blocked = true;
    for (uint32_t i = 0; i < 4; i++) {
        OVERLAPPED at = {.Offset = offsets[i]};
        DWORD put = 0;
        blocked &= !WriteFile(other, bytes, sizeof bytes, &put, &at) && GetLastError() == ERROR_LOCK_VIOLATION;
    }
    CN_CHECK(CloseHandle(other) && blocked);
    CN_CHECK(cn_connect(db, &conn, nullptr) == CN_OK);
    S(conn, "CREATE (:Locked)", "");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
    CN_CHECK(db_open(path, CN_OPEN_READ_ONLY, &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    S(conn, "MATCH (n:Locked) RETURN count(n)", "1;");
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK && cn_test_remove(path));
}
#endif

/* A scanner holds the file, as an indexer or antivirus does: on Windows a handle that denies writes, on POSIX a
 * shared lock. */
#ifdef _WIN32
typedef HANDLE scanner;

static bool scanner_open(const char *path, scanner *out)
{
    *out = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    return *out != INVALID_HANDLE_VALUE;
}

static void scanner_drop(scanner held)
{
    CloseHandle(held);
}
#else
typedef int scanner;

static bool scanner_open(const char *path, scanner *out)
{
    *out = open(path, O_RDONLY | O_CLOEXEC);
    if (*out < 0) return false;
    if (flock(*out, LOCK_SH | LOCK_NB) == 0) return true;
    close(*out);
    return false;
}

static void scanner_drop(scanner held)
{
    close(held);
}
#endif

static scanner held_scan;

static int scanner_close(void *)
{
    cn_test_sleep(200);
    scanner_drop(held_scan);
    return 0;
}

CN_TEST(u_api_open_waits_for_scanner)
{
    const char *path = scratch_path("scanner");
    cn_db db;
    CN_CHECK(db_open(path, 0, &db) == CN_OK && cn_close(db) == CN_OK);
    CN_CHECK(scanner_open(path, &held_scan));
    cn_open_options opts = {
        .struct_size = sizeof opts, .threads = 2, .memory_limit = 64ull << 20, .busy_timeout_ms = 50};
    CN_CHECK(cn_open(path, strlen(path), &opts, &db, &last_error) == CN_ERR_LOCKED);
    CN_CHECK(strstr(cn_error_message(&last_error), path) != nullptr);
    CN_CHECK(strstr(cn_error_message(&last_error), "another process has the database file open") != nullptr);
    cn_test_thread *thread = cn_test_thread_start(scanner_close, nullptr);
    CN_CHECK(thread != nullptr);
    opts.busy_timeout_ms = UINT32_MAX;
    cn_status status = cn_open(path, strlen(path), &opts, &db, &last_error);
    CN_CHECK(cn_test_thread_wait(thread, UINT32_MAX, nullptr));
    CN_CHECK(status == CN_OK && cn_close(db) == CN_OK && cn_test_remove(path));
}

CN_TEST(u_api_engine_open_keeps_format)
{
    const char *path = scratch_path("format");
    static struct fmt_root roots[2][2];
    static uint8_t bytes[FMT_PAGE_SIZE];
    const long offsets[] = {FMT_SLOT_A_OFFSET, FMT_SLOT_B_OFFSET};
    for (uint32_t pass = 0; pass < 2; pass++) {
        cn_db db;
        cn_conn conn;
        CN_CHECK(db_open(path, pass ? CN_OPEN_MUST_EXIST : CN_OPEN_CREATE, &db) == CN_OK);
        CN_CHECK(cn_connect(db, &conn, nullptr) == CN_OK);
        if (pass) S(conn, "MATCH (n) RETURN count(n)", "0;");
        CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
        const long size = file_size(path);
        FILE *file = fopen(path, "rb");
        CN_CHECK(size > 0 && file != nullptr);
        bool decoded = true;
        for (uint32_t slot = 0; slot < 2; slot++) {
            const size_t n = fseek(file, offsets[slot], SEEK_SET) == 0 ? fread(bytes, 1, sizeof bytes, file) : 0;
            decoded &= n == sizeof bytes && fmt_root_decode((base_cursor){bytes, bytes + n}, (uint64_t)size,
                                                            &roots[pass][slot], nullptr) == CN_OK;
        }
        CN_CHECK(fclose(file) == 0 && decoded);
    }
    for (uint32_t slot = 0; slot < 2; slot++) {
        const struct fmt_root *a = &roots[0][slot], *b = &roots[1][slot];
        CN_CHECK(memcmp(&a->prologue, &b->prologue, sizeof a->prologue) == 0);
        CN_CHECK(memcmp(a->writer_version, b->writer_version, sizeof a->writer_version) == 0);
    }
    CN_CHECK(cn_test_remove(path));
}

/* Forms of the Neo4j manual: map projection with .*, dynamic property keys, label expressions with |, timestamp(), CALL
 * with a scope, OPTIONAL CALL, IN TRANSACTIONS, type predicates, trim and normalize forms, and GQL names. */
CN_TEST(u_api_engine_neo4j_forms)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("neo4j_forms"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "CREATE (n:M {k: 1, j: 2}) RETURN n {.*} AS m", "{j:2,k:1};");
    S(conn, "MATCH (n:M) RETURN n {.*, k: 9, x: 1} AS m", "{j:2,k:9,x:1};");
    S(conn, "WITH {a: 1} AS m RETURN m {.*} AS x", "{a:1};");
    S(conn, "WITH null AS n RETURN n {.*} AS x", "-;");
    S(conn, "CREATE (n:D {k: 1}) SET n['k'] = 2, n['j'] = n.k RETURN n.k, n.j", "2,2;");
    S(conn, "MATCH (n:D) WITH n, 'k' AS key SET n[key] = 3 RETURN n.k", "3;");
    F(conn, "MATCH (n:D) SET n[5] = 1", CN_ERR_SEMANTIC, nullptr);
    S(conn, "MATCH (n:D) REMOVE n['k'] RETURN n.k, keys(n)", "-,[j];");
    S(conn, "UNWIND [1, 2] AS i WITH timestamp() AS t RETURN count(DISTINCT t), t = datetime.statement().epochMillis",
      "1,t;");
    S(conn, "MATCH (n) DETACH DELETE n", "");
    S(conn, "CREATE (:A {k: 1}), (:A:C {k: 2}), (:B {k: 3}), (:C)", "");
    S(conn, "MATCH (n) WHERE n:A|B RETURN count(n)", "3;");
    S(conn, "MATCH (n) WHERE n:(A|B)&!C RETURN count(n)", "2;");
    S(conn, "MATCH (n) WHERE n:A|B AND n.k > 1 RETURN n.k", "2;3;");
    S(conn, "MATCH (n:B) RETURN n:A|B AS l", "t;");
    S(conn, "RETURN [x IN [1] WHERE true | x] AS l", "[1];");
    S(conn, "MATCH (n:A|B) RETURN [m IN [n] WHERE m:A | 1] AS l", "[1];[1];[];");
    S(conn, "MATCH (n:A|B) RETURN [m IN [n] WHERE m:(A|B) | m.k] AS l", "[1];[2];[3];");
    S(conn, "MATCH (a:A) CALL (a) { MATCH (b:A) WHERE b.k > a.k RETURN b.k AS k } RETURN a.k, k", "1,2;");
    S(conn, "UNWIND [1, 2] AS x CALL (x) { RETURN x * 10 AS y } RETURN x, y", "1,10;2,20;");
    S(conn, "UNWIND [1, 2] AS x CALL (*) { RETURN x * 10 AS y } RETURN x, y", "1,10;2,20;");
    S(conn, "UNWIND [1, 2] AS x CALL () { RETURN 5 AS y } RETURN x, y", "1,5;2,5;");
    S(conn, "UNWIND [1, 2] AS x OPTIONAL CALL (x) { MATCH (n:Nope) RETURN n } RETURN x, n", "1,-;2,-;");
    S(conn, "UNWIND [1, 2] AS x OPTIONAL CALL (x) { WITH x WHERE x > 1 RETURN x * 10 AS y } RETURN x, y", "1,-;2,20;");
    F(conn, "WITH 1 AS x CALL (z) { RETURN 5 AS y } RETURN y", CN_ERR_SEMANTIC, nullptr);
    F(conn, "UNWIND range(1, 5) AS i CALL (i) { CREATE (:N {i: i}) } IN TRANSACTIONS OF 2 ROWS", CN_ERR_UNSUPPORTED,
      nullptr);
    CN_CHECK(strstr(cn_error_message(&last_error), "IN TRANSACTIONS") != nullptr);
    S(conn, "MATCH (n:N) RETURN count(n)", "0;");
    S(conn, "RETURN 1 IS :: INTEGER, null IS :: INTEGER NOT NULL, [1, null] IS :: LIST<INTEGER NOT NULL>", "t,f,f;");
    S(conn, "RETURN 'a' IS NOT :: STRING, 1 + 1 :: INTEGER, 1.5 IS TYPED INTEGER | FLOAT, null IS :: NULL", "f,t,t,t;");
    S(conn, "RETURN [1, 'a'] IS :: LIST<ANY<INTEGER | STRING>>, {a: 1} IS :: MAP NOT NULL, date() IS :: DATE",
      "t,t,t;");
    S(conn, "MATCH (n:B) RETURN n IS :: NODE, n.k IS :: PROPERTY VALUE, [n] IS :: LIST<PROPERTY VALUE>", "t,t,f;");
    S(conn, "UNWIND [1, 'a', null] AS v RETURN v IS :: ANY<INTEGER | STRING> NOT NULL", "f;t;t;");
    S(conn, "RETURN [x IN [1, 'a'] WHERE x IS :: STRING | x] AS l", "[a];");
    S(conn,
      "RETURN trim(BOTH 'x' FROM 'xax'), trim(LEADING 'x' FROM 'xax'), trim(TRAILING FROM ' a '), trim('x' FROM 'xa')",
      "a,ax, a,a;");
    S(conn, "WITH 'x' AS both RETURN trim(`both`)", "x;");
    S(conn, "RETURN normalize('e\u0301') = '\u00e9', normalize('\u00e9', NFD) = 'e\u0301', normalize('\ufb01', NFKC)",
      "t,t,fi;");
    F(conn, "RETURN normalize('a', NFX)", CN_ERR_SYNTAX, nullptr);
    S(conn, "RETURN size(randomUUID()), randomUUID() <> randomUUID(), lower('A'), upper('a'), char_length('ab')",
      "36,t,a,A,2;");
    S(conn, "RETURN isEmpty([]), toIntegerOrNull('x'), toBooleanOrNull(5), valueType(1), nullIf(1, 1)",
      "t,-,-,INTEGER NOT NULL,-;");
    run_lang = CN_LANG_GQL;
    S(conn, "RETURN char_length('ab') AS n, path_length(null) AS p, CHAR_LENGTH('abc') AS u", "2,-,3;");
    S(conn, "RETURN 1 = 1 IS TRUE AS a, NOT 1 = 2 IS TRUE AS b, NOT true IS TRUE AS c, 1 IS TYPED INT AS d",
      "t,t,f,t;");
    S(conn, "RETURN 'it''s' AS a, TIMESTAMP() > 0 AS b, TRIM(LEADING 'x' FROM 'xa') AS c", "it's,t,a;");
    S(conn, "RETURN \"say \"\"hi\"\"\" AS a, char_length('\\U01F600AB') AS b, '\\U01F600' AS c",
      "say \"hi\",3,\xF0\x9F\x98\x80;");
    S(conn, "RETURN true OR false AND false AS a, 5-3 AS b, 'a' || 'b' || 'c' AS c", "t,2,abc;");
    run_lang = CN_LANG_OPENCYPHER;
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* What the language's sources leave open or settle against each other, each with its decision. */
CN_TEST(u_api_engine_cypher_decisions)
{
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open(scratch_path("cypher_decisions"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "RETURN /* one\n * two */ 1 AS a // three", "1;");
    S(conn, "CREATE (n:Match {return: 1})-[r:WHERE]->(:Set) RETURN n.return, type(r), labels(n)", "1,WHERE,[Match];");
    S(conn, "MATCH (`match`:Match) RETURN `match`.return", "1;");
    F(conn, "MATCH (n)", CN_ERR_SEMANTIC, nullptr);
    S(conn, "CREATE (n:W {k: 1}) MATCH (m:W) RETURN m.k", "1;");
    S(conn, "MATCH (m:W) SET m.k = 2 MATCH (o:W) RETURN o.k", "2;");
    S(conn, "RETURN 0o17 AS a, 0x1F AS b, '\\U01F600' = '\\U0001F600' AS c", "15,31,t;");
    F(conn, "RETURN 017 AS a", CN_ERR_SYNTAX, nullptr);
    S(conn, "RETURN null IS NULL IS NOT NULL AS a, NOT NOT true AS b, - - 3 AS c, 'ab' STARTS WITH 'a' IS NULL AS d",
      "t,t,3,f;");
    S(conn, "UNWIND [1, 1, 2] AS x RETURN count(ALL x) AS a, count(DISTINCT x) AS b", "3,2;");
    S(conn, "RETURN 1 AS x UNION DISTINCT RETURN 1 AS x", "1;");
    O(conn, "UNWIND [1, 2, 3] AS x RETURN ALL x ORDER BY x OFFSET 1 LIMIT 1", "2;");
    S(conn, "MATCH (n:Match WHERE n.return = 1)-[r WHERE type(r) = 'WHERE']->(m) RETURN labels(m)", "[Set];");
    S(conn, "MATCH (n:!Match&!Set) RETURN labels(n)", "[W];");
    S(conn, "MATCH (n:%) RETURN count(n)", "3;");

    F(conn, "MANDATORY MATCH (n:Nope) RETURN n", CN_ERR_ENTITY_NOT_FOUND, nullptr);
    S(conn, "MANDATORY MATCH (n:W) RETURN n.k", "2;");
    S(conn, "UNWIND [] AS x MANDATORY MATCH (n:Nope) RETURN n", "");
    S(conn, "MATCH (n:Match) RETURN exists(n.return) AS a, exists(n.nope) AS b", "t,f;");

    S(conn, "UNWIND ['TRUE', 'False', 'yes'] AS s RETURN toBoolean(s)", "-;f;t;");
    F(conn, "UNWIND [1.5] AS x RETURN toBoolean(x)", CN_ERR_TYPE, nullptr);
    F(conn, "UNWIND [true] AS x RETURN toInteger(x)", CN_ERR_TYPE, nullptr);
    S(conn, "RETURN log(0) AS a, sqrt(-1) AS b, acos(2) AS c, cot(0) AS d", "-,-,-,-;");
    F(conn, "UNWIND [null] AS n RETURN left('ab', n)", CN_ERR_TYPE, nullptr);
    F(conn, "UNWIND [null] AS n RETURN right('ab', n)", CN_ERR_TYPE, nullptr);
    S(conn, "UNWIND [null] AS x RETURN stDev(x) AS a, stDevP(x) AS b, avg(x) AS c, percentileCont(x, 0.5) AS d",
      "0.0,0.0,-,-;");
    S(conn, "UNWIND [10, 20] AS x RETURN percentile_cont(x, 0.5) AS a, percentile_disc(x, 0.5) AS b", "15.0,10;");
    S(conn,
      "WITH datetime('2020-06-01T12:00:00Z') AS a, datetime('2020-06-01T14:00:00+02:00') AS b "
      "RETURN a = b, count(DISTINCT a) AS n",
      "t,1;");
    S(conn,
      "UNWIND [datetime('2020-06-01T12:00:00Z'), datetime('2020-06-01T14:00:00+02:00')] AS t RETURN count(DISTINCT t)",
      "1;");
    F(conn, "UNWIND [9223372036854775807] AS x RETURN x + 1", CN_ERR_ARGUMENT, nullptr);
    S(conn, "RETURN 'ab' =~ 'a' AS a, 'ab' =~ 'a.' AS b, 'xx' =~ '(x)\\\\1' AS c, null =~ 'a' AS d", "f,t,t,-;");

    S(conn,
      "RETURN duration('PT1,5S') = duration('PT1.5S') AS a, duration('P1D') < duration('P2D') AS b, "
      "properties({a: 1}) AS c",
      "t,-,{a:1};");
    F(conn, "MATCH (n $x) RETURN n", CN_ERR_SEMANTIC, nullptr);
    S(conn, "CREATE (:W) RETURN 1 AS n UNION ALL MATCH (w:W) RETURN count(w) + 1 AS n", "1;3;");
    S(conn, "MATCH (n:W) DELETE n", "");

    // A deleted node's relationships are looked for at the end of the statement, and SET reads what it has written.
    S(conn, "CREATE (:X {k: 1})-[:R]->(:Y), (:X {k: 1})<-[:R]-(:Y)", "");
    S(conn, "MATCH (n:X)-[r]-() WITH n, r DELETE n WITH r DELETE r", "");
    S(conn, "MATCH (n:X) RETURN count(n)", "0;");
    S(conn, "CREATE (n:X)-[:R]->(:Y), (n)-[:R]->(:Y)", "");
    S(conn, "MATCH (n:X)-[r]-() DELETE n, r", "");
    S(conn, "CREATE (:X)-[:R]->(:Y)", "");
    F(conn, "MATCH (n:X) DELETE n", CN_ERR_CONSTRAINT, nullptr);
    S(conn, "MATCH (n:X)-[r:R]->(:Y) RETURN count(r)", "1;");
    S(conn, "MATCH (n:X) SET n.a = 1, n.b = n.a + 1 RETURN n.b", "2;");
    S(conn, "MATCH (n) DETACH DELETE n", "");
    S(conn, "CREATE (:S {k: 1, v: 1}), (:S {k: 2, v: 10})", "");
    S(conn, "UNWIND [1, 2] AS i MATCH (a:S {k: i}), (b:S {k: 3 - i}) SET a.v = a.v + b.v RETURN count(*)", "2;");
    S(conn, "MATCH (n:S) RETURN n.k, n.v", "1,11;2,21;");
    S(conn, "MATCH (n:S {k: 1})-[r:T]->() RETURN count(r)", "0;");
    S(conn, "MERGE (a)-[r:T]->(b) RETURN type(r)", "T;");
    S(conn, "MERGE (a)-[r:T]->(b) RETURN type(r)", "T;");
    S(conn, "MATCH ()-[r:T]->() RETURN count(r)", "1;");
    S(conn, "MATCH (n) DETACH DELETE n", "");

    // What was read before a delete stays, no predicate runs on a pattern's row before the pattern has one, and a label
    // that nothing carried when the statement was prepared is found once something does.
    S(conn, "CREATE (:Z {x: 0, k: 7})", "");
    S(conn, "MATCH (a:Z)-->(b) WHERE 1 / a.x > 0 RETURN count(*)", "0;");
    S(conn, "MATCH (n:Z) WITH n, n.k AS k DELETE n RETURN k", "7;");
    static const char late[] = "MATCH (n:Late) WHERE n.v = $x RETURN n.v";
    cn_stmt stmt;
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, late, sizeof late - 1, 0, &stmt, &last_error) == CN_OK);
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "1") == CN_OK && got.len == 0);
    S(conn, "CREATE (:Late {v: 1})", "");
    CN_CHECK(run_with(stmt, CN_TYPE_INT64, "1") == CN_OK && strcmp(got.bytes, "1;") == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(db_path));
}

/* What fails on a parameter's value: the message never holds the value, nor a part of it. */
CN_TEST(u_sec_error_text)
{
    static const char *const texts[] = {
        "RETURN date($x)",
        "RETURN duration($x)",
        "RETURN datetime({year: 2020, timezone: $x})",
        "RETURN 1 - $x",
        "RETURN $x.a.b",
        "RETURN 'a' =~ ('(' + $x)",
        "RETURN range(1, $x)",
        "WITH [1, 2] AS l RETURN l[$x]",
        "CREATE (:U {k: $x})",
        "LOAD CSV FROM $x AS row RETURN row",
        "LOAD CSV FROM 'file:///' + $x AS row RETURN row",
    };
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    CN_CHECK(db_open(scratch_path("error_text"), 0, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    S(conn, "CREATE CONSTRAINT FOR (n:U) REQUIRE n.k IS UNIQUE", "");
    S(conn, "CREATE (:U {k: 'S3cret-4711'})", "");
    for (uint32_t i = 0; i < sizeof texts / sizeof *texts; i++) {
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, texts[i], strlen(texts[i]), 0, &stmt, &last_error) == CN_OK);
        const cn_status status = run_with(stmt, CN_TYPE_STRING, "S3cret-4711");
        const char *message = cn_error_message(&last_error);
        const bool good = status != CN_OK && strstr(message, "S3c") == nullptr && strstr(message, "4711") == nullptr;
        if (!good) printf("  status %u, %s: %s\n", status, message, texts[i]);
        CN_CHECK(good && cn_stmt_close(stmt) == CN_OK);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK && cn_test_remove(db_path));
}

/* Creates past max_file_bytes fail with CN_ERR_DISK_FULL and a message naming the limit; the nodes committed before
 * stay. */
CN_TEST(u_api_engine_file_limit_message)
{
    const char *path = scratch_path("file_limit");
    cn_db db;
    cn_conn conn;
    char want[32];
    cn_open_options opts = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                            .struct_size = sizeof opts,
                            .threads = 2,
                            .memory_limit = 64ull << 20,
                            .max_file_bytes = 24ull << 20};
    CN_CHECK(cn_open(path, strlen(path), &opts, &db, &last_error) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    static char create[512];
    int at = snprintf(create, sizeof create, "UNWIND range(1, 5000) AS i CREATE (:F {i: i, s: '");
    memset(create + at, 'p', 300);
    snprintf(create + at + 300, sizeof create - (size_t)at - 300, "' + toString(i)})");
    cn_status status = CN_OK;
    uint32_t batches = 0;
    for (; batches < 1000; batches++) {
        status = run(conn, create);
        if (status != CN_OK) break;
    }
    CN_CHECK(status == CN_ERR_DISK_FULL && batches > 0);
    CN_CHECK(strstr(cn_error_message(&last_error), "max_file_bytes (25165824 bytes)") != nullptr);
    snprintf(want, sizeof want, "%u;", batches * 5000);
    CN_CHECK(gives(conn, "MATCH (n:F) RETURN count(n)", want, true));
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK && cn_test_remove(path));
}
