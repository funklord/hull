/*
 * modem_device_test.c -- engine/modem.c through its two ends, as qemu and
 * passt are to it: usbredir's packets on its socket, and Ethernet frames
 * to a passt that is this program again, by a link of that name first on
 * the PATH, which does as MODEM_TEST_PASST says. What is held is that the
 * modem answers whatever its network does, and what of the guest's data
 * reaches that network. Its files are under $BUILD_DIR/test/modem-device.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "modem.h"

enum { HELLO = 0, INTERRUPT_START = 15, CONTROL = 100, BULK = 101, INTERRUPT = 103 };

#define WAIT_MS 10000   /* an answer that has not come by then does not */

static unsigned cases;
static unsigned failures;
static char     dir[90];     /* short enough for a socket's path in it */

static void check(const char *what, int right, const char *detail)
{
	cases++;
	if (right)
		return;
	failures++;
	printf("FAIL %s: %s\n", what, detail);
}

static void pause_ms(long ms)
{
	nanosleep(&(struct timespec){ ms / 1000, ms % 1000 * 1000000 }, NULL);
}

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void put32(unsigned char *at, uint32_t v)
{
	at[0] = (unsigned char)v;
	at[1] = (unsigned char)(v >> 8);
	at[2] = (unsigned char)(v >> 16);
	at[3] = (unsigned char)(v >> 24);
}

static uint32_t get32(const unsigned char *at)
{
	return (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

/* --- the passt ------------------------------------------------------------- */

/* On fd 3: `deaf` reads nothing and sends as fast as it is read from, as
 * one whose own peer is as busy; `counts` reads, and keeps in the file
 * frames how many came and the longest, and ends at one past 64 KiB, as
 * passt does. It ends with the modem's end of the socket. */
static int be_passt(const char *how)
{
	static unsigned char in[200000];
	unsigned char        frame[4 + 1514] = { 0, 0, 1514 >> 8, 1514 & 0xff };
	size_t               have = 0u;
	unsigned long        frames = 0u, longest = 0u;
	char                 path[256];

	prctl(PR_SET_PDEATHSIG, SIGKILL);
	if (strcmp(how, "deaf") == 0) {
		memset(frame + 4, 0x02, 12u);
		frame[4 + 12] = 0x08;
		while (write(3, frame, sizeof frame) == (ssize_t)sizeof frame)
			;
		return 0;
	}
	snprintf(path, sizeof path, "%s/frames", getenv("MODEM_TEST_DIR"));
	for (;;) {
		struct pollfd p = { 3, POLLIN, 0 };
		ssize_t       n;
		size_t        at = 0u;

		if (poll(&p, 1u, 100) == 0) {
			FILE *out = fopen(path, "w");

			if (out != NULL) {
				fprintf(out, "%lu %lu\n", frames, longest);
				fclose(out);
			}
			continue;
		}
		if ((n = read(3, in + have, sizeof in - have)) <= 0)
			return 0;
		have += (size_t)n;
		while (have - at >= 4u) {
			size_t length = (size_t)in[at] << 24 | (size_t)in[at + 1] << 16 | (size_t)in[at + 2] << 8 | in[at + 3];

			if (length > 65535u)
				return 1;
			if (have - at < 4u + length)
				break;
			frames++;
			longest = length > longest ? length : longest;
			at += 4u + length;
		}
		memmove(in, in + at, have - at);
		have -= at;
	}
}

/* What the passt that counts has had, once that is `expected` frames and it
 * has been still a while, or 20 s have gone. */
static void had(unsigned long *frames, unsigned long *longest, unsigned long expected)
{
	char  path[256];
	FILE *in;

	snprintf(path, sizeof path, "%s/frames", dir);
	for (unsigned tries = 0u; tries < 40u; tries++) {
		*frames = *longest = 0u;
		pause_ms(500);
		if ((in = fopen(path, "r")) != NULL) {
			if (fscanf(in, "%lu %lu", frames, longest) != 2)
				*frames = 0u;
			fclose(in);
		}
		if (*frames >= expected)
			return;
	}
}

/* --- the qemu -------------------------------------------------------------- */

typedef struct {
	int           fd;
	pid_t         pid;
	int           wide;         /* 64-bit ids agreed, as after both hellos */
	unsigned char in[300000];
	size_t        have;
	/* The last packet read, whole. */
	uint32_t      type;
	uint64_t      id;
	unsigned char body[70000];
	size_t        length;
} guest;

static guest g;

/* A packet, its bytes in the modem's hands within WAIT_MS or -1. */
static int give(uint32_t type, uint64_t id, const unsigned char *body, size_t length)
{
	static unsigned char out[80000];
	size_t               head = g.wide ? 16u : 12u, sent = 0u;
	long long            until = now_ms() + WAIT_MS;

	put32(out, type);
	put32(out + 4, (uint32_t)length);
	put32(out + 8, (uint32_t)id);
	put32(out + 12, (uint32_t)(id >> 32));
	memcpy(out + head, body, length);
	while (sent < head + length) {
		struct pollfd p = { g.fd, POLLOUT, 0 };
		ssize_t       n;

		if (now_ms() > until || poll(&p, 1u, WAIT_MS) <= 0)
			return -1;
		n = send(g.fd, out + sent, head + length - sent, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n < 0 && errno != EAGAIN)
			return -1;
		sent += n > 0 ? (size_t)n : 0u;
	}
	return 0;
}

/* The modem's next packet, into `g`, within `ms`: 1, or 0 for none. */
static int next(int ms)
{
	long long until = now_ms() + ms;

	for (;;) {
		struct pollfd p = { g.fd, POLLIN, 0 };
		size_t        head = g.wide ? 16u : 12u;
		long long     left;
		ssize_t       n;

		if (g.have >= head) {
			size_t length = get32(g.in + 4);

			if (length <= sizeof g.body && g.have >= head + length) {
				g.type = get32(g.in);
				g.id = get32(g.in + 8) | (g.wide ? (uint64_t)get32(g.in + 12) << 32 : 0u);
				g.length = length;
				memcpy(g.body, g.in + head, length);
				memmove(g.in, g.in + head + length, g.have - head - length);
				g.have -= head + length;
				return 1;
			}
		}
		left = until - now_ms();
		if (poll(&p, 1u, left > 0 ? (int)left : 0) <= 0)
			return 0;
		if ((n = read(g.fd, g.in + g.have, sizeof g.in - g.have)) <= 0)
			return 0;
		g.have += (size_t)n;
	}
}

/* A packet of `type` with `id`, others passed over: 1, or 0 for none. */
static int answer(uint32_t type, uint64_t id)
{
	long long until = now_ms() + WAIT_MS;

	while (next((int)(until - now_ms() > 0 ? until - now_ms() : 0)))
		if (g.type == type && g.id == id)
			return 1;
	return 0;
}

static uint64_t ids = 1u;

/* A control transfer: 1 where it was answered, `wanted` bytes at most of
 * the answer after ten in g.body. */
static int control(unsigned type, unsigned request, const unsigned char *data, size_t length, unsigned wanted)
{
	unsigned char body[10 + 512] = { (unsigned char)(type & 0x80u), (unsigned char)request, (unsigned char)type };

	body[8] = (unsigned char)wanted;
	body[9] = (unsigned char)(wanted >> 8);
	if (length != 0u)
		memcpy(body + 10, data, length);
	return give(CONTROL, ids, body, 10u + length) == 0 && answer(CONTROL, ids++);
}

/* A bulk transfer out on `endpoint`, not waited for: its id, 0 where the
 * modem took none of it. */
static uint64_t bulk_out(unsigned endpoint, const unsigned char *data, size_t length)
{
	static unsigned char body[10 + 70000];

	memset(body, 0, 10u);
	body[0] = (unsigned char)endpoint;
	body[2] = (unsigned char)length;
	body[3] = (unsigned char)(length >> 8);
	body[8] = (unsigned char)(length >> 16);
	memcpy(body + 10, data, length);
	return give(BULK, ids, body, 10u + length) == 0 ? ids++ : 0u;
}

/* A modem of `kind` started with a passt that does `how`, and qemu's
 * greeting done. */
static int plug(const char *kind, const char *how)
{
	struct sockaddr_un at = { .sun_family = AF_UNIX };
	unsigned char      hello[68] = "modem_device_test";
	char               counted[120];

	memset(&g, 0, sizeof g);
	snprintf(at.sun_path, sizeof at.sun_path, "%s/usb.sock", dir);
	unlink(at.sun_path);
	/* What the last passt counted goes too. */
	snprintf(counted, sizeof counted, "%s/frames", dir);
	unlink(counted);
	fflush(stdout);
	if ((g.pid = fork()) == 0) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		setenv("MODEM_TEST_PASST", how, 1);
		_exit(hull_modem_device(at.sun_path, kind));
	}
	g.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	for (int i = 0; connect(g.fd, (struct sockaddr *)&at, sizeof at) != 0; i++) {
		if (i == 500)
			return -1;
		pause_ms(20);
	}
	/* Its caps: the version of the device, packet sizes, 64-bit ids and
	 * 32-bit bulk lengths. */
	put32(hello + 64, 1u << 1 | 1u << 4 | 1u << 5 | 1u << 6);
	if (give(HELLO, 0u, hello, sizeof hello) != 0 || !next(WAIT_MS) || g.type != HELLO)
		return -1;
	g.wide = 1;
	hello[0] = 0x81;
	return give(INTERRUPT_START, ids++, hello, 1u);
}

static void unplug(void)
{
	close(g.fd);
	kill(g.pid, SIGKILL);
	waitpid(g.pid, NULL, 0);
}

/* `text` typed on the AT tty. */
static void type_at(const char *text)
{
	(void)bulk_out(0x04u, (const unsigned char *)text, strlen(text));
}

/* --- MBIM -------------------------------------------------------------------- */

static const unsigned char basic_connect[16] = { 0xa2, 0x89, 0xcc, 0x33, 0xbc, 0xbb, 0x8b, 0x4f,
                                                 0xb6, 0xb0, 0x13, 0x3e, 0xc2, 0xaa, 0xe6, 0xdf };

/* The next of MBIM's messages waiting, into `out`: its length. */
static size_t mbim_next(unsigned char *out, size_t cap)
{
	size_t n;

	if (!control(0xa1u, 0x01u, NULL, 0u, 4096u) || g.length < 10u)
		return 0u;
	n = g.length - 10u < cap ? g.length - 10u : cap;
	memcpy(out, g.body + 10, n);
	return n;
}

/* A command of BASIC_CONNECT's sent, its answer left waiting. */
static int mbim(uint32_t cid, int set, const unsigned char *in, size_t length)
{
	unsigned char m[48 + 100] = { 0 };

	put32(m, 3u);
	put32(m + 4, (uint32_t)(48u + length));
	put32(m + 8, 7u);
	put32(m + 12, 1u);
	memcpy(m + 20, basic_connect, 16u);
	put32(m + 36, cid);
	put32(m + 40, set ? 1u : 0u);
	put32(m + 44, (uint32_t)length);
	if (length != 0u)
		memcpy(m + 48, in, length);
	return control(0x21u, 0x00u, m, 48u + length, 0u);
}

/* Open, attached, and a bearer up; every answer taken. */
static void mbim_up(void)
{
	unsigned char open[16] = { 0 }, attach[4] = { 0 }, activate[60] = { 0 }, m[4096];

	put32(open, 1u);
	put32(open + 4, 16u);
	(void)control(0x21u, 0x00u, open, sizeof open, 0u);
	(void)mbim(10u, 1, attach, sizeof attach);
	put32(activate + 4, 1u);
	(void)mbim(12u, 1, activate, sizeof activate);
	while (mbim_next(m, sizeof m) != 0u)
		;
}

/* ----------------------------------------------------------------------------- */

/* An AT modem, its context up, whose network reads nothing and sends all
 * it can: three megabytes from the guest are taken, and it still answers. */
static void deaf_network(void)
{
	unsigned char frame[1514] = { 2 };
	unsigned      taken = 0u;

	if (plug("at", "deaf") != 0) {
		check("an AT modem", 0, "did not greet");
		unplug();
		return;
	}
	type_at("AT+CGDCONT=1,\"IP\",\"internet\"\r");
	type_at("AT+CGACT=1,1\r");
	for (unsigned i = 0u; i < 2000u; i++) {
		if (bulk_out(0x02u, frame, sizeof frame) == 0u)
			break;
		taken++;
		while (next(0))
			;
	}
	{
		char detail[80];

		snprintf(detail, sizeof detail, "after %u of 2000 frames", taken);
		check("frames to a network that reads nothing", taken == 2000u, detail);
		check("a request beside them", taken == 2000u && control(0x80u, 0u, NULL, 0u, 2u), "not answered");
	}
	unplug();
}

/* An AT guest's frame of 69,000 bytes, past what passt takes from anyone,
 * ends nothing: the frames before and after it reach the network. */
static void long_frame(void)
{
	static unsigned char frame[69000] = { 2 };
	unsigned long        frames, longest;
	char                 detail[80];

	if (plug("at", "counts") != 0) {
		check("an AT modem", 0, "did not greet");
		unplug();
		return;
	}
	type_at("AT+CGDCONT=1,\"IP\",\"internet\"\r");
	type_at("AT+CGACT=1,1\r");
	(void)bulk_out(0x02u, frame, 1514u);
	(void)bulk_out(0x02u, frame, sizeof frame);
	(void)bulk_out(0x02u, frame, 1515u);
	check("a request after a frame of 69,000 bytes",
	      bulk_out(0x02u, frame, 60u) != 0u && control(0x80u, 0u, NULL, 0u, 2u), "not answered");
	had(&frames, &longest, 2u);
	snprintf(detail, sizeof detail, "the network had %lu frames, of %lu bytes at most", frames, longest);
	check("a frame too long is dropped alone", frames == 2u && longest == 1514u, detail);
	unplug();
}

/* A qemu that reads nothing for a while: each of its requests has its
 * answer once it does, in the order they were made. */
static void slow_qemu(void)
{
	unsigned char body[10] = { 0x80, 6, 0x80, 0, 0, 1, 0, 0, 255, 0 };
	uint64_t      first = ids;
	unsigned      asked = 0u, answered = 0u;
	struct pollfd p;

	body[5] = 2;                 /* the configuration's descriptor */
	if (plug("mbim", "counts") != 0) {
		check("an MBIM modem", 0, "did not greet");
		unplug();
		return;
	}
	first = ids;
	p = (struct pollfd){ g.fd, POLLOUT, 0 };
	while (asked < 20000u && poll(&p, 1u, 500) > 0 && give(CONTROL, ids, body, sizeof body) == 0) {
		ids++;
		asked++;
	}
	while (answered < asked && next(WAIT_MS))
		if (g.type == CONTROL) {
			if (g.id != first + answered)
				break;
			answered++;
		}
	{
		char detail[80];

		snprintf(detail, sizeof detail, "%u of %u", answered, asked);
		check("requests made faster than their answers are read", asked > 100u && answered == asked, detail);
	}
	unplug();
}

/* What the modem says of a bearer up when the radio, or the attach, goes:
 * detached and the bearer down, each indicated, and so when asked. */
static void radio_off(int by_radio)
{
	unsigned char off[4] = { 0 }, activate[60] = { 0 }, m[4096];
	unsigned      down = 0u, detached = 0u;
	char          detail[80];

	if (plug("mbim", "counts") != 0) {
		check("an MBIM modem", 0, "did not greet");
		unplug();
		return;
	}
	mbim_up();
	(void)mbim(12u, 0, activate, sizeof activate);
	check("a bearer up", mbim_next(m, sizeof m) >= 84u && get32(m + 48 + 4) == 1u, "not activated");
	off[0] = by_radio ? 0 : 1;          /* RADIO_STATE's off, PACKET_SERVICE's detach */
	(void)mbim(by_radio ? 3u : 10u, 1, off, sizeof off);
	while (mbim_next(m, sizeof m) != 0u) {
		if (get32(m) != 0x80000007u)
			continue;                   /* the answer, not an indication */
		down += get32(m + 36) == 12u && get32(m + 44 + 4) == 3u;
		detached += get32(m + 36) == 10u && get32(m + 44 + 4) == 4u;
	}
	snprintf(detail, sizeof detail, "the bearer's end indicated %u times, the detach %u", down, detached);
	check(by_radio ? "the radio off" : "detached", down == 1u && detached == 1u, detail);
	(void)mbim(12u, 0, activate, sizeof activate);
	check("the bearer then", mbim_next(m, sizeof m) >= 84u && get32(m + 48 + 4) == 3u, "still activated");
	(void)mbim(10u, 0, NULL, 0u);
	check("the packet service then", mbim_next(m, sizeof m) >= 76u && get32(m + 48 + 4) == 4u, "still attached");
	unplug();
}

/* One transfer block naming one datagram of 1,500 bytes 15,000 times, 22
 * MB of frames for 62 KB of the guest's: what is queued is sent, the rest
 * dropped, and a request after it is answered. */
static void greedy_block(void)
{
	static unsigned char ntb[62000];
	unsigned long        frames, longest;
	char                 detail[80];
	size_t               entries = 15000u;

	if (plug("mbim", "counts") != 0) {
		check("an MBIM modem", 0, "did not greet");
		unplug();
		return;
	}
	mbim_up();
	put32(ntb, 0x484d434eu);
	ntb[4] = 12;
	ntb[10] = 12;
	put32(ntb + 12, 0x00535049u);
	ntb[16] = (unsigned char)(8u + 4u * entries);
	ntb[17] = (unsigned char)((8u + 4u * entries) >> 8);
	for (size_t k = 0u; k < entries; k++)
		put32(ntb + 20 + 4 * k, (uint32_t)(20u + 4u * entries) | 1500u << 16);
	ntb[20 + 4 * entries] = 0x45;
	(void)bulk_out(0x02u, ntb, 20u + 4u * entries + 1500u);
	check("a request after the block", control(0x80u, 0u, NULL, 0u, 2u), "not answered");
	had(&frames, &longest, 100u);
	snprintf(detail, sizeof detail, "%lu frames of %lu bytes", frames, longest);
	check("a block of 15,000 datagrams", frames >= 100u && frames <= 400u && longest == 1514u, detail);
	unplug();
}

int main(int argc, char **argv)
{
	const char *build = getenv("BUILD_DIR");
	const char *base = strrchr(argv[0], '/');
	char        self[4096], cwd[80], path[8192];
	ssize_t     n;

	(void)argc;
	if (strcmp(base != NULL ? base + 1 : argv[0], "passt") == 0)
		return be_passt(getenv("MODEM_TEST_PASST"));
	if (build == NULL || getcwd(cwd, sizeof cwd) == NULL || (n = readlink("/proc/self/exe", self, sizeof self - 1u)) < 0) {
		printf("modem: BUILD_DIR is not set, or the path to here is too long\n");
		return 2;
	}
	self[n] = '\0';
	signal(SIGPIPE, SIG_IGN);
	if (snprintf(dir, sizeof dir, "%s%s%s/test/modem-device", build[0] == '/' ? "" : cwd,
	             build[0] == '/' ? "" : "/", build) >= (int)sizeof dir) {
		printf("modem: the path to %s is too long for a socket's\n", build);
		return 2;
	}
	(void)mkdir(dir, 0700);
	snprintf(path, sizeof path, "%s/passt", dir);
	unlink(path);
	if (symlink(self, path) != 0) {
		printf("modem: %s: %s\n", path, strerror(errno));
		return 2;
	}
	snprintf(path, sizeof path, "%s:%s", dir, getenv("PATH") != NULL ? getenv("PATH") : "");
	setenv("PATH", path, 1);
	setenv("MODEM_TEST_DIR", dir, 1);

	deaf_network();
	long_frame();
	slow_qemu();
	greedy_block();
	radio_off(1);
	radio_off(0);
	{
		static const char *const left[] = { "passt", "frames", "usb.sock" };

		for (unsigned i = 0u; i < sizeof left / sizeof left[0]; i++) {
			snprintf(path, sizeof path, "%s/%s", dir, left[i]);
			unlink(path);
		}
		check("its directory", rmdir(dir) == 0, strerror(errno));
	}
	printf("modem: %u cases, %u failed\n", cases, failures);
	return failures == 0u ? 0 : 1;
}
