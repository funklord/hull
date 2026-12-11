/*
 * groups.c -- which groups one process has and another lacks, by /proc: a
 * core begun before its user was given a group (kvm, for /dev/kvm) never
 * has it.
 * Apart from wire.c, which the static agent links, so that it carries no
 * getgrgid_r and with it no NSS.
 */
#define _POSIX_C_SOURCE 200809L

#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "groups.h"

/* The groups of `pid` into `groups`; how many, or -1. */
static int groups_of(pid_t pid, gid_t *groups, int cap)
{
	char  path[48];
	char  text[8192];
	int   count = -1;
	FILE *file;

	snprintf(path, sizeof path, "/proc/%ld/status", (long)pid);
	if ((file = fopen(path, "re")) == NULL)
		return -1;
	while (count < 0 && fgets(text, sizeof text, file) != NULL) {
		char *save;

		if (strncmp(text, "Groups:", 7u) != 0)
			continue;
		count = 0;
		for (char *w = strtok_r(text + 7, " \t\n", &save); w != NULL && count < cap;
		     w = strtok_r(NULL, " \t\n", &save))
			groups[count++] = (gid_t)strtoul(w, NULL, 10);
	}
	fclose(file);
	return count;
}

/* Whether `a` is in a group `b` is not, its name into `name`. */
static int group_more(pid_t a, pid_t b, char *name, size_t cap)
{
	gid_t has[256];
	gid_t other[256];
	int   count = groups_of(a, has, 256);
	int   others = groups_of(b, other, 256);

	for (int i = 0; others >= 0 && others < 256 && i < count; i++) {
		struct group  entry;
		struct group *found = NULL;
		char          text[4096];
		int           k = 0;

		while (k < others && other[k] != has[i])
			k++;
		if (k < others)
			continue;
		if (getgrgid_r(has[i], &entry, text, sizeof text, &found) == 0 && found != NULL)
			snprintf(name, cap, "%s", found->gr_name);
		else
			snprintf(name, cap, "%lu", (unsigned long)has[i]);
		return 1;
	}
	return 0;
}

int hull_group_beyond(pid_t pid, char *name, size_t cap)
{
	return group_more(pid, getpid(), name, cap);
}

int hull_group_lacking(pid_t pid, char *name, size_t cap)
{
	return group_more(getpid(), pid, name, cap);
}
