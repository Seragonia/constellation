#include "val_internal.h"

#include "tmp.h"

uint32_t val_test_refuse; /* the calls until the one refused a page, 0 for none */

#define VAL_REFUSED    (val_test_refuse != 0 && --val_test_refuse == 0)
#define buf_fix(...)   (VAL_REFUSED ? CN_ERR_NO_FRAME : buf_fix(__VA_ARGS__))
#define lob_write(...) (VAL_REFUSED ? CN_ERR_NO_FRAME : lob_write(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <val_io.c>
