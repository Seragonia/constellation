#include <stdio.h>
#include <string.h>

#include "cli.h"
#include "cn_test.h"
#include "os.h"

/* Feeds keys and returns the last event. */
static uint32_t keys(struct cli_edit *edit, const char *bytes)
{
    uint32_t event = CLI_EDIT_MORE;
    for (const char *p = bytes; *p != 0; p++) event = cli_edit_key(edit, (uint8_t)*p);
    return event;
}

static bool line_is(const struct cli_edit *edit, const char *want, uint32_t cursor)
{
    return edit->len == strlen(want) && memcmp(edit->line, want, edit->len) == 0 && edit->cursor == cursor;
}

CN_TEST(u_cli_line_edit)
{
    uint8_t buf[64];
    struct cli_edit edit;
    cli_edit_init(&edit, buf, sizeof buf);
    CN_CHECK(keys(&edit, "abc") == CLI_EDIT_MORE && line_is(&edit, "abc", 3));
    CN_CHECK(keys(&edit, "\x1b[DX") == CLI_EDIT_MORE && line_is(&edit, "abXc", 3));
    CN_CHECK(keys(&edit, "\x7f") == CLI_EDIT_MORE && line_is(&edit, "abc", 2));
    CN_CHECK(keys(&edit, "\x01") == CLI_EDIT_MORE && line_is(&edit, "abc", 0));
    CN_CHECK(keys(&edit, "\x1b[3~") == CLI_EDIT_MORE && line_is(&edit, "bc", 0));
    CN_CHECK(keys(&edit, "\x1b[F\x1b[D\x0b") == CLI_EDIT_MORE && line_is(&edit, "b", 1));
    CN_CHECK(keys(&edit, "\x15") == CLI_EDIT_MORE && line_is(&edit, "", 0));
    // A two-byte character moves and deletes as one, and the drawing counts it as one column.
    CN_CHECK(keys(&edit, "x\xc3\xa9y\x1b[D\x1b[D") == CLI_EDIT_MORE && line_is(&edit, "x\xc3\xa9y", 1));
    uint8_t drawn[128];
    uint32_t n = cli_edit_draw(&edit, "cn> ", drawn);
    const char want[] = "\rcn> x\xc3\xa9y\x1b[K\x1b[2D";
    CN_CHECK(n == sizeof want - 1 && memcmp(drawn, want, n) == 0);
    CN_CHECK(keys(&edit, "\x04") == CLI_EDIT_MORE && line_is(&edit, "xy", 1));
    CN_CHECK(keys(&edit, "\x1b[A") == CLI_EDIT_UP && keys(&edit, "\x1bOB") == CLI_EDIT_DOWN);
    CN_CHECK(keys(&edit, "\r") == CLI_EDIT_LINE && line_is(&edit, "xy", 1));
    // Ctrl+C clears a line; at an empty line once clears, twice exits; another key between resets it.
    CN_CHECK(keys(&edit, "\x03") == CLI_EDIT_CLEARED && line_is(&edit, "", 0));
    CN_CHECK(keys(&edit, "\x03") == CLI_EDIT_CLEARED);
    CN_CHECK(keys(&edit, "\x1b[C\x03") == CLI_EDIT_CLEARED);
    CN_CHECK(keys(&edit, "\x03") == CLI_EDIT_EXIT);
    CN_CHECK(keys(&edit, "\x04") == CLI_EDIT_EOF);
    // A full buffer is passed on as a piece once its last character is whole.
    cli_edit_set(&edit, nullptr, 0);
    uint32_t event = CLI_EDIT_MORE, typed = 0;
    while (event == CLI_EDIT_MORE && typed < 100) event = cli_edit_key(&edit, (uint8_t)"\xc3\xa9"[typed++ % 2]);
    CN_CHECK(event == CLI_EDIT_FULL && edit.len == 62 && edit.len + 4 > edit.cap);
}

CN_TEST(u_cli_history_private)
{
    static struct cli_history history;
    (void)remove("history"); // an earlier run's file
    CN_CHECK(cli_history_open(&history, ".") == CN_OK);
    CN_CHECK(cli_history_older(&history, UINT32_MAX) == 0);
    static char text[CLI_HISTORY_ENTRY_MAX + 2];
    for (uint32_t i = 0; i < 1002; i++) {
        int k = snprintf(text, sizeof text, "RETURN %u;", i);
        CN_CHECK(cli_history_add(&history, (const uint8_t *)text, (uint32_t)k) == CN_OK);
    }
    memset(text, 'a', sizeof text);
    CN_CHECK(cli_history_add(&history, (const uint8_t *)text, CLI_HISTORY_ENTRY_MAX + 1) == CN_OK); // not kept
    CN_CHECK(cli_history_add(&history, (const uint8_t *)text, CLI_HISTORY_ENTRY_MAX) == CN_OK);
    cli_history_close(&history);

    // Reopened: the ring kept the newest 1,000 entries in a file of a fixed size.
    os_file *file = nullptr;
    uint64_t size = 0;
    CN_CHECK(os_file_open("history", OS_READ, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_size(file, &size) == CN_OK && size == (uint64_t)CLI_HISTORY_SLOTS * CLI_HISTORY_SLOT);
    os_file_close(file);
    CN_CHECK(cli_history_open(&history, ".") == CN_OK);
    uint32_t seq = cli_history_older(&history, UINT32_MAX), len = 0;
    CN_CHECK(cli_history_read(&history, seq, &len) == CN_OK && len == CLI_HISTORY_ENTRY_MAX);
    seq = cli_history_older(&history, seq);
    CN_CHECK(cli_history_read(&history, seq, &len) == CN_OK && len == 12 &&
             memcmp(history.slot + 8, "RETURN 1001;", 12) == 0);
    uint32_t count = 1;
    for (uint32_t s = seq; (s = cli_history_older(&history, s)) != 0;) count++;
    CN_CHECK(count == CLI_HISTORY_SLOTS - 1);
    CN_CHECK(cli_history_newer(&history, seq) == cli_history_older(&history, UINT32_MAX));
    cli_history_close(&history);
    (void)remove("history");
}
