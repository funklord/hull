/*
 * bluepill.c -- what a Blue Pill's STM32F103C8 has past an F100's, by its
 * registers (RM0008), under a pc machine of hull's (test/board_test.sh). On
 * USART1, a line each, in hex:
 *   size N     the flash's size in KiB, at 0x1ffff7e0
 *   ram N      a word kept at the end of its 20 KiB
 *   sws N      CFGR's SWS, 72 MHz from the 8 MHz crystal by the PLL: 2
 *   slow N     TIM3's microseconds on an APB1 halved, by 72 a microsecond of
 *              SysTick's over 20000 of them, in hundreds: 200, c8
 *   ticks N    TIM1's updates by its interrupt, 25, over 50 ms of 1 ms: 50, 32
 *   cal N      the ADC's CAL, begun and ended
 *   heat N     input 16, the thermometer, and then
 *   ref N      17, VREFINT
 *   scan N     the last of a sequence of inputs 16, 17 and 1, at EOC
 *   pin N      PA0's level, pulled up, at each edge its EXTI0 interrupt met
 *   adc N      what input 1 (PA1) converts to, at each change, by EOC's
 *              interrupt
 * A frame on the CAN, 500 kbit/s from PCLK1's 36 MHz on PB8 and PB9 by MAPR,
 * is sent back with its identifier one higher.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define RCC(at)    REG(0x40021000u + (at))
#define RCC_CR     RCC(0x00u)
#define RCC_CFGR   RCC(0x04u)
#define APB2ENR    RCC(0x18u)
#define APB1ENR    RCC(0x1cu)
#define FLASH_ACR  REG(0x40022000u)
#define USART_SR   REG(0x40013800u)
#define USART_DR   REG(0x40013804u)
#define USART_CR1  REG(0x4001380cu)
#define GPIOA(at)  REG(0x40010800u + (at))
#define GPIOB(at)  REG(0x40010c00u + (at))
#define MAPR       REG(0x40010004u)
#define EXTICR1    REG(0x40010008u)
#define EXTI(at)   REG(0x40010400u + (at))
#define ADC(at)    REG(0x40012400u + (at))
#define TIM1(at)   REG(0x40012c00u + (at))
#define TIM3(at)   REG(0x40000400u + (at))
#define CAN(at)    REG(0x40006400u + (at))
#define NVIC_ISER0 REG(0xe000e100u)
#define SYST_CSR   REG(0xe000e010u)
#define SYST_RVR   REG(0xe000e014u)
#define SYST_CVR   REG(0xe000e018u)
#define ADON    (1u << 0)
#define CAL     (1u << 2)
#define SWSTART (1u << 22 | 1u << 20 | 7u << 17)
#define TSVREFE (1u << 23)
#define EOC     2u
#define TME0    (1u << 26)

static volatile uint32_t ticks, edges, converted, done;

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
	for (int at = 28; at >= 0; at -= 4)
		put("0123456789abcdef"[value >> at & 15u]);
	put('\r');
	put('\n');
}

static void wait_us(uint32_t us)
{
	while (us > 0u) {
		const uint32_t part = us > 1000u ? 1000u : us;

		SYST_CSR = 0u;
		SYST_RVR = 72u * part - 1u;
		SYST_CVR = 0u;
		SYST_CSR = 5u;
		while (!(SYST_CSR & 0x10000u))
			;
		us -= part;
	}
}

static uint32_t convert(uint32_t input)
{
	ADC(0x2cu) = 0u;
	ADC(0x34u) = input;
	ADC(0x08u) |= SWSTART;
	while (!(ADC(0x00u) & EOC))
		;
	return ADC(0x4cu);
}

static void tim1_up(void)
{
	TIM1(0x10u) = 0u;
	ticks++;
}

static void exti0(void)
{
	EXTI(0x14u) = 1u;
	edges++;
}

static void adc1(void)
{
	converted = ADC(0x4cu);
	done = 1u;
}

static void can_start(void)
{
	APB1ENR |= 1u << 25;
	MAPR = 2u << 13 | 2u << 24;
	GPIOB(0x0cu) = 1u << 8;
	GPIOB(0x04u) = (GPIOB(0x04u) & ~0xffu) | 0xb8u;
	CAN(0x00u) = 0x41u;
	while (!(CAN(0x04u) & 1u))
		;
	/* Eighteen quanta of 4 cycles, sampled after the fourteenth. */
	CAN(0x1cu) = 3u << 20 | 12u << 16 | 3u;
	CAN(0x200u) |= 1u;
	CAN(0x20cu) = 1u;
	CAN(0x240u) = 0u;
	CAN(0x244u) = 0u;
	CAN(0x21cu) = 1u;
	CAN(0x200u) &= ~1u;
	CAN(0x00u) = 0x40u;
	while (CAN(0x04u) & 1u)
		;
}

static int main(void)
{
	uint32_t met = 0u, last = 0xffffffffu;

	FLASH_ACR = 0x12u;
	RCC_CR |= 1u << 16;
	while (!(RCC_CR & 1u << 17))
		;
	RCC_CFGR = 7u << 18 | 1u << 16 | 2u << 14 | 4u << 8;
	RCC_CR |= 1u << 24;
	while (!(RCC_CR & 1u << 25))
		;
	RCC_CFGR |= 2u;
	while ((RCC_CFGR & 0xcu) != 8u)
		;
	APB2ENR = 1u << 14 | 1u << 11 | 1u << 9 | 1u << 3 | 1u << 2 | 1u;
	APB1ENR = 1u << 1;
	USART_CR1 = 0x200cu;
	say("size", REG(0x1ffff7e0u) & 0xffffu);
	REG(0x20004ffcu) = 0x5aa55aa5u;
	say("ram", REG(0x20004ffcu));
	say("sws", RCC_CFGR >> 2 & 3u);

	TIM3(0x28u) = 71u;
	TIM3(0x2cu) = 0xffffu;
	TIM3(0x14u) = 1u;
	TIM3(0x00u) = 1u;
	wait_us(20000u);
	say("slow", (TIM3(0x24u) + 50u) / 100u);

	NVIC_ISER0 = 1u << 25 | 1u << 18 | 1u << 6;
	TIM1(0x28u) = 71u;
	TIM1(0x2cu) = 999u;
	TIM1(0x14u) = 1u;
	TIM1(0x10u) = 0u;
	TIM1(0x0cu) = 1u;
	TIM1(0x00u) = 1u;
	wait_us(50500u);
	TIM1(0x00u) = 0u;
	say("ticks", ticks);

	GPIOA(0x00u) = (GPIOA(0x00u) & ~0xffu) | 0x08u;
	GPIOA(0x0cu) = 1u;
	ADC(0x08u) = ADON | TSVREFE;
	ADC(0x0cu) = 0xffffffu;
	wait_us(10u);
	ADC(0x08u) |= CAL;
	met = ADC(0x08u) & CAL;
	while (ADC(0x08u) & CAL)
		;
	say("cal", met);
	say("heat", convert(16u));
	say("ref", convert(17u));
	ADC(0x2cu) = 2u << 20;
	ADC(0x34u) = 16u | 17u << 5 | 1u << 10;
	ADC(0x04u) = 1u << 8;
	ADC(0x08u) |= SWSTART;
	while (!(ADC(0x00u) & EOC))
		;
	say("scan", ADC(0x4cu));
	ADC(0x04u) = 1u << 5;
	ADC(0x2cu) = 0u;
	ADC(0x34u) = 1u;

	EXTICR1 = 0u;
	EXTI(0x08u) = 1u;
	EXTI(0x0cu) = 1u;
	EXTI(0x14u) = 1u;
	EXTI(0x00u) = 1u;
	can_start();
	say("ready", CAN(0x04u) & 3u);
	met = 0u;
	for (;;) {
		if (edges != met) {
			met = edges;
			say("pin", GPIOA(0x08u) & 1u);
		}
		done = 0u;
		ADC(0x08u) |= SWSTART;
		while (!done)
			;
		if (converted != last) {
			last = converted;
			say("adc", last);
		}
		if (CAN(0x0cu) & 3u && CAN(0x08u) & TME0) {
			CAN(0x184u) = CAN(0x1b4u) & 15u;
			CAN(0x188u) = CAN(0x1b8u);
			CAN(0x18cu) = CAN(0x1bcu);
			CAN(0x180u) = (CAN(0x1b0u) + (1u << 21)) | 1u;
			CAN(0x0cu) = 0x20u;
		}
	}
	return 0;
}

void reset(void);

void reset(void)
{
	ticks = edges = converted = done = 0u;
	(void)main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16 + 43])(void) = {
	[0] = (void (*)(void))0x20005000u, [1] = reset,
	[16 + 6] = exti0, [16 + 18] = adc1, [16 + 25] = tim1_up,
};
