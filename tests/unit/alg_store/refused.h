/* The Algorithm operator built once more for the tests, whose runs end as a refused page ends them. */
#ifndef CN_ALG_REFUSED_H
#define CN_ALG_REFUSED_H

#include "alg.h"

/* The step or the row of a run numbered at is refused. */
struct refusal {
    uint64_t at, calls;
};
extern struct refusal refusal;

cn_status refused_alg_register(struct exec_funcs *funcs);

#endif
