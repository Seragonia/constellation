/* The local walk: every path is opened one component at a time from the root, links substituted, mounts checked. */
#include "os_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#ifdef __APPLE__
#include <sys/mount.h>
#include <sys/param.h>
#endif

enum { OS_LINKS_MAX = 40 };

#ifdef AT_NO_AUTOMOUNT
enum { OS_PROBE = AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT }; /* a probe never mounts anything on demand */
#else
enum { OS_PROBE = AT_SYMLINK_NOFOLLOW };
#endif

#ifdef O_PATH
enum { OS_TRAVERSE = O_PATH | O_DIRECTORY }; /* passes through a directory with search permission alone */
#elif defined(O_SEARCH)
enum { OS_TRAVERSE = O_SEARCH | O_DIRECTORY };
#else
enum { OS_TRAVERSE = O_RDONLY | O_DIRECTORY };
#endif

/* Writes the absolute form of path into out[OS_PATH_BYTES]: "." and empty components dropped, ".." taking the previous
 * component away in the text, before any link is read, as GetFullPathNameW does on Windows. */
static cn_status os_normalize(const char *prefix, size_t prefix_len, const char *path, size_t path_len, char *out)
{
    size_t used = 0;
    out[used++] = '/';
    for (uint32_t part = 0; part < 2; part++) {
        const char *at = part == 0 ? prefix : path;
        const char *end = part == 0 ? prefix + prefix_len : path + path_len;
        while (at < end) {
            const char *stop = at;
            while (stop < end && *stop != '/') stop++;
            size_t len = (size_t)(stop - at);
            if (len == 2 && at[0] == '.' && at[1] == '.') {
                while (used > 1 && out[used - 1] != '/') used--;
                if (used > 1) used--;
            } else if (len > 0 && !(len == 1 && at[0] == '.')) {
                if (used + (used > 1) + len + 1 > OS_PATH_BYTES) return CN_ERR_ARGUMENT;
                if (used > 1) out[used++] = '/';
                memcpy(out + used, at, len);
                used += len;
            }
            at = stop + (stop < end);
        }
    }
    out[used] = 0;
    return CN_OK;
}

/* Whether type is a file system of a local disk. */
static bool os_type_local(const char *type)
{
    static const char *const local[] = {
#ifdef __APPLE__
        "apfs",
        "hfs",
        "msdos",
        "exfat",
#else
        "ext2", "ext3", "ext4", "xfs", "btrfs", "zfs", "f2fs", "tmpfs", "overlay",
#endif
    };
    for (size_t i = 0; i < sizeof local / sizeof local[0]; i++)
        if (strcmp(type, local[i]) == 0) return true;
    return false;
}

#ifdef __APPLE__
/* Whether the volume that holds fd is remote. The name says nothing: volumes compare names without case or Unicode
 * form, so a mount point has many spellings. */
static bool os_fd_remote(int fd)
{
    struct statfs fs;
    os_count(OS_CALL_OTHER);
    return fstatfs(fd, &fs) != 0 || (fs.f_flags & MNT_LOCAL) == 0 || !os_type_local(fs.f_fstypename);
}
#else
/* Records the mount point mount of the given type if it is a whole-component prefix of path. A later mount on the
 * same point hides the earlier one, so table order is kept. */
static void os_mount_note(struct os_path_slot *slot, const char *path, const char *mount, size_t len, const char *type)
{
    bool prefix = len == 1 ? mount[0] == '/' : strncmp(path, mount, len) == 0 && (path[len] == '/' || path[len] == 0);
    if (!prefix || slot->mount_count == OS_MOUNTS) return;
    slot->mounts[slot->mount_count++] = (struct os_mount){.len = (uint32_t)len, .local = os_type_local(type)};
}

/* Decodes the octal escapes (\040 for a space) of a mountinfo field in place; returns its length. */
static size_t os_mount_unescape(char *field)
{
    size_t out = 0;
    for (size_t at = 0; field[at] != 0; at++) {
        if (field[at] == '\\' && field[at + 1] >= '0' && field[at + 1] <= '3' && field[at + 2] >= '0' &&
            field[at + 2] <= '7' && field[at + 3] >= '0' && field[at + 3] <= '7') {
            field[out++] = (char)((field[at + 1] - '0') * 64 + (field[at + 2] - '0') * 8 + (field[at + 3] - '0'));
            at += 3;
        } else {
            field[out++] = field[at];
        }
    }
    field[out] = 0;
    return out;
}

/* One line of /proc/self/mountinfo: "id parent major:minor root mount options [optional...] - type source ...". */
static void os_mount_line(struct os_path_slot *slot, const char *path, char *line)
{
    char *fields[5] = {0};
    char *at = line;
    for (uint32_t i = 0; i < 5; i++) {
        while (*at == ' ') at++;
        fields[i] = at;
        while (*at != ' ' && *at != 0) at++;
        if (*at == 0) return;
        *at++ = 0;
    }
    char *dash = strstr(at, " - ");
    if (dash == nullptr && strncmp(at, "- ", 2) == 0) dash = at - 1;
    if (dash == nullptr) return;
    char *type = dash + 3;
    char *type_end = type;
    while (*type_end != ' ' && *type_end != 0) type_end++;
    *type_end = 0;
    size_t len = os_mount_unescape(fields[4]);
    os_mount_note(slot, path, fields[4], len, type);
}

/* Reads the mount table a piece at a time into slot->table, a line at a time into slot->link; a line longer than that
 * keeps its start, which holds the mount point and the type. */
static cn_status os_mounts_load(struct os_path_slot *slot, const char *path)
{
    slot->mount_count = 0;
    os_count(OS_CALL_OTHER);
    int fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return CN_ERR_NOT_LOCAL;
    size_t line = 0;
    cn_status status = CN_OK;
    for (;;) {
        ssize_t got = read(fd, slot->table, sizeof slot->table);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) status = CN_ERR_NOT_LOCAL;
        if (got <= 0) break;
        for (ssize_t i = 0; i < got; i++) {
            if (slot->table[i] != '\n') {
                if (line + 1 < sizeof slot->link) slot->link[line++] = slot->table[i];
                continue;
            }
            slot->link[line] = 0;
            os_mount_line(slot, path, slot->link);
            line = 0;
        }
    }
    close(fd);
    return status;
}

/* Whether the newest mount whose point is the first len bytes of the walked path is remote; false where none is. */
static bool os_mount_remote(const struct os_path_slot *slot, uint32_t len)
{
    for (uint32_t i = slot->mount_count; i > 0; i--)
        if (slot->mounts[i - 1].len == len) return !slot->mounts[i - 1].local;
    return false;
}
#endif

static cn_status os_errno_status(int *os_err)
{
    *os_err = errno;
    return os_open_status(*os_err);
}

/* Writes the path with the link at component [start, end) replaced by its target into out: an absolute target
 * replaces everything before it, a relative one only the component. */
static cn_status os_substitute(const char *full, size_t start, size_t end, const char *target, char *out)
{
    size_t keep = target[0] == '/' ? 0 : start;
    size_t target_len = strlen(target), rest = strlen(full + end);
    if (keep + target_len + rest + 1 > OS_PATH_BYTES) return CN_ERR_ARGUMENT;
    char *joined = out; // normalized below, in place, from the other buffer
    memmove(joined + keep + target_len, full + end, rest + 1);
    memcpy(joined + keep, target, target_len);
    if (keep > 0) memcpy(joined, full, keep);
    return CN_OK;
}

static cn_status os_walk(struct os_path_slot *slot, const struct os_open_request *req, int *out, int *os_err)
{
    uint32_t current = 0;
    for (uint32_t links = 0; links <= OS_LINKS_MAX; links++) {
        const char *full = slot->path[current];
        if (os_fault(OS_FAULT_REMOTE)) return CN_ERR_NOT_LOCAL;
#ifndef __APPLE__
        CN_TRY(os_mounts_load(slot, full));
        if (os_mount_remote(slot, 1)) return CN_ERR_NOT_LOCAL;
#endif
        os_count(OS_CALL_OTHER);
        int parent = open("/", OS_TRAVERSE | O_CLOEXEC);
        if (parent < 0) return os_errno_status(os_err);
#ifdef __APPLE__
        if (os_fd_remote(parent)) {
            close(parent);
            return CN_ERR_NOT_LOCAL;
        }
#endif
        if (full[1] == 0) {
            // The root itself: only a directory open or a probe names it.
            cn_status status = CN_OK;
            if (req->probe) {
                if (fstat(parent, req->stat) != 0) status = os_errno_status(os_err);
                close(parent);
                *out = -1;
                return status;
            }
            close(parent);
            *out = open("/", req->flags | O_CLOEXEC);
            return *out >= 0 ? CN_OK : os_errno_status(os_err);
        }
        size_t start = 1;
        bool restart = false;
        while (!restart) {
            size_t end = start;
            while (full[end] != 0 && full[end] != '/') end++;
            bool last = full[end] == 0;
            char name[OS_NAME_BYTES + 1];
            if (end - start > OS_NAME_BYTES) {
                close(parent);
                return CN_ERR_ARGUMENT;
            }
            memcpy(name, full + start, end - start);
            name[end - start] = 0;
#ifndef __APPLE__
            if (os_mount_remote(slot, (uint32_t)end)) {
                close(parent);
                return CN_ERR_NOT_LOCAL;
            }
#endif
            struct stat st;
            os_count(OS_CALL_OTHER);
            bool exists = fstatat(parent, name, &st, OS_PROBE) == 0;
            bool create = last && (req->flags & O_CREAT) != 0;
            if (!exists && !(create && errno == ENOENT)) {
                cn_status status = os_errno_status(os_err);
                close(parent);
                return status;
            }
            if (!exists) {
                os_count(OS_CALL_OTHER);
                *out = openat(parent, name, req->flags | O_EXCL | O_NOFOLLOW | O_CLOEXEC, req->mode);
                cn_status status = *out >= 0 ? CN_OK : os_errno_status(os_err);
                if (status == CN_OK && req->unlink) (void)unlinkat(parent, name, 0);
                close(parent);
                return status;
            }
            // The swap lands between this probe and the open after it, so a probe alone never sees it.
            bool link = S_ISLNK(st.st_mode) && !(last && !req->probe && os_fault(OS_FAULT_LINK_SWAP));
            if (link) {
                if (last && !req->follow_last) {
                    close(parent);
                    return CN_ERR_FILE_ACCESS_DENIED;
                }
                os_count(OS_CALL_OTHER);
                ssize_t got = readlinkat(parent, name, slot->link, OS_PATH_BYTES);
                close(parent);
                if (got < 0) return os_errno_status(os_err);
                if (got == 0 || got >= OS_PATH_BYTES) return CN_ERR_ARGUMENT;
                slot->link[got] = 0;
                char *joined = slot->path[current ^ 1u];
                CN_TRY(os_substitute(full, start, end, slot->link, joined));
                // The joined text is normalized into the buffer it came from.
                CN_TRY(os_normalize("", 0, joined, strlen(joined), slot->path[current]));
                restart = true;
                break;
            }
            if (create) {
                close(parent);
                *os_err = EEXIST;
                return CN_ERR_FILE_EXISTS; // an existing name is never created over, a link included
            }
            bool probe = last && req->probe;
#ifdef __APPLE__
            // A directory can be the root of a remote volume, which only a descriptor on it tells.
            bool opens = !probe || S_ISDIR(st.st_mode);
#else
            bool opens = !probe;
#endif
            if (!opens) {
                close(parent);
                *req->stat = st;
                *out = -1;
                return CN_OK;
            }
            int flags = last && !probe ? req->flags : OS_TRAVERSE;
            if (!last && !S_ISDIR(st.st_mode)) {
                close(parent);
                *os_err = ENOTDIR;
                return CN_ERR_NOT_FOUND;
            }
            os_count(OS_CALL_OTHER);
            int opened = openat(parent, name, flags | O_NOFOLLOW | O_CLOEXEC, req->mode);
            if (opened < 0 && errno == ELOOP) {
                // A link replaced the name since the probe: refused without following, else the walk starts again.
                close(parent);
                if (last && !req->follow_last) return CN_ERR_FILE_ACCESS_DENIED;
                restart = true;
                break;
            }
            if (opened < 0) {
                cn_status status = os_errno_status(os_err);
                close(parent);
                return status;
            }
            close(parent);
#ifdef __APPLE__
            if (os_fd_remote(opened)) {
                close(opened);
                return CN_ERR_NOT_LOCAL;
            }
            if (probe) {
                close(opened);
                *req->stat = st;
                *out = -1;
                return CN_OK;
            }
#endif
            if (last) {
                *out = opened;
                return CN_OK;
            }
            parent = opened;
            start = end + 1;
        }
    }
    return CN_ERR_ARGUMENT;
}

bool os_path_sep(char c)
{
    return c == '/';
}

cn_status os_temp_root(char *out, uint32_t cap)
{
    const char *dir = getenv("TMPDIR");
    if (dir == nullptr || dir[0] != '/') dir = "/tmp";
    size_t len = strlen(dir);
    bool slash = dir[len - 1] == '/';
    if (cap == 0 || len + !slash + 1 > cap) return CN_ERR_IO;
    memcpy(out, dir, len);
    if (!slash) out[len++] = '/';
    out[len] = 0;
    return CN_OK;
}

cn_status os_path_open_len(const char *utf8_path, size_t len, const struct os_open_request *req, int *out, int *os_err)
{
    *out = -1;
    *os_err = 0;
    if (len == 0 || len >= OS_PATH_BYTES || memchr(utf8_path, 0, len) != nullptr ||
        base_utf8_check((const uint8_t *)utf8_path, len) != len)
        return CN_ERR_ARGUMENT;
    struct os_path_slot *slot = os_path_slot_take();
    cn_status status = CN_OK;
    if (utf8_path[0] != '/') {
        os_count(OS_CALL_OTHER);
        if (getcwd(slot->link, OS_PATH_BYTES) == nullptr) status = CN_ERR_ARGUMENT;
    } else {
        slot->link[0] = 0;
    }
    if (status == CN_OK) status = os_normalize(slot->link, strlen(slot->link), utf8_path, len, slot->path[0]);
    if (status == CN_OK) status = os_walk(slot, req, out, os_err);
    os_path_slot_give(slot);
    return status;
}

cn_status os_path_open(const char *utf8_path, const struct os_open_request *req, int *out, int *os_err)
{
    return os_path_open_len(utf8_path, strlen(utf8_path), req, out, os_err);
}

cn_status os_path_identity(const char *utf8_path, os_file_id *out)
{
    *out = (os_file_id){0};
    struct stat st;
    const struct os_open_request req = {.follow_last = true, .probe = true, .stat = &st};
    int fd = -1, os_err = 0;
    CN_TRY(os_path_open(utf8_path, &req, &fd, &os_err));
    os_stat_identity(&st, out);
    return CN_OK;
}

void os_stat_identity(const struct stat *st, os_file_id *out)
{
    *out = (os_file_id){0};
    uint64_t device = (uint64_t)st->st_dev, inode = (uint64_t)st->st_ino;
    memcpy(out->bytes, &device, sizeof device);
    memcpy(out->bytes + sizeof device, &inode, sizeof inode);
}

cn_status os_fd_identity(int fd, os_file_id *out)
{
    *out = (os_file_id){0};
    struct stat st;
    os_count(OS_CALL_OTHER);
    if (fstat(fd, &st) != 0) return os_io_status(errno);
    os_stat_identity(&st, out);
    return CN_OK;
}

/* The final path of fd into path[OS_PATH_BYTES]; its length, or 0 on failure with *status set. */
static size_t os_fd_path(int fd, char *path, cn_status *status)
{
    *status = CN_ERR_IO;
    os_count(OS_CALL_OTHER);
#ifdef __APPLE__
    static_assert(MAXPATHLEN <= OS_PATH_BYTES);
    if (fcntl(fd, F_GETPATH, path) == -1) return 0;
    size_t len = strlen(path);
#else
    char link[32];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t got = readlink(link, path, OS_PATH_BYTES);
    if (got <= 0) return 0;
    if (got >= OS_PATH_BYTES) {
        *status = CN_ERR_ARGUMENT;
        return 0;
    }
    path[got] = 0;
    size_t len = (size_t)got;
#endif
    if (os_fault(OS_FAULT_LONG_NAME)) {
        *status = CN_ERR_ARGUMENT;
        return 0;
    }
    *status = CN_OK;
    return len;
}

cn_status os_fd_canonical(int fd, char *out, uint32_t cap)
{
    if (cap == 0) return CN_ERR_ARGUMENT;
    out[0] = 0;
    struct os_path_slot *slot = os_path_slot_take();
    cn_status status = CN_OK;
    size_t len = os_fd_path(fd, slot->path[0], &status);
    if (status == CN_OK && (len >= cap || base_utf8_check((const uint8_t *)slot->path[0], len) != len))
        status = CN_ERR_ARGUMENT;
    if (status == CN_OK) memcpy(out, slot->path[0], len + 1);
    os_path_slot_give(slot);
    return status;
}

cn_status os_fd_under(int fd, const char *dir, uint32_t len, bool *under)
{
    *under = false;
    if (len == 0 || len >= OS_PATH_BYTES || base_utf8_check((const uint8_t *)dir, len) != len) return CN_ERR_ARGUMENT;
    struct os_path_slot *slot = os_path_slot_take();
    cn_status status = CN_OK;
    const char *path = slot->path[0];
    size_t chars = os_fd_path(fd, slot->path[0], &status);
    if (status != CN_OK) status = CN_ERR_IO;
    if (status == CN_OK)
        *under = chars > len && memcmp(path, dir, len) == 0 && (dir[len - 1] == '/' || path[len] == '/');
    os_path_slot_give(slot);
    return status;
}

/* True for a DOS device name, which Win32 paths map to a device in any directory, case or extension: the list of
 * Go's filepath.IsLocal, plus COM0 and LPT0. */
static bool os_name_is_device(const char *name)
{
    size_t base = strcspn(name, ".");
    while (base > 0 && name[base - 1] == ' ') base--;
    static const char *const devices[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    for (size_t i = 0; i < sizeof devices / sizeof devices[0]; i++)
        if (strlen(devices[i]) == base && strncasecmp(name, devices[i], base) == 0) return true;
    bool port = strncasecmp(name, "COM", 3) == 0 || strncasecmp(name, "LPT", 3) == 0;
    if (!port) return false;
    if (base == 4) return name[3] >= '0' && name[3] <= '9';
    // ¹ ² ³ are two UTF-8 bytes each.
    return base == 5 && (uint8_t)name[3] == 0xC2 &&
           ((uint8_t)name[4] == 0xB9 || (uint8_t)name[4] == 0xB2 || (uint8_t)name[4] == 0xB3);
}

cn_status os_name_check(const char *name, bool listed)
{
    size_t len = strlen(name);
    if (len == 0 || len > OS_NAME_BYTES || strchr(name, '/') != nullptr || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0)
        return CN_ERR_ARGUMENT;
    if (listed) return CN_OK;
    // A new name stays one that Windows reaches, so a directory moves between systems with every name intact.
    if (base_utf8_check((const uint8_t *)name, len) != len || strpbrk(name, "\\:") != nullptr || name[len - 1] == '.' ||
        name[len - 1] == ' ' || os_name_is_device(name))
        return CN_ERR_ARGUMENT;
    return CN_OK;
}
