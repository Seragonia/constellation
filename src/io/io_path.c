/* Files a statement names: the read side of the protocol of 23-security.md. A path opens read-only, with no create and no
 * truncate, only a regular file is accepted, and every check after that is on the opened object, so a link or a ".."
 * cannot lead outside a grant and nothing changes between the check and the first read. */
#include <string.h>

#include "exec.h"
#include "io_internal.h"
#include "os.h"

enum : uint32_t { IO_PATH_CHUNK = 65536, IO_GRANT_NAME = 3000, IO_DETAIL_NOT_REGULAR = 1 };

struct io_path_file {
    os_file *file;
    uint64_t size;
    uint64_t pos;
};
static_assert(sizeof(struct io_path_file) <= IO_FILE_BYTES);

void io_fs_init(struct io_fs *fs, uint32_t file_access, struct io_grant *grants)
{
    memset(fs, 0, sizeof *fs);
    fs->grants = grants;
    os_mutex_init(&fs->lock, OS_RANK_IO_POOL);
    fs->file_access = file_access;
}

void io_fs_deinit(struct io_fs *fs)
{
    os_mutex_deinit(&fs->lock);
}

cn_status io_fs_grant(struct io_fs *fs, const char *dir, uint64_t len, uint32_t rights, struct base_error *error)
{
    char name[IO_GRANT_NAME];
    struct io_grant grant = {.rights = rights};
    if (dir == nullptr || len == 0 || len >= sizeof name || memchr(dir, 0, len) != nullptr || rights == 0 ||
        (rights & ~(IO_FS_READ | IO_FS_WRITE)) != 0)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a grant takes a directory path and CN_FS_READ, CN_FS_WRITE");
    memcpy(name, dir, len);
    name[len] = '\0';
    os_dir *opened = nullptr;
    CN_TRY(os_dir_open(name, &opened, error));
    // The canonical path is the grant, so case, short names and links cannot make a later check miss.
    cn_status status = os_dir_canonical(opened, grant.dir, sizeof grant.dir);
    os_dir_close(opened);
    if (status != CN_OK)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "the granted directory's full path is 512 bytes or longer");
    grant.len = (uint32_t)strlen(grant.dir);
    os_mutex_lock(&fs->lock);
    bool room = fs->n_grants < IO_GRANTS_MAX;
    if (room) fs->grants[fs->n_grants++] = grant;
    os_mutex_unlock(&fs->lock);
    return room ? CN_OK : base_error_set(error, CN_ERR_MISUSE, 0, "a database takes at most 32 directory grants");
}

void io_fs_revoke_all(struct io_fs *fs)
{
    os_mutex_lock(&fs->lock);
    fs->n_grants = 0;
    os_mutex_unlock(&fs->lock);
}

static cn_status denied(struct exec_ctx *ctx, uint32_t detail, const char *message)
{
    return base_error_set(ctx->run.error, CN_ERR_FILE_ACCESS_DENIED, detail, message);
}

/* Steps 2 and 3 of the read protocol, on the opened object. */
static cn_status opened_allowed(struct exec_ctx *ctx, os_file *file)
{
    struct io_fs *fs = ctx->fs;
    os_file_id id;
    CN_TRY(os_file_identity(file, &id));
    if (memcmp(&id, &fs->db_id, sizeof id) == 0) return denied(ctx, IO_DETAIL_NOT_REGULAR, "the file is the database");
    if (fs->file_access == IO_FS_ALL) return CN_OK;
    bool under = false;
    cn_status status = CN_OK;
    os_mutex_lock(&fs->lock);
    for (uint32_t i = 0; i < fs->n_grants && status == CN_OK && !under; i++)
        if ((fs->grants[i].rights & IO_FS_READ) != 0)
            status = os_file_under(file, fs->grants[i].dir, fs->grants[i].len, &under);
    os_mutex_unlock(&fs->lock);
    CN_TRY(status);
    return under ? CN_OK : denied(ctx, 0, "the file is not under a directory granted for reading");
}

/* The path as the NUL-terminated name os_file_open takes, in a slab of the statement's account. */
static cn_status path_open(struct exec_ctx *ctx, cn_slice path, uint32_t flags, os_file **out)
{
    if (ctx->fs == nullptr || ctx->fs->file_access == IO_FS_NONE)
        return denied(ctx, 0, "this database was opened without file access");
    if (path.len == 0 || path.len >= IO_PATH_MAX || memchr(path.ptr, 0, path.len) != nullptr)
        return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, "file name is not a path");
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    memcpy(slab.ptr, path.ptr, path.len);
    ((char *)slab.ptr)[path.len] = '\0';
    cn_status status = os_file_open(slab.ptr, flags, out, ctx->run.error);
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
    return status;
}

static cn_status file_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct io_path_file *file = ctx;
    *n = 0;
    if (off >= file->size) return CN_EOF;
    const uint64_t left = file->size - off;
    uint32_t want = cap < IO_PATH_CHUNK ? cap : IO_PATH_CHUNK;
    if (left < want) want = (uint32_t)left;
    CN_TRY(os_file_read_at(file->file, off, dst, want, n));
    return *n == 0 ? CN_EOF : CN_OK;
}

static cn_status file_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct io_path_file *file = ctx;
    const cn_status status = file_read_at(ctx, file->pos, dst, cap, n);
    file->pos += *n;
    return status;
}

// cppcheck-suppress constParameterCallback ; io_source fixes the signature
static cn_status file_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct io_path_file *)ctx)->size;
    return CN_OK;
}

static void file_close(void *ctx)
{
    struct io_path_file *file = ctx;
    os_file_close(file->file);
    file->file = nullptr;
}

cn_status io_source_open_path(struct exec_ctx *ctx, cn_slice path, struct io_file *file, struct io_source *out)
{
    os_file *handle = nullptr;
    CN_TRY(path_open(ctx, path, OS_READ | OS_REGULAR, &handle));
    struct io_path_file *opened = (struct io_path_file *)(void *)file->state;
    uint64_t size = 0;
    cn_status status = opened_allowed(ctx, handle);
    if (status == CN_OK) status = os_file_size(handle, &size);
    if (status != CN_OK) {
        os_file_close(handle);
        return status;
    }
    *opened = (struct io_path_file){.file = handle, .size = size};
    *out = (struct io_source){.read = file_read,
                              .read_at = file_read_at,
                              .size = file_size,
                              .close = file_close,
                              .ctx = opened};
    return CN_OK;
}

cn_status io_path_check(struct exec_ctx *ctx, cn_slice path, bool write)
{
    if (write) return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "writing files is not available yet");
    os_file *handle = nullptr;
    CN_TRY(path_open(ctx, path, OS_READ | OS_REGULAR, &handle));
    cn_status status = opened_allowed(ctx, handle);
    os_file_close(handle);
    return status;
}
