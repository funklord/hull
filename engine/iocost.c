/*
 * iocost.c -- the I/O half of (guaranteed (cpus N)) (project.md section
 * 4.10, iocost.h).
 *
 * The kernel's io.cost prices each request a cgroup makes from a model of
 * the disk and lets each cgroup spend in proportion to its io.weight among
 * its siblings, so a guaranteed machine's I/O is not queued behind the
 * host's load. It is the host's, written in the root cgroup, so root's to
 * switch on. It is on only while somebody is measuring: once written it
 * stays hooked into the disk's queue, but switched off it returns at the
 * first test of each request, and the disk's writeback throttling, which
 * it stands in for while on, is the kernel's again.
 *
 * Its model of the disk is the kernel's own; its QoS hull's, measured on a
 * RAID of disks behind a cache that a NAS's own service loads (project.md
 * section 4.10). Weights share out what the disk does, but a machine that
 * reads one block at a time uses little of its share, io.cost gives the
 * rest to a neighbour, and the neighbour's writes queue in the controller
 * ahead of each read: what holds them back is a target on reads' latency,
 * 90% within 50 ms -- above a seek in a queue, so the host's quiet work
 * does not trip it -- the rate let down to a tenth of the model's, not
 * further, where the host's own I/O, which io.cost passes untouched, would
 * take it to a hundredth, and no higher than the model's, which the
 * kernel's own QoS lets run to a hundred times while a throttled neighbour
 * asks.
 *
 * The state file holds what hull switched on, a line each, written before
 * it is (held_state.h):
 *   disk MAJ:MIN QOS    io.cost on that disk, which had none of the owner's
 *                       on; QOS what its io.cost.qos said before
 *   weight PREV PATH    PATH's io.weight default, PREV before
 */

#define _GNU_SOURCE

#include "held_state.h"
#include "iocost.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT        HULL_HELD_ROOT "/sys/fs/cgroup"
#define MAX_RECORDS 64
#define MAX_DEPTH   16

/* io.cost.qos while hull has it on: reads' latency the target, the rate
 * between a tenth of the model's and the model's. */
#define HELD "ctrl=user rpct=90 rlat=50000 wpct=0 min=10 max=100"

typedef struct {
	char disk[MAX_RECORDS][32];
	char qos[MAX_RECORDS][200];
	unsigned disks;
	char path[MAX_RECORDS][256];
	unsigned long weight[MAX_RECORDS];
	unsigned paths;
} state;

/* All of a small file into `out`, or "". */
static void read_file(const char *path, char *out, size_t cap)
{
	int     fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	ssize_t n = fd < 0 ? -1 : read(fd, out, cap - 1u);

	if (fd >= 0)
		close(fd);
	out[n > 0 ? n : 0] = '\0';
}

static int has_word(const char *text, const char *word)
{
	size_t n = strlen(word);

	for (const char *at = text; (at = strstr(at, word)) != NULL; at += n)
		if ((at == text || at[-1] == ' ' || at[-1] == '\n') &&
		    (at[n] == '\0' || at[n] == ' ' || at[n] == '\n'))
			return 1;
	return 0;
}

static void load(int fd, state *s)
{
	char  text[24576];
	char *line;
	char *save = NULL;
	ssize_t n = pread(fd, text, sizeof text - 1u, 0);

	memset(s, 0, sizeof *s);
	text[n > 0 ? n : 0] = '\0';
	for (line = strtok_r(text, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
		char *end;

		if (strncmp(line, "disk ", 5u) == 0 && s->disks < MAX_RECORDS) {
			size_t n = strcspn(line + 5, " ");

			if (n == 0u || n >= sizeof s->disk[0])
				continue;
			snprintf(s->disk[s->disks], sizeof s->disk[0], "%.*s", (int)n, line + 5);
			snprintf(s->qos[s->disks++], sizeof s->qos[0], "%s",
			         line[5 + n] == ' ' ? line + 6 + n : "ctrl=auto");
		}
		else if (strncmp(line, "weight ", 7u) == 0 && s->paths < MAX_RECORDS) {
			unsigned long prev = strtoul(line + 7, &end, 10);

			if (*end == ' ' && strncmp(end + 1, ROOT "/", strlen(ROOT) + 1u) == 0 &&
			    strlen(end + 1) < sizeof s->path[0]) {
				s->weight[s->paths] = prev;
				snprintf(s->path[s->paths++], sizeof s->path[0], "%s", end + 1);
			}
		}
	}
}

/* `s` in the state file's place, the lock let go with it. */
static void save(int fd, const state *s)
{
	char   text[24576];
	size_t at = 0u;

	for (unsigned i = 0u; i < s->disks; i++)
		at += (size_t)snprintf(text + at, sizeof text - at, "disk %s %s\n", s->disk[i], s->qos[i]);
	for (unsigned i = 0u; i < s->paths; i++)
		at += (size_t)snprintf(text + at, sizeof text - at, "weight %lu %s\n", s->weight[i], s->path[i]);
	held_replace(HULL_IOCOST_STATE, fd, text, at);
}

/* io.cost.qos's line for `dev` says it is switched on; what it says
 * besides, its ctrl= and after, into `params`, "ctrl=auto" where it has
 * no line yet. */
static int cost_on(const char *qos, const char *dev, char *params, size_t cap)
{
	size_t n = strlen(dev);

	snprintf(params, cap, "ctrl=auto");
	for (const char *line = qos; line != NULL && *line != '\0';) {
		const char *end = strchr(line, '\n');
		size_t      length = end != NULL ? (size_t)(end - line) : strlen(line);

		if (strncmp(line, dev, n) == 0 && line[n] == ' ') {
			const char *on = strstr(line, " enable=1");
			const char *ctrl = strstr(line, " ctrl=");

			if (ctrl != NULL && ctrl < line + length)
				snprintf(params, cap, "%.*s", (int)(line + length - ctrl - 1), ctrl + 1);
			return on != NULL && on < line + length;
		}
		line = end != NULL ? end + 1 : NULL;
	}
	return 0;
}

const char *hull_iocost_on(const char *user)
{
	static char    note[512];
	char           text[8192];
	char           qos[8192];
	state          s;
	DIR           *list;
	struct dirent *entry;
	unsigned       on = 0u;
	int            fd;

	note[0] = '\0';
	read_file(ROOT "/cgroup.controllers", text, sizeof text);
	if (!has_word(text, "io"))
		return "no I/O guarantee: the host's cgroups have no io controller";
	if (access(ROOT "/io.cost.qos", F_OK) != 0)
		return "no I/O guarantee: this kernel has no io.cost (CONFIG_BLK_CGROUP_IOCOST)";
	if ((fd = held_open(HULL_IOCOST_STATE, 1)) < 0) {
		snprintf(note, sizeof note, "no I/O guarantee: %s: %s", HULL_IOCOST_STATE, strerror(errno));
		return note;
	}
	load(fd, &s);
	/* Kept once given: a controller cannot be taken back while a cgroup
	 * below gives it on, and with io.cost off it only counts. */
	read_file(ROOT "/cgroup.subtree_control", text, sizeof text);
	if (!has_word(text, "io") && held_write(ROOT "/cgroup.subtree_control", "+io") != 0) {
		snprintf(note, sizeof note, "no I/O guarantee: the io controller could not be given below "
		         "the root cgroup: %s", strerror(errno));
		close(fd);
		return note;
	}
	if (user != NULL && strncmp(user, ROOT "/", strlen(ROOT) + 1u) == 0 && strlen(user) < sizeof s.path[0]) {
		unsigned i;
		char     file[300];

		for (i = 0u; i < s.paths && strcmp(s.path[i], user) != 0; i++)
			;
		snprintf(file, sizeof file, "%s/io.weight", user);
		read_file(file, text, sizeof text);
		if (i == s.paths && s.paths < MAX_RECORDS && strncmp(text, "default ", 8u) == 0) {
			char line[400];

			s.weight[s.paths] = strtoul(text + 8, NULL, 10);
			snprintf(line, sizeof line, "weight %lu %s\n", s.weight[s.paths], user);
			if (held_record(fd, line) >= 0)
				snprintf(s.path[s.paths++], sizeof s.path[0], "%s", user);
		}
		snprintf(text, sizeof text, "default %d", HULL_IOCOST_WEIGHT);
		/* Not recorded, so not raised: nothing would lower it again. */
		if (i == s.paths)
			snprintf(note, sizeof note, "the user's cgroup's io.weight could not be recorded in %s, so "
			         "is as it was", HULL_IOCOST_STATE);
		else if (held_write(file, text) != 0)
			snprintf(note, sizeof note, "the user's cgroup's io.weight could not be written: %s",
			         strerror(errno));
	}
	/* Every disk of the host's own, a device behind it and the kernel's
	 * multi-queue under it, which io.cost needs; what is made of them,
	 * device-mapper and md, is priced on them. Not a removable one. */
	read_file(ROOT "/io.cost.qos", qos, sizeof qos);
	if ((list = opendir(HULL_HELD_ROOT "/sys/block")) != NULL) {
		while ((entry = readdir(list)) != NULL) {
			char path[512];
			char dev[32];
			char before[200];
			char line[300];
			unsigned i;
			off_t at = -1;

			if (entry->d_name[0] == '.')
				continue;
			snprintf(path, sizeof path, HULL_HELD_ROOT "/sys/block/%s/device", entry->d_name);
			if (access(path, F_OK) != 0)
				continue;
			snprintf(path, sizeof path, HULL_HELD_ROOT "/sys/block/%s/mq", entry->d_name);
			if (access(path, F_OK) != 0)
				continue;
			snprintf(path, sizeof path, HULL_HELD_ROOT "/sys/block/%s/removable", entry->d_name);
			read_file(path, text, sizeof text);
			if (text[0] == '1')
				continue;
			snprintf(path, sizeof path, HULL_HELD_ROOT "/sys/block/%s/dev", entry->d_name);
			read_file(path, dev, sizeof dev);
			dev[strcspn(dev, "\n")] = '\0';
			if (dev[0] == '\0')
				continue;
			/* On already, the owner's or hull's for another machine:
			 * left as it is, and its record with it. */
			if (cost_on(qos, dev, before, sizeof before)) {
				on++;
				continue;
			}
			/* Recorded already where a caller was ended between the
			 * two: what it was before that is the first record's. */
			for (i = 0u; i < s.disks && strcmp(s.disk[i], dev) != 0; i++)
				;
			if (i == s.disks) {
				snprintf(line, sizeof line, "disk %s %s\n", dev, before);
				if (s.disks == MAX_RECORDS || (at = held_record(fd, line)) < 0) {
					snprintf(note, sizeof note, "io.cost was not switched on for disk %s (%s), which "
					         "could not be recorded in %s", entry->d_name, dev, HULL_IOCOST_STATE);
					continue;
				}
			}
			snprintf(text, sizeof text, "%s enable=1 " HELD, dev);
			if (held_write(ROOT "/io.cost.qos", text) != 0) {
				snprintf(note, sizeof note, "io.cost could not be switched on for disk %s (%s): %s",
				         entry->d_name, dev, strerror(errno));
				if (at >= 0)
					held_forget(fd, at);
				continue;
			}
			if (i == s.disks) {
				snprintf(s.disk[s.disks], sizeof s.disk[0], "%s", dev);
				snprintf(s.qos[s.disks++], sizeof s.qos[0], "%s", before);
			}
			on++;
		}
		closedir(list);
	}
	close(fd);
	if (on == 0u && note[0] == '\0')
		return "no I/O guarantee: the host has no disk io.cost can price";
	return note[0] != '\0' ? note : NULL;
}

/* Whether errno says a cgroup is gone, and not that it could not be read:
 * one that could not is taken for a machine's that stands. */
static int gone(void)
{
	return errno == ENOENT || errno == ENOTDIR || errno == ENODEV;
}

/* A cpuset partition below `dir`, an open cgroup directory, `depth` down:
 * a guaranteed machine's. */
static int partition_below(int dir, unsigned depth)
{
	DIR           *list;
	struct dirent *entry;
	int            found = 0;
	int            copy;

	if (depth > MAX_DEPTH)
		return 0;
	if ((copy = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return !gone();
	if ((list = fdopendir(copy)) == NULL) {
		close(copy);
		return 1;
	}
	while (!found && (entry = readdir(list)) != NULL) {
		char text[64];
		int  below;
		int  fd;
		ssize_t n;

		if (entry->d_type != DT_DIR || entry->d_name[0] == '.')
			continue;
		if ((below = openat(dir, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
			found = !gone();
			continue;
		}
		if ((fd = openat(below, "cpuset.cpus.partition", O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) >= 0) {
			n = read(fd, text, sizeof text - 1u);
			if (n < 0)
				found = !gone();
			close(fd);
			text[n > 0 ? n : 0] = '\0';
			found = found || held_partition(text);
		} else
			found = !gone();
		if (!found)
			found = partition_below(below, depth + 1u);
		close(below);
	}
	closedir(list);
	return found;
}

void hull_iocost_off(void)
{
	state    s;
	state    kept;
	int      fd = held_open(HULL_IOCOST_STATE, 0);
	int      any = 0;

	if (fd < 0)
		return;
	load(fd, &s);
	kept = s;
	kept.paths = 0u;
	for (unsigned i = 0u; i < s.paths; i++) {
		int dir = open(s.path[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		int measuring = dir >= 0 ? partition_below(dir, 0u) : !gone();

		if (dir >= 0)
			close(dir);
		if (measuring) {
			kept.weight[kept.paths] = s.weight[i];
			memcpy(kept.path[kept.paths++], s.path[i], sizeof s.path[i]);
			any = 1;
			continue;
		}
		if (dir >= 0) {
			char file[300];
			char text[32];

			snprintf(file, sizeof file, "%s/io.weight", s.path[i]);
			snprintf(text, sizeof text, "default %lu", s.weight[i] != 0ul ? s.weight[i] : 100ul);
			/* Kept where it would not go back, for a later caller. */
			if (held_write(file, text) != 0 && !gone()) {
				kept.weight[kept.paths] = s.weight[i];
				memcpy(kept.path[kept.paths++], s.path[i], sizeof s.path[i]);
			}
		}
	}
	if (!any) {
		/* Off, and its QoS as it was: the kernel's, or what the
		 * owner had set and left off. */
		kept.disks = 0u;
		for (unsigned i = 0u; i < s.disks; i++) {
			char text[300];

			snprintf(text, sizeof text, "%s enable=0 %s", s.disk[i],
			         strncmp(s.qos[i], "ctrl=user", 9u) == 0 ? s.qos[i] : "ctrl=auto");
			if (held_write(ROOT "/io.cost.qos", text) != 0 && !gone()) {
				memcpy(kept.disk[kept.disks], s.disk[i], sizeof s.disk[i]);
				memcpy(kept.qos[kept.disks++], s.qos[i], sizeof s.qos[i]);
			}
		}
	}
	save(fd, &kept);
}
