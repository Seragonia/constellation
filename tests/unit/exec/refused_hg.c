#include "refused.h"

#define tmp_stream_read(...) (exec_refused(REFUSE_HG) ? CN_ERR_NO_FRAME : tmp_stream_read(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <exec_hg.c>
