/* Private to os/: the process-wide state kept in os_runtime.c and the helpers the os files share. */
#ifndef CN_OS_INTERNAL_H
#define CN_OS_INTERNAL_H

#include "os.h"

#include <wchar.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <winternl.h>

enum {
    OS_POOL_SLOTS = 64, /* objects in place per pool, and per block the OS gives once they are taken */
    OS_THREADS_MAX = 256,
    OS_RANKS = OS_RANK_IO_POOL,
    OS_QD_MAX = 32,
    OS_PATH_SLOTS = 2,
    OS_PATH_CHARS = 32768,
    OS_REPARSE_BYTES = 16384,
    OS_NAME_CHARS = 255,
    OS_COLLECTORS = 8, /* threads that can wait in os_io_collect and still be alerted */
};

/* The largest NTFS file, measured on 4 KiB clusters. */
enum : uint64_t { OS_FILE_MAX = ((uint64_t)1 << 44) - 65536 };

/* Whether a transfer of len bytes at offset stays inside the largest file. Windows reads offsets such as
 * 0xFFFFFFFFFFFFFFFE as "the file pointer", so nothing past it may reach ReadFile or WriteFile. */
static inline bool os_io_in_range(uint64_t offset, uint32_t len)
{
    return offset <= OS_FILE_MAX && len <= OS_FILE_MAX - offset;
}

/* Failures the real OS cannot be made to produce on demand, armed by tests; each armed bit fails the next
 * call at its site once. Nothing outside the tests arms them. */
enum os_fault : uint32_t {
    OS_FAULT_PORT_POST = 1,   /* PostQueuedCompletionStatus */
    OS_FAULT_PORT_ADD = 2,    /* CreateIoCompletionPort for a file */
    OS_FAULT_DIR_FLUSH = 4,   /* the directory flush of os_dir_publish */
    OS_FAULT_SNAPSHOT = 8,    /* the thread snapshot of os_thread_count */
    OS_FAULT_LONG_NAME = 16,  /* a final path longer than OS_PATH_CHARS */
    OS_FAULT_REMOTE = 32,     /* a volume that reports a remote device */
    OS_FAULT_ODD_LINK = 64,   /* a link target at an odd offset in the reparse data */
    OS_FAULT_LINK_SWAP = 128, /* a link that replaced the last component after its probe */
    OS_FAULT_WRITE = 256,     /* an asynchronous write in the armed range, refused before any byte is written */
    OS_FAULT_SYNC = 512,      /* a file sync failing after the writes it covers reached the OS */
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

/* Completion keys on the one completion port. */
enum : uintptr_t { OS_KEY_FILE = 1, OS_KEY_WAKE = 2, OS_KEY_FAILED = 3 };

struct os_file {
    HANDLE handle;
    uint32_t align; /* transfer alignment of an overlapped file */
    bool direct;
    bool overlapped;
    bool write_through;
    bool temp; /* deleted on close, so never synced */
};

struct os_dir {
    HANDLE handle;
};

struct os_counter_block {
    _Atomic uint64_t calls[8];
    _Atomic uint64_t lock_waits[OS_RANKS];
    _Atomic uint64_t lock_wait_ns[OS_RANKS];
};

enum : uint32_t { OS_THREAD_STARTING = 1, OS_THREAD_READY = 2, OS_THREAD_FAILED = 3 };

struct os_thread_slot {
    HANDLE handle;
    void (*entry)(void *);
    void *arg;
    _Atomic uint32_t start_state;
    struct os_counter_block counters; /* kept after the thread ends, so a reader never sees a dead stack */
};

struct os_path_slot {
    SRWLOCK lock;
    wchar_t path[2][OS_PATH_CHARS];
    alignas(8) uint8_t reparse[OS_REPARSE_BYTES];
    wchar_t link[OS_REPARSE_BYTES / sizeof(wchar_t)]; /* a link target copied out of reparse, aligned */
};

/* A pool of fixed-size objects: a block in place, then blocks the OS gives as they fill, kept until the process ends,
 * so open files and directories have no fixed count. */
struct os_pool_block {
    _Atomic uint64_t used;
    _Atomic(struct os_pool_block *) next;
    uint8_t *slots;
};
struct os_pool {
    struct os_pool_block first;
    uint32_t size;
};

struct os_state {
    struct os_file files[OS_POOL_SLOTS];
    struct os_pool file_pool;
    struct os_dir dirs[OS_POOL_SLOTS];
    struct os_pool dir_pool;
    struct os_thread_slot threads[OS_THREADS_MAX];
    struct os_counter_block host_counters;
    struct os_path_slot paths[OS_PATH_SLOTS];
    INIT_ONCE port_once;
    HANDLE port;
    INIT_ONCE term_once;
    DWORD term_modes[2]; /* stdin and stdout console modes before raw mode */
    SRWLOCK refused_lock;
    os_io *refused;         /* requests the port could not take, for the next os_io_collect; under refused_lock */
    _Atomic bool cap_taken; /* os_process_cap_set ran or runs */
    _Atomic bool claimed;   /* os_runtime_claim holds the process's mark */
    HANDLE mark;            /* the named mutex that is the mark, while claimed */
    _Atomic DWORD collectors[OS_COLLECTORS]; /* ids of threads waiting in os_io_collect, 0 when free */
    _Atomic bool wake_pending;               /* a wake token the port could not take */
    _Atomic uint32_t faults;                 /* armed os_fault bits */
    _Atomic uint64_t fault_write_from;       /* OS_FAULT_WRITE takes a write starting in [from, to) */
    _Atomic uint64_t fault_write_to;
};

struct os_thread_local {
    struct os_counter_block *counters; /* the engine thread's block; nullptr on host threads */
    uint32_t held_ranks;               /* bit r set while a mutex of rank r is held */
    uint32_t held_latches;             /* bit r set while a latch of rank r is held */
    uint8_t latch_count[OS_RANK_SPACE_MAP_LATCH + 1];
    uint32_t slot; /* the engine thread's index */
};

extern struct os_state os_state;
extern thread_local struct os_thread_local os_tls;

/* True once for an armed fault, which it disarms. Any thread. */
bool os_fault(enum os_fault fault);

/* Counts one OS call of kind on the calling thread's block. Any thread. */
void os_count(enum os_call_kind kind);

/* The completion port, created on first use; nullptr if the OS refused it. Any thread. */
HANDLE os_port(void);

/* A free object of the pool, its bytes unset; nullptr only when the OS has no memory for another block. */
void *os_pool_take(struct os_pool *pool);
void os_pool_give(struct os_pool *pool, void *object);

/* Error classes: os_io_status for data transfers and syncs, os_open_status for names and opens. */
cn_status os_io_status(DWORD err);
cn_status os_open_status(DWORD err);
cn_status os_nt_status(NTSTATUS status, DWORD *err);

/* Sets *err to code with the path as message and the OS error. Returns code. */
cn_status os_error_set(struct base_error *err, cn_status code, DWORD os_err, const char *utf8_path);

/* A path scratch slot, held by one caller at a time. */
struct os_path_slot *os_path_slot_take(void);
void os_path_slot_give(struct os_path_slot *slot);

/* What NtCreateFile is asked for the last component of a path. */
struct os_open_request {
    ACCESS_MASK access;
    ULONG attributes;
    ULONG share;
    ULONG disposition;
    ULONG options;
    bool follow_last;
    const void *security; /* a self-relative security descriptor for a created object, or nullptr */
};

/* Opens one name relative to root (nullptr for an absolute NT name) without following a reparse point. */
NTSTATUS os_nt_open(HANDLE root, const wchar_t *name, size_t chars, const struct os_open_request *req, HANDLE *out);

/* Resolves utf8_path by the local walk and opens its last component as req asks. *os_err is the OS error on
 * failure. The caller closes *out. */
cn_status os_path_open(const char *utf8_path, const struct os_open_request *req, HANDLE *out, DWORD *os_err);

/* Checks that name is one path component and converts it into wide[OS_NAME_CHARS + 1], NUL-terminated;
 * CN_ERR_ARGUMENT otherwise. Unless listed, the name must also stay reachable by Win32 paths, as a new name must. */
cn_status os_name_convert(const char *name, bool listed, wchar_t *wide, size_t *chars);

/* Writes the final path of handle as UTF-8 into out[cap], NUL-terminated; CN_ERR_ARGUMENT when it does not fit. */
cn_status os_handle_canonical(HANDLE handle, char *out, uint32_t cap);
cn_status os_handle_under(HANDLE handle, const char *dir, uint32_t len, bool *under);
cn_status os_handle_identity(HANDLE handle, os_file_id *out);

/* Removes the name handle was opened by; the handle needs DELETE access. */
cn_status os_handle_dispose(HANDLE handle);

/* The NtCreateFile request for os_file_open flags. */
struct os_open_request os_file_request(uint32_t flags);

/* Puts an opened handle into file, a pool object taken before the open so a failed take creates nothing, and onto the
 * completion port when overlapped. On failure gives the object back; the caller still owns the handle. */
cn_status os_file_adopt(os_file *file, HANDLE handle, uint32_t flags, bool direct, os_file **out);

#endif
