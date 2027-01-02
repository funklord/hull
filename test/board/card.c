/*
 * card.c -- an SD card on a Blue Pill's SPI1, its select on PA4, by the
 * registers of RM0008 and the SD specification's chapter 7, under a pc machine
 * of hull's (test/board_test.sh): what a careful driver never does, and what
 * the card says to it. On USART1, a line each, in hex:
 *   boot 0      the firmware began
 *   modf N      SPI1's SR and CR1 of a master with SSM and no SSI
 *   over N      SPI1's SR with two frames come and neither read
 *   early N     CMD0 before any clock, unanswered: ff
 *   crc N       CMD0 after 80 of them, its CRC wrong: unanswered, and then right
 *   idle N      CMD17 while it initializes
 *   hcs N       what a second of ACMD41 comes to with no CMD8 before it
 *   v2 N        CMD8's four bytes
 *   ocr N       CMD58's, once ACMD41 answers 0
 *   size N      its blocks, by CMD9's CSD, whose CRC16 is checked
 *   check N     CMD13 with a wrong CRC, CMD59 having turned them on
 *   torn N      the bytes of the third of the three written below that are
 *               there already: 2 of a block of zeros, 101 where the power went
 *               half way through it
 *   write N     a block's answers, with a wrong CRC16 and with a right one
 *   many N      ACMD22's count after CMD25 wrote three
 *   back N      how many of the three CMD18 then read right, by 16-bit frames
 *   bad N       a bad block's error token, CMD13 after it, and its write's answer
 *   past N      CMD17 past its end
 *   clear N     the bytes that are not 0 in a block after CMD38 erased it
 *   done 0
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define RCC(at)    REG(0x40021000u + (at))
#define APB2ENR    RCC(0x18u)
#define FLASH_ACR  REG(0x40022000u)
#define USART_SR   REG(0x40013800u)
#define USART_DR   REG(0x40013804u)
#define USART_CR1  REG(0x4001380cu)
#define GPIOA(at)  REG(0x40010800u + (at))
#define SPI(at)    REG(0x40013000u + (at))
#define SYST_CSR   REG(0xe000e010u)
#define SYST_RVR   REG(0xe000e014u)
#define SYST_CVR   REG(0xe000e018u)
#define SPI_ON     (1u << 9 | 1u << 8 | 1u << 6 | 1u << 3 | 1u << 2)
#define SPI_16     (1u << 11)

static uint8_t block[512];

static void put(char c)
{
	while (!(USART_SR & 0x80u))
		;
	USART_DR = (uint8_t)c;
}

static void say(const char *text, uint32_t value)
{
	while (*text != '\0')
		put(*text++);
	put(' ');
	for (int at = 28; at >= 0; at -= 4)
		put("0123456789abcdef"[value >> at & 15u]);
	put('\r');
	put('\n');
}

static void wait_ms(uint32_t ms)
{
	SYST_CSR = 0u;
	SYST_RVR = 71999u;
	SYST_CVR = 0u;
	SYST_CSR = 5u;
	while (ms > 0u)
		if (SYST_CSR & 0x10000u)
			ms--;
}

static uint32_t frame(uint32_t out)
{
	while (!(SPI(0x08u) & 2u))
		;
	SPI(0x0cu) = out;
	while (!(SPI(0x08u) & 1u))
		;
	return SPI(0x0cu);
}

static void selects(int on)
{
	while (SPI(0x08u) & 0x80u)
		;
	GPIOA(0x10u) = on ? 1u << 20 : 1u << 4;
	(void)frame(0xffu);
}

static uint8_t crc7(const uint8_t *bytes, uint32_t count)
{
	uint8_t crc = 0u;

	for (uint32_t i = 0u; i < count; i++) {
		crc ^= bytes[i];
		for (uint32_t bit = 0u; bit < 8u; bit++)
			crc = (uint8_t)(crc & 0x80u ? crc << 1 ^ 0x12 : crc << 1);
	}
	return crc | 1u;
}

static uint32_t crc16(const uint8_t *bytes, uint32_t count)
{
	uint32_t crc = 0u;

	for (uint32_t i = 0u; i < count; i++) {
		crc ^= (uint32_t)bytes[i] << 8;
		for (uint32_t bit = 0u; bit < 8u; bit++)
			crc = (crc & 0x8000u ? crc << 1 ^ 0x1021u : crc << 1) & 0xffffu;
	}
	return crc;
}

/* A command, its CRC spoilt by `spoil`: R1, or ff where none came. */
static uint32_t command(uint32_t number, uint32_t argument, uint8_t spoil)
{
	const uint8_t bytes[5] = { (uint8_t)(0x40u | number), (uint8_t)(argument >> 24), (uint8_t)(argument >> 16),
		                   (uint8_t)(argument >> 8), (uint8_t)argument };
	uint32_t r1 = 0xffu;

	for (uint32_t i = 0u; i < 5u; i++)
		(void)frame(bytes[i]);
	(void)frame(crc7(bytes, 5u) ^ spoil);
	if (number == 12u)
		(void)frame(0xffu);
	for (uint32_t i = 0u; i < 9u && r1 & 0x80u; i++)
		r1 = frame(0xffu);
	return r1;
}

static uint32_t application(uint32_t number, uint32_t argument)
{
	(void)command(55u, 0u, 0u);
	return command(number, argument, 0u);
}

/* Until the card lets its line go, which it holds low while it is busy. */
static void idles(void)
{
	for (uint32_t i = 0u; i < 1000000u && frame(0xffu) != 0xffu; i++)
		;
}

static uint32_t token(void)
{
	uint32_t got = 0xffu;

	for (uint32_t i = 0u; i < 1000000u && got == 0xffu; i++)
		got = frame(0xffu);
	return got;
}

/* `count` bytes after a token, and whether their CRC16 is theirs. */
static int reads(uint32_t count)
{
	uint32_t sum;

	for (uint32_t i = 0u; i < count; i++)
		block[i] = (uint8_t)frame(0xffu);
	sum = frame(0xffu) << 8;
	return (sum | frame(0xffu)) == crc16(block, count);
}

/* A block of `seed` after `begin`, its CRC16 spoilt by `spoil`: the answer. */
static uint32_t writes(uint8_t begin, uint8_t seed, uint32_t spoil)
{
	uint32_t sum;
	uint32_t said;

	for (uint32_t i = 0u; i < 512u; i++)
		block[i] = (uint8_t)(seed + i);
	sum = crc16(block, 512u) ^ spoil;
	(void)frame(0xffu);
	(void)frame(begin);
	for (uint32_t i = 0u; i < 512u; i++)
		(void)frame(block[i]);
	(void)frame(sum >> 8);
	(void)frame(sum & 0xffu);
	said = frame(0xffu) & 0x1fu;
	idles();
	return said;
}

static uint32_t four(void)
{
	uint32_t value = 0u;

	for (uint32_t i = 0u; i < 4u; i++)
		value = value << 8 | frame(0xffu);
	return value;
}

/* The three blocks at 100, by frames of 16 bits: how many are right. */
static uint32_t back(uint32_t unit)
{
	uint32_t right = 0u;

	(void)command(18u, 100u * unit, 0u);
	for (uint32_t n = 0u; n < 3u; n++) {
		uint32_t good = token() == 0xfeu;

		while (SPI(0x08u) & 0x80u)
			;
		SPI(0x00u) = SPI_ON & ~(1u << 6);
		SPI(0x00u) = SPI_ON | SPI_16;
		for (uint32_t i = 0u; i < 256u; i++) {
			const uint32_t two = frame(0xffffu);

			good &= two == ((0x40u + n + 2u * i & 0xffu) << 8 | (0x41u + n + 2u * i & 0xffu));
		}
		(void)frame(0xffffu);
		while (SPI(0x08u) & 0x80u)
			;
		SPI(0x00u) = SPI_ON & ~(1u << 6);
		SPI(0x00u) = SPI_ON;
		right += good;
	}
	(void)command(12u, 0u, 0u);
	idles();
	return right;
}

static void card(void)
{
	uint32_t r1 = 1u;
	uint32_t value;
	uint32_t blocks;
	uint32_t unit;

	GPIOA(0x10u) = 1u << 20;
	value = command(0u, 0u, 0u);
	GPIOA(0x10u) = 1u << 4;
	say("early", value);
	for (uint32_t i = 0u; i < 10u; i++)
		(void)frame(0xffu);
	selects(1);
	value = command(0u, 0u, 0x10u) << 8;
	say("crc", value | command(0u, 0u, 0u));
	say("idle", command(17u, 0u, 0u));
	for (uint32_t i = 0u; i < 20u && r1 == 1u; i++) {
		r1 = application(41u, 1u << 30);
		wait_ms(5u);
	}
	say("hcs", r1);
	(void)command(0u, 0u, 0u);
	(void)command(8u, 0x1aau, 0u);
	say("v2", four());
	for (uint32_t i = 0u; i < 200u && (r1 = application(41u, 1u << 30)) == 1u; i++)
		wait_ms(1u);
	(void)command(58u, 0u, 0u);
	value = four();
	say("ocr", value);
	unit = value & 1u << 30 ? 1u : 512u;
	(void)command(59u, 1u, 0u);
	(void)command(9u, 0u, 0u);
	blocks = token() == 0xfeu && reads(16u) ? 1u : 0u;
	if (blocks && block[0] >> 6 == 1u)
		blocks = (((uint32_t)(block[7] & 63u) << 16 | (uint32_t)block[8] << 8 | block[9]) + 1u) << 10;
	else if (blocks)
		blocks = (((uint32_t)(block[6] & 3u) << 10 | (uint32_t)block[7] << 2 | block[8] >> 6) + 1u) <<
		         (((block[9] & 3u) << 1 | block[10] >> 7) + 2u + (block[5] & 15u) - 9u);
	say("size", blocks);
	say("check", command(13u, 0u, 2u));
	(void)frame(0xffu);

	(void)command(17u, 102u * unit, 0u);
	value = token() == 0xfeu && reads(512u) ? 0u : 0x10000u;
	for (uint32_t i = 0u; i < 512u; i++)
		value += block[i] == (0x42u + i & 0xffu);
	say("torn", value);
	(void)command(24u, 5u * unit, 0u);
	value = writes(0xfeu, 0x11u, 1u) << 8;
	(void)command(24u, 5u * unit, 0u);
	say("write", value | writes(0xfeu, 0x11u, 0u));
	(void)command(25u, 100u * unit, 0u);
	for (uint32_t n = 0u; n < 3u; n++)
		(void)writes(0xfcu, (uint8_t)(0x40u + n), 0u);
	(void)frame(0xfdu);
	(void)frame(0xffu);
	idles();
	(void)application(22u, 0u);
	(void)token();
	(void)reads(4u);
	say("many", (uint32_t)block[2] << 8 | block[3]);
	say("back", back(unit));

	(void)command(17u, 7u * unit, 0u);
	value = token() << 24;
	value |= command(13u, 0u, 0u) << 16 | frame(0xffu) << 8;
	(void)command(24u, 7u * unit, 0u);
	say("bad", value | writes(0xfeu, 0u, 0u));
	(void)command(13u, 0u, 0u);
	(void)frame(0xffu);
	say("past", command(17u, blocks * unit, 0u));

	(void)command(32u, 5u * unit, 0u);
	(void)command(33u, 5u * unit, 0u);
	(void)command(38u, 0u, 0u);
	idles();
	(void)command(17u, 5u * unit, 0u);
	value = token() == 0xfeu && reads(512u) ? 0u : 0x10000u;
	for (uint32_t i = 0u; i < 512u; i++)
		value += block[i] != 0u;
	say("clear", value);
	selects(0);
}

static int main(void)
{
	FLASH_ACR = 0x12u;
	RCC(0x00u) |= 1u << 16;
	while (!(RCC(0x00u) & 1u << 17))
		;
	RCC(0x04u) = 7u << 18 | 1u << 16 | 4u << 8;
	RCC(0x00u) |= 1u << 24;
	while (!(RCC(0x00u) & 1u << 25))
		;
	RCC(0x04u) |= 2u;
	while ((RCC(0x04u) & 0xcu) != 8u)
		;
	APB2ENR = 1u << 14 | 1u << 12 | 1u << 2 | 1u;
	/* PA4 an output, high; PA5 and PA7 SPI1's, PA6 pulled up. */
	GPIOA(0x10u) = 1u << 4 | 1u << 6;
	GPIOA(0x00u) = (GPIOA(0x00u) & 0xffffu) | 0xb8b30000u;
	USART_CR1 = 0x200cu;
	say("boot", 0u);
	SPI(0x00u) = 1u << 9 | 1u << 6 | 1u << 2;
	say("modf", (SPI(0x08u) & 0x20u) << 16 | (SPI(0x00u) & 0x44u));
	SPI(0x00u) = SPI_ON;
	SPI(0x0cu) = 0xffu;
	while (!(SPI(0x08u) & 2u))
		;
	SPI(0x0cu) = 0xffu;
	wait_ms(1u);
	say("over", SPI(0x08u));
	(void)SPI(0x0cu);
	(void)SPI(0x08u);
	card();
	say("done", 0u);
	for (;;)
		;
	return 0;
}

void reset(void);

void reset(void)
{
	(void)main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16])(void) = {
	[0] = (void (*)(void))0x20005000u, [1] = reset,
};
