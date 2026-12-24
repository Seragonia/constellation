#ifndef CN_IO_JSON_H
#define CN_IO_JSON_H
#include "io_read.h"

/* Work arrays reused across calls; nesting depth and member counts have no limit. */
struct io_json_work {
    struct pc_array frames;
    struct pc_array sizes;
    struct pc_array members;
    const struct run_ctx *ctx;
    bool open;
};
cn_status io_json_work_open(struct io_json_work *w, struct run_ctx *ctx);
void io_json_work_close(struct io_json_work *w); /* safe on a zeroed or closed one */

enum io_json_kind : uint8_t {
    IO_JSON_NULL = 1,
    IO_JSON_FALSE,
    IO_JSON_TRUE,
    IO_JSON_NUMBER,
    IO_JSON_STRING,
    IO_JSON_ARRAY,
    IO_JSON_OBJECT
};

/* pos moved past JSON whitespace: space, tab, LF, CR. */
uint64_t io_json_ws(struct io_nt_line *line, uint64_t pos);

/* Checks the whole of the one value that starts at pos (no whitespace before it) and gives its *kind; *end is just
 * after it. Text that is not JSON, or a float past the double range, gives CN_ERR_IMPORT_CORRUPT with *err_pos (the
 * offending byte) and *reason (a static string); a line read error (line->status != CN_OK after io_nt_at returned -1)
 * is returned as that status. */
cn_status io_json_check(struct io_nt_line *line, struct io_json_work *w, uint64_t pos, uint64_t *end, uint8_t *kind,
                        uint64_t *err_pos, const char **reason);

/* Gives piece the decoded bytes of the checked string whose opening quote is at pos, in pieces of at most cap bytes
 * copied through buf; *len is its decoded length (len may be null). */
cn_status io_json_string(struct io_nt_line *line, uint64_t pos, uint8_t *buf, uint32_t cap, io_piece_fn *piece,
                         void *ctx, uint64_t *len);

/* Gives each member of the checked object at pos ('{'), in document order. */
typedef cn_status io_json_member_fn(void *ctx, uint64_t key_pos, uint64_t value_pos, uint64_t value_end);
cn_status io_json_members(struct io_nt_line *line, struct io_json_work *w, uint64_t pos, io_json_member_fn *member,
                          void *ctx);

/* The checked number at pos as a double; CN_ERR_IMPORT_CORRUPT past the double range. */
cn_status io_json_float(struct io_nt_line *line, uint64_t pos, double *out);

/* The checked value at pos as a value. Scalars come back in *out without the builder: null, false, true; an integer
 * (no fraction, no exponent) as INTEGER when it fits int64, else as DECIMAL by val_dec_parse, in scratch when it fits
 * IO_JSON_SCRATCH bytes; a number with a fraction or an exponent as FLOAT; a string of at most FMT_INLINE_VALUE_MAX
 * decoded bytes as STRING with u.s in scratch. A longer decimal or string, an array (LIST) and an object (MAP) are
 * built in *builder, which this opens; *out is then what val_builder_finish gave (inline, or FMT_TAG_LOB_REF for a temp
 * large value), and the caller closes the builder after using *out. *built tells which; on an error nothing is open. */
enum : uint32_t { IO_JSON_SCRATCH = FMT_INLINE_VALUE_MAX + 16 };
cn_status io_json_value(struct run_ctx *ctx, struct io_nt_line *line, struct io_json_work *w, uint64_t pos,
                        uint8_t *scratch, struct val_builder *builder, bool *built, val_ref *out);

/* The JSON Lines reader's work area in the window: the JSON arrays, the column index by name and the row being read. */
struct io_jsonl {
    struct io_json_work json;
    struct pc_array slots; /* open addressing: column + 1 at its name's hash */
    struct pc_array cells; /* per column: the stamp of the row that set it and its value's position */
    uint64_t stamp;
    uint32_t n_slots;
    uint32_t hint; /* the column after the last one found: keys usually come in column order */
    bool slots_open;
    bool cells_open;
};
#endif
