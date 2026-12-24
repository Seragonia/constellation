/* Conformance cases shared by unit_os and unit_os_sim: each row runs against the real layer and against os_sim, with
 * the same expected status and follow-up state. A row that needs a fault or a crash which only one side can make says
 * so in side. The including file defines the side hooks declared below, then calls os_case_run_all. */
#ifndef CN_OS_CASES_H
#define CN_OS_CASES_H

#include "cn_test.h"
#include "os.h"

#include <stdlib.h>
#include <string.h>

enum { OS_CASE_PATH = 1024, OS_CASE_LONG = 3 * 32768 + 64 };

/* OS_CASE_WIN32: Win32 path rules, NTFS name lengths, share modes and the completion port, which os_sim models and
 * the POSIX layer does not have. */
enum os_case_side : uint8_t { OS_CASE_BOTH, OS_CASE_SIM_ONLY, OS_CASE_WIN32 };

enum os_case_fault : uint8_t {
    OS_CASE_DIR_FLUSH,         /* the directory flush of the next publish fails with CN_ERR_IO */
    OS_CASE_DIR_FLUSH_DROP,    /* ... drops what it was to write */
    OS_CASE_DIR_FLUSH_PARTIAL, /* ... writes part of it */
    OS_CASE_SYNC_LIE,          /* the next sync returns CN_OK and writes nothing */
    OS_CASE_PORT_ADD,          /* the next OS_DIRECT or OS_TEMP open cannot join the completion port */
    OS_CASE_SNAPSHOT,          /* the next os_thread_count cannot list threads */
    OS_CASE_CAP_REFUSED,       /* the next os_process_cap_set finds no job object */
    OS_CASE_PROBE_REPLACE,     /* after the next probe, another program renames a new file over the name */
    OS_CASE_OPEN_REPLACE,      /* during the next open's walk, another program renames a link over the last name */
};

struct os_case_ctx {
    char parent[OS_CASE_PATH]; /* where the row's own directory is made */
    char root[OS_CASE_PATH];   /* the row's own directory, holding sub\big and big */
    char path[OS_CASE_PATH];
    os_dir *dir; /* held on root */
    os_file *file;
    os_dir *extra[8];
    os_file *files[64];
    uint64_t value;
    bool published;
};

struct os_case {
    const char *what;
    enum os_case_side side;
    cn_status (*run)(const struct os_case *row, struct os_case_ctx *ctx); /* setup and the operation */
    const char *arg;
    uint32_t flags;
    cn_status expected;
    bool (*after)(const struct os_case *row, struct os_case_ctx *ctx); /* the follow-up state, or nullptr */
};

/* Side hooks. */
static bool os_case_simulated(void);
/* A fresh machine or scratch area for row. parent receives the directory in which rows create their own directory. */
static void os_case_parent(uint32_t row, char parent[OS_CASE_PATH]);
/* Arms fault. A row that needs a fault which one side cannot make runs only on the other. */
static void os_case_arm(enum os_case_fault fault);
static void os_case_disarm(void);
/* A simulated power cut that keeps only what was made durable. */
static void os_case_crash(void);
/* A symbolic link at path to target, made as a directory link when directory is set. */
static bool os_case_link(const char *path, const char *target, bool directory);

/* The separator of the side's paths: os_sim follows NTFS on every host. */
static char os_case_sep(void)
{
    return os_case_simulated() ? '\\' : OS_SEP[0];
}

/* rest under root, unless it is absolute; the rows write Win32 separators, which a POSIX path reads as name bytes. */
static const char *os_case_at(struct os_case_ctx *ctx, const char *rest)
{
    bool absolute = (rest[0] != 0 && rest[1] == ':') || (rest[0] == '\\' && rest[1] == '\\');
    size_t used = absolute ? 0 : (size_t)snprintf(ctx->path, sizeof(ctx->path), "%s%c", ctx->root, os_case_sep());
    for (size_t i = 0; rest[i] != 0 && used + 1 < sizeof(ctx->path); i++)
        ctx->path[used++] = rest[i] == '\\' ? os_case_sep() : rest[i];
    ctx->path[used] = 0;
    return ctx->path;
}

/* Writes count copies of the UTF-8 character unit into out. */
static void os_case_repeat(char *out, const char *unit, uint32_t count)
{
    size_t len = strlen(unit);
    for (uint32_t i = 0; i < count; i++) memcpy(out + i * len, unit, len);
    out[count * len] = 0;
}

/* Generic operations on arg. */
static cn_status os_case_identity(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_file_id id;
    return os_path_identity(os_case_at(ctx, row->arg), &id);
}

static cn_status os_case_open(const struct os_case *row, struct os_case_ctx *ctx)
{
    return os_file_open(os_case_at(ctx, row->arg), row->flags, &ctx->file, nullptr);
}

static cn_status os_case_dir_open(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_dir *dir = nullptr;
    cn_status status = os_dir_open(os_case_at(ctx, row->arg), &dir, nullptr);
    os_dir_close(dir);
    return status;
}

static cn_status os_case_create_in(const struct os_case *row, struct os_case_ctx *ctx)
{
    return os_dir_create_file(ctx->dir, row->arg, row->flags, &ctx->file, nullptr);
}

static cn_status os_case_open_in(const struct os_case *row, struct os_case_ctx *ctx)
{
    return os_dir_open_file(ctx->dir, row->arg, row->flags, &ctx->file, nullptr);
}

static cn_status os_case_entry(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_file_id id;
    return os_dir_entry_identity(ctx->dir, row->arg, &id);
}

static cn_status os_case_remove(const struct os_case *row, struct os_case_ctx *ctx)
{
    return os_dir_remove(ctx->dir, row->arg);
}

static cn_status os_case_open_dir(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_dir *dir = nullptr;
    cn_status status = os_dir_open_dir(ctx->dir, row->arg, &dir);
    os_dir_close(dir);
    return status;
}

static cn_status os_case_create_dir(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_dir *dir = nullptr;
    cn_status status = os_dir_create_dir(ctx->dir, row->arg, &dir, nullptr);
    os_dir_close(dir);
    return status;
}

/* Follow-ups. */
static bool os_case_gone(const char *path)
{
    os_file_id id;
    return os_path_identity(path, &id) == CN_ERR_NOT_FOUND;
}

static bool os_case_arg_gone(const struct os_case *row, struct os_case_ctx *ctx)
{
    return os_case_gone(os_case_at(ctx, row->arg));
}

static bool os_case_big_there(const struct os_case *row, struct os_case_ctx *ctx)
{
    (void)row;
    os_file_id id;
    return os_path_identity(os_case_at(ctx, "big"), &id) == CN_OK;
}

/* Names and paths. */
static cn_status os_case_long_name(const struct os_case *row, struct os_case_ctx *ctx)
{
    static char name[OS_CASE_LONG];
    os_case_repeat(name, row->arg, row->flags);
    return os_dir_create_file(ctx->dir, name, OS_WRITE, &ctx->file, nullptr);
}

/* The long name is listed whole into the smallest buffer that os_dir_next takes, and is found again by its full
 * path. */
static bool os_case_long_listed(const struct os_case *row, struct os_case_ctx *ctx)
{
    static char name[OS_CASE_LONG], listed[OS_DIR_NAME_BYTES], path[OS_CASE_LONG];
    os_case_repeat(name, row->arg, row->flags);
    bool is_dir = false, seen = false;
    for (cn_status next = os_dir_next(ctx->dir, true, listed, sizeof(listed), &is_dir); next == CN_OK;
         next = os_dir_next(ctx->dir, false, listed, sizeof(listed), &is_dir))
        seen |= strcmp(listed, name) == 0;
    snprintf(path, sizeof(path), "%s%c%s", ctx->root, os_case_sep(), name);
    os_file_id id;
    return seen && os_path_identity(path, &id) == CN_OK;
}

/* A path of exactly flags UTF-16 units, padded with separators, that names big. */
static cn_status os_case_long_path(const struct os_case *row, struct os_case_ctx *ctx)
{
    static char path[OS_CASE_LONG];
    size_t root = strlen(ctx->root);
    size_t pad = row->flags - root - strlen("big");
    memcpy(path, ctx->root, root);
    memset(path + root, os_case_sep(), pad);
    memcpy(path + root + pad, "big", 4);
    os_file_id id;
    return os_path_identity(path, &id);
}

/* A path that climbs out of 200 missing directories back to big. */
static cn_status os_case_climb(const struct os_case *row, struct os_case_ctx *ctx)
{
    (void)row;
    static char path[OS_CASE_LONG];
    size_t used = (size_t)snprintf(path, sizeof(path), "%s", ctx->root);
    char sep = os_case_sep();
    for (int i = 0; i < 200; i++) used += (size_t)snprintf(path + used, sizeof(path) - used, "%cx%c..", sep, sep);
    snprintf(path + used, sizeof(path) - used, "%cbig", sep);
    os_file_id id;
    return os_path_identity(path, &id);
}

/* Pools: every slot is taken first, so a full pool answers before the name is looked at. */
static cn_status os_case_dirs_full(const struct os_case *row, struct os_case_ctx *ctx)
{
    for (uint32_t i = 0; i < 7; i++)
        if (os_dir_open(ctx->root, &ctx->extra[i], nullptr) != CN_OK) return CN_ERR_INTERNAL;
    switch (row->flags) {
    case 0: return os_case_open_dir(row, ctx);
    case 1: return os_case_dir_open(row, ctx);
    default: return os_case_create_dir(row, ctx);
    }
}

static cn_status os_case_files_full(const struct os_case *row, struct os_case_ctx *ctx)
{
    for (uint32_t i = 0; i < 64; i++)
        if (os_file_open(os_case_at(ctx, "big"), OS_READ, &ctx->files[i], nullptr) != CN_OK) return CN_ERR_INTERNAL;
    switch (row->flags) {
    case 0: return os_file_open(os_case_at(ctx, row->arg), OS_READ, &ctx->file, nullptr);
    case 1: return os_dir_open_file(ctx->dir, row->arg, OS_READ, &ctx->file, nullptr);
    default: return os_dir_create_file(ctx->dir, row->arg, OS_WRITE, &ctx->file, nullptr);
    }
}

/* Publish: a file created in root as "stage" is renamed to arg. */
static cn_status os_case_publish(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (os_dir_create_file(ctx->dir, "stage", OS_WRITE, &ctx->file, nullptr) != CN_OK) return CN_ERR_INTERNAL;
    if (row->flags != 0) os_case_arm((enum os_case_fault)(row->flags - 1));
    return os_dir_publish(ctx->dir, ctx->file, row->arg, &ctx->published);
}

static cn_status os_case_publish_opened(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (os_dir_open_file(ctx->dir, "big", OS_WRITE, &ctx->file, nullptr) != CN_OK) return CN_ERR_INTERNAL;
    return os_dir_publish(ctx->dir, ctx->file, row->arg, &ctx->published);
}

/* The published name is listed exactly as given, and the staged one is not. */
static bool os_case_listed_as(const struct os_case *row, struct os_case_ctx *ctx)
{
    char name[OS_DIR_NAME_BYTES];
    bool is_dir = false, as_given = false, stage = false;
    for (cn_status next = os_dir_next(ctx->dir, true, name, sizeof(name), &is_dir); next == CN_OK;
         next = os_dir_next(ctx->dir, false, name, sizeof(name), &is_dir)) {
        as_given |= strcmp(name, row->arg) == 0;
        stage |= strcmp(name, "stage") == 0 && strcmp(row->arg, "stage") != 0;
    }
    return ctx->published && as_given && !stage;
}

static bool os_case_not_published(const struct os_case *row, struct os_case_ctx *ctx)
{
    return !ctx->published && os_case_arg_gone(row, ctx);
}

/* The rename stands although the flush failed. */
static bool os_case_renamed(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_file_id id;
    return ctx->published && os_dir_entry_identity(ctx->dir, row->arg, &id) == CN_OK;
}

/* After a power cut, the name that the flush did not write is gone. */
static bool os_case_lost_at_crash(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_file_close(ctx->file);
    ctx->file = nullptr;
    os_case_crash();
    return os_case_arg_gone(row, ctx) && os_case_big_there(row, ctx);
}

/* os_file_create_durable on a new file under the fault in flags. */
static cn_status os_case_create_durable(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (os_dir_create_file(ctx->dir, row->arg, OS_WRITE, &ctx->file, nullptr) != CN_OK) return CN_ERR_INTERNAL;
    os_case_arm((enum os_case_fault)row->flags);
    bool verified = true;
    return os_file_create_durable(ctx->file, os_case_at(ctx, row->arg), &verified);
}

/* A file the crash took, then made durable under the path of a file that survived: the dead handle fails first. */
static cn_status os_case_durable_dead(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (os_dir_create_file(ctx->dir, row->arg, OS_WRITE, &ctx->file, nullptr) != CN_OK) return CN_ERR_INTERNAL;
    os_case_crash();
    bool verified = true;
    return os_file_create_durable(ctx->file, os_case_at(ctx, "big"), &verified);
}

/* Faults the real OS can produce. */
static cn_status os_case_port_open(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_case_arm(OS_CASE_PORT_ADD);
    return os_case_open(row, ctx);
}

static cn_status os_case_thread_count(const struct os_case *row, struct os_case_ctx *ctx)
{
    (void)row;
    os_case_arm(OS_CASE_SNAPSHOT);
    ctx->value = os_thread_count();
    return CN_OK;
}

static bool os_case_counted_none(const struct os_case *row, struct os_case_ctx *ctx)
{
    (void)row;
    return ctx->value == 0 && os_thread_count() >= 1;
}

static cn_status os_case_cap_refused(const struct os_case *row, struct os_case_ctx *ctx)
{
    (void)row;
    (void)ctx;
    os_case_arm(OS_CASE_CAP_REFUSED);
    return os_process_cap_set((uint64_t)1 << 40);
}

/* A refused cap is not taken, so it can be set again. */
static bool os_case_cap_free(const struct os_case *row, struct os_case_ctx *ctx)
{
    (void)row;
    (void)ctx;
    return os_process_cap_set((uint64_t)1 << 40) == CN_OK;
}

/* Sharing: a handle opened with the flags in arg is held, then the same file is opened with flags. A temp file is
 * new. */
static cn_status os_case_second_open(const struct os_case *row, struct os_case_ctx *ctx)
{
    uint32_t first = (uint32_t)strtoul(row->arg, nullptr, 10);
    const char *name = (first & OS_TEMP) != 0 ? "t.tmp" : "big";
    if (os_file_open(os_case_at(ctx, name), first, &ctx->files[0], nullptr) != CN_OK) return CN_ERR_INTERNAL;
    return os_file_open(os_case_at(ctx, name), row->flags, &ctx->file, nullptr);
}

/* One call on a handle opened with flags. arg says which call. */
static cn_status os_case_handle_call(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (os_file_open(os_case_at(ctx, "big"), row->flags, &ctx->file, nullptr) != CN_OK) return CN_ERR_INTERNAL;
    uint8_t one[1] = {0};
    uint32_t got = 0;
    switch (row->arg[0]) {
    case 'r': return os_file_resize(ctx->file, strtoull(row->arg + 1, nullptr, 10));
    case 's': return os_file_sync(ctx->file);
    case 'w': return os_file_write_at(ctx->file, strtoull(row->arg + 1, nullptr, 10), one, 1);
    default: {
        cn_status status = os_file_read_at(ctx->file, strtoull(row->arg + 1, nullptr, 10), one, 1, &got);
        return status == CN_OK && got != 0 ? CN_ERR_INTERNAL : status;
    }
    }
}

/* One byte is read ('r') or written ('w') at the offset after the first letter of arg, through the port of a temp
 * file. */
static cn_status os_case_async(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (os_file_open(os_case_at(ctx, "t.tmp"), OS_READ | OS_WRITE | OS_TEMP, &ctx->file, nullptr) != CN_OK)
        return CN_ERR_INTERNAL;
    static uint8_t one[1] = {0x5A};
    uint8_t kind = row->arg[0] == 'r' ? OS_IO_READ : OS_IO_WRITE;
    os_io req = {.file = ctx->file, .offset = strtoull(row->arg + 1, nullptr, 10), .buf = one, .len = 1, .op = kind};
    os_io *batch = &req, *done = nullptr;
    if (os_io_submit(&batch, 1) != CN_OK) return CN_ERR_INTERNAL;
    uint32_t got = 0;
    while (got == 0) got = os_io_collect(&done, 1, UINT32_MAX);
    return got == 1 ? req.status : CN_ERR_INTERNAL;
}

static cn_status os_case_remove_held(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (row->flags == 0) {
        if (os_file_open(os_case_at(ctx, row->arg), OS_READ, &ctx->file, nullptr) != CN_OK) return CN_ERR_INTERNAL;
        return os_dir_remove(ctx->dir, row->arg);
    }
    if (os_dir_open(os_case_at(ctx, "sub"), &ctx->extra[0], nullptr) != CN_OK) return CN_ERR_INTERNAL;
    if (os_dir_remove(ctx->extra[0], "big") != CN_OK) return CN_ERR_INTERNAL;
    return os_dir_remove(ctx->dir, "sub");
}

/* A file held only for its lock: no share mode binds a handle without data or delete access, so the name can go. */
static cn_status os_case_remove_lock_held(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (os_file_open(os_case_at(ctx, row->arg), OS_LOCK_EXCLUSIVE, &ctx->file, nullptr) != CN_OK)
        return CN_ERR_INTERNAL;
    return os_dir_remove(ctx->dir, row->arg);
}

/* A link to arg is listed as a directory exactly when flags makes it a directory link. */
static cn_status os_case_link_listed(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (!os_case_link(os_case_at(ctx, "link"), row->arg, row->flags != 0)) return CN_ERR_INTERNAL;
    char name[OS_DIR_NAME_BYTES];
    bool is_dir = false;
    for (cn_status next = os_dir_next(ctx->dir, true, name, sizeof(name), &is_dir); next == CN_OK;
         next = os_dir_next(ctx->dir, false, name, sizeof(name), &is_dir))
        if (strcmp(name, "link") == 0) return is_dir == (row->flags != 0) ? CN_OK : CN_ERR_INTERNAL;
    return CN_ERR_NOT_FOUND;
}

/* A name that another program replaces between a probe and an open: never one that an engine handle holds without
 * delete sharing. */
static cn_status os_case_replace_held(const struct os_case *row, struct os_case_ctx *ctx)
{
    if (os_file_open(os_case_at(ctx, row->arg), OS_READ, &ctx->file, nullptr) != CN_OK) return CN_ERR_INTERNAL;
    os_case_arm((enum os_case_fault)row->flags);
    if (row->flags == OS_CASE_OPEN_REPLACE)
        return os_file_open(os_case_at(ctx, row->arg), OS_READ, &ctx->files[0], nullptr);
    os_file_id id;
    return os_path_identity(os_case_at(ctx, row->arg), &id);
}

static bool os_case_still_held(const struct os_case *row, struct os_case_ctx *ctx)
{
    os_file_id named, held;
    return os_path_identity(os_case_at(ctx, row->arg), &named) == CN_OK &&
           os_file_identity(ctx->file, &held) == CN_OK && memcmp(&named, &held, sizeof(named)) == 0;
}

/* A temp file closed with a write in flight: its name goes at the close, and the request still completes. */
static cn_status os_case_temp_inflight(const struct os_case *row, struct os_case_ctx *ctx)
{
    static alignas(4096) uint8_t page[4096];
    if (os_file_open(os_case_at(ctx, row->arg), OS_READ | OS_WRITE | OS_TEMP, &ctx->file, nullptr) != CN_OK)
        return CN_ERR_INTERNAL;
    os_io req = {.file = ctx->file, .offset = 0, .buf = page, .len = sizeof(page), .op = OS_IO_WRITE};
    os_io *batch = &req, *done = nullptr;
    if (os_io_submit(&batch, 1) != CN_OK) return CN_ERR_INTERNAL;
    os_file_close(ctx->file);
    ctx->file = nullptr;
    os_file_id id;
    cn_status status = os_path_identity(os_case_at(ctx, row->arg), &id);
    uint32_t got = 0;
    while (got == 0) got = os_io_collect(&done, 1, UINT32_MAX);
    return got == 1 ? status : CN_ERR_INTERNAL;
}

#define OS_CASE_ID(what, path, expected)        {what, OS_CASE_BOTH, os_case_identity, path, 0, expected, nullptr}
#define OS_CASE_WIN32_ID(what, path, expected)  {what, OS_CASE_WIN32, os_case_identity, path, 0, expected, nullptr}
#define OS_CASE_NAME(what, run, name, expected) {what, OS_CASE_BOTH, run, name, OS_WRITE, expected, nullptr}

static const struct os_case os_cases[] = {
    // Win32 path parsing of trailing dots, spaces, separators and devices.
    OS_CASE_ID("plain path", "sub\\big", CN_OK),
    OS_CASE_WIN32_ID("upper case", "sub\\BIG", CN_OK),
    OS_CASE_ID("slash separator", "sub/big", CN_OK),
    OS_CASE_ID("doubled separator", "sub\\\\big", CN_OK),
    OS_CASE_ID("dot components", "sub\\.\\.\\big", CN_OK),
    OS_CASE_WIN32_ID("inner name loses one trailing dot", "sub.\\big", CN_OK),
    OS_CASE_ID("inner name ending in two dots keeps them", "sub..\\big", CN_ERR_NOT_FOUND),
    OS_CASE_ID("inner name of three dots", "...\\big", CN_ERR_NOT_FOUND),
    OS_CASE_ID("inner name keeps a trailing space", "sub \\big", CN_ERR_NOT_FOUND),
    OS_CASE_ID("inner dot then space", "sub. \\big", CN_ERR_NOT_FOUND),
    OS_CASE_WIN32_ID("last name loses dots and spaces", "sub\\big. . ", CN_OK),
    OS_CASE_ID("inner name keeps dots and spaces before a separator", "sub\\big. . \\", CN_ERR_NOT_FOUND),
    OS_CASE_ID("dot after a file", "sub\\big\\.", CN_OK),
    OS_CASE_ID("dot dot over a missing name", "sub\\x\\..\\big", CN_OK),
    OS_CASE_ID("a file as a directory", "big\\x", CN_ERR_NOT_FOUND),
    OS_CASE_ID("missing directory", "nodir\\x", CN_ERR_NOT_FOUND),
    OS_CASE_WIN32_ID("nul device", "sub\\nul", CN_ERR_NOT_LOCAL),
    OS_CASE_WIN32_ID("nul device with dots and spaces", "sub\\NUL . ", CN_ERR_NOT_LOCAL),
    OS_CASE_WIN32_ID("nul device with a colon", "sub\\nul:", CN_ERR_NOT_LOCAL),
    OS_CASE_ID("nul as a directory", "sub\\nul\\x", CN_ERR_NOT_FOUND),
    // Windows before 11 takes con in a full path for the device, so only the simulated machine has one answer.
    {"con is a plain name in a full path", OS_CASE_SIM_ONLY, os_case_identity, "sub\\con", 0, CN_ERR_NOT_FOUND,
     nullptr},
    {"con with a colon", OS_CASE_SIM_ONLY, os_case_identity, "sub\\con:", 0, CN_ERR_ARGUMENT, nullptr},
    OS_CASE_WIN32_ID("stream name", "sub\\big:", CN_ERR_ARGUMENT),
    OS_CASE_WIN32_ID("default data stream", "sub\\big::$DATA", CN_ERR_ARGUMENT),
    OS_CASE_WIN32_ID("colon after a missing directory", "nodir\\f:s", CN_ERR_ARGUMENT),
    {"colon in a create after a missing directory", OS_CASE_WIN32, os_case_open, "nodir\\f:s", OS_WRITE | OS_CREATE_NEW,
     CN_ERR_ARGUMENT, nullptr},
    {"colon in a directory open", OS_CASE_WIN32, os_case_dir_open, "nodir\\a:b", 0, CN_ERR_ARGUMENT, nullptr},
    OS_CASE_WIN32_ID("drive-relative path", "C:zz_os_case_missing", CN_ERR_NOT_FOUND),
    OS_CASE_WIN32_ID("UNC path", "\\\\server\\share\\x", CN_ERR_NOT_LOCAL),
    {"path climbing out of 200 missing directories", OS_CASE_BOTH, os_case_climb, "", 0, CN_OK, nullptr},
    {"path of 32,766 units", OS_CASE_BOTH, os_case_long_path, "", 32766, CN_OK, nullptr},
    {"path of 32,767 units", OS_CASE_WIN32, os_case_long_path, "", 32767, CN_ERR_ARGUMENT, nullptr},
    // Name limits count UTF-16 units, not bytes.
    {"name of 255 two-byte characters", OS_CASE_WIN32, os_case_long_name, "\xC3\xA9", 255, CN_OK, os_case_long_listed},
    {"name of 256 two-byte characters", OS_CASE_BOTH, os_case_long_name, "\xC3\xA9", 256, CN_ERR_ARGUMENT, nullptr},
    {"name of 255 three-byte characters", OS_CASE_WIN32, os_case_long_name, "\xE4\xB8\xAD", 255, CN_OK,
     os_case_long_listed},
    {"name of 256 three-byte characters", OS_CASE_BOTH, os_case_long_name, "\xE4\xB8\xAD", 256, CN_ERR_ARGUMENT,
     nullptr},
    // Directory-relative names.
    OS_CASE_NAME("create a name ending in a dot", os_case_create_in, "x.", CN_ERR_ARGUMENT),
    OS_CASE_NAME("create a name ending in a space", os_case_create_in, "x ", CN_ERR_ARGUMENT),
    OS_CASE_NAME("create a device name", os_case_create_in, "con", CN_ERR_ARGUMENT),
    OS_CASE_NAME("create a device name with an extension", os_case_create_in, "lpt1.log", CN_ERR_ARGUMENT),
    OS_CASE_NAME("create a stream name", os_case_create_in, "a:b", CN_ERR_ARGUMENT),
    OS_CASE_NAME("create two components", os_case_create_in, "sub\\x", CN_ERR_ARGUMENT),
    OS_CASE_NAME("create dot", os_case_create_in, ".", CN_ERR_ARGUMENT),
    OS_CASE_NAME("create an existing name", os_case_create_in, "big", CN_ERR_FILE_EXISTS),
    {"create an existing name in another case", OS_CASE_WIN32, os_case_create_in, "BIG", OS_WRITE, CN_ERR_FILE_EXISTS,
     nullptr},
    OS_CASE_NAME("open a missing name", os_case_open_in, "missing", CN_ERR_NOT_FOUND),
    OS_CASE_NAME("open a directory as a file", os_case_open_in, "sub", CN_ERR_FILE_ACCESS_DENIED),
    {"look up a name ending in a dot", OS_CASE_BOTH, os_case_entry, "x.", 0, CN_ERR_NOT_FOUND, nullptr},
    {"remove a name ending in a dot", OS_CASE_BOTH, os_case_remove, "x.", 0, CN_ERR_NOT_FOUND, nullptr},
    {"remove a directory with an entry", OS_CASE_BOTH, os_case_remove, "sub", 0, CN_ERR_BUSY, nullptr},
    {"open a file as a directory", OS_CASE_BOTH, os_case_open_dir, "big", 0, CN_ERR_ARGUMENT, nullptr},
    {"open a missing directory", OS_CASE_BOTH, os_case_open_dir, "missing", 0, CN_ERR_NOT_FOUND, nullptr},
    {"open a file path as a directory", OS_CASE_BOTH, os_case_dir_open, "big", 0, CN_ERR_ARGUMENT, nullptr},
    {"open a directory path as a file", OS_CASE_BOTH, os_case_open, "sub", OS_READ, CN_ERR_FILE_ACCESS_DENIED, nullptr},
    // The simulation's fixed pools answer first.
    {"full directory pool, missing directory", OS_CASE_SIM_ONLY, os_case_dirs_full, "missing", 0, CN_ERR_BUSY, nullptr},
    {"full directory pool, bad name", OS_CASE_SIM_ONLY, os_case_dirs_full, "x.", 0, CN_ERR_BUSY, nullptr},
    {"full directory pool, missing path", OS_CASE_SIM_ONLY, os_case_dirs_full, "missing", 1, CN_ERR_BUSY, nullptr},
    {"full directory pool, file path", OS_CASE_SIM_ONLY, os_case_dirs_full, "big", 1, CN_ERR_BUSY, nullptr},
    {"full directory pool, existing new directory", OS_CASE_SIM_ONLY, os_case_dirs_full, "sub", 2, CN_ERR_BUSY,
     nullptr},
    {"full file pool, missing path", OS_CASE_SIM_ONLY, os_case_files_full, "missing", 0, CN_ERR_BUSY, nullptr},
    {"full file pool, missing name", OS_CASE_SIM_ONLY, os_case_files_full, "missing", 1, CN_ERR_BUSY, nullptr},
    {"full file pool, bad new name", OS_CASE_SIM_ONLY, os_case_files_full, "x.", 2, CN_ERR_BUSY, nullptr},
    // Publish.
    {"publish under its own name", OS_CASE_BOTH, os_case_publish, "stage", 0, CN_OK, os_case_listed_as},
    {"publish under its own name in another case", OS_CASE_BOTH, os_case_publish, "STAGE", 0, CN_OK, os_case_listed_as},
    {"publish under a new name", OS_CASE_BOTH, os_case_publish, "final", 0, CN_OK, os_case_listed_as},
    {"publish over an existing name", OS_CASE_BOTH, os_case_publish, "big", 0, CN_ERR_FILE_EXISTS, os_case_big_there},
    {"publish under a bad name", OS_CASE_BOTH, os_case_publish, "x.", 0, CN_ERR_ARGUMENT, os_case_not_published},
    {"publish a file opened without delete access", OS_CASE_WIN32, os_case_publish_opened, "final", 0,
     CN_ERR_FILE_ACCESS_DENIED, os_case_not_published},
    {"publish whose directory flush fails", OS_CASE_BOTH, os_case_publish, "final", OS_CASE_DIR_FLUSH + 1, CN_ERR_IO,
     os_case_renamed},
    {"publish whose directory flush drops", OS_CASE_SIM_ONLY, os_case_publish, "final", OS_CASE_DIR_FLUSH_DROP + 1,
     CN_ERR_IO, os_case_lost_at_crash},
    {"publish whose directory flush is partial", OS_CASE_SIM_ONLY, os_case_publish, "final",
     OS_CASE_DIR_FLUSH_PARTIAL + 1, CN_ERR_IO, os_case_lost_at_crash},
    {"publish whose directory flush lies", OS_CASE_SIM_ONLY, os_case_publish, "final", OS_CASE_SYNC_LIE + 1, CN_OK,
     os_case_lost_at_crash},
    {"create durable whose sync lies", OS_CASE_SIM_ONLY, os_case_create_durable, "fresh", OS_CASE_SYNC_LIE, CN_OK,
     os_case_lost_at_crash},
    {"create durable on a handle from before a crash", OS_CASE_SIM_ONLY, os_case_durable_dead, "fresh", 0, CN_ERR_IO,
     nullptr},
    // Faults the real OS can produce.
    {"direct create that cannot join the port", OS_CASE_WIN32, os_case_port_open, "d.db",
     OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, CN_ERR_IO, os_case_arg_gone},
    {"temp create that cannot join the port", OS_CASE_WIN32, os_case_port_open, "t.tmp", OS_READ | OS_WRITE | OS_TEMP,
     CN_ERR_IO, os_case_arg_gone},
    {"direct open that cannot join the port", OS_CASE_WIN32, os_case_port_open, "big", OS_READ | OS_DIRECT, CN_ERR_IO,
     os_case_big_there},
    {"thread count that cannot list threads", OS_CASE_BOTH, os_case_thread_count, "", 0, CN_OK, os_case_counted_none},
    {"process cap without a job object", OS_CASE_SIM_ONLY, os_case_cap_refused, "", 0, CN_ERR_UNSUPPORTED,
     os_case_cap_free},
    // Sharing.
    {"exclusive lock without data access, then a reader", OS_CASE_BOTH, os_case_second_open, "64", OS_READ, CN_OK,
     nullptr},
    {"reader, then an exclusive lock without data access", OS_CASE_BOTH, os_case_second_open, "1", OS_LOCK_EXCLUSIVE,
     CN_OK, nullptr},
    {"reader, then a writer under a shared lock", OS_CASE_BOTH, os_case_second_open, "1", OS_WRITE | OS_LOCK_SHARED,
     CN_OK, nullptr},
    {"writer under a shared lock, then a reader under one", OS_CASE_BOTH, os_case_second_open, "34",
     OS_READ | OS_LOCK_SHARED, CN_ERR_LOCKED, nullptr},
    {"exclusive reader, then a reader", OS_CASE_WIN32, os_case_second_open, "65", OS_READ, CN_ERR_LOCKED, nullptr},
    {"temp file, then a reader", OS_CASE_WIN32, os_case_second_open, "9", OS_READ, CN_ERR_LOCKED, nullptr},
    {"resize on a read-only handle", OS_CASE_BOTH, os_case_handle_call, "r4096", OS_READ, CN_ERR_IO, nullptr},
    {"sync on a read-only handle", OS_CASE_WIN32, os_case_handle_call, "s", OS_READ, CN_ERR_IO, nullptr},
    {"write on a read-only handle", OS_CASE_BOTH, os_case_handle_call, "w0", OS_READ, CN_ERR_IO, nullptr},
    {"read on a write-only handle", OS_CASE_BOTH, os_case_handle_call, "x0", OS_WRITE, CN_ERR_IO, nullptr},
    {"remove an open file", OS_CASE_WIN32, os_case_remove_held, "big", 0, CN_ERR_LOCKED, os_case_big_there},
    {"remove an empty directory held open", OS_CASE_WIN32, os_case_remove_held, "", 1, CN_ERR_LOCKED, nullptr},
    {"remove a file held for its lock only", OS_CASE_BOTH, os_case_remove_lock_held, "big", 0, CN_OK, os_case_arg_gone},
    // Links.
    {"list a directory link", OS_CASE_WIN32, os_case_link_listed, "sub", 1, CN_OK, nullptr},
    {"list a file link", OS_CASE_BOTH, os_case_link_listed, "big", 0, CN_OK, nullptr},
    {"replace a held name after its probe", OS_CASE_SIM_ONLY, os_case_replace_held, "big", OS_CASE_PROBE_REPLACE, CN_OK,
     os_case_still_held},
    {"replace a held name during an open", OS_CASE_SIM_ONLY, os_case_replace_held, "big", OS_CASE_OPEN_REPLACE, CN_OK,
     os_case_still_held},
    {"temp file closed with a write in flight", OS_CASE_BOTH, os_case_temp_inflight, "t.tmp", 0, CN_ERR_NOT_FOUND,
     nullptr},
    // The largest file on NTFS is 2^44 - 64 KiB.
    {"resize past the largest file", OS_CASE_BOTH, os_case_handle_call, "r17592185978881", OS_READ | OS_WRITE,
     CN_ERR_IO, nullptr},
    {"resize past the largest offset", OS_CASE_BOTH, os_case_handle_call, "r9223372036854775808", OS_READ | OS_WRITE,
     CN_ERR_ARGUMENT, nullptr},
    {"read far past the end", OS_CASE_BOTH, os_case_handle_call, "x8796093022208", OS_READ, CN_OK, nullptr},
    // Offsets past the largest file are refused before Windows sees them, which takes -2 as the file pointer. A byte
    // ending at the largest file needs that much space, which the test disk does not have.
    {"read ending at the largest file", OS_CASE_BOTH, os_case_handle_call, "x17592185978879", OS_READ, CN_OK, nullptr},
    {"read past the largest file", OS_CASE_BOTH, os_case_handle_call, "x17592185978880", OS_READ, CN_ERR_IO, nullptr},
    {"read past the largest offset", OS_CASE_BOTH, os_case_handle_call, "x9223372036854775807", OS_READ, CN_ERR_IO,
     nullptr},
    {"read at 2^63", OS_CASE_BOTH, os_case_handle_call, "x9223372036854775808", OS_READ, CN_ERR_IO, nullptr},
    {"read at the file pointer offset", OS_CASE_BOTH, os_case_handle_call, "x18446744073709551614", OS_READ, CN_ERR_IO,
     nullptr},
    {"write ending at the largest file", OS_CASE_WIN32, os_case_handle_call, "w17592185978879", OS_READ | OS_WRITE,
     CN_ERR_DISK_FULL, nullptr},
    {"write past the largest file", OS_CASE_BOTH, os_case_handle_call, "w17592185978880", OS_READ | OS_WRITE, CN_ERR_IO,
     nullptr},
    {"write at 2^63", OS_CASE_BOTH, os_case_handle_call, "w9223372036854775808", OS_READ | OS_WRITE, CN_ERR_IO,
     nullptr},
    {"write at the file pointer offset", OS_CASE_BOTH, os_case_handle_call, "w18446744073709551614", OS_READ | OS_WRITE,
     CN_ERR_IO, nullptr},
    {"async read ending at the largest file", OS_CASE_BOTH, os_case_async, "r17592185978879", 0,
     CN_ERR_CORRUPT_TRUNCATED, nullptr},
    {"async read past the largest file", OS_CASE_BOTH, os_case_async, "r17592185978880", 0, CN_ERR_IO, nullptr},
    {"async read at 2^63", OS_CASE_BOTH, os_case_async, "r9223372036854775808", 0, CN_ERR_IO, nullptr},
    {"async read at the file pointer offset", OS_CASE_BOTH, os_case_async, "r18446744073709551614", 0, CN_ERR_IO,
     nullptr},
    {"async write ending at the largest file", OS_CASE_WIN32, os_case_async, "w17592185978879", 0, CN_ERR_DISK_FULL,
     nullptr},
    {"async write past the largest file", OS_CASE_BOTH, os_case_async, "w17592185978880", 0, CN_ERR_IO, nullptr},
    {"async write at 2^63", OS_CASE_BOTH, os_case_async, "w9223372036854775808", 0, CN_ERR_IO, nullptr},
    {"async write at the file pointer offset", OS_CASE_BOTH, os_case_async, "w18446744073709551614", 0, CN_ERR_IO,
     nullptr},
};

/* Opens parent, creates the directory of the row in it with sub\big and big, and makes those names durable. */
static bool os_case_begin(uint32_t index, struct os_case_ctx *ctx)
{
    char name[32];
    os_case_parent(index, ctx->parent);
    snprintf(name, sizeof(name), "case%u", index);
    size_t len = strlen(ctx->parent);
    const char sep[2] = {os_case_sep(), 0};
    snprintf(ctx->root, sizeof(ctx->root), "%s%s%s", ctx->parent, ctx->parent[len - 1] == sep[0] ? "" : sep, name);
    os_dir *top = nullptr, *sub = nullptr;
    os_file *file = nullptr;
    bool verified = false;
    bool ok =
        os_dir_open(ctx->parent, &top, nullptr) == CN_OK && os_dir_create_dir(top, name, &ctx->dir, nullptr) == CN_OK;
    os_dir_close(top);
    ok = ok && os_dir_create_dir(ctx->dir, "sub", &sub, nullptr) == CN_OK;
    ok = ok && os_dir_create_file(sub, "big", OS_WRITE, &file, nullptr) == CN_OK;
    os_file_close(file);
    os_dir_close(sub);
    file = nullptr;
    ok = ok && os_dir_create_file(ctx->dir, "big", OS_WRITE, &file, nullptr) == CN_OK;
    ok = ok && os_file_create_durable(file, os_case_at(ctx, "big"), &verified) == CN_OK;
    os_file_close(file);
    return ok;
}

/* Removes every entry inside dir, subdirectories emptied first. */
static bool os_case_empty(const os_dir *dir)
{
    char name[OS_DIR_NAME_BYTES];
    bool is_dir = false;
    cn_status status;
    while ((status = os_dir_next(dir, true, name, sizeof(name), &is_dir)) == CN_OK) {
        os_dir *sub = nullptr;
        bool ok = !is_dir || os_dir_open_dir(dir, name, &sub) != CN_OK || os_case_empty(sub);
        os_dir_close(sub);
        if (!ok || os_dir_remove(dir, name) != CN_OK) return false;
    }
    return status == CN_EOF;
}

static bool os_case_end(uint32_t index, struct os_case_ctx *ctx)
{
    os_case_disarm();
    os_file_close(ctx->file);
    for (uint32_t i = 0; i < 64; i++) os_file_close(ctx->files[i]);
    for (uint32_t i = 0; i < 8; i++) os_dir_close(ctx->extra[i]);
    // A crash killed the handles, and the fresh machine of the next row has nothing left to clean.
    if (!os_case_empty(ctx->dir)) {
        os_dir_close(ctx->dir);
        return os_case_simulated();
    }
    os_dir_close(ctx->dir);
    char name[32];
    snprintf(name, sizeof(name), "case%u", index);
    os_dir *top = nullptr;
    bool ok = os_dir_open(ctx->parent, &top, nullptr) == CN_OK && os_dir_remove(top, name) == CN_OK;
    os_dir_close(top);
    return ok;
}

/* Runs every row this side can run. */
static void os_case_run_all(int *failed)
{
    for (uint32_t i = 0; i < sizeof(os_cases) / sizeof(os_cases[0]); i++) {
        const struct os_case *row = &os_cases[i];
        if (row->side == OS_CASE_SIM_ONLY && !os_case_simulated()) continue;
#ifndef _WIN32
        if (row->side == OS_CASE_WIN32 && !os_case_simulated()) continue;
#endif
        static struct os_case_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));
        if (!os_case_begin(i, &ctx)) {
            printf("  case %u (%s): setup failed\n", i, row->what);
            *failed = 1;
            return;
        }
        cn_status got = row->run(row, &ctx);
        bool after = got == row->expected && (row->after == nullptr || row->after(row, &ctx));
        if (got != row->expected || !after) {
            printf("  case %u (%s): status %u, expected %u%s\n", i, row->what, got, row->expected,
                   got == row->expected ? ", follow-up state wrong" : "");
            *failed = 1;
        }
        if (!os_case_end(i, &ctx)) {
            printf("  case %u (%s): cleanup failed\n", i, row->what);
            *failed = 1;
            return;
        }
    }
}

#endif
