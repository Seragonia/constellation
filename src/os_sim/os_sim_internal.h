/* Private to os_sim: the state of the simulated machine, and the helpers that its files share. */
#ifndef CN_OS_SIM_INTERNAL_H
#define CN_OS_SIM_INTERNAL_H

#include "os_sim.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

enum : uint32_t {
    OS_SIM_FILES_MAX = 64,
    OS_SIM_DIRS_MAX = 8,
    OS_SIM_THREADS_MAX = 256,
    OS_SIM_SLOTS = OS_SIM_THREADS_MAX + 1, /* slot 0 is the host thread */
    OS_SIM_NODES = 1024,                   /* names, a test-only bound that traps when passed */
    OS_SIM_NAME_UNITS = 255,               /* UTF-16 units in a name, as NTFS */
    OS_SIM_NAME = OS_DIR_NAME_BYTES,       /* bytes of the longest name and its NUL */
    OS_SIM_PATH_UNITS = 32767,             /* UTF-16 units Win32 path parsing refuses a path at, NUL included */
    OS_SIM_PATH = 3 * OS_SIM_PATH_UNITS,   /* bytes of the longest path and its NUL */
    OS_SIM_LINKS_MAX = 40,
    OS_SIM_VOLUMES = 26,
    OS_SIM_FAULTS = 16,
    OS_SIM_INFLIGHT = 256,
    OS_SIM_SCHEDULE_MAX = 4096,
    OS_SIM_SECTOR = 512,
    OS_SIM_RESERVATIONS = 256, /* a test-only bound that traps when passed */
    OS_SIM_RANKS = OS_RANK_IO_POOL,
    OS_SIM_NONE = UINT32_MAX,
    OS_SIM_FOREVER = UINT32_MAX, /* a timeout in ms that never passes */
};

enum : uint8_t { OS_SIM_NO_FAULT = UINT8_MAX }; /* the fault kind of a call no fault targets */

/* The counter slots of struct os_counters. UNCOUNTED calls only move the clock and the trace. */
enum os_sim_kind : uint8_t {
    OS_SIM_KIND_READ,
    OS_SIM_KIND_WRITE,
    OS_SIM_KIND_SYNC,
    OS_SIM_KIND_SUBMIT,
    OS_SIM_KIND_COLLECT,
    OS_SIM_KIND_PARK,
    OS_SIM_KIND_WAKE,
    OS_SIM_KIND_OTHER,
    OS_SIM_KIND_UNCOUNTED,
};

enum os_sim_node_kind : uint8_t { OS_SIM_FREE, OS_SIM_FILE, OS_SIM_DIR, OS_SIM_LINK };

struct os_sim_node {
    uint64_t ident;
    uint64_t size;
    uint64_t durable_size;
    uint64_t crash_end; /* end of the last unsynced sector a crash kept */
    uint32_t parent;    /* OS_SIM_NONE for a volume root, a removed entry, or a never-durable file removed while open */
    uint32_t durable_parent;
    uint32_t blocks; /* every stored version of the file's sectors */
    uint32_t pending_head, pending_tail;
    uint32_t handles;  /* open handles: what share modes and removals see */
    uint32_t requests; /* requests in flight, which keep the file alive after its last close */
    uint32_t readers, writers, deleters, deny_read, deny_write;
    uint8_t kind;
    uint8_t volume;
    bool temp;
    bool name_durable;
    bool doomed;
    bool removed; /* gone from its directory, back at a crash until that directory is flushed */
    bool to_file; /* a link made to a file, which a directory open finds is no directory */
    char name[OS_SIM_NAME];
    char durable_name[OS_SIM_NAME];
    char target[OS_SIM_NAME];
};

struct os_file {
    uint32_t node;
    uint64_t lock_start, lock_end;
    uint32_t align; /* transfer alignment of an asynchronous file */
    bool readable, writable, deny_read, deny_write;
    bool direct, overlapped, write_through;
    bool renamable; /* opened with delete access: created by os_dir_create_file, or a temp file */
    bool temp;
    bool dead; /* opened before a crash */
};

struct os_dir {
    uint32_t node;
    bool dead;
};

enum os_sim_thread_state : uint8_t { OS_SIM_IDLE, OS_SIM_RUNNABLE, OS_SIM_BLOCKED, OS_SIM_DONE };
enum os_sim_wait : uint8_t { OS_SIM_WAIT_PARK, OS_SIM_WAIT_MUTEX, OS_SIM_WAIT_COLLECT, OS_SIM_WAIT_JOIN };

struct os_sim_thread {
    bool started; /* a host thread runs it, to be joined */
#ifdef _WIN32
    HANDLE handle;
#else
    pthread_t handle;
#endif
    void (*entry)(void *);
    void *arg;
    const void *wait_key;
    const os_io *finishing; /* the request whose handler ran and whose done word is not yet stored */
    uint64_t deadline;      /* simulated ns; UINT64_MAX waits forever */
    uint64_t wait_seq;
    uint64_t stack_bytes;
    uint32_t held_ranks;   /* bit r set while a mutex of rank r is held */
    uint32_t held_latches; /* bit r set while a latch of rank r is held */
    uint8_t latch_count[OS_RANK_SPACE_MAP_LATCH + 1];
    uint8_t state;
    uint8_t wait;
    bool timed_out;
};

struct os_sim_fault_slot {
    uint64_t nth;
    uint64_t choice;
    uint32_t call_class;
    uint32_t policy;
    cn_status status;
    uint8_t fault;
    bool and_later;
    bool crash;
    bool armed;
};

struct os_sim_volume_state {
    struct os_sim_volume config;
    uint64_t walks;
    uint32_t root;
    bool present;
};

/* A reservation with its committed pages, as sorted disjoint [start, end) byte offsets from base. */
struct os_sim_reservation {
    void *base;
    uint64_t bytes;
    uint64_t committed;
    uint64_t (*ranges)[2];
    uint32_t range_count, range_cap;
};

struct os_sim_state {
    bool ready;
    bool scripted;
    uint32_t running; /* the slot holding the baton */
    uint32_t live;    /* started threads not yet finished */
    uint32_t pid;
    uint64_t rng;
    uint64_t clock_ns;
    uint64_t clock_reads;
    uint64_t trace_hash;
    uint64_t trace_count;
    uint64_t step_budget;
    uint32_t stall_ms;
    _Atomic uint64_t heartbeat; /* os calls so far, read by waiting threads without the baton */
    uint64_t wait_seq;
    uint64_t write_seq;
    uint64_t next_ident;
    uint64_t disk_limit, disk_used;
    uint64_t resize_peak;
    uint64_t committed, peak, cap;
    uint64_t wall_offset; /* added to the wall clock, wrapping: the sum of its seeded jumps */
    bool cap_taken;
    bool claimed, claimed_elsewhere; /* os_runtime_claim's mark, held by this copy or by another */
    _Atomic uint32_t *interrupts;    /* os_cli_init's word */
    uint64_t calls[OS_SIM_CALLS];
    struct os_sim_fault_slot faults[OS_SIM_FAULTS];
    struct os_counters counters;
    uint32_t schedule_len, schedule_pos;
    uint8_t schedule[OS_SIM_SCHEDULE_MAX];
#ifdef _WIN32
    SRWLOCK baton_lock;
    CONDITION_VARIABLE baton_turn;
#else
    pthread_mutex_t baton_lock;
    pthread_cond_t baton_turn;
#endif
    struct os_sim_thread threads[OS_SIM_SLOTS];
    struct os_sim_volume_state volumes[OS_SIM_VOLUMES];
    struct os_sim_node nodes[OS_SIM_NODES];
    uint64_t files_used;
    struct os_file files[OS_SIM_FILES_MAX];
    uint32_t dirs_used;
    struct os_dir dirs[OS_SIM_DIRS_MAX];
    uint32_t dir_cursor[OS_SIM_DIRS_MAX];
    uint32_t inflight_count, wake_tokens;
    os_io *inflight[OS_SIM_INFLIGHT];
    os_io *refused; /* requests the port could not take, chained through os_private */
    struct os_sim_reservation reservations[OS_SIM_RESERVATIONS];
    char scratch[2][OS_SIM_PATH];
};

extern struct os_sim_state os_sim;
extern thread_local uint32_t os_sim_self; /* slot + 1 of the calling thread; 0 outside the simulation */

/* Runtime. */
void os_sim_enter(void);
void os_sim_step(uint8_t kind, uint64_t arg, bool switch_point);
uint64_t os_sim_mix(uint64_t value);
uint64_t os_sim_random(void);
uint64_t os_sim_deadline(uint32_t timeout_ms);
/* Counts one call of call_class. Returns the fault armed for it, or nullptr; for a crash, it crashes before it
 * returns. */
const struct os_sim_fault_slot *os_sim_fault_take(uint32_t call_class);
/* The status that a fault makes the call return: CN_OK for no fault and for faults that the caller applies itself. */
cn_status os_sim_fault_status(const struct os_sim_fault_slot *fault);
/* The kind of a fault that the caller applies itself: OS_SIM_NO_FAULT for no fault and for a crash. */
uint8_t os_sim_fault_kind(const struct os_sim_fault_slot *fault);
cn_status os_sim_error(struct base_error *error, cn_status code, const char *utf8_path);
/* Writes message to standard error and traps. */
[[noreturn]] void os_sim_trap(const char *message);

/* Scheduler: only the baton holder touches the state. */
void os_sim_preempt(void);
/* Traps when the calling thread holds a latch, because it must not wait for I/O or park. */
void os_sim_no_latch(void);
/* Readies the baton's lock and condition on a zeroed state. */
void os_sim_baton_init(void);
/* Blocks the calling thread until os_sim_wake or the deadline; false on timeout. */
bool os_sim_block(uint8_t wait, const void *key, uint64_t deadline);
/* Makes the oldest thread waiting on (wait, key) runnable, or all of them. Returns the oldest, or OS_SIM_NONE. */
uint32_t os_sim_wake(uint8_t wait, const void *key, bool all);

/* Names. */
struct os_sim_found {
    uint32_t parent; /* the directory that holds, or would hold, the last component */
    uint32_t node;   /* OS_SIM_NONE when the last component does not exist */
    char leaf[OS_SIM_NAME];
};
/* How os_sim_walk treats a last component that exists; 0 follows a link there. */
enum : uint32_t {
    OS_SIM_WALK_NO_FOLLOW = 1, /* a link there is refused with CN_ERR_FILE_ACCESS_DENIED */
    OS_SIM_WALK_CREATE = 2,    /* found as it is, a link included, for the caller to refuse */
    OS_SIM_WALK_SWAP = 4,      /* a link to the volume root takes the name between the probe and the open */
};
cn_status os_sim_walk(const char *utf8_path, uint32_t mode, struct os_sim_found *found);
/* Checks a name for a directory-relative call. Unless listed is set, it must also be a name that a Win32 path reaches,
 * as a new name must. */
cn_status os_sim_name_check(const char *name, bool listed);
uint32_t os_sim_child(uint32_t dir, const char *name, size_t len);
cn_status os_sim_node_create(uint8_t kind, uint32_t parent, uint32_t volume, const char *name, uint32_t *out);
void os_sim_node_free(uint32_t node);
/* Writes dir's entries to disk: the names in it and the removals from it become durable. */
void os_sim_dir_flush(uint32_t dir);
/* Flushes every directory from that of node up to its volume root. */
void os_sim_make_durable(uint32_t node);
/* Takes node out of its directory. A durable name stays on disk until the directory is flushed. */
void os_sim_node_remove(uint32_t node);
void os_sim_identity(uint32_t node, os_file_id *out);
cn_status os_sim_canonical(uint32_t node, char *out, uint32_t cap);
/* The namespace half of a crash: names that were not made durable survive as policy says, and every handle dies. */
void os_sim_crash_names(uint32_t policy, uint64_t choice);

/* Files. */
enum : uint64_t {
    OS_SIM_FILE_MAX = ((uint64_t)1 << 44) - 65536
}; /* the largest NTFS file, measured on 4 KiB clusters */
/* Whether a transfer of len bytes at offset stays inside the largest file; the real layer refuses one that does not. */
static inline bool os_sim_in_range(uint64_t offset, uint32_t len)
{
    return offset <= OS_SIM_FILE_MAX && len <= OS_SIM_FILE_MAX - offset;
}
/* Creates (with create) or checks the file that found names, as an os_file_open or a directory-relative open asks. */
cn_status os_sim_file_place(struct os_sim_found *found, uint32_t flags, bool create);
cn_status os_sim_file_adopt(uint32_t node, uint32_t flags, bool renamable, os_file **out);
[[nodiscard]] bool os_sim_locked(const os_file *file, uint64_t offset, uint32_t bytes);
cn_status os_sim_file_write(uint32_t node, uint64_t offset, const void *src, uint32_t len);
/* Called when the last handle or request on node goes. */
void os_sim_file_release(uint32_t node);

/* Sector store: every version of every written 512-byte sector, durable or not. */
enum os_sim_settle : uint8_t { OS_SIM_SETTLE_ALL, OS_SIM_SETTLE_SOME, OS_SIM_SETTLE_DROP };
void os_sim_store_reset(void);
[[nodiscard]] cn_status os_sim_store_write(uint32_t node, uint64_t offset, const uint8_t *src, uint32_t len,
                                           uint64_t write_seq);
/* False when a sector in the range became unreadable at a crash. */
[[nodiscard]] bool os_sim_store_read(uint32_t node, uint64_t offset, uint8_t *dst, uint32_t len);
/* Marks each written sector of the range unreadable: every one, else by a seed coin, as a power cut can leave a sector
 * being written. */
void os_sim_store_spoil(uint32_t node, uint64_t offset, uint32_t len, bool every);
void os_sim_store_persist(uint32_t node, uint64_t offset, uint32_t len);
void os_sim_store_sync(uint32_t node, uint8_t settle);
void os_sim_store_truncate(uint32_t node, uint64_t size);
/* An unsynced shrink: sectors past size read as zeros, while their durable versions stay for a crash to bring back. */
[[nodiscard]] cn_status os_sim_store_shrink(uint32_t node, uint64_t size);
/* Runs after a crash has chosen the size of the file and whether its unsynced shrinks stay: what they hid goes away or
 * comes back. */
void os_sim_store_settle(uint32_t node, uint64_t size, bool shrinks_kept);
void os_sim_store_crash(uint32_t policy, uint64_t choice);

/* Frees what the reservations hold on the host, before a reset forgets them. */
void os_sim_mem_reset(void);
/* Address space for the store, outside the simulated process memory. */
void *os_sim_region_reserve(uint64_t bytes);
bool os_sim_region_commit(void *addr, uint64_t bytes);
void os_sim_region_decommit(void *addr, uint64_t bytes);

#endif
