# Independent Pre-Signed Superblock Pack Architecture (`superblock_pack`)

> **Version**: 1.0  
> **Scope**: Decoupling the pre-signed superblock library & `[[clang::musttail]]` block execution engine into an independent, independently-upgradeable module (`libsvbox_superblocks.so` + OTA `rules.sbpack`), while keeping `libsvbox_hybrid_bridge.so` and `svbox` minimal and stable.

---

## 1. Motivation & Design Principles

Live profiling on HarmonyOS PC (`HAD-W32`, 0-WCM) and binary forensics on `Twoyi` iOS (`libneo_runtime`) revealed three decisive engineering truths:

1. **Stable Core vs. High-Velocity Optimization Pack**:
   - The core bridge (`libsvbox_hybrid_bridge.so`) deals with fragile low-level OS invariants (signals, `sigaltstack`, ARMv8.3 PAC/FPAC, LL/SC atomics, `BridgeStack`, trampoline pool). It should change rarely.
   - Nearly all future performance wins come from expanding **pre-signed native kernels, `[[clang::musttail]]` specialized handlers, whole-loop templates, and app-specific rules**. These must live in an independent module with its own ABI, tests, and upgrade lifecycle.
2. **Breaking the 64-Byte Slot Ceiling (`[[clang::musttail]]` Block Engine)**:
   - The 64B-stride assembly table in `asm_exec_core.S` caps handlers at 16 instructions and forces 16B `IrInsn` bit-unpacking on every step.
   - By adding a single `IR_EXT_SUPERBLOCK` escape slot in `asm_exec_core.S`, the independent `libsvbox_superblocks.so` owns an unlimited-size C++ `-O3` **`[[clang::musttail]]` specialized block & whole-loop engine** (supporting full NEON/FP vector families, template-specialized `bound_*`/`packed_*` idioms, and multi-block chaining with zero stack growth).
3. **Two-Tier Hot-Update Model under HarmonyOS 0-WCM**:
   - **Tier A — Signed Native Pack (`libsvbox_superblocks.so`)**: Freestanding zero-libc PIE ELF loaded via signed `mmap(PROT_READ|PROT_EXEC)`. Search order:
     1. `/data/storage/el1/bundle/superblock_pack/libs/arm64/libsvbox_superblocks.so` *(independent HSP upgrade override)*
     2. `/data/storage/el1/bundle/libs/arm64/libsvbox_superblocks.so` *(built-in HAP default)*
   - **Tier B — Pure-Data OTA Pack (`/data/storage/el2/base/files/superblocks/rules.sbpack`)**: Zero code-signing requirement, instant cloud OTA update! Carries:
     - Dynamic `RegisterNatives` `.so` denylist/allowlist rules (protecting against new anti-tamper/protector SDKs without app rebuild);
     - Data-driven loop/superblock matching rules binding newly discovered commercial patterns to pre-signed parameterized kernels;
     - Runtime tuning knobs & crash-safe rollback guard (`rules.sbpack.arm`).

---

## 2. Directory & Module Split

```text
svbox-Android/
├── hap/entry/src/main/cpp/hybrid_runtime/     # [STABLE CORE: libsvbox_hybrid_bridge.so]
│   ├── bridge_entry.cpp                       # Entry, 4096-slot lockless hot table, Hotspot Profiler
│   ├── hybrid_linker.cpp                      # 32K trampoline pool, per-.so RegisterNatives denylist
│   ├── ir_page_cache.cpp                      # 4 KiB IrPage cache + Layer A fusion + pack hook
│   ├── asm_exec_core.S                        # Base T0 + 19 Layer A + IR_EXT_SUPERBLOCK escape
│   ├── asm_helpers.cpp                        # Page retarget, native fast-call, IR_FALLBACK profiler
│   └── superblock_loader.cpp                  # Zero-libc freestanding PIE loader for libsvbox_superblocks.so
│
└── superblock_pack/                           # [INDEPENDENT PACK: libsvbox_superblocks.so]
    ├── CMakeLists.txt                         # Standalone freestanding PIE target + host unit test target
    ├── include/superblock_abi.h               # Stable C ABI v1 (shared between bridge & pack)
    ├── src/
    │   ├── pack_entry.cpp                     # _start_superblocks + SvboxSuperblockPackV1 export + stats
    │   ├── ota_rules.cpp                      # rules.sbpack parser, CRC32 check, rollback guard, denylist
    │   ├── musttail_engine.cpp                # [[clang::musttail]] specialized block & NEON/FP engine
    │   ├── loop_kernels.cpp                   # Whole-loop native & NEON kernels (XOR/rotXOR/memcpy/mat4/fdot/...)
    │   └── page_optimizer.cpp                 # Page-level loop recognizer + musttail block compiler
    └── tests/
        └── test_superblock_pack.cpp           # Host-side equivalence & OTA rule validation tests
```

---

## 3. Stable C ABI v1 (`superblock_abi.h`)

The bridge and pack communicate **exclusively** through POD C structs and function pointers with `abi_version = 1` and explicit `struct_size` checks:

- **Host → Pack (`SvboxSbHostApiV1`)**: `raw_syscall`, `log_event`, `find_range`, `is_tramp_addr`, `unwrap_tramp_addr`.
- **Pack → Host (`SvboxSuperblockPackV1`)**:
  - `pack_version`, `pack_name`, `capabilities`
  - `optimize_page(IrInsn* insns, uint32_t count, uint64_t page_va, uint64_t range_lo, uint64_t range_hi)`: called once per decoded 4 KiB page; rewrites matched loops & hot basic blocks to `IR_EXT_SUPERBLOCK` with descriptor index in `ins.imm`.
  - `exec_ext_superblock(SvboxSbExecCtx* ctx, const IrInsn* ins)`: executes either a whole-loop native kernel OR enters the `[[clang::musttail]]` chained block engine; returns `0` (jump to `ctx->cur_pc`), `1` (retarget/exit), or `-1` (fallback to original instruction).
  - `invalidate_range(uint64_t lo, uint64_t hi)`: cleans up descriptors & chained block pointers on `munmap` / self-modifying code.
  - `should_skip_register_natives(const char* so_path)`: evaluates built-in + OTA `rules.sbpack` protector denylist.
  - `reload_ota_rules(const char* path)`: reloads pure-data OTA pack with CRC32 validation and automatic rollback.
  - `get_stats(SvboxSbStatsV1* out)`: exports Layer B loop hits, musttail block hits, musttail insns executed, OTA pack version, and denylist hits.

---

## 4. `rules.sbpack` Binary Format (OTA Hot-Update)

```text
Header (32 bytes, little-endian):
  uint32_t magic;        // 0x4B504253 ("SBPK")
  uint16_t abi_version;  // 1
  uint16_t flags;
  uint32_t pack_version; // Monotonic release version
  uint32_t crc32;        // CRC32 over payload bytes [32 .. file_size)
  uint32_t num_records;
  uint32_t reserved[3];

Records (TLV, 4-byte aligned):
  uint16_t type;         // 1=REGNAT_DENY_SUBSTR, 2=REGNAT_ALLOW_SUBSTR,
                         // 3=TUNING_KV, 4=LOOP_PATTERN_RULE
  uint16_t len;
  uint8_t  data[len];
```

**Crash-Safe Rollback**: Before loading an OTA `rules.sbpack`, `ota_rules.cpp` checks for a stale `.arm` marker written during a previous failed load. If found, it skips the OTA file and falls back cleanly to built-in rules.

---

## 5. Companion Core Improvements

1. **Per-`.so` `RegisterNatives` Denylist**: Re-enables zero-SIGSEGV trampoline wrapping for all normal unsigned `.so`s (`libil2cpp.so`, `libunity.so`, Bilibili libs, etc.) while excluding anti-tamper/packer libs (`StubApp`, `nesec`, `jiagu`, `DexHelper`, `txshield`, `secneo`, `libexecmain`) plus any OTA-added entries.
2. **4096-Slot Lock-Free Hot Function Table**: Replaces the 256-slot global-spinlock `g_hot_funcs[]` in `bridge_entry.cpp`, eliminating multi-thread contention and repeated failed L3 RPC churn.
3. **Lightweight Live Hotspot Profiler**: Aggregates `sigsegv_entries`, `tramp_entries`, `fallback_count`, Top-8 `IR_FALLBACK` raw instruction patterns, and superblock hit telemetry, emitting compact periodic summaries for data-driven block mining.
