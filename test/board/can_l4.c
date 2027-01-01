/*
 * can_l4.c -- an STM32L475's bxCAN (B-L475E-IOT01A) at 500 kbit/s from the
 * 4 MHz it starts with, on PB8 and PB9, after RM0351, under a pc machine of
 * hull's (test/board_test.sh, test/board/can_parts.py). can_avr.c does the
 * same on an Arduino's MCP2515. On USART1:
 *   reset 0C02      CAN_MSR's low half after a reset, asleep, both pins high
 *   filter 1        of 123 and 124 sent to itself in loopback, one let in
 *   up 0C00         on the bus, CAN_MSR
 *   deaf N over F   at a frame of id 7E0: half a second without reading, then
 *                   the frames held and CAN_RF0R, whose 10 is an overrun
 *   flags F         CAN_ESR's low three bits, at each change of them
 * A byte on USART1 sends the frame 302#55. A frame whose id ends in 0 is
 * sent back with the id two higher; frames are
 * looked for only where the NVIC has CAN1_RX0 pending.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define USART_CR1  REG(0x40013800u)
#define USART_ISR  REG(0x4001381cu)
#define USART_RDR  REG(0x40013824u)
#define USART_TDR  REG(0x40013828u)
#define AHB2ENR    REG(0x4002104cu)
#define APB1ENR1   REG(0x40021058u)
#define APB2ENR    REG(0x40021060u)
#define MODER_B    REG(0x48000400u)
#define AFRH_B     REG(0x48000424u)
#define NVIC_ISPR0 REG(0xe000e200u)
#define NVIC_ICPR0 REG(0xe000e280u)
#define SYST_CSR   REG(0xe000e010u)
#define SYST_RVR   REG(0xe000e014u)

#define CAN(offset) REG(0x40006400u + (offset))
#define MCR   CAN(0x00u)
#define MSR   CAN(0x04u)
#define TSR   CAN(0x08u)
#define RF0R  CAN(0x0cu)
#define IER   CAN(0x14u)
#define ESR   CAN(0x18u)
#define BTR   CAN(0x1cu)
#define TI0R  CAN(0x180u)
#define TDT0R CAN(0x184u)
#define TDL0R CAN(0x188u)
#define TDH0R CAN(0x18cu)
#define RI0R  CAN(0x1b0u)
#define RDT0R CAN(0x1b4u)
#define RDL0R CAN(0x1b8u)
#define RDH0R CAN(0x1bcu)
#define FMR   CAN(0x200u)
#define FS1R  CAN(0x20cu)
#define FA1R  CAN(0x21cu)
#define F0R1  CAN(0x240u)
#define F0R2  CAN(0x244u)

/* 500 kbit/s of 4 MHz: eight quanta, sampled after the sixth. */
#define TIMING (1u << 20 | 4u << 16)
#define LBKM   (1u << 30)
#define TME0   (1u << 26)
#define RX0    (1u << 20)

static void put(char c)
{
	while (!(USART_ISR & 0x80u))
		;
	USART_TDR = (uint8_t)c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void hex(uint32_t v, unsigned digits)
{
	while (digits-- > 0u)
		put("0123456789ABCDEF"[v >> (4u * digits) & 15u]);
}

static void wait_ms(unsigned ms)
{
	while (ms-- > 0u) {
		while (!(SYST_CSR & 0x10000u))
			;
	}
}

static void send(uint32_t id, uint32_t length, uint32_t low, uint32_t high)
{
	for (unsigned tries = 0u; !(TSR & TME0); tries++) {
		if (tries == 200u)
			return;
		wait_ms(1u);
	}
	TDT0R = length;
	TDL0R = low;
	TDH0R = high;
	TI0R = id | 1u;
}

static void timing(uint32_t value)
{
	MCR = 1u;
	while (!(MSR & 1u))
		;
	BTR = value;
	MCR = 0u;
	while (MSR & 1u)
		;
}

static void let_go(void)
{
	RF0R = 0x20u;
	while (RF0R & 0x20u)
		;
}

static void filter(uint32_t id, uint32_t mask)
{
	FMR |= 1u;
	FA1R = 0u;
	FS1R = 1u;
	F0R1 = id;
	F0R2 = mask;
	FA1R = 1u;
	FMR &= ~1u;
}

static int main(void)
{
	uint32_t flags = 0u, now;

	AHB2ENR |= 3u;
	APB1ENR1 |= 1u << 25;
	APB2ENR |= 1u << 14;
	(void)APB2ENR;
	SYST_RVR = 3999u;
	SYST_CSR = 5u;
	USART_CR1 = 13u;
	AFRH_B = (AFRH_B & ~0xffu) | 0x99u;
	MODER_B = (MODER_B & ~0xf0000u) | 0xa0000u;
	say("reset ");
	hex(MSR, 4u);
	filter(0x123u << 21, 0x7ffu << 21);
	timing(TIMING | LBKM);
	send(0x123u << 21, 1u, 0x55u, 0u);
	send(0x124u << 21, 1u, 0x55u, 0u);
	wait_ms(5u);
	say("\r\nfilter ");
	hex(RF0R & 3u, 1u);
	while (RF0R & 3u)
		let_go();
	filter(0u, 0u);
	IER = 2u;
	/* Back by itself from bus-off. */
	timing(TIMING);
	MCR = 0x40u;
	say("\r\nup ");
	hex(MSR, 4u);
	say("\r\n");
	for (;;) {
		NVIC_ICPR0 = RX0;
		if (NVIC_ISPR0 & RX0) {
			uint32_t id = RI0R, length = RDT0R & 15u, low = RDL0R, high = RDH0R;

			let_go();
			if (id == 0x7e0u << 21) {
				unsigned held = 0u;

				wait_ms(500u);
				now = RF0R;
				for (; RF0R & 3u; held++)
					let_go();
				say("deaf ");
				hex(held, 1u);
				say(" over ");
				hex(now, 2u);
				say("\r\n");
				RF0R = 0x18u;
				continue;
			}
			if ((id & 4u) ? (id >> 3 & 15u) == 0u : (id >> 21 & 15u) == 0u)
				send(id | ((id & 4u) ? 2u << 3 : 2u << 21), length, low, high);
		}
		if (USART_ISR & 0x20u) {
			(void)USART_RDR;
			send(0x302u << 21, 1u, 0x55u, 0u);
		}
		now = ESR & 7u;
		if (now != flags) {
			flags = now;
			say("flags ");
			hex(flags, 2u);
			say("\r\n");
		}
	}
	return 0;
}

void reset(void);

void reset(void)
{
	(void)main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16])(void) = {
	[0] = (void (*)(void))0x20001000u, [1] = reset,
};
