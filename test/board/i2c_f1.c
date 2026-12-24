/*
 * i2c_f1.c -- an STM32F100's (STM32VLDISCOVERY's) I2C1 and I2C2, its GPIO and
 * AFIO, under a pc machine of hull's (test/board_test.sh), with an AT24C256
 * at 0x50 and a DS1338 at 0x68 on I2C1, a TMP105 at 0x48 on I2C2, and nobody
 * at 0x23. A polled master after RM0008 26.3.3: SB cleared by SR1 and the
 * address, ADDR by SR1 and SR2, a write ended at BTF, reads ended for one
 * byte (ACK off, STOP after ADDR), two (POS) and more (at BTF). On USART1,
 * a line each, in hex:
 *   idle N    SR2 before anything: BUSY clear, 0
 *   lines N   PB6 and PB7 as open-drain outputs let go, then PB6 driven low:
 *             IDR's bits 7 and 6, c0 then 80, as 0000c080
 *   remap N   AFIO_MAPR read after I2C1_REMAP and SWJ_CFG written: 2; and
 *   moved N   PB6 to PB9 as floating inputs, remapped: PB8/PB9's pull-ups, 300
 *   eeprom N  de ad be ef written at 0x0010 and read back, 4 bytes: deadbeef
 *   one N     the byte at 0x0011, alone: ad
 *   two N     the two at 0x0011: adbe
 *   clock N   the DS1338's minutes and hours written 45 and 12, read: 4512
 *   ram N     its RAM at 0x08 written 5a a5, read: 5aa5
 *   nack N    a write to 0x23: SR1's AF, 400
 *   after N   SR2 once the STOP after it is out: 0
 *   event N   NVIC pending of I2C1_EV (31) at SB with ITEVTEN, and of
 *             I2C1_ER (32) at AF with ITERREN: 11
 *   reset N   CCR after SWRST: 0
 *   i2c2 N    the TMP105's temperature register on I2C2: 21 degrees, 1500
 *   done N    the count of steps that timed out: 0
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define USART_CR1 REG(0x4001380cu)
#define USART_SR  REG(0x40013800u)
#define USART_DR  REG(0x40013804u)
#define RCC       0x40021000u
#define AFIO_MAPR REG(0x40010004u)
#define GPIOB     0x40010c00u
#define CRL(p)    REG((p) + 0x00u)
#define CRH(p)    REG((p) + 0x04u)
#define IDR(p)    REG((p) + 0x08u)
#define BSRR(p)   REG((p) + 0x10u)
#define BRR(p)    REG((p) + 0x14u)
#define NVIC_ISPR(n) REG(0xe000e200u + 4u * (n))
#define NVIC_ICPR(n) REG(0xe000e280u + 4u * (n))

#define I2C1 0x40005400u
#define I2C2 0x40005800u
#define CR1(b)   REG((b) + 0x00u)
#define CR2(b)   REG((b) + 0x04u)
#define DR(b)    REG((b) + 0x10u)
#define SR1(b)   REG((b) + 0x14u)
#define SR2(b)   REG((b) + 0x18u)
#define CCR(b)   REG((b) + 0x1cu)
#define TRISE(b) REG((b) + 0x20u)
#define PE    (1u << 0)
#define START (1u << 8)
#define STOP  (1u << 9)
#define ACK   (1u << 10)
#define POS   (1u << 11)
#define SWRST (1u << 15)
#define SB    (1u << 0)
#define ADDR  (1u << 1)
#define BTF   (1u << 2)
#define RXNE  (1u << 6)
#define TXE   (1u << 7)
#define AF    (1u << 10)

static uint32_t timeouts;

static void put(char c)
{
	while (!(USART_SR & (1u << 7)))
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
	put('\n');
}

/* SR1 once any of `flags` or AF is in it; 0, counted, where none came. */
static uint32_t wait_for(uint32_t bus, uint32_t flags)
{
	for (uint32_t tries = 0; tries < 2000000u; tries++) {
		uint32_t sr1 = SR1(bus);

		if (sr1 & (flags | AF))
			return sr1;
	}
	timeouts++;
	return 0;
}

static void stop_done(uint32_t bus)
{
	for (uint32_t tries = 0; CR1(bus) & STOP; tries++)
		if (tries == 2000000u) {
			timeouts++;
			return;
		}
}

/* 100 kHz from an APB1 of 8 MHz, the HSI's, and on. */
static void setup(uint32_t bus)
{
	CR1(bus) = SWRST;
	CR1(bus) = 0;
	CR2(bus) = 8u;
	CCR(bus) = 40u;
	TRISE(bus) = 9u;
	CR1(bus) = PE;
}

/* A START and the address byte: SR1 with ADDR, or with AF. */
static uint32_t start(uint32_t bus, uint8_t address, uint32_t cr1)
{
	uint32_t sr1;

	CR1(bus) = cr1 | START;
	sr1 = wait_for(bus, SB);
	if (!(sr1 & SB))
		return sr1;
	DR(bus) = address;
	return wait_for(bus, ADDR);
}

/* The STOP after a refusal; SR1 as it was. */
static uint32_t refused(uint32_t bus, uint32_t sr1)
{
	CR1(bus) = PE | STOP;
	SR1(bus) = ~AF;
	stop_done(bus);
	return sr1;
}

/* Bytes written to `address`, then, where `in` is not 0, read after a
 * repeated START. 0, or SR1 where something refused. */
static uint32_t transfer(uint32_t bus, uint8_t address, const uint8_t *out, unsigned out_count, uint8_t *in,
                         unsigned in_count)
{
	uint32_t sr1;
	unsigned i;

	if (out_count > 0u || in_count == 0u) {
		sr1 = start(bus, (uint8_t)(address << 1), PE);
		if (!(sr1 & ADDR))
			return refused(bus, sr1);
		(void)SR2(bus);
		for (i = 0; i < out_count; i++) {
			if (!(wait_for(bus, TXE) & TXE))
				return refused(bus, SR1(bus));
			DR(bus) = out[i];
		}
		if (out_count > 0u && !(wait_for(bus, BTF) & BTF))
			return refused(bus, SR1(bus));
		if (in_count == 0u) {
			CR1(bus) = PE | STOP;
			stop_done(bus);
			return 0;
		}
	}
	sr1 = start(bus, (uint8_t)(address << 1 | 1u), PE | (in_count == 2u ? POS | ACK : in_count > 2u ? ACK : 0u));
	if (!(sr1 & ADDR))
		return refused(bus, sr1);
	if (in_count == 1u) {
		(void)SR2(bus);
		CR1(bus) = PE | STOP;
		wait_for(bus, RXNE);
		in[0] = (uint8_t)DR(bus);
	} else if (in_count == 2u) {
		(void)SR2(bus);
		CR1(bus) = PE | POS;
		wait_for(bus, BTF);
		CR1(bus) = PE | POS | STOP;
		in[0] = (uint8_t)DR(bus);
		in[1] = (uint8_t)DR(bus);
	} else {
		(void)SR2(bus);
		for (i = 0; i < in_count - 3u; i++) {
			wait_for(bus, RXNE);
			in[i] = (uint8_t)DR(bus);
		}
		wait_for(bus, BTF);
		CR1(bus) = PE;
		in[i] = (uint8_t)DR(bus);
		CR1(bus) = PE | STOP;
		in[i + 1u] = (uint8_t)DR(bus);
		wait_for(bus, RXNE);
		in[i + 2u] = (uint8_t)DR(bus);
	}
	stop_done(bus);
	CR1(bus) = PE;
	return 0;
}

static uint32_t word(const uint8_t *bytes, unsigned count)
{
	uint32_t value = 0;

	for (unsigned i = 0; i < count; i++)
		value = value << 8 | bytes[i];
	return value;
}

int main(void)
{
	uint8_t in[4], out[6];
	uint32_t lines;

	timeouts = 0;                                   /* nobody clears .bss */
	USART_CR1 = 1u << 13 | 1u << 3 | 1u;
	REG(RCC + 0x18u) |= 1u << 3 | 1u;               /* GPIOB, AFIO */
	REG(RCC + 0x1cu) |= 3u << 21;                   /* I2C1, I2C2 */
	say("idle", SR2(I2C1));

	/* The lines as GPIO, open drain at 2 MHz, let go and then PB6 low. */
	BSRR(GPIOB) = 3u << 6;
	CRL(GPIOB) = (CRL(GPIOB) & 0x00ffffffu) | 0x66000000u;
	lines = (IDR(GPIOB) & 0xc0u) << 8;
	BRR(GPIOB) = 1u << 6;
	lines |= IDR(GPIOB) & 0xc0u;
	say("lines", lines);
	BSRR(GPIOB) = 1u << 6;
	AFIO_MAPR = 2u << 24 | 2u;
	say("remap", AFIO_MAPR);
	CRL(GPIOB) = (CRL(GPIOB) & 0x00ffffffu) | 0x44000000u;
	CRH(GPIOB) = (CRH(GPIOB) & 0xffffff00u) | 0x44u;
	say("moved", IDR(GPIOB) & 0x3c0u);
	AFIO_MAPR = 0;
	CRL(GPIOB) = (CRL(GPIOB) & 0x00ffffffu) | 0xee000000u;   /* alternate, open drain */
	CRH(GPIOB) = (CRH(GPIOB) & 0xffff00ffu) | 0xee00u;

	setup(I2C1);
	out[0] = 0x00;
	out[1] = 0x10;
	out[2] = 0xde;
	out[3] = 0xad;
	out[4] = 0xbe;
	out[5] = 0xef;
	transfer(I2C1, 0x50, out, 6, 0, 0);
	in[0] = in[1] = in[2] = in[3] = 0;
	transfer(I2C1, 0x50, out, 2, in, 4);
	say("eeprom", word(in, 4));
	out[1] = 0x11;
	in[0] = 0;
	transfer(I2C1, 0x50, out, 2, in, 1);
	say("one", in[0]);
	in[0] = in[1] = 0;
	transfer(I2C1, 0x50, out, 2, in, 2);
	say("two", word(in, 2));

	out[0] = 0x00;                                  /* the seconds 0, so the minute stands */
	out[1] = 0x00;
	out[2] = 0x45;
	out[3] = 0x12;
	transfer(I2C1, 0x68, out, 4, 0, 0);
	out[0] = 0x01;
	in[0] = in[1] = 0;
	transfer(I2C1, 0x68, out, 1, in, 2);
	say("clock", word(in, 2));
	out[0] = 0x08;
	out[1] = 0x5a;
	out[2] = 0xa5;
	transfer(I2C1, 0x68, out, 3, 0, 0);
	in[0] = in[1] = 0;
	transfer(I2C1, 0x68, out, 1, in, 2);
	say("ram", word(in, 2));

	say("nack", transfer(I2C1, 0x23, 0, 0, 0, 0) & AF);
	say("after", SR2(I2C1));

	/* The interrupts' pending bits, not enabled in the NVIC. */
	NVIC_ICPR(0) = 1u << 31;
	NVIC_ICPR(1) = 1u;
	CR2(I2C1) = 8u | 1u << 9 | 1u << 8;
	CR1(I2C1) = PE | START;
	wait_for(I2C1, SB);
	lines = NVIC_ISPR(0) >> 31 << 4;
	DR(I2C1) = 0x23 << 1;
	wait_for(I2C1, ADDR);
	lines |= NVIC_ISPR(1) & 1u;
	refused(I2C1, 0);
	CR2(I2C1) = 8u;
	say("event", lines);

	CR1(I2C1) = SWRST;
	say("reset", CCR(I2C1));
	CR1(I2C1) = 0;

	setup(I2C2);
	out[0] = 0x00;
	in[0] = in[1] = 0;
	transfer(I2C2, 0x48, out, 1, in, 2);
	say("i2c2", word(in, 2));
	say("done", timeouts);
	for (;;)
		;
}

void reset(void)
{
	(void)main();
	for (;;)
		;
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16])(void) = {
	[0] = (void (*)(void))0x20001000u, [1] = reset,
};
