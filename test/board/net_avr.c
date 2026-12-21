/*
 * net_avr.c -- an Arduino Uno with an Ethernet Shield 2, WIZnet's W5500 on its
 * SPI, by the chip's data sheet, under a pc machine of hull's
 * (test/board_test.sh). At 10.0.2.15 of the machine's network, on its UART:
 *   version 04      the chip's
 *   up              UDP and TCP both listen on port 7, and send back what comes
 * A datagram "tcp PORT" has it connect to PORT of 10.0.2.2 and send "hello", and
 * what that answers is a line, then `closed`; one "lost" has it send to an
 * address nobody has, and `timeout MS` is how long the chip asked for it.
 */
#include <avr/io.h>
#include <stdint.h>
#include <string.h>

#define COMMON  0x00
#define REGS(n) (uint8_t)((n) << 5 | 1 << 3)
#define TX(n)   (uint8_t)((n) << 5 | 2 << 3)
#define RX(n)   (uint8_t)((n) << 5 | 3 << 3)
enum { MR = 0, CR = 1, IR = 2, SR = 3, PORT = 4, DIPR = 0x0c, DPORT = 0x10, FSR = 0x20, TX_WR = 0x24, RSR = 0x26, RX_RD = 0x28 };
enum { OPEN = 1, LISTEN = 2, CONNECT = 4, DISCON = 8, CLOSE = 0x10, SEND = 0x20, RECV = 0x40 };

static uint8_t bytes[600];

static void put(char c)
{
	while (!(UCSR0A & (1 << UDRE0)))
		;
	UDR0 = c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void number(uint16_t value)
{
	char digits[6], *at = digits + 5;

	*at = '\0';
	do
		*--at = (char)('0' + value % 10);
	while ((value /= 10) != 0);
	say(at);
}

static uint8_t spi(uint8_t out)
{
	SPDR = out;
	while (!(SPSR & (1 << SPIF)))
		;
	return SPDR;
}

static void frame(uint8_t block, uint16_t at, uint8_t write)
{
	PORTB &= ~(1 << PB2);
	spi(at >> 8);
	spi((uint8_t)at);
	spi(block | write << 2);
}

static void end(void)
{
	PORTB |= 1 << PB2;
}

static void set(uint8_t block, uint16_t at, const void *from, uint16_t length)
{
	const uint8_t *byte = from;

	frame(block, at, 1);
	while (length-- > 0)
		spi(*byte++);
	end();
}

static void get(uint8_t block, uint16_t at, void *to, uint16_t length)
{
	uint8_t *byte = to;

	frame(block, at, 0);
	while (length-- > 0)
		*byte++ = spi(0);
	end();
}

static void set8(uint8_t block, uint16_t at, uint8_t value)
{
	set(block, at, &value, 1);
}

static uint8_t get8(uint8_t block, uint16_t at)
{
	uint8_t value;

	get(block, at, &value, 1);
	return value;
}

static void set16(uint8_t block, uint16_t at, uint16_t value)
{
	const uint8_t both[2] = { (uint8_t)(value >> 8), (uint8_t)value };

	set(block, at, both, 2);
}

/* Read until twice the same, as the data sheet asks for a size. */
static uint16_t get16(uint8_t block, uint16_t at)
{
	uint8_t a[2], b[2];

	get(block, at, a, 2);
	for (;;) {
		get(block, at, b, 2);
		if (a[0] == b[0] && a[1] == b[1])
			return (uint16_t)(a[0] << 8 | a[1]);
		memcpy(a, b, 2);
	}
}

static void command(uint8_t n, uint8_t what)
{
	set8(REGS(n), CR, what);
	while (get8(REGS(n), CR) != 0)
		;
}

static void open(uint8_t n, uint8_t mode, uint16_t port)
{
	set8(REGS(n), MR, mode);
	set16(REGS(n), PORT, port);
	command(n, OPEN);
}

/* Sent, and what the chip said of it: SENDOK 0x10 or TIMEOUT 0x08. */
static uint8_t send(uint8_t n, const void *from, uint16_t length)
{
	const uint16_t at = get16(REGS(n), TX_WR);
	uint8_t said;

	while (get16(REGS(n), FSR) < length)
		;
	set(TX(n), at, from, length);
	set16(REGS(n), TX_WR, at + length);
	command(n, SEND);
	while (!((said = get8(REGS(n), IR)) & 0x18) && get8(REGS(n), SR) != 0)
		;
	set8(REGS(n), IR, 0x18);
	return said & 0x18;
}

static void receive(uint8_t n, void *to, uint16_t length)
{
	const uint16_t at = get16(REGS(n), RX_RD);

	get(RX(n), at, to, length);
	set16(REGS(n), RX_RD, at + length);
	command(n, RECV);
}

static uint16_t milliseconds(void)
{
	static uint16_t passed;

	while (TIFR0 & (1 << OCF0A)) {
		TIFR0 = 1 << OCF0A;
		passed++;
	}
	return passed;
}

static void client(uint16_t port)
{
	static const uint8_t host[4] = { 10, 0, 2, 2 };
	uint16_t length;
	uint8_t state;

	open(2, 1, 3000);
	set(REGS(2), DIPR, host, 4);
	set16(REGS(2), DPORT, port);
	command(2, CONNECT);
	while ((state = get8(REGS(2), SR)) != 0x17 && state != 0)
		;
	if (state == 0) {
		say("refused\n");
		return;
	}
	send(2, "hello\n", 6);
	while ((state = get8(REGS(2), SR)) == 0x17 || get16(REGS(2), RSR) != 0) {
		length = get16(REGS(2), RSR);
		if (length > sizeof bytes)
			length = sizeof bytes;
		if (length == 0)
			continue;
		receive(2, bytes, length);
		for (uint16_t i = 0; i < length; i++)
			put((char)bytes[i]);
	}
	command(2, DISCON);
	while (get8(REGS(2), SR) != 0)
		;
	say("closed\n");
}

static void lost(void)
{
	static const uint8_t nobody[4] = { 10, 0, 2, 77 };
	uint16_t from;
	uint8_t said;

	open(3, 2, 9);
	set(REGS(3), DIPR, nobody, 4);
	set16(REGS(3), DPORT, 9);
	set16(REGS(3), TX_WR, 1);
	from = milliseconds();
	command(3, SEND);
	while (!((said = get8(REGS(3), IR)) & 0x18))
		milliseconds();
	say(said & 0x08 ? "timeout " : "sent ");
	number(milliseconds() - from);
	put('\n');
	command(3, CLOSE);
}

int main(void)
{
	/* MR is set apart, then GAR, SUBR, SHAR and SIPR in one frame. */
	static const uint8_t address[] = { 10, 0, 2, 2, 255, 255, 255, 0, 2, 0, 0, 0, 0, 7, 10, 0, 2, 15 };
	uint16_t length;
	uint8_t state;

	UBRR0 = 0;
	UCSR0B = 1 << TXEN0;
	TCCR0A = 1 << WGM01;
	OCR0A = 249;
	TCCR0B = 1 << CS01 | 1 << CS00;
	PORTB = 1 << PB2;
	DDRB = 1 << PB2 | 1 << PB3 | 1 << PB5;
	SPCR = 1 << SPE | 1 << MSTR;
	SPSR = 1 << SPI2X;
	set8(COMMON, 0, 0x80);
	while (get8(COMMON, 0) & 0x80)
		;
	say("version 0");
	number(get8(COMMON, 0x39));
	put('\n');
	set(COMMON, 1, address, sizeof address);
	while (!(get8(COMMON, 0x2e) & 1))
		;
	open(0, 2, 7);
	open(1, 1, 7);
	command(1, LISTEN);
	say("up\n");
	for (;;) {
		milliseconds();
		if (get16(REGS(0), RSR) >= 8) {
			uint8_t before[8];

			receive(0, before, 8);
			length = (uint16_t)(before[6] << 8 | before[7]);
			if (length > sizeof bytes - 1)
				length = sizeof bytes - 1;
			receive(0, bytes, length);
			bytes[length] = '\0';
			set(REGS(0), DIPR, before, 6);
			send(0, bytes, length);
			if (memcmp(bytes, "tcp ", 4) == 0) {
				uint16_t port = 0;

				for (uint8_t *digit = bytes + 4; *digit >= '0' && *digit <= '9'; digit++)
					port = port * 10u + (uint16_t)(*digit - '0');
				client(port);
			} else if (strcmp((char *)bytes, "lost") == 0) {
				lost();
			}
		}
		state = get8(REGS(1), SR);
		if ((state == 0x17 || state == 0x1c) && (length = get16(REGS(1), RSR)) != 0) {
			if (length > sizeof bytes)
				length = sizeof bytes;
			receive(1, bytes, length);
			send(1, bytes, length);
		} else if (state == 0x1c) {
			command(1, DISCON);
		} else if (state == 0) {
			open(1, 1, 7);
			command(1, LISTEN);
		}
	}
}
