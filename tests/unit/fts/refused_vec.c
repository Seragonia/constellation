#include "refused.h"

#include <stdio.h>
#include <string.h>

#include "mem.h"
#include "vec.h"

// The source defines it: here under another name, beside the library's.
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#define vec_search_register refused_vec_search_register

// These have read or taken a row that the refusal loses; the other calls refused did nothing.
#define fts_owners_next(...)    refused(fts_owners_next(__VA_ARGS__))
#define vec_probe_next(...)     refused(vec_probe_next(__VA_ARGS__))
#define vec_topk_add(...)       refused(vec_topk_add(__VA_ARGS__))
#define vec_topk_next(...)      refused(vec_topk_next(__VA_ARGS__))
#define fts_index_find(...)     (refuse() ? CN_ERR_NO_FRAME : fts_index_find(__VA_ARGS__))
#define fts_owners_open(...)    (refuse() ? CN_ERR_NO_FRAME : fts_owners_open(__VA_ARGS__))
#define store_name_find(...)    (refuse() ? CN_ERR_NO_FRAME : store_name_find(__VA_ARGS__))
#define store_element_prop(...) (refuse() ? CN_ERR_NO_FRAME : store_element_prop(__VA_ARGS__))
#define vec_probe_open(...)     (refuse() ? CN_ERR_NO_FRAME : vec_probe_open(__VA_ARGS__))
#define vec_query_open(...)     (refuse() ? CN_ERR_NO_FRAME : vec_query_open(__VA_ARGS__))
#define vec_topk_open(...)      (refuse() ? CN_ERR_NO_FRAME : vec_topk_open(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <vec_proc.c>
