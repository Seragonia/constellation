/* cn_grammar_export over the real engine. Checks names in base trees and in the delta after a reopen, in name byte
 * order with each kind apart, long names that share their first bytes, enough rows to fill several batches, the
 * production rows of a language that has a table, and the refusals. */
#include "engine_test.h"

#include <stdlib.h>

enum : uint32_t { MANY = 2000, SHARED = 600, MAX_ROWS = 4096 };

struct grow {
    char *kind, *name, *text;
    uint64_t name_len, text_len;
};

/* The whole string cell at (col, row), NUL-terminated, in a buffer that the caller frees. nullptr for a null. */
static bool cell_text(cn_batch batch, uint32_t col, uint32_t row, char **out, uint64_t *len)
{
    cn_value value;
    *out = nullptr;
    *len = 0;
    if (cn_batch_value(batch, col, row, &value) != CN_OK) return false;
    if (value.type == CN_TYPE_NULL) return true;
    if (value.type != CN_TYPE_STRING) return false;
    *len = value.u.bytes.len;
    *out = malloc(*len + 1);
    if (*out == nullptr) return false;
    (*out)[*len] = '\0';
    if (!(value.flags & CN_VALUE_LARGE)) {
        if (*len != 0) memcpy(*out, value.u.bytes.ptr, *len);
        return true;
    }
    cn_lob lob;
    if (cn_lob_open(batch, col, row, &lob, nullptr) != CN_OK) return false;
    bool ok = true;
    for (uint64_t at = 0; ok && at < *len;) {
        uint32_t n = 0;
        ok = cn_lob_read(lob, at, *out + at, 65536, &n, nullptr) == CN_OK && n > 0;
        at += n;
    }
    return cn_lob_close(lob) == CN_OK && ok;
}

static cn_status export_rows(cn_conn conn, uint32_t lang, struct grow *rows, uint32_t *n_rows)
{
    cn_result result;
    cn_batch batch;
    *n_rows = 0;
    cn_status status = cn_grammar_export(conn, lang, &result, nullptr);
    if (status != CN_OK) return status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
        uint32_t n = 0;
        status = cn_batch_rows(batch, &n);
        for (uint32_t row = 0; status == CN_OK && row < n; row++) {
            if (*n_rows == MAX_ROWS) {
                status = CN_ERR_INTERNAL;
                break;
            }
            struct grow *r = &rows[(*n_rows)++];
            uint64_t kind_len = 0;
            if (!cell_text(batch, 0, row, &r->kind, &kind_len) || !cell_text(batch, 1, row, &r->name, &r->name_len) ||
                !cell_text(batch, 2, row, &r->text, &r->text_len))
                status = CN_ERR_INTERNAL;
        }
        cn_batch_release(batch);
    }
    if (status == CN_EOF) status = CN_OK;
    if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

static void rows_free(struct grow *rows, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        free(rows[i].kind);
        free(rows[i].name);
        free(rows[i].text);
    }
}

/* SHARED x's, then tail. */
static char *long_name(const char *tail)
{
    char *name = malloc(SHARED + strlen(tail) + 1);
    if (name == nullptr) return nullptr;
    memset(name, 'x', SHARED);
    strcpy(name + SHARED, tail);
    return name;
}

static bool row_is(const struct grow *row, const char *kind, const char *name, const char *text)
{
    return strcmp(row->kind, kind) == 0 && row->name_len == strlen(name) && strcmp(row->name, name) == 0 &&
           strcmp(row->text, text) == 0;
}

CN_TEST(u_api_grammar_export)
{
    char path[512];
    cn_db database;
    cn_conn conn, agent;
    scratch_path(path, sizeof path, "grammar");
    char *stmt = malloc(16 + SHARED * 3 + MANY * 6);
    char *shared[4] = {long_name(""), long_name("a"), long_name("b"), long_name("c")};
    struct grow *rows = calloc(MAX_ROWS, sizeof *rows);
    uint32_t n = 0;
    CN_CHECK(stmt != nullptr && rows != nullptr && shared[0] != nullptr && shared[1] != nullptr &&
             shared[2] != nullptr && shared[3] != nullptr);

    // Base trees: half of the names, reopen.
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    // A new database holds only the reserved @id property key.
    CN_CHECK(export_rows(conn, CN_LANG_OPENCYPHER, rows, &n) == CN_OK && n == 1);
    CN_CHECK(row_is(&rows[0], "property", "@id", "`@id`"));
    rows_free(rows, n);
    CN_CHECK(exec_text(conn, "CREATE (:B {q: 1})-[:R]->(:`a``b`)") == CN_OK);
    size_t len = (size_t)sprintf(stmt, "CREATE (");
    for (uint32_t i = 0; i < MANY; i++)
        len += (size_t)sprintf(stmt + len, i % 100 == 0 && i > 0 ? "), (:L%04u" : ":L%04u", i);
    strcpy(stmt + len, ")");
    CN_CHECK(exec_text(conn, stmt) == CN_OK);
    sprintf(stmt, "CREATE (:`%s`:`%s`)", shared[3], shared[0]);
    CN_CHECK(exec_text(conn, stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);

    // The delta: the other names.
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:A {p: 1})-[:S]->()") == CN_OK);
    sprintf(stmt, "CREATE (:`%s`:`%s`)", shared[2], shared[1]);
    CN_CHECK(exec_text(conn, stmt) == CN_OK);

    CN_CHECK(export_rows(conn, CN_LANG_OPENCYPHER, rows, &n) == CN_OK && n == MANY + 12);
    CN_CHECK(row_is(&rows[0], "label", "A", "`A`") && row_is(&rows[1], "label", "B", "`B`"));
    char name[8], text[16];
    for (uint32_t i = 0; i < MANY; i++) {
        sprintf(name, "L%04u", i);
        sprintf(text, "`L%04u`", i);
        CN_CHECK(row_is(&rows[2 + i], "label", name, text));
    }
    CN_CHECK(row_is(&rows[MANY + 2], "label", "a`b", "`a``b`"));
    for (uint32_t i = 0; i < 4; i++) {
        const struct grow *row = &rows[MANY + 3 + i];
        CN_CHECK(strcmp(row->kind, "label") == 0 && strcmp(row->name, shared[i]) == 0);
        CN_CHECK(row->text_len == strlen(shared[i]) + 2 && row->text[0] == '`' &&
                 memcmp(row->text + 1, shared[i], strlen(shared[i])) == 0);
    }
    CN_CHECK(row_is(&rows[MANY + 7], "type", "R", "`R`") && row_is(&rows[MANY + 8], "type", "S", "`S`"));
    CN_CHECK(row_is(&rows[MANY + 9], "property", "@id", "`@id`") && row_is(&rows[MANY + 10], "property", "p", "`p`") &&
             row_is(&rows[MANY + 11], "property", "q", "`q`"));
    rows_free(rows, n);

    // A language with a production table gives its productions first, each as "name ::= body".
    CN_CHECK(export_rows(conn, CN_LANG_SPARQL, rows, &n) == CN_OK && n > MANY + 12);
    const uint32_t productions = n - (MANY + 12);
    for (uint32_t i = 0; i < productions; i++) {
        const size_t name_len = strlen(rows[i].name);
        CN_CHECK(strcmp(rows[i].kind, "production") == 0 && name_len > 0 &&
                 strncmp(rows[i].text, rows[i].name, name_len) == 0 &&
                 strncmp(rows[i].text + name_len, " ::= ", 5) == 0);
    }
    CN_CHECK(row_is(&rows[productions], "label", "A", "<A>"));
    // A backtick has no IRI spelling, so the text of that name is null.
    CN_CHECK(strcmp(rows[productions + MANY + 2].name, "a`b") == 0 && rows[productions + MANY + 2].text == nullptr);
    rows_free(rows, n);
    CN_CHECK(export_rows(conn, CN_LANG_GREMLIN, rows, &n) == CN_OK && n > MANY + 12);
    // Its table already writes "name ::= body", so the rule is not named twice.
    const size_t first = strlen(rows[0].name);
    CN_CHECK(strcmp(rows[0].kind, "production") == 0 && strncmp(rows[0].text, rows[0].name, first) == 0 &&
             strncmp(rows[0].text + first, " ::= ", 5) == 0 &&
             strncmp(rows[0].text + first + 5, rows[0].name, first) != 0);
    rows_free(rows, n);
    CN_CHECK(export_rows(conn, CN_LANG_GQL, rows, &n) == CN_OK && n > MANY + 12 &&
             strcmp(rows[0].kind, "production") == 0 && strcmp(rows[0].name, "gqlProgram") == 0);
    rows_free(rows, n);

    // Refusals: no out, a value that names no language, a templates-only connection, and a closed connection.
    cn_result result;
    const uint32_t no_language = 3;
    CN_CHECK(cn_grammar_export(conn, CN_LANG_OPENCYPHER, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_grammar_export(conn, 0, &result, nullptr) == CN_ERR_ARGUMENT && result.v == 0);
    CN_CHECK(cn_grammar_export(conn, CN_LANG_GRAPHQL + 1, &result, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_grammar_export(conn, no_language, &result, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_connect(database, &agent, nullptr) == CN_OK);
    CN_CHECK(cn_conn_restrict(agent, CN_CONN_TEMPLATES_ONLY) == CN_OK);
    CN_CHECK(cn_grammar_export(agent, CN_LANG_OPENCYPHER, &result, nullptr) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_disconnect(agent) == CN_OK);
    CN_CHECK(cn_grammar_export(agent, CN_LANG_OPENCYPHER, &result, nullptr) == CN_ERR_HANDLE_CLOSED);

    for (uint32_t i = 0; i < 4; i++) free(shared[i]);
    free(stmt);
    free(rows);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    cn_test_remove(path);
}
