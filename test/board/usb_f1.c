/*
 * usb_f1.c -- a USB device on a Blue Pill's STM32F103, under a pc machine of
 * hull's with (usb host) (test/board_test.sh): ST's full-speed controller
 * set up as RM0008 23.4 has it, 48 MHz from the PLL on the crystal over 1.5,
 * D+ held low until all is ready, then the device usb_dwc2.c is, of one
 * configuration whose bulk endpoint 1 says back each packet it is sent in
 * capitals; all on USB_LP, IRQ 20. On USART1, a line each:
 *   ready            D+ let go of
 *   reset            a bus reset
 *   address N        SET_ADDRESS taken, in hex
 *   configured N     SET_CONFIGURATION taken
 *   echo N           bytes of a packet said back
 *   suspend          the bus idle 3 ms, the controller put to sleep (FSUSP)
 *   resume           resumed, and awake
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#define RCC_CR     REG(0x40021000u)
#define RCC_CFGR   REG(0x40021004u)
#define RCC_APB2ENR REG(0x40021018u)
#define RCC_APB1ENR REG(0x4002101cu)
#define FLASH_ACR  REG(0x40022000u)
#define GPIOA_CRH  REG(0x40010804u)
#define GPIOA_BRR  REG(0x40010814u)
#define USART_SR   REG(0x40013800u)
#define USART_DR   REG(0x40013804u)
#define USART_CR1  REG(0x4001380cu)
#define NVIC_ISER0 REG(0xe000e100u)

#define EPR(n)  REG(0x40005c00u + 4u * (n))
#define CNTR    REG(0x40005c40u)
#define ISTR    REG(0x40005c44u)
#define DADDR   REG(0x40005c4cu)
#define BTABLE  REG(0x40005c50u)
/* A halfword of the packet memory by its byte offset. */
#define RAM(at) REG(0x40006000u + 2u * (at))

#define CTR_RX  (1u << 15)
#define SETUP   (1u << 11)
#define CTR_TX  (1u << 7)
#define TOGGLES 0x7070u
#define RX(stat) ((uint32_t)(stat) << 12)
#define TX(stat) ((uint32_t)(stat) << 4)
enum { STALL = 1, NAK, VALID };
#define CONTROL (1u << 9)
#define I_RESET (1u << 10)
#define I_SUSP  (1u << 11)
#define I_WKUP  (1u << 12)
#define I_CTR   (1u << 15)

/* The buffers, behind the table of two endpoints: 64 bytes each way. */
#define IN_AT(n)  (64u + 128u * (n))
#define OUT_AT(n) (128u + 128u * (n))

static const uint8_t device[18] = {
	18, 1, 0x00, 0x02, 0xff, 0x00, 0x00, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 1,
};
static const uint8_t configuration[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 50,
	9, 4, 0, 0, 2, 0xff, 0, 0, 0,
	7, 5, 0x01, 2, 64, 0, 0,
	7, 5, 0x81, 2, 64, 0, 0,
};

static uint8_t data[64];
static uint32_t configured, address;

static void put(char c)
{
	while (!(USART_SR & (1u << 7)))
		;
	USART_DR = (uint8_t)c;
}

static void say(const char *text, int value, uint32_t number)
{
	while (*text != '\0')
		put(*text++);
	if (value) {
		put(' ');
		put("0123456789abcdef"[number >> 4 & 15u]);
		put("0123456789abcdef"[number & 15u]);
	}
	put('\n');
}

/* The bits `which` of an endpoint's status and toggles made `want`. */
static void change(uint32_t ep, uint32_t which, uint32_t want)
{
	const uint32_t is = EPR(ep);

	EPR(ep) = (is & 0x070fu) | CTR_RX | CTR_TX | ((is ^ want) & which);
}

static void send(uint32_t ep, const uint8_t *bytes, uint32_t length)
{
	for (uint32_t at = 0u; at < length; at += 2u)
		RAM(IN_AT(ep) + at) = bytes[at] | (uint32_t)(at + 1u < length ? bytes[at + 1u] : 0u) << 8;
	RAM(8u * ep + 2u) = length;
	change(ep, TX(3), TX(VALID));
}

static uint32_t receive(uint32_t ep)
{
	const uint32_t length = RAM(8u * ep + 6u) & 0x3ffu;

	for (uint32_t at = 0u; at < length && at < 64u; at++)
		data[at] = (uint8_t)(RAM(OUT_AT(ep) + (at & ~1u)) >> (at & 1u ? 8 : 0));
	return length;
}

static void opened(uint32_t ep, uint32_t type)
{
	RAM(8u * ep) = IN_AT(ep);
	RAM(8u * ep + 2u) = 0u;
	RAM(8u * ep + 4u) = OUT_AT(ep);
	RAM(8u * ep + 6u) = 1u << 15 | 1u << 10;        /* two blocks of 32 */
	EPR(ep) = type | ep;
	change(ep, TOGGLES, RX(VALID) | TX(NAK));
}

static void request(void)
{
	const uint32_t type = data[0], code = data[1], value = data[2] | (uint32_t)data[3] << 8;
	const uint32_t length = data[6] | (uint32_t)data[7] << 8;

	if (type == 0x80u && code == 6u && (value >> 8 == 1u || value >> 8 == 2u)) {   /* GET_DESCRIPTOR */
		const uint32_t size = value >> 8 == 1u ? sizeof device : sizeof configuration;

		send(0u, value >> 8 == 1u ? device : configuration, length < size ? length : size);
	} else if (type == 0x00u && code == 5u) {       /* SET_ADDRESS: after the status stage */
		address = 0x80u | (value & 0x7fu);
		send(0u, 0, 0u);
		say("address", 1, value);
	} else if (type == 0x80u && code == 8u) {       /* GET_CONFIGURATION */
		uint8_t one = (uint8_t)configured;

		send(0u, &one, 1u);
	} else if (type == 0x00u && code == 9u) {       /* SET_CONFIGURATION */
		configured = value & 0xffu;
		opened(1u, 0u);
		send(0u, 0, 0u);
		say("configured", 1, configured);
	} else {
		change(0u, RX(3) | TX(3), RX(STALL) | TX(STALL));
		return;
	}
	change(0u, RX(3), RX(VALID));
}

void usb_lp(void)
{
	uint32_t pending = ISTR;

	if (pending & I_RESET) {
		ISTR = 0xffffu & ~I_RESET;
		CNTR &= ~(3u << 2);
		address = configured = 0u;
		opened(0u, CONTROL);
		DADDR = 0x80u;
		say("reset", 0, 0u);
		return;
	}
	if (pending & I_WKUP) {
		CNTR &= ~(3u << 2);                     /* FSUSP and LP_MODE */
		ISTR = 0xffffu & ~I_WKUP;
		say("resume", 0, 0u);
	}
	if (pending & I_SUSP) {
		CNTR |= 1u << 3;
		CNTR |= 1u << 2;
		ISTR = 0xffffu & ~I_SUSP;
		say("suspend", 0, 0u);
	}
	while ((pending = ISTR) & I_CTR) {
		const uint32_t ep = pending & 15u, is = EPR(ep);

		if (is & CTR_TX) {
			EPR(ep) = (is & 0x070fu) | CTR_RX;
			if (ep == 0u && address != 0u) {
				DADDR = address;
				address = 0u;
			}
		}
		if (!(is & CTR_RX))
			continue;
		if (ep == 0u) {
			(void)receive(0u);
			EPR(0) = (EPR(0) & 0x070fu) | CTR_TX;
			if (is & SETUP)
				request();
			else
				change(0u, RX(3), RX(VALID));
		} else {
			const uint32_t length = receive(ep);

			EPR(ep) = (EPR(ep) & 0x070fu) | CTR_TX;
			for (uint32_t i = 0u; i < length; i++)
				if (data[i] >= 'a' && data[i] <= 'z')
					data[i] = (uint8_t)(data[i] - 32u);
			send(ep, data, length);
			say("echo", 1, length);
			change(ep, RX(3), RX(VALID));
		}
	}
}

static __attribute__((noreturn)) void main(void)
{
	RCC_CR |= 1u << 16;                             /* the crystal, then the PLL by 9 on it */
	while (!(RCC_CR & 1u << 17))
		;
	FLASH_ACR = 0x12u;
	RCC_CFGR = 1u << 16 | 7u << 18 | 4u << 8;
	RCC_CR |= 1u << 24;
	while (!(RCC_CR & 1u << 25))
		;
	RCC_CFGR |= 2u;
	while ((RCC_CFGR >> 2 & 3u) != 2u)
		;
	RCC_APB2ENR |= 1u | 1u << 2 | 1u << 14;
	GPIOA_BRR = 1u << 12;
	GPIOA_CRH = 0x888344b4u;                        /* PA9 the USART's, PA12 an output, low */
	USART_CR1 = 1u << 13 | 1u << 3;
	RCC_APB1ENR |= 1u << 23;
	CNTR = 1u;                                      /* powered up, still in reset */
	for (volatile uint32_t i = 0u; i < 100u; i++)
		;
	CNTR = 0u;
	ISTR = 0u;
	BTABLE = 0u;
	CNTR = I_CTR | I_RESET | I_SUSP | I_WKUP;
	NVIC_ISER0 = 1u << 20;
	GPIOA_CRH = 0x888444b4u;                        /* PA12 floating: the pull-up is the board's */
	say("ready", 0, 0u);
	for (;;)
		__asm__ volatile("wfi");
}

void reset(void);

void reset(void)
{
	configured = address = 0u;
	main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16 + 43])(void) = {
	[0] = (void (*)(void))0x20002000u, [1] = reset, [16 + 20] = usb_lp,
};
