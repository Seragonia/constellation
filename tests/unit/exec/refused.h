#ifndef CN_EXEC_REFUSED_H
#define CN_EXEC_REFUSED_H

#include "exec_internal.h"
#include "tmp.h"

enum exec_refusing : uint8_t { REFUSE_NONE, REFUSE_AGG, REFUSE_HG, REFUSE_OUT, REFUSE_PATH, REFUSE_SPOOL, REFUSE_TREE };

/* The calls that can be refused a page made by one source built for the tests: the at-th answers CN_ERR_NO_FRAME in
 * place of being made. */
extern struct exec_refusal {
    uint32_t calls, at;
    enum exec_refusing source;
} exec_refusal;

static inline bool exec_refused(enum exec_refusing source)
{
    return source == exec_refusal.source && ++exec_refusal.calls == exec_refusal.at;
}

/* Before each run: whether the last one reached its refusal. Then the next one's, further apart from the every-th on.
 */
static inline bool exec_refuse_next(enum exec_refusing source, uint32_t *at, uint32_t every)
{
    if (*at != 0 && exec_refusal.calls < *at) {
        exec_refusal = (struct exec_refusal){0};
        return false;
    }
    *at += 1 + *at / every;
    exec_refusal = (struct exec_refusal){.at = *at, .source = source};
    return true;
}

#endif
