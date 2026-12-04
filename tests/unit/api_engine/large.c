/* Large values through the value reader: long lists, maps and nested containers, and the lob of each long string or key
 * they hold. The 2 MiB string is 16 digits repeated, so a wrong offset in any read is caught. */
#include "engine_test.h"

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

/* Reads the whole lob in pieces: its size is BIG_SIZE and every byte is 'x'. */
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

/* Lists as [a,b], maps as {k:a}; a large string item is written as B once its lob checks out. */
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

/* Runs one statement that returns one row and renders its first column; the statement is closed at its end. */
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

/* A query with one row, read through its batch; query_close releases everything it opened. */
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

/* A database at a fresh path with the Big node. */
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
    return DeleteFileA(path) != 0 && ok;
}

/* The 2 MiB string: its size, and every byte at offset o is DIGITS[o % 16], read in pieces. */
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

/* A large string scalar whose lob holds the 2 MiB string; the lob is closed again. */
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
    char path[MAX_PATH];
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
    CN_CHECK(DeleteFileA(path));
}

CN_TEST(u_api_engine_large_list)
{
    char path[MAX_PATH];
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
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_ERR_MISUSE);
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
    char path[MAX_PATH];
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
    char path[MAX_PATH];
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
    char path[MAX_PATH];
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
    char path[MAX_PATH];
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

/* A vector of VEC_DIM float64 elements, element i (from 1) being 1.5 i: the element byte, the dimension, the data. */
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

/* The value of a large scalar of type, its lob opened into lob; the caller closes it. */
static bool expect_lob(cn_value_reader reader, uint32_t type, cn_lob *lob)
{
    cn_value scalar = {0};
    return expect(reader, CN_VE_LARGE_SCALAR, &scalar) && scalar.type == type && (scalar.flags & CN_VALUE_LARGE) != 0 &&
           cn_value_reader_lob(reader, lob) == CN_OK;
}

/* The ints of the list in column col of the batch's row 0, n of them, into ids. */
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

/* The path of the chain from its first node: a node, then per step a relationship and the node it reaches. */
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
    char path[MAX_PATH];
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
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    struct query q;
    cn_value scalar = {0};
    cn_value_reader reader;
    cn_lob lob = {0};
    CN_CHECK(open_big("large_items", path, sizeof path, &database, &conn));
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
    char path[MAX_PATH];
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
