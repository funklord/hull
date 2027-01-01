/*
 * phone_radio.c -- an emulated phone's Bluetooth and Wi-Fi on airs of the
 * core's: the controller and the medium behind Google's emulator.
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
 * segment air-NAME. Wi-Fi's are mac80211_hwsim's messages, the phone's
 * kernel having such radios, given to air.c, the medium vms' radios have.
 * Either may be on no air: Android wants a controller all the same, and is
 * given one that hears nobody; Wi-Fi then does not come here, the emulator
 * keeping it (WiFiPacketStream off). Ultra-wideband comes, and is answered
 * nothing.
 *
 * A process of its own, since ble.c is one controller and no more; it ends
 * with the core's thread that started it, or with an air.
 */

#define _GNU_SOURCE

#include "builtin.h"
#include "../agent/air.h"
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
#define MESSAGE_CAP 4096u       /* an HCI packet is 1028 at most, hwsim's message of a frame some 2500 */
#define QUEUE_CAP   (256u * 1024u)
#define FRAME_CAP   (16384u + 9u)
#define AIR_FRAME   2600u       /* an 802.11 frame, 2400 at most, and the air's head */

enum { DATA = 0, HEADERS = 1, RST_STREAM = 3, SETTINGS = 4, PING = 6, GOAWAY = 7, WINDOW_UPDATE = 8, CONTINUATION = 9 };
enum { END_STREAM = 1, ACK = 1, END_HEADERS = 4, PADDED = 8 };
enum { CHIP_UNKNOWN = 0, CHIP_BLUETOOTH = 1, CHIP_WIFI = 2 };  /* the service's own numbers; 3 is UWB */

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
static int            to_controller = -1; /* ble.c's host side */
static int            to_medium = -1;     /* air.c's radios' side */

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

/* The head of field `number`, `n` bytes, n under 16384. */
static size_t bytes_head(unsigned char *m, unsigned number, size_t n)
{
	size_t at = 0u;

	m[at++] = (unsigned char)(number << 3 | 2u);
	if (n >= 128u)
		m[at++] = (unsigned char)(n & 0x7fu) | 0x80u;
	m[at++] = (unsigned char)(n < 128u ? n : n >> 7);
	return at;
}

/* A packet toward the phone's chip, in gRPC's envelope of a flag and a
 * length: PacketResponse's hci_packet (2), an HCIPacket of packet_type (1)
 * and packet (2), the controller's first byte being its type; or its packet
 * (3), hwsim's message as it is. */
static void to_phone(unsigned chip, const unsigned char *packet, size_t n)
{
	unsigned char m[5 + 16 + MESSAGE_CAP];
	size_t        at = 5u;
	call         *c = NULL;

	for (unsigned i = 0u; i < MAX_CALLS; i++)
		if (calls[i].id != 0u && calls[i].chip == chip)
			c = &calls[i];
	if (c == NULL || n < 1u || n > MESSAGE_CAP)
		return;
	trace(chip == CHIP_WIFI ? "to the phone's Wi-Fi" : "to the phone", packet, n);
	if (chip == CHIP_BLUETOOTH) {
		n--;
		at += bytes_head(m + at, 2u, 2u + (n < 128u ? 2u : 3u) + n);
		m[at++] = 1u << 3;
		m[at++] = *packet++;
		at += bytes_head(m + at, 2u, n);
	} else {
		at += bytes_head(m + at, 3u, n);
	}
	memcpy(m + at, packet, n);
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
			say("a radio of the phone's", c->chip == CHIP_BLUETOOTH ? "Bluetooth" :
			                              c->chip == CHIP_WIFI ? "Wi-Fi" : "one answered nothing");
		} else if (number == 3u && bytes != NULL && c->chip == CHIP_WIFI) {
			trace("from the phone's Wi-Fi", bytes, (size_t)value);
			if (to_medium >= 0 && send(to_medium, bytes, (size_t)value, MSG_NOSIGNAL) < 0)
				say("a frame could not be given to the air", strerror(errno));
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

/* --- the ports on the airs: frames under their length, as the core's switch has them */

typedef struct {
	int           fd;              /* the core's end of it, -1 where there is none */
	int           bluetooth;       /* ble.c's NIC's other end, and air.c's: -1 where it is not on this air */
	int           wifi;
	unsigned char held[4 + AIR_FRAME];
	size_t        held_length;
} port;

static int port_send(int fd, const unsigned char *p, size_t n)
{
	while (n != 0u) {
		ssize_t put = send(fd, p, n, MSG_NOSIGNAL);

		if (put < 0 && errno == EINTR)
			continue;
		if (put <= 0)
			return -1;
		p += put;
		n -= (size_t)put;
	}
	return 0;
}

/* 1 where a frame came and was given on, 0 where none is waiting, or -1
 * where the switch is gone. */
static int from_air(port *p)
{
	ssize_t got;

	for (;;) {
		size_t want = 4u;

		if (p->held_length >= 4u) {
			want += get32(p->held);
			if (want > sizeof p->held)
				return -1;
		}
		if (p->held_length == want && want > 4u) {
			if (p->bluetooth >= 0)
				(void)send(p->bluetooth, p->held + 4, want - 4u, MSG_DONTWAIT | MSG_NOSIGNAL);
			if (p->wifi >= 0)
				(void)send(p->wifi, p->held + 4, want - 4u, MSG_DONTWAIT | MSG_NOSIGNAL);
			p->held_length = 0u;
			return 1;
		}
		got = recv(p->fd, p->held + p->held_length, want - p->held_length, MSG_DONTWAIT);
		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0 && errno == EAGAIN)
			return 0;
		if (got <= 0)
			return -1;
		p->held_length += (size_t)got;
	}
}

/* What a radio sent, onto its air; where it is on none, nowhere. */
static int onto_air(const port *p, int radio)
{
	unsigned char frame[4 + AIR_FRAME];
	ssize_t       got;

	while (radio >= 0 && (got = recv(radio, frame + 4, AIR_FRAME, MSG_DONTWAIT)) > 0) {
		put32(frame, (uint32_t)got);
		if (p != NULL && port_send(p->fd, frame, 4u + (size_t)got) != 0)
			return -1;
	}
	return 0;
}

static int address_of(const char *text, unsigned char mac[6])
{
	unsigned bytes[6];

	if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x", &bytes[0], &bytes[1], &bytes[2], &bytes[3], &bytes[4], &bytes[5]) != 6)
		return -1;
	for (unsigned i = 0u; i < 6u; i++)
		mac[i] = (unsigned char)bytes[i];
	return 0;
}

/* `hull --hull-phone-radio LISTENING BLUETOOTH MAC WIFI MAC`, descriptors
 * inherited, each of the two a port on its air and the address there; -1
 * and any address where it is on none, and the same descriptor twice where
 * both are on one. */
int hull_phone_radio(char **argv)
{
	int           listening;
	int           host[2];
	int           ble[2];
	int           radios[2] = { -1, -1 };
	int           wifi[2] = { -1, -1 };
	port          ports[2] = { { .fd = -1, .bluetooth = -1, .wifi = -1 }, { .fd = -1, .bluetooth = -1, .wifi = -1 } };
	port         *wifi_port = NULL;
	unsigned char ble_mac[6];
	unsigned char wifi_mac[6];

	for (unsigned i = 0u; i < 5u; i++)
		if (argv[i] == NULL || (i % 2u == 0u && i != 0u && address_of(argv[i], i == 2u ? ble_mac : wifi_mac) != 0)) {
			dprintf(2, "hull --hull-phone-radio is started by hull, for a phone on an air\n");
			return 2;
		}
	listening = (int)strtol(argv[0], NULL, 10);
	ports[0].fd = (int)strtol(argv[1], NULL, 10);
	ports[1].fd = (int)strtol(argv[3], NULL, 10);
	if (ports[1].fd >= 0) {
		wifi_port = ports[1].fd == ports[0].fd ? &ports[0] : &ports[1];
		if (wifi_port == &ports[0])
			ports[1].fd = -1;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, host) != 0 ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ble) != 0 ||
	    (wifi_port != NULL && (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, radios) != 0 ||
	                           socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, wifi) != 0))) {
		say("no controller", strerror(errno));
		return 1;
	}
	to_controller = host[0];
	to_medium = radios[0];
	if (ports[0].fd >= 0)
		ports[0].bluetooth = ble[0];
	if (wifi_port != NULL) {
		wifi_port->wifi = wifi[0];
		hull_air_open_at(radios[1], wifi[1], wifi_mac);
	}
	hull_ble_open_at(host[1], ble[1], ble_mac);
	hang_up("");
	for (;;) {
		struct pollfd wait[11] = {
			{ listening, POLLIN, 0 },
			{ client, (short)(POLLIN | (out_held != 0u ? POLLOUT : 0)), 0 },
			{ ports[0].fd, POLLIN, 0 },
			{ ports[1].fd, POLLIN, 0 },
			{ host[0], POLLIN, 0 },
			{ ble[0], POLLIN, 0 },
			{ hull_ble_host_fd(), POLLIN, 0 },
			{ hull_ble_nic_fd(), POLLIN, 0 },
			{ radios[0], POLLIN, 0 },
			{ wifi[0], POLLIN, 0 },
			{ wifi[1], POLLIN, 0 },
		};
		unsigned char packet[MESSAGE_CAP];
		ssize_t       got;

		if (poll(wait, 11, hull_ble_tick()) < 0 && errno != EINTR)
			return 1;
		if (wait[0].revents & POLLIN) {
			int taken = accept4(listening, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

			if (taken >= 0) {
				hang_up("the emulator began another");
				client = taken;
			}
		} else if (client >= 0 && wait[1].revents & (POLLIN | POLLHUP | POLLERR))
			from_client();
		for (unsigned i = 0u; i < 2u; i++) {
			int more = wait[2u + i].revents & (POLLIN | POLLHUP | POLLERR) ? 1 : 0;

			/* A few at a time, each given on before the next can fill
			 * the sockets between: what those drop is lost. */
			for (unsigned frames = 0u; more > 0 && frames < 32u; frames++)
				more = from_air(&ports[i]);
			if (more < 0) {
				say("the air ended", "the core's switch let it go");
				return 0;
			}
		}
		hull_ble_from_host();
		hull_ble_from_nic();
		if (wifi_port != NULL) {
			hull_air_from_radios();
			hull_air_from_nic();
		}
		if (onto_air(ports[0].fd >= 0 ? &ports[0] : NULL, ble[0]) != 0 || onto_air(wifi_port, wifi[0]) != 0)
			return 0;
		while ((got = recv(host[0], packet, sizeof packet, MSG_DONTWAIT)) > 0)
			to_phone(CHIP_BLUETOOTH, packet, (size_t)got);
		while (radios[0] >= 0 && (got = recv(radios[0], packet, sizeof packet, MSG_DONTWAIT)) > 0)
			to_phone(CHIP_WIFI, packet, (size_t)got);
		flush();
	}
}
