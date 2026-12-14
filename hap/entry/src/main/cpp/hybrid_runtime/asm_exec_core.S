/* SPDX-License-Identifier: MIT */
/* Phase 2: Pre-Signed Hand-Written ARM64 Assembly Fast Execution Core (T0 Engine).
 *
 * Physical Register Allocation (preserved across entire dispatch loop):
 *   x19 : uint64_t* reg        (reg[0..30]=X0..X30, [31]=SP, [32]=0(XZR), [33]=sink)
 *   x20 : const IrInsn* ins    (current 16-byte IrInsn pointer)
 *   x21 : void* dispatch_base  (64-byte stride svbox_asm_dispatch_table)
 *   x22 : uint64_t pageBase    (current 4 KiB page VA)
 *   x23 : const IrInsn* pageIr (base of current page's IrInsn[1025])
 *   x24 : uint64_t nzcv        (live Guest NZCV flags in bits 31:28)
 *   x25 : IrFaultCursor*       (exact guest faulting PC cursor: curIns at +16)
 *   x26 : AsmExecCtx* ctx      (C++ execution context)
 *   x27 : uint32_t branchTicks (starts at -32 on SIGSEGV entry, 0x40000000 on tramp entry)
 *   x28 : uint8_t* vregs       (&cpu->v[0][0], 16 bytes per V0..V31)
 *   x18 : NEVER TOUCHED (Android ShadowCallStack register)
 *   x0..x17, q0..q7 : Free scratch registers inside every handler
 */

.text

/* ==========================================================================
 * Dispatch & Helper Macros
 * ========================================================================== */
.set _asm_op_idx, 0

.macro BEGIN_OP name
.L_op_\name:
99:
.endm

.macro END_OP
    .space 64 - (. - 99b), 0
    .set _asm_op_idx, _asm_op_idx + 1
.endm

.macro DISPATCH_NEXT
    ldrh    w16, [x20, #16]!
    add     x16, x21, x16, lsl #6
    br      x16
.endm

.macro DISPATCH_SKIP2
    ldrh    w16, [x20, #32]!
    add     x16, x21, x16, lsl #6
    br      x16
.endm

.macro DISPATCH_SKIP3
    ldrh    w16, [x20, #48]!
    add     x16, x21, x16, lsl #6
    br      x16
.endm

.macro FAULT_MARK
    str     x20, [x25, #16]
.endm

/* Flush exact Layer A instruction count for the sequential run [layerAStartIns..x20)
 * using scratch x14, x15. Zero instructions added to hot DISPATCH_NEXT path! */
.macro FLUSH_LAYERA extra
    ldr     x14, [x26, #120]
    cbz     x14, 71f
    cmp     x20, x14
    b.lo    72f
    sub     x14, x20, x14
    ldr     x15, [x26, #128]
    lsr     x14, x14, #4
    .if \extra
    add     x14, x14, #\extra
    .endif
    add     x15, x15, x14
    str     x15, [x26, #128]
72:
    str     xzr, [x26, #120]
71:
.endm

/* ==========================================================================
 * Entry point: extern "C" int svbox_asm_exec_run(AsmExecCtx* ctx)
 * ========================================================================== */
.align 4
.global svbox_asm_exec_run
.hidden svbox_asm_exec_run
.type svbox_asm_exec_run, %function

svbox_asm_exec_run:
    stp     x29, x30, [sp, #-160]!
    mov     x29, sp
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    stp     x23, x24, [sp, #48]
    stp     x25, x26, [sp, #64]
    stp     x27, x28, [sp, #80]
    stp     d8,  d9,  [sp, #96]
    stp     d10, d11, [sp, #112]
    stp     d12, d13, [sp, #128]
    stp     d14, d15, [sp, #144]

    mov     x26, x0                 /* ctx */
    str     xzr, [x26, #120]        /* layerAStartIns = 0 */
    ldr     x19, [x26, #0]          /* reg[34] */
    ldr     x24, [x26, #16]         /* nzcv */
    ldr     x28, [x26, #32]         /* vregs */
    ldr     x25, [x26, #40]         /* faultCur */
    ldr     w27, [x26, #104]        /* branchTicks */
    adrp    x21, svbox_asm_dispatch_table
    add     x21, x21, :lo12:svbox_asm_dispatch_table
    ldr     x10, [x26, #8]          /* initial curPc */
    b       .Lasm_slow_retarget

/* Shared fast same-page branch target (target PC in x10) */
.align 4
.Lasm_branch_x10:
    FLUSH_LAYERA 1
    eor     x14, x10, x22
    cmp     x14, #4096
    b.hs    .Lasm_slow_retarget
    adds    w27, w27, #1
    b.eq    .Lasm_unblock_and_branch
    add     x20, x23, x14, lsl #2
    str     x20, [x26, #120]
    ldrh    w16, [x20]
    add     x16, x21, x16, lsl #6
    br      x16

.Lasm_unblock_and_branch:
    mov     w27, #0x40000000
    str     x10, [x26, #8]
    str     w27, [x26, #104]
    mov     x0, x26
    bl      svbox_hr_asm_unblock_sigs
    ldr     x10, [x26, #8]
    eor     x14, x10, x22
    add     x20, x23, x14, lsl #2
    str     x20, [x26, #120]
    ldrh    w16, [x20]
    add     x16, x21, x16, lsl #6
    br      x16

/* Page-end sentinel retarget (do not count PAGE_END sentinel as a Layer A instruction) */
.align 4
.Lasm_page_end_retarget:
    FLUSH_LAYERA 0
    add     x10, x22, #4096
    b       .Lasm_slow_retarget

/* Shared slow retarget: target PC in x10 -> calls svbox_hr_asm_retarget(ctx) */
.align 4
.Lasm_slow_retarget:
    FLUSH_LAYERA 1
    str     xzr, [x25, #16]         /* faultCur->curIns = nullptr */
    str     x10, [x26, #8]          /* ctx->curPc = x10 */
    str     x24, [x26, #16]         /* ctx->nzcv = x24 */
    str     w27, [x26, #104]        /* ctx->branchTicks */
    mov     x0, x26
    bl      svbox_hr_asm_retarget
    cbnz    w0, .Lasm_exit
    ldr     x10, [x26, #8]          /* updated curPc */
    ldr     x24, [x26, #16]         /* updated nzcv */
    ldr     x22, [x26, #48]         /* pageBase */
    ldr     x23, [x26, #56]         /* pageIr */
    ldr     w27, [x26, #104]        /* branchTicks */
    and     x14, x10, #4095
    add     x20, x23, x14, lsl #2
    str     x20, [x26, #120]
    ldrh    w16, [x20]
    add     x16, x21, x16, lsl #6
    br      x16

.Lasm_exit:
    /* Return ctx->exitCode in w0 */
    str     xzr, [x25, #16]
    ldr     w0, [x26, #108]
    ldp     d14, d15, [sp, #144]
    ldp     d12, d13, [sp, #128]
    ldp     d10, d11, [sp, #112]
    ldp     d8,  d9,  [sp, #96]
    ldp     x27, x28, [sp, #80]
    ldp     x25, x26, [sp, #64]
    ldp     x23, x24, [sp, #48]
    ldp     x21, x22, [sp, #32]
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #160
    ret

/* Shared hardware condition branch helper:
 *   PSTATE NZCV already set!
 *   w15 = cond (0..15), x10 = targetPc, x13 = fallthrough stride (16 or 32) */
.align 4
.Lasm_cond_dispatch:
    adr     x14, .L_cond_tbl
    add     x14, x14, x15, lsl #3
    br      x14
.align 3
.L_cond_tbl:
    b.eq    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.ne    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.hs    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.lo    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.mi    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.pl    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.vs    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.vc    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.hi    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.ls    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.ge    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.lt    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.gt    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b.le    .Lasm_branch_x10
    b       .Lasm_cond_fall
    b       .Lasm_branch_x10
    nop
    b       .Lasm_branch_x10
    nop

.Lasm_cond_fall:
    add     x20, x20, x13
    ldrh    w16, [x20]
    add     x16, x21, x16, lsl #6
    br      x16

/* Shared CSEL/CSINC/CSINV/CSNEG condition evaluator:
 *   x11 = rn_val, x12 = rm_val (already transformed for inc/inv/neg),
 *   w9 = rd, w15 = cond, w8 = is64 (0 or 1). Preserves PSTATE from msr nzcv, x24! */
.align 4
.Lasm_csel_common:
    msr     nzcv, x24
    adr     x14, .L_csel_tbl
    add     x14, x14, x15, lsl #3
    br      x14
.align 3
.L_csel_tbl:
    csel    x11, x11, x12, eq
    b       .L_csel_store
    csel    x11, x11, x12, ne
    b       .L_csel_store
    csel    x11, x11, x12, hs
    b       .L_csel_store
    csel    x11, x11, x12, lo
    b       .L_csel_store
    csel    x11, x11, x12, mi
    b       .L_csel_store
    csel    x11, x11, x12, pl
    b       .L_csel_store
    csel    x11, x11, x12, vs
    b       .L_csel_store
    csel    x11, x11, x12, vc
    b       .L_csel_store
    csel    x11, x11, x12, hi
    b       .L_csel_store
    csel    x11, x11, x12, ls
    b       .L_csel_store
    csel    x11, x11, x12, ge
    b       .L_csel_store
    csel    x11, x11, x12, lt
    b       .L_csel_store
    csel    x11, x11, x12, gt
    b       .L_csel_store
    csel    x11, x11, x12, le
    b       .L_csel_store
    b       .L_csel_store
    nop
    b       .L_csel_store
    nop
.L_csel_store:
    cbnz    w8, 1f
    mov     w11, w11
1:
    str     x11, [x19, x9, lsl #3]
    DISPATCH_NEXT

/* ==========================================================================
 * 64-Byte-Stride Fixed Dispatch Table (EXACT 1-to-1 with enum IrOp!)
 * ========================================================================== */
.align 12
.global svbox_asm_dispatch_table
.hidden svbox_asm_dispatch_table
svbox_asm_dispatch_table:

/* 0: IR_FALLBACK */
BEGIN_OP FALLBACK
    b       .L_slow_FALLBACK
END_OP

/* 1: IR_PAGE_END */
BEGIN_OP PAGE_END
    b       .Lasm_page_end_retarget
END_OP

/* 2: IR_NOP */
BEGIN_OP NOP
    DISPATCH_NEXT
END_OP

/* 3: IR_B */
BEGIN_OP B
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
END_OP

/* 4: IR_BL */
BEGIN_OP BL
    sub     x11, x20, x23
    add     x11, x22, x11, lsr #2
    add     x11, x11, #4
    str     x11, [x19, #240]        /* reg[30] = LR */
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
END_OP

/* 5: IR_BCOND */
BEGIN_OP BCOND
    ldrb    w15, [x20, #4]          /* rm = cond */
    ldr     x10, [x20, #8]          /* targetPc */
    mov     x13, #16
    msr     nzcv, x24
    b       .Lasm_cond_dispatch
END_OP

/* 6: IR_CBZ64 */
BEGIN_OP CBZ64
    ldrb    w9, [x20, #2]
    ldr     x11, [x19, x9, lsl #3]
    cbnz    x11, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_NEXT
END_OP

/* 7: IR_CBNZ64 */
BEGIN_OP CBNZ64
    ldrb    w9, [x20, #2]
    ldr     x11, [x19, x9, lsl #3]
    cbz     x11, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_NEXT
END_OP

/* 8: IR_CBZ32 */
BEGIN_OP CBZ32
    ldrb    w9, [x20, #2]
    ldr     x11, [x19, x9, lsl #3]
    cbnz    w11, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_NEXT
END_OP

/* 9: IR_CBNZ32 */
BEGIN_OP CBNZ32
    ldrb    w9, [x20, #2]
    ldr     x11, [x19, x9, lsl #3]
    cbz     w11, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_NEXT
END_OP

/* 10: IR_TBZ */
BEGIN_OP TBZ
    ldrb    w9, [x20, #2]
    ldrb    w12, [x20, #5]          /* aux = bit */
    ldr     x11, [x19, x9, lsl #3]
    lsr     x11, x11, x12
    tbnz    x11, #0, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_NEXT
END_OP

/* 11: IR_TBNZ */
BEGIN_OP TBNZ
    ldrb    w9, [x20, #2]
    ldrb    w12, [x20, #5]
    ldr     x11, [x19, x9, lsl #3]
    lsr     x11, x11, x12
    tbz     x11, #0, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_NEXT
END_OP

/* 12: IR_BR */
BEGIN_OP BR
    ldrb    w9, [x20, #3]           /* rn */
    ldr     x10, [x19, x9, lsl #3]
    b       .Lasm_branch_x10
END_OP

/* 13: IR_BLR */
BEGIN_OP BLR
    ldrb    w9, [x20, #3]           /* rn */
    ldr     x10, [x19, x9, lsl #3]  /* read target BEFORE writing LR (handles BLR x30!) */
    sub     x11, x20, x23
    add     x11, x22, x11, lsr #2
    add     x11, x11, #4
    str     x11, [x19, #240]
    b       .Lasm_branch_x10
END_OP

/* 14: IR_RET */
BEGIN_OP RET
    ldrb    w9, [x20, #3]           /* rn (default 30) */
    ldr     x10, [x19, x9, lsl #3]
    b       .Lasm_branch_x10
END_OP

/* 15: IR_MOV_IMM64 */
BEGIN_OP MOV_IMM64
    ldrb    w9, [x20, #2]
    ldr     x11, [x20, #8]
    str     x11, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 16: IR_MOV_IMM64_SKIP2 (Fused ADRP + ADD) */
BEGIN_OP MOV_IMM64_SKIP2
    ldrb    w9, [x20, #2]
    ldr     x11, [x20, #8]
    str     x11, [x19, x9, lsl #3]
    DISPATCH_SKIP2
END_OP

/* 17: IR_MOVK64 */
BEGIN_OP MOVK64
    ldrb    w9, [x20, #2]
    ldrb    w12, [x20, #5]          /* aux = shift (0,16,32,48) */
    ldr     x13, [x20, #8]          /* imm16 << shift */
    ldr     x11, [x19, x9, lsl #3]
    mov     x14, #0xffff
    lsl     x14, x14, x12
    bic     x11, x11, x14
    orr     x11, x11, x13
    str     x11, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 18: IR_MOVK32 */
BEGIN_OP MOVK32
    ldrb    w9, [x20, #2]
    ldrb    w12, [x20, #5]
    ldr     w13, [x20, #8]
    ldr     x11, [x19, x9, lsl #3]
    mov     w14, #0xffff
    lsl     w14, w14, w12
    bic     w11, w11, w14
    orr     w11, w11, w13
    str     x11, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 19: IR_MOV_REG64 */
BEGIN_OP MOV_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #4]          /* rm */
    ldr     x11, [x19, x10, lsl #3]
    str     x11, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 20: IR_MOV_REG32 */
BEGIN_OP MOV_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #4]
    ldr     x11, [x19, x10, lsl #3]
    mov     w11, w11
    str     x11, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 21: IR_ADD_IMM64 */
BEGIN_OP ADD_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 22: IR_SUB_IMM64 */
BEGIN_OP SUB_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    sub     x12, x12, x11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 23: IR_ADDS_IMM64 */
BEGIN_OP ADDS_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    adds    x12, x12, x11
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 24: IR_SUBS_IMM64 */
BEGIN_OP SUBS_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    subs    x12, x12, x11
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 25: IR_ADD_IMM32 */
BEGIN_OP ADD_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     w11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     w12, w12, w11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 26: IR_SUB_IMM32 */
BEGIN_OP SUB_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     w11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    sub     w12, w12, w11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 27: IR_ADDS_IMM32 */
BEGIN_OP ADDS_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     w11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    adds    w12, w12, w11
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 28: IR_SUBS_IMM32 */
BEGIN_OP SUBS_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     w11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    subs    w12, w12, w11
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 29: IR_AND_IMM64 */
BEGIN_OP AND_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    and     x12, x12, x11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 30: IR_ORR_IMM64 */
BEGIN_OP ORR_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    orr     x12, x12, x11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 31: IR_EOR_IMM64 */
BEGIN_OP EOR_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    eor     x12, x12, x11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 32: IR_ANDS_IMM64 */
BEGIN_OP ANDS_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ands    x12, x12, x11
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 33: IR_AND_IMM32 */
BEGIN_OP AND_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     w11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    and     w12, w12, w11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 34: IR_ORR_IMM32 */
BEGIN_OP ORR_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     w11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    orr     w12, w12, w11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 35: IR_EOR_IMM32 */
BEGIN_OP EOR_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     w11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    eor     w12, w12, w11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 36: IR_ANDS_IMM32 */
BEGIN_OP ANDS_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     w11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ands    w12, w12, w11
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 37: IR_ADD_REG64 */
BEGIN_OP ADD_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    add     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 38: IR_SUB_REG64 */
BEGIN_OP SUB_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    sub     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 39: IR_ADDS_REG64 */
BEGIN_OP ADDS_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    adds    x12, x12, x13
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 40: IR_SUBS_REG64 */
BEGIN_OP SUBS_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    subs    x12, x12, x13
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 41..44: IR_ADD_SHREG64, IR_SUB_SHREG64, IR_ADDS_SHREG64, IR_SUBS_SHREG64 */
BEGIN_OP ADD_SHREG64
    mov     w8, #0
    b       .L_slow_SHREG64
END_OP

BEGIN_OP SUB_SHREG64
    mov     w8, #1
    b       .L_slow_SHREG64
END_OP

BEGIN_OP ADDS_SHREG64
    mov     w8, #2
    b       .L_slow_SHREG64
END_OP

BEGIN_OP SUBS_SHREG64
    mov     w8, #3
    b       .L_slow_SHREG64
END_OP

/* 45: IR_ADD_REG32 */
BEGIN_OP ADD_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    add     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 46: IR_SUB_REG32 */
BEGIN_OP SUB_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    sub     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 47: IR_ADDS_REG32 */
BEGIN_OP ADDS_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    adds    w12, w12, w13
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 48: IR_SUBS_REG32 */
BEGIN_OP SUBS_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    subs    w12, w12, w13
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 49..52: IR_ADD_EXT64, IR_SUB_EXT64, IR_ADDS_EXT64, IR_SUBS_EXT64 */
BEGIN_OP ADD_EXT64
    mov     w8, #0
    b       .L_slow_EXT64
END_OP

BEGIN_OP SUB_EXT64
    mov     w8, #1
    b       .L_slow_EXT64
END_OP

BEGIN_OP ADDS_EXT64
    mov     w8, #2
    b       .L_slow_EXT64
END_OP

BEGIN_OP SUBS_EXT64
    mov     w8, #3
    b       .L_slow_EXT64
END_OP

/* 53: IR_AND_REG64 */
BEGIN_OP AND_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    and     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 54: IR_ORR_REG64 */
BEGIN_OP ORR_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    orr     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 55: IR_EOR_REG64 */
BEGIN_OP EOR_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    eor     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 56: IR_ANDS_REG64 */
BEGIN_OP ANDS_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    ands    x12, x12, x13
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 57: IR_BIC_REG64 */
BEGIN_OP BIC_REG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    bic     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 58: IR_MVN_REG64 */
BEGIN_OP MVN_REG64
    ldrb    w9, [x20, #2]
    ldrb    w11, [x20, #4]
    ldr     x13, [x19, x11, lsl #3]
    mvn     x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 59: IR_AND_REG32 */
BEGIN_OP AND_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    and     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 60: IR_ORR_REG32 */
BEGIN_OP ORR_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    orr     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 61: IR_EOR_REG32 */
BEGIN_OP EOR_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    eor     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 62: IR_ANDS_REG32 */
BEGIN_OP ANDS_REG32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    ands    w12, w12, w13
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 63: IR_LSL_IMM64 */
BEGIN_OP LSL_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    lsl     x12, x12, x11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 64: IR_LSR_IMM64 */
BEGIN_OP LSR_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    lsr     x12, x12, x11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 65: IR_ASR_IMM64 */
BEGIN_OP ASR_IMM64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    asr     x12, x12, x11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 66: IR_UBFX64 */
BEGIN_OP UBFX64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]          /* immr */
    ldr     x13, [x20, #8]          /* mask */
    ldr     x12, [x19, x10, lsl #3]
    lsr     x12, x12, x11
    and     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 67: IR_SBFX64 */
BEGIN_OP SBFX64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]          /* lshift = 63 - imms */
    ldrb    w13, [x20, #4]          /* rshift = 63 - width */
    ldr     x12, [x19, x10, lsl #3]
    lsl     x12, x12, x11
    asr     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 68: IR_LSL_IMM32 */
BEGIN_OP LSL_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    lsl     w12, w12, w11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 69: IR_LSR_IMM32 */
BEGIN_OP LSR_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    lsr     w12, w12, w11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 70: IR_ASR_IMM32 */
BEGIN_OP ASR_IMM32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    asr     w12, w12, w11
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 71: IR_UBFX32 */
BEGIN_OP UBFX32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     w13, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    lsr     w12, w12, w11
    and     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 72: IR_SBFX32 */
BEGIN_OP SBFX32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldrb    w13, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    lsl     w12, w12, w11
    asr     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 73: IR_LSLV64 */
BEGIN_OP LSLV64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    lsl     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 74: IR_LSRV64 */
BEGIN_OP LSRV64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    lsr     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 75: IR_ASRV64 */
BEGIN_OP ASRV64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    asr     x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 76: IR_LSLV32 */
BEGIN_OP LSLV32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    lsl     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 77: IR_LSRV32 */
BEGIN_OP LSRV32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    lsr     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 78: IR_ASRV32 */
BEGIN_OP ASRV32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    asr     w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 79: IR_CSEL64 */
BEGIN_OP CSEL64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w13, [x20, #4]
    ldrb    w15, [x20, #5]
    ldr     x11, [x19, x10, lsl #3]
    ldr     x12, [x19, x13, lsl #3]
    mov     w8, #1
    b       .Lasm_csel_common
END_OP

/* 80: IR_CSINC64 */
BEGIN_OP CSINC64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w13, [x20, #4]
    ldrb    w15, [x20, #5]
    ldr     x11, [x19, x10, lsl #3]
    ldr     x12, [x19, x13, lsl #3]
    add     x12, x12, #1
    mov     w8, #1
    b       .Lasm_csel_common
END_OP

/* 81: IR_CSINV64 */
BEGIN_OP CSINV64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w13, [x20, #4]
    ldrb    w15, [x20, #5]
    ldr     x11, [x19, x10, lsl #3]
    ldr     x12, [x19, x13, lsl #3]
    mvn     x12, x12
    mov     w8, #1
    b       .Lasm_csel_common
END_OP

/* 82: IR_CSNEG64 */
BEGIN_OP CSNEG64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w13, [x20, #4]
    ldrb    w15, [x20, #5]
    ldr     x11, [x19, x10, lsl #3]
    ldr     x12, [x19, x13, lsl #3]
    neg     x12, x12
    mov     w8, #1
    b       .Lasm_csel_common
END_OP

/* 83: IR_CSEL32 */
BEGIN_OP CSEL32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w13, [x20, #4]
    ldrb    w15, [x20, #5]
    ldr     x11, [x19, x10, lsl #3]
    ldr     x12, [x19, x13, lsl #3]
    mov     w8, #0
    b       .Lasm_csel_common
END_OP

/* 84: IR_CSINC32 */
BEGIN_OP CSINC32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w13, [x20, #4]
    ldrb    w15, [x20, #5]
    ldr     x11, [x19, x10, lsl #3]
    ldr     x12, [x19, x13, lsl #3]
    add     w12, w12, #1
    mov     w8, #0
    b       .Lasm_csel_common
END_OP

/* 85: IR_MADD64 */
BEGIN_OP MADD64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]          /* ra */
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    ldr     x15, [x19, x12, lsl #3]
    madd    x13, x13, x14, x15
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 86: IR_MSUB64 */
BEGIN_OP MSUB64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    ldr     x15, [x19, x12, lsl #3]
    msub    x13, x13, x14, x15
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 87: IR_MADD32 */
BEGIN_OP MADD32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    ldr     x15, [x19, x12, lsl #3]
    madd    w13, w13, w14, w15
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 88: IR_MSUB32 */
BEGIN_OP MSUB32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    ldr     x15, [x19, x12, lsl #3]
    msub    w13, w13, w14, w15
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 89: IR_UDIV64 */
BEGIN_OP UDIV64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    udiv    x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 90: IR_SDIV64 */
BEGIN_OP SDIV64
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    sdiv    x12, x12, x13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 91: IR_UDIV32 */
BEGIN_OP UDIV32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    udiv    w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 92: IR_SDIV32 */
BEGIN_OP SDIV32
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x11, lsl #3]
    sdiv    w12, w12, w13
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 93: IR_LDR64_IMM */
BEGIN_OP LDR64_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 94: IR_STR64_IMM */
BEGIN_OP STR64_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x9, lsl #3]
    str     x13, [x12, x11]
    DISPATCH_NEXT
END_OP

/* 95: IR_LDR32_IMM */
BEGIN_OP LDR32_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     w12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 96: IR_STR32_IMM */
BEGIN_OP STR32_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x9, lsl #3]
    str     w13, [x12, x11]
    DISPATCH_NEXT
END_OP

/* 97: IR_LDRSW_IMM */
BEGIN_OP LDRSW_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldrsw   x12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 98: IR_LDR16_IMM */
BEGIN_OP LDR16_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldrh    w12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 99: IR_STR16_IMM */
BEGIN_OP STR16_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x9, lsl #3]
    strh    w13, [x12, x11]
    DISPATCH_NEXT
END_OP

/* 100: IR_LDRSH64_IMM */
BEGIN_OP LDRSH64_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldrsh   x12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 101: IR_LDRSH32_IMM */
BEGIN_OP LDRSH32_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldrsh   w12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 102: IR_LDR8_IMM */
BEGIN_OP LDR8_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldrb    w12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 103: IR_STR8_IMM */
BEGIN_OP STR8_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x9, lsl #3]
    strb    w13, [x12, x11]
    DISPATCH_NEXT
END_OP

/* 104: IR_LDRSB64_IMM */
BEGIN_OP LDRSB64_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldrsb   x12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 105: IR_LDRSB32_IMM */
BEGIN_OP LDRSB32_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldrsb   w12, [x12, x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 106: IR_LDR64_PRE */
BEGIN_OP LDR64_PRE
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    ldr     x13, [x12]
    str     x12, [x19, x10, lsl #3]
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 107: IR_LDR64_POST */
BEGIN_OP LDR64_POST
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x12]
    add     x12, x12, x11
    str     x12, [x19, x10, lsl #3]
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 108: IR_STR64_PRE */
BEGIN_OP STR64_PRE
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x9, lsl #3]
    add     x12, x12, x11
    str     x13, [x12]
    str     x12, [x19, x10, lsl #3]
    DISPATCH_NEXT
END_OP

/* 109: IR_STR64_POST */
BEGIN_OP STR64_POST
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x9, lsl #3]
    str     x13, [x12]
    add     x12, x12, x11
    str     x12, [x19, x10, lsl #3]
    DISPATCH_NEXT
END_OP

/* 110: IR_LDR32_PRE */
BEGIN_OP LDR32_PRE
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    ldr     w13, [x12]
    str     x12, [x19, x10, lsl #3]
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 111: IR_LDR32_POST */
BEGIN_OP LDR32_POST
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     w13, [x12]
    add     x12, x12, x11
    str     x12, [x19, x10, lsl #3]
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 112: IR_STR32_PRE */
BEGIN_OP STR32_PRE
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x9, lsl #3]
    add     x12, x12, x11
    str     w13, [x12]
    str     x12, [x19, x10, lsl #3]
    DISPATCH_NEXT
END_OP

/* 113: IR_STR32_POST */
BEGIN_OP STR32_POST
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x13, [x19, x9, lsl #3]
    str     w13, [x12]
    add     x12, x12, x11
    str     x12, [x19, x10, lsl #3]
    DISPATCH_NEXT
END_OP

/* 114..121: IR_LDR/STR Register offset */
BEGIN_OP LDR64_REG
    mov     w8, #0
    b       .L_slow_MEM_REG
END_OP

BEGIN_OP STR64_REG
    mov     w8, #1
    b       .L_slow_MEM_REG
END_OP

BEGIN_OP LDR32_REG
    mov     w8, #2
    b       .L_slow_MEM_REG
END_OP

BEGIN_OP STR32_REG
    mov     w8, #3
    b       .L_slow_MEM_REG
END_OP

BEGIN_OP LDR16_REG
    mov     w8, #4
    b       .L_slow_MEM_REG
END_OP

BEGIN_OP STR16_REG
    mov     w8, #5
    b       .L_slow_MEM_REG
END_OP

BEGIN_OP LDR8_REG
    mov     w8, #6
    b       .L_slow_MEM_REG
END_OP

BEGIN_OP STR8_REG
    mov     w8, #7
    b       .L_slow_MEM_REG
END_OP

/* 122: IR_LDP64 */
BEGIN_OP LDP64
    FAULT_MARK
    ldrb    w9, [x20, #2]           /* rt */
    ldrb    w10, [x20, #3]          /* rn */
    ldrb    w11, [x20, #4]          /* rt2 */
    ldr     x12, [x20, #8]          /* imm */
    ldr     x13, [x19, x10, lsl #3]
    add     x13, x13, x12
    ldp     x14, x15, [x13]
    str     x14, [x19, x9, lsl #3]
    str     x15, [x19, x11, lsl #3]
    DISPATCH_NEXT
END_OP

/* 123: IR_STP64 */
BEGIN_OP STP64
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x9, lsl #3]
    ldr     x15, [x19, x11, lsl #3]
    add     x13, x13, x12
    stp     x14, x15, [x13]
    DISPATCH_NEXT
END_OP

/* 124: IR_LDP64_PRE */
BEGIN_OP LDP64_PRE
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    add     x13, x13, x12
    ldp     x14, x15, [x13]
    str     x13, [x19, x10, lsl #3]
    str     x14, [x19, x9, lsl #3]
    str     x15, [x19, x11, lsl #3]
    DISPATCH_NEXT
END_OP

/* 125: IR_LDP64_POST */
BEGIN_OP LDP64_POST
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldp     x14, x15, [x13]
    add     x13, x13, x12
    str     x13, [x19, x10, lsl #3]
    str     x14, [x19, x9, lsl #3]
    str     x15, [x19, x11, lsl #3]
    DISPATCH_NEXT
END_OP

/* 126: IR_STP64_PRE */
BEGIN_OP STP64_PRE
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x9, lsl #3]
    ldr     x15, [x19, x11, lsl #3]
    add     x13, x13, x12
    stp     x14, x15, [x13]
    str     x13, [x19, x10, lsl #3]
    DISPATCH_NEXT
END_OP

/* 127: IR_STP64_POST */
BEGIN_OP STP64_POST
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x9, lsl #3]
    ldr     x15, [x19, x11, lsl #3]
    stp     x14, x15, [x13]
    add     x13, x13, x12
    str     x13, [x19, x10, lsl #3]
    DISPATCH_NEXT
END_OP

/* 128: IR_LDP32 */
BEGIN_OP LDP32
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    add     x13, x13, x12
    ldp     w14, w15, [x13]
    str     x14, [x19, x9, lsl #3]
    str     x15, [x19, x11, lsl #3]
    DISPATCH_NEXT
END_OP

/* 129: IR_STP32 */
BEGIN_OP STP32
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x9, lsl #3]
    ldr     x15, [x19, x11, lsl #3]
    add     x13, x13, x12
    stp     w14, w15, [x13]
    DISPATCH_NEXT
END_OP

/* 130: IR_LDP32_PRE */
BEGIN_OP LDP32_PRE
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    add     x13, x13, x12
    ldp     w14, w15, [x13]
    str     x13, [x19, x10, lsl #3]
    str     x14, [x19, x9, lsl #3]
    str     x15, [x19, x11, lsl #3]
    DISPATCH_NEXT
END_OP

/* 131: IR_LDP32_POST */
BEGIN_OP LDP32_POST
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldp     w14, w15, [x13]
    add     x13, x13, x12
    str     x13, [x19, x10, lsl #3]
    str     x14, [x19, x9, lsl #3]
    str     x15, [x19, x11, lsl #3]
    DISPATCH_NEXT
END_OP

/* 132: IR_STP32_PRE */
BEGIN_OP STP32_PRE
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x9, lsl #3]
    ldr     x15, [x19, x11, lsl #3]
    add     x13, x13, x12
    stp     w14, w15, [x13]
    str     x13, [x19, x10, lsl #3]
    DISPATCH_NEXT
END_OP

/* 133: IR_STP32_POST */
BEGIN_OP STP32_POST
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x9, lsl #3]
    ldr     x15, [x19, x11, lsl #3]
    stp     w14, w15, [x13]
    add     x13, x13, x12
    str     x13, [x19, x10, lsl #3]
    DISPATCH_NEXT
END_OP

/* 134: IR_LDR64_LIT */
BEGIN_OP LDR64_LIT
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldr     x11, [x20, #8]
    ldr     x12, [x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 135: IR_LDR32_LIT */
BEGIN_OP LDR32_LIT
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldr     x11, [x20, #8]
    ldr     w12, [x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 136: IR_LDRSW_LIT */
BEGIN_OP LDRSW_LIT
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldr     x11, [x20, #8]
    ldrsw   x12, [x11]
    str     x12, [x19, x9, lsl #3]
    DISPATCH_NEXT
END_OP

/* 137: IR_LDRQ_IMM */
BEGIN_OP LDRQ_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    ldr     q0, [x12]
    add     x13, x28, x9, lsl #4
    str     q0, [x13]
    DISPATCH_NEXT
END_OP

/* 138: IR_STRQ_IMM */
BEGIN_OP STRQ_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    add     x13, x28, x9, lsl #4
    ldr     q0, [x13]
    str     q0, [x12]
    DISPATCH_NEXT
END_OP

/* 139: IR_LDRD_IMM */
BEGIN_OP LDRD_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    ldr     d0, [x12]               /* zeroes upper 64 bits of q0 in hardware! */
    add     x13, x28, x9, lsl #4
    str     q0, [x13]
    DISPATCH_NEXT
END_OP

/* 140: IR_STRD_IMM */
BEGIN_OP STRD_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    add     x13, x28, x9, lsl #4
    ldr     d0, [x13]
    str     d0, [x12]
    DISPATCH_NEXT
END_OP

/* 141: IR_LDRS_IMM */
BEGIN_OP LDRS_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    ldr     s0, [x12]               /* zeroes upper 96 bits of q0 in hardware! */
    add     x13, x28, x9, lsl #4
    str     q0, [x13]
    DISPATCH_NEXT
END_OP

/* 142: IR_STRS_IMM */
BEGIN_OP STRS_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    ldr     x12, [x19, x10, lsl #3]
    add     x12, x12, x11
    add     x13, x28, x9, lsl #4
    ldr     s0, [x13]
    str     s0, [x12]
    DISPATCH_NEXT
END_OP

/* 143: IR_LDPQ_IMM */
BEGIN_OP LDPQ_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    add     x13, x13, x12
    ldp     q0, q1, [x13]
    add     x14, x28, x9, lsl #4
    add     x15, x28, x11, lsl #4
    str     q0, [x14]
    str     q1, [x15]
    DISPATCH_NEXT
END_OP

/* 144: IR_STPQ_IMM */
BEGIN_OP STPQ_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    add     x13, x13, x12
    add     x14, x28, x9, lsl #4
    add     x15, x28, x11, lsl #4
    ldr     q0, [x14]
    ldr     q1, [x15]
    stp     q0, q1, [x13]
    DISPATCH_NEXT
END_OP

/* 145: IR_LDPD_IMM */
BEGIN_OP LDPD_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    add     x13, x13, x12
    ldp     d0, d1, [x13]
    add     x14, x28, x9, lsl #4
    add     x15, x28, x11, lsl #4
    str     q0, [x14]
    str     q1, [x15]
    DISPATCH_NEXT
END_OP

/* 146: IR_STPD_IMM */
BEGIN_OP STPD_IMM
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    add     x13, x13, x12
    add     x14, x28, x9, lsl #4
    add     x15, x28, x11, lsl #4
    ldr     d0, [x14]
    ldr     d1, [x15]
    stp     d0, d1, [x13]
    DISPATCH_NEXT
END_OP

/* ==========================================================================
 * Phase 2: Native Hardware FP/SIMD Fast Ops (zero C++ fallback!)
 * ========================================================================== */
/* 147: IR_FADD_S */
BEGIN_OP FADD_S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     s0, [x12]
    ldr     s1, [x13]
    fadd    s0, s0, s1
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 148: IR_FSUB_S */
BEGIN_OP FSUB_S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     s0, [x12]
    ldr     s1, [x13]
    fsub    s0, s0, s1
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 149: IR_FMUL_S */
BEGIN_OP FMUL_S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     s0, [x12]
    ldr     s1, [x13]
    fmul    s0, s0, s1
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 150: IR_FDIV_S */
BEGIN_OP FDIV_S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     s0, [x12]
    ldr     s1, [x13]
    fdiv    s0, s0, s1
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 151: IR_FMADD_S */
BEGIN_OP FMADD_S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w15, [x20, #5]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x15, lsl #4
    ldr     s0, [x12]
    ldr     s1, [x13]
    ldr     s2, [x14]
    fmadd   s0, s0, s1, s2
    add     x14, x28, x9, lsl #4
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 152: IR_FADD_D */
BEGIN_OP FADD_D
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     d0, [x12]
    ldr     d1, [x13]
    fadd    d0, d0, d1
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 153: IR_FSUB_D */
BEGIN_OP FSUB_D
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     d0, [x12]
    ldr     d1, [x13]
    fsub    d0, d0, d1
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 154: IR_FMUL_D */
BEGIN_OP FMUL_D
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     d0, [x12]
    ldr     d1, [x13]
    fmul    d0, d0, d1
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 155: IR_FDIV_D */
BEGIN_OP FDIV_D
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     d0, [x12]
    ldr     d1, [x13]
    fdiv    d0, d0, d1
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 156: IR_FMADD_D */
BEGIN_OP FMADD_D
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w15, [x20, #5]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x15, lsl #4
    ldr     d0, [x12]
    ldr     d1, [x13]
    ldr     d2, [x14]
    fmadd   d0, d0, d1, d2
    add     x14, x28, x9, lsl #4
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 157: IR_FCMP_S (aux: 0=reg, 1=zero) */
BEGIN_OP FCMP_S
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w15, [x20, #5]
    add     x12, x28, x10, lsl #4
    ldr     s0, [x12]
    cbnz    w15, 1f
    add     x13, x28, x11, lsl #4
    ldr     s1, [x13]
    fcmp    s0, s1
    b       2f
1:
    fcmp    s0, #0.0
2:
    mrs     x24, nzcv
    DISPATCH_NEXT
END_OP

/* 158: IR_FCMP_D (aux: 0=reg, 1=zero) */
BEGIN_OP FCMP_D
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w15, [x20, #5]
    add     x12, x28, x10, lsl #4
    ldr     d0, [x12]
    cbnz    w15, 1f
    add     x13, x28, x11, lsl #4
    ldr     d1, [x13]
    fcmp    d0, d1
    b       2f
1:
    fcmp    d0, #0.0
2:
    mrs     x24, nzcv
    DISPATCH_NEXT
END_OP

/* 159: IR_FMOV_S */
BEGIN_OP FMOV_S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    add     x12, x28, x10, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     s0, [x12]
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 160: IR_FMOV_D */
BEGIN_OP FMOV_D
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    add     x12, x28, x10, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     d0, [x12]
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 161: IR_FADD_4S */
BEGIN_OP FADD_4S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    fadd    v0.4s, v0.4s, v1.4s
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 162: IR_FSUB_4S */
BEGIN_OP FSUB_4S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    fsub    v0.4s, v0.4s, v1.4s
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 163: IR_FMUL_4S */
BEGIN_OP FMUL_4S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    fmul    v0.4s, v0.4s, v1.4s
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 164: IR_FMLA_4S */
BEGIN_OP FMLA_4S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x14]
    ldr     q1, [x12]
    ldr     q2, [x13]
    fmla    v0.4s, v1.4s, v2.4s
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 165: IR_ORR_16B (Vector MOV Vd.16B, Vn.16B, Vm.16B) */
BEGIN_OP ORR_16B
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    orr     v0.16b, v0.16b, v1.16b
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* ==========================================================================
 * Phase 2 Layer A & Phase 3 Layer B Superblocks (included directly into table)
 * ========================================================================== */
#include "superblocks_micro.S"

/* Record total assembled op count for runtime/compile verification */
.global svbox_asm_op_count
.hidden svbox_asm_op_count
.rodata
.align 2
svbox_asm_op_count:
    .word _asm_op_idx
.text

/* ==========================================================================
 * Out-of-line slow bodies for handlers needing > 16 instructions
 * ========================================================================== */
.align 4
.L_slow_FALLBACK:
    FLUSH_LAYERA 0
    str     x20, [x25, #16]         /* exact faulting PC if fallback faults */
    sub     x11, x20, x23
    add     x10, x22, x11, lsr #2   /* exact curPc */
    str     x10, [x26, #8]
    str     x24, [x26, #16]
    str     w27, [x26, #104]
    mov     x0, x26
    bl      svbox_hr_asm_fallback
    ldr     x24, [x26, #16]
    ldr     x10, [x26, #8]
    cmp     w0, #0
    b.eq    .Lasm_branch_x10
    cmp     w0, #1
    b.eq    .Lasm_slow_retarget
    b       .Lasm_exit

/* Shifted 64-bit register ADD/SUB/ADDS/SUBS (w8: 0=ADD, 1=SUB, 2=ADDS, 3=SUBS) */
.align 4
.L_slow_SHREG64:
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]          /* aux = (stype << 6) | samt */
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    lsr     w15, w12, #6            /* stype */
    and     w12, w12, #63           /* samt */
    cbz     w15, 1f
    cmp     w15, #1
    b.eq    2f
    asr     x14, x14, x12
    b       3f
1:
    lsl     x14, x14, x12
    b       3f
2:
    lsr     x14, x14, x12
3:
    cbz     w8, 10f
    cmp     w8, #1
    b.eq    11f
    cmp     w8, #2
    b.eq    12f
    subs    x13, x13, x14
    mrs     x24, nzcv
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
10:
    add     x13, x13, x14
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
11:
    sub     x13, x13, x14
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
12:
    adds    x13, x13, x14
    mrs     x24, nzcv
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT

/* Extended 64-bit register ADD/SUB/ADDS/SUBS (w8: 0=ADD, 1=SUB, 2=ADDS, 3=SUBS) */
.align 4
.L_slow_EXT64:
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]          /* aux = (extType << 3) | shift */
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    lsr     w15, w12, #3            /* extType (0..7) */
    and     w12, w12, #7            /* shift */
    cmp     w15, #0
    b.eq    .Lext_uxtb
    cmp     w15, #1
    b.eq    .Lext_uxth
    cmp     w15, #2
    b.eq    .Lext_uxtw
    cmp     w15, #4
    b.eq    .Lext_sxtb
    cmp     w15, #5
    b.eq    .Lext_sxth
    cmp     w15, #6
    b.eq    .Lext_sxtw
    b       .Lext_sh
.Lext_uxtb: uxtb x14, w14; b .Lext_sh
.Lext_uxth: uxth x14, w14; b .Lext_sh
.Lext_uxtw: mov  w14, w14; b .Lext_sh
.Lext_sxtb: sxtb x14, w14; b .Lext_sh
.Lext_sxth: sxth x14, w14; b .Lext_sh
.Lext_sxtw: sxtw x14, w14
.Lext_sh:
    lsl     x14, x14, x12
    cbz     w8, 20f
    cmp     w8, #1
    b.eq    21f
    cmp     w8, #2
    b.eq    22f
    subs    x13, x13, x14
    mrs     x24, nzcv
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
20:
    add     x13, x13, x14
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
21:
    sub     x13, x13, x14
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
22:
    adds    x13, x13, x14
    mrs     x24, nzcv
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT

/* Register-offset Load/Store (w8: 0=LDR64, 1=STR64, 2=LDR32, 3=STR32, 4=LDR16, 5=STR16, 6=LDR8, 7=STR8) */
.align 4
.L_slow_MEM_REG:
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]          /* aux = (opt << 3) | shift */
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    lsr     w15, w12, #3            /* opt (2=UXTW, 3=LSL, 6=SXTW, 7=SXTX) */
    and     w12, w12, #7            /* shift */
    cmp     w15, #2
    b.eq    1f
    cmp     w15, #6
    b.eq    2f
    b       3f
1:
    mov     w14, w14
    b       3f
2:
    sxtw    x14, w14
3:
    lsl     x14, x14, x12
    add     x13, x13, x14
    adr     x15, .L_mreg_tbl
    add     x15, x15, x8, lsl #4
    br      x15
.align 4
.L_mreg_tbl:
    ldr     x12, [x13]; str x12, [x19, x9, lsl #3]; b .L_mreg_done; nop
    ldr     x12, [x19, x9, lsl #3]; str x12, [x13]; b .L_mreg_done; nop
    ldr     w12, [x13]; str x12, [x19, x9, lsl #3]; b .L_mreg_done; nop
    ldr     x12, [x19, x9, lsl #3]; str w12, [x13]; b .L_mreg_done; nop
    ldrh    w12, [x13]; str x12, [x19, x9, lsl #3]; b .L_mreg_done; nop
    ldr     x12, [x19, x9, lsl #3]; strh w12, [x13]; b .L_mreg_done; nop
    ldrb    w12, [x13]; str x12, [x19, x9, lsl #3]; b .L_mreg_done; nop
    ldr     x12, [x19, x9, lsl #3]; strb w12, [x13]; b .L_mreg_done; nop
.L_mreg_done:
    DISPATCH_NEXT

/* Out-of-line Layer A superblock bodies */
.align 4
.L_slow_SB_PROLOGUE:
    /* rd=frame_sz/16 (byte), rn=stp_off/8 (byte), aux=has_add_fp (0 or 1) */
    add     x15, x20, #16
    str     x15, [x25, #16]         /* exact fault PC is STP at ins+1 */
    ldrb    w9, [x20, #2]           /* frame_sz / 16 */
    ldrb    w10, [x20, #3]          /* stp_off / 8 */
    ldrb    w11, [x20, #5]          /* has_add_fp */
    ldr     x12, [x19, #248]        /* guest SP */
    sub     x12, x12, x9, lsl #4    /* SP -= frame_sz */
    ldp     x13, x14, [x19, #232]   /* x29, x30 */
    add     x15, x12, x10, lsl #3   /* SP + stp_off */
    stp     x13, x14, [x15]
    str     x12, [x19, #248]        /* store new SP */
    cbz     w11, 1f
    str     x15, [x19, #232]        /* x29 = SP + stp_off */
    DISPATCH_SKIP3
1:
    DISPATCH_SKIP2

.align 4
.L_slow_SB_EPILOGUE:
    /* rd=frame_sz/16, rn=ldp_off/8 */
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x12, [x19, #248]        /* guest SP */
    add     x15, x12, x10, lsl #3
    ldp     x13, x14, [x15]         /* restore x29, x30 */
    add     x12, x12, x9, lsl #4    /* SP += frame_sz */
    stp     x13, x14, [x19, #232]
    str     x12, [x19, #248]
    mov     x10, x14                /* RET target = restored LR */
    b       .Lasm_branch_x10

.align 4
.L_slow_SB_STP64_STP64:
    /* First STP at x20: rd, rn, rm, imm. Second STP at x20+16: rd, rn, rm, imm. */
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldr     x12, [x20, #8]
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x9, lsl #3]
    ldr     x15, [x19, x11, lsl #3]
    add     x12, x13, x12
    stp     x14, x15, [x12]
    /* Second STP (exact fault cursor = x20 + 16!) */
    add     x12, x20, #16
    str     x12, [x25, #16]
    ldrb    w9, [x20, #18]
    ldrb    w11, [x20, #20]
    ldr     x12, [x20, #24]
    ldr     x14, [x19, x9, lsl #3]
    ldr     x15, [x19, x11, lsl #3]
    add     x12, x13, x12
    stp     x14, x15, [x12]
    DISPATCH_SKIP2

.align 4
.L_slow_LOG_SHREG64:
    /* w8: 0=AND64, 1=ORR64, 2=EOR64, 3=ANDS64, 4=AND32, 5=ORR32, 6=EOR32 */
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]          /* aux = (stype << 6) | samt */
    ldr     x13, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    lsr     w15, w12, #6            /* stype: 0=LSL, 1=LSR, 2=ASR, 3=ROR */
    and     w12, w12, #63
    cmp     w8, #4
    b.hs    .Llogsh_32
    cbz     w15, 1f
    cmp     w15, #1
    b.eq    2f
    cmp     w15, #2
    b.eq    3f
    ror     x14, x14, x12
    b       4f
1:  lsl     x14, x14, x12; b 4f
2:  lsr     x14, x14, x12; b 4f
3:  asr     x14, x14, x12
4:
    cbz     w8, 10f
    cmp     w8, #1
    b.eq    11f
    cmp     w8, #2
    b.eq    12f
    ands    x13, x13, x14
    mrs     x24, nzcv
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
10: and     x13, x13, x14; str x13, [x19, x9, lsl #3]; DISPATCH_NEXT
11: orr     x13, x13, x14; str x13, [x19, x9, lsl #3]; DISPATCH_NEXT
12: eor     x13, x13, x14; str x13, [x19, x9, lsl #3]; DISPATCH_NEXT
.Llogsh_32:
    cbz     w15, 21f
    cmp     w15, #1
    b.eq    22f
    cmp     w15, #2
    b.eq    23f
    ror     w14, w14, w12
    b       24f
21: lsl     w14, w14, w12; b 24f
22: lsr     w14, w14, w12; b 24f
23: asr     w14, w14, w12
24:
    cmp     w8, #4
    b.eq    30f
    cmp     w8, #5
    b.eq    31f
    eor     w13, w13, w14
    str     x13, [x19, x9, lsl #3]
    DISPATCH_NEXT
30: and     w13, w13, w14; str x13, [x19, x9, lsl #3]; DISPATCH_NEXT
31: orr     w13, w13, w14; str x13, [x19, x9, lsl #3]; DISPATCH_NEXT

.align 4
.L_slow_LB_LOOP:
    FLUSH_LAYERA 0
    str     x20, [x25, #16]
    sub     x11, x20, x23
    add     x10, x22, x11, lsr #2
    str     x10, [x26, #8]
    str     x24, [x26, #16]
    str     w27, [x26, #104]
    mov     x0, x26
    mov     x1, x20
    bl      svbox_hr_ext_superblock_dispatch
    ldr     x24, [x26, #16]
    ldr     x10, [x26, #8]
    cbz     w0, .Lasm_branch_x10
    b       .Lasm_slow_retarget

.align 4
.L_slow_ART_FAST_JNI:
    FLUSH_LAYERA 0
    ldr     w9, [x19, #160]         /* reg[20] (GC marking) */
    cbnz    w9, .L_art_fast_jni_fallback
    ldr     x10, [x19, #152]        /* reg[19] (ART Thread*) */
    cbz     x10, .L_art_fast_jni_fallback
    ldr     w9, [x10, #0]           /* Thread::state_and_flags (0 == kRunnable) */
    cbnz    w9, .L_art_fast_jni_fallback
    sub     x11, x20, x23
    add     x0, x22, x11, lsr #2    /* stubPc */
    mov     x1, x19                 /* uint64_t* reg */
    bl      svbox_hr_asm_art_fast_jni
    cbz     w0, .L_art_fast_jni_fallback
    ldr     x10, [x19, #240]        /* reg[30] = caller LR */
    b       .Lasm_branch_x10
.L_art_fast_jni_fallback:
    /* Execute original sub sp, sp, #imm and continue into full unmodified ART JNI stub */
    ldr     x10, [x19, #248]
    ldr     x11, [x20, #8]
    sub     x10, x10, x11
    str     x10, [x19, #248]
    DISPATCH_NEXT
