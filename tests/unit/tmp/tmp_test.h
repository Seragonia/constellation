/* Helpers for the tmp tests, on the real OS and on os_sim: a temp space over the buf test pool, one statement account,
 * and streams of bytes that are a function of their offset. */
#ifndef CN_TMP_TEST_H
#define CN_TMP_TEST_H

#include "buf_test.h"
#include "tmp_internal.h"

#include <stdlib.h>

enum : uint32_t { TMP_TEST_SLABS = 40 };

struct tmp_test {
    struct buf_test base;
    char path[CN_TEST_PATH];
    os_file *file;
    struct tmp_space *space;
    mem_account account;
    uint32_t scratch_slabs; /* the workers' scratch, in the scheduler's own account */
    struct base_error error;
    struct run_ctx ctx;
};

/* temp_max_bytes is as tmp_space_open takes it. The space and every test slab come from one account. */
static inline cn_status tmp_test_start(struct tmp_test *test, uint32_t n_workers, uint64_t temp_max_bytes)
{
    *test = (struct tmp_test){0};
    setvbuf(stdout, nullptr, _IONBF, 0); // a failed check's line survives the trap of a slab it left held
    CN_TRY(buf_test_start(&test->base, n_workers, 64ull << 20));
    struct mem_stats started;
    mem_stats_read(test->base.runtime, &started);
    test->scratch_slabs = started.used_slabs[MEM_ACC_FIRST_DYNAMIC];
    CN_TRY(mem_account_open(test->base.runtime, TMP_TEST_SLABS, TMP_TEST_SLABS, &test->account));
#ifdef BUF_TEST_SIM
    snprintf(test->path, CN_TEST_PATH, "C:\\tmp.tmp");
#else
    char cwd[CN_TEST_PATH];
    cn_test_cwd(cwd, sizeof cwd);
    snprintf(test->path, CN_TEST_PATH, "%s/tmp_%lu.tmp", cwd, cn_test_pid());
#endif
    CN_TRY(os_file_open(test->path, OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &test->file, nullptr));
    CN_TRY(tmp_space_open(test->base.runtime, test->account, test->base.sch, test->base.pool, test->file,
                          temp_max_bytes, &test->space));
    test->ctx =
        (struct run_ctx){.account = test->account, .temp = test->space, .pool = test->base.pool, .error = &test->error};
    return CN_OK;
}

/* Worker: closing the space may wait for the pool to write its pages. */
static inline void tmp_test_close_body(void *arg, uint32_t, int *)
{
    struct tmp_test *test = arg;
    tmp_space_close(test->space);
    test->space = nullptr;
}

/* Traps if a slab of the account is still held. */
static inline void tmp_test_stop(struct tmp_test *test)
{
    if (test->space != nullptr) (void)buf_test_run(&test->base, 1, tmp_test_close_body, test);
    if (test->file != nullptr) os_file_close(test->file);
    if (test->account != 0) mem_account_close(test->base.runtime, test->account);
    buf_test_stop(&test->base);
}

static inline struct tmp_stats tmp_test_stats(const struct tmp_test *test)
{
    struct tmp_stats stats;
    tmp_space_stats(test->space, &stats);
    return stats;
}

/* Every extent is used or free, and the file holds no other. */
static inline bool tmp_test_balanced(const struct tmp_test *test, uint64_t used)
{
    struct tmp_stats stats = tmp_test_stats(test);
    return stats.extents_used == used && stats.extents_used + stats.extents_free == stats.file_extents;
}

/* Goes after a call that must trap in a child: a child that gets here exits 0, which fails its parent. */
static inline void tmp_test_no_trap(void)
{
    _Exit(0);
}

/* The slabs held by the account of the test: the one of the space, and every tail, window and reader slab. */
static inline uint32_t tmp_test_slabs(const struct tmp_test *test)
{
    struct mem_stats stats;
    mem_stats_read(test->base.runtime, &stats);
    return stats.used_slabs[MEM_ACC_FIRST_DYNAMIC] - test->scratch_slabs;
}

/* splitmix64 */
static inline uint64_t tmp_test_next(uint64_t *state)
{
    uint64_t mixed = (*state += 0x9E3779B97F4A7C15ull);
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ull;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBull;
    return mixed ^ (mixed >> 31);
}

/* The byte that a test stream holds at offset, different for each stream key. */
static inline uint8_t tmp_test_byte(uint64_t key, uint64_t offset)
{
    uint64_t mixed = (offset + key * 0x9E3779B97F4A7C15ull) * 0xD6E8FEB86659FD93ull;
    return (uint8_t)(mixed >> 56);
}

/* Appends length bytes of the sequence of the key, starting at the length of the stream, in pieces of at most piece. */
static inline cn_status tmp_test_append(struct tmp_stream *stream, uint64_t key, uint64_t length, uint32_t piece,
                                        uint8_t *scratch)
{
    for (uint64_t done = 0; done < length;) {
        uint32_t chunk = (uint32_t)(length - done < piece ? length - done : piece);
        for (uint32_t i = 0; i < chunk; i++) scratch[i] = tmp_test_byte(key, stream->length + i);
        CN_TRY(tmp_stream_append(stream, (cn_slice){scratch, chunk}));
        done += chunk;
    }
    return CN_OK;
}

/* Whether n bytes read at offset are the sequence of the key. */
static inline bool tmp_test_holds(const uint8_t *bytes, uint64_t key, uint64_t offset, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (bytes[i] != tmp_test_byte(key, offset + i)) return false;
    return true;
}

/* Reads a whole stream through a new reader and checks every byte. The reader frees extents as it goes in
 * TMP_FORWARD. */
static inline bool tmp_test_read_all(struct tmp_stream *stream, uint64_t key, uint32_t piece, uint8_t *scratch)
{
    struct tmp_reader reader;
    bool ok = tmp_reader_open(stream, &reader) == CN_OK;
    uint64_t offset = reader.pos;
    for (uint32_t got = 0; ok;) {
        cn_status status = tmp_stream_read(&reader, scratch, piece, &got);
        if (status == CN_EOF) break;
        ok = status == CN_OK && got > 0 && tmp_test_holds(scratch, key, offset, got);
        offset += got;
    }
    tmp_reader_close(&reader);
    return ok && offset == stream->length;
}

#endif
