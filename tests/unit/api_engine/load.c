/* Loads through COPY at several worker counts: neither which duplicate a policy keeps nor the ids that a load gives
 * depend on N. */
#include "engine_test.h"
#include "ld.h"
#include "store_rebuild.h"

#include <stdlib.h>

static cn_error error;
static char dir[CN_TEST_PATH];

/* The first cell of the statement's only row as an integer. false when the statement fails or gives anything else. */
static bool one_int(cn_conn conn, const char *text, int64_t *out)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    bool ok = false;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error) != CN_OK) {
        printf("  %s\n  %s\n", text, cn_error_message(&error));
        return false;
    }
    if (cn_execute(stmt, &result, &error) == CN_OK) {
        if (cn_result_next(result, &batch, &error) == CN_OK) {
            cn_value value;
            uint32_t rows = 0;
            ok = cn_batch_rows(batch, &rows) == CN_OK && rows == 1 && cn_batch_value(batch, 0, 0, &value) == CN_OK &&
                 value.type == CN_TYPE_INT64;
            if (ok) *out = value.u.i64;
            cn_batch_release(batch);
        }
        cn_result_close(result);
    }
    if (!ok) printf("  %s\n  %s\n", text, cn_error_message(&error));
    cn_stmt_close(stmt);
    return ok;
}

static bool write_file(const char *name, const char *bytes, size_t n)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *file = fopen(path, "wb");
    if (file == nullptr) return false;
    const bool wrote = fwrite(bytes, 1, n, file) == n;
    return fclose(file) == 0 && wrote;
}

static void remove_file(const char *name)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    cn_test_remove(path);
}

/* A database with N workers, whose statements may read the scratch directory. */
static bool open_limit(const char *name, uint32_t threads, uint64_t limit, char *path, cn_db *database, cn_conn *conn)
{
    char tagged[64];
    snprintf(tagged, sizeof tagged, "%s_%u", name, threads);
    scratch_path(path, CN_TEST_PATH, tagged);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = limit,
                               .threads = threads,
                               .file_access = CN_FS_GRANTED_ONLY};
    return cn_open(path, strlen(path), &options, database, &error) == CN_OK &&
           cn_fs_grant(*database, dir, strlen(dir), CN_FS_READ, &error) == CN_OK &&
           cn_connect(*database, conn, nullptr) == CN_OK;
}

static bool open_granted(const char *name, uint32_t threads, char *path, cn_db *database, cn_conn *conn)
{
    return open_limit(name, threads, 256ull << 20, path, database, conn);
}

static bool close_granted(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && cn_test_remove(path);
}

static void dir_make(const char *name)
{
    cn_test_mkdir(CN_SCRATCH_DIR);
    snprintf(dir, sizeof dir, "%s/%s_%lu", CN_SCRATCH_DIR, name, cn_test_pid());
    cn_test_mkdir(dir);
}

static const uint32_t every_n[] = {1, 4, 16};

CN_TEST(u_api_copy_header_names)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn;
    dir_make("copy_headers");
    CN_CHECK(open_granted("headers", 1, path, &database, &conn));
    const char *files[] = {"id,name,name\n1,a,b\n", "id,,b\n1,a,b\n", "id,a,b\n1,a,b\n"};
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(write_file("h.csv", files[i], strlen(files[i])));
        snprintf(text, sizeof text, "COPY N FROM '%s/h.csv' {header: true%s}", dir,
                 i == 2 ? ", properties: {a: 'b'}" : "");
        CN_CHECK(exec_text(conn, text) == CN_ERR_ARGUMENT);
        if (i == 0) {
            snprintf(text, sizeof text, "LOAD CSV WITH HEADERS FROM '%s/h.csv' AS row RETURN row", dir);
            CN_CHECK(exec_text(conn, text) == CN_ERR_ARGUMENT);
        }
    }
    CN_CHECK(close_granted(path, database, conn));
    remove_file("h.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

static bool header_rejected(cn_conn conn, const char *text, const char *message)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error) != CN_OK) return false;
    cn_status status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) cn_batch_release(batch);
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return status == CN_ERR_ARGUMENT && strstr(cn_error_message(&error), message) != nullptr;
}

CN_TEST(u_ld_header_repeats)
{
    char path[CN_TEST_PATH], text[1024];
    cn_db database;
    cn_conn conn;
    dir_make("headers_repeat");
    CN_CHECK(open_granted("headers_repeat", 1, path, &database, &conn));
    CN_CHECK(write_file("h.csv", "a,a\n1,2\n", 8));
    snprintf(text, sizeof text, "COPY N FROM '%s/h.csv' {header: true}", dir);
    CN_CHECK(header_rejected(conn, text, "two columns of the node source name one property"));
    snprintf(text, sizeof text, "LOAD CSV WITH HEADERS FROM '%s/h.csv' AS row RETURN row", dir);
    CN_CHECK(header_rejected(conn, text, "duplicate CSV header"));
    snprintf(text, sizeof text, "COPY N FROM '%s/h.csv' {header: true, skip: ['a']}", dir);
    CN_CHECK(header_rejected(conn, text, "duplicate CSV header"));
    CN_CHECK(write_file("h.csv", "id\n1\n2\n", 7));
    static const char rel[] = "src,dst,w,w\n1,2,,7\n";
    CN_CHECK(write_file("r.csv", rel, sizeof rel - 1));
    snprintf(text, sizeof text,
             "COPY N FROM '%s/h.csv' {header: true, key: 'id'}, R FROM '%s/r.csv' "
             "{header: true, from: 'src', to: 'dst', from_label: 'N', to_label: 'N'}",
             dir, dir);
    CN_CHECK(header_rejected(conn, text, "two columns of the relationship source name one property"));
    CN_CHECK(close_granted(path, database, conn));
    remove_file("h.csv");
    remove_file("r.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

CN_TEST(u_ld_key_properties)
{
    char path[CN_TEST_PATH], text[1024];
    cn_db database;
    cn_conn conn;
    int64_t n;
    dir_make("key_properties");
    CN_CHECK(open_granted("key_properties", 1, path, &database, &conn));
    CN_CHECK(write_file("a.csv", "id\n1\n2\n", 7));
    CN_CHECK(write_file("b.csv", "id\n2\n3\n", 7));
    snprintf(text, sizeof text,
             "COPY A FROM '%s/a.csv' {header: true, key: 'id'}, "
             "A FROM '%s/b.csv' {header: true, key: 'id', all_text: true} OPTIONS {duplicates: 'first'}",
             dir, dir);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(one_int(conn, "MATCH (n:A) RETURN sum(n.id)", &n) && n == 6);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("a.csv");
    remove_file("b.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

CN_TEST(u_ld_header_unset)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn;
    int64_t n;
    dir_make("header_unset");
    CN_CHECK(write_file("h.csv", "id,name\n1,a\n", 12));
    CN_CHECK(open_granted("header_unset", 1, path, &database, &conn));
    snprintf(text, sizeof text, "COPY N FROM '%s/h.csv'", dir);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(one_int(conn, "MATCH (n:N) RETURN count(n)", &n) && n == 2);
    CN_CHECK(one_int(conn, "MATCH (n:N) WHERE n.column1 = 'id' AND n.column2 = 'name' RETURN count(n)", &n) && n == 1);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("h.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

CN_TEST(u_ld_header_names)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn;
    int64_t n;
    dir_make("header_names");
    static const char names[] = "\"first name\",\"a\"\"b\",order\nAnn,x,1\n";
    CN_CHECK(write_file("h.csv", names, sizeof names - 1));
    CN_CHECK(open_granted("header_names", 1, path, &database, &conn));
    snprintf(text, sizeof text, "COPY N FROM '%s/h.csv' {header: true}", dir);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(one_int(conn,
                     "MATCH (n:N) WHERE n.`first name` = 'Ann' AND n.`a\"b` = 'x' AND n.order = 1 RETURN count(n)",
                     &n) &&
             n == 1);
    CN_CHECK(write_file("h.csv", "s\n\x80\x92\x96\n", 6));
    const char *encodings[] = {"cp1252", "windows-1252"};
    for (uint32_t i = 0; i < 2; i++) {
        snprintf(text, sizeof text, "COPY W FROM '%s/h.csv' {header: true, encoding: '%s'}", dir, encodings[i]);
        CN_CHECK(exec_text(conn, text) == CN_OK);
    }
    CN_CHECK(one_int(conn, "MATCH (n:W) WHERE n.s = '\xE2\x82\xAC\xE2\x80\x99\xE2\x80\x93' RETURN count(n)", &n) &&
             n == 2);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("h.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

CN_TEST(u_ld_quoted_lines_every_n)
{
    static char data[600000] = "id,t\r\n";
    size_t len = 6;
    for (uint32_t i = 1; i <= 20000; i++)
        len +=
            (size_t)snprintf(data + len, sizeof data - len, "%u,%s\r\n", i, i % 5 ? "x" : "\"multi\nline, \"\"q\"\"\"");
    char path[CN_TEST_PATH], text[512];
    dir_make("ld_qlines");
    CN_CHECK(write_file("q.csv", data, len));
    snprintf(text, sizeof text, "COPY Q FROM '%s/q.csv' {key: 'id', header: true}", dir);
    for (size_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
        cn_db database;
        cn_conn conn;
        int64_t got;
        CN_CHECK(open_granted("ld_qlines", every_n[i], path, &database, &conn));
        CN_CHECK(exec_text(conn, text) == CN_OK);
        CN_CHECK(one_int(conn, "MATCH (n:Q) RETURN count(n)", &got) && got == 20000);
        CN_CHECK(one_int(conn, "MATCH (n:Q) RETURN sum(size(n.t))", &got) && got == 16000 + 4000 * 15);
        CN_CHECK(close_granted(path, database, conn));
    }
    remove_file("q.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

CN_TEST(u_ld_empty_source)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn;
    int64_t rows = -1;
    dir_make("ld_empty");
    CN_CHECK(write_file("empty.csv", "", 0));
    CN_CHECK(open_granted("empty", 1, path, &database, &conn));
    snprintf(text, sizeof text, "COPY N FROM '%s/empty.csv' {header: true}", dir);
    CN_CHECK(one_int(conn, text, &rows) && rows == 0);
    snprintf(text, sizeof text, "COPY N FROM '%s/empty.csv' {format: 'jsonl'} OPTIONS {bulk: false}", dir);
    CN_CHECK(one_int(conn, text, &rows) && rows == 0);
    CN_CHECK(one_int(conn, "MATCH (n) RETURN count(n)", &rows) && rows == 0);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("empty.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

CN_TEST(u_ld_load_csv_smallest)
{
    static const uint32_t workers[] = {1, 4, 16};
    static char nodes[3000000] = "\"x\"\n", rels[4500000] = "\"src\",\"dst\",\"w\"\n";
    size_t n = strlen(nodes), m = strlen(rels);
    dir_make("csv_smallest");
    for (uint32_t i = 1; i <= 200000; i++) {
        n += (size_t)snprintf(nodes + n, sizeof nodes - n, "%u\n", i);
        m += (size_t)snprintf(rels + m, sizeof rels - m, "%u,%u,%u\n", i, i % 200000 + 1, i);
    }
    CN_CHECK(write_file("nodes.csv", nodes, n) && write_file("rels.csv", rels, m));
    for (uint32_t i = 0; i < 3; i++) {
        static char path[CN_TEST_PATH], text[768], target[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        int64_t value;
        const uint64_t limit = api_minimum_memory(workers[i]);
        CN_CHECK(limit && open_limit("csv_small", workers[i], limit, path, &database, &conn));
        CN_CHECK(cn_fs_grant(database, dir, strlen(dir), CN_FS_WRITE, &error) == CN_OK);
        snprintf(text, sizeof text,
                 "COPY P FROM '%s/nodes.csv' {key: 'x', header: true}, "
                 "R FROM '%s/rels.csv' {from: 'src', to: 'dst', from_label: 'P', to_label: 'P', header: true}",
                 dir, dir);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        CN_CHECK(one_int(conn, "MATCH (n:P) RETURN count(*)", &value) && value == 200000);
        CN_CHECK(one_int(conn, "MATCH (n:P) RETURN sum(n.x)", &value) && value == 20000100000);
        CN_CHECK(one_int(conn, "MATCH ()-[r:R]->() RETURN count(*)", &value) && value == 200000);
        CN_CHECK(one_int(conn, "MATCH ()-[r:R]->() RETURN sum(r.w)", &value) && value == 20000100000);
        snprintf(target, sizeof target, "%s/out.csv", dir);
        for (uint32_t j = 0; j < 2; j++) {
            const char *query = j ? "MATCH (a)-[r:R]->(b) RETURN a.x AS src, b.x AS dst, r.w AS w ORDER BY w"
                                  : "MATCH (n:P) RETURN n.x AS x ORDER BY x";
            snprintf(text, sizeof text, "COPY (%s) TO '%s'", query, target);
            CN_CHECK(exec_text(conn, text) == CN_OK);
            FILE *file = fopen(target, "rb");
            CN_CHECK(file != nullptr);
            const char *want = j ? rels : nodes;
            for (size_t k = 0; k < (j ? m : n); k++) CN_CHECK(fgetc(file) == want[k]);
            CN_CHECK(fgetc(file) == EOF && !ferror(file) && !fclose(file));
            remove_file("out.csv");
        }
        CN_CHECK(close_granted(path, database, conn));
    }
    remove_file("nodes.csv");
    remove_file("rels.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

/* Whether LOAD CSV of the file at path fails with status and with a message that says why and nothing else. */
static bool load_refused(cn_conn conn, const char *path, cn_status status, const char *why)
{
    char text[512];
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    snprintf(text, sizeof text, "LOAD CSV FROM '%s' AS row RETURN count(*)", path);
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error) != CN_OK) return false;
    cn_status got = cn_execute(stmt, &result, &error);
    if (got == CN_OK) {
        got = cn_result_next(result, &batch, &error);
        if (got == CN_OK) cn_batch_release(batch);
        cn_result_close(result);
    }
    const bool refused = got == status && strcmp(cn_error_message(&error), why) == 0;
    if (!refused) printf("  %s\n  %u %s\n", text, got, cn_error_message(&error));
    return cn_stmt_close(stmt) == CN_OK && refused;
}

CN_TEST(u_ld_load_csv)
{
    char path[CN_TEST_PATH], other_path[CN_TEST_PATH], text[512];
    cn_db database, other;
    cn_conn conn;
    int64_t n = 0;
    dir_make("ld_csv");
    static const char data[] = "v,id,x\n1.23456789012,1,hi\n7,2,\n6,1,again\n";
    CN_CHECK(write_file("load.csv", data, sizeof data - 1));
    CN_CHECK(write_file("semi.csv", "1;2;3\n", 6));
    static char rows[10003] = "id\n";
    for (size_t i = 3; i < sizeof rows; i += 2) memcpy(rows + i, "1\n", 2);
    CN_CHECK(write_file("many.csv", rows, sizeof rows));
    CN_CHECK(open_granted("load_csv", 1, path, &database, &conn));
#define LOAD(tail) snprintf(text, sizeof text, "LOAD CSV WITH HEADERS FROM '%s/load.csv' AS row " tail, dir)
    LOAD("WITH row WHERE toInteger(row.v)>5 RETURN count(*)");
    CN_CHECK(one_int(conn, text, &n) && n == 2);
    LOAD("WITH row WHERE toFloat(toString(row.v))=1.23456789012 RETURN count(*)");
    CN_CHECK(one_int(conn, text, &n) && n == 1);
    LOAD("WITH row WHERE row.x IS NOT NULL CREATE (:V {x:row.x})");
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(one_int(conn, "MATCH (n:V) RETURN count(n)", &n) && n == 2);
    LOAD("MERGE (n:N {id:toInteger(row.id)})");
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(one_int(conn, "MATCH (n:N) RETURN count(n)", &n) && n == 2);
    LOAD("MATCH (n:N {id:toInteger(row.id)}) SET n.x=row.x");
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(one_int(conn, "MATCH (n:N) WHERE n.x='again' RETURN count(n)", &n) && n == 1);
#undef LOAD
    snprintf(text, sizeof text, "LOAD CSV FROM '%s/semi.csv' AS row FIELDTERMINATOR ';' RETURN size(row)", dir);
    CN_CHECK(one_int(conn, text, &n) && n == 3);
    snprintf(text, sizeof text, "LOAD CSV FROM '%s/' AS row RETURN count(*)", dir);
    CN_CHECK(exec_text(conn, text) == CN_ERR_FILE_ACCESS_DENIED);
    // A database open for writing, its own or another, is refused by its lock; one open read-only by its identity.
    static const char locked[] = "the file is in use by another process";
    CN_CHECK(load_refused(conn, path, CN_ERR_LOCKED, locked));
    scratch_path(other_path, sizeof other_path, "load_csv_other");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = 256ull << 20,
                               .threads = 1};
    CN_CHECK(cn_open(other_path, strlen(other_path), &options, &other, &error) == CN_OK);
    CN_CHECK(load_refused(conn, other_path, CN_ERR_LOCKED, locked));
    CN_CHECK(cn_close(other) == CN_OK);
    options.flags |= CN_OPEN_READ_ONLY;
    CN_CHECK(cn_open(other_path, strlen(other_path), &options, &other, &error) == CN_OK);
    CN_CHECK(load_refused(conn, other_path, CN_ERR_FILE_ACCESS_DENIED, "the file is an open database"));
    CN_CHECK(cn_close(other) == CN_OK && cn_test_remove(other_path));
    snprintf(text, sizeof text,
             "LOAD CSV WITH HEADERS FROM '%s/many.csv' AS row "
             "MERGE (n:K {id:row.id}) RETURN count(n)",
             dir);
    CN_CHECK(one_int(conn, text, &n) && n == 5000);
    CN_CHECK(one_int(conn, "MATCH (n:K) RETURN count(n)", &n) && n == 1);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("load.csv");
    remove_file("semi.csv");
    remove_file("many.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

struct stalled_load {
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    int64_t next;
};

/* The next batch of a load that returns 1, 2, 3 and so on. */
static cn_status stalled_read(struct stalled_load *load)
{
    cn_batch batch;
    uint32_t rows = 0;
    CN_TRY(cn_result_next(load->result, &batch, &error));
    cn_status status = cn_batch_rows(batch, &rows);
    for (uint32_t i = 0; i < rows && status == CN_OK; i++) {
        cn_value value;
        status = cn_batch_value(batch, 0, i, &value);
        if (status == CN_OK && (value.type != CN_TYPE_INT64 || value.u.i64 != load->next++)) status = CN_ERR_INTERNAL;
    }
    cn_batch_release(batch);
    return status;
}

/* At the smallest limit, two loads whose hosts stop reading leave the memory of one more statement, and then give
 * every row. */
CN_TEST(u_ld_load_csv_stalled)
{
    enum : uint32_t { LOADS = 2, ROWS = 200000 };
    static char data[ROWS * 7 + 3] = "v\n";
    char path[CN_TEST_PATH], text[512];
    size_t n = 2;
    for (uint32_t i = 1; i <= ROWS; i++) n += (size_t)snprintf(data + n, sizeof data - n, "%u\n", i);
    dir_make("csv_stalled");
    CN_CHECK(write_file("v.csv", data, n));
    static const char *const forms[] = {"LOAD CSV WITH HEADERS FROM '%s/v.csv' AS row RETURN toInteger(row.v)",
                                        "LOAD CSV FROM '%s/v.csv' AS row WITH row WHERE row[0] <> 'v' "
                                        "RETURN toInteger(row[0])"};
    for (uint32_t form = 0; form < 2; form++) {
        cn_db database;
        cn_conn conn;
        struct stalled_load loads[LOADS] = {0};
        scratch_path(path, sizeof path, "csv_stalled");
        cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                   .struct_size = sizeof options,
                                   .busy_timeout_ms = 10000,
                                   .memory_limit = api_minimum_memory(1),
                                   .threads = 1,
                                   .file_access = CN_FS_GRANTED_ONLY};
        CN_CHECK(options.memory_limit != 0);
        CN_CHECK(cn_open(path, strlen(path), &options, &database, &error) == CN_OK);
        CN_CHECK(cn_fs_grant(database, dir, strlen(dir), CN_FS_READ, &error) == CN_OK);
        CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        snprintf(text, sizeof text, forms[form], dir);
        for (uint32_t i = 0; i < LOADS; i++) {
            struct stalled_load *load = &loads[i];
            load->next = 1;
            CN_CHECK(cn_connect(database, &load->conn, nullptr) == CN_OK);
            CN_CHECK(cn_prepare(load->conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &load->stmt, &error) == CN_OK);
            CN_CHECK(cn_execute(load->stmt, &load->result, &error) == CN_OK);
            CN_CHECK(stalled_read(load) == CN_OK && load->next < ROWS);
        }
        int64_t sum = 0;
        CN_CHECK(one_int(conn, "UNWIND range(1, 100000) AS i RETURN sum(i)", &sum) && sum == 5000050000);
        for (uint32_t i = 0; i < LOADS; i++) {
            struct stalled_load *load = &loads[i];
            cn_status status = CN_OK;
            while ((status = stalled_read(load)) == CN_OK) {
            }
            CN_CHECK(status == CN_EOF && load->next == ROWS + 1);
            CN_CHECK(cn_result_close(load->result) == CN_OK && cn_stmt_close(load->stmt) == CN_OK);
            CN_CHECK(cn_disconnect(load->conn) == CN_OK);
        }
        CN_CHECK(close_granted(path, database, conn));
    }
    remove_file("v.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

struct csv_job {
    cn_conn conn;
    const char *text;
    cn_test_event *start;
    cn_status status;
};

static int csv_run(void *arg)
{
    struct csv_job *job = arg;
    cn_test_event_wait(job->start, UINT32_MAX);
    job->status = exec_text(job->conn, job->text);
    return 0;
}

CN_TEST(u_ld_load_csv_clients)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn;
    dir_make("ld_clients");
    CN_CHECK(write_file("input.csv", "id\n1\n2\n", 7));
    CN_CHECK(open_granted("load_clients", 4, path, &database, &conn));
    CN_CHECK(exec_text(conn, "CREATE (:N {id:'seed'})") == CN_OK);
    snprintf(text, sizeof text, "LOAD CSV WITH HEADERS FROM '%s/input.csv' AS row CREATE (:N {id:row.id})", dir);
    struct csv_job jobs[8];
    cn_test_thread *threads[8];
    cn_test_event *start = cn_test_event_new();
    CN_CHECK(start != nullptr);
    for (uint32_t i = 0; i < 8; i++) {
        jobs[i] = (struct csv_job){.text = text, .start = start};
        CN_CHECK(cn_connect(database, &jobs[i].conn, nullptr) == CN_OK);
        threads[i] = cn_test_thread_start(csv_run, &jobs[i]);
        CN_CHECK(threads[i] != nullptr);
    }
    cn_test_event_set(start);
    for (uint32_t i = 0; i < 8; i++) CN_CHECK(cn_test_thread_wait(threads[i], UINT32_MAX, nullptr));
    cn_test_event_free(start);
    int64_t n = 0, committed = 0;
    for (uint32_t i = 0; i < 8; i++) {
        CN_CHECK(cn_disconnect(jobs[i].conn) == CN_OK);
        CN_CHECK(jobs[i].status == CN_OK || jobs[i].status == CN_ERR_CONFLICT);
        committed += jobs[i].status == CN_OK;
    }
    CN_CHECK(committed > 0 && one_int(conn, "MATCH(n:N) RETURN count(n)", &n) && n == 1 + 2 * committed);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("input.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

CN_TEST(u_ld_string_header)
{
    char path[CN_TEST_PATH], text[512], csv[1002] = "v\n";
    cn_db database;
    cn_conn conn;
    int64_t n = 0;
    dir_make("ld_header");
    memset(csv + 2, 'x', sizeof csv - 2);
    CN_CHECK(write_file("header.csv", csv, sizeof csv));
    CN_CHECK(open_granted("header", 1, path, &database, &conn));
    snprintf(text, sizeof text, "COPY N FROM '%s/header.csv' {header: true}", dir);
    CN_CHECK(one_int(conn, text, &n) && n == 1);
    CN_CHECK(one_int(conn, "MATCH (n:N) RETURN size(n.v)", &n) && n == 1000);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("header.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

enum : uint32_t { DUP_KEYS = 1000, DUP_ROWS = 60000 };

/* Rows whose keys repeat across the whole file: first keeps the first row of each key and last keeps its last, at every
 * N. */
CN_TEST(u_ld_duplicates_order)
{
    static char csv[DUP_ROWS * 24 + 32];
    size_t len = (size_t)snprintf(csv, sizeof csv, "id,row\n");
    for (uint32_t row = 0; row < DUP_ROWS; row++)
        len += (size_t)snprintf(csv + len, sizeof csv - len, "%u,%u\n", (row * 7919u) % DUP_KEYS, row);
    dir_make("ld_dups");
    CN_CHECK(write_file("dups.csv", csv, len));
    // The first row of key k is the smallest row with row * 7919 = k (mod 1000), and the last is the largest.
    int64_t first_sum = 0, last_sum = 0;
    for (uint32_t key = 0; key < DUP_KEYS; key++) {
        uint32_t first = UINT32_MAX, last = 0;
        for (uint32_t row = 0; row < DUP_ROWS; row++)
            if ((row * 7919u) % DUP_KEYS == key) {
                if (first == UINT32_MAX) first = row;
                last = row;
            }
        first_sum += first;
        last_sum += last;
    }
    for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
        char path[CN_TEST_PATH], text[512];
        cn_db database;
        cn_conn conn;
        int64_t got = 0;
        CN_CHECK(open_granted("ld_dups", every_n[i], path, &database, &conn));
        snprintf(text, sizeof text,
                 "COPY First FROM '%s/dups.csv' {key: 'id', header: true} OPTIONS {duplicates: 'first'}", dir);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        snprintf(text, sizeof text,
                 "COPY Last FROM '%s/dups.csv' {key: 'id', header: true} OPTIONS {duplicates: 'last'}", dir);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        CN_CHECK(one_int(conn, "MATCH (n:First) RETURN count(n)", &got) && got == DUP_KEYS);
        CN_CHECK(one_int(conn, "MATCH (n:First) RETURN sum(n.row)", &got) && got == first_sum);
        CN_CHECK(one_int(conn, "MATCH (n:Last) RETURN count(n)", &got) && got == DUP_KEYS);
        CN_CHECK(one_int(conn, "MATCH (n:Last) RETURN sum(n.row)", &got) && got == last_sum);
        CN_CHECK(close_granted(path, database, conn));
    }
    remove_file("dups.csv");
    cn_test_rmdir(dir);
}

enum : uint32_t { IDS_NODES = 20000, IDS_RELS = 40000 };

/* Label and type columns give the same node ids and rel_ids at N = 1, 4 and 16. */
CN_TEST(u_ld_ids_deterministic)
{
    static char nodes[IDS_NODES * 24 + 32], rels[IDS_RELS * 40 + 32];
    size_t n_len = (size_t)snprintf(nodes, sizeof nodes, "id,kind\n");
    for (uint32_t i = 0; i < IDS_NODES; i++)
        n_len += (size_t)snprintf(nodes + n_len, sizeof nodes - n_len, "%u,%c\n", i, "ABC"[(i * 31) % 3]);
    size_t r_len = (size_t)snprintf(rels, sizeof rels, "src,dst,t,k\n");
    for (uint32_t i = 0; i < IDS_RELS; i++)
        r_len += (size_t)snprintf(rels + r_len, sizeof rels - r_len, "%u,%u,%c,%u\n", (i * 13) % IDS_NODES,
                                  (i * 17 + 5) % IDS_NODES, "XY"[(i * 7) % 2], i);
    dir_make("ld_ids");
    CN_CHECK(write_file("nodes.csv", nodes, n_len) && write_file("rels.csv", rels, r_len));
    int64_t want[4] = {0};
    for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
        char path[CN_TEST_PATH], text[768];
        cn_db database;
        cn_conn conn;
        int64_t got[4] = {0};
        CN_CHECK(open_granted("ld_ids", every_n[i], path, &database, &conn));
        snprintf(text, sizeof text,
                 "COPY P FROM '%s/nodes.csv' {key: 'id', header: true, label_column: 'kind'}, "
                 "_ FROM '%s/rels.csv' {from: 'src', to: 'dst', from_label: 'P', to_label: 'P', header: true, "
                 "type_column: 't'}",
                 dir, dir);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        CN_CHECK(one_int(conn, "MATCH (n:P) RETURN sum(id(n) * (n.id + 1))", &got[0]));
        CN_CHECK(one_int(conn, "MATCH (n:A) RETURN sum(id(n) * (n.id + 3))", &got[1]));
        CN_CHECK(one_int(conn, "MATCH ()-[r:X]->() RETURN sum(id(r) * (r.k + 1))", &got[2]));
        CN_CHECK(one_int(conn, "MATCH ()-[r:Y]->() RETURN sum(id(r) * (r.k + 7))", &got[3]));
        if (i == 0) memcpy(want, got, sizeof want);
        for (uint32_t c = 0; c < 4; c++) {
            if (got[c] != want[c])
                printf("  N=%u: check %u gives %lld, N=1 gave %lld\n", every_n[i], c, (long long)got[c],
                       (long long)want[c]);
            CN_CHECK(got[c] == want[c]);
        }
        CN_CHECK(close_granted(path, database, conn));
    }
    remove_file("nodes.csv");
    remove_file("rels.csv");
    cn_test_rmdir(dir);
}

/* JSON Lines whose lines name different keys: the columns, node ids and rel_ids are the same at N = 1, 4 and 16. */
CN_TEST(u_ld_ids_deterministic_json)
{
    static char nodes[IDS_NODES * 48 + 32], rels[IDS_RELS * 64 + 32];
    size_t n_len = 0, r_len = 0;
    for (uint32_t i = 0; i < IDS_NODES; i++)
        n_len += (size_t)snprintf(nodes + n_len, sizeof nodes - n_len, "{\"p%u\":%u,\"kind\":\"%c\",\"id\":%u}\n",
                                  i % 5, i, "ABC"[(i * 31) % 3], i);
    for (uint32_t i = 0; i < IDS_RELS; i++)
        r_len +=
            (size_t)snprintf(rels + r_len, sizeof rels - r_len, "{\"src\":%u,\"dst\":%u,\"t\":\"%c\",\"w%u\":%u}\n",
                             (i * 13) % IDS_NODES, (i * 17 + 5) % IDS_NODES, "XY"[(i * 7) % 2], i % 3, i);
    dir_make("ld_ids_json");
    CN_CHECK(write_file("nodes.jsonl", nodes, n_len) && write_file("rels.jsonl", rels, r_len));
    int64_t want[5] = {0};
    for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
        char path[CN_TEST_PATH], text[768];
        cn_db database;
        cn_conn conn;
        int64_t got[5] = {0};
        CN_CHECK(open_granted("ld_ids_json", every_n[i], path, &database, &conn));
        snprintf(text, sizeof text,
                 "COPY P FROM '%s/nodes.jsonl' {key: 'id', format: 'jsonl', label_column: 'kind'}, "
                 "_ FROM '%s/rels.jsonl' {from: 'src', to: 'dst', from_label: 'P', to_label: 'P', format: 'jsonl', "
                 "type_column: 't'}",
                 dir, dir);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        CN_CHECK(one_int(conn, "MATCH (n:P) RETURN sum(id(n) * (n.id + 1))", &got[0]));
        CN_CHECK(
            one_int(conn, "MATCH (n:A) RETURN sum(id(n) * (coalesce(n.p0, n.p1, n.p2, n.p3, n.p4) + 3))", &got[1]));
        CN_CHECK(one_int(conn, "MATCH ()-[r:X]->() RETURN sum(id(r) * (coalesce(r.w0, r.w1, r.w2) + 1))", &got[2]));
        CN_CHECK(one_int(conn, "MATCH ()-[r:Y]->() RETURN sum(id(r) * (coalesce(r.w0, r.w1, r.w2) + 7))", &got[3]));
        CN_CHECK(one_int(conn, "MATCH (n:P) WHERE n.p3 IS NOT NULL RETURN count(n)", &got[4]) &&
                 got[4] == IDS_NODES / 5);
        if (i == 0) memcpy(want, got, sizeof want);
        for (uint32_t c = 0; c < 5; c++) {
            if (got[c] != want[c])
                printf("  N=%u: check %u gives %lld, N=1 gave %lld\n", every_n[i], c, (long long)got[c],
                       (long long)want[c]);
            CN_CHECK(got[c] == want[c]);
        }
        CN_CHECK(close_granted(path, database, conn));
    }
    remove_file("nodes.jsonl");
    remove_file("rels.jsonl");
    cn_test_rmdir(dir);
}

enum : uint32_t {
    LD_PERSONS = 100,
    LD_MORE = 50,
    LD_COMPANIES = 50,
    LD_KNOWS = 201,
    LD_CHILD_EXIT = 9,
    LD_CHILD_ERROR = 10,
};

static const char ld_env_child[] = "CN_LD_MULTI_CHILD";
static const char ld_env_dir[] = "CN_LD_MULTI_DIR";
static const char ld_test_id[] = "u_ld_multi_source";
static const uint32_t ld_threads[] = {1, 4};

static char body[16384];
static char statement[2048];

/* Writes into body the rows of persons.csv, or of persons_bad.csv, which has one row whose id is not an integer. The
 * load declares id INTEGER, as the sample would otherwise read the column as text. */
static size_t persons_rows(bool bad)
{
    size_t len = (size_t)snprintf(body, sizeof body, "id,name\n");
    for (uint32_t p = 1; p <= LD_PERSONS; p++) len += (size_t)snprintf(body + len, sizeof body - len, "%u,n%u\n", p, p);
    if (bad) len += (size_t)snprintf(body + len, sizeof body - len, "x,bad\n");
    return len;
}

static size_t companies_rows(bool bad)
{
    size_t len = 0;
    for (uint32_t c = 1; c <= LD_COMPANIES; c++)
        len += (size_t)snprintf(body + len, sizeof body - len, "{\"id\":%u,\"name\":\"c%u\"}\n", c, c);
    if (bad) len += (size_t)snprintf(body + len, sizeof body - len, "[1]\n");
    return len;
}

static size_t works_rows(void)
{
    size_t len = (size_t)snprintf(body, sizeof body, "src,dst\n");
    for (uint32_t p = 1; p <= LD_PERSONS + LD_MORE; p++)
        len += (size_t)snprintf(body + len, sizeof body - len, "%u,%u\n", p, (p % LD_COMPANIES) + 1);
    return len;
}

/* The 200 generated lines and the line to Person 1000. bad_end adds a line to a Person that does not exist. */
static size_t knows_rows(bool bad_end)
{
    size_t len = 0;
    for (uint32_t i = 0; i < 200; i++)
        len += (size_t)snprintf(body + len, sizeof body - len, "{\"src\":%u,\"dst\":%u}\n", (i * 7) % 150 + 1,
                                (i * 11 + 3) % 150 + 1);
    len += (size_t)snprintf(body + len, sizeof body - len, "{\"src\":1,\"dst\":1000}\n");
    if (bad_end) len += (size_t)snprintf(body + len, sizeof body - len, "{\"src\":1,\"dst\":999}\n");
    return len;
}

static bool write_sources(void)
{
    bool ok = true;
    ok = ok && write_file("persons.csv", body, persons_rows(false));
    ok = ok && write_file("persons_bad.csv", body, persons_rows(true));
    ok = ok && write_file("companies.jsonl", body, companies_rows(false));
    ok = ok && write_file("companies_bad.jsonl", body, companies_rows(true));
    ok = ok && write_file("works.csv", body, works_rows());
    ok = ok && write_file("knows.jsonl", body, knows_rows(false));
    ok = ok && write_file("knows_bad.jsonl", body, knows_rows(true));
    return ok;
}

static void remove_sources(void)
{
    static const char *const names[] = {"persons.csv",         "persons_bad.csv", "more.parquet", "companies.jsonl",
                                        "companies_bad.jsonl", "works.csv",       "knows.jsonl",  "knows_bad.jsonl"};
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) remove_file(names[i]);
    cn_test_rmdir(dir);
}

/* Ids 101 to 150 with a name, as a Parquet file, written by COPY through a scratch database with write access. */
static bool write_more_parquet(void)
{
    cn_db database;
    cn_conn conn;
    char path[CN_TEST_PATH], query[512];
    scratch_path(path, CN_TEST_PATH, "ld_multi_pq");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 128ull << 20,
                               .threads = 1,
                               .file_access = CN_FS_GRANTED_ONLY};
    if (cn_open(path, strlen(path), &options, &database, &error) != CN_OK) return false;
    if (cn_fs_grant(database, dir, strlen(dir), CN_FS_READ | CN_FS_WRITE, &error) != CN_OK ||
        cn_connect(database, &conn, nullptr) != CN_OK) {
        cn_close(database);
        cn_test_remove(path);
        return false;
    }
    snprintf(query, sizeof query,
             "COPY (UNWIND range(101, 150) AS i RETURN i AS id, 'p' + toString(i) AS name) TO '%s/more.parquet' "
             "{format: 'parquet'}",
             dir);
    const bool ok = exec_text(conn, query) == CN_OK;
    return close_granted(path, database, conn) && ok;
}

/* The constraints and the existing Person, made before each load. */
static bool prepare_graph(cn_conn conn)
{
    return exec_text(conn, "CREATE CONSTRAINT person_id FOR (n:Person) REQUIRE n.id IS UNIQUE") == CN_OK &&
           exec_text(conn, "CREATE CONSTRAINT company_id FOR (n:Company) REQUIRE n.id IS UNIQUE") == CN_OK &&
           exec_text(conn, "CREATE (:Person {id: 1000, name: 'old'})") == CN_OK;
}

/* Writes the five-item load into statement. rejects skips the bad rows of the two node files and rejects a missing
 * end. */
static void load_text(const char *persons, const char *companies, const char *knows, bool rejects)
{
    const char *skip = rejects ? ", on_error: 'skip'" : "";
    snprintf(statement, sizeof statement,
             "COPY Person FROM '%s/%s' {key: 'id', header: true, types: {id: 'INTEGER'}%s}, "
             "Person FROM '%s/more.parquet' {key: 'id', format: 'parquet'}, "
             "Company FROM '%s/%s' {key: 'id', format: 'jsonl'%s}, "
             "WORKS_AT FROM '%s/works.csv' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Company', "
             "header: true}, "
             "KNOWS FROM '%s/%s' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', format: 'jsonl'}%s",
             dir, persons, skip, dir, dir, companies, skip, dir, dir, knows,
             rejects ? " OPTIONS {missing: 'reject'}" : "");
}

static bool count_is(cn_conn conn, const char *text, int64_t want)
{
    int64_t got = 0;
    if (!one_int(conn, text, &got)) return false;
    if (got != want) printf("  %s gives %lld, want %lld\n", text, (long long)got, (long long)want);
    return got == want;
}

CN_TEST(u_ld_copy_rollback_beside_writer)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn, other;
    dir_make("copy_rollback");
    CN_CHECK(open_granted("copy_rollback", 2, path, &database, &conn));
    CN_CHECK(cn_connect(database, &other, nullptr) == CN_OK);
    snprintf(text, sizeof text, "COPY P FROM '%s/more.csv' {key: 'id', header: true}", dir);
    CN_CHECK(write_file("more.csv", "id\n1\n", 5));
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(write_file("more.csv", "id\n2\n3\n", 7));
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(count_is(conn, "MATCH (p:P) RETURN count(p)", 3));
    CN_CHECK(exec_text(other, "CREATE (:Q)") == CN_OK);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    for (int i = 0; i < 2; i++) {
        if (i) {
            CN_CHECK(write_file("more.csv", "id\n2\n3\n2\n4\n5\n", 13));
            CN_CHECK(exec_text(conn, text) == CN_ERR_CONSTRAINT);
        }
        CN_CHECK(count_is(conn, "MATCH (p:P) RETURN count(p)", 1));
        CN_CHECK(count_is(conn, "MATCH (p:P {id: 1}) RETURN count(p)", 1));
        CN_CHECK(count_is(conn, "MATCH (q:Q) RETURN count(q)", 1));
    }
    CN_CHECK(cn_disconnect(other) == CN_OK);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("more.csv");
    CN_CHECK(cn_test_rmdir(dir));
}

/* The one row of a COPY result, with its n cells read as integers. */
static bool copy_row(cn_conn conn, const char *text, int64_t *cells, uint32_t n)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    uint32_t seen = 0;
    bool ok = false;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error) != CN_OK) return false;
    if (cn_execute(stmt, &result, &error) == CN_OK) {
        cn_status status;
        ok = true;
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
            uint32_t rows = 0, cols = 0;
            ok = ok && cn_result_column_count(result, &cols) == CN_OK && cn_batch_rows(batch, &rows) == CN_OK &&
                 rows == 1 && cols == n;
            for (uint32_t c = 0; ok && c < n; c++) {
                cn_value value;
                ok = cn_batch_value(batch, c, 0, &value) == CN_OK && value.type == CN_TYPE_INT64;
                if (ok) cells[c] = value.u.i64;
            }
            seen++;
            cn_batch_release(batch);
        }
        ok = ok && status == CN_EOF && seen == 1;
        cn_result_close(result);
    }
    if (!ok) printf("  %s\n  %s\n", text, cn_error_message(&error));
    cn_stmt_close(stmt);
    return ok;
}

/* A row-wise insert gets a rel_id above every rel_id that the load gave, and the loaded KNOWS read back unchanged. */
static bool check_insert(cn_conn conn)
{
    int64_t max_before = 0, sum_before = 0, sum_loaded = 0, new_id = 0;
    char query[256];
    if (!one_int(conn, "MATCH ()-[r]->() RETURN max(id(r))", &max_before)) return false;
    if (!one_int(conn, "MATCH (a)-[r:KNOWS]->(b) RETURN sum(id(r) * (a.id * 1000 + b.id))", &sum_before)) return false;
    if (!count_is(conn, "MATCH ()-[r:KNOWS]->() RETURN count(r)", LD_KNOWS)) return false;
    if (!one_int(conn, "MATCH (a:Person {id: 1}), (b:Person {id: 2}) CREATE (a)-[r:KNOWS]->(b) RETURN id(r)", &new_id))
        return false;
    if (new_id <= max_before) {
        printf("  insert rel_id %lld, not above %lld\n", (long long)new_id, (long long)max_before);
        return false;
    }
    if (!count_is(conn, "MATCH ()-[r:KNOWS]->() RETURN count(r)", LD_KNOWS + 1)) return false;
    snprintf(query, sizeof query,
             "MATCH (a)-[r:KNOWS]->(b) WHERE id(r) <= %lld RETURN sum(id(r) * (a.id * 1000 + b.id))",
             (long long)max_before);
    if (!one_int(conn, query, &sum_loaded)) return false;
    if (sum_loaded != sum_before)
        printf("  loaded KNOWS sum %lld, want %lld\n", (long long)sum_loaded, (long long)sum_before);
    return sum_loaded == sum_before;
}

static bool close_keep(cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK;
}

/* Opens the database at path with read access to the scratch directory, and connects. */
static bool open_path(const char *path, uint32_t threads, cn_db *database, cn_conn *conn)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = threads,
                               .file_access = CN_FS_GRANTED_ONLY};
    return cn_open(path, strlen(path), &options, database, &error) == CN_OK &&
           cn_fs_grant(*database, dir, strlen(dir), CN_FS_READ, &error) == CN_OK &&
           cn_connect(*database, conn, nullptr) == CN_OK;
}

/* The child: builds the graph and the load, then ends without closing the database. */
[[noreturn]] static void ld_child_load(const char *path)
{
    cn_db database;
    cn_conn conn;
    if (!open_path(path, 4, &database, &conn) || !prepare_graph(conn)) cn_test_crash(LD_CHILD_ERROR);
    load_text("persons.csv", "companies.jsonl", "knows.jsonl", false);
    if (exec_text(conn, statement) != CN_OK) cn_test_crash(LD_CHILD_ERROR);
    cn_test_crash(LD_CHILD_EXIT);
}

/* Runs this program as the child on the database path and waits; false if it could not start. */
static bool run_crash_child(const char *path, const char *test, uint32_t *code)
{
    cn_test_set_env(ld_env_child, path);
    cn_test_set_env(ld_env_dir, dir);
    const bool finished = cn_test_child_wait(test, UINT32_MAX, code, nullptr);
    cn_test_set_env(ld_env_child, nullptr);
    cn_test_set_env(ld_env_dir, nullptr);
    return finished;
}

static const char increment[] = "MATCH (n:P) SET n.v = n.v + 1";
static const char total_v[] = "MATCH (n:P) RETURN sum(n.v)";

static void kill_after_leaf(void)
{
    cn_test_crash(LD_CHILD_EXIT);
}

static _Atomic uint32_t leaves;

static void count_leaf(void)
{
    atomic_fetch_add(&leaves, 1);
}

CN_TEST(u_ld_rebuild)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn, other;
    if (cn_test_env(ld_env_child)[0] != 0) {
        snprintf(path, sizeof path, "%s", cn_test_env(ld_env_child));
        snprintf(dir, sizeof dir, "%s", cn_test_env(ld_env_dir));
        if (!open_path(path, 4, &database, &conn)) cn_test_crash(LD_CHILD_ERROR);
        store_rebuild_test_leaf = kill_after_leaf;
        (void)exec_text(conn, increment);
        cn_test_crash(LD_CHILD_ERROR);
    }
    dir_make("ld_rebuild");
    static char csv[600000] = "id,v\n";
    size_t used = 5;
    for (int i = 1; i <= 8000; i++)
        used += (size_t)snprintf(csv + used, sizeof csv - used, "%d,%d\n", i, i * 7919 % 100003);
    CN_CHECK(write_file("nodes.csv", csv, used));
    static const char rels[] = "src,dst,w\n1,1,1\n2,3,2\n2,3,3\n4,7000,4\n6000,2,5\n6000,6000,6\n";
    CN_CHECK(write_file("rels.csv", rels, sizeof rels - 1));
    CN_CHECK(open_granted("ld_rebuild", 4, path, &database, &conn));
    snprintf(text, sizeof text,
             "COPY P FROM '%s/nodes.csv' {key: 'id', header: true, types: {id: 'INTEGER', v: 'INTEGER'}}, "
             "R FROM '%s/rels.csv' {from: 'src', to: 'dst', from_label: 'P', to_label: 'P', header: true}",
             dir, dir);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE CONSTRAINT p_id FOR (n:P) REQUIRE n.id IS UNIQUE") == CN_OK);
    int64_t before, got;
    CN_CHECK(one_int(conn, total_v, &before));
    CN_CHECK(close_keep(database, conn));
    uint32_t code;
    CN_CHECK(run_crash_child(path, "u_ld_rebuild", &code) && code == LD_CHILD_EXIT);
    CN_CHECK(open_path(path, 4, &database, &conn));
    CN_CHECK(one_int(conn, total_v, &got) && got == before);
    CN_CHECK(cn_connect(database, &other, nullptr) == CN_OK);
    CN_CHECK(cn_begin(other, CN_TXN_READ_ONLY, nullptr) == CN_OK);
    CN_CHECK(one_int(other, total_v, &got) && got == before);
    CN_CHECK(exec_text(conn, increment) == CN_OK);
    CN_CHECK(one_int(other, total_v, &got) && got == before);
    CN_CHECK(cn_rollback(other) == CN_OK);
    CN_CHECK(one_int(other, total_v, &got) && got == before + 8000);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    store_rebuild_test_leaf = count_leaf;
    CN_CHECK(exec_text(conn, increment) == CN_OK);
    store_rebuild_test_leaf = nullptr;
    CN_CHECK(atomic_exchange(&leaves, 0) > 0);
    CN_CHECK(cn_begin(other, 0, nullptr) == CN_OK);
    cn_commit_info info = {.struct_size = sizeof info};
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK && info.log_bytes == 0);
    CN_CHECK(one_int(other, total_v, &got) && got == before + 8000);
    CN_CHECK(exec_text(other, "MATCH (n:P {id: 1}) SET n.v = 0") == CN_ERR_CONFLICT);
    CN_CHECK(cn_rollback(other) == CN_OK);
    before += 8000;
    CN_CHECK(one_int(conn, total_v, &got) && got == before + 8000);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    const char *detach = "MATCH (n:P) WHERE n.id > 5000 DETACH DELETE n";
    CN_CHECK(exec_text(conn, detach) == CN_OK);
    CN_CHECK(one_int(conn, "MATCH (n:P) RETURN count(n)", &got) && got == 5000);
    CN_CHECK(one_int(conn, "MATCH ()-[r:R]->() RETURN sum(r.w)", &got) && got == 6);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(one_int(conn, total_v, &got) && got == before + 8000);
    CN_CHECK(one_int(conn, "MATCH ()-[r:R]->() RETURN sum(r.w)", &got) && got == 21);
    CN_CHECK(one_int(conn, "MATCH (n:P) WHERE n.id <= 5000 RETURN sum(n.v)", &before));
    CN_CHECK(exec_text(conn, "MATCH (x:P {id: 1}) CREATE (x)-[:R {w: 100}]->(:P {id: 9000, v: 42})") == CN_OK);
    CN_CHECK(cn_begin(other, CN_TXN_READ_ONLY, nullptr) == CN_OK);
    CN_CHECK(one_int(other, "MATCH ()-[r:R]->() RETURN sum(r.w)", &got) && got == 121);
    store_rebuild_test_leaf = count_leaf;
    CN_CHECK(exec_text(conn, detach) == CN_OK);
    store_rebuild_test_leaf = nullptr;
    CN_CHECK(atomic_exchange(&leaves, 0) > 0);
    CN_CHECK(one_int(conn, "MATCH ()-[r:R]->() RETURN sum(r.w)", &got) && got == 6);
    CN_CHECK(one_int(other, "MATCH ()-[r:R]->() RETURN sum(r.w)", &got) && got == 121);
    CN_CHECK(cn_rollback(other) == CN_OK);
    CN_CHECK(one_int(conn, "MATCH (n:P {id: 9000}) RETURN count(n)", &got) && !got);
    uint32_t rows;
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, increment) == CN_OK);
    CN_CHECK(exec_text(other, "MATCH (n:P {id: 1}) SET n.v = n.v + 9") == CN_OK);
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_ERR_CONFLICT);
    store_rebuild_test_leaf = count_leaf;
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, increment) == CN_OK && !atomic_load(&leaves));
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK);
    before += 5000;
    CN_CHECK(cn_begin(other, CN_TXN_READ_ONLY, nullptr) == CN_OK);
    CN_CHECK(one_int(other, total_v, &got) && got == before + 9);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:P {id: 2}) SET n.v = n.v + 7") == CN_OK);
    CN_CHECK(exec_text(conn, increment) == CN_OK && atomic_load(&leaves));
    CN_CHECK(one_int(conn, total_v, &got) && got == before + 5016);
    CN_CHECK(exec_text(conn, "MATCH (n:P {id: 2}) SET n.v = n.v + 3") == CN_OK);
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK);
    CN_CHECK(one_int(other, total_v, &got) && got == before + 9);
    CN_CHECK(cn_rollback(other) == CN_OK);
    before += 5010;
    atomic_store(&leaves, 0);
    CN_CHECK(exec_text(conn, "MATCH (n:P) WHERE n.v > 0 SET n.v = n.v + n.id * 2, n.txt = 'ok', n.copy = n.v") ==
             CN_OK);
    CN_CHECK(atomic_load(&leaves) >= 3);
    store_rebuild_test_leaf = nullptr;
    before += 5000 * 5001;
    CN_CHECK(one_int(conn, "MATCH (n:P) WHERE n.txt = 'ok' RETURN sum(n.copy)", &got) && got == before + 9);
    char large[1600];
    snprintf(large, sizeof large, "MATCH (n:P {id: 2}) SET n.payload = '%01500d'", 1);
    CN_CHECK(exec_text(conn, large) == CN_OK);
    atomic_store(&leaves, 0);
    store_rebuild_test_leaf = count_leaf;
    CN_CHECK(exec_text(conn, "MATCH (n:P) SET n.flag = true, n.txt = 'new'") == CN_OK);
    CN_CHECK(atomic_load(&leaves) >= 2);
    CN_CHECK(one_int(conn, "MATCH (n:P {id: 2}) RETURN size(n.payload)", &got) && got == 1500);
    atomic_store(&leaves, 0);
    CN_CHECK(exec_text(conn, "MATCH (n:P) SET n.payload = null") == CN_OK && atomic_load(&leaves));
    store_rebuild_test_leaf = nullptr;
    CN_CHECK(one_int(conn, "MATCH (n:P) WHERE n.flag RETURN count(n.payload)", &got) && !got);
    CN_CHECK(cn_disconnect(other) == CN_OK);
    CN_CHECK(close_keep(database, conn));
    CN_CHECK(open_path(path, 4, &database, &conn));
    CN_CHECK(one_int(conn, total_v, &got) && got == before + 9);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(close_granted(path, database, conn));

    used = (size_t)snprintf(csv, sizeof csv, "id,v,payload\n1,7919,%01500d\n", 1);
    before = 7919;
    for (int i = 2; i <= 40000; i++) {
        int v = i * 7919 % 100003;
        before += v;
        used += (size_t)snprintf(csv + used, sizeof csv - used, "%d,%d,\n", i, v);
    }
    CN_CHECK(write_file("nodes.csv", csv, used));
    CN_CHECK(open_granted("ld_sparse", 3, path, &database, &conn));
    snprintf(text, sizeof text,
             "COPY P FROM '%s/nodes.csv' {header: true, types: {id: 'INTEGER', v: 'INTEGER', payload: 'STRING'}}", dir);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    atomic_store(&leaves, 0);
    store_rebuild_test_leaf = count_leaf;
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, increment) == CN_OK);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    uint32_t full = atomic_exchange(&leaves, 0);
    CN_CHECK(exec_text(conn, "MATCH (n:P) WHERE n.id <= 2000 SET n.v = n.v + 1") == CN_OK);
    store_rebuild_test_leaf = nullptr;
    CN_CHECK(atomic_load(&leaves) > 0 && atomic_load(&leaves) < full);
    CN_CHECK(one_int(conn, total_v, &got) && got == before + 2000);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:P) WHERE n.id % 50 = 0 DETACH DELETE n") == CN_OK);
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK);
    CN_CHECK(info.log_bytes == 0);
    CN_CHECK(one_int(conn, "MATCH (n:P) RETURN count(n)", &got) && got == 39200);
    CN_CHECK(one_int(conn, "MATCH (n:P {id: 1}) RETURN size(n.payload)", &got) && got == 1500);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    // The index gives the nodes in the order of v, which is not the order of their ids.
    CN_CHECK(one_int(conn, "MATCH (n:P) WHERE n.v > 50000 RETURN count(n)", &before) && before > 0);
    CN_CHECK(exec_text(conn, "CREATE INDEX p_v FOR (n:P) ON (n.v)") == CN_OK);
    atomic_store(&leaves, 0);
    store_rebuild_test_leaf = count_leaf;
    CN_CHECK(exec_text(conn, "MATCH (n:P) WHERE n.v > 50000 SET n.flag = true") == CN_OK);
    store_rebuild_test_leaf = nullptr;
    CN_CHECK(atomic_load(&leaves) > 0);
    CN_CHECK(one_int(conn, "MATCH (n:P) WHERE n.flag RETURN count(n)", &got) && got == before);
    CN_CHECK(one_int(conn, "MATCH (n:P) WHERE n.flag AND n.v <= 50000 RETURN count(n)", &got) && got == 0);
    CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("nodes.csv");
    remove_file("rels.csv");
    cn_test_rmdir(dir);
}

cn_status api_db_delta(cn_db handle, uint64_t *bytes, uint64_t *cap, uint64_t *tasks); /* api's test hooks */

/* Writes that leave trees without a row, then rows past the delta's cap that the drain folds into those trees. */
CN_TEST(u_ld_rebuild_empty)
{
    char path[CN_TEST_PATH], text[1024];
    cn_db database;
    cn_conn conn;
    int64_t got;
    uint32_t rows;
    dir_make("ld_rebuild_empty");
    CN_CHECK(open_granted("ld_rebuild_empty", 4, path, &database, &conn));
    for (uint32_t round = 0; round < 2; round++) {
        uint64_t bytes = 0, cap = 0, before = 0, tasks = 0;
        CN_CHECK(api_db_delta(database, &bytes, &cap, &before) == CN_OK);
        snprintf(text, sizeof text, "UNWIND range(1, 8000) AS i CREATE (:P {id: i, pad: '%0600d'})-[:R {w: i}]->(:Q)",
                 1);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        for (bool busy = true; busy || bytes > cap;) {
            struct cn_db_health health = {.struct_size = sizeof health};
            cn_test_sleep(10);
            CN_CHECK(cn_db_health(database, &health) == CN_OK && health.halted == CN_OK);
            CN_CHECK(api_db_delta(database, &bytes, &cap, &tasks) == CN_OK &&
                     api_db_maint_busy(database, &busy) == CN_OK);
        }
        CN_CHECK(tasks > before);
        CN_CHECK(one_int(conn, "MATCH (n:P)-[r:R]->(:Q) RETURN sum(n.id + r.w)", &got) && got == 8000 * 8001);
        CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
        atomic_store(&leaves, 0);
        store_rebuild_test_leaf = count_leaf;
        CN_CHECK(exec_text(conn, "MATCH (n) DETACH DELETE n") == CN_OK);
        store_rebuild_test_leaf = nullptr;
        CN_CHECK(atomic_load(&leaves) > 0);
        CN_CHECK(one_int(conn, "MATCH (n) RETURN count(n)", &got) && got == 0);
        CN_CHECK(one_int(conn, "MATCH ()-[r]->() RETURN count(r)", &got) && got == 0);
        CN_CHECK(check_rows(conn, CN_CHECK_FULL, &rows) == CN_OK && rows == 0);
        CN_CHECK(close_keep(database, conn) && open_path(path, 4, &database, &conn));
    }
    CN_CHECK(one_int(conn, "MATCH (n) RETURN count(n)", &got) && got == 0);
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}

struct writer {
    cn_conn conn;
    cn_test_event *start, *committed;
    _Atomic bool stop;
    uint32_t n;
};

static cn_test_event *start_writer;

static void wake_writer(void)
{
    cn_test_event_set(start_writer);
}

static int write_small(void *arg)
{
    struct writer *w = arg;
    if (!cn_test_event_wait(w->start, UINT32_MAX)) return 1;
    do {
        if (exec_text(w->conn, "MATCH (m:Q) SET m.v = m.v + 1") != CN_OK) return 2;
        w->n++;
        cn_test_event_set(w->committed);
    } while (!atomic_load(&w->stop));
    return 0;
}

static bool beside_writer(cn_conn conn, cn_conn other, bool explicit_txn)
{
    struct writer w = {.conn = other, .start = cn_test_event_new(), .committed = cn_test_event_new()};
    if (w.start == nullptr || w.committed == nullptr) return false;
    start_writer = w.start;
    store_rebuild_test_leaf = wake_writer;
    cn_test_thread *thread = cn_test_thread_start(write_small, &w);
    bool ok = thread != nullptr;
    uint32_t conflicts = 0;
    for (uint32_t i = 0; ok && i < 20; i++) {
        if (!explicit_txn) {
            ok = exec_text(conn, increment) == CN_OK;
            continue;
        }
        ok = cn_begin(conn, 0, nullptr) == CN_OK && exec_text(conn, increment) == CN_OK;
        if (!i && ok) ok = cn_test_event_wait(w.committed, UINT32_MAX);
        if (!ok) break;
        cn_status status = cn_commit(conn, nullptr, nullptr);
        if (status == CN_ERR_CONFLICT) {
            conflicts++;
            ok = cn_begin(conn, 0, nullptr) == CN_OK && exec_text(conn, increment) == CN_OK &&
                 cn_commit(conn, nullptr, nullptr) == CN_OK;
        } else
            ok = status == CN_OK;
    }
    ok = ok && cn_test_event_wait(w.start, 0);
    atomic_store(&w.stop, true);
    cn_test_event_set(w.start);
    int code = 1;
    if (thread != nullptr) cn_test_thread_wait(thread, UINT32_MAX, &code);
    cn_test_event_free(w.committed);
    cn_test_event_free(w.start);
    store_rebuild_test_leaf = nullptr;
    int64_t got;
    return ok && !code && w.n && (!explicit_txn || conflicts) && one_int(conn, "MATCH (m:Q) RETURN sum(m.v)", &got) &&
           got == w.n;
}

CN_TEST(u_ld_bulk_writers)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn, other;
    dir_make("bulk_writers");
    static char csv[100000] = "id,v\n";
    size_t used = 5;
    int64_t expected = 0;
    for (int i = 1; i <= 5000; i++) {
        int v = i * 7919 % 100003;
        expected += v;
        used += (size_t)snprintf(csv + used, sizeof csv - used, "%d,%d\n", i, v);
    }
    CN_CHECK(write_file("nodes.csv", csv, used));
    for (unsigned i = 0; i < 2; i++) {
        CN_CHECK(open_granted("bulk_writers", 4, path, &database, &conn));
        snprintf(text, sizeof text,
                 "COPY P FROM '%s/nodes.csv' {key: 'id', header: true, types: {id: 'INTEGER', v: 'INTEGER'}}", dir);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        CN_CHECK(exec_text(conn, "CREATE (:Q {v:0})") == CN_OK);
        CN_CHECK(cn_connect(database, &other, nullptr) == CN_OK);
        CN_CHECK(beside_writer(conn, other, i != 0));
        int64_t got;
        CN_CHECK(one_int(conn, total_v, &got) && got == expected + 5000 * 20);
        CN_CHECK(cn_disconnect(other) == CN_OK);
        CN_CHECK(close_granted(path, database, conn));
    }
    remove_file("nodes.csv");
    cn_test_rmdir(dir);
}

enum : uint32_t { COPY_COLS = 7, COPY_NODES_LOADED = 1, COPY_REJECTED = 4 };

/* The load at each thread count gives the same node ids and rel_ids, the counts, and a row-wise insert above every
 * loaded rel_id. Then a reopen, a crash, a missing end and the reject option, each on its own database. */
CN_TEST(u_ld_multi_source)
{
    if (cn_test_env(ld_env_child)[0] != 0) {
        snprintf(dir, sizeof dir, "%s", cn_test_env(ld_env_dir));
        ld_child_load(cn_test_env(ld_env_child));
    }

    dir_make("ld_multi");
    CN_CHECK(write_sources());
    CN_CHECK(write_more_parquet());

    int64_t want[4] = {0};
    for (uint32_t i = 0; i < sizeof ld_threads / sizeof ld_threads[0]; i++) {
        static char path[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        int64_t got[4] = {0};
        CN_CHECK(open_granted("ld_multi_run", ld_threads[i], path, &database, &conn));
        CN_CHECK(prepare_graph(conn));
        load_text("persons.csv", "companies.jsonl", "knows.jsonl", false);
        CN_CHECK(exec_text(conn, statement) == CN_OK);
        CN_CHECK(count_is(conn, "MATCH (n:Person) RETURN count(n)", 151));
        CN_CHECK(count_is(conn, "MATCH (n:Company) RETURN count(n)", 50));
        CN_CHECK(count_is(conn, "MATCH ()-[r:WORKS_AT]->() RETURN count(r)", 150));
        CN_CHECK(count_is(conn, "MATCH ()-[r:KNOWS]->() RETURN count(r)", LD_KNOWS));
        CN_CHECK(one_int(conn, "MATCH (n:Person) RETURN sum(id(n) * (n.id + 1))", &got[0]));
        CN_CHECK(one_int(conn, "MATCH (n:Company) RETURN sum(id(n) * (n.id + 3))", &got[1]));
        CN_CHECK(one_int(conn, "MATCH (a)-[r:WORKS_AT]->(b) RETURN sum(id(r) * (a.id + 1))", &got[2]));
        CN_CHECK(one_int(conn, "MATCH (a)-[r:KNOWS]->(b) RETURN sum(id(r) * (a.id * 1000 + b.id))", &got[3]));
        if (i == 0) memcpy(want, got, sizeof want);
        for (uint32_t c = 0; c < 4; c++) {
            if (got[c] != want[c])
                printf("  N=%u: sum %u gives %lld, N=1 gave %lld\n", ld_threads[i], c, (long long)got[c],
                       (long long)want[c]);
            CN_CHECK(got[c] == want[c]);
        }
        CN_CHECK(check_insert(conn));
        CN_CHECK(close_granted(path, database, conn));
    }

    {
        static char path[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        CN_CHECK(open_granted("ld_multi_reopen", 4, path, &database, &conn));
        CN_CHECK(prepare_graph(conn));
        load_text("persons.csv", "companies.jsonl", "knows.jsonl", false);
        CN_CHECK(exec_text(conn, statement) == CN_OK);
        CN_CHECK(close_keep(database, conn));
        CN_CHECK(open_path(path, 4, &database, &conn));
        CN_CHECK(check_insert(conn));
        CN_CHECK(close_granted(path, database, conn));
    }

    {
        static char path[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        uint32_t code = 0;
        scratch_path(path, sizeof path, "ld_multi_crash");
        cn_test_remove(path);
        const bool finished = run_crash_child(path, ld_test_id, &code);
        if (!finished || code != LD_CHILD_EXIT)
            printf("  child: finished %d, exit code %lu\n", finished, (unsigned long)code);
        CN_CHECK(finished && code == LD_CHILD_EXIT);
        CN_CHECK(open_path(path, 4, &database, &conn));
        CN_CHECK(check_insert(conn));
        CN_CHECK(close_granted(path, database, conn));
    }

    {
        static char path[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        CN_CHECK(open_granted("ld_multi_bad", 4, path, &database, &conn));
        CN_CHECK(prepare_graph(conn));
        load_text("persons.csv", "companies.jsonl", "knows_bad.jsonl", false);
        CN_CHECK(exec_text(conn, statement) != CN_OK);
        CN_CHECK(count_is(conn, "MATCH (n:Person) RETURN count(n)", 1));
        CN_CHECK(count_is(conn, "MATCH (n:Company) RETURN count(n)", 0));
        CN_CHECK(close_granted(path, database, conn));
    }

    {
        static char path[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        int64_t cells[COPY_COLS] = {0};
        CN_CHECK(open_granted("ld_multi_rej", 4, path, &database, &conn));
        CN_CHECK(prepare_graph(conn));
        load_text("persons_bad.csv", "companies_bad.jsonl", "knows_bad.jsonl", true);
        CN_CHECK(copy_row(conn, statement, cells, COPY_COLS));
        CN_CHECK(cells[COPY_NODES_LOADED] == 200 && cells[COPY_REJECTED] == 3);
        CN_CHECK(count_is(conn, "MATCH (n:Person) RETURN count(n)", 151));
        CN_CHECK(count_is(conn, "MATCH (n:Company) RETURN count(n)", 50));
        CN_CHECK(count_is(conn, "MATCH ()-[r:KNOWS]->() RETURN count(r)", LD_KNOWS));
        CN_CHECK(close_granted(path, database, conn));
    }

    remove_sources();
}

/* 2^32 + 5 parallel R relationships from P 1 to P 2, generated as the loader's sorted runs (ld_test_synthetic), take
 * the fast path with the rel_ids of ranks 0 to 2^32 + 4; a CREATE between the pair then gets the next one, and an
 * append-path load of two S relationships from P 3 the two after. The full count takes about 40 minutes in a release
 * build and hours in a debug one, past ctest's 300 s, so it runs when CN_TEST_PAST_2_32 is set, and 2^22 + 5 otherwise.
 */
CN_TEST(u_ld_parallel_past_2_32)
{
    char path[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn;
    int64_t cells[7] = {0}, got = 0;
    static const char nodes[] = "id\n1\n2\n3\n", rels[] = "src,dst\n3,1\n3,2\n";
    const int64_t par_n = (int64_t)(getenv("CN_TEST_PAST_2_32") != nullptr ? 1ull << 32 : 1ull << 22) + 5;
    printf("  %lld relationships\n", (long long)par_n);
    dir_make("ld_par");
    CN_CHECK(write_file("nodes.csv", nodes, sizeof nodes - 1) && write_file("rels.csv", rels, sizeof rels - 1));
    CN_CHECK(open_granted("ld_par", 4, path, &database, &conn));
    ld_test_synthetic =
        (struct ld_synthetic){.n = (uint64_t)par_n, .src = 0, .dst = 1, .type = {(const uint8_t *)"R", 1}};
    snprintf(text, sizeof text, "COPY P FROM '%s/nodes.csv' {key: 'id', header: true}", dir);
    const bool loaded = copy_row(conn, text, cells, 7);
    ld_test_synthetic = (struct ld_synthetic){0};
    CN_CHECK(loaded && cells[0] == par_n + 3 && cells[1] == 3 && cells[2] == par_n && cells[5] == 0);
    // The sequences of a new instance start at 1, so the ranks 0 to 2^32 + 4 are the ids 1 to 2^32 + 5: the first is 1,
    // the count is all of them, and the next id goes to the CREATE. The loader checks the id of every reverse and type
    // entry.
    CN_CHECK(one_int(conn, "MATCH (a:P {id: 1})-[r:R]->(b:P {id: 2}) RETURN id(r) LIMIT 1", &got) && got == 1);
    CN_CHECK(one_int(conn, "MATCH ()-[r:R]->() RETURN count(r)", &got) && got == par_n);
    CN_CHECK(one_int(conn, "MATCH (a:P {id: 1}), (b:P {id: 2}) CREATE (a)-[r:R]->(b) RETURN id(r)", &got) &&
             got == par_n + 1);
    CN_CHECK(exec_text(conn, "CREATE CONSTRAINT p_id FOR (n:P) REQUIRE n.id IS UNIQUE") == CN_OK);
    snprintf(text, sizeof text,
             "COPY S FROM '%s/rels.csv' {from: 'src', to: 'dst', from_label: 'P', to_label: 'P', header: true}", dir);
    CN_CHECK(copy_row(conn, text, cells, 7) && cells[2] == 2);
    CN_CHECK(one_int(conn, "MATCH (:P {id: 3})-[r:S]->(:P {id: 1}) RETURN id(r)", &got) && got == par_n + 2);
    CN_CHECK(one_int(conn, "MATCH (:P {id: 3})-[r:S]->(:P {id: 2}) RETURN id(r)", &got) && got == par_n + 3);
    CN_CHECK(close_granted(path, database, conn));
    remove_file("nodes.csv");
    remove_file("rels.csv");
    cn_test_rmdir(dir);
}
