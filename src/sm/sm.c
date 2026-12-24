/* The space map: SM_LEAF bitmaps under SM_INDEX pages, copied on write, with per-edit reservations and RAM claims. */
#include "sm.h"

#include <stdio.h>
#include <string.h>

enum : uint32_t {
    LEAF_PAGES = FMT_SM_LEAF_PAGES,
    INDEX_ENTRIES = FMT_SM_INDEX_ENTRIES,
    HEIGHT_MAX = FMT_SM_HEIGHT_MAX,
    LEAF_COUNT_AT = FMT_PAGE_HDR_BYTES,
    BITMAP_AT = FMT_SM_LEAF_BITMAP_OFFSET,
    ENTRY_BYTES = FMT_SM_INDEX_ENTRY_BYTES,
    HDR_N_ENTRIES_AT = 28,
    HDR_FREE_OFF_AT = 30,
    HDR_PAGE_ID_AT = 8,
    /* The room that a new leaf keeps in its range for itself and for the index pages that link it. */
    ATTACH_ROOM = 16,
    GROWTH_MIN = 64,
    GROWTH_MAX = 65536,
    MAINT_MIN = 256,
    /* Stale hints a pass corrects at most. */
    STALE_MAX = 4,
    /* The most pages that one new database lays out: its leaves and one index page. */
    LAYOUT_LEAVES_MAX = 10,
};

enum sm_slot_kind : uint8_t { SLOT_FREE, SLOT_RESERVE, SLOT_CLAIM, SLOT_TARGET };
enum sm_mode : uint8_t { MODE_RESERVE, MODE_TARGET, MODE_CLAIM, MODE_LOWER };

struct sm_path {
    uint8_t height;
    uint8_t levels; /* pinned depths, from the root */
    fmt_pref pref[HEIGHT_MAX];
    buf_frame *frame[HEIGHT_MAX];
    uint16_t entry[HEIGHT_MAX]; /* entry of page d that leads to depth d + 1 */
};

static uint16_t rd_u16(const uint8_t *ptr)
{
    return (uint16_t)(ptr[0] | ptr[1] << 8);
}

static void wr_u16(uint8_t *ptr, uint16_t val)
{
    ptr[0] = (uint8_t)val;
    ptr[1] = (uint8_t)(val >> 8);
}

static fmt_pref frame_pref(buf_frame *frame)
{
    const uint8_t *data = buf_data(frame);
    return (fmt_pref){.page_id = base_le64(data + HDR_PAGE_ID_AT), .write_gen = base_le64(data + HDR_PAGE_ID_AT + 8)};
}

static bool bit_get(const uint8_t *leaf, uint32_t idx)
{
    return (leaf[BITMAP_AT + idx / 8] >> (idx % 8) & 1) != 0;
}

static void bit_put(uint8_t *leaf, uint32_t idx, bool set)
{
    uint8_t mask = (uint8_t)(1u << (idx % 8));
    leaf[BITMAP_AT + idx / 8] = set ? leaf[BITMAP_AT + idx / 8] | mask : leaf[BITMAP_AT + idx / 8] & ~mask;
}

static uint32_t leaf_free(const uint8_t *leaf)
{
    return base_le32(leaf + LEAF_COUNT_AT);
}

static uint32_t leaf_next_clear(const uint8_t *leaf, uint32_t from)
{
    for (uint32_t i = from; i < LEAF_PAGES;) {
        if (i % 8 == 0 && leaf[BITMAP_AT + i / 8] == 0xFF) {
            i += 8;
            continue;
        }
        if (!bit_get(leaf, i)) return i;
        i++;
    }
    return LEAF_PAGES;
}

/* Sets or clears n bits from first, and keeps free_count and first_free exact. */
static void leaf_mark(uint8_t *leaf, uint32_t first, uint32_t n, bool set)
{
    uint32_t free_count = leaf_free(leaf);
    for (uint32_t i = first; i < first + n; i++) {
        CN_ASSERT(bit_get(leaf, i) != set);
        bit_put(leaf, i, set);
    }
    free_count = set ? free_count - n : free_count + n;
    const struct fmt_sm_leaf_hdr hdr = {.free_count = free_count, .first_free = leaf_next_clear(leaf, 0)};
    base_wcursor cur = {leaf + LEAF_COUNT_AT, leaf + BITMAP_AT};
    bool encoded = fmt_sm_leaf_hdr_encode(&hdr, &cur);
    CN_ASSERT(encoded);
}

static void leaf_init(uint8_t *leaf)
{
    wr_u16(leaf + HDR_FREE_OFF_AT, FMT_PAGE_SIZE);
    const struct fmt_sm_leaf_hdr hdr = {.free_count = LEAF_PAGES};
    base_wcursor cur = {leaf + LEAF_COUNT_AT, leaf + BITMAP_AT};
    bool encoded = fmt_sm_leaf_hdr_encode(&hdr, &cur);
    CN_ASSERT(encoded);
}

static struct fmt_sm_index_entry entry_get(const uint8_t *index, uint32_t idx)
{
    struct fmt_sm_index_entry entry;
    base_cursor cur = {index + FMT_PAGE_HDR_BYTES + (size_t)idx * ENTRY_BYTES, index + FMT_PAGE_SIZE};
    bool decoded = fmt_sm_index_entry_decode(&cur, &entry);
    CN_ASSERT(decoded);
    return entry;
}

static void entry_put(uint8_t *index, uint32_t idx, fmt_pref child, uint32_t hint)
{
    const struct fmt_sm_index_entry entry = {.child = child, .free_hint = (uint16_t)hint};
    base_wcursor cur = {index + FMT_PAGE_HDR_BYTES + (size_t)idx * ENTRY_BYTES, index + FMT_PAGE_SIZE};
    bool encoded = fmt_sm_index_entry_encode(&entry, &cur);
    CN_ASSERT(encoded);
    uint16_t n = rd_u16(index + HDR_N_ENTRIES_AT);
    if (idx >= n) {
        wr_u16(index + HDR_N_ENTRIES_AT, (uint16_t)(idx + 1));
        wr_u16(index + HDR_FREE_OFF_AT, (uint16_t)(FMT_PAGE_HDR_BYTES + (idx + 1) * ENTRY_BYTES));
    }
}

/* The largest hint of an index page, which the entry in its parent must not undercut. */
static uint32_t index_max_hint(const uint8_t *index)
{
    uint32_t best = 0, n = rd_u16(index + HDR_N_ENTRIES_AT);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t hint = entry_get(index, i).free_hint;
        best = hint > best ? hint : best;
    }
    return best;
}

/* Untrusted bytes: this checks everything that the code below relies on, so a page that passes cannot make it trap. */
static bool index_valid(const uint8_t *index)
{
    uint32_t n = rd_u16(index + HDR_N_ENTRIES_AT);
    if (n == 0 || n > INDEX_ENTRIES || rd_u16(index + HDR_FREE_OFF_AT) != FMT_PAGE_HDR_BYTES + n * ENTRY_BYTES)
        return false;
    base_cursor cur = {index + FMT_PAGE_HDR_BYTES, index + FMT_PAGE_SIZE};
    for (uint32_t i = 0; i < n; i++) {
        struct fmt_sm_index_entry entry;
        if (!fmt_sm_index_entry_decode(&cur, &entry) || entry.child.page_id == 0) return false;
    }
    for (const uint8_t *ptr = cur.p; ptr < cur.end; ptr++)
        if (*ptr != 0) return false;
    return true;
}

/* The number of set bits in [from, to), read 64 at a time. Every fix of a leaf checks it, so a loop over bits would
 * cost tens of microseconds. */
static uint32_t bits_set(const uint8_t *leaf, uint32_t from, uint32_t to)
{
    uint32_t set = 0;
    for (; from < to && from % 64 != 0; from++) set += bit_get(leaf, from);
    for (; to - from >= 64; from += 64) {
        uint64_t word;
        memcpy(&word, leaf + BITMAP_AT + from / 8, sizeof word);
        set += (uint32_t)__builtin_popcountll(word);
    }
    for (; from < to; from++) set += bit_get(leaf, from);
    return set;
}

static bool leaf_valid(const uint8_t *leaf, uint64_t leaf_index, uint64_t first_page, uint64_t file_pages)
{
    struct fmt_sm_leaf_hdr hdr;
    base_cursor cur = {leaf + LEAF_COUNT_AT, leaf + BITMAP_AT};
    if (rd_u16(leaf + HDR_N_ENTRIES_AT) != 0 || rd_u16(leaf + HDR_FREE_OFF_AT) != FMT_PAGE_SIZE ||
        !fmt_sm_leaf_hdr_decode(&cur, &hdr) || hdr.first_free > LEAF_PAGES)
        return false;
    // first_free is the first clear bit: it is clear, and every bit below it is set.
    if (hdr.free_count != LEAF_PAGES - bits_set(leaf, 0, LEAF_PAGES) ||
        bits_set(leaf, 0, hdr.first_free) != hdr.first_free ||
        (hdr.first_free < LEAF_PAGES && bit_get(leaf, hdr.first_free)))
        return false;
    // The slot and log area is always taken, and no page past the end of the file is.
    const uint64_t start = leaf_index * LEAF_PAGES, end = start + LEAF_PAGES;
    const uint32_t taken = first_page <= start ? 0 : first_page >= end ? LEAF_PAGES : (uint32_t)(first_page - start);
    const uint32_t past = file_pages <= start ? 0 : file_pages >= end ? LEAF_PAGES : (uint32_t)(file_pages - start);
    return bits_set(leaf, 0, taken) == taken && bits_set(leaf, past, LEAF_PAGES) == 0;
}

static uint64_t span_of(uint32_t height, uint32_t depth)
{
    uint64_t span = 1;
    for (uint32_t lvl = depth + 1; lvl < height; lvl++) span *= INDEX_ENTRIES;
    return span;
}

static uint64_t leaves_for(const struct sm *map, uint64_t file_pages)
{
    return file_pages <= map->first_page ? 0 : (file_pages - 1) / LEAF_PAGES + 1;
}

/* The clear bits of leaf_no past the end of the file, which no allocation may take. */
static uint64_t beyond_file(const struct sm *map, uint64_t leaf_no)
{
    uint64_t start = leaf_no * LEAF_PAGES, end = start + LEAF_PAGES;
    uint64_t edge = map->file_pages < start ? start : map->file_pages > end ? end : map->file_pages;
    return end - edge;
}

/* The number of pages that reservations and claims hold in leaf_no. The caller holds the mutex. */
static uint64_t held_in(const struct sm *map, uint64_t leaf_no)
{
    uint64_t held = 0;
    for (uint32_t i = 0; i < SM_SLOTS_MAX; i++)
        if ((map->slots[i].kind == SLOT_RESERVE || map->slots[i].kind == SLOT_CLAIM) && map->slots[i].leaf == leaf_no)
            held += map->slots[i].pages;
    return held;
}

static bool target_in(const struct sm *map, uint64_t leaf_no)
{
    for (uint32_t i = 0; i < SM_SLOTS_MAX; i++)
        if (map->slots[i].kind == SLOT_TARGET && map->slots[i].leaf == leaf_no) return true;
    return false;
}

static bool page_claimed(struct sm *map, uint64_t page)
{
    os_mutex_lock(&map->mutex);
    bool claimed = false;
    for (uint32_t i = 0; i < SM_SLOTS_MAX && !claimed; i++) {
        const struct sm_slot *slot = &map->slots[i];
        claimed = slot->kind == SLOT_CLAIM && page >= slot->first && page - slot->first < slot->pages;
    }
    os_mutex_unlock(&map->mutex);
    return claimed;
}

static uint32_t slot_take(struct sm *map, uint8_t kind, uint64_t leaf, uint64_t first, uint32_t pages)
{
    for (uint32_t i = 0; i < SM_SLOTS_MAX; i++) {
        if (map->slots[i].kind == SLOT_FREE) {
            map->slots[i] = (struct sm_slot){.leaf = leaf, .first = first, .pages = pages, .kind = kind};
            return i + 1;
        }
    }
    CN_ASSERT(false); // 2 x N slots are enough: one reservation and one claim or target per open edit
    return 0;
}

static uint64_t floor_of(const struct sm *map, enum sm_class cls)
{
    if (cls == SM_RELEASE) return 0;
    if (cls == SM_MAINTENANCE) return map->maint_reserve < SM_RELEASE_FLOOR ? map->maint_reserve : SM_RELEASE_FLOOR;
    return map->maint_reserve;
}

static uint64_t maint_for(uint64_t file_pages)
{
    uint64_t want = file_pages / 200 > MAINT_MIN ? file_pages / 200 : MAINT_MIN;
    return want < GROWTH_MAX ? want : GROWTH_MAX;
}

static void reservation_use(struct sm *map, struct sm_edit *edit, uint32_t n)
{
    CN_ASSERT(edit->reserved >= n);
    edit->reserved -= n;
    map->slots[edit->slot - 1].pages -= n;
    map->reserved -= n;
}

uint64_t sm_max_pages(uint64_t max_file_bytes)
{
    uint64_t max_pages = max_file_bytes == 0 || max_file_bytes / FMT_PAGE_SIZE > FMT_SM_PAGES_MAX
                             ? FMT_SM_PAGES_MAX
                             : max_file_bytes / FMT_PAGE_SIZE;
    // A last leaf needs room for itself and the pages that link it.
    if (max_pages % LEAF_PAGES < ATTACH_ROOM) max_pages -= max_pages % LEAF_PAGES;
    return max_pages;
}

cn_status sm_open(mem_runtime *runtime, buf_pool *pool, struct sch *sch, struct sch_gate *gate, uint8_t slot,
                  os_file *file, const struct fmt_root *root, uint64_t max_file_bytes, struct sm **out)
{
    *out = nullptr;
    static_assert(sizeof(struct sm) <= MEM_SLAB_BYTES);
    mem_slab slab;
    CN_TRY(mem_slab_get(runtime, MEM_ACC_FIXED, &slab));
    struct sm *map = slab.ptr;
    memset(map, 0, sizeof *map);
    map->runtime = runtime;
    map->pool = pool;
    map->sch = sch;
    map->gate = gate;
    map->slot = slot;
    map->file = file;
    os_mutex_init(&map->mutex, OS_RANK_SM_STATE);
    map->first_page = (FMT_LOG_RUN_OFFSET + (uint64_t)root->log_blocks * FMT_PAGE_SIZE) / FMT_PAGE_SIZE;
    map->file_pages = root->file_pages;
    map->max_pages = sm_max_pages(max_file_bytes);
    map->maint_reserve = maint_for(map->file_pages);
    if (root->sm_root.page_id != 0) {
        uint64_t leaves = leaves_for(map, map->file_pages);
        bool shaped = root->sm_height >= 1 && root->sm_height <= HEIGHT_MAX && leaves >= 1 &&
                      leaves <= span_of(root->sm_height, 0) && root->sm_free_pages <= map->file_pages;
        if (!shaped) {
            mem_slab_put(runtime, MEM_ACC_FIXED, slab);
            return CN_ERR_CORRUPT_ROOT;
        }
        map->root = root->sm_root;
        map->height = root->sm_height;
        map->free_pages = root->sm_free_pages;
    }
    atomic_store_explicit(&map->corruption_page, root->corruption_page, memory_order_relaxed);
    *out = map;
    return CN_OK;
}

void sm_close(struct sm *map)
{
    for (uint32_t i = 0; i < SM_SLOTS_MAX; i++) CN_ASSERT(map->slots[i].kind == SLOT_FREE);
    mem_slab_put(map->runtime, MEM_ACC_FIXED, (mem_slab){map});
}

void sm_capture(struct sm *map, struct fmt_root *root)
{
    os_mutex_lock(&map->mutex);
    root->sm_root = map->root;
    root->sm_height = map->height == 0 ? 1 : map->height;
    root->sm_free_pages = map->free_pages;
    root->file_pages = map->file_pages;
    root->maint_reserve_pages = map->maint_reserve;
    root->corruption_page = atomic_load_explicit(&map->corruption_page, memory_order_relaxed);
    os_mutex_unlock(&map->mutex);
}

void sm_corruption_seen(struct sm *map, uint64_t page)
{
    os_mutex_lock(&map->mutex);
    if (atomic_load_explicit(&map->corruption_page, memory_order_relaxed) == 0)
        atomic_store_explicit(&map->corruption_page, page == 0 ? UINT64_MAX : page, memory_order_release);
    map->corruption_records++;
    os_mutex_unlock(&map->mutex);
}

uint64_t sm_corruption_mark(struct sm *map)
{
    os_mutex_lock(&map->mutex);
    uint64_t mark = map->corruption_records;
    os_mutex_unlock(&map->mutex);
    return mark;
}

void sm_corruption_clear(struct sm *map, uint64_t mark)
{
    os_mutex_lock(&map->mutex);
    if (map->corruption_records == mark) atomic_store_explicit(&map->corruption_page, 0, memory_order_release);
    os_mutex_unlock(&map->mutex);
}

uint64_t sm_corruption_page(const struct sm *map)
{
    return atomic_load_explicit(&map->corruption_page, memory_order_acquire);
}

uint64_t sm_release_gen(const struct sm *map)
{
    return atomic_load_explicit(&map->release_gen, memory_order_acquire);
}

void sm_release_gen_advance(struct sm *map)
{
    atomic_fetch_add_explicit(&map->release_gen, 1, memory_order_acq_rel);
}

uint64_t sm_file_pages(struct sm *map)
{
    os_mutex_lock(&map->mutex);
    uint64_t pages = map->file_pages;
    os_mutex_unlock(&map->mutex);
    return pages;
}

uint8_t sm_slot(const struct sm *map)
{
    return map->slot;
}

uint64_t sm_free_pages(struct sm *map)
{
    os_mutex_lock(&map->mutex);
    uint64_t held = map->reserved + map->maint_reserve;
    uint64_t free_pages = map->free_pages > held ? map->free_pages - held : 0;
    os_mutex_unlock(&map->mutex);
    return free_pages;
}

static uint64_t epoch_of(const struct sm *map)
{
    return buf_epoch(map->pool, map->slot);
}

static buf_frame *sm_again(struct sm *map, buf_frame *pinned, enum buf_mode mode)
{
    buf_frame *frame = nullptr;
    bool resident = buf_try_fix_resident(map->pool, map->slot, frame_pref(pinned), mode, &frame);
    CN_ASSERT(resident && frame == pinned);
    return frame;
}

/* A space-map page reached from the current map inside an edit. No release can reuse it meanwhile, so a page that fails
 * verification is corruption. */
static cn_status sm_fix(struct sm *map, fmt_pref pref, bool is_leaf, uint64_t leaf_index, enum buf_mode mode,
                        buf_frame **out)
{
    cn_status status =
        buf_fix(map->pool, map->slot, pref, is_leaf ? FMT_PAGE_SM_LEAF : FMT_PAGE_SM_INDEX, 0, mode, out);
    if (status == CN_OK) {
        // Checked under a shared latch, and against the file size read under it, because a writer may be changing the
        // page.
        buf_frame *latched = mode == BUF_PIN ? sm_again(map, *out, BUF_SHARED) : *out;
        os_mutex_lock(&map->mutex);
        uint64_t first_page = map->first_page, file_pages = map->file_pages;
        os_mutex_unlock(&map->mutex);
        const uint8_t *data = buf_data(latched);
        bool valid = is_leaf ? leaf_valid(data, leaf_index, first_page, file_pages) : index_valid(data);
        if (mode == BUF_PIN) buf_unfix(map->pool, latched, BUF_SHARED);
        if (valid) return CN_OK;
        buf_unfix(map->pool, *out, mode);
        *out = nullptr;
        status = CN_ERR_CORRUPT_PAGE;
    }
    if (status == CN_ERR_CORRUPT_PAGE) sm_corruption_seen(map, pref.page_id);
    return status;
}

static void path_drop(struct sm *map, struct sm_path *path, enum buf_mode mode)
{
    for (uint32_t depth = 0; depth < path->levels; depth++) {
        if (path->frame[depth] != nullptr) buf_unfix(map->pool, path->frame[depth], mode);
        path->frame[depth] = nullptr;
    }
}

/* Pins depths 0 to levels - 1 of the current path to leaf, reading as needed, with no latch held. */
static cn_status path_pin(struct sm *map, uint64_t leaf, uint32_t skip_leaf, struct sm_path *path)
{
    *path = (struct sm_path){0};
    os_mutex_lock(&map->mutex);
    path->height = map->height;
    path->pref[0] = map->root;
    os_mutex_unlock(&map->mutex);
    path->levels = (uint8_t)(path->height - skip_leaf);
    for (uint32_t depth = 0; depth < path->levels; depth++) {
        bool is_leaf = depth == path->height - 1u;
        cn_status status = sm_fix(map, path->pref[depth], is_leaf, leaf, BUF_PIN, &path->frame[depth]);
        if (status != CN_OK) {
            path_drop(map, path, BUF_PIN);
            return status;
        }
        if (is_leaf) break;
        uint64_t index = leaf / span_of(path->height, depth + 1) % INDEX_ENTRIES;
        buf_frame *latched = sm_again(map, path->frame[depth], BUF_SHARED);
        const uint8_t *data = buf_data(latched);
        bool covered = index < rd_u16(data + HDR_N_ENTRIES_AT);
        if (covered) path->pref[depth + 1] = entry_get(data, (uint32_t)index).child;
        buf_unfix(map->pool, latched, BUF_SHARED);
        if (!covered) {
            sm_corruption_seen(map, path->pref[depth].page_id);
            path_drop(map, path, BUF_PIN);
            return CN_ERR_CORRUPT_PAGE;
        }
        path->entry[depth] = (uint16_t)index;
    }
    return CN_OK;
}

/* Under the shape latch: latches the pinned path exclusively, from the top down, and checks that it is still the
 * current one. False drops the pins. */
static bool path_latch(struct sm *map, struct sm_path *path)
{
    os_mutex_lock(&map->mutex);
    bool same = map->height == path->height && map->root.page_id == path->pref[0].page_id &&
                map->root.write_gen == path->pref[0].write_gen;
    os_mutex_unlock(&map->mutex);
    for (uint32_t depth = 0; depth < path->levels; depth++) buf_latch(map->pool, path->frame[depth], BUF_EXCLUSIVE);
    for (uint32_t depth = 0; same && depth + 1 < path->levels; depth++) {
        fmt_pref child = entry_get(buf_data(path->frame[depth]), path->entry[depth]).child;
        same = child.page_id == path->pref[depth + 1].page_id && child.write_gen == path->pref[depth + 1].write_gen;
    }
    if (!same) path_drop(map, path, BUF_EXCLUSIVE);
    return same;
}

static void shape_lock(struct sm *map)
{
    sch_latch_excl(&map->shape_latch, OS_RANK_SPACE_MAP_LATCH);
}

static void shape_unlock(struct sm *map)
{
    sch_latch_release_excl(&map->shape_latch, OS_RANK_SPACE_MAP_LATCH);
}

/* Picks n free unclaimed pages of a leaf image for space-map copies. The caller marks them once its copies exist. */
static void source_pick(struct sm *map, const uint8_t *image, uint64_t source_index, uint32_t n, uint64_t *pages)
{
    uint64_t start = source_index * LEAF_PAGES;
    os_mutex_lock(&map->mutex);
    uint64_t file_pages = map->file_pages;
    os_mutex_unlock(&map->mutex);
    uint32_t taken = 0;
    for (uint32_t i = leaf_next_clear(image, 0); taken < n; i = leaf_next_clear(image, i + 1)) {
        CN_ASSERT(i < LEAF_PAGES && start + i < file_pages); // the reservation covers the copies
        if (!page_claimed(map, start + i)) pages[taken++] = start + i;
    }
}

/* Under map->mutex: registers in leaf_no the reservation, claim or target of the mode of sm_current; false when leaf_no
 * cannot hold it. */
static bool current_register(struct sm *map, struct sm_edit *edit, const uint8_t *leaf, uint64_t leaf_no,
                             enum sm_mode mode, uint32_t n, uint64_t claim_first)
{
    bool fits = true;
    if (mode == MODE_RESERVE && edit->slot == 0) {
        uint64_t held = held_in(map, leaf_no) + beyond_file(map, leaf_no);
        fits = leaf_free(leaf) >= held + n && map->free_pages >= map->reserved + floor_of(map, edit->cls) + n;
        if (fits) {
            edit->slot = slot_take(map, SLOT_RESERVE, leaf_no, 0, n);
            edit->reserved = n;
            map->reserved += n;
        }
    } else if (mode == MODE_CLAIM && edit->target_slot == 0) {
        fits = leaf_free(leaf) >= held_in(map, leaf_no) + beyond_file(map, leaf_no) + n;
        for (uint64_t page_no = claim_first; fits && page_no < claim_first + n; page_no++)
            fits = !bit_get(leaf, (uint32_t)(page_no - leaf_no * LEAF_PAGES));
        for (uint32_t i = 0; fits && i < SM_SLOTS_MAX; i++) {
            const struct sm_slot *slot = &map->slots[i];
            fits =
                slot->kind != SLOT_CLAIM || slot->first + slot->pages <= claim_first || claim_first + n <= slot->first;
        }
        if (fits) {
            edit->target_slot = slot_take(map, SLOT_CLAIM, leaf_no, claim_first, n);
            edit->claim_first = claim_first;
            edit->claim_pages = n;
            map->reserved += n;
        }
    } else if (mode == MODE_TARGET && edit->target_slot == 0) {
        edit->target_slot = slot_take(map, SLOT_TARGET, leaf_no, 0, 0);
    }
    return fits;
}

/* Lowers the hints above a leaf that has hint free pages, in place, on a path that is already current. */
static void hints_lower(struct sm *map, const struct sm_path *path, uint32_t hint)
{
    for (uint32_t depth = path->height - 1; depth-- > 0;) {
        uint8_t *page = buf_data(path->frame[depth]);
        struct fmt_sm_index_entry entry = entry_get(page, path->entry[depth]);
        if (entry.free_hint > hint) {
            entry_put(page, path->entry[depth], entry.child, hint);
            buf_mark_dirty(map->pool, path->frame[depth]);
        }
        hint = index_max_hint(page);
    }
}

/* Makes the path to leaf_no current in this epoch and pins leaf_no. MODE_RESERVE first registers the edit's reservation
 * of n pages in leaf_no (CN_ERR_NOT_FOUND when leaf_no cannot hold it), and takes the pages of the copies from leaf_no.
 * MODE_TARGET and MODE_CLAIM take them from the allocation leaf of the edit, register leaf_no as the target of the edit
 * (for MODE_CLAIM the claim itself, n pages at claim_first), and raise the hints above leaf_no to the most. MODE_LOWER
 * only lowers stale hints above leaf_no where its path is already current, and pins nothing. */
static cn_status sm_current(struct sm *map, struct sm_edit *edit, uint64_t leaf_no, enum sm_mode mode, uint32_t n,
                            uint64_t claim_first, buf_frame **out)
{
    CN_ASSERT(out != nullptr || mode == MODE_LOWER);
    if (out != nullptr) *out = nullptr;
    for (;;) {
        struct sm_path path;
        CN_TRY(path_pin(map, leaf_no, 0, &path));
        shape_lock(map);
        if (!path_latch(map, &path)) {
            shape_unlock(map);
            continue;
        }
        uint32_t hgt = path.height;
        const uint8_t *leaf = buf_data(path.frame[hgt - 1]);
        uint64_t epoch = epoch_of(map);
        os_mutex_lock(&map->mutex);
        bool fits = current_register(map, edit, leaf, leaf_no, mode, n, claim_first);
        bool lower = mode == MODE_LOWER && !target_in(map, leaf_no);
        os_mutex_unlock(&map->mutex);
        if (!fits) {
            path_drop(map, &path, BUF_EXCLUSIVE);
            shape_unlock(map);
            return CN_ERR_NOT_FOUND;
        }
        bool raise = mode == MODE_TARGET || mode == MODE_CLAIM;
        uint32_t copies = 0;
        bool copy[HEIGHT_MAX] = {0};
        for (uint32_t depth = 0; depth < hgt; depth++) {
            copy[depth] = path.pref[depth].write_gen < epoch;
            copies += copy[depth];
        }
        if (mode == MODE_LOWER) {
            // Only in place: a hint lowered in an old page would need a copy that nobody has reserved.
            for (uint32_t depth = 0; depth + 1 < hgt; depth++) lower = lower && !copy[depth];
            if (lower) hints_lower(map, &path, leaf_free(leaf));
            path_drop(map, &path, BUF_EXCLUSIVE);
            shape_unlock(map);
            return CN_OK;
        }
        // Copies take their pages from leaf_no in its own range when reserving, otherwise from the current allocation
        // leaf of the edit.
        bool from_self = mode == MODE_RESERVE;
        buf_frame *source = nullptr;
        if (copies > 0 && !from_self) {
            CN_ASSERT(edit->alloc_leaf != nullptr && edit->alloc_index != leaf_no);
            source = sm_again(map, edit->alloc_leaf, BUF_EXCLUSIVE);
        }
        uint64_t pages[HEIGHT_MAX] = {0}, source_index = from_self ? leaf_no : edit->alloc_index;
        buf_frame *fresh[HEIGHT_MAX] = {0};
        cn_status status = CN_OK;
        if (copies > 0) {
            source_pick(map, from_self ? leaf : buf_data(source), source_index, copies, pages);
            for (uint32_t depth = 0, k = 0; depth < hgt && status == CN_OK; depth++)
                if (copy[depth]) status = buf_cow(map->pool, path.frame[depth], pages[k++], &fresh[depth]);
        }
        if (status != CN_OK) {
            for (uint32_t depth = 0; depth < hgt; depth++)
                if (fresh[depth] != nullptr) buf_unfix(map->pool, fresh[depth], BUF_EXCLUSIVE);
            if (source != nullptr) buf_unfix(map->pool, source, BUF_EXCLUSIVE);
            path_drop(map, &path, BUF_EXCLUSIVE);
            shape_unlock(map);
            if (status != CN_ERR_NO_FRAME) return status;
            buf_clean_step(map->pool, 16); // so the retry finds a frame
            continue;
        }
        buf_frame *now[HEIGHT_MAX];
        for (uint32_t depth = 0; depth < hgt; depth++) now[depth] = copy[depth] ? fresh[depth] : path.frame[depth];
        // The bits go into the current image of the giving leaf: a fresh copy, or a page that is already of this epoch.
        buf_frame *giver = from_self ? now[hgt - 1] : source;
        for (uint32_t k = 0; k < copies; k++)
            leaf_mark(buf_data(giver), (uint32_t)(pages[k] - source_index * LEAF_PAGES), 1, true);
        if (copies > 0 && !(from_self && copy[hgt - 1])) buf_mark_dirty(map->pool, giver);
        if (source != nullptr) buf_unfix(map->pool, source, BUF_EXCLUSIVE);
        // Bottom-up: the reference and hint of each page go into its parent. Outside a raise, a hint never drops here.
        bool changed = copies > 0;
        uint32_t hint = raise ? LEAF_PAGES : leaf_free(buf_data(now[hgt - 1]));
        for (uint32_t depth = hgt - 1; depth-- > 0;) {
            uint8_t *page = buf_data(now[depth]);
            struct fmt_sm_index_entry entry = entry_get(page, path.entry[depth]);
            fmt_pref child = frame_pref(now[depth + 1]);
            uint32_t want = hint > entry.free_hint ? hint : entry.free_hint;
            if (entry.child.page_id != child.page_id || entry.child.write_gen != child.write_gen ||
                entry.free_hint != want) {
                entry_put(page, path.entry[depth], child, want);
                if (!copy[depth]) buf_mark_dirty(map->pool, now[depth]);
                changed = true;
            }
            hint = raise ? LEAF_PAGES : index_max_hint(page);
        }
        os_mutex_lock(&map->mutex);
        if (copy[0]) map->root = frame_pref(now[0]);
        map->free_pages -= copies;
        if (copies > 0) reservation_use(map, edit, copies);
        os_mutex_unlock(&map->mutex);
        for (uint32_t depth = 0; depth < hgt; depth++)
            if (copy[depth]) sm_free(edit, path.pref[depth].page_id, 1, path.pref[depth].write_gen);
        edit->changed |= changed;
        *out = sm_again(map, now[hgt - 1], BUF_PIN);
        for (uint32_t depth = 0; depth < hgt; depth++)
            if (fresh[depth] != nullptr) buf_unfix(map->pool, fresh[depth], BUF_EXCLUSIVE);
        path_drop(map, &path, BUF_EXCLUSIVE);
        shape_unlock(map);
        return CN_OK;
    }
}

struct sm_search {
    uint32_t need;
    bool contiguous;
    uint8_t height;
    uint64_t found;
    uint64_t found_first;
    uint32_t n_stale;
    uint64_t stale[STALE_MAX];
};

/* The end of the furthest claim overlapping pages [first, first + n), or 0 when none does. */
static uint64_t claims_end(struct sm *map, uint64_t first, uint32_t n)
{
    uint64_t end = 0;
    os_mutex_lock(&map->mutex);
    for (uint32_t i = 0; i < SM_SLOTS_MAX; i++) {
        const struct sm_slot *slot = &map->slots[i];
        if (slot->kind == SLOT_CLAIM && slot->first < first + n && first < slot->first + slot->pages &&
            slot->first + slot->pages > end)
            end = slot->first + slot->pages;
    }
    os_mutex_unlock(&map->mutex);
    return end;
}

/* The first run of need clear, unclaimed pages below the end of the file in a leaf image, or UINT64_MAX. Claims are
 * checked per candidate run, not per free page, so a fragmented leaf costs one bitmap pass. Every run starting before
 * a claim's end holds a claimed page, so the search resumes there. */
static uint64_t leaf_run(struct sm *map, const uint8_t *leaf, uint64_t leaf_no, uint32_t need, uint64_t file_pages)
{
    uint64_t start = leaf_no * LEAF_PAGES;
    uint32_t limit = file_pages <= start               ? 0
                     : file_pages - start < LEAF_PAGES ? (uint32_t)(file_pages - start)
                                                       : LEAF_PAGES;
    for (uint32_t i = leaf_next_clear(leaf, 0), run = 0; i < limit;) {
        if (bit_get(leaf, i)) {
            run = 0;
            i = leaf_next_clear(leaf, i + 1);
            continue;
        }
        if (++run < need) {
            i++;
            continue;
        }
        uint64_t first = start + i + 1 - need, end = claims_end(map, first, need);
        if (end == 0) return first;
        run = 0;
        i = (uint32_t)(end - start);
    }
    return UINT64_MAX;
}

static cn_status search_page(struct sm *map, struct sm_search *search, fmt_pref pref, uint32_t depth,
                             uint64_t first_leaf, uint64_t low, uint64_t high, uint32_t hint)
{
    buf_frame *frame = nullptr;
    if (depth + 1u == search->height) {
        CN_TRY(sm_fix(map, pref, true, first_leaf, BUF_SHARED, &frame));
        const uint8_t *leaf = buf_data(frame);
        uint32_t free_count = leaf_free(leaf);
        os_mutex_lock(&map->mutex);
        uint64_t held = held_in(map, first_leaf) + beyond_file(map, first_leaf), file_pages = map->file_pages;
        os_mutex_unlock(&map->mutex);
        bool fits = free_count >= held + search->need;
        uint64_t first = fits && search->contiguous ? leaf_run(map, leaf, first_leaf, search->need, file_pages) : 0;
        buf_unfix(map->pool, frame, BUF_SHARED);
        if (fits && first != UINT64_MAX) {
            search->found = first_leaf;
            search->found_first = first;
        } else if (hint > free_count && search->n_stale < STALE_MAX) {
            search->stale[search->n_stale++] = first_leaf;
        }
        return CN_OK;
    }
    // The page stays pinned while its children are searched; each entry is read under a short shared latch.
    CN_TRY(sm_fix(map, pref, false, 0, BUF_PIN, &frame));
    uint64_t span = span_of(search->height, depth + 1);
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && search->found == UINT64_MAX; i++) {
        buf_frame *latched = sm_again(map, frame, BUF_SHARED);
        const uint8_t *page = buf_data(latched);
        bool more = i < rd_u16(page + HDR_N_ENTRIES_AT);
        struct fmt_sm_index_entry entry = more ? entry_get(page, i) : (struct fmt_sm_index_entry){0};
        buf_unfix(map->pool, latched, BUF_SHARED);
        if (!more) break;
        uint64_t child_lo = first_leaf + i * span, child_hi = child_lo + span;
        if (child_hi <= low || child_lo >= high || entry.free_hint < search->need) continue;
        status = search_page(map, search, entry.child, depth + 1, child_lo, low, high, entry.free_hint);
    }
    buf_unfix(map->pool, frame, BUF_PIN);
    return status;
}

static cn_status sm_search(struct sm *map, struct sm_search *search)
{
    os_mutex_lock(&map->mutex);
    fmt_pref root = map->root;
    search->height = map->height;
    uint64_t leaves = leaves_for(map, map->file_pages), cursor = map->cursor < leaves ? map->cursor : 0;
    os_mutex_unlock(&map->mutex);
    if (root.page_id == 0) return CN_OK;
    CN_TRY(search_page(map, search, root, 0, 0, cursor, leaves, LEAF_PAGES));
    if (search->found == UINT64_MAX && cursor > 0) CN_TRY(search_page(map, search, root, 0, 0, 0, cursor, LEAF_PAGES));
    return CN_OK;
}

/* Lowers the hints that a pass found too high, where that needs no copy. A failure leaves them high, which is
 * allowed. */
static void sm_lower_stale(struct sm *map, const struct sm_search *search)
{
    for (uint32_t i = 0; i < search->n_stale; i++)
        (void)sm_current(map, nullptr, search->stale[i], MODE_LOWER, 0, 0, nullptr);
}

static cn_status grow_refused(struct sm_edit *edit, cn_status status, const char *what, uint64_t bytes)
{
    char message[128];
    snprintf(message, sizeof message, "%s %llu bytes", what, (unsigned long long)bytes);
    return base_error_set(&edit->error, status, 0, message);
}

/* The first leaves of a new database and, when there is more than one leaf, the index page above them, all from the
 * first page on. */
static cn_status sm_layout(struct sm *map, uint64_t target)
{
    uint64_t leaves = leaves_for(map, target), first = map->first_page;
    CN_ASSERT(leaves >= 1 && leaves <= LAYOUT_LEAVES_MAX);
    uint32_t used = (uint32_t)leaves + (leaves > 1);
    buf_frame *index = nullptr;
    if (leaves > 1) CN_TRY(buf_new(map->pool, map->slot, first + leaves, FMT_PAGE_SM_INDEX, 0, &index));
    for (uint64_t leaf_no = 0; leaf_no < leaves; leaf_no++) {
        buf_frame *frame = nullptr;
        cn_status status = buf_new(map->pool, map->slot, first + leaf_no, FMT_PAGE_SM_LEAF, 0, &frame);
        if (status != CN_OK) {
            if (index != nullptr) buf_unfix(map->pool, index, BUF_EXCLUSIVE);
            return status;
        }
        uint8_t *leaf = buf_data(frame);
        leaf_init(leaf);
        uint64_t start = leaf_no * LEAF_PAGES, end = start + LEAF_PAGES;
        uint64_t taken_end = first + used < end ? first + used : end;
        if (start < taken_end) leaf_mark(leaf, 0, (uint32_t)(taken_end - start), true);
        if (index != nullptr) entry_put(buf_data(index), (uint32_t)leaf_no, frame_pref(frame), leaf_free(leaf));
        if (leaves == 1) map->root = frame_pref(frame);
        buf_unfix(map->pool, frame, BUF_EXCLUSIVE);
    }
    os_mutex_lock(&map->mutex);
    if (index != nullptr) map->root = frame_pref(index);
    map->height = leaves > 1 ? 2 : 1;
    map->free_pages = target - first - used;
    map->file_pages = target;
    map->maint_reserve = maint_for(target);
    os_mutex_unlock(&map->mutex);
    if (index != nullptr) buf_unfix(map->pool, index, BUF_EXCLUSIVE);
    return CN_OK;
}

/* Links leaf_no, the next one, under run, the latched rightmost path of the index levels (depths 0 to height - 2), and
 * replaces that path with the path of leaf_no. Its pages, and the copies of old index pages, come from leaf_no's own
 * range. */
static cn_status sm_attach(struct sm *map, struct sm_edit *edit, uint64_t leaf_no, uint64_t target, struct sm_path *run)
{
    uint32_t hgt = run->height, grown = leaf_no == span_of(hgt, 0) ? hgt + 1u : hgt;
    CN_ASSERT(grown >= 1 && grown <= HEIGHT_MAX);
    uint32_t shift = grown - hgt;
    uint64_t epoch = epoch_of(map);
    // E, the deepest page that already covers m, gains an entry. Pages below it are new, and pages above it change.
    int32_t deepest = -1;
    for (uint32_t nd = shift; nd + 1 < grown; nd++)
        if (leaf_no / span_of(grown, nd) == (leaf_no - 1) / span_of(grown, nd)) deepest = (int32_t)nd;
    uint64_t next = leaf_no * LEAF_PAGES;
    buf_frame *leaf_frame = nullptr, *made[HEIGHT_MAX] = {0}, *now[HEIGHT_MAX] = {0};
    uint64_t freed[HEIGHT_MAX] = {0}, freed_gen[HEIGHT_MAX] = {0};
    cn_status status = buf_new(map->pool, map->slot, next++, FMT_PAGE_SM_LEAF, 0, &leaf_frame);
    for (uint32_t nd = 0; nd + 1 < grown && status == CN_OK; nd++) {
        bool existing = (int32_t)nd <= deepest;
        if (!existing) {
            status = buf_new(map->pool, map->slot, next++, FMT_PAGE_SM_INDEX, 0, &made[nd]);
            now[nd] = made[nd];
        } else if (run->pref[nd - shift].write_gen < epoch) {
            status = buf_cow(map->pool, run->frame[nd - shift], next++, &made[nd]);
            now[nd] = made[nd];
            freed[nd] = run->pref[nd - shift].page_id;
            freed_gen[nd] = run->pref[nd - shift].write_gen;
        } else {
            now[nd] = run->frame[nd - shift];
        }
    }
    if (status != CN_OK) {
        if (leaf_frame != nullptr) buf_unfix(map->pool, leaf_frame, BUF_EXCLUSIVE);
        for (uint32_t nd = 0; nd < HEIGHT_MAX; nd++)
            if (made[nd] != nullptr) buf_unfix(map->pool, made[nd], BUF_EXCLUSIVE);
        return status;
    }
    uint32_t used = (uint32_t)(next - leaf_no * LEAF_PAGES);
    CN_ASSERT(next <= target);
    uint8_t *leaf = buf_data(leaf_frame);
    leaf_init(leaf);
    leaf_mark(leaf, 0, used, true);
    // Bottom-up: the new chain, then the new entry of E, then the references and hints of E's ancestors.
    fmt_pref child = frame_pref(leaf_frame);
    uint32_t hint = leaf_free(leaf);
    for (uint32_t nd = grown - 1; nd-- > 0;) {
        uint8_t *page = buf_data(now[nd]);
        uint32_t entry = (uint32_t)(leaf_no / span_of(grown, nd + 1) % INDEX_ENTRIES);
        if (shift == 1 && nd == 0) {
            // The new root: the old root comes first, and its hint is its own largest one.
            const uint8_t *old = buf_data(run->frame[0]);
            entry_put(page, 0, run->pref[0], hgt == 1 ? leaf_free(old) : index_max_hint(old));
        }
        struct fmt_sm_index_entry was = {0};
        if ((int32_t)nd <= deepest && entry < rd_u16(page + HDR_N_ENTRIES_AT)) was = entry_get(page, entry);
        entry_put(page, entry, child, hint > was.free_hint ? hint : was.free_hint);
        if (made[nd] == nullptr) buf_mark_dirty(map->pool, now[nd]);
        child = frame_pref(now[nd]);
        hint = index_max_hint(page);
    }
    uint64_t end = (leaf_no + 1) * LEAF_PAGES < target ? (leaf_no + 1) * LEAF_PAGES : target;
    os_mutex_lock(&map->mutex);
    map->root = child;
    map->height = (uint8_t)grown;
    map->free_pages += end - leaf_no * LEAF_PAGES - used;
    map->file_pages = end;
    map->maint_reserve = maint_for(end);
    os_mutex_unlock(&map->mutex);
    for (uint32_t nd = 0; nd < HEIGHT_MAX; nd++)
        if (freed[nd] != 0) sm_free(edit, freed[nd], 1, freed_gen[nd]);
    edit->changed = true;
    buf_unfix(map->pool, leaf_frame, BUF_EXCLUSIVE);
    // The path of leaf_no replaces the old one. Old pages that were copied go, and so does the old root under a new
    // root.
    struct sm_path next_path = {.height = (uint8_t)grown, .levels = (uint8_t)(grown - 1)};
    for (uint32_t nd = 0; nd + 1 < grown; nd++) {
        next_path.frame[nd] = now[nd];
        next_path.pref[nd] = frame_pref(now[nd]);
    }
    for (uint32_t depth = 0; depth < run->levels; depth++) {
        bool kept = false;
        for (uint32_t nd = 0; nd + 1 < grown; nd++) kept |= now[nd] == run->frame[depth];
        if (!kept) buf_unfix(map->pool, run->frame[depth], BUF_EXCLUSIVE);
    }
    *run = next_path;
    return CN_OK;
}

static uint64_t growth_target(const struct sm *map, uint64_t need, uint64_t current_pages)
{
    uint64_t fpage = map->file_pages, step = fpage / 16;
    step = step < GROWTH_MIN ? GROWTH_MIN : step > GROWTH_MAX ? GROWTH_MAX : step;
    step = step < need + ATTACH_ROOM ? need + ATTACH_ROOM : step;
    uint64_t target = fpage + step;
    if (map->root.page_id == 0 && target < map->first_page + LAYOUT_LEAVES_MAX + need + ATTACH_ROOM)
        target = map->first_page + LAYOUT_LEAVES_MAX + need + ATTACH_ROOM;
    // Never shrink: a crash may have left the file larger than the root says.
    target = target < current_pages ? current_pages : target;
    target = target > map->max_pages ? map->max_pages : target;
    // A last leaf with fewer than ATTACH_ROOM pages could not hold the pages that link it.
    uint64_t rem = target % LEAF_PAGES;
    if (rem != 0 && rem < ATTACH_ROOM) target = target - rem > fpage ? target - rem : target + ATTACH_ROOM - rem;
    return target > map->max_pages ? map->max_pages : target;
}

/* Rule 6, under the shape latch with the rightmost index path pinned: the file grows by one step and the map covers it.
 * A refusal changes nothing, and the file is never made smaller. */
static cn_status sm_grow(struct sm *map, struct sm_edit *edit, uint32_t need)
{
    for (;;) {
        struct sm_path run = {0};
        os_mutex_lock(&map->mutex);
        uint64_t leaves = map->root.page_id == 0 ? 0 : leaves_for(map, map->file_pages);
        uint32_t skip_leaf = map->height > 1;
        os_mutex_unlock(&map->mutex);
        // A root that is a leaf is pinned too, because a new root takes its hint.
        if (leaves > 0) CN_TRY(path_pin(map, leaves - 1, skip_leaf, &run));
        shape_lock(map);
        os_mutex_lock(&map->mutex);
        bool same = (map->root.page_id == 0 ? 0 : leaves_for(map, map->file_pages)) == leaves;
        os_mutex_unlock(&map->mutex);
        if (!same || (leaves > 0 && !path_latch(map, &run))) {
            if (same) {
                shape_unlock(map);
                continue;
            }
            path_drop(map, &run, BUF_PIN);
            shape_unlock(map);
            return CN_OK; // another edit grew the file meanwhile
        }
        uint64_t bytes = 0;
        cn_status status = os_file_size(map->file, &bytes);
        if (status != CN_OK) status = grow_refused(edit, status, "reading the size of the database file of", 0);
        uint64_t target = 0;
        if (status == CN_OK) {
            target = growth_target(map, need, bytes / FMT_PAGE_SIZE);
            if (target <= map->file_pages)
                status = grow_refused(edit, CN_ERR_DISK_FULL, "the database file reached its size limit of",
                                      map->max_pages * FMT_PAGE_SIZE);
        }
        if (status == CN_OK && target * FMT_PAGE_SIZE > bytes) {
            status = map->resize_temp != nullptr ? map->resize_temp(map->temp, map->file, target * FMT_PAGE_SIZE)
                                                 : os_file_resize(map->file, target * FMT_PAGE_SIZE);
            if (status != CN_OK)
                status = grow_refused(edit, status, "growing the database file failed at", target * FMT_PAGE_SIZE);
        }
        if (status == CN_OK && leaves == 0) {
            status = sm_layout(map, target);
        } else if (status == CN_OK) {
            // The range of the old last leaf comes first: its pages past the end of the file were clear bits all along.
            os_mutex_lock(&map->mutex);
            uint64_t end = leaves * LEAF_PAGES < target ? leaves * LEAF_PAGES : target;
            if (end > map->file_pages) {
                map->free_pages += end - map->file_pages;
                map->file_pages = end;
                map->maint_reserve = maint_for(end);
            }
            os_mutex_unlock(&map->mutex);
            for (uint64_t leaf_no = leaves; leaf_no < leaves_for(map, target) && status == CN_OK; leaf_no++)
                status = sm_attach(map, edit, leaf_no, target, &run);
        }
        path_drop(map, &run, BUF_EXCLUSIVE);
        shape_unlock(map);
        if (status != CN_ERR_NO_FRAME) return status;
        buf_clean_step(map->pool, 16); // so the retry finds a frame
    }
}

cn_status sm_reserve_pages(struct sm *map, struct sm_edit *edit, uint32_t n, enum sm_class cls)
{
    CN_ASSERT(edit->slot == 0 && edit->alloc_leaf == nullptr && n >= 1 && n <= SM_RESERVE_MAX);
    edit->cls = cls;
    edit->map = map;
    for (;;) {
        os_mutex_lock(&map->mutex);
        bool room = map->root.page_id != 0 && map->free_pages >= map->reserved + floor_of(map, cls) + n;
        os_mutex_unlock(&map->mutex);
        struct sm_search search = {.need = n, .found = UINT64_MAX};
        if (room) CN_TRY(sm_search(map, &search));
        sm_lower_stale(map, &search);
        if (search.found == UINT64_MAX) {
            CN_TRY(sm_grow(map, edit, n));
            continue;
        }
        cn_status status = sm_current(map, edit, search.found, MODE_RESERVE, n, 0, &edit->alloc_leaf);
        if (status == CN_ERR_NOT_FOUND) continue;
        if (status != CN_OK) {
            sm_unreserve_pages(map, edit);
            return status;
        }
        edit->alloc_index = search.found;
        os_mutex_lock(&map->mutex);
        map->cursor = search.found;
        os_mutex_unlock(&map->mutex);
        return CN_OK;
    }
}

void sm_unreserve_pages(struct sm *map, struct sm_edit *edit)
{
    os_mutex_lock(&map->mutex);
    if (edit->slot != 0) {
        map->reserved -= map->slots[edit->slot - 1].pages;
        map->slots[edit->slot - 1].kind = SLOT_FREE;
    }
    if (edit->target_slot != 0) {
        map->reserved -= edit->claim_pages;
        map->slots[edit->target_slot - 1].kind = SLOT_FREE;
    }
    os_mutex_unlock(&map->mutex);
    if (edit->alloc_leaf != nullptr) buf_unfix(map->pool, edit->alloc_leaf, BUF_PIN);
    if (edit->target_leaf != nullptr) buf_unfix(map->pool, edit->target_leaf, BUF_PIN);
    edit->alloc_leaf = edit->target_leaf = nullptr;
    edit->alloc_index = edit->target_index = edit->claim_first = 0;
    edit->claim_pages = edit->reserved = edit->slot = edit->target_slot = 0;
    edit->changed = false;
}

uint64_t sm_alloc(struct sm *map, struct sm_edit *edit, uint64_t near_hint)
{
    CN_ASSERT(edit->reserved > 0 && edit->alloc_leaf != nullptr);
    uint64_t start = edit->alloc_index * LEAF_PAGES;
    buf_frame *frame = sm_again(map, edit->alloc_leaf, BUF_EXCLUSIVE);
    uint8_t *leaf = buf_data(frame);
    os_mutex_lock(&map->mutex);
    uint64_t file_pages = map->file_pages;
    os_mutex_unlock(&map->mutex);
    uint32_t from = near_hint >= start && near_hint - start < LEAF_PAGES ? (uint32_t)(near_hint - start) : 0;
    uint64_t page = UINT64_MAX;
    for (uint32_t pass = 0; pass < 2 && page == UINT64_MAX; pass++) {
        for (uint32_t i = leaf_next_clear(leaf, pass == 0 ? from : 0); i < LEAF_PAGES && start + i < file_pages;
             i = leaf_next_clear(leaf, i + 1)) {
            if (!page_claimed(map, start + i)) {
                page = start + i;
                break;
            }
        }
    }
    CN_ASSERT(page != UINT64_MAX); // the reservation held these pages for this edit
    leaf_mark(leaf, (uint32_t)(page - start), 1, true);
    buf_mark_dirty(map->pool, frame);
    buf_unfix(map->pool, frame, BUF_EXCLUSIVE);
    os_mutex_lock(&map->mutex);
    map->free_pages--;
    reservation_use(map, edit, 1);
    os_mutex_unlock(&map->mutex);
    edit->changed = true;
    return page;
}

void sm_unalloc(struct sm *map, struct sm_edit *edit, uint64_t page)
{
    uint64_t start = edit->alloc_index * LEAF_PAGES;
    CN_ASSERT(edit->alloc_leaf != nullptr && page >= start && page - start < LEAF_PAGES);
    buf_frame *frame = sm_again(map, edit->alloc_leaf, BUF_EXCLUSIVE);
    leaf_mark(buf_data(frame), (uint32_t)(page - start), 1, false);
    buf_mark_dirty(map->pool, frame);
    buf_unfix(map->pool, frame, BUF_EXCLUSIVE);
    os_mutex_lock(&map->mutex);
    map->free_pages++;
    map->reserved++;
    map->slots[edit->slot - 1].pages++;
    edit->reserved++;
    os_mutex_unlock(&map->mutex);
}

static void pending_add(struct sm_edit *edit, const struct fmt_freed_row *row)
{
    CN_ASSERT(edit->n_pending < SM_PENDING_MAX && edit->map != nullptr);
    edit->pending[edit->n_pending++] = *row;
    atomic_fetch_add_explicit(&edit->map->frees_held, 1, memory_order_relaxed);
}

void sm_free(struct sm_edit *edit, uint64_t first_page, uint64_t n_pages, uint64_t write_gen)
{
    while (n_pages > 0) {
        uint64_t room = LEAF_PAGES - first_page % LEAF_PAGES, n = n_pages < room ? n_pages : room;
        struct fmt_freed_row *last = edit->n_pending > 0 ? &edit->pending[edit->n_pending - 1] : nullptr;
        bool merge = last != nullptr && last->kind == FMT_FREED_RUN &&
                     last->start_page / LEAF_PAGES == first_page / LEAF_PAGES &&
                     (last->start_page + last->n_pages == first_page || first_page + n == last->start_page);
        if (merge) {
            last->start_page = last->start_page < first_page ? last->start_page : first_page;
            last->n_pages += n;
            last->write_gen = last->write_gen < write_gen ? last->write_gen : write_gen;
        } else {
            pending_add(edit,
                        &(struct fmt_freed_row){
                            .write_gen = write_gen, .start_page = first_page, .n_pages = n, .kind = FMT_FREED_RUN});
        }
        first_page += n;
        n_pages -= n;
    }
}

/* A view that can reach a large value reached it through its entry, which was installed after its root page was
 * written. */
void sm_free_lob(struct sm_edit *edit, const struct fmt_lob *lob)
{
    pending_add(edit, &(struct fmt_freed_row){.lob = *lob, .write_gen = lob->root.write_gen, .kind = FMT_FREED_LOB});
}

uint32_t sm_pending_count(const struct sm_edit *edit)
{
    return edit->n_pending;
}

uint32_t sm_pending_take(struct sm_edit *edit, struct fmt_freed_row *out, uint32_t max)
{
    uint32_t n = edit->n_pending < max ? edit->n_pending : max;
    memcpy(out, edit->pending, n * sizeof *out);
    memmove(edit->pending, edit->pending + n, (edit->n_pending - n) * sizeof *out);
    edit->n_pending -= n;
    if (n != 0) atomic_fetch_sub_explicit(&edit->map->frees_held, n, memory_order_relaxed);
    return n;
}

uint64_t sm_frees_held(const struct sm *map)
{
    return atomic_load_explicit(&map->frees_held, memory_order_acquire);
}

cn_status sm_pin_leaf(struct sm *map, struct sm_edit *edit, uint64_t page)
{
    CN_ASSERT(edit->alloc_leaf != nullptr && (edit->target_slot == 0) == (edit->target_leaf == nullptr));
    if (edit->target_leaf != nullptr) {
        if (edit->target_index == page / LEAF_PAGES) return CN_OK;
        os_mutex_lock(&map->mutex);
        CN_ASSERT(map->slots[edit->target_slot - 1].kind == SLOT_TARGET);
        map->slots[edit->target_slot - 1].kind = SLOT_FREE;
        os_mutex_unlock(&map->mutex);
        buf_unfix(map->pool, edit->target_leaf, BUF_PIN);
        edit->target_leaf = nullptr;
        edit->target_slot = 0;
    }
    CN_TRY(sm_current(map, edit, page / LEAF_PAGES, MODE_TARGET, 0, 0, &edit->target_leaf));
    edit->target_index = page / LEAF_PAGES;
    return CN_OK;
}

cn_status sm_claim_run(struct sm *map, struct sm_edit *edit, uint32_t n_pages, uint64_t *first_page)
{
    CN_ASSERT(edit->alloc_leaf != nullptr && edit->target_slot == 0 && n_pages >= 1 && n_pages <= ATTACH_ROOM * 4);
    *first_page = 0;
    for (;;) {
        os_mutex_lock(&map->mutex);
        bool room = map->free_pages >= map->reserved + floor_of(map, (enum sm_class)edit->cls) + n_pages;
        os_mutex_unlock(&map->mutex);
        struct sm_search search = {.need = n_pages, .contiguous = true, .found = UINT64_MAX};
        if (room) CN_TRY(sm_search(map, &search));
        sm_lower_stale(map, &search);
        if (search.found == UINT64_MAX) {
            CN_TRY(sm_grow(map, edit, n_pages));
            continue;
        }
        cn_status status =
            sm_current(map, edit, search.found, MODE_CLAIM, n_pages, search.found_first, &edit->target_leaf);
        if (status == CN_ERR_NOT_FOUND) continue;
        if (status != CN_OK) {
            sm_claim_drop(map, edit);
            return status;
        }
        edit->target_index = search.found;
        *first_page = search.found_first;
        return CN_OK;
    }
}

void sm_claim_commit(struct sm *map, struct sm_edit *edit)
{
    CN_ASSERT(edit->claim_pages > 0 && edit->target_leaf != nullptr);
    buf_frame *frame = sm_again(map, edit->target_leaf, BUF_EXCLUSIVE);
    leaf_mark(buf_data(frame), (uint32_t)(edit->claim_first - edit->target_index * LEAF_PAGES), edit->claim_pages,
              true);
    buf_mark_dirty(map->pool, frame);
    buf_unfix(map->pool, frame, BUF_EXCLUSIVE);
    os_mutex_lock(&map->mutex);
    map->free_pages -= edit->claim_pages;
    map->reserved -= edit->claim_pages;
    map->slots[edit->target_slot - 1].kind = SLOT_TARGET;
    os_mutex_unlock(&map->mutex);
    edit->claim_pages = 0;
    edit->changed = true;
}

void sm_claim_drop(struct sm *map, struct sm_edit *edit)
{
    if (edit->claim_pages == 0) return;
    os_mutex_lock(&map->mutex);
    map->reserved -= edit->claim_pages;
    map->slots[edit->target_slot - 1].kind = SLOT_TARGET;
    os_mutex_unlock(&map->mutex);
    edit->claim_pages = 0;
}

void sm_clear_run(struct sm *map, struct sm_edit *edit, uint64_t first_page, uint64_t n_pages)
{
    uint64_t start = edit->target_index * LEAF_PAGES;
    CN_ASSERT(edit->target_leaf != nullptr && first_page >= start && n_pages >= 1 &&
              n_pages <= LEAF_PAGES - (first_page - start));
    buf_frame *frame = sm_again(map, edit->target_leaf, BUF_EXCLUSIVE);
    leaf_mark(buf_data(frame), (uint32_t)(first_page - start), (uint32_t)n_pages, false);
    buf_mark_dirty(map->pool, frame);
    buf_unfix(map->pool, frame, BUF_EXCLUSIVE);
    os_mutex_lock(&map->mutex);
    map->free_pages += n_pages;
    os_mutex_unlock(&map->mutex);
    edit->changed = true;
}
