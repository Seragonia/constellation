#ifndef CN_STORE_REBUILD_H
#define CN_STORE_REBUILD_H

#include "store.h"
#include "bt_walk.h"

bt_bounds_fn store_bounds;

extern void (*store_rebuild_test_leaf)(void);

/* Terminal node scan. item is one-based for general assignments, zero for
 * arithmetic on the target column or DETACH. CN_EOF keeps the edit path. */
cn_status store_rebuild(struct txn *txn, struct sch_wait_desc *wait, uint64_t graph, uint64_t prop,
                        const uint8_t *bits, uint32_t limit, uint32_t count, store_update_fn *apply, void *arg,
                        uint32_t item);

#endif
