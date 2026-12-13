/* cn_pty: runs a program under a Windows pseudo-console (ConPTY) so the Constellation CLI tests can drive it
 * as if typed at a real terminal, with no window ever shown. */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shellapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define CN_PTY_COLS 120
#define CN_PTY_ROWS 30
#define CN_PTY_INPUT_ARG 1
#define CN_PTY_OUTPUT_ARG 2
#define CN_PTY_TIMEOUT_ARG 3
#define CN_PTY_PROGRAM_ARG 4
#define CN_PTY_USAGE_EXIT 2
#define CN_PTY_FAILURE_EXIT 125
#define CN_PTY_TIMEOUT_EXIT 124
#define CN_PTY_PAUSE_BYTE 0x1F /* Ctrl+_, which the CLI's editor does not use, so Ctrl+A to Ctrl+Z can be typed */
#define CN_PTY_PAUSE_MS 500
#define CN_PTY_KEY_GAP_MS 20
#define CN_PTY_MAX_TIMEOUT 0x7fffffffu
#define CN_PTY_CMDLINE_CHARS 32768
#define CN_PTY_CHUNK 4096

static wchar_t cmdline_buf[CN_PTY_CMDLINE_CHARS];
static SIZE_T attr_storage[64];

struct reader_job {
    HANDLE pipe;
    HANDLE file;
    DWORD error; /* first failure of the reader, 0 if none */
};

struct session {
    HANDLE in_file;
    HANDLE out_file;
    HANDLE pty_in;  /* console's read end of the input pipe, closed once the console owns it */
    HANDLE in_pipe; /* our write end: keystrokes into the console */
    HANDLE pty_out; /* console's write end of the output pipe, closed once the console owns it */
    HANDLE out_read;
    HPCON console;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs;
    bool attrs_ready;
    HANDLE process;
    HANDLE reader;
    struct reader_job job;
};

static int fail_last(const char *call)
{
    DWORD err = GetLastError();
    fprintf(stderr, "cn_pty: %s failed (GetLastError %lu)\n", call, (unsigned long)err);
    return CN_PTY_FAILURE_EXIT;
}

static int fail_hr(const char *call, HRESULT hr)
{
    fprintf(stderr, "cn_pty: %s failed (HRESULT 0x%08lx)\n", call, (unsigned long)(DWORD)hr);
    return CN_PTY_FAILURE_EXIT;
}

static int usage(void)
{
    fprintf(stderr, "usage: cn_pty <input-file> <output-file> <timeout-ms> <program> [args...]\n");
    return CN_PTY_USAGE_EXIT;
}

static void close_handle(HANDLE *h)
{
    if (*h != nullptr && *h != INVALID_HANDLE_VALUE) CloseHandle(*h);
    *h = nullptr;
}

static bool put_char(wchar_t *buf, size_t cap, size_t *len, wchar_t ch)
{
    if (*len + 1 >= cap) return false;
    buf[*len] = ch;
    (*len)++;
    return true;
}

static bool put_run(wchar_t *buf, size_t cap, size_t *len, wchar_t ch, size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (!put_char(buf, cap, len, ch)) return false;
    return true;
}

/* MSVC argument quoting: a quoted argument doubles the backslashes before each quote and before its closing quote. */
static bool append_arg(wchar_t *buf, size_t cap, size_t *len, const wchar_t *arg)
{
    bool quote = arg[0] == L'\0' || wcspbrk(arg, L" \t\"") != nullptr;
    if (quote && !put_char(buf, cap, len, L'"')) return false;
    size_t i = 0;
    for (;;) {
        size_t slashes = 0;
        while (arg[i] == L'\\') {
            slashes++;
            i++;
        }
        if (arg[i] == L'\0') {
            if (!put_run(buf, cap, len, L'\\', quote ? slashes * 2 : slashes)) return false;
            break;
        }
        if (arg[i] == L'"') {
            if (!put_run(buf, cap, len, L'\\', slashes * 2 + 1)) return false;
        } else if (!put_run(buf, cap, len, L'\\', slashes)) {
            return false;
        }
        if (!put_char(buf, cap, len, arg[i])) return false;
        i++;
    }
    return !quote || put_char(buf, cap, len, L'"');
}

static bool build_command_line(LPWSTR *argv, int argc)
{
    size_t len = 0;
    for (int i = CN_PTY_PROGRAM_ARG; i < argc; i++) {
        if (i > CN_PTY_PROGRAM_ARG && !put_char(cmdline_buf, CN_PTY_CMDLINE_CHARS, &len, L' ')) return false;
        if (!append_arg(cmdline_buf, CN_PTY_CMDLINE_CHARS, &len, argv[i])) return false;
    }
    cmdline_buf[len] = L'\0';
    return true;
}

static bool parse_timeout(const wchar_t *text, DWORD *out)
{
    if (text[0] == L'\0') return false;
    uint64_t value = 0;
    for (const wchar_t *p = text; *p != L'\0'; p++) {
        if (*p < L'0' || *p > L'9') return false;
        value = value * 10 + (uint64_t)(*p - L'0');
        if (value > CN_PTY_MAX_TIMEOUT) return false;
    }
    *out = (DWORD)value;
    return true;
}

/* Keeps draining after a failure so the console never blocks on a full output pipe. */
static DWORD WINAPI reader_main(LPVOID param)
{
    struct reader_job *job = param;
    static unsigned char buf[CN_PTY_CHUNK];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(job->pipe, buf, (DWORD)sizeof buf, &got, nullptr)) {
            DWORD err = GetLastError();
            if (err != ERROR_BROKEN_PIPE && job->error == 0) job->error = err;
            break;
        }
        DWORD written = 0;
        if (job->error == 0 && got > 0 && !WriteFile(job->file, buf, got, &written, nullptr))
            job->error = GetLastError();
    }
    return 0;
}

static int feed_input(HANDLE file, HANDLE pipe)
{
    static unsigned char chunk[CN_PTY_CHUNK];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(file, chunk, (DWORD)sizeof chunk, &got, nullptr)) return fail_last("ReadFile(input)");
        if (got == 0) return 0;
        for (DWORD i = 0; i < got; i++) {
            if (chunk[i] == CN_PTY_PAUSE_BYTE) {
                Sleep(CN_PTY_PAUSE_MS);
                continue;
            }
            DWORD written = 0;
            if (!WriteFile(pipe, &chunk[i], 1, &written, nullptr)) return fail_last("WriteFile(console input)");
            Sleep(CN_PTY_KEY_GAP_MS);
        }
    }
}

static int finish_console(struct session *s)
{
    if (s->console != nullptr) {
        ClosePseudoConsole(s->console);
        s->console = nullptr;
    }
    if (s->reader != nullptr) {
        WaitForSingleObject(s->reader, INFINITE);
        close_handle(&s->reader);
        if (s->job.error != 0) {
            fprintf(stderr, "cn_pty: copying console output failed (GetLastError %lu)\n",
                    (unsigned long)s->job.error);
            return CN_PTY_FAILURE_EXIT;
        }
    }
    return 0;
}

static int start_child(struct session *s, const wchar_t *input_path, const wchar_t *output_path)
{
    s->in_file = CreateFileW(input_path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (s->in_file == INVALID_HANDLE_VALUE) return fail_last("CreateFileW(input)");
    s->out_file = CreateFileW(output_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (s->out_file == INVALID_HANDLE_VALUE) return fail_last("CreateFileW(output)");

    if (!CreatePipe(&s->pty_in, &s->in_pipe, nullptr, 0)) return fail_last("CreatePipe(input)");
    if (!CreatePipe(&s->out_read, &s->pty_out, nullptr, 0)) return fail_last("CreatePipe(output)");

    COORD size = {(SHORT)CN_PTY_COLS, (SHORT)CN_PTY_ROWS};
    HRESULT hr = CreatePseudoConsole(size, s->pty_in, s->pty_out, 0, &s->console);
    if (FAILED(hr)) return fail_hr("CreatePseudoConsole", hr);
    close_handle(&s->pty_in);
    close_handle(&s->pty_out);

    SIZE_T attr_size = 0;
    (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    if (attr_size == 0 || attr_size > sizeof attr_storage)
        return fail_last("InitializeProcThreadAttributeList(size)");
    s->attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attr_storage;
    if (!InitializeProcThreadAttributeList(s->attrs, 1, 0, &attr_size))
        return fail_last("InitializeProcThreadAttributeList");
    s->attrs_ready = true;
    if (!UpdateProcThreadAttribute(s->attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, s->console, sizeof s->console,
                                   nullptr, nullptr))
        return fail_last("UpdateProcThreadAttribute");

    STARTUPINFOEXW siex;
    PROCESS_INFORMATION pi;
    memset(&siex, 0, sizeof siex);
    siex.StartupInfo.cb = (DWORD)sizeof siex;
    siex.lpAttributeList = s->attrs;
    // Without this the child inherits this program's redirected standard handles instead of the pseudo-console.
    siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    // A parent started with Ctrl+C ignored passes that on; the child must get the Ctrl+C typed into its console.
    (void)SetConsoleCtrlHandler(nullptr, FALSE);
    if (!CreateProcessW(nullptr, cmdline_buf, nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT, nullptr,
                        nullptr, &siex.StartupInfo, &pi))
        return fail_last("CreateProcessW");
    s->process = pi.hProcess;
    CloseHandle(pi.hThread);

    s->job.pipe = s->out_read;
    s->job.file = s->out_file;
    s->reader = CreateThread(nullptr, 0, reader_main, &s->job, 0, nullptr);
    if (s->reader == nullptr) return fail_last("CreateThread");
    return 0;
}

static int drive(struct session *s, DWORD timeout_ms)
{
    int fed = feed_input(s->in_file, s->in_pipe);
    if (fed != 0) return fed;

    DWORD wait = WaitForSingleObject(s->process, timeout_ms);
    if (wait == WAIT_FAILED) return fail_last("WaitForSingleObject");
    int code = CN_PTY_TIMEOUT_EXIT;
    if (wait == WAIT_TIMEOUT) {
        if (!TerminateProcess(s->process, CN_PTY_TIMEOUT_EXIT)) return fail_last("TerminateProcess");
        (void)WaitForSingleObject(s->process, INFINITE);
    } else {
        DWORD exit_code = 0;
        if (!GetExitCodeProcess(s->process, &exit_code)) return fail_last("GetExitCodeProcess");
        code = (int)exit_code;
    }

    int closed = finish_console(s);
    return closed != 0 ? closed : code;
}

static void teardown(struct session *s)
{
    if (s->process != nullptr) {
        (void)TerminateProcess(s->process, CN_PTY_FAILURE_EXIT);
        (void)WaitForSingleObject(s->process, INFINITE);
    }
    (void)finish_console(s);
    if (s->attrs_ready) DeleteProcThreadAttributeList(s->attrs);
    s->attrs_ready = false;
    close_handle(&s->process);
    close_handle(&s->pty_in);
    close_handle(&s->pty_out);
    close_handle(&s->in_pipe);
    close_handle(&s->out_read);
    close_handle(&s->in_file);
    close_handle(&s->out_file);
}

static int run(const wchar_t *input_path, const wchar_t *output_path, DWORD timeout_ms)
{
    struct session s;
    memset(&s, 0, sizeof s);
    int status = start_child(&s, input_path, output_path);
    if (status == 0) status = drive(&s, timeout_ms);
    teardown(&s);
    return status;
}

int main(void)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) return fail_last("CommandLineToArgvW");

    int status;
    DWORD timeout_ms = 0;
    if (argc <= CN_PTY_PROGRAM_ARG || !parse_timeout(argv[CN_PTY_TIMEOUT_ARG], &timeout_ms))
        status = usage();
    else if (!build_command_line(argv, argc))
        status = usage();
    else
        status = run(argv[CN_PTY_INPUT_ARG], argv[CN_PTY_OUTPUT_ARG], timeout_ms);

    LocalFree(argv);
    return status;
}
