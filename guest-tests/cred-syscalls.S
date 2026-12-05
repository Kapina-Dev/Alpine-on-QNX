    .syntax unified
    .arm
    .section .text
    .global _start
    .type _start, %function

/*
 * Guest credentials (Phase 6 part 3): the start state is root; the id
 * calls, setgroups, setfsuid and capget follow Linux.  The exit status is
 * the number of the first failing check (10..18), 0 when all pass.
 */
    .macro sys nr
    movw r7, #\nr
    svc #0
    .endm
    .macro want value, fail
    ldr r1, =\value
    cmp r0, r1
    bne \fail
    .endm

_start:
    /* 10: all four plain id calls read 0 */
    sys 199
    want 0, f10
    sys 200
    want 0, f10
    sys 201
    want 0, f10
    sys 202
    want 0, f10

    /* 18: root capget v3: eff_lo,prm_lo,inh_lo,eff_hi,prm_hi,inh_hi */
    ldr r0, =header
    ldr r1, =rootdata
    sys 184
    want 0, f18
    ldr r4, =rootdata
    ldr r5, =expect
    mov r6, #6
2:  ldr r1, [r4], #4
    ldr r2, [r5], #4
    cmp r1, r2
    bne f18
    subs r6, r6, #1
    bne 2b

    /* 11: getresuid32 writes 0,0,0 over a poisoned buffer */
    ldr r4, =buf
    ldr r1, =0x55555555
    str r1, [r4]
    str r1, [r4, #4]
    str r1, [r4, #8]
    mov r0, r4
    add r1, r4, #4
    add r2, r4, #8
    sys 209
    want 0, f11
    ldr r1, [r4]
    cmp r1, #0
    bne f11
    ldr r1, [r4, #4]
    cmp r1, #0
    bne f11
    ldr r1, [r4, #8]
    cmp r1, #0
    bne f11

    /* 12: setgroups32 of two, getgroups32 counts 2, a too-small list is EINVAL */
    mov r0, #2
    ldr r1, =groups
    sys 206
    want 0, f12
    mov r0, #0
    mov r1, #0
    sys 205
    want 2, f12
    mov r0, #1
    mov r1, r4
    sys 205
    want -22, f12

    /* 13: setresgid32 to 10002, then getegid32 reads it */
    ldr r0, =10002
    mov r1, r0
    mov r2, r0
    sys 210
    want 0, f13
    sys 202
    want 10002, f13

    /* 14: setresuid32 to 10001, then getuid32 reads it */
    ldr r0, =10001
    mov r1, r0
    mov r2, r0
    sys 208
    want 0, f14
    sys 199
    want 10001, f14

    /* 15: unprivileged setuid32(0) is EPERM */
    mov r0, #0
    sys 213
    want -1, f15

    /* 16: setfsuid32(0) is refused and returns the old fsuid, twice */
    mov r0, #0
    sys 215
    want 10001, f16
    mov r0, #0
    sys 215
    want 10001, f16

    /* 17: capget v3 for this process: all six words zero after the drop */
    ldr r0, =header
    ldr r1, =data
    sys 184
    want 0, f17
    ldr r4, =data
    mov r5, #6
1:  ldr r1, [r4], #4
    cmp r1, #0
    bne f17
    subs r5, r5, #1
    bne 1b

    mov r0, #0
    b done
f10: mov r0, #10
    b done
f11: mov r0, #11
    b done
f12: mov r0, #12
    b done
f13: mov r0, #13
    b done
f14: mov r0, #14
    b done
f15: mov r0, #15
    b done
f16: mov r0, #16
    b done
f17: mov r0, #17
    b done
f18: mov r0, #18
done:
    sys 248
    .ltorg

    .section .data
    .align 2
buf:    .word 0, 0, 0
groups: .word 3003, 3004
header: .word 0x20080522, 0
rootdata: .word 0x55555555, 0x55555555, 0x55555555
        .word 0x55555555, 0x55555555, 0x55555555
expect: .word 0xffffffff, 0xffffffff, 0, 0x1ff, 0x1ff, 0
data:   .word 0x55555555, 0x55555555, 0x55555555
        .word 0x55555555, 0x55555555, 0x55555555
