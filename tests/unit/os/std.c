/* Standard streams through pipes, and the terminal calls off a console. */
#include "os_test.h"

/* In a child with its own console: types text into it and reads it back in chunks of cap bytes. */
static uint32_t console_round_trip(void)
{
    HANDLE input = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
    if (input == INVALID_HANDLE_VALUE) return 10;
    SetStdHandle(STD_INPUT_HANDLE, input);
    // Raw input, as the line editor reads it: each call returns what was typed, up to the units asked for.
    if (!SetConsoleMode(input, 0)) return 13;
    // Two characters outside the BMP, each a surrogate pair, placed so a 9-byte chunk could end inside the first.
    static const wchar_t typed[] = L"ab\xD83D\xDE00"
                                   L"a\xD83D\xDE00\r";
    INPUT_RECORD records[sizeof(typed) / sizeof(typed[0]) - 1];
    for (uint32_t i = 0; i < sizeof(records) / sizeof(records[0]); i++)
        records[i] = (INPUT_RECORD){.EventType = KEY_EVENT,
                                    .Event.KeyEvent = {.bKeyDown = TRUE,
                                                       .wRepeatCount = 1,
                                                       .wVirtualKeyCode = typed[i] == L'\r' ? VK_RETURN : 0,
                                                       .uChar.UnicodeChar = typed[i]}};
    DWORD written = 0;
    if (!WriteConsoleInputW(input, records, sizeof(records) / sizeof(records[0]), &written)) return 11;
    static const char expected[] = "ab\xF0\x9F\x98\x80"
                                   "a\xF0\x9F\x98\x80\r";
    char got[64];
    uint32_t used = 0, n = 0;
    while (used + 9 <= sizeof(got) && os_std_read(got + used, 9, &n) == CN_OK && n > 0) {
        used += n;
        if (got[used - 1] == '\r') break;
    }
    return used == sizeof(expected) - 1 && memcmp(got, expected, used) == 0 ? 0 : 12;
}

CN_TEST(u_os_std)
{
    if (strcmp(os_test_mode(), "console") == 0) ExitProcess(console_round_trip());
    // Console input arrives in whole characters, also where a chunk boundary falls inside a surrogate pair.
    CN_CHECK(os_test_child("u_os_std", "console", "") == 0);
    HANDLE read_end = nullptr, write_end = nullptr;
    CN_CHECK(CreatePipe(&read_end, &write_end, nullptr, 1 << 16));
    HANDLE saved_out = GetStdHandle(STD_OUTPUT_HANDLE), saved_in = GetStdHandle(STD_INPUT_HANDLE);
    const char text[] = "caf\xc3\xa9 \xe2\x9c\x93\n";
    SetStdHandle(STD_OUTPUT_HANDLE, write_end);
    cn_status written = os_std_write(1, text, sizeof(text) - 1);
    bool terminal = os_std_is_terminal(1);
    SetStdHandle(STD_OUTPUT_HANDLE, saved_out);
    CN_CHECK(written == CN_OK && !terminal);
    char got[64] = {0};
    DWORD n = 0;
    CN_CHECK(ReadFile(read_end, got, sizeof(got), &n, nullptr) && n == sizeof(text) - 1);
    CN_CHECK(memcmp(got, text, n) == 0);

    // Input: the bytes, then 0 bytes once the writer is gone.
    CN_CHECK(WriteFile(write_end, text, sizeof(text) - 1, &n, nullptr));
    CloseHandle(write_end);
    SetStdHandle(STD_INPUT_HANDLE, read_end);
    uint32_t first = 0, second = 1;
    cn_status read_first = os_std_read(got, sizeof(got), &first);
    cn_status read_second = os_std_read(got + first, sizeof(got) - first, &second);
    cn_status raw = os_term_raw(true);
    SetStdHandle(STD_INPUT_HANDLE, saved_in);
    CloseHandle(read_end);
    CN_CHECK(read_first == CN_OK && first == sizeof(text) - 1 && memcmp(got, text, first) == 0);
    CN_CHECK(read_second == CN_OK && second == 0);
    CN_CHECK(raw == CN_ERR_UNSUPPORTED);

    // A non-blocking pipe that is full takes nothing and reports success: an I/O error, never an endless loop.
    CN_CHECK(CreatePipe(&read_end, &write_end, nullptr, 4096));
    DWORD mode = PIPE_NOWAIT;
    CN_CHECK(SetNamedPipeHandleState(write_end, &mode, nullptr, nullptr));
    static char flood[1 << 18];
    memset(flood, 'x', sizeof(flood));
    SetStdHandle(STD_OUTPUT_HANDLE, write_end);
    written = os_std_write(1, flood, sizeof(flood));
    SetStdHandle(STD_OUTPUT_HANDLE, saved_out);
    CloseHandle(write_end);
    CloseHandle(read_end);
    CN_CHECK(written == CN_ERR_IO);
}
