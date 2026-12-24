/* Simulated asynchronous I/O: requests complete when they are collected, in an order and number that the seed picks. */
#include "os_sim_internal.h"

enum { OS_SIM_QD_MAX = 32, OS_SIM_COLLECT_BATCH = 64 /* completions one real collect takes from the port */ };

/* What os_sim keeps in the os_private of a request while it is in flight. The request is bound to the file itself and
 * not to the handle, which its submitter may close and reuse before the request completes. */
struct os_sim_request {
    os_io *next_refused;
    uint32_t node;
    cn_status fault_status;
    uint8_t fault;
    bool readable, writable, write_through;
    bool dead;   /* in flight at a crash */
    bool landed; /* a write that reached the disk at a crash */
};
static_assert(sizeof(struct os_sim_request) <= sizeof(((os_io *)nullptr)->os_private));
static_assert(sizeof(os_io) == 128);
static_assert(offsetof(os_io, os_private) % alignof(struct os_sim_request) == 0);

static struct os_sim_request *os_sim_request_of(os_io *req)
{
    return (struct os_sim_request *)req->os_private;
}

// The handler sees the final status. The release store publishes status, done_len and the work of the handler. Another
// thread may run between the two, as on the real OS, where the handler's own signals reach waiters first.
static void os_sim_finish(os_io *req)
{
    if (req->complete != nullptr) req->complete(req);
    struct os_sim_thread *self = os_sim_self != 0 ? &os_sim.threads[os_sim_self - 1] : nullptr;
    if (self != nullptr) self->finishing = req;
    os_sim_preempt();
    atomic_store_explicit(&req->done, 1, memory_order_release);
    if (self != nullptr) self->finishing = nullptr;
    os_sim.counters.calls[OS_SIM_KIND_WAKE]++;
    (void)os_sim_wake(OS_SIM_WAIT_PARK, (const void *)&req->done, true);
}

cn_status os_io_submit(os_io **reqs, uint32_t n)
{
    os_sim_step(OS_SIM_KIND_SUBMIT, n, true);
    os_sim_no_latch();
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_PORT)));
    for (uint32_t i = 0; i < n; i++) {
        os_io *req = reqs[i];
        const os_file *file = req->file;
        CN_ASSERT(file->overlapped && req->len > 0 && (req->op == OS_IO_READ || req->op == OS_IO_WRITE));
        if (file->direct)
            CN_ASSERT(req->offset % file->align == 0 && req->len % file->align == 0 &&
                      (uintptr_t)req->buf % file->align == 0);
        // The collector of its last transfer would store done into this one.
        for (uint32_t slot = 0; slot < OS_SIM_SLOTS; slot++)
            if (os_sim.threads[slot].finishing == req) os_sim_trap("a request reused before its done word was stored");
        req->done_len = 0;
        atomic_store_explicit(&req->done, 0, memory_order_relaxed);
        struct os_sim_request *sim = os_sim_request_of(req);
        if (os_sim.inflight_count == OS_SIM_INFLIGHT)
            os_sim_trap("more than 256 requests in flight, a test-only bound");
        // A request past the largest file comes back failed, because the real layer refuses it.
        if (!os_sim_in_range(req->offset, req->len)) {
            req->status = CN_ERR_IO;
            sim->next_refused = os_sim.refused;
            os_sim.refused = req;
            continue;
        }
        bool read = req->op == OS_IO_READ;
        os_sim.counters.calls[read ? OS_SIM_KIND_READ : OS_SIM_KIND_WRITE]++;
        req->status = CN_PENDING;
        const struct os_sim_fault_slot *fault = os_sim_fault_take(read ? OS_SIM_CALL_READ : OS_SIM_CALL_WRITE);
        *sim = (struct os_sim_request){
            .node = file->node,
            .fault_status = os_sim_fault_status(fault),
            .fault = os_sim_fault_kind(fault),
            .readable = file->readable,
            .writable = file->writable && (read || !os_sim_locked(file, req->offset, req->len)),
            .write_through = file->write_through,
            .dead = file->dead,
        };
        // Like an open handle, a request keeps its file alive until it completes.
        if (!sim->dead) os_sim.nodes[sim->node].requests++;
        os_sim.inflight[os_sim.inflight_count++] = req;
    }
    (void)os_sim_wake(OS_SIM_WAIT_COLLECT, nullptr, true);
    return CN_OK;
}

static void os_sim_complete_read(os_io *req, const struct os_sim_request *sim, uint32_t want)
{
    if (!sim->readable) {
        req->status = CN_ERR_IO;
        return;
    }
    uint64_t size = os_sim.nodes[sim->node].size;
    bool past_end = req->offset >= size || req->len > size - req->offset;
    uint32_t got = req->offset >= size ? 0 : (size - req->offset < want ? (uint32_t)(size - req->offset) : want);
    if (!os_sim_store_read(sim->node, req->offset, req->buf, got)) {
        req->status = CN_ERR_IO;
        return;
    }
    if (sim->fault == OS_SIM_FLIP && got != 0)
        ((uint8_t *)req->buf)[os_sim_random() % got] ^= (uint8_t)(1u << (os_sim_random() % 8));
    req->done_len = got;
    // A short read is truncation when it reaches past the end of the file; otherwise it is an I/O error.
    if (got == req->len)
        req->status = CN_OK;
    else
        req->status = past_end ? CN_ERR_CORRUPT_TRUNCATED : CN_ERR_IO;
}

static void os_sim_complete_write(os_io *req, const struct os_sim_request *sim, uint32_t want)
{
    if (sim->fault == OS_SIM_LOST) {
        req->done_len = req->len;
        req->status = CN_OK;
        return;
    }
    if (!sim->writable) {
        req->status = CN_ERR_IO;
        return;
    }
    uint64_t target = sim->fault == OS_SIM_MISDIRECT ? req->offset + req->len : req->offset;
    // The buffer is read now, at completion: the device, or the cache for a buffered file, may read it until then.
    req->status = os_sim_file_write(sim->node, target, req->buf, want);
    if (req->status != CN_OK) return;
    req->done_len = want;
    if (want != req->len)
        req->status = CN_ERR_IO;
    else if (sim->write_through && !os_sim.volumes[os_sim.nodes[sim->node].volume].config.volatile_cache)
        os_sim_store_persist(sim->node, target, want);
}

/* Does the transfer of one request, as its fault and the access of its handle allow. */
static void os_sim_complete(os_io *req)
{
    const struct os_sim_request *sim = os_sim_request_of(req);
    req->done_len = 0;
    if (sim->dead) {
        req->status = CN_ERR_IO;
        return;
    }
    if (sim->fault_status != CN_OK) {
        req->status = sim->fault_status;
        return;
    }
    uint32_t want = req->len;
    if (sim->fault == OS_SIM_ZERO) want = 0;
    if (sim->fault == OS_SIM_SHORT) want = req->len / 2 / OS_SIM_SECTOR * OS_SIM_SECTOR;
    if (req->op == OS_IO_READ)
        os_sim_complete_read(req, sim, want);
    else
        os_sim_complete_write(req, sim, want);
}

uint32_t os_io_collect(os_io **done, uint32_t cap, uint32_t timeout_ms)
{
    os_sim_step(OS_SIM_KIND_COLLECT, cap, true);
    os_sim_no_latch();
    if (cap == 0) return 0;
    if (cap > OS_SIM_COLLECT_BATCH) cap = OS_SIM_COLLECT_BATCH;
    uint64_t deadline = os_sim_deadline(timeout_ms);
    for (;;) {
        uint32_t n = 0;
        for (; n < cap && os_sim.refused != nullptr; n++) {
            os_io *req = os_sim.refused;
            os_sim.refused = os_sim_request_of(req)->next_refused;
            os_sim_finish(req);
            done[n] = req;
        }
        // A wait with a timeout may end before any request in flight completes; the seed decides.
        bool late = os_sim.inflight_count > 0 && timeout_ms != OS_SIM_FOREVER && os_sim_random() % 4 == 0;
        if (n == 0 && os_sim.inflight_count > 0 && !late) {
            uint32_t most = cap < os_sim.inflight_count ? cap : os_sim.inflight_count;
            n = 1 + (uint32_t)(os_sim_random() % most);
            // A thread that runs between a handler and its done store may collect the rest.
            for (uint32_t i = 0; i < n; i++) {
                if (os_sim.inflight_count == 0) {
                    n = i;
                    break;
                }
                uint32_t pick = (uint32_t)(os_sim_random() % os_sim.inflight_count);
                os_io *req = os_sim.inflight[pick];
                os_sim.inflight[pick] = os_sim.inflight[--os_sim.inflight_count];
                const struct os_sim_request *sim = os_sim_request_of(req);
                os_sim_complete(req);
                if (!sim->dead) {
                    os_sim.nodes[sim->node].requests--;
                    os_sim_file_release(sim->node);
                }
                os_sim_finish(req);
                done[i] = req;
            }
        }
        if (n > 0) {
            // A wake token queued with completions is taken together with them, as from a single completion port.
            if (os_sim.wake_tokens > 0 && n < cap) os_sim.wake_tokens--;
            return n;
        }
        if (os_sim.wake_tokens > 0) {
            os_sim.wake_tokens--;
            return 0;
        }
        if (late) return 0;
        // The real wait may end early with nothing: an alert meant for another reason, or a collector's 50 ms slice.
        if (timeout_ms == 0 || os_sim_random() % 16 == 0) return 0;
        if (!os_sim_block(OS_SIM_WAIT_COLLECT, nullptr, deadline)) return 0;
    }
}

void os_io_wake(uint32_t worker)
{
    os_sim_step(OS_SIM_KIND_WAKE, worker, true);
    os_sim.wake_tokens++;
    (void)os_sim_wake(OS_SIM_WAIT_COLLECT, nullptr, true);
}

uint32_t os_io_queue_depth(void)
{
    os_sim_step(OS_SIM_KIND_UNCOUNTED, 0, false);
    return OS_SIM_QD_MAX;
}

void os_sim_crash(uint32_t policy, uint64_t choice)
{
    os_sim_enter();
    uint32_t kept_policy = policy & ~OS_SIM_CRASH_UNREADABLE;
    CN_ASSERT(kept_policy <= OS_SIM_CRASH_RANDOM);
    // A write still in flight may have reached the disk. It lands now, as its fault and access allow, and the crash
    // policy decides its fate.
    for (uint32_t i = 0; i < os_sim.inflight_count; i++) {
        os_io *req = os_sim.inflight[i];
        struct os_sim_request *sim = os_sim_request_of(req);
        // A request still in flight from an earlier crash does not land at any later one.
        bool landed = false;
        if (req->op == OS_IO_WRITE && !sim->dead) {
            sim->write_through = false; // Still in flight: the crash policy decides what lands.
            os_sim_complete(req);
            landed = req->status == CN_OK && sim->fault != OS_SIM_LOST;
        }
        sim->landed = landed;
        sim->dead = true;
    }
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) os_sim.nodes[i].crash_end = 0;
    os_sim_store_crash(kept_policy, choice);
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        struct os_sim_node *file = &os_sim.nodes[i];
        if (file->kind != OS_SIM_FILE) continue;
        bool whole = kept_policy == OS_SIM_CRASH_KEEP ||
                     (kept_policy == OS_SIM_CRASH_RANDOM && (os_sim_mix(choice ^ file->ident) & 1) != 0);
        uint64_t kept = file->crash_end < file->size ? file->crash_end : file->size;
        uint64_t size = whole ? file->size : (kept > file->durable_size ? kept : file->durable_size);
        os_sim_store_settle(i, size, whole);
        os_sim.disk_used = os_sim.disk_used - file->size + size;
        file->size = size;
        file->durable_size = size;
    }
    os_sim_crash_names(kept_policy, choice);
    if ((policy & OS_SIM_CRASH_UNREADABLE) == 0) return;
    for (uint32_t i = 0; i < os_sim.inflight_count; i++) {
        os_io *req = os_sim.inflight[i];
        const struct os_sim_request *sim = os_sim_request_of(req);
        uint64_t target = sim->fault == OS_SIM_MISDIRECT ? req->offset + req->len : req->offset;
        if (sim->landed && os_sim.nodes[sim->node].kind == OS_SIM_FILE)
            os_sim_store_spoil(sim->node, target, req->len, false);
    }
}
