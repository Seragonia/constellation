/* COPY of N-Triples and N-Quads from host sources, and SPARQL LOAD from files: the quads read back through SPARQL after
 * a reopen, typed literals that read as a SPARQL constant of them does, blank node labels scoped to their source, and
 * the refusals. */
#include "engine_test.h"

#ifdef _WIN32
#include <windows.h>
#endif

struct rdf_source {
    const char *text;
    uint32_t len, pos;
};

static cn_status rdf_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct rdf_source *src = ctx;
    // Seven bytes per call, so terms and lines cross the reads.
    uint32_t take = src->len - src->pos < 7 ? src->len - src->pos : 7;
    if (take > cap) take = cap;
    memcpy(dst, src->text + src->pos, take);
    src->pos += take;
    *n = take;
    return CN_OK;
}

/* Runs a COPY with one host source bound to $data. Returns its status, and the columns of the result row when it
 * ran. */
static cn_status copy_run(cn_conn conn, const char *text, const char *data, int64_t cells[7])
{
    struct rdf_source source = {.text = data, .len = (uint32_t)strlen(data)};
    cn_source bound = {.struct_size = sizeof bound, .read = rdf_read, .ctx = &source};
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_bind_source(stmt, "data", 4, &bound);
    if (status == CN_OK) status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, nullptr);
        for (uint32_t i = 0; status == CN_OK && i < 7; i++) {
            cn_value value;
            status = cn_batch_value(batch, i, 0, &value);
            if (status == CN_OK) cells[i] = value.u.i64;
        }
        if (status == CN_OK) cn_batch_release(batch);
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

/* The number of rows of a SPARQL query, or -1 when it fails. */
static int64_t sparql_rows(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    int64_t rows = -1;
    if (cn_prepare(conn, CN_LANG_SPARQL, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return -1;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        cn_status status = CN_OK;
        rows = 0;
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
            uint32_t n = 0;
            if (cn_batch_rows(batch, &n) == CN_OK) rows += n;
            cn_batch_release(batch);
        }
        if (status != CN_EOF) rows = -1;
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return rows;
}

CN_TEST(u_api_copy_rdf)
{
    static const char triples[] =
        "# people\n"
        "<http://ex/alice> <http://ex/name> \"Alice\" .\n"
        "<http://ex/alice> <http://ex/age> \"42\"^^<http://www.w3.org/2001/XMLSchema#integer> .\n"
        "<http://ex/alice> <http://ex/knows> _:b1 .\n"
        "_:b1 <http://ex/name> \"Bob\"@EN .\n"
        "\n"
        "<http://ex/alice> <http://ex/name> \"Alice\" .\n"
        "_:b1 <http://ex/height> \"1.80\"^^<http://www.w3.org/2001/XMLSchema#decimal> .\n";
    static const char quads[] =
        "<http://ex/alice> <http://ex/name> \"Alice\" .\n"
        "<http://ex/carol> <http://ex/name> \"Carol\" <http://ex/g1> .\n"
        "_:b1 <http://ex/name> \"Dan\" <http://ex/g1> .\n"
        "<http://ex/carol> <http://ex/score> \"7\"^^<http://www.w3.org/2001/XMLSchema#int> <http://ex/g1> .\n";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t cells[7] = {0};
    scratch_path(path, sizeof path, "copy_rdf");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'ntriples'}", triples, cells) == CN_OK);
    // rows read, quads loaded, duplicates dropped: the repeated triple is read and dropped.
    CN_CHECK(cells[0] == 6 && cells[3] == 5 && cells[4] == 0 && cells[5] == 1);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);

    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { ?s ?p ?o }") == 5);
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { ?s <http://ex/age> 42 }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { ?s <http://ex/height> \"1.80\"^^"
                               "<http://www.w3.org/2001/XMLSchema#decimal> }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?n WHERE { <http://ex/alice> <http://ex/knows> ?x . ?x <http://ex/name> ?n "
                               "FILTER(LANG(?n) = \"en\") }") == 1);

    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'nquads'}", quads, cells) == CN_OK);
    CN_CHECK(cells[0] == 4 && cells[3] == 3 && cells[5] == 1);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { GRAPH <http://ex/g1> { ?s ?p ?o } }") == 3);
    // "7"^^xsd:int keeps its datatype: another term than 7, one value with it.
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { GRAPH <http://ex/g1> { ?s <http://ex/score> 7 } }") == 0);
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { GRAPH <http://ex/g1> { ?s <http://ex/score> "
                               "\"7\"^^<http://www.w3.org/2001/XMLSchema#int> } }") == 1);
    CN_CHECK(
        sparql_rows(conn, "SELECT ?s WHERE { GRAPH <http://ex/g1> { ?s <http://ex/score> ?v FILTER (?v = 7) } }") == 1);
    // _:b1 of the second source is a different blank node from the first source's.
    CN_CHECK(sparql_rows(conn, "SELECT ?x WHERE { <http://ex/alice> <http://ex/knows> ?x . "
                               "GRAPH <http://ex/g1> { ?x <http://ex/name> \"Dan\" } }") == 0);

    // Three IRIs of 461 bytes that share their first 460. Their dictionary keys are cut, but each stays its own term.
    char cut[3 * 520], query[600];
    size_t used = 0;
    for (int k = 0; k < 3; k++)
        used +=
            (size_t)snprintf(cut + used, sizeof cut - used, "<http://ex/%0450d%d> <http://ex/cut> \"%d\" .\n", 0, k, k);
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'ntriples'}", cut, cells) == CN_OK && cells[3] == 3);
    CN_CHECK(sparql_rows(conn, "SELECT DISTINCT ?s WHERE { ?s <http://ex/cut> ?o }") == 3);
    snprintf(query, sizeof query, "SELECT ?o WHERE { <http://ex/%0450d1> <http://ex/cut> \"1\" }", 0);
    CN_CHECK(sparql_rows(conn, query) == 1);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { ?s <http://ex/cut> ?o }") == 3);

    CN_CHECK(copy_run(conn, "COPY x FROM $data {format: 'ntriples'}", triples, cells) == CN_ERR_SEMANTIC);
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'ntriples', columns: ['s']}", triples, cells) ==
             CN_ERR_SEMANTIC);
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'ntriples'} OPTIONS {graph: 'none'}", triples, cells) ==
             CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { ?s ?p ?o }") == 8);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* 4,096 N-Quads of distinct terms (u_api_copy_rdf_many): their term values fill more than one temp extent, and the
 * dictionary reads them once to find the missing terms and again from the first after it added them. */
CN_TEST(u_api_copy_rdf_many)
{
    enum : uint32_t { QUADS = 4096 };
    static char quads[QUADS * 80];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t cells[7] = {0};
    size_t used = 0;
    for (uint32_t i = 0; i < QUADS; i++)
        used += (size_t)snprintf(quads + used, sizeof quads - used,
                                 "<http://ex/s%u> <http://ex/p> \"value %u\" <http://ex/g> .\n", i, i);
    scratch_path(path, sizeof path, "copy_rdf_many");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'nquads'}", quads, cells) == CN_OK);
    CN_CHECK(cells[0] == QUADS && cells[3] == QUADS && cells[5] == 0);
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { GRAPH <http://ex/g> { ?s <http://ex/p> \"value 4095\" } }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { GRAPH <http://ex/g> { ?s ?p ?o } }") == QUADS);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

static void text_add(char *text, size_t *n, const char *part)
{
    const size_t len = strlen(part);
    memcpy(text + *n, part, len + 1);
    *n += len;
}

static void text_run(char *text, size_t *n, char c, size_t len)
{
    memset(text + *n, c, len);
    *n += len;
    text[*n] = 0;
}

/* RDF terms of any length (u_api_copy_rdf_long): an IRI, a plain, a language-tagged and a typed literal, a datatype IRI
 * and a blank node label past the inline size load from N-Triples and Turtle and read back whole. A term that repeats
 * is one term, so its repeated quad is a duplicate. */
CN_TEST(u_api_copy_rdf_long)
{
    static char text[64 * 1024];
    size_t n = 0;
    text_add(text, &n, "<http://ex/");
    text_run(text, &n, 'i', 3000);
    text_add(text, &n, "> <http://ex/p> \"");
    text_run(text, &n, 'x', 5000);
    text_add(text, &n, "\" .\n<http://ex/");
    text_run(text, &n, 'i', 3000);
    text_add(text, &n, "> <http://ex/p> \"");
    text_run(text, &n, 'x', 5000);
    text_add(text, &n, "\" .\n<http://ex/a> <http://ex/lang> \"");
    text_run(text, &n, 'y', 2000);
    text_add(text, &n, "\"@en .\n<http://ex/a> <http://ex/typed> \"");
    text_run(text, &n, 'z', 3000);
    text_add(text, &n, "\"^^<http://ex/type> .\n<http://ex/a> <http://ex/longtype> \"v\"^^<http://ex/");
    text_run(text, &n, 't', 1500);
    text_add(text, &n, "> .\n_:");
    text_run(text, &n, 'b', 2000);
    text_add(text, &n, " <http://ex/p> \"1\" .\n_:");
    text_run(text, &n, 'b', 2000);
    text_add(text, &n, " <http://ex/q> \"2\" .\n");
    text_add(text, &n, "<http://ex/a> <http://ex/boundary> \"");
    text_run(text, &n, 'x', 998);
    text_add(text, &n, "\" .\n");

    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t cells[7] = {0};
    scratch_path(path, sizeof path, "copy_rdf_long");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'ntriples'}", text, cells) == CN_OK);
    CN_CHECK(cells[0] == 8 && cells[3] == 7 && cells[5] == 1);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);

    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { ?s <http://ex/p> ?o FILTER(STRLEN(STR(?s)) = 3010 && "
                               "STRLEN(?o) = 5000) }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?o WHERE { ?s <http://ex/lang> ?o FILTER(LANG(?o) = \"en\" && "
                               "STRLEN(?o) = 2000) }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?o WHERE { ?s <http://ex/typed> ?o FILTER(DATATYPE(?o) = <http://ex/type> && "
                               "STRLEN(STR(?o)) = 3000) }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?o WHERE { ?s <http://ex/longtype> ?o FILTER(STRLEN(STR(DATATYPE(?o))) = "
                               "1510) }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?b WHERE { ?b <http://ex/p> \"1\" . ?b <http://ex/q> \"2\" }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?o WHERE { ?s <http://ex/boundary> ?o FILTER(STRLEN(?o) = 998) }") == 1);

    // The same terms from Turtle, after a prefix, are the terms already held.
    char *ttl = text + n + 1;
    size_t m = 0;
    text_add(ttl, &m, "@prefix ex: <http://ex/> .\n<http://ex/");
    text_run(ttl, &m, 'i', 3000);
    text_add(ttl, &m, "> ex:p \"\"\"");
    text_run(ttl, &m, 'x', 5000);
    text_add(ttl, &m, "\"\"\" .\nex:a ex:lang '");
    text_run(ttl, &m, 'y', 2000);
    text_add(ttl, &m, "'@en .\n");
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'turtle'}", ttl, cells) == CN_OK);
    CN_CHECK(cells[0] == 2 && cells[3] == 0 && cells[5] == 2);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { ?s ?p ?o }") == 7);

    // Blank node labels longer than the sorter's record: two that share their first 69,999 bytes stay two nodes.
    static char labels[3 * 70100];
    size_t k = 0;
    static const char *const tails[3] = {"c <http://ex/p> \"1\" .\n", "c <http://ex/q> \"2\" .\n",
                                         "d <http://ex/p> \"3\" .\n"};
    for (uint32_t i = 0; i < 3; i++) {
        text_add(labels, &k, "_:");
        text_run(labels, &k, 'c', 69999);
        text_add(labels, &k, tails[i]);
    }
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'ntriples'}", labels, cells) == CN_OK && cells[3] == 3);
    CN_CHECK(sparql_rows(conn, "SELECT ?b WHERE { ?b <http://ex/p> \"1\" . ?b <http://ex/q> \"2\" }") == 2);
    CN_CHECK(sparql_rows(conn, "SELECT ?b WHERE { ?b <http://ex/p> \"3\" . ?b <http://ex/q> \"2\" }") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Runs a SPARQL statement to its end. Returns the status of the first call that failed. */
static cn_status sparql_run(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_SPARQL, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
        if (status == CN_EOF) status = CN_OK;
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

static bool file_write(const char *path, const char *bytes)
{
    FILE *file = fopen(path, "wb");
    if (file == nullptr) return false;
    const size_t len = strlen(bytes);
    const bool ok = fwrite(bytes, 1, len, file) == len;
    return fclose(file) == 0 && ok;
}

/* SPARQL LOAD of granted files (u_api_sparql_load), into the default graph and INTO a named graph, where the blank
 * nodes of each load are its own. A bad document fails. Under SILENT, a bad document and a missing file load nothing. A
 * file of another extension and an IRI that is not a file are refused, and under SILENT do nothing. */
CN_TEST(u_api_sparql_load)
{
    static char path[CN_TEST_PATH], dir[CN_TEST_PATH], good[CN_TEST_PATH], bad[CN_TEST_PATH], text[2 * CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "sparql_load");
    snprintf(dir, sizeof dir, "%s/load_%lu", CN_SCRATCH_DIR, cn_test_pid());
    cn_test_mkdir(dir);
    snprintf(good, sizeof good, "%s/f.nt", dir);
    snprintf(bad, sizeof bad, "%s/bad.nt", dir);
    CN_CHECK(file_write(good, "<http://ex/x> <http://ex/p> \"v\" .\n_:a <http://ex/p> \"w\" .\n"));
    CN_CHECK(file_write(bad, "<http://ex/x> <http://ex/p> \"v\" .\n<http://ex/x> <http://ex/p> bad .\n"));
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_fs_grant(database, dir, strlen(dir), CN_FS_READ, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    snprintf(text, sizeof text, "LOAD <file:///%s>", good);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    snprintf(text, sizeof text, "LOAD <file:///%s> INTO GRAPH <http://ex/g>", good);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { ?s ?p ?o }") == 2);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { GRAPH <http://ex/g> { ?s ?p ?o } }") == 2);
    CN_CHECK(sparql_rows(conn, "SELECT ?b WHERE { ?b <http://ex/p> \"w\" . "
                               "GRAPH <http://ex/g> { ?b <http://ex/p> \"w\" } }") == 0);

    snprintf(text, sizeof text, "LOAD <file:///%s>", bad);
    CN_CHECK(sparql_run(conn, text) == CN_ERR_IMPORT_CORRUPT);
    snprintf(text, sizeof text, "LOAD SILENT <file:///%s> INTO GRAPH <http://ex/h>", bad);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    snprintf(text, sizeof text, "LOAD SILENT <file:///%s/missing.nt>", dir);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    snprintf(text, sizeof text, "LOAD <file:///%s/missing.nt>", dir);
    CN_CHECK(sparql_run(conn, text) == CN_ERR_IO);
    snprintf(text, sizeof text, "LOAD <file:///%s/f.unknown>", dir);
    CN_CHECK(sparql_run(conn, text) == CN_ERR_UNSUPPORTED);
    CN_CHECK(sparql_run(conn, "LOAD <http://ex/f.nt>") == CN_ERR_SEMANTIC);
    CN_CHECK(sparql_run(conn, "LOAD SILENT <http://ex/f.nt>") == CN_OK);
    snprintf(text, sizeof text, "LOAD SILENT <file:///%s/f.unknown>", dir);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { GRAPH ?g { ?s ?p ?o } }") == 2);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { ?s ?p ?o }") == 2);
    char rdf[CN_TEST_PATH], jsonld[CN_TEST_PATH];
    snprintf(rdf, sizeof rdf, "%s/f.rdf", dir);
    snprintf(jsonld, sizeof jsonld, "%s/f.jsonld", dir);
    CN_CHECK(file_write(rdf, "<rdf:Description xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
                             "xmlns:e=\"http://ex/\" rdf:about=\"subject\"><e:p>xml</e:p></rdf:Description>"));
    CN_CHECK(file_write(jsonld, "{\"@id\":\"subject\",\"http://ex/p\":\"json\"}"));
    snprintf(text, sizeof text, "LOAD <file:///%s>", rdf);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    snprintf(text, sizeof text, "LOAD <file:///%s> INTO GRAPH <http://ex/h>", jsonld);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    snprintf(text, sizeof text,
             "SELECT ?s WHERE { ?s <http://ex/p> \"xml\" . "
             "GRAPH <http://ex/h> { ?s <http://ex/p> \"json\" } }");
    CN_CHECK(sparql_rows(conn, text) == 1);
    CN_CHECK(file_write(jsonld, "{\"@context\":\"https://ctx.example/v1\",\"@id\":\"subject\",\"p\":\"remote\"}"));
    snprintf(text, sizeof text, "LOAD <file:///%s>", jsonld);
    CN_CHECK(sparql_run(conn, text) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { ?s ?p \"remote\" }") == 0);
    CN_CHECK(cn_test_remove(rdf) && cn_test_remove(jsonld));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) && cn_test_remove(good) && cn_test_remove(bad) && cn_test_rmdir(dir));
}

/* COPY of Turtle and TriG (u_api_copy_turtle): prefixed names, relative IRIs against base_iri, lists and nested blank
 * nodes, and TriG graphs. LOAD of a .ttl file reads its relative IRIs against the file's IRI. */
CN_TEST(u_api_copy_turtle)
{
    static const char turtle[] = "@prefix ex: <http://ex/> .\n"
                                 "ex:alice ex:name \"Alice\" ; ex:age 42 ;\n"
                                 "  ex:knows [ ex:name \"Bob\"@en ] .\n"
                                 "<carol> a ex:Person ; ex:likes (1 2) .\n";
    static const char trig[] = "PREFIX ex: <http://ex/>\n"
                               "ex:alice ex:name \"Alice\" .\n"
                               "ex:g1 { ex:carol ex:name \"Carol\" . ex:carol ex:score 7 }\n"
                               "GRAPH ex:g2 { _:b ex:name \"Dan\" }\n";
    static char path[CN_TEST_PATH], dir[CN_TEST_PATH], file[CN_TEST_PATH], text[2 * CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t cells[7] = {0};
    scratch_path(path, sizeof path, "copy_turtle");
    snprintf(dir, sizeof dir, "%s/ttl_%lu", CN_SCRATCH_DIR, cn_test_pid());
    cn_test_mkdir(dir);
    snprintf(file, sizeof file, "%s/doc.ttl", dir);
    CN_CHECK(file_write(file, "@prefix ex: <http://ex/> .\n<#me> ex:name \"Me\" .\n"));
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_fs_grant(database, dir, strlen(dir), CN_FS_READ, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'turtle', base_iri: 'http://ex/'}", turtle, cells) == CN_OK);
    // Ten triples: three of alice, one of the blank node, two of carol, and two of each list cell.
    CN_CHECK(cells[3] == 10);
    CN_CHECK(sparql_rows(conn, "SELECT ?o WHERE { <http://ex/carol> a <http://ex/Person> }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { ?s <http://ex/age> 42 }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?n WHERE { <http://ex/alice> <http://ex/knows> ?x . ?x <http://ex/name> ?n "
                               "FILTER(LANG(?n) = \"en\") }") == 1);
    CN_CHECK(sparql_rows(conn, "SELECT ?x WHERE { ?c <http://www.w3.org/1999/02/22-rdf-syntax-ns#first> ?x }") == 2);
    // Without a base, a relative IRI is refused.
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'turtle'}", turtle, cells) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'turtle', base_iri: 'ex/'}", turtle, cells) == CN_ERR_ARGUMENT);

    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'trig'}", trig, cells) == CN_OK && cells[3] == 3);
    CN_CHECK(cells[5] == 1);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { GRAPH <http://ex/g1> { ?s ?p ?o } }") == 2);
    CN_CHECK(sparql_rows(conn, "SELECT * WHERE { GRAPH <http://ex/g2> { ?s <http://ex/name> \"Dan\" } }") == 1);
    CN_CHECK(copy_run(conn, "COPY _ FROM $data {format: 'trig'}", "<http://ex/g> { <http://ex/a> <http://ex/b> 1 .",
                      cells) == CN_ERR_IMPORT_CORRUPT);

    snprintf(text, sizeof text, "LOAD <file:///%s> INTO GRAPH <http://ex/doc>", file);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    snprintf(text, sizeof text, "SELECT ?n WHERE { GRAPH <http://ex/doc> { <file:///%s#me> <http://ex/name> ?n } }",
             file);
    CN_CHECK(sparql_rows(conn, text) == 1);

    // IRI() resolves at run time with the resolver that the loader uses.
    CN_CHECK(sparql_rows(conn, "BASE <http://a/b/c/d;p?q> SELECT ?v WHERE { BIND(IRI(\"../../../../g\") AS ?v) "
                               "FILTER(?v = <http://a/g>) }") == 1);
    CN_CHECK(sparql_rows(conn, "BASE <http://a/b/c/d;p?q> SELECT ?v WHERE { BIND(IRI(\"x/./y/../z?k#f\") AS ?v) "
                               "FILTER(?v = <http://a/b/c/x/z?k#f>) }") == 1);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) && cn_test_remove(file) && cn_test_rmdir(dir));
}

static uint32_t always_cancel(void *ctx)
{
    (void)ctx;
    return 1;
}

/* A file containing n triples (about 60 bytes each). */
static bool triples_write(const char *path, uint32_t n)
{
    FILE *file = fopen(path, "wb");
    if (file == nullptr) return false;
    bool ok = true;
    for (uint32_t i = 0; ok && i < n; i++)
        ok = fprintf(file, "<http://ex/s%u> <http://ex/p> \"value %u\" .\n", i, i) > 0;
    return fclose(file) == 0 && ok;
}

/* LOAD SILENT hides only the failure that it names (u_sparql_silent_scope): a missing file loads nothing and succeeds,
 * but a read that fails part way, a cancel and a full temp area still fail the statement. SERVICE SILENT is one empty
 * solution. */
CN_TEST(u_sparql_silent_scope)
{
    static char path[CN_TEST_PATH], dir[CN_TEST_PATH], big[CN_TEST_PATH], text[2 * CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "silent_scope");
    snprintf(dir, sizeof dir, "%s/silent_%lu", CN_SCRATCH_DIR, cn_test_pid());
    cn_test_mkdir(dir);
    snprintf(big, sizeof big, "%s/big.nt", dir);
    CN_CHECK(triples_write(big, 50000));
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_fs_grant(database, dir, strlen(dir), CN_FS_READ, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    snprintf(text, sizeof text, "LOAD SILENT <file:///%s/missing.ttl>", dir);
    CN_CHECK(sparql_run(conn, text) == CN_OK);
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { SERVICE SILENT <http://ex/sparql> { ?s ?p ?o } }") == 1);

    snprintf(text, sizeof text, "LOAD SILENT <file:///%s>", big);

#ifdef _WIN32
    // Another handle locks the file past its first page, so the read fails after the open succeeded. POSIX locks are
    // advisory and fail no read.
    HANDLE locker =
        CreateFileA(big, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    CN_CHECK(locker != INVALID_HANDLE_VALUE);
    OVERLAPPED at = {.Offset = 4096};
    CN_CHECK(LockFileEx(locker, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, UINT32_MAX, 0, &at));
    CN_CHECK(sparql_run(conn, text) == CN_ERR_IO);
    CN_CHECK(UnlockFileEx(locker, 0, UINT32_MAX, 0, &at) && CloseHandle(locker));
#endif

    CN_CHECK(cn_conn_set_interrupt(conn, 1, always_cancel, nullptr) == CN_OK);
    CN_CHECK(sparql_run(conn, text) == CN_ERR_CANCELLED);
    CN_CHECK(cn_conn_set_interrupt(conn, 0, nullptr, nullptr) == CN_OK);
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { ?s ?p ?o }") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);

    options.memory_limit = api_minimum_memory(2);
    options.temp_max_bytes = 1ull << 20;
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_fs_grant(database, dir, strlen(dir), CN_FS_READ, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    // Temp holds 1 MiB, and the document's terms are about 3 MB.
    CN_CHECK(sparql_run(conn, text) == CN_ERR_TEMP_FULL);
    // The failed load gave its temp back, so a query still runs.
    CN_CHECK(sparql_rows(conn, "SELECT ?s WHERE { ?s ?p ?o }") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) && cn_test_remove(big) && cn_test_rmdir(dir));
}

/* A query text of 300 named graphs' worth of dataset clauses: n names from e:g0 on, then the first again. */
static void dataset_text(char *out, size_t cap, const char *clause, uint32_t n, const char *where)
{
    size_t used = (size_t)snprintf(out, cap, "SELECT * ");
    for (uint32_t i = 0; i <= n; i++)
        used += (size_t)snprintf(out + used, cap - used, "%s <http://ex/g%u> ", clause, i == n ? 0 : i);
    snprintf(out + used, cap - used, "WHERE { %s }", where);
}

CN_TEST(u_api_sparql_dataset_size)
{
    static char text[1u << 15];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "dataset_size");
    size_t used = (size_t)snprintf(text, sizeof text, "INSERT DATA { ");
    for (uint32_t i = 0; i < 300; i++)
        used += (size_t)snprintf(text + used, sizeof text - used,
                                 "GRAPH <http://ex/g%u> { <http://ex/s%u> <http://ex/p> <http://ex/o%u> } ", i, i, i);
    snprintf(text + used, sizeof text - used, "}");
    const uint64_t limits[] = {100ull << 20, 512ull << 20};
    for (uint32_t l = 0; l < 2; l++) {
        cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                   .struct_size = sizeof options,
                                   .memory_limit = limits[l],
                                   .threads = 2};
        CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
        CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        if (l == 0) CN_CHECK(sparql_run(conn, text) == CN_OK);
        CN_CHECK(sparql_rows(conn, "SELECT ?g WHERE { GRAPH ?g { ?s ?p ?o } }") == 300);
        // Each listed graph once, however often it is named, and no other.
        for (uint32_t n = 255; n <= 257; n++) {
            dataset_text(text, sizeof text, "FROM NAMED", n, "GRAPH ?g { ?s ?p ?o }");
            CN_CHECK(sparql_rows(conn, text) == n);
            dataset_text(text, sizeof text, "FROM NAMED", n, "GRAPH ?g { ?s <http://ex/p>* ?o }");
            CN_CHECK(sparql_rows(conn, text) == 3 * (int64_t)n);
            dataset_text(text, sizeof text, "FROM NAMED", n, "GRAPH <http://ex/g256> { ?s ?p ?o }");
            CN_CHECK(sparql_rows(conn, text) == (n == 257 ? 1 : 0));
            dataset_text(text, sizeof text, "FROM", n, "?s ?p ?o");
            CN_CHECK(sparql_rows(conn, text) == n);
        }
        CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    }
    CN_CHECK(cn_test_remove(path));
}
