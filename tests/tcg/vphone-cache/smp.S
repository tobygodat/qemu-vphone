.global _start
_start:
    mov x21, #0x44000000
    mov x0, #3
    movk x0, #0xc400, lsl #16
    mov x1, #1
    adr x2, secondary
    mov x3, #0
    hvc #0
    cbnz x0, fail
    mov w2, #1
    stlr w2, [x21]
    bl work
    add x21, x21, #8
1:
    ldar x2, [x21]
    cbz x2, 1b
    cmp x2, x9
    b.ne fail
    bl caller
    cmp w0, #7
    b.ne fail
    adr x1, callee
    ldr w2, newcode
    str w2, [x1]
    dc cvau, x1
    dsb ish
    ic ivau, x1
    dsb ish
    isb
    bl caller
    cmp w0, #9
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
secondary:
    mov x21, #0x44000000
1:
    ldar w2, [x21]
    cbz w2, 1b
    bl work
    add x21, x21, #8
    stlr x9, [x21]
2:
    wfi
    b 2b
.balign 4096
caller:
    b callee
callee:
    mov w0, #7
    ret
newcode:
    mov w0, #9
.balign 4096
work:
    mov x9, #0x811
    mov w10, #3
1:
    .rept 8192
        add x9, x9, #37
        eor x9, x9, x9, lsl #9
        ror x9, x9, #7
        b 2f
2:
    .endr
    subs w10, w10, #1
    b.ne 1b
    ret
