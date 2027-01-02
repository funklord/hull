/*
 * card_avr.c -- an Arduino Uno with an Ethernet Shield 2: its W5500, selected by
 * pin 10, and the SD card in its socket, by pin 4, on one SPI, under a pc
 * machine of hull's (test/board_test.sh). On its UART:
 *   chip 04        the W5500's VERSIONR
 *   card 01 00     CMD0's R1, and ACMD41's in the end
 *   block TEXT     the first block's first line
 *   chip 04        the W5500's again: neither answers for the other
 */
#include <avr/io.h>
#include <stdint.h>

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
	put("0123456789abcdef"[v >> 4]);
	put("0123456789abcdef"[v & 15]);
}

static uint8_t swap(uint8_t v)
{
	SPDR = v;
	while (!(SPSR & _BV(SPIF)))
		;
	return SPDR;
}

static void chip(void)
{
	PORTB &= ~_BV(PB2);
	swap(0x00);
	swap(0x39);
	swap(0x00);
	const uint8_t version = swap(0);
	PORTB |= _BV(PB2);
	say("chip ");
	hex(version);
	say("\r\n");
}

static uint8_t command(uint8_t number, uint8_t first, uint8_t last, uint8_t crc)
{
	uint8_t r1 = 0xff;

	swap(0x40 | number);
	swap(first);
	swap(0);
	swap(last >> 7);
	swap(last);
	swap(crc);
	for (uint8_t i = 0; i < 9 && r1 & 0x80; i++)
		r1 = swap(0xff);
	return r1;
}

int main(void)
{
	uint8_t r1;
	uint8_t c;

	UBRR0 = 8;
	UCSR0B = _BV(TXEN0);
	PORTB |= _BV(PB2);
	PORTD |= _BV(PD4);
	DDRB |= _BV(PB2) | _BV(PB3) | _BV(PB5);
	DDRD |= _BV(PD4);
	SPCR = _BV(SPE) | _BV(MSTR);
	chip();
	for (uint8_t i = 0; i < 10; i++)
		swap(0xff);
	PORTD &= ~_BV(PD4);
	r1 = command(0, 0, 0, 0x95);
	say("card ");
	hex(r1);
	/* CMD8's argument is 0x1aa, whose bit 8 `command` makes of its last. */
	command(8, 0, 0xaa, 0x87);
	for (uint8_t i = 0; i < 4; i++)
		swap(0xff);
	for (uint16_t i = 0; i < 20000 && r1 != 0; i++) {
		command(55, 0, 0, 1);
		r1 = command(41, 0x40, 0, 1);
	}
	put(' ');
	hex(r1);
	say("\r\nblock ");
	command(17, 0, 0, 1);
	for (uint16_t i = 0; i < 60000 && swap(0xff) != 0xfe; i++)
		;
	for (uint16_t i = 0; i < 514; i++) {
		c = swap(0xff);
		if (r1 == 0 && (c < ' ' || c > '~'))
			r1 = 1;
		else if (r1 == 0)
			put((char)c);
	}
	say("\r\n");
	PORTD |= _BV(PD4);
	swap(0xff);
	chip();
	for (;;)
		;
}
