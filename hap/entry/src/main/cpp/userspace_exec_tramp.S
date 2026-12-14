/* Position-independent AArch64 userspace static-ELF loader trampoline.
 * Copied into a dedicated 4 KiB page outside both parent VMAs and the target
 * static ELF, then called as: void tramp(struct TrampPlan *plan).
 *
 * Uses ONLY registers and raw AArch64 svc #0 syscalls; zero globals, zero
 * literal pools, zero libc references.
 */

.text
.align 4
.global userspace_exec_tramp_start
.global userspace_exec_tramp_end
.hidden userspace_exec_tramp_start
.hidden userspace_exec_tramp_end

userspace_exec_tramp_start:
    /* x19 = TrampPlan * (lives inside the new child stack) */
    mov     x19, x0

    /* Switch SP immediately to work_sp inside new child stack */
    ldr     x0, [x19, #0]
    mov     sp, x0

    /* ------------------------------------------------------------
     * Phase 1: munmap() all recorded parent VMAs
     * ------------------------------------------------------------ */
    ldr     x20, [x19, #48]     /* unmap_ptr */
    ldr     x21, [x19, #56]     /* unmap_count */
.Lunmap_loop:
    cbz     x21, .Lunmap_done
    ldp     x0, x1, [x20], #16  /* addr, len */
    mov     x8, #215            /* __NR_munmap */
    svc     #0
    sub     x21, x21, #1
    b       .Lunmap_loop
.Lunmap_done:

    /* ------------------------------------------------------------
     * Phase 2: Explicitly clear target bounding range, then mmap()
     *          [map_base, map_base + map_len) as RW anonymous memory
     *          (zeros .bss automatically).
     * ------------------------------------------------------------ */
    ldr     x0, [x19, #32]      /* map_base */
    ldr     x1, [x19, #40]      /* map_len */
    mov     x8, #215            /* __NR_munmap */
    svc     #0

    ldr     x0, [x19, #32]      /* map_base */
    ldr     x1, [x19, #40]      /* map_len */
    mov     x2, #3              /* PROT_READ | PROT_WRITE */
    mov     x3, #0x32           /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED */
    mov     x4, #-1             /* fd = -1 */
    mov     x5, #0              /* offset = 0 */
    mov     x8, #222            /* __NR_mmap */
    svc     #0
    ldr     x9, [x19, #32]
    cmp     x0, x9
    b.ne    .Lfail_mmap

    /* ------------------------------------------------------------
     * Phase 3: Map non-writable direct_ok segments directly from
     *          elf_fd via MAP_PRIVATE|MAP_FIXED (zero W^X/mprotect),
     *          or pread64() segment bytes for RW/fallback segments.
     *          TrampSeg (48 bytes):
     *            +0: file_off, +8: vaddr, +16: filesz, +24: memsz,
     *            +32: prot, +40: direct_ok
     * ------------------------------------------------------------ */
    ldr     x20, [x19, #64]     /* seg_ptr */
    ldr     x21, [x19, #72]     /* seg_count */
    ldr     x22, [x19, #24]     /* elf_fd */
.Lseg_loop:
    cbz     x21, .Lseg_done
    ldp     x23, x24, [x20, #0]  /* x23 = file_off, x24 = vaddr */
    ldp     x25, x26, [x20, #16] /* x25 = filesz,   x26 = memsz */
    ldp     x27, x28, [x20, #32] /* x27 = prot,     x28 = direct_ok */
    add     x20, x20, #48
    cbz     x28, .Lread_loop
    /* Direct file-backed MAP_PRIVATE|MAP_FIXED mapping (zero mprotect(+X)).
     * Unmap [plo, phi) from Phase 2's RW anonymous placeholder first so the
     * kernel installs a clean file-backed VMA without partial-replace quirks. */
    and     x9, x24, #~0xfff     /* plo = vaddr & ~4095 */
    add     x10, x24, x26        /* vaddr + memsz */
    add     x10, x10, #0xfff
    and     x10, x10, #~0xfff    /* phi = AlignUp(vaddr + memsz, 4096) */
    sub     x1, x10, x9          /* len = phi - plo */
    mov     x0, x9               /* addr = plo */
    mov     x8, #215             /* __NR_munmap */
    svc     #0
    sub     x1, x10, x9          /* len = phi - plo */
    mov     x0, x9               /* addr = plo */
    mov     x2, x27              /* prot */
    mov     x3, #0x12            /* MAP_PRIVATE | MAP_FIXED */
    mov     x4, x22              /* fd = elf_fd */
    and     x5, x23, #~0xfff     /* offset = file_off & ~4095 */
    mov     x8, #222             /* __NR_mmap */
    svc     #0
    cmp     x0, x9
    b.ne    .Lfail_mmap_seg
    b       .Lseg_next
.Lread_loop:
    cbz     x25, .Lseg_next
    mov     x0, x22             /* fd */
    mov     x1, x24             /* buf */
    mov     x2, x25             /* count */
    mov     x3, x23             /* offset */
    mov     x8, #67             /* __NR_pread64 */
    svc     #0
    /* Retry on -EINTR (-4) */
    cmn     x0, #4
    b.eq    .Lread_loop
    cmp     x0, #0
    b.le    .Lfail_read
    add     x24, x24, x0
    add     x23, x23, x0
    sub     x25, x25, x0
    b       .Lread_loop
.Lseg_next:
    sub     x21, x21, #1
    b       .Lseg_loop
.Lseg_done:

    /* Close elf_fd */
    mov     x0, x22
    mov     x8, #57             /* __NR_close */
    svc     #0

    /* Optional PT_OHOS_RANDOMDATA initialization before mprotect */
    ldr     x9, [x19, #96]      /* rand_vaddr */
    cbz     x9, .Lno_rand
    ldr     x10, [x19, #104]    /* rand_val */
    str     x10, [x9]
.Lno_rand:

    /* ------------------------------------------------------------
     * Phase 4: mprotect() each segment page range + I-cache flush
     *          Fast path tries direct mprotect first (succeeds with
     *          ALLOW_WRITABLE_CODE_MEMORY without calling PR_HM_JIT).
     *          Falls back to PR_HM_JIT window + retry loop only on failure.
     * ------------------------------------------------------------ */
    ldr     x20, [x19, #80]     /* prot_ptr */
    ldr     x21, [x19, #88]     /* prot_count */
.Lprot_loop:
    cbz     x21, .Lprot_done
    ldp     x24, x25, [x20, #0] /* x24 = addr, x25 = len */
    ldr     x26, [x20, #16]     /* x26 = prot */
    add     x20, x20, #24

    mov     x0, x24
    mov     x1, x25
    mov     x2, x26
    mov     x8, #226            /* __NR_mprotect */
    svc     #0
    cbz     x0, .Lmprot_ok
    tst     x26, #4             /* PROT_EXEC? */
    b.eq    .Lfail_mprot

    mov     x27, #32            /* fallback retry budget for PR_HM_JIT race */
.Lmprot_retry:
    movz    x0, #0x6974
    movk    x0, #0x006a, lsl #16 /* PR_HM_JIT = 0x6a6974 */
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    mov     x8, #167            /* __NR_prctl */
    svc     #0

    mov     x0, x24
    mov     x1, x25
    mov     x2, x26
    mov     x8, #226            /* __NR_mprotect */
    svc     #0
    mov     x28, x0             /* save mprotect return code */

    movz    x0, #0x6974
    movk    x0, #0x006a, lsl #16
    mov     x1, #0
    mov     x2, #1              /* close JIT window */
    mov     x3, #0
    mov     x4, #0
    mov     x8, #167            /* __NR_prctl */
    svc     #0

    cbz     x28, .Lmprot_ok
    subs    x27, x27, #1
    b.eq    .Lfail_mprot
    mov     x8, #124            /* __NR_sched_yield */
    svc     #0
    b       .Lmprot_retry
.Lmprot_ok:

    /* Flush D-cache to PoU and invalidate I-cache if PROT_EXEC (bit 2) */
    tst     x26, #4
    b.eq    .Lprot_next

    mrs     x9, ctr_el0
    ubfx    x10, x9, #16, #4    /* DminLine */
    mov     x11, #4
    lsl     x10, x11, x10       /* dline = 4 << DminLine */
    ubfx    x12, x9, #0, #4     /* IminLine */
    lsl     x12, x11, x12       /* iline = 4 << IminLine */

    mov     x13, x24
    add     x14, x24, x25
.Ldc_loop:
    dc      cvau, x13
    add     x13, x13, x10
    cmp     x13, x14
    b.lo    .Ldc_loop
    dsb     ish

    mov     x13, x24
.Lic_loop:
    ic      ivau, x13
    add     x13, x13, x12
    cmp     x13, x14
    b.lo    .Lic_loop
    dsb     ish
    isb

.Lprot_next:
    sub     x21, x21, #1
    b       .Lprot_loop
.Lprot_done:

    /* ------------------------------------------------------------
     * Phase 5: Transfer control to target ELF _start
     * ------------------------------------------------------------ */
    ldr     x0, [x19, #8]       /* init_sp */
    ldr     x30, [x19, #16]     /* entry_pc */
    mov     sp, x0
    mov     x0, #0
    mov     x1, #0
    mov     x2, #0
    mov     x29, #0
    br      x30

.Lfail_mmap:
    neg     x1, x0
    cmp     x1, #60
    b.hi    1f
    add     x0, x1, #160
    b       .Lfail_exit
1:
    mov     x0, #159
    b       .Lfail_exit
.Lfail_mmap_seg:
    neg     x1, x0
    cmp     x1, #30
    b.hi    2f
    add     x0, x1, #220
    b       .Lfail_exit
2:
    mov     x0, #123
    b       .Lfail_exit
.Lfail_read:
    mov     x0, #125
    b       .Lfail_exit
.Lfail_mprot:
    mov     x0, #124
.Lfail_exit:
    mov     x8, #94             /* __NR_exit_group */
    svc     #0
    brk     #0

userspace_exec_tramp_end:

.section .note.GNU-stack,"",@progbits
