/*
 * can.c -- `hull can NAME [--listen] [--wait SECONDS] [--join INTERFACE]`:
 * this program one more on the CAN bus NAME (project.md section 8, CAN), by
 * the bus's socket (core/line.h). Each frame heard is a line of output as
 * can-utils' `candump -L` writes one, and the last word of each line of input
 * a frame to send, as `cansend` takes one and candump's log has it: 123#DEAD,
 * 12345678#00, 123#R4. Like an adapter it acknowledges what the others send,
 * without which a node alone with it could send nothing; --listen does not,
 * and sends nothing. --join instead carries every frame between the bus and
 * a CAN interface of Linux's, both ways, until it is stopped.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <linux/can.h>
#include <linux/can/error.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "can.h"
#include "line.h"

static double now(clockid_t clock)
{
	struct timespec at;

	clock_gettime(clock, &at);
	return (double)at.tv_sec + (double)at.tv_nsec / 1e9;
}

static int nibble(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
	       c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* A frame as cansend writes it: 0, or -1 where it is none. */
static int read_frame(const char *text, struct can_frame *frame)
{
	const char *data = strchr(text, '#');
	size_t      digits = data == NULL ? 0u : (size_t)(data - text);

	memset(frame, 0, sizeof *frame);
	if (digits != 3u && digits != 8u)
		return -1;
	for (size_t i = 0u; i < digits; i++) {
		if (nibble(text[i]) < 0)
			return -1;
		frame->can_id = frame->can_id << 4 | (canid_t)nibble(text[i]);
	}
	if (frame->can_id > (digits == 3u ? CAN_SFF_MASK : CAN_EFF_MASK))
		return -1;
	if (digits == 8u)
		frame->can_id |= CAN_EFF_FLAG;
	data++;
	if (*data == 'R') {
		frame->can_id |= CAN_RTR_FLAG;
		if (data[1] == '\0')
			return 0;
		frame->can_dlc = (__u8)(data[1] - '0');
		return data[1] >= '0' && data[1] <= '8' && data[2] == '\0' ? 0 : -1;
	}
	while (*data != '\0') {
		if (*data == '.' && data[1] != '\0') {
			data++;
			continue;
		}
		if (frame->can_dlc == CAN_MAX_DLEN || nibble(data[0]) < 0 || nibble(data[1]) < 0)
			return -1;
		frame->data[frame->can_dlc++] = (__u8)(nibble(data[0]) << 4 | nibble(data[1]));
		data += 2;
	}
	return 0;
}

static void write_frame(const char *bus, const struct can_frame *frame)
{
	printf("(%.6f) %s ", now(CLOCK_REALTIME), bus);
	if (frame->can_id & CAN_EFF_FLAG)
		printf("%08X#", frame->can_id & CAN_EFF_MASK);
	else
		printf("%03X#", frame->can_id & CAN_SFF_MASK);
	if (frame->can_id & CAN_RTR_FLAG) {
		printf("R");
		if (frame->can_dlc > 0u)
			printf("%u", frame->can_dlc);
	}
	for (unsigned i = 0u; !(frame->can_id & CAN_RTR_FLAG) && i < frame->can_dlc && i < CAN_MAX_DLEN; i++)
		printf("%02X", frame->data[i]);
	printf("\n");
	fflush(stdout);
}

static int connect_bus(const char *name)
{
	struct sockaddr_un at;
	char               path[sizeof at.sun_path];
	int                fd;

	if (hull_can_path(name, path, sizeof path) != 0) {
		fprintf(stderr, "hull: can: `%s` is not a bus's name (a-z, 0-9, - and _), or XDG_RUNTIME_DIR is "
		        "unset\n", name);
		return -1;
	}
	memset(&at, 0, sizeof at);
	at.sun_family = AF_UNIX;
	memcpy(at.sun_path, path, strlen(path) + 1u);
	if ((fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)) < 0 ||
	    connect(fd, (struct sockaddr *)&at, sizeof at) != 0) {
		fprintf(stderr, "hull: can: no bus %s: a bus is there while a machine on it runs\n", name);
		if (fd >= 0)
			close(fd);
		return -1;
	}
	return fd;
}

/* Linux's own interface, its frames and the errors it makes of its own left out. */
static int open_interface(const char *name)
{
	struct sockaddr_can at;
	int                 fd;

	memset(&at, 0, sizeof at);
	at.can_family = AF_CAN;
	at.can_ifindex = (int)if_nametoindex(name);
	if (at.can_ifindex == 0 || (fd = socket(AF_CAN, SOCK_RAW | SOCK_CLOEXEC, CAN_RAW)) < 0) {
		fprintf(stderr, "hull: can: no CAN interface %s: %s\n", name, strerror(errno));
		return -1;
	}
	if (bind(fd, (struct sockaddr *)&at, sizeof at) != 0) {
		fprintf(stderr, "hull: can: %s: %s\n", name, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static int join(int bus, const char *name)
{
	int fd = open_interface(name);

	if (fd < 0)
		return 125;
	for (;;) {
		struct pollfd    fds[2] = { { bus, POLLIN, 0 }, { fd, POLLIN, 0 } };
		struct can_frame frame;

		if (poll(fds, 2u, -1) < 0 && errno != EINTR)
			break;
		if (fds[0].revents) {
			if (recv(bus, &frame, sizeof frame, 0) != (ssize_t)sizeof frame)
				break;      /* the bus has gone, its machines with it */
			if (!(frame.can_id & CAN_ERR_FLAG) && send(fd, &frame, sizeof frame, 0) != (ssize_t)sizeof frame)
				fprintf(stderr, "hull: can: a frame for %s was lost: %s\n", name, strerror(errno));
		}
		if (fds[1].revents) {
			ssize_t n = recv(fd, &frame, sizeof frame, 0);

			if (n < 0 && errno != EINTR && errno != EAGAIN) {
				fprintf(stderr, "hull: can: %s: %s\n", name, strerror(errno));
				close(fd);
				return 1;
			}
			if (n == (ssize_t)sizeof frame && send(bus, &frame, sizeof frame, MSG_NOSIGNAL) != n)
				break;
		}
	}
	close(fd);
	return 0;
}

int hull_can(int argc, char **argv)
{
	const char *interface = NULL;
	char        input[4096];
	size_t      held = 0u;
	double      wait = 1.0, until = 0.0;
	int         listen_only = 0, open = 1, acknowledged = 0, pending = 0;
	int         status = 0;
	int         bus;
	struct can_frame next;

	for (int i = 3; i < argc; i++) {
		char *end = NULL;

		if (strcmp(argv[i], "--listen") == 0) {
			listen_only = 1;
		} else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc) {
			wait = strtod(argv[++i], &end);
			if (end == argv[i] || *end != '\0' || !(wait >= 0.0 && wait <= 1e6)) {
				fprintf(stderr, "hull: can: --wait is a count of seconds\n");
				return 125;
			}
		} else if (strcmp(argv[i], "--join") == 0 && i + 1 < argc) {
			interface = argv[++i];
		} else {
			fprintf(stderr, "hull: can: `%s` is not one of its options\n", argv[i]);
			return 125;
		}
	}
	if (interface != NULL && listen_only) {
		fprintf(stderr, "hull: can: --join sends as well: not with --listen\n");
		return 125;
	}
	if ((bus = connect_bus(argv[2])) < 0)
		return 125;
	if (interface != NULL) {
		status = join(bus, interface);
		close(bus);
		return status;
	}
	if (listen_only) {
		struct can_frame quiet = { .can_id = CAN_ERR_FLAG, .can_dlc = CAN_ERR_DLC };

		open = 0;      /* and it runs until the bus or the reader goes */
		if (send(bus, &quiet, sizeof quiet, MSG_NOSIGNAL) != (ssize_t)sizeof quiet)
			status = 1;
	}
	while (status == 0) {
		struct pollfd fds[2] = { { bus, POLLIN, 0 }, { 0, POLLIN, 0 } };
		char         *line, *end;
		double        left = until - now(CLOCK_MONOTONIC);
		int           ready;

		/* A frame read and not yet sent: where nobody would acknowledge
		 * it, it waits as in a controller, though not for ever. */
		if (pending && acknowledged) {
			if (send(bus, &next, sizeof next, MSG_NOSIGNAL) != (ssize_t)sizeof next)
				break;
			pending = 0;
			until = now(CLOCK_MONOTONIC) + wait;
			continue;
		}
		if (pending && left <= 0.0) {
			fprintf(stderr, "hull: can: nobody on bus %s acknowledged a frame in %g seconds: no controller "
			        "there is on the bus\n", argv[2], wait);
			status = 1;
			break;
		}
		if (!pending && (end = memchr(input, '\n', held)) != NULL) {
			*end = '\0';
			if (end > input && end[-1] == '\r')
				end[-1] = '\0';
			for (size_t n = strlen(input); n > 0u && (input[n - 1u] == ' ' || input[n - 1u] == '\t'); n--)
				input[n - 1u] = '\0';
			line = strrchr(input, ' ') != NULL ? strrchr(input, ' ') + 1 : input;
			if (*line != '\0' && input[0] != '#' && read_frame(line, &next) != 0) {
				fprintf(stderr, "hull: can: `%s` is not a frame: 123#DEADBEEF, 12345678#00 or 123#R4\n", line);
				status = 125;
			} else if (*line != '\0' && input[0] != '#') {
				pending = 1;
				until = now(CLOCK_MONOTONIC) + wait;
			}
			held -= (size_t)(end + 1 - input);
			memmove(input, end + 1, held);
			continue;
		}
		if (!pending && !open && !listen_only && left <= 0.0)
			break;       /* the input ended, and the bus has been quiet */
		ready = poll(fds, open && !pending ? 2u : 1u,
		             pending || (!open && !listen_only) ? (int)(left * 1000.0) + 1 : -1);
		if (ready < 0 && errno != EINTR)
			break;
		if (ready <= 0)
			continue;
		if (fds[0].revents) {
			struct can_frame frame;

			if (recv(bus, &frame, sizeof frame, 0) != (ssize_t)sizeof frame) {
				fprintf(stderr, "hull: can: bus %s has gone\n", argv[2]);
				status = open || pending ? 1 : 0;
				break;
			}
			if (frame.can_id & CAN_ERR_FLAG) {
				if (frame.data[2] == 0u)
					acknowledged = frame.data[0] != 0u;
				continue;
			}
			write_frame(argv[2], &frame);
			if (ferror(stdout))
				status = 1;
			if (!pending)
				until = now(CLOCK_MONOTONIC) + wait;
		}
		if (open && !pending && fds[1].revents) {
			ssize_t n = read(0, input + held, sizeof input - 1u - held);

			if (n <= 0) {
				open = 0;
				until = now(CLOCK_MONOTONIC) + wait;
				if (held > 0u)
					input[held++] = '\n';     /* a last line without its end */
				continue;
			}
			held += (size_t)n;
			if (held == sizeof input - 1u && memchr(input, '\n', held) == NULL) {
				fprintf(stderr, "hull: can: a line of input is too long\n");
				status = 125;
			}
		}
	}
	close(bus);
	return status;
}
