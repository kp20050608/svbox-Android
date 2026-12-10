/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "bench_kernels.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static double now_ms(void) {
    return (double)now_ns() / 1e6;
}

static inline uint64_t mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

/* Pad .text >= 72 KiB so Android APK .so cleanly crosses 64 KiB FORT Wasm AOT threshold */
__attribute__((used, noinline))
void svbox_bench_text_pad(void) {
#if defined(__aarch64__)
    __asm__ volatile(".rept 17536\n nop\n .endr\n");
#endif
}

/* ============================================================================
 * Group A: Hardware / System Baseline (ARMv8 SHA-256, DRAM BW, Storage I/O)
 * ============================================================================ */

static const uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

__attribute__((noinline))
static void sha256_blocks_portable(uint32_t state[8], const uint8_t* data, size_t blocks) {
    uint32_t w[64];
    for (size_t b = 0; b < blocks; ++b) {
        const uint8_t* p = data + b * 64u;
        for (int i = 0; i < 16; ++i) {
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                   ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state[0], b0 = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b0) ^ (a & c) ^ (b0 & c);
            uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b0; b0 = a; a = t1 + t2;
        }
        state[0] += a; state[1] += b0; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
__attribute__((noinline))
static void sha256_blocks_armv8(uint32_t state[8], const uint8_t* data, size_t blocks) {
    uint32x4_t s0 = vld1q_u32(state);
    uint32x4_t s1 = vld1q_u32(state + 4);
    for (size_t b = 0; b < blocks; ++b) {
        const uint8_t* p = data + b * 64u;
        uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p)));
        uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16)));
        uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 32)));
        uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 48)));
        uint32x4_t a0 = s0, a1 = s1, tmp, kv;
#define R4(idx, msg) do { \
        kv = vaddq_u32(msg, vld1q_u32(kSha256K + (idx))); \
        tmp = a0; a0 = vsha256hq_u32(a0, a1, kv); a1 = vsha256h2q_u32(a1, tmp, kv); \
    } while (0)
#define SCH(mA, mB, mC, mD) do { \
        mA = vsha256su0q_u32(mA, mB); mA = vsha256su1q_u32(mA, mC, mD); \
    } while (0)
        R4(0, m0);  SCH(m0, m1, m2, m3);
        R4(4, m1);  SCH(m1, m2, m3, m0);
        R4(8, m2);  SCH(m2, m3, m0, m1);
        R4(12, m3); SCH(m3, m0, m1, m2);
        R4(16, m0); SCH(m0, m1, m2, m3);
        R4(20, m1); SCH(m1, m2, m3, m0);
        R4(24, m2); SCH(m2, m3, m0, m1);
        R4(28, m3); SCH(m3, m0, m1, m2);
        R4(32, m0); SCH(m0, m1, m2, m3);
        R4(36, m1); SCH(m1, m2, m3, m0);
        R4(40, m2); SCH(m2, m3, m0, m1);
        R4(44, m3); SCH(m3, m0, m1, m2);
        R4(48, m0);
        R4(52, m1);
        R4(56, m2);
        R4(60, m3);
#undef R4
#undef SCH
        s0 = vaddq_u32(s0, a0);
        s1 = vaddq_u32(s1, a1);
    }
    vst1q_u32(state, s0);
    vst1q_u32(state + 4, s1);
}
#endif

static int detect_hw_sha2(void) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
    unsigned long hwcap = getauxval(AT_HWCAP);
    return (hwcap & (1UL << 6)) ? 1 : 0; /* HWCAP_SHA2 */
#else
    return 0;
#endif
}

/* ============================================================================
 * Group B: Unsigned .so Execution Engine Kernels (FORT Wasm AOT / MT-SB / SIMD)
 * ============================================================================ */

/* B1. Pure Integer Compute (4x unrolled ALU + branch -> tests V8 TurboFan & deadNZCV) */
__attribute__((noinline, visibility("default")))
uint64_t bench_so_int_alu(uint32_t iters) {
    uint64_t h = 0x123456789abcdef0ULL;
    uint64_t a = 0x9e3779b97f4a7c15ULL;
    uint64_t b = 0x6a09e667f3bcc908ULL;
    uint64_t c = 0xbb67ae8584caa73bULL;
    uint32_t n = iters >> 2;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t k = i << 2;
#define INT_STEP(OFF) \
        a = (a ^ (h >> 7)) * 0x2545f4914f6cdd1dULL + (k + (OFF)); \
        b = ((b << 13) | (b >> 51)) ^ a; \
        c = (c + b) ^ (a >> 11); \
        h += (a ^ b ^ c) + (b >> 17); \
        if ((h & 0x3ffULL) == 0) { h ^= (a >> 3); }
        INT_STEP(0u);
        INT_STEP(1u);
        INT_STEP(2u);
        INT_STEP(3u);
#undef INT_STEP
    }
    return h ^ c;
}

/* B2. FP32 4x4 Matrix * Vec4 Transform (Unity / 3D Vertex Skinning Math) */
__attribute__((noinline, visibility("default")))
uint64_t bench_so_fp_matrix(const float* mat, const float* in_v, float* out_v, uint32_t count) {
    float m00 = mat[0],  m01 = mat[1],  m02 = mat[2],  m03 = mat[3];
    float m10 = mat[4],  m11 = mat[5],  m12 = mat[6],  m13 = mat[7];
    float m20 = mat[8],  m21 = mat[9],  m22 = mat[10], m23 = mat[11];
    float m30 = mat[12], m31 = mat[13], m32 = mat[14], m33 = mat[15];
    float acc = 0.0f;
    for (uint32_t i = 0; i < count; i += 2u) {
#define MAT_VERT(IDX) do { \
        const float* v = in_v + (((IDX) & 4095u) * 4u); \
        float x = v[0], y = v[1], z = v[2], w = v[3]; \
        float ox = m00 * x + m01 * y + m02 * z + m03 * w; \
        float oy = m10 * x + m11 * y + m12 * z + m13 * w; \
        float oz = m20 * x + m21 * y + m22 * z + m23 * w; \
        float ow = m30 * x + m31 * y + m32 * z + m33 * w; \
        float* o = out_v + (((IDX) & 4095u) * 4u); \
        o[0] = ox; o[1] = oy; o[2] = oz; o[3] = ow; \
        acc += ox + oy - oz + ow * 0.25f; \
    } while (0)
        MAT_VERT(i);
        MAT_VERT(i + 1u);
#undef MAT_VERT
    }
    union { float f; uint32_t u; } u = { acc };
    return (uint64_t)u.u;
}

/* B3. NEON 128-bit FP32 Vector SAXPY / Blending */
__attribute__((noinline, visibility("default")))
uint64_t bench_so_neon_f32(const float* a, const float* b, float* out, uint32_t count, uint32_t rounds) {
#if defined(__aarch64__)
    float32x4_t k0 = vdupq_n_f32(1.015625f);
    float32x4_t k1 = vdupq_n_f32(0.484375f);
    float32x4_t acc0 = vdupq_n_f32(0.0f);
    float32x4_t acc1 = vdupq_n_f32(0.0f);
    for (uint32_t r = 0; r < rounds; ++r) {
        for (uint32_t i = 0; i + 16u <= count; i += 16u) {
#define VEC_F32(OFF, ACC) do { \
            float32x4_t va = vld1q_f32(a + i + (OFF)); \
            float32x4_t vb = vld1q_f32(b + i + (OFF)); \
            float32x4_t s  = vaddq_f32(vmulq_f32(va, k0), vmulq_f32(vb, k1)); \
            vst1q_f32(out + i + (OFF), s); \
            (ACC) = vaddq_f32((ACC), s); \
        } while (0)
            VEC_F32(0, acc0);
            VEC_F32(4, acc1);
            VEC_F32(8, acc0);
            VEC_F32(12, acc1);
#undef VEC_F32
        }
    }
    float32x4_t sum = vaddq_f32(acc0, acc1);
    float total = vgetq_lane_f32(sum, 0) + vgetq_lane_f32(sum, 1) +
                  vgetq_lane_f32(sum, 2) + vgetq_lane_f32(sum, 3);
#else
    float total = 0.0f;
    for (uint32_t r = 0; r < rounds; ++r)
        for (uint32_t i = 0; i < count; ++i) {
            float s = a[i] * 1.015625f + b[i] * 0.484375f;
            out[i] = s;
            total += s;
        }
#endif
    union { float f; uint32_t u; } u = { total };
    return (uint64_t)u.u;
}

/* B4. NEON 128-bit Video/Image Codec Filter + SAD (vabdq/vrhaddq/vpaddlq/vpadalq) */
__attribute__((noinline, visibility("default")))
uint64_t bench_so_neon_codec(const uint8_t* src, const uint8_t* ref, uint8_t* dst,
                             uint32_t bytes, uint32_t rounds) {
    uint64_t total_sad = 0;
#if defined(__aarch64__)
    for (uint32_t r = 0; r < rounds; ++r) {
        uint32x4_t acc0 = vdupq_n_u32(0);
        uint32x4_t acc1 = vdupq_n_u32(0);
        for (uint32_t i = 0; i + 64u <= bytes; i += 64u) {
#define NEON_BLK(OFF, ACC) do { \
            uint8x16_t a = vld1q_u8(src + i + (OFF)); \
            uint8x16_t b = vld1q_u8(ref + i + (OFF)); \
            uint8x16_t diff = vabdq_u8(a, b); \
            uint8x16_t blend = vrhaddq_u8(a, b); \
            vst1q_u8(dst + i + (OFF), blend); \
            uint16x8_t s16 = vpaddlq_u8(diff); \
            (ACC) = vpadalq_u16((ACC), s16); \
        } while (0)
            NEON_BLK(0, acc0);
            NEON_BLK(16, acc1);
            NEON_BLK(32, acc0);
            NEON_BLK(48, acc1);
#undef NEON_BLK
        }
        uint32x4_t acc = vaddq_u32(acc0, acc1);
        total_sad += (uint64_t)vgetq_lane_u32(acc, 0) +
                     (uint64_t)vgetq_lane_u32(acc, 1) +
                     (uint64_t)vgetq_lane_u32(acc, 2) +
                     (uint64_t)vgetq_lane_u32(acc, 3);
    }
#else
    for (uint32_t r = 0; r < rounds; ++r)
        for (uint32_t i = 0; i < bytes; ++i) {
            int d = (int)src[i] - (int)ref[i];
            total_sad += (uint64_t)(d < 0 ? -d : d);
            dst[i] = (uint8_t)(((unsigned)src[i] + (unsigned)ref[i] + 1u) >> 1);
        }
#endif
    return total_sad;
}

/* B5. Multi-threaded 4-Core Parallel Native Compute (tests 4-Worker Isolate memfd sharing!) */
typedef struct MtWorkerArg {
    uint32_t iters;
    uint32_t seed;
    uint64_t result;
} MtWorkerArg;

static void* mt_worker_fn(void* arg) {
    MtWorkerArg* w = (MtWorkerArg*)arg;
    w->result = bench_so_int_alu(w->iters) ^ mix64((uint64_t)w->seed + 0x100u);
    return NULL;
}

/* B6. Indirect BLR / Virtual Method Table Dispatch (simulates Unity libil2cpp C# delegates!) */
typedef uint64_t (*vmethod_t)(uint64_t acc, uint32_t x);

#define DEFINE_VMETHOD(IDX, MUL, ROT) \
__attribute__((noinline)) \
static uint64_t vmethod_##IDX(uint64_t acc, uint32_t x) { \
    uint64_t v = (acc ^ ((uint64_t)x * (MUL))) + 0x9e3779b97f4a7c15ULL; \
    return ((v << (ROT)) | (v >> (64 - (ROT)))) ^ (acc >> 5); \
}

DEFINE_VMETHOD(0, 0x2545f4914f6cdd1dULL, 7)
DEFINE_VMETHOD(1, 0xbf58476d1ce4e5b9ULL, 11)
DEFINE_VMETHOD(2, 0x94d049bb133111ebULL, 13)
DEFINE_VMETHOD(3, 0x6a09e667f3bcc908ULL, 17)
DEFINE_VMETHOD(4, 0xbb67ae8584caa73bULL, 19)
DEFINE_VMETHOD(5, 0x3c6ef372fe94f82bULL, 23)
DEFINE_VMETHOD(6, 0xa54ff53a5f1d36f1ULL, 29)
DEFINE_VMETHOD(7, 0x510e527fade682d1ULL, 31)
#undef DEFINE_VMETHOD

static const vmethod_t kVtable[8] = {
    vmethod_0, vmethod_1, vmethod_2, vmethod_3,
    vmethod_4, vmethod_5, vmethod_6, vmethod_7,
};

__attribute__((noinline, visibility("default")))
uint64_t bench_so_indirect_blr(uint32_t calls) {
    uint64_t acc = 0xdeadbeefcafebabeULL;
    for (uint32_t i = 0; i < calls; i += 4u) {
        acc = kVtable[(acc) & 7u](acc, i);
        acc = kVtable[(acc >> 3) & 7u](acc, i + 1u);
        acc = kVtable[(acc >> 6) & 7u](acc, i + 2u);
        acc = kVtable[(acc >> 9) & 7u](acc, i + 3u);
    }
    return acc;
}

/* ============================================================================
 * Group C: 4 GiB Zero-Copy Arena (Fix #1 mmap(hint) + Fix #2 malloc + inline libc)
 * ============================================================================ */

typedef struct HeapNode {
    struct HeapNode* next;
    uint64_t val;
    uint64_t pad[2];
} HeapNode;

__attribute__((noinline, visibility("default")))
uint64_t bench_arena_malloc_walk(const HeapNode* head, uint32_t hops) {
    const HeapNode* cur = head;
    uint64_t sum = 0;
    uint32_t n = hops >> 3;
    for (uint32_t i = 0; i < n; ++i) {
#define MHOP { uint64_t v = cur->val; sum = (sum + v) ^ (v >> 3) ^ (sum << 1); cur = cur->next; }
        MHOP; MHOP; MHOP; MHOP;
        MHOP; MHOP; MHOP; MHOP;
#undef MHOP
    }
    return sum;
}

__attribute__((noinline, visibility("default")))
uint64_t bench_arena_mmap_walk(const HeapNode* head, uint32_t hops) {
    const HeapNode* cur = head;
    uint64_t sum = 0;
    uint32_t n = hops >> 3;
    for (uint32_t i = 0; i < n; ++i) {
#define MMHOP { uint64_t v = cur->val; sum += v ^ (sum >> 7) ^ (v >> 5); cur = cur->next; }
        MMHOP; MMHOP; MMHOP; MMHOP;
        MMHOP; MMHOP; MMHOP; MMHOP;
#undef MMHOP
    }
    return sum;
}

/* Ensure non-tail direct BL references to every compute kernel for AOT discovery */
__attribute__((used, noinline, visibility("default")))
uint64_t svbox_bench_keep_bl_refs(uint32_t mask, const void* a, const void* b, void* c, uint32_t n) {
    uint64_t r = 0x55aa55aaULL;
    if (mask & 1u)  r ^= bench_so_int_alu(n);
    if (mask & 2u)  r ^= bench_so_fp_matrix((const float*)a, (const float*)b, (float*)c, n);
    if (mask & 4u)  r ^= bench_so_neon_f32((const float*)a, (const float*)b, (float*)c, n, 1u);
    if (mask & 8u)  r ^= bench_so_neon_codec((const uint8_t*)a, (const uint8_t*)b, (uint8_t*)c, n, 1u);
    if (mask & 16u) r ^= bench_so_indirect_blr(n);
    if (mask & 32u) r ^= bench_arena_malloc_walk((const HeapNode*)a, n);
    if (mask & 64u) r ^= bench_arena_mmap_walk((const HeapNode*)a, n);
    return r ^ (uint64_t)mask;
}

uint64_t svbox_bench_jni_ping(uint64_t x) {
    return (x * 1664525ULL + 1013904223ULL) ^ (x >> 13);
}

/* ============================================================================
 * Vulkan Probe (Dynamic dlopen — safe on all Android & HarmonyOS environments)
 * ============================================================================ */

typedef int32_t VkResult;
typedef void* VkInstance;
typedef void* VkPhysicalDevice;

typedef struct VkApplicationInfo {
    uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct VkInstanceCreateInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct VkPhysicalDevicePropertiesPartial {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char     deviceName[256];
    uint8_t  pad[1024];
} VkPhysicalDevicePropertiesPartial;

static void probe_vulkan(SvboxBenchEnvInfo* env) {
    env->vk_supported = 0;
    snprintf(env->vk_device, sizeof(env->vk_device), "none");
    snprintf(env->vk_api_ver, sizeof(env->vk_api_ver), "0.0.0");

    void* lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;

    typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo*, const void*, VkInstance*);
    typedef void (*PFN_vkDestroyInstance)(VkInstance, const void*);
    typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t*, VkPhysicalDevice*);
    typedef void (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDevicePropertiesPartial*);

    PFN_vkCreateInstance pCreate = (PFN_vkCreateInstance)dlsym(lib, "vkCreateInstance");
    PFN_vkDestroyInstance pDestroy = (PFN_vkDestroyInstance)dlsym(lib, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices pEnum = (PFN_vkEnumeratePhysicalDevices)dlsym(lib, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pProps = (PFN_vkGetPhysicalDeviceProperties)dlsym(lib, "vkGetPhysicalDeviceProperties");
    if (!pCreate || !pDestroy || !pEnum || !pProps) {
        dlclose(lib);
        return;
    }

    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = 0; /* VK_STRUCTURE_TYPE_APPLICATION_INFO */
    app.pApplicationName = "SVBoxBench";
    app.apiVersion = (1u << 22) | (1u << 12); /* Vulkan 1.1 */

    VkInstanceCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = 1; /* VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO */
    ci.pApplicationInfo = &app;

    VkInstance inst = NULL;
    if (pCreate(&ci, NULL, &inst) == 0 && inst) {
        uint32_t count = 0;
        if (pEnum(inst, &count, NULL) == 0 && count > 0) {
            VkPhysicalDevice devs[8];
            if (count > 8u) count = 8u;
            if (pEnum(inst, &count, devs) == 0 && count > 0) {
                VkPhysicalDevicePropertiesPartial props;
                memset(&props, 0, sizeof(props));
                pProps(devs[0], &props);
                env->vk_supported = 1;
                snprintf(env->vk_device, sizeof(env->vk_device), "%.120s", props.deviceName);
                snprintf(env->vk_api_ver, sizeof(env->vk_api_ver), "%u.%u.%u",
                         (props.apiVersion >> 22) & 0x7fu,
                         (props.apiVersion >> 12) & 0x3ffu,
                         props.apiVersion & 0xfffu);
            }
        }
        pDestroy(inst, NULL);
    }
    dlclose(lib);
}

static int is_in_4g_arena_addr(uint64_t ptr) {
    /* svbox 4 GiB Arena maps at 0x1_0000_0000 .. 0x1_FFFF_FFFF (or similar aligned 4 GiB slot) */
    uint64_t hi = ptr >> 32;
    return (hi == 1ULL) ? 1 : 0;
}

void svbox_bench_probe_env(SvboxBenchEnvInfo* out) {
    memset(out, 0, sizeof(*out));
    struct utsname un;
    if (uname(&un) == 0) {
        snprintf(out->os_name, sizeof(out->os_name), "%s %s", un.sysname, un.release);
        snprintf(out->arch, sizeof(out->arch), "%s", un.machine);
    } else {
        snprintf(out->os_name, sizeof(out->os_name), "unknown");
        snprintf(out->arch, sizeof(out->arch), "unknown");
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    out->cpu_cores = (ncpu > 0) ? (int)ncpu : 1;
    out->hw_sha2 = detect_hw_sha2();

    /* Read CPU model / hardware from /proc/cpuinfo if available */
    snprintf(out->cpu_model, sizeof(out->cpu_model), "ARM64 (%d cores)", out->cpu_cores);
    FILE* fp = fopen("/proc/cpuinfo", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "Hardware", 8) == 0 || strncmp(line, "model name", 10) == 0) {
                char* colon = strchr(line, ':');
                if (colon) {
                    ++colon;
                    while (*colon == ' ' || *colon == '\t') ++colon;
                    size_t l = strlen(colon);
                    while (l > 0 && (colon[l - 1] == '\n' || colon[l - 1] == '\r')) colon[--l] = 0;
                    if (l > 0) {
                        snprintf(out->cpu_model, sizeof(out->cpu_model), "%.90s", colon);
                        break;
                    }
                }
            }
        }
        fclose(fp);
    }

    int stack_var = 0;
    void* mp = malloc(128);
    void* mm = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    out->code_addr = (uint64_t)(uintptr_t)&bench_so_int_alu;
    out->stack_addr = (uint64_t)(uintptr_t)&stack_var;
    out->malloc_addr = (uint64_t)(uintptr_t)mp;
    out->mmap_addr = (mm != MAP_FAILED) ? (uint64_t)(uintptr_t)mm : 0ULL;
    out->in_4g_arena = (is_in_4g_arena_addr(out->code_addr) || is_in_4g_arena_addr(out->malloc_addr)) ? 1 : 0;
    if (mp) free(mp);
    if (mm != MAP_FAILED) munmap(mm, 65536);

    probe_vulkan(out);
}

/* ============================================================================
 * Master Suite Runner
 * ============================================================================ */

static void notify_progress(SvboxBenchProgressFn cb, void* ud, int step, int total, const char* name) {
    if (cb) cb(step, total, name, ud);
}

void svbox_bench_run_all(const char* io_dir, int warmup_runs,
                         SvboxBenchResults* out,
                         SvboxBenchProgressFn progress_cb, void* user_data) {
    memset(out, 0, sizeof(*out));
    const int kTotalSteps = 12;
    if (warmup_runs < 1) warmup_runs = 1;
    if (!io_dir || !io_dir[0]) io_dir = "/tmp";

    /* Step 1: DVFS Boost Warmup (~60ms) + CPU SHA-256 (128 MiB) */
    notify_progress(progress_cb, user_data, 1, kTotalSteps, "CPU SHA-256 (128 MiB)");
    {
        double w0 = now_ms();
        volatile uint32_t warm = 0x9e3779b9u;
        while ((now_ms() - w0) < 60.0) {
            for (uint32_t i = 0; i < 150000u; ++i) warm = (warm * 1664525u + 1013904223u) ^ (i << 3);
        }
        (void)warm;

        const size_t kChunk = 1024u * 1024u;
        uint8_t* buf = (uint8_t*)malloc(kChunk);
        for (size_t i = 0; i < kChunk; ++i) buf[i] = (uint8_t)((i * 31u + 17u) & 0xffu);
        int hw = detect_hw_sha2();
        out->cpu_hw_sha2 = hw;

        double best_ms = 1e18;
        uint32_t chk = 0;
        for (int r = 0; r < 2; ++r) {
            uint32_t st[8] = {
                0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
            };
            double t0 = now_ms();
            for (int c = 0; c < 128; ++c) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
                if (hw) sha256_blocks_armv8(st, buf, kChunk / 64u);
                else sha256_blocks_portable(st, buf, kChunk / 64u);
#else
                sha256_blocks_portable(st, buf, kChunk / 64u);
#endif
            }
            double dt = now_ms() - t0;
            if (dt < 0.5) dt = 0.5;
            if (dt < best_ms) { best_ms = dt; chk = st[0] ^ st[7]; }
        }
        out->cpu_sha256_ms = best_ms;
        out->cpu_sha256_mbps = (128.0 * 1000.0) / best_ms;
        out->cpu_sha256_chk = chk;
        free(buf);
    }

    /* Step 2: Memory Bandwidth (1024 MiB across 16 MiB real DRAM buffers) */
    notify_progress(progress_cb, user_data, 2, kTotalSteps, "Memory Bandwidth (1024 MiB)");
    {
        const size_t kBlock = 16u * 1024u * 1024u;
        uint8_t* src = (uint8_t*)mmap(NULL, kBlock, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint8_t* dst = (uint8_t*)mmap(NULL, kBlock, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (src != MAP_FAILED && dst != MAP_FAILED) {
            for (size_t i = 0; i < kBlock; i += 4096u) { src[i] = (uint8_t)i; dst[i] = 0; }
            double best_ms = 1e18;
            for (int r = 0; r < 2; ++r) {
                double t0 = now_ms();
                for (int it = 0; it < 64; ++it) {
                    memcpy(dst, src, kBlock);
                    src[0] ^= (uint8_t)it;
                }
                double dt = now_ms() - t0;
                if (dt < 0.5) dt = 0.5;
                if (dt < best_ms) best_ms = dt;
            }
            out->mem_bw_ms = best_ms;
            out->mem_bw_gbps = 1024.0 / best_ms;
        }
        if (src != MAP_FAILED) munmap(src, kBlock);
        if (dst != MAP_FAILED) munmap(dst, kBlock);
    }

    /* Step 3: Storage I/O (32 MiB Seq Write+fsync, 32 MiB Seq Read, 100 Small Files) */
    notify_progress(progress_cb, user_data, 3, kTotalSteps, "Storage I/O & Small Files");
    {
        const size_t kChunk = 1024u * 1024u;
        uint8_t* buf = (uint8_t*)malloc(kChunk);
        for (size_t i = 0; i < kChunk; ++i) buf[i] = (uint8_t)((i * 13u + 5u) & 0xffu);

        char bin_path[512], sm_dir[512], fpath[576];
        snprintf(bin_path, sizeof(bin_path), "%s/.svbox_bench_seq.bin", io_dir);
        snprintf(sm_dir, sizeof(sm_dir), "%s/.svbox_bench_sm", io_dir);
        unlink(bin_path);
        mkdir(sm_dir, 0700);

        double t0 = now_ms();
        int fd = open(bin_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            for (int i = 0; i < 32; ++i) (void)write(fd, buf, kChunk);
            fsync(fd);
            close(fd);
        }
        double wr_ms = now_ms() - t0;
        if (wr_ms < 0.5) wr_ms = 0.5;

        double t1 = now_ms();
        fd = open(bin_path, O_RDONLY);
        if (fd >= 0) {
            for (int i = 0; i < 32; ++i) {
                if (read(fd, buf, kChunk) <= 0) break;
            }
            close(fd);
        }
        double rd_ms = now_ms() - t1;
        if (rd_ms < 0.5) rd_ms = 0.5;
        unlink(bin_path);

        double t2 = now_ms();
        for (int i = 0; i < 100; ++i) {
            snprintf(fpath, sizeof(fpath), "%s/f_%d", sm_dir, i);
            int sf = open(fpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (sf >= 0) {
                (void)write(sf, "ok\n", 3);
                close(sf);
            }
        }
        for (int i = 0; i < 100; ++i) {
            snprintf(fpath, sizeof(fpath), "%s/f_%d", sm_dir, i);
            unlink(fpath);
        }
        rmdir(sm_dir);
        double sm_ms = now_ms() - t2;
        if (sm_ms < 0.5) sm_ms = 0.5;

        out->io_seq_write_ms = wr_ms;
        out->io_seq_write_mbps = (32.0 * 1000.0) / wr_ms;
        out->io_seq_read_ms = rd_ms;
        out->io_seq_read_mbps = (32.0 * 1000.0) / rd_ms;
        out->io_small_files_ms = sm_ms;
        out->io_small_files_ops = (100.0 * 1000.0) / sm_ms;
        free(buf);
    }

    /* Prepare Arena-allocated buffers for Group B & C */
    float* mat = (float*)malloc(16u * sizeof(float));
    const float mat_init[16] = {
        1.01f, 0.02f, -0.03f, 0.5f,
        -0.02f, 0.99f, 0.04f, -0.25f,
        0.03f, -0.04f, 1.02f, 0.125f,
        0.0f,  0.0f,  0.0f,  1.0f
    };
    memcpy(mat, mat_init, sizeof(mat_init));
    float* in_v = (float*)malloc(4096u * 4u * sizeof(float));
    float* out_v = (float*)malloc(4096u * 4u * sizeof(float));
    for (uint32_t i = 0; i < 4096u * 4u; ++i) in_v[i] = (float)(i % 97u) * 0.013f + 0.5f;

    const uint32_t kFrameBytes = 1024u * 1024u;
    uint8_t* csrc = (uint8_t*)malloc(kFrameBytes);
    uint8_t* cref = (uint8_t*)malloc(kFrameBytes);
    uint8_t* cdst = (uint8_t*)malloc(kFrameBytes);
    for (uint32_t i = 0; i < kFrameBytes; ++i) {
        csrc[i] = (uint8_t)((i * 73u + 19u) & 0xffu);
        cref[i] = (uint8_t)((i * 41u + 7u) & 0xffu);
    }

    /* Step 4: Unsigned .so Int ALU (4M ops) */
    notify_progress(progress_cb, user_data, 4, kTotalSteps, "Native .so Int Compute (FORT AOT)");
    {
        volatile uint32_t v_warm = 400000u;
        volatile uint32_t v_iters = 4000000u;
        volatile uint64_t sink = 0;
        for (int w = 0; w < warmup_runs; ++w) sink ^= bench_so_int_alu(v_warm);
        double best = 1e18;
        uint64_t chk = 0;
        for (int r = 0; r < 3; ++r) {
            uint32_t it = v_iters;
            double t0 = now_ms();
            chk = bench_so_int_alu(it);
            double dt = now_ms() - t0;
            sink ^= chk;
            if (dt < best) best = dt;
        }
        (void)sink;
        out->so_int_alu_ms = best;
        out->so_int_alu_chk = chk;
    }

    /* Step 5: Unsigned .so FP32 4x4 Matrix (2M verts) */
    notify_progress(progress_cb, user_data, 5, kTotalSteps, "Native .so FP32 Matrix (Unity Math)");
    {
        for (int w = 0; w < warmup_runs; ++w) (void)bench_so_fp_matrix(mat, in_v, out_v, 200000u);
        double best = 1e18;
        uint64_t chk = 0;
        for (int r = 0; r < 3; ++r) {
            double t0 = now_ms();
            chk = bench_so_fp_matrix(mat, in_v, out_v, 2000000u);
            double dt = now_ms() - t0;
            if (dt < best) best = dt;
        }
        out->so_fp_matrix_ms = best;
        out->so_fp_matrix_chk = chk;
    }

    /* Step 6: Unsigned .so NEON 128-bit FP32 Vector SAXPY */
    notify_progress(progress_cb, user_data, 6, kTotalSteps, "Native .so NEON FP32 Vector");
    {
        for (int w = 0; w < warmup_runs; ++w) (void)bench_so_neon_f32(in_v, in_v, out_v, 16384u, 32u);
        double best = 1e18;
        uint64_t chk = 0;
        for (int r = 0; r < 3; ++r) {
            double t0 = now_ms();
            chk = bench_so_neon_f32(in_v, in_v, out_v, 16384u, 512u);
            double dt = now_ms() - t0;
            if (dt < best) best = dt;
        }
        out->so_neon_f32_ms = best;
        out->so_neon_f32_chk = chk;
    }

    /* Step 7: Unsigned .so NEON Codec SAD + RHADD */
    notify_progress(progress_cb, user_data, 7, kTotalSteps, "Native .so NEON Codec Filter");
    {
        (void)bench_so_neon_codec(csrc, cref, cdst, 65536u, 2u);
        double best = 1e18;
        uint64_t chk = 0;
        for (int r = 0; r < 2; ++r) {
            double t0 = now_ms();
            chk = bench_so_neon_codec(csrc, cref, cdst, kFrameBytes, 8u);
            double dt = now_ms() - t0;
            if (dt < best) best = dt;
        }
        out->so_neon_codec_ms = best;
        out->so_neon_codec_chk = chk;
    }

    /* Step 8: 4-Thread Parallel Native Compute (tests 4-Worker Isolate memfd sharing!) */
    notify_progress(progress_cb, user_data, 8, kTotalSteps, "4-Core Parallel Native Scaling");
    {
        volatile uint32_t v_per = 4000000u;
        volatile uint64_t s1_sink = 0;
        double t1_start = now_ms();
        uint64_t s1 = 0;
        for (uint32_t k = 0; k < 4u; ++k) {
            uint32_t it = v_per;
            s1 ^= bench_so_int_alu(it) ^ mix64((uint64_t)k + 0x100u);
            s1_sink ^= s1;
        }
        double ms_1t = now_ms() - t1_start;

        pthread_t th[4];
        MtWorkerArg wa[4];
        double best_4t = 1e18;
        uint64_t chk_4t = 0;
        for (int r = 0; r < 2; ++r) {
            double t4_start = now_ms();
            for (int k = 0; k < 4; ++k) {
                wa[k].iters = v_per;
                wa[k].seed = (uint32_t)k;
                wa[k].result = 0;
                pthread_create(&th[k], NULL, mt_worker_fn, &wa[k]);
            }
            uint64_t s4 = 0;
            for (int k = 0; k < 4; ++k) {
                pthread_join(th[k], NULL);
                s4 ^= wa[k].result;
            }
            double dt = now_ms() - t4_start;
            if (dt < best_4t) { best_4t = dt; chk_4t = s4; }
        }
        (void)s1_sink;
        out->so_mt_1t_ms = ms_1t;
        out->so_mt_4t_ms = best_4t;
        out->so_mt_scaling = (best_4t > 0.01) ? (ms_1t / best_4t) : 0.0;
        out->so_mt_4t_chk = chk_4t;
    }

    /* Step 9: Indirect BLR / Virtual Method Dispatch (tests .eh_frame & Hot-Chunk 0!) */
    notify_progress(progress_cb, user_data, 9, kTotalSteps, "Indirect BLR Virtual Dispatch");
    {
        volatile uint32_t v_warm = 100000u;
        volatile uint32_t v_calls = 1000000u;
        volatile uint64_t sink = 0;
        for (int w = 0; w < warmup_runs; ++w) sink ^= bench_so_indirect_blr(v_warm);
        double best = 1e18;
        uint64_t chk = 0;
        for (int r = 0; r < 3; ++r) {
            uint32_t c = v_calls;
            double t0 = now_ms();
            chk = bench_so_indirect_blr(c);
            double dt = now_ms() - t0;
            sink ^= chk;
            if (dt < best) best = dt;
        }
        (void)sink;
        out->so_indirect_blr_ms = best;
        out->so_indirect_blr_chk = chk;
    }

    /* Step 10: Fix #2 Arena malloc/free Slab + 2M Pointer-Chasing Hops */
    notify_progress(progress_cb, user_data, 10, kTotalSteps, "4GiB Arena malloc & Pointer Chase");
    {
        const uint32_t kNodes = 65536u;
        double t_alloc0 = now_ms();
        HeapNode** arr = (HeapNode**)malloc((size_t)kNodes * sizeof(HeapNode*));
        for (uint32_t i = 0; i < kNodes; ++i) {
            arr[i] = (HeapNode*)malloc(sizeof(HeapNode));
            arr[i]->val = mix64((uint64_t)i + 1u);
        }
        double alloc_ms = now_ms() - t_alloc0;

        uint32_t mask = kNodes - 1u, cur = 0;
        for (uint32_t i = 0; i < kNodes; ++i) {
            uint32_t nxt = (cur * 1664525u + 1013904223u) & mask;
            arr[cur]->next = arr[nxt];
            cur = nxt;
        }
        out->arena_malloc_first_ptr = (uint64_t)(uintptr_t)arr[0];
        out->arena_malloc_in_4g = is_in_4g_arena_addr(out->arena_malloc_first_ptr);

        (void)bench_arena_malloc_walk(arr[0], 200000u);
        double best = 1e18;
        uint64_t chk = 0;
        for (int r = 0; r < 3; ++r) {
            double t0 = now_ms();
            chk = bench_arena_malloc_walk(arr[0], 2000000u);
            double dt = now_ms() - t0;
            if (dt < best) best = dt;
        }
        double t_free0 = now_ms();
        for (uint32_t i = 0; i < kNodes; ++i) free(arr[i]);
        free(arr);
        alloc_ms += (now_ms() - t_free0);

        out->arena_malloc_ops_ms = alloc_ms;
        out->arena_malloc_walk_ms = best;
        out->arena_malloc_chk = chk;
    }

    /* Step 11: Fix #1 Boehm-GC mmap(hint = prev_end) Contiguous Multi-Chunk Scan */
    notify_progress(progress_cb, user_data, 11, kTotalSteps, "4GiB Arena mmap(hint) GC Scan");
    {
        const uint32_t kChunks = 8u;
        const size_t kChunkBytes = 1024u * 1024u;
        void* bases[8] = {0};
        void* hint = NULL;
        uint32_t contig = 0;
        int ok_chunks = 0;
        for (uint32_t c = 0; c < kChunks; ++c) {
            void* p = mmap(hint, kChunkBytes, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) break;
            if (c > 0 && p == hint) contig++;
            bases[c] = p;
            hint = (uint8_t*)p + kChunkBytes;
            ok_chunks++;
        }
        if (ok_chunks == (int)kChunks) {
            out->arena_mmap_first_ptr = (uint64_t)(uintptr_t)bases[0];
            out->arena_mmap_last_ptr = (uint64_t)(uintptr_t)bases[kChunks - 1u];
            out->arena_mmap_contig = contig;
            out->arena_mmap_chunks = kChunks;
            out->arena_mmap_in_4g = (is_in_4g_arena_addr(out->arena_mmap_first_ptr) &&
                                     is_in_4g_arena_addr(out->arena_mmap_last_ptr)) ? 1 : 0;

            const uint32_t per = 4096u;
            for (uint32_t c = 0; c < kChunks; ++c) {
                HeapNode* nodes = (HeapNode*)bases[c];
                for (uint32_t i = 0; i < per; ++i) {
                    uint32_t idx = c * per + i;
                    uint32_t next_c = (c + 1u) % kChunks;
                    uint32_t next_i = (i + (c == kChunks - 1u ? 17u : 0u)) & (per - 1u);
                    HeapNode* next_arr = (HeapNode*)bases[next_c];
                    nodes[i].val = mix64((uint64_t)idx + 12345u);
                    nodes[i].next = &next_arr[next_i];
                }
            }
            (void)bench_arena_mmap_walk((const HeapNode*)bases[0], 200000u);
            double best = 1e18;
            uint64_t chk = 0;
            for (int r = 0; r < 3; ++r) {
                double t0 = now_ms();
                chk = bench_arena_mmap_walk((const HeapNode*)bases[0], 2000000u);
                double dt = now_ms() - t0;
                if (dt < best) best = dt;
            }
            out->arena_mmap_walk_ms = best;
            out->arena_mmap_chk = chk;
        }
        for (int c = 0; c < ok_chunks; ++c) munmap(bases[c], kChunkBytes);
    }

    /* Step 12: Inline Libc memcpy/memset inside Arena (512 MiB) */
    notify_progress(progress_cb, user_data, 12, kTotalSteps, "Arena Inline memcpy (512 MiB)");
    {
        double best = 1e18;
        for (int r = 0; r < 2; ++r) {
            double t0 = now_ms();
            for (int it = 0; it < 512; ++it) {
                memcpy(cdst, csrc, kFrameBytes);
                csrc[0] ^= (uint8_t)it;
            }
            double dt = now_ms() - t0;
            if (dt < 0.5) dt = 0.5;
            if (dt < best) best = dt;
        }
        out->arena_memcpy_ms = best;
        out->arena_memcpy_gbps = 512.0 / best;
    }

    free(mat); free(in_v); free(out_v);
    free(csrc); free(cref); free(cdst);
}

/* Safe JSON string escaper */
static void json_escape(const char* src, char* dst, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 2 < cap; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 3 >= cap) break;
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20 && c < 0x7f) {
            dst[j++] = (char)c;
        } else {
            dst[j++] = ' ';
        }
    }
    dst[j] = '\0';
}

int svbox_bench_format_json(char* buf, size_t cap,
                            const char* env_label,
                            int round_idx,
                            const SvboxBenchEnvInfo* env,
                            const SvboxBenchResults* r,
                            const char* extra_json_fields) {
    char esc_label[128], esc_os[128], esc_arch[64], esc_cpu[160], esc_vk[200];
    json_escape(env_label ? env_label : "unknown", esc_label, sizeof(esc_label));
    json_escape(env->os_name, esc_os, sizeof(esc_os));
    json_escape(env->arch, esc_arch, sizeof(esc_arch));
    json_escape(env->cpu_model, esc_cpu, sizeof(esc_cpu));
    json_escape(env->vk_device, esc_vk, sizeof(esc_vk));

    int n = snprintf(
        buf, cap,
        "{"
        "\"schema\":\"svbox-bench-v1\","
        "\"label\":\"%s\","
        "\"round\":%d,"
        "\"env\":{"
          "\"os\":\"%s\","
          "\"arch\":\"%s\","
          "\"cpu\":\"%s\","
          "\"cores\":%d,"
          "\"hw_sha2\":%d,"
          "\"vk_supported\":%d,"
          "\"vk_device\":\"%s\","
          "\"vk_api\":\"%s\","
          "\"code_addr\":\"0x%llx\","
          "\"malloc_addr\":\"0x%llx\","
          "\"mmap_addr\":\"0x%llx\","
          "\"in_4g_arena\":%d"
        "},"
        "\"metrics\":{"
          "\"cpu_sha256_mbps\":%.2f,"
          "\"cpu_sha256_ms\":%.2f,"
          "\"mem_bw_gbps\":%.2f,"
          "\"mem_bw_ms\":%.2f,"
          "\"io_seq_write_mbps\":%.2f,"
          "\"io_seq_read_mbps\":%.2f,"
          "\"io_small_files_ops\":%.1f,"
          "\"io_small_files_ms\":%.2f,"
          "\"so_int_alu_ms\":%.3f,"
          "\"so_fp_matrix_ms\":%.3f,"
          "\"so_neon_f32_ms\":%.3f,"
          "\"so_neon_codec_ms\":%.3f,"
          "\"so_mt_1t_ms\":%.3f,"
          "\"so_mt_4t_ms\":%.3f,"
          "\"so_mt_scaling\":%.2f,"
          "\"so_indirect_blr_ms\":%.3f,"
          "\"arena_malloc_ops_ms\":%.3f,"
          "\"arena_malloc_walk_ms\":%.3f,"
          "\"arena_malloc_in_4g\":%d,"
          "\"arena_mmap_walk_ms\":%.3f,"
          "\"arena_mmap_contig\":%u,"
          "\"arena_mmap_chunks\":%u,"
          "\"arena_mmap_in_4g\":%d,"
          "\"arena_memcpy_gbps\":%.2f"
        "},"
        "\"checksums\":{"
          "\"sha256\":\"0x%x\","
          "\"int_alu\":\"0x%llx\","
          "\"fp_matrix\":\"0x%llx\","
          "\"neon_f32\":\"0x%llx\","
          "\"neon_codec\":\"0x%llx\","
          "\"mt_4t\":\"0x%llx\","
          "\"indirect_blr\":\"0x%llx\","
          "\"arena_malloc\":\"0x%llx\","
          "\"arena_mmap\":\"0x%llx\""
        "},"
        "\"ptrs\":{"
          "\"malloc_first\":\"0x%llx\","
          "\"mmap_first\":\"0x%llx\","
          "\"mmap_last\":\"0x%llx\""
        "}"
        "%s%s"
        "}",
        esc_label, round_idx,
        esc_os, esc_arch, esc_cpu, env->cpu_cores, env->hw_sha2,
        env->vk_supported, esc_vk, env->vk_api_ver,
        (unsigned long long)env->code_addr,
        (unsigned long long)env->malloc_addr,
        (unsigned long long)env->mmap_addr,
        env->in_4g_arena,
        r->cpu_sha256_mbps, r->cpu_sha256_ms,
        r->mem_bw_gbps, r->mem_bw_ms,
        r->io_seq_write_mbps, r->io_seq_read_mbps,
        r->io_small_files_ops, r->io_small_files_ms,
        r->so_int_alu_ms, r->so_fp_matrix_ms,
        r->so_neon_f32_ms, r->so_neon_codec_ms,
        r->so_mt_1t_ms, r->so_mt_4t_ms, r->so_mt_scaling,
        r->so_indirect_blr_ms,
        r->arena_malloc_ops_ms, r->arena_malloc_walk_ms, r->arena_malloc_in_4g,
        r->arena_mmap_walk_ms, r->arena_mmap_contig, r->arena_mmap_chunks, r->arena_mmap_in_4g,
        r->arena_memcpy_gbps,
        r->cpu_sha256_chk,
        (unsigned long long)r->so_int_alu_chk,
        (unsigned long long)r->so_fp_matrix_chk,
        (unsigned long long)r->so_neon_f32_chk,
        (unsigned long long)r->so_neon_codec_chk,
        (unsigned long long)r->so_mt_4t_chk,
        (unsigned long long)r->so_indirect_blr_chk,
        (unsigned long long)r->arena_malloc_chk,
        (unsigned long long)r->arena_mmap_chk,
        (unsigned long long)r->arena_malloc_first_ptr,
        (unsigned long long)r->arena_mmap_first_ptr,
        (unsigned long long)r->arena_mmap_last_ptr,
        (extra_json_fields && extra_json_fields[0]) ? "," : "",
        (extra_json_fields && extra_json_fields[0]) ? extra_json_fields : ""
    );
    return (n < 0 || (size_t)n >= cap) ? -1 : n;
}
