#include "refused.h"

struct exec_refusal exec_refusal;

#define tmp_stream_read(...) (exec_refused(REFUSE_SPOOL) ? CN_ERR_NO_FRAME : tmp_stream_read(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <exec_spool.c>
