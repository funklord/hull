/*
 * phone_radio.c -- an emulated phone's Bluetooth on an air of the core's:
 * the controller behind Google's emulator.
 *
 * The emulator gives its radios to a "packet streamer", netsimd where it is
 * asked for nothing else: a gRPC service, one call both ways for each chip,
 * /netsim.packet.PacketStreamer/StreamPackets. -packet-streamer-endpoint
 * names another, and unix:PATH one that only this user can reach. This is
 * that service, as much of HTTP/2 as the one client needs: its frames, its
 * windows, its pings; the headers it sends are not read, since the call's
 * first message says which chip it is for.
 *
 * Bluetooth's packets are HCI's, a type and its bytes, given to ble.c, the
 * controller vms have, whose other side is the machine's port on the core's
 * segment air-NAME. Ultra-wideband comes here with it, and is answered
 * nothing. Wi-Fi does not: the emulator keeps it (WiFiPacketStream off).
 *
 * A process of its own, since ble.c is one controller and no more; it ends
 * with the core's thread that started it, or with its air.
 */

#define _GNU_SOURCE

#include "builtin.h"
#include "../agent/ble.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_CALLS   8u
#define MESSAGE_CAP 4096u       /* an HCI packet is 1028 at most; a phone's words of itself, some 200 */
#define QUEUE_CAP   (256u * 1024u)
#define FRAME_CAP   (16384u + 9u)
#define AIR_FRAME   2048u

enum { DATA = 0, HEADERS = 1, RST_STREAM = 3, SETTINGS = 4, PING = 6, GOAWAY = 7, WINDOW_UPDATE = 8, CONTINUATION = 9 };
enum { END_STREAM = 1, ACK = 1, END_HEADERS = 4, PADDED = 8 };
enum { CHIP_UNKNOWN = 0, CHIP_BLUETOOTH = 1 };  /* the service's own numbers; 2 is Wi-Fi, 3 UWB */

typedef struct {
	uint32_t      id;              /* its stream, 0 where the place is free */
	unsigned      chip;
	int64_t       window;          /* what the client takes yet */
	unsigned char message[5 + MESSAGE_CAP];
	size_t        held;
} call;

static int            client = -1;
static unsigned char  in[FRAME_CAP];
static size_t         in_held;
static int            greeted;
static unsigned char  out[QUEUE_CAP];
static size_t         out_held;
static call           calls[MAX_CALLS];
static int64_t        window;             /* the connection's */
static int64_t        first_window;       /* a new stream's, by the client's settings */
static int            to_controller = -1; /* ble.c's host side, and its NIC's */
static int            to_radio = -1;

static void say(const char *what, const char *detail)
{
	dprintf(2, "hull phone radio: %s: %s\n", what, detail);
}

/* Each packet's first bytes, where HULL_PHONE_RADIO_TRACE asks for them. */
static void trace(const char *way, const unsigned char *packet, size_t n)
{
	static int on = -1;
	char       text[3 * 24 + 1] = "";

	if (on < 0)
		on = getenv("HULL_PHONE_RADIO_TRACE") != NULL;
	if (!on)
		return;
	for (size_t i = 0u; i < n && i < 24u; i++)
		snprintf(text + 3u * i, 4u, "%02x ", packet[i]);
	dprintf(2, "hull phone radio: %s %zu: %s\n", way, n, text);
}

static uint32_t get32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

/* --- HTTP/2 ---------------------------------------------------------------- */

static void hang_up(const char *why)
{
	if (client >= 0) {
		say("the emulator's connection ended", why);
		close(client);
	}
	client = -1;
	in_held = out_held = 0u;
	greeted = 0;
	window = first_window = 65535;
	memset(calls, 0, sizeof calls);
}

/* As much of what is queued as the socket takes now. */
static void flush(void)
{
	while (client >= 0 && out_held != 0u) {
		ssize_t put = send(client, out, out_held, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (put < 0 && errno == EINTR)
			continue;
		if (put < 0 && errno == EAGAIN)
			return;
		if (put <= 0) {
			hang_up(strerror(errno));
			return;
		}
		out_held -= (size_t)put;
		memmove(out, out + put, out_held);
	}
}

static int frame_out(unsigned type, unsigned flags, uint32_t stream, const unsigned char *payload, size_t n)
{
	if (client < 0 || out_held + 9u + n > sizeof out)
		return -1;
	out[out_held] = (unsigned char)(n >> 16);
	out[out_held + 1u] = (unsigned char)(n >> 8);
	out[out_held + 2u] = (unsigned char)n;
	out[out_held + 3u] = (unsigned char)type;
	out[out_held + 4u] = (unsigned char)flags;
	put32(out + out_held + 5u, stream);
	if (n != 0u)
		memcpy(out + out_held + 9u, payload, n);
	out_held += 9u + n;
	return 0;
}

static call *call_of(uint32_t stream)
{
	for (unsigned i = 0u; i < MAX_CALLS; i++)
		if (calls[i].id == stream && stream != 0u)
			return &calls[i];
	return NULL;
}

/* A packet of the controller's toward the phone: PacketResponse's
 * hci_packet (2), an HCIPacket of packet_type (1) and packet (2), in gRPC's
 * envelope of a flag and a length. */
static void to_phone(const unsigned char *packet, size_t n)
{
	unsigned char m[5 + 16 + 1100];
	size_t        inner;
	size_t        at = 5u;
	call         *c = NULL;

	for (unsigned i = 0u; i < MAX_CALLS; i++)
		if (calls[i].id != 0u && calls[i].chip == CHIP_BLUETOOTH)
			c = &calls[i];
	if (c == NULL || n < 1u || n > 1100u)
		return;
	trace("to the phone", packet, n);
	n--;
	inner = 2u + 1u + (n < 128u ? 1u : 2u) + n;
	m[at++] = 2u << 3 | 2u;
	if (inner >= 128u)
		m[at++] = (unsigned char)(inner & 0x7fu) | 0x80u;
	m[at++] = (unsigned char)(inner < 128u ? inner : inner >> 7);
	m[at++] = 1u << 3;
	m[at++] = packet[0];
	m[at++] = 2u << 3 | 2u;
	if (n >= 128u)
		m[at++] = (unsigned char)(n & 0x7fu) | 0x80u;
	m[at++] = (unsigned char)(n < 128u ? n : n >> 7);
	memcpy(m + at, packet + 1, n);
	at += n;
	m[0] = 0u;
	put32(m + 1, (uint32_t)(at - 5u));
	/* A phone that takes nothing more has stopped; its window is 64 KiB at
	 * the least, some sixty packets at their largest. */
	if (c->window < (int64_t)at || window < (int64_t)at || frame_out(DATA, 0u, c->id, m, at) != 0) {
		say("a packet lost", "the phone reads none");
		return;
	}
	c->window -= (int64_t)at;
	window -= (int64_t)at;
}

/* --- protobuf, as much as PacketRequest is --------------------------------- */

/* The field at `*at` of `p`'s `n` bytes: its number, its value where it is a
 * number, its bytes where it has some. 0 at the end or past what is whole. */
static unsigned field(const unsigned char *p, size_t n, size_t *at, uint64_t *value, const unsigned char **bytes)
{
	uint64_t part[2] = { 0u, 0u };
	unsigned wire;

	*bytes = NULL;
	for (unsigned k = 0u; k < 2u; k++) {
		unsigned shift = 0u;

		do {
			if (*at >= n || shift > 63u)
				return 0u;
			part[k] |= (uint64_t)(p[*at] & 0x7fu) << shift;
			shift += 7u;
		} while (p[(*at)++] & 0x80u);
		if (k == 0u && (part[0] & 7u) != 0u && (part[0] & 7u) != 2u)
			return 0u;
	}
	wire = (unsigned)(part[0] & 7u);
	*value = part[1];
	if (wire == 2u) {
		if (part[1] > n - *at)
			return 0u;
		*bytes = p + *at;
		*at += (size_t)part[1];
	}
	return part[0] >> 3 > 1000u ? 0u : (unsigned)(part[0] >> 3);
}

/* The chip a call is for: initial_info (1), its chip (2), its kind (1). */
static unsigned chip_kind(const unsigned char *info, size_t n)
{
	const unsigned char *bytes;
	uint64_t             value;
	size_t               at = 0u;
	unsigned             number;

	while ((number = field(info, n, &at, &value, &bytes)) != 0u)
		if (number == 2u && bytes != NULL) {
			const unsigned char *chip = bytes;
			size_t               size = (size_t)value;
			size_t               in_chip = 0u;

			while ((number = field(chip, size, &in_chip, &value, &bytes)) != 0u)
				if (number == 1u && bytes == NULL && value < 100u)
					return (unsigned)value;
			return CHIP_UNKNOWN;
		}
	return CHIP_UNKNOWN;
}

static void message_heard(call *c, const unsigned char *p, size_t n)
{
	const unsigned char *bytes;
	uint64_t             value;
	size_t               at = 0u;
	unsigned             number;

	while ((number = field(p, n, &at, &value, &bytes)) != 0u) {
		if (number == 1u && bytes != NULL) {
			c->chip = chip_kind(bytes, (size_t)value);
			say("a radio of the phone's", c->chip == CHIP_BLUETOOTH ? "Bluetooth" : "one not on the air");
		} else if (number == 2u && bytes != NULL && c->chip == CHIP_BLUETOOTH) {
			unsigned char        packet[1 + MESSAGE_CAP];
			const unsigned char *hci = bytes;
			size_t               size = (size_t)value;
			size_t               in_hci = 0u;
			size_t               length = 0u;

			packet[0] = 0u;
			while ((number = field(hci, size, &in_hci, &value, &bytes)) != 0u)
				if (number == 1u && bytes == NULL)
					packet[0] = (unsigned char)value;
				else if (number == 2u && bytes != NULL && value <= MESSAGE_CAP) {
					length = (size_t)value;
					memcpy(packet + 1, bytes, length);
				}
			trace("from the phone", packet, 1u + length);
			if (packet[0] != 0u && length != 0u && send(to_controller, packet, 1u + length, MSG_NOSIGNAL) < 0)
				say("a packet could not be given to the controller", strerror(errno));
		}
	}
}

/* --- what the client sends ------------------------------------------------- */

static void data_heard(call *c, const unsigned char *p, size_t n)
{
	while (n != 0u) {
		size_t want = 5u;
		size_t take;

		if (c->held >= 5u)
			want += get32(c->message + 1);
		if (want > sizeof c->message) {
			hang_up("a message longer than any of a radio's");
			return;
		}
		take = want - c->held < n ? want - c->held : n;
		memcpy(c->message + c->held, p, take);
		c->held += take;
		p += take;
		n -= take;
		if (c->held >= 5u && c->held == 5u + get32(c->message + 1)) {
			message_heard(c, c->message + 5, c->held - 5u);
			c->held = 0u;
		}
	}
}

static void frame_heard(unsigned type, unsigned flags, uint32_t stream, const unsigned char *p, size_t n)
{
	/* :status 200 from the table, then content-type said in full. */
	static const unsigned char answer[] = "\x88\x00\x0c" "content-type" "\x10" "application/grpc";
	unsigned char              four[4];
	call                      *c = call_of(stream);

	switch (type) {
	case SETTINGS:
		if (flags & ACK)
			break;
		for (size_t at = 0u; at + 6u <= n; at += 6u)
			if (p[at] == 0u && p[at + 1u] == 4u) {  /* SETTINGS_INITIAL_WINDOW_SIZE */
				int64_t now = get32(p + at + 2u) & 0x7fffffffu;

				for (unsigned i = 0u; i < MAX_CALLS; i++)
					calls[i].window += now - first_window;
				first_window = now;
			}
		(void)frame_out(SETTINGS, ACK, 0u, NULL, 0u);
		break;
	case PING:
		if (!(flags & ACK) && n == 8u)
			(void)frame_out(PING, ACK, 0u, p, n);
		break;
	case WINDOW_UPDATE:
		if (n == 4u && stream == 0u)
			window += get32(p) & 0x7fffffffu;
		else if (n == 4u && c != NULL)
			c->window += get32(p) & 0x7fffffffu;
		break;
	case HEADERS:
		if (c != NULL || stream == 0u)
			break;
		for (unsigned i = 0u; i < MAX_CALLS && c == NULL; i++)
			if (calls[i].id == 0u)
				c = &calls[i];
		if (c == NULL) {
			hang_up("more calls than a phone has radios");
			break;
		}
		memset(c, 0, sizeof *c);
		c->id = stream;
		c->window = first_window;
		(void)frame_out(HEADERS, END_HEADERS, stream, answer, sizeof answer - 1u);
		break;
	case DATA:
		if (n == 0u)
			break;
		put32(four, (uint32_t)n);
		(void)frame_out(WINDOW_UPDATE, 0u, 0u, four, 4u);
		if (c == NULL)
			break;
		(void)frame_out(WINDOW_UPDATE, 0u, stream, four, 4u);
		if (flags & PADDED) {
			size_t padding = p[0];

			if (padding + 1u > n)
				break;
			p++;
			n -= padding + 1u;
		}
		data_heard(c, p, n);
		break;
	case RST_STREAM:
		if (c != NULL)
			c->id = 0u;
		break;
	case GOAWAY:
		hang_up("its goodbye");
		break;
	default:
		break;
	}
	if ((type == DATA || type == HEADERS) && (flags & END_STREAM) && (c = call_of(stream)) != NULL)
		c->id = 0u;
}

static void from_client(void)
{
	static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
	ssize_t           got = recv(client, in + in_held, sizeof in - in_held, MSG_DONTWAIT);
	size_t            at = 0u;

	if (got < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (got <= 0) {
		hang_up(got == 0 ? "closed" : strerror(errno));
		return;
	}
	in_held += (size_t)got;
	if (!greeted) {
		if (in_held < sizeof preface - 1u)
			return;
		if (memcmp(in, preface, sizeof preface - 1u) != 0) {
			hang_up("it does not speak HTTP/2");
			return;
		}
		greeted = 1;
		at = sizeof preface - 1u;
		(void)frame_out(SETTINGS, 0u, 0u, NULL, 0u);
	}
	while (client >= 0 && in_held - at >= 9u) {
		size_t n = (size_t)in[at] << 16 | (size_t)in[at + 1u] << 8 | in[at + 2u];

		if (n > sizeof in - 9u) {
			hang_up("a frame longer than was allowed it");
			return;
		}
		if (in_held - at < 9u + n)
			break;
		frame_heard(in[at + 3u], in[at + 4u], get32(in + at + 5u) & 0x7fffffffu, in + at + 9u, n);
		at += 9u + n;
	}
	if (client < 0)
		return;
	in_held -= at;
	memmove(in, in + at, in_held);
}

/* --- the air's port: frames under their length, as the core's switch has them */

static unsigned char air_in[4 + AIR_FRAME];
static size_t        air_held;

/* 0, or -1 where the switch is gone. */
static int from_air(int air)
{
	ssize_t got;

	for (;;) {
		size_t want = 4u;

		if (air_held >= 4u) {
			want += get32(air_in);
			if (want > sizeof air_in)
				return -1;
		}
		if (air_held == want && want > 4u) {
			(void)send(to_radio, air_in + 4, want - 4u, MSG_DONTWAIT | MSG_NOSIGNAL);
			air_held = 0u;
			continue;
		}
		got = recv(air, air_in + air_held, want - air_held, MSG_DONTWAIT);
		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0 && errno == EAGAIN)
			return 0;
		if (got <= 0)
			return -1;
		air_held += (size_t)got;
	}
}

static int onto_air(int air)
{
	unsigned char frame[4 + AIR_FRAME];
	ssize_t       got;

	while ((got = recv(to_radio, frame + 4, AIR_FRAME, MSG_DONTWAIT)) > 0) {
		size_t size = 4u + (size_t)got;
		size_t at = 0u;

		put32(frame, (uint32_t)got);
		while (at < size) {
			ssize_t put = send(air, frame + at, size - at, MSG_NOSIGNAL);

			if (put < 0 && errno == EINTR)
				continue;
			if (put <= 0)
				return -1;
			at += (size_t)put;
		}
	}
	return 0;
}

/* `hull --hull-phone-radio LISTENING AIR MAC`, its descriptors inherited. */
int hull_phone_radio(char **argv)
{
	int           listening;
	int           air;
	int           host[2];
	int           nic[2];
	unsigned      bytes[6];
	unsigned char mac[6];

	if (argv[0] == NULL || argv[1] == NULL || argv[2] == NULL ||
	    sscanf(argv[2], "%2x:%2x:%2x:%2x:%2x:%2x", &bytes[0], &bytes[1], &bytes[2], &bytes[3], &bytes[4],
	           &bytes[5]) != 6) {
		dprintf(2, "hull --hull-phone-radio is started by hull, for a phone on an air\n");
		return 2;
	}
	for (unsigned i = 0u; i < 6u; i++)
		mac[i] = (unsigned char)bytes[i];
	listening = (int)strtol(argv[0], NULL, 10);
	air = (int)strtol(argv[1], NULL, 10);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, host) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, nic) != 0) {
		say("no controller", strerror(errno));
		return 1;
	}
	to_controller = host[0];
	to_radio = nic[0];
	hull_ble_open_at(host[1], nic[1], mac);
	hang_up("");
	for (;;) {
		struct pollfd wait[6] = {
			{ listening, POLLIN, 0 },
			{ client, (short)(POLLIN | (out_held != 0u ? POLLOUT : 0)), 0 },
			{ air, POLLIN, 0 },
			{ host[0], POLLIN, 0 },
			{ hull_ble_host_fd(), POLLIN, 0 },
			{ hull_ble_nic_fd(), POLLIN, 0 },
		};
		unsigned char packet[1100];
		ssize_t       got;

		if (poll(wait, 6, hull_ble_tick()) < 0 && errno != EINTR)
			return 1;
		if (wait[0].revents & POLLIN) {
			int taken = accept4(listening, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

			if (taken >= 0) {
				hang_up("the emulator began another");
				client = taken;
			}
		} else if (client >= 0 && wait[1].revents & (POLLIN | POLLHUP | POLLERR))
			from_client();
		if ((wait[2].revents & (POLLIN | POLLHUP | POLLERR)) && from_air(air) != 0) {
			say("the air ended", "the core's switch let it go");
			return 0;
		}
		hull_ble_from_host();
		hull_ble_from_nic();
		if (onto_air(air) != 0)
			return 0;
		while ((got = recv(host[0], packet, sizeof packet, MSG_DONTWAIT)) > 0)
			to_phone(packet, (size_t)got);
		flush();
	}
}
