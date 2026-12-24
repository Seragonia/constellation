/* The extent index of a stream: TMP_ROOT_ENTRIES entries in the stream, then TEMP_INDEX pages of TMP_FANOUT entries,
 * each page alone in its extent. An entry holds an extent plus one; 0 is empty. */
#include "tmp_internal.h"

static uint64_t tmp_span(uint32_t level)
{
    uint64_t span = 1;
    for (uint32_t i = 0; i < level; i++) span *= TMP_FANOUT;
    return span;
}

/* Index pages carry the stream's id, so a page another stream left at the same place is refused. The header's tree
 * holds only its low 32 bits, which repeat once ids pass 2^32, so the whole id ends the page. */
static uint32_t tmp_tree(const struct tmp_stream *stream)
{
    return (uint32_t)stream->id;
}

static uint8_t *tmp_page_owner(uint8_t *page)
{
    return page + FMT_PAGE_HDR_BYTES + 8 * (size_t)TMP_FANOUT;
}

/* error is nullptr in a drop, which keeps the first error of the statement. */
static cn_status tmp_index_fix(struct tmp_stream *stream, struct base_error *error, uint64_t extent, enum buf_mode mode,
                               buf_frame **out)
{
    struct tmp_space *space = stream->ctx.temp;
    cn_status status = buf_fix(space->pool, space->slot, (fmt_pref){extent * TMP_EXTENT_PAGES, 0}, FMT_PAGE_TEMP_INDEX,
                               tmp_tree(stream), mode, out);
    if (status == CN_ERR_CORRUPT_PAGE || status == CN_ERR_CORRUPT_TRUNCATED) status = CN_ERR_CORRUPT_TEMP;
    if (status != CN_OK) return base_error_set(error, status, 0, "temp read failed");
    // buf checks neither the type nor the owner of temp pages. The type is byte 4 of the header.
    base_cursor cur = {tmp_page_owner(buf_data(*out)), buf_data(*out) + FMT_PAGE_SIZE};
    uint64_t id = 0;
    if (buf_data(*out)[4] == FMT_PAGE_TEMP_INDEX && base_rd_u64le(&cur, &id) && id == stream->id) return CN_OK;
    buf_unfix(space->pool, *out, mode);
    *out = nullptr;
    return base_error_set(error, CN_ERR_CORRUPT_TEMP, 0, "temp index page of another stream");
}

static uint64_t tmp_entry(const uint8_t *page, uint32_t slot)
{
    base_cursor cur = {page + FMT_PAGE_HDR_BYTES + 8 * (size_t)slot, page + FMT_PAGE_SIZE};
    uint64_t value = 0;
    bool read = base_rd_u64le(&cur, &value);
    CN_ASSERT(read);
    return value;
}

static uint32_t tmp_slot(const struct tmp_stream *stream, uint32_t level, uint64_t ordinal)
{
    uint64_t index = ordinal / tmp_span(level);
    if (level != stream->height) return (uint32_t)(index % TMP_FANOUT);
    CN_ASSERT(index < TMP_ROOT_ENTRIES);
    return (uint32_t)index;
}

static cn_status tmp_index_load(struct tmp_stream *stream, const uint64_t *path, uint32_t level, uint64_t ordinal,
                                uint64_t *value)
{
    *value = 0;
    uint32_t slot = tmp_slot(stream, level, ordinal);
    if (level == stream->height) {
        *value = stream->root[slot];
        return CN_OK;
    }
    buf_frame *frame = nullptr;
    CN_TRY(tmp_index_fix(stream, stream->ctx.error, path[level + 1], BUF_SHARED, &frame));
    *value = tmp_entry(buf_data(frame), slot);
    buf_unfix(stream->ctx.temp->pool, frame, BUF_SHARED);
    return CN_OK;
}

/* Writes the entry of ordinal at level into the root, or into page, which the caller has pinned and whose pin this then
 * drops. */
static void tmp_entry_write(struct tmp_stream *stream, buf_frame *page, uint32_t level, uint64_t ordinal,
                            uint64_t value)
{
    uint32_t slot = tmp_slot(stream, level, ordinal);
    if (level == stream->height) {
        stream->root[slot] = value;
        return;
    }
    buf_pool *pool = stream->ctx.temp->pool;
    buf_latch(pool, page, BUF_EXCLUSIVE);
    base_wcursor cur = {buf_data(page) + FMT_PAGE_HDR_BYTES + 8 * (size_t)slot, buf_data(page) + FMT_PAGE_SIZE};
    bool written = base_wr_u64le(&cur, value);
    CN_ASSERT(written);
    buf_mark_dirty(pool, page);
    buf_unfix(pool, page, BUF_EXCLUSIVE);
}

static cn_status tmp_index_store(struct tmp_stream *stream, const uint64_t *path, uint32_t level, uint64_t ordinal,
                                 uint64_t value)
{
    buf_frame *page = nullptr;
    if (level != stream->height) CN_TRY(tmp_index_fix(stream, stream->ctx.error, path[level + 1], BUF_PIN, &page));
    tmp_entry_write(stream, page, level, ordinal, value);
    return CN_OK;
}

/* path[l], for l from the height down to 1, holds the index pages above ordinal, with TMP_NONE below an empty entry. */
static cn_status tmp_index_path(struct tmp_stream *stream, uint64_t ordinal, uint64_t *path)
{
    for (uint32_t level = stream->height; level >= 1; level--) {
        uint64_t value = 0;
        if (level == stream->height || path[level + 1] != TMP_NONE)
            CN_TRY(tmp_index_load(stream, path, level, ordinal, &value));
        path[level] = value == 0 ? TMP_NONE : value - 1;
    }
    return CN_OK;
}

static cn_status tmp_index_page_new(struct tmp_stream *stream, const uint64_t *entries, uint64_t *out)
{
    struct tmp_space *space = stream->ctx.temp;
    uint64_t extent = 0;
    CN_TRY(tmp_extent_take(space, stream->ctx.error, &extent));
    buf_frame *frame = nullptr;
    cn_status status =
        buf_new(space->pool, space->slot, extent * TMP_EXTENT_PAGES, FMT_PAGE_TEMP_INDEX, tmp_tree(stream), &frame);
    if (status != CN_OK) {
        tmp_extent_give(space, extent);
        return base_error_set(stream->ctx.error, status, 0, "temp write failed");
    }
    base_wcursor cur = {tmp_page_owner(buf_data(frame)), buf_data(frame) + FMT_PAGE_SIZE};
    bool written = base_wr_u64le(&cur, stream->id);
    cur = (base_wcursor){buf_data(frame) + FMT_PAGE_HDR_BYTES, buf_data(frame) + FMT_PAGE_SIZE};
    for (uint32_t i = 0; entries != nullptr && i < TMP_ROOT_ENTRIES; i++)
        written = written && base_wr_u64le(&cur, entries[i]);
    CN_ASSERT(written);
    buf_unfix(space->pool, frame, BUF_EXCLUSIVE);
    *out = extent;
    return CN_OK;
}

cn_status tmp_index_get(struct tmp_stream *stream, uint64_t ordinal, uint64_t *extent)
{
    *extent = TMP_NONE;
    uint64_t path[TMP_HEIGHT_MAX + 2];
    CN_TRY(tmp_index_path(stream, ordinal, path));
    uint64_t value = 0;
    if (stream->height == 0 || path[1] != TMP_NONE) CN_TRY(tmp_index_load(stream, path, 0, ordinal, &value));
    if (value != 0) *extent = value - 1;
    return CN_OK;
}

/* Called for ordinal == completed: grows the height while the root cannot cover it, makes the missing pages above it,
 * and stores the entry last. A failure therefore leaves only pages that the index already names. */
cn_status tmp_index_add(struct tmp_stream *stream, uint64_t ordinal, uint64_t extent)
{
    while (ordinal / tmp_span(stream->height) >= TMP_ROOT_ENTRIES) {
        CN_ASSERT(stream->height < TMP_HEIGHT_MAX);
        uint64_t page = 0;
        CN_TRY(tmp_index_page_new(stream, stream->root, &page));
        memset(stream->root, 0, sizeof(stream->root));
        stream->root[0] = page + 1;
        stream->height++;
    }
    uint64_t path[TMP_HEIGHT_MAX + 2];
    CN_TRY(tmp_index_path(stream, ordinal, path));
    for (uint32_t level = stream->height; level >= 1; level--) {
        if (path[level] != TMP_NONE) continue;
        CN_TRY(tmp_index_page_new(stream, nullptr, &path[level]));
        cn_status status = tmp_index_store(stream, path, level, ordinal, path[level] + 1);
        if (status != CN_OK) {
            tmp_page_extent_free(stream->ctx.temp, path[level]);
            return status;
        }
    }
    return tmp_index_store(stream, path, 0, ordinal, extent + 1);
}

/* Clears the entry at levels 0 to last - 1, where last is the first level whose page keeps other entries. The pages of
 * those entries are pinned first, so a failed read changes nothing. */
cn_status tmp_index_release(struct tmp_stream *stream, uint64_t ordinal, uint64_t *extent)
{
    *extent = TMP_NONE;
    uint64_t path[TMP_HEIGHT_MAX + 2];
    CN_TRY(tmp_index_path(stream, ordinal, path));
    if (stream->height > 0 && path[1] == TMP_NONE)
        return base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp index entry missing");
    uint32_t last = 1;
    while (last <= stream->height && (ordinal + 1) % tmp_span(last) == 0) last++;
    buf_frame *pages[TMP_HEIGHT_MAX + 1] = {0};
    cn_status status = CN_OK;
    for (uint32_t level = 0; level < last && level < stream->height && status == CN_OK; level++)
        status = tmp_index_fix(stream, stream->ctx.error, path[level + 1], BUF_PIN, &pages[level]);
    uint64_t value = 0;
    if (status == CN_OK)
        value = stream->height == 0 ? stream->root[tmp_slot(stream, 0, ordinal)]
                                    : tmp_entry(buf_data(pages[0]), tmp_slot(stream, 0, ordinal));
    if (status == CN_OK && value == 0)
        status = base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp index entry missing");
    for (uint32_t level = 0; level < last; level++) {
        if (status == CN_OK)
            tmp_entry_write(stream, pages[level], level, ordinal, 0);
        else if (pages[level] != nullptr)
            buf_unfix(stream->ctx.temp->pool, pages[level], BUF_PIN);
    }
    CN_TRY(status);
    *extent = value - 1;
    for (uint32_t level = 1; level < last; level++) tmp_page_extent_free(stream->ctx.temp, path[level]);
    return CN_OK;
}

struct tmp_index_frame {
    buf_frame *frame;
    uint64_t extent;
    uint64_t first;
    uint32_t slot;
};

/* Pins an index page for the drop. A page whose write failed is read from its frame. After any other failure, such as a
 * transient read error, it is tried once more. */
static cn_status tmp_index_pin(struct tmp_stream *stream, uint64_t extent, buf_frame **out)
{
    struct tmp_space *space = stream->ctx.temp;
    cn_status status = CN_OK;
    for (uint32_t tries = 0; tries < 2; tries++) {
        status = tmp_index_fix(stream, nullptr, extent, BUF_PIN, out);
        if (status == CN_OK || buf_fix_lost(space->pool, space->slot, extent * TMP_EXTENT_PAGES, out)) return CN_OK;
    }
    return status;
}

/* Frees what the index names from ordinal released on, depth first, each page after its entries. Entries below released
 * are skipped: they were freed already, and a write that the disk silently lost can make them appear again. A page that
 * cannot be read keeps what it names out of use, counted as used. */
void tmp_index_free(struct tmp_stream *stream)
{
    struct tmp_space *space = stream->ctx.temp;
    struct tmp_index_frame stack[TMP_HEIGHT_MAX];
    uint32_t height = stream->height;
    for (uint32_t root = 0; root < TMP_ROOT_ENTRIES; root++) {
        uint64_t value = stream->root[root];
        uint64_t first = root * tmp_span(height);
        stream->root[root] = 0;
        if (value == 0) continue;
        if (height == 0) {
            tmp_extent_give(space, value - 1);
            continue;
        }
        uint32_t depth = 1;
        stack[0] = (struct tmp_index_frame){.extent = value - 1, .first = first};
        while (depth > 0) {
            struct tmp_index_frame *top = &stack[depth - 1];
            uint32_t level = height - depth + 1;
            if (top->frame == nullptr && tmp_index_pin(stream, top->extent, &top->frame) != CN_OK)
                top->slot = TMP_FANOUT;
            if (top->slot == TMP_FANOUT) {
                if (top->frame != nullptr) buf_unfix(space->pool, top->frame, BUF_PIN);
                tmp_page_extent_free(space, top->extent);
                depth--;
                continue;
            }
            uint64_t span = tmp_span(level - 1);
            uint64_t child_first = top->first + top->slot * span;
            uint64_t entry = tmp_entry(buf_data(top->frame), top->slot++);
            if (entry == 0 || child_first + span <= stream->released) continue;
            if (level == 1)
                tmp_extent_give(space, entry - 1);
            else
                stack[depth++] = (struct tmp_index_frame){.extent = entry - 1, .first = child_first};
        }
    }
    stream->height = 0;
}

/* Checks that the height is the least one that holds the extents, and that the root names, inside the file, exactly the
 * subtrees that still hold unreleased extents. */
const char *tmp_index_refusal(const struct tmp_stream *stream, uint64_t file_extents)
{
    uint64_t last = stream->completed == 0 ? 0 : stream->completed - 1;
    if (stream->height > TMP_HEIGHT_MAX || last / tmp_span(stream->height) >= TMP_ROOT_ENTRIES ||
        (stream->height > 0 && last / tmp_span(stream->height - 1) < TMP_ROOT_ENTRIES))
        return "saved temp stream with a bad height";
    uint64_t span = tmp_span(stream->height);
    for (uint32_t i = 0; i < TMP_ROOT_ENTRIES; i++) {
        uint64_t first = i * span, value = stream->root[i];
        bool live = first < stream->completed && first + span > stream->released;
        // An empty entry wraps past the file.
        if (live ? value - 1 >= file_extents : value != 0) return "saved temp stream with a bad root entry";
    }
    return nullptr;
}
