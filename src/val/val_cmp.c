/* Equality, relational outcome and total order in one lockstep walk of both values, by the mode's rules. */
#include "val_internal.h"

enum : uint8_t { EQ_TRUE, EQ_FALSE, EQ_NULL };
enum : uint8_t { REL_OPEN = 7 };
enum : uint8_t { ORD_SAME, ORD_LESS, ORD_MORE };
enum : int64_t { XSD_ZONE_SECONDS = 14 * 3600, SECOND_NANOS = 1000000000 };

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
    uint8_t mode;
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

/* Equal or not, never less or greater. */
static struct outcome unordered(int order)
{
    return (struct outcome){order == 0 ? EQ_TRUE : EQ_FALSE, VAL_REL_NULL, ord_of(order), 0};
}

static struct outcome outcome_of(uint8_t equal, uint8_t rel, int order)
{
    return (struct outcome){equal, rel, ord_of(order), 0};
}

/* The order of the two values' keys for temporals of one tag (and SPARQL's zoned or local pairs, see below). */
static int temporal_order(uint8_t mode, uint8_t tag, const uint8_t *left, const uint8_t *right)
{
    int order = val_sign(val_rd_i64(left), val_rd_i64(right));
    int32_t left_offset = (int32_t)val_rd_u32(left + (tag == FMT_TAG_TIME ? 8 : 12));
    int32_t right_offset = (int32_t)val_rd_u32(right + (tag == FMT_TAG_TIME ? 8 : 12));
    bool term = mode == VAL_CMP_SPARQL_TERM;
    switch (tag) {
    case FMT_TAG_TIME:
        if (!term)
            order = val_sign(val_rd_i64(left) - left_offset * SECOND_NANOS,
                             val_rd_i64(right) - right_offset * SECOND_NANOS);
        break;
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
        if (order == 0) order = val_sign(val_rd_u32(left + 8), val_rd_u32(right + 8));
        break;
    default: break;
    }
    if (order == 0 && term && (tag == FMT_TAG_TIME || tag == FMT_TAG_DATETIME))
        order = val_sign(left_offset, right_offset);
    return order;
}

/* A dateTime or time on SPARQL's time line: seconds (nanoseconds for a time), nanoseconds, and whether it is zoned. */
struct time_point {
    int64_t major;
    uint32_t minor;
    bool local;
};

static struct time_point time_point_of(uint8_t tag, const uint8_t *raw)
{
    switch (tag) {
    case FMT_TAG_TIME:
        return (struct time_point){val_rd_i64(raw) - (int32_t)val_rd_u32(raw + 8) * SECOND_NANOS, 0, false};
    case FMT_TAG_LOCAL_TIME: return (struct time_point){val_rd_i64(raw), 0, true};
    default: return (struct time_point){val_rd_i64(raw), val_rd_u32(raw + 8), tag == FMT_TAG_LOCAL_DATETIME};
    }
}

/* XSD's partial order: a value without a zone stands for every zone within 14 hours, so a zoned value closer than
 * that is indeterminate, an error. */
static struct outcome sparql_time_pair(const val_ref *left, const val_ref *right)
{
    struct time_point first = time_point_of(left->tag, left->u.raw);
    struct time_point second = time_point_of(right->tag, right->u.raw);
    int order = val_sign(first.major, second.major);
    if (order == 0) order = val_sign(first.minor, second.minor);
    if (order == 0) order = val_sign(first.local, second.local);
    if (first.local == second.local) return ordered(order);
    int64_t margin =
        XSD_ZONE_SECONDS * (left->tag == FMT_TAG_TIME || left->tag == FMT_TAG_LOCAL_TIME ? SECOND_NANOS : 1);
    const struct time_point *zoned = first.local ? &second : &first;
    const struct time_point *local = first.local ? &first : &second;
    int zoned_side = 0;
    if (zoned->major < local->major - margin || (zoned->major == local->major - margin && zoned->minor < local->minor))
        zoned_side = -1;
    if (zoned->major > local->major + margin || (zoned->major == local->major + margin && zoned->minor > local->minor))
        zoned_side = 1;
    if (zoned_side == 0) return outcome_of(EQ_NULL, VAL_REL_NULL, order);
    return outcome_of(EQ_FALSE, rel_of(first.local ? -zoned_side : zoned_side), order);
}

/* Cypher and Gremlin durations are equal by their four parts and never comparable; they order by length, then parts. */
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
    return unordered(order);
}

/* SQL intervals and XPath durations: equal by months and day-time length; ordered only year-month against year-month
 * and day-time against day-time. SQL has no other interval type, so another pair is a type error there. */
static cn_status interval_pair(uint8_t mode, const uint8_t *left, const uint8_t *right, struct outcome *out)
{
    struct val_interval first;
    struct val_interval second;
    val_interval_of(left, &first);
    val_interval_of(right, &second);
    int order = val_interval_compare(&first, &second);
    bool year_month = first.daytime.number_class == FMT_NUM_ZERO && second.daytime.number_class == FMT_NUM_ZERO;
    bool day_time = first.months == 0 && second.months == 0;
    if (mode == VAL_CMP_SPARQL_TERM || year_month || day_time) {
        *out = ordered(order);
        return CN_OK;
    }
    if (mode == VAL_CMP_SQL) return CN_ERR_TYPE;
    *out = unordered(order);
    return CN_OK;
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

/* A relationship's identity is its graph, then its rel_id, as in its key. */
static int relationship_order(const uint8_t *left, const uint8_t *right)
{
    int order = ids_order(left, right, 1);
    return order != 0 ? order : ids_order(left + VAL_REL_ID_OFFSET, right + VAL_REL_ID_OFFSET, 1);
}

static int property_order(cn_slice left, cn_slice right)
{
    const uint8_t *left_owner = left.ptr + 1;
    const uint8_t *right_owner = right.ptr + 1;
    int order = val_sign(left.ptr[0], right.ptr[0]);
    if (order != 0 || left.ptr[0] == FMT_TAG_NODE) return order != 0 ? order : ids_order(left_owner, right_owner, 4);
    order = relationship_order(left_owner, right_owner);
    return order != 0 ? order : ids_order(left_owner + VAL_REL_BYTES, right_owner + VAL_REL_BYTES, 2);
}

static int literal_order(cn_slice left, cn_slice right)
{
    struct val_literal first;
    struct val_literal second;
    val_literal_of(left, &first);
    val_literal_of(right, &second);
    int order = val_bytes_order(first.lexical, second.lexical);
    if (order == 0) order = val_bytes_order(first.language, second.language);
    if (order == 0) order = (first.datatype > second.datatype) - (first.datatype < second.datatype);
    return order != 0 ? order : val_sign(first.direction, second.direction);
}

/* NaN: Cypher and SPARQL make it equal to nothing and every relational test false, Gremlin too, while SQL makes it
 * equal to itself and above every number. Gremlin orders equal numbers of different types by type, a term -0.0 first.
 */
static struct outcome number_pair(uint8_t mode, const val_ref *left, const val_ref *right)
{
    struct val_num left_num;
    struct val_num right_num;
    bool ok = val_num_from_ref(left, &left_num) && val_num_from_ref(right, &right_num);
    CN_ASSERT(ok);
    int order = val_num_compare(&left_num, &right_num);
    bool nan = left_num.number_class == FMT_NUM_NAN || right_num.number_class == FMT_NUM_NAN;
    int tie = 0;
    if (mode == VAL_CMP_GREMLIN) tie = val_sign(left->tag, right->tag);
    if (mode == VAL_CMP_SPARQL_TERM) tie = val_sign(!val_negative_zero(left), !val_negative_zero(right));
    if (mode == VAL_CMP_SQL || mode == VAL_CMP_SPARQL_TERM) return ordered(order != 0 ? order : tie);
    if (nan) return outcome_of(EQ_FALSE, VAL_REL_UNORDERED, order);
    // XPath's op:numeric-equal and op:numeric-less-than promote an integer or decimal to double against a double.
    if (mode == VAL_CMP_SPARQL_VALUE && (left->tag == FMT_TAG_FLOAT) != (right->tag == FMT_TAG_FLOAT)) {
        double first = left->tag == FMT_TAG_FLOAT ? left->u.f : val_num_to_double(&left_num);
        double second = right->tag == FMT_TAG_FLOAT ? right->u.f : val_num_to_double(&right_num);
        int promoted = (first > second) - (first < second);
        return outcome_of(promoted == 0 ? EQ_TRUE : EQ_FALSE, rel_of(promoted), order);
    }
    struct outcome out = ordered(order);
    if (order == 0 && tie != 0) out.ord = ord_of(tie);
    return out;
}

/* Two values the mode ranks apart. */
static cn_status rank_mismatch(uint8_t mode, const val_ref *left, const val_ref *right, int order, struct outcome *out)
{
    bool null = left->tag == FMT_TAG_NULL || right->tag == FMT_TAG_NULL;
    bool unbound = left->tag == FMT_TAG_UNBOUND || right->tag == FMT_TAG_UNBOUND;
    uint8_t literal_rank = val_rank(VAL_CMP_SPARQL_VALUE, FMT_TAG_TRUE);
    switch (mode) {
    case VAL_CMP_SQL:
        if (!null) return CN_ERR_TYPE;
        break;
    case VAL_CMP_GREMLIN: null = false; break;
    // RDFterm-equal: two literals that are not the same term are a type error, other different terms are unequal.
    case VAL_CMP_SPARQL_VALUE:
        null = unbound || (val_rank(mode, left->tag) >= literal_rank && val_rank(mode, right->tag) >= literal_rank);
        break;
    case VAL_CMP_SPARQL_TERM:
        *out = outcome_of(unbound ? EQ_NULL : EQ_FALSE, unbound ? VAL_REL_NULL : rel_of(order), order);
        return CN_OK;
    default: break;
    }
    *out = outcome_of(null ? EQ_NULL : EQ_FALSE, VAL_REL_NULL, order);
    return CN_OK;
}

/* Two values of one rank that are not both containers. */
static cn_status rank_pair(uint8_t mode, const val_ref *left, const val_ref *right, struct outcome *out)
{
    bool term = mode == VAL_CMP_SPARQL_TERM;
    switch (left->tag) {
    case FMT_TAG_NULL: *out = mode == VAL_CMP_GREMLIN ? ordered(0) : outcome_of(EQ_NULL, VAL_REL_NULL, 0); break;
    case FMT_TAG_UNBOUND: *out = outcome_of(EQ_NULL, VAL_REL_NULL, 0); break;
    case FMT_TAG_FALSE:
    case FMT_TAG_TRUE: *out = ordered(val_sign(left->tag, right->tag)); break;
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
    case FMT_TAG_DECIMAL: *out = number_pair(mode, left, right); break;
    case FMT_TAG_STRING:
    case FMT_TAG_UUID: *out = ordered(val_bytes_order(left->u.s, right->u.s)); break;
    case FMT_TAG_BYTES: {
        int order = val_bytes_order(left->u.s, right->u.s);
        *out = mode == VAL_CMP_SQL ? ordered(order) : unordered(order);
        break;
    }
    case FMT_TAG_IRI: *out = (term ? ordered : unordered)(val_bytes_order(left->u.s, right->u.s)); break;
    case FMT_TAG_BLANK_NODE: *out = (term ? ordered : unordered)(ids_order(left->u.raw, right->u.raw, 1)); break;
    case FMT_TAG_RDF_LITERAL: {
        int order = literal_order(left->u.s, right->u.s);
        *out = term ? ordered(order) : outcome_of(order == 0 ? EQ_TRUE : EQ_NULL, VAL_REL_NULL, order);
        break;
    }
    case FMT_TAG_NODE:
    case FMT_TAG_RELATIONSHIP: {
        int order = left->tag == FMT_TAG_NODE ? ids_order(left->u.raw, right->u.raw, 2)
                                              : relationship_order(left->u.raw, right->u.raw);
        *out = mode == VAL_CMP_CYPHER ? ordered(order) : unordered(order);
        break;
    }
    case FMT_TAG_PROPERTY: *out = unordered(property_order(left->u.s, right->u.s)); break;
    case FMT_TAG_DURATION:
        if (mode == VAL_CMP_CYPHER || mode == VAL_CMP_GREMLIN) {
            *out = duration_pair(left->u.raw, right->u.raw);
            break;
        }
        return interval_pair(mode, left->u.raw, right->u.raw, out);
    default:
        if (mode == VAL_CMP_SPARQL_VALUE && left->tag != FMT_TAG_DATE) {
            *out = sparql_time_pair(left, right);
            break;
        }
        *out = ordered(temporal_order(mode, left->tag, left->u.raw, right->u.raw));
        break;
    }
    return CN_OK;
}

/* Items that are not both containers of one kind: values of one rank compare, others order by rank. The UUID body is
 * raw, so it is read as a 16-byte slice. */
static cn_status pair_outcome(uint8_t mode, const val_ref *left, const val_ref *right, struct outcome *out)
{
    int order = val_sign(val_rank(mode, left->tag), val_rank(mode, right->tag));
    if (order != 0) return rank_mismatch(mode, left, right, order, out);
    if (left->tag != FMT_TAG_UUID) return rank_pair(mode, left, right, out);
    val_ref left_uuid = {.tag = FMT_TAG_UUID, .u.s = {left->u.raw, 16}};
    val_ref right_uuid = {.tag = FMT_TAG_UUID, .u.s = {right->u.raw, 16}};
    return rank_pair(mode, &left_uuid, &right_uuid, out);
}

/* Folds one item's outcome into its container's: equality is a conjunction where false wins over null, the first item
 * that is not equal decides the relation and the order. */
static void fold(struct outcome *level, struct outcome item)
{
    if (item.eq == EQ_FALSE || (item.eq == EQ_NULL && level->eq == EQ_TRUE)) level->eq = item.eq;
    if (level->rel == REL_OPEN && item.rel != VAL_REL_EQ) level->rel = item.rel;
    if (level->ord == ORD_SAME) level->ord = item.ord;
}

/* Closes a container whose left side has fewer (-1), as many (0) or more (1) items; missing items sort first. In
 * Cypher a map with a null entry is incomparable; in Gremlin no collection is. */
static struct outcome close_level(uint8_t mode, struct outcome level, int length_order, bool map)
{
    if (length_order != 0) fold(&level, ordered(length_order));
    if (level.rel == REL_OPEN) level.rel = VAL_REL_EQ;
    if ((map && level.map_null && mode == VAL_CMP_CYPHER) || mode == VAL_CMP_GREMLIN) level.rel = VAL_REL_NULL;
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
    struct outcome closed = close_level(cmp->mode, *level, length_order, pending->v.tag == FMT_TAG_MAP);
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
    struct outcome item;
    CN_TRY(pair_outcome(cmp->mode, &left->v, &right->v, &item));
    CN_TRY(skip_begun(&cmp->left, left));
    CN_TRY(skip_begun(&cmp->right, right));
    fold(level, item);
    return CN_OK;
}

/* Every item must have a rank, also in parts the comparison skips, so equality fails exactly where val_key does. */
static cn_status ranked(uint8_t mode, const val_ref *value)
{
    struct val_walk walk;
    struct val_item item;
    val_walk_init(&walk, value);
    for (;;) {
        if (!val_walk_next(&walk, &item)) return CN_ERR_INTERNAL;
        if (item.ev == VAL_EV_DONE) return CN_OK;
        if ((item.ev == VAL_EV_SCALAR || item.ev == VAL_EV_BEGIN) && !val_keyable(mode, &item.v)) return CN_ERR_TYPE;
    }
}

static cn_status compare(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *ctx,
                         struct outcome *out)
{
    if (mode < VAL_CMP_CYPHER || mode > VAL_CMP_SPARQL_VALUE) return CN_ERR_ARGUMENT;
    // shortcut: large values are compared through val_reader, which comes with lob; until then they are refused.
    if (left->tag == FMT_TAG_LOB_REF || right->tag == FMT_TAG_LOB_REF) return CN_ERR_UNSUPPORTED;
    CN_TRY(ranked(mode, left));
    CN_TRY(ranked(mode, right));
    struct val_cmp *cmp = (struct val_cmp *)(void *)ctx->scratch;
    struct val_item left_item;
    struct val_item right_item;
    val_walk_init(&cmp->left, left);
    val_walk_init(&cmp->right, right);
    cmp->depth = 0;
    cmp->mode = mode;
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
    *out = close_level(VAL_CMP_CYPHER, cmp->levels[0], 0, false);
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
