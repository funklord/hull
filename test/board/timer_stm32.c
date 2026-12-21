/*
 * timer_stm32.c -- the timers, the watchdog and the clocks of an STM32F100
 * (STM32VLDISCOVERY) and, with -DL4, of an STM32L475 (B-L475E-IOT01A), under a
 * pc machine of hull's (test/board_test.sh). On USART1, a line each, in hex:
 *   cause N    whether the watchdog made this start, and whether RMVF clears it
 *   clock N    the F100 on its PLL at 24 MHz, SWS as SW; the L4 on its MSI
 *   still N    TIM2 without its clock enabled: it does not count
 *   ratio N    TIM3's count, at 1 kHz, over 200000 of TIM2's, at 1 MHz: 200, c8
 *   updates N  TIM4's interrupts, each 1000 us, over 100000 us: 100, 64,
 *              said of 90 too, as a busy host is late for one and runs two in one
 *   compare N  TIM3's CC1IF once it is past CCR1, not before
 *   single N   a one-pulse TIM3, stopped at its update and at 0
 *   bite N     milliseconds by TIM2 from the watchdog's start, fed twice at 100,
 *              each line overwriting the last until it resets the core
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define RCC 0x40021000u
#ifdef L4
#define USART_CR1 REG(0x40013800u)
#define USART_ISR REG(0x4001381cu)
#define USART_TDR REG(0x40013828u)
#define APB1ENR   REG(RCC + 0x58u)
#define CSR       REG(RCC + 0x94u)
#define RMVF      (1u << 23)
#define HZ        4000000u
#define LSI       32000u
#else
#define USART_CR1 REG(0x4001380cu)
#define USART_ISR REG(0x40013800u)
#define USART_TDR REG(0x40013804u)
#define APB1ENR   REG(RCC + 0x1cu)
#define CSR       REG(RCC + 0x24u)
#define RMVF      (1u << 24)
#define HZ        24000000u
#define LSI       40000u
#endif
#define TIM2 0x40000000u
#define TIM3 0x40000400u
#define TIM4 0x40000800u
#define CR1(t)  REG((t) + 0x00u)
#define DIER(t) REG((t) + 0x0cu)
#define SR(t)   REG((t) + 0x10u)
#define EGR(t)  REG((t) + 0x14u)
#define CNT(t)  REG((t) + 0x24u)
#define PSC(t)  REG((t) + 0x28u)
#define ARR(t)  REG((t) + 0x2cu)
#define CCR1(t) REG((t) + 0x34u)
#define IWDG 0x40003000u

static volatile uint32_t updates;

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

static void start(uint32_t timer, uint32_t hz, uint32_t top)
{
	CR1(timer) = 0;
	PSC(timer) = HZ / hz - 1u;
	ARR(timer) = top;
	EGR(timer) = 1u;
	SR(timer) = 0;
	CR1(timer) = 1u;
}

/* The F100's TIM2 has 16 bits: each of these waits is short of its wrap. */
static void wait_us(uint32_t us)
{
	while (us != 0u) {
		const uint32_t part = us > 50000u ? 50000u : us, from = CNT(TIM2);

		while (((CNT(TIM2) - from) & 0xffffu) < part)
			;
		us -= part;
	}
}

void tim4(void)
{
	SR(TIM4) = ~1u;
	updates++;
}

int main(void)
{
	uint32_t was, ms = 0;

	updates = 0u;                                   /* nobody clears .bss, nor a reset the RAM */
	USART_CR1 = 1u << 13 | 1u << 3 | 1u;
	was = CSR >> 29 & 1u;
	CSR |= RMVF;
	say("cause", was << 4 | (CSR >> 29 & 1u));
#ifdef L4
	say("clock", REG(RCC + 0x08u) >> 2 & 3u);
#else
	REG(RCC + 0x04u) = 4u << 18;                    /* 8 MHz / 2 by 6 */
	REG(RCC) |= 1u << 24;
	while (!(REG(RCC) & 1u << 25))
		;
	REG(RCC + 0x04u) |= 2u;
	say("clock", REG(RCC + 0x04u) >> 2 & 3u);
#endif
	APB1ENR &= ~7u;
	CR1(TIM2) = 1u;
	was = CNT(TIM2);
	for (volatile unsigned i = 0u; i < 20000u; i++)
		;
	say("still", CNT(TIM2) - was);
	APB1ENR |= 7u;
	start(TIM2, 1000000u, 0xffffffffu);
	start(TIM3, 1000u, 0xffffu);
	wait_us(200000u);
	say("ratio", (CNT(TIM3) + 1u) / 2u * 2u);       /* one either way */
	start(TIM4, 1000000u, 999u);
	DIER(TIM4) = 1u;
	REG(0xe000e100u) = 1u << 30;
	wait_us(100000u);
	DIER(TIM4) = 0;
	say("updates", updates > 89u && updates < 102u ? 100u : updates);
	start(TIM3, 1000000u, 0xffffu);
	CCR1(TIM3) = 40000u;
	SR(TIM3) = 0;
	wait_us(5000u);
	was = SR(TIM3) >> 1 & 1u;
	wait_us(45000u);
	say("compare", was << 4 | (SR(TIM3) >> 1 & 1u));
	start(TIM3, 1000000u, 2000u);
	CR1(TIM3) = 1u << 3 | 1u;
	wait_us(5000u);
	say("single", (CR1(TIM3) & 1u) << 8 | (SR(TIM3) & 1u) << 4 | (CNT(TIM3) != 0u));
	REG(IWDG) = 0xccccu;
	REG(IWDG) = 0x5555u;
	REG(IWDG + 4u) = 2u;                            /* by 16 */
	REG(IWDG + 8u) = LSI / 16u / 5u - 1u;           /* 200 ms */
	REG(IWDG) = 0xaaaau;
	for (;;) {
		wait_us(50000u);
		ms += 50u;
		if (ms <= 200u && ms % 100u == 0u)
			REG(IWDG) = 0xaaaau;
		say("bite", ms);
	}
}

void reset(void)
{
	(void)main();
	for (;;)
		;
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16 + 31])(void) = {
	[0] = (void (*)(void))0x20001000u, [1] = reset, [16 + 30] = tim4,
};
