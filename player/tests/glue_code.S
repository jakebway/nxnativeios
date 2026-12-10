// Code the test copies into read-write (not executable) memory, as a plugin writes it: f(x, table) = ((x + 1) * 3 + 7) * 2, through a native call that calls back into it
#ifdef __APPLE__
#define S(x) _##x
    .const
#else
#define S(x) x
    .section .rodata
#endif
    .globl S(code_begin), S(code_g), S(code_end)
    .p2align 4
S(code_begin):
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x1, [sp, #16]
    ldr x16, [x1]
    blr x16
    add x0, x0, #7
    bl 1f
    ldp x29, x30, [sp], #32
    ret
1:  scvtf d0, x0
    fadd d0, d0, d0
    fcvtzs x0, d0
    ret
S(code_g):
    add x0, x0, #1
    ret
S(code_end):
