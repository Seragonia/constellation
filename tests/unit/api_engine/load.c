/* Loads through COPY at several worker counts: which duplicate a policy keeps, and the ids a load gives, do not depend
 * on N. */
#include "engine_test.h"
#include "ld.h"

#include <stdlib.h>

static cn_error error;
static char dir[MAX_PATH];

/* The first cell of the statement's only row as an integer; false when it fails or gives anything else. */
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
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *file = fopen(path, "wb");
    if (file == nullptr) return false;
    const bool wrote = fwrite(bytes, 1, n, file) == n;
    return fclose(file) == 0 && wrote;
}

static void remove_file(const char *name)
{
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    DeleteFileA(path);
}

/* A database at N workers whose statements may read the scratch directory. */
static bool open_granted(const char *name, uint32_t threads, char *path, cn_db *database, cn_conn *conn)
{
    char tagged[64];
    snprintf(tagged, sizeof tagged, "%s_%u", name, threads);
    scratch_path(path, MAX_PATH, tagged);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = 256ull << 20,
                               .threads = threads,
                               .file_access = CN_FS_GRANTED_ONLY};
    return cn_open(path, strlen(path), &options, database, &error) == CN_OK &&
           cn_fs_grant(*database, dir, strlen(dir), CN_FS_READ, &error) == CN_OK &&
           cn_connect(*database, conn, nullptr) == CN_OK;
}

static bool close_granted(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && DeleteFileA(path);
}

static void dir_make(const char *name)
{
    CreateDirectoryA(CN_SCRATCH_DIR, nullptr);
    snprintf(dir, sizeof dir, "%s/%s_%lu", CN_SCRATCH_DIR, name, GetCurrentProcessId());
    CreateDirectoryA(dir, nullptr);
}

static const uint32_t every_n[] = {1, 4, 16};

CN_TEST(u_ld_empty_source)
{
    char path[MAX_PATH], text[512];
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
    CN_CHECK(RemoveDirectoryA(dir));
}

CN_TEST(u_ld_string_header)
{
    char path[MAX_PATH], text[512], csv[1002] = "v\n";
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
    CN_CHECK(RemoveDirectoryA(dir));
}

enum : uint32_t { DUP_KEYS = 1000, DUP_ROWS = 60000 };

/* Rows whose keys repeat across the whole file: first keeps each key's first row and last its last, at every N. */
CN_TEST(u_ld_duplicates_order)
{
    static char csv[DUP_ROWS * 24 + 32];
    size_t len = (size_t)snprintf(csv, sizeof csv, "id,row\n");
    for (uint32_t row = 0; row < DUP_ROWS; row++)
        len += (size_t)snprintf(csv + len, sizeof csv - len, "%u,%u\n", (row * 7919u) % DUP_KEYS, row);
    dir_make("ld_dups");
    CN_CHECK(write_file("dups.csv", csv, len));
    // The first row of key k is the smallest row with row * 7919 = k (mod 1000), the last the largest.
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
        char path[MAX_PATH], text[512];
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
    RemoveDirectoryA(dir);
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
        char path[MAX_PATH], text[768];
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
    RemoveDirectoryA(dir);
}

/* JSON Lines whose lines name different keys: the columns, node ids and rel_ids are the same at N = 1, 4 and 16. */
CN_TEST(u_ld_ids_deterministic_json)
{
    static char nodes[IDS_NODES * 48 + 32], rels[IDS_RELS * 64 + 32];
    size_t n_len = 0, r_len = 0;
    for (uint32_t i = 0; i < IDS_NODES; i++)
        n_len += (size_t)snprintf(nodes + n_len, sizeof nodes - n_len, "{\"p%u\":%u,\"kind\":\"%c\",\"id\":%u}\n", i % 5,
                                  i, "ABC"[(i * 31) % 3], i);
    for (uint32_t i = 0; i < IDS_RELS; i++)
        r_len += (size_t)snprintf(rels + r_len, sizeof rels - r_len, "{\"src\":%u,\"dst\":%u,\"t\":\"%c\",\"w%u\":%u}\n",
                                  (i * 13) % IDS_NODES, (i * 17 + 5) % IDS_NODES, "XY"[(i * 7) % 2], i % 3, i);
    dir_make("ld_ids_json");
    CN_CHECK(write_file("nodes.jsonl", nodes, n_len) && write_file("rels.jsonl", rels, r_len));
    int64_t want[5] = {0};
    for (uint32_t i = 0; i < sizeof every_n / sizeof every_n[0]; i++) {
        char path[MAX_PATH], text[768];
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
        CN_CHECK(one_int(conn, "MATCH (n:A) RETURN sum(id(n) * (coalesce(n.p0, n.p1, n.p2, n.p3, n.p4) + 3))", &got[1]));
        CN_CHECK(one_int(conn, "MATCH ()-[r:X]->() RETURN sum(id(r) * (coalesce(r.w0, r.w1, r.w2) + 1))", &got[2]));
        CN_CHECK(one_int(conn, "MATCH ()-[r:Y]->() RETURN sum(id(r) * (coalesce(r.w0, r.w1, r.w2) + 7))", &got[3]));
        CN_CHECK(one_int(conn, "MATCH (n:P) WHERE n.p3 IS NOT NULL RETURN count(n)", &got[4]) && got[4] == IDS_NODES / 5);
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
    RemoveDirectoryA(dir);
}

enum : uint32_t {
    LD_PERSONS = 100,
    LD_MORE = 50,
    LD_COMPANIES = 50,
    LD_KNOWS = 201,
    LD_CHILD_EXIT = 9,
    LD_CHILD_ERROR = 10,
    LD_WAIT_MS = 120000,
};

static const char ld_env_child[] = "CN_LD_MULTI_CHILD";
static const char ld_env_dir[] = "CN_LD_MULTI_DIR";
static const char ld_test_id[] = "u_ld_multi_source";
static const uint32_t ld_threads[] = {1, 4};

static char body[16384];
static char statement[2048];

/* Rows of persons.csv, or of persons_bad.csv with one row whose id is not an integer (the load declares id INTEGER, as
 * the sample would otherwise read the column as text); written into body. */
static size_t persons_rows(bool bad)
{
    size_t len = (size_t)snprintf(body, sizeof body, "id,name\n");
    for (uint32_t p = 1; p <= LD_PERSONS; p++)
        len += (size_t)snprintf(body + len, sizeof body - len, "%u,n%u\n", p, p);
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

/* The 200 generated lines and the line to Person 1000; bad_end adds a line to a Person that does not exist. */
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
    static const char *const names[] = {"persons.csv",     "persons_bad.csv",  "more.parquet",
                                        "companies.jsonl", "companies_bad.jsonl", "works.csv",
                                        "knows.jsonl",     "knows_bad.jsonl"};
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) remove_file(names[i]);
    RemoveDirectoryA(dir);
}

/* Ids 101 to 150 with a name, as a Parquet file, written by COPY through a scratch database with write access. */
static bool write_more_parquet(void)
{
    cn_db database;
    cn_conn conn;
    char path[MAX_PATH], query[512];
    scratch_path(path, MAX_PATH, "ld_multi_pq");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = 128ull << 20,
                               .threads = 1,
                               .file_access = CN_FS_GRANTED_ONLY};
    if (cn_open(path, strlen(path), &options, &database, &error) != CN_OK) return false;
    if (cn_fs_grant(database, dir, strlen(dir), CN_FS_READ | CN_FS_WRITE, &error) != CN_OK ||
        cn_connect(database, &conn, nullptr) != CN_OK) {
        cn_close(database);
        DeleteFileA(path);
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

/* The five-item load into statement. rejects skips bad rows of the two node files and rejects a missing end. */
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
             dir, persons, skip, dir, dir, companies, skip, dir, dir, knows, rejects ? " OPTIONS {missing: 'reject'}" : "");
}

static bool count_is(cn_conn conn, const char *text, int64_t want)
{
    int64_t got = 0;
    if (!one_int(conn, text, &got)) return false;
    if (got != want) printf("  %s gives %lld, want %lld\n", text, (long long)got, (long long)want);
    return got == want;
}

/* The one row of a COPY result, its n cells read as integers. */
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

/* A row-wise insert gets a rel_id above every rel_id the load gave, and the loaded KNOWS read back unchanged. */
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
                               .memory_limit = 256ull << 20,
                               .threads = threads,
                               .file_access = CN_FS_GRANTED_ONLY};
    return cn_open(path, strlen(path), &options, database, &error) == CN_OK &&
           cn_fs_grant(*database, dir, strlen(dir), CN_FS_READ, &error) == CN_OK &&
           cn_connect(*database, conn, nullptr) == CN_OK;
}

[[noreturn]] static void ld_child_exit(uint32_t code)
{
    TerminateProcess(GetCurrentProcess(), code);
    abort();
}

/* The child: builds the graph and the load, then ends without closing the database. */
[[noreturn]] static void ld_child_load(const char *path)
{
    cn_db database;
    cn_conn conn;
    if (!open_path(path, 4, &database, &conn) || !prepare_graph(conn)) ld_child_exit(LD_CHILD_ERROR);
    load_text("persons.csv", "companies.jsonl", "knows.jsonl", false);
    if (exec_text(conn, statement) != CN_OK) ld_child_exit(LD_CHILD_ERROR);
    ld_child_exit(LD_CHILD_EXIT);
}

/* Runs this program as the child on the database path and waits; false if it did not end within the wait. */
static bool run_crash_child(const char *path, DWORD *code)
{
    char exe[MAX_PATH], line[MAX_PATH + 64];
    const DWORD exe_len = GetModuleFileNameA(nullptr, exe, sizeof exe);
    if (exe_len == 0 || exe_len >= sizeof exe) return false;
    snprintf(line, sizeof line, "\"%s\" %s", exe, ld_test_id);
    SetEnvironmentVariableA(ld_env_child, path);
    SetEnvironmentVariableA(ld_env_dir, dir);
    STARTUPINFOA start = {.cb = sizeof start};
    PROCESS_INFORMATION child;
    const BOOL started =
        CreateProcessA(exe, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &child);
    SetEnvironmentVariableA(ld_env_child, nullptr);
    SetEnvironmentVariableA(ld_env_dir, nullptr);
    if (!started) return false;
    const bool finished = WaitForSingleObject(child.hProcess, LD_WAIT_MS) == WAIT_OBJECT_0;
    if (!finished) TerminateProcess(child.hProcess, LD_CHILD_ERROR);
    GetExitCodeProcess(child.hProcess, code);
    CloseHandle(child.hProcess);
    CloseHandle(child.hThread);
    return finished;
}

enum : uint32_t { COPY_COLS = 7, COPY_NODES_LOADED = 1, COPY_REJECTED = 4 };

/* The load at each thread count gives the same node ids and rel_ids, the counts, and a row-wise insert above every
 * loaded rel_id. Then a reopen, a crash, a missing end and the reject option, each on its own database. */
CN_TEST(u_ld_multi_source)
{
    char child[MAX_PATH];
    const DWORD child_len = GetEnvironmentVariableA(ld_env_child, child, sizeof child);
    if (child_len > 0 && child_len < sizeof child) {
        GetEnvironmentVariableA(ld_env_dir, dir, sizeof dir);
        ld_child_load(child);
    }

    dir_make("ld_multi");
    CN_CHECK(write_sources());
    CN_CHECK(write_more_parquet());

    int64_t want[4] = {0};
    for (uint32_t i = 0; i < sizeof ld_threads / sizeof ld_threads[0]; i++) {
        char path[MAX_PATH];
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
        char path[MAX_PATH];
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
        char path[MAX_PATH];
        cn_db database;
        cn_conn conn;
        DWORD code = 0;
        scratch_path(path, sizeof path, "ld_multi_crash");
        DeleteFileA(path);
        const bool finished = run_crash_child(path, &code);
        if (!finished || code != LD_CHILD_EXIT)
            printf("  child: finished %d, exit code %lu\n", finished, (unsigned long)code);
        CN_CHECK(finished && code == LD_CHILD_EXIT);
        CN_CHECK(open_path(path, 4, &database, &conn));
        CN_CHECK(check_insert(conn));
        CN_CHECK(close_granted(path, database, conn));
    }

    {
        char path[MAX_PATH];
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
        char path[MAX_PATH];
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

/* 2^32 + 5 parallel R relationships from P 1 to P 2, generated as the loader's sorted runs (ld_test_synthetic), take the
 * fast path with the rel_ids of ranks 0 to 2^32 + 4; a CREATE between the pair then gets the next one, and an
 * append-path load of two S relationships from P 3 the two after. The full count takes about 40 minutes in a release
 * build and hours in a debug one, past ctest's 300 s, so it runs when CN_TEST_PAST_2_32 is set, and 2^22 + 5 otherwise. */
CN_TEST(u_ld_parallel_past_2_32)
{
    char path[MAX_PATH], text[512];
    cn_db database;
    cn_conn conn;
    int64_t cells[7] = {0}, got = 0;
    static const char nodes[] = "id\n1\n2\n3\n", rels[] = "src,dst\n3,1\n3,2\n";
    const int64_t par_n = (int64_t)(getenv("CN_TEST_PAST_2_32") != nullptr ? 1ull << 32 : 1ull << 22) + 5;
    printf("  %lld relationships\n", (long long)par_n);
    dir_make("ld_par");
    CN_CHECK(write_file("nodes.csv", nodes, sizeof nodes - 1) && write_file("rels.csv", rels, sizeof rels - 1));
    CN_CHECK(open_granted("ld_par", 4, path, &database, &conn));
    ld_test_synthetic = (struct ld_synthetic){.n = (uint64_t)par_n, .src = 0, .dst = 1, .type = {(const uint8_t *)"R", 1}};
    snprintf(text, sizeof text, "COPY P FROM '%s/nodes.csv' {key: 'id', header: true}", dir);
    const bool loaded = copy_row(conn, text, cells, 7);
    ld_test_synthetic = (struct ld_synthetic){0};
    CN_CHECK(loaded && cells[0] == par_n + 3 && cells[1] == 3 && cells[2] == par_n && cells[5] == 0);
    // A new instance's sequences start at 1, so the ranks 0 to 2^32 + 4 are the ids 1 to 2^32 + 5: the first is 1, the
    // count is all of them, and the next id goes to the CREATE. The loader checks every reverse and type entry's id.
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
    RemoveDirectoryA(dir);
}
