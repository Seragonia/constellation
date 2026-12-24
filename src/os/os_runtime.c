/* The state of the os layer as seen from a process and its error classes. */
#include "os_internal.h"

struct os_state os_state = {
    .port_once = INIT_ONCE_STATIC_INIT,
    .term_once = INIT_ONCE_STATIC_INIT,
    .paths = {{.lock = SRWLOCK_INIT}, {.lock = SRWLOCK_INIT}},
    .refused_lock = SRWLOCK_INIT,
    .file_pool = {.first.slots = (uint8_t *)os_state.files, .size = sizeof(struct os_file)},
    .dir_pool = {.first.slots = (uint8_t *)os_state.dirs, .size = sizeof(struct os_dir)},
};

static_assert(OS_PATH_SLOTS == 2, "initialise every path slot lock");
static BOOL CALLBACK os_port_create(PINIT_ONCE once, PVOID param, PVOID *context)
{
    (void)once;
    (void)param;
    (void)context;
    os_count(OS_CALL_OTHER);
    os_state.port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    return os_state.port != nullptr;
}

HANDLE os_port(void)
{
    if (!InitOnceExecuteOnce(&os_state.port_once, os_port_create, nullptr, nullptr)) return nullptr;
    return os_state.port;
}

struct os_pool_block *os_block_alloc(uint64_t bytes)
{
    os_count(OS_CALL_OTHER);
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

void os_block_free(struct os_pool_block *block, uint64_t)
{
    VirtualFree(block, 0, MEM_RELEASE);
}

cn_status os_io_status(DWORD err)
{
    switch (err) {
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
    case ERROR_DISK_QUOTA_EXCEEDED: return CN_ERR_DISK_FULL;
    default: return CN_ERR_IO;
    }
}

cn_status os_open_status(DWORD err)
{
    switch (err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return CN_ERR_NOT_FOUND;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION: return CN_ERR_LOCKED;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: return CN_ERR_FILE_EXISTS;
    case ERROR_WRITE_PROTECT:
    case ERROR_ACCESS_DENIED:
    case ERROR_CANT_ACCESS_FILE: return CN_ERR_FILE_ACCESS_DENIED;
    case ERROR_DIR_NOT_EMPTY: return CN_ERR_BUSY;
    case ERROR_INVALID_NAME:
    case ERROR_DIRECTORY: return CN_ERR_ARGUMENT;
    default: return os_io_status(err);
    }
}

cn_status os_nt_status(NTSTATUS status, DWORD *err)
{
    // A directory where a file is wanted is refused like any other non-file, but no retry can change it.
    if (status == (NTSTATUS)0xC00000BAL /* STATUS_FILE_IS_A_DIRECTORY */) {
        *err = OS_ERR_DIRECTORY;
        return CN_ERR_FILE_ACCESS_DENIED;
    }
    *err = RtlNtStatusToDosError(status);
    return os_open_status(*err);
}

struct os_path_slot *os_path_slot_take(void)
{
    for (uint32_t i = 0; i < OS_PATH_SLOTS; i++)
        if (TryAcquireSRWLockExclusive(&os_state.paths[i].lock)) return &os_state.paths[i];
    struct os_path_slot *slot = &os_state.paths[GetCurrentThreadId() % OS_PATH_SLOTS];
    AcquireSRWLockExclusive(&slot->lock);
    return slot;
}

void os_path_slot_give(struct os_path_slot *slot)
{
    ReleaseSRWLockExclusive(&slot->lock);
}
