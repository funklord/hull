/*
 * echo_malta.c -- firmware for MIPS's Malta (a 24Kf, either byte order)
 * under a pc machine of hull's (test/board_test.sh): "ready" on the board's
 * own UART, the CBUS one, which is its third, then each line typed, ended
 * by a carriage return, said back as "said LINE"; and `reset` resets the
 * board by its own register, which starts it again. `uart1` says "first"
 * on the first UART, the one a Linux on the board would have.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define BYTE(address) (*(volatile uint8_t *)(address))
/* By KSEG1, uncached: a 16550, its registers eight bytes apart. */
#define CBUS_DATA   REG(0xbf000900u)
#define CBUS_LSR    REG(0xbf000928u)
#define SOFTRES     REG(0xbf000500u)
/* The first PC-style UART, in the GT-64120's I/O space as YAMON has it. */
#define COM1_DATA   BYTE(0xb80003f8u)
#define COM1_LSR    BYTE(0xb80003fdu)

__asm__(".section .start, \"ax\"\n"
        ".globl start\n"
        ".set noreorder\n"
        "start:\n"
        "	lui	$sp, 0x8020\n"
        "	j	run\n"
        "	nop\n"
        ".set reorder\n"
        ".previous\n");

static void put(char c)
{
	while (!(CBUS_LSR & 0x20u))
		;
	CBUS_DATA = (uint8_t)c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static int same(const char *a, const char *b)
{
	while (*a != '\0' && *a == *b)
		a++, b++;
	return *a == *b;
}

void run(void);

void run(void)
{
	char     line[32];
	unsigned n = 0u;

	say("ready\r\n");
	for (;;) {
		char c;

		while (!(CBUS_LSR & 1u))
			;
		c = (char)CBUS_DATA;
		if (c != '\r') {
			if (n < sizeof line - 1u)
				line[n++] = c;
			continue;
		}
		line[n] = '\0';
		n = 0u;
		if (same(line, "reset"))
			SOFTRES = 0x42u;
		if (same(line, "uart1"))
			for (const char *t = "first\r\n"; *t != '\0'; t++) {
				while (!(COM1_LSR & 0x20u))
					;
				COM1_DATA = (uint8_t)*t;
			}
		say("said ");
		say(line);
		say("\r\n");
	}
}
