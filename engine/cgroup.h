/*
 * cgroup.h -- an engine's cgroups below the core's own delegated one
 * (project.md section 4.10): a machine's limits, and what it is
 * guaranteed. Shared by chroot and qemu, which one core runs in one
 * cgroup; every change below the core's is made under hull_cgroup_lock.
 */
#ifndef HULL_ENGINE_CGROUP_H
#define HULL_ENGINE_CGROUP_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* Where a cgroup's own processes wait while the machines below it have
 * limits: cgroup v2 gives children controllers only of a cgroup holding no
 * process itself. */
#define HULL_CGROUP_REST "hull-rest"

extern pthread_mutex_t hull_cgroup_lock;

/* `text` written to `dir`'s `file` in one write: 0, or -1 with errno. */
int hull_cgroup_write(const char *dir, const char *file, const char *text);

/* Whether a file of words, cgroup.controllers or cgroup.subtree_control,
 * has `word`. */
int hull_cgroup_has(const char *dir, const char *file, const char *word);

/* The first line of `dir`'s `file`, or "". */
void hull_cgroup_read(const char *dir, const char *file, char *out, size_t cap);

/* Every process of `from` into `to`: 0 once `from` holds none. */
int hull_cgroup_move(const char *from, const char *to);

/* The core's own cgroup where it is the user's to write: 0 with its path
 * in `base`, or -1. */
int hull_cgroup_own(char *base, size_t cap);

/* `base`, the core's own, made ready for machines' cgroups below it with
 * the controllers `wanted` names, its own processes moved aside to
 * HULL_CGROUP_REST where it must give one it does not yet. Under
 * hull_cgroup_lock. NULL, or why. */
const char *hull_cgroup_prepare(const char *base, const char *const *wanted, unsigned count);

/* `path` and every cgroup below it, deepest first, as they empty. */
void hull_cgroup_remove_tree(const char *path);

/* `base` put back as it was once its last machine has gone: its
 * children's controllers off, its processes in it again. */
void hull_cgroup_settle(const char *base);

/* `base`'s cpuset.cpus.exclusive and memory.min made again from what the
 * machines below it are guaranteed, so a machine gone gives its back. */
void hull_cgroup_gather(const char *base);

/*
 * (guaranteed (cpus N) (memory SIZE)) for `cgroup`, a machine's below
 * `base`: memory.min within what the user's cgroup above `base` keeps, and
 * N CPUs of its cpuset.cpus.exclusive no other machine there has, whole
 * cores first, made a cpuset partition -- by the core itself where it runs
 * as root, else by hull-root on `plan`, whose root hash is `root_hash`.
 * `benchmark`, (benchmark ...): the CPUs on one NUMA node, the memory
 * from it, none of it swapped, and where root's listing grants it the CPUs
 * held quiet (hold.h) and what runs on them counted: its counters into
 * `counters`, HULL_HOLD_COUNTERS at most, how many into `counted`. NULL,
 * or why.
 */
const char *hull_cgroup_guarantee(const char *cgroup, const char *base, unsigned cpus,
                                  unsigned long long memory, int benchmark, const char *root_hash,
                                  const uint8_t *plan, size_t plan_length, int *counters,
                                  unsigned *counted);

/* The I/O half of a guarantee back as it was found once a machine
 * guaranteed CPUs has gone, where no other is left (iocost.h): by the core
 * where it runs as root, else by hull-root, whose absence leaves nothing
 * to undo. */
void hull_cgroup_io_off(void);

/* How many CPUs the user's cgroup above `base` keeps for their machines'
 * guarantees, its cpuset.cpus.exclusive, or 0. */
unsigned hull_cgroup_ceiling(const char *base);

#endif
