/* SPDX-License-Identifier: MIT */
/* svbox-codec2-service: Pre-signed Android 14 Vendor Codec2 HIDL Service
 * (android.hardware.media.c2@1.2::IComponentStore/default) bridging
 * c2.svbox.avc.decoder (H.264) and c2.svbox.hevc.decoder (H.265) to
 * HarmonyOS AVCodec Kit hardware VPU (OH_VideoDecoder) over /ipc/avcodec.sock.
 *
 * Built freestanding (-nostdlib, zero STL header ABI mismatch) against Android 14
 * Bionic libc.so + libdl.so; all Android 14 C++ Codec2/HIDL symbols are resolved
 * dynamically via dlsym() with binary-verified struct/vtable layouts. */

#include <stddef.h>
#include <stdint.h>
#include <arm_neon.h>

#include "../ohos_bridge/include/ohos_bridge/avcodec_proto.h"

extern "C" {
void* dlopen(const char* filename, int flags);
void* dlsym(void* handle, const char* symbol);
const char* dlerror(void);
}

#define RTLD_NOW    0x0002
#define RTLD_GLOBAL 0x0100

/* Raw AArch64 Linux syscalls (intercepted cleanly by svbox) */
#define NR_close       57
#define NR_write       64
#define NR_exit_group  94
#define NR_socket      198
#define NR_connect     203
#define NR_sendto      206
#define NR_recvfrom    207
#define NR_recvmsg     212
#define NR_munmap      215
#define NR_mmap        222

#define AF_UNIX_       1
#define SOCK_STREAM_   1
#define SOCK_CLOEXEC_  02000000
#define MSG_NOSIGNAL_  0x4000
#define SOL_SOCKET_    1
#define SCM_RIGHTS_    1
#define PROT_READ_     1
#define MAP_SHARED_    1
#define EINTR_         4

static inline long sys6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}

static size_t cstrlen(const char* s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

static void mem_zero(void* dst, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < n; ++i) p[i] = 0;
}

static void mem_copy(void* dst, const void* src, size_t n) {
    uint8_t* d = static_cast<uint8_t*>(dst);
    const uint8_t* s = static_cast<const uint8_t*>(src);
    while (n >= 64) {
        uint8x16_t v0 = vld1q_u8(s);
        uint8x16_t v1 = vld1q_u8(s + 16);
        uint8x16_t v2 = vld1q_u8(s + 32);
        uint8x16_t v3 = vld1q_u8(s + 48);
        vst1q_u8(d, v0);
        vst1q_u8(d + 16, v1);
        vst1q_u8(d + 32, v2);
        vst1q_u8(d + 48, v3);
        s += 64; d += 64; n -= 64;
    }
    while (n >= 16) {
        vst1q_u8(d, vld1q_u8(s));
        s += 16; d += 16; n -= 16;
    }
    while (n--) *d++ = *s++;
}

static void log_str(const char* s) {
    if (!s) return;
    sys6(NR_write, 2, reinterpret_cast<long>(s), static_cast<long>(cstrlen(s)), 0, 0, 0);
}

static void log_i64(int64_t v) {
    char buf[32];
    int pos = 0;
    if (v < 0) {
        buf[pos++] = '-';
        v = -v;
    }
    char rev[32];
    int r = 0;
    do { rev[r++] = static_cast<char>('0' + (v % 10)); v /= 10; } while (v);
    while (r > 0) buf[pos++] = rev[--r];
    sys6(NR_write, 2, reinterpret_cast<long>(buf), pos, 0, 0, 0);
}

/* ============================================================================
 * Android 14 LLVM libc++ (std::__1) ABI primitives (64-bit LE)
 * ============================================================================ */

using OpNewFn = void* (*)(size_t);
using OpDelFn = void (*)(void*);
using ReleaseWeakFn = void (*)(void*);

static OpNewFn       g_op_new = nullptr;
static OpDelFn       g_op_del = nullptr;
static ReleaseWeakFn g_release_weak = nullptr;

// std::__1::basic_string<char> (24 bytes, ABI v1 LE)
struct LibcxxString {
    uint64_t w0;
    uint64_t w1;
    uint64_t w2;
};
static_assert(sizeof(LibcxxString) == 24, "LibcxxString size");

static LibcxxString make_android_string(const char* s) {
    size_t len = cstrlen(s);
    LibcxxString out{};
    if (len < 23) {
        // Short string: byte 0 = (len << 1), bytes 1..len = chars, byte len+1 = 0
        uint8_t* b = reinterpret_cast<uint8_t*>(&out);
        b[0] = static_cast<uint8_t>(len << 1);
        for (size_t i = 0; i < len; ++i) b[1 + i] = static_cast<uint8_t>(s[i]);
        b[1 + len] = 0;
    } else {
        size_t cap = (len + 16) & ~15ULL;
        char* buf = static_cast<char*>(g_op_new(cap));
        mem_copy(buf, s, len);
        buf[len] = '\0';
        out.w0 = cap | 1ULL;
        out.w1 = len;
        out.w2 = reinterpret_cast<uint64_t>(buf);
    }
    return out;
}

template <typename T>
struct LibcxxVector {
    T* beg;
    T* end;
    T* cap;
};

template <typename T>
struct LibcxxSharedPtr {
    T*    ptr;
    void* cntrl; // std::__1::__shared_weak_count*
};

// Non-trivial 16-byte return wrapper: forces AArch64 Itanium C++ ABI indirect `x8` (sret)
// matching Android 14's std::__1::shared_ptr<T> and C2BufferData return convention!
template <typename T>
struct SretSharedPtr {
    T*    ptr;
    void* cntrl;
    SretSharedPtr() : ptr(nullptr), cntrl(nullptr) {}
    SretSharedPtr(T* p, void* c) : ptr(p), cntrl(c) {}
    SretSharedPtr(const SretSharedPtr& o) : ptr(o.ptr), cntrl(o.cntrl) {}
    ~SretSharedPtr() {}
    LibcxxSharedPtr<T> raw() const { return LibcxxSharedPtr<T>{ptr, cntrl}; }
};
static_assert(sizeof(SretSharedPtr<void>) == 16, "SretSharedPtr size");

static inline void sp_inc_shared(void* cntrl) {
    if (!cntrl) return;
    int64_t* owners = reinterpret_cast<int64_t*>(static_cast<uint8_t*>(cntrl) + 8);
    __atomic_fetch_add(owners, 1LL, __ATOMIC_RELAXED);
}

static inline void sp_dec_shared(void* cntrl) {
    if (!cntrl) return;
    int64_t* owners = reinterpret_cast<int64_t*>(static_cast<uint8_t*>(cntrl) + 8);
    if (__atomic_fetch_sub(owners, 1LL, __ATOMIC_ACQ_REL) == 0LL) {
        void** vt = *reinterpret_cast<void***>(cntrl);
        using ZeroFn = void (*)(void*);
        reinterpret_cast<ZeroFn>(vt[2])(cntrl); // __on_zero_shared()
        g_release_weak(cntrl);
    }
}

// Custom std::__1::__shared_weak_count compatible control block
struct SvSharedCtrl {
    void**  vptr;
    int64_t shared_owners;
    int64_t weak_owners;
    void*   managed;
    void  (*deleter)(void*);
};

static void ctrl_dtor_noop(void*) {}
static void ctrl_dtor_del(void* p) { g_op_del(p); }
static void ctrl_on_zero_shared(void* p) {
    auto* c = static_cast<SvSharedCtrl*>(p);
    if (c->managed && c->deleter) {
        void* m = c->managed;
        c->managed = nullptr;
        c->deleter(m);
    }
}
static void* ctrl_get_deleter(void*, const void*) { return nullptr; }
static void ctrl_on_zero_weak(void* p) { g_op_del(p); }

static void* g_ctrl_vtable[5] = {
    reinterpret_cast<void*>(&ctrl_dtor_noop),
    reinterpret_cast<void*>(&ctrl_dtor_del),
    reinterpret_cast<void*>(&ctrl_on_zero_shared),
    reinterpret_cast<void*>(&ctrl_get_deleter),
    reinterpret_cast<void*>(&ctrl_on_zero_weak),
};

template <typename T>
static LibcxxSharedPtr<T> make_android_shared(T* obj, void (*deleter)(void*)) {
    auto* c = static_cast<SvSharedCtrl*>(g_op_new(sizeof(SvSharedCtrl)));
    c->vptr = g_ctrl_vtable;
    c->shared_owners = 0; // 0 == 1 strong owner in libc++!
    c->weak_owners = 0;   // 0 == 1 weak ref held by strong owners
    c->managed = obj;
    c->deleter = deleter;
    return LibcxxSharedPtr<T>{obj, c};
}

// std::__1::function<void(const unique_ptr<C2Work>&)> (48 bytes on AArch64 libc++)
struct LibcxxFuncBase {
    void** vptr;
};
struct LibcxxFunction48 {
    alignas(16) uint8_t storage[32];
    void* f_ptr; // points into storage for small functors, or nullptr if empty
    uint64_t _pad;
};
static_assert(sizeof(LibcxxFunction48) == 48, "LibcxxFunction48 size");

/* ============================================================================
 * Android 14 Codec2 ABI structs (binary-verified from libcodec2_*.so)
 * ============================================================================ */

using c2_status_t = int32_t;
constexpr c2_status_t C2_OK        = 0;
constexpr c2_status_t C2_BAD_VALUE = 22;
constexpr c2_status_t C2_NO_MEMORY = 12;
constexpr c2_status_t C2_CORRUPTED = 129;

constexpr uint32_t C2_FLAG_END_OF_STREAM = (1u << 1);
constexpr uint32_t C2_FLAG_CODEC_CONFIG  = (1u << 4);

constexpr uint32_t HAL_PIXEL_FORMAT_YCBCR_420_888 = 0x23u;
constexpr uint32_t HAL_PIXEL_FORMAT_YV12          = 0x32315659u;

struct C2Rect {
    uint32_t width;
    uint32_t height;
    int32_t  left;
    int32_t  top;
};

struct C2PlaneInfo {
    uint32_t channel;
    int32_t  colInc;
    int32_t  rowInc;
    uint32_t colSampling;
    uint32_t rowSampling;
    uint32_t allocatedDepth;
    uint32_t bitDepth;
    uint32_t rightShift;
    uint32_t endianness;
    uint32_t rootIx;
    uint32_t offset;
};
static_assert(sizeof(C2PlaneInfo) == 44, "C2PlaneInfo size");

struct C2PlanarLayout {
    uint32_t    type;
    uint32_t    numPlanes;
    uint32_t    rootPlanes;
    C2PlaneInfo planes[4];
};
static_assert(sizeof(C2PlanarLayout) == 188, "C2PlanarLayout size");

struct C2ReadView {
    uint32_t capacity;
    uint32_t _pad0;
    LibcxxSharedPtr<void> impl;
    uint32_t offset;
    uint32_t _pad1;
};
static_assert(sizeof(C2ReadView) == 32, "C2ReadView size");

struct C2AcquirableReadView {
    uint8_t    prefix[24]; // +0..7 C2Fence ptr, +8..15 C2Fence cntrl, +16..23 status/pad
    C2ReadView view;       // +24..55 (capacity@24, impl.ptr@32, impl.cntrl@40, offset@48)
    ~C2AcquirableReadView() {}
};
static_assert(sizeof(C2AcquirableReadView) == 56, "C2AcquirableReadView size");

struct C2GraphicView {
    uint32_t width;
    uint32_t height;
    int32_t  left;
    int32_t  top;
    uint32_t _pad0;
    uint32_t _pad1;
    LibcxxSharedPtr<void> impl; // +24 ptr, +32 cntrl
};
static_assert(sizeof(C2GraphicView) == 40, "C2GraphicView size");

struct C2AcquirableGraphicView {
    uint8_t       prefix[24]; // +0..7 C2Fence ptr, +8..15 C2Fence cntrl
    C2GraphicView view;       // +24..63 (impl.ptr@48, impl.cntrl@56)
    ~C2AcquirableGraphicView() {}
};
static_assert(sizeof(C2AcquirableGraphicView) == 64, "C2AcquirableGraphicView size");

struct C2BufferData {
    LibcxxSharedPtr<void> impl;
    C2BufferData() : impl{nullptr, nullptr} {}
    C2BufferData(const C2BufferData& o) : impl(o.impl) {}
    ~C2BufferData() {}
};
static_assert(sizeof(C2BufferData) == 16, "C2BufferData size");

struct C2ConstLinearBlock {
    uint8_t opaque[48];
};

// C2StreamPictureSizeInfo::output (size=16, index=0xd2001800)
struct C2PictureSizeParam {
    uint32_t size;
    uint32_t index;
    uint32_t width;
    uint32_t height;
};
static_assert(sizeof(C2PictureSizeParam) == 16, "C2PictureSizeParam size");

// Binary-verified C2Work / C2Worklet field helpers
static inline uint32_t& c2work_input_flags(uint8_t* work) { return *reinterpret_cast<uint32_t*>(work + 16); }
static inline uint64_t& c2work_input_ts(uint8_t* work)    { return *reinterpret_cast<uint64_t*>(work + 24); }
static inline uint64_t& c2work_input_idx(uint8_t* work)   { return *reinterpret_cast<uint64_t*>(work + 32); }
static inline uint64_t& c2work_input_cust(uint8_t* work)  { return *reinterpret_cast<uint64_t*>(work + 40); }
static inline LibcxxVector<LibcxxSharedPtr<void>>& c2work_input_bufs(uint8_t* work) {
    return *reinterpret_cast<LibcxxVector<LibcxxSharedPtr<void>>*>(work + 48);
}
static inline uint8_t* c2work_front_worklet(uint8_t* work) {
    uint8_t* node = *reinterpret_cast<uint8_t**>(work + 128); // std::list::__next_
    return node ? *reinterpret_cast<uint8_t**>(node + 16) : nullptr;
}
static inline uint32_t& c2work_processed(uint8_t* work)   { return *reinterpret_cast<uint32_t*>(work + 144); }
static inline c2_status_t& c2work_result(uint8_t* work)   { return *reinterpret_cast<c2_status_t*>(work + 148); }

static inline uint32_t& c2worklet_out_flags(uint8_t* wl)  { return *reinterpret_cast<uint32_t*>(wl + 56); }
static inline uint64_t& c2worklet_out_ts(uint8_t* wl)     { return *reinterpret_cast<uint64_t*>(wl + 64); }
static inline uint64_t& c2worklet_out_idx(uint8_t* wl)    { return *reinterpret_cast<uint64_t*>(wl + 72); }
static inline uint64_t& c2worklet_out_cust(uint8_t* wl)   { return *reinterpret_cast<uint64_t*>(wl + 80); }
static inline LibcxxVector<LibcxxSharedPtr<void>>& c2worklet_out_bufs(uint8_t* wl) {
    return *reinterpret_cast<LibcxxVector<LibcxxSharedPtr<void>>*>(wl + 88);
}
static inline LibcxxVector<void*>& c2worklet_out_cfg(uint8_t* wl) {
    return *reinterpret_cast<LibcxxVector<void*>*>(wl + 112);
}

static void vec_clear_shared(LibcxxVector<LibcxxSharedPtr<void>>& v) {
    for (auto* p = v.beg; p < v.end; ++p) {
        sp_dec_shared(p->cntrl);
    }
    v.end = v.beg;
}

static void vec_push_shared(LibcxxVector<LibcxxSharedPtr<void>>& v, LibcxxSharedPtr<void> item) {
    size_t sz = static_cast<size_t>(v.end - v.beg);
    size_t cap = static_cast<size_t>(v.cap - v.beg);
    if (sz >= cap) {
        size_t ncap = (cap == 0) ? 2u : (cap * 2u);
        auto* nb = static_cast<LibcxxSharedPtr<void>*>(g_op_new(ncap * sizeof(LibcxxSharedPtr<void>)));
        for (size_t i = 0; i < sz; ++i) nb[i] = v.beg[i];
        if (v.beg) g_op_del(v.beg);
        v.beg = nb;
        v.end = nb + sz;
        v.cap = nb + ncap;
    }
    sp_inc_shared(item.cntrl);
    *v.end++ = item;
}

static void vec_push_ptr(LibcxxVector<void*>& v, void* item) {
    size_t sz = static_cast<size_t>(v.end - v.beg);
    size_t cap = static_cast<size_t>(v.cap - v.beg);
    if (sz >= cap) {
        size_t ncap = (cap == 0) ? 2u : (cap * 2u);
        void** nb = static_cast<void**>(g_op_new(ncap * sizeof(void*)));
        for (size_t i = 0; i < sz; ++i) nb[i] = v.beg[i];
        if (v.beg) g_op_del(v.beg);
        v.beg = nb;
        v.end = nb + sz;
        v.cap = nb + ncap;
    }
    *v.end++ = item;
}

/* ============================================================================
 * Dynamically resolved Android 14 Codec2 / HIDL function pointers
 * ============================================================================ */

using SimpleC2CtorFn    = void (*)(void* self, const LibcxxSharedPtr<void>& intf);
using SimpleC2DtorFn    = void (*)(void* self);
using CreateGraphBufFn  = SretSharedPtr<void> (*)(void* self, const LibcxxSharedPtr<void>& block, const C2Rect& crop);
using SimpleFinishFn    = void (*)(void* self, uint64_t frameIndex, LibcxxFunction48* fillFn);
using BufDataFn         = C2BufferData (*)(const void* c2buf);
using LinearBlocksFn    = LibcxxVector<C2ConstLinearBlock> (*)(const C2BufferData* data);
using LinearMapFn       = C2AcquirableReadView (*)(const C2ConstLinearBlock* blk);
using ReadViewDataFn    = const uint8_t* (*)(const C2ReadView* view);
using ReadViewErrFn     = c2_status_t (*)(const C2ReadView* view);
using GraphicMapFn      = C2AcquirableGraphicView (*)(void* block);
using GraphicDataFn     = uint8_t* const* (*)(C2GraphicView* view);
using GraphicErrFn      = c2_status_t (*)(const C2GraphicView* view);
using GraphicLayoutFn   = C2PlanarLayout (*)(const C2GraphicView* view);
using CreateFactoryFn   = void* (*)();
using DestroyFactoryFn  = void (*)(void*);

struct C2Api {
    SimpleC2CtorFn   simple_ctor = nullptr;
    SimpleC2DtorFn   simple_dtor = nullptr;
    void*            simple_vslots[10] = {};
    CreateGraphBufFn create_graphic_buf = nullptr;
    SimpleFinishFn   simple_finish = nullptr;
    BufDataFn        buf_data = nullptr;
    LinearBlocksFn   linear_blocks = nullptr;
    LinearMapFn      linear_map = nullptr;
    ReadViewDataFn   read_data = nullptr;
    ReadViewErrFn    read_err = nullptr;
    GraphicMapFn     graphic_map = nullptr;
    GraphicDataFn    graphic_data = nullptr;
    GraphicErrFn     graphic_err = nullptr;
    GraphicLayoutFn  graphic_layout = nullptr;

    CreateFactoryFn  soft_avc_create = nullptr;
    DestroyFactoryFn soft_avc_destroy = nullptr;
    CreateFactoryFn  soft_hevc_create = nullptr;
    DestroyFactoryFn soft_hevc_destroy = nullptr;
};
static C2Api g_c2;

/* ============================================================================
 * Raw AF_UNIX + SCM_RIGHTS client for /ipc/avcodec.sock
 * ============================================================================ */

struct SockAddrUn {
    uint16_t sun_family;
    char     sun_path[108];
};
struct IoVec {
    void*  iov_base;
    size_t iov_len;
};
struct MsgHdr {
    void*    msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    IoVec*   msg_iov;
    size_t   msg_iovlen;
    void*    msg_control;
    size_t   msg_controllen;
    int32_t  msg_flags;
    int32_t  _pad1;
};
struct CMsgHdr {
    size_t   cmsg_len;
    int32_t  cmsg_level;
    int32_t  cmsg_type;
};

static bool sock_write_all(int fd, const void* buf, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    size_t sent = 0;
    while (sent < len) {
        long n = sys6(NR_sendto, fd, reinterpret_cast<long>(p + sent),
                      static_cast<long>(len - sent), MSG_NOSIGNAL_, 0, 0);
        if (n == -EINTR_) continue;
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

static bool sock_read_all(int fd, void* buf, size_t len) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    size_t got = 0;
    while (got < len) {
        long n = sys6(NR_recvfrom, fd, reinterpret_cast<long>(p + got),
                      static_cast<long>(len - got), 0, 0, 0);
        if (n == -EINTR_) continue;
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

static bool sock_recv_resp_with_fd(int fd, SvboxAvRespHdr* resp, int* outFd) {
    *outFd = -1;
    IoVec iov{resp, sizeof(*resp)};
    alignas(8) uint8_t cbuf[64];
    mem_zero(cbuf, sizeof(cbuf));
    MsgHdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    long n = 0;
    do {
        n = sys6(NR_recvmsg, fd, reinterpret_cast<long>(&msg), 0, 0, 0, 0);
    } while (n == -EINTR_);
    if (n <= 0) return false;
    if (msg.msg_controllen >= sizeof(CMsgHdr) + sizeof(int)) {
        auto* cm = reinterpret_cast<CMsgHdr*>(cbuf);
        if (cm->cmsg_level == SOL_SOCKET_ && cm->cmsg_type == SCM_RIGHTS_ &&
            cm->cmsg_len >= sizeof(CMsgHdr) + sizeof(int)) {
            mem_copy(outFd, cbuf + sizeof(CMsgHdr), sizeof(int));
        }
    }
    if (static_cast<size_t>(n) < sizeof(*resp)) {
        return sock_read_all(fd, reinterpret_cast<uint8_t*>(resp) + n,
                             sizeof(*resp) - static_cast<size_t>(n));
    }
    return true;
}

static int connect_avcodec_sock() {
    int fd = static_cast<int>(sys6(NR_socket, AF_UNIX_, SOCK_STREAM_ | SOCK_CLOEXEC_, 0, 0, 0, 0));
    if (fd < 0) return -1;
    SockAddrUn addr{};
    addr.sun_family = AF_UNIX_;
    const char* path = "/ipc/avcodec.sock";
    mem_copy(addr.sun_path, path, cstrlen(path) + 1);
    long rc = sys6(NR_connect, fd, reinterpret_cast<long>(&addr), sizeof(addr), 0, 0, 0);
    if (rc < 0) {
        sys6(NR_close, fd, 0, 0, 0, 0, 0);
        return -1;
    }
    return fd;
}

/* ============================================================================
 * RenamingC2Interface: delegates ALL methods to Android 14's real C2IntfImpl
 * except getName(), which returns "c2.svbox.avc.decoder" / "c2.svbox.hevc.decoder".
 * ============================================================================ */

struct RenamingC2Interface {
    void**                vptr;
    LibcxxSharedPtr<void> inner;
    const char*           customName;
};

static LibcxxString ren_getName(const RenamingC2Interface* self) {
    return make_android_string(self->customName);
}
static uint32_t ren_getId(const RenamingC2Interface* self) {
    void** vt = *reinterpret_cast<void***>(self->inner.ptr);
    return reinterpret_cast<uint32_t(*)(const void*)>(vt[1])(self->inner.ptr);
}
static c2_status_t ren_query_vb(const RenamingC2Interface* self, void* a1, void* a2, int32_t a3, void* a4) {
    void** vt = *reinterpret_cast<void***>(self->inner.ptr);
    return reinterpret_cast<c2_status_t(*)(const void*, void*, void*, int32_t, void*)>(vt[2])(self->inner.ptr, a1, a2, a3, a4);
}
static c2_status_t ren_config_vb(RenamingC2Interface* self, void* a1, int32_t a2, void* a3) {
    void** vt = *reinterpret_cast<void***>(self->inner.ptr);
    return reinterpret_cast<c2_status_t(*)(void*, void*, int32_t, void*)>(vt[3])(self->inner.ptr, a1, a2, a3);
}
static c2_status_t ren_createTunnel_sm(RenamingC2Interface* self, uint32_t a1) {
    void** vt = *reinterpret_cast<void***>(self->inner.ptr);
    return reinterpret_cast<c2_status_t(*)(void*, uint32_t)>(vt[4])(self->inner.ptr, a1);
}
static c2_status_t ren_releaseTunnel_sm(RenamingC2Interface* self, uint32_t a1) {
    void** vt = *reinterpret_cast<void***>(self->inner.ptr);
    return reinterpret_cast<c2_status_t(*)(void*, uint32_t)>(vt[5])(self->inner.ptr, a1);
}
static c2_status_t ren_querySupportedParams_nb(const RenamingC2Interface* self, void* a1) {
    void** vt = *reinterpret_cast<void***>(self->inner.ptr);
    return reinterpret_cast<c2_status_t(*)(const void*, void*)>(vt[6])(self->inner.ptr, a1);
}
static c2_status_t ren_querySupportedValues_vb(const RenamingC2Interface* self, void* a1, int32_t a2) {
    void** vt = *reinterpret_cast<void***>(self->inner.ptr);
    return reinterpret_cast<c2_status_t(*)(const void*, void*, int32_t)>(vt[7])(self->inner.ptr, a1, a2);
}
static void ren_dtor(RenamingC2Interface* self) {
    sp_dec_shared(self->inner.cntrl);
    self->inner.ptr = nullptr;
    self->inner.cntrl = nullptr;
}
static void ren_dtor_del(RenamingC2Interface* self) {
    ren_dtor(self);
    g_op_del(self);
}

static void* g_ren_intf_vtable[10] = {
    reinterpret_cast<void*>(&ren_getName),
    reinterpret_cast<void*>(&ren_getId),
    reinterpret_cast<void*>(&ren_query_vb),
    reinterpret_cast<void*>(&ren_config_vb),
    reinterpret_cast<void*>(&ren_createTunnel_sm),
    reinterpret_cast<void*>(&ren_releaseTunnel_sm),
    reinterpret_cast<void*>(&ren_querySupportedParams_nb),
    reinterpret_cast<void*>(&ren_querySupportedValues_vb),
    reinterpret_cast<void*>(&ren_dtor),
    reinterpret_cast<void*>(&ren_dtor_del),
};

/* ============================================================================
 * Fast NEON NV12/I420 -> C2GraphicView YUV copy (handles NV12, NV21, YV12, I420)
 * ============================================================================ */

static void copy_yuv_to_graphic_view(const uint8_t* src, uint32_t srcFmt,
                                     uint32_t w, uint32_t h,
                                     const C2PlanarLayout& layout,
                                     uint8_t* const* dstPlanes) {
    if (!src || !dstPlanes || !dstPlanes[0] || w == 0 || h == 0) return;
    const int32_t yRowInc = layout.planes[0].rowInc;
    uint8_t* dstY = dstPlanes[0];
    if (yRowInc == static_cast<int32_t>(w)) {
        mem_copy(dstY, src, static_cast<size_t>(w) * h);
    } else {
        for (uint32_t y = 0; y < h; ++y) {
            mem_copy(dstY + static_cast<int64_t>(y) * yRowInc,
                     src + static_cast<size_t>(y) * w, w);
        }
    }

    if (layout.numPlanes < 3 || !dstPlanes[1] || !dstPlanes[2]) return;
    const uint32_t cw = w / 2;
    const uint32_t ch = h / 2;
    const uint8_t* srcChroma = src + static_cast<size_t>(w) * h;
    uint8_t* dstU = dstPlanes[1];
    uint8_t* dstV = dstPlanes[2];
    const int32_t uColInc = layout.planes[1].colInc;
    const int32_t uRowInc = layout.planes[1].rowInc;
    const int32_t vColInc = layout.planes[2].colInc;
    const int32_t vRowInc = layout.planes[2].rowInc;

    if (srcFmt == SVBOX_PIXFMT_NV12) {
        if (uColInc == 2 && vColInc == 2 && dstU + 1 == dstV && uRowInc == vRowInc) {
            // Direct NV12 -> NV12!
            if (uRowInc == static_cast<int32_t>(w)) {
                mem_copy(dstU, srcChroma, static_cast<size_t>(w) * ch);
            } else {
                for (uint32_t y = 0; y < ch; ++y) {
                    mem_copy(dstU + static_cast<int64_t>(y) * uRowInc,
                             srcChroma + static_cast<size_t>(y) * w, w);
                }
            }
        } else if (uColInc == 1 && vColInc == 1) {
            // NV12 -> planar YV12 / I420 using NEON vld2q_u8 de-interleave!
            for (uint32_t y = 0; y < ch; ++y) {
                const uint8_t* sRow = srcChroma + static_cast<size_t>(y) * w;
                uint8_t* du = dstU + static_cast<int64_t>(y) * uRowInc;
                uint8_t* dv = dstV + static_cast<int64_t>(y) * vRowInc;
                uint32_t x = 0;
                for (; x + 16 <= cw; x += 16) {
                    uint8x16x2_t uv = vld2q_u8(sRow + x * 2);
                    vst1q_u8(du + x, uv.val[0]);
                    vst1q_u8(dv + x, uv.val[1]);
                }
                for (; x < cw; ++x) {
                    du[x] = sRow[x * 2];
                    dv[x] = sRow[x * 2 + 1];
                }
            }
        } else {
            // General fallback (e.g. NV21 where dstV + 1 == dstU)
            for (uint32_t y = 0; y < ch; ++y) {
                const uint8_t* sRow = srcChroma + static_cast<size_t>(y) * w;
                uint8_t* du = dstU + static_cast<int64_t>(y) * uRowInc;
                uint8_t* dv = dstV + static_cast<int64_t>(y) * vRowInc;
                for (uint32_t x = 0; x < cw; ++x) {
                    du[static_cast<int64_t>(x) * uColInc] = sRow[x * 2];
                    dv[static_cast<int64_t>(x) * vColInc] = sRow[x * 2 + 1];
                }
            }
        }
    } else {
        // SVBOX_PIXFMT_I420
        const uint8_t* srcU = srcChroma;
        const uint8_t* srcV = srcChroma + static_cast<size_t>(cw) * ch;
        if (uColInc == 1 && vColInc == 1) {
            for (uint32_t y = 0; y < ch; ++y) {
                mem_copy(dstU + static_cast<int64_t>(y) * uRowInc, srcU + static_cast<size_t>(y) * cw, cw);
                mem_copy(dstV + static_cast<int64_t>(y) * vRowInc, srcV + static_cast<size_t>(y) * cw, cw);
            }
        } else {
            for (uint32_t y = 0; y < ch; ++y) {
                const uint8_t* su = srcU + static_cast<size_t>(y) * cw;
                const uint8_t* sv = srcV + static_cast<size_t>(y) * cw;
                uint8_t* du = dstU + static_cast<int64_t>(y) * uRowInc;
                uint8_t* dv = dstV + static_cast<int64_t>(y) * vRowInc;
                for (uint32_t x = 0; x < cw; ++x) {
                    du[static_cast<int64_t>(x) * uColInc] = su[x];
                    dv[static_cast<int64_t>(x) * vColInc] = sv[x];
                }
            }
        }
    }
}

/* ============================================================================
 * SvboxHwC2Component: subclass of android::SimpleC2Component (exact 312B base!)
 * ============================================================================ */

constexpr uint32_t kMaxPendingMap = 64u;
struct PendingEntry {
    int64_t  ptsUs;
    uint64_t frameIndex;
    uint64_t customOrdinal;
    bool     used;
};

struct SvboxHwC2Component {
    alignas(8) uint8_t simpleBase[312]; // exact sizeof(android::SimpleC2Component)
    LibcxxSharedPtr<void> intf;
    uint32_t codecType;
    int      sockFd;
    int      shmFd;
    uint8_t* shmMap;
    size_t   shmBytes;
    uint32_t width;
    uint32_t height;
    bool     opened;
    bool     signalledError;
    uint64_t framesDecoded;
    PendingEntry pending[kMaxPendingMap];
};

static void comp_close_ipc(SvboxHwC2Component* self) {
    if (self->sockFd >= 0) {
        SvboxAvReqHdr req{};
        req.magic = SVBOX_AVCODEC_MAGIC;
        req.cmd = SVBOX_AVCMD_CLOSE;
        sock_write_all(self->sockFd, &req, sizeof(req));
        sys6(NR_close, self->sockFd, 0, 0, 0, 0, 0);
        self->sockFd = -1;
    }
    if (self->shmMap) {
        sys6(NR_munmap, reinterpret_cast<long>(self->shmMap), static_cast<long>(self->shmBytes), 0, 0, 0, 0);
        self->shmMap = nullptr;
    }
    if (self->shmFd >= 0) {
        sys6(NR_close, self->shmFd, 0, 0, 0, 0, 0);
        self->shmFd = -1;
    }
    self->opened = false;
    for (uint32_t i = 0; i < kMaxPendingMap; ++i) self->pending[i].used = false;
}

static bool comp_ensure_open(SvboxHwC2Component* self) {
    if (self->opened && self->sockFd >= 0 && self->shmMap) return true;
    comp_close_ipc(self);

    // Query configured width/height from C2ComponentInterface if available
    uint32_t reqW = (self->width >= 16u) ? self->width : 1280u;
    uint32_t reqH = (self->height >= 16u) ? self->height : 720u;

    int fd = connect_avcodec_sock();
    if (fd < 0) {
        log_str("[svbox-codec2] connect(/ipc/avcodec.sock) failed\n");
        return false;
    }
    SvboxAvReqHdr req{};
    req.magic = SVBOX_AVCODEC_MAGIC;
    req.cmd = SVBOX_AVCMD_OPEN;
    req.arg0 = self->codecType;
    req.arg1 = reqW;
    req.arg2 = reqH;
    if (!sock_write_all(fd, &req, sizeof(req))) {
        sys6(NR_close, fd, 0, 0, 0, 0, 0);
        return false;
    }
    SvboxAvRespHdr resp{};
    int shmFd = -1;
    if (!sock_recv_resp_with_fd(fd, &resp, &shmFd) ||
        resp.magic != SVBOX_AVCODEC_MAGIC || resp.status != 0 || shmFd < 0 || resp.shm_bytes == 0) {
        log_str("[svbox-codec2] OPEN failed status=");
        log_i64(resp.status);
        log_str("\n");
        if (shmFd >= 0) sys6(NR_close, shmFd, 0, 0, 0, 0, 0);
        sys6(NR_close, fd, 0, 0, 0, 0, 0);
        return false;
    }
    long mapped = sys6(NR_mmap, 0, static_cast<long>(resp.shm_bytes), PROT_READ_, MAP_SHARED_, shmFd, 0);
    if (mapped < 0 && mapped > -4096) {
        sys6(NR_close, shmFd, 0, 0, 0, 0, 0);
        sys6(NR_close, fd, 0, 0, 0, 0, 0);
        return false;
    }
    self->sockFd = fd;
    self->shmFd = shmFd;
    self->shmMap = reinterpret_cast<uint8_t*>(mapped);
    self->shmBytes = resp.shm_bytes;
    self->width = reqW;
    self->height = reqH;
    self->opened = true;
    log_str("[svbox-codec2] OPEN OK codec=");
    log_i64(self->codecType);
    log_str(" hw=");
    log_i64(resp.is_hw);
    log_str(" name=");
    log_str(resp.hw_name);
    log_str("\n");
    return true;
}

static void comp_record_pending(SvboxHwC2Component* self, int64_t ptsUs, uint64_t frameIdx, uint64_t custOrd) {
    for (uint32_t i = 0; i < kMaxPendingMap; ++i) {
        if (!self->pending[i].used) {
            self->pending[i] = PendingEntry{ptsUs, frameIdx, custOrd, true};
            return;
        }
    }
    // Evict oldest slot 0 if full
    for (uint32_t i = 1; i < kMaxPendingMap; ++i) self->pending[i - 1] = self->pending[i];
    self->pending[kMaxPendingMap - 1] = PendingEntry{ptsUs, frameIdx, custOrd, true};
}

static bool comp_take_pending(SvboxHwC2Component* self, int64_t ptsUs, uint64_t* outIdx, uint64_t* outCust) {
    // Exact PTS match first
    for (uint32_t i = 0; i < kMaxPendingMap; ++i) {
        if (self->pending[i].used && self->pending[i].ptsUs == ptsUs) {
            *outIdx = self->pending[i].frameIndex;
            *outCust = self->pending[i].customOrdinal;
            self->pending[i].used = false;
            return true;
        }
    }
    // Fallback: FIFO oldest pending entry
    for (uint32_t i = 0; i < kMaxPendingMap; ++i) {
        if (self->pending[i].used) {
            *outIdx = self->pending[i].frameIndex;
            *outCust = self->pending[i].customOrdinal;
            self->pending[i].used = false;
            return true;
        }
    }
    return false;
}

// Allocate & fill a C2Buffer (graphic YUV) from a decoded frame in shared memfd
static LibcxxSharedPtr<void> comp_build_graphic_buffer(SvboxHwC2Component* self,
                                                       const LibcxxSharedPtr<void>& pool,
                                                       const SvboxAvFrameDesc& f) {
    LibcxxSharedPtr<void> nullSp{nullptr, nullptr};
    if (!pool.ptr || !self->shmMap || f.width == 0 || f.height == 0 || f.data_bytes == 0) return nullSp;
    if (f.slot_idx >= SVBOX_AVCODEC_RING_SLOTS) return nullSp;

    using FetchGraphicFn = c2_status_t (*)(void* pool, uint32_t w, uint32_t h, uint32_t fmt,
                                           uint64_t usage, LibcxxSharedPtr<void>* outBlock);
    void** poolVt = *reinterpret_cast<void***>(pool.ptr);
    auto fetchFn = reinterpret_cast<FetchGraphicFn>(poolVt[4]); // vtable + 0x20

    LibcxxSharedPtr<void> block{nullptr, nullptr};
    // Prefer HAL_PIXEL_FORMAT_YCBCR_420_888 (0x23), fallback to HAL_PIXEL_FORMAT_YV12.
    // Use C2MemoryUsage::CPU_WRITE (4ULL) ONLY (NOT CPU_READ=1ULL!), otherwise
    // gralloc_lock_ycbcr triggers a full GPU glReadPixels() readback before we overwrite every byte!
    c2_status_t err = fetchFn(pool.ptr, f.width, f.height, HAL_PIXEL_FORMAT_YCBCR_420_888, 4ULL, &block);
    if (err != C2_OK || !block.ptr) {
        err = fetchFn(pool.ptr, f.width, f.height, HAL_PIXEL_FORMAT_YV12, 4ULL, &block);
    }
    if (err != C2_OK || !block.ptr) {
        log_str("[svbox-codec2] fetchGraphicBlock failed err=");
        log_i64(err);
        log_str("\n");
        return nullSp;
    }

    C2AcquirableGraphicView acq = g_c2.graphic_map(block.ptr);
    c2_status_t mapErr = g_c2.graphic_err(&acq.view);
    if (mapErr == C2_OK) {
        C2PlanarLayout layout = g_c2.graphic_layout(&acq.view);
        uint8_t* const* dstPlanes = g_c2.graphic_data(&acq.view);
        const uint8_t* src = self->shmMap + static_cast<size_t>(f.slot_idx) * SVBOX_AVCODEC_SLOT_BYTES;
        copy_yuv_to_graphic_view(src, f.pixfmt, f.width, f.height, layout, dstPlanes);
    }
    // Release C2GraphicView::Impl & C2Fence inside acq (binary-verified: +56 & +8!)
    sp_dec_shared(acq.view.impl.cntrl);
    sp_dec_shared(*reinterpret_cast<void**>(acq.prefix + 8));

    LibcxxSharedPtr<void> c2buf{nullptr, nullptr};
    if (mapErr == C2_OK) {
        C2Rect crop{f.width, f.height, 0, 0};
        SretSharedPtr<void> sb = g_c2.create_graphic_buf(self, block, crop);
        c2buf = sb.raw();
    }
    sp_dec_shared(block.cntrl);
    return c2buf;
}

static void comp_attach_frame_to_work(SvboxHwC2Component* /*self*/, uint8_t* work,
                                      LibcxxSharedPtr<void> c2buf, const SvboxAvFrameDesc& f,
                                      bool dimChanged, uint32_t extraFlags) {
    uint8_t* wl = c2work_front_worklet(work);
    if (!wl) return;
    c2worklet_out_flags(wl) = extraFlags;
    c2worklet_out_ts(wl) = static_cast<uint64_t>(f.pts_us);
    c2worklet_out_idx(wl) = c2work_input_idx(work);
    c2worklet_out_cust(wl) = c2work_input_cust(work);
    vec_clear_shared(c2worklet_out_bufs(wl));
    if (c2buf.ptr) {
        vec_push_shared(c2worklet_out_bufs(wl), c2buf);
    }
    if (dimChanged && f.width > 0 && f.height > 0) {
        auto* szParam = static_cast<C2PictureSizeParam*>(g_op_new(sizeof(C2PictureSizeParam)));
        szParam->size = sizeof(C2PictureSizeParam);
        szParam->index = 0xd2001800u; // C2StreamPictureSizeInfo::output
        szParam->width = f.width;
        szParam->height = f.height;
        vec_push_ptr(c2worklet_out_cfg(wl), szParam);
    }
    c2work_processed(work) = 1u;
    c2work_result(work) = C2_OK;
}

// Small libc++ std::__1::function<void(const unique_ptr<C2Work>&)> closure for SimpleC2Component::finish()
struct FinishClosure {
    void**                vptr;
    SvboxHwC2Component*   self;
    LibcxxSharedPtr<void> c2buf;
    SvboxAvFrameDesc      frame;
    uint32_t              extraFlags;
    uint8_t               dimChanged;
};

static void* fc_clone(const FinishClosure* src) {
    auto* c = static_cast<FinishClosure*>(g_op_new(sizeof(FinishClosure)));
    *c = *src;
    sp_inc_shared(c->c2buf.cntrl);
    return c;
}
static void fc_clone_into(const FinishClosure* src, void* dst) {
    auto* c = static_cast<FinishClosure*>(dst);
    *c = *src;
    sp_inc_shared(c->c2buf.cntrl);
}
static void fc_destroy(FinishClosure* c) {
    sp_dec_shared(c->c2buf.cntrl);
    c->c2buf = {nullptr, nullptr};
}
static void fc_destroy_dealloc(FinishClosure* c) {
    fc_destroy(c);
    g_op_del(c);
}
static void fc_invoke(FinishClosure* c, uint8_t* const* workPtr) {
    if (workPtr && *workPtr) {
        comp_attach_frame_to_work(c->self, *workPtr, c->c2buf, c->frame, c->dimChanged != 0, c->extraFlags);
    }
}
static const void* fc_target(const FinishClosure*, const void*) { return nullptr; }
static const void* fc_target_type(const FinishClosure*) { return nullptr; }

// LLVM libc++ __base<void(const unique_ptr<C2Work>&)> vtable layout:
// [0] dtor, [1] deleting dtor, [2] __clone(), [3] __clone(base*), [4] destroy(), [5] destroy_deallocate(), [6] operator()
static void* g_fc_vtable[9] = {
    reinterpret_cast<void*>(&fc_destroy),
    reinterpret_cast<void*>(&fc_destroy_dealloc),
    reinterpret_cast<void*>(&fc_clone),
    reinterpret_cast<void*>(&fc_clone_into),
    reinterpret_cast<void*>(&fc_destroy),
    reinterpret_cast<void*>(&fc_destroy_dealloc),
    reinterpret_cast<void*>(&fc_invoke),
    reinterpret_cast<void*>(&fc_target),
    reinterpret_cast<void*>(&fc_target_type),
};

static void comp_finish_pending(SvboxHwC2Component* self, uint64_t frameIdx,
                                LibcxxSharedPtr<void> c2buf, const SvboxAvFrameDesc& f,
                                bool dimChanged, uint32_t extraFlags) {
    // Heap-allocate FinishClosure (because sizeof(FinishClosure) > 32B) and bind into LibcxxFunction48
    auto* fc = static_cast<FinishClosure*>(g_op_new(sizeof(FinishClosure)));
    fc->vptr = g_fc_vtable;
    fc->self = self;
    fc->c2buf = c2buf;
    sp_inc_shared(fc->c2buf.cntrl);
    fc->frame = f;
    fc->extraFlags = extraFlags;
    fc->dimChanged = dimChanged ? 1u : 0u;

    LibcxxFunction48 fn{};
    fn.f_ptr = fc;
    g_c2.simple_finish(self, frameIdx, &fn);
    // SimpleC2Component::finish takes std::function by value and destroys it before returning,
    // wait: on AArch64 AAPCS64, non-trivial C++ classes passed by value are passed by pointer
    // and destroyed by the CALLER! So we clean up fn here!
    if (fn.f_ptr) {
        fc_destroy_dealloc(static_cast<FinishClosure*>(fn.f_ptr));
        fn.f_ptr = nullptr;
    }
}

static void comp_fill_empty_work(uint8_t* work, uint32_t outFlags) {
    uint8_t* wl = c2work_front_worklet(work);
    if (!wl) return;
    c2worklet_out_flags(wl) = outFlags;
    c2worklet_out_ts(wl) = c2work_input_ts(work);
    c2worklet_out_idx(wl) = c2work_input_idx(work);
    c2worklet_out_cust(wl) = c2work_input_cust(work);
    vec_clear_shared(c2worklet_out_bufs(wl));
    c2work_processed(work) = 1u;
    c2work_result(work) = C2_OK;
}

static void comp_deliver_frames(SvboxHwC2Component* self, uint8_t* curWork,
                                const LibcxxSharedPtr<void>& pool,
                                const SvboxAvFrameDesc* frames, uint32_t count,
                                bool* curWorkCompleted, bool* sawEos) {
    const uint64_t curIdx = curWork ? c2work_input_idx(curWork) : ~0ULL;
    for (uint32_t i = 0; i < count; ++i) {
        const SvboxAvFrameDesc& f = frames[i];
        if (f.flags & SVBOX_AVFLAG_EOS) {
            if (sawEos) *sawEos = true;
            if (f.data_bytes == 0) continue;
        }
        bool dimChanged = false;
        if (f.width > 0 && f.height > 0 && (f.width != self->width || f.height != self->height)) {
            self->width = f.width;
            self->height = f.height;
            dimChanged = true;
            // Keep C2ComponentInterface width/height synchronized
            if (self->intf.ptr) {
                C2PictureSizeParam szP{sizeof(C2PictureSizeParam), 0xd2001800u, f.width, f.height};
                void* pArr[1] = {&szP};
                LibcxxVector<void*> params{pArr, pArr + 1, pArr + 1};
                LibcxxVector<void*> fails{nullptr, nullptr, nullptr};
                void** ivt = *reinterpret_cast<void***>(self->intf.ptr);
                reinterpret_cast<c2_status_t(*)(void*, void*, int32_t, void*)>(ivt[3])(
                    self->intf.ptr, &params, 1 /* C2_MAY_BLOCK */, &fails);
                if (fails.beg) g_op_del(fails.beg);
            }
        }
        LibcxxSharedPtr<void> c2buf = comp_build_graphic_buffer(self, pool, f);
        self->framesDecoded++;
        uint64_t matchIdx = curIdx;
        uint64_t matchCust = 0;
        bool matched = comp_take_pending(self, f.pts_us, &matchIdx, &matchCust);

        if (curWork && (!*curWorkCompleted) && (!matched || matchIdx == curIdx)) {
            comp_attach_frame_to_work(self, curWork, c2buf, f, dimChanged, 0u);
            *curWorkCompleted = true;
        } else if (matched) {
            comp_finish_pending(self, matchIdx, c2buf, f, dimChanged, 0u);
        }
        sp_dec_shared(c2buf.cntrl);
    }
}

/* SimpleC2Component virtual overrides */
static c2_status_t comp_onInit(SvboxHwC2Component* self) {
    self->signalledError = false;
    return comp_ensure_open(self) ? C2_OK : C2_CORRUPTED;
}
static c2_status_t comp_onStop(SvboxHwC2Component* self) {
    comp_close_ipc(self);
    return C2_OK;
}
static void comp_onReset(SvboxHwC2Component* self) {
    comp_close_ipc(self);
}
static void comp_onRelease(SvboxHwC2Component* self) {
    comp_close_ipc(self);
}
static c2_status_t comp_onFlush_sm(SvboxHwC2Component* self) {
    for (uint32_t i = 0; i < kMaxPendingMap; ++i) self->pending[i].used = false;
    if (self->sockFd >= 0 && self->opened) {
        SvboxAvReqHdr req{};
        req.magic = SVBOX_AVCODEC_MAGIC;
        req.cmd = SVBOX_AVCMD_FLUSH;
        SvboxAvRespHdr resp{};
        if (!sock_write_all(self->sockFd, &req, sizeof(req)) ||
            !sock_read_all(self->sockFd, &resp, sizeof(resp)) || resp.status != 0) {
            comp_close_ipc(self);
        }
    }
    return C2_OK;
}

static void comp_process(SvboxHwC2Component* self, uint8_t* const* workPtr,
                         const LibcxxSharedPtr<void>& pool) {
    if (!workPtr || !*workPtr) return;
    uint8_t* work = *workPtr;
    c2work_result(work) = C2_OK;
    c2work_processed(work) = 0u;
    uint8_t* wl = c2work_front_worklet(work);
    if (wl) c2worklet_out_flags(wl) = c2work_input_flags(work);

    if (self->signalledError || !comp_ensure_open(self)) {
        c2work_result(work) = C2_CORRUPTED;
        c2work_processed(work) = 1u;
        return;
    }

    const uint32_t inFlags = c2work_input_flags(work);
    const int64_t  inPts   = static_cast<int64_t>(c2work_input_ts(work));
    const uint64_t inIdx   = c2work_input_idx(work);
    const uint64_t inCust  = c2work_input_cust(work);
    const bool isEos = (inFlags & C2_FLAG_END_OF_STREAM) != 0u;
    const bool isCsd = (inFlags & C2_FLAG_CODEC_CONFIG) != 0u;

    const uint8_t* inData = nullptr;
    uint32_t inSize = 0u;
    C2AcquirableReadView acqIn{};
    bool hasAcqIn = false;

    auto& inBufs = c2work_input_bufs(work);
    if (inBufs.beg < inBufs.end && inBufs.beg[0].ptr != nullptr) {
        C2BufferData bdata = g_c2.buf_data(inBufs.beg[0].ptr);
        LibcxxVector<C2ConstLinearBlock> lblocks = g_c2.linear_blocks(&bdata);
        if (lblocks.beg < lblocks.end) {
            acqIn = g_c2.linear_map(lblocks.beg);
            hasAcqIn = true;
            if (g_c2.read_err(&acqIn.view) == C2_OK && acqIn.view.capacity > 0) {
                inData = g_c2.read_data(&acqIn.view);
                inSize = acqIn.view.capacity;
            }
        }
        // Clean up temporary lblocks vector + bdata impl (binary-verified: C2ConstLinearBlock cntrls at +24 & +40!)
        for (auto* lb = lblocks.beg; lb < lblocks.end; ++lb) {
            sp_dec_shared(*reinterpret_cast<void**>(lb->opaque + 24));
            sp_dec_shared(*reinterpret_cast<void**>(lb->opaque + 40));
        }
        if (lblocks.beg) g_op_del(lblocks.beg);
        sp_dec_shared(bdata.impl.cntrl);
    }

    auto releaseInView = [&]() {
        if (hasAcqIn) {
            sp_dec_shared(acqIn.view.impl.cntrl);
            sp_dec_shared(*reinterpret_cast<void**>(acqIn.prefix + 8));
            hasAcqIn = false;
        }
    };

    if (inSize == 0 && !isEos) {
        releaseInView();
        comp_fill_empty_work(work, 0u);
        return;
    }

    // Track non-CSD frame for PTS -> frameIndex matching (B-frame reordering!)
    if (!isCsd && inSize > 0) {
        comp_record_pending(self, inPts, inIdx, inCust);
    }

    SvboxAvReqHdr req{};
    req.magic = SVBOX_AVCODEC_MAGIC;
    req.cmd = SVBOX_AVCMD_DECODE;
    req.payload_len = inSize;
    req.pts_us = inPts;
    if (isCsd) req.flags |= SVBOX_AVFLAG_CSD;
    if (isEos) req.flags |= SVBOX_AVFLAG_EOS;
    req.arg0 = isCsd ? 0u : (isEos ? 200u : 2u); // wait_ms

    bool ioOk = sock_write_all(self->sockFd, &req, sizeof(req));
    if (ioOk && inSize > 0) {
        ioOk = sock_write_all(self->sockFd, inData, inSize);
    }
    releaseInView();

    SvboxAvRespHdr resp{};
    SvboxAvFrameDesc frames[SVBOX_AVCODEC_MAX_BATCH];
    if (ioOk) ioOk = sock_read_all(self->sockFd, &resp, sizeof(resp));
    if (ioOk && resp.frame_count > 0 && resp.frame_count <= SVBOX_AVCODEC_MAX_BATCH) {
        ioOk = sock_read_all(self->sockFd, frames, resp.frame_count * sizeof(SvboxAvFrameDesc));
    }
    if (!ioOk || resp.magic != SVBOX_AVCODEC_MAGIC || resp.status != 0) {
        self->signalledError = true;
        c2work_result(work) = C2_CORRUPTED;
        c2work_processed(work) = 1u;
        return;
    }

    bool curDone = false;
    bool sawEos = false;
    if (resp.frame_count > 0) {
        comp_deliver_frames(self, isCsd ? nullptr : work, pool, frames, resp.frame_count, &curDone, &sawEos);
    }

    if (isCsd) {
        comp_fill_empty_work(work, 0u);
        return;
    }

    if (isEos) {
        // Drain remaining buffered B-frames until EOS marker
        for (int tries = 0; tries < 20 && !sawEos; ++tries) {
            SvboxAvReqHdr preq{};
            preq.magic = SVBOX_AVCODEC_MAGIC;
            preq.cmd = SVBOX_AVCMD_POLL;
            preq.arg0 = 30u;
            SvboxAvRespHdr presp{};
            if (!sock_write_all(self->sockFd, &preq, sizeof(preq)) ||
                !sock_read_all(self->sockFd, &presp, sizeof(presp))) break;
            if (presp.frame_count > 0 && presp.frame_count <= SVBOX_AVCODEC_MAX_BATCH) {
                if (!sock_read_all(self->sockFd, frames, presp.frame_count * sizeof(SvboxAvFrameDesc))) break;
                comp_deliver_frames(self, work, pool, frames, presp.frame_count, &curDone, &sawEos);
            } else {
                break;
            }
        }
        if (!curDone) {
            comp_fill_empty_work(work, C2_FLAG_END_OF_STREAM);
        } else {
            uint8_t* w2 = c2work_front_worklet(work);
            if (w2) c2worklet_out_flags(w2) |= C2_FLAG_END_OF_STREAM;
        }
    }
}

static c2_status_t comp_drain(SvboxHwC2Component* self, uint32_t /*drainMode*/,
                              const LibcxxSharedPtr<void>& pool) {
    if (!self->opened || self->sockFd < 0) return C2_OK;
    SvboxAvFrameDesc frames[SVBOX_AVCODEC_MAX_BATCH];
    for (int tries = 0; tries < 10; ++tries) {
        SvboxAvReqHdr preq{};
        preq.magic = SVBOX_AVCODEC_MAGIC;
        preq.cmd = SVBOX_AVCMD_POLL;
        preq.arg0 = 20u;
        SvboxAvRespHdr presp{};
        if (!sock_write_all(self->sockFd, &preq, sizeof(preq)) ||
            !sock_read_all(self->sockFd, &presp, sizeof(presp))) break;
        if (presp.frame_count == 0 || presp.frame_count > SVBOX_AVCODEC_MAX_BATCH) break;
        if (!sock_read_all(self->sockFd, frames, presp.frame_count * sizeof(SvboxAvFrameDesc))) break;
        bool dummyDone = false, sawEos = false;
        comp_deliver_frames(self, nullptr, pool, frames, presp.frame_count, &dummyDone, &sawEos);
        if (sawEos) break;
    }
    return C2_OK;
}

static void comp_dtor(SvboxHwC2Component* self) {
    comp_close_ipc(self);
    sp_dec_shared(self->intf.cntrl);
    self->intf = {nullptr, nullptr};
    g_c2.simple_dtor(self);
}
static void comp_dtor_del(SvboxHwC2Component* self) {
    comp_dtor(self);
    g_op_del(self);
}

static void* g_comp_vtable[19];

static void init_comp_vtable() {
    for (int i = 0; i < 10; ++i) g_comp_vtable[i] = g_c2.simple_vslots[i];
    g_comp_vtable[10] = reinterpret_cast<void*>(&comp_dtor);
    g_comp_vtable[11] = reinterpret_cast<void*>(&comp_dtor_del);
    g_comp_vtable[12] = reinterpret_cast<void*>(&comp_onInit);
    g_comp_vtable[13] = reinterpret_cast<void*>(&comp_onStop);
    g_comp_vtable[14] = reinterpret_cast<void*>(&comp_onReset);
    g_comp_vtable[15] = reinterpret_cast<void*>(&comp_onRelease);
    g_comp_vtable[16] = reinterpret_cast<void*>(&comp_onFlush_sm);
    g_comp_vtable[17] = reinterpret_cast<void*>(&comp_process);
    g_comp_vtable[18] = reinterpret_cast<void*>(&comp_drain);
}

/* ============================================================================
 * SvboxC2Factory: C2ComponentFactory for c2.svbox.avc.decoder / hevc.decoder
 * ============================================================================ */

struct SvboxC2Factory {
    void**           vptr;
    uint32_t         codecType;
    const char*      name;
    void*            innerFactory;
    DestroyFactoryFn innerDestroy;
};

// Inline SBO std::__1::function<void(C2ComponentInterface*)> implementing std::default_delete.
// LLVM libc++ __base<void(C2ComponentInterface*)>::operator()(C2ComponentInterface*&&) passes
// a pointer to the C2ComponentInterface* in x1 (binary-verified in libcodec2_vndk.so).
struct DefaultIntfDeleterClosure {
    void** vptr;
};
static void idel_noop(DefaultIntfDeleterClosure*) {}
static void idel_destroy_dealloc(DefaultIntfDeleterClosure* c) { g_op_del(c); }
static void* idel_clone(const DefaultIntfDeleterClosure* src) {
    auto* c = static_cast<DefaultIntfDeleterClosure*>(g_op_new(sizeof(DefaultIntfDeleterClosure)));
    c->vptr = src->vptr;
    return c;
}
static void idel_clone_into(const DefaultIntfDeleterClosure* src, void* dst) {
    static_cast<DefaultIntfDeleterClosure*>(dst)->vptr = src->vptr;
}
static void idel_invoke(DefaultIntfDeleterClosure*, void** intfPtrRef) {
    if (intfPtrRef && *intfPtrRef) {
        void* p = *intfPtrRef;
        void** vt = *reinterpret_cast<void***>(p);
        reinterpret_cast<void(*)(void*)>(vt[9])(p); // virtual ~C2ComponentInterface() deleting dtor
    }
}
static void* g_idel_vtable[9] = {
    reinterpret_cast<void*>(&idel_noop),
    reinterpret_cast<void*>(&idel_destroy_dealloc),
    reinterpret_cast<void*>(&idel_clone),
    reinterpret_cast<void*>(&idel_clone_into),
    reinterpret_cast<void*>(&idel_noop),
    reinterpret_cast<void*>(&idel_destroy_dealloc),
    reinterpret_cast<void*>(&idel_invoke),
    nullptr,
    nullptr,
};

static void destroy_libcxx_fn(LibcxxFunction48* fn) {
    if (!fn || !fn->f_ptr) return;
    void* f = fn->f_ptr;
    fn->f_ptr = nullptr;
    void** vt = *reinterpret_cast<void***>(f);
    if (f == static_cast<void*>(fn->storage)) {
        reinterpret_cast<void(*)(void*)>(vt[4])(f);
    } else {
        reinterpret_cast<void(*)(void*)>(vt[5])(f);
    }
}

static LibcxxSharedPtr<void> factory_make_renamed_intf(SvboxC2Factory* self, uint32_t id) {
    LibcxxSharedPtr<void> innerIntf{nullptr, nullptr};
    LibcxxFunction48 delFunc{};
    auto* inlineDel = reinterpret_cast<DefaultIntfDeleterClosure*>(delFunc.storage);
    inlineDel->vptr = g_idel_vtable;
    delFunc.f_ptr = inlineDel;

    void** fvt = *reinterpret_cast<void***>(self->innerFactory);
    using CreateIntfFn = c2_status_t (*)(void*, uint32_t, LibcxxSharedPtr<void>*, LibcxxFunction48*);
    c2_status_t err = reinterpret_cast<CreateIntfFn>(fvt[1])(self->innerFactory, id, &innerIntf, &delFunc);
    destroy_libcxx_fn(&delFunc);
    if (err != C2_OK || !innerIntf.ptr) return LibcxxSharedPtr<void>{nullptr, nullptr};

    auto* ren = static_cast<RenamingC2Interface*>(g_op_new(sizeof(RenamingC2Interface)));
    ren->vptr = g_ren_intf_vtable;
    ren->inner = innerIntf; // transfers ownership
    ren->customName = self->name;
    return make_android_shared<void>(ren, reinterpret_cast<void(*)(void*)>(&ren_dtor_del));
}

static c2_status_t factory_createComponent(SvboxC2Factory* self, uint32_t id,
                                           LibcxxSharedPtr<void>* outComp, LibcxxFunction48* /*deleter*/) {
    if (!outComp) return C2_BAD_VALUE;
    LibcxxSharedPtr<void> intf = factory_make_renamed_intf(self, id);
    if (!intf.ptr) return C2_NO_MEMORY;

    auto* comp = static_cast<SvboxHwC2Component*>(g_op_new(sizeof(SvboxHwC2Component)));
    mem_zero(comp, sizeof(SvboxHwC2Component));
    g_c2.simple_ctor(comp, intf);
    *reinterpret_cast<void***>(comp) = g_comp_vtable;
    comp->intf = intf;
    sp_inc_shared(comp->intf.cntrl);
    comp->codecType = self->codecType;
    comp->sockFd = -1;
    comp->shmFd = -1;
    comp->width = 1280u;
    comp->height = 720u;

    sp_dec_shared(intf.cntrl);
    sp_dec_shared(outComp->cntrl);
    LibcxxSharedPtr<void> sp = make_android_shared<void>(comp, reinterpret_cast<void(*)(void*)>(&comp_dtor_del));
    // Initialize std::enable_shared_from_this<SimpleC2Component>::__weak_this_
    // Binary-verified in libcodec2_soft_common.so (SimpleC2Component::setListener_vb):
    //   +8  = __weak_this_.__ptr_
    //   +16 = __weak_this_.__cntrl_ (with +1 weak ref on SvSharedCtrl::weak_owners @ +16)
    if (sp.cntrl) {
        auto* ctrl = static_cast<SvSharedCtrl*>(sp.cntrl);
        __atomic_fetch_add(&ctrl->weak_owners, 1LL, __ATOMIC_RELAXED);
        *reinterpret_cast<void**>(comp->simpleBase + 8) = comp;
        *reinterpret_cast<void**>(comp->simpleBase + 16) = sp.cntrl;
    }
    *outComp = sp;
    return C2_OK;
}

static c2_status_t factory_createInterface(SvboxC2Factory* self, uint32_t id,
                                           LibcxxSharedPtr<void>* outIntf, LibcxxFunction48* /*deleter*/) {
    if (!outIntf) return C2_BAD_VALUE;
    LibcxxSharedPtr<void> intf = factory_make_renamed_intf(self, id);
    if (!intf.ptr) return C2_NO_MEMORY;
    sp_dec_shared(outIntf->cntrl);
    *outIntf = intf;
    return C2_OK;
}

static void factory_dtor(SvboxC2Factory* self) {
    if (self->innerFactory && self->innerDestroy) {
        self->innerDestroy(self->innerFactory);
        self->innerFactory = nullptr;
    }
}
static void factory_dtor_del(SvboxC2Factory* self) {
    factory_dtor(self);
    g_op_del(self);
}

static void* g_factory_vtable[4] = {
    reinterpret_cast<void*>(&factory_createComponent),
    reinterpret_cast<void*>(&factory_createInterface),
    reinterpret_cast<void*>(&factory_dtor),
    reinterpret_cast<void*>(&factory_dtor_del),
};

static void* create_avc_factory() {
    void* inner = g_c2.soft_avc_create();
    if (!inner) return nullptr;
    auto* f = static_cast<SvboxC2Factory*>(g_op_new(sizeof(SvboxC2Factory)));
    f->vptr = g_factory_vtable;
    f->codecType = SVBOX_CODEC_AVC;
    f->name = "c2.svbox.avc.decoder";
    f->innerFactory = inner;
    f->innerDestroy = g_c2.soft_avc_destroy;
    return f;
}

static void* create_hevc_factory() {
    void* inner = g_c2.soft_hevc_create();
    if (!inner) return nullptr;
    auto* f = static_cast<SvboxC2Factory*>(g_op_new(sizeof(SvboxC2Factory)));
    f->vptr = g_factory_vtable;
    f->codecType = SVBOX_CODEC_HEVC;
    f->name = "c2.svbox.hevc.decoder";
    f->innerFactory = inner;
    f->innerDestroy = g_c2.soft_hevc_destroy;
    return f;
}

static void destroy_svbox_factory(void* p) {
    if (p) factory_dtor_del(static_cast<SvboxC2Factory*>(p));
}

/* ============================================================================
 * Service Entrypoint: register android.hardware.media.c2@1.2::IComponentStore/default
 * ============================================================================ */

struct StoreTuple {
    LibcxxString     name;
    CreateFactoryFn  createFn;
    DestroyFactoryFn destroyFn;
};
static_assert(sizeof(StoreTuple) == 40, "StoreTuple size");

static void* must_dlopen(const char* name) {
    void* h = dlopen(name, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        log_str("[svbox-codec2] dlopen failed: ");
        log_str(name);
        log_str(" err=");
        log_str(dlerror());
        log_str("\n");
        sys6(NR_exit_group, 1, 0, 0, 0, 0, 0);
    }
    return h;
}

template <typename T>
static T must_dlsym(void* lib, const char* sym) {
    void* p = dlsym(lib, sym);
    if (!p) {
        log_str("[svbox-codec2] dlsym missing: ");
        log_str(sym);
        log_str("\n");
        sys6(NR_exit_group, 2, 0, 0, 0, 0, 0);
    }
    return reinterpret_cast<T>(p);
}

extern "C" __attribute__((noreturn)) void _start() {
    log_str("[svbox-codec2] starting Android 14 Hardware Codec2 HAL -> HarmonyOS AVCodec\n");

    void* libcxx  = must_dlopen("libc++.so");
    void* libhidl = must_dlopen("libhidlbase.so");
    void* libutil = must_dlopen("libutils.so");
    void* libvndk = must_dlopen("libcodec2_vndk.so");
    void* libcomm = must_dlopen("libcodec2_soft_common.so");
    void* libh12  = must_dlopen("libcodec2_hidl@1.2.so");
    void* libc212 = must_dlopen("android.hardware.media.c2@1.2.so");
    void* libavc  = must_dlopen("libcodec2_soft_avcdec.so");
    void* libhevc = must_dlopen("libcodec2_soft_hevcdec.so");

    g_op_new       = must_dlsym<OpNewFn>(libcxx, "_Znwm");
    g_op_del       = must_dlsym<OpDelFn>(libcxx, "_ZdlPv");
    g_release_weak = must_dlsym<ReleaseWeakFn>(libcxx, "_ZNSt3__119__shared_weak_count14__release_weakEv");

    g_c2.simple_ctor        = must_dlsym<SimpleC2CtorFn>(libcomm, "_ZN7android17SimpleC2ComponentC2ERKNSt3__110shared_ptrI20C2ComponentInterfaceEE");
    g_c2.simple_dtor        = must_dlsym<SimpleC2DtorFn>(libcomm, "_ZN7android17SimpleC2ComponentD2Ev");
    g_c2.create_graphic_buf = must_dlsym<CreateGraphBufFn>(libcomm, "_ZN7android17SimpleC2Component19createGraphicBufferERKNSt3__110shared_ptrI14C2GraphicBlockEERK6C2Rect");
    g_c2.simple_finish      = must_dlsym<SimpleFinishFn>(libcomm, "_ZN7android17SimpleC2Component6finishEmNSt3__18functionIFvRKNS1_10unique_ptrI6C2WorkNS1_14default_deleteIS4_EEEEEEE");

    g_c2.simple_vslots[0] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component14setListener_vbERKNSt3__110shared_ptrIN11C2Component8ListenerEEE13c2_blocking_t");
    g_c2.simple_vslots[1] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component8queue_nbEPNSt3__14listINS1_10unique_ptrI6C2WorkNS1_14default_deleteIS4_EEEENS1_9allocatorIS7_EEEE");
    g_c2.simple_vslots[2] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component11announce_nbERKNSt3__16vectorI13C2WorkOutlineNS1_9allocatorIS3_EEEE");
    g_c2.simple_vslots[3] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component8flush_smEN11C2Component12flush_mode_tEPNSt3__14listINS3_10unique_ptrI6C2WorkNS3_14default_deleteIS6_EEEENS3_9allocatorIS9_EEEE");
    g_c2.simple_vslots[4] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component8drain_nbEN11C2Component12drain_mode_tE");
    g_c2.simple_vslots[5] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component5startEv");
    g_c2.simple_vslots[6] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component4stopEv");
    g_c2.simple_vslots[7] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component5resetEv");
    g_c2.simple_vslots[8] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component7releaseEv");
    g_c2.simple_vslots[9] = must_dlsym<void*>(libcomm, "_ZN7android17SimpleC2Component4intfEv");
    init_comp_vtable();

    g_c2.buf_data       = must_dlsym<BufDataFn>(libvndk, "_ZNK8C2Buffer4dataEv");
    g_c2.linear_blocks  = must_dlsym<LinearBlocksFn>(libvndk, "_ZNK12C2BufferData12linearBlocksEv");
    g_c2.linear_map     = must_dlsym<LinearMapFn>(libvndk, "_ZNK18C2ConstLinearBlock3mapEv");
    g_c2.read_data      = must_dlsym<ReadViewDataFn>(libvndk, "_ZNK10C2ReadView4dataEv");
    g_c2.read_err       = must_dlsym<ReadViewErrFn>(libvndk, "_ZNK10C2ReadView5errorEv");
    g_c2.graphic_map    = must_dlsym<GraphicMapFn>(libvndk, "_ZN14C2GraphicBlock3mapEv");
    g_c2.graphic_data   = must_dlsym<GraphicDataFn>(libvndk, "_ZN13C2GraphicView4dataEv");
    g_c2.graphic_err    = must_dlsym<GraphicErrFn>(libvndk, "_ZNK13C2GraphicView5errorEv");
    g_c2.graphic_layout = must_dlsym<GraphicLayoutFn>(libvndk, "_ZNK13C2GraphicView6layoutEv");

    g_c2.soft_avc_create   = must_dlsym<CreateFactoryFn>(libavc, "CreateCodec2Factory");
    g_c2.soft_avc_destroy  = must_dlsym<DestroyFactoryFn>(libavc, "DestroyCodec2Factory");
    g_c2.soft_hevc_create  = must_dlsym<CreateFactoryFn>(libhevc, "CreateCodec2Factory");
    g_c2.soft_hevc_destroy = must_dlsym<DestroyFactoryFn>(libhevc, "DestroyCodec2Factory");

    using ConfigureFn = void (*)(size_t, bool);
    using JoinFn      = void (*)();
    using GetTestStoreFn = SretSharedPtr<void> (*)(LibcxxVector<StoreTuple>*);
    using HidlStoreCtorFn = void (*)(void*, const LibcxxSharedPtr<void>&);
    using IncStrongFn = void (*)(const void*, const void*);
    using RegServiceFn = int32_t (*)(void*, const LibcxxString&);

    auto configure   = must_dlsym<ConfigureFn>(libhidl, "_ZN7android8hardware22configureRpcThreadpoolEmb");
    auto joinPool    = must_dlsym<JoinFn>(libhidl, "_ZN7android8hardware17joinRpcThreadpoolEv");
    auto incStrong   = must_dlsym<IncStrongFn>(libutil, "_ZNK7android7RefBase9incStrongEPKv");
    auto getStore    = must_dlsym<GetTestStoreFn>(libvndk, "_ZN7android21GetTestComponentStoreENSt3__16vectorINS0_5tupleIJNS0_12basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEEPFP18C2ComponentFactoryvEPFvSA_EEEENS6_ISF_EEEE");
    auto hidlCtor    = must_dlsym<HidlStoreCtorFn>(libh12, "_ZN7android8hardware5media2c24V1_25utils14ComponentStoreC1ERKNSt3__110shared_ptrI16C2ComponentStoreEE");
    auto regAsSvc    = must_dlsym<RegServiceFn>(libc212, "_ZN7android8hardware5media2c24V1_215IComponentStore17registerAsServiceERKNSt3__112basic_stringIcNS5_11char_traitsIcEENS5_9allocatorIcEEEE");

    configure(16, true);

    auto* tuples = static_cast<StoreTuple*>(g_op_new(2 * sizeof(StoreTuple)));
    tuples[0].name = make_android_string("c2.svbox.avc.decoder");
    tuples[0].createFn = &create_avc_factory;
    tuples[0].destroyFn = &destroy_svbox_factory;
    tuples[1].name = make_android_string("c2.svbox.hevc.decoder");
    tuples[1].createFn = &create_hevc_factory;
    tuples[1].destroyFn = &destroy_svbox_factory;

    LibcxxVector<StoreTuple> vec{tuples, tuples + 2, tuples + 2};
    SretSharedPtr<void> c2StoreRet = getStore(&vec);
    LibcxxSharedPtr<void> c2Store = c2StoreRet.raw();
    if (!c2Store.ptr) {
        log_str("[svbox-codec2] GetTestComponentStore returned null!\n");
        sys6(NR_exit_group, 3, 0, 0, 0, 0, 0);
    }

    // sizeof(android::hardware::media::c2::V1_2::utils::ComponentStore) == 264 (binary-verified!)
    void* hidlStore = g_op_new(264);
    mem_zero(hidlStore, 264);
    hidlCtor(hidlStore, c2Store);

    // Hold a strong RefBase reference (exact vbase offset at [vptr - 24])
    int64_t* vptr = *reinterpret_cast<int64_t**>(hidlStore);
    int64_t vbaseOff = vptr[-3];
    incStrong(static_cast<uint8_t*>(hidlStore) + vbaseOff, &hidlStore);

    LibcxxString svcName = make_android_string("default");
    int32_t rc = regAsSvc(hidlStore, svcName);
    log_str("[svbox-codec2] registerAsService(android.hardware.media.c2@1.2::IComponentStore/default) rc=");
    log_i64(rc);
    log_str("\n");

    joinPool();
    sys6(NR_exit_group, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
