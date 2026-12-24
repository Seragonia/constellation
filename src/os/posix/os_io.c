/* Positioned I/O for os_io_submit: each request is carried out synchronously by pread or pwrite inside the submit,
 * and its completion waits on one queue, under a mutex and a condition variable, for os_io_collect. */
#include "os_internal.h"

#include <time.h>

enum { OS_COLLECT_BATCH = 64 };

static_assert(sizeof(os_io) == 128);
static_assert(sizeof(os_io *) <= sizeof(((os_io *)nullptr)->os_private));

// The handler sees the final status; the release store publishes status, done_len and the handler's work.
static void os_io_finish(os_io *req)
{
    if (req->complete != nullptr) req->complete(req);
    atomic_store_explicit(&req->done, 1, memory_order_release);
    os_unpark_all(&req->done);
}

static os_io **os_io_next(os_io *req)
{
    return (os_io **)req->os_private;
}

static bool os_write_faulted(const os_io *req)
{
    if ((atomic_load_explicit(&os_state.faults, memory_order_relaxed) & OS_FAULT_WRITE) == 0) return false;
    if (req->offset < atomic_load_explicit(&os_state.fault_write_from, memory_order_relaxed) ||
        req->offset >= atomic_load_explicit(&os_state.fault_write_to, memory_order_relaxed))
        return false;
    return os_fault(OS_FAULT_WRITE);
}

/* Moves the whole request, restarting after EINTR and after a partial transfer from the known progress. A read that
 * ends early stops there, a write that moves nothing is an error. */
static cn_status os_io_transfer(os_io *req)
{
    bool read = req->op == OS_IO_READ;
    os_count(read ? OS_CALL_READ : OS_CALL_WRITE);
    if (!os_io_in_range(req->offset, req->len)) return CN_ERR_IO;
    if (!read && os_write_faulted(req)) return CN_ERR_IO;
    uint8_t *buf = req->buf;
    while (req->done_len < req->len) {
        size_t left = req->len - req->done_len;
        off_t at = (off_t)(req->offset + req->done_len);
        ssize_t moved = read ? pread(req->file->fd, buf + req->done_len, left, at)
                             : pwrite(req->file->fd, buf + req->done_len, left, at);
        if (moved < 0 && errno == EINTR) continue;
        if (moved < 0) return os_io_status(errno);
        if (moved == 0) break;
        req->done_len += (uint32_t)moved;
    }
    if (req->done_len == req->len) return CN_OK;
    if (!read) return CN_ERR_IO;
    // A short read is truncation when it reaches past the end of the file, else an I/O error.
    struct stat st;
    if (fstat(req->file->fd, &st) != 0) return CN_ERR_IO;
    uint64_t end = (uint64_t)st.st_size;
    return req->offset > end || req->len > end - req->offset ? CN_ERR_CORRUPT_TRUNCATED : CN_ERR_IO;
}

cn_status os_io_submit(os_io **reqs, uint32_t n)
{
    CN_ASSERT(os_tls.held_latches == 0);
    os_count(OS_CALL_SUBMIT);
    for (uint32_t i = 0; i < n; i++) {
        os_io *req = reqs[i];
        const os_file *file = req->file;
        CN_ASSERT(file->async && req->len > 0 && (req->op == OS_IO_READ || req->op == OS_IO_WRITE));
        if (file->direct)
            CN_ASSERT(req->offset % file->align == 0 && req->len % file->align == 0 &&
                      (uintptr_t)req->buf % file->align == 0);
        req->status = CN_PENDING;
        req->done_len = 0;
        atomic_store_explicit(&req->done, 0, memory_order_relaxed);
        req->status = os_io_transfer(req);
        *os_io_next(req) = nullptr;
        pthread_mutex_lock(&os_state.queue_lock);
        if (os_state.queue_tail == nullptr)
            os_state.queue_head = req;
        else
            *os_io_next(os_state.queue_tail) = req;
        os_state.queue_tail = req;
        pthread_cond_signal(&os_state.queue_ready);
        pthread_mutex_unlock(&os_state.queue_lock);
    }
    return CN_OK;
}

uint32_t os_io_collect(os_io **done, uint32_t cap, uint32_t timeout_ms)
{
    CN_ASSERT(os_tls.held_latches == 0);
    if (cap == 0) return 0;
    if (cap > OS_COLLECT_BATCH) cap = OS_COLLECT_BATCH;
    os_count(OS_CALL_COLLECT);
    pthread_mutex_lock(&os_state.queue_lock);
    if (os_state.queue_head == nullptr && os_state.wakes == 0 && timeout_ms != 0) {
        if (timeout_ms == UINT32_MAX) {
            pthread_cond_wait(&os_state.queue_ready, &os_state.queue_lock);
        } else {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            uint64_t ns = (uint64_t)until.tv_nsec + (uint64_t)(timeout_ms % 1000) * 1000000;
            until.tv_sec += (time_t)(timeout_ms / 1000 + ns / 1000000000);
            until.tv_nsec = (long)(ns % 1000000000);
            (void)pthread_cond_timedwait(&os_state.queue_ready, &os_state.queue_lock, &until);
        }
    }
    uint32_t n = 0;
    while (n < cap && os_state.queue_head != nullptr) {
        done[n] = os_state.queue_head;
        os_state.queue_head = *os_io_next(done[n]);
        n++;
    }
    if (os_state.queue_head == nullptr) os_state.queue_tail = nullptr;
    // A wake token ends one wait; taken here whether or not this collect waited.
    if (os_state.wakes > 0) os_state.wakes--;
    pthread_mutex_unlock(&os_state.queue_lock);
    for (uint32_t i = 0; i < n; i++) os_io_finish(done[i]);
    return n;
}

void os_io_wake(uint32_t worker)
{
    (void)worker; // one queue: any waiting worker takes the token
    os_count(OS_CALL_WAKE);
    pthread_mutex_lock(&os_state.queue_lock);
    os_state.wakes++;
    pthread_cond_signal(&os_state.queue_ready);
    pthread_mutex_unlock(&os_state.queue_lock);
}

/* The synchronous backend has one request in flight per engine thread that submits. */
uint32_t os_io_queue_depth(void)
{
    uint32_t threads = 0;
    for (uint32_t i = 0; i < OS_THREADS_MAX; i++) threads += os_state.threads[i].running;
    return threads > 0 ? threads : 1;
}
