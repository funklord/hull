/*
 * onewire.c -- a DS18B20 on a pin of an Arduino Uno's (PC1, its A1) or an
 * STM32L475's (B-L475E-IOT01A, PB2), by its data sheet and the chips'
 * registers, under a pc machine of hull's (test/board_test.sh). The Uno makes
 * the pin an output to pull the line down and an input to let it go; the L475
 * leaves it an open drain. On the UART, at the start and at each byte got:
 *   rom 2801004C4C55485D   the part's number, as it sends it
 *   took 750               ms from the conversion asked for to its end
 *   raw 0150               the temperature in sixteenths of a degree
 * or `nobody` where no part answers the reset.
 */
#include <stdint.h>

#ifdef __AVR__
#include <avr/interrupt.h>
#include <avr/io.h>

/* Half microseconds, timer 1 at 2 MHz. */
#define PER_US 2u
static uint16_t ticks(void) { return TCNT1; }
static void     pull(void) { DDRC |= _BV(PC1); }
static void     let_go(void) { DDRC &= (uint8_t)~_BV(PC1); }
static uint8_t  high(void) { return (PINC & _BV(PC1)) != 0; }
static uint8_t  got(void) { return (UCSR0A & _BV(RXC0)) && (UDR0 | 1u); }

static void put(char c)
{
	while (!(UCSR0A & _BV(UDRE0)))
		;
	UDR0 = (uint8_t)c;
}

static void set_up(void)
{
	TCCR1B = _BV(CS11);
	UBRR0L = 103;           /* 9600 baud */
	UCSR0B = _BV(RXEN0) | _BV(TXEN0);
	PORTC &= (uint8_t)~_BV(PC1);
}
#else
#define REG(address) (*(volatile uint32_t *)(address))
#define USART_CR1    REG(0x40013800u)
#define USART_BRR    REG(0x4001380cu)
#define USART_ISR    REG(0x4001381cu)
#define USART_RDR    REG(0x40013824u)
#define USART_TDR    REG(0x40013828u)
#define AHB2ENR      REG(0x4002104cu)
#define APB2ENR      REG(0x40021060u)
#define MODER_A      REG(0x48000000u)
#define AFRH_A       REG(0x48000024u)
#define MODER_B      REG(0x48000400u)
#define OTYPER_B     REG(0x48000404u)
#define IDR_B        REG(0x48000410u)
#define BSRR_B       REG(0x48000418u)
#define SYST_CSR     REG(0xe000e010u)
#define SYST_RVR     REG(0xe000e014u)
#define SYST_CVR     REG(0xe000e018u)

/* SysTick at the 4 MHz the chip starts with, which counts down. */
#define PER_US 4u
static uint16_t ticks(void) { return (uint16_t)-SYST_CVR; }
static void     pull(void) { BSRR_B = 1u << 18; }
static void     let_go(void) { BSRR_B = 1u << 2; }
static uint8_t  high(void) { return (IDR_B >> 2) & 1u; }
static uint8_t  got(void) { return (USART_ISR & 0x20u) && ((uint8_t)USART_RDR | 1u); }

static void put(char c)
{
	while (!(USART_ISR & 0x80u))
		;
	USART_TDR = (uint8_t)c;
}

static void set_up(void)
{
	AHB2ENR |= 3u;
	APB2ENR |= 1u << 14;
	MODER_A = (MODER_A & ~(0xfu << 18)) | 0xau << 18;       /* PA9 and PA10, USART1 */
	AFRH_A = (AFRH_A & ~0xff0u) | 0x770u;
	let_go();
	OTYPER_B |= 1u << 2;
	MODER_B = (MODER_B & ~(3u << 4)) | 1u << 4;
	USART_BRR = 35u;                                        /* 115200 baud */
	USART_CR1 = 0xdu;
	SYST_RVR = 0xffffu;
	SYST_CVR = 0u;
	SYST_CSR = 5u;
}
#endif

static void wait(uint16_t us)
{
	const uint16_t from = ticks();

	while ((uint16_t)(ticks() - from) < (uint16_t)(us * PER_US))
		;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void hex(uint8_t v)
{
	put("0123456789ABCDEF"[v >> 4]);
	put("0123456789ABCDEF"[v & 15u]);
}

static uint8_t reset_line(void)
{
	uint8_t answered;

	pull();
	wait(500);
	let_go();
	wait(70);
	answered = !high();
	wait(430);
	return answered;
}

/* A slot, 1 let go after 3 us and read at 12, 0 held for 65. */
static uint8_t slot(uint8_t bit)
{
	uint8_t was;

	pull();
	wait(3);
	if (bit)
		let_go();
	wait(9);
	was = high();
	wait(53);
	let_go();
	wait(5);
	return was;
}

static uint8_t byte(uint8_t out)
{
	uint8_t in = 0u;

	for (uint8_t i = 0u; i < 8u; i++)
		in |= (uint8_t)(slot((out >> i) & 1u) << i);
	return in;
}

int main(void)
{
	set_up();
	for (;;) {
		uint16_t ms = 0u;
		uint8_t  low;

		if (!reset_line()) {
			say("nobody\n");
		} else {
			say("rom ");
			(void)byte(0x33u);
			for (uint8_t i = 0u; i < 8u; i++)
				hex(byte(0xffu));
			(void)byte(0x44u);
			while (ms < 1000u && !slot(1u)) {
				wait(930);      /* and a slot of 70 */
				ms++;
			}
			say("\ntook ");
			for (uint16_t of = 100u; of > 0u; of /= 10u)
				put((char)('0' + ms / of % 10u));
			(void)reset_line();
			(void)byte(0xccu);
			(void)byte(0xbeu);
			low = byte(0xffu);
			say("\nraw ");
			hex(byte(0xffu));
			hex(low);
			say("\n");
		}
		while (!got())
			;
	}
}

#ifndef __AVR__
void reset(void);

void reset(void)
{
	(void)main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16])(void) = {
	[0] = (void (*)(void))0x20001000u, [1] = reset,
};
#endif
