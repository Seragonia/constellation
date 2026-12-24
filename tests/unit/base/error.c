/* Status propagation and error filling. */
#include "cn_test.h"

#include "base.h"

static cn_status fail_with(cn_status code)
{
    return code;
}

static cn_status try_twice(cn_status first, int *reached)
{
    CN_TRY(fail_with(first));
    *reached = 1;
    CN_TRY(fail_with(CN_ERR_IO));
    return CN_OK;
}

CN_TEST(u_base_try)
{
    int reached = 0;
    CN_CHECK(try_twice(CN_WAIT, &reached) == CN_WAIT && reached == 0);
    CN_CHECK(try_twice(CN_OK, &reached) == CN_ERR_IO && reached == 1);
}

CN_TEST(u_base_error_set)
{
    struct base_error err;
    memset(&err, 0xAB, sizeof err);
    CN_CHECK(base_error_set(&err, CN_ERR_CORRUPT_PAGE, 7, "bad crc") == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(err.code == CN_ERR_CORRUPT_PAGE && err.detail == 7 && err.phase == 0 && err.os_error == 0);
    CN_CHECK(err.position == UINT64_MAX && err.token[0] == 0 && strcmp(err.message, "bad crc") == 0);
    CN_CHECK(base_error_set(nullptr, CN_ERR_IO, 0, "ignored") == CN_ERR_IO);
    CN_CHECK(base_error_set(&err, CN_ERR_BUSY, 0, nullptr) == CN_ERR_BUSY && err.message[0] == 0);
}

CN_TEST(u_base_error_cut)
{
    char long_message[500];
    memset(long_message, 'a', sizeof long_message);
    long_message[sizeof long_message - 1] = 0;
    struct base_error err;
    (void)base_error_set(&err, CN_ERR_SYNTAX, 0, long_message);
    CN_CHECK(strlen(err.message) == 402);
    // A two-byte character at bytes 401-402 must not be split.
    long_message[401] = (char)0xC3;
    long_message[402] = (char)0xA9;
    (void)base_error_set(&err, CN_ERR_SYNTAX, 0, long_message);
    CN_CHECK(strlen(err.message) == 401);
    // Nor one that the caller's own format cut in the middle of the message.
    (void)base_error_set(&err, CN_ERR_SYNTAX, 0, "key '\xC3\xA9\xE2\x82' twice\xFF");
    CN_CHECK(strcmp(err.message, "key '\xC3\xA9' twice") == 0);
}
