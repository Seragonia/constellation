/* Standard streams and the console, for the CLI. Console text is transferred as UTF-16 and everything else as bytes. */
#include "os_internal.h"

#include <stdlib.h>

enum { OS_CONSOLE_CHARS = 1024 };

static HANDLE os_std_handle(uint8_t stream)
{
    static const DWORD ids[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    CN_ASSERT(stream < 3);
    return GetStdHandle(ids[stream]);
}

static bool os_is_console(HANDLE handle)
{
    DWORD mode = 0;
    os_count(OS_CALL_OTHER);
    return GetConsoleMode(handle, &mode) != 0;
}

/* Writes UTF-8 to the console in chunks that never split a character. */
static cn_status os_console_write(HANDLE handle, const uint8_t *text, uint32_t len)
{
    wchar_t wide[OS_CONSOLE_CHARS];
    while (len > 0) {
        uint32_t piece = len < OS_CONSOLE_CHARS ? len : OS_CONSOLE_CHARS;
        while (piece < len && piece > 0 && (text[piece] & 0xC0) == 0x80) piece--;
        if (piece == 0) piece = len < OS_CONSOLE_CHARS ? len : OS_CONSOLE_CHARS;
        int chars = MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)piece, wide, OS_CONSOLE_CHARS);
        if (chars == 0) return CN_ERR_IO;
        for (DWORD at = 0; at < (DWORD)chars;) {
            DWORD put = 0;
            os_count(OS_CALL_WRITE);
            if (!WriteConsoleW(handle, wide + at, (DWORD)chars - at, &put, nullptr) || put == 0) return CN_ERR_IO;
            at += put;
        }
        text += piece;
        len -= piece;
    }
    return CN_OK;
}

cn_status os_std_write(uint8_t stream, const void *buf, uint32_t len)
{
    CN_ASSERT(stream == 1 || stream == 2);
    HANDLE handle = os_std_handle(stream);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return CN_ERR_IO;
    if (os_is_console(handle)) return os_console_write(handle, buf, len);
    const uint8_t *bytes = buf;
    while (len > 0) {
        DWORD put = 0;
        os_count(OS_CALL_WRITE);
        if (!WriteFile(handle, bytes, len, &put, nullptr)) return os_io_status(GetLastError());
        if (put == 0) return CN_ERR_IO; // a success that moved nothing leaves no error code to classify
        bytes += put;
        len -= put;
    }
    return CN_OK;
}

cn_status os_std_read(void *buf, uint32_t cap, uint32_t *n)
{
    *n = 0;
    HANDLE handle = os_std_handle(0);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return CN_ERR_IO;
    if (os_is_console(handle)) {
        // There are at most 3 UTF-8 bytes per UTF-16 unit, so the converted text always fits in cap. One unit is kept
        // back for the low half of a surrogate pair, so a chunk never ends inside a character.
        wchar_t wide[OS_CONSOLE_CHARS];
        DWORD want = cap / 3 < OS_CONSOLE_CHARS ? cap / 3 : OS_CONSOLE_CHARS;
        DWORD got = 0, low = 0;
        if (want < 2) return CN_ERR_ARGUMENT;
        os_count(OS_CALL_READ);
        if (!ReadConsoleW(handle, wide, want - 1, &got, nullptr)) return CN_ERR_IO;
        if (got > 0 && IS_HIGH_SURROGATE(wide[got - 1])) {
            os_count(OS_CALL_READ);
            if (!ReadConsoleW(handle, wide + got, 1, &low, nullptr)) return CN_ERR_IO;
            got += low;
        }
        if (got == 0 || wide[0] == 0x1A) return CN_OK; // Ctrl+Z ends console input
        int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, (int)got, buf, (int)(cap < INT32_MAX ? cap : INT32_MAX),
                                        nullptr, nullptr);
        if (bytes == 0) return CN_ERR_IO;
        *n = (uint32_t)bytes;
        return CN_OK;
    }
    DWORD got = 0;
    os_count(OS_CALL_READ);
    if (!ReadFile(handle, buf, cap, &got, nullptr)) {
        DWORD err = GetLastError();
        if (err != ERROR_BROKEN_PIPE) return os_io_status(err);
    }
    *n = got;
    return CN_OK;
}

bool os_std_is_terminal(uint8_t stream)
{
    return os_is_console(os_std_handle(stream));
}

static void os_term_restore(void)
{
    SetConsoleMode(os_std_handle(0), os_state.term_modes[0]);
    SetConsoleMode(os_std_handle(1), os_state.term_modes[1]);
}

static BOOL WINAPI os_term_signal(DWORD event)
{
    (void)event;
    os_term_restore();
    return FALSE; // the default handler still ends the process
}

static BOOL CALLBACK os_term_save(PINIT_ONCE once, PVOID param, PVOID *context)
{
    (void)once;
    (void)param;
    (void)context;
    return GetConsoleMode(os_std_handle(0), &os_state.term_modes[0]) &&
           GetConsoleMode(os_std_handle(1), &os_state.term_modes[1]) && atexit(os_term_restore) == 0 &&
           SetConsoleCtrlHandler(os_term_signal, TRUE);
}

cn_status os_term_raw(bool enabled)
{
    if (!os_std_is_terminal(0) || !os_std_is_terminal(1)) return CN_ERR_UNSUPPORTED;
    os_count(OS_CALL_OTHER);
    if (!InitOnceExecuteOnce(&os_state.term_once, os_term_save, nullptr, nullptr)) return CN_ERR_IO;
    DWORD input = os_state.term_modes[0], output = os_state.term_modes[1];
    if (enabled) {
        input = (input & ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) |
                ENABLE_VIRTUAL_TERMINAL_INPUT;
        output |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    }
    os_count(OS_CALL_OTHER);
    if (!SetConsoleMode(os_std_handle(0), input) || !SetConsoleMode(os_std_handle(1), output)) return CN_ERR_IO;
    return CN_OK;
}

uint32_t os_term_columns(void)
{
    CONSOLE_SCREEN_BUFFER_INFO info;
    os_count(OS_CALL_OTHER);
    if (!GetConsoleScreenBufferInfo(os_std_handle(1), &info)) return 0;
    return (uint32_t)(info.srWindow.Right - info.srWindow.Left + 1);
}

static _Atomic uint32_t *os_cli_interrupts;

static BOOL WINAPI os_cli_ctrl(DWORD event)
{
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    atomic_fetch_add_explicit(os_cli_interrupts, 1, memory_order_release);
    return TRUE;
}

cn_status os_cli_init(_Atomic uint32_t *interrupts)
{
    os_cli_interrupts = interrupts;
    os_count(OS_CALL_OTHER);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    os_count(OS_CALL_OTHER);
    return SetConsoleCtrlHandler(os_cli_ctrl, TRUE) ? CN_OK : CN_ERR_IO;
}

cn_status os_state_dir(char *out, uint32_t cap)
{
    if (cap == 0) return CN_ERR_ARGUMENT;
    out[0] = 0;
    static const wchar_t leaf[] = L"\\constellation";
    wchar_t path[MAX_PATH];
    os_count(OS_CALL_OTHER);
    DWORD chars = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (chars == 0 || chars + sizeof(leaf) / sizeof(leaf[0]) > MAX_PATH) return CN_ERR_NOT_FOUND;
    wmemcpy(path + chars, leaf, sizeof(leaf) / sizeof(leaf[0]));
    os_count(OS_CALL_OTHER);
    if (!CreateDirectoryW(path, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return CN_ERR_IO;
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, out,
                                    (int)(cap < INT32_MAX ? cap : INT32_MAX), nullptr, nullptr);
    if (bytes > 0) return CN_OK;
    out[0] = 0;
    return CN_ERR_ARGUMENT;
}
