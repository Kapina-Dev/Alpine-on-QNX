    .syntax unified
    .arm
    .section .text
    .global _start
    .type _start, %function

/* madvise: MADV_DONTNEED zeroes private anonymous pages (V8 relies on it
   succeeding), keeps neighbours and shared memory intact, and leaves the
   page usable; hints succeed; bad arguments fail as on Linux. Exit code =
   failed check. Page size 4096. */
_start:
    /* Three private anonymous read-write pages, each filled with 0x11. */
    mov r0, #0
    mov r1, #0x3000
    mov r2, #3               @ PROT_READ | PROT_WRITE
    mov r3, #0x22            @ MAP_PRIVATE | MAP_ANONYMOUS
    mvn r4, #0
    mov r5, #0
    mov r7, #192             @ mmap2
    svc #0
    cmn r0, #4096
    movhi r0, #1
    bhi exit_guest
    mov r8, r0
    add r10, r8, #0x1000     @ page 1
    add r11, r8, #0x2000     @ page 2
    ldr r1, =0x11111111
    str r1, [r8]
    str r1, [r10]
    str r1, [r10, #0xffc]
    str r1, [r11]

    /* DONTNEED the middle page. */
    add r0, r8, #0x1000
    mov r1, #0x1000
    mov r2, #4               @ MADV_DONTNEED
    bl madvise
    cmp r0, #0
    movne r0, #2
    bne exit_guest
    ldr r1, [r10]
    cmp r1, #0
    movne r0, #3
    bne exit_guest
    ldr r1, [r10, #0xffc]
    cmp r1, #0
    movne r0, #4
    bne exit_guest
    ldr r2, =0x11111111
    ldr r1, [r8]
    cmp r1, r2
    movne r0, #5
    bne exit_guest
    ldr r1, [r11]
    cmp r1, r2
    movne r0, #6
    bne exit_guest
    /* Still read-write. */
    ldr r2, =0x33333333
    str r2, [r10]
    ldr r1, [r10]
    cmp r1, r2
    movne r0, #7
    bne exit_guest

    /* A read-only page reads zero after DONTNEED too. */
    mov r0, r8
    mov r1, #0x1000
    mov r2, #1               @ PROT_READ
    mov r7, #125             @ mprotect
    svc #0
    cmp r0, #0
    movne r0, #8
    bne exit_guest
    mov r0, r8
    mov r1, #0x1000
    mov r2, #4
    bl madvise
    cmp r0, #0
    movne r0, #9
    bne exit_guest
    ldr r1, [r8]
    cmp r1, #0
    movne r0, #10
    bne exit_guest

    /* Hints succeed and change nothing. */
    ldr r2, =0x33333333
    mov r4, #3               @ WILLNEED
    bl hint_keeps
    movne r0, #11
    bne exit_guest
    mov r4, #8               @ FREE
    bl hint_keeps
    movne r0, #12
    bne exit_guest
    mov r4, #10              @ DONTFORK
    bl hint_keeps
    movne r0, #13
    bne exit_guest

    /* Errors: unaligned start, unknown advice, a hole in the range. */
    add r0, r8, #4
    mov r1, #0x1000
    mov r2, #4
    bl madvise
    cmn r0, #22
    movne r0, #14
    bne exit_guest
    add r0, r8, #0x1000
    mov r1, #0x1000
    mov r2, #9               @ MADV_REMOVE: not supported
    bl madvise
    cmn r0, #22
    movne r0, #15
    bne exit_guest
    add r0, r8, #0x2000
    mov r1, #0x1000
    mov r7, #91              @ munmap the last page
    svc #0
    cmp r0, #0
    movne r0, #16
    bne exit_guest
    add r0, r8, #0x1000
    mov r1, #0x2000
    mov r2, #4
    bl madvise
    cmn r0, #12              @ ENOMEM
    movne r0, #17
    bne exit_guest
    /* Length 0 succeeds. */
    mov r0, r8
    mov r1, #0
    mov r2, #4
    bl madvise
    cmp r0, #0
    movne r0, #18
    bne exit_guest

    /* Shared anonymous memory keeps its data. */
    mov r0, #0
    mov r1, #0x1000
    mov r2, #3
    mov r3, #0x21            @ MAP_SHARED | MAP_ANONYMOUS
    mvn r4, #0
    mov r5, #0
    mov r7, #192
    svc #0
    cmn r0, #4096
    movhi r0, #19
    bhi exit_guest
    mov r9, r0
    ldr r2, =0x22222222
    str r2, [r9]
    mov r0, r9
    mov r1, #0x1000
    mov r2, #4
    bl madvise
    cmp r0, #0
    movne r0, #20
    bne exit_guest
    ldr r1, [r9]
    ldr r2, =0x22222222
    cmp r1, r2
    movne r0, #21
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

/* madvise(r0, r1, r2) -> r0 */
madvise:
    push {r7, lr}
    mov r7, #220
    svc #0
    pop {r7, pc}

/* madvise(r8 + 0x1000, 0x1000, r4) == 0 and the word there still r2:
   Z set when both hold. */
hint_keeps:
    push {r2, r4, r7, lr}
    add r0, r8, #0x1000
    mov r1, #0x1000
    mov r2, r4
    mov r7, #220
    svc #0
    pop {r2, r4, r7, lr}
    cmp r0, #0
    bxne lr
    ldr r1, [r10]
    cmp r1, r2
    bx lr
    .size _start, .-_start
    .ltorg

    .section .rodata
message:
    .ascii "madvise-syscalls ok\n"
    .equ message_length, .-message
