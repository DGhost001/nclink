; SPDX-License-Identifier: MIT
; Copyright (c) 2026 Falk Ahlendorf
;
; ecres.asm - ECNET.EXE: its layout in memory, the INT 2Fh handler, the start.
;
; Memory: PSP | _TEXT | _DATA CONST _BSS | T_BSS | I_CONST I_DATA I_BSS | I_TEXT.
; T_BSS has the tables of the cache; without one it does not stay either.  All from
; _res_end on is only used while the program is loaded or run as a command.
; Code in I_TEXT reaches _TEXT through the gates at the end; all data is in DGROUP.
        cpu 8086

API     equ 0ECh                ; our function of INT 2Fh, also in ecnet.h
RSTACK  equ 1280
%ifndef PAGES
%define PAGES 1856              ; also in eccache.h
%define FILES 240
%endif
ISTACK  equ 1024

        segment _TEXT public align=1 class=CODE
        segment _DATA public align=2 class=DATA
        segment _BSS public align=2 class=BSS
        segment T_BSS public align=16 class=T_BSS
        segment I_CONST public align=16 class=I_DATA
        segment I_BSS public align=2 class=I_BSS
        segment I_STACK stack align=16 class=STACK
        segment I_TEXT public align=1 class=I_CODE
        group DGROUP _DATA _BSS T_BSS I_CONST I_BSS I_STACK

        global _small_code_, _int2f, _old2f, _rg, _res_end, _psp, _allowed
        global _dos, _multiplex, _ignore
        extern _redir, start_here_

        global _res_small, _pg_page, _pg_stamp, _pg_file, _pg_old, _f_tag, _f_hash, _f_stamp, _f_open, _f_top
        global _pg_find, _pg_next, _pg_oldest, _pg_unsent, _call_driver
        global _int08, _int13, _int28, _old08, _old13, _old28, _indos, _work_left, _retrying
        extern _background
        segment T_BSS
_res_small:
_pg_page  resw PAGES            ; which page of the file
_pg_stamp resw PAGES            ; when it was used
_pg_file  resb PAGES            ; 1 to FILES, 0 = free
_pg_old   resb PAGES/8          ; bit = 1: from an older version of the file, or not known
_f_tag    resd FILES+1          ; start of the MD5
_f_hash   resw FILES+1          ; of the name, 0 = free
_f_stamp  resw FILES+1
_f_open   resb FILES+1
          alignb 2
_f_top    resw FILES+1          ; no page of the file from this one on is in the cache

        segment I_CONST
_res_end:

        segment _BSS
_rg:    resw 10                 ; struct regs in ecredir.c: ax bx cx dx si di es ds param cf
_psp    resw 1
_allowed resw 1                 ; DOS: what INT 24h may answer
dos_ss  resw 1
dos_sp  resw 1
_indos  resd 1                  ; two bytes: DOS is asking INT 24h, DOS is busy
rbusy   resb 1
_work_left resb 1               ; something is to be done in the background
_retrying resb 1                ; the same call again, after INT 24h
        alignb 2
        resb RSTACK
rstktop:

        segment _TEXT
_small_code_:                   ; Watcom's libraries want it
_old2f  dd 0
_old08  dd 0
_old13  dd 0
_old28  dd 0
in13    db 0                    ; the disk is in use
header  dd -1                   ; a driver header for INT 24h: a block device
        dw 0, 0, 0
        db 1, 0, 0, 0, 0, 0, 0, 0

; ---------------------------------------------------------------- INT 2Fh
_int2f: cmp ah,11h
        je .take
        cmp ah,API
        je .take
        jmp far [cs:_old2f]
.take:  push bp
        mov bp,sp               ; +2 ip, +4 cs, +6 flags, +8 a parameter of some calls
        push ds                 ; -2
        push es                 ; -4
        push di                 ; -6
        push si                 ; -8
        push dx                 ; -10
        push cx                 ; -12
        push bx                 ; -14
        push ax                 ; -16
        mov si,ds
        mov ax,DGROUP
        mov ds,ax
        cmp byte [rbusy],0
        jne .others
        inc byte [rbusy]
        mov [_rg+14],si
        mov ax,[bp-16]
        mov [_rg],ax
        mov [_rg+2],bx
        mov [_rg+4],cx
        mov [_rg+6],dx
        mov ax,[bp-8]
        mov [_rg+8],ax
        mov [_rg+10],di
        mov [_rg+12],es
        mov ax,[bp+8]
        mov [_rg+16],ax
        mov word [_rg+18],0
        cld
        cli
        mov [dos_ss],ss
        mov [dos_sp],sp
        mov ax,ds
        mov es,ax
        mov ss,ax
        mov sp,rstktop
        sti
        call _redir             ; 0 not for us, 1 done, 2 the line is dead
        cli                     ; until we return: a call from an interrupt uses the same variables
        mov ss,[dos_ss]
        mov sp,[dos_sp]
        mov bp,sp
        add bp,16
        mov byte [rbusy],0
        mov byte [_retrying],0
        dec al
        jz .done
        dec al
        jz .dead
.others:
        call .back
        jmp far [cs:_old2f]

.done:  mov ax,[_rg]
        mov [bp-16],ax
        mov ax,[_rg+2]
        mov [bp-14],ax
        mov ax,[_rg+4]
        mov [bp-12],ax
        mov ax,[_rg+6]
        mov [bp-10],ax
        mov ax,[_rg+10]
        mov [bp-6],ax
        mov ax,[_rg+12]
        mov [bp-4],ax
        mov al,[_rg+18]
.flag:  and byte [bp+6],0FEh
        or [bp+6],al
        call .back
        iret

; "Not ready", asked by DOS itself with INT 24h.  We are on its stack, so ss is its data segment.
.dead:  mov bx,[_allowed]
        mov byte [ss:bx],18h    ; Retry and Fail
        mov al,[_rg+16]         ; the drive, 0 = A; from _redir
        mov ah,18h              ; reading, in DOS's own area
        push ax
        mov ax,1206h
        mov di,2                ; not ready
        mov si,header
        mov bp,cs
        int 2Fh                 ; does not return after Abort
        cli
        pop bx
        mov bp,sp
        add bp,16
        cmp al,1
        jne .fail
        mov byte [_retrying],1
        call .back
        jmp _int2f
.fail:  mov word [bp-16],53h    ; failed by INT 24h
        mov al,1
        jmp .flag

.back:  cli                     ; ret_ip is used by all calls; the flags come back with iret
        pop word [cs:ret_ip]
        pop ax
        pop bx
        pop cx
        pop dx
        pop si
        pop di
        pop es
        pop ds
        pop bp
        jmp [cs:ret_ip]
ret_ip  dw 0

; ---------------------------------------------------------------- the background
; What was written is read from the disk and sent, while DOS and the disk are idle.  The
; interrupts of the ASK do the sending itself.
_int13: inc byte [cs:in13]
        pushf
        call far [cs:_old13]
        pushf
        dec byte [cs:in13]
        popf
        sti
        retf 2

_int08: pushf
        call far [cs:_old08]
        cli
        push ax
        push bx
        push ds
        push es
        mov ax,DGROUP
        mov ds,ax
        cmp byte [_work_left],0
        je idle
        les bx,[_indos]
        cmp byte [es:bx+1],0
        jne idle
        mov al,0Bh              ; inside another interrupt?
        out 20h,al
        jmp short $+2
        in al,20h
        mov ah,al
        mov al,0Ah
        out 20h,al
        or ah,ah
        jnz idle
        jmp short bg

; DOS waits for a key; it can be called then, except for its first functions
_int28: pushf
        call far [cs:_old28]
        cli
        push ax
        push bx
        push ds
        push es
        mov ax,DGROUP
        mov ds,ax
        cmp byte [_work_left],0
        je idle
        les bx,[_indos]
bg:     cmp byte [es:bx],0
        jne idle
        mov al,[rbusy]
        or al,[cs:in13]
        jnz idle
        inc byte [rbusy]
        inc byte [es:bx+1]      ; other resident programs keep away
        push cx
        push dx
        push si
        push di
        push bp
        push es
        push bx
        cld
        mov [dos_ss],ss
        mov [dos_sp],sp
        mov ax,ds
        mov es,ax
        mov ss,ax
        mov sp,rstktop
        sti
        call _background
        cli
        mov ss,[dos_ss]
        mov sp,[dos_sp]
        pop bx
        pop es
        pop bp
        pop di
        pop si
        pop dx
        pop cx
        dec byte [es:bx+1]
        mov byte [rbusy],0
idle:   pop es
        pop ds
        pop bx
        pop ax
        iret

; ---------------------------------------------------------------- cache
; int pg_find(int from, unsigned page, int file);  the next slot that has this page, or -1
_pg_find:
        push bp
        mov bp,sp
        push bx
        push di
        push es
        push ds
        pop es
        cld
        mov ax,[bp+6]
        mov dx,[bp+8]
        mov bx,dx
        shl bx,1
        cmp ax,[_f_top+bx]
        jae .no                 ; most pages of a new file: no search
        mov di,[bp+4]
        mov cx,PAGES
        sub cx,di
        jbe .no
        shl di,1
        add di,_pg_page
.next:  repne scasw
        jne .no
        mov bx,di
        sub bx,_pg_page+2
        shr bx,1
        cmp [_pg_file+bx],dl
        je .yes
        jcxz .no
        jmp .next
.no:    mov bx,-1
.yes:   mov ax,bx
        pop es
        pop di
        pop bx
        pop bp
        ret

; int pg_next(int from, int file);  the next slot of this file, or -1
_pg_next:
        push bp
        mov bp,sp
        push di
        push es
        push ds
        pop es
        cld
        mov di,[bp+4]
        mov cx,PAGES
        sub cx,di
        jbe .no
        add di,_pg_file
        mov al,[bp+6]
        repne scasb
        jne .no
        lea ax,[di-1]
        sub ax,_pg_file
        jmp short .end
.no:    mov ax,-1
.end:   pop es
        pop di
        pop bp
        ret

; int pg_unsent(int from);  the next slot with the stamp FFFF, or -1
_pg_unsent:
        push bp
        mov bp,sp
        push di
        push es
        push ds
        pop es
        cld
        mov ax,-1
        mov di,[bp+4]
        mov cx,PAGES
        sub cx,di
        jbe .end
        shl di,1
        add di,_pg_stamp
        repne scasw
        jne .end
        mov ax,di
        sub ax,_pg_stamp+2
        shr ax,1
.end:   pop es
        pop di
        pop bp
        ret

; unsigned pg_oldest(void);  the smallest stamp of a used slot, FFFF = none is used
_pg_oldest:
        push bx
        push si
        cld
        mov si,_pg_stamp
        xor bx,bx
        mov dx,-1
        mov cx,PAGES
.next:  lodsw
        cmp ax,dx
        jae .no
        cmp byte [_pg_file+bx],0
        je .no
        mov dx,ax
.no:    inc bx
        loop .next
        mov ax,dx
        pop si
        pop bx
        ret

; void call_driver(void far *driver, void *packet);  as DOS does it
_call_driver:
        push bp
        mov bp,sp
        push bx
        push si
        push di
        push ds
        push es
        mov bx,[bp+8]
        push ds
        pop es
        lds si,[bp+4]
        push bp
        push ds
        push word [si+8]        ; interrupt entry
        push ds
        push word [si+6]        ; strategy entry
        mov bp,sp
        push es
        push bx
        call far [bp]
        pop bx
        pop es
        mov bp,sp
        call far [bp+4]
        add sp,8
        pop bp
        pop es
        pop ds
        pop di
        pop si
        pop bx
        pop bp
        cld
        sti
        ret

; the way back from a function that was called through a gate, see the end of this file
gate_ret:
        jmp I_TEXT:gate_back

; ---------------------------------------------------------------- only while loading
; It must be named in the header of the EXE file: DOS writes the start address below it.
        segment I_STACK
        resb ISTACK
istktop:

        segment I_TEXT
..start:
        mov ax,DGROUP
        mov ds,ax
        cli
        mov ss,ax
        mov sp,istktop
        sti
        mov [_psp],es
        mov es,ax
        cld
        call start_here_
        mov ah,4Ch
        int 21h

; void dos(struct dosregs *r);  INT 21h with ax bx cx dx si di ds es, cf behind them
_dos:   mov al,21h
        jmp short int_
; void multiplex(struct dosregs *r);  INT 2Fh
_multiplex:
        mov al,2Fh
int_:   push bp
        mov bp,sp
        push si
        push di
        push ds
        push es
        mov bx,[bp+4]
        push bx
        cmp al,21h
        pushf                   ; which one
        mov ax,[bx]
        mov cx,[bx+4]
        mov dx,[bx+6]
        mov si,[bx+8]
        mov di,[bx+10]
        mov es,[bx+14]
        push word [bx+12]
        mov bx,[bx+2]
        pop ds
        popf
        jne .mux
        int 21h
        jmp short .got
.mux:   int 2Fh
.got:   push ds
        push bx
        mov bx,DGROUP
        mov ds,bx
        mov bp,sp
        mov bx,[bp+4]           ; the pointer pushed above
        mov [bx],ax
        mov [bx+4],cx
        mov [bx+6],dx
        mov [bx+8],si
        mov [bx+10],di
        mov [bx+14],es
        pop ax
        mov [bx+2],ax
        pop ax
        mov [bx+12],ax
        sbb ax,ax               ; the moves have not changed the carry flag
        mov [bx+16],ax
        pop bx
        pop es
        pop ds
        pop di
        pop si
        pop bp
        ret

; for INT 23h
_ignore:
        iret

; ---------------------------------------------------------------- gates
; far calls from I_TEXT to near functions in _TEXT.  The function finds its parameters where a
; near call puts them, and all registers as they were.  Not to be entered twice, which only the
; program that is being loaded could do.
%macro  gate 2
        global %1
        extern %2
%1:     call gate_go
        dw %2
%endmacro
        gate _g_ask_on, _ask_on
        gate _g_ask_off, _ask_off
        gate _g_ask_lines, _ask_lines
        gate _g_ask_find_askorg, _ask_find_askorg
        gate _g_rx_getc, _rx_getc
        gate _g_rx_flush, _rx_flush
        gate _g_tx_putc, _tx_putc
        gate _g_far_copy, _far_copy
        gate g_link_init_, link_init_
        gate g_link_start_, link_start_
        gate g_link_stop_, link_stop_
        gate g_link_send_, link_send_
        gate g_redir_init_, redir_init_
        gate g_cache_io_, cache_io_
        gate g_disk_io_, disk_io_
        gate g_cache_hash_, cache_hash_
        gate g_cache_pages_, cache_pages_
        gate g_equal_, equal_

gate_go:
        pop word [cs:gate_to]           ; where the function's address is
        pop word [cs:gate_ip]
        pop word [cs:gate_cs]
        push bx
        mov bx,[cs:gate_to]
        mov bx,[cs:bx]
        mov [cs:gate_to],bx
        pop bx
        push word [cs:gate_end]
        jmp far [cs:gate_to]
gate_back:
        push word [cs:gate_cs]
        push word [cs:gate_ip]
        retf
gate_to  dw 0, _TEXT
gate_end dw gate_ret
gate_ip  dw 0
gate_cs  dw 0
