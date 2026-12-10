/* SPDX-License-Identifier: MIT */
/* C++ support helpers for the Phase 2 hand-written ARM64 assembly execution core
 * (asm_exec_core.S): page retargeting, zero-SIGSEGV native fast-call dispatch,
 * L2-B dispatch, and rare-instruction fallback. */

#include "hybrid_internal.h"
#include "hybrid_linker.h"

namespace svbox_hr {

extern "C" void svbox_hr_asm_unblock_sigs(AsmExecCtx* ctx) {
    if (!ctx || !ctx->sigGuard) return;
    reinterpret_cast<AsyncSigGuard*>(ctx->sigGuard)->ensureUnblocked();
}

extern "C" int svbox_hr_asm_retarget(AsmExecCtx* ctx) {
    uint64_t* reg = ctx->reg;
    auto& cpu = *reinterpret_cast<arm64_jit::Arm64CpuState*>(ctx->cpu);
    auto* vregs16 = reinterpret_cast<uint8_t (*)[16]>(ctx->vregs);
    auto& sigGuard = *reinterpret_cast<AsyncSigGuard*>(ctx->sigGuard);
    const bool onBridgeStack = (ctx->onBridgeStack != 0u);
    const uint64_t stopSentinel = ctx->stopSentinel;
    uint64_t lastAotSideExitPc = 0ULL;
    uint32_t innerAotBudget = 8u;

    for (;;) {
        uint64_t curPc = ctx->curPc;
        bool skipInnerAotCheck = false;
        if (__builtin_expect(stopSentinel && curPc == stopSentinel, 0)) {
            ctx->exitCode = kIrStopSentinel;
            return 1;
        }
        // Phase 1: unwrap pre-signed trampoline pointer back to guest_pc
        if (__builtin_expect(isTrampAddr(curPc), 0)) {
            curPc = unwrapTrampAddr(curPc);
            ctx->curPc = curPc;
        }
        if (__builtin_expect(curPc < ctx->curRangeLo || curPc >= ctx->curRangeHi, 0)) {
            // Ultra-fast lock-free path for pure in-bridge libc (memcpy/memset/strlen) & 4 GiB Arena
            // allocators (malloc/calloc/realloc/free): when LR is right inside the caller's current
            // unsigned range [curRangeLo, curRangeHi) (99.9% of calls), skip BOTH svbox find_range()
            // locks and path scans! Pure leaf ops run on the bridge stack (zero SP switch, zero ART).
            if (__builtin_expect(stopSentinel != kBsearchRetSentinel &&
                                 reg[30] >= ctx->curRangeLo && reg[30] < ctx->curRangeHi, 1)) {
                uint8_t nfFast = lookupNativeFast(static_cast<uintptr_t>(curPc));
                if (nfFast >= kNfMemcpy && nfFast <= kNfStrncpy) {
                    execInBridgeLibc(nfFast, reg);
                    curPc = reg[30];
                    ctx->curPc = curPc;
                    skipInnerAotCheck = true;
                    goto resume_in_range;
                }
                if (nfFast >= kNfArenaMalloc && nfFast <= kNfArenaCppNew) {
                    if (arenaExecLibcAlloc(nfFast, reg)) {
                        curPc = reg[30];
                        ctx->curPc = curPc;
                        skipInnerAotCheck = true;
                        goto resume_in_range;
                    }
                }
            }
            hybrid_exec_range nr;
            if (!g_api || !g_api->find_range || !g_api->find_range(static_cast<uintptr_t>(curPc), &nr)) {
                // CRITICAL SAFETY GUARD: if we entered via SIGSEGV (onBridgeStack==0) AND the
                // guest itself was already running on sigaltstack (guest_sp within 64 KiB of uc),
                // NEVER switch SP to guest_sp for an inline native call — any SIGSYS or call frame
                // growing down from guest_sp would overwrite payload_call_on_stack's frame on sigaltstack!
                bool guestOnSigAltStack = false;
                if (!onBridgeStack && ctx->sigCtxAddr != 0ULL) {
                    uint64_t diff = (reg[31] >= ctx->sigCtxAddr)
                        ? (reg[31] - ctx->sigCtxAddr)
                        : (ctx->sigCtxAddr - reg[31]);
                    if (diff < 65536ULL) guestOnSigAltStack = true;
                }
                hybrid_exec_range lrRng{};
                const bool lrUnsigned = inUnsignedRanges(reg[30], &lrRng);
                const bool artNeedsAuthLr =
                    lrUnsigned && isArtManagedCallerForLr(lrRng.path, static_cast<uintptr_t>(curPc));
                const bool canFastCall =
                    !guestOnSigAltStack &&
                    !artNeedsAuthLr &&
                    (stopSentinel != kBsearchRetSentinel) &&
                    (lrUnsigned || (onBridgeStack && stopSentinel != 0ULL && reg[30] == stopSentinel));
                if (canFastCall) {
                    uint8_t nf = lookupNativeFast(static_cast<uintptr_t>(curPc));
                    if (nf != kNfNone) {
                        if (nf >= kNfMemcpy && nf <= kNfStrncpy) {
                            execInBridgeLibc(nf, reg);
                            ctx->curPc = reg[30];
                            continue;
                        }
                        if (nf >= kNfArenaMalloc && nf <= kNfArenaCppNew) {
                            if (arenaExecLibcAlloc(nf, reg)) {
                                ctx->curPc = reg[30];
                                continue;
                            }
                            // Arena inactive/full or Scudo-owned pointer: fall back to real native fn
                            if (nf != kNfArenaCppNew || onBridgeStack) {
                                sigGuard.ensureUnblocked();
                                svbox_bridge_call_native_fast(curPc, reg, vregs16);
                                ctx->curPc = reg[30];
                                continue;
                            }
                        }
                        if (nf == kNfSpecial) {
                            sigGuard.ensureUnblocked();
                            if (hybridLinkerInterceptOutbound(static_cast<uintptr_t>(curPc), reg, vregs16, onBridgeStack)) {
                                ctx->curPc = reg[30];
                                continue;
                            }
                        } else if (nf == kNfCallLibart) {
                            sigGuard.ensureUnblocked();
                            if (hybridLinkerInterceptOutbound(static_cast<uintptr_t>(curPc), reg, vregs16, onBridgeStack)) {
                                ctx->curPc = reg[30];
                                continue;
                            }
                            if (onBridgeStack) {
                                svbox_bridge_call_native_fast(curPc, reg, vregs16);
                                ctx->curPc = reg[30];
                                continue;
                            }
                        } else if (nf == kNfCallReentrant) {
                            if (onBridgeStack) {
                                sigGuard.ensureUnblocked();
                                svbox_bridge_call_native_fast(curPc, reg, vregs16);
                                ctx->curPc = reg[30];
                                continue;
                            }
                        } else if (nf == kNfBsearch) {
                            uint64_t key   = reg[0];
                            uint64_t base  = reg[1];
                            uint64_t nmemb = reg[2];
                            uint64_t sz    = reg[3];
                            uint64_t cmpFn = unwrapTrampAddr(reg[4]);
                            if (nmemb == 0 || sz == 0) {
                                reg[0] = 0;
                                ctx->curPc = reg[30];
                                continue;
                            }
                            hybrid_exec_range cmpRng;
                            if (inUnsignedRanges(cmpFn, &cmpRng) && isUnsignedPureLeaf(cmpFn, cmpRng)) {
                                uint64_t savedLr = reg[30];
                                uint64_t lo = 0, hi = nmemb;
                                uint64_t found = 0;
                                while (lo < hi) {
                                    uint64_t mid = lo + ((hi - lo) >> 1);
                                    uint64_t elem = base + mid * sz;
                                    reg[0] = key;
                                    reg[1] = elem;
                                    reg[30] = kBsearchRetSentinel;
                                    AsmExecCtx subCtx = *ctx;
                                    subCtx.curPc = cmpFn;
                                    subCtx.curRangeLo = cmpRng.lo;
                                    subCtx.curRangeHi = cmpRng.hi;
                                    subCtx.hasL2b = 0u;
                                    subCtx.stopSentinel = kBsearchRetSentinel;
                                    int rc = svbox_asm_exec_run(&subCtx);
                                    ctx->nzcv = subCtx.nzcv;
                                    ctx->branchTicks = subCtx.branchTicks;
                                    if (rc != kIrStopSentinel) {
                                        ctx->curPc = subCtx.curPc;
                                        ctx->exitCode = rc;
                                        return 1;
                                    }
                                    int32_t cmp = static_cast<int32_t>(reg[0]);
                                    if (cmp == 0) { found = elem; break; }
                                    if (cmp < 0) hi = mid;
                                    else lo = mid + 1;
                                }
                                reg[0] = found;
                                reg[30] = savedLr;
                                ctx->curPc = savedLr;
                                continue;
                            }
                        } else if (nf == kNfCallNoSpill || nf == kNfCallSpill2) {
                            sigGuard.ensureUnblocked();
                            if (nf == kNfCallSpill2) {
                                svbox_bridge_call_native_fast_spill2(curPc, reg, vregs16);
                            } else {
                                svbox_bridge_call_native_fast(curPc, reg, vregs16);
                            }
                            ctx->curPc = reg[30];
                            continue;
                        }
                    }
                }
                ctx->exitCode = kIrExitToNative;
                return 1;
            }
            ensureRangeScanned(&nr);
            if (onBridgeStack && stopSentinel != kBsearchRetSentinel) {
                maybeMountAotForRange(&nr);
            }
            ctx->curRangeLo = nr.lo;
            ctx->curRangeHi = nr.hi;
            uint32_t hasFlags = (__atomic_load_n(&g_l2b_sym_count, __ATOMIC_RELAXED) > 0u) ? 1u : 0u;
            if (onBridgeStack && stopSentinel != kBsearchRetSentinel && hasMountedAotInRange(nr.lo, nr.hi)) {
                hasFlags |= 2u;
            }
            ctx->hasL2b = hasFlags;
        }

        if (__builtin_expect((ctx->hasL2b & 1u) != 0u, 0)) {
            uint32_t innerL2b = lookupL2bSym(curPc);
            if (innerL2b != kL2bSymNone) {
                sigGuard.ensureUnblocked();
                b_memcpy(cpu.x, reg, sizeof(cpu.x));
                if (ctx->vregs != &cpu.v[0][0]) b_memcpy(cpu.v, ctx->vregs, sizeof(cpu.v));
                cpu.sp = reg[31];
                cpu.pc = curPc;
                cpu.nzcv = static_cast<uint32_t>(ctx->nzcv);
                if (dispatchL2bFromCpu(innerL2b, cpu)) {
                    b_memcpy(reg, cpu.x, sizeof(cpu.x));
                    if (ctx->vregs != &cpu.v[0][0]) b_memcpy(ctx->vregs, cpu.v, sizeof(cpu.v));
                    reg[31] = cpu.sp;
                    ctx->curPc = cpu.pc;
                    ctx->nzcv = cpu.nzcv;
                    continue;
                }
            }
        }

        // Phase 4/5: Inner-call FORT Wasm AOT re-entry from MT-SB / BL / BLR!
        if (__builtin_expect(!skipInnerAotCheck && (ctx->hasL2b & 2u) != 0u && curPc != lastAotSideExitPc && innerAotBudget > 0u, 0)) {
            uint64_t nextPc = curPc;
            uint64_t nextNzcv = ctx->nzcv;
            if (ctx->vregs != &cpu.v[0][0]) b_memcpy(cpu.v, ctx->vregs, sizeof(cpu.v));
            int aotRc = dispatchMountedAotInner(reg, nextPc, nextNzcv, cpu, sigGuard);
            if (aotRc != 0) {
                if (ctx->vregs != &cpu.v[0][0]) b_memcpy(ctx->vregs, cpu.v, sizeof(cpu.v));
                ctx->curPc = nextPc;
                ctx->nzcv = nextNzcv;
                if (aotRc == 1) {
                    lastAotSideExitPc = 0ULL;
                } else {
                    lastAotSideExitPc = curPc;
                    --innerAotBudget;
                }
                continue;
            }
        }

    resume_in_range:
        if (__builtin_expect(skipInnerAotCheck && ctx->pageIr != nullptr &&
                             curPc >= ctx->pageBase && curPc < ctx->pageBase + 4096ULL, 1)) {
            return 0; // Same IR page after in-bridge libc/Arena call: zero-overhead resume!
        }

        IrPage* p = getOrDecodeIrPage(curPc, ctx->curRangeHi);
        if (__builtin_expect(!p, 0)) {
            // Pool exhausted fallback: execute 1 instruction via stepArm64Insn
            b_memcpy(cpu.x, reg, sizeof(cpu.x));
            if (ctx->vregs != &cpu.v[0][0]) b_memcpy(cpu.v, ctx->vregs, sizeof(cpu.v));
            cpu.sp = reg[31];
            cpu.pc = curPc;
            cpu.nzcv = static_cast<uint32_t>(ctx->nzcv);
            if (!stepArm64Insn(cpu, sigGuard)) {
                ctx->exitCode = kIrUnsupInsn;
                return 1;
            }
            b_memcpy(reg, cpu.x, sizeof(cpu.x));
            if (ctx->vregs != &cpu.v[0][0]) b_memcpy(ctx->vregs, cpu.v, sizeof(cpu.v));
            reg[31] = cpu.sp;
            ctx->curPc = cpu.pc;
            ctx->nzcv = cpu.nzcv;
            continue;
        }
        ctx->pageBase = p->pageVa;
        ctx->pageIr = p->insns;
        ctx->faultCur->pageBase = p->pageVa;
        ctx->faultCur->pageIr = p->insns;
        return 0; // Resume asm_exec_core.S!
    }
}

extern "C" int svbox_hr_asm_fallback(AsmExecCtx* ctx) {
    uint64_t* reg = ctx->reg;
    auto& cpu = *reinterpret_cast<arm64_jit::Arm64CpuState*>(ctx->cpu);
    auto& sigGuard = *reinterpret_cast<AsyncSigGuard*>(ctx->sigGuard);
    if (ctx->curPc >= 0x10000ULL && (ctx->curPc & 3ULL) == 0ULL) {
        profRecordFallback(*reinterpret_cast<const uint32_t*>(ctx->curPc), ctx->curPc);
    }
    b_memcpy(cpu.x, reg, sizeof(cpu.x));
    if (ctx->vregs != &cpu.v[0][0]) b_memcpy(cpu.v, ctx->vregs, sizeof(cpu.v));
    cpu.sp = reg[31];
    cpu.pc = ctx->curPc;
    cpu.nzcv = static_cast<uint32_t>(ctx->nzcv);
    if (__builtin_expect(!stepArm64Insn(cpu, sigGuard), 0)) {
        ctx->exitCode = kIrUnsupInsn;
        return 2; // exit with UNSUP_INSN
    }
    b_memcpy(reg, cpu.x, sizeof(cpu.x));
    if (ctx->vregs != &cpu.v[0][0]) b_memcpy(ctx->vregs, cpu.v, sizeof(cpu.v));
    reg[31] = cpu.sp;
    ctx->curPc = cpu.pc;
    ctx->nzcv = cpu.nzcv;
    if ((cpu.pc ^ ctx->pageBase) < 4096ULL) {
        return 0; // fast same-page resume
    }
    return 1; // slow retarget
}

uint8_t svboxHrResolveFastNative(uint64_t targetPc) {
    if (!targetPc) return 0u;
    uint8_t nf = lookupNativeFast(static_cast<uintptr_t>(targetPc));
    if (nf == kNfArenaMalloc) return 1u;
    if (nf == kNfArenaFree)   return 2u;
    return 0u;
}

int svboxHrFastNativeCall(uint64_t targetPc, uint64_t* reg, uint8_t* vregs) {
    (void)vregs;
    uint8_t nf = lookupNativeFast(static_cast<uintptr_t>(targetPc));
    if (nf == kNfNone) return 0;
    if (nf >= kNfMemcpy && nf <= kNfStrncpy) {
        execInBridgeLibc(nf, reg);
        return 1;
    }
    if (nf >= kNfArenaMalloc && nf <= kNfArenaCppNew) {
        return arenaExecLibcAlloc(nf, reg) ? 1 : 0;
    }
    return 0;
}

} // namespace svbox_hr
