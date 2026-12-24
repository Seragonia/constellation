/* Runs every registered test, or those whose id starts with argv[1]. */
#include "cn_test.h"

#include <stdlib.h>
#include <string.h>

enum { MAX_TESTS = 1024 };

static struct {
    const char *id;
    cn_test_fn *run;
} tests[MAX_TESTS];
static int test_count;
static void (*after_failure)(void);

void cn_test_after_failure(void (*fn)(void))
{
    after_failure = fn;
}

void cn_test_register(const char *id, cn_test_fn *run)
{
    if (test_count == MAX_TESTS) {
        printf("too many tests: raise MAX_TESTS\n");
        return;
    }
    tests[test_count].id = id;
    tests[test_count].run = run;
    test_count++;
}

bool cn_test_timed(void)
{
    return getenv("CN_TIMED") != nullptr;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0); // a crash keeps what was printed
    const char *prefix = argc > 1 ? argv[1] : "";
    int failures = 0;
    int run = 0;
    for (int i = 0; i < test_count; i++) {
        if (strncmp(tests[i].id, prefix, strlen(prefix)) != 0) continue;
        int failed = 0;
        tests[i].run(&failed);
        run++;
        if (failed) {
            printf("FAIL %s\n", tests[i].id);
            failures++;
            if (after_failure != nullptr) after_failure();
        }
    }
    printf("%d tests, %d failed\n", run, failures);
    return failures != 0;
}
