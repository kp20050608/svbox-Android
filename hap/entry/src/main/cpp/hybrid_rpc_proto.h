#pragma once

#include <stdint.h>

// Shared binary protocol between freestanding guest libsvbox_hybrid_bridge.so
// and HarmonyOS host HybridJitServer (libentry.so) over shared memfd + futex ring.

constexpr uint32_t kHybridRpcMagic       = 0x5356484Au; // "SVHJ"
constexpr uint32_t kHybridRpcVersion     = 4u;

// memfd layout (up to 4 GiB sparse low-VA arena):
//   [0x000000 .. 0x001000): HybridRpcHeader (control + legacy/async-compile RPC)
//   [0x001000 .. 0x011000): 64 KiB code upload buffer (ARM64 insns for L3 DBT)
//   [0x011000 .. 0x211000): 2 MiB scratch I/O buffer (for out-of-arena pointers in L2-B Wasm)
//   [0x21F000 .. 0x220000): HybridSpscDoorbell (lock-free session wakeup mask)
//   [0x220000 .. 0x230000): 31 x 2 KiB per-thread lock-free SPSC slots (Topology B)
//   [0x230000 .. 0x2AC000): 31 x 16 KiB per-slot HybridSpscAux (pre-staged stack/TLS + guest slow-mem)
//   [0x400000 .. end)     : Guest shared arena (direct zero-copy 4 GiB Wasm Memory 0)
constexpr uint32_t kHybridRpcCodeBufOff      = 0x001000u;
constexpr uint32_t kHybridRpcCodeBufCap      = 0x010000u; // 64 KiB
constexpr uint32_t kHybridRpcScratchOff      = 0x011000u;
constexpr uint32_t kHybridRpcScratchCap      = 0x200000u; // 2 MiB
constexpr uint32_t kHybridRpcArenaDataOff    = 0x211000u;
constexpr uint32_t kHybridRpcSpscDoorbellOff = 0x21F000u;
constexpr uint32_t kHybridRpcSpscSlotsOff    = 0x220000u;
constexpr uint32_t kHybridRpcSpscSlotCount   = 31u;      // bits 0..30 = per-thread SPSC slots
constexpr uint32_t kHybridDoorbellLegacyBit  = 0x80000000u; // bit 31 = legacy HybridRpcHeader wakeup
constexpr uint32_t kHybridRpcSpscSlotStride  = 2048u;
constexpr uint32_t kHybridRpcSpscAuxOff      = 0x230000u;
constexpr uint32_t kHybridRpcSpscAuxStride   = 32768u;    // 31 x 32 KiB = 0xF8000 (ends 0x328000 < 0x400000)
constexpr uint32_t kHybridRpcCtrlMapBytes    = 0x330000u; // covers header + doorbell + 31 slots + 31 aux buffers
constexpr uint32_t kHybridMaxPendingWrites   = 128u;
constexpr uint32_t kHybridSpWinCap           = 12288u;    // 12 KiB live stack window [spPage-4096 .. spPage+8192)

// Stage 3: Fixed offsets inside 64 KiB Wasm Memory 1 (mem1) for zero-callback Stack & TLS access!
constexpr uint32_t kMem1SpWinBaseOff         = 0x0400u; // uint64_t: bottom VA of staged stack window (0 = unused)
constexpr uint32_t kMem1SpWinSizeOff         = 0x0408u; // uint32_t: byte size (0, 4096, 8192, or 12288)
constexpr uint32_t kMem1SpDirtyOff           = 0x040Cu; // uint32_t: set to 1 by Wasm on any store into mem1 stack window
constexpr uint32_t kMem1TlsWinBaseOff        = 0x0410u; // uint64_t: 4 KiB-aligned VA of staged TLS page (0 = unused)
constexpr uint32_t kMem1SpWinDataOff         = 0x4000u; // 12 KiB [0x4000 .. 0x6FFF]: direct-mapped live stack window
constexpr uint32_t kMem1TlsWinDataOff        = 0x8000u; // 4 KiB  [0x8000 .. 0x8FFF]: direct-mapped live TLS page

enum HybridRpcCmd : uint32_t {
    kHybridCmdNone           = 0u,
    kHybridCmdPing           = 1u,
    kHybridCmdExecL2bWasm    = 2u, // Execute precompiled L2-B Source-Wasm export
    kHybridCmdExecL3Dbt      = 3u, // Compile (or WasmCache-load) + run hot ARM64 fn via FORT OH_JSVM
    kHybridCmdReportEvent    = 4u, // Telemetry update (e.g. cold interpreter call count)
    kHybridCmdAsyncCompileL3 = 5u, // Non-blocking background compile submission / readiness poll
    kHybridCmdMountAotLib    = 6u, // Phase 4/5: Content-addressed PIC AOT .wcache mount (0.01ms) + Timing B snapshot
    kHybridCmdExecAotFunc    = 7u, // Phase 4/5: Execute precompiled PIC AOT chunk function over SPSC
};

// Compact entry written by host into kHybridRpcScratchOff on kHybridCmdMountAotLib success
// (8 bytes/entry -> 2 MiB scratch holds up to 262,144 functions per library!).
struct HybridAotMountEntry {
    uint32_t rel_off;   // offset from .so load base (4-byte aligned)
    uint16_t chunk_id;  // owning PIC Wasm chunk ID
    uint16_t table_idx; // Wasm funcref table index within chunk
};
static_assert(sizeof(HybridAotMountEntry) == 8, "HybridAotMountEntry must be 8 bytes");

enum HybridRpcStatus : uint32_t {
    kHybridStPending       = 0u,
    kHybridStOk            = 1u,
    kHybridStFortDisabled  = 2u, // Shield Mode / no FORT ACL -> stay in-process
    kHybridStUnsupported   = 3u, // Function uses unsupported op -> fallback in-process
    kHybridStNativeCall    = 4u, // Yield to guest thread to run 1.0x native call, then resume
    kHybridStError         = 5u,
};

// L2-B Source-Compiled Wasm library exported function IDs (shared between guest bridge & host)
enum HybridL2bSymId : uint32_t {
    kL2bSymNone            = 0u,
    kL2bSymCrc32           = 1u, // crc32(u32 crc, ptr buf, u32 len) -> u32
    kL2bSymAdler32         = 2u, // adler32(u32 adler, ptr buf, u32 len) -> u32
    kL2bSymLz4Decompress   = 3u, // LZ4_decompress_safe(src, dst, compSize, maxDstSize) -> i32
    kL2bSymXxh64           = 4u, // XXH64(ptr input, u64 len, u64 seed) -> u64
    kL2bSymXxh32           = 5u, // XXH32(ptr input, u32 len, u32 seed) -> u32
    kL2bSymFnv1a64         = 6u, // fnv1a64(ptr input, u32 len, u64 seed) -> u64
    kL2bSymBenchShaMix     = 7u, // svbox_wasm_bench_mix(ptr buf, u32 len, u32 rounds) -> u64
};

struct alignas(16) HybridGuestRegs {
    uint64_t x[31];       // X0..X30
    uint64_t sp;          // SP
    uint64_t pc;          // PC
    uint32_t nzcv;        // N(31), Z(30), C(29), V(28)
    uint32_t fpsr;
    uint32_t fpcr;
    uint32_t pause_flag;  // Safepoint flag checked on Wasm DBT backedges (0=run, 1=pause)
    uint64_t tpidr_el0;   // Guest TLS base at +280 (fits in existing alignment slot before v[+288]!)
    alignas(16) uint8_t v[32][16]; // V0..V31 (128-bit NEON/FP) at +288
};

struct HybridRpcHeader {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t req_seq;   // guest increments + FUTEX_WAKE
    volatile uint32_t resp_seq;  // host sets = req_seq + FUTEX_WAKE
    uint32_t cmd;
    uint32_t status;
    uint32_t fort_ready;         // set by host on hello: 1 if OH_JSVM FORT active, 0 otherwise
    uint32_t sym_id;             // HybridL2bSymId for kHybridCmdExecL2bWasm
    uint64_t func_pc;            // guest VA of function entry
    uint64_t func_hash;          // content hash for WasmDiskCache key
    uint64_t range_lo;           // enclosing unsigned_exec_range lo
    uint64_t range_hi;           // enclosing unsigned_exec_range hi
    uint64_t arena_guest_base;   // guest VA of memfd offset 0
    uint32_t code_len;           // bytes uploaded at kHybridRpcCodeBufOff
    uint32_t cache_hit;          // 1 if WasmDiskCache hit
    uint64_t args[8];            // L2-B Wasm arguments (with pointers translated to memfd offsets)
    uint64_t ret_val;            // L2-B return value
    uint64_t exec_ns;            // host execution time (ns) for telemetry
    uint64_t interp_calls_delta; // batched in-process interpreter calls reported to host
    HybridGuestRegs regs;        // full ARM64 state for L3 DBT
};

// Lock-free per-session SPSC doorbell (at kHybridRpcSpscDoorbellOff)
struct alignas(64) HybridSpscDoorbell {
    volatile uint32_t pending_mask;   // bit s = slot s has pending work (bit 31 reserved for legacy hdr)
    volatile uint32_t host_sleeping;  // 1 when host waiter is blocked in futex_wait(&pending_mask)
    volatile uint32_t active_slots;   // bitmask of claimed slots
    uint32_t slot_count;
};

// Lock-free per-thread SPSC slot (31 slots at kHybridRpcSpscSlotsOff, stride = 2048B)
struct alignas(64) HybridSpscSlot {
    volatile uint32_t owner_tid;      // 0 = free, guest tid when claimed via atomic CAS
    volatile uint32_t req_seq;        // guest increments with RELEASE
    volatile uint32_t resp_seq;       // host sets = req_seq with RELEASE
    volatile uint32_t guest_sleeping; // 1 when guest thread is blocked in futex_wait(&wake_seq)
    volatile uint32_t wake_seq;       // host increments + futex_wake on read_req OR final resp_seq
    uint32_t cmd;
    uint32_t status;
    uint32_t sym_id;
    uint32_t cache_hit;
    uint32_t _pad0;
    uint64_t func_pc;
    uint64_t func_hash;
    uint64_t range_lo;
    uint64_t range_hi;
    uint64_t arena_guest_base;
    uint64_t args[8];
    uint64_t ret_val;
    uint64_t exec_ns;
    uint64_t interp_calls_delta;
    HybridGuestRegs regs;             // full ARM64 state for L3 DBT
};

static_assert(sizeof(HybridSpscSlot) <= kHybridRpcSpscSlotStride,
              "HybridSpscSlot must fit within 2048B stride");

struct HybridPendingWrite {
    uint64_t va;
    uint64_t val;
    uint32_t sz;
    uint32_t _pad;
};

// Per-slot 32 KiB auxiliary buffer at kHybridRpcSpscAuxOff + idx * kHybridRpcSpscAuxStride.
// Eliminates cross-process process_vm_readv/writev (EPERM on HongMeng Kernel) by combining:
//   1. Pre-staged out-of-arena 12 KiB stack window & 4 KiB TLS page mapped directly into Wasm mem1 (0 callbacks!);
//   2. On-demand guest-assisted self-process_vm_readv page fetch;
//   3. Transactional guest-side self-process_vm_writev commit on Wasm success.
struct alignas(64) HybridSpscAux {
    uint64_t sp_page_base;            // 4 KiB-aligned bottom VA of staged stack window (0 = unused)
    uint64_t tls_page_base;           // 4 KiB-aligned VA of pre-staged TLS page (0 = unused)
    uint32_t sp_win_size;             // 0, 4096, 8192, or 12288 bytes staged in sp_win[]
    uint32_t sp_dirty;                // set to 1 by host/Wasm if Wasm wrote to mem1 stack window
    volatile uint32_t read_req_seq;   // host increments to ask guest for out-of-arena page read
    volatile uint32_t read_resp_seq;  // guest sets = read_req_seq when read_page is populated
    volatile uint32_t read_ok;        // 0 = fault/EFAULT, 1 = full 4 KiB page, 2 = read_len bytes at read_va
    volatile uint32_t host_wait_read; // 1 when host worker is sleeping in futex_wait(&read_resp_seq)
    uint64_t read_va;                 // requested guest VA (host fills before bumping read_req_seq)
    uint32_t read_len;                // requested byte size (1..8)
    uint32_t write_count;             // 0..kHybridMaxPendingWrites (set by host on committed result)
    uint8_t  sp_page[kHybridSpWinCap]; // 12 KiB live stack window [spPage-4096 .. spPage+8192)
    uint8_t  tls_page[4096];
    uint8_t  read_page[4096];
    HybridPendingWrite writes[kHybridMaxPendingWrites];
};

static_assert(sizeof(HybridSpscAux) <= kHybridRpcSpscAuxStride,
              "HybridSpscAux must fit within 32 KiB stride");

// Initial handshake packet sent over AF_UNIX SOCK_STREAM along with SCM_RIGHTS memfd
struct HybridRpcHello {
    uint32_t magic;
    uint32_t version;
    int32_t  pid;
    uint32_t flags;              // bit0 = 4 GiB naturally-aligned low-VA arena
    uint64_t arena_bytes;        // full 64-bit size (up to 4 GiB = 0x100000000ULL)
    uint64_t arena_guest_base;
    char     comm[32];
};

struct HybridRpcHelloReply {
    uint32_t magic;
    uint32_t version;
    uint32_t fort_ready;
    uint32_t l2b_ready;
    uint32_t spsc_slots_off;
    uint32_t spsc_slot_count;
};
