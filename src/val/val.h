/* Layer 8: value decoding, comparison and keys per mode, decimal and temporal arithmetic. Pure; any thread. */
#ifndef CN_VAL_H
#define CN_VAL_H

#include "base.h"
#include "fmt.h"

/* Comparison modes; each mode has one equality, one relational outcome, one total order and one key. */
enum val_mode : uint8_t { VAL_CMP_CYPHER = 1 };

/* Outcome of a < b: UNORDERED makes <, <=, > and >= all false (NaN against a number), NULL makes them null. */
enum val_rel : uint8_t { VAL_REL_LT, VAL_REL_EQ, VAL_REL_GT, VAL_REL_UNORDERED, VAL_REL_NULL };

enum : int64_t {
    VAL_DATE_DAYS_MIN = -365243219162,
    VAL_DATE_DAYS_MAX = 365241780471,
    VAL_DAY_NANOS = 86400000000000,
    VAL_OFFSET_SECONDS_MAX = 64800,
};

/* A decoded value. integer: i; float: f; string, bytes and IRI: s is the content; list, set, map, path, decimal,
 * vector, RDF literal and property: s is the body after the tag; every other fixed-size body (temporals, node,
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

/* Receives output bytes in order, in pieces; a value builder, a hash or a buffer. bytes is borrowed for the call. */
struct val_sink {
    cn_status (*write)(struct val_sink *sink, const uint8_t *bytes, uint32_t n);
};

struct val_tz;

/* Comparison context: the zone table and the comparison walk's state. Single owner. */
struct val_ctx {
    const struct val_tz *zones;
    alignas(16) uint8_t scratch[4096];
};

/* One whole inline value encoding (at most FMT_INLINE_VALUE_MAX bytes, items of lists, sets and maps checked as whole
 * values, paths walked); out borrows from input. false, with *out zeroed and the cursor unchanged, on anything a writer
 * would not produce; the caller reports the CN_ERR_CORRUPT_* of its context. A large-value reference keeps its 32-byte
 * fmt_lob in raw, not yet bound to a file. */
[[nodiscard]] bool val_decode(base_cursor *input, val_ref *out);

/* The normalized key of v in mode: equal keys exactly for equivalent values, memcmp order the total order. CN_ERR_TYPE
 * for a type the mode does not order; sink errors pass through. */
[[nodiscard]] cn_status val_key(const val_ref *value, uint8_t mode, struct val_sink *key_out);

/* tri: 1 true, 0 false, -1 null (unknown). CN_ERR_TYPE as val_key. */
[[nodiscard]] cn_status val_equal(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *ctx,
                                  int8_t *tri);

/* ord: the total order, the sign of memcmp of the two keys; rel: what a < b and its siblings answer. */
[[nodiscard]] cn_status val_compare(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *ctx,
                                    int8_t *ord, uint8_t *rel);

/* Decimal text [+-](digits[.[digits]]|.digits)[(e|E)[+-]digits], read in pieces from text, to its decimal value
 * encoding. CN_ERR_ARGUMENT for other text or a scale outside +-(2^63 - 1); source errors pass through. */
[[nodiscard]] cn_status val_dec_parse(const struct base_src *text, struct val_sink *sink);

/* A decimal or integer as plain text: sign, digits, a point before the last scale digits, zeros for a negative scale.
 */
[[nodiscard]] cn_status val_dec_text(const val_ref *value, struct val_sink *sink);

/* Exact decimal arithmetic on decimals and integers, writing the result's value encoding. Sum and difference take the
 * larger scale, the product the sum of scales. CN_ERR_TYPE for another type, CN_ERR_ARGUMENT for a scale out of range
 * or a sum over 2^32 limbs. */
[[nodiscard]] cn_status val_dec_add(const val_ref *left, const val_ref *right, struct val_sink *sink);
[[nodiscard]] cn_status val_dec_sub(const val_ref *left, const val_ref *right, struct val_sink *sink);
[[nodiscard]] cn_status val_dec_mul(const val_ref *left, const val_ref *right, struct val_sink *sink);

/* Proleptic Gregorian calendar, years -999,999,999 to 999,999,999. false outside it. */
[[nodiscard]] bool val_date_from_civil(int64_t year, uint32_t month, uint32_t day, int64_t *days);
void val_date_to_civil(int64_t days, int64_t *year, uint32_t *month, uint32_t *day);

/* t plus dur: months (clamped to the month's last day), then days, then the time part; a date takes only the whole days
 * of the time part, a time only the time part, wrapping at midnight. CN_ERR_ARGUMENT for a result outside the year
 * range, CN_ERR_UNKNOWN_ZONE for a datetime with a named zone the table lacks, CN_ERR_TYPE for other types. */
[[nodiscard]] cn_status val_temporal_add(const val_ref *temporal, const val_ref *dur, const struct val_tz *zones,
                                         val_ref *out);

#endif
