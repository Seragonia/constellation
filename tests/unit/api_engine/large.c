/* Large values through the value reader: long lists, maps and nested containers, and the lob of each long string or key
 * that they hold. The 2 MiB string is 16 digits repeated, so a wrong offset in any read is caught. */
#include "engine_test.h"
#include "os.h"

#include <stdlib.h>

enum : uint32_t { BIG_SIZE = 2u << 20, PIECE = 65537, DEPTH_MAX = 16, LARGE_DEPTH = 10 };

static const char CREATE_BIG[] = "CREATE (:Big {s: reduce(acc = '0123456789abcdef', i IN range(1, 17) | acc + acc)})";
static const char DIGITS[] = "0123456789abcdef";

struct text {
    char bytes[256];
    size_t len;
};

static void put(struct text *out, const char *bytes, size_t n)
{
    if (n > sizeof out->bytes - 1 - out->len) n = sizeof out->bytes - 1 - out->len;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    out->bytes[out->len] = 0;
}

static bool put_scalar(struct text *out, const cn_value *value)
{
    char buf[64];
    uint32_t n = 0;
    uint8_t done = 0;
    if (value->type == CN_TYPE_STRING) {
        put(out, (const char *)value->u.bytes.ptr, value->u.bytes.len);
        return true;
    }
    if (cn_value_text(value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) != CN_OK || !done) return false;
    put(out, buf, n);
    return true;
}

/* Reads the whole lob in pieces. Its size is BIG_SIZE and every byte is 'x'. */
static bool lob_is_big_x(cn_lob lob)
{
    uint64_t size = 0;
    uint64_t off = 0;
    uint8_t *buf = malloc(PIECE);
    bool ok = buf != nullptr && cn_lob_size(lob, &size) == CN_OK && size == BIG_SIZE;
    while (ok && off < size) {
        uint32_t n = 0;
        ok = cn_lob_read(lob, off, buf, PIECE, &n, nullptr) == CN_OK && n > 0;
        for (uint32_t i = 0; ok && i < n; i++) ok = buf[i] == 'x';
        off += n;
    }
    free(buf);
    return ok && off == size;
}

/* Lists as [a,b] and maps as {k:a}. A large string item is written as B once its lob checks out. */
static bool render(cn_batch batch, uint32_t col, uint32_t row, struct text *out)
{
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_value scalar;
    bool first[DEPTH_MAX] = {true};
    bool colon = false;
    uint32_t depth = 0;
    if (cn_value_reader_open(batch, col, row, &reader, nullptr) != CN_OK) return false;
    while (cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event != CN_VE_END) {
        bool ok = true;
        if (event == CN_VE_LIST_END || event == CN_VE_MAP_END) {
            if (depth == 0) return false;
            depth--;
            put(out, event == CN_VE_LIST_END ? "]" : "}", 1);
            continue;
        }
        if (event != CN_VE_SCALAR && event != CN_VE_LARGE_SCALAR && event != CN_VE_LIST_BEGIN &&
            event != CN_VE_MAP_BEGIN && event != CN_VE_MAP_KEY)
            return false;
        if (colon) {
            colon = false;
        } else if (!first[depth]) {
            put(out, ",", 1);
        }
        first[depth] = false;
        if (event == CN_VE_LIST_BEGIN || event == CN_VE_MAP_BEGIN) {
            if (depth + 1 >= DEPTH_MAX) return false;
            put(out, event == CN_VE_LIST_BEGIN ? "[" : "{", 1);
            depth++;
            first[depth] = true;
        } else if (event == CN_VE_MAP_KEY) {
            ok = put_scalar(out, &scalar);
            put(out, ":", 1);
            colon = true;
        } else if (event == CN_VE_SCALAR) {
            ok = put_scalar(out, &scalar);
        } else {
            cn_lob lob = {0};
            ok = scalar.type == CN_TYPE_STRING && cn_value_reader_lob(reader, &lob) == CN_OK && lob_is_big_x(lob) &&
                 cn_lob_close(lob) == CN_OK;
            put(out, "B", 1);
        }
        if (!ok) return false;
    }
    return cn_value_reader_close(reader) == CN_OK && event == CN_VE_END && depth == 0;
}

/* Runs one statement that returns one row and renders its first column. The statement is closed at the end. */
static bool show(cn_conn conn, const char *text, struct text *out)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    uint32_t rows = 0;
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK;
    out->len = 0;
    out->bytes[0] = 0;
    if (!ok) return false;
    ok = cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK;
    if (ok) {
        ok = cn_batch_rows(batch, &rows) == CN_OK && rows == 1 && render(batch, 0, 0, out);
        ok = cn_batch_release(batch) == CN_OK && ok && cn_result_next(result, &batch, nullptr) == CN_EOF;
        ok = cn_result_close(result) == CN_OK && ok;
    }
    return cn_stmt_close(stmt) == CN_OK && ok;
}

/* A query with one row, read through its batch. query_close releases everything that it opened. */
struct query {
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
};

static bool query_open(cn_conn conn, const char *text, struct query *q)
{
    uint32_t rows = 0;
    return cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &q->stmt, nullptr) == CN_OK &&
           cn_execute(q->stmt, &q->result, nullptr) == CN_OK &&
           cn_result_next(q->result, &q->batch, nullptr) == CN_OK && cn_batch_rows(q->batch, &rows) == CN_OK &&
           rows == 1;
}

static bool query_close(struct query *q)
{
    bool ok = cn_batch_release(q->batch) == CN_OK && cn_result_next(q->result, &q->batch, nullptr) == CN_EOF;
    ok = cn_result_close(q->result) == CN_OK && ok;
    return cn_stmt_close(q->stmt) == CN_OK && ok;
}

/* A database at a fresh path, with the Big node. */
static bool open_big(const char *name, char *path, size_t cap, cn_db *database, cn_conn *conn)
{
    scratch_path(path, cap, name);
    return db_open_at(path, database) == CN_OK && cn_connect(*database, conn, nullptr) == CN_OK &&
           exec_text(*conn, CREATE_BIG) == CN_OK;
}

static bool close_big(const char *path, cn_db database, cn_conn conn)
{
    bool ok = cn_disconnect(conn) == CN_OK && all_closed(database);
    ok = cn_close(database) == CN_OK && ok;
    return cn_test_remove(path) != 0 && ok;
}

/* The 2 MiB string, read in pieces: checks its size, and that every byte at offset o is DIGITS[o % 16]. */
static bool lob_is_big(cn_lob lob)
{
    uint64_t size = 0;
    uint64_t off = 0;
    uint8_t *buf = malloc(PIECE);
    bool ok = buf != nullptr && cn_lob_size(lob, &size) == CN_OK && size == BIG_SIZE;
    while (ok && off < size) {
        uint32_t n = 0;
        ok = cn_lob_read(lob, off, buf, PIECE, &n, nullptr) == CN_OK && n > 0;
        for (uint32_t i = 0; ok && i < n; i++) ok = buf[i] == (uint8_t)DIGITS[(off + i) % 16];
        off += n;
    }
    free(buf);
    return ok && off == size;
}

static bool lob_is_text(cn_lob lob, const char *text)
{
    char buf[16];
    uint64_t size = 0;
    uint32_t n = 0;
    size_t len = strlen(text);
    return len <= sizeof buf && cn_lob_size(lob, &size) == CN_OK && size == len &&
           cn_lob_read(lob, 0, buf, sizeof buf, &n, nullptr) == CN_OK && n == len && memcmp(buf, text, len) == 0;
}

static bool expect(cn_value_reader reader, cn_value_event want, cn_value *scalar)
{
    cn_value_event event = 0;
    return cn_value_reader_next(reader, &event, scalar, nullptr) == CN_OK && event == want;
}

static bool expect_int(cn_value_reader reader, int64_t want)
{
    cn_value scalar = {0};
    return expect(reader, CN_VE_SCALAR, &scalar) && scalar.type == CN_TYPE_INT64 && scalar.u.i64 == want;
}

/* A short string as the event want: a key or a scalar. */
static bool expect_str(cn_value_reader reader, cn_value_event want, const char *text)
{
    cn_value scalar = {0};
    size_t len = strlen(text);
    return expect(reader, want, &scalar) && scalar.type == CN_TYPE_STRING && scalar.u.bytes.len == len &&
           memcmp(scalar.u.bytes.ptr, text, len) == 0;
}

/* A large string scalar whose lob holds the 2 MiB string. The lob is closed again. */
static bool expect_big(cn_value_reader reader)
{
    cn_value scalar = {0};
    cn_lob lob = {0};
    return expect(reader, CN_VE_LARGE_SCALAR, &scalar) && scalar.type == CN_TYPE_STRING &&
           (scalar.flags & CN_VALUE_LARGE) != 0 && cn_value_reader_lob(reader, &lob) == CN_OK && lob_is_big(lob) &&
           cn_lob_close(lob) == CN_OK;
}

CN_TEST(u_api_engine_nested_large)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct text t = {0};
    static const char create[] = "CREATE (:Big {s: reduce(acc = 'x', i IN range(1, 21) | acc + acc)})";
    scratch_path(path, sizeof path, "nested_large");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, create) == CN_OK);
    CN_CHECK(show(conn, "MATCH (b:Big) RETURN [b.s, 'tail'] AS l", &t) && strcmp(t.bytes, "[B,tail]") == 0);
    CN_CHECK(show(conn, "MATCH (b:Big) RETURN {k: b.s, n: 1} AS m", &t) && strcmp(t.bytes, "{k:B,n:1}") == 0);
    CN_CHECK(show(conn, "MATCH (b:Big) RETURN collect(b.s) AS c", &t) && strcmp(t.bytes, "[B]") == 0);
    CN_CHECK(show(conn, "MATCH (b:Big) RETURN size([b.s, b.s][1]) AS n", &t) && strcmp(t.bytes, "2097152") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

CN_TEST(u_api_engine_large_list)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value value = {0};
    cn_value scalar = {0};
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_lob lob = {0};
    CN_CHECK(open_big("large_list", path, sizeof path, &database, &conn));
    CN_CHECK(query_open(conn, "MATCH (b:Big) RETURN [b.s, 1, 'tail', b.s, null, 2.5] AS l", &q));
    CN_CHECK(cn_batch_value(q.batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_LIST &&
             (value.flags & CN_VALUE_LARGE) != 0);
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar) && scalar.type == CN_TYPE_LIST);
    CN_CHECK(expect(reader, CN_VE_LARGE_SCALAR, &scalar) && scalar.type == CN_TYPE_STRING);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK);
    cn_error error;
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, &error) == CN_ERR_MISUSE);
    CN_CHECK(strstr(cn_error_message(&error), "close the large value") != nullptr);
    CN_CHECK(lob_is_big(lob) && cn_lob_close(lob) == CN_OK);
    CN_CHECK(expect_int(reader, 1));
    CN_CHECK(expect_str(reader, CN_VE_SCALAR, "tail"));
    CN_CHECK(expect_big(reader));
    CN_CHECK(expect(reader, CN_VE_SCALAR, &scalar) && scalar.type == CN_TYPE_NULL);
    CN_CHECK(expect(reader, CN_VE_SCALAR, &scalar) && scalar.type == CN_TYPE_FLOAT64 && scalar.u.f64 == 2.5);
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_EOF);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

CN_TEST(u_api_engine_large_map)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    cn_lob lob = {0};
    CN_CHECK(open_big("large_map", path, sizeof path, &database, &conn));
    CN_CHECK(query_open(conn, "MATCH (b:Big) RETURN {k: b.s, n: 1} AS m", &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_MAP_BEGIN, &scalar) && scalar.type == CN_TYPE_MAP);
    CN_CHECK(expect_str(reader, CN_VE_MAP_KEY, "k"));
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK && lob_is_text(lob, "k") && cn_lob_close(lob) == CN_OK);
    CN_CHECK(expect_big(reader));
    CN_CHECK(expect_str(reader, CN_VE_MAP_KEY, "n"));
    CN_CHECK(expect_int(reader, 1));
    CN_CHECK(expect(reader, CN_VE_MAP_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

CN_TEST(u_api_engine_large_collect)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    CN_CHECK(open_big("large_collect", path, sizeof path, &database, &conn));
    CN_CHECK(query_open(conn, "UNWIND range(1, 100000) AS i RETURN collect(i) AS c", &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    for (int64_t i = 1; i <= 100000; i++) CN_CHECK(expect_int(reader, i));
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

CN_TEST(u_api_engine_large_nested)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    CN_CHECK(open_big("large_nested", path, sizeof path, &database, &conn));
    CN_CHECK(query_open(conn, "MATCH (b:Big) RETURN [[b.s, [1, 2]], {a: [b.s]}, 'z'] AS v", &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(expect_big(reader));
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(expect_int(reader, 1));
    CN_CHECK(expect_int(reader, 2));
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_MAP_BEGIN, &scalar));
    CN_CHECK(expect_str(reader, CN_VE_MAP_KEY, "a"));
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(expect_big(reader));
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_MAP_END, &scalar));
    CN_CHECK(expect_str(reader, CN_VE_SCALAR, "z"));
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

CN_TEST(u_api_engine_large_deep)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    CN_CHECK(open_big("large_deep", path, sizeof path, &database, &conn));
    CN_CHECK(query_open(conn, "MATCH (b:Big) RETURN [[[[[[[[[[b.s, 10], 9], 8], 7], 6], 5], 4], 3], 2], 1] AS v", &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    for (uint32_t i = 0; i < LARGE_DEPTH; i++) CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(expect_big(reader));
    for (int64_t k = LARGE_DEPTH; k >= 1; k--)
        CN_CHECK(expect_int(reader, k) && expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

enum : uint32_t {
    CHAIN_STEPS = 100,
    VEC_DIM = 200,
    VEC_BODY = 5 + 8 * VEC_DIM,
};

static const char CREATE_CHAIN[] = "UNWIND range(1, 101) AS i CREATE (:N {i: i})";
static const char LINK_CHAIN[] = "MATCH (a:N), (b:N) WHERE b.i = a.i + 1 CREATE (a)-[:NEXT]->(b)";
static const char PATH_Q[] = "MATCH p = (a:N {i: 1})-[:NEXT*100]->(b:N) "
                             "RETURN p, [n IN nodes(p) | id(n)] AS ns, [r IN relationships(p) | id(r)] AS rs";
static const char PATH_LIST_Q[] = "MATCH p = (a:N {i: 1})-[:NEXT*100]->(b:N) "
                                  "RETURN [p, 'tail'] AS l, [n IN nodes(p) | id(n)] AS ns, "
                                  "[r IN relationships(p) | id(r)] AS rs";
static const char VECTOR_Q[] = "RETURN vector([x IN range(1, 200) | toFloat(x) * 1.5]) AS v";
static const char VECTOR_LIST_Q[] = "RETURN [vector([x IN range(1, 200) | toFloat(x) * 1.5]), 'tail'] AS l";
static const char VECTOR_MAP_Q[] = "RETURN {n: 1, v: vector([x IN range(1, 200) | toFloat(x) * 1.5])} AS m";
static bool open_chain(const char *name, char *path, size_t cap, cn_db *database, cn_conn *conn)
{
    return open_big(name, path, cap, database, conn) && exec_text(*conn, CREATE_CHAIN) == CN_OK &&
           exec_text(*conn, LINK_CHAIN) == CN_OK;
}

/* The first n bytes of the lob, read in pieces. */
static bool lob_read_all(cn_lob lob, uint8_t *buf, uint64_t n)
{
    uint64_t off = 0;
    while (off < n) {
        uint32_t got = 0;
        uint64_t left = n - off;
        uint32_t want = left < PIECE ? (uint32_t)left : PIECE;
        if (cn_lob_read(lob, off, buf + off, want, &got, nullptr) != CN_OK || got == 0) return false;
        off += got;
    }
    return true;
}

/* A vector of VEC_DIM float64 elements, where element i (from 1) is 1.5 i: the element byte, the dimension, then the
 * data. */
static bool lob_vector_ok(cn_lob lob)
{
    uint8_t body[VEC_BODY];
    uint32_t dim = 0;
    uint64_t size = 0;
    if (cn_lob_size(lob, &size) != CN_OK || size != VEC_BODY || !lob_read_all(lob, body, size)) return false;
    memcpy(&dim, body + 1, sizeof dim);
    if (body[0] != CN_VEC_F64 || dim != VEC_DIM) return false;
    for (uint32_t i = 0; i < VEC_DIM; i++) {
        double value = 0;
        memcpy(&value, body + 5 + 8 * i, sizeof value);
        if (value != (double)(i + 1) * 1.5) return false;
    }
    return true;
}

/* The value of a large scalar of type, with its lob opened into lob. The caller closes it. */
static bool expect_lob(cn_value_reader reader, uint32_t type, cn_lob *lob)
{
    cn_value scalar = {0};
    return expect(reader, CN_VE_LARGE_SCALAR, &scalar) && scalar.type == type && (scalar.flags & CN_VALUE_LARGE) != 0 &&
           cn_value_reader_lob(reader, lob) == CN_OK;
}

/* Reads the n ints of the list in column col of the batch's row 0 into ids. */
static bool read_ids(cn_batch batch, uint32_t col, uint64_t *ids, uint32_t n)
{
    cn_value_reader reader;
    cn_value scalar = {0};
    if (cn_value_reader_open(batch, col, 0, &reader, nullptr) != CN_OK) return false;
    bool ok = expect(reader, CN_VE_LIST_BEGIN, &scalar);
    for (uint32_t i = 0; ok && i < n; i++) {
        ok = expect(reader, CN_VE_SCALAR, &scalar) && scalar.type == CN_TYPE_INT64;
        if (ok) ids[i] = (uint64_t)scalar.u.i64;
    }
    ok = ok && expect(reader, CN_VE_LIST_END, &scalar);
    return cn_value_reader_close(reader) == CN_OK && ok;
}

/* The path of the chain from its first node: a node, then for each step a relationship and the node it reaches. */
static bool expect_chain(cn_value_reader reader, const uint64_t *nodes, const uint64_t *rels)
{
    cn_value scalar = {0};
    if (!expect(reader, CN_VE_PATH_BEGIN, &scalar) || scalar.type != CN_TYPE_PATH ||
        (scalar.flags & CN_VALUE_LARGE) == 0)
        return false;
    for (uint32_t k = 0; k <= CHAIN_STEPS; k++) {
        if (!expect(reader, CN_VE_PATH_NODE, &scalar) || scalar.type != CN_TYPE_NODE || scalar.u.node.id != nodes[k])
            return false;
        if (k < CHAIN_STEPS && (!expect(reader, CN_VE_PATH_REL, &scalar) || scalar.type != CN_TYPE_RELATIONSHIP ||
                                scalar.u.relationship.id != rels[k]))
            return false;
    }
    return expect(reader, CN_VE_PATH_END, &scalar);
}

CN_TEST(u_api_engine_large_path)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    uint64_t nodes[CHAIN_STEPS + 1];
    uint64_t rels[CHAIN_STEPS];
    CN_CHECK(open_chain("large_path", path, sizeof path, &database, &conn));
    CN_CHECK(query_open(conn, PATH_Q, &q));
    CN_CHECK(read_ids(q.batch, 1, nodes, CHAIN_STEPS + 1) && read_ids(q.batch, 2, rels, CHAIN_STEPS));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect_chain(reader, nodes, rels));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(query_open(conn, PATH_LIST_Q, &q));
    CN_CHECK(read_ids(q.batch, 1, nodes, CHAIN_STEPS + 1) && read_ids(q.batch, 2, rels, CHAIN_STEPS));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(expect_chain(reader, nodes, rels));
    CN_CHECK(expect_str(reader, CN_VE_SCALAR, "tail"));
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

CN_TEST(u_api_engine_large_items)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    cn_lob lob = {0};
    CN_CHECK(open_big("large_items", path, sizeof path, &database, &conn));
    // A small vector is a cell with its element kind, dimension and little-endian elements.
    double small[3] = {0};
    bool opened = query_open(conn, "RETURN vector([x IN range(1, 3) | toFloat(x) * 1.5]) AS v", &q);
    CN_CHECK(opened);
    if (opened) {
        CN_CHECK(cn_batch_value(q.batch, 0, 0, &scalar) == CN_OK && scalar.type == CN_TYPE_VECTOR && scalar.flags == 0);
        CN_CHECK(scalar.u.vector.element == CN_VEC_F64 && scalar.u.vector.dim == 3 && scalar.u.vector.data != nullptr);
        if (scalar.u.vector.data != nullptr && scalar.u.vector.dim == 3)
            memcpy(small, scalar.u.vector.data, sizeof small);
        CN_CHECK(small[0] == 1.5 && small[1] == 3.0 && small[2] == 4.5);
        CN_CHECK(query_close(&q));
    }
    CN_CHECK(query_open(conn, VECTOR_Q, &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect_lob(reader, CN_TYPE_VECTOR, &lob) && lob_vector_ok(lob) && cn_lob_close(lob) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(query_open(conn, VECTOR_LIST_Q, &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(expect_lob(reader, CN_TYPE_VECTOR, &lob) && lob_vector_ok(lob) && cn_lob_close(lob) == CN_OK);
    CN_CHECK(expect_str(reader, CN_VE_SCALAR, "tail"));
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(query_open(conn, VECTOR_MAP_Q, &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_MAP_BEGIN, &scalar));
    CN_CHECK(expect_str(reader, CN_VE_MAP_KEY, "n"));
    CN_CHECK(expect_int(reader, 1));
    CN_CHECK(expect_str(reader, CN_VE_MAP_KEY, "v"));
    CN_CHECK(expect_lob(reader, CN_TYPE_VECTOR, &lob) && lob_vector_ok(lob) && cn_lob_close(lob) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_MAP_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

CN_TEST(u_api_engine_large_skip)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    CN_CHECK(open_big("large_skip", path, sizeof path, &database, &conn));
    CN_CHECK(query_open(conn, "MATCH (b:Big) RETURN [b.s, 1, 'tail', b.s, null, 2.5] AS l", &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(cn_value_reader_skip(reader) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

/* text with each %s replaced by NAME 'k' bytes, where NAME is 100,000. */
static char *with_k(const char *format)
{
    enum : size_t { NAME = 100000 };
    char *text = malloc(strlen(format) + 4 * NAME);
    if (text == nullptr) return nullptr;
    size_t n = 0;
    for (const char *at = format; *at != 0; at++) {
        if (at[0] == '%' && at[1] == 's') {
            memset(text + n, 'k', NAME);
            n += NAME;
            at++;
        } else {
            text[n++] = *at;
        }
    }
    text[n] = 0;
    return text;
}

/* The one value of a one-row Gremlin statement, a double. Each %s in format is 100,000 'k' bytes. */
static bool gremlin_float(cn_conn conn, const char *format, double want)
{
    struct query q;
    cn_value value = {0};
    uint32_t rows = 0;
    char *text = with_k(format);
    bool ok = text != nullptr && cn_prepare(conn, CN_LANG_GREMLIN, text, strlen(text), 0, &q.stmt, nullptr) == CN_OK;
    free(text);
    ok = ok && cn_execute(q.stmt, &q.result, nullptr) == CN_OK &&
         cn_result_next(q.result, &q.batch, nullptr) == CN_OK && cn_batch_rows(q.batch, &rows) == CN_OK && rows == 1 &&
         cn_batch_value(q.batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_FLOAT64 && value.u.f64 == want;
    return query_close(&q) && ok;
}

CN_TEST(u_api_engine_large_list_literal)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_stmt_builder builder;
    static char chunk[4096 + 16] = "RETURN size([";
    size_t used = strlen(chunk);
    scratch_path(path, sizeof path, "large_list_literal");
    uint64_t before, peak;
    CN_CHECK(os_process_memory(&before, &peak) == CN_OK);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = api_minimum_memory(1),
                               .threads = 1,
                               .temp_max_bytes = 256ull << 20};
    CN_CHECK(options.memory_limit && cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_OK);
    for (uint32_t i = 0; i < 2000000; i++) {
        used += (size_t)snprintf(chunk + used, sizeof chunk - used, "%u%s", i, i == 1999999 ? "])" : ",");
        if (used >= 4096) {
            CN_CHECK(cn_prepare_append(builder, chunk, 4096, nullptr) == CN_OK);
            used -= 4096;
            memmove(chunk, chunk + 4096, used);
        }
    }
    CN_CHECK(cn_prepare_append(builder, chunk, used, nullptr) == CN_OK);
    static cn_error error;
    cn_status status = cn_prepare_end(builder, &q.stmt, &error);
    if (status != CN_OK && status != CN_ERR_TEMP_FULL) printf("  prepare: %s\n", cn_error_message(&error));
    if (status == CN_OK) {
        status = cn_execute(q.stmt, &q.result, nullptr);
        if (status == CN_OK) {
            cn_value value;
            CN_CHECK(cn_result_next(q.result, &q.batch, nullptr) == CN_OK);
            CN_CHECK(cn_batch_value(q.batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 &&
                     value.u.i64 == 2000000 && query_close(&q));
        } else
            CN_CHECK(cn_stmt_close(q.stmt) == CN_OK);
    }
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK);
    // The executable's static fixtures and earlier tests contribute to the peak over the lifetime of the process.
    const bool process_ok = stats.process_peak_bytes <= peak || stats.process_peak_bytes <= before + stats.limit;
    const bool engine_ok = (status == CN_OK || status == CN_ERR_TEMP_FULL) && stats.engine_peak <= stats.limit;
    if (!process_ok || !engine_ok)
        printf("  list status %u, engine peak %llu of %llu bytes, process peak %llu, starting private %llu\n", status,
               (unsigned long long)stats.engine_peak, (unsigned long long)stats.limit,
               (unsigned long long)stats.process_peak_bytes, (unsigned long long)before);
    CN_CHECK(process_ok && engine_ok);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(path));
}

/* A 100,000-byte map key and list item written as literals (the CLI prints such values through the reader), Gremlin
 * literals of 100,000 and 2,000 bytes, and math() over a 100,000-byte expression and label, and over 20 variables. */
CN_TEST(u_api_engine_large_literals)
{
    enum : size_t { NAME = 100000 };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    cn_lob lob = {0};
    uint64_t size = 0;
    char *text = malloc(NAME + 64);
    CN_CHECK(text != nullptr);
    memcpy(text, "RETURN {", 8);
    memset(text + 8, 'k', NAME);
    memcpy(text + 8 + NAME, ": 3} AS m", 10);
    CN_CHECK(open_big("large_literals", path, sizeof path, &database, &conn));
    CN_CHECK(query_open(conn, text, &q));
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_MAP_BEGIN, &scalar));
    CN_CHECK(expect(reader, CN_VE_MAP_KEY, &scalar) && (scalar.flags & CN_VALUE_LARGE) != 0);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK && cn_lob_size(lob, &size) == CN_OK && size == NAME);
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(expect_int(reader, 3));
    CN_CHECK(expect(reader, CN_VE_MAP_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    memcpy(text, "RETURN ['", 9);
    memset(text + 9, 'k', NAME);
    memcpy(text + 9 + NAME, "', 1] AS l", 11);
    cn_stmt_builder builder;
    uint32_t rows = 0;
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_OK);
    for (size_t off = 0, len = strlen(text); off < len; off += 4096)
        CN_CHECK(cn_prepare_append(builder, text + off, len - off < 4096 ? len - off : 4096, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_end(builder, &q.stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(q.stmt, &q.result, nullptr) == CN_OK && cn_result_next(q.result, &q.batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_rows(q.batch, &rows) == CN_OK && rows == 1);
    CN_CHECK(cn_value_reader_open(q.batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(expect(reader, CN_VE_LIST_BEGIN, &scalar));
    CN_CHECK(expect(reader, CN_VE_LARGE_SCALAR, &scalar) && scalar.type == CN_TYPE_STRING);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK && cn_lob_size(lob, &size) == CN_OK && size == NAME);
    for (uint64_t off = 0; off < NAME;) {
        uint32_t n = 0;
        CN_CHECK(cn_lob_read(lob, off, text, 4096, &n, nullptr) == CN_OK && n > 0 && text[0] == 'k');
        off += n;
    }
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(expect_int(reader, 1));
    CN_CHECK(expect(reader, CN_VE_LIST_END, &scalar));
    CN_CHECK(expect(reader, CN_VE_END, &scalar));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(query_close(&q));
    // A Gremlin string literal of the same length, written as a property and read back.
    memcpy(text, "g.addV('G').property('p', '", 27);
    memset(text + 27, 'g', NAME);
    memcpy(text + 27 + NAME, "')", 3);
    for (uint32_t round = 0; round < 2; round++) {
        if (round == 1) strcpy(text, "g.V().hasLabel('G').values('p')");
        CN_CHECK(cn_prepare(conn, CN_LANG_GREMLIN, text, strlen(text), 0, &q.stmt, nullptr) == CN_OK);
        CN_CHECK(cn_execute(q.stmt, &q.result, nullptr) == CN_OK);
        CN_CHECK(cn_result_next(q.result, &q.batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_rows(q.batch, &rows) == CN_OK && rows == 1);
        if (round == 1) {
            CN_CHECK(cn_batch_value(q.batch, 0, 0, &scalar) == CN_OK && scalar.type == CN_TYPE_STRING &&
                     scalar.u.bytes.len == NAME && (scalar.flags & CN_VALUE_LARGE) != 0);
            CN_CHECK(cn_lob_open(q.batch, 0, 0, &lob, nullptr) == CN_OK);
            for (uint64_t off = 0; off < NAME;) {
                uint32_t n = 0;
                CN_CHECK(cn_lob_read(lob, off, text, 4096, &n, nullptr) == CN_OK && n > 0 && text[0] == 'g' &&
                         text[n - 1] == 'g');
                off += n;
            }
            CN_CHECK(cn_lob_close(lob) == CN_OK);
        }
        CN_CHECK(query_close(&q));
    }
    memcpy(text, "g.inject(", 9);
    memset(text + 9, '7', 5000);
    strcpy(text + 5009, ".5m)");
    CN_CHECK(cn_prepare(conn, CN_LANG_GREMLIN, text, strlen(text), 0, &q.stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(q.stmt, &q.result, nullptr) == CN_OK && cn_result_next(q.result, &q.batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(q.batch, 0, 0, &scalar) == CN_OK && scalar.type == CN_TYPE_DECIMAL &&
             (scalar.flags & CN_VALUE_LARGE) != 0);
    CN_CHECK(query_close(&q));
    // Each operation must preserve all digits, including the fractional limb.
    const char *ops[] = {"sum", "minus", "mult", "div"};
    for (uint32_t i = 0; i < 4; i++) {
        const char *unit = i < 2 ? "0" : "1";
        int pos = snprintf(text, NAME, "g.withSack(");
        memset(text + pos, '7', 5000);
        pos += 5000;
        pos += snprintf(text + pos, NAME - (size_t)pos, ".5m).inject(%s).sack(%s).sack().is(P.eq(", unit, ops[i]);
        memset(text + pos, '7', 5000);
        strcpy(text + pos + 5000, ".5m)).count()");
        CN_CHECK(cn_prepare(conn, CN_LANG_GREMLIN, text, strlen(text), 0, &q.stmt, nullptr) == CN_OK);
        CN_CHECK(cn_execute(q.stmt, &q.result, nullptr) == CN_OK);
        CN_CHECK(cn_result_next(q.result, &q.batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_value(q.batch, 0, 0, &scalar) == CN_OK && scalar.type == CN_TYPE_INT64 && scalar.u.i64 == 1);
        CN_CHECK(query_close(&q));
    }
    const char *checks[] = {"g.V().hasLabel('G').fold().order(local).by('p').count(local)",
                            ("g.addV('Tags').property(list,'k',1,'m',7).property(list,'k',2,'m',8).iterate();"
                             "g.V().hasLabel('Tags').properties('k').values('m').sum()"),
                            "g.V().hasLabel('Tags').property(set,'k',2).values('k').count()",
                            "g.V().hasLabel('Tags').property(single,'k',3).values('k').count()"};
    const int64_t expected[] = {1, 15, 2, 1};
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(cn_prepare(conn, CN_LANG_GREMLIN, checks[i], strlen(checks[i]), 0, &q.stmt, nullptr) == CN_OK);
        CN_CHECK(cn_execute(q.stmt, &q.result, nullptr) == CN_OK);
        CN_CHECK(cn_result_next(q.result, &q.batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_value(q.batch, 0, 0, &scalar) == CN_OK && scalar.type == CN_TYPE_INT64 &&
                 scalar.u.i64 == expected[i]);
        CN_CHECK(query_close(&q));
    }
    // A 2,000-byte literal: past the inline limit, below the size that the arena holds.
    memcpy(text, "g.inject('", 10);
    memset(text + 10, 'i', 2000);
    memcpy(text + 2010, "')", 3);
    CN_CHECK(cn_prepare(conn, CN_LANG_GREMLIN, text, strlen(text), 0, &q.stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(q.stmt, &q.result, nullptr) == CN_OK && cn_result_next(q.result, &q.batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(q.batch, 0, 0, &scalar) == CN_OK && scalar.type == CN_TYPE_STRING &&
             scalar.u.bytes.len == 2000);
    CN_CHECK(query_close(&q));
    // math() over a 100,000-byte expression that names a 100,000-byte step label, and over 20 variables.
    CN_CHECK(exec_text(conn, "CREATE (:M {age: 3})") == CN_OK);
    CN_CHECK(gremlin_float(conn, "g.V().hasLabel('M').as('%s').values('age').math('%s * 2').by('age')", 6.0));
    char *labels = malloc(1024);
    CN_CHECK(labels != nullptr);
    size_t n = (size_t)snprintf(labels, 1024, "g.V().hasLabel('M')");
    for (uint32_t i = 0; i < 20; i++) n += (size_t)snprintf(labels + n, 1024 - n, ".as('v%u')", i);
    n += (size_t)snprintf(labels + n, 1024 - n, ".values('age').math('v0");
    for (uint32_t i = 1; i < 20; i++) n += (size_t)snprintf(labels + n, 1024 - n, " + v%u", i);
    (void)snprintf(labels + n, 1024 - n, "').by('age')");
    CN_CHECK(gremlin_float(conn, labels, 60.0));
    free(labels);
    free(text);
    CN_CHECK(close_big(path, database, conn));
}

/* The one row of a SPARQL statement. Each %s in format is 100,000 'k' bytes. */
static bool sparql_open(cn_conn conn, const char *format, struct query *q)
{
    uint32_t rows = 0;
    char *text = with_k(format);
    bool ok = text != nullptr && cn_prepare(conn, CN_LANG_SPARQL, text, strlen(text), 0, &q->stmt, nullptr) == CN_OK;
    free(text);
    return ok && cn_execute(q->stmt, &q->result, nullptr) == CN_OK &&
           cn_result_next(q->result, &q->batch, nullptr) == CN_OK && cn_batch_rows(q->batch, &rows) == CN_OK &&
           rows == 1;
}

static bool sparql_int(cn_conn conn, const char *format, int64_t want)
{
    struct query q;
    cn_value value = {0};
    bool ok = sparql_open(conn, format, &q) && cn_batch_value(q.batch, 0, 0, &value) == CN_OK &&
              value.type == CN_TYPE_INT64 && value.u.i64 == want;
    return query_close(&q) && ok;
}

static bool sparql_write(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    bool ok = cn_prepare(conn, CN_LANG_SPARQL, text, strlen(text), 0, &stmt, nullptr) == CN_OK;
    ok = ok && cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_close(result) == CN_OK;
    return cn_stmt_close(stmt) == CN_OK && ok;
}

/* 100,000-byte IRIs written in full, as a prefixed name and relative to BASE, read over quads written before and after
 * a reopen. */
CN_TEST(u_api_engine_sparql_long_iris)
{
    enum : size_t { NAME = 100000, IRI = NAME + 9 };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value value = {0};
    cn_lob lob = {0};
    uint64_t size = 0;
    char piece[1024];
    CN_CHECK(open_big("sparql_long_iris", path, sizeof path, &database, &conn));
    CN_CHECK(sparql_int(conn, "SELECT (STRLEN(STR(STRLANG('%s','EN'))) AS ?n) WHERE {}", NAME));
    CN_CHECK(sparql_int(conn, "SELECT (STRLEN(STR('%s'@en)) AS ?n) WHERE {}", NAME));
    CN_CHECK(sparql_int(conn, "BASE <http://p/%s/> SELECT (STRLEN(STR(IRI('q'))) AS ?n) WHERE {}", NAME + 11));
    char *decimal = malloc(5100);
    CN_CHECK(decimal != nullptr);
    int start = snprintf(decimal, 100, "SELECT (STRLEN(STR(");
    memset(decimal + start, '3', 5000);
    (void)snprintf(decimal + start + 5000, 100 - (size_t)start, ".5)) AS ?n) WHERE {}");
    CN_CHECK(sparql_int(conn, decimal, 5002));
    free(decimal);
    CN_CHECK(sparql_write(conn, "INSERT DATA { <http://e/a> <http://p/q> \"x\" }"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(sparql_write(conn, "INSERT DATA { <http://e/b> <http://p/q> \"y\" }"));
    CN_CHECK(sparql_int(conn, "SELECT (COUNT(*) AS ?n) WHERE { ?s ?p ?o FILTER(?p != <http://p/%s>) }", 2));
    CN_CHECK(sparql_int(conn, "SELECT (COUNT(*) AS ?n) WHERE { ?s <http://p/%s> ?o }", 0));
    // A 2,000-byte string: past the inline limit, below the size that the arena holds.
    char *mid = malloc(2100);
    CN_CHECK(mid != nullptr);
    size_t at = (size_t)snprintf(mid, 2100, "SELECT (STRLEN(\"");
    memset(mid + at, 'm', 2000);
    (void)snprintf(mid + at + 2000, 2100 - at - 2000, "\") AS ?n) WHERE {}");
    CN_CHECK(sparql_int(conn, mid, 2000));
    free(mid);
    CN_CHECK(
        sparql_open(conn,
                    "PREFIX p: <http://p/> BASE <http://p/a/b> SELECT (STR(p:%s) AS ?i) (STRLEN(STR(<../%s>)) AS ?n) "
                    "(STR(<../%s/../q>) AS ?q) (STRLEN(\"%s\") AS ?s) WHERE {}",
                    &q));
    CN_CHECK(cn_batch_value(q.batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_STRING &&
             (value.flags & CN_VALUE_LARGE) != 0);
    CN_CHECK(cn_lob_open(q.batch, 0, 0, &lob, nullptr) == CN_OK && cn_lob_size(lob, &size) == CN_OK && size == IRI);
    for (uint64_t off = 0; off < size;) {
        uint32_t n = 0;
        CN_CHECK(cn_lob_read(lob, off, piece, sizeof piece, &n, nullptr) == CN_OK && n > 0);
        for (uint32_t i = 0; i < n; i++) CN_CHECK(piece[i] == (off + i < 9 ? "http://p/"[off + i] : 'k'));
        off += n;
    }
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_batch_value(q.batch, 1, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == IRI);
    CN_CHECK(cn_batch_value(q.batch, 2, 0, &value) == CN_OK && value.type == CN_TYPE_STRING &&
             value.u.bytes.len == 10 && memcmp(value.u.bytes.ptr, "http://p/q", 10) == 0);
    CN_CHECK(cn_batch_value(q.batch, 3, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == NAME);
    CN_CHECK(query_close(&q));
    CN_CHECK(close_big(path, database, conn));
}

/* Terms of 990, 1,100 and 9,000 bytes, each used as a predicate and as an object. Every scan of the quads reads them
 * back, and a pattern that names one finds its quad, before and after a reopen. */
CN_TEST(u_api_engine_sparql_long_terms)
{
    static const uint32_t sizes[] = {990, 1100, 9000};
    enum : size_t { TEXT = 20000 };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    char *text = malloc(TEXT), *name = malloc(9001);
    CN_CHECK(text != nullptr && name != nullptr);
    CN_CHECK(open_big("sparql_long_terms", path, sizeof path, &database, &conn));
    int64_t total = 0;
    for (uint32_t i = 0; i < 3; i++) {
        memset(name, 'k', sizes[i]);
        name[sizes[i]] = 0;
        (void)snprintf(text, TEXT, "INSERT DATA { <http://e/a> <http://p/%s> \"%s\" }", name, name);
        CN_CHECK(sparql_write(conn, text));
        total += sizes[i];
    }
    for (uint32_t pass = 0; pass < 2; pass++) {
        CN_CHECK(sparql_int(conn, "SELECT (COUNT(*) AS ?n) WHERE { ?s ?p ?o }", 3));
        CN_CHECK(sparql_int(conn, "SELECT (SUM(STRLEN(STR(?p))) AS ?n) WHERE { ?s ?p ?o }", total + 3 * 9));
        CN_CHECK(sparql_int(conn, "SELECT (SUM(STRLEN(?o)) AS ?n) WHERE { ?s ?p ?o }", total));
        for (uint32_t i = 0; i < 3; i++) {
            memset(name, 'k', sizes[i]);
            name[sizes[i]] = 0;
            (void)snprintf(text, TEXT, "SELECT (COUNT(*) AS ?n) WHERE { ?s <http://p/%s> ?o }", name);
            CN_CHECK(sparql_int(conn, text, 1));
            (void)snprintf(text, TEXT, "SELECT (COUNT(*) AS ?n) WHERE { ?s ?p \"%s\" }", name);
            CN_CHECK(sparql_int(conn, text, 1));
        }
        if (pass == 1) break;
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
        CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    }
    free(name);
    free(text);
    CN_CHECK(close_big(path, database, conn));
}

/* A write that names a 100,000-byte property key and a 100,000-byte parameter, bound by name. */
CN_TEST(u_api_engine_long_names_write)
{
    enum : size_t { NAME = 100000 };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_error error;
    struct query q;
    cn_value count = {0};
    char *text = malloc(2 * NAME + 64), *param = malloc(NAME);
    CN_CHECK(text != nullptr && param != nullptr);
    memset(param, 'p', NAME);
    int at = snprintf(text, 64, "CREATE (:X {");
    memset(text + at, 'k', NAME);
    at += (int)NAME;
    text[at++] = ':';
    text[at++] = ' ';
    text[at++] = '$';
    memset(text + at, 'p', NAME);
    at += (int)NAME;
    memcpy(text + at, "})", 3);
    CN_CHECK(open_big("long_names_write", path, sizeof path, &database, &conn));
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error) == CN_OK);
    CN_CHECK(cn_bind_value(stmt, param, NAME, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 5}) == CN_OK);
    cn_result result;
    CN_CHECK(cn_execute(stmt, &result, &error) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(query_open(conn, "MATCH (n:X) RETURN count(*) AS c", &q) &&
             cn_batch_value(q.batch, 0, 0, &count) == CN_OK);
    CN_CHECK(count.type == CN_TYPE_INT64 && count.u.i64 == 1 && query_close(&q));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    // A later statement reads the property by its long key, as a column and in a filter.
    at = snprintf(text, 64, "MATCH (n:X) RETURN n.");
    memset(text + at, 'k', NAME);
    memcpy(text + at + NAME, " AS x", 6);
    CN_CHECK(query_open(conn, text, &q) && cn_batch_value(q.batch, 0, 0, &count) == CN_OK);
    CN_CHECK(count.type == CN_TYPE_INT64 && count.u.i64 == 5 && query_close(&q));
    at = snprintf(text, 64, "MATCH (n:X) WHERE n.");
    memset(text + at, 'k', NAME);
    memcpy(text + at + NAME, " = 5 RETURN count(*) AS c", 26);
    CN_CHECK(query_open(conn, text, &q) && cn_batch_value(q.batch, 0, 0, &count) == CN_OK);
    CN_CHECK(count.type == CN_TYPE_INT64 && count.u.i64 == 1 && query_close(&q));
    free(text);
    free(param);
    CN_CHECK(close_big(path, database, conn));
}

/* An index and a constraint named with 100,000 bytes: created, refused again under the same name after a reopen, and
 * dropped by that name. */
CN_TEST(u_api_engine_long_schema_names)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "long_schema_names");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    char *index = with_k("CREATE INDEX i%s FOR (n:P) ON (n.a)"), *again = with_k("CREATE INDEX i%s FOR (n:P) ON (n.b)");
    char *unique = with_k("CREATE CONSTRAINT c%s FOR (n:P) REQUIRE n.u IS UNIQUE");
    char *drop_index = with_k("DROP INDEX i%s"), *drop_unique = with_k("DROP CONSTRAINT c%s");
    CN_CHECK(index != nullptr && again != nullptr && unique != nullptr && drop_index != nullptr &&
             drop_unique != nullptr);
    CN_CHECK(exec_text(conn, index) == CN_OK && exec_text(conn, unique) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, again) == CN_ERR_SEMANTIC);
    CN_CHECK(exec_text(conn, "CREATE (:P {u: 1})") == CN_OK &&
             exec_text(conn, "CREATE (:P {u: 1})") == CN_ERR_CONSTRAINT);
    CN_CHECK(exec_text(conn, drop_unique) == CN_OK && exec_text(conn, "CREATE (:P {u: 1})") == CN_OK);
    CN_CHECK(exec_text(conn, drop_index) == CN_OK && exec_text(conn, drop_index) != CN_OK);
    free(index);
    free(again);
    free(unique);
    free(drop_index);
    free(drop_unique);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

static bool cypher_int(cn_conn conn, const char *text, int64_t want)
{
    struct query q;
    cn_value value = {0};
    bool ok = query_open(conn, text, &q) && cn_batch_value(q.batch, 0, 0, &value) == CN_OK &&
              value.type == CN_TYPE_INT64 && value.u.i64 == want;
    return query_close(&q) && ok;
}

/* Nodes of 200 and 5,000 labels, one of the labels written twice. One label is added, added again, and one is removed.
 * The labels are counted and matched, before and after a reopen. */
CN_TEST(u_api_engine_many_labels)
{
    static const uint32_t counts[] = {200, 5000};
    enum : size_t { TEXT = 60000 };
    char path[CN_TEST_PATH], query[256];
    cn_db database;
    cn_conn conn;
    char *text = malloc(TEXT);
    CN_CHECK(text != nullptr);
    scratch_path(path, sizeof path, "many_labels");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    for (uint32_t i = 0; i < 2; i++) {
        const uint32_t count = counts[i];
        size_t at = (size_t)snprintf(text, TEXT, "CREATE (");
        // Descending, so the write sorts them.
        for (uint32_t label = count; label-- > 0;) at += (size_t)snprintf(text + at, TEXT - at, ":L%u", label);
        (void)snprintf(text + at, TEXT - at, ":L7 {k: %u})", count);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        (void)snprintf(query, sizeof query, "MATCH (n {k: %u}) RETURN size(labels(n))", count);
        CN_CHECK(cypher_int(conn, query, count));
        (void)snprintf(text, TEXT, "MATCH (n {k: %u}) SET n:Extra", count);
        CN_CHECK(exec_text(conn, text) == CN_OK && cypher_int(conn, query, count + 1));
        CN_CHECK(exec_text(conn, text) == CN_OK && cypher_int(conn, query, count + 1));
        (void)snprintf(text, TEXT, "MATCH (n {k: %u}) REMOVE n:L3", count);
        CN_CHECK(exec_text(conn, text) == CN_OK && cypher_int(conn, query, count));
    }
    for (uint32_t pass = 0; pass < 2; pass++) {
        CN_CHECK(cypher_int(conn, "MATCH (n:Extra) RETURN count(*)", 2));
        CN_CHECK(cypher_int(conn, "MATCH (n:L3) RETURN count(*)", 0));
        CN_CHECK(cypher_int(conn, "MATCH (n:L199) RETURN count(*)", 2));
        CN_CHECK(cypher_int(conn, "MATCH (n:L4999) RETURN count(*)", 1));
        CN_CHECK(cypher_int(conn, "MATCH (n {k: 5000}) RETURN size(labels(n))", 5000));
        CN_CHECK(cypher_int(conn,
                            "MATCH (n {k: 5000}) UNWIND labels(n) AS l WITH l WHERE l = 'Extra' OR l = 'L7' "
                            "RETURN count(*)",
                            2));
        CN_CHECK(cypher_int(conn, "MATCH (n {k: 200}) RETURN size(labels(n))", 200));
        // Label tests that read the labels of each node, since the node of 5,000 has more than a scan keeps.
        CN_CHECK(cypher_int(conn, "MATCH (n) WHERE n:L7 OR n:Nope RETURN count(*)", 2));
        CN_CHECK(cypher_int(conn, "MATCH (n) WHERE n:L4999 AND NOT n:L3 RETURN count(*)", 1));
        CN_CHECK(cypher_int(conn, "MATCH (n) WHERE NOT n:L4999 RETURN count(*)", 1));
        if (pass == 1) break;
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
        CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    }
    free(text);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* A 50,000-byte key of 'k' repeated, so keys that differ only at their tail, or that are prefixes of one another, are
 * told apart only past the sorter's key window. */
#define LONG_KEY "reduce(s = '', x IN range(1, 5000) | s + 'kkkkkkkkkk')"

static bool list_is(cn_conn conn, const char *text, const char *want)
{
    struct text t;
    return show(conn, text, &t) && strcmp(t.bytes, want) == 0;
}

CN_TEST(u_api_engine_sort_long_keys)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "sort_long_keys");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND [3, 1, 2, 1, 0] AS i "
                     "WITH CASE i WHEN 0 THEN 'a' ELSE big + toString(i) END AS k, i ORDER BY k RETURN collect(i)",
                     "[0,1,1,2,3]"));
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND [3, 1, 2, 1, 0] AS i "
                     "WITH CASE i WHEN 0 THEN 'a' ELSE big + toString(i) END AS k, i ORDER BY k DESC RETURN collect(i)",
                     "[3,2,1,1,0]"));
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND [1, 2, 3, 4] AS i "
                     "WITH big + toString(i % 2) AS k, i ORDER BY k, i DESC RETURN collect(i)",
                     "[4,2,3,1]"));
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND [3, 1, 2, 1, 0] AS i "
                     "WITH CASE i WHEN 0 THEN 'a' ELSE big + toString(i) END AS k, i ORDER BY k LIMIT 3 "
                     "RETURN collect(i)",
                     "[0,1,1]"));
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND [3, 1, 2, 1, 0] AS i "
                     "WITH CASE i WHEN 0 THEN 'a' ELSE big + toString(i) END AS k, i ORDER BY k DESC LIMIT 2 "
                     "RETURN collect(i)",
                     "[3,2]"));
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND [1, 0, 2] AS i "
                     "WITH CASE i WHEN 0 THEN 'z' ELSE big + toString(i) END AS k, i ORDER BY k RETURN collect(i)",
                     "[1,2,0]"));
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND [11, 1, 2] AS i "
                     "WITH big + toString(i) AS k, i ORDER BY k RETURN collect(i)",
                     "[1,11,2]"));
    // 60 long rows of 7 keys, sorted among themselves.
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND range(1, 60) AS i "
                     "WITH big + toString(i % 7) AS k, i % 7 AS r ORDER BY k WITH collect(r) AS rs "
                     "RETURN CASE WHEN size(rs) = 60 AND all(j IN range(1, 59) WHERE rs[j - 1] <= rs[j]) "
                     "THEN 1 ELSE 0 END",
                     "1"));
    // 2,500 rows over several output batches. One in 50 is a long row whose key lies between the short keys 5 and 6.
    CN_CHECK(list_is(conn,
                     "WITH " LONG_KEY " AS big UNWIND range(1, 2500) AS i "
                     "WITH CASE WHEN i % 50 = 0 THEN '5' + big + toString(i % 7) ELSE toString(i % 9) END AS k, "
                     "CASE WHEN i % 50 = 0 THEN 50 + i % 7 ELSE 10 * (i % 9) END AS r ORDER BY k "
                     "WITH collect(r) AS rs "
                     "RETURN CASE WHEN size(rs) = 2500 AND all(j IN range(1, 2499) WHERE rs[j - 1] <= rs[j]) "
                     "THEN 1 ELSE 0 END",
                     "1"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* One CREATE of 700 nodes and 699 relationships (1,399 steps), run once and then under three rows, and counted before
 * and after a reopen. The operator takes any number of steps. */
CN_TEST(u_api_engine_many_writes)
{
    static const char unwind[] = "UNWIND range(1, 3) AS i ";
    enum : size_t { TEXT = 200000, PREFIX = sizeof unwind - 1 };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    char *text = malloc(TEXT);
    CN_CHECK(text != nullptr);
    scratch_path(path, sizeof path, "many_writes");
    memcpy(text, unwind, PREFIX);
    size_t at = PREFIX;
    at += (size_t)snprintf(text + at, TEXT - at, "CREATE (n0:W {k: 0})");
    for (uint32_t i = 1; i < 700; i++) at += (size_t)snprintf(text + at, TEXT - at, ", (n%u:W {k: %u})", i, i);
    for (uint32_t i = 0; i < 699; i++) at += (size_t)snprintf(text + at, TEXT - at, ", (n%u)-[:R]->(n%u)", i, i + 1);
    CN_CHECK(at < TEXT);
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, text + PREFIX) == CN_OK);
    CN_CHECK(cypher_int(conn, "MATCH (n:W) RETURN count(n)", 700));
    CN_CHECK(cypher_int(conn, "MATCH (n:W) RETURN sum(n.k)", 244650));
    CN_CHECK(cypher_int(conn, "MATCH (:W)-[r:R]->(:W) RETURN count(r)", 699));
    CN_CHECK(cypher_int(conn, "MATCH (a:W {k: 698})-[:R]->(b:W) RETURN b.k", 699));
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(cypher_int(conn, "MATCH (n:W) RETURN count(n)", 2800));
    CN_CHECK(cypher_int(conn, "MATCH (:W)-[r:R]->(:W) RETURN count(r)", 2796));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cypher_int(conn, "MATCH (n:W) RETURN count(n)", 2800));
    CN_CHECK(cypher_int(conn, "MATCH (:W)-[r:R]->(:W) RETURN count(r)", 2796));
    free(text);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* Each %s in format is a 512 KiB string of 'x', and %r is an 8,193-byte string of 'y'. Returns the statement's one
 * integer, or -1. */
static int64_t int_over_4g(cn_conn conn, uint32_t lang, const char *format)
{
    enum : size_t { S = 512u << 10, R = 8193 };
    char *text = malloc(strlen(format) + S + R);
    if (text == nullptr) return -1;
    size_t n = 0;
    for (const char *at = format; *at != 0; at++) {
        if (at[0] == '%' && (at[1] == 's' || at[1] == 'r')) {
            const size_t len = at[1] == 's' ? S : R;
            memset(text + n, at[1] == 's' ? 'x' : 'y', len);
            n += len;
            at++;
        } else {
            text[n++] = *at;
        }
    }
    cn_error err;
    struct query q;
    cn_value value = {0};
    uint32_t rows = 0;
    cn_status status = cn_prepare(conn, lang, text, n, 0, &q.stmt, &err);
    free(text);
    if (status != CN_OK) {
        printf("  lang %u prepare: %u %s\n", lang, status, cn_error_message(&err));
        return -1;
    }
    status = cn_execute(q.stmt, &q.result, &err);
    const bool executed = status == CN_OK;
    if (executed) status = cn_result_next(q.result, &q.batch, &err);
    if (status != CN_OK) {
        printf("  lang %u: %u %s\n", lang, status, cn_error_message(&err));
        if (executed) (void)cn_result_close(q.result);
        (void)cn_stmt_close(q.stmt);
        return -1;
    }
    bool ok = cn_batch_rows(q.batch, &rows) == CN_OK && rows == 1 && cn_batch_value(q.batch, 0, 0, &value) == CN_OK &&
              value.type == CN_TYPE_INT64;
    return query_close(&q) && ok ? value.u.i64 : -1;
}

/* A string result just over 4 GiB keeps its 64-bit length in every language that builds it. */
CN_TEST(x_api_engine_string_4g)
{
    static const int64_t want = (int64_t)(512u << 10) * 8193;
    if (getenv("CN_STRING_4G") == nullptr) return; // its own ctest entry, x_api_engine_string_4g
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "string_4g");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(int_over_4g(conn, CN_LANG_OPENCYPHER, "RETURN size(replace('%s', 'x', '%r'))") == want);
    CN_CHECK(int_over_4g(conn, CN_LANG_GREMLIN, "g.inject('%s').replace('x', '%r').length()") == want);
    CN_CHECK(int_over_4g(conn, CN_LANG_SPARQL, "SELECT (STRLEN(REPLACE(\"%s\", \"x\", \"%r\")) AS ?n) {}") == want);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* A satisfied LIMIT ends the inputs of a read statement in a read-write transaction too. Under a write it does not. */
CN_TEST(u_api_engine_limit_stops)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "limit_stops");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cypher_int(conn, "UNWIND range(1, 1000000000000) AS i WITH i LIMIT 3 RETURN sum(i)", 6));
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:L {k: 1})") == CN_OK);
    CN_CHECK(cypher_int(conn, "UNWIND range(1, 1000000000000) AS i WITH i LIMIT 3 RETURN sum(i)", 6));
    CN_CHECK(exec_text(conn, "UNWIND range(1, 50) AS i CREATE (:L {k: i}) WITH i LIMIT 2 RETURN i") == CN_OK);
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_OK);
    CN_CHECK(cypher_int(conn, "MATCH (n:L) RETURN count(n)", 51));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
