/* os_sim.h: test controls for the simulated os layer, which implements os.h deterministically from one seed. */
#ifndef CN_OS_SIM_H
#define CN_OS_SIM_H

#include "os.h"

/* Classes of calls that faults count and target. The number of a call in its class starts at 1 after a reset. */
enum os_sim_call : uint32_t {
    OS_SIM_CALL_OPEN,  /* os_file_open, os_dir_open and the directory-relative opens and creates */
    OS_SIM_CALL_PROBE, /* os_path_identity, os_dir_entry_identity */
    OS_SIM_CALL_READ,  /* os_file_read_at and each submitted read */
    OS_SIM_CALL_WRITE, /* os_file_write_at and each submitted write */
    OS_SIM_CALL_SYNC,  /* file sync, durable creation, directory flush */
    OS_SIM_CALL_RESIZE,
    OS_SIM_CALL_NAME, /* the rename of os_dir_publish, os_dir_remove */
    OS_SIM_CALL_INFO, /* size, identity, canonical path, geometry, overwrite check, listing, memory, streams, thread
                         count (a failure gives 0), process cap (a failure leaves the cap unset) */
    OS_SIM_CALL_RESERVE,
    OS_SIM_CALL_COMMIT,
    OS_SIM_CALL_RANDOM,
    OS_SIM_CALL_THREAD,
    OS_SIM_CALL_PORT, /* os_io_submit, and each OS_DIRECT or OS_TEMP open: a failure is the completion port that
                         cannot be created or take the file, whose open then fails and removes what it created */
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
    OS_SIM_SYNC_DROP,    /* a sync returns the status; reads see the unsynced writes until the cache evicts them */
    OS_SIM_SYNC_LIE,     /* a sync returns CN_OK and makes nothing durable */
    OS_SIM_REPLACE,      /* after a probe, a new empty file takes the name; in an open's walk, a link to the root;
                            never a name an open handle holds, as no handle shares deletion */
};

/* Which unsynced writes and names survive a crash. */
enum os_sim_crash_policy : uint32_t {
    OS_SIM_CRASH_LOSE,   /* only what was synced */
    OS_SIM_CRASH_KEEP,   /* everything, also writes still in flight */
    OS_SIM_CRASH_PREFIX, /* the first choice unsynced writes in write order */
    OS_SIM_CRASH_RANDOM, /* a subset chosen by choice per write and atomic sector, so writes tear */
};

/* Or-ed into a policy: each sector that a write in flight was writing may read back as CN_ERR_IO, decided by a coin
 * toss from the seed. */
enum : uint32_t { OS_SIM_CRASH_UNREADABLE = 1u << 8 };

/* Zero fields give a local volume with 512-byte logical and physical sectors. */
struct os_sim_volume {
    uint32_t logical_sector;
    /* Also the unit a crash never tears. */
    uint32_t physical_sector;
    /* A walk onto it gives CN_ERR_NOT_LOCAL. */
    bool remote;
    uint32_t drive_type;
    /* OS_DIRECT opens fall back to buffered I/O. */
    bool direct_refused;
    /* os_file_overwrite_ok is false, and a full disk refuses writes in place too. */
    bool overwrite_unsafe;
    bool volatile_cache;
};

/* Starts a run: only volume C:, no faults, with clock, trace and files empty, and with entropy and schedule from seed.
 * The caller becomes the host thread, and every thread from os_thread_start must have been joined. The process starts
 * with 1.2 MiB plus a seeded 0 to 1 MiB of private bytes, for the runtime and image that a real process holds. These
 * count against its cap. */
void os_sim_reset(uint64_t seed);
/* What os_machine reports. */
enum : uint64_t { OS_SIM_MACHINE_BYTES = 16ull << 30, OS_SIM_MACHINE_CORES = 8 };
/* Another copy of the engine holds the runtime mark of the process, so os_runtime_claim refuses. */
void os_sim_runtime_claimed_elsewhere(void);
/* os_process_id answers as in a child forked from this process (true), or as in the parent again (false). The memory is
 * the parent's, as a fork's copy is. */
void os_sim_fork_child(bool child);
/* A console interrupt, such as Ctrl+C: adds 1 to the word that os_cli_init took. */
void os_sim_interrupt(void);

/* Arms fault for call number nth of call_class, and for every later one when and_later is set. At most 16 can be armed.
 * A fault without and_later frees its slot when it fires. */
void os_sim_fail_nth(uint32_t call_class, uint64_t nth, enum os_sim_fault fault, cn_status status, bool and_later);
/* Disarms every armed fault and crash that has not fired. */
void os_sim_fail_clear(void);

/* Crashes now: the disk keeps what policy and choice select. Open files and directories then fail with CN_ERR_IO, and
 * requests in flight complete with CN_ERR_IO. */
void os_sim_crash(uint32_t policy, uint64_t choice);

/* Crashes when call number nth of call_class starts; that call fails with CN_ERR_IO. */
void os_sim_crash_at(uint32_t call_class, uint64_t nth, uint32_t policy, uint64_t choice);

/* Decisions for the next n points where another thread could run (copied, n at most 4,096): 0 runs on, k switches
 * to the k-th other runnable thread. Afterwards a thread runs until it blocks. Without a schedule the seed decides.
 * As on an SRW lock, an unlock hands the mutex to nobody: the woken waiter retries, and the next switch point decides
 * whether it, the unlocker or a newcomer takes it first. */
void os_sim_schedule(const uint8_t *switch_points, uint32_t n);

/* A run traps after steps os calls (default 2^32), the deterministic limit. As a guard against hangs only, and not
 * decided by the seed, it also traps when the running thread makes no os call for stall_ms of real time while
 * another simulated thread waits (default 600,000; 0 turns the guard off). */
void os_sim_budget(uint64_t steps, uint32_t stall_ms);

uint64_t os_sim_trace_hash(void);
uint64_t os_sim_calls(uint32_t call_class);
uint64_t os_sim_clock_reads(void); /* os_now_monotonic_ns calls since the reset */

/* CN_ERR_FILE_EXISTS if the letter already has a volume, CN_ERR_ARGUMENT for a bad letter or sector size. */
cn_status os_sim_volume_add(char letter, const struct os_sim_volume *config);
/* Path walks that entered the volume. */
uint64_t os_sim_volume_walks(char letter);

/* Makes a link at utf8_path to target (absolute, rooted at the link's volume, or relative to the link's directory),
 * durable at once. */
cn_status os_sim_link(const char *utf8_path, const char *target);

/* Growth past this total file size fails with CN_ERR_DISK_FULL, and so do creates and renames once it is reached. */
void os_sim_disk_limit(uint64_t bytes);
/* The largest size os_file_resize was asked for on a file not opened OS_TEMP since the reset, refused or not. */
uint64_t os_sim_resize_peak(void);
/* Every written sector of the range reads as CN_ERR_IO, as a bad sector does, until a write covers it whole. */
void os_sim_unreadable(const os_file *file, uint64_t offset, uint32_t len);

#endif
