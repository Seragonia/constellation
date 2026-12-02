/* Calls between the scheduler's own sources. */
#ifndef CN_SCH_INTERNAL_H
#define CN_SCH_INTERNAL_H

#include "sch.h"

/* A request's host word: bit 31 once its task is done; bit 0 flips at each handover to the host. */
enum : uint32_t { SCH_REQUEST_DONE = 1u << 31, SCH_REQUEST_HANDOVER = 1 };

/* True while the worker has handed the slab over and the host has not taken it yet. */
bool sch_handoff_pending(const struct sch_handoff *slot);
/* Host, once the request's task ended: closes the slot, so a later sch_handoff_host returns at once, and returns a slab
 * dropped while the host held it. */
void sch_handoff_close(struct sch_handoff *slot);
/* Counts the calling worker's open edits; host threads are not counted. */
void sch_count_edit(struct sch *sch, int32_t delta);

#endif
