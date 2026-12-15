/* The array (paged radix tree and in-grant slabs), its park, the bitmap over it, and the stack and queue on it. */
#include "pc_internal.h"

#include <string.h>

static uint32_t pc_tree(const struct pc_arr *arr)
{
    return (uint32_t)arr->id;
}

uint64_t pc_per_leaf(uint32_t elem)
{
    return PC_DATA_BYTES / elem;
}

uint64_t pc_capacity(uint8_t height, uint32_t elem)
{
    uint64_t cap = pc_per_leaf(elem);
    for (uint32_t i = 0; i < height; i++) cap = cap > UINT64_MAX / PC_FANOUT ? UINT64_MAX : cap * PC_FANOUT;
    return cap;
}

/* The leaves a tree of the height holds. */
static uint64_t pc_leaves(uint8_t height)
{
    uint64_t cap = 1;
    for (uint32_t i = 0; i < height; i++) cap = cap > UINT64_MAX / PC_FANOUT ? UINT64_MAX : cap * PC_FANOUT;
    return cap;
}

/* The fanout of level lvl's digit for a leaf number. */
static uint64_t pc_digit(uint64_t leaf_no, uint32_t lvl)
{
    for (uint32_t i = 0; i < lvl; i++) leaf_no /= PC_FANOUT;
    return leaf_no % PC_FANOUT;
}

cn_status pc_fix(struct pc_arr *arr, uint64_t page, uint8_t type, enum buf_mode mode, buf_frame **out)
{
    *out = nullptr;
    cn_status status =
        buf_fix(arr->ctx->pool, tmp_space_slot(arr->ctx->temp), (fmt_pref){page, 0}, type, pc_tree(arr), mode, out);
    if (status == CN_ERR_CORRUPT_PAGE || status == CN_ERR_CORRUPT_TRUNCATED) status = CN_ERR_CORRUPT_TEMP;
    if (status != CN_OK) return base_error_set(arr->ctx->error, status, 0, "temp read failed");
    /* buf checks only the CRC and page id of temp pages: the type, the tree id, and an inner page's trailing id are
     * checked here, as on every fix. */
    const uint8_t *data = buf_data(*out);
    bool ok = data[4] == type && base_le64(data + FMT_PAGE_SIZE - 8) == arr->id;
    uint32_t tree = (uint32_t)data[24] | (uint32_t)data[25] << 8 | (uint32_t)data[26] << 16 | (uint32_t)data[27] << 24;
    ok = ok && tree == pc_tree(arr);
    if (!ok) {
        buf_unfix(arr->ctx->pool, *out, mode);
        *out = nullptr;
        return base_error_set(arr->ctx->error, CN_ERR_CORRUPT_TEMP, 0, "temp page of another container");
    }
    return CN_OK;
}

/* SPILL, when the container moves from its slabs to temp pages: the slabs it held in RAM and its account's grant. The execution id
 * is the error record's address, as in the statement's STMT_END. */
static void pc_spill_event(const struct pc_arr *arr)
{
    const struct run_ctx *ctx = arr->ctx;
    if (ctx->events == nullptr) return;
    struct base_event event = {
        .version = 1,
        .kind = BASE_EVENT_SPILL,
        .exec_id = (uint64_t)(uintptr_t)ctx->error,
        .time_ns = os_now_monotonic_ns(),
        .counters = {(uint64_t)arr->n_slabs * MEM_SLAB_BYTES,
                     (uint64_t)mem_grant_of(ctx->runtime, ctx->account) * MEM_SLAB_BYTES},
    };
    base_event_emit(ctx->events, &event);
}

/* A new extent: its header links the extent before it. A failed header frees the extent again. */
static cn_status pc_extent_new(struct pc_arr *arr)
{
    uint64_t first = 0;
    CN_TRY(tmp_pages_alloc(arr->ctx, PC_EXTENT_PAGES, &first));
    buf_frame *frame = nullptr;
    cn_status status =
        buf_new(arr->ctx->pool, tmp_space_slot(arr->ctx->temp), first, FMT_PAGE_TEMP_DATA, pc_tree(arr), &frame);
    if (status != CN_OK) {
        tmp_pages_free(arr->ctx, first, PC_EXTENT_PAGES);
        return base_error_set(arr->ctx->error, status, 0, "temp write failed");
    }
    base_put_le64(buf_data(frame) + FMT_PAGE_HDR_BYTES, arr->last_plus1);
    base_put_le64(buf_data(frame) + FMT_PAGE_SIZE - 8, arr->id);
    buf_unfix(arr->ctx->pool, frame, BUF_EXCLUSIVE);
    arr->last_plus1 = first + 1;
    arr->cur_used = 1;
    return CN_OK;
}

cn_status pc_page_new(struct pc_arr *arr, uint8_t type, uint64_t *page)
{
    if (arr->last_plus1 == 0 || arr->cur_used == PC_EXTENT_PAGES) CN_TRY(pc_extent_new(arr));
    *page = arr->last_plus1 - 1 + arr->cur_used;
    arr->cur_used++;
    buf_frame *frame = nullptr;
    cn_status status = buf_new(arr->ctx->pool, tmp_space_slot(arr->ctx->temp), *page, type, pc_tree(arr), &frame);
    if (status != CN_OK) return base_error_set(arr->ctx->error, status, 0, "temp write failed");
    base_put_le64(buf_data(frame) + FMT_PAGE_SIZE - 8, arr->id);
    buf_unfix(arr->ctx->pool, frame, BUF_EXCLUSIVE);
    return CN_OK;
}

cn_status pc_entry_read(struct pc_arr *arr, uint64_t node, uint32_t slot, uint64_t *value)
{
    buf_frame *frame = nullptr;
    CN_TRY(pc_fix(arr, node, FMT_PAGE_TEMP_INDEX, BUF_SHARED, &frame));
    *value = base_le64(buf_data(frame) + FMT_PAGE_HDR_BYTES + 8 * (size_t)slot);
    buf_unfix(arr->ctx->pool, frame, BUF_SHARED);
    return CN_OK;
}

cn_status pc_entry_write(struct pc_arr *arr, uint64_t node, uint32_t slot, uint64_t value)
{
    buf_frame *frame = nullptr;
    CN_TRY(pc_fix(arr, node, FMT_PAGE_TEMP_INDEX, BUF_EXCLUSIVE, &frame));
    base_put_le64(buf_data(frame) + FMT_PAGE_HDR_BYTES + 8 * (size_t)slot, value);
    buf_mark_dirty(arr->ctx->pool, frame);
    buf_unfix(arr->ctx->pool, frame, BUF_EXCLUSIVE);
    return CN_OK;
}

/* Walks the chain of extents from the newest and frees each. Errors are not written to the caller's error object. */
void pc_free_extents(struct pc_arr *arr)
{
    struct run_ctx *saved = arr->ctx;
    struct run_ctx quiet = *saved;
    quiet.error = nullptr;
    arr->ctx = &quiet;
    uint64_t last = arr->last_plus1;
    while (last != 0) {
        uint64_t first = last - 1;
        buf_frame *frame = nullptr;
        uint64_t prev = 0;
        bool read = pc_fix(arr, first, FMT_PAGE_TEMP_DATA, BUF_SHARED, &frame) == CN_OK;
        if (read) {
            prev = base_le64(buf_data(frame) + FMT_PAGE_HDR_BYTES);
            buf_unfix(arr->ctx->pool, frame, BUF_SHARED);
        }
        tmp_pages_free(arr->ctx, first, PC_EXTENT_PAGES);
        last = read ? prev : 0;
    }
    arr->last_plus1 = 0;
    arr->cur_used = 0;
    arr->ctx = saved;
}

/* The page of leaf leaf_no, or false when it or a page on its path is absent. */
static cn_status pc_leaf_find(struct pc_arr *arr, uint64_t leaf_no, uint64_t *leaf, bool *found)
{
    *found = false;
    if (arr->root == 0 || leaf_no >= pc_leaves(arr->height)) return CN_OK;
    uint64_t node = arr->root;
    for (uint32_t lvl = arr->height; lvl > 0; lvl--) {
        uint64_t value = 0;
        CN_TRY(pc_entry_read(arr, node, (uint32_t)pc_digit(leaf_no, lvl - 1), &value));
        if (value == 0) return CN_OK;
        node = value - 1;
    }
    *leaf = node;
    *found = true;
    return CN_OK;
}

/* Grows the tree until it holds leaf_no, then descends, making each missing page before its parent is written. New
 * pages read as holes, and the root and the height change last, so a failed call leaves the contents as they were. */
static cn_status pc_leaf_make(struct pc_arr *arr, uint64_t leaf_no, uint64_t *leaf)
{
    uint64_t root = arr->root;
    uint8_t height = arr->height;
    while (leaf_no >= pc_leaves(height)) {
        CN_ASSERT(height < PC_HEIGHT_MAX);
        uint64_t top = 0;
        CN_TRY(pc_page_new(arr, FMT_PAGE_TEMP_INDEX, &top));
        if (root != 0) CN_TRY(pc_entry_write(arr, top, 0, root + 1));
        root = top;
        height++;
    }
    if (root == 0) CN_TRY(pc_page_new(arr, height == 0 ? FMT_PAGE_TEMP_DATA : FMT_PAGE_TEMP_INDEX, &root));
    uint64_t node = root;
    for (uint32_t lvl = height; lvl > 0; lvl--) {
        uint32_t digit = (uint32_t)pc_digit(leaf_no, lvl - 1);
        uint64_t value = 0;
        CN_TRY(pc_entry_read(arr, node, digit, &value));
        if (value == 0) {
            uint64_t child = 0;
            CN_TRY(pc_page_new(arr, lvl == 1 ? FMT_PAGE_TEMP_DATA : FMT_PAGE_TEMP_INDEX, &child));
            CN_TRY(pc_entry_write(arr, node, digit, child + 1));
            value = child + 1;
        }
        node = value - 1;
    }
    arr->root = root;
    arr->height = height;
    *leaf = node;
    return CN_OK;
}

static cn_status pc_paged_read_run(struct pc_arr *arr, uint64_t first, uint64_t n, uint8_t *dst)
{
    uint64_t per = pc_per_leaf(arr->elem);
    while (n > 0) {
        uint64_t off = first % per;
        uint64_t take = per - off < n ? per - off : n;
        uint64_t leaf = 0;
        bool found = false;
        CN_TRY(pc_leaf_find(arr, first / per, &leaf, &found));
        if (!found) {
            memset(dst, 0, take * arr->elem);
        } else {
            buf_frame *frame = nullptr;
            CN_TRY(pc_fix(arr, leaf, FMT_PAGE_TEMP_DATA, BUF_SHARED, &frame));
            memcpy(dst, buf_data(frame) + FMT_PAGE_HDR_BYTES + off * arr->elem, take * arr->elem);
            buf_unfix(arr->ctx->pool, frame, BUF_SHARED);
        }
        dst += take * arr->elem;
        first += take;
        n -= take;
    }
    return CN_OK;
}

static cn_status pc_paged_write_run(struct pc_arr *arr, uint64_t first, uint64_t n, const uint8_t *src)
{
    uint64_t per = pc_per_leaf(arr->elem);
    while (n > 0) {
        uint64_t off = first % per;
        uint64_t take = per - off < n ? per - off : n;
        uint64_t leaf = 0;
        CN_TRY(pc_leaf_make(arr, first / per, &leaf));
        buf_frame *frame = nullptr;
        CN_TRY(pc_fix(arr, leaf, FMT_PAGE_TEMP_DATA, BUF_EXCLUSIVE, &frame));
        memcpy(buf_data(frame) + FMT_PAGE_HDR_BYTES + off * arr->elem, src, take * arr->elem);
        buf_mark_dirty(arr->ctx->pool, frame);
        buf_unfix(arr->ctx->pool, frame, BUF_EXCLUSIVE);
        src += take * arr->elem;
        first += take;
        n -= take;
        if (first > arr->size) arr->size = first;
    }
    return CN_OK;
}

cn_status pc_paged_get(struct pc_arr *arr, uint64_t index, void *dst)
{
    return pc_paged_read_run(arr, index, 1, dst);
}

cn_status pc_paged_set(struct pc_arr *arr, uint64_t index, const void *src)
{
    return pc_paged_write_run(arr, index, 1, src);
}

static mem_slab *pc_dir(struct pc_arr *arr)
{
    return (mem_slab *)arr->dir.ptr;
}

static uint8_t *pc_in_grant_elem(struct pc_arr *arr, uint64_t index)
{
    mem_slab slab = pc_dir(arr)[index / arr->per_slab];
    return (uint8_t *)slab.ptr + (index % arr->per_slab) * arr->elem;
}

static bool pc_fits_in_grant(const struct pc_arr *arr, uint64_t index)
{
    return arr->in_grant && index / arr->per_slab < arr->n_slabs;
}

/* One slab of the account: from its unused grant first; when the grant is spent, the shortfall is granted, once, for
 * the slabs still wanted (still counts this one). */
static bool pc_slab_take(struct pc_arr *arr, mem_slab *out, uint32_t still)
{
    struct run_ctx *ctx = arr->ctx;
    cn_status status = mem_slab_get(ctx->runtime, ctx->account, out);
    if (status == CN_ERR_NO_GRANT) {
        if (!mem_grant_grow(ctx->runtime, ctx->account, still)) return false;
        status = mem_slab_get(ctx->runtime, ctx->account, out);
    }
    return status == CN_OK;
}

/* Takes the directory and n data slabs, zeroed. False, with nothing held, when they cannot be had. */
static bool pc_take_slabs(struct pc_arr *arr, uint32_t n)
{
    if (n > PC_SLAB_ELEMS_MAX || !pc_slab_take(arr, &arr->dir, n + 1)) return false;
    memset(arr->dir.ptr, 0, MEM_SLAB_BYTES);
    for (uint32_t i = 0; i < n; i++) {
        mem_slab slab = {nullptr};
        if (!pc_slab_take(arr, &slab, n - i)) {
            for (uint32_t j = 0; j < i; j++) mem_slab_put(arr->ctx->runtime, arr->ctx->account, pc_dir(arr)[j]);
            mem_slab_put(arr->ctx->runtime, arr->ctx->account, arr->dir);
            arr->dir = (mem_slab){nullptr};
            return false;
        }
        memset(slab.ptr, 0, MEM_SLAB_BYTES);
        pc_dir(arr)[i] = slab;
    }
    arr->n_slabs = n;
    arr->in_grant = 1;
    return true;
}

void pc_array_release_slabs(struct pc_arr *arr)
{
    if (arr->dir.ptr == nullptr) return;
    for (uint32_t i = 0; i < arr->n_slabs; i++) mem_slab_put(arr->ctx->runtime, arr->ctx->account, pc_dir(arr)[i]);
    mem_slab_put(arr->ctx->runtime, arr->ctx->account, arr->dir);
    // A growing array's slabs each came with a slab of grant, which goes back with them.
    if (arr->grows) (void)mem_grant_shrink(arr->ctx->runtime, arr->ctx->account, arr->n_slabs + 1);
    arr->dir = (mem_slab){nullptr};
    arr->n_slabs = 0;
    arr->in_grant = 0;
}

/* Copy one leaf at a time without allocating pages for holes. */
cn_status pc_array_move_to_pages(struct pc_arr *arr)
{
    if (!arr->in_grant) return CN_OK;
    pc_spill_event(arr);
    uint64_t per = pc_per_leaf(arr->elem);
    for (uint64_t i = 0; i < arr->size;) {
        uint64_t n = per - i % per;
        if (n > arr->per_slab - i % arr->per_slab) n = arr->per_slab - i % arr->per_slab;
        if (n > arr->size - i) n = arr->size - i;
        const uint8_t *elem = pc_in_grant_elem(arr, i);
        for (uint64_t j = 0; j < n * arr->elem; j++) {
            if (!elem[j]) continue;
            CN_TRY(pc_paged_write_run(arr, i, n, elem));
            break;
        }
        i += n;
    }
    pc_array_release_slabs(arr);
    return CN_OK;
}

cn_status pc_array_open_state(struct pc_arr *arr, struct run_ctx *ctx, uint32_t elem, uint64_t size_hint)
{
    arr->ctx = ctx;
    arr->elem = elem;
    arr->id = tmp_space_new_id(ctx->temp);
    arr->per_slab = MEM_SLAB_BYTES / elem;
    arr->grows = size_hint == PC_HINT_GROW;
    if (size_hint > 0 && !arr->grows) {
        uint64_t need = (size_hint + arr->per_slab - 1) / arr->per_slab;
        if (need <= PC_SLAB_ELEMS_MAX) pc_take_slabs(arr, (uint32_t)need);
    }
    return CN_OK;
}

static void pc_array_close_state(struct pc_arr *arr)
{
    if (arr->ctx == nullptr) return;
    if (arr->in_grant) pc_array_release_slabs(arr);
    pc_free_extents(arr);
    arr->root = 0;
    arr->height = 0;
    arr->size = 0;
}

cn_status pc_array_open(struct pc_array *arr, struct run_ctx *ctx, uint32_t elem_size, uint64_t size_hint)
{
    CN_ASSERT(elem_size >= 1 && elem_size <= PC_ELEM_MAX && ctx->temp != nullptr);
    static_assert(sizeof(struct pc_arr) <= PC_HANDLE_BYTES);
    struct pc_arr *state = (struct pc_arr *)arr->state;
    memset(state, 0, sizeof(*state));
    return pc_array_open_state(state, ctx, elem_size, size_hint);
}

cn_status pc_array_get(struct pc_array *arr, uint64_t index, void *dst)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    if (!state->in_grant) return pc_paged_get(state, index, dst);
    if (!pc_fits_in_grant(state, index)) {
        memset(dst, 0, state->elem);
        return CN_OK;
    }
    memcpy(dst, pc_in_grant_elem(state, index), state->elem);
    return CN_OK;
}

/* One more slab, zeroed, that the grant grew by. */
static bool pc_slab_grown(struct pc_arr *arr, mem_slab *out)
{
    struct run_ctx *ctx = arr->ctx;
    if (!mem_grant_grow(ctx->runtime, ctx->account, 1)) return false;
    if (mem_slab_get(ctx->runtime, ctx->account, out) != CN_OK) {
        (void)mem_grant_shrink(ctx->runtime, ctx->account, 1);
        return false;
    }
    memset(out->ptr, 0, MEM_SLAB_BYTES);
    return true;
}

/* A growing array's slabs up to index's: an empty array starts in the grant, one in the grant gets the slabs it
 * lacks. False when the grant does not grow; the slabs taken so far stay, and the caller moves the array to pages. */
static bool pc_grow_to(struct pc_arr *arr, uint64_t index)
{
    uint64_t need = index / arr->per_slab + 1;
    if (need > PC_SLAB_ELEMS_MAX) return false;
    if (!arr->in_grant) {
        if (arr->size != 0 || arr->root != 0 || !pc_slab_grown(arr, &arr->dir)) return false;
        arr->n_slabs = 0;
        arr->in_grant = 1;
    }
    while (arr->n_slabs < need) {
        mem_slab slab = {nullptr};
        if (!pc_slab_grown(arr, &slab)) return false;
        pc_dir(arr)[arr->n_slabs++] = slab;
    }
    return true;
}

cn_status pc_array_set(struct pc_array *arr, uint64_t index, const void *src)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    if (state->grows && !pc_fits_in_grant(state, index)) (void)pc_grow_to(state, index);
    if (state->in_grant && !pc_fits_in_grant(state, index)) CN_TRY(pc_array_move_to_pages(state));
    if (state->in_grant) {
        memcpy(pc_in_grant_elem(state, index), src, state->elem);
        if (index >= state->size) state->size = index + 1;
        return CN_OK;
    }
    return pc_paged_set(state, index, src);
}

/* How many of n elements from first lie in first's slab. */
static uint64_t pc_slab_take_n(const struct pc_arr *arr, uint64_t first, uint64_t n)
{
    uint64_t left = arr->per_slab - first % arr->per_slab;
    return left < n ? left : n;
}

const mem_slab *pc_array_slabs(struct pc_array *arr)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    return state->in_grant && state->size ? pc_dir(state) : nullptr;
}

bool pc_array_clone_resident(struct pc_array *out, struct run_ctx *ctx, struct pc_array *src)
{
    struct pc_arr *from = (struct pc_arr *)src->state;
    struct pc_arr *to = (struct pc_arr *)out->state;
    if (!from->in_grant || !from->size) return false;
    if (pc_array_open(out, ctx, from->elem, from->size) != CN_OK || !to->in_grant) {
        pc_array_close(out);
        return false;
    }
    for (uint32_t i = 0; i < to->n_slabs; i++)
        memcpy(pc_dir(to)[i].ptr, pc_dir(from)[i].ptr, MEM_SLAB_BYTES);
    to->size = from->size;
    return true;
}

const void *pc_array_view(struct pc_array *arr, uint64_t first, uint64_t n)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    if (!n || first >= state->size || n > state->size - first || !pc_fits_in_grant(state, first) ||
        pc_slab_take_n(state, first, n) != n)
        return nullptr;
    return pc_in_grant_elem(state, first);
}

/* In-grant elements past the grant read as zero; a write past it first moves the array to pages, as set does. */
cn_status pc_array_read_run(struct pc_array *arr, uint64_t first, uint64_t n, void *dst)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    CN_ASSERT(n <= UINT64_MAX - first);
    if (!state->in_grant) return pc_paged_read_run(state, first, n, dst);
    uint8_t *out = dst;
    while (n > 0) {
        uint64_t take = pc_slab_take_n(state, first, n);
        if (pc_fits_in_grant(state, first))
            memcpy(out, pc_in_grant_elem(state, first), take * state->elem);
        else
            memset(out, 0, take * state->elem);
        out += take * state->elem;
        first += take;
        n -= take;
    }
    return CN_OK;
}

cn_status pc_array_write_run(struct pc_array *arr, uint64_t first, uint64_t n, const void *src)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    CN_ASSERT(n <= UINT64_MAX - first);
    if (n == 0) return CN_OK;
    if (state->grows && !pc_fits_in_grant(state, first + n - 1)) (void)pc_grow_to(state, first + n - 1);
    if (state->in_grant && !pc_fits_in_grant(state, first + n - 1)) CN_TRY(pc_array_move_to_pages(state));
    if (!state->in_grant) return pc_paged_write_run(state, first, n, src);
    if (first + n > state->size) state->size = first + n;
    const uint8_t *from = src;
    while (n > 0) {
        uint64_t take = pc_slab_take_n(state, first, n);
        memcpy(pc_in_grant_elem(state, first), from, take * state->elem);
        from += take * state->elem;
        first += take;
        n -= take;
    }
    return CN_OK;
}

cn_status pc_array_park(struct pc_array *arr)
{
    return pc_array_move_to_pages((struct pc_arr *)arr->state);
}

/* Back into slabs when the contents fit in slabs slabs and the grant takes them; else the array stays paged. */
cn_status pc_array_unpark(struct pc_array *arr, uint32_t slabs)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    if (state->in_grant || state->size == 0) return CN_OK;
    uint64_t need = (state->size + state->per_slab - 1) / state->per_slab;
    if (need + 1 > slabs || need > PC_SLAB_ELEMS_MAX) return CN_OK;
    if (!pc_take_slabs(state, (uint32_t)need)) return CN_OK;
    for (uint64_t i = 0; i < state->size; i++) {
        uint8_t elem[PC_ELEM_MAX];
        CN_TRY(pc_paged_get(state, i, elem));
        memcpy(pc_in_grant_elem(state, i), elem, state->elem);
    }
    pc_free_extents(state);
    state->root = 0;
    state->height = 0;
    return CN_OK;
}

void pc_array_close(struct pc_array *arr)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    pc_array_close_state(state);
    memset(state, 0, sizeof(*state));
}

uint64_t pc_array_size(const struct pc_array *arr)
{
    return ((const struct pc_arr *)arr->state)->size;
}

/* The bitmap: bit b is bit b % 64 of element b / 64. */
cn_status pc_bitmap_test(struct pc_array *arr, uint64_t bit, bool *out)
{
    uint64_t word = 0;
    CN_TRY(pc_array_get(arr, bit / 64, &word));
    *out = ((word >> (bit % 64)) & 1) != 0;
    return CN_OK;
}

static cn_status pc_bitmap_write(struct pc_array *arr, uint64_t bit, bool value)
{
    uint64_t word = 0;
    CN_TRY(pc_array_get(arr, bit / 64, &word));
    word = value ? word | (1ull << (bit % 64)) : word & ~(1ull << (bit % 64));
    return pc_array_set(arr, bit / 64, &word);
}

cn_status pc_bitmap_set(struct pc_array *arr, uint64_t bit)
{
    return pc_bitmap_write(arr, bit, true);
}

cn_status pc_bitmap_clear(struct pc_array *arr, uint64_t bit)
{
    return pc_bitmap_write(arr, bit, false);
}

/* The first element index at or after index whose page path could exist: index itself when its leaf or an inner page on
 * its path is present, else the start of the next range that a missing page covers. UINT64_MAX past the capacity. */
static uint64_t pc_skip_absent(struct pc_arr *arr, uint64_t index)
{
    if (arr->root == 0) return UINT64_MAX;
    if (index >= pc_capacity(arr->height, arr->elem)) return UINT64_MAX;
    uint64_t node = arr->root;
    for (uint32_t lvl = arr->height; lvl > 0; lvl--) {
        uint64_t child_cap = pc_capacity((uint8_t)(lvl - 1), arr->elem);
        uint64_t value = 0;
        if (pc_entry_read(arr, node, (uint32_t)((index / child_cap) % PC_FANOUT), &value) != CN_OK) return index;
        if (value == 0) {
            uint64_t next = index / child_cap + 1;
            return next > UINT64_MAX / child_cap ? UINT64_MAX : next * child_cap;
        }
        node = value - 1;
    }
    return index;
}

cn_status pc_bitmap_next_set(struct pc_array *arr, uint64_t from, uint64_t *bit)
{
    struct pc_arr *state = (struct pc_arr *)arr->state;
    uint64_t word_no = from / 64;
    uint64_t shift = from % 64;
    for (;;) {
        if (word_no >= state->size) return CN_EOF;
        if (!state->in_grant) {
            uint64_t skip = pc_skip_absent(state, word_no);
            if (skip != word_no) {
                word_no = skip;
                shift = 0;
                continue;
            }
        }
        uint64_t word = 0;
        CN_TRY(pc_array_get(arr, word_no, &word));
        uint64_t masked = word & (~0ull << shift);
        if (masked != 0) {
            *bit = word_no * 64 + (uint64_t)__builtin_ctzll(masked);
            return CN_OK;
        }
        word_no++;
        shift = 0;
    }
}

/* A stack is an array and a count: push writes the next element, pop reads the last. */
struct pc_stack_state {
    struct pc_arr arr;
    uint64_t count;
};

cn_status pc_stack_open(struct pc_stack *stk, struct run_ctx *ctx, uint32_t elem_size)
{
    CN_ASSERT(elem_size >= 1 && elem_size <= PC_ELEM_MAX && ctx->temp != nullptr);
    static_assert(sizeof(struct pc_stack_state) <= PC_HANDLE_BYTES);
    struct pc_stack_state *state = (struct pc_stack_state *)stk->state;
    memset(state, 0, sizeof(*state));
    return pc_array_open_state(&state->arr, ctx, elem_size, 0);
}

cn_status pc_stack_push(struct pc_stack *stk, const void *elem)
{
    struct pc_stack_state *state = (struct pc_stack_state *)stk->state;
    CN_TRY(pc_paged_set(&state->arr, state->count, elem));
    state->count++;
    return CN_OK;
}

cn_status pc_stack_pop(struct pc_stack *stk, void *elem)
{
    struct pc_stack_state *state = (struct pc_stack_state *)stk->state;
    if (state->count == 0) return CN_EOF;
    CN_TRY(pc_paged_get(&state->arr, state->count - 1, elem));
    state->count--;
    return CN_OK;
}

void pc_stack_close(struct pc_stack *stk)
{
    struct pc_stack_state *state = (struct pc_stack_state *)stk->state;
    pc_array_close_state(&state->arr);
    memset(state, 0, sizeof(*state));
}

/* A queue is an array with a head and a tail: push writes at the tail, pop reads at the head. */
struct pc_queue_state {
    struct pc_arr arr;
    uint64_t head;
    uint64_t tail;
};

cn_status pc_queue_open(struct pc_queue *que, struct run_ctx *ctx, uint32_t elem_size)
{
    CN_ASSERT(elem_size >= 1 && elem_size <= PC_ELEM_MAX && ctx->temp != nullptr);
    static_assert(sizeof(struct pc_queue_state) <= PC_HANDLE_BYTES);
    struct pc_queue_state *state = (struct pc_queue_state *)que->state;
    memset(state, 0, sizeof(*state));
    return pc_array_open_state(&state->arr, ctx, elem_size, 0);
}

cn_status pc_queue_push(struct pc_queue *que, const void *elem)
{
    struct pc_queue_state *state = (struct pc_queue_state *)que->state;
    CN_TRY(pc_paged_set(&state->arr, state->tail, elem));
    state->tail++;
    return CN_OK;
}

cn_status pc_queue_pop(struct pc_queue *que, void *elem)
{
    struct pc_queue_state *state = (struct pc_queue_state *)que->state;
    if (state->head == state->tail) return CN_EOF;
    CN_TRY(pc_paged_get(&state->arr, state->head, elem));
    state->head++;
    return CN_OK;
}

void pc_queue_close(struct pc_queue *que)
{
    struct pc_queue_state *state = (struct pc_queue_state *)que->state;
    pc_array_close_state(&state->arr);
    memset(state, 0, sizeof(*state));
}
