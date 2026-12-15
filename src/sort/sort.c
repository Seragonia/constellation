/* The sorter's public calls, the run area in memory, its resumable sort, and key order. */
#include "sort_internal.h"

#include <string.h>

enum : uint32_t { SORT_WRITE_BATCH = 256, SORT_INSERT_MAX = 16 };

struct sort_work *sort_work_of(struct sort_state *sst)
{
    return (struct sort_work *)sst->work_slab.ptr;
}

cn_status sort_fail(struct sort_state *sst, cn_status status)
{
    if (sst->error == CN_OK) sst->error = status;
    return sst->error;
}

cn_status sort_cancel_check(struct sort_state *sst)
{
    if (sst->error != CN_OK) return sst->error;
    if (atomic_load_explicit(sst->ctx->cancel, memory_order_acquire) != 0) {
        base_error_set(sst->ctx->error, CN_ERR_CANCELLED, 0, "statement cancelled");
        return sort_fail(sst, CN_ERR_CANCELLED);
    }
    return CN_OK;
}

/* Record header: key_len u16, payload_len u16, seq LEB128. Returns the bytes written. */
uint32_t sort_header_put(uint8_t *dst, uint32_t key_len, uint32_t payload_len, uint64_t seq)
{
    base_wcursor cur = {dst, dst + SORT_HEADER_MAX};
    bool ok = base_wr_u16le(&cur, (uint16_t)key_len) && base_wr_u16le(&cur, (uint16_t)payload_len) &&
              base_wr_leb128(&cur, seq);
    CN_ASSERT(ok);
    return (uint32_t)(cur.p - dst);
}

/* Stored keys are at most prefix_len bytes, or with long_keys exactly prefix_len + SORT_REF_BYTES: the prefix, then a
 * reference to the whole key in the key stream. A combining payload has a bound of its own. */
bool sort_shape_ok(const struct sort_state *sst, uint32_t key_len, uint32_t payload_len)
{
    bool key_ok =
        key_len <= sst->spec.prefix_len || (sst->spec.long_keys && key_len == sst->spec.prefix_len + SORT_REF_BYTES);
    if (sst->spec.combine != nullptr && payload_len > SORT_COMBINE_MAX) return false;
    return key_ok;
}

bool sort_record_fits(const struct sort_state *sst, uint32_t key_len, uint32_t payload_len, uint64_t seq)
{
    return sort_shape_ok(sst, key_len, payload_len) &&
           (uint64_t)base_leb128_size(seq) + 4 + key_len + payload_len <= SORT_RECORD_MAX;
}

/* In-memory record views: the area's records were written by sort_area_add, so the bounds are the same ones it checked.
 */
void sort_view(const uint8_t *rec, uint32_t *key_len, uint32_t *payload_len, uint64_t *seq, const uint8_t **key,
               const uint8_t **payload)
{
    base_cursor cur = {rec, rec + SORT_RECORD_MAX};
    uint16_t key_x = 0, pos = 0;
    bool ok = base_rd_u16le(&cur, &key_x) && base_rd_u16le(&cur, &pos) && base_rd_leb128(&cur, seq);
    CN_ASSERT(ok);
    *key_len = key_x;
    *payload_len = pos;
    *key = cur.p;
    *payload = cur.p + key_x;
}

/* Reads n bytes of the key stream at off; the stream is readable while it is being appended to. */
cn_status sort_keys_read(struct sort_state *sst, uint64_t off, uint8_t *dst, uint32_t n)
{
    struct sort_work *work = sort_work_of(sst);
    uint32_t got = 0;
    while (got < n) {
        uint32_t key_x = 0;
        CN_TRY(sort_cancel_check(sst));
        CN_TRY(sort_fail(sst, tmp_stream_read_at(&work->keys, off + got, dst + got, n - got, &key_x)));
        if (key_x == 0) {
            base_error_set(sort_err_sink(sst), CN_ERR_CORRUPT_TEMP, 0, "sort key stream ends before its key");
            return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
        }
        got += key_x;
    }
    return CN_OK;
}

uint64_t sort_ref_offset(const uint8_t *ref)
{
    uint64_t val = 0;
    for (uint32_t idx = 0; idx < 8; idx++) val |= (uint64_t)ref[idx] << (8 * idx);
    return val;
}

uint32_t sort_ref_length(const uint8_t *ref)
{
    return (uint32_t)ref[8] | (uint32_t)ref[9] << 8 | (uint32_t)ref[10] << 16 | (uint32_t)ref[11] << 24;
}

static void sort_ref_point(uint8_t *ref, uint64_t off)
{
    for (uint32_t idx = 0; idx < 8; idx++) ref[idx] = (uint8_t)(off >> (8 * idx));
}

/* The tail of the key at off, past the prefix, from a cache slot; a miss reads it into the slot that does not hold
 * keep, the other key of the comparison. nullptr on an error, which is sticky. */
static const uint8_t *sort_tail_cached(struct sort_state *sst, uint64_t off, uint32_t len, uint64_t keep)
{
    struct sort_work *work = sort_work_of(sst);
    for (uint32_t slot = 0; slot < 2; slot++)
        if (work->cache_len[slot] == len && work->cache_off[slot] == off) return work->cache[slot];
    uint32_t slot = work->cache_len[0] != 0 && work->cache_off[0] == keep ? 1 : 0;
    work->cache_len[slot] = 0;
    uint32_t prefix = sst->spec.prefix_len;
    if (sort_keys_read(sst, off + prefix, work->cache[slot], len - prefix) != CN_OK) return nullptr;
    work->cache_off[slot] = off;
    work->cache_len[slot] = len;
    return work->cache[slot];
}

/* Orders two long stored keys (equal prefixes) by their whole keys in the key stream: -1, 0 or 1; 0 when they are
 * equal. Each record has its own copy of its key in the stream, often in another extent than the key it is compared
 * with: equal keys are pointed at one copy, and two tails stay cached, else every tie reads two extents. Errors are
 * sticky and return 0. */
int sort_tail_order(struct sort_state *sst, const uint8_t *key_a, const uint8_t *key_b)
{
    struct sort_work *work = sort_work_of(sst);
    uint32_t prefix = sst->spec.prefix_len;
    uint64_t off_a = sort_ref_offset(key_a + prefix), off_b = sort_ref_offset(key_b + prefix);
    uint32_t len_a = sort_ref_length(key_a + prefix), len_b = sort_ref_length(key_b + prefix);
    uint32_t common = len_a < len_b ? len_a : len_b;
    int order = len_a == len_b ? 0 : (len_a < len_b ? -1 : 1);
    int cmp = 0;
    if (len_a - prefix <= SORT_TAIL_CACHE_BYTES && len_b - prefix <= SORT_TAIL_CACHE_BYTES) {
        const uint8_t *tail_a = sort_tail_cached(sst, off_a, len_a, off_b);
        const uint8_t *tail_b = tail_a == nullptr ? nullptr : sort_tail_cached(sst, off_b, len_b, off_a);
        if (tail_b == nullptr) return 0;
        cmp = memcmp(tail_a, tail_b, common - prefix);
    } else {
        for (uint32_t pos = prefix; pos < common && cmp == 0;) {
            uint32_t chunk = common - pos < SORT_TAIL_BUF_BYTES ? common - pos : SORT_TAIL_BUF_BYTES;
            if (sort_keys_read(sst, off_a + pos, work->tail_a, chunk) != CN_OK) return 0;
            if (sort_keys_read(sst, off_b + pos, work->tail_b, chunk) != CN_OK) return 0;
            cmp = memcmp(work->tail_a, work->tail_b, chunk);
            pos += chunk;
        }
    }
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    if (order == 0) {
        // Both stored keys are in the sorter's own memory. Pointing both at the older copy keeps a group of equal keys
        // on few copies through every later run, so a merge reads each group's key about once per input.
        uint64_t low = off_a < off_b ? off_a : off_b;
        sort_ref_point((uint8_t *)key_a + prefix, low);
        sort_ref_point((uint8_t *)key_b + prefix, low);
    }
    return order;
}

/* Keys compare by memcmp of their common part (at most prefix_len bytes), then the shorter key first, then the whole
 * keys of two long keys, then seq. Equal keys with equal seq trap: the order must be total. */
int sort_compare(struct sort_state *sst, const uint8_t *key_a, uint32_t a_len, uint64_t a_seq, const uint8_t *key_b,
                 uint32_t b_len, uint64_t b_seq)
{
    uint32_t prefix = sst->spec.prefix_len;
    if (sst->spec.compare != nullptr) {
        int order = 0;
        cn_status status = sst->spec.compare(sst->spec.compare_ctx, (cn_slice){key_a, a_len},
                                            (cn_slice){key_b, b_len}, &order);
        if (status != CN_OK) {
            sort_fail(sst, status);
            return 0;
        }
        if (order) return order;
        CN_ASSERT(a_seq != b_seq);
        return a_seq < b_seq ? -1 : 1;
    }
    uint32_t common = a_len < b_len ? a_len : b_len;
    if (common > prefix) common = prefix;
    int cmp = memcmp(key_a, key_b, common);
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    if (a_len != b_len) return a_len < b_len ? -1 : 1;
    if (a_len > prefix) {
        int ord = sort_tail_order(sst, key_a, key_b);
        if (sst->error != CN_OK) return 0;
        if (ord != 0) return ord;
    }
    if (a_seq != b_seq) return a_seq < b_seq ? -1 : 1;
    CN_ASSERT(false);
    return 0;
}

static mem_slab *sort_slot(struct sort_dir *dir, uint32_t i)
{
    if (i < SORT_INLINE) return &dir->first[i];
    i -= SORT_INLINE;
    return &dir->pages[i / SORT_DIR][i % SORT_DIR];
}

uint8_t *sort_entry(struct sort_state *sst, uint32_t idx, uint32_t *offset)
{
    struct sort_work *work = sort_work_of(sst);
    uint8_t *entry = (uint8_t *)sort_slot(&work->ent, idx / SORT_ENTRIES_PER_SLAB)->ptr +
                     (size_t)(idx % SORT_ENTRIES_PER_SLAB) * SORT_ENTRY_BYTES;
    if (offset != nullptr) memcpy(offset, entry + SORT_ENTRY_PREFIX, 4);
    return entry;
}


uint8_t *sort_record_at(struct sort_state *sst, uint32_t off)
{
    struct sort_work *work = sort_work_of(sst);
    return (uint8_t *)sort_slot(&work->rec, off >> 16)->ptr + (off & 0xFFFF);
}

/* Compares two area entries: the 16-byte prefix first, then the records. */
static int sort_entry_compare(struct sort_state *sst, uint32_t idx, uint32_t jdx)
{
    if (idx == jdx) return 0;
    uint32_t off_i = 0, off_j = 0;
    const uint8_t *ent_i = sort_entry(sst, idx, &off_i), *ent_j = sort_entry(sst, jdx, &off_j);
    // The prefix as two big-endian words: one compare each, no call.
    uint64_t wi[2], wj[2];
    memcpy(wi, ent_i, 16);
    memcpy(wj, ent_j, 16);
    int cmp = 0;
    if (wi[0] != wj[0])
        cmp = __builtin_bswap64(wi[0]) < __builtin_bswap64(wj[0]) ? -1 : 1;
    else if (wi[1] != wj[1])
        cmp = __builtin_bswap64(wi[1]) < __builtin_bswap64(wj[1]) ? -1 : 1;
    if (cmp != 0) return cmp;
    uint32_t klen_i = 0, klen_j = 0, pay_i = 0, pay_j = 0;
    uint64_t seq_i = 0, seq_j = 0;
    const uint8_t *ki_p = nullptr, *kj_p = nullptr, *pi_p = nullptr, *pj_p = nullptr;
    sort_view(sort_record_at(sst, off_i), &klen_i, &pay_i, &seq_i, &ki_p, &pi_p);
    sort_view(sort_record_at(sst, off_j), &klen_j, &pay_j, &seq_j, &kj_p, &pj_p);
    return sort_compare(sst, ki_p, klen_i, seq_i, kj_p, klen_j, seq_j);
}

static void sort_entry_swap(struct sort_state *sst, uint32_t idx, uint32_t jdx)
{
    uint8_t tmp[SORT_ENTRY_BYTES];
    uint8_t *ent_a = sort_entry(sst, idx, nullptr), *ent_b = sort_entry(sst, jdx, nullptr);
    memcpy(tmp, ent_a, SORT_ENTRY_BYTES);
    memcpy(ent_a, ent_b, SORT_ENTRY_BYTES);
    memcpy(ent_b, tmp, SORT_ENTRY_BYTES);
}

/* One heap sift-down inside [base, base + n). Each sift is at most log2(n) comparisons, a bounded step. */
static void sort_sift(struct sort_state *sst, uint32_t base, uint32_t root, uint32_t n)
{
    for (;;) {
        uint32_t child = 2 * root + 1;
        if (child >= n) return;
        if (child + 1 < n && sort_entry_compare(sst, base + child, base + child + 1) < 0) child++;
        if (sort_entry_compare(sst, base + root, base + child) >= 0) return;
        sort_entry_swap(sst, base + root, base + child);
        root = child;
    }
}

/* Runs the explicit-stack introsort for up to SORT_BUDGET comparisons. Returns done when the stack is empty. Frames are
 * partitions with a resumable Hoare scan, or heaps past the depth limit; a range under SORT_INSERT_MAX is insertion
 * sorted in one step. */
static cn_status sort_frames_step(struct sort_state *sst, struct sort_frame *frames, bool partition, bool *done)
{
    uint32_t limit = 2;
    for (uint32_t mid = sst->ent_n; mid > 1; mid >>= 1) limit += 2;
    *done = false;
    while (sst->frame_top > 0) {
        if (sst->budget == 0) return CN_OK;
        CN_TRY(sort_cancel_check(sst));
        struct sort_frame *frame = &frames[sst->frame_top - 1];
        if (frame->kind == SORT_FRAME_PART) {
            if (frame->high <= frame->low) {
                sst->frame_top--;
                continue;
            }
            if (frame->high - frame->low < SORT_INSERT_MAX) {
                for (uint32_t idx = frame->low + 1; idx <= frame->high; idx++)
                    for (uint32_t jdx = idx; jdx > frame->low && sort_entry_compare(sst, jdx - 1, jdx) > 0; jdx--)
                        sort_entry_swap(sst, jdx - 1, jdx);
                sst->frame_top--;
                continue;
            }
            if (frame->stage == SORT_PART_INIT) {
                uint32_t mid = frame->low + (frame->high - frame->low) / 2;
                if (sort_entry_compare(sst, mid, frame->low) < 0) sort_entry_swap(sst, mid, frame->low);
                if (sort_entry_compare(sst, frame->high, frame->low) < 0) sort_entry_swap(sst, frame->high, frame->low);
                if (sort_entry_compare(sst, frame->high, mid) < 0) sort_entry_swap(sst, frame->high, mid);
                sort_entry_swap(sst, mid, frame->high - 1);
                frame->idx = frame->low;
                frame->jdx = frame->high - 1;
                frame->stage = SORT_PART_I;
            }
            /* The pivot is the entry at hi - 1, unmoved by the scan. */
            uint32_t pivot = frame->high - 1;
            for (;;) {
                if (frame->stage == SORT_PART_I) {
                    for (;;) {
                        if (sst->budget == 0) return CN_OK;
                        frame->idx++;
                        sst->budget--;
                        if (sort_entry_compare(sst, frame->idx, pivot) >= 0) break;
                    }
                    frame->stage = SORT_PART_J;
                }
                /* Scan j down; a stop at lo is taken without moving. */
                for (;;) {
                    if (sst->budget == 0) return CN_OK;
                    if (frame->jdx <= frame->low) break;
                    frame->jdx--;
                    sst->budget--;
                    if (sort_entry_compare(sst, pivot, frame->jdx) >= 0) break;
                }
                if (frame->idx >= frame->jdx) break;
                sort_entry_swap(sst, frame->idx, frame->jdx);
                frame->stage = SORT_PART_I;
            }
            sort_entry_swap(sst, frame->idx, frame->high - 1);
            uint32_t split = frame->idx, low = frame->low, high = frame->high, depth = frame->depth;
            sst->frame_top--;
            struct sort_frame left = {low,           split == 0 ? 0 : split - 1, depth + 1, 0, 0, SORT_FRAME_PART,
                                      SORT_PART_INIT};
            struct sort_frame right = {split + 1, high, depth + 1, 0, 0, SORT_FRAME_PART, SORT_PART_INIT};
            bool left_bigger = split - low > high - split;
            struct sort_frame *first = left_bigger ? &left : &right, *second = left_bigger ? &right : &left;
            for (int kx = 0; kx < 2; kx++) {
                struct sort_frame *child = kx == 0 ? first : second;
                if (depth + 1 >= limit && child->high > child->low) {
                    child->kind = SORT_FRAME_HEAP;
                    child->stage = SORT_HEAP_BUILD;
                    child->idx = child->high - child->low + 1;
                }
            }
            CN_ASSERT(sst->frame_top + 2 <= SORT_FRAMES_MAX);
            frames[sst->frame_top++] = *first;
            frames[sst->frame_top++] = *second;
            if (partition) return CN_OK;
            continue;
        }
        /* HEAP: lo is the base, the count is hi - lo + 1 entries (hi was the last index before the frame became a
         * heap). */
        uint32_t base = frame->low, n = frame->high - frame->low + 1;
        if (frame->stage == SORT_HEAP_BUILD) {
            while (frame->idx > 0) {
                if (sst->budget == 0) return CN_OK;
                frame->idx--;
                sort_sift(sst, base, frame->idx, n);
                sst->budget--;
            }
            frame->stage = SORT_HEAP_EXTRACT;
            frame->jdx = n - 1;
        }
        while (frame->jdx > 0) {
            if (sst->budget == 0) return CN_OK;
            sort_entry_swap(sst, base, base + frame->jdx);
            sort_sift(sst, base, 0, frame->jdx);
            frame->jdx--;
            sst->budget--;
        }
        sst->frame_top--;
    }
    *done = true;
    return CN_OK;
}

/* Starts sorting the area: frames over every entry. */
static void sort_area_begin(struct sort_state *sst)
{
    struct sort_work *work = sort_work_of(sst);
    sst->frame_top = sst->ent_n > 0 ? 1 : 0;
    if (sst->ent_n > 0)
        work->frames[0] = (struct sort_frame){0, sst->ent_n - 1, 0, 0, 0, SORT_FRAME_PART, SORT_PART_INIT};
}

static void sort_piece(void *arg, uint32_t i)
{
    struct sort_state local = *(struct sort_state *)arg;
    struct run_ctx quiet = *local.ctx;
    quiet.error = nullptr;
    local.ctx = &quiet;
    struct sort_range *range = &sort_work_of(&local)->ranges[i];
    local.frame_top = range->top;
    local.budget = 4 * SORT_BUDGET;
    bool done = false;
    if (sort_frames_step(&local, range->stack, false, &done) == CN_OK) range->top = local.frame_top;
}

cn_status sort_area_sort_step(struct sort_state *sst, bool *done)
{
    struct sort_work *work = sort_work_of(sst);
    // Only independent ranges with resident keys. Tail reads and custom comparisons share mutable state.
    bool parallel = sst->ent_n >= 65536 && !work->tails && !sst->spec.compare;
    if (parallel) {
        uint32_t widest = 0;
        for (uint32_t i = 1; i < sst->frame_top; i++)
            if (work->frames[i].high - work->frames[i].low > work->frames[widest].high - work->frames[widest].low)
                widest = i;
        if (work->partitioned || sst->frame_top >= 8 || work->frames[widest].high - work->frames[widest].low < 16384) {
            if (!work->partitioned) {
                for (uint32_t i = 0; i < sst->frame_top; i++) {
                    work->ranges[i].stack[0] = work->frames[i];
                    work->ranges[i].top = 1;
                }
                work->partitioned = true;
            }
            sch_parallel(tmp_scheduler(sst->ctx->temp), sst->frame_top, sort_piece, sst);
            *done = false;
            CN_TRY(sort_cancel_check(sst));
            for (uint32_t i = 0; i < sst->frame_top; i++)
                if (work->ranges[i].top) return CN_OK;
            memset(work->inputs, 0, sizeof(work->inputs));
            work->partitioned = false;
            sst->frame_top = 0;
            *done = true;
            return CN_OK;
        }
        struct sort_frame top = work->frames[sst->frame_top - 1];
        work->frames[sst->frame_top - 1] = work->frames[widest];
        work->frames[widest] = top;
    }
    sst->budget = SORT_BUDGET;
    bool finished = false;
    cn_status status = sort_frames_step(sst, work->frames, parallel, &finished);
    *done = finished;
    if (status != CN_OK) return sort_fail(sst, status);
    return sst->error;
}

void sort_area_release(struct sort_state *sst)
{
    struct sort_work *work = sort_work_of(sst);
    for (uint32_t idx = 0; idx < sst->ent_slabs; idx++)
        mem_slab_put(sst->ctx->runtime, sst->ctx->account, *sort_slot(&work->ent, idx));
    // Leave neighbouring record slabs at the top of the free stack for the merge windows.
    for (uint32_t idx = 0; idx < sst->rec_slabs; idx++)
        mem_slab_put(sst->ctx->runtime, sst->ctx->account, *sort_slot(&work->rec, idx));
    for (uint32_t i = 0; work->dirs && i < SORT_RUN_SLABS_MAX / SORT_DIR; i++) {
        struct sort_dir *dirs[] = {&work->rec, &work->ent};
        for (uint32_t k = 0; k < 2; k++) {
            if (!dirs[k]->pages[i]) continue;
            mem_slab_put(sst->ctx->runtime, sst->ctx->account, (mem_slab){dirs[k]->pages[i]});
            dirs[k]->pages[i] = nullptr;
            work->dirs--;
        }
    }
    work->tails = false;
    sst->rec_slabs = 0;
    sst->ent_slabs = 0;
    sst->rec_off = 0;
    sst->ent_n = 0;
}

cn_status sort_slab_take(struct sort_state *sst, mem_slab *out)
{
    cn_status status = mem_slab_get(sst->ctx->runtime, sst->ctx->account, out);
    if (status == CN_ERR_NO_GRANT) {
        base_error_set(sst->ctx->error, CN_ERR_INTERNAL, 0, "sorter slab refused inside its grant");
        return sort_fail(sst, CN_ERR_INTERNAL);
    }
    return status == CN_OK ? CN_OK : sort_fail(sst, status);
}

/* The key stream offset of a long key: an equal key appended lately is reused, else the key is appended. Equal keys
 * on one copy compare from the tail cache instead of reading a copy each. */
static cn_status sort_key_copy(struct sort_state *sst, const uint8_t *key, uint32_t key_len, uint64_t *off)
{
    struct sort_work *work = sort_work_of(sst);
    uint64_t hash = 14695981039346656037ull;
    for (uint32_t idx = 0; idx < key_len; idx++) hash = (hash ^ key[idx]) * 1099511628211ull;
    uint32_t slot = (uint32_t)(hash % SORT_DEDUP_SLOTS);
    if (work->dedup_len[slot] == key_len && work->dedup_hash[slot] == hash) {
        bool same = true;
        for (uint32_t pos = 0; pos < key_len && same;) {
            uint32_t chunk = key_len - pos < SORT_CHUNK ? key_len - pos : SORT_CHUNK;
            CN_TRY(sort_keys_read(sst, work->dedup_off[slot] + pos, work->tail_a, chunk));
            same = memcmp(work->tail_a, key + pos, chunk) == 0;
            pos += chunk;
        }
        if (same) {
            *off = work->dedup_off[slot];
            return CN_OK;
        }
    }
    *off = work->keys.length;
    CN_TRY(sort_fail(sst, tmp_stream_append(&work->keys, (cn_slice){key, key_len})));
    work->dedup_hash[slot] = hash;
    work->dedup_off[slot] = *off;
    work->dedup_len[slot] = key_len;
    return CN_OK;
}

/* Places a record in the area: CN_OK with *stored, or false when the area is full. A new slab costs one of the g − 2.
 */
/* Slabs a sorter may hold in its run area: g less the workspace and the output tail, and with long keys the key
 * stream's tail and its cache. */
uint32_t sort_area_budget(const struct sort_state *sst)
{
    return sst->spec.slabs - 2 - (sst->spec.long_keys ? 2u : 0u);
}

/* Places a record in the area: stored, or not when the area is full. A long key goes whole to the key stream first,
 * after the room is known, and the record keeps its prefix and a reference. */
cn_status sort_area_add(struct sort_state *sst, const uint8_t *key, uint32_t key_len, uint64_t seq,
                        const uint8_t *payload, uint32_t payload_len, bool *stored)
{
    struct sort_work *work = sort_work_of(sst);
    *stored = false;
    bool long_key = key_len > sst->spec.prefix_len;
    uint32_t stored_len = long_key ? sst->spec.prefix_len + SORT_REF_BYTES : key_len;
    uint32_t header = 4 + base_leb128_size(seq);
    uint32_t size = header + stored_len + payload_len;
    bool need_rec = sst->rec_slabs == 0 || sst->rec_off + size > MEM_SLAB_BYTES;
    bool need_ent = sst->ent_n % SORT_ENTRIES_PER_SLAB == 0;
    if ((need_rec && sst->rec_slabs == SORT_RUN_SLABS_MAX) ||
        (need_ent && sst->ent_slabs == SORT_RUN_SLABS_MAX)) return CN_OK;
    uint32_t held = sst->rec_slabs + sst->ent_slabs + work->dirs;
    uint32_t budget = sort_area_budget(sst) + sst->spec.share;
    mem_slab got[2];
    uint32_t n_got = 0;
    for (uint32_t k = 0; k < 2; k++) {
        if (k == 0 ? !need_rec : !need_ent) continue;
        struct sort_dir *dir = k == 0 ? &work->rec : &work->ent;
        uint32_t idx = k == 0 ? sst->rec_slabs : sst->ent_slabs;
        mem_slab **page = idx < SORT_INLINE ? nullptr : &dir->pages[(idx - SORT_INLINE) / SORT_DIR];
        for (;;) {
            uint32_t used = held + n_got;
            uint32_t required = used + (used >= SORT_BUFFERED_SLABS ? TMP_DEPTH : 0);
            mem_runtime *rt = sst->ctx->runtime;
            mem_account account = sst->ctx->account;
            cn_status status = CN_ERR_NO_GRANT;
            if (required < budget + sst->growth)
                status = mem_slab_get(rt, account, &got[n_got]);
            uint32_t extra = required < budget + sst->growth ? 1 : required + 1 - budget - sst->growth;
            if (status == CN_ERR_NO_GRANT && mem_grant_grow(rt, account, extra)) {
                sst->growth += extra;
                status = mem_slab_get(rt, account, &got[n_got]);
            }
            if (status != CN_OK) {
                while (n_got) mem_slab_put(rt, account, got[--n_got]);
                if (status != CN_ERR_NO_GRANT) return sort_fail(sst, status);
                return sst->ent_n ? CN_OK : sort_fail(sst, CN_ERR_INTERNAL);
            }
            if (!page || *page) break;
            *page = got[n_got].ptr;
            work->dirs++;
            held++;
        }
        n_got++;
    }
    n_got = 0;
    if (need_rec) {
        *sort_slot(&work->rec, sst->rec_slabs++) = got[n_got++];
        sst->rec_off = 0;
    }
    if (need_ent) *sort_slot(&work->ent, sst->ent_slabs++) = got[n_got];
    uint8_t stored_key[SORT_KEY_MAX];
    memcpy(stored_key, key, long_key ? sst->spec.prefix_len : key_len);
    if (long_key) {
        work->tails = true;
        uint64_t off = 0;
        CN_TRY(sort_key_copy(sst, key, key_len, &off));
        for (uint32_t idx = 0; idx < 8; idx++) stored_key[sst->spec.prefix_len + idx] = (uint8_t)(off >> (8 * idx));
        for (uint32_t idx = 0; idx < 4; idx++)
            stored_key[sst->spec.prefix_len + 8 + idx] = (uint8_t)(key_len >> (8 * idx));
    }
    uint8_t *dst = (uint8_t *)sort_slot(&work->rec, sst->rec_slabs - 1)->ptr + sst->rec_off;
    uint32_t written = sort_header_put(dst, stored_len, payload_len, seq);
    CN_ASSERT(written == header);
    memcpy(dst + header, stored_key, stored_len);
    memcpy(dst + header + stored_len, payload, payload_len);
    uint32_t off = ((sst->rec_slabs - 1) << 16) | sst->rec_off;
    uint8_t *entry = sort_entry(sst, sst->ent_n, nullptr);
    memset(entry, 0, SORT_ENTRY_PREFIX);
    uint32_t prefix_n = stored_len < SORT_ENTRY_PREFIX ? stored_len : SORT_ENTRY_PREFIX;
    if (prefix_n > sst->spec.prefix_len) prefix_n = sst->spec.prefix_len;
    memcpy(entry, stored_key, prefix_n);
    memcpy(entry + SORT_ENTRY_PREFIX, &off, 4);
    sst->rec_off += size;
    sst->ent_n++;
    *stored = true;
    return CN_OK;
}

cn_status sort_open(struct sorter *sst, struct run_ctx *ctx, const struct sort_spec *spec)
{
    CN_ASSERT(spec->slabs >= (spec->long_keys ? SORT_SLABS_LONG_MIN : SORT_SLABS_MIN));
    CN_ASSERT(spec->prefix_len >= 1 && spec->prefix_len <= SORT_PREFIX_MAX);
    CN_ASSERT(!(spec->unique && spec->combine != nullptr));
    CN_ASSERT(!spec->compare || (!spec->unique && !spec->combine && !spec->long_keys && spec->prefix_len >= 16));
    CN_ASSERT(ctx->cancel != nullptr);
    struct sort_state *state = (struct sort_state *)sst->state;
    memset(state, 0, sizeof(*state));
    cn_status status = mem_slab_get(ctx->runtime, ctx->account, &state->work_slab);
    if (status != CN_OK) return status == CN_ERR_NO_GRANT ? CN_ERR_INTERNAL : status;
    memset(state->work_slab.ptr, 0, MEM_SLAB_BYTES);
    state->ctx = ctx;
    state->spec = *spec;
    /* Merging holds the workspace, the output tail, the inputs, and with long keys the key stream's cache. */
    uint32_t fan_slabs = spec->slabs - (spec->long_keys ? 3u : 2u);
    state->fan = fan_slabs < SORT_FAN_MAX ? fan_slabs : SORT_FAN_MAX;
    state->phase = SORT_PH_OPEN;
    CN_TRY(sort_fail(state, tmp_stream_create(ctx, TMP_REWINDABLE, &sort_work_of(state)->keys)));
    return CN_OK;
}

cn_status sort_add(struct sorter *sst, const uint8_t *key, uint32_t key_len, uint64_t seq, const uint8_t *payload,
                   uint32_t payload_len, bool *stored)
{
    struct sort_state *state = (struct sort_state *)sst->state;
    CN_ASSERT(state->phase == SORT_PH_OPEN && state->stage == SORT_ST_IDLE && !state->finishing);
    *stored = false;
    if (state->error != CN_OK) return state->error;
    CN_TRY(sort_cancel_check(state));
    CN_ASSERT(key_len <= state->spec.prefix_len || state->spec.long_keys);
    uint32_t stored_len = key_len <= state->spec.prefix_len ? key_len : state->spec.prefix_len + SORT_REF_BYTES;
    CN_ASSERT(sort_record_fits(state, stored_len, payload_len, seq));
    /* The whole key and the payload fit one record, so the final output holds both in its slab. */
    CN_ASSERT((uint64_t)base_leb128_size(seq) + 4 + key_len + payload_len <= SORT_RECORD_MAX);
    return sort_area_add(state, key, key_len, seq, payload, payload_len, stored);
}

/* SPILL, at the sorter's first run: the run area it held in RAM and its grant. The execution id is the error record's
 * address, as in the statement's STMT_END. */
static void sort_spill_event(const struct sort_state *sst)
{
    const struct run_ctx *ctx = sst->ctx;
    struct base_event event = {
        .version = 1,
        .kind = BASE_EVENT_SPILL,
        .exec_id = (uint64_t)(uintptr_t)ctx->error,
        .time_ns = os_now_monotonic_ns(),
        .counters = {(uint64_t)(sst->rec_slabs + sst->ent_slabs) * MEM_SLAB_BYTES,
                     (uint64_t)(sst->spec.slabs + sst->spec.share) * MEM_SLAB_BYTES},
    };
    base_event_emit(ctx->events, &event);
}

/* The spill: sorting the area in bounded steps, then writing it as one run in bounded steps. */
cn_status sort_spill_advance(struct sort_state *sst, bool *done)
{
    struct sort_work *work = sort_work_of(sst);
    *done = false;
    if (sst->stage == SORT_ST_IDLE) {
        sst->stage = SORT_ST_SORT;
        sort_area_begin(sst);
    }
    if (sst->stage == SORT_ST_SORT) {
        bool sorted = false;
        CN_TRY(sort_area_sort_step(sst, &sorted));
        if (!sorted) return CN_OK;
        if (sst->finishing && sort_work_of(sst)->lists[sst->cur].runs == 0) {
            /* No run yet: the sorted area is the output, read from memory. */
            CN_TRY(sort_slab_take(sst, &sst->out_slab));
            sst->mem_final = true;
            sst->mem_pos = 0;
            sst->emitted = 0;
            sst->stage = SORT_ST_IDLE;
            sst->phase = SORT_PH_READY;
            *done = true;
            return CN_OK;
        }
        CN_TRY(sort_fail(sst, tmp_stream_create(sst->ctx, TMP_FORWARD, &work->out_stream)));
        if (sst->rec_slabs + sst->ent_slabs + work->dirs > SORT_BUFFERED_SLABS) tmp_stream_buffer(&work->out_stream);
        if (sst->phase == SORT_PH_OPEN && work->lists[sst->cur].runs == 0) sort_spill_event(sst);
        sst->out_open = true;
        sst->write_pos = 0;
        sst->emitted = 0;
        sst->has_last = false;
        sst->has_pend = false;
        sst->stage = SORT_ST_WRITE;
    }
    bool written = false;
    CN_TRY(sort_write_step(sst, &work->out_stream, SORT_WRITE_BATCH, &written));
    if (!written) return CN_OK;
    CN_TRY(sort_flush_pending(sst, &work->out_stream));
    CN_TRY(sort_fail(sst, tmp_stream_seal(&work->out_stream)));
    uint8_t desc[SORT_DESC_BYTES];
    tmp_stream_save(&work->out_stream, desc);
    memcpy(desc + TMP_SAVED_BYTES, &sst->emitted, 8);
    sst->out_open = false;
    CN_TRY(sort_list_push(sst, sst->cur, desc));
    sort_area_release(sst);
    sst->stage = SORT_ST_IDLE;
    *done = true;
    return CN_OK;
}

cn_status sort_spill_step(struct sorter *sst, bool *done)
{
    struct sort_state *state = (struct sort_state *)sst->state;
    CN_ASSERT(state->phase == SORT_PH_OPEN);
    *done = false;
    if (state->error != CN_OK) return state->error;
    CN_TRY(sort_cancel_check(state));
    CN_ASSERT(state->ent_n > 0 || state->stage != SORT_ST_IDLE);
    return sort_spill_advance(state, done);
}

/* Writes the next up to max sorted entries as records of the run (or the final output, in memory mode). */
cn_status sort_write_step(struct sort_state *sst, struct tmp_stream *out, uint32_t max_entries, bool *done)
{
    *done = false;
    uint32_t n = 0;
    while (sst->write_pos < sst->ent_n && n < max_entries) {
        CN_TRY(sort_cancel_check(sst));
        uint32_t off = 0;
        sort_entry(sst, sst->write_pos, &off);
        uint32_t key_len = 0, payload_len = 0;
        uint64_t seq = 0;
        const uint8_t *key = nullptr, *payload = nullptr;
        sort_view(sort_record_at(sst, off), &key_len, &payload_len, &seq, &key, &payload);
        CN_TRY(sort_push(sst, out, key, key_len, seq, (struct sort_src){.mem = payload, .len = payload_len}));
        sst->write_pos++;
        n++;
    }
    *done = sst->write_pos == sst->ent_n;
    return CN_OK;
}

cn_status sort_finish_step(struct sorter *sst, bool *ready)
{
    struct sort_state *state = (struct sort_state *)sst->state;
    *ready = false;
    if (state->error != CN_OK) return state->error;
    CN_TRY(sort_cancel_check(state));
    if (state->phase == SORT_PH_READY) {
        *ready = true;
        return CN_OK;
    }
    if (state->phase == SORT_PH_OPEN) {
        if (!state->finishing && state->spec.long_keys)
            CN_TRY(sort_fail(state, tmp_stream_seal(&sort_work_of(state)->keys)));
        state->finishing = true;
        if (state->stage != SORT_ST_IDLE || state->ent_n > 0) {
            bool done = false;
            CN_TRY(sort_spill_advance(state, &done));
            if (!done) return CN_OK;
            if (state->phase == SORT_PH_READY) {
                *ready = true;
                return CN_OK;
            }
        }
        if (state->phase == SORT_PH_OPEN) {
            CN_TRY(sort_list_flush(state, state->cur));
            state->phase = SORT_PH_MERGE;
        }
    }
    if (state->phase == SORT_PH_MERGE) return sort_merge_step(state, ready);
    return CN_OK;
}

/* A parked sorter reads its image back, to free the runs it names; without a slab, only the image's own extents go. */
static void sort_close_parked(struct sort_state *sst)
{
    struct tmp_stream image;
    if (sst->work_slab.ptr == nullptr && mem_slab_get(sst->ctx->runtime, sst->ctx->account, &sst->work_slab) != CN_OK) {
        /* No slab to read the image into: its extents go, and the runs it names stay counted as used (D11). */
        sst->work_slab = (mem_slab){nullptr};
        struct run_ctx quiet = *sst->ctx;
        quiet.error = nullptr;
        if (tmp_stream_load(&quiet, sst->park_saved, &image) == CN_OK) tmp_stream_drop(&image);
        return;
    }
    memset(sst->work_slab.ptr, 0, MEM_SLAB_BYTES);
    sst->n_inputs = 0;
    if (tmp_stream_load(sort_quiet_ctx(sst), sst->park_saved, &image) != CN_OK) return;
    struct tmp_reader reader;
    bool read = tmp_reader_open(&image, &reader) == CN_OK && sort_park_read(sst, &reader) == CN_OK;
    tmp_reader_close(&reader);
    tmp_stream_drop(&image);
    if (read) {
        sort_park_inputs_drop(sst);
    } else {
        /* A partly read image names nothing reliable: its runs stay counted as used (D11). */
        memset(sort_work_of(sst)->lists, 0, sizeof(sort_work_of(sst)->lists));
        for (uint32_t idx = 0; idx < SORT_FAN_MAX; idx++) sort_work_of(sst)->inputs[idx].parked = false;
    }
    sst->parked = false;
}

uint32_t sort_growth(const struct sorter *sst)
{
    return ((const struct sort_state *)sst->state)->growth;
}

void sort_more_release(struct sort_state *sst)
{
    struct sort_work *work = sort_work_of(sst);
    for (uint32_t i = 0; i < 2; i++) {
        if (work->more[i]) mem_slab_put(sst->ctx->runtime, sst->ctx->account, (mem_slab){work->more[i]});
        work->more[i] = nullptr;
    }
}

void sort_close(struct sorter *sst)
{
    struct sort_state *state = (struct sort_state *)sst->state;
    if (state->work_slab.ptr == nullptr && !state->parked) return;
    state->closing = true;
    if (state->parked) sort_close_parked(state);
    if (state->work_slab.ptr == nullptr) {
        memset(state, 0, sizeof(*state));
        return;
    }
    struct sort_work *work = sort_work_of(state);
    for (uint32_t idx = 0; idx < state->n_inputs; idx++) sort_input_close(state, idx);
    sort_more_release(state);
    for (uint32_t idx = 0; !work->partitioned && idx < SORT_FAN_MAX; idx++) {
        if (work->inputs[idx].parked) sort_segment_drop_runs(state, work->inputs[idx].desc);
    }
    if (state->out_open) tmp_stream_drop(&work->out_stream);
    if (state->out_slab.ptr != nullptr) mem_slab_put(state->ctx->runtime, state->ctx->account, state->out_slab);
    sort_area_release(state);
    sort_list_free(state, 0);
    sort_list_free(state, 1);
    tmp_stream_drop(&work->keys);
    mem_slab_put(state->ctx->runtime, state->ctx->account, state->work_slab);
    memset(state, 0, sizeof(*state));
}
