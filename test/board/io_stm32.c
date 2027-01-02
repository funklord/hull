/*
 * io_stm32.c -- an STM32's captured pulses, its I2C1 as a device and its DAC
 * (RM0041 and, with -DL4, RM0351), under a pc machine of hull's
 * (test/board_test.sh's stm32_io). TIM3 measures its channel 1's pin as a PWM
 * input -- PA6, and an L475's PB4 -- both channels from the one pin, the
 * rising edge starting the count again; TIM2 is clocked by PA0's edges. I2C1
 * (PB6 and PB7, an L475's PB8 and PB9) answers at 0x42 with sixteen registers,
 * and what is written to 14 and 15 goes to the DAC's first channel. On
 * USART1, a line each, in hex:
 *   off N      the DAC's CR written with its clock off: 0
 *   held N     DOR2 with a value waiting for the software's trigger: 0
 *   ready N    0
 *   period N   microseconds from rise to rise, and then
 *   high N     from rise to fall, where a period reads the same twice
 *   asked N    how often a master was done writing here, and then
 *   counted N  PA0's rising edges
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define NVIC_ISER0 REG(0xe000e100u)
#define NVIC_ISER1 REG(0xe000e104u)
#define TIM2(at)   REG(0x40000000u + (at))
#define TIM3(at)   REG(0x40000400u + (at))
#define I2C1(at)   REG(0x40005400u + (at))
#define DAC(at)    REG(0x40007400u + (at))
#define GPIO_A     0u
#define GPIO_B     1u

#ifdef L4
#define GPIO(n, at) REG(0x48000000u + 0x400u * (n) + (at))
#define USART_CR1  REG(0x40013800u)
#define USART_SR   REG(0x4001381cu)
#define USART_DR   REG(0x40013828u)
#define APB1ENR    REG(0x40021058u)
#define APB2ENR    REG(0x40021060u)
#define MHZ        4u
#else
#define GPIO(n, at) REG(0x40010800u + 0x400u * (n) + (at))
#define USART_SR   REG(0x40013800u)
#define USART_DR   REG(0x40013804u)
#define USART_CR1  REG(0x4001380cu)
#define APB1ENR    REG(0x4002101cu)
#define APB2ENR    REG(0x40021018u)
#define MHZ        8u
#endif

static volatile uint32_t period, high, captured, asked;
static volatile uint8_t  regs[16], at, first;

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
	for (int shift = 28; shift >= 0; shift -= 4)
		put("0123456789abcdef"[value >> shift & 15u]);
	put('\r');
	put('\n');
}

static void tim3(void)
{
	/* CCR2 is the fall of the pulse whose rise began the count, so it is
	 * read with the period that ends now. Reading CCR1 takes it. */
	high = TIM3(0x38u);
	period = TIM3(0x34u);
	captured++;
}

static void got(uint8_t byte)
{
	if (first)
		at = byte & 15u;
	else
		regs[at++ & 15u] = byte;
	first = 0u;
}

static void written(void)
{
	if (!first)
		asked++;
	DAC(0x08u) = (uint32_t)regs[14] << 8 | regs[15];
}

#ifdef L4
static void i2c1(void)
{
	const uint32_t isr = I2C1(0x18u);

	if (isr & 4u)
		got((uint8_t)I2C1(0x24u));
	if (isr & 1u << 5) {
		if (!(isr & 1u << 16))
			written();
		I2C1(0x1cu) = 1u << 5;
	}
	if (isr & 1u << 4)
		I2C1(0x1cu) = 1u << 4;
	if (isr & 1u << 3) {
		/* Read, TXDR may hold what the last reading left. */
		if (isr & 1u << 16)
			I2C1(0x18u) = 1u;
		else
			first = 1u;
		I2C1(0x1cu) = 1u << 3;
	}
	if (isr & 2u)
		I2C1(0x28u) = regs[at++ & 15u];
}

static void pins(void)
{
	REG(0x4002104cu) |= 3u;
	(void)REG(0x4002104cu);
	/* PA0 TIM2_CH1, PA4 and PA5 analog as they start; PB4 TIM3_CH1; PB8 and
	 * PB9 I2C1's, open drain. The USART sends wherever its
	 * pins are. */
	GPIO(GPIO_A, 0x20u) |= 1u;
	GPIO(GPIO_A, 0x00u) = (GPIO(GPIO_A, 0x00u) & ~3u) | 2u;
	GPIO(GPIO_B, 0x04u) |= 3u << 8;
	GPIO(GPIO_B, 0x20u) = (GPIO(GPIO_B, 0x20u) & ~0xf0000u) | 0x20000u;
	GPIO(GPIO_B, 0x24u) = 0x44u;
	GPIO(GPIO_B, 0x00u) = (GPIO(GPIO_B, 0x00u) & ~0xf0300u) | 0xa0200u;
}

static void device(void)
{
	I2C1(0x10u) = 0x00000e14u;
	I2C1(0x08u) = 1u << 15 | 0x42u << 1;
	I2C1(0x00u) = 1u | 2u | 4u | 8u | 1u << 5 | 1u << 7;
}
#else
static void i2c1(void)
{
	const uint32_t sr1 = I2C1(0x14u);

	if (sr1 & 2u) {
		if (!(I2C1(0x18u) & 4u))
			first = 1u;
	} else if (sr1 & 0x40u) {
		got((uint8_t)I2C1(0x10u));
	} else if (sr1 & 0x80u && I2C1(0x18u) & 4u) {
		I2C1(0x10u) = regs[at++ & 15u];
	}
	if (sr1 & 0x10u) {
		I2C1(0x00u) = 0x401u;
		written();
	}
	if (sr1 & 0x400u) {
		I2C1(0x14u) = (uint32_t)~0x400u & 0xffffu;
		at--;		/* written ahead into DR, and not sent */
	}
}

static void pins(void)
{
	APB2ENR |= 1u | 3u << 2;
	/* PA4 and PA5 analog; PA0 and PA6 floating; PB6 and PB7 I2C1's. */
	GPIO(GPIO_A, 0x00u) = 0x44004444u;
	GPIO(GPIO_B, 0x00u) = 0xff444444u;
}

static void device(void)
{
	I2C1(0x04u) = MHZ | 7u << 8;
	I2C1(0x08u) = 1u << 14 | 0x42u << 1;
	I2C1(0x00u) = 1u;
	I2C1(0x00u) = 0x401u;
}
#endif

static __attribute__((noreturn)) void main(void)
{
	uint32_t was = 0u, told = 0u, seen = 0u, done = 0u;

	APB2ENR |= 1u << 14;
	USART_CR1 = 0x200cu;
#ifdef L4
	USART_CR1 = 0xdu;
#endif
	pins();
	DAC(0x00u) = 1u;
	say("off", DAC(0x00u));
	APB1ENR |= 3u | 1u << 21 | 1u << 29;
	(void)APB1ENR;
#ifdef L4
	DAC(0x00u) = 1u | 1u << 16 | 1u << 17;
#else
	DAC(0x00u) = 1u | 1u << 16 | 1u << 18 | 7u << 19;
#endif
	regs[14] = 8u;
	DAC(0x08u) = 0x800u;
	DAC(0x1cu) = 0x40u;
	say("held", DAC(0x30u));
	DAC(0x04u) = 2u;

	TIM3(0x28u) = MHZ - 1u;
	TIM3(0x2cu) = 0xffffu;
	TIM3(0x18u) = 1u | 2u << 8;
	TIM3(0x20u) = 1u | 3u << 4;
	TIM3(0x08u) = 5u << 4 | 4u;
	TIM3(0x14u) = 1u;
	TIM3(0x10u) = 0u;
	TIM3(0x0cu) = 2u;
	TIM3(0x00u) = 1u;

	TIM2(0x2cu) = 0xffffu;
	TIM2(0x18u) = 1u;
	TIM2(0x08u) = 5u << 4 | 7u;
	TIM2(0x00u) = 1u;

	for (uint32_t i = 0u; i < 14u; i++)
		regs[i] = (uint8_t)(0xa0u + i);
	device();
	NVIC_ISER0 = 1u << 29 | 1u << 31;
	NVIC_ISER1 = 1u;
	say("ready", 0u);
	for (;;) {
		uint32_t now, above;

		/* Masked, so that nothing comes between the look and the sleep, which
		 * what is pending ends; its handler runs once they are let in. */
		__asm__ volatile("cpsid i");
		if (captured == seen && asked == done)
			__asm__ volatile("wfi\n\tcpsie i\n\tisb\n\tcpsid i");
		now = period;
		above = high;
		if (captured != seen && now == was && now != told) {
			told = now;
			__asm__ volatile("cpsie i");
			say("period", now);
			say("high", above);
		} else if (asked != done) {
			done = asked;
			__asm__ volatile("cpsie i");
			say("asked", done);
			say("counted", TIM2(0x24u));
		}
		if (captured != seen)
			was = now;
		seen = captured;
		__asm__ volatile("cpsie i");
	}
}

void reset(void);

void reset(void)
{
	period = high = captured = asked = 0u;
	for (uint32_t i = 0u; i < 16u; i++)
		regs[i] = 0u;
	at = first = 0u;
	main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16 + 43])(void) = {
	[0] = (void (*)(void))0x20002000u, [1] = reset, [16 + 29] = tim3, [16 + 31] = i2c1, [16 + 32] = i2c1,
};
