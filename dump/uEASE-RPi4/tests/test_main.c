#include <string.h>

#include "test.h"

int test_failures;
int test_checks;

#define T(name) void name(void);
#include "test_list.h"
#undef T

static const struct test_case cases[] = {
#define T(name) { #name, name },
#include "test_list.h"
#undef T
};

int main(int argc, char **argv)
{
	int ran = 0;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		if (argc > 1 && !strstr(cases[i].name, argv[1]))
			continue;
		int before = test_failures;
		cases[i].fn();
		ran++;
		printf("%-40s %s\n", cases[i].name, test_failures == before ? "ok" : "FAIL");
	}
	printf("\n%d tests, %d checks, %d failures\n", ran, test_checks, test_failures);
	return test_failures ? 1 : 0;
}
