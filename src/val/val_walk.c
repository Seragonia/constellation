/* Depth-first walk of an inline value: lists, sets and maps with an explicit stack, paths step by step. */
#include "val_internal.h"

enum : uint8_t { WALK_START, WALK_RUN, WALK_LAST, WALK_DONE };
enum : uint8_t { PATH_NONE, PATH_FIRST, PATH_STEP, PATH_STASHED };
enum : uint32_t { FRAME_END_BITS = 11, FRAME_LEFT_BITS = 12, FRAME_LEFT_MAX = (1u << FRAME_LEFT_BITS) - 1 };
static_assert(FMT_INLINE_VALUE_MAX < 1u << FRAME_END_BITS && 2 * FMT_INLINE_VALUE_MAX <= FRAME_LEFT_MAX);

static uint32_t frame_make(uint32_t end, uint32_t left, bool map)
{
    return end | left << FRAME_END_BITS | (uint32_t)map << (FRAME_END_BITS + FRAME_LEFT_BITS);
}
static uint32_t frame_end(uint32_t frame)
{
    return frame & ((1u << FRAME_END_BITS) - 1);
}
static uint32_t frame_left(uint32_t frame)
{
    return frame >> FRAME_END_BITS & FRAME_LEFT_MAX;
}
static bool frame_map(uint32_t frame)
{
    return frame >> (FRAME_END_BITS + FRAME_LEFT_BITS) != 0;
}

static bool is_container(uint8_t tag)
{
    return tag == FMT_TAG_LIST || tag == FMT_TAG_SET || tag == FMT_TAG_MAP || tag == FMT_TAG_PATH;
}

void val_walk_init(struct val_walk *walk, const val_ref *value)
{
    *walk = (struct val_walk){.top = *value};
    if (!is_container(value->tag)) return;
    CN_ASSERT(value->u.s.len <= FMT_INLINE_VALUE_MAX);
    walk->base = value->u.s.ptr;
}

/* The container holding the next item: the innermost frame's kind, or none. */
static uint8_t walk_in(const struct val_walk *walk)
{
    if (walk->depth == 0) return VAL_IN_NONE;
    return frame_map(walk->frames[walk->depth - 1]) ? VAL_IN_MAP : VAL_IN_LIST;
}

static void restore_end(struct val_walk *walk)
{
    walk->cur.end =
        walk->depth > 0 ? walk->base + frame_end(walk->frames[walk->depth - 1]) : walk->base + walk->top.u.s.len;
}

static bool fail(struct val_walk *walk)
{
    walk->state = WALK_DONE;
    return false;
}

static bool checked(struct val_walk *walk, bool valid)
{
    if (!valid) walk->state = WALK_DONE;
    return valid;
}

/* Map keys are strings in strictly increasing byte order; each value is read past, not walked. */
static bool map_keys_sorted(base_cursor items, uint64_t count)
{
    cn_slice previous = {nullptr, 0};
    for (uint64_t i = 0; i < count; i++) {
        uint64_t len = 0;
        const uint8_t *key = nullptr;
        val_ref skipped;
        if (!base_rd_leb128(&items, &len) || !base_rd_bytes(&items, len, &key)) return false;
        cn_slice current = {key, len};
        if (i > 0 && val_bytes_order(previous, current) >= 0) return false;
        previous = current;
        if (!val_value_read(&items, true, &skipped)) return false;
    }
    return true;
}

static bool container_open(struct val_walk *walk, const val_ref *value)
{
    base_cursor body = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
    uint64_t count = 0;
    uint64_t byte_len = 0;
    uint64_t bytes = 0;
    if (!base_rd_leb128(&body, &count)) return false;
    if (value->tag == FMT_TAG_PATH) {
        if (ckd_mul(&bytes, count, (uint64_t)VAL_PATH_STEP_BYTES) || ckd_add(&bytes, bytes, (uint64_t)VAL_NODE_BYTES) ||
            bytes != base_cursor_remaining(&body))
            return false;
        walk->path_steps = count;
        walk->path_phase = PATH_FIRST;
        walk->path_end = body.end;
        walk->cur = body;
        return true;
    }
    bool map = value->tag == FMT_TAG_MAP;
    uint64_t left = map ? 2 * count : count;
    if (!base_rd_leb128(&body, &byte_len) || byte_len != base_cursor_remaining(&body) || left > FRAME_LEFT_MAX ||
        walk->depth == VAL_WALK_DEPTH || (map && !map_keys_sorted(body, count)))
        return false;
    walk->frames[walk->depth++] = frame_make((uint32_t)(body.end - walk->base), (uint32_t)left, map);
    walk->cur = body;
    return true;
}

static void node_ref(const uint8_t *bytes, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_NODE};
    memcpy(out->u.raw, bytes, VAL_NODE_BYTES);
}

/* A step is a relationship, its direction flag and the next node; the relationship must join the two nodes. */
static bool path_step(struct val_walk *walk, struct val_item *item)
{
    const uint8_t *rel = nullptr;
    const uint8_t *node = nullptr;
    uint8_t reversed = 0;
    if (!base_rd_bytes(&walk->cur, VAL_REL_BYTES, &rel) || !base_rd_u8(&walk->cur, &reversed) ||
        !base_rd_bytes(&walk->cur, VAL_NODE_BYTES, &node) || reversed > 1)
        return false;
    uint64_t src = (uint64_t)val_rd_i64(rel + 8);
    uint64_t dst = (uint64_t)val_rd_i64(rel + 24);
    uint64_t node_id = (uint64_t)val_rd_i64(node + 8);
    if ((uint64_t)val_rd_i64(rel) != walk->path_graph || (uint64_t)val_rd_i64(node) != walk->path_graph ||
        (reversed ? dst : src) != walk->path_node || (reversed ? src : dst) != node_id)
        return false;
    walk->path_node = node_id;
    walk->path_steps--;
    memcpy(walk->stashed_node, node, VAL_NODE_BYTES);
    walk->path_phase = PATH_STASHED;
    item->ev = VAL_EV_SCALAR;
    item->v = (val_ref){.tag = FMT_TAG_RELATIONSHIP};
    memcpy(item->v.u.raw, rel, VAL_REL_BYTES);
    item->reversed = reversed != 0;
    return true;
}

static bool path_next(struct val_walk *walk, struct val_item *item)
{
    const uint8_t *node = nullptr;
    item->in = VAL_IN_PATH;
    switch (walk->path_phase) {
    case PATH_FIRST:
        if (!base_rd_bytes(&walk->cur, VAL_NODE_BYTES, &node)) return false;
        walk->path_graph = (uint64_t)val_rd_i64(node);
        walk->path_node = (uint64_t)val_rd_i64(node + 8);
        walk->path_phase = PATH_STEP;
        item->ev = VAL_EV_SCALAR;
        node_ref(node, &item->v);
        return true;
    case PATH_STASHED:
        walk->path_phase = PATH_STEP;
        item->ev = VAL_EV_SCALAR;
        node_ref(walk->stashed_node, &item->v);
        return true;
    default:
        if (walk->path_steps > 0) return path_step(walk, item);
        if (walk->cur.p != walk->path_end) return false;
        walk->path_phase = PATH_NONE;
        restore_end(walk);
        item->ev = VAL_EV_END;
        item->v.tag = FMT_TAG_PATH;
        item->in = walk_in(walk);
        return true;
    }
}

static bool map_key_read(struct val_walk *walk, struct val_item *item)
{
    uint64_t len = 0;
    const uint8_t *key = nullptr;
    if (!base_rd_leb128(&walk->cur, &len) || !base_rd_bytes(&walk->cur, len, &key) || base_utf8_check(key, len) != len)
        return false;
    item->ev = VAL_EV_KEY;
    item->v = (val_ref){.tag = FMT_TAG_STRING, .u.s = {key, len}};
    return true;
}

static bool frame_next(struct val_walk *walk, struct val_item *item)
{
    uint32_t frame = walk->frames[walk->depth - 1];
    uint32_t left = frame_left(frame);
    bool map = frame_map(frame);
    item->in = map ? VAL_IN_MAP : VAL_IN_LIST;
    if (left == 0) {
        if (walk->cur.p != walk->base + frame_end(frame)) return false;
        walk->depth--;
        restore_end(walk);
        item->ev = VAL_EV_END;
        item->v.tag = map ? FMT_TAG_MAP : FMT_TAG_LIST;
        item->in = walk_in(walk);
        return true;
    }
    walk->frames[walk->depth - 1] = frame_make(frame_end(frame), left - 1, map);
    if (map && left % 2 == 0) return map_key_read(walk, item);
    if (!val_value_read(&walk->cur, true, &item->v)) return false;
    item->ev = VAL_EV_SCALAR;
    if (!is_container(item->v.tag)) return true;
    item->ev = VAL_EV_BEGIN;
    return container_open(walk, &item->v);
}

bool val_walk_next(struct val_walk *walk, struct val_item *item)
{
    *item = (struct val_item){0};
    switch (walk->state) {
    case WALK_START:
        item->v = walk->top;
        walk->state = WALK_RUN;
        if (!is_container(walk->top.tag)) {
            walk->state = WALK_LAST;
            item->ev = VAL_EV_SCALAR;
            return true;
        }
        item->ev = VAL_EV_BEGIN;
        return checked(walk, container_open(walk, &walk->top));
    case WALK_RUN: break;
    default:
        walk->state = WALK_DONE;
        item->ev = VAL_EV_DONE;
        return true;
    }
    if (walk->path_phase != PATH_NONE) return checked(walk, path_next(walk, item));
    if (walk->depth == 0) {
        walk->state = WALK_DONE;
        item->ev = VAL_EV_DONE;
        return true;
    }
    return checked(walk, frame_next(walk, item));
}

bool val_walk_skip_rest(struct val_walk *walk, bool *map_null)
{
    *map_null = false;
    if (walk->path_phase != PATH_NONE) {
        walk->path_steps = 0;
        walk->path_phase = PATH_STEP;
        walk->cur.p = walk->path_end;
        return true;
    }
    CN_ASSERT(walk->depth > 0);
    uint32_t frame = walk->frames[walk->depth - 1];
    walk->frames[walk->depth - 1] = frame_make(frame_end(frame), 0, frame_map(frame));
    if (!frame_map(frame)) {
        walk->cur.p = walk->base + frame_end(frame);
        return true;
    }
    for (uint32_t left = frame_left(frame); left > 0; left--) {
        struct val_item skipped = {0};
        if (left % 2 == 0) {
            if (!map_key_read(walk, &skipped)) return fail(walk);
        } else {
            if (!val_value_read(&walk->cur, true, &skipped.v)) return fail(walk);
            *map_null = *map_null || skipped.v.tag == FMT_TAG_NULL;
        }
    }
    return true;
}
