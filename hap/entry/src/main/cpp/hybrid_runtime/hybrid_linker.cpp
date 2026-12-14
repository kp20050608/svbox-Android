/* SPDX-License-Identifier: MIT */
#include "hybrid_linker.h"
#include "hybrid_internal.h"

namespace svbox_hr {

TrampMeta g_tramp_meta[kTrampPoolCount];
extern "C" __attribute__((visibility("hidden"))) uint32_t svbox_hr_tramp_cache_epoch = 1u;

namespace {

// Open-addressed hash table: guest_pc -> slot+1 (65536 slots = 50% max load factor)
constexpr uint32_t kTrampHtSize = 65536u;
constexpr uint32_t kTrampHtMask = kTrampHtSize - 1u;
static uint64_t g_tramp_ht_pc[kTrampHtSize];
static uint32_t g_tramp_ht_slot[kTrampHtSize]; // stores slot + 1 (0 = empty)
static uint32_t g_tramp_next = 0u;
static HrLock g_tramp_lock{};

// Thread BridgeStack management
constexpr size_t kBridgeStackBytes = 512u * 1024u; // 512 KiB demand-paged per live thread (20+ nested levels x 24 KiB)
static HrLock g_tstack_lock{};

// .eh_frame_hdr binary search table descriptors (one per mapped unsigned ELF)
constexpr uint32_t kMaxEhModules = 128u;
struct EhModule {
    uintptr_t lo;
    uintptr_t hi;
    uintptr_t ehHdrBase;
    uint32_t  fdeCount;
    uint8_t   tableEnc;
    const uint8_t* tablePtr;
    uint32_t  entrySize;
};
static EhModule g_eh_mods[kMaxEhModules];
static uint32_t g_eh_mod_count = 0u;
static HrLock g_eh_lock{};

// Special native function addresses (discovered when scanning signed ELF .dynsym)
constexpr uint32_t kMaxSpecialAddrs = 32u;
enum SpecialNativeKind : uint8_t {
    kSpNone = 0,
    kSpRegisterNatives = 1,
    kSpPthreadCreate = 2,
    kSpCxaAtexit = 3,
    kSpAtexit = 4,
    kSpPthreadOnce = 5,
    kSpPthreadKeyCreate = 6,
};
static uintptr_t g_jni_register_natives_pc = 0u;
struct SpecialNativeEntry {
    uintptr_t addr;
    uint8_t kind;
};
static SpecialNativeEntry g_special_addrs[kMaxSpecialAddrs];
static uint32_t g_special_count = 0u;
static HrLock g_special_lock{};

// Signed dlsym/dlvsym + allocator safety GOT hook state
using DlsymFn = void* (*)(void*, const char*);
using DlvsymFn = void* (*)(void*, const char*, const char*);
static DlsymFn g_orig_dlsym = nullptr;
static DlvsymFn g_orig_dlvsym = nullptr;
static volatile uint32_t g_dlsym_hooks_installed = 0u;
static HrLock g_dlsym_hook_lock{};
constexpr uint32_t kMaxAllocPatchedElfs = 256u;
static uintptr_t g_alloc_patched_bases[kMaxAllocPatchedElfs];
static uint32_t g_alloc_patched_count = 0u;

static inline uint32_t hashPc64(uint64_t pc) {
    uint64_t h = (pc >> 2) * 0x9E3779B97F4A7C15ULL;
    return static_cast<uint32_t>(h >> 48) & kTrampHtMask;
}

static inline uint32_t readU32LE(const uint8_t* p) {
    return reinterpret_cast<const UnalignedU32*>(p)->v;
}

static inline int32_t readS32LE(const uint8_t* p) {
    return static_cast<int32_t>(readU32LE(p));
}

static inline uint64_t readU64LE(const uint8_t* p) {
    return reinterpret_cast<const UnalignedU64*>(p)->v;
}

static uint64_t readUleb128(const uint8_t*& p, const uint8_t* end) {
    uint64_t res = 0;
    unsigned shift = 0;
    while (p < end && shift < 64u) {
        uint8_t b = *p++;
        res |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) break;
        shift += 7u;
    }
    return res;
}

// Decode a DWARF eh_frame pointer value according to encoding byte
static bool readEhPtr(const uint8_t*& p, const uint8_t* end, uint8_t enc,
                      uintptr_t ehHdrBase, uintptr_t& valOut) {
    if (enc == 0xFFu) return false; // DW_EH_PE_omit
    uintptr_t fieldAddr = reinterpret_cast<uintptr_t>(p);
    int64_t v = 0;
    uint8_t fmt = enc & 0x0Fu;
    switch (fmt) {
        case 0x00u: // absptr (8B on aarch64)
        case 0x04u: // udata8
        case 0x0Cu: // sdata8
            if (p + 8 > end) return false;
            v = static_cast<int64_t>(readU64LE(p));
            p += 8;
            break;
        case 0x03u: // udata4
            if (p + 4 > end) return false;
            v = static_cast<int64_t>(readU32LE(p));
            p += 4;
            break;
        case 0x0Bu: // sdata4
            if (p + 4 > end) return false;
            v = static_cast<int64_t>(readS32LE(p));
            p += 4;
            break;
        case 0x01u: // uleb128
            v = static_cast<int64_t>(readUleb128(p, end));
            break;
        default:
            return false;
    }
    uint8_t rel = enc & 0x70u;
    uintptr_t res = 0;
    if (rel == 0x00u) res = static_cast<uintptr_t>(v);
    else if (rel == 0x10u) res = fieldAddr + static_cast<uintptr_t>(v);   // DW_EH_PE_pcrel
    else if (rel == 0x30u) res = ehHdrBase + static_cast<uintptr_t>(v);   // DW_EH_PE_datarel
    else return false;
    if (enc & 0x80u) { // DW_EH_PE_indirect
        if (res < 0x10000ULL) return false;
        res = static_cast<uintptr_t>(readU64LE(reinterpret_cast<const uint8_t*>(res)));
    }
    valOut = res;
    return true;
}

// Parse PT_GNU_EH_FRAME from an already-mapped unsigned ELF header
static void parseUnsignedEhFrame(const hybrid_exec_range* range) {
    if (!range || !range->elf_base) return;
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(range->elf_base);
    if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F' ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_phnum == 0 || eh->e_phnum > 64) {
        return;
    }
    const auto* ph = reinterpret_cast<const Elf64_Phdr*>(range->elf_base + eh->e_phoff);
    uintptr_t minVaddr = ~uintptr_t(0);
    uintptr_t ehHdrVaddr = 0;
    size_t ehHdrSize = 0;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < minVaddr) {
            minVaddr = ph[i].p_vaddr;
        }
        if (ph[i].p_type == 0x6474e550u /* PT_GNU_EH_FRAME */) {
            ehHdrVaddr = ph[i].p_vaddr;
            ehHdrSize = ph[i].p_memsz;
        }
    }
    if (!ehHdrVaddr || ehHdrSize < 12 || minVaddr == ~uintptr_t(0)) return;
    uintptr_t bias = range->elf_base - (minVaddr & ~uintptr_t(4095));
    uintptr_t ehHdrBase = bias + ehHdrVaddr;
    const auto* p = reinterpret_cast<const uint8_t*>(ehHdrBase);
    const auto* end = p + ehHdrSize;
    if (p[0] != 1u) return; // eh_frame_hdr version 1
    uint8_t ehFramePtrEnc = p[1];
    uint8_t fdeCountEnc = p[2];
    uint8_t tableEnc = p[3];
    p += 4;

    uintptr_t ehFramePtr = 0, fdeCountVal = 0;
    if (!readEhPtr(p, end, ehFramePtrEnc, ehHdrBase, ehFramePtr)) return;
    if (!readEhPtr(p, end, fdeCountEnc, ehHdrBase, fdeCountVal)) return;
    if (fdeCountVal == 0 || fdeCountVal > 500000u) return;
    // Standard Android/LLD table_enc is DW_EH_PE_datarel | DW_EH_PE_sdata4 (0x3B) -> 8B per entry
    if (tableEnc != 0x3Bu) return;
    if (p + fdeCountVal * 8u > end) return;

    lock_acquire(&g_eh_lock);
    for (uint32_t i = 0; i < g_eh_mod_count; ++i) {
        if (g_eh_mods[i].ehHdrBase == ehHdrBase) {
            lock_release(&g_eh_lock);
            return;
        }
    }
    if (g_eh_mod_count < kMaxEhModules) {
        EhModule& m = g_eh_mods[g_eh_mod_count++];
        m.lo = range->lo;
        m.hi = range->hi;
        m.ehHdrBase = ehHdrBase;
        m.fdeCount = static_cast<uint32_t>(fdeCountVal);
        m.tableEnc = tableEnc;
        m.tablePtr = p;
        m.entrySize = 8u;
    }
    lock_release(&g_eh_lock);
}

// Check if an address returned by dlsym() in an unsigned ELF is a DATA object (not a function!)
static bool isUnsignedDataSymbol(uint64_t addr, const hybrid_exec_range& rng) {
    if (!rng.elf_base) return false;
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(rng.elf_base);
    if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F') return false;
    const auto* ph = reinterpret_cast<const Elf64_Phdr*>(rng.elf_base + eh->e_phoff);
    uintptr_t minVaddr = ~uintptr_t(0);
    const Elf64_Dyn* dyn = nullptr;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < minVaddr) minVaddr = ph[i].p_vaddr;
    }
    if (minVaddr == ~uintptr_t(0)) return false;
    uintptr_t bias = rng.elf_base - (minVaddr & ~uintptr_t(4095));
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const Elf64_Dyn*>(bias + ph[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return false;
    uintptr_t symtabOff = 0, hashOff = 0, gnuHashOff = 0;
    for (int i = 0; i < 256 && dyn[i].d_tag != DT_NULL; ++i) {
        if (dyn[i].d_tag == DT_SYMTAB) symtabOff = dyn[i].d_un.d_ptr;
        else if (dyn[i].d_tag == DT_HASH) hashOff = dyn[i].d_un.d_ptr;
        else if (dyn[i].d_tag == DT_GNU_HASH) gnuHashOff = dyn[i].d_un.d_ptr;
    }
    if (!symtabOff) return false;
    const auto* syms = reinterpret_cast<const Elf64_Sym*>(symtabOff < bias ? (bias + symtabOff) : symtabOff);
    uint32_t nsyms = 0;
    if (hashOff) {
        const auto* h = reinterpret_cast<const uint32_t*>(hashOff < bias ? (bias + hashOff) : hashOff);
        nsyms = h[1];
    } else if (gnuHashOff) {
        const auto* gh = reinterpret_cast<const uint32_t*>(gnuHashOff < bias ? (bias + gnuHashOff) : gnuHashOff);
        uint32_t nbuckets = gh[0], symoffset = gh[1], bloomSize = gh[2];
        const uint32_t* buckets = gh + 4 + bloomSize * 2u;
        uint32_t mx = symoffset;
        for (uint32_t b = 0; b < nbuckets; ++b) if (buckets[b] > mx) mx = buckets[b];
        if (mx >= symoffset) {
            const uint32_t* chains = buckets + nbuckets;
            uint32_t guard = 0;
            while (!(chains[mx - symoffset] & 1u) && guard < 200000u) { ++mx; ++guard; }
            nsyms = mx + 1u;
        }
    }
    if (nsyms > 200000u) nsyms = 200000u;
    uint64_t relVal = addr - bias;
    for (uint32_t i = 1; i < nsyms; ++i) {
        if (syms[i].st_value == relVal) {
            uint8_t stype = ELF64_ST_TYPE(syms[i].st_info);
            if (stype == STT_OBJECT || stype == STT_COMMON || stype == STT_TLS) {
                return true;
            }
            if (stype == STT_FUNC || stype == STT_GNU_IFUNC) {
                return false;
            }
        }
    }
    return false;
}

static bool strEndsWith(const char* s, const char* suf) {
    size_t sl = b_strlen(s), fl = b_strlen(suf);
    if (fl > sl) return false;
    return b_streq(s + sl - fl, suf);
}

static bool parseHexU64(const char*& p, uint64_t& out) {
    uint64_t v = 0;
    bool any = false;
    while (*p) {
        char c = *p;
        if (c >= '0' && c <= '9') { v = (v << 4) | static_cast<uint64_t>(c - '0'); any = true; ++p; }
        else if (c >= 'a' && c <= 'f') { v = (v << 4) | static_cast<uint64_t>(c - 'a' + 10); any = true; ++p; }
        else if (c >= 'A' && c <= 'F') { v = (v << 4) | static_cast<uint64_t>(c - 'A' + 10); any = true; ++p; }
        else break;
    }
    out = v;
    return any;
}

// =========================================================================
// Signed System Library dlsym / dlvsym GOT Hooks (zero WCM / pure RW data)
// =========================================================================
extern "C" void* svbox_hr_dlsym_hook(void* handle, const char* symbol) {
    DlsymFn orig = __atomic_load_n(&g_orig_dlsym, __ATOMIC_ACQUIRE);
    if (!orig) return nullptr;
    void* res = orig(handle, symbol);
    if (!res) return nullptr;
    uint64_t addr = reinterpret_cast<uint64_t>(res);
    hybrid_exec_range rng;
    if (inUnsignedRanges(addr, &rng)) {
        if (!isUnsignedDataSymbol(addr, rng)) {
            return allocTrampSlot(addr);
        }
    }
    return res;
}

extern "C" void* svbox_hr_dlvsym_hook(void* handle, const char* symbol, const char* version) {
    DlvsymFn orig = __atomic_load_n(&g_orig_dlvsym, __ATOMIC_ACQUIRE);
    if (!orig) return nullptr;
    void* res = orig(handle, symbol, version);
    if (!res) return nullptr;
    uint64_t addr = reinterpret_cast<uint64_t>(res);
    hybrid_exec_range rng;
    if (inUnsignedRanges(addr, &rng)) {
        if (!isUnsignedDataSymbol(addr, rng)) {
            return allocTrampSlot(addr);
        }
    }
    return res;
}

static bool patchGotSlot(uintptr_t gotAddr, uintptr_t newVal, uintptr_t* origOut) {
    if (!g_api || !g_api->raw_syscall || gotAddr < 0x10000ULL) return false;
    uintptr_t page = gotAddr & ~uintptr_t(4095);
    // Pure data page mprotect(PROT_READ | PROT_WRITE) — ZERO PROT_EXEC, 100% allowed on Phone!
    long mr = g_api->raw_syscall(__NR_mprotect, static_cast<long>(page), 4096, 3 /* RW */, 0, 0, 0);
    if (mr != 0) return false;
    auto* slot = reinterpret_cast<uintptr_t*>(gotAddr);
    uintptr_t oldVal = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (oldVal == newVal) return true;
    if (origOut && *origOut == 0 && oldVal != 0) {
        *origOut = oldVal;
    }
    __atomic_store_n(slot, newVal, __ATOMIC_RELEASE);
    return true;
}

struct HlVma {
    uintptr_t lo;
    uintptr_t hi;
    uint64_t  off;
    uint8_t   perms;
};
constexpr uint32_t kHlMaxVmas = 4096u;
static HlVma g_hl_vmas[kHlMaxVmas];
static char g_hl_maps_buf[8192];

static bool hlAddrReadable(uint32_t vmaCount, uintptr_t addr, size_t len) {
    if (addr < 0x10000ULL || addr + len < addr) return false;
    for (uint32_t i = 0; i < vmaCount; ++i) {
        if ((g_hl_vmas[i].perms & 1u) && addr >= g_hl_vmas[i].lo && addr + len <= g_hl_vmas[i].hi) {
            return true;
        }
    }
    return false;
}

// Scan an ELF mapped at `base` (bias = base - minVaddr) and patch GOT entries for dlsym/dlvsym
static void patchElfDlsymGot(uintptr_t base, uint32_t vmaCount) {
    if (!hlAddrReadable(vmaCount, base, sizeof(Elf64_Ehdr))) return;
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(base);
    if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F' ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_phnum == 0 || eh->e_phnum > 64) {
        return;
    }
    size_t phBytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
    if (!hlAddrReadable(vmaCount, base + eh->e_phoff, phBytes)) return;
    const auto* ph = reinterpret_cast<const Elf64_Phdr*>(base + eh->e_phoff);
    uintptr_t minVaddr = ~uintptr_t(0);
    uintptr_t dynVaddr = 0;
    size_t dynSz = 0;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < minVaddr) minVaddr = ph[i].p_vaddr;
        if (ph[i].p_type == PT_DYNAMIC) { dynVaddr = ph[i].p_vaddr; dynSz = ph[i].p_memsz; }
    }
    if (!dynVaddr || minVaddr == ~uintptr_t(0)) return;
    uintptr_t bias = base - (minVaddr & ~uintptr_t(4095));
    uintptr_t dynAddr = bias + dynVaddr;
    if (!hlAddrReadable(vmaCount, dynAddr, dynSz < 64 ? 64 : dynSz)) return;
    const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(dynAddr);

    uintptr_t symtab = 0, strtab = 0, jmprel = 0, rela = 0;
    size_t pltrelsz = 0, relasz = 0, strsz = 0;
    for (int i = 0; i < 256 && dyn[i].d_tag != DT_NULL; ++i) {
        switch (dyn[i].d_tag) {
            case DT_SYMTAB:   symtab = dyn[i].d_un.d_ptr; break;
            case DT_STRTAB:   strtab = dyn[i].d_un.d_ptr; break;
            case DT_STRSZ:    strsz  = dyn[i].d_un.d_val; break;
            case DT_JMPREL:   jmprel = dyn[i].d_un.d_ptr; break;
            case DT_PLTRELSZ: pltrelsz = dyn[i].d_un.d_val; break;
            case DT_RELA:     rela = dyn[i].d_un.d_ptr; break;
            case DT_RELASZ:   relasz = dyn[i].d_un.d_val; break;
            default: break;
        }
    }
    if (!symtab || !strtab) return;
    uintptr_t symAddr = (symtab < base) ? (bias + symtab) : symtab;
    uintptr_t strAddr = (strtab < base) ? (bias + strtab) : strtab;
    if (!hlAddrReadable(vmaCount, symAddr, sizeof(Elf64_Sym)) ||
        !hlAddrReadable(vmaCount, strAddr, strsz ? strsz : 64u)) return;
    const auto* syms = reinterpret_cast<const Elf64_Sym*>(symAddr);
    const char* strs = reinterpret_cast<const char*>(strAddr);

    auto scanRela = [&](uintptr_t tblOff, size_t tblBytes) {
        if (!tblOff || tblBytes < sizeof(Elf64_Rela)) return;
        uintptr_t tblAddr = (tblOff < base) ? (bias + tblOff) : tblOff;
        if (!hlAddrReadable(vmaCount, tblAddr, tblBytes)) return;
        const auto* rels = reinterpret_cast<const Elf64_Rela*>(tblAddr);
        size_t n = tblBytes / sizeof(Elf64_Rela);
        if (n > 65536u) n = 65536u;
        for (size_t i = 0; i < n; ++i) {
            uint32_t rtype = static_cast<uint32_t>(ELF64_R_TYPE(rels[i].r_info));
            if (rtype != 1026u /* R_AARCH64_JUMP_SLOT */ &&
                rtype != 1025u /* R_AARCH64_GLOB_DAT */) continue;
            uint32_t symIdx = static_cast<uint32_t>(ELF64_R_SYM(rels[i].r_info));
            if (symIdx == 0) continue;
            if (!hlAddrReadable(vmaCount, symAddr + static_cast<size_t>(symIdx) * sizeof(Elf64_Sym), sizeof(Elf64_Sym))) continue;
            uint32_t nameOff = syms[symIdx].st_name;
            if (strsz && nameOff >= strsz) continue;
            const char* name = strs + nameOff;
            uintptr_t gotSlotAddr = bias + rels[i].r_offset;
            if (!hlAddrReadable(vmaCount, gotSlotAddr, sizeof(uintptr_t))) continue;
            if (b_streq(name, "dlsym")) {
                uintptr_t orig = reinterpret_cast<uintptr_t>(g_orig_dlsym);
                if (patchGotSlot(gotSlotAddr,
                                 reinterpret_cast<uintptr_t>(&svbox_hr_dlsym_hook), &orig)) {
                    if (!g_orig_dlsym && orig) {
                        __atomic_store_n(&g_orig_dlsym, reinterpret_cast<DlsymFn>(orig), __ATOMIC_RELEASE);
                    }
                }
            } else if (b_streq(name, "dlvsym")) {
                uintptr_t orig = reinterpret_cast<uintptr_t>(g_orig_dlvsym);
                if (patchGotSlot(gotSlotAddr,
                                 reinterpret_cast<uintptr_t>(&svbox_hr_dlvsym_hook), &orig)) {
                    if (!g_orig_dlvsym && orig) {
                        __atomic_store_n(&g_orig_dlvsym, reinterpret_cast<DlvsymFn>(orig), __ATOMIC_RELEASE);
                    }
                }
            }
        }
    };
    scanRela(jmprel, pltrelsz);
    scanRela(rela, relasz);
}

static bool isAllocPatchedBase(uintptr_t base) {
    for (uint32_t i = 0; i < g_alloc_patched_count; ++i) {
        if (g_alloc_patched_bases[i] == base) return true;
    }
    return false;
}

static void markAllocPatchedBase(uintptr_t base) {
    if (g_alloc_patched_count < kMaxAllocPatchedElfs) {
        g_alloc_patched_bases[g_alloc_patched_count++] = base;
    }
}

// Patch GOT slots for free/realloc/malloc_usable_size in a signed non-libc ELF so that
// any Arena-allocated buffer passed from unsigned .so -> signed .so (e.g. libc++_shared.so
// destroying a std::string/vector) is cleanly freed/reallocated without crashing Scudo!
static void patchElfAllocGot(uintptr_t base, uint32_t vmaCount,
                             uintptr_t libcFree, uintptr_t libcRealloc, uintptr_t libcUsable) {
    if (!libcFree && !libcRealloc && !libcUsable) return;
    if (!hlAddrReadable(vmaCount, base, sizeof(Elf64_Ehdr))) return;
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(base);
    if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F' ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_phnum == 0 || eh->e_phnum > 64) {
        return;
    }
    size_t phBytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
    if (!hlAddrReadable(vmaCount, base + eh->e_phoff, phBytes)) return;
    const auto* ph = reinterpret_cast<const Elf64_Phdr*>(base + eh->e_phoff);
    uintptr_t minVaddr = ~uintptr_t(0);
    uintptr_t dynVaddr = 0;
    size_t dynSz = 0;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < minVaddr) minVaddr = ph[i].p_vaddr;
        if (ph[i].p_type == PT_DYNAMIC) { dynVaddr = ph[i].p_vaddr; dynSz = ph[i].p_memsz; }
    }
    if (!dynVaddr || minVaddr == ~uintptr_t(0)) return;
    uintptr_t bias = base - (minVaddr & ~uintptr_t(4095));
    uintptr_t dynAddr = bias + dynVaddr;
    if (!hlAddrReadable(vmaCount, dynAddr, dynSz < 64 ? 64 : dynSz)) return;
    const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(dynAddr);

    uintptr_t symtab = 0, strtab = 0, jmprel = 0, rela = 0;
    size_t pltrelsz = 0, relasz = 0, strsz = 0;
    for (int i = 0; i < 256 && dyn[i].d_tag != DT_NULL; ++i) {
        switch (dyn[i].d_tag) {
            case DT_SYMTAB:   symtab = dyn[i].d_un.d_ptr; break;
            case DT_STRTAB:   strtab = dyn[i].d_un.d_ptr; break;
            case DT_STRSZ:    strsz  = dyn[i].d_un.d_val; break;
            case DT_JMPREL:   jmprel = dyn[i].d_un.d_ptr; break;
            case DT_PLTRELSZ: pltrelsz = dyn[i].d_un.d_val; break;
            case DT_RELA:     rela = dyn[i].d_un.d_ptr; break;
            case DT_RELASZ:   relasz = dyn[i].d_un.d_val; break;
            default: break;
        }
    }
    if (!symtab || !strtab) return;
    uintptr_t symAddr = (symtab < base) ? (bias + symtab) : symtab;
    uintptr_t strAddr = (strtab < base) ? (bias + strtab) : strtab;
    if (!hlAddrReadable(vmaCount, symAddr, sizeof(Elf64_Sym)) ||
        !hlAddrReadable(vmaCount, strAddr, strsz ? strsz : 64u)) return;
    const auto* syms = reinterpret_cast<const Elf64_Sym*>(symAddr);
    const char* strs = reinterpret_cast<const char*>(strAddr);

    auto scanRela = [&](uintptr_t tblOff, size_t tblBytes) {
        if (!tblOff || tblBytes < sizeof(Elf64_Rela)) return;
        uintptr_t tblAddr = (tblOff < base) ? (bias + tblOff) : tblOff;
        if (!hlAddrReadable(vmaCount, tblAddr, tblBytes)) return;
        const auto* rels = reinterpret_cast<const Elf64_Rela*>(tblAddr);
        size_t n = tblBytes / sizeof(Elf64_Rela);
        if (n > 65536u) n = 65536u;
        for (size_t i = 0; i < n; ++i) {
            uint32_t rtype = static_cast<uint32_t>(ELF64_R_TYPE(rels[i].r_info));
            if (rtype != 1026u /* R_AARCH64_JUMP_SLOT */ &&
                rtype != 1025u /* R_AARCH64_GLOB_DAT */) continue;
            uint32_t symIdx = static_cast<uint32_t>(ELF64_R_SYM(rels[i].r_info));
            if (symIdx == 0) continue;
            if (!hlAddrReadable(vmaCount, symAddr + static_cast<size_t>(symIdx) * sizeof(Elf64_Sym), sizeof(Elf64_Sym))) continue;
            uint32_t nameOff = syms[symIdx].st_name;
            if (strsz && nameOff >= strsz) continue;
            const char* name = strs + nameOff;
            uintptr_t targetHook = 0u;
            uintptr_t expectedOrig = 0u;
            if (libcFree && b_streq(name, "free")) {
                targetHook = reinterpret_cast<uintptr_t>(&svbox_hr_free_hook);
                expectedOrig = libcFree;
            } else if (libcRealloc && b_streq(name, "realloc")) {
                targetHook = reinterpret_cast<uintptr_t>(&svbox_hr_realloc_hook);
                expectedOrig = libcRealloc;
            } else if (libcUsable && b_streq(name, "malloc_usable_size")) {
                targetHook = reinterpret_cast<uintptr_t>(&svbox_hr_malloc_usable_size_hook);
                expectedOrig = libcUsable;
            } else {
                continue;
            }
            uintptr_t gotSlotAddr = bias + rels[i].r_offset;
            if (!hlAddrReadable(vmaCount, gotSlotAddr, sizeof(uintptr_t))) continue;
            uintptr_t curVal = __atomic_load_n(reinterpret_cast<uintptr_t*>(gotSlotAddr), __ATOMIC_ACQUIRE);
            if (curVal != expectedOrig) continue;
            patchGotSlot(gotSlotAddr, targetHook, nullptr);
        }
    };
    scanRela(jmprel, pltrelsz);
    scanRela(rela, relasz);
}

static void installSignedDlsymHooksOnce() {
    if (__atomic_load_n(&g_dlsym_hooks_installed, __ATOMIC_ACQUIRE)) return;
    if (!g_api || !g_api->raw_syscall) return;
    lock_acquire(&g_dlsym_hook_lock);
    if (g_dlsym_hooks_installed) { lock_release(&g_dlsym_hook_lock); return; }

    long fd = g_api->raw_syscall(__NR_openat, -100,
                                 reinterpret_cast<long>("/proc/self/maps"), 0x80000, 0, 0, 0);
    if (fd >= 0) {
        uint32_t vmaCount = 0u;
        size_t carry = 0u;
        uintptr_t candBases[512];
        uint32_t candCount = 0u;
        for (;;) {
            long n = g_api->raw_syscall(__NR_read, fd, reinterpret_cast<long>(g_hl_maps_buf + carry),
                                        static_cast<long>(sizeof(g_hl_maps_buf) - 1u - carry), 0, 0, 0);
            if (n <= 0) break;
            size_t total = carry + static_cast<size_t>(n);
            size_t pos = 0u;
            while (pos < total) {
                size_t nl = pos;
                while (nl < total && g_hl_maps_buf[nl] != '\n') ++nl;
                if (nl == total) break;
                g_hl_maps_buf[nl] = '\0';
                const char* p = g_hl_maps_buf + pos;
                uint64_t lo = 0, hi = 0, off = 0;
                if (parseHexU64(p, lo) && *p++ == '-' && parseHexU64(p, hi)) {
                    while (*p == ' ') ++p;
                    uint8_t perms = 0;
                    if (p[0] == 'r') perms |= 1u;
                    if (p[1] == 'w') perms |= 2u;
                    if (p[2] == 'x') perms |= 4u;
                    while (*p && *p != ' ') ++p;
                    while (*p == ' ') ++p;
                    (void)parseHexU64(p, off);
                    while (*p == ' ') ++p; while (*p && *p != ' ') ++p;
                    while (*p == ' ') ++p; while (*p && *p != ' ') ++p;
                    while (*p == ' ') ++p;
                    bool hasPath = (*p == '/');
                    if (hasPath && hi > lo && (perms & 1u) && vmaCount < kHlMaxVmas) {
                        g_hl_vmas[vmaCount++] = {static_cast<uintptr_t>(lo), static_cast<uintptr_t>(hi), off, perms};
                        if (off == 0 && strEndsWith(p, ".so") &&
                            !(lo >= 0x3f00000000ULL && lo < 0x4000000000ULL) &&
                            !inUnsignedRanges(lo, nullptr)) {
                            if (candCount < 512u) {
                                candBases[candCount++] = static_cast<uintptr_t>(lo);
                            }
                        }
                    }
                }
                pos = nl + 1u;
            }
            carry = total - pos;
            if (carry > 0 && carry < sizeof(g_hl_maps_buf) / 2u) {
                b_memcpy(g_hl_maps_buf, g_hl_maps_buf + pos, carry);
            } else {
                carry = 0u;
            }
        }
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);

        for (uint32_t c = 0; c < candCount; ++c) {
            uintptr_t lo = candBases[c];
            if (!hlAddrReadable(vmaCount, lo, sizeof(Elf64_Ehdr))) continue;
            const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(lo);
            if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' ||
                eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F' ||
                eh->e_ident[4] != ELFCLASS64 || eh->e_phnum == 0 || eh->e_phnum > 64) continue;
            size_t phBytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
            if (!hlAddrReadable(vmaCount, lo + eh->e_phoff, phBytes)) continue;
            const auto* ph = reinterpret_cast<const Elf64_Phdr*>(lo + eh->e_phoff);
            uintptr_t minV = ~uintptr_t(0), dynVa = 0;
            for (uint16_t k = 0; k < eh->e_phnum; ++k) {
                if (ph[k].p_type == PT_LOAD && ph[k].p_vaddr < minV) minV = ph[k].p_vaddr;
                if (ph[k].p_type == PT_DYNAMIC) dynVa = ph[k].p_vaddr;
            }
            if (!dynVa || minV == ~uintptr_t(0)) continue;
            uintptr_t bias = lo - (minV & ~uintptr_t(4095));
            uintptr_t dynAddr = bias + dynVa;
            if (!hlAddrReadable(vmaCount, dynAddr, 64u)) continue;
            const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(dynAddr);
            uintptr_t strtab = 0;
            uint64_t sonameOff = ~0ULL;
            for (int k = 0; k < 256 && dyn[k].d_tag != DT_NULL; ++k) {
                if (dyn[k].d_tag == DT_STRTAB) strtab = dyn[k].d_un.d_ptr;
                else if (dyn[k].d_tag == DT_SONAME) sonameOff = dyn[k].d_un.d_val;
            }
            if (!strtab || sonameOff == ~0ULL) continue;
            uintptr_t strAddr = (strtab < lo) ? (bias + strtab) : strtab;
            if (!hlAddrReadable(vmaCount, strAddr + static_cast<uintptr_t>(sonameOff), 32u)) continue;
            const char* sn = reinterpret_cast<const char*>(strAddr + static_cast<uintptr_t>(sonameOff));
            if (b_streq(sn, "libart.so") ||
                b_streq(sn, "libandroid_runtime.so") ||
                b_streq(sn, "libnativeloader.so") ||
                b_streq(sn, "libandroid.so")) {
                patchElfDlsymGot(lo, vmaCount);
            }
        }
    }
    __atomic_store_n(&g_dlsym_hooks_installed, 1u, __ATOMIC_RELEASE);
    lock_release(&g_dlsym_hook_lock);
}

} // namespace

void hybridLinkerPatchLibCppAllocGot(uintptr_t base) {
    if (!base || !g_api || !g_api->raw_syscall) return;
    uintptr_t libcFree = arenaGetLibcFreeAddr();
    uintptr_t libcRealloc = arenaGetLibcReallocAddr();
    uintptr_t libcUsable = arenaGetLibcUsableSizeAddr();
    if (!libcFree && !libcRealloc && !libcUsable) return;
    lock_acquire(&g_dlsym_hook_lock);
    if (isAllocPatchedBase(base)) {
        lock_release(&g_dlsym_hook_lock);
        return;
    }
    markAllocPatchedBase(base);
    // Build VMA snapshot once for safe ELF reads inside libc++_shared.so
    long fd = g_api->raw_syscall(__NR_openat, -100,
                                 reinterpret_cast<long>("/proc/self/maps"), 0x80000, 0, 0, 0);
    if (fd >= 0) {
        uint32_t vmaCount = 0u;
        size_t carry = 0u;
        for (;;) {
            long n = g_api->raw_syscall(__NR_read, fd, reinterpret_cast<long>(g_hl_maps_buf + carry),
                                        static_cast<long>(sizeof(g_hl_maps_buf) - 1u - carry), 0, 0, 0);
            if (n <= 0) break;
            size_t total = carry + static_cast<size_t>(n);
            size_t pos = 0u;
            while (pos < total) {
                size_t nl = pos;
                while (nl < total && g_hl_maps_buf[nl] != '\n') ++nl;
                if (nl == total) break;
                g_hl_maps_buf[nl] = '\0';
                const char* p = g_hl_maps_buf + pos;
                uint64_t lo = 0, hi = 0, off = 0;
                if (parseHexU64(p, lo) && *p++ == '-' && parseHexU64(p, hi)) {
                    while (*p == ' ') ++p;
                    uint8_t perms = 0;
                    if (p[0] == 'r') perms |= 1u;
                    if (p[1] == 'w') perms |= 2u;
                    if (p[2] == 'x') perms |= 4u;
                    while (*p && *p != ' ') ++p;
                    while (*p == ' ') ++p;
                    (void)parseHexU64(p, off);
                    if (hi > lo && (perms & 1u) && vmaCount < kHlMaxVmas) {
                        g_hl_vmas[vmaCount++] = {static_cast<uintptr_t>(lo), static_cast<uintptr_t>(hi), off, perms};
                    }
                }
                pos = nl + 1u;
            }
            carry = total - pos;
            if (carry > 0 && carry < sizeof(g_hl_maps_buf) / 2u) {
                b_memcpy(g_hl_maps_buf, g_hl_maps_buf + pos, carry);
            } else {
                carry = 0u;
            }
        }
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        patchElfAllocGot(base, vmaCount, libcFree, libcRealloc, libcUsable);
    }
    lock_release(&g_dlsym_hook_lock);
}

// =========================================================================
// Public Phase 1 API
// =========================================================================
extern "C" ThreadBridgeStack* svbox_hr_get_thread_stack(uint64_t tpidr) {
    lock_acquire(&g_tstack_lock);
    uint32_t h = static_cast<uint32_t>((tpidr >> 4) & 1023u);
    // Linear probe for existing entry or free slot
    uint32_t freeIdx = 1024u;
    for (uint32_t step = 0; step < 1024u; ++step) {
        uint32_t idx = (h + step) & 1023u;
        ThreadBridgeStack& s = svbox_hr_tstack_table[idx];
        if (s.tpidr == tpidr) {
            // Check if called due to deep recursion underflow: grow/replace stack chunk if needed
            if (s.cur_sp < s.stack_lo + 32768u) {
                long mem = g_api->raw_syscall(__NR_mmap, 0, static_cast<long>(kBridgeStackBytes),
                                              3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
                if (static_cast<unsigned long>(mem) < static_cast<unsigned long>(-4095L)) {
                    s.stack_lo = static_cast<uint64_t>(mem);
                    s.stack_hi = s.stack_lo + kBridgeStackBytes;
                    s.cur_sp = s.stack_hi;
                }
            }
            lock_release(&g_tstack_lock);
            return &s;
        }
        if (s.tpidr == 0 && freeIdx == 1024u) {
            freeIdx = idx;
            break;
        }
    }
    if (freeIdx == 1024u) {
        // Table full: recycle an idle slot (where cur_sp == stack_hi)
        for (uint32_t i = 0; i < 1024u; ++i) {
            if (svbox_hr_tstack_table[i].cur_sp == svbox_hr_tstack_table[i].stack_hi) {
                freeIdx = i;
                break;
            }
        }
        if (freeIdx == 1024u) freeIdx = h;
    }
    ThreadBridgeStack& s = svbox_hr_tstack_table[freeIdx];
    if (!s.stack_lo) {
        long mem = g_api->raw_syscall(__NR_mmap, 0, static_cast<long>(kBridgeStackBytes),
                                      3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
        if (static_cast<unsigned long>(mem) < static_cast<unsigned long>(-4095L)) {
            s.stack_lo = static_cast<uint64_t>(mem);
            s.stack_hi = s.stack_lo + kBridgeStackBytes;
        }
    }
    s.cur_sp = s.stack_hi;
    __atomic_store_n(&s.tpidr, tpidr, __ATOMIC_RELEASE);
    lock_release(&g_tstack_lock);
    return &s;
}

extern "C" void svbox_hr_tramp_dispatch(uint64_t slotOrPc, TrampSavedState* st) {
    runGuestFromTrampoline(slotOrPc, st);
}

uint32_t lookupEhFuncSize(uint64_t guestPc, uint64_t* funcStartOut) {
    uint32_t n = __atomic_load_n(&g_eh_mod_count, __ATOMIC_ACQUIRE);
    for (uint32_t m = 0; m < n; ++m) {
        const EhModule& mod = g_eh_mods[m];
        if (guestPc < mod.lo || guestPc >= mod.hi || mod.fdeCount == 0) continue;
        // Binary search the sorted eh_frame_hdr table!
        uint32_t lo = 0, hi = mod.fdeCount;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            int32_t rel = readS32LE(mod.tablePtr + static_cast<size_t>(mid) * 8u);
            uintptr_t fnStart = mod.ehHdrBase + static_cast<uintptr_t>(static_cast<intptr_t>(rel));
            if (fnStart <= guestPc) lo = mid + 1u;
            else hi = mid;
        }
        if (lo == 0) continue;
        uint32_t idx = lo - 1u;
        int32_t startRel = readS32LE(mod.tablePtr + static_cast<size_t>(idx) * 8u);
        uintptr_t fnStart = mod.ehHdrBase + static_cast<uintptr_t>(static_cast<intptr_t>(startRel));
        if (funcStartOut) *funcStartOut = fnStart;
        // Estimate exact upper bound from next FDE entry (bounded to [4, 65536])
        if (idx + 1u < mod.fdeCount) {
            int32_t nextRel = readS32LE(mod.tablePtr + static_cast<size_t>(idx + 1u) * 8u);
            uintptr_t nextStart = mod.ehHdrBase + static_cast<uintptr_t>(static_cast<intptr_t>(nextRel));
            if (nextStart > fnStart && nextStart - fnStart <= 65536u) {
                return static_cast<uint32_t>(nextStart - fnStart);
            }
        }
        return 0u;
    }
    return 0u;
}

static void* allocTrampSlotInternal(uint64_t guestPc, bool isContinuation) {
    if (!guestPc) return nullptr;
    if (isTrampAddr(guestPc)) return reinterpret_cast<void*>(guestPc);
    uint64_t key = guestPc | (isContinuation ? 1ULL : 0ULL);

    // Lock-free fast lookup in hash table
    uint32_t h = hashPc64(key);
    for (uint32_t probe = 0; probe < 16u; ++probe) {
        uint32_t idx = (h + probe) & kTrampHtMask;
        uint32_t sPlus1 = __atomic_load_n(&g_tramp_ht_slot[idx], __ATOMIC_ACQUIRE);
        if (sPlus1 == 0u) break;
        if (g_tramp_ht_pc[idx] == key) {
            uint32_t slot = sPlus1 - 1u;
            return const_cast<uint8_t*>(svbox_tramp_pool_start + static_cast<size_t>(slot) * kTrampSlotBytes);
        }
    }

    lock_acquire(&g_tramp_lock);
    // Re-check under lock
    for (uint32_t probe = 0; probe < 64u; ++probe) {
        uint32_t idx = (h + probe) & kTrampHtMask;
        uint32_t sPlus1 = g_tramp_ht_slot[idx];
        if (sPlus1 == 0u) {
            // Reserve 4096 slots for normal call trampolines so continuations never starve dlsym/pthread!
            uint32_t limit = isContinuation ? (kTrampPoolCount - 4096u) : kTrampPoolCount;
            if (g_tramp_next >= limit) {
                lock_release(&g_tramp_lock);
                return reinterpret_cast<void*>(guestPc);
            }
            uint32_t slot = g_tramp_next++;
            g_tramp_meta[slot].guest_pc = guestPc;
            g_tramp_meta[slot].fast_target = nullptr;
            g_tramp_meta[slot].call_count = 0u;
            g_tramp_meta[slot].eh_size = isContinuation
                ? kTrampFlagContinuation
                : (lookupEhFuncSize(guestPc) & ~kTrampFlagContinuation);
            g_tramp_ht_pc[idx] = key;
            __atomic_store_n(&g_tramp_ht_slot[idx], slot + 1u, __ATOMIC_RELEASE);
            lock_release(&g_tramp_lock);
            return const_cast<uint8_t*>(svbox_tramp_pool_start + static_cast<size_t>(slot) * kTrampSlotBytes);
        }
        if (g_tramp_ht_pc[idx] == key) {
            uint32_t slot = sPlus1 - 1u;
            lock_release(&g_tramp_lock);
            return const_cast<uint8_t*>(svbox_tramp_pool_start + static_cast<size_t>(slot) * kTrampSlotBytes);
        }
    }
    lock_release(&g_tramp_lock);
    return reinterpret_cast<void*>(guestPc);
}

void* allocTrampSlot(uint64_t guestPc) {
    return allocTrampSlotInternal(guestPc, false);
}

void* allocContTrampSlot(uint64_t resumePc) {
    return allocTrampSlotInternal(resumePc, true);
}

void hybridLinkerOnUnsignedMapped(const hybrid_exec_range* range) {
    if (range) {
        parseUnsignedEhFrame(range);
    }
    installSignedDlsymHooksOnce();
}

void hybridLinkerOnUnsignedUnmapped(uintptr_t lo, uintptr_t hi) {
    lock_acquire(&g_eh_lock);
    uint32_t w = 0;
    for (uint32_t i = 0; i < g_eh_mod_count; ++i) {
        if (g_eh_mods[i].hi <= lo || g_eh_mods[i].lo >= hi) {
            g_eh_mods[w++] = g_eh_mods[i];
        }
    }
    g_eh_mod_count = w;
    lock_release(&g_eh_lock);

    // Invalidate all cached TrampMeta page/range hints across threads
    bumpTrampCacheEpoch();
    // Clear fast_target for any trampoline slots inside unmapped range
    uint32_t used = __atomic_load_n(&g_tramp_next, __ATOMIC_ACQUIRE);
    for (uint32_t s = 0; s < used; ++s) {
        uint64_t gpc = g_tramp_meta[s].guest_pc;
        if (gpc >= lo && gpc < hi) {
            __atomic_store_n(&g_tramp_meta[s].cached_epoch, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_tramp_meta[s].fast_target, static_cast<void*>(nullptr), __ATOMIC_RELEASE);
        }
    }
}

void hybridLinkerRegisterSpecialNative(const char* symName, uintptr_t addr) {
    if (!symName || !addr) return;
    uint8_t kind = kSpNone;
    if (b_streq(symName, "pthread_create")) {
        kind = kSpPthreadCreate;
    } else if (b_streq(symName, "__cxa_atexit")) {
        kind = kSpCxaAtexit;
    } else if (b_streq(symName, "atexit")) {
        kind = kSpAtexit;
    } else if (b_streq(symName, "pthread_once")) {
        kind = kSpPthreadOnce;
    } else if (b_streq(symName, "pthread_key_create")) {
        kind = kSpPthreadKeyCreate;
    }
    if (kind == kSpNone) return;
    lock_acquire(&g_special_lock);
    for (uint32_t i = 0; i < g_special_count; ++i) {
        if (g_special_addrs[i].addr == addr) { lock_release(&g_special_lock); return; }
    }
    if (g_special_count < kMaxSpecialAddrs) {
        g_special_addrs[g_special_count].addr = addr;
        g_special_addrs[g_special_count].kind = kind;
        __atomic_store_n(&g_special_count, g_special_count + 1u, __ATOMIC_RELEASE);
    }
    lock_release(&g_special_lock);
}

static uint8_t lookupSpecialNativeKind(uintptr_t addr) {
    uint32_t n = __atomic_load_n(&g_special_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; ++i) {
        if (g_special_addrs[i].addr == addr) return g_special_addrs[i].kind;
    }
    return kSpNone;
}

bool hybridLinkerIsSpecialNative(uintptr_t targetPc) {
    return lookupSpecialNativeKind(targetPc) != kSpNone;
}

static bool detectJniRegisterNatives(uintptr_t targetPc, const uint64_t* reg) {
    uintptr_t cached = __atomic_load_n(&g_jni_register_natives_pc, __ATOMIC_ACQUIRE);
    if (cached != 0u) return targetPc == cached;
    if (!isAddrInLibart(targetPc)) return false;
    // Fast filter: RegisterNatives(JNIEnv* x0, jclass x1, const JNINativeMethod* x2, jint x3)
    uint64_t envPtr = reg[0];
    uint64_t methodsPtr = reg[2];
    int32_t nMethods = static_cast<int32_t>(reg[3]);
    if (envPtr < 0x10000ULL || (envPtr & 7ULL) != 0ULL) return false;
    if (methodsPtr < 0x10000ULL || (methodsPtr & 7ULL) != 0ULL) return false;
    if (nMethods <= 0 || nMethods > 512) return false;
    // Check JNIEnv->functions table: [0..3] == nullptr (reserved), [4] (GetVersion) in libart, [215] == targetPc!
    uintptr_t fnTbl = *reinterpret_cast<const uintptr_t*>(envPtr);
    if (fnTbl < 0x10000ULL || (fnTbl & 7ULL) != 0ULL) return false;
    const auto* tbl = reinterpret_cast<const uintptr_t*>(fnTbl);
    if (tbl[0] == 0u && tbl[1] == 0u && tbl[2] == 0u && tbl[3] == 0u &&
        isAddrInLibart(tbl[4]) && tbl[215] == targetPc) {
        __atomic_store_n(&g_jni_register_natives_pc, targetPc, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

bool hybridLinkerInterceptOutbound(uintptr_t targetPc, uint64_t* reg, uint8_t (*vregs)[16],
                                   bool allowSyncCallback) {
    uint8_t kind = lookupSpecialNativeKind(targetPc);
    if (kind == kSpNone && detectJniRegisterNatives(targetPc, reg)) {
        kind = kSpRegisterNatives;
    }
    if (kind == kSpNone) return false;

    if (kind == kSpPthreadCreate) {
        // int pthread_create(pthread_t* t, const pthread_attr_t* attr, void*(*start)(void*), void* arg)
        uint64_t startFn = reg[2];
        if (startFn && inUnsignedRanges(startFn, nullptr)) {
            reg[2] = reinterpret_cast<uint64_t>(allocTrampSlot(startFn));
        }
        svbox_bridge_call_native_fast(targetPc, reg, vregs);
        return true;
    }

    if (kind == kSpPthreadOnce) {
        // int pthread_once(pthread_once_t* once, void (*init_routine)(void))
        uint64_t initFn = reg[1];
        if (initFn && inUnsignedRanges(initFn, nullptr)) {
            reg[1] = reinterpret_cast<uint64_t>(allocTrampSlot(initFn));
        }
        if (!allowSyncCallback) {
            // Unwind SIGSEGV first so nested SIGSEGV inside init_routine cannot touch sigaltstack!
            return false;
        }
        svbox_bridge_call_native_fast(targetPc, reg, vregs);
        return true;
    }

    if (kind == kSpPthreadKeyCreate) {
        // int pthread_key_create(pthread_key_t* key, void (*destructor)(void*))
        uint64_t dtorFn = reg[1];
        if (dtorFn && inUnsignedRanges(dtorFn, nullptr)) {
            reg[1] = reinterpret_cast<uint64_t>(allocTrampSlot(dtorFn));
        } else if (dtorFn && dtorFn == arenaGetLibcFreeAddr()) {
            reg[1] = reinterpret_cast<uint64_t>(&svbox_hr_free_hook);
        }
        svbox_bridge_call_native_fast(targetPc, reg, vregs);
        return true;
    }

    if (kind == kSpCxaAtexit || kind == kSpAtexit) {
        // int __cxa_atexit(void(*func)(void*), void* arg, void* dso) / int atexit(void(*func)(void))
        uint64_t cb = reg[0];
        if (cb && inUnsignedRanges(cb, nullptr)) {
            reg[0] = reinterpret_cast<uint64_t>(allocTrampSlot(cb));
        }
        svbox_bridge_call_native_fast(targetPc, reg, vregs);
        return true;
    }

    if (kind == kSpRegisterNatives) {
        // jint RegisterNatives(JNIEnv* env, jclass clazz, const JNINativeMethod* methods, jint nMethods)
        // Per-.so denylist (built-in + OTA rules.sbpack): wrap normal unsigned .so JNI methods into
        // zero-SIGSEGV pre-signed trampolines while skipping anti-tamper/protector SDKs!
        struct JniNativeMethod {
            const char* name;
            const char* signature;
            void* fnPtr;
        };
        const auto* methods = reinterpret_cast<const JniNativeMethod*>(reg[2]);
        int32_t nMethods = static_cast<int32_t>(reg[3]);
        const int32_t maxWrap = allowSyncCallback ? 256 : 64;
        if (methods && nMethods > 0 && nMethods <= maxWrap) {
            JniNativeMethod wrapped[256];
            bool anyWrapped = false;
            for (int32_t i = 0; i < nMethods; ++i) {
                wrapped[i] = methods[i];
                uint64_t fp = reinterpret_cast<uint64_t>(methods[i].fnPtr);
                hybrid_exec_range rng;
                if (fp && inUnsignedRanges(fp, &rng) && !superblockPackShouldSkipRegNat(rng.path)) {
                    wrapped[i].fnPtr = allocTrampSlot(fp);
                    anyWrapped = true;
                }
            }
            if (anyWrapped) {
                reg[2] = reinterpret_cast<uint64_t>(wrapped);
                svbox_bridge_call_native_fast(targetPc, reg, vregs);
                return true;
            }
        }
        svbox_bridge_call_native_fast(targetPc, reg, vregs);
        return true;
    }

    return false;
}

} // namespace svbox_hr
