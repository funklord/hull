; pc_bare.asm -- a program for a bare PC, by multiboot, under hull
; (test/pc_test.sh): "bare " and the command line it was given, on COM1, then
; it stands still. nasm -f elf32, linked at 1 MB.
bits 32
section .text
global start
align 4
	dd 0x1badb002, 0, -0x1badb002
start:
	mov esp, stack
	mov esi, hello
	call say
	mov esi, [ebx + 16]	; the boot information's command line
	call say
	mov esi, ends
	call say
.stand:
	hlt
	jmp .stand
say:
	lodsb
	test al, al
	jz .said
	mov ah, al
.full:
	mov dx, 0x3fd
	in al, dx
	test al, 0x20
	jz .full
	mov dx, 0x3f8
	mov al, ah
	out dx, al
	jmp say
.said:
	ret
hello:	db "bare ", 0
ends:	db 13, 10, 0
section .bss
	resb 1024
stack:
