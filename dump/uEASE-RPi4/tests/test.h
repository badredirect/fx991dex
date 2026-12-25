/* Tiny test framework: CHECK records failures and keeps going. */
#ifndef UEASE_TEST_H
#define UEASE_TEST_H

#include <stdio.h>

extern int test_failures;
extern int test_checks;

#define CHECK(cond)                                                                    \
	do {                                                                           \
		test_checks++;                                                         \
		if (!(cond)) {                                                         \
			test_failures++;                                               \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                      \
	} while (0)

#define CHECK_EQ(a, b)                                                                 \
	do {                                                                           \
		long long _a = (long long)(a), _b = (long long)(b);                    \
		test_checks++;                                                         \
		if (_a != _b) {                                                        \
			test_failures++;                                               \
			fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = 0x%llX, %s = 0x%llX\n", \
				__FILE__, __LINE__, #a, _a, #b, _b);                   \
		}                                                                      \
	} while (0)

typedef void (*test_fn)(void);
struct test_case {
	const char *name;
	test_fn fn;
};

#endif
