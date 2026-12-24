/* The CLI's memory over a real runtime: the chains of slabs in which the CLI keeps values, bump allocation, and the
 * slabs that its account grows beyond the initial grant. The CLI enables its account before the first open. Files live
 * under out/api_scratch and are deleted. */
#include "engine_test.h"

#include "api_cli.h"

#include <stdlib.h>

enum : uint64_t { CLI_TEST_BYTES = 3u << 20, CLI_TEST_SLABS = 100 };

CN_TEST(u_api_cli_chain)
{
    static const uint64_t sizes[] = {1, 7, 4099, 65537, 70001};
    char path[CN_TEST_PATH];
    cn_db database;
    struct cli_chain chain = {0};
    uint8_t *source = malloc(CLI_TEST_BYTES);
    uint8_t *slabs[CLI_TEST_SLABS];
    void *object = nullptr;
    CN_CHECK(source != nullptr);
    for (uint64_t i = 0; i < CLI_TEST_BYTES; i++) source[i] = (uint8_t)(i * 7 + i / 65536);
    api_runtime_cli_enable();
    scratch_path(path, sizeof path, "cli_chain");
    CN_CHECK(cn_cli_slab_get(&slabs[0]) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(db_open_at(path, &database) == CN_OK);

    for (uint64_t at = 0, k = 0; at < CLI_TEST_BYTES; k++) {
        uint64_t n = CLI_TEST_BYTES - at < sizes[k % 5] ? CLI_TEST_BYTES - at : sizes[k % 5];
        CN_CHECK(cli_chain_append(&chain, source + at, n) == CN_OK);
        at += n;
    }
    CN_CHECK(chain.len == CLI_TEST_BYTES);
    for (uint64_t at = 0; at < CLI_TEST_BYTES;) {
        const uint8_t *piece = nullptr;
        uint32_t n = cli_chain_at(&chain, at, &piece);
        CN_CHECK(n > 0 && memcmp(piece, source + at, n) == 0);
        at += n;
    }

    // Bump objects are 8-byte aligned, keep their bytes, and all go back with a reset.
    for (uint32_t i = 0; i < 5000; i++) {
        uint32_t n = i % 97 + 1;
        CN_CHECK(cn_cli_alloc(n, &object) == CN_OK);
        CN_CHECK(((uintptr_t)object & 7) == 0);
        memset(object, (int)(i & 0xff), n);
    }
    CN_CHECK(cn_cli_alloc(CLI_SLAB_PAYLOAD + 1, &object) == CN_ERR_ARGUMENT);
    cn_cli_reset();

    // The account grows past its initial grant and gives every slab back.
    for (uint32_t i = 0; i < CLI_TEST_SLABS; i++) CN_CHECK(cn_cli_slab_get(&slabs[i]) == CN_OK);
    for (uint32_t i = 0; i < CLI_TEST_SLABS; i++) cn_cli_slab_put(slabs[i]);
    cli_chain_free(&chain);
    CN_CHECK(chain.first == nullptr && chain.len == 0);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_cli_slab_get(&slabs[0]) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_test_remove(path));
    free(source);
}

/* The CLI's account grows while a connection is open, as it does in the program. */
CN_TEST(u_api_cli_grow_connected)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint8_t *slabs[CLI_TEST_SLABS];
    api_runtime_cli_enable();
    scratch_path(path, sizeof path, "cli_grow_connected");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    for (uint32_t i = 0; i < CLI_TEST_SLABS; i++) CN_CHECK(cn_cli_slab_get(&slabs[i]) == CN_OK);
    for (uint32_t i = 0; i < CLI_TEST_SLABS; i++) cn_cli_slab_put(slabs[i]);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
