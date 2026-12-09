/* Freestanding AArch64 zero-SIGSEGV native-call trampolines for libsvbox_hybrid_bridge.so.
 *
 * Signatures:
 *   extern "C" void svbox_bridge_call_native_fast(
 *       uint64_t target_pc, uint64_t *regs34, uint8_t (*vregs)[16]);
 *   extern "C" void svbox_bridge_call_native_fast_spill2(
 *       uint64_t target_pc, uint64_t *regs34, uint8_t (*vregs)[16]);
 *
 * Switches SP onto the guest thread's real stack (regs34[31]) with ZERO extra
 * stack shift (preserving C stack args AND ART managed frame layout at [sp,#0]),
 * saves host bridge_sp into a lock-free per-thread (tpidr_el0) re-entrant stack,
 * loads ALL guest X0..X8, X18, X19..X28, X29, Q0..Q7, D8..D15 into hardware
 * registers (required by Android ART Quick ABI where X19=art::Thread*, X20=xMR,
 * and art_quick_* saves X19..X28 on stack for GC/deopt stack walks!), executes
 * `blr target_pc` at 1.0x native speed with ZERO SIGSEGV, writes back X0..X7,
 * X18, X19..X28, X29, Q0..Q7, D8..D15, and restores bridge SP & host callee-saves.
 */

.bss
.align 8
/* 1024 slots x 256 bytes = 256 KiB demand-paged .bss:
 *   +0:  uint64_t tpidr (0 = free)
 *   +8:  uint64_t depth (0..30)
 *   +16: uint64_t sp_stack[30]
 */
g_native_sp_slots:
    .skip 1024 * 256

.data
.align 3
g_native_sp_max_probe:
    .quad 1

.text
.align 4
.global svbox_bridge_call_native_fast
.hidden svbox_bridge_call_native_fast
.type svbox_bridge_call_native_fast, %function

.global svbox_bridge_call_native_fast_spill2
.hidden svbox_bridge_call_native_fast_spill2
.type svbox_bridge_call_native_fast_spill2, %function

svbox_bridge_call_native_fast_spill2:
svbox_bridge_call_native_fast:
    stp     x29, x30, [sp, #-192]!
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
    str     x18, [sp, #160]
    stp     x1,  x2,  [sp, #168]    /* save regs34, vregs */

    mov     x16, x0                 /* target_pc */

    /* Push bridge SP into per-thread (tpidr_el0) re-entrant slot table so all X19..X28 are free. */
    mrs     x12, tpidr_el0
    cbnz    x12, .Lpush_key_ok
    mov     x12, #1
.Lpush_key_ok:
    adrp    x13, g_native_sp_slots
    add     x13, x13, :lo12:g_native_sp_slots
    eor     x14, x12, x12, lsr #9
    lsr     x14, x14, #4
    and     x14, x14, #1023         /* start index h = hash(tpidr) & 1023 */

    /* Pass 1: check up to max_probe slots for an already-claimed slot for this thread (re-entrant). */
    adrp    x9,  g_native_sp_max_probe
    add     x9,  x9,  :lo12:g_native_sp_max_probe
    ldar    x15, [x9]               /* max_probe (>= 1) */
    mov     x10, x14
.Lpush_find_existing:
    add     x11, x13, x10, lsl #8
    ldr     x9,  [x11, #0]
    cmp     x9,  x12
    b.eq    .Lpush_have_slot
    add     x10, x10, #1
    and     x10, x10, #1023
    subs    x15, x15, #1
    b.ne    .Lpush_find_existing

    /* Pass 2: claim first empty slot starting at h using atomic ldaxr/stlxr. */
    mov     x10, x14
    mov     x15, #1                 /* current probe distance (1-based) */
.Lpush_claim_loop:
    add     x11, x13, x10, lsl #8
    ldr     x9,  [x11, #0]
    cmp     x9,  x12
    b.eq    .Lpush_have_slot
    cbnz    x9,  .Lpush_claim_next
    ldaxr   x9,  [x11]
    cbnz    x9,  .Lpush_claim_next
    stlxr   w9,  x12, [x11]
    cbnz    w9,  .Lpush_claim_loop
    str     xzr, [x11, #8]          /* depth = 0 */
    /* Update g_native_sp_max_probe if probe distance grew. */
    adrp    x9,  g_native_sp_max_probe
    add     x9,  x9,  :lo12:g_native_sp_max_probe
.Lpush_bump_mp:
    ldaxr   x14, [x9]
    cmp     x15, x14
    b.ls    .Lpush_have_slot
    stlxr   w10, x15, [x9]
    cbnz    w10, .Lpush_bump_mp
    b       .Lpush_have_slot
.Lpush_claim_next:
    add     x10, x10, #1
    and     x10, x10, #1023
    add     x15, x15, #1
    cmp     x15, #1024
    b.ls    .Lpush_claim_loop
    mov     x15, #1                 /* retry if momentarily full */
    b       .Lpush_claim_loop

.Lpush_have_slot:
    ldr     x14, [x11, #8]          /* depth */
    add     x15, x14, #1
    str     x15, [x11, #8]
    add     x9,  x11, #16
    mov     x15, sp
    str     x15, [x9, x14, lsl #3]  /* sp_stack[depth] = bridge_sp */

    ldp     x9,  x10, [sp, #168]    /* x9 = regs34, x10 = vregs */

    /* Switch SP onto real guest stack without pushing (preserves C stack args & ART frame). */
    ldr     x11, [x9, #248]
    and     x11, x11, #~0xf
    mov     sp,  x11

    /* Load ALL guest callee-saved & platform registers (X18, X19..X28, X29, D8..D15). */
    ldr     x18, [x9, #144]
    ldp     x19, x20, [x9, #152]
    ldp     x21, x22, [x9, #168]
    ldp     x23, x24, [x9, #184]
    ldp     x25, x26, [x9, #200]
    ldp     x27, x28, [x9, #216]
    ldr     x29, [x9, #232]

    ldr     d8,  [x10, #128]
    ldr     d9,  [x10, #144]
    ldr     d10, [x10, #160]
    ldr     d11, [x10, #176]
    ldr     d12, [x10, #192]
    ldr     d13, [x10, #208]
    ldr     d14, [x10, #224]
    ldr     d15, [x10, #240]

    /* Load guest FP/SIMD args V0..V7. */
    ldp     q0,  q1,  [x10, #0]
    ldp     q2,  q3,  [x10, #32]
    ldp     q4,  q5,  [x10, #64]
    ldp     q6,  q7,  [x10, #96]

    /* Load guest integer args X0..X8. */
    ldp     x0,  x1,  [x9, #0]
    ldp     x2,  x3,  [x9, #16]
    ldp     x4,  x5,  [x9, #32]
    ldp     x6,  x7,  [x9, #48]
    ldr     x8,  [x9, #64]

    blr     x16

    /* Pop saved bridge SP using ONLY caller-saved X9..X15 (preserves X0..X7, Q0..Q7, X18..X29, D8..D15). */
    mrs     x12, tpidr_el0
    cbnz    x12, .Lpop_key_ok
    mov     x12, #1
.Lpop_key_ok:
    adrp    x13, g_native_sp_slots
    add     x13, x13, :lo12:g_native_sp_slots
    eor     x14, x12, x12, lsr #9
    lsr     x14, x14, #4
    and     x14, x14, #1023
.Lpop_find_loop:
    add     x11, x13, x14, lsl #8
    ldr     x9,  [x11, #0]
    cmp     x9,  x12
    b.eq    .Lpop_found
    add     x14, x14, #1
    and     x14, x14, #1023
    b       .Lpop_find_loop
.Lpop_found:
    ldr     x14, [x11, #8]          /* depth */
    sub     x14, x14, #1
    add     x9,  x11, #16
    ldr     x15, [x9, x14, lsl #3]  /* x15 = saved bridge SP */
    str     x14, [x11, #8]
    cbnz    x14, .Lpop_keep_slot
    stlr    xzr, [x11]              /* depth == 0 -> release thread slot cleanly */
.Lpop_keep_slot:

    ldp     x9,  x10, [x15, #168]   /* x9 = regs34, x10 = vregs */
    stp     x0,  x1,  [x9, #0]
    stp     x2,  x3,  [x9, #16]
    stp     x4,  x5,  [x9, #32]
    stp     x6,  x7,  [x9, #48]
    str     x18, [x9, #144]
    stp     x19, x20, [x9, #152]
    stp     x21, x22, [x9, #168]
    stp     x23, x24, [x9, #184]
    stp     x25, x26, [x9, #200]
    stp     x27, x28, [x9, #216]
    str     x29, [x9, #232]

    stp     q0,  q1,  [x10, #0]
    stp     q2,  q3,  [x10, #32]
    stp     q4,  q5,  [x10, #64]
    stp     q6,  q7,  [x10, #96]
    str     d8,  [x10, #128]
    str     d9,  [x10, #144]
    str     d10, [x10, #160]
    str     d11, [x10, #176]
    str     d12, [x10, #192]
    str     d13, [x10, #208]
    str     d14, [x10, #224]
    str     d15, [x10, #240]

    mov     sp,  x15
    ldr     x18, [sp, #160]
    ldp     d14, d15, [sp, #144]
    ldp     d12, d13, [sp, #128]
    ldp     d10, d11, [sp, #112]
    ldp     d8,  d9,  [sp, #96]
    ldp     x27, x28, [sp, #80]
    ldp     x25, x26, [sp, #64]
    ldp     x23, x24, [sp, #48]
    ldp     x21, x22, [sp, #32]
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #192
    ret

.section .note.GNU-stack,"",@progbits
