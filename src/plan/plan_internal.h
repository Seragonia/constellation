/* The compile arena's state and the list layout, private to plan_*.c and its tests. */
#ifndef CN_PLAN_INTERNAL_H
#define CN_PLAN_INTERNAL_H

#include "plan.h"

enum : uint32_t {
    PLAN_EXTENT_PAGES = TMP_EXTENT_PAGES,
    PLAN_IDLE_MAX = 6, /* pages kept fixed after their last unpin */
    PLAN_PAGE_END = FMT_PAGE_SIZE - 8, /* the page's last 8 bytes hold the arena id */
    PLAN_DIR_FANOUT = (FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES - 8) / 8,
    PLAN_DIR_HEIGHT_MAX = 8,
    PLAN_LIST_FANOUT = PLAN_OBJECT_MAX / 8,
};

struct plan_pin {
    uint64_t page_index;
    buf_frame *frame;
};

/* The directory maps an extent ordinal to its first temp page id plus one (0 = no extent): a radix tree of index
 * pages, each in an extent of its own, so walking it never reads a page a free already gave back. */
struct plan_arena_state {
    struct run_ctx *ctx;
    uint64_t id;
    uint64_t extents;      /* ordinals handed out, holes included */
    uint64_t page_index;   /* the data page being filled, valid when offset != 0 */
    uint64_t extent_first; /* temp page id of the newest extent's page 0 */
    uint64_t dir_root;     /* page id plus one */
    uint64_t readonly_root;
    plan_ref sem;
    uint32_t offset; /* next free byte in the data page, 0 before the first alloc */
    uint32_t extent_used;
    uint8_t dir_height;
    uint8_t readonly;
    uint8_t pin_count[PLAN_PIN_MAX];
    uint8_t pad[6];
    struct plan_pin pins[PLAN_PIN_MAX];
};
static_assert(sizeof(struct plan_arena_state) <= sizeof(struct plan_arena));

/* A list: its header object with the first items, then blocks of PLAN_LIST_FANOUT references, as a radix tree of
 * height levels. */
/* The first PLAN_LIST_INLINE items sit in the head, so the many short lists of a tree take no page-sized block. */
enum : uint32_t { PLAN_LIST_INLINE = 4 };
struct plan_list_head {
    uint64_t count;
    plan_ref root;
    uint8_t height;
    uint8_t pad[7];
    plan_ref items[PLAN_LIST_INLINE];
};

static inline struct plan_arena_state *plan_state(struct plan_arena *arena)
{
    return (struct plan_arena_state *)arena->state;
}

/* Test hook: leaves n extent ordinals unused, so the next pages sit past them in the reference space. */
void plan_arena_skip_extents(struct plan_arena *arena, uint64_t n);
cn_status plan_list_set(struct plan_arena *arena, plan_ref list, uint64_t index, plan_ref item);

#endif
