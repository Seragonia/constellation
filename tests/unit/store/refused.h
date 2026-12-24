#ifndef CN_STORE_REFUSED_H
#define CN_STORE_REFUSED_H

#include "store.h"

/* The calls to a tree's cursor made by the iterator below, and the one that answers CN_ERR_NO_FRAME after it was made;
 * 0 for none. */
extern struct refusal {
    uint32_t calls, at;
} refusal;

/* The iterator of store.h, over cursors that are refused. */
cn_status refused_iter_open(struct store_iter *iter, struct txn *txn, const struct run_ctx *ctx, uint16_t keyspace,
                            uint64_t graph, uint64_t index, cn_slice low, cn_slice high, const struct bt_pred *pred);
cn_status refused_iter_range(struct store_iter *iter, cn_slice low, cn_slice high);
cn_status refused_iter_next_rows(struct store_iter *iter, const struct store_rows **out);
cn_status refused_iter_next_column(struct store_iter *iter, struct fmt_block *out, struct fmt_numbers *numbers);

#endif
