/* The shared conformance table against the real layer. */
#include "os_test.h"

#include "os_cases.h"

static char os_case_scratch[OS_TEST_PATH];

static bool os_case_simulated(void)
{
    return false;
}

static void os_case_parent(uint32_t row, char parent[OS_CASE_PATH])
{
    (void)row;
    snprintf(parent, OS_CASE_PATH, "%s", os_case_scratch);
}

static void os_case_arm(enum os_case_fault fault)
{
    switch (fault) {
    case OS_CASE_DIR_FLUSH: os_test_fault(OS_FAULT_DIR_FLUSH); break;
    case OS_CASE_PORT_ADD: os_test_fault(OS_FAULT_PORT_ADD); break;
    case OS_CASE_SNAPSHOT: os_test_fault(OS_FAULT_SNAPSHOT); break;
    default: CN_ASSERT(false); // the other faults are for rows marked OS_CASE_SIM_ONLY
    }
}

static void os_case_disarm(void)
{
    atomic_store(&os_state.faults, 0);
}

static void os_case_crash(void)
{
    CN_ASSERT(false); // only rows marked OS_CASE_SIM_ONLY crash
}

static bool os_case_link(const char *path, const char *target, bool directory)
{
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE | (directory ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
    return CreateSymbolicLinkA(path, target, flags) != 0;
}

CN_TEST(u_os_conformance)
{
    os_test_dir("cases", os_case_scratch);
    os_case_run_all(failed);
    os_test_remove(os_case_scratch);
}
