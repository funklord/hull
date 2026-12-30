/*
 * cgroup.c -- the cgroups of hull's own an engine gives its machines below
 * the core's delegated one: limits, and what a machine is guaranteed (a
 * cpuset partition, memory.min); see cgroup.h. One core runs chroot and
 * qemu machines alike in one cgroup, so the engines share this, and its
 * lock.
 */

#define _GNU_SOURCE

#include "cgroup.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hold.h"
#include "iocost.h"
#include "rootmode.h"

/* The cgroup start_cgroup() made, and every one below it its init made,
 * deepest first; a cgroup goes by rmdir once nothing is in it, its
 * processes' going a moment behind their reaping, so each is tried a few
 * times. */
static void remove_tree(const char *path, unsigned depth)
{
	DIR           *list = depth < 16u ? opendir(path) : NULL;
	struct dirent *entry;

	while (list != NULL && (entry = readdir(list)) != NULL) {
		char below[4300];

		if (entry->d_type != DT_DIR || entry->d_name[0] == '.')
			continue;
		if ((size_t)snprintf(below, sizeof below, "%s/%s", path, entry->d_name) < sizeof below)
			remove_tree(below, depth + 1u);
	}
	if (list != NULL)
		closedir(list);
	for (int tries = 0; tries < 50 && rmdir(path) != 0 && errno == EBUSY; tries++) {
		struct timespec step = { 0, 20000000L };

		nanosleep(&step, NULL);
	}
}

/* `text` written to a cgroup's file in one write, as it takes them. */
int hull_cgroup_write(const char *dir, const char *file, const char *text)
{
	char path[4400];
	int  fd;
	int  saved;
	int  ok;

	if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, file) >= sizeof path ||
	    (fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return -1;
	ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	saved = errno;
	close(fd);
	errno = saved;
	return ok ? 0 : -1;
}

/* Whether a cgroup's file of words, cgroup.controllers or its
 * cgroup.subtree_control, has `word`. */
int hull_cgroup_has(const char *dir, const char *file, const char *word)
{
	char   path[4400];
	char   text[512] = "";
	char  *rest = text;
	char  *at;
	FILE  *in;

	if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, file) >= sizeof path ||
	    (in = fopen(path, "re")) == NULL)
		return 0;
	(void)!fgets(text, sizeof text, in);
	fclose(in);
	while ((at = strsep(&rest, " \n")) != NULL)
		if (strcmp(at, word) == 0)
			return 1;
	return 0;
}

/* Every process of cgroup `from` into `to`, again while more are forked
 * there: 0 once it holds none. */
int hull_cgroup_move(const char *from, const char *to)
{
	char path[4400];

	if ((size_t)snprintf(path, sizeof path, "%s/cgroup.procs", from) >= sizeof path)
		return -1;
	for (int pass = 0; pass < 50; pass++) {
		char  line[32];
		int   any = 0;
		FILE *in = fopen(path, "re");

		if (in == NULL)
			return -1;
		while (fgets(line, sizeof line, in) != NULL) {
			any = 1;
			line[strcspn(line, "\n")] = '\0';
			/* One that has ended since is no failure: it is gone from
			 * the next reading. */
			if (hull_cgroup_write(to, "cgroup.procs", line) != 0 && errno != ESRCH) {
				fclose(in);
				return -1;
			}
		}
		fclose(in);
		if (!any)
			return 0;
	}
	return -1;
}

/* Where the processes of a cgroup go while the machines below it have
 * limits: cgroup v2 gives its children controllers only while it holds no
 * process itself. */

pthread_mutex_t hull_cgroup_lock = PTHREAD_MUTEX_INITIALIZER;

/* A cgroup whose last machine has gone put back as it was found: its
 * children's controllers off, its processes in it again. Nothing where no
 * limits had moved them. */
void hull_cgroup_settle(const char *base)
{
	char           rest[4300];
	DIR           *list;
	struct dirent *entry;
	int            machines = 0;
	struct stat    st;

	if ((size_t)snprintf(rest, sizeof rest, "%s/" HULL_CGROUP_REST, base) >= sizeof rest ||
	    stat(rest, &st) != 0 || (list = opendir(base)) == NULL)
		return;
	while ((entry = readdir(list)) != NULL)
		machines |= strncmp(entry->d_name, "hull-", 5u) == 0 && isdigit((unsigned char)entry->d_name[5]);
	closedir(list);
	if (machines)
		return;
	if (hull_cgroup_has(base, "cgroup.subtree_control", "cpu"))
		hull_cgroup_write(base, "cgroup.subtree_control", "-cpu");
	if (hull_cgroup_has(base, "cgroup.subtree_control", "memory"))
		hull_cgroup_write(base, "cgroup.subtree_control", "-memory");
	if (hull_cgroup_has(base, "cgroup.subtree_control", "pids"))
		hull_cgroup_write(base, "cgroup.subtree_control", "-pids");
	if (hull_cgroup_has(base, "cgroup.subtree_control", "cpuset"))
		hull_cgroup_write(base, "cgroup.subtree_control", "-cpuset");
	if (hull_cgroup_has(base, "cgroup.subtree_control", "io"))
		hull_cgroup_write(base, "cgroup.subtree_control", "-io");
	if (hull_cgroup_move(rest, base) == 0)
		rmdir(rest);
}

/* The core's own cgroup where it is the user's to write -- delegated, as
 * systemd's Delegate= gives user@.service, pam_cgfs a login and a CI
 * runner may its jobs: 0 with its path in `base`, or -1. */
int hull_cgroup_own(char *base, size_t cap)
{
	char  line[4096];
	char  path[4400];
	char *leaf;
	FILE *file = fopen("/proc/self/cgroup", "re");
	int   found = 0;

	while (file != NULL && !found && fgets(line, sizeof line, file) != NULL)
		found = strncmp(line, "0::/", 4u) == 0;
	if (file != NULL)
		fclose(file);
	if (!found)
		return -1;
	line[strcspn(line, "\n")] = '\0';
	/* Moved aside by a machine's limits, this core or the shell it came
	 * from: the cgroup is the one above. */
	if ((leaf = strrchr(line, '/')) != NULL && strcmp(leaf, "/" HULL_CGROUP_REST) == 0)
		*leaf = '\0';
	if ((size_t)snprintf(base, cap, "/sys/fs/cgroup%s", strcmp(line + 3, "/") == 0 ? "" : line + 3) >= cap ||
	    access(base, W_OK) != 0 ||
	    (size_t)snprintf(path, sizeof path, "%s/cgroup.procs", base) >= sizeof path ||
	    access(path, W_OK) != 0)
		return -1;
	return 0;
}


/* --- guaranteed: CPUs of a machine's alone, memory kept -------------- */

#define MAX_CPUS 4096

typedef struct {
	unsigned char bit[MAX_CPUS / 8];
} cpu_set_bits;

static int cpu_has(const cpu_set_bits *set, unsigned cpu)
{
	return cpu < MAX_CPUS && (set->bit[cpu / 8u] & (1u << (cpu % 8u))) != 0;
}

static void cpu_add(cpu_set_bits *set, unsigned cpu)
{
	if (cpu < MAX_CPUS)
		set->bit[cpu / 8u] |= (unsigned char)(1u << (cpu % 8u));
}

/* A cpuset list, 0-3,8, added to `set`: how many it names, or -1. */
static int cpu_parse(const char *text, cpu_set_bits *set)
{
	int count = 0;

	while (*text != '\0' && *text != '\n') {
		char         *end;
		unsigned long from = strtoul(text, &end, 10);
		unsigned long to = from;

		if (end == text || from >= MAX_CPUS)
			return -1;
		if (*end == '-') {
			text = end + 1;
			to = strtoul(text, &end, 10);
			if (end == text || to < from || to >= MAX_CPUS)
				return -1;
		}
		for (unsigned long c = from; c <= to; c++, count++)
			cpu_add(set, (unsigned)c);
		text = end;
		if (*text == ',')
			text++;
		else if (*text != '\0' && *text != '\n')
			return -1;
	}
	return count;
}

/* `set` as a cpuset list, every CPU named, into `out`. */
static void cpu_format(const cpu_set_bits *set, char *out, size_t cap)
{
	size_t at = 0u;

	out[0] = '\0';
	for (unsigned c = 0u; c < MAX_CPUS && at + 8u < cap; c++)
		if (cpu_has(set, c))
			at += (size_t)snprintf(out + at, cap - at, "%s%u", at != 0u ? "," : "", c);
}

/* `cpus` CPUs of `ceiling` not `taken` added to `chosen`, whole cores
 * first, both of a core's threads, then what is left: how many. */
static unsigned choose(const cpu_set_bits *ceiling, const cpu_set_bits *taken, unsigned cpus,
                       cpu_set_bits *chosen)
{
	char     text[8192];
	unsigned count = 0u;

	for (int pass = 0; pass < 2 && count < cpus; pass++)
		for (unsigned c = 0u; c < MAX_CPUS && count < cpus; c++) {
			cpu_set_bits core;
			char         path[96];
			FILE        *in;
			int          n = 1;
			int          free_all = 1;

			if (!cpu_has(ceiling, c) || cpu_has(taken, c) || cpu_has(chosen, c))
				continue;
			memset(&core, 0, sizeof core);
			cpu_add(&core, c);
			snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", c);
			if (pass == 0 && (in = fopen(path, "re")) != NULL) {
				if (fgets(text, sizeof text, in) != NULL) {
					memset(&core, 0, sizeof core);
					n = cpu_parse(text, &core);
				}
				fclose(in);
			}
			for (unsigned k = 0u; k < MAX_CPUS && n > 0; k++)
				if (cpu_has(&core, k) && (!cpu_has(ceiling, k) || cpu_has(taken, k) || cpu_has(chosen, k)))
					free_all = 0;
			if (n <= 0 || !free_all || count + (unsigned)n > cpus)
				continue;
			for (unsigned k = 0u; k < MAX_CPUS; k++)
				if (cpu_has(&core, k))
					cpu_add(chosen, k);
			count += (unsigned)n;
		}
	return count;
}

/* The NUMA node whose CPUs `cpus` of `ceiling` not `taken` can be,
 * chosen into `chosen`: its number, -1 where the host names no node, or
 * -2 where no node has that many free. */
static int choose_node(const cpu_set_bits *ceiling, const cpu_set_bits *taken, unsigned cpus,
                       cpu_set_bits *chosen)
{
	int found = 0;

	for (unsigned node = 0u; node < 1024u; node++) {
		cpu_set_bits own;
		cpu_set_bits local;
		char         path[96];
		char         text[8192];
		FILE        *in;

		snprintf(path, sizeof path, "/sys/devices/system/node/node%u/cpulist", node);
		if ((in = fopen(path, "re")) == NULL)
			continue;
		found = 1;
		memset(&own, 0, sizeof own);
		if (fgets(text, sizeof text, in) == NULL || cpu_parse(text, &own) <= 0) {
			fclose(in);
			continue;
		}
		fclose(in);
		for (size_t i = 0u; i < sizeof local.bit; i++)
			local.bit[i] = (unsigned char)(ceiling->bit[i] & own.bit[i]);
		memset(chosen, 0, sizeof *chosen);
		if (choose(&local, taken, cpus, chosen) == cpus)
			return (int)node;
	}
	memset(chosen, 0, sizeof *chosen);
	return found ? -2 : -1;
}

/* The first line of a cgroup's `file`, or "" where there is none. */
void hull_cgroup_read(const char *dir, const char *file, char *out, size_t cap)
{
	char  path[4400];
	FILE *in;

	out[0] = '\0';
	snprintf(path, sizeof path, "%s/%s", dir, file);
	if ((in = fopen(path, "re")) == NULL)
		return;
	if (fgets(out, (int)cap, in) == NULL)
		out[0] = '\0';
	fclose(in);
	out[strcspn(out, "\n")] = '\0';
}

/* What the machines below `base` are guaranteed together, given to it:
 * its cpuset.cpus.exclusive their CPUs, `adding` too, and its memory.min
 * their memory, as a cgroup's are within its parent's alone. Where one
 * has gone, what it had goes back to the host. */
static void gather(const char *base, const cpu_set_bits *adding)
{
	DIR               *list = opendir(base);
	struct dirent     *entry;
	cpu_set_bits       cpus;
	unsigned long long memory = 0ull;
	char               text[8192];

	if (adding != NULL)
		cpus = *adding;
	else
		memset(&cpus, 0, sizeof cpus);
	while (list != NULL && (entry = readdir(list)) != NULL) {
		char below[4300];

		if (strncmp(entry->d_name, "hull-", 5u) != 0 || !isdigit((unsigned char)entry->d_name[5]) ||
		    (size_t)snprintf(below, sizeof below, "%s/%s", base, entry->d_name) >= sizeof below)
			continue;
		hull_cgroup_read(below, "cpuset.cpus.exclusive", text, sizeof text);
		(void)cpu_parse(text, &cpus);
		hull_cgroup_read(below, "memory.min", text, sizeof text);
		memory += strtoull(text, NULL, 10);
	}
	if (list != NULL)
		closedir(list);
	cpu_format(&cpus, text, sizeof text);
	/* No machine guaranteed CPUs, so none weighted above the rest. */
	if (text[0] == '\0') {
		char weight[8192];
		char ours[32];

		hull_cgroup_read(base, "io.weight", weight, sizeof weight);
		snprintf(ours, sizeof ours, "default %d", HULL_IOCOST_WEIGHT);
		if (strcmp(weight, ours) == 0)
			(void)hull_cgroup_write(base, "io.weight", "default 100");
	}
	snprintf(text + strlen(text), sizeof text - strlen(text), "%s", text[0] == '\0' ? "\n" : "");
	(void)hull_cgroup_write(base, "cpuset.cpus.exclusive", text);
	snprintf(text, sizeof text, "%llu", memory);
	(void)hull_cgroup_write(base, "memory.min", text);
}

/* The I/O half's levels that are the user's: the io controller given
 * below the user's cgroup and the core's, and the core's and the
 * machine's weighted HULL_IOCOST_WEIGHT among their siblings, so that of
 * what the user's cgroup gets the machine gets nearly all while it asks.
 * Where the host gave no io controller, a note; the CPUs stand. */
static void weigh(const char *cgroup, const char *base, const char *parent)
{
	char text[32];

	snprintf(text, sizeof text, "default %d", HULL_IOCOST_WEIGHT);
	if (!hull_cgroup_has(parent, "cgroup.controllers", "io"))
		return;
	if ((!hull_cgroup_has(parent, "cgroup.subtree_control", "io") &&
	     hull_cgroup_write(parent, "cgroup.subtree_control", "+io") != 0) ||
	    (!hull_cgroup_has(base, "cgroup.subtree_control", "io") &&
	     hull_cgroup_write(base, "cgroup.subtree_control", "+io") != 0) ||
	    hull_cgroup_write(base, "io.weight", text) != 0 || hull_cgroup_write(cgroup, "io.weight", text) != 0)
		fprintf(stderr, "hull: (guaranteed (cpus N)): no I/O weight for %s: %s\n", cgroup, strerror(errno));
}

/*
 * (guaranteed (cpus N) (memory SIZE)), given to cgroup below `base`:
 * memory.min, kept from reclaim within what base's parent, the user's own
 * cgroup, is kept as /etc/init.d/hull wrote it; and N of the CPUs it wrote
 * there as the user's ceiling, whole cores first, those no other machine
 * of the core's has, made a cpuset partition -- by the kernel's rule
 * root's to make, so hull-root's in root mode. NULL, or why.
 */
const char *hull_cgroup_guarantee(const char *cgroup, const char *base, unsigned cpus,
                                  unsigned long long memory, int benchmark, const char *root_hash,
                                  const uint8_t *plan, size_t plan_length, int *counters,
                                  unsigned *counted)
{
	static char  why[600];
	const char  *word = benchmark ? "benchmark" : "guaranteed";
	int          node = -1;
	int          handed[HULL_HOLD_COUNTERS];
	char         parent[4200];
	char         text[8192];
	char         chosen_text[8192];
	cpu_set_bits ceiling;
	cpu_set_bits taken;
	cpu_set_bits chosen;
	unsigned     count = 0u;
	int          most;
	char        *slash;

	*counted = 0u;
	snprintf(parent, sizeof parent, "%s", base);
	if ((slash = strrchr(parent, '/')) != NULL)
		*slash = '\0';
	if (memory != 0u) {
		unsigned long long kept;
		unsigned long long asked = 0ull;

		hull_cgroup_read(parent, "memory.min", text, sizeof text);
		kept = strtoull(text, NULL, 10);
		snprintf(text, sizeof text, "%llu", memory);
		if (hull_cgroup_write(cgroup, "memory.min", text) != 0)
			return "memory.min could not be written";
		gather(base, NULL);
		hull_cgroup_read(base, "memory.min", text, sizeof text);
		asked = strtoull(text, NULL, 10);
		if (kept == 0ull) {
			snprintf(why, sizeof why, "(%s (memory SIZE)) wants memory=SIZE after the user's name in "
			         "/etc/hull/users, which /etc/init.d/hull gives as the most their machines keep", word);
			return why;
		}
		if (asked > kept) {
			snprintf(why, sizeof why, "(%s (memory SIZE)): the user's machines would keep "
			         "%llu MiB together, and /etc/hull/users gives them %llu MiB", word, asked >> 20, kept >> 20);
			return why;
		}
	}
	if (cpus == 0u)
		return NULL;
	memset(&ceiling, 0, sizeof ceiling);
	memset(&taken, 0, sizeof taken);
	memset(&chosen, 0, sizeof chosen);
	hull_cgroup_read(parent, "cpuset.cpus.exclusive", text, sizeof text);
	if ((most = cpu_parse(text, &ceiling)) <= 0) {
		snprintf(why, sizeof why, "(%s (cpus N)) wants cpus=N after the user's name in /etc/hull/users, "
		         "which /etc/init.d/hull gives as the CPUs their machines may have alone", word);
		return why;
	}
	{
		DIR           *list = opendir(base);
		struct dirent *entry;
		const char    *own = strrchr(cgroup, '/') + 1;

		while (list != NULL && (entry = readdir(list)) != NULL) {
			char below[4300];

			if (strncmp(entry->d_name, "hull-", 5u) != 0 || strcmp(entry->d_name, own) == 0 ||
			    (size_t)snprintf(below, sizeof below, "%s/%s", base, entry->d_name) >= sizeof below)
				continue;
			hull_cgroup_read(below, "cpuset.cpus.exclusive", text, sizeof text);
			(void)cpu_parse(text, &taken);
		}
		if (list != NULL)
			closedir(list);
	}
	/* And every other core's of the user's: a core of another runtime
	 * directory -- test-run's, a suite's -- may hold CPUs of the same
	 * ceiling, which the kernel then refuses a second partition. */
	{
		DIR           *list = opendir(parent);
		struct dirent *entry;
		const char    *own = strrchr(base, '/') != NULL ? strrchr(base, '/') + 1 : base;

		while (list != NULL && (entry = readdir(list)) != NULL) {
			char other[4300];

			if (strncmp(entry->d_name, "core-", 5u) != 0 || strcmp(entry->d_name, own) == 0 ||
			    (size_t)snprintf(other, sizeof other, "%s/%s", parent, entry->d_name) >= sizeof other)
				continue;
			hull_cgroup_read(other, "cpuset.cpus.exclusive", text, sizeof text);
			(void)cpu_parse(text, &taken);
		}
		if (list != NULL)
			closedir(list);
	}
	/* A benchmark's CPUs on one NUMA node, its memory there too, so that
	 * no run's reads cross to the other node's memory and another's not. */
	if (benchmark && (node = choose_node(&ceiling, &taken, cpus, &chosen)) >= 0)
		count = cpus;
	else if (node == -2 && cpus <= (unsigned)most) {
		snprintf(why, sizeof why, "(benchmark (cpus %u)): no NUMA node has %u of the CPUs /etc/hull/users "
		         "gives the user free, which a benchmark's must share, its memory beside them", cpus, cpus);
		return why;
	} else
		count = choose(&ceiling, &taken, cpus, &chosen);
	if (cpus > (unsigned)most) {
		snprintf(why, sizeof why, "(%s (cpus %u)) is more than the %d CPUs /etc/hull/users "
		         "gives the user", word, cpus, most);
		return why;
	}
	if (count < cpus) {
		snprintf(why, sizeof why, "(%s (cpus %u)): %u of the %d CPUs /etc/hull/users gives the "
		         "user are free, the others their other machines'", word, cpus, count, most);
		return why;
	}
	gather(base, &chosen);
	cpu_format(&chosen, text, sizeof text);
	snprintf(chosen_text, sizeof chosen_text, "%s", text);
	if (hull_cgroup_write(cgroup, "cpuset.cpus.exclusive", text) != 0)
		return "the machine's cpuset.cpus.exclusive could not be written";
	if (getuid() == 0) {
		if (hull_cgroup_write(cgroup, "cpuset.cpus.partition", "root") != 0)
			return "the machine's cgroup could not be made a cpuset partition";
	} else {
		/* `-` where no hash was accepted: hull-root works it out from the
		 * plan, and its listing decides, `USER * guaranteed.cpus` among it. */
		const char *args[] = { "cpus", root_hash != NULL && root_hash[0] != '\0' ? root_hash : "-",
		                       cgroup, NULL };

		/* A benchmark's counters come back, where hull-root opens them. */
		for (unsigned i = 0u; i < HULL_HOLD_COUNTERS; i++)
			handed[i] = -1;
		if (hull_root_call(args, plan, plan_length, benchmark ? handed : NULL,
		                   benchmark ? HULL_HOLD_COUNTERS : 0u, why, sizeof why) != 0)
			return why;
		for (unsigned i = 0u; benchmark && i < HULL_HOLD_COUNTERS; i++)
			if (handed[i] >= 0)
				counters[(*counted)++] = handed[i];
	}
	hull_cgroup_read(cgroup, "cpuset.cpus.partition", text, sizeof text);
	if (strcmp(text, "root") != 0) {
		snprintf(why, sizeof why, "the kernel made the machine's cgroup no cpuset partition: %.200s", text);
		return why;
	}
	/* A benchmark's memory from its CPUs' node alone, and none of it
	 * swapped: a page read back from swap is a disk's time in the run. */
	if (benchmark && node >= 0) {
		snprintf(text, sizeof text, "%d", node);
		if (hull_cgroup_write(cgroup, "cpuset.mems", text) != 0) {
			snprintf(why, sizeof why, "(benchmark ...): the machine's memory could not be kept to NUMA "
			         "node %d, its CPUs': %s", node, strerror(errno));
			return why;
		}
	}
	if (benchmark) {
		char swap[4400];

		snprintf(swap, sizeof swap, "%s/memory.swap.max", cgroup);
		if (access(swap, F_OK) == 0 && hull_cgroup_write(cgroup, "memory.swap.max", "0") != 0)
			return "(benchmark ...): the machine's memory.swap.max could not be written";
	}
	/* The I/O half, root's part: io.cost on, the user's cgroup weighted
	 * among the host's. What hull-root said, it said of that. */
	if (getuid() == 0) {
		const char *note = hull_iocost_on(strcmp(parent, "/sys/fs/cgroup") == 0 ? NULL : parent);

		if (note != NULL)
			fprintf(stderr, "hull: (%s (cpus %u)): %s\n", word, cpus, note);
		/* A benchmark's CPUs held quiet: root's own, as hull-root does. */
		if (benchmark && (note = hull_hold_on(cgroup, chosen_text)) != NULL)
			fprintf(stderr, "hull: (benchmark (cpus %u)): %s\n", cpus, note);
		if (benchmark)
			*counted = hull_hold_count(cgroup, chosen_text, counters, HULL_HOLD_COUNTERS);
	} else if (why[0] != '\0')
		fprintf(stderr, "hull: (%s (cpus %u)): %s\n", word, cpus, why);
	weigh(cgroup, base, parent);
	return NULL;
}


void hull_cgroup_io_off(void)
{
	char        why[600];
	const char *args[] = { "io", "off", NULL };

	if (getuid() == 0) {
		hull_iocost_off();
		hull_hold_off();
	} else
		(void)hull_root_call(args, NULL, 0u, NULL, 0u, why, sizeof why);
}

void hull_cgroup_remove_tree(const char *path)
{
	remove_tree(path, 0u);
}

void hull_cgroup_gather(const char *base)
{
	gather(base, NULL);
}

const char *hull_cgroup_prepare(const char *base, const char *const *wanted, unsigned count)
{
	char   rest[4300];
	char   text[64] = "";
	size_t at = 0u;

	for (unsigned i = 0u; i < count; i++) {
		if (!hull_cgroup_has(base, "cgroup.controllers", wanted[i]))
			return strcmp(wanted[i], "cpuset") == 0 ?
			       "this core's cgroup has no cpuset controller, which /etc/init.d/hull gives a user "
			       "with cpus=N after their name in /etc/hull/users" :
			       "this core's cgroup is the user's and was not given the cpu, memory and pids "
			       "controllers the limits want";
		if (!hull_cgroup_has(base, "cgroup.subtree_control", wanted[i]))
			at += (size_t)snprintf(text + at, sizeof text - at, "%s+%s", at != 0u ? " " : "", wanted[i]);
	}
	if (at == 0u)
		return NULL;
	snprintf(rest, sizeof rest, "%s/" HULL_CGROUP_REST, base);
	/* Emptied first, not where the kernel asks for it alone: cpu, a
	 * threaded controller, it gives with processes there, and then lets
	 * none into a child. */
	if ((mkdir(rest, 0755) != 0 && errno != EEXIST) || hull_cgroup_move(base, rest) != 0 ||
	    hull_cgroup_write(base, "cgroup.subtree_control", text) != 0)
		return "the processes in this core's cgroup could not be moved aside for a limit below it";
	return NULL;
}

unsigned hull_cgroup_ceiling(const char *base)
{
	char         parent[4200];
	char         text[8192];
	char        *slash;
	cpu_set_bits set;
	int          count;

	snprintf(parent, sizeof parent, "%s", base);
	if ((slash = strrchr(parent, '/')) != NULL)
		*slash = '\0';
	memset(&set, 0, sizeof set);
	hull_cgroup_read(parent, "cpuset.cpus.exclusive", text, sizeof text);
	count = cpu_parse(text, &set);
	return count > 0 ? (unsigned)count : 0u;
}
