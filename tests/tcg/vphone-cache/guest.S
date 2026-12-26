.global _start
_start:
    mov x20, #0x9000000
    mov x21, #0x44000000
    mov x22, #SEED
    mov x23, #PASSES
    mov w0, #'S'
    str w0, [x20]
    bl run
    mov w0, #'W'
    str w0, [x20]
    cbz x23, 2f
1:
    bl run
    subs x23, x23, #1
    b.ne 1b
2:
    mov w0, #'D'
    str w0, [x20]
    bl patchable
    cmp w0, #1
    b.ne fail
    adr x1, patchable
    ldr w2, replacement
    str w2, [x1]
    dc cvau, x1
    dsb ish
    ic ivau, x1
    dsb ish
    isb
    bl patchable
    cmp w0, #2
    b.ne fail
    mov x2, #16
3:
    ror x22, x22, #60
    and w0, w22, #15
    add w0, w0, #'a'
    str w0, [x20]
    subs x2, x2, #1
    b.ne 3b
    mov w0, #10
    str w0, [x20]
.if HOLD
4:
    wfi
    b 4b
.endif
    b done
fail:
    mov w0, #'!'
    str w0, [x20]
done:
    mov x0, #0x8
    movk x0, #0x8400, lsl #16
    hvc #0
    b fail
.balign 4096
patchable:
    mov w0, #1
    ret
replacement:
    mov w0, #2
.balign 4096
run:
    .set i, 0
    .rept BLOCKS
    add x22, x22, #((i * 23 + SEED) & 4095)
    eor x22, x22, x22, lsl #9
    ror x22, x22, #7
    str x22, [x21, #((i * 8) & 0x7ff8)]
    ldr x22, [x21, #((i * 8) & 0x7ff8)]
    add x22, x22, #((i + DELTA) & 4095)
    b 1f
1:
    .set i, i+1
    .endr
    ret
