/* The local walk: every path is opened one component at a time from a local anchor, with links substituted. */
#include "os_drive.h"
#include "os_internal.h"

enum { OS_LINKS_MAX = 40, OS_ROOT_CHARS = 64, OS_NT_PREFIX = 4, OS_FS_DEVICE_INFORMATION = 4 };

// ntdll volume query (winternl.h doesn't declare it).
NTSYSAPI NTSTATUS NTAPI NtQueryVolumeInformationFile( // NOLINT(readability-identifier-naming): ntdll's own name
    HANDLE file, PIO_STATUS_BLOCK io_status, PVOID info, ULONG len, ULONG info_class);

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

bool os_path_sep(char c)
{
    return os_is_sep((wchar_t)c);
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

/* True when the opened volume root is a local device with a local file system. The drive type was checked by name
 * before the open. This asks the volume itself, so a mount point cannot reach a redirector. */
static bool os_local_volume(HANDLE root)
{
    struct {
        ULONG device_type;
        ULONG characteristics;
    } device = {0};
    enum : ULONG { OS_REMOTE_DEVICE = 0x10, OS_DEVICE_NETWORK_FILE_SYSTEM = 0x14 };
    IO_STATUS_BLOCK io_status;
    os_count(OS_CALL_OTHER);
    NTSTATUS queried =
        NtQueryVolumeInformationFile(root, &io_status, &device, sizeof(device), OS_FS_DEVICE_INFORMATION);
    if (os_fault(OS_FAULT_REMOTE)) device.characteristics |= OS_REMOTE_DEVICE;
    if (!NT_SUCCESS(queried) || (device.characteristics & OS_REMOTE_DEVICE) != 0 ||
        device.device_type == OS_DEVICE_NETWORK_FILE_SYSTEM)
        return false;
    static const wchar_t *const local[] = {L"NTFS", L"ReFS", L"FAT", L"FAT32", L"exFAT", L"UDF", L"CDFS"};
    wchar_t name[MAX_PATH + 1];
    os_count(OS_CALL_OTHER);
    if (!GetVolumeInformationByHandleW(root, nullptr, 0, nullptr, nullptr, nullptr, name, MAX_PATH + 1)) return false;
    for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++)
        if (wcscmp(name, local[i]) == 0) return true;
    return false;
}

/* Opens the anchor of path after checking that its drive and volume are local. */
static cn_status os_open_anchor(const wchar_t *path, size_t anchor, HANDLE *out, DWORD *os_err)
{
    wchar_t root[OS_ROOT_CHARS];
    if (OS_NT_PREFIX + anchor + 1 > OS_ROOT_CHARS) return CN_ERR_NOT_LOCAL;
    wmemcpy(root, path, anchor);
    root[anchor] = 0;
    os_count(OS_CALL_OTHER);
    if (!os_local_drive(GetDriveTypeW(root))) return CN_ERR_NOT_LOCAL;
    // The NT name of "C:\" is "\??\C:\"; a volume path "\\?\Volume{...}\" becomes "\??\Volume{...}\".
    wchar_t nt_name[OS_ROOT_CHARS];
    size_t skip = path[0] == L'\\' ? OS_NT_PREFIX : 0;
    wmemcpy(nt_name, L"\\??\\", OS_NT_PREFIX);
    wmemcpy(nt_name + OS_NT_PREFIX, path + skip, anchor - skip);
    const struct os_open_request req = {
        .access = FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        .disposition = FILE_OPEN,
        .options = FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
    };
    NTSTATUS status = os_nt_open(nullptr, nt_name, OS_NT_PREFIX + anchor - skip, &req, out);
    if (!NT_SUCCESS(status)) return os_nt_status(status, os_err);
    if (!os_local_volume(*out)) {
        CloseHandle(*out);
        *out = nullptr;
        return CN_ERR_NOT_LOCAL;
    }
    return CN_OK;
}

/* Reads the link at handle into slot->link, and sets its length and whether it is relative to the link's parent. A
 * reparse tag other than a symbolic link or a mount point is not local. */
static cn_status os_read_link(HANDLE handle, struct os_path_slot *slot, size_t *chars, bool *relative)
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
    if (os_fault(OS_FAULT_ODD_LINK) && got < OS_REPARSE_BYTES) {
        // Shifts the names by one byte, where reparse data with unaligned offsets may place them.
        memmove(slot->reparse + (names.p - slot->reparse) + 1, names.p, (size_t)(names.end - names.p));
        names = (base_cursor){names.p, names.end + 1};
        name_offset++;
    }
    if (name_len % 2 != 0 || !base_rd_bytes(&names, name_offset, &name) || !base_rd_bytes(&names, name_len, &name))
        return CN_ERR_NOT_LOCAL;
    // The offsets come from the file system unchecked, so the name may be at an odd address.
    memcpy(slot->link, name, name_len);
    *chars = name_len / 2u;
    *relative = tag == IO_REPARSE_TAG_SYMLINK && (flags & 1u) != 0; // SYMLINK_FLAG_RELATIVE
    return CN_OK;
}

/* Rewrites the path in from, into rewritten, as the link target followed by the rest after component_end. An absolute
 * target must be a local drive or volume name, and *volume says whether the result starts with a volume name. A
 * relative target replaces the component. One that starts with a separator starts at the root of the link's volume,
 * which is the anchor of from, as Windows resolves it. */
static cn_status os_substitute(const wchar_t *from, size_t anchor, size_t component_start, size_t component_end,
                               const wchar_t *target, size_t chars, bool relative, wchar_t *rewritten, bool *volume)
{
    size_t used = 0;
    if (relative) {
        used = chars > 0 && os_is_sep(target[0]) ? anchor - 1 : component_start;
        wmemcpy(rewritten, from, used);
    } else {
        if (chars < OS_NT_PREFIX || wcsncmp(target, L"\\??\\", OS_NT_PREFIX) != 0) return CN_ERR_NOT_LOCAL;
        target += OS_NT_PREFIX;
        chars -= OS_NT_PREFIX;
        *volume = false;
        if (chars >= 7 && wcsncmp(target, L"Volume{", 7) == 0) {
            wmemcpy(rewritten, L"\\\\?\\", OS_NT_PREFIX);
            used = OS_NT_PREFIX;
            *volume = true;
        } else if (chars < 3 || target[1] != L':' || target[2] != L'\\') {
            return CN_ERR_NOT_LOCAL; // UNC and device targets
        }
    }
    // The rest starts with its own separator. Without a rest, one trailing separator stays, so a link to "D:\" never
    // becomes "D:", the current directory of drive D.
    size_t rest = wcslen(from + component_end);
    size_t kept = chars;
    while (kept > 0 && os_is_sep(target[kept - 1])) kept--;
    if (rest == 0 && kept < chars) kept++;
    if (used + kept + rest + 1 > OS_PATH_CHARS) return CN_ERR_ARGUMENT;
    wmemcpy(rewritten + used, target, kept);
    wmemcpy(rewritten + used + kept, from + component_end, rest + 1);
    return CN_OK;
}

/* Every component except the last is opened only to pass through it. */
static const struct os_open_request os_traverse = {
    .access = FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    .disposition = FILE_OPEN,
    .options = FILE_SYNCHRONOUS_IO_NONALERT,
};

/* The last component is first probed without access or sharing demands, so the attributes, ACL and holders of a link
 * itself never decide an open that goes through it. */
static const struct os_open_request os_probe = {
    .access = FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    .share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    .disposition = FILE_OPEN,
    .options = FILE_SYNCHRONOUS_IO_NONALERT,
};

enum : NTSTATUS { OS_STATUS_NAME_NOT_FOUND = (NTSTATUS)0xC0000034L };

static cn_status os_is_link(HANDLE handle, bool *link, DWORD *os_err)
{
    FILE_ATTRIBUTE_TAG_INFO tag;
    os_count(OS_CALL_OTHER);
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag))) {
        *os_err = GetLastError();
        return os_open_status(*os_err);
    }
    *link = (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    return CN_OK;
}

/* Opens the last component with the caller's request, once the probe found no link there. *swapped is set, and nothing
 * is opened, when a link has replaced the name since the probe. */
static cn_status os_open_last(HANDLE parent, const wchar_t *name, size_t chars, const struct os_open_request *req,
                              HANDLE *out, bool *swapped, DWORD *os_err)
{
    *swapped = false;
    NTSTATUS status = os_nt_open(parent, name, chars, req, out);
    if (!NT_SUCCESS(status)) {
        *out = nullptr;
        return os_nt_status(status, os_err);
    }
    if (req->disposition == FILE_CREATE) return CN_OK;
    cn_status tagged = os_is_link(*out, swapped, os_err);
    if (tagged == CN_OK && !*swapped) return CN_OK;
    CloseHandle(*out);
    *out = nullptr;
    return tagged;
}

static cn_status os_walk(struct os_path_slot *slot, const struct os_open_request *req, HANDLE *out, DWORD *os_err)
{
    uint32_t current = 0;
    bool volume = false;
    for (uint32_t links = 0; links <= OS_LINKS_MAX; links++) {
        const wchar_t *given = slot->path[current];
        wchar_t *full = slot->path[current ^ 1u];
        os_count(OS_CALL_OTHER);
        DWORD length = GetFullPathNameW(given, OS_PATH_CHARS, full, nullptr);
        if (length == 0 || length >= OS_PATH_CHARS) return CN_ERR_ARGUMENT;
        current ^= 1u;
        size_t anchor = os_anchor_length(full, volume);
        if (anchor == 0) return CN_ERR_NOT_LOCAL;
        // A colon after the anchor names an alternate data stream, which shares the identity of the file but not its
        // lock.
        if (wcschr(full + anchor, L':') != nullptr) return CN_ERR_ARGUMENT;
        HANDLE parent = nullptr;
        CN_TRY(os_open_anchor(full, anchor, &parent, os_err));
        size_t start = anchor;
        for (;;) {
            size_t end = start;
            while (full[end] != 0 && !os_is_sep(full[end])) end++;
            bool last = full[end] == 0 || full[end + 1] == 0;
            const wchar_t *name = full + start;
            HANDLE opened = nullptr;
            NTSTATUS status = os_nt_open(parent, name, end - start, last ? &os_probe : &os_traverse, &opened);
            bool create = last && req->disposition == FILE_CREATE;
            bool swapped = false;
            if (create && status == OS_STATUS_NAME_NOT_FOUND) {
                cn_status created = os_open_last(parent, name, end - start, req, out, &swapped, os_err);
                CloseHandle(parent);
                return created;
            }
            if (!NT_SUCCESS(status)) {
                CloseHandle(parent);
                return os_nt_status(status, os_err);
            }
            bool link = false;
            cn_status tagged = os_is_link(opened, &link, os_err);
            if (last && link && os_fault(OS_FAULT_LINK_SWAP)) link = false;
            if (tagged != CN_OK || create || (last && !link)) {
                // A create never overwrites an existing name, not even a link.
                CloseHandle(opened);
                if (tagged == CN_OK && create) *os_err = ERROR_FILE_EXISTS;
                cn_status final = tagged != CN_OK ? tagged
                                  : create        ? CN_ERR_FILE_EXISTS
                                                  : os_open_last(parent, name, end - start, req, out, &swapped, os_err);
                CloseHandle(parent);
                if (!swapped) return final;
                // The swap gets the same answer as the probe: it is refused when links are not followed, and otherwise
                // followed by walking again.
                if (!req->follow_last) return CN_ERR_FILE_ACCESS_DENIED;
                break;
            }
            CloseHandle(parent);
            if (!link) {
                parent = opened;
                start = end + 1;
                continue;
            }
            // OS_NO_FOLLOW refuses any reparse point here, even one with a tag that the walk would refuse to follow.
            if (last && !req->follow_last) {
                CloseHandle(opened);
                return CN_ERR_FILE_ACCESS_DENIED;
            }
            size_t chars = 0;
            bool relative = false;
            cn_status read = os_read_link(opened, slot, &chars, &relative);
            CloseHandle(opened);
            CN_TRY(read);
            CN_TRY(os_substitute(full, anchor, start, end, slot->link, chars, relative, slot->path[current ^ 1u],
                                 &volume));
            current ^= 1u;
            break;
        }
    }
    return CN_ERR_ARGUMENT;
}

cn_status os_temp_root(char *out, uint32_t cap)
{
    struct os_path_slot *slot = os_path_slot_take();
    wchar_t *wide = slot->path[0];
    DWORD n = GetTempPathW(OS_PATH_CHARS, wide);
    bool ok = n && n < OS_PATH_CHARS &&
              WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, out, (int)cap, nullptr, nullptr);
    os_path_slot_give(slot);
    return ok ? CN_OK : CN_ERR_IO;
}

cn_status os_path_open(const char *utf8_path, const struct os_open_request *req, HANDLE *out, DWORD *os_err)
{
    *out = nullptr;
    *os_err = 0;
    struct os_path_slot *slot = os_path_slot_take();
    cn_status status = CN_ERR_ARGUMENT;
    int chars =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, os_drive_path(utf8_path), -1, slot->path[0], OS_PATH_CHARS);
    if (chars > 1 && !(os_is_sep(slot->path[0][0]) && os_is_sep(slot->path[0][1]))) {
        // A drive with no medium would otherwise raise the "No disk" box inside the host. The mode is per thread.
        DWORD old_mode = 0;
        bool set = SetThreadErrorMode(SEM_FAILCRITICALERRORS, &old_mode);
        status = os_walk(slot, req, out, os_err);
        if (set) SetThreadErrorMode(old_mode, nullptr);
    } else if (chars > 1) {
        status = CN_ERR_NOT_LOCAL;
    }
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
    if (os_fault(OS_FAULT_LONG_NAME)) chars = OS_PATH_CHARS;
    if (chars >= OS_PATH_CHARS) status = CN_ERR_ARGUMENT; // the required size: longer than any path the engine takes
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

cn_status os_handle_under(HANDLE handle, const char *dir, uint32_t len, bool *under)
{
    *under = false;
    if (len == 0 || len >= OS_PATH_CHARS) return CN_ERR_ARGUMENT;
    struct os_path_slot *slot = os_path_slot_take();
    wchar_t *path = slot->path[0], *prefix = slot->path[1];
    cn_status status = CN_OK;
    int prefix_chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, (int)len, prefix, OS_PATH_CHARS);
    os_count(OS_CALL_OTHER);
    DWORD chars = GetFinalPathNameByHandleW(handle, path, OS_PATH_CHARS, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (prefix_chars <= 0)
        status = CN_ERR_ARGUMENT;
    else if (chars == 0 || chars >= OS_PATH_CHARS)
        status = CN_ERR_IO;
    if (status == CN_OK) {
        // The final path drops the "\\\\?\\" prefix as os_handle_canonical does, and whole components are then
        // compared.
        size_t skip = chars > 6 && wcsncmp(path, L"\\\\?\\", 4) == 0 && path[5] == L':' ? 4 : 0;
        size_t rest = chars - skip, n = (size_t)prefix_chars;
        *under =
            rest > n && wmemcmp(path + skip, prefix, n) == 0 && (prefix[n - 1] == L'\\' || path[skip + n] == L'\\');
    }
    os_path_slot_give(slot);
    return status;
}

/* True for a DOS device name, which Win32 paths map to a device in any directory, case or extension. The list is that
 * of Go's filepath.IsLocal, plus COM0 and LPT0. */
static bool os_name_is_device(const wchar_t *wide)
{
    int base = (int)wcscspn(wide, L".");
    while (base > 0 && wide[base - 1] == L' ') base--;
    static const wchar_t *const devices[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        if (CompareStringOrdinal(wide, base, devices[i], -1, TRUE) == CSTR_EQUAL) return true;
    if (base != 4) return false;
    bool port = CompareStringOrdinal(wide, 3, L"COM", 3, TRUE) == CSTR_EQUAL ||
                CompareStringOrdinal(wide, 3, L"LPT", 3, TRUE) == CSTR_EQUAL;
    return port && ((wide[3] >= L'0' && wide[3] <= L'9') || wcschr(L"¹²³", wide[3]) != nullptr);
}

cn_status os_name_convert(const char *name, bool listed, wchar_t *wide, size_t *chars)
{
    *chars = 0;
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide, OS_NAME_CHARS + 1);
    if (got <= 1) return CN_ERR_ARGUMENT;
    size_t length = (size_t)got - 1;
    if (wcspbrk(wide, L"\\/:") != nullptr || wcscmp(wide, L".") == 0 || wcscmp(wide, L"..") == 0)
        return CN_ERR_ARGUMENT;
    // Win32 path parsing strips a trailing dot or space ("x.", "...") and maps device names, so no path reaches these
    // names.
    if (!listed && (wide[length - 1] == L'.' || wide[length - 1] == L' ' || os_name_is_device(wide)))
        return CN_ERR_ARGUMENT;
    *chars = length;
    return CN_OK;
}
