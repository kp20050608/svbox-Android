#pragma once
// Freestanding zero-libc/zero-libm math & memory shims for compiling
// phone-vm/src/arm64_fp_simd.cpp directly inside libsvbox_hybrid_bridge.so.

#include <stddef.h>
#include <stdint.h>

extern "C" {
void* memcpy(void* dst, const void* src, size_t n);
void* memset(void* dst, int v, size_t n);
}

namespace std {

using ::memcpy;
using ::memset;

template <typename T>
inline const T& min(const T& a, const T& b) { return (b < a) ? b : a; }

template <typename T>
inline const T& max(const T& a, const T& b) { return (a < b) ? b : a; }

template <typename T>
struct numeric_limits;

template <>
struct numeric_limits<float> {
    static inline float quiet_NaN() {
        uint32_t u = 0x7FC00000u;
        float f = 0.0f;
        ::memcpy(&f, &u, 4);
        return f;
    }
    static inline float infinity() {
        uint32_t u = 0x7F800000u;
        float f = 0.0f;
        ::memcpy(&f, &u, 4);
        return f;
    }
};

template <>
struct numeric_limits<double> {
    static inline double quiet_NaN() {
        uint64_t u = 0x7FF8000000000000ULL;
        double d = 0.0;
        ::memcpy(&d, &u, 8);
        return d;
    }
    static inline double infinity() {
        uint64_t u = 0x7FF0000000000000ULL;
        double d = 0.0;
        ::memcpy(&d, &u, 8);
        return d;
    }
};

inline bool isnan(float x) { return x != x; }
inline bool isnan(double x) { return x != x; }

inline bool isinf(float x) {
    uint32_t u = 0;
    ::memcpy(&u, &x, 4);
    return (u & 0x7FFFFFFFu) == 0x7F800000u;
}
inline bool isinf(double x) {
    uint64_t u = 0;
    ::memcpy(&u, &x, 8);
    return (u & 0x7FFFFFFFFFFFFFFFULL) == 0x7FF0000000000000ULL;
}

inline bool signbit(float x) {
    uint32_t u = 0;
    ::memcpy(&u, &x, 4);
    return (u >> 31) != 0;
}
inline bool signbit(double x) {
    uint64_t u = 0;
    ::memcpy(&u, &x, 8);
    return (u >> 63) != 0;
}

inline float fabs(float x) {
    float r;
    __asm__("fabs %s0, %s1" : "=w"(r) : "w"(x));
    return r;
}
inline double fabs(double x) {
    double r;
    __asm__("fabs %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

inline float sqrt(float x) {
    float r;
    __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
    return r;
}
inline double sqrt(double x) {
    double r;
    __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

inline float floor(float x) {
    float r;
    __asm__("frintm %s0, %s1" : "=w"(r) : "w"(x));
    return r;
}
inline double floor(double x) {
    double r;
    __asm__("frintm %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

inline float ceil(float x) {
    float r;
    __asm__("frintp %s0, %s1" : "=w"(r) : "w"(x));
    return r;
}
inline double ceil(double x) {
    double r;
    __asm__("frintp %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

inline float trunc(float x) {
    float r;
    __asm__("frintz %s0, %s1" : "=w"(r) : "w"(x));
    return r;
}
inline double trunc(double x) {
    double r;
    __asm__("frintz %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

inline float round(float x) {
    float r;
    __asm__("frinta %s0, %s1" : "=w"(r) : "w"(x));
    return r;
}
inline double round(double x) {
    double r;
    __asm__("frinta %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

inline float nearbyint(float x) {
    float r;
    __asm__("frintn %s0, %s1" : "=w"(r) : "w"(x));
    return r;
}
inline double nearbyint(double x) {
    double r;
    __asm__("frintn %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

inline float fmin(float a, float b) {
    float r;
    __asm__("fminnm %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
    return r;
}
inline double fmin(double a, double b) {
    double r;
    __asm__("fminnm %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
    return r;
}

inline float fmax(float a, float b) {
    float r;
    __asm__("fmaxnm %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
    return r;
}
inline double fmax(double a, double b) {
    double r;
    __asm__("fmaxnm %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
    return r;
}

inline double ldexp(double x, int exp) {
    if (x == 0.0 || isnan(x) || isinf(x) || exp == 0) return x;
    while (exp > 1023) {
        double p = 0.0;
        uint64_t u = (2046ULL << 52);
        ::memcpy(&p, &u, 8);
        x *= p;
        exp -= 1023;
    }
    while (exp < -1022) {
        double p = 0.0;
        uint64_t u = (1ULL << 52);
        ::memcpy(&p, &u, 8);
        x *= p;
        exp += 1022;
    }
    uint64_t u = static_cast<uint64_t>(exp + 1023) << 52;
    double scale = 0.0;
    ::memcpy(&scale, &u, 8);
    return x * scale;
}

} // namespace std
