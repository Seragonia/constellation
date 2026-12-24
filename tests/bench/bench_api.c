/* Benchmark through the public C API: loads N persons, 1,000 companies, 10 x N KNOWS relationships (10 random targets
 * per person) and one WORKS_AT per person, writes the same data as CSV for the other engines, then times read queries
 * and writes. Not a test: run by hand, see docs/bench/comparison.md.
 *
 *   bench_api DB N MEMORY_MIB [--threads T] [--txn STATEMENTS] [--budget SECONDS] [--skip QUERY] [--only QUERY]
 *             [--csv DIR] [--load copy|statements] [--profile] [--no-load] [--writes]
 *
 * Nodes are addressed by the engine's own ids, kept here.
 * --writes runs the write statements after the reads and changes the database. --profile samples every thread's stack
 * once a millisecond and prints the functions seen most, per phase; it needs a PDB (the release preset with
 * -DCN_PROFILE=ON). --budget is the time after which the warm pass of a read query stops repeating it (120 s). */
#include "constellation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <dbghelp.h>
#include <timeapi.h>
#include <tlhelp32.h>

enum : uint32_t {
    DEGREE = 10,
    STARTS = 1000,
    PATH_STARTS = 100,
    PAIRS = 20,
    PROP_LOOKUPS = 20,
    COMPANIES = 1000,
    QUERY_SECONDS = 300,
    WRITE_TXN = 1000,
    WRITE_AUTO = 200,
    BULK_REPS = 3,
    PHASES_MAX = 256,
    FRAMES_MAX = 40,
    SAMPLES_MAX = 1u << 21,
    THREADS_MAX = 128,
    TOP = 14,
};

static cn_error error;
static cn_conn conn;
static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t txn_statements = 10000;
static double budget_seconds = 120;
static bool profile;
static const char *skip;
static bool use_copy = true;

static uint64_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static double now(void)
{
    LARGE_INTEGER ticks, per_second;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&per_second);
    return (double)ticks.QuadPart / (double)per_second.QuadPart;
}

[[noreturn]] static void die(const char *what, cn_status status)
{
    fprintf(stderr, "%s: error %u: %s\n", what, status, cn_error_message(&error));
    exit(1);
}

/* The sampler: it suspends each other thread, unwinds its stack, then resumes it. */
struct sample {
    uint8_t phase, depth;
    uint64_t pc[FRAMES_MAX];
};
static struct sample *samples;
static volatile LONG sample_count, sampling, phase_now;
static const char *phase_name[PHASES_MAX];
static HANDLE sampled[THREADS_MAX];
static uint32_t sampled_count;

static DWORD WINAPI sampler_main(LPVOID)
{
    HANDLE self = GetCurrentProcess();
    while (sampling) {
        for (uint32_t i = 0; i < sampled_count && sample_count < (LONG)SAMPLES_MAX; i++) {
            CONTEXT context = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
            if (SuspendThread(sampled[i]) == (DWORD)-1) continue;
            if (GetThreadContext(sampled[i], &context)) {
                struct sample *one = &samples[sample_count];
                one->phase = (uint8_t)phase_now;
                one->depth = 1;
                one->pc[0] = context.Rip;
                // The unwind tables give every caller, with or without frame pointers. A function that has no entry is
                // a leaf, whose return address is on top of its stack.
                while (one->depth < FRAMES_MAX) {
                    DWORD64 image = 0, establisher = 0;
                    void *handler = nullptr;
                    PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &image, nullptr);
                    if (function != nullptr) {
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, context.Rip, function, &context, &handler,
                                         &establisher, nullptr);
                    } else if (ReadProcessMemory(self, (const void *)context.Rsp, &context.Rip, 8, nullptr)) {
                        context.Rsp += 8;
                    } else {
                        break;
                    }
                    if (context.Rip == 0) break;
                    one->pc[one->depth++] = context.Rip;
                }
                sample_count++;
            }
            ResumeThread(sampled[i]);
        }
        Sleep(1);
    }
    return 0;
}

/* Every thread that exists now: the caller's, which compiles the statements, and the engine's workers. */
static void sampler_start(void)
{
    if (samples == nullptr) samples = malloc(sizeof(struct sample) * SAMPLES_MAX);
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry = {.dwSize = sizeof entry};
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
        if (entry.th32OwnerProcessID == GetCurrentProcessId() && sampled_count < THREADS_MAX) {
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                                       entry.th32ThreadID);
            if (thread != nullptr) sampled[sampled_count++] = thread;
        }
    CloseHandle(snapshot);
    sampling = 1;
    timeBeginPeriod(1);
    DWORD id = 0;
    HANDLE thread = CreateThread(nullptr, 0, sampler_main, nullptr, CREATE_SUSPENDED, &id);
    // The sampler never samples itself, because it wasn't in the snapshot.
    ResumeThread(thread);
}

struct symbol_count {
    uint64_t address;
    uint32_t self, total;
    char name[96];
};

static int by_total(const void *lhs, const void *rhs)
{
    return (int)((const struct symbol_count *)rhs)->total - (int)((const struct symbol_count *)lhs)->total;
}

static int by_self(const void *lhs, const void *rhs)
{
    return (int)((const struct symbol_count *)rhs)->self - (int)((const struct symbol_count *)lhs)->self;
}

/* Per phase: the functions with the most samples as the running function (self) and anywhere on the stack (total).
 * Samples whose running function is a wait in the system are counted apart, as idle. */
static void sampler_report(void)
{
    enum : uint32_t { SYMBOLS_MAX = 4096 };
    sampling = 0;
    Sleep(20);
    HANDLE self = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(self, nullptr, TRUE);
    static struct symbol_count table[SYMBOLS_MAX];
    static struct {
        uint32_t callee, caller, count;
    } calls[SYMBOLS_MAX];
    for (uint32_t phase = 0; phase < PHASES_MAX; phase++) {
        uint32_t n_symbols = 0, n_samples = 0, idle = 0, n_calls = 0;
        for (LONG s = 0; s < sample_count; s++) {
            const struct sample *one = &samples[s];
            if (one->phase != phase) continue;
            uint32_t seen[FRAMES_MAX], n_seen = 0;
            bool waits = false;
            for (uint32_t f = 0; f < one->depth; f++) {
                union {
                    SYMBOL_INFO info;
                    char room[sizeof(SYMBOL_INFO) + 96];
                } symbol = {.info = {.SizeOfStruct = sizeof(SYMBOL_INFO), .MaxNameLen = 95}};
                DWORD64 displacement = 0;
                uint64_t address = one->pc[f];
                const char *name = "?";
                if (SymFromAddr(self, address, &displacement, &symbol.info)) {
                    address = symbol.info.Address;
                    name = symbol.info.Name;
                }
                if (f == 0 && (strncmp(name, "NtWait", 6) == 0 || strncmp(name, "ZwWait", 6) == 0 ||
                               strncmp(name, "NtRemoveIoCompletion", 20) == 0 || strncmp(name, "NtDelay", 7) == 0)) {
                    waits = true;
                    break;
                }
                uint32_t at = 0;
                while (at < n_symbols && table[at].address != address) at++;
                if (at == SYMBOLS_MAX) continue;
                if (at == n_symbols) {
                    table[n_symbols++] = (struct symbol_count){.address = address};
                    snprintf(table[at].name, sizeof table[at].name, "%s", name);
                }
                if (f == 0) table[at].self++;
                if (f == 1) {
                    uint32_t c = 0;
                    while (c < n_calls && (calls[c].callee != seen[0] || calls[c].caller != at)) c++;
                    if (c < SYMBOLS_MAX && c == n_calls) calls[n_calls++] = (typeof(calls[0])){seen[0], at, 0};
                    if (c < SYMBOLS_MAX) calls[c].count++;
                }
                bool counted = false;
                for (uint32_t k = 0; k < n_seen; k++) counted |= seen[k] == at;
                if (!counted) {
                    seen[n_seen++] = at;
                    table[at].total++;
                }
            }
            idle += waits;
            n_samples += !waits;
        }
        if (n_samples + idle == 0) continue;
        printf("PROFILE\t%s\tbusy samples %u\twaiting samples %u\n", phase_name[phase], n_samples, idle);
        if (n_samples == 0) continue;
        // The callers of the top functions are found by address, because sorting the table moves the entries that the
        // calls point at.
        static uint64_t address[SYMBOLS_MAX];
        for (uint32_t i = 0; i < n_symbols; i++) address[i] = table[i].address;
        qsort(table, n_symbols, sizeof table[0], by_self);
        for (uint32_t i = 0; i < TOP && i < n_symbols && table[i].self != 0; i++) {
            printf("  self\t%5.1f%%\t%s\n", 100.0 * table[i].self / n_samples, table[i].name);
            for (uint32_t c = 0; i < 5 && c < n_calls; c++) {
                if (address[calls[c].callee] != table[i].address || 20 * calls[c].count < table[i].self) continue;
                for (uint32_t k = 0; k < n_symbols; k++)
                    if (table[k].address == address[calls[c].caller])
                        printf("    from\t%5.1f%%\t%s\n", 100.0 * calls[c].count / n_samples, table[k].name);
            }
        }
        qsort(table, n_symbols, sizeof table[0], by_total);
        for (uint32_t i = 0; i < 2 * TOP && i < n_symbols; i++)
            printf("  total\t%5.1f%%\t%s\n", 100.0 * table[i].total / n_samples, table[i].name);
    }
}

static void phase(const char *name)
{
    LONG next = phase_now + 1;
    if (next < (LONG)PHASES_MAX) {
        phase_name[next] = name;
        phase_now = next;
    }
}

static void bind_int(cn_stmt stmt, const char *name, int64_t value)
{
    const cn_value bound = {.type = CN_TYPE_INT64, .u.i64 = value};
    cn_status status = cn_bind_value(stmt, name, strlen(name), &bound);
    if (status != CN_OK) die(name, status);
}

static void begin(void)
{
    cn_status status = cn_begin(conn, 0, &error);
    if (status != CN_OK) die("begin", status);
}

static void commit(void)
{
    cn_status status = cn_commit(conn, nullptr, &error);
    if (status != CN_OK) die("commit", status);
}

static cn_db open_db(const char *path, uint64_t memory_mib, uint32_t threads)
{
    cn_db database;
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = memory_mib << 20,
                               .threads = threads,
                               .limit_scope = CN_LIMIT_ENGINE,
                               .file_access = use_copy ? CN_FS_GRANTED_ONLY : CN_FS_NONE};
    cn_status status = cn_open(path, strlen(path), &options, &database, &error);
    if (status != CN_OK) die("open", status);
    status = cn_connect(database, &conn, &error);
    if (status != CN_OK) die("connect", status);
    return database;
}

static FILE *csv_open(const char *dir, const char *name)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *file = fopen(path, "wb");
    if (file == nullptr) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(1);
    }
    return file;
}

/* The test hooks of the api: the delta and its cap, and the file's pages with those free inside it. */
cn_status api_db_delta(cn_db handle, uint64_t *bytes, uint64_t *cap, uint64_t *tasks);
cn_status api_db_pages(cn_db handle, uint64_t *file_pages, uint64_t *free_pages);

static void census(cn_db database, const char *when)
{
    uint64_t delta = 0, cap = 0, tasks = 0, pages = 0, free_pages = 0;
    if (api_db_delta(database, &delta, &cap, &tasks) != CN_OK || api_db_pages(database, &pages, &free_pages) != CN_OK)
        return;
    printf("CENSUS\t%s\tfile\t%llu\tdelta\t%llu\tdelta_cap\t%llu\tfree\t%llu\tdrain_tasks\t%llu\n", when,
           (unsigned long long)pages * 4096, (unsigned long long)delta, (unsigned long long)cap,
           (unsigned long long)free_pages * 4096, (unsigned long long)tasks);
}
static uint64_t persons_n;
static uint64_t starts[STARTS][2];

static uint64_t pair_from(uint64_t k)
{
    return k % persons_n;
}

static uint64_t pair_to(uint64_t k)
{
    return (k * 37 + 11) % persons_n;
}

static void bind_text(cn_stmt stmt, const char *name, uint32_t type, const char *text, uint64_t len)
{
    cn_status status = cn_bind_text(stmt, name, strlen(name), type, text, len, &error);
    if (status != CN_OK) die(name, status);
}

static void bind_float(cn_stmt stmt, const char *name, double value)
{
    const cn_value bound = {.type = CN_TYPE_FLOAT64, .u.f64 = value};
    cn_status status = cn_bind_value(stmt, name, strlen(name), &bound);
    if (status != CN_OK) die(name, status);
}

static void bind_bool(cn_stmt stmt, const char *name, bool value)
{
    const cn_value bound = {.type = CN_TYPE_BOOL, .u.boolean = (uint8_t)value};
    cn_status status = cn_bind_value(stmt, name, strlen(name), &bound);
    if (status != CN_OK) die(name, status);
}

static cn_stmt prepare_or_die(const char *text)
{
    cn_stmt stmt;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) die(text, status);
    return stmt;
}

/* Runs the statement and reads every row. Returns the integer in column of the first row (the RETURN id(n) of a create,
 * or the count of a COPY). */
static int64_t execute_int(cn_stmt stmt, uint32_t column)
{
    cn_result result;
    cn_batch batch;
    int64_t first = -1;
    cn_status status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) die("execute", status);
    while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
        uint32_t n = 0;
        cn_batch_rows(batch, &n);
        if (n > 0 && first < 0) {
            cn_value value;
            if (cn_batch_value(batch, column, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) first = value.u.i64;
        }
        cn_batch_release(batch);
    }
    if (status != CN_EOF) die("execute", status);
    cn_result_close(result);
    return first;
}

struct tally {
    uint64_t rows;
    double sum;
};

/* Runs the statement, reads every row and adds up the numbers in its cells (integers and floats) in the tally. */
static cn_status execute_tally(cn_stmt stmt, struct tally *tally)
{
    cn_result result;
    cn_batch batch;
    uint32_t columns = 0;
    cn_status status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) return status;
    cn_result_column_count(result, &columns);
    while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
        uint32_t n = 0;
        cn_batch_rows(batch, &n);
        if (tally != nullptr) {
            tally->rows += n;
            for (uint32_t col = 0; col < columns; col++) {
                const int64_t *ints;
                const double *floats;
                const uint8_t *valid;
                if (cn_batch_column_int64(batch, col, &ints, &valid) == CN_OK) {
                    for (uint32_t row = 0; row < n; row++)
                        if (valid[row]) tally->sum += (double)ints[row];
                    continue;
                }
                if (cn_batch_column_double(batch, col, &floats, &valid) == CN_OK) {
                    for (uint32_t row = 0; row < n; row++)
                        if (valid[row]) tally->sum += floats[row];
                    continue;
                }
                for (uint32_t row = 0; row < n; row++) {
                    cn_value value;
                    if (cn_batch_value(batch, col, row, &value) != CN_OK) continue;
                    if (value.type == CN_TYPE_INT64)
                        tally->sum += (double)value.u.i64;
                    else if (value.type == CN_TYPE_FLOAT64)
                        tally->sum += value.u.f64;
                }
            }
        }
        cn_batch_release(batch);
    }
    cn_result_close(result);
    return status == CN_EOF ? CN_OK : status;
}

static void report_result(const char *name, uint64_t executions, double seconds, uint32_t reps, uint64_t rows,
                          double sum)
{
    printf("RESULT\t%s\t%llu\t%.6f\t%u\t%llu\t%.9g\n", name, (unsigned long long)executions, seconds, reps,
           (unsigned long long)rows, sum);
    fflush(stdout);
}

static void report_failure(const char *name, cn_status status)
{
    printf("FAILED\t%s\t%u\t%s\n", name, status, cn_error_message(&error));
    fflush(stdout);
}

static void date_text(int64_t days, char out[11])
{
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    uint64_t doe = (uint64_t)(days - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t year = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp = (5 * doy + 2) / 153;
    uint64_t day = doy - (153 * mp + 2) / 5 + 1;
    uint64_t month = mp < 10 ? mp + 3 : mp - 9;
    year += month <= 2;
    snprintf(out, 11, "%04lld-%02llu-%02llu", (long long)year, (unsigned long long)month, (unsigned long long)day);
}

static const char *const jobs[] = {"analyst", "engineer", "designer", "teacher", "nurse",  "writer",
                                   "chef",    "pilot",    "farmer",   "doctor",  "lawyer", "painter"};

/* A job word, then random letters and spaces, up to a length of 30 to 80 characters. Returns the length. */
static size_t bio_text(char *out)
{
    const char *word = jobs[rng() % (sizeof jobs / sizeof jobs[0])];
    size_t len = 30 + rng() % 51;
    size_t at = (size_t)snprintf(out, 96, "%s ", word);
    while (at < len) out[at++] = (char)((rng() % 27 == 26) ? ' ' : 'a' + (int)(rng() % 26));
    out[at] = 0;
    return at;
}

struct person_row {
    char name[24], city[8], joined[16], bio[96];
    int64_t age, points;
    double score;
    bool active;
    size_t bio_len;
};

/* The random fields of person i. The draws happen in this order. load and write_csv share them, so both give the same
 * data. */
static void person_draw(uint64_t i, struct person_row *p)
{
    snprintf(p->name, sizeof p->name, "p%llu", (unsigned long long)i);
    p->age = 18 + (int64_t)(rng() % 60);
    p->points = (int64_t)(rng() % 10000);
    uint64_t skew_a = rng() % 50, skew_b = rng() % 50;
    snprintf(p->city, sizeof p->city, "city%02llu", (unsigned long long)(skew_a * skew_b / 49));
    p->score = (double)(rng() % 100000) / 1000.0;
    p->active = rng() % 10 < 7;
    date_text(16436 + (int64_t)(rng() % 3650), p->joined);
    p->bio_len = bio_text(p->bio);
}

static void person_csv(FILE *file, uint64_t i, const struct person_row *p)
{
    fprintf(file, "%llu,%s,%lld,%lld,%s,%.3f,%s,%s,%s\n", (unsigned long long)i, p->name, (long long)p->age,
            (long long)p->points, p->city, p->score, p->active ? "true" : "false", p->joined, p->bio);
}

/* The DEGREE distinct targets of person from; none is from itself when there are more persons than DEGREE. */
static void knows_draw(uint64_t from, uint64_t n, uint64_t to[DEGREE])
{
    for (uint32_t k = 0; k < DEGREE; k++) {
        bool fresh = false;
        while (!fresh) {
            to[k] = rng() % n;
            fresh = to[k] != from || n <= DEGREE;
            for (uint32_t earlier = 0; earlier < k && n > DEGREE; earlier++) fresh &= to[earlier] != to[k];
        }
    }
}

static void works_draw(uint64_t *company_index, int64_t *since)
{
    *company_index = rng() % COMPANIES;
    *since = 1990 + (int64_t)(rng() % 35);
}

/* Writes the CSV files of the load with the same data that load writes: the same draws in the same order, without any
 * statement. */
static void write_csv(uint64_t n, const char *dir)
{
    FILE *persons = csv_open(dir, "persons.csv");
    FILE *companies = csv_open(dir, "companies.csv");
    FILE *knows = csv_open(dir, "knows.csv");
    FILE *works = csv_open(dir, "works_at.csv");
    for (uint64_t i = 0; i < n; i++) {
        struct person_row p;
        person_draw(i, &p);
        person_csv(persons, i, &p);
    }
    for (uint64_t j = 0; j < COMPANIES; j++)
        fprintf(companies, "%llu,co%llu\n", (unsigned long long)j, (unsigned long long)j);
    for (uint64_t from = 0; from < n; from++) {
        uint64_t to[DEGREE];
        knows_draw(from, n, to);
        for (uint32_t k = 0; k < DEGREE; k++)
            fprintf(knows, "%llu,%llu\n", (unsigned long long)from, (unsigned long long)to[k]);
    }
    for (uint64_t from = 0; from < n; from++) {
        uint64_t company_index = 0;
        int64_t since = 0;
        works_draw(&company_index, &since);
        fprintf(works, "%llu,%llu,%lld\n", (unsigned long long)from, (unsigned long long)company_index,
                (long long)since);
    }
    fclose(persons);
    fclose(companies);
    fclose(knows);
    fclose(works);
}

/* When the database starts empty, the engine ids are 1 to N for the persons and N+1 to N+COMPANIES for the companies,
 * in creation order. The load checks it. */
static void load(uint64_t n, const char *csv_dir)
{
    FILE *persons = csv_dir != nullptr ? csv_open(csv_dir, "persons.csv") : nullptr;
    FILE *companies = csv_dir != nullptr ? csv_open(csv_dir, "companies.csv") : nullptr;
    FILE *knows = csv_dir != nullptr ? csv_open(csv_dir, "knows.csv") : nullptr;
    FILE *works = csv_dir != nullptr ? csv_open(csv_dir, "works_at.csv") : nullptr;
    int64_t *ids = malloc(n * sizeof *ids);
    uint64_t rows = 0;
    phase("load nodes");
    cn_stmt node = prepare_or_die("CREATE (n:Person {id: $id, name: $name, age: $age, points: $points, city: $city, "
                                  "score: $score, active: $active, joined: $joined, bio: $bio}) RETURN id(n)");
    double start = now();
    for (uint64_t i = 0; i < n; i++) {
        struct person_row p;
        person_draw(i, &p);
        if (i % txn_statements == 0) begin();
        bind_int(node, "id", (int64_t)i);
        bind_text(node, "name", CN_TYPE_STRING, p.name, strlen(p.name));
        bind_int(node, "age", p.age);
        bind_int(node, "points", p.points);
        bind_text(node, "city", CN_TYPE_STRING, p.city, strlen(p.city));
        bind_float(node, "score", p.score);
        bind_bool(node, "active", p.active);
        bind_text(node, "joined", CN_TYPE_DATE, p.joined, strlen(p.joined));
        bind_text(node, "bio", CN_TYPE_STRING, p.bio, p.bio_len);
        ids[i] = execute_int(node, 0);
        if (i % txn_statements == txn_statements - 1 || i + 1 == n) commit();
        if (persons != nullptr) person_csv(persons, i, &p);
    }
    report_result("load_nodes", n, now() - start, 1, rows, 0);
    cn_stmt_close(node);

    phase("load companies");
    cn_stmt company = prepare_or_die("CREATE (c:Company {id: $id, name: $name}) RETURN id(c)");
    begin();
    start = now();
    for (uint64_t j = 0; j < COMPANIES; j++) {
        char name[16];
        snprintf(name, sizeof name, "co%llu", (unsigned long long)j);
        bind_int(company, "id", (int64_t)j);
        bind_text(company, "name", CN_TYPE_STRING, name, strlen(name));
        int64_t id = execute_int(company, 0);
        if (id != (int64_t)(n + 1 + j)) {
            fprintf(stderr, "company %llu has engine id %lld\n", (unsigned long long)j, (long long)id);
            exit(1);
        }
        if (companies != nullptr) fprintf(companies, "%llu,%s\n", (unsigned long long)j, name);
    }
    commit();
    report_result("load_companies", COMPANIES, now() - start, 1, 0, 0);
    cn_stmt_close(company);

    phase("load relationships");
    // One statement per relationship, with both ends read by id. A transaction holds the relationships of
    // txn_statements start nodes.
    cn_stmt rel = prepare_or_die("MATCH (a), (b) WHERE id(a) = $a AND id(b) = $b CREATE (a)-[:KNOWS]->(b)");
    rows = 0;
    start = now();
    for (uint64_t from = 0; from < n; from++) {
        uint64_t to[DEGREE];
        knows_draw(from, n, to);
        if (knows != nullptr)
            for (uint32_t k = 0; k < DEGREE; k++)
                fprintf(knows, "%llu,%llu\n", (unsigned long long)from, (unsigned long long)to[k]);
        if (from % txn_statements == 0) begin();
        bind_int(rel, "a", ids[from]);
        for (uint32_t k = 0; k < DEGREE; k++) {
            bind_int(rel, "b", ids[to[k]]);
            struct tally none = {0};
            cn_status status = execute_tally(rel, &none);
            if (status != CN_OK) die("create relationship", status);
        }
        if (from % txn_statements == txn_statements - 1 || from + 1 == n) commit();
    }
    report_result("load_relationships", n * DEGREE, now() - start, 1, rows, 0);
    cn_stmt_close(rel);

    phase("load works at");
    cn_stmt works_at = prepare_or_die("MATCH (a), (b) WHERE id(a) = $a AND id(b) = $b "
                                      "CREATE (a)-[:WORKS_AT {since: $since}]->(b)");
    start = now();
    for (uint64_t from = 0; from < n; from++) {
        uint64_t company_index = 0;
        int64_t since = 0;
        works_draw(&company_index, &since);
        if (from % txn_statements == 0) begin();
        bind_int(works_at, "a", ids[from]);
        bind_int(works_at, "b", (int64_t)(n + 1 + company_index));
        bind_int(works_at, "since", since);
        struct tally none = {0};
        cn_status status = execute_tally(works_at, &none);
        if (status != CN_OK) die("create works_at", status);
        if (from % txn_statements == txn_statements - 1 || from + 1 == n) commit();
        if (works != nullptr)
            fprintf(works, "%llu,%llu,%lld\n", (unsigned long long)from, (unsigned long long)company_index,
                    (long long)since);
    }
    report_result("load_works_at", n, now() - start, 1, 0, 0);
    cn_stmt_close(works_at);

    for (uint64_t i = 0; i < n; i++)
        if (ids[i] != (int64_t)i + 1) {
            fprintf(stderr, "node %llu has engine id %lld: the queries assume i + 1\n", (unsigned long long)i,
                    (long long)ids[i]);
            exit(1);
        }
    free(ids);
    if (persons != nullptr) fclose(persons);
    if (companies != nullptr) fclose(companies);
    if (knows != nullptr) fclose(knows);
    if (works != nullptr) fclose(works);
}

static void csv_remove(const char *dir)
{
    static const char *const names[] = {"persons.csv", "companies.csv", "knows.csv", "works_at.csv"};
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char file[1024];
        snprintf(file, sizeof file, "%s/%s", dir, names[i]);
        DeleteFileA(file);
    }
    RemoveDirectoryA(dir);
}

/* Runs a COPY and reads its row: the nodes (col 1) and the relationships (col 2) loaded. */
static void execute_counts(cn_stmt stmt, int64_t *nodes, int64_t *rels)
{
    cn_result result;
    cn_batch batch;
    *nodes = -1;
    *rels = -1;
    cn_status status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) die("execute", status);
    while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
        uint32_t rows = 0;
        cn_batch_rows(batch, &rows);
        if (rows > 0 && *nodes < 0) {
            cn_value count_nodes, count_rels;
            if (cn_batch_value(batch, 1, 0, &count_nodes) == CN_OK &&
                cn_batch_value(batch, 2, 0, &count_rels) == CN_OK && count_nodes.type == CN_TYPE_INT64 &&
                count_rels.type == CN_TYPE_INT64) {
                *nodes = count_nodes.u.i64;
                *rels = count_rels.u.i64;
            }
        }
        cn_batch_release(batch);
    }
    if (status != CN_EOF) die("execute", status);
    cn_result_close(result);
    if (*nodes < 0 || *rels < 0) die("copy counts", CN_ERR_INTERNAL);
}

static const char person_id_plan[] = "EXPLAIN MATCH (p:Person {id: 1}) RETURN p.name";

/* Whether the plan of the text has a Seek (in the operator column of EXPLAIN's rows). */
static bool plan_has_seek(const char *text)
{
    cn_stmt stmt = prepare_or_die(text);
    cn_result result;
    cn_batch batch;
    bool seek = false;
    cn_status status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) die("explain", status);
    while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
        uint32_t rows = 0;
        cn_batch_rows(batch, &rows);
        for (uint32_t row = 0; row < rows; row++) {
            cn_value operator_name;
            if (cn_batch_value(batch, 2, row, &operator_name) == CN_OK && operator_name.type == CN_TYPE_STRING &&
                operator_name.u.bytes.len == 4 && memcmp(operator_name.u.bytes.ptr, "Seek", 4) == 0)
                seek = true;
        }
        cn_batch_release(batch);
    }
    if (status != CN_EOF) die("explain", status);
    cn_result_close(result);
    cn_stmt_close(stmt);
    return seek;
}

static void person_id_constraint(void)
{
    cn_stmt stmt = prepare_or_die("CREATE CONSTRAINT FOR (p:Person) REQUIRE p.id IS UNIQUE");
    double start = now();
    cn_status status = execute_tally(stmt, nullptr);
    if (status != CN_OK) die("create constraint", status);
    report_result("create_person_id_constraint", 1, now() - start, 1, 0, 0);
    cn_stmt_close(stmt);
}

/* One COPY statement with the four items, nodes then relationships, so the statement is timed as a whole. Its row holds
 * the nodes of both labels and the relationships of both types, so the companies and works-at lines have no count of
 * their own: they print 0 rows and 0 seconds. */
static void load_copy(cn_db database, const char *path, uint64_t n, const char *csv_dir)
{
    static char own[1024], text[8192];
    const char *dir = csv_dir;
    if (dir == nullptr) {
        snprintf(own, sizeof own, "%s.csv", path);
        CreateDirectoryA(own, nullptr);
        dir = own;
    }
    phase("write csv");
    write_csv(n, dir);
    cn_status status = cn_fs_grant(database, dir, strlen(dir), CN_FS_READ, &error);
    if (status != CN_OK) die("grant", status);
    phase("load");
    snprintf(text, sizeof text,
             "COPY Person FROM '%s/persons.csv' {key: 'id', header: false, "
             "columns: ['id', 'name', 'age', 'points', 'city', 'score', 'active', 'joined', 'bio'], "
             "types: {joined: 'DATE'}}, "
             "Company FROM '%s/companies.csv' {key: 'id', header: false, columns: ['id', 'name']}, "
             "KNOWS FROM '%s/knows.csv' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Person', "
             "header: false, columns: ['src', 'dst']}, "
             "WORKS_AT FROM '%s/works_at.csv' {from: 'src', to: 'dst', from_label: 'Person', to_label: 'Company', "
             "header: false, columns: ['src', 'dst', 'since']}",
             dir, dir, dir, dir);
    cn_stmt stmt = prepare_or_die(text);
    int64_t nodes = 0, rels = 0;
    double start = now();
    execute_counts(stmt, &nodes, &rels);
    double seconds = now() - start;
    cn_stmt_close(stmt);
    report_result("load_nodes", (uint64_t)nodes, seconds, 1, 0, 0);
    report_result("load_companies", 0, 0, 1, 0, 0);
    report_result("load_relationships", (uint64_t)rels, 0, 1, 0, 0);
    report_result("load_works_at", 0, 0, 1, 0, 0);
    if (csv_dir == nullptr) csv_remove(dir);
}

enum param_kind { P_NONE, P_ENGINE, P_PROP, P_NAME, P_PAIR, P_CREATE, P_REL, P_UPDATE, P_NODE };

struct query {
    const char *name, *text;
    uint32_t executions;
    enum param_kind params;
};

static const struct query queries[] = {
    {"point_by_engine_id", "MATCH (n) WHERE id(n) = $a RETURN n.age", STARTS, P_ENGINE},
    {"point_by_id_property", "MATCH (n:Person {id: $a}) RETURN n.age", PROP_LOOKUPS, P_PROP},
    {"point_by_name_unindexed", "MATCH (n:Person) WHERE n.name = $s RETURN n.age", PROP_LOOKUPS, P_NAME},
    {"filter_points_1pct", "MATCH (n:Person) WHERE n.points < 100 RETURN count(*)", 1, P_NONE},
    {"filter_points_50pct", "MATCH (n:Person) WHERE n.points < 5000 RETURN count(*)", 1, P_NONE},
    {"filter_city_equal", "MATCH (n:Person) WHERE n.city = 'city07' RETURN count(*)", 1, P_NONE},
    {"filter_bio_prefix", "MATCH (n:Person) WHERE n.bio STARTS WITH 'eng' RETURN count(*)", 1, P_NONE},
    {"filter_active_flag", "MATCH (n:Person) WHERE n.active = true RETURN count(*)", 1, P_NONE},
    {"filter_join_date_range",
     "MATCH (n:Person) WHERE n.joined >= date('2020-01-01') AND n.joined < date('2022-01-01') RETURN count(*)", 1,
     P_NONE},
    {"filter_conjunction_of_three",
     "MATCH (n:Person) WHERE n.points < 5000 AND n.city = 'city07' AND n.active = true RETURN count(*)", 1, P_NONE},
    {"filter_return_100_rows", "MATCH (n:Person) WHERE n.points < 5000 RETURN n.name, n.age, n.city LIMIT 100", 1,
     P_NONE},
    {"agg_count_all", "MATCH (n:Person) RETURN count(*)", 1, P_NONE},
    {"agg_int_sum_avg_min_max", "MATCH (n:Person) RETURN sum(n.points), avg(n.points), min(n.points), max(n.points)", 1,
     P_NONE},
    {"agg_float_sum_avg_min_max", "MATCH (n:Person) RETURN sum(n.score), avg(n.score), min(n.score), max(n.score)", 1,
     P_NONE},
    {"agg_count_distinct_city", "MATCH (n:Person) RETURN count(DISTINCT n.city)", 1, P_NONE},
    {"agg_group_city", "MATCH (n:Person) RETURN n.city AS city, count(*) AS c, avg(n.age) AS a", 1, P_NONE},
    {"agg_group_age_city", "MATCH (n:Person) RETURN n.age AS age, n.city AS city, count(*) AS c", 1, P_NONE},
    {"agg_group_having",
     "MATCH (n:Person) WITH n.city AS city, count(*) AS c, avg(n.age) AS a WHERE a > 47.5 "
     "RETURN city, c, a",
     1, P_NONE},
    {"agg_global_filtered", "MATCH (n:Person) WHERE n.points < 5000 RETURN count(*), sum(n.score), avg(n.age)", 1,
     P_NONE},
    {"sort_top10_int", "MATCH (n:Person) RETURN n.id AS id, n.age AS age ORDER BY age DESC, id LIMIT 10", 1, P_NONE},
    {"sort_top10_string", "MATCH (n:Person) RETURN n.id AS id, n.name AS name ORDER BY name LIMIT 10", 1, P_NONE},
    {"sort_top100_two_keys",
     "MATCH (n:Person) RETURN n.id AS id, n.points AS points ORDER BY points DESC, id LIMIT 100", 1, P_NONE},
    {"sort_all_rows", "MATCH (n:Person) RETURN n.id AS id, n.points AS points ORDER BY points, id", 1, P_NONE},
    {"distinct_low_card_city", "MATCH (n:Person) RETURN DISTINCT n.city", 1, P_NONE},
    {"distinct_high_card_name", "MATCH (n:Person) RETURN DISTINCT n.name", 1, P_NONE},
    {"join_works_at_company_filter", "MATCH (p:Person)-[:WORKS_AT]->(c:Company) WHERE c.name = 'co17' RETURN count(*)",
     1, P_NONE},
    {"join_same_city_neighbour", "MATCH (a:Person)-[:KNOWS]->(b:Person) WHERE a.city = b.city RETURN count(DISTINCT a)",
     1, P_NONE},
    {"join_friends_of_friends_all", "MATCH (a:Person)-[:KNOWS]->()-[:KNOWS]->(b:Person) RETURN count(*)", 1, P_NONE},
    {"join_triangles", "MATCH (a:Person)-[:KNOWS]->(b:Person)-[:KNOWS]->(c:Person)-[:KNOWS]->(a) RETURN count(*)", 1,
     P_NONE},
    {"optional_knows_active",
     "MATCH (p:Person) WHERE p.points < 1000 OPTIONAL MATCH (p)-[:KNOWS]->(q:Person) WHERE q.active = true "
     "RETURN count(*), count(q)",
     1, P_NONE},
    {"join_same_age_pairs", "MATCH (a:Person), (b:Person) WHERE a.age = b.age AND id(a) < id(b) RETURN count(*)", 1,
     P_NONE},
    {"hop1_count", "MATCH (a)-[:KNOWS]->(b) WHERE id(a) = $a RETURN count(b)", STARTS, P_ENGINE},
    {"hop2_count_distinct", "MATCH (a)-[:KNOWS]->()-[:KNOWS]->(b) WHERE id(a) = $a RETURN count(DISTINCT b)", STARTS,
     P_ENGINE},
    {"var_length_1_3", "MATCH (a)-[:KNOWS*1..3]->(b) WHERE id(a) = $a RETURN count(DISTINCT b)", PATH_STARTS, P_ENGINE},
    {"var_length_1_3_filter_nodes",
     "MATCH p = (a)-[:KNOWS*1..3]->(b) WHERE id(a) = $a AND all(x IN nodes(p) WHERE x.points < 5000) "
     "RETURN count(DISTINCT b)",
     PATH_STARTS, P_ENGINE},
    {"shortest_path",
     "MATCH (a) WHERE id(a) = $a MATCH (b) WHERE id(b) = $b MATCH p = shortestPath((a)-[:KNOWS*]->(b)) "
     "RETURN length(p)",
     PATH_STARTS, P_PAIR},
    {"all_shortest_paths",
     "MATCH (a) WHERE id(a) = $a MATCH (b) WHERE id(b) = $b MATCH p = allShortestPaths((a)-[:KNOWS*]->(b)) "
     "RETURN count(p)",
     PAIRS, P_PAIR},
};

static uint64_t *engine_id_of;

/* The engine id of person number p (its id property), from what map_engine_ids read. */
static int64_t engine_id(uint64_t p)
{
    if (p >= persons_n) {
        fprintf(stderr, "person %llu outside 0..%llu\n", (unsigned long long)p, (unsigned long long)persons_n - 1);
        exit(1);
    }
    return (int64_t)engine_id_of[p];
}

/* Reads every person's id property and engine id and keeps the engine id of each person's number: a COPY does not
 * number the persons from 1 in order of creation, so the queries that starts from an engine id will bind through this
 * map. */
static void map_engine_ids(uint64_t n)
{
    cn_stmt stmt = prepare_or_die("MATCH (p:Person) RETURN p.id, id(p)");
    engine_id_of = malloc(n * sizeof *engine_id_of);
    bool *seen = calloc(n, sizeof *seen);
    if (engine_id_of == nullptr || seen == nullptr) die("map_engine_ids", CN_ERR_INTERNAL);
    cn_result result;
    cn_batch batch;
    uint64_t rows = 0;
    double start = now();
    cn_status status = cn_execute(stmt, &result, &error);
    if (status != CN_OK) die("map_engine_ids", status);
    while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
        uint32_t count = 0;
        cn_batch_rows(batch, &count);
        for (uint32_t row = 0; row < count; row++) {
            cn_value person, engine;
            if (cn_batch_value(batch, 0, row, &person) != CN_OK || cn_batch_value(batch, 1, row, &engine) != CN_OK ||
                person.type != CN_TYPE_INT64 || engine.type != CN_TYPE_INT64 || person.u.i64 < 0 ||
                (uint64_t)person.u.i64 >= n || seen[person.u.i64]) {
                fprintf(stderr, "map_engine_ids: a person id outside 0..%llu or repeated\n", (unsigned long long)n - 1);
                exit(1);
            }
            seen[person.u.i64] = true;
            engine_id_of[person.u.i64] = (uint64_t)engine.u.i64;
            rows++;
        }
        cn_batch_release(batch);
    }
    if (status != CN_EOF) die("map_engine_ids", status);
    cn_result_close(result);
    cn_stmt_close(stmt);
    for (uint64_t p = 0; p < n; p++)
        if (!seen[p]) {
            fprintf(stderr, "map_engine_ids: no person with id %llu\n", (unsigned long long)p);
            exit(1);
        }
    free(seen);
    report_result("map_engine_ids", rows, now() - start, 1, 0, 0);
}

static void bind_for(cn_stmt stmt, enum param_kind kind, uint64_t k)
{
    char text[32];
    switch (kind) {
    case P_NONE: break;
    case P_ENGINE: bind_int(stmt, "a", engine_id(starts[k][0])); break;
    case P_PROP: bind_int(stmt, "a", (int64_t)starts[k][0]); break;
    case P_NAME:
        snprintf(text, sizeof text, "p%llu", (unsigned long long)starts[k][0]);
        bind_text(stmt, "s", CN_TYPE_STRING, text, strlen(text));
        break;
    case P_PAIR:
        bind_int(stmt, "a", engine_id(starts[k][0]));
        bind_int(stmt, "b", engine_id(starts[k][1]));
        break;
    case P_CREATE:
        snprintf(text, sizeof text, "w%llu", (unsigned long long)k);
        bind_int(stmt, "id", 900000000 + (int64_t)k);
        bind_text(stmt, "name", CN_TYPE_STRING, text, strlen(text));
        bind_int(stmt, "age", 1);
        break;
    case P_REL:
        bind_int(stmt, "a", engine_id(pair_from(k)));
        bind_int(stmt, "b", engine_id(pair_to(k)));
        break;
    case P_UPDATE:
        bind_int(stmt, "a", engine_id(k));
        bind_float(stmt, "s", 0.5 + (double)k);
        break;
    case P_NODE: bind_int(stmt, "a", engine_id(k)); break;
    }
}

struct pass {
    uint32_t done;
    double seconds;
    struct tally tally;
    cn_status failure;
};

static struct pass run_pass(cn_stmt stmt, const struct query *q, uint32_t executions, bool budgeted)
{
    struct pass p = {.failure = CN_OK};
    double start = now();
    for (uint32_t i = 0; i < executions; i++) {
        if (budgeted && now() - start >= budget_seconds) break;
        bind_for(stmt, q->params, i);
        cn_status status = execute_tally(stmt, &p.tally);
        if (status != CN_OK) {
            p.failure = status;
            break;
        }
        p.done++;
    }
    p.seconds = now() - start;
    return p;
}

static double query_deadline;

static uint32_t query_expired(void *context)
{
    (void)context;
    return now() > query_deadline ? 1u : 0u;
}

static double median3(double a, double b, double c)
{
    double lo = a < b ? a : b, hi = a < b ? b : a;
    return c < lo ? lo : c > hi ? hi : c;
}

/* The first pass warms the statement and stops at the budget, and the second is reported. Below one second, two more
 * passes run and the median of the three is reported. */
static void report_did_not_finish(const char *name, uint32_t done, double seconds)
{
    printf("DID_NOT_FINISH\t%s\t%u\t%.3f\tlimit %u s\n", name, done, seconds, QUERY_SECONDS);
    fflush(stdout);
}

static void measure(const struct query *q, cn_stmt stmt)
{
    query_deadline = now() + (double)QUERY_SECONDS;
    struct pass warm = run_pass(stmt, q, q->executions, true);
    if (warm.failure == CN_ERR_CANCELLED) {
        report_did_not_finish(q->name, warm.done, warm.seconds);
        return;
    }
    if (warm.failure != CN_OK) {
        report_failure(q->name, warm.failure);
        return;
    }
    if (warm.seconds > 60.0) {
        report_result(q->name, warm.done, warm.seconds, 1, warm.tally.rows, warm.tally.sum);
        return;
    }
    phase(q->name);
    struct pass timed = run_pass(stmt, q, warm.done, false);
    if (timed.failure == CN_ERR_CANCELLED) {
        report_did_not_finish(q->name, warm.done, timed.seconds);
        return;
    }
    if (timed.failure != CN_OK) {
        report_failure(q->name, timed.failure);
        return;
    }
    double seconds = timed.seconds;
    uint32_t reps = 1;
    if (timed.seconds < 1.0) {
        double times[3] = {timed.seconds, 0, 0};
        for (uint32_t again_index = 1; again_index < 3; again_index++) {
            struct pass again = run_pass(stmt, q, warm.done, false);
            if (again.failure != CN_OK) {
                report_failure(q->name, again.failure);
                return;
            }
            times[again_index] = again.seconds;
        }
        reps = 3;
        seconds = median3(times[0], times[1], times[2]);
        // A short query gives the sampler too little, so it is repeated for a second, outside the reported times.
        for (double start = now(); profile && now() - start < 1.0;)
            if (run_pass(stmt, q, warm.done, false).failure != CN_OK) break;
    }
    report_result(q->name, warm.done, seconds, reps, timed.tally.rows, timed.tally.sum);
}

static bool prepare_text(const char *name, const char *text, cn_stmt *out)
{
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, out, &error);
    if (status == CN_OK) return true;
    printf("UNSUPPORTED\t%s\t%u\t%s\n", name, status, cn_error_message(&error));
    fflush(stdout);
    return false;
}

static void read_queries(uint64_t n, const char *csv_dir, const char *only)
{
    cn_status interrupt = cn_conn_set_interrupt(conn, 100, query_expired, nullptr);
    if (interrupt != CN_OK) die("interrupt", interrupt);
    rng_state = 0xC0FFEE1234567ull;
    FILE *file = csv_dir != nullptr ? csv_open(csv_dir, "starts.csv") : nullptr;
    for (uint32_t i = 0; i < STARTS; i++) {
        starts[i][0] = rng() % n;
        starts[i][1] = rng() % n;
        if (file != nullptr)
            fprintf(file, "%llu,%llu\n", (unsigned long long)starts[i][0], (unsigned long long)starts[i][1]);
    }
    if (file != nullptr) fclose(file);
    for (uint32_t q = 0; q < sizeof queries / sizeof queries[0]; q++) {
        const struct query *query = &queries[q];
        if (skip != nullptr && strcmp(skip, query->name) == 0) continue;
        if (only != nullptr && strcmp(only, query->name) != 0) continue;
        cn_stmt stmt;
        if (!prepare_text(query->name, query->text, &stmt)) continue;
        phase("warm up");
        measure(query, stmt);
        cn_stmt_close(stmt);
    }
}

struct write_op {
    const char *name, *text;
    enum param_kind params;
    uint64_t first, count;
    bool txn;
};

static const struct write_op writes[] = {
    {"write_create_node_txn", "CREATE (n:Person {id: $id, name: $name, age: $age})", P_CREATE, 0, WRITE_TXN, true},
    {"write_create_node_auto", "CREATE (n:Person {id: $id, name: $name, age: $age})", P_CREATE, WRITE_TXN, WRITE_AUTO,
     false},
    {"write_create_rel_txn", "MATCH (a), (b) WHERE id(a) = $a AND id(b) = $b CREATE (a)-[:KNOWS]->(b)", P_REL, 0,
     WRITE_TXN, true},
    {"write_create_rel_auto", "MATCH (a), (b) WHERE id(a) = $a AND id(b) = $b CREATE (a)-[:KNOWS]->(b)", P_REL,
     WRITE_TXN, WRITE_AUTO, false},
    {"write_update_node_txn", "MATCH (n) WHERE id(n) = $a SET n.score = $s", P_UPDATE, 0, WRITE_TXN, true},
    {"write_update_node_auto", "MATCH (n) WHERE id(n) = $a SET n.score = $s", P_UPDATE, WRITE_TXN, WRITE_AUTO, false},
    {"write_delete_rel_txn", "MATCH (a)-[r:KNOWS]->(b) WHERE id(a) = $a AND id(b) = $b DELETE r", P_REL, 0, WRITE_TXN,
     true},
    {"write_delete_rel_auto", "MATCH (a)-[r:KNOWS]->(b) WHERE id(a) = $a AND id(b) = $b DELETE r", P_REL, WRITE_TXN,
     WRITE_AUTO, false},
    {"write_delete_node_txn", "MATCH (n) WHERE id(n) = $a DETACH DELETE n", P_NODE, 0, WRITE_TXN, true},
    {"write_delete_node_auto", "MATCH (n) WHERE id(n) = $a DETACH DELETE n", P_NODE, WRITE_TXN, WRITE_AUTO, false},
    {"write_bulk_update_txn", "MATCH (n:Person) SET n.score = n.score + 1", P_NONE, 0, BULK_REPS, true},
    {"write_bulk_update_auto", "MATCH (n:Person) SET n.score = n.score + 1", P_NONE, 0, BULK_REPS, false},
    {"write_bulk_delete_10pct_txn", "MATCH (n:Person) WHERE n.points < 1000 DETACH DELETE n", P_NONE, 0, 1, true},
    {"write_bulk_delete_10pct_auto", "MATCH (n:Person) WHERE n.points >= 1000 AND n.points < 2000 DETACH DELETE n",
     P_NONE, 0, 1, false},
};

/* A transaction is timed statement by statement, with no BEGIN or COMMIT; an autocommit statement is timed by
 * itself. */
static void write_op_run(const struct write_op *op)
{
    cn_stmt stmt;
    if (!prepare_text(op->name, op->text, &stmt)) return;
    double total = 0;
    uint64_t done = 0;
    cn_status failure = CN_OK;
    if (op->txn) begin();
    for (uint64_t k = op->first; k < op->first + op->count; k++) {
        bind_for(stmt, op->params, k);
        double start = now();
        failure = execute_tally(stmt, nullptr);
        total += now() - start;
        if (failure != CN_OK) break;
        done++;
    }
    if (op->txn) {
        if (failure != CN_OK)
            cn_rollback(conn);
        else
            commit();
    }
    if (failure != CN_OK)
        report_failure(op->name, failure);
    else
        report_result(op->name, done, total, 1, 0, 0);
    cn_stmt_close(stmt);
}

static void counts(const char *when)
{
    static const struct {
        const char *name, *text;
    } checks[] = {
        {"persons", "MATCH (n:Person) RETURN count(*)"},
        {"knows", "MATCH ()-[r:KNOWS]->() RETURN count(*)"},
        {"works_at", "MATCH ()-[r:WORKS_AT]->() RETURN count(*)"},
    };
    for (uint32_t i = 0; i < sizeof checks / sizeof checks[0]; i++) {
        cn_stmt stmt;
        if (!prepare_text(checks[i].name, checks[i].text, &stmt)) continue;
        struct tally tally = {0};
        cn_status status = execute_tally(stmt, &tally);
        if (status != CN_OK)
            report_failure(checks[i].name, status);
        else
            printf("COUNT\t%s\t%s\t%.0f\n", when, checks[i].name, tally.sum);
        cn_stmt_close(stmt);
    }
    fflush(stdout);
}

static void memory_line(cn_db database, const char *when)
{
    struct cn_memory_stats memory = {.struct_size = sizeof memory};
    cn_memory_stats(database, &memory);
    printf("MEMORY\t%s\tlimit\t%llu\tarena\t%llu\tarena_committed\t%llu\tengine_peak\t%llu\tprocess_peak\t%llu\n", when,
           (unsigned long long)memory.limit, (unsigned long long)memory.arena_bytes,
           (unsigned long long)memory.arena_committed, (unsigned long long)memory.engine_peak,
           (unsigned long long)memory.process_peak_bytes);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: bench_api DB N MEMORY_MIB [--threads T] [--txn STATEMENTS] [--budget SECONDS] "
                        "[--skip QUERY] [--only QUERY] [--csv DIR] [--load copy|statements] [--profile] [--no-load] "
                        "[--writes]\n");
        return 2;
    }
    const char *path = argv[1], *csv_dir = nullptr, *only = nullptr;
    uint64_t n = strtoull(argv[2], nullptr, 10), memory_mib = strtoull(argv[3], nullptr, 10);
    uint32_t threads = 0;
    bool do_load = true, do_writes = false;
    for (int i = 4; i < argc; i++) {
        if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc)
            threads = (uint32_t)strtoul(argv[++i], nullptr, 10);
        else if (strcmp(argv[i], "--txn") == 0 && i + 1 < argc)
            txn_statements = strtoull(argv[++i], nullptr, 10);
        else if (strcmp(argv[i], "--skip") == 0 && i + 1 < argc)
            skip = argv[++i];
        else if (strcmp(argv[i], "--only") == 0 && i + 1 < argc)
            only = argv[++i];
        else if (strcmp(argv[i], "--budget") == 0 && i + 1 < argc)
            budget_seconds = strtod(argv[++i], nullptr);
        else if (strcmp(argv[i], "--csv") == 0 && i + 1 < argc)
            csv_dir = argv[++i];
        else if (strcmp(argv[i], "--load") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "copy") == 0)
                use_copy = true;
            else if (strcmp(argv[i], "statements") == 0)
                use_copy = false;
            else {
                fprintf(stderr, "--load takes copy or statements\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--profile") == 0)
            profile = true;
        else if (strcmp(argv[i], "--no-load") == 0)
            do_load = false;
        else if (strcmp(argv[i], "--writes") == 0)
            do_writes = true;
    }
    if (n <= DEGREE || txn_statements == 0) return 2;
    persons_n = n;
    phase_name[0] = "open";
    double start = now();
    cn_db database = open_db(path, memory_mib, threads);
    report_result("open_new", 1, now() - start, 1, 0, 0);
    if (profile) sampler_start();
    if (do_load) {
        if (use_copy)
            load_copy(database, path, n, csv_dir);
        else
            load(n, csv_dir);
        if (!plan_has_seek(person_id_plan)) person_id_constraint();
        census(database, "after_load");
        memory_line(database, "after_load");
        phase("drain");
        start = now();
        uint64_t delta = 0, cap = 0, tasks = 0;
        while (api_db_delta(database, &delta, &cap, &tasks) == CN_OK && delta > cap && now() - start < 600) Sleep(20);
        report_result("drain_after_load", 1, now() - start, 1, 0, (double)tasks);
        census(database, "after_drain");
        phase("close after load");
        start = now();
        cn_disconnect(conn);
        cn_status status = cn_close(database);
        report_result("close_after_load", 1, now() - start, 1, 0, (double)status);
        WIN32_FILE_ATTRIBUTE_DATA file;
        if (GetFileAttributesExA(path, GetFileExInfoStandard, &file))
            printf("FILE\tbytes_after_load\t%llu\n",
                   (unsigned long long)file.nFileSizeHigh << 32 | (unsigned long long)file.nFileSizeLow);
        fflush(stdout);
        if (profile) {
            sampler_report();
            sample_count = 0;
            sampled_count = 0;
        }
        phase("reopen");
        start = now();
        database = open_db(path, memory_mib, threads);
        report_result("reopen", 1, now() - start, 1, 0, 0);
        printf("PLAN\tpoint_by_id_property\t%s\n", plan_has_seek(person_id_plan) ? "seek" : "scan");
        fflush(stdout);
        if (profile) sampler_start();
    }
    map_engine_ids(n);
    read_queries(n, csv_dir, only);
    census(database, "at_end");
    memory_line(database, "after_reads");
    if (do_writes) {
        query_deadline = now() + 1.0e9;
        counts("before_writes");
        for (uint32_t w = 0; w < sizeof writes / sizeof writes[0]; w++) {
            if (only != nullptr && strcmp(only, "none") != 0 && strcmp(only, writes[w].name) != 0) continue;
            phase(writes[w].name);
            write_op_run(&writes[w]);
        }
        counts("after_writes");
        census(database, "after_writes");
        memory_line(database, "after_writes");
    }
    free(engine_id_of);
    phase("close");
    start = now();
    cn_disconnect(conn);
    cn_status status = cn_close(database);
    report_result("close", 1, now() - start, 1, 0, (double)status);
    if (profile) sampler_report();
    return 0;
}
