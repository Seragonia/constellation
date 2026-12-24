/* The temp space: its limit, the free-extent stack and its trunks, temp pages, and whole-extent transfers. */
#include "tmp_internal.h"

static_assert(sizeof(struct tmp_space) <= MEM_SLAB_BYTES);
static_assert(24 + 8 * TMP_TRUNK_IDS == TMP_TRUNK_BYTES);

cn_status tmp_space_open(mem_runtime *runtime, mem_account account, struct sch *sch, buf_pool *pool, os_file *file,
                         uint64_t temp_max_bytes, struct tmp_space **out)
{
    *out = nullptr;
    uint32_t logical_sector = 0, physical_sector = 0;
    bool direct = false;
    CN_TRY(os_file_io_geometry(file, &logical_sector, &physical_sector, &direct));
    // Trunks and temp pages move one page at a time.
    if (logical_sector > FMT_PAGE_SIZE || physical_sector > FMT_PAGE_SIZE) return CN_ERR_SECTOR_SIZE;
    mem_slab slab = {0};
    CN_TRY(mem_slab_get(runtime, account, &slab));
    struct tmp_space *space = slab.ptr;
    memset(space, 0, sizeof(*space));
    uint64_t limit = temp_max_bytes / TMP_EXTENT_BYTES;
    space->limit = temp_max_bytes == 0 || limit > TMP_FILE_EXTENTS_MAX ? TMP_FILE_EXTENTS_MAX : limit;
    space->max_bytes = temp_max_bytes;
    space->runtime = runtime;
    space->sch = sch;
    space->pool = pool;
    space->file = file;
    space->account = account;
    space->disk_head = TMP_NONE;
    atomic_store_explicit(&space->next_stream, 1, memory_order_relaxed);
    cn_status status = buf_file_attach(pool, file, true, 0, &space->slot);
    if (status != CN_OK) {
        mem_slab_put(runtime, account, slab);
        return status;
    }
    os_mutex_init(&space->lock, OS_RANK_SM_STATE);
    *out = space;
    return CN_OK;
}

void tmp_space_close(struct tmp_space *space)
{
    if (space == nullptr) return;
    // As before a new transfer: the collector lets go of the request only once it has stored done.
    if (space->trunk_io.owner != nullptr) sch_wait_io(space->sch, &space->trunk_io);
    buf_discard_file(space->pool, space->slot);
    os_mutex_deinit(&space->lock);
    mem_slab_put(space->runtime, space->account, (mem_slab){space});
}

uint64_t tmp_space_new_id(struct tmp_space *space)
{
    return atomic_fetch_add_explicit(&space->next_stream, 1, memory_order_relaxed);
}

uint8_t tmp_space_slot(const struct tmp_space *space)
{
    return space->slot;
}

struct sch *tmp_scheduler(struct tmp_space *space)
{
    return space->sch;
}

void tmp_space_stats(struct tmp_space *space, struct tmp_stats *out)
{
    os_mutex_lock(&space->lock);
    *out = (struct tmp_stats){.extents_used = space->used,
                              .database_bytes = space->database_bytes,
                              .max_bytes = space->max_bytes,
                              .extents_peak = space->peak,
                              .extents_free = space->ram_count + space->disk_free,
                              .file_extents = space->high_water};
    os_mutex_unlock(&space->lock);
}

/* Only creation and the serialized space-map grower resize the private database. */
cn_status tmp_database_resize(struct tmp_space *space, os_file *file, uint64_t bytes)
{
    os_mutex_lock(&space->lock);
    uint64_t old = space->database_bytes;
    uint64_t max = space->max_bytes;
    if (max && (bytes > max || space->used > (max - bytes) / TMP_EXTENT_BYTES)) {
        os_mutex_unlock(&space->lock);
        return CN_ERR_TEMP_FULL;
    }
    if (bytes > old) space->database_bytes = bytes;
    os_mutex_unlock(&space->lock);
    cn_status status = os_file_resize(file, bytes);
    os_mutex_lock(&space->lock);
    space->database_bytes = status == CN_OK ? bytes : old;
    os_mutex_unlock(&space->lock);
    return status;
}

cn_status tmp_extent_io(struct tmp_space *space, struct base_error *error, uint8_t direction, uint64_t extent,
                        uint8_t *bytes)
{
    os_io req = {.file = space->file,
                 .offset = extent * TMP_EXTENT_BYTES,
                 .buf = bytes,
                 .len = TMP_EXTENT_BYTES,
                 .op = direction};
    os_io *batch = &req;
    cn_status status = os_io_submit(&batch, 1);
    if (status == CN_OK) {
        base_obs_add(direction == OS_IO_READ ? BASE_OBS_TEMP_READ : BASE_OBS_TEMP_WRITTEN, TMP_EXTENT_BYTES);
        sch_wait_io(space->sch, &req);
        status = req.status == CN_ERR_CORRUPT_TRUNCATED ? CN_ERR_CORRUPT_TEMP : req.status;
    }
    if (status == CN_OK) return CN_OK;
    return base_error_set(error, status, 0, direction == OS_IO_READ ? "temp read failed" : "temp write failed");
}

/* Seeded with the sequence of the trunk, which is unique per spill, so anything else in its place fails. */
static uint32_t tmp_trunk_crc(const uint8_t *trunk, uint64_t seq)
{
    uint8_t seed[8];
    base_wcursor cur = {seed, seed + sizeof(seed)};
    bool written = base_wr_u64le(&cur, seq);
    CN_ASSERT(written);
    return base_crc32c(base_crc32c(0, seed, sizeof(seed)), trunk + 4, TMP_TRUNK_BYTES - 4);
}

static void tmp_trunk_complete(os_io *req)
{
    struct tmp_space *space = req->owner;
    atomic_store_explicit(&space->trunk_state, TMP_TRUNK_DONE, memory_order_release);
}

static void tmp_trunk_wait(struct tmp_space *space)
{
    os_mutex_unlock(&space->lock);
    sch_wait_frame(space->sch, &space->trunk_state, UINT32_MAX, TMP_TRUNK_BUSY);
    os_mutex_lock(&space->lock);
}

/* Holding the lock with no transfer in flight: moves the trunk buffer to or from extent, then waits for it. */
static void tmp_trunk_start(struct tmp_space *space, uint8_t direction, uint64_t extent)
{
    atomic_store_explicit(&space->trunk_state, TMP_TRUNK_BUSY, memory_order_relaxed);
    os_mutex_unlock(&space->lock);
    // The collector of the last transfer stores its done word after the signal of the handler, so it may still hold the
    // request.
    if (space->trunk_io.owner != nullptr) sch_wait_io(space->sch, &space->trunk_io);
    space->trunk_io = (os_io){.file = space->file,
                              .offset = extent * TMP_EXTENT_BYTES,
                              .buf = space->trunk,
                              .len = TMP_TRUNK_BYTES,
                              .op = direction,
                              .complete = tmp_trunk_complete,
                              .owner = space};
    os_io *batch = &space->trunk_io;
    cn_status status = os_io_submit(&batch, 1);
    if (status != CN_OK) {
        space->trunk_io.status = status;
        atomic_store_explicit(&space->trunk_io.done, 1, memory_order_release);
        // The state comes last: a thread that sees it may apply the transfer and start the next one.
        tmp_trunk_complete(&space->trunk_io);
        // A collector blocked for this transfer would wait for nothing.
        os_io_wake(0);
    }
    sch_wait_frame(space->sch, &space->trunk_state, UINT32_MAX, TMP_TRUNK_BUSY);
    os_mutex_lock(&space->lock);
}

static void tmp_space_count(struct tmp_space *space, uint64_t lost)
{
    space->used += lost;
    if (space->used > space->peak) space->peak = space->used;
}

static bool tmp_trunk_load(struct tmp_space *space)
{
    base_cursor cur = {space->trunk, space->trunk + TMP_TRUNK_BYTES};
    uint32_t crc = 0, zero = 0;
    uint64_t next = 0, next_seq = 0;
    bool read = base_rd_u32le(&cur, &crc) && base_rd_u32le(&cur, &zero) && base_rd_u64le(&cur, &next) &&
                base_rd_u64le(&cur, &next_seq);
    CN_ASSERT(read);
    // The CRC covers the zero word and its seed is written once, so only the trunk that was spilled last at this place
    // passes.
    if (crc != tmp_trunk_crc(space->trunk, space->disk_seq)) return false;
    for (uint32_t i = 0; read && i < TMP_TRUNK_IDS; i++) read = base_rd_u64le(&cur, &space->ram[i]);
    CN_ASSERT(read);
    space->ram[TMP_TRUNK_IDS] = space->disk_head;
    space->ram_count = TMP_RAM_IDS;
    space->disk_free -= TMP_RAM_IDS;
    space->disk_head = next;
    space->disk_seq = next_seq;
    return true;
}

/* Called with the lock held after a trunk transfer has completed: applies it, and returns the error of a load that
 * failed. A spill that did not land and a trunk with bad bytes lose their extents until the space closes, which keeps
 * the owner of every other extent exact. A failed read keeps the list for the next take. */
static cn_status tmp_trunk_finish(struct tmp_space *space)
{
    const os_io *req = &space->trunk_io;
    cn_status status = req->status;
    atomic_store_explicit(&space->trunk_state, TMP_TRUNK_IDLE, memory_order_relaxed);
    if (req->op == OS_IO_WRITE) {
        if (status != CN_OK) {
            space->disk_head = space->spill_prev_head;
            space->disk_seq = space->spill_prev_seq;
            space->disk_free -= TMP_RAM_IDS;
            tmp_space_count(space, TMP_RAM_IDS);
        }
        return CN_OK;
    }
    // Frees that refilled ram meanwhile leave the trunk on disk for later.
    if (space->ram_count > 0 || (status != CN_OK && status != CN_ERR_CORRUPT_TRUNCATED)) return status;
    if (status != CN_OK || !tmp_trunk_load(space)) {
        tmp_space_count(space, space->disk_free);
        space->disk_free = 0;
        space->disk_head = TMP_NONE;
    }
    return CN_OK;
}

cn_status tmp_extent_group(struct tmp_space *space, struct base_error *error, uint64_t *out, uint32_t *count)
{
    *out = TMP_NONE;
    os_mutex_lock(&space->lock);
    for (;;) {
        uint32_t state = atomic_load_explicit(&space->trunk_state, memory_order_acquire);
        cn_status loaded = state == TMP_TRUNK_DONE ? tmp_trunk_finish(space) : CN_OK;
        if (loaded != CN_OK && space->ram_count == 0) {
            os_mutex_unlock(&space->lock);
            return base_error_set(error, loaded, 0, "temp read failed");
        }
        if (state == TMP_TRUNK_DONE) continue;
        if (space->used >= space->limit ||
            (space->max_bytes && space->used >= (space->max_bytes - space->database_bytes) / TMP_EXTENT_BYTES)) {
            os_mutex_unlock(&space->lock);
            return base_error_set(error, CN_ERR_TEMP_FULL, 0, "temp space limit reached");
        }
        if (space->ram_count > 0) {
            *out = space->ram[--space->ram_count];
            break;
        }
        // With no free extent, used equals high_water, so the file stays within the limit.
        if (space->disk_head == TMP_NONE) {
            *out = space->high_water++;
            // A write past the end of the file makes the OS grow the file within that write, which waits for the file
            // system's own log. The file therefore grows ahead in steps instead. When a step fails, the write itself
            // grows the file.
            if (*out >= space->sized) {
                const uint64_t room = space->limit - *out;
                const uint64_t sized = *out + (room < TMP_GROW_EXTENTS ? room : TMP_GROW_EXTENTS);
                if (os_file_resize(space->file, sized * TMP_EXTENT_BYTES) == CN_OK) space->sized = sized;
            }
            break;
        }
        if (state == TMP_TRUNK_BUSY)
            tmp_trunk_wait(space);
        else
            tmp_trunk_start(space, OS_IO_READ, space->disk_head);
    }
    uint32_t n = 1;
    // Reserve neighbours only without a user quota. An unused reservation must never cause TEMP_FULL.
    if (!space->max_bytes && count != nullptr) {
        while (n < TMP_DEPTH && space->ram_count && space->ram[space->ram_count - 1] + 1 == *out) {
            *out = space->ram[--space->ram_count];
            n++;
        }
        if (*out + n == space->high_water) {
            while (n < TMP_DEPTH && space->high_water < space->sized) {
                space->high_water++;
                n++;
            }
        }
        *count = n - 1;
    }
    tmp_space_count(space, n);
    os_mutex_unlock(&space->lock);
    return CN_OK;
}

cn_status tmp_extent_take(struct tmp_space *space, struct base_error *error, uint64_t *out)
{
    return tmp_extent_group(space, error, out, nullptr);
}

static void tmp_trunk_spill(struct tmp_space *space, uint64_t extent)
{
    uint64_t seq = ++space->trunk_seq;
    base_wcursor cur = {space->trunk + 4, space->trunk + TMP_TRUNK_BYTES};
    bool written =
        base_wr_u32le(&cur, 0) && base_wr_u64le(&cur, space->disk_head) && base_wr_u64le(&cur, space->disk_seq);
    for (uint32_t i = 1; i < TMP_RAM_IDS; i++) written = written && base_wr_u64le(&cur, space->ram[i]);
    cur = (base_wcursor){space->trunk, space->trunk + 4};
    written = written && base_wr_u32le(&cur, tmp_trunk_crc(space->trunk, seq));
    CN_ASSERT(written);
    space->spill_prev_head = space->disk_head;
    space->spill_prev_seq = space->disk_seq;
    space->disk_head = extent;
    space->disk_seq = seq;
    space->disk_free += TMP_RAM_IDS;
    space->ram_count = 1;
    tmp_trunk_start(space, OS_IO_WRITE, extent);
}

void tmp_extent_give(struct tmp_space *space, uint64_t extent)
{
    os_mutex_lock(&space->lock);
    CN_ASSERT(extent < space->high_water && space->used > 0);
    for (;;) {
        uint32_t state = atomic_load_explicit(&space->trunk_state, memory_order_acquire);
        if (state == TMP_TRUNK_DONE) {
            (void)tmp_trunk_finish(space);
            continue;
        }
        if (space->used == 1) {
            if (state == TMP_TRUNK_BUSY) {
                tmp_trunk_wait(space);
                continue;
            }
            space->ram_count = 0;
            space->disk_free = 0;
            space->disk_head = TMP_NONE;
            space->high_water = space->sized = space->used = 0;
            (void)os_file_resize(space->file, 0);
            break;
        }
        if (space->ram_count < TMP_RAM_IDS) {
            space->used--;
            space->ram[space->ram_count++] = extent;
            break;
        }
        if (state == TMP_TRUNK_BUSY) {
            tmp_trunk_wait(space);
            continue;
        }
        space->used--;
        tmp_trunk_spill(space, extent);
        if (atomic_load_explicit(&space->trunk_state, memory_order_acquire) == TMP_TRUNK_DONE)
            (void)tmp_trunk_finish(space);
        break;
    }
    os_mutex_unlock(&space->lock);
}

void tmp_page_extent_free(struct tmp_space *space, uint64_t extent)
{
    // A write still in flight would land on whatever reuses the extent.
    buf_pages_detach_wait(space->pool, space->slot, extent * TMP_EXTENT_PAGES, TMP_EXTENT_PAGES);
    tmp_extent_give(space, extent);
}

cn_status tmp_pages_alloc(struct run_ctx *ctx, uint32_t n, uint64_t *first)
{
    *first = 0;
    CN_ASSERT(n >= 1 && n <= TMP_EXTENT_PAGES);
    uint64_t extent = 0;
    CN_TRY(tmp_extent_take(ctx->temp, ctx->error, &extent));
    *first = extent * TMP_EXTENT_PAGES;
    return CN_OK;
}

void tmp_pages_free(struct run_ctx *ctx, uint64_t first, uint32_t n)
{
    CN_ASSERT(n >= 1 && n <= TMP_EXTENT_PAGES && first % TMP_EXTENT_PAGES == 0);
    tmp_page_extent_free(ctx->temp, first / TMP_EXTENT_PAGES);
}
