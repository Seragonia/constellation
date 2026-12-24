/* The calls and layouts that the sources of the temp space share. */
#ifndef CN_TMP_INTERNAL_H
#define CN_TMP_INTERNAL_H

#include "tmp.h"

#define TMP_NONE UINT64_MAX
/* The largest file that os allows, 2^44 - 64 KiB, in extents. */
#define TMP_FILE_EXTENTS_MAX ((1ull << 28) - 1)

/* An extent of a stream is crc u32, zero u32, next extent u64, then the payload. A trunk is crc u32, zero u32, next
 * trunk u64, its sequence u64, then TMP_TRUNK_IDS free extents. */
enum : uint32_t {
    TMP_TRUNK_BYTES = FMT_PAGE_SIZE,
    TMP_GROW_EXTENTS = 64, /* the step the temp file grows by: 4 MiB */
    TMP_TRUNK_IDS = (TMP_TRUNK_BYTES - 24) / 8,
    TMP_RAM_IDS = TMP_TRUNK_IDS + 1,
    TMP_FANOUT = (FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES) / 8 - 1, /* the last u64 is the stream's id */
    TMP_HEIGHT_MAX = 3,
};

enum : uint32_t { TMP_TRUNK_IDLE, TMP_TRUNK_BUSY, TMP_TRUNK_DONE };

/* Free extents are a stack: the newest are in ram and older ones in trunks on disk, newest trunk first. Every extent is
 * used, in ram, or in a trunk: used + ram_count + disk_free == high_water. One trunk transfer runs at a time. Its
 * completion sets DONE, and whoever holds the lock next applies it. */
struct tmp_space {
    alignas(TMP_TRUNK_BYTES) uint8_t trunk[TMP_TRUNK_BYTES];
    uint64_t ram[TMP_RAM_IDS];
    os_io trunk_io;
    os_mutex lock;
    mem_runtime *runtime;
    struct sch *sch;
    buf_pool *pool;
    os_file *file;
    uint64_t limit;
    uint64_t database_bytes, max_bytes;
    uint64_t used;
    uint64_t peak;
    uint64_t high_water;
    uint64_t sized; /* extents the file was grown to ahead of high_water */
    uint64_t disk_head;
    uint64_t disk_seq;
    uint64_t disk_free;
    uint64_t trunk_seq;
    uint64_t spill_prev_head;
    uint64_t spill_prev_seq;
    _Atomic uint64_t next_stream;
    _Atomic uint32_t trunk_state;
    uint32_t ram_count;
    mem_account account;
    uint8_t slot;
};

/* Takes an extent from the free list or from the end of the file. CN_ERR_TEMP_FULL, which fills error, at the limit. */
[[nodiscard]] cn_status tmp_extent_take(struct tmp_space *space, struct base_error *error, uint64_t *out);
[[nodiscard]] cn_status tmp_extent_group(struct tmp_space *space, struct base_error *error, uint64_t *out,
                                         uint32_t *count);
/* Gives the extent back to the free list; it must have no frame in the pool. */
void tmp_extent_give(struct tmp_space *space, uint64_t extent);
/* Drops the pool's frames of the pages of the extent, then frees the extent. */
void tmp_page_extent_free(struct tmp_space *space, uint64_t extent);
/* Moves one whole extent between bytes, a slab, and the file. A read past the end is CN_ERR_CORRUPT_TEMP. */
[[nodiscard]] cn_status tmp_extent_io(struct tmp_space *space, struct base_error *error, uint8_t direction,
                                      uint64_t extent, uint8_t *bytes);

/* The extent that the index holds for an ordinal of the stream, or TMP_NONE when it holds none. */
[[nodiscard]] cn_status tmp_index_get(struct tmp_stream *stream, uint64_t ordinal, uint64_t *extent);
/* Adds the completed extent of ordinal == completed. */
[[nodiscard]] cn_status tmp_index_add(struct tmp_stream *stream, uint64_t ordinal, uint64_t extent);
/* Removes the entry of ordinal == released, frees the index pages that it ends, and returns its extent for the caller
 * to free. */
[[nodiscard]] cn_status tmp_index_release(struct tmp_stream *stream, uint64_t ordinal, uint64_t *extent);
/* Frees every extent that the index names from released on, and the pages of the index. */
void tmp_index_free(struct tmp_stream *stream);
/* For a loaded stream: nullptr, or why its height or root entries are not what the saver writes. */
const char *tmp_index_refusal(const struct tmp_stream *stream, uint64_t file_extents);

#endif
