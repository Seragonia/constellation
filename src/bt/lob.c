/* Large values: data pages under an index of fan-out 254, written in order, read by offset, released from the end. */
#include "bt_internal.h"

#include "tmp.h"

enum : uint32_t {
    DATA_BYTES = PS - FMT_PAGE_HDR_BYTES,
    FANOUT = DATA_BYTES / 16,
    RUN_PAGES = 64,
    INDEX_AT = PS,
    EDIT_AT = INDEX_AT + FMT_LOB_DEPTH_MAX * PS,
};

static_assert(EDIT_AT + sizeof(struct sm_edit) <= MEM_SLAB_BYTES);

static uint8_t *slab_data(struct lob_writer *writer)
{
    return (uint8_t *)writer->slab.ptr;
}

static uint8_t *slab_index(struct lob_writer *writer, uint32_t level)
{
    return (uint8_t *)writer->slab.ptr + INDEX_AT + (size_t)level * PS;
}

static struct sm_edit *slab_edit(struct lob_writer *writer)
{
    return (struct sm_edit *)((uint8_t *)writer->slab.ptr + EDIT_AT);
}

static buf_pool *pool_of(const struct lob_target *target)
{
    return target->meta != nullptr ? target->sm->pool : target->ctx->pool;
}

cn_status lob_write_begin(struct lob_writer *writer, const struct lob_target *target, uint8_t inner_tag)
{
    memset(writer, 0, sizeof *writer);
    writer->target = *target;
    writer->inner_tag = inner_tag;
    writer->file = target->meta != nullptr ? target->sm->slot : tmp_space_slot(target->ctx->temp);
    CN_TRY(mem_slab_get(target->ctx->runtime, target->ctx->account, &writer->slab));
    writer->started = true;
    return CN_OK;
}

/* The next page id: database pages come from the owner's staged runs, temp pages from an extent of their kind. */
static cn_status page_take(struct lob_writer *writer, bool index, uint64_t *page)
{
    uint32_t row = writer->target.meta != nullptr ? 0 : index;
    if (writer->run_used[row] == writer->run_pages[row]) {
        uint64_t first = 0;
        if (writer->target.meta != nullptr) {
            memset(slab_edit(writer), 0, sizeof(struct sm_edit));
            CN_TRY(bt_meta_stage_run(writer->target.meta, writer->target.sm, slab_edit(writer), writer->target.owner,
                                     writer->build, RUN_PAGES, (enum sm_class)writer->cls, &writer->wait, &first));
            writer->run_pages[row] = RUN_PAGES;
        } else {
            CN_TRY(tmp_pages_alloc((struct run_ctx *)writer->target.ctx, TMP_EXTENT_PAGES, &first));
            writer->run_pages[row] = TMP_EXTENT_PAGES;
        }
        writer->run_first[row] = first;
        writer->run_used[row] = 0;
    }
    *page = writer->run_first[row] + writer->run_used[row]++;
    return CN_OK;
}

static cn_status page_write(struct lob_writer *writer, bool index, const uint8_t *body, uint32_t len, uint32_t n,
                            fmt_pref *out)
{
    uint64_t page = 0;
    CN_TRY(page_take(writer, index, &page));
    buf_frame *frame = nullptr;
    buf_pool *pool = pool_of(&writer->target);
    CN_TRY(buf_new(pool, writer->file, page, index ? FMT_PAGE_LOB_INDEX : FMT_PAGE_LOB_DATA, 0, &frame));
    uint8_t *data = buf_data(frame);
    memcpy(data + FMT_PAGE_HDR_BYTES, body, len);
    pg_put16(data + HDR_N_AT, n);
    pg_put16(data + HDR_FREE_AT, FMT_PAGE_HDR_BYTES + len);
    *out = pg_pref(data);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    return CN_OK;
}

static void entry_push(struct lob_writer *writer, uint32_t level, fmt_pref pref)
{
    uint8_t *pos = slab_index(writer, level) + (size_t)writer->n_index[level]++ * 16;
    base_put_le64(pos, pref.page_id);
    base_put_le64(pos + 8, pref.write_gen);
}

static cn_status level_flush(struct lob_writer *writer, uint32_t level)
{
    fmt_pref pref;
    CN_TRY(page_write(writer, true, slab_index(writer, level), writer->n_index[level] * 16, writer->n_index[level],
                      &pref));
    writer->n_index[level] = 0;
    entry_push(writer, level + 1, pref);
    return CN_OK;
}

/* Full index pages are written before the next page is taken, so pages are allocated in post-order and each extent's
 * pages are contiguous in a walk. Resumable after CN_WAIT. */
static cn_status settle(struct lob_writer *writer)
{
    for (uint32_t level = 0; level + 1 < FMT_LOB_DEPTH_MAX; level++)
        if (writer->n_index[level] == FANOUT) CN_TRY(level_flush(writer, level));
    return CN_OK;
}

static cn_status data_flush(struct lob_writer *writer)
{
    CN_TRY(settle(writer));
    fmt_pref pref;
    CN_TRY(page_write(writer, false, slab_data(writer), writer->data_used, 0, &pref));
    writer->data_used = 0;
    entry_push(writer, 0, pref);
    return CN_OK;
}

cn_status lob_write(struct lob_writer *writer, cn_slice bytes)
{
    uint64_t pos = writer->resume;
    writer->resume = 0;
    while (pos < bytes.len) {
        if (writer->data_used == DATA_BYTES) {
            cn_status status = data_flush(writer);
            if (status == CN_WAIT) writer->resume = pos;
            CN_TRY(status);
        }
        uint64_t n =
            bytes.len - pos < DATA_BYTES - writer->data_used ? bytes.len - pos : DATA_BYTES - writer->data_used;
        memcpy(slab_data(writer) + writer->data_used, bytes.ptr + pos, n);
        writer->data_used += (uint32_t)n;
        writer->len += n;
        pos += n;
    }
    return CN_OK;
}

static uint32_t top_level(const struct lob_writer *writer)
{
    uint32_t top = 0;
    for (uint32_t level = 0; level < FMT_LOB_DEPTH_MAX; level++)
        if (writer->n_index[level] != 0) top = level;
    return top;
}

static void writer_drop(struct lob_writer *writer)
{
    if (writer->slab.ptr != nullptr)
        mem_slab_put(writer->target.ctx->runtime, writer->target.ctx->account, writer->slab);
    writer->slab.ptr = nullptr;
    writer->started = false;
}

cn_status lob_write_end(struct lob_writer *writer, lob_loc *out)
{
    memset(out, 0, sizeof *out);
    if (writer->len == 0) return CN_ERR_ARGUMENT;
    if (writer->data_used != 0) CN_TRY(data_flush(writer));
    // Writes the partial pages bottom-up until one reference is left on top.
    uint32_t level = 0;
    for (; level != top_level(writer) || writer->n_index[level] != 1; level++) {
        CN_ASSERT(level + 1 < FMT_LOB_DEPTH_MAX);
        if (writer->n_index[level] != 0) CN_TRY(level_flush(writer, level));
    }
    if (writer->target.meta != nullptr && writer->run_used[0] < writer->run_pages[0]) {
        memset(slab_edit(writer), 0, sizeof(struct sm_edit));
        CN_TRY(bt_meta_stage_trim(writer->target.meta, writer->target.sm, slab_edit(writer), writer->target.owner,
                                  writer->build, writer->run_first[0], writer->run_used[0], &writer->wait));
        writer->run_pages[0] = writer->run_used[0];
    }
    const uint8_t *top = slab_index(writer, level);
    out->lob = (struct fmt_lob){.root = {base_le64(top), base_le64(top + 8)},
                                .len = writer->len,
                                .depth = (uint8_t)level,
                                .inner_tag = writer->inner_tag};
    out->file = writer->file;
    out->lease = buf_file_lease(pool_of(&writer->target), writer->file);
    if (writer->target.meta == nullptr) writer->run_pages[0] = writer->run_pages[1] = 0;
    writer_drop(writer);
    return CN_OK;
}

/* ---- walks ---- */

static uint64_t span_of(uint32_t level)
{
    uint64_t span = 1;
    for (uint32_t i = 1; i < level; i++) span *= FANOUT;
    return span;
}

static uint64_t data_pages(uint64_t len)
{
    return len / DATA_BYTES + (len % DATA_BYTES != 0);
}

uint64_t lob_all_pages(const struct fmt_lob *lob)
{
    uint64_t level = data_pages(lob->len), pages = level;
    for (uint32_t i = 0; i < lob->depth; i++) {
        level = level / FANOUT + (level % FANOUT != 0);
        pages += level;
    }
    return pages;
}

struct walk {
    buf_pool *pool;
    struct sm *sm; /* the database's, to record corruption; null for a temp value */
    uint8_t file;
    uint32_t lease;
    bool exact; /* a live value: every index page holds exactly the entries its range needs */
    bool lost;  /* a temp drop: a page whose write failed is read from the frame buf kept */
};

static cn_status walk_fix(const struct walk *walk, fmt_pref pref, uint8_t type, buf_frame **out)
{
    cn_status status = buf_fix_leased(walk->pool, walk->file, walk->lease, pref, type, 0, BUF_SHARED, out);
    // Otherwise one lost index page would keep every extent below it until the temp file closes.
    if (status != CN_OK && status != CN_ERR_HANDLE_CLOSED && walk->lost &&
        buf_fix_lost(walk->pool, walk->file, pref.page_id, out)) {
        buf_latch(walk->pool, *out, BUF_SHARED);
        return CN_OK;
    }
    if (status == CN_ERR_CORRUPT_PAGE && walk->sm != nullptr) sm_corruption_seen(walk->sm, pref.page_id);
    return status;
}

/* The references from the root down to data page k: path[0] is the root and path[depth] the data page. A release walks
 * a value whose index pages may list entries past its shortened length. */
static cn_status lob_path(const struct walk *walk, const struct fmt_lob *lob, uint64_t kid, fmt_pref *path)
{
    uint64_t n_data = data_pages(lob->len), base = 0;
    path[0] = lob->root;
    for (uint32_t level = lob->depth; level >= 1; level--) {
        uint64_t span = span_of(level), child = (kid - base) / span;
        uint64_t need = (n_data - base + span - 1) / span;
        need = need < FANOUT ? need : FANOUT;
        buf_frame *frame = nullptr;
        fmt_pref pref = path[lob->depth - level];
        CN_TRY(walk_fix(walk, pref, FMT_PAGE_LOB_INDEX, &frame));
        const uint8_t *page = buf_data(frame);
        uint32_t n = pg_n(page);
        bool valid = child < FANOUT && (walk->exact ? n == need : n >= need) && n <= FANOUT &&
                     pg_u16(page + HDR_FREE_AT) == FMT_PAGE_HDR_BYTES + n * 16 && pg_level(page) == 0;
        if (valid) {
            const uint8_t *pos = page + FMT_PAGE_HDR_BYTES + child * 16;
            path[lob->depth - level + 1] = (fmt_pref){base_le64(pos), base_le64(pos + 8)};
            valid = path[lob->depth - level + 1].page_id != 0 || walk->sm == nullptr;
        }
        buf_unfix(walk->pool, frame, BUF_SHARED);
        if (!valid) {
            if (walk->sm != nullptr) sm_corruption_seen(walk->sm, pref.page_id);
            return CN_ERR_CORRUPT_PAGE;
        }
        base += child * span;
    }
    return CN_OK;
}

lob_loc lob_loc_of(buf_pool *pool, const struct sm *map, const struct fmt_lob *lob)
{
    return (lob_loc){.lob = *lob, .file = map->slot, .lease = buf_file_lease(pool, map->slot)};
}

/* Asks buf for the data pages after kid that its level-1 page lists, at most BUF_PREFETCH_MAX, so a long read waits on
 * one batch of reads instead of one read per page. This is only a hint, and a failure leaves the pages to the reads. */
static void lob_read_ahead(const struct walk *walk, const struct fmt_lob *lob, fmt_pref index, uint64_t kid)
{
    uint64_t end = kid - kid % FANOUT + FANOUT, n_data = data_pages(lob->len);
    end = end < n_data ? end : n_data;
    buf_frame *frame = nullptr;
    uint64_t first = kid + 1;
    if (walk->sm == nullptr) {
        first = kid;
        uint64_t next = kid - kid % TMP_EXTENT_PAGES + TMP_EXTENT_PAGES;
        if (end > next) end = next;
    }
    if (first >= end || walk_fix(walk, index, FMT_PAGE_LOB_INDEX, &frame) != CN_OK) return;
    const uint8_t *page = buf_data(frame);
    fmt_pref ahead[BUF_PREFETCH_MAX];
    uint32_t count = 0;
    for (uint64_t k = first; k < end && count < BUF_PREFETCH_MAX && k % FANOUT < pg_n(page); k++) {
        const uint8_t *pos = page + FMT_PAGE_HDR_BYTES + (k % FANOUT) * 16;
        fmt_pref pref = {base_le64(pos), base_le64(pos + 8)};
        if (pref.page_id == 0 && walk->sm != nullptr) break;
        uint32_t slot = count++;
        for (; slot > 0 && ahead[slot - 1].page_id > pref.page_id; slot--) ahead[slot] = ahead[slot - 1];
        ahead[slot] = pref;
    }
    buf_unfix(walk->pool, frame, BUF_SHARED);
    if (count != 0) buf_prefetch(walk->pool, walk->file, ahead, count);
}

cn_status lob_read(buf_pool *pool, struct sm *map, const lob_loc *loc, uint64_t off, uint8_t *dst, uint32_t cap,
                   uint32_t *n)
{
    *n = 0;
    const struct fmt_lob *lob = &loc->lob;
    if (off > lob->len || lob->depth >= FMT_LOB_DEPTH_MAX) return CN_ERR_ARGUMENT;
    if (off == lob->len) return CN_EOF;
    struct walk walk = {pool, map != nullptr && map->slot == loc->file ? map : nullptr, loc->file, loc->lease, true,
                        false};
    fmt_pref path[FMT_LOB_DEPTH_MAX + 1];
    uint64_t n_data = data_pages(lob->len);
    const uint64_t first_kid = off / DATA_BYTES;
    while (*n < cap && off < lob->len) {
        uint64_t kid = off / DATA_BYTES;
        CN_TRY(lob_path(&walk, lob, kid, path));
        const uint64_t at = off - kid * DATA_BYTES;
        const bool boundary =
            walk.sm == nullptr ? kid % TMP_EXTENT_PAGES == 0 || kid % FANOUT == 0 : kid % (BUF_PREFETCH_MAX / 2) == 0;
        if (lob->depth > 0 && ((kid == first_kid && at + (cap - *n) > DATA_BYTES) || (at == 0 && boundary)))
            lob_read_ahead(&walk, lob, path[lob->depth - 1], kid);
        buf_frame *frame = nullptr;
        CN_TRY(walk_fix(&walk, path[lob->depth], FMT_PAGE_LOB_DATA, &frame));
        const uint8_t *page = buf_data(frame);
        uint64_t used = kid + 1 < n_data ? DATA_BYTES : lob->len - kid * DATA_BYTES;
        if (pg_u16(page + HDR_FREE_AT) != FMT_PAGE_HDR_BYTES + used || pg_n(page) != 0 || pg_level(page) != 0) {
            buf_unfix(pool, frame, BUF_SHARED);
            if (walk.sm != nullptr) sm_corruption_seen(map, path[lob->depth].page_id);
            return CN_ERR_CORRUPT_PAGE;
        }
        uint64_t take = used - at;
        take = take < cap - *n ? take : cap - *n;
        memcpy(dst + *n, page + FMT_PAGE_HDR_BYTES + at, take);
        buf_unfix(pool, frame, BUF_SHARED);
        *n += (uint32_t)take;
        off += take;
    }
    return CN_OK;
}

cn_status lob_release_plan(buf_pool *pool, struct sm *map, const struct fmt_lob *lob, struct lob_tail *out)
{
    memset(out, 0, sizeof *out);
    if (lob->depth >= FMT_LOB_DEPTH_MAX || lob->len == 0) return CN_ERR_CORRUPT_PAGE;
    struct walk walk = {pool, map, map->slot, buf_file_lease(pool, map->slot), false, false};
    fmt_pref path[FMT_LOB_DEPTH_MAX + 1];
    uint64_t kid = data_pages(lob->len) - 1;
    CN_TRY(lob_path(&walk, lob, kid, path));
    // The last data pages of the last level-1 page, then the index pages they leave empty.
    uint64_t low = lob->depth == 0 ? 0 : kid - kid % FANOUT;
    low = kid - low >= RUN_PAGES ? kid - RUN_PAGES + 1 : low;
    if (lob->depth > 0 && low < kid) {
        buf_frame *frame = nullptr;
        CN_TRY(walk_fix(&walk, path[lob->depth - 1], FMT_PAGE_LOB_INDEX, &frame));
        const uint8_t *page = buf_data(frame);
        for (uint64_t i = kid; i >= low && i <= kid; i--) {
            const uint8_t *pos = page + FMT_PAGE_HDR_BYTES + (i % FANOUT) * 16;
            out->pages[out->n_pages++] = base_le64(pos);
        }
        buf_unfix(pool, frame, BUF_SHARED);
    } else {
        out->pages[out->n_pages++] = path[lob->depth].page_id;
    }
    for (uint32_t level = 1; level <= lob->depth; level++) {
        if (low % (span_of(level) * FANOUT) != 0 && level < lob->depth) break;
        if (level == lob->depth && low != 0) break;
        out->pages[out->n_pages++] = path[lob->depth - level].page_id;
    }
    for (uint32_t i = 0; i < out->n_pages; i++) {
        if (out->pages[i] == 0) {
            sm_corruption_seen(map, path[lob->depth > 0 ? lob->depth - 1 : 0].page_id);
            return CN_ERR_CORRUPT_PAGE;
        }
    }
    out->new_len = low * DATA_BYTES;
    return CN_OK;
}

/* ---- temp values ---- */

/* Pages in allocation order: each extent is freed when the walk leaves it, so it is freed once. A page that cannot be
 * read leaves the extents below it to the temp file's end. */
struct drop {
    struct run_ctx *ctx;
    uint64_t last[2];
    bool have[2];
};

static void drop_page(struct drop *drop, bool index, uint64_t page)
{
    uint64_t first = page - page % TMP_EXTENT_PAGES;
    if (drop->have[index] && drop->last[index] == first) return;
    if (drop->have[index]) tmp_pages_free(drop->ctx, drop->last[index], TMP_EXTENT_PAGES);
    drop->last[index] = first;
    drop->have[index] = true;
}

static void drop_end(struct drop *drop)
{
    for (uint32_t i = 0; i < 2; i++)
        if (drop->have[i]) tmp_pages_free(drop->ctx, drop->last[i], TMP_EXTENT_PAGES);
}

void lob_drop_temp(const struct run_ctx *ctx, const lob_loc *loc)
{
    struct drop drop = {(struct run_ctx *)ctx, {0}, {false}};
    struct walk walk = {ctx->pool, nullptr, loc->file, loc->lease, true, true};
    const struct fmt_lob *lob = &loc->lob;
    uint64_t n_data = data_pages(lob->len);
    fmt_pref path[FMT_LOB_DEPTH_MAX + 1];
    for (uint64_t k = 0; k < n_data; k++) {
        if (lob_path(&walk, lob, k, path) != CN_OK) break;
        drop_page(&drop, false, path[lob->depth].page_id);
        for (uint32_t level = 1; level <= lob->depth; level++) {
            uint64_t span = span_of(level);
            if ((k + 1) % (span * FANOUT) != 0 && k + 1 != n_data) break;
            drop_page(&drop, true, path[lob->depth - level].page_id);
        }
    }
    drop_end(&drop);
}

void lob_write_abort(struct lob_writer *writer)
{
    if (!writer->started) return;
    if (writer->target.meta == nullptr) {
        struct drop drop = {(struct run_ctx *)writer->target.ctx, {0}, {false}};
        // Every written page is in an extent of the current runs or below a slab entry. Extents of written index pages
        // hold only index pages, so the subtrees of the open entries are walked page by page.
        lob_loc loc = {.file = writer->file, .lease = buf_file_lease(pool_of(&writer->target), writer->file)};
        for (uint32_t level = FMT_LOB_DEPTH_MAX; level-- > 0;) {
            for (uint32_t i = 0; i < writer->n_index[level]; i++) {
                const uint8_t *pos = slab_index(writer, level) + (size_t)i * 16;
                fmt_pref pref = {base_le64(pos), base_le64(pos + 8)};
                if (level == 0) {
                    drop_page(&drop, false, pref.page_id);
                    continue;
                }
                loc.lob =
                    (struct fmt_lob){.root = pref, .len = span_of(level + 1) * DATA_BYTES, .depth = (uint8_t)level};
                struct walk walk = {pool_of(&writer->target), nullptr, loc.file, loc.lease, true, true};
                fmt_pref path[FMT_LOB_DEPTH_MAX + 1];
                uint64_t n_data = span_of(level + 1);
                for (uint64_t k = 0; k < n_data; k++) {
                    if (lob_path(&walk, &loc.lob, k, path) != CN_OK) break;
                    drop_page(&drop, false, path[level].page_id);
                    for (uint32_t lvl = 1; lvl <= level; lvl++) {
                        if ((k + 1) % (span_of(lvl) * FANOUT) != 0) break;
                        drop_page(&drop, true, path[level - lvl].page_id);
                    }
                }
            }
        }
        for (uint32_t row = 0; row < 2; row++)
            if (writer->run_pages[row] != 0) drop_page(&drop, row == 1, writer->run_first[row]);
        drop_end(&drop);
    }
    writer_drop(writer);
}
