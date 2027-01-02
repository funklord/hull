/*
 * parts_avr.c -- an Arduino Uno's EEPROM, timer 0, pins, watchdog and
 * self-programming under a pc machine of hull's (test/board_test.sh), a line
 * on USART0 of each:
 *   boot N CAUSE     the starts counted in the EEPROM, and MCUSR
 *   eeprom A B C     0x5a written and read; 0x0f written with no EEMPE before
 *                    it, which does nothing; 0xf0 written alone, no erase
 *   timer N          timer 0's interrupts, 1 ms each, in 100 ms of timer 1's
 *   pins A B         port B put out and read, and toggled by PINB
 *   spm A B C        a word of a page erased, written, and by an SPM from
 *                    outside the boot section, which does nothing
 * then the watchdog resets it, until the third start: `done`.
 */
#include <avr/boot.h>
#include <avr/interrupt.h>
#include <avr/io.h>
#include <avr/pgmspace.h>
#include <avr/wdt.h>

static volatile uint8_t milliseconds;

ISR(TIMER0_COMPA_vect)
{
	milliseconds++;
}

static void put(char c)
{
	while (!(UCSR0A & (1 << UDRE0)))
		;
	UDR0 = (uint8_t)c;
}

static void say(const char *text)
{
	while (*text != '\0')
		put(*text++);
}

static void number(uint16_t value)
{
	put(' ');
	for (int8_t at = 12; at >= 0; at -= 4) {
		uint8_t digit = value >> at & 15u;

		put((char)(digit + (digit < 10u ? '0' : 'a' - 10)));
	}
}

static uint8_t eeprom_get(uint16_t at)
{
	while (EECR & (1 << EEPE))
		;
	EEAR = at;
	EECR |= 1 << EERE;
	return EEDR;
}

/* `how` EEPM's: 0 erases and writes, 2 writes alone. */
static void eeprom_put(uint16_t at, uint8_t value, uint8_t how, uint8_t master)
{
	while (EECR & (1 << EEPE))
		;
	EEAR = at;
	EEDR = value;
	EECR = (uint8_t)(how << EEPM0);
	if (master)
		EECR |= 1 << EEMPE;
	EECR |= 1 << EEPE;
}

#define PAGE 0x4000u

/* A page of `word`s, from the boot section, or its erase alone. */
__attribute__((section(".bootloader"), noinline, used)) static void page_put(uint16_t at, uint16_t word, uint8_t write)
{
	boot_page_erase(at);
	boot_spm_busy_wait();
	if (write) {
		for (uint8_t i = 0u; i < SPM_PAGESIZE; i += 2u)
			boot_page_fill(at + i, word);
		boot_page_write(at);
		boot_spm_busy_wait();
	}
	boot_rww_enable();
}

int main(void)
{
	uint8_t cause = MCUSR;
	uint8_t starts;

	MCUSR = 0u;
	wdt_disable();
	UBRR0  = 103u;
	UCSR0B = (1 << RXEN0) | (1 << TXEN0);
	starts = (uint8_t)(eeprom_get(0u) + 1u);   /* erased, 0xff: 0 */
	eeprom_put(0u, starts, 0u, 1u);
	say("boot");
	number(starts);
	number(cause);
	say("\r\n");
	if (starts == 2u) {
		say("done\r\n");
		for (;;)
			;
	}
	if (starts == 0u) {
		eeprom_put(5u, 0x5au, 0u, 1u);
		say("eeprom");
		number(eeprom_get(5u));
		eeprom_put(5u, 0x0fu, 0u, 0u);
		number(eeprom_get(5u));
		eeprom_put(5u, 0xf0u, 2u, 1u);
		number(eeprom_get(5u));
		say("\r\n");

		TCCR0A = 1 << WGM01;               /* to OCR0A, by 64: 1 ms */
		OCR0A = 249u;
		TIMSK0 = 1 << OCIE0A;
		TCCR1B = 1 << CS12;                /* by 256: 100 ms are 6250, */
		TCNT1 = 0u;
		TCCR0B = 1 << CS01 | 1 << CS00;
		sei();
		while (TCNT1 < 6300u)              /* and the hundredth is no tie at 6300 */
			;
		cli();
		say("timer");
		number(milliseconds);
		say("\r\n");

		DDRB = 0x20u;
		PORTB = 0x20u;
		say("pins");
		number(PINB);
		PINB = 0x20u;
		number(PINB);
		say("\r\n");

		page_put(PAGE, 0u, 0u);
		say("spm");
		number(pgm_read_word(PAGE));
		page_put(PAGE, 0xbeefu, 1u);
		number(pgm_read_word(PAGE + 6u));
		boot_page_erase(PAGE);
		boot_spm_busy_wait();
		number(pgm_read_word(PAGE + 6u));
		say("\r\n");
	}
	wdt_enable(WDTO_30MS);
	for (;;)
		;
}
