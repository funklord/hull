/*
 * dial.c -- a core on another host, reached over ssh. See dial.h.
 *
 * Hull writes no network protocol of its own (section 4.10): the frontend
 * runs ssh, whose keys and encryption do the work, and at the far end
 * `hull dial` joins ssh's stdin and stdout to the core's socket there,
 * starting a core as a local frontend would, so hull's own protocol
 * crosses unchanged. Docker's `docker system dial-stdio` is the same
 * shape. It beats the `ssh -L` this entry first named: the far socket's
 * path, which rests on the far side's XDG_RUNTIME_DIR, need not be known
 * here, no socket file is left here, and a core is started there.
 *
 * Or over fuzznet (#fuzznet-hosts): hull-fuzznet, beside this program, is
 * run in ssh's place and carries the same messages by calls between the two
 * hosts' nodes. A connection to a core goes that way, and one that answers
 * the store's commands (store_dial.c). What hands a command line to the far
 * host's shell goes by ssh alone, as fuzznet gives nobody a shell.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dial.h"

int hull_dial_parse(const char *url, hull_dial_target *out, char *why, size_t cap)
{
	const char *at = url;
	const char *slash;
	const char *colon;
	const char *host;
	size_t      length;

	memset(out, 0, sizeof *out);
	out->fuzznet = strncmp(at, "fuzznet://", 10u) == 0;
	if (!out->fuzznet && strncmp(at, "ssh://", 6u) != 0) {
		snprintf(why, cap, "-H takes ssh://[USER@]HOST[:PORT][/DIR] or fuzznet://HOST[/DIR], not %s", url);
		return -1;
	}
	at += out->fuzznet ? 10 : 6;
	slash = strchr(at, '/');
	length = slash != NULL ? (size_t)(slash - at) : strlen(at);
	if (out->fuzznet && strcspn(at, "@:") < length) {
		snprintf(why, cap, "%s: a fuzznet host has no user or port: its name, or its key", url);
		return -1;
	}
	host = memchr(at, '@', length);
	host = host != NULL ? host + 1 : at;
	colon = memchr(host, ':', length - (size_t)(host - at));
	if (colon != NULL) {
		size_t digits = length - (size_t)(colon + 1 - at);

		if (digits == 0u || digits >= sizeof out->port ||
		    strspn(colon + 1, "0123456789") < digits) {
			snprintf(why, cap, "%s: the port is not a number", url);
			return -1;
		}
		memcpy(out->port, colon + 1, digits);
		length = (size_t)(colon - at);
	}
	/* ssh would take a leading dash for an option. */
	if (length == 0u || host == at + length || length >= sizeof out->destination || at[0] == '-') {
		snprintf(why, cap, "%s: no host", url);
		return -1;
	}
	memcpy(out->destination, at, length);
	if (slash != NULL && slash[1] != '\0') {
		if (strlen(slash) >= sizeof out->dir) {
			snprintf(why, cap, "%s: the directory is too long", url);
			return -1;
		}
		strcpy(out->dir, slash);
	}
	return 0;
}

/* --- the connections every dial of a host shares ------------------------- */

/* A connection a command is many for a script that loops or a window that
 * polls, and an sshd answers many by refusing the whole address, other
 * programs' with it (the NAS, 2026-12-17): so they share one, ssh's
 * ControlMaster. An sshd gives one connection ten sessions, though
 * (MaxSessions), and a long run holds one: from the eleventh on each was a
 * login of its own again, and 3 of 24 runs started together were dropped
 * before a word was said (claude-guidelines, 2026-12-20). So a dial takes a
 * seat on a connection, SEATS to each, the first with one free, and those
 * that come together to a connection not made yet wait for the one that
 * makes it. A seat is a lock on a byte of a file beside the sockets, which
 * ends with the process that holds it however that ends. */
#define SEATS       8u
#define CONNECTIONS 32u
#define MAKING      1024   /* the byte that says a connection is being made, and those after */
#define MAKING_MS   12000

typedef struct connection {
	char path[4200];    /* its socket, "" where a connection is not shared */
	char option[4300];
	int  known;         /* the path is the socket's own and no pattern of ssh's */
	int  locks;         /* the file of the seats, or -1 */
	int  number;
} connection;

static int lock_byte(int fd, off_t at, short type, int wait)
{
	struct flock lock = { .l_type = type, .l_whence = SEEK_SET, .l_start = at, .l_len = 1 };

	return fcntl(fd, wait ? F_OFD_SETLKW : F_OFD_SETLK, &lock);
}

/* Connection `c->number` of the host's: HULL_SSH_CONTROL's, not shared
 * where that is empty, and where it is unset a socket in the user's runtime
 * directory, named after the host as it was given. ssh adds 17 characters
 * while it makes one, of the 107 an address holds. */
static void name_connection(connection *c, const hull_dial_target *remote)
{
	const char        *control = getenv("HULL_SSH_CONTROL");
	const char        *runtime = getenv("XDG_RUNTIME_DIR");
	char               which[16] = "";
	unsigned long long hash = 14695981039346656037ull;   /* FNV-1a */

	c->path[0] = '\0';
	if (c->number > 0)
		snprintf(which, sizeof which, ".%d", c->number);
	c->known = control == NULL;
	if (control != NULL) {
		if (control[0] != '\0' && strlen(control) + 4u < sizeof c->path)
			snprintf(c->path, sizeof c->path, "%s%s", control, which);
	} else if (runtime != NULL && runtime[0] == '/') {
		for (const char *at = remote->destination; *at != '\0'; at++)
			hash = (hash ^ (unsigned char)*at) * 1099511628211ull;
		hash = (hash ^ ':') * 1099511628211ull;
		for (const char *at = remote->port; *at != '\0'; at++)
			hash = (hash ^ (unsigned char)*at) * 1099511628211ull;
		if (strlen(runtime) + sizeof "/hull-ssh-" + 16u + 3u + 17u <= 107u)
			snprintf(c->path, sizeof c->path, "%s/hull-ssh-%016llx%s", runtime, hash, which);
	}
	snprintf(c->option, sizeof c->option, "-oControlPath=%s", c->path);
}

/* Whether a master answers on the connection's socket. */
static int is_made(const connection *c)
{
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	int                fd;
	int                made;

	if (strlen(c->path) >= sizeof address.sun_path)
		return 0;
	strcpy(address.sun_path, c->path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	made = fd >= 0 && connect(fd, (const struct sockaddr *)&address, sizeof address) == 0;
	if (fd >= 0)
		close(fd);
	return made;
}

/* A seat on the first connection with one free, held by `c->locks`; with
 * none to be had, or no file for them, the first connection and no seat. */
static void take_seat(connection *c, const hull_dial_target *remote)
{
	char file[4300];

	c->number = 0;
	c->locks = -1;
	name_connection(c, remote);
	if (c->path[0] == '\0')
		return;
	/* A user's own pattern names the socket after the host by ssh's
	 * letters, which are not known here, and a file by them would be one
	 * for all hosts: seats are the runtime directory's alone. */
	if (!c->known)
		return;
	snprintf(file, sizeof file, "%s.seats", c->path);
	c->locks = open(file, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (c->locks < 0)
		return;
	for (unsigned n = 0u; n < CONNECTIONS; n++)
		for (unsigned seat = 0u; seat < SEATS; seat++)
			if (lock_byte(c->locks, (off_t)(n * SEATS + seat), F_WRLCK, 0) == 0) {
				c->number = (int)n;
				name_connection(c, remote);
				return;
			}
}

static void pause_ms(long ms)
{
	struct timespec t = { ms / 1000, ms % 1000 * 1000000L };

	nanosleep(&t, NULL);
}

/* ssh with `argv` in this process's place, as far as anybody can tell: it
 * is this one's child, while this one keeps the seat, and ends with it;
 * this one's status is its. Returns only where ssh cannot be started. */
static int run_ssh(connection *c, char **argv)
{
	const off_t making = MAKING + c->number;
	int         is_making = 0;
	int         status = 0;
	pid_t       parent = getpid();
	pid_t       child;

	if (c->locks < 0) {
		execvp("ssh", argv);
		return -1;
	}
	if (!is_made(c)) {
		/* One makes it, and the others wait until it has or cannot: where
		 * it could not, they try at once and not in turn, each ten seconds
		 * of a host that is off. */
		is_making = lock_byte(c->locks, making, F_WRLCK, 0) == 0;
		if (!is_making) {
			lock_byte(c->locks, making, F_WRLCK, 1);
			lock_byte(c->locks, making, F_UNLCK, 0);
		}
	}
	child = fork();
	if (child == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		if (getppid() != parent)
			_exit(1);
		execvp("ssh", argv);
		fprintf(stderr, "hull: ssh: %s\n", strerror(errno));
		_exit(127);
	}
	if (child < 0)
		return -1;
	/* The seat is all this process keeps, and its stderr: the connection's
	 * ends are ssh's, and whatever else the program had open, its own end
	 * of this very connection among it, went with the exec this stands in
	 * for. Held here, ssh would never read that the program had gone. */
	close(0);
	close(1);
	if (c->locks > 3)
		close_range(3u, (unsigned)c->locks - 1u, 0);
	close_range((unsigned)c->locks + 1u, ~0u, 0);
	for (int waited = 0; is_making; waited += 25) {
		pid_t ended = waitpid(child, &status, WNOHANG);

		if (ended != 0 || waited >= MAKING_MS || is_made(c)) {
			lock_byte(c->locks, making, F_UNLCK, 0);
			is_making = 0;
			if (ended == child)
				_exit(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
		} else {
			pause_ms(25);
		}
	}
	while (waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	_exit(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
}

int hull_dial_by_ssh(const hull_dial_target *remote, const char *what)
{
	if (!remote->fuzznet)
		return 1;
	fprintf(stderr, "hull: %s needs a command run on the far host, which goes by ssh: "
	        "-H fuzznet://%s carries the core's messages alone\n", what, remote->destination);
	return 0;
}

/* hull-fuzznet beside this program, or on PATH; HULL_FUZZNET names another. */
static const char *fuzznet_program(char *out, size_t cap)
{
	const char *given = getenv("HULL_FUZZNET");
	ssize_t     n;
	char       *slash;

	if (given != NULL && given[0] != '\0')
		return given;
	n = readlink("/proc/self/exe", out, cap - 1u);
	if (n > 0) {
		out[n] = '\0';
		slash = strrchr(out, '/');
		if (slash != NULL && (size_t)(slash - out) + sizeof "/hull-fuzznet" <= cap) {
			strcpy(slash, "/hull-fuzznet");
			if (access(out, X_OK) == 0)
				return out;
		}
	}
	return "hull-fuzznet";
}

/* ssh to `remote` running `command`, its ends a socket's. A dial with
 * `shared` takes a seat on the host's shared connection; one without logs
 * in alone, so that what it learns of the link is this dial's own. */
static int dial_with(const hull_dial_target *remote, const char *command, int batch,
                     int shared_connection, pid_t *ssh_child, int *said)
{
	int         pair[2];
	int         words[2] = { -1, -1 };
	pid_t       child;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
		return -1;
	if (said != NULL && pipe2(words, O_CLOEXEC | O_NONBLOCK) != 0) {
		close(pair[0]);
		close(pair[1]);
		return -1;
	}
	child = fork();
	if (child < 0) {
		if (said != NULL) {
			close(words[0]);
			close(words[1]);
		}
		close(pair[0]);
		close(pair[1]);
		return -1;
	}
	if (child == 0) {
		char      *argv[22];
		int        n = 0;
		connection shared;

		if (dup2(pair[1], 0) < 0 || dup2(pair[1], 1) < 0 ||
		    (said != NULL && dup2(words[1], 2) < 0))
			_exit(126);
		if (remote->fuzznet) {
			char        room[4200];
			const char *program = fuzznet_program(room, sizeof room);

			execlp(program, "hull-fuzznet", "dial", remote->destination, command, (char *)NULL);
			fprintf(stderr, "hull: hull-fuzznet, which reaches fuzznet://%s: %s%s\n",
			        remote->destination, strerror(errno),
			        errno == ENOENT ? ": install it" : "");
			_exit(127);
		}
		if (shared_connection) {
			take_seat(&shared, remote);
		} else {
			shared.path[0] = '\0';
			shared.locks = -1;
			shared.number = 0;
		}
		argv[n++] = "ssh";
		argv[n++] = "-T";
		if (shared.path[0] != '\0') {
			argv[n++] = "-oControlMaster=auto";
			argv[n++] = shared.option;
			argv[n++] = "-oControlPersist=60";
		}
		/* A host that is off says nothing, and TCP waits two minutes for
		 * it: a caller with another to try wants to know. */
		argv[n++] = "-oConnectTimeout=10";
		if (batch) {
			argv[n++] = "-oBatchMode=yes";
			argv[n++] = "-oServerAliveInterval=15";
			argv[n++] = "-oServerAliveCountMax=3";
		}
		if (remote->port[0] != '\0') {
			argv[n++] = "-p";
			argv[n++] = (char *)remote->port;
		}
		argv[n++] = "--";
		argv[n++] = (char *)remote->destination;
		argv[n++] = (char *)command;
		argv[n] = NULL;
		run_ssh(&shared, argv);
		fprintf(stderr, "hull: ssh: %s\n", strerror(errno));
		_exit(127);
	}
	close(pair[1]);
	if (said != NULL) {
		close(words[1]);
		*said = words[0];
	}
	if (ssh_child != NULL)
		*ssh_child = child;
	return pair[0];
}

size_t hull_dial_quote(char *out, size_t cap, const char *word)
{
	size_t at = 0u;

	/* Each word single-quoted, a quote in one closed, escaped and opened
	 * again; the length it would take, as snprintf says it. */
	if (at < cap)
		out[at] = '\'';
	at++;
	for (const char *c = word; *c != '\0'; c++) {
		const char *put = *c == '\'' ? "'\\''" : NULL;
		size_t      n = put != NULL ? 4u : 1u;

		for (size_t k = 0u; k < n; k++, at++)
			if (at < cap)
				out[at] = put != NULL ? put[k] : *c;
	}
	if (at < cap)
		out[at] = '\'';
	at++;
	if (cap > 0u)
		out[at < cap ? at : cap - 1u] = '\0';
	return at;
}

int hull_dial_exec_command(const hull_dial_target *remote, const char *command)
{
	connection  shared;
	char       *ssh[16];
	int         n = 0;

	if (!hull_dial_by_ssh(remote, "this"))
		return 2;
	take_seat(&shared, remote);
	ssh[n++] = "ssh";
	ssh[n++] = "-T";
	if (shared.path[0] != '\0') {
		ssh[n++] = "-oControlMaster=auto";
		ssh[n++] = shared.option;
		ssh[n++] = "-oControlPersist=60";
	}
	ssh[n++] = "-oConnectTimeout=10";
	if (remote->port[0] != '\0') {
		ssh[n++] = "-p";
		ssh[n++] = (char *)remote->port;
	}
	ssh[n++] = "--";
	ssh[n++] = (char *)remote->destination;
	ssh[n++] = (char *)command;
	ssh[n] = NULL;
	run_ssh(&shared, ssh);
	fprintf(stderr, "hull: ssh: %s\n", strerror(errno));
	return 127;
}

int hull_dial_exec(const hull_dial_target *remote, int argc, char **argv)
{
	const char *far = getenv("HULL_REMOTE_HULL");
	char       *command;
	size_t      cap = 2u;
	size_t      at;

	if (far == NULL || far[0] == '\0')
		far = "hull";
	cap += strlen(far);
	for (int i = 0; i < argc; i++)
		cap += hull_dial_quote(NULL, 0u, argv[i]) + 1u;
	command = malloc(cap);
	if (command == NULL)
		return 125;
	at = (size_t)snprintf(command, cap, "%s", far);
	for (int i = 0; i < argc; i++) {
		command[at++] = ' ';
		at += hull_dial_quote(command + at, cap - at, argv[i]);
	}
	return hull_dial_exec_command(remote, command);
}

int hull_dial_store(const hull_dial_target *remote)
{
	return dial_with(remote, "store", 0, 1, NULL, NULL);
}

int hull_dial_host(const hull_dial_target *remote)
{
	return hull_dial_host_child(remote, NULL);
}

static int dial_core_of(const hull_dial_target *remote, int batch, pid_t *ssh_child, int *said)
{
	const char *far = getenv("HULL_REMOTE_HULL");
	char        command[1100];

	if (far == NULL || far[0] == '\0')
		far = "hull";
	if (remote->fuzznet)
		return dial_with(remote, "core", batch, 1, ssh_child, said);
	snprintf(command, sizeof command, "%s dial", far);
	return dial_with(remote, command, batch, 1, ssh_child, said);
}

int hull_dial_host_child(const hull_dial_target *remote, pid_t *ssh_child)
{
	return dial_core_of(remote, 0, ssh_child, NULL);
}

int hull_dial_host_quiet(const hull_dial_target *remote, pid_t *ssh_child, int *said)
{
	return dial_core_of(remote, 1, ssh_child, said);
}

int hull_dial_broker(const hull_dial_target *remote)
{
	const char *far = getenv("HULL_REMOTE_HULL");
	char        command[2400];
	size_t      at;

	if (!hull_dial_by_ssh(remote, "a broker"))
		return -1;
	if (far == NULL || far[0] == '\0')
		far = "hull";
	/* A shell reads this at the far end, so the directory is quoted; a
	 * forced command there takes no notice of it. */
	at = (size_t)snprintf(command, sizeof command, "%s broker-dial --dir '", far);
	for (const char *c = remote->dir; *c != '\0' && at + 6u < sizeof command; c++) {
		if (*c == '\'') {
			memcpy(command + at, "'\\''", 4u);
			at += 4u;
		} else {
			command[at++] = *c;
		}
	}
	command[at++] = '\'';
	command[at] = '\0';
	/* Not on the host's shared connection: one made before a cut outlives
	 * the sshd it came by, and over a network gone quiet a session asked
	 * of it waits for the keepalive, not ConnectTimeout. A broker out of
	 * reach is 75 at once, and only a login of this dial's can say so
	 * (section 4.12). */
	return dial_with(remote, command, 1, 0, NULL, NULL);
}

/* Every byte of `n` to `fd`: 0, or -1. */
static int write_all(int fd, const char *data, size_t n)
{
	while (n > 0u) {
		ssize_t wrote = write(fd, data, n);

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return -1;
		data += wrote;
		n -= (size_t)wrote;
	}
	return 0;
}

int hull_dial_pump(int fd)
{
	struct pollfd fds[2] = { { 0, POLLIN, 0 }, { fd, POLLIN, 0 } };
	static char   buffer[65536];

	signal(SIGPIPE, SIG_IGN);
	for (;;) {
		if (poll(fds, 2u, -1) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		if (fds[0].fd >= 0 && fds[0].revents != 0) {
			ssize_t n = read(0, buffer, sizeof buffer);

			if (n < 0 && errno == EINTR)
				continue;
			/* The frontend gone: the core reads its end, as of a local one. */
			if (n <= 0) {
				shutdown(fd, SHUT_WR);
				fds[0].fd = -1;
			} else if (write_all(fd, buffer, (size_t)n) != 0) {
				return 1;
			}
		}
		if (fds[1].revents != 0) {
			ssize_t n = read(fd, buffer, sizeof buffer);

			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				return 0;
			if (write_all(1, buffer, (size_t)n) != 0)
				return 1;
		}
	}
}
