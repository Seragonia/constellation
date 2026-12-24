/* Directory handles: a pinned directory, exclusive create, and publish without replacing. */
#include "os_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

static bool child_rename_mode(void)
{
    return strcmp(os_test_mode(), "rename") == 0;
}

static bool write_text(os_file *file, const char *text)
{
    return os_file_write_at(file, 0, text, (uint32_t)strlen(text)) == CN_OK;
}

CN_TEST(u_os_dir_ops)
{
    if (child_rename_mode()) {
        // Another process tries to move the held directory away. The exit code is the OS error.
        char moved[OS_TEST_PATH];
        const char *dir = os_test_arg();
        snprintf(moved, sizeof(moved), "%s_moved", dir);
#ifdef _WIN32
        os_test_exit(MoveFileA(dir, moved) ? 0 : GetLastError());
#else
        os_test_exit(rename(dir, moved) == 0 ? 0 : (uint32_t)errno);
#endif
    }
    char dir[OS_TEST_PATH], path[OS_TEST_PATH], text[OS_TEST_PATH];
    os_test_dir("dir_ops", dir);
    os_dir *held = nullptr;
    CN_CHECK(os_dir_open(dir, &held, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(held, text, OS_TEST_PATH) == CN_OK && os_test_same_path(text, dir));
#ifdef _WIN32
    CN_CHECK(os_test_child("u_os_dir_ops", "rename", dir) == ERROR_SHARING_VIOLATION);
#else
    // POSIX pins the directory object, not its name: the move succeeds and the handle follows it.
    CN_CHECK(os_test_child("u_os_dir_ops", "rename", dir) == 0);
    snprintf(path, sizeof(path), "%s_moved", dir);
    snprintf(dir, sizeof(dir), "%s", path);
    CN_CHECK(os_dir_canonical(held, text, OS_TEST_PATH) == CN_OK && os_test_same_path(text, dir));
#endif

    os_file *staged = nullptr, *second = nullptr;
    CN_CHECK(os_dir_create_file(held, "out.csv.tmp", OS_READ | OS_WRITE, &staged, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(held, "out.csv.tmp", OS_WRITE, &second, nullptr) == CN_ERR_FILE_EXISTS);
    CN_CHECK(write_text(staged, "first"));
    CN_CHECK(os_file_sync(staged) == CN_OK);
    os_file_id staged_id, entry_id;
    CN_CHECK(os_file_identity(staged, &staged_id) == CN_OK);
    // The publish flushes the directory, so the new name is durable on return.
    uint64_t syncs = os_test_calls(OS_CALL_SYNC);
    bool published = false;
    CN_CHECK(os_dir_publish(held, staged, "out.csv", &published) == CN_OK && published);
    CN_CHECK(os_test_calls(OS_CALL_SYNC) == syncs + 1);
    CN_CHECK(os_dir_entry_identity(held, "out.csv", &entry_id) == CN_OK);
    CN_CHECK(memcmp(&staged_id, &entry_id, sizeof(entry_id)) == 0);
    CN_CHECK(os_dir_entry_identity(held, "out.csv.tmp", &entry_id) == CN_ERR_NOT_FOUND);
    os_file_close(staged);

    // A final name that appeared meanwhile is never replaced: the publish fails and both files stay.
    CN_CHECK(os_dir_create_file(held, "late.tmp", OS_READ | OS_WRITE, &second, nullptr) == CN_OK);
    CN_CHECK(write_text(second, "second"));
    CN_CHECK(os_dir_publish(held, second, "out.csv", &published) == CN_ERR_FILE_EXISTS && !published);
    // A flush that fails after the rename still reports that the name moved.
    os_test_fault(OS_FAULT_DIR_FLUSH);
    CN_CHECK(os_dir_publish(held, second, "late.csv", &published) == CN_ERR_IO && published);
    CN_CHECK(os_test_fault_used(OS_FAULT_DIR_FLUSH));
    CN_CHECK(os_dir_entry_identity(held, "late.csv", &entry_id) == CN_OK);
    os_file_close(second);
    CN_CHECK(os_dir_entry_identity(held, "out.csv", &entry_id) == CN_OK);
    CN_CHECK(memcmp(&staged_id, &entry_id, sizeof(entry_id)) == 0);
    CN_CHECK(os_dir_entry_identity(held, "late.tmp", &entry_id) == CN_ERR_NOT_FOUND);
    // The same holds when the final name is a database that another connection holds exclusively.
    os_file *database = nullptr;
    os_test_join(path, dir, "held.db");
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_LOCK_EXCLUSIVE, &database, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(held, "late2.tmp", OS_READ | OS_WRITE, &second, nullptr) == CN_OK);
    CN_CHECK(os_dir_publish(held, second, "held.db", &published) == CN_ERR_FILE_EXISTS && !published);
    os_file_close(second);
    os_file_id held_id;
    CN_CHECK(os_file_identity(database, &held_id) == CN_OK);
    CN_CHECK(os_dir_entry_identity(held, "held.db", &entry_id) == CN_OK);
    CN_CHECK(memcmp(&held_id, &entry_id, sizeof(entry_id)) == 0);
    os_file_close(database);

    // Creation never follows a link, and names are single components.
    os_test_join(path, dir, "link.csv");
    CN_CHECK(os_test_symlink(path, "elsewhere.csv", false));
    CN_CHECK(os_dir_create_file(held, "link.csv", OS_WRITE, &second, nullptr) == CN_ERR_FILE_EXISTS);
    os_test_join(path, dir, "elsewhere.csv");
    CN_CHECK(!cn_test_exists(path));
    // Win32 paths drop trailing dots and spaces, so new names ending in one are refused too, but not lookups. A
    // POSIX name may hold a backslash or a colon, so a lookup takes those as one component.
    const char *bad[] = {"", ".", "..", "a/b", "a\\b", "c:x", "x.csv:stream", "...", "x.", "x "};
#ifdef _WIN32
    enum { NOT_ONE_COMPONENT = 7 };
#else
    enum { NOT_ONE_COMPONENT = 4 };
#endif
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CN_CHECK(os_dir_create_file(held, bad[i], OS_WRITE, &second, nullptr) == CN_ERR_ARGUMENT);
        cn_status lookup = i < NOT_ONE_COMPONENT ? CN_ERR_ARGUMENT : CN_ERR_NOT_FOUND;
        CN_CHECK(os_dir_entry_identity(held, bad[i], &entry_id) == lookup);
    }
    os_dir_close(held);
#ifdef _WIN32
    CN_CHECK(os_test_child("u_os_dir_ops", "rename", dir) == 0);
    snprintf(path, sizeof(path), "%s_moved", dir);
    os_test_remove(path);
#else
    os_test_remove(dir);
#endif
}

CN_TEST(u_os_dir_pool)
{
    char dir[OS_TEST_PATH];
    os_test_dir("dir_pool", dir);
    enum { MANY = 2 * 64 + 8 };
    static os_dir *dirs[MANY + 1];
    uint32_t opened = 0;
    while (opened < MANY && os_dir_open(dir, &dirs[opened], nullptr) == CN_OK) opened++;
    // Past two blocks of the pool, a directory still opens, and creating inside the last one works.
    cn_status created = opened == MANY ? os_dir_create_dir(dirs[MANY - 1], "made", &dirs[MANY], nullptr) : CN_ERR_BUSY;
    os_file_id id;
    cn_status left = os_dir_entry_identity(dirs[0], "made", &id);
    if (created == CN_OK) os_dir_close(dirs[MANY]);
    for (uint32_t i = 0; i < opened; i++) os_dir_close(dirs[i]);
    CN_CHECK(opened == MANY && created == CN_OK && left == CN_OK);
    os_test_remove(dir);
}

#ifdef _WIN32
/* True when path has a protected DACL holding one ACE. */
static bool owner_only(const char *path)
{
    alignas(8) uint8_t descriptor[512];
    DWORD needed = 0;
    if (!GetFileSecurityA(path, DACL_SECURITY_INFORMATION, descriptor, sizeof(descriptor), &needed)) return false;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    BOOL present = FALSE, defaulted = FALSE;
    ACL *acl = nullptr;
    return GetSecurityDescriptorControl(descriptor, &control, &revision) && (control & SE_DACL_PROTECTED) != 0 &&
           GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) && present && acl != nullptr &&
           acl->AceCount == 1;
}
#else
/* True when path is a directory only its owner can read, write or enter. */
static bool owner_only(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700;
}

/* Creates name in dir by the bare call, which takes any byte but '/' and NUL. */
static bool raw_create(const char *dir, const char *name)
{
    char path[OS_TEST_PATH];
    os_test_join(path, dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    close(fd);
    return true;
}
#endif

/* Counts the entries of dir, and tells whether one called name is a directory. */
static uint32_t list(os_dir *dir, const char *name, bool *name_is_dir)
{
    char entry[OS_DIR_NAME_BYTES];
    bool is_dir = false;
    uint32_t n = 0;
    *name_is_dir = false;
    for (cn_status status = os_dir_next(dir, true, entry, sizeof(entry), &is_dir); status == CN_OK;
         status = os_dir_next(dir, false, entry, sizeof(entry), &is_dir)) {
        n++;
        if (strcmp(entry, name) == 0) *name_is_dir = is_dir;
    }
    return n;
}

enum { MANY = 300 };

/* Lists dir, which holds the files f0 .. f<MANY-1> and maybe others. True when each f<i> came exactly once. */
static bool each_once(os_dir *dir)
{
    char entry[OS_DIR_NAME_BYTES];
    bool is_dir = false;
    static uint8_t seen[MANY];
    memset(seen, 0, sizeof(seen));
    for (cn_status status = os_dir_next(dir, true, entry, sizeof(entry), &is_dir); status == CN_OK;
         status = os_dir_next(dir, false, entry, sizeof(entry), &is_dir)) {
        char *end = nullptr;
        unsigned long index = entry[0] == 'f' ? strtoul(entry + 1, &end, 10) : MANY;
        if (end != nullptr && *end == 0 && index < MANY) seen[index]++;
    }
    for (uint32_t i = 0; i < MANY; i++)
        if (seen[i] != 1) return false;
    return true;
}

CN_TEST(u_os_temp_dirs)
{
    char root[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("temp_dirs", root);
    os_dir *temp = nullptr, *private_dir = nullptr, *again = nullptr;
    os_file *owner = nullptr, *other = nullptr;
    CN_CHECK(os_dir_open(root, &temp, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_dir(temp, "cn-00ff-1", &private_dir, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_dir(temp, "cn-00ff-1", &again, nullptr) == CN_ERR_FILE_EXISTS && again == nullptr);
    os_test_join(path, root, "cn-00ff-1");
    CN_CHECK(owner_only(path));
    // The owner record is held exclusively, so it cannot be opened again. Once closed, it can.
    CN_CHECK(os_dir_create_file(private_dir, "owner", OS_READ | OS_WRITE | OS_LOCK_EXCLUSIVE, &owner, nullptr) ==
             CN_OK);
    CN_CHECK(os_dir_open_file(private_dir, "owner", OS_READ | OS_LOCK_EXCLUSIVE, &other, nullptr) == CN_ERR_LOCKED);
    os_file_close(owner);
    CN_CHECK(os_dir_open_file(private_dir, "owner", OS_READ | OS_LOCK_EXCLUSIVE, &other, nullptr) == CN_OK);
    os_file_close(other);
    CN_CHECK(os_dir_open_file(private_dir, "absent", OS_READ, &other, nullptr) == CN_ERR_NOT_FOUND);

    bool is_dir = false;
    CN_CHECK(list(temp, "cn-00ff-1", &is_dir) == 1 && is_dir);
    CN_CHECK(list(private_dir, "owner", &is_dir) == 1 && !is_dir);

#ifdef _WIN32
    // A read-only open does not ask for deletion, so a handle that does not share it leaves the open possible.
    os_test_join(path, root, "cn-00ff-1\\owner");
    HANDLE keeper =
        CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    CN_CHECK(keeper != INVALID_HANDLE_VALUE);
    CN_CHECK(os_dir_open_file(private_dir, "owner", OS_READ, &other, nullptr) == CN_OK);
    os_file_close(other);
    CloseHandle(keeper);
#endif

    // Many entries come once each. A buffer that is too small is refused before the scan moves, and nothing is written.
    os_dir *crowd = nullptr;
    CN_CHECK(os_dir_create_dir(temp, "crowd", &crowd, nullptr) == CN_OK);
    char name[16];
    for (uint32_t i = 0; i < MANY; i++) {
        snprintf(name, sizeof(name), "f%u", i);
        CN_CHECK(os_dir_create_file(crowd, name, OS_WRITE, &other, nullptr) == CN_OK);
        os_file_close(other);
    }
    CN_CHECK(each_once(crowd));
    // A long name, one with no UTF-8 form (skipped, since no name the engine passes reaches it) and a read-only file.
#ifdef _WIN32
    enum { LONG_CHARS = 200 }; // 200 UTF-16 units, 600 bytes
#else
    enum { LONG_CHARS = 85 }; // 255 bytes, the most a POSIX name holds
#endif
    static char long_name[3 * LONG_CHARS + 1];
    for (uint32_t i = 0; i < LONG_CHARS; i++) memcpy(long_name + (size_t)i * 3, "\xe2\x9c\x93", 3);
    CN_CHECK(os_dir_create_file(crowd, long_name, OS_WRITE, &other, nullptr) == CN_OK);
    os_file_close(other);
    os_test_join(path, root, "crowd");
#ifdef _WIN32
    static wchar_t wide[OS_TEST_PATH];
    MultiByteToWideChar(CP_UTF8, 0, root, -1, wide, OS_TEST_PATH);
    wcscat(wide, L"\\crowd\\bad\xD800");
    HANDLE bad = CreateFileW(wide, GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    CN_CHECK(bad != INVALID_HANDLE_VALUE);
    CloseHandle(bad);
#else
    const bool made = raw_create(path, "bad\xff");
    CN_CHECK(made || errno == EILSEQ); // APFS takes no such name
#endif
    os_dir *fresh = nullptr;
    CN_CHECK(os_dir_open_dir(temp, "crowd", &fresh) == CN_OK);
    char small[OS_DIR_NAME_BYTES - 1];
    memset(small, 'x', sizeof(small));
    CN_CHECK(os_dir_next(fresh, true, small, sizeof(small), &is_dir) == CN_ERR_ARGUMENT && small[0] == 'x');
    CN_CHECK(list(fresh, long_name, &is_dir) == MANY + 1);
    os_dir_close(fresh);
    os_test_join(path, root, "crowd" OS_SEP "f0");
#ifdef _WIN32
    CN_CHECK(SetFileAttributesA(path, FILE_ATTRIBUTE_READONLY));
#else
    CN_CHECK(chmod(path, 0400) == 0);
#endif
    CN_CHECK(os_dir_remove(crowd, "f0") == CN_OK);
    // A file another handle keeps open, sharing deletion, loses its name at once.
    os_file_id gone;
#ifdef _WIN32
    os_test_join(path, root, "crowd\\f1");
    keeper = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
    CN_CHECK(keeper != INVALID_HANDLE_VALUE);
    CN_CHECK(os_dir_remove(crowd, "f1") == CN_OK && os_dir_entry_identity(crowd, "f1", &gone) == CN_ERR_NOT_FOUND);
    CloseHandle(keeper);
#else
    CN_CHECK(os_dir_open_file(crowd, "f1", OS_READ, &other, nullptr) == CN_OK);
    CN_CHECK(os_dir_remove(crowd, "f1") == CN_OK && os_dir_entry_identity(crowd, "f1", &gone) == CN_ERR_NOT_FOUND);
    os_file_close(other);
#endif
    CN_CHECK(os_dir_remove(crowd, long_name) == CN_OK);
#ifdef _WIN32
    CN_CHECK(DeleteFileW(wide));
#else
    os_test_join(path, root, "crowd/bad\xff");
    CN_CHECK(cn_test_remove(path) == made);
#endif
    for (uint32_t i = 2; i < MANY; i++) {
        snprintf(name, sizeof(name), "f%u", i);
        CN_CHECK(os_dir_remove(crowd, name) == CN_OK);
    }
    os_dir_close(crowd);
    CN_CHECK(os_dir_remove(temp, "crowd") == CN_OK);

    // A held directory and a non-empty one stay; a link goes without its target, and no open follows it. POSIX pins
    // no name, so only Windows refuses the held one.
#ifdef _WIN32
    CN_CHECK(os_dir_remove(temp, "cn-00ff-1") == CN_ERR_LOCKED);
#endif
    os_test_join(path, root, "link");
    CN_CHECK(os_test_symlink(path, "cn-00ff-1", true));
    CN_CHECK(os_dir_open_dir(temp, "link", &again) == CN_ERR_FILE_ACCESS_DENIED && again == nullptr);
    CN_CHECK(os_dir_remove(temp, "link") == CN_OK);
    os_file_id kept;
    CN_CHECK(os_dir_entry_identity(private_dir, "owner", &kept) == CN_OK);
    os_dir_close(private_dir);
    CN_CHECK(os_dir_remove(temp, "cn-00ff-1") == CN_ERR_BUSY);
    CN_CHECK(os_dir_open_dir(temp, "cn-00ff-1", &private_dir) == CN_OK);
    CN_CHECK(os_dir_remove(private_dir, "owner") == CN_OK);
    CN_CHECK(os_dir_remove(private_dir, "owner") == CN_ERR_NOT_FOUND);
    os_dir_close(private_dir);
    CN_CHECK(os_dir_remove(temp, "cn-00ff-1") == CN_OK);
    CN_CHECK(list(temp, "", &is_dir) == 0);
    CN_CHECK(os_dir_remove(temp, "..") == CN_ERR_ARGUMENT);
    os_dir_close(temp);
    os_test_remove(root);
}

#ifdef _WIN32
/* Creates name in dir through its \\?\ path, which keeps a trailing dot or space and a device name. */
static bool raw_create(const char *dir, const wchar_t *name)
{
    static wchar_t wide[OS_TEST_PATH];
    wcscpy(wide, L"\\\\?\\");
    MultiByteToWideChar(CP_UTF8, 0, dir, -1, wide + 4, OS_TEST_PATH - 4);
    wcscat(wide, L"\\");
    wcscat(wide, name);
    HANDLE file = CreateFileW(wide, GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    CloseHandle(file);
    return true;
}
#endif

CN_TEST(u_os_dir_listed_names)
{
    char dir[OS_TEST_PATH], entry[OS_DIR_NAME_BYTES];
    os_test_dir("listed_names", dir);
#ifdef _WIN32
    const wchar_t *raw[] = {L"x.", L"x ", L"...", L"nul", L"com1.txt"};
#else
    const char *raw[] = {"x.", "x ", "...", "nul", "com1.txt", "a\\b", "c:x"};
#endif
    enum { RAW = sizeof(raw) / sizeof(raw[0]) };
    for (uint32_t i = 0; i < RAW; i++) CN_CHECK(raw_create(dir, raw[i]));
    os_dir *held = nullptr;
    CN_CHECK(os_dir_open(dir, &held, nullptr) == CN_OK);
    // Every listed name can be looked up and removed, even one that no Win32 path reaches.
    bool is_dir = false;
    uint32_t listed = 0;
    os_file_id id;
    for (; listed <= RAW && os_dir_next(held, true, entry, sizeof(entry), &is_dir) == CN_OK; listed++) {
        CN_CHECK(os_dir_entry_identity(held, entry, &id) == CN_OK);
        CN_CHECK(os_dir_remove(held, entry) == CN_OK);
    }
    CN_CHECK(listed == RAW);
    os_dir_close(held);
    os_test_remove(dir);
}

CN_TEST(u_os_dir_device_names)
{
    char dir[OS_TEST_PATH];
    os_test_dir("device_names", dir);
    os_dir *held = nullptr, *sub = nullptr;
    os_file *file = nullptr;
    CN_CHECK(os_dir_open(dir, &held, nullptr) == CN_OK);
    // Win32 paths send these names to a device in any directory, whatever the case or extension, so no new name may be
    // one of them.
    const char *devices[] = {"nul",  "CON",      "Prn.txt",     "aux.tar.gz",    "nul .csv", "com0",
                             "COM9", "lpt1.log", "com\xc2\xb9", "LPT\xc2\xb3.x", "conin$",   "CONOUT$.log"};
    for (uint32_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        CN_CHECK(os_dir_create_file(held, devices[i], OS_WRITE, &file, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(os_dir_create_dir(held, "lpt9", &sub, nullptr) == CN_ERR_ARGUMENT && sub == nullptr);
    CN_CHECK(os_dir_create_file(held, "staged", OS_WRITE, &file, nullptr) == CN_OK);
    bool published = false;
    CN_CHECK(os_dir_publish(held, file, "Aux.db", &published) == CN_ERR_ARGUMENT && !published);
    os_file_close(file);
    CN_CHECK(os_dir_remove(held, "staged") == CN_OK);
    const char *plain[] = {"nul1", "com10", "lpt", "connect", "conin", "xnul", "com\xc2\xb2x", "con$"};
    for (uint32_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
        CN_CHECK(os_dir_create_file(held, plain[i], OS_WRITE, &file, nullptr) == CN_OK);
        os_file_close(file);
        CN_CHECK(os_dir_remove(held, plain[i]) == CN_OK);
    }
    os_dir_close(held);
    os_test_remove(dir);
}
