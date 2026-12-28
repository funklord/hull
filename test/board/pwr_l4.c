/*
 * pwr_l4.c -- an STM32L475's (B-L475E-IOT01A's) core voltage range and its
 * DWT cycle counter, under a pc machine of hull's with (icount 3)
 * (test/board_test.sh's `voltage`). On USART1, a line each, in hex:
 *   still N      CYCCNT moved with CYCCNTENA set and TRCENA clear: 0
 *   lsr N        DWT_LSR, the M4 having no lock: 0
 *   dwt4 C T     CYCCNT's and SysTick's counts over 1000000 of SysTick's
 *                cycles, at MSI's 4 MHz
 *   down N       PWR_SR2's VOSF right after VOS went to range 2: 1
 *   settled N    VOSF once waited for: 0
 *   msi16        MSI at 16 MHz in range 2 with no wait state, which needs
 *                2: a `latency` breach
 *   msi48        MSI at 48 MHz in range 2 with 4 wait states: a `sysclk`
 *                breach
 *   pll160       the PLL's VCO at 160 MHz in range 2: a `pll` breach
 *   reglpf N     PWR_SR2's REGLPF under LPR at 4 MHz, past low-power run's
 *                2 MHz: 1, and an `lprun` breach
 *   up N         VOSF right after VOS went back to range 1: 1, and MSI at
 *                48 MHz before it cleared: a second `sysclk` breach
 *   pll80 N      SYSCLK on the PLL at 80 MHz in range 1 with 4 wait
 *                states, SWS: 3
 *   dwt80 C T    as dwt4, at 80 MHz
 *   hpre2 N      HPRE at /2, HCLK 40 MHz of SYSCLK's 80, with the 2 wait
 *                states 40 MHz needs: 8, and no `latency` breach
 *   pllm2 N      PLLRDY on HSI16 over M 2, a VCO of 320 MHz: 1, its input
 *                8 MHz and not the 16 before M; SYSCLK on it, 80 MHz
 *   tim2 C T     TIM2's and SysTick's counts over 1000000 of SysTick's, HCLK
 *                40 MHz and PPRE1 /2: TIM2 at twice PCLK1's 20 MHz, as many
 *   tim2q C T    as tim2 at PPRE1 /4: TIM2 at twice 10 MHz, half as many
 *   done
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define RCC        0x40021000u
#define RCC_CR     REG(RCC + 0x00u)
#define RCC_CFGR   REG(RCC + 0x08u)
#define HPRE_2     (8u << 4)
#define PLLCFGR    REG(RCC + 0x0cu)
#define APB1ENR1   REG(RCC + 0x58u)
#define PPRE1      (7u << 8)
#define TIM2_CR1   REG(0x40000000u)
#define TIM2_EGR   REG(0x40000014u)
#define TIM2_CNT   REG(0x40000024u)
#define TIM2_PSC   REG(0x40000028u)
#define TIM2_ARR   REG(0x4000002cu)
#define FLASH_ACR  REG(0x40022000u)
#define PWR_CR1    REG(0x40007000u)
#define PWR_SR2    REG(0x40007014u)
#define USART_CR1  REG(0x40013800u)
#define USART_ISR  REG(0x4001381cu)
#define USART_TDR  REG(0x40013828u)
#define SYST_CSR   REG(0xe000e010u)
#define SYST_RVR   REG(0xe000e014u)
#define SYST_CVR   REG(0xe000e018u)
#define DEMCR      REG(0xe000edfcu)
#define DWT_CTRL   REG(0xe0001000u)
#define DWT_CYCCNT REG(0xe0001004u)
#define DWT_LSR    REG(0xe0001fb4u)
#define VOSF       (1u << 10)
#define REGLPF     (1u << 9)
#define LPR        (1u << 14)

static void put(char c)
{
	while (!(USART_ISR & (1u << 7)))
		;
	USART_TDR = (uint8_t)c;
}

static void hex(uint32_t value)
{
	put(' ');
	for (int at = 28; at >= 0; at -= 4)
		put("0123456789abcdef"[value >> at & 15u]);
}

static void say(const char *text, uint32_t value, int numbers)
{
	while (*text != '\0')
		put(*text++);
	if (numbers > 0)
		hex(value);
	put('\n');
}

/* Whether `bit` of `reg` came to `want` within a bounded wait. */
static uint32_t wait_for(volatile uint32_t *reg, uint32_t bit, uint32_t want)
{
	for (uint32_t spins = 0u; spins < 200000u; spins++)
		if ((*reg & bit) == want)
			return 1u;
	return 0u;
}

/* VOS to `range`, PWR_CR1 9:10, the rest of CR1 kept. */
static void vos(uint32_t range)
{
	PWR_CR1 = (PWR_CR1 & ~(3u << 9)) | range << 9;
}

/* MSI to MSIRANGE `range` by MSIRGSEL, 6 for 4 MHz, 8 for 16, 11 for 48. */
static void msi(uint32_t range)
{
	RCC_CR = (RCC_CR & ~(15u << 4)) | range << 4 | 1u << 3;
	(void)wait_for(&RCC_CR, 1u << 1, 1u << 1);
}

static void latency(uint32_t ws)
{
	FLASH_ACR = (FLASH_ACR & ~7u) | ws;
}

/* CYCCNT against SysTick, both on the processor clock, over 1000000 of
 * SysTick's counts, said as NAME CYCLES TICKS. */
static void measure_of(const char *name, volatile uint32_t *counter)
{
	uint32_t cycles, ticks, start_tick, start_cycle;

	SYST_CSR = 0u;
	SYST_RVR = 0xffffffu;
	SYST_CVR = 0u;
	SYST_CSR = 5u;                                  /* ENABLE, CLKSOURCE the processor's */
	start_tick = SYST_CVR;
	start_cycle = *counter;
	do {
		ticks = (start_tick - SYST_CVR) & 0xffffffu;
		cycles = *counter - start_cycle;
	} while (ticks < 1000000u);
	SYST_CSR = 0u;
	while (*name != '\0')
		put(*name++);
	hex(cycles);
	hex(ticks);
	put('\n');
}

static void measure(const char *name)
{
	measure_of(name, &DWT_CYCCNT);
}

/* TIM2 free running from PSC 0, its count against SysTick's at PPRE1 `ppre`
 * (CFGR 8:10). */
static void measure_tim2(const char *name, uint32_t ppre)
{
	RCC_CFGR = (RCC_CFGR & ~PPRE1) | ppre << 8;
	measure_of(name, &TIM2_CNT);
}

int main(void)
{
	uint32_t was;

	USART_CR1 = 1u << 13 | 1u << 3 | 1u;
	/* CYCCNTENA alone counts nothing; TRCENA with it does. */
	DWT_CTRL |= 1u;
	was = DWT_CYCCNT;
	for (volatile uint32_t spin = 0u; spin < 1000u; spin++)
		;
	say("still", DWT_CYCCNT - was, 1);
	DEMCR |= 1u << 24;
	DWT_CYCCNT = 0u;
	say("lsr", DWT_LSR, 1);
	measure("dwt4");

	/* Down to range 2 at 4 MHz, as the HAL does: VOSF waited for. */
	vos(2u);
	say("down", PWR_SR2 & VOSF ? 1u : 0u, 1);
	say("settled", wait_for(&PWR_SR2, VOSF, 0u) ? PWR_SR2 & VOSF : 0xffu, 1);

	/* Range 2's limits broken, one at a time. */
	latency(0u);
	msi(8u);
	say("msi16", 0u, 0);
	latency(4u);
	msi(11u);
	say("msi48", 0u, 0);
	msi(6u);
	latency(0u);
	RCC_CR |= 1u << 8;                              /* HSION */
	(void)wait_for(&RCC_CR, 1u << 10, 1u << 10);
	PLLCFGR = 2u | 10u << 8 | 1u << 24;             /* HSI16 by 1 and 10, R by 2: 160, 80 MHz */
	RCC_CR |= 1u << 24;
	(void)wait_for(&RCC_CR, 1u << 25, 1u << 25);
	say("pll160", 0u, 0);
	RCC_CR &= ~(1u << 24);
	PWR_CR1 |= LPR;
	say("reglpf", PWR_SR2 & REGLPF ? 1u : 0u, 1);
	PWR_CR1 &= ~LPR;

	/* Up to range 1 without waiting for VOSF, then waiting, and to 80 MHz. */
	latency(4u);
	vos(1u);
	say("up", PWR_SR2 & VOSF ? 1u : 0u, 1);
	msi(11u);
	(void)wait_for(&PWR_SR2, VOSF, 0u);
	msi(6u);
	RCC_CR |= 1u << 24;
	(void)wait_for(&RCC_CR, 1u << 25, 1u << 25);
	RCC_CFGR = (RCC_CFGR & ~3u) | 3u;               /* SW: the PLL */
	(void)wait_for(&RCC_CFGR, 3u << 2, 3u << 2);
	say("pll80", RCC_CFGR >> 2 & 3u, 1);
	measure("dwt80");

	/* AHB at half SYSCLK, its wait states lowered to HCLK's 40 MHz; then
	 * the PLL again over M 2, by 40 and R by 4: 8, 320 and 80 MHz. */
	RCC_CFGR |= HPRE_2;
	latency(2u);
	say("hpre2", RCC_CFGR >> 4 & 15u, 1);
	RCC_CFGR &= ~3u;                                /* SW: MSI */
	(void)wait_for(&RCC_CFGR, 3u << 2, 0u);
	RCC_CR &= ~(1u << 24);
	(void)wait_for(&RCC_CR, 1u << 25, 0u);
	PLLCFGR = 2u | 1u << 4 | 40u << 8 | 1u << 24 | 1u << 25;
	RCC_CR |= 1u << 24;
	say("pllm2", wait_for(&RCC_CR, 1u << 25, 1u << 25), 1);
	RCC_CFGR = (RCC_CFGR & ~3u) | 3u;
	(void)wait_for(&RCC_CFGR, 3u << 2, 3u << 2);

	/* TIM2 on APB1 divided: twice PCLK1, which HCLK by PPRE1 is. */
	APB1ENR1 |= 1u;
	TIM2_PSC = 0u;
	TIM2_ARR = 0xffffffffu;
	TIM2_EGR = 1u;                                  /* UG: PSC taken */
	TIM2_CR1 = 1u;
	measure_tim2("tim2", 4u);                       /* /2 */
	measure_tim2("tim2q", 5u);                      /* /4 */
	RCC_CFGR &= ~PPRE1;
	say("done", 0u, 0);
	for (;;)
		;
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
