/*
 * flash_stm32.c -- the internal flash of an STM32F100 (STM32VLDISCOVERY),
 * with -DF103 of an STM32F103C8 (Blue Pill), and with -DL4 of an STM32L475 (B-L475E-IOT01A) worked by its registers, under
 * a pc machine of hull's (test/board_test.sh). On USART1, a line each:
 *   boot N          how many marks the last page holds, one a start
 *   locked WORD     what a program with the controller locked left
 *   erased WORD     a page erased
 *   written WORD    a program of it, 0x5678
 *   again WORD ERR  another over it, 0x1234, and the status it gave
 *   zero WORD       a 0 over it, which either chip takes
 * and then a mark is programmed in the last page and the core reset, until
 * there are three: `done`. A mark half programmed, by a power cut, is `torn`;
 * on the L4 its read is an ECC error first, `ecc ECCR` from the NMI.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define FPEC 0x40022000u
#ifdef L4
#define USART_CR1 REG(0x40013800u)
#define USART_BRR REG(0x4001380cu)
#define USART_ISR REG(0x4001381cu)
#define USART_TDR REG(0x40013828u)
#define KEYR   REG(FPEC + 0x08u)
#define SR     REG(FPEC + 0x10u)
#define CR     REG(FPEC + 0x14u)
#define BSY    (1u << 16)
#define ERRORS 0xc3fau
#define SIZE   0x100000u
#define PAGE   2048u
#define UNIT   8u
#else
#define USART_CR1 REG(0x4001380cu)
#define USART_BRR REG(0x40013808u)
#define USART_ISR REG(0x40013800u)
#define USART_TDR REG(0x40013804u)
#define KEYR   REG(FPEC + 0x04u)
#define SR     REG(FPEC + 0x0cu)
#define CR     REG(FPEC + 0x10u)
#define AR     REG(FPEC + 0x14u)
#define BSY    (1u << 0)
#define ERRORS 0x14u
#ifdef F103
#define SIZE   0x10000u
#else
#define SIZE   0x20000u
#endif
#define PAGE   1024u
#define UNIT   2u
#endif
#define FLASH  0x08000000u
#define MARKS  (FLASH + SIZE - PAGE)
#define TRIED  (MARKS - PAGE)

static void put(char c)
{
	while (!(USART_ISR & (1u << 7)))
		;
	USART_TDR = (uint8_t)c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void number(uint32_t value)
{
	put(' ');
	for (int at = 28; at >= 0; at -= 4) {
		unsigned digit = value >> at & 15u;

		put((char)(digit < 10u ? '0' + digit : 'a' + digit - 10u));
	}
}

static void wait(void)
{
	while (SR & BSY)
		;
}

/* A unit whose every 16 bits are `value`. */
static void program(uint32_t at, uint16_t value)
{
	wait();
	SR = ERRORS;
	CR = 1u;
#ifdef L4
	REG(at) = value * 0x10001u;
	REG(at + 4u) = value * 0x10001u;
#else
	*(volatile uint16_t *)at = value;
#endif
	wait();
	CR = 0u;
}

static void erase(uint32_t at)
{
	wait();
	SR = ERRORS;
#ifdef L4
	CR = 1u << 1 | ((at - FLASH) / PAGE) << 3;   /* the bank is the page number's ninth bit */
	CR |= 1u << 16;
#else
	CR = 1u << 1;
	AR = at;
	CR |= 1u << 6;
#endif
	wait();
	CR = 0u;
}

#define HALF(address) (*(volatile uint16_t *)(address))

void reset(void);
void nmi(void);

#ifdef L4
/* An ECC error that cannot be put right: said, and cleared by a one. */
void nmi(void)
{
	say("ecc");
	number(REG(FPEC + 0x18u));
	say("\r\n");
	REG(FPEC + 0x18u) = 1u << 31;
}
#endif

void reset(void)
{
	uint32_t marks = 0u;

	USART_BRR = 0x341u;
#ifdef L4
	REG(0x40021060u) |= 1u << 14;
	USART_CR1 = 1u << 3 | 1u << 2 | 1u;
#else
	REG(0x40021018u) |= 1u << 14 | 1u << 2;
	USART_CR1 = 1u << 13 | 1u << 3 | 1u << 2;
#endif
	while (marks < 3u && HALF(MARKS + marks * UNIT) == 0xa5a5u)
		marks++;
	say("boot");
	number(marks);
	say("\r\n");
	if (HALF(MARKS + marks * UNIT) != 0xffffu) {
		const uint16_t half = HALF(MARKS + marks * UNIT);

		say("torn");
		number(half);
		say("\r\n");
		for (;;)
			;
	}
	if (marks == 3u) {
		say("done\r\n");
		for (;;)
			;
	}
	if (marks == 0u) {
#ifndef L4
		CR = 1u;
#endif
		HALF(TRIED) = 0x9999u;
		say("locked");
		number(HALF(TRIED));
		KEYR = 0x45670123u;
		KEYR = 0xcdef89abu;
		program(TRIED, 0x1111u);
		erase(TRIED);
		say("\r\nerased");
		number(HALF(TRIED));
		program(TRIED, 0x5678u);
		say("\r\nwritten");
		number(HALF(TRIED));
		program(TRIED, 0x1234u);
		say("\r\nagain");
		number(HALF(TRIED));
		number(SR & ERRORS);
		program(TRIED, 0u);
		say("\r\nzero");
		number(HALF(TRIED));
		say("\r\n");
	} else {
		KEYR = 0x45670123u;
		KEYR = 0xcdef89abu;
	}
	program(MARKS + marks * UNIT, 0xa5a5u);
	REG(0xe000ed0cu) = 0x05fa0004u;   /* SYSRESETREQ */
	for (;;)
		;
}

#ifdef L4
__attribute__((section(".vectors"), used)) void *const vectors[3] = {
	(void *)0x20002000u, (void *)reset, (void *)nmi,
};
#else
__attribute__((section(".vectors"), used)) void *const vectors[2] = {
	(void *)0x20002000u, (void *)reset,
};
#endif
