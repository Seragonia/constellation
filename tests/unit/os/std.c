/* Standard streams through pipes, and the terminal calls off a console. */
#include "os_test.h"

CN_TEST(u_os_std)
{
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
}
