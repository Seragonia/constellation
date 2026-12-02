/* Asynchronous positioned I/O on one completion port. */
#include "os_internal.h"

enum { OS_COLLECT_BATCH = 64 };

static_assert(offsetof(os_io, os_private) % alignof(OVERLAPPED) == 0 && sizeof(OVERLAPPED) <= 64);
static_assert(sizeof(os_io) == 128);
// A request the port refused waits for the collector on a list linked through the bytes after its OVERLAPPED.
static_assert(sizeof(OVERLAPPED) + sizeof(os_io *) <= sizeof(((os_io *)nullptr)->os_private));

// The handler sees the final status; the release store publishes status, done_len and the handler's work.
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

// cppcheck-suppress constParameterPointer ; the link is written through the result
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
        BOOL started = read ? ReadFile(file->handle, req->buf, req->len, nullptr, overlapped)
                            : WriteFile(file->handle, req->buf, req->len, nullptr, overlapped);
        DWORD err = started ? ERROR_SUCCESS : GetLastError();
        if (started || err == ERROR_IO_PENDING) continue;
        // A request refused at once still goes to the collector, through the port or, when the port cannot take the
        // packet, through the refused list, so the submitter never sees a request finish.
        req->status = read && err == ERROR_HANDLE_EOF ? CN_ERR_CORRUPT_TRUNCATED : os_io_status(err);
        os_count(OS_CALL_OTHER);
        if (!PostQueuedCompletionStatus(port, 0, OS_KEY_FAILED, overlapped)) os_io_refuse(req);
    }
    return CN_OK;
}

/* A short read is truncation when it reaches past the end of the file, else an I/O error. */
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
    uint32_t refused = os_io_take_refused(done, cap);
    if (refused > 0) return refused;
    OVERLAPPED_ENTRY entries[OS_COLLECT_BATCH];
    ULONG removed = 0;
    os_count(OS_CALL_COLLECT);
    if (!GetQueuedCompletionStatusEx(port, entries, cap < OS_COLLECT_BATCH ? cap : OS_COLLECT_BATCH, &removed,
                                     timeout_ms, FALSE)) {
        DWORD err = GetLastError();
        CN_ASSERT(err == WAIT_TIMEOUT);
        return 0;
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
    CN_ASSERT(port != nullptr);
    os_count(OS_CALL_WAKE);
    BOOL posted = PostQueuedCompletionStatus(port, 0, OS_KEY_WAKE, nullptr);
    CN_ASSERT(posted);
}

uint32_t os_io_queue_depth(void)
{
    return OS_QD_MAX;
}
