/* The simulated machine: reset, seeded randomness, trace, faults, clock, entropy, process and standard streams. */
#include "os_sim_internal.h"

struct os_sim_state os_sim;
thread_local uint32_t os_sim_self;

enum : uint64_t {
    OS_SIM_TICK_NS = 1000,
    OS_SIM_EPOCH_NS = 1767225600000000000, /* 2026-01-01 UTC */
    OS_SIM_GOLDEN = 0x9E3779B97F4A7C15,
    OS_SIM_NS_PER_MS = 1000000,
    OS_SIM_STEP_BUDGET = (uint64_t)1 << 32,
    OS_SIM_PAGE = 4096,
    OS_SIM_PROCESS_PAGES = 308,       /* 1.2 MiB: the C runtime and image a real process holds before the engine */
    OS_SIM_PROCESS_EXTRA_PAGES = 256, /* up to 1 MiB more, from the seed */
    OS_SIM_WALL_JUMP_NS = 3600000000000,
};

enum : uint32_t { OS_SIM_STALL_MS = 600000 };

uint64_t os_sim_mix(uint64_t value)
{
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9;
    value ^= value >> 27;
    value *= 0x94D049BB133111EB;
    return value ^ (value >> 31);
}

uint64_t os_sim_random(void)
{
    os_sim.rng += OS_SIM_GOLDEN;
    return os_sim_mix(os_sim.rng);
}

uint64_t os_sim_deadline(uint32_t timeout_ms)
{
    return timeout_ms == INFINITE ? UINT64_MAX : os_sim.clock_ns + (uint64_t)timeout_ms * OS_SIM_NS_PER_MS;
}

void os_sim_reset(uint64_t seed)
{
    if (os_sim.ready)
        for (uint32_t i = 1; i < OS_SIM_SLOTS; i++) CN_ASSERT(os_sim.threads[i].handle == nullptr);
    memset(&os_sim, 0, sizeof(os_sim));
    os_sim_store_reset();
    os_sim.rng = seed;
    os_sim.pid = 1000 + (uint32_t)(os_sim_mix(seed) % 60000);
    // A real process cap counts these private bytes too, so a cap only the engine's commits fit under fails.
    uint64_t extra_pages = os_sim_mix(seed + 1) % (OS_SIM_PROCESS_EXTRA_PAGES + 1);
    os_sim.committed = (OS_SIM_PROCESS_PAGES + extra_pages) * OS_SIM_PAGE;
    os_sim.peak = os_sim.committed;
    os_sim.disk_limit = UINT64_MAX;
    os_sim.step_budget = OS_SIM_STEP_BUDGET;
    os_sim.stall_ms = OS_SIM_STALL_MS;
    os_sim.threads[0].state = OS_SIM_RUNNABLE;
    os_sim_self = 1;
    os_sim.ready = true;
    const struct os_sim_volume local = {0};
    cn_status added = os_sim_volume_add('C', &local);
    CN_ASSERT(added == CN_OK);
}

void os_sim_enter(void)
{
    // Tests that never reset run on a machine seeded with 0, entered by their first os call.
    if (!os_sim.ready) os_sim_reset(0);
    CN_ASSERT(os_sim_self != 0);
}

void os_sim_step(uint8_t kind, uint64_t arg, bool switch_point)
{
    os_sim_enter();
    if (kind < OS_SIM_KIND_UNCOUNTED) os_sim.counters.calls[kind]++;
    os_sim.clock_ns += OS_SIM_TICK_NS;
    os_sim.trace_count++;
    atomic_store_explicit(&os_sim.heartbeat, os_sim.trace_count, memory_order_relaxed);
    if (os_sim.trace_count > os_sim.step_budget) os_sim_trap("the run made more os calls than its step budget");
    os_sim.trace_hash = os_sim_mix(os_sim.trace_hash ^ (kind | (uint64_t)os_sim_self << 8 | os_sim.trace_count << 20));
    os_sim.trace_hash = os_sim_mix(os_sim.trace_hash ^ arg);
    if (switch_point) os_sim_preempt();
}

static void os_sim_arm(const struct os_sim_fault_slot *fault)
{
    os_sim_enter();
    CN_ASSERT(fault->call_class < OS_SIM_CALLS && fault->nth >= 1);
    for (uint32_t i = 0; i < OS_SIM_FAULTS; i++) {
        if (os_sim.faults[i].armed) continue;
        os_sim.faults[i] = *fault;
        os_sim.faults[i].armed = true;
        return;
    }
    CN_ASSERT(false); // more armed faults than the table holds
}

void os_sim_fail_nth(uint32_t call_class, uint64_t nth, enum os_sim_fault fault, cn_status status, bool and_later)
{
    os_sim_arm(&(struct os_sim_fault_slot){
        .call_class = call_class, .nth = nth, .fault = fault, .status = status, .and_later = and_later});
}

void os_sim_fail_clear(void)
{
    os_sim_enter();
    for (uint32_t i = 0; i < OS_SIM_FAULTS; i++) os_sim.faults[i].armed = false;
}

void os_sim_crash_at(uint32_t call_class, uint64_t nth, uint32_t policy, uint64_t choice)
{
    os_sim_arm(&(struct os_sim_fault_slot){
        .call_class = call_class, .nth = nth, .policy = policy, .choice = choice, .crash = true});
}

const struct os_sim_fault_slot *os_sim_fault_take(uint32_t call_class)
{
    uint64_t number = ++os_sim.calls[call_class];
    for (uint32_t i = 0; i < OS_SIM_FAULTS; i++) {
        struct os_sim_fault_slot *fault = &os_sim.faults[i];
        if (!fault->armed || fault->call_class != call_class) continue;
        if (number != fault->nth && !(fault->and_later && number > fault->nth)) continue;
        // A fired one-shot fault frees its slot; the caller reads it before anything can arm another.
        if (!fault->and_later) fault->armed = false;
        if (fault->crash) os_sim_crash(fault->policy, fault->choice);
        return fault;
    }
    return nullptr;
}

cn_status os_sim_fault_status(const struct os_sim_fault_slot *fault)
{
    if (fault == nullptr) return CN_OK;
    if (fault->crash) return CN_ERR_IO;
    return fault->fault == OS_SIM_FAIL ? fault->status : CN_OK;
}

uint8_t os_sim_fault_kind(const struct os_sim_fault_slot *fault)
{
    return fault == nullptr || fault->crash ? OS_SIM_NO_FAULT : fault->fault;
}

cn_status os_sim_error(struct base_error *error, cn_status code, const char *utf8_path)
{
    base_error_set(error, code, 0, utf8_path);
    return code;
}

void os_sim_trap(const char *message)
{
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    DWORD written = 0;
    // Best effort: the trap comes whether or not standard error takes the message.
    (void)WriteFile(err, "os_sim: ", 8, &written, nullptr);
    (void)WriteFile(err, message, (DWORD)strlen(message), &written, nullptr);
    (void)WriteFile(err, "\n", 1, &written, nullptr);
    __builtin_trap();
}

void os_sim_budget(uint64_t steps, uint32_t stall_ms)
{
    os_sim_enter();
    os_sim.step_budget = steps;
    os_sim.stall_ms = stall_ms;
}

void os_sim_schedule(const uint8_t *switch_points, uint32_t n)
{
    os_sim_enter();
    CN_ASSERT(n <= OS_SIM_SCHEDULE_MAX);
    if (n != 0) memcpy(os_sim.schedule, switch_points, n);
    os_sim.schedule_len = n;
    os_sim.schedule_pos = 0;
    os_sim.scripted = true;
}

uint64_t os_sim_trace_hash(void)
{
    os_sim_enter();
    return os_sim.trace_hash;
}

uint64_t os_sim_clock_reads(void)
{
    os_sim_enter();
    return os_sim.clock_reads;
}

uint64_t os_sim_calls(uint32_t call_class)
{
    os_sim_enter();
    CN_ASSERT(call_class < OS_SIM_CALLS);
    return os_sim.calls[call_class];
}

void os_sim_disk_limit(uint64_t bytes)
{
    os_sim_enter();
    os_sim.disk_limit = bytes;
}

void os_counter_lock_wait(enum os_lock_rank rank, uint64_t nanoseconds)
{
    os_sim_enter();
    CN_ASSERT(rank >= 1 && rank <= OS_SIM_RANKS);
    os_sim.counters.lock_waits[rank - 1]++;
    os_sim.counters.lock_wait_ns[rank - 1] += nanoseconds;
}

void os_counters_read(struct os_counters *sum)
{
    os_sim_step(OS_SIM_KIND_UNCOUNTED, 0, false);
    *sum = os_sim.counters;
}

uint64_t os_now_monotonic_ns(void)
{
    // A switch point: code that times a latch or a spin then races with the others.
    os_sim_step(OS_SIM_KIND_UNCOUNTED, 0, true);
    os_sim.clock_reads++;
    return os_sim.clock_ns;
}

uint64_t os_now_wall_ns(void)
{
    os_sim_step(OS_SIM_KIND_UNCOUNTED, 0, false);
    // The wall clock is set now and then, by up to an hour either way, as time sync and users set a real one.
    if (os_sim_random() % 64 == 0) {
        uint64_t jump = os_sim_random() % OS_SIM_WALL_JUMP_NS;
        os_sim.wall_offset += os_sim_random() % 2 == 0 ? jump : -jump;
    }
    return OS_SIM_EPOCH_NS + os_sim.clock_ns + os_sim.wall_offset;
}

cn_status os_random(void *buf, uint32_t len)
{
    os_sim_step(OS_SIM_KIND_OTHER, len, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_RANDOM)));
    uint8_t *bytes = buf;
    for (uint32_t at = 0; at < len; at += 8) {
        uint64_t word = os_sim_random();
        uint32_t piece = len - at < 8 ? len - at : 8;
        memcpy(bytes + at, &word, piece);
    }
    return CN_OK;
}

uint32_t os_process_id(void)
{
    os_sim_step(OS_SIM_KIND_OTHER, 0, false);
    return os_sim.pid;
}

cn_status os_process_memory(uint64_t *private_bytes, uint64_t *peak_bytes)
{
    *private_bytes = 0;
    *peak_bytes = 0;
    os_sim_step(OS_SIM_KIND_OTHER, 0, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    *private_bytes = os_sim.committed;
    *peak_bytes = os_sim.peak;
    return CN_OK;
}

cn_status os_process_cap_set(uint64_t bytes)
{
    os_sim_step(OS_SIM_KIND_OTHER, bytes, true);
    if (os_sim.cap_taken) return CN_ERR_ARGUMENT;                     // the real job object can only be set once
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO))); // no job object; the cap stays free
    os_sim.cap_taken = true;
    os_sim.cap = bytes;
    return CN_OK;
}

cn_status os_runtime_claim(void)
{
    os_sim_step(OS_SIM_KIND_OTHER, 0, true);
    if (os_sim.claimed) return CN_OK;
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    if (os_sim.claimed_elsewhere) return CN_ERR_RUNTIME_MISMATCH;
    os_sim.claimed = true;
    return CN_OK;
}

void os_runtime_release(void)
{
    os_sim.claimed = false;
}

void os_sim_runtime_claimed_elsewhere(void)
{
    os_sim.claimed_elsewhere = true;
}

void os_sim_fork_child(bool child)
{
    os_sim_enter();
    // A parent's id is below 61,000; its child's is the same id with the top bit set.
    if (((os_sim.pid >> 31) != 0) != child) os_sim.pid ^= 1u << 31;
}

cn_status os_process_cap_get(uint64_t *bytes)
{
    *bytes = 0;
    os_sim_step(OS_SIM_KIND_OTHER, 0, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    if (!os_sim.cap_taken) return CN_ERR_NOT_FOUND;
    *bytes = os_sim.cap;
    return CN_OK;
}

cn_status os_machine(uint64_t *physical_bytes, uint32_t *physical_cores)
{
    *physical_bytes = 0;
    *physical_cores = 0;
    os_sim_step(OS_SIM_KIND_OTHER, 0, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    *physical_bytes = OS_SIM_MACHINE_BYTES;
    *physical_cores = OS_SIM_MACHINE_CORES;
    return CN_OK;
}

cn_status os_std_write(uint8_t stream, const void *buf, uint32_t len)
{
    os_sim_step(OS_SIM_KIND_WRITE, len, true);
    CN_ASSERT(stream == 1 || stream == 2);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    uint32_t *used = &os_sim.std_used[stream - 1];
    uint32_t room = OS_SIM_STD_BYTES - *used;
    uint32_t piece = len < room ? len : room;
    if (piece != 0) memcpy(os_sim.std_out[stream - 1] + *used, buf, piece);
    *used += piece;
    return CN_OK;
}

cn_status os_std_read(void *buf, uint32_t cap, uint32_t *n)
{
    *n = 0;
    os_sim_step(OS_SIM_KIND_READ, cap, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    uint32_t left = os_sim.std_in_len - os_sim.std_in_pos;
    uint32_t piece = cap < left ? cap : left;
    if (piece != 0) memcpy(buf, os_sim.std_in + os_sim.std_in_pos, piece);
    os_sim.std_in_pos += piece;
    *n = piece;
    return CN_OK;
}

bool os_std_is_terminal(uint8_t stream)
{
    os_sim_step(OS_SIM_KIND_OTHER, stream, false);
    return false;
}

cn_status os_term_raw(bool enabled)
{
    os_sim_step(OS_SIM_KIND_OTHER, enabled, false);
    return CN_ERR_UNSUPPORTED; // simulated streams are pipes, never a terminal
}

void os_sim_std_input(const uint8_t *bytes, uint32_t len)
{
    os_sim_enter();
    os_sim.std_in = bytes;
    os_sim.std_in_len = len;
    os_sim.std_in_pos = 0;
}

uint32_t os_sim_std_output(uint8_t stream, const uint8_t **bytes)
{
    os_sim_enter();
    CN_ASSERT(stream == 1 || stream == 2);
    *bytes = os_sim.std_out[stream - 1];
    return os_sim.std_used[stream - 1];
}

cn_status os_cli_init(_Atomic uint32_t *interrupts)
{
    os_sim_step(OS_SIM_KIND_OTHER, 0, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    os_sim.interrupts = interrupts;
    return CN_OK;
}

void os_sim_interrupt(void)
{
    CN_ASSERT(os_sim.interrupts != nullptr);
    atomic_fetch_add_explicit(os_sim.interrupts, 1, memory_order_release);
}

cn_status os_state_dir(char *out, uint32_t cap)
{
    static const char path[] = "C:\\constellation";
    if (cap < sizeof(path)) return CN_ERR_ARGUMENT;
    out[0] = 0;
    os_dir *root = nullptr, *made = nullptr;
    CN_TRY(os_dir_open("C:\\", &root, nullptr));
    cn_status status = os_dir_create_dir(root, "constellation", &made, nullptr);
    os_dir_close(root);
    if (status == CN_OK) os_dir_close(made);
    if (status != CN_OK && status != CN_ERR_FILE_EXISTS) return status;
    memcpy(out, path, sizeof(path));
    return CN_OK;
}
