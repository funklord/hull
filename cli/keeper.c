/* keeper.c -- a core started in the user's own cgroup; see keeper.h. */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cgroup.h"
#include "hold.h"
#include "iocost.h"
#include "keeper.h"

#define ASK_MOST  (1u << 20)      /* bytes of a command's environment */
#define ASK_MS    2000            /* for a command to have said it all */
#define CORES     64u             /* started here and not yet ended */
#define GROUPS    256

extern char **environ;

static void say(const char *severity, const char *form, ...)
{
	va_list args;

	fprintf(stderr, "hull keeper: %s: ", severity);
	va_start(args, form);
	vfprintf(stderr, form, args);
	va_end(args);
	fputc('\n', stderr);
}

/* --- asking ---------------------------------------------------------------- */

/* A connection to this user's keeper, or -1. HULL_KEEPER names its socket
 * where it is elsewhere, and empty says to ask none. */
static int dial(void)
{
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	struct ucred       peer;
	socklen_t          size = sizeof peer;
	const char        *given = getenv("HULL_KEEPER");
	int                n, fd;

	if (given != NULL)
		n = snprintf(address.sun_path, sizeof address.sun_path, "%s", given);
	else
		n = snprintf(address.sun_path, sizeof address.sun_path, "/run/hull/%lu/keeper.sock",
		             (unsigned long)getuid());
	if (n <= 0 || (size_t)n >= sizeof address.sun_path)
		return -1;
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		return -1;
	/* It is told this process's environment, so it is the user's own. */
	if (connect(fd, (struct sockaddr *)&address, sizeof address) != 0 ||
	    getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != getuid()) {
		close(fd);
		return -1;
	}
	return fd;
}

int hull_keeper_there(void)
{
	int fd = dial();

	if (fd >= 0)
		close(fd);
	return fd >= 0;
}

static int send_all(int fd, const char *data, size_t length)
{
	while (length > 0u) {
		ssize_t sent = send(fd, data, length, MSG_NOSIGNAL);

		if (sent < 0 && errno == EINTR)
			continue;
		if (sent <= 0)
			return -1;
		data += sent;
		length -= (size_t)sent;
	}
	return 0;
}

/* The program, its umask, then its environment, each ended by a NUL. */
int hull_keeper_ask(const char *log)
{
	struct timeval limit = { ASK_MS / 1000, 0 };
	char           program[4096];
	char           mask_text[16];
	char           answer = 0;
	ssize_t        got = readlink("/proc/self/exe", program, sizeof program - 1u);
	mode_t         mask;
	int            fd, good;

	/* One replaced since it began has no name to start it by. */
	if (got <= 0 || (program[got] = '\0', access(program, X_OK) != 0) || (fd = dial()) < 0)
		return 0;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
	umask(mask = umask(077));
	snprintf(mask_text, sizeof mask_text, "%o", (unsigned)mask);
	good = send_all(fd, program, strlen(program) + 1u) == 0 &&
	       send_all(fd, mask_text, strlen(mask_text) + 1u) == 0 &&
	       send_all(fd, "HULL_CORE_LOG=", 14u) == 0 && send_all(fd, log, strlen(log) + 1u) == 0;
	for (char **e = environ; good && *e != NULL; e++)
		if (strncmp(*e, "HULL_CORE_LOG=", 14u) != 0)
			good = send_all(fd, *e, strlen(*e) + 1u) == 0;
	good = good && shutdown(fd, SHUT_WR) == 0 && recv(fd, &answer, 1u, 0) == 1 && answer == 'y';
	close(fd);
	return good;
}

/* --- keeping ---------------------------------------------------------------- */

typedef struct kept_core {
	pid_t pid;                 /* 0: an empty place */
	char  cgroup[4300];
} kept_core;

static kept_core             cores[CORES];
static volatile sig_atomic_t stopping;
static int                   wake[2];

static void on_signal(int number)
{
	int kept = errno;

	if (number != SIGCHLD)
		stopping = 1;
	(void)!write(wake[1], "", 1u);
	errno = kept;
}

static int put(const char *dir, const char *file, const char *text)
{
	char    path[4400];
	ssize_t wrote;
	int     fd;

	snprintf(path, sizeof path, "%s/%s", dir, file);
	if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return -1;
	wrote = write(fd, text, strlen(text));
	close(fd);
	return wrote == (ssize_t)strlen(text) ? 0 : -1;
}

/* An ended core's cgroup and what is empty below it; one holding a process
 * yet -- a kept machine's -- refuses to go, and stays for a later sweep. */
static void sweep(const char *path, unsigned depth)
{
	DIR           *dir = opendir(path);
	struct dirent *entry;

	while (dir != NULL && depth < 16u && (entry = readdir(dir)) != NULL)
		if (entry->d_type == DT_DIR && entry->d_name[0] != '.') {
			char below[4400];

			if ((size_t)snprintf(below, sizeof below, "%s/%s", path, entry->d_name) < sizeof below)
				sweep(below, depth + 1u);
		}
	if (dir != NULL)
		closedir(dir);
	(void)rmdir(path);
}

/* What cores that ended under this keeper or one before it left. */
static void sweep_ended(const char *base)
{
	DIR           *dir = opendir(base);
	struct dirent *entry;

	while (dir != NULL && (entry = readdir(dir)) != NULL) {
		char path[4400];
		int  ours = 0;

		if (strncmp(entry->d_name, "core-", 5u) != 0 ||
		    (size_t)snprintf(path, sizeof path, "%s/%s", base, entry->d_name) >= sizeof path)
			continue;
		for (unsigned i = 0u; i < CORES; i++)
			ours |= cores[i].pid != 0 && strcmp(cores[i].cgroup, path) == 0;
		if (!ours)
			sweep(path, 0u);
	}
	if (dir != NULL)
		closedir(dir);
	/* What root holds of the host's for a benchmark or a guaranteed machine
	 * of theirs goes back now: they are not there to ask, and it stood
	 * until some later such machine of anybody's ended. */
	if (access(HULL_HOLD_STATE, F_OK) == 0 || access(HULL_IOCOST_STATE, F_OK) == 0)
		hull_cgroup_io_off();
}

static int same_namespace(pid_t pid, const char *kind)
{
	char        path[64];
	struct stat theirs;
	struct stat own;

	snprintf(path, sizeof path, "/proc/%ld/ns/%s", (long)pid, kind);
	if (stat(path, &theirs) != 0)
		return 0;
	snprintf(path, sizeof path, "/proc/self/ns/%s", kind);
	return stat(path, &own) == 0 && own.st_ino == theirs.st_ino && own.st_dev == theirs.st_dev;
}

/* Whether this process has every supplementary group of the peer's: a core
 * has those of who starts it, and is replaced by a command with one it
 * lacks, over and over. One more than the peer's is its user's as of a
 * later login. */
static int has_groups_of(int fd)
{
	gid_t     theirs[GROUPS];
	gid_t     own[GROUPS];
	socklen_t size = sizeof theirs;
	int       count = getgroups(GROUPS, own);

	if (count < 0 || getsockopt(fd, SOL_SOCKET, SO_PEERGROUPS, theirs, &size) != 0)
		return 0;
	for (unsigned i = 0u; i < size / sizeof *theirs; i++) {
		int found = theirs[i] == getgid();

		for (int k = 0; k < count && !found; k++)
			found = own[k] == theirs[i];
		if (!found)
			return 0;
	}
	return 1;
}

/* The asker's resource limits into `limits`: NULL, or why a core of this
 * process could not have as much. Read of the asker by the kernel, never
 * taken from what it says. */
static const char *limits_of(pid_t pid, struct rlimit limits[RLIM_NLIMITS])
{
	static const char *const names[] = { "cpu", "fsize", "data", "stack", "core", "rss", "nproc", "nofile",
	                                     "memlock", "as", "locks", "sigpending", "msgqueue", "nice",
	                                     "rtprio", "rttime" };
	static char              why[160];

	for (int i = 0; i < (int)RLIM_NLIMITS; i++) {
		struct rlimit own;

		if (prlimit(pid, i, NULL, &limits[i]) != 0 || getrlimit(i, &own) != 0)
			return "its resource limits cannot be read";
		/* How large a core dump may be stops no machine: the less of the
		 * two, as a service is often given none at all. */
		if (i == RLIMIT_CORE && limits[i].rlim_max > own.rlim_max) {
			limits[i] = own;
			continue;
		}
		if (limits[i].rlim_max > own.rlim_max) {
			snprintf(why, sizeof why, "its %s limit, %llu, is higher than this keeper's, %llu",
			         (size_t)i < sizeof names / sizeof *names ? names[i] : "resource",
			         (unsigned long long)limits[i].rlim_max, (unsigned long long)own.rlim_max);
			return why;
		}
	}
	return NULL;
}

/* Why the asker's core is not for this keeper to start, or NULL. */
static const char *not_ours(int fd, struct rlimit limits[RLIM_NLIMITS])
{
	struct ucred peer;
	socklen_t    size = sizeof peer;

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != getuid())
		return "it is another user's";
	/* In a machine or a container with this socket in view: a core here
	 * would be outside what holds it. */
	if (!same_namespace(peer.pid, "user") || !same_namespace(peer.pid, "mnt") ||
	    !same_namespace(peer.pid, "net") || !same_namespace(peer.pid, "pid"))
		return "it is in namespaces of its own";
	if (peer.gid != getgid() || !has_groups_of(fd))
		return "it has a group this keeper lacks, which has those of when it began";
	return limits_of(peer.pid, limits);
}

/* All a command says, NUL-ended, or NULL where it does not end in time. */
static char *read_ask(int fd, size_t *length)
{
	char           *text = NULL;
	size_t          have = 0u;
	struct timespec began;

	clock_gettime(CLOCK_MONOTONIC, &began);
	for (;;) {
		struct pollfd   ready = { fd, POLLIN, 0 };
		struct timespec now;
		char            piece[65536];
		char           *grown;
		ssize_t         got;
		long            left;

		clock_gettime(CLOCK_MONOTONIC, &now);
		left = ASK_MS - ((now.tv_sec - began.tv_sec) * 1000 + (now.tv_nsec - began.tv_nsec) / 1000000);
		if (left <= 0 || poll(&ready, 1u, (int)left) <= 0)
			break;
		if ((got = recv(fd, piece, sizeof piece, 0)) < 0)
			break;
		if (got == 0) {
			*length = have;
			return text;
		}
		if (have + (size_t)got > ASK_MOST || (grown = realloc(text, have + (size_t)got + 1u)) == NULL)
			break;
		text = grown;
		memcpy(text + have, piece, (size_t)got);
		have += (size_t)got;
		text[have] = '\0';
	}
	free(text);
	return NULL;
}

/* In the child: its cgroup, then what the asker had, then the core. */
static void become_core(const char *cgroup, char *text, size_t length, const struct rlimit *limits)
{
	const char *program = text;
	char       *at = text + strlen(text) + 1u;
	sigset_t    none;
	int         null = open("/dev/null", O_RDWR);

	if (at >= text + length || put(cgroup, "cgroup.procs", "0") != 0)
		_exit(126);
	umask((mode_t)(strtoul(at, NULL, 8) & 0777u));
	at += strlen(at) + 1u;
	clearenv();
	for (; at < text + length; at += strlen(at) + 1u)
		if (strchr(at, '=') != NULL)
			putenv(at);
	for (int i = 0; i < (int)RLIM_NLIMITS; i++)
		(void)setrlimit(i, &limits[i]);
	setsid();
	for (int i = 0; null >= 0 && i < 3; i++)
		dup2(null, i);
	signal(SIGCHLD, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	signal(SIGPIPE, SIG_DFL);
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	execl(program, "hull", "core", (char *)NULL);
	_exit(127);
}

static void serve(int fd, const char *base)
{
	static unsigned long started;
	struct rlimit        limits[RLIM_NLIMITS];
	const char          *why = not_ours(fd, limits);
	char                *text = NULL;
	size_t               length = 0u;
	unsigned             at = 0u;

	/* Read even where it is refused, as what is sent to one that has
	 * closed is an error to the asker. Nothing at all is one that only
	 * looks whether a keeper is there. */
	if ((text = read_ask(fd, &length)) == NULL)
		return;
	while (at < CORES && cores[at].pid != 0)
		at++;
	if (why == NULL && at == CORES)
		why = "as many cores run as are kept here";
	if (why == NULL && text[0] != '/')
		why = "it names no program";
	if (why == NULL) {
		/* A name no core before it had: a kept machine may be in that one. */
		do {
			snprintf(cores[at].cgroup, sizeof cores[at].cgroup, "%.4000s/core-%lu", base, ++started);
		} while (mkdir(cores[at].cgroup, 0755) != 0 && errno == EEXIST && started < 100000ul);
		if (access(cores[at].cgroup, W_OK) != 0)
			why = "a cgroup for its core could not be made";
	}
	if (why == NULL) {
		pid_t pid = fork();

		if (pid == 0)
			become_core(cores[at].cgroup, text, length, limits);
		if (pid < 0)
			why = "a process could not be started";
		else
			cores[at].pid = pid;
	}
	if (why != NULL)
		say("warning", "a core asked for is left to its asker: %s", why);
	else
		say("info", "core %ld started in %s", (long)cores[at].pid, cores[at].cgroup);
	(void)!send(fd, why == NULL ? "y" : "n", 1u, MSG_NOSIGNAL);
	free(text);
}

/* The cgroup its cores' go into, the parent of this one's, `/keeper`. */
static int cores_base(char *base, size_t cap)
{
	char  line[4096] = "";
	char *leaf;
	FILE *file = fopen("/proc/self/cgroup", "re");
	int   found = 0;

	while (file != NULL && !found && fgets(line, sizeof line, file) != NULL)
		found = strncmp(line, "0::/", 4u) == 0;
	if (file != NULL)
		fclose(file);
	line[strcspn(line, "\n")] = '\0';
	if (!found || (leaf = strrchr(line, '/')) == NULL || strcmp(leaf, "/keeper") != 0)
		return -1;
	*leaf = '\0';
	snprintf(base, cap, "/sys/fs/cgroup%s", line + 3);
	return access(base, W_OK);
}

int hull_keeper_run(const char *dir)
{
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	struct sigaction   action = { .sa_handler = on_signal, .sa_flags = SA_RESTART };
	char               base[4200];
	int                listener;

	/* As much as the kernel lets it hold is never another's to take by a
	 * debugger: its limits may be higher than a process of the user's. */
	prctl(PR_SET_DUMPABLE, 0);
	if (cores_base(base, sizeof base) != 0) {
		say("error", "started outside a cgroup .../keeper whose parent is this user's; /etc/init.d/hull makes one");
		return 1;
	}
	if (put(base, "cgroup.subtree_control", "+cpu +memory +pids") != 0) {
		say("error", "%s gives its children no cpu, memory and pids controllers: %s", base, strerror(errno));
		return 1;
	}
	if ((size_t)snprintf(address.sun_path, sizeof address.sun_path, "%s/keeper.sock", dir) >=
	    sizeof address.sun_path) {
		say("error", "%s is too long for a socket's address", dir);
		return 1;
	}
	unlink(address.sun_path);
	umask(077);
	if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0 ||
	    (listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(listener, (struct sockaddr *)&address, sizeof address) != 0 || listen(listener, 16) != 0) {
		say("error", "%s: %s", address.sun_path, strerror(errno));
		return 1;
	}
	sigaction(SIGCHLD, &action, NULL);
	sigaction(SIGTERM, &action, NULL);
	sigaction(SIGINT, &action, NULL);
	signal(SIGPIPE, SIG_IGN);
	say("info", "cores of user %lu start in %s", (unsigned long)getuid(), base);
	sweep_ended(base);
	while (!stopping) {
		struct pollfd fds[2] = { { listener, POLLIN, 0 }, { wake[0], POLLIN, 0 } };
		char          drained[64];
		pid_t         gone;

		if (poll(fds, 2u, -1) < 0 && errno != EINTR)
			break;
		while (read(wake[0], drained, sizeof drained) > 0)
			;
		while ((gone = waitpid(-1, NULL, WNOHANG)) > 0)
			for (unsigned i = 0u; i < CORES; i++)
				if (cores[i].pid == gone) {
					cores[i].pid = 0;
					sweep_ended(base);
				}
		if (fds[0].revents & POLLIN) {
			int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);

			if (fd >= 0) {
				serve(fd, base);
				close(fd);
			}
		}
	}
	/* The cores go on: their machines are nobody's to end but theirs. */
	unlink(address.sun_path);
	return 0;
}
