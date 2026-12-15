/* Private temp directories: an open removes the dead directories of its own database and nothing else, and a close
 * removes its own. Files live under out/api_scratch and are deleted. */
#include "engine_test.h"
#include "os.h"

#include <aclapi.h>

static cn_status open_with_temp(const char *path, const char *temp, cn_db *out)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .temp_dir = temp,
                               .temp_dir_len = strlen(temp)};
    return cn_open(path, strlen(path), &options, out, nullptr);
}

static bool is_dir(const char *dir, const char *name)
{
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    DWORD attributes = GetFileAttributesA(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

/* The number of cn-* directories in dir; the last one's name in name. */
static uint32_t cn_dirs(const char *dir, char *name, size_t cap)
{
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s/cn-*", dir);
    WIN32_FIND_DATAA found;
    HANDLE find = FindFirstFileA(pattern, &found);
    if (find == INVALID_HANDLE_VALUE) return 0;
    uint32_t n = 0;
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        n++;
        snprintf(name, cap, "%s", found.cFileName);
    } while (FindNextFileA(find, &found));
    FindClose(find);
    return n;
}

/* A directory under dir, with an owner record and a second file when owner is true. */
static bool make_dir(const char *dir, const char *name, bool owner)
{
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (!CreateDirectoryA(path, nullptr)) return false;
    if (!owner) return true;
    static const char *const files[] = {"owner", "temp"};
    for (uint32_t i = 0; i < 2; i++) {
        char file[MAX_PATH];
        snprintf(file, sizeof file, "%s/%s", path, files[i]);
        HANDLE handle = CreateFileA(file, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        DWORD put = 0;
        bool ok = WriteFile(handle, "0123456789abcdef", 16, &put, nullptr) && put == 16;
        CloseHandle(handle);
        if (!ok) return false;
    }
    return true;
}

static void remove_dir(const char *dir, const char *name)
{
    char path[MAX_PATH], file[MAX_PATH];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    snprintf(file, sizeof file, "%s/owner", path);
    DeleteFileA(file);
    snprintf(file, sizeof file, "%s/temp", path);
    DeleteFileA(file);
    RemoveDirectoryA(path);
}

CN_TEST(u_os_temp_cleanup)
{
    char dir[MAX_PATH], a[MAX_PATH], b[MAX_PATH], name[MAX_PATH] = "";
    CreateDirectoryA(CN_SCRATCH_DIR, nullptr);
    snprintf(dir, sizeof dir, "%s/tempdirs_%lu", CN_SCRATCH_DIR, GetCurrentProcessId());
    CreateDirectoryA(dir, nullptr);
    snprintf(a, sizeof a, "%s/a.cndb", dir);
    snprintf(b, sizeof b, "%s/b.cndb", dir);
    DeleteFileA(a);
    DeleteFileA(b);

    // The open's own directory names the database; its close removes it.
    cn_db first, second;
    CN_CHECK(open_with_temp(a, dir, &first) == CN_OK);
    CN_CHECK(cn_dirs(dir, name, sizeof name) == 1);
    CN_CHECK(cn_close(first) == CN_OK);
    CN_CHECK(cn_dirs(dir, name, sizeof name) == 0);
    CN_CHECK(strlen(name) == 68);

    // A copy has the same db_id, so its open sweeps the first file's directories too.
    CN_CHECK(CopyFileA(a, b, TRUE));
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
    CN_CHECK(DeleteFileA(a));
    CN_CHECK(DeleteFileA(b));
    CN_CHECK(RemoveDirectoryA(dir));
}

CN_TEST(u_api_readonly_dir)
{
    char dir[MAX_PATH], path[MAX_PATH], name[MAX_PATH];
    scratch_path(dir, sizeof dir, "readonly");
    CN_CHECK(CreateDirectoryA(dir, nullptr));
    snprintf(path, sizeof path, "%s/db", dir);
    cn_db db;
    cn_conn conn;
    CN_CHECK(db_open_at(path, &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:A)") == CN_OK && cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);

    PACL old = nullptr, denied = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    HANDLE token;
    DWORD size;
    alignas(TOKEN_USER) uint8_t user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    CN_CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    CN_CHECK(GetTokenInformation(token, TokenUser, user, sizeof user, &size) && CloseHandle(token));
    CN_CHECK(GetNamedSecurityInfoA(dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                   nullptr, nullptr, &old, nullptr, &sd) == ERROR_SUCCESS);
    EXPLICIT_ACCESSA ace = {.grfAccessPermissions = FILE_ADD_SUBDIRECTORY, .grfAccessMode = DENY_ACCESS};
    BuildTrusteeWithSidA(&ace.Trustee, ((TOKEN_USER *)user)->User.Sid);
    CN_CHECK(SetEntriesInAclA(1, &ace, old, &denied) == ERROR_SUCCESS);
    CN_CHECK(SetNamedSecurityInfoA(dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, denied, nullptr)
             == ERROR_SUCCESS);
    cn_open_options opts = {.struct_size = sizeof opts, .threads = 2, .memory_limit = 64ull << 20,
                            .flags = CN_OPEN_READ_ONLY, .busy_timeout_ms = 50};
    cn_status status = cn_open(path, strlen(path), &opts, &db, nullptr);
    uint32_t dirs = cn_dirs(dir, name, sizeof name);
    CN_CHECK(SetNamedSecurityInfoA(dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, old, nullptr)
             == ERROR_SUCCESS);
    LocalFree(denied);
    LocalFree(sd);
    CN_CHECK(status == CN_OK && dirs == 0 && cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(query_i64(conn, "MATCH (n:A) RETURN count(n)") == 1);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK && DeleteFileA(path) && RemoveDirectoryA(dir));
}

static void unicode_paths(bool relative, int *failed)
{
    char name[96], parent[MAX_PATH], temp[MAX_PATH], path[MAX_PATH];
    snprintf(name, sizeof name, "%s_%lu", relative ? "déjà" : "données", GetCurrentProcessId());
    CreateDirectoryA(CN_SCRATCH_DIR, nullptr);
    os_dir *root, *dir, *tmp;
    CN_CHECK(os_dir_open(CN_SCRATCH_DIR, &root, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_dir(root, name, &dir, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(dir, parent, sizeof parent) == CN_OK);
    CN_CHECK(os_dir_create_dir(dir, "tmp ✓", &tmp, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(tmp, temp, sizeof temp) == CN_OK);
    const char *leaf = relative ? "x" : "été.db";
    snprintf(path, sizeof path, "%s\\%s", parent, leaf);
    cn_db db;
    cn_conn conn;
    if (relative) {
        wchar_t old[MAX_PATH], wide[MAX_PATH];
        CN_CHECK(GetCurrentDirectoryW(MAX_PATH, old) > 0);
        CN_CHECK(MultiByteToWideChar(CP_UTF8, 0, parent, -1, wide, MAX_PATH) && SetCurrentDirectoryW(wide));
        cn_status status = db_open_at(leaf, &db);
        CN_CHECK(SetCurrentDirectoryW(old) && status == CN_OK);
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
    snprintf(part, sizeof part, "%0150lu", GetCurrentProcessId());
    CN_CHECK(os_dir_open(CN_SCRATCH_DIR, &dirs[0], nullptr) == CN_OK);
    for (uint32_t i = 0; i < 2; i++) CN_CHECK(os_dir_create_dir(dirs[i], part, &dirs[i + 1], nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(dirs[2], path, sizeof path - 3) == CN_OK && strlen(path) > 300);
    memcpy(path + strlen(path), "\\x", 3);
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
