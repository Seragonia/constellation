/* The os layer's process-wide state, its error classes and fork handlers. */
#include "os_internal.h"

#ifdef __APPLE__
#include <dlfcn.h>
#endif
#include <sys/mman.h>

struct os_state os_state = {
    .paths = {{.lock = PTHREAD_MUTEX_INITIALIZER}, {.lock = PTHREAD_MUTEX_INITIALIZER}},
    .file_pool = {.first.slots = (uint8_t *)os_state.files, .size = sizeof(struct os_file)},
    .dir_pool = {.first.slots = (uint8_t *)os_state.dirs, .size = sizeof(struct os_dir)},
    .queue_lock = PTHREAD_MUTEX_INITIALIZER,
    .queue_ready = PTHREAD_COND_INITIALIZER,
    .fork_lock = PTHREAD_RWLOCK_INITIALIZER,
    .fork_once = PTHREAD_ONCE_INIT,
    .term_once = PTHREAD_ONCE_INIT,
};

static_assert(OS_PATH_SLOTS == 2, "initialise every path slot lock");
struct os_pool_block *os_block_alloc(uint64_t bytes)
{
    os_count(OS_CALL_OTHER);
    void *mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return mapped == MAP_FAILED ? nullptr : mapped;
}

void os_block_free(struct os_pool_block *block, uint64_t bytes)
{
    munmap(block, bytes);
}

cn_status os_io_status(int err)
{
    switch (err) {
    case ENOSPC:
    case EDQUOT:
    case EFBIG: return CN_ERR_DISK_FULL;
    default: return CN_ERR_IO;
    }
}

cn_status os_open_status(int err)
{
    switch (err) {
    case ENOENT: return CN_ERR_NOT_FOUND;
    case EWOULDBLOCK:
    case ETXTBSY: return CN_ERR_LOCKED;
    case EEXIST: return CN_ERR_FILE_EXISTS;
    case EROFS:
    case EACCES:
    case EPERM:
    case EISDIR:
    case ELOOP: return CN_ERR_FILE_ACCESS_DENIED;
    case ENOTEMPTY: return CN_ERR_BUSY;
    case EINVAL:
    case ENAMETOOLONG:
    case ENOTDIR: return CN_ERR_ARGUMENT;
    default: return os_io_status(err);
    }
}

struct os_path_slot *os_path_slot_take(void)
{
    for (uint32_t i = 0; i < OS_PATH_SLOTS; i++)
        if (pthread_mutex_trylock(&os_state.paths[i].lock) == 0) return &os_state.paths[i];
    struct os_path_slot *slot = &os_state.paths[(uintptr_t)&os_tls / 64 % OS_PATH_SLOTS];
    int locked = pthread_mutex_lock(&slot->lock);
    CN_ASSERT(locked == 0);
    return slot;
}

void os_path_slot_give(struct os_path_slot *slot)
{
    pthread_mutex_unlock(&slot->lock);
}

static void os_fork_prepare(void)
{
    pthread_rwlock_wrlock(&os_state.fork_lock);
}

static void os_fork_parent(void)
{
    pthread_rwlock_unlock(&os_state.fork_lock);
}

static void os_close_pool(const struct os_pool *pool)
{
    for (const struct os_pool_block *block = &pool->first; block != nullptr;
         block = atomic_load_explicit(&block->next, memory_order_acquire)) {
        uint64_t used = atomic_load_explicit(&block->used, memory_order_relaxed);
        for (uint32_t i = 0; i < OS_POOL_SLOTS; i++) {
            if ((used >> i & 1) == 0) continue;
            // Both objects start with their descriptor, -1 until the open stores it.
            const int *fd = (const int *)(block->slots + (size_t)i * pool->size);
            if (*fd >= 0) close(*fd);
        }
    }
}

/* The child closes its copies of every engine descriptor with close alone: the parent's flock and runtime mark stay,
 * and the child no longer keeps them alive after the parent closes. Every API entry in the child returns CN_ERR_FORKED.
 */
static void os_fork_child(void)
{
    os_close_pool(&os_state.file_pool);
    os_close_pool(&os_state.dir_pool);
    if (atomic_exchange_explicit(&os_state.claimed, false, memory_order_relaxed)) close(os_state.mark);
    // Made anew: the parent's thread holds it, and an unlock by the child's thread, which has another id, breaks it.
    os_state.fork_lock = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
}

static void os_fork_install(void)
{
    int installed = pthread_atfork(os_fork_prepare, os_fork_parent, os_fork_child);
    CN_ASSERT(installed == 0);
#ifdef __APPLE__
    // macOS keeps a fork handler after its library is unloaded, so the library that holds these stays for good. The
    // program itself is never unloaded, and refuses this call.
    Dl_info self;
    if (dladdr((const void *)&os_state, &self) != 0) (void)dlopen(self.dli_fname, RTLD_LAZY | RTLD_NODELETE);
#endif
}

void os_fork_guard(void)
{
    pthread_once(&os_state.fork_once, os_fork_install);
}
