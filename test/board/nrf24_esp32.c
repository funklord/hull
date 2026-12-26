/*
 * nrf24_esp32.c -- firmware for ESP32 boards with an nRF24L01+ on VSPI,
 * wired as RF24's examples have it, under hull (test/board_test.sh): CSN
 * on GPIO 5, CE on 4, IRQ (active low) read on 16. Channel 76, 1 Mbit/s,
 * 0 dBm, five-byte addresses, auto-acknowledge with up to 15
 * retransmissions 1.5 ms apart, dynamic payloads and ack payloads.
 *
 * It says "radio CONFIG SETUP_AW" once it has written and read the chip.
 * Built with SENDER, it sends to "hull1" five packets of growing length,
 * "ping 1", "ping 12" and on, each in turn, saying "sent N arc A" for
 * TX_DS with the retransmissions OBSERVE_TX counted, "ack PAYLOAD" for an
 * ack payload heard (RX_DR), and "max_rt N plos P" for MAX_RT, then
 * flushing the packet; then one packet by W_TX_PAYLOAD_NOACK, "noack sent"
 * for its TX_DS. Else it listens on pipe 1 at "hull1", saying "got PAYLOAD
 * pipe P width W rpd R" for each packet, an ack payload "ackN" loaded for
 * the next. Bare: SPI by the controller's user command, a byte at a time,
 * as lora_esp32.c's; the IRQ line polled.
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

#define PIN_CE  4u
#define PIN_CSN 5u
#define PIN_IRQ 16u

#define CONFIG      0x00u
#define EN_AA       0x01u
#define EN_RXADDR   0x02u
#define SETUP_AW    0x03u
#define SETUP_RETR  0x04u
#define RF_CH       0x05u
#define RF_SETUP    0x06u
#define STATUS      0x07u
#define OBSERVE_TX  0x08u
#define RPD         0x09u
#define RX_ADDR_P0  0x0au
#define RX_ADDR_P1  0x0bu
#define TX_ADDR     0x10u
#define DYNPD       0x1cu
#define FEATURE     0x1du

#define RX_DR  0x40u
#define TX_DS  0x20u
#define MAX_RT 0x10u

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

static void select_radio(void)
{
	GPIO_W1TC = 1u << PIN_CSN;
}

static void release_radio(void)
{
	GPIO_W1TS = 1u << PIN_CSN;
}

/* A command alone, its STATUS back. */
static uint8_t command(uint8_t code)
{
	uint8_t status;

	select_radio();
	status = spi(code);
	release_radio();
	return status;
}

static uint8_t read_register(uint8_t address)
{
	uint8_t value;

	select_radio();
	spi(address);
	value = spi(0xffu);
	release_radio();
	return value;
}

static void write_register(uint8_t address, uint8_t value)
{
	select_radio();
	spi((uint8_t)(0x20u | address));
	spi(value);
	release_radio();
}

/* A register of `length` bytes, least significant first, as the chip
 * takes an address. */
static void write_bytes(uint8_t address, const char *bytes, unsigned length)
{
	select_radio();
	spi((uint8_t)(0x20u | address));
	for (unsigned i = 0u; i < length; i++)
		spi((uint8_t)bytes[i]);
	release_radio();
}

/* A payload by `code`: W_TX_PAYLOAD, W_TX_PAYLOAD_NOACK, W_ACK_PAYLOAD. */
static void write_payload(uint8_t code, const char *bytes, unsigned length)
{
	select_radio();
	spi(code);
	for (unsigned i = 0u; i < length; i++)
		spi((uint8_t)bytes[i]);
	release_radio();
}

static int irq_low(void)
{
	return !(GPIO_IN & (1u << PIN_IRQ));
}

static void decimal(unsigned value)
{
	if (value >= 10u)
		decimal(value / 10u);
	put((char)('0' + value % 10u));
}

/* The RX FIFO's first payload, by R_RX_PL_WID and R_RX_PAYLOAD, into
 * `got` from 4 on, ended; its width. */
static unsigned read_payload(char *got)
{
	unsigned width;

	select_radio();
	spi(0x60u);
	width = spi(0xffu);
	release_radio();
	if (width > 32u)
		width = 32u;
	select_radio();
	spi(0x61u);
	for (unsigned i = 0u; i < width; i++)
		got[4u + i] = (char)spi(0xffu);
	release_radio();
	got[4u + width] = '\0';
	return width;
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
	char got[40];

	watchdog_off();
	/* By hand: an initialiser would call memset, and there is no libc. */
	got[0] = 'g';
	got[1] = 'o';
	got[2] = 't';
	got[3] = ' ';
	SPI_USER2 = 0u;   /* no command phase, as Arduino's SPI starts its bus */
	GPIO_EN_SET = (1u << PIN_CSN) | (1u << PIN_CE);
	release_radio();
	GPIO_W1TC = 1u << PIN_CE;
	pause(1000u);
	write_register(CONFIG, 0x0cu);              /* CRC of 2 bytes, powered down */
	write_register(SETUP_RETR, 0x5fu);          /* 1.5 ms, 15 times */
	write_register(RF_CH, 76u);
	write_register(RF_SETUP, 0x06u);            /* 1 Mbit/s, 0 dBm */
	write_register(FEATURE, 0x07u);             /* dynamic payloads, ack payloads, no-ack */
	write_register(DYNPD, 0x3fu);
	write_register(EN_AA, 0x3fu);
	write_register(STATUS, RX_DR | TX_DS | MAX_RT);
	command(0xe1u);                             /* FLUSH_TX */
	command(0xe2u);                             /* FLUSH_RX */
	say("radio ");
	hex(read_register(CONFIG));
	put(' ');
	hex(read_register(SETUP_AW));
	say("\r\n");
#ifdef SENDER
	write_bytes(TX_ADDR, "hull1", 5u);
	write_bytes(RX_ADDR_P0, "hull1", 5u);       /* where its ACKs come */
	write_register(EN_RXADDR, 0x01u);
	write_register(CONFIG, 0x0eu);              /* powered up, PTX */
	pause(3000000u);                            /* the listener ready */
	{
		static const char digits[] = "123456789";
		char     ping[16];
		unsigned length = 5u;

		ping[0] = 'p';
		ping[1] = 'i';
		ping[2] = 'n';
		ping[3] = 'g';
		ping[4] = ' ';
		for (unsigned k = 1u; k <= 5u; k++) {
			uint8_t status;

			ping[length] = digits[k - 1u];
			length++;
			write_payload(0xa0u, ping, length);
			GPIO_W1TS = 1u << PIN_CE;           /* a pulse: one packet */
			pause(100u);
			GPIO_W1TC = 1u << PIN_CE;
			while (!irq_low())
				;
			status = command(0xffu);
			if (status & TX_DS) {
				say("sent ");
				decimal(k);
				say(" arc ");
				decimal(read_register(OBSERVE_TX) & 15u);
				say("\r\n");
			}
			if (status & MAX_RT) {
				say("max_rt ");
				decimal(k);
				say(" plos ");
				decimal(read_register(OBSERVE_TX) >> 4);
				say("\r\n");
				command(0xe1u);
			}
			if (status & RX_DR) {
				read_payload(got);
				say("ack ");
				say(got + 4);
				say("\r\n");
			}
			write_register(STATUS, RX_DR | TX_DS | MAX_RT);
			pause(200000u);
		}
		write_payload(0xb0u, "unanswered", 10u);
		GPIO_W1TS = 1u << PIN_CE;
		pause(100u);
		GPIO_W1TC = 1u << PIN_CE;
		while (!irq_low())
			;
		if (command(0xffu) & TX_DS)
			say("noack sent\r\n");
		write_register(STATUS, RX_DR | TX_DS | MAX_RT);
	}
	say("done\r\n");
	for (;;)
		;
#else
	{
		char     ack[5];
		unsigned count = 0u;

		ack[0] = 'a';
		ack[1] = 'c';
		ack[2] = 'k';
		ack[3] = '0';
		write_bytes(RX_ADDR_P1, "hull1", 5u);
		write_register(EN_RXADDR, 0x02u);
		write_payload(0xa9u, ack, 4u);          /* W_ACK_PAYLOAD, pipe 1 */
		write_register(CONFIG, 0x0fu);          /* powered up, PRX */
		GPIO_W1TS = 1u << PIN_CE;
		say("listening\r\n");
		for (;;) {
			uint8_t  status;
			unsigned width;

			if (!irq_low())
				continue;
			status = command(0xffu);
			write_register(STATUS, RX_DR | TX_DS | MAX_RT);
			if (!(status & RX_DR))
				continue;
			while ((status & 0x0eu) != 0x0eu) {
				unsigned pipe = (status >> 1) & 7u;
				uint8_t  near = read_register(RPD);

				width = read_payload(got);
				say(got);
				say(" pipe ");
				decimal(pipe);
				say(" width ");
				decimal(width);
				say(" rpd ");
				decimal(near);
				say("\r\n");
				count++;
				ack[3] = (char)('0' + count % 10u);
				write_payload(0xa9u, ack, 4u);
				status = command(0xffu);
			}
		}
	}
#endif
}
