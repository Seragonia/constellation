/* os_sim.h — test controls of the simulated os layer, which implements os.h deterministically from one seed. */
#ifndef CN_OS_SIM_H
#define CN_OS_SIM_H

#include "os.h"

/* Classes of calls that faults count and target. A call's number in its class starts at 1 after a reset. */
enum os_sim_call : uint32_t {
    OS_SIM_CALL_OPEN,  /* os_file_open, os_dir_open and the directory-relative opens and creates */
    OS_SIM_CALL_PROBE, /* os_path_identity, os_dir_entry_identity */
    OS_SIM_CALL_READ,  /* os_file_read_at and each submitted read */
    OS_SIM_CALL_WRITE, /* os_file_write_at and each submitted write */
    OS_SIM_CALL_SYNC,  /* os_file_sync, os_file_create_durable */
    OS_SIM_CALL_RESIZE,
    OS_SIM_CALL_NAME, /* os_dir_publish, os_dir_remove */
    OS_SIM_CALL_INFO, /* size, identity, canonical path, geometry, overwrite check, listing, memory, streams */
    OS_SIM_CALL_RESERVE,
    OS_SIM_CALL_COMMIT,
    OS_SIM_CALL_RANDOM,
    OS_SIM_CALL_THREAD,
    OS_SIM_CALLS,
};

enum os_sim_fault : uint8_t {
    OS_SIM_FAIL,         /* the call returns the status */
    OS_SIM_SHORT,        /* a transfer moves half its bytes, rounded down to 512 */
    OS_SIM_ZERO,         /* a transfer moves no byte */
    OS_SIM_FLIP,         /* a read returns one bit flipped */
    OS_SIM_LOST,         /* a write reports success and changes nothing */
    OS_SIM_MISDIRECT,    /* a write lands one length past its offset */
    OS_SIM_SYNC_PARTIAL, /* a sync makes some unsynced sectors durable, then returns the status */
    OS_SIM_SYNC_DROP,    /* a sync discards the file's unsynced writes, then returns the status */
    OS_SIM_SYNC_LIE,     /* a sync returns CN_OK and makes nothing durable */
    OS_SIM_REPLACE,      /* after a probe, a new empty file takes the probed name */
};

/* Which unsynced writes and names survive a crash. */
enum os_sim_crash_policy : uint32_t {
    OS_SIM_CRASH_LOSE,   /* only what was synced */
    OS_SIM_CRASH_KEEP,   /* everything, also writes still in flight */
    OS_SIM_CRASH_PREFIX, /* the first choice unsynced writes in write order */
    OS_SIM_CRASH_RANDOM, /* a subset chosen by choice per write and atomic sector, so writes tear */
};

/* Zero fields give a local volume with 512-byte logical and 4,096-byte physical sectors. */
struct os_sim_volume {
    uint32_t logical_sector;
    uint32_t physical_sector; /* also the unit a crash never tears */
    bool remote;              /* a walk onto it gives CN_ERR_NOT_LOCAL */
    bool direct_refused;      /* OS_DIRECT opens fall back to buffered I/O */
    bool overwrite_unsafe;    /* os_file_overwrite_ok is false and a full disk refuses writes in place too */
};

/* Starts a run: only volume C:, no faults, clock, trace and files empty, entropy and schedule from seed. The caller
 * becomes the host thread; every thread from os_thread_start must have been joined. */
void os_sim_reset(uint64_t seed);

/* Arms fault for call number nth of call_class, and for every later one when and_later. At most 16 armed. */
void os_sim_fail_nth(uint32_t call_class, uint64_t nth, enum os_sim_fault fault, cn_status status, bool and_later);

/* Crashes now: the disk keeps what policy and choice select; open files and directories then fail with CN_ERR_IO,
 * and requests in flight complete with CN_ERR_IO. */
void os_sim_crash(uint32_t policy, uint64_t choice);

/* Crashes when call number nth of call_class starts; that call fails with CN_ERR_IO. */
void os_sim_crash_at(uint32_t call_class, uint64_t nth, uint32_t policy, uint64_t choice);

/* Decisions for the next n points where another thread could run (copied, n at most 4,096): 0 runs on, k switches
 * to the k-th other runnable thread. Afterwards a thread runs until it blocks. Without a schedule the seed decides. */
/* A run traps after steps os calls, and when the running thread makes no os call for stall_ms of real time while
 * another simulated thread waits: a loop without an os call never lets the others run. Defaults 2^32 and 10,000. */
void os_sim_budget(uint64_t steps, uint32_t stall_ms);

void os_sim_schedule(const uint8_t *switch_points, uint32_t n);

uint64_t os_sim_trace_hash(void);
uint64_t os_sim_calls(uint32_t call_class);

/* CN_ERR_FILE_EXISTS if the letter has a volume, CN_ERR_ARGUMENT for a bad letter or sector size. */
cn_status os_sim_volume_add(char letter, const struct os_sim_volume *config);
uint64_t os_sim_volume_walks(char letter); /* path walks that entered the volume */

/* A link at utf8_path to target (absolute, or relative to the link's directory), durable at once. */
cn_status os_sim_link(const char *utf8_path, const char *target);

/* Growth past this total file size fails with CN_ERR_DISK_FULL. */
void os_sim_disk_limit(uint64_t bytes);

void os_sim_std_input(const uint8_t *bytes, uint32_t len);         /* borrowed until read */
uint32_t os_sim_std_output(uint8_t stream, const uint8_t **bytes); /* the first 65,536 bytes written */

#endif
