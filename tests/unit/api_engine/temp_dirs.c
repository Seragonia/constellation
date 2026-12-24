/* Private temp directories: an open removes the dead directories of its own database and nothing else, and a close
 * removes its own. Files live under out/api_scratch and are deleted. */
#include "engine_test.h"
#include "os.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

static cn_status open_with_temp(const char *path, const char *temp, cn_db *out)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .temp_dir = temp,
                               .temp_dir_len = strlen(temp)};
    return cn_open(path, strlen(path), &options, out, nullptr);
}

static bool is_dir(const char *dir, const char *name)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return cn_test_is_dir(path);
}

/* The number of cn-* directories in dir, with the name of the last one in name. */
static uint32_t cn_dirs(const char *dir, char *name, size_t cap)
{
    return cn_test_entries(dir, "cn-", true, name, cap);
}

/* A new file dir/name/file holding len bytes. */
static bool put_file(const char *dir, const char *name, const char *file, const void *bytes, size_t len)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/%s/%s", dir, name, file);
    FILE *handle = fopen(path, "wbx");
    if (handle == nullptr) return false;
    const bool ok = fwrite(bytes, 1, len, handle) == len;
    return fclose(handle) == 0 && ok;
}

/* The 64-byte owner record an open writes for the directory name: the two hex ids of the name, then a process id. */
static void owner_record(const char *name, uint8_t record[64])
{
    memset(record, 0, 64);
    for (uint32_t i = 0; i < 32 && strlen(name) == 68; i++) {
        const char *at = name + (i < 16 ? 3 + 2 * i : 36 + 2 * (i - 16));
        unsigned byte = 0;
        sscanf(at, "%2x", &byte);
        record[i] = (uint8_t)byte;
    }
    record[32] = 7;
}

/* A directory under dir, with a valid owner record and a temp file when owner is true. */
static bool make_dir(const char *dir, const char *name, bool owner)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (!cn_test_mkdir(path)) return false;
    if (!owner) return true;
    uint8_t record[64];
    owner_record(name, record);
    return put_file(dir, name, "owner", record, sizeof record) && put_file(dir, name, "temp", "0123456789abcdef", 16);
}

static void remove_dir(const char *dir, const char *name)
{
    char path[CN_TEST_PATH], file[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    snprintf(file, sizeof file, "%s/owner", path);
    cn_test_remove(file);
    snprintf(file, sizeof file, "%s/temp", path);
    cn_test_remove(file);
    cn_test_rmdir(path);
}

CN_TEST(u_os_temp_cleanup)
{
    static char dir[CN_TEST_PATH], a[CN_TEST_PATH], b[CN_TEST_PATH], name[CN_TEST_PATH] = "";
    cn_test_mkdir(CN_SCRATCH_DIR);
    snprintf(dir, sizeof dir, "%s/tempdirs_%lu", CN_SCRATCH_DIR, cn_test_pid());
    cn_test_mkdir(dir);
    snprintf(a, sizeof a, "%s/a.cndb", dir);
    snprintf(b, sizeof b, "%s/b.cndb", dir);
    cn_test_remove(a);
    cn_test_remove(b);

    // The open's own directory names the database, and its close removes it.
    cn_db first, second;
    CN_CHECK(open_with_temp(a, dir, &first) == CN_OK);
    CN_CHECK(cn_dirs(dir, name, sizeof name) == 1);
    CN_CHECK(cn_close(first) == CN_OK);
    CN_CHECK(cn_dirs(dir, name, sizeof name) == 0);
    CN_CHECK(strlen(name) == 68);

    // A copy has the same db_id, so its open sweeps the first file's directories too.
    CN_CHECK(cn_test_copy(a, b));
    char dead[80], ownerless[80], other[80];
    snprintf(dead, sizeof dead, "%.36s%s", name, "00000000000000000000000000000000");
    snprintf(ownerless, sizeof ownerless, "%.36s%s", name, "11111111111111111111111111111111");
    snprintf(other, sizeof other, "cn-%s-%s", "ffffffffffffffffffffffffffffffff", "22222222222222222222222222222222");
    CN_CHECK(make_dir(dir, dead, true));
    CN_CHECK(make_dir(dir, ownerless, false));
    CN_CHECK(make_dir(dir, other, true));
    CN_CHECK(make_dir(dir, "cn-keep", true));

    // The live directory of the first file is held by its owner record.
    CN_CHECK(open_with_temp(a, dir, &first) == CN_OK);
    CN_CHECK(!is_dir(dir, dead));
    CN_CHECK(make_dir(dir, dead, true));
    CN_CHECK(cn_dirs(dir, name, sizeof name) == 5);
    CN_CHECK(open_with_temp(b, dir, &second) == CN_OK);
    CN_CHECK(!is_dir(dir, dead));
    CN_CHECK(is_dir(dir, ownerless));
    CN_CHECK(is_dir(dir, other));
    CN_CHECK(is_dir(dir, "cn-keep"));
    CN_CHECK(cn_dirs(dir, name, sizeof name) == 5); // the two live ones, ownerless, other and cn-keep
    CN_CHECK(cn_close(second) == CN_OK);
    CN_CHECK(cn_close(first) == CN_OK);
    CN_CHECK(cn_dirs(dir, name, sizeof name) == 3);

    CN_CHECK(open_with_temp(":memory:", dir, &first) == CN_OK);
    CN_CHECK(!is_dir(dir, other) && is_dir(dir, ownerless) && is_dir(dir, "cn-keep"));
    CN_CHECK(cn_close(first) == CN_OK);
    remove_dir(dir, ownerless);
    remove_dir(dir, "cn-keep");
    CN_CHECK(cn_test_remove(a));
    CN_CHECK(cn_test_remove(b));
    CN_CHECK(cn_test_rmdir(dir));
}

static bool has_file(const char *dir, const char *name, const char *file)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/%s/%s", dir, name, file);
    return cn_test_exists(path);
}

/* An in-memory open sweeps every unlocked cn- directory, so it removes only what proves to be an engine's: an owner
 * record that names its directory, and nothing but the owner, temp and data files beside it. */
CN_TEST(u_api_temp_sweep_ownership)
{
    static char dir[CN_TEST_PATH], name[CN_TEST_PATH], sub[CN_TEST_PATH];
    cn_test_mkdir(CN_SCRATCH_DIR);
    snprintf(dir, sizeof dir, "%s/tempsweep_%lu", CN_SCRATCH_DIR, cn_test_pid());
    cn_test_mkdir(dir);
    enum { STALE, STALE_DATA, BAD_OWNER, EMPTY_OWNER, NOTES, SUBDIR, LIVE, DIRS };
    char names[DIRS][80];
    for (uint32_t i = 0; i < DIRS; i++) snprintf(names[i], sizeof names[i], "cn-%032x-%032x", i + 1, 0xabc);
    for (uint32_t i = 0; i < DIRS; i++) CN_CHECK(make_dir(dir, names[i], i != BAD_OWNER && i != EMPTY_OWNER));
    CN_CHECK(put_file(dir, names[STALE_DATA], "data", "x", 1));
    uint8_t junk[64];
    memset(junk, 0x5a, sizeof junk);
    CN_CHECK(put_file(dir, names[BAD_OWNER], "owner", junk, sizeof junk));
    CN_CHECK(put_file(dir, names[EMPTY_OWNER], "owner", junk, 0));
    CN_CHECK(put_file(dir, names[NOTES], "notes", "keep me", 7));
    snprintf(sub, sizeof sub, "%s/%s/data", dir, names[SUBDIR]);
    CN_CHECK(cn_test_mkdir(sub));
    snprintf(name, sizeof name, "%s/%s/owner", dir, names[LIVE]);
#ifdef _WIN32
    HANDLE live = CreateFileA(name, GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CN_CHECK(live != INVALID_HANDLE_VALUE);
#else
    int live = open(name, O_RDWR | O_CLOEXEC);
    CN_CHECK(live >= 0 && flock(live, LOCK_EX | LOCK_NB) == 0);
#endif

    cn_db memory;
    CN_CHECK(open_with_temp(":memory:", dir, &memory) == CN_OK && cn_close(memory) == CN_OK);
    CN_CHECK(!is_dir(dir, names[STALE]) && !is_dir(dir, names[STALE_DATA]));
    CN_CHECK(has_file(dir, names[BAD_OWNER], "owner") && has_file(dir, names[EMPTY_OWNER], "owner"));
    CN_CHECK(has_file(dir, names[NOTES], "notes") && has_file(dir, names[NOTES], "owner"));
    CN_CHECK(has_file(dir, names[NOTES], "temp") && is_dir(sub, "."));
    CN_CHECK(has_file(dir, names[LIVE], "owner") && has_file(dir, names[LIVE], "temp"));
#ifdef _WIN32
    CN_CHECK(CloseHandle(live));
#else
    CN_CHECK(close(live) == 0);
#endif

    static const char *const files[] = {"owner", "temp", "notes"};
    for (uint32_t i = 0; i < DIRS; i++) {
        for (uint32_t f = 0; f < 3; f++) {
            snprintf(name, sizeof name, "%s/%s/%s", dir, names[i], files[f]);
            cn_test_remove(name);
        }
        cn_test_rmdir(sub);
        snprintf(name, sizeof name, "%s/%s", dir, names[i]);
        cn_test_rmdir(name);
    }
    CN_CHECK(cn_dirs(dir, name, sizeof name) == 0);
    CN_CHECK(cn_test_rmdir(dir));
}

CN_TEST(u_api_readonly_dir)
{
    char dir[CN_TEST_PATH], path[CN_TEST_PATH], name[CN_TEST_PATH];
    scratch_path(dir, sizeof dir, "readonly");
    CN_CHECK(cn_test_mkdir(dir));
    snprintf(path, sizeof path, "%s/db", dir);
    cn_db db;
    cn_conn conn;
    CN_CHECK(db_open_at(path, &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:A)") == CN_OK && cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);

    CN_CHECK(cn_test_dir_writable(dir, false));
    cn_open_options opts = {.struct_size = sizeof opts,
                            .threads = 2,
                            .memory_limit = 64ull << 20,
                            .flags = CN_OPEN_READ_ONLY,
                            .busy_timeout_ms = 50};
    cn_status status = cn_open(path, strlen(path), &opts, &db, nullptr);
    uint32_t dirs = cn_dirs(dir, name, sizeof name);
    CN_CHECK(cn_test_dir_writable(dir, true));
    CN_CHECK(status == CN_OK && dirs == 0 && cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(query_i64(conn, "MATCH (n:A) RETURN count(n)") == 1);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK && cn_test_remove(path) && cn_test_rmdir(dir));
}

/* A database in a directory that does not exist is an I/O error that says so. */
CN_TEST(u_api_open_missing_dir)
{
    char dir[CN_TEST_PATH], path[CN_TEST_PATH];
    scratch_path(dir, sizeof dir, "missing");
    snprintf(path, sizeof path, "%s/db", dir);
    cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options, .memory_limit = 64ull << 20, .threads = 2};
    cn_error error;
    cn_db db;
    CN_CHECK(cn_open(path, strlen(path), &options, &db, &error) == CN_ERR_IO);
    CN_CHECK(strstr(cn_error_message(&error), "directory of the database file does not exist") != nullptr);
    CN_CHECK(!cn_test_exists(dir));
}

static void unicode_paths(bool relative, int *failed)
{
    static char name[96], parent[CN_TEST_PATH], temp[CN_TEST_PATH], path[CN_TEST_PATH];
    snprintf(name, sizeof name, "%s_%lu", relative ? "déjà" : "données", cn_test_pid());
    cn_test_mkdir(CN_SCRATCH_DIR);
    os_dir *root, *dir, *tmp;
    CN_CHECK(os_dir_open(CN_SCRATCH_DIR, &root, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_dir(root, name, &dir, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(dir, parent, sizeof parent) == CN_OK);
    CN_CHECK(os_dir_create_dir(dir, "tmp ✓", &tmp, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(tmp, temp, sizeof temp) == CN_OK);
    const char *leaf = relative ? "x" : "été.db";
    snprintf(path, sizeof path, "%s/%s", parent, leaf);
    cn_db db;
    cn_conn conn;
    if (relative) {
        char old[CN_TEST_PATH];
        CN_CHECK(cn_test_cwd(old, sizeof old) && cn_test_chdir(parent));
        cn_status status = db_open_at(leaf, &db);
        CN_CHECK(cn_test_chdir(old) && status == CN_OK);
    } else {
        CN_CHECK(open_with_temp(path, temp, &db) == CN_OK);
    }
    CN_CHECK(cn_connect(db, &conn, nullptr) == CN_OK && exec_text(conn, "CREATE (:A)") == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
    CN_CHECK(open_with_temp(path, temp, &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(query_i64(conn, "MATCH (n:A) RETURN count(n)") == 1);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
    os_dir_close(tmp);
    CN_CHECK(os_dir_remove(dir, "tmp ✓") == CN_OK && os_dir_remove(dir, leaf) == CN_OK);
    os_dir_close(dir);
    CN_CHECK(os_dir_remove(root, name) == CN_OK);
    os_dir_close(root);
}

CN_TEST(u_api_unicode_paths)
{
    unicode_paths(false, failed);
}

CN_TEST(u_api_open_unicode_paths)
{
    unicode_paths(true, failed);
    os_dir *dirs[3];
    char part[164], path[640];
    snprintf(part, sizeof part, "%0150lu", cn_test_pid());
    CN_CHECK(os_dir_open(CN_SCRATCH_DIR, &dirs[0], nullptr) == CN_OK);
    for (uint32_t i = 0; i < 2; i++) CN_CHECK(os_dir_create_dir(dirs[i], part, &dirs[i + 1], nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(dirs[2], path, sizeof path - 3) == CN_OK && strlen(path) > 300);
    memcpy(path + strlen(path), "/x", 3);
    cn_db db;
    CN_CHECK(db_open_at(path, &db) == CN_OK && cn_close(db) == CN_OK);
    CN_CHECK(db_open_at(path, &db) == CN_OK && cn_close(db) == CN_OK);
    CN_CHECK(os_dir_remove(dirs[2], "x") == CN_OK);
    for (uint32_t i = 2; i > 0; i--) {
        os_dir_close(dirs[i]);
        CN_CHECK(os_dir_remove(dirs[i - 1], part) == CN_OK);
    }
    os_dir_close(dirs[0]);
}
