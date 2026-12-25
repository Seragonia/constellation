/* Gremlin labels given as parameters: the prepare waits for the values, and each execute compiles for its own. */
#include "engine_test.h"

/* The count that text returns with x bound to value as type, or the first failing status. */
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

/* hasLabel(x) prepares before x has a value, and two executes with two labels each give the count of their label. */
CN_TEST(u_api_engine_gremlin_label_param)
{
    char path[CN_TEST_PATH];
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
    CN_CHECK(exec_text(conn, "CREATE (v:Loop), (v)-[:R]->(v), (v)-[:R]->(v)") == CN_OK);
    const char bulk[] = "g.V().hasLabel('Loop').repeat(__.out()).times(12)";
    CN_CHECK(cn_prepare(conn, CN_LANG_GREMLIN, bulk, sizeof bulk - 1, 0, &stmt, nullptr) == CN_OK);
    cn_result result;
    cn_batch batch;
    cn_status status;
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    count = 0;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
        uint32_t rows = 0;
        CN_CHECK(cn_batch_rows(batch, &rows) == CN_OK);
        count += rows;
        CN_CHECK(cn_batch_release(batch) == CN_OK);
    }
    CN_CHECK(status == CN_EOF && count == 4096);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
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

/* call() runs a procedure of the CALL namespace: once from the source, and once per traverser in mid-traversal. */
CN_TEST(u_api_engine_gremlin_call)
{
    char path[CN_TEST_PATH];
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
    CN_CHECK(gremlin_count(conn, "g.call('algo.estimate').with('name', 'wcc').count()", &count) == CN_OK && count == 1);
    CN_CHECK(gremlin_count(conn, "g.call('no.such').count()", &count) == CN_ERR_SEMANTIC);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* The first cell of a batch, a string too large to stay inline. */
static cn_status large_text(cn_batch batch, char *out, size_t cap)
{
    cn_lob lob;
    uint64_t size = 0, at = 0;
    cn_status status = cn_lob_open(batch, 0, 0, &lob, nullptr);
    if (status != CN_OK) return status;
    status = cn_lob_size(lob, &size);
    if (status == CN_OK && size >= cap) status = CN_ERR_ARGUMENT;
    while (status == CN_OK && at < size) {
        uint32_t n = 0;
        status = cn_lob_read(lob, at, out + at, (uint32_t)(size - at), &n, nullptr);
        if (status == CN_OK && n == 0) status = CN_ERR_INTERNAL;
        at += n;
    }
    out[at] = 0;
    if (cn_lob_close(lob) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* Writes the GraphQL response of text to out, or returns the first failing status. The variable name is bound to value
 * when it is given. */
static cn_status graphql_bound(cn_conn conn, const char *text, const char *name, const cn_value *value, char *out,
                               size_t cap)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value cell;
    out[0] = 0;
    cn_status status = cn_prepare(conn, CN_LANG_GRAPHQL, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    uint32_t columns = 0;
    if (value != nullptr) status = cn_bind_value(stmt, name, strlen(name), value);
    if (status == CN_OK) status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        status = cn_result_column_count(result, &columns);
        if (status == CN_OK && columns != 0) status = cn_result_next(result, &batch, nullptr);
        if (status == CN_OK && columns != 0) {
            status = cn_batch_value(batch, 0, 0, &cell);
            if (status == CN_OK && cell.type == CN_TYPE_STRING && (cell.flags & CN_VALUE_LARGE)) {
                status = large_text(batch, out, cap);
            } else if (status == CN_OK && cell.type == CN_TYPE_STRING && cell.u.bytes.len < cap) {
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

static cn_status graphql_text(cn_conn conn, const char *text, char *out, size_t cap)
{
    return graphql_bound(conn, text, nullptr, nullptr, out, cap);
}

/* GraphQL variables bound by name: an unbound one takes its default, an Int outside 32 bits is refused, and a single
 * value where a list is wanted becomes a list of it. */
CN_TEST(u_api_engine_graphql_variables)
{
    static char got[2048];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "graphql_variables");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(graphql_text(conn, "type P @node(label: \"P\") { name: String age: Int }", got, sizeof got) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:P {name: 'Ann', age: 30}), (:P {name: 'Bob', age: 25})") == CN_OK);
    static const char by_age[] = "query ($a: Int = 30) { p(where: {age: {eq: $a}}) { name } }";
    cn_value age = {.type = CN_TYPE_INT64, .u.i64 = 25};
    CN_CHECK(graphql_text(conn, by_age, got, sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"p\":[{\"name\":\"Ann\"}]}}") == 0);
    CN_CHECK(graphql_bound(conn, by_age, "a", &age, got, sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"p\":[{\"name\":\"Bob\"}]}}") == 0);
    age.u.i64 = 3000000000;
    CN_CHECK(graphql_bound(conn, by_age, "a", &age, got, sizeof got) == CN_ERR_SEMANTIC);
    cn_value ann = {.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)"Ann", 3}};
    CN_CHECK(graphql_bound(conn, "query ($n: [String!]) { p(where: {name: {in: $n}}) { name } }", "n", &ann, got,
                           sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"p\":[{\"name\":\"Ann\"}]}}") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* GraphQL nested values: a list of lists and a custom scalar are written, returned as JSON and filtered. A list or
 * object where a String is wanted is refused. Also a float literal longer than 63 bytes, and a list of lists in
 * introspection. */
CN_TEST(u_api_engine_graphql_nested_values)
{
    static char got[2048];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "graphql_nested");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(graphql_text(conn,
                          "scalar J type P @node(label: \"P\") { name: String age: Int s: Float g: [[Int!]] d: J }",
                          got, sizeof got) == CN_OK);
    CN_CHECK(graphql_text(conn,
                          "mutation { createP(input: {name: \"Eve\", age: 25, s: 25, g: [[1, 2], [3]], "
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
                          "{ p(where: {s: {lt: 25.0000000000000000000000000000000000000000000000000000000000000001}"
                          "}) { name } }",
                          got, sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"p\":[]}}") == 0);
    CN_CHECK(graphql_text(conn, "{ p(where: {name: {eq: [[\"a\"]]}}) { name } }", got, sizeof got) == CN_ERR_SEMANTIC);
    CN_CHECK(graphql_text(conn, "{ p(where: {name: {eq: {a: 1}}}) { name } }", got, sizeof got) == CN_ERR_SEMANTIC);
    CN_CHECK(graphql_text(conn, "{ __type(name: \"P\") { fields { type { kind ofType { kind ofType { kind } } } } } }",
                          got, sizeof got) == CN_OK);
    CN_CHECK(strstr(got, "{\"kind\":\"LIST\",\"ofType\":{\"kind\":\"LIST\",\"ofType\":{\"kind\":\"NON_NULL\"}}}") !=
             nullptr);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* Two people who know the same person each show that person and the related items below. */
CN_TEST(u_api_engine_graphql_shared_item)
{
    static char got[2048];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "graphql_shared");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(graphql_text(conn,
                          "type P @node(label: \"P\") { name: String "
                          "knows: [P!]! @relationship(type: \"KNOWS\", direction: OUT) "
                          "likes: [P!]! @relationship(type: \"LIKES\", direction: OUT) }",
                          got, sizeof got) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (a:P {name: 'Ann'}), (d:P {name: 'Dan'}), (b:P {name: 'Bob'}), "
                             "(c:P {name: 'Cid'}), (a)-[:KNOWS]->(b), (d)-[:KNOWS]->(b), (b)-[:LIKES]->(c)") == CN_OK);
    CN_CHECK(graphql_text(conn, "{ p(where: {name: {in: [\"Ann\", \"Dan\"]}}) { name knows { likes { name } } } }", got,
                          sizeof got) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"p\":[{\"name\":\"Ann\",\"knows\":[{\"likes\":[{\"name\":\"Cid\"}]}]},"
                         "{\"name\":\"Dan\",\"knows\":[{\"likes\":[{\"name\":\"Cid\"}]}]}]}}") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* The introspection query that GraphiQL and graphql-js send, whole, and the lists whose items have no name of their own
 * in the schema: enum values, input fields and arguments, with and without the deprecated ones. */
CN_TEST(u_api_engine_graphql_introspection_query)
{
    static const char query[] =
        "query IntrospectionQuery { __schema { description queryType { name kind } mutationType { name kind } "
        "subscriptionType { name kind } types { ...FullType } directives { name description isRepeatable locations "
        "args(includeDeprecated: true) { ...InputValue } } } } "
        "fragment FullType on __Type { kind name description specifiedByURL isOneOf fields(includeDeprecated: true) { "
        "name description args(includeDeprecated: true) { ...InputValue } type { ...TypeRef } isDeprecated "
        "deprecationReason } inputFields(includeDeprecated: true) { ...InputValue } interfaces { ...TypeRef } "
        "enumValues(includeDeprecated: true) { name description isDeprecated deprecationReason } "
        "possibleTypes { ...TypeRef } } "
        "fragment InputValue on __InputValue { name description type { ...TypeRef } defaultValue isDeprecated "
        "deprecationReason } "
        "fragment TypeRef on __Type { kind name ofType { kind name ofType { kind name ofType { kind name ofType { "
        "kind name ofType { kind name ofType { kind name ofType { kind name ofType { kind name ofType { kind name } "
        "} } } } } } } } }";
    static const struct {
        const char *text, *want;
    } cases[] = {
        {"{ __type(name: \"P\") { interfaces { name } possibleTypes { name } enumValues { name } } }",
         "{\"data\":{\"__type\":{\"interfaces\":[],\"possibleTypes\":null,\"enumValues\":null}}}"},
        {"{ __type(name: \"C\") { enumValues { name } } }",
         "{\"data\":{\"__type\":{\"enumValues\":[{\"name\":\"RED\"}]}}}"},
        {"{ __type(name: \"C\") { enumValues(includeDeprecated: true) { name deprecationReason } } }",
         "{\"data\":{\"__type\":{\"enumValues\":[{\"name\":\"RED\",\"deprecationReason\":null},"
         "{\"name\":\"OLD\",\"deprecationReason\":\"use RED\"}]}}}"},
        {"{ __type(name: \"P_Where\") { inputFields { name } } }",
         "{\"data\":{\"__type\":{\"inputFields\":[{\"name\":\"and\"},{\"name\":\"or\"},{\"name\":\"not\"},"
         "{\"name\":\"name\"},{\"name\":\"c\"},{\"name\":\"knows\"}]}}}"},
        {"{ __type(name: \"Query\") { fields { name args { name type { name kind } } } } }",
         "{\"data\":{\"__type\":{\"fields\":[{\"name\":\"p\",\"args\":[{\"name\":\"where\",\"type\":{\"name\":"
         "\"P_Where\",\"kind\":\"INPUT_OBJECT\"}},{\"name\":\"orderBy\",\"type\":{\"name\":null,\"kind\":\"LIST\"}},"
         "{\"name\":\"first\",\"type\":{\"name\":\"Int\",\"kind\":\"SCALAR\"}},{\"name\":\"after\",\"type\":{"
         "\"name\":\"String\",\"kind\":\"SCALAR\"}}]},{\"name\":\"pById\",\"args\":[{\"name\":\"id\",\"type\":{"
         "\"name\":null,\"kind\":\"NON_NULL\"}}]}]}}}"},
    };
    static char got[1 << 18];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "graphql_introspection");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(graphql_text(conn,
                          "enum C { RED OLD @deprecated(reason: \"use RED\") } type P @node(label: \"P\") { name: "
                          "String c: C knows: [P!]! @relationship(type: \"KNOWS\", direction: OUT) }",
                          got, sizeof got) == CN_OK);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        CN_CHECK(graphql_text(conn, cases[i].text, got, sizeof got) == CN_OK);
        CN_CHECK(strcmp(got, cases[i].want) == 0);
    }
    CN_CHECK(graphql_text(conn, query, got, sizeof got) == CN_OK);
    CN_CHECK(strncmp(got, "{\"data\":{\"__schema\":{\"description\":null,\"queryType\":{\"name\":\"Query\",", 63) == 0);
    CN_CHECK(strstr(got, "{\"kind\":\"INPUT_OBJECT\",\"name\":\"P_Where\",\"description\":null,\"specifiedByURL\":null,"
                         "\"isOneOf\":false,\"fields\":null,\"inputFields\":[{\"name\":\"and\",\"description\":null,"
                         "\"type\":{\"kind\":\"LIST\",\"name\":null,\"ofType\":{\"kind\":\"NON_NULL\",\"name\":null,"
                         "\"ofType\":{\"kind\":\"INPUT_OBJECT\",\"name\":\"P_Where\",\"ofType\":null}}},"
                         "\"defaultValue\":null,\"isDeprecated\":false,\"deprecationReason\":null}") != nullptr);
    CN_CHECK(strstr(got, "{\"name\":\"deprecated\",\"description\":null,\"isRepeatable\":false,\"locations\":["
                         "\"FIELD_DEFINITION\",\"ARGUMENT_DEFINITION\",\"INPUT_FIELD_DEFINITION\",\"ENUM_VALUE\"],"
                         "\"args\":[{\"name\":\"reason\",") != nullptr);
    // Fields that follow each other with the same type.
    CN_CHECK(strstr(got, "{\"name\":\"ne\",\"description\":null,\"type\":{\"kind\":\"SCALAR\",\"name\":\"Int\"") !=
             nullptr);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
