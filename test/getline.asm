; getline.asm -- a DOS program for line_test.sh: reads COM2's UART, at
; 0x2F8, as a DOS terminal program does, passes over bytes until a #,
; and writes what follows to standard output up to a newline, as the
; probe's getline step does on Linux. Gives up after about 20 seconds
; of the BIOS tick (18.2 a second). DOSBox's COPY reads no device, and
; its COM device's read returned nothing here, its write working.
; nasm -f bin -o GETLINE.COM getline.asm
	org 100h
	mov dx, 2fch           ; MCR: DTR, RTS and OUT2
	mov al, 0bh
	out dx, al
	xor ax, ax
	int 1ah                ; the tick count, CX:DX
	mov [start], dx
next:
	xor ax, ax
	int 1ah
	sub dx, [start]
	cmp dx, 364            ; 20 seconds
	ja done
	mov dx, 2fdh           ; LSR: bit 0, a byte waits
	in al, dx
	test al, 1
	jz next
	mov dx, 2f8h
	in al, dx
	cmp byte [started], 0
	jne print
	cmp al, '#'
	jne next
	mov byte [started], 1
print:
	push ax
	mov dl, al
	mov ah, 02h            ; to standard output, redirected by hull's batch
	int 21h
	pop ax
	cmp al, 0ah
	jne next
done:
	mov ax, 4c00h
	int 21h
start:   dw 0
started: db 0
