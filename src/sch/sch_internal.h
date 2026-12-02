/* Calls between the scheduler's own sources. */
#ifndef CN_SCH_INTERNAL_H
#define CN_SCH_INTERNAL_H

#include "sch.h"

/* A request's host word: bit 31 once its task is done; bit 0 flips at each handover to the host. */
enum : uint32_t { SCH_REQUEST_DONE = 1u << 31, SCH_REQUEST_HANDOVER = 1 };

/* True while the worker has handed the slab over and the host has not taken it yet. */
bool sch_handoff_pending(const struct sch_handoff *slot);
/* Worker, at the end of the request's task: a slot with the slab back closes, and a waiting host returns. */
void sch_handoff_close(struct sch_handoff *slot);
/* Host, after the task ended: takes back a slab still handed over, or returns one dropped while the host held it. */
void sch_handoff_reclaim(struct sch_handoff *slot);
/* Counts the calling worker's open edits; host threads are not counted. */
void sch_count_edit(struct sch *sch, int32_t delta);

#endif
