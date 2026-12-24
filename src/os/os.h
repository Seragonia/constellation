/* os.h is layer 1. No function in it allocates from the heap. */
#ifndef CN_OS_H
#define CN_OS_H

#include "base.h"

typedef struct os_file os_file; /* opaque, from a pool that grows by 64 as files open */
typedef struct os_dir os_dir;   /* an open directory, from a pool that grows by 64 */
typedef struct {
    uint8_t bytes[24];
} os_file_id; /* volume + file identity */

enum os_open_flags : uint32_t {
    OS_READ = 1,
    OS_WRITE = 2,
    OS_CREATE_NEW = 4,
    OS_TEMP = 8,
    OS_DIRECT = 16,
    OS_LOCK_SHARED = 32,
    OS_LOCK_EXCLUSIVE = 64,
    OS_NO_FOLLOW = 128,
    /* With OS_READ alone: a file that a statement names. Anything but a regular file on disk is refused with
     * CN_ERR_FILE_ACCESS_DENIED before a byte is read, and no error message holds the path. CN_ERR_LOCKED while a
     * database writer holds the file, in any process. */
    OS_REGULAR = 256,
    /* Database writer: denies read access, which every database open needs, and allows a write-only log handle. */
    OS_LOCK_DATABASE = 512,
};

/* Every call that takes a path resolves it by the local walk and returns CN_ERR_NOT_LOCAL before any remote object is
 * touched. */
/* Does not open the file for data, so it works on a file that another handle holds exclusively. */
cn_status os_path_identity(const char *utf8_path, os_file_id *out);
cn_status os_file_open(const char *utf8_path, uint32_t flags, os_file **out, struct base_error *error);
void os_file_close(os_file *file); /* releases the lock last */
cn_status os_file_identity(os_file *file, os_file_id *out);
/* Whether the opened object lies below the directory whose canonical path is the len bytes of dir_canonical, compared
 * component by component; CN_ERR_ARGUMENT when those bytes are not UTF-8. */
cn_status os_file_under(os_file *file, const char *dir_canonical, uint32_t len, bool *under);
cn_status os_file_size(os_file *file, uint64_t *out);
cn_status os_file_resize(os_file *file, uint64_t new_size);
cn_status os_file_lock_range(os_file *file, uint32_t offset, uint32_t bytes);
cn_status os_temp_root(char *out, uint32_t cap);
cn_status os_file_sync(os_file *file); /* documented durable call; blocks the caller */
/* Only for an overwrite-safe file, after the fixed log run has been synced. Close the returned handle if it is distinct
 * from file. A failed reopen returns file and keeps the ordinary sync. */
os_file *os_file_log_writer(os_file *file);
/* The physical sector of a temp file is its logical one: no crash keeps it, so no write of it has to be whole. */
cn_status os_file_io_geometry(os_file *file, uint32_t *logical_sector, uint32_t *physical_sector, bool *direct);
/* Only true when overwriting an allocated block will never require new space. */
cn_status os_file_overwrite_ok(os_file *file, bool *safe);
/* Makes the new name durable; see "Durability rules". CN_ERR_ARGUMENT if utf8_path does not name file. */
cn_status os_file_create_durable(os_file *file, const char *utf8_path, bool *verified);
bool os_file_created_since_boot(os_file *file);
/* Synchronous positioned I/O on a buffered file, at most 65,536 bytes per call, only for the CLI's own files. A
 * transfer that would reach past 2^44 - 64 KiB, the largest NTFS file, fails with CN_ERR_IO, and so does a submitted
 * one. */
cn_status os_file_read_at(os_file *file, uint64_t offset, void *buf, uint32_t len, uint32_t *done);
cn_status os_file_write_at(os_file *file, uint64_t offset, const void *buf, uint32_t len);

/* Directory-relative operations, for files that statements create and for temp directories. None of them follows a link
 * in the name, and a name is one path component. */
cn_status os_dir_open(const char *utf8_dir, os_dir **out, struct base_error *error); /* pins the directory object */
cn_status os_dir_canonical(const os_dir *dir, char *out, uint32_t cap);
/* Exclusive create; CN_ERR_FILE_EXISTS if the name exists. Like os_dir_publish and os_dir_create_dir, it refuses
 * with CN_ERR_ARGUMENT a name that no Win32 path reaches: one that ends in a dot or a space, or a device name such
 * as NUL. */
cn_status os_dir_create_file(const os_dir *dir, const char *name, uint32_t flags, os_file **out,
                             struct base_error *error);
cn_status os_dir_open_file(const os_dir *dir, const char *name, uint32_t flags, os_file **out,
                           struct base_error *error);
cn_status os_dir_entry_identity(const os_dir *dir, const char *name, os_file_id *out); /* CN_ERR_NOT_FOUND if absent */
/* Publishes a staged file from os_dir_create_file, still open, under final_name, and flushes the directory so that the
 * new name is durable on return. It never replaces anything: an existing name fails with CN_ERR_FILE_EXISTS. *published
 * is true once the rename is done, even when the flush then fails; the new name then exists but is not yet durable. */
cn_status os_dir_publish(const os_dir *dir, os_file *staged, const char *final_name, bool *published);
/* Creates a directory that only its owner can open, pinned as by os_dir_open; CN_ERR_FILE_EXISTS if the name exists. */
cn_status os_dir_create_dir(const os_dir *parent, const char *name, os_dir **out, struct base_error *error);
cn_status os_dir_open_dir(const os_dir *parent, const char *name, os_dir **out);
/* One entry per call, "." and ".." skipped, from the first entry when restart; CN_EOF after the last. cap is at least
 * OS_DIR_NAME_BYTES, so every name fits. A name that is not valid UTF-16 has no UTF-8 form and is skipped, so every
 * listed name can be passed back to os_dir_remove and os_dir_entry_identity. The position lives in the handle: one
 * thread lists a given dir. */
enum : uint32_t { OS_DIR_NAME_BYTES = 766 }; /* 255 UTF-16 units as UTF-8, and the NUL */
cn_status os_dir_next(const os_dir *dir, bool restart, char *name, uint32_t cap, bool *is_dir);
/* Removes a file (even a read-only one), a link (never its target) or an empty directory that nobody holds open. The
 * name is gone on return, even while another handle that shares deletion keeps the file open. */
cn_status os_dir_remove(const os_dir *dir, const char *name);
void os_dir_close(os_dir *dir);

/* Asynchronous positioned I/O. The submitter owns each request object (01-memory.md charges one per worker to
 * ACC_FIXED), and the os layer keeps no pool. */
enum : uint8_t { OS_IO_READ = 1, OS_IO_WRITE = 2 };
typedef struct os_io {
    os_file *file;
    uint64_t offset;
    void *buf;
    uint32_t len;
    uint8_t op;       /* OS_IO_READ / OS_IO_WRITE */
    cn_status status; /* status and done_len are set at completion */
    uint32_t done_len;
    _Atomic uint32_t done;               /* 0 from submit; 1 (release) once complete has run, then unparked */
    void (*complete)(struct os_io *req); /* optional; the collector runs it before done is set; takes no latch */
    void *owner;                         /* the submitter's context for complete */
    uint8_t os_private[64];
} os_io; /* 128 bytes */
/* Hands every request to the OS and returns CN_OK. Each one comes back through os_io_collect, even one that the OS
 * refused at once. CN_ERR_IO, with no request handed over, when the completion port cannot be created. */
cn_status os_io_submit(os_io **reqs, uint32_t n);
/* Finishes up to cap completions into done. A wake token ends the wait, and so does a request that the OS refused while
 * the collector was blocked. A finished request that has a waiter may be reused at once, so only the single owner of a
 * request reads it through done. */
uint32_t os_io_collect(os_io **done, uint32_t cap, uint32_t timeout_ms); /* 0 when cap is 0 */
void os_io_wake(uint32_t worker); /* ends one blocked os_io_collect, also when the OS refuses the wake token */
uint32_t os_io_queue_depth(void); /* requests the backend can have in flight: QD_MAX, or N when synchronous */

/* Threads and waits. */
enum : uint32_t { OS_THREAD_HOST = UINT32_MAX };
cn_status os_thread_start(uint32_t index, void (*entry)(void *), void *arg, uint32_t stack_bytes);
void os_thread_join(uint32_t index);
/* The index with which the calling engine thread was started, or OS_THREAD_HOST. */
uint32_t os_thread_slot(void);
/* Returns at once if *addr != expected, which is checked atomically with the wait. It may also return early, so callers
 * recheck their condition. Traps while a latch is held, as do os_io_submit and os_io_collect. */
void os_park(_Atomic uint32_t *addr, uint32_t expected, uint32_t timeout_ms);
/* os_park inside a blocking latch acquire, which os_rank_enter has already checked: the latches held stay held. */
void os_park_latch(_Atomic uint32_t *addr, uint32_t expected);
void os_unpark_all(_Atomic uint32_t *addr);
/* Locks are taken only in increasing rank. The os mutexes, sch latches and gates use these ranks. */
enum os_lock_rank : uint8_t {
    OS_RANK_KEY_GUARD = 1,
    OS_RANK_FREEZE_GATE = 2,
    OS_RANK_TREE_LATCH = 3,
    OS_RANK_SPACE_MAP_LATCH = 4,
    OS_RANK_PAGE_TABLE_STRIPE = 5,
    OS_RANK_CLOCK = 6,
    OS_RANK_SM_STATE = 7,
    OS_RANK_COMMIT_QUEUE = 8,
    OS_RANK_TXN_TABLES = 9,
    OS_RANK_CKPT_SEQ = 10,
    OS_RANK_MEMORY_BUDGET = 11,
    OS_RANK_RUN_QUEUE = 12,
    OS_RANK_IO_POOL = 13,
};

typedef struct os_mutex {
    uint8_t bytes[64];
} os_mutex; /* keeps its lock rank */
void os_mutex_init(os_mutex *mutex, enum os_lock_rank rank);
void os_mutex_lock(os_mutex *mutex);
void os_mutex_unlock(os_mutex *mutex);
void os_mutex_deinit(os_mutex *mutex);
/* Latches of rank OS_RANK_KEY_GUARD to OS_RANK_SPACE_MAP_LATCH held by the calling thread, several per rank. A
 * blocking acquire traps when a mutex of its rank or above, or a latch above its rank, is held; a try acquire adds
 * no wait edge and only records. */
void os_rank_enter(enum os_lock_rank rank, bool blocking);
void os_rank_leave(enum os_lock_rank rank);
/* Bit r is set while the calling thread holds a mutex or latch of rank r. */
uint32_t os_rank_held(void);

/* Counters: one block per thread, written without a lock and summed on read. */
struct os_counters {
    uint64_t calls[8];
    uint64_t lock_waits[13];
    uint64_t lock_wait_ns[13];
}; /* 272 bytes */
void os_counter_lock_wait(enum os_lock_rank rank, uint64_t nanoseconds); /* called by the latches and gates of sch */
void os_counters_read(struct os_counters *sum);

/* Memory, time, entropy, process. */
cn_status os_mem_reserve(uint64_t bytes, void **base);
cn_status os_mem_commit(void *addr, uint64_t bytes); /* touched and counted on return */
void os_mem_release(void *base, uint64_t bytes);
uint64_t os_now_monotonic_ns(void);
uint64_t os_now_wall_ns(void);                /* since 1970-01-01 UTC */
cn_status os_random(void *buf, uint32_t len); /* OS entropy; failure aborts open */
uint32_t os_process_id(void);
cn_status os_process_memory(uint64_t *private_bytes, uint64_t *peak_bytes);
/* Can be set once: CN_ERR_ARGUMENT after a cap is in place, and CN_ERR_UNSUPPORTED where no enforceable cap exists. */
cn_status os_process_cap_set(uint64_t bytes);
/* The smallest memory cap a job object puts on the process, ours or one it was started in; CN_ERR_NOT_FOUND when none.
 */
cn_status os_process_cap_get(uint64_t *bytes);
/* The installed memory and number of physical cores for the defaults memory_limit and threads; read once. */
cn_status os_machine(uint64_t *physical_bytes, uint32_t *physical_cores);
uint32_t os_thread_count(void); /* threads of this process; 0 when the OS cannot list them */
/* Marks the process as running this copy of the engine, until os_runtime_release. CN_ERR_RUNTIME_MISMATCH when another
 * copy holds the mark. This copy may claim it again. */
cn_status os_runtime_claim(void);
/* Gives the mark back once the runtime of this copy has ended, so that a copy loaded later (a library unloaded and
 * loaded again) can claim it. */
void os_runtime_release(void);
/* Where the file and directory pools get a block once their objects in place are taken: from take, which returns
 * block_bytes of whole pages or nullptr when none can be had (the open then fails with CN_ERR_OS_COMMIT). The engine
 * runtime sets it at its start so the blocks count against its memory limit, and removes it (nullptr) at its end,
 * which gives back every block take gave; none may still hold an open file or directory. Without a source the OS
 * gives the blocks, kept until the process ends. Not concurrent with any open or close. */
struct os_block_source {
    void *(*take)(void *ctx);
    void (*give)(void *ctx, void *block);
    void *ctx;
    uint64_t block_bytes;
};
void os_pool_source(const struct os_block_source *source);

/* Standard streams and the terminal, used only by the CLI. */
cn_status os_std_write(uint8_t stream /* 1 out, 2 err */, const void *buf, uint32_t len);
cn_status os_std_read(void *buf, uint32_t cap, uint32_t *n); /* 0 bytes at end of input */
bool os_std_is_terminal(uint8_t stream);
cn_status os_term_raw(bool enabled); /* line editing; restored at exit and on signals */
uint32_t os_term_columns(void);      /* of the terminal at standard output, 0 when unknown */
/* The process setup of the CLI, done first in main. There are no error, fault, open-file or abort boxes. Each console
 * interrupt (Ctrl+C, Ctrl+Break) adds 1 to *interrupts instead of ending the process. SIGPIPE is ignored on POSIX. */
cn_status os_cli_init(_Atomic uint32_t *interrupts);
/* The directory for the CLI's own state, such as its history, created if missing: %LOCALAPPDATA%\constellation. */
cn_status os_state_dir(char *out, uint32_t cap);

/* The separator the engine puts between path components. */
#ifdef _WIN32
#define OS_SEP "\\"
#else
#define OS_SEP "/"
#endif
/* Whether a byte separates path components: Windows takes both slashes, POSIX only '/', where a backslash is part of
 * a name. Any thread. */
bool os_path_sep(char c);

#endif
