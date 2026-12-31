/*
 * wpan.c -- a vm's IEEE 802.15.4 radio on an air of the core's; see wpan.h.
 *
 * mac802154_hwsim has no outside medium, as mac80211_hwsim has: its radios
 * hand each frame to the radios they have an edge to, within one kernel,
 * and its generic netlink sets only radios and edges. So the machine's
 * 802.15.4 radio, wpan0, is one of its two radios, and the other is the
 * air: a monitor interface on it, where the agent reads every frame wpan0
 * sends (with its FCS, which is dropped) and writes every frame heard on
 * the air (without, which the stack adds), and hwsim carries it across
 * their edge as a received frame, at the edge's LQI. Measured on 6.12:
 * a monitor and a node interface on one radio cannot be up together
 * (EBUSY, either order), so the one radio cannot be its own air.
 *
 * On the air a frame is kind 7: page, channel, a byte of 0, the MAC frame.
 * Another machine's is given to wpan0 where its page and channel are this
 * radio's and the core's table says it is heard at HULL_WPAN_FLOOR or
 * better, the edge's LQI set from that signal first. hwsim has no
 * acknowledgement, so a frame asking for one is sent once and taken as
 * delivered, as the stack takes it.
 */

#define _GNU_SOURCE

#include "wpan.h"
#include "air.h"

#include <dirent.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/genetlink.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

/* include/net/nl802154.h's numbers, which no exported header has. */
enum {
	NL802154_CMD_GET_INTERFACE = 5,
	NL802154_CMD_NEW_INTERFACE = 7,
	NL802154_CMD_DEL_INTERFACE = 8,
	NL802154_CMD_SET_CHANNEL = 9,
	NL802154_CMD_SET_PAN_ID = 10,
};
enum {
	NL802154_ATTR_WPAN_PHY = 1,
	NL802154_ATTR_IFINDEX = 3,
	NL802154_ATTR_IFNAME = 4,
	NL802154_ATTR_IFTYPE = 5,
	NL802154_ATTR_PAGE = 7,
	NL802154_ATTR_CHANNEL = 8,
	NL802154_ATTR_PAN_ID = 9,
};
#define NL802154_IFTYPE_NODE    0u
#define NL802154_IFTYPE_MONITOR 1u

/* drivers/net/ieee802154/mac802154_hwsim.h's. */
#define HWSIM_CMD_SET_EDGE     6
#define HWSIM_ATTR_RADIO_ID    1
#define HWSIM_ATTR_RADIO_EDGE  2
#define HWSIM_EDGE_ENDPOINT_ID 1
#define HWSIM_EDGE_LQI         2

#define ALIGN4(n) (((size_t)(n) + 3u) & ~(size_t)3u)
#define NL_HEAD   ALIGN4(sizeof(struct nlmsghdr))
#define GENL_HEAD ALIGN4(sizeof(struct genlmsghdr))
#define ATTR_HEAD ALIGN4(sizeof(struct nlattr))

#define MAX_TABLE   64u
#define MAX_SENDERS 64u
#define MAX_FRAME   127u      /* aMaxPHYPacketSize, the FCS within it */
#define WPAN_HEAD   4u        /* kind, page, channel, 0 */
#define MONITOR     "wpan-air"

typedef struct {
	unsigned char nic[6];
	unsigned      index;
	int           signal;
} heard_at;

static int           netlink_fd = -1;
static int           monitor_fd = -1;
static int           nic_fd = -1;
static int           wpan_family;
static int           hwsim_family = -1;
static unsigned      node_radio, air_radio;   /* hwsim's ids, by phy order */
static unsigned char nic_address[6];
static unsigned      page, channel;
static heard_at      table[MAX_TABLE];
static unsigned      table_count;
static int           edge_lqi = -1;           /* what the edge to wpan0 was last set to */
static uint32_t      sequence = 1u;
/* Who was heard and whether, so a change is said once rather than per frame. */
static struct {
	unsigned char nic[6];
	int           heard;
} senders[MAX_SENDERS];
static unsigned      sender_count;

static void say(const char *what, const char *detail)
{
	fprintf(stderr, "hull-agent: wpan: %s: %s\n", what, detail);
}

static const char *written(const unsigned char a[6], char out[18])
{
	snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
	return out;
}

/* --- generic netlink ---------------------------------------------------- */

typedef struct {
	unsigned char bytes[1024];
	size_t        length;
} message;

static void begin(message *m, int type, unsigned command, unsigned flags)
{
	struct nlmsghdr   *h = (struct nlmsghdr *)m->bytes;
	struct genlmsghdr *g = (struct genlmsghdr *)(m->bytes + NL_HEAD);

	memset(m->bytes, 0, NL_HEAD + GENL_HEAD);
	h->nlmsg_type  = (uint16_t)type;
	h->nlmsg_flags = (uint16_t)(NLM_F_REQUEST | flags);
	h->nlmsg_seq   = sequence++;
	g->cmd         = (uint8_t)command;
	g->version     = 1;
	m->length      = NL_HEAD + GENL_HEAD;
}

static void put(message *m, unsigned type, const void *value, size_t n)
{
	struct nlattr *a = (struct nlattr *)(m->bytes + m->length);
	size_t         whole = ALIGN4(ATTR_HEAD + n);

	if (m->length + whole > sizeof m->bytes)
		return;
	memset(a, 0, whole);
	a->nla_type = (uint16_t)type;
	a->nla_len  = (uint16_t)(ATTR_HEAD + n);
	if (n != 0u)
		memcpy((unsigned char *)a + ATTR_HEAD, value, n);
	m->length += whole;
}

static void put_u32(message *m, unsigned type, uint32_t value)
{
	put(m, type, &value, sizeof value);
}

static void put_u8(message *m, unsigned type, unsigned value)
{
	uint8_t v = (uint8_t)value;

	put(m, type, &v, 1u);
}

/* Attribute `type` among those from `at` to `end` of `bytes`, or NULL. */
static const unsigned char *attribute(const unsigned char *bytes, size_t at, size_t end, unsigned type,
                                      size_t *n)
{
	while (at + ATTR_HEAD <= end) {
		const struct nlattr *a = (const struct nlattr *)(bytes + at);

		if (a->nla_len < ATTR_HEAD || at + a->nla_len > end)
			return NULL;
		if ((a->nla_type & NLA_TYPE_MASK) == type) {
			*n = a->nla_len - ATTR_HEAD;
			return bytes + at + ATTR_HEAD;
		}
		at += ALIGN4(a->nla_len);
	}
	return NULL;
}

/*
 * `m` sent and answered: 0, or -errno. Each message of the answer but the
 * ack is given to `each`, a dump's until its end.
 */
static int ask(message *m, void (*each)(const unsigned char *, size_t, void *), void *context)
{
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };

	((struct nlmsghdr *)m->bytes)->nlmsg_len = (uint32_t)m->length;
	if (sendto(netlink_fd, m->bytes, m->length, 0, (struct sockaddr *)&kernel, sizeof kernel) !=
	    (ssize_t)m->length)
		return -errno;
	for (int tries = 0; tries < 64; tries++) {
		unsigned char bytes[8192];
		ssize_t       got = recv(netlink_fd, bytes, sizeof bytes, 0);

		if (got < (ssize_t)NL_HEAD)
			return got < 0 ? -errno : -EPROTO;
		for (size_t at = 0u; at + NL_HEAD <= (size_t)got;) {
			const struct nlmsghdr *h = (const struct nlmsghdr *)(bytes + at);

			if (h->nlmsg_len < NL_HEAD || at + h->nlmsg_len > (size_t)got)
				break;
			if (h->nlmsg_type == NLMSG_ERROR)
				return ((const struct nlmsgerr *)((const unsigned char *)h + NL_HEAD))->error;
			if (h->nlmsg_type == NLMSG_DONE)
				return 0;
			if (each != NULL)
				each((const unsigned char *)h, h->nlmsg_len, context);
			at += ALIGN4(h->nlmsg_len);
		}
	}
	return -EPROTO;
}

static void family_given(const unsigned char *h, size_t n, void *context)
{
	size_t               length;
	const unsigned char *id = attribute(h, NL_HEAD + GENL_HEAD, n, CTRL_ATTR_FAMILY_ID, &length);

	if (id != NULL && length >= 2u)
		*(int *)context = *(const uint16_t *)id;
}

static int family_of(const char *name)
{
	message m;
	int     id = -1;

	begin(&m, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, NLM_F_ACK);
	put(&m, CTRL_ATTR_FAMILY_NAME, name, strlen(name) + 1u);
	return ask(&m, family_given, &id) == 0 ? id : -1;
}

/* --- the radios ---------------------------------------------------------- */

/* hwsim's interfaces, by phy: the node of the lowest is wpan0. */
typedef struct {
	unsigned count;
	struct {
		uint32_t phy;
		uint32_t ifindex;
		uint32_t type;
		char     name[IF_NAMESIZE];
	} at[8];
} interfaces;

static void interface_given(const unsigned char *h, size_t n, void *context)
{
	interfaces          *list = context;
	size_t               length;
	const unsigned char *phy = attribute(h, NL_HEAD + GENL_HEAD, n, NL802154_ATTR_WPAN_PHY, &length);
	const unsigned char *index = attribute(h, NL_HEAD + GENL_HEAD, n, NL802154_ATTR_IFINDEX, &length);
	const unsigned char *type = attribute(h, NL_HEAD + GENL_HEAD, n, NL802154_ATTR_IFTYPE, &length);
	const unsigned char *name = attribute(h, NL_HEAD + GENL_HEAD, n, NL802154_ATTR_IFNAME, &length);

	if (phy == NULL || index == NULL || type == NULL || name == NULL || list->count == 8u)
		return;
	memcpy(&list->at[list->count].phy, phy, 4u);
	memcpy(&list->at[list->count].ifindex, index, 4u);
	memcpy(&list->at[list->count].type, type, 4u);
	snprintf(list->at[list->count].name, IF_NAMESIZE, "%.*s", (int)(length < IF_NAMESIZE ? length : IF_NAMESIZE - 1u),
	         (const char *)name);
	list->count++;
}

/* The edge from the air's radio to wpan0's carries frames at `lqi`. */
static void set_lqi(unsigned lqi)
{
	message        m;
	struct nlattr *nest;
	size_t         start;
	int            got;
	char           text[80];

	if (hwsim_family < 0 || (int)lqi == edge_lqi)
		return;
	begin(&m, hwsim_family, HWSIM_CMD_SET_EDGE, NLM_F_ACK);
	put_u32(&m, HWSIM_ATTR_RADIO_ID, air_radio);
	start = m.length;
	put(&m, HWSIM_ATTR_RADIO_EDGE | NLA_F_NESTED, NULL, 0u);
	put_u32(&m, HWSIM_EDGE_ENDPOINT_ID, node_radio);
	put_u8(&m, HWSIM_EDGE_LQI, lqi);
	nest          = (struct nlattr *)(m.bytes + start);
	nest->nla_len = (uint16_t)(m.length - start);
	if ((got = ask(&m, NULL, NULL)) != 0) {
		snprintf(text, sizeof text, "hwsim radio %u to %u at %u: %s; frames keep LQI %d", air_radio, node_radio, lqi,
		         strerror(-got), edge_lqi);
		say("an edge's LQI could not be set", text);
		hwsim_family = -1;   /* said once: every frame would fail alike */
		return;
	}
	edge_lqi = (int)lqi;
}

unsigned hull_wpan_lqi(int dbm)
{
	if (dbm <= HULL_WPAN_FLOOR)
		return 0u;
	if (dbm >= -30)
		return 255u;
	return (unsigned)((dbm - HULL_WPAN_FLOOR) * 255 / (-30 - HULL_WPAN_FLOOR));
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

/* Whether a sender is heard has changed, or it is new: said once. */
static void heard_now(const unsigned char nic[6], int heard, int signal)
{
	unsigned i;
	char     a[18];
	char     text[96];

	for (i = 0u; i < sender_count; i++)
		if (memcmp(senders[i].nic, nic, 6u) == 0)
			break;
	if (i == sender_count) {
		if (sender_count == MAX_SENDERS)
			return;
		memcpy(senders[sender_count].nic, nic, 6u);
		senders[sender_count++].heard = -1;
	}
	if (senders[i].heard == heard)
		return;
	senders[i].heard = heard;
	snprintf(text, sizeof text, "%s at %d dBm, %s", written(nic, a), signal,
	         heard ? "given to wpan0" : "below the floor, lost");
	say("frames from", text);
}

void hull_wpan_from_monitor(void)
{
	unsigned char      frame[14 + WPAN_HEAD + MAX_FRAME + 16];
	struct sockaddr_ll from;
	socklen_t          size = sizeof from;
	ssize_t            got;

	while ((got = recvfrom(monitor_fd, frame + 14 + WPAN_HEAD, sizeof frame - 14 - WPAN_HEAD, MSG_DONTWAIT,
	                       (struct sockaddr *)&from, &size)) > 0) {
		size = sizeof from;
		/* What the agent itself wrote, and anything too short to hold
		 * a frame control, a sequence number and the FCS. */
		if (from.sll_pkttype == PACKET_OUTGOING || got < 5)
			continue;
		memset(frame, 0xff, 6u);
		memcpy(frame + 6, nic_address, 6u);
		frame[12] = (unsigned char)(HULL_AIR_ETHERTYPE >> 8);
		frame[13] = (unsigned char)(HULL_AIR_ETHERTYPE & 0xffu);
		frame[14] = HULL_AIR_WPAN;
		frame[15] = (unsigned char)page;
		frame[16] = (unsigned char)channel;
		frame[17] = 0u;
		if (send(nic_fd, frame, 14u + WPAN_HEAD + (size_t)got - 2u, MSG_DONTWAIT) < 0 && errno != EAGAIN &&
		    errno != ENOBUFS)
			say("a frame could not go on the air", strerror(errno));
	}
}

void hull_wpan_from_nic(void)
{
	unsigned char      bytes[2048];
	struct sockaddr_ll from;
	socklen_t          size = sizeof from;
	ssize_t            got;

	while ((got = recvfrom(nic_fd, bytes, sizeof bytes, MSG_DONTWAIT, (struct sockaddr *)&from, &size)) > 0) {
		int signal;

		size = sizeof from;
		if (from.sll_pkttype == PACKET_OUTGOING || got < 15 || memcmp(bytes + 6, nic_address, 6u) == 0)
			continue;
		if (bytes[14] == HULL_AIR_SIGNAL) {
			table_given(bytes + 15, (size_t)got - 15u);
			continue;
		}
		if (bytes[14] != HULL_AIR_WPAN || got < (ssize_t)(14u + WPAN_HEAD + 3u) ||
		    got > (ssize_t)(14u + WPAN_HEAD + MAX_FRAME - 2u))
			continue;
		/* Another channel is not heard at all, as a real radio's. */
		if (bytes[15] != page || bytes[16] != channel)
			continue;
		signal = signal_from(bytes + 6);
		heard_now(bytes + 6, signal >= HULL_WPAN_FLOOR, signal);
		if (signal < HULL_WPAN_FLOOR)
			continue;
		set_lqi(hull_wpan_lqi(signal));
		if (send(monitor_fd, bytes + 14 + WPAN_HEAD, (size_t)got - 14u - WPAN_HEAD, MSG_DONTWAIT) < 0 &&
		    errno != EAGAIN && errno != ENOBUFS)
			say("a frame could not be given to wpan0", strerror(errno));
	}
}

int hull_wpan_monitor_fd(void)
{
	return monitor_fd;
}

int hull_wpan_nic_fd(void)
{
	return nic_fd;
}

/* --- opening it ---------------------------------------------------------- */

static int shut(void)
{
	if (netlink_fd >= 0)
		close(netlink_fd);
	if (monitor_fd >= 0)
		close(monitor_fd);
	if (nic_fd >= 0)
		close(nic_fd);
	netlink_fd = monitor_fd = nic_fd = -1;
	return -1;
}

/* Interface `name` up, 0 or -1. */
static int bring_up(const char *name)
{
	struct ifreq request;
	int          control = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int          done;

	memset(&request, 0, sizeof request);
	snprintf(request.ifr_name, sizeof request.ifr_name, "%s", name);
	done = control >= 0 && ioctl(control, SIOCGIFFLAGS, &request) == 0 &&
	       (request.ifr_flags |= IFF_UP, ioctl(control, SIOCSIFFLAGS, &request)) == 0;
	if (control >= 0)
		close(control);
	return done ? 0 : -1;
}

int hull_wpan_open(const char *nic, unsigned wanted, char *why, size_t cap)
{
	struct sockaddr_nl local = { .nl_family = AF_NETLINK };
	struct sockaddr_ll link_address = { .sll_family = AF_PACKET };
	DIR               *list;
	struct dirent     *entry;
	unsigned           bytes[6];
	char               name[IF_NAMESIZE] = "";
	int                index;
	interfaces         found = { .count = 0u };
	unsigned           node = 8u, air = 8u;
	message            m;
	int                got;
	uint16_t           pan = HULL_WPAN_PAN;

	if (sscanf(nic, "%2x:%2x:%2x:%2x:%2x:%2x", &bytes[0], &bytes[1], &bytes[2], &bytes[3], &bytes[4],
	           &bytes[5]) != 6) {
		snprintf(why, cap, "%s is not a NIC's address", nic);
		return -1;
	}
	if (wanted < 11u || wanted > 26u) {
		snprintf(why, cap, "channel %u is not one of 2.4 GHz's, 11 to 26", wanted);
		return -1;
	}
	page    = 0u;
	channel = wanted;
	for (int i = 0; i < 6; i++)
		nic_address[i] = (unsigned char)bytes[i];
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
	if (bring_up(name) != 0) {
		snprintf(why, cap, "the air's NIC %s cannot be brought up: %s", name, strerror(errno));
		return -1;
	}
	nic_fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(HULL_AIR_ETHERTYPE));
	link_address.sll_protocol = htons(HULL_AIR_ETHERTYPE);
	link_address.sll_ifindex  = index;
	if (nic_fd < 0 || bind(nic_fd, (struct sockaddr *)&link_address, sizeof link_address) != 0) {
		snprintf(why, cap, "a packet socket on %s: %s", name, strerror(errno));
		return shut();
	}
	hull_air_room(nic_fd);
	netlink_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (netlink_fd < 0 || bind(netlink_fd, (struct sockaddr *)&local, sizeof local) != 0 ||
	    (wpan_family = family_of("nl802154")) < 0) {
		snprintf(why, cap, "nl802154 answers no generic netlink: is mac802154_hwsim loaded?");
		return shut();
	}
	/* hwsim's two radios, made as it loads: the lower phy's node is
	 * wpan0, the guest's; the other's becomes the air's monitor. */
	begin(&m, wpan_family, NL802154_CMD_GET_INTERFACE, NLM_F_DUMP);
	if ((got = ask(&m, interface_given, &found)) != 0) {
		snprintf(why, cap, "nl802154 listed no interfaces: %s", strerror(-got));
		return shut();
	}
	for (unsigned i = 0u; i < found.count; i++) {
		if (found.at[i].type != NL802154_IFTYPE_NODE)
			continue;
		if (node == 8u || found.at[i].phy < found.at[node].phy) {
			air  = node;
			node = i;
		} else if (air == 8u || found.at[i].phy < found.at[air].phy) {
			air = i;
		}
	}
	if (node == 8u || air == 8u) {
		snprintf(why, cap, "mac802154_hwsim made %u interfaces, and two radios are wanted", found.count);
		return shut();
	}
	/* hwsim numbers its radios as it makes them, as the phys are. */
	node_radio = 0u;
	air_radio  = 1u;
	for (unsigned i = 0u; i < 2u; i++) {
		begin(&m, wpan_family, NL802154_CMD_SET_CHANNEL, NLM_F_ACK);
		put_u32(&m, NL802154_ATTR_WPAN_PHY, found.at[i == 0u ? node : air].phy);
		put_u8(&m, NL802154_ATTR_PAGE, page);
		put_u8(&m, NL802154_ATTR_CHANNEL, channel);
		if ((got = ask(&m, NULL, NULL)) != 0) {
			snprintf(why, cap, "channel %u could not be set: %s", channel, strerror(-got));
			return shut();
		}
	}
	begin(&m, wpan_family, NL802154_CMD_SET_PAN_ID, NLM_F_ACK);
	put_u32(&m, NL802154_ATTR_IFINDEX, found.at[node].ifindex);
	put(&m, NL802154_ATTR_PAN_ID, &pan, sizeof pan);
	if ((got = ask(&m, NULL, NULL)) != 0)
		say("wpan0 keeps PAN 0xffff", strerror(-got));
	begin(&m, wpan_family, NL802154_CMD_DEL_INTERFACE, NLM_F_ACK);
	put_u32(&m, NL802154_ATTR_IFINDEX, found.at[air].ifindex);
	if ((got = ask(&m, NULL, NULL)) != 0) {
		snprintf(why, cap, "%s could not be removed for the air's monitor: %s", found.at[air].name,
		         strerror(-got));
		return shut();
	}
	begin(&m, wpan_family, NL802154_CMD_NEW_INTERFACE, NLM_F_ACK);
	put_u32(&m, NL802154_ATTR_WPAN_PHY, found.at[air].phy);
	put(&m, NL802154_ATTR_IFNAME, MONITOR, sizeof MONITOR);
	put_u32(&m, NL802154_ATTR_IFTYPE, NL802154_IFTYPE_MONITOR);
	if ((got = ask(&m, NULL, NULL)) != 0 || bring_up(MONITOR) != 0) {
		snprintf(why, cap, "the air's monitor %s: %s", MONITOR, strerror(got != 0 ? -got : errno));
		return shut();
	}
	monitor_fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(ETH_P_IEEE802154));
	memset(&link_address, 0, sizeof link_address);
	link_address.sll_family   = AF_PACKET;
	link_address.sll_protocol = htons(ETH_P_IEEE802154);
	link_address.sll_ifindex  = (int)if_nametoindex(MONITOR);
	if (monitor_fd < 0 || bind(monitor_fd, (struct sockaddr *)&link_address, sizeof link_address) != 0) {
		snprintf(why, cap, "a packet socket on %s: %s", MONITOR, strerror(errno));
		return shut();
	}
	hull_air_room(monitor_fd);
	/* The LQI of what wpan0 hears, set per frame from its signal. */
	if ((hwsim_family = family_of("MAC802154_HWSIM")) < 0)
		say("mac802154_hwsim answers no generic netlink", "frames are heard at LQI 255");
	{
		char text[96];

		snprintf(text, sizeof text, "%s on channel %u, PAN 0x%04x; %s the air's, on %s", found.at[node].name, channel,
		         pan, MONITOR, name);
		say("a radio", text);
	}
	return 0;
}
