/* cn_nodialog: starts a program under a no-dialog error mode and reports any window it or a crash reporter shows. */
#define WIN32_LEAN_AND_MEAN
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

enum : uint32_t { MAX_WINDOWS = 64, MAX_PIDS = 1024, TITLE_BYTES = 256 };

struct watch {
    DWORD child_pid;
    DWORD before_pids[MAX_PIDS];
    size_t before_count;
    HWND windows[MAX_WINDOWS];
    DWORD window_pids[MAX_WINDOWS];
    char titles[MAX_WINDOWS][TITLE_BYTES];
    size_t window_count;
};

static char cmd[32768];

static int fail_win(const char *what)
{
    fprintf(stderr, "cn_nodialog: %s failed, error %lu\n", what, GetLastError());
    return 3;
}

static bool append_text(char *out, size_t cap, size_t *len, const char *text)
{
    size_t n = strlen(text);
    if (cap - *len <= n)
        return false;
    memcpy(out + *len, text, n + 1);
    *len += n;
    return true;
}

static bool build_command_line(char *out, size_t cap, int argc, char **argv)
{
    size_t len = 0;
    out[0] = '\0';
    for (int i = 2; i < argc; i++) {
        if (i > 2 && !append_text(out, cap, &len, " "))
            return false;
        if (!append_text(out, cap, &len, "\"") || !append_text(out, cap, &len, argv[i])
            || !append_text(out, cap, &len, "\""))
            return false;
    }
    return true;
}

static bool ends_with_ci(const char *text, const char *tail)
{
    size_t n = strlen(text);
    size_t m = strlen(tail);
    return n >= m && _stricmp(text + (n - m), tail) == 0;
}

static bool is_error_report(DWORD pid)
{
    char path[1024];
    DWORD size = (DWORD)sizeof path;
    bool match = false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr)
        return false;
    if (QueryFullProcessImageNameA(proc, 0, path, &size))
        match = ends_with_ci(path, "\\WerFault.exe") || ends_with_ci(path, "\\WerFaultSecure.exe");
    CloseHandle(proc);
    return match;
}

static bool was_running_before(const struct watch *w, DWORD pid)
{
    for (size_t i = 0; i < w->before_count; i++)
        if (w->before_pids[i] == pid)
            return true;
    return false;
}

static BOOL CALLBACK remember_pid(HWND hwnd, LPARAM lp)
{
    struct watch *w = (struct watch *)lp;
    DWORD pid = 0;
    if (IsWindowVisible(hwnd) && w->before_count < MAX_PIDS) {
        GetWindowThreadProcessId(hwnd, &pid);
        w->before_pids[w->before_count++] = pid;
    }
    return TRUE;
}

static BOOL CALLBACK watch_window(HWND hwnd, LPARAM lp)
{
    struct watch *w = (struct watch *)lp;
    DWORD pid = 0;
    if (!IsWindowVisible(hwnd) || w->window_count == MAX_WINDOWS)
        return TRUE;
    GetWindowThreadProcessId(hwnd, &pid);
    for (size_t i = 0; i < w->window_count; i++)
        if (w->windows[i] == hwnd)
            return TRUE;
    if (pid != w->child_pid && (was_running_before(w, pid) || !is_error_report(pid)))
        return TRUE;
    size_t n = w->window_count++;
    w->windows[n] = hwnd;
    w->window_pids[n] = pid;
    GetWindowTextA(hwnd, w->titles[n], TITLE_BYTES);
    return TRUE;
}

int main(int argc, char **argv)
{
    if (argc < 3 || (strcmp(argv[1], "plain") != 0 && strcmp(argv[1], "closed-pipe") != 0)) {
        fputs("usage: cn_nodialog plain|closed-pipe <program> [args...]\n", stderr);
        return 3;
    }
    bool closed = strcmp(argv[1], "closed-pipe") == 0;

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    if (!build_command_line(cmd, sizeof cmd, argc, argv)) {
        fputs("cn_nodialog: command line too long\n", stderr);
        return 3;
    }

    SECURITY_ATTRIBUTES sa = {
        .nLength = (DWORD)sizeof sa,
        .bInheritHandle = TRUE,
    };
    HANDLE in = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (in == INVALID_HANDLE_VALUE)
        return fail_win("open NUL for input");
    HANDLE err = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (err == INVALID_HANDLE_VALUE)
        return fail_win("open NUL for errors");

    HANDLE out = nullptr;
    HANDLE rd = nullptr;
    if (closed) {
        if (!CreatePipe(&rd, &out, &sa, 0))
            return fail_win("CreatePipe");
        if (!SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0))
            return fail_win("SetHandleInformation");
    } else {
        out = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE)
            return fail_win("open NUL for output");
    }

    STARTUPINFOA si = {
        .cb = (DWORD)sizeof si,
        .dwFlags = STARTF_USESTDHANDLES,
        .hStdInput = in,
        .hStdOutput = out,
        .hStdError = err,
    };
    PROCESS_INFORMATION pi = {};
    static struct watch watch;
    EnumWindows(remember_pid, (LPARAM)&watch);

    if (!CreateProcessA(nullptr, cmd, nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return fail_win("CreateProcessA");

    CloseHandle(in);
    CloseHandle(err);
    CloseHandle(out);
    if (closed)
        CloseHandle(rd);
    CloseHandle(pi.hThread);
    watch.child_pid = pi.dwProcessId;

    for (;;) {
        DWORD status = WaitForSingleObject(pi.hProcess, 5);
        EnumWindows(watch_window, (LPARAM)&watch);
        if (status != WAIT_TIMEOUT)
            break;
    }
    // A crash report window can appear a little after the child has exited.
    for (int i = 0; i < 100; i++) {
        EnumWindows(watch_window, (LPARAM)&watch);
        Sleep(5);
    }

    DWORD code = 0;
    if (!GetExitCodeProcess(pi.hProcess, &code))
        return fail_win("GetExitCodeProcess");
    CloseHandle(pi.hProcess);

    for (size_t i = 0; i < watch.window_count; i++)
        printf("window: pid %lu title %s\n", watch.window_pids[i], watch.titles[i]);
    printf("exit 0x%08lX\n", code);
    return watch.window_count == 0 ? 0 : 2;
}
