/*
 * ble.c -- a vm's Bluetooth LE controller on an air of the core's; see
 * ble.h.
 *
 * /dev/vhci, given its vendor packet, makes an HCI device whose controller
 * is whoever holds the descriptor: the kernel writes it commands and ACL
 * data as H4 packets and reads back events. This agent answers as a small
 * LE-only controller of Bluetooth 5.0 with no extended advertising, so
 * that the kernel and BlueZ use the legacy commands: the reads the kernel
 * makes as it brings hci0 up, then advertising, scanning and connections.
 *
 * On the air, an advertiser sends its advert each interval as a frame of
 * kind 5, its data and scan response together; a scanner hears it at the
 * signal the core's table gives for the advertiser's machine and reports
 * it, with its scan response where the scan is active, unless that is below
 * HULL_AIR_FLOOR. A connection is the central's CONNECT to an advertiser it
 * hears, answered by the advertiser's ACCEPT (kind 6 frames), then each
 * side's data and a keep-alive every KEEPALIVE_MS; a side that hears
 * nothing of the other above the floor for the supervision timeout drops
 * the link with Connection Timeout (0x08), so a machine walked out of range
 * loses it, as a real one does. Data is delivered while the link lives, as
 * the link layer's acknowledgements and retransmissions would.
 *
 * Encryption is the host's pairing (SMP runs in the guest's kernel) and
 * the controller's handshake of the keys: the central's LTK travels to the
 * peripheral in the clear, and is compared with what its host answers. The
 * same key encrypts, another drops the link (MIC failure, 0x3d), none
 * refuses (0x06). No frame is enciphered.
 *
 * Not modelled: channels, timing within an interval, collisions, PHYs other
 * than 1M, data length extension, privacy's resolving list, extended
 * advertising, a link differing each way.
 */

#define _GNU_SOURCE

#include "ble.h"
#include "air.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/if_packet.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define MAX_TABLE      64u
#define MAX_LINKS      8u
#define MAX_SEEN       128u   /* adverts reported in one scan, for duplicates */
#define MAX_ACCEPT     16u    /* the accept list */
#define KEEPALIVE_MS   100
#define SUPERVISION_FLOOR_MS 1000  /* a guest's scheduling, not the air's */
#define PROCEDURE_MS   40000       /* a link layer waits no longer for the peer's answer */
#define ADVERT_FLOOR_MS 100        /* the fastest an advert is repeated */
#define LE_MTU         251u
#define LE_PACKETS     8u

/* Link operations, a kind 6 frame's byte after its kind. */
enum {
	LINK_CONNECT = 1,
	LINK_ACCEPT = 2,
	LINK_DATA = 3,
	LINK_TERMINATE = 4,
	LINK_KEEPALIVE = 5,
	LINK_ENCRYPT = 6,
	LINK_ENCRYPTED = 7,
	LINK_UPDATE = 8,
};

typedef struct {
	unsigned char nic[6];
	unsigned      index;
	int           signal;
} heard_at;

typedef struct {
	int           used;
	unsigned      handle;
	unsigned char peer_nic[6];
	int           central;          /* this side's role */
	unsigned      peer_type;        /* the peer's address, as reported */
	unsigned char peer[6];
	unsigned      interval, latency, timeout;  /* in the spec's units */
	long long     heard_ms;         /* the peer last heard above the floor */
	long long     keepalive_ms;     /* this side's next keep-alive */
	int           encrypted;
	int           asked;            /* a peripheral's LTK Request outstanding */
	unsigned char ltk[16];          /* the central's key, at the peripheral */
	long long     securing_ms;      /* since when encryption is being agreed on, or 0 */
	int           update_held;      /* an update asked for meanwhile, its parameters above */
} ble_link;

static int           host_fd = -1;  /* /dev/vhci */
static int           nic_fd = -1;
static int           phone;         /* the host is an emulated phone's Android, not a kernel */
static unsigned char nic_address[6];
static unsigned char public_address[6];   /* wire order, least significant first */
static unsigned char random_address[6];
static heard_at      table[MAX_TABLE];
static unsigned      table_count;
static ble_link        links[MAX_LINKS];

/* The host's data for a link whose encryption is being agreed on. A link
 * layer sends nothing else until that is done, and a peer's firmware ends a
 * link on which something else comes; the host sends no more than it was
 * told there are buffers for, which these are. In order of arrival. */
static struct {
	unsigned      handle;
	unsigned      length;
	unsigned char body[3 + LE_MTU];
} held[LE_PACKETS];
static unsigned      held_count;
static unsigned      next_handle = 1u;

static struct {
	int           enabled;
	unsigned      type;          /* the PDU: 0 ADV_IND, 1 DIRECT_IND, 2 SCAN_IND, 3 NONCONN_IND */
	int           high_duty;     /* directed at high duty, which gives up after 1.28 s */
	unsigned      own_type;
	unsigned      direct_type;
	unsigned char direct[6];
	unsigned      filter;
	unsigned      interval_ms;
	unsigned char data[31];
	unsigned      data_length;
	unsigned char response[31];
	unsigned      response_length;
	long long     next_ms;
	long long     ends_ms;
} advert = { .interval_ms = 1280u };

static struct {
	int      enabled;
	int      active;
	unsigned own_type;
	unsigned filter;
	int      no_duplicates;
	struct {
		unsigned char address[6];
		unsigned      type;
		unsigned      event;
	} seen[MAX_SEEN];
	unsigned seen_count;
} scan;

static struct {
	unsigned      type;
	unsigned char address[6];
} accept_list[MAX_ACCEPT];
static unsigned accept_count;

/* An LE Create Connection waiting for an advert to answer. */
static struct {
	int           pending;
	unsigned      filter;
	unsigned      peer_type;
	unsigned char peer[6];
	unsigned      own_type;
	unsigned      interval, latency, timeout;
	unsigned char to_nic[6];   /* where CONNECT went, once it has */
	long long     sent_ms;
} creating;

static void say(const char *what, const char *detail)
{
	fprintf(stderr, "hull-agent: bluetooth: %s: %s\n", what, detail);
}

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static unsigned get16(const unsigned char *p)
{
	return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static void put16(unsigned char *p, unsigned v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
}

/* An address in BlueZ's order for the log. */
static const char *written(const unsigned char a[6], char out[18])
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
	return out;
}

void hull_ble_address(const unsigned char nic[6], unsigned char out[6])
{
	out[0] = 0x48;
	out[1] = 0x55;
	out[2] = 0x4c;
	out[3] = nic[3];
	out[4] = nic[4];
	out[5] = nic[5];
}

/* The address of `type` this controller goes by: public, or the random one
 * the host set; 2 and 3, a resolvable one failing back, taken as 0 and 1. */
static const unsigned char *own(unsigned type)
{
	return (type & 1u) ? random_address : public_address;
}

/* --- to the host ----------------------------------------------------------- */

static void to_host(const unsigned char *packet, size_t n)
{
	if (write(host_fd, packet, n) != (ssize_t)n)
		say("an event could not be given to the host", strerror(errno));
}

static void event(unsigned code, const unsigned char *params, size_t n)
{
	unsigned char packet[3 + 255];

	if (n > 255u)
		n = 255u;
	packet[0] = 0x04;
	packet[1] = (unsigned char)code;
	packet[2] = (unsigned char)n;
	memcpy(packet + 3, params, n);
	to_host(packet, 3u + n);
}

static void complete(unsigned opcode, const unsigned char *ret, size_t n)
{
	unsigned char p[3 + 252];

	p[0] = 1u;
	put16(p + 1, opcode);
	memcpy(p + 3, ret, n);
	event(0x0e, p, 3u + n);
}

static void complete_status(unsigned opcode, unsigned status)
{
	unsigned char s = (unsigned char)status;

	complete(opcode, &s, 1u);
}

static void status(unsigned opcode, unsigned st)
{
	unsigned char p[4];

	p[0] = (unsigned char)st;
	p[1] = 1u;
	put16(p + 2, opcode);
	event(0x0f, p, 4u);
}

static void meta(const unsigned char *params, size_t n)
{
	event(0x3e, params, n);
}

static void disconnected(ble_link *l, unsigned reason)
{
	unsigned char p[4] = { 0u };
	char          a[18];
	char          why[64];
	unsigned      kept = 0u;

	put16(p + 1, l->handle);
	p[3] = (unsigned char)reason;
	event(0x05, p, 4u);
	snprintf(why, sizeof why, "%s, reason 0x%02x", written(l->peer, a), reason);
	say("a link ended", why);
	l->used = 0;
	/* What it held is lost with it, as the host counts it. */
	for (unsigned i = 0u; i < held_count; i++)
		if (held[i].handle != l->handle)
			held[kept++] = held[i];
	held_count = kept;
}

static void connection_complete(unsigned st, const ble_link *l, unsigned peer_type, const unsigned char peer[6],
                                int central, unsigned interval, unsigned latency, unsigned timeout)
{
	unsigned char p[19] = { 0x01 };

	p[1] = (unsigned char)st;
	put16(p + 2, l != NULL ? l->handle : 0u);
	p[4] = (unsigned char)(central ? 0u : 1u);
	p[5] = (unsigned char)(peer_type & 1u);
	if (peer != NULL)
		memcpy(p + 6, peer, 6u);
	put16(p + 12, interval);
	put16(p + 14, latency);
	put16(p + 16, timeout);
	p[18] = 0u;
	meta(p, sizeof p);
}

/* --- the air --------------------------------------------------------------- */

static int signal_from(const unsigned char nic[6])
{
	int found = HULL_AIR_NEAR;

	for (unsigned i = 0u; i < table_count; i++)
		if (memcmp(table[i].nic, nic, 6u) == 0) {
			if (table[i].index == 255u)
				return table[i].signal;
			found = table[i].signal;
		}
	return found;
}

static void on_air(unsigned char *frame, size_t n)
{
	memset(frame, 0xff, 6u);
	memcpy(frame + 6, nic_address, 6u);
	frame[12] = (unsigned char)(HULL_AIR_ETHERTYPE >> 8);
	frame[13] = (unsigned char)(HULL_AIR_ETHERTYPE & 0xffu);
	if (send(nic_fd, frame, n, MSG_DONTWAIT) < 0 && errno != EAGAIN && errno != ENOBUFS)
		say("a frame could not go on the air", strerror(errno));
}

/* A link frame toward `nic`: its operation and `n` bytes of body. */
static void link_send(const unsigned char nic[6], unsigned op, const unsigned char *body, size_t n)
{
	unsigned char frame[22 + 4 + 300];

	if (n > 300u)
		return;
	frame[14] = HULL_AIR_LINK;
	frame[15] = (unsigned char)op;
	memcpy(frame + 16, nic, 6u);
	if (n != 0u)
		memcpy(frame + 22, body, n);
	on_air(frame, 22u + n);
}

static void send_advert(void)
{
	unsigned char frame[94] = { 0u };

	frame[14] = HULL_AIR_ADVERT;
	frame[15] = (unsigned char)advert.type;
	frame[16] = (unsigned char)(advert.own_type & 1u);
	memcpy(frame + 17, own(advert.own_type), 6u);
	frame[23] = (unsigned char)(advert.direct_type & 1u);
	memcpy(frame + 24, advert.direct, 6u);
	frame[30] = (unsigned char)advert.data_length;
	memcpy(frame + 31, advert.data, advert.data_length);
	frame[62] = (unsigned char)advert.response_length;
	memcpy(frame + 63, advert.response, advert.response_length);
	on_air(frame, sizeof frame);
}

static ble_link *link_of(const unsigned char nic[6])
{
	for (unsigned i = 0u; i < MAX_LINKS; i++)
		if (links[i].used && memcmp(links[i].peer_nic, nic, 6u) == 0)
			return &links[i];
	return NULL;
}

static ble_link *link_by_handle(unsigned handle)
{
	for (unsigned i = 0u; i < MAX_LINKS; i++)
		if (links[i].used && links[i].handle == handle)
			return &links[i];
	return NULL;
}

static ble_link *new_link(const unsigned char nic[6], int central, unsigned interval, unsigned latency,
                      unsigned timeout)
{
	for (unsigned i = 0u; i < MAX_LINKS; i++)
		if (!links[i].used) {
			ble_link *l = &links[i];

			memset(l, 0, sizeof *l);
			l->used = 1;
			l->handle = next_handle;
			next_handle = next_handle >= 0x0effu ? 1u : next_handle + 1u;
			memcpy(l->peer_nic, nic, 6u);
			l->central = central;
			l->interval = interval;
			l->latency = latency;
			l->timeout = timeout;
			l->heard_ms = now_ms();
			l->keepalive_ms = l->heard_ms;
			return l;
		}
	return NULL;
}

/* The supervision timeout, in ms, held to SUPERVISION_FLOOR_MS at least. */
static long long supervision_ms(const ble_link *l)
{
	long long ms = (long long)l->timeout * 10;

	return ms < SUPERVISION_FLOOR_MS ? SUPERVISION_FLOOR_MS : ms;
}

static int in_accept_list(unsigned type, const unsigned char address[6])
{
	for (unsigned i = 0u; i < accept_count; i++)
		if ((accept_list[i].type & 1u) == (type & 1u) && memcmp(accept_list[i].address, address, 6u) == 0)
			return 1;
	return 0;
}

static void report(unsigned event_type, unsigned type, const unsigned char address[6],
                   const unsigned char *data, unsigned n, int rssi)
{
	unsigned char p[2 + 1 + 1 + 6 + 1 + 31 + 1];

	if (scan.no_duplicates) {
		unsigned k;

		for (k = 0u; k < scan.seen_count; k++)
			if (scan.seen[k].type == type && scan.seen[k].event == event_type &&
			    memcmp(scan.seen[k].address, address, 6u) == 0)
				return;
		if (scan.seen_count < MAX_SEEN) {
			memcpy(scan.seen[scan.seen_count].address, address, 6u);
			scan.seen[scan.seen_count].type = type;
			scan.seen[scan.seen_count].event = event_type;
			scan.seen_count++;
		}
	}
	p[0] = 0x02;
	p[1] = 1u;
	p[2] = (unsigned char)event_type;
	p[3] = (unsigned char)type;
	memcpy(p + 4, address, 6u);
	p[10] = (unsigned char)n;
	memcpy(p + 11, data, n);
	p[11 + n] = (unsigned char)(signed char)rssi;
	meta(p, 12u + n);
}

/* An advert heard from the machine whose NIC is `from`. */
static void advert_heard(const unsigned char *from, const unsigned char *f, size_t n)
{
	unsigned      pdu = f[15];
	unsigned      type = f[16] & 1u;
	const unsigned char *address = f + 17;
	unsigned      direct_type = f[23] & 1u;
	const unsigned char *direct = f + 24;
	unsigned      data_length = f[30] > 31u ? 31u : f[30];
	unsigned      response_length = f[62] > 31u ? 31u : f[62];
	int           rssi = signal_from(from);

	if (n < 94u || rssi < HULL_AIR_FLOOR)
		return;
	/* A directed advert is for the one it names. */
	if (pdu == 1u) {
		unsigned ours = creating.pending ? creating.own_type : scan.own_type;

		if (direct_type != (ours & 1u) || memcmp(direct, own(ours), 6u) != 0)
			return;
	}
	/* A connection waiting for it. */
	if (creating.pending && (pdu == 0u || pdu == 1u) &&
	    (creating.filter == 1u ? in_accept_list(type, address)
	                           : (creating.peer_type & 1u) == type && memcmp(creating.peer, address, 6u) == 0) &&
	    (memcmp(creating.to_nic, from, 6u) != 0 || now_ms() - creating.sent_ms > 500)) {
		unsigned char body[20];
		char          a[18];

		body[0] = (unsigned char)(creating.own_type & 1u);
		memcpy(body + 1, own(creating.own_type), 6u);
		body[7] = (unsigned char)type;
		memcpy(body + 8, address, 6u);
		put16(body + 14, creating.interval);
		put16(body + 16, creating.latency);
		put16(body + 18, creating.timeout);
		memcpy(creating.to_nic, from, 6u);
		creating.sent_ms = now_ms();
		link_send(from, LINK_CONNECT, body, sizeof body);
		say("connecting to an advertiser heard", written(address, a));
	}
	if (!scan.enabled)
		return;
	if (scan.filter & 1u && pdu != 1u && !in_accept_list(type, address))
		return;
	report(pdu, type, address, f + 31, data_length, rssi);
	if (scan.active && (pdu == 0u || pdu == 2u))
		report(4u, type, address, f + 63, response_length, rssi);
}

static void connect_heard(const unsigned char *from, const unsigned char *b, size_t n)
{
	ble_link    *l;
	unsigned central_type = b[0] & 1u;
	const unsigned char *central = b + 1;
	char     a[18];

	if (n < 20u)
		return;
	if ((l = link_of(from)) != NULL) {
		/* The central asked again before hearing the ACCEPT. */
		unsigned char body[7];

		body[0] = (unsigned char)(advert.own_type & 1u);
		memcpy(body + 1, own(advert.own_type), 6u);
		link_send(from, LINK_ACCEPT, body, sizeof body);
		return;
	}
	if (!advert.enabled || (advert.type != 0u && advert.type != 1u) || (b[7] & 1u) != (advert.own_type & 1u) ||
	    memcmp(b + 8, own(advert.own_type), 6u) != 0)
		return;
	if (advert.type == 1u && (central_type != (advert.direct_type & 1u) || memcmp(central, advert.direct, 6u) != 0))
		return;
	if ((advert.filter & 2u) && !in_accept_list(central_type, central)) {
		say("a connection refused by the accept list", written(central, a));
		return;
	}
	if ((l = new_link(from, 0, get16(b + 14), get16(b + 16), get16(b + 18))) == NULL) {
		say("a connection refused", "every link is in use");
		return;
	}
	l->peer_type = central_type;
	memcpy(l->peer, central, 6u);
	/* A peripheral's advertising ends with its connection. */
	advert.enabled = 0;
	{
		unsigned char body[7];

		body[0] = (unsigned char)(advert.own_type & 1u);
		memcpy(body + 1, own(advert.own_type), 6u);
		link_send(from, LINK_ACCEPT, body, sizeof body);
	}
	connection_complete(0u, l, central_type, central, 0, l->interval, l->latency, l->timeout);
	say("connected, as the peripheral, to", written(central, a));
}

static void accept_heard(const unsigned char *from, const unsigned char *b, size_t n)
{
	ble_link *l;
	char  a[18];

	if (n < 7u || link_of(from) != NULL)
		return;
	if (!creating.pending || memcmp(creating.to_nic, from, 6u) != 0) {
		unsigned char reason = 0x08;

		/* An answer to a connection given up: the peripheral is told. */
		link_send(from, LINK_TERMINATE, &reason, 1u);
		return;
	}
	creating.pending = 0;
	if ((l = new_link(from, 1, creating.interval, creating.latency, creating.timeout)) == NULL) {
		connection_complete(0x09, NULL, b[0], b + 1, 1, 0u, 0u, 0u);
		return;
	}
	l->peer_type = b[0] & 1u;
	memcpy(l->peer, b + 1, 6u);
	connection_complete(0u, l, l->peer_type, l->peer, 1, l->interval, l->latency, l->timeout);
	say("connected, as the central, to", written(l->peer, a));
}

/* One of the host's packets sent, or lost with its link: its buffer back. */
static void packet_done(unsigned handle)
{
	unsigned char e[5];

	e[0] = 1u;
	put16(e + 1, handle);
	put16(e + 3, 1u);
	event(0x13, e, sizeof e);  /* Number Of Completed Packets */
}

static void update_link(ble_link *l)
{
	unsigned char body[6];
	unsigned char e[10] = { 0x03, 0x00 };

	l->update_held = 0;
	put16(body, l->interval);
	put16(body + 2, l->latency);
	put16(body + 4, l->timeout);
	link_send(l->peer_nic, LINK_UPDATE, body, sizeof body);
	put16(e + 2, l->handle);
	memcpy(e + 4, body, 6u);
	meta(e, sizeof e);
}

/* Encryption agreed on or refused: what waited for that goes, in order. */
static void secured(ble_link *l)
{
	unsigned kept = 0u;

	l->securing_ms = 0;
	for (unsigned i = 0u; i < held_count; i++)
		if (held[i].handle == l->handle) {
			link_send(l->peer_nic, LINK_DATA, held[i].body, held[i].length);
			packet_done(l->handle);
		} else
			held[kept++] = held[i];
	held_count = kept;
	if (l->update_held)
		update_link(l);
}

static void encryption_change(ble_link *l, unsigned st, unsigned on)
{
	unsigned char p[4];

	p[0] = (unsigned char)st;
	put16(p + 1, l->handle);
	p[3] = (unsigned char)on;
	if (st == 0u && l->encrypted) {
		event(0x30, p, 3u);  /* Encryption Key Refresh Complete */
		return;
	}
	event(0x08, p, 4u);
	if (st == 0u)
		l->encrypted = (int)on;
}

static void link_heard(const unsigned char *from, const unsigned char *f, size_t n)
{
	unsigned             op = f[15];
	const unsigned char *b = f + 22;
	size_t               m = n - 22u;
	ble_link                *l;

	if (memcmp(f + 16, nic_address, 6u) != 0)
		return;
	if (op == LINK_CONNECT) {
		if (signal_from(from) >= HULL_AIR_FLOOR)
			connect_heard(from, b, m);
		return;
	}
	if (op == LINK_ACCEPT) {
		if (signal_from(from) >= HULL_AIR_FLOOR)
			accept_heard(from, b, m);
		return;
	}
	if ((l = link_of(from)) == NULL) {
		unsigned char reason = 0x08;

		/* A link this side no longer has: the other is told, once. */
		if (op != LINK_TERMINATE)
			link_send(from, LINK_TERMINATE, &reason, 1u);
		return;
	}
	if (signal_from(from) >= HULL_AIR_FLOOR)
		l->heard_ms = now_ms();
	switch (op) {
	case LINK_DATA:
		if (m >= 3u && get16(b + 1) <= m - 3u && get16(b + 1) <= LE_MTU) {
			unsigned char packet[5 + LE_MTU];
			unsigned      length = get16(b + 1);

			packet[0] = 0x02;
			put16(packet + 1, l->handle | (unsigned)(b[0] & 0x3u) << 12);
			put16(packet + 3, length);
			memcpy(packet + 5, b + 3, length);
			to_host(packet, 5u + length);
		}
		break;
	case LINK_TERMINATE:
		disconnected(l, m >= 1u ? b[0] : 0x13);
		break;
	case LINK_ENCRYPT:
		if (m >= 26u && !l->central) {
			unsigned char p[13] = { 0x05 };

			memcpy(l->ltk, b + 10, 16u);
			l->asked = 1;
			l->securing_ms = now_ms();
			put16(p + 1, l->handle);
			memcpy(p + 3, b, 10u);  /* Rand and EDIV */
			meta(p, sizeof p);
		}
		break;
	case LINK_ENCRYPTED:
		if (m >= 1u && l->central) {
			if (b[0] == 0x3du)
				disconnected(l, 0x3d);
			else {
				encryption_change(l, b[0], b[0] == 0u);
				secured(l);
			}
		}
		break;
	case LINK_UPDATE:
		if (m >= 6u) {
			unsigned char p[10] = { 0x03, 0x00 };

			l->interval = get16(b);
			l->latency = get16(b + 2);
			l->timeout = get16(b + 4);
			put16(p + 2, l->handle);
			memcpy(p + 4, b, 6u);
			meta(p, sizeof p);
		}
		break;
	default:
		break;
	}
}

static void table_given(const unsigned char *p, size_t n)
{
	char          text[160];
	unsigned      was = table_count;
	heard_at      old[MAX_TABLE];
	size_t        used = 0u;
	int           named = 0;   /* a machine the table before did not name */
	static const unsigned char none[6];

	memcpy(old, table, sizeof old);
	table_count = 0u;
	for (size_t at = 0u; at + 8u <= n && table_count < MAX_TABLE; at += 8u) {
		/* Zeros pad a short table to Ethernet's shortest: no radio. */
		if (memcmp(p + at, none, 6u) == 0)
			continue;
		memcpy(table[table_count].nic, p + at, 6u);
		table[table_count].index  = p[at + 6];
		table[table_count].signal = (int)(signed char)p[at + 7];
		table_count++;
	}
	/* Said where it changed: what the scans and links here will hear. */
	if (was == table_count && memcmp(old, table, table_count * sizeof table[0]) == 0)
		return;
	for (unsigned i = 0u; i < table_count && !named; i++) {
		unsigned k;

		for (k = 0u; k < was && memcmp(old[k].nic, table[i].nic, 6u) != 0; k++)
			;
		named = k == was;
	}
	for (unsigned i = 0u; i < table_count && used + 30u < sizeof text; i++)
		used += (size_t)snprintf(text + used, sizeof text - used, "%s%02x:%02x:%02x=%d", i != 0u ? " " : "",
		                       table[i].nic[3], table[i].nic[4], table[i].nic[5], table[i].signal);
	say("the air's table", table_count == 0u ? "empty" : text);
	/* A scan filtering duplicates reports each advertiser once, at what
	 * it was first heard at: one heard before the table named its machine
	 * -- places told after the scan began -- stayed at the default -50.
	 * Each is reported again where the table names a machine anew; not
	 * for a signal changing, which fading does every step. */
	if (named && scan.enabled && scan.no_duplicates && scan.seen_count != 0u) {
		scan.seen_count = 0u;
		say("scanning", "the table names a machine anew: each advertiser reported again");
	}
}

void hull_ble_from_nic(void)
{
	unsigned char      bytes[2048];
	struct sockaddr_ll from;
	socklen_t          size = sizeof from;
	ssize_t            got;

	memset(&from, 0, sizeof from);
	while ((got = recvfrom(nic_fd, bytes, sizeof bytes, MSG_DONTWAIT, (struct sockaddr *)&from, &size)) > 0) {
		size = sizeof from;
		if (from.sll_pkttype == PACKET_OUTGOING || got < 15 || memcmp(bytes + 6, nic_address, 6u) == 0)
			continue;
		if (bytes[14] == HULL_AIR_SIGNAL)
			table_given(bytes + 15, (size_t)got - 15u);
		else if (bytes[14] == HULL_AIR_ADVERT && got >= 94)
			advert_heard(bytes + 6, bytes, (size_t)got);
		else if (bytes[14] == HULL_AIR_LINK && got >= 22)
			link_heard(bytes + 6, bytes, (size_t)got);
	}
}

/* --- the host's commands --------------------------------------------------- */

/* The commands this controller says it has (Core 5.0 Vol 4 Part E 6.27),
 * the kernel choosing what to send by them: none of BR/EDR's, none of
 * extended advertising's or scanning's. */
static void supported_commands(unsigned char c[64])
{
	memset(c, 0, 64u);
	c[0]  = 0x20;  /* Disconnect */
	c[2]  = 0x80;  /* Read Remote Version Information */
	c[5]  = 0xc0;  /* Set Event Mask, Reset */
	c[14] = 0xa8;  /* Read Local Version, Read Local Supported Features, Read Buffer Size */
	c[15] = 0x22;  /* Read BD_ADDR, Read RSSI */
	c[25] = 0xf7;  /* LE Set Event Mask, Read Buffer Size, Read Local Features, Set Random
	                * Address, Set Advertising Parameters, Read Advertising Channel Tx
	                * Power, Set Advertising Data */
	c[26] = 0xff;  /* Scan Response Data, Advertise Enable, Scan Parameters, Scan Enable,
	                * Create Connection and its Cancel, Accept List Size and Clear */
	c[27] = 0xa7;  /* Add to and Remove from the Accept List, Connection Update, Read Remote
	                * Features, Rand */
	c[28] = 0x0f;  /* Start Encryption, LTK Request Reply and Negative Reply, Read Supported
	                * States */
}

/* --- a phone's classic half ------------------------------------------------ */

/*
 * An emulated phone's kernel, and then its Android, bring their controller
 * up with classic Bluetooth's commands as well, and give up where one they
 * hold for given is unknown. So an emulated
 * phone's controller (hull_ble_open_at) is of both kinds, its classic
 * half a radio that works and hears nobody, no air of hull's carrying any:
 * an inquiry ends with none found, a device called does not answer.
 */
static struct {
	long long     inquiry_ends_ms;   /* 0 where none runs */
	long long     page_ends_ms;
	unsigned char paged[6];
	int           for_its_name;      /* a Remote Name Request, not a connection */
	int           simple_pairing;    /* the host's word, read back as its features */
	int           le_host;
	int           secure;
	unsigned char name[248];
	unsigned char class[3];          /* of device, as written */
} classic;

static void classic_commands(unsigned char c[64])
{
	c[0]  |= 0x13;  /* Inquiry and its Cancel, Create Connection */
	c[2]  |= 0x08;  /* Remote Name Request */
	c[5]  |= 0x10;  /* Write Default Link Policy Settings */
	c[6]  |= 0x01;  /* Set Event Filter */
	c[7]  |= 0x3f;  /* Delete Stored Link Key, the local name, the connection accept and page timeouts */
	c[8]  |= 0x3f;  /* the page timeout and scan enable, their activity */
	c[9]  |= 0x0f;  /* inquiry scan activity, the class of device */
	c[11] |= 0x80;  /* Write Current IAC LAP */
	c[12] |= 0x73;  /* the inquiry's scan type and mode, the page's scan type */
	c[14] |= 0x40;  /* Read Local Extended Features */
	c[17] |= 0x76;  /* the extended inquiry response, Simple Pairing's mode, its tx power */
	c[24] |= 0x60;  /* LE Host Support */
	c[32] |= 0x0c;  /* Secure Connections Host Support */
}

static void classic_features(unsigned page, unsigned char f[8])
{
	static const unsigned char supported[8] = {
		0xff, 0xff, 0x8f, 0xfe,  /* the packets, roles, clock and scans every phone's has */
		0xdb, 0xff,              /* AFH, LE beside classic */
		0x5b, 0x87,              /* the extended inquiry response, both at once, Simple Pairing, more pages */
	};

	memset(f, 0, 8u);
	if (page == 0u)
		memcpy(f, supported, 8u);
	else if (page == 1u)
		f[0] = (unsigned char)((classic.simple_pairing ? 1 : 0) | (classic.le_host ? 2 : 0) | (classic.secure ? 8 : 0));
	else if (page == 2u)
		f[1] = 0x01;  /* Secure Connections */
}

/* A command of the classic half's answered: 1, or 0 where it is none. */
static int classic_command(unsigned opcode, const unsigned char *a, unsigned length)
{
	unsigned char r[1 + 248] = { 0u };
	char          text[64];

	switch (opcode) {
	case 0x0401:  /* Inquiry: for its length, in 1.28 s */
		status(opcode, length < 5u ? 0x12 : 0x00);
		if (length >= 5u)
			classic.inquiry_ends_ms = now_ms() + a[3] * 1280;
		return 1;
	case 0x0402:  /* Inquiry Cancel */
		complete_status(opcode, classic.inquiry_ends_ms == 0 ? 0x0c : 0x00);
		classic.inquiry_ends_ms = 0;
		return 1;
	case 0x0405:  /* Create Connection */
	case 0x0419:  /* Remote Name Request */
		if (length < 6u || classic.page_ends_ms != 0) {
			status(opcode, length < 6u ? 0x12 : 0x0c);
			return 1;
		}
		memcpy(classic.paged, a, 6u);
		classic.for_its_name = opcode == 0x0419;
		classic.page_ends_ms = now_ms() + 5120;
		status(opcode, 0u);
		say("calling a classic device", written(classic.paged, text));
		return 1;
	case 0x0408:  /* Create Connection Cancel */
	case 0x041a:  /* Remote Name Request Cancel */
		r[0] = classic.page_ends_ms == 0 ? 0x02 : 0x00;
		if (length >= 6u)
			memcpy(r + 1, a, 6u);
		complete(opcode, r, 7u);
		if (classic.page_ends_ms != 0)
			classic.page_ends_ms = now_ms();
		return 1;
	case 0x0c12:  /* Delete Stored Link Key: none */
		complete(opcode, r, 3u);
		return 1;
	case 0x0c13:  /* Write Local Name */
		memset(classic.name, 0, sizeof classic.name);
		memcpy(classic.name, a, length < sizeof classic.name ? length : sizeof classic.name);
		complete_status(opcode, 0u);
		return 1;
	case 0x0c14:  /* Read Local Name */
		memcpy(r + 1, classic.name, 248u);
		complete(opcode, r, 249u);
		return 1;
	case 0x0c23:  /* Read Class Of Device */
		memcpy(r + 1, classic.class, 3u);
		complete(opcode, r, 4u);
		return 1;
	case 0x0c24:  /* Write Class Of Device */
		if (length >= 3u)
			memcpy(classic.class, a, 3u);
		complete_status(opcode, 0u);
		return 1;
	case 0x0c58:  /* Read Inquiry Response Transmit Power Level: 0 dBm */
		complete(opcode, r, 2u);
		return 1;
	case 0x0c25:  /* Read Voice Setting: CVSD, 16 bits, as by default */
		put16(r + 1, 0x0060u);
		complete(opcode, r, 3u);
		return 1;
	case 0x0c38:  /* Read Number Of Supported IAC */
		r[1] = 1u;
		complete(opcode, r, 2u);
		return 1;
	case 0x0c39:  /* Read Current IAC LAP: the general one */
		r[1] = 1u;
		r[2] = 0x33;
		r[3] = 0x8b;
		r[4] = 0x9e;
		complete(opcode, r, 5u);
		return 1;
	case 0x0c0d:  /* Read Stored Link Key: room for none */
		complete(opcode, r, 5u);
		return 1;
	case 0x080e:  /* Read Default Link Policy Settings */
		complete(opcode, r, 3u);
		return 1;
	case 0x0c1b:  /* Read Page Scan Activity: the defaults */
		put16(r + 1, 0x0800u);
		put16(r + 3, 0x0012u);
		complete(opcode, r, 5u);
		return 1;
	case 0x0c46:  /* Read Page Scan Type: the standard */
		complete(opcode, r, 2u);
		return 1;
	case 0x0c56:  /* Write Simple Pairing Mode */
		classic.simple_pairing = length >= 1u && a[0] != 0u;
		complete_status(opcode, 0u);
		return 1;
	case 0x0c6d:  /* Write LE Host Support */
		classic.le_host = length >= 1u && a[0] != 0u;
		complete_status(opcode, 0u);
		return 1;
	case 0x0c7a:  /* Write Secure Connections Host Support */
		classic.secure = length >= 1u && a[0] != 0u;
		complete_status(opcode, 0u);
		return 1;
	case 0x1004: { /* Read Local Extended Features */
		unsigned page = length >= 1u ? a[0] : 0u;

		r[1] = (unsigned char)page;
		r[2] = 2u;
		classic_features(page, r + 3);
		complete(opcode, r, 11u);
		return 1;
	}
	case 0x080f:  /* Write Default Link Policy Settings */
	case 0x0c05:  /* Set Event Filter */
	case 0x0c16:  /* Write Connection Accept Timeout */
	case 0x0c18:  /* Write Page Timeout */
	case 0x0c1a:  /* Write Scan Enable: who would hear it */
	case 0x0c1c:  /* Write Page Scan Activity */
	case 0x0c1e:  /* Write Inquiry Scan Activity */
	case 0x0c26:  /* Write Voice Setting */
	case 0x0c3a:  /* Write Current IAC LAP */
	case 0x0c43:  /* Write Inquiry Scan Type */
	case 0x0c45:  /* Write Inquiry Mode */
	case 0x0c47:  /* Write Page Scan Type */
	case 0x0c52:  /* Write Extended Inquiry Response */
	case 0x0c63:  /* Set Event Mask Page 2 */
		complete_status(opcode, 0u);
		return 1;
	default:
		return 0;
	}
}

/* What of the classic half's is over by now, and the milliseconds to the
 * next, -1 for none. */
static long long classic_tick(long long now)
{
	long long next = -1;

	if (classic.inquiry_ends_ms != 0 && now >= classic.inquiry_ends_ms) {
		unsigned char none = 0u;

		classic.inquiry_ends_ms = 0;
		event(0x01, &none, 1u);  /* Inquiry Complete */
	}
	if (classic.page_ends_ms != 0 && now >= classic.page_ends_ms) {
		unsigned char e[255] = { 0x04 };  /* Page Timeout */

		classic.page_ends_ms = 0;
		if (classic.for_its_name) {
			memcpy(e + 1, classic.paged, 6u);
			event(0x07, e, sizeof e);  /* Remote Name Request Complete */
		} else {
			memcpy(e + 3, classic.paged, 6u);
			e[9] = 0x01;
			event(0x03, e, 11u);  /* Connection Complete */
		}
	}
	if (classic.inquiry_ends_ms != 0)
		next = classic.inquiry_ends_ms - now;
	if (classic.page_ends_ms != 0 && (next < 0 || classic.page_ends_ms - now < next))
		next = classic.page_ends_ms - now;
	return next;
}

static void command(const unsigned char *p, size_t n)
{
	unsigned             opcode;
	unsigned             length;
	const unsigned char *a;
	unsigned char        r[80];
	char                 text[64];

	if (n < 3u)
		return;
	opcode = get16(p);
	length = p[2];
	a = p + 3;
	if (length > n - 3u)
		length = (unsigned)(n - 3u);
	memset(r, 0, sizeof r);
	switch (opcode) {
	case 0x0c03:  /* Reset */
		memset(&advert, 0, sizeof advert);
		advert.interval_ms = 1280u;
		memset(&scan, 0, sizeof scan);
		memset(&creating, 0, sizeof creating);
		for (unsigned i = 0u; i < MAX_LINKS; i++)
			links[i].used = 0;
		accept_count = 0u;
		held_count = 0u;
		memset(&classic, 0, sizeof classic);
		complete_status(opcode, 0u);
		break;
	case 0x0c01:  /* Set Event Mask */
	case 0x2001:  /* LE Set Event Mask */
		complete_status(opcode, 0u);
		break;
	case 0x1001:  /* Read Local Version Information: 5.0, for internal use */
		r[1] = 0x09;
		put16(r + 2, 0u);
		r[4] = 0x09;
		put16(r + 5, 0xffffu);
		put16(r + 7, 0u);
		complete(opcode, r, 9u);
		break;
	case 0x1002:  /* Read Local Supported Commands */
		supported_commands(r + 1);
		if (phone)
			classic_commands(r + 1);
		complete(opcode, r, 65u);
		break;
	case 0x1003:  /* Read Local Supported Features: LE, no BR/EDR */
		r[5] = 0x60;
		if (phone)
			classic_features(0u, r + 1);
		complete(opcode, r, 9u);
		break;
	case 0x1005:  /* Read Buffer Size */
		put16(r + 1, phone ? 1021u : LE_MTU);
		r[3] = phone ? 64u : 0u;
		put16(r + 4, LE_PACKETS);
		complete(opcode, r, 8u);
		break;
	case 0x1009:  /* Read BD_ADDR */
		memcpy(r + 1, public_address, 6u);
		complete(opcode, r, 7u);
		break;
	case 0x1405:  /* Read RSSI */
		if (length >= 2u) {
			ble_link *l = link_by_handle(get16(a));

			r[0] = l == NULL ? 0x02 : 0x00;
			put16(r + 1, get16(a));
			r[3] = (unsigned char)(signed char)(l == NULL ? 0 : signal_from(l->peer_nic));
			complete(opcode, r, 4u);
		}
		break;
	case 0x2002:  /* LE Read Buffer Size */
		put16(r + 1, LE_MTU);
		r[3] = LE_PACKETS;
		complete(opcode, r, 4u);
		break;
	case 0x2003:  /* LE Read Local Supported Features: encryption */
		r[1] = 0x01;
		complete(opcode, r, 9u);
		break;
	case 0x201c:  /* LE Read Supported States: every combination */
		memset(r + 1, 0xff, 5u);
		r[6] = 0x03;
		complete(opcode, r, 9u);
		break;
	case 0x2005:  /* LE Set Random Address */
		if (length >= 6u)
			memcpy(random_address, a, 6u);
		complete_status(opcode, 0u);
		break;
	case 0x2006:  /* LE Set Advertising Parameters */
		if (length < 15u || advert.enabled) {
			complete_status(opcode, length < 15u ? 0x12 : 0x0c);
			break;
		}
		advert.interval_ms = get16(a) * 625u / 1000u;
		if (advert.interval_ms < ADVERT_FLOOR_MS)
			advert.interval_ms = ADVERT_FLOOR_MS;
		advert.high_duty = a[4] == 1u;
		advert.type = a[4] == 4u ? 1u : a[4] > 4u ? 3u : a[4];
		advert.own_type = a[5];
		advert.direct_type = a[6];
		memcpy(advert.direct, a + 7, 6u);
		advert.filter = a[14];
		complete_status(opcode, 0u);
		break;
	case 0x2007:  /* LE Read Advertising Channel Tx Power: 0 dBm */
		complete(opcode, r, 2u);
		break;
	case 0x2008:  /* LE Set Advertising Data */
	case 0x2009:  /* LE Set Scan Response Data */
		if (length >= 1u) {
			unsigned       count = a[0] > 31u ? 31u : a[0];
			unsigned char *to = opcode == 0x2008 ? advert.data : advert.response;

			if (count > length - 1u)
				count = length - 1u;
			memcpy(to, a + 1, count);
			if (opcode == 0x2008)
				advert.data_length = count;
			else
				advert.response_length = count;
		}
		complete_status(opcode, 0u);
		break;
	case 0x200a:  /* LE Set Advertising Enable */
		advert.enabled = length >= 1u && a[0] != 0u;
		advert.next_ms = now_ms();
		advert.ends_ms = advert.high_duty ? advert.next_ms + 1280 : 0;
		complete_status(opcode, 0u);
		snprintf(text, sizeof text, "%s, every %u ms, PDU type %u", advert.enabled ? "on" : "off",
		         advert.interval_ms, advert.type);
		say("advertising", text);
		break;
	case 0x200b:  /* LE Set Scan Parameters */
		if (length >= 7u && !scan.enabled) {
			scan.active = a[0] == 1u;
			scan.own_type = a[5];
			scan.filter = a[6];
		}
		complete_status(opcode, length < 7u ? 0x12 : scan.enabled ? 0x0c : 0x00);
		break;
	case 0x200c:  /* LE Set Scan Enable */
		if (length >= 2u) {
			if (a[0] && !scan.enabled)
				scan.seen_count = 0u;
			scan.enabled = a[0] != 0u;
			scan.no_duplicates = a[1] != 0u;
		}
		complete_status(opcode, 0u);
		snprintf(text, sizeof text, "%s, %s", scan.enabled ? "on" : "off", scan.active ? "active" : "passive");
		say("scanning", text);
		break;
	case 0x200d:  /* LE Create Connection */
		if (length < 25u || creating.pending) {
			status(opcode, length < 25u ? 0x12 : 0x0c);
			break;
		}
		memset(&creating, 0, sizeof creating);
		creating.pending = 1;
		creating.filter = a[4];
		creating.peer_type = a[5];
		memcpy(creating.peer, a + 6, 6u);
		creating.own_type = a[12];
		creating.interval = get16(a + 13);
		creating.latency = get16(a + 17);
		creating.timeout = get16(a + 19);
		status(opcode, 0u);
		say("connecting", creating.filter ? "to the accept list" : written(creating.peer, text));
		break;
	case 0x200e:  /* LE Create Connection Cancel */
		if (!creating.pending) {
			complete_status(opcode, 0x0c);
			break;
		}
		creating.pending = 0;
		complete_status(opcode, 0u);
		connection_complete(0x02, NULL, creating.peer_type, creating.peer, 1, 0u, 0u, 0u);
		say("connecting", "cancelled");
		break;
	case 0x200f:  /* LE Read Accept List Size */
		r[1] = MAX_ACCEPT;
		complete(opcode, r, 2u);
		break;
	case 0x2010:  /* LE Clear Accept List */
		accept_count = 0u;
		complete_status(opcode, 0u);
		break;
	case 0x2011:  /* LE Add Device To Accept List */
		if (length >= 7u && !in_accept_list(a[0], a + 1)) {
			if (accept_count == MAX_ACCEPT) {
				complete_status(opcode, 0x07);
				break;
			}
			accept_list[accept_count].type = a[0];
			memcpy(accept_list[accept_count].address, a + 1, 6u);
			accept_count++;
		}
		complete_status(opcode, 0u);
		break;
	case 0x2012:  /* LE Remove Device From Accept List */
		for (unsigned i = 0u; length >= 7u && i < accept_count; i++)
			if ((accept_list[i].type & 1u) == (a[0] & 1u) && memcmp(accept_list[i].address, a + 1, 6u) == 0)
				accept_list[i] = accept_list[--accept_count];
		complete_status(opcode, 0u);
		break;
	case 0x2013: { /* LE Connection Update */
		ble_link *l = length >= 14u ? link_by_handle(get16(a)) : NULL;

		status(opcode, l == NULL ? 0x02 : 0x00);
		if (l != NULL) {
			l->interval = get16(a + 4);
			l->latency = get16(a + 6);
			l->timeout = get16(a + 8);
			if (l->securing_ms != 0)
				l->update_held = 1;
			else
				update_link(l);
		}
		break;
	}
	case 0x2016: { /* LE Read Remote Features */
		ble_link *l = length >= 2u ? link_by_handle(get16(a)) : NULL;

		status(opcode, l == NULL ? 0x02 : 0x00);
		if (l != NULL) {
			unsigned char e[12] = { 0x04, 0x00 };

			put16(e + 2, l->handle);
			e[4] = 0x01;
			meta(e, sizeof e);
		}
		break;
	}
	case 0x2018:  /* LE Rand */
		for (unsigned i = 1u; i <= 8u; i++)
			r[i] = (unsigned char)rand();
		complete(opcode, r, 9u);
		break;
	case 0x2019: { /* LE Start Encryption */
		ble_link *l = length >= 28u ? link_by_handle(get16(a)) : NULL;

		status(opcode, l == NULL ? 0x02 : !l->central ? 0x0c : 0x00);
		if (l != NULL && l->central) {
			l->securing_ms = now_ms();
			link_send(l->peer_nic, LINK_ENCRYPT, a + 2, 26u);
		}
		break;
	}
	case 0x201a:  /* LE Long Term Key Request Reply */
	case 0x201b: { /* LE Long Term Key Request Negative Reply */
		ble_link         *l = length >= 2u ? link_by_handle(get16(a)) : NULL;
		unsigned char answer = 0u;

		r[0] = l == NULL || !l->asked ? 0x02 : 0x00;
		put16(r + 1, get16(a));
		complete(opcode, r, 3u);
		if (l == NULL || !l->asked)
			break;
		l->asked = 0;
		if (opcode == 0x201b) {
			answer = 0x06;  /* PIN or Key Missing */
			link_send(l->peer_nic, LINK_ENCRYPTED, &answer, 1u);
			say("encryption refused", "the host has no key");
			secured(l);
		} else if (length < 18u || memcmp(a + 2, l->ltk, 16u) != 0) {
			answer = 0x3d;  /* MIC failure: the keys differ */
			link_send(l->peer_nic, LINK_ENCRYPTED, &answer, 1u);
			say("encryption failed", "the two keys differ");
			disconnected(l, 0x3d);
		} else {
			link_send(l->peer_nic, LINK_ENCRYPTED, &answer, 1u);
			encryption_change(l, 0u, 1u);
			secured(l);
		}
		break;
	}
	case 0x0406: { /* Disconnect */
		ble_link *l = length >= 3u ? link_by_handle(get16(a)) : NULL;

		status(opcode, l == NULL ? 0x02 : 0x00);
		if (l != NULL) {
			unsigned char reason = a[2];

			link_send(l->peer_nic, LINK_TERMINATE, &reason, 1u);
			disconnected(l, 0x16);
		}
		break;
	}
	case 0x041d: { /* Read Remote Version Information */
		ble_link *l = length >= 2u ? link_by_handle(get16(a)) : NULL;

		status(opcode, l == NULL ? 0x02 : 0x00);
		if (l != NULL) {
			unsigned char e[8] = { 0u };

			put16(e + 1, l->handle);
			e[3] = 0x09;
			put16(e + 4, 0xffffu);
			event(0x0c, e, sizeof e);
		}
		break;
	}
	default:
		if (phone && classic_command(opcode, a, length))
			break;
		snprintf(text, sizeof text, "opcode 0x%04x, %u bytes", opcode, length);
		say("a command not known, answered so", text);
		complete_status(opcode, 0x01);
		break;
	}
}

/* ACL data from the host: onto the air toward its link's peer, and the
 * buffer given back at once, or once the link's encryption is settled. */
static void data(const unsigned char *p, size_t n)
{
	unsigned      handle;
	unsigned      length;
	ble_link         *l;

	if (n < 4u)
		return;
	handle = get16(p) & 0x0fffu;
	length = get16(p + 2);
	if (length > n - 4u || length > LE_MTU)
		length = 0u;
	if ((l = link_by_handle(handle)) != NULL && length != 0u) {
		unsigned char body[3 + LE_MTU];

		body[0] = (unsigned char)((get16(p) >> 12) & 0x3u);
		put16(body + 1, length);
		memcpy(body + 3, p + 4, length);
		if (l->securing_ms != 0 && held_count < LE_PACKETS) {
			held[held_count].handle = handle;
			held[held_count].length = 3u + length;
			memcpy(held[held_count].body, body, 3u + length);
			held_count++;
			return;
		}
		link_send(l->peer_nic, LINK_DATA, body, 3u + length);
	}
	packet_done(handle);
}

void hull_ble_from_host(void)
{
	unsigned char packet[4 + 1024];
	ssize_t       got;

	while ((got = read(host_fd, packet, sizeof packet)) > 0) {
		if (packet[0] == 0x01)
			command(packet + 1, (size_t)got - 1u);
		else if (packet[0] == 0x02)
			data(packet + 1, (size_t)got - 1u);
	}
}

int hull_ble_tick(void)
{
	long long now;
	long long next = -1;

	if (host_fd < 0)
		return -1;
	now = now_ms();
	if (advert.enabled && advert.ends_ms != 0 && now >= advert.ends_ms) {
		/* High duty directed advertising unanswered gives up. */
		advert.enabled = 0;
		connection_complete(0x3c, NULL, advert.direct_type, advert.direct, 0, 0u, 0u, 0u);
		say("advertising", "directed, unanswered in 1.28 s, ended");
	}
	if (advert.enabled) {
		if (now >= advert.next_ms) {
			send_advert();
			advert.next_ms = now + advert.interval_ms;
		}
		next = advert.next_ms - now;
	}
	for (unsigned i = 0u; i < MAX_LINKS; i++) {
		ble_link *l = &links[i];

		if (!l->used)
			continue;
		if (now - l->heard_ms > supervision_ms(l)) {
			disconnected(l, 0x08);
			continue;
		}
		if (l->securing_ms != 0 && now - l->securing_ms > PROCEDURE_MS) {
			unsigned char reason = 0x22;

			/* LL Response Timeout: the peer's host never said. */
			link_send(l->peer_nic, LINK_TERMINATE, &reason, 1u);
			disconnected(l, 0x22);
			continue;
		}
		if (now >= l->keepalive_ms) {
			link_send(l->peer_nic, LINK_KEEPALIVE, NULL, 0u);
			l->keepalive_ms = now + KEEPALIVE_MS;
		}
		if (next < 0 || l->keepalive_ms - now < next)
			next = l->keepalive_ms - now;
	}
	if (phone) {
		long long after = classic_tick(now);

		if (after >= 0 && (next < 0 || after < next))
			next = after;
	}
	return next < 0 ? -1 : (int)(next < 1 ? 1 : next);
}

int hull_ble_host_fd(void)
{
	return host_fd;
}

int hull_ble_nic_fd(void)
{
	return nic_fd;
}

/* --- opening it ---------------------------------------------------------- */

static int shut(void)
{
	if (host_fd >= 0)
		close(host_fd);
	if (nic_fd >= 0)
		close(nic_fd);
	host_fd = nic_fd = -1;
	return -1;
}

void hull_ble_open_at(int host, int nic, const unsigned char mac[6])
{
	unsigned char shown[6];

	memcpy(nic_address, mac, 6u);
	hull_ble_address(nic_address, shown);
	for (int i = 0; i < 6; i++)
		public_address[i] = shown[5 - i];
	host_fd = host;
	nic_fd = nic;
	phone = 1;
	(void)fcntl(host_fd, F_SETFL, fcntl(host_fd, F_GETFL) | O_NONBLOCK);
	srand((unsigned)now_ms() ^ (unsigned)nic_address[5] << 8);
}

int hull_ble_open(const char *nic, char *why, size_t cap)
{
	struct sockaddr_ll link_address = { .sll_family = AF_PACKET };
	struct ifreq       request;
	DIR               *list;
	struct dirent     *entry;
	unsigned           bytes[6];
	unsigned char      shown[6];
	char               name[IF_NAMESIZE] = "";
	int                control;
	int                index;
	unsigned char      vendor[2] = { 0xff, 0x00 };
	unsigned char      answer[4];
	struct pollfd      wait;

	if (sscanf(nic, "%2x:%2x:%2x:%2x:%2x:%2x", &bytes[0], &bytes[1], &bytes[2], &bytes[3], &bytes[4],
	           &bytes[5]) != 6) {
		snprintf(why, cap, "%s is not a NIC's address", nic);
		return -1;
	}
	for (int i = 0; i < 6; i++)
		nic_address[i] = (unsigned char)bytes[i];
	hull_ble_address(nic_address, shown);
	for (int i = 0; i < 6; i++)
		public_address[i] = shown[5 - i];
	if ((list = opendir("/sys/class/net")) != NULL) {
		while (name[0] == '\0' && (entry = readdir(list)) != NULL) {
			char  path[300];
			char  text[32] = "";
			FILE *file;

			snprintf(path, sizeof path, "/sys/class/net/%s/address", entry->d_name);
			if ((file = fopen(path, "re")) != NULL) {
				if (fgets(text, sizeof text, file) != NULL && strncasecmp(text, nic, 17u) == 0)
					snprintf(name, sizeof name, "%.15s", entry->d_name);
				fclose(file);
			}
		}
		closedir(list);
	}
	if (name[0] == '\0' || (index = (int)if_nametoindex(name)) == 0) {
		snprintf(why, cap, "no NIC has the air's address %s", nic);
		return -1;
	}
	control = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	memset(&request, 0, sizeof request);
	snprintf(request.ifr_name, sizeof request.ifr_name, "%s", name);
	if (control < 0 || ioctl(control, SIOCGIFFLAGS, &request) != 0 ||
	    (request.ifr_flags |= IFF_UP, ioctl(control, SIOCSIFFLAGS, &request)) != 0) {
		snprintf(why, cap, "the air's NIC %s cannot be brought up: %s", name, strerror(errno));
		if (control >= 0)
			close(control);
		return -1;
	}
	close(control);
	nic_fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(HULL_AIR_ETHERTYPE));
	link_address.sll_protocol = htons(HULL_AIR_ETHERTYPE);
	link_address.sll_ifindex  = index;
	if (nic_fd < 0 || bind(nic_fd, (struct sockaddr *)&link_address, sizeof link_address) != 0) {
		snprintf(why, cap, "a packet socket on %s: %s", name, strerror(errno));
		return shut();
	}
	/* vhci's node, made where /dev has none of its own. */
	if (access("/dev/vhci", F_OK) != 0 && mknod("/dev/vhci", S_IFCHR | 0600, makedev(10, 137)) != 0)
		say("/dev/vhci could not be made", strerror(errno));
	if ((host_fd = open("/dev/vhci", O_RDWR | O_CLOEXEC)) < 0) {
		snprintf(why, cap, "/dev/vhci: %s: is hci_vhci loaded?", strerror(errno));
		return shut();
	}
	/* The vendor packet, a primary controller; the kernel answers with
	 * the device's index. */
	wait = (struct pollfd){ host_fd, POLLIN, 0 };
	if (write(host_fd, vendor, sizeof vendor) != (ssize_t)sizeof vendor || poll(&wait, 1, 5000) != 1 ||
	    read(host_fd, answer, sizeof answer) != (ssize_t)sizeof answer || answer[0] != 0xff) {
		snprintf(why, cap, "vhci made no controller: %s", strerror(errno));
		return shut();
	}
	(void)fcntl(host_fd, F_SETFL, fcntl(host_fd, F_GETFL) | O_NONBLOCK);
	srand((unsigned)now_ms() ^ (unsigned)nic_address[5] << 8);
	{
		char text[64];
		char a[18];

		snprintf(text, sizeof text, "hci%u, %s, on %s", get16(answer + 2), written(public_address, a), name);
		say("a controller", text);
	}
	return 0;
}
