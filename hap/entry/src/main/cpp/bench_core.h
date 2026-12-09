/* SPDX-License-Identifier: MIT */
/* Identical, zero-libc-dependency ARM64 benchmark kernel compiled into BOTH:
 *   1. Host `libentry.so` (HarmonyOS native baseline)
 *   2. Freestanding PIE `libsvbox_bench.so` (executed inside Android 14 container via svbox)
 * Guarantees 100% apples-to-apples CPU (ARMv8 SHA2 + ALU), Memory (memcpy), and Storage I/O comparison! */
#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace svbox_bench_core {

struct BenchOps {
    double (*nowMs)();
    int (*openFile)(const char* path, int flags, int mode);
    long (*readFile)(int fd, void* buf, size_t len);
    long (*writeFile)(int fd, const void* buf, size_t len);
    int (*fsyncFile)(int fd);
    int (*closeFile)(int fd);
    int (*unlinkFile)(const char* path);
    int (*mkdirPath)(const char* path, int mode);
    int (*rmdirPath)(const char* path);
    void* (*allocBuf)(size_t len);
    void (*freeBuf)(void* p, size_t len);
};

struct BenchResult {
    double cpuShaMs;
    double cpuShaMbps;
    int cpuHwSha2;
    uint32_t cpuShaChk;

    double aluMs;
    uint32_t aluChk;

    double memMs;
    double memGbps;

    double wrMs;
    double wrMbps;
    double rdMs;
    double rdMbps;
    double smMs;
    double smOps;
};

static constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t Rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static inline void Sha256BlocksPortable(uint32_t state[8], const uint8_t* data, size_t numBlocks) {
    uint32_t w[64];
    for (size_t b = 0; b < numBlocks; ++b) {
        const uint8_t* p = data + b * 64;
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) |
                   (uint32_t(p[i * 4 + 2]) << 8) | uint32_t(p[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = Rotr32(w[i - 15], 7) ^ Rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = Rotr32(w[i - 2], 17) ^ Rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state[0], b0 = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = Rotr32(e, 6) ^ Rotr32(e, 11) ^ Rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
            uint32_t S0 = Rotr32(a, 2) ^ Rotr32(a, 13) ^ Rotr32(a, 22);
            uint32_t maj = (a & b0) ^ (a & c) ^ (b0 & c);
            uint32_t temp2 = S0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b0; b0 = a; a = temp1 + temp2;
        }
        state[0] += a; state[1] += b0; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
static inline void Sha256BlocksArmv8(uint32_t state[8], const uint8_t* data, size_t numBlocks) {
    uint32x4_t s0 = vld1q_u32(state);
    uint32x4_t s1 = vld1q_u32(state + 4);
    for (size_t b = 0; b < numBlocks; ++b) {
        const uint8_t* p = data + b * 64;
        uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p)));
        uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16)));
        uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 32)));
        uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 48)));

        uint32x4_t a0 = s0;
        uint32x4_t a1 = s1;
        uint32x4_t tmp, kv;

#define SVB_SHA256_R4(idx, msg)                                           \
    do {                                                                  \
        kv = vaddq_u32(msg, vld1q_u32(kSha256K + (idx)));                 \
        tmp = a0;                                                         \
        a0 = vsha256hq_u32(a0, a1, kv);                                   \
        a1 = vsha256h2q_u32(a1, tmp, kv);                                 \
    } while (0)

#define SVB_SHA256_SCH(mA, mB, mC, mD)                                    \
    do {                                                                  \
        mA = vsha256su0q_u32(mA, mB);                                     \
        mA = vsha256su1q_u32(mA, mC, mD);                                 \
    } while (0)

        SVB_SHA256_R4(0, m0);  SVB_SHA256_SCH(m0, m1, m2, m3);
        SVB_SHA256_R4(4, m1);  SVB_SHA256_SCH(m1, m2, m3, m0);
        SVB_SHA256_R4(8, m2);  SVB_SHA256_SCH(m2, m3, m0, m1);
        SVB_SHA256_R4(12, m3); SVB_SHA256_SCH(m3, m0, m1, m2);
        SVB_SHA256_R4(16, m0); SVB_SHA256_SCH(m0, m1, m2, m3);
        SVB_SHA256_R4(20, m1); SVB_SHA256_SCH(m1, m2, m3, m0);
        SVB_SHA256_R4(24, m2); SVB_SHA256_SCH(m2, m3, m0, m1);
        SVB_SHA256_R4(28, m3); SVB_SHA256_SCH(m3, m0, m1, m2);
        SVB_SHA256_R4(32, m0); SVB_SHA256_SCH(m0, m1, m2, m3);
        SVB_SHA256_R4(36, m1); SVB_SHA256_SCH(m1, m2, m3, m0);
        SVB_SHA256_R4(40, m2); SVB_SHA256_SCH(m2, m3, m0, m1);
        SVB_SHA256_R4(44, m3); SVB_SHA256_SCH(m3, m0, m1, m2);
        SVB_SHA256_R4(48, m0);
        SVB_SHA256_R4(52, m1);
        SVB_SHA256_R4(56, m2);
        SVB_SHA256_R4(60, m3);

#undef SVB_SHA256_R4
#undef SVB_SHA256_SCH

        s0 = vaddq_u32(s0, a0);
        s1 = vaddq_u32(s1, a1);
    }
    vst1q_u32(state, s0);
    vst1q_u32(state + 4, s1);
}
#endif

static inline void FastCopyBytes(uint8_t* dst, const uint8_t* src, size_t n) {
#if defined(__aarch64__)
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint8x16_t v0 = vld1q_u8(src + i);
        uint8x16_t v1 = vld1q_u8(src + i + 16);
        uint8x16_t v2 = vld1q_u8(src + i + 32);
        uint8x16_t v3 = vld1q_u8(src + i + 48);
        vst1q_u8(dst + i, v0);
        vst1q_u8(dst + i + 16, v1);
        vst1q_u8(dst + i + 32, v2);
        vst1q_u8(dst + i + 48, v3);
    }
    for (; i < n; ++i) dst[i] = src[i];
#else
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
#endif
}

static inline void AppendStr(char* dst, size_t cap, const char* a, const char* b) {
    size_t k = 0;
    while (*a && k + 1 < cap) dst[k++] = *a++;
    while (*b && k + 1 < cap) dst[k++] = *b++;
    dst[k] = '\0';
}

static inline void AppendUint(char* dst, size_t cap, uint32_t v) {
    size_t k = 0;
    while (dst[k] && k + 1 < cap) ++k;
    char rev[16];
    int r = 0;
    if (v == 0) rev[r++] = '0';
    while (v > 0 && r < 15) { rev[r++] = char('0' + (v % 10u)); v /= 10u; }
    while (r > 0 && k + 1 < cap) dst[k++] = rev[--r];
    dst[k] = '\0';
}

static inline BenchResult RunIdenticalSuite(const BenchOps& ops, const char* ioBaseDir, int hwSha2) {
    BenchResult res{};
    res.cpuHwSha2 = hwSha2;

    static constexpr size_t kChunk = 1024 * 1024; // 1 MiB
    static constexpr size_t kMemBlock = 16 * 1024 * 1024; // 16 MiB (exceeds L2/L3 cache -> real DRAM bandwidth)

    uint8_t* buf1M = static_cast<uint8_t*>(ops.allocBuf(kChunk));
    if (buf1M) {
        for (size_t i = 0; i < kChunk; ++i) buf1M[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
    }

    // 0. ~60ms CPU DVFS frequency warmup so Host and Container start at identical boost clocks
    {
        double w0 = ops.nowMs();
        volatile uint32_t warm = 0x9e3779b9u;
        while ((ops.nowMs() - w0) < 60.0) {
            for (uint32_t i = 0; i < 200000u; ++i) {
                warm = (warm * 1664525u + 1013904223u) ^ (i << 3);
            }
        }
        (void)warm;
    }

    // 1. CPU SHA-256: 256 MiB (long enough for stable ~140-200 ms measurement on flagship ARM64)
    {
        uint32_t state[8] = {
            0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
            0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
        };
        double t0 = ops.nowMs();
        if (buf1M) {
            for (int c = 0; c < 256; ++c) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
                if (hwSha2) {
                    Sha256BlocksArmv8(state, buf1M, kChunk / 64);
                } else {
                    Sha256BlocksPortable(state, buf1M, kChunk / 64);
                }
#else
                Sha256BlocksPortable(state, buf1M, kChunk / 64);
#endif
            }
        }
        double ms = ops.nowMs() - t0;
        if (ms < 1.0) ms = 1.0;
        res.cpuShaMs = ms;
        res.cpuShaMbps = (256.0 * 1000.0) / ms;
        res.cpuShaChk = state[0] ^ state[7];
    }

    // 1b. Pure Integer ALU loop (40M iterations)
    {
        double t0 = ops.nowMs();
        uint32_t acc = 0x12345678u;
        for (uint32_t i = 0; i < 40000000u; ++i) {
            acc = (acc * 1664525u + 1013904223u) ^ (i << 3);
        }
        double ms = ops.nowMs() - t0;
        if (ms < 0.1) ms = 0.1;
        res.aluMs = ms;
        res.aluChk = acc;
    }

    // 2. Memory Bandwidth: 2048 MiB NEON streaming copy across 16 MiB src -> 16 MiB dst (real DRAM)
    {
        uint8_t* src = static_cast<uint8_t*>(ops.allocBuf(kMemBlock));
        uint8_t* dst = static_cast<uint8_t*>(ops.allocBuf(kMemBlock));
        if (src && dst) {
            // Pre-fault pages before timing
            for (size_t i = 0; i < kMemBlock; i += 4096) {
                src[i] = static_cast<uint8_t>(i & 0xFFu);
                dst[i] = 0;
            }
            double t0 = ops.nowMs();
            for (int iter = 0; iter < 128; ++iter) { // 128 * 16 MiB = 2048 MiB
                FastCopyBytes(dst, src, kMemBlock);
                src[0] ^= static_cast<uint8_t>(iter);
            }
            double ms = ops.nowMs() - t0;
            if (ms < 1.0) ms = 1.0;
            res.memMs = ms;
            res.memGbps = 2048.0 / ms; // MiB / ms == GB/s (binary-scaled)
        }
        if (src) ops.freeBuf(src, kMemBlock);
        if (dst) ops.freeBuf(dst, kMemBlock);
    }

    // 3. Storage I/O: 64 MiB Seq Write (fsync) + 64 MiB Seq Read + 100 Small Files
    {
        static constexpr int kO_RDONLY = 0;
        static constexpr int kO_WRONLY = 1;
        static constexpr int kO_CREAT  = 0100;
        static constexpr int kO_TRUNC  = 01000;

        char binPath[512];
        char smDir[512];
        AppendStr(binPath, sizeof(binPath), ioBaseDir, "/.svbox_ab_bench.bin");
        AppendStr(smDir, sizeof(smDir), ioBaseDir, "/.svbox_ab_dir");
        ops.unlinkFile(binPath);
        ops.mkdirPath(smDir, 0700);

        double t0 = ops.nowMs();
        int fd = ops.openFile(binPath, kO_WRONLY | kO_CREAT | kO_TRUNC, 0600);
        if (fd >= 0 && buf1M) {
            for (int i = 0; i < 64; ++i) {
                (void)ops.writeFile(fd, buf1M, kChunk);
            }
            ops.fsyncFile(fd);
            ops.closeFile(fd);
        }
        double wrMs = ops.nowMs() - t0;
        if (wrMs < 1.0) wrMs = 1.0;

        double t1 = ops.nowMs();
        fd = ops.openFile(binPath, kO_RDONLY, 0);
        if (fd >= 0 && buf1M) {
            for (int i = 0; i < 64; ++i) {
                if (ops.readFile(fd, buf1M, kChunk) <= 0) break;
            }
            ops.closeFile(fd);
        }
        double rdMs = ops.nowMs() - t1;
        if (rdMs < 1.0) rdMs = 1.0;
        ops.unlinkFile(binPath);

        double t2 = ops.nowMs();
        char fpath[512];
        for (int i = 0; i < 100; ++i) {
            AppendStr(fpath, sizeof(fpath), smDir, "/f_");
            AppendUint(fpath, sizeof(fpath), static_cast<uint32_t>(i));
            int sf = ops.openFile(fpath, kO_WRONLY | kO_CREAT | kO_TRUNC, 0600);
            if (sf >= 0) {
                (void)ops.writeFile(sf, "ok\n", 3);
                ops.closeFile(sf);
            }
        }
        for (int i = 0; i < 100; ++i) {
            AppendStr(fpath, sizeof(fpath), smDir, "/f_");
            AppendUint(fpath, sizeof(fpath), static_cast<uint32_t>(i));
            ops.unlinkFile(fpath);
        }
        ops.rmdirPath(smDir);
        double smMs = ops.nowMs() - t2;
        if (smMs < 1.0) smMs = 1.0;

        res.wrMs = wrMs;
        res.wrMbps = (64.0 * 1000.0) / wrMs;
        res.rdMs = rdMs;
        res.rdMbps = (64.0 * 1000.0) / rdMs;
        res.smMs = smMs;
        res.smOps = (100.0 * 1000.0) / smMs;
    }

    if (buf1M) ops.freeBuf(buf1M, kChunk);
    return res;
}

} // namespace svbox_bench_core
