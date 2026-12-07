/* Unit test registration: CN_TEST(id) { ... } defines a test; CN_CHECK fails it with the location. */
#ifndef CN_TEST_H
#define CN_TEST_H

#include <stdio.h>

typedef void cn_test_fn(int *failed);
void cn_test_register(const char *id, cn_test_fn *run);
/* fn runs after each failed test, to undo what the failure left behind before the next test. */
void cn_test_after_failure(void (*fn)(void));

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
