/* What the writer and the scan share: the seeds and places of the block checksums. */
#ifndef CN_LOG_INTERNAL_H
#define CN_LOG_INTERNAL_H

#include "log.h"

static inline uint32_t log_db_seed(const struct fmt_root *root)
{
    return base_le32(root->prologue.db_id);
}

static inline uint32_t log_block_seed(uint32_t db_seed, uint64_t epoch)
{
    return db_seed ^ (uint32_t)epoch;
}

static inline uint64_t log_block_offset(uint32_t block)
{
    return FMT_LOG_RUN_OFFSET + (uint64_t)block * FMT_PAGE_SIZE;
}

#endif
