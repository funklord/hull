/*
 * bus_l4.c -- an STM32L475's I2C1 and I2C2, SPI1 and SPI3, DMA1 and DMA2
 * (B-L475E-IOT01A), under a pc machine of hull's (test/board_test.sh's
 * l4_bus), after RM0351: an AT24C256 at 0x50, an AS5600 at 0x36 and an
 * LDC1614 at 0x2a on I2C1 (PB8, PB9), nobody at 0x23, a TMP105 at 0x48 on
 * I2C2 (PB10, PB11), an AS5047P on SPI1 (PA5 to PA7, its select PA2), and
 * lights on SPI3's MOSI, PC12. On USART1, a line each, in hex:
 *   idle N     ISR with PE set: TXE, 1
 *   eeprom N   de ad be ef written at 0x0010 as two and two (RELOAD, TCR), and
 *              read back after a START at TC: deadbeef
 *   nack N     ISR after an address at 0x23: NACKF, STOPF and TXE, 31
 *   event N    NVIC pending of I2C1_EV (31) at that STOPF with STOPIE: 1
 *   chip N     the LDC1614's two IDs: 54493055
 *   i2c2 N     the TMP105's register by DMA1's channel 5: 21 degrees, 1500
 *   frame N    the AS5047P's DIAAGC by two frames of 16 bits: 0180
 *   bytes N    the same by four frames of 8 bits: 0180
 *   parity N   the reply after a command of odd parity, which has EF: c000
 *   errfl N    ERRFL then: PARERR, 4
 *   overrun N  SPI1's SR after five bytes with none read: OVR, 40
 *   packed N   a half word to DR in 8-bit frames, FRLVL 2 bytes received: 400
 *   copy N     DMA1's channel 1 from memory to memory, ISR: TC, HT and G, 7
 *   copied N   the last word copied: 12345678
 *   fault N    DMA2's channel 1 from where nothing is: TE and G, 9
 *   lights N   DMA2's ISR once twelve bytes are out to SPI3: channel 2's 70
 *   done N     the count of steps that timed out: 0
 * then, each time it reads another value:
 *   knob N     the AS5600's ANGLE
 *   platter N  the AS5047P's ANGLECOM
 *   coil N     the LDC1614's DATA0, with its error bits
 */
#include <stdint.h>

#define REG(address)   (*(volatile uint32_t *)(address))
#define REG16(address) (*(volatile uint16_t *)(address))
#define REG8(address)  (*(volatile uint8_t *)(address))
#define USART_CR1  REG(0x40013800u)
#define USART_ISR  REG(0x4001381cu)
#define USART_TDR  REG(0x40013828u)
#define AHB1ENR    REG(0x40021048u)
#define AHB2ENR    REG(0x4002104cu)
#define APB1ENR1   REG(0x40021058u)
#define APB2ENR    REG(0x40021060u)
#define NVIC_ISPR(n) REG(0xe000e200u + 4u * (n))
#define NVIC_ICPR(n) REG(0xe000e280u + 4u * (n))

#define GPIOA      0x48000000u
#define GPIOB      0x48000400u
#define GPIOC      0x48000800u
#define MODER(g)   REG((g) + 0x00u)
#define OTYPER(g)  REG((g) + 0x04u)
#define PUPDR(g)   REG((g) + 0x0cu)
#define BSRR(g)    REG((g) + 0x18u)
#define AFRL(g)    REG((g) + 0x20u)
#define AFRH(g)    REG((g) + 0x24u)

#define I2C1       0x40005400u
#define I2C2       0x40005800u
#define I2C_CR1(b)     REG((b) + 0x00u)
#define I2C_CR2(b)     REG((b) + 0x04u)
#define I2C_TIMINGR(b) REG((b) + 0x10u)
#define I2C_ISR(b)     REG((b) + 0x18u)
#define I2C_ICR(b)     REG((b) + 0x1cu)
#define I2C_RXDR(b)    REG((b) + 0x24u)
#define I2C_TXDR(b)    REG((b) + 0x28u)
#define TXIS       (1u << 1)
#define RXNE       (1u << 2)
#define NACKF      (1u << 4)
#define STOPF      (1u << 5)
#define TC         (1u << 6)
#define TCR        (1u << 7)
#define BUSY       (1u << 15)
#define RD_WRN     (1u << 10)
#define START      (1u << 13)
#define RELOAD     (1u << 24)
#define AUTOEND    (1u << 25)
#define NBYTES(n)  ((uint32_t)(n) << 16)

#define SPI1       0x40013000u
#define SPI3       0x40003c00u
#define SPI_CR1(b) REG((b) + 0x00u)
#define SPI_CR2(b) REG((b) + 0x04u)
#define SPI_SR(b)  REG((b) + 0x08u)
#define SPI_DR(b)  ((b) + 0x0cu)
#define DMA1       0x40020000u
#define DMA2       0x40020400u
#define DMA_ISR(b) REG((b) + 0x00u)
#define DMA_IFCR(b) REG((b) + 0x04u)
#define CCR(b, c)  REG((b) + 0x08u + 20u * ((c) - 1u))
#define CNDTR(b, c) REG((b) + 0x0cu + 20u * ((c) - 1u))
#define CPAR(b, c) REG((b) + 0x10u + 20u * ((c) - 1u))
#define CMAR(b, c) REG((b) + 0x14u + 20u * ((c) - 1u))
#define CSELR(b)   REG((b) + 0xa8u)

static uint32_t timeouts;

static void put(char c)
{
	while (!(USART_ISR & (1u << 7)))
		;
	USART_TDR = (uint8_t)c;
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

/* The register once any of `bits` is in it; as it is, counted, where none came. */
static uint32_t until(uint32_t address, uint32_t bits)
{
	for (uint32_t tries = 0; tries < 2000000u; tries++) {
		uint32_t value = REG(address);

		if (value & bits)
			return value;
	}
	timeouts++;
	return REG(address);
}

static void clear(uint32_t address, uint32_t bits)
{
	for (uint32_t tries = 0; REG(address) & bits; tries++)
		if (tries == 2000000u) {
			timeouts++;
			return;
		}
}

static void send(uint32_t bus, const uint8_t *bytes, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		if (until(bus + 0x18u, TXIS | NACKF) & NACKF)
			return;
		I2C_TXDR(bus) = bytes[i];
	}
}

static void finish(uint32_t bus)
{
	until(bus + 0x18u, STOPF);
	I2C_ICR(bus) = STOPF | NACKF;
}

/* A register pointer, a START again, and up to four bytes, the first highest. */
static uint32_t read_at(uint32_t bus, uint32_t address, const uint8_t *pointer, uint32_t length, uint32_t count)
{
	uint32_t value = 0;

	I2C_CR2(bus) = address << 1 | NBYTES(length) | START;
	send(bus, pointer, length);
	until(bus + 0x18u, TC | NACKF);
	I2C_CR2(bus) = address << 1 | RD_WRN | NBYTES(count) | AUTOEND | START;
	for (uint32_t i = 0; i < count; i++) {
		until(bus + 0x18u, RXNE | NACKF);
		value = value << 8 | (I2C_RXDR(bus) & 0xffu);
	}
	finish(bus);
	return value;
}

static uint32_t read_register(uint32_t address, uint8_t at, uint32_t count)
{
	return read_at(I2C1, address, &at, 1u, count);
}

static void write_word(uint32_t address, uint8_t at, uint16_t word)
{
	const uint8_t bytes[] = { at, (uint8_t)(word >> 8), (uint8_t)word };

	I2C_CR2(I2C1) = address << 1 | NBYTES(3u) | AUTOEND | START;
	send(I2C1, bytes, 3u);
	finish(I2C1);
}

/* A frame of 16 bits between the select's edges. */
static uint16_t frame16(uint16_t out)
{
	uint16_t in;

	BSRR(GPIOA) = 1u << 18;
	REG16(SPI_DR(SPI1)) = out;
	until(SPI1 + 0x08u, 1u);
	in = REG16(SPI_DR(SPI1));
	clear(SPI1 + 0x08u, 1u << 7);
	BSRR(GPIOA) = 1u << 2;
	return in;
}

static uint16_t frame8(uint16_t out)
{
	uint16_t in;

	BSRR(GPIOA) = 1u << 18;
	REG8(SPI_DR(SPI1)) = (uint8_t)(out >> 8);
	REG8(SPI_DR(SPI1)) = (uint8_t)out;
	until(SPI1 + 0x08u, 1u);
	in = (uint16_t)(REG8(SPI_DR(SPI1)) << 8);
	until(SPI1 + 0x08u, 1u);
	in = (uint16_t)(in | REG8(SPI_DR(SPI1)));
	clear(SPI1 + 0x08u, 1u << 7);
	BSRR(GPIOA) = 1u << 2;
	return in;
}

static void i2c_part(void)
{
	static const uint8_t first[] = { 0x00u, 0x10u, 0xdeu, 0xadu }, second[] = { 0xbeu, 0xefu };
	uint8_t              temperature[2] = { 0u, 0u };
	const uint8_t        zero = 0u;

	/* PB8 to PB11 open drain on function 4, pulled up. */
	OTYPER(GPIOB) = 0xf00u;
	PUPDR(GPIOB) = 0x55u << 16;
	AFRH(GPIOB) = 0x4444u;
	MODER(GPIOB) = (MODER(GPIOB) & ~(0xffu << 16)) | 0xaau << 16;
	/* About 95 kHz from the MSI's 4 MHz. */
	I2C_TIMINGR(I2C1) = 0x00420f13u;
	I2C_TIMINGR(I2C2) = 0x00420f13u;
	I2C_CR1(I2C1) = 1u;
	I2C_CR1(I2C2) = 1u;
	say("idle", I2C_ISR(I2C1));

	I2C_CR2(I2C1) = 0x50u << 1 | NBYTES(4u) | RELOAD | START;
	send(I2C1, first, 4u);
	until(I2C1 + 0x18u, TCR | NACKF);
	I2C_CR2(I2C1) = 0x50u << 1 | NBYTES(2u) | AUTOEND;
	send(I2C1, second, 2u);
	finish(I2C1);
	say("eeprom", read_at(I2C1, 0x50u, first, 2u, 4u));

	NVIC_ICPR(0) = 1u << 31;
	I2C_CR1(I2C1) |= 1u << 5;
	I2C_CR2(I2C1) = 0x23u << 1 | NBYTES(1u) | AUTOEND | START;
	say("nack", until(I2C1 + 0x18u, STOPF));
	say("event", NVIC_ISPR(0) >> 31);
	I2C_CR1(I2C1) &= ~(1u << 5);
	I2C_ICR(I2C1) = STOPF | NACKF;

	say("chip", read_register(0x2au, 0x7eu, 2u) << 16 | read_register(0x2au, 0x7fu, 2u));

	/* I2C2_RX, request 3 on DMA1's channel 5. */
	I2C_CR2(I2C2) = 0x48u << 1 | NBYTES(1u) | START;
	send(I2C2, &zero, 1u);
	until(I2C2 + 0x18u, TC | NACKF);
	CSELR(DMA1) = 3u << 16;
	CPAR(DMA1, 5u) = I2C2 + 0x24u;
	CMAR(DMA1, 5u) = (uint32_t)(uintptr_t)temperature;
	CNDTR(DMA1, 5u) = 2u;
	CCR(DMA1, 5u) = 1u << 7 | 1u;
	I2C_CR1(I2C2) |= 1u << 15;
	I2C_CR2(I2C2) = 0x48u << 1 | RD_WRN | NBYTES(2u) | AUTOEND | START;
	finish(I2C2);
	until(DMA1, 1u << 17);
	say("i2c2", (uint32_t)((volatile uint8_t *)temperature)[0] << 8 | ((volatile uint8_t *)temperature)[1]);
}

static void spi_part(void)
{
	uint16_t in;

	/* PA5 to PA7 on function 5, PA2 the select, high. */
	BSRR(GPIOA) = 1u << 2;
	AFRL(GPIOA) = 0x55500000u;
	MODER(GPIOA) = (MODER(GPIOA) & ~(3u << 4 | 0x3fu << 10)) | 1u << 4 | 0x2au << 10;
	/* A master in mode 1 at 1 MHz, software's NSS, 16 bits. */
	SPI_CR2(SPI1) = 0xf00u;
	SPI_CR1(SPI1) = 1u << 9 | 1u << 8 | 1u << 6 | 1u << 3 | 1u << 2 | 1u;
	(void)frame16(0xfffcu);
	say("frame", frame16(0xffffu));
	SPI_CR1(SPI1) &= ~(1u << 6);
	SPI_CR2(SPI1) = 0x700u | 1u << 12;
	SPI_CR1(SPI1) |= 1u << 6;
	(void)frame8(0xfffcu);
	say("bytes", frame8(0xffffu));
	(void)frame8(0x7fffu);
	in = frame8(0x4001u);
	say("parity", in & 0xc000u);
	say("errfl", frame8(0xffffu) & 0x3fffu);

	for (uint32_t i = 0; i < 5u; i++) {
		until(SPI1 + 0x08u, 2u);
		REG8(SPI_DR(SPI1)) = 0u;
	}
	clear(SPI1 + 0x08u, 1u << 7);
	say("overrun", SPI_SR(SPI1) & 0x40u);
	while (SPI_SR(SPI1) & 1u)
		(void)REG8(SPI_DR(SPI1));
	(void)SPI_SR(SPI1);
	REG16(SPI_DR(SPI1)) = 0u;
	until(SPI1 + 0x08u, 1u << 10);
	say("packed", SPI_SR(SPI1) & 0x640u);
	(void)REG16(SPI_DR(SPI1));
}

static void dma_part(void)
{
	/* A light's 24 bits as WS2812 takes them, 100 or 110 each: green 80,
	 * red 01, blue ff; and low after it. */
	static const uint8_t light[12] = { 0xd2u, 0x49u, 0x24u, 0x92u, 0x49u, 0x26u, 0xdbu, 0x6du, 0xb6u, 0u, 0u, 0u };
	static const uint32_t from[4] = { 1u, 2u, 3u, 0x12345678u };
	static uint32_t       to[4];

	CPAR(DMA1, 1u) = (uint32_t)(uintptr_t)to;
	CMAR(DMA1, 1u) = (uint32_t)(uintptr_t)from;
	CNDTR(DMA1, 1u) = 4u;
	CCR(DMA1, 1u) = 1u << 14 | 2u << 10 | 2u << 8 | 1u << 7 | 1u << 6 | 1u << 4 | 1u;
	until(DMA1, 1u << 1);
	say("copy", DMA_ISR(DMA1) & 0xfu);
	say("copied", ((volatile uint32_t *)to)[3]);

	CPAR(DMA2, 1u) = (uint32_t)(uintptr_t)to;
	CMAR(DMA2, 1u) = 0x70000000u;
	CNDTR(DMA2, 1u) = 4u;
	CCR(DMA2, 1u) = 1u << 14 | 2u << 10 | 2u << 8 | 1u << 4 | 1u;
	until(DMA2, 1u << 3);
	say("fault", DMA_ISR(DMA2) & 0xfu);
	DMA_IFCR(DMA2) = 0xfu;

	/* SPI3 at 2 MHz, which only sends, on PC12, function 6; its request 3
	 * on DMA2's channel 2. */
	AFRH(GPIOC) = 6u << 16;
	MODER(GPIOC) = (MODER(GPIOC) & ~(3u << 24)) | 2u << 24;
	SPI_CR2(SPI3) = 0x700u | 1u << 12 | 1u << 1;
	SPI_CR1(SPI3) = 1u << 15 | 1u << 14 | 1u << 9 | 1u << 8 | 1u << 6 | 1u << 2;
	CSELR(DMA2) = 3u << 4;
	CPAR(DMA2, 2u) = SPI_DR(SPI3);
	CMAR(DMA2, 2u) = (uint32_t)(uintptr_t)light;
	CNDTR(DMA2, 2u) = sizeof light;
	CCR(DMA2, 2u) = 1u << 7 | 1u << 4 | 1u;
	until(DMA2, 1u << 5);
	clear(SPI3 + 0x08u, 1u << 7);
	say("lights", DMA_ISR(DMA2));
}

int main(void)
{
	uint32_t knob = ~0u, platter = ~0u, coil = ~0u;

	APB2ENR |= 1u << 14 | 1u << 12;
	APB1ENR1 |= 1u << 22 | 1u << 21 | 1u << 15;
	AHB1ENR |= 3u;
	AHB2ENR |= 7u;
	USART_CR1 = 1u << 3 | 1u;
	i2c_part();
	spi_part();
	dma_part();
	say("done", timeouts);

	/* The LDC1614's channel 0 by itself, from its 43 MHz over 1, about
	 * 1.5 ms each; RCOUNT 0xffff's whole 28 bits are not needed. */
	write_word(0x2au, 0x08u, 0x0fffu);
	write_word(0x2au, 0x10u, 0x0010u);
	write_word(0x2au, 0x14u, 0x1001u);
	write_word(0x2au, 0x19u, 0xf800u);
	write_word(0x2au, 0x1au, 0x1481u);
	(void)frame8(0xffffu);
	for (;;) {
		uint32_t now = read_register(0x36u, 0x0eu, 2u);

		if (now != knob)
			say("knob", knob = now);
		now = frame8(0xffffu) & 0x3fffu;
		if (now != platter)
			say("platter", platter = now);
		if (read_register(0x2au, 0x18u, 2u) & 0x40u) {
			now = read_register(0x2au, 0x00u, 2u) << 16;
			now |= read_register(0x2au, 0x01u, 2u);
			if (now != coil)
				say("coil", coil = now);
		}
	}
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
