/* SPDX-License-Identifier: MIT */
/* Stable C ABI v1 between stable core (libsvbox_hybrid_bridge.so) and the
 * independently-upgradeable pre-signed superblock module (libsvbox_superblocks.so).
 *
 * Strictly freestanding, zero C++ ABI dependency, POD layout with explicit
 * version and struct_size fields for forward/backward compatibility. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SVBOX_SB_ABI_VERSION 1u
#define SVBOX_SB_OTA_MAGIC   0x4B504253u /* "SBPK" */

/* Capability flags advertised by libsvbox_superblocks.so */
#define SVBOX_SB_CAP_LOOP_KERNELS    (1u << 0)
#define SVBOX_SB_CAP_MUSTTAIL_BLOCKS (1u << 1)
#define SVBOX_SB_CAP_OTA_RULES       (1u << 2)
#define SVBOX_SB_CAP_REGNAT_POLICY   (1u << 3)

/* Return codes from exec_ext_superblock() */
#define SVBOX_SB_EXEC_BRANCH_PC   0   /* Jump to ctx->cur_pc (fast in-core branch) */
#define SVBOX_SB_EXEC_RETARGET    1   /* Slow retarget / native exit via ctx->cur_pc */
#define SVBOX_SB_EXEC_FALLBACK   -1   /* Kernel declined: execute original instruction */

/* Mirror of bridge IrInsn (16 bytes, ABI-frozen) */
typedef struct SvboxSbIrInsn {
    uint16_t asmOp;
    uint8_t  rd;
    uint8_t  rn;
    uint8_t  rm;
    uint8_t  aux;
    uint8_t  aux2;
    uint8_t  aux3;
    int64_t  imm;
} SvboxSbIrInsn;

/* Mirror of bridge IrFaultCursor */
typedef struct SvboxSbFaultCursor {
    volatile uint64_t pageBase;
    const SvboxSbIrInsn* volatile pageIr;
    const SvboxSbIrInsn* volatile curIns;
} SvboxSbFaultCursor;

/* Execution context passed directly from asm_exec_core.S (layout matches AsmExecCtx!) */
typedef struct SvboxSbExecCtx {
    uint64_t* reg;                /* +0:   reg[34] (0..30=X0..X30, 31=SP, 32=0, 33=sink) */
    uint64_t  curPc;              /* +8:   current / next target PC */
    uint64_t  nzcv;               /* +16:  guest NZCV in bits [31:28] */
    void*     cpu;                /* +24:  opaque Arm64CpuState* */
    uint8_t*  vregs;              /* +32:  32 x 16-byte NEON/FP register file */
    SvboxSbFaultCursor* faultCur; /* +40:  exact fault cursor */
    uint64_t  pageBase;           /* +48:  current 4 KiB page VA */
    const SvboxSbIrInsn* pageIr;  /* +56:  current page's IrInsn array */
    uintptr_t curRangeLo;         /* +64:  current unsigned exec range lo */
    uintptr_t curRangeHi;         /* +72:  current unsigned exec range hi */
    uint64_t  stopSentinel;       /* +80:  stop sentinel PC (or 0) */
    void*     sigGuard;           /* +88:  opaque AsyncSigGuard* */
    uint32_t  onBridgeStack;      /* +96:  1 if running on BridgeStack */
    uint32_t  hasL2b;             /* +100 */
    uint32_t  branchTicks;        /* +104: loop/branch tick counter */
    int32_t   exitCode;           /* +108 */
    uint64_t  sigCtxAddr;         /* +112 */
} SvboxSbExecCtx;

/* Telemetry exported by superblock_pack */
typedef struct SvboxSbStatsV1 {
    uint32_t struct_size;
    uint32_t ota_pack_version;
    uint64_t loop_kernels_matched;
    uint64_t loop_kernel_hits;
    uint64_t musttail_blocks_built;
    uint64_t musttail_block_hits;
    uint64_t musttail_insns_exec;
    uint64_t regnat_denied_count;
    uint64_t regnat_allowed_count;
    uint64_t ota_rules_loaded;
} SvboxSbStatsV1;

/* Stable IrOp constants needed by page_optimizer / musttail_engine (must match hybrid_internal.h!) */
typedef struct SvboxSbOpIdsV1 {
    uint16_t op_ext_superblock;
    uint16_t op_fallback;
    uint16_t op_page_end;
    uint16_t op_add_imm64;
    uint16_t op_add_imm32;
    uint16_t op_sub_imm64;
    uint16_t op_sub_imm32;
    uint16_t op_adds_imm64;
    uint16_t op_subs_imm64;
    uint16_t op_adds_imm32;
    uint16_t op_subs_imm32;
    uint16_t op_add_reg64;
    uint16_t op_sub_reg64;
    uint16_t op_add_reg32;
    uint16_t op_sub_reg32;
    uint16_t op_and_reg64;
    uint16_t op_orr_reg64;
    uint16_t op_eor_reg64;
    uint16_t op_and_reg32;
    uint16_t op_orr_reg32;
    uint16_t op_eor_reg32;
    uint16_t op_ldr8_reg;
    uint16_t op_str8_reg;
    uint16_t op_ldr32_reg;
    uint16_t op_str32_reg;
    uint16_t op_ldr64_reg;
    uint16_t op_str64_reg;
    uint16_t op_ldr8_post;
    uint16_t op_str8_post;
    uint16_t op_ldr32_post;
    uint16_t op_str32_post;
    uint16_t op_ldr64_post;
    uint16_t op_str64_post;
    uint16_t op_ldr8_imm;
    uint16_t op_str8_imm;
    uint16_t op_ldr32_imm;
    uint16_t op_str32_imm;
    uint16_t op_ldr64_imm;
    uint16_t op_str64_imm;
    uint16_t op_ldrs_imm;
    uint16_t op_ldrs_post;
    uint16_t op_fmadd_s;
    uint16_t op_ldpq_imm;
    uint16_t op_stpq_imm;
    uint16_t op_eor_16b;
    uint16_t op_sb_cmp_reg64_bcond;
    uint16_t op_sb_cmp_reg32_bcond;
    uint16_t op_sb_subs_imm64_bcond;
    uint16_t op_sb_subs_imm32_bcond;
    uint16_t op_bcond;
    uint16_t op_cbz64;
    uint16_t op_cbnz64;
    uint16_t op_cbz32;
    uint16_t op_cbnz32;
    uint16_t op_b;
    uint16_t op_bl;
    uint16_t op_ret;
} SvboxSbOpIdsV1;

/* Host API supplied by libsvbox_hybrid_bridge.so when initializing the pack */
typedef struct SvboxSbHostApiV1 {
    uint32_t abi_version;
    uint32_t struct_size;
    long (*raw_syscall)(long nr, long a1, long a2, long a3, long a4, long a5, long a6);
    void (*log_event)(const char* tag, const char* path, uint64_t a, uint64_t b);
    const char* ota_rules_path; /* e.g. "/data/storage/el2/base/files/superblocks/rules.sbpack" */
    SvboxSbOpIdsV1 ops;
    /* Wave 3: Fast in-place native libc/allocator call directly from musttail (zero engine exit!) */
    int (*fast_native_call)(uint64_t target_pc, uint64_t* reg, uint8_t* vregs);
    /* Wave 4: Direct specialized PLT allocator dispatch (zero lookupNativeFast / ldar!) */
    uint8_t (*resolve_fast_native)(uint64_t target_pc); /* 1=arena_malloc, 2=arena_free, 0=generic */
    int (*fast_arena_malloc)(uint64_t* reg);
    int (*fast_arena_free)(uint64_t* reg);
    /* Wave 5: Query whether a cross-page BL/BLR target is a live FORT AOT/L3v2 kernel.
     * Returns: 1 = live kernel (retarget to FORT AOT/L3v2), 2 = cold chunk/compiling (chain this call),
     *          0 = permanently not a live kernel (cache direct musttail chain!). */
    int (*is_live_aot_kernel)(uint64_t target_pc);
    /* Stage 3: MT-SB hot-target promotion to async FORT L3v2 Wasm JIT (SIMD128 + mem1 stack):
     * Returns: 1 = L3v2 ready now (clear chainTgt & retarget), 0 = async compiling, -1 = permanently skip. */
    int (*promote_hot_func)(uint64_t target_pc);
} SvboxSbHostApiV1;

/* Exported interface table returned by _start_superblocks() */
typedef struct SvboxSuperblockPackV1 {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t pack_version;
    uint32_t capabilities;
    const char* pack_name;

    /* Called once per decoded 4 KiB page to recognize loops & compile musttail blocks */
    void (*optimize_page)(SvboxSbIrInsn* insns, uint32_t count,
                          uint64_t page_va, uint64_t range_lo, uint64_t range_hi);

    /* Called from asm_exec_core.S on IR_EXT_SUPERBLOCK */
    int (*exec_ext_superblock)(SvboxSbExecCtx* ctx, const SvboxSbIrInsn* ins);

    /* Called on munmap / page cache invalidation */
    void (*invalidate_range)(uint64_t lo, uint64_t hi);

    /* Per-.so RegisterNatives policy (1 = skip wrapping for protector/anti-tamper .so, 0 = wrap!) */
    int (*should_skip_register_natives)(const char* so_path);

    /* Reload pure-data OTA rules pack (returns 0 on success, <0 on error/rollback) */
    int (*reload_ota_rules)(const char* rules_path);

    /* Query live superblock execution statistics */
    void (*get_stats)(SvboxSbStatsV1* out);
} SvboxSuperblockPackV1;

/* Freestanding PIE entry point signature of libsvbox_superblocks.so */
typedef const SvboxSuperblockPackV1* (*SvboxSbEntryFn)(const SvboxSbHostApiV1* host);

/* OTA rules.sbpack binary header */
typedef struct SvboxSbOtaHeader {
    uint32_t magic;        /* SVBOX_SB_OTA_MAGIC ("SBPK") */
    uint16_t abi_version;  /* 1 */
    uint16_t flags;
    uint32_t pack_version;
    uint32_t crc32;
    uint32_t num_records;
    uint32_t reserved[3];
} SvboxSbOtaHeader;

/* OTA TLV record types */
#define SVBOX_SB_OTA_REC_REGNAT_DENY   1u /* UTF-8 substring of .so path to skip RegisterNatives wrap */
#define SVBOX_SB_OTA_REC_REGNAT_ALLOW  2u /* UTF-8 substring overriding a deny rule */
#define SVBOX_SB_OTA_REC_TUNING_U32    3u /* uint32_t key_id + uint32_t value */

/* Tuning keys for SVBOX_SB_OTA_REC_TUNING_U32 */
#define SVBOX_SB_TUNE_ENABLE_MUSTTAIL  1u /* 0/1 */
#define SVBOX_SB_TUNE_ENABLE_LOOPS     2u /* 0/1 */
#define SVBOX_SB_TUNE_MAX_CHAIN_BLOCKS 3u /* 1..32, default 16 */
#define SVBOX_SB_TUNE_MIN_BLOCK_INSNS  4u /* 2..16, default 3 */

#ifdef __cplusplus
}
#endif
