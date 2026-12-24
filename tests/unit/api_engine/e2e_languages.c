/* Cross-language round trips over one database: writes in openCypher, Gremlin, GraphQL and SPARQL are read back by the
 * other property-graph languages, and SPARQL's quads stay out of the property graph. */
#include "engine_test.h"

enum : uint32_t { TEXT_MAX = 1u << 12 };

static cn_error error;
static char got[TEXT_MAX];
static size_t got_len;

static void put(const char *bytes, size_t n)
{
    if (n > sizeof got - 1 - got_len) n = sizeof got - 1 - got_len;
    memcpy(got + got_len, bytes, n);
    got_len += n;
    got[got_len] = 0;
}

/* Runs text and keeps its rows in got: scalar cells joined by ',', rows ended by ';', null as '-'. */
static cn_status run_stmt(cn_stmt stmt)
{
    cn_result result;
    cn_batch batch;
    got_len = 0;
    got[0] = 0;
    cn_status status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        uint32_t n_cols = 0;
        cn_result_column_count(result, &n_cols);
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
            uint32_t rows = 0;
            cn_batch_rows(batch, &rows);
            for (uint32_t row = 0; row < rows; row++)
                for (uint32_t col = 0; col < n_cols; col++) {
                    cn_value value;
                    char buf[256];
                    uint32_t n = 0;
                    uint8_t done = 0;
                    if (cn_batch_value(batch, col, row, &value) == CN_OK && value.type == CN_TYPE_NULL)
                        put("-", 1);
                    else if (cn_value_text(&value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) == CN_OK && done)
                        put(buf, n);
                    else
                        put("?", 1);
                    put(col + 1 == n_cols ? ";" : ",", 1);
                }
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    return status;
}

static cn_status run(cn_conn conn, uint32_t lang, const char *text)
{
    cn_stmt stmt;
    cn_status status = cn_prepare(conn, lang, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    status = run_stmt(stmt);
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The statement succeeds with exactly these rows, in the order it gives them. */
static bool gives_in(cn_conn conn, uint32_t lang, const char *text, const char *rows)
{
    const cn_status status = run(conn, lang, text);
    if (status == CN_OK && strcmp(got, rows) == 0) return true;
    printf("  %.300s\n  status %u %s\n  rows %s\n  want %s\n", text, status, status ? cn_error_message(&error) : "",
           got, rows);
    return false;
}

static bool gives(cn_conn conn, const char *text, const char *rows)
{
    return gives_in(conn, CN_LANG_OPENCYPHER, text, rows);
}

/* The single integer of a one-cell openCypher statement, as its digits. */
static bool id_of(cn_conn conn, const char *text, char *out, size_t cap)
{
    const cn_status status = run(conn, CN_LANG_OPENCYPHER, text);
    const size_t n = strcspn(got, ";");
    if (status != CN_OK || n == 0 || n >= cap) {
        printf("  %s\n  status %u %s\n  rows %s\n", text, status, status ? cn_error_message(&error) : "", got);
        return false;
    }
    memcpy(out, got, n);
    out[n] = 0;
    return true;
}

static const char person_sdl[] = "type Person @node(label: \"Person\") { id: ID! @id name: String age: Int }";

/* Each language reads the writes of the other three, and SPARQL's quads are not nodes or relationships. */
CN_TEST(u_api_e2e_cross_language)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    char ann[32], paris[32], text[256];
    scratch_path(path, sizeof path, "e2e_languages");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);

    // openCypher writes two Persons and a KNOWS relationship, and Gremlin and GraphQL read them.
    CN_CHECK(gives(
        conn, "CREATE (:Person {name: 'Ann', age: 30})-[:KNOWS {since: 2020}]->(:Person {name: 'Bob', age: 25})", ""));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.V().hasLabel('Person').values('name').order()", "Ann;Bob;"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.E().hasLabel('KNOWS').values('since')", "2020;"));
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, person_sdl, ""));
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, "{ person(orderBy: {name: ASC}) { name } }",
                      "{\"data\":{\"person\":[{\"name\":\"Ann\"},{\"name\":\"Bob\"}]}};"));

    // Gremlin writes a City and a LIVES_IN edge from Ann to it, and openCypher reads the pair.
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.addV('City').property('name', 'Paris').values('name')", "Paris;"));
    CN_CHECK(id_of(conn, "MATCH (p:Person {name: 'Ann'}) RETURN id(p)", ann, sizeof ann));
    CN_CHECK(id_of(conn, "MATCH (c:City) RETURN id(c)", paris, sizeof paris));
    snprintf(text, sizeof text, "g.V(%s).addE('LIVES_IN').to(V(%s)).property('since', 2021).values('since')", ann,
             paris);
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, text, "2021;"));
    CN_CHECK(gives(conn, "MATCH (p:Person)-[r]->(c:City) RETURN p.name, type(r), c.name", "Ann,LIVES_IN,Paris;"));

    // GraphQL creates Eve, and openCypher and Gremlin both count three Persons.
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, "mutation { createPerson(input: {name: \"Eve\", age: 40}) { name } }",
                      "{\"data\":{\"createPerson\":[{\"name\":\"Eve\"}]}};"));
    CN_CHECK(gives(conn, "MATCH (n:Person) RETURN count(n)", "3;"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.V().hasLabel('Person').count()", "3;"));

    // SPARQL writes quads that the property graph does not read, so its counts stay at 4 nodes and 2 relationships.
    CN_CHECK(gives(conn, "MATCH (n) RETURN count(n)", "4;"));
    CN_CHECK(gives(conn, "MATCH (a)-[r]->(b) RETURN count(r)", "2;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> INSERT DATA { e:ann e:likes e:paris . e:bob e:likes e:paris . "
                      "e:ann e:name 'Ann' }",
                      ""));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> SELECT (COUNT(*) AS ?n) WHERE { ?s e:likes e:paris }", "2;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL, "PREFIX e: <http://e/> SELECT (COUNT(*) AS ?n) WHERE { ?s e:name 'Ann' }",
                      "1;"));
    CN_CHECK(gives(conn, "MATCH (n) RETURN count(n)", "4;"));
    CN_CHECK(gives(conn, "MATCH (a)-[r]->(b) RETURN count(r)", "2;"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.V().count()", "4;"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.E().count()", "2;"));

    // openCypher deletes Bob with his KNOWS relationship, and Gremlin and GraphQL no longer see him.
    CN_CHECK(gives(conn, "MATCH (p:Person {name: 'Bob'}) DETACH DELETE p", ""));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.V().hasLabel('Person').values('name').order()", "Ann;Eve;"));
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, "{ person(orderBy: {name: ASC}) { name } }",
                      "{\"data\":{\"person\":[{\"name\":\"Ann\"},{\"name\":\"Eve\"}]}};"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.E().hasLabel('KNOWS').count()", "0;"));

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

static cn_status name_operation(cn_stmt stmt, const char *name)
{
    return cn_stmt_set_text(stmt, CN_STMT_GRAPHQL_OPERATION, name, strlen(name), &error);
}

/* One statement over a document of several operations runs the one named last. Its parameters are the variables of all
 * of them, so a value bound once serves each; the two queries define theirs in a different order. */
CN_TEST(u_api_graphql_operation)
{
    static const char document[] =
        "query ByName($name: String) { person(where: {name: {eq: $name}}) { name } }\n"
        "query ByAge($age: Int, $name: String) { person(where: {age: {eq: $age}, name: {eq: $name}}) { age } }\n"
        "mutation Add { createPerson(input: {name: \"Eve\", age: 40}) { name } }";
    char path[CN_TEST_PATH], name[16];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt, other;
    uint32_t count = 0, n = 0;
    uint64_t len = 0;
    scratch_path(path, sizeof path, "graphql_operation");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(gives(conn, "CREATE (:Person {name: 'Ann', age: 30}), (:Person {name: 'Bob', age: 30})", ""));
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, person_sdl, ""));

    CN_CHECK(cn_prepare(conn, CN_LANG_GRAPHQL, document, sizeof document - 1, 0, &stmt, &error) == CN_OK);
    CN_CHECK(cn_stmt_param_count(stmt, &count) == CN_OK && count == 2);
    CN_CHECK(cn_stmt_param_name(stmt, 0, 0, name, sizeof name, &n, &len) == CN_OK && len == 4 &&
             !memcmp(name, "name", 4));
    CN_CHECK(cn_stmt_param_name(stmt, 1, 0, name, sizeof name, &n, &len) == CN_OK && len == 3 &&
             !memcmp(name, "age", 3));
    CN_CHECK(run_stmt(stmt) == CN_ERR_SEMANTIC && strstr(cn_error_message(&error), "name the one to run") != nullptr);

    CN_CHECK(cn_bind_text(stmt, "name", 4, CN_TYPE_STRING, "Ann", 3, &error) == CN_OK);
    CN_CHECK(cn_bind_text(stmt, "age", 3, CN_TYPE_INT64, "30", 2, &error) == CN_OK);
    CN_CHECK(name_operation(stmt, "ByName") == CN_OK && run_stmt(stmt) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"person\":[{\"name\":\"Ann\"}]}};") == 0);
    CN_CHECK(name_operation(stmt, "ByAge") == CN_OK && run_stmt(stmt) == CN_OK);
    CN_CHECK(strcmp(got, "{\"data\":{\"person\":[{\"age\":30}]}};") == 0);
    CN_CHECK(name_operation(stmt, "Add") == CN_OK && run_stmt(stmt) == CN_OK);
    CN_CHECK(gives(conn, "MATCH (n:Person) RETURN count(n)", "3;"));
    CN_CHECK(name_operation(stmt, "ByNam") == CN_OK && run_stmt(stmt) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(cn_error_message(&error), "unknown operation name") != nullptr);
    CN_CHECK(name_operation(stmt, "") == CN_OK && run_stmt(stmt) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(cn_error_message(&error), "name the one to run") != nullptr);

    CN_CHECK(cn_stmt_set_text(stmt, 2, "Add", 3, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_text(stmt, CN_STMT_GRAPHQL_OPERATION, nullptr, 3, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN 1", 8, 0, &other, &error) == CN_OK);
    CN_CHECK(name_operation(other, "Add") == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_close(other) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(name_operation(stmt, "Add") == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* BNODE(string) is one node per distinct string in a solution, also across expressions and inside the FILTER of an
 * OPTIONAL. Each solution has nodes of its own, and a string that is not a simple literal gives none. */
CN_TEST(u_api_e2e_sparql_bnode_strings)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "e2e_bnode");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(gives_in(
        conn, CN_LANG_SPARQL,
        "PREFIX e: <http://e/> INSERT DATA { e:a e:str 'x' . e:b e:str 'x' . e:c e:str 'y' . e:d e:str 1 }", ""));
    CN_CHECK(gives_in(
        conn, CN_LANG_SPARQL,
        "PREFIX e: <http://e/> SELECT (COUNT(DISTINCT ?b) AS ?n) WHERE { ?s e:str ?v BIND(BNODE(?v) AS ?b) }", "3;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> SELECT ?v ?w WHERE { ?s e:str ?v . ?t e:str ?w FILTER(?s != ?t) "
                      "BIND(BNODE(?v) AS ?b1) BIND(BNODE(?w) AS ?b2) FILTER(sameTerm(?b1, ?b2)) }",
                      "x,x;x,x;"));
    CN_CHECK(gives_in(
        conn, CN_LANG_SPARQL,
        "PREFIX e: <http://e/> SELECT (sameTerm(BNODE(?v), BNODE('x')) AS ?same) (isBlank(BNODE(?v)) AS ?blank) "
        "WHERE { e:a e:str ?v }",
        "true,true;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> SELECT ?v ?w WHERE { ?s e:str ?v OPTIONAL { ?t e:str ?w "
                      "FILTER(?t != ?s && sameTerm(BNODE(?w), BNODE(?v))) } } ORDER BY ?s",
                      "x,x;x,x;y,null;1,null;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

static char response[1u << 18];

/* The response text of one GraphQL request, through its large value when it has one. */
static bool graphql_response(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    uint64_t len = 0;
    bool ok = false;
    response[0] = 0;
    if (cn_prepare(conn, CN_LANG_GRAPHQL, text, strlen(text), 0, &stmt, &error) != CN_OK) {
        printf("  prepare: %s\n", cn_error_message(&error));
        return false;
    }
    if (cn_execute(stmt, &result, &error) == CN_OK && cn_result_next(result, &batch, &error) == CN_OK) {
        if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_STRING) {
            ok = value.u.bytes.len < sizeof response;
            if (ok && (value.flags & CN_VALUE_LARGE) != 0) {
                cn_lob lob;
                ok = cn_lob_open(batch, 0, 0, &lob, &error) == CN_OK;
                for (uint32_t n = 1; ok && len < value.u.bytes.len && n > 0; len += n)
                    ok = cn_lob_read(lob, len, response + len, (uint32_t)(sizeof response - 1 - len), &n, &error) ==
                         CN_OK;
                ok = ok && cn_lob_close(lob) == CN_OK && len == value.u.bytes.len;
            } else if (ok) {
                memcpy(response, value.u.bytes.ptr, value.u.bytes.len);
                len = value.u.bytes.len;
            }
            response[len] = 0;
        }
        cn_batch_release(batch);
    }
    if (!ok) printf("  %.200s\n  %s\n", text, cn_error_message(&error));
    (void)cn_result_close(result);
    (void)cn_stmt_close(stmt);
    return ok;
}

/* The ages of a response, in order, as text; *cursor the last item's cursor when one is asked for. */
static void ages_of(char *ages, size_t cap, char *cursor, size_t cursor_cap)
{
    size_t used = strlen(ages);
    for (const char *at = strstr(response, "\"age\":"); at != nullptr; at = strstr(at + 1, "\"age\":"))
        used += (size_t)snprintf(ages + used, cap - used, "%ld;", strtol(at + 6, nullptr, 10));
    const char *last = strrchr(response, '{');
    const char *from = last == nullptr ? nullptr : strstr(last, "\"_cursor\":\"");
    if (cursor == nullptr || from == nullptr) return;
    from += 11;
    size_t n = strcspn(from, "\"");
    if (n >= cursor_cap) n = 0;
    memcpy(cursor, from, n);
    cursor[n] = 0;
}

/* Paging by after through names of 40,000 and 40,001 bytes that share all but their last byte or their length, in both
 * directions: the pages give the order of one sorted request, equal names in ascending element id order. */
CN_TEST(u_api_e2e_graphql_long_cursor)
{
    static char text[1u << 17], cursor[1u << 16];
    char path[CN_TEST_PATH], whole[64], paged[64];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "e2e_long_cursor");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, person_sdl, ""));
    const struct {
        uint32_t len;
        char last;
    } names[] = {{1, 'a'}, {40000, 'z'}, {40001, 'z'}, {40000, 'y'}, {40000, 'z'}, {1, 'm'}};
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const size_t used = (size_t)snprintf(text, sizeof text, "CREATE (:Person {age: %u, name: '", i + 1);
        memset(text + used, 'z', names[i].len - 1);
        snprintf(text + used + names[i].len - 1, sizeof text - used - names[i].len + 1, "%c'})", names[i].last);
        CN_CHECK(exec_text(conn, text) == CN_OK);
    }
    const char *const orders[] = {"ASC", "DESC"};
    for (uint32_t o = 0; o < 2; o++) {
        whole[0] = paged[0] = 0;
        snprintf(text, sizeof text, "{ person(orderBy: {name: %s}) { age } }", orders[o]);
        CN_CHECK(graphql_response(conn, text));
        ages_of(whole, sizeof whole, nullptr, 0);
        snprintf(text, sizeof text, "{ person(orderBy: {name: %s}, first: 1) { age _cursor } }", orders[o]);
        for (uint32_t page = 0; page < 8 && graphql_response(conn, text) && strstr(response, "\"age\"") != nullptr;
             page++) {
            ages_of(paged, sizeof paged, cursor, sizeof cursor);
            snprintf(text, sizeof text, "{ person(orderBy: {name: %s}, first: 1, after: \"%s\") { age _cursor } }",
                     orders[o], cursor);
        }
        CN_CHECK(strcmp(whole, o == 0 ? "1;6;4;2;5;3;" : "3;2;5;4;6;1;") == 0);
        CN_CHECK(strcmp(paged, whole) == 0);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
