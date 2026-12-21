; blank_avr.S -- an ATmega328P that runs off into erased flash (test/board_test.sh).
; At each start it says SREG's I flag and GPIOR0, a line. Where GPIOR0 is 0, as a
; reset leaves it, it is written, interrupts are let on, and the program jumps to
; 0x7000, where nothing was ever written: erased words are run through and the
; program counter comes round to 0, with both still as they were. So a power-on
; and a reset each say `0000` and `805a`.
	.org 0
	rjmp start
	.org 0x68
start:	in r20, 0x3f
	in r21, 0x1e
	ldi r16, 8
	sts 0xC1, r16
	ldi r16, 0
	sts 0xC5, r16
	ldi r16, 8
	sts 0xC4, r16
	andi r20, 0x80
	mov r22, r20
	rcall hex
	mov r22, r21
	rcall hex
	ldi r22, 10
	rcall put
	cpi r21, 0x5a
	breq done
	ldi r16, 0x5a
	out 0x1e, r16
	lds r17, 0x4a
	sts 0x4a, r16
	sei
	jmp 0x7000
done:	cli
	sleep
	rjmp done
hex:	mov r23, r22
	swap r22
	rcall nib
	mov r22, r23
nib:	andi r22, 15
	subi r22, -48
	cpi r22, 58
	brlo put
	subi r22, -39
put:	lds r16, 0xC0
	sbrs r16, 5
	rjmp put
	sts 0xC6, r22
	ret
