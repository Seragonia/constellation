/* Files: opening with direct I/O and its buffered fallback, identity, size, sync, and synchronous transfers. */
#include "os_internal.h"

enum { OS_SYNC_IO_MAX = 65536, OS_ALIGN_MIN = 4096 };

struct os_open_request os_file_request(uint32_t flags)
{
    // Direct and temp files take the completion port; the CLI's own files stay synchronous.
    bool overlapped = (flags & (OS_DIRECT | OS_TEMP)) != 0;
    struct os_open_request req = {
        .access = FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        .attributes = FILE_ATTRIBUTE_NORMAL,
        .share = FILE_SHARE_READ | FILE_SHARE_WRITE,
        .disposition = (flags & (OS_CREATE_NEW | OS_TEMP)) != 0 ? FILE_CREATE : FILE_OPEN,
        .options = FILE_NON_DIRECTORY_FILE | (overlapped ? 0 : FILE_SYNCHRONOUS_IO_NONALERT),
        .follow_last = (flags & OS_NO_FOLLOW) == 0,
    };
    if (flags & OS_READ) req.access |= FILE_GENERIC_READ;
    if (flags & OS_WRITE) req.access |= FILE_GENERIC_WRITE;
    if (flags & OS_LOCK_SHARED) req.share = FILE_SHARE_READ;
    if (flags & OS_LOCK_EXCLUSIVE) req.share = 0;
    if (flags & OS_LOCK_DATABASE) req.share = FILE_SHARE_WRITE;
    // Unbuffered handles refuse append access.
    if (flags & OS_DIRECT) {
        req.access &= ~(ACCESS_MASK)FILE_APPEND_DATA;
        req.options |= FILE_NO_INTERMEDIATE_BUFFERING;
    }
    if (flags & OS_TEMP) {
        req.access |= DELETE;
        req.attributes = FILE_ATTRIBUTE_TEMPORARY;
        req.share = 0;
        req.options |= FILE_DELETE_ON_CLOSE;
    }
    return req;
}

/* The bytes a write reaches the disk in as one. No crash keeps a temp file, so a write torn inside a physical sector
 * costs it nothing, and only the logical sector, the unit of a transfer, binds it. */
static uint32_t os_file_sector(const FILE_STORAGE_INFO *storage, bool temp)
{
    return temp ? storage->LogicalBytesPerSector : storage->PhysicalBytesPerSectorForAtomicity;
}

cn_status os_file_adopt(os_file *file, HANDLE handle, uint32_t flags, bool direct, os_file **out)
{
    *out = nullptr;
    bool overlapped = (flags & (OS_DIRECT | OS_TEMP)) != 0;
    uint32_t align = 0;
    if (overlapped) {
        FILE_STORAGE_INFO storage;
        HANDLE port = os_port();
        os_count(OS_CALL_OTHER);
        bool ok = port != nullptr && GetFileInformationByHandleEx(handle, FileStorageInfo, &storage, sizeof(storage));
        os_count(OS_CALL_OTHER);
        if (!ok || os_fault(OS_FAULT_PORT_ADD) || CreateIoCompletionPort(handle, port, OS_KEY_FILE, 0) == nullptr) {
            os_pool_give(&os_state.file_pool, file);
            return CN_ERR_IO;
        }
        uint32_t sector = os_file_sector(&storage, (flags & OS_TEMP) != 0);
        align = sector > OS_ALIGN_MIN ? sector : OS_ALIGN_MIN;
    }
    *file = (struct os_file){
        .handle = handle, .align = align, .direct = direct, .overlapped = overlapped, .temp = (flags & OS_TEMP) != 0};
    *out = file;
    return CN_OK;
}

/* Closes handle and removes the file that it created. The handle has no delete access, because that would refuse every
 * later opener without FILE_SHARE_DELETE. The path is therefore reopened, and it must still name the same file. */
static void os_file_unlink_created(const char *utf8_path, HANDLE handle)
{
    os_file_id created = {0}, named = {0};
    bool known = os_handle_identity(handle, &created) == CN_OK;
    CloseHandle(handle);
    if (!known) return;
    const struct os_open_request req = {
        .access = DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        .disposition = FILE_OPEN,
        .options = FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
    };
    HANDLE again = nullptr;
    DWORD os_err = 0;
    if (os_path_open(utf8_path, &req, &again, &os_err) != CN_OK) return;
    if (os_handle_identity(again, &named) == CN_OK && memcmp(&named, &created, sizeof(named)) == 0)
        (void)os_handle_dispose(again);
    CloseHandle(again);
}

/* A regular file on disk: not a device, pipe or console, not a reparse point, and not a directory. */
static bool os_handle_regular(HANDLE handle)
{
    FILE_ATTRIBUTE_TAG_INFO tag = {0};
    os_count(OS_CALL_OTHER);
    if (GetFileType(handle) != FILE_TYPE_DISK) return false;
    os_count(OS_CALL_OTHER);
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag))) return false;
    return tag.ReparseTag == 0 && (tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
}

cn_status os_file_open(const char *utf8_path, uint32_t flags, os_file **out, struct base_error *error)
{
    *out = nullptr;
    bool regular = (flags & OS_REGULAR) != 0;
    if (regular && (flags & ~(OS_READ | OS_REGULAR | OS_NO_FOLLOW)) != 0)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "OS_REGULAR opens for reading only");
    // A statement's file never shows its path in an error.
    const char *shown = regular ? nullptr : utf8_path;
    os_file *file = os_pool_take(&os_state.file_pool);
    if (file == nullptr) return os_error_set(error, CN_ERR_OS_COMMIT, 0, shown);
    struct os_open_request req = os_file_request(flags);
    HANDLE handle = nullptr;
    DWORD os_err = 0;
    cn_status status = os_path_open(utf8_path, &req, &handle, &os_err);
    bool direct = (flags & OS_DIRECT) != 0;
    // On a file system that refuses unbuffered I/O, the same file is opened buffered, and os_file_io_geometry reports
    // it.
    if (direct && os_err == ERROR_INVALID_PARAMETER) {
        req.options &= ~(ULONG)FILE_NO_INTERMEDIATE_BUFFERING;
        direct = false;
        status = os_path_open(utf8_path, &req, &handle, &os_err);
    }
    if (status == CN_OK && regular && !os_handle_regular(handle)) {
        CloseHandle(handle);
        status = CN_ERR_FILE_ACCESS_DENIED;
    }
    if (status != CN_OK) {
        os_pool_give(&os_state.file_pool, file);
        return os_error_set(error, status, os_err, shown);
    }
    status = os_file_adopt(file, handle, flags, direct, out);
    if (status == CN_OK) return CN_OK;
    if (req.disposition == FILE_CREATE && (flags & OS_TEMP) == 0)
        os_file_unlink_created(utf8_path, handle);
    else
        CloseHandle(handle);
    return os_error_set(error, status, 0, shown);
}

void os_file_close(os_file *file)
{
    if (file == nullptr) return;
    os_count(OS_CALL_OTHER);
    BOOL closed = CloseHandle(file->handle);
    CN_ASSERT(closed);
    os_pool_give(&os_state.file_pool, file);
}

cn_status os_file_identity(os_file *file, os_file_id *out)
{
    return os_handle_identity(file->handle, out);
}

cn_status os_file_under(os_file *file, const char *dir_canonical, uint32_t len, bool *under)
{
    return os_handle_under(file->handle, dir_canonical, len, under);
}

cn_status os_file_size(os_file *file, uint64_t *out)
{
    *out = 0;
    LARGE_INTEGER size;
    os_count(OS_CALL_OTHER);
    if (!GetFileSizeEx(file->handle, &size)) return os_io_status(GetLastError());
    *out = (uint64_t)size.QuadPart;
    return CN_OK;
}

cn_status os_file_resize(os_file *file, uint64_t new_size)
{
    if (new_size > INT64_MAX) return CN_ERR_ARGUMENT;
    FILE_END_OF_FILE_INFO end = {.EndOfFile.QuadPart = (LONGLONG)new_size};
    os_count(OS_CALL_OTHER);
    if (!SetFileInformationByHandle(file->handle, FileEndOfFileInfo, &end, sizeof(end)))
        return os_io_status(GetLastError());
    return CN_OK;
}

cn_status os_file_lock_range(os_file *file, uint32_t offset, uint32_t bytes)
{
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) return CN_ERR_IO;
    // The low bit keeps this OVERLAPPED, which is on the stack, off the shared completion port.
    OVERLAPPED at = {.Offset = offset, .hEvent = (HANDLE)((uintptr_t)event | 1)};
    DWORD done;
    BOOL locked = LockFileEx(file->handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, bytes, 0, &at);
    if (!locked && GetLastError() == ERROR_IO_PENDING) locked = GetOverlappedResult(file->handle, &at, &done, TRUE);
    cn_status status = locked ? CN_OK : os_open_status(GetLastError());
    CloseHandle(event);
    return status;
}

cn_status os_file_sync(os_file *file)
{
    if (file->temp) return CN_OK;
    os_count(OS_CALL_SYNC);
    if (os_fault(OS_FAULT_SYNC)) return CN_ERR_IO;
    if (!FlushFileBuffers(file->handle)) return os_io_status(GetLastError());
    return CN_OK;
}

os_file *os_file_log_writer(os_file *file)
{
    if (!file->direct || file->temp) return file;
    os_count(OS_CALL_OTHER);
    HANDLE handle = ReOpenFile(file->handle, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH);
    if (handle == INVALID_HANDLE_VALUE) return file;
    os_file *slot = os_pool_take(&os_state.file_pool);
    os_file *writer = nullptr;
    if (slot == nullptr || os_file_adopt(slot, handle, OS_WRITE | OS_DIRECT, true, &writer) != CN_OK) {
        CloseHandle(handle);
        return file;
    }
    return writer;
}

cn_status os_file_io_geometry(os_file *file, uint32_t *logical_sector, uint32_t *physical_sector, bool *direct)
{
    *logical_sector = 0;
    *physical_sector = 0;
    *direct = false;
    FILE_STORAGE_INFO storage;
    os_count(OS_CALL_OTHER);
    if (!GetFileInformationByHandleEx(file->handle, FileStorageInfo, &storage, sizeof(storage)))
        return os_io_status(GetLastError());
    *logical_sector = storage.LogicalBytesPerSector;
    *physical_sector = os_file_sector(&storage, file->temp);
    *direct = file->direct;
    return CN_OK;
}

cn_status os_file_overwrite_ok(os_file *file, bool *safe)
{
    *safe = false;
    wchar_t file_system[MAX_PATH + 1];
    FILE_BASIC_INFO basic;
    os_count(OS_CALL_OTHER);
    if (!GetVolumeInformationByHandleW(file->handle, nullptr, 0, nullptr, nullptr, nullptr, file_system, MAX_PATH + 1))
        return os_io_status(GetLastError());
    os_count(OS_CALL_OTHER);
    if (!GetFileInformationByHandleEx(file->handle, FileBasicInfo, &basic, sizeof(basic)))
        return os_io_status(GetLastError());
    DWORD moved = FILE_ATTRIBUTE_COMPRESSED | FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_ENCRYPTED;
    *safe = wcscmp(file_system, L"NTFS") == 0 && (basic.FileAttributes & moved) == 0;
    return CN_OK;
}

/* Flushes the directory that holds handle's name: ERROR_ACCESS_DENIED in *os_err when the directory refuses the write
 * access a flush needs. */
static cn_status os_parent_flush(HANDLE handle, DWORD *os_err)
{
    *os_err = 0;
    if (os_fault(OS_FAULT_PARENT_DENIED)) {
        *os_err = ERROR_ACCESS_DENIED;
        return CN_ERR_FILE_ACCESS_DENIED;
    }
    struct os_path_slot *slot = os_path_slot_take();
    wchar_t *name = slot->path[0];
    os_count(OS_CALL_OTHER);
    DWORD chars = GetFinalPathNameByHandleW(handle, name, OS_PATH_CHARS, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    cn_status status = CN_ERR_IO;
    if (chars > 0 && chars < OS_PATH_CHARS) {
        // "\Device\HarddiskVolume3\d\x.db" names its directory "\Device\HarddiskVolume3\d"; a root keeps its separator.
        size_t cut = chars, seps = 0;
        while (cut > 0 && name[cut - 1] != L'\\') cut--;
        for (size_t i = 0; i + 1 < cut; i++) seps += name[i] == L'\\';
        if (cut > 1 && seps >= 3) cut--;
        const struct os_open_request req = {
            .access = FILE_ADD_FILE | SYNCHRONIZE,
            .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            .disposition = FILE_OPEN,
            .options = FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
        };
        HANDLE dir = nullptr;
        NTSTATUS opened = os_nt_open(nullptr, name, cut, &req, &dir);
        if (!NT_SUCCESS(opened)) {
            status = os_nt_status(opened, os_err);
        } else {
            os_count(OS_CALL_SYNC);
            status = CN_OK;
            if (!FlushFileBuffers(dir)) {
                *os_err = GetLastError();
                status = *os_err == ERROR_ACCESS_DENIED ? CN_ERR_FILE_ACCESS_DENIED : os_io_status(*os_err);
            }
            CloseHandle(dir);
        }
    }
    os_path_slot_give(slot);
    return status;
}

cn_status os_file_create_durable(os_file *file, const char *utf8_path, bool *verified)
{
    *verified = false;
    os_file_id named, opened;
    CN_TRY(os_path_identity(utf8_path, &named));
    CN_TRY(os_handle_identity(file->handle, &opened));
    if (memcmp(&named, &opened, sizeof(named)) != 0) return CN_ERR_ARGUMENT;
    CN_TRY(os_file_sync(file));
    wchar_t file_system[MAX_PATH + 1];
    os_count(OS_CALL_OTHER);
    if (!GetVolumeInformationByHandleW(file->handle, nullptr, 0, nullptr, nullptr, nullptr, file_system, MAX_PATH + 1))
        return os_io_status(GetLastError());
    bool journaled = wcscmp(file_system, L"NTFS") == 0 || wcscmp(file_system, L"ReFS") == 0;
    if (!journaled || os_fault(OS_FAULT_FS_OTHER)) return CN_OK;
    // The name is an entry of the parent directory. Where the directory refuses write access, the file's flush stands
    // alone: on a journaled file system it commits the journal up to the file's last change, which the create precedes.
    DWORD os_err = 0;
    cn_status flushed = os_parent_flush(file->handle, &os_err);
    if (flushed != CN_OK && os_err != ERROR_ACCESS_DENIED) return flushed;
    *verified = true;
    return CN_OK;
}

bool os_file_created_since_boot(os_file *file)
{
    FILE_BASIC_INFO info;
    if (!GetFileInformationByHandleEx(file->handle, FileBasicInfo, &info, sizeof info)) return true;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    uint64_t ticks = ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
    return (uint64_t)info.CreationTime.QuadPart >= ticks - 10000 * GetTickCount64();
}

cn_status os_file_read_at(os_file *file, uint64_t offset, void *buf, uint32_t len, uint32_t *done)
{
    *done = 0;
    CN_ASSERT(!file->overlapped && len <= OS_SYNC_IO_MAX);
    if (!os_io_in_range(offset, len)) return CN_ERR_IO;
    OVERLAPPED position = {.Offset = (DWORD)offset, .OffsetHigh = (DWORD)(offset >> 32)};
    DWORD got = 0;
    os_count(OS_CALL_READ);
    if (!ReadFile(file->handle, buf, len, &got, &position)) {
        DWORD err = GetLastError();
        if (err != ERROR_HANDLE_EOF) return os_io_status(err);
    }
    *done = got;
    return CN_OK;
}

cn_status os_file_write_at(os_file *file, uint64_t offset, const void *buf, uint32_t len)
{
    CN_ASSERT(!file->overlapped && len <= OS_SYNC_IO_MAX);
    if (!os_io_in_range(offset, len)) return CN_ERR_IO;
    OVERLAPPED position = {.Offset = (DWORD)offset, .OffsetHigh = (DWORD)(offset >> 32)};
    DWORD put = 0;
    os_count(OS_CALL_WRITE);
    if (!WriteFile(file->handle, buf, len, &put, &position)) return os_io_status(GetLastError());
    return put == len ? CN_OK : CN_ERR_IO;
}
