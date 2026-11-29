    .syntax unified
    .arm
    .text

@ Unimplemented import handler: thunk leaves its index in r12. Logs name and returns 0
@ (r0 = r1 = 0, which acts as "nil" for ObjC and 0 for 64-bit integer returns).
    .global ml_unimpl_entry
    .type ml_unimpl_entry, %function
ml_unimpl_entry:
    push    {r4, lr}
    mov     r4, sp
    bic     sp, sp, #7          @ ml_unimpl_log is native PS Vita code (AAPCS 8-byte aligned)
    mov     r0, r12
    blx     ml_unimpl_log
    mov     sp, r4
    pop     {r4, lr}
    mov     r0, #0
    mov     r1, #0
    bx      lr

@ setjmp / longjmp for the guest (libpng error handling, Lua...): raw entries (no thunk: the saved sp must be the
@ guest's). Darwin armv7 jmp_buf is 27 words; this uses 26: r4-r11, sp, lr, d8-d15. The signal mask is ignored.
    .global d_setjmp
    .type d_setjmp, %function
d_setjmp:
    mov     ip, sp
    stmia   r0!, {r4-r11, ip, lr}
    vstmia  r0, {d8-d15}
    mov     r0, #0
    bx      lr

    .global d_longjmp
    .type d_longjmp, %function
d_longjmp:
    ldmia   r0!, {r4-r11, ip, lr}
    vldmia  r0, {d8-d15}
    mov     sp, ip
    movs    r0, r1
    moveq   r0, #1
    bx      lr

@ Import tracing (DATA_PATH "trace.txt"): ip = trace index; macho_trace_import logs the import (while
@ objc_log_all is set) and returns the host function, entered through ml_align_call like a normal import.
    .global ml_trace_entry
    .type ml_trace_entry, %function
ml_trace_entry:
    push    {r0-r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    mov     r0, r12
    mov     r1, lr
    blx     macho_trace_import
    mov     r12, r0
    mov     sp, r4
    pop     {r0-r3, r4, lr}
    b       ml_align_call

@ uint32_t call_guest(void *fn, a0, a1, a2, a3): invokes guest function while preserving r9,
@ which iOS treats as a scratch register.
    .global call_guest
    .type call_guest, %function
call_guest:
    push    {r4, r9, r10, lr}
    mov     r12, r0
    mov     r0, r1
    mov     r1, r2
    mov     r2, r3
    ldr     r3, [sp, #16]
    blx     r12
    pop     {r4, r9, r10, pc}

@ uint32_t call_guest6(void *fn, a0, a1, a2, a3, a4, a5): like call_guest, with 2 extra
@ stack arguments (AudioUnit render callback / 6-argument guest functions).
    .global call_guest6
    .type call_guest6, %function
call_guest6:
    push    {r4, r5, r9, r10, r11, lr}
    mov     r12, r0
    mov     r0, r1
    mov     r1, r2
    mov     r2, r3
    ldr     r3, [sp, #24]
    ldr     r4, [sp, #28]
    ldr     r5, [sp, #32]
    sub     sp, sp, #8
    str     r4, [sp]
    str     r5, [sp, #4]
    blx     r12
    add     sp, sp, #8
    pop     {r4, r5, r9, r10, r11, pc}

@ Bridge entry for native functions called by guest code (imports and hooks), with ip = target.
@ The iOS ARMv6 ABI only guarantees 4-byte stack alignment; Vita code (newlib, vitaGL)
@ expects 8-byte alignment (AAPCS) and fails on unaligned stacks (aligned NEON, 64-bit va_arg).
@ If sp is misaligned, an aligned frame is created by copying 16 words of stack arguments.
    .global ml_align_call
    .type ml_align_call, %function
ml_align_call:
    tst     sp, #4
    bxeq    ip
    push    {r4-r8, r10, r11, lr}
    mov     r4, sp
    sub     sp, sp, #64
    bic     sp, sp, #7
    add     r5, r4, #32
    mov     lr, sp
    ldm     r5!, {r6-r8, r10}
    stm     lr!, {r6-r8, r10}
    ldm     r5!, {r6-r8, r10}
    stm     lr!, {r6-r8, r10}
    ldm     r5!, {r6-r8, r10}
    stm     lr!, {r6-r8, r10}
    ldm     r5!, {r6-r8, r10}
    stm     lr!, {r6-r8, r10}
    blx     ip
    mov     sp, r4
    pop     {r4-r8, r10, r11, pc}

@ ---------------------------------------------------------------- Objective-C dispatch
@ The guest calls these directly (raw import, no ml_align_call): arguments in r0-r3 and on the
@ stack must reach the IMP untouched, so we save r0-r3/lr, align sp for the C lookup, restore
@ everything and tail-jump to the IMP (guest Thumb code or a host thunk).

@ id objc_msgSend(id self, SEL op, ...)
    .global objc_msgSend
    .type objc_msgSend, %function
objc_msgSend:
    cmp     r0, #0
    beq     objc_nil_imp
    push    {r0-r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    mov     r2, lr                  @ caller (for objc_log_all)
    blx     objc_lookup             @ r0 = self, r1 = op
    mov     r12, r0
    mov     sp, r4
    pop     {r0-r3, r4, lr}
    bx      r12

@ void objc_msgSend_stret(void *ret, id self, SEL op, ...)
    .global objc_msgSend_stret
    .type objc_msgSend_stret, %function
objc_msgSend_stret:
    cmp     r1, #0
    bxeq    lr
    push    {r0-r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    mov     r0, r1
    mov     r1, r2
    blx     objc_lookup
    mov     r12, r0
    mov     sp, r4
    pop     {r0-r3, r4, lr}
    bx      r12

@ id objc_msgSendSuper2(struct objc_super *super, SEL op, ...): super = {receiver, current class}
    .global objc_msgSendSuper2
    .type objc_msgSendSuper2, %function
objc_msgSendSuper2:
    push    {r0-r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    blx     objc_lookup_super2      @ r0 = super, r1 = op
    mov     r12, r0
    mov     sp, r4
    pop     {r0-r3, r4, lr}
    ldr     r0, [r0]                @ self = super->receiver
    bx      r12

@ void objc_msgSendSuper2_stret(void *ret, struct objc_super *super, SEL op, ...)
    .global objc_msgSendSuper2_stret
    .type objc_msgSendSuper2_stret, %function
objc_msgSendSuper2_stret:
    push    {r0-r3, r4, lr}
    mov     r4, sp
    bic     sp, sp, #7
    mov     r0, r1
    mov     r1, r2
    blx     objc_lookup_super2
    mov     r12, r0
    mov     sp, r4
    pop     {r0-r3, r4, lr}
    ldr     r1, [r1]
    bx      r12

@ void sjlj_jump(uint32_t r7, uint32_t sp, uint32_t pc): __builtin_longjmp into a guest landing pad
@ (SjLj exceptions). pc already carries the Thumb bit.
    .global sjlj_jump
    .type sjlj_jump, %function
sjlj_jump:
    mov     r7, r0
    mov     sp, r1
    bx      r2

@ IMP for messages to nil / unimplemented methods: returns 0 (also 0 in r1 for 64-bit returns)
    .global objc_nil_imp
    .type objc_nil_imp, %function
objc_nil_imp:
    mov     r0, #0
    mov     r1, #0
    bx      lr
