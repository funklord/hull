; pc_boot.asm -- the system test/pc_test.sh boots: one sector, assembled
; with nasm, that says on COM1 which drive it came from and powers off.
;
; From a hard disk or floppy it prints the next sector of its drive, then
; overwrites that sector with "written", so a second boot shows whether
; the first one's write was kept; and where the third sector begins with
; 'h', runs about 8 s more before it powers off. From a CD, in El Torito's no-emulation
; mode, it installs: this sector and a fresh next one go to the first
; hard disk, which then boots.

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
	mov [drive], dl
	cmp dl, 0xe0
	jae install

	mov si, booted
	call print
	mov ax, 0x0201		; read the next sector
	mov bx, 0x8000
	mov cx, 2
	xor dh, dh
	mov dl, [drive]
	int 0x13
	jc failed
	mov si, 0x8000
	call print
	mov si, written		; and leave a word in it
	mov di, 0x8000
	mov cx, written_end - written
	rep movsb
	mov ax, 0x0301
	mov bx, 0x8000
	mov cx, 2
	xor dh, dh
	mov dl, [drive]
	int 0x13
	jc failed
	; Held: where the third sector begins with 'h', about 8 s more
	; running after the write, by the BIOS's tick count, then off -- so
	; a server taking writes in at a pause has one while the machine runs.
	mov ax, 0x0201
	mov bx, 0x8200
	mov cx, 3
	xor dh, dh
	mov dl, [drive]
	int 0x13
	jc off
	cmp byte [0x8200], 'h'
	jne off
	xor ah, ah
	int 0x1a
	mov bx, dx
.wait:
	sti
	hlt
	xor ah, ah
	int 0x1a
	mov ax, dx
	sub ax, bx
	cmp ax, 146
	jb .wait
	mov si, held
	call print
	jmp off

install:
	mov si, installing
	call print
	mov ax, 0x0301		; this sector to the disk's first
	mov bx, 0x7c00
	mov cx, 1
	xor dh, dh
	mov dl, 0x80
	int 0x13
	jc failed
	mov si, fresh		; a fresh word in its second
	mov di, 0x8000
	mov cx, fresh_end - fresh
	rep movsb
	mov ax, 0x0301
	mov bx, 0x8000
	mov cx, 2
	xor dh, dh
	mov dl, 0x80
	int 0x13
	jc failed
	jmp off

failed:
	mov si, failure
	call print

off:
	mov dx, 0x604		; the power off of pc's and q35's ACPI, as
	mov ax, 0x2000		; SeaBIOS places it
	out dx, ax
	mov dx, 0x4004		; and VirtualBox's: its PM1a control block,
	mov ax, 0x3400		; S5 with SLP_EN, nothing on qemu's
	out dx, ax
	hlt
	jmp off

; Each byte once the UART can take it, its line status saying the holding
; register is empty: VirtualBox's 16550A, as a real one, drops what its
; FIFO cannot hold, where qemu's waited for its reader.
print:
	lodsb
	test al, al
	jz .done
	mov ah, al
	mov dx, 0x3fd
.wait:
	in al, dx
	test al, 0x20
	jz .wait
	mov al, ah
	mov dx, 0x3f8
	out dx, al
	jmp print
.done:
	ret

drive:		db 0
booted:		db 'booted from a drive', 13, 10, 0
installing:	db 'installing from a disc', 13, 10, 0
failure:	db 'a read or write failed', 13, 10, 0
held:		db 'held', 13, 10, 0
written:	db 'word: written', 13, 10, 0
written_end:
fresh:		db 'word: fresh', 13, 10, 0
fresh_end:

times 510 - ($ - $$) db 0
dw 0xaa55

; The second sector, as a disk or floppy first has it.
db 'word: fresh', 13, 10, 0
times 1024 - ($ - $$) db 0
