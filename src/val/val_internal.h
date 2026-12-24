/* Shared inside val: the value walker, numbers as base-100 digit views, and buffered output to a sink. */
#ifndef CN_VAL_INTERNAL_H
#define CN_VAL_INTERNAL_H

#include "pc.h"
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

/* Bytes in memory (large is null) or at off in a large value. */
struct val_span {
    const uint8_t *ptr;
    struct val_large *large;
    uint64_t off;
    uint64_t len;
};

/* One walk step. SCALAR and BEGIN carry the value (a list, set, map or path for BEGIN), END carries only its tag, and
 * KEY carries a map key as a string. in is the container that holds the item or, for END, the one that holds the closed
 * container. An item of a large value that is longer than an inline value has v.u.s.ptr null, and span covers the bytes
 * that u.s would hold. */
struct val_item {
    val_ref v;
    struct val_span span;
    uint8_t ev;
    uint8_t in;
    bool reversed;
};

/* The bytes that u.s holds for an item, or its span when it is longer than an inline value. */
static inline struct val_span val_item_bytes(const struct val_item *item)
{
    if (item->span.large != nullptr) return item->span;
    return (struct val_span){.ptr = item->v.u.s.ptr, .len = item->v.u.s.len};
}

/* A large value read through lob_read. status keeps the first error: a read error, or CN_ERR_CORRUPT_PAGE for content
 * that breaks its layout. A walk brings the value into window piece by piece, and fill is the offset just past the
 * window. limbs caches the limbs of a long decimal. */
enum : uint32_t { VAL_WINDOW = 1536, VAL_LIMB_CACHE = 64, VAL_DEEP_FRAMES = 32 };
struct val_large {
    struct buf_pool *pool;
    lob_loc loc;
    uint64_t fill;
    uint64_t cache_first;
    uint32_t cache_n;
    cn_status status;
    uint8_t limbs[4 * VAL_LIMB_CACHE];
    uint8_t window[VAL_WINDOW];
};

/* value is a LOB_REF; pool reads it. */
void val_large_init(struct val_large *large, struct buf_pool *pool, const val_ref *value);
/* Reads exactly n bytes at off, inside the value. false, with the status kept, on a read error. */
[[nodiscard]] bool val_large_read(struct val_large *large, uint64_t off, uint8_t *dst, uint32_t n);
/* For content that breaks its layout: sets CN_ERR_CORRUPT_PAGE unless an error came first. Returns false. */
bool val_large_fail(struct val_large *large);

static inline bool val_is_container(uint8_t tag)
{
    return tag == FMT_TAG_LIST || tag == FMT_TAG_SET || tag == FMT_TAG_MAP || tag == FMT_TAG_PATH ||
           tag == FMT_TAG_VALUE_MAP || tag == FMT_TAG_OBJECT_PATH;
}

/* u.s is the content alone. */
static inline bool val_content_tag(uint8_t tag)
{
    return tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_IRI;
}

/* u.s is the whole encoding after the tag. */
static inline bool val_body_tag(uint8_t tag)
{
    return val_is_container(tag) || tag == FMT_TAG_DECIMAL || tag == FMT_TAG_VECTOR || tag == FMT_TAG_RDF_LITERAL ||
           tag == FMT_TAG_PROPERTY;
}

/* n bytes at pos, in place or read into buf. nullptr after a read error. */
const uint8_t *val_span_at(const struct val_span *span, uint64_t pos, uint8_t *buf, uint32_t n);
/* Byte order as in val_bytes_order. 0 after a read error, which the large value keeps. */
int val_span_order(const struct val_span *left, const struct val_span *right);

/* The parts of an RDF literal, with the lexical form and the language as spans of its body. */
struct val_literal {
    struct val_span lexical;
    struct val_span language;
    uint64_t datatype;
    uint8_t direction;
};

/* false after a read error, or for a body that breaks the literal layout. A large body keeps the error as its
 * status. */
[[nodiscard]] bool val_literal_of(const struct val_span *body, struct val_literal *literal);

/* A list, set or map longer than an inline value inside a large one: its end, the items left (a map counts keys and
 * values), and the offset and length of its last key (UINT64_MAX before the first). */
struct val_deep {
    uint64_t end;
    uint64_t left;
    uint64_t key_at;
    uint64_t key_len;
    uint8_t tag;
};

/* Walks a value depth first with an explicit stack and checks every item as a whole value. A frame packs the
 * container's end offset from base (11 bits), the items left (12 bits, where a map counts keys and values) and the
 * kind. A large value is read through large's window, from at up to stop. Its longer containers are deep frames below
 * the short ones, with level n_deep in deep[(n_deep - 1) % VAL_DEEP_FRAMES] for the last n_known levels. A long path
 * ends at path_stop. */
struct val_walk {
    const uint8_t *base;
    base_cursor cur;
    val_ref top;
    const uint8_t *path_end;
    uint64_t path_steps;
    uint64_t path_graph;
    uint64_t path_node;
    uint8_t stashed_node[VAL_NODE_BYTES];
    struct val_large *large;
    const uint8_t *large_end;
    uint64_t at;
    uint64_t stop;
    uint64_t path_stop;
    uint64_t n_deep;
    uint32_t n_known;
    uint32_t depth;
    uint8_t state;
    uint8_t path_phase;
    bool path_deep;
    uint32_t frames[VAL_WALK_DEPTH];
    struct val_deep deep[VAL_DEEP_FRAMES];
    struct pc_stack *spill; /* set after init: the older deep frames wait here instead of being found again */
};

/* large reads v when v is a LOB_REF, and is nullptr otherwise. */
void val_walk_init(struct val_walk *walk, const val_ref *v, struct val_large *large);
/* Walks the len bytes at start of large as a value of tag, that is, its encoding after the tag. */
void val_walk_init_at(struct val_walk *walk, struct val_large *large, uint8_t tag, uint64_t start, uint64_t len);
/* The items of a list (or a map's keys and values) whose item encodings are the len bytes at 0 of large, which must be
 * whole. */
[[nodiscard]] bool val_walk_count(struct val_walk *walk, struct val_large *large, bool map, uint64_t len,
                                  uint64_t *count);
/* false when the value breaks a rule, and the walk is then over. */
[[nodiscard]] bool val_walk_next(struct val_walk *walk, struct val_item *item);
/* Ends the innermost open container, so its END comes next. map_null is set when a skipped map entry holds null. */
[[nodiscard]] bool val_walk_skip_rest(struct val_walk *walk, bool *map_null);
/* Why a walk returned false: the status of its large value, CN_ERR_CORRUPT_PAGE for large content, otherwise a bug. */
cn_status val_walk_error(const struct val_walk *walk);
/* Reads one value at the cursor. A nested one may not be a large-value reference, unbound or a MERGE_SUM pair. */
[[nodiscard]] bool val_value_read(base_cursor *cur, bool nested, val_ref *out);

/* The rank byte of a tag in a mode. 0 for a type that the mode does not order, or for a mode that does not exist. */
uint8_t val_rank(uint8_t mode, uint8_t tag);
/* Whether an item has a key in the mode: it needs a rank and, in SQL, a duration must be of one interval kind. */
bool val_keyable(uint8_t mode, const val_ref *item);

/* Number of days in a month in the proleptic Gregorian calendar. */
uint32_t val_month_days(int64_t year, uint32_t month);

/* Fixed temporal bodies hold values inside the year range. Durations keep nanoseconds in [0, 10^9). */
[[nodiscard]] bool val_temporal_valid(uint8_t tag, const uint8_t *fixed);

/* A number as fmt's key sees it: class, base-100 exponent and digits 0.d1..dk. They are read from the base-10^9 limbs
 * of the integer D (borrowed decimal limbs, the limbs of a large decimal, or own), with shift leading zero digits. */
enum { VAL_NUM_OWN_LIMBS = 90 };
struct val_num {
    const uint8_t *limb_bytes;
    struct val_large *large;
    uint64_t limbs_at;
    uint64_t n_limbs;
    uint64_t exp_abs;
    uint64_t n_digits;
    uint64_t n_base100;
    int64_t scale; /* a decimal's digits after the point: 1.0 and 1.00 are one value but two SPARQL terms */
    uint32_t top_digits;
    uint32_t shift;
    uint8_t number_class;
    bool exp_negative;
    uint32_t own[VAL_NUM_OWN_LIMBS];
};

/* Up to cap significant decimal digits, most significant first. *more is set when a later digit was left out, which is
 * never zero. */
uint32_t val_num_decimal_digits(const struct val_num *num, uint8_t *dst, uint32_t cap, bool *more);
/* A finite number rounded half to even to the nearest double, as XPath promotes integers and decimals. */
double val_num_to_double(const struct val_num *num);
/* false when v is not an integer, float or decimal. */
[[nodiscard]] bool val_num_from_ref(const val_ref *v, struct val_num *num);
uint32_t val_large_limb(const struct val_num *num, uint64_t index);
/* Takes the bytes of a decimal after its tag in a large value, whose limbs are read through its cache. false after a
 * read error or for a broken layout. */
[[nodiscard]] bool val_num_from_span(const struct val_span *body, struct val_num *num);
/* The approximate length of the duration in nanoseconds, with months of 30.436875 days and days of 24 hours. */
void val_num_from_duration(const uint8_t *fixed, struct val_num *num);

/* A duration as SQL intervals and XPath durations see it: months, and an exact day-time length in nanoseconds with days
 * of 24 hours. order_class sorts negative year-month, negative day-time, zero, positive year-month, positive day-time,
 * then durations with both parts. */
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
/* The sign of memcmp of the keys of the two intervals. */
int val_interval_compare(const struct val_interval *left, const struct val_interval *right);
/* A float -0.0. */
bool val_negative_zero(const val_ref *value);
/* The sign of memcmp of the keys of the two numbers. */
int val_num_compare(const struct val_num *left, const struct val_num *right);

/* Buffered writes to a sink. The first error sticks and later writes do nothing. */
struct val_out {
    struct val_sink *sink;
    cn_status status;
    uint32_t len;
    uint8_t buf[256];
};

void val_out_put(struct val_out *out, const uint8_t *bytes, uint64_t n);
[[nodiscard]] cn_status val_out_flush(struct val_out *out);
void val_num_key(const struct val_num *num, struct val_out *out);
/* A decimal or integer in the to-scientific-string form of General Decimal Arithmetic. */
[[nodiscard]] cn_status val_dec_sci_text(const val_ref *value, struct val_sink *sink);

static inline void val_out_byte(struct val_out *out, uint8_t byte)
{
    val_out_put(out, &byte, 1);
}

static inline int64_t val_rd_i64(const uint8_t *bytes)
{
    return (int64_t)base_le64(bytes);
}

static inline uint32_t val_rd_u32(const uint8_t *bytes)
{
    return base_le32(bytes);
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
