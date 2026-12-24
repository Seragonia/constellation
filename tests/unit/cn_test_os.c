/* The OS helpers of cn_test.h, one implementation per OS family. */
#include "cn_test.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <aclapi.h>

/* The process block alone, which a child gets: under ASan the C runtime may free its own copy, made before ASan took
 * over free. A value stays until the eighth call after it. */
const char *cn_test_env(const char *name)
{
    static char values[8][CN_TEST_PATH];
    static uint32_t next;
    char *value = values[next++ % 8];
    DWORD len = GetEnvironmentVariableA(name, value, CN_TEST_PATH);
    if (len >= CN_TEST_PATH) abort();
    value[len] = 0;
    return value;
}

void cn_test_set_env(const char *name, const char *value)
{
    (void)SetEnvironmentVariableA(name, value);
}

unsigned long cn_test_pid(void)
{
    return GetCurrentProcessId();
}

uint64_t cn_test_thread_self(void)
{
    return GetCurrentThreadId();
}

uint64_t cn_test_ms(void)
{
    return GetTickCount64();
}

static HANDLE test_mark;

int cn_test_mark_take(void)
{
    wchar_t name[64];
    swprintf(name, sizeof name / sizeof name[0], L"Local\\constellation-runtime-%lu", cn_test_pid());
    test_mark = CreateMutexW(nullptr, false, name);
    if (test_mark == nullptr) return -1;
    if (GetLastError() != ERROR_ALREADY_EXISTS) return 1;
    CloseHandle(test_mark);
    return 0;
}

void cn_test_mark_drop(void)
{
    CloseHandle(test_mark);
}

void cn_test_sleep(uint32_t ms)
{
    Sleep(ms);
}

void cn_test_yield(void)
{
    SwitchToThread();
}

bool cn_test_remove(const char *path)
{
    return DeleteFileA(path);
}

bool cn_test_mkdir(const char *path)
{
    return CreateDirectoryA(path, nullptr);
}

bool cn_test_rmdir(const char *path)
{
    return RemoveDirectoryA(path);
}

static bool cn_test_set_dacl(const char *dir, PACL dacl)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s", dir);
    return SetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr) ==
           ERROR_SUCCESS;
}

bool cn_test_dir_writable(const char *dir, bool allow)
{
    static PACL old;
    static PSECURITY_DESCRIPTOR sd;
    if (allow) {
        const bool done = cn_test_set_dacl(dir, old);
        LocalFree(sd);
        return done;
    }
    PACL denied = nullptr;
    HANDLE token;
    DWORD size;
    alignas(TOKEN_USER) uint8_t user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    const bool known = GetTokenInformation(token, TokenUser, user, sizeof user, &size);
    CloseHandle(token);
    if (!known || GetNamedSecurityInfoA(dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old, nullptr,
                                        &sd) != ERROR_SUCCESS)
        return false;
    EXPLICIT_ACCESSA ace = {.grfAccessPermissions = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY,
                            .grfAccessMode = DENY_ACCESS};
    BuildTrusteeWithSidA(&ace.Trustee, ((TOKEN_USER *)user)->User.Sid);
    const bool done = SetEntriesInAclA(1, &ace, old, &denied) == ERROR_SUCCESS && cn_test_set_dacl(dir, denied);
    LocalFree(denied);
    return done;
}

bool cn_test_exists(const char *path)
{
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

bool cn_test_is_dir(const char *path)
{
    DWORD attributes = GetFileAttributesA(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool cn_test_cwd(char *out, size_t cap)
{
    DWORD len = GetCurrentDirectoryA((DWORD)cap, out);
    return len != 0 && len < cap;
}

bool cn_test_chdir(const char *path)
{
    wchar_t wide[CN_TEST_PATH];
    return MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, CN_TEST_PATH) != 0 && SetCurrentDirectoryW(wide);
}

uint32_t cn_test_entries(const char *dir, const char *prefix, bool dirs, char *last, size_t cap)
{
    char pattern[CN_TEST_PATH];
    snprintf(pattern, sizeof pattern, "%s/%s*", dir, prefix);
    WIN32_FIND_DATAA found;
    HANDLE find = FindFirstFileA(pattern, &found);
    uint32_t n = 0;
    for (bool more = find != INVALID_HANDLE_VALUE; more; more = FindNextFileA(find, &found)) {
        if (strcmp(found.cFileName, ".") == 0 || strcmp(found.cFileName, "..") == 0 ||
            ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != dirs)
            continue;
        n++;
        if (last != nullptr) snprintf(last, cap, "%s", found.cFileName);
    }
    if (find != INVALID_HANDLE_VALUE) FindClose(find);
    return n;
}

void cn_test_remove_matching(const char *dir, const char *prefix, const char *suffix)
{
    char pattern[CN_TEST_PATH], path[CN_TEST_PATH];
    snprintf(pattern, sizeof pattern, "%s/%s*%s", dir, prefix, suffix);
    WIN32_FIND_DATAA found;
    HANDLE find = FindFirstFileA(pattern, &found);
    for (bool more = find != INVALID_HANDLE_VALUE; more; more = FindNextFileA(find, &found)) {
        snprintf(path, sizeof path, "%s/%s", dir, found.cFileName);
        DeleteFileA(path);
    }
    if (find != INVALID_HANDLE_VALUE) FindClose(find);
}

bool cn_test_child_wait(const char *id, uint32_t wait_ms, uint32_t *code, unsigned long *pid)
{
    char exe[CN_TEST_PATH], line[CN_TEST_PATH + 128];
    *code = UINT32_MAX;
    DWORD exe_len = GetModuleFileNameA(nullptr, exe, sizeof exe);
    if (exe_len == 0 || exe_len >= sizeof exe) return false;
    snprintf(line, sizeof line, "\"%s\" %s", exe, id);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    STARTUPINFOA startup = {.cb = sizeof startup};
    PROCESS_INFORMATION child = {0};
    if (!CreateProcessA(exe, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child))
        return false;
    if (pid != nullptr) *pid = child.dwProcessId;
    bool finished = WaitForSingleObject(child.hProcess, wait_ms == UINT32_MAX ? INFINITE : wait_ms) == WAIT_OBJECT_0;
    if (!finished) {
        TerminateProcess(child.hProcess, UINT32_MAX);
        WaitForSingleObject(child.hProcess, INFINITE);
    }
    DWORD exit_code = UINT32_MAX;
    GetExitCodeProcess(child.hProcess, &exit_code);
    *code = exit_code;
    CloseHandle(child.hProcess);
    CloseHandle(child.hThread);
    return finished;
}

void cn_test_crash(uint32_t code)
{
    TerminateProcess(GetCurrentProcess(), code);
    abort();
}

struct cn_test_thread {
    HANDLE handle;
    int (*fn)(void *);
    void *arg;
    int result;
};

static DWORD WINAPI cn_test_thread_main(void *param)
{
    struct cn_test_thread *thread = param;
    thread->result = thread->fn(thread->arg);
    return 0;
}

cn_test_thread *cn_test_thread_start(int (*fn)(void *), void *arg)
{
    struct cn_test_thread *thread = calloc(1, sizeof *thread);
    if (thread == nullptr) return nullptr;
    *thread = (struct cn_test_thread){.fn = fn, .arg = arg};
    thread->handle = CreateThread(nullptr, 0, cn_test_thread_main, thread, 0, nullptr);
    if (thread->handle != nullptr) return thread;
    free(thread);
    return nullptr;
}

bool cn_test_thread_wait(cn_test_thread *thread, uint32_t ms, int *result)
{
    if (WaitForSingleObject(thread->handle, ms == UINT32_MAX ? INFINITE : ms) != WAIT_OBJECT_0) return false;
    CloseHandle(thread->handle);
    if (result != nullptr) *result = thread->result;
    free(thread);
    return true;
}

cn_test_event *cn_test_event_new(void)
{
    return (cn_test_event *)CreateEventA(nullptr, TRUE, FALSE, nullptr);
}

void cn_test_event_set(cn_test_event *event)
{
    SetEvent((HANDLE)event);
}

bool cn_test_event_wait(cn_test_event *event, uint32_t ms)
{
    return WaitForSingleObject((HANDLE)event, ms == UINT32_MAX ? INFINITE : ms) == WAIT_OBJECT_0;
}

void cn_test_event_free(cn_test_event *event)
{
    CloseHandle((HANDLE)event);
}
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/file.h>
#include <sys/param.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#endif

const char *cn_test_env(const char *name)
{
    const char *value = getenv(name);
    return value == nullptr ? "" : value;
}

void cn_test_set_env(const char *name, const char *value)
{
    if (value == nullptr)
        (void)unsetenv(name);
    else
        (void)setenv(name, value, 1);
}

unsigned long cn_test_pid(void)
{
    return (unsigned long)getpid();
}

uint64_t cn_test_thread_self(void)
{
    return (uint64_t)(uintptr_t)pthread_self();
}

uint64_t cn_test_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static int test_mark = -1;

#ifdef __APPLE__
static char test_mark_path[MAXPATHLEN];

int cn_test_mark_take(void)
{
    size_t len = confstr(_CS_DARWIN_USER_CACHE_DIR, test_mark_path, sizeof test_mark_path);
    if (len == 0 || len > sizeof test_mark_path) return -1;
    snprintf(test_mark_path + len - 1, sizeof test_mark_path - len + 1, "/constellation-runtime-%lu", cn_test_pid());
    test_mark = open(test_mark_path, O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
    if (test_mark < 0) return -1;
    if (flock(test_mark, LOCK_EX | LOCK_NB) == 0) return 1;
    int held = errno == EWOULDBLOCK ? 0 : -1;
    close(test_mark);
    return held;
}

void cn_test_mark_drop(void)
{
    unlink(test_mark_path);
    close(test_mark);
}
#else
int cn_test_mark_take(void)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int len = snprintf(address.sun_path + 1, sizeof address.sun_path - 1, "constellation-runtime-%lu", cn_test_pid());
    test_mark = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (test_mark < 0) return -1;
    if (bind(test_mark, (struct sockaddr *)&address,
             (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)len)) == 0)
        return 1;
    int held = errno == EADDRINUSE ? 0 : -1;
    close(test_mark);
    return held;
}

void cn_test_mark_drop(void)
{
    close(test_mark);
}
#endif

void cn_test_sleep(uint32_t ms)
{
    struct timespec left = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000};
    while (nanosleep(&left, &left) != 0 && errno == EINTR) {
    }
}

void cn_test_yield(void)
{
    sched_yield();
}

bool cn_test_remove(const char *path)
{
    return unlink(path) == 0;
}

bool cn_test_mkdir(const char *path)
{
    return mkdir(path, 0700) == 0;
}

bool cn_test_rmdir(const char *path)
{
    return rmdir(path) == 0;
}

bool cn_test_dir_writable(const char *dir, bool allow)
{
    return chmod(dir, allow ? 0700 : 0500) == 0;
}

bool cn_test_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

bool cn_test_is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool cn_test_cwd(char *out, size_t cap)
{
    return getcwd(out, cap) != nullptr;
}

bool cn_test_chdir(const char *path)
{
    return chdir(path) == 0;
}

uint32_t cn_test_entries(const char *dir, const char *prefix, bool dirs, char *last, size_t cap)
{
    char path[CN_TEST_PATH];
    DIR *listing = opendir(dir);
    if (listing == nullptr) return 0;
    size_t prefix_len = strlen(prefix);
    uint32_t n = 0;
    for (struct dirent *entry; (entry = readdir(listing)) != nullptr;) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
            strncmp(entry->d_name, prefix, prefix_len) != 0)
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, entry->d_name);
        if (cn_test_is_dir(path) != dirs) continue;
        n++;
        if (last != nullptr) snprintf(last, cap, "%s", entry->d_name);
    }
    closedir(listing);
    return n;
}

void cn_test_remove_matching(const char *dir, const char *prefix, const char *suffix)
{
    char path[CN_TEST_PATH];
    DIR *listing = opendir(dir);
    if (listing == nullptr) return;
    size_t prefix_len = strlen(prefix), suffix_len = strlen(suffix);
    for (struct dirent *entry; (entry = readdir(listing)) != nullptr;) {
        size_t len = strlen(entry->d_name);
        if (len < prefix_len + suffix_len || strncmp(entry->d_name, prefix, prefix_len) != 0 ||
            strcmp(entry->d_name + len - suffix_len, suffix) != 0)
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, entry->d_name);
        unlink(path);
    }
    closedir(listing);
}

static bool cn_test_exe(char *out, size_t cap)
{
#ifdef __APPLE__
    uint32_t size = (uint32_t)cap;
    return _NSGetExecutablePath(out, &size) == 0;
#else
    ssize_t len = readlink("/proc/self/exe", out, cap);
    if (len <= 0 || (size_t)len >= cap) return false;
    out[len] = 0;
    return true;
#endif
}

bool cn_test_child_wait(const char *id, uint32_t wait_ms, uint32_t *code, unsigned long *pid)
{
    char exe[CN_TEST_PATH];
    *code = UINT32_MAX;
    if (!cn_test_exe(exe, sizeof exe)) return false;
    pid_t child = fork();
    if (child < 0) return false;
    if (child == 0) {
        // A crashing child leaves no core file behind.
        setrlimit(RLIMIT_CORE, &(struct rlimit){0, 0});
        execl(exe, exe, id, (char *)nullptr);
        _exit(127);
    }
    if (pid != nullptr) *pid = (unsigned long)child;
    uint64_t deadline = wait_ms == UINT32_MAX ? UINT64_MAX : cn_test_ms() + wait_ms;
    int status = 0;
    bool finished = false;
    for (;;) {
        pid_t got = waitpid(child, &status, WNOHANG);
        if (got == child) {
            finished = true;
            break;
        }
        if (got < 0 && errno != EINTR) return false;
        if (cn_test_ms() >= deadline) break;
        cn_test_sleep(2);
    }
    if (!finished) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
    }
    *code = WIFEXITED(status) ? (uint32_t)WEXITSTATUS(status) : 128 + (uint32_t)WTERMSIG(status);
    return finished;
}

void cn_test_crash(uint32_t code)
{
    _exit((int)code);
}

struct cn_test_thread {
    pthread_t handle;
    pthread_mutex_t lock;
    pthread_cond_t ended;
    bool done;
    int (*fn)(void *);
    void *arg;
    int result;
};

static void *cn_test_thread_main(void *param)
{
    struct cn_test_thread *thread = param;
    int result = thread->fn(thread->arg);
    pthread_mutex_lock(&thread->lock);
    thread->result = result;
    thread->done = true;
    pthread_cond_broadcast(&thread->ended);
    pthread_mutex_unlock(&thread->lock);
    return nullptr;
}

/* The absolute CLOCK_REALTIME time ms from now, as pthread_cond_timedwait takes it. */
static struct timespec cn_test_deadline(uint32_t ms)
{
    struct timespec at;
    clock_gettime(CLOCK_REALTIME, &at);
    at.tv_sec += ms / 1000;
    at.tv_nsec += (long)(ms % 1000) * 1000000;
    if (at.tv_nsec >= 1000000000) {
        at.tv_sec++;
        at.tv_nsec -= 1000000000;
    }
    return at;
}

/* Waits on cond under lock until *flag or ms pass; whether *flag. */
static bool cn_test_wait_flag(pthread_mutex_t *lock, pthread_cond_t *cond, const bool *flag, uint32_t ms)
{
    struct timespec at = cn_test_deadline(ms == UINT32_MAX ? 0 : ms);
    pthread_mutex_lock(lock);
    while (!*flag) {
        if (ms == UINT32_MAX)
            pthread_cond_wait(cond, lock);
        else if (pthread_cond_timedwait(cond, lock, &at) == ETIMEDOUT)
            break;
    }
    bool set = *flag;
    pthread_mutex_unlock(lock);
    return set;
}

cn_test_thread *cn_test_thread_start(int (*fn)(void *), void *arg)
{
    struct cn_test_thread *thread = calloc(1, sizeof *thread);
    if (thread == nullptr) return nullptr;
    *thread = (struct cn_test_thread){.fn = fn, .arg = arg};
    pthread_mutex_init(&thread->lock, nullptr);
    pthread_cond_init(&thread->ended, nullptr);
    if (pthread_create(&thread->handle, nullptr, cn_test_thread_main, thread) == 0) return thread;
    pthread_cond_destroy(&thread->ended);
    pthread_mutex_destroy(&thread->lock);
    free(thread);
    return nullptr;
}

bool cn_test_thread_wait(cn_test_thread *thread, uint32_t ms, int *result)
{
    if (!cn_test_wait_flag(&thread->lock, &thread->ended, &thread->done, ms)) return false;
    pthread_join(thread->handle, nullptr);
    if (result != nullptr) *result = thread->result;
    pthread_cond_destroy(&thread->ended);
    pthread_mutex_destroy(&thread->lock);
    free(thread);
    return true;
}

struct cn_test_event {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool set;
};

cn_test_event *cn_test_event_new(void)
{
    struct cn_test_event *event = calloc(1, sizeof *event);
    if (event == nullptr) return nullptr;
    pthread_mutex_init(&event->lock, nullptr);
    pthread_cond_init(&event->changed, nullptr);
    return event;
}

void cn_test_event_set(cn_test_event *event)
{
    pthread_mutex_lock(&event->lock);
    event->set = true;
    pthread_cond_broadcast(&event->changed);
    pthread_mutex_unlock(&event->lock);
}

bool cn_test_event_wait(cn_test_event *event, uint32_t ms)
{
    return cn_test_wait_flag(&event->lock, &event->changed, &event->set, ms);
}

void cn_test_event_free(cn_test_event *event)
{
    pthread_cond_destroy(&event->changed);
    pthread_mutex_destroy(&event->lock);
    free(event);
}
#endif

bool cn_test_copy(const char *from, const char *to)
{
    static char bytes[1u << 16];
    FILE *in = fopen(from, "rb");
    if (in == nullptr) return false;
    FILE *out = fopen(to, "wbx");
    bool ok = out != nullptr;
    for (size_t n; ok && (n = fread(bytes, 1, sizeof bytes, in)) > 0;) ok = fwrite(bytes, 1, n, out) == n;
    fclose(in);
    return out != nullptr && fclose(out) == 0 && ok;
}

uint32_t cn_test_child(const char *id, const char *env, const char *value)
{
    cn_test_set_env(env, value);
    uint32_t code = UINT32_MAX;
    (void)cn_test_child_wait(id, UINT32_MAX, &code, nullptr);
    cn_test_set_env(env, nullptr);
    return code;
}
