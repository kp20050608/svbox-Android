/* SPDX-License-Identifier: MIT */
#include "arm64_jit_core/wasm_cache.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace arm64_jit {

namespace {

constexpr uint8_t kWasmCacheMagic[8] = {'P', 'V', 'M', 'W', 'C', '0', '1', '\0'};
constexpr uint8_t kAotChunkMagic[8]  = {'S', 'V', 'A', 'O', 'T', '0', '1', '\0'};

struct WasmCacheHeader {
    uint8_t magic[8];
    uint64_t wasmHash;
    uint32_t wasmSize;
    uint32_t cacheSize;
    uint64_t payloadHash;
};
static_assert(sizeof(WasmCacheHeader) == 32, "WasmCacheHeader must be 32 bytes");

struct AotChunkCacheHeader {
    uint8_t magic[8];
    uint32_t wasmSize;
    uint32_t cacheSize;
    uint64_t wasmFnv;
    uint64_t cacheFnv;
    uint8_t keySha256[32];
};
static_assert(sizeof(AotChunkCacheHeader) == 64, "AotChunkCacheHeader must be 64 bytes");

bool mkdirRecursive(const std::string& dir) {
    if (dir.empty() || dir == "/") return true;
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    size_t pos = dir.rfind('/');
    if (pos != std::string::npos && pos > 0) {
        if (!mkdirRecursive(dir.substr(0, pos))) return false;
    }
    return mkdir(dir.c_str(), 0755) == 0 || stat(dir.c_str(), &st) == 0;
}

bool writeAllFd(int fd, const uint8_t* data, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

bool readAllFd(int fd, uint8_t* data, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, data + done, len - done);
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

void sha256Compress(uint32_t st[8], const uint8_t block[64]) {
    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4 + 0]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8)  |
               (static_cast<uint32_t>(block[i * 4 + 3]));
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kK[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

bool parseHex32(const std::string& hex, uint8_t out[32]) {
    if (hex.size() != 64) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (int i = 0; i < 32; ++i) {
        int hi = nib(hex[i * 2]);
        int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string sanitizeHexKey(const std::string& key) {
    std::string out;
    out.reserve(key.size());
    for (char c : key) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) out.push_back(c);
        else if (c >= 'A' && c <= 'F') out.push_back(static_cast<char>(c + ('a' - 'A')));
    }
    return out;
}

} // namespace

WasmDiskCache::WasmDiskCache(const std::string& cacheDir) {
    setDirectory(cacheDir);
}

bool WasmDiskCache::setDirectory(const std::string& cacheDir) {
    if (cacheDir.empty()) {
        dir_.clear();
        return true;
    }
    if (!mkdirRecursive(cacheDir)) {
        dir_.clear();
        return false;
    }
    dir_ = cacheDir;
    while (dir_.size() > 1 && dir_.back() == '/') dir_.pop_back();
    return true;
}

uint64_t WasmDiskCache::hashBytes(const uint8_t* data, size_t len, uint64_t seed) {
    uint64_t h = seed;
    constexpr uint64_t kPrime = 0x100000001b3ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= kPrime;
    }
    return h;
}

void WasmDiskCache::sha256(const uint8_t* data, size_t len, uint8_t outDigest[32]) {
    uint32_t st[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    size_t pos = 0;
    while (pos + 64 <= len) {
        sha256Compress(st, data + pos);
        pos += 64;
    }
    uint8_t tail[128]{};
    size_t rem = len - pos;
    if (rem > 0 && data) std::memcpy(tail, data + pos, rem);
    tail[rem] = 0x80u;
    size_t totalTail = (rem + 9 <= 64) ? 64u : 128u;
    uint64_t bitLen = static_cast<uint64_t>(len) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        tail[totalTail - 1 - i] = static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu);
    }
    sha256Compress(st, tail);
    if (totalTail == 128u) sha256Compress(st, tail + 64);

    for (int i = 0; i < 8; ++i) {
        outDigest[i * 4 + 0] = static_cast<uint8_t>((st[i] >> 24) & 0xFFu);
        outDigest[i * 4 + 1] = static_cast<uint8_t>((st[i] >> 16) & 0xFFu);
        outDigest[i * 4 + 2] = static_cast<uint8_t>((st[i] >> 8) & 0xFFu);
        outDigest[i * 4 + 3] = static_cast<uint8_t>(st[i] & 0xFFu);
    }
}

std::string WasmDiskCache::formatSha256Hex(const uint8_t digest[32]) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s(64, '0');
    for (int i = 0; i < 32; ++i) {
        s[i * 2 + 0] = kHex[(digest[i] >> 4) & 0xFu];
        s[i * 2 + 1] = kHex[digest[i] & 0xFu];
    }
    return s;
}

std::string WasmDiskCache::sha256Hex(const uint8_t* data, size_t len) {
    uint8_t d[32]{};
    sha256(data, len, d);
    return formatSha256Hex(d);
}

std::string WasmDiskCache::makeAotChunkKeyHex(uint32_t abiVersion,
                                              const std::string& soSha256Hex,
                                              uint32_t chunkId) {
    uint8_t buf[80]{};
    size_t pos = 0;
    buf[pos++] = static_cast<uint8_t>(abiVersion & 0xFFu);
    buf[pos++] = static_cast<uint8_t>((abiVersion >> 8) & 0xFFu);
    buf[pos++] = static_cast<uint8_t>((abiVersion >> 16) & 0xFFu);
    buf[pos++] = static_cast<uint8_t>((abiVersion >> 24) & 0xFFu);
    std::string norm = sanitizeHexKey(soSha256Hex);
    size_t copyLen = std::min<size_t>(norm.size(), 64u);
    std::memcpy(buf + pos, norm.data(), copyLen);
    pos += copyLen;
    buf[pos++] = static_cast<uint8_t>(chunkId & 0xFFu);
    buf[pos++] = static_cast<uint8_t>((chunkId >> 8) & 0xFFu);
    buf[pos++] = static_cast<uint8_t>((chunkId >> 16) & 0xFFu);
    buf[pos++] = static_cast<uint8_t>((chunkId >> 24) & 0xFFu);
    return sha256Hex(buf, pos);
}

std::string WasmDiskCache::pathForKey(uint64_t wasmHash) const {
    char name[64];
    std::snprintf(name, sizeof(name), "/%016llx.wcache",
                  static_cast<unsigned long long>(wasmHash));
    return dir_ + name;
}

std::string WasmDiskCache::pathForAotChunk(const std::string& cacheKeyHex) const {
    std::string k = sanitizeHexKey(cacheKeyHex);
    if (k.size() > 32) k.resize(32); // 128-bit collision-free filename prefix, full 256-bit in header
    return dir_ + "/aot_" + k + ".wcache";
}

std::string WasmDiskCache::pathForAotMeta(const std::string& soSha256Hex) const {
    std::string k = sanitizeHexKey(soSha256Hex);
    if (k.size() > 32) k.resize(32);
    return dir_ + "/lib_" + k + ".aotmeta";
}

bool WasmDiskCache::load(uint64_t wasmHash, uint32_t wasmSize,
                         std::vector<uint8_t>& outCache) const {
    outCache.clear();
    if (dir_.empty()) return false;

    std::string path = pathForKey(wasmHash);
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    WasmCacheHeader hdr{};
    if (!readAllFd(fd, reinterpret_cast<uint8_t*>(&hdr), sizeof(hdr))) {
        close(fd);
        return false;
    }
    if (std::memcmp(hdr.magic, kWasmCacheMagic, sizeof(kWasmCacheMagic)) != 0 ||
        hdr.wasmHash != wasmHash ||
        hdr.wasmSize != wasmSize ||
        hdr.cacheSize == 0 ||
        hdr.cacheSize > (32u * 1024u * 1024u)) {
        close(fd);
        return false;
    }

    outCache.resize(hdr.cacheSize);
    if (!readAllFd(fd, outCache.data(), hdr.cacheSize)) {
        close(fd);
        outCache.clear();
        return false;
    }
    close(fd);

    if (hashBytes(outCache.data(), outCache.size()) != hdr.payloadHash) {
        outCache.clear();
        return false;
    }
    return true;
}

bool WasmDiskCache::store(uint64_t wasmHash, uint32_t wasmSize,
                          const uint8_t* cacheData, size_t cacheSize) const {
    if (dir_.empty() || !cacheData || cacheSize == 0 ||
        cacheSize > (32u * 1024u * 1024u)) {
        return false;
    }

    WasmCacheHeader hdr{};
    std::memcpy(hdr.magic, kWasmCacheMagic, sizeof(kWasmCacheMagic));
    hdr.wasmHash = wasmHash;
    hdr.wasmSize = wasmSize;
    hdr.cacheSize = static_cast<uint32_t>(cacheSize);
    hdr.payloadHash = hashBytes(cacheData, cacheSize);

    std::string finalPath = pathForKey(wasmHash);
    char tmpSuffix[64];
    std::snprintf(tmpSuffix, sizeof(tmpSuffix), ".tmp.%d", static_cast<int>(getpid()));
    std::string tmpPath = finalPath + tmpSuffix;

    int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;

    bool ok = writeAllFd(fd, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr)) &&
              writeAllFd(fd, cacheData, cacheSize);
    close(fd);

    if (!ok) {
        unlink(tmpPath.c_str());
        return false;
    }
    if (rename(tmpPath.c_str(), finalPath.c_str()) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

bool WasmDiskCache::loadAotChunk(const std::string& cacheKeyHex,
                                 std::vector<uint8_t>& outWasmBytes,
                                 std::vector<uint8_t>& outCacheBlob) const {
    outWasmBytes.clear();
    outCacheBlob.clear();
    if (dir_.empty()) return false;
    uint8_t expectedKey[32]{};
    if (!parseHex32(cacheKeyHex, expectedKey)) return false;

    std::string path = pathForAotChunk(cacheKeyHex);
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    AotChunkCacheHeader hdr{};
    if (!readAllFd(fd, reinterpret_cast<uint8_t*>(&hdr), sizeof(hdr))) {
        close(fd);
        return false;
    }
    if (std::memcmp(hdr.magic, kAotChunkMagic, sizeof(kAotChunkMagic)) != 0 ||
        std::memcmp(hdr.keySha256, expectedKey, 32) != 0 ||
        hdr.wasmSize == 0 || hdr.wasmSize > (32u * 1024u * 1024u) ||
        hdr.cacheSize > (64u * 1024u * 1024u)) {
        close(fd);
        return false;
    }

    outWasmBytes.resize(hdr.wasmSize);
    if (!readAllFd(fd, outWasmBytes.data(), hdr.wasmSize)) {
        close(fd);
        outWasmBytes.clear();
        return false;
    }
    if (hdr.cacheSize > 0) {
        outCacheBlob.resize(hdr.cacheSize);
        if (!readAllFd(fd, outCacheBlob.data(), hdr.cacheSize)) {
            close(fd);
            outWasmBytes.clear();
            outCacheBlob.clear();
            return false;
        }
    }
    close(fd);

    if (hashBytes(outWasmBytes.data(), outWasmBytes.size()) != hdr.wasmFnv) {
        outWasmBytes.clear();
        outCacheBlob.clear();
        return false;
    }
    if (!outCacheBlob.empty() &&
        hashBytes(outCacheBlob.data(), outCacheBlob.size()) != hdr.cacheFnv) {
        outWasmBytes.clear();
        outCacheBlob.clear();
        return false;
    }
    return true;
}

bool WasmDiskCache::storeAotChunk(const std::string& cacheKeyHex,
                                  const uint8_t* wasmData, size_t wasmSize,
                                  const uint8_t* cacheData, size_t cacheSize) const {
    if (dir_.empty() || !wasmData || wasmSize == 0 || wasmSize > (32u * 1024u * 1024u) ||
        cacheSize > (64u * 1024u * 1024u)) {
        return false;
    }
    uint8_t keyBytes[32]{};
    if (!parseHex32(cacheKeyHex, keyBytes)) return false;

    AotChunkCacheHeader hdr{};
    std::memcpy(hdr.magic, kAotChunkMagic, sizeof(kAotChunkMagic));
    hdr.wasmSize = static_cast<uint32_t>(wasmSize);
    hdr.cacheSize = static_cast<uint32_t>(cacheSize);
    hdr.wasmFnv = hashBytes(wasmData, wasmSize);
    hdr.cacheFnv = (cacheData && cacheSize > 0) ? hashBytes(cacheData, cacheSize) : 0ULL;
    std::memcpy(hdr.keySha256, keyBytes, 32);

    std::string finalPath = pathForAotChunk(cacheKeyHex);
    char tmpSuffix[64];
    std::snprintf(tmpSuffix, sizeof(tmpSuffix), ".tmp.%d.%llu",
                  static_cast<int>(getpid()),
                  static_cast<unsigned long long>(hdr.wasmFnv & 0xFFFFULL));
    std::string tmpPath = finalPath + tmpSuffix;

    int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;

    bool ok = writeAllFd(fd, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr)) &&
              writeAllFd(fd, wasmData, wasmSize);
    if (ok && cacheData && cacheSize > 0) {
        ok = writeAllFd(fd, cacheData, cacheSize);
    }
    close(fd);
    if (!ok) {
        unlink(tmpPath.c_str());
        return false;
    }
    if (rename(tmpPath.c_str(), finalPath.c_str()) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

bool WasmDiskCache::hasAotChunk(const std::string& cacheKeyHex) const {
    if (dir_.empty() || cacheKeyHex.size() != 64) return false;
    struct stat st{};
    return stat(pathForAotChunk(cacheKeyHex).c_str(), &st) == 0 && st.st_size >= static_cast<off_t>(sizeof(AotChunkCacheHeader));
}

bool WasmDiskCache::loadAotMeta(const std::string& soSha256Hex, std::vector<uint8_t>& outMeta) const {
    outMeta.clear();
    if (dir_.empty()) return false;
    std::string path = pathForAotMeta(soSha256Hex);
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 16 * 1024 * 1024) {
        close(fd);
        return false;
    }
    outMeta.resize(static_cast<size_t>(st.st_size));
    bool ok = readAllFd(fd, outMeta.data(), outMeta.size());
    close(fd);
    if (!ok) outMeta.clear();
    return ok;
}

bool WasmDiskCache::storeAotMeta(const std::string& soSha256Hex, const uint8_t* data, size_t len) const {
    if (dir_.empty() || !data || len == 0 || len > 16 * 1024 * 1024) return false;
    std::string finalPath = pathForAotMeta(soSha256Hex);
    char tmpSuffix[64];
    std::snprintf(tmpSuffix, sizeof(tmpSuffix), ".tmp.%d", static_cast<int>(getpid()));
    std::string tmpPath = finalPath + tmpSuffix;

    int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = writeAllFd(fd, data, len);
    close(fd);
    if (!ok) {
        unlink(tmpPath.c_str());
        return false;
    }
    if (rename(tmpPath.c_str(), finalPath.c_str()) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

bool WasmDiskCache::hasAotMeta(const std::string& soSha256Hex) const {
    if (dir_.empty()) return false;
    struct stat st{};
    return stat(pathForAotMeta(soSha256Hex).c_str(), &st) == 0 && st.st_size > 0;
}

void WasmDiskCache::clear() const {
    if (dir_.empty()) return;
    DIR* d = opendir(dir_.c_str());
    if (!d) return;
    while (struct dirent* de = readdir(d)) {
        const char* n = de->d_name;
        size_t len = std::strlen(n);
        if ((len > 7 && std::strcmp(n + len - 7, ".wcache") == 0) ||
            (len > 8 && std::strcmp(n + len - 8, ".aotmeta") == 0)) {
            unlink((dir_ + "/" + n).c_str());
        }
    }
    closedir(d);
}

size_t WasmDiskCache::entryCount() const {
    if (dir_.empty()) return 0;
    DIR* d = opendir(dir_.c_str());
    if (!d) return 0;
    size_t count = 0;
    while (struct dirent* de = readdir(d)) {
        const char* n = de->d_name;
        size_t len = std::strlen(n);
        if (len > 7 && std::strcmp(n + len - 7, ".wcache") == 0) {
            ++count;
        }
    }
    closedir(d);
    return count;
}

size_t WasmDiskCache::aotChunkCount() const {
    if (dir_.empty()) return 0;
    DIR* d = opendir(dir_.c_str());
    if (!d) return 0;
    size_t count = 0;
    while (struct dirent* de = readdir(d)) {
        const char* n = de->d_name;
        size_t len = std::strlen(n);
        if (len > 11 && std::strncmp(n, "aot_", 4) == 0 &&
            std::strcmp(n + len - 7, ".wcache") == 0) {
            ++count;
        }
    }
    closedir(d);
    return count;
}

size_t WasmDiskCache::aotMetaCount() const {
    if (dir_.empty()) return 0;
    DIR* d = opendir(dir_.c_str());
    if (!d) return 0;
    size_t count = 0;
    while (struct dirent* de = readdir(d)) {
        const char* n = de->d_name;
        size_t len = std::strlen(n);
        if (len > 8 && std::strcmp(n + len - 8, ".aotmeta") == 0) {
            ++count;
        }
    }
    closedir(d);
    return count;
}

size_t WasmDiskCache::totalBytes() const {
    if (dir_.empty()) return 0;
    DIR* d = opendir(dir_.c_str());
    if (!d) return 0;
    size_t total = 0;
    while (struct dirent* de = readdir(d)) {
        const char* n = de->d_name;
        size_t len = std::strlen(n);
        if ((len > 7 && std::strcmp(n + len - 7, ".wcache") == 0) ||
            (len > 8 && std::strcmp(n + len - 8, ".aotmeta") == 0)) {
            struct stat st{};
            if (stat((dir_ + "/" + n).c_str(), &st) == 0 && st.st_size > 0) {
                total += static_cast<size_t>(st.st_size);
            }
        }
    }
    closedir(d);
    return total;
}

std::vector<std::string> WasmDiskCache::listAotMetas() const {
    std::vector<std::string> out;
    if (dir_.empty()) return out;
    DIR* d = opendir(dir_.c_str());
    if (!d) return out;
    while (struct dirent* de = readdir(d)) {
        const char* n = de->d_name;
        size_t len = std::strlen(n);
        if (len > 12 && std::strncmp(n, "lib_", 4) == 0 &&
            std::strcmp(n + len - 8, ".aotmeta") == 0) {
            out.emplace_back(n + 4, len - 12);
        }
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace arm64_jit
