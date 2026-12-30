/*
 * lines_test.c -- core/line.c's serial lines, through their ports and
 * sockets: bytes crossing, a line gone with its last port, its socket
 * with it, and kept by a connection from outside; more lines one after
 * another than the core holds at once, and the most at once, one past it
 * refused by name. Its sockets are under $BUILD_DIR/test/lines.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "line.h"

#define MOST 64   /* line.c's MAX_LINES */

static unsigned cases;
static unsigned failures;

static void check(const char *what, int right, const char *detail)
{
	cases++;
	if (right)
		return;
	failures++;
	printf("FAIL %s: %s\n", what, detail);
}

/* Whether the line `name`'s socket is there. */
static int stands(const char *name)
{
	char        path[200];
	struct stat st;

	return hull_line_path(name, path, sizeof path) == 0 && lstat(path, &st) == 0;
}

/* The same, given two seconds to go. */
static int goes(const char *name)
{
	for (unsigned i = 0u; i < 200u && stands(name); i++)
		nanosleep(&(struct timespec){ 0, 10000000 }, NULL);
	return !stands(name);
}

/* A connection to the line's socket, or -1. */
static int join(const char *name)
{
	struct sockaddr_un at = { .sun_family = AF_UNIX };
	int                fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd >= 0 && hull_line_path(name, at.sun_path, sizeof at.sun_path) == 0 &&
	    connect(fd, (struct sockaddr *)&at, sizeof at) == 0)
		return fd;
	if (fd >= 0)
		close(fd);
	return -1;
}

/* Whether `fd` is given `text` within a second. */
static int hears(int fd, const char *text)
{
	struct pollfd p = { fd, POLLIN, 0 };
	char          got[64];
	size_t        have = 0u, want = strlen(text);

	while (have < want && poll(&p, 1u, 1000) > 0) {
		ssize_t n = read(fd, got + have, want - have);

		if (n <= 0)
			return 0;
		have += (size_t)n;
	}
	return have == want && memcmp(got, text, want) == 0;
}

int main(void)
{
	const char *build = getenv("BUILD_DIR");
	char        dir[108], cwd[80], name[32], why[256] = "";
	int         held[MOST];
	int         a, b, outside;
	unsigned    taken = 0u;

	if (build == NULL || getcwd(cwd, sizeof cwd) == NULL) {
		printf("lines: BUILD_DIR is not set, or the path to here is too long for a socket's\n");
		return 2;
	}
	if (snprintf(dir, sizeof dir, "%s%s%s/test/lines", build[0] == '/' ? "" : cwd, build[0] == '/' ? "" : "/",
	             build) >= 70) {
		printf("lines: the path to %s is too long for a socket's\n", build);
		return 2;
	}
	(void)mkdir(dir, 0700);
	setenv("XDG_RUNTIME_DIR", dir, 1);

	a = hull_line_port("com", why, sizeof why);
	b = hull_line_port("com", why, sizeof why);
	check("two ports on a line", a >= 0 && b >= 0, why);
	(void)!write(a, "ping", 4u);
	check("a byte crosses", hears(b, "ping"), "nothing heard");
	outside = join("com");
	check("a connection from outside", outside >= 0, strerror(errno));
	(void)!write(b, "more", 4u);
	check("it hears", hears(outside, "more"), "nothing heard");
	close(a);
	close(b);
	nanosleep(&(struct timespec){ 0, 200000000 }, NULL);
	check("the connection keeps the line", stands("com"), "its socket went");
	a = hull_line_port("com", why, sizeof why);
	(void)!write(a, "back", 4u);
	check("a machine back on it is heard", hears(outside, "back"), "nothing heard");
	close(a);
	close(outside);
	check("the line goes with its last port", goes("com"), "its socket stands");
	check("nothing is said into a line that went", hull_line_say("com", "x", 1u) == -1, "it was taken");

	/* One after another, more than there is room for at once. */
	for (unsigned i = 0u; i < MOST + 20u; i++) {
		int fd;

		snprintf(name, sizeof name, "after-%u", i);
		if ((fd = hull_line_port(name, why, sizeof why)) < 0)
			break;
		taken++;
		close(fd);
		if (!goes(name))
			break;
	}
	{
		char detail[320];

		snprintf(detail, sizeof detail, "%u were, then: %s", taken, why[0] != '\0' ? why : "one's socket stood");
		check("84 lines one after another", taken == MOST + 20u, detail);
	}

	taken = 0u;
	for (unsigned i = 0u; i < MOST; i++) {
		snprintf(name, sizeof name, "with-%u", i);
		held[i] = hull_line_port(name, why, sizeof why);
		taken += held[i] >= 0;
	}
	check("64 lines at once", taken == MOST, why);
	a = hull_line_port("one-more", why, sizeof why);
	check("no more", a == -1 && strstr(why, "64 serial lines") != NULL, why);
	for (unsigned i = 0u; i < MOST; i++) {
		if (held[i] >= 0)
			close(held[i]);
	}
	snprintf(name, sizeof name, "with-%u", MOST - 1u);
	(void)goes(name);
	{
		char path[160];

		snprintf(path, sizeof path, "%s/hull/lines", dir);
		check("nothing is left in the sockets' directory", rmdir(path) == 0, strerror(errno));
		snprintf(path, sizeof path, "%s/hull", dir);
		(void)rmdir(path);
		(void)rmdir(dir);
	}
	printf("lines: %u cases, %u failed\n", cases, failures);
	return failures == 0u ? 0 : 1;
}
