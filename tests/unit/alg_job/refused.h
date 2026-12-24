#ifndef CN_ALG_JOB_REFUSED_H
#define CN_ALG_JOB_REFUSED_H

#include <stdint.h>

/* The calls of the jobs' tasks, and the one that answers CN_ERR_NO_FRAME; 0 for none. */
extern struct refusal {
    uint32_t calls, at;
} refusal;

#endif
