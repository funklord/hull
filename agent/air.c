/*
 * air.c -- a vm's WiFi radios on an air of the core's; see air.h.
 *
 * mac80211_hwsim, once something registers as its medium (HWSIM_CMD_REGISTER
 * over generic netlink), hands every frame its radios send to it rather
 * than to its other radios, and takes back what each radio is to hear,
 * with the signal it hears it at (HWSIM_CMD_FRAME). wmediumd is such a
 * medium within one kernel; this one spans machines: a frame goes to this
 * machine's other radios and onto the air NIC, a broadcast on the core's
 * segment air-NAME, and every agent there gives it to its own radios. What
 * a radio hears from another is the core's table, sent to each machine as
 * an air frame of its own and kept until the next; below HULL_AIR_FLOOR it
 * hears nothing, as out of range.
 *
 * A frame sent is told back to hwsim as acknowledged where something on
 * the air could hear it: a broadcast always, a frame to one address where
 * that address is a radio this agent has heard of, here or from the air,
 * at a signal above the floor. A station whose access point has gone out
 * of range so sees its frames go unanswered, as on a real link. A radio is
 * known by hwsim's address for it and by each it transmits as, the 802.11
 * header's second: an interface given another MAC, a station scanning by
 * random ones, a second BSS.
 *
 * Each frame takes air time, worked out here from its length and the rate
 * hwsim sent it at, and the core's segment holds it for that time after
 * what its channel already carries (core/segment.c, air_medium): its status
 * is told hwsim only when the core says it has gone, so a radio sends no
 * faster than its channel carries, shared with every radio on it.
 *
 * An emulated phone's Android has hwsim radios too, whose medium is outside
 * it: the emulator carries the same messages, so engine/phone_radio.c runs
 * this on the host for it, a socket in place of each of generic netlink and
 * the NIC (hull_air_open_at). Its radios are not made here: each is met as
 * it first sends.
 */

#define _GNU_SOURCE

#include "air.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/genetlink.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* mac80211_hwsim.h's numbers, which no header of the kernel's exports. */
enum {
	HWSIM_CMD_REGISTER = 1,
	HWSIM_CMD_FRAME = 2,
	HWSIM_CMD_TX_INFO_FRAME = 3,
	HWSIM_CMD_NEW_RADIO = 4,
};
enum {
	HWSIM_ATTR_ADDR_RECEIVER = 1,
	HWSIM_ATTR_ADDR_TRANSMITTER = 2,
	HWSIM_ATTR_FRAME = 3,
	HWSIM_ATTR_FLAGS = 4,
	HWSIM_ATTR_RX_RATE = 5,
	HWSIM_ATTR_SIGNAL = 6,
	HWSIM_ATTR_TX_INFO = 7,
	HWSIM_ATTR_COOKIE = 8,
	HWSIM_ATTR_FREQ = 19,
	HWSIM_ATTR_TX_INFO_FLAGS = 21,
	HWSIM_ATTR_PERM_ADDR = 22,
};
/* enum hwsim_tx_rate_flags, mac80211's rate control flags. */
#define HWSIM_TX_RC_MCS       (1u << 3)
#define HWSIM_TX_RC_40_MHZ    (1u << 5)
#define HWSIM_TX_RC_SHORT_GI  (1u << 7)
#define HWSIM_TX_RC_VHT_MCS   (1u << 8)
#define HWSIM_TX_RC_80_MHZ    (1u << 9)
#define HWSIM_TX_RC_160_MHZ   (1u << 10)
#define HWSIM_TX_CTL_NO_ACK 2u
#define HWSIM_TX_STAT_ACK   4u

/* netlink's alignment, written unsigned: its own macros mix in an int. */
#define ALIGN4(n) (((size_t)(n) + 3u) & ~(size_t)3u)
#define NL_HEAD   ALIGN4(sizeof(struct nlmsghdr))
#define GENL_HEAD ALIGN4(sizeof(struct genlmsghdr))
#define ATTR_HEAD ALIGN4(sizeof(struct nlattr))

#define MAX_RADIOS 8u
#define MAX_HEARD  256u      /* addresses heard of on the air */
#define HEARD_PER_NIC 16u    /* of them, one machine's: past it, its own oldest goes */
#define MAX_OWN    16u       /* addresses this machine's radios have sent by */
#define MAX_TABLE  64u       /* what the core's table names */
#define MAX_80211  2400u     /* hwsim's IEEE80211_MAX_DATA_LEN and headers */
#define MAX_PENDING 256u     /* frames whose status waits on their air time */
#define MAX_INFO    32u      /* hwsim's tx info: four rates of two bytes */
#define PENDING_NS  300000000ull   /* a frame the core never told of, then told as aired */

typedef struct {
	unsigned char address[6];   /* its own, which hwsim names it by given one */
} radio;

/* An entry of the core's table: what this machine's radios hear from a
 * radio of the machine whose air NIC is `nic`, `index` 255 for all. */
typedef struct {
	unsigned char nic[6];
	unsigned      index;
	int           signal;
} heard_at;

static int           radio_fd = -1;  /* generic netlink, hwsim's family */
static int           nic_fd = -1;    /* a packet socket on the air NIC */
static int           family;
static int           nic_index;
static int           phone;          /* the radios are an emulated phone's, by a socket */
static unsigned char nic_address[6];
static radio         radios[MAX_RADIOS];
static unsigned      radio_count;
/* An address of another machine's radio, where on the air it was last
 * heard, and when, in frames heard: the one longest silent gives way. */
static struct {
	unsigned char address[6];
	unsigned char nic[6];
	unsigned      index;
	uint64_t      last;
} heard[MAX_HEARD];
static unsigned      heard_count;
static uint64_t      heard_frames;
static int           heard_full_said;
/* The addresses this machine's own radios have sent by, hwsim's aside. */
static struct {
	unsigned char address[6];
	uint64_t      last;
} own[MAX_OWN];
static unsigned      own_count;
static uint64_t      own_frames;
static heard_at      table[MAX_TABLE];
static unsigned      table_count;
static uint32_t      sequence = 1u;
/* A frame sent, its status kept for hwsim until the core says it aired. */
static struct {
	int           used;
	uint32_t      ticket;
	uint64_t      at;          /* when it was sent, ns */
	unsigned char from[6];
	unsigned char cookie[8];
	uint32_t      flags;       /* the status, acknowledged or not, if it airs */
	unsigned char info[MAX_INFO];
	size_t        info_length;
} pending[MAX_PENDING];
static uint32_t      next_ticket = 1u;
static int           pending_full_said;

/* A line costs some 5 ms, on a console that is a serial port, and what is
 * said here may come with each frame: the first, second, fourth, eighth of
 * a kind is said, `what` being one literal at each place. */
static void say(const char *what, const char *detail)
{
	static struct {
		const char *what;
		uint64_t    times;
	}        kinds[16];
	unsigned k = 0u;

	while (k < 15u && kinds[k].what != NULL && kinds[k].what != what)
		k++;
	kinds[k].what = what;
	kinds[k].times++;
	if ((kinds[k].times & (kinds[k].times - 1u)) != 0u)
		return;
	if (kinds[k].times == 1u)
		fprintf(stderr, "hull-agent: air: %s: %s\n", what, detail);
	else
		fprintf(stderr, "hull-agent: air: %s: %s (%llu times by now)\n", what, detail,
		        (unsigned long long)kinds[k].times);
}

/* --- generic netlink ---------------------------------------------------- */

typedef struct {
	unsigned char bytes[4096];
	size_t        length;
} message;

static void begin(message *m, uint16_t type, uint8_t command, uint16_t flags)
{
	struct nlmsghdr   *h = (struct nlmsghdr *)m->bytes;
	struct genlmsghdr *g = (struct genlmsghdr *)(m->bytes + NL_HEAD);

	memset(m->bytes, 0, NL_HEAD + GENL_HEAD);
	h->nlmsg_type  = type;
	h->nlmsg_flags = (uint16_t)(NLM_F_REQUEST | flags);
	h->nlmsg_seq   = sequence++;
	g->cmd         = command;
	g->version     = 1;
	m->length      = NL_HEAD + GENL_HEAD;
}

/* An attribute, 0 where it fits, -1 where it does not. */
static int put(message *m, uint16_t type, const void *value, size_t n)
{
	struct nlattr *a = (struct nlattr *)(m->bytes + m->length);
	size_t         whole = ALIGN4(ATTR_HEAD + n);

	if (m->length + whole > sizeof m->bytes)
		return -1;
	memset(a, 0, whole);
	a->nla_type = type;
	a->nla_len  = (uint16_t)(ATTR_HEAD + n);
	if (n != 0u)
		memcpy((unsigned char *)a + ATTR_HEAD, value, n);
	m->length += whole;
	return 0;
}

static int put_u32(message *m, uint16_t type, uint32_t value)
{
	return put(m, type, &value, sizeof value);
}

static int send_message(message *m)
{
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };

	((struct nlmsghdr *)m->bytes)->nlmsg_len = (uint32_t)m->length;
	if (phone)
		return send(radio_fd, m->bytes, m->length, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)m->length ? 0 : -1;
	return sendto(radio_fd, m->bytes, m->length, 0, (struct sockaddr *)&kernel, sizeof kernel) ==
	       (ssize_t)m->length ? 0 : -1;
}

/* The kernel's answer to what was asked with NLM_F_ACK: 0, or -errno. A
 * reply that is not the ack, the family's id among them, goes to `reply`. */
static int answer(message *reply)
{
	for (int tries = 0; tries < 8; tries++) {
		unsigned char bytes[8192];
		ssize_t       got = recv(radio_fd, bytes, sizeof bytes, 0);

		if (got < (ssize_t)NL_HEAD)
			return got < 0 ? -errno : -EPROTO;
		for (size_t at = 0u; at + NL_HEAD <= (size_t)got;) {
			const struct nlmsghdr *h = (const struct nlmsghdr *)(bytes + at);

			if (h->nlmsg_len < NL_HEAD || at + h->nlmsg_len > (size_t)got)
				break;
			at += ALIGN4(h->nlmsg_len);
			if (h->nlmsg_type == NLMSG_ERROR) {
				const struct nlmsgerr *e = (const struct nlmsgerr *)((const unsigned char *)h + NL_HEAD);

				return e->error;
			}
			if (reply != NULL && h->nlmsg_len <= sizeof reply->bytes) {
				memcpy(reply->bytes, h, h->nlmsg_len);
				reply->length = h->nlmsg_len;
			}
		}
	}
	return -EPROTO;
}

/* Whether what hwsim refused was a frame for a radio that is off, or on
 * another channel than the frame's: EINVAL to both, and an air carries
 * every channel's frames to every machine, so it is no news. */
static int off_channel(const struct nlmsghdr *h, const struct nlmsgerr *e)
{
	size_t whole = NL_HEAD + sizeof(struct nlmsgerr) + GENL_HEAD;

	return e->error == -EINVAL && h->nlmsg_len >= whole && e->msg.nlmsg_type == (uint16_t)family &&
	       ((const struct genlmsghdr *)((const unsigned char *)&e->msg + NL_HEAD))->cmd == HWSIM_CMD_FRAME;
}

/* Attribute `type` of a message's generic body, its value and length. */
static const unsigned char *attribute(const unsigned char *bytes, size_t length, uint16_t type,
                                      size_t *n)
{
	size_t at = NL_HEAD + GENL_HEAD;

	while (at + ATTR_HEAD <= length) {
		const struct nlattr *a = (const struct nlattr *)(bytes + at);

		if (a->nla_len < ATTR_HEAD || at + a->nla_len > length)
			return NULL;
		if ((a->nla_type & NLA_TYPE_MASK) == type) {
			*n = a->nla_len - ATTR_HEAD;
			return bytes + at + ATTR_HEAD;
		}
		at += ALIGN4(a->nla_len);
	}
	return NULL;
}

static int family_of(const char *name)
{
	message m;
	message reply = { .length = 0u };
	size_t  n;
	const unsigned char *id;

	begin(&m, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, NLM_F_ACK);
	if (put(&m, CTRL_ATTR_FAMILY_NAME, name, strlen(name) + 1u) != 0 || send_message(&m) != 0 ||
	    answer(&reply) != 0 || reply.length == 0u ||
	    (id = attribute(reply.bytes, reply.length, CTRL_ATTR_FAMILY_ID, &n)) == NULL || n < 2u)
		return -1;
	return *(const uint16_t *)id;
}

/* --- the radios ---------------------------------------------------------- */

void hull_air_radio_address(const unsigned char nic[6], unsigned index, unsigned char out[6])
{
	out[0] = 0x02;
	out[1] = nic[3];
	out[2] = nic[4];
	out[3] = nic[5];
	out[4] = (unsigned char)index;
	out[5] = 0x00;
}

/* The radio of this machine's with hwsim's `address`, or NULL. */
static const radio *ours(const unsigned char address[6])
{
	for (unsigned i = 0u; i < radio_count; i++)
		if (memcmp(radios[i].address, address, 6u) == 0)
			return &radios[i];
	return NULL;
}

/* What this machine's radios hear from radio `index` of the machine whose
 * NIC is `nic`, by the core's table, HULL_AIR_NEAR where it names none. */
static int signal_from(const unsigned char nic[6], unsigned index)
{
	int found = HULL_AIR_NEAR;

	for (unsigned i = 0u; i < table_count; i++)
		if (memcmp(table[i].nic, nic, 6u) == 0) {
			if (table[i].index == index)
				return table[i].signal;
			if (table[i].index == 255u)
				found = table[i].signal;
		}
	return found;
}

/* A frame to one radio of this machine's, heard at `signal`. */
static void deliver(const radio *to, const unsigned char *frame, size_t n, int signal, uint32_t freq)
{
	message m;

	if (signal < HULL_AIR_FLOOR)
		return;
	begin(&m, (uint16_t)family, HWSIM_CMD_FRAME, 0u);
	if (put(&m, HWSIM_ATTR_ADDR_RECEIVER, to->address, 6u) != 0 ||
	    put(&m, HWSIM_ATTR_FRAME, frame, n) != 0 || put_u32(&m, HWSIM_ATTR_RX_RATE, 0u) != 0 ||
	    put_u32(&m, HWSIM_ATTR_SIGNAL, (uint32_t)signal) != 0 ||
	    (freq != 0u && put_u32(&m, HWSIM_ATTR_FREQ, freq) != 0) || send_message(&m) != 0)
		say("a frame could not be given to a radio", strerror(errno));
}

/* An 802.11 frame's transmitter, its second address, or NULL where it has
 * none -- an ACK, a CTS and a control wrapper have no such field -- or a
 * group's, which names no radio. */
static const unsigned char *transmitter(const unsigned char *frame, size_t n)
{
	unsigned type;
	unsigned subtype;

	if (n < 16u)
		return NULL;
	type    = frame[0] >> 2 & 3u;
	subtype = frame[0] >> 4;
	if ((type == 1u && (subtype == 7u || subtype == 12u || subtype == 13u)) || (frame[10] & 0x01u))
		return NULL;
	return frame + 10;
}

/* `address` heard from radio `index` of the machine whose NIC is `nic`, a
 * frame just now: kept, or its place on the air brought up to date. A
 * machine naming more than HEARD_PER_NIC loses its own oldest, so one
 * sending by ever new addresses pushes nobody else's out; with every place
 * taken the one longest silent goes, to be learned again as it next sends. */
static void hear(const unsigned char address[6], const unsigned char nic[6], unsigned index)
{
	unsigned oldest = 0u;
	unsigned its_oldest = 0u;
	unsigned its = 0u;
	unsigned k;

	for (k = 0u; k < heard_count && memcmp(heard[k].address, address, 6u) != 0; k++) {
		if (heard[k].last < heard[oldest].last)
			oldest = k;
		if (memcmp(heard[k].nic, nic, 6u) == 0) {
			if (its == 0u || heard[k].last < heard[its_oldest].last)
				its_oldest = k;
			its++;
		}
	}
	if (k == heard_count) {
		if (its >= HEARD_PER_NIC) {
			k = its_oldest;
		} else if (heard_count < MAX_HEARD) {
			heard_count++;
		} else {
			k = oldest;
			if (!heard_full_said)
				say("more addresses on the air than are kept", "the longest silent give way, frames "
				    "to them unacknowledged until they next send");
			heard_full_said = 1;
		}
		memcpy(heard[k].address, address, 6u);
	}
	memcpy(heard[k].nic, nic, 6u);
	heard[k].index = index;
	heard[k].last  = ++heard_frames;
}

/* `address` as one this machine's radios send by. */
static void sent_as(const unsigned char address[6])
{
	unsigned oldest = 0u;
	unsigned k;

	for (k = 0u; k < own_count && memcmp(own[k].address, address, 6u) != 0; k++)
		if (own[k].last < own[oldest].last)
			oldest = k;
	if (k == own_count) {
		if (own_count < MAX_OWN)
			own_count++;
		else
			k = oldest;
		memcpy(own[k].address, address, 6u);
	}
	own[k].last = ++own_frames;
}

/* What a radio sending by `address` is heard at here: this machine's own a
 * room apart, one heard of on the air as the core's table says, the link
 * taken as the same both ways, and one never heard of below the floor. */
static int signal_of(const unsigned char address[6])
{
	if (ours(address) != NULL)
		return HULL_AIR_NEAR;
	for (unsigned i = 0u; i < own_count; i++)
		if (memcmp(own[i].address, address, 6u) == 0)
			return HULL_AIR_NEAR;
	for (unsigned i = 0u; i < heard_count; i++)
		if (memcmp(heard[i].address, address, 6u) == 0)
			return signal_from(heard[i].nic, heard[i].index);
	return HULL_AIR_FLOOR - 1;
}

/* Whether a frame to `to` (its 802.11 first address) is heard by anybody:
 * a group address always. */
static int heard_by_one(const unsigned char to[6])
{
	return (to[0] & 0x01u) || signal_of(to) >= HULL_AIR_FLOOR;
}

void hull_air_room(int fd)
{
	int room = HULL_AIR_ROOM;

	/* Past net.core.rmem_max, which the agent, being root, may go. */
	if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &room, sizeof room) != 0)
		say("the air's socket keeps the kernel's own room", strerror(errno));
}

/* Frames the kernel dropped at the air's socket, unread: said as the first
 * are and then by the thousand. Reading the count clears it. */
static void drops_said(uint64_t now)
{
	static uint64_t           asked;
	static unsigned long long total;
	struct tpacket_stats      stats = { 0 };
	socklen_t                 size = sizeof stats;
	unsigned long long        before = total;
	char                      detail[64];

	if (now - asked < 1000000000u)
		return;
	asked = now;
	if (getsockopt(nic_fd, SOL_PACKET, PACKET_STATISTICS, &stats, &size) != 0 || stats.tp_drops == 0u)
		return;
	total += stats.tp_drops;
	if (before == 0u || before / 1000u != total / 1000u) {
		snprintf(detail, sizeof detail, "%llu so far, the agent too slow to read them", total);
		say("frames on the air are lost before this machine's radios", detail);
	}
}

/* An air that could not be opened is none: nothing of it polled. */
static int shut(void)
{
	if (radio_fd >= 0)
		close(radio_fd);
	if (nic_fd >= 0)
		close(nic_fd);
	radio_fd = nic_fd = -1;
	radio_count = 0u;
	return -1;
}

int hull_air_open(const char *nic, unsigned count, char *why, size_t cap)
{
	struct sockaddr_nl  local = { .nl_family = AF_NETLINK };
	struct sockaddr_ll  link = { .sll_family = AF_PACKET };
	struct ifreq        request;
	DIR                *list;
	struct dirent      *entry;
	unsigned            bytes[6];
	char                name[IF_NAMESIZE] = "";
	message             m;
	int                 control;
	int                 got = 0;

	if (count == 0u || count > MAX_RADIOS) {
		snprintf(why, cap, "a machine has 1 to %u radios", MAX_RADIOS);
		return -1;
	}
	if (sscanf(nic, "%2x:%2x:%2x:%2x:%2x:%2x", &bytes[0], &bytes[1], &bytes[2], &bytes[3], &bytes[4],
	           &bytes[5]) != 6) {
		snprintf(why, cap, "%s is not a NIC's address", nic);
		return -1;
	}
	for (int i = 0; i < 6; i++)
		nic_address[i] = (unsigned char)bytes[i];
	/* The NIC the engine put on the air, by its address. */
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
	if (name[0] == '\0' || (nic_index = (int)if_nametoindex(name)) == 0) {
		snprintf(why, cap, "no NIC has the air's address %s", nic);
		return -1;
	}
	control = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	memset(&request, 0, sizeof request);
	snprintf(request.ifr_name, sizeof request.ifr_name, "%s", name);
	/* A whole 802.11 frame and the air's 34 bytes before it, which
	 * Ethernet's 1500 would not carry: data frames of 1500 lost. */
	request.ifr_mtu = (int)HULL_AIR_HEAD + (int)MAX_80211;
	if (control >= 0 && ioctl(control, SIOCSIFMTU, &request) != 0)
		say("the air's NIC keeps its MTU, so frames past 1480 bytes are lost", strerror(errno));
	if (control < 0 || ioctl(control, SIOCGIFFLAGS, &request) != 0 ||
	    (request.ifr_flags |= IFF_UP, ioctl(control, SIOCSIFFLAGS, &request)) != 0) {
		snprintf(why, cap, "the air's NIC %s cannot be brought up: %s", name, strerror(errno));
		if (control >= 0)
			close(control);
		return -1;
	}
	close(control);
	nic_fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(HULL_AIR_ETHERTYPE));
	link.sll_protocol = htons(HULL_AIR_ETHERTYPE);
	link.sll_ifindex  = nic_index;
	if (nic_fd < 0 || bind(nic_fd, (struct sockaddr *)&link, sizeof link) != 0) {
		snprintf(why, cap, "a packet socket on %s: %s", name, strerror(errno));
		return shut();
	}
	hull_air_room(nic_fd);
	radio_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (radio_fd < 0 || bind(radio_fd, (struct sockaddr *)&local, sizeof local) != 0 ||
	    (family = family_of("MAC80211_HWSIM")) < 0) {
		snprintf(why, cap, "mac80211_hwsim answers no generic netlink: is it loaded?");
		return shut();
	}
	hull_air_room(radio_fd);
	for (unsigned i = 0u; i < count; i++) {
		unsigned char address[6];

		hull_air_radio_address(nic_address, i, address);
		begin(&m, (uint16_t)family, HWSIM_CMD_NEW_RADIO, NLM_F_ACK);
		if (put(&m, HWSIM_ATTR_PERM_ADDR, address, 6u) != 0 || send_message(&m) != 0)
			got = -errno;
		else
			got = answer(NULL);
		if (got < 0) {
			snprintf(why, cap, "hwsim made no radio %u: %s", i, strerror(-got));
			return shut();
		}
		/* hwsim names a radio given an address by that address, to its
		 * medium too; only one it made up has the 0x40 bit added. */
		memcpy(radios[radio_count++].address, address, 6u);
	}
	begin(&m, (uint16_t)family, HWSIM_CMD_REGISTER, NLM_F_ACK);
	got = send_message(&m) != 0 ? -errno : answer(NULL);
	if (got != 0) {
		snprintf(why, cap, "hwsim took no medium: %s", strerror(-got));
		return shut();
	}
	(void)fcntl(radio_fd, F_SETFL, fcntl(radio_fd, F_GETFL) | O_NONBLOCK);
	return 0;
}

void hull_air_open_at(int host, int nic, const unsigned char mac[6])
{
	memcpy(nic_address, mac, 6u);
	radio_fd = host;
	nic_fd = nic;
	phone = 1;
}

int hull_air_radio_fd(void)
{
	return radio_fd;
}

int hull_air_nic_fd(void)
{
	return nic_fd;
}

static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* OFDM's time for `bytes` at `kbps`: its preamble, then 4 us symbols of
 * the service field, the bytes and the tail. */
static unsigned ofdm_us(size_t bytes, unsigned kbps, unsigned preamble)
{
	uint64_t bits = 16u + 8u * (uint64_t)bytes + 6u;
	uint64_t per  = (uint64_t)kbps * 4u;    /* bits a symbol, times 1000 */

	return preamble + 4u * (unsigned)((bits * 1000u + per - 1u) / per);
}

/*
 * The air time a frame of `bytes` takes, in us, by the first rate hwsim
 * would send it at (its tx info, `idx` and the rate's flags): the wait
 * for the channel first, DIFS and half the least contention window, then
 * the frame and its FCS, then, where it is to one radio, SIFS and the
 * acknowledgement. HT's and VHT's rates for one stream at 20 MHz, scaled
 * by the streams, the width and a short guard; a legacy rate from hwsim's
 * table, whose 5 GHz band starts at 6 Mbit/s. As wmediumd works it out,
 * without retries, which the medium does not make.
 */
unsigned hull_air_time_us(size_t bytes, uint32_t freq, int idx, unsigned rate_flags, int unicast)
{
	static const unsigned legacy[12] = { 1000, 2000, 5500, 11000, 6000, 9000,
	                                     12000, 18000, 24000, 36000, 48000, 54000 };
	static const unsigned mcs[10] = { 6500, 13000, 19500, 26000, 39000, 52000, 58500, 65000, 78000, 86700 };
	unsigned kbps;
	unsigned us;
	unsigned ack_kbps;

	bytes += 4u;
	if (rate_flags & (HWSIM_TX_RC_MCS | HWSIM_TX_RC_VHT_MCS)) {
		unsigned index   = idx < 0 ? 0u : (unsigned)idx;
		unsigned streams = rate_flags & HWSIM_TX_RC_VHT_MCS ? (index >> 4) + 1u : index / 8u + 1u;
		unsigned m       = rate_flags & HWSIM_TX_RC_VHT_MCS ? index & 15u : index % 8u;

		kbps = mcs[m < 10u ? m : 9u] * (streams > 4u ? 4u : streams);
		if (rate_flags & HWSIM_TX_RC_160_MHZ)
			kbps = kbps * 9u;
		else if (rate_flags & HWSIM_TX_RC_80_MHZ)
			kbps = kbps * 9u / 2u;
		else if (rate_flags & HWSIM_TX_RC_40_MHZ)
			kbps = kbps * 27u / 13u;
		if (rate_flags & HWSIM_TX_RC_SHORT_GI)
			kbps = kbps * 10u / 9u;
		us = 34u + 67u + ofdm_us(bytes, kbps, 32u + 4u * streams);
		ack_kbps = 24000u;
	} else {
		unsigned index = idx < 0 ? 0u : (unsigned)idx;

		if (freq >= 3000u)
			index += 4u;
		kbps = legacy[index < 12u ? index : 11u];
		if (index < 4u) {
			/* DSSS: a long preamble and a slot of 20 us. */
			us = 50u + 310u + 192u + (unsigned)(((uint64_t)bytes * 8000u + kbps - 1u) / kbps);
			return unicast ? us + 10u + 192u + 112u : us;
		}
		us = 34u + 67u + ofdm_us(bytes, kbps, 20u);
		ack_kbps = kbps < 24000u ? (kbps >= 12000u ? 12000u : 6000u) : 24000u;
	}
	return unicast ? us + 16u + ofdm_us(14u, ack_kbps, 20u) : us;
}

/* A frame's status told hwsim: acknowledged where it aired and would be. */
static void tell_status(unsigned k, int aired)
{
	message  m;
	uint32_t flags = pending[k].flags;

	if (!aired)
		flags &= ~HWSIM_TX_STAT_ACK;
	pending[k].used = 0;
	/* What was acknowledged was so at the first try of the first rate, as
	 * nothing here is sent twice. The kernel's own list, handed back as it
	 * came, says that each rate before the last was tried its count of
	 * times in vain, and its rate control believes it. */
	if (flags & HWSIM_TX_STAT_ACK)
		for (size_t r = 0u, first = 1u; r + 2u <= pending[k].info_length; r += 2u) {
			if (first && (signed char)pending[k].info[r] >= 0 && pending[k].info[r + 1u] != 0u) {
				pending[k].info[r + 1u] = 1u;
				first = 0u;
			} else {
				pending[k].info[r]      = 0xffu;
				pending[k].info[r + 1u] = 0u;
			}
		}
	begin(&m, (uint16_t)family, HWSIM_CMD_TX_INFO_FRAME, 0u);
	if (put(&m, HWSIM_ATTR_ADDR_TRANSMITTER, pending[k].from, 6u) != 0 || put_u32(&m, HWSIM_ATTR_FLAGS, flags) != 0 ||
	    put_u32(&m, HWSIM_ATTR_SIGNAL, (uint32_t)HULL_AIR_NEAR) != 0 ||
	    put(&m, HWSIM_ATTR_TX_INFO, pending[k].info, pending[k].info_length) != 0 ||
	    put(&m, HWSIM_ATTR_COOKIE, pending[k].cookie, 8u) != 0 || send_message(&m) != 0)
		say("a frame's status could not be told", strerror(errno));
}

/* Frames the core has not told of in PENDING_NS, told as if they had
 * aired: the core's notice lost where the sender's port was too full to
 * take it, the frame itself most likely gone. Past what a frame waits
 * behind 100 ms of its sender's own, in turn with two stations more, and
 * short enough that a station's TCP is not held up for long by a lost
 * notice. */
static void pending_expire(uint64_t now)
{
	static unsigned long long late_total;
	unsigned                  late = 0u;

	for (unsigned k = 0u; k < MAX_PENDING; k++)
		if (pending[k].used && now - pending[k].at > PENDING_NS) {
			tell_status(k, 1);
			late++;
		}
	if (late != 0u && (late_total == 0u || (late_total + late) / 1000u != late_total / 1000u)) {
		char detail[96];

		snprintf(detail, sizeof detail, "%llu so far, told hwsim as if they had aired",
		         late_total + late);
		say("frames the core never said had aired", detail);
	}
	late_total += late;
}

/* A slot for a frame whose status waits: a free one, or the oldest's,
 * whose status is told at once as if it had aired. */
static unsigned pending_slot(void)
{
	unsigned oldest = 0u;

	for (unsigned k = 0u; k < MAX_PENDING; k++) {
		if (!pending[k].used)
			return k;
		if (pending[k].at < pending[oldest].at)
			oldest = k;
	}
	if (!pending_full_said) {
		say("frames waiting on their air time", "past 256, the oldest's status told at once; said once");
		pending_full_said = 1;
	}
	tell_status(oldest, 1);
	return oldest;
}

/*
 * Whether a frame asks its receiver for a block ack session (ADDBA), as
 * 802.11n senders do before they aggregate. hwsim sends no aggregate: each
 * frame of the session comes here alone, and its status cannot say that it
 * was one of several. mac80211's rate control counts no frame of a session
 * without that, so a sender stayed at whatever rate it had as the session
 * began, 1 Mbit/s most often: 0.9 Mbit/s over a perfect link that carries
 * 19 without a session (2027-01-01). Where management frames are protected
 * it is encrypted, and goes on the air as it came: nobody here could answer
 * it, and one left unanswered stops its sender's queue for a second.
 */
static int asks_block_ack(const unsigned char *frame, size_t n)
{
	return n >= 33u && frame[0] == 0xd0u && !(frame[1] & 0x40u) && !(frame[4] & 0x01u) &&
	       frame[24] == 3u && frame[25] == 0u;
}

/* And the answer a receiver that has none to give sends: declined. */
static void decline_block_ack(const radio *to, const unsigned char *frame, int signal, uint32_t freq)
{
	static unsigned number;
	unsigned char   f[33] = { 0xd0 };

	memcpy(f + 4, frame + 10, 6u);
	memcpy(f + 10, frame + 4, 6u);
	memcpy(f + 16, frame + 16, 6u);
	number = (number + 1u) & 0xfffu;
	f[22] = (unsigned char)(number << 4 & 0xffu);
	f[23] = (unsigned char)(number >> 4);
	f[24] = 3u;
	f[25] = 1u;
	f[26] = frame[26];                      /* its dialog */
	f[27] = 37u;                            /* request declined */
	memcpy(f + 29, frame + 27, 4u);         /* its parameters and timeout */
	deliver(to, f, sizeof f, signal, freq);
}

/* One frame a radio of this machine's sent: given to the others here,
 * and onto the air with its air time, its status kept until the core
 * says it has aired. */
static void sent(const unsigned char *bytes, size_t length)
{
	const unsigned char *from;
	const unsigned char *frame;
	const unsigned char *flags_at;
	const unsigned char *info;
	const unsigned char *info_flags;
	const unsigned char *cookie;
	const unsigned char *freq_at;
	size_t               n_from, n_frame, n_flags, n_info, n_cookie, n_freq, n_info_flags = 0u;
	uint32_t             flags;
	uint32_t             freq = 0u;
	uint32_t             us;
	unsigned             index;
	unsigned             k;
	unsigned             rate_flags = 0u;
	int                  idx = -1;
	unsigned char        out[HULL_AIR_HEAD + MAX_80211];
	const unsigned char *as;
	const radio         *sender;
	uint64_t             now = now_ns();

	if ((from = attribute(bytes, length, HWSIM_ATTR_ADDR_TRANSMITTER, &n_from)) == NULL || n_from != 6u ||
	    (frame = attribute(bytes, length, HWSIM_ATTR_FRAME, &n_frame)) == NULL || n_frame < 10u ||
	    n_frame > MAX_80211 ||
	    (flags_at = attribute(bytes, length, HWSIM_ATTR_FLAGS, &n_flags)) == NULL || n_flags != 4u ||
	    (info = attribute(bytes, length, HWSIM_ATTR_TX_INFO, &n_info)) == NULL || n_info > MAX_INFO ||
	    (cookie = attribute(bytes, length, HWSIM_ATTR_COOKIE, &n_cookie)) == NULL || n_cookie != 8u)
		return;
	if (phone && ours(from) == NULL && radio_count < MAX_RADIOS) {
		char address[18];

		memcpy(radios[radio_count++].address, from, 6u);
		snprintf(address, sizeof address, "%02x:%02x:%02x:%02x:%02x:%02x", from[0], from[1], from[2], from[3],
		         from[4], from[5]);
		say("a radio of the phone's", address);
	}
	if ((sender = ours(from)) == NULL)
		return;
	memcpy(&flags, flags_at, 4u);
	if ((freq_at = attribute(bytes, length, HWSIM_ATTR_FREQ, &n_freq)) != NULL && n_freq == 4u)
		memcpy(&freq, freq_at, 4u);
	/* The first rate tried: struct hwsim_tx_rate { s8 idx; u8 count; },
	 * and its flags, struct hwsim_tx_rate_flag { s8 idx; u16 flags; }. */
	for (size_t r = 0u; r + 2u <= n_info && idx < 0; r += 2u)
		if ((signed char)info[r] >= 0 && info[r + 1] != 0u) {
			idx = (signed char)info[r];
			info_flags = attribute(bytes, length, HWSIM_ATTR_TX_INFO_FLAGS, &n_info_flags);
			if (info_flags != NULL && n_info_flags >= r / 2u * 3u + 3u) {
				uint16_t f16;

				memcpy(&f16, info_flags + r / 2u * 3u + 1u, 2u);
				rate_flags = f16;
			}
		}
	index = (unsigned)(sender - radios);
	if ((as = transmitter(frame, n_frame)) != NULL && ours(as) == NULL)
		sent_as(as);
	if (!(flags & HWSIM_TX_CTL_NO_ACK) && heard_by_one(frame + 4))
		flags |= HWSIM_TX_STAT_ACK;
	pending_expire(now);
	k = pending_slot();
	pending[k].used   = 1;
	pending[k].ticket = next_ticket++;
	pending[k].at     = now;
	pending[k].flags  = flags;
	memcpy(pending[k].from, from, 6u);
	memcpy(pending[k].cookie, cookie, 8u);
	memcpy(pending[k].info, info, n_info);
	pending[k].info_length = n_info;
	if ((flags & HWSIM_TX_STAT_ACK) && asks_block_ack(frame, n_frame)) {
		tell_status(k, 1);
		decline_block_ack(sender, frame, signal_of(frame + 4), freq);
		return;
	}
	us = hull_air_time_us(n_frame, freq, idx, rate_flags, !(frame[4] & 0x01u) && !(flags & HWSIM_TX_CTL_NO_ACK));
	/* The machine's own radios hear one another a room apart. */
	for (unsigned i = 0u; i < radio_count; i++)
		if (&radios[i] != sender)
			deliver(&radios[i], frame, n_frame, HULL_AIR_NEAR, freq);
	memset(out, 0xff, 6u);
	memcpy(out + 6, nic_address, 6u);
	out[12] = (unsigned char)(HULL_AIR_ETHERTYPE >> 8);
	out[13] = (unsigned char)(HULL_AIR_ETHERTYPE & 0xffu);
	out[14] = HULL_AIR_FRAME;
	out[15] = (unsigned char)index;
	memcpy(out + 16, from, 6u);
	for (int b = 0; b < 4; b++) {
		out[22 + b] = (unsigned char)(freq >> (24 - 8 * b));
		out[26 + b] = (unsigned char)(us >> (24 - 8 * b));
		out[30 + b] = (unsigned char)(pending[k].ticket >> (24 - 8 * b));
	}
	memcpy(out + HULL_AIR_HEAD, frame, n_frame);
	if (send(nic_fd, out, HULL_AIR_HEAD + n_frame, MSG_DONTWAIT) < 0) {
		if (errno != EAGAIN && errno != ENOBUFS)
			say("a frame could not go on the air", strerror(errno));
		tell_status(k, 0);
	}
}

void hull_air_from_radios(void)
{
	unsigned char bytes[8192];
	ssize_t       got;

	while ((got = recv(radio_fd, bytes, sizeof bytes, MSG_DONTWAIT)) > 0) {
		for (size_t at = 0u; at + NL_HEAD <= (size_t)got;) {
			const struct nlmsghdr   *h = (const struct nlmsghdr *)(bytes + at);
			const struct genlmsghdr *g = (const struct genlmsghdr *)((const unsigned char *)h + NL_HEAD);

			if (h->nlmsg_len < NL_HEAD || at + h->nlmsg_len > (size_t)got)
				break;
			at += ALIGN4(h->nlmsg_len);
			if (h->nlmsg_type == NLMSG_ERROR && h->nlmsg_len >= NL_HEAD + sizeof(struct nlmsgerr)) {
				const struct nlmsgerr *e = (const struct nlmsgerr *)((const unsigned char *)h + NL_HEAD);

				if (e->error != 0 && !off_channel(h, e))
					say("hwsim refused what it was given", strerror(-e->error));
			} else if ((phone || h->nlmsg_type == (uint16_t)family) && h->nlmsg_len >= NL_HEAD + GENL_HEAD &&
			           g->cmd == HWSIM_CMD_FRAME) {
				/* A phone's kernel gives its family a number of its own. */
				family = h->nlmsg_type;
				sent((const unsigned char *)h, h->nlmsg_len);
			}
		}
	}
}

/* The core's table for this machine: entries of nic (6), index (1),
 * signal (1, two's complement), all of them at once. */
static void table_given(const unsigned char *p, size_t n)
{
	table_count = 0u;
	for (size_t at = 0u; at + 8u <= n && table_count < MAX_TABLE; at += 8u) {
		memcpy(table[table_count].nic, p + at, 6u);
		table[table_count].index  = p[at + 6];
		table[table_count].signal = (int)(signed char)p[at + 7];
		table_count++;
	}
}

void hull_air_from_nic(void)
{
	unsigned char      bytes[HULL_AIR_HEAD + MAX_80211 + 64];
	struct sockaddr_ll from;
	socklen_t          size = sizeof from;
	ssize_t            got;

	memset(&from, 0, sizeof from);
	while ((got = recvfrom(nic_fd, bytes, sizeof bytes, MSG_DONTWAIT, (struct sockaddr *)&from, &size)) > 0) {
		size = sizeof from;
		if (from.sll_pkttype == PACKET_OUTGOING || got < 15)
			continue;
		if (bytes[14] == HULL_AIR_SIGNAL) {
			table_given(bytes + 15, (size_t)got - 15u);
		} else if (bytes[14] == HULL_AIR_AIRED && got >= 20 && memcmp(bytes, nic_address, 6u) == 0) {
			uint32_t ticket = (uint32_t)bytes[15] << 24 | (uint32_t)bytes[16] << 16 |
			                  (uint32_t)bytes[17] << 8 | bytes[18];

			for (unsigned k = 0u; k < MAX_PENDING; k++)
				if (pending[k].used && pending[k].ticket == ticket) {
					tell_status(k, bytes[19] != 0u);
					break;
				}
		} else if (bytes[14] == HULL_AIR_FRAME && got > (ssize_t)HULL_AIR_HEAD &&
		           memcmp(bytes + 6, nic_address, 6u) != 0) {
			const unsigned char *as = transmitter(bytes + HULL_AIR_HEAD,
			                                      (size_t)got - HULL_AIR_HEAD);
			uint32_t             freq = (uint32_t)bytes[22] << 24 | (uint32_t)bytes[23] << 16 |
			                            (uint32_t)bytes[24] << 8 | bytes[25];
			int                  signal = signal_from(bytes + 6, bytes[15]);

			/* Who is out there: hwsim's address for the radio, and
			 * the one it sent this frame by. */
			hear(bytes + 16, bytes + 6, bytes[15]);
			if (as != NULL && memcmp(as, bytes + 16, 6u) != 0)
				hear(as, bytes + 6, bytes[15]);
			for (unsigned i = 0u; i < radio_count; i++)
				deliver(&radios[i], bytes + HULL_AIR_HEAD, (size_t)got - HULL_AIR_HEAD, signal, freq);
		}
	}
	pending_expire(now_ns());
	drops_said(now_ns());
}
