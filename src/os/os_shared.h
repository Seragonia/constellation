/* Private to os/: what the Windows and the POSIX os_internal.h share. */
#ifndef CN_OS_SHARED_H
#define CN_OS_SHARED_H

#include "os.h"

enum {
    OS_POOL_SLOTS = 64, /* objects in place per pool, and per block the OS gives once they are taken */
    OS_THREADS_MAX = 256,
    OS_RANKS = OS_RANK_IO_POOL,
    OS_PATH_SLOTS = 2,
};

/* The largest file on every OS: the largest NTFS file on 4 KiB clusters. */
enum : uint64_t { OS_FILE_MAX = ((uint64_t)1 << 44) - 65536 };

/* Whether a transfer of len bytes at offset stays inside the largest file. Windows reads offsets such as
 * 0xFFFFFFFFFFFFFFFE as "the file pointer", so nothing past it may reach ReadFile or WriteFile. */
static inline bool os_io_in_range(uint64_t offset, uint32_t len)
{
    return offset <= OS_FILE_MAX && len <= OS_FILE_MAX - offset;
}

/* Failures the real OS cannot be made to produce on demand, armed by tests; each armed bit fails the next call at its
 * site once. Nothing outside the tests arms them. */
enum os_fault : uint32_t {
    OS_FAULT_PORT_POST = 1,        /* Windows: PostQueuedCompletionStatus */
    OS_FAULT_PORT_ADD = 2,         /* Windows: CreateIoCompletionPort for a file */
    OS_FAULT_DIR_FLUSH = 4,        /* the directory flush of os_dir_publish */
    OS_FAULT_SNAPSHOT = 8,         /* the thread listing of os_thread_count */
    OS_FAULT_LONG_NAME = 16,       /* a final path longer than the path buffers */
    OS_FAULT_REMOTE = 32,          /* a volume or mount that reports a remote file system */
    OS_FAULT_ODD_LINK = 64,        /* Windows: a link target at an odd offset in the reparse data */
    OS_FAULT_LINK_SWAP = 128,      /* a link that replaced the last component after its probe */
    OS_FAULT_WRITE = 256,          /* an asynchronous write in the armed range, refused before any byte is written */
    OS_FAULT_SYNC = 512,           /* a file sync failing after the writes it covers reached the OS */
    OS_FAULT_FS_OTHER = 1024,      /* a file system that proves no new name durable, in os_file_create_durable */
    OS_FAULT_PARENT_DENIED = 2048, /* the parent directory refusing os_file_create_durable's flush for access */
    OS_FAULT_LOCK = 4096,          /* POSIX: a lock the kernel has no room to record (ENOLCK) */
};

enum os_call_kind : uint8_t {
    OS_CALL_READ,
    OS_CALL_WRITE,
    OS_CALL_SYNC,
    OS_CALL_SUBMIT,
    OS_CALL_COLLECT,
    OS_CALL_PARK,
    OS_CALL_WAKE,
    OS_CALL_OTHER,
};

struct os_counter_block {
    _Atomic uint64_t calls[8];
    _Atomic uint64_t lock_waits[OS_RANKS];
    _Atomic uint64_t lock_wait_ns[OS_RANKS];
};

enum : uint32_t { OS_THREAD_STARTING = 1, OS_THREAD_READY = 2, OS_THREAD_FAILED = 3 };

/* A pool of fixed-size objects: a block in place, then a block per 64 more, from the pool source while one is set
 * (os_pool_source), else from the OS and kept until the process ends, so open files and directories have no fixed
 * count. */
struct os_pool_block {
    _Atomic uint64_t used;
    _Atomic(struct os_pool_block *) next;
    uint8_t *slots;
    bool sourced; /* from the pool source, given back when the source is removed */
};
struct os_pool {
    struct os_pool_block first;
    uint32_t size;
};

struct os_thread_local {
    struct os_counter_block *counters; /* the engine thread's block; nullptr on host threads */
    uint32_t held_ranks;               /* bit r set while a mutex of rank r is held */
    uint32_t held_latches;             /* bit r set while a latch of rank r is held */
    uint8_t latch_count[OS_RANK_SPACE_MAP_LATCH + 1];
    uint32_t slot; /* the engine thread's index */
};

extern thread_local struct os_thread_local os_tls;

/* Whether fault was armed, which disarms it. Any thread. */
bool os_fault(enum os_fault fault);

/* Counts one OS call of kind on the calling thread's block. Any thread. */
void os_count(enum os_call_kind kind);

/* A free object of the pool, its bytes as the last user left them; nullptr only when there is no memory for another
 * block. */
void *os_pool_take(struct os_pool *pool);
void os_pool_give(struct os_pool *pool, void *object);

/* A pool block straight from the OS, and back to it. Per OS. */
struct os_pool_block *os_block_alloc(uint64_t bytes);
void os_block_free(struct os_pool_block *block, uint64_t bytes);
/* Whether a forked child gets a copy of the whole pages at base. False when the OS refuses the change. Per OS. */
bool os_mem_inherit(void *base, uint64_t bytes, bool inherit);

/* Sets *err to code, the reason with the path when there is one, and the OS error. Returns code. */
cn_status os_error_set(struct base_error *err, cn_status code, os_code os_err, const char *utf8_path);

#endif
