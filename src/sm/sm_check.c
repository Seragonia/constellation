/* The space map walked for the page check: its own pages and the runs of allocated pages, in page order. */
#include <string.h>

#include "sm.h"

enum : uint32_t {
    SMC_BITMAP_AT = FMT_SM_LEAF_BITMAP_OFFSET,
    SMC_N_AT = 28,
    SMC_FREE_AT = 30,
    SMC_ENTRY_BYTES = FMT_SM_INDEX_ENTRY_BYTES,
    SMC_ENTRIES = FMT_SM_INDEX_ENTRIES,
};

static uint32_t rd_u16_at(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

static uint64_t child_span(uint32_t height, uint32_t depth)
{
    uint64_t span = 1;
    for (uint32_t lvl = depth + 1; lvl < height; lvl++) span *= SMC_ENTRIES;
    return span;
}

static cn_status fix_map_page(struct sm *map, fmt_pref pref, uint8_t type, buf_frame **out)
{
    return buf_fix(map->pool, map->slot, pref, type, 0, BUF_SHARED, out);
}

static cn_status next_leaf(struct sm *map, struct sm_check_cursor *c, sm_check_visit_fn *visit, void *ctx,
                           fmt_pref *leaf, uint64_t *leaf_index, bool *found)
{
    *found = false;
    os_mutex_lock(&map->mutex);
    const fmt_pref root = map->root;
    const uint32_t height = map->height;
    os_mutex_unlock(&map->mutex);
    if (!c->started) {
        c->started = true;
        if (root.page_id != 0 && height != 0 && height <= FMT_SM_HEIGHT_MAX) {
            c->stack[0] = (struct sm_check_node){.pref = root};
            c->depth = 1;
        }
    }
    while (c->depth > 0) {
        struct sm_check_node *node = &c->stack[c->depth - 1];
        const bool is_leaf = node->depth + 1 == height;
        if (!node->visited && visit != nullptr) {
            CN_TRY(visit(ctx, node->pref.page_id, 0));
        }
        node->visited = true;
        if (is_leaf) {
            *leaf = node->pref;
            *leaf_index = node->first_leaf;
            c->depth--;
            *found = true;
            return CN_OK;
        }
        if (!node->entered) {
            buf_frame *frame = nullptr;
            cn_status status = fix_map_page(map, node->pref, FMT_PAGE_SM_INDEX, &frame);
            if (status == CN_ERR_CORRUPT_PAGE) {
                c->corrupt_page = node->pref.page_id;
                c->depth--;
                return status;
            }
            CN_TRY(status);
            const uint32_t n = rd_u16_at(buf_data(frame) + SMC_N_AT);
            const bool valid = n != 0 && n <= SMC_ENTRIES &&
                               rd_u16_at(buf_data(frame) + SMC_FREE_AT) == FMT_PAGE_HDR_BYTES + n * SMC_ENTRY_BYTES;
            buf_unfix(map->pool, frame, BUF_SHARED);
            if (!valid) {
                c->corrupt_page = node->pref.page_id;
                c->depth--;
                return CN_ERR_CORRUPT_PAGE;
            }
            node->n = n;
            node->entered = true;
        }
        if (node->next == node->n) {
            c->depth--;
            continue;
        }
        buf_frame *frame = nullptr;
        cn_status status = fix_map_page(map, node->pref, FMT_PAGE_SM_INDEX, &frame);
        if (status == CN_ERR_CORRUPT_PAGE) {
            c->corrupt_page = node->pref.page_id;
            c->depth--;
            return status;
        }
        CN_TRY(status);
        const uint8_t *pos = buf_data(frame) + FMT_PAGE_HDR_BYTES + (size_t)node->next * SMC_ENTRY_BYTES;
        fmt_pref child = {0, 0};
        for (uint32_t i = 0; i < 8; i++) {
            child.page_id |= (uint64_t)pos[i] << (8 * i);
            child.write_gen |= (uint64_t)pos[8 + i] << (8 * i);
        }
        buf_unfix(map->pool, frame, BUF_SHARED);
        const uint64_t first = node->first_leaf + node->next * child_span(height, node->depth);
        const uint32_t child_depth = node->depth + 1;
        const fmt_pref parent = node->pref;
        node->next++;
        if (child.page_id == 0) {
            c->corrupt_page = parent.page_id;
            return CN_ERR_CORRUPT_PAGE;
        }
        c->stack[c->depth] = (struct sm_check_node){.pref = child, .depth = child_depth, .first_leaf = first};
        c->depth++;
    }
    return CN_OK;
}

cn_status sm_check_pages(struct sm *map, struct sm_check_cursor *c, sm_check_visit_fn *visit, void *ctx, bool *done)
{
    fmt_pref leaf;
    uint64_t leaf_index = 0;
    bool found = false;
    cn_status status = next_leaf(map, c, visit, ctx, &leaf, &leaf_index, &found);
    if (status != CN_OK) return status;
    *done = !found;
    return CN_OK;
}

cn_status sm_check_runs(struct sm *map, struct sm_check_cursor *c, uint64_t *first, uint64_t *n, bool *found)
{
    *found = false;
    for (;;) {
        if (!c->leaf_open) {
            fmt_pref leaf;
            uint64_t leaf_index = 0;
            bool more = false;
            cn_status status = next_leaf(map, c, nullptr, nullptr, &leaf, &leaf_index, &more);
            if (status != CN_OK && status != CN_ERR_CORRUPT_PAGE) return status;
            if (status == CN_ERR_CORRUPT_PAGE || !more) {
                // A run that reached a dropped subtree, or the map's end, is closed here.
                if (c->run_open) {
                    *first = c->run_first;
                    *n = c->run_n;
                    c->run_open = false;
                    *found = true;
                }
                return status;
            }
            c->leaf_open = true;
            c->leaf = leaf;
            c->leaf_base = leaf_index * FMT_SM_LEAF_PAGES;
            c->pos = 0;
        }
        buf_frame *frame = nullptr;
        cn_status status = fix_map_page(map, c->leaf, FMT_PAGE_SM_LEAF, &frame);
        if (status != CN_OK) {
            if (status != CN_ERR_CORRUPT_PAGE) return status;
            c->corrupt_page = c->leaf.page_id;
            c->leaf_open = false;
            if (c->run_open) {
                *first = c->run_first;
                *n = c->run_n;
                c->run_open = false;
                *found = true;
            }
            return CN_ERR_CORRUPT_PAGE;
        }
        const uint8_t *bits = buf_data(frame) + SMC_BITMAP_AT;
        for (; c->pos < FMT_SM_LEAF_PAGES; c->pos++) {
            const bool set = (bits[c->pos / 8] >> (c->pos % 8) & 1) != 0;
            if (set) {
                if (!c->run_open) {
                    c->run_open = true;
                    c->run_first = c->leaf_base + c->pos;
                    c->run_n = 0;
                }
                c->run_n++;
            } else if (c->run_open) {
                *first = c->run_first;
                *n = c->run_n;
                c->run_open = false;
                c->pos++;
                buf_unfix(map->pool, frame, BUF_SHARED);
                *found = true;
                return CN_OK;
            }
        }
        buf_unfix(map->pool, frame, BUF_SHARED);
        c->leaf_open = false;
    }
}
