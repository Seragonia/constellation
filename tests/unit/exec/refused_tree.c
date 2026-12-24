#include "refused.h"

#define exec_object_get(...) (exec_refused(REFUSE_TREE) ? CN_ERR_NO_FRAME : exec_object_get(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <exec_tree.c>
