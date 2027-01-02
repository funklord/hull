/* io_avr.c -- an Arduino Uno's I2C both ways, its converter, its pins'
 * interrupts, a captured pulse and a counted one, for test/board_test.sh. It
 * says what it finds on USART0, sleeping between, which only the interrupts
 * end: an at24c256 at 0x50 written and read back, then lines "a0 LEVEL",
 * "pb1 N", "int1 N", "period US high US", "counted N" when asked by an INT1,
 * and a device at 0x42 whose sixteen registers a master outside reads and
 * writes. */
#define F_CPU 16000000UL
#include <avr/interrupt.h>
#include <avr/io.h>
#include <avr/sleep.h>
#include <stdint.h>
#include <stdio.h>
#include <util/delay.h>
#include <util/twi.h>

static volatile uint8_t  changed, edges, captured;
static volatile uint16_t rise, period, high;
static volatile uint8_t  regs[16], at, first, asked;

static int put(char c, FILE *to)
{
	(void)to;
	while ((UCSR0A & (1 << UDRE0)) == 0)
		;
	UDR0 = (uint8_t)c;
	return 0;
}

static FILE out = FDEV_SETUP_STREAM(put, NULL, _FDEV_SETUP_WRITE);

ISR(PCINT0_vect)
{
	if ((PINB & (1 << PB1)) == 0)
		changed++;
}

ISR(INT1_vect)
{
	edges++;
}

/* Rise to rise, and rise to fall, at 2 MHz. */
ISR(TIMER1_CAPT_vect)
{
	const uint16_t now = ICR1;

	if (TCCR1B & (1 << ICES1)) {
		period = now - rise;
		rise = now;
		captured++;
	} else {
		high = now - rise;
	}
	TCCR1B ^= 1 << ICES1;
	TIFR1 = 1 << ICF1;
}

ISR(TWI_vect)
{
	switch (TW_STATUS) {
	case TW_SR_SLA_ACK:
		first = 1;
		break;
	case TW_SR_DATA_ACK:
		if (first)
			at = TWDR & 15;
		else
			regs[at++ & 15] = TWDR;
		first = 0;
		break;
	case TW_ST_SLA_ACK:
		asked++;
		TWDR = regs[at++ & 15];
		break;
	case TW_ST_DATA_ACK:
		TWDR = regs[at++ & 15];
		break;
	default:
		break;
	}
	TWCR = (1 << TWINT) | (1 << TWEA) | (1 << TWEN) | (1 << TWIE);
}

static uint8_t twi(uint8_t what)
{
	TWCR = (1 << TWINT) | (1 << TWEN) | what;
	while ((TWCR & (1 << TWINT)) == 0)
		;
	return TW_STATUS;
}

static uint8_t twi_byte(uint8_t byte)
{
	TWDR = byte;
	return twi(0);
}

static void stop(void)
{
	TWCR = (1 << TWINT) | (1 << TWEN) | (1 << TWSTO);
	while (TWCR & (1 << TWSTO))
		;
}

/* Two bytes to the memory at 0x50, its write waited for by asking until it
 * answers, and read back; then an address nobody has. */
static void memory(void)
{
	uint8_t  one, two, nobody;
	uint16_t tries = 0;

	TWBR = 12;      /* 400 kHz */
	twi(1 << TWSTA);
	one = twi_byte(0x50 << 1);
	twi_byte(0x12);
	twi_byte(0x34);
	twi_byte(0xca);
	twi_byte(0xfe);
	stop();
	do {
		twi(1 << TWSTA);
		two = twi_byte(0x50 << 1);
	} while (two != TW_MT_SLA_ACK && ++tries < 1000);
	twi_byte(0x12);
	twi_byte(0x34);
	twi(1 << TWSTA);
	twi_byte(0x50 << 1 | 1);
	twi(1 << TWEA);
	two = TWDR;
	twi(0);
	printf("memory %02x %02x%02x\n", one, two, TWDR);
	stop();
	twi(1 << TWSTA);
	nobody = twi_byte(0x23 << 1);
	stop();
	printf("nobody %02x\n", nobody);
}

static uint16_t convert(uint8_t mux)
{
	ADMUX = (1 << REFS0) | mux;
	_delay_us(100);
	ADCSRA = (1 << ADEN) | (1 << ADSC) | 7;
	while (ADCSRA & (1 << ADSC))
		;
	return ADC;
}

int main(void)
{
	uint8_t  saw_changed = 0, saw_edges = 0, saw_captured = 0, saw_asked = 0;
	uint16_t saw_level = 9999;

	UBRR0 = 8;
	UCSR0B = 1 << TXEN0;
	stdout = &out;
	memory();
	printf("bandgap %u\n", convert(14));
	for (uint8_t i = 0; i < 16; i++)
		regs[i] = 0xa0 + i;
	TWAR = 0x42 << 1;
	TWCR = (1 << TWEA) | (1 << TWEN) | (1 << TWIE);
	PORTB = 1 << PB1;
	PCMSK0 = 1 << PCINT1;
	PCICR = 1 << PCIE0;
	PORTD = 1 << PD3;
	EICRA = 1 << ISC11;
	EIMSK = 1 << INT1;
	TCCR1B = (1 << ICES1) | (1 << CS11);
	TIMSK1 = 1 << ICIE1;
	TCCR0B = 7;                     /* T0, PD4, its rises */
	set_sleep_mode(SLEEP_MODE_IDLE);
	sei();
	printf("ready\n");
	for (;;) {
		sleep_mode();
		if (changed != saw_changed)
			printf("pb1 %u\n", saw_changed = changed);
		if (asked != saw_asked)
			printf("asked %u\n", saw_asked = asked);
		if ((uint8_t)(captured - saw_captured) >= 20) {
			cli();
			printf("period %u high %u\n", period / 2, high / 2);
			sei();
			saw_captured = captured;
		}
		if (edges != saw_edges) {
			const uint16_t level = convert(0);

			printf("int1 %u counted %u", saw_edges = edges, TCNT0);
			if (level != saw_level)
				printf(" a0 %u", saw_level = level);
			printf("\n");
		}
	}
}
