/* Files: the sync call, resizing, the overwrite check, share-mode locks and the file pool. */
#include "os_test.h"

#include <stdio.h>

#ifndef CN_OS_SOURCE_DIR
#error "the os tests need CN_OS_SOURCE_DIR"
#endif

/* True when the os source file contains text. */
static bool source_has(const char *file, const char *text)
{
    char path[OS_TEST_PATH];
    os_test_join(path, CN_OS_SOURCE_DIR, file);
    FILE *source = fopen(path, "rb");
    if (source == nullptr) return false;
    static char content[1 << 16];
    size_t len = fread(content, 1, sizeof(content) - 1, source);
    fclose(source);
    content[len] = 0;
    return strstr(content, text) != nullptr;
}

/* True when this executable imports function from dll (names compared without case). */
static bool imports(const char *dll, const char *function)
{
    const uint8_t *image = (const uint8_t *)GetModuleHandleA(nullptr);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)image;
    const IMAGE_NT_HEADERS64 *headers = (const IMAGE_NT_HEADERS64 *)(image + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY table = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (const IMAGE_IMPORT_DESCRIPTOR *desc = (const void *)(image + table.VirtualAddress); desc->Name != 0; desc++) {
        if (_stricmp((const char *)(image + desc->Name), dll) != 0) continue;
        for (const IMAGE_THUNK_DATA64 *thunk = (const void *)(image + desc->OriginalFirstThunk);
             thunk->u1.AddressOfData; thunk++) {
            if (IMAGE_SNAP_BY_ORDINAL64(thunk->u1.Ordinal)) continue;
            const IMAGE_IMPORT_BY_NAME *name = (const void *)(image + thunk->u1.AddressOfData);
            if (strcmp((const char *)name->Name, function) == 0) return true;
        }
    }
    return false;
}

CN_TEST(u_os_sync_call)
{
    // The durable call is FlushFileBuffers, bound at load; no write-through flag stands in for it.
    CN_CHECK(source_has("os_file.c", "FlushFileBuffers(file->handle)"));
    const char *files[] = {"os_file.c", "os_io.c", "os_path.c", "os_dir.c"};
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(!source_has(files[i], "WRITE_THROUGH"));
        CN_CHECK(!source_has(files[i], "NtFlushBuffersFileEx"));
    }
    CN_CHECK(imports("kernel32.dll", "FlushFileBuffers"));
    CN_CHECK(!imports("ntdll.dll", "NtFlushBuffersFileEx"));

    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("sync_call", dir);
    os_test_join(path, dir, "synced.db");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_write_at(file, 0, "commit", 6) == CN_OK);
    uint64_t syncs = os_test_calls(OS_CALL_SYNC);
    CN_CHECK(os_file_sync(file) == CN_OK);
    CN_CHECK(os_test_calls(OS_CALL_SYNC) == syncs + 1);
    bool verified = true;
    CN_CHECK(os_file_create_durable(file, path, &verified) == CN_OK && !verified);
    // The path must name the file whose name is made durable.
    os_test_join(path, dir, "other.db");
    os_file *other = nullptr;
    CN_CHECK(os_file_open(path, OS_WRITE | OS_CREATE_NEW, &other, nullptr) == CN_OK);
    os_file_close(other);
    CN_CHECK(os_file_create_durable(file, path, &verified) == CN_ERR_ARGUMENT && !verified);
    os_file_close(file);
    os_test_remove(dir);
}

CN_TEST(u_os_resize)
{
    CN_CHECK(!source_has("os_file.c", "SetFileValidData"));
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("resize", dir);
    os_test_join(path, dir, "sized.db");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    uint64_t size = 1;
    CN_CHECK(os_file_size(file, &size) == CN_OK && size == 0);
    CN_CHECK(os_file_resize(file, 1 << 20) == CN_OK && os_file_size(file, &size) == CN_OK && size == 1 << 20);
    // The grown range reads as zeros.
    uint8_t bytes[16];
    uint32_t got = 0;
    CN_CHECK(os_file_read_at(file, (1 << 20) - 16, bytes, 16, &got) == CN_OK && got == 16);
    for (uint32_t i = 0; i < 16; i++) CN_CHECK(bytes[i] == 0);
    CN_CHECK(os_file_resize(file, 4096) == CN_OK && os_file_size(file, &size) == CN_OK && size == 4096);
    CN_CHECK(os_file_resize(file, UINT64_MAX) == CN_ERR_ARGUMENT);
    os_file_close(file);
    os_test_remove(dir);
}

CN_TEST(u_os_overwrite_ok)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("overwrite_ok", dir);
    const DWORD controls[] = {0, FSCTL_SET_SPARSE, FSCTL_SET_COMPRESSION};
    const char *names[] = {"plain.db", "sparse.db", "compressed.db"};
    wchar_t file_system[MAX_PATH + 1] = {0};
    wchar_t wide_root[4] = {(wchar_t)dir[0], L':', L'\\', 0};
    GetVolumeInformationW(wide_root, nullptr, 0, nullptr, nullptr, nullptr, file_system, MAX_PATH + 1);
    bool ntfs = wcscmp(file_system, L"NTFS") == 0;
    for (uint32_t i = 0; i < 3; i++) {
        os_test_join(path, dir, names[i]);
        os_file *file = nullptr;
        CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
        if (controls[i] != 0) {
            HANDLE own = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, 0, nullptr);
            USHORT format = COMPRESSION_FORMAT_DEFAULT;
            DWORD got = 0;
            bool compress = controls[i] == FSCTL_SET_COMPRESSION;
            CN_CHECK(DeviceIoControl(own, controls[i], compress ? &format : nullptr, compress ? sizeof(format) : 0,
                                     nullptr, 0, &got, nullptr));
            CloseHandle(own);
        }
        bool ok = !ntfs;
        CN_CHECK(os_file_overwrite_ok(file, &ok) == CN_OK);
        CN_CHECK(ok == (ntfs && i == 0));
        os_file_close(file);
    }
    os_test_remove(dir);
}

CN_TEST(u_os_lock_share)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("lock_share", dir);
    os_test_join(path, dir, "locked.db");
    os_file *writer = nullptr, *reader = nullptr, *other = nullptr;
    struct base_error err;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_LOCK_EXCLUSIVE, &writer, nullptr) == CN_OK);
    // A writer excludes every other open, and the error names the file.
    CN_CHECK(os_file_open(path, OS_READ | OS_LOCK_SHARED, &reader, &err) == CN_ERR_LOCKED && reader == nullptr);
    CN_CHECK(err.os_error == ERROR_SHARING_VIOLATION);
    CN_CHECK(strstr(err.message, "locked.db") != nullptr);
    os_file_id held, probed;
    CN_CHECK(os_path_identity(path, &probed) == CN_OK && os_file_identity(writer, &held) == CN_OK);
    CN_CHECK(memcmp(&held, &probed, sizeof(held)) == 0);
    os_file_close(writer);
    // Readers share; a writer waits for all of them to close.
    CN_CHECK(os_file_open(path, OS_READ | OS_LOCK_SHARED, &reader, nullptr) == CN_OK);
    CN_CHECK(os_file_open(path, OS_READ | OS_LOCK_SHARED, &other, nullptr) == CN_OK);
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_LOCK_EXCLUSIVE, &writer, nullptr) == CN_ERR_LOCKED);
    os_file_close(other);
    os_file_close(reader);
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_LOCK_EXCLUSIVE, &writer, nullptr) == CN_OK);
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &other, nullptr) == CN_ERR_FILE_EXISTS);
    os_file_close(writer);
    os_test_remove(dir);
}

CN_TEST(u_os_file_pool)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("file_pool", dir);
    os_test_join(path, dir, "pooled.db");
    os_file *files[OS_FILES_MAX + 1] = {0};
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &files[0], nullptr) == CN_OK);
    uint32_t opened = 1;
    while (opened < OS_FILES_MAX && os_file_open(path, OS_READ, &files[opened], nullptr) == CN_OK) opened++;
    cn_status full = os_file_open(path, OS_READ, &files[OS_FILES_MAX], nullptr);
    // A create while the pool is full fails before anything is made, by path and inside a directory.
    os_test_join(path, dir, "made.db");
    cn_status created = os_file_open(path, OS_WRITE | OS_CREATE_NEW, &files[OS_FILES_MAX], nullptr);
    os_file_id id;
    cn_status left = os_path_identity(path, &id);
    for (uint32_t i = 0; i < opened; i++) os_file_close(files[i]);
    CN_CHECK(opened == OS_FILES_MAX && full == CN_ERR_BUSY && files[OS_FILES_MAX] == nullptr);
    CN_CHECK(created == CN_ERR_BUSY && left == CN_ERR_NOT_FOUND);
    os_dir *held = nullptr;
    CN_CHECK(os_dir_open(dir, &held, nullptr) == CN_OK);
    os_test_join(path, dir, "pooled.db");
    opened = 0;
    while (opened < OS_FILES_MAX && os_file_open(path, OS_READ, &files[opened], nullptr) == CN_OK) opened++;
    created = os_dir_create_file(held, "made.db", OS_WRITE, &files[OS_FILES_MAX], nullptr);
    left = os_dir_entry_identity(held, "made.db", &id);
    for (uint32_t i = 0; i < opened; i++) os_file_close(files[i]);
    os_dir_close(held);
    CN_CHECK(created == CN_ERR_BUSY && left == CN_ERR_NOT_FOUND);
    // A created file the completion port then refuses is removed again; an opened one stays.
    os_test_join(path, dir, "made.db");
    os_test_fault(OS_FAULT_PORT_ADD);
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, &files[0], nullptr) == CN_ERR_IO);
    CN_CHECK(files[0] == nullptr && os_path_identity(path, &id) == CN_ERR_NOT_FOUND);
    os_test_join(path, dir, "pooled.db");
    os_test_fault(OS_FAULT_PORT_ADD);
    CN_CHECK(os_file_open(path, OS_READ | OS_DIRECT, &files[0], nullptr) == CN_ERR_IO);
    CN_CHECK(os_path_identity(path, &id) == CN_OK);
    os_test_remove(dir);
}

CN_TEST(u_os_file_under)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH], canonical[OS_TEST_PATH];
    os_test_dir("under", dir);
    os_test_join(path, dir, "x.db");
    os_file *file = nullptr;
    os_dir *opened = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    CN_CHECK(os_dir_open(dir, &opened, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(opened, canonical, sizeof(canonical)) == CN_OK);
    uint32_t len = (uint32_t)strlen(canonical);
    bool under = false;
    CN_CHECK(os_file_under(file, canonical, len, &under) == CN_OK && under);
    // The directory's own name cut short is no ancestor, nor is the file itself; the drive's root is.
    CN_CHECK(os_file_under(file, canonical, len - 1, &under) == CN_OK && !under);
    CN_CHECK(os_file_canonical(file, path, sizeof(path)) == CN_OK);
    CN_CHECK(os_file_under(file, path, (uint32_t)strlen(path), &under) == CN_OK && !under);
    CN_CHECK(os_file_under(file, canonical, 3, &under) == CN_OK && under && canonical[2] == '\\');
    CN_CHECK(os_file_under(file, "\xff", 1, &under) == CN_ERR_ARGUMENT);
    os_dir_close(opened);
    os_file_close(file);
    os_test_remove(dir);
}
