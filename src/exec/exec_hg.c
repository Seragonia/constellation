#include "exec_internal.h"

#include "pc.h"

enum : uint32_t {
    HG_SEG_SLOTS = MEM_SLAB_BYTES / 8, /* slots of a segment slab */
    HG_DIR_SLOTS = MEM_SLAB_BYTES / 8, /* slab pointers of a directory slab */
    HG_DIRS = 8,
    HG_VEC_MAX = HG_DIRS * HG_DIR_SLOTS,
    HG_TAIL = 64, /* the last slots of a table: an overflowing cluster ends there */
    HG_FANOUT_MAX = 16,
    HG_REF_SHIFT = 12,
    HG_REF_UNIT = 16,
    HG_READ_SLABS = 2, /* the reader and its record slab of a partition read back */
};

uint64_t exec_hg_test_mask = UINT64_MAX;
bool exec_hg_test_fixed = false;
_Atomic uint64_t exec_hg_test_spilled = 0;
_Atomic uint64_t exec_hg_test_moved = 0;

/* A vector of slabs addressed by index through a directory of up to HG_DIRS directory slabs. */
struct hg_vec {
    void *top[HG_DIRS];
    uint64_t count;
};

/* A temp stream of the operator: a writer, the rest, the park or the partition being loaded. */
struct hg_part {
    struct tmp_stream stream;
    uint64_t hash; /* a writer's first hash */
    bool seen;
    bool same;     /* every record written so far has one hash */
    bool buffered; /* the stream holds a slab */
    bool batch;
};

struct hg_elem {
    uint8_t saved[TMP_SAVED_BYTES];
    uint8_t shift;
    uint8_t same;
    uint16_t remaining;
};

struct hg_rec_in {
    uint64_t hash;
    uint64_t seq;
    const uint8_t *key;
    const uint8_t *body;
    uint32_t flags;
    uint32_t key_len;
    uint32_t body_len;
};

struct exec_hg {
    struct run_ctx *run;
    struct exec_hg_spec spec;
    mem_slab control;
    struct hg_vec segs;
    struct hg_vec recs;
    struct hg_vec spare; /* the grown table while it is built */
    uint64_t held;
    uint64_t allowed;
    uint64_t n_records;
    uint64_t next_seq;
    uint64_t spills;
    uint32_t read_count;
    uint64_t scan_at;
    uint32_t rec_used;
    uint8_t w_shift;
    uint8_t w_bits;
    uint8_t t_shift; /* the high hash bits every record of the table shares: a loaded partition's shift */
    bool finished;
    bool scanning;
    bool parked;
    bool writers_open;
    bool rest_used;
    bool reading;
    bool ahead;
    bool stack_open;
    bool grow_refused; /* until the table is emptied */
    bool built;        /* multi: the build ended */
    bool probing;      /* multi: the partition being read reached its probe records */
    bool load_same;
    uint8_t load_shift;
    void *read_slab;
    struct hg_elem piece;
    uint16_t pos;
    struct pc_stack stack;
    struct tmp_reader reader;
    struct hg_part writers[HG_FANOUT_MAX];
    struct hg_part rest;
    struct hg_part park;
    struct hg_part load;
};
static_assert(sizeof(struct exec_hg) <= MEM_SLAB_BYTES);

static uint64_t hg_slots(const struct exec_hg *hg)
{
    return hg->segs.count * HG_SEG_SLOTS;
}

static void *hg_vec_get(const struct hg_vec *vec, uint64_t i)
{
    return ((void **)vec->top[i / HG_DIR_SLOTS])[i % HG_DIR_SLOTS];
}

static uint64_t *hg_slot(const struct hg_vec *segs, uint64_t i)
{
    return (uint64_t *)hg_vec_get(segs, i / HG_SEG_SLOTS) + i % HG_SEG_SLOTS;
}

static struct exec_hg_rec *hg_rec_at(const struct exec_hg *hg, uint32_t ref)
{
    uint8_t *slab = hg_vec_get(&hg->recs, (ref >> HG_REF_SHIFT) - 1);
    return (struct exec_hg_rec *)(void *)(slab + (uint32_t)(ref & 0xFFFu) * HG_REF_UNIT);
}

/* The slabs kept for the spill path: at least two writers, more as the grant grows, and the slabs that reading back
 * takes. */
static uint64_t hg_reserve(const struct exec_hg *hg)
{
    uint64_t extra = hg->allowed / 8;
    return 2 + HG_READ_SLABS + (extra < 14 ? extra : 14);
}

/* Whether one more slab may be taken for the input; the grant grows by one when it can. */
static bool hg_room(struct exec_hg *hg)
{
    // The reserve grows with the grant, so one more slab of grant does not always give one more slab for the input.
    while (hg->held + hg_reserve(hg) >= hg->allowed) {
        if (exec_hg_test_fixed || !mem_grant_grow(hg->run->runtime, hg->run->account, 1)) return false;
        hg->allowed++;
    }
    return true;
}

/* A slab of the account; *out is nullptr when there is no room and force is false. */
static cn_status hg_take(struct exec_hg *hg, bool force, void **out)
{
    *out = nullptr;
    if (!force && !hg_room(hg)) return CN_OK;
    mem_slab slab;
    cn_status status = mem_slab_get(hg->run->runtime, hg->run->account, &slab);
    // Above the minimum, the allowance may already be used up (the grant was asked back, or a paged array holds the
    // slabs). Then either the grant grows or there is no room.
    if (status == CN_ERR_NO_GRANT && !force) {
        if (exec_hg_test_fixed || !mem_grant_grow(hg->run->runtime, hg->run->account, 1)) return CN_OK;
        status = mem_slab_get(hg->run->runtime, hg->run->account, &slab);
        if (status == CN_ERR_NO_GRANT) return CN_OK;
    }
    CN_TRY(status);
    hg->held++;
    *out = slab.ptr;
    return CN_OK;
}

static void hg_give(struct exec_hg *hg, void *ptr)
{
    mem_slab_put(hg->run->runtime, hg->run->account, (mem_slab){ptr});
    hg->held--;
}

static void hg_give_scratch(struct exec_hg *hg, void **slot)
{
    if (*slot == nullptr) return;
    hg_give(hg, *slot);
    *slot = nullptr;
}

static cn_status hg_take_scratch(struct exec_hg *hg, void **slot)
{
    if (*slot != nullptr) return CN_OK;
    return hg_take(hg, true, slot);
}

/* Appends one slab to vec, with a directory slab when the index needs one; *out is nullptr when there is no room. */
static cn_status hg_vec_push(struct exec_hg *hg, struct hg_vec *vec, bool force, void **out)
{
    *out = nullptr;
    uint64_t i = vec->count;
    if (i >= HG_VEC_MAX) return CN_OK;
    uint64_t dir = i / HG_DIR_SLOTS;
    bool new_dir = i % HG_DIR_SLOTS == 0;
    if (new_dir) {
        CN_TRY(hg_take(hg, force, &vec->top[dir]));
        if (vec->top[dir] == nullptr) return CN_OK;
    }
    void *slab = nullptr;
    cn_status status = hg_take(hg, force, &slab);
    if (status != CN_OK || slab == nullptr) {
        if (new_dir) hg_give_scratch(hg, &vec->top[dir]);
        return status;
    }
    ((void **)vec->top[dir])[i % HG_DIR_SLOTS] = slab;
    vec->count++;
    *out = slab;
    return CN_OK;
}

/* Gives back the slabs from index n on. */
static void hg_vec_truncate(struct exec_hg *hg, struct hg_vec *vec, uint64_t n)
{
    while (vec->count > n) {
        vec->count--;
        uint64_t i = vec->count;
        hg_give_scratch(hg, &((void **)vec->top[i / HG_DIR_SLOTS])[i % HG_DIR_SLOTS]);
        if (i % HG_DIR_SLOTS == 0) hg_give_scratch(hg, &vec->top[i / HG_DIR_SLOTS]);
    }
}

static uint64_t hg_home(uint64_t hash, uint64_t n_slots)
{
    return (uint64_t)(((unsigned __int128)hash * (n_slots - HG_TAIL)) >> 64);
}

/* The hash by which the table places and orders records: the bits that the partitions above have not used. Without
 * this, the records of a partition, which share their high bits, would all fall in one part of the table. */
static uint64_t hg_placed(const struct exec_hg *hg, uint64_t hash)
{
    return hg->t_shift < 64 ? hash << hg->t_shift : 0;
}

/* The record that a slot refers to, and how its hash orders against a placed hash: -1, 0 or 1. */
static int hg_cmp_hash(const struct exec_hg *hg, uint64_t slot, uint64_t hash)
{
    if ((slot >> 32) != (hash >> 32)) return (slot >> 32) < (hash >> 32) ? -1 : 1;
    uint64_t have = hg_placed(hg, hg_rec_at(hg, (uint32_t)slot)->hash);
    return have < hash ? -1 : have > hash;
}

static int hg_cmp_order(const struct exec_hg *hg, uint64_t slot, uint64_t hash, uint64_t seq)
{
    int cmp = hg_cmp_hash(hg, slot, hash);
    if (cmp != 0) return cmp;
    uint64_t have = hg_rec_at(hg, (uint32_t)slot)->seq;
    return have < seq ? -1 : have > seq;
}

/* Slots are ordered by (hash, seq). A lookup starts at the first possible sequence. */
static uint64_t hg_lower(const struct exec_hg *hg, uint64_t hash, uint64_t seq)
{
    uint64_t n = hg_slots(hg);
    uint64_t i = hg_home(hash, n);
    // Past a hole, every home is greater than the home of this hash.
    uint64_t end = i;
    for (uint64_t step = 1; end < n; step *= 2) {
        uint64_t slot = *hg_slot(&hg->segs, end);
        if (slot == 0 || hg_cmp_order(hg, slot, hash, seq) >= 0) break;
        i = end + 1;
        end = step < n - end ? end + step : n;
    }
    while (i < end) {
        uint64_t mid = i + (end - i) / 2;
        uint64_t slot = *hg_slot(&hg->segs, mid);
        if (slot == 0 || hg_cmp_order(hg, slot, hash, seq) >= 0)
            end = mid;
        else
            i = mid + 1;
    }
    return i;
}

static bool hg_slot_put(struct exec_hg *hg, uint64_t hash, uint64_t seq, uint32_t ref)
{
    uint64_t n = hg_slots(hg);
    hash = hg_placed(hg, hash);
    uint64_t i = hg_lower(hg, hash, seq);
    if (i == n) return false;
    uint64_t j = i;
    while (j < n && *hg_slot(&hg->segs, j) != 0) j++;
    if (j == n) return false;
    if (j != i) exec_hg_test_moved += j - i;
    for (; j > i; j--) *hg_slot(&hg->segs, j) = *hg_slot(&hg->segs, j - 1);
    *hg_slot(&hg->segs, i) = (hash & 0xFFFFFFFF00000000ull) | ref;
    return true;
}

static bool hg_key_eq(struct exec_hg_rec *rec, const uint8_t *key, uint32_t len)
{
    return rec->key_len == len && (len == 0 || memcmp(exec_hg_key(rec), key, len) == 0);
}

/* The record with this key in the cluster of hash, or nullptr when there is none. */
static cn_status hg_find(struct exec_hg *hg, uint64_t hash, const uint8_t *key, uint32_t len, cn_slice values,
                         struct exec_hg_rec **out)
{
    *out = nullptr;
    uint64_t n = hg_slots(hg);
    if (n == 0) return CN_OK;
    hash = hg_placed(hg, hash);
    // A partition arrives in sorted stretches, so even a sparse table can have a long cluster in that range.
    uint64_t i = hg->t_shift || hg->grow_refused ? hg_lower(hg, hash, 0) : hg_home(hash, n);
    while (i < n && *hg_slot(&hg->segs, i) != 0 && hg_cmp_hash(hg, *hg_slot(&hg->segs, i), hash) < 0) i++;
    while (i < n && *hg_slot(&hg->segs, i) != 0 && hg_cmp_hash(hg, *hg_slot(&hg->segs, i), hash) == 0) {
        struct exec_hg_rec *rec = hg_rec_at(hg, (uint32_t)*hg_slot(&hg->segs, i));
        if (hg_key_eq(rec, key, len)) {
            bool same = true;
            if (len > EXEC_KEY_WINDOW && hg->spec.equal) CN_TRY(hg->spec.equal(hg->spec.ctx, rec, values, &same));
            if (same) {
                *out = rec;
                break;
            }
        }
        i++;
    }
    return CN_OK;
}

/* Doubles the table: the new segments are taken first, then the old slots move over in order, each to the first free
 * place at or after its home. grown is false when there is no room for a segment. */
static cn_status hg_grow(struct exec_hg *hg, bool *grown)
{
    *grown = false;
    uint64_t old_count = hg->segs.count;
    if (old_count * 2 > HG_VEC_MAX) return CN_OK;
    for (uint64_t k = 0; k < 2 * old_count; k++) {
        void *slab = nullptr;
        CN_TRY(hg_vec_push(hg, &hg->spare, false, &slab));
        if (slab == nullptr) {
            hg_vec_truncate(hg, &hg->spare, 0);
            hg->grow_refused = true;
            return CN_OK;
        }
    }
    for (uint64_t k = 0; k < 2 * old_count; k++) memset(hg_vec_get(&hg->spare, k), 0, MEM_SLAB_BYTES);
    uint64_t n_new = 2 * old_count * HG_SEG_SLOTS;
    uint64_t next = 0;
    for (uint64_t i = 0; i < old_count * HG_SEG_SLOTS; i++) {
        uint64_t slot = *hg_slot(&hg->segs, i);
        if (slot == 0) continue;
        uint64_t pos = hg_home(hg_placed(hg, hg_rec_at(hg, (uint32_t)slot)->hash), n_new);
        if (pos < next) pos = next;
        if (pos >= n_new) return CN_ERR_INTERNAL;
        *hg_slot(&hg->spare, pos) = slot;
        next = pos + 1;
    }
    hg_vec_truncate(hg, &hg->segs, 0);
    hg->segs = hg->spare;
    hg->spare = (struct hg_vec){0};
    *grown = true;
    return CN_OK;
}

/* Inserts a new record's slot: past 3/4 load, table grows first, and when full grows again. More than HG_TAIL records
 * of one hash at the top of the range have no room in a table of any size: they are partitioned. */
static cn_status hg_place(struct exec_hg *hg, uint64_t hash, uint64_t seq, uint32_t ref, bool *placed)
{
    bool grown = false;
    uint64_t n = hg_slots(hg);
    // After a refused growth, the table does not ask again for every record: it fills up, and then its records are
    // partitioned.
    if (hg->n_records * 4 > (n - HG_TAIL) * 3 && !hg->grow_refused) CN_TRY(hg_grow(hg, &grown));
    *placed = hg_slot_put(hg, hash, seq, ref);
    if (*placed) return CN_OK;
    if (!grown) CN_TRY(hg_grow(hg, &grown));
    if (grown) *placed = hg_slot_put(hg, hash, seq, ref);
    return CN_OK;
}

/* Takes size bytes for a record in the current record slab, or in a new slab when that one has no room; rec is nullptr
 * when no slab can be taken. */
static cn_status hg_rec_alloc(struct exec_hg *hg, uint32_t size, bool force, struct exec_hg_rec **rec, uint32_t *ref)
{
    *rec = nullptr;
    if (hg->recs.count == 0 || hg->rec_used + size > MEM_SLAB_BYTES) {
        void *slab = nullptr;
        CN_TRY(hg_vec_push(hg, &hg->recs, force, &slab));
        if (slab == nullptr) return CN_OK;
        hg->rec_used = 0;
    }
    *ref = (uint32_t)(hg->recs.count << HG_REF_SHIFT) | hg->rec_used / HG_REF_UNIT;
    uint8_t *slab = hg_vec_get(&hg->recs, hg->recs.count - 1);
    *rec = (struct exec_hg_rec *)(void *)(slab + hg->rec_used);
    hg->rec_used += size;
    return CN_OK;
}

/* Adds a new record with its slot; *out is nullptr when there is no room for the record or its slot. The table is then
 * as it was, apart from the record bytes, which the next flush gives back. */
static cn_status hg_put(struct exec_hg *hg, const struct hg_rec_in *in, bool force, struct exec_hg_rec **out)
{
    *out = nullptr;
    if (in->key_len > EXEC_HG_RECORD_MAX || in->body_len > EXEC_HG_RECORD_MAX) return CN_ERR_INTERNAL;
    uint32_t size = exec_hg_record_bytes(in->key_len, in->body_len);
    if (size > EXEC_HG_RECORD_MAX) return CN_ERR_INTERNAL;
    struct exec_hg_rec *rec = nullptr;
    uint32_t ref = 0;
    CN_TRY(hg_rec_alloc(hg, size, force, &rec, &ref));
    if (rec == nullptr) return CN_OK;
    memset(rec, 0, size);
    rec->hash = in->hash;
    rec->seq = in->seq;
    rec->key_len = in->key_len;
    rec->body_len = in->body_len;
    rec->flags = in->flags;
    if (in->key_len > 0) memcpy(exec_hg_key(rec), in->key, in->key_len);
    if (in->body_len > 0 && in->body != nullptr) memcpy(exec_hg_body(rec), in->body, in->body_len);
    bool placed = false;
    CN_TRY(hg_place(hg, in->hash, in->seq, ref, &placed));
    if (!placed) return CN_OK;
    hg->n_records++;
    *out = rec;
    return CN_OK;
}

static struct hg_rec_in hg_rec_in_of(struct exec_hg_rec *rec)
{
    return (struct hg_rec_in){.hash = rec->hash,
                              .seq = rec->seq,
                              .key = exec_hg_key(rec),
                              .body = exec_hg_body(rec),
                              .flags = rec->flags,
                              .key_len = rec->key_len,
                              .body_len = rec->body_len};
}

static void drop_saved(struct exec_hg *hg, const uint8_t saved[TMP_SAVED_BYTES])
{
    struct tmp_stream stream;
    if (tmp_stream_load(hg->run, saved, &stream) == CN_OK) tmp_stream_drop(&stream);
}

static cn_status hg_stack_push(struct exec_hg *hg, const struct hg_elem *elem)
{
    cn_status status = exec_no_retry(pc_stack_push(&hg->stack, elem));
    if (status != CN_OK) drop_saved(hg, elem->saved);
    return status;
}

static cn_status hg_part_append(struct exec_hg *hg, struct hg_part *part, const uint8_t *bytes, uint32_t n)
{
    CN_TRY(exec_no_retry(tmp_stream_append(&part->stream, (cn_slice){bytes, n})));
    if (!part->buffered) {
        part->buffered = true;
        hg->held++;
    }
    return CN_OK;
}

static cn_status hg_part_seal(struct exec_hg *hg, struct hg_part *part)
{
    CN_TRY(exec_no_retry(tmp_stream_seal(&part->stream)));
    if (part->batch) {
        hg->held -= TMP_DEPTH;
        part->batch = false;
    }
    if (part->buffered) {
        part->buffered = false;
        hg->held--;
    }
    return CN_OK;
}

static void hg_part_drop(struct exec_hg *hg, struct hg_part *part)
{
    tmp_stream_drop(&part->stream);
    if (part->batch) hg->held -= TMP_DEPTH;
    if (part->buffered) hg->held--;
    *part = (struct hg_part){0};
}

/* Saves a sealed part as a pending partition and pushes it; the part is zeroed. */
static cn_status hg_part_push(struct exec_hg *hg, struct hg_part *part, uint8_t shift, uint8_t same)
{
    struct hg_elem elem = {.shift = shift, .same = same};
    // A small partition shares the pages of the stack instead of writing a mostly empty extent.
    if (!hg->spec.multi && part->stream.length <= TMP_PAYLOAD_BYTES) {
        uint32_t length = (uint32_t)part->stream.length;
        for (uint32_t end = length; end;) {
            uint32_t start = (end - 1) / TMP_SAVED_BYTES * TMP_SAVED_BYTES;
            uint32_t got;
            CN_TRY(exec_no_retry(tmp_stream_read_at(&part->stream, start, elem.saved, end - start, &got)));
            if (got != end - start) return CN_ERR_INTERNAL;
            elem.remaining = (uint16_t)(length - start);
            CN_TRY(exec_no_retry(pc_stack_push(&hg->stack, &elem)));
            end = start;
        }
        hg_part_drop(hg, part);
        return CN_OK;
    }
    CN_TRY(hg_part_seal(hg, part));
    tmp_stream_save(&part->stream, elem.saved);
    *part = (struct hg_part){0};
    return hg_stack_push(hg, &elem);
}

static uint32_t hg_fanout_bits(const struct exec_hg *hg, uint8_t shift)
{
    uint64_t room = hg_reserve(hg) - HG_READ_SLABS;
    uint32_t bits = 1;
    while (bits < 4 && (2ull << bits) <= room) bits++;
    uint32_t left = 64u - shift;
    return bits < left ? bits : left;
}

static uint32_t hg_part_index(uint64_t hash, uint8_t shift, uint32_t bits)
{
    return (uint32_t)((hash << shift) >> (64u - bits));
}

static cn_status hg_writers_open(struct exec_hg *hg, uint8_t shift)
{
    uint32_t bits = hg_fanout_bits(hg, shift);
    uint32_t n = 1u << bits;
    if (!hg->stack_open) {
        CN_TRY(pc_stack_open(&hg->stack, hg->run, (uint32_t)sizeof(struct hg_elem)));
        hg->stack_open = true;
    }
    for (uint32_t k = 0; k < n; k++) {
        CN_TRY(tmp_stream_create(hg->run, TMP_FORWARD, &hg->writers[k].stream));
        hg->writers[k].same = true;
    }
    hg->writers_open = true;
    hg->w_shift = shift;
    hg->w_bits = (uint8_t)bits;
    hg->spills += n;
    exec_hg_test_spilled += n;
    return CN_OK;
}

/* The first record slab stays. At the smallest grant the room rule would not give it back, and a table without one
 * would take the records of a pass one at a time. */
static void hg_clear_records(struct exec_hg *hg)
{
    hg_vec_truncate(hg, &hg->recs, hg->recs.count < 1 ? hg->recs.count : 1);
    hg->rec_used = 0;
    hg->n_records = 0;
}

/* Empties the table; its first segment stays, zeroed. */
static cn_status hg_clear(struct exec_hg *hg)
{
    hg_clear_records(hg);
    if (hg->segs.count == 0) {
        void *slab = nullptr;
        CN_TRY(hg_vec_push(hg, &hg->segs, true, &slab));
        if (slab == nullptr) return CN_ERR_INTERNAL;
    }
    hg_vec_truncate(hg, &hg->segs, 1);
    memset(hg_vec_get(&hg->segs, 0), 0, MEM_SLAB_BYTES);
    hg->grow_refused = false;
    return CN_OK;
}

/* Short aggregate records are mostly zero bytes, even after the accumulator is trimmed. One mask per eight bytes keeps
 * their cost small through repeated splits. The key determines the hash. */
static uint8_t *hg_pack(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    while (n) {
        uint8_t *mask = dst++;
        *mask = 0;
        for (uint32_t i = 0; i < 8 && n; i++, n--, src++) {
            *dst = *src;
            *mask |= (uint8_t)((*src != 0) << i);
            dst += *src != 0;
        }
    }
    return dst;
}

static cn_status hg_writer_add(struct exec_hg *hg, struct hg_part *part, struct exec_hg_rec *rec)
{
    if (!part->seen) {
        if (!part->buffered && hg->held + hg_reserve(hg) + TMP_DEPTH <= hg->allowed) {
            tmp_stream_buffer(&part->stream);
            if (part->stream.writer) {
                part->batch = true;
                hg->held += TMP_DEPTH;
            }
        }
        part->seen = true;
        part->hash = rec->hash;
    } else if (part->hash != rec->hash) {
        part->same = false;
    }
    // Integer sums leave the floating accumulator and the decimal buffer empty.
    static const uint8_t zeros[16] = {0};
    uint32_t size = exec_hg_record_bytes(rec->key_len, rec->body_len);
    uint32_t end = exec_hg_record_bytes(rec->key_len, hg->spec.state_bytes);
    uint32_t kept = hg->spec.state_bytes;
    const uint8_t *bytes = (const uint8_t *)rec;
    while (kept >= 16 && !memcmp(exec_hg_body(rec) + kept - 16, zeros, 16)) kept -= 16;
    rec->omitted = hg->spec.state_bytes - kept;
    const uint32_t values = rec->body_len - hg->spec.state_bytes;
    if (!hg->spec.multi && !rec->flags && rec->key_len + kept + values <= 192 &&
        rec->hash == (exec_hg_hash(exec_hg_key(rec), rec->key_len) & exec_hg_test_mask)) {
        uint8_t packed[256];
        base_wcursor cur = {packed + 4, packed + sizeof packed};
        CN_ASSERT(base_wr_leb128(&cur, rec->seq));
        uint8_t *p = hg_pack(cur.p, exec_hg_key(rec), rec->key_len);
        p = hg_pack(p, exec_hg_body(rec), kept);
        p = hg_pack(p, exec_hg_body(rec) + hg->spec.state_bytes, values);
        packed[0] = (uint8_t)rec->key_len;
        packed[1] = (uint8_t)values;
        packed[2] = (uint8_t)kept;
        packed[3] = (uint8_t)(p - packed - 4);
        return hg_part_append(hg, part, packed, (uint32_t)(p - packed));
    }
    if (!rec->omitted) return hg_part_append(hg, part, bytes, size);
    CN_TRY(hg_part_append(hg, part, bytes, end - rec->omitted));
    return hg_part_append(hg, part, bytes + end, size - end);
}

/* Every record of the table goes to the writer of its partition, in table order, and the table is then emptied. */
static cn_status hg_flush(struct exec_hg *hg)
{
    uint64_t n = hg_slots(hg);
    for (uint64_t i = 0; i < n; i++) {
        // Recycles the consumed segments for later partition writers. hg_clear keeps the first segment.
        if (i >= 2 * HG_SEG_SLOTS && i % HG_SEG_SLOTS == 0) {
            uint64_t seg = i / HG_SEG_SLOTS - 1;
            hg_give_scratch(hg, &((void **)hg->segs.top[seg / HG_DIR_SLOTS])[seg % HG_DIR_SLOTS]);
        }
        uint64_t slot = *hg_slot(&hg->segs, i);
        if (slot == 0) continue;
        struct exec_hg_rec *rec = hg_rec_at(hg, (uint32_t)slot);
        uint32_t index = hg_part_index(rec->hash, hg->w_shift, hg->w_bits);
        CN_TRY(hg_writer_add(hg, &hg->writers[index], rec));
    }
    return hg_clear(hg);
}

/* Seals all writers, discards empty ones, and pushes the others (highest index first, so that the lowest is popped
 * first). */
static cn_status hg_writers_end(struct exec_hg *hg)
{
    for (uint32_t k = 1u << hg->w_bits; k-- > 0;) {
        struct hg_part *part = &hg->writers[k];
        if (part->stream.length == 0)
            hg_part_drop(hg, part);
        else
            CN_TRY(hg_part_push(hg, part, (uint8_t)(hg->w_shift + hg->w_bits), (uint8_t)part->same));
    }
    hg->writers_open = false;
    return CN_OK;
}

/* Makes room in the table: opens writers at shift when none is open, then partitions the table's records. */
static cn_status hg_spill(struct exec_hg *hg, uint8_t shift)
{
    if (!hg->writers_open) CN_TRY(hg_writers_open(hg, shift));
    return hg_flush(hg);
}

static cn_status hg_rest_add(struct exec_hg *hg, const struct exec_hg_rec *rec)
{
    if (!hg->rest_used) {
        CN_TRY(tmp_stream_create(hg->run, TMP_FORWARD, &hg->rest.stream));
        hg->rest_used = true;
    }
    return hg_part_append(hg, &hg->rest, (const uint8_t *)rec, exec_hg_record_bytes(rec->key_len, rec->body_len));
}

/* Handles a record of a partition whose key the table does not hold: it is placed if there is room; otherwise the
 * partition splits, or the record waits in the rest. A partition with a single hash is not split further, and the table
 * always takes at least one record per pass. */
static cn_status hg_load_put(struct exec_hg *hg, struct exec_hg_rec *rec, uint8_t shift, bool same)
{
    struct hg_rec_in in = hg_rec_in_of(rec);
    struct exec_hg_rec *out = nullptr;
    CN_TRY(hg_put(hg, &in, false, &out));
    if (out != nullptr) return CN_OK;
    if (!same && shift < 64)
        CN_TRY(hg_spill(hg, shift));
    else if (hg->n_records > 0)
        return hg_rest_add(hg, rec);
    CN_TRY(hg_put(hg, &in, true, &out));
    return out != nullptr ? CN_OK : CN_ERR_INTERNAL;
}

/* A record read from a partition: it is merged into the table's record of the same key, or placed when there is
 * none. */
static cn_status hg_pass_record(struct exec_hg *hg, struct exec_hg_rec *rec, uint8_t shift, bool same)
{
    if (hg->spec.multi) return hg_load_put(hg, rec, shift, same);
    struct exec_hg_rec *found;
    uint32_t off = hg->spec.state_bytes;
    if (off > rec->body_len) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(hg_find(hg, rec->hash, exec_hg_key(rec), rec->key_len,
                   (cn_slice){exec_hg_body(rec) + off, rec->body_len - off}, &found));
    if (found != nullptr) {
        CN_ASSERT(found->seq <= rec->seq);
        return hg->spec.merge(hg->spec.ctx, found, rec);
    }
    return hg_load_put(hg, rec, shift, same);
}

static cn_status hg_corrupt(struct exec_hg *hg)
{
    return base_error_set(hg->run->error, CN_ERR_CORRUPT_TEMP, 0, "hash group record size");
}

static cn_status hg_read_exact(struct exec_hg *hg, uint8_t *dst, uint32_t n)
{
    if (hg->piece.remaining) {
        if (hg->pos == hg->piece.remaining) return CN_EOF;
        if (n > (uint32_t)(hg->piece.remaining - hg->pos)) return hg_corrupt(hg);
        while (n) {
            if (hg->pos == TMP_SAVED_BYTES) {
                uint32_t left = hg->piece.remaining - hg->pos;
                CN_TRY(exec_no_retry(pc_stack_pop(&hg->stack, &hg->piece)));
                if (hg->piece.remaining != left) return hg_corrupt(hg);
                hg->pos = 0;
            }
            uint32_t take = TMP_SAVED_BYTES - hg->pos;
            if (take > n) take = n;
            memcpy(dst, hg->piece.saved + hg->pos, take);
            hg->pos += (uint16_t)take;
            dst += take;
            n -= take;
        }
        return CN_OK;
    }
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        cn_status status = tmp_stream_read(&hg->reader, dst + done, n - done, &got);
        if (status == CN_EOF)
            return done == 0 ? CN_EOF : base_error_set(hg->run->error, CN_ERR_CORRUPT_TEMP, 0, "hash group record cut");
        CN_TRY(exec_no_retry(status));
        done += got;
    }
    return CN_OK;
}

static bool hg_unpack(base_cursor *cur, uint8_t *dst, uint32_t n)
{
    while (n) {
        uint8_t mask;
        if (!base_rd_u8(cur, &mask)) return false;
        for (uint32_t i = 0; i < 8 && n; i++, n--, dst++) {
            if (!(mask & (1u << i)))
                *dst = 0;
            else if (!base_rd_u8(cur, dst))
                return false;
        }
    }
    return true;
}

/* Reads the next record of the open reader into the read slab; *rec is nullptr at the end of the stream. */
static cn_status hg_read_one(struct exec_hg *hg, struct exec_hg_rec **rec)
{
    if ((hg->read_count++ & 4095u) == 0 && hg->run->cancel && atomic_load(hg->run->cancel))
        return base_error_set(hg->run->error, CN_ERR_CANCELLED, 0, "statement cancelled");
    uint8_t *slab = hg->read_slab;
    *rec = nullptr;
    cn_status status = hg_read_exact(hg, slab, 4);
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    struct exec_hg_rec *head = (struct exec_hg_rec *)(void *)slab;
    if (slab[3]) {
        uint8_t packed[256];
        const uint32_t len = slab[3], kept = slab[2], values = slab[1], key_len = slab[0];
        const uint32_t states = hg->spec.state_bytes;
        if (hg->spec.multi || kept > states || exec_hg_record_bytes(key_len, states + values) > EXEC_HG_RECORD_MAX)
            return hg_corrupt(hg);
        status = hg_read_exact(hg, packed, len);
        if (status == CN_EOF) return hg_corrupt(hg);
        CN_TRY(status);
        *head = (struct exec_hg_rec){.key_len = key_len, .body_len = states + values};
        base_cursor cur = {packed, packed + len};
        uint8_t *body = exec_hg_body(head);
        if (!base_rd_leb128(&cur, &head->seq) || !hg_unpack(&cur, exec_hg_key(head), key_len) ||
            !hg_unpack(&cur, body, kept) || !hg_unpack(&cur, body + states, values) || cur.p != cur.end)
            return hg_corrupt(hg);
        memset(body + kept, 0, states - kept);
        head->hash = exec_hg_hash(exec_hg_key(head), key_len) & exec_hg_test_mask;
        *rec = head;
        return CN_OK;
    }
    status = hg_read_exact(hg, slab + 4, EXEC_HG_REC_BYTES - 4);
    if (status == CN_EOF) return hg_corrupt(hg);
    CN_TRY(status);
    if (head->key_len > EXEC_HG_RECORD_MAX || head->body_len > EXEC_HG_RECORD_MAX) return hg_corrupt(hg);
    uint32_t size = exec_hg_record_bytes(head->key_len, head->body_len);
    if (size > EXEC_HG_RECORD_MAX || hg->spec.state_bytes > head->body_len || head->omitted > hg->spec.state_bytes)
        return hg_corrupt(hg);
    status = hg_read_exact(hg, slab + EXEC_HG_REC_BYTES, size - EXEC_HG_REC_BYTES - head->omitted);
    if (status == CN_EOF) return hg_corrupt(hg);
    CN_TRY(status);
    if (head->omitted) {
        uint32_t end = exec_hg_record_bytes(head->key_len, hg->spec.state_bytes);
        memmove(slab + end, slab + end - head->omitted, size - end);
        memset(slab + end - head->omitted, 0, head->omitted);
        head->omitted = 0;
    }
    *rec = head;
    return CN_OK;
}

static cn_status hg_read_loop(struct exec_hg *hg, uint8_t shift, bool same)
{
    for (;;) {
        struct exec_hg_rec *rec = nullptr;
        CN_TRY(hg_read_one(hg, &rec));
        if (rec == nullptr) return CN_OK;
        CN_TRY(hg_pass_record(hg, rec, shift, same));
    }
}

static cn_status hg_reader_open(struct exec_hg *hg, struct tmp_stream *stream)
{
    CN_TRY(tmp_reader_open(stream, &hg->reader));
    if (hg->allowed >= 64 * TMP_DEPTH && hg->held + hg_reserve(hg) + TMP_DEPTH <= hg->allowed) {
        tmp_reader_buffer(&hg->reader, TMP_DEPTH);
        if (hg->reader.ahead) {
            hg->ahead = true;
            hg->held += TMP_DEPTH;
        }
    }
    hg->reading = true;
    hg->held++;
    return hg_take_scratch(hg, &hg->read_slab);
}

static void hg_reader_close(struct exec_hg *hg)
{
    if (hg->reading) {
        if (hg->ahead) hg->held -= TMP_DEPTH;
        hg->ahead = false;
        tmp_reader_close(&hg->reader);
        hg->reading = false;
        hg->held--;
    }
    hg_give_scratch(hg, &hg->read_slab);
}

/* Runs once a partition's records are in: the partitions of a writer are pushed, or the rest if no writer is open, and
 * the table is then scanned from its first slot. */
static cn_status hg_pass_end(struct exec_hg *hg, uint8_t shift)
{
    if (hg->writers_open) {
        CN_TRY(hg_flush(hg));
        return hg_writers_end(hg);
    }
    if (hg->rest_used) {
        CN_TRY(hg_part_push(hg, &hg->rest, shift, 1));
        hg->rest_used = false;
    }
    hg->scanning = true;
    hg->scan_at = 0;
    return CN_OK;
}

static cn_status hg_load(struct exec_hg *hg, const struct hg_elem *elem)
{
    cn_status status;
    if (elem->remaining) {
        hg->piece = *elem;
        hg->pos = 0;
        status = hg_take_scratch(hg, &hg->read_slab);
    } else {
        CN_TRY(tmp_stream_load(hg->run, elem->saved, &hg->load.stream));
        status = hg_reader_open(hg, &hg->load.stream);
    }
    if (status == CN_OK) status = hg_read_loop(hg, elem->shift, elem->same);
    hg->piece.remaining = 0;
    hg_reader_close(hg);
    hg_part_drop(hg, &hg->load);
    CN_TRY(status);
    return hg_pass_end(hg, elem->shift);
}

/* Empties the table and loads the next pending partition; returns CN_EOF when none is left. */
static cn_status hg_next_part(struct exec_hg *hg)
{
    CN_TRY(hg_clear(hg));
    if (!hg->stack_open) return CN_EOF;
    struct hg_elem elem = {0};
    CN_TRY(pc_stack_pop(&hg->stack, &elem));
    hg->t_shift = elem.shift;
    return hg_load(hg, &elem);
}

static bool hg_scan_next(struct exec_hg *hg, struct exec_hg_rec **rec)
{
    uint64_t n = hg_slots(hg);
    while (hg->scan_at < n) {
        uint64_t slot = *hg_slot(&hg->segs, hg->scan_at++);
        if (slot != 0) {
            *rec = hg_rec_at(hg, (uint32_t)slot);
            return true;
        }
    }
    hg->scanning = false;
    return false;
}

/* The next record of the park stream, which is closed and dropped at its end. */
static cn_status hg_next_park(struct exec_hg *hg, struct exec_hg_rec **rec)
{
    if (!hg->reading) CN_TRY(hg_reader_open(hg, &hg->park.stream));
    CN_TRY(hg_read_one(hg, rec));
    if (*rec != nullptr) return CN_OK;
    hg_reader_close(hg);
    hg_part_drop(hg, &hg->park);
    hg->parked = false;
    return CN_OK;
}

cn_status exec_hg_open(struct exec_hg **out, struct run_ctx *run, const struct exec_hg_spec *spec)
{
    *out = nullptr;
    if (spec->min_slabs < EXEC_HG_MIN_SLABS || (spec->merge == nullptr) != spec->multi) return CN_ERR_INTERNAL;
    mem_slab control;
    CN_TRY(mem_slab_get(run->runtime, run->account, &control));
    struct exec_hg *hg = control.ptr;
    memset(hg, 0, sizeof *hg);
    hg->control = control;
    hg->run = run;
    hg->spec = *spec;
    hg->held = 1;
    hg->allowed = (uint64_t)spec->min_slabs + spec->extra_slabs;
    cn_status status = hg_clear(hg);
    if (status != CN_OK) {
        exec_hg_close(hg);
        return status;
    }
    *out = hg;
    return CN_OK;
}

cn_status exec_hg_find(struct exec_hg *hg, uint64_t hash, const uint8_t *key, uint32_t key_len, cn_slice values,
                       struct exec_hg_rec **rec)
{
    CN_ASSERT(!hg->finished);
    return hg_find(hg, hash & exec_hg_test_mask, key, key_len, values, rec);
}

cn_status exec_hg_insert(struct exec_hg *hg, uint64_t hash, const uint8_t *key, uint32_t key_len, uint32_t body_len,
                         struct exec_hg_rec **rec)
{
    CN_ASSERT(!hg->finished);
    struct hg_rec_in in = {
        .hash = hash & exec_hg_test_mask, .seq = hg->next_seq, .key = key, .key_len = key_len, .body_len = body_len};
    CN_TRY(hg_put(hg, &in, false, rec));
    if (*rec == nullptr) {
        CN_TRY(hg_spill(hg, 0));
        CN_TRY(hg_put(hg, &in, true, rec));
        if (*rec == nullptr) return CN_ERR_INTERNAL;
    }
    hg->next_seq++;
    return CN_OK;
}

cn_status exec_hg_finish(struct exec_hg *hg)
{
    CN_ASSERT(!hg->finished);
    hg->finished = true;
    if (hg->writers_open) {
        CN_TRY(hg_flush(hg));
        return hg_writers_end(hg);
    }
    hg->scanning = true;
    hg->scan_at = 0;
    return CN_OK;
}

cn_status exec_hg_next(struct exec_hg *hg, struct exec_hg_rec **rec)
{
    CN_ASSERT(hg->finished && !hg->spec.multi);
    *rec = nullptr;
    for (;;) {
        if (hg->parked)
            CN_TRY(hg_next_park(hg, rec));
        else if (hg->scanning && hg_scan_next(hg, rec))
            return CN_OK;
        else if (!hg->scanning)
            CN_TRY(hg_next_part(hg));
        if (*rec != nullptr) return CN_OK;
    }
}

cn_status exec_hg_park(struct exec_hg *hg)
{
    if (!hg->finished || !hg->scanning) return CN_OK;
    CN_TRY(tmp_stream_create(hg->run, TMP_FORWARD, &hg->park.stream));
    uint64_t n = hg_slots(hg);
    for (uint64_t i = hg->scan_at; i < n; i++) {
        uint64_t slot = *hg_slot(&hg->segs, i);
        if (slot == 0) continue;
        struct exec_hg_rec *rec = hg_rec_at(hg, (uint32_t)slot);
        CN_TRY(hg_part_append(hg, &hg->park, (const uint8_t *)rec, exec_hg_record_bytes(rec->key_len, rec->body_len)));
    }
    CN_TRY(hg_part_seal(hg, &hg->park));
    hg->scanning = false;
    hg->parked = true;
    hg_clear_records(hg);
    hg_vec_truncate(hg, &hg->recs, 0);
    hg_vec_truncate(hg, &hg->segs, 0);
    return CN_OK;
}

void exec_hg_close(struct exec_hg *hg)
{
    if (hg == nullptr) return;
    mem_slab control = hg->control;
    hg_reader_close(hg);
    for (uint32_t k = 0; k < HG_FANOUT_MAX; k++) hg_part_drop(hg, &hg->writers[k]);
    hg_part_drop(hg, &hg->rest);
    hg_part_drop(hg, &hg->park);
    hg_part_drop(hg, &hg->load);
    if (hg->stack_open) {
        struct hg_elem elem;
        while (pc_stack_pop(&hg->stack, &elem) == CN_OK)
            if (!elem.remaining) drop_saved(hg, elem.saved);
        pc_stack_close(&hg->stack);
    }
    hg_vec_truncate(hg, &hg->spare, 0);
    hg_vec_truncate(hg, &hg->recs, 0);
    hg_vec_truncate(hg, &hg->segs, 0);
    mem_slab_put(hg->run->runtime, hg->run->account, control);
}

uint64_t exec_hg_spills(const struct exec_hg *hg)
{
    return hg->spills;
}

cn_status exec_hg_built(struct exec_hg *hg, bool *spilled)
{
    CN_ASSERT(hg->spec.multi && !hg->built && !hg->finished);
    hg->built = true;
    *spilled = hg->writers_open;
    // Every build record is in its partition before the first probe record follows it there.
    return hg->writers_open ? hg_flush(hg) : CN_OK;
}

cn_status exec_hg_match(struct exec_hg *hg, uint64_t hash, uint64_t *at, struct exec_hg_rec **rec)
{
    CN_ASSERT(hg->spec.multi);
    *rec = nullptr;
    const uint64_t n = hg_slots(hg);
    const uint64_t placed = hg_placed(hg, hash & exec_hg_test_mask);
    uint64_t i = *at + 1;
    if (*at == EXEC_HG_FIRST) {
        i = hg_home(placed, n);
        while (i < n && *hg_slot(&hg->segs, i) != 0 && hg_cmp_hash(hg, *hg_slot(&hg->segs, i), placed) < 0) i++;
    }
    if (i < n && *hg_slot(&hg->segs, i) != 0 && hg_cmp_hash(hg, *hg_slot(&hg->segs, i), placed) == 0) {
        *at = i;
        *rec = hg_rec_at(hg, (uint32_t)*hg_slot(&hg->segs, i));
    }
    return CN_OK;
}

uint64_t exec_hg_slots(const struct exec_hg *hg)
{
    CN_ASSERT(hg->spec.multi && hg->built);
    return hg_slots(hg);
}

uint64_t exec_hg_run(const struct exec_hg *hg, uint64_t slot)
{
    const uint64_t n = hg_slots(hg);
    const uint64_t placed = hg_placed(hg, hg_rec_at(hg, (uint32_t)*hg_slot(&hg->segs, slot))->hash);
    uint64_t end = slot + 1;
    while (end < n && *hg_slot(&hg->segs, end) != 0 && hg_cmp_hash(hg, *hg_slot(&hg->segs, end), placed) == 0) end++;
    return end - slot;
}

struct exec_hg_rec *exec_hg_slot(struct exec_hg *hg, uint64_t slot)
{
    const uint64_t held = *hg_slot(&hg->segs, slot);
    return held == 0 ? nullptr : hg_rec_at(hg, (uint32_t)held);
}

cn_status exec_hg_defer(struct exec_hg *hg, uint64_t hash, const uint8_t *body, uint32_t body_len)
{
    static const uint8_t zeros[16] = {0};
    CN_ASSERT(hg->spec.multi && hg->built && hg->writers_open && !hg->finished);
    if (body_len > EXEC_HG_RECORD_MAX || exec_hg_record_bytes(0, body_len) > EXEC_HG_RECORD_MAX) return CN_ERR_INTERNAL;
    const struct exec_hg_rec head = {
        .hash = hash & exec_hg_test_mask, .seq = hg->next_seq++, .body_len = body_len, .flags = EXEC_HG_PROBE};
    struct hg_part *part = &hg->writers[hg_part_index(head.hash, hg->w_shift, hg->w_bits)];
    if (!part->seen) {
        part->seen = true;
        part->hash = head.hash;
    } else if (part->hash != head.hash) {
        part->same = false;
    }
    CN_TRY(hg_part_append(hg, part, (const uint8_t *)&head, EXEC_HG_REC_BYTES));
    CN_TRY(hg_part_append(hg, part, body, body_len));
    return hg_part_append(hg, part, zeros, (16u - (body_len & 15u)) & 15u);
}

/* The partition being read is done: its stream is dropped, and what it left goes on the stack. */
static cn_status hg_probe_pass_end(struct exec_hg *hg)
{
    hg_reader_close(hg);
    hg_part_drop(hg, &hg->load);
    if (hg->writers_open) {
        CN_TRY(hg_flush(hg));
        return hg_writers_end(hg);
    }
    if (hg->rest_used) {
        CN_TRY(hg_part_push(hg, &hg->rest, hg->load_shift, 1));
        hg->rest_used = false;
    }
    return CN_OK;
}

cn_status exec_hg_next_probe(struct exec_hg *hg, struct exec_hg_rec **rec)
{
    CN_ASSERT(hg->spec.multi && hg->finished);
    *rec = nullptr;
    for (;;) {
        if (!hg->reading) {
            struct hg_elem elem = {0};
            CN_TRY(hg_clear(hg));
            if (!hg->stack_open) return CN_EOF;
            CN_TRY(pc_stack_pop(&hg->stack, &elem));
            hg->t_shift = hg->load_shift = elem.shift;
            hg->load_same = elem.same != 0;
            hg->probing = false;
            CN_TRY(tmp_stream_load(hg->run, elem.saved, &hg->load.stream));
            CN_TRY(hg_reader_open(hg, &hg->load.stream));
        }
        struct exec_hg_rec *next = nullptr;
        CN_TRY(hg_read_one(hg, &next));
        if (next == nullptr) {
            CN_TRY(hg_probe_pass_end(hg));
            continue;
        }
        if (!(next->flags & EXEC_HG_PROBE)) {
            if (hg->probing) return hg_corrupt(hg);
            CN_TRY(hg_load_put(hg, next, hg->load_shift, hg->load_same));
            continue;
        }
        if (!hg->probing) {
            hg->probing = true;
            if (hg->writers_open) CN_TRY(hg_flush(hg));
        }
        if (hg->writers_open) {
            CN_TRY(hg_writer_add(hg, &hg->writers[hg_part_index(next->hash, hg->w_shift, hg->w_bits)], next));
            continue;
        }
        // If there's no build record in this pass nothing of the partition will match.
        if (hg->n_records == 0) {
            CN_TRY(hg_probe_pass_end(hg));
            continue;
        }
        *rec = next;
        return CN_OK;
    }
}

cn_status exec_hg_probe_done(struct exec_hg *hg, struct exec_hg_rec *rec)
{
    CN_ASSERT(hg->spec.multi && hg->finished && (rec->flags & EXEC_HG_PROBE));
    return hg->rest_used ? hg_rest_add(hg, rec) : CN_OK;
}

static uint64_t hg_mix(uint64_t a, uint64_t b)
{
    unsigned __int128 r = (unsigned __int128)a * b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
}

uint64_t exec_hg_hash(const uint8_t *key, uint32_t len)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ len;
    while (len >= 8) {
        uint64_t w;
        memcpy(&w, key, 8);
        h = hg_mix(h ^ w, 0xA0761D6478BD642Full);
        key += 8;
        len -= 8;
    }
    uint64_t tail = 0;
    if (len > 0) memcpy(&tail, key, len);
    h = hg_mix(h ^ tail, 0xE7037ED1A0B428DBull);
    return hg_mix(h, 0x8EBC6AF09C88C6E3ull);
}
