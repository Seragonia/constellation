/* The paged containers' state and page layouts, private to pc_*.c. */
#ifndef CN_PC_INTERNAL_H
#define CN_PC_INTERNAL_H

#include "pc.h"

enum : uint32_t {
    PC_EXTENT_PAGES = TMP_EXTENT_PAGES,
    PC_DATA_BYTES = FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES - 8, /* the page's trailing container id is the last 8 bytes */
    PC_FANOUT = (FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES) / 8 -
        1, /* the layout of a tmp index page: the last u64 is the id */
    PC_HEIGHT_MAX = 8,
    PC_SLAB_ELEMS_MAX = 8192,
};

/* The array's state: the container id, the radix tree of temp pages, and in-grant slabs. Page 0 of each extent is the
 * extent header; last_plus1 names the newest extent, and each header links the one before it. */
struct pc_arr {
    struct run_ctx *ctx;
    uint64_t id;
    uint64_t size;
    uint64_t root;
    uint64_t last_plus1;
    mem_slab dir;
    uint32_t elem;
    uint32_t cur_used;
    uint32_t per_slab;
    uint32_t n_slabs;
    uint8_t height;
    uint8_t in_grant;
    uint8_t grows; /* PC_HINT_GROW: in the grant while the grant grows */
};

/* Elements per leaf page and per slab, and the capacity of a tree of the height. */
uint64_t pc_per_leaf(uint32_t elem);
uint64_t pc_capacity(uint8_t height, uint32_t elem);

/* Fixes a temp page of the container: its type, tree id and, for inner pages, its trailing id are checked. */
cn_status pc_fix(struct pc_arr *arr, uint64_t page, uint8_t type, enum buf_mode mode, buf_frame **out);
/* A new page of the container's extents, zeroed, with its header prefilled; unfixed. */
cn_status pc_page_new(struct pc_arr *arr, uint8_t type, uint64_t *page);
/* Writes entry slot of an inner page: fixes it exclusively and marks it dirty. */
cn_status pc_entry_write(struct pc_arr *arr, uint64_t node, uint32_t slot, uint64_t value);
cn_status pc_entry_read(struct pc_arr *arr, uint64_t node, uint32_t slot, uint64_t *value);
/* Frees every extent of the container's chain; none of its pages may be fixed. */
void pc_free_extents(struct pc_arr *arr);

/* Paged and in-grant element access. */
cn_status pc_paged_get(struct pc_arr *arr, uint64_t index, void *dst);
cn_status pc_paged_set(struct pc_arr *arr, uint64_t index, const void *src);
cn_status pc_array_move_to_pages(struct pc_arr *arr);
cn_status pc_array_open_state(struct pc_arr *arr, struct run_ctx *ctx, uint32_t elem, uint64_t size_hint);
void pc_array_release_slabs(struct pc_arr *arr);

#endif
