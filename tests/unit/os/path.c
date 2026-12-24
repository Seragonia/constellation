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

static bool hard_link(const char *alias, const char *target)
{
#ifdef _WIN32
    return CreateHardLinkA(alias, target, nullptr) != 0;
#else
    return link(target, alias) == 0;
#endif
}

#ifdef _WIN32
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

/* Makes a new directory dir a mount point (a junction) to the NT name target. */
static bool mount_point(const char *dir, const wchar_t *target)
{
    alignas(8) static uint8_t buffer[1024];
    memset(buffer, 0, sizeof(buffer));
    uint16_t bytes = (uint16_t)(wcslen(target) * sizeof(wchar_t));
    uint32_t tag = IO_REPARSE_TAG_MOUNT_POINT;
    uint16_t data_len = (uint16_t)(8 + bytes + 4); // four name fields, the name, two empty terminators
    uint16_t fields[4] = {0, bytes, (uint16_t)(bytes + 2), 0};
    memcpy(buffer, &tag, sizeof(tag));
    memcpy(buffer + 4, &data_len, sizeof(data_len));
    memcpy(buffer + 8, fields, sizeof(fields));
    memcpy(buffer + 16, target, bytes + sizeof(wchar_t)); // with the terminator
    if (!CreateDirectoryA(dir, nullptr)) return false;
    HANDLE handle = CreateFileA(dir, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    bool set = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer, 8u + data_len, nullptr, 0, &got, nullptr);
    CloseHandle(handle);
    return set;
}

/* Sets or clears the read-only attribute of the link object itself. */
static bool link_readonly(const char *link, bool readonly)
{
    HANDLE handle = CreateFileA(link, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    FILE_BASIC_INFO basic;
    bool set = GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic));
    basic.FileAttributes = readonly ? basic.FileAttributes | FILE_ATTRIBUTE_READONLY
                                    : basic.FileAttributes & ~(DWORD)FILE_ATTRIBUTE_READONLY;
    set = set && SetFileInformationByHandle(handle, FileBasicInfo, &basic, sizeof(basic));
    CloseHandle(handle);
    return set;
}

/* Makes a new file that is a reparse point of the app execution alias tag, which no walk follows. */
static bool app_link(const char *path)
{
    HANDLE handle = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    alignas(8) uint8_t buffer[16] = {0};
    uint32_t tag = IO_REPARSE_TAG_APPEXECLINK;
    uint16_t data_len = 8;
    memcpy(buffer, &tag, sizeof(tag));
    memcpy(buffer + 4, &data_len, sizeof(data_len));
    DWORD got = 0;
    bool set = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer, sizeof(buffer), nullptr, 0, &got, nullptr);
    CloseHandle(handle);
    return set;
}
#endif

CN_TEST(u_os_identity_alias)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH], alias[OS_TEST_PATH];
    os_test_dir("identity_alias", dir);
    os_test_join(path, dir, "identity_target_long_name.db");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_LOCK_EXCLUSIVE, &file, nullptr) == CN_OK);
    os_file_id id;
    CN_CHECK(os_file_identity(file, &id) == CN_OK);
    CN_CHECK(identity_is(path, &id));

    // Relative, dotted, hard link and symbolic link all reach the same file; on Windows also upper case and short name.
    char cwd[OS_TEST_PATH];
    cn_test_cwd(cwd, OS_TEST_PATH);
    CN_CHECK(identity_is(path + strlen(cwd) + 1, &id));
#ifdef _WIN32
    snprintf(alias, sizeof(alias), "%s", path);
    _strupr(alias);
    CN_CHECK(identity_is(alias, &id));
#endif
    snprintf(alias, sizeof(alias), "%s" OS_SEP "." OS_SEP ".." OS_SEP "%s" OS_SEP "identity_target_long_name.db", dir,
             strrchr(dir, OS_SEP[0]) + 1);
    CN_CHECK(identity_is(alias, &id));
    os_test_join(alias, dir, "hard.db");
    CN_CHECK(hard_link(alias, path) && identity_is(alias, &id));
    os_test_join(alias, dir, "soft.db");
    CN_CHECK(os_test_symlink(alias, path, false) && identity_is(alias, &id));
    os_test_join(alias, dir, "relative.db");
    CN_CHECK(os_test_symlink(alias, "identity_target_long_name.db", false) && identity_is(alias, &id));
#ifdef _WIN32
    // A relative target that starts with a separator starts at the root of the link's volume.
    os_test_join(alias, dir, "rooted.db");
    CN_CHECK(os_test_symlink(alias, path + 2, false) && identity_is(alias, &id));
    // An alternate data stream shares the file's identity but not its lock, so no path may name one.
    snprintf(alias, sizeof(alias), "%s:log", path);
    os_file *stream = nullptr;
    CN_CHECK(os_file_open(alias, OS_READ | OS_WRITE | OS_CREATE_NEW, &stream, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(os_path_identity(alias, &id) == CN_ERR_ARGUMENT && stream == nullptr);
    CN_CHECK(os_file_identity(file, &id) == CN_OK);
    CN_CHECK(GetShortPathNameA(path, alias, OS_TEST_PATH) > 0 && identity_is(alias, &id));
#endif

    os_file_close(file);
    os_file *linked = nullptr;
    os_test_join(alias, dir, "soft.db");
    CN_CHECK(os_file_open(alias, OS_READ, &linked, nullptr) == CN_OK);
    os_file_close(linked);
#ifdef _WIN32
    // The link object's own attributes and holders never decide an open through it.
    CN_CHECK(link_readonly(alias, true));
    CN_CHECK(os_file_open(alias, OS_READ | OS_WRITE, &linked, nullptr) == CN_OK);
    os_file_close(linked);
    CN_CHECK(link_readonly(alias, false));
    HANDLE holder = CreateFileA(alias, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    CN_CHECK(holder != INVALID_HANDLE_VALUE);
    CN_CHECK(os_file_open(alias, OS_READ | OS_WRITE | OS_LOCK_EXCLUSIVE, &linked, nullptr) == CN_OK);
    os_file_close(linked);
    CloseHandle(holder);
#endif
    // OS_NO_FOLLOW refuses a link in the last component, and any other reparse point there.
    CN_CHECK(os_file_open(alias, OS_READ | OS_NO_FOLLOW, &linked, nullptr) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(os_file_open(path, OS_READ | OS_NO_FOLLOW, &linked, nullptr) == CN_OK);
    os_file_close(linked);
#ifdef _WIN32
    os_test_join(alias, dir, "app.exe");
    CN_CHECK(app_link(alias));
    CN_CHECK(os_file_open(alias, OS_READ | OS_NO_FOLLOW, &linked, nullptr) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(os_file_open(alias, OS_READ, &linked, nullptr) == CN_ERR_NOT_LOCAL);
    // The walk reads a link name that sits at an odd offset.
    os_test_join(alias, dir, "soft.db");
    os_test_fault(OS_FAULT_ODD_LINK);
    CN_CHECK(identity_is(alias, &id) && os_test_fault_used(OS_FAULT_ODD_LINK));
#endif

    os_test_join(alias, dir, "other.db");
    CN_CHECK(os_file_open(alias, OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(!identity_is(alias, &id));
    os_test_join(alias, dir, "absent.db");
    CN_CHECK(os_path_identity(alias, &id) == CN_ERR_NOT_FOUND);

    os_test_remove(dir);
}

#ifdef _WIN32
CN_TEST(u_os_long_prefix)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH], extended[OS_TEST_PATH + 4];
    os_test_dir("prefix", dir);
    os_test_join(path, dir, "x.db");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    snprintf(extended, sizeof extended, "\\\\?\\%s", path);
    os_file_id id;
    CN_CHECK(os_path_identity(path, &id) == CN_OK && identity_is(extended, &id));
    os_test_remove(dir);
}
#endif

CN_TEST(u_os_not_local)
{
    os_file_id id;
    os_file *file = nullptr;
    os_dir *dir_handle = nullptr;
#ifdef _WIN32
    const char *refused[] = {
        "\\\\server\\share\\x.db", "//server/share/x.db",     "\\\\.\\PhysicalDrive0",
        "\\\\?\\UNC\\server\\x",   "\\\\127.0.0.1\\c$\\x.db",
    };
#elif defined(__linux__)
    // File systems of no local type: the kernel's own, here proc and sysfs.
    const char *refused[] = {"/proc/self/status", "/sys/kernel", "/proc"};
#endif
#if defined(_WIN32) || defined(__linux__)
    for (uint32_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        CN_CHECK(os_path_identity(refused[i], &id) == CN_ERR_NOT_LOCAL);
        CN_CHECK(os_file_open(refused[i], OS_READ, &file, nullptr) == CN_ERR_NOT_LOCAL && file == nullptr);
        CN_CHECK(os_dir_open(refused[i], &dir_handle, nullptr) == CN_ERR_NOT_LOCAL && dir_handle == nullptr);
    }
#endif
    CN_CHECK(os_path_identity("", &id) == CN_ERR_ARGUMENT);
    CN_CHECK(os_path_identity("\xff\xfe", &id) == CN_ERR_ARGUMENT);

    char dir[OS_TEST_PATH], inner[OS_TEST_PATH], path[OS_TEST_PATH], link[OS_TEST_PATH];
    os_test_dir("not_local", dir);
    os_test_join(inner, dir, "inner");
    CN_CHECK(cn_test_mkdir(inner));
    os_test_join(path, inner, "x.db");
    CN_CHECK(os_file_open(path, OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    os_file_id target;
    CN_CHECK(os_path_identity(path, &target) == CN_OK);

    // A directory link (and on Windows a junction) to a local directory is walked through.
#ifdef _WIN32
    char command[OS_TEST_PATH * 2];
    os_test_join(link, dir, "junction");
    snprintf(command, sizeof(command), "mklink /J \"%s\" \"%s\"", link, inner);
    CN_CHECK(run_cmd(command));
    os_test_join(path, link, "x.db");
    CN_CHECK(identity_is(path, &target));
#endif
    os_test_join(link, dir, "dirlink");
    CN_CHECK(os_test_symlink(link, inner, true));
    os_test_join(path, link, "x.db");
    CN_CHECK(identity_is(path, &target));
    CN_CHECK(os_dir_open(link, &dir_handle, nullptr) == CN_OK);
    os_dir_close(dir_handle);

#ifdef _WIN32
    // A link to a share is refused at the link: the walk makes exactly the calls that reading the link takes, and
    // none toward the share.
    os_test_join(link, dir, "remote");
    CN_CHECK(os_test_symlink(link, "\\\\192.0.2.1\\share", true));
    os_test_join(path, link, "x.db");
    // OS_NO_FOLLOW stops at the same link without reading it, so the refused walk costs exactly one call more.
    uint64_t before = os_test_calls(OS_CALL_OTHER);
    CN_CHECK(os_file_open(link, OS_READ | OS_NO_FOLLOW, &file, nullptr) == CN_ERR_FILE_ACCESS_DENIED);
    uint64_t stopped = os_test_calls(OS_CALL_OTHER) - before;
    before = os_test_calls(OS_CALL_OTHER);
    CN_CHECK(os_path_identity(path, &id) == CN_ERR_NOT_LOCAL);
    CN_CHECK(os_test_calls(OS_CALL_OTHER) - before == stopped + 1);
#elif defined(__linux__)
    // A link into proc is refused at the mount: past what OS_NO_FOLLOW costs at the same link, the walk reads the
    // link, loads the mount table again and opens the root, and touches nothing under the mount.
    os_test_join(link, dir, "remote");
    CN_CHECK(os_test_symlink(link, "/proc/self", true));
    os_test_join(path, link, "status");
    uint64_t before = os_test_calls(OS_CALL_OTHER);
    CN_CHECK(os_file_open(link, OS_READ | OS_NO_FOLLOW, &file, nullptr) == CN_ERR_FILE_ACCESS_DENIED);
    uint64_t stopped = os_test_calls(OS_CALL_OTHER) - before;
    before = os_test_calls(OS_CALL_OTHER);
    CN_CHECK(os_path_identity(path, &id) == CN_ERR_NOT_LOCAL);
    CN_CHECK(os_test_calls(OS_CALL_OTHER) - before == stopped + 3);
#endif
    // A file system that says it is remote is refused, and so is a canonical name longer than any path.
    os_test_fault(OS_FAULT_REMOTE);
    CN_CHECK(os_path_identity(inner, &id) == CN_ERR_NOT_LOCAL && os_test_fault_used(OS_FAULT_REMOTE));
    CN_CHECK(os_dir_open(inner, &dir_handle, nullptr) == CN_OK);
    char text[OS_TEST_PATH];
    os_test_fault(OS_FAULT_LONG_NAME);
    CN_CHECK(os_dir_canonical(dir_handle, text, OS_TEST_PATH) == CN_ERR_ARGUMENT);
    CN_CHECK(os_test_fault_used(OS_FAULT_LONG_NAME));
    os_dir_close(dir_handle);

#ifdef _WIN32
    // Mount points to a drive root and to a volume name, also as the last component, reach that root.
    char root[4] = {dir[0], ':', '\\', 0};
    os_file_id root_id;
    CN_CHECK(os_path_identity(root, &root_id) == CN_OK);
    static wchar_t nt_name[OS_TEST_PATH];
    wcscpy(nt_name, L"\\??\\");
    nt_name[4] = (wchar_t)dir[0];
    wcscpy(nt_name + 5, L":\\");
    os_test_join(link, dir, "drive_root");
    CN_CHECK(mount_point(link, nt_name) && identity_is(link, &root_id));
    CN_CHECK(os_dir_open(link, &dir_handle, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(dir_handle, text, OS_TEST_PATH) == CN_OK && _stricmp(text, root) == 0);
    os_dir_close(dir_handle);
    wchar_t wide_root[4] = {(wchar_t)dir[0], L':', L'\\', 0};
    CN_CHECK(GetVolumeNameForVolumeMountPointW(wide_root, nt_name, OS_TEST_PATH));
    nt_name[1] = L'?'; // "\\?\Volume{...}\" as the NT name "\??\Volume{...}\"
    os_test_join(link, dir, "volume");
    CN_CHECK(mount_point(link, nt_name) && identity_is(link, &root_id));
    snprintf(path, sizeof(path), "%s%s\\x.db", link, inner + 2);
    CN_CHECK(identity_is(path, &target));
#else
    // A link to the root, also as the last component, reaches the root and keeps its separator.
    os_file_id root_id;
    CN_CHECK(os_path_identity("/", &root_id) == CN_OK);
    os_test_join(link, dir, "root");
    CN_CHECK(os_test_symlink(link, "/", true) && identity_is(link, &root_id));
    CN_CHECK(os_dir_open(link, &dir_handle, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(dir_handle, text, OS_TEST_PATH) == CN_OK && strcmp(text, "/") == 0);
    os_dir_close(dir_handle);
    snprintf(path, sizeof(path), "%s%s/x.db", link, inner);
    CN_CHECK(identity_is(path, &target));
#endif

    // A chain of 40 links is walked; one more ends the walk.
    char previous[OS_TEST_PATH];
    os_test_join(previous, inner, "x.db");
    for (uint32_t i = 0; i <= 40; i++) {
        snprintf(link, sizeof(link), "%s" OS_SEP "chain%u.db", dir, i);
        CN_CHECK(os_test_symlink(link, previous, false));
        snprintf(previous, sizeof(previous), "%s", link);
    }
    snprintf(link, sizeof(link), "%s" OS_SEP "chain%u.db", dir, 39u);
    CN_CHECK(identity_is(link, &target));
    CN_CHECK(os_path_identity(previous, &id) == CN_ERR_ARGUMENT);
    os_test_remove(inner);
    os_test_remove(dir);
}

CN_TEST(u_os_path_link_race)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH], alias[OS_TEST_PATH];
    os_test_dir("link_race", dir);
    os_test_join(path, dir, "target.db");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_id id;
    CN_CHECK(os_file_identity(file, &id) == CN_OK);
    os_file_close(file);
    os_test_join(alias, dir, "swapped.db");
    CN_CHECK(os_test_symlink(alias, path, false));
    // A link that replaced the name after the probe gets the probe's answer: refused without following, else followed.
    os_test_fault(OS_FAULT_LINK_SWAP);
    CN_CHECK(os_file_open(alias, OS_READ | OS_NO_FOLLOW, &file, nullptr) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(os_test_fault_used(OS_FAULT_LINK_SWAP));
    os_test_fault(OS_FAULT_LINK_SWAP);
#ifdef _WIN32
    CN_CHECK(identity_is(alias, &id) && os_test_fault_used(OS_FAULT_LINK_SWAP));
#else
    // A POSIX identity is the probe alone, with no open after it to race, so an open shows the follow.
    os_file_id opened;
    CN_CHECK(os_file_open(alias, OS_READ, &file, nullptr) == CN_OK && os_test_fault_used(OS_FAULT_LINK_SWAP));
    CN_CHECK(os_file_identity(file, &opened) == CN_OK && same_id(&opened, &id));
    os_file_close(file);
#endif
    os_test_remove(dir);
}

#ifdef _WIN32
CN_TEST(u_os_walk_error_mode)
{
    // The walk sets the thread's error mode for itself and gives the caller's mode back, on success and on failure.
    char dir[OS_TEST_PATH], missing[OS_TEST_PATH];
    os_test_dir("error_mode", dir);
    os_test_join(missing, dir, "missing.db");
    os_file_id id;
    DWORD before = 0;
    CN_CHECK(SetThreadErrorMode(SEM_NOGPFAULTERRORBOX, &before));
    CN_CHECK(os_path_identity(dir, &id) == CN_OK && GetThreadErrorMode() == SEM_NOGPFAULTERRORBOX);
    CN_CHECK(os_path_identity(missing, &id) == CN_ERR_NOT_FOUND && GetThreadErrorMode() == SEM_NOGPFAULTERRORBOX);
    CN_CHECK(SetThreadErrorMode(before, nullptr));
    os_test_remove(dir);
}
#endif

CN_TEST(u_os_open_regular)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH], missing[OS_TEST_PATH], link[OS_TEST_PATH];
    os_test_dir("regular", dir);
    os_test_join(path, dir, "data.csv");
    os_test_join(missing, dir, "secret_name.csv");
    os_test_join(link, dir, "data_link.csv");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    // A regular file opens read-only, also through a link. The mode takes no write or create.
    CN_CHECK(os_file_open(path, OS_READ | OS_REGULAR, &file, nullptr) == CN_OK);
    os_file_close(file);
    if (os_test_symlink(link, path, false)) {
        CN_CHECK(os_file_open(link, OS_READ | OS_REGULAR, &file, nullptr) == CN_OK);
        os_file_close(file);
    }
    struct base_error error;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_REGULAR, &file, &error) == CN_ERR_ARGUMENT && file == nullptr);
    // A database writer and a statement's reader exclude each other, whichever opened first.
    const uint32_t writer = OS_READ | OS_WRITE | OS_LOCK_DATABASE;
    os_file *other = nullptr;
    CN_CHECK(os_file_open(path, writer, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_open(path, OS_READ | OS_REGULAR, &other, &error) == CN_ERR_LOCKED && other == nullptr);
    CN_CHECK(strcmp(error.message, "the file is in use by another process") == 0);
    os_file_close(file);
    CN_CHECK(os_file_open(path, OS_READ | OS_REGULAR, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_open(path, writer, &other, nullptr) == CN_ERR_LOCKED && other == nullptr);
    os_file_close(file);
    // A refusal names no path, because the text of the statement may hold a path that its user should not learn about.
    CN_CHECK(os_file_open(missing, OS_READ | OS_REGULAR, &file, &error) == CN_ERR_NOT_FOUND);
    CN_CHECK(strcmp(error.message, "no such file or directory") == 0);
    CN_CHECK(os_file_open(missing, OS_READ, &file, &error) == CN_ERR_NOT_FOUND);
    CN_CHECK(strstr(error.message, "secret_name") != nullptr);
#ifndef _WIN32
    // A directory is no regular file, and neither is a FIFO, whose open without a writer would block.
    CN_CHECK(os_file_open(dir, OS_READ | OS_REGULAR, &file, &error) == CN_ERR_FILE_ACCESS_DENIED && file == nullptr);
    os_test_join(path, dir, "pipe");
    CN_CHECK(mkfifo(path, 0600) == 0);
    CN_CHECK(os_file_open(path, OS_READ | OS_REGULAR, &file, &error) == CN_ERR_FILE_ACCESS_DENIED && file == nullptr);
    CN_CHECK(strstr(error.message, "pipe") == nullptr);
#endif
    os_test_remove(dir);
}
