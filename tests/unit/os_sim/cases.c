/* The shared conformance table against os_sim, with a fresh machine for each row. */
#include "sim_test.h"

#include "os_cases.h"

static bool os_case_simulated(void)
{
    return true;
}

static void os_case_parent(uint32_t row, char parent[OS_CASE_PATH])
{
    os_sim_reset(row + 1);
    // A disk far smaller than the largest file, like that of the real test machine.
    os_sim_disk_limit((uint64_t)1 << 40);
    snprintf(parent, OS_CASE_PATH, "C:\\");
}

/* Arms fault on the next call of its class. */
static void os_case_next(uint32_t call_class, enum os_sim_fault fault, cn_status status)
{
    os_sim_fail_nth(call_class, os_sim_calls(call_class) + 1, fault, status, false);
}

static void os_case_arm(enum os_case_fault fault)
{
    switch (fault) {
    case OS_CASE_DIR_FLUSH: os_case_next(OS_SIM_CALL_SYNC, OS_SIM_FAIL, CN_ERR_IO); break;
    case OS_CASE_DIR_FLUSH_DROP: os_case_next(OS_SIM_CALL_SYNC, OS_SIM_SYNC_DROP, CN_ERR_IO); break;
    case OS_CASE_DIR_FLUSH_PARTIAL: os_case_next(OS_SIM_CALL_SYNC, OS_SIM_SYNC_PARTIAL, CN_ERR_IO); break;
    case OS_CASE_SYNC_LIE: os_case_next(OS_SIM_CALL_SYNC, OS_SIM_SYNC_LIE, CN_OK); break;
    case OS_CASE_PORT_ADD: os_case_next(OS_SIM_CALL_PORT, OS_SIM_FAIL, CN_ERR_IO); break;
    case OS_CASE_SNAPSHOT: os_case_next(OS_SIM_CALL_INFO, OS_SIM_FAIL, CN_ERR_IO); break;
    case OS_CASE_CAP_REFUSED: os_case_next(OS_SIM_CALL_INFO, OS_SIM_FAIL, CN_ERR_UNSUPPORTED); break;
    case OS_CASE_PROBE_REPLACE: os_case_next(OS_SIM_CALL_PROBE, OS_SIM_REPLACE, CN_OK); break;
    case OS_CASE_OPEN_REPLACE: os_case_next(OS_SIM_CALL_OPEN, OS_SIM_REPLACE, CN_OK); break;
    }
}

static void os_case_disarm(void) {}

static void os_case_crash(void)
{
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
}

static bool os_case_link(const char *path, const char *target, bool directory)
{
    (void)directory; // os_sim_link takes the kind of the target
    return os_sim_link(path, target) == CN_OK;
}

CN_TEST(u_os_sim_conformance)
{
    os_case_run_all(failed);
}
