/*
 * can_avr.c -- an Arduino Uno with Microchip's MCP2515 on its SPI, select on
 * pin 10 and INT on pin 2, a 16 MHz crystal and 500 kbit/s, by the chip's
 * data sheet, under a pc machine of hull's (test/board_test.sh,
 * test/board/can_parts.py). can_l4.c does the same on an STM32L475. On its
 * UART:
 *   reset 80        CANSTAT after the SPI's reset: configuration mode
 *   filter 1        of 123 and 124 sent to itself in loopback, one let in
 *   up 00           on the bus, CANSTAT
 *   deaf N over F   at a frame of id 7E0: half a second without reading, then
 *                   the frames held and EFLG, whose 80 and 40 are overruns
 *   flags F         EFLG, at each change of it
 * A byte on the UART sends the frame 301#55. A frame whose id ends in 0 is
 * sent back with the id one higher.
 */
#include <avr/io.h>
#include <stdint.h>
#include <string.h>

enum { RESET = 0xc0, READ = 0x03, WRITE = 0x02, BIT_MODIFY = 0x05 };
enum { RXF0SIDH = 0x00, CANSTAT = 0x0e, CANCTRL = 0x0f, RXM0SIDH = 0x20, RXM1SIDH = 0x24, CNF3 = 0x28, CANINTE = 0x2b,
       CANINTF = 0x2c, EFLG = 0x2d, TXB0CTRL = 0x30, RXB0CTRL = 0x60, RXB1CTRL = 0x70 };
#define LOOPBACK 0x40
#define TXREQ    0x08
#define INT_LOW  (!(PIND & _BV(PD2)))

static void put(char c)
{
	while (!(UCSR0A & _BV(UDRE0)))
		;
	UDR0 = (uint8_t)c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void hex(uint8_t v)
{
	put("0123456789ABCDEF"[v >> 4]);
	put("0123456789ABCDEF"[v & 15]);
}

/* A millisecond or near it, by timer 1 at 2 MHz. */
static void wait_ms(uint16_t ms)
{
	while (ms-- > 0) {
		TCNT1 = 0;
		while (TCNT1 < 2000)
			;
	}
}

static uint8_t swap(uint8_t v)
{
	SPDR = v;
	while (!(SPSR & _BV(SPIF)))
		;
	return SPDR;
}

static void read_from(uint8_t address, uint8_t *to, uint8_t n)
{
	PORTB &= ~_BV(PB2);
	swap(READ);
	swap(address);
	while (n-- > 0)
		*to++ = swap(0);
	PORTB |= _BV(PB2);
}

static uint8_t get(uint8_t address)
{
	uint8_t v;

	read_from(address, &v, 1);
	return v;
}

static void write_to(uint8_t address, const uint8_t *from, uint8_t n)
{
	PORTB &= ~_BV(PB2);
	swap(WRITE);
	swap(address);
	while (n-- > 0)
		swap(*from++);
	PORTB |= _BV(PB2);
}

static void set(uint8_t address, uint8_t v)
{
	write_to(address, &v, 1);
}

static void clear_bits(uint8_t address, uint8_t mask)
{
	PORTB &= ~_BV(PB2);
	swap(BIT_MODIFY);
	swap(address);
	swap(mask);
	swap(0);
	PORTB |= _BV(PB2);
}

/* 13 bytes as both buffers hold them: SIDH, SIDL, EID8, EID0, DLC, data. */
static void send(const uint8_t *frame)
{
	for (uint8_t tries = 0; get(TXB0CTRL) & TXREQ; tries++) {
		if (tries == 200)
			return;
		wait_ms(1);
	}
	write_to(TXB0CTRL + 1, frame, 13);
	set(TXB0CTRL, TXREQ);
}

static void mode(uint8_t wanted)
{
	set(CANCTRL, wanted);
	while ((get(CANSTAT) & 0xe0) != wanted)
		;
}

static uint8_t loopback(void)
{
	static const uint8_t timing[3] = { 0x02, 0xb4, 0x00 }, all[4] = { 0xff, 0xe0, 0, 0 };
	uint8_t              frame[13] = { 0x24, 0x60, 0, 0, 1, 0x55 }, seen = 0;

	write_to(CNF3, timing, 3);
	write_to(RXM0SIDH, all, 4);
	write_to(RXM1SIDH, all, 4);
	write_to(RXF0SIDH, frame, 4);
	mode(LOOPBACK);
	send(frame);
	frame[1] = 0x80;
	send(frame);
	wait_ms(5);
	for (uint8_t i = 0; i < 2; i++)
		seen += get(CANINTF) >> i & 1;
	clear_bits(CANINTF, 0xff);
	return seen;
}

/* Whether a frame was waiting; frame then holds it. */
static uint8_t heard(uint8_t *frame)
{
	uint8_t which = get(CANINTF) & 3;

	if (which == 0)
		return 0;
	which = which & 1 ? 0 : 1;
	read_from((uint8_t)(RXB0CTRL + 16 * which + 1), frame, 13);
	clear_bits(CANINTF, (uint8_t)(1 << which));
	return 1;
}

int main(void)
{
	uint8_t frame[13], flags = 0, now;

	UCSR0A = _BV(U2X0);
	UBRR0 = 16;
	UCSR0B = _BV(TXEN0) | _BV(RXEN0);
	TCCR1B = _BV(CS11);
	PORTB |= _BV(PB2);
	DDRB |= _BV(PB2) | _BV(PB3) | _BV(PB5);
	PORTD |= _BV(PD2);
	SPCR = _BV(SPE) | _BV(MSTR);
	PORTB &= ~_BV(PB2);
	swap(RESET);
	PORTB |= _BV(PB2);
	wait_ms(1);
	say("reset ");
	hex(get(CANSTAT));
	say("\r\nfilter ");
	put((char)('0' + loopback()));
	/* Everything let in, the first buffer's overflow into the second. */
	mode(0x80);
	set(RXB0CTRL, 0x64);
	set(RXB1CTRL, 0x60);
	set(CANINTE, 0x03);
	mode(0);
	say("\r\nup ");
	hex(get(CANSTAT));
	say("\r\n");
	for (;;) {
		if (INT_LOW && heard(frame)) {
			if (frame[0] == 0xfc && frame[1] == 0) {
				uint8_t held = 0;

				wait_ms(500);
				now = get(EFLG);
				while (heard(frame))
					held++;
				say("deaf ");
				put((char)('0' + held));
				say(" over ");
				hex(now);
				say("\r\n");
				clear_bits(EFLG, 0xc0);
				continue;
			}
			/* A standard request is told by SRR, an extended one by RTR. */
			if (!(frame[1] & 0x08) && (frame[1] & 0x10))
				frame[4] |= 0x40;
			if (frame[1] & 0x08) {
				if ((frame[3] & 15) != 0)
					continue;
				frame[3] |= 1;
			} else {
				if ((frame[0] & 1) != 0 || (frame[1] & 0xe0) != 0)
					continue;
				frame[1] = 0x20;
			}
			send(frame);
		}
		if (UCSR0A & _BV(RXC0)) {
			static const uint8_t own[13] = { 0x60, 0x20, 0, 0, 1, 0x55 };

			(void)UDR0;
			send(own);
		}
		now = get(EFLG);
		if (now != flags) {
			flags = now;
			say("flags ");
			hex(flags);
			say("\r\n");
		}
	}
}
