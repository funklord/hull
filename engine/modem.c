/*
 * modem.c -- a cellular modem a vm's guest sees, `hull modem-device SOCKET`
 * (project.md section 4.13, A modem): a USB device of hull's own, served
 * to qemu's usb-redir by the usbredir protocol, written here from its
 * specification (usbredir's docs/usb-redirection-protocol.md, 0.7; all
 * integers little-endian, every struct packed). The device is CDC MBIM,
 * as a modem module is: a communications interface with an interrupt
 * endpoint, MBIM's control messages in CDC's encapsulated command and
 * response, and a data interface whose bulk endpoints carry NCM transfer
 * blocks. Linux's cdc_mbim binds to it, giving /dev/cdc-wdmN and wwanN.
 *
 * Or, `hull modem-device SOCKET at`, (modem at), as a module of the
 * Quectel EG916Q-GL's class is: CDC ACM, a tty Linux's cdc_acm gives as
 * /dev/ttyACMN, on which AT commands are answered as 3GPP TS 27.007 has
 * them, beside CDC ECM, whose bulk endpoints carry Ethernet frames and
 * which cdc_ether gives as usbN, the bearer's data on it once a context is
 * activated, its address by DHCP from the module, which is passt's here.
 *
 * One connection, qemu's, which connects again after a drop: the program
 * listens, takes one, serves it to its end, and takes the next. It ends
 * on SIGTERM, or when the socket's directory goes.
 *
 * One thread reads both ends, qemu's and passt's, so it never waits for
 * either to take what it writes: each has a queue, written as its socket
 * takes it. The network's drops a whole frame where it has no room, as a
 * network does. qemu's may lose nothing, so where it is nearly full the
 * guest's next packets wait unread, and qemu with them.
 */

#define _GNU_SOURCE

#include "modem.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* --- usbredir's numbers --------------------------------------------------- */

enum {
	REDIR_HELLO = 0,
	REDIR_DEVICE_CONNECT = 1,
	REDIR_RESET = 3,
	REDIR_INTERFACE_INFO = 4,
	REDIR_EP_INFO = 5,
	REDIR_SET_CONFIGURATION = 6,
	REDIR_GET_CONFIGURATION = 7,
	REDIR_CONFIGURATION_STATUS = 8,
	REDIR_SET_ALT_SETTING = 9,
	REDIR_GET_ALT_SETTING = 10,
	REDIR_ALT_SETTING_STATUS = 11,
	REDIR_START_INTERRUPT_RECEIVING = 15,
	REDIR_STOP_INTERRUPT_RECEIVING = 16,
	REDIR_INTERRUPT_RECEIVING_STATUS = 17,
	REDIR_CANCEL_DATA_PACKET = 21,
	REDIR_CONTROL_PACKET = 100,
	REDIR_BULK_PACKET = 101,
	REDIR_INTERRUPT_PACKET = 103,
};
enum { STATUS_SUCCESS = 0, STATUS_CANCELLED = 1, STATUS_INVAL = 2, STATUS_STALL = 4 };
enum { CAP_CONNECT_DEVICE_VERSION = 1, CAP_EP_INFO_MAX_PACKET_SIZE = 4, CAP_64BITS_IDS = 5,
       CAP_32BITS_BULK_LENGTH = 6 };
enum { EP_CONTROL = 0, EP_BULK = 2, EP_INTERRUPT = 3, EP_INVALID = 255 };

/* The device's endpoints. */
#define EP_NOTIFY   0x81u   /* interrupt in: MBIM's RESPONSE_AVAILABLE */
#define EP_DATA_IN  0x82u   /* bulk in: NTBs to the guest */
#define EP_DATA_OUT 0x02u   /* bulk out: NTBs from it */

/* (modem at)'s: the ECM's notifications and data on the MBIM's numbers,
 * the tty's beside them. */
#define EP_TTY_NOTIFY 0x83u   /* interrupt in: ACM's serial state, never sent */
#define EP_TTY_IN     0x84u   /* bulk in: what the modem says on the tty */
#define EP_TTY_OUT    0x04u   /* bulk out: what the guest types */

/* Which modem: MBIM, or AT with ECM. */
static int at_kind;

/* pid.codes' vendor, and its product for testing (pid.codes/1209/0001). */
#define VENDOR  0x1209u
#define PRODUCT 0x0001u

/* --- the wire -------------------------------------------------------------- */

#define FRAME_MOST  1514u     /* an Ethernet frame, as ECM's descriptor says */
#define QUEUE_ROOM  (256u * 1024u)

/* Bytes waiting for a socket to take them. */
typedef struct {
	unsigned char bytes[QUEUE_ROOM];
	size_t        have;
} queue;

/* The room a guest's packet needs, for its answers, before it is taken:
 * a control answer of 4 KiB and a word that another waits; and that a
 * transfer's data needs, the tty's 8 KiB at most, which leaves the first. */
#define PACKET_ROOM (8u * 1024u)
#define DATA_ROOM   (PACKET_ROOM + 12u * 1024u)

typedef struct {
	int           fd;
	queue         out;          /* what waits for qemu to read it */
	int           broken;       /* qemu went, or an answer had no room: it ends */
	int           ids64;        /* both sides said 64-bit ids */
	uint32_t      caps;         /* what both sides said, ours and the guest's */
	int           connected;    /* the device told of, after the guest's hello */
	unsigned char in[70000];
	size_t        have;
	uint8_t       configuration;
	uint8_t       data_alt;     /* the data interface's alt setting */
	int           notifying;    /* interrupt receiving started on EP_NOTIFY */
	uint64_t      notify_id;
	unsigned char responses[8][4096];  /* MBIM's answers waiting for GET_ENCAPSULATED_RESPONSE */
	size_t        response_length[8];
	unsigned      first;              /* the oldest of them */
	unsigned      waiting;            /* how many */
	int           opened;             /* MBIM's OPEN taken */
	int           radio_on;
	int           attached;
	int           active;             /* the one session's context activated */
	int           changed;            /* a set changed the state its CID reports: indicated */
	/* The data: the guest's bulk-in transfers waiting for a datagram,
	 * and datagrams from the network waiting for a transfer. Every one
	 * kept: qemu completes an endpoint's packets in the order they came
	 * and aborts on another, so one dropped here stops the guest's
	 * endpoint for good -- and usbnet keeps some 60 waiting, cdc_acm 16. */
	uint64_t      in_ids[128];
	uint32_t      in_wanted[128];
	unsigned      in_count;
	unsigned char held[16][1600];
	size_t        held_length[16];
	unsigned      held_count;
	uint16_t      ntb_sequence;
	/* (modem at): the tty's in transfers waiting for what the modem says,
	 * and that; the line being typed; what the AT commands have set. */
	uint64_t      tty_ids[128];
	uint32_t      tty_wanted[128];
	unsigned      tty_count;
	unsigned char tty_out[8192];
	size_t        tty_have;
	char          line[512];
	size_t        line_length;
	int           echo;               /* ATE1, the default */
	int           cmee;               /* AT+CMEE: 0 ERROR, 1 numbers, 2 words */
	int           creg_n;             /* AT+CGREG=n, AT+CEREG=n, AT+CREG=n */
	char          apn[100];           /* AT+CGDCONT=1,"IP",APN */
	int           defined;            /* context 1 defined */
	char          cause[80];          /* AT+CEER's: the last failure's */
	int           link_told;          /* the ECM link last notified: -1 never */
	int           cgerep;             /* AT+CGEREP=1: +CGEV reported */
	/* A bearer on APN "drop": the network takes it down 3 s after it came
	 * up, CLOCK_MONOTONIC seconds, 0 for none (network_drop). */
	double        drop_at;
} session;

/* CLOCK_MONOTONIC, in seconds. */
static double now_seconds(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* The bearer's network: a passt of the modem's, given the bearer's
 * addresses, speaking qemu's stream (a 4-byte length, big-endian, and an
 * Ethernet frame). The bearer's datagrams are IP alone, so the modem is
 * the Ethernet end: its own MAC, and ARP answered for the guest. */
static int           passt_fd = -1;
static pid_t         passt_pid;
static unsigned char passt_in[70000];
static size_t        passt_have;
static queue         to_network;   /* frames waiting for passt to read them */
static unsigned char gateway_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const unsigned char bearer_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x40, 0x02 };

static void put16(unsigned char *at, unsigned value)
{
	at[0] = (unsigned char)value;
	at[1] = (unsigned char)(value >> 8);
}

static void put32(unsigned char *at, uint32_t value)
{
	put16(at, value & 0xffffu);
	put16(at + 2, value >> 16);
}

static unsigned get16(const unsigned char *at)
{
	return (unsigned)at[0] | (unsigned)at[1] << 8;
}

static uint32_t get32(const unsigned char *at)
{
	return get16(at) | (uint32_t)get16(at + 2) << 16;
}

static void say(const char *what, const char *detail)
{
	fprintf(stderr, "hull modem: %s%s%s\n", what, detail != NULL ? ": " : "", detail != NULL ? detail : "");
}

static size_t room(const queue *q)
{
	return sizeof q->bytes - q->have;
}

/* `length` bytes behind what waits; the caller has seen to the room. */
static void enqueue(queue *q, const unsigned char *bytes, size_t length)
{
	if (length != 0u)
		memcpy(q->bytes + q->have, bytes, length);
	q->have += length;
}

/* As much of `q` as `fd` takes now: 0, or -1 where its other end is gone. */
static int drain(int fd, queue *q)
{
	size_t sent = 0u;

	while (sent < q->have) {
		ssize_t n = send(fd, q->bytes + sent, q->have - sent, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
			return -1;
		if (n <= 0)
			break;
		sent += (size_t)n;
	}
	memmove(q->bytes, q->bytes + sent, q->have - sent);
	q->have -= sent;
	return 0;
}

/* A packet: its header, the type's own header and data after it. Queued
 * for qemu; -1 where there is no room, which ends the session, qemu
 * having no way to go on without an answer it waits for. */
static int send_packet(session *l, uint32_t type, uint64_t id, const unsigned char *head, size_t head_length,
                       const unsigned char *data, size_t data_length)
{
	unsigned char header[16];
	size_t        size = l->ids64 && type != REDIR_HELLO ? 16u : 12u;

	if (l->broken)
		return -1;
	if (size + head_length + data_length > room(&l->out)) {
		say("no room for an answer to qemu, 256 KiB waiting for it to read: the device is unplugged", NULL);
		l->broken = 1;
		return -1;
	}
	put32(header, type);
	put32(header + 4, (uint32_t)(head_length + data_length));
	put32(header + 8, (uint32_t)id);
	if (size == 16u)
		put32(header + 12, (uint32_t)(id >> 32));
	enqueue(&l->out, header, size);
	enqueue(&l->out, head, head_length);
	enqueue(&l->out, data, data_length);
	return 0;
}

/* --- the descriptors --------------------------------------------------------- */

static const unsigned char device_descriptor[18] = {
	18, 1, 0x00, 0x02,          /* USB 2.0 */
	0, 0, 0, 64,                /* its class by interface, ep0 of 64 */
	VENDOR & 0xff, VENDOR >> 8, PRODUCT & 0xff, PRODUCT >> 8,
	0x00, 0x01,                 /* bcdDevice 1.00 */
	1, 2, 3, 1,
};

static const unsigned char configuration_descriptor[] = {
	9, 2, 79, 0, 2, 1, 0, 0x80, 250,
	/* The communications interface, MBIM's (subclass 0x0e) */
	9, 4, 0, 0, 1, 0x02, 0x0e, 0x00, 0,
	5, 0x24, 0x00, 0x10, 0x01,          /* CDC header, 1.10 */
	5, 0x24, 0x06, 0, 1,                /* union: 0 controls 1 */
	12, 0x24, 0x1b, 0x00, 0x01,         /* MBIM 1.00 */
	0x00, 0x10,                         /* wMaxControlMessage 4096 */
	16, 128,                            /* filters and their size */
	0xdc, 0x05,                         /* wMaxSegmentSize 1500 */
	0x00,                               /* bmNetworkCapabilities */
	7, 5, EP_NOTIFY, 0x03, 64, 0, 9,
	/* The data interface: alt 0 no endpoints, alt 1 the two */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x02, 0,
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x02, 0,
	7, 5, EP_DATA_IN, 0x02, 0x00, 0x02, 0,
	7, 5, EP_DATA_OUT, 0x02, 0x00, 0x02, 0,
};

/* (modem at)'s: ACM's two interfaces, then ECM's two, by their unions;
 * no association descriptors, Linux binding each communications
 * interface and the data interface its union names. */
static const unsigned char at_configuration[] = {
	9, 2, 138, 0, 4, 1, 0, 0x80, 250,
	/* ACM's communications interface, AT commands (protocol 1) */
	9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,
	5, 0x24, 0x00, 0x10, 0x01,          /* CDC header, 1.10 */
	5, 0x24, 0x01, 0x00, 1,             /* call management: on interface 1 */
	4, 0x24, 0x02, 0x02,                /* ACM: line coding and serial state */
	5, 0x24, 0x06, 0, 1,                /* union: 0 controls 1 */
	7, 5, EP_TTY_NOTIFY, 0x03, 16, 0, 9,
	/* ACM's data interface */
	9, 4, 1, 0, 2, 0x0a, 0x00, 0x00, 0,
	7, 5, EP_TTY_IN, 0x02, 0x00, 0x02, 0,
	7, 5, EP_TTY_OUT, 0x02, 0x00, 0x02, 0,
	/* ECM's communications interface (subclass 6) */
	9, 4, 2, 0, 1, 0x02, 0x06, 0x00, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 2, 3,                /* union: 2 controls 3 */
	13, 0x24, 0x0f, 4,                  /* Ethernet: the MAC string 4 */
	0, 0, 0, 0,                         /* no statistics */
	0xea, 0x05,                         /* wMaxSegmentSize 1514 */
	0, 0, 0,                            /* no multicast or power filters */
	7, 5, EP_NOTIFY, 0x03, 16, 0, 9,
	/* ECM's data interface: alt 0 no endpoints, alt 1 the two */
	9, 4, 3, 0, 0, 0x0a, 0x00, 0x00, 0,
	9, 4, 3, 1, 2, 0x0a, 0x00, 0x00, 0,
	7, 5, EP_DATA_IN, 0x02, 0x00, 0x02, 0,
	7, 5, EP_DATA_OUT, 0x02, 0x00, 0x02, 0,
};

_Static_assert(sizeof at_configuration == 138u, "wTotalLength is the configuration's length");
_Static_assert(sizeof configuration_descriptor == 79u, "wTotalLength is the configuration's length");

/* A string descriptor of `text` into `out`: its length. */
static size_t string_descriptor(unsigned index, unsigned char *out, size_t cap)
{
	/* The fourth, ECM's, the guest's usb0's own address, locally
	 * administered: 02:00:00:00:40:01. */
	static const char *const strings[] = { NULL, "hull", "hull MBIM modem", "000000000001", "020000004001" };
	const char             *text;
	size_t                  n;

	if (index == 0u) {
		const unsigned char languages[4] = { 4, 3, 0x09, 0x04 };

		memcpy(out, languages, 4u);
		return 4u;
	}
	if (index >= sizeof strings / sizeof strings[0])
		return 0u;
	text = at_kind && index == 2u ? "hull AT modem" : strings[index];
	n = strlen(text);
	if (2u + 2u * n > cap || 2u + 2u * n > 255u)
		return 0u;
	out[0] = (unsigned char)(2u + 2u * n);
	out[1] = 3;
	for (size_t i = 0u; i < n; i++)
		put16(out + 2 + 2 * i, (unsigned char)text[i]);
	return 2u + 2u * n;
}

/* NCM's GET_NTB_PARAMETERS: 16-bit NTBs, 16 KiB each way, aligned by 4. */
static size_t ntb_parameters(unsigned char *out)
{
	memset(out, 0, 28u);
	put16(out, 28u);
	put16(out + 2, 1u);
	put32(out + 4, 16384u);
	put16(out + 8, 4u);
	put16(out + 12, 4u);
	put32(out + 16, 16384u);
	put16(out + 20, 4u);
	put16(out + 24, 4u);
	return 28u;
}

/* --- the device's side of a session ------------------------------------------ */

/* --- MBIM 1.0's control ------------------------------------------------------ */

enum {
	MBIM_OPEN = 1, MBIM_CLOSE = 2, MBIM_COMMAND = 3,
	MBIM_OPEN_DONE = 0x80000001u, MBIM_CLOSE_DONE = 0x80000002u, MBIM_COMMAND_DONE = 0x80000003u,
	MBIM_FUNCTION_ERROR = 0x80000004u,
};
enum {
	CID_DEVICE_CAPS = 1, CID_SUBSCRIBER_READY_STATUS = 2, CID_RADIO_STATE = 3, CID_PIN = 4,
	CID_HOME_PROVIDER = 6, CID_REGISTER_STATE = 9, CID_PACKET_SERVICE = 10, CID_SIGNAL_STATE = 11,
	CID_CONNECT = 12, CID_IP_CONFIGURATION = 15, CID_DEVICE_SERVICES = 16,
	CID_DEVICE_SERVICE_SUBSCRIBE_LIST = 19,
};
enum { MBIM_STATUS_SUCCESS = 0, MBIM_STATUS_FAILURE = 2, MBIM_STATUS_NOT_OPENED = 5,
       MBIM_STATUS_NO_DEVICE_SUPPORT = 9 };

/* MBIM_UUID_BASIC_CONNECT, a289cc33-bcbb-8b4f-b6b0-133ec2aae6df, as sent. */
static const unsigned char basic_connect[16] = { 0xa2, 0x89, 0xcc, 0x33, 0xbc, 0xbb, 0x8b, 0x4f,
                                                 0xb6, 0xb0, 0x13, 0x3e, 0xc2, 0xaa, 0xe6, 0xdf };
/* MBIM_CONTEXT_TYPE_INTERNET, 7e5e2a7e-4e6f-7272-736b-656e7e5e2a7e. */
static const unsigned char context_internet[16] = { 0x7e, 0x5e, 0x2a, 0x7e, 0x4e, 0x6f, 0x72, 0x72,
                                                    0x73, 0x6b, 0x65, 0x6e, 0x7e, 0x5e, 0x2a, 0x7e };

/* The SIM and network the modem has: a test PLMN's, 001-01. */
#define IMSI      "001010123456789"
#define ICCID     "89010100000000000001"
#define IMEI      "359999000000001"
#define PROVIDER  "00101"
#define OPERATOR  "hull"
/* The bearer's addresses, as an operator's would be handed out. */
static const unsigned char bearer_address[4] = { 10, 64, 64, 2 };
static const unsigned char bearer_gateway[4] = { 10, 64, 64, 1 };
static const unsigned char bearer_dns[4]     = { 10, 64, 64, 1 };

/* An information buffer being written: fixed fields, then the data its
 * offset-length pairs point at, each padded to 4. */
typedef struct {
	unsigned char bytes[2048];
	size_t        fixed;    /* the fixed part's length, data after it */
	size_t        length;
} info;

static void info_begin(info *b, size_t fixed)
{
	memset(b->bytes, 0, sizeof b->bytes);
	b->fixed = b->length = fixed;
}

/* `text` as UTF-16LE in the data part, its offset and length at `pair`. */
static void info_string(info *b, size_t pair, const char *text)
{
	size_t n = strlen(text) * 2u;

	if (n == 0u || b->length + n + 3u > sizeof b->bytes)
		return;
	put32(b->bytes + pair, (uint32_t)b->length);
	put32(b->bytes + pair + 4, (uint32_t)n);
	for (size_t i = 0u; text[i] != '\0'; i++)
		put16(b->bytes + b->length + 2u * i, (unsigned char)text[i]);
	b->length += (n + 3u) & ~(size_t)3u;
}

/* Raw bytes in the data part, their offset at `at`. */
static void info_bytes(info *b, size_t at, const unsigned char *bytes, size_t n)
{
	if (b->length + n + 3u > sizeof b->bytes)
		return;
	put32(b->bytes + at, (uint32_t)b->length);
	memcpy(b->bytes + b->length, bytes, n);
	b->length += (n + 3u) & ~(size_t)3u;
}

/* A string an offset-length pair names in a command's buffer, as ASCII. */
static void info_text(const unsigned char *buffer, size_t length, size_t pair, char *out, size_t cap)
{
	uint32_t at = pair + 8u <= length ? get32(buffer + pair) : 0u;
	uint32_t n = pair + 8u <= length ? get32(buffer + pair + 4) : 0u;
	size_t   k = 0u;

	if (at > length || n > length - at)
		n = 0u;
	for (uint32_t i = 0u; i + 1u < n && k + 1u < cap; i += 2u)
		out[k++] = (char)buffer[at + i];
	out[k] = '\0';
}

/* An answer queued for GET_ENCAPSULATED_RESPONSE, told of by the interrupt. */
static void respond(session *l, const unsigned char *message, size_t length)
{
	unsigned slot;

	if (l->waiting == 8u || length > sizeof l->responses[0]) {
		say("an answer dropped", l->waiting == 8u ? "eight wait already" : "too long");
		return;
	}
	slot = (l->first + l->waiting) % 8u;
	memcpy(l->responses[slot], message, length);
	l->response_length[slot] = length;
	l->waiting++;
}

/* A state told unasked, as a module tells one: MBIM_INDICATE_STATUS_MSG,
 * transaction 0, with the CID's buffer. */
static void indicate(session *l, uint32_t cid, const unsigned char *body, size_t length)
{
	unsigned char m[4096];

	put32(m, 0x80000007u);
	put32(m + 4, (uint32_t)(44u + length));
	put32(m + 8, 0u);
	put32(m + 12, 1u);                  /* one fragment */
	put32(m + 16, 0u);
	memcpy(m + 20, basic_connect, 16u);
	put32(m + 36, cid);
	put32(m + 40, (uint32_t)length);
	memcpy(m + 44, body, length);
	respond(l, m, 44u + length);
}

/* PACKET_SERVICE's buffer: attached or not. */
static void packet_service(const session *l, info *b)
{
	info_begin(b, 28u);
	put32(b->bytes + 4, l->attached ? 2u : 4u);  /* attached, or detached */
	put32(b->bytes + 8, l->attached ? 0x20u : 0u);
	put32(b->bytes + 12, 50000000u);             /* 50 Mbit/s up */
	put32(b->bytes + 20, 150000000u);            /* 150 down */
}

/* The bearer down though no CONNECT asked for it: CONNECT indicated,
 * deactivated, by 3GPP's `cause`, 0 where the host's own act did it. */
static void lose_bearer(session *l, uint32_t cause)
{
	info b;

	if (!l->active)
		return;
	l->active = 0;
	l->drop_at = 0.0;
	l->held_count = 0u;
	info_begin(&b, 36u);
	put32(b.bytes + 4, 3u);             /* deactivated */
	put32(b.bytes + 12, 1u);            /* IPv4 */
	memcpy(b.bytes + 16, context_internet, 16u);
	put32(b.bytes + 32, cause);
	indicate(l, CID_CONNECT, b.bytes, b.length);
}

static void done(session *l, uint32_t transaction, uint32_t cid, uint32_t status, const info *b)
{
	unsigned char m[4096];
	size_t        body = b != NULL ? b->length : 0u;

	put32(m, MBIM_COMMAND_DONE);
	put32(m + 4, (uint32_t)(48u + body));
	put32(m + 8, transaction);
	put32(m + 12, 1u);                  /* one fragment */
	put32(m + 16, 0u);
	memcpy(m + 20, basic_connect, 16u);
	put32(m + 36, cid);
	put32(m + 40, status);
	put32(m + 44, (uint32_t)body);
	if (body != 0u)
		memcpy(m + 48, b->bytes, body);
	respond(l, m, 48u + body);
	/* A state a set changed is indicated too, with the same buffer. */
	if (l->changed && status == MBIM_STATUS_SUCCESS)
		indicate(l, cid, m + 48, body);
	l->changed = 0;
}

static void short_message(session *l, uint32_t type, uint32_t transaction, uint32_t status)
{
	unsigned char m[16];

	put32(m, type);
	put32(m + 4, 16u);
	put32(m + 8, transaction);
	put32(m + 12, status);
	respond(l, m, 16u);
}

/* One of BASIC_CONNECT's, `set` or a query, its buffer `in`. */
static void basic(session *l, uint32_t transaction, uint32_t cid, int set, const unsigned char *in, size_t in_length)
{
	info b;

	switch (cid) {
	case CID_DEVICE_CAPS:
		info_begin(&b, 64u);
		put32(b.bytes, 1u);             /* embedded */
		put32(b.bytes + 4, 1u);         /* GSM's family */
		put32(b.bytes + 8, 1u);         /* no voice */
		put32(b.bytes + 12, 2u);        /* a removable SIM */
		put32(b.bytes + 16, 0x3fu);     /* GPRS to LTE */
		put32(b.bytes + 20, 0u);        /* no SMS */
		put32(b.bytes + 24, 0u);        /* registers by itself: not REG_MANUAL (1) */
		put32(b.bytes + 28, 1u);        /* one session */
		info_string(&b, 40u, IMEI);
		info_string(&b, 48u, "hull " OPERATOR " modem 1");
		info_string(&b, 56u, "hull");
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	case CID_SUBSCRIBER_READY_STATUS:
		info_begin(&b, 28u);
		put32(b.bytes, 1u);             /* initialized */
		info_string(&b, 4u, IMSI);
		info_string(&b, 12u, ICCID);
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	case CID_RADIO_STATE:
		if (set && in_length >= 4u) {
			l->changed = l->radio_on != (get32(in) == 1u);
			l->radio_on = get32(in) == 1u;
		}
		info_begin(&b, 8u);
		put32(b.bytes, 1u);             /* the hardware switch on */
		put32(b.bytes + 4, l->radio_on ? 1u : 0u);
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		/* No radio, no network: detached, and the bearer with it. */
		if (!l->radio_on && l->attached) {
			say("the radio is off: detached, and any bearer down", NULL);
			lose_bearer(l, 0u);
			l->attached = 0;
			packet_service(l, &b);
			indicate(l, CID_PACKET_SERVICE, b.bytes, b.length);
		}
		return;
	case CID_PIN:
		info_begin(&b, 12u);
		put32(b.bytes, 0u);             /* no PIN asked */
		put32(b.bytes + 4, 0u);         /* unlocked */
		put32(b.bytes + 8, 0xffffffffu);
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	case CID_HOME_PROVIDER:
		info_begin(&b, 32u);
		info_string(&b, 0u, PROVIDER);
		put32(b.bytes + 8, 1u);         /* home */
		info_string(&b, 12u, OPERATOR);
		put32(b.bytes + 20, 1u);
		put32(b.bytes + 24, 20u);       /* RSSI, of 31 */
		put32(b.bytes + 28, 0u);
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	case CID_REGISTER_STATE:
		info_begin(&b, 48u);
		put32(b.bytes + 4, l->radio_on ? 3u : 0u);  /* home, or deregistered */
		put32(b.bytes + 8, 1u);                     /* automatic */
		put32(b.bytes + 12, l->radio_on ? 0x20u : 0u);  /* LTE */
		put32(b.bytes + 16, 1u);
		if (l->radio_on) {
			info_string(&b, 20u, PROVIDER);
			info_string(&b, 28u, OPERATOR);
		}
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	case CID_PACKET_SERVICE:
		if (set && in_length >= 4u) {
			int attached = get32(in) == 0u && l->radio_on;  /* 0: attach */

			l->changed = attached != l->attached;
			l->attached = attached;
		}
		packet_service(l, &b);
		done(l, transaction, cid, set && !l->attached && in_length >= 4u && get32(in) == 0u ?
		     MBIM_STATUS_FAILURE : MBIM_STATUS_SUCCESS, &b);
		if (!l->attached)
			lose_bearer(l, 0u);         /* a bearer needs the attach */
		return;
	case CID_SIGNAL_STATE:
		info_begin(&b, 20u);
		put32(b.bytes, l->radio_on ? 20u : 99u);
		put32(b.bytes + 4, 99u);
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	case CID_CONNECT: {
		char     apn[100] = "";
		uint32_t status = MBIM_STATUS_SUCCESS;
		uint32_t cause = 0u;

		if (set && in_length >= 60u) {
			info_text(in, in_length, 8u, apn, sizeof apn);
			if (get32(in + 4) == 1u) {      /* activate */
				/* An APN the network refuses, by 3GPP's cause 33:
				 * the service option is not subscribed. */
				if (!l->attached) {
					status = MBIM_STATUS_FAILURE;
					cause = 30u;         /* not attached: request rejected */
				} else if (strcmp(apn, "refused") == 0) {
					status = MBIM_STATUS_FAILURE;
					cause = 33u;
				} else {
					l->changed = !l->active;
					l->active = 1;
					/* APN "drop": up, and taken down by the network soon. */
					l->drop_at = strcmp(apn, "drop") == 0 ? now_seconds() + 3.0 : 0.0;
				}
			} else {
				l->changed = l->active;
				l->active = 0;
				l->drop_at = 0.0;
			}
			if (status != MBIM_STATUS_SUCCESS)
				fprintf(stderr, "hull modem: a bearer on APN \"%s\" refused, cause %u\n", apn,
				        (unsigned)cause);
		}
		info_begin(&b, 36u);
		put32(b.bytes, in_length >= 4u ? get32(in) : 0u);
		put32(b.bytes + 4, l->active ? 1u : 3u);  /* activated, or deactivated */
		put32(b.bytes + 12, 1u);                     /* IPv4 */
		memcpy(b.bytes + 16, context_internet, 16u);
		put32(b.bytes + 32, cause);
		done(l, transaction, cid, status, &b);
		return;
	}
	case CID_IP_CONFIGURATION:
		info_begin(&b, 60u);
		put32(b.bytes, in_length >= 4u ? get32(in) : 0u);
		if (l->active) {
			unsigned char element[8];

			put32(b.bytes + 4, 0xfu);           /* address, gateway, DNS, MTU */
			put32(b.bytes + 12, 1u);
			put32(element, 24u);
			memcpy(element + 4, bearer_address, 4u);
			info_bytes(&b, 16u, element, 8u);
			info_bytes(&b, 28u, bearer_gateway, 4u);
			put32(b.bytes + 36, 1u);
			info_bytes(&b, 40u, bearer_dns, 4u);
			put32(b.bytes + 52, 1500u);
		}
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	case CID_DEVICE_SERVICES: {
		static const uint32_t cids[] = { 1, 2, 3, 4, 6, 9, 10, 11, 12, 15, 16, 19 };
		unsigned char         element[16 + 12 + sizeof cids];

		info_begin(&b, 16u);
		put32(b.bytes, 1u);                 /* one service */
		put32(b.bytes + 4, 0u);
		memcpy(element, basic_connect, 16u);
		put32(element + 16, 0u);
		put32(element + 20, 0u);
		put32(element + 24, (uint32_t)(sizeof cids / sizeof cids[0]));
		for (size_t k = 0u; k < sizeof cids / sizeof cids[0]; k++)
			put32(element + 28 + 4 * k, cids[k]);
		info_bytes(&b, 8u, element, sizeof element);
		put32(b.bytes + 12, (uint32_t)sizeof element);
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	}
	case CID_DEVICE_SERVICE_SUBSCRIBE_LIST:
		info_begin(&b, 4u);
		done(l, transaction, cid, MBIM_STATUS_SUCCESS, &b);
		return;
	default:
		done(l, transaction, cid, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL);
		return;
	}
}

/* An MBIM message the guest sent, by SEND_ENCAPSULATED_COMMAND. */
static void mbim_command(session *l, const unsigned char *message, size_t length)
{
	uint32_t type;
	uint32_t transaction;

	if (length < 12u)
		return;
	type = get32(message);
	transaction = get32(message + 8);
	switch (type) {
	case MBIM_OPEN:
		l->opened = 1;
		l->radio_on = 1;
		short_message(l, MBIM_OPEN_DONE, transaction, MBIM_STATUS_SUCCESS);
		return;
	case MBIM_CLOSE:
		/* The host's control channel closed: its bearer goes, and the
		 * module stays registered and attached, as one does. */
		l->opened = l->active = 0;
		short_message(l, MBIM_CLOSE_DONE, transaction, MBIM_STATUS_SUCCESS);
		return;
	case MBIM_COMMAND:
		if (!l->opened) {
			short_message(l, MBIM_FUNCTION_ERROR, transaction, MBIM_STATUS_NOT_OPENED);
			return;
		}
		/* One fragment, as everything here fits one. */
		if (length < 48u)
			return;
		if (memcmp(message + 20, basic_connect, 16u) != 0) {
			unsigned char m[48];

			memcpy(m, message, 40u);
			put32(m, MBIM_COMMAND_DONE);
			put32(m + 4, 48u);
			put32(m + 40, MBIM_STATUS_NO_DEVICE_SUPPORT);
			put32(m + 44, 0u);
			respond(l, m, 48u);
			return;
		}
		basic(l, transaction, get32(message + 36), get32(message + 40) == 1u, message + 48,
		      length - 48u < get32(message + 44) ? length - 48u : get32(message + 44));
		return;
	default:
		short_message(l, MBIM_FUNCTION_ERROR, transaction, 4u);  /* unknown message */
		return;
	}
}

/* MBIM's notification that an answer waits: CDC's RESPONSE_AVAILABLE. */
static void notify(session *l)
{
	unsigned char head[4];
	const unsigned char available[8] = { 0xa1, 0x01, 0, 0, 0, 0, 0, 0 };

	if (!l->notifying)
		return;
	head[0] = EP_NOTIFY;
	head[1] = STATUS_SUCCESS;
	put16(head + 2, sizeof available);
	(void)send_packet(l, REDIR_INTERRUPT_PACKET, l->notify_id++, head, 4u, available, sizeof available);
}

/* --- AT commands, (modem at) --------------------------------------------------- */

static void to_passt(const unsigned char *frame, size_t length);
static void lose_frame(const char *why);
static void flush_in(session *l);

/* What the modem has said, to the guest's tty transfers waiting. */
static void flush_tty(session *l)
{
	size_t size = l->caps & 1u << CAP_32BITS_BULK_LENGTH ? 10u : 8u;

	while (l->tty_count != 0u && l->tty_have != 0u && room(&l->out) >= DATA_ROOM) {
		unsigned char head[10];
		size_t        n = l->tty_have < l->tty_wanted[0] ? l->tty_have : l->tty_wanted[0];

		head[0] = EP_TTY_IN;
		head[1] = STATUS_SUCCESS;
		put16(head + 2, (unsigned)(n & 0xffffu));
		put32(head + 4, 0u);
		put16(head + 8, (unsigned)(n >> 16));
		(void)send_packet(l, REDIR_BULK_PACKET, l->tty_ids[0], head, size, l->tty_out, n);
		memmove(l->tty_out, l->tty_out + n, l->tty_have - n);
		l->tty_have -= n;
		memmove(l->tty_ids, l->tty_ids + 1, --l->tty_count * sizeof l->tty_ids[0]);
		memmove(l->tty_wanted, l->tty_wanted + 1, l->tty_count * sizeof l->tty_wanted[0]);
	}
}

/* `text` said on the tty, as it is. */
static void tty_say(session *l, const char *text)
{
	size_t n = strlen(text);

	if (n > sizeof l->tty_out - l->tty_have) {
		say("the tty's output is full: dropped", text);
		return;
	}
	memcpy(l->tty_out + l->tty_have, text, n);
	l->tty_have += n;
}

/* A line of an answer, as V.250's verbose form frames it. */
static void tty_line(session *l, const char *text)
{
	tty_say(l, "\r\n");
	tty_say(l, text);
	tty_say(l, "\r\n");
}

/* ECM's NETWORK_CONNECTION, where the link's state is not the one last
 * told: cdc_ether's carrier follows it, so usb0 is up while a context
 * is active, as a module's is. */
static void tell_link(session *l)
{
	unsigned char head[4];
	unsigned char note[8] = { 0xa1, 0x00, 0, 0, 2, 0, 0, 0 };

	if (!at_kind || !l->notifying || l->link_told == l->active)
		return;
	note[2] = (unsigned char)(l->active != 0);
	head[0] = EP_NOTIFY;
	head[1] = STATUS_SUCCESS;
	put16(head + 2, sizeof note);
	if (send_packet(l, REDIR_INTERRUPT_PACKET, l->notify_id++, head, 4u, note, sizeof note) == 0)
		l->link_told = l->active;
}

/* An error, as AT+CMEE says: ERROR, +CME ERROR: N, or its words. */
static void cme(session *l, unsigned code, const char *words)
{
	char text[120];

	if (l->cmee == 0)
		tty_line(l, "ERROR");
	else {
		if (l->cmee == 1)
			snprintf(text, sizeof text, "+CME ERROR: %u", code);
		else
			snprintf(text, sizeof text, "+CME ERROR: %s", words);
		tty_line(l, text);
	}
}

/* AT+CGREG?'s and its kin's answer: n, and registered at home. */
static void registration(session *l, const char *name)
{
	char text[60];

	snprintf(text, sizeof text, "+%s: %d,%d", name, l->creg_n, l->radio_on ? 1 : 0);
	tty_line(l, text);
}

/* One command of a line, after AT and before any `;`: 0 done, or 1 with
 * its error said. Its name upper-cased, its arguments as typed. */
static int at_command(session *l, char *command)
{
	char  name[32];
	char *rest;
	char  text[300];
	size_t n = strcspn(command, "=?");

	if (n >= sizeof name)
		n = sizeof name - 1u;
	for (size_t i = 0u; i < n; i++)
		name[i] = (char)(command[i] >= 'a' && command[i] <= 'z' ? command[i] - 32 : command[i]);
	name[n] = '\0';
	rest = command + n;
	if (name[0] == '\0' || strcmp(name, "Z") == 0 || strcmp(name, "&F") == 0 || strcmp(name, "V1") == 0)
		return 0;
	if (strcmp(name, "E0") == 0 || strcmp(name, "E1") == 0) {
		l->echo = name[1] == '1';
		return 0;
	}
	if (strcmp(name, "I") == 0 || strcmp(name, "+CGMI") == 0 || strcmp(name, "+GMI") == 0) {
		tty_line(l, strcmp(name, "I") == 0 ? "hull\r\nhull AT modem\r\nRevision: 1.00" : "hull");
		return 0;
	}
	if (strcmp(name, "+CGMM") == 0 || strcmp(name, "+GMM") == 0) {
		tty_line(l, "hull AT modem");
		return 0;
	}
	if (strcmp(name, "+CGMR") == 0 || strcmp(name, "+GMR") == 0) {
		tty_line(l, "1.00");
		return 0;
	}
	if (strcmp(name, "+CGSN") == 0 || strcmp(name, "+GSN") == 0) {
		tty_line(l, IMEI);
		return 0;
	}
	if (strcmp(name, "+CIMI") == 0) {
		tty_line(l, IMSI);
		return 0;
	}
	if (strcmp(name, "+CMEE") == 0) {
		if (strcmp(rest, "?") == 0) {
			snprintf(text, sizeof text, "+CMEE: %d", l->cmee);
			tty_line(l, text);
			return 0;
		}
		if (rest[0] == '=' && rest[1] >= '0' && rest[1] <= '2' && rest[2] == '\0') {
			l->cmee = rest[1] - '0';
			return 0;
		}
		cme(l, 50u, "incorrect parameters");
		return 1;
	}
	if (strcmp(name, "+CPIN") == 0) {
		if (strcmp(rest, "?") == 0) {
			tty_line(l, "+CPIN: READY");
			return 0;
		}
		/* The SIM asks no PIN: one given is not wanted. */
		cme(l, 3u, "operation not allowed");
		return 1;
	}
	if (strcmp(name, "+CPINR") == 0) {
		tty_line(l, "+CPINR: SIM PIN,3,3");
		if (strstr(rest, "PIN") == NULL || strstr(rest, "PUK") != NULL || rest[0] == '\0')
			tty_line(l, "+CPINR: SIM PUK,10,10");
		return 0;
	}
	if (strcmp(name, "+CCID") == 0 || strcmp(name, "+QCCID") == 0 || strcmp(name, "+ICCID") == 0) {
		snprintf(text, sizeof text, "%s: %s", name, ICCID);
		tty_line(l, text);
		return 0;
	}
	if (strcmp(name, "+CFUN") == 0) {
		if (strcmp(rest, "?") == 0) {
			snprintf(text, sizeof text, "+CFUN: %d", l->radio_on ? 1 : 0);
			tty_line(l, text);
			return 0;
		}
		if (rest[0] == '=' && (rest[1] == '0' || rest[1] == '1' || rest[1] == '4')) {
			l->radio_on = rest[1] == '1';
			if (!l->radio_on) {
				l->attached = l->active = 0;
				tell_link(l);
			}
			return 0;
		}
		cme(l, 50u, "incorrect parameters");
		return 1;
	}
	if (strcmp(name, "+CGREG") == 0 || strcmp(name, "+CEREG") == 0 || strcmp(name, "+CREG") == 0) {
		if (strcmp(rest, "?") == 0) {
			registration(l, name + 1);
			return 0;
		}
		if (rest[0] == '=' && rest[1] >= '0' && rest[1] <= '2') {
			l->creg_n = rest[1] - '0';
			return 0;
		}
		if (strcmp(rest, "=?") == 0) {
			snprintf(text, sizeof text, "%s: (0-2)", name);
			tty_line(l, text);
			return 0;
		}
		cme(l, 50u, "incorrect parameters");
		return 1;
	}
	if (strcmp(name, "+COPS") == 0) {
		if (strcmp(rest, "?") == 0) {
			tty_line(l, l->radio_on ? "+COPS: 0,0,\"" OPERATOR "\",7" : "+COPS: 0");
			return 0;
		}
		return 0;                        /* automatic, already */
	}
	if (strcmp(name, "+CSQ") == 0) {
		tty_line(l, "+CSQ: 20,99");
		return 0;
	}
	if (strcmp(name, "+CGATT") == 0) {
		if (strcmp(rest, "?") == 0) {
			snprintf(text, sizeof text, "+CGATT: %d", l->attached);
			tty_line(l, text);
			return 0;
		}
		if (rest[0] == '=' && (rest[1] == '0' || rest[1] == '1') && rest[2] == '\0') {
			if (rest[1] == '1' && !l->radio_on) {
				cme(l, 30u, "no network service");
				return 1;
			}
			l->attached = rest[1] == '1';
			if (!l->attached && l->active) {
				l->active = 0;
				tell_link(l);
			}
			return 0;
		}
		cme(l, 50u, "incorrect parameters");
		return 1;
	}
	if (strcmp(name, "+CGDCONT") == 0) {
		if (strcmp(rest, "?") == 0) {
			if (l->defined) {
				snprintf(text, sizeof text, "+CGDCONT: 1,\"IP\",\"%s\",\"0.0.0.0\",0,0", l->apn);
				tty_line(l, text);
			}
			return 0;
		}
		if (strcmp(rest, "=?") == 0) {
			tty_line(l, "+CGDCONT: (1),\"IP\",,,(0),(0)");
			return 0;
		}
		/* =1,"IP","APN" -- context 1 alone, IPv4 alone; =1 undefines it. */
		if (strncmp(rest, "=1", 2u) == 0 && (rest[2] == '\0' || rest[2] == ',')) {
			char *quote;
			char *end;

			if (rest[2] == '\0') {
				l->defined = 0;
				return 0;
			}
			if (strncmp(rest + 2, ",\"IP\"", 5u) != 0 && strncmp(rest + 2, ",\"ip\"", 5u) != 0) {
				cme(l, 50u, "incorrect parameters");
				return 1;
			}
			l->apn[0] = '\0';
			if ((quote = strchr(rest + 7, '"')) != NULL && (end = strchr(quote + 1, '"')) != NULL &&
			    (size_t)(end - quote - 1) < sizeof l->apn)
				snprintf(l->apn, sizeof l->apn, "%.*s", (int)(end - quote - 1), quote + 1);
			l->defined = 1;
			return 0;
		}
		cme(l, 50u, "incorrect parameters");
		return 1;
	}
	if (strcmp(name, "+CGACT") == 0) {
		if (strcmp(rest, "?") == 0) {
			if (l->defined) {
				snprintf(text, sizeof text, "+CGACT: 1,%d", l->active);
				tty_line(l, text);
			}
			return 0;
		}
		if (strcmp(rest, "=?") == 0) {
			tty_line(l, "+CGACT: (0,1)");
			return 0;
		}
		if (rest[0] == '=' && (rest[1] == '0' || rest[1] == '1') &&
		    (rest[2] == '\0' || strcmp(rest + 2, ",1") == 0)) {
			if (rest[1] == '0') {
				l->active = 0;
				l->drop_at = 0.0;
				tell_link(l);
				return 0;
			}
			if (!l->defined) {
				cme(l, 50u, "incorrect parameters");
				return 1;
			}
			if (!l->radio_on) {
				snprintf(l->cause, sizeof l->cause, "No network service");
				cme(l, 30u, "no network service");
				return 1;
			}
			/* 27.007: a context activated where the MT is not
			 * attached attaches it first. The APN `refused` is turned
			 * down, as a network that does not serve it does. */
			l->attached = 1;
			if (strcmp(l->apn, "refused") == 0) {
				snprintf(l->cause, sizeof l->cause, "Requested service option not subscribed");
				cme(l, 133u, "requested service option not subscribed");
				return 1;
			}
			l->active = 1;
			l->drop_at = strcmp(l->apn, "drop") == 0 ? now_seconds() + 3.0 : 0.0;
			tell_link(l);
			return 0;
		}
		cme(l, 50u, "incorrect parameters");
		return 1;
	}
	if (strcmp(name, "+CGEREP") == 0) {
		if (strcmp(rest, "?") == 0) {
			snprintf(text, sizeof text, "+CGEREP: %d,0", l->cgerep);
			tty_line(l, text);
			return 0;
		}
		if (rest[0] == '=' && (rest[1] == '0' || rest[1] == '1' || rest[1] == '2')) {
			l->cgerep = rest[1] != '0';
			return 0;
		}
		cme(l, 50u, "incorrect parameters");
		return 1;
	}
	if (strcmp(name, "+CGCONTRDP") == 0) {
		if (l->active) {
			snprintf(text, sizeof text, "+CGCONTRDP: 1,5,\"%s\",\"10.64.64.2.255.255.255.0\",\"10.64.64.1\","
			         "\"10.64.64.1\",\"0.0.0.0\"", l->apn);
			tty_line(l, text);
		}
		return 0;
	}
	if (strcmp(name, "+CGPADDR") == 0) {
		if (l->defined)
			tty_line(l, l->active ? "+CGPADDR: 1,\"10.64.64.2\"" : "+CGPADDR: 1,\"0.0.0.0\"");
		return 0;
	}
	if (strcmp(name, "+CEER") == 0) {
		snprintf(text, sizeof text, "+CEER: %s", l->cause[0] != '\0' ? l->cause : "No cause information available");
		tty_line(l, text);
		return 0;
	}
	if (strcmp(name, "+QCFG") == 0)
		return 0;                        /* a Quectel's settings: taken, none of them changing this */
	cme(l, 4u, "operation not supported");
	return 1;
}

/* A line the guest typed: AT, then commands split at `;` outside quotes,
 * each answered, and OK after the last, or the first's error alone. */
static void at_line(session *l, char *line)
{
	char *at = line;
	int   failed = 0;

	while (*at == ' ')
		at++;
	if (!((at[0] == 'A' || at[0] == 'a') && (at[1] == 'T' || at[1] == 't'))) {
		if (*at != '\0')
			cme(l, 4u, "operation not supported");
		flush_tty(l);
		return;
	}
	at += 2;
	while (!failed) {
		char *end = at;
		int   quoted = 0;

		while (*end != '\0' && (quoted || *end != ';')) {
			if (*end == '"')
				quoted = !quoted;
			end++;
		}
		if (*end == ';')
			*end++ = '\0';
		else
			end = NULL;
		/* Basic commands (E0, I) may come without a `+` after a
		 * command; each extended one opens with `+`. */
		failed = at_command(l, at);
		if (end == NULL)
			break;
		at = end;
	}
	if (!failed)
		tty_line(l, "OK");
	flush_tty(l);
}

/* Bytes the guest typed on the tty: echoed where ATE1, a line at each CR. */
static void at_bytes(session *l, const unsigned char *bytes, size_t length)
{
	for (size_t i = 0u; i < length; i++) {
		char c = (char)bytes[i];

		if (l->echo)
			l->tty_out[l->tty_have < sizeof l->tty_out ? l->tty_have++ : l->tty_have - 1u] = bytes[i];
		if (c == '\r') {
			l->line[l->line_length] = '\0';
			at_line(l, l->line);
			l->line_length = 0u;
		} else if (c == '\n') {
			continue;
		} else if (c == 8 || c == 127) {
			if (l->line_length != 0u)
				l->line_length--;
		} else if (l->line_length + 1u < sizeof l->line)
			l->line[l->line_length++] = c;
	}
	flush_tty(l);
}

/* The network takes the bearer down, as a cell does on its own (APN
 * "drop", 3 s after it came up): MBIM's CONNECT indicated unasked,
 * deactivated by 3GPP's cause 36, regular deactivation, and told by
 * RESPONSE_AVAILABLE; or AT's link down by ECM's notice, +CGEV where
 * AT+CGEREP asked for it, and AT+CEER's cause. */
static void network_drop(session *l)
{
	l->drop_at = 0.0;
	if (!l->active)
		return;
	say("the network took the bearer on APN \"drop\" down", "cause 36, regular deactivation");
	if (at_kind) {
		l->active = 0;
		snprintf(l->cause, sizeof l->cause, "Regular deactivation");
		tell_link(l);
		if (l->cgerep) {
			tty_line(l, "+CGEV: NW PDN DEACT 1");
			flush_tty(l);
		}
		return;
	}
	lose_bearer(l, 36u);
	notify(l);
}

static void control(session *l, uint64_t id, const unsigned char *head, const unsigned char *data, size_t data_length)
{
	unsigned char reply_head[10];
	unsigned char out[4096];
	size_t        out_length = 0u;
	unsigned      type = head[2];
	unsigned      request = head[1];
	unsigned      value = get16(head + 4);
	unsigned      wanted = get16(head + 8);
	uint8_t       status = STATUS_SUCCESS;

	if (type == 0x80u && request == 6u) {          /* GET_DESCRIPTOR */
		switch (value >> 8) {
		case 1:
			memcpy(out, device_descriptor, out_length = sizeof device_descriptor);
			break;
		case 2:
			if (at_kind)
				memcpy(out, at_configuration, out_length = sizeof at_configuration);
			else
				memcpy(out, configuration_descriptor, out_length = sizeof configuration_descriptor);
			break;
		case 3:
			if ((out_length = string_descriptor(value & 0xffu, out, sizeof out)) == 0u)
				status = STATUS_STALL;
			break;
		default:
			status = STATUS_STALL;        /* no qualifier: high speed alone */
			break;
		}
	} else if (type == 0x80u && request == 0u) {   /* GET_STATUS */
		out[0] = out[1] = 0;
		out_length = 2u;
	} else if (at_kind && type == 0xa1u && request == 0x21u) { /* ACM's GET_LINE_CODING */
		const unsigned char coding[7] = { 0x00, 0xc2, 0x01, 0x00, 0, 0, 8 };   /* 115200 8N1 */

		memcpy(out, coding, out_length = sizeof coding);
	} else if (at_kind && type == 0x21u && (request == 0x20u || request == 0x22u || request == 0x43u)) {
		/* ACM's SET_LINE_CODING and SET_CONTROL_LINE_STATE, ECM's
		 * SET_ETHERNET_PACKET_FILTER: taken, a USB line having no rate
		 * and every frame being the guest's. */
	} else if (!at_kind && type == 0x21u && request == 0x00u) { /* SEND_ENCAPSULATED_COMMAND */
		mbim_command(l, data, data_length);
	} else if (type == 0xa1u && request == 0x01u) { /* GET_ENCAPSULATED_RESPONSE */
		if (l->waiting != 0u) {
			out_length = l->response_length[l->first];
			memcpy(out, l->responses[l->first], out_length);
			l->first = (l->first + 1u) % 8u;
			l->waiting--;
		}
	} else if (type == 0xa1u && request == 0x80u) { /* GET_NTB_PARAMETERS */
		out_length = ntb_parameters(out);
	} else if (type == 0xa1u && request == 0x85u) { /* GET_NTB_INPUT_SIZE */
		put32(out, 16384u);
		out_length = 4u;
	} else if (type == 0x21u && (request == 0x05u || request == 0x84u || request == 0x86u ||
	                             request == 0x8au)) {
		/* RESET_FUNCTION, SET_NTB_FORMAT, SET_NTB_INPUT_SIZE,
		 * SET_MAX_DATAGRAM_SIZE: taken. */
	} else {
		status = STATUS_STALL;
	}
	if (out_length > wanted)
		out_length = wanted;
	memcpy(reply_head, head, 10u);
	reply_head[3] = status;
	put16(reply_head + 8, (unsigned)(status == STATUS_SUCCESS && (type & 0x80u) ? out_length : 0u));
	(void)send_packet(l, REDIR_CONTROL_PACKET, id, reply_head, 10u,
	                  status == STATUS_SUCCESS && (type & 0x80u) ? out : NULL,
	                  status == STATUS_SUCCESS && (type & 0x80u) ? out_length : 0u);
	/* Another for each answer waiting, the last taken or a new one. */
	if (((type == 0x21u && request == 0x00u) || (type == 0xa1u && request == 0x01u)) && l->waiting != 0u)
		notify(l);
}

#define OUR_CAPS (1u << CAP_CONNECT_DEVICE_VERSION | 1u << CAP_EP_INFO_MAX_PACKET_SIZE | \
                  1u << CAP_64BITS_IDS | 1u << CAP_32BITS_BULK_LENGTH)

/* The usb-host's first word, its hello, its caps ours. */
static int greet(session *l)
{
	unsigned char hello[68];

	memset(hello, 0, sizeof hello);
	snprintf((char *)hello, 64u, "hull modem");
	put32(hello + 64, OUR_CAPS);
	return send_packet(l, REDIR_HELLO, 0u, hello, sizeof hello, NULL, 0u);
}

/* (modem at)'s, as connect_device's: ACM's two interfaces and ECM's two,
 * and their endpoints. */
static int connect_at(session *l)
{
	static const unsigned char classes[4][3] = { { 0x02, 0x02, 0x01 }, { 0x0a, 0, 0 }, { 0x02, 0x06, 0 },
	                                            { 0x0a, 0, 0 } };
	unsigned char interfaces[4 + 4 * 32];
	unsigned char endpoints[32 * 3 + 32 * 2];
	unsigned char device[10];

	memset(interfaces, 0, sizeof interfaces);
	put32(interfaces, 4u);
	for (unsigned i = 0u; i < 4u; i++) {
		interfaces[4 + i] = (unsigned char)i;
		interfaces[4 + 32 + i] = classes[i][0];
		interfaces[4 + 64 + i] = classes[i][1];
		interfaces[4 + 96 + i] = classes[i][2];
	}
	/* By index: an endpoint's number, 16 more for an in one. */
	memset(endpoints, 0, sizeof endpoints);
	memset(endpoints, EP_INVALID, 32u);
	endpoints[0] = endpoints[16] = EP_CONTROL;
	endpoints[16 + 1] = EP_INTERRUPT;    /* 0x81, ECM's notifications */
	endpoints[16 + 2] = EP_BULK;         /* 0x82 */
	endpoints[2] = EP_BULK;              /* 0x02 */
	endpoints[16 + 3] = EP_INTERRUPT;    /* 0x83, ACM's */
	endpoints[16 + 4] = EP_BULK;         /* 0x84 */
	endpoints[4] = EP_BULK;              /* 0x04 */
	endpoints[32 + 16 + 1] = endpoints[32 + 16 + 3] = 9;
	endpoints[64 + 16 + 1] = 2;          /* their interfaces */
	endpoints[64 + 16 + 2] = endpoints[64 + 2] = 3;
	endpoints[64 + 16 + 3] = 0;
	endpoints[64 + 16 + 4] = endpoints[64 + 4] = 1;
	put16(endpoints + 96 + 2 * 0, 64u);
	put16(endpoints + 96 + 2 * 16, 64u);
	put16(endpoints + 96 + 2 * 17, 16u);
	put16(endpoints + 96 + 2 * 19, 16u);
	put16(endpoints + 96 + 2 * 18, 512u);
	put16(endpoints + 96 + 2 * 2, 512u);
	put16(endpoints + 96 + 2 * 20, 512u);
	put16(endpoints + 96 + 2 * 4, 512u);
	device[0] = 2;                       /* high speed */
	device[1] = device[2] = device[3] = 0;
	put16(device + 4, VENDOR);
	put16(device + 6, PRODUCT);
	put16(device + 8, 0x0100u);
	return send_packet(l, REDIR_INTERFACE_INFO, 0u, interfaces, sizeof interfaces, NULL, 0u) != 0 ||
	       send_packet(l, REDIR_EP_INFO, 0u, endpoints,
	                   l->caps & 1u << CAP_EP_INFO_MAX_PACKET_SIZE ? sizeof endpoints : 96u, NULL, 0u) != 0 ||
	       send_packet(l, REDIR_DEVICE_CONNECT, 0u, device,
	                   l->caps & 1u << CAP_CONNECT_DEVICE_VERSION ? 10u : 8u, NULL, 0u) != 0 ? -1 : 0;
}

/* After the guest's hello, as both sides' caps make them: the interfaces,
 * the endpoints, and the device connected. */
static int connect_device(session *l)
{
	unsigned char interfaces[4 + 4 * 32];
	unsigned char endpoints[32 * 3 + 32 * 2];
	unsigned char device[10];

	memset(interfaces, 0, sizeof interfaces);
	if (at_kind)
		return connect_at(l);
	put32(interfaces, 2u);
	interfaces[4 + 0] = 0;
	interfaces[4 + 1] = 1;
	interfaces[4 + 32 + 0] = 0x02;
	interfaces[4 + 32 + 1] = 0x0a;
	interfaces[4 + 64 + 0] = 0x0e;
	interfaces[4 + 64 + 1] = 0x00;
	interfaces[4 + 96 + 0] = 0x00;
	interfaces[4 + 96 + 1] = 0x02;
	/* By index: an endpoint's number, 16 more for an in one. */
	memset(endpoints, 0, sizeof endpoints);
	memset(endpoints, EP_INVALID, 32u);
	endpoints[0] = endpoints[16] = EP_CONTROL;
	endpoints[1 + 16] = EP_INTERRUPT;
	endpoints[2 + 16] = EP_BULK;
	endpoints[2] = EP_BULK;
	endpoints[32 + 1 + 16] = 9;          /* the interrupt's interval */
	endpoints[64 + 1 + 16] = 0;          /* interfaces */
	endpoints[64 + 2 + 16] = 1;
	endpoints[64 + 2] = 1;
	put16(endpoints + 96 + 2 * 0, 64u);
	put16(endpoints + 96 + 2 * 16, 64u);
	put16(endpoints + 96 + 2 * 17, 64u);
	put16(endpoints + 96 + 2 * 18, 512u);
	put16(endpoints + 96 + 2 * 2, 512u);
	device[0] = 2;                       /* high speed */
	device[1] = device[2] = device[3] = 0;
	put16(device + 4, VENDOR);
	put16(device + 6, PRODUCT);
	put16(device + 8, 0x0100u);
	/* max_packet_size where both said so; max_streams never, no side of
	 * ours having bulk streams; device_version_bcd likewise. */
	return send_packet(l, REDIR_INTERFACE_INFO, 0u, interfaces, sizeof interfaces, NULL, 0u) != 0 ||
	       send_packet(l, REDIR_EP_INFO, 0u, endpoints,
	                   l->caps & 1u << CAP_EP_INFO_MAX_PACKET_SIZE ? sizeof endpoints : 96u, NULL, 0u) != 0 ||
	       send_packet(l, REDIR_DEVICE_CONNECT, 0u, device,
	                   l->caps & 1u << CAP_CONNECT_DEVICE_VERSION ? 10u : 8u, NULL, 0u) != 0 ? -1 : 0;
}

static void ntb_out(const session *l, const unsigned char *ntb, size_t length);
static void flush_in(session *l);

/* One packet the guest sent, whole: `type`, `id`, and its body. */
static void packet(session *l, uint32_t type, uint64_t id, const unsigned char *body, size_t length)
{
	unsigned char reply[4];

	switch (type) {
	case REDIR_HELLO:
		/* Its caps after its 64 bytes of version: 64-bit ids where both
		 * have them, ours being said already. */
		l->caps = length >= 68u ? get32(body + 64) & OUR_CAPS : 0u;
		l->ids64 = (l->caps & 1u << CAP_64BITS_IDS) != 0u;
		if (!l->connected && connect_device(l) == 0)
			l->connected = 1;
		break;
	case REDIR_RESET:
		l->configuration = 0;
		l->data_alt = 0;
		break;
	case REDIR_SET_CONFIGURATION:
		l->configuration = length >= 1u ? body[0] : 0;
		reply[0] = STATUS_SUCCESS;
		reply[1] = l->configuration;
		(void)send_packet(l, REDIR_CONFIGURATION_STATUS, id, reply, 2u, NULL, 0u);
		break;
	case REDIR_GET_CONFIGURATION:
		reply[0] = STATUS_SUCCESS;
		reply[1] = l->configuration;
		(void)send_packet(l, REDIR_CONFIGURATION_STATUS, id, reply, 2u, NULL, 0u);
		break;
	case REDIR_SET_ALT_SETTING:
		/* The data interface with alternates: MBIM's 1, ECM's 3. */
		if (length >= 2u && body[0] == (at_kind ? 3u : 1u))
			l->data_alt = body[1];
		reply[0] = length >= 2u && body[0] <= (at_kind ? 3u : 1u) ? STATUS_SUCCESS : STATUS_INVAL;
		reply[1] = length >= 1u ? body[0] : 0;
		reply[2] = length >= 2u ? body[1] : 0;
		(void)send_packet(l, REDIR_ALT_SETTING_STATUS, id, reply, 3u, NULL, 0u);
		break;
	case REDIR_GET_ALT_SETTING:
		reply[0] = STATUS_SUCCESS;
		reply[1] = length >= 1u ? body[0] : 0;
		reply[2] = length >= 1u && body[0] == (at_kind ? 3u : 1u) ? l->data_alt : 0;
		(void)send_packet(l, REDIR_ALT_SETTING_STATUS, id, reply, 3u, NULL, 0u);
		break;
	case REDIR_START_INTERRUPT_RECEIVING:
	case REDIR_STOP_INTERRUPT_RECEIVING:
		/* ACM's notifications are taken and none sent: the line has
		 * no carrier or ring to tell of. */
		if (length >= 1u && body[0] == EP_NOTIFY) {
			l->notifying = type == REDIR_START_INTERRUPT_RECEIVING;
			if (l->notifying)
				l->link_told = -1;   /* told again to a new listener */
		}
		reply[0] = length >= 1u && (body[0] == EP_NOTIFY || (at_kind && body[0] == EP_TTY_NOTIFY))
		           ? STATUS_SUCCESS : STATUS_INVAL;
		reply[1] = length >= 1u ? body[0] : 0;
		(void)send_packet(l, REDIR_INTERRUPT_RECEIVING_STATUS, id, reply, 2u, NULL, 0u);
		if (l->notifying && l->waiting != 0u)
			notify(l);
		tell_link(l);
		break;
	case REDIR_CONTROL_PACKET:
		if (length >= 10u)
			control(l, id, body, body + 10, length - 10u);
		break;
	case REDIR_BULK_PACKET: {
		/* Out: an NTB, taken and its datagrams sent; in: a transfer
		 * that waits for the next datagram. */
		unsigned char head[10];
		size_t        size = l->caps & 1u << CAP_32BITS_BULK_LENGTH ? 10u : 8u;
		uint32_t      n;

		if (length < size)
			break;
		n = get16(body + 2) | (size == 10u ? (uint32_t)get16(body + 8) << 16 : 0u);
		if (at_kind && body[0] == EP_TTY_IN) {
			if (l->tty_count < sizeof l->tty_ids / sizeof l->tty_ids[0]) {
				l->tty_ids[l->tty_count] = id;
				l->tty_wanted[l->tty_count++] = n;
			} else
				say("more of the tty's in transfers waiting than are kept: the endpoint stops", NULL);
			flush_tty(l);
			break;
		}
		if (at_kind && body[0] == EP_TTY_OUT) {
			at_bytes(l, body + size, length - size < n ? length - size : n);
			memcpy(head, body, size);
			head[1] = STATUS_SUCCESS;
			(void)send_packet(l, REDIR_BULK_PACKET, id, head, size, NULL, 0u);
			break;
		}
		if (body[0] == EP_DATA_IN) {
			if (l->in_count < sizeof l->in_ids / sizeof l->in_ids[0]) {
				l->in_ids[l->in_count] = id;
				l->in_wanted[l->in_count++] = n;
			} else
				say("more of the data's in transfers waiting than are kept: the endpoint stops", NULL);
			flush_in(l);
			break;
		}
		/* ECM's: a frame, the guest's own, to the network while a
		 * context is active; MBIM's an NTB. */
		if (at_kind) {
			size_t whole = length - size < n ? length - size : n;

			/* A guest may send a longer one; passt ends at 64 KiB. */
			if (l->active && whole > FRAME_MOST)
				lose_frame("longer than the 1514 bytes a frame may be");
			else if (l->active && whole >= 14u)
				to_passt(body + size, whole);
		} else
			ntb_out(l, body + size, length - size < n ? length - size : n);
		memcpy(head, body, size);
		head[1] = STATUS_SUCCESS;
		(void)send_packet(l, REDIR_BULK_PACKET, id, head, size, NULL, 0u);
		break;
	}
	case REDIR_CANCEL_DATA_PACKET:
		for (unsigned k = 0u; k < l->tty_count; k++)
			if (l->tty_ids[k] == id) {
				unsigned char head[10] = { EP_TTY_IN, STATUS_CANCELLED };

				(void)send_packet(l, REDIR_BULK_PACKET, id, head,
				                  l->caps & 1u << CAP_32BITS_BULK_LENGTH ? 10u : 8u, NULL, 0u);
				memmove(l->tty_ids + k, l->tty_ids + k + 1, (l->tty_count - k - 1u) * sizeof l->tty_ids[0]);
				memmove(l->tty_wanted + k, l->tty_wanted + k + 1,
				        (l->tty_count - k - 1u) * sizeof l->tty_wanted[0]);
				l->tty_count--;
				break;
			}
		/* A waiting in transfer the guest no longer wants: answered so. */
		for (unsigned k = 0u; k < l->in_count; k++)
			if (l->in_ids[k] == id) {
				unsigned char head[10] = { EP_DATA_IN, STATUS_CANCELLED };

				(void)send_packet(l, REDIR_BULK_PACKET, id, head,
				                  l->caps & 1u << CAP_32BITS_BULK_LENGTH ? 10u : 8u, NULL, 0u);
				memmove(l->in_ids + k, l->in_ids + k + 1, (l->in_count - k - 1u) * sizeof l->in_ids[0]);
				memmove(l->in_wanted + k, l->in_wanted + k + 1,
				        (l->in_count - k - 1u) * sizeof l->in_wanted[0]);
				l->in_count--;
				break;
			}
		break;
	default:
		break;
	}
}

/* --- the bearer's data ---------------------------------------------------------- */

/* The host's first IPv4 nameserver, from /etc/resolv.conf, into `out`:
 * what passt forwards the bearer's DNS to, which its -D would otherwise
 * replace. "" where there is none. */
static void host_resolver(char *out, size_t cap)
{
	char  line[256];
	FILE *in = fopen("/etc/resolv.conf", "re");

	out[0] = '\0';
	while (in != NULL && fgets(line, sizeof line, in) != NULL) {
		char address[64];

		if (sscanf(line, " nameserver %63s", address) == 1 && strchr(address, ':') == NULL) {
			snprintf(out, cap, "%s", address);
			break;
		}
	}
	if (in != NULL)
		fclose(in);
}

static int start_passt(void)
{
	int  pair[2];
	char resolver[64];

	host_resolver(resolver, sizeof resolver);
	if (resolver[0] == '\0')
		say("the host names no IPv4 nameserver: the bearer's DNS answers nothing", NULL);

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
		return -1;
	if ((passt_pid = fork()) == 0) {
		int null = open("/dev/null", O_RDWR);

		if (null < 0 || dup2(null, 0) < 0 || dup2(pair[1], 3) < 0)
			_exit(126);
		for (int fd = 4; fd < 1024; fd++)
			close(fd);
		/* As a machine's own network: no way to the host's loopback,
		 * DNS at the gateway forwarded to the host's resolvers. What its
		 * DHCP names is the module's, never the host's resolv.conf (its
		 * resolvers and search domain reached the guest, netcfgd found):
		 * for MBIM the gateway; for an AT module, as the EG916Q-GL's
		 * class does, resolvers that answer nothing -- TEST-NET-1's,
		 * routed nowhere -- the working one coming only by +CGCONTRDP. */
		execlp("passt", "passt", "--quiet", "--fd", "3", "--ipv4-only", "--address", "10.64.64.2",
		       "--netmask", "24", "--gateway", "10.64.64.1", "--no-map-gw", "--dns-forward", "10.64.64.1",
		       "--dns-host", resolver[0] != '\0' ? resolver : "127.0.0.1",
		       "-D", at_kind ? "192.0.2.3" : "10.64.64.1", "-D", at_kind ? "192.0.2.4" : "10.64.64.1",
		       "--no-dhcp-search", "--tcp-ports", "none", "--udp-ports", "none", (char *)NULL);
		_exit(127);
	}
	close(pair[1]);
	if (passt_pid < 0) {
		close(pair[0]);
		return -1;
	}
	passt_fd = pair[0];
	return 0;
}

/* The guest's frames that went nowhere, counted, and said at once and then
 * every ten seconds at most: a guest makes them by the thousand. */
static void lose_frame(const char *why)
{
	static unsigned long long lost;
	static double             said_at;
	double                    now = now_seconds();

	lost++;
	if (said_at != 0.0 && now - said_at < 10.0)
		return;
	fprintf(stderr, "hull modem: %llu of the guest's frames to the network dropped since last said: %s\n", lost, why);
	said_at = now;
	lost = 0u;
}

/* Whether the network takes a frame of `length` bytes; where not, it is
 * lost, before anything is spent on it. */
static int network_takes(size_t length)
{
	if (passt_fd < 0)
		lose_frame("its passt has ended or never began");
	else if (4u + length > room(&to_network))
		lose_frame("256 KiB wait for its passt to read them");
	else
		return 1;
	return 0;
}

static void to_passt(const unsigned char *frame, size_t length)
{
	unsigned char size[4] = { (unsigned char)(length >> 24), (unsigned char)(length >> 16),
	                          (unsigned char)(length >> 8), (unsigned char)length };

	if (!network_takes(length))
		return;
	enqueue(&to_network, size, 4u);
	enqueue(&to_network, frame, length);
}

/* The bearer's network has ended: nothing more to it or from it. Not begun
 * again: nothing the guest sends ends it, so it has failed on the host, a
 * new one would know none of its connections, and a machine's own passt
 * that ends is not begun again either. */
static void lose_passt(const char *why)
{
	say("the bearer's network ended: no data until the modem is started again", why);
	close(passt_fd);
	passt_fd = -1;
	passt_have = 0u;
	to_network.have = 0u;
}

/* The guest's NTB16 (NCM 1.0, 3.2): its header, then each NDP16 of
 * session 0's IP datagrams ("IPS" and 0), each datagram to the network. */
static void ntb_out(const session *l, const unsigned char *ntb, size_t length)
{
	size_t ndp;
	int    hops = 0;

	if (!l->active || length < 12u || get32(ntb) != 0x484d434eu)   /* "NCMH" */
		return;
	ndp = get16(ntb + 10);
	while (ndp != 0u && ndp + 16u <= length && hops++ < 8) {
		size_t entries = (get16(ntb + ndp + 4) - 8u) / 4u;

		if (get32(ntb + ndp) == 0x00535049u)                   /* "IPS", session 0 */
			for (size_t k = 0u; k < entries && ndp + 8u + 4u * k + 4u <= length; k++) {
				size_t        at = get16(ntb + ndp + 8 + 4 * k);
				size_t        n = get16(ntb + ndp + 10 + 4 * k);
				unsigned char frame[1600];

				if (at == 0u || n == 0u)
					break;
				if (at + n > length || n > sizeof frame - 14u || (ntb[at] >> 4) != 4u ||
				    !network_takes(14u + n))
					continue;
				memcpy(frame, gateway_mac, 6u);
				memcpy(frame + 6, bearer_mac, 6u);
				frame[12] = 0x08;
				frame[13] = 0x00;
				memcpy(frame + 14, ntb + at, n);
				to_passt(frame, 14u + n);
			}
		ndp = get16(ntb + ndp + 6);
	}
}

/* Datagrams waiting and the guest's transfers waiting, matched: one
 * datagram an NTB, to the oldest transfer. */
static void flush_in(session *l)
{
	while (at_kind && l->in_count != 0u && l->held_count != 0u && room(&l->out) >= DATA_ROOM) {
		unsigned char head[10];
		size_t        n = l->held_length[0];
		size_t        size = l->caps & 1u << CAP_32BITS_BULK_LENGTH ? 10u : 8u;

		if (n > l->in_wanted[0])
			n = l->in_wanted[0];
		head[0] = EP_DATA_IN;
		head[1] = STATUS_SUCCESS;
		put16(head + 2, (unsigned)(n & 0xffffu));
		put32(head + 4, 0u);
		put16(head + 8, (unsigned)(n >> 16));
		(void)send_packet(l, REDIR_BULK_PACKET, l->in_ids[0], head, size, l->held[0], n);
		memmove(l->in_ids, l->in_ids + 1, --l->in_count * sizeof l->in_ids[0]);
		memmove(l->in_wanted, l->in_wanted + 1, l->in_count * sizeof l->in_wanted[0]);
		memmove(l->held, l->held + 1, --l->held_count * sizeof l->held[0]);
		memmove(l->held_length, l->held_length + 1, l->held_count * sizeof l->held_length[0]);
	}
	while (!at_kind && l->in_count != 0u && l->held_count != 0u && room(&l->out) >= DATA_ROOM) {
		unsigned char ntb[1700];
		unsigned char head[10];
		size_t        n = l->held_length[0];
		size_t        block = 28u + n;
		size_t        size = l->caps & 1u << CAP_32BITS_BULK_LENGTH ? 10u : 8u;

		memset(ntb, 0, 28u);
		put32(ntb, 0x484d434eu);
		put16(ntb + 4, 12u);
		put16(ntb + 6, l->ntb_sequence++);
		put16(ntb + 8, (unsigned)block);
		put16(ntb + 10, 12u);
		put32(ntb + 12, 0x00535049u);
		put16(ntb + 16, 16u);            /* one datagram and the terminator */
		put16(ntb + 18, 0u);
		put16(ntb + 20, 28u);
		put16(ntb + 22, (unsigned)n);
		memcpy(ntb + 28, l->held[0], n);
		if (block > l->in_wanted[0])
			block = l->in_wanted[0];   /* a transfer too small takes what fits */
		head[0] = EP_DATA_IN;
		head[1] = STATUS_SUCCESS;
		put16(head + 2, (unsigned)(block & 0xffffu));
		put32(head + 4, 0u);
		put16(head + 8, (unsigned)(block >> 16));
		(void)send_packet(l, REDIR_BULK_PACKET, l->in_ids[0], head, size, ntb, block);
		memmove(l->in_ids, l->in_ids + 1, --l->in_count * sizeof l->in_ids[0]);
		memmove(l->in_wanted, l->in_wanted + 1, l->in_count * sizeof l->in_wanted[0]);
		memmove(l->held, l->held + 1, --l->held_count * sizeof l->held[0]);
		memmove(l->held_length, l->held_length + 1, l->held_count * sizeof l->held_length[0]);
	}
}

/* One frame from the network: ARP for the guest answered, its IPv4 held
 * for the guest while the bearer is up. */
static void from_passt(session *l, const unsigned char *frame, size_t length)
{
	static const unsigned char guest[4] = { 10, 64, 64, 2 };

	if (length < 14u)
		return;
	/* ECM carries Ethernet: every frame the guest's, while active. */
	if (at_kind) {
		if (!l->active || l->held_count == 16u || length > sizeof l->held[0])
			return;
		memcpy(l->held[l->held_count], frame, length);
		l->held_length[l->held_count++] = length;
		flush_in(l);
		return;
	}
	if (frame[12] == 0x08 && frame[13] == 0x06 && length >= 42u && get16(frame + 20) == 0x0100u &&
	    memcmp(frame + 38, guest, 4u) == 0) {
		unsigned char reply[42];

		memcpy(gateway_mac, frame + 6, 6u);
		memcpy(reply, frame + 6, 6u);
		memcpy(reply + 6, bearer_mac, 6u);
		memcpy(reply + 12, frame + 12, 8u);
		reply[20] = 0x00;
		reply[21] = 0x02;                /* a reply */
		memcpy(reply + 22, bearer_mac, 6u);
		memcpy(reply + 28, guest, 4u);
		memcpy(reply + 32, frame + 22, 10u);
		to_passt(reply, sizeof reply);
		return;
	}
	if (frame[12] != 0x08 || frame[13] != 0x00 || !l->active)
		return;
	memcpy(gateway_mac, frame + 6, 6u);
	if (l->held_count == 16u || length - 14u > sizeof l->held[0])
		return;                          /* dropped, as a full queue drops */
	memcpy(l->held[l->held_count], frame + 14, length - 14u);
	l->held_length[l->held_count++] = length - 14u;
	flush_in(l);
}

static void read_passt(session *l)
{
	ssize_t got = read(passt_fd, passt_in + passt_have, sizeof passt_in - passt_have);
	size_t  at = 0u;

	if (got <= 0) {
		lose_passt(got < 0 ? strerror(errno) : NULL);
		return;
	}
	passt_have += (size_t)got;
	while (passt_have - at >= 4u) {
		size_t n = (size_t)passt_in[at] << 24 | (size_t)passt_in[at + 1] << 16 |
		           (size_t)passt_in[at + 2] << 8 | passt_in[at + 3];

		if (n > 65536u) {
			passt_have = at = 0u;
			break;
		}
		if (passt_have - at < 4u + n)
			break;
		from_passt(l, passt_in + at + 4, n);
		at += 4u + n;
	}
	memmove(passt_in, passt_in + at, passt_have - at);
	passt_have -= at;
}

/* The packets read from qemu whole, each answered, while there is room for
 * the answers. 0, or -1 at one the device cannot take. */
static int take_packets(session *l)
{
	size_t at = 0u;

	while (room(&l->out) >= PACKET_ROOM) {
		/* The hello always has a 32-bit id; after it, as agreed. */
		size_t   header = l->ids64 ? 16u : 12u;
		uint32_t type;
		uint32_t length;
		uint64_t id;

		if (l->have - at < 12u)
			break;
		type = get32(l->in + at);
		if (type == REDIR_HELLO)
			header = 12u;
		if (l->have - at < header)
			break;
		length = get32(l->in + at + 4);
		id = get32(l->in + at + 8);
		if (header == 16u)
			id |= (uint64_t)get32(l->in + at + 12) << 32;
		if (length > sizeof l->in - header) {
			say("a packet too big for the device", NULL);
			return -1;
		}
		if (l->have - at < header + length)
			break;
		packet(l, type, id, l->in + at + header, length);
		at += header + length;
	}
	memmove(l->in, l->in + at, l->have - at);
	l->have -= at;
	return 0;
}

/* A session with qemu, to its end. */
static void serve(int fd)
{
	static session l;

	memset(&l, 0, sizeof l);
	l.fd = fd;
	l.echo = 1;
	l.link_told = -1;
	l.radio_on = at_kind;               /* an AT module comes up registered, */
	l.attached = at_kind;               /* and on LTE attached by registering */
	(void)greet(&l);
	for (;;) {
		struct pollfd ready[2] = { { fd, 0, 0 }, { passt_fd, POLLIN, 0 } };
		int           timeout = -1;

		/* What waited for room first, then the guest's next packets. */
		flush_tty(&l);
		flush_in(&l);
		if (take_packets(&l) != 0 || l.broken)
			return;
		if (drain(fd, &l.out) != 0) {
			say("qemu went with answers waiting for it", strerror(errno));
			return;
		}
		if (passt_fd >= 0 && drain(passt_fd, &to_network) != 0)
			lose_passt(strerror(errno));
		/* With nothing left for qemu to read, what waited for room goes
		 * on now; else as qemu reads. */
		if (l.out.have != 0u)
			ready[0].events |= POLLOUT;
		else if (l.tty_count != 0u && l.tty_have != 0u)
			timeout = 0;
		else if (l.in_count != 0u && l.held_count != 0u)
			timeout = 0;
		if (room(&l.out) >= PACKET_ROOM && l.have < sizeof l.in)
			ready[0].events |= POLLIN;
		if (l.drop_at != 0.0 && timeout != 0) {
			double wait = l.drop_at - now_seconds();

			timeout = wait <= 0.0 ? 0 : (int)(wait * 1000.0) + 1;
		}
		ready[1].fd = passt_fd;
		if (to_network.have != 0u)
			ready[1].events |= POLLOUT;
		if (poll(ready, passt_fd >= 0 ? 2u : 1u, timeout) < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		if (l.drop_at != 0.0 && now_seconds() >= l.drop_at)
			network_drop(&l);
		if (passt_fd >= 0 && (ready[1].revents & (POLLIN | POLLHUP | POLLERR)))
			read_passt(&l);
		if (ready[0].revents & (POLLIN | POLLHUP | POLLERR) && l.have < sizeof l.in) {
			ssize_t got = recv(fd, l.in + l.have, sizeof l.in - l.have, MSG_DONTWAIT);

			if (got == 0 || (got < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK))
				return;
			if (got > 0)
				l.have += (size_t)got;
		}
	}
}

int hull_modem_device(const char *path, const char *kind)
{
	at_kind = kind != NULL && strcmp(kind, "at") == 0;
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	int                listener;

	signal(SIGPIPE, SIG_IGN);
	if (strlen(path) >= sizeof address.sun_path) {
		say("the socket's path is too long", path);
		return 1;
	}
	snprintf(address.sun_path, sizeof address.sun_path, "%s", path);
	unlink(path);
	if ((listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(listener, (struct sockaddr *)&address, sizeof address) != 0 || listen(listener, 1) != 0) {
		say(path, strerror(errno));
		return 1;
	}
	if (start_passt() != 0)
		say("the bearer has no network: passt could not be started", strerror(errno));
	for (;;) {
		struct pollfd ready = { listener, POLLIN, 0 };
		struct stat   there;
		int           fd;

		/* Ended with the machine's directory, if nothing else ends it. */
		if (poll(&ready, 1u, 1000) < 0 && errno != EINTR)
			break;
		if (stat(path, &there) != 0)
			break;
		if (!(ready.revents & POLLIN))
			continue;
		if ((fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC)) < 0)
			continue;
		serve(fd);
		close(fd);
	}
	close(listener);
	if (passt_pid > 0) {
		kill(passt_pid, SIGTERM);
		waitpid(passt_pid, NULL, 0);
	}
	return 0;
}
