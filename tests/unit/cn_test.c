/* Runs every registered test, or those whose id starts with argv[1]. */
#include "cn_test.h"

#include <string.h>

enum { MAX_TESTS = 1024 };

static struct {
    const char *id;
    cn_test_fn *fn;
} tests[MAX_TESTS];
static int test_count;

void cn_test_register(const char *id, cn_test_fn *fn)
{
    if (test_count == MAX_TESTS) {
        printf("too many tests: raise MAX_TESTS\n");
        return;
    }
    tests[test_count].id = id;
    tests[test_count].fn = fn;
    test_count++;
}

int main(int argc, char **argv)
{
    const char *prefix = argc > 1 ? argv[1] : "";
    int failures = 0;
    int run = 0;
    for (int i = 0; i < test_count; i++) {
        if (strncmp(tests[i].id, prefix, strlen(prefix)) != 0) continue;
        int failed = 0;
        tests[i].fn(&failed);
        run++;
        if (failed) {
            printf("FAIL %s\n", tests[i].id);
            failures++;
        }
    }
    printf("%d tests, %d failed\n", run, failures);
    return failures != 0;
}
