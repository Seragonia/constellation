/* Layer 5: the extents of the temp file, byte streams over them, and pages for paged state. For engine workers that
 * hold no latch and at most 8 pins, since every call may wait for I/O, with one task at a time per stream or reader. */
#ifndef CN_TMP_H
#define CN_TMP_H

#include "base.h"
#include "buf.h"

enum : uint32_t {
    TMP_EXTENT_BYTES = 65536,
    TMP_HEADER_BYTES = 16,
    TMP_PAYLOAD_BYTES = TMP_EXTENT_BYTES - TMP_HEADER_BYTES,
    TMP_EXTENT_PAGES = TMP_EXTENT_BYTES / FMT_PAGE_SIZE,
    TMP_ROOT_ENTRIES = 8,
    TMP_SAVED_BYTES = 104,
    TMP_DEPTH = 16,
};

enum tmp_mode : uint8_t { TMP_REWINDABLE, TMP_FORWARD };

struct tmp_stats {
    uint64_t extents_used; /* handed out, or lost to a failed trunk transfer */
    uint64_t extents_peak;
    uint64_t extents_free;
    uint64_t file_extents;
    uint64_t database_bytes, max_bytes;
};

/* One slab holding one extent of a stream. */
struct tmp_window {
    mem_slab slab;
    uint32_t ordinal;
    uint32_t next;
};

/* Plain data that the caller owns; only tmp_ calls change it. */
struct tmp_stream {
    struct run_ctx ctx;
    struct tmp_batch *writer;
    mem_slab tail;
    struct tmp_window cache;
    uint64_t id;
    uint64_t length;
    uint64_t released;
    uint64_t completed;
    uint64_t tail_extent;
    uint64_t root[TMP_ROOT_ENTRIES];
    cn_status status;
    uint8_t mode;
    uint8_t height;
    bool sealed;
    bool grows; /* its writer may grow the grant by TMP_DEPTH slabs once the stream spills */
};

struct tmp_reader {
    struct tmp_stream *stream;
    struct tmp_batch *ahead;
    struct tmp_window window;
    uint64_t pos;
};

/* file is open for direct reads and writes. It is attached to pool here, and the space takes one slab of account. A
 * temp_max_bytes of 0 means the largest file. CN_ERR_SECTOR_SIZE for a logical sector above FMT_PAGE_SIZE, CN_ERR_BUSY
 * when the pool has no slot left. */
[[nodiscard]] cn_status tmp_space_open(mem_runtime *runtime, mem_account account, struct sch *sch, buf_pool *pool,
                                       os_file *file, uint64_t temp_max_bytes, struct tmp_space **out);
/* Called after every stream was dropped and every page freed. Detaches the file, which the caller then closes. */
void tmp_space_close(struct tmp_space *space);
/* The pool slot of the temp file, in which temp pages are fixed. */
uint8_t tmp_space_slot(const struct tmp_space *space);
/* A fresh id from the counter of stream ids, for the tree id of temp pages. */
uint64_t tmp_space_new_id(struct tmp_space *space);
void tmp_space_stats(struct tmp_space *space, struct tmp_stats *out);
[[nodiscard]] cn_status tmp_database_resize(struct tmp_space *space, os_file *file, uint64_t bytes);

/* Errors of every stream call: CN_ERR_TEMP_FULL, CN_ERR_CORRUPT_TEMP, the I/O errors, CN_ERR_NO_FRAME, and the slab
 * errors of mem_slab_get; ctx->error holds the message. Once an extent write has failed or the space was full, every
 * later call returns that error. Any other failed append or seal leaves the stream as it was, unless the append
 * completed an extent first. A failed read moves nothing. Release with tmp_stream_drop, which never writes
 * ctx->error. */
[[nodiscard]] cn_status tmp_stream_create(struct run_ctx *ctx, enum tmp_mode mode, struct tmp_stream *stream);
/* Uses up to TMP_DEPTH extra slabs from the caller's reserved share. */
void tmp_stream_buffer(struct tmp_stream *stream);
/* Past its first extent, the writer asks the grant for TMP_DEPTH more slabs, which are returned at seal or drop. */
static inline void tmp_stream_grow(struct tmp_stream *stream)
{
    stream->grows = true;
}
/* Reads ahead in slabs slabs from the caller's reserved share, one meta slab among them: 2, 4, 8 or TMP_DEPTH. */
void tmp_reader_buffer(struct tmp_reader *reader, uint32_t slabs);
struct sch *tmp_scheduler(struct tmp_space *space);
/* Buffered in the stream's account from the first byte to the seal. */
[[nodiscard]] cn_status tmp_stream_append(struct tmp_stream *stream, cn_slice bytes);
[[nodiscard]] cn_status tmp_stream_seal(struct tmp_stream *stream);
/* The reader starts at the oldest readable byte and holds one slab until tmp_reader_close. */
[[nodiscard]] cn_status tmp_reader_open(struct tmp_stream *stream, struct tmp_reader *reader);
/* Call it before the stream is dropped: closing a reader of a dropped stream traps. */
void tmp_reader_close(struct tmp_reader *reader);
/* Reads min(cap, bytes left); CN_EOF with *n 0 only at the end of a sealed stream. In TMP_FORWARD mode, it first frees
 * the extents that earlier reads have passed, and at the end all of them. */
[[nodiscard]] cn_status tmp_stream_read(struct tmp_reader *reader, uint8_t *dst, uint32_t cap, uint32_t *n);
/* Moves the reader forward to pos, at most the length of the stream, as reads of the bytes between would. */
void tmp_reader_skip_to(struct tmp_reader *reader, uint64_t pos);
/* Borrows the rest of the current extent until the reader moves to another. */
cn_slice tmp_reader_view(const struct tmp_reader *reader);
/* Reads min(cap, length - offset) for an offset in [retained, length]. The first call that reaches the disk takes one
 * slab, held until the drop. */
[[nodiscard]] cn_status tmp_stream_read_at(struct tmp_stream *stream, uint64_t offset, uint8_t *dst, uint32_t cap,
                                           uint32_t *n);
/* tmp_stream_read_at of exactly n bytes; CN_ERR_CORRUPT_TEMP when the stream ends before them. */
[[nodiscard]] cn_status tmp_stream_read_exact(struct tmp_stream *stream, uint64_t offset, uint8_t *dst, uint32_t n);
/* TMP_FORWARD only: frees the written extents that end at or below offset. */
void tmp_stream_release_below(struct tmp_stream *stream, uint64_t offset);
[[nodiscard]] cn_status tmp_stream_rewind(struct tmp_reader *reader);
/* Frees every extent that the stream still owns, and its slabs, once its readers are closed; safe on a zeroed
 * stream. */
void tmp_stream_drop(struct tmp_stream *stream);
/* Keeps a sealed stream, with no error and no reader open, as bytes: gives back its slabs and zeroes the stream, so
 * only the bytes own its extents. */
void tmp_stream_save(struct tmp_stream *stream, uint8_t out[TMP_SAVED_BYTES]);
/* The saved stream again, in the same space, for reads from retained and a drop. CN_ERR_CORRUPT_TEMP for bytes that
 * tmp_stream_save would not write. */
[[nodiscard]] cn_status tmp_stream_load(struct run_ctx *ctx, const uint8_t saved[TMP_SAVED_BYTES],
                                        struct tmp_stream *stream);

/* Takes and frees a whole extent of TMP_EXTENT_PAGES pages. n, from 1 to TMP_EXTENT_PAGES, is the number of pages that
 * the caller will use from first, for buf_new at tmp_space_slot. tmp_pages_free takes back the same first and n, with
 * none of the pages fixed and with no latch held. */
[[nodiscard]] cn_status tmp_pages_alloc(struct run_ctx *ctx, uint32_t n, uint64_t *first);
void tmp_pages_free(struct run_ctx *ctx, uint64_t first, uint32_t n);

#endif
