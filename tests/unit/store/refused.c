#include "refused.h"

#include <string.h>

#include "mem.h"
#include "sch.h"
#include "store_internal.h"

struct refusal refusal;

/* A cursor that was refused is off its place. */
static cn_status refused(cn_status status)
{
    return ++refusal.calls == refusal.at ? CN_ERR_NO_FRAME : status;
}

// The sources define these: here under other names, beside the library's.
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#define store_fixed_bytes      refused_fixed_bytes
#define store_open             refused_open
#define store_close            refused_close
#define store_base_lookup      refused_base_lookup
#define store_iter_open        refused_iter_open
#define store_iter_node_end    refused_iter_node_end
#define store_iter_range       refused_iter_range
#define store_iter_next_rows   refused_iter_next_rows
#define store_iter_next_column refused_iter_next_column
#define store_iter_block_rows  refused_iter_block_rows
#define store_iter_base_leaf   refused_iter_base_leaf
#define store_iter_retire      refused_iter_retire
#define store_iter_close       refused_iter_close
#define store_first_row        refused_first_row
#define store_update_existing  refused_update_existing
#define store_incidents(...)   refused_incidents(__VA_ARGS__)
#define store_row_lob          refused_row_lob
#define store_point_read       refused_point_read
#define store_stat_read        refused_stat_read
#define store_stat_estimate    refused_stat_estimate
#define store_cat_value        refused_cat_value
#define store_constraints_open refused_constraints_open
#define store_constraints_next refused_constraints_next
#define store_catalog_read     refused_catalog_read
#define store_catalog_get      refused_catalog_get
#define store_tree_shape       refused_tree_shape
#define store_merge_open       refused_merge_open
#define store_merge_range      refused_merge_range
#define store_merge_next       refused_merge_next
#define store_merge_block_rest refused_merge_block_rest
#define store_merge_block_skip refused_merge_block_skip
#define store_merge_close      refused_merge_close

// Called above its definition.
void store_iter_close(struct store_iter *iter);

#define bt_next(...)       refused(bt_next(__VA_ARGS__))
#define bt_seek(...)       refused(bt_seek(__VA_ARGS__))
#define bt_seek_from(...)  refused(bt_seek_from(__VA_ARGS__))
#define bt_block_copy(...) refused(bt_block_copy(__VA_ARGS__))

// NOLINTBEGIN(bugprone-suspicious-include)
#include <store_merge.c>

#include <store.c>
// NOLINTEND(bugprone-suspicious-include)
