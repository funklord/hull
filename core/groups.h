/*
 * groups.h -- a group one process has and another lacks (groups.c).
 */

#ifndef HULL_GROUPS_H
#define HULL_GROUPS_H

#include <stddef.h>
#include <sys/types.h>

/*
 * Whether process `pid` is in a group that this one is not, by /proc: its
 * name into `name`. A user given a group -- kvm, for /dev/kvm -- has it from
 * the next login, and a core left from the last one never.
 */
int hull_group_beyond(pid_t pid, char *name, size_t cap);

/* The same, the other way: a group of this process's that `pid` is not in. */
int hull_group_lacking(pid_t pid, char *name, size_t cap);

#endif
