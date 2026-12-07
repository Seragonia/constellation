/* Gremlin labels given as parameters: the prepare waits for the values, each execute compiles for its own. */
#include "engine_test.h"

/* The count text returns with x bound as type to value, or the first failing status. */
static cn_status count_with(cn_stmt stmt, uint32_t type, const char *value, int64_t *count)
{
    cn_result result;
    cn_batch batch;
    cn_value cell;
    *count = -1;
    cn_status status = cn_bind_text(stmt, "x", 1, type, value, strlen(value), nullptr);
    if (status == CN_OK) status = cn_execute(stmt, &result, nullptr);
    if (status != CN_OK) return status;
    status = cn_result_next(result, &batch, nullptr);
    if (status == CN_OK) {
        status = cn_batch_value(batch, 0, 0, &cell);
        if (status == CN_OK) *count = cell.type == CN_TYPE_INT64 ? cell.u.i64 : -1;
        if (cn_batch_release(batch) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* hasLabel(x) prepares before x has a value, and two executes with two labels give each label's count. */
CN_TEST(u_api_engine_gremlin_label_param)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    int64_t count = 0;
    scratch_path(path, sizeof path, "gremlin_param");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:P {age: 30}), (:P {age: 25}), (:P:Q {age: 35}), (:Q)") == CN_OK);
    const char text[] = "g.V().hasLabel(x).count()";
    CN_CHECK(cn_prepare(conn, CN_LANG_GREMLIN, text, sizeof text - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(count_with(stmt, CN_TYPE_STRING, "P", &count) == CN_OK && count == 3);
    CN_CHECK(count_with(stmt, CN_TYPE_STRING, "Q", &count) == CN_OK && count == 2);
    CN_CHECK(count_with(stmt, CN_TYPE_STRING, "P", &count) == CN_OK && count == 3);
    CN_CHECK(count_with(stmt, CN_TYPE_INT64, "3", &count) == CN_ERR_TYPE);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}

/* The int64 in the first row of a Gremlin text, or the first failing status. */
static cn_status gremlin_count(cn_conn conn, const char *text, int64_t *count)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value cell;
    *count = -1;
    cn_status status = cn_prepare(conn, CN_LANG_GREMLIN, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, nullptr);
        if (status == CN_OK) {
            status = cn_batch_value(batch, 0, 0, &cell);
            if (status == CN_OK) *count = cell.type == CN_TYPE_INT64 ? cell.u.i64 : -1;
            if (cn_batch_release(batch) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
        }
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* call() runs a procedure of the CALL namespace: once from the source, once per traverser mid-traversal. */
CN_TEST(u_api_engine_gremlin_call)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    int64_t count = 0;
    scratch_path(path, sizeof path, "gremlin_call");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:P)-[:K]->(:P), (:P), (:Q)") == CN_OK);
    CN_CHECK(gremlin_count(conn, "g.call('algo.wcc').count()", &count) == CN_OK && count == 4);
    CN_CHECK(gremlin_count(conn, "g.call('algo.wcc').select('component').dedup().count()", &count) == CN_OK &&
             count == 3);
    CN_CHECK(gremlin_count(conn, "g.V().call('algo.estimate', ['name': 'wcc']).count()", &count) == CN_OK &&
             count == 4);
    CN_CHECK(gremlin_count(conn, "g.call('algo.estimate').with('name', 'wcc').count()", &count) == CN_OK &&
             count == 1);
    CN_CHECK(gremlin_count(conn, "g.call('no.such').count()", &count) == CN_ERR_SEMANTIC);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}

/* GQL and SQL/PGQ wait for the ISO texts (decision Q12): a prepare is CN_ERR_UNSUPPORTED and names the language. */
CN_TEST(u_api_engine_unbuilt_languages)
{
    static const struct {
        uint32_t lang;
        const char *name;
    } unbuilt[] = {{CN_LANG_GQL, "GQL"}, {CN_LANG_SQLPGQ, "SQL/PGQ"}};
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "unbuilt_languages");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    for (uint32_t i = 0; i < sizeof unbuilt / sizeof unbuilt[0]; i++) {
        cn_error error;
        cn_stmt stmt;
        CN_CHECK(cn_prepare(conn, unbuilt[i].lang, "RETURN 1", 8, 0, &stmt, &error) == CN_ERR_UNSUPPORTED);
        CN_CHECK(strstr(cn_error_message(&error), unbuilt[i].name) != nullptr);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}

/* The GraphQL response of text in out, or the first failing status. */
static cn_status graphql_text(cn_conn conn, const char *text, char *out, size_t cap)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value cell;
    out[0] = 0;
    cn_status status = cn_prepare(conn, CN_LANG_GRAPHQL, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    uint32_t columns = 0;
    status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        status = cn_result_column_count(result, &columns);
        if (status == CN_OK && columns != 0) status = cn_result_next(result, &batch, nullptr);
        if (status == CN_OK && columns != 0) {
            status = cn_batch_value(batch, 0, 0, &cell);
            if (status == CN_OK && cell.type == CN_TYPE_STRING && cell.u.bytes.len < cap) {
                memcpy(out, cell.u.bytes.ptr, cell.u.bytes.len);
                out[cell.u.bytes.len] = 0;
            }
            if (cn_batch_release(batch) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* GraphQL nested values: a list of lists and a custom scalar written, returned as JSON and filtered; a list or object
 * where a String is wanted refused; a float literal longer than 63 bytes; a list of lists in introspection. */
CN_TEST(u_api_engine_graphql_nested_values)
{
    static char got[2048];
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "graphql_nested");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(graphql_text(conn, "scalar J type P @node(label: \"P\") { name: String age: Int g: [[Int!]] d: J }", got,
                          sizeof got) == CN_OK);
    CN_CHECK(graphql_text(conn,
                          "mutation { createP(input: {name: \"Eve\", age: 25, g: [[1, 2], [3]], "
                          "d: {a: [1, {b: \"x\\\"\"}], c: [], e: {}}}) { name g d } }",
                          got, sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"createP\":[{\"name\":\"Eve\",\"g\":[[1,2],[3]],"
                         "\"d\":{\"a\":[1,{\"b\":\"x\\\"\"}],\"c\":[],\"e\":{}}}]}}") == 0);
    CN_CHECK(graphql_text(conn, "{ p(where: {g: {eq: [[1, 2], [3]]}}) { name } }", got, sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"p\":[{\"name\":\"Eve\"}]}}") == 0);
    CN_CHECK(graphql_text(conn, "{ p(where: {d: {eq: {a: [1, {b: \"x\\\"\"}], c: [], e: {}}}}) { name } }", got,
                          sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"p\":[{\"name\":\"Eve\"}]}}") == 0);
    CN_CHECK(graphql_text(conn,
                          "{ p(where: {age: {lt: 25.0000000000000000000000000000000000000000000000000000000000000001}"
                          "}) { name } }",
                          got, sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"p\":[]}}") == 0);
    CN_CHECK(graphql_text(conn, "{ p(where: {name: {eq: [[\"a\"]]}}) { name } }", got, sizeof got) ==
             CN_ERR_SEMANTIC);
    CN_CHECK(graphql_text(conn, "{ p(where: {name: {eq: {a: 1}}}) { name } }", got, sizeof got) == CN_ERR_SEMANTIC);
    CN_CHECK(graphql_text(conn, "{ __type(name: \"P\") { fields { type { kind ofType { kind ofType { kind } } } } } }",
                          got, sizeof got) == CN_OK);
    CN_CHECK(strstr(got, "{\"kind\":\"LIST\",\"ofType\":{\"kind\":\"LIST\",\"ofType\":{\"kind\":\"NON_NULL\"}}}") !=
             nullptr);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}
