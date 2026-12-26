/*
 * enc_avr.c -- an Arduino Uno with Microchip's ENC28J60 on its SPI, select on
 * pin 10 and INT on pin 2 (INT0), by the chip's data sheet and no IP stack,
 * under a pc machine of hull's (test/board_test.sh, test/board/enc_avr.py).
 * At 10.9.9.15 and 02:00:00:00:00:15 it answers ARP and ping, woken by INT0.
 * On its UART:
 *   revision 06              EREVID, rev. B7
 *   src clkrdy C lost|kept   CLKRDY at once after SRC, and a MAC register
 *   after 2 ms kept|lost     written then and 2 ms on (erratum 2)
 *   link 1                   PHSTAT2.LSTAT, and again at each change of it
 *   up
 *   arp                      each request for its address answered
 *   ping N                   each echo request answered, its sequence number
 * And for a frame of EtherType 0x88b5 whose first byte is
 *   p   pktif wait, then two frames come: `pktif A B then C D`, PKTIF and
 *       EPKTCNT before and after one PKTDEC (erratum 6);
 *   r   rdpt wait, then two frames come: ERXRDPT written even after the first,
 *       `rdpt even intact|corrupt`, the second's next packet pointer read
 *       there; then `recovered` by RXRST (erratum 14);
 *   t   a frame above MAMXFL aborted, `abort giant G txerif E`; `stuck S`
 *       where the next one is not sent; `txrst sent 1` after TXRST
 *       (errata 12 and 13).
 */
#include <avr/interrupt.h>
#include <avr/io.h>
#include <stdint.h>
#include <string.h>

/* Registers: bank << 5 | address, 0x80 where a MAC or MII one. */
#define MAC 0x80
enum {
	EIE = 0x1b, EIR = 0x1c, ESTAT = 0x1d, ECON2 = 0x1e, ECON1 = 0x1f,
	ERDPTL = 0x00, ERDPTH, EWRPTL, EWRPTH, ETXSTL, ETXSTH, ETXNDL, ETXNDH, ERXSTL, ERXSTH, ERXNDL, ERXNDH,
	ERXRDPTL, ERXRDPTH,
	ERXFCON = 0x38, EPKTCNT = 0x39,
	MACON1 = MAC | 0x40, MACON3 = MAC | 0x42, MACON4 = MAC | 0x43, MABBIPG = MAC | 0x44, MAIPGL = MAC | 0x46,
	MAIPGH = MAC | 0x47, MAMXFLL = MAC | 0x4a, MAMXFLH = MAC | 0x4b, MICMD = MAC | 0x52, MIREGADR = MAC | 0x54,
	MIWRL = MAC | 0x56, MIWRH = MAC | 0x57, MIRDL = MAC | 0x58, MIRDH = MAC | 0x59,
	MAADR5 = MAC | 0x60, MAADR6 = MAC | 0x61, MAADR3 = MAC | 0x62, MAADR4 = MAC | 0x63, MAADR1 = MAC | 0x64,
	MAADR2 = MAC | 0x65, MISTAT = MAC | 0x6a, EREVID = 0x72,
};
enum { PKTIF = 0x40, LINKIF = 0x10, TXIF = 0x08, TXERIF = 0x02 };
enum { TXRST = 0x80, RXRST = 0x40, TXRTS = 0x08, RXEN = 0x04 };
enum { PKTDEC = 0x40 };
enum { PHCON2 = 0x10, PHSTAT2 = 0x11, PHIE = 0x12, PHIR = 0x13 };

#define RX_START 0x0000
#define RX_END   0x19ff
#define TX_START 0x1a00

static const uint8_t own_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x15 };
static const uint8_t own_ip[4] = { 10, 9, 9, 15 };
static uint8_t frame[200];
static uint16_t next_packet = RX_START;
static volatile uint8_t fired = 1;

ISR(INT0_vect)
{
	fired = 1;
}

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

static void hex(uint8_t value)
{
	put("0123456789abcdef"[value >> 4]);
	put("0123456789abcdef"[value & 15]);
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

static void wait(uint16_t ms)
{
	const uint16_t from = milliseconds();

	while ((uint16_t)(milliseconds() - from) < ms)
		;
}

/* --- the chip, by its seven instructions --------------------------------------- */

static uint8_t spi(uint8_t out)
{
	SPDR = out;
	while (!(SPSR & (1 << SPIF)))
		;
	return SPDR;
}

static void select(void)
{
	PORTB &= ~(1 << PB2);
}

static void deselect(void)
{
	PORTB |= 1 << PB2;
}

static void op(uint8_t code, uint8_t value)
{
	select();
	spi(code);
	spi(value);
	deselect();
}

static void bank(uint8_t reg)
{
	if ((reg & 0x1f) < 0x1b) {
		op(0xa0 | ECON1, 0x03);
		op(0x80 | ECON1, (reg >> 5) & 3);
	}
}

static uint8_t rcr(uint8_t reg)
{
	uint8_t value;

	bank(reg);
	select();
	spi(reg & 0x1f);
	if (reg & MAC)
		spi(0);         /* a MAC or MII register's dummy byte */
	value = spi(0);
	deselect();
	return value;
}

static void wcr(uint8_t reg, uint8_t value)
{
	bank(reg);
	op(0x40 | (reg & 0x1f), value);
}

static void wcr16(uint8_t reg, uint16_t value)
{
	wcr(reg, (uint8_t)value);
	wcr((uint8_t)(reg + 1), (uint8_t)(value >> 8));
}

static void bfs(uint8_t reg, uint8_t mask)
{
	bank(reg);
	op(0x80 | (reg & 0x1f), mask);
}

static void bfc(uint8_t reg, uint8_t mask)
{
	bank(reg);
	op(0xa0 | (reg & 0x1f), mask);
}

static void rbm(uint8_t *to, uint16_t length)
{
	select();
	spi(0x3a);
	while (length-- > 0)
		*to++ = spi(0);
	deselect();
}

static void wbm(const uint8_t *from, uint16_t length)
{
	select();
	spi(0x7a);
	while (length-- > 0)
		spi(*from++);
	deselect();
}

static void mii_wait(void)
{
	while (rcr(MISTAT) & 1)
		;
}

static uint16_t phy_read(uint8_t reg)
{
	wcr(MIREGADR, reg);
	wcr(MICMD, 1);
	mii_wait();
	wcr(MICMD, 0);
	return (uint16_t)(rcr(MIRDL) | rcr(MIRDH) << 8);
}

static void phy_write(uint8_t reg, uint16_t value)
{
	wcr(MIREGADR, reg);
	wcr(MIWRL, (uint8_t)value);
	wcr(MIWRH, (uint8_t)(value >> 8));
	mii_wait();
}

/* --- receiving and sending ------------------------------------------------------- */

static void receiving(void)
{
	wcr16(ERXSTL, RX_START);        /* ERXWRPT follows */
	wcr16(ERXNDL, RX_END);
	wcr16(ERXRDPTL, RX_END);        /* odd, as erratum 14 asks */
	next_packet = RX_START;
	bfs(ECON1, RXEN);
}

/* The packet at next_packet, its frame into `frame` as far as it fits; its
 * length without the CRC; its next packet pointer in `next`. */
static uint16_t take(uint16_t *next)
{
	uint8_t head[6];
	uint16_t length;

	wcr16(ERDPTL, next_packet);
	rbm(head, 6);
	*next = (uint16_t)(head[0] | head[1] << 8);
	length = (uint16_t)((head[2] | head[3] << 8) - 4);
	rbm(frame, length < sizeof frame ? length : sizeof frame);
	return length;
}

/* Given back to the chip: ERXRDPT one before the next packet, odd. */
static void release(uint16_t next)
{
	next_packet = next;
	wcr16(ERXRDPTL, next == RX_START ? RX_END : next - 1);
	bfs(ECON2, PKTDEC);
}

/* Sent: 1, aborted: 2, or 0 where TXRTS was still set 50 ms on. */
static uint8_t send(const uint8_t *from, uint16_t length)
{
	static const uint8_t control = 0;
	uint16_t since;

	wcr16(EWRPTL, TX_START);
	wbm(&control, 1);
	wbm(from, length);
	wcr16(ETXSTL, TX_START);
	wcr16(ETXNDL, TX_START + length);
	bfc(EIR, TXIF | TXERIF);
	bfs(ECON1, TXRTS);
	since = milliseconds();
	while (rcr(ECON1) & TXRTS)
		if ((uint16_t)(milliseconds() - since) > 50)
			return 0;
	return rcr(EIR) & TXERIF ? 2 : 1;
}

static uint16_t sum(const uint8_t *from, uint16_t length)
{
	uint32_t total = 0;

	for (uint16_t i = 0; i < length; i++)
		total += i & 1 ? from[i] : (uint16_t)from[i] << 8;
	while (total >> 16)
		total = (total & 0xffff) + (total >> 16);
	return (uint16_t)~total;
}

static void answer_arp(void)
{
	if (frame[21] != 1 || memcmp(frame + 38, own_ip, 4) != 0)
		return;
	memcpy(frame, frame + 22, 6);
	memcpy(frame + 6, own_mac, 6);
	frame[21] = 2;
	memcpy(frame + 32, frame + 22, 10);     /* the asker's address and IP */
	memcpy(frame + 22, own_mac, 6);
	memcpy(frame + 28, own_ip, 4);
	if (send(frame, 42) == 1)
		say("arp\n");
}

static void answer_ping(uint16_t length)
{
	const uint16_t ip_length = (uint16_t)(frame[16] << 8 | frame[17]);
	const uint8_t header = (uint8_t)((frame[14] & 15) * 4);
	uint8_t peer[4];
	uint16_t check;

	if (frame[23] != 1 || memcmp(frame + 30, own_ip, 4) != 0 || frame[14 + header] != 8 ||
	    14u + ip_length > length || 14u + ip_length > sizeof frame)
		return;
	memcpy(frame, frame + 6, 6);
	memcpy(frame + 6, own_mac, 6);
	memcpy(peer, frame + 26, 4);
	memcpy(frame + 26, own_ip, 4);
	memcpy(frame + 30, peer, 4);
	frame[22] = 64;
	frame[24] = frame[25] = 0;
	check = sum(frame + 14, header);
	frame[24] = (uint8_t)(check >> 8);
	frame[25] = (uint8_t)check;
	frame[14 + header] = 0;
	frame[16 + header] = frame[17 + header] = 0;
	check = sum(frame + 14 + header, ip_length - header);
	frame[16 + header] = (uint8_t)(check >> 8);
	frame[17 + header] = (uint8_t)check;
	if (send(frame, 14 + ip_length) == 1) {
		say("ping ");
		number((uint16_t)(frame[20 + header] << 8 | frame[21 + header]));
		put('\n');
	}
}

/* Until EPKTCNT is `count`, 10 s at most. */
static uint8_t until_packets(uint8_t count)
{
	const uint16_t since = milliseconds();

	while (rcr(EPKTCNT) < count)
		if ((uint16_t)(milliseconds() - since) > 10000)
			return 0;
	return 1;
}

static void test_pktif(void)
{
	uint8_t before, count;
	uint16_t next;

	say("pktif wait\n");
	if (!until_packets(2)) {
		say("pktif none\n");
		return;
	}
	before = rcr(EIR) & PKTIF ? 1 : 0;
	count = rcr(EPKTCNT);
	take(&next);
	release(next);
	say("pktif ");
	number(before);
	put(' ');
	number(count);
	say(" then ");
	number(rcr(EIR) & PKTIF ? 1 : 0);
	put(' ');
	number(rcr(EPKTCNT));
	put('\n');
}

static void test_rdpt(void)
{
	uint8_t head[2];
	uint16_t next, after;

	say("rdpt wait\n");
	if (!until_packets(2)) {
		say("rdpt none\n");
		return;
	}
	take(&next);
	/* What erratum 14 forbids: ERXRDPT at the next packet, even. */
	next_packet = next;
	wcr16(ERXRDPTL, next);
	bfs(ECON2, PKTDEC);
	wcr16(ERDPTL, next_packet);
	rbm(head, 2);
	after = (uint16_t)(head[0] | head[1] << 8);
	say((after & 1) || after > RX_END ? "rdpt even corrupt " : "rdpt even intact ");
	hex(head[1]);
	hex(head[0]);
	put('\n');
	bfs(ECON1, RXRST);
	bfc(ECON1, RXRST);
	receiving();
	say("recovered\n");
}

static void test_abort(void)
{
	uint8_t giant[100], vector[7];
	uint8_t said;

	memset(giant, 0, sizeof giant);
	memset(giant, 0xff, 6);
	memcpy(giant + 6, own_mac, 6);
	giant[12] = 0x88;
	giant[13] = 0xb5;
	memcpy(giant + 14, "giant", 5);
	wcr16(MAMXFLL, 64);
	said = send(giant, sizeof giant);
	wcr16(ERDPTL, TX_START + sizeof giant + 1);
	rbm(vector, 7);
	say("abort giant ");
	number(vector[3] & 0x40 ? 1 : 0);
	say(" txerif ");
	number(said == 2);
	put('\n');
	wcr16(MAMXFLL, 1518);
	bfc(ESTAT, 0x02);
	memcpy(giant + 14, "after abort", 11);
	said = send(giant, 60);
	say("stuck ");
	number(said == 0);
	put('\n');
	bfs(ECON1, TXRST);
	bfc(ECON1, TXRST);
	memcpy(giant + 14, "after txrst", 11);
	said = send(giant, 60);
	say("txrst sent ");
	number(said == 1);
	put('\n');
}

static void link(void)
{
	say("link ");
	number(phy_read(PHSTAT2) & 0x0400 ? 1 : 0);
	put('\n');
}

static void service(void)
{
	uint16_t length, next;

	if (rcr(EIR) & LINKIF) {
		phy_read(PHIR);         /* which clears LINKIF */
		link();
	}
	/* EPKTCNT, not PKTIF, which erratum 6 can lose. */
	while (rcr(EPKTCNT) != 0) {
		length = take(&next);
		release(next);
		if (length < 14)
			continue;
		if (frame[12] == 0x08 && frame[13] == 0x06 && length >= 42)
			answer_arp();
		else if (frame[12] == 0x08 && frame[13] == 0x00 && length >= 34)
			answer_ping(length);
		else if (frame[12] == 0x88 && frame[13] == 0xb5 && frame[14] == 'p')
			test_pktif();
		else if (frame[12] == 0x88 && frame[13] == 0xb5 && frame[14] == 'r')
			test_rdpt();
		else if (frame[12] == 0x88 && frame[13] == 0xb5 && frame[14] == 't')
			test_abort();
	}
}

int main(void)
{
	uint8_t clock;

	UBRR0 = 0;
	UCSR0B = 1 << TXEN0;
	TCCR0A = 1 << WGM01;
	OCR0A = 249;
	TCCR0B = 1 << CS01 | 1 << CS00;
	PORTB = 1 << PB2;
	DDRB = 1 << PB2 | 1 << PB3 | 1 << PB5;
	SPCR = 1 << SPE | 1 << MSTR;
	SPSR = 1 << SPI2X;
	PORTD = 1 << PD2;               /* INT's pull-up */
	while (!(rcr(ESTAT) & 1))
		;
	say("revision ");
	hex(rcr(EREVID));
	put('\n');

	/* Erratum 2: after SRC, CLKRDY is no answer; 1 ms is. */
	select();
	spi(0xff);
	deselect();
	clock = rcr(ESTAT) & 1;
	wcr(MAADR1, 0x55);
	say("src clkrdy ");
	number(clock);
	say(rcr(MAADR1) == 0x55 ? " kept\n" : " lost\n");
	wait(2);
	wcr(MAADR1, 0x55);
	say(rcr(MAADR1) == 0x55 ? "after 2 ms kept\n" : "after 2 ms lost\n");

	receiving();
	wcr(ERXFCON, 0xa1);             /* unicast, CRC, broadcast */
	wcr(MACON1, 0x0d);
	wcr(MACON3, 0x32);              /* padded to 60 with a CRC, length checked */
	wcr(MACON4, 0x40);
	wcr16(MAMXFLL, 1518);
	wcr(MABBIPG, 0x12);
	wcr(MAIPGL, 0x12);
	wcr(MAIPGH, 0x0c);
	wcr(MAADR1, own_mac[0]);
	wcr(MAADR2, own_mac[1]);
	wcr(MAADR3, own_mac[2]);
	wcr(MAADR4, own_mac[3]);
	wcr(MAADR5, own_mac[4]);
	wcr(MAADR6, own_mac[5]);
	phy_write(PHCON2, 0x0100);
	phy_write(PHIE, 0x0012);
	link();
	bfc(EIR, 0xff);
	wcr(EIE, 0xd0);                 /* INTIE, PKTIE, LINKIE */
	EICRA = 1 << ISC01;             /* INT0 on its falling edge */
	EIMSK = 1 << INT0;
	sei();
	say("up\n");
	for (;;) {
		milliseconds();
		if (!fired)
			continue;
		fired = 0;
		service();
		/* Anything still asserted makes an edge again. */
		bfc(EIE, 0x80);
		bfs(EIE, 0x80);
	}
}
