/* Reads and writes: completions, submission, cleaning, flushing, detaching runs and discarding files. */
#include "buf_internal.h"

static struct buf_request *buf_request_of(os_io *req)
{
    return (struct buf_request *)((uint8_t *)req - offsetof(struct buf_request, io));
}

/* The checks of a page read from disk, in order. A read-ahead does not know the type and tree, and a temp page is not
 * checked for them: the page gives them, and the fix that wants it compares. */
static cn_status buf_verify(buf_pool *pool, buf_frame *frame)
{
    const struct buf_slot *slot = &pool->slots[atomic_load_explicit(&frame->file, memory_order_relaxed)];
    struct fmt_page_hdr hdr;
    if (fmt_page_check(frame->data, FMT_PAGE_SIZE, slot->seed, &hdr, nullptr) != CN_OK ||
        hdr.page_id != atomic_load_explicit(&frame->page_id, memory_order_relaxed))
        return CN_ERR_CORRUPT_PAGE;
    bool temp = atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_TEMP;
    bool known = frame->type != 0;
    if (!temp && (hdr.write_gen != atomic_load_explicit(&frame->write_gen, memory_order_relaxed) ||
                  (known && (hdr.page_type != frame->type || hdr.tree_id != frame->tree)) ||
                  hdr.write_gen > atomic_load_explicit(&slot->epoch, memory_order_acquire)))
        return CN_ERR_CORRUPT_PAGE;
    frame->type = hdr.page_type;
    frame->tree = hdr.tree_id;
    return CN_OK;
}

static void buf_read_settle(buf_pool *pool, buf_frame *frame, cn_status result)
{
    cn_status status = result == CN_OK ? buf_verify(pool, frame) : result;
    if (status == CN_OK)
        atomic_fetch_add_explicit(&pool->pages_read, 1, memory_order_relaxed);
    else
        atomic_store_explicit(&frame->error, status, memory_order_relaxed);
    buf_settle(frame, status == CN_OK ? BUF_VALID : BUF_DOOMED);
}

static void buf_read_done(os_io *req)
{
    buf_read_settle(req->owner, buf_request_of(req)->frame, req->status);
}

/* First status wins, later halts win. */
static void buf_slot_halt(struct buf_slot *slot, cn_status status)
{
    cn_status none = CN_OK;
    atomic_compare_exchange_strong_explicit(&slot->halted, &none, status, memory_order_release, memory_order_relaxed);
}

void buf_file_halt(buf_pool *pool, uint8_t file, cn_status status)
{
    CN_ASSERT(status != CN_OK);
    buf_slot_halt(buf_slot_of(pool, file), status);
}

/* A failed database write leaves the page dirty for as long as the process lives and stops the file's writes. A failed
 * temp write loses the page unless it changed since the copy. The file counts it before the frame shows it, so no
 * eviction comes before the count. IO is cleared last, because after it the frame may be evicted. */
static void buf_write_done(os_io *req)
{
    buf_frame *frame = buf_request_of(req)->frame;
    buf_pool *pool = req->owner;
    cn_status status = req->status;
    struct buf_slot *slot = &pool->slots[atomic_load_explicit(&frame->file, memory_order_relaxed)];
    if (status == CN_OK) {
        atomic_fetch_add_explicit(&pool->pages_written, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&slot->written, 1, memory_order_relaxed);
    } else if (atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_TEMP) {
        atomic_store_explicit(&frame->error, status, memory_order_relaxed);
        atomic_store_explicit(&slot->lost_with, status, memory_order_relaxed);
        atomic_fetch_add_explicit(&slot->lost, 1, memory_order_relaxed);
        for (uint32_t state = atomic_load_explicit(&frame->state, memory_order_relaxed);;) {
            if ((state & BUF_DIRTY) != 0) {
                atomic_fetch_sub_explicit(&slot->lost, 1, memory_order_relaxed);
                break;
            }
            if (atomic_compare_exchange_weak_explicit(&frame->state, &state,
                                                      (state & ~BUF_RESIDENCY) | BUF_DOOMED | BUF_LOST,
                                                      memory_order_release, memory_order_relaxed))
                break;
        }
    } else {
        uint32_t before = atomic_fetch_or_explicit(&frame->state, BUF_DIRTY, memory_order_relaxed);
        if ((before & BUF_DIRTY) == 0) buf_dirty_count(pool, frame, 1);
        buf_slot_halt(slot, CN_ERR_IO_HALTED);
    }
    atomic_fetch_sub_explicit(&pool->frames_writing, 1, memory_order_relaxed);
    atomic_fetch_and_explicit(&frame->state, ~BUF_IO, memory_order_release);
}

void buf_request_set(buf_pool *pool, struct buf_request *req, buf_frame *frame, uint8_t *bytes, uint8_t op)
{
    const struct buf_slot *slot = &pool->slots[atomic_load_explicit(&frame->file, memory_order_relaxed)];
    bool read = op == OS_IO_READ;
    req->frame = frame;
    req->io.file = slot->file;
    req->io.offset = atomic_load_explicit(&frame->page_id, memory_order_relaxed) * FMT_PAGE_SIZE;
    req->io.buf = bytes;
    req->io.len = FMT_PAGE_SIZE;
    req->io.op = op;
    req->io.complete = read ? buf_read_done : buf_write_done;
    req->io.owner = pool;
    if (atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_TEMP)
        base_obs_add(read ? BASE_OBS_TEMP_READ : BASE_OBS_TEMP_WRITTEN, FMT_PAGE_SIZE);
    else if (read)
        base_obs_add(BASE_OBS_PAGES_READ, 1);
}

void buf_submit(struct buf_request **reqs, uint32_t n)
{
    CN_ASSERT(n <= BUF_PREFETCH_MAX);
    if (n == 0) return;
    os_io *batch[BUF_PREFETCH_MAX];
    for (uint32_t i = 0; i < n; i++) batch[i] = &reqs[i]->io;
    cn_status status = os_io_submit(batch, n);
    if (status == CN_OK) return;
    for (uint32_t i = 0; i < n; i++) {
        batch[i]->status = status;
        batch[i]->complete(batch[i]);
        atomic_store_explicit(&batch[i]->done, 1, memory_order_release);
    }
    // A collector blocked for these requests would wait for nothing.
    os_io_wake(0);
}

/* Waits while any of the requests is in flight. Bit 0 of done is clear from submit to completion. */
static void buf_requests_wait(buf_pool *pool, struct buf_request *reqs, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) sch_wait_frame(pool->sch, &reqs[i].io.done, 1, 0);
}

static bool buf_requests_idle(const struct buf_request *reqs, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if ((atomic_load_explicit(&reqs[i].io.done, memory_order_acquire) & 1) == 0) return false;
    return true;
}

static void buf_extent_done(os_io *req)
{
    buf_pool *pool = req->owner;
    for (uint32_t i = 0; i < req->len / FMT_PAGE_SIZE; i++) {
        buf_frame *frame = pool->clean_reqs[i].frame;
        if (req->status == CN_OK) memcpy(frame->data, pool->copies + i * FMT_PAGE_SIZE, FMT_PAGE_SIZE);
        buf_read_settle(pool, frame, req->status);
    }
}

/* The cleaner's idle copy slab is contiguous. Its first request protects it until every frame has settled. */
bool buf_read_extent(buf_pool *pool, struct buf_request **batch, uint32_t n)
{
    if (n < 2 || n > BUF_BATCH) return false;
    for (uint32_t i = 1; i < n; i++)
        if (batch[i]->io.offset != batch[0]->io.offset + i * FMT_PAGE_SIZE) return false;
    os_mutex_lock(&pool->clean_lock);
    bool idle = buf_requests_idle(pool->clean_reqs, BUF_BATCH);
    if (idle) {
        struct buf_request *req = pool->clean_reqs;
        req->io.file = batch[0]->io.file;
        req->io.offset = batch[0]->io.offset;
        req->io.buf = pool->copies;
        req->io.len = n * FMT_PAGE_SIZE;
        req->io.op = OS_IO_READ;
        req->io.complete = buf_extent_done;
        req->io.owner = pool;
        for (uint32_t i = 0; i < n; i++) {
            pool->clean_reqs[i].frame = batch[i]->frame;
            atomic_store_explicit(&batch[i]->io.done, 1, memory_order_release);
        }
        buf_submit(&req, 1);
    }
    os_mutex_unlock(&pool->clean_lock);
    return idle;
}

/* The one transition that starts a write, under the frame's latch: DIRTY without IO becomes IO without DIRTY. */
static bool buf_claim(buf_pool *pool, buf_frame *frame)
{
    uint32_t state = atomic_load_explicit(&frame->state, memory_order_relaxed);
    do {
        if ((state & (BUF_DIRTY | BUF_IO)) != BUF_DIRTY) return false;
    } while (!atomic_compare_exchange_weak_explicit(&frame->state, &state, (state & ~BUF_DIRTY) | BUF_IO,
                                                    memory_order_acq_rel, memory_order_relaxed));
    buf_dirty_count(pool, frame, -1);
    atomic_fetch_add_explicit(&pool->frames_writing, 1, memory_order_relaxed);
    return true;
}

static bool buf_page_before(const buf_frame *left, const buf_frame *right)
{
    uint32_t left_file = atomic_load_explicit(&left->file, memory_order_relaxed);
    uint32_t right_file = atomic_load_explicit(&right->file, memory_order_relaxed);
    return left_file != right_file ? left_file < right_file
                                   : atomic_load_explicit(&left->page_id, memory_order_relaxed) <
                                         atomic_load_explicit(&right->page_id, memory_order_relaxed);
}

/* Copies the page into request slot `slot` under a shared latch that is tried, never waited for, then stamps the copy's
 * checksum and claims the frame. False, changing nothing, when the latch is busy or the frame is no longer dirty. */
static bool buf_clean_copy(buf_pool *pool, buf_frame *frame, uint32_t slot)
{
    enum os_lock_rank rank = buf_rank(frame);
    if (!sch_latch_try_shared(&frame->latch, rank)) return false;
    uint8_t *copy = pool->copies + (size_t)slot * FMT_PAGE_SIZE;
    memcpy(copy, frame->data, FMT_PAGE_SIZE);
    fmt_page_seal(copy, FMT_PAGE_SIZE, pool->slots[atomic_load_explicit(&frame->file, memory_order_relaxed)].seed);
    bool claimed = buf_claim(pool, frame);
    sch_latch_release_shared(&frame->latch, rank);
    if (claimed) buf_request_set(pool, &pool->clean_reqs[slot], frame, copy, OS_IO_WRITE);
    return claimed;
}

/* Claims up to limit dirty frames from the cleaning hand on. A frame it cannot claim does not count. Returns the number
 * of frames examined, all of them when none is dirty. The caller holds the clean lock. */
static uint32_t buf_clean_pick(buf_pool *pool, struct buf_request **batch, uint32_t limit, uint32_t *count)
{
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_acquire);
    *count = 0;
    if (limit == 0 || used == 0 || atomic_load_explicit(&pool->frames_dirty, memory_order_relaxed) == 0) return used;
    uint32_t start = pool->clean_hand % used, visited = 0;
    // Order the pins before making the copies, so that adjacent pages are also adjacent in the copy slab.
    buf_frame *picked[BUF_BATCH];
    while (visited < used && *count < limit) {
        uint32_t n = 0;
        for (; visited < used && n + *count < limit; visited++) {
            buf_frame *frame = buf_frame_at(pool, (start + visited) % used);
            uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
            uint32_t file = atomic_load_explicit(&frame->file, memory_order_relaxed);
            uint32_t bucket = 0;
            if (buf_residency(state) != BUF_VALID || (state & (BUF_DIRTY | BUF_IO)) != BUF_DIRTY ||
                atomic_load_explicit(&pool->slots[file].halted, memory_order_relaxed) != CN_OK ||
                !buf_grab(pool, frame, &bucket))
                continue;
            os_mutex_unlock(buf_stripe(pool, bucket));
            uint32_t pos = n++;
            while (pos && buf_page_before(frame, picked[pos - 1])) {
                picked[pos] = picked[pos - 1];
                pos--;
            }
            picked[pos] = frame;
        }
        for (uint32_t i = 0; i < n; i++) {
            buf_frame *frame = picked[i];
            if (buf_clean_copy(pool, frame, *count)) {
                batch[*count] = &pool->clean_reqs[*count];
                (*count)++;
            }
            buf_unpin(frame);
        }
    }
    pool->clean_hand = (start + visited) % used;
    return visited;
}

static void clean_extent_done(os_io *io)
{
    struct buf_request *first = buf_request_of(io);
    for (uint32_t i = 0; i < io->len / FMT_PAGE_SIZE; i++) {
        first[i].io.status = io->status;
        buf_write_done(&first[i].io);
    }
}

/* Picks a batch and submits it in page order from the copies. The caller holds the clean lock, and the previous batch's
 * writes are done. */
static uint32_t buf_clean_submit(buf_pool *pool, uint32_t max_pages)
{
    struct buf_request *batch[BUF_BATCH];
    uint32_t count = 0;
    uint32_t examined = buf_clean_pick(pool, batch, max_pages < BUF_BATCH ? max_pages : BUF_BATCH, &count);
    // Consecutive pages in the cleaner's copy slab can share a write. The first request holds the slab.
    uint32_t writes = 0;
    for (uint32_t i = 0; i < count;) {
        struct buf_request *first = batch[i++];
        uint32_t n = 1;
        while (i < count && batch[i]->io.file == first->io.file &&
               batch[i]->io.offset == first->io.offset + n * FMT_PAGE_SIZE) {
            n++;
            i++;
        }
        if (n > 1) {
            first->io.len = n * FMT_PAGE_SIZE;
            first->io.complete = clean_extent_done;
        }
        // A refill after skipped latches can start below a previous extent.
        uint32_t pos = writes++;
        while (pos && buf_page_before(first->frame, batch[pos - 1]->frame)) {
            batch[pos] = batch[pos - 1];
            pos--;
        }
        batch[pos] = first;
    }
    buf_submit(batch, writes);
    return examined;
}

/* One batch, submitted in page order from the copies. No pin or latch outlives the call. Returns what the pick
 * examined. */
static uint32_t buf_clean_batch(buf_pool *pool, uint32_t max_pages)
{
    CN_ASSERT(os_rank_held() == 0);
    // The copies are reused only once the previous batch's writes are done.
    for (;;) {
        buf_requests_wait(pool, pool->clean_reqs, BUF_BATCH);
        os_mutex_lock(&pool->clean_lock);
        if (buf_requests_idle(pool->clean_reqs, BUF_BATCH)) break;
        os_mutex_unlock(&pool->clean_lock);
    }
    uint32_t examined = buf_clean_submit(pool, max_pages);
    os_mutex_unlock(&pool->clean_lock);
    return examined;
}

void buf_clean_ask(buf_pool *pool)
{
    CN_ASSERT(os_rank_held() == 0);
    os_mutex_lock(&pool->clean_lock);
    if (buf_requests_idle(pool->clean_reqs, BUF_BATCH)) (void)buf_clean_submit(pool, BUF_BATCH);
    os_mutex_unlock(&pool->clean_lock);
}

void buf_clean_step(buf_pool *pool, uint32_t max_pages)
{
    (void)buf_clean_batch(pool, max_pages);
    buf_shrink(pool);
}

uint32_t buf_clean_and_wait(buf_pool *pool)
{
    uint32_t examined = buf_clean_batch(pool, BUF_BATCH);
    buf_requests_wait(pool, pool->clean_reqs, BUF_BATCH);
    return examined;
}

static bool buf_flush_wants(const buf_frame *frame, uint8_t file, uint64_t max_gen)
{
    uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
    return buf_residency(state) == BUF_VALID && (state & (BUF_DIRTY | BUF_IO)) != 0 &&
           atomic_load_explicit(&frame->file, memory_order_relaxed) == file &&
           atomic_load_explicit(&frame->write_gen, memory_order_relaxed) <= max_gen;
}

/* Under the exclusive latch nobody reads the checksum that the frame is stamped with, and the frozen bytes are the
 * image. */
static bool buf_flush_claim(buf_pool *pool, const struct buf_slot *slot, buf_frame *frame)
{
    enum os_lock_rank rank = buf_rank(frame);
    sch_latch_excl(&frame->latch, rank);
    bool dirty = (atomic_load_explicit(&frame->state, memory_order_relaxed) & (BUF_DIRTY | BUF_IO)) == BUF_DIRTY;
    if (dirty) fmt_page_seal(frame->data, FMT_PAGE_SIZE, slot->seed);
    bool claimed = dirty && buf_claim(pool, frame);
    sch_latch_release_excl(&frame->latch, rank);
    return claimed;
}

/* A batch claimed before the file halted fails as its writes would have, without reaching the file. */
static void buf_flush_batch(buf_pool *pool, const struct buf_slot *slot, struct buf_request *reqs, uint32_t n)
{
    struct buf_request *batch[BUF_BATCH];
    for (uint32_t i = 0; i < n; i++) batch[i] = &reqs[i];
    if (atomic_load_explicit(&slot->halted, memory_order_acquire) == CN_OK) {
        buf_submit(batch, n);
        buf_requests_wait(pool, reqs, n);
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        reqs[i].io.status = CN_ERR_IO_HALTED;
        reqs[i].io.complete(&reqs[i].io);
    }
    // A collector blocked while waiting for one of these frames would wait for a completion that never comes.
    if (n != 0) os_io_wake(0);
}

cn_status buf_flush_gen(buf_pool *pool, uint8_t file, uint64_t max_gen)
{
    CN_ASSERT(os_rank_held() == 0);
    struct buf_slot *slot = buf_slot_of(pool, file);
    CN_ASSERT(atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_DB &&
              max_gen < atomic_load_explicit(&slot->epoch, memory_order_acquire));
    struct buf_request reqs[BUF_BATCH] = {0};
    for (bool found = true; found;) {
        cn_status halted = atomic_load_explicit(&slot->halted, memory_order_acquire);
        if (halted != CN_OK) return halted;
        found = false;
        uint32_t count = 0;
        uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_acquire);
        for (uint32_t i = 0; i < used; i++) {
            buf_frame *frame = buf_frame_at(pool, i);
            uint32_t bucket = 0;
            if (!buf_flush_wants(frame, file, max_gen) || !buf_grab(pool, frame, &bucket)) continue;
            os_mutex_unlock(buf_stripe(pool, bucket));
            if (buf_flush_wants(frame, file, max_gen)) {
                found = true;
                // A cleaner's write of an older image lands first. The frame stayed DIRTY if it changed after that
                // copy.
                sch_wait_frame(pool->sch, &frame->state, BUF_IO, BUF_IO);
                if (buf_flush_claim(pool, slot, frame))
                    buf_request_set(pool, &reqs[count++], frame, frame->data, OS_IO_WRITE);
            }
            buf_unpin(frame);
            if (count == BUF_BATCH) {
                buf_flush_batch(pool, slot, reqs, count);
                count = 0;
            }
        }
        buf_flush_batch(pool, slot, reqs, count);
    }
    return atomic_load_explicit(&slot->halted, memory_order_acquire);
}

/* With the frame grabbed and its stripe held: false when another pin, a read or a write holds it. Otherwise true, and
 * the frame is dropped when unlink is set. Unlocks. */
static bool buf_detach_one(buf_pool *pool, uint32_t bucket, buf_frame *frame, bool unlink)
{
    uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
    bool idle = atomic_load_explicit(&frame->pins, memory_order_acquire) == 1 && buf_residency(state) != BUF_READING &&
                (state & BUF_IO) == 0;
    if (idle && unlink) {
        buf_drop(pool, bucket, frame);
        return true;
    }
    os_mutex_unlock(buf_stripe(pool, bucket));
    buf_unpin(frame);
    return idle;
}

static bool buf_in_run(const buf_frame *frame, uint8_t file, uint64_t first, uint64_t end)
{
    uint64_t page_id = atomic_load_explicit(&frame->page_id, memory_order_relaxed);
    return atomic_load_explicit(&frame->file, memory_order_relaxed) == file && page_id >= first && page_id < end;
}

/* Checks the frames of [first, end), or drops them with unlink: by page id for a short run, else by a frame scan. */
static bool buf_detach_pass(buf_pool *pool, uint8_t file, uint64_t first, uint64_t end, bool unlink)
{
    bool idle = true;
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_acquire);
    if (end - first <= used) {
        for (uint64_t page_id = first; page_id < end && (idle || unlink); page_id++) {
            uint32_t bucket = buf_bucket(pool, file, page_id);
            os_mutex_lock(buf_stripe(pool, bucket));
            buf_frame *frame = buf_lookup(pool, bucket, file, page_id);
            if (frame == nullptr) {
                os_mutex_unlock(buf_stripe(pool, bucket));
                continue;
            }
            atomic_fetch_add_explicit(&frame->pins, 1, memory_order_acq_rel);
            bool done = buf_detach_one(pool, bucket, frame, unlink);
            idle = idle && done;
        }
        return idle;
    }
    for (uint32_t i = 0; i < used && (idle || unlink); i++) {
        buf_frame *frame = buf_frame_at(pool, i);
        uint32_t bucket = 0;
        if (buf_residency(atomic_load_explicit(&frame->state, memory_order_relaxed)) == BUF_FREE ||
            !buf_in_run(frame, file, first, end) || !buf_grab(pool, frame, &bucket))
            continue;
        if (!buf_in_run(frame, file, first, end)) {
            os_mutex_unlock(buf_stripe(pool, bucket));
            buf_unpin(frame);
            continue;
        }
        bool done = buf_detach_one(pool, bucket, frame, unlink);
        idle = idle && done;
    }
    return idle;
}

bool buf_pages_detach(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n)
{
    struct buf_slot *slot = buf_slot_of(pool, file);
    uint64_t end = 0;
    bool in_range = !ckd_add(&end, first_page, n);
    CN_ASSERT(in_range);
    if (!buf_detach_pass(pool, file, first_page, end, false) || !buf_detach_pass(pool, file, first_page, end, true))
        return false;
    // The run's evicted lost pages leave the list and the file's count.
    for (uint32_t i = 0; i < BUF_GONE_MAX && atomic_load_explicit(&slot->gone_count, memory_order_relaxed) != 0; i++) {
        uint64_t entry = atomic_load_explicit(&slot->gone[i], memory_order_relaxed);
        if (entry == 0 || entry - 1 < first_page || entry - 1 >= end ||
            !atomic_compare_exchange_strong_explicit(&slot->gone[i], &entry, 0, memory_order_relaxed,
                                                     memory_order_relaxed))
            continue;
        atomic_fetch_sub_explicit(&slot->gone_count, 1, memory_order_relaxed);
        atomic_fetch_sub_explicit(&slot->lost, 1, memory_order_release);
    }
    return true;
}

void buf_pages_detach_wait(buf_pool *pool, uint8_t file, uint64_t first_page, uint64_t n)
{
    CN_ASSERT(os_rank_held() == 0);
    uint64_t end = 0;
    bool in_range = !ckd_add(&end, first_page, n);
    CN_ASSERT(in_range);
    while (!buf_pages_detach(pool, file, first_page, n)) {
        // Waits out the run's reads and writes. A pin alone is a task's on another worker, held for one morsel; with
        // one worker it can only be the caller's own, which would hold the run forever.
        bool transfers = false;
        uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_acquire);
        for (uint32_t i = 0; i < used; i++) {
            buf_frame *frame = buf_frame_at(pool, i);
            uint32_t bucket = 0;
            if (buf_residency(atomic_load_explicit(&frame->state, memory_order_relaxed)) == BUF_FREE ||
                !buf_in_run(frame, file, first_page, end) || !buf_grab(pool, frame, &bucket))
                continue;
            os_mutex_unlock(buf_stripe(pool, bucket));
            uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
            transfers |= buf_residency(state) == BUF_READING || (state & BUF_IO) != 0;
            sch_wait_frame(pool->sch, &frame->state, BUF_RESIDENCY, BUF_READING);
            sch_wait_frame(pool->sch, &frame->state, BUF_IO, BUF_IO);
            buf_unpin(frame);
        }
        if (transfers) continue;
        CN_ASSERT(pool->n_workers > 1);
        _Atomic uint32_t tick = 0;
        os_park(&tick, 0, 1);
    }
}

void buf_discard_file(buf_pool *pool, uint8_t file)
{
    CN_ASSERT(os_rank_held() == 0);
    struct buf_slot *slot = buf_slot_of(pool, file);
    // A leased fix checks the lease under the stripe it links under. Once every stripe has been passed, the scans below
    // see each frame that such a fix linked with the old lease.
    atomic_fetch_add_explicit(&slot->lease, 1, memory_order_relaxed);
    for (uint32_t i = 0; i < BUF_STRIPES; i++) {
        os_mutex_lock(&pool->stripes[i]);
        os_mutex_unlock(&pool->stripes[i]);
    }
    for (bool again = true; again;) {
        again = false;
        uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_acquire);
        for (uint32_t i = 0; i < used; i++) {
            buf_frame *frame = buf_frame_at(pool, i);
            uint32_t bucket = 0;
            if (buf_residency(atomic_load_explicit(&frame->state, memory_order_relaxed)) == BUF_FREE ||
                atomic_load_explicit(&frame->file, memory_order_relaxed) != file || !buf_grab(pool, frame, &bucket))
                continue;
            uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
            bool ours = atomic_load_explicit(&frame->file, memory_order_relaxed) == file;
            bool in_flight = buf_residency(state) == BUF_READING || (state & BUF_IO) != 0;
            if (ours && !in_flight && buf_detach_one(pool, bucket, frame, true)) continue;
            if (ours && !in_flight) {
                // A scanner's pin, held for a moment.
                again = true;
                continue;
            }
            os_mutex_unlock(buf_stripe(pool, bucket));
            if (ours) {
                sch_wait_frame(pool->sch, &frame->state, BUF_RESIDENCY, BUF_READING);
                sch_wait_frame(pool->sch, &frame->state, BUF_IO, BUF_IO);
                again = true;
            }
            buf_unpin(frame);
        }
    }
    // Completions touch the frame and its slot only before they settle it or clear IO, which the passes waited for.
    buf_slot_free(pool, file);
}
