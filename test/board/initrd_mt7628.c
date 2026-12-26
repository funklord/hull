/*
 * initrd_mt7628.c -- a stand-in for a Linux on the LinkIt Smart 7688 under a
 * pc machine of hull's (test/board_test.sh): it reads what the board told it,
 * as a MIPS kernel's head.S does -- a device tree by the UHI convention (a0
 * -2, a1 the tree), its /chosen's linux,initrd-start, linux,initrd-end and
 * bootargs, or else argc and argv (a0, a1), rd_start and rd_size in argv[1]
 * -- and says on UART2, the console, where the initrd is, its size, the
 * FNV-1a of its bytes as they are in the RAM there, how it was told, and the
 * command line.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
/* UART2, by KSEG1: a 16550, its registers four bytes apart. */
#define UART_DATA REG(0xb0000e00u)
#define UART_LSR  REG(0xb0000e14u)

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
	while (!(UART_LSR & 0x20u))
		;
	UART_DATA = (uint8_t)c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void say_hex(uint32_t value)
{
	say("0x");
	for (int shift = 28; shift >= 0; shift -= 4)
		put("0123456789abcdef"[value >> shift & 0xfu]);
}

static void say_decimal(uint32_t value)
{
	char     digits[12];
	unsigned n = 0u;

	do {
		digits[n++] = (char)('0' + value % 10u);
		value /= 10u;
	} while (value != 0u);
	while (n > 0u)
		put(digits[--n]);
}

static int starts(const char *text, const char *with)
{
	while (*with != '\0' && *text == *with)
		text++, with++;
	return *with == '\0';
}

static uint32_t big(const uint8_t *at)
{
	return (uint32_t)at[0] << 24 | (uint32_t)at[1] << 16 | (uint32_t)at[2] << 8 | at[3];
}

/* A number as memparse reads one: 0x for hexadecimal, else decimal. */
static uint32_t number(const char *text)
{
	uint32_t value = 0u;

	if (starts(text, "0x")) {
		for (text += 2; ; text++) {
			unsigned digit = *text >= '0' && *text <= '9' ? (unsigned)(*text - '0')
			                 : *text >= 'a' && *text <= 'f' ? (unsigned)(*text - 'a' + 10) : 16u;

			if (digit > 15u)
				return value;
			value = value << 4 | digit;
		}
	}
	for (; *text >= '0' && *text <= '9'; text++)
		value = value * 10u + (uint32_t)(*text - '0');
	return value;
}

static int same(const char *a, const char *b)
{
	while (*a != '\0' && *a == *b)
		a++, b++;
	return *a == *b;
}

void run(int32_t argc, uint32_t argv);

void run(int32_t argc, uint32_t argv)
{
	uint32_t    start = 0u, size = 0u, hash = 2166136261u;
	const char *line = "";
	const char *how;

	if (argc == -2) {
		const uint8_t *tree = (const uint8_t *)argv;
		const uint8_t *at = tree + big(tree + 8);
		const char    *names = (const char *)tree + big(tree + 12);
		int            depth = 0, chosen = 0;

		how = big(tree) == 0xd00dfeedu ? "the device tree" : "no device tree";
		for (uint32_t token; big(tree) == 0xd00dfeedu && (token = big(at)) != 9u; ) {
			at += 4;
			if (token == 1u) {
				const char *name = (const char *)at;

				depth++;
				if (depth == 2)
					chosen = same(name, "chosen");
				while (*at++ != '\0')
					;
				at = tree + ((uint32_t)(at - tree) + 3u & ~3u);
			} else if (token == 2u) {
				depth--;
			} else if (token == 3u) {
				uint32_t    length = big(at);
				const char *name = names + big(at + 4);

				if (chosen && depth == 2 && same(name, "linux,initrd-start"))
					start = big(at + 8) | 0x80000000u;
				else if (chosen && depth == 2 && same(name, "linux,initrd-end"))
					size = big(at + 8) | 0x80000000u;
				else if (chosen && depth == 2 && same(name, "bootargs"))
					line = (const char *)at + 8;
				at = tree + ((uint32_t)(at + 8 + length - tree) + 3u & ~3u);
			} else if (token != 4u) {
				break;
			}
		}
		size = start != 0u && size > start ? size - start : 0u;
	} else {
		const uint32_t *words = (const uint32_t *)argv;

		how = "the command line";
		if (argc >= 2 && words != 0)
			line = (const char *)words[1];
		for (const char *p = line; *p != '\0'; p++) {
			if ((p == line || p[-1] == ' ') && starts(p, "rd_start="))
				start = number(p + 9);
			if ((p == line || p[-1] == ' ') && starts(p, "rd_size="))
				size = number(p + 8);
		}
	}
	for (uint32_t i = 0u; i < size; i++)
		hash = (hash ^ ((const uint8_t *)start)[i]) * 16777619u;
	say("initrd at ");
	say_hex(start);
	say(", ");
	say_decimal(size);
	say(" bytes, fnv1a ");
	say_hex(hash);
	say(", by ");
	say(how);
	say("\r\nline: ");
	say(line);
	say("\r\n");
	for (;;)
		;
}
