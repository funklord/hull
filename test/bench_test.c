/*
 * bench_test.c -- what a (benchmark ...) machine's report says
 * (engine/bench.h): of a machine whose start was never looked at, and of
 * two looked at at once. It writes $BUILD_DIR/test/bench/N, a cgroup's
 * cpuset files, and removes them.
 */
#include "bench.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

/* A machine's cgroup and what its look says of CPUs that do not change. */
typedef struct looker {
	char            cgroup[512];
	hull_bench_look alone;
	unsigned        wrong;
} looker;

#define LOOKS 12u

static int same(const hull_bench_look *a, const hull_bench_look *b)
{
	return strcmp(a->cpus, b->cpus) == 0 && a->irqs_open == b->irqs_open && a->mhz_most == b->mhz_most;
}

static void *look(void *arg)
{
	looker *l = arg;

	for (unsigned i = 0u; i < LOOKS; i++) {
		hull_bench_look now;

		hull_bench_seen(l->cgroup, &now);
		l->wrong += !same(&now, &l->alone);
	}
	return NULL;
}

/* Two machines looked at at once, one on CPU 0 and the other on every other:
 * each has its own CPUs' interrupts, not a mixture. */
static void test_two(void)
{
	const char *build = getenv("BUILD_DIR");
	long        cpus = sysconf(_SC_NPROCESSORS_ONLN);
	looker      two[2];
	pthread_t   threads[2];
	char        path[2048];
	char        said[200];
	int         steady = 1;

	if (build == NULL || cpus < 2) {
		printf("bench: two at once not tried: %s\n", build == NULL ? "BUILD_DIR names no directory" : "one CPU");
		return;
	}
	memset(two, 0, sizeof two);
	snprintf(path, sizeof path, "%.400s/test/bench", build);
	mkdir(path, 0755);
	for (unsigned i = 0u; i < 2u; i++) {
		FILE *out;

		snprintf(two[i].cgroup, sizeof two[i].cgroup, "%.400s/test/bench/%u", build, i);
		mkdir(two[i].cgroup, 0755);
		snprintf(path, sizeof path, "%s/cpuset.cpus.effective", two[i].cgroup);
		if ((out = fopen(path, "w")) == NULL) {
			check("a cgroup's file made", 0, path);
			return;
		}
		if (i == 0u)
			fprintf(out, "0\n");
		else
			fprintf(out, "1-%ld\n", cpus - 1);
		fclose(out);
		hull_bench_seen(two[i].cgroup, &two[i].alone);
	}
	for (unsigned i = 0u; i < 2u; i++)
		if (pthread_create(&threads[i], NULL, look, &two[i]) != 0) {
			check("a thread started", 0, "");
			exit(1);
		}
	for (unsigned i = 0u; i < 2u; i++)
		pthread_join(threads[i], NULL);
	/* An interrupt rerouted meanwhile, or a CPU gone, is the host's doing. */
	for (unsigned i = 0u; i < 2u; i++) {
		hull_bench_look after;

		hull_bench_seen(two[i].cgroup, &after);
		steady = steady && same(&after, &two[i].alone);
		snprintf(path, sizeof path, "%s/cpuset.cpus.effective", two[i].cgroup);
		unlink(path);
		rmdir(two[i].cgroup);
	}
	snprintf(path, sizeof path, "%.400s/test/bench", build);
	rmdir(path);
	if (!steady) {
		printf("bench: two at once not judged: the host's interrupts were rerouted meanwhile\n");
		return;
	}
	snprintf(said, sizeof said, "%u and %u of %u looks were another's", two[0].wrong, two[1].wrong, LOOKS);
	check("two looked at at once each see their own CPUs", two[0].wrong == 0u && two[1].wrong == 0u, said);
}

int main(void)
{
	test_adopted();
	test_two();
	printf("bench: %u cases, %u failed\n", cases, failures);
	return failures != 0u;
}
