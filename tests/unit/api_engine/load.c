/* Loads through COPY at several worker counts: which duplicate a policy keeps, and the ids a load gives, do not depend
 * on N. */
#include "engine_test.h"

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
    cn_open_options options = {.struct_size = sizeof options,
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
