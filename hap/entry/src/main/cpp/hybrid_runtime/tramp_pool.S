/* SPDX-License-Identifier: MIT */
/* Static Pre-Signed 32,768-Slot ARM64 Trampoline Pool (256 KiB total RX, zero WCM).
 *
 * Each 8-byte slot N (0..32767) encodes:
 *   movz x16, #N
 *   b    svbox_tramp_common
 *
 * Entered directly from signed native code (libart.so, libc.so, libandroid.so)
 * via dlsym() GOT hook, RegisterNatives wrapping, pthread_create wrapping, etc.
 * Zero SIGSEGV, zero syscalls on fast path, 100% re-entrant via per-thread
 * BridgeStack indexed by tpidr_el0.
 */

.bss
.align 6
.global svbox_hr_tstack_table
.hidden svbox_hr_tstack_table
svbox_hr_tstack_table:
    .skip 32768   /* 1024 entries x 32 bytes: { uint64_t tpidr, cur_sp, lo, hi } */

.text
.align 4
.global svbox_callsite_dispatch
.hidden svbox_callsite_dispatch
.type svbox_callsite_dispatch, %function
svbox_callsite_dispatch:
    /* Direct pre-signed call-site dispatcher (0-WCM, 0-SIGSEGV, 0 pointer tampering).
     * Entry: x16 = raw target PC, x30 = exact original return PC (next_pc or caller LR).
     * Preserves all live AAPCS64 argument & callee-saved registers (x0..x8, v0..v7, x18..x29, sp).
     * Scratch: x9..x15, x17. */
    adrp    x9, svbox_hr_cs_min_pc
    ldr     x10, [x9, :lo12:svbox_hr_cs_min_pc]
    cmp     x16, x10
    b.lo    .Lcs_signed_fast
    adrp    x9, svbox_hr_cs_max_pc
    ldr     x10, [x9, :lo12:svbox_hr_cs_max_pc]
    cmp     x16, x10
    b.hs    .Lcs_signed_fast
    /* Wave 6c: Probe 256-entry svbox_hr_direct_cs_cache BEFORE cs_ranges loop!
     * Cache holds only verified active unsigned PCs (invalidated via epoch bump on unmap).
     * Signed calls in [min_pc, max_pc) miss guest_pc and fall through to .Lcs_range_loop. */
    adrp    x14, svbox_hr_tramp_cache_epoch
    ldr     w14, [x14, :lo12:svbox_hr_tramp_cache_epoch]
    cbz     w14, .Lcs_range_check
    lsr     x12, x16, #2
    eor     x12, x12, x16, lsr #10
    and     x12, x12, #255
    adrp    x13, svbox_hr_direct_cs_cache
    add     x13, x13, :lo12:svbox_hr_direct_cs_cache
    add     x13, x13, x12, lsl #6   /* sizeof(DirectCsCacheEntry) == 64 */
    add     x15, x13, #36
    ldar    w15, [x15]              /* acquire cached_epoch */
    cmp     w15, w14
    b.ne    .Lcs_range_check
    ldr     x15, [x13, #0]          /* guest_pc */
    cmp     x15, x16
    b.ne    .Lcs_range_check
    ldr     w17, [x13, #40]         /* cached_flags */
    ldr     x9,  [x13, #8]          /* fast_target */
    tbnz    w17, #4, .Lcs_pure_leaf_cs   /* kTrampMetaFlagPureLeafCS (bit 4) */
    tbnz    w17, #5, .Lcs_art_fast_jni   /* kTrampMetaFlagArtFastJni (bit 5) */
    b       svbox_tramp_common

.Lcs_range_check:
    adrp    x9, svbox_hr_cs_range_count
    ldr     w10, [x9, :lo12:svbox_hr_cs_range_count]
    cbz     w10, .Lcs_signed_fast
    adrp    x11, svbox_hr_cs_ranges
    add     x11, x11, :lo12:svbox_hr_cs_ranges
.Lcs_range_loop:
    ldp     x12, x13, [x11], #16
    cmp     x16, x12
    b.lo    .Lcs_range_next
    cmp     x16, x13
    b.lo    svbox_tramp_common
.Lcs_range_next:
    subs    w10, w10, #1
    b.ne    .Lcs_range_loop
.Lcs_signed_fast:
    br      x16

.Lcs_art_fast_jni:
    /* Scheme B (Wave 6c single-cache-line): Verified static-primitive Android 14 art_jni_trampoline!
     * Preconditions: not GC marking (w20 == 0), Thread state == kRunnable ([x19] == 0),
     * ArtMethod->data_ ([x0, #16]) matches inline cached [x13, #48] -> [x13, #56] PureLeafProg*! */
    cbnz    w20, svbox_tramp_common
    ldr     w12, [x19, #0]
    cbnz    w12, svbox_tramp_common
    ldr     x12, [x0, #16]          /* ArtMethod->data_ (native JNI fn ptr) */
    ldp     x15, x9, [x13, #48]     /* SAME 64B cache line: x15=art_jni_target, x9=art_jni_prog */
    cmp     x12, x15
    b.ne    .Lcs_art_fast_jni_probe2
    cbz     x9, svbox_tramp_common
    b       .Lcs_art_fast_jni_go

.Lcs_art_fast_jni_probe2:
    /* Deduplicated art_jni_trampoline stub: fall back to 2nd hash probe for ArtMethod->data_ */
    cbz     x12, svbox_tramp_common
    lsr     x15, x12, #2
    eor     x15, x15, x12, lsr #10
    and     x15, x15, #255
    adrp    x17, svbox_hr_direct_cs_cache
    add     x17, x17, :lo12:svbox_hr_direct_cs_cache
    add     x17, x17, x15, lsl #6
    add     x15, x17, #36
    ldar    w15, [x15]
    cmp     w15, w14
    b.ne    svbox_tramp_common
    ldr     x15, [x17, #0]          /* entry.guest_pc */
    cmp     x15, x12
    b.ne    svbox_tramp_common
    ldr     w15, [x17, #40]         /* entry.cached_flags */
    tbz     w15, #4, svbox_tramp_common
    ldr     x9,  [x17, #8]          /* PureLeafProg* */
    cbz     x9, svbox_tramp_common

.Lcs_art_fast_jni_go:
    /* Shift ART Quick static-primitive args -> JNI C args (x0=JNIEnvExt*, x1=ArtMethod*, x2..x7=args) */
    mov     x7, x6
    mov     x6, x5
    mov     x5, x4
    mov     x4, x3
    mov     x3, x2
    mov     x2, x1
    mov     x1, x0
    ldr     x0, [x19, #208]
    /* fall through to .Lcs_pure_leaf_cs! */

.Lcs_pure_leaf_cs:
    /* Scheme A: Ultra-light caller-saved PureLeaf execution on current stack (0 BridgeStack, 0 mrs, 0 SIMD!) */
    cbz     x9, svbox_tramp_common
    sub     sp, sp, #288
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    str     xzr, [sp, #256]         /* r[32] = XZR = 0 (matches TrampSavedState::reg[32]) */
    stp     x29, x30, [sp, #272]
    mov     x0, x9                  /* const PureLeafProg* */
    mov     x1, sp                  /* uint64_t* r (x0..x17 + XZR@32) */
    bl      svbox_hr_exec_pure_leaf_fast
    ldp     x0, x1, [sp, #0]
    ldp     x29, x30, [sp, #272]
    add     sp, sp, #288
    ret

.align 4
.global svbox_tramp_common
.hidden svbox_tramp_common
.type svbox_tramp_common, %function

svbox_tramp_common:
    /* x16 = slot index (0..32767). x9..x15, x17 are AAPCS64 caller-saved scratch. */
    mrs     x9, tpidr_el0
    lsr     x10, x9, #4
    and     x10, x10, #1023
    adrp    x11, svbox_hr_tstack_table
    add     x11, x11, :lo12:svbox_hr_tstack_table
    add     x11, x11, x10, lsl #5
    ldr     x12, [x11, #0]
    cmp     x12, x9
    b.ne    .Ltramp_slow_tstack

.Ltramp_have_slot:
    ldr     x12, [x11, #8]          /* cur_sp on this thread's BridgeStack */
    sub     x13, x12, #1024         /* allocate 1024-byte TrampSavedState at [x13..x12) */
    sub     x15, x12, #24576        /* reserve 23 KiB C++ frame headroom below TrampSavedState */
    ldr     x14, [x11, #16]         /* stack_lo */
    add     x14, x14, #4096         /* guard margin above stack_lo */
    cmp     x15, x14
    b.lo    .Ltramp_slow_tstack     /* overflow -> ask C++ helper for fresh stack chunk */
    str     x15, [x11, #8]          /* publish next re-entrant cur_sp 24 KiB below x12! */

    mov     x14, sp                 /* save real guest_sp */
    mov     sp, x13                 /* switch to BridgeStack (C++ grows down from x13 into [x15..x13)) */

    /* Save full AAPCS64 / Guest CPU state into TrampSavedState at [sp] */
    stp     x0,  x1,  [sp, #0]
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    stp     x30, x14, [sp, #240]    /* [240]=x30, [248]=guest_sp */
    stp     xzr, xzr, [sp, #256]    /* [256]=reg[32](XZR)=0, [264]=reg[33](sink)=0 */
    mrs     x9, nzcv
    str     w9, [sp, #272]
    str     wzr, [sp, #276]
    str     x30, [sp, #280]         /* native caller LR */
    mrs     x9, fpsr
    mrs     x10, fpcr
    str     w9, [sp, #288]
    str     w10, [sp, #292]
    str     x11, [sp, #296]         /* tstack_slot ptr */
    stp     xzr, xzr, [sp, #304]

    stp     q0,  q1,  [sp, #320]
    stp     q2,  q3,  [sp, #352]
    stp     q4,  q5,  [sp, #384]
    stp     q6,  q7,  [sp, #416]
    stp     q8,  q9,  [sp, #448]
    stp     q10, q11, [sp, #480]
    stp     q12, q13, [sp, #512]
    stp     q14, q15, [sp, #544]
    stp     q16, q17, [sp, #576]
    stp     q18, q19, [sp, #608]
    stp     q20, q21, [sp, #640]
    stp     q22, q23, [sp, #672]
    stp     q24, q25, [sp, #704]
    stp     q26, q27, [sp, #736]
    stp     q28, q29, [sp, #768]
    stp     q30, q31, [sp, #800]

    /* Dispatch into C++ / ASM hybrid executor:
     *   void svbox_hr_tramp_dispatch(uint64_t slotOrPc, TrampSavedState* st); */
    mov     x0, x16
    mov     x1, sp
    bl      svbox_hr_tramp_dispatch

    /* Restore return values + callee-saved registers */
    ldr     x16, [sp, #304]         /* exit_br_pc: 0 = normal RET, non-zero = continuation BR! */
    cbnz    x16, .Ltramp_cont_exit

    ldr     x11, [sp, #296]         /* tstack_slot ptr */
    ldr     w9, [sp, #288]
    ldr     w10, [sp, #292]
    mrs     x12, fpsr
    cmp     w12, w9
    b.eq    1f
    msr     fpsr, x9
1:
    mrs     x12, fpcr
    cmp     w12, w10
    b.eq    2f
    msr     fpcr, x10
2:

    ldp     q0,  q1,  [sp, #320]
    ldp     q2,  q3,  [sp, #352]
    ldp     q4,  q5,  [sp, #384]
    ldp     q6,  q7,  [sp, #416]
    ldp     q8,  q9,  [sp, #448]
    ldp     q10, q11, [sp, #480]
    ldp     q12, q13, [sp, #512]
    ldp     q14, q15, [sp, #544]

    ldp     x0,  x1,  [sp, #0]
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #280]         /* native caller LR */
    ldr     x14, [sp, #248]         /* guest_sp */

    /* Pop BridgeStack frame (restore cur_sp) */
    add     x12, sp, #1024
    str     x12, [x11, #8]
    mov     sp, x14
    ret

.Ltramp_cont_exit:
    /* Continuation exit: restore full guest register file + NZCV + V0..V31,
     * switch back to guest_sp, pop BridgeStack safely, and BR x16 (signed target)!
     * Scratch x14=tstack_slot, x15=restored cur_sp, x16=exit_br_pc, x17=guest_sp. */
    ldr     w9, [sp, #272]
    msr     nzcv, x9
    ldr     w9, [sp, #288]
    ldr     w10, [sp, #292]
    msr     fpsr, x9
    msr     fpcr, x10

    ldp     q0,  q1,  [sp, #320]
    ldp     q2,  q3,  [sp, #352]
    ldp     q4,  q5,  [sp, #384]
    ldp     q6,  q7,  [sp, #416]
    ldp     q8,  q9,  [sp, #448]
    ldp     q10, q11, [sp, #480]
    ldp     q12, q13, [sp, #512]
    ldp     q14, q15, [sp, #544]
    ldp     q16, q17, [sp, #576]
    ldp     q18, q19, [sp, #608]
    ldp     q20, q21, [sp, #640]
    ldp     q22, q23, [sp, #672]
    ldp     q24, q25, [sp, #704]
    ldp     q26, q27, [sp, #736]
    ldp     q28, q29, [sp, #768]
    ldp     q30, q31, [sp, #800]

    ldp     x0,  x1,  [sp, #0]
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldr     x12, [sp, #96]
    ldr     x17, [sp, #136]         /* restore authentic guest x17 (ART IMT hidden ArtMethod*!) */
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldp     x30, x13, [sp, #240]    /* x30 = guest LR, x13 = guest_sp */
    ldr     x14, [sp, #296]         /* tstack_slot ptr */
    add     x15, sp, #1024          /* restored cur_sp */
    mov     sp, x13                 /* switch off BridgeStack FIRST (async-signal-safe!) */
    str     x15, [x14, #8]          /* publish popped cur_sp */
    br      x16

.Ltramp_slow_tstack:
    /* Cold path (once per thread): temporarily spill arg regs on guest stack,
     * call svbox_hr_get_thread_stack(tpidr) -> ThreadBridgeStack* in x0. */
    stp     x29, x30, [sp, #-256]!
    mov     x29, sp
    stp     x0,  x1,  [sp, #16]
    stp     x2,  x3,  [sp, #32]
    stp     x4,  x5,  [sp, #48]
    stp     x6,  x7,  [sp, #64]
    stp     x8,  x16, [sp, #80]
    stp     q0,  q1,  [sp, #96]
    stp     q2,  q3,  [sp, #128]
    stp     q4,  q5,  [sp, #160]
    stp     q6,  q7,  [sp, #192]
    str     x18, [sp, #224]

    mrs     x0, tpidr_el0
    bl      svbox_hr_get_thread_stack
    mov     x11, x0

    ldr     x18, [sp, #224]
    ldp     q6,  q7,  [sp, #192]
    ldp     q4,  q5,  [sp, #160]
    ldp     q2,  q3,  [sp, #128]
    ldp     q0,  q1,  [sp, #96]
    ldp     x8,  x16, [sp, #80]
    ldp     x6,  x7,  [sp, #64]
    ldp     x4,  x5,  [sp, #48]
    ldp     x2,  x3,  [sp, #32]
    ldp     x0,  x1,  [sp, #16]
    ldp     x29, x30, [sp], #256
    b       .Ltramp_have_slot

/* ==========================================================================
 * 32,768 Static Pre-Signed 8-Byte Trampoline Entry Stubs (256 KiB total)
 * ========================================================================== */
.align 12
.global svbox_tramp_pool_start
.hidden svbox_tramp_pool_start
svbox_tramp_pool_start:
.set _tramp_idx, 0
.rept 32768
    movz    x16, #_tramp_idx
    b       svbox_tramp_common
.set _tramp_idx, _tramp_idx + 1
.endr
.global svbox_tramp_pool_end
.hidden svbox_tramp_pool_end
svbox_tramp_pool_end:
