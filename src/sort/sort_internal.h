/* The sorter's state and layouts, private to sort.c, sort_run.c and sort_merge.c. */
#ifndef CN_SORT_INTERNAL_H
#define CN_SORT_INTERNAL_H

#include "sort.h"

enum : uint32_t {
    SORT_KEY_MAX = SORT_PREFIX_MAX + SORT_REF_BYTES,
    SORT_ENTRY_BYTES = 20,
    SORT_ENTRY_PREFIX = 16,
    SORT_ENTRIES_PER_SLAB = MEM_SLAB_BYTES / SORT_ENTRY_BYTES,
    SORT_DESC_BYTES = TMP_SAVED_BYTES + 8,
    SORT_SEG_RUNS_MAX = 35,
    SORT_SEG_HEAD = 117,
    SORT_FAN_MAX = 32,
    SORT_BUFFERED_SLABS = 128, /* an area this large reserves and uses a batched output stream */
    SORT_FAN_WIDE = 128,
    SORT_INLINE = 256,
    SORT_DIR = MEM_SLAB_BYTES / sizeof(mem_slab),
    SORT_FRAMES_MAX = 64,
    SORT_BUDGET = 4096,
    SORT_CHUNK = 4096,
    SORT_HEADER_MAX = 14,
    SORT_TAIL_CACHE_BYTES = 2048,
    SORT_DEDUP_SLOTS = 16,
};

/* One merge input: its run, the stream and reader over it, and its head: the key, seq and payload length, the payload
 * still unread in the reader. left counts the records not yet taken, the head included. */
struct sort_input {
    struct tmp_stream stream;
    struct tmp_reader reader;
    uint8_t key[SORT_KEY_MAX];
    uint8_t desc[SORT_DESC_BYTES];
    uint64_t offset;
    uint32_t key_len;
    uint32_t payload_len;
    uint64_t seq;
    uint64_t left;
    bool open;
    bool has_head;
    bool parked;
};

/* A run list: segments on disk, newest first, and the descriptors not yet in a segment. Only the list being read uses
 * the read buffer and only the list being written uses the write buffer. */
struct sort_list {
    uint8_t head[SORT_DESC_BYTES];
    bool has_head;
    uint32_t pend;
    uint32_t read_pos;
    uint32_t read_count;
    uint64_t runs;
};

/* A quicksort range (PART) or a heap over one (HEAP), resumable at its stage. */
struct sort_frame {
    uint32_t low;
    uint32_t high;
    uint32_t depth;
    uint32_t idx;
    uint32_t jdx;
    uint8_t kind;
    uint8_t stage;
};

/* Everything the sorter keeps in its workspace slab. */
struct sort_work {
    uint8_t tail_a[SORT_CHUNK];
    uint8_t tail_b[SORT_CHUNK];
    uint8_t acc[SORT_CHUNK];
    uint8_t wbuf[SORT_CHUNK];
    uint8_t rbuf[SORT_CHUNK];
    struct sort_dir {
        mem_slab first[SORT_INLINE];
        mem_slab *pages[SORT_RUN_SLABS_MAX / SORT_DIR];
    } rec, ent;
    uint32_t dirs;
    uint8_t cache[2][SORT_TAIL_CACHE_BYTES];
    uint64_t cache_off[2];
    uint32_t cache_len[2]; /* 0 when the slot is empty */
    uint64_t dedup_hash[SORT_DEDUP_SLOTS]; /* long keys appended lately, by hash: an equal key reuses the copy */
    uint64_t dedup_off[SORT_DEDUP_SLOTS];
    uint32_t dedup_len[SORT_DEDUP_SLOTS]; /* 0 when the slot is empty */
    uint8_t last_key[SORT_KEY_MAX];
    uint8_t pend_key[SORT_KEY_MAX];
    struct sort_frame frames[SORT_FRAMES_MAX];
    struct sort_list lists[2];
    union {
        struct sort_input inputs[SORT_FAN_MAX];
        struct sort_range {
            struct sort_frame stack[SORT_FRAMES_MAX];
            uint32_t top;
        } ranges[8];
    };
    bool partitioned;
    struct sort_input *more[2];
    uint64_t prefix[SORT_FAN_WIDE];
    uint8_t losers[SORT_FAN_WIDE];
    bool built;
    bool tails;
    bool buffered;
    bool advance;
    const uint8_t *view;
    struct tmp_stream out_stream;
    struct tmp_stream keys;
    struct tmp_stream seg_stream;
    struct tmp_reader seg_reader;
    struct run_ctx quiet;
};
static_assert(sizeof(struct sort_work) <= MEM_SLAB_BYTES);
static_assert(sizeof(struct sort_input) <= 1024);

static inline struct sort_input *sort_input_at(struct sort_work *work, uint32_t idx)
{
    if (idx < SORT_FAN_MAX) return &work->inputs[idx];
    idx -= SORT_FAN_MAX;
    return &work->more[idx / 64][idx % 64];
}

enum sort_phase : uint8_t { SORT_PH_OPEN, SORT_PH_MERGE, SORT_PH_READY, SORT_PH_DONE };
enum sort_stage : uint8_t { SORT_ST_IDLE, SORT_ST_SORT, SORT_ST_WRITE };
enum sort_frame_kind : uint8_t { SORT_FRAME_PART, SORT_FRAME_HEAP };
enum sort_part_stage : uint8_t { SORT_PART_INIT, SORT_PART_I, SORT_PART_J };
enum sort_heap_stage : uint8_t { SORT_HEAP_BUILD, SORT_HEAP_EXTRACT };

/* The sorter's state inside its handle. */
struct sort_state {
    struct run_ctx *ctx;
    struct sort_spec spec;
    mem_slab work_slab;
    mem_slab out_slab;
    cn_status error;
    uint32_t fan;
    uint32_t rec_slabs;
    uint32_t growth;
    uint32_t ent_slabs;
    uint32_t rec_off;
    uint32_t ent_n;
    uint32_t cur;
    uint32_t budget;
    uint32_t frame_top;
    uint32_t stage;
    uint32_t write_pos;
    uint32_t mem_pos;
    uint32_t n_inputs;
    uint32_t out_key_len;
    uint32_t out_payload_len;
    uint32_t last_key_len;
    uint32_t pend_key_len;
    uint32_t pend_acc_len;
    uint64_t emitted;
    uint64_t pend_seq;
    uint64_t group_left;
    uint8_t phase;
    bool has_last;
    bool has_pend;
    bool has_out;
    bool mem_final;
    bool finishing;
    bool group_open;
    bool out_open;
    bool closing;
    bool parked;
    uint8_t park_saved[TMP_SAVED_BYTES];
};
static_assert(sizeof(struct sort_state) <= sizeof(struct sorter));

/* sort.c */
struct sort_work *sort_work_of(struct sort_state *sst);
bool sort_shape_ok(const struct sort_state *sst, uint32_t key_len, uint32_t payload_len);
cn_status sort_fail(struct sort_state *sst, cn_status status);
cn_status sort_cancel_check(struct sort_state *sst);
bool sort_record_fits(const struct sort_state *sst, uint32_t key_len, uint32_t payload_len, uint64_t seq);
uint32_t sort_header_put(uint8_t *dst, uint32_t key_len, uint32_t payload_len, uint64_t seq);
int sort_compare(struct sort_state *sst, const uint8_t *key_a, uint32_t a_len, uint64_t a_seq, const uint8_t *key_b,
                 uint32_t b_len, uint64_t b_seq);
uint8_t *sort_entry(struct sort_state *sst, uint32_t idx, uint32_t *offset);
void sort_area_release(struct sort_state *sst);
void sort_more_release(struct sort_state *sst);
uint32_t sort_area_budget(const struct sort_state *sst);
uint64_t sort_ref_offset(const uint8_t *ref);
uint32_t sort_ref_length(const uint8_t *ref);
cn_status sort_keys_read(struct sort_state *sst, uint64_t off, uint8_t *dst, uint32_t n);
int sort_tail_order(struct sort_state *sst, const uint8_t *key_a, const uint8_t *key_b);
struct base_error *sort_err_sink(struct sort_state *sst);
struct run_ctx *sort_quiet_ctx(struct sort_state *sst);

cn_status sort_area_add(struct sort_state *sst, const uint8_t *key, uint32_t key_len, uint64_t seq,
                        const uint8_t *payload, uint32_t payload_len, bool *stored);
cn_status sort_area_sort_step(struct sort_state *sst, bool *done);

/* sort_run.c: the record pipeline every output passes through, and the run writer. */
struct sort_src {
    const uint8_t *mem;
    struct tmp_reader *reader;
    uint32_t len;
};
cn_status sort_read_exact(struct sort_state *sst, struct tmp_reader *reader, uint8_t *dst, uint32_t n);
cn_status sort_read_head(struct sort_state *sst, struct tmp_reader *reader, uint32_t *key_len, uint32_t *payload_len,
                         uint64_t *seq, uint8_t *key);
void sort_view(const uint8_t *rec, uint32_t *key_len, uint32_t *payload_len, uint64_t *seq, const uint8_t **key,
               const uint8_t **payload);
cn_status sort_push(struct sort_state *sst, struct tmp_stream *out, const uint8_t *key, uint32_t key_len, uint64_t seq,
                    struct sort_src src);
cn_status sort_flush_pending(struct sort_state *sst, struct tmp_stream *out);
cn_status sort_drain(struct sort_state *sst, struct sort_src src);
cn_status sort_write_step(struct sort_state *sst, struct tmp_stream *out, uint32_t max_entries, bool *done);
cn_status sort_keys_equal(struct sort_state *sst, const uint8_t *key_a, uint32_t a_len, const uint8_t *key_b,
                          uint32_t b_len, bool *equal);

/* sort_merge.c: run lists, merge inputs, groups, and the final stream. */
cn_status sort_list_push(struct sort_state *sst, uint32_t which, const uint8_t *desc);
cn_status sort_list_flush(struct sort_state *sst, uint32_t which);
cn_status sort_list_pop(struct sort_state *sst, uint32_t which, uint8_t *desc, bool *got);
void sort_list_free(struct sort_state *sst, uint32_t which);
void sort_segment_drop_runs(struct sort_state *sst, const uint8_t *desc);
cn_status sort_input_open(struct sort_state *sst, uint32_t idx);
void sort_input_close(struct sort_state *sst, uint32_t idx);
cn_status sort_pull_one(struct sort_state *sst, struct tmp_stream *out, bool *pulled);
cn_status sort_group_pop(struct sort_state *sst, uint32_t count);
cn_status sort_group_step(struct sort_state *sst, bool *done);
cn_status sort_spill_advance(struct sort_state *sst, bool *done);
cn_status sort_input_restore(struct sort_state *sst, uint32_t idx);
cn_status sort_park_read(struct sort_state *sst, struct tmp_reader *image);
void sort_park_inputs_drop(struct sort_state *sst);
cn_status sort_merge_step(struct sort_state *sst, bool *ready);
uint8_t *sort_record_at(struct sort_state *sst, uint32_t off);
struct run_ctx *sort_quiet_ctx(struct sort_state *sst);
struct base_error *sort_err_sink(struct sort_state *sst);
cn_status sort_slab_take(struct sort_state *sst, mem_slab *out);

#endif
