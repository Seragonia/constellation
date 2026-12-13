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
static cn_status run(cn_conn conn, uint32_t lang, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    got_len = 0;
    got[0] = 0;
    cn_status status = cn_prepare(conn, lang, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, &error);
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
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The statement succeeds with exactly these rows, in the order it gives them. */
static bool gives_in(cn_conn conn, uint32_t lang, const char *text, const char *rows)
{
    const cn_status status = run(conn, lang, text);
    if (status == CN_OK && strcmp(got, rows) == 0) return true;
    printf("  %.300s\n  status %u %s\n  rows %s\n  want %s\n", text, status, status ? cn_error_message(&error) : "", got,
           rows);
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

static const char person_sdl[] =
    "type Person @node(label: \"Person\") { id: ID! @id name: String age: Int }";

/* Each language reads the writes of the other three, and the quads of SPARQL are not nodes or relationships. */
CN_TEST(u_api_e2e_cross_language)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    char ann[32], paris[32], text[256];
    scratch_path(path, sizeof path, "e2e_languages");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);

    // openCypher writes two Persons and a KNOWS relationship; Gremlin and GraphQL read them.
    CN_CHECK(gives(conn,
                   "CREATE (:Person {name: 'Ann', age: 30})-[:KNOWS {since: 2020}]->(:Person {name: 'Bob', age: 25})",
                   ""));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.V().hasLabel('Person').values('name').order()", "Ann;Bob;"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.E().hasLabel('KNOWS').values('since')", "2020;"));
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, person_sdl, ""));
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, "{ person(orderBy: {name: ASC}) { name } }",
                      "{\"data\":{\"person\":[{\"name\":\"Ann\"},{\"name\":\"Bob\"}]}};"));

    // Gremlin writes a City and a LIVES_IN edge from Ann to it; openCypher reads the pair.
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.addV('City').property('name', 'Paris').values('name')", "Paris;"));
    CN_CHECK(id_of(conn, "MATCH (p:Person {name: 'Ann'}) RETURN id(p)", ann, sizeof ann));
    CN_CHECK(id_of(conn, "MATCH (c:City) RETURN id(c)", paris, sizeof paris));
    snprintf(text, sizeof text, "g.V(%s).addE('LIVES_IN').to(V(%s)).property('since', 2021).values('since')", ann, paris);
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, text, "2021;"));
    CN_CHECK(gives(conn, "MATCH (p:Person)-[r]->(c:City) RETURN p.name, type(r), c.name", "Ann,LIVES_IN,Paris;"));

    // GraphQL creates Eve; openCypher and Gremlin both count three Persons.
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, "mutation { createPerson(input: {name: \"Eve\", age: 40}) { name } }",
                      "{\"data\":{\"createPerson\":[{\"name\":\"Eve\"}]}};"));
    CN_CHECK(gives(conn, "MATCH (n:Person) RETURN count(n)", "3;"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.V().hasLabel('Person').count()", "3;"));

    // SPARQL writes quads that the property graph does not read: its counts stay at 4 nodes and 2 relationships.
    CN_CHECK(gives(conn, "MATCH (n) RETURN count(n)", "4;"));
    CN_CHECK(gives(conn, "MATCH (a)-[r]->(b) RETURN count(r)", "2;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> INSERT DATA { e:ann e:likes e:paris . e:bob e:likes e:paris . "
                      "e:ann e:name 'Ann' }",
                      ""));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL, "PREFIX e: <http://e/> SELECT (COUNT(*) AS ?n) WHERE { ?s e:likes e:paris }",
                      "2;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL, "PREFIX e: <http://e/> SELECT (COUNT(*) AS ?n) WHERE { ?s e:name 'Ann' }",
                      "1;"));
    CN_CHECK(gives(conn, "MATCH (n) RETURN count(n)", "4;"));
    CN_CHECK(gives(conn, "MATCH (a)-[r]->(b) RETURN count(r)", "2;"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.V().count()", "4;"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.E().count()", "2;"));

    // openCypher deletes Bob with his KNOWS relationship; Gremlin and GraphQL no longer see him.
    CN_CHECK(gives(conn, "MATCH (p:Person {name: 'Bob'}) DETACH DELETE p", ""));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.V().hasLabel('Person').values('name').order()", "Ann;Eve;"));
    CN_CHECK(gives_in(conn, CN_LANG_GRAPHQL, "{ person(orderBy: {name: ASC}) { name } }",
                      "{\"data\":{\"person\":[{\"name\":\"Ann\"},{\"name\":\"Eve\"}]}};"));
    CN_CHECK(gives_in(conn, CN_LANG_GREMLIN, "g.E().hasLabel('KNOWS').count()", "0;"));

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* BNODE(string) is one node per distinct string in a solution, also across expressions and inside an OPTIONAL's
 * FILTER; a solution has nodes of its own, and a string that is not a simple literal gives none. */
CN_TEST(u_api_e2e_sparql_bnode_strings)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "e2e_bnode");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> INSERT DATA { e:a e:str 'x' . e:b e:str 'x' . e:c e:str 'y' . e:d e:str 1 }",
                      ""));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> SELECT (COUNT(DISTINCT ?b) AS ?n) WHERE { ?s e:str ?v BIND(BNODE(?v) AS ?b) }",
                      "3;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> SELECT ?v ?w WHERE { ?s e:str ?v . ?t e:str ?w FILTER(?s != ?t) "
                      "BIND(BNODE(?v) AS ?b1) BIND(BNODE(?w) AS ?b2) FILTER(sameTerm(?b1, ?b2)) }",
                      "x,x;x,x;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> SELECT (sameTerm(BNODE(?v), BNODE('x')) AS ?same) (isBlank(BNODE(?v)) AS ?blank) "
                      "WHERE { e:a e:str ?v }",
                      "true,true;"));
    CN_CHECK(gives_in(conn, CN_LANG_SPARQL,
                      "PREFIX e: <http://e/> SELECT ?v ?w WHERE { ?s e:str ?v OPTIONAL { ?t e:str ?w "
                      "FILTER(?t != ?s && sameTerm(BNODE(?w), BNODE(?v))) } } ORDER BY ?s",
                      "x,x;x,x;y,null;1,null;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}
