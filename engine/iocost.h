/*
 * iocost.h -- the I/O half of (guaranteed (cpus N)), root's (project.md
 * section 4.10): while a machine of a user's is guaranteed, the kernel's
 * io.cost on the host's disks and the user's cgroup weighted above the
 * rest; off again, as it was found, once no guaranteed machine is left.
 * hull-root runs it, or a core run as root.
 */
#ifndef HULL_ENGINE_IOCOST_H
#define HULL_ENGINE_IOCOST_H

/* In front of every path of the kernel's and of /run here: none, but in a
 * test, which has a tree of its own (test/hold_test.c). */
#ifndef HULL_HELD_ROOT
#define HULL_HELD_ROOT ""
#endif

/* Where what hull switched on is kept, so that only that is switched off
 * and what the host's owner set stays: root's, in /run, gone at boot as
 * the kernel's settings are. */
#define HULL_IOCOST_STATE HULL_HELD_ROOT "/run/hull-io"

/* The weight a guaranteed machine's cgroups are given, io.weight's most. */
#define HULL_IOCOST_WEIGHT 10000

/* io.cost on every disk of the host's that has none of the owner's, and
 * `user`, a cgroup below /sys/fs/cgroup, weighted HULL_IOCOST_WEIGHT among
 * its siblings. NULL, or a note of what could not be had: the CPUs and
 * memory stand without it. */
const char *hull_iocost_on(const char *user);

/* What hull_iocost_on switched on, back as it was, where no cpuset
 * partition is left below the cgroups it weighted: a user's weight once
 * none is left below theirs, the disks once none is left below any. */
void hull_iocost_off(void);

#endif
