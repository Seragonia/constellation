/* bt's page layer and descent helpers, shared by its files. */
#ifndef CN_BT_INTERNAL_H
#define CN_BT_INTERNAL_H

#include "bt.h"

enum : uint32_t {
    PS = FMT_PAGE_SIZE,
    HDR_TYPE_AT = 4,
    HDR_LEVEL_AT = 6,
    HDR_ID_AT = 8,
    HDR_GEN_AT = 16,
    HDR_TREE_AT = 24,
    HDR_N_AT = 28,
    HDR_FREE_AT = 30,
    LEAF_SLOTS_AT = 34,
    INNER_SLOTS_AT = 32,
    PACKED_DIR_AT = 34,
    LEAF_CELL_HEAD = 4,
    INNER_CELL_HEAD = 28,
    /* An inner page is full when it cannot take one more maximal cell and its slot. */
    INNER_ROOM = FMT_INNER_CELL_MAX + 2,
    LEAF_ROOM = FMT_CELL_MAX + 2,
    SLOTS_MAX = 512,
    KEY_BUF = FMT_INNER_KEY_MAX + 2,
    VAL_MAX = FMT_INLINE_VALUE_MAX + 1,
    LOB_BYTES = 32,
    DELTA_ADD = 0x02,
    BT_CLEAN_BATCH = 16, /* pages one cleaning step writes when no clean frame is left */
};

/* Tree statuses inside bt: a restart after the miss was read, or one in exclusive mode. */
enum : cn_status { BT_RESTART = 1000u, BT_PESSIMISTIC = 1001u };

static inline uint16_t pg_u16(const uint8_t *ptr)
{
    return (uint16_t)(ptr[0] | ptr[1] << 8);
}

static inline void pg_put16(uint8_t *ptr, uint32_t val)
{
    ptr[0] = (uint8_t)val;
    ptr[1] = (uint8_t)(val >> 8);
}

static inline uint64_t pg_u64(const uint8_t *ptr)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val |= (uint64_t)ptr[i] << (8 * i);
    return val;
}

static inline void pg_put64(uint8_t *ptr, uint64_t val)
{
    for (uint32_t i = 0; i < 8; i++) ptr[i] = (uint8_t)(val >> (8 * i));
}

static inline uint32_t pg_n(const uint8_t *page)
{
    return pg_u16(page + HDR_N_AT);
}

static inline uint32_t pg_level(const uint8_t *page)
{
    return pg_u16(page + HDR_LEVEL_AT);
}

static inline fmt_pref pg_pref(const uint8_t *page)
{
    return (fmt_pref){pg_u64(page + HDR_ID_AT), pg_u64(page + HDR_GEN_AT)};
}

static inline bool pref_eq(fmt_pref lhs, fmt_pref rhs)
{
    return lhs.page_id == rhs.page_id && lhs.write_gen == rhs.write_gen;
}

/* Byte order, a shorter key first when it prefixes the other. */
static inline int key_cmp(cn_slice lhs, cn_slice rhs)
{
    uint64_t n = lhs.len < rhs.len ? lhs.len : rhs.len;
    int cmp = n == 0 ? 0 : memcmp(lhs.ptr, rhs.ptr, n);
    return cmp != 0 ? cmp : (lhs.len < rhs.len ? -1 : lhs.len > rhs.len);
}

static inline uint32_t slots_at(bool inner)
{
    return inner ? INNER_SLOTS_AT : LEAF_SLOTS_AT;
}

/* bt_page.c: untrusted page bytes. A page that passes page_valid and whose cells decode cannot make bt trap. */
bool page_valid(const uint8_t *page, uint8_t type, uint32_t tree_id, uint32_t level);
bool frame_valid(buf_frame *frame, uint8_t type, uint32_t tree_id, uint32_t level);
bool leaf_cell(const uint8_t *page, uint32_t idx, struct fmt_leaf_cell *out);
bool inner_cell(const uint8_t *page, uint32_t idx, struct fmt_inner_cell *out);
uint32_t cell_size(const uint8_t *page, uint32_t idx, bool inner);
/* Free bytes once compacted, or UINT32_MAX when the cells overrun the page (corrupt). */
uint32_t page_room(const uint8_t *page, bool inner);
bool page_compact(uint8_t *page, bool inner);
/* First slot whose key is >= key (or > key when after); n when none. False on a cell that does not decode. */
bool leaf_find(const uint8_t *page, cn_slice key, bool after, uint32_t *slot, bool *equal);
/* The entry whose range holds key: the last with key_i <= key, or < key when before. */
bool inner_find(const uint8_t *page, cn_slice key, bool before, uint32_t *entry);
/* Inserts a cell at slot i; the caller checked page_room. */
void leaf_insert(uint8_t *page, uint32_t idx, cn_slice key, cn_slice val, bool lob);
void inner_insert(uint8_t *page, uint32_t idx, const struct fmt_inner_cell *cell);
void slot_remove(uint8_t *page, uint32_t idx, bool inner);
void inner_set_child(uint8_t *page, uint32_t idx, fmt_pref child);
/* Appends cell i of src to dst as raw bytes; the caller checked the room. */
void cell_append(uint8_t *dst, const uint8_t *src, uint32_t idx, bool inner);
/* Keeps the first n slots; their cells' space is reclaimed by the next compaction. */
void slots_truncate(uint8_t *page, uint32_t n, bool inner);
void leaf_init(uint8_t *page);
void inner_init(uint8_t *page, uint32_t level);
/* The shortest prefix of high that is above low, into out; its length. */
uint32_t separator(cn_slice low, cn_slice high, uint8_t *out);
/* Packed leaves: block i's directory entry, and its first row's key columns as 8-byte big-endian words. */
bool packed_block(const uint8_t *page, uint32_t idx, uint32_t *off, uint32_t *n_rows, uint32_t *len);
bool packed_first_key(const uint8_t *page, uint32_t idx, uint8_t key_cols, uint8_t *out, uint32_t *len);
void key_of_columns(const uint64_t *cols, uint8_t key_cols, uint8_t *out);

/* bt_cursor.c and bt_write.c: one fix of a tree page during a descent. */
struct bt_fix {
    buf_pool *pool;
    struct sm *sm;
    const bt_tree *tree;
    bt_cursor *miss; /* guard mode: misses return CN_MISS */
    struct sm_edit *edit;
    uint64_t release_gen;
    uint32_t io_retries;
};

uint8_t page_type_at(const bt_tree *tree, uint32_t level);
/* Never waits: false when not resident. A resident page that fails its checks is corrupt. */
cn_status fix_resident(struct bt_fix *fix, fmt_pref pref, uint32_t level, enum buf_mode mode, buf_frame **out,
                       bool *resident);
/* Holding nothing: reads the missing page, or in guard mode starts its read and returns CN_MISS. BT_RESTART when the
 * descent should start again. */
cn_status fix_missing(struct bt_fix *fix, fmt_pref pref, uint32_t level);
void cursor_set_miss(bt_cursor *cursor, buf_pool *pool, struct sm *map, const bt_tree *tree, fmt_pref pref,
                     uint8_t type);
/* The tree's root reference and height, read under root_latch. */
void tree_root(const bt_tree *tree, fmt_pref *root, uint32_t *height);

/* bt_build.c: the static table of packed keyspaces, from 04-format.md's registry. */
struct packed_form {
    uint16_t keyspace;
    bool has_value;
    uint8_t summary_kind;   /* 0 none, 1 kinds 1-3 from the caller's row summaries, 4 signature */
    uint8_t summary_column; /* for kind 4 */
};
const struct packed_form *packed_form_of(uint16_t keyspace);

/* bt_write.c, shared with bt_meta.c and the maintenance steps. */
uint32_t write_pages(uint32_t height, const struct sm *map);
/* Unlinks the pages of a partial free plan from the leftmost page that keeps entries. */
cn_status write_trim_left(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree,
                          const struct bt_free_plan *plan);
/* lob.c: the pages a database large value names, for release; false on a read failure (recorded when corrupt). */
struct lob_tail {
    uint64_t new_len;
    uint32_t n_pages;
    uint64_t pages[96];
    uint64_t gens[96];
};
cn_status lob_release_plan(buf_pool *pool, struct sm *map, const struct fmt_lob *lob, struct lob_tail *out);

#endif
