/* Calls and layouts shared by the buffer pool's sources. */
#ifndef CN_BUF_INTERNAL_H
#define CN_BUF_INTERNAL_H

#include "buf.h"

/* Frame state word: residency in bits 0-1, then the DIRTY and IO flags, the CLOCK hint, CHECKED once a fix compared the
 * page's type and tree, LOST on a temp page whose write failed: its fixes get the write's status, SHAPED once the
 * page's owner checked the layout of the bytes the frame holds, and one mark per part it checked in full. */
enum : uint32_t {
    BUF_FREE = 0,
    BUF_READING = 1,
    BUF_VALID = 2,
    BUF_DOOMED = 3,
    BUF_RESIDENCY = 3,
    BUF_DIRTY = 1u << 2,
    BUF_IO = 1u << 3,
    BUF_REF = 1u << 4,
    BUF_CHECKED = 1u << 5,
    BUF_LOST = 1u << 6,
    BUF_SHAPED = 1u << 7,
    BUF_BLOCK_SHIFT = 8, /* bits 8-31: the owner's marks of the page's first BUF_BLOCK_MARKS parts */
    BUF_OWNER_MARKS = BUF_SHAPED | ~0u << BUF_BLOCK_SHIFT,
};

enum : uint32_t {
    BUF_FILES = 64,
    /* Evicted lost temp pages a file lists by id before every miss of it fails. */
    BUF_GONE_MAX = 64,
    BUF_STRIPES = 64,
    BUF_WORKERS_MAX = 256,
    BUF_GROUP_FRAMES = MEM_SLAB_BYTES / FMT_PAGE_SIZE,
    BUF_BATCH = MEM_SLAB_BYTES / FMT_PAGE_SIZE,
    BUF_FRAMES_PER_SLAB = MEM_SLAB_BYTES / 64,
    BUF_BUCKETS_PER_SLAB = MEM_SLAB_BYTES / sizeof(uint32_t),
    /* One directory slab of frame-table slabs: 2^23 frames, a 32 GiB cache. */
    BUF_FRAMES_MAX = MEM_SLAB_BYTES / sizeof(void *) * BUF_FRAMES_PER_SLAB,
    BUF_BUCKET_SLABS_MAX = 2 * BUF_FRAMES_MAX / BUF_BUCKETS_PER_SLAB,
};

enum : uint32_t { BUF_FILE_NONE, BUF_FILE_DB, BUF_FILE_TEMP };

/* Free lists: the cache's, then per database slot the frames set aside for its commit and checkpoint (01-memory.md),
 * from one slab of MEM_ACC_RES_COMMIT and two of MEM_ACC_RES_CKPT. */
enum : uint32_t {
    BUF_LIST_CACHE,
    BUF_LISTS = 1 + 2 * BUF_FILES,
    BUF_RESERVE_COMMIT = 8,
    BUF_RESERVE_CKPT = 24,
    BUF_RESERVE_GROUPS = 3
};

static inline uint32_t buf_reserve_list(uint32_t file, bool ckpt)
{
    return 1 + 2 * file + (ckpt ? 1 : 0);
}

/* Links between frames hold index + 1, so 0 ends a chain. Key fields are atomic because scanners read them before
 * they know the frame is linked; they change only while the frame is linked nowhere. data, type, tree and error are
 * read only by holders of a pin taken on a linked frame. */
struct buf_frame {
    alignas(64) _Atomic uint64_t page_id;
    _Atomic uint64_t write_gen;
    uint8_t *data;
    _Atomic uint32_t latch;
    _Atomic uint32_t pins;
    _Atomic uint32_t state;
    _Atomic uint32_t file;
    uint32_t index;
    uint32_t hash_next; /* under the stripe lock while linked; the free list's next under the clock lock while free */
    uint32_t free_prev; /* under the clock lock */
    uint32_t tree;
    _Atomic cn_status error; /* why the read or temp write failed, set before the frame turns DOOMED */
    uint8_t type;            /* 0 while a prefetch does not know it yet */
    bool listed;             /* on a free list; under the clock lock */
    uint8_t list;            /* the free list it returns to, fixed at init */
};
static_assert(sizeof(struct buf_frame) == 64);

/* A request whose completion finds its pool through io.owner and its frame here. */
struct buf_request {
    os_io io;
    buf_frame *frame;
};

struct buf_slot {
    _Atomic uint64_t epoch;
    os_file *file;
    _Atomic uint32_t kind;
    _Atomic uint32_t halted;     /* the status write paths return once a write of the file failed */
    _Atomic uint32_t lost;       /* temp pages lost to a failed write and not yet dropped by their owner */
    _Atomic cn_status lost_with; /* the last such write's status */
    _Atomic uint32_t lost_gone;  /* 1 once a lost page was evicted with gone full, until the file is discarded */
    _Atomic uint32_t gone_count; /* entries of gone in use */
    _Atomic uint32_t lease;      /* advanced when a discard starts, so a reference to an earlier binding fails */
    _Atomic uint64_t dirty;      /* the file's share of frames_dirty */
    _Atomic uint64_t written;    /* the file's share of pages_written since it was attached */
    uint32_t seed;
    _Atomic uint64_t gone[BUF_GONE_MAX]; /* page id + 1 of each evicted lost page not yet detached, 0 when free */
    uint32_t reserve_groups[BUF_RESERVE_GROUPS]; /* first frames of a database's reserve slabs, under the clock lock */
};

/* Written only by its own worker. */
struct buf_worker {
    alignas(64) _Atomic uint64_t hits;
    _Atomic uint64_t misses;
    _Atomic uint32_t pins;
    _Atomic uint32_t reserve; /* the reserve list this worker's task may fall back to, for its database alone */
};

struct buf_pool {
    mem_runtime *runtime;
    struct sch *sch;
    void *self_slab;
    buf_frame **frame_slabs; /* one slab of pointers to slabs of 1,024 frames */
    uint8_t *copies;         /* one cleaning batch of stable page copies */
    uint32_t frames_max;     /* frames the table holds, a multiple of BUF_GROUP_FRAMES */
    uint32_t frame_slab_count;
    uint32_t bucket_slab_count;
    uint32_t bucket_bits;
    uint32_t n_workers;
    uint32_t floor_frames;
    os_mutex stripes[BUF_STRIPES];
    os_mutex clock_lock; /* hand, free list, groups and the slot table's binding */
    os_mutex clean_lock; /* the cleaning batch, its copies and clean_hand */
    uint32_t hand;
    uint32_t free_heads[BUF_LISTS];
    uint32_t group_free_head; /* index + 1 of a detached group's first frame, linked through hash_next */
    uint32_t clean_hand;
    _Atomic uint32_t shrink_hand;
    _Atomic uint32_t frames_used;     /* groups ever attached, in frames; scanners stop here */
    _Atomic uint32_t frames_attached; /* frames of the groups attached now */
    _Atomic uint32_t free_count;      /* on the cache's free list */
    _Atomic uint32_t reserve_listed;  /* on the reserve lists */
    _Atomic uint32_t reserve_frames;  /* the reserve lists hold when full */
    _Atomic uint32_t frames_writing;
    _Atomic uint64_t pages_read;
    _Atomic uint64_t pages_written;
    _Atomic uint64_t evictions;
    _Atomic uint64_t frames_resident;
    _Atomic uint64_t frames_dirty;
    _Atomic uint64_t temp_dirty; /* the share of temp files, which no checkpoint writes */
    struct buf_slot *slots;      /* BUF_FILES entries, in a slab of their own */
    struct buf_request clean_reqs[BUF_BATCH];
    struct buf_request prefetch_reqs[BUF_PREFETCH_MAX];
    uint32_t *bucket_slabs[BUF_BUCKET_SLABS_MAX];
    struct buf_worker workers[BUF_WORKERS_MAX];
};
static_assert(sizeof(struct buf_pool) <= MEM_SLAB_BYTES);
static_assert(sizeof(struct buf_slot) * BUF_FILES <= MEM_SLAB_BYTES);

static inline buf_frame *buf_frame_at(const buf_pool *pool, uint32_t index)
{
    return &pool->frame_slabs[index / BUF_FRAMES_PER_SLAB][index % BUF_FRAMES_PER_SLAB];
}

static inline struct buf_slot *buf_slot_of(buf_pool *pool, uint32_t file)
{
    CN_ASSERT(file < BUF_FILES && atomic_load_explicit(&pool->slots[file].kind, memory_order_acquire) != BUF_FILE_NONE);
    return &pool->slots[file];
}

/* A frame turned dirty (delta 1) or clean (-1), counted for the pool and its file. */
static inline void buf_dirty_count(buf_pool *pool, const buf_frame *frame, int64_t delta)
{
    struct buf_slot *slot = buf_slot_of(pool, atomic_load_explicit(&frame->file, memory_order_relaxed));
    atomic_fetch_add_explicit(&pool->frames_dirty, (uint64_t)delta, memory_order_relaxed);
    atomic_fetch_add_explicit(&slot->dirty, (uint64_t)delta, memory_order_relaxed);
    if (atomic_load_explicit(&slot->kind, memory_order_relaxed) == BUF_FILE_TEMP)
        atomic_fetch_add_explicit(&pool->temp_dirty, (uint64_t)delta, memory_order_relaxed);
}

static inline uint32_t buf_residency(uint32_t state)
{
    return state & BUF_RESIDENCY;
}

/* While a temp file has lost pages, its new pages get the write's status, so a spill on a full disk stops. */
static inline cn_status buf_lost_status(const struct buf_slot *slot)
{
    return atomic_load_explicit(&slot->lost, memory_order_acquire) == 0
               ? CN_OK
               : atomic_load_explicit(&slot->lost_with, memory_order_relaxed);
}

/* A miss of an evicted lost page gets the write's status: the page must not be read back from the stale bytes on disk.
 * Once more were evicted than gone holds, every miss of the file does. A lost page still linked answers its own fixes.
 * Exact under the page's stripe, under which its eviction lists it. */
static inline cn_status buf_miss_status(const struct buf_slot *slot, uint64_t page_id)
{
    bool gone = atomic_load_explicit(&slot->lost_gone, memory_order_acquire) != 0;
    if (!gone && atomic_load_explicit(&slot->gone_count, memory_order_acquire) != 0)
        for (uint32_t i = 0; i < BUF_GONE_MAX && !gone; i++)
            gone = atomic_load_explicit(&slot->gone[i], memory_order_acquire) == page_id + 1;
    return gone ? atomic_load_explicit(&slot->lost_with, memory_order_relaxed) : CN_OK;
}

/* Space-map pages rank above tree pages; the caller holds a pin on a linked, settled frame, whose type is stable. */
static inline enum os_lock_rank buf_rank(const buf_frame *frame)
{
    return frame->type == FMT_PAGE_SM_INDEX || frame->type == FMT_PAGE_SM_LEAF ? OS_RANK_SPACE_MAP_LATCH
                                                                               : OS_RANK_TREE_LATCH;
}

/* Page-table calls; the caller holds the stripe of the bucket. */
uint32_t buf_bucket(const buf_pool *pool, uint32_t file, uint64_t page_id);
os_mutex *buf_stripe(buf_pool *pool, uint32_t bucket);
buf_frame *buf_lookup(const buf_pool *pool, uint32_t bucket, uint32_t file, uint64_t page_id);
void buf_link(buf_pool *pool, uint32_t bucket, buf_frame *frame);
void buf_unlink(buf_pool *pool, uint32_t bucket, const buf_frame *frame);

/* Pins frame and locks the stripe of its key: true, holding it, if the frame is linked; else false, unpinned and
 * unlocked. Its key is stable while it stays linked. */
bool buf_grab(buf_pool *pool, buf_frame *frame, uint32_t *bucket);
void buf_unpin(buf_frame *frame);
/* Unlinks a frame the caller grabbed and holds the stripe of, unlocks, and frees it. */
void buf_drop(buf_pool *pool, uint32_t bucket, buf_frame *frame);
/* Same hold: unlinks the frame when clean and pinned only by the caller, who then owns it; else unpins. Unlocks. */
bool buf_evict_grabbed(buf_pool *pool, uint32_t bucket, buf_frame *frame);
/* Returns a frame linked nowhere, pinned once by the caller, to the free list. */
void buf_frame_free(buf_pool *pool, buf_frame *frame);
/* A frame linked nowhere and pinned once by the caller: from the free list, a new cache slab, eviction or the reserve
 * list (BUF_LIST_CACHE for none); with may_clean, after cleaning batches until the hand passed every frame. Else
 * CN_ERR_NO_FRAME, or CN_ERR_IO_HALTED when only unwritable dirty frames block. */
[[nodiscard]] cn_status buf_frame_take(buf_pool *pool, bool may_clean, uint32_t reserve, buf_frame **out);
/* Last resort after buf_frame_take failed: a frame evicted from a lost temp page, whose misses then fail and which
 * stays counted until it is detached, or with the file's list full fails every miss until buf_discard_file; or
 * nullptr. */
buf_frame *buf_frame_take_lost(buf_pool *pool);
/* Replaces the residency bits, keeping the flags; release. */
void buf_settle(buf_frame *frame, uint32_t residency);

/* Gives back the cache slabs mem asked for, as far as whole groups of frames are out of use. */
void buf_shrink(buf_pool *pool);
/* Unbinds a slot buf_discard_file emptied. */
void buf_slot_free(buf_pool *pool, uint8_t file);

/* I/O: completions, cleaning and the waits. */
void buf_read_done(os_io *req);
bool buf_read_extent(buf_pool *pool, struct buf_request **batch, uint32_t n);
/* Submits n requests; a refused batch runs each completion with the error, as a failed transfer would. */
void buf_submit(struct buf_request **reqs, uint32_t n);
/* Holding no latch: one cleaning batch, then a wait until no cleaning write is in flight. Returns the frames the batch
 * examined, all of them when none is dirty. */
uint32_t buf_clean_and_wait(buf_pool *pool);
/* Holding no latch: a cleaning batch unless the previous one's writes are in flight; never waits for a write. */
void buf_clean_ask(buf_pool *pool);

#endif
