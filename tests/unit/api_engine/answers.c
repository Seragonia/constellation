/* Statements over small graphs whose rows are checked against rows computed by hand: label tests on every node of a
 * pattern, whichever node the plan starts from. */
#include "engine_test.h"

enum : uint32_t { TEXT_MAX = 1u << 12 };

static char got[TEXT_MAX];
static size_t got_len;

static void put(const char *bytes, size_t n)
{
    if (n > sizeof got - 1 - got_len) n = sizeof got - 1 - got_len;
    memcpy(got + got_len, bytes, n);
    got_len += n;
    got[got_len] = 0;
}

/* Runs text in lang and stores its rows in got: cells joined by ',', rows ended by ';', null and unbound as '-'. */
static cn_status run(cn_conn conn, uint32_t lang, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error error;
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
                    bool read = cn_batch_value(batch, col, row, &value) == CN_OK;
                    if (read && (value.type == CN_TYPE_NULL || value.type == CN_TYPE_UNBOUND))
                        put("-", 1);
                    else if (read && cn_value_text(&value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) == CN_OK &&
                             done)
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
    if (status != CN_OK) printf("  %s: %s\n", text, cn_error_message(&error));
    return status;
}

/* The rows of text, in order, are want. */
static bool rows_are(cn_conn conn, uint32_t lang, const char *text, const char *want)
{
    if (run(conn, lang, text) != CN_OK) return false;
    if (strcmp(got, want) == 0) return true;
    printf("  %s\n  rows %s\n  want %s\n", text, got, want);
    return false;
}

static bool open_memory(cn_db *db, cn_conn *conn)
{
    cn_open_options options = {.struct_size = sizeof options, .memory_limit = 256ull << 20};
    if (cn_open(":memory:", 8, &options, db, nullptr) != CN_OK) return false;
    if (cn_connect(*db, conn, nullptr) == CN_OK) return true;
    cn_close(*db);
    return false;
}

/* Three A nodes and one B to B relationship: the plan starts from the rarer label B and reaches a by expansion, where
 * the label A must still be tested. */
CN_TEST(u_api_answers_far_label)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(exec_text(conn, "CREATE (:A {id: 1}), (:A {id: 2}), (:A {id: 3}), (:B {id: 4})-[:R]->(:B {id: 5})") ==
             CN_OK);
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (a:A)-[r]->(b:B) RETURN count(*)", "0;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (b:B)<-[r]-(a:A) RETURN count(*)", "0;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (a:A)-[r]->(b:B) RETURN a.id, b.id", ""));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (a:B)-[r]->(b:B) RETURN a.id, b.id", "4,5;"));
    CN_CHECK(rows_are(conn, CN_LANG_GQL, "MATCH (a:A)-[r]->(b:B) RETURN count(*) AS c", "0;"));
    CN_CHECK(exec_text(conn, "MATCH (b:B {id: 4}) CREATE (:A {id: 6})-[:R]->(b)") == CN_OK);
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (a:A)-[r]->(b:B) RETURN a.id, b.id", "6,4;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* SPARQL arithmetic on a term that is no number is an error value, not a statement error: FILTER drops the row and
 * BIND leaves the variable unbound. */
CN_TEST(u_api_answers_sparql_arith_error)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL,
                      "SELECT ?x ?y WHERE { VALUES ?x { <http://x> 3 \"s\" } BIND((?x * 2) AS ?y) }",
                      "http://x,-;3,6;s,-;"));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL, "SELECT ?x WHERE { VALUES ?x { <http://x> 3 \"s\" } FILTER((?x + 1) > 0) }",
                      "3;"));
    CN_CHECK(
        rows_are(conn, CN_LANG_SPARQL, "SELECT ?x WHERE { VALUES ?x { <http://x> 3 \"s\" } FILTER(-?x < 0) }", "3;"));
    // An unbound operand is an error value too, which a comparison takes as one.
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL, "SELECT ?y ?z WHERE { BIND(?u + 1 AS ?y) BIND(?y > 0 AS ?z) }", "-,-;"));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL, "SELECT ?x WHERE { VALUES ?x { UNDEF 2 } FILTER((?x + 1) > 0) }", "2;"));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL, "SELECT ?z WHERE { BIND(-?u < 0 AS ?z) }", "-;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* A BIND variable that an OPTIONAL also names keeps its value on a row the OPTIONAL does not match. */
CN_TEST(u_api_answers_sparql_optional_bind)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL,
                      "INSERT DATA { <http://a> <http://p> <http://c> . <http://q> <http://r> 1 }", ""));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL,
                      "SELECT ?x ?v ?z WHERE { VALUES ?x { <http://a> <http://b> } BIND(?x AS ?v) "
                      "OPTIONAL { ?v <http://p> ?z } } ORDER BY ?x",
                      "http://a,http://a,http://c;http://b,http://b,-;"));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL,
                      "SELECT ?x ?v ?z WHERE { ?x <http://r> ?o . BIND(?o + 1 AS ?v) OPTIONAL { ?z <http://p> ?v } }",
                      "http://q,2,-;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* A shared variable joins equal terms (18.3 of the specification), in every form of join: 2, 2.0, "2" and "2"@en are
 * four terms. FILTER compares 2 and 2.0 as equal values, as a property graph does. */
CN_TEST(u_api_answers_sparql_join_terms)
{
    static const char four[] = "e:1,e:5;e:2,e:6;e:3,e:7;e:4,e:8;", values[] = "e:1,i;e:2,d;e:3,s;e:4,t;";
    static const char equal[] = "e:1,e:5;e:1,e:6;e:2,e:5;e:2,e:6;e:3,e:7;e:4,e:8;";
    static const char *const cases[][2] = {
        {"SELECT ?a ?b { ?a <e:p> ?x . ?b <e:q> ?x } ORDER BY ?a ?b", four},
        {"SELECT ?a ?b { ?a <e:p>/^<e:q> ?b } ORDER BY ?a ?b", four},
        {"SELECT ?a ?b { { ?a <e:p> ?x } { SELECT ?b ?x { ?b <e:q> ?x } LIMIT 9 } } ORDER BY ?a ?b", four},
        {"SELECT ?a ?b { ?a <e:p> ?y BIND(?y AS ?x) { ?b <e:q> ?z BIND(?z AS ?x) } } ORDER BY ?a ?b", four},
        {"SELECT ?a ?n { ?a <e:p> ?x VALUES (?n ?x) { ('i' 2) ('d' 2.0) ('s' '2') ('t' '2'@en) } } ORDER BY ?a ?n",
         values},
        {"SELECT ?a ?n { ?a <e:p> ?x } ORDER BY ?a ?n VALUES (?n ?x) { ('i' 2) ('d' 2.0) ('s' '2') ('t' '2'@EN) }",
         values},
        {"SELECT ?m ?n { VALUES (?m ?x) { (1 2) (2 2.0) (3 2) (4 2.0) (5 UNDEF) } "
         "VALUES (?n ?x) { (1 2) (2 2.0) (3 2) } } ORDER BY ?m ?n",
         "1,1;1,3;2,2;3,1;3,3;4,2;5,1;5,2;5,3;"},
        {"SELECT ?a ?b { ?a <e:p> ?x OPTIONAL { ?b <e:q> ?x } } ORDER BY ?a ?b", four},
        {"SELECT ?a ?n { ?a <e:p> ?x OPTIONAL { VALUES (?n ?x) { ('i' 2) ('s' '2') } } } ORDER BY ?a ?n",
         "e:1,i;e:2,-;e:3,s;e:4,-;"},
        {"SELECT ?a ?n { ?a <e:p> ?x OPTIONAL { VALUES (?n ?x) { ('d' 2.0) ('t' '2'@en) } FILTER(?a != <e:4>) } } "
         "ORDER BY ?a ?n",
         "e:1,-;e:2,d;e:3,-;e:4,-;"},
        {"SELECT ?a { ?a <e:p> ?x MINUS { VALUES ?x { 2 '2' } } } ORDER BY ?a", "e:2;e:4;"},
        {"SELECT ?a { ?a <e:p> ?x FILTER EXISTS { VALUES ?x { 2 '2' } } } ORDER BY ?a", "e:1;e:3;"},
        {"SELECT ?a { ?a <e:p> ?x FILTER NOT EXISTS { VALUES ?x { 2 '2' } } } ORDER BY ?a", "e:2;e:4;"},
        {"SELECT ?a { ?a <e:p> ?x FILTER EXISTS { ?b <e:q> ?x FILTER(?b IN (<e:6>, <e:8>)) } } ORDER BY ?a",
         "e:2;e:4;"},
        {"SELECT ?g ?n { GRAPH ?g { ?s <e:p> ?x VALUES (?n ?x) { ('i' 2) ('d' 2.0) } } } ORDER BY ?g ?n",
         "e:g,i;e:h,d;"},
        {"SELECT ?a ?s { ?a <e:in> ?g GRAPH ?g { ?s <e:p> ?x } }", "e:n1,e:g1;"},
        {"SELECT (COUNT(*) AS ?n) { VALUES ?x { 2 2.0 2 '2' '2'@en 2.0 2 '2'@EN } } GROUP BY ?x ORDER BY ?n",
         "1;2;2;3;"},
        {"SELECT (COUNT(*) AS ?n) { SELECT DISTINCT ?x { VALUES ?x { 2 2.0 2 '2' '2'@en 2.0 } } }", "4;"},
        {"SELECT ?a ?b { ?a <e:p> ?x . ?b <e:q> ?y FILTER(?x = ?y) } ORDER BY ?a ?b", equal},
        {"SELECT ?a ?b { { ?a <e:p> ?x } { SELECT ?b ?y { ?b <e:q> ?y } LIMIT 9 } FILTER(?x = ?y) } ORDER BY ?a ?b",
         equal},
        {"SELECT ?a { ?a <e:p> ?x FILTER EXISTS { ?b <e:q> ?y FILTER(?x = ?y && ?b = <e:5>) } } ORDER BY ?a",
         "e:1;e:2;"},
    };
    cn_db db;
    cn_conn conn;
    bool all = true;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL,
                      "INSERT DATA { <e:1> <e:p> 2 . <e:2> <e:p> 2.0 . <e:3> <e:p> '2' . <e:4> <e:p> '2'@en . "
                      "<e:5> <e:q> 2 . <e:6> <e:q> 2.0 . <e:7> <e:q> '2' . <e:8> <e:q> '2'@en . <e:n1> <e:in> <e:g> . "
                      "<e:n2> <e:in> 'e:g' . GRAPH <e:g> { <e:g1> <e:p> 2 } GRAPH <e:h> { <e:h1> <e:p> 2.0 } }",
                      ""));
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        all = rows_are(conn, CN_LANG_SPARQL, cases[i][0], cases[i][1]) && all;
    CN_CHECK(all);
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "UNWIND [2, 2.0, '2'] AS v CREATE (:A {v: v}), (:B {v: v})", ""));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (a:A), (b:B) WHERE a.v = b.v RETURN count(*)", "5;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* 400 letters. */
#define TENS "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
#define LONG "\"" TENS TENS TENS TENS "\""

/* A computed literal too large for its row is written by every triple of a template that names it. */
CN_TEST(u_api_answers_sparql_large_term)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(rows_are(conn, CN_LANG_SPARQL,
                      "INSERT { ?s <http://p> ?u . ?s <http://q> ?u . ?s <http://r> ?u } WHERE { "
                      "SELECT ?s (CONCAT(" LONG ", " LONG ", " LONG ", STR(?s)) AS ?u) "
                      "{ VALUES ?s { <http://a> <http://b> } } ORDER BY ?s }",
                      ""));
    CN_CHECK(rows_are(
        conn, CN_LANG_SPARQL, "SELECT ?s ?p (STRLEN(?o) AS ?n) (SUBSTR(?o, 1201) AS ?end) { ?s ?p ?o } ORDER BY ?s ?p",
        "http://a,http://p,1208,http://a;http://a,http://q,1208,http://a;http://a,http://r,1208,http://a;"
        "http://b,http://p,1208,http://b;http://b,http://q,1208,http://b;http://b,http://r,1208,http://b;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* A MATCH after a write sees the relationship type and the label the write has just created in the same statement. */
CN_TEST(u_api_answers_created_names)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER,
                      "CREATE (:A)-[:R]->(:B) WITH 1 AS one MATCH (x)-[:R]->(y) RETURN count(*)", "1;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER,
                      "MATCH (a:A) CREATE (a)-[:S]->(:C) WITH a MATCH (x)-[:S]->(y) WHERE y:C RETURN count(*)", "1;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER,
                      "MATCH (a:A) CREATE (a)-[:T]->(:D) WITH a MATCH ()-[r:T]->(:D) RETURN count(*)", "1;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* The property map of a variable length relationship holds for each of its hops, whatever its lower bound. */
CN_TEST(u_api_answers_varlen_props)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(exec_text(conn, "CREATE (:N {i: 1})-[:T {k: 1}]->(:N {i: 2})-[:T {k: 2}]->(:N {i: 3})-[:T {k: 1}]->"
                             "(:N {i: 4})-[:T {k: 1}]->(:N {i: 5})") == CN_OK);
    static const char *const cases[][2] = {
        {"*", "1,2;3,4;3,5;4,5;"},
        {"*1..", "1,2;3,4;3,5;4,5;"},
        {"*2..3", "3,5;"},
        {"*0..", "1,1;1,2;2,2;3,3;3,4;3,5;4,4;4,5;5,5;"},
        {"*0..1", "1,1;1,2;2,2;3,3;3,4;4,4;4,5;5,5;"},
        {"*0", "1,1;2,2;3,3;4,4;5,5;"},
        {"*2..1", ""},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char text[160];
        snprintf(text, sizeof text, "MATCH (a)-[:T%s {k: 1}]->(b) RETURN a.i, b.i ORDER BY a.i, b.i", cases[i][0]);
        CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, text, cases[i][1]));
    }
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* A condition that fails on some value is evaluated only on rows that the pattern matches and that the conditions
 * written before it keep. */
CN_TEST(u_api_answers_guarded_error)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    // Neither the first node nor the last, both with x = 0, has a relationship.
    CN_CHECK(exec_text(conn, "CREATE (:K {i: 0, x: 0, s: 'zero', f: 'no', l: 7}), "
                             "(:K:L {i: 1, x: 1, s: '1', f: false, l: [1]})-[:R]->"
                             "(:K:L {i: 2, x: 2, s: '2', f: false, l: [2, 7]})-[:R]->"
                             "(:K {i: 3, x: 0, s: 'none', f: true, l: []}), (:Z {x: 0})") == CN_OK);
    static const char *const cases[][2] = {
        {"MATCH (a:Z)-->(b) WHERE 1 / a.x > 0 RETURN count(*)", "0;"},
        {"MATCH (a:Z) WHERE a.i = 1 AND 1 / a.x > 0 RETURN count(*)", "0;"},
        {"MATCH (a:Z)-->(b)-->(c) WHERE 1 / a.x > 0 RETURN count(*)", "0;"},
        {"MATCH (a:Z)-[*1..3]->(b) WHERE 1 / a.x > 0 RETURN count(*)", "0;"},
        {"MATCH (a:Z), (b:K {i: 99}) WHERE 1 / a.x > 0 RETURN count(*)", "0;"},
        {"MATCH (a:Z), (b:K {i: 1}) MATCH (a)-->(b) WHERE 1 / a.x > 0 RETURN count(*)", "0;"},
        {"MATCH (a:K {i: 3})<-[r]-(b)-[q]->(c) WHERE 1 / a.x > 0 RETURN count(*)", "0;"},
        {"MATCH (a:Z) OPTIONAL MATCH (a)-->(b) WHERE 1 / a.x > 0 RETURN a.x, b.i", "0,-;"},
        {"MATCH (a:Z) WHERE EXISTS { MATCH (a)-->(b) WHERE 1 / a.x > 0 } RETURN count(*)", "0;"},
        {"MATCH (a:Z)-->(b) WHERE 1 / a.x > 0 RETURN b.i ORDER BY b.i LIMIT 1", ""},
        {"MATCH (a)-->(b) WHERE 10 / a.x > 4 RETURN a.i ORDER BY a.i", "1;2;"},
        {"MATCH (a)-->(b)-->(c) WHERE 10 / a.x > 4 AND 10 / b.x > 4 RETURN c.i", "3;"},
        {"MATCH (a)-->(b) WHERE b.x <> 0 AND 10 / b.x > 4 AND b.i > 0 RETURN b.i", "2;"},
        {"MATCH (a)-->(b) WHERE abs(b.x) > 0 MATCH (b)-->(c) WHERE 10 / b.x > 4 RETURN c.i", "3;"},
        {"MATCH (b) WHERE toInteger(b.s) IS NOT NULL MATCH (a)-->(b) WHERE 10 / toInteger(b.s) > 4 RETURN b.i", "2;"},
        {"MATCH (n:L) WHERE id(n) IN [0, 1, 2, 3, 4] AND 10 / n.x > 4 RETURN n.i ORDER BY n.i", "1;2;"},
        {"MATCH (n) WHERE n.i = 0 AND n.x <> 0 AND 10 / n.x > 4 RETURN n.i", ""},
        {"MATCH (a:K {i: 2}) OPTIONAL MATCH (a)-->(b) WHERE b.x <> 0 AND b.i = 3 AND 10 / b.x > 4 RETURN b.i", "-;"},
        {"MATCH (a)-[r]->(b) WHERE a.s CONTAINS '1' AND type(r) = 'R' RETURN a.i", "1;"},
        {"MATCH (a)-->(b) WHERE NOT b.f RETURN b.i", "2;"},
        {"MATCH (a)-->(b) WHERE b.f RETURN b.i", "3;"},
        {"MATCH (a)-->(b) WHERE 7 IN b.l RETURN b.i", "2;"},
        {"MATCH (b) WHERE b.i > 0 AND (b.f OR b.x = 1) RETURN b.i ORDER BY b.i", "1;3;"},
        {"MATCH (a:K), (b:L) WHERE a.i = b.i AND 10 / a.x = b.x + 9 RETURN a.i", "1;"},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, cases[i][0], cases[i][1]));
    // It still fails on a row that reaches it.
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, "MATCH (a)-->(b) WHERE 10 / b.x > 4 RETURN b.i") == CN_ERR_ARGUMENT);
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, "MATCH (a)-->(b)-->(c) WHERE 10 / c.x > 4 RETURN c.i") == CN_ERR_ARGUMENT);
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* Leaves whose zone maps rule out the first condition give null for the property: the condition after it, which would
 * fail on their rows, does not run. */
CN_TEST(u_api_answers_guarded_zone)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(exec_text(conn, "UNWIND range(1, 20000) AS i "
                             "CREATE (:P {i: i, x: CASE WHEN i <= 10000 THEN 1 ELSE 10 END, "
                             "y: CASE WHEN i <= 10000 THEN 0 ELSE 2 END})") == CN_OK);
    CN_CHECK(
        rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (n:P) WHERE n.x > 5 AND 10 / n.y > 1 RETURN count(*)", "10000;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER,
                      "MATCH (n:P) WHERE n.x > 5 AND 10 / n.y > 1 AND n.i <= 10002 RETURN n.i ORDER BY n.i",
                      "10001;10002;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* Keys of an id list that name one node give it once. */
CN_TEST(u_api_answers_id_list)
{
    cn_db db;
    cn_conn conn;
    char text[256], id[32] = "", element[64] = "";
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(exec_text(conn, "CREATE (:P {i: 1}), (:P {i: 2})") == CN_OK);
    CN_CHECK(run(conn, CN_LANG_OPENCYPHER, "MATCH (n:P {i: 2}) RETURN id(n), elementId(n)") == CN_OK);
    CN_CHECK(sscanf(got, "%31[^,],%63[^;];", id, element) == 2);
    (void)snprintf(text, sizeof text, "MATCH (n) WHERE id(n) IN [%s, '%s', %s.0, null, %s] RETURN n.i", id, element, id,
                   id);
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, text, "2;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* A write in a FOREACH body or a subquery runs once for each row read before it, and for all of them. */
CN_TEST(u_api_answers_write_per_row)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(exec_text(conn, "UNWIND range(1, 5000) AS i CREATE (:N {i: i})") == CN_OK);
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER,
                      "MATCH (n:N) FOREACH (x IN CASE WHEN n.i > 0 THEN [1] ELSE [] END | CREATE (:N)) RETURN count(*)",
                      "5000;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (n:N) RETURN count(*), count(n.i)", "10000,5000;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER,
                      "MATCH (n:N) WHERE n.i > 0 FOREACH (x IN [1] | CREATE (:E)) RETURN 1 AS one LIMIT 1", "1;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (e:E) RETURN count(*)", "5000;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER,
                      "MATCH (n:N) WHERE n.i > 0 CALL (n) { CREATE (f:F) RETURN count(*) AS c } "
                      "WITH n, c WHERE n.i = 1 MATCH (f:F) RETURN count(*), c",
                      "5000,1;"));
    // The new vertices' i is at most 0, and still passes the test.
    CN_CHECK(rows_are(conn, CN_LANG_GREMLIN,
                      "g.V().has('i', gt(-5000)).addV('G').property('i', values('i').math('_ - 5000')).count()",
                      "5000;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* The map of a SET n = map is read once, before the first property it writes, new names and sets of them included. */
CN_TEST(u_api_answers_set_map)
{
    cn_db db;
    cn_conn conn;
    CN_CHECK(open_memory(&db, &conn));
    CN_CHECK(exec_text(conn, "CREATE (:S {a: 1, b: 2}), (:T {a: 1, b: 2}), (:U {a: 1, b: 2})") == CN_OK);
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (n:S) SET n = {c: n.a, d: n.b} RETURN n.a, n.b, n.c, n.d",
                      "-,-,1,2;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER,
                      "MATCH (n:T) SET n += {a: n.b, b: n.a, e: n.a + n.b} RETURN n.a, n.b, n.e", "2,1,3;"));
    CN_CHECK(rows_are(conn, CN_LANG_OPENCYPHER, "MATCH (n:U) SET n += {a: 5, f: n.a, g: n.a} RETURN n.a, n.f, n.g",
                      "5,1,1;"));
    cn_disconnect(conn);
    CN_CHECK(cn_close(db) == CN_OK);
}
