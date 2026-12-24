/* The paged compile arena: extents of temp pages, its directory, bump allocation, pins, and lists of references. */
#include "plan_internal.h"

#include <string.h>

static uint8_t plan_slot(const struct plan_arena_state *state)
{
    return tmp_space_slot(state->ctx->temp);
}

static cn_status plan_fail(const struct plan_arena_state *state, cn_status status, const char *message)
{
    if (status == CN_ERR_CORRUPT_PAGE || status == CN_ERR_CORRUPT_TRUNCATED) status = CN_ERR_CORRUPT_TEMP;
    return base_error_set(state->ctx->error, status, 0, message);
}

/* buf checks only the checksum and page id of temp pages. The type, the tree field and the whole id at the end of the
 * page are checked here, on every fix. */
static cn_status plan_fix(struct plan_arena_state *state, uint64_t page_id, uint8_t type, enum buf_mode mode,
                          buf_frame **out)
{
    *out = nullptr;
    cn_status status =
        buf_fix(state->ctx->pool, plan_slot(state), (fmt_pref){page_id, 0}, type, (uint32_t)state->id, mode, out);
    if (status != CN_OK) return plan_fail(state, status, "compile arena read failed");
    const uint8_t *data = buf_data(*out);
    uint32_t tree = base_le32(data + 24);
    if (data[4] != type || tree != (uint32_t)state->id || base_le64(data + PLAN_PAGE_END) != state->id) {
        buf_unfix(state->ctx->pool, *out, mode);
        *out = nullptr;
        return base_error_set(state->ctx->error, CN_ERR_CORRUPT_TEMP, 0, "temp page of another compile arena");
    }
    return CN_OK;
}

static cn_status plan_page_init(struct plan_arena_state *state, uint64_t page_id, uint8_t type)
{
    buf_frame *frame = nullptr;
    cn_status status = buf_new(state->ctx->pool, plan_slot(state), page_id, type, (uint32_t)state->id, &frame);
    if (status != CN_OK) return plan_fail(state, status, "compile arena write failed");
    base_put_le64(buf_data(frame) + PLAN_PAGE_END, state->id);
    buf_unfix(state->ctx->pool, frame, BUF_EXCLUSIVE);
    return CN_OK;
}

static cn_status plan_cancelled(const struct plan_arena_state *state)
{
    if (state->ctx->cancel != nullptr && atomic_load_explicit(state->ctx->cancel, memory_order_relaxed) != 0)
        return base_error_set(state->ctx->error, CN_ERR_CANCELLED, 0, "statement cancelled");
    return CN_OK;
}

/* Directory: the entries of index pages, with each page in an extent of its own. */
static uint64_t plan_dir_capacity(uint8_t height)
{
    uint64_t cap = 1;
    for (uint32_t i = 0; i < height; i++) cap = cap > UINT64_MAX / PLAN_DIR_FANOUT ? UINT64_MAX : cap * PLAN_DIR_FANOUT;
    return height == 0 ? 0 : cap;
}

static uint64_t plan_dir_digit(uint64_t ordinal, uint32_t level)
{
    for (uint32_t i = 1; i < level; i++) ordinal /= PLAN_DIR_FANOUT;
    return ordinal % PLAN_DIR_FANOUT;
}

static cn_status plan_dir_read(struct plan_arena_state *state, uint64_t page, uint64_t slot, uint64_t *value)
{
    buf_frame *frame = nullptr;
    CN_TRY(plan_fix(state, page, FMT_PAGE_TEMP_INDEX, BUF_SHARED, &frame));
    *value = base_le64(buf_data(frame) + FMT_PAGE_HDR_BYTES + 8 * slot);
    buf_unfix(state->ctx->pool, frame, BUF_SHARED);
    return CN_OK;
}

static cn_status plan_dir_write(struct plan_arena_state *state, uint64_t page, uint64_t slot, uint64_t value)
{
    buf_frame *frame = nullptr;
    CN_TRY(plan_fix(state, page, FMT_PAGE_TEMP_INDEX, BUF_EXCLUSIVE, &frame));
    base_put_le64(buf_data(frame) + FMT_PAGE_HDR_BYTES + 8 * slot, value);
    buf_mark_dirty(state->ctx->pool, frame);
    buf_unfix(state->ctx->pool, frame, BUF_EXCLUSIVE);
    return CN_OK;
}

static cn_status plan_dir_page_new(struct plan_arena_state *state, uint64_t *page)
{
    CN_TRY(tmp_pages_alloc(state->ctx, 1, page));
    cn_status status = plan_page_init(state, *page, FMT_PAGE_TEMP_INDEX);
    if (status != CN_OK) tmp_pages_free(state->ctx, *page, 1);
    return status;
}

static cn_status plan_dir_get(struct plan_arena_state *state, uint64_t ordinal, uint64_t *value)
{
    *value = 0;
    if (state->dir_root == 0 || ordinal >= plan_dir_capacity(state->dir_height)) return CN_OK;
    uint64_t node = state->dir_root - 1;
    for (uint32_t level = state->dir_height; level > 1; level--) {
        uint64_t child = 0;
        CN_TRY(plan_dir_read(state, node, plan_dir_digit(ordinal, level), &child));
        if (child == 0) return CN_OK;
        node = child - 1;
    }
    return plan_dir_read(state, node, plan_dir_digit(ordinal, 1), value);
}

/* Every new page is linked into a reachable one before the next is made, so a failure leaks nothing. */
static cn_status plan_dir_set(struct plan_arena_state *state, uint64_t ordinal, uint64_t value)
{
    while (state->dir_root == 0 || ordinal >= plan_dir_capacity(state->dir_height)) {
        CN_ASSERT(state->dir_height < PLAN_DIR_HEIGHT_MAX);
        uint64_t top = 0;
        CN_TRY(plan_dir_page_new(state, &top));
        cn_status status = state->dir_root == 0 ? CN_OK : plan_dir_write(state, top, 0, state->dir_root);
        if (status != CN_OK) {
            tmp_pages_free(state->ctx, top, 1);
            return status;
        }
        state->dir_root = top + 1;
        state->dir_height++;
    }
    uint64_t node = state->dir_root - 1;
    for (uint32_t level = state->dir_height; level > 1; level--) {
        uint64_t digit = plan_dir_digit(ordinal, level);
        uint64_t child = 0;
        CN_TRY(plan_dir_read(state, node, digit, &child));
        if (child == 0) {
            uint64_t page = 0;
            CN_TRY(plan_dir_page_new(state, &page));
            cn_status status = plan_dir_write(state, node, digit, page + 1);
            if (status != CN_OK) {
                tmp_pages_free(state->ctx, page, 1);
                return status;
            }
            child = page + 1;
        }
        node = child - 1;
    }
    return plan_dir_write(state, node, plan_dir_digit(ordinal, 1), value);
}

cn_status plan_arena_open(struct plan_arena *arena, struct run_ctx *ctx)
{
    *arena = (struct plan_arena){0};
    struct plan_arena_state *state = plan_state(arena);
    state->ctx = ctx;
    state->id = tmp_space_new_id(ctx->temp);
    return CN_OK;
}

void plan_arena_skip_extents(struct plan_arena *arena, uint64_t n)
{
    struct plan_arena_state *state = plan_state(arena);
    state->extents += n;
    state->extent_used = PLAN_EXTENT_PAGES;
    state->offset = 0;
}

static void plan_pin_release(struct plan_arena_state *state, uint32_t slot)
{
    // Writers change pinned bytes without a latch. The page is marked dirty once they are done with it.
    buf_frame *frame = state->pins[slot].frame;
    buf_latch(state->ctx->pool, frame, BUF_EXCLUSIVE);
    buf_mark_dirty(state->ctx->pool, frame);
    buf_unfix(state->ctx->pool, frame, BUF_EXCLUSIVE);
    state->pins[slot] = (struct plan_pin){0};
    state->pin_count[slot] = 0;
}

void plan_arena_reader(struct plan_arena *reader, const struct plan_arena *arena, struct run_ctx *ctx)
{
    *reader = *arena;
    plan_state(reader)->ctx = ctx;
}

void plan_arena_unpin_all(struct plan_arena *arena)
{
    struct plan_arena_state *state = plan_state(arena);
    for (uint32_t i = 0; i < PLAN_PIN_MAX; i++)
        if (state->pins[i].frame != nullptr) plan_pin_release(state, i);
}

/* A failed write can leave the only copy of the directory in a lost frame. Its children still need to be dropped. */
static bool plan_drop_entry(struct plan_arena_state *state, uint64_t page, uint64_t slot, uint64_t *value)
{
    buf_frame *frame = nullptr;
    for (uint32_t tries = 0; tries < 2; tries++) {
        if (plan_fix(state, page, FMT_PAGE_TEMP_INDEX, BUF_PIN, &frame) == CN_OK ||
            buf_fix_lost(state->ctx->pool, plan_slot(state), page, &frame)) {
            *value = base_le64(buf_data(frame) + FMT_PAGE_HDR_BYTES + 8 * slot);
            buf_unfix(state->ctx->pool, frame, BUF_PIN);
            return true;
        }
    }
    return false;
}

void plan_arena_close(struct plan_arena *arena)
{
    struct plan_arena_state *state = plan_state(arena);
    if (state->ctx == nullptr) return;
    plan_arena_unpin_all(arena);
    struct run_ctx quiet = *state->ctx;
    quiet.error = nullptr;
    state->ctx = &quiet;
    // Post-order walk: leaves free data extents, then each index page after its entries were read. A slot whose first
    // ordinal is past the last extent handed out is empty, so each page is read only up to there.
    uint64_t node[PLAN_DIR_HEIGHT_MAX + 1] = {0};
    uint64_t slot[PLAN_DIR_HEIGHT_MAX + 1] = {0};
    uint64_t first[PLAN_DIR_HEIGHT_MAX + 1] = {0};
    uint32_t height = state->dir_height;
    uint32_t level = height;
    if (state->dir_root != 0) node[level] = state->dir_root - 1;
    while (state->dir_root != 0 && level <= height) {
        const uint64_t span = level == 1 ? 1 : plan_dir_capacity((uint8_t)(level - 1));
        const uint64_t left = state->extents - first[level], used = left / span + (left % span != 0);
        if (slot[level] == PLAN_DIR_FANOUT || slot[level] >= used) {
            tmp_pages_free(&quiet, node[level], 1);
            level++;
            if (level <= height) slot[level]++;
            continue;
        }
        uint64_t value = 0;
        // When an entry is unreadable, what it names stays counted as used.
        if (!plan_drop_entry(state, node[level], slot[level], &value) || value == 0) {
            slot[level]++;
            continue;
        }
        if (level == 1) {
            tmp_pages_free(&quiet, value - 1, PLAN_EXTENT_PAGES);
            slot[level]++;
            continue;
        }
        first[level - 1] = first[level] + slot[level] * span;
        level--;
        node[level] = value - 1;
        slot[level] = 0;
    }
    *arena = (struct plan_arena){0};
}

/* The next data page: the next one of the newest extent, or the first of a new extent. */
static cn_status plan_data_page_new(struct plan_arena_state *state)
{
    CN_TRY(plan_cancelled(state));
    if (state->extents == 0 || state->extent_used == PLAN_EXTENT_PAGES) {
        uint64_t first = 0;
        CN_TRY(tmp_pages_alloc(state->ctx, PLAN_EXTENT_PAGES, &first));
        cn_status status = plan_dir_set(state, state->extents, first + 1);
        if (status != CN_OK) {
            tmp_pages_free(state->ctx, first, PLAN_EXTENT_PAGES);
            return status;
        }
        state->extents++;
        state->extent_first = first;
        state->extent_used = 0;
    }
    CN_TRY(plan_page_init(state, state->extent_first + state->extent_used, FMT_PAGE_TEMP_DATA));
    uint64_t page_index = 0;
    CN_ASSERT(!ckd_mul(&page_index, state->extents - 1, (uint64_t)PLAN_EXTENT_PAGES));
    state->page_index = page_index + state->extent_used;
    state->extent_used++;
    state->offset = FMT_PAGE_HDR_BYTES;
    return CN_OK;
}

cn_status plan_arena_alloc(struct plan_arena *arena, uint32_t bytes, plan_ref *out)
{
    *out = 0;
    CN_ASSERT(bytes >= 1 && bytes <= PLAN_OBJECT_MAX);
    struct plan_arena_state *state = plan_state(arena);
    uint32_t size = (bytes + 7) & ~7u;
    if (state->offset == 0 || size > PLAN_PAGE_END - state->offset) CN_TRY(plan_data_page_new(state));
    CN_ASSERT(!ckd_mul(out, state->page_index, (uint64_t)FMT_PAGE_SIZE));
    *out += state->offset;
    state->offset += size;
    return CN_OK;
}

cn_status plan_arena_pin(struct plan_arena *arena, plan_ref ref, void **out)
{
    *out = nullptr;
    struct plan_arena_state *state = plan_state(arena);
    uint64_t page_index = ref / FMT_PAGE_SIZE;
    uint32_t offset = (uint32_t)(ref % FMT_PAGE_SIZE);
    uint64_t ordinal = page_index / PLAN_EXTENT_PAGES;
    uint64_t in_extent = page_index % PLAN_EXTENT_PAGES;
    bool known = ordinal < state->extents && (ordinal + 1 < state->extents || in_extent < state->extent_used);
    if (offset < FMT_PAGE_HDR_BYTES || offset >= PLAN_PAGE_END || !known)
        return base_error_set(state->ctx->error, CN_ERR_CORRUPT_TEMP, 0, "compile arena reference out of range");
    // A page whose last pin went stays fixed until plan_arena_unpin_all or until its slot is needed: a statement
    // reads the same few plan pages for every row, and each fix is a trip through the buffer pool.
    uint32_t free_slot = PLAN_PIN_MAX, idle_slot = PLAN_PIN_MAX;
    for (uint32_t i = 0; i < PLAN_PIN_MAX; i++) {
        if (state->pins[i].frame != nullptr && state->pins[i].page_index == page_index) {
            CN_ASSERT(state->pin_count[i] < UINT8_MAX);
            state->pin_count[i]++;
            *out = buf_data(state->pins[i].frame) + offset;
            return CN_OK;
        }
        if (state->pins[i].frame == nullptr && free_slot == PLAN_PIN_MAX) free_slot = i;
        if (state->pins[i].frame != nullptr && state->pin_count[i] == 0) idle_slot = i;
    }
    if (free_slot == PLAN_PIN_MAX) {
        CN_ASSERT(idle_slot < PLAN_PIN_MAX);
        plan_pin_release(state, idle_slot);
        free_slot = idle_slot;
    }
    uint64_t first = 0;
    CN_TRY(plan_dir_get(state, ordinal, &first));
    if (first == 0) return base_error_set(state->ctx->error, CN_ERR_CORRUPT_TEMP, 0, "compile arena extent missing");
    buf_frame *frame = nullptr;
    CN_TRY(plan_fix(state, first - 1 + in_extent, FMT_PAGE_TEMP_DATA, BUF_PIN, &frame));
    state->pins[free_slot] = (struct plan_pin){.page_index = page_index, .frame = frame};
    state->pin_count[free_slot] = 1;
    *out = buf_data(frame) + offset;
    return CN_OK;
}

void plan_arena_unpin(struct plan_arena *arena, plan_ref ref)
{
    struct plan_arena_state *state = plan_state(arena);
    uint64_t page_index = ref / FMT_PAGE_SIZE;
    for (uint32_t i = 0; i < PLAN_PIN_MAX; i++) {
        if (state->pin_count[i] != 0 && state->pins[i].page_index == page_index) {
            if (--state->pin_count[i] != 0) return;
            // At most PLAN_IDLE_MAX pages stay fixed with no pin, because the fixes of a worker are counted
            // (BUF_PIN_MAX).
            uint32_t idle = 0, other = PLAN_PIN_MAX;
            for (uint32_t j = 0; j < PLAN_PIN_MAX; j++) {
                if (state->pins[j].frame == nullptr || state->pin_count[j] != 0) continue;
                idle++;
                if (j != i) other = j;
            }
            if (idle > PLAN_IDLE_MAX) plan_pin_release(state, other);
            return;
        }
    }
    CN_ASSERT(false);
}

cn_status plan_arena_read(struct plan_arena *arena, plan_ref ref, void *out, uint32_t bytes)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    memcpy(out, ptr, bytes);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status plan_arena_write(struct plan_arena *arena, plan_ref ref, const void *src, uint32_t bytes)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    memcpy(ptr, src, bytes);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status plan_arena_new(struct plan_arena *arena, const void *src, uint32_t bytes, plan_ref *out)
{
    CN_TRY(plan_arena_alloc(arena, bytes, out));
    return plan_arena_write(arena, *out, src, bytes);
}

static_assert(PLAN_IMAGE_PAGE == PLAN_PAGE_END - FMT_PAGE_HDR_BYTES);

void plan_arena_image_get(const struct plan_arena *arena, struct plan_arena_image *out)
{
    const struct plan_arena_state *state = (const struct plan_arena_state *)arena->state;
    *out = (struct plan_arena_image){
        .pages = state->extents == 0 ? 0 : (state->extents - 1) * PLAN_EXTENT_PAGES + state->extent_used,
        .readonly_root = state->readonly_root,
        .sem = state->sem,
        .offset = state->offset,
        .readonly = state->readonly};
}

cn_status plan_arena_page_save(struct plan_arena *arena, uint64_t index, uint8_t *out)
{
    plan_ref ref = index * FMT_PAGE_SIZE + FMT_PAGE_HDR_BYTES;
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &bytes));
    memcpy(out, bytes, PLAN_IMAGE_PAGE);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status plan_arena_page_load(struct plan_arena *arena, const uint8_t *bytes)
{
    struct plan_arena_state *state = plan_state(arena);
    void *page = nullptr;
    CN_TRY(plan_data_page_new(state));
    plan_ref ref = state->page_index * FMT_PAGE_SIZE + FMT_PAGE_HDR_BYTES;
    CN_TRY(plan_arena_pin(arena, ref, &page));
    memcpy(page, bytes, PLAN_IMAGE_PAGE);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

void plan_arena_image_set(struct plan_arena *arena, const struct plan_arena_image *image)
{
    struct plan_arena_state *state = plan_state(arena);
    state->readonly_root = image->readonly_root;
    state->sem = image->sem;
    state->offset = image->offset;
    state->readonly = image->readonly;
}

/* Lists pin one page at a time, so a caller may hold up to PLAN_PIN_MAX - 1 pins across a list call. */
static uint64_t plan_list_capacity(uint8_t height)
{
    uint64_t cap = PLAN_LIST_FANOUT;
    for (uint32_t i = 0; i < height; i++)
        cap = cap > UINT64_MAX / PLAN_LIST_FANOUT ? UINT64_MAX : cap * PLAN_LIST_FANOUT;
    return cap;
}

static uint64_t plan_list_digit(uint64_t index, uint32_t level)
{
    for (uint32_t i = 0; i < level; i++) index /= PLAN_LIST_FANOUT;
    return index % PLAN_LIST_FANOUT;
}

static cn_status plan_ref_read(struct plan_arena *arena, plan_ref block, uint64_t slot, plan_ref *value)
{
    uint8_t *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, block, (void **)&bytes));
    CN_ASSERT(bytes != nullptr);
    *value = base_le64(bytes + 8 * slot);
    plan_arena_unpin(arena, block);
    return CN_OK;
}

static cn_status plan_ref_write(struct plan_arena *arena, plan_ref block, uint64_t slot, plan_ref value)
{
    uint8_t *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, block, (void **)&bytes));
    CN_ASSERT(bytes != nullptr);
    base_put_le64(bytes + 8 * slot, value);
    plan_arena_unpin(arena, block);
    return CN_OK;
}

static cn_status plan_head_read(struct plan_arena *arena, plan_ref list, struct plan_list_head *head)
{
    return plan_arena_read(arena, list, head, sizeof *head);
}

static cn_status plan_head_write(struct plan_arena *arena, plan_ref list, const struct plan_list_head *head)
{
    return plan_arena_write(arena, list, head, sizeof *head);
}

/* The block that holds index, counted past the inline items. When absent, it is made together with the blocks above it.
 * The head names each new top block as soon as that block links to the old root. */
static cn_status plan_list_leaf(struct plan_arena *arena, plan_ref list, uint64_t index, plan_ref *leaf)
{
    struct plan_list_head head;
    CN_TRY(plan_head_read(arena, list, &head));
    if (head.root == 0) {
        CN_TRY(plan_arena_alloc(arena, PLAN_OBJECT_MAX, &head.root));
        CN_TRY(plan_head_write(arena, list, &head));
    }
    while (index >= plan_list_capacity(head.height)) {
        plan_ref top = 0;
        CN_TRY(plan_arena_alloc(arena, PLAN_OBJECT_MAX, &top));
        CN_TRY(plan_ref_write(arena, top, 0, head.root));
        head.root = top;
        head.height++;
        CN_TRY(plan_head_write(arena, list, &head));
    }
    plan_ref node = head.root;
    for (uint32_t level = head.height; level > 0; level--) {
        uint64_t digit = plan_list_digit(index, level);
        plan_ref child = 0;
        CN_TRY(plan_ref_read(arena, node, digit, &child));
        if (child == 0) {
            CN_TRY(plan_arena_alloc(arena, PLAN_OBJECT_MAX, &child));
            CN_TRY(plan_ref_write(arena, node, digit, child));
        }
        node = child;
    }
    *leaf = node;
    return CN_OK;
}

/* Sets index, growing the tree. */
static cn_status plan_list_put(struct plan_arena *arena, plan_ref list, uint64_t index, plan_ref item)
{
    plan_ref leaf = 0;
    if (index < PLAN_LIST_INLINE) {
        struct plan_list_head head;
        CN_TRY(plan_head_read(arena, list, &head));
        head.items[index] = item;
        return plan_head_write(arena, list, &head);
    }
    CN_TRY(plan_list_leaf(arena, list, index - PLAN_LIST_INLINE, &leaf));
    return plan_ref_write(arena, leaf, plan_list_digit(index - PLAN_LIST_INLINE, 0), item);
}

cn_status plan_list_new(struct plan_arena *arena, plan_ref *out)
{
    return plan_arena_alloc(arena, sizeof(struct plan_list_head), out);
}

cn_status plan_list_copy(struct plan_arena *arena, plan_ref list, uint64_t n, plan_ref *out)
{
    struct plan_list_head head = {0}, copy = {0};
    *out = 0;
    if (n == 0) return CN_OK;
    CN_TRY(plan_head_read(arena, list, &head));
    CN_ASSERT(n <= head.count);
    for (uint64_t i = 0; i < n && i < PLAN_LIST_INLINE; i++) copy.items[i] = head.items[i];
    CN_TRY(plan_arena_alloc(arena, sizeof copy, out));
    CN_TRY(plan_head_write(arena, *out, &copy));
    for (uint64_t index = 0; index + PLAN_LIST_INLINE < n;) {
        const uint64_t slot = plan_list_digit(index, 0), left = n - PLAN_LIST_INLINE - index;
        const uint64_t run = left < PLAN_LIST_FANOUT - slot ? left : PLAN_LIST_FANOUT - slot;
        plan_ref from = head.root, to = 0;
        for (uint32_t level = head.height; level > 0; level--)
            CN_TRY(plan_ref_read(arena, from, plan_list_digit(index, level), &from));
        CN_TRY(plan_list_leaf(arena, *out, index, &to));
        uint8_t *source = nullptr, *target = nullptr;
        CN_TRY(plan_arena_pin(arena, from, (void **)&source));
        cn_status status = plan_arena_pin(arena, to, (void **)&target);
        if (status == CN_OK) memcpy(target + 8 * slot, source + 8 * slot, 8 * run);
        if (status == CN_OK) plan_arena_unpin(arena, to);
        plan_arena_unpin(arena, from);
        CN_TRY(status);
        index += run;
    }
    CN_TRY(plan_head_read(arena, *out, &copy));
    copy.count = n;
    return plan_head_write(arena, *out, &copy);
}

cn_status plan_list_append(struct plan_arena *arena, plan_ref *list, plan_ref item)
{
    plan_ref head_ref = *list;
    if (head_ref == 0) CN_TRY(plan_arena_alloc(arena, sizeof(struct plan_list_head), &head_ref));
    struct plan_list_head head;
    CN_TRY(plan_head_read(arena, head_ref, &head));
    CN_TRY(plan_list_put(arena, head_ref, head.count, item));
    CN_TRY(plan_head_read(arena, head_ref, &head));
    head.count++;
    CN_TRY(plan_head_write(arena, head_ref, &head));
    *list = head_ref;
    return CN_OK;
}

cn_status plan_list_set(struct plan_arena *arena, plan_ref list, uint64_t index, plan_ref item)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(arena, list, &count));
    CN_ASSERT(index < count);
    return plan_list_put(arena, list, index, item);
}

cn_status plan_list_count(struct plan_arena *arena, plan_ref list, uint64_t *count)
{
    *count = 0;
    if (list == 0) return CN_OK;
    struct plan_list_head head;
    CN_TRY(plan_head_read(arena, list, &head));
    *count = head.count;
    return CN_OK;
}

cn_status plan_list_get(struct plan_arena *arena, plan_ref list, uint64_t index, plan_ref *out)
{
    *out = 0;
    struct plan_list_head head = {0};
    if (list != 0) CN_TRY(plan_head_read(arena, list, &head));
    if (index >= head.count)
        return base_error_set(plan_state(arena)->ctx->error, CN_ERR_ARGUMENT, 0, "list index past the end");
    if (index < PLAN_LIST_INLINE) {
        *out = head.items[index];
        return CN_OK;
    }
    index -= PLAN_LIST_INLINE;
    plan_ref node = head.root;
    for (uint32_t level = head.height; level > 0; level--)
        CN_TRY(plan_ref_read(arena, node, plan_list_digit(index, level), &node));
    return plan_ref_read(arena, node, plan_list_digit(index, 0), out);
}
