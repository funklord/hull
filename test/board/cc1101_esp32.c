/*
 * cc1101_esp32.c -- firmware for an ESP32 board with a TI CC1101 on VSPI,
 * as the SmartRC CC1101 library wires one, under hull
 * (test/board_test.sh): CSn on GPIO 5, worked as a GPIO, GDO0 on GPIO 2
 * set to "sync word" (IOCFG0 0x06), GDO2 on GPIO 4 set to "packet received
 * with its CRC good" (IOCFG2 0x07), both polled for a packet heard; a
 * packet sent is over when MARCSTATE leaves TX. It resets the chip by
 * SRES, says "radio PARTNUM VERSION", sets it as the SX1276 boards' FSK
 * firmware built with CC is (lora_esp32.c): 868 MHz, 9.6 kbit/s 2-FSK, a
 * deviation of 9.5 kHz, the sync word d3 91, a length byte and the CRC,
 * RSSI and LQI appended -- then FIRST sends "ping", again every two
 * seconds or so until it hears something, and the other answers
 * what it hears with "pong", each saying "got PAYLOAD", "crc good" where
 * GDO2 said so, "rssi XX lqi XX" from the appended bytes (RSSI as
 * (dBm + 74) * 2), and once each the MARCSTATE it is left in: RX (0d)
 * after sending, by MCSM1's TXOFF_MODE, IDLE (01) after hearing, by its
 * RXOFF_MODE. Bare: SPI by the controller's user command, a byte at a
 * time as Arduino's SPI does.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define UART        0x3ff40000u
#define GPIO        0x3ff44000u
#define SPI3        0x3ff65000u
#define UART_FIFO   REG(UART + 0x00u)
#define UART_STATUS REG(UART + 0x1cu)
#define GPIO_W1TS   REG(GPIO + 0x08u)
#define GPIO_W1TC   REG(GPIO + 0x0cu)
#define GPIO_EN_SET REG(GPIO + 0x24u)
#define GPIO_IN     REG(GPIO + 0x3cu)
#define SPI_CMD     REG(SPI3 + 0x00u)
#define SPI_USER    REG(SPI3 + 0x1cu)
#define SPI_USER2   REG(SPI3 + 0x24u)
#define SPI_MOSI    REG(SPI3 + 0x28u)
#define SPI_MISO    REG(SPI3 + 0x2cu)
#define SPI_W0      REG(SPI3 + 0x80u)
#define SPI_USR     (1u << 18)

#define PIN_CS   5u
#define PIN_GDO0 2u
#define PIN_GDO2 4u

/* The CC1101's header byte: read, burst; its strobes and registers. */
#define READ   0x80u
#define BURST  0x40u
#define SRES   0x30u
#define SRX    0x34u
#define STX    0x35u
#define SIDLE  0x36u
#define SFRX   0x3au
#define SFTX   0x3bu
#define FIFO   0x3fu
#define PARTNUM   0x30u
#define VERSION   0x31u
#define MARCSTATE 0x35u
#define RXBYTES   0x3bu

static void put(char c)
{
	while (((UART_STATUS >> 16) & 0xffu) >= 100u)
		;
	UART_FIFO = (uint8_t)c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void hex(uint8_t value)
{
	put("0123456789abcdef"[value >> 4]);
	put("0123456789abcdef"[value & 15u]);
}

static void pause(unsigned count)
{
	for (volatile unsigned i = 0u; i < count; i++)
		;
}

static int gdo0(void)
{
	return (GPIO_IN >> PIN_GDO0) & 1u;
}

static int gdo2(void)
{
	return (GPIO_IN >> PIN_GDO2) & 1u;
}

static uint8_t spi(uint8_t value)
{
	SPI_W0 = value;
	SPI_MOSI = 7u;
	SPI_MISO = 7u;
	SPI_USER = (1u << 27) | (1u << 28) | 1u;   /* MOSI, MISO, full duplex */
	SPI_CMD = SPI_USR;
	while (SPI_CMD & SPI_USR)
		;
	return (uint8_t)SPI_W0;
}

static void select_chip(void)
{
	GPIO_W1TC = 1u << PIN_CS;
}

static void release_chip(void)
{
	GPIO_W1TS = 1u << PIN_CS;
}

static uint8_t strobe(uint8_t command)
{
	uint8_t status;

	select_chip();
	status = spi(command);
	release_chip();
	return status;
}

static void write_register(uint8_t address, uint8_t value)
{
	select_chip();
	spi(address);
	spi(value);
	release_chip();
}

/* A status register: read with the burst bit, which is what selects it. */
static uint8_t read_status(uint8_t address)
{
	uint8_t value;

	select_chip();
	spi(address | READ | BURST);
	value = spi(0u);
	release_chip();
	return value;
}

static void write_burst(uint8_t address, const uint8_t *values, unsigned count)
{
	select_chip();
	spi(address | BURST);
	for (unsigned i = 0u; i < count; i++)
		spi(values[i]);
	release_chip();
}

static int said_tx;

static void send(const char *payload)
{
	uint8_t  packet[33];
	unsigned n = 0u;

	while (payload[n] != '\0' && n < 32u) {
		packet[1u + n] = (uint8_t)payload[n];
		n++;
	}
	packet[0] = (uint8_t)n;                     /* the length byte */
	strobe(SIDLE);
	strobe(SFTX);
	write_burst(FIFO, packet, 1u + n);
	strobe(STX);
	/* The packet's end by MARCSTATE leaving TX, not by GDO0's fall: on a
	 * loaded host a polling loop can miss the few ms GDO0 is up. */
	while (read_status(MARCSTATE) == 0x13u)
		;
	if (!said_tx) {
		say("after tx ");
		hex(read_status(MARCSTATE));
		say("\r\n");
		said_tx = 1;
	}
}

/* The ROM leaves timer group 0's flash-boot watchdog running, 650 ms from
 * the reset, as a chip's does: ESP-IDF's bootloader stops it, and this image
 * is the bootloader. */
#define TG0_WDTCONFIG0  REG(0x3ff5f048u)
#define TG0_WDTPROTECT  REG(0x3ff5f064u)

static void watchdog_off(void)
{
	TG0_WDTPROTECT = 0x50d83aa1u;
	TG0_WDTCONFIG0 = 0u;
	TG0_WDTPROTECT = 0u;
}

void start(void);

void start(void)
{
	watchdog_off();
	/* By hand: an initialiser would call memset, and there is no libc. */
	uint8_t  frequency[3];
	char     got[40];
	uint8_t  length, rssi, lqi;
	int      crc_good, said_rx = 0;
#ifdef FIRST
	int      heard = 0;
	unsigned waited = 0u;
#endif

	frequency[0] = 0x21u;                       /* 868 MHz: 0x216276 * 26 MHz / 2^16 */
	frequency[1] = 0x62u;
	frequency[2] = 0x76u;
	got[0] = 'g';
	got[1] = 'o';
	got[2] = 't';
	got[3] = ' ';
	SPI_USER2 = 0u;   /* no command phase, as Arduino's SPI starts its bus */
	GPIO_EN_SET = 1u << PIN_CS;
	release_chip();
	pause(1000u);
	strobe(SRES);
	say("radio ");
	hex(read_status(PARTNUM));
	put(' ');
	hex(read_status(VERSION));
	say("\r\n");
	write_register(0x00, 0x07);                 /* IOCFG2: CRC good */
	write_register(0x02, 0x06);                 /* IOCFG0: sync word */
	write_register(0x04, 0xd3);                 /* SYNC1, SYNC0 */
	write_register(0x05, 0x91);
	write_register(0x06, 0x3d);                 /* PKTLEN: 61 at most */
	write_register(0x07, 0x04);                 /* PKTCTRL1: append RSSI and LQI */
	write_register(0x08, 0x05);                 /* PKTCTRL0: CRC, a length byte */
	write_burst(0x0d, frequency, 3u);           /* FREQ2..0, in a burst */
	write_register(0x10, 0xc8);                 /* MDMCFG4: DRATE_E 8 */
	write_register(0x11, 0x83);                 /* MDMCFG3: 9.6 kbit/s */
	write_register(0x12, 0x02);                 /* MDMCFG2: 2-FSK, 16 bits of sync */
	write_register(0x15, 0x24);                 /* DEVIATN: 9.5 kHz */
	write_register(0x17, 0x33);                 /* MCSM1: RX to IDLE, TX to RX */
	strobe(SRX);
	say("listening\r\n");
#ifdef FIRST
	pause(3000000u);
	send("ping");
#endif
	for (;;) {
		/* A packet by GDO0 up (its sync word heard) or GDO2 up (it ended
		 * with its CRC good, until its first byte is read): GDO2 holds,
		 * where GDO0's few ms may pass unseen on a loaded host. */
		if (!gdo0() && !gdo2()) {
#ifdef FIRST
			/* Again every two seconds or so until something is heard:
			 * the other board may not have been listening yet, its
			 * machine started later on a loaded host. */
			pause(100u);
			if (!heard && ++waited >= 20000u) {
				waited = 0u;
				send("ping");
			}
#endif
			continue;
		}
#ifdef FIRST
		heard = 1;
#endif
		while (gdo0())                      /* the packet's end */
			;
		crc_good = gdo2();
		if (!said_rx) {
			say("after rx ");
			hex(read_status(MARCSTATE));
			say("\r\n");
			said_rx = 1;
		}
		if ((read_status(RXBYTES) & 0x7fu) == 0u) {
			strobe(SFRX);
			strobe(SRX);
			continue;
		}
		select_chip();
		spi(FIFO | READ | BURST);
		length = spi(0u);
		for (unsigned i = 0u; i < length; i++) {
			uint8_t byte = spi(0u);

			if (i < 32u)
				got[4u + i] = (char)byte;
		}
		rssi = spi(0u);
		lqi = spi(0u);
		release_chip();
		got[4u + (length < 32u ? length : 32u)] = '\0';
		say(got);
		say("\r\n");
		if (crc_good && (lqi & 0x80u))
			say("crc good\r\n");
		say("rssi ");
		hex(rssi);
		say(" lqi ");
		hex(lqi & 0x7fu);
		say("\r\n");
		strobe(SFRX);
#ifndef FIRST
		pause(200000u);   /* the sender back in receive */
		send("pong");     /* and in RX again, by TXOFF_MODE */
#else
		strobe(SRX);
#endif
	}
}
