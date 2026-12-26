.global _start
_start:
    adr x0, vectors
    msr vbar_el1, x0
    isb
    mov x0, #0x44000000
    add x0, x0, #13
    mov x1, #0
    b 1f
    .rept 64
1:
    adr x4, 2f
2:
    ldxr x5, [x0]
    b 1f
    .endr
1:
    cmp x1, #64
    b.ne fail
    mov w0, #'Y'
    b done
fail:
    mov w0, #'N'
done:
    mov x1, #0x9000000
    str w0, [x1]
    mov x0, #8
    movk x0, #0x8400, lsl #16
    hvc #0

.balign 2048
vectors:
    b fault
    .org vectors + 0x200
fault:
    mrs x10, elr_el1
    cmp x10, x4
    b.ne fail
    mrs x10, esr_el1
    ubfx x10, x10, #26, #6
    cmp x10, #0x25
    b.ne fail
    add x4, x4, #4
    msr elr_el1, x4
    add x1, x1, #1
    eret
