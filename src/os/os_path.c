/* The local walk: every path is opened one component at a time from a local anchor, links substituted. */
#include "os_internal.h"

enum { OS_LINKS_MAX = 40, OS_ROOT_CHARS = 64 };

NTSTATUS os_nt_open(HANDLE root, const wchar_t *name, size_t chars, const struct os_open_request *req, HANDLE *out)
{
    UNICODE_STRING text = {
        .Length = (USHORT)(chars * sizeof(wchar_t)),
        .MaximumLength = (USHORT)(chars * sizeof(wchar_t)),
        .Buffer = (PWSTR)name,
    };
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &text, OBJ_CASE_INSENSITIVE, root, (PVOID)req->security);
    IO_STATUS_BLOCK io_status;
    os_count(OS_CALL_OTHER);
    return NtCreateFile(out, req->access, &attributes, &io_status, nullptr, req->attributes, req->share,
                        req->disposition, req->options | FILE_OPEN_REPARSE_POINT, nullptr, 0);
}

static bool os_is_sep(wchar_t character)
{
    return character == L'\\' || character == L'/';
}

/* Length of the anchor ("C:\" or, after a mount-point substitution, "\\?\Volume{...}\"), 0 if refused. */
static size_t os_anchor_length(const wchar_t *path, bool volume_allowed)
{
    static const wchar_t volume[] = L"\\\\?\\Volume{";
    size_t prefix = sizeof(volume) / sizeof(wchar_t) - 1;
    if (volume_allowed && wcsncmp(path, volume, prefix) == 0) {
        const wchar_t *close = wcschr(path + prefix, L'}');
        if (close == nullptr || close[1] != L'\\') return 0;
        return (size_t)(close - path) + 2;
    }
    bool letter = (path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z');
    return letter && path[1] == L':' && path[2] == L'\\' ? 3 : 0;
}

static bool os_local_file_system(HANDLE root)
{
    static const wchar_t *const local[] = {L"NTFS", L"ReFS", L"FAT", L"FAT32", L"exFAT"};
    wchar_t name[MAX_PATH + 1];
    os_count(OS_CALL_OTHER);
    if (!GetVolumeInformationByHandleW(root, nullptr, 0, nullptr, nullptr, nullptr, name, MAX_PATH + 1)) return false;
    for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++)
        if (wcscmp(name, local[i]) == 0) return true;
    return false;
}

/* Opens the anchor of path after checking that its drive is fixed and its file system local. */
static cn_status os_open_anchor(const wchar_t *path, size_t anchor, HANDLE *out, DWORD *os_err)
{
    wchar_t root[OS_ROOT_CHARS];
    if (anchor + 5 > OS_ROOT_CHARS) return CN_ERR_NOT_LOCAL;
    wmemcpy(root, path, anchor);
    root[anchor] = 0;
    os_count(OS_CALL_OTHER);
    if (GetDriveTypeW(root) != DRIVE_FIXED) return CN_ERR_NOT_LOCAL;
    // The NT name of "C:\" is "\??\C:\"; a volume path "\\?\Volume{...}\" becomes "\??\Volume{...}\".
    wchar_t nt_name[OS_ROOT_CHARS];
    size_t skip = path[0] == L'\\' ? 4 : 0;
    wmemcpy(nt_name, L"\\??\\", 4);
    wmemcpy(nt_name + 4, path + skip, anchor - skip);
    const struct os_open_request req = {
        .access = FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        .disposition = FILE_OPEN,
        .options = FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
    };
    NTSTATUS status = os_nt_open(nullptr, nt_name, 4 + anchor - skip, &req, out);
    if (!NT_SUCCESS(status)) return os_nt_status(status, os_err);
    if (!os_local_file_system(*out)) {
        CloseHandle(*out);
        *out = nullptr;
        return CN_ERR_NOT_LOCAL;
    }
    return CN_OK;
}

/* Reads the link at handle; sets the target (not NUL-terminated) and whether it is relative to the link's parent.
 * Any other reparse tag than a symbolic link or a mount point is not local. */
static cn_status os_read_link(HANDLE handle, struct os_path_slot *slot, const wchar_t **target, size_t *chars,
                              bool *relative)
{
    DWORD got = 0;
    os_count(OS_CALL_OTHER);
    if (!DeviceIoControl(handle, FSCTL_GET_REPARSE_POINT, nullptr, 0, slot->reparse, OS_REPARSE_BYTES, &got, nullptr))
        return CN_ERR_NOT_LOCAL;
    base_cursor reader = {slot->reparse, slot->reparse + got};
    uint32_t tag = 0, flags = 0;
    uint16_t data_len = 0, reserved = 0, name_offset = 0, name_len = 0, print_offset = 0, print_len = 0;
    if (!base_rd_u32le(&reader, &tag) || !base_rd_u16le(&reader, &data_len) || !base_rd_u16le(&reader, &reserved) ||
        !base_rd_u16le(&reader, &name_offset) || !base_rd_u16le(&reader, &name_len) ||
        !base_rd_u16le(&reader, &print_offset) || !base_rd_u16le(&reader, &print_len))
        return CN_ERR_NOT_LOCAL;
    if (tag == IO_REPARSE_TAG_SYMLINK && !base_rd_u32le(&reader, &flags)) return CN_ERR_NOT_LOCAL;
    if (tag != IO_REPARSE_TAG_SYMLINK && tag != IO_REPARSE_TAG_MOUNT_POINT) return CN_ERR_NOT_LOCAL;
    const uint8_t *name = nullptr;
    base_cursor names = {reader.p, reader.end};
    if (name_len % 2 != 0 || !base_rd_bytes(&names, name_offset, &name) || !base_rd_bytes(&names, name_len, &name))
        return CN_ERR_NOT_LOCAL;
    *target = (const wchar_t *)name;
    *chars = name_len / 2u;
    *relative = tag == IO_REPARSE_TAG_SYMLINK && (flags & 1u) != 0; // SYMLINK_FLAG_RELATIVE
    return CN_OK;
}

/* Rewrites the path in from[0..] as the link target followed by the rest after component_end, into rewritten. An
 * absolute target must be a local drive or volume name; *volume says whether the result starts with a volume name, and
 * a relative target keeps the anchor of from. */
static cn_status os_substitute(const wchar_t *from, size_t component_start, size_t component_end, const wchar_t *target,
                               size_t chars, bool relative, wchar_t *rewritten, bool *volume)
{
    size_t used = 0;
    if (relative) {
        wmemcpy(rewritten, from, component_start);
        used = component_start;
    } else {
        if (chars < 4 || wcsncmp(target, L"\\??\\", 4) != 0) return CN_ERR_NOT_LOCAL;
        target += 4;
        chars -= 4;
        *volume = false;
        if (chars >= 7 && wcsncmp(target, L"Volume{", 7) == 0) {
            wmemcpy(rewritten, L"\\\\?\\", 4);
            used = 4;
            *volume = true;
        } else if (chars < 3 || target[1] != L':' || target[2] != L'\\') {
            return CN_ERR_NOT_LOCAL; // UNC and device targets
        }
    }
    while (chars > 0 && os_is_sep(target[chars - 1])) chars--;
    size_t rest = wcslen(from + component_end);
    if (used + chars + rest + 1 > OS_PATH_CHARS) return CN_ERR_ARGUMENT;
    wmemcpy(rewritten + used, target, chars);
    wmemcpy(rewritten + used + chars, from + component_end, rest + 1);
    return CN_OK;
}

static cn_status os_walk(struct os_path_slot *slot, const struct os_open_request *req, HANDLE *out, DWORD *os_err)
{
    uint32_t current = 0;
    bool volume = false;
    for (uint32_t links = 0; links <= OS_LINKS_MAX; links++) {
        wchar_t *raw = slot->path[current];
        wchar_t *path = slot->path[current ^ 1u];
        os_count(OS_CALL_OTHER);
        DWORD length = GetFullPathNameW(raw, OS_PATH_CHARS, path, nullptr);
        if (length == 0 || length >= OS_PATH_CHARS) return CN_ERR_ARGUMENT;
        current ^= 1u;
        size_t anchor = os_anchor_length(path, volume);
        if (anchor == 0) return CN_ERR_NOT_LOCAL;
        HANDLE parent = nullptr;
        CN_TRY(os_open_anchor(path, anchor, &parent, os_err));
        size_t start = anchor;
        bool substituted = false;
        while (!substituted) {
            size_t end = start;
            while (path[end] != 0 && !os_is_sep(path[end])) end++;
            bool last = path[end] == 0 || path[end + 1] == 0;
            static const struct os_open_request step = {
                .access = FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                .disposition = FILE_OPEN,
                .options = FILE_SYNCHRONOUS_IO_NONALERT,
            };
            HANDLE opened = nullptr;
            NTSTATUS status = os_nt_open(parent, path + start, end - start, last ? req : &step, &opened);
            CloseHandle(parent);
            if (!NT_SUCCESS(status)) return os_nt_status(status, os_err);
            FILE_ATTRIBUTE_TAG_INFO tag;
            os_count(OS_CALL_OTHER);
            if (!GetFileInformationByHandleEx(opened, FileAttributeTagInfo, &tag, sizeof(tag))) {
                *os_err = GetLastError();
                CloseHandle(opened);
                return os_open_status(*os_err);
            }
            bool link = (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (!link && last) {
                *out = opened;
                return CN_OK;
            }
            if (!link) {
                parent = opened;
                start = end + 1;
                continue;
            }
            const wchar_t *target = nullptr;
            size_t chars = 0;
            bool relative = false;
            cn_status read = os_read_link(opened, slot, &target, &chars, &relative);
            CloseHandle(opened);
            CN_TRY(read);
            if (last && !req->follow_last) return CN_ERR_FILE_ACCESS_DENIED;
            CN_TRY(os_substitute(path, start, end, target, chars, relative, slot->path[current ^ 1u], &volume));
            current ^= 1u;
            substituted = true;
        }
    }
    return CN_ERR_ARGUMENT;
}

cn_status os_path_open(const char *utf8_path, const struct os_open_request *req, HANDLE *out, DWORD *os_err)
{
    *out = nullptr;
    *os_err = 0;
    struct os_path_slot *slot = os_path_slot_take();
    cn_status status = CN_ERR_ARGUMENT;
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path, -1, slot->path[0], OS_PATH_CHARS);
    // UNC (\\server\share) and device (\\?\, \\.\) paths are refused before anything is opened.
    if (chars > 1 && !(os_is_sep(slot->path[0][0]) && os_is_sep(slot->path[0][1])))
        status = os_walk(slot, req, out, os_err);
    else if (chars > 1)
        status = CN_ERR_NOT_LOCAL;
    os_path_slot_give(slot);
    return status;
}

cn_status os_path_identity(const char *utf8_path, os_file_id *out)
{
    *out = (os_file_id){0};
    const struct os_open_request req = {
        .access = FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        .disposition = FILE_OPEN,
        .options = FILE_SYNCHRONOUS_IO_NONALERT,
        .follow_last = true,
    };
    HANDLE handle = nullptr;
    DWORD os_err = 0;
    CN_TRY(os_path_open(utf8_path, &req, &handle, &os_err));
    cn_status status = os_handle_identity(handle, out);
    CloseHandle(handle);
    return status;
}

cn_status os_handle_identity(HANDLE handle, os_file_id *out)
{
    *out = (os_file_id){0};
    FILE_ID_INFO info;
    os_count(OS_CALL_OTHER);
    if (!GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof(info))) return os_io_status(GetLastError());
    static_assert(sizeof(info.VolumeSerialNumber) + sizeof(info.FileId) == sizeof(out->bytes));
    memcpy(out->bytes, &info.VolumeSerialNumber, sizeof(info.VolumeSerialNumber));
    memcpy(out->bytes + sizeof(info.VolumeSerialNumber), &info.FileId, sizeof(info.FileId));
    return CN_OK;
}

cn_status os_handle_canonical(HANDLE handle, char *out, uint32_t cap)
{
    if (cap == 0) return CN_ERR_ARGUMENT;
    out[0] = 0;
    struct os_path_slot *slot = os_path_slot_take();
    wchar_t *wide = slot->path[0];
    cn_status status = CN_ERR_IO;
    os_count(OS_CALL_OTHER);
    DWORD chars = GetFinalPathNameByHandleW(handle, wide, OS_PATH_CHARS, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (chars > 0 && chars < OS_PATH_CHARS) {
        // "\\?\C:\x" is shown as "C:\x"; a path without a drive letter keeps its prefix.
        size_t skip = chars > 6 && wcsncmp(wide, L"\\\\?\\", 4) == 0 && wide[5] == L':' ? 4 : 0;
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide + skip, -1, out,
                                        (int)(cap < INT32_MAX ? cap : INT32_MAX), nullptr, nullptr);
        status = bytes > 0 ? CN_OK : CN_ERR_ARGUMENT;
        if (bytes == 0) out[0] = 0;
    }
    os_path_slot_give(slot);
    return status;
}

cn_status os_name_convert(const char *name, wchar_t *wide, size_t *chars)
{
    *chars = 0;
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide, OS_NAME_CHARS + 1);
    if (got <= 1) return CN_ERR_ARGUMENT;
    size_t length = (size_t)got - 1;
    if (wcspbrk(wide, L"\\/:") != nullptr || wcscmp(wide, L".") == 0 || wcscmp(wide, L"..") == 0)
        return CN_ERR_ARGUMENT;
    *chars = length;
    return CN_OK;
}
