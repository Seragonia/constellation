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
