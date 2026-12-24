#include <stdio.h>
#include <string.h>

#include "api_test.h"

/* The other copy's mark is held until its process ends, so the second copy runs in a child whose mark dies with it. */
CN_TEST(u_api_two_copies)
{
    if (strcmp(cn_test_env("CN_API_CHILD"), "1") != 0) {
        CN_CHECK(cn_test_child("u_api_two_copies", "CN_API_CHILD", "1") == 0);
        return;
    }
    CN_CHECK(cn_test_mark_take() == 1);
    cn_error error;
    cn_open_options options = api_test_options();
    cn_db database = {0};
    CN_CHECK(cn_open(nullptr, 0, &options, &database, &error) == CN_ERR_RUNTIME_MISMATCH);
    CN_CHECK(strcmp(cn_error_message(&error), "another copy of the engine runs in this process") == 0);
    CN_CHECK(database.v == 0 && api_test_runtime() == nullptr && api_double.engines_open == 0);
    // Nothing is left of the refused start: the next open is refused in the same way.
    CN_CHECK(cn_open(nullptr, 0, &options, &database, nullptr) == CN_ERR_RUNTIME_MISMATCH);
    CN_CHECK(api_test_runtime() == nullptr);
    cn_test_mark_drop();
}

/* The end of the runtime gives the mark back: a copy loaded after this one's last close opens like a first copy. */
CN_TEST(u_api_mark_released)
{
    cn_open_options options = api_test_options();
    cn_db database = {0};
    CN_CHECK(cn_open(nullptr, 0, &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_test_mark_take() == 0);
    CN_CHECK(cn_close(database) == CN_OK && api_test_runtime() == nullptr);
    CN_CHECK(cn_test_mark_take() == 1);
    cn_test_mark_drop();
}
