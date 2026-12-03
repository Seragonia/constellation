/* The store and transaction calls lang, opt and exec make that exec's store double lacks: one small tree, no
 * constraint; ANALYZE's and the plain writes fail. */
#include "store.h"
#include "txn.h"

const struct txn_env *txn_env(const struct txn *)
{
    return nullptr;
}

cn_status store_tree_shape(struct txn *, uint16_t, uint64_t, uint64_t, struct store_shape *out)
{
    *out = (struct store_shape){.pages = 1, .entries = 16, .height = 1};
    return CN_OK;
}

void store_constraints_open(struct txn *, uint64_t graph, struct store_cat_cursor *cur)
{
    *cur = (struct store_cat_cursor){.graph = graph};
}

cn_status store_constraints_next(struct txn *, struct store_cat_cursor *, struct cat_entry *out)
{
    *out = (struct cat_entry){0};
    return CN_EOF;
}

uint64_t txn_snapshot(const struct txn *)
{
    return 0;
}
