/*
 * air_test.c -- which addresses a vm's agent takes as answering on an air
 * (agent/air.c), whose frames hwsim is told were acknowledged. The agent's
 * file is included whole, its two descriptors a socket pair each: frames of
 * other machines written to the NIC's, and the medium's answers not read.
 * A guest's kernel is no part of it: test/air_test.sh has that.
 */
#include "agent/air.c"

static unsigned cases;
static unsigned failures;

static void check(const char *what, int held)
{
	cases++;
	if (!held) {
		failures++;
		printf("air: %s: failed\n", what);
	}
}

static int other_end = -1;

/* A beacon of radio 0 of the machine whose NIC is `nic`, hwsim's address
 * for it `perm`, transmitted as `as`, heard by the agent. */
static void beacon(const unsigned char nic[6], const unsigned char perm[6], const unsigned char as[6])
{
	unsigned char f[HULL_AIR_HEAD + 40u];

	memset(f, 0, sizeof f);
	memset(f, 0xff, 6u);
	memcpy(f + 6, nic, 6u);
	f[12] = 0x88;
	f[13] = 0xb5;
	f[14] = HULL_AIR_FRAME;
	memcpy(f + 16, perm, 6u);
	f[24] = 0x09;                      /* 2412 MHz */
	f[25] = 0x6c;
	f[HULL_AIR_HEAD] = 0x80;           /* a beacon */
	memset(f + HULL_AIR_HEAD + 4u, 0xff, 6u);
	memcpy(f + HULL_AIR_HEAD + 10u, as, 6u);
	if (write(other_end, f, sizeof f) != (ssize_t)sizeof f)
		check("a frame given to the agent", 0);
	hull_air_from_nic();
}

/* The nth machine's NIC, and its radio's address by it. */
static void machine(unsigned n, unsigned char nic[6], unsigned char perm[6])
{
	nic[0] = 0x02;
	nic[1] = 0x68;
	nic[2] = 0x6c;
	nic[3] = 0x10;
	nic[4] = (unsigned char)(n >> 8);
	nic[5] = (unsigned char)n;
	hull_air_radio_address(nic, 0u, perm);
}

int main(void)
{
	static const unsigned char other_mac[6] = { 0xda, 0x11, 0x22, 0x33, 0x44, 0x55 };
	static const unsigned char second_mac[6] = { 0xda, 0x11, 0x22, 0x33, 0x44, 0x66 };
	static const unsigned char unheard[6] = { 0x02, 0x99, 0x99, 0x99, 0x00, 0x00 };
	unsigned char nic[6];
	unsigned char perm[6];
	unsigned char peer_nic[6];
	unsigned char peer[6];
	unsigned char ack[16] = { 0xd4 };
	int           pair[2];

	if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) != 0) {
		printf("air: a socket pair: %s\n", strerror(errno));
		return 1;
	}
	nic_fd    = pair[0];
	other_end = pair[1];
	machine(0u, nic, perm);
	memcpy(nic_address, nic, 6u);
	/* No radio of its own, so nothing is given to a kernel. */
	machine(1u, peer_nic, peer);
	check("an address nobody sent by does not answer", !heard_by_one(unheard));
	beacon(peer_nic, peer, peer);
	check("a radio answers by hwsim's address", heard_by_one(peer));

	/* The interface given another MAC: it sends by that one. */
	beacon(peer_nic, peer, other_mac);
	check("a radio given another MAC answers by it", heard_by_one(other_mac));
	check("and a radio's own address still does", heard_by_one(peer));

	/* One of this machine's, a second BSS or a changed MAC. */
	sent_as(second_mac);
	check("an address this machine's radio sends by answers", heard_by_one(second_mac));

	/* The address moved to a machine out of range: it answers no more. */
	{
		unsigned char far_nic[6];
		unsigned char far[6];
		unsigned char given[8];

		machine(2u, far_nic, far);
		memcpy(given, far_nic, 6u);
		given[6] = 255u;
		given[7] = (unsigned char)(signed char)-127;
		table_given(given, sizeof given);
		check("in range before it moves", heard_by_one(other_mac));
		beacon(far_nic, far, other_mac);
		check("an address is where it was last heard", !heard_by_one(other_mac));
		table_given(given, 0u);
	}

	/* More machines than there is room for: the last met answers, and so
	 * does one that goes on sending. */
	for (unsigned n = 10u; n < 10u + 2u * MAX_HEARD; n++) {
		machine(n, nic, perm);
		beacon(nic, perm, perm);
		if (n % 50u == 0u)
			beacon(peer_nic, peer, peer);
	}
	check("the last of many machines answers", heard_by_one(perm));
	check("one that went on sending still does", heard_by_one(peer));
	machine(10u, nic, perm);
	check("one long silent has given way", !heard_by_one(perm));
	beacon(nic, perm, perm);
	check("and answers again as it sends", heard_by_one(perm));

	/* One machine sending by ever new addresses pushes out only its own:
	 * a peer that says nothing meanwhile still answers. */
	beacon(peer_nic, peer, peer);
	machine(9000u, nic, perm);
	for (unsigned n = 0u; n < 4u * MAX_HEARD; n++) {
		unsigned char forged[6] = { 0xd6, 0x00, 0x00, 0x00, (unsigned char)(n >> 8), (unsigned char)n };

		beacon(nic, perm, forged);
	}
	check("a flood of addresses from one machine leaves another's", heard_by_one(peer));

	/* A radio asking a peer for a block ack session is told that the frame
	 * was acknowledged, and then, by the peer, declined; the request goes on
	 * no air. Any other frame does. */
	{
		static const unsigned char request[9] = { 3u, 0u, 7u, 0x02, 0x10, 0u, 0u, 0x10, 0u };
		static const unsigned char info[8] = { 0u, 1u, 0xffu, 0u, 0xffu, 0u, 0xffu, 0u };
		unsigned char f[33] = { 0xd0 };
		unsigned char got[1024];
		unsigned char own_radio[6];
		unsigned char cookie[8] = { 1u };
		const unsigned char *answer_frame;
		message       m;
		size_t        n = 0u;
		ssize_t       length;
		int           kernel[2];

		if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, kernel) != 0)
			return 1;
		radio_fd = kernel[0];
		phone    = 1;                           /* hwsim's messages over a plain socket */
		hull_air_radio_address(nic_address, 0u, own_radio);
		memcpy(radios[0].address, own_radio, 6u);
		radio_count = 1u;
		memcpy(f + 4, peer, 6u);
		memcpy(f + 10, own_radio, 6u);
		memcpy(f + 16, peer, 6u);
		memcpy(f + 24, request, sizeof request);
		for (unsigned other = 0u; other < 2u; other++) {
			f[25] = (unsigned char)(other * 2u);    /* a DELBA is another action */
			begin(&m, 28u, HWSIM_CMD_FRAME, 0u);
			(void)put(&m, HWSIM_ATTR_ADDR_TRANSMITTER, own_radio, 6u);
			(void)put(&m, HWSIM_ATTR_FRAME, f, sizeof f);
			(void)put_u32(&m, HWSIM_ATTR_FLAGS, 0u);
			(void)put(&m, HWSIM_ATTR_TX_INFO, info, sizeof info);
			(void)put(&m, HWSIM_ATTR_COOKIE, cookie, sizeof cookie);
			((struct nlmsghdr *)m.bytes)->nlmsg_len = (uint32_t)m.length;
			if (write(kernel[1], m.bytes, m.length) != (ssize_t)m.length)
				check("a frame given by the kernel", 0);
			while (read(other_end, got, sizeof got) > 0)
				continue;
			hull_air_from_radios();
			length = read(other_end, got, sizeof got);
			check(other ? "another action frame goes on the air" : "a block ack's request goes on no air",
			      other ? length == (ssize_t)(HULL_AIR_HEAD + sizeof f) : length < 0);
			if (other)
				break;
			length = read(kernel[1], got, sizeof got);
			check("its status is told first", length > 0 && got[NL_HEAD] == HWSIM_CMD_TX_INFO_FRAME);
			length = read(kernel[1], got, sizeof got);
			answer_frame = length > 0 ? attribute(got, (size_t)length, HWSIM_ATTR_FRAME, &n) : NULL;
			check("and then the peer declines", answer_frame != NULL && n == 33u &&
			      memcmp(answer_frame + 4, own_radio, 6u) == 0 && memcmp(answer_frame + 10, peer, 6u) == 0 &&
			      answer_frame[25] == 1u && answer_frame[26] == 7u && answer_frame[27] == 37u &&
			      memcmp(answer_frame + 29, request + 3, 4u) == 0);
		}
		close(kernel[0]);
		close(kernel[1]);
	}

	/* Frames with no second address teach none. */
	check("an ACK names no transmitter", transmitter(ack, sizeof ack) == NULL);
	check("a frame cut before it names none", transmitter(ack, 10u) == NULL);
	close(pair[0]);
	close(pair[1]);
	printf("air: %u cases, %u failed\n", cases, failures);
	return failures != 0u;
}
