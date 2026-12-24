/* Private to vec: unsigned big integers as little-endian 32-bit digits with an explicit count and no leading zero digit
 * (zero has count 0). They serve the exact cosine order, encoding and rounding. */
#ifndef CN_VEC_INTERNAL_H
#define CN_VEC_INTERNAL_H

#include "bt.h"
#include "vec.h"

enum : uint32_t {
    VEC_ACC_DIGITS = 2 * VEC_LIMBS,
    /* The largest number formed is the cosine encoding's shifted square, below 2^16,912, plus division's spare digit.
     */
    VEC_BIG_DIGITS = 536,
};

uint32_t vec_big_trim(const uint32_t *lhs, uint32_t n);
uint64_t vec_big_bits(const uint32_t *lhs, uint32_t n);
int vec_big_cmp(const uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n);
/* The magnitude of a two's-complement accumulator, with its sign in *negative. */
uint32_t vec_big_from_acc(const int64_t limb[VEC_LIMBS], uint32_t out[VEC_ACC_DIGITS], bool *negative);
unsigned __int128 vec_big_to_u128(const uint32_t *lhs, uint32_t n);
/* out = lhs * rhs; out holds lhs_n + rhs_n digits and overlaps neither. */
uint32_t vec_big_mul(const uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n, uint32_t *out);
/* out = lhs << bits; out holds lhs_n + bits / 32 + 1 digits and does not overlap lhs. */
uint32_t vec_big_shl(const uint32_t *lhs, uint32_t lhs_n, uint64_t bits, uint32_t *out);
/* lhs += rhs in place; lhs holds max(lhs_n, rhs_n) + 1 digits. */
uint32_t vec_big_add(uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n);
/* lhs -= rhs in place. Requires lhs >= rhs. */
uint32_t vec_big_sub(uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n);
/* quot = num / den, and num becomes the remainder with *num_len its digit count. num holds *num_len + 1 digits, den is
 * scaled in place and restored, and quot holds *num_len - den_n + 1 digits. den_n >= 1. Returns the digit count of
 * quot. */
uint32_t vec_big_divmod(uint32_t *num, uint32_t *num_len, uint32_t *den, uint32_t den_n, uint32_t *quot);
/* out = floor(sqrt(value)). out holds value_n / 2 + 1 digits. value_n <= VEC_BIG_DIGITS / 2. */
uint32_t vec_big_isqrt(const uint32_t *value, uint32_t value_n, uint32_t *out);

/* The elements of a vector in order: read from the value when inline, and through a window refilled from the lob when
 * large. */
struct vec_body {
    const uint8_t *values;
    const struct run_ctx *run;
    lob_loc loc;
    uint32_t dims;
    uint32_t window_first; /* the element at window[0] */
    uint32_t window_n;
    uint8_t elem, header;
    bool large, list;
    uint8_t window[256];
};
/* CN_ERR_TYPE for a value that is not a vector. */
cn_status vec_body_of(const val_ref *value, const struct run_ctx *run, struct vec_body *out);
cn_status vec_body_at(struct vec_body *body, uint32_t index, double *out);
/* A binary64 value never above the exact distance of row to the query; -inf when none is computed. Assumes vec_check
 * passed for row. */
cn_status vec_distance_floor(const struct vec_query *query, const val_ref *row, const struct run_ctx *run, double *out);

/* CN_ERR_ARGUMENT naming owner of value and why it is refused by an index (or a query) of dims, other statuses as they
 * are. */
struct store_owner;
cn_status vec_refuse(const struct run_ctx *run, const struct store_owner *owner, uint32_t dims, bool index,
                     const val_ref *value, cn_status status);

/* The approximate index (VEC_SPEC_APPROX), keyed by the index's key_index. It handles a change of a covered vector,
 * where new_v is a vector that the index accepts or nullptr. The old entries go, and the new ones go under the nearest
 * leaf. Each install is made once across CN_WAIT, counted in prep->done. */
struct txn;
struct cat_index;
struct store_index_stmt;
struct store_index_prep;
struct store_wstate;
struct sch_wait_desc;
cn_status vec_ivf_change(struct txn *txn, const struct cat_index *index, const struct store_owner *owner,
                         const val_ref *old_v, const val_ref *new_v, struct store_index_stmt *stmt,
                         const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                         struct store_index_prep *prep);
/* The flush: splits and merges the leaves that the statement's changes touched. */
cn_status vec_ivf_flush_step(struct txn *txn, const struct cat_index *index, struct store_index_stmt *stmt,
                             const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                             bool *done);
void vec_ivf_stmt_drop(struct store_index_stmt *stmt);

/* The build over existing data: validates every covered vector as vec_build does, then writes the tree and the lists as
 * base trees published with the creating transaction. */
struct exec_ctx;
cn_status vec_ivf_build_open(struct vec_build *build, struct exec_ctx *exec, const struct cat_index *index);
cn_status vec_ivf_build_step(struct vec_build *build, struct sch_wait_desc *wait, bool *done);
void vec_ivf_build_close(struct vec_build *build);

/* search's candidates: a best-first walk of centroid tree reading lists until nprobe lists had entries and k entries
 * were seen, or tree ends. The order of the walk does not depend on nprobe, so a larger one only adds candidates. */
enum : uint32_t { VEC_PROBE_BYTES = 32768 };
/* The handle stays where it was opened. It holds no slab but those of its two iterators. */
struct vec_probe {
    alignas(8) uint8_t state[VEC_PROBE_BYTES];
};
struct vec_topk;
cn_status vec_probe_open(struct vec_probe *probe, struct txn *txn, struct run_ctx *run, const struct cat_index *index,
                         const struct vec_query *query, uint64_t k, uint64_t nprobe);
/* The next vector whose code does not rule it out of topk, as it is at the call: the caller adds its exact distance
 * before the next one. CN_PENDING at the end of a turn's share, CN_EOF after the last candidate. A refused page loses
 * nothing: the next call goes on with the entry it was refused for. */
cn_status vec_probe_next(struct vec_probe *probe, const struct vec_topk *topk, struct store_owner *owner);
/* Whether the walk read every list and left out a vector its code only makes unlikely: only the exact scan then gives
 * the top k. */
bool vec_probe_cut(const struct vec_probe *probe);
void vec_probe_close(struct vec_probe *probe);

/* vector.search_exact and vector.search_approx. */
struct exec_funcs;
cn_status vec_search_register(struct exec_funcs *funcs);
/* db.indexes. */
cn_status vec_indexes_register(struct exec_funcs *funcs);

#endif
