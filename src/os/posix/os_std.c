/* Standard streams and the terminal, for the CLI. Everything crosses as bytes. */
#include "os_internal.h"

#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>

static struct termios os_term_modes; /* stdin's terminal modes before raw mode */

cn_status os_std_write(uint8_t stream, const void *buf, uint32_t len)
{
    CN_ASSERT(stream == 1 || stream == 2);
    const uint8_t *bytes = buf;
    while (len > 0) {
        os_count(OS_CALL_WRITE);
        ssize_t put = write(stream, bytes, len);
        if (put < 0 && errno == EINTR) continue;
        if (put < 0) return os_io_status(errno);
        if (put == 0) return CN_ERR_IO;
        bytes += put;
        len -= (uint32_t)put;
    }
    return CN_OK;
}

cn_status os_std_read(void *buf, uint32_t cap, uint32_t *n)
{
    *n = 0;
    for (;;) {
        os_count(OS_CALL_READ);
        ssize_t got = read(0, buf, cap);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) return os_io_status(errno);
        *n = (uint32_t)got;
        return CN_OK;
    }
}

bool os_std_is_terminal(uint8_t stream)
{
    CN_ASSERT(stream < 3);
    os_count(OS_CALL_OTHER);
    return isatty(stream) == 1;
}

static void os_term_restore(void)
{
    (void)tcsetattr(0, TCSANOW, &os_term_modes);
}

static void os_term_signal(int signal)
{
    os_term_restore();
    // The default action still ends the process, as the Windows control handler leaves it to.
    struct sigaction fallback = {.sa_handler = SIG_DFL};
    sigaction(signal, &fallback, nullptr);
    raise(signal);
}

static void os_term_save(void)
{
    os_state.term_saved = tcgetattr(0, &os_term_modes) == 0 && atexit(os_term_restore) == 0;
    if (!os_state.term_saved) return;
    struct sigaction restore = {.sa_handler = os_term_signal};
    sigemptyset(&restore.sa_mask);
    static const int ends[] = {SIGTERM, SIGHUP, SIGQUIT};
    for (size_t i = 0; i < sizeof ends / sizeof ends[0]; i++) sigaction(ends[i], &restore, nullptr);
}

cn_status os_term_raw(bool enabled)
{
    if (!os_std_is_terminal(0) || !os_std_is_terminal(1)) return CN_ERR_UNSUPPORTED;
    os_count(OS_CALL_OTHER);
    pthread_once(&os_state.term_once, os_term_save);
    if (!os_state.term_saved) return CN_ERR_IO;
    struct termios modes = os_term_modes;
    if (enabled) {
        // Keys arrive one at a time and unechoed; Ctrl+C arrives as a key, as with processed input off on Windows.
        modes.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
        modes.c_iflag &= ~(tcflag_t)(IXON | ICRNL);
        modes.c_cc[VMIN] = 1;
        modes.c_cc[VTIME] = 0;
    }
    os_count(OS_CALL_OTHER);
    if (tcsetattr(0, TCSANOW, &modes) != 0) return CN_ERR_IO;
    return CN_OK;
}

uint32_t os_term_columns(void)
{
    struct winsize size;
    os_count(OS_CALL_OTHER);
    return ioctl(1, TIOCGWINSZ, &size) == 0 ? size.ws_col : 0;
}

static _Atomic uint32_t *os_cli_interrupts;

static void os_cli_interrupt(int signal)
{
    (void)signal;
    atomic_fetch_add_explicit(os_cli_interrupts, 1, memory_order_release);
}

cn_status os_cli_init(_Atomic uint32_t *interrupts)
{
    os_cli_interrupts = interrupts;
    // A closed pipe is an error from the write, never a signal.
    struct sigaction ignore = {.sa_handler = SIG_IGN};
    sigemptyset(&ignore.sa_mask);
    struct sigaction count = {.sa_handler = os_cli_interrupt, .sa_flags = SA_RESTART};
    sigemptyset(&count.sa_mask);
    os_count(OS_CALL_OTHER);
    if (sigaction(SIGPIPE, &ignore, nullptr) != 0 || sigaction(SIGINT, &count, nullptr) != 0) return CN_ERR_IO;
    return CN_OK;
}

/* $XDG_STATE_HOME/constellation, else ~/.local/state/constellation on Linux; ~/Library/Application
 * Support/constellation on macOS. Each missing directory is created, owner only. */
cn_status os_state_dir(char *out, uint32_t cap)
{
    if (cap == 0) return CN_ERR_ARGUMENT;
    out[0] = 0;
    const char *home = getenv("HOME");
#ifdef __APPLE__
    const char *base = home, *rest = "/Library/Application Support/constellation";
#else
    const char *state = getenv("XDG_STATE_HOME");
    bool xdg = state != nullptr && state[0] == '/';
    const char *base = xdg ? state : home, *rest = xdg ? "/constellation" : "/.local/state/constellation";
#endif
    if (base == nullptr || base[0] != '/') return CN_ERR_NOT_FOUND;
    size_t base_len = strlen(base), rest_len = strlen(rest);
    if (base_len + rest_len + 1 > cap) return CN_ERR_ARGUMENT;
    memcpy(out, base, base_len);
    memcpy(out + base_len, rest, rest_len + 1);
    for (size_t at = base_len + 1; at <= base_len + rest_len; at++) {
        if (out[at] != '/' && out[at] != 0) continue;
        char kept = out[at];
        out[at] = 0;
        os_count(OS_CALL_OTHER);
        bool made = mkdir(out, 0700) == 0 || errno == EEXIST;
        out[at] = kept;
        if (!made) {
            out[0] = 0;
            return CN_ERR_IO;
        }
    }
    return CN_OK;
}
