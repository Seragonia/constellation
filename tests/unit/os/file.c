/* Files: the sync call, resizing, the overwrite check, share-mode locks and the file pool. */
#include "os_test.h"

#include <stdio.h>
#if defined(__linux__)
#include <linux/magic.h>
#include <sys/statfs.h>
#endif

#ifndef CN_OS_SOURCE_DIR
#error "the os tests need CN_OS_SOURCE_DIR"
#endif

#ifdef _WIN32
#define OS_TEST_SOURCE(file) file
#else
#define OS_TEST_SOURCE(file) "posix/" file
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

#ifdef _WIN32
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
#endif

CN_TEST(u_os_sync_call)
{
    // Checkpoints and file growth still require a real flush.
    const char *files[] = {OS_TEST_SOURCE("os_file.c"), OS_TEST_SOURCE("os_io.c"), OS_TEST_SOURCE("os_path.c"),
                           OS_TEST_SOURCE("os_dir.c")};
#ifdef _WIN32
    CN_CHECK(source_has("os_file.c", "FlushFileBuffers(file->handle)"));
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(source_has(files[i], "FILE_FLAG_WRITE_THROUGH") == (i == 0));
        CN_CHECK(!source_has(files[i], "NtFlushBuffersFileEx"));
    }
    CN_CHECK(imports("kernel32.dll", "FlushFileBuffers"));
    CN_CHECK(!imports("ntdll.dll", "NtFlushBuffersFileEx"));
#else
    // fdatasync on Linux and F_FULLFSYNC on macOS, whose fsync stops at the drive's cache; no write-through opens.
    CN_CHECK(source_has(files[0], "fdatasync(fd)") && source_has(files[0], "fcntl(fd, F_FULLFSYNC)"));
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(!source_has(files[i], "O_DSYNC") && !source_has(files[i], "O_SYNC"));
#endif

    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("sync_call", dir);
    os_test_join(path, dir, "synced.db");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_write_at(file, 0, "commit", 6) == CN_OK);
    uint64_t syncs = os_test_calls(OS_CALL_SYNC);
    CN_CHECK(os_file_sync(file) == CN_OK);
    CN_CHECK(os_test_calls(OS_CALL_SYNC) == syncs + 1);
    // The new name is verified by the file's flush and its directory's.
    bool verified = false;
    syncs = os_test_calls(OS_CALL_SYNC);
    CN_CHECK(os_file_create_durable(file, path, &verified) == CN_OK && verified);
    CN_CHECK(os_test_calls(OS_CALL_SYNC) == syncs + 2);
    // A directory that refuses the flush for access leaves the file's flush as the claim, which covers the name on
    // Windows only.
    os_test_fault(OS_FAULT_PARENT_DENIED);
    syncs = os_test_calls(OS_CALL_SYNC);
#ifdef _WIN32
    const bool covered = true;
#else
    const bool covered = false;
#endif
    CN_CHECK(os_file_create_durable(file, path, &verified) == CN_OK && verified == covered);
    CN_CHECK(os_test_fault_used(OS_FAULT_PARENT_DENIED) && os_test_calls(OS_CALL_SYNC) == syncs + 1);
    // Any other file system stays unverified, its file still flushed.
    os_test_fault(OS_FAULT_FS_OTHER);
    syncs = os_test_calls(OS_CALL_SYNC);
    CN_CHECK(os_file_create_durable(file, path, &verified) == CN_OK && !verified);
    CN_CHECK(os_test_fault_used(OS_FAULT_FS_OTHER) && os_test_calls(OS_CALL_SYNC) == syncs + 1);
    // The path must name the file whose name is made durable.
    os_test_join(path, dir, "other.db");
    os_file *other = nullptr;
    CN_CHECK(os_file_open(path, OS_WRITE | OS_CREATE_NEW, &other, nullptr) == CN_OK);
    os_file_close(other);
    CN_CHECK(os_file_create_durable(file, path, &verified) == CN_ERR_ARGUMENT && !verified);
    os_file_close(file);
#ifdef _WIN32
    // A file at the root of a volume has the root as its directory; a root that refuses new files is passed over.
    char root[OS_TEST_PATH];
    snprintf(root, sizeof root, "%c:\\cn_sync_call_%lu.db", dir[0], cn_test_pid());
    if (os_file_open(root, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK) {
        syncs = os_test_calls(OS_CALL_SYNC);
        CN_CHECK(os_file_create_durable(file, root, &verified) == CN_OK && verified);
        CN_CHECK(os_test_calls(OS_CALL_SYNC) == syncs + 2);
        os_file_close(file);
        cn_test_remove(root);
    }
#endif
    os_test_remove(dir);
}

CN_TEST(u_os_resize)
{
#ifdef _WIN32
    CN_CHECK(!source_has("os_file.c", "SetFileValidData"));
#endif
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

#ifdef _WIN32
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
#else
/* Whether a file in dir is overwrite-safe by its file system: ext4 on Linux, nothing on macOS. */
static bool overwrite_expected(const char *dir)
{
#ifdef __linux__
    struct statfs fs;
    return statfs(dir, &fs) == 0 && fs.f_type == EXT4_SUPER_MAGIC;
#else
    (void)dir;
    return false;
#endif
}

CN_TEST(u_os_overwrite_ok)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("overwrite_ok", dir);
    os_test_join(path, dir, "plain.db");
    bool expected = overwrite_expected(dir), ok = !expected;
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    cn_status status = os_file_overwrite_ok(file, &ok);
    os_file_close(file);
    os_test_remove(dir);
    CN_CHECK(status == CN_OK && ok == expected);
}
#endif

CN_TEST(u_os_lock_share)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("lock_share", dir);
    os_test_join(path, dir, "locked.db");
    os_file *writer = nullptr, *reader = nullptr, *other = nullptr;
    struct base_error err;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_LOCK_EXCLUSIVE, &writer, nullptr) == CN_OK);
    // Writer excludes all other open, error names the file and why it failed.
    CN_CHECK(os_file_open(path, OS_READ | OS_LOCK_SHARED, &reader, &err) == CN_ERR_LOCKED && reader == nullptr);
#ifdef _WIN32
    CN_CHECK(err.os_error == ERROR_SHARING_VIOLATION);
#else
    CN_CHECK(err.os_error == EWOULDBLOCK);
#endif
    CN_CHECK(strstr(err.message, "locked.db") != nullptr);
    CN_CHECK(strncmp(err.message, "the file is in use by another process: ", 39) == 0);
    os_file_id held, probed;
    CN_CHECK(os_path_identity(path, &probed) == CN_OK && os_file_identity(writer, &held) == CN_OK);
    CN_CHECK(memcmp(&held, &probed, sizeof(held)) == 0);
    os_file_close(writer);
    // Readers share, and a writer waits for all of them to close.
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
    enum { MANY = 3 * 64 + 8 };
    static os_file *files[MANY + 1];
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &files[0], nullptr) == CN_OK);
    uint32_t opened = 1;
    while (opened < MANY && os_file_open(path, OS_READ, &files[opened], nullptr) == CN_OK) opened++;
    // Past three blocks of the pool, every file is open at once, and a create inside a directory still works.
    bool distinct = true;
    for (uint32_t i = 1; i < opened; i++) distinct = distinct && files[i] != files[i - 1];
    os_dir *held = nullptr;
    os_file_id id;
    CN_CHECK(os_dir_open(dir, &held, nullptr) == CN_OK);
    cn_status created = os_dir_create_file(held, "made.db", OS_WRITE, &files[MANY], nullptr);
    cn_status left = os_dir_entry_identity(held, "made.db", &id);
    if (created == CN_OK) os_file_close(files[MANY]);
    CN_CHECK(os_dir_remove(held, "made.db") == CN_OK);
    os_dir_close(held);
    for (uint32_t i = 0; i < opened; i++) os_file_close(files[i]);
    CN_CHECK(opened == MANY && distinct && created == CN_OK && left == CN_OK);
    // Closed objects go back to their blocks, so the same count opens again.
    opened = 0;
    while (opened < MANY && os_file_open(path, OS_READ, &files[opened], nullptr) == CN_OK) opened++;
    for (uint32_t i = 0; i < opened; i++) os_file_close(files[i]);
    CN_CHECK(opened == MANY);
    files[0] = nullptr;
    os_test_join(path, dir, "made.db");
#ifdef _WIN32
    // A created file the completion port then refuses is removed again; an opened one stays.
    os_test_fault(OS_FAULT_PORT_ADD);
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, &files[0], nullptr) == CN_ERR_IO);
    CN_CHECK(files[0] == nullptr && os_path_identity(path, &id) == CN_ERR_NOT_FOUND);
    os_test_join(path, dir, "pooled.db");
    os_test_fault(OS_FAULT_PORT_ADD);
    CN_CHECK(os_file_open(path, OS_READ | OS_DIRECT, &files[0], nullptr) == CN_ERR_IO);
    CN_CHECK(os_path_identity(path, &id) == CN_OK);
#else
    // A created file whose lock the kernel cannot record is removed again, by path and in a directory; an opened one
    // stays.
    os_test_fault(OS_FAULT_LOCK);
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_LOCK_EXCLUSIVE, &files[0], nullptr) ==
             CN_ERR_IO);
    CN_CHECK(os_test_fault_used(OS_FAULT_LOCK));
    CN_CHECK(files[0] == nullptr && os_path_identity(path, &id) == CN_ERR_NOT_FOUND);
    CN_CHECK(os_dir_open(dir, &held, nullptr) == CN_OK);
    os_test_fault(OS_FAULT_LOCK);
    cn_status refused = os_dir_create_file(held, "made.db", OS_WRITE | OS_LOCK_EXCLUSIVE, &files[0], nullptr);
    left = os_dir_entry_identity(held, "made.db", &id);
    os_dir_close(held);
    CN_CHECK(refused == CN_ERR_IO && files[0] == nullptr && left == CN_ERR_NOT_FOUND);
    os_test_join(path, dir, "pooled.db");
    os_test_fault(OS_FAULT_LOCK);
    CN_CHECK(os_file_open(path, OS_READ | OS_LOCK_SHARED, &files[0], nullptr) == CN_ERR_IO);
    CN_CHECK(os_path_identity(path, &id) == CN_OK);
#endif
    os_test_remove(dir);
}

/* A pool source of two 64 KiB blocks that refuses while refusing is set, counting what it gives and gets back. */
enum { POOL_BLOCK = 65536 };
static struct {
    uint8_t *blocks;
    uint32_t taken, given, asked;
    bool refusing;
} pool_source;

static void *pool_source_take(void *)
{
    pool_source.asked++;
    return pool_source.refusing || pool_source.taken == 2
               ? nullptr
               : pool_source.blocks + (size_t)POOL_BLOCK * pool_source.taken++;
}

static void pool_source_give(void *, void *block)
{
    if (block == pool_source.blocks || block == pool_source.blocks + POOL_BLOCK) pool_source.given++;
}

CN_TEST(u_os_pool_source)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("pool_source", dir);
    os_test_join(path, dir, "pooled.db");
    enum { MANY = 8 * 64 };
    static os_file *files[MANY];
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW, &files[0], nullptr) == CN_OK);
    void *blocks = nullptr;
    CN_CHECK(os_mem_reserve(2 * POOL_BLOCK, &blocks) == CN_OK && os_mem_commit(blocks, 2 * POOL_BLOCK) == CN_OK);
    pool_source.blocks = blocks;
    pool_source.taken = pool_source.given = pool_source.asked = 0;
    pool_source.refusing = true;
    os_pool_source(
        &(struct os_block_source){.take = pool_source_take, .give = pool_source_give, .block_bytes = POOL_BLOCK});
    // Every object the pool already has is taken first; the open that needs a new block then fails with the source's
    // refusal, and the OS gives no block in its place.
    uint32_t opened = 1;
    cn_status refused = CN_OK;
    while (opened < MANY && (refused = os_file_open(path, OS_READ, &files[opened], nullptr)) == CN_OK) opened++;
    CN_CHECK(refused == CN_ERR_OS_COMMIT && pool_source.asked == 1);
    pool_source.refusing = false;
    cn_status grown = os_file_open(path, OS_READ, &files[opened], nullptr);
    bool inside = grown == CN_OK && (uint8_t *)files[opened] > pool_source.blocks &&
                  (uint8_t *)files[opened] < pool_source.blocks + POOL_BLOCK;
    if (grown == CN_OK) opened++;
    for (uint32_t i = 0; i < opened; i++) os_file_close(files[i]);
    // Removing the source gives its block back.
    os_pool_source(nullptr);
    CN_CHECK(grown == CN_OK && inside && pool_source.taken == 1 && pool_source.given == 1);
    os_mem_release(blocks, 2 * POOL_BLOCK);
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
    // The directory's own name cut short is no ancestor, nor is the file itself; the root is.
    CN_CHECK(os_file_under(file, canonical, len - 1, &under) == CN_OK && !under);
    os_test_join(path, canonical, "x.db");
    CN_CHECK(os_file_under(file, path, (uint32_t)strlen(path), &under) == CN_OK && !under);
#ifdef _WIN32
    uint32_t root = 3; // the drive's root, C:\.
#else
    uint32_t root = 1;
#endif
    CN_CHECK(os_file_under(file, canonical, root, &under) == CN_OK && under && canonical[root - 1] == OS_SEP[0]);
    CN_CHECK(os_file_under(file, "\xff", 1, &under) == CN_ERR_ARGUMENT);
    os_dir_close(opened);
    os_file_close(file);
    os_test_remove(dir);
}
