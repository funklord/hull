/*
 * bench_test.c -- what a (benchmark ...) machine's report says
 * (engine/bench.h): of a machine whose start was never looked at.
 */
#include "bench.h"

#include <stdio.h>
#include <string.h>

static unsigned cases;
static unsigned failures;

static void check(const char *what, int held, const char *said)
{
	cases++;
	if (!held) {
		failures++;
		printf("bench: %s: failed: %s\n", what, said);
	}
}

/* A kept machine taken back by another core: its look at the start went
 * with the core that made it, and the kernel's counts since the host's
 * boot are no report of the run's. */
static void test_adopted(void)
{
	hull_bench_look before;
	hull_bench_look after;
	char            said[600];

	memset(&before, 0, sizeof before);
	memset(&after, 0, sizeof after);
	after.when       = 17213.0;
	after.interrupts = 30409381ull;
	after.throttled  = 4ull;
	(void)hull_bench_said(&before, &after, said, sizeof said);
	check("a start never looked at is said", strstr(said, "is not known") != NULL, said);
	check("and the host's counts are not given for it", strstr(said, "interrupts") == NULL &&
	      strstr(said, "THROTTLED") == NULL, said);

	before.when       = 17200.0;
	before.interrupts = 30409081ull;
	before.throttled  = 4ull;
	(void)hull_bench_said(&before, &after, said, sizeof said);
	check("a run looked at both ends is reported", strstr(said, "over 13.0 s its CPUs took 300 interrupts") != NULL &&
	      strstr(said, "THROTTLED") == NULL, said);
	after.throttled = 5ull;
	(void)hull_bench_said(&before, &after, said, sizeof said);
	check("and its throttling", strstr(said, "throttled 1 times") != NULL &&
	      strstr(said, "THROTTLED") != NULL, said);
}

int main(void)
{
	test_adopted();
	printf("bench: %u cases, %u failed\n", cases, failures);
	return failures != 0u;
}
