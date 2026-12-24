/* Files that a statement names: the read side of the protocol of 23-security.md. A path opens read-only, with no create
 * and no truncate, and only a regular file is accepted. Every later check is made on the opened object, so a link or a
 * ".." cannot lead outside a grant, and nothing changes between the check and the first read. */
#include <stdio.h>
#include <string.h>

#include "buf.h"
#include "exec.h"
#include "io_internal.h"
#include "os.h"

enum : uint32_t { IO_PATH_CHUNK = 65536, IO_GRANT_NAME = 3000, IO_DETAIL_NOT_REGULAR = 1, IO_STAGED_NAME_BYTES = 40 };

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
    const cn_status found = os_dir_open(name, &opened, error);
    if (found == CN_ERR_NOT_FOUND) return base_error_set(error, CN_ERR_IO, 0, "no directory has this path");
    CN_TRY(found);
    // The canonical path is what is granted, so case, short names and links cannot make a later check miss.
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
    if (ctx->fs != nullptr && ctx->fs->file_access == IO_FS_RESTRICTED)
        return base_error_set(ctx->run.error, CN_ERR_NOT_ALLOWED, 0,
                              "a restricted connection's statements access no file");
    return base_error_set(ctx->run.error, CN_ERR_FILE_ACCESS_DENIED, detail, message);
}

/* Steps 2 and 3 of the read or write protocol, on the opened object; right is IO_FS_READ or IO_FS_WRITE. */
static cn_status opened_allowed(struct exec_ctx *ctx, os_file *file, uint32_t right)
{
    struct io_fs *fs = ctx->fs;
    os_file_id id;
    CN_TRY(os_file_identity(file, &id));
    if (memcmp(&id, &fs->db_id, sizeof id) == 0 || buf_file_is_database(ctx->run.pool, &id))
        return denied(ctx, IO_DETAIL_NOT_REGULAR, "the file is an open database");
    if (fs->file_access == IO_FS_ALL) return CN_OK;
    bool under = false;
    cn_status status = CN_OK;
    os_mutex_lock(&fs->lock);
    for (uint32_t i = 0; i < fs->n_grants && status == CN_OK && !under; i++)
        if ((fs->grants[i].rights & right) != 0)
            status = os_file_under(file, fs->grants[i].dir, fs->grants[i].len, &under);
    os_mutex_unlock(&fs->lock);
    CN_TRY(status);
    if (under) return CN_OK;
    return right == IO_FS_READ ? denied(ctx, 0, "the file is not under a directory granted for reading")
                               : denied(ctx, 0, "the file is not under a directory granted for writing");
}

static cn_status path_allowed(struct exec_ctx *ctx, cn_slice path)
{
    if (ctx->fs == nullptr || ctx->fs->file_access == IO_FS_NONE || ctx->fs->file_access == IO_FS_RESTRICTED)
        return denied(ctx, 0, "this database was opened without file access");
    if (path.len == 0 || path.len >= IO_PATH_MAX || memchr(path.ptr, 0, path.len) != nullptr)
        return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, "file name is not a path");
    return CN_OK;
}

/* Opens path through the NUL-terminated name that os_file_open takes, in a slab of the statement's account. */
static cn_status path_open(struct exec_ctx *ctx, cn_slice path, uint32_t flags, os_file **out)
{
    CN_TRY(path_allowed(ctx, path));
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    memcpy(slab.ptr, path.ptr, path.len);
    ((char *)slab.ptr)[path.len] = '\0';
    cn_status status = os_file_open(slab.ptr, flags, out, ctx->run.error);
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
    // The engine's own not-found status never reaches the host.
    if (status == CN_ERR_NOT_FOUND) return base_error_set(ctx->run.error, CN_ERR_IO, 0, "no file has this path");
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
    cn_status status = opened_allowed(ctx, handle, IO_FS_READ);
    if (status == CN_OK) status = os_file_size(handle, &size);
    if (status != CN_OK) {
        os_file_close(handle);
        return status;
    }
    *opened = (struct io_path_file){.file = handle, .size = size};
    *out = (struct io_source){
        .read = file_read, .read_at = file_read_at, .size = file_size, .close = file_close, .ctx = opened};
    return CN_OK;
}

/* A sink's state: the granted directory, the staged file, the final name and the write position. Nothing is published
 * before finish(true), which publishes with a rename that never replaces an existing name. */
struct io_sink_file {
    os_dir *dir;
    os_file *file;
    struct base_error *error;
    uint64_t pos;
    uint32_t name_len;
    char name[OS_DIR_NAME_BYTES];
    char staged[IO_STAGED_NAME_BYTES];
};
static_assert(sizeof(struct io_sink_file) <= IO_FILE_BYTES);

/* A random name in the granted directory; the exclusive create below refuses a name that exists. */
static cn_status staged_name(char *out)
{
    static const char prefix[] = ".cn-stage-";
    static const char suffix[] = ".partial";
    uint8_t random[8];
    CN_TRY(os_random(random, sizeof random));
    memcpy(out, prefix, sizeof prefix - 1);
    for (uint32_t i = 0; i < sizeof random; i++) {
        out[sizeof prefix - 1 + 2 * i] = "0123456789abcdef"[random[i] >> 4];
        out[sizeof prefix - 1 + 2 * i + 1] = "0123456789abcdef"[random[i] & 15];
    }
    memcpy(out + sizeof prefix - 1 + 16, suffix, sizeof suffix);
    return CN_OK;
}

/* Splits path at its last separator: the directory is copied into a slab, and the final name into the sink's state. */
static cn_status split_path(struct exec_ctx *ctx, cn_slice path, struct io_sink_file *sink, mem_slab *dir_slab,
                            bool *has_dir)
{
    uint64_t cut = path.len;
    while (cut > 0 && !os_path_sep((char)path.ptr[cut - 1])) cut--;
    const uint64_t name_at = cut;
    const uint64_t name_len = path.len - name_at;
    if (name_len == 0 || name_len >= sizeof sink->name || (name_len == 1 && path.ptr[name_at] == '.') ||
        (name_len == 2 && path.ptr[name_at] == '.' && path.ptr[name_at + 1] == '.'))
        return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, "file name is not a path");
    memcpy(sink->name, path.ptr + name_at, name_len);
    sink->name[name_len] = '\0';
    sink->name_len = (uint32_t)name_len;
    *has_dir = cut > 0;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, dir_slab));
    memcpy(dir_slab->ptr, path.ptr, cut);
    ((char *)dir_slab->ptr)[cut] = '\0';
    return CN_OK;
}

static cn_status sink_write(void *ctx, const uint8_t *src, uint32_t n)
{
    struct io_sink_file *sink = ctx;
    while (n > 0) {
        const uint32_t step = n < IO_PATH_CHUNK ? n : IO_PATH_CHUNK;
        CN_TRY(os_file_write_at(sink->file, sink->pos, src, step));
        sink->pos += step;
        src += step;
        n -= step;
    }
    return CN_OK;
}

static cn_status sink_finish(void *ctx, bool commit)
{
    struct io_sink_file *sink = ctx;
    cn_status status = CN_OK;
    bool published = false;
    if (commit) {
        status = os_file_sync(sink->file);
        if (status == CN_OK) status = os_dir_publish(sink->dir, sink->file, sink->name, &published);
        if (status == CN_ERR_FILE_EXISTS && !published)
            status = base_error_set(sink->error, CN_ERR_FILE_ACCESS_DENIED, 0, "the file exists; it is not replaced");
    }
    // Closed first: Windows does not remove a file that is still open.
    os_file_close(sink->file);
    if (!commit || (status != CN_OK && !published)) (void)os_dir_remove(sink->dir, sink->staged);
    os_dir_close(sink->dir);
    return status;
}

cn_status io_sink_open_path(struct exec_ctx *ctx, cn_slice path, struct io_file *file, struct io_sink *out)
{
    CN_TRY(path_allowed(ctx, path));
    struct io_sink_file *sink = (struct io_sink_file *)(void *)file->state;
    *sink = (struct io_sink_file){.error = ctx->run.error};
    mem_slab dir_slab;
    bool has_dir = false;
    CN_TRY(split_path(ctx, path, sink, &dir_slab, &has_dir));
    cn_status status = os_dir_open(has_dir ? dir_slab.ptr : ".", &sink->dir, ctx->run.error);
    mem_slab_put(ctx->run.runtime, ctx->run.account, dir_slab);
    if (status == CN_ERR_NOT_FOUND) return base_error_set(ctx->run.error, CN_ERR_IO, 0, "no directory has this path");
    CN_TRY(status);
    os_file_id existing;
    if (os_dir_entry_identity(sink->dir, sink->name, &existing) == CN_OK) {
        os_dir_close(sink->dir);
        return denied(ctx, 0, "the file exists; it is not replaced");
    }
    status = staged_name(sink->staged);
    if (status == CN_OK)
        status = os_dir_create_file(sink->dir, sink->staged, OS_WRITE | OS_CREATE_NEW, &sink->file, ctx->run.error);
    if (status != CN_OK) {
        os_dir_close(sink->dir);
        // The staged name is the writer's own: the error names the file the statement asked for.
        return base_error_set(ctx->run.error, status, 0,
                              status == CN_ERR_FILE_ACCESS_DENIED ? "the file's directory does not allow writing"
                                                                  : "the file could not be created in its directory");
    }
    status = opened_allowed(ctx, sink->file, IO_FS_WRITE);
    if (status != CN_OK) {
        os_file_close(sink->file);
        (void)os_dir_remove(sink->dir, sink->staged);
        os_dir_close(sink->dir);
        return status;
    }
    *out = (struct io_sink){.write = sink_write, .finish = sink_finish, .ctx = sink};
    return CN_OK;
}

static bool path_ends(cn_slice path, uint64_t *len, const char *ext)
{
    const uint64_t n = strlen(ext);
    if (*len < n) return false;
    for (uint64_t i = 0; i < n; i++) {
        uint8_t c = path.ptr[*len - n + i];
        if ((c >= 'A' && c <= 'Z' ? c + 32 : c) != (uint8_t)ext[i]) return false;
    }
    *len -= n;
    return true;
}

cn_status io_path_format_check(struct exec_ctx *ctx, cn_slice path)
{
    static const char *const formats[][2] = {
        {".tsv", "tsv"},         {".jsonl", "jsonl"},      {".ndjson", "jsonl"},       {".json", "json"},
        {".parquet", "parquet"}, {".nt", "ntriples"},      {".nq", "nquads"},          {".ttl", "turtle"},
        {".trig", "trig"},       {".arrow", "arrow_file"}, {".feather", "arrow_file"}, {".arrows", "arrow_stream"},
        {".graphml", "graphml"}, {".rdf", "rdfxml"},       {".jsonld", "jsonld"}};
    uint64_t len = path.len;
    if (!path_ends(path, &len, ".gz")) (void)path_ends(path, &len, ".zst");
    for (uint32_t i = 0; i < sizeof formats / sizeof formats[0]; i++) {
        uint64_t rest = len;
        if (!path_ends(path, &rest, formats[i][0])) continue;
        char message[160];
        (void)snprintf(message, sizeof message,
                       "the file name ends in %s: give format: '%s', or format: 'csv' to treat it as CSV",
                       formats[i][0], formats[i][1]);
        return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, message);
    }
    return CN_OK;
}
