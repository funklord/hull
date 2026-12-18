; pc_sound.asm -- a boot sector that sounds two of a PC's legacy sources in
; turn, for the audio log (test/pc_test.sh): 0.3 s of 1000 Hz on the PC
; speaker, by the PIT's channel 2 and port 0x61; 0.2 s of nothing; then 0.5 s
; of a note on the AdLib's first channel, its modulator at its quietest so
; that the carrier alone sounds, a sine of 309 Hz (F-number 408, block 4);
; then it halts. Waits are the BIOS's, int 15h AH=86h, in microseconds.

bits 16
org 0x7c00

%macro wait_us 1
	mov ah, 0x86
	mov cx, (%1) >> 16
	mov dx, (%1) & 0xffff
	int 0x15
%endmacro

start:
	cli
	xor ax, ax
	mov ds, ax
	cld
	sti
	wait_us 300000
	; The speaker: channel 2 square wave at 1193182 / 1193 Hz, gated on.
	mov al, 0xb6
	out 0x43, al
	mov ax, 1193
	out 0x42, al
	mov al, ah
	out 0x42, al
	in al, 0x61
	or al, 3
	out 0x61, al
	wait_us 300000
	in al, 0x61
	and al, 0xfc
	out 0x61, al
	wait_us 200000
	; The AdLib: its registers, each written with the waits an OPL2 asks.
	mov si, note_on
	mov bl, (note_off - note_on) / 2
	call opl
	wait_us 500000
	mov si, note_off
	mov bl, 1
	call opl
.halt:
	hlt
	jmp .halt

; BL register and value pairs from SI to the OPL at 0x388.
opl:
	lodsw
	mov dx, 0x388
	out dx, al
	mov cx, 6
.address:
	in al, dx
	loop .address
	inc dx
	mov al, ah
	out dx, al
	dec dx
	mov cx, 35
.data:
	in al, dx
	loop .data
	dec bl
	jnz opl
	ret

note_on:
	db 0x20, 0x01, 0x40, 0x3f, 0x60, 0xf0, 0x80, 0x77    ; modulator, silenced
	db 0x23, 0x01, 0x43, 0x00, 0x63, 0xf0, 0x83, 0x77    ; carrier, loudest
	db 0xa0, 0x98, 0xb0, 0x31                            ; F-number 408, block 4, key on
note_off:
	db 0xb0, 0x11                                        ; key off

	times 510 - ($ - $$) db 0
	dw 0xaa55
