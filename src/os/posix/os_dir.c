/* Directory handles: files and private directories created, listed, published and removed relative to a pinned
 * directory object, never through a link. */
#include "os_internal.h"

#ifdef __APPLE__
#include <stdio.h>
#include <sys/attr.h>
#include <sys/vnode.h>
#else
#include <dirent.h>
#include <stdio.h>
#endif

/* One entry as the scan returns it; name points into the caller's buffer. */
struct os_dir_entry {
    const char *name;
    bool is_dir;
};

static cn_status os_errno_open(void)
{
    return os_open_status(errno);
}

#ifdef __APPLE__
/* getattrlistbulk entry: its length, the returned set, the name reference, the object type. */
static const struct attrlist os_dir_attrs = {
    .bitmapcount = ATTR_BIT_MAP_COUNT,
    .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE,
};

/* Fills buffer from the directory's position; the count of entries, 0 at the end, -1 on error. */
static int os_dir_fill(int fd, uint8_t *buffer, uint32_t cap, uint32_t *len)
{
    os_count(OS_CALL_OTHER);
    int n = getattrlistbulk(fd, (void *)&os_dir_attrs, buffer, cap, FSOPT_PACK_INVAL_ATTRS);
    *len = 0;
    if (n <= 0) return n;
    // The entries' lengths add up to the bytes filled.
    uint32_t at = 0;
    for (int i = 0; i < n; i++) {
        uint32_t entry = 0;
        memcpy(&entry, buffer + at, sizeof entry);
        at += entry;
    }
    *len = at;
    return n;
}

/* Decodes the entry at buffer[*at] and moves *at past it. */
static void os_dir_decode(uint8_t *buffer, uint32_t *at, struct os_dir_entry *entry)
{
    uint8_t *start = buffer + *at;
    uint32_t length = 0;
    memcpy(&length, start, sizeof length);
    uint8_t *field = start + sizeof length + sizeof(attribute_set_t);
    attrreference_t name;
    memcpy(&name, field, sizeof name);
    fsobj_type_t type = 0;
    memcpy(&type, field + sizeof name, sizeof type);
    entry->name = (const char *)field + name.attr_dataoffset;
    entry->is_dir = type == VDIR;
    *at += length;
}
#else
/* The next entry of fd after its position, which then moves past that entry alone. getattrlistbulk has no such
 * position, so macOS keeps the rest of a filled buffer in the handle instead. */
static cn_status os_dir_read(int fd, uint8_t *buffer, uint32_t cap, struct os_dir_entry *entry)
{
    for (;;) {
        os_count(OS_CALL_OTHER);
        ssize_t got = getdents64(fd, buffer, cap);
        if (got < 0) return os_errno_open();
        if (got == 0) return CN_EOF;
        for (ssize_t at = 0; at < got;) {
            struct dirent64 *dent = (struct dirent64 *)(buffer + at);
            at += dent->d_reclen;
            const char *name = dent->d_name;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
            if (lseek(fd, dent->d_off, SEEK_SET) == -1) return os_io_status(errno);
            entry->name = name;
            entry->is_dir = dent->d_type == DT_DIR;
            if (dent->d_type == DT_UNKNOWN) {
                struct stat st;
                if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return os_errno_open();
                entry->is_dir = S_ISDIR(st.st_mode);
            }
            return CN_OK;
        }
        // Only dots in this piece: the position is already past it.
    }
}
#endif

/* Puts an opened directory descriptor into a pool object; under the shared fork lock, as the open was. */
static cn_status os_dir_keep(int fd, os_dir **out)
{
    os_dir *dir = os_pool_take(&os_state.dir_pool);
    if (dir == nullptr) {
        close(fd);
        return CN_ERR_OS_COMMIT;
    }
    *dir = (os_dir){.fd = fd};
    *out = dir;
    return CN_OK;
}

cn_status os_dir_open(const char *utf8_dir, os_dir **out, struct base_error *error)
{
    *out = nullptr;
    const struct os_open_request req = {.flags = O_RDONLY | O_DIRECTORY, .follow_last = true};
    int fd = -1, os_err = 0;
    os_fork_guard();
    pthread_rwlock_rdlock(&os_state.fork_lock);
    cn_status status = os_path_open(utf8_dir, &req, &fd, &os_err);
    if (status == CN_OK) status = os_dir_keep(fd, out);
    pthread_rwlock_unlock(&os_state.fork_lock);
    return status == CN_OK ? CN_OK : os_error_set(error, status, os_err, utf8_dir);
}

cn_status os_dir_canonical(const os_dir *dir, char *out, uint32_t cap)
{
    return os_fd_canonical(dir->fd, out, cap);
}

/* Creates or opens a plain file inside dir for os_dir_create_file and os_dir_open_file; a link in its place is
 * refused, never followed. */
static cn_status os_dir_file_open(const os_dir *dir, const char *name, uint32_t flags, bool create, os_file **out,
                                  struct base_error *error)
{
    *out = nullptr;
    CN_ASSERT((flags & (OS_DIRECT | OS_TEMP)) == 0);
    cn_status status = os_name_check(name, false);
    if (status != CN_OK) return os_error_set(error, status, 0, name);
    int access = (flags & OS_WRITE) == 0 ? O_RDONLY : (flags & OS_READ) != 0 ? O_RDWR : O_WRONLY;
    int open_flags = access | O_NOFOLLOW | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0);
    os_fork_guard();
    pthread_rwlock_rdlock(&os_state.fork_lock);
    os_file *file = os_pool_take(&os_state.file_pool);
    int os_err = 0;
    status = CN_ERR_OS_COMMIT;
    if (file != nullptr) {
        file->fd = -1;
        os_count(OS_CALL_OTHER);
        int fd = openat(dir->fd, name, open_flags, 0600);
        status = fd >= 0 ? CN_OK : os_open_status(os_err = errno);
        if (status == CN_OK && !create) status = os_fd_kind(fd, false, &os_err);
        if (status == CN_OK) status = os_fd_lock(fd, flags, &os_err);
        if (status != CN_OK && fd >= 0) {
            // A file this call created goes again, under the directory handle that pins its name.
            if (create) (void)unlinkat(dir->fd, name, 0);
            close(fd);
        }
        if (status == CN_OK)
            os_file_adopt(file, fd, flags, false);
        else
            os_pool_give(&os_state.file_pool, file);
    }
    pthread_rwlock_unlock(&os_state.fork_lock);
    if (status != CN_OK) return os_error_set(error, status, os_err, name);
    *out = file;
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
    CN_TRY(os_name_check(name, true));
    struct stat st;
    os_count(OS_CALL_OTHER);
    if (fstatat(dir->fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return os_errno_open();
    os_stat_identity(&st, out);
    return CN_OK;
}

/* The name staged has in dir: the last component of its final path, checked to lead to the same file. */
static cn_status os_staged_name(const os_dir *dir, const os_file *staged, char *name)
{
    struct os_path_slot *slot = os_path_slot_take();
    cn_status status = os_fd_canonical(staged->fd, slot->path[1], OS_PATH_BYTES);
    if (status == CN_OK) {
        const char *base = strrchr(slot->path[1], '/');
        base = base == nullptr ? slot->path[1] : base + 1;
        size_t len = strlen(base);
        if (len == 0 || len > OS_NAME_BYTES) status = CN_ERR_ARGUMENT;
        if (status == CN_OK) memcpy(name, base, len + 1);
    }
    os_path_slot_give(slot);
    if (status != CN_OK) return status;
    struct stat named, held;
    if (fstatat(dir->fd, name, &named, AT_SYMLINK_NOFOLLOW) != 0 || fstat(staged->fd, &held) != 0 ||
        named.st_dev != held.st_dev || named.st_ino != held.st_ino)
        return CN_ERR_ARGUMENT;
    return CN_OK;
}

cn_status os_dir_publish(const os_dir *dir, os_file *staged, const char *final_name, bool *published)
{
    *published = false;
    CN_TRY(os_name_check(final_name, false));
    char name[OS_NAME_BYTES + 1];
    CN_TRY(os_staged_name(dir, staged, name));
    // The staged name itself is no other file, so publishing under it replaces nothing; the kernel would refuse it.
    if (strcmp(name, final_name) != 0) {
        os_count(OS_CALL_OTHER);
#ifdef __APPLE__
        int renamed = renameatx_np(dir->fd, name, dir->fd, final_name, RENAME_EXCL);
#else
        int renamed = renameat2(dir->fd, name, dir->fd, final_name, RENAME_NOREPLACE);
#endif
        if (renamed != 0) return os_errno_open();
    }
    *published = true;
    int err = os_fault(OS_FAULT_DIR_FLUSH) ? EIO : os_fd_sync(dir->fd, true);
    return err == 0 ? CN_OK : os_io_status(err);
}

/* Opens the directory name inside parent, a link there refused; into a pool object under the shared fork lock. */
static cn_status os_dir_child(const os_dir *parent, const char *name, bool make, os_dir **out, int *os_err)
{
    *out = nullptr;
    cn_status status = os_name_check(name, false);
    if (status != CN_OK) return status;
    os_fork_guard();
    pthread_rwlock_rdlock(&os_state.fork_lock);
    os_count(OS_CALL_OTHER);
    if (make && mkdirat(parent->fd, name, 0700) != 0) status = os_open_status(*os_err = errno);
    int fd = -1;
    if (status == CN_OK) {
        os_count(OS_CALL_OTHER);
        fd = openat(parent->fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int err = errno;
        // Linux tells a link apart from a file only by ENOTDIR, which a look at the entry itself settles.
        struct stat st;
        if (fd < 0 && err == ENOTDIR && fstatat(parent->fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode))
            err = ELOOP;
        if (fd < 0) status = os_open_status(*os_err = err);
    }
    if (status == CN_OK) status = os_dir_keep(fd, out);
    pthread_rwlock_unlock(&os_state.fork_lock);
    return status;
}

cn_status os_dir_create_dir(const os_dir *parent, const char *name, os_dir **out, struct base_error *error)
{
    int os_err = 0;
    cn_status status = os_dir_child(parent, name, true, out, &os_err);
    return status == CN_OK ? CN_OK : os_error_set(error, status, os_err, name);
}

cn_status os_dir_open_dir(const os_dir *parent, const char *name, os_dir **out)
{
    int os_err = 0;
    return os_dir_child(parent, name, false, out, &os_err);
}

cn_status os_dir_next(const os_dir *dir, bool restart, char *name, uint32_t cap, bool *is_dir)
{
    *is_dir = false;
    if (cap < OS_DIR_NAME_BYTES) return CN_ERR_ARGUMENT;
    name[0] = 0;
    // The position lives in the handle; the caller's const is about the directory, not the position.
    os_dir *self = (os_dir *)dir;
    if (restart) {
        if (lseek(self->fd, 0, SEEK_SET) != 0) return os_io_status(errno);
#ifdef __APPLE__
        self->at = self->len = 0;
#endif
    }
    struct os_dir_entry entry;
    for (;;) {
#ifdef __APPLE__
        if (self->at == self->len) {
            self->at = 0;
            int n = os_dir_fill(self->fd, self->buffer, sizeof self->buffer, &self->len);
            if (n < 0) return os_errno_open();
            if (n == 0) return CN_EOF;
        }
        os_dir_decode(self->buffer, &self->at, &entry);
#else
        alignas(8) uint8_t buffer[1024];
        CN_TRY(os_dir_read(self->fd, buffer, sizeof buffer, &entry));
#endif
        size_t len = strlen(entry.name);
        // A name that is not UTF-8 has no form the engine passes around, so it is skipped.
        if (len >= OS_DIR_NAME_BYTES || base_utf8_check((const uint8_t *)entry.name, len) != len) continue;
        memcpy(name, entry.name, len + 1);
        *is_dir = entry.is_dir;
        return CN_OK;
    }
}

/* Removes one entry of fd: a file, a link or an empty directory. */
static cn_status os_unlink_entry(int fd, const char *name, bool is_dir)
{
    os_count(OS_CALL_OTHER);
    if (unlinkat(fd, name, is_dir ? AT_REMOVEDIR : 0) == 0) return CN_OK;
    // A directory named without its type is retried as one.
    if (!is_dir && (errno == EISDIR || errno == EPERM)) {
        os_count(OS_CALL_OTHER);
        if (unlinkat(fd, name, AT_REMOVEDIR) == 0) return CN_OK;
    }
    return os_errno_open();
}

cn_status os_dir_remove(const os_dir *dir, const char *name)
{
    CN_TRY(os_name_check(name, true));
    return os_unlink_entry(dir->fd, name, false);
}

void os_dir_close(os_dir *dir)
{
    if (dir == nullptr) return;
    os_count(OS_CALL_OTHER);
    pthread_rwlock_rdlock(&os_state.fork_lock);
    int closed = close(dir->fd);
    dir->fd = -1;
    os_pool_give(&os_state.dir_pool, dir);
    pthread_rwlock_unlock(&os_state.fork_lock);
    CN_ASSERT(closed == 0 || errno == EINTR);
}
