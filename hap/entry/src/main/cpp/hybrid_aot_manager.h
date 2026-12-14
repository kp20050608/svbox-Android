/* SPDX-License-Identifier: MIT */
/* Phase 4/5 Host-Side PIC Wasm AOT Manager:
 *   - AotLibRegistry: O(1) mounted .aotmeta + 2-level FuncDispatchTable across workers
 *   - Timing A: Automatic APK install/update watcher + 4-core background precompiler
 *   - Timing B: Decrypted plaintext snapshot store + background PIC AOT compilation
 *   - Manual CLI/UI control over AF_UNIX (<runBase>/ipc/aot_ctl.sock) & trigger file
 */
#pragma once

#include "arm64_jit_core/wasm_aot_compiler.h"
#include "arm64_jit_core/wasm_cache.h"
#include "hybrid_jit_server.h"
#include "hybrid_rpc_proto.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace svbox_hybrid {

namespace aot_detail {

inline bool endsWithCaseInsensitive(const std::string& s, const char* suf) {
    size_t sl = std::strlen(suf);
    if (s.size() < sl) return false;
    size_t off = s.size() - sl;
    for (size_t i = 0; i < sl; ++i) {
        char a = s[off + i];
        char b = suf[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

inline std::string baseNameOf(const std::string& p) {
    auto pos = p.find_last_of('/');
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

inline bool isForbiddenDexCodePath(const std::string& p) {
    // Allow app-compiled .odex (ART OAT ELF64) for FORT Wasm AOT; keep non-ELF .vdex/.art/.usym.so excluded.
    return endsWithCaseInsensitive(p, ".oat") ||
           endsWithCaseInsensitive(p, ".vdex") ||
           endsWithCaseInsensitive(p, ".art") ||
           endsWithCaseInsensitive(p, ".usym.so");
}

// Fast deterministic content hash identical to wasm_aot_compiler.cpp hashExecSegmentFast()
inline std::string hashExecRangeFast(const uint8_t* data, size_t len) {
    if (!data || len == 0) return arm64_jit::WasmDiskCache::sha256Hex(nullptr, 0);
    size_t useLen = (len >= 4096u) ? (len & ~4095u) : len;
    if (useLen <= 256u * 1024u) {
        std::vector<uint8_t> buf(useLen + 8u);
        std::memcpy(buf.data(), data, useLen);
        uint64_t sz64 = static_cast<uint64_t>(useLen);
        std::memcpy(buf.data() + useLen, &sz64, 8);
        return arm64_jit::WasmDiskCache::sha256Hex(buf.data(), buf.size());
    }
    std::vector<uint8_t> buf(3u * 65536u + 8u);
    size_t midOff = (useLen / 2u) & ~4095u;
    size_t endOff = useLen - 65536u;
    std::memcpy(buf.data(), data, 65536u);
    std::memcpy(buf.data() + 65536u, data + midOff, 65536u);
    std::memcpy(buf.data() + 131072u, data + endOff, 65536u);
    uint64_t sz64 = static_cast<uint64_t>(useLen);
    std::memcpy(buf.data() + 196608u, &sz64, 8);
    return arm64_jit::WasmDiskCache::sha256Hex(buf.data(), buf.size());
}

inline uint16_t readLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline bool preadAll(int fd, void* dst, size_t len, uint64_t off) {
    auto* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, static_cast<off_t>(off + done));
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

// Parse ZIP EOCD + Central Directory to locate uncompressed (STORE) entries.
struct ZipStoredEntry {
    std::string name;
    uint64_t dataOff = 0;
    uint32_t size = 0;
};

inline bool listApkStoredArm64Sos(const std::string& apkPath,
                                  std::vector<ZipStoredEntry>& entries,
                                  const std::string& exactEntryFilter = "") {
    int fd = open(apkPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 22) {
        close(fd);
        return false;
    }
    uint64_t fsz = static_cast<uint64_t>(st.st_size);
    size_t tailLen = static_cast<size_t>(fsz < 65557ull ? fsz : 65557ull);
    std::vector<uint8_t> tail(tailLen);
    if (!preadAll(fd, tail.data(), tailLen, fsz - tailLen)) {
        close(fd);
        return false;
    }
    int64_t eocdPos = -1;
    for (int64_t i = static_cast<int64_t>(tailLen) - 22; i >= 0; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4b && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            uint16_t commentLen = readLe16(tail.data() + i + 20);
            if (static_cast<size_t>(i) + 22u + commentLen == tailLen) {
                eocdPos = i;
                break;
            }
        }
    }
    if (eocdPos < 0) {
        close(fd);
        return false;
    }
    uint16_t cdCount = readLe16(tail.data() + eocdPos + 10);
    uint32_t cdSize = readLe32(tail.data() + eocdPos + 12);
    uint32_t cdOff = readLe32(tail.data() + eocdPos + 16);
    if (cdSize == 0 || cdSize > 32u * 1024u * 1024u || static_cast<uint64_t>(cdOff) + cdSize > fsz) {
        close(fd);
        return false;
    }
    std::vector<uint8_t> cd(cdSize);
    if (!preadAll(fd, cd.data(), cdSize, cdOff)) {
        close(fd);
        return false;
    }
    size_t pos = 0;
    for (uint16_t ei = 0; ei < cdCount && pos + 46u <= cdSize; ++ei) {
        if (cd[pos] != 0x50 || cd[pos + 1] != 0x4b || cd[pos + 2] != 0x01 || cd[pos + 3] != 0x02) break;
        uint16_t method = readLe16(cd.data() + pos + 10);
        uint32_t compSz = readLe32(cd.data() + pos + 20);
        uint32_t uncompSz = readLe32(cd.data() + pos + 24);
        uint16_t nameLen = readLe16(cd.data() + pos + 28);
        uint16_t extraLen = readLe16(cd.data() + pos + 30);
        uint16_t commLen = readLe16(cd.data() + pos + 32);
        uint32_t lfhOff = readLe32(cd.data() + pos + 42);
        if (pos + 46u + nameLen + extraLen + commLen > cdSize) break;

        if (method == 0 && compSz == uncompSz && uncompSz >= 4096u) {
            std::string name(reinterpret_cast<const char*>(cd.data() + pos + 46u), nameLen);
            bool match = !exactEntryFilter.empty()
                ? (name == exactEntryFilter)
                : (name.rfind("lib/arm64-v8a/", 0) == 0 && endsWithCaseInsensitive(name, ".so"));
            if (match && static_cast<uint64_t>(lfhOff) + 30u <= fsz) {
                uint8_t lfh[30];
                if (preadAll(fd, lfh, sizeof(lfh), lfhOff) &&
                    lfh[0] == 0x50 && lfh[1] == 0x4b && lfh[2] == 0x03 && lfh[3] == 0x04) {
                    uint16_t lNameLen = readLe16(lfh + 26);
                    uint16_t lExtraLen = readLe16(lfh + 28);
                    uint64_t dataOff = static_cast<uint64_t>(lfhOff) + 30ull + lNameLen + lExtraLen;
                    if (dataOff + uncompSz <= fsz) {
                        entries.push_back({std::move(name), dataOff, uncompSz});
                        if (!exactEntryFilter.empty()) break;
                    }
                }
            }
        }
        pos += 46u + nameLen + extraLen + commLen;
    }
    close(fd);
    return !entries.empty();
}

inline bool readSmallOrElfFile(const std::string& path, std::vector<uint8_t>& out, size_t maxBytes = 768u * 1024u * 1024u) {
    auto bang = path.find("!/");
    if (bang != std::string::npos) {
        std::string apkPath = path.substr(0, bang);
        std::string entryName = path.substr(bang + 2);
        std::vector<ZipStoredEntry> entries;
        if (!listApkStoredArm64Sos(apkPath, entries, entryName) || entries.empty()) return false;
        if (entries[0].size < 64u || entries[0].size > maxBytes) return false;
        int fd = open(apkPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        out.resize(entries[0].size);
        bool ok = preadAll(fd, out.data(), out.size(), entries[0].dataOff);
        close(fd);
        if (!ok) out.clear();
        return ok;
    }
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 64 || static_cast<size_t>(st.st_size) > maxBytes) {
        close(fd);
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t done = 0;
    while (done < out.size()) {
        ssize_t n = read(fd, out.data() + done, out.size() - done);
        if (n <= 0) { close(fd); out.clear(); return false; }
        done += static_cast<size_t>(n);
    }
    close(fd);
    return true;
}

inline bool writeFileAtomic(const std::string& path, const uint8_t* data, size_t len) {
    auto slash = path.find_last_of('/');
    if (slash != std::string::npos) {
        std::string dir = path.substr(0, slash);
        (void)mkdir(dir.c_str(), 0775);
    }
    std::string tmp = path + ".tmp." + std::to_string(getpid());
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    size_t done = 0;
    bool ok = true;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n <= 0) { ok = false; break; }
        done += static_cast<size_t>(n);
    }
    close(fd);
    if (!ok) { unlink(tmp.c_str()); return false; }
    if (rename(tmp.c_str(), path.c_str()) != 0) { unlink(tmp.c_str()); return false; }
    return true;
}

// Decrypted plaintext snapshot format (Phase 5 Timing B: packed .so like Hearthstone libil2cpp.so)
// V1 ("SVSNAP01"): [DecryptedSnapHeader] [codeLen bytes]
// V2 ("SVSNAP02"): [DecryptedSnapHeaderV2] [codeLen bytes] [funcCount * {uint32_t relOff, uint32_t byteSize}]
constexpr size_t kMaxSnapshotCodeBytes = 512u * 1024u * 1024u; // 512 MiB (supports unstripped 256+ MiB Unity libil2cpp.so!)

struct DecryptedSnapHeader {
    uint8_t magic[8];     // "SVSNAP01"
    uint32_t execRelLo;
    uint32_t codeLen;
    char soSha256[64];
    char libName[128];
};
static_assert(sizeof(DecryptedSnapHeader) == 208, "DecryptedSnapHeader size");

struct DecryptedSnapHeaderV2 {
    uint8_t magic[8];     // "SVSNAP02"
    uint32_t execRelLo;
    uint32_t codeLen;
    uint32_t funcCount;   // trailing {uint32_t relOff, uint32_t byteSize} pairs from in-memory .eh_frame
    uint32_t reserved;
    char soSha256[64];
    char libName[128];
};
static_assert(sizeof(DecryptedSnapHeaderV2) == 216, "DecryptedSnapHeaderV2 size");

inline bool writeAllToFd(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

inline bool saveDecryptedSnapshot(const std::string& snapDir,
                                  const std::string& libName,
                                  const std::string& shaHex,
                                  uint32_t execRelLo,
                                  const uint8_t* code,
                                  size_t codeLen,
                                  const std::vector<std::pair<uint32_t, uint32_t>>& funcRanges,
                                  std::string& outSnapPath) {
    if (snapDir.empty() || !code || codeLen < 16384u || codeLen > kMaxSnapshotCodeBytes) return false;
    (void)mkdir(snapDir.c_str(), 0755);
    std::string shortKey = shaHex.substr(0, std::min<size_t>(shaHex.size(), 24));
    outSnapPath = snapDir + "/snap_" + shortKey + ".snap";
    struct stat st{};
    if (stat(outSnapPath.c_str(), &st) == 0 && st.st_size > static_cast<off_t>(sizeof(DecryptedSnapHeaderV2))) {
        // Upgrade legacy SVSNAP01 on disk if we now have exact .eh_frame function ranges!
        bool needUpgrade = false;
        if (!funcRanges.empty()) {
            int rfd = open(outSnapPath.c_str(), O_RDONLY | O_CLOEXEC);
            if (rfd >= 0) {
                uint8_t m[8]{};
                if (read(rfd, m, 8) == 8 && std::memcmp(m, "SVSNAP01", 8) == 0) needUpgrade = true;
                close(rfd);
            }
        }
        if (!needUpgrade) return false; // already saved
    }
    DecryptedSnapHeaderV2 hdr{};
    std::memcpy(hdr.magic, "SVSNAP02", 8);
    hdr.execRelLo = execRelLo;
    hdr.codeLen = static_cast<uint32_t>(codeLen);
    hdr.funcCount = static_cast<uint32_t>(std::min<size_t>(funcRanges.size(), 2000000u));
    std::memcpy(hdr.soSha256, shaHex.data(), std::min<size_t>(shaHex.size(), 64));
    std::snprintf(hdr.libName, sizeof(hdr.libName), "%s", libName.c_str());

    // Stream directly to tmp file (avoids duplicating 100+ MiB code buffer in RAM!)
    std::string tmp = outSnapPath + ".tmp." + std::to_string(getpid());
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = writeAllToFd(fd, &hdr, sizeof(hdr)) && writeAllToFd(fd, code, codeLen);
    if (ok && hdr.funcCount > 0u) {
        std::vector<uint32_t> pairs;
        pairs.reserve(static_cast<size_t>(hdr.funcCount) * 2u);
        for (uint32_t i = 0; i < hdr.funcCount; ++i) {
            pairs.push_back(funcRanges[i].first);
            pairs.push_back(funcRanges[i].second);
        }
        ok = writeAllToFd(fd, pairs.data(), pairs.size() * sizeof(uint32_t));
    }
    close(fd);
    if (!ok) { unlink(tmp.c_str()); return false; }
    if (rename(tmp.c_str(), outSnapPath.c_str()) != 0) { unlink(tmp.c_str()); return false; }
    return true;
}

inline bool loadDecryptedSnapshot(const std::string& path,
                                  std::string& outSha,
                                  uint32_t& outExecRelLo,
                                  std::vector<uint8_t>& outCode,
                                  std::vector<std::pair<uint32_t, uint32_t>>& outFuncRanges) {
    outSha.clear();
    outExecRelLo = 0;
    outCode.clear();
    outFuncRanges.clear();
    std::vector<uint8_t> raw;
    if (!readSmallOrElfFile(path, raw, kMaxSnapshotCodeBytes + 32u * 1024u * 1024u)) return false;
    if (raw.size() > sizeof(DecryptedSnapHeaderV2) && std::memcmp(raw.data(), "SVSNAP02", 8) == 0) {
        DecryptedSnapHeaderV2 hdr{};
        std::memcpy(&hdr, raw.data(), sizeof(hdr));
        size_t codeEnd = sizeof(hdr) + static_cast<size_t>(hdr.codeLen);
        if (hdr.codeLen < 16u || codeEnd > raw.size()) return false;
        outSha.assign(hdr.soSha256, 64);
        outExecRelLo = hdr.execRelLo;
        outCode.assign(raw.begin() + sizeof(hdr), raw.begin() + codeEnd);
        size_t availFuncs = (raw.size() - codeEnd) / 8u;
        size_t cnt = std::min<size_t>(hdr.funcCount, availFuncs);
        outFuncRanges.reserve(cnt);
        for (size_t i = 0; i < cnt; ++i) {
            uint32_t rel = 0, sz = 0;
            std::memcpy(&rel, raw.data() + codeEnd + i * 8u, 4);
            std::memcpy(&sz, raw.data() + codeEnd + i * 8u + 4u, 4);
            outFuncRanges.emplace_back(rel, sz);
        }
        return true;
    }
    if (raw.size() > sizeof(DecryptedSnapHeader) && std::memcmp(raw.data(), "SVSNAP01", 8) == 0) {
        DecryptedSnapHeader hdr{};
        std::memcpy(&hdr, raw.data(), sizeof(hdr));
        outSha.assign(hdr.soSha256, 64);
        outExecRelLo = hdr.execRelLo;
        outCode.assign(raw.begin() + sizeof(hdr), raw.end());
        return !outCode.empty();
    }
    return false;
}

// Runtime Hot-Function Profile (.hotprof) for Profile-Guided Hot-Chunk 0 aggregation
inline std::string hotProfilePath(const std::string& cacheDir, const std::string& shaHex) {
    if (cacheDir.empty() || shaHex.size() < 16) return "";
    std::string k = shaHex.substr(0, std::min<size_t>(shaHex.size(), 32));
    return cacheDir + "/hot_" + k + ".hotprof";
}

inline std::vector<uint32_t> loadHotProfile(const std::string& cacheDir, const std::string& shaHex) {
    std::vector<uint32_t> out;
    std::string p = hotProfilePath(cacheDir, shaHex);
    if (p.empty()) return out;
    std::vector<uint8_t> raw;
    if (!readSmallOrElfFile(p, raw, 256u * 1024u) || raw.size() < 12u) return out;
    if (std::memcmp(raw.data(), "SVHOT001", 8) != 0) return out;
    uint32_t cnt = 0;
    std::memcpy(&cnt, raw.data() + 8, 4);
    size_t maxCnt = (raw.size() - 12u) / 4u;
    if (cnt > maxCnt) cnt = static_cast<uint32_t>(maxCnt);
    if (cnt > 2048u) cnt = 2048u;
    out.resize(cnt);
    if (cnt > 0u) std::memcpy(out.data(), raw.data() + 12u, cnt * 4u);
    return out;
}

inline bool saveHotProfile(const std::string& cacheDir, const std::string& shaHex,
                           const std::vector<uint32_t>& relOffs) {
    std::string p = hotProfilePath(cacheDir, shaHex);
    if (p.empty() || relOffs.empty()) return false;
    uint32_t cnt = static_cast<uint32_t>(std::min<size_t>(relOffs.size(), 1024u));
    std::vector<uint8_t> buf(12u + cnt * 4u);
    std::memcpy(buf.data(), "SVHOT001", 8);
    std::memcpy(buf.data() + 8, &cnt, 4);
    std::memcpy(buf.data() + 12, relOffs.data(), cnt * 4u);
    return writeFileAtomic(p, buf.data(), buf.size());
}

} // namespace aot_detail

// Lightweight thread-safe per-library runtime hot-function recorder for Hot-Chunk 0
class AotHotProfiler {
public:
    void recordHit(const std::string& shaHex, uint32_t relOff, const std::string& cacheDir) {
        if (shaHex.size() < 16 || cacheDir.empty()) return;
        std::vector<uint32_t> toFlush;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& ent = libs_[shaHex];
            if (ent.hits.size() < 8192u || ent.hits.find(relOff) != ent.hits.end()) {
                ent.hits[relOff]++;
            }
            ent.totalHits++;
            if (ent.totalHits == 256u || (ent.totalHits & 2047u) == 0u) {
                toFlush = extractTopLocked(ent, 512u);
            }
        }
        if (!toFlush.empty()) {
            (void)aot_detail::saveHotProfile(cacheDir, shaHex, toFlush);
        }
    }

    void flushAll(const std::string& cacheDir) {
        if (cacheDir.empty()) return;
        std::vector<std::pair<std::string, std::vector<uint32_t>>> batch;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& kv : libs_) {
                if (kv.second.hits.size() >= 16u) {
                    batch.emplace_back(kv.first, extractTopLocked(kv.second, 512u));
                }
            }
        }
        for (const auto& item : batch) {
            (void)aot_detail::saveHotProfile(cacheDir, item.first, item.second);
        }
    }

private:
    struct LibHits {
        std::unordered_map<uint32_t, uint32_t> hits;
        uint64_t totalHits = 0;
    };

    static std::vector<uint32_t> extractTopLocked(const LibHits& lh, size_t maxN) {
        std::vector<std::pair<uint32_t, uint32_t>> vec;
        vec.reserve(lh.hits.size());
        for (const auto& kv : lh.hits) vec.emplace_back(kv.second, kv.first);
        if (vec.size() > maxN) {
            std::partial_sort(vec.begin(), vec.begin() + maxN, vec.end(),
                              [](const auto& a, const auto& b) { return a.first > b.first; });
            vec.resize(maxN);
        } else {
            std::sort(vec.begin(), vec.end(),
                      [](const auto& a, const auto& b) { return a.first > b.first; });
        }
        std::vector<uint32_t> out;
        out.reserve(vec.size());
        for (const auto& pr : vec) out.push_back(pr.second);
        return out;
    }

    std::mutex mu_;
    std::unordered_map<std::string, LibHits> libs_;
};

// =============================================================================
// L1 / L2-A Signed Pass-Through Pool Filter (skip already-native signed libs!)
// =============================================================================
class SignedPoolFilter {
public:
    void loadFromManifest(const std::string& manifestPath) {
        std::lock_guard<std::mutex> lk(mu_);
        sha16_.clear();
        sonames_.clear();
        if (manifestPath.empty()) return;
        std::ifstream in(manifestPath);
        if (!in.is_open()) return;
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("#sha256:", 0) == 0) {
                auto tab = line.find('\t');
                if (tab != std::string::npos && tab > 8) {
                    sha16_.insert(line.substr(8, tab - 8));
                }
            } else if (line.rfind("#soname:", 0) == 0) {
                auto tab = line.find('\t');
                if (tab != std::string::npos && tab > 8) {
                    sonames_.insert(line.substr(8, tab - 8));
                }
            }
        }
    }

    bool isSignedNative(const std::string& soPath, const std::vector<uint8_t>& fileBytes) const {
        std::lock_guard<std::mutex> lk(mu_);
        std::string bn = aot_detail::baseNameOf(soPath);
        if (sonames_.count(bn)) return true;
        if (!sha16_.empty() && !fileBytes.empty()) {
            std::string h = arm64_jit::WasmDiskCache::sha256Hex(fileBytes.data(), fileBytes.size());
            if (sha16_.count(h.substr(0, 16))) return true;
        }
        return false;
    }

private:
    mutable std::mutex mu_;
    std::unordered_set<std::string> sha16_;
    std::unordered_set<std::string> sonames_;
};

// =============================================================================
// Mounted AOT Library Registry (shared read-mostly across all 4 FORT workers)
// =============================================================================
struct MountedAotLib {
    uint32_t libId = 0;
    std::string soSha256Hex;
    arm64_jit::AotLibraryMeta meta;
    // Fast O(1) FuncDispatchTable: rel_off -> (chunkId << 16) | tableIdx
    std::unordered_map<uint32_t, uint32_t> relDispatch;
    // Cached sorted HybridAotMountEntry[] (8B packed per entry) for O(1) paginated mount
    std::mutex mountCacheMu;
    std::vector<uint64_t> cachedMountPacked;
    size_t cachedMountKernels = 0;
};

class AotLibRegistry {
public:
    std::shared_ptr<MountedAotLib> findOrMount(const arm64_jit::WasmDiskCache& cache,
                                               const std::string& soSha256Hex,
                                               bool& newlyMounted) {
        newlyMounted = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = bySha_.find(soSha256Hex);
            if (it != bySha_.end()) return it->second;
        }
        std::vector<uint8_t> metaBytes;
        if (!cache.loadAotMeta(soSha256Hex, metaBytes)) return nullptr;
        arm64_jit::AotLibraryMeta meta{};
        if (!arm64_jit::deserializeAotLibraryMeta(metaBytes.data(), metaBytes.size(), meta)) {
            return nullptr;
        }
        if (meta.chunks.empty() || meta.funcs.empty()) return nullptr;
        // Verify at least one valid chunk exists on disk
        bool anyChunkOnDisk = false;
        for (const auto& cm : meta.chunks) {
            if (cm.funcCount > 0u && !cm.cacheKeyHex.empty() && cache.hasAotChunk(cm.cacheKeyHex)) {
                anyChunkOnDisk = true;
                break;
            }
        }
        if (!anyChunkOnDisk) return nullptr;

        auto lib = std::make_shared<MountedAotLib>();
        lib->soSha256Hex = soSha256Hex;
        lib->meta = std::move(meta);
        lib->relDispatch.reserve(lib->meta.funcs.size() * 2);
        for (const auto& f : lib->meta.funcs) {
            if (f.chunkId < 65536u && f.tableIdx < 65536u) {
                lib->relDispatch[f.relOff] = (f.chunkId << 16) | f.tableIdx;
            }
        }

        std::lock_guard<std::mutex> lk(mu_);
        auto it = bySha_.find(soSha256Hex);
        if (it != bySha_.end()) return it->second;
        lib->libId = nextId_++;
        bySha_[soSha256Hex] = lib;
        byId_[lib->libId] = lib;
        newlyMounted = true;
        return lib;
    }

    std::shared_ptr<MountedAotLib> getById(uint32_t libId) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = byId_.find(libId);
        return (it != byId_.end()) ? it->second : nullptr;
    }

    void evict(const std::string& soSha256Hex) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = bySha_.find(soSha256Hex);
        if (it != bySha_.end()) {
            if (it->second) byId_.erase(it->second->libId);
            bySha_.erase(it);
        }
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        bySha_.clear();
        byId_.clear();
    }

    size_t count() const {
        std::lock_guard<std::mutex> lk(mu_);
        return byId_.size();
    }

private:
    mutable std::mutex mu_;
    uint32_t nextId_ = 1u;
    std::unordered_map<std::string, std::shared_ptr<MountedAotLib>> bySha_;
    std::unordered_map<uint32_t, std::shared_ptr<MountedAotLib>> byId_;
};

// =============================================================================
// Discover installed Android native .so libraries under <androidDataDir>/app/
// =============================================================================
struct DiscoveredAppSo {
    std::string pkgName;
    std::string soPath;
    size_t fileSize = 0;
};

inline void scanDirForArm64Sos(const std::string& libDir, const std::string& pkg,
                               std::vector<DiscoveredAppSo>& out,
                               bool allowOdex = false) {
    DIR* d = opendir(libDir.c_str());
    if (!d) return;
    while (struct dirent* de = readdir(d)) {
        if (de->d_name[0] == '.') continue;
        std::string name = de->d_name;
        const bool isSo = aot_detail::endsWithCaseInsensitive(name, ".so");
        const bool isOdex = allowOdex && aot_detail::endsWithCaseInsensitive(name, ".odex");
        if (!isSo && !isOdex) continue;
        if (aot_detail::isForbiddenDexCodePath(name)) continue;
        std::string full = libDir + "/" + name;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 4096) {
            out.push_back({pkg, full, static_cast<size_t>(st.st_size)});
        }
    }
    closedir(d);
}

inline void scanAppDirApksForArm64Sos(const std::string& appDir, const std::string& pkg,
                                      std::vector<DiscoveredAppSo>& out) {
    DIR* d = opendir(appDir.c_str());
    if (!d) return;
    while (struct dirent* de = readdir(d)) {
        if (de->d_name[0] == '.') continue;
        std::string name = de->d_name;
        if (!aot_detail::endsWithCaseInsensitive(name, ".apk")) continue;
        std::string apkPath = appDir + "/" + name;
        struct stat st{};
        if (stat(apkPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4096) continue;
        std::vector<aot_detail::ZipStoredEntry> entries;
        if (aot_detail::listApkStoredArm64Sos(apkPath, entries)) {
            for (const auto& e : entries) {
                out.push_back({pkg, apkPath + "!/" + e.name, e.size});
            }
        }
    }
    closedir(d);
}

// Extracts package name from Android 14 /data/app/~~<rand>/<pkg>-<rand>/
inline std::string extractPkgFromAppDirName(const std::string& dirName) {
    auto dash = dirName.find('-');
    if (dash != std::string::npos && dash > 0) return dirName.substr(0, dash);
    return dirName;
}

inline std::vector<DiscoveredAppSo> discoverAppNativeLibs(const std::string& androidDataDir,
                                                          const std::string& pkgFilter) {
    std::vector<DiscoveredAppSo> out;
    if (androidDataDir.empty()) return out;
    std::string appRoot = androidDataDir + "/app";
    DIR* d1 = opendir(appRoot.c_str());
    if (!d1) return out;
    while (struct dirent* e1 = readdir(d1)) {
        if (e1->d_name[0] == '.') continue;
        std::string p1 = appRoot + "/" + e1->d_name;
        struct stat st1{};
        if (stat(p1.c_str(), &st1) != 0 || !S_ISDIR(st1.st_mode)) continue;

        // Android 11+: /data/app/~~<hash>/<pkg>-<hash>/lib/arm64/ + extractNativeLibs=false APKs
        if (std::strncmp(e1->d_name, "~~", 2) == 0) {
            DIR* d2 = opendir(p1.c_str());
            if (!d2) continue;
            while (struct dirent* e2 = readdir(d2)) {
                if (e2->d_name[0] == '.') continue;
                std::string pkg = extractPkgFromAppDirName(e2->d_name);
                if (!pkgFilter.empty() && pkgFilter != "*" && pkgFilter != "all" && pkg != pkgFilter) {
                    continue;
                }
                std::string appDir = p1 + "/" + e2->d_name;
                scanDirForArm64Sos(appDir + "/lib/arm64", pkg, out, false);
                scanDirForArm64Sos(appDir + "/lib/arm64-v8a", pkg, out, false);
                // Only allow ART .odex Wasm AOT for the synthetic org.svbox.bench benchmark APK;
                // real apps must run Java in signed native libart.so (verify mode) to avoid
                // unsigned base.odex SIGSEGV storms & ART implicit null-check incompatibilities.
                if (pkg == "org.svbox.bench") {
                    scanDirForArm64Sos(appDir + "/oat/arm64", pkg, out, true);
                }
                scanAppDirApksForArm64Sos(appDir, pkg, out);
            }
            closedir(d2);
        } else {
            // Legacy layout: /data/app/<pkg>-<hash>/lib/arm64/ + APKs
            std::string pkg = extractPkgFromAppDirName(e1->d_name);
            if (!pkgFilter.empty() && pkgFilter != "*" && pkgFilter != "all" && pkg != pkgFilter) {
                continue;
            }
            scanDirForArm64Sos(p1 + "/lib/arm64", pkg, out, false);
            scanDirForArm64Sos(p1 + "/lib/arm64-v8a", pkg, out, false);
            if (pkg == "org.svbox.bench") {
                scanDirForArm64Sos(p1 + "/oat/arm64", pkg, out, true);
            }
            scanAppDirApksForArm64Sos(p1, pkg, out);
        }
    }
    closedir(d1);
    // Sort smallest-to-largest first so fast utility/engine libs compile first and large libs follow
    std::sort(out.begin(), out.end(), [](const DiscoveredAppSo& a, const DiscoveredAppSo& b) {
        if (a.fileSize != b.fileSize) return a.fileSize < b.fileSize;
        return a.soPath < b.soPath;
    });
    return out;
}

inline std::vector<DiscoveredAppSo> discoverGmsNativeLibs(const std::string& gmsLayerDir,
                                                          const std::string& androidDataDir,
                                                          const std::string& pkgFilter) {
    std::vector<DiscoveredAppSo> out;
    bool wantAll = pkgFilter.empty() || pkgFilter == "*" || pkgFilter == "all";
    bool wantGms = wantAll || pkgFilter == "com.google.android.gms";
    bool wantVending = wantAll || pkgFilter == "com.android.vending";

    if (!gmsLayerDir.empty()) {
        if (wantGms) {
            scanAppDirApksForArm64Sos(gmsLayerDir + "/system/priv-app/GmsCore", "com.google.android.gms", out);
            scanDirForArm64Sos(gmsLayerDir + "/system/lib64", "com.google.android.gms", out);
        }
        if (wantVending) {
            scanAppDirApksForArm64Sos(gmsLayerDir + "/system/priv-app/Phonesky", "com.android.vending", out);
        }
    }
    if (!androidDataDir.empty()) {
        if (wantGms) {
            auto updated = discoverAppNativeLibs(androidDataDir, "com.google.android.gms");
            out.insert(out.end(), updated.begin(), updated.end());
        }
        if (wantVending) {
            auto updated = discoverAppNativeLibs(androidDataDir, "com.android.vending");
            out.insert(out.end(), updated.begin(), updated.end());
        }
    }
    std::sort(out.begin(), out.end(), [](const DiscoveredAppSo& a, const DiscoveredAppSo& b) {
        if (a.fileSize != b.fileSize) return a.fileSize < b.fileSize;
        return a.soPath < b.soPath;
    });
    out.erase(std::unique(out.begin(), out.end(),
                          [](const DiscoveredAppSo& a, const DiscoveredAppSo& b) { return a.soPath == b.soPath; }),
              out.end());
    return out;
}

// Snapshot installed package directory signatures so Timing A watcher detects new/updated APKs!
inline std::unordered_map<std::string, int64_t> snapshotInstalledAppDirs(const std::string& androidDataDir) {
    std::unordered_map<std::string, int64_t> snap;
    if (androidDataDir.empty()) return snap;
    std::string appRoot = androidDataDir + "/app";
    DIR* d1 = opendir(appRoot.c_str());
    if (!d1) return snap;
    while (struct dirent* e1 = readdir(d1)) {
        if (e1->d_name[0] == '.') continue;
        std::string p1 = appRoot + "/" + e1->d_name;
        struct stat st1{};
        if (stat(p1.c_str(), &st1) != 0 || !S_ISDIR(st1.st_mode)) continue;
        if (std::strncmp(e1->d_name, "~~", 2) == 0) {
            DIR* d2 = opendir(p1.c_str());
            if (!d2) continue;
            while (struct dirent* e2 = readdir(d2)) {
                if (e2->d_name[0] == '.') continue;
                std::string p2 = p1 + "/" + e2->d_name;
                struct stat st2{};
                if (stat(p2.c_str(), &st2) == 0 && S_ISDIR(st2.st_mode)) {
                    std::string pkg = extractPkgFromAppDirName(e2->d_name);
                    if (pkg.find('.') == std::string::npos) continue; // skip transient staging dirs
                    snap[pkg] = static_cast<int64_t>(st2.st_mtime) ^ (static_cast<int64_t>(st2.st_ino) << 16);
                }
            }
            closedir(d2);
        } else {
            std::string pkg = extractPkgFromAppDirName(e1->d_name);
            if (pkg.find('.') == std::string::npos) continue;
            snap[pkg] = static_cast<int64_t>(st1.st_mtime) ^ (static_cast<int64_t>(st1.st_ino) << 16);
        }
    }
    closedir(d1);
    return snap;
}

} // namespace svbox_hybrid
