/*
 * rtc_l4.c -- an STM32L475's RTC and low-power modes (B-L475E-IOT01A), under
 * a pc machine of hull's (test/board_test.sh). On USART1, a line each, in hex:
 *   boot N     PWR's SBF: 0 at power-on, 1 after a Standby the RTC ended
 * At power-on:
 *   time N     the calendar just set, 12:34:56 (00123456)
 *   stop N     the time when alarm A, at second 58, ended a Stop 2: 00123458
 *   alarm N    its flag, ALRAF: 1
 *   tim2 N     1 where TIM2, counting at 1 kHz, stood still through the
 *              Stop, as every clock but the LSE and LSI does: under 50
 *              counts of its 2 s
 *   systick N  1 where SysTick stood still through it likewise
 * then the wake-up timer, 3 s of ck_spre, for a Standby, which ends in a reset:
 *   standby N  the backup register 0 written before it, 1234, a reset later
 *   after N    the time then, 00123501
 * and nothing past the WFI that began the Standby. With -DSHUTDOWN the same
 * by Shutdown, which leaves SBF 0: its end is told by the backup register,
 *   shutdown N 1234, and after N as Standby's.
 * With -DCALENDAR only the calendar as power-on left it, not set, which is
 * qemu's -rtc base:
 *   date N     RTC_DR, 00304101 for 2030-01-01, a Tuesday
 *   time N     RTC_TR
 *   inits N    ISR's INITS, 1 where the year is past 2000
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define USART_CR1 REG(0x40013800u)
#define USART_ISR REG(0x4001381cu)
#define USART_TDR REG(0x40013828u)
#define RCC        0x40021000u
#define APB1ENR1   REG(RCC + 0x58u)
#define BDCR       REG(RCC + 0x90u)
#define PWR_CR1    REG(0x40007000u)
#define PWR_SR1    REG(0x40007010u)
#define PWR_SCR    REG(0x40007018u)
#define RTC        0x40002800u
#define RTC_TR     REG(RTC + 0x00u)
#define RTC_DR     REG(RTC + 0x04u)
#define RTC_CR     REG(RTC + 0x08u)
#define RTC_ISR    REG(RTC + 0x0cu)
#define RTC_PRER   REG(RTC + 0x10u)
#define RTC_WUTR   REG(RTC + 0x14u)
#define RTC_ALRMAR REG(RTC + 0x1cu)
#define RTC_WPR    REG(RTC + 0x24u)
#define RTC_BKP0R  REG(RTC + 0x50u)
#define EXTI_IMR1  REG(0x40010400u)
#define EXTI_RTSR1 REG(0x40010408u)
#define EXTI_PR1   REG(0x40010414u)
#define NVIC_ISER0 REG(0xe000e100u)
#define NVIC_ISER1 REG(0xe000e104u)
#define SCB_SCR    REG(0xe000ed10u)
#define TIM2       0x40000000u
#define TIM2_CR1   REG(TIM2 + 0x00u)
#define TIM2_EGR   REG(TIM2 + 0x14u)
#define TIM2_CNT   REG(TIM2 + 0x24u)
#define TIM2_PSC   REG(TIM2 + 0x28u)
#define TIM2_ARR   REG(TIM2 + 0x2cu)
#define SYST_CSR   REG(0xe000e010u)
#define SYST_RVR   REG(0xe000e014u)
#define SYST_CVR   REG(0xe000e018u)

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

void rtc_wakeup(void)
{
	EXTI_PR1 = 1u << 20;
}

void rtc_alarm(void)
{
	EXTI_PR1 = 1u << 18;
}

/* A low-power mode by PWR_CR1's LPMS and SCR's SLEEPDEEP, then WFI. */
static void sleep_in(uint32_t lpms)
{
	PWR_CR1 = (PWR_CR1 & ~7u) | lpms;
	SCB_SCR |= 1u << 2;
	__asm__ volatile("dsb\n\twfi");
	SCB_SCR &= ~(1u << 2);
}

int main(void)
{
#ifdef SHUTDOWN
	const uint32_t woke = RTC_BKP0R == 0x1234u;
#else
	const uint32_t woke = PWR_SR1 >> 8 & 1u;
#endif

	USART_CR1 = 1u << 3 | 1u;
#ifdef CALENDAR
	APB1ENR1 |= 1u << 28 | 1u << 10;                /* PWR, RTC */
	say("date", RTC_DR);
	say("time", RTC_TR);
	say("inits", RTC_ISR >> 4 & 1u);
	for (;;)
		;
#endif
	say("boot", PWR_SR1 >> 8 & 1u);
	APB1ENR1 |= 1u << 28 | 1u << 10;                /* PWR, RTC */
	PWR_CR1 |= 1u << 8;                              /* DBP: the backup domain written */
	if (woke) {
#ifdef SHUTDOWN
		say("shutdown", RTC_BKP0R);
#else
		say("standby", RTC_BKP0R);
#endif
		say("after", RTC_TR);
		PWR_SCR = 1u << 8;
		for (;;)
			;
	}
	BDCR |= 1u;                                      /* LSEON */
	while (!(BDCR & 2u))
		;
	BDCR = (BDCR & ~(3u << 8)) | 1u << 8 | 1u << 15; /* the RTC on the LSE, enabled */
	RTC_WPR = 0xcau;
	RTC_WPR = 0x53u;
	RTC_ISR = 1u << 7;                               /* INIT */
	while (!(RTC_ISR & (1u << 6)))
		;
	RTC_PRER = 0x007f00ffu;
	RTC_TR = 0x123456u;
	RTC_DR = 0x26u << 16 | 2u << 13 | 0x12u << 8 | 0x22u;
	RTC_ISR = 0;
	say("time", RTC_TR);
	/* Alarm A at second 58, the rest masked; its interrupt on EXTI 18. */
	RTC_CR &= ~(1u << 8);
	while (!(RTC_ISR & 1u))
		;
	RTC_ALRMAR = 1u << 31 | 1u << 23 | 1u << 15 | 0x58u;
	RTC_CR |= 1u << 8 | 1u << 12;
	EXTI_IMR1 |= 1u << 18 | 1u << 20;
	EXTI_RTSR1 |= 1u << 18 | 1u << 20;
	NVIC_ISER1 = 1u << (41 - 32);
	NVIC_ISER0 = 1u << 3;
	/* TIM2 at 1 kHz of the 4 MHz the MSI gives at reset, and SysTick
	 * on the core's clock, down from 2^24, wrapping each 4 s. */
	APB1ENR1 |= 1u;
	TIM2_PSC = 3999u;
	TIM2_ARR = 0xffffffffu;
	TIM2_EGR = 1u;
	TIM2_CR1 = 1u;
	SYST_RVR = 0xffffffu;
	SYST_CVR = 0;
	SYST_CSR = 1u << 2 | 1u;
	{
		uint32_t tim_before = TIM2_CNT;
		uint32_t tick_before = SYST_CVR;
		uint32_t tim_after;
		uint32_t tick_after;

		sleep_in(2u);                            /* Stop 2 */
		tim_after = TIM2_CNT;
		tick_after = SYST_CVR;
		say("stop", RTC_TR);
		say("alarm", RTC_ISR >> 8 & 1u);
		say("tim2", tim_after - tim_before < 50u);
		/* Down, and round 2^24: what it took, past a wrap or not. */
		say("systick", ((tick_before - tick_after) & 0xffffffu) < 400000u);
	}
	RTC_ISR = ~(1u << 8 | 1u << 7);                  /* ALRAF cleared, INIT left alone */
	RTC_BKP0R = 0x1234u;
	/* The wake-up timer, 3 s of ck_spre, for a Standby. */
	RTC_CR &= ~(1u << 10);
	while (!(RTC_ISR & (1u << 2)))
		;
	RTC_WUTR = 2u;
	RTC_CR = (RTC_CR & ~7u) | 4u | 1u << 10 | 1u << 14;
#ifdef SHUTDOWN
	sleep_in(4u);                                    /* Shutdown */
#else
	sleep_in(3u);                                    /* Standby */
#endif
	say("woke past standby", RTC_TR);
	for (;;)
		;
}

void reset(void)
{
	(void)main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16 + 42])(void) = {
	[0] = (void (*)(void))0x20001000u, [1] = reset, [16 + 3] = rtc_wakeup, [16 + 41] = rtc_alarm,
};
