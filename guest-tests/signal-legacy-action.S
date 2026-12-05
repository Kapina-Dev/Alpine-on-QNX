    .syntax unified
    .arm
    .section .text
    .global _start
    .type _start, %function

/* The legacy sigaction call (67), which Android 6's 32-bit bionic uses
   for sigaction(): struct old_sigaction is handler, a one-word mask,
   flags, restorer.  Exit codes name the failing check; 0 is success. */

_start:
    /* 10: install a SIGUSR1 handler (mask SIGUSR2, no flags) */
    mov r0, #10
    ldr r1, =usr1_action
    mov r2, #0
    mov r7, #67
    svc #0
    cmp r0, #0
    bne fail10

    /* 11: query through 67 gives handler, mask, flags back */
    mov r0, #10
    mov r1, #0
    ldr r2, =old
    mov r7, #67
    svc #0
    cmp r0, #0
    bne fail11
    ldr r1, =old
    ldr r0, [r1]
    ldr r2, =usr1_handler
    cmp r0, r2
    bne fail11
    ldr r0, [r1, #4]
    cmp r0, #0x800
    bne fail11
    ldr r0, [r1, #8]
    cmp r0, #0
    bne fail11

    /* 12: rt_sigaction sees the same action, upper mask word 0 */
    mov r0, #10
    mov r1, #0
    ldr r2, =rt_old
    mov r3, #8
    mov r7, #174
    svc #0
    cmp r0, #0
    bne fail12
    ldr r1, =rt_old
    ldr r0, [r1]
    ldr r2, =usr1_handler
    cmp r0, r2
    bne fail12
    ldr r0, [r1, #12]
    cmp r0, #0x800
    bne fail12
    ldr r0, [r1, #16]
    cmp r0, #0
    bne fail12

    /* 13: the handler runs (plain frame) and returns */
    mov r7, #20
    svc #0
    mov r1, #10
    mov r7, #37
    svc #0
    cmp r0, #0
    bne fail13
    ldr r1, =usr1_count
    ldr r0, [r1]
    cmp r0, #1
    bne fail13

    /* 14: SIGKILL can't be set and the old action isn't written; 0 and
       65 are invalid */
    ldr r1, =old
    mov r0, #0xff
    str r0, [r1]
    mov r0, #9
    ldr r1, =ign_action
    ldr r2, =old
    mov r7, #67
    svc #0
    cmn r0, #22
    bne fail14
    ldr r1, =old
    ldr r0, [r1]
    cmp r0, #0xff
    bne fail14
    mov r0, #0
    mov r1, #0
    ldr r2, =old
    mov r7, #67
    svc #0
    cmn r0, #22
    bne fail14
    mov r0, #65
    mov r1, #0
    ldr r2, =old
    mov r7, #67
    svc #0
    cmn r0, #22
    bne fail14

    /* 15: set SIG_IGN and read the old action in one call; the signal
       is then ignored */
    mov r0, #10
    ldr r1, =ign_action
    ldr r2, =old
    mov r7, #67
    svc #0
    cmp r0, #0
    bne fail15
    ldr r1, =old
    ldr r0, [r1]
    ldr r2, =usr1_handler
    cmp r0, r2
    bne fail15
    mov r7, #20
    svc #0
    mov r1, #10
    mov r7, #37
    svc #0
    cmp r0, #0
    bne fail15
    ldr r1, =usr1_count
    ldr r0, [r1]
    cmp r0, #1
    bne fail15

    /* 16: an action set through rt_sigaction reads back through 67 with
       only the lower mask word */
    mov r0, #12
    ldr r1, =rt_action
    mov r2, #0
    mov r3, #8
    mov r7, #174
    svc #0
    cmp r0, #0
    bne fail16
    mov r0, #12
    mov r1, #0
    ldr r2, =old
    mov r7, #67
    svc #0
    cmp r0, #0
    bne fail16
    ldr r1, =old
    ldr r0, [r1]
    cmp r0, #1
    bne fail16
    ldr r0, [r1, #4]
    cmp r0, #0x200
    bne fail16
    ldr r0, [r1, #8]
    cmp r0, #0x10000000
    bne fail16

    mov r0, #0
    b done
fail10: mov r0, #10
    b done
fail11: mov r0, #11
    b done
fail12: mov r0, #12
    b done
fail13: mov r0, #13
    b done
fail14: mov r0, #14
    b done
fail15: mov r0, #15
    b done
fail16: mov r0, #16
done:
    mov r7, #1
    svc #0

usr1_handler:
    ldr r1, =usr1_count
    ldr r0, [r1]
    add r0, r0, #1
    str r0, [r1]
    bx lr

    .section .data
    .align 3
/* old_sigaction: handler, mask, flags, restorer */
usr1_action: .word usr1_handler, 0x800, 0, 0
ign_action: .word 1, 0, 0, 0
/* rt sigaction: handler, flags, restorer, mask[2] */
rt_action: .word 1, 0x10000000, 0, 0x200, 0x4
usr1_count: .word 0
old: .word 0, 0, 0, 0
rt_old: .word 0, 0, 0, 0, 0
