/* Helpers of the search tests, defined in search.c: the rows of a statement as text, and a reopen. */
#ifndef CN_SEARCH_TEST_H
#define CN_SEARCH_TEST_H

#include "engine_test.h"

/* The rows of one statement as text: cells joined by '|' and each row ended by ';'. Strings are written as their bytes,
 * numbers in decimal (floats as %.6g), booleans and null by name, and lists and maps by item count. param, if any,
 * binds $p. */
cn_status search_rows(cn_conn conn, const char *text, const cn_value *param, char *out, size_t cap);
/* Whether the rows equal expected. Prints both when they do not. */
bool search_rows_are(cn_conn conn, const char *text, const cn_value *param, const char *expected);
cn_status search_reopen(const char *path, cn_db *database, cn_conn *conn);

/* An open at a given memory limit, for the bounded forms of the scale tests. */
static inline cn_status db_open_limit(const char *path, uint64_t limit, cn_db *out)
{
    cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options, .memory_limit = limit, .threads = 2};
    return cn_open(path, strlen(path), &options, out, nullptr);
}

#endif
