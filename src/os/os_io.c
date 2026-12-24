/* Asynchronous positioned I/O on one completion port. */
#include "os_internal.h"

enum { OS_COLLECT_BATCH = 64, OS_COLLECT_SLICE_MS = 50 };

static_assert(offsetof(os_io, os_private) % alignof(OVERLAPPED) == 0 && sizeof(OVERLAPPED) <= 64);
static_assert(sizeof(os_io) == 128);
// A request that the port refused waits for the collector on a list, which is linked through the bytes after its
// OVERLAPPED.
static_assert(sizeof(OVERLAPPED) + sizeof(os_io *) <= sizeof(((os_io *)nullptr)->os_private));

// The handler sees the final status. The release store publishes status, done_len and the work of the handler.
static void os_io_finish(os_io *req)
{
    if (req->complete != nullptr) req->complete(req);
    atomic_store_explicit(&req->done, 1, memory_order_release);
    os_unpark_all(&req->done);
}

static OVERLAPPED *os_io_overlapped(os_io *req)
{
    return (OVERLAPPED *)req->os_private;
}

static os_io *os_io_from(OVERLAPPED *overlapped)
{
    return (os_io *)((uint8_t *)overlapped - offsetof(os_io, os_private));
}

static os_io **os_io_next(os_io *req)
{
    return (os_io **)(req->os_private + sizeof(OVERLAPPED));
}

static void os_io_refuse(os_io *req)
{
    AcquireSRWLockExclusive(&os_state.refused_lock);
    *os_io_next(req) = os_state.refused;
    os_state.refused = req;
    ReleaseSRWLockExclusive(&os_state.refused_lock);
}

static bool os_write_faulted(const os_io *req)
{
    if ((atomic_load_explicit(&os_state.faults, memory_order_relaxed) & OS_FAULT_WRITE) == 0) return false;
    if (req->offset < atomic_load_explicit(&os_state.fault_write_from, memory_order_relaxed) ||
        req->offset >= atomic_load_explicit(&os_state.fault_write_to, memory_order_relaxed))
        return false;
    return os_fault(OS_FAULT_WRITE);
}

static bool os_io_post(HANDLE port, ULONG_PTR key, OVERLAPPED *overlapped)
{
    if (os_fault(OS_FAULT_PORT_POST)) return false;
    return PostQueuedCompletionStatus(port, 0, key, overlapped) != 0;
}

static void CALLBACK os_io_alerted(ULONG_PTR param)
{
    (void)param; // the APC only ends the alertable wait
}

/* Ends the wait of every collector blocked on the port, for a refused request or for a wake that the port could not
 * take. An APC ends their alertable wait. The caller has already published the reason. */
static void os_io_alert(void)
{
    atomic_thread_fence(memory_order_seq_cst);
    for (uint32_t i = 0; i < OS_COLLECTORS; i++) {
        DWORD id = atomic_load_explicit(&os_state.collectors[i], memory_order_seq_cst);
        if (id == 0) continue;
        os_count(OS_CALL_WAKE);
        HANDLE thread = OpenThread(THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
        if (thread == nullptr) continue; // the thread has ended
        // The collector may have left, and its id may now belong to a thread of another process. A thread of this
        // process only wakes early.
        if (GetProcessIdOfThread(thread) == GetCurrentProcessId()) QueueUserAPC(os_io_alerted, thread, 0);
        CloseHandle(thread);
    }
}

/* Registers the calling thread as a collector that os_io_alert reaches; returns OS_COLLECTORS when every slot is
 * taken. */
static uint32_t os_collector_enter(void)
{
    DWORD self = GetCurrentThreadId();
    for (uint32_t i = 0; i < OS_COLLECTORS; i++) {
        DWORD free_slot = 0;
        if (atomic_compare_exchange_strong_explicit(&os_state.collectors[i], &free_slot, self, memory_order_seq_cst,
                                                    memory_order_relaxed))
            return i;
    }
    return OS_COLLECTORS;
}

static void os_collector_leave(uint32_t slot)
{
    if (slot < OS_COLLECTORS) atomic_store_explicit(&os_state.collectors[slot], 0, memory_order_release);
}

/* Finishes up to cap refused requests into done. */
static uint32_t os_io_take_refused(os_io **done, uint32_t cap)
{
    uint32_t n = 0;
    AcquireSRWLockExclusive(&os_state.refused_lock);
    while (n < cap && os_state.refused != nullptr) {
        done[n] = os_state.refused;
        os_state.refused = *os_io_next(done[n]);
        n++;
    }
    ReleaseSRWLockExclusive(&os_state.refused_lock);
    for (uint32_t i = 0; i < n; i++) os_io_finish(done[i]);
    return n;
}

cn_status os_io_submit(os_io **reqs, uint32_t n)
{
    CN_ASSERT(os_tls.held_latches == 0);
    HANDLE port = os_port();
    if (port == nullptr) return CN_ERR_IO;
    os_count(OS_CALL_SUBMIT);
    bool refused = false;
    for (uint32_t i = 0; i < n; i++) {
        os_io *req = reqs[i];
        const os_file *file = req->file;
        CN_ASSERT(file->overlapped && req->len > 0 && (req->op == OS_IO_READ || req->op == OS_IO_WRITE));
        if (file->direct)
            CN_ASSERT(req->offset % file->align == 0 && req->len % file->align == 0 &&
                      (uintptr_t)req->buf % file->align == 0);
        OVERLAPPED *overlapped = os_io_overlapped(req);
        *overlapped = (OVERLAPPED){.Offset = (DWORD)req->offset, .OffsetHigh = (DWORD)(req->offset >> 32)};
        req->status = CN_PENDING;
        req->done_len = 0;
        atomic_store_explicit(&req->done, 0, memory_order_relaxed);
        bool read = req->op == OS_IO_READ;
        os_count(read ? OS_CALL_READ : OS_CALL_WRITE);
        // A request past the largest file is refused before Windows could take its offset as the file pointer.
        bool in_range = os_io_in_range(req->offset, req->len);
        bool faulted = !read && os_write_faulted(req);
        BOOL started = in_range && !faulted &&
                       (read ? ReadFile(file->handle, req->buf, req->len, nullptr, overlapped)
                             : WriteFile(file->handle, req->buf, req->len, nullptr, overlapped));
        DWORD err = !in_range ? ERROR_INVALID_PARAMETER
                    : faulted ? ERROR_IO_DEVICE
                    : started ? ERROR_SUCCESS
                              : GetLastError();
        if (started || err == ERROR_IO_PENDING) continue;
        // A request that is refused at once still goes to the collector, through the port or, when the port cannot take
        // the packet, through the refused list. The submitter therefore never sees a request finish.
        req->status = read && err == ERROR_HANDLE_EOF ? CN_ERR_CORRUPT_TRUNCATED : os_io_status(err);
        os_count(OS_CALL_OTHER);
        if (!os_io_post(port, OS_KEY_FAILED, overlapped)) {
            os_io_refuse(req);
            refused = true;
        }
    }
    if (refused) os_io_alert();
    return CN_OK;
}

/* A short read is truncation when it reaches past the end of the file; otherwise it is an I/O error. */
static cn_status os_io_short_status(const os_io *req)
{
    if (req->op != OS_IO_READ) return CN_ERR_IO;
    LARGE_INTEGER size;
    os_count(OS_CALL_OTHER);
    if (!GetFileSizeEx(req->file->handle, &size)) return CN_ERR_IO;
    uint64_t end = (uint64_t)size.QuadPart;
    return req->offset > end || req->len > end - req->offset ? CN_ERR_CORRUPT_TRUNCATED : CN_ERR_IO;
}

static cn_status os_io_completion_status(const os_io *req, const OVERLAPPED_ENTRY *entry)
{
    NTSTATUS status = (NTSTATUS)entry->lpOverlapped->Internal;
    if (!NT_SUCCESS(status)) {
        DWORD err = RtlNtStatusToDosError(status);
        return req->op == OS_IO_READ && err == ERROR_HANDLE_EOF ? CN_ERR_CORRUPT_TRUNCATED : os_io_status(err);
    }
    return entry->dwNumberOfBytesTransferred == req->len ? CN_OK : os_io_short_status(req);
}

uint32_t os_io_collect(os_io **done, uint32_t cap, uint32_t timeout_ms)
{
    CN_ASSERT(os_tls.held_latches == 0);
    if (cap == 0) return 0;
    HANDLE port = os_port();
    CN_ASSERT(port != nullptr);
    // Registered before the checks below, so a refusal or a failed wake published after them alerts this thread.
    uint32_t slot = os_collector_enter();
    atomic_thread_fence(memory_order_seq_cst);
    uint32_t refused = os_io_take_refused(done, cap);
    if (refused > 0 || atomic_exchange_explicit(&os_state.wake_pending, false, memory_order_acq_rel)) {
        os_collector_leave(slot);
        return refused;
    }
    // A thread beyond the slots cannot be alerted, so it waits in short slices.
    DWORD wait = slot < OS_COLLECTORS || timeout_ms < OS_COLLECT_SLICE_MS ? timeout_ms : OS_COLLECT_SLICE_MS;
    OVERLAPPED_ENTRY entries[OS_COLLECT_BATCH];
    ULONG removed = 0;
    os_count(OS_CALL_COLLECT);
    BOOL got = GetQueuedCompletionStatusEx(port, entries, cap < OS_COLLECT_BATCH ? cap : OS_COLLECT_BATCH, &removed,
                                           wait, TRUE);
    DWORD err = got ? ERROR_SUCCESS : GetLastError();
    os_collector_leave(slot);
    if (!got) {
        CN_ASSERT(err == WAIT_TIMEOUT || err == WAIT_IO_COMPLETION);
        atomic_store_explicit(&os_state.wake_pending, false, memory_order_relaxed);
        return os_io_take_refused(done, cap);
    }
    uint32_t n = 0;
    for (ULONG i = 0; i < removed; i++) {
        if (entries[i].lpCompletionKey == OS_KEY_WAKE) continue; // a wake token only ends the wait
        os_io *req = os_io_from(entries[i].lpOverlapped);
        if (entries[i].lpCompletionKey == OS_KEY_FILE) {
            req->done_len = entries[i].dwNumberOfBytesTransferred;
            req->status = os_io_completion_status(req, &entries[i]);
        }
        done[n++] = req;
        os_io_finish(req);
    }
    return n;
}

void os_io_wake(uint32_t worker)
{
    (void)worker; // one port: any waiting worker takes the token
    HANDLE port = os_port();
    os_count(OS_CALL_WAKE);
    if (port != nullptr && os_io_post(port, OS_KEY_WAKE, nullptr)) return;
    // As for a refused request, the next collect returns at once and a blocked one is alerted.
    atomic_store_explicit(&os_state.wake_pending, true, memory_order_seq_cst);
    os_io_alert();
}

uint32_t os_io_queue_depth(void)
{
    return OS_QD_MAX;
}
