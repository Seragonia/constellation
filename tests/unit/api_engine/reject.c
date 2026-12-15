/* COPY with rejected rows through the C API (u_api_copy_reject): on_error skip and missing reject write the rejected rows to
 * a reject file under a granted directory, and the result row counts them. A reject file outside the grant, an existing
 * one, and a reject_limit the load passes each fail with nothing loaded; the failed reject file is not left behind. */
#include <stdio.h>
#include <string.h>

#include "engine_test.h"

static char rej_granted[MAX_PATH], rej_outside[MAX_PATH];
static const char rej_persons[] = "id,name,age\n1,Ann,30\n2,Bob,25\n3,Cid\n4,Dan,40\n";
static const char rej_knows[] = "src,dst,since\n1,2,2020\n2,9,2021\n8,1,2022\n2,4\n4,1,2023\n";
static const char rej_row_text[] = "9,3,2,0,4,0,0,";

static bool rej_write(const char *path, const char *bytes)
{
    FILE *file = fopen(path, "wb");
    if (file == nullptr) return false;
    const size_t n = strlen(bytes);
    const bool wrote = fwrite(bytes, 1, n, file) == n;
    return fclose(file) == 0 && wrote;
}

/* The granted directory with the two files, and one outside the grant. */
static bool rej_files(void)
{
    char path[MAX_PATH];
    CreateDirectoryA(CN_SCRATCH_DIR, nullptr);
    snprintf(rej_granted, sizeof rej_granted, "%s/rej_%lu", CN_SCRATCH_DIR, GetCurrentProcessId());
    snprintf(rej_outside, sizeof rej_outside, "%s/rej_%lu_out", CN_SCRATCH_DIR, GetCurrentProcessId());
    CreateDirectoryA(rej_granted, nullptr);
    CreateDirectoryA(rej_outside, nullptr);
    snprintf(path, sizeof path, "%s/persons.csv", rej_granted);
    if (!rej_write(path, rej_persons)) return false;
    snprintf(path, sizeof path, "%s/knows.csv", rej_granted);
    return rej_write(path, rej_knows);
}

static void rej_files_remove(void)
{
    char path[MAX_PATH];
    const char *names[] = {"persons.csv", "knows.csv", "rej.csv", "rej_exists.csv"};
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", rej_granted, names[i]);
        DeleteFileA(path);
    }
    snprintf(path, sizeof path, "%s/rej.csv", rej_outside);
    DeleteFileA(path);
    RemoveDirectoryA(rej_granted);
    RemoveDirectoryA(rej_outside);
}

static cn_status rej_open(const char *path, cn_db *out)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = 64ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    const cn_status status = cn_open(path, strlen(path), &options, out, nullptr);
    if (status != CN_OK) return status;
    return cn_fs_grant(*out, rej_granted, strlen(rej_granted), CN_FS_READ | CN_FS_WRITE, nullptr);
}

/* Runs text, its parameters bound by bind when set, and writes its integer cells, row by row, as "v,v,...,"; the
 * status of the first call that failed. */
static cn_status rej_rows_bound(cn_conn conn, const char *text, cn_status (*bind)(cn_stmt), char *row, size_t cap)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    size_t used = 0;
    row[0] = '\0';
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    if (bind != nullptr) status = bind(stmt);
    if (status == CN_OK) status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
            uint32_t rows = 0, cols = 0;
            if (cn_result_column_count(result, &cols) != CN_OK || cn_batch_rows(batch, &rows) != CN_OK) return CN_ERR_INTERNAL;
            for (uint32_t r = 0; r < rows; r++)
                for (uint32_t c = 0; c < cols; c++) {
                    cn_value value;
                    if (cn_batch_value(batch, c, r, &value) != CN_OK) return CN_ERR_INTERNAL;
                    if (value.type == CN_TYPE_INT64 && used < cap)
                        used += (size_t)snprintf(row + used, cap - used, "%lld,", (long long)value.u.i64);
                }
            if (cn_batch_release(batch) != CN_OK) return CN_ERR_INTERNAL;
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

static cn_status rej_rows(cn_conn conn, const char *text, char *row, size_t cap)
{
    return rej_rows_bound(conn, text, nullptr, row, cap);
}

/* The COPY of both files, with the OPTIONS map options (the text between its braces). */
static cn_status rej_copy(cn_conn conn, const char *options, char *row, size_t cap)
{
    char text[1024];
    snprintf(text, sizeof text,
             "COPY Person FROM '%s/persons.csv' {key: 'id', header: true, on_error: 'skip'}, "
             "KNOWS FROM '%s/knows.csv' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', header: true, "
             "on_error: 'skip'} OPTIONS {%s}",
             rej_granted, rej_granted, options);
    return rej_rows(conn, text, row, cap);
}

static bool rej_read(const char *path, char *out, size_t cap)
{
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return false;
    const size_t n = fread(out, 1, cap - 1, file);
    fclose(file);
    out[n] = '\0';
    return true;
}

/* The records of a reject file: each ends with a quote and a newline, and a raw record may hold newlines of its own. */
static size_t rej_records(const char *text)
{
    size_t records = 0;
    for (size_t i = 0; text[i] != '\0' && text[i + 1] != '\0'; i++)
        records += text[i] == '"' && text[i + 1] == '\n';
    return records;
}

static bool rej_count(cn_conn conn, const char *text, const char *want)
{
    char row[64];
    return rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, want) == 0;
}

CN_TEST(u_api_copy_reject)
{
    cn_db database;
    cn_conn conn;
    char path[MAX_PATH], db_path[MAX_PATH], options[512], row[256];
    static char text[4096];
    CN_CHECK(rej_files());
    snprintf(path, sizeof path, "%s/rej.csv", rej_granted);

    // Skip and reject to a granted file: the row counts the rejects, the file has them, the graph has the rest.
    scratch_path(db_path, sizeof db_path, "rej_copy_reject");
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(options, sizeof options, "missing: 'reject', reject: '%s'", path);
    CN_CHECK(rej_copy(conn, options, row, sizeof row) == CN_OK && strcmp(row, rej_row_text) == 0);
    CN_CHECK(rej_read(path, text, sizeof text));
    CN_CHECK(strstr(text, "\"no target node\"") != nullptr && strstr(text, "\"no source node\"") != nullptr);
    CN_CHECK(strstr(text, "fewer fields than columns") != nullptr && rej_records(text) == 4);
    // One numbering: data rows count from 1 under the header, and the records come in source order, then row order.
    const char *first = strstr(text, "0,3,"), *second = strstr(text, "\n1,2,,\"no target node\""),
               *third = strstr(text, "\n1,3,,\"no source node\""), *fourth = strstr(text, "\n1,4,");
    CN_CHECK(first == text && second != nullptr && third != nullptr && fourth != nullptr);
    CN_CHECK(first < second && second < third && third < fourth);
    CN_CHECK(rej_count(conn, "MATCH (n:Person) RETURN count(*)", "3,"));
    CN_CHECK(rej_count(conn, "MATCH ()-[r:KNOWS]->() RETURN count(*)", "2,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    DeleteFileA(path);

    // Skip with no reject file: the same counts, nothing written.
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(rej_copy(conn, "missing: 'reject'", row, sizeof row) == CN_OK && strcmp(row, rej_row_text) == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));

    // A reject file outside the grant: refused before anything loads.
    snprintf(path, sizeof path, "%s/rej.csv", rej_outside);
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(options, sizeof options, "missing: 'reject', reject: '%s'", path);
    CN_CHECK(rej_copy(conn, options, row, sizeof row) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES);
    CN_CHECK(rej_count(conn, "MATCH (n) RETURN count(*)", "0,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));

    // An existing reject file is not replaced.
    snprintf(path, sizeof path, "%s/rej_exists.csv", rej_granted);
    CN_CHECK(rej_write(path, "keep\n"));
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(options, sizeof options, "missing: 'reject', reject: '%s'", path);
    CN_CHECK(rej_copy(conn, options, row, sizeof row) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(rej_read(path, text, sizeof text) && strcmp(text, "keep\n") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));

    // A reject_limit the load passes: the load fails with nothing loaded, and the reject file is not left behind.
    snprintf(path, sizeof path, "%s/rej.csv", rej_granted);
    DeleteFileA(path);
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(options, sizeof options, "missing: 'reject', reject: '%s', reject_limit: 3", path);
    CN_CHECK(rej_copy(conn, options, row, sizeof row) == CN_ERR_IMPORT_LIMIT);
    CN_CHECK(GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES);
    CN_CHECK(rej_count(conn, "MATCH (n) RETURN count(*)", "0,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    rej_files_remove();
}

/* The COPY of persons.csv and the relationship file knows, or of the relationship file alone, under missing 'create'. */
static cn_status cre_copy(cn_conn conn, bool persons, const char *knows, const char *options, char *row, size_t cap)
{
    char text[1024], nodes[256] = "";
    if (persons)
        snprintf(nodes, sizeof nodes, "Person FROM '%s/persons.csv' {key: 'id', header: true, on_error: 'skip'}, ",
                 rej_granted);
    snprintf(text, sizeof text,
             "COPY %sKNOWS FROM '%s/%s' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', header: true, "
             "on_error: 'skip'} OPTIONS {missing: 'create'%s}",
             nodes, rej_granted, knows, options);
    return rej_rows(conn, text, row, cap);
}

CN_TEST(u_api_copy_missing_create)
{
    cn_db database;
    cn_conn conn;
    char path[MAX_PATH], db_path[MAX_PATH], row[256];
    CN_CHECK(rej_files());
    snprintf(path, sizeof path, "%s/knows2.csv", rej_granted);
    CN_CHECK(rej_write(path, "src,dst\n1,9\n9,9\n7,2\n"));
    scratch_path(db_path, sizeof db_path, "rej_copy_create");

    // A new graph: ends 9 and 8 get a node each, ends of loaded rows (1, 2, 4) get none.
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cre_copy(conn, true, "knows.csv", "", row, sizeof row) == CN_OK && strcmp(row, "9,3,4,0,2,0,2,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:Person) RETURN count(*)", "5,"));
    CN_CHECK(rej_count(conn, "MATCH (n:Person) WHERE n.id = 9 OR n.id = 8 RETURN count(*)", "2,"));
    CN_CHECK(rej_count(conn, "MATCH (:Person {id: 2})-[:KNOWS]->(m:Person {id: 9}) RETURN count(*)", "1,"));
    CN_CHECK(rej_count(conn, "MATCH ()-[r:KNOWS]->() RETURN count(*)", "4,"));

    // Appending relationships alone: the graph must declare Person's key before its ends can be matched or created.
    CN_CHECK(cre_copy(conn, false, "knows2.csv", "", row, sizeof row) == CN_ERR_CONSTRAINT);
    CN_CHECK(rej_rows(conn, "CREATE CONSTRAINT p_id FOR (n:Person) REQUIRE n.id IS UNIQUE", row, sizeof row) == CN_OK);
    // 9 is a node now and 7 is not; 9 twice is one end, not a duplicate.
    CN_CHECK(cre_copy(conn, false, "knows2.csv", "", row, sizeof row) == CN_OK && strcmp(row, "3,0,3,0,0,0,1,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:Person) RETURN count(*)", "6,"));
    CN_CHECK(rej_count(conn, "MATCH (:Person {id: 7})-[:KNOWS]->(:Person {id: 2}) RETURN count(*)", "1,"));
    CN_CHECK(rej_count(conn, "MATCH (:Person {id: 9})-[:KNOWS]->(:Person {id: 9}) RETURN count(*)", "1,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));

    // Relationships alone: every end is created once, with the key label and no property.
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cre_copy(conn, false, "knows2.csv", "", row, sizeof row) == CN_OK && strcmp(row, "3,0,3,0,0,0,4,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:Person) RETURN count(*)", "4,"));
    CN_CHECK(rej_count(conn, "MATCH (n:Person)-[:KNOWS]->(n) RETURN count(*)", "1,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));

    // Batched: an end created in one batch is an existing node for the next.
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cre_copy(conn, true, "knows.csv", ", batch_rows: 2", row, sizeof row) == CN_OK &&
             strcmp(row, "9,3,4,0,2,0,2,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:Person) RETURN count(*)", "5,"));
    CN_CHECK(rej_count(conn, "MATCH ()-[r:KNOWS]->() RETURN count(*)", "4,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    DeleteFileA(path);
    rej_files_remove();
}

/* A label name and a source path above 1,000 bytes, each a temp large value in the plan. */
CN_TEST(u_api_copy_long_names)
{
    cn_db database;
    cn_conn conn;
    char db_path[MAX_PATH], row[256];
    static char label[1301], dots[1801], text[8192];
    CN_CHECK(rej_files());
    memset(label, 'L', sizeof label - 1);
    for (uint32_t i = 0; i + 2 < sizeof dots; i += 2)
        memcpy(dots + i, "./", 2);
    scratch_path(db_path, sizeof db_path, "rej_copy_long");
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text, "COPY `%s` FROM '%s/%spersons.csv' {key: 'id', header: true, on_error: 'skip'}", label,
             rej_granted, dots);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "4,3,0,0,1,0,0,") == 0);
    snprintf(text, sizeof text, "MATCH (n:`%s`) RETURN count(*)", label);
    CN_CHECK(rej_count(conn, text, "3,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    rej_files_remove();
}

/* A COPY of text into an empty graph that declares a uniqueness constraint on age and an index on name, in bulk or
 * row-wise: the status, and the result row when it succeeds. */
static cn_status cons_copy(const char *db_name, bool bulk, const char *ages, char *row, size_t cap, bool *unique_after,
                           bool *index_ok)
{
    cn_db database;
    cn_conn conn;
    char db_path[MAX_PATH], path[MAX_PATH], text[1024], scratch[64];
    snprintf(path, sizeof path, "%s/ages.csv", rej_granted);
    if (!rej_write(path, ages)) return CN_ERR_INTERNAL;
    scratch_path(db_path, sizeof db_path, db_name);
    if (rej_open(db_path, &database) != CN_OK || cn_connect(database, &conn, nullptr) != CN_OK) return CN_ERR_INTERNAL;
    cn_status status = rej_rows(conn, "CREATE INDEX p_name FOR (n:Person) ON (n.name)", scratch, sizeof scratch);
    if (status == CN_OK)
        status = rej_rows(conn, "CREATE CONSTRAINT p_age FOR (n:Person) REQUIRE n.age IS UNIQUE", scratch, sizeof scratch);
    snprintf(text, sizeof text, "COPY Person FROM '%s' {key: 'id', header: true} OPTIONS {bulk: %s}", path,
             bulk ? "true" : "false");
    const cn_status copied = status == CN_OK ? rej_rows(conn, text, row, cap) : status;
    // After a load: the index finds a name, and a second node with a loaded age is refused.
    *index_ok = rej_count(conn, "MATCH (n:Person) WHERE n.name = 'Bob' RETURN count(*)", copied == CN_OK ? "1," : "0,");
    *unique_after = rej_rows(conn, "CREATE (:Person {id: 77, age: 30})", scratch, sizeof scratch) == CN_ERR_CONSTRAINT;
    if (cn_disconnect(conn) != CN_OK || !all_closed(database) || cn_close(database) != CN_OK) return CN_ERR_INTERNAL;
    DeleteFileA(db_path);
    DeleteFileA(path);
    return copied;
}

/* The bulk load of an empty graph that declares constraints and indexes gives what a row-wise load gives. */
CN_TEST(u_ld_constraints_equal_rowwise)
{
    char bulk_row[128], row_row[128];
    bool bulk_unique = false, row_unique = false, bulk_index = false, row_index = false;
    CN_CHECK(rej_files());
    static const char good[] = "id,name,age\n1,Ann,30\n2,Bob,25\n";
    static const char twice[] = "id,name,age\n1,Ann,30\n2,Bob,30\n";
    CN_CHECK(cons_copy("rej_cons_b", true, good, bulk_row, sizeof bulk_row, &bulk_unique, &bulk_index) == CN_OK);
    CN_CHECK(cons_copy("rej_cons_r", false, good, row_row, sizeof row_row, &row_unique, &row_index) == CN_OK);
    CN_CHECK(strcmp(bulk_row, row_row) == 0 && strcmp(bulk_row, "2,2,0,0,0,0,0,") == 0);
    CN_CHECK(bulk_unique && row_unique && bulk_index && row_index);
    // A load that breaks the uniqueness constraint fails the same way on both paths and leaves the graph empty.
    CN_CHECK(cons_copy("rej_cons_b", true, twice, bulk_row, sizeof bulk_row, &bulk_unique, &bulk_index) ==
             CN_ERR_CONSTRAINT);
    CN_CHECK(cons_copy("rej_cons_r", false, twice, row_row, sizeof row_row, &row_unique, &row_index) ==
             CN_ERR_CONSTRAINT);
    CN_CHECK(!bulk_unique && !row_unique && bulk_index && row_index);
    rej_files_remove();
}

CN_TEST(u_api_copy_jsonl_empty_list)
{
    cn_db database;
    cn_conn conn;
    char path[MAX_PATH], file[MAX_PATH], text[512];
    CN_CHECK(rej_files());
    snprintf(file, sizeof file, "%s/list.jsonl", rej_granted);
    CN_CHECK(rej_write(file, "{\"id\":1,\"t\":[]}\n"));
    scratch_path(path, sizeof path, "empty_list");
    CN_CHECK(rej_open(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text, "COPY P FROM '%s' {key: 'id', format: 'jsonl'}", file);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(rej_count(conn, "MATCH (p:P) RETURN size(p.t)", "0,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) && DeleteFileA(file));
    rej_files_remove();
}

/* JSON Lines nodes and relationships: keys name the columns, values keep their JSON types, a declared type rejects a
 * value that does not fit. */
CN_TEST(u_api_copy_jsonl)
{
    cn_db database;
    cn_conn conn;
    char persons[MAX_PATH], knows[MAX_PATH], db_path[MAX_PATH], row[256], text[1024];
    CN_CHECK(rej_files());
    snprintf(persons, sizeof persons, "%s/persons.jsonl", rej_granted);
    snprintf(knows, sizeof knows, "%s/knows.jsonl", rej_granted);
    CN_CHECK(rej_write(persons, "{\"id\":1,\"name\":\"Ann\",\"tags\":[\"a\",\"b\"],\"address\":{\"city\":\"X\"}}\n"
                                "{\"name\":\"Bob\",\"id\":2,\"score\":1.5}\n"
                                "\n"
                                "{\"id\":3}\n"));
    CN_CHECK(rej_write(knows, "{\"src\":1,\"dst\":2,\"since\":2020}\n{\"src\":2,\"dst\":3}\n"
                              "{\"src\":3,\"dst\":1,\"since\":\"soon\"}\n"));
    scratch_path(db_path, sizeof db_path, "rej_copy_jsonl");
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text,
             "COPY Person FROM '%s' {key: 'id', format: 'jsonl'}, KNOWS FROM '%s' {from: 'src', to: 'dst', "
             "from_label: 'Person', to_label: 'Person', format: 'jsonl', types: {since: 'INTEGER'}, on_error: 'skip'}",
             persons, knows);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "6,3,2,0,1,0,0,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:Person) WHERE n.tags[1] = 'b' AND n.address.city = 'X' RETURN n.id", "1,"));
    CN_CHECK(rej_count(conn, "MATCH (n:Person) WHERE n.score = 1.5 AND n.name = 'Bob' RETURN n.id", "2,"));
    CN_CHECK(rej_count(conn, "MATCH (:Person {id: 1})-[r:KNOWS]->(:Person {id: 2}) RETURN r.since", "2020,"));
    CN_CHECK(rej_count(conn, "MATCH ()-[r:KNOWS]->() RETURN count(*)", "2,"));
    // CSV dialect keys and a columns list do not apply: the lines name their own columns.
    snprintf(text, sizeof text, "COPY Person FROM '%s' {key: 'id', format: 'jsonl', header: true}", persons);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_ERR_SEMANTIC);
    snprintf(text, sizeof text, "COPY Person FROM '%s' {key: 'id', format: 'jsonl', columns: ['id']}", persons);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) != CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    // A JSON document: each element of its array, written over several lines, is a row.
    CN_CHECK(rej_write(persons, "[\n  {\"id\": 1, \"name\": \"Ann\"},\n  {\"id\": 2,\n   \"name\": \"Bob\"}\n]\n"));
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text, "COPY Person FROM '%s' {key: 'id', format: 'json'}", persons);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "2,2,0,0,0,0,0,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:Person) WHERE n.name = 'Bob' RETURN n.id", "2,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    DeleteFileA(persons);
    DeleteFileA(knows);
    rej_files_remove();
}

/* GraphML nodes and edges from one file, RDF/XML and JSON-LD as quads: COPY reads each document format. */
CN_TEST(u_api_copy_documents)
{
    cn_db database;
    cn_conn conn;
    char graph[MAX_PATH], rdf[MAX_PATH], ld[MAX_PATH], db_path[MAX_PATH], row[256], text[2048];
    CN_CHECK(rej_files());
    snprintf(graph, sizeof graph, "%s/g.graphml", rej_granted);
    snprintf(rdf, sizeof rdf, "%s/d.rdf", rej_granted);
    snprintf(ld, sizeof ld, "%s/d.jsonld", rej_granted);
    CN_CHECK(rej_write(graph, "<?xml version='1.0'?>\n<graphml xmlns='http://graphml.graphdrawing.org/xmlns'>"
                              "<key id='n' for='node' attr.name='name' attr.type='string'/>"
                              "<key id='w' for='edge' attr.name='w' attr.type='int'><default>1</default></key>"
                              "<graph edgedefault='directed'><node id='1'><data key='n'>Ann</data></node><node id='2'/>"
                              "<edge source='1' target='2'><data key='w'>5</data></edge><edge source='2' target='1'/>"
                              "</graph></graphml>\n"));
    CN_CHECK(rej_write(rdf, "<rdf:RDF xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' xmlns:e='http://ex/'>"
                            "<rdf:Description rdf:about='http://ex/a'><e:name>A</e:name><e:knows rdf:resource='b'/>"
                            "</rdf:Description></rdf:RDF>"));
    CN_CHECK(rej_write(ld, "{\"@context\": {\"e\": \"http://ex/\"}, \"@id\": \"e:c\", \"e:name\": \"C\", "
                           "\"e:age\": 3}"));
    scratch_path(db_path, sizeof db_path, "rej_copy_documents");
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text,
             "COPY P FROM '%s' {key: 'id', format: 'graphml'}, R FROM '%s' {from: 'source', to: 'target', "
             "from_label: 'P', to_label: 'P', format: 'graphml'}",
             graph, graph);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "4,2,2,0,0,0,0,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (a:P {name: 'Ann'})-[r:R]->(b:P) RETURN r.w", "5,"));
    CN_CHECK(rej_count(conn, "MATCH (:P {id: '2'})-[r:R]->() RETURN r.w", "1,"));
    // An XML item takes no encoding: the document declares its own.
    snprintf(text, sizeof text, "COPY P FROM '%s' {key: 'id', format: 'graphml', encoding: 'latin1'}", graph);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_ERR_SEMANTIC);
    snprintf(text, sizeof text,
             "COPY _ FROM '%s' {format: 'rdfxml', base_iri: 'http://ex/'}, _ FROM '%s' {format: 'jsonld'}", rdf, ld);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "4,0,0,4,0,0,0,") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    DeleteFileA(graph);
    DeleteFileA(rdf);
    DeleteFileA(ld);
    rej_files_remove();
}

/* Nodes written as an Arrow IPC stream and edges as an Arrow IPC file come back by COPY FROM unchanged. */
CN_TEST(u_api_copy_arrow_roundtrip)
{
    cn_db database;
    cn_conn conn;
    char nodes[MAX_PATH], edges[MAX_PATH], db_path[MAX_PATH], row[256], text[2048];
    CN_CHECK(rej_files());
    snprintf(nodes, sizeof nodes, "%s/n.arrows", rej_granted);
    snprintf(edges, sizeof edges, "%s/e.arrow", rej_granted);
    scratch_path(db_path, sizeof db_path, "rej_copy_arrow");
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(rej_rows(conn, "CREATE (:P {id: 1, name: 'Ann', score: 1.5}), (:P {id: 2, score: 2.5}), "
                            "(:P {id: 3, name: 'Cy'})", row, sizeof row) == CN_OK);
    CN_CHECK(rej_rows(conn, "MATCH (a:P {id: 1}), (b:P {id: 2}), (c:P {id: 3}) "
                            "CREATE (a)-[:R {w: 5}]->(b), (b)-[:R {w: 6}]->(c)", row, sizeof row) == CN_OK);
    snprintf(text, sizeof text,
             "COPY (MATCH (n:P) RETURN n.id AS id, n.name AS name, n.score AS score ORDER BY id) TO '%s' "
             "{format: 'arrow_stream'}", nodes);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK);
    snprintf(text, sizeof text,
             "COPY (MATCH (a:P)-[r:R]->(b:P) RETURN a.id AS src, b.id AS dst, r.w AS w ORDER BY src) TO '%s' "
             "{format: 'arrow_file'}", edges);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK);
    snprintf(text, sizeof text,
             "COPY Q FROM '%s' {key: 'id', format: 'arrow_stream'}, S FROM '%s' {from: 'src', to: 'dst', "
             "from_label: 'Q', to_label: 'Q', format: 'arrow_file'}", nodes, edges);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "5,3,2,0,0,0,0,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:Q) WHERE n.name = 'Ann' AND n.score = 1.5 RETURN n.id", "1,"));
    CN_CHECK(rej_count(conn, "MATCH (n:Q) WHERE n.name IS NULL AND n.score = 2.5 RETURN n.id", "2,"));
    CN_CHECK(rej_count(conn, "MATCH (n:Q) WHERE n.score IS NULL RETURN n.id", "3,"));
    CN_CHECK(rej_count(conn, "MATCH (:Q {id: 2})-[s:S]->(:Q {id: 3}) RETURN s.w", "6,"));
    // An Arrow file carries its own schema: a types map does not apply.
    snprintf(text, sizeof text, "COPY Q FROM '%s' {key: 'id', format: 'arrow_stream', types: {id: 'INTEGER'}}", nodes);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_ERR_SEMANTIC);
    CN_CHECK(DeleteFileA(nodes) && DeleteFileA(edges));
    CN_CHECK(CopyFileA(IO_TEST_DATA_DIR "/arrow_good_stream.arrow", nodes, TRUE));
    CN_CHECK(CopyFileA(IO_TEST_DATA_DIR "/arrow_good_file.arrow", edges, TRUE));
    snprintf(text, sizeof text,
             "COPY A FROM '%s' {format: 'arrow_stream'}, B FROM '%s' {format: 'arrow_file'}", nodes, edges);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "16,16,0,0,0,0,0,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (a:A), (b:B) WHERE a.a = b.a AND a.b = b.b RETURN sum(a.a)", "36,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    DeleteFileA(nodes);
    DeleteFileA(edges);
    rej_files_remove();
}

/* The host sink a reject target is bound to: its bytes, its writes and its finishes. */
static struct {
    char bytes[8192];
    uint32_t len, writes, finishes, commit, fail_at;
} rsk;
static char rsk_path[MAX_PATH];

static cn_status rsk_write(void *, const uint8_t *src, uint32_t n)
{
    if (++rsk.writes == rsk.fail_at) return CN_ERR_IO;
    if (n > sizeof rsk.bytes - rsk.len) return CN_ERR_ARGUMENT;
    memcpy(rsk.bytes + rsk.len, src, n);
    rsk.len += n;
    return CN_OK;
}

static cn_status rsk_finish(void *, uint32_t commit)
{
    rsk.finishes++;
    rsk.commit = commit;
    return CN_OK;
}

static cn_status rsk_bind_sink(cn_stmt stmt)
{
    const cn_sink sink = {.struct_size = sizeof sink, .write = rsk_write, .finish = rsk_finish};
    return cn_bind_sink(stmt, "rej", 3, &sink);
}

static cn_status rsk_bind_path(cn_stmt stmt)
{
    const cn_value value = {.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)rsk_path, strlen(rsk_path)}};
    return cn_bind_value(stmt, "rej", 3, &value);
}

/* rej_copy with $rej bound by bind. */
static cn_status rsk_copy(cn_conn conn, const char *options, cn_status (*bind)(cn_stmt), char *row, size_t cap)
{
    char text[1024];
    snprintf(text, sizeof text,
             "COPY Person FROM '%s/persons.csv' {key: 'id', header: true, on_error: 'skip'}, "
             "KNOWS FROM '%s/knows.csv' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', header: true, "
             "on_error: 'skip'} OPTIONS {%s}",
             rej_granted, rej_granted, options);
    return rej_rows_bound(conn, text, bind, row, cap);
}

/* reject naming a parameter bound with cn_bind_sink: the sink gets the bytes the reject file gets, then finish(1); a
 * load that fails gives it finish(0). A parameter bound to a string is a path. */
CN_TEST(u_api_copy_reject_sink)
{
    cn_db database;
    cn_conn conn;
    char path[MAX_PATH], ok[MAX_PATH], db_path[MAX_PATH], options[512], row[256], text[1024];
    static char file_text[8192], again[8192];
    CN_CHECK(rej_files());
    snprintf(path, sizeof path, "%s/rej.csv", rej_granted);
    snprintf(ok, sizeof ok, "%s/ok.csv", rej_granted);
    CN_CHECK(rej_write(ok, "id\n1\n2\n"));
    scratch_path(db_path, sizeof db_path, "rej_copy_sink");

    // The reject file of the load, for the sink to match.
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(options, sizeof options, "missing: 'reject', reject: '%s'", path);
    CN_CHECK(rej_copy(conn, options, row, sizeof row) == CN_OK && strcmp(row, rej_row_text) == 0);
    CN_CHECK(rej_read(path, file_text, sizeof file_text) && rej_records(file_text) == 4);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    CN_CHECK(DeleteFileA(path));

    // The same load with the rejects to a host sink: the same bytes and one finish(1).
    memset(&rsk, 0, sizeof rsk);
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(rsk_copy(conn, "missing: 'reject', reject: $rej", rsk_bind_sink, row, sizeof row) == CN_OK &&
             strcmp(row, rej_row_text) == 0);
    CN_CHECK(rsk.finishes == 1 && rsk.commit == 1 && rsk.writes >= 1);
    CN_CHECK(rsk.len == strlen(file_text) && memcmp(rsk.bytes, file_text, rsk.len) == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:Person) RETURN count(*)", "3,"));
    CN_CHECK(rej_count(conn, "MATCH ()-[r:KNOWS]->() RETURN count(*)", "2,"));

    // A load with no reject: the sink gets its finish(1) alone.
    memset(&rsk, 0, sizeof rsk);
    snprintf(text, sizeof text, "COPY Item FROM '%s' {key: 'id', header: true} OPTIONS {reject: $rej}", ok);
    CN_CHECK(rej_rows_bound(conn, text, rsk_bind_sink, row, sizeof row) == CN_OK && strcmp(row, "2,2,0,0,0,0,0,") == 0);
    CN_CHECK(rsk.finishes == 1 && rsk.commit == 1 && rsk.writes == 0 && rsk.len == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));

    // A parameter bound to a string names the reject file.
    snprintf(rsk_path, sizeof rsk_path, "%s", path);
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(rsk_copy(conn, "missing: 'reject', reject: $rej", rsk_bind_path, row, sizeof row) == CN_OK &&
             strcmp(row, rej_row_text) == 0);
    CN_CHECK(rej_read(path, again, sizeof again) && strcmp(again, file_text) == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    CN_CHECK(DeleteFileA(path));

    // Past reject_limit the load fails with nothing loaded, and the sink gets finish(0) alone.
    memset(&rsk, 0, sizeof rsk);
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(rsk_copy(conn, "missing: 'reject', reject: $rej, reject_limit: 3", rsk_bind_sink, row, sizeof row) ==
             CN_ERR_IMPORT_LIMIT);
    CN_CHECK(rsk.finishes == 1 && rsk.commit == 0 && rsk.writes == 0);
    CN_CHECK(rej_count(conn, "MATCH (n) RETURN count(*)", "0,"));

    // A failing write fails the load, which keeps nothing, and the sink gets finish(0).
    memset(&rsk, 0, sizeof rsk);
    rsk.fail_at = 1;
    CN_CHECK(rsk_copy(conn, "missing: 'reject', reject: $rej", rsk_bind_sink, row, sizeof row) == CN_ERR_IO);
    CN_CHECK(rsk.finishes == 1 && rsk.commit == 0);
    CN_CHECK(rej_count(conn, "MATCH (n) RETURN count(*)", "0,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    DeleteFileA(ok);
    rej_files_remove();
}

CN_TEST(u_api_copy_failed_releases_temp)
{
    cn_db database;
    cn_conn conn;
    char path[MAX_PATH], text[512], row[256];
    CN_CHECK(rej_files());
    scratch_path(path, sizeof path, "failed_copy");
    CN_CHECK(rej_open(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK);
    uint64_t base = stats.statement_bytes;
    snprintf(text, sizeof text, "COPY P FROM ['%s/persons.csv','%s/persons.csv'] "
                                "{key: 'id', header: true, on_error: 'skip'}", rej_granted, rej_granted);
    CN_CHECK(exec_text(conn, text) == CN_ERR_CONSTRAINT);
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && !stats.temp_bytes && stats.statement_bytes == base);
    CN_CHECK(rej_copy(conn, "missing: 'error'", row, sizeof row) == CN_ERR_CONSTRAINT);
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && !stats.temp_bytes && stats.statement_bytes == base);
    memset(&rsk, 0, sizeof rsk);
    rsk.fail_at = 1;
    CN_CHECK(rsk_copy(conn, "missing: 'reject', reject: $rej", rsk_bind_sink, row, sizeof row) == CN_ERR_IO);
    CN_CHECK(rsk.finishes == 1 && !rsk.commit);
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && !stats.temp_bytes && stats.statement_bytes == base);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
    rej_files_remove();
}

static int64_t lv_sparql_rows(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    int64_t rows = -1;
    if (cn_prepare(conn, CN_LANG_SPARQL, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return -1;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        cn_status status = CN_OK;
        rows = 0;
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
            uint32_t n = 0;
            if (cn_batch_rows(batch, &n) == CN_OK) rows += n;
            cn_batch_release(batch);
        }
        if (status != CN_EOF) rows = -1;
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return rows;
}

/* COPY names and texts above 64 KB: a 100 KB label that is the key label and both ends' label, a 100 KB type, a
 * 100 KB property name, graph IRI, null marker and base IRI. */
CN_TEST(u_api_copy_long_values)
{
    enum : uint32_t { LONG = 100000 };
    cn_db database;
    cn_conn conn;
    char db_path[MAX_PATH], nt[MAX_PATH], row[256];
    static char label[LONG + 1], type[LONG + 1], prop[LONG + 1], text[6 * LONG];
    memset(label, 'L', LONG);
    memset(type, 'T', LONG);
    memset(prop, 'P', LONG);
    CN_CHECK(rej_files());
    snprintf(nt, sizeof nt, "%s/d.nt", rej_granted);
    CN_CHECK(rej_write(nt, "<http://ex/s> <http://ex/p> \"o\" .\n"));
    scratch_path(db_path, sizeof db_path, "rej_copy_long_values");
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    snprintf(text, sizeof text,
             "COPY `%s` FROM '%s/persons.csv' {key: 'id', header: true, on_error: 'skip', properties: {name: '%s'}}, "
             "`%s` FROM '%s/knows.csv' {from: 'src', to: 'dst', from_label: '%s', to_label: '%s', header: true, "
             "on_error: 'skip'} OPTIONS {missing: 'reject'}",
             label, rej_granted, prop, type, rej_granted, label, label);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, rej_row_text) == 0);
    snprintf(text, sizeof text, "MATCH (n:`%s`) WHERE n.`%s` = 'Ann' RETURN count(*)", label, prop);
    CN_CHECK(rej_count(conn, text, "1,"));
    snprintf(text, sizeof text, "MATCH (:`%s`)-[r:`%s`]->(:`%s`) RETURN count(*)", label, type, label);
    CN_CHECK(rej_count(conn, text, "2,"));
    CN_CHECK(rej_count(conn, "MATCH (n) RETURN max(size(labels(n)[0]))", "100000,"));
    CN_CHECK(rej_count(conn, "MATCH ()-[r]->() RETURN max(size(type(r)))", "100000,"));

    snprintf(text, sizeof text, "LOAD <file:///%s> INTO GRAPH <http://ex/%s>", nt, label);
    CN_CHECK(lv_sparql_rows(conn, text) >= 0);
    snprintf(text, sizeof text, "SELECT ?s WHERE { GRAPH <http://ex/%s> { ?s <http://ex/p> \"o\" } }", label);
    CN_CHECK(lv_sparql_rows(conn, text) == 1);

    snprintf(text, sizeof text, "COPY X FROM '%s/persons.csv' {key: '%s', header: true, on_error: 'skip'}", rej_granted,
             label);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_ERR_SEMANTIC);
    char csv[MAX_PATH];
    snprintf(csv, sizeof csv, "%s/markers.csv", rej_granted);
    snprintf(text, sizeof text, "COPY (RETURN 1 AS id, null AS v, '%s' AS quoted) TO '%s' {null_text: '%s'}",
             label, csv, label);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK);
    FILE *written = fopen(csv, "rb");
    CN_CHECK(written != nullptr && fseek(written, 0, SEEK_END) == 0);
    long bytes = ftell(written);
    CN_CHECK(fclose(written) == 0 && bytes > (long)(2 * LONG));
    snprintf(text, sizeof text, "COPY X FROM '%s' {key: 'id', header: true, null_text: '%s'}", csv, label);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK);
    CN_CHECK(rej_count(conn, "MATCH (n:X) WHERE n.v IS NULL RETURN size(n.quoted)", "100000,"));
    CN_CHECK(DeleteFileA(csv));
    label[LONG - 1] = 'Z';
    snprintf(text, sizeof text, "id,v\n1,%s\n2,42\n", label);
    CN_CHECK(rej_write(csv, text));
    snprintf(text, sizeof text, "COPY Y FROM '%s' {header: true, null_text: '%s'}", csv, label);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK);
    CN_CHECK(rej_count(conn, "MATCH (n:Y) WHERE n.v = 42 RETURN n.id", "2,"));
    label[LONG - 1] = 'L';
    snprintf(text, sizeof text, "COPY Z FROM '%s' {header: true, null_text: '%s'}", csv, label);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK);
    CN_CHECK(rej_count(conn, "MATCH (n:Z) WHERE n.id = 1 RETURN size(n.v)", "100000,"));
    CN_CHECK(DeleteFileA(csv));

    static const char *const docs[][2] = {
        {"turtle", "<s> <http://ex/p> \"turtle\" ."},
        {"trig", "{ <s> <http://ex/p> \"trig\" . }"},
        {"rdfxml", "<rdf:Description xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#' "
                   "xmlns:e='http://ex/' rdf:about='s'><e:p>rdfxml</e:p></rdf:Description>"},
        {"jsonld", "{\"@id\":\"s\",\"http://ex/p\":\"jsonld\"}"}};
    for (size_t i = 0; i < sizeof docs / sizeof docs[0]; i++) {
        CN_CHECK(rej_write(nt, docs[i][1]));
        snprintf(text, sizeof text, "COPY _ FROM '%s' {format: '%s', base_iri: 'http://ex/%s/'}", nt, docs[i][0], label);
        CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK);
        snprintf(text, sizeof text, "SELECT ?o WHERE { <http://ex/%s/s> <http://ex/p> ?o }", label);
        CN_CHECK(lv_sparql_rows(conn, text) == (int)i + 1);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    DeleteFileA(nt);
    rej_files_remove();
}

/* A CSV pair of nodes with 0, 1 and 3 labels and a relationship, loaded into a new graph: the :LABEL column splits on
 * ';', so the labels and properties come back. A key label holds the :ID space and is removed after, with :ID. */
CN_TEST(u_api_copy_label_pair)
{
    cn_db database;
    cn_conn conn;
    char db_path[MAX_PATH], nodes[MAX_PATH], rels[MAX_PATH], marks[MAX_PATH], row[256], text[1024];
    CN_CHECK(rej_files());
    snprintf(nodes, sizeof nodes, "%s/nodes.csv", rej_granted);
    snprintf(rels, sizeof rels, "%s/rels.csv", rej_granted);
    snprintf(marks, sizeof marks, "%s/marks.csv", rej_granted);
    scratch_path(db_path, sizeof db_path, "rej_copy_label_pair");
    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(rej_rows(conn, "CREATE ({name: 'none', n: 0}), (:A {name: 'one', n: 1}), (:A:B:C {name: 'three', n: 3, f: 1.5})",
                      row, sizeof row) == CN_OK);
    CN_CHECK(rej_rows(conn, "MATCH (a {name: 'one'}), (b {name: 'three'}) CREATE (a)-[:R {w: 7}]->(b)", row,
                      sizeof row) == CN_OK);
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {relationships: '%s'}", nodes, rels);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "4,") == 0);
    // A label holding ';' is not exported, as it would come back as two.
    CN_CHECK(rej_rows(conn, "CREATE (:`x;y`)", row, sizeof row) == CN_OK);
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {relationships: '%s.r'}", marks, marks);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(GetFileAttributesA(marks) == INVALID_FILE_ATTRIBUTES);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));

    CN_CHECK(rej_open(db_path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text,
             "COPY K FROM '%s' {key: ':ID', header: true, label_column: ':LABEL'}, _ FROM '%s' {from: ':START_ID', "
             "to: ':END_ID', from_label: 'K', to_label: 'K', type_column: ':TYPE', header: true}",
             nodes, rels);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "4,3,1,0,0,0,0,") == 0);
    CN_CHECK(rej_rows(conn, "MATCH (n:K) REMOVE n:K, n.`:ID`", row, sizeof row) == CN_OK);
    CN_CHECK(rej_count(conn, "MATCH (n {name: 'none'}) RETURN size(labels(n)), size(keys(n)), n.n", "0,2,0,"));
    CN_CHECK(rej_count(conn, "MATCH (n:A {name: 'one'}) RETURN size(labels(n)), size(keys(n)), n.n", "1,2,1,"));
    CN_CHECK(rej_count(conn, "MATCH (n:A:B:C {name: 'three'}) WHERE n.f = 1.5 RETURN size(labels(n)), size(keys(n)), n.n",
                       "3,3,3,"));
    CN_CHECK(rej_count(conn, "MATCH (:A {name: 'one'})-[r:R]->(:A:B:C) RETURN r.w, size(keys(r))", "7,1,"));
    CN_CHECK(rej_count(conn, "MATCH (n) RETURN count(*)", "3,"));

    // Empty parts add no label: 'D;;E;' is D and E.
    CN_CHECK(rej_write(marks, "id,labels\n1,D;;E;\n2,\n"));
    snprintf(text, sizeof text, "COPY M FROM '%s' {key: 'id', header: true, label_column: 'labels'}", marks);
    CN_CHECK(rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "2,2,0,0,0,0,0,") == 0);
    CN_CHECK(rej_count(conn, "MATCH (n:M:D:E) RETURN n.id, size(labels(n))", "1,3,"));
    CN_CHECK(rej_count(conn, "MATCH (n:M {id: 2}) RETURN size(labels(n))", "1,"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(db_path));
    DeleteFileA(nodes);
    DeleteFileA(rels);
    DeleteFileA(marks);
    rej_files_remove();
}

/* The graph of dl_check before the second load: persons 1 to 3, 1 also Old, and KNOWS 1->2 and 2->3. */
static bool dl_first(cn_conn conn)
{
    char text[1024], row[64];
    snprintf(text, sizeof text,
             "COPY Person FROM '%s/dl_p1.csv' {key: 'id', header: true}, KNOWS FROM '%s/dl_k1.csv' {from: 'src', "
             "to: 'dst', from_label: 'Person', to_label: 'Person', header: true}",
             rej_granted, rej_granted);
    return rej_rows(conn, text, row, sizeof row) == CN_OK && strcmp(row, "5,3,2,0,0,0,0,") == 0 &&
           rej_rows(conn, "MATCH (n:Person {id: 1}) SET n:Old", row, sizeof row) == CN_OK;
}

static cn_status dl_second(cn_conn conn, const char *options, char *row, size_t cap)
{
    char text[1024];
    snprintf(text, sizeof text,
             "COPY Person:Vip FROM '%s/dl_p2.csv' {key: 'id', key_label: 'Person', header: true}, KNOWS FROM "
             "'%s/dl_k2.csv' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', header: true} "
             "OPTIONS {duplicates: 'last'%s}",
             rej_granted, rej_granted, options);
    return rej_rows(conn, text, row, cap);
}

/* Keys 1 and 2 took their last rows over the graph's nodes: their properties are the row's alone, Vip is added and Old
 * kept; 3 is untouched, 4 is new, and the old relationships are still there with the new ones. */
static bool dl_check(cn_conn conn)
{
    return rej_count(conn, "MATCH (n:Person:Old:Vip {id: 1}) WHERE n.name = 'Ann3' RETURN n.score, size(keys(n))", "9,3,") &&
           rej_count(conn, "MATCH (n:Person:Vip {id: 2}) WHERE n.name = 'Bob2' AND n.age IS NULL RETURN n.score", "6,") &&
           rej_count(conn, "MATCH (n:Person {id: 3}) WHERE n.city = 'Oslo' AND NOT n:Vip RETURN n.age, size(labels(n))",
                     "40,1,") &&
           rej_count(conn, "MATCH (n:Person:Vip {id: 4}) WHERE n.name = 'Dan2' RETURN n.score", "8,") &&
           rej_count(conn, "MATCH (n) RETURN count(*)", "4,") &&
           rej_count(conn, "MATCH (:Person {id: 1})-[r:KNOWS]->(:Person {id: 2}) RETURN r.since", "2020,") &&
           rej_count(conn, "MATCH (:Person {id: 2})-[r:KNOWS]->(:Person {id: 3}) RETURN r.since", "2021,") &&
           rej_count(conn, "MATCH (:Person {id: 1})-[:KNOWS]->(:Person {id: 4})-[:KNOWS]->(:Person {id: 2}) RETURN count(*)",
                     "1,") &&
           rej_count(conn, "MATCH ()-[r:KNOWS]->() RETURN count(*)", "4,");
}

/* duplicates 'last' against keys the graph holds, with keys repeated in the load too; then the same in batches of 2,
 * where a key of an earlier batch is one the graph holds, so each of its rows replaces the node and none is dropped. */
CN_TEST(u_api_copy_duplicates_last_existing)
{
    cn_db database;
    cn_conn conn;
    char db_path[MAX_PATH], path[MAX_PATH], row[256];
    static const char *const files[][2] = {
        {"dl_p1.csv", "id,name,age,city\n1,Ann,30,Paris\n2,Bob,25,Rome\n3,Cid,40,Oslo\n"},
        {"dl_k1.csv", "src,dst,since\n1,2,2020\n2,3,2021\n"},
        {"dl_p2.csv", "id,name,score\n1,Ann2,5\n4,Dan,7\n1,Ann3,9\n4,Dan2,8\n2,Bob2,6\n"},
        {"dl_k2.csv", "src,dst\n1,4\n4,2\n"},
    };
    CN_CHECK(rej_files());
    for (uint32_t i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", rej_granted, files[i][0]);
        CN_CHECK(rej_write(path, files[i][1]));
    }
    scratch_path(db_path, sizeof db_path, "rej_copy_dup_last");
    const char *const options[2] = {"", ", batch_rows: 2"};
    const char *const want[2] = {"7,3,2,0,0,2,0,", "7,5,2,0,0,0,0,"};
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(rej_open(db_path, &database) == CN_OK);
        CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        CN_CHECK(dl_first(conn));
        CN_CHECK(dl_second(conn, options[i], row, sizeof row) == CN_OK && strcmp(row, want[i]) == 0);
        CN_CHECK(dl_check(conn));
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
        CN_CHECK(cn_close(database) == CN_OK);
        CN_CHECK(DeleteFileA(db_path));
    }
    for (uint32_t i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", rej_granted, files[i][0]);
        DeleteFileA(path);
    }
    rej_files_remove();
}
