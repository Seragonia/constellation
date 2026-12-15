/* Directory handles: files and private directories created, listed, published and removed relative to a pinned
 * directory object, never through a link. */
#include "os_internal.h"

// ntdll calls that winternl.h does not declare. SetFileInformationByHandle refuses a rename relative to
// RootDirectory, so the rename goes to ntdll too.
NTSYSAPI NTSTATUS NTAPI NtSetInformationFile( // NOLINT(readability-identifier-naming): ntdll's own name
    HANDLE file, PIO_STATUS_BLOCK io_status, PVOID info, ULONG len, ULONG info_class);
NTSYSAPI NTSTATUS NTAPI NtQueryDirectoryFile( // NOLINT(readability-identifier-naming): ntdll's own name
    HANDLE file, HANDLE event, PVOID apc_routine, PVOID apc_context, PIO_STATUS_BLOCK io_status, PVOID info, ULONG len,
    ULONG info_class, BOOLEAN single_entry, PUNICODE_STRING pattern, BOOLEAN restart);

enum {
    OS_FILE_DIRECTORY_INFORMATION = 1,
    OS_FILE_RENAME_INFORMATION = 10,
    OS_DIRECTORY_NAME_OFFSET = 64, /* FILE_DIRECTORY_INFORMATION: attributes at 56, name length at 60, name */
    OS_CLEAR_DEPTH = 32,           /* subdirectory levels os_dir_clear empties */
};

// Self-relative "D:P(A;OICI;FA;;;OW)": only the owner, inherited by everything created inside, nothing from above.
alignas(8) static const uint8_t os_owner_only[48] = {
    1, 0, 0x04, 0x90, 0,    0,    0,    0,    0, 0, 0, 0, 0, 0, 0, 0, 20, 0, 0, 0, /* header: DACL at 20, protected */
    2, 0, 28,   0,    1,    0,    0,    0,                                         /* ACL: one ACE */
    0, 3, 20,   0,    0xFF, 0x01, 0x1F, 0x00,                                      /* allow, OI|CI, FILE_ALL_ACCESS */
    1, 1, 0,    0,    0,    0,    0,    3,    4, 0, 0, 0,                          /* S-1-3-4, OWNER RIGHTS */
};

// No FILE_SHARE_DELETE: nobody can rename or remove a held directory.
static const struct os_open_request os_dir_request = {
    .access = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    .share = FILE_SHARE_READ | FILE_SHARE_WRITE,
    .disposition = FILE_OPEN,
    .options = FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
    .follow_last = true,
};

/* Opens name inside dir as req asks; a link in the name is opened itself, never followed. listed admits every name
 * os_dir_next returns. */
static cn_status os_dir_name_open(const os_dir *dir, const char *name, bool listed, const struct os_open_request *req,
                                  HANDLE *out, DWORD *os_err)
{
    *out = nullptr;
    *os_err = 0;
    wchar_t wide[OS_NAME_CHARS + 1];
    size_t chars = 0;
    CN_TRY(os_name_convert(name, listed, wide, &chars));
    NTSTATUS opened = os_nt_open(dir->handle, wide, chars, req, out);
    return NT_SUCCESS(opened) ? CN_OK : os_nt_status(opened, os_err);
}

/* Opens name inside dir as req asks; an existing link is refused. */
static cn_status os_dir_entry_open(const os_dir *dir, const char *name, const struct os_open_request *req, HANDLE *out,
                                   DWORD *os_err)
{
    CN_TRY(os_dir_name_open(dir, name, false, req, out, os_err));
    if (req->disposition == FILE_CREATE) return CN_OK;
    FILE_ATTRIBUTE_TAG_INFO tag;
    os_count(OS_CALL_OTHER);
    bool queried = GetFileInformationByHandleEx(*out, FileAttributeTagInfo, &tag, sizeof(tag));
    if (queried && (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) return CN_OK;
    *os_err = queried ? ERROR_CANT_ACCESS_FILE : GetLastError();
    CloseHandle(*out);
    *out = nullptr;
    return os_open_status(*os_err);
}

/* Opens a directory, by path when parent is nullptr, else as a name inside parent, into a pool object taken before the
 * open, so a failed take creates nothing. */
static cn_status os_dir_slot_open(const os_dir *parent, const char *name, const struct os_open_request *req,
                                  os_dir **out, DWORD *os_err)
{
    *out = nullptr;
    *os_err = 0;
    os_dir *dir = os_pool_take(&os_state.dir_pool);
    if (dir == nullptr) return CN_ERR_OS_COMMIT;
    HANDLE handle = nullptr;
    cn_status status = parent == nullptr ? os_path_open(name, req, &handle, os_err)
                                         : os_dir_entry_open(parent, name, req, &handle, os_err);
    if (status != CN_OK) {
        os_pool_give(&os_state.dir_pool, dir);
        return status;
    }
    dir->handle = handle;
    *out = dir;
    return CN_OK;
}

cn_status os_dir_open(const char *utf8_dir, os_dir **out, struct base_error *error)
{
    DWORD os_err = 0;
    cn_status status = os_dir_slot_open(nullptr, utf8_dir, &os_dir_request, out, &os_err);
    return status == CN_OK ? CN_OK : os_error_set(error, status, os_err, utf8_dir);
}

cn_status os_dir_canonical(const os_dir *dir, char *out, uint32_t cap)
{
    return os_handle_canonical(dir->handle, out, cap);
}

/* Creates or opens a plain file inside dir for os_dir_create_file and os_dir_open_file. */
static cn_status os_dir_file_open(const os_dir *dir, const char *name, uint32_t flags, bool create, os_file **out,
                                  struct base_error *error)
{
    *out = nullptr;
    CN_ASSERT((flags & (OS_DIRECT | OS_TEMP)) == 0);
    os_file *file = os_pool_take(&os_state.file_pool);
    if (file == nullptr) return os_error_set(error, CN_ERR_OS_COMMIT, 0, name);
    struct os_open_request req = os_file_request(create ? flags | OS_CREATE_NEW : flags & ~(uint32_t)OS_CREATE_NEW);
    if (create) req.access |= DELETE; // os_dir_publish renames a created file through this handle
    HANDLE handle = nullptr;
    DWORD os_err = 0;
    cn_status status = os_dir_entry_open(dir, name, &req, &handle, &os_err);
    if (status != CN_OK) {
        os_pool_give(&os_state.file_pool, file);
        return os_error_set(error, status, os_err, name);
    }
    // Synchronous files never take the port, so adopting cannot fail here.
    status = os_file_adopt(file, handle, flags, false, out);
    CN_ASSERT(status == CN_OK);
    return CN_OK;
}

cn_status os_dir_create_file(const os_dir *dir, const char *name, uint32_t flags, os_file **out,
                             struct base_error *error)
{
    return os_dir_file_open(dir, name, flags, true, out, error);
}

cn_status os_dir_open_file(const os_dir *dir, const char *name, uint32_t flags, os_file **out, struct base_error *error)
{
    return os_dir_file_open(dir, name, flags, false, out, error);
}

cn_status os_dir_entry_identity(const os_dir *dir, const char *name, os_file_id *out)
{
    *out = (os_file_id){0};
    const struct os_open_request req = {
        .access = FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        .disposition = FILE_OPEN,
        .options = FILE_SYNCHRONOUS_IO_NONALERT,
    };
    HANDLE handle = nullptr;
    DWORD os_err = 0;
    CN_TRY(os_dir_name_open(dir, name, true, &req, &handle, &os_err));
    cn_status status = os_handle_identity(handle, out);
    CloseHandle(handle);
    return status;
}

/* Flushes the directory's metadata. The pinned handle has no write access, which a flush needs, so a second handle to
 * the same directory object takes it. */
static cn_status os_dir_flush(const os_dir *dir)
{
    const struct os_open_request req = {
        .access = FILE_ADD_FILE | SYNCHRONIZE,
        .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        .disposition = FILE_OPEN,
        .options = FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
    };
    HANDLE again = nullptr;
    NTSTATUS opened = os_nt_open(dir->handle, L"", 0, &req, &again);
    DWORD os_err = 0;
    if (!NT_SUCCESS(opened)) return os_nt_status(opened, &os_err);
    os_count(OS_CALL_SYNC);
    bool flushed = !os_fault(OS_FAULT_DIR_FLUSH) && FlushFileBuffers(again);
    cn_status status = flushed ? CN_OK : os_io_status(GetLastError());
    CloseHandle(again);
    return status;
}

static bool retry_sharing(cn_status status, DWORD attempt)
{
    if (attempt >= 9 || (status != CN_ERR_LOCKED && status != CN_ERR_FILE_ACCESS_DENIED)) return false;
    Sleep(25 * (attempt + 1));
    return true;
}

cn_status os_dir_publish(const os_dir *dir, os_file *staged, const char *final_name, bool *published)
{
    *published = false;
    alignas(FILE_RENAME_INFO) uint8_t buffer[sizeof(FILE_RENAME_INFO) + OS_NAME_CHARS * sizeof(wchar_t)] = {0};
    FILE_RENAME_INFO *rename = (FILE_RENAME_INFO *)buffer;
    size_t chars = 0;
    CN_TRY(os_name_convert(final_name, false, rename->FileName, &chars));
    rename->ReplaceIfExists = FALSE;
    rename->RootDirectory = dir->handle;
    rename->FileNameLength = (DWORD)(chars * sizeof(wchar_t));
    IO_STATUS_BLOCK io_status;
    for (DWORD attempt = 0;; attempt++) {
        os_count(OS_CALL_OTHER);
        NTSTATUS status =
            NtSetInformationFile(staged->handle, &io_status, buffer, sizeof(buffer), OS_FILE_RENAME_INFORMATION);
        if (NT_SUCCESS(status)) break;
        DWORD os_err = 0;
        cn_status error = os_nt_status(status, &os_err);
        if (!retry_sharing(error, attempt)) return error;
    }
    *published = true;
    return os_dir_flush(dir);
}

cn_status os_dir_create_dir(const os_dir *parent, const char *name, os_dir **out, struct base_error *error)
{
    struct os_open_request req = os_dir_request;
    req.disposition = FILE_CREATE;
    req.security = os_owner_only;
    DWORD os_err = 0;
    cn_status status = os_dir_slot_open(parent, name, &req, out, &os_err);
    return status == CN_OK ? CN_OK : os_error_set(error, status, os_err, name);
}

cn_status os_dir_open_dir(const os_dir *parent, const char *name, os_dir **out)
{
    DWORD os_err = 0;
    return os_dir_slot_open(parent, name, &os_dir_request, out, &os_err);
}

/* One directory entry as NtQueryDirectoryFile returns it; the name is not NUL-terminated. */
struct os_dir_entry {
    alignas(8) uint8_t bytes[OS_DIRECTORY_NAME_OFFSET + OS_NAME_CHARS * sizeof(wchar_t)];
    const wchar_t *name;
    int chars;
    uint32_t attributes;
};

/* Reads the next entry of handle other than "." and ".."; CN_EOF after the last. */
static cn_status os_dir_scan(HANDLE handle, bool restart, struct os_dir_entry *entry)
{
    for (;;) {
        IO_STATUS_BLOCK io_status;
        os_count(OS_CALL_OTHER);
        NTSTATUS status =
            NtQueryDirectoryFile(handle, nullptr, nullptr, nullptr, &io_status, entry->bytes, sizeof(entry->bytes),
                                 OS_FILE_DIRECTORY_INFORMATION, TRUE, nullptr, restart);
        restart = false;
        if (status == (NTSTATUS)0x80000006L || status == (NTSTATUS)0xC000000FL) return CN_EOF; // no more, no such
        DWORD os_err = 0;
        if (!NT_SUCCESS(status)) return os_nt_status(status, &os_err);
        base_cursor reader = {entry->bytes + 56, entry->bytes + sizeof(entry->bytes)};
        uint32_t name_bytes = 0;
        if (!base_rd_u32le(&reader, &entry->attributes) || !base_rd_u32le(&reader, &name_bytes) ||
            name_bytes > OS_NAME_CHARS * sizeof(wchar_t))
            return CN_ERR_IO;
        entry->name = (const wchar_t *)(entry->bytes + OS_DIRECTORY_NAME_OFFSET);
        entry->chars = (int)(name_bytes / sizeof(wchar_t));
        const wchar_t *wide = entry->name;
        bool dots = (entry->chars == 1 && wide[0] == L'.') || (entry->chars == 2 && wide[0] == L'.' && wide[1] == L'.');
        if (!dots) return CN_OK;
    }
}

cn_status os_dir_next(const os_dir *dir, bool restart, char *name, uint32_t cap, bool *is_dir)
{
    *is_dir = false;
    if (cap < OS_DIR_NAME_BYTES) return CN_ERR_ARGUMENT;
    name[0] = 0;
    struct os_dir_entry entry;
    for (;;) {
        CN_TRY(os_dir_scan(dir->handle, restart, &entry));
        restart = false;
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.name, entry.chars, name,
                                        (int)OS_DIR_NAME_BYTES - 1, nullptr, nullptr);
        if (bytes == 0) { // not valid UTF-16: no UTF-8 name reaches it, so it is skipped
            name[0] = 0;
            continue;
        }
        name[bytes] = 0;
        *is_dir = (entry.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        return CN_OK;
    }
}

static cn_status clear_once(const os_dir *dir)
{
    // A stack of open subdirectories: the deepest is emptied, then removed, and its parent scanned again.
    HANDLE open[OS_CLEAR_DEPTH + 1] = {dir->handle};
    uint32_t depth = 0;
    struct os_dir_entry entry;
    cn_status status = CN_OK;
    while (status == CN_OK) {
        status = os_dir_scan(open[depth], true, &entry);
        if (status == CN_EOF && depth == 0) return CN_OK;
        if (status == CN_EOF) {
            status = os_handle_dispose(open[depth]);
            CloseHandle(open[depth--]);
            continue;
        }
        if (status != CN_OK) break;
        bool descend = (entry.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                       (entry.attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
        if (descend && depth == OS_CLEAR_DEPTH) {
            status = CN_ERR_ARGUMENT;
            break;
        }
        const struct os_open_request req = {
            .access = DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE | (descend ? FILE_LIST_DIRECTORY : 0),
            .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            .disposition = FILE_OPEN,
            .options = FILE_SYNCHRONOUS_IO_NONALERT,
        };
        HANDLE child = nullptr;
        NTSTATUS opened = os_nt_open(open[depth], entry.name, (size_t)entry.chars, &req, &child);
        DWORD os_err = 0;
        if (!NT_SUCCESS(opened)) {
            status = os_nt_status(opened, &os_err);
            break;
        }
        if (descend) {
            open[++depth] = child;
            continue;
        }
        status = os_handle_dispose(child);
        CloseHandle(child);
    }
    while (depth > 0) CloseHandle(open[depth--]);
    return status;
}

cn_status os_dir_clear(const os_dir *dir)
{
    cn_status status;
    DWORD attempt = 0;
    do status = clear_once(dir);
    while (retry_sharing(status, attempt++));
    return status;
}

cn_status os_dir_remove(const os_dir *dir, const char *name)
{
    const struct os_open_request req = {
        .access = DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        .disposition = FILE_OPEN,
        .options = FILE_SYNCHRONOUS_IO_NONALERT,
    };
    HANDLE handle = nullptr;
    DWORD os_err = 0;
    cn_status status;
    DWORD attempt = 0;
    do {
        status = os_dir_name_open(dir, name, true, &req, &handle, &os_err);
        if (status == CN_OK) {
            status = os_handle_dispose(handle);
            CloseHandle(handle);
        }
    } while (retry_sharing(status, attempt++));
    return status;
}

cn_status os_handle_dispose(HANDLE handle)
{
    // POSIX semantics take the name away now, not when the last other handle closes.
    FILE_DISPOSITION_INFO_EX posix = {.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
                                               FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE};
    os_count(OS_CALL_OTHER);
    bool removed = SetFileInformationByHandle(handle, FileDispositionInfoEx, &posix, sizeof(posix));
    DWORD err = removed ? ERROR_SUCCESS : GetLastError();
    if (err == ERROR_INVALID_PARAMETER || err == ERROR_NOT_SUPPORTED) {
        // FAT and exFAT know only the classic disposition: a read-only file stays, and the name goes at the last close.
        FILE_DISPOSITION_INFO classic = {.DeleteFile = TRUE};
        os_count(OS_CALL_OTHER);
        removed = SetFileInformationByHandle(handle, FileDispositionInfo, &classic, sizeof(classic));
        err = removed ? ERROR_SUCCESS : GetLastError();
    }
    return removed ? CN_OK : os_open_status(err);
}

void os_dir_close(os_dir *dir)
{
    if (dir == nullptr) return;
    os_count(OS_CALL_OTHER);
    BOOL closed = CloseHandle(dir->handle);
    CN_ASSERT(closed);
    os_pool_give(&os_state.dir_pool, dir);
}
