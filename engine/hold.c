/*
 * hold.c -- a benchmark's CPUs held quiet while it runs (hold.h).
 *
 * A cpuset partition keeps every other process off a machine's CPUs, and
 * leaves two things that still move its results. Idle states: a CPU with
 * nothing to do sleeps, the deeper the longer, and the machine's next wake
 * pays the state's exit latency, 200 us for C6 on the test hosts' Xeons;
 * so each state with any latency is disabled on those CPUs alone, the
 * shallow POLL left. Interrupts: the kernel routes a device's where its
 * affinity says, by default anywhere; each whose affinity names one of
 * those CPUs is given the same less them, where something is left and the
 * kernel lets it move (a managed queue's refuses, said). Both are the
 * host's, so root's.
 *
 * The frequency is not held: on the HP servers here pcc-cpufreq asks the
 * firmware, which turbos above what is set (3333 MHz read with 2933 set,
 * 2026-12-23), so the clock moves with how many of the socket's cores are
 * busy, and a time from a quieted machine still does; its counted cycles
 * and instructions (B3) do not.
 *
 * Two benchmarks may run at once on CPUs of their own: an interrupt is
 * recorded by the first that moves it, as it was before either, and put
 * back once neither stands; an idle state is a CPU's, which one has.
 *
 * The state file holds what was changed, a line each, with the cgroup it
 * was changed for:
 *   idle CGROUP CPU STATE    cpuN/cpuidle/stateK/disable set, it was 0
 *   irq CGROUP N LIST        /proc/irq/N/smp_affinity_list, LIST before
 *   perf CGROUP DIR          DIR made in cgroup v1's perf_event hierarchy
 *                            for CGROUP's processes, as below
 *
 * Counting a cgroup needs its perf_event controller, which a host that
 * keeps the v1 hierarchies beside v2 -- elogind's, the ml350's -- binds
 * to v1 alone, so a v2 cgroup cannot be counted there (ENOENT). There the
 * machine's processes are moved into a cgroup of their own in v1's
 * perf_event hierarchy, the children they fork after following them, and
 * that is counted; it goes once the machine's v2 cgroup has.
 */

#define _GNU_SOURCE

#include "hold.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/perf_event.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_CPUS    4096u
#define MAX_RECORDS 4096u

static int write_file(const char *path, const char *text)
{
	int     fd = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, text, strlen(text));
	close(fd);
	return n == (ssize_t)strlen(text) ? 0 : -1;
}

/* The first line of a small file into `out`, or "". */
static void read_line(const char *path, char *out, size_t cap)
{
	int     fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	ssize_t n = fd < 0 ? -1 : read(fd, out, cap - 1u);

	if (fd >= 0)
		close(fd);
	out[n > 0 ? (size_t)n : 0u] = '\0';
	out[strcspn(out, "\n")] = '\0';
}

/* A cpu list into `set`, a byte a CPU: how many it names, -1 if not one. */
static int cpu_list(const char *text, unsigned char *set)
{
	int count = 0;

	while (*text != '\0') {
		char         *end;
		unsigned long from = strtoul(text, &end, 10);
		unsigned long to = from;

		if (end == text || from >= MAX_CPUS)
			return -1;
		if (*end == '-') {
			to = strtoul(end + 1, &end, 10);
			if (to < from || to >= MAX_CPUS)
				return -1;
		}
		for (unsigned long c = from; c <= to; c++, count++)
			set[c] = 1u;
		if (*end == ',')
			end++;
		else if (*end != '\0')
			return -1;
		text = end;
	}
	return count;
}

/* `set` as a cpu list into `out`. */
static void cpu_text(const unsigned char *set, char *out, size_t cap)
{
	size_t at = 0u;

	out[0] = '\0';
	for (unsigned c = 0u; c < MAX_CPUS && at + 8u < cap; c++)
		if (set[c])
			at += (size_t)snprintf(out + at, cap - at, "%s%u", at != 0u ? "," : "", c);
}

/* The state file, locked, open for appending and reading: its fd, or -1. */
static int open_state(void)
{
	int fd = open(HULL_HOLD_STATE, O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);

	if (fd >= 0 && flock(fd, LOCK_EX) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

const char *hull_hold_on(const char *cgroup)
{
	static unsigned char mine[MAX_CPUS];
	static char          note[400];
	char                 path[4400];
	char                 text[8192];
	unsigned             idle = 0u;
	unsigned             moved = 0u;
	unsigned             kept = 0u;
	FILE                *state;
	int                  fd;

	note[0] = '\0';
	memset(mine, 0, sizeof mine);
	if (strchr(cgroup, ' ') != NULL || strchr(cgroup, '\n') != NULL)
		return "a cgroup's path with a space in it is not held";
	snprintf(path, sizeof path, "%s/cpuset.cpus.exclusive", cgroup);
	read_line(path, text, sizeof text);
	if (cpu_list(text, mine) <= 0)
		return "the machine's cgroup names no CPUs of its own to hold";
	if ((fd = open_state()) < 0 || (state = fdopen(fd, "a")) == NULL) {
		if (fd >= 0)
			close(fd);
		snprintf(note, sizeof note, "%s could not be opened, so nothing was held: %s", HULL_HOLD_STATE,
		         strerror(errno));
		return note;
	}
	/* Each idle state with a wake's latency, off on these CPUs. */
	for (unsigned c = 0u; c < MAX_CPUS; c++) {
		if (!mine[c])
			continue;
		for (unsigned k = 0u; k < 16u; k++) {
			snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/latency", c, k);
			read_line(path, text, sizeof text);
			if (text[0] == '\0')
				break;
			if (strtoul(text, NULL, 10) == 0ul)
				continue;
			snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/disable", c, k);
			read_line(path, text, sizeof text);
			if (strcmp(text, "0") != 0 || write_file(path, "1") != 0)
				continue;
			fprintf(state, "idle %s %u %u\n", cgroup, c, k);
			fflush(state);
			idle++;
		}
	}
	/* Each interrupt that may land on them, routed to the rest; one
	 * already recorded, by a benchmark that stands, moved but not again
	 * recorded, its first record being what it was before them all. */
	{
		static unsigned char recorded[8192];
		char                 line[8600];
		FILE                *in = fopen(HULL_HOLD_STATE, "re");
		unsigned             n;

		memset(recorded, 0, sizeof recorded);
		while (in != NULL && fgets(line, sizeof line, in) != NULL)
			if (sscanf(line, "irq %*s %u", &n) == 1 && n < 8192u)
				recorded[n] = 1u;
		if (in != NULL)
			fclose(in);
		for (unsigned irq = 0u; irq < 8192u; irq++) {
			static unsigned char now[MAX_CPUS];
			char                 was[8192];
			int                  touches = 0;
			int                  left = 0;

			snprintf(path, sizeof path, "/proc/irq/%u/smp_affinity_list", irq);
			read_line(path, was, sizeof was);
			if (was[0] == '\0')
				continue;
			memset(now, 0, sizeof now);
			if (cpu_list(was, now) <= 0)
				continue;
			for (unsigned c = 0u; c < MAX_CPUS; c++) {
				if (now[c] && mine[c]) {
					touches = 1;
					now[c] = 0u;
				} else if (now[c])
					left = 1;
			}
			if (!touches)
				continue;
			cpu_text(now, text, sizeof text);
			if (!left || write_file(path, text) != 0) {
				kept++;
				continue;
			}
			if (!recorded[irq]) {
				fprintf(state, "irq %s %u %s\n", cgroup, irq, was);
				fflush(state);
			}
			moved++;
		}
	}
	fclose(state);
	if (idle == 0u || kept != 0u)
		snprintf(note, sizeof note, "held %u idle states off its CPUs and moved %u interrupts off them; "
		         "%u interrupts the kernel would not move, or that had nowhere else to go, stay", idle, moved,
		         kept);
	return note[0] != '\0' ? note : NULL;
}

#define PERF_V1 "/sys/fs/cgroup/perf_event"

/* `cgroup`'s processes moved into a perf_event cgroup of their own in
 * v1's hierarchy, recorded in the state file: that cgroup's path into
 * `out`, 0; or -1 where there is no such hierarchy or it cannot be made. */
static int perf_v1(const char *cgroup, char *out, size_t cap)
{
	char        path[8800];
	char        pid[32];
	const char *leaf = strrchr(cgroup, '/');
	FILE       *procs;
	FILE       *state;
	int         fd;
	int         moved = 0;

	snprintf(path, sizeof path, "%s/cgroup.procs", PERF_V1);
	if (leaf == NULL || access(path, F_OK) != 0)
		return -1;
	snprintf(out, cap, "%s/%s", PERF_V1, leaf + 1);
	if (mkdir(out, 0755) != 0 && errno != EEXIST)
		return -1;
	if ((fd = open_state()) >= 0 && (state = fdopen(fd, "a")) != NULL) {
		fprintf(state, "perf %s %s\n", cgroup, out);
		fclose(state);
	} else if (fd >= 0)
		close(fd);
	snprintf(path, sizeof path, "%s/cgroup.procs", cgroup);
	if ((procs = fopen(path, "re")) == NULL)
		return -1;
	snprintf(path, sizeof path, "%s/cgroup.procs", out);
	while (fgets(pid, sizeof pid, procs) != NULL) {
		pid[strcspn(pid, "\n")] = '\0';
		if (pid[0] != '\0' && write_file(path, pid) == 0)
			moved++;
	}
	fclose(procs);
	return moved > 0 ? 0 : -1;
}

unsigned hull_hold_count(const char *cgroup, int *fds, unsigned cap)
{
	char     counted[4400];
	int      tried_v1 = 0;

	static unsigned char mine[MAX_CPUS];
	char                 path[4400];
	char                 text[8192];
	unsigned             n = 0u;
	int                  group;

	memset(mine, 0, sizeof mine);
	snprintf(path, sizeof path, "%s/cpuset.cpus.exclusive", cgroup);
	read_line(path, text, sizeof text);
	snprintf(counted, sizeof counted, "%s", cgroup);
again:
	if (cpu_list(text, mine) <= 0 || (group = open(counted, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return 0u;
	for (unsigned c = 0u; c < MAX_CPUS && n + 2u <= cap; c++) {
		static const unsigned long long kinds[2] = { PERF_COUNT_HW_INSTRUCTIONS, PERF_COUNT_HW_CPU_CYCLES };
		int                             pair[2];

		if (!mine[c])
			continue;
		for (unsigned k = 0u; k < 2u; k++) {
			struct perf_event_attr attr;

			memset(&attr, 0, sizeof attr);
			attr.size   = sizeof attr;
			attr.type   = PERF_TYPE_HARDWARE;
			attr.config = kinds[k];
			pair[k] = (int)syscall(SYS_perf_event_open, &attr, group, (int)c, -1,
			                       PERF_FLAG_PID_CGROUP | PERF_FLAG_FD_CLOEXEC);
		}
		if (pair[0] < 0 || pair[1] < 0) {
			int why = errno;

			/* No PMU here, a vm's under TCG: nothing counted rather than
			 * half. No perf_event controller on v2: v1's, once. */
			for (unsigned k = 0u; k < 2u; k++)
				if (pair[k] >= 0)
					close(pair[k]);
			for (unsigned i = 0u; i < n; i++)
				close(fds[i]);
			close(group);
			n = 0u;
			if (why == ENOENT && !tried_v1) {
				tried_v1 = 1;
				if (perf_v1(cgroup, counted, sizeof counted) == 0)
					goto again;
			}
			return 0u;
		}
		fds[n++] = pair[0];
		fds[n++] = pair[1];
	}
	close(group);
	return n;
}

/* Whether `cgroup` is still a partition, so its hold stands. */
static int standing(const char *cgroup)
{
	char path[4400];
	char text[64];

	snprintf(path, sizeof path, "%s/cpuset.cpus.partition", cgroup);
	read_line(path, text, sizeof text);
	return strncmp(text, "root", 4u) == 0 || strncmp(text, "isolated", 8u) == 0;
}

void hull_hold_off(void)
{
	char   *line = NULL;
	size_t  cap = 0u;
	char   *keep = NULL;
	size_t  kept = 0u;
	FILE   *in;
	int     fd = open_state();

	if (fd < 0 || (in = fdopen(dup(fd), "r")) == NULL) {
		if (fd >= 0)
			close(fd);
		return;
	}
	/* Interrupts go back once no benchmark stands, any of them. */
	int any = 0;

	while (getline(&line, &cap, in) > 0) {
		char cgroup[4200];

		if (sscanf(line, "%*s %4199s", cgroup) == 1 && standing(cgroup))
			any = 1;
	}
	rewind(in);
	while (getline(&line, &cap, in) > 0) {
		char     cgroup[4200];
		char     list[8192];
		char     path[200];
		unsigned a;
		unsigned b;

		if (sscanf(line, "idle %4199s %u %u", cgroup, &a, &b) == 3 && !standing(cgroup)) {
			snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/disable", a, b);
			(void)write_file(path, "0");
		} else if (sscanf(line, "perf %4199s %8191s", cgroup, list) == 2 && !standing(cgroup)) {
			/* Its processes gone with the machine's v2 cgroup: empty. */
			if (strncmp(list, PERF_V1 "/", strlen(PERF_V1) + 1u) == 0 && strstr(list, "/..") == NULL)
				(void)rmdir(list);
		} else if (!any && sscanf(line, "irq %4199s %u %8191s", cgroup, &a, list) == 3) {
			snprintf(path, sizeof path, "/proc/irq/%u/smp_affinity_list", a);
			(void)write_file(path, list);
		} else {
			/* Its cgroup stands: kept for when it has gone. */
			size_t n = strlen(line);
			char  *more = realloc(keep, kept + n + 1u);

			if (more == NULL)
				continue;
			keep = more;
			memcpy(keep + kept, line, n + 1u);
			kept += n;
		}
	}
	fclose(in);
	free(line);
	if (kept == 0u)
		(void)unlink(HULL_HOLD_STATE);
	else if (ftruncate(fd, 0) == 0)
		(void)!write(fd, keep, kept);
	free(keep);
	close(fd);
}
