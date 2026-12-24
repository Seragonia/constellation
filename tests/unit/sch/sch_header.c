/* sch.h: the fields of the latch word do not overlap and cover all 32 bits, and the host structures keep their
 * sizes. */
#include "cn_test.h"
#include "sch.h"

static_assert((SCH_LATCH_EXCLUSIVE | SCH_LATCH_WAITERS | SCH_LATCH_WRITER_WAITS | SCH_LATCH_SHARED_MASK) == UINT32_MAX);
static_assert((SCH_LATCH_EXCLUSIVE & SCH_LATCH_WAITERS) == 0 && (SCH_LATCH_EXCLUSIVE & SCH_LATCH_WRITER_WAITS) == 0 &&
              (SCH_LATCH_EXCLUSIVE & SCH_LATCH_SHARED_MASK) == 0 && (SCH_LATCH_WAITERS & SCH_LATCH_WRITER_WAITS) == 0 &&
              (SCH_LATCH_WAITERS & SCH_LATCH_SHARED_MASK) == 0 &&
              (SCH_LATCH_WRITER_WAITS & SCH_LATCH_SHARED_MASK) == 0);

// The documented sizes of the structures that the host allocates.
static_assert(sizeof(struct sch_request) == 56 && sizeof(struct sch_gate) == 12);

CN_TEST(u_sch_header)
{
    CN_CHECK(SCH_LATCH_SHARED_MASK == 0x1FFFFFFFu);
    CN_CHECK(SCH_TICKETS_MIN <= SCH_TICKETS_DEFAULT && SCH_TICKETS_DEFAULT <= SCH_TICKETS_MAX);
}
