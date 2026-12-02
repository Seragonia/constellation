/* Directory handles: pinned directory, exclusive create, publish without replacing. */
#include "os_test.h"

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
        // Another process tries to move the held directory away; the exit code is the OS error.
        char moved[OS_TEST_PATH];
        const char *dir = os_test_arg();
        snprintf(moved, sizeof(moved), "%s_moved", dir);
        ExitProcess(MoveFileA(dir, moved) ? 0 : GetLastError());
    }
    char dir[OS_TEST_PATH], path[OS_TEST_PATH], text[OS_TEST_PATH];
    os_test_dir("dir_ops", dir);
    os_dir *held = nullptr;
    CN_CHECK(os_dir_open(dir, &held, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(held, text, OS_TEST_PATH) == CN_OK && _stricmp(text, dir) == 0);
    CN_CHECK(os_test_child("u_os_dir_ops", "rename", dir) == ERROR_SHARING_VIOLATION);

    os_file *staged = nullptr, *second = nullptr;
    CN_CHECK(os_dir_create_file(held, "out.csv.tmp", OS_READ | OS_WRITE, &staged, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(held, "out.csv.tmp", OS_WRITE, &second, nullptr) == CN_ERR_FILE_EXISTS);
    CN_CHECK(write_text(staged, "first"));
    CN_CHECK(os_file_sync(staged) == CN_OK);
    os_file_id staged_id, entry_id;
    CN_CHECK(os_file_identity(staged, &staged_id) == CN_OK);
    CN_CHECK(os_dir_publish(held, staged, "out.csv") == CN_OK);
    CN_CHECK(os_dir_entry_identity(held, "out.csv", &entry_id) == CN_OK);
    CN_CHECK(memcmp(&staged_id, &entry_id, sizeof(entry_id)) == 0);
    CN_CHECK(os_dir_entry_identity(held, "out.csv.tmp", &entry_id) == CN_ERR_NOT_FOUND);
    os_file_close(staged);

    // A final name that appeared meanwhile is never replaced: the publish fails and both files stay.
    CN_CHECK(os_dir_create_file(held, "late.tmp", OS_READ | OS_WRITE, &second, nullptr) == CN_OK);
    CN_CHECK(write_text(second, "second"));
    CN_CHECK(os_dir_publish(held, second, "out.csv") == CN_ERR_FILE_EXISTS);
    os_file_close(second);
    CN_CHECK(os_dir_entry_identity(held, "out.csv", &entry_id) == CN_OK);
    CN_CHECK(memcmp(&staged_id, &entry_id, sizeof(entry_id)) == 0);
    CN_CHECK(os_dir_entry_identity(held, "late.tmp", &entry_id) == CN_OK);

    // Creation never follows a link and names are single components.
    os_test_join(path, dir, "link.csv");
    CN_CHECK(CreateSymbolicLinkA(path, "elsewhere.csv", SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE));
    CN_CHECK(os_dir_create_file(held, "link.csv", OS_WRITE, &second, nullptr) == CN_ERR_FILE_EXISTS);
    os_test_join(path, dir, "elsewhere.csv");
    CN_CHECK(GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES);
    const char *bad[] = {"", ".", "..", "a\\b", "a/b", "c:x", "x.csv:stream"};
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CN_CHECK(os_dir_create_file(held, bad[i], OS_WRITE, &second, nullptr) == CN_ERR_ARGUMENT);
        CN_CHECK(os_dir_entry_identity(held, bad[i], &entry_id) == CN_ERR_ARGUMENT);
    }
    os_dir_close(held);
    CN_CHECK(os_test_child("u_os_dir_ops", "rename", dir) == 0);
    snprintf(path, sizeof(path), "%s_moved", dir);
    os_test_remove(path);
}

CN_TEST(u_os_dir_pool)
{
    char dir[OS_TEST_PATH];
    os_test_dir("dir_pool", dir);
    os_dir *dirs[OS_DIRS_MAX + 1] = {0};
    uint32_t opened = 0;
    while (opened < OS_DIRS_MAX && os_dir_open(dir, &dirs[opened], nullptr) == CN_OK) opened++;
    cn_status full = os_dir_open(dir, &dirs[OS_DIRS_MAX], nullptr);
    for (uint32_t i = 0; i < opened; i++) os_dir_close(dirs[i]);
    CN_CHECK(opened == OS_DIRS_MAX && full == CN_ERR_BUSY && dirs[OS_DIRS_MAX] == nullptr);
    os_test_remove(dir);
}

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

/* Counts the entries of dir and whether one called name is a directory. */
static uint32_t list(os_dir *dir, const char *name, bool *name_is_dir)
{
    char entry[OS_NAME_CHARS * 3 + 1];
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
    // The owner record, held exclusively, cannot be opened again; once closed it can.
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
    char tiny[2];
    CN_CHECK(os_dir_next(private_dir, true, tiny, sizeof(tiny), &is_dir) == CN_ERR_ARGUMENT);

    // A held directory and a non-empty one stay; a link goes without its target, and no open follows it.
    CN_CHECK(os_dir_remove(temp, "cn-00ff-1") == CN_ERR_LOCKED);
    os_test_join(path, root, "link");
    CN_CHECK(CreateSymbolicLinkA(path, "cn-00ff-1",
                                 SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE));
    CN_CHECK(os_dir_open_dir(temp, "link", &again) == CN_ERR_FILE_ACCESS_DENIED && again == nullptr);
    CN_CHECK(os_dir_remove(temp, "link") == CN_OK);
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
