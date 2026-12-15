/* Private to vec: unsigned big integers as little-endian 32-bit digits with an explicit count and no leading zero
 * digit (zero has count 0), for the exact cosine order, encoding and rounding. */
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
/* The magnitude of a two's-complement accumulator; *negative its sign. */
uint32_t vec_big_from_acc(const int64_t limb[VEC_LIMBS], uint32_t out[VEC_ACC_DIGITS], bool *negative);
uint32_t vec_big_from_u128(unsigned __int128 value, uint32_t out[4]);
unsigned __int128 vec_big_to_u128(const uint32_t *lhs, uint32_t n);
/* out = lhs * rhs; out holds lhs_n + rhs_n digits and overlaps neither. */
uint32_t vec_big_mul(const uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n, uint32_t *out);
/* out = lhs << bits; out holds lhs_n + bits / 32 + 1 digits and does not overlap lhs. */
uint32_t vec_big_shl(const uint32_t *lhs, uint32_t lhs_n, uint64_t bits, uint32_t *out);
/* lhs += rhs in place; lhs holds max(lhs_n, rhs_n) + 1 digits. */
uint32_t vec_big_add(uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n);
/* lhs -= rhs in place, lhs >= rhs. */
uint32_t vec_big_sub(uint32_t *lhs, uint32_t lhs_n, const uint32_t *rhs, uint32_t rhs_n);
/* quot = num / den and num becomes the remainder, *num_len its digit count. num holds *num_len + 1 digits; den is
 * scaled in place and restored; quot holds *num_len - den_n + 1 digits. den_n >= 1. Returns quot's count. */
uint32_t vec_big_divmod(uint32_t *num, uint32_t *num_len, uint32_t *den, uint32_t den_n, uint32_t *quot);
/* out = floor(sqrt(value)); out holds value_n / 2 + 1 digits; value_n <= VEC_BIG_DIGITS / 2. */
uint32_t vec_big_isqrt(const uint32_t *value, uint32_t value_n, uint32_t *out);

/* A vector's elements in order: inline from the value, large through a window refilled from the lob. */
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

/* CN_ERR_ARGUMENT naming owner and why value is refused by the index of spec; other statuses as they are. */
struct store_owner;
cn_status vec_refuse(const struct run_ctx *run, const struct store_owner *owner, const struct vec_spec *spec,
                     const val_ref *value, cn_status status);

/* The approximate index (VEC_SPEC_APPROX), keyed by the index's key_index. A change of a covered vector, new_v a
 * vector the index accepts or nullptr: its old entries go, its new ones go under the nearest leaf; each install is made
 * once across CN_WAIT, counted in prep->done. */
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
/* The flush: splits and merges of the leaves the statement's changes touched. */
cn_status vec_ivf_flush_step(struct txn *txn, const struct cat_index *index, struct store_index_stmt *stmt,
                             const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                             bool *done);
void vec_ivf_stmt_drop(struct store_index_stmt *stmt);

/* The build over existing data: validates every covered vector as vec_build does, then writes the tree and the lists
 * as base trees published with the creating transaction. */
struct exec_ctx;
cn_status vec_ivf_build_open(struct vec_build *build, struct exec_ctx *exec, const struct cat_index *index);
cn_status vec_ivf_build_step(struct vec_build *build, struct sch_wait_desc *wait, bool *done);
void vec_ivf_build_close(struct vec_build *build);

/* A search's candidates: a best-first walk of the centroid tree reads lists until nprobe lists held entries and k
 * entries were seen, or the tree ends; then the best max(4k, 200) by their codes' estimate come out, best first. */
struct vec_probe {
    void *work;
};
cn_status vec_probe_open(struct vec_probe *probe, struct txn *txn, struct run_ctx *run, const struct cat_index *index,
                         const struct vec_query *query, uint64_t k, uint64_t nprobe);
/* One bounded part of the walk; *done once the candidates are complete. */
cn_status vec_probe_step(struct vec_probe *probe, bool *done);
/* CN_EOF after the last candidate. */
cn_status vec_probe_next(struct vec_probe *probe, struct store_owner *owner);
/* Lists that held entries, and entries seen, for EXPLAIN and tests. */
void vec_probe_counts(const struct vec_probe *probe, uint64_t *lists, uint64_t *entries);
/* Whether the walk read every list and saw more entries than it reranks: only the exact scan then gives the top k. */
bool vec_probe_cut(const struct vec_probe *probe);
void vec_probe_close(struct vec_probe *probe);

/* vector.search_exact and vector.search_approx. */
struct exec_funcs;
cn_status vec_search_register(struct exec_funcs *funcs);
/* db.indexes. */
cn_status vec_indexes_register(struct exec_funcs *funcs);

#endif
