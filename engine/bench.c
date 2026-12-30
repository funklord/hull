/*
 * bench.c -- what a (benchmark ...) machine ran under (bench.h). Every
 * value is read from what the kernel shows any user; a file it does not
 * have leaves its value unknown, said as such, never guessed.
 */
#define _GNU_SOURCE
#include "bench.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_CPUS 4096

/* The first line of `path`, or "" where there is none. */
static void first_line(const char *path, char *out, size_t cap)
{
	FILE *in = fopen(path, "re");

	out[0] = '\0';
	if (in == NULL)
		return;
	if (fgets(out, (int)cap, in) == NULL)
		out[0] = '\0';
	fclose(in);
	out[strcspn(out, "\n")] = '\0';
}

/* A cpuset list into `set`, one byte a CPU: how many it names. */
static unsigned cpu_list(const char *text, unsigned char *set)
{
	unsigned count = 0u;

	while (*text != '\0') {
		char         *end;
		unsigned long from = strtoul(text, &end, 10);
		unsigned long to = from;

		if (end == text || from >= MAX_CPUS)
			break;
		if (*end == '-')
			to = strtoul(end + 1, &end, 10);
		for (unsigned long c = from; c <= to && c < MAX_CPUS; c++, count++)
			set[c] = 1u;
		text = *end == ',' ? end + 1 : end;
		if (*end != ',')
			break;
	}
	return count;
}

/* Interrupts taken on the CPUs of `set`, every line of /proc/interrupts
 * summed over their columns, whose header names the CPU of each. */
static unsigned long long interrupts_on(const unsigned char *set)
{
	unsigned        column[MAX_CPUS];
	unsigned        columns = 0u;
	unsigned long long sum = 0ull;
	char            line[65536];
	FILE           *in = fopen("/proc/interrupts", "re");

	if (in == NULL || fgets(line, sizeof line, in) == NULL) {
		if (in != NULL)
			fclose(in);
		return 0ull;
	}
	for (char *at = strstr(line, "CPU"); at != NULL && columns < MAX_CPUS; at = strstr(at + 3, "CPU"))
		column[columns++] = (unsigned)strtoul(at + 3, NULL, 10);
	while (fgets(line, sizeof line, in) != NULL) {
		char *at = strchr(line, ':');

		if (at == NULL)
			continue;
		at++;
		for (unsigned i = 0u; i < columns; i++) {
			char               *end;
			unsigned long long  n = strtoull(at, &end, 10);

			if (end == at)
				break;  /* a line with fewer columns, ERR or MIS */
			if (column[i] < MAX_CPUS && set[column[i]])
				sum += n;
			at = end;
		}
	}
	fclose(in);
	return sum;
}

void hull_bench_seen(const char *cgroup, hull_bench_look *out)
{
	/* On the stack, as every table here: each machine's thread looks at
	 * its own CPUs, and two may at once. */
	unsigned char        set[MAX_CPUS];
	char                 path[4400];
	char                 text[256];
	struct timespec      now;

	memset(out, 0, sizeof *out);
	memset(set, 0, sizeof set);
	snprintf(path, sizeof path, "%s/cpuset.cpus.effective", cgroup);
	first_line(path, out->cpus, sizeof out->cpus);
	snprintf(path, sizeof path, "%s/cpuset.mems", cgroup);
	first_line(path, out->mems, sizeof out->mems);
	(void)cpu_list(out->cpus, set);
	for (unsigned c = 0u; c < MAX_CPUS; c++) {
		unsigned mhz;

		if (!set[c])
			continue;
		snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpufreq/scaling_cur_freq", c);
		first_line(path, text, sizeof text);
		if ((mhz = (unsigned)(strtoul(text, NULL, 10) / 1000ul)) != 0u) {
			if (out->mhz_low == 0u || mhz < out->mhz_low)
				out->mhz_low = mhz;
			if (mhz > out->mhz_high)
				out->mhz_high = mhz;
		}
		snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpufreq/scaling_max_freq", c);
		first_line(path, text, sizeof text);
		if ((mhz = (unsigned)(strtoul(text, NULL, 10) / 1000ul)) > out->mhz_most)
			out->mhz_most = mhz;
		snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpufreq/scaling_governor", c);
		first_line(path, text, sizeof text);
		if (out->governor[0] == '\0')
			snprintf(out->governor, sizeof out->governor, "%.31s", text);
		else if (strcmp(out->governor, text) != 0)
			snprintf(out->governor, sizeof out->governor, "mixed");
		snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/thermal_throttle/core_throttle_count", c);
		first_line(path, text, sizeof text);
		out->throttled += strtoull(text, NULL, 10);
	}
	out->interrupts = interrupts_on(set);
	/* What is held of them, as the kernel shows it: each idle state with a
	 * wake's latency off, and the interrupts that may still land there. */
	out->idle_held = out->cpus[0] != '\0';
	for (unsigned c = 0u; c < MAX_CPUS; c++)
		for (unsigned k = 0u; set[c] && k < 16u; k++) {
			snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/latency", c, k);
			first_line(path, text, sizeof text);
			if (text[0] == '\0')
				break;
			if (strtoul(text, NULL, 10) == 0ul)
				continue;
			snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/disable", c, k);
			first_line(path, text, sizeof text);
			if (strcmp(text, "1") != 0)
				out->idle_held = 0;
		}
	for (unsigned irq = 0u; irq < 8192u; irq++) {
		unsigned char        on[MAX_CPUS];
		char                 list[8192];

		snprintf(path, sizeof path, "/proc/irq/%u/smp_affinity_list", irq);
		first_line(path, list, sizeof list);
		if (list[0] == '\0')
			continue;
		memset(on, 0, sizeof on);
		(void)cpu_list(list, on);
		for (unsigned c = 0u; c < MAX_CPUS; c++)
			if (on[c] && set[c]) {
				out->irqs_open++;
				break;
			}
	}
	first_line("/proc/loadavg", text, sizeof text);
	out->load = strtod(text, NULL);
	clock_gettime(CLOCK_MONOTONIC, &now);
	out->when = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

void hull_bench_count(hull_bench_look *out, const int *fds, unsigned count)
{
	out->counters = 0u;
	out->instructions = 0ull;
	out->cycles = 0ull;
	for (unsigned i = 0u; i + 1u < count; i += 2u) {
		unsigned long long value[2];

		if (fds[i] < 0 || fds[i + 1u] < 0 ||
		    read(fds[i], &value[0], sizeof value[0]) != (ssize_t)sizeof value[0] ||
		    read(fds[i + 1u], &value[1], sizeof value[1]) != (ssize_t)sizeof value[1])
			continue;
		out->instructions += value[0];
		out->cycles += value[1];
		out->counters += 2u;
	}
}

size_t hull_bench_said(const hull_bench_look *before, const hull_bench_look *after, char *out,
                       size_t cap)
{
	int n;

	if (after == NULL)
		n = snprintf(out, cap, "hull: benchmark: CPUs %s alone, memory from node %s, kept and not "
		             "swapped; deep idle %s, %u interrupts may land on them; %u-%u MHz now, at most %u, "
		             "governor %s; host load %.2f\n",
		             before->cpus[0] != '\0' ? before->cpus : "unknown",
		             before->mems[0] != '\0' ? before->mems : "any",
		             before->idle_held ? "held off" : "not held off", before->irqs_open, before->mhz_low,
		             before->mhz_high, before->mhz_most,
		             before->governor[0] != '\0' ? before->governor : "none", before->load);
	else if (before->when == 0.0)
		n = snprintf(out, cap, "hull: benchmark: it started under a core that has gone, so what its CPUs met "
		             "meanwhile is not known; host load %.2f\n", after->load);
	else {
		double seconds = after->when - before->when;

		char counted[160];

		/* Instructions and cycles, which neither the clock nor the host's
		 * load moves, where root counted them. */
		if (after->counters != 0u && after->counters == before->counters)
			snprintf(counted, sizeof counted, "; counted %llu instructions in %llu cycles",
			         after->instructions - before->instructions, after->cycles - before->cycles);
		else
			snprintf(counted, sizeof counted, "; not counted");
		n = snprintf(out, cap, "hull: benchmark: over %.1f s its CPUs took %llu interrupts (%.0f a "
		             "second), were throttled %llu times, ran at %u-%u MHz at the end%s; host load %.2f%s\n",
		             seconds, after->interrupts - before->interrupts,
		             seconds > 0.0 ? (double)(after->interrupts - before->interrupts) / seconds : 0.0,
		             after->throttled - before->throttled, after->mhz_low, after->mhz_high, counted, after->load,
		             after->throttled != before->throttled ? ": THROTTLED, the result is not comparable" : "");
	}
	return n < 0 ? 0u : (size_t)n >= cap ? cap - 1u : (size_t)n;
}
