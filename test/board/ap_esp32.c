/*
 * ap_esp32.c -- firmware for an ESP32 under hull (test/board_test.sh) whose
 * own access point says goodbye after it has gone: one beacon of "late",
 * by WPA2, then nothing for three seconds, longer than hull's station goes
 * on believing in it, then a deauthentication to that station, then the
 * beacon again. A driver that makes its access point anew does so: what it
 * clears of the last one goes out after the beacons stopped (hal9001).
 * Then three no driver sends, and a fault or a fuzzer's may: an answer to an
 * authentication nobody asked for, a name said to be 255 bytes long, and a
 * frame shorter than its own check.
 * Bare: each frame given to the MAC by its first queue's register, as a
 * driver gives it, in one descriptor; nothing is received. It says "beacon",
 * "goodbye", "again", "wrong" and "done" as it goes.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define UART_FIFO       REG(0x3ff40000u)
#define UART_STATUS     REG(0x3ff4001cu)
#define TG0_WDTCONFIG0  REG(0x3ff5f048u)
#define TG0_WDTPROTECT  REG(0x3ff5f064u)
#define WIFI_OUTLINK    REG(0x3ff73d20u)
#define WIFI_START      0xc0000000u
#define CYCLES_A_MS     240000u   /* at most: a slower clock waits longer */

/* hull's station, by the address it takes on a guest's access point. */
#define STATION 0x02, 0x53, 0x36, 0x30, 0x00, 0x02
#define NOBODY  0x02, 0x6e, 0x6f, 0x6e, 0x65, 0x01
#define OURS    0x02, 0x6c, 0x61, 0x74, 0x65, 0x01

static const uint8_t beacon[] = {
	0x80, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, OURS, OURS, 0x00, 0x00,
	0, 0, 0, 0, 0, 0, 0, 0, 0x64, 0x00, 0x11, 0x00,       /* its clock, 100 TU, an AP with privacy */
	0, 4, 'l', 'a', 't', 'e', 1, 4, 0x82, 0x84, 0x8b, 0x96, 3, 1, 1,
	0x30, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0,
	0, 0, 0, 0                                            /* the FCS, the MAC's to fill in */
};
static const uint8_t goodbye[] = {
	0xc0, 0x00, 0x00, 0x00, STATION, OURS, OURS, 0x10, 0x00, 0x02, 0x00, 0, 0, 0, 0
};
static const uint8_t unasked[] = {
	0xb0, 0x00, 0x00, 0x00, NOBODY, OURS, OURS, 0x20, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0, 0, 0, 0
};
static const uint8_t long_name[24 + 12 + 2 + 255 + 4] = {
	0x50, 0x00, 0x00, 0x00, NOBODY, OURS, OURS, 0x30, 0x00,
	0, 0, 0, 0, 0, 0, 0, 0, 0x64, 0x00, 0x01, 0x00, 0, 255, 'l', 'o', 'n', 'g'
};
static struct {
	uint32_t       control;
	const uint8_t *data;
	uint32_t       next;
} descriptor;

static void say(const char *text)
{
	while (*text != '\0') {
		while (((UART_STATUS >> 16) & 0xffu) >= 100u)
			;
		UART_FIFO = (uint8_t)*text++;
	}
}

static uint32_t cycles(void)
{
	uint32_t now;

	__asm__ volatile ("rsr %0, ccount" : "=a"(now));
	return now;
}

static void pause_ms(unsigned ms)
{
	while (ms-- > 0u) {
		uint32_t began = cycles();

		while (cycles() - began < CYCLES_A_MS)
			;
	}
}

static void send(const uint8_t *frame, uint32_t length)
{
	descriptor.control = 0xc0000000u | length << 12 | length;   /* the MAC's, the last, its length and room */
	descriptor.data    = frame;
	descriptor.next    = 0u;
	WIFI_OUTLINK = WIFI_START | ((uint32_t)&descriptor & 0xfffffu);
	pause_ms(20u);
}

void start(void);

void start(void)
{
	TG0_WDTPROTECT = 0x50d83aa1u;
	TG0_WDTCONFIG0 = 0u;
	TG0_WDTPROTECT = 0u;
	say("beacon\r\n");
	send(beacon, sizeof beacon);
	pause_ms(3000u);
	say("goodbye\r\n");
	send(goodbye, sizeof goodbye);
	pause_ms(1200u);
	say("again\r\n");
	send(beacon, sizeof beacon);
	pause_ms(300u);
	say("wrong\r\n");
	send(unasked, sizeof unasked);
	send(long_name, sizeof long_name);
	send(goodbye, 3u);
	pause_ms(300u);
	say("done\r\n");
	for (;;)
		;
}
