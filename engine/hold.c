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
 * The state file holds what is changed, a line each, written before the
 * change (held_state.h), with the cgroup it is changed for:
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

#include "held_state.h"
#include "hold.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_CPUS    4096u

#define PERF_V1 HULL_HELD_ROOT "/sys/fs/cgroup/perf_event"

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

/* Whether `cgroup` is still a partition, so its hold stands. Only a cgroup
 * that is gone, or says it is none, does not: one that cannot be read is
 * taken to stand, its hold kept for a later caller who can. */
static int standing(const char *cgroup)
{
	char    path[4400];
	char    text[64];
	ssize_t n;
	int     fd;

	snprintf(path, sizeof path, "%s/cpuset.cpus.partition", cgroup);
	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return errno != ENOENT && errno != ENOTDIR;
	n = read(fd, text, sizeof text - 1u);
	if (n < 0) {
		int gone = errno == ENODEV;

		close(fd);
		return !gone;
	}
	close(fd);
	text[n] = '\0';
	return held_partition(text);
}

/* Whether what a record names may be forgotten once `written` was written
 * back: done, or the thing itself gone. */
static int put_back(int written)
{
	return written == 0 || errno == ENOENT || errno == ENODEV;
}

/* What is held in the state file `fd` for cgroups that are gone, put back:
 * the records of the rest, and of what would not go back, into `keep`,
 * malloc'd, `kept` long. 0, or -1 with nothing touched. */
static int restore(int fd, char **keep, size_t *kept)
{
	struct stat st;
	char       *text;
	char       *line;
	char       *save = NULL;
	size_t      had = 0u;
	int         any = 0;

	*keep = NULL;
	*kept = 0u;
	if (fstat(fd, &st) != 0 || st.st_size < 0 || (text = malloc((size_t)st.st_size + 1u)) == NULL)
		return -1;
	/* Copied, the lines read being cut up. */
	if ((*keep = malloc((size_t)st.st_size + 2u)) == NULL)
		goto failed;
	while (had < (size_t)st.st_size) {
		ssize_t n = pread(fd, text + had, (size_t)st.st_size - had, (off_t)had);

		if (n <= 0)
			goto failed;
		had += (size_t)n;
	}
	text[had] = '\0';
	/* Interrupts go back once no benchmark stands, any of them. */
	for (const char *at = text; *at != '\0' && !any; at += strcspn(at, "\n"), at += *at == '\n') {
		char cgroup[4200];

		if (sscanf(at, "%*s %4199s", cgroup) == 1 && standing(cgroup))
			any = 1;
	}
	for (line = strtok_r(text, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
		char     cgroup[4200];
		char     list[8192];
		char     path[200];
		unsigned a;
		unsigned b;
		int      done = 0;

		if (sscanf(line, "idle %4199s %u %u", cgroup, &a, &b) == 3) {
			snprintf(path, sizeof path, HULL_HELD_ROOT "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/disable", a, b);
			done = !standing(cgroup) && put_back(held_write(path, "0"));
		} else if (sscanf(line, "perf %4199s %8191s", cgroup, list) == 2) {
			/* Its processes gone with the machine's v2 cgroup: empty. */
			if (strncmp(list, PERF_V1 "/", strlen(PERF_V1) + 1u) != 0 || strstr(list, "/..") != NULL)
				done = 1;
			else
				done = !standing(cgroup) && put_back(rmdir(list));
		} else if (sscanf(line, "irq %4199s %u %8191s", cgroup, &a, list) == 3) {
			snprintf(path, sizeof path, HULL_HELD_ROOT "/proc/irq/%u/smp_affinity_list", a);
			done = !any && put_back(held_write(path, list));
		}
		if (!done) {
			size_t n = strlen(line);

			memcpy(*keep + *kept, line, n);
			(*keep)[*kept + n] = '\n';
			*kept += n + 1u;
		}
	}
	free(text);
	return 0;
failed:
	free(text);
	free(*keep);
	*keep = NULL;
	return -1;
}

/* The state file, locked, what it holds for cgroups that are gone put back
 * first: a machine whose core died asked nobody to, and what it left on
 * these CPUs would be taken for the owner's, then put back under this one.
 * Its fd, or -1 with errno. */
static int open_state(void)
{
	char       *keep = NULL;
	size_t      kept = 0u;
	struct stat st;
	int         fd = held_open(HULL_HOLD_STATE, 1);

	/* Here in place, not by a new file: the lock is kept for the changes. */
	if (fd >= 0 && restore(fd, &keep, &kept) == 0 && fstat(fd, &st) == 0 && (size_t)st.st_size != kept &&
	    ftruncate(fd, 0) == 0 && kept != 0u && write(fd, keep, kept) != (ssize_t)kept) {
		close(fd);
		fd = -1;
		errno = ENOSPC;
	}
	free(keep);
	return fd;
}

const char *hull_hold_on(const char *cgroup, const char *cpus)
{
	static unsigned char mine[MAX_CPUS];
	static char          note[400];
	char                 path[4400];
	char                 text[8192];
	unsigned             idle = 0u;
	unsigned             moved = 0u;
	unsigned             kept = 0u;
	char                 line[8600];
	off_t                at;
	int                  fd;

	note[0] = '\0';
	memset(mine, 0, sizeof mine);
	if (strchr(cgroup, ' ') != NULL || strchr(cgroup, '\n') != NULL)
		return "a cgroup's path with a space in it is not held";
	if (cpu_list(cpus, mine) <= 0)
		return "the machine's cgroup names no CPUs of its own to hold";
	if ((fd = open_state()) < 0) {
		snprintf(note, sizeof note, "%s could not be opened, so nothing was held: %s", HULL_HOLD_STATE,
		         strerror(errno));
		return note;
	}
	/* Each idle state with a wake's latency, off on these CPUs. */
	for (unsigned c = 0u; c < MAX_CPUS; c++) {
		if (!mine[c])
			continue;
		for (unsigned k = 0u; k < 16u; k++) {
			snprintf(path, sizeof path, HULL_HELD_ROOT "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/latency", c, k);
			read_line(path, text, sizeof text);
			if (text[0] == '\0')
				break;
			if (strtoul(text, NULL, 10) == 0ul)
				continue;
			snprintf(path, sizeof path, HULL_HELD_ROOT "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/disable", c, k);
			read_line(path, text, sizeof text);
			if (strcmp(text, "0") != 0)
				continue;
			snprintf(line, sizeof line, "idle %s %u %u\n", cgroup, c, k);
			if ((at = held_record(fd, line)) < 0)
				continue;
			if (held_write(path, "1") != 0) {
				held_forget(fd, at);
				continue;
			}
			idle++;
		}
	}
	/* Each interrupt that may land on them, routed to the rest; one
	 * already recorded, by a benchmark that stands, moved but not again
	 * recorded, its first record being what it was before them all. */
	{
		static unsigned char recorded[8192];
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

			snprintf(path, sizeof path, HULL_HELD_ROOT "/proc/irq/%u/smp_affinity_list", irq);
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
			if (!left) {
				kept++;
				continue;
			}
			at = -1;
			if (!recorded[irq]) {
				snprintf(line, sizeof line, "irq %s %u %s\n", cgroup, irq, was);
				if ((at = held_record(fd, line)) < 0) {
					kept++;
					continue;
				}
			}
			if (held_write(path, text) != 0) {
				if (at >= 0)
					held_forget(fd, at);
				kept++;
				continue;
			}
			moved++;
		}
	}
	close(fd);
	if (idle == 0u || kept != 0u)
		snprintf(note, sizeof note, "held %u idle states off its CPUs and moved %u interrupts off them; "
		         "%u interrupts the kernel would not move, or that had nowhere else to go, stay", idle, moved,
		         kept);
	return note[0] != '\0' ? note : NULL;
}

/* `cgroup`'s processes moved into a perf_event cgroup of their own in
 * v1's hierarchy, recorded in the state file: that cgroup's path into
 * `out`, 0; or -1 where there is no such hierarchy or it cannot be made. */
static int perf_v1(const char *cgroup, char *out, size_t cap)
{
	char        path[8800];
	char        pid[32];
	const char *leaf = strrchr(cgroup, '/');
	FILE       *procs;
	char        line[9000];
	int         fd;
	int         moved = 0;

	snprintf(path, sizeof path, "%s/cgroup.procs", PERF_V1);
	if (leaf == NULL || access(path, F_OK) != 0)
		return -1;
	snprintf(out, cap, "%s/%s", PERF_V1, leaf + 1);
	if ((fd = open_state()) < 0)
		return -1;
	snprintf(line, sizeof line, "perf %s %s\n", cgroup, out);
	if (held_record(fd, line) < 0 || (mkdir(out, 0755) != 0 && errno != EEXIST)) {
		close(fd);
		return -1;
	}
	close(fd);
	snprintf(path, sizeof path, "%s/cgroup.procs", cgroup);
	if ((procs = fopen(path, "re")) == NULL)
		return -1;
	snprintf(path, sizeof path, "%s/cgroup.procs", out);
	while (fgets(pid, sizeof pid, procs) != NULL) {
		pid[strcspn(pid, "\n")] = '\0';
		if (pid[0] != '\0' && held_write(path, pid) == 0)
			moved++;
	}
	fclose(procs);
	return moved > 0 ? 0 : -1;
}

unsigned hull_hold_count(const char *cgroup, const char *cpus, int *fds, unsigned cap)
{
	char     counted[4400];
	int      tried_v1 = 0;

	static unsigned char mine[MAX_CPUS];
	unsigned             n = 0u;
	int                  named;
	int                  group;

	memset(mine, 0, sizeof mine);
	/* All of its CPUs or none: some of them would read as the whole. */
	if ((named = cpu_list(cpus, mine)) <= 0 || (unsigned)named > cap / 2u)
		return 0u;
	snprintf(counted, sizeof counted, "%s", cgroup);
again:
	if ((group = open(counted, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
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

void hull_hold_off(void)
{
	char  *keep = NULL;
	size_t kept = 0u;
	int    fd = held_open(HULL_HOLD_STATE, 0);

	if (fd < 0)
		return;
	if (restore(fd, &keep, &kept) != 0) {
		close(fd);
		return;
	}
	held_replace(HULL_HOLD_STATE, fd, keep, kept);
	free(keep);
}
