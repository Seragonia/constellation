/* The pool: its tables, file slots, epochs, page table, free list, cache groups and CLOCK eviction. */
#include "buf_internal.h"

/* What a CLOCK sweep met besides victims: frames that may free up, and dirty frames that no write can clean. It takes
 * lost temp pages only when told to. */
struct buf_sweep {
    uint32_t budget;
    bool busy;
    bool stuck;
    bool temp_dirty; /* passed a dirty frame of a temp file that still writes */
    bool take_lost;
};

static cn_status buf_slab_take(buf_pool *pool, mem_account account, void **out)
{
    mem_slab slab = {0};
    cn_status status = mem_slab_get(pool->runtime, account, &slab);
    *out = slab.ptr;
    if (status == CN_OK) memset(slab.ptr, 0, MEM_SLAB_BYTES);
    return status;
}

static void buf_slab_give(buf_pool *pool, mem_account account, void *ptr)
{
    if (ptr != nullptr) mem_slab_put(pool->runtime, account, (mem_slab){ptr});
}

static mem_account buf_list_account(uint32_t list)
{
    return list == BUF_LIST_CACHE ? MEM_ACC_CACHE : list % 2 == 1 ? MEM_ACC_RES_COMMIT : MEM_ACC_RES_CKPT;
}

/* Free-list operations; caller holds clock lock. */
static void buf_free_push(buf_pool *pool, buf_frame *frame)
{
    uint32_t *head = &pool->free_heads[frame->list];
    frame->listed = true;
    frame->free_prev = 0;
    frame->hash_next = *head;
    if (*head != 0) buf_frame_at(pool, *head - 1)->free_prev = frame->index + 1;
    *head = frame->index + 1;
    atomic_fetch_add_explicit(frame->list == BUF_LIST_CACHE ? &pool->free_count : &pool->reserve_listed, 1,
                              memory_order_relaxed);
}

/* Takes a listed frame off its list, pinned once by the caller. */
static void buf_free_take(buf_pool *pool, buf_frame *frame)
{
    if (frame->free_prev != 0)
        buf_frame_at(pool, frame->free_prev - 1)->hash_next = frame->hash_next;
    else
        pool->free_heads[frame->list] = frame->hash_next;
    if (frame->hash_next != 0) buf_frame_at(pool, frame->hash_next - 1)->free_prev = frame->free_prev;
    frame->listed = false;
    atomic_fetch_sub_explicit(frame->list == BUF_LIST_CACHE ? &pool->free_count : &pool->reserve_listed, 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&frame->pins, 1, memory_order_acq_rel);
}

/* The first frame of a group for a new slab: a detached group's, else the next unused one. UINT32_MAX when the table is
 * full. The caller holds the clock lock. */
static uint32_t buf_group_claim(buf_pool *pool)
{
    if (pool->group_free_head != 0) {
        uint32_t first = pool->group_free_head - 1;
        pool->group_free_head = buf_frame_at(pool, first)->hash_next;
        return first;
    }
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_relaxed);
    if (used == pool->frames_max) return UINT32_MAX;
    atomic_store_explicit(&pool->frames_used, used + BUF_GROUP_FRAMES, memory_order_release);
    return used;
}

/* Hands a group back to the table, for buf_grow or the next database. The caller holds the clock lock. */
static void buf_group_unclaim(buf_pool *pool, uint32_t first)
{
    for (uint32_t i = 0; i < BUF_GROUP_FRAMES; i++) {
        buf_frame *frame = buf_frame_at(pool, first + i);
        frame->data = nullptr;
        frame->list = BUF_LIST_CACHE;
    }
    buf_frame_at(pool, first)->hash_next = pool->group_free_head;
    pool->group_free_head = first + 1;
}

/* Gives back a database's first n reserve groups, with their slabs and its share of the reserves. Every frame of them
 * is back on its list. The caller holds the clock lock. */
static void buf_reserve_detach(buf_pool *pool, uint8_t file, uint32_t n)
{
    struct buf_slot *slot = &pool->slots[file];
    for (uint32_t group = 0; group < n; group++) {
        uint32_t first = slot->reserve_groups[group];
        uint32_t list = buf_frame_at(pool, first)->list;
        for (uint32_t i = 0; i < BUF_GROUP_FRAMES; i++) {
            buf_frame *frame = buf_frame_at(pool, first + i);
            CN_ASSERT(atomic_load_explicit(&frame->pins, memory_order_relaxed) == 0);
            if (frame->listed) {
                buf_free_take(pool, frame);
                buf_unpin(frame);
            }
        }
        buf_slab_give(pool, buf_list_account(list), buf_frame_at(pool, first)->data);
        buf_group_unclaim(pool, first);
    }
    CN_ASSERT(pool->free_heads[buf_reserve_list(file, false)] == 0 &&
              pool->free_heads[buf_reserve_list(file, true)] == 0);
    atomic_fetch_sub_explicit(&pool->reserve_frames, BUF_RESERVE_COMMIT + BUF_RESERVE_CKPT, memory_order_relaxed);
    mem_reserve_db_remove(pool->runtime);
}

/* Takes a database's share of the reserves, all or nothing: its commit frames on one list, its checkpoint frames on
 * another. The caller holds the clock lock. */
static cn_status buf_reserve_attach(buf_pool *pool, uint8_t file)
{
    CN_TRY(mem_reserve_db_add(pool->runtime));
    // Counted first, so read-ahead never sees more frames listed than set aside.
    atomic_fetch_add_explicit(&pool->reserve_frames, BUF_RESERVE_COMMIT + BUF_RESERVE_CKPT, memory_order_relaxed);
    struct buf_slot *slot = &pool->slots[file];
    cn_status status = CN_OK;
    uint32_t group = 0;
    for (; group < BUF_RESERVE_GROUPS && status == CN_OK; group++) {
        bool ckpt = group != 0;
        uint32_t list = buf_reserve_list(file, ckpt);
        uint32_t count = ckpt ? BUF_RESERVE_CKPT - (group - 1) * BUF_GROUP_FRAMES : BUF_RESERVE_COMMIT;
        void *slab = nullptr;
        status = buf_slab_take(pool, buf_list_account(list), &slab);
        uint32_t first = status == CN_OK ? buf_group_claim(pool) : UINT32_MAX;
        if (status == CN_OK && first == UINT32_MAX) {
            buf_slab_give(pool, buf_list_account(list), slab);
            status = CN_ERR_LIMIT_TOO_SMALL;
        }
        if (status != CN_OK) break;
        slot->reserve_groups[group] = first;
        for (uint32_t i = 0; i < BUF_GROUP_FRAMES; i++) {
            buf_frame *frame = buf_frame_at(pool, first + i);
            frame->data = (uint8_t *)slab + (size_t)i * FMT_PAGE_SIZE;
            frame->list = (uint8_t)list;
            if (i < count) buf_free_push(pool, frame);
        }
    }
    if (status != CN_OK) buf_reserve_detach(pool, file, group);
    return status;
}

/* The frame table and the page table, slab by slab, sized by the arena alone. */
static cn_status buf_tables_init(buf_pool *pool, uint64_t arena_bytes)
{
    uint64_t frames = arena_bytes / FMT_PAGE_SIZE;
    if (frames > BUF_FRAMES_MAX) frames = BUF_FRAMES_MAX; // shortcut: the cache stops at 32 GiB, add a level above
    pool->frames_max = (uint32_t)frames / BUF_GROUP_FRAMES * BUF_GROUP_FRAMES;
    while ((1ull << pool->bucket_bits) < pool->frames_max) pool->bucket_bits++;
    void *directory = nullptr;
    CN_TRY(buf_slab_take(pool, MEM_ACC_FIXED, &directory));
    pool->frame_slabs = (buf_frame **)directory;
    uint32_t frame_slabs = (pool->frames_max + BUF_FRAMES_PER_SLAB - 1) / BUF_FRAMES_PER_SLAB;
    for (; pool->frame_slab_count < frame_slabs; pool->frame_slab_count++) {
        void *slab = nullptr;
        CN_TRY(buf_slab_take(pool, MEM_ACC_FIXED, &slab));
        pool->frame_slabs[pool->frame_slab_count] = slab;
    }
    uint32_t bucket_slabs = (uint32_t)(((1ull << pool->bucket_bits) + BUF_BUCKETS_PER_SLAB - 1) / BUF_BUCKETS_PER_SLAB);
    for (; pool->bucket_slab_count < bucket_slabs; pool->bucket_slab_count++) {
        void *slab = nullptr;
        CN_TRY(buf_slab_take(pool, MEM_ACC_FIXED, &slab));
        pool->bucket_slabs[pool->bucket_slab_count] = slab;
    }
    for (uint32_t i = 0; i < pool->frames_max; i++) buf_frame_at(pool, i)->index = i;
    void *copies = nullptr;
    CN_TRY(buf_slab_take(pool, MEM_ACC_RES_CLEAN, &copies));
    pool->copies = copies;
    return CN_OK;
}

cn_status buf_pool_init(mem_runtime *runtime, const struct buf_config *config, buf_pool **out)
{
    *out = nullptr;
    if (config->sch == nullptr || config->page_size != FMT_PAGE_SIZE || config->n_workers == 0 ||
        config->n_workers > BUF_WORKERS_MAX)
        return CN_ERR_ARGUMENT;
    mem_slab slab = {0}, slots = {0};
    CN_TRY(mem_slab_get(runtime, MEM_ACC_FIXED, &slab));
    cn_status taken = mem_slab_get(runtime, MEM_ACC_FIXED, &slots);
    if (taken != CN_OK) {
        mem_slab_put(runtime, MEM_ACC_FIXED, slab);
        return taken;
    }
    buf_pool *pool = slab.ptr;
    memset(pool, 0, sizeof *pool);
    pool->slots = slots.ptr;
    memset(pool->slots, 0, sizeof(struct buf_slot) * BUF_FILES);
    pool->runtime = runtime;
    pool->sch = config->sch;
    pool->self_slab = slab.ptr;
    pool->n_workers = config->n_workers;
    pool->floor_frames = BUF_PIN_MAX * config->n_workers + 24;
    for (uint32_t i = 0; i < BUF_STRIPES; i++) os_mutex_init(&pool->stripes[i], OS_RANK_PAGE_TABLE_STRIPE);
    os_mutex_init(&pool->clock_lock, OS_RANK_CLOCK);
    // Ranks below the stripes, which the cleaner takes to pin its batch.
    os_mutex_init(&pool->clean_lock, OS_RANK_SPACE_MAP_LATCH);
    // A request is in flight while bit 0 of done is clear. 1 is idle, and 3 is a claimed prefetch slot.
    for (uint32_t i = 0; i < BUF_BATCH; i++)
        atomic_store_explicit(&pool->clean_reqs[i].io.done, 1, memory_order_relaxed);
    for (uint32_t i = 0; i < BUF_PREFETCH_MAX; i++)
        atomic_store_explicit(&pool->prefetch_reqs[i].io.done, 1, memory_order_relaxed);
    struct mem_stats stats;
    mem_stats_read(runtime, &stats);
    cn_status status = buf_tables_init(pool, stats.arena_bytes);
    if (status != CN_OK) {
        buf_pool_deinit(pool);
        return status;
    }
    *out = pool;
    return CN_OK;
}

/* Waits until the request's done word has bit 0 set, because a collector may still be between the handler and that
 * store. */
static void buf_request_settled(struct buf_request *req)
{
    for (uint32_t done = 0; ((done = atomic_load_explicit(&req->io.done, memory_order_acquire)) & 1) == 0;)
        os_park(&req->io.done, done, UINT32_MAX);
}

void buf_pool_deinit(buf_pool *pool)
{
    if (pool == nullptr) return;
    for (uint32_t i = 0; i < BUF_FILES; i++)
        CN_ASSERT(atomic_load_explicit(&pool->slots[i].kind, memory_order_relaxed) == BUF_FILE_NONE);
    // The pool holds these requests. The frames they served settled before the files were discarded.
    for (uint32_t i = 0; i < BUF_BATCH; i++) buf_request_settled(&pool->clean_reqs[i]);
    for (uint32_t i = 0; i < BUF_PREFETCH_MAX; i++) buf_request_settled(&pool->prefetch_reqs[i]);
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_relaxed);
    for (uint32_t i = 0; i < used; i++) {
        const buf_frame *frame = buf_frame_at(pool, i);
        CN_ASSERT(buf_residency(atomic_load_explicit(&frame->state, memory_order_relaxed)) == BUF_FREE);
        if (i % BUF_GROUP_FRAMES == 0) buf_slab_give(pool, buf_list_account(frame->list), frame->data);
    }
    buf_slab_give(pool, MEM_ACC_RES_CLEAN, pool->copies);
    for (uint32_t i = 0; i < pool->bucket_slab_count; i++) buf_slab_give(pool, MEM_ACC_FIXED, pool->bucket_slabs[i]);
    for (uint32_t i = 0; i < pool->frame_slab_count; i++) buf_slab_give(pool, MEM_ACC_FIXED, pool->frame_slabs[i]);
    buf_slab_give(pool, MEM_ACC_FIXED, (void *)pool->frame_slabs);
    for (uint32_t i = 0; i < BUF_STRIPES; i++) os_mutex_deinit(&pool->stripes[i]);
    os_mutex_deinit(&pool->clock_lock);
    os_mutex_deinit(&pool->clean_lock);
    mem_runtime *runtime = pool->runtime;
    mem_slab_put(runtime, MEM_ACC_FIXED, (mem_slab){pool->slots});
    mem_slab_put(runtime, MEM_ACC_FIXED, (mem_slab){pool->self_slab});
}

cn_status buf_file_attach(buf_pool *pool, os_file *file, bool temp, uint32_t db_seed, uint8_t *out)
{
    *out = 0;
    cn_status status = CN_ERR_BUSY;
    os_mutex_lock(&pool->clock_lock);
    for (uint8_t i = 0; i < BUF_FILES; i++) {
        struct buf_slot *slot = &pool->slots[i];
        if (atomic_load_explicit(&slot->kind, memory_order_relaxed) != BUF_FILE_NONE) continue;
        status = temp ? CN_OK : buf_reserve_attach(pool, i);
        if (status != CN_OK) break;
        slot->file = file;
        slot->id = (os_file_id){0};
        slot->seed = db_seed;
        atomic_store_explicit(&slot->epoch, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->halted, CN_OK, memory_order_relaxed);
        atomic_store_explicit(&slot->lost, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->lost_gone, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->gone_count, 0, memory_order_relaxed);
        for (uint32_t entry = 0; entry < BUF_GONE_MAX; entry++)
            atomic_store_explicit(&slot->gone[entry], 0, memory_order_relaxed);
        atomic_store_explicit(&slot->written, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->kind, temp ? BUF_FILE_TEMP : BUF_FILE_DB, memory_order_release);
        *out = i;
        status = CN_OK;
        break;
    }
    os_mutex_unlock(&pool->clock_lock);
    return status;
}

void buf_file_identify(buf_pool *pool, uint8_t file, const os_file_id *id)
{
    struct buf_slot *slot = buf_slot_of(pool, file);
    os_mutex_lock(&pool->clock_lock);
    slot->id = *id;
    os_mutex_unlock(&pool->clock_lock);
}

bool buf_file_is_database(buf_pool *pool, const os_file_id *id)
{
    bool found = false;
    os_mutex_lock(&pool->clock_lock);
    for (uint32_t i = 0; i < BUF_FILES && !found; i++)
        found = atomic_load_explicit(&pool->slots[i].kind, memory_order_relaxed) == BUF_FILE_DB &&
                memcmp(&pool->slots[i].id, id, sizeof *id) == 0;
    os_mutex_unlock(&pool->clock_lock);
    return found;
}

void buf_slot_free(buf_pool *pool, uint8_t file)
{
    struct buf_slot *slot = buf_slot_of(pool, file);
    os_mutex_lock(&pool->clock_lock);
    if (atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_DB)
        buf_reserve_detach(pool, file, BUF_RESERVE_GROUPS);
    slot->file = nullptr;
    atomic_store_explicit(&slot->kind, BUF_FILE_NONE, memory_order_release);
    os_mutex_unlock(&pool->clock_lock);
}

uint64_t buf_epoch(buf_pool *pool, uint8_t file)
{
    return atomic_load_explicit(&buf_slot_of(pool, file)->epoch, memory_order_acquire);
}

void buf_epoch_set(buf_pool *pool, uint8_t file, uint64_t epoch)
{
    struct buf_slot *slot = buf_slot_of(pool, file);
    CN_ASSERT(atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_DB);
    atomic_store_explicit(&slot->epoch, epoch, memory_order_release);
}

void buf_epoch_advance(buf_pool *pool, uint8_t file)
{
    struct buf_slot *slot = buf_slot_of(pool, file);
    CN_ASSERT(atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_DB);
    atomic_fetch_add_explicit(&slot->epoch, 1, memory_order_acq_rel);
}

void buf_file_stats(buf_pool *pool, uint8_t file, struct buf_file_stats *out)
{
    const struct buf_slot *slot = buf_slot_of(pool, file);
    *out = (struct buf_file_stats){.dirty = atomic_load_explicit(&slot->dirty, memory_order_relaxed),
                                   .written = atomic_load_explicit(&slot->written, memory_order_relaxed),
                                   .halted = atomic_load_explicit(&slot->halted, memory_order_acquire)};
}

void buf_stats_read(buf_pool *pool, struct buf_stats *out)
{
    *out = (struct buf_stats){
        .pages_read = atomic_load_explicit(&pool->pages_read, memory_order_relaxed),
        .pages_written = atomic_load_explicit(&pool->pages_written, memory_order_relaxed),
        .evictions = atomic_load_explicit(&pool->evictions, memory_order_relaxed),
        .frames_resident = atomic_load_explicit(&pool->frames_resident, memory_order_relaxed),
        .frames_dirty = atomic_load_explicit(&pool->frames_dirty, memory_order_relaxed),
    };
    for (uint32_t i = 0; i < pool->n_workers; i++) {
        out->hits += atomic_load_explicit(&pool->workers[i].hits, memory_order_relaxed);
        out->misses += atomic_load_explicit(&pool->workers[i].misses, memory_order_relaxed);
    }
}

uint32_t buf_bucket(const buf_pool *pool, uint32_t file, uint64_t page_id)
{
    // Page ids are chosen by the engine, so a multiply-shift spreads them without a keyed hash.
    uint64_t hash = (page_id + file * 0xD6E8FEB86659FD93ull) * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(hash >> (64 - pool->bucket_bits));
}

os_mutex *buf_stripe(buf_pool *pool, uint32_t bucket)
{
    return &pool->stripes[bucket % BUF_STRIPES];
}

static uint32_t *buf_bucket_head(const buf_pool *pool, uint32_t bucket)
{
    return &pool->bucket_slabs[bucket / BUF_BUCKETS_PER_SLAB][bucket % BUF_BUCKETS_PER_SLAB];
}

buf_frame *buf_lookup(const buf_pool *pool, uint32_t bucket, uint32_t file, uint64_t page_id)
{
    for (uint32_t link = *buf_bucket_head(pool, bucket); link != 0;) {
        buf_frame *frame = buf_frame_at(pool, link - 1);
        if (atomic_load_explicit(&frame->page_id, memory_order_relaxed) == page_id &&
            atomic_load_explicit(&frame->file, memory_order_relaxed) == file)
            return frame;
        link = frame->hash_next;
    }
    return nullptr;
}

void buf_link(buf_pool *pool, uint32_t bucket, buf_frame *frame)
{
    uint32_t *head = buf_bucket_head(pool, bucket);
    frame->hash_next = *head;
    *head = frame->index + 1;
    atomic_fetch_add_explicit(&pool->frames_resident, 1, memory_order_relaxed);
}

static void buf_unlink(buf_pool *pool, uint32_t bucket, const buf_frame *frame)
{
    uint32_t *link = buf_bucket_head(pool, bucket);
    while (*link != frame->index + 1) {
        CN_ASSERT(*link != 0);
        link = &buf_frame_at(pool, *link - 1)->hash_next;
    }
    *link = frame->hash_next;
    atomic_fetch_sub_explicit(&pool->frames_resident, 1, memory_order_relaxed);
}

bool buf_grab(buf_pool *pool, buf_frame *frame, uint32_t *bucket)
{
    atomic_fetch_add_explicit(&frame->pins, 1, memory_order_acq_rel);
    uint32_t file = atomic_load_explicit(&frame->file, memory_order_relaxed);
    uint64_t page_id = atomic_load_explicit(&frame->page_id, memory_order_relaxed);
    *bucket = buf_bucket(pool, file, page_id);
    os_mutex_lock(buf_stripe(pool, *bucket));
    if (buf_lookup(pool, *bucket, file, page_id) == frame) return true;
    os_mutex_unlock(buf_stripe(pool, *bucket));
    buf_unpin(frame);
    return false;
}

void buf_unpin(buf_frame *frame)
{
    uint32_t before = atomic_fetch_sub_explicit(&frame->pins, 1, memory_order_release);
    CN_ASSERT(before != 0);
}

void buf_settle(buf_frame *frame, uint32_t residency)
{
    uint32_t state = atomic_load_explicit(&frame->state, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&frame->state, &state, (state & ~BUF_RESIDENCY) | residency,
                                                  memory_order_release, memory_order_relaxed)) {
    }
}

void buf_frame_free(buf_pool *pool, buf_frame *frame)
{
    atomic_store_explicit(&frame->state, BUF_FREE, memory_order_relaxed);
    os_mutex_lock(&pool->clock_lock);
    buf_free_push(pool, frame);
    buf_unpin(frame);
    os_mutex_unlock(&pool->clock_lock);
}

void buf_drop(buf_pool *pool, uint32_t bucket, buf_frame *frame)
{
    buf_unlink(pool, bucket, frame);
    os_mutex_unlock(buf_stripe(pool, bucket));
    uint32_t state = atomic_load_explicit(&frame->state, memory_order_relaxed);
    if ((state & BUF_DIRTY) != 0) buf_dirty_count(pool, frame, -1);
    // The owner dropped a lost page. One evicted instead keeps the file's count up until it is detached.
    if ((state & BUF_LOST) != 0)
        atomic_fetch_sub_explicit(&pool->slots[atomic_load_explicit(&frame->file, memory_order_relaxed)].lost, 1,
                                  memory_order_release);
    buf_frame_free(pool, frame);
}

/* Attaches one more cache slab as a group of frames, keeps the first and lists the rest. Caller holds the clock lock.
 */
static buf_frame *buf_grow(buf_pool *pool)
{
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_relaxed);
    if (pool->group_free_head == 0 && used == pool->frames_max) return nullptr;
    mem_slab slab = {0};
    if (mem_slab_get(pool->runtime, MEM_ACC_CACHE, &slab) != CN_OK &&
        !(mem_grant_grow(pool->runtime, MEM_ACC_CACHE, 1) &&
          mem_slab_get(pool->runtime, MEM_ACC_CACHE, &slab) == CN_OK))
        return nullptr;
    uint32_t first = buf_group_claim(pool);
    for (uint32_t i = 0; i < BUF_GROUP_FRAMES; i++) {
        buf_frame *frame = buf_frame_at(pool, first + i);
        frame->data = (uint8_t *)slab.ptr + (size_t)i * FMT_PAGE_SIZE;
        if (i != 0) buf_free_push(pool, frame);
    }
    atomic_fetch_add_explicit(&pool->frames_attached, BUF_GROUP_FRAMES, memory_order_relaxed);
    buf_frame *kept = buf_frame_at(pool, first);
    atomic_fetch_add_explicit(&kept->pins, 1, memory_order_acq_rel);
    return kept;
}

static bool buf_evictable(const buf_frame *frame, uint32_t state, uint32_t keep)
{
    uint32_t residency = buf_residency(state);
    return (residency == BUF_VALID || residency == BUF_DOOMED) && (state & keep) == 0 &&
           atomic_load_explicit(&frame->pins, memory_order_acquire) == 1;
}

/* Lists an evicted lost page. When the list is full, every miss of its file fails from then on. */
static void buf_gone_add(struct buf_slot *slot, uint64_t page_id)
{
    atomic_fetch_add_explicit(&slot->gone_count, 1, memory_order_relaxed);
    for (uint32_t i = 0; i < BUF_GONE_MAX; i++) {
        uint64_t empty = 0;
        if (atomic_compare_exchange_strong_explicit(&slot->gone[i], &empty, page_id + 1, memory_order_release,
                                                    memory_order_relaxed))
            return;
    }
    atomic_fetch_sub_explicit(&slot->gone_count, 1, memory_order_relaxed);
    atomic_store_explicit(&slot->lost_gone, 1, memory_order_release);
}

bool buf_evict_grabbed(buf_pool *pool, uint32_t bucket, buf_frame *frame, bool take_lost)
{
    uint32_t keep = BUF_DIRTY | BUF_IO | (take_lost ? 0 : BUF_LOST);
    uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
    bool evicted = buf_evictable(frame, state, keep);
    // Set before the unlink, under the same stripe, so no miss of the page finds it gone and reads the disk.
    if (evicted && (state & BUF_LOST) != 0)
        buf_gone_add(&pool->slots[atomic_load_explicit(&frame->file, memory_order_relaxed)],
                     atomic_load_explicit(&frame->page_id, memory_order_relaxed));
    if (evicted) buf_unlink(pool, bucket, frame);
    os_mutex_unlock(buf_stripe(pool, bucket));
    if (!evicted) {
        buf_unpin(frame);
        return false;
    }
    atomic_store_explicit(&frame->state, BUF_FREE, memory_order_relaxed);
    atomic_fetch_add_explicit(&pool->evictions, 1, memory_order_relaxed);
    return true;
}

/* The next frame CLOCK would evict, or nullptr when the sweep's budget runs out. Referenced frames get a second pass,
 * and a dirty one is left to the cleaner. */
static buf_frame *buf_clock_pick(buf_pool *pool, struct buf_sweep *sweep)
{
    buf_frame *picked = nullptr;
    os_mutex_lock(&pool->clock_lock);
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_relaxed);
    while (picked == nullptr && sweep->budget > 0 && used > 0) {
        sweep->budget--;
        buf_frame *frame = buf_frame_at(pool, pool->hand);
        pool->hand = pool->hand + 1 < used ? pool->hand + 1 : 0;
        uint32_t state = atomic_load_explicit(&frame->state, memory_order_acquire);
        uint32_t residency = buf_residency(state);
        if (residency == BUF_FREE) continue;
        if ((state & BUF_LOST) != 0 && !sweep->take_lost) continue;
        if (residency == BUF_READING || (state & BUF_IO) != 0 ||
            atomic_load_explicit(&frame->pins, memory_order_relaxed) != 0) {
            sweep->busy = true;
        } else if ((state & BUF_REF) != 0) {
            atomic_fetch_and_explicit(&frame->state, ~BUF_REF, memory_order_relaxed);
            sweep->busy = true;
        } else if ((state & BUF_DIRTY) != 0) {
            uint32_t file = atomic_load_explicit(&frame->file, memory_order_relaxed);
            bool halted = atomic_load_explicit(&pool->slots[file].halted, memory_order_relaxed) != CN_OK;
            sweep->stuck |= halted;
            sweep->busy |= !halted;
            sweep->temp_dirty |=
                !halted && atomic_load_explicit(&pool->slots[file].kind, memory_order_relaxed) == BUF_FILE_TEMP;
        } else {
            picked = frame;
        }
    }
    os_mutex_unlock(&pool->clock_lock);
    return picked;
}

static buf_frame *buf_evict(buf_pool *pool, struct buf_sweep *sweep)
{
    for (buf_frame *frame = nullptr; (frame = buf_clock_pick(pool, sweep)) != nullptr;) {
        uint32_t bucket = 0;
        if (!buf_grab(pool, frame, &bucket) || !buf_evict_grabbed(pool, bucket, frame, sweep->take_lost))
            sweep->busy = true;
        else if (frame->list != BUF_LIST_CACHE)
            buf_frame_free(pool, frame); // back to its reserve, never handed to the cache
        else
            return frame;
    }
    return nullptr;
}

/* The head of a free list or, for the cache when its list is empty, a new slab. The caller holds the clock lock. */
static buf_frame *buf_listed_take(buf_pool *pool, uint32_t list)
{
    if (pool->free_heads[list] == 0) return list == BUF_LIST_CACHE ? buf_grow(pool) : nullptr;
    buf_frame *frame = buf_frame_at(pool, pool->free_heads[list] - 1);
    buf_free_take(pool, frame);
    return frame;
}

cn_status buf_frame_take(buf_pool *pool, bool may_clean, uint32_t reserve, buf_frame **out)
{
    *out = nullptr;
    for (uint32_t examined = 0;;) {
        uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_relaxed);
        struct buf_sweep sweep = {.budget = 2 * used};
        os_mutex_lock(&pool->clock_lock);
        buf_frame *frame = buf_listed_take(pool, BUF_LIST_CACHE);
        os_mutex_unlock(&pool->clock_lock);
        bool evicted = frame == nullptr;
        if (evicted) frame = buf_evict(pool, &sweep);
        if (frame == nullptr && reserve != BUF_LIST_CACHE) {
            os_mutex_lock(&pool->clock_lock);
            frame = buf_listed_take(pool, reserve);
            os_mutex_unlock(&pool->clock_lock);
        }
        if (frame != nullptr) {
            // Between checkpoints, dirty database pages can crowd out the drain's reads just as dirty temp pages do.
            // Ask once per miss, and count only attached frames, because the clock also walks detached groups.
            if (may_clean && evicted && examined == 0 && os_rank_held() == 0) {
                uint64_t dirty = atomic_load_explicit(&pool->frames_dirty, memory_order_relaxed);
                uint32_t attached = atomic_load_explicit(&pool->frames_attached, memory_order_relaxed);
                if (sweep.temp_dirty || dirty > attached / 2 || 2 * used - sweep.budget >= used) buf_clean_ask(pool);
            }
            *out = frame;
            return CN_OK;
        }
        // Once the cleaning hand has passed every frame, more batches free nothing.
        if (!may_clean || examined >= used) return !sweep.busy && sweep.stuck ? CN_ERR_IO_HALTED : CN_ERR_NO_FRAME;
        examined += buf_clean_and_wait(pool);
    }
}

buf_frame *buf_frame_take_lost(buf_pool *pool)
{
    struct buf_sweep sweep = {.budget = 2 * atomic_load_explicit(&pool->frames_used, memory_order_relaxed),
                              .take_lost = true};
    return buf_evict(pool, &sweep);
}

/* Takes one frame of a group out of use, off the free list or by evicting it. False when it is in use. */
static bool buf_group_take(buf_pool *pool, buf_frame *frame)
{
    os_mutex_lock(&pool->clock_lock);
    bool listed = frame->listed;
    if (listed) buf_free_take(pool, frame);
    os_mutex_unlock(&pool->clock_lock);
    uint32_t bucket = 0;
    return listed || (buf_grab(pool, frame, &bucket) && buf_evict_grabbed(pool, bucket, frame, false));
}

/* Gives a group's slab back to mem once all its frames are out of use. Otherwise puts back what it took. */
static bool buf_group_release(buf_pool *pool, uint32_t first)
{
    if (buf_frame_at(pool, first)->list != BUF_LIST_CACHE) return false;
    os_mutex_lock(&pool->clock_lock);
    bool attached = buf_frame_at(pool, first)->data != nullptr;
    os_mutex_unlock(&pool->clock_lock);
    uint32_t taken = 0;
    while (attached && taken < BUF_GROUP_FRAMES && buf_group_take(pool, buf_frame_at(pool, first + taken))) taken++;
    if (taken < BUF_GROUP_FRAMES) {
        for (uint32_t i = 0; i < taken; i++) buf_frame_free(pool, buf_frame_at(pool, first + i));
        return false;
    }
    void *slab = buf_frame_at(pool, first)->data;
    os_mutex_lock(&pool->clock_lock);
    for (uint32_t i = 0; i < BUF_GROUP_FRAMES; i++) buf_unpin(buf_frame_at(pool, first + i));
    buf_group_unclaim(pool, first);
    atomic_fetch_sub_explicit(&pool->frames_attached, BUF_GROUP_FRAMES, memory_order_relaxed);
    os_mutex_unlock(&pool->clock_lock);
    mem_slab_put(pool->runtime, MEM_ACC_CACHE, (mem_slab){slab});
    return true;
}

void buf_shrink(buf_pool *pool)
{
    uint32_t wanted = mem_grant_shrink_request(pool->runtime, MEM_ACC_CACHE);
    uint32_t groups = atomic_load_explicit(&pool->frames_used, memory_order_relaxed) / BUF_GROUP_FRAMES;
    for (uint32_t tried = 0; wanted > 0 && tried < groups; tried++) {
        uint32_t group = atomic_fetch_add_explicit(&pool->shrink_hand, 1, memory_order_relaxed) % groups;
        if (buf_group_release(pool, group * BUF_GROUP_FRAMES)) wanted--;
    }
}

/* Gives up to `slabs` cache slabs back to mem, never going below the cache's floor. Returns the number given. */
static uint32_t buf_give_back(buf_pool *pool, uint32_t slabs)
{
    uint32_t groups = atomic_load_explicit(&pool->frames_used, memory_order_relaxed) / BUF_GROUP_FRAMES, given = 0;
    for (uint32_t tried = 0; given < slabs && tried < groups; tried++) {
        uint32_t group = atomic_fetch_add_explicit(&pool->shrink_hand, 1, memory_order_relaxed) % groups;
        if (!buf_group_release(pool, group * BUF_GROUP_FRAMES)) continue;
        if (mem_grant_shrink(pool->runtime, MEM_ACC_CACHE, 1) == 0) break;
        given++;
    }
    return given;
}

cn_status buf_account_open(buf_pool *pool, uint32_t min_slabs, uint32_t want_slabs, mem_account *out)
{
    cn_status status = mem_account_open(pool->runtime, min_slabs, want_slabs, out);
    for (uint32_t examined = 0; status == CN_ERR_MEMORY_LIMIT;) {
        if (buf_give_back(pool, min_slabs) != 0) {
            status = mem_account_open(pool->runtime, min_slabs, want_slabs, out);
            continue;
        }
        // The slabs the cache grew into may hold only dirty pages, as after a large write. A worker then writes them, a
        // batch at a time, until a group comes free or the cleaning hand has passed every frame.
        if (!sch_on_worker() || atomic_load_explicit(&pool->frames_dirty, memory_order_relaxed) == 0 ||
            examined >= atomic_load_explicit(&pool->frames_used, memory_order_relaxed))
            break;
        const uint32_t batch = buf_clean_and_wait(pool);
        if (batch == 0) break;
        examined += batch;
    }
    return status;
}
