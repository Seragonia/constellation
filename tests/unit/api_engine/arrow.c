/* cn_result_arrow_stream on the real engine: the schema from the plan and the first batch, the Arrow form of each type,
 * arrays cut to one slab, the three large_values options, the credit, and every byte given back. */
#include "engine_test.h"

#include "cn_arrow_abi.h"
#include "constellation_arrow.h"

#include <errno.h>
#include <stdlib.h>

struct query {
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    struct ArrowArrayStream stream;
};

static bool query_prepare(struct query *q, const char *name, const char *text)
{
    scratch_path(q->path, sizeof q->path, name);
    return db_open_at(q->path, &q->database) == CN_OK && cn_connect(q->database, &q->conn, nullptr) == CN_OK &&
           cn_prepare(q->conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &q->stmt, nullptr) == CN_OK;
}

static bool query_stream(struct query *q, uint32_t large_values, const cn_arrow_allocator *allocator)
{
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = large_values, .allocator = allocator};
    return cn_execute(q->stmt, &q->result, nullptr) == CN_OK &&
           cn_result_arrow_stream(q->result, &options, &q->stream, nullptr) == CN_OK;
}

static bool query_open(struct query *q, const char *name, const char *text)
{
    return query_prepare(q, name, text) && query_stream(q, CN_ARROW_ERROR, nullptr);
}

/* Closes everything. Returns true when no handle is left and the file is gone. */
static bool query_close(struct query *q)
{
    if (q->stream.release != nullptr) q->stream.release(&q->stream);
    bool ok = cn_result_close(q->result) == CN_OK && cn_stmt_close(q->stmt) == CN_OK &&
              cn_disconnect(q->conn) == CN_OK && all_closed(q->database);
    ok = cn_close(q->database) == CN_OK && ok;
    return cn_test_remove(q->path) && ok;
}

static bool is_valid(const struct ArrowArray *a, int64_t i)
{
    const uint8_t *bits = a->buffers[0];
    return bits == nullptr || (bits[(a->offset + i) >> 3] >> ((a->offset + i) & 7) & 1);
}

static int64_t i64_at(const struct ArrowArray *a, int64_t i)
{
    return ((const int64_t *)a->buffers[1])[a->offset + i];
}

static int32_t i32_at(const struct ArrowArray *a, int64_t i)
{
    return ((const int32_t *)a->buffers[1])[a->offset + i];
}

/* A large_utf8 or large_binary entry. */
static bool large_text_is(const struct ArrowArray *a, int64_t i, const char *text, uint64_t len)
{
    const int64_t *offsets = a->buffers[1];
    const char *data = a->buffers[2];
    const int64_t from = offsets[a->offset + i], to = offsets[a->offset + i + 1];
    return (uint64_t)(to - from) == len && memcmp(data + from, text, len) == 0;
}

static bool text_is(const struct ArrowArray *a, int64_t i, const char *text)
{
    const int32_t *offsets = a->buffers[1];
    const char *data = a->buffers[2];
    const int32_t from = offsets[a->offset + i], to = offsets[a->offset + i + 1];
    return (size_t)(to - from) == strlen(text) && memcmp(data + from, text, strlen(text)) == 0;
}

static int said(struct query *q, int rc)
{
    if (rc != 0) printf("  stream: %d %s\n", rc, q->stream.get_last_error(&q->stream));
    return rc;
}

static bool format_is(const struct ArrowSchema *s, const char *format)
{
    return strcmp(s->format, format) == 0;
}

CN_TEST(u_api_engine_arrow_ints)
{
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray array;
    CN_CHECK(query_open(&q, "arrow_ints", "UNWIND range(1, 3000) AS i RETURN i"));
    CN_CHECK(said(&q, q.stream.get_schema(&q.stream, &schema)) == 0);
    CN_CHECK(format_is(&schema, "+s") && schema.n_children == 1 && strcmp(schema.children[0]->name, "i") == 0);
    CN_CHECK(format_is(schema.children[0], "l"));
    schema.release(&schema);
    int64_t rows = 0, sum = 0, last = 0;
    for (;;) {
        CN_CHECK(q.stream.get_next(&q.stream, &array) == 0);
        if (array.release == nullptr) break;
        CN_CHECK(array.n_children == 1 && array.children[0]->length == array.length);
        for (int64_t i = 0; i < array.length; i++) sum += last = i64_at(array.children[0], i);
        rows += array.length;
        array.release(&array);
        CN_CHECK(array.release == nullptr);
    }
    CN_CHECK(rows == 3000 && sum == 4501500 && last == 3000);
    // After the end the stream keeps ending.
    CN_CHECK(q.stream.get_next(&q.stream, &array) == 0 && array.release == nullptr);
    CN_CHECK(query_close(&q));
}

/* The Arrow form of each scalar type, and of a list and a map of mixed values. */
CN_TEST(u_api_engine_arrow_types)
{
    static const char text[] =
        "RETURN 1 AS i, 2.5 AS f, true AS b, 'été' AS s, date('2024-02-29') AS d, localtime('12:00:01') AS lt, "
        "localdatetime('2024-01-02T03:04:05') AS ldt, duration({months: 14, days: -3, seconds: 7, nanoseconds: 500}) "
        "AS du, [1, 2, 3] AS l, {b: 1, a: 'x'} AS m, null AS n, 1.5e0 AS g";
    static const char *const formats[] = {"l", "g", "b", "U", "tdD", "ttn", "tsn:", "+s", "+L", "+m", "n", "g"};
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray array, end;
    CN_CHECK(query_open(&q, "arrow_types", text));
    CN_CHECK(said(&q, q.stream.get_schema(&q.stream, &schema)) == 0 && schema.n_children == 12);
    for (uint32_t i = 0; i < 12; i++) CN_CHECK(format_is(schema.children[i], formats[i]));
    CN_CHECK(format_is(schema.children[8]->children[0], "l"));
    const struct ArrowSchema *entries = schema.children[9]->children[0];
    CN_CHECK(entries->n_children == 2 && format_is(entries->children[0], "u"));
    CN_CHECK(format_is(entries->children[1], "+ud:0,1,2"));
    schema.release(&schema);
    CN_CHECK(q.stream.get_next(&q.stream, &array) == 0 && array.release != nullptr && array.length == 1);
    struct ArrowArray **c = array.children;
    CN_CHECK(i64_at(c[0], 0) == 1 && ((const double *)c[1]->buffers[1])[0] == 2.5);
    CN_CHECK((((const uint8_t *)c[2]->buffers[1])[0] & 1) == 1);
    CN_CHECK(large_text_is(c[3], 0, "été", strlen("été")));
    CN_CHECK(i32_at(c[4], 0) == 19782);
    CN_CHECK(i64_at(c[5], 0) == 43201000000000ll);
    CN_CHECK(i64_at(c[6], 0) == (19724ll * 86400 + 11045) * 1000000000ll);
    CN_CHECK(i64_at(c[7]->children[0], 0) == 14 && i64_at(c[7]->children[1], 0) == -3);
    CN_CHECK(i64_at(c[7]->children[2], 0) == 7 && i32_at(c[7]->children[3], 0) == 500);
    CN_CHECK(c[8]->children[0]->length == 3 && i64_at(c[8]->children[0], 2) == 3);
    // Map keys are in byte order, and the values are a union of int64 (type 1) and large_utf8 (type 2).
    const struct ArrowArray *pairs = c[9]->children[0], *values = pairs->children[1];
    CN_CHECK(pairs->length == 2 && text_is(pairs->children[0], 0, "a") && text_is(pairs->children[0], 1, "b"));
    const int8_t *types = values->buffers[0];
    const int32_t *at = values->buffers[1];
    CN_CHECK(types[0] == 2 && large_text_is(values->children[2], at[0], "x", 1));
    CN_CHECK(types[1] == 1 && i64_at(values->children[1], at[1]) == 1);
    CN_CHECK(c[10]->length == 1 && c[10]->null_count == 1 && c[10]->n_buffers == 0);
    CN_CHECK(is_valid(c[0], 0) && is_valid(c[9], 0));
    CN_CHECK(q.stream.get_next(&q.stream, &end) == 0 && end.release == nullptr);
    array.release(&array);
    CN_CHECK(query_close(&q));
}

/* A column of several types is a dense union of them and null. */
CN_TEST(u_api_engine_arrow_union)
{
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray array;
    CN_CHECK(query_open(&q, "arrow_union", "UNWIND [1, 'a', null, 2.5] AS x RETURN x"));
    CN_CHECK(q.stream.get_schema(&q.stream, &schema) == 0);
    const struct ArrowSchema *x = schema.children[0];
    CN_CHECK(format_is(x, "+ud:0,1,2,3") && x->n_children == 4);
    CN_CHECK(format_is(x->children[0], "n") && format_is(x->children[1], "l"));
    CN_CHECK(format_is(x->children[2], "g") && format_is(x->children[3], "U"));
    schema.release(&schema);
    CN_CHECK(q.stream.get_next(&q.stream, &array) == 0 && array.length == 4);
    const struct ArrowArray *u = array.children[0];
    const int8_t *types = u->buffers[0];
    const int32_t *at = u->buffers[1];
    CN_CHECK(u->n_buffers == 2 && types[0] == 1 && types[1] == 3 && types[2] == 0 && types[3] == 2);
    CN_CHECK(i64_at(u->children[1], at[0]) == 1 && large_text_is(u->children[3], at[1], "a", 1));
    CN_CHECK(((const double *)u->children[2]->buffers[1])[at[3]] == 2.5);
    array.release(&array);
    CN_CHECK(query_close(&q));
}

/* A node and a relationship: their identity fields, with a node's labels and a relationship's type read through
 * cn_element_open. */
CN_TEST(u_api_engine_arrow_elements)
{
    static const char create[] = "CREATE (:A:X {x: 1})-[:R]->(:B)";
    static const char match[] = "MATCH (a:A)-[r:R]->(b) RETURN a, r";
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray array;
    CN_CHECK(query_prepare(&q, "arrow_elements", create) && cn_execute(q.stmt, &q.result, nullptr) == CN_OK);
    CN_CHECK(cn_result_close(q.result) == CN_OK && cn_stmt_close(q.stmt) == CN_OK);
    CN_CHECK(cn_prepare(q.conn, CN_LANG_OPENCYPHER, match, strlen(match), 0, &q.stmt, nullptr) == CN_OK);
    CN_CHECK(query_stream(&q, CN_ARROW_ERROR, nullptr));
    CN_CHECK(said(&q, q.stream.get_schema(&q.stream, &schema)) == 0 && schema.n_children == 2);
    const struct ArrowSchema *a = schema.children[0], *r = schema.children[1];
    CN_CHECK(format_is(a, "+s") && a->n_children == 3 && format_is(a->children[2], "+l"));
    CN_CHECK(format_is(r, "+s") && r->n_children == 5 && format_is(r->children[4], "u"));
    schema.release(&schema);
    CN_CHECK(said(&q, q.stream.get_next(&q.stream, &array)) == 0 && array.length == 1);
    const struct ArrowArray *node = array.children[0], *rel = array.children[1];
    const struct ArrowArray *labels = node->children[2];
    CN_CHECK(i32_at(labels, 1) - i32_at(labels, 0) == 2);
    CN_CHECK(text_is(labels->children[0], 0, "A") && text_is(labels->children[0], 1, "X"));
    CN_CHECK(text_is(rel->children[4], 0, "R"));
    CN_CHECK(i64_at(rel->children[2], 0) == i64_at(node->children[1], 0));
    array.release(&array);
    CN_CHECK(query_close(&q));
}

/* A property column that holds six types is exported as one dense union of them and null. */
CN_TEST(u_api_mixed_union)
{
    static const char *const formats[] = {"n", "b", "l", "g", "U", "tdD", "+L"};
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray array;
    CN_CHECK(query_prepare(&q, "arrow_mixed", "MATCH (n:P) RETURN n.p AS p"));
    CN_CHECK(exec_text(q.conn, "UNWIND [1, 2.5, 'a', true, date('2024-01-01'), [1, 2]] AS v CREATE (:P {p: v})") ==
             CN_OK);
    CN_CHECK(query_stream(&q, CN_ARROW_ERROR, nullptr));
    CN_CHECK(said(&q, q.stream.get_schema(&q.stream, &schema)) == 0);
    const struct ArrowSchema *p = schema.children[0];
    CN_CHECK(format_is(p, "+ud:0,1,2,3,4,5,6") && p->n_children == 7);
    for (uint32_t i = 0; i < 7; i++) CN_CHECK(format_is(p->children[i], formats[i]));
    schema.release(&schema);
    CN_CHECK(said(&q, q.stream.get_next(&q.stream, &array)) == 0 && array.length == 6);
    const int8_t *types = array.children[0]->buffers[0];
    uint32_t seen = 0;
    for (int64_t i = 0; i < 6; i++) seen |= 1u << types[i];
    CN_CHECK(seen == 0x7Eu);
    array.release(&array);
    CN_CHECK(query_close(&q));
}

static char big[70000];

static bool bind_big(struct query *q)
{
    memset(big, 'y', sizeof big);
    cn_value value = {.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)big, sizeof big}};
    return cn_bind_value(q->stmt, "big", 3, &value) == CN_OK;
}

static const char big_query[] = "UNWIND [1, 2, 3] AS i RETURN CASE WHEN i = 2 THEN $big ELSE 'x' END AS s";

/* ERROR: the stream ends at the value above a slab, and cn_result_next continues from its row. */
CN_TEST(u_api_engine_arrow_large_error)
{
    struct query q = {0};
    struct ArrowArray array;
    cn_batch batch;
    cn_value value;
    uint32_t rows = 0;
    CN_CHECK(query_prepare(&q, "arrow_large_error", big_query) && bind_big(&q));
    CN_CHECK(query_stream(&q, CN_ARROW_ERROR, nullptr));
    CN_CHECK(q.stream.get_next(&q.stream, &array) == 0 && array.length == 1);
    CN_CHECK(large_text_is(array.children[0], 0, "x", 1));
    array.release(&array);
    CN_CHECK(q.stream.get_next(&q.stream, &array) == EINVAL && array.release == nullptr);
    CN_CHECK(strstr(q.stream.get_last_error(&q.stream), "column 0, row 1") != nullptr);
    CN_CHECK(q.stream.get_next(&q.stream, &array) == EINVAL);
    CN_CHECK(cn_result_next(q.result, &batch, nullptr) == CN_OK && cn_batch_rows(batch, &rows) == CN_OK && rows == 2);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_STRING);
    CN_CHECK(value.u.bytes.len == sizeof big);
    CN_CHECK(cn_batch_value(batch, 0, 1, &value) == CN_OK && value.u.bytes.len == 1);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(q.result, &batch, nullptr) == CN_EOF);
    CN_CHECK(query_close(&q));
}

/* REFERENCE: the value above a slab comes as a lob handle that is valid until its array is released. */
CN_TEST(u_api_engine_arrow_large_reference)
{
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray arrays[4];
    uint32_t n = 0;
    char piece[16];
    CN_CHECK(query_prepare(&q, "arrow_large_reference", big_query) && bind_big(&q));
    CN_CHECK(query_stream(&q, CN_ARROW_REFERENCE, nullptr));
    CN_CHECK(q.stream.get_schema(&q.stream, &schema) == 0);
    const struct ArrowSchema *s = schema.children[0];
    CN_CHECK(format_is(s, "+s") && s->n_children == 3 && format_is(s->children[0], "U"));
    CN_CHECK(format_is(s->children[1], "L") && format_is(s->children[2], "l"));
    schema.release(&schema);
    int64_t rows = 0;
    for (;;) {
        CN_CHECK(n < 4 && said(&q, q.stream.get_next(&q.stream, &arrays[n])) == 0);
        if (arrays[n].release == nullptr) break;
        const struct ArrowArray *cell = arrays[n].children[0];
        for (int64_t i = 0; i < cell->length; i++, rows++) {
            if (rows != 1) {
                CN_CHECK(large_text_is(cell->children[0], i, "x", 1) && !is_valid(cell->children[1], i));
                continue;
            }
            CN_CHECK(!is_valid(cell->children[0], i) && i64_at(cell->children[2], i) == (int64_t)sizeof big);
            cn_lob lob = {(uint64_t)i64_at(cell->children[1], i)};
            uint64_t size = 0;
            uint32_t got = 0;
            CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == sizeof big);
            CN_CHECK(cn_lob_read(lob, sizeof big - 16, piece, 16, &got, nullptr) == CN_OK && got == 16);
            CN_CHECK(memcmp(piece, big, 16) == 0);
        }
        // Two arrays out is the default credit, so the third waits for a release.
        if (n == 1) {
            struct ArrowArray waiting;
            CN_CHECK(q.stream.get_next(&q.stream, &waiting) == EAGAIN && waiting.release == nullptr);
            arrays[0].release(&arrays[0]);
        }
        n++;
    }
    CN_CHECK(rows == 3);
    for (uint32_t i = 1; i < n; i++) arrays[i].release(&arrays[i]);
    CN_CHECK(query_close(&q));
}

/* REFERENCE: oversized cells of different batches are out at once, and one of the same batch waits for its release. */
CN_TEST(u_api_engine_arrow_references)
{
    static const char text[] =
        "UNWIND range(1, 30000) AS i RETURN CASE WHEN i IN [1, 2, 30000] THEN $big ELSE 'x' END AS s";
    struct query q = {0};
    struct ArrowArray held[3], array;
    uint32_t n = 0, waits = 0;
    int64_t rows = 0;
    CN_CHECK(query_prepare(&q, "arrow_references", text) && bind_big(&q));
    CN_CHECK(cn_stmt_set_u64(q.stmt, CN_STMT_RESULT_CREDIT_BYTES, 4 * 65536) == CN_OK);
    CN_CHECK(query_stream(&q, CN_ARROW_REFERENCE, nullptr));
    for (;;) {
        int rc = q.stream.get_next(&q.stream, &array);
        if (rc == EAGAIN) {
            // Second cell shares the first's batch.
            CN_CHECK(n == 1 && waits++ == 0);
            held[0].release(&held[0]);
            continue;
        }
        CN_CHECK(said(&q, rc) == 0);
        if (array.release == nullptr) break;
        const struct ArrowArray *cell = array.children[0];
        rows += cell->length;
        if (cell->length == 1 && is_valid(cell->children[1], 0)) {
            CN_CHECK(n < 3);
            held[n++] = array;
            continue;
        }
        array.release(&array);
    }
    CN_CHECK(rows == 30000 && n == 3 && waits == 1);
    // The last two handles are live together, from two batches.
    for (uint32_t i = 1; i < 3; i++) {
        uint64_t size = 0;
        cn_lob lob = {(uint64_t)i64_at(held[i].children[0]->children[1], 0)};
        CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == sizeof big);
    }
    held[1].release(&held[1]);
    held[2].release(&held[2]);
    CN_CHECK(query_close(&q));
}

struct host {
    uint64_t live, allocs;
    bool refuse;
    const cn_result *result; /* called from alloc when set */
    cn_status inside;
};

static void *host_alloc(void *ctx, uint64_t bytes)
{
    struct host *host = ctx;
    uint32_t n = 0;
    if (host->result != nullptr) host->inside = cn_result_column_count(*host->result, &n);
    if (host->refuse) return nullptr;
    host->live += bytes;
    host->allocs++;
    return malloc(bytes);
}

static void host_free(void *ctx, void *ptr, uint64_t bytes)
{
    ((struct host *)ctx)->live -= bytes;
    free(ptr);
}

/* HOST: every array is host memory, a value above a slab in buffers of its own, freed at the array's release; a null
 * alloc ends the stream with ENOMEM. */
CN_TEST(u_api_engine_arrow_large_host)
{
    struct query q = {0};
    struct host host = {.result = &q.result};
    cn_arrow_allocator allocator = {.alloc = host_alloc, .free = host_free, .ctx = &host};
    struct ArrowArray array;
    int64_t rows = 0;
    CN_CHECK(query_prepare(&q, "arrow_large_host", big_query) && bind_big(&q));
    CN_CHECK(query_stream(&q, CN_ARROW_HOST, &allocator));
    for (;;) {
        CN_CHECK(said(&q, q.stream.get_next(&q.stream, &array)) == 0);
        if (array.release == nullptr) break;
        const struct ArrowArray *cell = array.children[0];
        for (int64_t i = 0; i < cell->length; i++, rows++)
            CN_CHECK(rows == 1 ? large_text_is(cell, i, big, sizeof big) && host.live >= sizeof big
                               : large_text_is(cell, i, "x", 1));
        array.release(&array);
        CN_CHECK(host.live == 0);
    }
    CN_CHECK(rows == 3 && host.allocs != 0 && host.inside == CN_ERR_MISUSE);
    q.stream.release(&q.stream);
    CN_CHECK(cn_result_close(q.result) == CN_OK);
    host.refuse = true;
    CN_CHECK(query_stream(&q, CN_ARROW_HOST, &allocator));
    CN_CHECK(q.stream.get_next(&q.stream, &array) == ENOMEM);
    CN_CHECK(strstr(q.stream.get_last_error(&q.stream), "row 0") != nullptr);
    CN_CHECK(query_close(&q));
}

/* HOST: every array is a copy in host memory, so a consumer keeps more arrays than the credit allows, each readable
 * after the stream, the result and the database are gone. */
CN_TEST(u_api_engine_arrow_host_keeps)
{
    enum { KEPT = 1024 };
    struct query q = {0};
    struct host host = {0};
    cn_arrow_allocator allocator = {.alloc = host_alloc, .free = host_free, .ctx = &host};
    static struct ArrowArray kept[KEPT];
    uint32_t n = 0;
    int64_t rows = 0;
    CN_CHECK(query_prepare(&q, "arrow_host_keeps",
                           "UNWIND range(1, 8000) AS i RETURN i, 'n' + toString(i) AS s, "
                           "CASE WHEN i % 2 = 0 THEN [i] END AS l"));
    CN_CHECK(query_stream(&q, CN_ARROW_HOST, &allocator));
    for (; n < KEPT; n++) {
        CN_CHECK(said(&q, q.stream.get_next(&q.stream, &kept[n])) == 0);
        if (kept[n].release == nullptr) break;
        rows += kept[n].length;
    }
    CN_CHECK(n > CN_CREDIT_BATCHES_MAX && n < KEPT && rows == 8000);
    CN_CHECK(query_close(&q));
    char text[16];
    for (uint32_t i = 0, row = 1; i < n; i++) {
        const struct ArrowArray *ints = kept[i].children[0], *strings = kept[i].children[1];
        const struct ArrowArray *lists = kept[i].children[2];
        for (int64_t r = 0; r < ints->length; r++, row++) {
            snprintf(text, sizeof text, "n%u", row);
            CN_CHECK(i64_at(ints, r) == row && large_text_is(strings, r, text, strlen(text)));
            CN_CHECK(is_valid(lists, r) == (row % 2 == 0));
        }
        kept[i].release(&kept[i]);
    }
    CN_CHECK(host.live == 0);
}

enum { WIDE_N = 9000 };

/* [1, 2, 3] in n columns: i + its number, in a list at the odd ones. */
static bool wide_prepare(struct query *q, const char *name, uint32_t n)
{
    static char text[WIDE_N * 24];
    size_t len = (size_t)snprintf(text, sizeof text, "UNWIND [1, 2, 3] AS i RETURN ");
    for (uint32_t i = 0; i < n; i++)
        len += (size_t)snprintf(text + len, sizeof text - len, i % 2 == 0 ? "%si + %u AS c%u" : "%s[i + %u] AS c%u",
                                i == 0 ? "" : ", ", i, i);
    return query_prepare(q, name, text);
}

/* The structs of a wide schema do not fit a slab: HOST has them in host memory, and ERROR refuses the schema and gives
 * the rows back. */
CN_TEST(u_api_engine_arrow_wide)
{
    static const uint32_t refused[] = {500, WIDE_N};
    struct query q = {0};
    struct host host = {0};
    cn_arrow_allocator allocator = {.alloc = host_alloc, .free = host_free, .ctx = &host};
    struct ArrowSchema schema;
    struct ArrowArray array;
    char name[16];
    int64_t rows = 0;
    CN_CHECK(wide_prepare(&q, "arrow_wide", WIDE_N) && query_stream(&q, CN_ARROW_HOST, &allocator));
    CN_CHECK(said(&q, q.stream.get_schema(&q.stream, &schema)) == 0 && schema.n_children == WIDE_N);
    for (uint32_t c = 0; c < WIDE_N; c++) {
        snprintf(name, sizeof name, "c%u", c);
        CN_CHECK(strcmp(schema.children[c]->name, name) == 0 && format_is(schema.children[c], c % 2 == 0 ? "l" : "+L"));
    }
    for (;;) {
        CN_CHECK(said(&q, q.stream.get_next(&q.stream, &array)) == 0);
        if (array.release == nullptr) break;
        CN_CHECK(array.n_children == WIDE_N);
        for (int64_t r = 0; r < array.length; r++, rows++)
            for (uint32_t c = 0; c < WIDE_N; c++) {
                const struct ArrowArray *cell = array.children[c];
                CN_CHECK(i64_at(c % 2 == 0 ? cell : cell->children[0], r) == rows + 1 + c);
            }
        array.release(&array);
    }
    CN_CHECK(rows == 3);
    schema.release(&schema);
    CN_CHECK(query_close(&q) && host.live == 0);
    for (uint32_t i = 0; i < 2; i++) {
        cn_batch batch;
        cn_status status;
        uint32_t n = 0;
        snprintf(name, sizeof name, "%u columns", refused[i]);
        CN_CHECK(wide_prepare(&q, "arrow_wide", refused[i]) && query_stream(&q, CN_ARROW_ERROR, nullptr));
        CN_CHECK(q.stream.get_schema(&q.stream, &schema) == EIO && schema.release == nullptr);
        CN_CHECK(strstr(q.stream.get_last_error(&q.stream), name) != nullptr);
        for (rows = 0; (status = cn_result_next(q.result, &batch, nullptr)) == CN_OK; rows += n)
            CN_CHECK(cn_batch_rows(batch, &n) == CN_OK && cn_batch_release(batch) == CN_OK);
        CN_CHECK(status == CN_EOF && rows == 3 && query_close(&q));
    }
}

/* A stream released before its end gives the rows it did not export back to the result. */
CN_TEST(u_api_engine_arrow_released_early)
{
    struct query q = {0};
    struct ArrowArray array;
    cn_batch batch;
    cn_value value;
    uint32_t rows = 0;
    CN_CHECK(query_prepare(&q, "arrow_released_early", big_query) && bind_big(&q));
    CN_CHECK(query_stream(&q, CN_ARROW_ERROR, nullptr));
    CN_CHECK(said(&q, q.stream.get_next(&q.stream, &array)) == 0 && array.length == 1);
    q.stream.release(&q.stream);
    array.release(&array);
    CN_CHECK(cn_result_next(q.result, &batch, nullptr) == CN_OK && cn_batch_rows(batch, &rows) == CN_OK && rows == 2);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.u.bytes.len == sizeof big);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_next(q.result, &batch, nullptr) == CN_EOF);
    CN_CHECK(query_close(&q));
}

/* Arrays outlive their stream and result, and keep the memory of the result until they are released. */
CN_TEST(u_api_engine_arrow_outlives)
{
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray array;
    uint32_t counts[CN_KINDS];
    CN_CHECK(query_open(&q, "arrow_outlives", "UNWIND range(1, 10) AS i RETURN i, toString(i) AS s"));
    CN_CHECK(q.stream.get_schema(&q.stream, &schema) == 0);
    CN_CHECK(q.stream.get_next(&q.stream, &array) == 0 && array.length == 10);
    q.stream.release(&q.stream);
    CN_CHECK(cn_result_close(q.result) == CN_OK && cn_stmt_close(q.stmt) == CN_OK);
    CN_CHECK(cn_db_open_handles(q.database, counts, CN_KINDS) == CN_OK && counts[CN_KIND_RESULT] == 1);
    CN_CHECK(large_text_is(array.children[1], 9, "10", 2) && strcmp(schema.children[1]->name, "s") == 0);
    array.release(&array);
    CN_CHECK(cn_db_open_handles(q.database, counts, CN_KINDS) == CN_OK && counts[CN_KIND_RESULT] == 1);
    schema.release(&schema);
    CN_CHECK(cn_db_open_handles(q.database, counts, CN_KINDS) == CN_OK && counts[CN_KIND_RESULT] == 0);
    CN_CHECK(cn_disconnect(q.conn) == CN_OK && all_closed(q.database));
    CN_CHECK(cn_close(q.database) == CN_OK && cn_test_remove(q.path));
}

/* Options are checked at the call. */
CN_TEST(u_api_engine_arrow_options)
{
    struct query q = {0};
    struct ArrowArrayStream stream;
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_HOST};
    CN_CHECK(query_prepare(&q, "arrow_options", "RETURN 1 AS i"));
    CN_CHECK(cn_execute(q.stmt, &q.result, nullptr) == CN_OK);
    CN_CHECK(cn_result_arrow_stream(q.result, &options, &stream, nullptr) == CN_ERR_ARGUMENT);
    options.large_values = 7;
    CN_CHECK(cn_result_arrow_stream(q.result, &options, &stream, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_result_arrow_stream(q.result, nullptr, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_result_arrow_stream((cn_result){0}, nullptr, &stream, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(query_close(&q));
}

/* Bound values and functions for the types that the literals above do not reach, a date and a local datetime past
 * date32 and timestamp[ns], and a vector above an inline value. */
CN_TEST(u_api_engine_arrow_more_types)
{
    static const char text[] =
        "RETURN $u AS u, $d AS d, $far AS far, $wide AS wide, vector([1.0, 2.0, 3.0], 'F32') AS v, "
        "vector([x IN range(1, 300) | toFloat(x)], 'F32') AS big, time('12:00:01+02:00') AS t, "
        "datetime('2024-01-02T03:04:05+01:00') AS dt, $iri AS iri";
    static const char *const formats[] = {"w:16", "u", "l", "+s", "+w:3", "+w:300", "+s", "+s", "+s"};
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray array;
    cn_value u = {.type = CN_TYPE_UUID, .u.uuid = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}};
    cn_value d = {.type = CN_TYPE_DECIMAL,
                  .u.decimal = {.digits = "12345", .digits_len = 5, .scale = 2, .negative = 1}};
    cn_value distant = {.type = CN_TYPE_DATE, .u.temporal.days = 10000000000ll};
    cn_value wide = {.type = CN_TYPE_LOCAL_DATETIME, .u.temporal = {.days = 1000000, .nanos = 1500000000ll}};
    static const char iri[] = "http://example.org/a";
    cn_value term = {.type = CN_TYPE_RDF_TERM,
                     .u.term = {.lexical = (const uint8_t *)iri, .lexical_len = sizeof iri - 1, .kind = CN_RDF_IRI}};
    CN_CHECK(query_prepare(&q, "arrow_more_types", text));
    CN_CHECK(cn_bind_value(q.stmt, "u", 1, &u) == CN_OK && cn_bind_value(q.stmt, "d", 1, &d) == CN_OK);
    CN_CHECK(cn_bind_value(q.stmt, "far", 3, &distant) == CN_OK && cn_bind_value(q.stmt, "wide", 4, &wide) == CN_OK);
    CN_CHECK(cn_bind_value(q.stmt, "iri", 3, &term) == CN_OK);
    CN_CHECK(query_stream(&q, CN_ARROW_ERROR, nullptr));
    CN_CHECK(said(&q, q.stream.get_schema(&q.stream, &schema)) == 0 && schema.n_children == 9);
    for (uint32_t i = 0; i < 9; i++) CN_CHECK(format_is(schema.children[i], formats[i]));
    CN_CHECK(format_is(schema.children[4]->children[0], "f") && schema.children[6]->n_children == 3);
    CN_CHECK(schema.children[7]->n_children == 4 && schema.children[8]->n_children == 5);
    CN_CHECK(strstr(schema.children[1]->metadata + 8, "cn:type") != nullptr);
    schema.release(&schema);
    CN_CHECK(said(&q, q.stream.get_next(&q.stream, &array)) == 0 && array.length == 1);
    struct ArrowArray **c = array.children;
    CN_CHECK(memcmp(c[0]->buffers[1], u.u.uuid, 16) == 0);
    CN_CHECK(text_is(c[1], 0, "-123.45"));
    CN_CHECK(i64_at(c[2], 0) == 10000000000ll);
    CN_CHECK(i64_at(c[3]->children[0], 0) == 1000000ll * 86400 + 1 && i32_at(c[3]->children[1], 0) == 500000000);
    const float *small = c[4]->children[0]->buffers[1], *large = c[5]->children[0]->buffers[1];
    CN_CHECK(small[0] == 1.0f && small[2] == 3.0f && large[0] == 1.0f && large[299] == 300.0f);
    CN_CHECK(i64_at(c[6]->children[0], 0) == 43201000000000ll && i32_at(c[6]->children[1], 0) == 7200);
    CN_CHECK(i32_at(c[7]->children[2], 0) == 3600 && i32_at(c[7]->children[1], 0) == 0);
    CN_CHECK(i64_at(c[7]->children[0], 0) == 19724ll * 86400 + 11045);
    CN_CHECK(((const uint8_t *)c[8]->children[0]->buffers[1])[0] == CN_RDF_IRI && text_is(c[8]->children[1], 0, iri));
    CN_CHECK(!is_valid(c[8]->children[2], 0) && !is_valid(c[8]->children[3], 0));
    array.release(&array);
    CN_CHECK(query_close(&q));
}

/* A path of two steps as its list of node and relationship structs, and a decimal of 3,000 digits as its text. */
CN_TEST(u_api_engine_arrow_path_decimal)
{
    static const char create[] = "CREATE (:A)-[:R]->(:B:X)-[:S]->(:C)";
    static const char match[] = "MATCH p = (:A)-[:R]->()-[:S]->() RETURN p, $d AS d";
    static char digits[3000];
    memset(digits, '7', sizeof digits);
    const cn_value d = {.type = CN_TYPE_DECIMAL, .u.decimal = {.digits = digits, .digits_len = sizeof digits}};
    struct query q = {0};
    struct ArrowSchema schema;
    struct ArrowArray array;
    CN_CHECK(query_prepare(&q, "arrow_path_decimal", create) && cn_execute(q.stmt, &q.result, nullptr) == CN_OK);
    CN_CHECK(cn_result_close(q.result) == CN_OK && cn_stmt_close(q.stmt) == CN_OK);
    CN_CHECK(cn_prepare(q.conn, CN_LANG_OPENCYPHER, match, strlen(match), 0, &q.stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value(q.stmt, "d", 1, &d) == CN_OK && query_stream(&q, CN_ARROW_ERROR, nullptr));
    CN_CHECK(said(&q, q.stream.get_schema(&q.stream, &schema)) == 0 && schema.n_children == 2);
    const struct ArrowSchema *p = schema.children[0];
    CN_CHECK(format_is(p, "+l") && format_is(p->children[0], "+s") && p->children[0]->n_children == 6);
    CN_CHECK(format_is(p->children[0]->children[4], "+l") && format_is(schema.children[1], "u"));
    schema.release(&schema);
    CN_CHECK(said(&q, q.stream.get_next(&q.stream, &array)) == 0 && array.length == 1);
    const struct ArrowArray *steps = array.children[0], *step = steps->children[0];
    CN_CHECK(i32_at(steps, 1) - i32_at(steps, 0) == 5 && step->length == 5);
    const struct ArrowArray *start = step->children[2], *end = step->children[3], *labels = step->children[4];
    const struct ArrowArray *type = step->children[5];
    // Nodes at 0, 2 and 4 carry labels and no ends. Relationships at 1 and 3 carry their ends and type.
    CN_CHECK(!is_valid(start, 0) && !is_valid(end, 2) && !is_valid(type, 4) && !is_valid(labels, 1));
    CN_CHECK(i64_at(start, 1) == i64_at(step->children[1], 0) && i64_at(end, 1) == i64_at(step->children[1], 2));
    CN_CHECK(i64_at(start, 3) == i64_at(step->children[1], 2) && i64_at(end, 3) == i64_at(step->children[1], 4));
    CN_CHECK(text_is(type, 1, "R") && text_is(type, 3, "S"));
    CN_CHECK(i32_at(labels, 3) - i32_at(labels, 2) == 2 && text_is(labels->children[0], i32_at(labels, 0), "A"));
    CN_CHECK(text_is(labels->children[0], i32_at(labels, 4), "C"));
    const struct ArrowArray *dec = array.children[1];
    const int32_t *offsets = dec->buffers[1];
    CN_CHECK(offsets[1] - offsets[0] == (int32_t)sizeof digits &&
             memcmp((const char *)dec->buffers[2] + offsets[0], digits, sizeof digits) == 0);
    array.release(&array);
    CN_CHECK(query_close(&q));
}

/* A column that the first batch showed as int64 meets a string in a later batch. The stream ends there with the
 * engine's message, and cn_result_next continues from that row. */
CN_TEST(u_api_engine_arrow_outside_schema)
{
    enum { N = 20000 };
    struct query q = {0};
    struct ArrowArray array;
    cn_value_writer writer;
    cn_batch batch;
    cn_value value;
    CN_CHECK(query_prepare(&q, "arrow_outside_schema", "UNWIND $xs AS x RETURN x"));
    CN_CHECK(cn_bind_value_begin(q.stmt, "xs", 2, &writer) == CN_OK);
    CN_CHECK(cn_value_writer_begin(writer, CN_VE_LIST_BEGIN) == CN_OK);
    for (int64_t i = 0; i < N; i++) {
        cn_value item = {.type = CN_TYPE_INT64, .u.i64 = i};
        CN_CHECK(cn_value_writer_scalar(writer, &item) == CN_OK);
    }
    cn_value last = {.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)"s", 1}};
    CN_CHECK(cn_value_writer_scalar(writer, &last) == CN_OK && cn_value_writer_end(writer) == CN_OK);
    CN_CHECK(query_stream(&q, CN_ARROW_ERROR, nullptr));
    int64_t rows = 0;
    int rc = 0;
    while ((rc = q.stream.get_next(&q.stream, &array)) == 0 && array.release != nullptr) {
        CN_CHECK(i64_at(array.children[0], 0) == rows);
        rows += array.length;
        array.release(&array);
    }
    CN_CHECK(rc == EIO && rows == N);
    CN_CHECK(strstr(q.stream.get_last_error(&q.stream), "a string value outside") != nullptr);
    CN_CHECK(cn_result_next(q.result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_STRING);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(query_close(&q));
}
