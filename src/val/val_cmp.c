/* Equality, relational outcome and total order in one lockstep walk of both values. */
#include "val_internal.h"

enum : uint8_t { EQ_TRUE, EQ_FALSE, EQ_NULL };
enum : uint8_t { REL_OPEN = 7 };
enum : uint8_t { ORD_SAME, ORD_LESS, ORD_MORE };

/* What one pair of items, or one container so far, gives. rel stays open until a pair decides it. */
struct outcome {
    uint8_t eq : 2;
    uint8_t rel : 3;
    uint8_t ord : 2;
    uint8_t map_null : 1;
};

struct val_cmp {
    struct val_walk left;
    struct val_walk right;
    uint32_t depth;
    struct outcome levels[VAL_WALK_DEPTH + 2];
};
static_assert(sizeof(struct val_cmp) <= sizeof(((struct val_ctx *)nullptr)->scratch) && alignof(struct val_cmp) <= 16);

static uint8_t ord_of(int order)
{
    return order < 0 ? ORD_LESS : order > 0 ? ORD_MORE : ORD_SAME;
}

static uint8_t rel_of(int order)
{
    return order < 0 ? VAL_REL_LT : order > 0 ? VAL_REL_GT : VAL_REL_EQ;
}

static struct outcome ordered(int order)
{
    return (struct outcome){order == 0 ? EQ_TRUE : EQ_FALSE, rel_of(order), ord_of(order), 0};
}

static int temporal_order(uint8_t tag, const uint8_t *left, const uint8_t *right)
{
    int order = val_sign(val_rd_i64(left), val_rd_i64(right));
    switch (tag) {
    case FMT_TAG_TIME: {
        int64_t left_offset = (int32_t)val_rd_u32(left + 8);
        int64_t right_offset = (int32_t)val_rd_u32(right + 8);
        return val_sign(val_rd_i64(left) - left_offset * 1000000000, val_rd_i64(right) - right_offset * 1000000000);
    }
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME: return order != 0 ? order : val_sign(val_rd_u32(left + 8), val_rd_u32(right + 8));
    default: return order;
    }
}

/* Durations are equal by their four parts and never comparable; they order by approximate length, then parts. */
static struct outcome duration_pair(const uint8_t *left, const uint8_t *right)
{
    struct val_num left_length;
    struct val_num right_length;
    val_num_from_duration(left, &left_length);
    val_num_from_duration(right, &right_length);
    int order = val_num_compare(&left_length, &right_length);
    for (uint64_t i = 0; i < 3 && order == 0; i++)
        order = val_sign(val_rd_i64(left + 8 * i), val_rd_i64(right + 8 * i));
    if (order == 0) order = val_sign((int32_t)val_rd_u32(left + 24), (int32_t)val_rd_u32(right + 24));
    return (struct outcome){order == 0 ? EQ_TRUE : EQ_FALSE, VAL_REL_NULL, ord_of(order), 0};
}

static int ids_order(const uint8_t *left, const uint8_t *right, uint64_t count)
{
    int order = 0;
    for (uint64_t i = 0; i < count && order == 0; i++) {
        uint64_t left_id = (uint64_t)val_rd_i64(left + 8 * i);
        uint64_t right_id = (uint64_t)val_rd_i64(right + 8 * i);
        order = (left_id > right_id) - (left_id < right_id);
    }
    return order;
}

/* NaN equals nothing and makes every relational test false; it orders after every number. */
static struct outcome number_pair(const val_ref *left, const val_ref *right)
{
    struct val_num left_num;
    struct val_num right_num;
    bool ok = val_num_from_ref(left, &left_num) && val_num_from_ref(right, &right_num);
    CN_ASSERT(ok);
    int order = val_num_compare(&left_num, &right_num);
    if (left_num.number_class != FMT_NUM_NAN && right_num.number_class != FMT_NUM_NAN) return ordered(order);
    return (struct outcome){EQ_FALSE, VAL_REL_UNORDERED, ord_of(order), 0};
}

/* Two items that are not both containers of one kind: values of one rank compare, others order by rank. */
static struct outcome pair_outcome(const val_ref *left, const val_ref *right)
{
    uint8_t left_rank = val_cypher_rank(left->tag);
    int order = val_sign(left_rank, val_cypher_rank(right->tag));
    if (left->tag == FMT_TAG_NULL || right->tag == FMT_TAG_NULL)
        return (struct outcome){EQ_NULL, VAL_REL_NULL, ord_of(order), 0};
    if (order != 0) return (struct outcome){EQ_FALSE, VAL_REL_NULL, ord_of(order), 0};
    switch (left_rank) {
    case FMT_RANK_NUMBER: return number_pair(left, right);
    case FMT_RANK_STRING: return ordered(val_bytes_order(left->u.s, right->u.s));
    case FMT_RANK_BOOLEAN: return ordered(val_sign(left->tag, right->tag));
    case FMT_RANK_DURATION: return duration_pair(left->u.raw, right->u.raw);
    case FMT_RANK_NODE: return ordered(ids_order(left->u.raw, right->u.raw, 2));
    case FMT_RANK_RELATIONSHIP: return ordered(ids_order(left->u.raw, right->u.raw, 5));
    default: return ordered(temporal_order(left->tag, left->u.raw, right->u.raw));
    }
}

/* Folds one item's outcome into its container's: equality is a conjunction where false wins over null, the first item
 * that is not equal decides the relation and the order. */
static void fold(struct outcome *level, struct outcome item)
{
    if (item.eq == EQ_FALSE || (item.eq == EQ_NULL && level->eq == EQ_TRUE)) level->eq = item.eq;
    if (level->rel == REL_OPEN && item.rel != VAL_REL_EQ) level->rel = item.rel;
    if (level->ord == ORD_SAME) level->ord = item.ord;
}

/* Closes a container whose left side has fewer (-1), as many (0) or more (1) items; missing items sort first. A map
 * with a null entry is incomparable. */
static struct outcome close_level(struct outcome level, int length_order, bool map)
{
    if (length_order != 0) fold(&level, ordered(length_order));
    if (level.rel == REL_OPEN) level.rel = VAL_REL_EQ;
    if (map && level.map_null) level.rel = VAL_REL_NULL;
    level.map_null = 0;
    return level;
}

static cn_status next_both(struct val_cmp *cmp, struct val_item *left, struct val_item *right)
{
    if (!val_walk_next(&cmp->left, left) || !val_walk_next(&cmp->right, right)) return CN_ERR_INTERNAL;
    return CN_OK;
}

/* Skips a container one side just began, so the pair counts as one item. */
static cn_status skip_begun(struct val_walk *walk, const struct val_item *item)
{
    bool map_null = false;
    struct val_item end;
    if (item->ev != VAL_EV_BEGIN) return CN_OK;
    if (!val_walk_skip_rest(walk, &map_null) || !val_walk_next(walk, &end) || end.ev != VAL_EV_END)
        return CN_ERR_INTERNAL;
    return CN_OK;
}

/* One side ended its container first: the other side's rest is skipped, noting a null map entry. */
static cn_status close_uneven(struct val_cmp *cmp, struct val_item *left, struct val_item *right)
{
    bool left_ended = left->ev == VAL_EV_END;
    struct val_walk *longer = left_ended ? &cmp->right : &cmp->left;
    struct val_item *pending = left_ended ? right : left;
    int length_order = pending->ev == VAL_EV_END ? 0 : left_ended ? -1 : 1;
    bool map_null = false;
    if (pending->ev != VAL_EV_END) {
        CN_TRY(skip_begun(longer, pending));
        if (!val_walk_skip_rest(longer, &map_null) || !val_walk_next(longer, pending) || pending->ev != VAL_EV_END)
            return CN_ERR_INTERNAL;
    }
    CN_ASSERT(cmp->depth > 0);
    struct outcome *level = &cmp->levels[cmp->depth];
    level->map_null |= map_null;
    struct outcome closed = close_level(*level, length_order, pending->v.tag == FMT_TAG_MAP);
    cmp->depth--;
    fold(&cmp->levels[cmp->depth], closed);
    return CN_OK;
}

static cn_status pair_step(struct val_cmp *cmp, const struct val_item *left, const struct val_item *right)
{
    struct outcome *level = &cmp->levels[cmp->depth];
    if (left->in == VAL_IN_MAP && (left->v.tag == FMT_TAG_NULL || right->v.tag == FMT_TAG_NULL)) level->map_null = 1;
    if (left->ev == VAL_EV_KEY) {
        if (right->ev != VAL_EV_KEY) return CN_ERR_INTERNAL;
        int order = val_bytes_order(left->v.u.s, right->v.u.s);
        if (order != 0) fold(level, ordered(order));
        return CN_OK;
    }
    if (left->ev == VAL_EV_BEGIN && right->ev == VAL_EV_BEGIN && left->v.tag == right->v.tag) {
        cmp->levels[++cmp->depth] = (struct outcome){EQ_TRUE, REL_OPEN, ORD_SAME, 0};
        return CN_OK;
    }
    struct outcome item = pair_outcome(&left->v, &right->v);
    CN_TRY(skip_begun(&cmp->left, left));
    CN_TRY(skip_begun(&cmp->right, right));
    fold(level, item);
    return CN_OK;
}

/* Every item must have a rank, also in parts the comparison skips, so equality fails exactly where val_key does. */
static cn_status ranked(const val_ref *value)
{
    struct val_walk walk;
    struct val_item item;
    val_walk_init(&walk, value);
    for (;;) {
        if (!val_walk_next(&walk, &item)) return CN_ERR_INTERNAL;
        if (item.ev == VAL_EV_DONE) return CN_OK;
        if ((item.ev == VAL_EV_SCALAR || item.ev == VAL_EV_BEGIN) && val_cypher_rank(item.v.tag) == 0)
            return CN_ERR_TYPE;
    }
}

static cn_status compare(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *ctx,
                         struct outcome *out)
{
    CN_ASSERT(mode == VAL_CMP_CYPHER);
    // shortcut: large values are compared through val_reader, which comes with lob; until then they are refused.
    if (left->tag == FMT_TAG_LOB_REF || right->tag == FMT_TAG_LOB_REF) return CN_ERR_UNSUPPORTED;
    CN_TRY(ranked(left));
    CN_TRY(ranked(right));
    struct val_cmp *cmp = (struct val_cmp *)(void *)ctx->scratch;
    struct val_item left_item;
    struct val_item right_item;
    val_walk_init(&cmp->left, left);
    val_walk_init(&cmp->right, right);
    cmp->depth = 0;
    cmp->levels[0] = (struct outcome){EQ_TRUE, REL_OPEN, ORD_SAME, 0};
    for (;;) {
        CN_TRY(next_both(cmp, &left_item, &right_item));
        if (left_item.ev == VAL_EV_DONE || right_item.ev == VAL_EV_DONE) break;
        if (left_item.ev == VAL_EV_END || right_item.ev == VAL_EV_END) {
            CN_TRY(close_uneven(cmp, &left_item, &right_item));
            continue;
        }
        CN_TRY(pair_step(cmp, &left_item, &right_item));
    }
    if (left_item.ev != right_item.ev || cmp->depth != 0) return CN_ERR_INTERNAL;
    *out = close_level(cmp->levels[0], 0, false);
    return CN_OK;
}

cn_status val_equal(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *ctx, int8_t *tri)
{
    struct outcome result;
    *tri = -1;
    CN_TRY(compare(left, right, mode, ctx, &result));
    *tri = (int8_t)(result.eq == EQ_TRUE ? 1 : result.eq == EQ_FALSE ? 0 : -1);
    return CN_OK;
}

cn_status val_compare(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *ctx, int8_t *ord,
                      uint8_t *rel)
{
    struct outcome result;
    *ord = 0;
    *rel = VAL_REL_NULL;
    CN_TRY(compare(left, right, mode, ctx, &result));
    *ord = (int8_t)(result.ord == ORD_LESS ? -1 : result.ord == ORD_MORE ? 1 : 0);
    *rel = result.rel;
    return CN_OK;
}
