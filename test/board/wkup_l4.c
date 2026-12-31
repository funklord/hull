/*
 * wkup_l4.c -- an STM32L475's WKUP pins and its pads in Standby
 * (B-L475E-IOT01A), under a pc machine of hull's (test/board_test.sh's
 * `wakes`). Each start counts itself in the backup register 0 and says, on
 * USART1, a line each, in hex:
 *   start N    how many starts before this one
 *   sr1 N      PWR_SR1: SBF 100, and WUF2 2 where the button ended it
 *   cr3 N      PWR_CR3, a Standby's end no reset of it: 8402 after one
 *              begun with APC, EWUP2 and EIWUL
 *   led N      LED2, PB14, as an input with no pull of its own: 1 while
 *              PWR_PUCR's, under APC, still holds it
 *   button N   PC13's IDR: 0 where it is still held down
 *   edge N     EXTI's PR1 once PB5, high before SYSCFG_EXTICR2 named its
 *              port, went low, the falling edge asked for: 20
 * then goes into Standby, saying `sleep N` first:
 *   start 0    PB14 and PB13 outputs driven high, PB14 held up by
 *              PWR_PUCRB and PC13 by PWR_PUCRC, PB13 by nothing; WKUP2
 *              listening for the falling edge
 *   start 1    WUF2 left set, which ends the Standby at once
 *   start 2    WUF2 cleared, WKUP2 for the rising edge
 *   start 3    done
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define USART_CR1  REG(0x40013800u)
#define USART_ISR  REG(0x4001381cu)
#define USART_TDR  REG(0x40013828u)
#define AHB2ENR    REG(0x4002104cu)
#define APB1ENR1   REG(0x40021058u)
#define APB2ENR    REG(0x40021060u)
#define EXTICR2    REG(0x4001000cu)
#define EXTI_IMR1  REG(0x40010400u)
#define EXTI_FTSR1 REG(0x4001040cu)
#define EXTI_PR1   REG(0x40010414u)
#define PWR_CR1    REG(0x40007000u)
#define PWR_CR3    REG(0x40007008u)
#define PWR_CR4    REG(0x4000700cu)
#define PWR_SR1    REG(0x40007010u)
#define PWR_SCR    REG(0x40007018u)
#define PWR_PUCRB  REG(0x40007028u)
#define PWR_PUCRC  REG(0x40007030u)
#define GPIOB      0x48000400u
#define GPIOC      0x48000800u
#define MODER(g)   REG((g) + 0x00u)
#define PUPDR(g)   REG((g) + 0x0cu)
#define IDR(g)     REG((g) + 0x10u)
#define BSRR(g)    REG((g) + 0x18u)
#define RTC_BKP0R  REG(0x40002850u)
#define SCB_SCR    REG(0xe000ed10u)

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

static void standby(uint32_t start)
{
	RTC_BKP0R = start + 1u;
	say("sleep", start);
	PWR_CR1 = (PWR_CR1 & ~7u) | 3u;
	SCB_SCR |= 1u << 2;
	__asm__ volatile("dsb\n\twfi");
	say("ran on", start);
	for (;;)
		;
}

int main(void)
{
	uint32_t start;

	USART_CR1 = 1u << 3 | 1u;
	APB1ENR1 |= 1u << 28 | 1u << 10;                 /* PWR, RTC */
	AHB2ENR |= 1u << 1 | 1u << 2;                    /* GPIOB, GPIOC */
	PWR_CR1 |= 1u << 8;                              /* DBP */
	start = RTC_BKP0R;
	say("start", start);
	say("sr1", PWR_SR1);
	say("cr3", PWR_CR3);
	MODER(GPIOB) &= ~(3u << 28);                     /* PB14, PC13: inputs */
	MODER(GPIOC) &= ~(3u << 26);
	say("led", IDR(GPIOB) >> 14 & 1u);
	say("button", IDR(GPIOC) >> 13 & 1u);
	MODER(GPIOB) &= ~(3u << 10);                     /* PB5: an input, pulled up */
	PUPDR(GPIOB) = (PUPDR(GPIOB) & ~(3u << 10)) | 1u << 10;
	APB2ENR |= 1u;                                   /* SYSCFG */
	EXTICR2 = 1u << 4;                               /* line 5 from port B */
	EXTI_FTSR1 |= 1u << 5;
	EXTI_IMR1 |= 1u << 5;
	EXTI_PR1 = 1u << 5;
	PUPDR(GPIOB) = (PUPDR(GPIOB) & ~(3u << 10)) | 2u << 10;
	say("edge", EXTI_PR1);
	EXTI_IMR1 &= ~(1u << 5);
	EXTI_PR1 = 1u << 5;
	switch (start) {
	case 0u:
		BSRR(GPIOB) = 1u << 14 | 1u << 13;
		MODER(GPIOB) = (MODER(GPIOB) & ~(15u << 26)) | 5u << 26;
		PWR_PUCRB = 1u << 14;
		PWR_PUCRC = 1u << 13;
		PWR_CR3 |= 1u << 10;                      /* APC */
		PWR_CR4 |= 1u << 1;                       /* WP2: falling */
		PWR_CR3 |= 1u << 1;                       /* EWUP2 */
		PWR_SCR = 0x11fu;
		break;
	case 1u:
		PWR_SCR = 1u << 8;                        /* SBF alone: WUF2 stands */
		break;
	case 2u:
		PWR_CR4 &= ~(1u << 1);                    /* rising */
		PWR_SCR = 0x11fu;
		break;
	default:
		say("done", start);
		for (;;)
			;
	}
	standby(start);
	return 0;
}

void reset(void)
{
	(void)main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16])(void) = {
	[0] = (void (*)(void))0x20001000u, [1] = reset,
};
