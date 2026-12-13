/* Fixing pages: hits, misses, latches, new pages, copies and read-ahead. */
#include "buf_internal.h"

enum : uint32_t { BUF_HDR_PAGE_ID_OFFSET = 8 };

static struct buf_worker *buf_worker(buf_pool *pool)
{
    uint32_t slot = os_thread_slot();
    CN_ASSERT(slot < pool->n_workers);
    return &pool->workers[slot];
}

/* Only the worker itself writes its counters, so a load and a store suffice. */
static void buf_count(_Atomic uint64_t *counter)
{
    atomic_store_explicit(counter, atomic_load_explicit(counter, memory_order_relaxed) + 1, memory_order_relaxed);
}

static void buf_pins_add(struct buf_worker *worker, int32_t delta)
{
    uint32_t pins = atomic_load_explicit(&worker->pins, memory_order_relaxed);
    atomic_store_explicit(&worker->pins, pins + (uint32_t)delta, memory_order_relaxed);
}

static void buf_pin_room(struct buf_worker *worker)
{
    CN_ASSERT(atomic_load_explicit(&worker->pins, memory_order_relaxed) < BUF_PIN_MAX);
}

/* The worker's reserve list when it was set for this file, else the cache's. */
static uint32_t buf_reserve_for(const struct buf_worker *worker, uint8_t file)
{
    uint32_t list = atomic_load_explicit(&worker->reserve, memory_order_relaxed);
    return list != BUF_LIST_CACHE && (list - 1) / 2 == file ? list : BUF_LIST_CACHE;
}

static void buf_latch_take(buf_frame *frame, enum buf_mode mode)
{
    if (mode == BUF_SHARED)
        sch_latch_shared(&frame->latch, buf_rank(frame));
    else if (mode == BUF_EXCLUSIVE)
        sch_latch_excl(&frame->latch, buf_rank(frame));
}

/* The page's offset in its file; false for an id no file can hold. */
static bool buf_offset(uint64_t page_id, uint64_t *offset)
{
    return !ckd_mul(offset, page_id, (uint64_t)FMT_PAGE_SIZE);
}

/* Sets the key and what a read must find, before the frame is linked or turns READING again. */
static void buf_expect(buf_frame *frame, uint8_t file, uint64_t page_id, fmt_pref expect, uint8_t type, uint32_t tree)
{
    atomic_store_explicit(&frame->file, file, memory_order_relaxed);
    atomic_store_explicit(&frame->page_id, page_id, memory_order_relaxed);
    atomic_store_explicit(&frame->write_gen, expect.write_gen, memory_order_relaxed);
    frame->type = type;
    frame->tree = tree;
    atomic_fetch_and_explicit(&frame->state, ~BUF_OWNER_MARKS, memory_order_relaxed);
    buf_settle(frame, BUF_READING);
}

static void buf_read_prepare(buf_pool *pool, struct buf_request *req, buf_frame *frame)
{
    const struct buf_slot *slot = &pool->slots[atomic_load_explicit(&frame->file, memory_order_relaxed)];
    req->frame = frame;
    req->io.file = slot->file;
    req->io.offset = atomic_load_explicit(&frame->page_id, memory_order_relaxed) * FMT_PAGE_SIZE;
    req->io.buf = frame->data;
    req->io.len = FMT_PAGE_SIZE;
    req->io.op = OS_IO_READ;
    req->io.complete = buf_read_done;
    req->io.owner = pool;
    if (atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_TEMP)
        base_obs_add(BASE_OBS_TEMP_READ, FMT_PAGE_SIZE);
    else
        base_obs_add(BASE_OBS_PAGES_READ, 1);
}

/* A resident page answers only the generation, type and tree it holds; a temp page its id alone. */
static bool buf_matches(buf_pool *pool, const buf_frame *frame, uint64_t write_gen, uint8_t type, uint32_t tree)
{
    uint32_t file = atomic_load_explicit(&frame->file, memory_order_relaxed);
    if (atomic_load_explicit(&pool->slots[file].kind, memory_order_relaxed) == BUF_FILE_TEMP) return true;
    return atomic_load_explicit(&frame->write_gen, memory_order_relaxed) == write_gen && frame->type == type &&
           frame->tree == tree;
}

/* buf_fix, and with leased the binding's lease, checked under the stripe that pins or links the frame: a discard
 * advances it, then passes every stripe before it scans, so it either sees that frame or the fix sees the new lease. */
static cn_status buf_fix_at(buf_pool *pool, uint8_t file, bool leased, uint32_t lease, fmt_pref expect,
                            uint8_t expect_type, uint32_t expect_tree, enum buf_mode mode, buf_frame **out)
{
    *out = nullptr;
    CN_ASSERT(mode <= BUF_EXCLUSIVE);
    CN_ASSERT(file < BUF_FILES);
    // A leased fix may name a slot discarded meanwhile, so it reads the slot without asserting it is bound.
    const struct buf_slot *slot = leased ? &pool->slots[file] : buf_slot_of(pool, file);
    struct buf_worker *worker = buf_worker(pool);
    buf_pin_room(worker);
    uint64_t offset = 0;
    if (!buf_offset(expect.page_id, &offset)) return CN_ERR_CORRUPT_PAGE;
    uint32_t bucket = buf_bucket(pool, file, expect.page_id);
    os_mutex *stripe = buf_stripe(pool, bucket);
    buf_frame *spare = nullptr, *frame = nullptr;
    bool must_read = false;
    cn_status status = CN_OK;
    for (;;) {
        os_mutex_lock(stripe);
        if (leased && atomic_load_explicit(&slot->lease, memory_order_relaxed) != lease) {
            status = CN_ERR_HANDLE_CLOSED;
            frame = nullptr;
            break;
        }
        frame = buf_lookup(pool, bucket, file, expect.page_id);
        cn_status lost = buf_miss_status(slot, expect.page_id);
        if (frame != nullptr) {
            uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
            if ((state & BUF_LOST) != 0 || (buf_residency(state) == BUF_DOOMED && lost != CN_OK)) {
                status = (state & BUF_LOST) != 0 ? atomic_load_explicit(&frame->error, memory_order_relaxed) : lost;
                frame = nullptr;
            } else {
                // A failed read is tried again; whoever still waits on it then waits for this read.
                atomic_fetch_add_explicit(&frame->pins, 1, memory_order_acq_rel);
                must_read = buf_residency(state) == BUF_DOOMED;
                if (must_read) buf_expect(frame, file, expect.page_id, expect, expect_type, expect_tree);
            }
            break;
        }
        if (lost != CN_OK) {
            status = lost;
            break;
        }
        if (spare != nullptr) {
            frame = spare;
            spare = nullptr;
            buf_expect(frame, file, expect.page_id, expect, expect_type, expect_tree);
            buf_link(pool, bucket, frame);
            must_read = true;
            break;
        }
        os_mutex_unlock(stripe);
        cn_status taken = buf_frame_take(pool, true, buf_reserve_for(worker, file), &spare);
        if (taken != CN_OK) spare = buf_frame_take_lost(pool);
        if (spare == nullptr) return taken;
    }
    os_mutex_unlock(stripe);
    if (spare != nullptr) buf_frame_free(pool, spare);
    if (frame == nullptr) return status;

    if (must_read) {
        struct buf_request req = {0};
        struct buf_request *batch = &req;
        buf_read_prepare(pool, &req, frame);
        buf_submit(&batch, 1);
        sch_wait_io(pool->sch, &req.io);
    }
    // A resident page has no read to wait for, and the wait reads the clock twice to time itself.
    uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
    while (buf_residency(state) == BUF_READING) {
        sch_wait_frame(pool->sch, &frame->state, BUF_RESIDENCY, BUF_READING);
        state = atomic_load_explicit(&frame->state, memory_order_acquire);
    }
    status = buf_residency(state) == BUF_DOOMED ? atomic_load_explicit(&frame->error, memory_order_relaxed) : CN_OK;
    if (status == CN_OK && !buf_matches(pool, frame, expect.write_gen, expect_type, expect_tree))
        status = CN_ERR_CORRUPT_PAGE;
    if (status != CN_OK) {
        buf_unpin(frame);
        return status;
    }
    if ((state & BUF_CHECKED) == 0) atomic_fetch_or_explicit(&frame->state, BUF_CHECKED, memory_order_relaxed);
    if (must_read) {
        buf_count(&worker->misses);
    } else {
        buf_count(&worker->hits);
        atomic_fetch_or_explicit(&frame->state, BUF_REF, memory_order_relaxed);
    }
    buf_pins_add(worker, 1);
    buf_latch_take(frame, mode);
    *out = frame;
    return CN_OK;
}

cn_status buf_fix(buf_pool *pool, uint8_t file, fmt_pref expect, uint8_t expect_type, uint32_t expect_tree,
                  enum buf_mode mode, buf_frame **out)
{
    return buf_fix_at(pool, file, false, 0, expect, expect_type, expect_tree, mode, out);
}

cn_status buf_fix_leased(buf_pool *pool, uint8_t file, uint32_t lease, fmt_pref expect, uint8_t expect_type,
                         uint32_t expect_tree, enum buf_mode mode, buf_frame **out)
{
    return buf_fix_at(pool, file, true, lease, expect, expect_type, expect_tree, mode, out);
}

uint32_t buf_file_lease(buf_pool *pool, uint8_t file)
{
    return atomic_load_explicit(&buf_slot_of(pool, file)->lease, memory_order_relaxed);
}

bool buf_try_fix_resident(buf_pool *pool, uint8_t file, fmt_pref expect, enum buf_mode mode, buf_frame **out)
{
    *out = nullptr;
    CN_ASSERT(mode <= BUF_EXCLUSIVE);
    (void)buf_slot_of(pool, file);
    struct buf_worker *worker = buf_worker(pool);
    buf_pin_room(worker);
    uint32_t bucket = buf_bucket(pool, file, expect.page_id);
    os_mutex *stripe = buf_stripe(pool, bucket);
    os_mutex_lock(stripe);
    buf_frame *frame = buf_lookup(pool, bucket, file, expect.page_id);
    uint32_t state = frame != nullptr ? atomic_load_explicit(&frame->state, memory_order_acquire) : 0;
    // A read-ahead page is handed out only once a fix compared its type and tree.
    bool valid = buf_residency(state) == BUF_VALID && (state & BUF_CHECKED) != 0;
    if (valid) atomic_fetch_add_explicit(&frame->pins, 1, memory_order_acq_rel);
    os_mutex_unlock(stripe);
    if (!valid) return false;
    // A mismatch is left to buf_fix, which reports it.
    if (!buf_matches(pool, frame, expect.write_gen, frame->type, frame->tree)) {
        buf_unpin(frame);
        return false;
    }
    buf_count(&worker->hits);
    atomic_fetch_or_explicit(&frame->state, BUF_REF, memory_order_relaxed);
    buf_pins_add(worker, 1);
    buf_latch_take(frame, mode);
    *out = frame;
    return true;
}

bool buf_fix_lost(buf_pool *pool, uint8_t file, uint64_t page_id, buf_frame **out)
{
    *out = nullptr;
    (void)buf_slot_of(pool, file);
    struct buf_worker *worker = buf_worker(pool);
    buf_pin_room(worker);
    uint32_t bucket = buf_bucket(pool, file, page_id);
    os_mutex *stripe = buf_stripe(pool, bucket);
    os_mutex_lock(stripe);
    buf_frame *frame = buf_lookup(pool, bucket, file, page_id);
    bool lost = frame != nullptr && (atomic_load_explicit(&frame->state, memory_order_acquire) & BUF_LOST) != 0;
    if (lost) atomic_fetch_add_explicit(&frame->pins, 1, memory_order_acq_rel);
    os_mutex_unlock(stripe);
    if (!lost) return false;
    buf_pins_add(worker, 1);
    *out = frame;
    return true;
}

uint32_t buf_pins_held(buf_pool *pool)
{
    return atomic_load_explicit(&buf_worker(pool)->pins, memory_order_relaxed);
}

void buf_unfix(buf_pool *pool, buf_frame *frame, enum buf_mode mode)
{
    struct buf_worker *worker = buf_worker(pool);
    CN_ASSERT(atomic_load_explicit(&worker->pins, memory_order_relaxed) != 0);
    if (mode == BUF_SHARED)
        sch_latch_release_shared(&frame->latch, buf_rank(frame));
    else if (mode == BUF_EXCLUSIVE)
        sch_latch_release_excl(&frame->latch, buf_rank(frame));
    buf_unpin(frame);
    buf_pins_add(worker, -1);
}

void buf_latch(buf_pool *pool, buf_frame *frame, enum buf_mode mode)
{
    (void)pool;
    CN_ASSERT(mode == BUF_SHARED || mode == BUF_EXCLUSIVE);
    buf_latch_take(frame, mode);
}

// cppcheck-suppress constParameterPointer ; callers write the page through the result
uint8_t *buf_data(buf_frame *frame)
{
    return frame->data;
}

// cppcheck-suppress constParameterPointer ; the state word is atomic
bool buf_shape_checked(buf_frame *frame)
{
    return (atomic_load_explicit(&frame->state, memory_order_relaxed) & BUF_SHAPED) != 0;
}

void buf_shape_set(buf_frame *frame)
{
    atomic_fetch_or_explicit(&frame->state, BUF_SHAPED, memory_order_relaxed);
}

// cppcheck-suppress constParameterPointer ; the state word is atomic
bool buf_part_checked(buf_frame *frame, uint32_t part)
{
    return part < BUF_BLOCK_MARKS &&
           (atomic_load_explicit(&frame->state, memory_order_relaxed) >> (BUF_BLOCK_SHIFT + part) & 1) != 0;
}

void buf_part_set(buf_frame *frame, uint32_t part)
{
    if (part < BUF_BLOCK_MARKS)
        atomic_fetch_or_explicit(&frame->state, 1u << (BUF_BLOCK_SHIFT + part), memory_order_relaxed);
}

/* What a new page of the file gets: the halt of a database file, or a temp file's lost pages. */
static cn_status buf_write_status(const struct buf_slot *slot)
{
    cn_status halted = atomic_load_explicit(&slot->halted, memory_order_acquire);
    return halted != CN_OK ? halted : buf_lost_status(slot);
}

/* A frame for a page the caller just allocated, in the file's epoch, linked, dirty, latched exclusive and pinned. A
 * stale frame of the id, left from before the id was freed, is dropped once no read, write or pin holds it; a caller
 * holding latches cannot wait for that and gets CN_ERR_NO_FRAME. */
static cn_status buf_create(buf_pool *pool, uint8_t file, uint64_t page_id, uint8_t type, uint32_t tree,
                            buf_frame **out)
{
    *out = nullptr;
    struct buf_slot *slot = buf_slot_of(pool, file);
    struct buf_worker *worker = buf_worker(pool);
    buf_pin_room(worker);
    CN_TRY(buf_write_status(slot));
    uint64_t offset = 0;
    bool addressable = buf_offset(page_id, &offset);
    CN_ASSERT(addressable);
    bool may_wait = os_rank_held() == 0;
    uint32_t bucket = buf_bucket(pool, file, page_id);
    os_mutex *stripe = buf_stripe(pool, bucket);
    buf_frame *frame = nullptr;
    for (;;) {
        os_mutex_lock(stripe);
        buf_frame *stale = buf_lookup(pool, bucket, file, page_id);
        if (stale == nullptr && frame != nullptr) break;
        if (stale == nullptr) {
            os_mutex_unlock(stripe);
            cn_status taken = buf_frame_take(pool, may_wait, buf_reserve_for(worker, file), &frame);
            // Cleaning for this frame may have lost a page of the file, which then takes no frame from another.
            cn_status failed = buf_write_status(slot);
            if (failed != CN_OK && frame != nullptr) buf_frame_free(pool, frame);
            if (failed != CN_OK) return failed;
            if (taken != CN_OK) {
                frame = buf_frame_take_lost(pool);
                if (frame == nullptr) return taken;
            }
            continue;
        }
        atomic_fetch_add_explicit(&stale->pins, 1, memory_order_acq_rel);
        uint32_t state = atomic_load_explicit(&stale->state, memory_order_acquire);
        if (buf_residency(state) != BUF_READING && (state & BUF_IO) == 0 &&
            atomic_load_explicit(&stale->pins, memory_order_relaxed) == 1) {
            buf_drop(pool, bucket, stale);
            continue;
        }
        os_mutex_unlock(stripe);
        if (may_wait) {
            sch_wait_frame(pool->sch, &stale->state, BUF_RESIDENCY, BUF_READING);
            sch_wait_frame(pool->sch, &stale->state, BUF_IO, BUF_IO);
        }
        buf_unpin(stale);
        if (!may_wait) {
            if (frame != nullptr) buf_frame_free(pool, frame);
            return CN_ERR_NO_FRAME;
        }
    }
    atomic_store_explicit(&frame->file, file, memory_order_relaxed);
    atomic_store_explicit(&frame->page_id, page_id, memory_order_relaxed);
    atomic_store_explicit(&frame->write_gen, atomic_load_explicit(&slot->epoch, memory_order_acquire),
                          memory_order_relaxed);
    frame->type = type;
    frame->tree = tree;
    atomic_store_explicit(&frame->state, BUF_VALID | BUF_DIRTY | BUF_CHECKED, memory_order_relaxed);
    // Nobody latches a frame linked nowhere, so the latch is free even with the stripe held.
    bool latched = sch_latch_try_excl(&frame->latch, buf_rank(frame));
    CN_ASSERT(latched);
    buf_link(pool, bucket, frame);
    os_mutex_unlock(stripe);
    buf_dirty_count(pool, frame, 1);
    buf_pins_add(worker, 1);
    *out = frame;
    return CN_OK;
}

/* Writes the page id and generation into a page header. */
static void buf_stamp(uint8_t *data, uint64_t page_id, uint64_t write_gen)
{
    base_wcursor cur = {data + BUF_HDR_PAGE_ID_OFFSET, data + FMT_PAGE_HDR_BYTES};
    bool stamped = base_wr_u64le(&cur, page_id) && base_wr_u64le(&cur, write_gen);
    CN_ASSERT(stamped);
}

cn_status buf_new(buf_pool *pool, uint8_t file, uint64_t page_id, uint8_t type, uint32_t tree, buf_frame **out)
{
    CN_TRY(buf_create(pool, file, page_id, type, tree, out));
    buf_frame *frame = *out;
    struct fmt_page_hdr hdr = {.page_type = type,
                               .level = type == FMT_PAGE_INNER ? 1 : 0,
                               .page_id = page_id,
                               .write_gen = atomic_load_explicit(&frame->write_gen, memory_order_relaxed),
                               .tree_id = tree,
                               .free_off = FMT_PAGE_HDR_BYTES};
    memset(frame->data, 0, FMT_PAGE_SIZE);
    base_wcursor cur = {frame->data, frame->data + FMT_PAGE_HDR_BYTES};
    bool encoded = fmt_page_hdr_encode(&hdr, &cur);
    CN_ASSERT(encoded);
    return CN_OK;
}

cn_status buf_cow(buf_pool *pool, buf_frame *old, uint64_t new_page_id, buf_frame **out)
{
    uint8_t file = (uint8_t)atomic_load_explicit(&old->file, memory_order_relaxed);
    CN_ASSERT(new_page_id != atomic_load_explicit(&old->page_id, memory_order_relaxed));
    CN_TRY(buf_create(pool, file, new_page_id, old->type, old->tree, out));
    buf_frame *frame = *out;
    memcpy(frame->data, old->data, FMT_PAGE_SIZE);
    buf_stamp(frame->data, new_page_id, atomic_load_explicit(&frame->write_gen, memory_order_relaxed));
    return CN_OK;
}

cn_status buf_with_reserve(buf_pool *pool, uint8_t file, mem_account account, cn_status (*body)(void *arg), void *arg)
{
    CN_ASSERT(account == MEM_ACC_RES_COMMIT || account == MEM_ACC_RES_CKPT);
    CN_ASSERT(atomic_load_explicit(&buf_slot_of(pool, file)->kind, memory_order_relaxed) == BUF_FILE_DB);
    // body runs inside this call, so the reserve can neither outlive it nor follow the task to another worker.
    struct buf_worker *worker = buf_worker(pool);
    uint32_t outer = atomic_load_explicit(&worker->reserve, memory_order_relaxed);
    atomic_store_explicit(&worker->reserve, buf_reserve_list(file, account == MEM_ACC_RES_CKPT), memory_order_relaxed);
    cn_status status = body(arg);
    atomic_store_explicit(&worker->reserve, outer, memory_order_relaxed);
    return status;
}

bool buf_needs_cow(buf_pool *pool, buf_frame *frame)
{
    uint8_t file = (uint8_t)atomic_load_explicit(&frame->file, memory_order_relaxed);
    return atomic_load_explicit(&frame->write_gen, memory_order_relaxed) < buf_epoch(pool, file);
}

void buf_mark_dirty(buf_pool *pool, buf_frame *frame)
{
    CN_ASSERT((atomic_load_explicit(&frame->latch, memory_order_relaxed) & SCH_LATCH_EXCLUSIVE) != 0);
    CN_ASSERT(!buf_needs_cow(pool, frame));
    uint32_t before = atomic_fetch_or_explicit(&frame->state, BUF_DIRTY, memory_order_release);
    if ((before & BUF_DIRTY) == 0) buf_dirty_count(pool, frame, 1);
}

/* Reads read-ahead may start before free and clean unreferenced frames fall below the floor of the cache it has
 * filled. A frame both pinned and dirty counts twice, so the estimate errs toward pausing. */
static uint64_t buf_read_ahead_room(const buf_pool *pool)
{
    if (atomic_load_explicit(&pool->frames_attached, memory_order_relaxed) < pool->floor_frames) return UINT64_MAX;
    uint64_t busy = atomic_load_explicit(&pool->frames_dirty, memory_order_relaxed) +
                    atomic_load_explicit(&pool->frames_writing, memory_order_relaxed);
    for (uint32_t i = 0; i < pool->n_workers; i++)
        busy += atomic_load_explicit(&pool->workers[i].pins, memory_order_relaxed);
    uint64_t resident = atomic_load_explicit(&pool->frames_resident, memory_order_relaxed);
    // Resident reserve frames and lost temp pages never come back to the cache.
    busy += atomic_load_explicit(&pool->reserve_frames, memory_order_relaxed) -
            atomic_load_explicit(&pool->reserve_listed, memory_order_relaxed);
    for (uint32_t file = 0; file < BUF_FILES; file++)
        busy += atomic_load_explicit(&pool->slots[file].lost, memory_order_relaxed);
    uint64_t spare =
        atomic_load_explicit(&pool->free_count, memory_order_relaxed) + (resident > busy ? resident - busy : 0);
    return spare > pool->floor_frames ? spare - pool->floor_frames : 0;
}

static struct buf_request *buf_request_claim(buf_pool *pool)
{
    for (uint32_t i = 0; i < BUF_PREFETCH_MAX; i++) {
        uint32_t idle = 1;
        if (atomic_compare_exchange_strong_explicit(&pool->prefetch_reqs[i].io.done, &idle, 3, memory_order_acquire,
                                                    memory_order_relaxed))
            return &pool->prefetch_reqs[i];
    }
    return nullptr;
}

void buf_prefetch(buf_pool *pool, uint8_t file, const fmt_pref *prefs, uint32_t n)
{
    CN_ASSERT(n <= BUF_PREFETCH_MAX);
    const struct buf_slot *slot = buf_slot_of(pool, file);
    struct buf_request *batch[BUF_PREFETCH_MAX];
    uint32_t count = 0;
    uint64_t room = buf_read_ahead_room(pool);
    for (uint32_t i = 0; i < n && count < room; i++) {
        uint64_t offset = 0;
        if (!buf_offset(prefs[i].page_id, &offset) || buf_miss_status(slot, prefs[i].page_id) != CN_OK) continue;
        uint32_t bucket = buf_bucket(pool, file, prefs[i].page_id);
        os_mutex *stripe = buf_stripe(pool, bucket);
        os_mutex_lock(stripe);
        bool resident = buf_lookup(pool, bucket, file, prefs[i].page_id) != nullptr;
        os_mutex_unlock(stripe);
        if (resident) continue;
        struct buf_request *req = buf_request_claim(pool);
        buf_frame *frame = nullptr;
        if (req == nullptr || buf_frame_take(pool, false, BUF_LIST_CACHE, &frame) != CN_OK) {
            if (req != nullptr) atomic_store_explicit(&req->io.done, 1, memory_order_release);
            break;
        }
        os_mutex_lock(stripe);
        resident = buf_lookup(pool, bucket, file, prefs[i].page_id) != nullptr;
        // Rechecked under the stripe: a lost page evicted since the entry leaves only a stale image on disk.
        bool gone = !resident && buf_miss_status(slot, prefs[i].page_id) != CN_OK;
        if (!resident && !gone) {
            buf_expect(frame, file, prefs[i].page_id, prefs[i], 0, 0);
            buf_link(pool, bucket, frame);
        }
        os_mutex_unlock(stripe);
        if (resident || gone) {
            buf_frame_free(pool, frame);
            atomic_store_explicit(&req->io.done, 1, memory_order_release);
            continue;
        }
        buf_read_prepare(pool, req, frame);
        // A READING frame is neither evicted nor detached, so the read needs no pin.
        buf_unpin(frame);
        batch[count++] = req;
    }
    if (atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_TEMP && buf_read_extent(pool, batch, count))
        return;
    buf_submit(batch, count);
}
