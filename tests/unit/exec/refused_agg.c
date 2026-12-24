#include "refused.h"

#define plan_list_get(...)   (exec_refused(REFUSE_AGG) ? CN_ERR_NO_FRAME : plan_list_get(__VA_ARGS__))
#define pc_array_get(...)    (exec_refused(REFUSE_AGG) ? CN_ERR_NO_FRAME : pc_array_get(__VA_ARGS__))
#define pc_array_set(...)    (exec_refused(REFUSE_AGG) ? CN_ERR_NO_FRAME : pc_array_set(__VA_ARGS__))
#define tmp_stream_read(...) (exec_refused(REFUSE_AGG) ? CN_ERR_NO_FRAME : tmp_stream_read(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <exec_agg.c>
