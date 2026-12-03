#include <stddef.h>

#include "api_test.h"

/* The C11 and C++17 builds of the headers are the targets api_header_c11 and api_header_cxx17; this pins the layout
 * every binding and caller depends on. */
CN_TEST(u_api_header_c11_cxx17)
{
    static_assert(sizeof(cn_value) == 48 && offsetof(cn_value, u) == 8);
    static_assert(sizeof(cn_event) == 64 && sizeof(cn_error) == 792 && alignof(cn_error) == 8);
    static_assert(sizeof(cn_open_options) == 96 && offsetof(cn_open_options, durability) == 92);
    static_assert(sizeof(cn_recovery_info) == 64 && sizeof(struct cn_db_health) == 32);
    static_assert(sizeof(struct cn_progress) == 64 && sizeof(cn_summary) == 120 && sizeof(cn_commit_info) == 72);
    static_assert(sizeof(struct cn_memory_stats) == 184);
    CN_CHECK(sizeof(cn_db) == 8 && sizeof(cn_value_reader) == 8);
}
