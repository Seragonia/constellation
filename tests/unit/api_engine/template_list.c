/* cn_template_list over the real engine: an empty list, the rows of templates in three languages in the order added, a long
 * name and a long text read back through a lob, a templates-only connection, and the refusals. */
#include "engine_test.h"

#include <stdlib.h>

enum : uint32_t { LIST_LONG_NAME = 40000, LIST_LONG_TEXT = 2u << 20 };

/* The string cell at (col, row) of batch, whole, in a buffer the caller frees. */
static bool cell_string(cn_batch batch, uint32_t col, uint32_t row, char **out, uint64_t *len)
{
    cn_value value;
    if (cn_batch_value(batch, col, row, &value) != CN_OK || value.type != CN_TYPE_STRING) return false;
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

struct listed {
    char *name, *lang, *text;
    uint64_t name_len, text_len;
};

/* Every row of cn_template_list on conn, up to cap of them; *rows counts them all. */
static cn_status list_rows(cn_conn conn, struct listed *rows_out, uint32_t cap, uint32_t *rows)
{
    cn_result result;
    cn_batch batch;
    *rows = 0;
    cn_status status = cn_template_list(conn, &result, nullptr);
    if (status != CN_OK) return status;
    uint32_t cols = 0;
    if (cn_result_column_count(result, &cols) != CN_OK || cols != 3) status = CN_ERR_INTERNAL;
    static const char *const names[] = {"name", "language", "text"};
    for (uint32_t col = 0; status == CN_OK && col < 3; col++) {
        char name[16];
        uint32_t n = 0;
        if (cn_result_column_name(result, col, 0, name, sizeof name, &n) != CN_OK || n != strlen(names[col]) ||
            memcmp(name, names[col], n) != 0)
            status = CN_ERR_INTERNAL;
    }
    while (status == CN_OK && (status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
        uint32_t n = 0;
        status = cn_batch_rows(batch, &n);
        for (uint32_t row = 0; status == CN_OK && row < n; row++, (*rows)++) {
            if (*rows >= cap) continue;
            struct listed *r = &rows_out[*rows];
            uint64_t lang_len = 0;
            if (!cell_string(batch, 0, row, &r->name, &r->name_len) ||
                !cell_string(batch, 1, row, &r->lang, &lang_len) ||
                !cell_string(batch, 2, row, &r->text, &r->text_len))
                status = CN_ERR_INTERNAL;
        }
        cn_batch_release(batch);
    }
    if (status == CN_EOF) status = CN_OK;
    if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

static void listed_free(struct listed *rows, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        free(rows[i].name);
        free(rows[i].lang);
        free(rows[i].text);
    }
}

CN_TEST(u_api_template_list)
{
    char path[512];
    cn_db database;
    cn_conn conn, agent;
    struct listed rows[8] = {0};
    uint32_t n = 0;
    scratch_path(path, sizeof path, "tmpl_list");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(list_rows(conn, rows, 8, &n) == CN_OK && n == 0);

    char *long_name = malloc(LIST_LONG_NAME), *long_text = malloc(LIST_LONG_TEXT);
    CN_CHECK(long_name != nullptr && long_text != nullptr);
    memset(long_name, 'z', LIST_LONG_NAME);
    static const char head[] = "RETURN '";
    memcpy(long_text, head, sizeof head - 1);
    for (uint32_t i = sizeof head - 1; i < LIST_LONG_TEXT - 6; i++) long_text[i] = (char)('a' + i % 26);
    memcpy(long_text + LIST_LONG_TEXT - 6, "' AS s", 6);
    CN_CHECK(cn_template_add(database, "b", 1, CN_LANG_OPENCYPHER, "RETURN 1 AS x", 13, nullptr) == CN_OK);
    CN_CHECK(cn_template_add(database, "a", 1, CN_LANG_SPARQL, "SELECT ?s WHERE { ?s ?p ?o }", 28, nullptr) ==
             CN_OK);
    CN_CHECK(cn_template_add(database, long_name, LIST_LONG_NAME, CN_LANG_OPENCYPHER, long_text, LIST_LONG_TEXT,
                             nullptr) == CN_OK);
    CN_CHECK(cn_template_add(database, "", 0, CN_LANG_GREMLIN, "g.V().count()", 13, nullptr) == CN_OK);

    CN_CHECK(list_rows(conn, rows, 8, &n) == CN_OK && n == 4);
    CN_CHECK(strcmp(rows[0].name, "b") == 0 && strcmp(rows[0].lang, "opencypher") == 0 &&
             strcmp(rows[0].text, "RETURN 1 AS x") == 0);
    CN_CHECK(strcmp(rows[1].name, "a") == 0 && strcmp(rows[1].lang, "sparql") == 0 &&
             strcmp(rows[1].text, "SELECT ?s WHERE { ?s ?p ?o }") == 0);
    CN_CHECK(rows[2].name_len == LIST_LONG_NAME && memcmp(rows[2].name, long_name, LIST_LONG_NAME) == 0);
    CN_CHECK(rows[2].text_len == LIST_LONG_TEXT && memcmp(rows[2].text, long_text, LIST_LONG_TEXT) == 0);
    CN_CHECK(rows[3].name_len == 0 && strcmp(rows[3].lang, "gremlin") == 0 && strcmp(rows[3].text, "g.V().count()") == 0);
    listed_free(rows, 4);

    // A templates-only connection lists them too, and the internal statement leaves no handle behind.
    CN_CHECK(cn_connect(database, &agent, nullptr) == CN_OK);
    CN_CHECK(cn_conn_restrict(agent, CN_CONN_TEMPLATES_ONLY) == CN_OK);
    CN_CHECK(list_rows(agent, rows, 8, &n) == CN_OK && n == 4);
    listed_free(rows, 4);
    CN_CHECK(cn_template_list(agent, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(agent) == CN_OK);
    cn_result closed;
    CN_CHECK(cn_template_list(agent, &closed, nullptr) == CN_ERR_HANDLE_CLOSED && closed.v == 0);
    free(long_name);
    free(long_text);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    DeleteFileA(path);
}

