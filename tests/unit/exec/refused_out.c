#include "refused.h"

#define lob_read(...)           (exec_refused(REFUSE_OUT) ? CN_ERR_NO_FRAME : lob_read(__VA_ARGS__))
#define val_builder_init(...)   (exec_refused(REFUSE_OUT) ? CN_ERR_NO_FRAME : val_builder_init(__VA_ARGS__))
#define val_builder_append(...) (exec_refused(REFUSE_OUT) ? CN_ERR_NO_FRAME : val_builder_append(__VA_ARGS__))
#define val_builder_finish_items(...)                                                                                  \
    (exec_refused(REFUSE_OUT) ? CN_ERR_NO_FRAME : val_builder_finish_items(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <exec_fn_util.c>
