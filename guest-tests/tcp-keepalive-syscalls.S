    .syntax unified
    .arm
    .section .text
    .global _start
    .type _start, %function

/* TCP keepalive tuning as libuv (Node's socket.setKeepAlive) sets it:
   SO_KEEPALIVE, TCP_KEEPIDLE, TCP_KEEPINTVL, TCP_KEEPCNT. QNX has only the
   idle time per socket; the interval and count are accepted when valid and
   read back as the system's values. Exit code = failed check. */
_start:
    mov r0, #2               @ AF_INET
    mov r1, #1               @ SOCK_STREAM
    mov r2, #0
    movw r7, #281            @ socket
    svc #0
    cmp r0, #0
    movmi r0, #1
    bmi exit_guest
    mov r8, r0

    mov r1, #1               @ SOL_SOCKET
    mov r2, #9               @ SO_KEEPALIVE
    ldr r3, =one
    bl set_option
    cmp r0, #0
    movne r0, #2
    bne exit_guest

    mov r1, #6               @ SOL_TCP
    mov r2, #4               @ TCP_KEEPIDLE
    ldr r3, =sixty
    bl set_option
    cmp r0, #0
    movne r0, #3
    bne exit_guest

    mov r1, #6
    mov r2, #5               @ TCP_KEEPINTVL
    ldr r3, =ten
    bl set_option
    cmp r0, #0
    movne r0, #4
    bne exit_guest

    mov r1, #6
    mov r2, #6               @ TCP_KEEPCNT
    ldr r3, =three
    bl set_option
    cmp r0, #0
    movne r0, #5
    bne exit_guest

    /* Out of Linux's ranges (interval 1..32767, count 1..127): EINVAL. */
    mov r1, #6
    mov r2, #5
    ldr r3, =zero
    bl set_option
    cmn r0, #22
    movne r0, #6
    bne exit_guest
    mov r1, #6
    mov r2, #6
    ldr r3, =two_hundred
    bl set_option
    cmn r0, #22
    movne r0, #7
    bne exit_guest

    /* Read back: positive values, length 4. */
    mov r2, #5
    bl get_tcp_option
    cmp r0, #0
    movne r0, #8
    bne exit_guest
    ldr r1, =value
    ldr r1, [r1]
    cmp r1, #0
    movle r0, #9
    ble exit_guest
    ldr r1, =value_length
    ldr r1, [r1]
    cmp r1, #4
    movne r0, #10
    bne exit_guest
    mov r2, #6
    bl get_tcp_option
    cmp r0, #0
    movne r0, #11
    bne exit_guest
    ldr r1, =value
    ldr r1, [r1]
    cmp r1, #0
    movle r0, #12
    ble exit_guest

    /* Not a TCP socket: an error, not a silent success. */
    mov r0, #1               @ AF_UNIX
    mov r1, #1
    mov r2, #0
    ldr r3, =pair_fds
    movw r7, #288            @ socketpair
    svc #0
    cmp r0, #0
    movne r0, #13
    bne exit_guest
    ldr r8, =pair_fds
    ldr r8, [r8]
    mov r1, #6
    mov r2, #5
    ldr r3, =ten
    bl set_option
    cmp r0, #0
    movge r0, #14
    bge exit_guest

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

/* setsockopt(r8, r1, r2, r3, 4) -> r0 */
set_option:
    push {r4, r7, lr}
    mov r0, r8
    mov r4, #4
    movw r7, #294
    svc #0
    pop {r4, r7, pc}

/* getsockopt(r8, SOL_TCP, r2, &value, &value_length = 4) -> r0 */
get_tcp_option:
    push {r4, r7, lr}
    ldr r4, =value_length
    mov r0, #4
    str r0, [r4]
    ldr r3, =value
    mov r0, #0
    str r0, [r3]
    mov r0, r8
    mov r1, #6
    movw r7, #295
    svc #0
    pop {r4, r7, pc}
    .size _start, .-_start
    .ltorg

    .section .rodata
one: .word 1
three: .word 3
ten: .word 10
sixty: .word 60
zero: .word 0
two_hundred: .word 200
message:
    .ascii "tcp-keepalive-syscalls ok\n"
    .equ message_length, .-message

    .section .data
value: .word 0
value_length: .word 0
pair_fds: .word 0, 0
