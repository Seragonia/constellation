/* Helpers for the alg tests: the graph double, argument values and a run driver. */
#ifndef CN_ALG_TEST_H
#define CN_ALG_TEST_H

#include "alg_internal.h"
#include "cn_test.h"
#include "sort/sort_test.h"

#include <math.h>

enum : uint64_t { ALG_TEST_GRAPH = 3, ALG_TEST_WEIGHT = 7 };
enum : uint32_t { ALG_TEST_ROWS_MAX = 1u << 20 };

/* The graph of the double: nodes with a set of label bits, and relationships with an optional weight. */
void dg_reset(void);
void dg_node(uint64_t id, uint64_t labels);
/* weight: an encoded value (or nullptr for none). */
void dg_rel_enc(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, const uint8_t *weight, uint32_t len);
void dg_rel(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id);
void dg_rel_w(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, double weight);
void dg_rel_i(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, int64_t weight);
void dg_rel_dec(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, const char *weight);
void dg_finish(void); /* sorts the keyspaces; call after the last add */
uint32_t dg_open_iters(void);

/* A row as the tests compare it: ids for nodes and relationships, and the value bits otherwise. */
struct alg_test_row {
    struct alg_pos pos;
    uint8_t tag[3];
    int64_t i[3];
    double f[3];
};

struct alg_test {
    struct sort_test base;
    struct alg_test_row *rows;
    uint64_t n_rows;
    uint32_t pending_every; /* a sink that answers CN_PENDING every this many rows; 0 never */
    mem_account hog;        /* alg_test_hold's */
    bool park_each_turn;
    bool resume_each_unit; /* saves the state at every unit end and goes on in a fresh run restored from it */
    uint32_t resumes;
    uint8_t list_buf[4][1024];
    uint32_t steps;
    uint32_t base_slabs, max_slabs; /* the account's slabs before the run, and the most after any turn */
};

struct alg_test_text {
    struct val_sink base;
    uint8_t *ptr;
    uint32_t len;
};

static inline cn_status alg_test_text_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct alg_test_text *text = (struct alg_test_text *)sink;
    if (n > 18 - text->len) return CN_ERR_INTERNAL;
    memcpy(text->ptr + text->len, bytes, n);
    text->len += n;
    return CN_OK;
}

/* A decimal of at most 18 digits as its digits and, in scale, the power of ten that divides them; scale -1 if longer.
 */
static inline void alg_test_decimal(const val_ref *value, int64_t *digits, double *scale)
{
    uint8_t text[24];
    struct alg_test_text sink = {{alg_test_text_write}, text, 0};
    bool negative = false;
    int64_t power = 0;
    *digits = 0;
    *scale = -1.0;
    if (val_dec_digits(value, &negative, &power, &sink.base) != CN_OK) return;
    for (uint32_t i = 0; i < sink.len; i++) *digits = *digits * 10 + (text[i] - '0');
    if (negative) *digits = -*digits;
    *scale = (double)power;
}

static inline cn_status alg_test_sink_row(void *ctx, struct alg_pos pos, const val_ref *row, uint32_t n)
{
    struct alg_test *test = ctx;
    if (test->n_rows == ALG_TEST_ROWS_MAX) return CN_ERR_INTERNAL;
    struct alg_test_row *out = &test->rows[test->n_rows++];
    *out = (struct alg_test_row){.pos = pos};
    for (uint32_t col = 0; col < n && col < 3; col++) {
        out->tag[col] = row[col].tag;
        if (row[col].tag == FMT_TAG_NODE)
            memcpy(&out->i[col], row[col].u.raw + 8, 8);
        else if (row[col].tag == FMT_TAG_RELATIONSHIP)
            memcpy(&out->i[col], row[col].u.raw + 32, 8);
        else if (row[col].tag == FMT_TAG_FLOAT)
            out->f[col] = row[col].u.f;
        else if (row[col].tag == FMT_TAG_INTEGER)
            out->i[col] = row[col].u.i;
        else if (row[col].tag == FMT_TAG_DECIMAL)
            alg_test_decimal(&row[col], &out->i[col], &out->f[col]);
    }
    return test->pending_every != 0 && test->n_rows % test->pending_every == 0 ? CN_PENDING : CN_OK;
}

/* Value buffers. */
struct alg_test_buf {
    struct val_sink base;
    uint8_t *ptr;
    uint32_t len, cap;
};

static inline cn_status alg_test_buf_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct alg_test_buf *buf = (struct alg_test_buf *)sink;
    if (n > buf->cap - buf->len) return CN_ERR_INTERNAL;
    memcpy(buf->ptr + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

/* A list body of integers in out (cap bytes). */
static inline val_ref alg_test_list(uint8_t *out, uint32_t cap, const uint64_t *ids, uint32_t n)
{
    uint8_t items[900];
    struct alg_test_buf items_buf = {{alg_test_buf_write}, items, 0, sizeof items};
    for (uint32_t i = 0; i < n; i++) {
        val_ref item = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)ids[i]};
        CN_ASSERT(val_encode(&item, &items_buf.base) == CN_OK);
    }
    base_wcursor cur = {out, out + cap};
    CN_ASSERT(base_wr_leb128(&cur, n) && base_wr_leb128(&cur, items_buf.len));
    memcpy(cur.p, items, items_buf.len);
    uint32_t len = (uint32_t)(cur.p - out) + items_buf.len;
    return (val_ref){.tag = FMT_TAG_LIST, .u.s = {out, len}};
}

/* An options map. The values are encoded val_refs, given with their keys. */
static inline val_ref alg_test_map(uint8_t *out, uint32_t cap, const char *const *keys, const val_ref *values,
                                   uint32_t n)
{
    uint8_t entries[900];
    struct alg_test_buf buf = {{alg_test_buf_write}, entries, 0, sizeof entries};
    for (uint32_t i = 0; i < n; i++) {
        uint8_t len_bytes[10];
        base_wcursor len_cur = {len_bytes, len_bytes + sizeof len_bytes};
        CN_ASSERT(base_wr_leb128(&len_cur, strlen(keys[i])));
        CN_ASSERT(alg_test_buf_write(&buf.base, len_bytes, (uint32_t)(len_cur.p - len_bytes)) == CN_OK);
        CN_ASSERT(alg_test_buf_write(&buf.base, (const uint8_t *)keys[i], (uint32_t)strlen(keys[i])) == CN_OK);
        CN_ASSERT(val_encode(&values[i], &buf.base) == CN_OK);
    }
    base_wcursor cur = {out, out + cap};
    CN_ASSERT(base_wr_leb128(&cur, n) && base_wr_leb128(&cur, buf.len));
    memcpy(cur.p, entries, buf.len);
    return (val_ref){.tag = FMT_TAG_MAP, .u.s = {out, (uint32_t)(cur.p - out) + buf.len}};
}

static inline val_ref alg_test_int(int64_t val)
{
    return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = val};
}

static inline val_ref alg_test_float(double val)
{
    return (val_ref){.tag = FMT_TAG_FLOAT, .u.f = val};
}

static inline val_ref alg_test_str(const char *text)
{
    return (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
}

static inline struct alg_args alg_test_args(void)
{
    return (struct alg_args){.labels = {.tag = FMT_TAG_NULL},
                             .types = {.tag = FMT_TAG_NULL},
                             .sources = {.tag = FMT_TAG_NULL},
                             .options = {.tag = FMT_TAG_NULL},
                             .graph = ALG_TEST_GRAPH,
                             .dir = ALG_DIR_OUT};
}

static inline struct alg_input alg_test_input(struct alg_test *test)
{
    return (struct alg_input){.view = nullptr, .ctx = &test->base.base.ctx};
}

/* Leaves room slabs that a grant can grow by, until alg_test_release. */
static inline bool alg_test_hold(struct alg_test *test, uint32_t room)
{
    mem_runtime *runtime = test->base.base.base.runtime;
    const uint32_t available = mem_grow_preview(runtime);
    return available >= room && mem_account_open(runtime, 0, 0, &test->hog) == CN_OK &&
           mem_grant_grow(runtime, test->hog, available - room) && mem_grow_preview(runtime) == room;
}

static inline void alg_test_release(struct alg_test *test)
{
    if (test->hog != 0) mem_account_close(test->base.base.base.runtime, test->hog);
    test->hog = 0;
}

/* A state image in memory. */
struct alg_test_image {
    uint8_t *buf;
    size_t len, cap, at;
};

static inline cn_status alg_test_image_write(void *ctx, cn_slice bytes)
{
    struct alg_test_image *img = ctx;
    if (img->len + bytes.len > img->cap) {
        size_t cap = img->cap * 2 + bytes.len + 4096;
        uint8_t *buf = realloc(img->buf, cap);
        if (buf == nullptr) return CN_ERR_INTERNAL;
        img->buf = buf;
        img->cap = cap;
    }
    memcpy(img->buf + img->len, bytes.ptr, bytes.len);
    img->len += bytes.len;
    return CN_OK;
}

static inline cn_status alg_test_image_read(void *ctx, uint8_t *dst, uint32_t n)
{
    struct alg_test_image *img = ctx;
    if (n > img->len - img->at) return CN_ERR_CORRUPT_PAGE;
    memcpy(dst, img->buf + img->at, n);
    img->at += n;
    return CN_OK;
}

/* Saves the run's state, closes the run and continues in a new one restored from the image. */
static inline cn_status alg_test_resume(struct alg_test *test, struct alg_run *run, const struct alg_desc *desc,
                                        const struct alg_args *args, const struct alg_input *input,
                                        const struct alg_sink *sink)
{
    static struct alg_test_image img;
    img.len = img.at = 0;
    const struct alg_image_io image_io = {alg_test_image_write, alg_test_image_read, &img};
    for (bool saved = false; !saved;) CN_TRY(alg_run_save(run, &image_io, &saved));
    alg_run_close(run);
    CN_TRY(alg_run_open(run, desc, args, input, sink));
    alg_run_restore(run, &image_io);
    test->resumes++;
    return CN_OK;
}

/* Runs desc to the end.  Rows land in test->rows. */
static inline cn_status alg_test_run(struct alg_test *test, const char *name, const struct alg_args *args)
{
    const struct alg_desc *desc = alg_find((cn_slice){(const uint8_t *)name, strlen(name)});
    if (desc == nullptr) return CN_ERR_NOT_FOUND;
    test->n_rows = 0;
    test->steps = 0;
    struct alg_input input = alg_test_input(test);
    const struct alg_sink sink = {alg_test_sink_row, test};
    struct alg_run run;
    test->base_slabs = test->max_slabs = tmp_test_slabs(&test->base.base);
    CN_TRY(alg_run_open(&run, desc, args, &input, &sink));
    test->resumes = 0;
    if (test->resume_each_unit) alg_run_stop_at_units(&run);
    cn_status status = CN_OK;
    for (bool done = false; !done;) {
        status = alg_run_step(&run, nullptr, &done);
        test->steps++;
        uint32_t slabs = tmp_test_slabs(&test->base.base);
        if (slabs > test->max_slabs) test->max_slabs = slabs;
        if (status == CN_PENDING) status = CN_OK;
        if (status != CN_OK) break;
        if (test->resume_each_unit && !done && alg_run_at_unit(&run)) {
            status = alg_test_resume(test, &run, desc, args, &input, &sink);
            if (status != CN_OK) break;
        }
        if (test->park_each_turn && !done) {
            status = alg_run_park(&run);
            if (status == CN_OK) status = alg_run_unpark(&run);
            if (status != CN_OK) break;
        }
    }
    alg_run_close(&run);
    return status;
}

static inline cn_status alg_test_start(struct alg_test *test)
{
    static struct alg_test_row rows[ALG_TEST_ROWS_MAX];
    memset(test, 0, sizeof *test);
    CN_TRY(sort_test_start(&test->base, 0));
    test->rows = rows;
    return CN_OK;
}

static inline void alg_test_stop(struct alg_test *test)
{
    alg_test_release(test);
    sort_test_stop(&test->base);
}

/* Runs body on worker of test's pool. */
static inline bool alg_test_body(void (*body)(void *, uint32_t, int *))
{
    static struct alg_test test;
    if (alg_test_start(&test) != CN_OK) return false;
    bool ok = buf_test_run(&test.base.base.base, 1, body, &test);
    alg_test_stop(&test);
    return ok;
}

static inline bool alg_test_rows_equal(const struct alg_test_row *lhs, const struct alg_test_row *rhs, uint64_t n)
{
    for (uint64_t row = 0; row < n; row++) {
        const struct alg_test_row *one = &lhs[row], *two = &rhs[row];
        if (one->pos.major != two->pos.major || one->pos.minor != two->pos.minor) return false;
        for (uint32_t col = 0; col < 3; col++)
            if (one->tag[col] != two->tag[col] || one->i[col] != two->i[col] || one->f[col] != two->f[col])
                return false;
    }
    return true;
}

/* The row whose first column is node id, or nullptr. */
static inline const struct alg_test_row *alg_test_find(const struct alg_test *test, int64_t id)
{
    for (uint64_t row = 0; row < test->n_rows; row++)
        if (test->rows[row].i[0] == id) return &test->rows[row];
    return nullptr;
}

#endif
