/* Layer 14: vector values: validation, exact distance keys and the exact search. Pure where marked; engine workers
 * otherwise. */
#ifndef CN_VEC_H
#define CN_VEC_H

#include "base.h"
#include "val.h"

struct exec_ctx;
struct exec_funcs;
struct cat_index;
struct sch_wait_desc;

enum : uint32_t {
    VEC_LIMBS = 72,             /* every exact product of two binary64 values, with 2^64 additions of room */
    VEC_KEY_ENCODED_MAX = 2144, /* the cosine quotient is the longest */
    VEC_ENTRY_BYTES = 16,       /* rounded distance key 8, owner 8 */
    VEC_SPEC_BYTES = 16,
    VEC_BUILD_BYTES = 2048,
};

enum vec_metric : uint8_t { VEC_L2SQ = 1, VEC_COSINE, VEC_NEG_IP, VEC_L1 };
enum vec_elem : uint8_t { VEC_F16 = 1, VEC_F32, VEC_F64, VEC_I8 };

struct vec_key {
    int64_t acc[VEC_LIMBS];  /* the exact distance, or the exact dot product for cosine */
    int64_t norm[VEC_LIMBS]; /* cosine: the row's exact squared norm; zero otherwise */
    uint8_t metric;
    uint8_t pad[7];
};
static_assert(sizeof(struct vec_key) == 1160);

/* The query vector and, for cosine, its exact squared norm, computed once. */
struct vec_query {
    val_ref vector;
    int64_t norm[VEC_LIMBS];
    uint32_t dims;
    uint8_t metric;
    uint8_t elem;
    uint8_t pad[2];
};

/* A vector index's catalog bytes: element type, dimension, metric, and VEC_SPEC_APPROX for the approximate index,
 * which ranks by squared L2 only. */
enum : uint8_t { VEC_SPEC_APPROX = 1 };
struct vec_spec {
    uint32_t dims;
    uint8_t elem;
    uint8_t metric;
    uint8_t flags;
    uint8_t pad;
};
cn_status vec_spec_encode(const struct vec_spec *spec, uint8_t out[VEC_SPEC_BYTES]);
cn_status vec_spec_decode(cn_slice bytes, struct vec_spec *out);

/* CN_ERR_ARGUMENT for another dimension, a NaN or an infinity, or a zero vector under cosine; CN_ERR_TYPE for a value
 * that is not a vector. A large vector is read in pieces through run's pool; run may be null for inline values. */
cn_status vec_check(const val_ref *value, uint32_t dims, uint8_t metric, const struct run_ctx *run);
cn_status vec_query_open(struct vec_query *query, const val_ref *value, uint8_t metric, const struct run_ctx *run);
/* Exact; chunked, so a row larger than the grant works. Assumes vec_check passed for row. */
cn_status vec_key_compute(const struct vec_query *query, const val_ref *row, const struct run_ctx *run,
                          struct vec_key *out);
/* Negative when left is closer. Pure. */
int vec_key_compare(const struct vec_key *left, const struct vec_key *right);
/* memcmp order equals vec_key_compare's; no encoding is a proper prefix of another. Returns the length. Pure. */
uint32_t vec_key_encode(const struct vec_key *key, uint8_t out[VEC_KEY_ENCODED_MAX]);
/* The distance returned to the caller, rounded once to nearest; +inf beyond DBL_MAX. Monotone in the exact order. */
double vec_key_round(const struct vec_query *query, const struct vec_key *key);
/* Big-endian, sign bit flipped for a non-negative value, all bits for a negative one; then the owner big-endian. */
void vec_entry_encode(double distance, uint64_t owner, uint8_t out[VEC_ENTRY_BYTES]);
void vec_entry_decode(const uint8_t src[VEC_ENTRY_BYTES], double *distance, uint64_t *owner);

/* Exact top limit: rows in distance order, then owner; every row tied with the last is kept. Each row carries
 * payload_len bytes (at most FTS_TOPK_ENTRY_MAX - VEC_ENTRY_BYTES). fetch reads an owner's vector again when its
 * rounded distance ties; the row stays valid until the next fetch. One slab and fts_topk's heap and sorter; a tie group
 * adds a 6-slab sorter while fts_topk's is parked. */
typedef cn_status (*vec_fetch_fn)(void *fetch_ctx, uint64_t owner, const uint8_t *payload, val_ref *row);
struct vec_topk {
    void *work;
};
cn_status vec_topk_open(struct vec_topk *topk, struct run_ctx *run, const struct vec_query *query, uint64_t limit,
                        uint32_t payload_len, vec_fetch_fn fetch, void *fetch_ctx);
/* Assumes vec_check passed for row. */
cn_status vec_topk_add(struct vec_topk *topk, uint64_t owner, const val_ref *row, const uint8_t *payload);
/* The first call ends the input; CN_EOF after the last row; *payload is valid until the next call. */
cn_status vec_topk_next(struct vec_topk *topk, uint64_t *owner, double *distance, const uint8_t **payload);
/* Safe after a failed open. */
void vec_topk_close(struct vec_topk *topk);

/* Creating a vector index: a validating scan after the index gate, which fails naming the first bad owner; an
 * approximate index's build also writes its trees. */
struct vec_build {
    alignas(8) uint8_t state[VEC_BUILD_BYTES];
};
cn_status vec_build_open(struct vec_build *build, struct exec_ctx *exec, const struct cat_index *index);
cn_status vec_build_step(struct vec_build *build, struct sch_wait_desc *wait, bool *done);
void vec_build_close(struct vec_build *build);

/* Registers the vector.* procedures in funcs (search_approx probes an approximate index, else scans exactly), and the
 * store_index_ops table once per process; before the workers start. */
cn_status vec_register(struct exec_funcs *funcs);

#endif
