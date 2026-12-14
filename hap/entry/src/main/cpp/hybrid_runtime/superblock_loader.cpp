/* SPDX-License-Identifier: MIT */
/* Zero-libc freestanding signed PIE loader for the independent
 * libsvbox_superblocks.so module (SvboxSuperblockPackV1 C ABI).
 *
 * Search order (supports independent HarmonyOS HSP upgrade override):
 *   1. /data/storage/el1/bundle/superblock_pack/libs/arm64/libsvbox_superblocks.so
 *   2. /data/storage/el1/bundle/libs/arm64/libsvbox_superblocks.so
 *
 * Pure-data OTA hot-update rules path passed to the pack:
 *   /data/storage/el2/base/files/superblocks/rules.sbpack */
#include "hybrid_internal.h"
#include "superblock_abi.h"

namespace svbox_hr {

namespace {

static const char* const kSuperblockPackCandidates[] = {
    "/data/storage/el1/bundle/superblock_pack/libs/arm64/libsvbox_superblocks.so",
    "/data/storage/el1/bundle/libs/arm64/libsvbox_superblocks.so",
};

static const char* const kOtaRulesDefaultPath =
    "/data/storage/el2/base/files/superblocks/rules.sbpack";

static HrLock g_sb_load_lock{};
static int g_sb_load_state = 0; // 0 = unloaded, 1 = loaded, -1 = unavailable
static const SvboxSuperblockPackV1* g_sb_pack = nullptr;
static SvboxSbHostApiV1 g_sb_host_api{};

static bool sbPreadExact(int fd, void* dst, size_t len, uint64_t off) {
    if (!g_api || !g_api->raw_syscall) return false;
    auto* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        long r = g_api->raw_syscall(__NR_pread64, fd, reinterpret_cast<long>(p + done),
                                    static_cast<long>(len - done),
                                    static_cast<long>(off + done), 0, 0);
        if (r == -4 /* EINTR */) continue;
        if (r <= 0) return false;
        done += static_cast<size_t>(r);
    }
    return true;
}

static void populateHostApi(SvboxSbHostApiV1& api) {
    b_memset(&api, 0, sizeof(api));
    api.abi_version = SVBOX_SB_ABI_VERSION;
    api.struct_size = sizeof(SvboxSbHostApiV1);
    api.raw_syscall = g_api ? g_api->raw_syscall : nullptr;
    api.log_event   = g_api ? g_api->log_event : nullptr;
    api.ota_rules_path = kOtaRulesDefaultPath;

    auto& o = api.ops;
    o.op_ext_superblock      = IR_EXT_SUPERBLOCK;
    o.op_fallback            = IR_FALLBACK;
    o.op_page_end            = IR_PAGE_END;
    o.op_add_imm64           = IR_ADD_IMM64;
    o.op_add_imm32           = IR_ADD_IMM32;
    o.op_sub_imm64           = IR_SUB_IMM64;
    o.op_sub_imm32           = IR_SUB_IMM32;
    o.op_adds_imm64          = IR_ADDS_IMM64;
    o.op_subs_imm64          = IR_SUBS_IMM64;
    o.op_adds_imm32          = IR_ADDS_IMM32;
    o.op_subs_imm32          = IR_SUBS_IMM32;
    o.op_add_reg64           = IR_ADD_REG64;
    o.op_sub_reg64           = IR_SUB_REG64;
    o.op_add_reg32           = IR_ADD_REG32;
    o.op_sub_reg32           = IR_SUB_REG32;
    o.op_and_reg64           = IR_AND_REG64;
    o.op_orr_reg64           = IR_ORR_REG64;
    o.op_eor_reg64           = IR_EOR_REG64;
    o.op_and_reg32           = IR_AND_REG32;
    o.op_orr_reg32           = IR_ORR_REG32;
    o.op_eor_reg32           = IR_EOR_REG32;
    o.op_ldr8_reg            = IR_LDR8_REG;
    o.op_str8_reg            = IR_STR8_REG;
    o.op_ldr32_reg           = IR_LDR32_REG;
    o.op_str32_reg           = IR_STR32_REG;
    o.op_ldr64_reg           = IR_LDR64_REG;
    o.op_str64_reg           = IR_STR64_REG;
    o.op_ldr8_post           = IR_LDR8_IMM;
    o.op_str8_post           = IR_STR8_IMM;
    o.op_ldr32_post          = IR_LDR32_POST;
    o.op_str32_post          = IR_STR32_POST;
    o.op_ldr64_post          = IR_LDR64_POST;
    o.op_str64_post          = IR_STR64_POST;
    o.op_ldr8_imm            = IR_LDR8_IMM;
    o.op_str8_imm            = IR_STR8_IMM;
    o.op_ldr32_imm           = IR_LDR32_IMM;
    o.op_str32_imm           = IR_STR32_IMM;
    o.op_ldr64_imm           = IR_LDR64_IMM;
    o.op_str64_imm           = IR_STR64_IMM;
    o.op_ldrs_imm            = IR_LDRS_IMM;
    o.op_ldrs_post           = IR_LDRS_IMM;
    o.op_fmadd_s             = IR_FMADD_S;
    o.op_ldpq_imm            = IR_LDPQ_IMM;
    o.op_stpq_imm            = IR_STPQ_IMM;
    o.op_eor_16b             = IR_EOR_16B;
    o.op_sb_cmp_reg64_bcond  = IR_SB_CMP_REG64_BCOND;
    o.op_sb_cmp_reg32_bcond  = IR_SB_CMP_REG32_BCOND;
    o.op_sb_subs_imm64_bcond = IR_SB_SUBS_IMM64_BCOND;
    o.op_sb_subs_imm32_bcond = IR_SB_SUBS_IMM32_BCOND;
    o.op_bcond               = IR_BCOND;
    o.op_cbz64               = IR_CBZ64;
    o.op_cbnz64              = IR_CBNZ64;
    o.op_cbz32               = IR_CBZ32;
    o.op_cbnz32              = IR_CBNZ32;
    o.op_b                   = IR_B;
    o.op_bl                  = IR_BL;
    o.op_ret                 = IR_RET;
    api.fast_native_call     = svboxHrFastNativeCall;
    api.resolve_fast_native  = svboxHrResolveFastNative;
    api.fast_arena_malloc    = arenaFastMallocReg;
    api.fast_arena_free      = arenaFastFreeReg;
    api.is_live_aot_kernel   = svboxHrIsLiveAotKernel;
    api.promote_hot_func     = svboxHrPromoteHotFunc;
}

static const SvboxSuperblockPackV1* tryLoadPieElf(const char* path) {
    if (!path || !g_api || !g_api->raw_syscall) return nullptr;
    long fd = g_api->raw_syscall(__NR_openat, -100 /* AT_FDCWD */,
                                 reinterpret_cast<long>(path),
                                 0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0);
    if (fd < 0) return nullptr;

    Elf64_Ehdr eh;
    if (!sbPreadExact(static_cast<int>(fd), &eh, sizeof(eh), 0) ||
        eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F' ||
        eh.e_ident[4] != ELFCLASS64 || eh.e_phnum == 0 || eh.e_phnum > 16) {
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return nullptr;
    }

    Elf64_Phdr phs[16];
    if (!sbPreadExact(static_cast<int>(fd), phs, sizeof(Elf64_Phdr) * eh.e_phnum, eh.e_phoff)) {
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return nullptr;
    }

    uintptr_t minVa = ~static_cast<uintptr_t>(0), maxVa = 0, dynVa = 0;
    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        if (phs[i].p_type == PT_LOAD) {
            uintptr_t lo = static_cast<uintptr_t>(phs[i].p_vaddr & ~4095ULL);
            uintptr_t hi = static_cast<uintptr_t>((phs[i].p_vaddr + phs[i].p_memsz + 4095ULL) & ~4095ULL);
            if (lo < minVa) minVa = lo;
            if (hi > maxVa) maxVa = hi;
        } else if (phs[i].p_type == PT_DYNAMIC) {
            dynVa = static_cast<uintptr_t>(phs[i].p_vaddr);
        }
    }
    if (minVa >= maxVa || (maxVa - minVa) > (32UL << 20)) {
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return nullptr;
    }

    size_t span = static_cast<size_t>(maxVa - minVa);
    long baseR = g_api->raw_syscall(__NR_mmap, 0, static_cast<long>(span),
                                    0 /* PROT_NONE */, 0x22 /* MAP_PRIVATE|MAP_ANON */, -1, 0);
    if (static_cast<unsigned long>(baseR) >= static_cast<unsigned long>(-4095L)) {
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return nullptr;
    }

    uintptr_t loadBias = static_cast<uintptr_t>(baseR) - minVa;
    bool mapOk = true;
    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        if (phs[i].p_type != PT_LOAD || phs[i].p_memsz == 0) continue;
        uintptr_t vLo = static_cast<uintptr_t>(phs[i].p_vaddr & ~4095ULL);
        uintptr_t vHi = static_cast<uintptr_t>((phs[i].p_vaddr + phs[i].p_memsz + 4095ULL) & ~4095ULL);
        uintptr_t dst = loadBias + vLo;
        size_t slen = static_cast<size_t>(vHi - vLo);
        int prot = 0;
        if (phs[i].p_flags & PF_R) prot |= 1;
        if (phs[i].p_flags & PF_W) prot |= 2;
        if (phs[i].p_flags & PF_X) prot |= 4;

        if (!(prot & 2)) {
            // Direct signed file-backed RX/RO mapping (100% 0-WCM compliant!)
            uint64_t fOff = phs[i].p_offset & ~4095ULL;
            long mr = g_api->raw_syscall(__NR_mmap, static_cast<long>(dst), static_cast<long>(slen),
                                         prot, 0x12 /* MAP_PRIVATE|MAP_FIXED */, fd, static_cast<long>(fOff));
            if (static_cast<unsigned long>(mr) >= static_cast<unsigned long>(-4095L)) {
                mapOk = false;
                break;
            }
        } else {
            long mr = g_api->raw_syscall(__NR_mmap, static_cast<long>(dst), static_cast<long>(slen),
                                         3 /* PROT_READ|PROT_WRITE */,
                                         0x32 /* MAP_PRIVATE|MAP_ANON|MAP_FIXED */, -1, 0);
            if (static_cast<unsigned long>(mr) >= static_cast<unsigned long>(-4095L)) {
                mapOk = false;
                break;
            }
            if (phs[i].p_filesz > 0 &&
                !sbPreadExact(static_cast<int>(fd),
                              reinterpret_cast<void*>(loadBias + phs[i].p_vaddr),
                              static_cast<size_t>(phs[i].p_filesz), phs[i].p_offset)) {
                mapOk = false;
                break;
            }
        }
    }
    g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);

    if (!mapOk) {
        g_api->raw_syscall(__NR_munmap, baseR, static_cast<long>(span), 0, 0, 0, 0);
        return nullptr;
    }

    // Apply DT_RELA R_AARCH64_RELATIVE relocations
    if (dynVa) {
        const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(loadBias + dynVa);
        uintptr_t relaVa = 0;
        size_t relaSz = 0;
        for (size_t i = 0; dyn[i].d_tag != DT_NULL && i < 128u; ++i) {
            if (dyn[i].d_tag == DT_RELA) relaVa = static_cast<uintptr_t>(dyn[i].d_un.d_ptr);
            else if (dyn[i].d_tag == DT_RELASZ) relaSz = static_cast<size_t>(dyn[i].d_un.d_val);
        }
        if (relaVa && relaSz) {
            const auto* rela = reinterpret_cast<const Elf64_Rela*>(loadBias + relaVa);
            size_t cnt = relaSz / sizeof(Elf64_Rela);
            for (size_t i = 0; i < cnt; ++i) {
                if ((rela[i].r_info & 0xFFFFFFFFULL) == 1027u /* R_AARCH64_RELATIVE */) {
                    *reinterpret_cast<uintptr_t*>(loadBias + rela[i].r_offset) =
                        loadBias + static_cast<uintptr_t>(rela[i].r_addend);
                }
            }
        }
    }

    auto entryFn = reinterpret_cast<SvboxSbEntryFn>(loadBias + eh.e_entry);
    populateHostApi(g_sb_host_api);
    const SvboxSuperblockPackV1* pack = entryFn(&g_sb_host_api);
    if (!pack || pack->abi_version != SVBOX_SB_ABI_VERSION ||
        pack->struct_size < sizeof(SvboxSuperblockPackV1)) {
        g_api->raw_syscall(__NR_munmap, baseR, static_cast<long>(span), 0, 0, 0, 0);
        return nullptr;
    }
    if (g_api->log_event) {
        g_api->log_event("SB_PACK_LOADED", path, pack->pack_version, pack->capabilities);
    }
    return pack;
}

static bool builtinContainsCi(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    for (size_t i = 0; hay[i]; ++i) {
        size_t j = 0;
        while (needle[j] && hay[i + j]) {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
            if (a != b) break;
            ++j;
        }
        if (!needle[j]) return true;
    }
    return false;
}

} // namespace

bool superblockPackEnsureLoaded() {
    int st = __atomic_load_n(&g_sb_load_state, __ATOMIC_ACQUIRE);
    if (st != 0) return st > 0;
    lock_acquire(&g_sb_load_lock);
    st = __atomic_load_n(&g_sb_load_state, __ATOMIC_ACQUIRE);
    if (st != 0) {
        lock_release(&g_sb_load_lock);
        return st > 0;
    }
    const SvboxSuperblockPackV1* pack = nullptr;
    for (const char* path : kSuperblockPackCandidates) {
        pack = tryLoadPieElf(path);
        if (pack) break;
    }
    g_sb_pack = pack;
    __atomic_store_n(&g_sb_load_state, pack ? 1 : -1, __ATOMIC_RELEASE);
    lock_release(&g_sb_load_lock);
    return pack != nullptr;
}

void superblockPackOptimizePage(IrInsn* insns, uint32_t count,
                                uint64_t pageVa, uint64_t rangeLo, uint64_t rangeHi) {
    if (!superblockPackEnsureLoaded() || !g_sb_pack || !g_sb_pack->optimize_page) return;
    hybrid_exec_range rng;
    if (inUnsignedRanges(pageVa, &rng)) {
        rangeLo = static_cast<uint64_t>(rng.lo);
        rangeHi = static_cast<uint64_t>(rng.hi);
    }
    g_sb_pack->optimize_page(reinterpret_cast<SvboxSbIrInsn*>(insns), count,
                             pageVa, rangeLo, rangeHi);
}

void superblockPackInvalidateRange(uintptr_t lo, uintptr_t hi) {
    if (__atomic_load_n(&g_sb_load_state, __ATOMIC_ACQUIRE) <= 0 ||
        !g_sb_pack || !g_sb_pack->invalidate_range) return;
    g_sb_pack->invalidate_range(static_cast<uint64_t>(lo), static_cast<uint64_t>(hi));
}

bool superblockPackShouldSkipRegNat(const char* soPath) {
    if (superblockPackEnsureLoaded() && g_sb_pack && g_sb_pack->should_skip_register_natives) {
        return g_sb_pack->should_skip_register_natives(soPath) != 0;
    }
    // Fallback conservative denylist if pack is absent
    if (!soPath || !soPath[0]) return true;
    return builtinContainsCi(soPath, "stubapp") ||
           builtinContainsCi(soPath, "libnesec") ||
           builtinContainsCi(soPath, "libjiagu") ||
           builtinContainsCi(soPath, "dexhelper") ||
           builtinContainsCi(soPath, "txshield") ||
           builtinContainsCi(soPath, "secneo");
}

bool superblockPackGetStats(SvboxSbStatsV1* out) {
    if (!out || __atomic_load_n(&g_sb_load_state, __ATOMIC_ACQUIRE) <= 0 ||
        !g_sb_pack || !g_sb_pack->get_stats) return false;
    out->struct_size = sizeof(SvboxSbStatsV1);
    g_sb_pack->get_stats(out);
    return true;
}

extern "C" int svbox_hr_ext_superblock_dispatch(AsmExecCtx* ctx, const IrInsn* ins) {
    if (__builtin_expect(!g_sb_pack || !g_sb_pack->exec_ext_superblock, 0)) {
        return svbox_hr_asm_fallback(ctx);
    }
    int rc = g_sb_pack->exec_ext_superblock(
        reinterpret_cast<SvboxSbExecCtx*>(ctx),
        reinterpret_cast<const SvboxSbIrInsn*>(ins));
    if (rc == SVBOX_SB_EXEC_FALLBACK) {
        return svbox_hr_asm_fallback(ctx);
    }
    return rc; // 0 = branch to ctx->curPc, 1 = slow retarget
}

} // namespace svbox_hr
