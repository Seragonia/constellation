/* The local walk: aliases of one file share an identity, and remote or device paths are refused before any open. */
#include "os_test.h"

static bool same_id(const os_file_id *left, const os_file_id *right)
{
    return memcmp(left, right, sizeof(*left)) == 0;
}

static bool identity_is(const char *path, const os_file_id *expected)
{
    os_file_id id;
    return os_path_identity(path, &id) == CN_OK && same_id(&id, expected);
}

/* Runs a cmd.exe line (mklink makes junctions without privileges); true on exit code 0. */
static bool run_cmd(const char *command)
{
    char line[OS_TEST_PATH * 3];
    snprintf(line, sizeof(line), "cmd.exe /c %s >nul", command);
    STARTUPINFOA startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child = {0};
    if (!CreateProcessA(nullptr, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child))
        return false;
    DWORD code = 1;
    WaitForSingleObject(child.hProcess, INFINITE);
    GetExitCodeProcess(child.hProcess, &code);
    CloseHandle(child.hProcess);
    CloseHandle(child.hThread);
    return code == 0;
}

static bool symlink_to(const char *link, const char *target, bool directory)
{
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE | (directory ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
    return CreateSymbolicLinkA(link, target, flags) != 0;
}

CN_TEST(u_os_identity_alias)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH], alias[OS_TEST_PATH], text[OS_TEST_PATH];
    os_test_dir("identity_alias", dir);
    os_test_join(path, dir, "identity_target_long_name.db");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_LOCK_EXCLUSIVE, &file, nullptr) == CN_OK);
    os_file_id id;
    CN_CHECK(os_file_identity(file, &id) == CN_OK);
    CN_CHECK(identity_is(path, &id));

    // Relative, upper case, dotted, hard link, symbolic link and short name all reach the same file.
    char cwd[OS_TEST_PATH];
    GetCurrentDirectoryA(OS_TEST_PATH, cwd);
    CN_CHECK(identity_is(path + strlen(cwd) + 1, &id));
    snprintf(alias, sizeof(alias), "%s", path);
    _strupr(alias);
    CN_CHECK(identity_is(alias, &id));
    snprintf(alias, sizeof(alias), "%s\\.\\..\\%s\\identity_target_long_name.db", dir, strrchr(dir, '\\') + 1);
    CN_CHECK(identity_is(alias, &id));
    os_test_join(alias, dir, "hard.db");
    CN_CHECK(CreateHardLinkA(alias, path, nullptr) && identity_is(alias, &id));
    os_test_join(alias, dir, "soft.db");
    CN_CHECK(symlink_to(alias, path, false) && identity_is(alias, &id));
    os_test_join(alias, dir, "relative.db");
    CN_CHECK(symlink_to(alias, "identity_target_long_name.db", false) && identity_is(alias, &id));
    CN_CHECK(GetShortPathNameA(path, alias, OS_TEST_PATH) > 0 && identity_is(alias, &id));

    // The canonical name is the final path, also through a link.
    CN_CHECK(os_file_canonical(file, text, OS_TEST_PATH) == CN_OK && _stricmp(text, path) == 0);
    CN_CHECK(os_file_canonical(file, text, 4) == CN_ERR_ARGUMENT && text[0] == 0);
    os_file_close(file);
    os_file *linked = nullptr;
    os_test_join(alias, dir, "soft.db");
    CN_CHECK(os_file_open(alias, OS_READ, &linked, nullptr) == CN_OK);
    CN_CHECK(os_file_canonical(linked, text, OS_TEST_PATH) == CN_OK && _stricmp(text, path) == 0);
    os_file_close(linked);
    // OS_NO_FOLLOW refuses a link in the last component.
    CN_CHECK(os_file_open(alias, OS_READ | OS_NO_FOLLOW, &linked, nullptr) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(os_file_open(path, OS_READ | OS_NO_FOLLOW, &linked, nullptr) == CN_OK);
    os_file_close(linked);

    os_test_join(alias, dir, "other.db");
    CN_CHECK(os_file_open(alias, OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(!identity_is(alias, &id));
    os_test_join(alias, dir, "absent.db");
    CN_CHECK(os_path_identity(alias, &id) == CN_ERR_NOT_FOUND);
    os_test_remove(dir);
}

CN_TEST(u_os_not_local)
{
    os_file_id id;
    os_file *file = nullptr;
    os_dir *dir_handle = nullptr;
    const char *refused[] = {
        "\\\\server\\share\\x.db", "//server/share/x.db",   "\\\\?\\C:\\x.db",
        "\\\\.\\PhysicalDrive0",   "\\\\?\\UNC\\server\\x", "\\\\127.0.0.1\\c$\\x.db",
    };
    for (uint32_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        CN_CHECK(os_path_identity(refused[i], &id) == CN_ERR_NOT_LOCAL);
        CN_CHECK(os_file_open(refused[i], OS_READ, &file, nullptr) == CN_ERR_NOT_LOCAL && file == nullptr);
        CN_CHECK(os_dir_open(refused[i], &dir_handle, nullptr) == CN_ERR_NOT_LOCAL && dir_handle == nullptr);
    }
    CN_CHECK(os_path_identity("", &id) == CN_ERR_ARGUMENT);
    CN_CHECK(os_path_identity("\xff\xfe", &id) == CN_ERR_ARGUMENT);

    char dir[OS_TEST_PATH], inner[OS_TEST_PATH], path[OS_TEST_PATH], link[OS_TEST_PATH], command[OS_TEST_PATH * 2];
    os_test_dir("not_local", dir);
    os_test_join(inner, dir, "inner");
    CN_CHECK(CreateDirectoryA(inner, nullptr));
    os_test_join(path, inner, "x.db");
    CN_CHECK(os_file_open(path, OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    os_file_id target;
    CN_CHECK(os_path_identity(path, &target) == CN_OK);

    // A junction and a directory link to a local directory are walked through.
    os_test_join(link, dir, "junction");
    snprintf(command, sizeof(command), "mklink /J \"%s\" \"%s\"", link, inner);
    CN_CHECK(run_cmd(command));
    os_test_join(path, link, "x.db");
    CN_CHECK(identity_is(path, &target));
    os_test_join(link, dir, "dirlink");
    CN_CHECK(symlink_to(link, inner, true));
    os_test_join(path, link, "x.db");
    CN_CHECK(identity_is(path, &target));
    CN_CHECK(os_dir_open(link, &dir_handle, nullptr) == CN_OK);
    os_dir_close(dir_handle);

    // A link to a share is refused at the link, without contacting the share.
    os_test_join(link, dir, "remote");
    CN_CHECK(symlink_to(link, "\\\\192.0.2.1\\share", true));
    os_test_join(path, link, "x.db");
    uint64_t start = os_now_monotonic_ns();
    CN_CHECK(os_path_identity(path, &id) == CN_ERR_NOT_LOCAL);
    CN_CHECK(os_now_monotonic_ns() - start < 1000000000ull);

    // A chain longer than 40 links ends the walk.
    char previous[OS_TEST_PATH];
    os_test_join(previous, inner, "x.db");
    for (uint32_t i = 0; i < 42; i++) {
        snprintf(link, sizeof(link), "%s\\chain%u.db", dir, i);
        CN_CHECK(symlink_to(link, previous, false));
        snprintf(previous, sizeof(previous), "%s", link);
    }
    snprintf(link, sizeof(link), "%s\\chain%u.db", dir, 39u);
    CN_CHECK(identity_is(link, &target));
    CN_CHECK(os_path_identity(previous, &id) == CN_ERR_ARGUMENT);
    os_test_remove(inner);
    os_test_remove(dir);
}
