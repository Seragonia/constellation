/* Private to os/ on Linux and macOS: the process-wide state kept in os_runtime.c and the helpers the os files share. */
#ifndef CN_OS_INTERNAL_H
#define CN_OS_INTERNAL_H

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

typedef int os_code;                          /* an errno */
enum : os_code { OS_ERR_DIRECTORY = EISDIR }; /* a directory where a file is wanted */

#include "os_shared.h"

enum {
    OS_PATH_BYTES = 32768,
    OS_NAME_BYTES = 255,
    OS_MOUNTS = 64,      /* Linux: mount points along one path the walk keeps */
    OS_DIR_BUFFER = 960, /* macOS: listed entries not yet returned, at least one entry of the longest name */
};

struct os_file {
    int fd;
    uint32_t align; /* transfer alignment of a file that takes asynchronous requests */
    bool direct;
    bool async; /* takes os_io_submit: direct and temp files */
    bool temp;  /* unlinked at creation, so never synced */
};

struct os_dir {
    int fd;
#ifdef __APPLE__
    uint32_t at, len; /* the unread part of buffer */
    alignas(8) uint8_t buffer[OS_DIR_BUFFER];
#endif
};

struct os_thread_slot {
    pthread_t thread;
    bool running;
    void *stack;        /* the mapping: guard pages, then the stack */
    uint64_t stack_map; /* its length */
    void (*entry)(void *);
    void *arg;
    _Atomic uint32_t start_state;
    struct os_counter_block counters; /* kept after the thread ends, so a reader never sees a dead stack */
};

#ifndef __APPLE__
/* A mount point that is a prefix of the path being walked, and whether its file system is local. */
struct os_mount {
    uint32_t len;
    bool local;
};
#endif

struct os_path_slot {
    pthread_mutex_t lock;
    char path[2][OS_PATH_BYTES];
    char link[OS_PATH_BYTES];
#ifndef __APPLE__
    char table[4096]; /* the mount table, read a piece at a time */
    struct os_mount mounts[OS_MOUNTS];
    uint32_t mount_count;
#endif
};

struct os_state {
    struct os_file files[OS_POOL_SLOTS];
    struct os_pool file_pool;
    struct os_dir dirs[OS_POOL_SLOTS];
    struct os_pool dir_pool;
    struct os_block_source source;
    _Atomic(const struct os_block_source *) source_set; /* &source while one is set */
    struct os_thread_slot threads[OS_THREADS_MAX];
    struct os_counter_block host_counters;
    struct os_path_slot paths[OS_PATH_SLOTS];
    /* The completion queue: finished requests wait here for os_io_collect. */
    pthread_mutex_t queue_lock;
    pthread_cond_t queue_ready;
    os_io *queue_head, *queue_tail;
    uint32_t wakes; /* wake tokens not yet taken, under queue_lock */
    /* Taken shared around every descriptor's open and its store in a pool slot, exclusive across fork. */
    pthread_rwlock_t fork_lock;
    pthread_once_t fork_once;
    pthread_once_t term_once;
    bool term_saved;
    _Atomic bool cap_taken;
    _Atomic bool claimed; /* os_runtime_claim holds the process's mark */
    int mark;             /* the descriptor that is the mark, while claimed */
    _Atomic uint32_t faults;
    _Atomic uint64_t fault_write_from;
    _Atomic uint64_t fault_write_to;
};

extern struct os_state os_state;

/* Error classes: os_io_status for data transfers and syncs, os_open_status for names and opens; err is an errno. */
cn_status os_io_status(int err);
cn_status os_open_status(int err);

struct os_path_slot *os_path_slot_take(void);
void os_path_slot_give(struct os_path_slot *slot);

/* What the walk opens the last component with. */
struct os_open_request {
    int flags;         /* open flags, O_NOFOLLOW and O_CLOEXEC added by the walk */
    mode_t mode;       /* for O_CREAT */
    bool follow_last;  /* a link there is followed; else CN_ERR_FILE_ACCESS_DENIED */
    bool unlink;       /* a created file loses its name at once (a temp file) */
    bool probe;        /* only the identity is wanted: the last component is stat-ed, never opened */
    struct stat *stat; /* with probe: filled */
};

/* Resolves utf8_path by the local walk and opens its last component as req asks; *out is the descriptor. *os_err is
 * the errno on failure. A caller that keeps the descriptor holds the fork lock shared from before the call until the
 * descriptor is in its pool slot. */
cn_status os_path_open(const char *utf8_path, const struct os_open_request *req, int *out, int *os_err);
/* The same for the first len bytes of utf8_path. */
cn_status os_path_open_len(const char *utf8_path, size_t len, const struct os_open_request *req, int *out, int *os_err);

/* Checks that name is one path component; CN_ERR_ARGUMENT otherwise. Unless listed, the name must also be one a
 * Windows path reaches, so a database directory moves between systems with every name intact. */
cn_status os_name_check(const char *name, bool listed);

cn_status os_fd_canonical(int fd, char *out, uint32_t cap);
cn_status os_fd_under(int fd, const char *dir, uint32_t len, bool *under);
cn_status os_fd_identity(int fd, os_file_id *out);
void os_stat_identity(const struct stat *st, os_file_id *out);

/* Puts an opened descriptor into file, a pool object taken before the open. Never fails on POSIX. */
void os_file_adopt(os_file *file, int fd, uint32_t flags, bool direct);
/* CN_ERR_FILE_ACCESS_DENIED when fd is a directory, *os_err then OS_ERR_DIRECTORY, or with regular anything but a
 * regular file. */
cn_status os_fd_kind(int fd, bool regular, int *os_err);
int os_fd_sync(int fd, bool directory);
/* Takes the flock that flags ask for on fd's open file description; CN_ERR_LOCKED when another holds it. */
cn_status os_fd_lock(int fd, uint32_t flags, int *os_err);

/* The fork handlers, installed once before the first descriptor is opened. */
void os_fork_guard(void);

#endif
