/* The sequence table: next per (seq, graph), loaded from KS_SEQ on a miss. A slot is never emptied, only taken over by
 * another key once its value is durable, so a probe chain never breaks. */
#include "ckpt_internal.h"

enum : uint32_t { SEQ_PER_SLAB = MEM_SLAB_BYTES / CKPT_SEQ_ENTRY_BYTES };

static uint32_t table_entries(uint64_t arena_bytes)
{
    uint64_t n = arena_bytes / 262144;
    return n < CKPT_SEQ_TABLE_MIN ? CKPT_SEQ_TABLE_MIN : n > CKPT_SEQ_TABLE_MAX ? CKPT_SEQ_TABLE_MAX : (uint32_t)n;
}

static struct ckpt_seq *entry(struct ckpt *ckp, uint32_t index)
{
    return (struct ckpt_seq *)ckp->seq_slab[index / SEQ_PER_SLAB].ptr + index % SEQ_PER_SLAB;
}

static uint32_t home(const struct ckpt *ckp, uint16_t seq, uint64_t graph)
{
    uint64_t hash = (graph * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)seq * 0xC2B2AE3D27D4EB4Full);
    return (uint32_t)((hash ^ hash >> 29) % ckp->n_seqs);
}

uint64_t ckpt_fixed_bytes(uint64_t arena_bytes)
{
    uint32_t n = table_entries(arena_bytes);
    // The open state, the commit queue and its two slabs of commit records, then the sequence table.
    return 4ull * MEM_SLAB_BYTES + (uint64_t)(n + SEQ_PER_SLAB - 1) / SEQ_PER_SLAB * MEM_SLAB_BYTES;
}

cn_status ckpt_seq_init(struct ckpt *ckp)
{
    ckp->n_seqs = table_entries(ckp->deps.arena_bytes);
    for (uint32_t ent = 0; ent * SEQ_PER_SLAB < ckp->n_seqs; ent++) {
        CN_TRY(mem_slab_get(ckp->deps.mem, MEM_ACC_FIXED, &ckp->seq_slab[ent]));
        memset(ckp->seq_slab[ent].ptr, 0, MEM_SLAB_BYTES);
    }
    os_mutex_init(&ckp->seq_mutex, OS_RANK_CKPT_SEQ);
    ckp->seq_mutex_ready = true;
    return CN_OK;
}

void ckpt_seq_close(struct ckpt *ckp)
{
    if (ckp->seq_mutex_ready) os_mutex_deinit(&ckp->seq_mutex);
    ckp->seq_mutex_ready = false;
    for (uint32_t ent = 0; ent < 2; ent++)
        if (ckp->seq_slab[ent].ptr != nullptr) mem_slab_put(ckp->deps.mem, MEM_ACC_FIXED, ckp->seq_slab[ent]);
}

static void seq_key(uint8_t out[12], uint16_t seq, uint64_t graph)
{
    base_put_be32(out, (uint32_t)FMT_KS_SEQ << 16 | seq);
    base_put_be64(out + 4, graph);
}

/* Under seq_mutex: the key's entry, else the slot a load may take (free or durable), else nullptr. */
static struct ckpt_seq *find(struct ckpt *ckp, uint16_t seq, uint64_t graph, struct ckpt_seq **slot)
{
    *slot = nullptr;
    uint32_t index = home(ckp, seq, graph);
    for (uint32_t probe = 0; probe < ckp->n_seqs; probe++, index = (index + 1) % ckp->n_seqs) {
        struct ckpt_seq *ent = entry(ckp, index);
        if (!ent->used) {
            if (*slot == nullptr) *slot = ent;
            return nullptr;
        }
        if (ent->seq == seq && ent->graph == graph) return ent;
        if (*slot == nullptr && atomic_load_explicit(&ent->next, memory_order_relaxed) == ent->written) *slot = ent;
    }
    return nullptr;
}

/* Holding nothing: reads the KS_SEQ value of (seq, graph), 1 when there is no row. */
static cn_status load_row(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t *next)
{
    uint8_t key[12];
    seq_key(key, seq, graph);
    bt_cursor cur;
    *next = 1;
    cn_status status = bt_seek(&cur, ckp->deps.buf, ckp->sm, &ckp->meta.tree, (cn_slice){key, sizeof key}, BT_GE);
    if (status == CN_OK) {
        cn_slice got_key, got_val;
        bool lob = false;
        status = bt_entry(&cur, &got_key, &got_val, &lob);
        if (status == CN_OK && got_key.len == sizeof key && memcmp(got_key.ptr, key, sizeof key) == 0) {
            base_cursor vcur = {got_val.ptr, got_val.ptr + got_val.len};
            if (lob || !base_rd_u64le(&vcur, next) || vcur.p != vcur.end) {
                sm_corruption_seen(ckp->sm, 0);
                status = CN_ERR_CORRUPT_PAGE;
            }
        }
    }
    bt_cursor_close(&cur);
    return status == CN_EOF ? CN_OK : status;
}

/* The entry of (seq, graph), with seq_mutex held on CN_OK. CN_WAIT when every slot holds a moved value. */
static cn_status acquire(struct ckpt *ckp, uint16_t seq, uint64_t graph, struct ckpt_seq **out)
{
    struct ckpt_seq *slot = nullptr;
    os_mutex_lock(&ckp->seq_mutex);
    *out = find(ckp, seq, graph, &slot);
    while (*out == nullptr) {
        // While unlocked, another take can load the key, move it, flush it and lose its entry to a takeover: the row
        // read then is stale, so a takeover in between means reading it again.
        const uint64_t takeovers = ckp->seq_takeovers;
        os_mutex_unlock(&ckp->seq_mutex);
        uint64_t next = 0;
        CN_TRY(load_row(ckp, seq, graph, &next));
        os_mutex_lock(&ckp->seq_mutex);
        *out = find(ckp, seq, graph, &slot);
        if (*out != nullptr || ckp->seq_takeovers != takeovers) continue;
        if (slot == nullptr) {
            os_mutex_unlock(&ckp->seq_mutex);
            return CN_WAIT;
        }
        if (slot->used) ckp->seq_takeovers++;
        slot->seq = seq;
        slot->graph = graph;
        slot->written = next;
        atomic_store_explicit(&slot->next, next, memory_order_relaxed);
        slot->used = true;
        *out = slot;
    }
    return CN_OK;
}

cn_status ckpt_seq_take(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t n, struct sch_wait_desc *wait,
                        uint64_t *first)
{
    struct ckpt_seq *ent = nullptr;
    cn_status got = acquire(ckp, seq, graph, &ent);
    if (got == CN_WAIT) {
        // Only a checkpoint writes moved values, after which their entries can be taken over.
        uint32_t seen = atomic_load_explicit(&ckp->ended, memory_order_acquire), ticket = 0;
        CN_TRY(ckpt_request(ckp, CKPT_REASON_SEQ, &ticket));
        if (wait != nullptr) sch_wait_arm(wait, &ckp->ended, seen);
        return CN_WAIT;
    }
    CN_TRY(got);
    uint64_t next = atomic_load_explicit(&ent->next, memory_order_relaxed);
    cn_status status = CN_OK;
    if (n > CKPT_ID_SPACE - next) {
        status = CN_ERR_ID_SPACE;
    } else {
        *first = next;
        atomic_store_explicit(&ent->next, next + n, memory_order_relaxed);
    }
    os_mutex_unlock(&ckp->seq_mutex);
    return status;
}

cn_status ckpt_seq_raise(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t next)
{
    struct ckpt_seq *ent = nullptr;
    CN_TRY(acquire(ckp, seq, graph, &ent));
    if (next > atomic_load_explicit(&ent->next, memory_order_relaxed))
        atomic_store_explicit(&ent->next, next, memory_order_relaxed);
    os_mutex_unlock(&ckp->seq_mutex);
    return CN_OK;
}

cn_status ckpt_seq_peek(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t *next)
{
    struct ckpt_seq *slot = nullptr;
    os_mutex_lock(&ckp->seq_mutex);
    const struct ckpt_seq *ent = find(ckp, seq, graph, &slot);
    // A miss takes no slot: the leader of a commit could not wait for one.
    for (bool stale = true; ent == nullptr && stale; ent = find(ckp, seq, graph, &slot)) {
        const uint64_t takeovers = ckp->seq_takeovers;
        os_mutex_unlock(&ckp->seq_mutex);
        CN_TRY(load_row(ckp, seq, graph, next));
        os_mutex_lock(&ckp->seq_mutex);
        stale = ckp->seq_takeovers != takeovers;
    }
    if (ent != nullptr) *next = atomic_load_explicit(&ent->next, memory_order_relaxed);
    os_mutex_unlock(&ckp->seq_mutex);
    return CN_OK;
}

cn_status ckpt_seq_flush(struct ckpt *ckp, ckpt_put_fn *put, void *ctx)
{
    for (uint32_t index = 0; index < ckp->n_seqs; index++) {
        struct ckpt_seq *ent = entry(ckp, index);
        os_mutex_lock(&ckp->seq_mutex);
        bool moved = ent->used && atomic_load_explicit(&ent->next, memory_order_relaxed) != ent->written;
        uint64_t next = atomic_load_explicit(&ent->next, memory_order_relaxed);
        uint16_t seq = ent->seq;
        uint64_t graph = ent->graph;
        os_mutex_unlock(&ckp->seq_mutex);
        if (!moved) continue;
        uint8_t key[12], val[8];
        seq_key(key, seq, graph);
        base_put_le64(val, next);
        CN_TRY(put(ctx, (cn_slice){key, sizeof key}, (cn_slice){val, sizeof val}));
        // A moved entry is never taken over, so s is still (seq, graph). A take since the read keeps it moved.
        os_mutex_lock(&ckp->seq_mutex);
        ent->written = next;
        os_mutex_unlock(&ckp->seq_mutex);
    }
    return CN_OK;
}
