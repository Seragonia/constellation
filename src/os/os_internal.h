/* Private to os/ on Windows: the process-wide state kept in os_runtime.c and the helpers the os files share. */
#ifndef CN_OS_INTERNAL_H
#define CN_OS_INTERNAL_H

#include <wchar.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <winternl.h>

typedef DWORD os_code;
enum : os_code { OS_ERR_DIRECTORY = ERROR_DIRECTORY_NOT_SUPPORTED }; /* a directory where a file is wanted */

#include "os_shared.h"

enum {
    OS_QD_MAX = 32,
    OS_PATH_CHARS = 32768,
    OS_REPARSE_BYTES = 16384,
    OS_NAME_CHARS = 255,
    OS_COLLECTORS = 8, /* threads that can wait in os_io_collect and still be alerted */
};

/* Completion keys on the one completion port. */
enum : uintptr_t { OS_KEY_FILE = 1, OS_KEY_WAKE = 2, OS_KEY_FAILED = 3 };

struct os_file {
    HANDLE handle;
    uint32_t align; /* transfer alignment of an overlapped file */
    bool direct;
    bool overlapped;
    bool temp; /* deleted on close, so never synced */
};

struct os_dir {
    HANDLE handle;
};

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

extern struct os_state os_state;

/* The completion port, created on first use; nullptr if the OS refused it. Any thread. */
HANDLE os_port(void);

/* Error classes: os_io_status for data transfers and syncs, os_open_status for names and opens. */
cn_status os_io_status(DWORD err);
cn_status os_open_status(DWORD err);
cn_status os_nt_status(NTSTATUS status, DWORD *err);

/* A path scratch slot, held by one caller at a time. */
struct os_path_slot *os_path_slot_take(void);
void os_path_slot_give(struct os_path_slot *slot);

/* What NtCreateFile is asked for on the last component of a path. */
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

/* Resolves utf8_path by the local walk and opens its last component as req asks. *os_err is the OS error on failure.
 * The caller closes *out. */
cn_status os_path_open(const char *utf8_path, const struct os_open_request *req, HANDLE *out, DWORD *os_err);

/* Checks that name is one path component and converts it into wide[OS_NAME_CHARS + 1], NUL-terminated; CN_ERR_ARGUMENT
 * otherwise. Unless listed is set, the name must also stay reachable by Win32 paths, as a new name must. */
cn_status os_name_convert(const char *name, bool listed, wchar_t *wide, size_t *chars);

/* Writes the final path of handle into out[cap] as UTF-8, NUL-terminated; CN_ERR_ARGUMENT when it does not fit. */
cn_status os_handle_canonical(HANDLE handle, char *out, uint32_t cap);
cn_status os_handle_under(HANDLE handle, const char *dir, uint32_t len, bool *under);
cn_status os_handle_identity(HANDLE handle, os_file_id *out);

/* Removes the name by which handle was opened; the handle needs DELETE access. */
cn_status os_handle_dispose(HANDLE handle);

/* The NtCreateFile request for os_file_open flags. */
struct os_open_request os_file_request(uint32_t flags);

/* Puts an opened handle into file, and onto the completion port when it is overlapped. file is a pool object taken
 * before the open, so a failed take creates nothing. On failure, the object is given back and the caller still owns the
 * handle. */
cn_status os_file_adopt(os_file *file, HANDLE handle, uint32_t flags, bool direct, os_file **out);

#endif
