/* Full-text search at scale through the public API: long texts and queries, long postings, many terms, and a random
 * corpus checked against a scan in C (18-search.md, Tests). */
#include <stdlib.h>

#include "search_test.h"

static cn_value scale_str(const char *s, size_t len)
{
    cn_value v = {.type = CN_TYPE_STRING};
    v.u.bytes.ptr = (const uint8_t *)s;
    v.u.bytes.len = len;
    return v;
}

/* 200 words: "common" first, then w1..w49 cycling, so every text holds "common" and "w7". */
static size_t fill_words(char *out, size_t cap, uint32_t words)
{
    size_t used = (size_t)snprintf(out, cap, "common");
    for (uint32_t j = 1; j < words; j++) used += (size_t)snprintf(out + used, cap - used, " w%u", j % 50);
    return used;
}

/* One CREATE writes 1,000 texts of 200 words, then a search after a WITH sees every one of them. */
CN_TEST(s_fts_stmt_tokens)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    static char words[4096];
    scratch_path(path, sizeof path, "fts_stmt_tokens");
    CN_CHECK(db_open_limit(path, 32ull << 20, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX idx FOR (n:D) ON EACH [n.t]") == CN_OK);
    const size_t used = fill_words(words, sizeof words, 200);
    const cn_value text = scale_str(words, used);
    CN_CHECK(search_rows_are(conn,
                             "UNWIND range(1, 1000) AS i CREATE (:D {k: i, t: $p}) WITH count(*) AS made "
                             "CALL fts.count('idx', 'common') YIELD count RETURN made, count",
                             &text, "1000|1000;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.count('idx', 'w7') YIELD count RETURN count", nullptr, "1000;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.search('idx', 'common', 3) YIELD node RETURN count(*)", nullptr, "3;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* One document of 3 MiB: a term in every position is found, and so is a term only at the very end. */
CN_TEST(s_fts_big_doc)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    static char body[(3u << 20) + 64];
    size_t len = 0;
    scratch_path(path, sizeof path, "fts_big_doc");
    CN_CHECK(db_open_limit(path, 32ull << 20, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX idx FOR (n:Big) ON EACH [n.t]") == CN_OK);
    for (uint32_t i = 0; i < (3u << 20) / 6; i++, len += 6) memcpy(body + len, "alpha ", 6);
    memcpy(body + len, "omega", 5);
    len += 5;
    const cn_value text = scale_str(body, len);
    CN_CHECK(search_rows_are(conn, "CREATE (:Big {k: 1, t: $p})", &text, ""));
    CN_CHECK(search_rows_are(conn, "CALL fts.search('idx', 'alpha', 10) YIELD node RETURN node.k", nullptr, "1;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.count('idx', 'alpha') YIELD count RETURN count", nullptr, "1;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.search('idx', 'omega', 10) YIELD node RETURN node.k", nullptr, "1;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.search('idx', 'missing', 10) YIELD node RETURN node.k", nullptr, ""));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* A 1 MiB token, stored in one node's text, is the whole query of fts.search and of fts.query: both compile it and
 * find that node only; one byte less finds nothing. */
CN_TEST(s_fts_query_big)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    static char word[1u << 20], text_body[(1u << 20) + 16];
    scratch_path(path, sizeof path, "fts_query_big");
    CN_CHECK(db_open_limit(path, 32ull << 20, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX idx FOR (n:Q) ON EACH [n.t]") == CN_OK);
    memset(word, 'z', sizeof word);
    memcpy(text_body, word, sizeof word);
    memcpy(text_body + sizeof word, " filler", 7);
    const cn_value stored = scale_str(text_body, sizeof word + 7);
    CN_CHECK(search_rows_are(conn, "CREATE (:Q {k: 1, t: $p}), (:Q {k: 2, t: 'eta filler'})", &stored, ""));
    const cn_value text = scale_str(word, sizeof word), shorter = scale_str(word, sizeof word - 1);
    CN_CHECK(search_rows_are(conn, "CALL fts.search('idx', $p, 5) YIELD node RETURN node.k", &text, "1;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.query('idx', $p, 5) YIELD node RETURN node.k", &text, "1;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.search('idx', $p, 5) YIELD node RETURN node.k", &shorter, ""));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

enum { SCAN_DOCS = 300, SCAN_VOCAB = 50, SCAN_QUERIES = 50 };

static uint64_t scan_state;

/* A fixed-seed linear congruential generator; the corpus and the queries come from one sequence. */
static uint32_t scan_next(uint32_t bound)
{
    scan_state = scan_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)((scan_state >> 33) % bound);
}

/* Lowercase ASCII word of a vocabulary id: "k" then two letters, so no word is a keyword or a number. */
static void scan_word(uint32_t id, char out[4])
{
    out[0] = 'k';
    out[1] = (char)('a' + id / 10);
    out[2] = (char)('a' + id % 10);
    out[3] = 0;
}

/* A random corpus of 300 texts of 5 to 30 words, and 50 random queries of 1 to 3 terms joined by AND: the nodes
 * returned equal the ones a scan in C finds, where a term matches a whole token. */
CN_TEST(x_fts_equals_scan)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    static uint64_t mask[SCAN_DOCS + 1];
    static char stmt[512];
    static char expected[8192];
    scratch_path(path, sizeof path, "fts_equals_scan");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    memset(mask, 0, sizeof mask);
    scan_state = 0x5eed1234abcdull;
    for (uint32_t k = 1; k <= SCAN_DOCS; k++) {
        const uint32_t words = 5 + scan_next(26);
        char text[160];
        size_t used = 0;
        text[0] = 0;
        for (uint32_t w = 0; w < words; w++) {
            char word[4];
            const uint32_t id = scan_next(SCAN_VOCAB);
            scan_word(id, word);
            mask[k] |= 1ull << id;
            used += (size_t)snprintf(text + used, sizeof text - used, "%s%s", w ? " " : "", word);
        }
        snprintf(stmt, sizeof stmt, "CREATE (:S {k: %u, t: '%s'})", k, text);
        CN_CHECK(exec_text(conn, stmt) == CN_OK);
    }
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX idx FOR (n:S) ON EACH [n.t]") == CN_OK);
    for (uint32_t q = 0; q < SCAN_QUERIES; q++) {
        const uint32_t terms = 1 + scan_next(3);
        char query[64];
        uint64_t qmask = 0;
        size_t used = 0;
        query[0] = 0;
        for (uint32_t j = 0; j < terms; j++) {
            char word[4];
            const uint32_t id = scan_next(SCAN_VOCAB);
            scan_word(id, word);
            qmask |= 1ull << id;
            used += (size_t)snprintf(query + used, sizeof query - used, "%s%s", j ? " AND " : "", word);
        }
        size_t at = 0;
        expected[0] = 0;
        for (uint32_t k = 1; k <= SCAN_DOCS; k++)
            if ((mask[k] & qmask) == qmask) at += (size_t)snprintf(expected + at, sizeof expected - at, "%u;", k);
        snprintf(stmt, sizeof stmt, "CALL fts.query('idx', '%s', 1000) YIELD node RETURN node.k ORDER BY node.k",
                 query);
        CN_CHECK(search_rows_are(conn, stmt, nullptr, expected));
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* 20,000 nodes share one term, so its posting is longer than a 64 KiB slab: every count and search sees them all;
 * after half the nodes are deleted the count is half. */
CN_TEST(u_fts_scale_long_posting)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "fts_long_posting");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX idx FOR (n:P) ON EACH [n.t]") == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 20000) AS i CREATE (:P {k: i, t: 'common n' + toString(i)})") == CN_OK);
    CN_CHECK(search_rows_are(conn, "CALL fts.count('idx', 'common') YIELD count RETURN count", nullptr, "20000;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.search('idx', 'common', 5) YIELD node RETURN count(*)", nullptr, "5;"));
    CN_CHECK(exec_text(conn, "MATCH (n:P) WHERE n.k % 2 = 0 DETACH DELETE n") == CN_OK);
    CN_CHECK(search_rows_are(conn, "CALL fts.count('idx', 'common') YIELD count RETURN count", nullptr, "10000;"));
    CN_CHECK(search_rows_are(conn, "CALL fts.search('idx', 'common', 5) YIELD node RETURN count(*)", nullptr, "5;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* A query of 500 distinct OR terms over a small corpus: the documents holding any of them, and nothing else. */
CN_TEST(u_fts_scale_many_terms)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    static char query[8192];
    static char expected[512];
    static char stmt[256];
    scratch_path(path, sizeof path, "fts_many_terms");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE FULLTEXT INDEX idx FOR (n:M) ON EACH [n.t]") == CN_OK);
    // Documents 1 to 20 hold one query term each (t25 to t500); document 21 holds t501, which is not in the query.
    for (uint32_t d = 1; d <= 20; d++) {
        snprintf(stmt, sizeof stmt, "CREATE (:M {k: %u, t: 't%u filler'})", d, 25 * d);
        CN_CHECK(exec_text(conn, stmt) == CN_OK);
    }
    CN_CHECK(exec_text(conn, "CREATE (:M {k: 21, t: 't501 filler'})") == CN_OK);
    size_t used = 0;
    for (uint32_t i = 1; i <= 500; i++)
        used += (size_t)snprintf(query + used, sizeof query - used, "%st%u", i > 1 ? " OR " : "", i);
    size_t at = 0;
    for (uint32_t k = 1; k <= 20; k++) at += (size_t)snprintf(expected + at, sizeof expected - at, "%u;", k);
    const cn_value text = scale_str(query, used);
    CN_CHECK(search_rows_are(conn, "CALL fts.query('idx', $p, 100) YIELD node RETURN node.k ORDER BY node.k", &text,
                             expected));
    CN_CHECK(search_rows_are(conn, "CALL fts.count('idx', $p) YIELD count RETURN count", &text, "20;"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}
