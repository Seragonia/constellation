/* Closes any handle by its kind, used by the bindings' generic close paths. */
#ifndef CN_HANDLE_H
#define CN_HANDLE_H

#include "constellation.h"

static inline cn_status cn_handle_close(uint32_t kind, uint64_t v)
{
    switch (kind) {
    case CN_KIND_DB: return cn_close((cn_db){v});
    case CN_KIND_CONN: return cn_disconnect((cn_conn){v});
    case CN_KIND_STMT: return cn_stmt_close((cn_stmt){v});
    case CN_KIND_RESULT: return cn_result_close((cn_result){v});
    case CN_KIND_BATCH: return cn_batch_release((cn_batch){v});
    case CN_KIND_LOB: return cn_lob_close((cn_lob){v});
    case CN_KIND_VALUE_READER: return cn_value_reader_close((cn_value_reader){v});
    case CN_KIND_VALUE_WRITER: return cn_value_writer_close((cn_value_writer){v});
    default: return CN_ERR_ARGUMENT;
    }
}

#endif
