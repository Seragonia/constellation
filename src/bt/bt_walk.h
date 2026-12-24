/* Only for a tree held immutable by a maintenance claim. Pages are copied before the visitor is called. */
#ifndef CN_BT_WALK_H
#define CN_BT_WALK_H

#include "bt.h"

typedef cn_status bt_visit_fn(void *ctx, uint32_t level, struct fmt_inner_cell cell, cn_slice upper);
cn_status bt_walk(const bt_tree *tree, struct sm *map, mem_slab path, bool prefetch, bt_visit_fn *visit, void *ctx);

typedef cn_status bt_visit_key_fn(void *ctx, const struct fmt_leaf_cell *cell);
cn_status bt_walk_keys(const bt_tree *tree, struct sm *map, fmt_pref ref, uint8_t bytes[FMT_PAGE_SIZE],
                       bt_visit_key_fn *visit, void *ctx);

/* Summarizes the longest homogeneous prefix in each slice actually placed on a leaf. */
typedef cn_status bt_bounds_fn(const void *ctx, const struct fmt_value_ref *values, uint32_t *n,
                               struct fmt_summary *out);
cn_status bt_build_packed(struct bt_builder *bld, const struct fmt_block *block, bt_bounds_fn *bounds, const void *ctx,
                          bool filtered);
#endif
