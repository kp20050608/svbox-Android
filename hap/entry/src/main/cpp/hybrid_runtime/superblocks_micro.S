/* SPDX-License-Identifier: MIT */
/* Phase 2 Layer A: Parameterized Micro-Trace Pre-Signed Superblocks
 * + Phase 3 Layer B: Whole-Loop Kernel Dispatch Slots.
 *
 * Included directly into svbox_asm_dispatch_table inside asm_exec_core.S.
 * Every handler fits strictly in <= 64 bytes (verified by END_OP .error guard).
 * Every memory access updates faultCur->curIns ([x25, #16]) with exact PC!
 */

/* 166: IR_SB_CMP_IMM64_BCOND
 *   rn = reg, rm = cond, aux2|aux3 = uint16 imm (imm12<<0 or imm12<<12 via aux), imm = targetPc */
BEGIN_OP SB_CMP_IMM64_BCOND
    ldrb    w10, [x20, #3]          /* rn */
    ldrb    w15, [x20, #4]          /* cond */
    ldrh    w11, [x20, #6]          /* aux2|aux3 = imm12 */
    ldrb    w14, [x20, #5]          /* aux = shift (0 or 12) */
    ldr     x12, [x19, x10, lsl #3]
    lsl     x11, x11, x14
    ldr     x10, [x20, #8]          /* targetPc */
    mov     x13, #32                /* skip 2 IR slots on fallthrough */
    cmp     x12, x11
    mrs     x24, nzcv
    b       .Lasm_cond_dispatch
END_OP

/* 167: IR_SB_CMP_IMM32_BCOND */
BEGIN_OP SB_CMP_IMM32_BCOND
    ldrb    w10, [x20, #3]
    ldrb    w15, [x20, #4]
    ldrh    w11, [x20, #6]
    ldrb    w14, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    lsl     w11, w11, w14
    ldr     x10, [x20, #8]
    mov     x13, #32
    cmp     w12, w11
    mrs     x24, nzcv
    b       .Lasm_cond_dispatch
END_OP

/* 168: IR_SB_CMP_REG64_BCOND
 *   rn = rn, rm = rm, aux = cond, imm = targetPc */
BEGIN_OP SB_CMP_REG64_BCOND
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w15, [x20, #5]          /* cond */
    ldr     x12, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    ldr     x10, [x20, #8]
    mov     x13, #32
    cmp     x12, x14
    mrs     x24, nzcv
    b       .Lasm_cond_dispatch
END_OP

/* 169: IR_SB_CMP_REG32_BCOND */
BEGIN_OP SB_CMP_REG32_BCOND
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w15, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x14, [x19, x11, lsl #3]
    ldr     x10, [x20, #8]
    mov     x13, #32
    cmp     w12, w14
    mrs     x24, nzcv
    b       .Lasm_cond_dispatch
END_OP

/* 170: IR_SB_SUBS_IMM64_BCOND (Countdown loop: SUBS Xd, Xn, #imm8 + B.cc target)
 *   rd = rd, rn = rn, rm = cond, aux = imm8, imm = targetPc */
BEGIN_OP SB_SUBS_IMM64_BCOND
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w15, [x20, #4]          /* cond */
    ldrb    w11, [x20, #5]          /* imm8 */
    ldr     x12, [x19, x10, lsl #3]
    ldr     x10, [x20, #8]
    mov     x13, #32
    subs    x12, x12, x11
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    b       .Lasm_cond_dispatch
END_OP

/* 171: IR_SB_SUBS_IMM32_BCOND */
BEGIN_OP SB_SUBS_IMM32_BCOND
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w15, [x20, #4]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x10, [x20, #8]
    mov     x13, #32
    subs    w12, w12, w11
    mrs     x24, nzcv
    str     x12, [x19, x9, lsl #3]
    b       .Lasm_cond_dispatch
END_OP

/* 172: IR_SB_ADRP_LDR64 (ADRP Xn, page + LDR Xd, [Xn, #off])
 *   rd = ldr dst, rn = adrp dst (if != rd, writes page!), imm = exact 64-bit load VA */
BEGIN_OP SB_ADRP_LDR64
    add     x14, x20, #16
    str     x14, [x25, #16]         /* fault PC is the LDR at ins+1! */
    ldrb    w9, [x20, #2]           /* ldr rd */
    ldrb    w10, [x20, #3]          /* adrp rd */
    ldr     x11, [x20, #8]          /* exact load VA */
    and     x12, x11, #~4095        /* page base */
    str     x12, [x19, x10, lsl #3] /* write adrp reg first */
    ldr     x13, [x11]              /* load 64-bit global/GOT value */
    str     x13, [x19, x9, lsl #3]  /* write ldr reg (overrides if rd == rn) */
    DISPATCH_SKIP2
END_OP

/* 173: IR_SB_ADRP_LDR32 */
BEGIN_OP SB_ADRP_LDR32
    add     x14, x20, #16
    str     x14, [x25, #16]
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldr     x11, [x20, #8]
    and     x12, x11, #~4095
    str     x12, [x19, x10, lsl #3]
    ldr     w13, [x11]
    str     x13, [x19, x9, lsl #3]
    DISPATCH_SKIP2
END_OP

/* 174: IR_SB_LDR64_CBZ (Unity IL2CPP #1 hotspot: LDR Xd, [Xn, #off8*8] + CBZ Xd, target) */
BEGIN_OP SB_LDR64_CBZ
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]          /* aux = off / 8 (0..255) */
    ldr     x12, [x19, x10, lsl #3]
    ldr     x12, [x12, x11, lsl #3]
    str     x12, [x19, x9, lsl #3]
    cbnz    x12, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_SKIP2
END_OP

/* 175: IR_SB_LDR64_CBNZ */
BEGIN_OP SB_LDR64_CBNZ
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    ldr     x12, [x12, x11, lsl #3]
    str     x12, [x19, x9, lsl #3]
    cbz     x12, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_SKIP2
END_OP

/* 176: IR_SB_LDR32_CBZ */
BEGIN_OP SB_LDR32_CBZ
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]          /* aux = off / 4 (0..255) */
    ldr     x12, [x19, x10, lsl #3]
    ldr     w12, [x12, x11, lsl #2]
    str     x12, [x19, x9, lsl #3]
    cbnz    w12, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_SKIP2
END_OP

/* 177: IR_SB_LDR32_CBNZ */
BEGIN_OP SB_LDR32_CBNZ
    FAULT_MARK
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #5]
    ldr     x12, [x19, x10, lsl #3]
    ldr     w12, [x12, x11, lsl #2]
    str     x12, [x19, x9, lsl #3]
    cbz     w12, 1f
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
1:
    DISPATCH_SKIP2
END_OP

/* 178: IR_SB_LDR64_LDR64 (Pointer deref chain: LDR Xm, [Xn, #o1*8] + LDR Xd, [Xm, #o2*8])
 *   rd = final dst, rn = base1, rm = mid dst, aux = o1/8, aux2 = o2/8 */
BEGIN_OP SB_LDR64_LDR64
    FAULT_MARK
    ldrb    w9, [x20, #2]           /* dst2 */
    ldrb    w10, [x20, #3]          /* base1 */
    ldrb    w11, [x20, #4]          /* dst1 */
    ldrb    w12, [x20, #5]          /* o1 / 8 */
    ldrb    w13, [x20, #6]          /* o2 / 8 */
    ldr     x14, [x19, x10, lsl #3]
    ldr     x14, [x14, x12, lsl #3] /* load 1 */
    str     x14, [x19, x11, lsl #3] /* store mid reg (exact state if load 2 faults!) */
    add     x15, x20, #16
    str     x15, [x25, #16]         /* fault cursor = ins+1 for load 2! */
    ldr     x14, [x14, x13, lsl #3] /* load 2 */
    str     x14, [x19, x9, lsl #3]
    DISPATCH_SKIP2
END_OP

/* 179: IR_SB_STR64_STR64 (STR Xrd, [Xn, #o1*8] + STR Xrm, [Xn, #o2*8]) */
BEGIN_OP SB_STR64_STR64
    FAULT_MARK
    ldrb    w9, [x20, #2]           /* val1 */
    ldrb    w10, [x20, #3]          /* base */
    ldrb    w11, [x20, #4]          /* val2 */
    ldrb    w12, [x20, #5]          /* o1 / 8 */
    ldrb    w13, [x20, #6]          /* o2 / 8 */
    ldr     x14, [x19, x10, lsl #3]
    ldr     x15, [x19, x9, lsl #3]
    str     x15, [x14, x12, lsl #3]
    add     x15, x20, #16
    str     x15, [x25, #16]
    ldr     x15, [x19, x11, lsl #3]
    str     x15, [x14, x13, lsl #3]
    DISPATCH_SKIP2
END_OP

/* 180: IR_SB_STP64_STP64 (out-of-line) */
BEGIN_OP SB_STP64_STP64
    b       .L_slow_SB_STP64_STP64
END_OP

/* 181: IR_SB_PROLOGUE_FP_LR (out-of-line) */
BEGIN_OP SB_PROLOGUE_FP_LR
    b       .L_slow_SB_PROLOGUE
END_OP

/* 182: IR_SB_EPILOGUE_RET (out-of-line) */
BEGIN_OP SB_EPILOGUE_RET
    b       .L_slow_SB_EPILOGUE
END_OP

/* 183: IR_SB_MOV_BL (MOV Xd, Xm + BL target) */
BEGIN_OP SB_MOV_BL
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #4]
    ldr     x11, [x19, x10, lsl #3]
    str     x11, [x19, x9, lsl #3]
    sub     x11, x20, x23
    add     x11, x22, x11, lsr #2
    add     x11, x11, #8            /* LR = curPc + 8 (after BL) */
    str     x11, [x19, #240]
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
END_OP

/* 184: IR_SB_MOV2_BL (MOV Xd1, Xm1 + MOV Xd2, Xm2 + BL target)
 *   rd = d1, rn = m1, rm = d2, aux = m2, imm = target */
BEGIN_OP SB_MOV2_BL
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    ldrb    w12, [x20, #5]
    ldr     x13, [x19, x10, lsl #3]
    str     x13, [x19, x9, lsl #3]
    ldr     x14, [x19, x12, lsl #3]
    str     x14, [x19, x11, lsl #3]
    sub     x13, x20, x23
    add     x13, x22, x13, lsr #2
    add     x13, x13, #12           /* LR = curPc + 12 (after BL) */
    str     x13, [x19, #240]
    ldr     x10, [x20, #8]
    b       .Lasm_branch_x10
END_OP

/* ==========================================================================
 * Phase 3 Layer B: Whole-Loop & Runtime Template Pre-Signed Kernels
 * ========================================================================== */
/* 185: IR_LB_LOOP_XOR8 */
BEGIN_OP LB_LOOP_XOR8
    b       .L_slow_LB_LOOP
END_OP

/* 186: IR_LB_LOOP_XOR32 */
BEGIN_OP LB_LOOP_XOR32
    b       .L_slow_LB_LOOP
END_OP

/* 187: IR_LB_LOOP_XOR64 */
BEGIN_OP LB_LOOP_XOR64
    b       .L_slow_LB_LOOP
END_OP

/* 188: IR_LB_LOOP_MEMSET8 */
BEGIN_OP LB_LOOP_MEMSET8
    b       .L_slow_LB_LOOP
END_OP

/* 189: IR_LB_LOOP_MEMCPY8 */
BEGIN_OP LB_LOOP_MEMCPY8
    b       .L_slow_LB_LOOP
END_OP

/* 190: IR_LB_LOOP_SUM32 */
BEGIN_OP LB_LOOP_SUM32
    b       .L_slow_LB_LOOP
END_OP

/* 191: IR_LB_LOOP_FDOT_S */
BEGIN_OP LB_LOOP_FDOT_S
    b       .L_slow_LB_LOOP
END_OP

/* 192: IR_LB_LOOP_XOR128 */
BEGIN_OP LB_LOOP_XOR128
    b       .L_slow_LB_LOOP
END_OP

/* 193..199: Shifted Bitwise Register Ops (64-bit & 32-bit) */
BEGIN_OP AND_SHREG64
    mov     w8, #0
    b       .L_slow_LOG_SHREG64
END_OP

BEGIN_OP ORR_SHREG64
    mov     w8, #1
    b       .L_slow_LOG_SHREG64
END_OP

BEGIN_OP EOR_SHREG64
    mov     w8, #2
    b       .L_slow_LOG_SHREG64
END_OP

BEGIN_OP ANDS_SHREG64
    mov     w8, #3
    b       .L_slow_LOG_SHREG64
END_OP

BEGIN_OP AND_SHREG32
    mov     w8, #4
    b       .L_slow_LOG_SHREG64
END_OP

BEGIN_OP ORR_SHREG32
    mov     w8, #5
    b       .L_slow_LOG_SHREG64
END_OP

BEGIN_OP EOR_SHREG32
    mov     w8, #6
    b       .L_slow_LOG_SHREG64
END_OP

/* 200: IR_EOR_16B */
BEGIN_OP EOR_16B
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    eor     v0.16b, v0.16b, v1.16b
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 201: IR_AND_16B */
BEGIN_OP AND_16B
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    and     v0.16b, v0.16b, v1.16b
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 202: IR_ADD_16B */
BEGIN_OP ADD_16B
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    add     v0.16b, v0.16b, v1.16b
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 203: IR_SUB_16B */
BEGIN_OP SUB_16B
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    sub     v0.16b, v0.16b, v1.16b
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 204: IR_EXT_SUPERBLOCK (independent libsvbox_superblocks.so escape slot!) */
BEGIN_OP EXT_SUPERBLOCK
    b       .L_slow_LB_LOOP
END_OP

/* 205: IR_ADD_4S (ADD Vd.4S, Vn.4S, Vm.4S) */
BEGIN_OP ADD_4S
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    ldr     q1, [x13]
    add     v0.4s, v0.4s, v1.4s
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 206: IR_REV32_16B (REV32 Vd.16B, Vn.16B) */
BEGIN_OP REV32_16B
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    add     x12, x28, x10, lsl #4
    add     x14, x28, x9, lsl #4
    ldr     q0, [x12]
    rev32   v0.16b, v0.16b
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 207: IR_SHA256H (SHA256H Qd, Qn, Vm.4S) */
BEGIN_OP SHA256H
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x14, x28, x9, lsl #4
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    ldr     q0, [x14]
    ldr     q1, [x12]
    ldr     q2, [x13]
    .inst   0x5E024020
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 208: IR_SHA256H2 (SHA256H2 Qd, Qn, Vm.4S) */
BEGIN_OP SHA256H2
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x14, x28, x9, lsl #4
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    ldr     q0, [x14]
    ldr     q1, [x12]
    ldr     q2, [x13]
    .inst   0x5E025020
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 209: IR_SHA256SU0 (SHA256SU0 Vd.4S, Vn.4S) */
BEGIN_OP SHA256SU0
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    add     x14, x28, x9, lsl #4
    add     x12, x28, x10, lsl #4
    ldr     q0, [x14]
    ldr     q1, [x12]
    .inst   0x5E282820
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 210: IR_SHA256SU1 (SHA256SU1 Vd.4S, Vn.4S, Vm.4S) */
BEGIN_OP SHA256SU1
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    ldrb    w11, [x20, #4]
    add     x14, x28, x9, lsl #4
    add     x12, x28, x10, lsl #4
    add     x13, x28, x11, lsl #4
    ldr     q0, [x14]
    ldr     q1, [x12]
    ldr     q2, [x13]
    .inst   0x5E026020
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 211: IR_AESE (AESE Vd.16B, Vn.16B) */
BEGIN_OP AESE
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    add     x14, x28, x9, lsl #4
    add     x12, x28, x10, lsl #4
    ldr     q0, [x14]
    ldr     q1, [x12]
    .inst   0x4E284820
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 212: IR_AESD (AESD Vd.16B, Vn.16B) */
BEGIN_OP AESD
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    add     x14, x28, x9, lsl #4
    add     x12, x28, x10, lsl #4
    ldr     q0, [x14]
    ldr     q1, [x12]
    .inst   0x4E285820
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 213: IR_AESMC (AESMC Vd.16B, Vn.16B) */
BEGIN_OP AESMC
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    add     x14, x28, x9, lsl #4
    add     x12, x28, x10, lsl #4
    ldr     q1, [x12]
    .inst   0x4E286820
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 214: IR_AESIMC (AESIMC Vd.16B, Vn.16B) */
BEGIN_OP AESIMC
    ldrb    w9, [x20, #2]
    ldrb    w10, [x20, #3]
    add     x14, x28, x9, lsl #4
    add     x12, x28, x10, lsl #4
    ldr     q1, [x12]
    .inst   0x4E287820
    str     q0, [x14]
    DISPATCH_NEXT
END_OP

/* 215: IR_ART_FAST_JNI (Scheme B-Inner: static-primitive ART JNI stub fast-path) */
BEGIN_OP ART_FAST_JNI
    b       .L_slow_ART_FAST_JNI
END_OP
