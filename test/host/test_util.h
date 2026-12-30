#pragma once

#include <stdio.h>

static int g_fail_count;

#define EXPECT(condition)                                                     \
    do {                                                                      \
        if (!(condition)) {                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,          \
                    #condition);                                              \
            g_fail_count++;                                                   \
        }                                                                     \
    } while (0)

static inline int test_summary(const char *name)
{
    if (g_fail_count == 0) {
        printf("PASS  %s\n", name);
        return 0;
    }
    printf("FAIL  %s (%d failure%s)\n", name, g_fail_count,
           g_fail_count == 1 ? "" : "s");
    return 1;
}
