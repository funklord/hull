/*
 * encoder_l4.c -- an STM32L475's (B-L475E-IOT01A's) timers as quadrature
 * encoders, its clock output, its button and its ADC1, under a pc machine of
 * hull's (test/board_test.sh), whose pins `hull exec ID -- pin` drives. On
 * USART1, a line each, in hex:
 *   hse N      whether the HSE came ready: 1 under (hse 8000000), else 0
 *   badpll N   the PLL from HSI16 with its VCO at 480 MHz, past 344: 0
 *   pll N      the PLL at 40 MHz on PLLCLK, from the HSE by 1, 10 and 2, or
 *              from HSI16 by 1, 10 and 4: 1; PA8 its output on AF0, by 1,
 *              by MCOPRE's 2 from the HSE
 *   ready      TIM1 on PE9 and PE11 in encoder mode 3, 16 bits; TIM3 on PC6
 *              and PC7 in encoder mode 1, TI1 inverted (CC1P), ARR 99
 *   tim1 N     TIM1's count, DIR at bit 16 and UIF at 20, at each change
 *   tim3 N     TIM3's, the same
 *   button N   PC13's level, pulled up, at each change
 *   adc N      what ADC1's IN1 (PC0) converts to, at each change
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define RCC        0x40021000u
#define RCC_CR     REG(RCC + 0x00u)
#define RCC_CFGR   REG(RCC + 0x08u)
#define PLLCFGR    REG(RCC + 0x0cu)
#define AHB2ENR    REG(RCC + 0x4cu)
#define APB1ENR1   REG(RCC + 0x58u)
#define APB2ENR    REG(RCC + 0x60u)
#define CCIPR      REG(RCC + 0x88u)
#define USART_CR1  REG(0x40013800u)
#define USART_ISR  REG(0x4001381cu)
#define USART_TDR  REG(0x40013828u)
#define GPIO(p)    (0x48000000u + 0x400u * (p))
#define MODER(p)   REG(GPIO(p) + 0x00u)
#define PUPDR(p)   REG(GPIO(p) + 0x0cu)
#define IDR(p)     REG(GPIO(p) + 0x10u)
#define AFR(p, n)  REG(GPIO(p) + 0x20u + 4u * ((n) / 8u))
#define TIM1       0x40012c00u
#define TIM3       0x40000400u
#define CR1(t)     REG((t) + 0x00u)
#define SMCR(t)    REG((t) + 0x08u)
#define SR(t)      REG((t) + 0x10u)
#define EGR(t)     REG((t) + 0x14u)
#define CCMR1(t)   REG((t) + 0x18u)
#define CCER(t)    REG((t) + 0x20u)
#define CNT(t)     REG((t) + 0x24u)
#define PSC(t)     REG((t) + 0x28u)
#define ARR(t)     REG((t) + 0x2cu)
#define ADC        0x50040000u
#define ADC_ISR    REG(ADC + 0x00u)
#define ADC_CR     REG(ADC + 0x08u)
#define ADC_SMPR1  REG(ADC + 0x14u)
#define ADC_SQR1   REG(ADC + 0x30u)
#define ADC_DR     REG(ADC + 0x40u)
#define ADC_CCR    REG(ADC + 0x308u)
#define PORT_A 0u
#define PORT_C 2u
#define PORT_E 4u

static void put(char c)
{
	while (!(USART_ISR & (1u << 7)))
		;
	USART_TDR = (uint8_t)c;
}

static void say(const char *text, uint32_t value, int number)
{
	while (*text != '\0')
		put(*text++);
	if (number) {
		put(' ');
		for (int at = 28; at >= 0; at -= 4)
			put("0123456789abcdef"[value >> at & 15u]);
	}
	put('\n');
}

/* Whether `bit` of RCC_CR came up within a bounded wait. */
static uint32_t ready(uint32_t bit)
{
	for (uint32_t spins = 0u; spins < 20000u; spins++)
		if (RCC_CR & bit)
			return 1u;
	return 0u;
}

/* PORT's pin PIN on alternate function AF. */
static void alternate(uint32_t port, uint32_t pin, uint32_t af)
{
	AFR(port, pin) = (AFR(port, pin) & ~(15u << 4u * (pin % 8u))) | af << 4u * (pin % 8u);
	MODER(port) = (MODER(port) & ~(3u << 2u * pin)) | 2u << 2u * pin;
}

static void encoder(uint32_t timer, uint32_t mode, uint32_t ccer, uint32_t top)
{
	CR1(timer) = 0u;
	SMCR(timer) = 0u;
	CCER(timer) = 0u;
	CCMR1(timer) = 1u | 1u << 8;                    /* CC1S and CC2S 01: TI1 and TI2 */
	CCER(timer) = ccer;
	PSC(timer) = 0u;
	ARR(timer) = top;
	EGR(timer) = 1u;
	SMCR(timer) = mode;
	CNT(timer) = 0u;
	SR(timer) = 0u;
	CR1(timer) = 1u;
}

static uint32_t seen(uint32_t timer)
{
	return CNT(timer) | (CR1(timer) >> 4 & 1u) << 16 | (SR(timer) & 1u) << 20;
}

static uint32_t convert(void)
{
	ADC_CR = (ADC_CR & ~0x3fu) | 4u;                /* ADSTART, the others left */
	for (uint32_t spins = 0u; spins < 100000u; spins++)
		if (ADC_ISR & 4u)
			return ADC_DR;
	return 0xffffffffu;
}

int main(void)
{
	uint32_t hse, was1, was3, button, level;

	USART_CR1 = 1u << 13 | 1u << 3 | 1u;
	AHB2ENR |= 0x1fu | 1u << 13;                    /* ports A to E, the ADC */
	APB1ENR1 |= 1u << 1;                            /* TIM3 */
	APB2ENR |= 1u << 11;                            /* TIM1 */
	RCC_CR |= 1u << 16;                             /* HSEON */
	hse = ready(1u << 17);
	say("hse", hse, 1);
	RCC_CR |= 1u << 8;                              /* HSION */
	(void)ready(1u << 10);
	PLLCFGR = 2u | 30u << 8 | 1u << 24;             /* HSI16 by 1 and 30: 480 MHz */
	RCC_CR |= 1u << 24;
	say("badpll", ready(1u << 25), 1);
	RCC_CR &= ~(1u << 24);
	PLLCFGR = hse ? 3u | 10u << 8 | 1u << 24 : 2u | 10u << 8 | 1u << 24 | 1u << 25;
	RCC_CR |= 1u << 24;
	say("pll", ready(1u << 25), 1);
	/* MCOSEL PLLCLK, by 1, or on the crystal by MCOPRE's 2 */
	RCC_CFGR = (RCC_CFGR & ~(7u << 24 | 7u << 28)) | 5u << 24 | (hse ? 1u << 28 : 0u);
	alternate(PORT_A, 8u, 0u);
	alternate(PORT_E, 9u, 1u);
	alternate(PORT_E, 11u, 1u);
	alternate(PORT_C, 6u, 2u);
	alternate(PORT_C, 7u, 2u);
	MODER(PORT_C) &= ~(3u << 26);                   /* PC13 an input, pulled up */
	PUPDR(PORT_C) = (PUPDR(PORT_C) & ~(3u << 26)) | 1u << 26;
	encoder(TIM1, 3u, 0u, 0xffffu);
	encoder(TIM3, 1u, 1u << 1, 99u);
	CCIPR = (CCIPR & ~(3u << 28)) | 3u << 28;       /* the ADC on SYSCLK */
	ADC_CCR = 0u;
	ADC_CR = 0u;
	ADC_CR = 1u << 28;                              /* ADVREGEN */
	ADC_CR = 1u << 28 | 1u << 31;                   /* ADCAL */
	while (ADC_CR & 1u << 31)
		;
	ADC_SMPR1 = 0u;
	ADC_SQR1 = 1u << 6;                             /* IN1 alone */
	ADC_ISR = 1u;
	ADC_CR = 1u << 28 | 1u;                         /* ADEN */
	while (!(ADC_ISR & 1u))
		;
	was1 = seen(TIM1);
	was3 = seen(TIM3);
	button = IDR(PORT_C) >> 13 & 1u;
	level = convert();
	say("ready", 0u, 0);
	say("button", button, 1);
	say("adc", level, 1);
	for (;;) {
		uint32_t now = seen(TIM1);

		if (now != was1)
			say("tim1", was1 = now, 1);
		now = seen(TIM3);
		if (now != was3)
			say("tim3", was3 = now, 1);
		now = IDR(PORT_C) >> 13 & 1u;
		if (now != button)
			say("button", button = now, 1);
		now = convert();
		if (now != level)
			say("adc", level = now, 1);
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
