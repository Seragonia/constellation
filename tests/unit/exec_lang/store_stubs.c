/* The store and transaction calls lang, opt and exec make that exec's store double lacks: no constraint; ANALYZE's and
 * the plain writes fail. */
#include "store.h"
#include "txn.h"

const struct txn_env *txn_env(const struct txn *)
{
    return nullptr;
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
