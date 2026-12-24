/* Calls between the scheduler's own sources. */
#ifndef CN_SCH_INTERNAL_H
#define CN_SCH_INTERNAL_H

#include "sch.h"

/* A request's host word: bit 31 once its task is done; bit 0 flips at each handover to the host. */
enum : uint32_t { SCH_REQUEST_DONE = 1u << 31, SCH_REQUEST_HANDOVER = 1 };

/* True while the worker has handed the slab over and the host has not taken it yet. */
bool sch_handoff_pending(const struct sch_handoff *slot);
/* Host thread inside sch_request_run, whose cancel flag a provider error sets: runs provider on the handed-over slab
 * and wakes the task. CN_ERR_CANCELLED once the slot is closed. */
[[nodiscard]] cn_status sch_handoff_host(struct sch *sch, struct sch_handoff *slot, sch_handoff_fn *provider,
                                         void *ctx);
/* Host, once the task of the request has ended: closes the slot, so a later sch_handoff_host returns at once. */
void sch_handoff_close(struct sch_handoff *slot);
/* Test hook, reassigned only by unit tests: the cost in nanoseconds that a turn charges to the pass of its owner. */
extern uint64_t (*sch_turn_cost)(uint64_t turn_ns, uint32_t io_requests);
/* Counts the open edits of the calling worker; host threads are not counted. */
void sch_count_edit(struct sch *sch, int32_t delta);

#endif
