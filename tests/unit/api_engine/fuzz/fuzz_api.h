/* What the API fuzz targets share: the statuses that the public header defines, and one in-memory database per
 * process. */
#ifndef CN_FUZZ_API_H
#define CN_FUZZ_API_H

#include "constellation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Stops the fuzzer with the line, so libFuzzer keeps the input as a crash. */
#define FUZZ_CHECK(cond)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                 \
            abort();                                                                                                   \
        }                                                                                                              \
    } while (0)

/* A status of include/constellation.h other than CN_ERR_INTERNAL, which is what any API call may return. */
static inline bool fuzz_public(cn_status s)
{
    return s <= CN_EOF || (s >= CN_ERR_LOCKED && s <= CN_ERR_FILE_EXISTS) ||
           (s >= CN_ERR_MEMORY_LIMIT && s <= CN_ERR_ID_SPACE) || (s >= CN_ERR_CONFLICT && s <= CN_ERR_FOREIGN_TOKEN) ||
           (s >= CN_ERR_SYNTAX && s <= CN_ERR_FILE_ACCESS_DENIED) ||
           (s >= CN_ERR_HANDLE_CLOSED && s <= CN_ERR_NOT_ALLOWED) ||
           (s >= CN_ERR_IMPORT_CORRUPT && s <= CN_ERR_UNSUPPORTED_RDF12);
}

/* The error of a failed call names its status and carries a NUL-terminated message. */
static inline void fuzz_error_check(cn_status s, const cn_error *err)
{
    if (!fuzz_public(s)) fprintf(stderr, "error %u: %s\n", (unsigned)s, cn_error_message(err));
    FUZZ_CHECK(fuzz_public(s));
    if (s <= CN_EOF) return;
    FUZZ_CHECK(cn_error_code(err) == s);
    const char *message = cn_error_message(err);
    FUZZ_CHECK(message != nullptr && strlen(message) < sizeof(cn_error));
}

static inline cn_db fuzz_db(void)
{
    static cn_db database;
    static bool opened;
    if (!opened) {
        cn_open_options options = {.struct_size = sizeof options, .memory_limit = 128ull << 20, .threads = 2};
        FUZZ_CHECK(cn_open(nullptr, 0, &options, &database, nullptr) == CN_OK);
        opened = true;
    }
    return database;
}

/* Only the connections that the target keeps are open. */
static inline bool fuzz_only_conns(cn_db database, uint32_t conns)
{
    uint32_t counts[CN_KINDS];
    if (cn_db_open_handles(database, counts, CN_KINDS) != CN_OK) return false;
    for (uint32_t kind = CN_KIND_CONN; kind < CN_KINDS; kind++)
        if (counts[kind] != (kind == CN_KIND_CONN ? conns : 0)) return false;
    return true;
}

#endif
