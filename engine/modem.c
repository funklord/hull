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
 * One connection, qemu's, which connects again after a drop: the program
 * listens, takes one, serves it to its end, and takes the next. It ends
 * on SIGTERM, or when the socket's directory goes.
 */

#define _GNU_SOURCE

#include "modem.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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

/* pid.codes' vendor, and its product for testing (pid.codes/1209/0001). */
#define VENDOR  0x1209u
#define PRODUCT 0x0001u

/* --- the wire -------------------------------------------------------------- */

typedef struct {
	int           fd;
	int           ids64;        /* both sides said 64-bit ids */
	uint32_t      caps;         /* what both sides said, ours and the guest's */
	int           connected;    /* the device told of, after the guest's hello */
	unsigned char in[70000];
	size_t        have;
	uint8_t       configuration;
	uint8_t       data_alt;     /* the data interface's alt setting */
	int           notifying;    /* interrupt receiving started on EP_NOTIFY */
	uint64_t      notify_id;
	unsigned char response[4096];  /* MBIM's next answer, for GET_ENCAPSULATED_RESPONSE */
	size_t        response_length;
} session;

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

static int write_all(int fd, const unsigned char *bytes, size_t length)
{
	while (length > 0u) {
		ssize_t done = write(fd, bytes, length);

		if (done < 0 && errno == EINTR)
			continue;
		if (done <= 0)
			return -1;
		bytes += done;
		length -= (size_t)done;
	}
	return 0;
}

/* A packet: its header, the type's own header and data after it. */
static int send_packet(session *l, uint32_t type, uint64_t id, const unsigned char *head, size_t head_length,
                       const unsigned char *data, size_t data_length)
{
	unsigned char header[16];
	size_t        size = l->ids64 && type != REDIR_HELLO ? 16u : 12u;

	put32(header, type);
	put32(header + 4, (uint32_t)(head_length + data_length));
	put32(header + 8, (uint32_t)id);
	if (size == 16u)
		put32(header + 12, (uint32_t)(id >> 32));
	if (write_all(l->fd, header, size) != 0 || (head_length != 0u && write_all(l->fd, head, head_length) != 0) ||
	    (data_length != 0u && write_all(l->fd, data, data_length) != 0))
		return -1;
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

/* A string descriptor of `text` into `out`: its length. */
static size_t string_descriptor(unsigned index, unsigned char *out, size_t cap)
{
	static const char *const strings[] = { NULL, "hull", "hull MBIM modem", "000000000001" };
	const char             *text;
	size_t                  n;

	if (index == 0u) {
		const unsigned char languages[4] = { 4, 3, 0x09, 0x04 };

		memcpy(out, languages, 4u);
		return 4u;
	}
	if (index >= sizeof strings / sizeof strings[0])
		return 0u;
	text = strings[index];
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

/* What MBIM answers, step 2's; until then every command a function error,
 * so a guest's driver binds and its tools are told. */
static void mbim_command(session *l, const unsigned char *message, size_t length)
{
	if (length < 12u)
		return;
	/* MBIM_FUNCTION_ERROR_MSG: type 0x80000004, length 16, the command's
	 * transaction id, error MBIM_ERROR_NOT_OPENED (5). */
	put32(l->response, 0x80000004u);
	put32(l->response + 4, 16u);
	put32(l->response + 8, get32(message + 8));
	put32(l->response + 12, 5u);
	l->response_length = 16u;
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
	} else if (type == 0x21u && request == 0x00u) { /* SEND_ENCAPSULATED_COMMAND */
		mbim_command(l, data, data_length);
	} else if (type == 0xa1u && request == 0x01u) { /* GET_ENCAPSULATED_RESPONSE */
		out_length = l->response_length;
		memcpy(out, l->response, out_length);
		l->response_length = 0u;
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
	if (type == 0x21u && request == 0x00u && l->response_length != 0u)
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

/* After the guest's hello, as both sides' caps make them: the interfaces,
 * the endpoints, and the device connected. */
static int connect_device(session *l)
{
	unsigned char interfaces[4 + 4 * 32];
	unsigned char endpoints[32 * 3 + 32 * 2];
	unsigned char device[10];

	memset(interfaces, 0, sizeof interfaces);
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
		if (length >= 2u && body[0] == 1u)
			l->data_alt = body[1];
		reply[0] = length >= 2u && body[0] <= 1u ? STATUS_SUCCESS : STATUS_INVAL;
		reply[1] = length >= 1u ? body[0] : 0;
		reply[2] = length >= 2u ? body[1] : 0;
		(void)send_packet(l, REDIR_ALT_SETTING_STATUS, id, reply, 3u, NULL, 0u);
		break;
	case REDIR_GET_ALT_SETTING:
		reply[0] = STATUS_SUCCESS;
		reply[1] = length >= 1u ? body[0] : 0;
		reply[2] = length >= 1u && body[0] == 1u ? l->data_alt : 0;
		(void)send_packet(l, REDIR_ALT_SETTING_STATUS, id, reply, 3u, NULL, 0u);
		break;
	case REDIR_START_INTERRUPT_RECEIVING:
	case REDIR_STOP_INTERRUPT_RECEIVING:
		l->notifying = type == REDIR_START_INTERRUPT_RECEIVING && length >= 1u && body[0] == EP_NOTIFY;
		reply[0] = length >= 1u && body[0] == EP_NOTIFY ? STATUS_SUCCESS : STATUS_INVAL;
		reply[1] = length >= 1u ? body[0] : 0;
		(void)send_packet(l, REDIR_INTERRUPT_RECEIVING_STATUS, id, reply, 2u, NULL, 0u);
		if (l->notifying && l->response_length != 0u)
			notify(l);
		break;
	case REDIR_CONTROL_PACKET:
		if (length >= 10u)
			control(l, id, body, body + 10, length - 10u);
		break;
	case REDIR_BULK_PACKET: {
		/* Step 3's: an out NTB taken, an in one not answered until
		 * there is a datagram to give, which there is not yet. */
		unsigned char head[10];
		size_t        size = l->caps & 1u << CAP_32BITS_BULK_LENGTH ? 10u : 8u;

		if (length < size || (body[0] & 0x80u))
			break;
		memcpy(head, body, size);
		head[1] = STATUS_SUCCESS;
		(void)send_packet(l, REDIR_BULK_PACKET, id, head, size, NULL, 0u);
		break;
	}
	case REDIR_CANCEL_DATA_PACKET:
		break;
	default:
		break;
	}
}

/* A session with qemu, to its end. */
static void serve(int fd)
{
	static session l;

	memset(&l, 0, sizeof l);
	l.fd = fd;
	if (greet(&l) != 0) {
		say("qemu went before it was greeted", strerror(errno));
		return;
	}
	for (;;) {
		ssize_t got = read(fd, l.in + l.have, sizeof l.in - l.have);
		size_t  at = 0u;

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			return;
		l.have += (size_t)got;
		for (;;) {
			/* The hello always has a 32-bit id; after it, as agreed. */
			size_t   header = l.ids64 ? 16u : 12u;
			uint32_t type;
			uint32_t length;
			uint64_t id;

			if (l.have - at < 12u)
				break;
			type = get32(l.in + at);
			if (type == REDIR_HELLO)
				header = 12u;
			if (l.have - at < header)
				break;
			length = get32(l.in + at + 4);
			id = get32(l.in + at + 8);
			if (header == 16u)
				id |= (uint64_t)get32(l.in + at + 12) << 32;
			if (length > sizeof l.in - header) {
				say("a packet too big for the device", NULL);
				return;
			}
			if (l.have - at < header + length)
				break;
			packet(&l, type, id, l.in + at + header, length);
			at += header + length;
		}
		memmove(l.in, l.in + at, l.have - at);
		l.have -= at;
	}
}

int hull_modem_device(const char *path)
{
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
	return 0;
}
