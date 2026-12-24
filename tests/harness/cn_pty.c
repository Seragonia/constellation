/* cn_pty: runs a program under a pseudo-terminal (ConPTY on Windows, a POSIX pty elsewhere) so the Constellation CLI
 * tests can drive it as if typed at a real terminal, with no window ever shown. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CN_PTY_COLS         120
#define CN_PTY_ROWS         30
#define CN_PTY_INPUT_ARG    1
#define CN_PTY_OUTPUT_ARG   2
#define CN_PTY_TIMEOUT_ARG  3
#define CN_PTY_PROGRAM_ARG  4
#define CN_PTY_USAGE_EXIT   2
#define CN_PTY_FAILURE_EXIT 125
#define CN_PTY_TIMEOUT_EXIT 124
/* 0x1E (Ctrl+^, which the CLI's editor does not use, so Ctrl+A to Ctrl+Z can be typed) TEXT 0x1E: the next keys are
 * typed once the program wrote TEXT after the previous match. */
#define CN_PTY_WAIT_BYTE     0x1E
#define CN_PTY_WAIT_MAX      256
#define CN_PTY_KEY_GAP_MS    20
#define CN_PTY_MAX_TIMEOUT   0x7fffffffu
#define CN_PTY_CMDLINE_CHARS 32768
#define CN_PTY_CHUNK         4096

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>

#include <shellapi.h>
#include <wchar.h>

static wchar_t cmdline_buf[CN_PTY_CMDLINE_CHARS];
static SIZE_T attr_storage[64];

/* The reader keeps everything the program wrote, so the feeder can wait for a text. */
struct reader_job {
    HANDLE pipe;
    HANDLE file;
    DWORD error; /* first failure of the reader, 0 if none */
    SRWLOCK lock;
    CONDITION_VARIABLE grew;
    unsigned char *seen;
    size_t seen_len, seen_cap;
    bool ended;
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

/* Keeps draining after a failure, so the console never blocks on a full output pipe. */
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
        AcquireSRWLockExclusive(&job->lock);
        if (job->seen_len + got > job->seen_cap) {
            size_t cap = job->seen_cap == 0 ? CN_PTY_CHUNK : job->seen_cap;
            while (cap < job->seen_len + got) cap *= 2;
            unsigned char *grown = realloc(job->seen, cap);
            if (grown == nullptr && job->error == 0) job->error = ERROR_NOT_ENOUGH_MEMORY;
            if (grown != nullptr) {
                job->seen = grown;
                job->seen_cap = cap;
            }
        }
        if (job->seen_len + got <= job->seen_cap) {
            memcpy(job->seen + job->seen_len, buf, got);
            job->seen_len += got;
        }
        ReleaseSRWLockExclusive(&job->lock);
        WakeAllConditionVariable(&job->grew);
    }
    AcquireSRWLockExclusive(&job->lock);
    job->ended = true;
    ReleaseSRWLockExclusive(&job->lock);
    WakeAllConditionVariable(&job->grew);
    return 0;
}

/* Waits until the program wrote want after *from, then moves *from past it; false if its output ended first or the
 * time ran out. */
static bool wait_for_text(struct reader_job *job, const unsigned char *want, size_t want_len, size_t *from,
                          ULONGLONG deadline)
{
    bool found = false;
    AcquireSRWLockExclusive(&job->lock);
    for (;;) {
        for (size_t at = *from; !found && at + want_len <= job->seen_len; at++) {
            if (memcmp(job->seen + at, want, want_len) == 0) {
                *from = at + want_len;
                found = true;
            }
        }
        ULONGLONG now = GetTickCount64();
        if (found || job->ended || now >= deadline) break;
        (void)SleepConditionVariableSRW(&job->grew, &job->lock, (DWORD)(deadline - now), 0);
    }
    ReleaseSRWLockExclusive(&job->lock);
    return found;
}

static int feed_input(HANDLE file, HANDLE pipe, struct reader_job *job, DWORD timeout_ms)
{
    static unsigned char chunk[CN_PTY_CHUNK];
    unsigned char want[CN_PTY_WAIT_MAX];
    size_t want_len = 0, from = 0;
    bool in_wait = false;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(file, chunk, (DWORD)sizeof chunk, &got, nullptr)) return fail_last("ReadFile(input)");
        if (got == 0) return 0;
        for (DWORD i = 0; i < got; i++) {
            if (chunk[i] == CN_PTY_WAIT_BYTE) {
                if (in_wait && !wait_for_text(job, want, want_len, &from, deadline)) {
                    fprintf(stderr, "cn_pty: the program never wrote \"%.*s\"\n", (int)want_len, (const char *)want);
                    return CN_PTY_FAILURE_EXIT;
                }
                in_wait = !in_wait;
                want_len = 0;
                continue;
            }
            if (in_wait) {
                if (want_len == CN_PTY_WAIT_MAX) return usage();
                want[want_len++] = chunk[i];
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
            fprintf(stderr, "cn_pty: copying console output failed (GetLastError %lu)\n", (unsigned long)s->job.error);
            return CN_PTY_FAILURE_EXIT;
        }
    }
    return 0;
}

static int start_child(struct session *s, const wchar_t *input_path, const wchar_t *output_path)
{
    s->in_file =
        CreateFileW(input_path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (s->in_file == INVALID_HANDLE_VALUE) return fail_last("CreateFileW(input)");
    s->out_file = CreateFileW(output_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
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
    if (attr_size == 0 || attr_size > sizeof attr_storage) return fail_last("InitializeProcThreadAttributeList(size)");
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
    // Without this, the child inherits this program's redirected standard handles instead of the pseudo-console.
    siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    // A parent that was started with Ctrl+C ignored passes that on, but the child must get the Ctrl+C typed into its
    // console.
    (void)SetConsoleCtrlHandler(nullptr, FALSE);
    if (!CreateProcessW(nullptr, cmdline_buf, nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                        &siex.StartupInfo, &pi))
        return fail_last("CreateProcessW");
    s->process = pi.hProcess;
    CloseHandle(pi.hThread);

    s->job.pipe = s->out_read;
    s->job.file = s->out_file;
    InitializeSRWLock(&s->job.lock);
    InitializeConditionVariable(&s->job.grew);
    s->reader = CreateThread(nullptr, 0, reader_main, &s->job, 0, nullptr);
    if (s->reader == nullptr) return fail_last("CreateThread");
    return 0;
}

static int drive(struct session *s, DWORD timeout_ms)
{
    int fed = feed_input(s->in_file, s->in_pipe, &s->job, timeout_ms);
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
    free(s->job.seen);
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
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int fail_errno(const char *call)
{
    fprintf(stderr, "cn_pty: %s failed (errno %d)\n", call, errno);
    return CN_PTY_FAILURE_EXIT;
}

static int usage(void)
{
    fprintf(stderr, "usage: cn_pty <input-file> <output-file> <timeout-ms> <program> [args...]\n");
    return CN_PTY_USAGE_EXIT;
}

static bool parse_timeout(const char *text, uint32_t *out)
{
    if (text[0] == '\0') return false;
    uint64_t value = 0;
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') return false;
        value = value * 10 + (uint64_t)(*p - '0');
        if (value > CN_PTY_MAX_TIMEOUT) return false;
    }
    *out = (uint32_t)value;
    return true;
}

static uint64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

/* The terminal's side the program does not see. Everything the program wrote is kept, so a key can wait for a text. */
struct terminal {
    int master;
    FILE *out;
    unsigned char *seen;
    size_t seen_len, seen_cap, from; /* the next text is looked for after from */
    bool live;                       /* false once no process holds the terminal */
    bool failed;                     /* the copy to out failed */
};

static void sleep_ms(uint64_t ms)
{
    struct timespec t = {.tv_sec = (time_t)(ms / 1000), .tv_nsec = (long)(ms % 1000) * 1000000};
    nanosleep(&t, nullptr);
}

/* Copies one piece of the program's output, waiting up to ms for it; false when none came. select, because poll takes
 * no terminal on macOS. */
static bool copy_output(struct terminal *t, uint64_t ms)
{
    static unsigned char buf[CN_PTY_CHUNK];
    if (!t->live) {
        sleep_ms(ms);
        return false;
    }
    fd_set ready;
    FD_ZERO(&ready);
    FD_SET(t->master, &ready);
    struct timeval wait = {.tv_sec = (time_t)(ms / 1000), .tv_usec = (suseconds_t)(ms % 1000 * 1000)};
    int n = select(t->master + 1, &ready, nullptr, nullptr, &wait);
    if (n == 0 || (n < 0 && errno == EINTR)) return false;
    ssize_t got = n < 0 ? -1 : read(t->master, buf, sizeof buf);
    if (got < 0 && errno == EINTR) return false;
    if (got <= 0) { // EIO or the end once the last process closed its side
        t->live = false;
        return false;
    }
    size_t len = (size_t)got;
    if (fwrite(buf, 1, len, t->out) != len) t->failed = true;
    if (t->seen_len + len > t->seen_cap) {
        size_t cap = (t->seen_len + len) * 2;
        unsigned char *grown = realloc(t->seen, cap);
        if (grown == nullptr) {
            t->failed = true;
            return true;
        }
        t->seen = grown;
        t->seen_cap = cap;
    }
    memcpy(t->seen + t->seen_len, buf, len);
    t->seen_len += len;
    return true;
}

/* Waits until the program wrote want after from, then moves from past it; false if its output ended first or the time
 * ran out. */
static bool wait_for_text(struct terminal *t, const unsigned char *want, size_t want_len, uint64_t deadline)
{
    for (;;) {
        for (size_t at = t->from; at + want_len <= t->seen_len; at++) {
            if (memcmp(t->seen + at, want, want_len) == 0) {
                t->from = at + want_len;
                return true;
            }
        }
        uint64_t now = now_ms();
        if (!t->live || t->failed || now >= deadline) return false;
        (void)copy_output(t, deadline - now);
    }
}

/* Types the keys of in. The terminal is drained meanwhile, so the program never blocks on its output. */
static int feed_input(FILE *in, struct terminal *t, uint64_t deadline)
{
    unsigned char want[CN_PTY_WAIT_MAX];
    size_t want_len = 0;
    bool in_wait = false;
    for (int key; (key = fgetc(in)) != EOF;) {
        unsigned char byte = (unsigned char)key;
        if (byte == CN_PTY_WAIT_BYTE) {
            if (in_wait && !wait_for_text(t, want, want_len, deadline)) {
                fprintf(stderr, "cn_pty: the program never wrote \"%.*s\"\n", (int)want_len, (const char *)want);
                return CN_PTY_FAILURE_EXIT;
            }
            in_wait = !in_wait;
            want_len = 0;
        } else if (in_wait) {
            if (want_len == CN_PTY_WAIT_MAX) return usage();
            want[want_len++] = byte;
        } else if (t->live) {
            while (write(t->master, &byte, 1) < 0 && errno == EINTR) {
            }
            uint64_t end = now_ms() + CN_PTY_KEY_GAP_MS;
            for (uint64_t now; (now = now_ms()) < end;) (void)copy_output(t, end - now);
        }
    }
    return 0;
}

[[noreturn]] static void exec_child(const char *slave_name, char **argv)
{
    setsid();
    int slave = open(slave_name, O_RDWR);
    struct winsize size = {.ws_row = CN_PTY_ROWS, .ws_col = CN_PTY_COLS};
    if (slave < 0 || ioctl(slave, TIOCSCTTY, 0) != 0 || ioctl(slave, TIOCSWINSZ, &size) != 0)
        _exit(CN_PTY_FAILURE_EXIT);
    dup2(slave, 0);
    dup2(slave, 1);
    dup2(slave, 2);
    if (slave > 2) close(slave);
    // A parent started with Ctrl+C ignored passes that on; the child must get the Ctrl+C typed into its terminal.
    signal(SIGINT, SIG_DFL);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    execvp(argv[0], argv);
    _exit(CN_PTY_FAILURE_EXIT);
}

static int run(const char *input_path, const char *output_path, uint32_t timeout_ms, char **argv)
{
    FILE *in = fopen(input_path, "rb");
    if (in == nullptr) return fail_errno("fopen(input)");
    FILE *out = fopen(output_path, "wb");
    if (out == nullptr) {
        fclose(in);
        return fail_errno("fopen(output)");
    }
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    const char *slave_name = master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 ? nullptr : ptsname(master);
    if (slave_name == nullptr) {
        fclose(in);
        fclose(out);
        return fail_errno("posix_openpt");
    }
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    if (child == 0) {
        close(master);
        exec_child(slave_name, argv);
    }
    if (child < 0) {
        close(master);
        fclose(in);
        fclose(out);
        return fail_errno("fork");
    }
    struct terminal t = {.master = master, .out = out, .live = true};
    int code = feed_input(in, &t, now_ms() + timeout_ms);
    fclose(in);
    uint64_t deadline = now_ms() + timeout_ms;
    int status = 0;
    while (code == 0 && waitpid(child, &status, WNOHANG) != child) {
        if (now_ms() >= deadline) code = CN_PTY_TIMEOUT_EXIT;
        (void)copy_output(&t, 10);
    }
    if (code == 0) {
        code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    } else {
        if (kill(-child, SIGKILL) != 0) kill(child, SIGKILL); // not yet the leader of its own group
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
    }
    // The output the program wrote just before it ended.
    while (copy_output(&t, 0)) {
    }
    close(master);
    free(t.seen);
    if (fclose(out) != 0 || t.failed) {
        fprintf(stderr, "cn_pty: copying terminal output failed\n");
        return CN_PTY_FAILURE_EXIT;
    }
    return code;
}

int main(int argc, char **argv)
{
    uint32_t timeout_ms = 0;
    if (argc <= CN_PTY_PROGRAM_ARG || !parse_timeout(argv[CN_PTY_TIMEOUT_ARG], &timeout_ms)) return usage();
    return run(argv[CN_PTY_INPUT_ARG], argv[CN_PTY_OUTPUT_ARG], timeout_ms, argv + CN_PTY_PROGRAM_ARG);
}
#endif
