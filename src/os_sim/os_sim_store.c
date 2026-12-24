/* The sector store: each written 512-byte sector keeps its durable version and every unsynced version above it, so a
 * crash can keep any of them. */
#include "os_sim_internal.h"

enum : uint32_t {
    OS_SIM_STORE_BLOCKS = 2097152, /* 1 GiB of written sectors, a test-only bound that traps when passed */
    OS_SIM_INDEX_SLOTS = 2 * OS_SIM_STORE_BLOCKS,
    OS_SIM_COMMIT_STEP = 2048,
};

/* One stored version of one sector. */
struct os_sim_block {
    uint64_t sector;
    uint64_t write_seq;
    uint32_t node;
    uint32_t older; /* the previous version of this sector */
    uint32_t node_prev, node_next;
    uint32_t pend_prev, pend_next; /* the node's unsynced versions in write order */
    bool pending;
    bool hidden;     /* a durable version past an unsynced shrink: reads as zeros */
    bool dropped;    /* an unsynced version a failed sync discarded: still read, never written back */
    bool unreadable; /* a sector a power cut left half written */
};

static struct {
    uint8_t *data;
    struct os_sim_block *blocks;
    uint32_t *index; /* (node, sector) to newest version + 1, linear probing; 0 is empty */
    uint32_t high_water, committed, free_head;
} store;

void os_sim_store_reset(void)
{
    if (store.data == nullptr) {
        store.data = os_sim_region_reserve((uint64_t)OS_SIM_STORE_BLOCKS * OS_SIM_SECTOR);
        store.blocks = os_sim_region_reserve((uint64_t)OS_SIM_STORE_BLOCKS * sizeof(struct os_sim_block));
        store.index = os_sim_region_reserve((uint64_t)OS_SIM_INDEX_SLOTS * sizeof(uint32_t));
        CN_ASSERT(store.data != nullptr && store.blocks != nullptr && store.index != nullptr);
    } else {
        // Decommitted pages come back as zeros, so a new run starts on an empty disk without touching them.
        os_sim_region_decommit(store.data, (uint64_t)store.committed * OS_SIM_SECTOR);
        os_sim_region_decommit(store.blocks, (uint64_t)store.committed * sizeof(struct os_sim_block));
        os_sim_region_decommit(store.index, (uint64_t)OS_SIM_INDEX_SLOTS * sizeof(uint32_t));
    }
    bool committed = os_sim_region_commit(store.index, (uint64_t)OS_SIM_INDEX_SLOTS * sizeof(uint32_t));
    CN_ASSERT(committed);
    store.high_water = 0;
    store.committed = 0;
    store.free_head = OS_SIM_NONE;
}

static uint32_t os_sim_home(uint32_t node, uint64_t sector)
{
    static_assert(OS_SIM_NODES == 1024);
    return (uint32_t)(os_sim_mix(sector << 10 | node) & (OS_SIM_INDEX_SLOTS - 1));
}

static uint32_t os_sim_index_slot(uint32_t node, uint64_t sector)
{
    for (uint32_t slot = os_sim_home(node, sector);; slot = (slot + 1) & (OS_SIM_INDEX_SLOTS - 1)) {
        uint32_t entry = store.index[slot];
        if (entry == 0) return slot;
        const struct os_sim_block *block = &store.blocks[entry - 1];
        if (block->node == node && block->sector == sector) return slot;
    }
}

static uint32_t os_sim_newest(uint32_t node, uint64_t sector)
{
    return store.index[os_sim_index_slot(node, sector)] - 1; // OS_SIM_NONE when empty
}

static void os_sim_index_set(uint32_t node, uint64_t sector, uint32_t block)
{
    store.index[os_sim_index_slot(node, sector)] = block + 1;
}

static void os_sim_index_remove(uint32_t node, uint64_t sector)
{
    uint32_t hole = os_sim_index_slot(node, sector);
    if (store.index[hole] == 0) return;
    // Backward-shift deletion keeps every probe chain unbroken without tombstones.
    for (uint32_t next = (hole + 1) & (OS_SIM_INDEX_SLOTS - 1); store.index[next] != 0;
         next = (next + 1) & (OS_SIM_INDEX_SLOTS - 1)) {
        const struct os_sim_block *block = &store.blocks[store.index[next] - 1];
        uint32_t home = os_sim_home(block->node, block->sector);
        if (((next - home) & (OS_SIM_INDEX_SLOTS - 1)) >= ((next - hole) & (OS_SIM_INDEX_SLOTS - 1))) {
            store.index[hole] = store.index[next];
            hole = next;
        }
    }
    store.index[hole] = 0;
}

static void os_sim_pending_unlink(uint32_t block)
{
    struct os_sim_block *version = &store.blocks[block];
    struct os_sim_node *node = &os_sim.nodes[version->node];
    if (version->pend_prev == OS_SIM_NONE)
        node->pending_head = version->pend_next;
    else
        store.blocks[version->pend_prev].pend_next = version->pend_next;
    if (version->pend_next == OS_SIM_NONE)
        node->pending_tail = version->pend_prev;
    else
        store.blocks[version->pend_next].pend_prev = version->pend_prev;
    version->pending = false;
}

static void os_sim_block_free(uint32_t block)
{
    struct os_sim_block *version = &store.blocks[block];
    if (version->pending) os_sim_pending_unlink(block);
    if (version->node_prev == OS_SIM_NONE)
        os_sim.nodes[version->node].blocks = version->node_next;
    else
        store.blocks[version->node_prev].node_next = version->node_next;
    if (version->node_next != OS_SIM_NONE) store.blocks[version->node_next].node_prev = version->node_prev;
    version->node_next = store.free_head;
    store.free_head = block;
}

/* The first unsynced version of the node, from block on, that the OS may still write back. */
static uint32_t os_sim_first_live(uint32_t block)
{
    while (block != OS_SIM_NONE && store.blocks[block].dropped) block = store.blocks[block].pend_next;
    return block;
}

/* The OS may write back on its own: the oldest unsynced version becomes durable, which frees the one below it. */
static bool os_sim_writeback_oldest(void)
{
    uint32_t oldest = OS_SIM_NONE;
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        uint32_t head =
            os_sim.nodes[i].kind == OS_SIM_FILE ? os_sim_first_live(os_sim.nodes[i].pending_head) : OS_SIM_NONE;
        if (head != OS_SIM_NONE &&
            (oldest == OS_SIM_NONE || store.blocks[head].write_seq < store.blocks[oldest].write_seq))
            oldest = head;
    }
    if (oldest == OS_SIM_NONE) return false;
    uint32_t below = store.blocks[oldest].older;
    if (below != OS_SIM_NONE) os_sim_block_free(below);
    store.blocks[oldest].older = OS_SIM_NONE;
    os_sim_pending_unlink(oldest);
    return true;
}

static uint32_t os_sim_block_alloc(void)
{
    for (;;) {
        if (store.free_head != OS_SIM_NONE) {
            uint32_t block = store.free_head;
            store.free_head = store.blocks[block].node_next;
            return block;
        }
        if (store.high_water < OS_SIM_STORE_BLOCKS) {
            if (store.high_water == store.committed) {
                if (!os_sim_region_commit(store.data + (uint64_t)store.committed * OS_SIM_SECTOR,
                                          (uint64_t)OS_SIM_COMMIT_STEP * OS_SIM_SECTOR) ||
                    !os_sim_region_commit(store.blocks + store.committed,
                                          (uint64_t)OS_SIM_COMMIT_STEP * sizeof(struct os_sim_block)))
                    return OS_SIM_NONE;
                store.committed += OS_SIM_COMMIT_STEP;
            }
            return store.high_water++;
        }
        if (!os_sim_writeback_oldest()) return OS_SIM_NONE;
    }
}

cn_status os_sim_store_write(uint32_t node, uint64_t offset, const uint8_t *src, uint32_t len, uint64_t write_seq)
{
    struct os_sim_node *file = &os_sim.nodes[node];
    while (len > 0) {
        uint64_t sector = offset / OS_SIM_SECTOR;
        uint32_t within = (uint32_t)(offset % OS_SIM_SECTOR);
        uint32_t piece = OS_SIM_SECTOR - within < len ? OS_SIM_SECTOR - within : len;
        // Allocation may write back other versions but never changes which version is the newest.
        uint32_t older = os_sim_newest(node, sector);
        // Part of a sector is written by reading the rest first, which fails on an unreadable sector.
        bool merge = piece < OS_SIM_SECTOR && older != OS_SIM_NONE && !store.blocks[older].hidden;
        if (merge && store.blocks[older].unreadable) return CN_ERR_IO;
        uint32_t block = os_sim_block_alloc();
        if (block == OS_SIM_NONE) os_sim_trap("more than 1 GiB of written sectors, a test-only bound");
        uint8_t *bytes = store.data + (uint64_t)block * OS_SIM_SECTOR;
        if (merge)
            memcpy(bytes, store.data + (uint64_t)older * OS_SIM_SECTOR, OS_SIM_SECTOR);
        else if (piece < OS_SIM_SECTOR)
            memset(bytes, 0, OS_SIM_SECTOR);
        memcpy(bytes + within, src, piece);
        store.blocks[block] = (struct os_sim_block){
            .sector = sector,
            .write_seq = write_seq,
            .node = node,
            .older = older,
            .node_prev = OS_SIM_NONE,
            .node_next = file->blocks,
            .pend_prev = file->pending_tail,
            .pend_next = OS_SIM_NONE,
            .pending = true,
        };
        if (file->blocks != OS_SIM_NONE) store.blocks[file->blocks].node_prev = block;
        file->blocks = block;
        if (file->pending_tail == OS_SIM_NONE)
            file->pending_head = block;
        else
            store.blocks[file->pending_tail].pend_next = block;
        file->pending_tail = block;
        os_sim_index_set(node, sector, block);
        offset += piece;
        src += piece;
        len -= piece;
    }
    return CN_OK;
}

void os_sim_store_spoil(uint32_t node, uint64_t offset, uint32_t len, bool every)
{
    for (uint64_t sector = offset / OS_SIM_SECTOR; sector * OS_SIM_SECTOR < offset + len; sector++) {
        uint32_t block = os_sim_newest(node, sector);
        if (block != OS_SIM_NONE && (every || (os_sim_random() & 1) != 0)) store.blocks[block].unreadable = true;
    }
}

/* Keeps survivor (a version in the chain of newest, or none) as the only version of the sector, and durable. */
static void os_sim_chain_resolve(uint32_t newest, uint32_t survivor)
{
    uint32_t node = store.blocks[newest].node;
    uint64_t sector = store.blocks[newest].sector;
    if (survivor == OS_SIM_NONE)
        os_sim_index_remove(node, sector);
    else
        os_sim_index_set(node, sector, survivor);
    for (uint32_t version = newest; version != OS_SIM_NONE;) {
        uint32_t older = store.blocks[version].older;
        if (version != survivor) os_sim_block_free(version);
        version = older;
    }
    if (survivor == OS_SIM_NONE) return;
    store.blocks[survivor].older = OS_SIM_NONE;
    if (store.blocks[survivor].pending) os_sim_pending_unlink(survivor);
}

static bool os_sim_all_zero(const uint8_t *bytes, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
        if (bytes[i] != 0) return false;
    return true;
}

static uint32_t os_sim_durable_base(uint32_t version)
{
    while (version != OS_SIM_NONE && store.blocks[version].pending) version = store.blocks[version].older;
    return version;
}

bool os_sim_store_read(uint32_t node, uint64_t offset, uint8_t *dst, uint32_t len)
{
    while (len > 0) {
        uint32_t within = (uint32_t)(offset % OS_SIM_SECTOR);
        uint32_t piece = OS_SIM_SECTOR - within < len ? OS_SIM_SECTOR - within : len;
        uint32_t block = os_sim_newest(node, offset / OS_SIM_SECTOR);
        // The cache may evict a dropped page, which is clean, so a read can bring back what the disk holds.
        if (block != OS_SIM_NONE && store.blocks[block].dropped && (os_sim_random() & 1) != 0) {
            uint32_t on_disk = os_sim_durable_base(block);
            os_sim_chain_resolve(block, on_disk);
            block = on_disk;
        }
        if (block == OS_SIM_NONE || store.blocks[block].hidden)
            memset(dst, 0, piece);
        else if (store.blocks[block].unreadable)
            return false;
        else
            memcpy(dst, store.data + (uint64_t)block * OS_SIM_SECTOR + within, piece);
        offset += piece;
        dst += piece;
        len -= piece;
    }
    return true;
}

void os_sim_store_persist(uint32_t node, uint64_t offset, uint32_t len)
{
    CN_ASSERT(offset + len <= os_sim.nodes[node].durable_size);
    for (uint64_t at = offset; at < offset + len; at += OS_SIM_SECTOR) {
        uint32_t block = os_sim_newest(node, at / OS_SIM_SECTOR);
        os_sim_chain_resolve(block, block);
    }
}

void os_sim_store_sync(uint32_t node, uint8_t settle)
{
    for (uint32_t block = os_sim.nodes[node].pending_head; block != OS_SIM_NONE;) {
        // Resolving frees only versions of this sector, which are this block or older ones that were already passed.
        uint32_t next = store.blocks[block].pend_next;
        // A failed sync leaves the pages in the cache, marked clean: reads still see them, but no later sync writes
        // them.
        if (settle == OS_SIM_SETTLE_DROP) store.blocks[block].dropped = true;
        bool newest = os_sim_newest(node, store.blocks[block].sector) == block && !store.blocks[block].dropped;
        if (newest && (settle == OS_SIM_SETTLE_ALL || (settle == OS_SIM_SETTLE_SOME && (os_sim_random() & 1) != 0)))
            os_sim_chain_resolve(block, block);
        block = next;
    }
    if (settle != OS_SIM_SETTLE_ALL) return;
    // The shrinks are durable now, so what they hid is gone.
    for (uint32_t block = os_sim.nodes[node].blocks; block != OS_SIM_NONE;) {
        uint32_t next = store.blocks[block].node_next;
        if (store.blocks[block].hidden) {
            os_sim_index_remove(node, store.blocks[block].sector);
            os_sim_block_free(block);
        }
        block = next;
    }
}

void os_sim_store_truncate(uint32_t node, uint64_t size)
{
    uint64_t kept_sectors = (size + OS_SIM_SECTOR - 1) / OS_SIM_SECTOR;
    for (uint32_t block = os_sim.nodes[node].blocks; block != OS_SIM_NONE;) {
        uint32_t next = store.blocks[block].node_next;
        uint64_t sector = store.blocks[block].sector;
        if (sector >= kept_sectors) {
            if (os_sim_newest(node, sector) == block) os_sim_index_remove(node, sector);
            os_sim_block_free(block);
        }
        block = next;
    }
    uint32_t tail = (uint32_t)(size % OS_SIM_SECTOR);
    if (tail == 0) return;
    // A later growth must read zeros past the cut, whichever version survives.
    for (uint32_t version = os_sim_newest(node, size / OS_SIM_SECTOR); version != OS_SIM_NONE;
         version = store.blocks[version].older)
        memset(store.data + (uint64_t)version * OS_SIM_SECTOR + tail, 0, OS_SIM_SECTOR - tail);
}

cn_status os_sim_store_shrink(uint32_t node, uint64_t size)
{
    uint64_t kept_sectors = (size + OS_SIM_SECTOR - 1) / OS_SIM_SECTOR;
    const struct os_sim_node *file = &os_sim.nodes[node];
    // The cut leaves the versions of the tail sector as they are, so its zeroing write is judged first. If that write
    // fails on an unreadable sector, the shrink fails before anything past the cut changes.
    uint32_t tail = (uint32_t)(size % OS_SIM_SECTOR);
    uint32_t newest = tail == 0 ? OS_SIM_NONE : os_sim_newest(node, size / OS_SIM_SECTOR);
    if (newest != OS_SIM_NONE && store.blocks[newest].hidden) newest = OS_SIM_NONE;
    uint8_t *bytes = newest == OS_SIM_NONE ? nullptr : store.data + (uint64_t)newest * OS_SIM_SECTOR;
    bool rewrite =
        bytes != nullptr && !store.blocks[newest].pending && !os_sim_all_zero(bytes + tail, OS_SIM_SECTOR - tail);
    if (rewrite && store.blocks[newest].unreadable) return CN_ERR_IO;
    // Unsynced versions past the cut are removed in write order, so the older versions of a sector have already been
    // passed.
    for (uint32_t block = file->pending_head; block != OS_SIM_NONE;) {
        uint32_t next = store.blocks[block].pend_next;
        uint64_t sector = store.blocks[block].sector;
        if (sector >= kept_sectors && os_sim_newest(node, sector) == block)
            os_sim_chain_resolve(block, os_sim_durable_base(block));
        block = next;
    }
    for (uint32_t block = file->blocks; block != OS_SIM_NONE; block = store.blocks[block].node_next)
        if (store.blocks[block].sector >= kept_sectors) store.blocks[block].hidden = true;
    if (bytes == nullptr) return CN_OK;
    if (store.blocks[newest].pending) {
        memset(bytes + tail, 0, OS_SIM_SECTOR - tail);
        return CN_OK;
    }
    // The durable tail stays for a crash. A zeroed copy above it is what the file now holds.
    static const uint8_t zeros[OS_SIM_SECTOR];
    if (!rewrite) return CN_OK;
    cn_status written = os_sim_store_write(node, size, zeros, OS_SIM_SECTOR - tail, ++os_sim.write_seq);
    CN_ASSERT(written == CN_OK);
    return CN_OK;
}

void os_sim_store_settle(uint32_t node, uint64_t size, bool shrinks_kept)
{
    for (uint32_t block = os_sim.nodes[node].blocks; block != OS_SIM_NONE;) {
        uint32_t next = store.blocks[block].node_next;
        if (store.blocks[block].hidden && shrinks_kept) {
            os_sim_index_remove(node, store.blocks[block].sector);
            os_sim_block_free(block);
        } else {
            store.blocks[block].hidden = false;
        }
        block = next;
    }
    os_sim_store_truncate(node, size);
}

/* The write_seq of the first unsynced write after the first count of them in write order, or UINT64_MAX if there are no
 * more. This is a merge of the pending lists of the nodes, each of which is in write order. */
static uint64_t os_sim_prefix_end(uint64_t count)
{
    static uint32_t cursor[OS_SIM_NODES];
    for (uint32_t i = 0; i < OS_SIM_NODES; i++)
        cursor[i] = os_sim.nodes[i].kind == OS_SIM_FILE ? os_sim_first_live(os_sim.nodes[i].pending_head) : OS_SIM_NONE;
    for (uint64_t counted = 0;; counted++) {
        uint64_t lowest = UINT64_MAX;
        for (uint32_t i = 0; i < OS_SIM_NODES; i++)
            if (cursor[i] != OS_SIM_NONE && store.blocks[cursor[i]].write_seq < lowest)
                lowest = store.blocks[cursor[i]].write_seq;
        if (lowest == UINT64_MAX || counted == count) return lowest;
        for (uint32_t i = 0; i < OS_SIM_NODES; i++)
            while (cursor[i] != OS_SIM_NONE && store.blocks[cursor[i]].write_seq == lowest)
                cursor[i] = os_sim_first_live(store.blocks[cursor[i]].pend_next);
    }
}

static bool os_sim_kept(const struct os_sim_block *version, uint32_t policy, uint64_t choice, uint64_t prefix_end)
{
    uint32_t atom = os_sim.volumes[os_sim.nodes[version->node].volume].config.physical_sector / OS_SIM_SECTOR;
    if (version->dropped) return false;
    switch (policy) {
    case OS_SIM_CRASH_KEEP: return true;
    case OS_SIM_CRASH_PREFIX: return version->write_seq < prefix_end;
    case OS_SIM_CRASH_RANDOM:
        return (os_sim_mix(choice ^ os_sim_mix(version->write_seq ^ os_sim_mix(version->sector / atom))) & 1) != 0;
    default: return false;
    }
}

void os_sim_store_crash(uint32_t policy, uint64_t choice)
{
    uint64_t prefix_end = policy == OS_SIM_CRASH_PREFIX ? os_sim_prefix_end(choice) : 0;
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        struct os_sim_node *file = &os_sim.nodes[i];
        if (file->kind != OS_SIM_FILE) continue;
        for (uint32_t block = file->pending_head; block != OS_SIM_NONE;) {
            uint32_t next = store.blocks[block].pend_next;
            uint64_t sector = store.blocks[block].sector;
            if (os_sim_newest(i, sector) == block) {
                uint32_t survivor = block;
                while (survivor != OS_SIM_NONE && store.blocks[survivor].pending &&
                       !os_sim_kept(&store.blocks[survivor], policy, choice, prefix_end))
                    survivor = store.blocks[survivor].older;
                if (survivor != OS_SIM_NONE && store.blocks[survivor].pending &&
                    file->crash_end < (sector + 1) * OS_SIM_SECTOR)
                    file->crash_end = (sector + 1) * OS_SIM_SECTOR;
                os_sim_chain_resolve(block, survivor);
            }
            block = next;
        }
    }
}
