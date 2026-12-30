/*
 * hold_test.c DIR -- what root holds of the host's for a machine measured
 * in, and puts back (engine/hold.c, engine/iocost.c), on a tree of files
 * in DIR standing for /sys, /proc and /run (HULL_HELD_ROOT), so as the
 * user and with nothing of the host's touched; and the descriptors
 * hull-root hands back (engine/rootmode.c), this program its helper.
 *
 * DIR is this test's own, made by it and left for `clean`. Its children
 * are waited for or killed here, and an alarm ends it.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hold.h"
#include "iocost.h"
#include "rootmode.h"

#define DISKS 60u

static unsigned cases;
static unsigned failures;

static void check(int good, const char *what)
{
	cases++;
	if (!good) {
		failures++;
		printf("FAIL: %s\n", what);
	}
}

static void put(const char *path, const char *text)
{
	char  dir[4400];
	FILE *file;

	snprintf(dir, sizeof dir, "%s", path);
	for (char *at = strchr(dir + 2, '/'); at != NULL; at = strchr(at + 1, '/')) {
		*at = '\0';
		(void)mkdir(dir, 0755);
		*at = '/';
	}
	(void)unlink(path);
	if ((file = fopen(path, "w")) == NULL || fputs(text, file) < 0 || fclose(file) != 0) {
		printf("hold_test: %s: %s\n", path, strerror(errno));
		exit(1);
	}
}

/* The first `n` bytes of `path` are `text`'s. */
static int says(const char *path, const char *text)
{
	char  got[8192];
	FILE *file = fopen(path, "r");
	size_t n = file != NULL ? fread(got, 1u, sizeof got - 1u, file) : 0u;

	if (file != NULL)
		fclose(file);
	got[n] = '\0';
	return strncmp(got, text, strlen(text)) == 0;
}

#define CGROUP "./sys/fs/cgroup"
#define A      CGROUP "/hull-1000/a"
#define B      CGROUP "/hull-1000/b"
#define IDLE2  "./sys/devices/system/cpu/cpu2/cpuidle/state1/disable"
#define IDLE1  "./sys/devices/system/cpu/cpu1/cpuidle/state1/disable"
#define IRQ    "./proc/irq/7/smp_affinity_list"

/* Four CPUs with an idle state each, an interrupt anywhere, and the
 * cgroups A and B partitions on CPUs 2-3. */
static void host(void)
{
	char path[300];

	(void)unlink(HULL_HOLD_STATE);
	for (unsigned c = 0u; c < 4u; c++) {
		snprintf(path, sizeof path, "./sys/devices/system/cpu/cpu%u/cpuidle/state0/latency", c);
		put(path, "0\n");
		snprintf(path, sizeof path, "./sys/devices/system/cpu/cpu%u/cpuidle/state0/disable", c);
		put(path, "0\n");
		snprintf(path, sizeof path, "./sys/devices/system/cpu/cpu%u/cpuidle/state1/latency", c);
		put(path, "200\n");
		snprintf(path, sizeof path, "./sys/devices/system/cpu/cpu%u/cpuidle/state1/disable", c);
		put(path, "0\n");
	}
	put(IRQ, "0-3\n");
	put(A "/cpuset.cpus.partition", "root\n");
	put(B "/cpuset.cpus.partition", "root\n");
	put(A "/cpuset.cpus.exclusive", "1-3\n");
}

static void gone(const char *cgroup)
{
	char path[300];

	snprintf(path, sizeof path, "%s/cpuset.cpus.partition", cgroup);
	(void)unlink(path);
}

static void hold(void)
{
	pid_t pid;
	int   fd;
	int   status;

	host();
	(void)hull_hold_on(A, "2,3");
	check(says(IDLE2, "1") && says(IRQ, "0,1"), "a benchmark's CPUs are held");
	check(says(IDLE1, "0"), "a CPU its cgroup names, and nobody checked, is not held");
	hull_hold_off();
	check(says(IDLE2, "1") && says(IRQ, "0,1"), "held while its cgroup stands");

	/* A caller given too few descriptors to read a cgroup. */
	fflush(stdout);
	if ((pid = fork()) == 0) {
		struct rlimit few = { 0, 0 };

		fd = dup(0);
		few.rlim_cur = few.rlim_max = (rlim_t)fd + 1u;
		close(fd);
		setrlimit(RLIMIT_NOFILE, &few);
		hull_hold_off();
		_exit(0);
	}
	waitpid(pid, &status, 0);
	check(says(IDLE2, "1") && says(HULL_HOLD_STATE, "idle "), "a cgroup that cannot be read stands");
	gone(A);
	hull_hold_off();
	check(says(IDLE2, "0") && says(IRQ, "0-3") && access(HULL_HOLD_STATE, F_OK) != 0,
	      "put back once its cgroup is gone");

	host();
	(void)hull_hold_on(A, "2,3");
	put(A "/cpuset.cpus.partition", "root invalid (Parent is not a partition root)\n");
	hull_hold_off();
	check(says(IDLE2, "0"), "a partition the kernel calls invalid does not stand");

	/* A's core died, so nobody asked; B has its CPUs now. */
	host();
	(void)hull_hold_on(A, "2,3");
	gone(A);
	(void)hull_hold_on(B, "2,3");
	hull_hold_off();
	check(says(IDLE2, "1") && says(IRQ, "0,1"), "one machine's old record does not undo another's hold");
	gone(B);
	hull_hold_off();
	check(says(IDLE2, "0") && says(IRQ, "0-3"), "and it is put back as it was before both");

	/* The file removed by the caller before, while this one waits. */
	host();
	put(HULL_HOLD_STATE, "");
	fd = open(HULL_HOLD_STATE, O_RDWR | O_CLOEXEC);
	flock(fd, LOCK_EX);
	if ((pid = fork()) == 0) {
		close(fd);
		(void)hull_hold_on(A, "2,3");
		_exit(0);
	}
	usleep(300000);
	(void)unlink(HULL_HOLD_STATE);
	close(fd);
	waitpid(pid, &status, 0);
	check(says(IDLE2, "1") && says(HULL_HOLD_STATE, "idle "), "what a waiting caller records is not lost");
	gone(A);
	hull_hold_off();
	check(says(IDLE2, "0"), "and is put back");
}

static void iocost(void)
{
	const char *user = CGROUP "/hull-1000";
	int         left = 0;
	int         met = 0;
	char        path[300];
	char        text[64];

	put(CGROUP "/cgroup.controllers", "cpuset cpu io memory\n");
	put(CGROUP "/cgroup.subtree_control", "cpuset cpu io memory\n");
	for (unsigned d = 0u; d < DISKS; d++) {
		snprintf(path, sizeof path, "./sys/block/d%u/device", d);
		put(path, "");
		snprintf(path, sizeof path, "./sys/block/d%u/mq", d);
		put(path, "");
		snprintf(path, sizeof path, "./sys/block/d%u/removable", d);
		put(path, "0\n");
		snprintf(path, sizeof path, "./sys/block/d%u/dev", d);
		snprintf(text, sizeof text, "8:%u\n", 100u + d);
		put(path, text);
	}
	/* Ended at once when the first disk is on, ten times: whatever was on
	 * by then goes off again. */
	for (unsigned turn = 0u; turn < 10u; turn++) {
		pid_t pid;
		int   status;

		(void)unlink(HULL_IOCOST_STATE);
		put(CGROUP "/io.cost.qos", "\n");
		put(CGROUP "/hull-1000/io.weight", "default 100\n");
		put(A "/cpuset.cpus.partition", "root\n");
		gone(B);
		fflush(stdout);
		if ((pid = fork()) == 0) {
			(void)hull_iocost_on(user);
			_exit(0);
		}
		while (says(CGROUP "/io.cost.qos", "\n") && waitpid(pid, &status, WNOHANG) == 0)
			;
		kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
		met += WIFSIGNALED(status);
		gone(A);
		hull_iocost_off();
		snprintf(path, sizeof path, CGROUP "/io.cost.qos");
		{
			FILE *file = fopen(path, "r");
			char  line[400] = "";

			(void)!fgets(line, sizeof line, file);
			fclose(file);
			left += strstr(line, " enable=1") != NULL;
		}
		left += !says(CGROUP "/hull-1000/io.weight", "default 100");
	}
	if (met == 0)
		printf("hold: io.cost: no caller was ended half way\n");
	check(left == 0, "io.cost switched on by a caller ended half way goes off again");
}

/* As hull-root: the most descriptors it hands back, on fd 3. */
static int helper(void)
{
	char            byte = 0;
	struct iovec    v = { &byte, 1u };
	int             fds[HULL_HOLD_COUNTERS];
	char            control[CMSG_SPACE(sizeof fds)];
	struct msghdr   message = { .msg_iov = &v, .msg_iovlen = 1u, .msg_control = control,
	                            .msg_controllen = sizeof control };
	struct cmsghdr *c;

	memset(control, 0, sizeof control);
	for (unsigned i = 0u; i < HULL_HOLD_COUNTERS; i++)
		fds[i] = dup(0);
	c = CMSG_FIRSTHDR(&message);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type  = SCM_RIGHTS;
	c->cmsg_len   = CMSG_LEN(sizeof fds);
	memcpy(CMSG_DATA(c), fds, sizeof fds);
	return sendmsg(3, &message, 0) == 1 ? 0 : 1;
}

static void handed(void)
{
	const char *args[] = { "io", "off", NULL };
	int         fds[HULL_HOLD_COUNTERS];
	char        why[600];
	unsigned    got = 0u;
	int         called;

	setenv("HULL_ROOT_HELPER", "/proc/self/exe", 1);
	called = hull_root_call(args, NULL, 0u, fds, HULL_HOLD_COUNTERS, why, sizeof why);
	for (unsigned i = 0u; i < HULL_HOLD_COUNTERS; i++)
		if (fds[i] >= 0) {
			got++;
			close(fds[i]);
		}
	check(called == 0 && got == HULL_HOLD_COUNTERS, "every counter hull-root hands back is taken");
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[0], "hull-root") == 0)
		return helper();
	if (argc != 2 || (mkdir(argv[1], 0755) != 0 && errno != EEXIST) || chdir(argv[1]) != 0) {
		printf("usage: hold_test DIR\n");
		return 2;
	}
	alarm(120);
	put("./run/x", "");
	hold();
	iocost();
	handed();
	printf("hold: %u cases, %u failed\n", cases, failures);
	return failures != 0u;
}
