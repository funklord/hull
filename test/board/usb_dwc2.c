/*
 * usb_dwc2.c -- a USB device on a DWC2 core, under a pc machine of hull's with
 * (usb host) (test/board_test.sh): an STM32L475's OTG_FS (B-L475E-IOT01A),
 * or built with S3 an ESP32-S3's USB OTG. The core set up as RM0351 47.16
 * has it, VBUS sensed, then a device of one configuration whose bulk
 * endpoint 1 says back each packet it is sent in capitals. On the L4 all on
 * the OTG_FS's interrupt, IRQ 67; on the S3 polled, its PHY taken from the
 * USB Serial/JTAG as ESP-IDF's usb_phy.c does, BVALID from GPIO 4 as a
 * board's VBUS divider would give it, and interrupt source 38 mapped to CPU
 * interrupt 13, which is looked at, not taken: "irq 01" once it is pending
 * with the core's. On USART1 (UART0 on the S3), a line each:
 *   ready            the pull-up on
 *   reset            a bus reset
 *   address N        SET_ADDRESS taken, in hex
 *   configured N     SET_CONFIGURATION taken
 *   echo N           bytes of a packet said back
 *   suspend          the bus idle 3 ms, the PHY clock stopped (STPPCLK)
 *   resume           resumed, the PHY clock running again
 *   uid N            on the L4, the first byte of its unique ID
 *   session N        VBUS lost (0) or found (1)
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(address))
#ifdef S3
#define UART_FIFO    REG(0x60000000u)
#define UART_STATUS  REG(0x6000001cu)
#define CLK_EN0      REG(0x600c0018u)
#define RST_EN0      REG(0x600c0020u)
#define RTC_USB_CONF REG(0x60008120u)
#define WRAP         REG(0x60039000u)
#define IN_SEL(n)    REG(0x60004154u + 4u * (n))
#define INT_MAP_USB  REG(0x600c2098u)
#define OTG          0x60080000u
#else
#define OTG       0x50000000u
#endif
#define USART_CR1 REG(0x40013800u)
#define USART_ISR REG(0x4001381cu)
#define USART_TDR REG(0x40013828u)
#define AHB2ENR   REG(0x4002104cu)
#define NVIC_ISER2 REG(0xe000e108u)
#define SYST_CSR  REG(0xe000e010u)
#define SYST_RVR  REG(0xe000e014u)
#define SYST_CVR  REG(0xe000e018u)

#define GOTGINT   REG(OTG + 0x004u)
#define GAHBCFG   REG(OTG + 0x008u)
#define GUSBCFG   REG(OTG + 0x00cu)
#define GRSTCTL   REG(OTG + 0x010u)
#define GINTSTS   REG(OTG + 0x014u)
#define GINTMSK   REG(OTG + 0x018u)
#define GRXSTSP   REG(OTG + 0x020u)
#define GRXFSIZ   REG(OTG + 0x024u)
#define DIEPTXF0  REG(OTG + 0x028u)
#define GCCFG     REG(OTG + 0x038u)
#define DIEPTXF1  REG(OTG + 0x104u)
#define DCFG      REG(OTG + 0x800u)
#define DCTL      REG(OTG + 0x804u)
#define PCGCCTL   REG(OTG + 0xe00u)
#define DIEPMSK   REG(OTG + 0x810u)
#define DOEPMSK   REG(OTG + 0x814u)
#define DAINT     REG(OTG + 0x818u)
#define DAINTMSK  REG(OTG + 0x81cu)
#define DIEPCTL(n)  REG(OTG + 0x900u + 0x20u * (n))
#define DIEPINT(n)  REG(OTG + 0x908u + 0x20u * (n))
#define DIEPTSIZ(n) REG(OTG + 0x910u + 0x20u * (n))
#define DOEPCTL(n)  REG(OTG + 0xb00u + 0x20u * (n))
#define DOEPINT(n)  REG(OTG + 0xb08u + 0x20u * (n))
#define DOEPTSIZ(n) REG(OTG + 0xb10u + 0x20u * (n))
#define FIFO(n)     REG(OTG + 0x1000u * ((n) + 1u))

#define EPENA  (1u << 31)
#define SD0PID (1u << 28)
#define SNAK   (1u << 27)
#define CNAK   (1u << 26)
#define STALL  (1u << 21)
#define USBAEP (1u << 15)
#define BULK   (2u << 18)

static const uint8_t device[18] = {
	18, 1, 0x00, 0x02, 0xff, 0x00, 0x00, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 1,
};
static const uint8_t configuration[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 50,
	9, 4, 0, 0, 2, 0xff, 0, 0, 0,
	7, 5, 0x01, 2, 64, 0, 0,
	7, 5, 0x81, 2, 64, 0, 0,
};

static uint8_t setup[8];
static uint8_t data[64];
static uint32_t data_length;
static uint32_t configured;

static void put(char c)
{
#ifdef S3
	while (((UART_STATUS >> 16) & 0xffu) >= 100u)
		;
	UART_FIFO = (uint8_t)c;
#else
	while (!(USART_ISR & (1u << 7)))
		;
	USART_TDR = (uint8_t)c;
#endif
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

/* A packet on IN endpoint `ep`: its size, enabled, then its words in the FIFO. */
static void send(uint32_t ep, const uint8_t *bytes, uint32_t length)
{
	DIEPTSIZ(ep) = 1u << 19 | length;
	DIEPCTL(ep) |= EPENA | CNAK;
	for (uint32_t at = 0; at < length; at += 4u) {
		uint32_t word = 0;

		for (uint32_t i = 0; i < 4u && at + i < length; i++)
			word |= (uint32_t)bytes[at + i] << (8u * i);
		FIFO(ep) = word;
	}
}

/* Endpoint 0's OUT ready for SETUPs, and a status stage's empty packet. */
static void ep0_out(void)
{
	DOEPTSIZ(0) = 3u << 29 | 1u << 19 | 64u;
	DOEPCTL(0) |= EPENA | CNAK;
}

static void ep1_out(void)
{
	DOEPTSIZ(1) = 1u << 19 | 64u;
	DOEPCTL(1) |= EPENA | CNAK;
}

static void stall0(void)
{
	DIEPCTL(0) |= STALL;
	DOEPCTL(0) |= STALL;
}

static void request(void)
{
	const uint32_t type = setup[0], code = setup[1];
	const uint32_t value = setup[2] | (uint32_t)setup[3] << 8;
	const uint32_t length = setup[6] | (uint32_t)setup[7] << 8;

	if (type == 0x80u && code == 6u) {              /* GET_DESCRIPTOR */
		const uint8_t *which = value >> 8 == 1u ? device : value >> 8 == 2u ? configuration : 0;
		uint32_t size = value >> 8 == 1u ? sizeof device : sizeof configuration;

		if (!which) {
			stall0();
			return;
		}
		send(0, which, length < size ? length : size);
		ep0_out();
	} else if (type == 0x00u && code == 5u) {      /* SET_ADDRESS: kept until the status stage */
		DCFG = (DCFG & ~(0x7fu << 4)) | (value & 0x7fu) << 4;
		send(0, 0, 0);
		say("address", 1, value);
	} else if (type == 0x80u && code == 8u) {      /* GET_CONFIGURATION */
		uint8_t one = (uint8_t)configured;

		send(0, &one, 1);
		ep0_out();
	} else if (type == 0x00u && code == 9u) {      /* SET_CONFIGURATION */
		configured = value & 0xffu;
		DIEPCTL(1) = USBAEP | BULK | 1u << 22 | SD0PID | SNAK | 64u;
		DOEPCTL(1) = USBAEP | BULK | SD0PID | SNAK | 64u;
		DAINTMSK = 1u << 0 | 1u << 1 | 1u << 16 | 1u << 17;
		ep1_out();
		send(0, 0, 0);
		say("configured", 1, configured);
	} else {
		stall0();
	}
}

/* The receive FIFO's next entry, popped and its words read. */
static void receive(void)
{
	const uint32_t status = GRXSTSP;
	const uint32_t kind = status >> 17 & 15u, count = status >> 4 & 0x7ffu, ep = status & 15u;
	uint8_t *into = kind == 6u ? setup : data;

	for (uint32_t at = 0; at < count; at += 4u) {
		uint32_t word = FIFO(0);

		for (uint32_t i = 0; i < 4u && at + i < count; i++)
			if (at + i < 64u)
				into[at + i] = (uint8_t)(word >> (8u * i));
	}
	if (kind == 2u && ep == 1u)
		data_length = count;
}

void otg_fs(void)
{
	const uint32_t pending = GINTSTS & GINTMSK;

	if (pending & (1u << 12)) {                     /* USBRST */
		GINTSTS = 1u << 12;
		PCGCCTL &= ~1u;
		DCFG &= ~(0x7fu << 4);
		configured = 0;
		DOEPMSK = 1u << 0 | 1u << 3;            /* XFRC, STUP */
		DIEPMSK = 1u << 0;
		DAINTMSK = 1u << 0 | 1u << 16;
		GRXFSIZ = 128u;
		DIEPTXF0 = 16u << 16 | 128u;
		DIEPTXF1 = 16u << 16 | 144u;
		DOEPCTL(1) = SNAK;
		ep0_out();
		say("reset", 0, 0);
	}
	if (pending & (1u << 13)) {                     /* ENUMDNE: 64 bytes on endpoint 0 */
		GINTSTS = 1u << 13;
		DIEPCTL(0) = 0;
	}
	if (pending & (1u << 11)) {                     /* USBSUSP: the PHY clock stopped */
		GINTSTS = 1u << 11 | 1u << 10;
		PCGCCTL |= 1u;
		say("suspend", 0, 0);
	}
	if (pending & (1u << 31)) {                     /* WKUPINT: running again */
		GINTSTS = 1u << 31;
		PCGCCTL &= ~1u;
		say("resume", 0, 0);
	}
	if (pending & (1u << 30)) {                     /* SRQINT: a session */
		GINTSTS = 1u << 30;
		say("session", 1, 1);
	}
	if (pending & (1u << 2)) {                      /* OTGINT: SEDET, the session ended */
		GOTGINT = GOTGINT;
		say("session", 1, 0);
	}
	while (GINTSTS & (1u << 4))                     /* RXFLVL */
		receive();
	if (pending & (1u << 19)) {                     /* OEPINT */
		const uint32_t which = DAINT >> 16;

		if (which & 1u) {
			const uint32_t flags = DOEPINT(0);

			DOEPINT(0) = flags;
			if (flags & (1u << 3)) {        /* STUP */
				ep0_out();
				request();
			} else if (flags & 1u) {
				ep0_out();
			}
		}
		if (which & 2u) {
			const uint32_t flags = DOEPINT(1);

			DOEPINT(1) = flags;
			if (flags & 1u) {               /* a packet: said back in capitals */
				for (uint32_t i = 0; i < data_length; i++)
					if (data[i] >= 'a' && data[i] <= 'z')
						data[i] = (uint8_t)(data[i] - 32u);
				send(1, data, data_length);
				say("echo", 1, data_length);
				ep1_out();
			}
		}
	}
	if (pending & (1u << 18)) {                     /* IEPINT */
		const uint32_t which = DAINT & 0xffffu;

		for (uint32_t ep = 0; ep < 2u; ep++)
			if (which & (1u << ep))
				DIEPINT(ep) = DIEPINT(ep);
	}
}

#ifdef S3
static uint32_t cycles(void)
{
	uint32_t count;

	__asm__ volatile("rsr %0, ccount" : "=r"(count));
	return count;
}

static uint32_t pending_interrupts(void)
{
	uint32_t pending;

	__asm__ volatile("rsr %0, interrupt" : "=r"(pending));
	return pending;
}
#endif

int main(void)
{
	configured = 0;
	data_length = 0;
#ifdef S3
	CLK_EN0 |= 1u << 23;                             /* the core's clock, then its reset */
	RST_EN0 |= 1u << 23;
	RST_EN0 &= ~(1u << 23);
	WRAP = (WRAP & ~(1u << 2 | 0xfu << 13)) | 1u << 12; /* the internal PHY, every pull held off */
	RTC_USB_CONF |= 1u << 19 | 1u << 20;             /* the PHY from the USB Serial/JTAG */
	WRAP |= 1u << 18;                                /* its pads */
	IN_SEL(58) = 0x38u | 1u << 7;                    /* IDDIG 1, AVALID 0, BVALID and VBUSVALID GPIO 4 */
	IN_SEL(59) = 0x3cu | 1u << 7;
	IN_SEL(60) = 4u | 1u << 7;
	IN_SEL(61) = 4u | 1u << 7;
	INT_MAP_USB = 13u;
#else
	USART_CR1 = 1u << 3 | 1u;
	AHB2ENR |= 1u << 12;                             /* OTGFSEN */
#endif
	while (!(GRSTCTL & (1u << 31)))                  /* AHBIDL, then the core reset */
		;
	GRSTCTL = 1u;
	while (GRSTCTL & 1u)
		;
#ifdef S3
	GUSBCFG = 1u << 30 | 6u << 10 | 1u << 6;         /* FDMOD, TRDT, PHYSEL */
	{
		const uint32_t start = cycles();             /* 25 ms at 80 MHz */

		while (cycles() - start < 2000000u)
			;
	}
#else
	GCCFG = 1u << 16 | 1u << 21;                     /* PWRDWN off: the transceiver; VBDEN */
	GUSBCFG = 1u << 30 | 6u << 10 | 1u << 6;         /* FDMOD, TRDT, PHYSEL */
	SYST_RVR = 0xffffffu;                            /* 25 ms of the 4 MHz MSI, by SysTick */
	SYST_CVR = 0;
	SYST_CSR = 1u << 2 | 1u;
	{
		const uint32_t start = SYST_CVR;

		while (((start - SYST_CVR) & 0xffffffu) < 100000u)
			;
	}
#endif
	DCFG = (DCFG & ~3u) | 3u;                        /* full speed */
	GINTMSK = 1u << 2 | 1u << 4 | 1u << 11 | 1u << 12 | 1u << 13 | 1u << 18 | 1u << 19 | 1u << 30 | 1u << 31;
	GAHBCFG = 1u;
#ifdef S3
	DCTL &= ~2u;
	WRAP |= 1u << 13;                                /* D+'s pull-up on */
	say("ready", 0, 0);
	{
		int said_irq = 0;

		for (;;) {
			if (!said_irq && (GINTSTS & GINTMSK) && (pending_interrupts() & 1u << 13)) {
				say("irq", 1, 1);
				said_irq = 1;
			}
			if (GINTSTS & GINTMSK)
				otg_fs();
		}
	}
#else
	say("uid", 1, REG(0x1fff7590u) & 0xffu);
	NVIC_ISER2 = 1u << (67 - 64);
	DCTL &= ~2u;                                     /* the pull-up on */
	say("ready", 0, 0);
	for (;;)
		;
#endif
}

#ifdef S3
void start(void);

void start(void)
{
	(void)main();
}
#else
void reset(void)
{
	(void)main();
}

__attribute__((section(".vectors"), used)) static void (*const vectors[16 + 68])(void) = {
	[0] = (void (*)(void))0x20001000u, [1] = reset, [16 + 67] = otg_fs,
};
#endif
