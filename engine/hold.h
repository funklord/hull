/*
 * hold.h -- what root holds of a (benchmark ...) machine's CPUs while it
 * runs, besides the partition (project.md section 4.10, A machine to
 * measure in, B2): no idle state with a wake's latency on them, and the
 * interrupts the kernel lets move routed off them. Put back once the
 * machine's cgroup has gone. Shared by hull-root and a core run as root.
 */
#ifndef HULL_HOLD_H
#define HULL_HOLD_H

/* Where what was changed is kept until it is put back. */
#define HULL_HOLD_STATE "/run/hull-hold"

/* The CPUs of `cgroup`, a cpuset partition, held: NULL, or a note of what
 * could not be (the CPUs standing without it). */
const char *hull_hold_on(const char *cgroup);

/* The most counters hull_hold_count opens: two a CPU, for 32 CPUs. */
#define HULL_HOLD_COUNTERS 64u

/* What runs in `cgroup` on its CPUs counted, as only root may where
 * kernel.perf_event_paranoid is above 2: a counter of instructions retired
 * and one of cycles for each CPU of its cpuset.cpus.exclusive, in pairs,
 * into `fds`, `cap` at most. How many, 0 where the kernel counts nothing. */
unsigned hull_hold_count(const char *cgroup, int *fds, unsigned cap);

/* What was held for cgroups that are gone, put back as it was. */
void hull_hold_off(void);

#endif
