/* Files: opening with direct I/O and its buffered fallback, locks, identity, size, sync and synchronous transfers. */
#include "os_internal.h"

#include <sys/file.h>
#include <time.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#include <sys/time.h>
#else
#include <linux/magic.h>
#include <sys/statfs.h>
#endif

enum { OS_SYNC_IO_MAX = 65536, OS_ALIGN_MIN = 4096 };

static struct os_open_request os_file_request(uint32_t flags)
{
    int access = (flags & OS_WRITE) == 0 ? O_RDONLY : (flags & OS_READ) != 0 ? O_RDWR : O_WRONLY;
    struct os_open_request req = {
        .flags = access,
        .mode = 0600,
        .follow_last = (flags & OS_NO_FOLLOW) == 0,
        .unlink = (flags & OS_TEMP) != 0,
    };
    if (flags & (OS_CREATE_NEW | OS_TEMP)) req.flags |= O_CREAT;
    // Neither a FIFO without a writer nor a terminal may block the open or become the controlling terminal.
    if (flags & OS_REGULAR) req.flags |= O_NONBLOCK | O_NOCTTY;
    return req;
}

/* Shared for readers, exclusive for a writer, so one process's writer excludes every other open, its own included. A
 * statement's file is locked as a reader, which refuses a database open for writing. It needs no lock of its own, so
 * a file system that has none to give does not fail its open. */
cn_status os_fd_lock(int fd, uint32_t flags, int *os_err)
{
    bool writer = (flags & OS_WRITE) != 0 && (flags & OS_LOCK_SHARED) != 0;
    int how = writer || (flags & (OS_LOCK_EXCLUSIVE | OS_LOCK_DATABASE)) != 0 ? LOCK_EX
              : (flags & (OS_LOCK_SHARED | OS_REGULAR)) != 0                  ? LOCK_SH
                                                                              : 0;
    if (how == 0) return CN_OK;
    os_count(OS_CALL_OTHER);
    int err = os_fault(OS_FAULT_LOCK) ? ENOLCK : 0;
    while (err == 0 && flock(fd, how | LOCK_NB) != 0)
        if (errno != EINTR) err = errno;
    if (err == 0 || (err != EWOULDBLOCK && (flags & OS_REGULAR) != 0)) return CN_OK;
    *os_err = err;
    return err == EWOULDBLOCK ? CN_ERR_LOCKED : os_io_status(err);
}

cn_status os_fd_kind(int fd, bool regular, int *os_err)
{
    struct stat st;
    os_count(OS_CALL_OTHER);
    if (fstat(fd, &st) != 0) return os_io_status(errno);
    if (S_ISDIR(st.st_mode)) *os_err = OS_ERR_DIRECTORY;
    return S_ISDIR(st.st_mode) || (regular && !S_ISREG(st.st_mode)) ? CN_ERR_FILE_ACCESS_DENIED : CN_OK;
}

void os_file_adopt(os_file *file, int fd, uint32_t flags, bool direct)
{
    bool async = (flags & (OS_DIRECT | OS_TEMP)) != 0;
    *file = (struct os_file){
        .fd = fd, .align = async ? OS_ALIGN_MIN : 0, .direct = direct, .async = async, .temp = (flags & OS_TEMP) != 0};
}

/* Opens the directory that holds utf8_path; *name is the last component. */
static cn_status os_parent_open(const char *utf8_path, int *out, const char **name)
{
    size_t len = strlen(utf8_path);
    while (len > 0 && utf8_path[len - 1] != '/') len--;
    *name = utf8_path + len;
    const struct os_open_request req = {.flags = O_RDONLY | O_DIRECTORY, .follow_last = true};
    int os_err = 0;
    return len == 0 ? os_path_open_len(".", 1, &req, out, &os_err)
                    : os_path_open_len(utf8_path, len, &req, out, &os_err);
}

/* Removes the file fd created, if utf8_path still names it. */
static void os_unlink_created(const char *utf8_path, int fd)
{
    struct stat created, named;
    int dir = -1;
    const char *name = nullptr;
    if (fstat(fd, &created) != 0 || os_parent_open(utf8_path, &dir, &name) != CN_OK) return;
    if (fstatat(dir, name, &named, AT_SYMLINK_NOFOLLOW) == 0 && created.st_dev == named.st_dev &&
        created.st_ino == named.st_ino)
        (void)unlinkat(dir, name, 0);
    close(dir);
}

/* Opens utf8_path as flags ask into a pool object, under the shared fork lock until the descriptor is stored. */
static cn_status os_file_open_locked(const char *utf8_path, uint32_t flags, os_file *file, int *os_err)
{
    struct os_open_request req = os_file_request(flags);
    int fd = -1;
    CN_TRY(os_path_open(utf8_path, &req, &fd, os_err));
    bool regular = (flags & OS_REGULAR) != 0;
    cn_status status = os_fd_kind(fd, regular, os_err);
    if (status == CN_OK && regular) {
        int mode = fcntl(fd, F_GETFL);
        if (mode == -1 || fcntl(fd, F_SETFL, mode & ~O_NONBLOCK) == -1) status = CN_ERR_FILE_ACCESS_DENIED;
    }
    // Direct I/O is switched on after the open, so a file system that refuses it gets the same file buffered, as
    // os_file_io_geometry reports, and a create is never repeated.
    bool direct = false;
    if (status == CN_OK && (flags & OS_DIRECT) != 0) {
        os_count(OS_CALL_OTHER);
#ifdef __APPLE__
        direct = fcntl(fd, F_NOCACHE, 1) != -1;
#else
        int mode = fcntl(fd, F_GETFL);
        direct = mode != -1 && fcntl(fd, F_SETFL, mode | O_DIRECT) != -1;
#endif
    }
    if (status == CN_OK) status = os_fd_lock(fd, flags, os_err);
    if (status != CN_OK) {
        // A file this call created is removed again, by the name that still leads to it.
        if ((flags & OS_CREATE_NEW) != 0 && (flags & OS_TEMP) == 0) os_unlink_created(utf8_path, fd);
        close(fd);
        return status;
    }
    os_file_adopt(file, fd, flags, direct);
    return CN_OK;
}

cn_status os_file_open(const char *utf8_path, uint32_t flags, os_file **out, struct base_error *error)
{
    *out = nullptr;
    bool regular = (flags & OS_REGULAR) != 0;
    if (regular && (flags & ~(OS_READ | OS_REGULAR | OS_NO_FOLLOW)) != 0)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "OS_REGULAR opens for reading only");
    // A statement's file never shows its path in an error.
    const char *shown = regular ? nullptr : utf8_path;
    os_fork_guard();
    pthread_rwlock_rdlock(&os_state.fork_lock);
    os_file *file = os_pool_take(&os_state.file_pool);
    int os_err = 0;
    cn_status status = CN_ERR_OS_COMMIT;
    if (file != nullptr) {
        file->fd = -1;
        status = os_file_open_locked(utf8_path, flags, file, &os_err);
        if (status != CN_OK) os_pool_give(&os_state.file_pool, file);
    }
    pthread_rwlock_unlock(&os_state.fork_lock);
    if (status != CN_OK) return os_error_set(error, status, os_err, shown);
    *out = file;
    return CN_OK;
}

void os_file_close(os_file *file)
{
    if (file == nullptr) return;
    os_count(OS_CALL_OTHER);
    pthread_rwlock_rdlock(&os_state.fork_lock);
    // Closing the descriptor releases its flock and its range locks last.
    int closed = close(file->fd);
    file->fd = -1;
    os_pool_give(&os_state.file_pool, file);
    pthread_rwlock_unlock(&os_state.fork_lock);
    CN_ASSERT(closed == 0 || errno == EINTR);
}

cn_status os_file_identity(os_file *file, os_file_id *out)
{
    return os_fd_identity(file->fd, out);
}

cn_status os_file_under(os_file *file, const char *dir_canonical, uint32_t len, bool *under)
{
    return os_fd_under(file->fd, dir_canonical, len, under);
}

cn_status os_file_size(os_file *file, uint64_t *out)
{
    *out = 0;
    struct stat st;
    os_count(OS_CALL_OTHER);
    if (fstat(file->fd, &st) != 0) return os_io_status(errno);
    *out = (uint64_t)st.st_size;
    return CN_OK;
}

cn_status os_file_resize(os_file *file, uint64_t new_size)
{
    if (new_size > INT64_MAX) return CN_ERR_ARGUMENT;
    if (new_size > OS_FILE_MAX) return CN_ERR_IO;
    uint64_t size = 0;
    CN_TRY(os_file_size(file, &size));
    // Growth allocates its blocks now, so a later overwrite inside the file never finds the disk full.
    if (new_size > size) {
        os_count(OS_CALL_OTHER);
#ifdef __APPLE__
        fstore_t store = {
            .fst_flags = F_ALLOCATEALL, .fst_posmode = F_PEOFPOSMODE, .fst_length = (off_t)(new_size - size)};
        if (fcntl(file->fd, F_PREALLOCATE, &store) == -1 && errno != ENOTSUP) return os_io_status(errno);
#else
        int allocated;
        while ((allocated = fallocate(file->fd, 0, (off_t)size, (off_t)(new_size - size))) != 0 && errno == EINTR) {
        }
        if (allocated == 0) return CN_OK;
        if (errno != EOPNOTSUPP) return os_io_status(errno);
#endif
    }
    os_count(OS_CALL_OTHER);
    if (ftruncate(file->fd, (off_t)new_size) != 0) return os_io_status(errno);
    return CN_OK;
}

cn_status os_file_lock_range(os_file *file, uint32_t offset, uint32_t bytes)
{
#ifdef __APPLE__
    // The file's own exclusive flock already keeps every other open out.
    (void)file, (void)offset, (void)bytes;
    return CN_OK;
#else
    struct flock range = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = offset, .l_len = bytes};
    os_count(OS_CALL_OTHER);
    // An open file description lock: closing another descriptor of the file would drop a lock of F_SETLK.
    if (fcntl(file->fd, F_OFD_SETLK, &range) == 0) return CN_OK;
    return errno == EAGAIN || errno == EACCES ? CN_ERR_LOCKED : os_io_status(errno);
#endif
}

/* Makes a file's data and size, or a directory's entries, durable: fdatasync and fsync on Linux, F_FULLFSYNC on macOS,
 * whose fsync leaves the data in the drive's cache. 0 or the errno. */
int os_fd_sync(int fd, bool directory)
{
    os_count(OS_CALL_SYNC);
#ifdef __APPLE__
    (void)directory;
    return fcntl(fd, F_FULLFSYNC) == -1 ? errno : 0;
#else
    int synced;
    while ((synced = directory ? fsync(fd) : fdatasync(fd)) != 0 && errno == EINTR) {
    }
    return synced == 0 ? 0 : errno;
#endif
}

cn_status os_file_sync(os_file *file)
{
    if (file->temp) return CN_OK;
    int err = os_fd_sync(file->fd, false);
    if (os_fault(OS_FAULT_SYNC)) return CN_ERR_IO;
    return err == 0 ? CN_OK : os_io_status(err);
}

/* No separate log writer: the database descriptor writes the log blocks. */
os_file *os_file_log_writer(os_file *file)
{
    return file;
}

cn_status os_file_io_geometry(os_file *file, uint32_t *logical_sector, uint32_t *physical_sector, bool *direct)
{
    *logical_sector = 0;
    *physical_sector = 0;
    *direct = false;
    uint32_t logical = 512;
#ifdef STATX_DIOALIGN
    struct statx info;
    os_count(OS_CALL_OTHER);
    if (statx(file->fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &info) != 0) return os_io_status(errno);
    if ((info.stx_mask & STATX_DIOALIGN) != 0 && info.stx_dio_offset_align > logical)
        logical = info.stx_dio_offset_align;
#else
    struct stat st;
    os_count(OS_CALL_OTHER);
    if (fstat(file->fd, &st) != 0) return os_io_status(errno);
#endif
    *logical_sector = logical;
    *physical_sector = logical > OS_ALIGN_MIN ? logical : OS_ALIGN_MIN;
    *direct = file->direct;
    return CN_OK;
}

cn_status os_file_overwrite_ok(os_file *file, bool *safe)
{
    *safe = false;
#ifdef __APPLE__
    (void)file; // APFS may share blocks with snapshots and clones
#else
    struct statfs fs;
    os_count(OS_CALL_OTHER);
    if (fstatfs(file->fd, &fs) != 0) return os_io_status(errno);
    *safe = fs.f_type == EXT4_SUPER_MAGIC;
#endif
    return CN_OK;
}

cn_status os_file_create_durable(os_file *file, const char *utf8_path, bool *verified)
{
    *verified = false;
    os_file_id named, opened;
    CN_TRY(os_path_identity(utf8_path, &named));
    CN_TRY(os_fd_identity(file->fd, &opened));
    if (memcmp(&named, &opened, sizeof(named)) != 0) return CN_ERR_ARGUMENT;
    CN_TRY(os_file_sync(file));
    // The new name is durable once its directory is synced. A directory that refuses to be read, or a file system that
    // syncs no directories, leaves the name unverified.
    int dir = -1;
    const char *name = nullptr;
    cn_status status =
        os_fault(OS_FAULT_PARENT_DENIED) ? CN_ERR_FILE_ACCESS_DENIED : os_parent_open(utf8_path, &dir, &name);
    if (status != CN_OK) return status == CN_ERR_FILE_ACCESS_DENIED ? CN_OK : status;
    int err = os_fault(OS_FAULT_FS_OTHER) ? EINVAL : os_fd_sync(dir, true);
    close(dir);
    *verified = err == 0;
    return err == 0 || err == EINVAL || err == ENOTSUP || err == ENOTTY ? CN_OK : os_io_status(err);
}

bool os_file_created_since_boot(os_file *file)
{
#ifdef __APPLE__
    struct stat st;
    struct timeval boot;
    size_t len = sizeof boot;
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (fstat(file->fd, &st) != 0 || sysctl(mib, 2, &boot, &len, nullptr, 0) != 0) return true;
    int64_t born = (int64_t)st.st_birthtimespec.tv_sec, booted = (int64_t)boot.tv_sec;
#else
    struct timespec now, up;
    struct statx info;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0 || clock_gettime(CLOCK_BOOTTIME, &up) != 0 ||
        statx(file->fd, "", AT_EMPTY_PATH, STATX_BTIME, &info) != 0 || (info.stx_mask & STATX_BTIME) == 0)
        return true;
    int64_t born = (int64_t)info.stx_btime.tv_sec, booted = (int64_t)now.tv_sec - (int64_t)up.tv_sec;
#endif
    return born >= booted;
}

cn_status os_file_read_at(os_file *file, uint64_t offset, void *buf, uint32_t len, uint32_t *done)
{
    *done = 0;
    CN_ASSERT(!file->async && len <= OS_SYNC_IO_MAX);
    if (!os_io_in_range(offset, len)) return CN_ERR_IO;
    uint8_t *at = buf;
    while (*done < len) {
        os_count(OS_CALL_READ);
        ssize_t got = pread(file->fd, at + *done, len - *done, (off_t)(offset + *done));
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) return os_io_status(errno);
        if (got == 0) break;
        *done += (uint32_t)got;
    }
    return CN_OK;
}

cn_status os_file_write_at(os_file *file, uint64_t offset, const void *buf, uint32_t len)
{
    CN_ASSERT(!file->async && len <= OS_SYNC_IO_MAX);
    if (!os_io_in_range(offset, len)) return CN_ERR_IO;
    const uint8_t *at = buf;
    uint32_t put = 0;
    while (put < len) {
        os_count(OS_CALL_WRITE);
        ssize_t moved = pwrite(file->fd, at + put, len - put, (off_t)(offset + put));
        if (moved < 0 && errno == EINTR) continue;
        if (moved < 0) return os_io_status(errno);
        if (moved == 0) return CN_ERR_IO;
        put += (uint32_t)moved;
    }
    return CN_OK;
}
