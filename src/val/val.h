/* Layer 8: value encoding and decoding, comparison and keys per mode, decimal and temporal arithmetic. These are pure
 * and run on any thread. Builders and readers run on engine workers, as they may fix temp pages. */
#ifndef CN_VAL_H
#define CN_VAL_H

#include "base.h"
#include "bt.h"
#include "fmt.h"

/* Comparison modes. Each mode has one equality, one relational outcome, one total order and one key. */
enum val_mode : uint8_t {
    VAL_CMP_CYPHER = 1,
    VAL_CMP_SQL,
    VAL_CMP_GREMLIN,
    VAL_CMP_SPARQL_TERM,
    VAL_CMP_SPARQL_VALUE,
};

/* The outcome of a < b. UNORDERED makes <, <=, > and >= all false (NaN against a number), and NULL makes them null. */
enum val_rel : uint8_t { VAL_REL_LT, VAL_REL_EQ, VAL_REL_GT, VAL_REL_UNORDERED, VAL_REL_NULL };

enum : int64_t {
    VAL_DATE_DAYS_MIN = -365243219162,
    VAL_DATE_DAYS_MAX = 365241780471,
    VAL_DAY_NANOS = 86400000000000,
    VAL_OFFSET_SECONDS_MAX = 64800,
};

/* A decoded value. integer: i. float: f. string, bytes and IRI: s is the content. list, set, map, path, decimal,
 * vector, RDF literal and property: s is the body after the tag. Every other fixed-size body (temporals, node,
 * relationship, UUID, blank node, MERGE_SUM pair, large-value reference) is copied into raw as encoded. s borrows the
 * decoded bytes and is at most FMT_INLINE_VALUE_MAX long. */
typedef struct val_ref {
    uint8_t tag;
    uint8_t pad[7];
    union {
        int64_t i;
        double f;
        cn_slice s;
        uint8_t raw[40];
    } u;
} val_ref;
static_assert(sizeof(val_ref) == 48);

static inline val_ref val_null(void)
{
    return (val_ref){.tag = FMT_TAG_NULL};
}
static inline val_ref val_int(int64_t value)
{
    return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = value};
}
static inline val_ref val_float(double value)
{
    return (val_ref){.tag = FMT_TAG_FLOAT, .u.f = value};
}
static inline val_ref val_bool(bool value)
{
    return (val_ref){.tag = value ? FMT_TAG_TRUE : FMT_TAG_FALSE};
}

/* Receives output bytes in order, in pieces; a value builder, a hash or a buffer. bytes is borrowed for the call. */
struct val_sink {
    cn_status (*write)(struct val_sink *sink, const uint8_t *bytes, uint32_t n);
};

struct val_tz;

/* A comparison context: the zone table, the pool that reads large values, and the state of the comparison walk with a
 * window per side. Single owner. */
struct val_ctx {
    const struct val_tz *zones;
    struct buf_pool *pool;
    alignas(16) uint8_t scratch[12288];
};

/* Decodes one whole inline value encoding: at most FMT_INLINE_VALUE_MAX bytes, with the items of lists, sets and maps
 * checked as whole values and paths walked. out borrows from input. Returns false, with *out zeroed and the cursor
 * unchanged, on anything a writer would not produce. The caller reports the CN_ERR_CORRUPT_* of its context. A
 * large-value reference keeps its 32-byte fmt_lob in raw, not yet bound to a file. */
[[nodiscard]] bool val_decode(base_cursor *input, val_ref *out);

/* Writes the encoding of value, checked with val_decode before the sink sees a byte, so it is exactly what the decoder
 * reads back. CN_ERR_ARGUMENT for a value that the decoder would refuse. CN_ERR_UNSUPPORTED for a large value (LOB_REF)
 * or one whose encoding exceeds FMT_INLINE_VALUE_MAX. Use lob_read for large values. Sink errors pass through. */
[[nodiscard]] cn_status val_encode(const val_ref *value, struct val_sink *sink);

/* Reject row-only containers anywhere in a property. */
[[nodiscard]] cn_status val_check_property(struct buf_pool *pool, const val_ref *value);

/* Collects one string, bytes, IRI, list or map value: appends are its content, or whole item encodings of any length,
 * a map's keys (LEB128 length, then the bytes) before their values, that may be split across appends. Holds one temp
 * page from init to close, pinned once an inline value is finished; a value past an inline one goes on as a temp large
 * value. */
struct val_builder {
    struct run_ctx *ctx;
    struct buf_frame *frame;
    uint64_t page;
    uint64_t id;
    uint32_t len;
    cn_status status;
    uint8_t tag;
    bool open;
    bool large;
    bool encoded; /* appends are the value's encoding after its tag, head included */
    bool checked; /* the body is items whole items of checked values */
    uint64_t items;
    struct lob_writer lob;
};

/* Streams the content of a string, bytes or IRI value: len bytes, which come after skip in a large value. */
struct val_reader {
    val_ref value;
    struct run_ctx *ctx;
    uint64_t pos;
    uint64_t skip;
    uint64_t len;
};

/* CN_ERR_TYPE for another tag, or the errors of tmp_pages_alloc and buf_new. Close the builder even when this fails. */
[[nodiscard]] cn_status val_builder_init(struct val_builder *builder, struct run_ctx *ctx, uint8_t tag);
/* A builder of a value of any tag with a variable body, given whole. Each append adds to the value's encoding after its
 * tag (head, then body), so the caller can write a decimal, vector, RDF literal, set, path or nested containers of any
 * size and depth in one pass. Finish checks the encoding as val_decode does. CN_ERR_TYPE for a tag without a known
 * head. */
[[nodiscard]] cn_status val_builder_init_encoded(struct val_builder *builder, struct run_ctx *ctx, uint8_t tag);
/* Temp and large-value errors. The first error sticks. */
[[nodiscard]] cn_status val_builder_append(struct val_builder *builder, cn_slice bytes);
/* An inline out borrows the pinned page until val_builder_close. A value whose encoding exceeds FMT_INLINE_VALUE_MAX is
 * a LOB_REF whose lob_loc holds the encoding after the tag. It is the caller's temp large value, to be dropped with
 * lob_drop_temp. CN_ERR_ARGUMENT for content that the decoder refuses (bad UTF-8, a body that is not whole items, map
 * keys out of order), also in items longer than an inline value. CN_ERR_CANCELLED when ctx->cancel is set while the
 * content of a large value is copied behind its head. Finish only once. */
[[nodiscard]] cn_status val_builder_finish(struct val_builder *builder, val_ref *out);
/* Like val_builder_finish, for a list body that the caller wrote as items whole encodings of values already checked,
 * such as values that an expression made. A large value is not walked again, so nesting a value costs only its copy. */
[[nodiscard]] cn_status val_builder_finish_items(struct val_builder *builder, uint64_t items, val_ref *out);
/* Unpins and frees the page, and a large value that is not yet finished. Safe on a zeroed or failed builder. */
void val_builder_close(struct val_builder *builder);
/* For a value kept past the turn. An inline out of val_builder_finish is copied into bytes and its page is unpinned, as
 * a task holds no pin between turns. A large value is left as it is. */
void val_builder_keep(struct val_builder *builder, val_ref *value, uint8_t bytes[FMT_INLINE_VALUE_MAX]);
/* CN_ERR_TYPE for a value without byte content, large values included. Large values are read through lob_read, past
 * their length, which must match: read errors, CN_ERR_CORRUPT_PAGE. The reader borrows what value borrows. */
[[nodiscard]] cn_status val_reader_open(struct val_reader *reader, const val_ref *value, struct run_ctx *ctx);
/* Reads min(cap, bytes left). Returns CN_EOF with *n 0 at the end. */
[[nodiscard]] cn_status val_reader_read(struct val_reader *reader, uint8_t *dst, uint32_t cap, uint32_t *n);
/* The value's content as a base_src, read by position through reader, which must outlive out. Same errors as open. */
[[nodiscard]] cn_status val_src_open(struct base_src *out, struct val_reader *reader, const val_ref *value,
                                     struct run_ctx *ctx);

/* The items of a list, set or map, inline or large, one per call in fixed memory. It holds no page between calls, so
 * its owner may stop on CN_WAIT and call again later. The value, and the pool of a large value, must outlive it. */
struct val_items {
    alignas(16) uint8_t state[6144];
};

/* CN_ERR_TYPE for a value of another kind. CN_ERR_ARGUMENT for a large value (LOB_REF) with a nullptr pool. Call next
 * only after open succeeds. */
[[nodiscard]] cn_status val_items_open(struct val_items *items, const val_ref *value, struct buf_pool *pool);
/* The next item, or CN_EOF after the last: a map's key as a string and its value, and a null key in a list or set. A
 * key or value longer than an inline value comes with u.s.ptr nullptr and its length in u.s.len. Read it with
 * val_items_read or, for a list, set or map, open it with val_items_open_item. A shorter one comes whole. Both
 * borrow until the next call. Read errors, and CN_ERR_CORRUPT_PAGE for a large value that breaks its layout, end the
 * reading. */
/* With key null, a value-keyed map yields the key and its value on successive calls. */
[[nodiscard]] cn_status val_items_next(struct val_items *items, val_ref *key, val_ref *value);
/* Reads up to cap bytes, starting at off, of what u.s holds for the last key (key true) or value. *n is 0 at the end.
 * CN_ERR_TYPE for an item without such bytes, CN_ERR_ARGUMENT for off past them, or read errors. */
[[nodiscard]] cn_status val_items_read(const struct val_items *items, bool key, uint64_t off, uint8_t *dst,
                                       uint32_t cap, uint32_t *n);
/* Opens the items of parent's last value, a list, set or map of any length. parent must not move while child reads a
 * short one. Same errors as val_items_open. */
[[nodiscard]] cn_status val_items_open_item(struct val_items *child, const struct val_items *parent);

/* Where a reader of a large list, set or map stands between two of its items: enough to go on from there, so a
 * reader deep in a value keeps 80 bytes per level it is inside instead of a val_items. */
struct val_items_mark {
    alignas(8) uint8_t state[80];
};
/* false when items is not between two items of its own large container. */
[[nodiscard]] bool val_items_mark(const struct val_items *items, struct val_items_mark *mark);
/* Continues from mark in items, which must read the same large value. */
void val_items_resume(struct val_items *items, const struct val_items_mark *mark);

/* The normalized key of v in mode. Keys are equal exactly for equivalent values, their memcmp order is the total order,
 * and no key is a proper prefix of another. A large value (LOB_REF) is read through pool and gets the key its inline
 * twin would. CN_ERR_TYPE for a type that the mode does not order. CN_ERR_ARGUMENT for a large value with a nullptr
 * pool. Read errors, CN_ERR_CORRUPT_PAGE for a large value that breaks its layout, and sink errors pass through. */
[[nodiscard]] cn_status val_key(const val_ref *value, uint8_t mode, struct buf_pool *pool, struct val_sink *key_out);

/* tri: 1 true, 0 false, -1 null (unknown). Same errors as val_key, with large values read through ctx->pool. */
[[nodiscard]] cn_status val_equal(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *ctx,
                                  int8_t *tri);

/* ord: the total order, as the sign of memcmp of the two keys. rel: what a < b and its siblings answer. */
[[nodiscard]] cn_status val_compare(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *ctx,
                                    int8_t *ord, uint8_t *rel);

/* Whether equality in mode, between values whose tags are in the bit sets tags_left and tags_right (bit 1 << tag), is
 * exactly key equivalence. This leaves out null, unbound and NaN, which a key operation never matches. When false, keys
 * only find candidates and val_equal decides. */
[[nodiscard]] bool val_mode_eq_is_key(uint8_t mode, uint32_t tags_left, uint32_t tags_right);

/* Converts decimal text [+-](digits[.[digits]]|.digits)[(e|E)[+-]digits], read in pieces from text, to its decimal
 * value encoding. CN_ERR_ARGUMENT for other text or a scale outside +-(2^63 - 1). Source errors pass through. */
[[nodiscard]] cn_status val_dec_parse(const struct base_src *text, struct val_sink *sink);
/* The same encoding written in pieces, for a caller that cannot take it whole. open checks text and gives the size of
 * the encoding. Each next writes up to cap of the following bytes, and fewer only at the end. text must outlive it. */
struct val_dec_stream {
    const struct base_src *src;
    uint64_t off; /* past the next limb's last digit */
    uint64_t significant, limbs, limb;
    uint8_t head[24];
    uint32_t head_len, head_pos;
    uint8_t part[4];
    uint32_t part_pos;
};
[[nodiscard]] cn_status val_dec_stream_open(struct val_dec_stream *stream, const struct base_src *text, uint64_t *size);
[[nodiscard]] cn_status val_dec_stream_next(struct val_dec_stream *stream, uint8_t *dst, uint32_t cap, uint32_t *n);

/* A decimal or integer as plain text: the sign, the digits, a point before the last scale digits, and zeros for a
 * negative scale. The text has no length limit. It stops at the sink's first error, so a sink that checks cancel bounds
 * it. */
[[nodiscard]] cn_status val_dec_text(const val_ref *value, struct val_sink *sink);

/* Rounding of a quotient to its scale: toward zero, half away from zero, or half to even. */
enum val_round : uint8_t { VAL_ROUND_DOWN, VAL_ROUND_HALF_UP, VAL_ROUND_HALF_EVEN };

/* left / right with scale fractional digits, a scale that the language picks. CN_ERR_ARGUMENT for a zero divisor, the
 * scale -2^63 or another rounding. CN_ERR_UNSUPPORTED for a quotient over 248 limbs (2,232 digits), without a worker
 * context. CN_ERR_TYPE as for add. */
[[nodiscard]] cn_status val_dec_div(const val_ref *left, const val_ref *right, int64_t scale, uint8_t rounding,
                                    struct val_sink *sink);

[[nodiscard]] cn_status val_dec_double(struct buf_pool *pool, const val_ref *value, double *out);
enum val_dec_op : uint8_t { VAL_DEC_ADD, VAL_DEC_SUB, VAL_DEC_MUL, VAL_DEC_DIV };
[[nodiscard]] cn_status val_dec_eval(struct run_ctx *ctx, uint8_t op, const val_ref *left, const val_ref *right,
                                     int64_t scale, uint8_t rounding, struct val_sink *sink);

/* Float text [+-](digits[.[digits]]|.digits)[(e|E)[+-]digits], or NaN, [+-]INF and [+-]Infinity, read in pieces and
 * rounded half to even to the nearest double, whatever its length. CN_ERR_ARGUMENT for other text, and for a finite
 * text beyond the double range, in which case *out is the signed infinity. */
[[nodiscard]] cn_status val_float_parse(const struct base_src *text, double *out);

/* The shortest of 15, 16 or 17 significant digits that reads back to the same bits. Plain from 10^-3 to below 10^7
 * (0.001, 1.0, 1234567.0), otherwise one digit, a point and an exponent (1.0E7, 1.5E-4). Also -0.0, NaN, Infinity and
 * -Infinity. */
[[nodiscard]] cn_status val_float_text(double value, struct val_sink *sink);

/* A decimal or integer as its sign, its scale and the ASCII digits of its magnitude (value = digits x 10^-scale). The
 * first digit is not zero unless the value is zero. The digits stop at the sink's first error. */
[[nodiscard]] cn_status val_dec_digits(const val_ref *value, bool *negative, int64_t *scale, struct val_sink *digits);

enum : uint8_t { VAL_TEXT_PLAIN = 1, VAL_TEXT_JSON };
/* A scalar as text. Numbers: integer digits, float text, and decimals in the to-scientific-string form (plain when the
 * exponent is at most 0 and the adjusted exponent at least -6, otherwise 1.25E+7). Temporals use the ISO 8601 extended
 * form: 2015-07-21, with years outside 0-9999 signed and at least four digits long; 21:40:32.142, with the fraction
 * written without trailing zeros; offsets Z or +01:00 (+01:00:30 with seconds); a named zone in brackets after the
 * offset; durations P1Y2M3DT4H5M6.5S, with each part signed, and PT0S when zero. Bytes are in lower-case hex, UUIDs are
 * 8-4-4-4-12, blank nodes are _:b7, an RDF literal is its lexical form, and null and unbound are null. JSON quotes and
 * escapes every text that is not a JSON number, boolean or null, and gives NaN and the infinities as "NaN", "Infinity"
 * and "-Infinity". CN_ERR_TYPE for a list, set, map, node, relationship, path, vector or property. CN_ERR_UNSUPPORTED
 * for a large value. */
[[nodiscard]] cn_status val_text(const val_ref *value, uint8_t style, struct val_sink *sink);

/* Converts the temporal text that val_text prints to the value encoding of tag. It also accepts HH:MM without seconds,
 * and a sign with four to nine year digits. A zone in brackets needs the offset that the zone has at that local time.
 * CN_ERR_ARGUMENT for any other text or a value out of range, CN_ERR_TYPE for a tag that is not temporal. */
[[nodiscard]] cn_status val_temporal_parse(uint8_t tag, cn_slice text, struct val_sink *sink);

/* Proleptic Gregorian calendar, for years -999,999,999 to 999,999,999. false outside that range. */
[[nodiscard]] bool val_date_from_civil(int64_t year, uint32_t month, uint32_t day, int64_t *days);
void val_date_to_civil(int64_t days, int64_t *year, uint32_t *month, uint32_t *day);

/* Embedded zone table: one pinned release of IANA, built with backward and without backzone; zone ids
 * are 1-based position in name byte order, 0 means only offset; names must match exactly. */
const struct val_tz *val_tz_table(void);
[[nodiscard]] bool val_tz_find(const struct val_tz *zones, cn_slice name, uint16_t *id);
[[nodiscard]] bool val_tz_name(const struct val_tz *zones, uint16_t id, cn_slice *name);

/* The zone's offset east of UTC, in seconds, at an instant. CN_ERR_UNKNOWN_ZONE for an id the table lacks,
 *
 * CN_ERR_ARGUMENT for seconds beyond +-2^56 (val_tz_local too). */
[[nodiscard]] cn_status val_tz_offset(const struct val_tz *zones, uint16_t id, int64_t utc_seconds, int32_t *offset);

/* The instant and offset of a local time in a zone. In an overlap, this is the preferred offset when it is one of the
 * two, otherwise the earlier one. In a gap, it is the offset after the gap, with the time moved later by the gap's
 * length. */
[[nodiscard]] cn_status val_tz_local(const struct val_tz *zones, uint16_t id, int64_t local_seconds, int32_t preferred,
                                     int64_t *utc_seconds, int32_t *offset);

/* t plus dur: months (clamped to the month's last day), then days, then the time part; a date takes only the whole days
 * of the time part, a time only the time part, wrapping at midnight. CN_ERR_ARGUMENT for a result outside the year
 * range, CN_ERR_UNKNOWN_ZONE for a datetime with a named zone the table lacks, CN_ERR_TYPE for other types. With a
 * named zone, months and then days move the local time, each resolved as val_tz_local does with the current offset
 * preferred, and the time part moves the instant. */
[[nodiscard]] cn_status val_temporal_add(const val_ref *temporal, const val_ref *dur, const struct val_tz *zones,
                                         val_ref *out);

/* Exact sums: a two's-complement fixed-point integer, with limb 0 the lowest. Its bit 0 is 2^-1074 (36 limbs: every
 * double, with carry room for 2^64 additions) or 2^-2148 (72 limbs: every product of two doubles). Every add carries,
 * so a sum has one form whatever the order of the adds. Zeroed to start. */
enum : uint32_t { VAL_XACC36_LIMBS = 36, VAL_XACC72_LIMBS = 72, VAL_XACC36_BYTES = 288, VAL_XACC72_BYTES = 576 };
struct val_xacc36 {
    int64_t limb[VAL_XACC36_LIMBS];
    uint64_t pinf, ninf, nan;
};
struct val_xacc72 {
    int64_t limb[VAL_XACC72_LIMBS];
};
/* Infinities and NaN are counted, and every finite double is added exactly. */
void val_xacc_add(struct val_xacc36 *acc, double value);
void val_xacc_add_acc(struct val_xacc36 *acc, const struct val_xacc36 *other);
/* Rounds to nearest, ties to even. A total past the binary64 range is an infinity. The result is NaN after a NaN or
 * both infinities. */
double val_xacc_round(const struct val_xacc36 *acc);
/* Fixed length so prefix-free, memcmp orders encodings as their sums. false if infinity or NaN. */
[[nodiscard]] bool val_xacc_encode(const struct val_xacc36 *acc, uint8_t out[VAL_XACC36_BYTES]);
void val_xacc_decode(const uint8_t bytes[VAL_XACC36_BYTES], struct val_xacc36 *out);
/* The exact product of two finite doubles. */
void val_xacc_add_product(struct val_xacc72 *acc, double left, double right);
void val_xacc72_add_acc(struct val_xacc72 *acc, const struct val_xacc72 *other);
/* Multiplies the sum by 2^bits (0 < bits < 64). */
void val_xacc72_shift(struct val_xacc72 *acc, uint32_t bits);
double val_xacc72_round(const struct val_xacc72 *acc);
int val_xacc72_cmp(const struct val_xacc72 *left, const struct val_xacc72 *right);
void val_xacc72_encode(const struct val_xacc72 *acc, uint8_t out[VAL_XACC72_BYTES]);

#endif
