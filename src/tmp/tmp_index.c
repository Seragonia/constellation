/* A stream's extent index: TMP_ROOT_ENTRIES entries in the stream, then TEMP_INDEX pages of TMP_FANOUT entries, each
 * page alone in its extent. An entry holds an extent plus one; 0 is empty. */
#include "tmp_internal.h"

static uint64_t tmp_span(uint32_t level)
{
    uint64_t span = 1;
    for (uint32_t i = 0; i < level; i++) span *= TMP_FANOUT;
    return span;
}

/* Index pages carry the stream's id as their tree, so a page another stream left at the same place is refused. */
static uint32_t tmp_tree(const struct tmp_stream *stream)
{
    return (uint32_t)stream->id;
}

static cn_status tmp_index_fix(struct tmp_stream *stream, uint64_t extent, enum buf_mode mode, buf_frame **out)
{
    struct tmp_space *space = stream->ctx.temp;
    cn_status status = buf_fix(space->pool, space->slot, (fmt_pref){extent * TMP_EXTENT_PAGES, 0}, FMT_PAGE_TEMP_INDEX,
                               tmp_tree(stream), mode, out);
    if (status == CN_ERR_CORRUPT_PAGE || status == CN_ERR_CORRUPT_TRUNCATED) status = CN_ERR_CORRUPT_TEMP;
    CN_TRY(status);
    // buf checks neither for temp pages: the header's type is byte 4 and its tree id bytes 24 to 27.
    base_cursor cur = {buf_data(*out) + 24, buf_data(*out) + FMT_PAGE_HDR_BYTES};
    uint32_t tree = 0;
    if (buf_data(*out)[4] == FMT_PAGE_TEMP_INDEX && base_rd_u32le(&cur, &tree) && tree == tmp_tree(stream))
        return CN_OK;
    buf_unfix(space->pool, *out, mode);
    *out = nullptr;
    return base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp index page of another stream");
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
    CN_TRY(tmp_index_fix(stream, path[level + 1], BUF_SHARED, &frame));
    *value = tmp_entry(buf_data(frame), slot);
    buf_unfix(stream->ctx.temp->pool, frame, BUF_SHARED);
    return CN_OK;
}

static cn_status tmp_index_store(struct tmp_stream *stream, const uint64_t *path, uint32_t level, uint64_t ordinal,
                                 uint64_t value)
{
    uint32_t slot = tmp_slot(stream, level, ordinal);
    if (level == stream->height) {
        stream->root[slot] = value;
        return CN_OK;
    }
    buf_pool *pool = stream->ctx.temp->pool;
    buf_frame *frame = nullptr;
    CN_TRY(tmp_index_fix(stream, path[level + 1], BUF_EXCLUSIVE, &frame));
    base_wcursor cur = {buf_data(frame) + FMT_PAGE_HDR_BYTES + 8 * (size_t)slot, buf_data(frame) + FMT_PAGE_SIZE};
    bool written = base_wr_u64le(&cur, value);
    CN_ASSERT(written);
    buf_mark_dirty(pool, frame);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    return CN_OK;
}

/* path[l] for l from the height down to 1: the index pages above ordinal, TMP_NONE below an empty entry. */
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
        return status;
    }
    if (entries != nullptr) {
        base_wcursor cur = {buf_data(frame) + FMT_PAGE_HDR_BYTES, buf_data(frame) + FMT_PAGE_SIZE};
        bool written = true;
        for (uint32_t i = 0; i < TMP_ROOT_ENTRIES; i++) written = written && base_wr_u64le(&cur, entries[i]);
        CN_ASSERT(written);
    }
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
 * and stores the entry last, so a failure leaves only pages the index already names. */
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

cn_status tmp_index_release(struct tmp_stream *stream, uint64_t ordinal, uint64_t *extent)
{
    *extent = TMP_NONE;
    uint64_t path[TMP_HEIGHT_MAX + 2];
    CN_TRY(tmp_index_path(stream, ordinal, path));
    uint64_t value = 0;
    if (stream->height == 0 || path[1] != TMP_NONE) CN_TRY(tmp_index_load(stream, path, 0, ordinal, &value));
    if (value == 0) return base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp index entry missing");
    CN_TRY(tmp_index_store(stream, path, 0, ordinal, 0));
    *extent = value - 1;
    for (uint32_t level = 1; level <= stream->height && (ordinal + 1) % tmp_span(level) == 0; level++) {
        CN_TRY(tmp_index_store(stream, path, level, ordinal, 0));
        tmp_page_extent_free(stream->ctx.temp, path[level]);
    }
    return CN_OK;
}

struct tmp_index_frame {
    buf_frame *frame;
    uint64_t extent;
    uint64_t first;
    uint32_t slot;
};

/* Frees what the index names from ordinal released on, depth first, each page after its entries. Entries below
 * released are skipped: they were freed already, and a page that lost a write can still show them. A page that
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
            cn_status fixed = top->frame != nullptr ? CN_OK : tmp_index_fix(stream, top->extent, BUF_PIN, &top->frame);
            if (fixed != CN_OK) {
                // Dropping a page a failed write lost lets the pool serve the file's other pages again.
                if (fixed != CN_ERR_CORRUPT_TEMP &&
                    buf_pages_detach(space->pool, space->slot, top->extent * TMP_EXTENT_PAGES, TMP_EXTENT_PAGES))
                    tmp_extent_give(space, top->extent);
                depth--;
                continue;
            }
            if (top->slot == TMP_FANOUT) {
                buf_unfix(space->pool, top->frame, BUF_PIN);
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
