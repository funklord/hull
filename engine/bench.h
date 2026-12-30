/*
 * bench.h -- what a (benchmark ...) machine ran under, looked at as it
 * starts and as it ends, and said on the run's stderr (project.md section
 * 4.10, A benchmark's conditions): its CPUs, their node, their frequency
 * and its governor, how often the hardware throttled them, and how many
 * interrupts landed on them, so that a result carries what it was measured
 * under and a run that was disturbed says so.
 */
#ifndef HULL_BENCH_H
#define HULL_BENCH_H

#include <stddef.h>

typedef struct {
	char               cpus[256];     /* the machine's CPUs, a cpuset list */
	char               mems[64];      /* its memory's NUMA nodes, "" for any */
	char               governor[32];  /* its CPUs' cpufreq governor, "mixed", or "" */
	unsigned           mhz_low;       /* its CPUs' frequencies now, lowest and */
	unsigned           mhz_high;      /* highest, 0 where cpufreq says none */
	unsigned           mhz_most;      /* the most cpufreq lets them run at */
	unsigned long long throttled;     /* thermal throttles of their cores, summed */
	unsigned long long interrupts;    /* interrupts taken on them, /proc/interrupts */
	int                idle_held;     /* every idle state with a latency off on them */
	unsigned           irqs_open;     /* interrupts whose affinity still names them */
	unsigned           counters;      /* counters read, two a CPU; 0: not counted */
	unsigned long long instructions;  /* retired on its CPUs by its cgroup, summed */
	unsigned long long cycles;        /* the cycles it ran them in */
	double             load;          /* the host's load average over a minute */
	double             when;          /* CLOCK_MONOTONIC, in seconds */
} hull_bench_look;

/* The conditions of the machine whose cgroup is `cgroup`, now. */
void hull_bench_seen(const char *cgroup, hull_bench_look *out);

/* What `fds`, `count` of them, counted -- instructions and cycles in
 * pairs, as hull_hold_count opens them -- into `out`. */
void hull_bench_count(hull_bench_look *out, const int *fds, unsigned count);

/* A line for the run's stderr, ending in a newline: as it starts where
 * `after` is NULL, else what changed between them, or that this is not
 * known where `before` was never looked at, all zeros, as a kept machine's
 * is under the core that took it back. Its length. */
size_t hull_bench_said(const hull_bench_look *before, const hull_bench_look *after, char *out,
                       size_t cap);

#endif
