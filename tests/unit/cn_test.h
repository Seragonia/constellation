/* Unit test registration: CN_TEST(id) { ... } defines a test; CN_CHECK fails it with the location. */
#ifndef CN_TEST_H
#define CN_TEST_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef void cn_test_fn(int *failed);
void cn_test_register(const char *id, cn_test_fn *run);
/* fn runs after each failed test, to undo what the failure left behind before the next test. */
void cn_test_after_failure(void (*fn)(void));
/* True when CN_TIMED is set, as in the b_ ctest entries: elapsed-time bounds are checked there only, so a busy machine
 * never fails a default run. */
bool cn_test_timed(void);

/* Process, file, time and thread helpers that work alike on every OS. Paths are UTF-8, "/" between components. */
enum { CN_TEST_PATH = 1024 };
/* The value of the environment variable name, "" when unset; value nullptr unsets it. */
const char *cn_test_env(const char *name);
void cn_test_set_env(const char *name, const char *value);
unsigned long cn_test_pid(void);
/* The calling thread's id, distinct from every other live thread's. */
uint64_t cn_test_thread_self(void);
/* Milliseconds of a clock that never goes back. */
uint64_t cn_test_ms(void);
/* Takes the engine's mark on this process the way another copy of the library would: 1 when this call took it, 0 when a
 * copy already holds it, -1 when the call failed. Dropping it gives back one that was taken. */
int cn_test_mark_take(void);
void cn_test_mark_drop(void);
void cn_test_sleep(uint32_t ms);
void cn_test_yield(void);
bool cn_test_remove(const char *path);
bool cn_test_mkdir(const char *path);
bool cn_test_rmdir(const char *path);
/* Denies this user new files and directories in dir, or with allow gives them back; one directory at a time. */
bool cn_test_dir_writable(const char *dir, bool allow);
bool cn_test_exists(const char *path);
bool cn_test_is_dir(const char *path);
bool cn_test_cwd(char *out, size_t cap);
bool cn_test_chdir(const char *path);
/* Copies the file at from to a new file at to; false when to exists. */
bool cn_test_copy(const char *from, const char *to);
/* The entries of dir whose names start with prefix, "." and ".." aside: directories when dirs, else every other kind.
 * The name of the last one found goes to last when last is not nullptr. */
uint32_t cn_test_entries(const char *dir, const char *prefix, bool dirs, char *last, size_t cap);
/* Removes the files of dir whose names start with prefix and end with suffix. */
void cn_test_remove_matching(const char *dir, const char *prefix, const char *suffix);
/* Runs this test binary on test id alone, with the environment as it is now, waiting up to wait_ms (UINT32_MAX waits
 * forever); a child still running then is killed. False when it could not start or was killed. *code is its exit
 * code, nonzero when it crashed; *pid is its process id when pid is not nullptr. A crashing child opens no dialog. */
bool cn_test_child_wait(const char *id, uint32_t wait_ms, uint32_t *code, unsigned long *pid);
/* Runs this test binary on test id alone with env set to value, to its end: its exit code, UINT32_MAX when it could
 * not start. */
uint32_t cn_test_child(const char *id, const char *env, const char *value);
/* Ends this process at once with code, below 256, as a crash would: nothing is closed or flushed. */
[[noreturn]] void cn_test_crash(uint32_t code);

typedef struct cn_test_thread cn_test_thread;
/* nullptr when the thread could not start. */
cn_test_thread *cn_test_thread_start(int (*fn)(void *), void *arg);
/* Waits up to ms (UINT32_MAX waits forever); true when the thread ended, which frees it and gives its result in
 * *result when result is not nullptr. */
bool cn_test_thread_wait(cn_test_thread *thread, uint32_t ms, int *result);

/* A flag threads wait on; once set it stays set. */
typedef struct cn_test_event cn_test_event;
cn_test_event *cn_test_event_new(void);
void cn_test_event_set(cn_test_event *event);
/* Waits up to ms (UINT32_MAX waits forever); whether it is set. */
bool cn_test_event_wait(cn_test_event *event, uint32_t ms);
void cn_test_event_free(cn_test_event *event);

#define CN_TEST(id)                                                                                                    \
    static void id(int *failed);                                                                                       \
    [[gnu::constructor]] static void id##_register(void)                                                               \
    {                                                                                                                  \
        cn_test_register(#id, id);                                                                                     \
    }                                                                                                                  \
    static void id(int *failed)

#define CN_CHECK(cond)                                                                                                 \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("  %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                        \
            *failed = 1;                                                                                               \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)

#endif
