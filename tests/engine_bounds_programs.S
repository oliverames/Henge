// Guest code at the edges of what the engine takes, run through the JIT only (it needs EL1).
// The vector table records ESR, FAR, ELR in x20..x22, counts exceptions in x24 and data
// aborts whose FAR is x9 in x11, ORs what ESR differs from an undefined instruction's by into
// x12, and resumes at x27, or after the instruction when that is 0.
#include "harness.h"

    .arch armv8.4-a+fp16+fp16fml+sha3+crypto
    .text
    .p2align 14
    .globl _bounds_programs_begin
    .globl _bounds_programs_finish
_bounds_programs_begin:

    .p2align 11
vectors:
    .rept 16
    .p2align 7
    b exc_common
    .endr

exc_common:
    mrs x20, esr_el1
    mrs x21, far_el1
    mrs x22, elr_el1
    add x24, x24, #1
    lsr x26, x20, #26
    cmp x26, #0x25
    b.ne 1f
    cmp x21, x9
    cinc x11, x11, eq
1:  mov x26, #0x02000000
    eor x26, x26, x20
    orr x12, x12, x26
    add x26, x22, #4
    cmp x27, #0
    csel x26, x26, x27, eq
    msr elr_el1, x26
    eret

.macro SETUP
    mov x24, #0
    mov x11, #0
    mov x12, #0
    mov x27, #0
    adr x26, vectors
    msr vbar_el1, x26
.endm

// Every kind of TLB check, at an address no memory has (x9).
PROGRAM p_unmapped
    SETUP
    ldr x0, [x9]
    str xzr, [x9]
    ldar w0, [x9]
    ldxr x0, [x9]
    ldp q0, q1, [x9]
    dc zva, x9
END p_unmapped

PROGRAM p_ret
    SETUP
    adr x27, 1f
    mov x30, x9
    ret
1:
END p_ret

PROGRAM p_br
    SETUP
    adr x27, 1f
    br x9
1:
END p_br

// At EL0: an indirect call, whose target the branch cache keeps.
PROGRAM p_calls
    adr x10, 2f
    mov x11, #3
1:  blr x10
    subs x11, x11, #1
    b.ne 1b
    b 3f
2:  ret
3:
END p_calls

// Words that are unallocated, or belong to features the ID registers do not have.
PROGRAM p_undefined
    SETUP
    .globl _undefined_words
    .globl _undefined_words_end
_undefined_words:
    .inst 0x91c40380    // umax x0, x28, #0
    .inst 0x91c4001c    // umax x28, x0, #0
    .inst 0x9181039c    // addg x28, x28, #16, #0
    .inst 0x91800000    // addg x0, x0, #0, #0
    .inst 0x9a01201c    // addpt x28, x0, x1
    .inst 0x12400000    // and w0, w0 with a 64-bit immediate
    .inst 0x32800000    // move wide, opc 1
    .inst 0x13400000    // sbfm w0 with N set
    .inst 0x0b20f400    // add (extended register) with a shift of 5
    .inst 0x0bc00000    // add with ROR
    .inst 0x9ac01800    // no such 2-source operation
    .inst 0x6e40fc00    // bfdot v0.4s, v0.8h, v0.8h
    .inst 0x4e80a400    // smmla v0.4s, v0.16b, v0.16b
    .inst 0xce60c000    // sm3partw1 v0.4s, v0.4s, v0.4s
    .inst 0xcec08400    // sm4e v0.4s, v0.4s
    .inst 0x1e634000    // bfcvt h0, s0
    .inst 0x1ea02800    // fadd, floating-point type 2
    .inst 0xd503301f    // barrier space, op2 0
    .inst 0xd5033e3f    // dsb synxs
    .inst 0xd50331ff    // sb with a CRm
    .inst 0xd503101f    // wfet xzr
    .inst 0x88a00041    // cas w0, w1, [x2] with bits 14..10 clear
    .inst 0x08200082    // casp w0, w1, w2, w3, [x4] with bits 14..10 clear
_undefined_words_end:
END p_undefined

// And words that must go on being copied.
    .globl _copied_words
    .globl _copied_words_end
_copied_words:
    setf8 w1
    rmif x1, #3, #5
    crc32cx w0, w1, x2
    and x0, x1, #0x5555555555555555
    fcadd v0.4s, v1.4s, v2.4s, #90
    fcmla v0.2d, v1.2d, v2.2d, #270
    sqrdmlah v0.4s, v1.4s, v2.4s
    udot v0.4s, v1.16b, v2.4b[1]
    fmlal v0.4s, v1.4h, v2.4h
    eor3 v0.16b, v1.16b, v2.16b, v3.16b
    aese v0.16b, v1.16b
    sha256h q0, q1, v2.4s
    pmull v0.1q, v1.1d, v2.1d
    fjcvtzs w0, d1
    fcvtzs v0.4s, v1.4s
    movi v0.2d, #0xff00ff00ff00ff00
    tbl v0.16b, {v1.16b}, v2.16b
    fmul v0.8h, v1.8h, v2.h[7]
_copied_words_end:

// FPCR's trap enables (bits 8..12 and 15) read as zero; the other bits stay.
PROGRAM p_fpcr
    mrs x2, fpcr            // what the run began with
    mov x1, #0x9f00
    msr fpcr, x1
    mrs x3, fpcr
    mov x18, #0x9f00
    movk x18, #0x0100, lsl #16
    msr fpcr, x18
    mrs x4, fpcr
    mov x7, #0x9f00
    msr fpcr, x7
    mrs x7, fpcr
    msr fpcr, xzr
END p_fpcr

PROGRAM p_divide
    mov x1, #0x9f00
    msr fpcr, x1
    fmov d1, #1.0
    movi d2, #0
    fdiv d0, d1, d2
    fmov x8, d0
    msr fpcr, xzr
END p_divide

// A whole page, so that it gets a TLB entry and its blocks go in the branch cache.
    .p2align 14
_bounds_programs_finish:
