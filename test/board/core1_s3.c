/*
 * core1_s3.c -- an ESP32-S3's second core, started as ESP-IDF starts it:
 * by SYSTEM's CORE_1_CONTROL_0, its clock on and its reset let go. Core 1's
 * entry, where the ROM goes by CORE_1_CONTROL_1, counts its starts and
 * then goes round counting; core 0 says on UART0, a line each, the
 * register as it reads back, whether core 1 has moved meanwhile, and how
 * often it has started. The last lines are RTC_CNTL's stall and a reset.
 */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))

#define UART_FIFO       REG(0x60000000u)
#define UART_STATUS     REG(0x6000001cu)
#define CONTROL         REG(0x600c0000u)    /* SYSTEM_CORE_1_CONTROL_0 */
#define RUNSTALL        1u
#define CLKGATE_EN      2u
#define RESETING        4u
#define BOOT_ADDRESS    REG(0x600c0004u)    /* SYSTEM_CORE_1_CONTROL_1 */
#define RTC_OPTIONS0    REG(0x60008000u)
#define RTC_CPU_STALL   REG(0x600080bcu)

static volatile uint32_t starts;
static volatile uint32_t count;
static volatile uint32_t core;

static void put(char c)
{
	while (((UART_STATUS >> 16) & 0x3ffu) > 100u) {
	}
	UART_FIFO = (uint8_t)c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void hex(uint32_t v)
{
	for (int i = 28; i >= 0; i -= 4)
		put("0123456789abcdef"[(v >> i) & 15u]);
}

static void wait(uint32_t cycles)
{
	uint32_t from, now;

	__asm__ volatile ("rsr %0, ccount" : "=a" (from));
	do {
		__asm__ volatile ("rsr %0, ccount" : "=a" (now));
	} while (now - from < cycles);
}

/* Core 1, called by its ROM. */
static void second(void)
{
	uint32_t id;

	__asm__ volatile ("rsr %0, prid" : "=a" (id));
	core = id;
	starts++;
	for (;;)
		count++;
}

/* What core 1 does while core 0 looks: 4 million cycles for its ROM, then up
 * to 16 million for a count, the two cores taking turns under -icount. */
static void look(const char *what)
{
	uint32_t before;

	wait(4000000u);
	before = count;
	for (int i = 0; i < 16 && count == before; i++)
		wait(1000000u);
	say(what);
	say(": control ");
	hex(CONTROL);
	say(count != before ? " runs" : " held");
	say(", starts ");
	hex(starts);
	say("\r\n");
}

void start(void);

void start(void)
{
	starts = 0u;
	count = 0u;
	core = 0u;
	BOOT_ADDRESS = (uint32_t)second;
	look("at reset");
	CONTROL = CONTROL | CLKGATE_EN;
	look("clock on");
	CONTROL = CONTROL & ~RESETING;
	look("let go");
	say("core ");
	hex(core);
	say("\r\n");
	CONTROL = CONTROL | RUNSTALL;
	look("stalled");
	CONTROL = CONTROL & ~RUNSTALL;
	look("unstalled");
	RTC_CPU_STALL = (RTC_CPU_STALL & ~(0x3fu << 20)) | 0x21u << 20;
	RTC_OPTIONS0 = (RTC_OPTIONS0 & ~3u) | 2u;
	look("RTC stall");
	CONTROL = CONTROL | RESETING;
	CONTROL = CONTROL & ~RESETING;
	look("reset under it");
	RTC_OPTIONS0 = RTC_OPTIONS0 & ~3u;
	look("RTC let go");
	CONTROL = CONTROL | RESETING;
	look("in reset");
	CONTROL = CONTROL & ~RESETING;
	look("let go again");
	say("ready\r\n");
	for (;;) {
	}
}
