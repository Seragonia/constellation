/* libFuzzer: recovery and cn_check over a database file whose root slots, log blocks and pages carry the input's bytes,
 * with their checksums recomputed when the first byte asks, so the bytes reach the checks behind the checksums. The
 * file is a crash image: a small graph written and committed by a child process that then ends without a close.
 * Opening it succeeds or fails with a public status whose error names it; an open database answers cn_check and a scan
 * with public statuses and closes with no handle left. */
#include "fuzz_api.h"

#include "fmt.h"

#include <windows.h>

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum : uint32_t {
    SLOT_B = 262144,
    LOG_START = 524288,
    IMAGE_MAX = 8u << 20,
    UNITS_MAX = IMAGE_MAX / FMT_PAGE_SIZE,
    CRASHED = 77077,
};

/* Set for the child that writes the crash image: the file it writes. */
static const char CHILD_VAR[] = "Z_RECOVERY_CHILD";

static uint8_t pristine[IMAGE_MAX], image[IMAGE_MAX];
static uint32_t image_len, log_end;
static bool dirty[UNITS_MAX];
static char path[MAX_PATH];

static void run_text(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    FUZZ_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    FUZZ_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    cn_status status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
    FUZZ_CHECK(status == CN_EOF && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
}

static uint32_t u32_at(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void u32_put(uint8_t *p, uint32_t v)
{
    for (uint32_t i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* In the child: writes and commits a small graph with a large value on the smallest log, then ends the process with
 * the database open, so the file is left as a crash leaves it. */
[[noreturn]] static void write_and_die(const char *file)
{
    cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
        .struct_size = sizeof options, .memory_limit = 64ull << 20, .threads = 2, .log_bytes = 262144};
    cn_db database;
    cn_conn conn;
    FUZZ_CHECK(cn_open(file, strlen(file), &options, &database, nullptr) == CN_OK);
    FUZZ_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    run_text(conn, "UNWIND range(1, 300) AS i CREATE (:P {id: i, name: 'n' + toString(i)})");
    run_text(conn, "MATCH (a:P), (b:P) WHERE b.id = a.id + 1 CREATE (a)-[:K {w: a.id}]->(b)");
    run_text(conn, "CREATE (:Big {s: reduce(s = '', x IN range(1, 300) | s + 'abcdefghij')})");
    run_text(conn, "MATCH (n:P) WHERE n.id % 7 = 0 SET n.seven = true");
    run_text(conn, "MATCH (n:P) WHERE n.id > 290 DETACH DELETE n");
    TerminateProcess(GetCurrentProcess(), CRASHED);
    abort();
}

/* Runs this program as a child that writes the database and dies, then reads the file it leaves. */
static void make_pristine(void)
{
    char exe[MAX_PATH], line[MAX_PATH + 16];
    snprintf(path, sizeof path, "z_recovery_%lu.cndb", GetCurrentProcessId());
    DeleteFileA(path);
    FUZZ_CHECK(GetModuleFileNameA(nullptr, exe, sizeof exe) < sizeof exe);
    snprintf(line, sizeof line, "\"%s\" -runs=1", exe);
    FUZZ_CHECK(SetEnvironmentVariableA(CHILD_VAR, path));
    STARTUPINFOA start = {.cb = sizeof start};
    PROCESS_INFORMATION child;
    FUZZ_CHECK(CreateProcessA(exe, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &child));
    SetEnvironmentVariableA(CHILD_VAR, nullptr);
    DWORD code = 0;
    FUZZ_CHECK(WaitForSingleObject(child.hProcess, 120000) == WAIT_OBJECT_0 &&
               GetExitCodeProcess(child.hProcess, &code) && code == CRASHED);
    CloseHandle(child.hProcess);
    CloseHandle(child.hThread);
    HANDLE file = CreateFileA(path, GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    FUZZ_CHECK(file != INVALID_HANDLE_VALUE);
    DWORD got = 0;
    FUZZ_CHECK(ReadFile(file, pristine, IMAGE_MAX, &got, nullptr) && got < IMAGE_MAX && got > LOG_START);
    CloseHandle(file);
    image_len = got / FMT_PAGE_SIZE * FMT_PAGE_SIZE;
    log_end = LOG_START + u32_at(pristine + 120) * FMT_PAGE_SIZE;
    FUZZ_CHECK(log_end <= image_len);
}

static void seal_root(uint8_t *slot)
{
    const uint32_t prologue = base_crc32c(0, slot, 60);
    u32_put(slot + 60, prologue);
    u32_put(slot + 4092, base_crc32c(prologue, slot + 64, 4092 - 64));
}

/* Reseals every dirty unit; a log block's change reseals the blocks after it in its epoch, whose prev_crc names it. */
static void reseal(void)
{
    const uint32_t db_seed = u32_at(image + 16);
    if (dirty[0]) seal_root(image);
    if (dirty[SLOT_B / FMT_PAGE_SIZE]) seal_root(image + SLOT_B);
    bool chain = false;
    for (uint32_t off = LOG_START; off < log_end; off += FMT_PAGE_SIZE) {
        uint8_t *block = image + off;
        chain = chain || dirty[off / FMT_PAGE_SIZE];
        if (!chain) continue;
        const uint64_t epoch = (uint64_t)u32_at(block + 8) | (uint64_t)u32_at(block + 12) << 32;
        if (off > LOG_START && memcmp(block - FMT_PAGE_SIZE + 8, block + 8, 8) == 0)
            u32_put(block + 32, u32_at(block - FMT_PAGE_SIZE));
        fmt_log_block_seal(block, FMT_PAGE_SIZE, db_seed ^ (uint32_t)epoch);
    }
    for (uint32_t off = log_end; off < image_len; off += FMT_PAGE_SIZE)
        if (dirty[off / FMT_PAGE_SIZE]) fmt_page_seal(image + off, FMT_PAGE_SIZE, db_seed);
}

/* Each edit is a region byte, a 16-bit position in it, a length and that many bytes. */
static uint32_t apply_edits(const uint8_t *data, size_t size)
{
    uint32_t edits = 0;
    size_t at = 0;
    while (at + 4 <= size) {
        const uint8_t region = data[at];
        const uint32_t pos = (uint32_t)data[at + 1] | (uint32_t)data[at + 2] << 8;
        size_t len = data[at + 3];
        at += 4;
        if (len > size - at) len = size - at;
        uint32_t base, span;
        switch (region % 4) {
        case 0: base = (region & 4) != 0 ? SLOT_B : 0, span = FMT_ROOT_BYTES; break;
        case 1: base = LOG_START, span = log_end - LOG_START; break;
        case 2: base = log_end, span = image_len - log_end; break;
        default: base = 0, span = image_len; break;
        }
        // A 16-bit position reaches the whole span in steps of its 64 KiB windows, picked by the region byte.
        const uint32_t off = base + (pos + (uint32_t)(region >> 3) * 65536u) % span;
        const size_t n = len < image_len - off ? len : image_len - off;
        memcpy(image + off, data + at, n);
        for (uint32_t unit = off / FMT_PAGE_SIZE; unit <= (off + (n == 0 ? 0 : n - 1)) / FMT_PAGE_SIZE; unit++)
            dirty[unit] = true;
        at += len;
        edits++;
    }
    return edits;
}

static void write_image(void)
{
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    FUZZ_CHECK(file != INVALID_HANDLE_VALUE);
    DWORD put = 0;
    FUZZ_CHECK(WriteFile(file, image, image_len, &put, nullptr) && put == image_len);
    CloseHandle(file);
}

/* Runs the statement to its end; every call answers with a public status. */
static void scan(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error err;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &err);
    fuzz_error_check(status, &err);
    if (status != CN_OK) return;
    status = cn_execute(stmt, &result, &err);
    fuzz_error_check(status, &err);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, &err)) == CN_OK) cn_batch_release(batch);
        fuzz_error_check(status, &err);
        FUZZ_CHECK(cn_result_close(result) == CN_OK);
    }
    FUZZ_CHECK(cn_stmt_close(stmt) == CN_OK);
}

/* A report row: severity, kind, page, keyspace, detail. */
static void print_rows(cn_batch batch, uint32_t n)
{
    for (uint32_t row = 0; row < n; row++) {
        for (uint32_t col = 0; col < 5; col++) {
            cn_value v;
            if (cn_batch_value(batch, col, row, &v) != CN_OK) continue;
            if (v.type == CN_TYPE_STRING && (v.flags & CN_VALUE_LARGE) == 0)
                fprintf(stderr, " %.*s", (int)v.u.bytes.len, (const char *)v.u.bytes.ptr);
            else if (v.type == CN_TYPE_INT64)
                fprintf(stderr, " %lld", (long long)v.u.i64);
        }
        fprintf(stderr, "\n");
    }
}

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static bool made;
    char child[MAX_PATH];
    if (!made) {
        const DWORD n = GetEnvironmentVariableA(CHILD_VAR, child, sizeof child);
        if (n > 0 && n < sizeof child) write_and_die(child);
    }
    if (size < 1) return 0;
    if (!made) {
        make_pristine();
        made = true;
    }
    memcpy(image, pristine, image_len);
    memset(dirty, 0, sizeof dirty);
    const uint32_t edits = apply_edits(data + 1, size - 1);
    if ((data[0] & 1) != 0) reseal();
    write_image();
    cn_open_options options = {.struct_size = sizeof options,
                               .memory_limit = 64ull << 20,
                               .threads = 2,
                               .flags = CN_OPEN_MUST_EXIST | ((data[0] & 2) != 0 ? CN_OPEN_READ_ONLY : 0u)};
    cn_db database;
    cn_conn conn;
    cn_error err;
    const cn_status opened = cn_open(path, strlen(path), &options, &database, &err);
    fuzz_error_check(opened, &err);
    // The crash image itself recovers and checks clean; a read-only open may refuse to replay it.
    const bool clean = edits == 0 && (data[0] & 2) == 0;
    if (clean) FUZZ_CHECK(opened == CN_OK);
    if (opened == CN_OK) {
        FUZZ_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        cn_result report;
        cn_batch batch;
        const cn_status checked = cn_check(conn, CN_CHECK_FULL, &report, &err);
        fuzz_error_check(checked, &err);
        if (checked == CN_OK) {
            uint32_t rows = 0, n = 0;
            cn_status status;
            while ((status = cn_result_next(report, &batch, &err)) == CN_OK) {
                FUZZ_CHECK(cn_batch_rows(batch, &n) == CN_OK);
                if (clean) print_rows(batch, n);
                rows += n;
                cn_batch_release(batch);
            }
            fuzz_error_check(status, &err);
            FUZZ_CHECK(cn_result_close(report) == CN_OK);
            if (clean) FUZZ_CHECK(rows == 0);
        }
        if (clean) FUZZ_CHECK(checked == CN_OK);
        scan(conn, "MATCH (n) OPTIONAL MATCH (n)-[r]->() RETURN count(n), count(r), max(size(n.s)), sum(n.id)");
        FUZZ_CHECK(cn_disconnect(conn) == CN_OK && fuzz_only_conns(database, 0));
        const cn_status closed = cn_close(database);
        FUZZ_CHECK(fuzz_public(closed));
    }
    FUZZ_CHECK(DeleteFileA(path));
    return 0;
}
