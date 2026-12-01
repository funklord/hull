; mouse_boot.asm -- the system test/gui_screen.sh boots to see hull-gui's
; Screen send a PC's mouse: one sector, assembled with nasm, that enables
; the PS/2 mouse by the BIOS's pointing-device services (int 15h, C2xx),
; says it is ready on COM1, and prints each packet the mouse sends as
; "m=SSXXYY" in hex -- the status byte (bit 0 the left button, bits 4
; and 5 the signs of X and Y), then the two deltas. It never powers off.

bits 16
org 0x7c00

start:
	cli
	xor ax, ax
	mov ds, ax
	mov es, ax
	mov ss, ax
	mov sp, 0x7c00
	sti
	mov ax, 0xc205		; initialise, packets of 3 bytes
	mov bh, 3
	int 0x15
	jc failed
	mov ax, 0xc207		; the handler, es:bx
	mov bx, handler
	int 0x15
	jc failed
	mov ax, 0xc200		; enable
	mov bh, 1
	int 0x15
	jc failed
	mov si, ready
	call print
.idle:
	sti
	hlt
	jmp .idle

failed:
	mov si, failure
	call print
	jmp start.idle

; Called far by the BIOS for each packet, with status, X, Y and a zero
; pushed in that order before the return address.
handler:
	push bp
	mov bp, sp
	push ax
	push si
	push ds
	xor ax, ax
	mov ds, ax
	mov si, prefix
	call print
	mov al, [bp + 12]	; status
	call hex
	mov al, [bp + 10]	; X
	call hex
	mov al, [bp + 8]	; Y
	call hex
	mov si, newline
	call print
	pop ds
	pop si
	pop ax
	pop bp
	retf

; al as two hex digits on COM1.
hex:
	push ax
	shr al, 4
	call digit
	pop ax
	and al, 0x0f
digit:
	add al, '0'
	cmp al, '9'
	jbe .out
	add al, 'a' - '9' - 1
.out:
	jmp put

; Each byte once the UART can take it, as pc_boot.asm's.
print:
	lodsb
	test al, al
	jz .done
	call put
	jmp print
.done:
	ret

put:
	push dx
	push ax
	mov dx, 0x3fd
.wait:
	in al, dx
	test al, 0x20
	jz .wait
	pop ax
	mov dx, 0x3f8
	out dx, al
	pop dx
	ret

ready:		db 'mouse-ready', 13, 10, 0
failure:	db 'mouse-failed', 13, 10, 0
prefix:		db 'm=', 0
newline:	db 13, 10, 0

times 510 - ($ - $$) db 0
dw 0xaa55
