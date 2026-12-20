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
#include <sys/socket.h>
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

/* Where ssh keeps the connection every dial of a host shares, as its
 * option into `out`: HULL_SSH_CONTROL's, none where that is empty, and
 * where it is unset a socket in the user's runtime directory. A connection
 * a command is many for a script that loops or a window that polls, and
 * an sshd answers many by refusing the whole address, other programs' with
 * it (the NAS, 2026-12-17). ssh's %C is 40 characters and it adds 17 while
 * it makes the socket, of the 107 an address holds. */
static int shared_path(char *out, size_t cap)
{
	static const char leaf[] = "/hull-ssh-%C";
	const char       *control = getenv("HULL_SSH_CONTROL");
	const char       *runtime = getenv("XDG_RUNTIME_DIR");

	if (control != NULL)
		return control[0] != '\0' && (size_t)snprintf(out, cap, "-oControlPath=%s", control) < cap;
	return runtime != NULL && runtime[0] == '/' && strlen(runtime) + sizeof leaf - 3u + 40u + 17u <= 107u &&
	       (size_t)snprintf(out, cap, "-oControlPath=%s%s", runtime, leaf) < cap;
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

static int dial_with(const hull_dial_target *remote, const char *command, int batch,
                     pid_t *ssh_child, int *said)
{
	char        control_path[4200];
	int         shared = shared_path(control_path, sizeof control_path);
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
		char *argv[22];
		int   n = 0;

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
		argv[n++] = "ssh";
		argv[n++] = "-T";
		if (shared) {
			argv[n++] = "-oControlMaster=auto";
			argv[n++] = control_path;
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
		execvp("ssh", argv);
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
	char        control_path[4200];
	char       *ssh[16];
	int         n = 0;

	if (!hull_dial_by_ssh(remote, "this"))
		return 2;
	ssh[n++] = "ssh";
	ssh[n++] = "-T";
	if (shared_path(control_path, sizeof control_path)) {
		ssh[n++] = "-oControlMaster=auto";
		ssh[n++] = control_path;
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
	execvp("ssh", ssh);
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
	return dial_with(remote, "store", 0, NULL, NULL);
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
		return dial_with(remote, "core", batch, ssh_child, said);
	snprintf(command, sizeof command, "%s dial", far);
	return dial_with(remote, command, batch, ssh_child, said);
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
	return dial_with(remote, command, 1, NULL, NULL);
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
