/* The process: id, memory counters, the memory cap, the runtime mark and the thread count. */
#include "os_internal.h"

#include <stdio.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/file.h>
#include <sys/param.h>
#else
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/utsname.h>
#endif

uint32_t os_process_id(void)
{
    return (uint32_t)getpid();
}

#ifdef __APPLE__
cn_status os_process_memory(uint64_t *private_bytes, uint64_t *peak_bytes)
{
    *private_bytes = 0;
    *peak_bytes = 0;
    task_vm_info_data_t info = {0};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    os_count(OS_CALL_OTHER);
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return CN_ERR_IO;
    *private_bytes = info.phys_footprint;
    *peak_bytes = (uint64_t)info.ledger_phys_footprint_peak;
    return CN_OK;
}

cn_status os_process_cap_set(uint64_t bytes)
{
    (void)bytes; // macOS has no limit on a process's private memory that the OS enforces
    return CN_ERR_UNSUPPORTED;
}

cn_status os_process_cap_get(uint64_t *bytes)
{
    *bytes = 0;
    return CN_ERR_NOT_FOUND;
}

/* The mark is the flock on a file named after the process in the user's cache directory, which every copy of the engine
 * in the process asks for and the kernel drops with the process. A file left by a crash is taken over. */
static cn_status os_mark_take(int *out)
{
    char path[MAXPATHLEN];
    size_t len = confstr(_CS_DARWIN_USER_CACHE_DIR, path, sizeof path);
    if (len == 0 || len > sizeof path) return CN_ERR_IO;
    len--; // the NUL
    int put = snprintf(path + len, sizeof path - len, "/constellation-runtime-%u", os_process_id());
    if (put < 0 || (size_t)put >= sizeof path - len) return CN_ERR_IO;
    for (;;) {
        os_count(OS_CALL_OTHER);
        int mark = open(path, O_RDONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (mark < 0) return CN_ERR_IO;
        int err = flock(mark, LOCK_EX | LOCK_NB) == 0 ? 0 : errno;
        // Another copy may have released the mark, and so removed the file, between the open and the lock.
        struct stat held, named;
        if (err == 0 && fstat(mark, &held) == 0 && stat(path, &named) == 0 && held.st_ino == named.st_ino &&
            held.st_dev == named.st_dev) {
            *out = mark;
            return CN_OK;
        }
        close(mark);
        if (err == EWOULDBLOCK) return CN_ERR_RUNTIME_MISMATCH;
        if (err != 0 && err != EINTR) return CN_ERR_IO;
    }
}

static void os_mark_drop(int mark)
{
    char path[MAXPATHLEN];
    if (fcntl(mark, F_GETPATH, path) != -1) (void)unlink(path);
    close(mark);
}

uint32_t os_thread_count(void)
{
    thread_act_array_t threads;
    mach_msg_type_number_t n = 0;
    os_count(OS_CALL_OTHER);
    if (os_fault(OS_FAULT_SNAPSHOT) || task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) return 0;
    for (mach_msg_type_number_t i = 0; i < n; i++) (void)mach_port_deallocate(mach_task_self(), threads[i]);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof threads[0]);
    return n;
}
#else
/* The value of one "Name:   value kB" line of /proc/self/status, in bytes for a kB line; false if absent. */
static bool os_status_field(const char *name, uint64_t *out)
{
    char text[3072];
    os_count(OS_CALL_OTHER);
    int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    // The fields read here all sit in the first 3 KiB of the file, ahead of the long signal and CPU lists.
    ssize_t got = read(fd, text, sizeof text - 1);
    close(fd);
    if (got <= 0) return false;
    text[got] = 0;
    size_t len = strlen(name);
    for (const char *line = text; *line != 0;) {
        if (strncmp(line, name, len) == 0 && line[len] == ':') {
            const char *at = line + len + 1;
            while (*at == ' ' || *at == '\t') at++;
            uint64_t value = 0;
            for (; *at >= '0' && *at <= '9'; at++) value = value * 10 + (uint64_t)(*at - '0');
            *out = strncmp(at, " kB", 3) == 0 ? value * 1024 : value;
            return true;
        }
        const char *next = strchr(line, '\n');
        if (next == nullptr) break;
        line = next + 1;
    }
    return false;
}

static _Atomic uint64_t os_data_peak; /* the largest VmData read so far */

cn_status os_process_memory(uint64_t *private_bytes, uint64_t *peak_bytes)
{
    *private_bytes = 0;
    *peak_bytes = 0;
    uint64_t data = 0;
    if (!os_status_field("VmData", &data)) return CN_ERR_IO;
    uint64_t peak = atomic_load_explicit(&os_data_peak, memory_order_relaxed);
    while (data > peak && !atomic_compare_exchange_weak_explicit(&os_data_peak, &peak, data, memory_order_relaxed,
                                                                 memory_order_relaxed)) {
    }
    *private_bytes = data;
    *peak_bytes = data > peak ? data : peak;
    return CN_OK;
}

/* RLIMIT_DATA counts anonymous private mappings from Linux 4.7 on; before, the cap would not hold. */
static bool os_kernel_counts_data(void)
{
    struct utsname name;
    if (uname(&name) != 0) return false;
    uint32_t major = 0, minor = 0;
    const char *at = name.release;
    for (; *at >= '0' && *at <= '9'; at++) major = major * 10 + (uint32_t)(*at - '0');
    if (*at == '.') at++;
    for (; *at >= '0' && *at <= '9'; at++) minor = minor * 10 + (uint32_t)(*at - '0');
    return major > 4 || (major == 4 && minor >= 7);
}

cn_status os_process_cap_set(uint64_t bytes)
{
    // As on Windows the cap is set once: a second, lower limit would only tighten what the runtime measured.
    if (atomic_exchange_explicit(&os_state.cap_taken, true, memory_order_acq_rel)) return CN_ERR_ARGUMENT;
    os_count(OS_CALL_OTHER);
    struct rlimit limit = {.rlim_cur = (rlim_t)bytes, .rlim_max = (rlim_t)bytes};
    if (!os_kernel_counts_data() || setrlimit(RLIMIT_DATA, &limit) != 0) {
        atomic_store_explicit(&os_state.cap_taken, false, memory_order_release);
        return CN_ERR_UNSUPPORTED;
    }
    return CN_OK;
}

cn_status os_process_cap_get(uint64_t *bytes)
{
    *bytes = 0;
    struct rlimit limit;
    os_count(OS_CALL_OTHER);
    if (!os_kernel_counts_data() || getrlimit(RLIMIT_DATA, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY)
        return CN_ERR_NOT_FOUND;
    *bytes = (uint64_t)limit.rlim_cur;
    return CN_OK;
}

/* The mark is a socket bound to an abstract name holding the process id: names live in the network namespace, the
 * kernel frees them with the socket, and every copy of the engine in the process asks for the same one. */
static cn_status os_mark_take(int *out)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int len = snprintf(address.sun_path + 1, sizeof address.sun_path - 1, "constellation-runtime-%u", os_process_id());
    os_count(OS_CALL_OTHER);
    int mark = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (mark < 0) return CN_ERR_IO;
    os_count(OS_CALL_OTHER);
    if (bind(mark, (struct sockaddr *)&address,
             (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)len)) != 0) {
        int err = errno;
        close(mark);
        return err == EADDRINUSE ? CN_ERR_RUNTIME_MISMATCH : CN_ERR_IO;
    }
    *out = mark;
    return CN_OK;
}

static void os_mark_drop(int mark)
{
    close(mark);
}

uint32_t os_thread_count(void)
{
    uint64_t threads = 0;
    if (os_fault(OS_FAULT_SNAPSHOT) || !os_status_field("Threads", &threads)) return 0;
    return (uint32_t)threads;
}
#endif

cn_status os_runtime_claim(void)
{
    if (atomic_load_explicit(&os_state.claimed, memory_order_acquire)) return CN_OK;
    os_fork_guard();
    pthread_rwlock_rdlock(&os_state.fork_lock);
    cn_status status = os_mark_take(&os_state.mark);
    if (status == CN_OK) atomic_store_explicit(&os_state.claimed, true, memory_order_release);
    pthread_rwlock_unlock(&os_state.fork_lock);
    return status;
}

void os_runtime_release(void)
{
    pthread_rwlock_rdlock(&os_state.fork_lock);
    if (atomic_exchange_explicit(&os_state.claimed, false, memory_order_acq_rel)) os_mark_drop(os_state.mark);
    pthread_rwlock_unlock(&os_state.fork_lock);
}
