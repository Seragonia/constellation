/* Files a statement names: the file-access setting, the grant table and the checks on the opened object. */
#include "exec.h"
#include "io_test.h"

static struct io_test path_test;
static struct io_grant path_grants[IO_GRANTS_MAX];

static void put_file(const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");
    if (file == nullptr) return;
    fwrite(text, 1, strlen(text), file);
    fclose(file);
}

/* CN_OK with the file's first byte in *first, or the open's status with the error's detail in *detail. */
static cn_status read_first(struct exec_ctx *ctx, const char *path, uint8_t *first, uint32_t *detail)
{
    struct io_file file;
    struct io_source source;
    uint32_t n = 0;
    *first = 0;
    base_error_set(ctx->run.error, CN_OK, 0, nullptr);
    cn_status status = io_source_open_path(ctx, (cn_slice){(const uint8_t *)path, strlen(path)}, &file, &source);
    *detail = ctx->run.error->detail;
    if (status != CN_OK) return status;
    status = source.read(source.ctx, first, 1, &n);
    source.close(source.ctx);
    return status;
}

CN_TEST(u_sec_fs_read_grants)
{
    struct io_test *test = &path_test;
    struct base_error error;
    struct io_fs fs;
    static char cwd[MAX_PATH], dir_a[MAX_PATH], dir_b[MAX_PATH], in_a[MAX_PATH], in_b[MAX_PATH], db[MAX_PATH], link[MAX_PATH],
        dotted[MAX_PATH], upper[MAX_PATH];
    uint8_t first = 0;
    uint32_t detail = 0;
    CN_CHECK(io_test_start(test, 0) == CN_OK);
    GetCurrentDirectoryA(MAX_PATH, cwd);
    snprintf(dir_a, sizeof dir_a, "%s\\fsg_a", cwd);
    snprintf(dir_b, sizeof dir_b, "%s\\fsg_b", cwd);
    snprintf(in_a, sizeof in_a, "%s\\x.csv", dir_a);
    snprintf(in_b, sizeof in_b, "%s\\y.csv", dir_b);
    snprintf(db, sizeof db, "%s\\db.bin", dir_b);
    snprintf(link, sizeof link, "%s\\db_link.csv", dir_a);
    snprintf(dotted, sizeof dotted, "%s\\..\\fsg_b\\y.csv", dir_a);
    snprintf(upper, sizeof upper, "%s\\FSG_A", cwd);
    CreateDirectoryA(dir_a, nullptr);
    CreateDirectoryA(dir_b, nullptr);
    put_file(in_a, "a,b\n");
    put_file(in_b, "y,z\n");
    put_file(db, "database");
    CN_CHECK(CreateHardLinkA(link, db, nullptr) != 0);
    struct exec_ctx ctx = {.run = test->base.ctx};
    ctx.run.error = &error;

    // No setting, and CN_FS_NONE: nothing opens.
    CN_CHECK(read_first(&ctx, in_a, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    io_fs_init(&fs, IO_FS_NONE, path_grants);
    ctx.fs = &fs;
    CN_CHECK(read_first(&ctx, in_a, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    io_fs_deinit(&fs);

    // CN_FS_ALL: any regular file, but never the database, by its own name or through a hard link, and no directory.
    io_fs_init(&fs, IO_FS_ALL, path_grants);
    CN_CHECK(os_path_identity(db, &fs.db_id) == CN_OK);
    CN_CHECK(read_first(&ctx, in_a, &first, &detail) == CN_OK && first == 'a');
    CN_CHECK(read_first(&ctx, in_b, &first, &detail) == CN_OK && first == 'y');
    CN_CHECK(read_first(&ctx, db, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED && detail == 1);
    CN_CHECK(read_first(&ctx, link, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED && detail == 1);
    CN_CHECK(read_first(&ctx, dir_a, &first, &detail) != CN_OK);
    CN_CHECK(io_path_check(&ctx, (cn_slice){(const uint8_t *)in_a, strlen(in_a)}, false) == CN_OK);
    CN_CHECK(io_path_check(&ctx, (cn_slice){(const uint8_t *)link, strlen(link)}, false) == CN_ERR_FILE_ACCESS_DENIED);
    io_fs_deinit(&fs);

    // CN_FS_GRANTED_ONLY: only under a directory granted for reading, judged on the opened file.
    io_fs_init(&fs, IO_FS_GRANTED_ONLY, path_grants);
    CN_CHECK(os_path_identity(db, &fs.db_id) == CN_OK);
    CN_CHECK(read_first(&ctx, in_a, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(io_fs_grant(&fs, dir_a, strlen(dir_a), 0, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(io_fs_grant(&fs, dir_a, strlen(dir_a), 4, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(io_fs_grant(&fs, in_a, strlen(in_a), IO_FS_READ, &error) != CN_OK);
    CN_CHECK(io_fs_grant(&fs, upper, strlen(upper), IO_FS_READ, &error) == CN_OK);
    CN_CHECK(io_fs_grant(&fs, dir_b, strlen(dir_b), IO_FS_WRITE, &error) == CN_OK);
    CN_CHECK(read_first(&ctx, in_a, &first, &detail) == CN_OK && first == 'a');
    CN_CHECK(read_first(&ctx, in_b, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(read_first(&ctx, dotted, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(read_first(&ctx, link, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED && detail == 1);
    io_fs_revoke_all(&fs);
    CN_CHECK(read_first(&ctx, in_a, &first, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    for (uint32_t i = 0; i < IO_GRANTS_MAX; i++)
        CN_CHECK(io_fs_grant(&fs, dir_a, strlen(dir_a), IO_FS_READ, &error) == CN_OK);
    CN_CHECK(io_fs_grant(&fs, dir_a, strlen(dir_a), IO_FS_READ, &error) == CN_ERR_MISUSE);
    CN_CHECK(read_first(&ctx, in_a, &first, &detail) == CN_OK && first == 'a');
    io_fs_deinit(&fs);

    DeleteFileA(link);
    DeleteFileA(db);
    DeleteFileA(in_a);
    DeleteFileA(in_b);
    RemoveDirectoryA(dir_a);
    RemoveDirectoryA(dir_b);
    io_test_stop(test);
}

/* CN_OK with the sink open, or the open's status with the error's detail in *detail. */
static cn_status open_sink(struct exec_ctx *ctx, const char *path, struct io_file *file, struct io_sink *sink,
                           uint32_t *detail)
{
    base_error_set(ctx->run.error, CN_OK, 0, nullptr);
    cn_status status = io_sink_open_path(ctx, (cn_slice){(const uint8_t *)path, strlen(path)}, file, sink);
    *detail = ctx->run.error->detail;
    return status;
}

CN_TEST(u_sec_fs_write_grants)
{
    struct io_test *test = &path_test;
    struct base_error error;
    struct io_fs fs;
    static char cwd[MAX_PATH], dir_w[MAX_PATH], dir_r[MAX_PATH], out_w[MAX_PATH], out_w2[MAX_PATH], out_r[MAX_PATH],
        out_all[MAX_PATH], db[MAX_PATH];
    struct io_file file;
    struct io_sink sink;
    uint32_t detail = 0;
    CN_CHECK(io_test_start(test, 0) == CN_OK);
    GetCurrentDirectoryA(MAX_PATH, cwd);
    snprintf(dir_w, sizeof dir_w, "%s\\fsw_w", cwd);
    snprintf(dir_r, sizeof dir_r, "%s\\fsw_r", cwd);
    snprintf(out_w, sizeof out_w, "%s\\reject.csv", dir_w);
    snprintf(out_w2, sizeof out_w2, "%s\\abort.csv", dir_w);
    snprintf(out_r, sizeof out_r, "%s\\reject.csv", dir_r);
    snprintf(out_all, sizeof out_all, "%s\\any.csv", dir_r);
    snprintf(db, sizeof db, "%s\\db.bin", dir_w);
    CreateDirectoryA(dir_w, nullptr);
    CreateDirectoryA(dir_r, nullptr);
    put_file(db, "database");
    struct exec_ctx ctx = {.run = test->base.ctx};
    ctx.run.error = &error;

    // No setting, and CN_FS_NONE: nothing is created.
    CN_CHECK(open_sink(&ctx, out_w, &file, &sink, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    io_fs_init(&fs, IO_FS_NONE, path_grants);
    ctx.fs = &fs;
    CN_CHECK(open_sink(&ctx, out_w, &file, &sink, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    io_fs_deinit(&fs);

    // CN_FS_GRANTED_ONLY: a write grant on dir_w; dir_r has only a read grant, so nothing is created there.
    io_fs_init(&fs, IO_FS_GRANTED_ONLY, path_grants);
    CN_CHECK(os_path_identity(db, &fs.db_id) == CN_OK);
    CN_CHECK(io_fs_grant(&fs, dir_w, strlen(dir_w), IO_FS_WRITE, &error) == CN_OK);
    CN_CHECK(io_fs_grant(&fs, dir_r, strlen(dir_r), IO_FS_READ, &error) == CN_OK);
    CN_CHECK(open_sink(&ctx, out_r, &file, &sink, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(io_path_check(&ctx, (cn_slice){(const uint8_t *)out_r, strlen(out_r)}, true) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(GetFileAttributesA(out_r) == INVALID_FILE_ATTRIBUTES);

    // Granted: the bytes written come back on commit, and the name is then taken.
    CN_CHECK(open_sink(&ctx, out_w, &file, &sink, &detail) == CN_OK);
    CN_CHECK(sink.write(sink.ctx, (const uint8_t *)"1,2\n", 4) == CN_OK);
    CN_CHECK(sink.finish(sink.ctx, true) == CN_OK);
    FILE *back = fopen(out_w, "rb");
    char text[16] = {0};
    CN_CHECK(back != nullptr && fread(text, 1, sizeof text - 1, back) == 4 && strcmp(text, "1,2\n") == 0);
    if (back != nullptr) fclose(back);
    CN_CHECK(open_sink(&ctx, out_w, &file, &sink, &detail) == CN_ERR_FILE_ACCESS_DENIED);

    // A discarded sink publishes nothing.
    CN_CHECK(open_sink(&ctx, out_w2, &file, &sink, &detail) == CN_OK);
    CN_CHECK(sink.write(sink.ctx, (const uint8_t *)"x\n", 2) == CN_OK);
    CN_CHECK(sink.finish(sink.ctx, false) == CN_OK);
    CN_CHECK(GetFileAttributesA(out_w2) == INVALID_FILE_ATTRIBUTES);

    // io_path_check for write leaves nothing behind, and the database file is never a sink.
    CN_CHECK(io_path_check(&ctx, (cn_slice){(const uint8_t *)out_w2, strlen(out_w2)}, true) == CN_OK);
    CN_CHECK(GetFileAttributesA(out_w2) == INVALID_FILE_ATTRIBUTES);
    CN_CHECK(open_sink(&ctx, db, &file, &sink, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    io_fs_deinit(&fs);

    // CN_FS_ALL: any directory, and still never the database.
    io_fs_init(&fs, IO_FS_ALL, path_grants);
    CN_CHECK(os_path_identity(db, &fs.db_id) == CN_OK);
    CN_CHECK(open_sink(&ctx, out_all, &file, &sink, &detail) == CN_OK);
    CN_CHECK(sink.finish(sink.ctx, true) == CN_OK);
    CN_CHECK(GetFileAttributesA(out_all) != INVALID_FILE_ATTRIBUTES);
    CN_CHECK(open_sink(&ctx, db, &file, &sink, &detail) == CN_ERR_FILE_ACCESS_DENIED);
    io_fs_deinit(&fs);

    DeleteFileA(out_w);
    DeleteFileA(out_all);
    DeleteFileA(db);
    RemoveDirectoryA(dir_w);
    RemoveDirectoryA(dir_r);
    io_test_stop(test);
}
