/*
 * hostnet.c -- hull's own bridge on the host's network, and the tools that
 * make it, for a root core's (network bridge). See hostnet.h.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "hostnet.h"

/* Held while hull0 is made or found whole, by any process of root's. */
#define BRIDGE_LOCK "/run/hull-bridge.lock"
/* Locally administered, and "hull". */
#define BRIDGE_MAC  "02:68:75:6c:6c:00"

/* The first of `paths` that is there to run. */
static const char *tool(const char *const *paths)
{
	for (; *paths != NULL; paths++)
		if (access(*paths, X_OK) == 0)
			return *paths;
	return NULL;
}

int hull_hostnet_run(const char *const *argv, char *why, size_t cap)
{
	int     said[2];
	int     status;
	pid_t   pid;
	ssize_t got;

	if (argv[0] == NULL) {
		snprintf(why, cap, "ip or nft, which (network bridge) needs, is not installed");
		return -1;
	}
	if (pipe2(said, O_CLOEXEC) != 0) {
		snprintf(why, cap, "%s: %s", argv[0], strerror(errno));
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);

		if (null < 0 || dup2(null, 0) < 0 || dup2(said[1], 1) < 0 || dup2(said[1], 2) < 0)
			_exit(126);
		syscall(SYS_close_range, 3u, ~0u, 0u);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(said[1]);
	if (pid < 0) {
		close(said[0]);
		snprintf(why, cap, "%s: %s", argv[0], strerror(errno));
		return -1;
	}
	/* Read to the end, keeping the first of it: a single read and a close
	 * killed a tool that writes more than once by SIGPIPE, measured on
	 * Limine's bios-install, which said its first line and died. */
	got = 0;
	for (;;) {
		char    rest[512];
		ssize_t n = (size_t)got < cap - 1u ? read(said[0], why + got, cap - 1u - (size_t)got)
		                                   : read(said[0], rest, sizeof rest);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if ((size_t)got < cap - 1u)
			got += n;
	}
	close(said[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return 0;
	if (got <= 0)
		snprintf(why, cap, "%s failed", argv[0]);
	else {
		why[got] = '\0';
		while (got > 0 && (why[got - 1] == '\n' || why[got - 1] == '\r'))
			why[--got] = '\0';
	}
	return -1;
}

const char *hull_hostnet_ip(void)
{
	static const char *const ips[] = { "/usr/sbin/ip", "/sbin/ip", "/usr/bin/ip", "/bin/ip", NULL };

	return tool(ips);
}

const char *hull_hostnet_nft(void)
{
	static const char *const nfts[] = { "/usr/sbin/nft", "/sbin/nft", "/usr/bin/nft", NULL };

	return tool(nfts);
}

int hull_hostnet_address(const char *address, char out[16])
{
	unsigned a, b, x, y;

	if (address == NULL || sscanf(address, "%u.%u.%u.%u", &a, &b, &x, &y) != 4 || a != 127u ||
	    b != 107u || x > 255u || y < 1u || y > 254u)
		return -1;
	snprintf(out, 16u, "172.30.%u.%u", x, y);
	return 0;
}

const char *hull_hostnet_bridge(char *why, size_t cap)
{
	static pthread_mutex_t made = PTHREAD_MUTEX_INITIALIZER;
	const char            *ip = hull_hostnet_ip();
	const char            *nft = hull_hostnet_nft();
	int                    failed = 0;
	int                    lock;

	pthread_mutex_lock(&made);
	/* And between processes: hull-root is one for each machine, and two at
	 * once each found no bridge and one was refused, "File exists". Where
	 * the file cannot be had, as before it. */
	lock = open(BRIDGE_LOCK, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	while (lock >= 0 && flock(lock, LOCK_EX) != 0 && errno == EINTR)
		;
	/* Its address and its being up are given each time, not only when it
	 * is made: one ended between the steps left a bridge, down and with no
	 * address, that every later machine took for finished. Its MAC too: a
	 * bridge given none has the lowest of its ports', so a machine that
	 * left could take the gateway's with it, and the rest sent to the old
	 * one for more than 8 seconds, all of it lost. */
	{
		const char *add[] = { ip, "link", "add", HULL_BRIDGE, "type", "bridge", NULL };
		const char *mac[] = { ip, "link", "set", HULL_BRIDGE, "address", BRIDGE_MAC, NULL };
		const char *addr[] = { ip, "addr", "replace", BRIDGE_GATEWAY "/15", "dev", HULL_BRIDGE, NULL };
		const char *up[] = { ip, "link", "set", HULL_BRIDGE, "up", NULL };

		failed = (if_nametoindex(HULL_BRIDGE) == 0 && hull_hostnet_run(add, why, cap) != 0) ||
		         hull_hostnet_run(mac, why, cap) != 0 || hull_hostnet_run(addr, why, cap) != 0 ||
		         hull_hostnet_run(up, why, cap) != 0;
	}
	if (!failed) {
		const char *listed[] = { nft, "list", "chain", "ip", "hull", "post", NULL };
		char        rules[4096] = "";

		/* By the rule, not the table, and in one transaction, all of it
		 * or none: a table without it was taken for finished too. */
		if (hull_hostnet_run(listed, rules, sizeof rules) != 0 || strstr(rules, "masquerade") == NULL) {
			const char *whole[] = { nft, "add table ip hull; "
			                        "add chain ip hull post { type nat hook postrouting priority 100 ; }; "
			                        "add rule ip hull post ip saddr " BRIDGE_NETWORK
			                        " oifname != \"" HULL_BRIDGE "\" masquerade", NULL };

			failed = hull_hostnet_run(whole, why, cap) != 0;
		}
	}
	if (!failed) {
		int fd = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY | O_CLOEXEC);

		if (fd < 0 || write(fd, "1", 1u) != 1) {
			snprintf(why, cap, "forwarding cannot be turned on: %s", strerror(errno));
			failed = 1;
		}
		if (fd >= 0)
			close(fd);
	}
	if (lock >= 0)
		close(lock);
	pthread_mutex_unlock(&made);
	return failed ? why : NULL;
}

char *hull_hostnet_resolvers(void)
{
	FILE  *conf = fopen("/etc/resolv.conf", "r");
	char   line[256];
	char  *text = NULL;
	size_t at = 0u;

	errno = 0;
	while (conf != NULL && fgets(line, sizeof line, conf) != NULL) {
		char   server[64];
		char  *grown;
		size_t need;

		if (sscanf(line, "nameserver %63s", server) != 1 || strncmp(server, "127.", 4u) == 0 ||
		    strcmp(server, "::1") == 0)
			continue;
		need = at + strlen(server) + 13u;
		if ((grown = realloc(text, need)) == NULL) {
			free(text);
			fclose(conf);
			errno = ENOMEM;
			return NULL;
		}
		text = grown;
		at += (size_t)snprintf(text + at, need - at, "nameserver %s\n", server);
	}
	if (conf != NULL)
		fclose(conf);
	if (text == NULL)
		errno = 0;
	return text;
}

char *hull_hostnet_resolv_conf(void)
{
	FILE  *conf = fopen("/etc/resolv.conf", "re");
	char  *text = conf != NULL ? malloc(16384u) : NULL;
	size_t n = 0u;

	if (text != NULL)
		n = fread(text, 1u, 16383u, conf);
	if (conf != NULL)
		fclose(conf);
	if (n == 0u) {
		free(text);
		return NULL;
	}
	text[n] = '\0';
	return text;
}

/* --- the relay ------------------------------------------------------------ */

#define RELAY_PENDING 64u    /* questions in flight at once */
#define RELAY_WAIT_MS 5000   /* how long one waits for its answer */
#define RELAY_STREAMS 16u    /* TCP connections relayed at once */
#define RELAY_IDLE_MS 30000  /* how long one may sit with nothing sent */

typedef struct pending {
	int                     fd;      /* to the upstream, or -1 */
	struct sockaddr_storage asker;
	socklen_t               asker_length;
	uint64_t                deadline;
} pending;

static int                     relay_fd = -1;
static int                     relay_listen = -1;
static unsigned                relay_streams;   /* under streams_lock */
static pthread_mutex_t         streams_lock = PTHREAD_MUTEX_INITIALIZER;
static struct sockaddr_storage upstream;
static socklen_t               upstream_length;

static uint64_t relay_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* The first nameserver of the host's resolv.conf, any, its loopback too:
 * the relay is on the host, where that is reachable. 0, or -1. */
static int first_resolver(void)
{
	FILE *conf = fopen("/etc/resolv.conf", "r");
	char  line[256];
	char  server[64];
	int   found = 0;

	while (conf != NULL && !found && fgets(line, sizeof line, conf) != NULL) {
		struct sockaddr_in  *v4 = (struct sockaddr_in *)&upstream;
		struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&upstream;

		if (sscanf(line, "nameserver %63s", server) != 1)
			continue;
		memset(&upstream, 0, sizeof upstream);
		if (inet_pton(AF_INET, server, &v4->sin_addr) == 1) {
			v4->sin_family  = AF_INET;
			v4->sin_port    = htons(53);
			upstream_length = sizeof *v4;
			found = 1;
		} else if (inet_pton(AF_INET6, server, &v6->sin6_addr) == 1) {
			v6->sin6_family = AF_INET6;
			v6->sin6_port   = htons(53);
			upstream_length = sizeof *v6;
			found = 1;
		}
	}
	if (conf != NULL)
		fclose(conf);
	return found ? 0 : -1;
}

/* Questions in on relay_fd, each passed up on a socket of its own, so its
 * answer comes back on that one and goes to whoever asked; one unanswered
 * in RELAY_WAIT_MS is dropped, as a lost datagram is, and the asker's
 * resolver asks again. */
static void *relay(void *arg)
{
	pending table[RELAY_PENDING];
	uint8_t packet[65535];    /* any datagram, so an EDNS answer is never cut */

	(void)arg;
	for (unsigned i = 0u; i < RELAY_PENDING; i++)
		table[i].fd = -1;
	for (;;) {
		struct pollfd fds[1u + RELAY_PENDING];
		unsigned      which[1u + RELAY_PENDING];
		nfds_t        n = 1u;
		uint64_t      now = relay_now();

		fds[0].fd     = relay_fd;
		fds[0].events = POLLIN;
		for (unsigned i = 0u; i < RELAY_PENDING; i++) {
			if (table[i].fd < 0)
				continue;
			if (now >= table[i].deadline) {
				close(table[i].fd);
				table[i].fd = -1;
				continue;
			}
			fds[n].fd     = table[i].fd;
			fds[n].events = POLLIN;
			which[n++]    = i;
		}
		if (poll(fds, n, 1000) <= 0)
			continue;
		for (nfds_t k = 1u; k < n; k++) {
			pending *p = &table[which[k]];
			ssize_t  got;

			if ((fds[k].revents & (POLLIN | POLLERR | POLLHUP)) == 0)
				continue;
			got = recv(p->fd, packet, sizeof packet, 0);
			if (got > 0)
				sendto(relay_fd, packet, (size_t)got, 0, (struct sockaddr *)&p->asker,
				       p->asker_length);
			close(p->fd);
			p->fd = -1;
		}
		if ((fds[0].revents & POLLIN) != 0) {
			pending *p = NULL;
			ssize_t  got;
			struct sockaddr_storage asker;
			socklen_t               length = sizeof asker;

			got = recvfrom(relay_fd, packet, sizeof packet, 0, (struct sockaddr *)&asker, &length);
			if (got < 12)
				continue;
			for (unsigned i = 0u; i < RELAY_PENDING && p == NULL; i++)
				if (table[i].fd < 0)
					p = &table[i];
			if (p == NULL)
				continue;    /* full: dropped, and asked again */
			p->fd = socket(upstream.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
			if (p->fd < 0)
				continue;
			if (connect(p->fd, (struct sockaddr *)&upstream, upstream_length) != 0 ||
			    send(p->fd, packet, (size_t)got, 0) != got) {
				close(p->fd);
				p->fd = -1;
				continue;
			}
			p->asker        = asker;
			p->asker_length = length;
			p->deadline     = relay_now() + RELAY_WAIT_MS;
		}
	}
	return NULL;
}

/* One TCP connection from a machine, its bytes copied both ways to a
 * connection of its own to the upstream, so its length-prefixed queries
 * and their answers pass as they are, several on one connection too (RFC
 * 7766). It ends with either side's close, or RELAY_IDLE_MS with nothing
 * from either, which a send stuck on an asker that reads nothing is held
 * to as well. */
static void *relay_stream(void *arg)
{
	int            asker = (int)(intptr_t)arg;
	int            up = socket(upstream.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct timeval idle = { .tv_sec = RELAY_IDLE_MS / 1000 };
	uint8_t        buffer[4096];

	if (up >= 0 &&
	    setsockopt(up, SOL_SOCKET, SO_SNDTIMEO, &idle, sizeof idle) == 0 &&
	    setsockopt(asker, SOL_SOCKET, SO_SNDTIMEO, &idle, sizeof idle) == 0 &&
	    connect(up, (struct sockaddr *)&upstream, upstream_length) == 0) {
		for (;;) {
			struct pollfd fds[2] = { { .fd = asker, .events = POLLIN },
			                         { .fd = up, .events = POLLIN } };
			int           from;
			ssize_t       got;

			if (poll(fds, 2, RELAY_IDLE_MS) <= 0)
				break;
			from = fds[0].revents != 0 ? 0 : 1;
			got  = recv(fds[from].fd, buffer, sizeof buffer, 0);
			if (got <= 0 || send(fds[1 - from].fd, buffer, (size_t)got, MSG_NOSIGNAL) != got)
				break;
		}
	}
	if (up >= 0)
		close(up);
	close(asker);
	pthread_mutex_lock(&streams_lock);
	relay_streams--;
	pthread_mutex_unlock(&streams_lock);
	return NULL;
}

/* Connections in on relay_listen, each given a thread of its own, at most
 * RELAY_STREAMS at once; one past that is closed, and the asker's
 * resolver tries again or another server. */
static void *relay_accept(void *arg)
{
	(void)arg;
	for (;;) {
		int       asker = accept4(relay_listen, NULL, NULL, SOCK_CLOEXEC);
		int       taken = 0;
		pthread_t thread;

		if (asker < 0) {
			if (errno != EINTR && errno != ECONNABORTED)
				poll(NULL, 0, 100);    /* EMFILE and its kind: not a spin */
			continue;
		}
		pthread_mutex_lock(&streams_lock);
		if (relay_streams < RELAY_STREAMS) {
			relay_streams++;
			taken = 1;
		}
		pthread_mutex_unlock(&streams_lock);
		if (taken && pthread_create(&thread, NULL, relay_stream, (void *)(intptr_t)asker) == 0) {
			pthread_detach(thread);
			continue;
		}
		if (taken) {
			pthread_mutex_lock(&streams_lock);
			relay_streams--;
			pthread_mutex_unlock(&streams_lock);
		}
		close(asker);
	}
	return NULL;
}

int hull_hostnet_relay_sockets(int *udp, int *tcp)
{
	struct sockaddr_in at = { .sin_family = AF_INET, .sin_port = htons(53) };
	int                one = 1;

	*udp = -1;
	*tcp = -1;
	inet_pton(AF_INET, BRIDGE_GATEWAY, &at.sin_addr);
	if ((*udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0 ||
	    setsockopt(*udp, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
	    setsockopt(*udp, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) != 0 ||
	    bind(*udp, (struct sockaddr *)&at, sizeof at) != 0 ||
	    (*tcp = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    setsockopt(*tcp, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
	    setsockopt(*tcp, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) != 0 ||
	    bind(*tcp, (struct sockaddr *)&at, sizeof at) != 0 || listen(*tcp, 16) != 0) {
		int saved = errno;

		if (*udp >= 0)
			close(*udp);
		if (*tcp >= 0)
			close(*tcp);
		*udp = -1;
		*tcp = -1;
		errno = saved;
		return -1;
	}
	return 0;
}

static pthread_mutex_t relay_started = PTHREAD_MUTEX_INITIALIZER;

int hull_hostnet_relay_running(void)
{
	int running;

	pthread_mutex_lock(&relay_started);
	running = relay_fd >= 0;
	pthread_mutex_unlock(&relay_started);
	return running;
}

/* The relay's threads on `udp` and `tcp`, bound already, under
 * relay_started: NULL, or why, the sockets then closed. */
static const char *serve_relay(int udp, int tcp, char *why, size_t cap)
{
	pthread_t thread;

	if (first_resolver() != 0) {
		snprintf(why, cap, "the host's resolv.conf names no nameserver for hull0's relay");
		close(udp);
		close(tcp);
		return why;
	}
	relay_fd     = udp;
	relay_listen = tcp;
	if (pthread_create(&thread, NULL, relay, NULL) != 0) {
		snprintf(why, cap, "hull0's DNS relay: %s", strerror(errno));
		close(relay_fd);
		close(relay_listen);
		relay_fd     = -1;
		relay_listen = -1;
		return why;
	}
	pthread_detach(thread);
	/* Without TCP the UDP half still answers, as it did. */
	if (pthread_create(&thread, NULL, relay_accept, NULL) == 0)
		pthread_detach(thread);
	return NULL;
}

const char *hull_hostnet_relay_given(int udp, int tcp, char *why, size_t cap)
{
	const char *reason = NULL;

	pthread_mutex_lock(&relay_started);
	if (relay_fd >= 0) {
		close(udp);
		close(tcp);
	} else {
		reason = serve_relay(udp, tcp, why, cap);
	}
	pthread_mutex_unlock(&relay_started);
	return reason;
}

const char *hull_hostnet_relay(char *why, size_t cap)
{
	const char *reason = NULL;
	int         udp;
	int         tcp;

	pthread_mutex_lock(&relay_started);
	if (relay_fd < 0) {
		if (hull_hostnet_relay_sockets(&udp, &tcp) != 0) {
			snprintf(why, cap, "hull0's DNS relay: %s", strerror(errno));
			reason = why;
		} else {
			reason = serve_relay(udp, tcp, why, cap);
		}
	}
	pthread_mutex_unlock(&relay_started);
	return reason;
}
