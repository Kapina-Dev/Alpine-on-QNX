    .syntax unified
    .arm
    .section .text
    .global _start
    .type _start, %function

/* Conditional ARM TPIDRURO reads (mrc<cond> p15, 0, Rt, c13, c0, 3). V8 in
   Node.js uses mrcne/mrceq for its thread-locals. A read whose condition
   passes must return the guest's TLS value; one whose condition fails must
   leave Rt alone; neither may change the flags. Exit code = failed check. */
_start:
    ldr r0, =0x11111000
    movw r7, #5
    movt r7, #15             @ __ARM_NR_set_tls
    svc #0
    cmp r0, #0
    movne r0, #1
    bne exit_guest
    ldr r9, =0x11111000      @ expected TLS value
    ldr r8, =0x5a5a5a5a      @ sentinel

    /* Z set: ne fails, eq passes. */
    mov r1, r8
    mov r2, r8
    cmp r0, r0
    mrcne p15, 0, r1, c13, c0, 3
    mrceq p15, 0, r2, c13, c0, 3
    movne r0, #2             @ flags changed by the reads
    bne exit_guest
    cmp r1, r8
    movne r0, #3
    bne exit_guest
    cmp r2, r9
    movne r0, #4
    bne exit_guest

    /* Z clear: ne passes, eq fails. */
    mov r3, r8
    mov r4, r8
    mov r0, #0
    cmp r0, #1
    mrcne p15, 0, r3, c13, c0, 3
    mrceq p15, 0, r4, c13, c0, 3
    moveq r0, #5
    beq exit_guest
    cmp r3, r9
    movne r0, #6
    bne exit_guest
    cmp r4, r8
    movne r0, #7
    bne exit_guest

    /* C and Z: 2 - 1 sets C, clears Z, so hi passes and ls fails. */
    mov r5, r8
    mov r6, r8
    mov r0, #2
    cmp r0, #1
    mrchi p15, 0, r5, c13, c0, 3
    mrcls p15, 0, r6, c13, c0, 3
    cmp r5, r9
    movne r0, #8
    bne exit_guest
    cmp r6, r8
    movne r0, #9
    bne exit_guest

    /* N and V: 0 - 1 sets N, clears V, so lt passes and ge fails. */
    mov r5, r8
    mov r6, r8
    mov r0, #0
    cmp r0, #1
    mrclt p15, 0, r5, c13, c0, 3
    mrcge p15, 0, r6, c13, c0, 3
    cmp r5, r9
    movne r0, #10
    bne exit_guest
    cmp r6, r8
    movne r0, #11
    bne exit_guest

    mov r0, #1
    ldr r1, =message
    mov r2, #message_length
    mov r7, #4               @ write
    svc #0
    mov r0, #0

exit_guest:
    mov r7, #1               @ exit
    svc #0
1:
    b 1b
    .size _start, .-_start
    .ltorg

    .section .rodata
message:
    .ascii "tls-conditional ok\n"
    .equ message_length, .-message
