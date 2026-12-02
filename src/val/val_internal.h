/* Shared inside val: the value walker, numbers as base-100 digit views, and buffered output to a sink. */
#ifndef CN_VAL_INTERNAL_H
#define CN_VAL_INTERNAL_H

#include "val.h"

enum : uint32_t {
    VAL_LIMB_BASE = 1000000000,
    /* Each nesting level costs at least a tag, a count and a byte length, so an inline value nests at most 333 deep. */
    VAL_WALK_DEPTH = FMT_INLINE_VALUE_MAX / 3,
    VAL_NODE_BYTES = 16,
    VAL_REL_BYTES = 40,
    VAL_REL_ID_OFFSET = 32,
    VAL_PATH_STEP_BYTES = VAL_REL_BYTES + 1 + VAL_NODE_BYTES,
};

enum val_ev : uint8_t { VAL_EV_SCALAR = 1, VAL_EV_BEGIN, VAL_EV_KEY, VAL_EV_END, VAL_EV_DONE };
enum val_in : uint8_t { VAL_IN_NONE, VAL_IN_LIST, VAL_IN_MAP, VAL_IN_PATH };

/* One walk step. SCALAR and BEGIN carry the value (BEGIN: a list, set, map or path; END: its tag), KEY a map key as a
 * string; in is the container holding the item, or for END the one holding the closed container. */
struct val_item {
    val_ref v;
    uint8_t ev;
    uint8_t in;
    bool reversed;
};

/* Walks an inline value depth first with an explicit stack, checking every item as a whole value. A frame packs the
 * container's end offset from base (11 bits), the items left (12 bits; a map counts keys and values) and the kind. */
struct val_walk {
    const uint8_t *base;
    base_cursor cur;
    val_ref top;
    const uint8_t *path_end;
    uint64_t path_steps;
    uint64_t path_graph;
    uint64_t path_node;
    uint8_t stashed_node[VAL_NODE_BYTES];
    uint32_t depth;
    uint8_t state;
    uint8_t path_phase;
    uint32_t frames[VAL_WALK_DEPTH];
};

void val_walk_init(struct val_walk *walk, const val_ref *v);
/* false when the value breaks a rule; then the walk is over. */
[[nodiscard]] bool val_walk_next(struct val_walk *walk, struct val_item *item);
/* Ends the innermost open container: its END comes next. map_null is set when a skipped map entry holds null. */
[[nodiscard]] bool val_walk_skip_rest(struct val_walk *walk, bool *map_null);
/* Reads one value at the cursor; a nested one may not be a large-value reference, unbound or a MERGE_SUM pair. */
[[nodiscard]] bool val_value_read(base_cursor *cur, bool nested, val_ref *out);

/* The rank byte of a tag in a mode, 0 for a type the mode does not order or a mode that does not exist. */
uint8_t val_rank(uint8_t mode, uint8_t tag);
/* Whether an item has a key in the mode: a rank, and in SQL a duration that is one kind of interval. */
bool val_keyable(uint8_t mode, const val_ref *item);

/* An RDF literal's parts, borrowed from its decoded body. */
struct val_literal {
    cn_slice lexical;
    cn_slice language;
    uint64_t datatype;
    uint8_t direction;
};

void val_literal_of(cn_slice body, struct val_literal *literal);

/* Days in a month of the proleptic Gregorian calendar. */
uint32_t val_month_days(int64_t year, uint32_t month);

/* Temporal fixed bodies hold values inside the year range; durations keep nanoseconds in [0, 10^9). */
[[nodiscard]] bool val_temporal_valid(uint8_t tag, const uint8_t *fixed);

/* A number as fmt's key sees it: class, base-100 exponent and digits 0.d1..dk, read from base-10^9 limbs of the
 * integer D (borrowed decimal limbs or own) with shift leading zero digits. */
enum { VAL_NUM_OWN_LIMBS = 90 };
struct val_num {
    const uint8_t *limb_bytes;
    uint64_t n_limbs;
    uint64_t exp_abs;
    uint64_t n_digits;
    uint64_t n_base100;
    uint32_t top_digits;
    uint32_t shift;
    uint8_t number_class;
    bool exp_negative;
    uint32_t own[VAL_NUM_OWN_LIMBS];
};

/* Up to cap significant decimal digits, most significant first; *more when a later one, never zero, was left out. */
uint32_t val_num_decimal_digits(const struct val_num *num, uint8_t *dst, uint32_t cap, bool *more);
/* A finite number rounded half to even to the nearest double, as XPath promotes integers and decimals. */
double val_num_to_double(const struct val_num *num);
/* false when v is not an integer, float or decimal. */
[[nodiscard]] bool val_num_from_ref(const val_ref *v, struct val_num *num);
/* The duration's approximate length in nanoseconds: months of 30.436875 days, days of 24 hours. */
void val_num_from_duration(const uint8_t *fixed, struct val_num *num);

/* A duration as SQL intervals and XPath durations see it: months, and an exact day-time length in nanoseconds with
 * days of 24 hours. order_class sorts negative year-month, negative day-time, zero, positive year-month, positive
 * day-time, then durations with both parts. */
enum : uint8_t {
    VAL_INTERVAL_NEGATIVE_MONTHS = 1,
    VAL_INTERVAL_NEGATIVE_DAYTIME,
    VAL_INTERVAL_ZERO,
    VAL_INTERVAL_POSITIVE_MONTHS,
    VAL_INTERVAL_POSITIVE_DAYTIME,
    VAL_INTERVAL_MIXED,
};
struct val_interval {
    int64_t months;
    uint8_t order_class;
    struct val_num daytime;
};

void val_interval_of(const uint8_t *fixed, struct val_interval *interval);
/* The sign of memcmp of the two intervals' keys. */
int val_interval_compare(const struct val_interval *left, const struct val_interval *right);
/* A float -0.0. */
bool val_negative_zero(const val_ref *value);
/* The sign of memcmp of the two numbers' keys. */
int val_num_compare(const struct val_num *left, const struct val_num *right);

/* Buffered writes to a sink; the first error sticks and later writes do nothing. */
struct val_out {
    struct val_sink *sink;
    cn_status status;
    uint32_t len;
    uint8_t buf[256];
};

void val_out_put(struct val_out *out, const uint8_t *bytes, uint64_t n);
[[nodiscard]] cn_status val_out_flush(struct val_out *out);
void val_num_key(const struct val_num *num, struct val_out *out);

static inline void val_out_byte(struct val_out *out, uint8_t byte)
{
    val_out_put(out, &byte, 1);
}

static inline int64_t val_rd_i64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value |= (uint64_t)bytes[i] << (8 * i);
    return (int64_t)value;
}

static inline uint32_t val_rd_u32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static inline int val_sign(int64_t left, int64_t right)
{
    return (left > right) - (left < right);
}

/* Lexicographic byte order, a prefix first. */
static inline int val_bytes_order(cn_slice left, cn_slice right)
{
    uint64_t common = left.len < right.len ? left.len : right.len;
    int order = common == 0 ? 0 : memcmp(left.ptr, right.ptr, common);
    if (order != 0) return order < 0 ? -1 : 1;
    return (left.len > right.len) - (left.len < right.len);
}

#endif
