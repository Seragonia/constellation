#include <stdio.h>
#include <string.h>
#include <windows.h>

#include "api_test.h"

/* The engine's process mark, made the way another copy of the library would make it. */
static HANDLE api_test_foreign_mark(void)
{
    wchar_t name[64];
    swprintf(name, sizeof name / sizeof name[0], L"Local\\constellation-runtime-%lu", GetCurrentProcessId());
    return CreateMutexW(nullptr, false, name);
}

/* Runs this binary on u_api_two_copies alone in child mode; its exit code. */
static DWORD api_test_child(void)
{
    char exe[MAX_PATH], line[MAX_PATH + 32];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    snprintf(line, sizeof line, "\"%s\" u_api_two_copies", exe);
    SetEnvironmentVariableA("CN_API_CHILD", "1");
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); // a trapping child opens no dialog
    STARTUPINFOA startup = {.cb = sizeof startup};
    PROCESS_INFORMATION child = {0};
    DWORD code = UINT32_MAX;
    if (CreateProcessA(exe, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) {
        WaitForSingleObject(child.hProcess, INFINITE);
        GetExitCodeProcess(child.hProcess, &code);
        CloseHandle(child.hProcess);
        CloseHandle(child.hThread);
    }
    SetEnvironmentVariableA("CN_API_CHILD", nullptr);
    return code;
}

/* The other copy's mark is held until its process ends, so the second copy runs in a child whose mark dies with it. */
CN_TEST(u_api_two_copies)
{
    char mode[4] = "";
    GetEnvironmentVariableA("CN_API_CHILD", mode, sizeof mode);
    if (strcmp(mode, "1") != 0) {
        CN_CHECK(api_test_child() == 0);
        return;
    }
    HANDLE mark = api_test_foreign_mark();
    CN_CHECK(mark != nullptr && GetLastError() != ERROR_ALREADY_EXISTS);
    cn_error error;
    cn_open_options options = api_test_options();
    cn_db database = {0};
    CN_CHECK(cn_open(nullptr, 0, &options, &database, &error) == CN_ERR_RUNTIME_MISMATCH);
    CN_CHECK(strcmp(cn_error_message(&error), "another copy of the engine runs in this process") == 0);
    CN_CHECK(database.v == 0 && api_test_runtime() == nullptr && api_double.engines_open == 0);
    // Nothing of the refused start stays behind: the next open is refused the same way.
    CN_CHECK(cn_open(nullptr, 0, &options, &database, nullptr) == CN_ERR_RUNTIME_MISMATCH);
    CN_CHECK(api_test_runtime() == nullptr);
    CloseHandle(mark);
}

/* The end of the runtime gives the mark back: a copy loaded after this one's last close opens like a first copy. */
CN_TEST(u_api_mark_released)
{
    cn_open_options options = api_test_options();
    cn_db database = {0};
    CN_CHECK(cn_open(nullptr, 0, &options, &database, nullptr) == CN_OK);
    HANDLE held = api_test_foreign_mark();
    CN_CHECK(held != nullptr && GetLastError() == ERROR_ALREADY_EXISTS);
    CloseHandle(held);
    CN_CHECK(cn_close(database) == CN_OK && api_test_runtime() == nullptr);
    HANDLE gone = api_test_foreign_mark();
    CN_CHECK(gone != nullptr && GetLastError() != ERROR_ALREADY_EXISTS);
    CloseHandle(gone);
}
