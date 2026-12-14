/* Private temp directories: an open removes the dead directories of its own database and nothing else, and a close
 * removes its own. Files live under out/api_scratch and are deleted. */
#include "engine_test.h"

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
