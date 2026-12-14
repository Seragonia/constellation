/* Depth-first walk of a value: lists, sets and maps with an explicit stack, paths step by step; a large one through a
 * window, its containers longer than an inline value in deep frames. */
#include "val_internal.h"

enum : uint8_t { WALK_START, WALK_RUN, WALK_LAST, WALK_DONE };
enum : uint8_t { PATH_NONE, PATH_FIRST, PATH_STEP, PATH_STASHED };
enum : uint32_t { FRAME_END_BITS = 11, FRAME_LEFT_BITS = 12, FRAME_LEFT_MAX = (1u << FRAME_LEFT_BITS) - 1 };
static_assert(FMT_INLINE_VALUE_MAX < 1u << FRAME_END_BITS && 2 * FMT_INLINE_VALUE_MAX <= FRAME_LEFT_MAX);
static_assert(FMT_INLINE_VALUE_MAX < VAL_WINDOW && VAL_WINDOW < 1u << FRAME_END_BITS);

static uint32_t frame_make(uint32_t end, uint32_t left, uint8_t tag)
{
    return end | left << FRAME_END_BITS | (uint32_t)tag << (FRAME_END_BITS + FRAME_LEFT_BITS);
}
static uint32_t frame_end(uint32_t frame)
{
    return frame & ((1u << FRAME_END_BITS) - 1);
}
static uint32_t frame_left(uint32_t frame)
{
    return frame >> FRAME_END_BITS & FRAME_LEFT_MAX;
}
static uint8_t frame_tag(uint32_t frame)
{
    return (uint8_t)(frame >> (FRAME_END_BITS + FRAME_LEFT_BITS));
}

static uint8_t inside(uint8_t tag, uint64_t left)
{
    return tag == FMT_TAG_MAP || (tag == FMT_TAG_VALUE_MAP && left % 2 != 0) ? VAL_IN_MAP : VAL_IN_LIST;
}

void val_walk_init(struct val_walk *walk, const val_ref *value, struct val_large *large)
{
    if (large != nullptr) {
        CN_ASSERT(value->tag == FMT_TAG_LOB_REF);
        val_walk_init_at(walk, large, large->loc.lob.inner_tag, 0, large->loc.lob.len);
        return;
    }
    *walk = (struct val_walk){.top = *value};
    if (!val_is_container(value->tag)) return;
    CN_ASSERT(value->u.s.len <= FMT_INLINE_VALUE_MAX);
    walk->base = value->u.s.ptr;
}

void val_walk_init_at(struct val_walk *walk, struct val_large *large, uint8_t tag, uint64_t start, uint64_t len)
{
    *walk =
        (struct val_walk){.top = {.tag = tag, .u.s = {nullptr, len}}, .large = large, .at = start, .stop = start + len};
    large->fill = start;
    walk->base = large->window;
    walk->large_end = large->window;
    walk->cur = (base_cursor){large->window, large->window};
}

static struct val_deep *deep_top(struct val_walk *walk)
{
    return &walk->deep[(walk->n_deep - 1) % VAL_DEEP_FRAMES];
}

/* The container holding the next item: the innermost frame's kind, or none. */
static uint8_t walk_in(struct val_walk *walk)
{
    if (walk->depth > 0) {
        uint32_t frame = walk->frames[walk->depth - 1];
        return inside(frame_tag(frame), frame_left(frame));
    }
    if (walk->large == nullptr || walk->n_deep == 0) return VAL_IN_NONE;
    return inside(deep_top(walk)->tag, deep_top(walk)->left);
}

static void restore_end(struct val_walk *walk)
{
    if (walk->depth > 0)
        walk->cur.end = walk->base + frame_end(walk->frames[walk->depth - 1]);
    else
        walk->cur.end = walk->large != nullptr ? walk->large_end : walk->base + walk->top.u.s.len;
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
    if (count > FRAME_LEFT_MAX) return false;
    uint64_t left = map || value->tag == FMT_TAG_VALUE_MAP ? 2 * count : count;
    if (!base_rd_leb128(&body, &byte_len) || byte_len != base_cursor_remaining(&body) || left > FRAME_LEFT_MAX ||
        walk->depth == VAL_WALK_DEPTH || (map && !map_keys_sorted(body, count)))
        return false;
    walk->frames[walk->depth++] = frame_make((uint32_t)(body.end - walk->base), (uint32_t)left, value->tag);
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

/* The offset in the large value of the cursor. */
static uint64_t walk_pos(const struct val_walk *walk)
{
    return walk->large->fill - (uint64_t)(walk->large_end - walk->cur.p);
}

/* Keeps at least an inline value's bytes ahead of the cursor, or the rest of the value. */
static bool large_fill(struct val_walk *walk)
{
    struct val_large *large = walk->large;
    uint64_t rest = (uint64_t)(walk->large_end - walk->cur.p);
    uint64_t unread = walk->stop - large->fill;
    if (rest >= FMT_INLINE_VALUE_MAX || unread == 0) return true;
    if (rest > 0) memmove(large->window, walk->cur.p, rest);
    uint32_t take = (uint32_t)(unread < VAL_WINDOW - rest ? unread : VAL_WINDOW - rest);
    walk->large_end = large->window + rest;
    walk->cur = (base_cursor){large->window, walk->large_end};
    if (!val_large_read(large, large->fill, large->window + rest, take)) return false;
    large->fill += take;
    walk->large_end += take;
    walk->cur.end = walk->large_end;
    return true;
}

/* Moves the cursor forward to target, in the window or past it. */
static void large_seek(struct val_walk *walk, uint64_t target)
{
    struct val_large *large = walk->large;
    if (target <= large->fill) {
        walk->cur.p = walk->large_end - (large->fill - target);
        return;
    }
    large->fill = target;
    walk->large_end = large->window;
    walk->cur = (base_cursor){large->window, large->window};
}

/* The len bytes at off, in the window when off is in it, else in the large value; bytes that ran past the window
 * moved it past them. */
static struct val_span large_span(const struct val_walk *walk, uint64_t off, uint64_t len)
{
    struct val_large *large = walk->large;
    uint64_t start = large->fill - (uint64_t)(walk->large_end - large->window);
    if (off >= start) return (struct val_span){.ptr = large->window + (off - start), .len = len};
    return (struct val_span){.large = large, .off = off, .len = len};
}

/* n bytes at off, at most up to stop, read past the window. */
static bool large_peek(struct val_walk *walk, uint64_t off, uint8_t *buf, uint32_t *n)
{
    if (off >= walk->stop) return false;
    if (walk->stop - off < *n) *n = (uint32_t)(walk->stop - off);
    return val_large_read(walk->large, off, buf, *n);
}

/* The body length after the head of a literal or a property, whose body starts at off. */
static bool body_peek(struct val_walk *walk, const struct fmt_value_head *head, uint64_t off, uint64_t *body)
{
    uint8_t buf[10];
    uint32_t n = sizeof buf;
    uint64_t lang = 0;
    if (head->tag == FMT_TAG_PROPERTY) {
        n = 1;
        if (!large_peek(walk, off, buf, &n)) return false;
        if (buf[0] == FMT_TAG_PROPERTY) {
            *body = 50;
            return large_peek(walk, off + 1, buf, &n) && buf[0] == FMT_TAG_NODE;
        }
        if (buf[0] != FMT_TAG_NODE && buf[0] != FMT_TAG_RELATIONSHIP) return false;
        *body = 1 + (buf[0] == FMT_TAG_NODE ? VAL_NODE_BYTES : VAL_REL_BYTES) + 2 * sizeof(uint64_t);
        return true;
    }
    uint64_t start = 0;
    if (ckd_add(&start, off, head->count) || ckd_add(&start, start, (uint64_t)8) || !large_peek(walk, start, buf, &n))
        return false;
    base_cursor cur = {buf, buf + n};
    return base_rd_leb128(&cur, &lang) && !ckd_add(body, start - off + (uint64_t)(cur.p - buf), lang) &&
           !ckd_add(body, *body, (uint64_t)1);
}

/* The whole encoding length of the value at the cursor, at offset start, read from its head; false for a bad head. */
static bool value_extent(struct val_walk *walk, uint64_t start, struct fmt_value_head *head, uint64_t *len)
{
    static const uint8_t elem_bytes[] = {[FMT_VEC_F16] = 2, [FMT_VEC_F32] = 4, [FMT_VEC_F64] = 8, [FMT_VEC_I8] = 1};
    base_cursor cur = walk->cur;
    uint64_t body = 0;
    if (!fmt_value_head_decode(&cur, head)) return false;
    uint64_t head_len = (uint64_t)(cur.p - walk->cur.p);
    switch (head->tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_IRI: body = head->count; break;
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_OBJECT_PATH:
    case FMT_TAG_VALUE_MAP:
    case FMT_TAG_MAP: body = head->byte_len; break;
    case FMT_TAG_PATH:
        if (ckd_mul(&body, head->count, (uint64_t)VAL_PATH_STEP_BYTES) ||
            ckd_add(&body, body, (uint64_t)VAL_NODE_BYTES))
            return false;
        break;
    case FMT_TAG_DECIMAL:
        if (ckd_mul(&body, head->count, (uint64_t)4)) return false;
        break;
    case FMT_TAG_VECTOR: body = (uint64_t)val_rd_u32(head->fixed.ptr + 1) * elem_bytes[head->fixed.ptr[0]]; break;
    case FMT_TAG_RDF_LITERAL:
    case FMT_TAG_PROPERTY:
        if (!body_peek(walk, head, start + head_len, &body)) return false;
        break;
    default: break;
    }
    return !ckd_add(len, head_len, body);
}

static bool deep_push(struct val_walk *walk, uint8_t tag, uint64_t count, uint64_t end)
{
    struct val_deep *frame = &walk->deep[walk->n_deep % VAL_DEEP_FRAMES];
    if (walk->spill != nullptr && walk->n_known == VAL_DEEP_FRAMES) {
        cn_status status = pc_stack_push(walk->spill, frame);
        if (status != CN_OK) {
            walk->large->status = status;
            return false;
        }
    }
    *frame = (struct val_deep){.end = end, .key_at = UINT64_MAX, .tag = tag};
    if (ckd_mul(&frame->left, count, tag == FMT_TAG_MAP || tag == FMT_TAG_VALUE_MAP ? 2u : 1u)) return false;
    walk->n_deep++;
    if (walk->n_known < VAL_DEEP_FRAMES) walk->n_known++;
    return true;
}

/* A large value that is not a list, set, map or path: its bytes after the tag, past a string's length. */
static bool large_scalar(struct val_walk *walk, struct val_item *item)
{
    uint64_t len = walk->stop - walk->at;
    item->span = (struct val_span){.large = walk->large, .off = walk->at, .len = len};
    if (walk->top.tag != FMT_TAG_STRING && walk->top.tag != FMT_TAG_BYTES && walk->top.tag != FMT_TAG_IRI) return true;
    if (!large_fill(walk) || !base_rd_leb128(&walk->cur, &len) || len != walk->stop - walk_pos(walk)) return false;
    item->span.off = walk_pos(walk);
    item->span.len = len;
    item->v.u.s.len = len;
    return true;
}

static void path_open_deep(struct val_walk *walk, uint64_t steps, uint64_t end)
{
    walk->path_steps = steps;
    walk->path_phase = PATH_FIRST;
    walk->path_deep = true;
    walk->path_stop = end;
}

/* The large value's own head: a path's step count, or a count and byte length. */
static bool large_open(struct val_walk *walk)
{
    uint64_t count = 0;
    uint64_t byte_len = 0;
    uint64_t bytes = 0;
    if (!large_fill(walk) || !base_rd_leb128(&walk->cur, &count)) return false;
    if (walk->top.tag == FMT_TAG_PATH) {
        path_open_deep(walk, count, walk->stop);
        return !ckd_mul(&bytes, count, (uint64_t)VAL_PATH_STEP_BYTES) &&
               !ckd_add(&bytes, bytes, (uint64_t)VAL_NODE_BYTES) && bytes == walk->stop - walk_pos(walk);
    }
    if (!base_rd_leb128(&walk->cur, &byte_len) || byte_len != walk->stop - walk_pos(walk)) return false;
    return deep_push(walk, walk->top.tag, count, walk->stop);
}

/* Steps the innermost deep frame onto its next item at *start: a key, which it keeps as the map's last and steps over,
 * or a value whose head it reads, the cursor left on it. */
static bool deep_step(struct val_walk *walk, bool *key, struct fmt_value_head *head, uint64_t *start, uint64_t *len)
{
    struct val_deep *frame = deep_top(walk);
    if (frame->left == 0 || !large_fill(walk)) return false;
    *start = walk_pos(walk);
    *key = frame->tag == FMT_TAG_MAP && frame->left % 2 == 0;
    frame->left--;
    if (!*key) return value_extent(walk, *start, head, len) && *len <= frame->end - *start;
    base_cursor cur = walk->cur;
    if (!base_rd_leb128(&cur, &frame->key_len)) return false;
    frame->key_at = *start + (uint64_t)(cur.p - walk->cur.p);
    if (frame->key_at > frame->end || frame->key_len > frame->end - frame->key_at) return false;
    *len = frame->key_at + frame->key_len - *start;
    large_seek(walk, *start + *len);
    return true;
}

/* Shortcut: only the last VAL_DEEP_FRAMES deep frames are kept. When the walk climbs above them, they are found again
 * by reading the value from its start up to the cursor, stepping over every item before the path down, so a value d
 * levels deep is read at most 1 + (d - 1) / 32 times. Values both wide and deep pay that again for each 32 levels they
 * climb; a walk over a whole value that may be that deep gives a spill instead. */
static bool rescan(struct val_walk *walk)
{
    uint64_t target = walk_pos(walk);
    uint64_t want = walk->n_deep;
    struct fmt_value_head head;
    uint64_t start = 0;
    uint64_t len = 0;
    bool key = false;
    walk->n_deep = 0;
    walk->n_known = 0;
    walk->large->fill = walk->at;
    walk->large_end = walk->large->window;
    walk->cur = (base_cursor){walk->large->window, walk->large->window};
    if (!large_open(walk)) return false;
    while (walk_pos(walk) < target) {
        if (!deep_step(walk, &key, &head, &start, &len)) return false;
        if (key) continue;
        if (target > start + len || walk->n_deep == want) {
            large_seek(walk, start + len);
            continue;
        }
        large_seek(walk, start + len - head.byte_len);
        if (!deep_push(walk, head.tag, head.count, start + len)) return false;
    }
    return true;
}

/* A value longer than an inline one: a list, set or map opens a deep frame, a path its steps; the bytes u.s would hold
 * of any other kind are the item's span. */
static bool big_open(struct val_walk *walk, const struct fmt_value_head *head, uint64_t start, uint64_t len,
                     struct val_item *item)
{
    uint64_t body = len - 1;
    switch (head->tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_IRI: body = head->count; break;
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_OBJECT_PATH:
    case FMT_TAG_VALUE_MAP:
    case FMT_TAG_MAP: body = head->byte_len; break;
    case FMT_TAG_PATH: body = head->count * VAL_PATH_STEP_BYTES + VAL_NODE_BYTES; break;
    default: break;
    }
    item->ev = val_is_container(head->tag) ? VAL_EV_BEGIN : VAL_EV_SCALAR;
    item->v = (val_ref){.tag = head->tag, .u.s = {nullptr, item->ev == VAL_EV_SCALAR ? body : len - 1}};
    item->span = (struct val_span){.large = walk->large, .off = start + len - item->v.u.s.len, .len = item->v.u.s.len};
    if (item->ev == VAL_EV_SCALAR) {
        large_seek(walk, start + len);
        return true;
    }
    large_seek(walk, start + len - body);
    if (head->tag != FMT_TAG_PATH) return deep_push(walk, head->tag, head->count, start + len);
    path_open_deep(walk, head->count, start + len);
    return true;
}

/* The frame of level n_deep, back from the spill, or found again. */
static bool unspill(struct val_walk *walk)
{
    if (walk->spill == nullptr) return rescan(walk);
    cn_status status = pc_stack_pop(walk->spill, deep_top(walk));
    if (status != CN_OK) {
        walk->large->status = status == CN_EOF ? CN_ERR_INTERNAL : status;
        return false;
    }
    walk->n_known = 1;
    return true;
}

static bool deep_close(struct val_walk *walk, struct val_item *item)
{
    if (walk_pos(walk) != deep_top(walk)->end) return false;
    item->ev = VAL_EV_END;
    item->v.tag = deep_top(walk)->tag;
    walk->n_deep--;
    walk->n_known--;
    if (walk->n_deep > 0 && walk->n_known == 0 && !unspill(walk)) return false;
    item->in = walk_in(walk);
    return true;
}

/* The next item of a deep frame. A map key orders after the last one, read again from the value when the window has
 * moved past it. */
static bool deep_next(struct val_walk *walk, struct val_item *item)
{
    struct val_deep *frame = deep_top(walk);
    struct fmt_value_head head;
    uint64_t last_at = frame->key_at;
    uint64_t last_len = frame->key_len;
    uint64_t start = 0;
    uint64_t len = 0;
    bool key = false;
    item->in = inside(frame->tag, frame->left);
    if (frame->left == 0) return deep_close(walk, item);
    if (!deep_step(walk, &key, &head, &start, &len)) return false;
    if (!key) {
        if (len > FMT_INLINE_VALUE_MAX) return big_open(walk, &head, start, len, item);
        const uint8_t *first = walk->cur.p;
        if (!val_value_read(&walk->cur, true, &item->v) || (uint64_t)(walk->cur.p - first) != len) return false;
        item->ev = VAL_EV_SCALAR;
        if (!val_is_container(item->v.tag)) return true;
        item->ev = VAL_EV_BEGIN;
        return container_open(walk, &item->v);
    }
    struct val_span text = large_span(walk, frame->key_at, frame->key_len);
    if (last_at != UINT64_MAX) {
        struct val_span last = large_span(walk, last_at, last_len);
        if (val_span_order(&last, &text) >= 0) return false;
    }
    item->ev = VAL_EV_KEY;
    item->v = (val_ref){.tag = FMT_TAG_STRING, .u.s = {text.ptr, text.len}};
    if (len > FMT_INLINE_VALUE_MAX || text.large != nullptr) {
        item->v.u.s.ptr = nullptr;
        item->span = (struct val_span){.large = walk->large, .off = frame->key_at, .len = frame->key_len};
        return true;
    }
    return base_utf8_check(text.ptr, text.len) == text.len;
}

/* Skips the rest of a deep frame; a map's values are read for nulls. */
static bool deep_skip(struct val_walk *walk, bool *map_null)
{
    struct val_deep *frame = deep_top(walk);
    struct fmt_value_head head;
    uint64_t start = 0;
    uint64_t len = 0;
    bool key = false;
    if (frame->tag != FMT_TAG_MAP) {
        large_seek(walk, frame->end);
        frame->left = 0;
        return true;
    }
    while (frame->left > 0) {
        if (!deep_step(walk, &key, &head, &start, &len)) return false;
        *map_null = *map_null || (!key && head.tag == FMT_TAG_NULL);
        large_seek(walk, start + len);
    }
    return true;
}

bool val_walk_count(struct val_walk *walk, struct val_large *large, bool map, uint64_t len, uint64_t *count)
{
    struct fmt_value_head head;
    uint64_t start = 0;
    uint64_t item_len = 0;
    bool key = false;
    val_walk_init_at(walk, large, map ? FMT_TAG_MAP : FMT_TAG_LIST, 0, len);
    *count = 0;
    if (!deep_push(walk, walk->top.tag, UINT64_MAX / 2, len)) return false;
    for (; walk_pos(walk) < len; (*count)++) {
        if (!deep_step(walk, &key, &head, &start, &item_len)) return false;
        if (!key) large_seek(walk, start + item_len);
    }
    if (map) *count /= 2;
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
        walk->path_phase = PATH_NONE;
        walk->path_deep = false;
        restore_end(walk);
        item->ev = VAL_EV_END;
        item->v.tag = FMT_TAG_PATH;
        item->in = walk_in(walk);
        return true;
    }
}

static bool frame_next(struct val_walk *walk, struct val_item *item)
{
    uint32_t frame = walk->frames[walk->depth - 1];
    uint32_t left = frame_left(frame);
    uint8_t tag = frame_tag(frame);
    item->in = inside(tag, left);
    if (left == 0) {
        if (walk->cur.p != walk->base + frame_end(frame)) return false;
        walk->depth--;
        restore_end(walk);
        item->ev = VAL_EV_END;
        item->v.tag = tag;
        item->in = walk_in(walk);
        return true;
    }
    walk->frames[walk->depth - 1] = frame_make(frame_end(frame), left - 1, tag);
    if (tag == FMT_TAG_MAP && left % 2 == 0) return map_key_read(walk, item);
    if (!val_value_read(&walk->cur, true, &item->v)) return false;
    item->ev = VAL_EV_SCALAR;
    if (!val_is_container(item->v.tag)) return true;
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
        if (!val_is_container(walk->top.tag)) {
            walk->state = WALK_LAST;
            item->ev = VAL_EV_SCALAR;
            return walk->large == nullptr || checked(walk, large_scalar(walk, item));
        }
        item->ev = VAL_EV_BEGIN;
        return checked(walk, walk->large != nullptr ? large_open(walk) : container_open(walk, &walk->top));
    case WALK_RUN: break;
    default:
        walk->state = WALK_DONE;
        item->ev = VAL_EV_DONE;
        return true;
    }
    if (walk->path_phase != PATH_NONE) {
        if (walk->path_deep && !large_fill(walk)) return fail(walk);
        return checked(walk, path_next(walk, item));
    }
    if (walk->depth == 0 && walk->large != nullptr && walk->n_deep > 0) return checked(walk, deep_next(walk, item));
    if (walk->depth == 0) {
        walk->state = WALK_DONE;
        item->ev = VAL_EV_DONE;
        return true;
    }
    return checked(walk, frame_next(walk, item));
}

/* The last key and value, with their spans when they are longer than an inline value; a short key of a large value is
 * copied, as reading the value can move the window. */
struct items_state {
    struct val_walk walk;
    struct val_large large;
    val_ref key;
    val_ref value;
    struct val_span key_span;
    struct val_span value_span;
    uint8_t key_copy[FMT_INLINE_VALUE_MAX];
};
static_assert(sizeof(struct items_state) <= sizeof(((struct val_items *)nullptr)->state) &&
              alignof(struct items_state) <= 16);

static cn_status items_begin(struct items_state *state, uint8_t tag)
{
    struct val_item begin;
    if (!val_is_container(tag) || tag == FMT_TAG_PATH) return CN_ERR_TYPE;
    state->key = (val_ref){0};
    state->value = (val_ref){0};
    state->key_span = (struct val_span){0};
    state->value_span = (struct val_span){0};
    return val_walk_next(&state->walk, &begin) ? CN_OK : val_walk_error(&state->walk);
}

cn_status val_items_open(struct val_items *items, const val_ref *value, struct buf_pool *pool)
{
    struct items_state *state = (struct items_state *)(void *)items->state;
    struct val_large *large = nullptr;
    uint8_t tag = value->tag;
    if (tag == FMT_TAG_LOB_REF) {
        if (pool == nullptr) return CN_ERR_ARGUMENT;
        large = &state->large;
        val_large_init(large, pool, value);
        tag = large->loc.lob.inner_tag;
    }
    if (!val_is_container(tag) || tag == FMT_TAG_PATH) return CN_ERR_TYPE;
    val_walk_init(&state->walk, value, large);
    return items_begin(state, tag);
}

cn_status val_items_open_item(struct val_items *child, const struct val_items *parent)
{
    const struct items_state *from = (const struct items_state *)(const void *)parent->state;
    struct items_state *state = (struct items_state *)(void *)child->state;
    if (from->value_span.large == nullptr) return val_items_open(child, &from->value, nullptr);
    state->large = *from->value_span.large;
    val_walk_init_at(&state->walk, &state->large, from->value.tag, from->value_span.off, from->value_span.len);
    return items_begin(state, from->value.tag);
}

struct items_mark {
    struct val_deep deep;
    uint64_t at, stop, pos;
    uint8_t tag;
};
static_assert(sizeof(struct items_mark) <= sizeof(((struct val_items_mark *)nullptr)->state));

bool val_items_mark(const struct val_items *items, struct val_items_mark *mark)
{
    const struct items_state *state = (const struct items_state *)(const void *)items->state;
    const struct val_walk *walk = &state->walk;
    if (walk->large == nullptr || walk->state != WALK_RUN || walk->depth != 0 || walk->n_deep != 1 ||
        walk->n_known != 1 || walk->path_phase != PATH_NONE)
        return false;
    *(struct items_mark *)(void *)mark->state = (struct items_mark){
        .deep = walk->deep[0], .at = walk->at, .stop = walk->stop, .pos = walk_pos(walk), .tag = walk->top.tag};
    return true;
}

void val_items_resume(struct val_items *items, const struct val_items_mark *mark)
{
    const struct items_mark *from = (const struct items_mark *)(const void *)mark->state;
    struct items_state *state = (struct items_state *)(void *)items->state;
    struct val_walk *walk = &state->walk;
    val_walk_init_at(walk, &state->large, from->tag, from->at, from->stop - from->at);
    state->large.cache_n = 0;
    walk->state = WALK_RUN;
    walk->deep[0] = from->deep;
    walk->n_deep = walk->n_known = 1;
    large_seek(walk, from->pos);
    state->key = state->value = (val_ref){0};
    state->key_span = state->value_span = (struct val_span){0};
}

cn_status val_items_next(struct val_items *items, val_ref *key, val_ref *value)
{
    struct items_state *state = (struct items_state *)(void *)items->state;
    struct val_walk *walk = &state->walk;
    struct val_item item;
    bool map_null = false;
    if (key != nullptr) *key = (val_ref){0};
    *value = (val_ref){0};
    state->key = (val_ref){0};
    state->key_span = (struct val_span){0};
    if (!val_walk_next(walk, &item)) return val_walk_error(walk);
    if (item.ev == VAL_EV_END || item.ev == VAL_EV_DONE) return CN_EOF;
    if (item.ev == VAL_EV_KEY || (key != nullptr && walk->top.tag == FMT_TAG_VALUE_MAP)) {
        state->key = item.v;
        state->key_span = item.span;
        if (walk->large != nullptr && item.span.large == nullptr &&
            ((fmt_value_head_layout(item.v.tag) & FMT_HEAD_COUNT) != 0 || item.v.tag == FMT_TAG_VECTOR ||
             item.v.tag == FMT_TAG_PROPERTY)) {
            memcpy(state->key_copy, item.v.u.s.ptr, item.v.u.s.len);
            state->key.u.s.ptr = state->key_copy;
        }
        if (item.ev == VAL_EV_BEGIN && (!val_walk_skip_rest(walk, &map_null) || !val_walk_next(walk, &item)))
            return val_walk_error(walk);
        if (!val_walk_next(walk, &item)) return val_walk_error(walk);
    }
    state->value = item.v;
    state->value_span = item.span;
    if (item.ev == VAL_EV_BEGIN && (!val_walk_skip_rest(walk, &map_null) || !val_walk_next(walk, &item)))
        return val_walk_error(walk);
    if (key != nullptr) *key = state->key;
    *value = state->value;
    return CN_OK;
}

cn_status val_items_read(const struct val_items *items, bool key, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct items_state *state = (const struct items_state *)(const void *)items->state;
    const val_ref *item = key ? &state->key : &state->value;
    const struct val_span *span = key ? &state->key_span : &state->value_span;
    *n = 0;
    switch (item->tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_IRI:
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP:
    case FMT_TAG_VALUE_MAP:
    case FMT_TAG_OBJECT_PATH:
    case FMT_TAG_PATH:
    case FMT_TAG_DECIMAL:
    case FMT_TAG_VECTOR:
    case FMT_TAG_RDF_LITERAL: break;
    default: return CN_ERR_TYPE;
    }
    if (off > item->u.s.len) return CN_ERR_ARGUMENT;
    uint64_t left = item->u.s.len - off;
    uint32_t take = left < cap ? (uint32_t)left : cap;
    if (span->large == nullptr) {
        if (take > 0) memcpy(dst, item->u.s.ptr + off, take);
    } else {
        struct val_large *large = span->large;
        if (!val_large_read(large, span->off + off, dst, take)) return large->status;
    }
    *n = take;
    return CN_OK;
}

cn_status val_walk_error(const struct val_walk *walk)
{
    if (walk->large == nullptr) return CN_ERR_INTERNAL;
    return walk->large->status != CN_OK ? walk->large->status : CN_ERR_CORRUPT_PAGE;
}

bool val_walk_skip_rest(struct val_walk *walk, bool *map_null)
{
    *map_null = false;
    if (walk->path_phase != PATH_NONE) {
        walk->path_steps = 0;
        walk->path_phase = PATH_STEP;
        if (walk->path_deep)
            large_seek(walk, walk->path_stop);
        else
            walk->cur.p = walk->path_end;
        return true;
    }
    if (walk->depth == 0) return checked(walk, deep_skip(walk, map_null));
    uint32_t frame = walk->frames[walk->depth - 1];
    walk->frames[walk->depth - 1] = frame_make(frame_end(frame), 0, frame_tag(frame));
    if (frame_tag(frame) != FMT_TAG_MAP) {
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
