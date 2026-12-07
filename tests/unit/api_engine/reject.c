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
    cn_open_options options = {.struct_size = sizeof options,
                               .memory_limit = 64ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    const cn_status status = cn_open(path, strlen(path), &options, out, nullptr);
    if (status != CN_OK) return status;
    return cn_fs_grant(*out, rej_granted, strlen(rej_granted), CN_FS_READ | CN_FS_WRITE, nullptr);
}

/* Runs text and writes its integer cells, row by row, as "v,v,...,"; the status of the first call that failed. */
static cn_status rej_rows(cn_conn conn, const char *text, char *row, size_t cap)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    size_t used = 0;
    row[0] = '\0';
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, nullptr);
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
