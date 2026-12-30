/*
 * hold.h -- what root holds of a (benchmark ...) machine's CPUs while it
 * runs, besides the partition (project.md section 4.10, A machine to
 * measure in, B2): no idle state with a wake's latency on them, and the
 * interrupts the kernel lets move routed off them. Put back once the
 * machine's cgroup has gone. Shared by hull-root and a core run as root.
 */
#ifndef HULL_HOLD_H
#define HULL_HOLD_H

/* In front of every path of the kernel's and of /run here: none, but in a
 * test, which has a tree of its own (test/hold_test.c). */
#ifndef HULL_HELD_ROOT
#define HULL_HELD_ROOT ""
#endif

/* Where what was changed is kept until it is put back. */
#define HULL_HOLD_STATE HULL_HELD_ROOT "/run/hull-hold"

/* `cpus`, a cpu list, held for `cgroup`, a cpuset partition: NULL, or a
 * note of what could not be (the CPUs standing without it). The list is
 * the caller's, who checked it: the cgroup's own file is its user's, who
 * may write it anew at any moment. */
const char *hull_hold_on(const char *cgroup, const char *cpus);

/* The most counters hull_hold_count opens: two a CPU, for 32 CPUs. */
#define HULL_HOLD_COUNTERS 64u

/* What runs in `cgroup` on its CPUs counted, as only root may where
 * kernel.perf_event_paranoid is above 2: a counter of instructions retired
 * and one of cycles for each CPU of `cpus`, a cpu list, in pairs, into
 * `fds`, `cap` at most. How many, 0 where the kernel counts nothing or the
 * CPUs are more than `cap` has room for. */
unsigned hull_hold_count(const char *cgroup, const char *cpus, int *fds, unsigned cap);

/* What was held for cgroups that are gone, put back as it was. */
void hull_hold_off(void);

#endif
