/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace arm64_jit {

// Persistent disk cache for compiled HarmonyOS JSVM Wasm native machine code
// (produced by OH_JSVM_CreateWasmCache and reloaded via OH_JSVM_CompileWasmModule).
// Supports:
//   - Legacy per-function 64-bit FNV-1a .wcache entries (L2-B / L3 DBT)
//   - Phase 4/5 PIC chunked AOT .wcache entries keyed by SHA-256(abi_ver || so_sha256 || chunk_id)
//     storing both PIC .wasm wire bytes + JSVM native machine code blob for < 1 ms zero-recompile reload
//   - Per-library .aotmeta manifests mapping .so relative offsets -> (chunkId, tableIdx, cacheKey).
class WasmDiskCache {
public:
    WasmDiskCache() = default;
    explicit WasmDiskCache(const std::string& cacheDir);

    bool setDirectory(const std::string& cacheDir);
    bool isEnabled() const { return !dir_.empty(); }
    const std::string& directory() const { return dir_; }

    // Stable 64-bit FNV-1a hash of arbitrary byte buffer (with optional domain seed).
    static uint64_t hashBytes(const uint8_t* data, size_t len, uint64_t seed = 0xcbf29ce484222325ULL);

    // Pure-C++ FIPS 180-4 SHA-256 (zero external OpenSSL dependency).
    static void sha256(const uint8_t* data, size_t len, uint8_t outDigest[32]);
    static std::string formatSha256Hex(const uint8_t digest[32]);
    static std::string sha256Hex(const uint8_t* data, size_t len);
    static std::string makeAotChunkKeyHex(uint32_t abiVersion,
                                          const std::string& soSha256Hex,
                                          uint32_t chunkId);

    // Legacy 64-bit FNV-1a cache API (used by L2-B and dynamic L3 DBT).
    bool load(uint64_t wasmHash, uint32_t wasmSize, std::vector<uint8_t>& outCache) const;
    bool store(uint64_t wasmHash, uint32_t wasmSize,
               const uint8_t* cacheData, size_t cacheSize) const;

    // Phase 4/5 content-addressed PIC AOT chunk cache API:
    // Stores/loads both PIC Wasm wire bytes and OH_JSVM compiled native machine code blob
    // atomically in a single <key>.aot.wcache file with SHA-256 integrity verification.
    bool loadAotChunk(const std::string& cacheKeyHex,
                      std::vector<uint8_t>& outWasmBytes,
                      std::vector<uint8_t>& outCacheBlob) const;
    bool storeAotChunk(const std::string& cacheKeyHex,
                       const uint8_t* wasmData, size_t wasmSize,
                       const uint8_t* cacheData, size_t cacheSize) const;
    bool hasAotChunk(const std::string& cacheKeyHex) const;

    // Library manifest (<so_sha256>.aotmeta) storage.
    bool loadAotMeta(const std::string& soSha256Hex, std::vector<uint8_t>& outMeta) const;
    bool storeAotMeta(const std::string& soSha256Hex, const uint8_t* data, size_t len) const;
    bool hasAotMeta(const std::string& soSha256Hex) const;

    // Remove all .wcache and .aotmeta files in the cache directory.
    void clear() const;

    // Cache inspection helpers for telemetry / svbox_aot_ctl CLI.
    size_t entryCount() const;
    size_t aotChunkCount() const;
    size_t aotMetaCount() const;
    size_t totalBytes() const;
    std::vector<std::string> listAotMetas() const;

private:
    std::string pathForKey(uint64_t wasmHash) const;
    std::string pathForAotChunk(const std::string& cacheKeyHex) const;
    std::string pathForAotMeta(const std::string& soSha256Hex) const;
    std::string dir_;
};

} // namespace arm64_jit
