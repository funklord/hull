/*
 * line.c -- the core's serial lines (line.h): one thread relays every
 * line's bytes, each port's to every other port, a port's own buffer
 * bounding what waits for it. A port too slow to take what waits loses
 * what comes after, counted, as a UART overruns; the others go on. A CAN
 * bus (`can`) is a line whose ports are given whole frames or none.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/can.h>
#include <linux/can/error.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "line.h"

#define MAX_LINES      64
#define MAX_LINE_PORTS 16
#define PORT_BUFFER    16384

typedef struct port {
	int           fd;              /* -1: a free slot */
	unsigned char out[PORT_BUFFER];
	size_t        waiting;
	unsigned long dropped;
	int           acknowledges;    /* a CAN bus's: others' frames */
	int           active;          /* and spoils those at another rate */
	uint32_t      rate;            /* its bit/s, 0 any */
	int           told;            /* of the others, its own frames: -1 not yet */
} port;

typedef struct line {
	char name[64];
	char path[108];
	int  can;              /* a CAN bus */
	int  listener;
	port ports[MAX_LINE_PORTS];
} line;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static line           *lines[MAX_LINES];
static int             running;
static int             wake[2] = { -1, -1 };
static void          (*logger)(int level, const char *text);

void hull_line_logger(void (*log)(int level, const char *text))
{
	logger = log;
}

static void say_log(int level, const char *format, ...)
{
	char    text[512];
	va_list args;

	if (logger == NULL)
		return;
	va_start(args, format);
	vsnprintf(text, sizeof text, format, args);
	va_end(args);
	logger(level, text);
}

static void say(char *why, size_t cap, const char *text)
{
	if (why != NULL && cap > 0u)
		snprintf(why, cap, "%s", text);
}

/* A line's name: what a segment's may be, a label's letters. */
static int valid(const char *name)
{
	size_t n = strlen(name);

	if (n == 0u || n > 40u)
		return 0;
	for (const char *c = name; *c != '\0'; c++)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_'))
			return 0;
	return 1;
}

static const char *kind_of(int can)
{
	return can ? "CAN bus" : "serial line";
}

static int path_of(int can, const char *name, char *out, size_t cap)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");

	if (!valid(name) || runtime == NULL || runtime[0] != '/')
		return -1;
	return (size_t)snprintf(out, cap, "%s/hull/%s/%s.sock", runtime, can ? "can" : "lines", name) < cap ? 0 : -1;
}

int hull_line_path(const char *name, char *out, size_t cap)
{
	return path_of(0, name, out, cap);
}

int hull_can_path(const char *name, char *out, size_t cap)
{
	return path_of(1, name, out, cap);
}

static void close_port(line *l, port *p)
{
	if (p->dropped > 0u)
		say_log(2, "%s %s: a port closed having lost %lu bytes it took too slowly",
		        kind_of(l->can), l->name, p->dropped);
	else
		say_log(0, "%s %s: a port closed", kind_of(l->can), l->name);
	close(p->fd);
	p->fd = -1;
	p->waiting = 0u;
	p->dropped = 0u;
}

static int add_port(line *l, int fd, int acknowledges)
{
	for (unsigned i = 0u; i < MAX_LINE_PORTS; i++) {
		if (l->ports[i].fd < 0) {
			l->ports[i].fd = fd;
			l->ports[i].waiting = 0u;
			l->ports[i].dropped = 0u;
			l->ports[i].acknowledges = acknowledges;
			l->ports[i].active = 0;
			l->ports[i].rate = 0u;
			l->ports[i].told = -1;
			fcntl(fd, F_SETFL, O_NONBLOCK);
			return 0;
		}
	}
	return -1;
}

/* Whether two ports of a CAN bus understand each other: a hundredth apart
 * is what a bit's timing bears. A serial line's always do. */
static int same_rate(const port *a, const port *b)
{
	uint32_t apart = a->rate > b->rate ? a->rate - b->rate : b->rate - a->rate;

	return a->rate == 0u || b->rate == 0u || apart <= a->rate / 100u;
}

/* What port `from` sent, given to every other port of its line. */
static void spread(line *l, unsigned from, int to_all, const unsigned char *bytes, size_t n)
{
	for (unsigned i = 0u; i < MAX_LINE_PORTS; i++) {
		port  *p = &l->ports[i];
		size_t room;

		if (i == from || p->fd < 0 || (!to_all && !same_rate(&l->ports[from], p)))
			continue;
		room = sizeof p->out - p->waiting;
		if (room < n) {
			if (p->dropped == 0u)
				say_log(2, "%s %s: a port takes too slowly, %zu bytes waiting for it; "
				        "what more comes is lost until it catches up", l->name, p->waiting);
			p->dropped += n - room;
		}
		if (room < n && l->can)
			continue;      /* a frame is not cut */
		memcpy(p->out + p->waiting, bytes, n < room ? n : room);
		p->waiting += n < room ? n : room;
	}
}

static void flush(line *l, port *p)
{
	while (p->waiting > 0u) {
		ssize_t n = send(p->fd, p->out, l->can ? sizeof(struct can_frame) : p->waiting, MSG_NOSIGNAL | MSG_DONTWAIT);

		if (n <= 0) {
			if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
				close_port(l, p);
			return;
		}
		memmove(p->out, p->out + n, p->waiting - (size_t)n);
		p->waiting -= (size_t)n;
	}
}

/* A record from a CAN bus's port: a frame, or whether it acknowledges. */
static void hear_record(line *l, unsigned from, const unsigned char *bytes, size_t n)
{
	struct can_frame frame;

	if (n != sizeof frame) {
		say_log(2, "CAN bus %s: a record of %zu bytes is not a frame, and goes nowhere", l->name, n);
		return;
	}
	memcpy(&frame, bytes, sizeof frame);
	if (frame.can_id & CAN_ERR_FLAG) {
		port *p = &l->ports[from];

		if (frame.data[2] != 0u) {     /* a frame was spoilt, for all to count */
			spread(l, from, 1, bytes, n);
			return;
		}
		p->acknowledges = frame.data[0] != 0u;
		p->active = frame.data[1] != 0u;
		memcpy(&p->rate, frame.data + 4, sizeof p->rate);
		say_log(0, "CAN bus %s: port %u acknowledges %s, at %u bit/s, %s", l->name, from,
		        p->acknowledges ? "frames" : "nothing", p->rate, p->active ? "error active" : "not error active");
	} else if (frame.can_dlc <= CAN_MAX_DLEN) {
		spread(l, from, 0, bytes, n);
	}
}

/* Each port of a CAN bus told whether anybody else there acknowledges its
 * frames, and whether one at another rate spoils them, where that is not what
 * it was told last. */
static void tell_acknowledged(line *l)
{
	for (unsigned i = 0u; i < MAX_LINE_PORTS; i++) {
		struct can_frame frame = { .can_id = CAN_ERR_FLAG, .can_dlc = CAN_ERR_DLC };
		port            *p = &l->ports[i];

		if (p->fd < 0)
			continue;
		for (unsigned k = 0u; k < MAX_LINE_PORTS; k++)
			if (k != i && l->ports[k].fd >= 0 && l->ports[k].acknowledges) {
				if (same_rate(p, &l->ports[k]))
					frame.data[0] = 1u;
				else if (l->ports[k].active)
					frame.data[1] = 1u;
			}
		if (p->told == (frame.data[0] | frame.data[1] << 1) || sizeof p->out - p->waiting < sizeof frame)
			continue;
		p->told = frame.data[0] | frame.data[1] << 1;
		if (frame.data[1])
			say_log(1, "CAN bus %s: port %u, at %u bit/s, has its frames spoilt by another at another rate",
			        l->name, i, p->rate);
		memcpy(p->out + p->waiting, &frame, sizeof frame);
		p->waiting += sizeof frame;
		flush(l, p);
	}
}

/* The lines nothing is on any more, their sockets and room given back:
 * the machines gone, and every connection from outside. The relay's to do,
 * at the end of a round, as it holds lines by their pointers through one;
 * under the lock, so that none is between being made and its first port. */
static void release_lines(void)
{
	for (unsigned k = 0u; k < MAX_LINES; k++) {
		line    *l = lines[k];
		unsigned i = 0u;

		while (l != NULL && i < MAX_LINE_PORTS && l->ports[i].fd < 0)
			i++;
		if (l == NULL || i < MAX_LINE_PORTS)
			continue;
		say_log(1, "%s %s: its last port has gone, and it with its socket", kind_of(l->can), l->name);
		close(l->listener);
		unlink(l->path);
		free(l);
		lines[k] = NULL;
	}
}

static void *serve(void *arg)
{
	struct pollfd fds[1 + MAX_LINES * (1 + MAX_LINE_PORTS)];
	line         *of[sizeof fds / sizeof fds[0]];
	int           which[sizeof fds / sizeof fds[0]];   /* -1 the listener, else the port */

	(void)arg;
	for (;;) {
		nfds_t count = 1u;

		fds[0].fd = wake[0];
		fds[0].events = POLLIN;
		pthread_mutex_lock(&lock);
		for (unsigned k = 0u; k < MAX_LINES; k++) {
			line *l = lines[k];

			if (l == NULL)
				continue;
			if (l->listener >= 0) {
				fds[count] = (struct pollfd){ l->listener, POLLIN, 0 };
				of[count] = l;
				which[count++] = -1;
			}
			for (unsigned i = 0u; i < MAX_LINE_PORTS; i++) {
				if (l->ports[i].fd < 0)
					continue;
				fds[count] = (struct pollfd){ l->ports[i].fd,
				                              (short)(POLLIN | (l->ports[i].waiting ? POLLOUT : 0)), 0 };
				of[count] = l;
				which[count++] = (int)i;
			}
		}
		pthread_mutex_unlock(&lock);
		if (poll(fds, count, -1) < 0 && errno != EINTR)
			continue;
		pthread_mutex_lock(&lock);
		if (fds[0].revents & POLLIN) {
			char drain[64];

			while (read(wake[0], drain, sizeof drain) > 0)
				;
		}
		for (nfds_t j = 1u; j < count; j++) {
			line *l = of[j];

			if (fds[j].revents == 0)
				continue;
			if (which[j] < 0) {
				int fd = accept4(l->listener, NULL, NULL, SOCK_CLOEXEC);

				if (fd >= 0 && add_port(l, fd, 1) != 0) {
					say_log(2, "%s %s: a connection to its socket refused: its %d ports "
					        "are all taken", kind_of(l->can), l->name, MAX_LINE_PORTS);
					close(fd);
				} else if (fd >= 0) {
					say_log(1, "%s %s: a connection joined it by its socket", kind_of(l->can), l->name);
				}
				continue;
			}
			port *p = &l->ports[which[j]];

			if (p->fd != fds[j].fd)
				continue;    /* closed and taken again this round */
			if (fds[j].revents & POLLOUT)
				flush(l, p);
			if (p->fd >= 0 && (fds[j].revents & (POLLIN | POLLHUP | POLLERR))) {
				unsigned char buffer[4096];
				ssize_t       n = recv(p->fd, buffer, sizeof buffer, MSG_DONTWAIT);

				if (n > 0) {
					if (l->can)
						hear_record(l, (unsigned)which[j], buffer, (size_t)n);
					else
						spread(l, (unsigned)which[j], 1, buffer, (size_t)n);
					for (unsigned i = 0u; i < MAX_LINE_PORTS; i++)
						if (l->ports[i].fd >= 0 && l->ports[i].waiting > 0u)
							flush(l, &l->ports[i]);
				} else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
					close_port(l, p);
				}
			}
		}
		for (unsigned k = 0u; k < MAX_LINES; k++)
			if (lines[k] != NULL && lines[k]->can)
				tell_acknowledged(lines[k]);
		release_lines();
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

/* The line `name`, made with its socket where it is not yet. Under the lock. */
static line *find_or_make(int can, const char *name, char *why, size_t cap)
{
	struct sockaddr_un at;
	line              *l;
	char               dir[sizeof at.sun_path];
	char              *slash;

	for (unsigned k = 0u; k < MAX_LINES; k++)
		if (lines[k] != NULL && lines[k]->can == can && strcmp(lines[k]->name, name) == 0)
			return lines[k];
	if ((l = calloc(1u, sizeof *l)) == NULL) {
		say(why, cap, "out of memory");
		return NULL;
	}
	snprintf(l->name, sizeof l->name, "%s", name);
	l->can = can;
	for (unsigned i = 0u; i < MAX_LINE_PORTS; i++)
		l->ports[i].fd = -1;
	l->listener = -1;
	if (path_of(can, name, l->path, sizeof l->path) != 0) {
		free(l);
		say(why, cap, "a line's name is letters, digits, - and _, at most 40, and XDG_RUNTIME_DIR "
		              "must be set");
		return NULL;
	}
	/* Its directory, the runtime's own hull/ under it; a socket a run
	 * before left there is taken over. */
	snprintf(dir, sizeof dir, "%s", l->path);
	if ((slash = strrchr(dir, '/')) != NULL) {
		*slash = '\0';
		char *parent = strrchr(dir, '/');
		if (parent != NULL) {
			*parent = '\0';
			mkdir(dir, 0700);
			*parent = '/';
		}
		mkdir(dir, 0700);
	}
	unlink(l->path);
	memset(&at, 0, sizeof at);
	at.sun_family = AF_UNIX;
	memcpy(at.sun_path, l->path, strlen(l->path) + 1u);
	if ((l->listener = socket(AF_UNIX, (can ? SOCK_SEQPACKET : SOCK_STREAM) | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) < 0 ||
	    bind(l->listener, (struct sockaddr *)&at, sizeof at) != 0 || listen(l->listener, 8) != 0) {
		char text[300];

		snprintf(text, sizeof text, "the line's socket %s cannot be made: %s", l->path, strerror(errno));
		say(why, cap, text);
		say_log(3, "%s %s: %s", kind_of(can), name, text);
		if (l->listener >= 0)
			close(l->listener);
		free(l);
		return NULL;
	}
	for (unsigned k = 0u; k < MAX_LINES; k++) {
		if (lines[k] == NULL) {
			lines[k] = l;
			say_log(1, "%s %s made, its socket %s", kind_of(can), name, l->path);
			return l;
		}
	}
	close(l->listener);
	unlink(l->path);
	free(l);
	{
		char text[100];

		snprintf(text, sizeof text, "the core has %d serial lines in use already, the most", MAX_LINES);
		say(why, cap, text);
	}
	say_log(2, "%s %s refused: the core has %d lines already", kind_of(can), name, MAX_LINES);
	return NULL;
}

static int port_on(int can, const char *name, char *why, size_t cap)
{
	int   pair[2];
	line *l;

	if (!valid(name)) {
		say(why, cap, "a line's name is letters, digits, - and _, at most 40");
		return -1;
	}
	if (socketpair(AF_UNIX, (can ? SOCK_SEQPACKET : SOCK_STREAM) | SOCK_CLOEXEC, 0, pair) != 0) {
		say(why, cap, strerror(errno));
		return -1;
	}
	pthread_mutex_lock(&lock);
	if (!running) {
		pthread_t thread;

		if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0 || pthread_create(&thread, NULL, serve, NULL) != 0) {
			pthread_mutex_unlock(&lock);
			close(pair[0]);
			close(pair[1]);
			say(why, cap, "the lines' relay could not be started");
			return -1;
		}
		pthread_detach(thread);
		running = 1;
	}
	if ((l = find_or_make(can, name, why, cap)) == NULL || add_port(l, pair[0], 0) != 0) {
		pthread_mutex_unlock(&lock);
		if (l != NULL)
			say(why, cap, "the line has sixteen ports, all taken");
		close(pair[0]);
		close(pair[1]);
		return -1;
	}
	pthread_mutex_unlock(&lock);
	if (write(wake[1], "", 1) < 0 && errno != EAGAIN) {
		/* the relay sees the port at its next round anyway */
	}
	return pair[1];
}

int hull_line_port(const char *name, char *why, size_t cap)
{
	return port_on(0, name, why, cap);
}

int hull_can_port(const char *name, char *why, size_t cap)
{
	return port_on(1, name, why, cap);
}

int hull_line_say(const char *name, const void *bytes, size_t n)
{
	line *l = NULL;

	pthread_mutex_lock(&lock);
	for (unsigned k = 0u; k < MAX_LINES && l == NULL; k++)
		if (lines[k] != NULL && !lines[k]->can && strcmp(lines[k]->name, name) == 0)
			l = lines[k];
	if (l == NULL) {
		pthread_mutex_unlock(&lock);
		return -1;
	}
	/* From no port of its own, so to every one. */
	spread(l, MAX_LINE_PORTS, 1, bytes, n);
	pthread_mutex_unlock(&lock);
	if (write(wake[1], "", 1) < 0 && errno != EAGAIN) {
		/* the relay sends it at its next round anyway */
	}
	return 0;
}
