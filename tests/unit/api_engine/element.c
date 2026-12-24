/* cn_element_open: the labels, the properties and one property of nodes and relationships, read at the batch's view. */
#include "engine_test.h"

#include <stdlib.h>

/* The reader's events as text: [ ] and { } around containers, a space before each item, key: before a value, and a
 * string as is. A large string is written as #length, with its bytes read through its lob and checked to be all 'y'. */
static bool events_text(cn_value_reader reader, char *out, size_t cap)
{
    size_t len = 0;
    out[0] = 0;
    for (;;) {
        cn_value_event event = 0;
        cn_value value;
        cn_status status = cn_value_reader_next(reader, &event, &value, nullptr);
        if (status != CN_OK) return false;
        char piece[256] = "";
        switch (event) {
        case CN_VE_END: return true;
        case CN_VE_LIST_BEGIN: snprintf(piece, sizeof piece, "["); break;
        case CN_VE_LIST_END: snprintf(piece, sizeof piece, " ]"); break;
        case CN_VE_MAP_BEGIN: snprintf(piece, sizeof piece, "{"); break;
        case CN_VE_MAP_END: snprintf(piece, sizeof piece, " }"); break;
        case CN_VE_MAP_KEY:
        case CN_VE_SCALAR:
        case CN_VE_LARGE_SCALAR: {
            const char *after = event == CN_VE_MAP_KEY ? ":" : "";
            if (value.flags & CN_VALUE_LARGE) {
                cn_lob lob;
                uint64_t size = 0, at = 0;
                char buf[2048];
                if (cn_value_reader_lob(reader, &lob) != CN_OK || cn_lob_size(lob, &size) != CN_OK) return false;
                while (at < size) {
                    uint32_t n = 0;
                    if (cn_lob_read(lob, at, buf, sizeof buf, &n, nullptr) != CN_OK || n == 0) return false;
                    for (uint32_t i = 0; i < n; i++)
                        if (buf[i] != 'y') return false;
                    at += n;
                }
                if (cn_lob_close(lob) != CN_OK) return false;
                snprintf(piece, sizeof piece, " #%llu%s", (unsigned long long)size, after);
            } else if (value.type == CN_TYPE_STRING) {
                snprintf(piece, sizeof piece, " %.*s%s", (int)value.u.bytes.len, (const char *)value.u.bytes.ptr,
                         after);
            } else if (value.type == CN_TYPE_INT64) {
                snprintf(piece, sizeof piece, " %lld", (long long)value.u.i64);
            } else if (value.type == CN_TYPE_FLOAT64) {
                snprintf(piece, sizeof piece, " %g", value.u.f64);
            } else if (value.type == CN_TYPE_NULL) {
                snprintf(piece, sizeof piece, " null");
            } else {
                snprintf(piece, sizeof piece, " ?%u", value.type);
            }
            break;
        }
        default: snprintf(piece, sizeof piece, " <%u>", event);
        }
        size_t n = strlen(piece);
        if (len + n >= cap) return false;
        memcpy(out + len, piece, n + 1);
        len += n;
    }
}

/* The part of the element as text, or the status of the open as text. */
static void part_text(cn_batch batch, const cn_value *element, uint32_t part, const char *key, char *out, size_t cap)
{
    cn_value_reader reader;
    cn_status status = cn_element_open(batch, element, part, key, key == nullptr ? 0 : strlen(key), &reader, nullptr);
    if (status != CN_OK) {
        snprintf(out, cap, "error %d", (int)status);
        return;
    }
    if (!events_text(reader, out, cap)) snprintf(out, cap, "bad events");
    if (cn_value_reader_close(reader) != CN_OK) snprintf(out, cap, "bad close");
}

static bool part_is(cn_batch batch, const cn_value *element, uint32_t part, const char *key, const char *want)
{
    static char text[8192];
    part_text(batch, element, part, key, text, sizeof text);
    if (strcmp(text, want) == 0) return true;
    printf("  got \"%s\", want \"%s\"\n", text, want);
    return false;
}

static cn_status prepare(cn_conn conn, const char *text, cn_stmt *stmt)
{
    return cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, stmt, nullptr);
}

/* A node with two labels, small and large properties and a relationship, read from cells, a list and a path. Also one
 * property and an absent one, the rows of an autocommit write itself, and a reader already open on the batch. */
CN_TEST(u_api_engine_element_open)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value, node, rel;
    scratch_path(path, sizeof path, "element_open");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    static char big[2001];
    memset(big, 'y', 2000);
    CN_CHECK(prepare(conn, "CREATE (:A:B {name: 'x', n: 1, big: $big})-[:R {w: 2.5}]->(:C)", &stmt) == CN_OK);
    value = (cn_value){.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)big, 2000}};
    CN_CHECK(cn_bind_value(stmt, "big", 3, &value) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);

    CN_CHECK(prepare(conn, "MATCH p = (a:A)-[r:R]->(b) RETURN a, r, [b, a] AS l, p", &stmt) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &node) == CN_OK && node.type == CN_TYPE_NODE);
    CN_CHECK(cn_batch_value(batch, 1, 0, &rel) == CN_OK && rel.type == CN_TYPE_RELATIONSHIP);
    CN_CHECK(part_is(batch, &node, CN_PART_LABELS, nullptr, "[ A B ]"));
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTIES, nullptr, "{ name: x n: 1 big: #2000 }"));
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTY, "n", " 1"));
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTY, "big", " #2000"));
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTY, "nothing", " null"));
    CN_CHECK(part_is(batch, &rel, CN_PART_LABELS, nullptr, "[ R ]"));
    CN_CHECK(part_is(batch, &rel, CN_PART_PROPERTIES, nullptr, "{ w: 2.5 }"));
    CN_CHECK(part_is(batch, &rel, CN_PART_PROPERTY, "w", " 2.5"));

    // Elements met inside a list and a path, opened while the value reader of the same batch stays open.
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_value first, step;
    CN_CHECK(cn_value_reader_open(batch, 2, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_LIST_BEGIN);
    CN_CHECK(cn_value_reader_next(reader, &event, &first, nullptr) == CN_OK && first.type == CN_TYPE_NODE);
    CN_CHECK(part_is(batch, &first, CN_PART_LABELS, nullptr, "[ C ]"));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(cn_value_reader_open(batch, 3, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_PATH_BEGIN);
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_PATH_NODE);
    CN_CHECK(cn_value_reader_next(reader, &event, &step, nullptr) == CN_OK && event == CN_VE_PATH_REL);
    CN_CHECK(part_is(batch, &step, CN_PART_PROPERTIES, nullptr, "{ w: 2.5 }"));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    value = (cn_value){.type = CN_TYPE_INT64};
    CN_CHECK(cn_element_open(batch, &value, CN_PART_LABELS, nullptr, 0, &reader, nullptr) == CN_ERR_TYPE);
    CN_CHECK(cn_element_open(batch, &node, 9, nullptr, 0, &reader, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);

    // An autocommit write reads the elements of its own rows.
    CN_CHECK(prepare(conn, "CREATE (n:W {k: 'v'}) RETURN n", &stmt) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &node) == CN_OK && node.type == CN_TYPE_NODE);
    CN_CHECK(part_is(batch, &node, CN_PART_LABELS, nullptr, "[ W ]"));
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTIES, nullptr, "{ k: v }"));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* 400 properties, one of them with a 1,500-byte name. They exceed an inline value, so the reader walks them as a large
 * value. The labels exceed one too. */
CN_TEST(u_api_engine_element_many)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value node;
    scratch_path(path, sizeof path, "element_many");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    enum { PROPS = 400, NAME = 1500 };
    size_t cap = 64 * PROPS + NAME + 256;
    char *text = malloc(cap), *want = malloc(cap);
    CN_CHECK(text != nullptr && want != nullptr);
    size_t len = (size_t)snprintf(text, cap, "CREATE (:M:N:O {`");
    memset(text + len, 'y', NAME);
    len += NAME;
    len += (size_t)snprintf(text + len, cap - len, "`: 0");
    size_t wlen = (size_t)snprintf(want, cap, "{");
    for (int i = 1; i <= PROPS; i++) len += (size_t)snprintf(text + len, cap - len, ", p%d: %d", i, i);
    snprintf(text + len, cap - len, "})");
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(prepare(conn, "MATCH (n:M) RETURN n", &stmt) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &node) == CN_OK && node.type == CN_TYPE_NODE);
    CN_CHECK(part_is(batch, &node, CN_PART_LABELS, nullptr, "[ M N O ]"));
    // Properties come in the element's stored order, so the test checks each one once, whatever the order.
    char *got = malloc(cap);
    CN_CHECK(got != nullptr);
    part_text(batch, &node, CN_PART_PROPERTIES, nullptr, got, cap);
    CN_CHECK(strstr(got, " #1500: 0 ") != nullptr);
    wlen += strlen(" #1500: 0 }");
    for (int i = 1; i <= PROPS; i++) {
        char item[32];
        wlen += (size_t)snprintf(item, sizeof item, " p%d: %d", i, i);
        CN_CHECK(strstr(got, strcat(item, " ")) != nullptr);
    }
    CN_CHECK(strncmp(got, "{ ", 2) == 0 && strlen(got) == wlen);
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTY, "p400", " 400"));
    free(got);
    free(text);
    free(want);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A batch of an autocommit read keeps its view: a node that another connection deletes afterwards still reads, even
 * after the result and statement close. A batch of an explicit transaction reads while the transaction is open, then
 * gives CN_ERR_HANDLE_CLOSED. */
CN_TEST(u_api_engine_element_view)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn, other;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value node;
    cn_value_reader reader;
    scratch_path(path, sizeof path, "element_view");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &other, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:V {k: 1})") == CN_OK);
    CN_CHECK(prepare(conn, "MATCH (n:V) RETURN n", &stmt) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &node) == CN_OK && node.type == CN_TYPE_NODE);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(exec_text(other, "MATCH (n:V) DETACH DELETE n") == CN_OK);
    CN_CHECK(part_is(batch, &node, CN_PART_LABELS, nullptr, "[ V ]"));
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTY, "k", " 1"));
    CN_CHECK(cn_batch_release(batch) == CN_OK);

    CN_CHECK(exec_text(conn, "CREATE (:T {k: 2})") == CN_OK);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, "MATCH (n:T) RETURN n", &stmt) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &node) == CN_OK && node.type == CN_TYPE_NODE);
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTIES, nullptr, "{ k: 2 }"));
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (n:T) SET n.k = 3") == CN_OK);
    CN_CHECK(part_is(batch, &node, CN_PART_PROPERTY, "k", " 3"));
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_OK);
    CN_CHECK(cn_element_open(batch, &node, CN_PART_LABELS, nullptr, 0, &reader, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(cn_element_open(batch, &node, CN_PART_LABELS, nullptr, 0, &reader, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_disconnect(other) == CN_OK && cn_disconnect(conn) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A batch of a read-only transaction keeps that transaction as its view after its commit, and after its rollback: the
 * property reads as it was while another connection changes it and then deletes the node, also once the connection
 * runs a later transaction. */
CN_TEST(u_api_engine_element_read_only_view)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn, other;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value node;
    scratch_path(path, sizeof path, "element_read_only_view");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &other, nullptr) == CN_OK);
    for (uint32_t commit = 0; commit < 2; commit++) {
        CN_CHECK(exec_text(conn, "CREATE (:R {k: 1})") == CN_OK);
        CN_CHECK(cn_begin(conn, CN_TXN_READ_ONLY, nullptr) == CN_OK);
        CN_CHECK(prepare(conn, "MATCH (n:R) RETURN n", &stmt) == CN_OK);
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_value(batch, 0, 0, &node) == CN_OK && node.type == CN_TYPE_NODE);
        CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
        CN_CHECK((commit ? cn_commit(conn, nullptr, nullptr) : cn_rollback(conn)) == CN_OK);
        CN_CHECK(exec_text(other, "MATCH (n:R) SET n.k = 2") == CN_OK);
        CN_CHECK(part_is(batch, &node, CN_PART_PROPERTY, "k", " 1"));
        CN_CHECK(cn_begin(conn, CN_TXN_READ_ONLY, nullptr) == CN_OK);
        CN_CHECK(query_i64(conn, "MATCH (n:R) RETURN n.k") == 2);
        CN_CHECK(exec_text(other, "MATCH (n:R) DETACH DELETE n") == CN_OK);
        CN_CHECK(part_is(batch, &node, CN_PART_PROPERTIES, nullptr, "{ k: 1 }"));
        CN_CHECK(cn_rollback(conn) == CN_OK);
        CN_CHECK(part_is(batch, &node, CN_PART_LABELS, nullptr, "[ R ]"));
        CN_CHECK(cn_batch_release(batch) == CN_OK);
    }
    CN_CHECK(cn_disconnect(other) == CN_OK && cn_disconnect(conn) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
