; SPDX-License-Identifier: MIT
; Copyright (c) 2026 Falk Ahlendorf
;
; ecask.asm - ECNET: channel A (COM1) of the EC 1834's ASK by interrupt, and
; the frames of PROTOCOL.md section 1.  nasm -f obj, Watcom small model, cdecl.
;
; The ASK has a Z80 SIO, an 8253 and an 8255; it is not an 8250.  ASKORG, which
; imitates one, must not be loaded.
;
; Two levels: the interrupt handler only moves bytes between the SIO and the
; rings.  When a frame may be complete, when the transmit ring runs low and
; on every timer tick it calls _pump, on its own stack and with interrupts
; on.  _pump is never entered twice; an interrupt in the meantime makes it run once more.
        cpu 8086

SIO_D   equ 3E0h                ; channel A data
SIO_C   equ 3E2h                ; channel A control
SIO_CB  equ 3E3h                ; channel B control
PIT0    equ 3E4h
PIT_C   equ 3E7h
PPI_A   equ 3E8h
PPI_B   equ 3E9h
PPI_C   equ 3EAh
PPI_CTL equ 3EBh
INTACK  equ 3ECh

RR0_RX  equ 01h
RR0_TX  equ 04h
RR0_DCD equ 08h
RR0_CTS equ 20h
WR5     equ 0E8h                ; DTR, 8 bits, transmitter on; RTS is 02h

RXSIZE  equ 2048                ; powers of 2
TXSIZE  equ 512
RXHIGH  equ RXSIZE-512          ; RTS off
RXLOW   equ 512                 ; and on again
TXLOW   equ 64                  ; time to make the next frame
PSTACK  equ 1024

W_RX    equ 1                   ; bits of [want]
W_TX    equ 2
W_TICK  equ 4

        segment _DATA public align=2 class=DATA
        segment _BSS public align=2 class=BSS
        group DGROUP _DATA _BSS
        segment _TEXT public align=1 class=CODE

        global _ask_on, _ask_off, _ask_kick, _ask_pump, _ask_lines, _ask_find_askorg
        global _tx_flush
        global _rx_getc, _rx_flush, _rx_frame, _tx_putc, _tx_used, _tx_frame, _far_copy
        global _ask_stat, _ask_flow, _ticks, _fbuf, _crc_hi, _crc_lo, _stuff
        extern _pump

        segment _DATA
_ask_flow dw 1                  ; look at CTS

        segment _BSS
rxbuf   resb RXSIZE
txbuf   resb TXSIZE
rxhead  resw 1
rxtail  resw 1
txhead  resw 1
txtail  resw 1
txon    resb 1                  ; a transmit interrupt will come
rtsoff  resb 1
want    resb 1
busy    resb 1
        alignb 2
old_ss  resw 1
old_sp  resw 1
old8    resd 1
oldC    resd 1
oldmask resb 1
        alignb 2
_ticks  resw 1
; struct ask_stat in eclink.h
_ask_stat:
st_ints resw 1
st_over resw 1                  ; characters the SIO lost
st_ring resw 1                  ; characters the ring had no room for
st_dep  resw 5                  ; interrupts that found 0, 1, 2, 3, more characters
st_stal resw 1                  ; stopped by CTS
fpos    resw 1                  ; the frame being received
finside resb 1
fesc    resb 1
_fbuf   resb 160
raw     resb 160                ; the frame being sent
_crc_hi resb 256
_crc_lo resb 256
_stuff  resb 256                ; second byte of a stuffed one, 0 = send as it is
        alignb 2
pstack  resb PSTACK
pstktop:

        segment _TEXT

; ---------------------------------------------------------------- interrupts
isr:    push ax
        push bx
        push cx
        push dx
        push ds
        mov ax,DGROUP
        mov ds,ax
        inc word [st_ints]
        mov dx,INTACK
        in al,dx
        and al,0Eh
        mov ch,al               ; 8 transmitter, 0A lines, 0C receiver, 0E error
        mov dx,SIO_C
        cmp al,0Ah
        jne .nolines
        mov al,10h              ; lets RR0 show the lines again
        out dx,al
        call kick               ; CTS may be on now
.nolines:
        xor cl,cl
.rx:    mov dl,SIO_C & 0FFh
        in al,dx
        test al,RR0_RX
        jz .rxend
        mov dl,SIO_D & 0FFh
        in al,dx
        call rxput
        inc cl
        cmp cl,16               ; a broken card must not hang the machine
        jb .rx
.rxend: mov ah,al               ; RR0
        cmp ch,0Eh
        jne .noerr
        call rxerr
.noerr: mov bl,cl
        cmp bl,4
        jbe .d1
        mov bl,4
.d1:    xor bh,bh
        shl bx,1
        inc word [st_dep+bx]
        cmp byte [txon],0
        je .notx
        test ah,RR0_TX
        jz .notx
        call txnext
.notx:  mov dx,SIO_C
        mov al,38h              ; the SIO's return from interrupt
        out dx,al
        mov al,20h
        out 20h,al
        cmp byte [rtsoff],0
        jne tail
        mov ax,[rxhead]
        sub ax,[rxtail]
        and ax,RXSIZE-1
        cmp ax,RXHIGH
        jb tail
        mov byte [rtsoff],1
        mov ah,WR5
        call wr5

; the end of both handlers: ax bx cx dx ds are on the stack, interrupts off
tail:   cmp byte [want],0
        je .out
        cmp byte [busy],0
        jne .out
        mov byte [busy],1
        mov [old_ss],ss
        mov [old_sp],sp
        mov ax,ds
        mov ss,ax
        mov sp,pstktop
        push si
        push di
        push bp
        push es
        mov es,ax
        cld
.again: mov byte [want],0
        sti
        call _pump
        cli
        cmp byte [want],0
        jne .again
        pop es
        pop bp
        pop di
        pop si
        mov ss,[old_ss]
        mov sp,[old_sp]
        mov byte [busy],0
.out:   pop ds
        pop dx
        pop cx
        pop bx
        pop ax
        iret

; The old handler first: it ends the interrupt at the 8259, so that _pump
; does not hold up the serial interrupt.
tick:   push ax
        push bx
        push cx
        push dx
        push ds
        mov ax,DGROUP
        mov ds,ax
        pushf
        call far [old8]
        cli
        inc word [_ticks]
        or byte [want],W_TICK
        ; everything a lost interrupt could leave behind
        mov dx,SIO_C
        mov al,10h
        out dx,al
        call rxerr
        call kick
        jmp tail

; void ask_pump(void);  runs _pump now, not at the next interrupt; interrupts must be on
_ask_pump:
        pushf
        push cs
        cli
        call .soft
        ret
.soft:  push ax
        push bx
        push cx
        push dx
        push ds
        or byte [want],W_TX
        jmp tail

; al = received character
rxput:  mov bx,[rxhead]
        mov [rxbuf+bx],al
        inc bx
        and bh,(RXSIZE-1)>>8
        cmp bx,[rxtail]
        je .full
        mov [rxhead],bx
        cmp al,0C0h
        jne .ret
        or byte [want],W_RX
.ret:   ret
.full:  inc word [st_ring]
        or byte [want],W_RX
        ret

; counts and clears an overrun; keeps ah
rxerr:  mov dx,SIO_C
        mov al,1
        out dx,al
        in al,dx
        test al,20h
        jz .ret
        inc word [st_over]
        mov al,30h
        out dx,al
.ret:   ret

; ah = RR0, transmitter empty: gives it the next character
txnext: mov dx,SIO_C
        mov bx,[txtail]
        cmp bx,[txhead]
        je .stop
        cmp word [_ask_flow],0
        je .go
        test ah,RR0_CTS
        jz .stall
.go:    mov al,[txbuf+bx]
        inc bx
        and bh,(TXSIZE-1)>>8
        mov [txtail],bx
        mov dl,SIO_D & 0FFh
        out dx,al
        sub bx,[txhead]
        neg bx
        and bh,(TXSIZE-1)>>8
        cmp bx,TXLOW
        jne .ret
        or byte [want],W_TX
.ret:   ret
.stall: inc word [st_stal]
.stop:  mov byte [txon],0
        mov al,28h              ; no more transmitter interrupts for now
        out dx,al
        ret

; starts the transmitter if it stands; interrupts are off
kick:   cmp byte [txon],0
        jne .ret
        mov bx,[txtail]
        cmp bx,[txhead]
        je .ret
        mov dx,SIO_C
        in al,dx
        test al,RR0_TX
        jz .ret
        mov ah,al
        mov byte [txon],1       ; txnext clears it if CTS is off
        call txnext
.ret:   ret

; ah = WR5
wr5:    mov dx,SIO_C
        mov al,5
        out dx,al
        mov al,ah
        out dx,al
        ret

; ---------------------------------------------------------------- set-up
; void ask_on(unsigned divisor, int loop);  loop: the ASK's own test mode
_ask_on:
        push bp
        mov bp,sp
        push si
        push es
        pushf
        cli
        xor ax,ax
        mov [rxhead],ax
        mov [rxtail],ax
        mov [txhead],ax
        mov [txtail],ax
        mov [fpos],ax
        mov [finside],ax        ; and fesc
        mov [txon],ax           ; and rtsoff
        mov [want],ax           ; and busy

        in al,21h
        mov [oldmask],al
        or al,10h
        out 21h,al

        mov dx,PPI_CTL
        mov al,98h              ; A in, B out, C upper half in, lower half out
        out dx,al
        mov dx,PPI_C
        mov al,9                ; internal clock, interrupt off
        cmp word [bp+6],0
        je .noloop
        or al,4
.noloop:
        out dx,al
        mov ah,al
        mov dx,PPI_B
        mov al,40h
        out dx,al
        mov dx,PIT_C
        mov al,36h              ; counter 0, square wave
        out dx,al
        mov dx,PIT0
        mov cx,[bp+4]
        mov al,cl
        out dx,al
        jmp short $+2
        mov al,ch
        out dx,al

        mov dx,SIO_C
        mov al,18h              ; channel reset
        out dx,al
        mov dx,SIO_CB
        out dx,al
        mov cx,20
        loop $
        mov si,initb
        mov cx,initb_n
        call table
        mov dx,SIO_C
        mov si,inita
        mov cx,inita_n
        call table
        mov dx,SIO_D            ; what was still in there
        in al,dx
        in al,dx
        in al,dx
        in al,dx

        xor bx,bx
        mov es,bx
        mov ax,[es:20h]
        mov [old8],ax
        mov ax,[es:22h]
        mov [old8+2],ax
        mov ax,[es:30h]
        mov [oldC],ax
        mov ax,[es:32h]
        mov [oldC+2],ax
        mov word [es:20h],tick
        mov [es:22h],cs
        mov word [es:30h],isr
        mov [es:32h],cs

        mov dx,PPI_C            ; interrupt on
        mov al,1
        cmp word [bp+6],0
        je .noloop2
        or al,4
.noloop2:
        out dx,al
        in al,21h
        and al,0EFh
        out 21h,al
        popf
        pop es
        pop si
        pop bp
        ret

table:  cs lodsb
        out dx,al
        loop table
        ret
; vector 0, with the reason in it; nothing else from channel B
initb   db 2,0, 1,4
initb_n equ $-initb
; x16, 1 stop bit, no parity; receiver on, 8 bits; DTR, RTS; all interrupts
inita   db 4,44h, 3,0C1h, 5,WR5+2, 10h, 10h, 30h, 1,1Bh
inita_n equ $-inita

; void ask_off(void);
_ask_off:
        push es
        pushf
        cli
        in al,21h
        or al,10h
        out 21h,al
        mov dx,PPI_C
        mov al,9
        out dx,al
        mov dx,SIO_C
        mov al,18h              ; this also drops DTR and RTS
        out dx,al
        xor bx,bx
        mov es,bx
        mov ax,[old8]
        mov [es:20h],ax
        mov ax,[old8+2]
        mov [es:22h],ax
        mov ax,[oldC]
        mov [es:30h],ax
        mov ax,[oldC+2]
        mov [es:32h],ax
        in al,21h
        and al,0EFh
        mov ah,[oldmask]
        and ah,10h
        or al,ah
        out 21h,al
        popf
        pop es
        ret

; void ask_kick(void);  after filling the transmit ring
_ask_kick:
        push bx
        pushf
        cli
        call kick
        popf
        pop bx
        ret

; int ask_lines(void);  1 CTS, 2 DSR, 4 DCD, 8 RI
_ask_lines:
        mov dx,PPI_A
        in al,dx
        not al
        xor ah,ah
        test al,8
        jz .a
        or ah,1
.a:     test al,20h
        jz .b
        or ah,2
.b:     test al,2
        jz .c
        or ah,4
.c:     test al,1
        jz .d
        or ah,8
.d:     mov al,ah
        xor ah,ah
        ret

; int ask_find_askorg(void);  looks for its interrupt handler behind the NMI vector
_ask_find_askorg:
        push si
        push di
        push es
        push ds
        cld
        xor ax,ax
        mov es,ax
        mov es,[es:0Ah]
        push cs
        pop ds
        xor di,di
.next:  mov si,.sig
        push di
        mov cx,.sig_n
        repe cmpsb
        pop di
        je .found
        inc di
        cmp di,1800h
        jb .next
        xor ax,ax
        jmp short .end
.found: mov ax,1
.end:   pop ds
        pop es
        pop di
        pop si
        ret
.sig    db 52h,50h,0BAh,0ECh,03h,0ECh,2Eh,0A2h  ; push dx, push ax, mov dx,3ECh, in al,dx, mov [cs:],al
.sig_n  equ $-.sig

; ---------------------------------------------------------------- receiving
; int rx_getc(void);  the next raw character or -1; only while _pump leaves the ring alone
_rx_getc:
        push bx
        mov bx,[rxtail]
        mov ax,-1
        cmp bx,[rxhead]
        je .ret
        xor ah,ah
        mov al,[rxbuf+bx]
        inc bx
        and bh,(RXSIZE-1)>>8
        mov [rxtail],bx
        call rtson
.ret:   pop bx
        ret

; void rx_flush(void);  rx_frame then begins anew, too
_rx_flush:
        mov ax,[rxhead]
        mov [rxtail],ax
        mov word [fpos],0
        mov word [finside],0    ; and fesc
        jmp rtson

; RTS on again if there is enough room; keeps ax
rtson:  cmp byte [rtsoff],0
        je .ret
        push ax
        mov ax,[rxhead]
        sub ax,[rxtail]
        and ax,RXSIZE-1
        cmp ax,RXLOW
        ja .no
        pushf
        cli
        mov byte [rtsoff],0
        mov ah,WR5+2
        call wr5
        popf
.no:    pop ax
.ret:   ret

; int rx_frame(void);  takes characters from the ring until a frame is complete.
; 0 = none yet, 1 = a good one in _fbuf, 2 = a damaged one
_rx_frame:
        push bx
        push si
        push di
        push bp
        push es
        push ds
        pop es
        cld
        mov si,[rxtail]
        add si,rxbuf
        mov di,[fpos]
        add di,_fbuf
        mov bp,[rxhead]
        add bp,rxbuf
.next:  cmp si,bp
        je .empty
        lodsb
        cmp si,rxbuf+RXSIZE
        je .wrap
.w:     cmp al,0C0h
        je .fend
        cmp al,0DBh
        je .esc
        cmp byte [fesc],0
        jne .unst
.store: cmp di,_fbuf+150
        jae .next               ; too long, will be damaged
        stosb
        jmp .next
.wrap:  mov si,rxbuf
        jmp .w
.esc:   mov byte [fesc],1
        jmp .next
.unst:  mov byte [fesc],0
        cmp al,0DCh
        jne .u1
        mov al,0C0h
        jmp .store
.u1:    cmp al,0DDh
        jne .u2
        mov al,0DBh
        jmp .store
.u2:    cmp al,0DEh
        jne .u3
        mov al,2Bh
        jmp .store
.u3:    cmp al,0DFh
        jne .store
        mov al,0FFh
        jmp .store

.empty: sub di,_fbuf
        cmp byte [finside],0
        jne .e1
        xor di,di               ; modem messages before the first frame
.e1:    mov [fpos],di
        mov ax,[rxhead]         ; more came while we were busy?
        add ax,rxbuf
        cmp ax,bp
        jne .more
        xor ax,ax
        jmp short .done
.more:  mov bp,ax
        add di,_fbuf
        jmp .next

.fend:  mov byte [fesc],0
        mov ax,di
        sub ax,_fbuf
        mov di,_fbuf
        mov cl,[finside]
        mov byte [finside],1
        or cl,cl
        jz .next
        or ax,ax
        jz .next
        mov word [fpos],0
        mov dx,2
        cmp ax,8
        jb .got
        mov cl,[_fbuf+5]
        xor ch,ch
        cmp cl,132
        ja .got
        add cx,8
        cmp cx,ax
        jne .got
        sub cx,2
        push si
        mov si,_fbuf
        call crc
        cmp ax,[si]
        pop si
        mov dx,2
        jne .got
        mov dx,1
.got:   mov ax,dx
.done:  sub si,rxbuf
        mov [rxtail],si
        call rtson
        pop es
        pop bp
        pop di
        pop si
        pop bx
        ret

; ds:si, cx bytes -> ax; si is behind them
crc:    mov dx,0FFFFh
        xor bh,bh
.next:  lodsb
        xor al,dh
        mov bl,al
        mov dh,dl
        xor dh,[_crc_hi+bx]
        mov dl,[_crc_lo+bx]
        loop .next
        mov ax,dx
        ret

; ---------------------------------------------------------------- sending
; void tx_putc(int c);  waits for room
_tx_putc:
        push bp
        mov bp,sp
        push bx
.wait:  mov bx,[txhead]
        mov ax,bx
        inc ax
        and ax,TXSIZE-1
        cmp ax,[txtail]
        je .wait
        mov dl,[bp+4]
        mov [txbuf+bx],dl
        mov [txhead],ax
        call _ask_kick
        pop bx
        pop bp
        ret

; void tx_flush(void);  forgets what was not sent yet
_tx_flush:
        pushf
        cli
        mov ax,[txtail]
        mov [txhead],ax
        popf
        ret

; unsigned tx_used(void);
_tx_used:
        mov ax,[txhead]
        sub ax,[txtail]
        and ax,TXSIZE-1
        ret

; void tx_frame(void *head, void far *a, unsigned na, void far *b, unsigned nb);
; head: type seq ack req flags; the caller has checked that there is room
; for the longest frame, 2*(6+132+2)+2 = 282 bytes.
_tx_frame:
        push bp
        mov bp,sp
        push bx
        push si
        push di
        push ds
        push es
        cld
        push ds
        pop es
        mov si,[bp+4]
        mov di,raw
        movsw
        movsw
        movsb
        mov al,[bp+10]
        add al,[bp+16]
        stosb
        mov cx,[bp+10]
        jcxz .noa
        lds si,[bp+6]
        shr cx,1
        rep movsw
        adc cx,cx
        rep movsb
.noa:   mov cx,[bp+16]
        jcxz .nob
        lds si,[bp+12]
        shr cx,1
        rep movsw
        adc cx,cx
        rep movsb
.nob:   push es
        pop ds
        mov cx,di
        mov si,raw
        sub cx,si
        push cx
        call crc
        mov [si],ax
        pop cx
        add cx,2
        mov si,raw
        mov di,[txhead]
        add di,txbuf
        mov dx,txbuf+TXSIZE
        xor bh,bh
        mov al,0C0h
        stosb
        cmp di,dx
        je .w1
.next:  lodsb
        mov bl,al
        mov ah,[_stuff+bx]
        or ah,ah
        jnz .stuff
.put:   stosb
        cmp di,dx
        je .w2
.l:     loop .next
        mov al,0C0h
        stosb
        cmp di,dx
        jne .end
        mov di,txbuf
.end:   sub di,txbuf
        mov [txhead],di
        call _ask_kick
        pop es
        pop ds
        pop di
        pop si
        pop bx
        pop bp
        ret
.w1:    mov di,txbuf
        jmp .next
.w2:    mov di,txbuf
        jmp .l
.stuff: mov al,0DBh
        stosb
        cmp di,dx
        jne .s1
        mov di,txbuf
.s1:    mov al,ah
        jmp .put

; void far_copy(void far *to, void far *from, unsigned n);
_far_copy:
        push bp
        mov bp,sp
        push si
        push di
        push ds
        push es
        cld
        les di,[bp+4]
        lds si,[bp+8]
        mov cx,[bp+12]
        shr cx,1
        rep movsw
        adc cx,cx
        rep movsb
        pop es
        pop ds
        pop di
        pop si
        pop bp
        ret
