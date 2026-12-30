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

	/* Frames with no second address teach none. */
	check("an ACK names no transmitter", transmitter(ack, sizeof ack) == NULL);
	check("a frame cut before it names none", transmitter(ack, 10u) == NULL);
	close(pair[0]);
	close(pair[1]);
	printf("air: %u cases, %u failed\n", cases, failures);
	return failures != 0u;
}
