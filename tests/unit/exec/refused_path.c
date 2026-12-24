#include "refused.h"

#define exec_out_defs(...) (exec_refused(REFUSE_PATH) ? CN_ERR_NO_FRAME : exec_out_defs(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <exec_path.c>
