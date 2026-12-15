; ipx.asm -- DOS programs for line_test.sh's IPX cases, by INT 7Ah, the
; IPX entry DOSBox gives. nasm -f bin -DSEND -o IPXSEND.COM ipx.asm sends
; "#ipx-hello" to every node of the network on socket 4545h, once a
; second for 20 seconds; without -DSEND, IPXRECV.COM listens on it and
; writes the first packet's text to standard output, or "timeout" after
; 20 seconds of the BIOS tick (18.2 a second).
	org 100h
	mov dx, 4545h          ; the socket, the same either way round
	xor al, al
	xor bx, bx             ; open socket
	int 7ah
	push cs
	pop es
	mov [ecb + 38], cs     ; the fragment's segment
	xor ax, ax
	int 1ah
	mov [start], dx
%ifdef SEND
again:
	mov si, ecb
	mov bx, 3              ; send packet
	int 7ah
wait_sent:
	cmp byte [ecb + 8], 0  ; in use
	jne wait_sent
	xor ax, ax
	int 1ah
	mov [last], dx
pause:
	xor ax, ax
	int 1ah
	mov ax, dx
	sub ax, [start]
	cmp ax, 364            ; 20 seconds
	ja done
	sub dx, [last]
	cmp dx, 18
	jb pause
	jmp again
%else
	mov si, ecb
	mov bx, 4              ; listen for a packet
	int 7ah
wait_packet:
	cmp byte [ecb + 8], 0
	je got
	xor ax, ax
	int 1ah
	sub dx, [start]
	cmp dx, 364
	jbe wait_packet
	mov dx, timeout
	mov cx, timeout_end - timeout
	jmp say
got:
	mov dx, packet + 30
	mov cx, hello_end - hello
say:
	mov bx, 1
	mov ah, 40h            ; to standard output, redirected by hull's batch
	int 21h
%endif
done:
	mov ax, 4c00h
	int 21h

start:   dw 0
last:    dw 0
timeout: db 'timeout', 13, 10
timeout_end:
ecb:
	dd 0                   ; link
	dd 0                   ; event service routine: none
	db 0                   ; in use
	db 0                   ; completion code
	dw 4545h               ; socket
	times 16 db 0          ; IPX's and the driver's workspace
	db 0ffh, 0ffh, 0ffh, 0ffh, 0ffh, 0ffh   ; immediate address: all
	dw 1                   ; one fragment
	dw packet, 0           ; its offset, and segment, set above
	dw packet_end - packet
packet:
	dw 0ffffh, 0           ; checksum, length (IPX's)
	db 0, 4                ; transport control, packet type: IPX
	dd 0                   ; destination network: this one
	db 0ffh, 0ffh, 0ffh, 0ffh, 0ffh, 0ffh   ; destination node: all
	dw 4545h               ; destination socket
	times 12 db 0          ; source, IPX's
hello:   db '#ipx-hello', 13, 10
hello_end:
	times 64 db 0
packet_end:
