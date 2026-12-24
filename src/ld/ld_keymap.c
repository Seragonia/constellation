/* The key map: the node keys of the load in memory, so that the ends of a relationship are two hash lookups while its
 * row is read. It uses only slabs that the grant gave beyond the job's minimum. When a grow is refused, the load uses
 * the sort-merge passes. */
#include <string.h>

#include "ld_internal.h"

enum : uint32_t { KM_SLOT_BYTES = 16, KM_SLOTS_PER_SLAB = MEM_SLAB_BYTES / KM_SLOT_BYTES, KM_EMPTY = UINT32_MAX };

struct km_slot {
    uint32_t slab;
    uint32_t offset;
    uint64_t id;
};
static_assert(sizeof(struct km_slot) == KM_SLOT_BYTES);

static uint64_t km_hash(const uint8_t *key, uint32_t len)
{
    static const char seed[] = "constellation-km";
    base_siphash state;
    base_siphash_init(&state, (const uint8_t *)seed, 1, 3, false);
    base_siphash_update(&state, key, len);
    return base_siphash_final(&state, nullptr);
}

/* The map saves whole sort and merge passes, so a staged stream prefix, which saves one read of its bytes, gives its
 * slabs to the map; the grant they leave stays the map's, since a freed slab may go to the cache at once. */
static cn_status km_take(struct ld_state *st, mem_slab *out, bool *taken)
{
    struct run_ctx *run = &st->exec->run;
    *taken = false;
    if (st->km_slabs >= st->rank_extra) {
        if (mem_grant_grow(run->runtime, run->account, 1)) {
            *taken = mem_slab_get(run->runtime, run->account, out) == CN_OK;
            if (!*taken) (void)mem_grant_shrink(run->runtime, run->account, 1);
            return CN_OK;
        }
        // Without a slab to copy through, the prefix stays and the map falls back.
        uint32_t freed = 0;
        const cn_status status = ld_stream_unstage(st, &freed);
        st->rank_extra = (uint32_t)st->km_slabs + freed;
        if (status != CN_OK && status != CN_ERR_NO_GRANT) return status;
    }
    if (st->km_slabs < st->rank_extra) *taken = mem_slab_get(run->runtime, run->account, out) == CN_OK;
    return CN_OK;
}

static cn_status km_keep(struct ld_state *st, mem_slab slab)
{
    struct run_ctx *run = &st->exec->run;
    const cn_status status = ld_vec_put(&st->keymap, st->km_slabs, &slab);
    if (status != CN_OK) {
        mem_slab_put(run->runtime, run->account, slab);
        if (st->km_slabs >= st->rank_extra) (void)mem_grant_shrink(run->runtime, run->account, 1);
        return status;
    }
    st->km_slabs++;
    return CN_OK;
}

static cn_status km_slot(struct ld_state *st, uint64_t index, struct km_slot **out)
{
    mem_slab slab = {nullptr};
    CN_TRY(ld_vec_get(&st->keymap, index / KM_SLOTS_PER_SLAB, &slab));
    *out = (struct km_slot *)(void *)((uint8_t *)slab.ptr + (index % KM_SLOTS_PER_SLAB) * sizeof(struct km_slot));
    return CN_OK;
}

struct rank_word {
    uint64_t bits, before;
};
static_assert(sizeof(struct rank_word) == KM_SLOT_BYTES);

/* Each set bit is one sorted integer key. Its rank within the label is its offset in the assigned node ids. */
cn_status ld_rank_add(struct ld_state *st, const val_ref *key)
{
    struct ld_keylabel label;
    CN_TRY(ld_vec_get(&st->keylabels, st->key_rank, &label));
    if (st->append || label.arity != 1 || key->tag != FMT_TAG_INTEGER) goto fallback;
    if (!label.count) {
        label.first = key->u.i;
        label.slot = st->km_cur;
    } else if (key->u.i <= label.last ||
               label.slot + (((uint64_t)label.last - (uint64_t)label.first) >> 6) + 1 != st->km_cur)
        goto fallback;
    uint64_t offset = (uint64_t)key->u.i - (uint64_t)label.first;
    if (offset / 64 > label.count + 8) goto fallback;
    uint64_t index = label.slot + offset / 64;
    if (!st->keymap.elem) CN_TRY(ld_vec_open(st, &st->keymap, sizeof(mem_slab)));
    while (index / KM_SLOTS_PER_SLAB >= st->km_slabs) {
        mem_slab slab = {nullptr};
        bool taken = false;
        CN_TRY(km_take(st, &slab, &taken));
        if (!taken) goto fallback;
        memset(slab.ptr, 0, MEM_SLAB_BYTES);
        CN_TRY(km_keep(st, slab));
    }
    struct km_slot *slot = nullptr;
    CN_TRY(km_slot(st, index, &slot));
    struct rank_word *word = (struct rank_word *)(void *)slot;
    if (!word->bits) word->before = label.count;
    word->bits |= 1ull << (offset % 64);
    label.count++;
    label.last = key->u.i;
    st->km_cur = index + 1;
    return ld_vec_put(&st->keylabels, st->key_rank, &label);
fallback:
    st->rank_map = false;
    ld_keymap_release(st);
    return CN_OK;
}

cn_status ld_rank_start(struct ld_state *st)
{
    uint64_t count = 0;
    for (uint64_t i = 0; i < st->n_keylabels; i++) {
        struct ld_keylabel label;
        CN_TRY(ld_vec_get(&st->keylabels, i, &label));
        label.base = st->base_id + count;
        count += label.count;
        if (!label.count) st->rank_map = false;
        CN_TRY(ld_vec_put(&st->keylabels, i, &label));
    }
    if (st->append || count != st->n_keys) st->rank_map = false;
    if (!st->rank_map) ld_keymap_release(st);
    return CN_OK;
}

cn_status ld_rank_lookup(struct ld_state *st, uint64_t rank, int64_t key, uint64_t *id)
{
    struct ld_keylabel label;
    CN_TRY(ld_vec_get(&st->keylabels, rank, &label));
    *id = UINT64_MAX;
    if (key < label.first || key > label.last) return CN_OK;
    uint64_t offset = (uint64_t)key - (uint64_t)label.first;
    if (label.count - 1 == (uint64_t)label.last - (uint64_t)label.first) {
        *id = label.base + offset;
        return CN_OK;
    }
    struct km_slot *slot = nullptr;
    CN_TRY(km_slot(st, label.slot + offset / 64, &slot));
    const struct rank_word *word = (const struct rank_word *)(void *)slot;
    uint64_t bit = 1ull << (offset % 64);
    if (word->bits & bit) *id = label.base + word->before + (uint64_t)__builtin_popcountll(word->bits & (bit - 1));
    return CN_OK;
}

static cn_status km_insert(struct ld_state *st, const uint8_t *key, uint32_t klen, uint64_t id, bool *fits)
{
    if ((uint64_t)klen + 4 > MEM_SLAB_BYTES) {
        *fits = false;
        return CN_OK;
    }
    if (st->km_used + 4 + klen > MEM_SLAB_BYTES) {
        mem_slab slab = {nullptr};
        CN_TRY(km_take(st, &slab, fits));
        if (!*fits) return CN_OK;
        st->km_cur = st->km_slabs;
        CN_TRY(km_keep(st, slab));
        st->km_used = 0;
    }
    mem_slab cur = {nullptr};
    CN_TRY(ld_vec_get(&st->keymap, st->km_cur, &cur));
    uint8_t *at = (uint8_t *)cur.ptr + st->km_used;
    base_put_le32(at, klen);
    memcpy(at + 4, key, klen);
    const uint32_t offset = st->km_used;
    st->km_used += 4 + klen;
    uint64_t index = km_hash(key, klen) & st->km_mask;
    for (;;) {
        struct km_slot *slot = nullptr;
        CN_TRY(km_slot(st, index, &slot));
        if (slot->slab == KM_EMPTY) {
            slot->slab = (uint32_t)st->km_cur;
            slot->offset = offset;
            slot->id = id;
            return CN_OK;
        }
        index = (index + 1) & st->km_mask;
    }
}

static cn_status km_build(struct ld_state *st, bool *fits)
{
    uint64_t slots = 2;
    while (slots < 2 * st->n_keys) slots <<= 1;
    const uint64_t table = (slots + KM_SLOTS_PER_SLAB - 1) / KM_SLOTS_PER_SLAB;
    for (uint64_t i = 0; i < table; i++) {
        mem_slab slab = {nullptr};
        CN_TRY(km_take(st, &slab, fits));
        if (!*fits) return CN_OK;
        memset(slab.ptr, 0xFF, MEM_SLAB_BYTES);
        CN_TRY(km_keep(st, slab));
    }
    st->km_mask = slots - 1;
    st->km_cur = 0;
    st->km_used = MEM_SLAB_BYTES;
    uint8_t *key = st->aux.ptr;
    uint8_t *id = st->pay.ptr;
    CN_TRY(ld_reader_open(st, 0, LD_S_KEYS));
    for (;;) {
        uint32_t klen = 0, plen = 0;
        const cn_status status = ld_read_var(st, 0, key, &klen, id, &plen, SORT_RECORD_MAX, 8);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (plen != 8) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(km_insert(st, key, klen, base_le64(id), fits));
        if (!*fits) break;
    }
    ld_reader_close(st, 0);
    return CN_OK;
}

cn_status ld_pass_keymap(struct ld_state *st)
{
    if (st->n_keys == 0 || pc_array_size(&st->tails.arr)) return CN_OK;
    CN_TRY(ld_vec_open(st, &st->keymap, sizeof(mem_slab)));
    bool fits = true;
    CN_TRY(km_build(st, &fits));
    if (!fits) {
        ld_keymap_release(st);
        return CN_OK;
    }
    st->keymap_on = true;
    return CN_OK;
}

cn_status ld_keymap_find(struct ld_state *st, const uint8_t *key, uint32_t len, bool *found, uint64_t *id)
{
    uint64_t index = km_hash(key, len) & st->km_mask;
    *found = false;
    for (;;) {
        struct km_slot *slot = nullptr;
        CN_TRY(km_slot(st, index, &slot));
        if (slot->slab == KM_EMPTY) return CN_OK;
        mem_slab slab = {nullptr};
        CN_TRY(ld_vec_get(&st->keymap, slot->slab, &slab));
        const uint8_t *stored = (const uint8_t *)slab.ptr + slot->offset;
        if (base_le32(stored) == len && memcmp(stored + 4, key, len) == 0) {
            *found = true;
            *id = slot->id;
            return CN_OK;
        }
        index = (index + 1) & st->km_mask;
    }
}

void ld_keymap_release(struct ld_state *st)
{
    struct run_ctx *run = &st->exec->run;
    for (uint64_t i = 0; i < st->km_slabs; i++) {
        mem_slab slab = {nullptr};
        if (ld_vec_get(&st->keymap, i, &slab) == CN_OK) mem_slab_put(run->runtime, run->account, slab);
    }
    uint32_t held = st->km_slabs > st->rank_extra ? (uint32_t)st->km_slabs : st->rank_extra;
    if (held) (void)mem_grant_shrink(run->runtime, run->account, held);
    st->rank_extra = 0;
    ld_vec_close(&st->keymap);
    st->km_slabs = 0;
    st->km_mask = 0;
    st->km_cur = 0;
    st->km_used = 0;
    st->keymap_on = false;
}
