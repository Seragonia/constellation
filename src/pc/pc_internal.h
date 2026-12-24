/* The state and page layouts of the paged containers, private to pc_*.c. */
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
    PC_AHEAD = 64, /* leaves read ahead of a scan */
};

/* The state of the array: the container id, the radix tree of temp pages, and the in-grant slabs. Page 0 of each extent
 * is the extent header. last_plus1 names the newest extent, and each header links to the one before it. */
struct pc_arr {
    struct run_ctx *ctx;
    uint64_t id;
    uint64_t size;
    uint64_t root;
    uint64_t last_plus1;
    uint64_t next_leaf; /* one past the leaf read last */
    uint64_t ahead;     /* the leaves below it were read ahead */
    mem_slab dir;
    uint32_t elem;
    uint32_t cur_used;
    uint32_t per_slab;
    uint32_t n_slabs;
    uint8_t height;
    uint8_t in_grant;
    uint8_t grows; /* PC_HINT_GROW: in the grant while the grant grows */
};

/* Number of elements per leaf page. */
uint64_t pc_per_leaf(uint32_t elem);

/* Writes entry slot of an inner page: fixes it exclusively and marks it dirty. */
cn_status pc_entry_write(struct pc_arr *arr, uint64_t node, uint32_t slot, uint64_t value);

#endif
