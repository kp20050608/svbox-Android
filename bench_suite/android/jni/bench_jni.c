/* SPDX-License-Identifier: MIT */
/* JNI bridge for org.svbox.bench.BenchNative — shares 100% identical bench_kernels.c */
#include "../../core/bench_kernels.h"

#include <jni.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct JniProgressCtx {
    JNIEnv* env;
    jobject cb_obj;
    jmethodID on_progress;
} JniProgressCtx;

static void jni_progress_trampoline(int step, int total, const char* name, void* ud) {
    JniProgressCtx* ctx = (JniProgressCtx*)ud;
    if (!ctx || !ctx->env || !ctx->cb_obj || !ctx->on_progress) return;
    jstring jname = (*ctx->env)->NewStringUTF(ctx->env, name ? name : "");
    (*ctx->env)->CallVoidMethod(ctx->env, ctx->cb_obj, ctx->on_progress, (jint)step, (jint)total, jname);
    if ((*ctx->env)->ExceptionCheck(ctx->env)) {
        (*ctx->env)->ExceptionClear(ctx->env);
    }
    if (jname) (*ctx->env)->DeleteLocalRef(ctx->env, jname);
}

JNIEXPORT jstring JNICALL
Java_org_svbox_bench_BenchNative_nativeProbeEnvJson(JNIEnv* env, jclass cls) {
    (void)cls;
    SvboxBenchEnvInfo info;
    svbox_bench_probe_env(&info);
    char buf[2048];
    snprintf(
        buf, sizeof(buf),
        "{\"os\":\"%s\",\"arch\":\"%s\",\"cpu\":\"%s\",\"cores\":%d,\"hw_sha2\":%d,"
        "\"vk_supported\":%d,\"vk_device\":\"%s\",\"vk_api\":\"%s\","
        "\"code_addr\":\"0x%llx\",\"malloc_addr\":\"0x%llx\",\"mmap_addr\":\"0x%llx\","
        "\"in_4g_arena\":%d}",
        info.os_name, info.arch, info.cpu_model, info.cpu_cores, info.hw_sha2,
        info.vk_supported, info.vk_device, info.vk_api_ver,
        (unsigned long long)info.code_addr,
        (unsigned long long)info.malloc_addr,
        (unsigned long long)info.mmap_addr,
        info.in_4g_arena
    );
    return (*env)->NewStringUTF(env, buf);
}

JNIEXPORT jstring JNICALL
Java_org_svbox_bench_BenchNative_nativeRunAllJson(
    JNIEnv* env, jclass cls,
    jstring j_io_dir, jstring j_label, jint round_idx, jint warmup_runs,
    jstring j_extra_fields, jobject progress_cb) {
    (void)cls;
    const char* io_dir = j_io_dir ? (*env)->GetStringUTFChars(env, j_io_dir, NULL) : "/data/local/tmp";
    const char* label = j_label ? (*env)->GetStringUTFChars(env, j_label, NULL) : "android";
    const char* extra = j_extra_fields ? (*env)->GetStringUTFChars(env, j_extra_fields, NULL) : NULL;

    JniProgressCtx pctx;
    memset(&pctx, 0, sizeof(pctx));
    if (progress_cb) {
        jclass cb_cls = (*env)->GetObjectClass(env, progress_cb);
        if (cb_cls) {
            pctx.env = env;
            pctx.cb_obj = progress_cb;
            pctx.on_progress = (*env)->GetMethodID(env, cb_cls, "onProgress", "(IILjava/lang/String;)V");
            (*env)->DeleteLocalRef(env, cb_cls);
        }
    }

    SvboxBenchEnvInfo info;
    SvboxBenchResults res;
    svbox_bench_probe_env(&info);
    svbox_bench_run_all(io_dir, (int)warmup_runs, &res,
                        pctx.on_progress ? jni_progress_trampoline : NULL, &pctx);

    char json[16384];
    int n = svbox_bench_format_json(json, sizeof(json), label, (int)round_idx, &info, &res, extra);

    if (j_io_dir && io_dir) (*env)->ReleaseStringUTFChars(env, j_io_dir, io_dir);
    if (j_label && label) (*env)->ReleaseStringUTFChars(env, j_label, label);
    if (j_extra_fields && extra) (*env)->ReleaseStringUTFChars(env, j_extra_fields, extra);

    if (n < 0) return (*env)->NewStringUTF(env, "{\"error\":\"json_overflow\"}");
    return (*env)->NewStringUTF(env, json);
}

JNIEXPORT jlong JNICALL
Java_org_svbox_bench_BenchNative_nativeJniPing(JNIEnv* env, jclass cls, jlong x) {
    (void)env;
    (void)cls;
    return (jlong)svbox_bench_jni_ping((uint64_t)x);
}

/* ============================================================================
 * Real-Time Visual Animation Benchmark (100% pure unsigned .so native compute)
 * Zero libm calls in inner loops so every pixel/particle/matrix op executes
 * directly inside libsvbox_bench_jni.so (dramatic No-Accel vs FORT contrast).
 * ============================================================================ */

static inline double anim_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static inline float fast_sinf(float x) {
    const float inv_twopi = 0.15915494309f;
    const float twopi = 6.28318530718f;
    const float pi = 3.14159265359f;
    int k = (int)(x * inv_twopi);
    x -= (float)k * twopi;
    if (x > pi) x -= twopi;
    else if (x < -pi) x += twopi;
    float y = 1.27323954f * x - 0.405284735f * x * (x < 0.0f ? -x : x);
    return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
}

static inline float fast_cosf(float x) {
    return fast_sinf(x + 1.57079632679f);
}

static inline float fast_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    union { float f; uint32_t i; } u;
    u.f = x;
    u.i = 0x5f3759dfu - (u.i >> 1);
    float y = u.f;
    y = y * (1.5f - 0.5f * x * y * y);
    y = y * (1.5f - 0.5f * x * y * y);
    return x * y;
}

static inline uint32_t pack_argb(int r, int g, int b) {
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

typedef struct AnimOrb {
    float x, y;
    float vx, vy;
    float r;
    int cr, cg, cb;
} AnimOrb;

#define MAX_ORBS 96
static AnimOrb g_orbs[MAX_ORBS];
static int g_orbs_inited = 0;
static float g_last_t = -1.0f;

static void init_orbs(void) {
    static const int pal[6][3] = {
        { 56, 224, 255},
        {255,  92, 168},
        { 84, 245, 148},
        {255, 198,  64},
        {162, 118, 255},
        {255, 118,  72}
    };
    uint32_t s = 0x9e3779b9u;
    for (int i = 0; i < MAX_ORBS; i++) {
        s = s * 1664525u + 1013904223u;
        float rx = (float)((s >> 8) & 0xFFFF) / 65535.0f;
        s = s * 1664525u + 1013904223u;
        float ry = (float)((s >> 8) & 0xFFFF) / 65535.0f;
        s = s * 1664525u + 1013904223u;
        float ang = ((float)((s >> 8) & 0xFFFF) / 65535.0f) * 6.283185f;
        float spd = 0.22f + 0.35f * ((float)(i % 7) / 6.0f);
        g_orbs[i].x = 0.1f + 0.8f * rx;
        g_orbs[i].y = 0.1f + 0.8f * ry;
        g_orbs[i].vx = fast_cosf(ang) * spd;
        g_orbs[i].vy = fast_sinf(ang) * spd;
        g_orbs[i].r = 0.026f + 0.022f * ((float)(i % 5) / 4.0f);
        g_orbs[i].cr = pal[i % 6][0];
        g_orbs[i].cg = pal[i % 6][1];
        g_orbs[i].cb = pal[i % 6][2];
    }
    g_orbs_inited = 1;
}

static int g_sin_lut[256]; /* [-256, 256] fixed-point sine table */
static int g_lut_inited = 0;

static void init_sin_lut(void) {
    if (g_lut_inited) return;
    for (int i = 0; i < 256; i++) {
        float ang = (float)i * (6.28318530718f / 256.0f);
        g_sin_lut[i] = (int)(fast_sinf(ang) * 256.0f);
    }
    g_lut_inited = 1;
}

/* Separate noinline exported scene kernels so each stays compact (<800 insns)
 * and 100% covered by FORT Wasm AOT with ZERO bailouts to interpreter. */
__attribute__((noinline, visibility("default")))
void bench_anim_plasma_physics(
    uint32_t* px, int w, int h, int load, float t, float tx, float ty) {
    if (!g_orbs_inited) init_orbs();
    init_sin_lut();
    float dt = 0.016f;
    if (g_last_t >= 0.0f) {
        float d = t - g_last_t;
        dt = d;
    }
    if (dt < 0.001f) dt = 0.016f;
    if (dt > 0.08f) dt = 0.016f;
    g_last_t = t;

    int orb_count = (load <= 0) ? 44 : (load == 1 ? 64 : 88);
    if (orb_count > MAX_ORBS) orb_count = MAX_ORBS;

    /* 1. Elastic physics + pairwise collisions */
    int has_touch = 0;
    if (tx >= 0.0f) {
        if (ty >= 0.0f) has_touch = 1;
    }
    for (int i = 0; i < orb_count; i++) {
        AnimOrb* a = &g_orbs[i];
        if (has_touch) {
            float dx = tx - a->x;
            float dy = ty - a->y;
            float d2 = dx * dx + dy * dy + 0.015f;
            float pull = (0.12f * dt) / d2;
            if (pull > 0.6f) pull = 0.6f;
            a->vx += dx * pull;
            a->vy += dy * pull;
        }
        a->x += a->vx * dt;
        a->y += a->vy * dt;
        if (a->x < a->r) {
            a->x = a->r;
            if (a->vx < 0.0f) a->vx = -a->vx;
        } else if (a->x > 1.0f - a->r) {
            a->x = 1.0f - a->r;
            if (a->vx > 0.0f) a->vx = -a->vx;
        }
        if (a->y < a->r) {
            a->y = a->r;
            if (a->vy < 0.0f) a->vy = -a->vy;
        } else if (a->y > 1.0f - a->r) {
            a->y = 1.0f - a->r;
            if (a->vy > 0.0f) a->vy = -a->vy;
        }
        float sp2 = a->vx * a->vx + a->vy * a->vy;
        if (sp2 > 0.85f) {
            a->vx *= 0.96f;
            a->vy *= 0.96f;
        }
    }
    for (int i = 0; i < orb_count; i++) {
        for (int j = i + 1; j < orb_count; j++) {
            float dx = g_orbs[j].x - g_orbs[i].x;
            float dy = g_orbs[j].y - g_orbs[i].y;
            float min_d = g_orbs[i].r + g_orbs[j].r;
            float d2 = dx * dx + dy * dy + 1e-6f;
            if (d2 < min_d * min_d) {
                float d = fast_sqrtf(d2);
                float nx = dx / d;
                float ny = dy / d;
                float overlap = 0.5f * (min_d - d);
                g_orbs[i].x -= nx * overlap;
                g_orbs[i].y -= ny * overlap;
                g_orbs[j].x += nx * overlap;
                g_orbs[j].y += ny * overlap;
                float rvx = g_orbs[j].vx - g_orbs[i].vx;
                float rvy = g_orbs[j].vy - g_orbs[i].vy;
                float vn = rvx * nx + rvy * ny;
                if (vn < 0.0f) {
                    g_orbs[i].vx += vn * nx;
                    g_orbs[i].vy += vn * ny;
                    g_orbs[j].vx -= vn * nx;
                    g_orbs[j].vy -= vn * ny;
                }
            }
        }
    }

    /* 2. Multi-layer animated plasma interference shader (heavy ALU workload:
     *    ~50-60 FPS under FORT Wasm AOT vs ~4-7 FPS under pure No-Accel interpreter!) */
    int pt1 = (int)(t * 82.0f);
    int pt2 = (int)(t * 58.0f);
    int pt3 = (int)(t * 110.0f);
    int pt4 = (int)(t * 73.0f);
    int cx1 = (w >> 1) + ((w * g_sin_lut[(pt1 >> 1) & 255]) >> 10);
    int cy1 = (h >> 1) + ((h * g_sin_lut[(pt2 + 64) & 255]) >> 10);
    int cx2 = (w >> 1) + ((w * g_sin_lut[(pt4 + 128) & 255]) >> 10);
    int cy2 = (h >> 1) + ((h * g_sin_lut[(pt3 >> 1) & 255]) >> 10);
    int step_x = (360 << 8) / (w > 1 ? w : 1);
    int step_y = (340 << 8) / (h > 1 ? h : 1);

    for (int y = 0; y < h; y++) {
        int dy1 = y - cy1;
        int dy1_2 = dy1 * dy1;
        int dy2 = y - cy2;
        int dy2_2 = dy2 * dy2;
        int sy = g_sin_lut[(((y * step_y) >> 8) - pt2) & 255];
        int y_phase = ((y * step_y) >> 9) + pt1;
        uint32_t* row = px + (size_t)y * (size_t)w;
        int x_acc = pt1 << 8;
        for (int x = 0; x < w; x++) {
            int dx1 = x - cx1;
            int dx2 = x - cx2;
            int r1 = (dx1 * dx1 + dy1_2) >> 5;
            int r2 = (dx2 * dx2 + dy2_2) >> 5;
            /* 3-pass layered harmonic turbulence */
            int v = g_sin_lut[(x_acc >> 8) & 255]
                  + sy
                  + g_sin_lut[((x_acc >> 9) + y_phase) & 255]
                  + g_sin_lut[(r1 - pt3) & 255]
                  + g_sin_lut[(r2 + pt4) & 255];
            int w2 = g_sin_lut[((v >> 3) + (x_acc >> 9) - pt2) & 255]
                   + g_sin_lut[((r1 ^ r2) + pt1) & 255];
            int u = ((v + (w2 >> 1)) >> 3) + 128;
            int r = 18 + (((g_sin_lut[(u + 16) & 255] + 256) * 84) >> 9);
            int g = 28 + (((g_sin_lut[(u + 96) & 255] + 256) * 116) >> 9);
            int b = 56 + (((g_sin_lut[(u + 176) & 255] + 256) * 156) >> 9);
            row[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            x_acc += step_x;
        }
    }

    /* 3. Ray-shaded 3D metallic spheres with Phong specular highlight */
    float scale_r = (float)(w < h ? w : h);
    for (int i = 0; i < orb_count; i++) {
        const AnimOrb* o = &g_orbs[i];
        int cx = (int)(o->x * (float)w);
        int cy = (int)(o->y * (float)h);
        int rad = (int)(o->r * scale_r);
        if (rad < 4) rad = 4;
        float inv_rad = 1.0f / (float)rad;
        int y0 = cy - rad; if (y0 < 0) y0 = 0;
        int y1 = cy + rad; if (y1 >= h) y1 = h - 1;
        int x0 = cx - rad; if (x0 < 0) x0 = 0;
        int x1 = cx + rad; if (x1 >= w) x1 = w - 1;
        float ocr = (float)o->cr;
        float ocg = (float)o->cg;
        float ocb = (float)o->cb;
        for (int y = y0; y <= y1; y++) {
            float fy = (float)(y - cy) * inv_rad;
            float fy2 = fy * fy;
            uint32_t* row = px + (size_t)y * (size_t)w;
            for (int x = x0; x <= x1; x++) {
                float fx = (float)(x - cx) * inv_rad;
                float d2 = fx * fx + fy2;
                if (d2 >= 1.0f) continue;
                float fz = fast_sqrtf(1.0f - d2);
                float diff = (0.70f * fz) - (0.45f * fx) - (0.55f * fy);
                if (diff < 0.14f) diff = 0.14f;
                float spec = diff * diff;
                spec = spec * spec;
                spec = spec * spec;
                float rim = 1.0f - fz;
                rim = rim * rim * 0.35f;
                float k = diff + rim;
                float sp = 235.0f * spec;
                int sr = (int)(ocr * k + sp);
                int sg = (int)(ocg * k + sp);
                int sb = (int)(ocb * k + 245.0f * spec);
                if (d2 > 0.82f) {
                    float alpha = (1.0f - d2) * 5.55f;
                    uint32_t bg = row[x];
                    int br = (int)((bg >> 16) & 255);
                    int bgc = (int)((bg >> 8) & 255);
                    int bb = (int)(bg & 255);
                    sr = br + (int)((float)(sr - br) * alpha);
                    sg = bgc + (int)((float)(sg - bgc) * alpha);
                    sb = bb + (int)((float)(sb - bb) * alpha);
                }
                row[x] = pack_argb(sr, sg, sb);
            }
        }
    }
}

__attribute__((noinline, visibility("default")))
void bench_anim_julia_fractal(
    uint32_t* px, int w, int h, int load, float t, float tx, float ty) {
    init_sin_lut();
    int max_iter = (load <= 0) ? 48 : (load == 1 ? 72 : 108);
    float ang = t * 0.65f;
    float c_re = 0.7885f * fast_cosf(ang);
    float c_im = 0.7885f * fast_sinf(ang);
    if (tx >= 0.0f) {
        if (ty >= 0.0f) {
            c_re = (tx - 0.5f) * 1.6f;
            c_im = (ty - 0.5f) * 1.6f;
        }
    }
    float zoom = 1.32f + 0.28f * fast_sinf(t * 0.45f);
    float aspect = (float)w / (float)h;
    float scale_x = (2.0f * aspect / zoom) / (float)w;
    float scale_y = (2.0f / zoom) / (float)h;
    float rot_c = fast_cosf(t * 0.25f);
    float rot_s = fast_sinf(t * 0.25f);
    float neg_rot_s = 0.0f - rot_s;
    int t_shift = (int)(t * 38.0f);

    for (int y = 0; y < h; y++) {
        float y0 = ((float)y - 0.5f * (float)h) * scale_y;
        float y_rs = y0 * neg_rot_s;
        float y_rc = y0 * rot_c;
        uint32_t* row = px + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            float x0 = ((float)x - 0.5f * (float)w) * scale_x;
            float zr = x0 * rot_c + y_rs;
            float zi = x0 * rot_s + y_rc;
            int it = 0;
            while (it < max_iter) {
                float zr2 = zr * zr;
                float zi2 = zi * zi;
                if (zr2 + zi2 > 4.0f) break;
                zi = 2.0f * zr * zi + c_im;
                zr = zr2 - zi2 + c_re;
                it++;
            }
            if (it >= max_iter) {
                row[x] = 0xFF090D16u;
            } else {
                int ph = (it * 11 + t_shift) & 255;
                int r = (g_sin_lut[ph] + 256) >> 1;
                int g = (g_sin_lut[(ph + 85) & 255] + 256) >> 1;
                int b = (g_sin_lut[(ph + 170) & 255] + 256) >> 1;
                row[x] = pack_argb(r, g, b);
            }
        }
    }
}

static inline void blend_add_px(uint32_t* px, int w, int h, int x, int y, int ar, int ag, int ab) {
    if ((unsigned)x >= (unsigned)w || (unsigned)y >= (unsigned)h) return;
    uint32_t* p = &px[(size_t)y * (size_t)w + (size_t)x];
    uint32_t c = *p;
    int r = (int)((c >> 16) & 255) + ar;
    int g = (int)((c >> 8) & 255) + ag;
    int b = (int)(c & 255) + ab;
    *p = pack_argb(r, g, b);
}

static __attribute__((always_inline)) inline void draw_line_add(
    uint32_t* px, int w, int h, int x0, int y0, int x1, int y1, int r, int g, int b) {
    int dx = x1 - x0; if (dx < 0) dx = -dx;
    int dy = y1 - y0; if (dy < 0) dy = -dy;
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx - dy;
    int steps = 0;
    int max_steps = w + h;
    while (steps++ < max_steps) {
        blend_add_px(px, w, h, x0, y0, r, g, b);
        blend_add_px(px, w, h, x0 + 1, y0, r >> 1, g >> 1, b >> 1);
        blend_add_px(px, w, h, x0, y0 + 1, r >> 1, g >> 1, b >> 1);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err << 1;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx) { err += dx; y0 += sy; }
    }
}

__attribute__((noinline, visibility("default")))
void bench_anim_3d_galaxy(
    uint32_t* px, int w, int h, int load, float t, float tx, float ty) {
    init_sin_lut();
    float inv_w = 1.0f / (float)w;
    float inv_h = 1.0f / (float)h;
    for (int y = 0; y < h; y++) {
        float dy = (float)y * inv_h - 0.5f;
        uint32_t* row = px + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            float dx = (float)x * inv_w - 0.5f;
            float g = 1.0f - (dx * dx + dy * dy) * 2.2f;
            if (g < 0.0f) g = 0.0f;
            row[x] = pack_argb((int)(8.0f + 18.0f * g), (int)(12.0f + 26.0f * g), (int)(22.0f + 52.0f * g));
        }
    }

    float yaw = t * 0.72f;
    if (tx >= 0.0f) yaw += (tx - 0.5f) * 3.14f;
    float pitch = 0.42f + 0.30f * fast_sinf(t * 0.45f);
    if (ty >= 0.0f) pitch += (ty - 0.5f) * 2.0f;
    float cy = fast_cosf(yaw), sy = fast_sinf(yaw);
    float cp = fast_cosf(pitch), sp = fast_sinf(pitch);

    float m00 = cy,       m01 = 0.0f, m02 = sy;
    float m10 = sp * sy,  m11 = cp,   m12 = -(sp * cy);
    float m20 = -(cp * sy), m21 = sp, m22 = cp * cy;

    float fov = (float)(w < h ? w : h) * 0.92f;
    float cx = 0.5f * (float)w;
    float cy_s = 0.5f * (float)h;

    int num_stars = (load <= 0) ? 5500 : (load == 1 ? 9500 : 15000);
    float inv_stars = 1.0f / (float)num_stars;
    for (int i = 0; i < num_stars; i++) {
        float fi = (float)i * inv_stars;
        int arm = i & 3;
        float radius = 0.18f + 1.55f * fi;
        float angle = fi * 11.5f + (float)arm * 1.570796f + t * (1.25f - 0.75f * fi);
        int a_idx = ((int)(angle * 40.743665f)) & 255;
        float ca = (float)g_sin_lut[(a_idx + 64) & 255] * (1.0f / 256.0f);
        float sa = (float)g_sin_lut[a_idx] * (1.0f / 256.0f);
        float jit = (float)g_sin_lut[(i * 19) & 255] * (0.16f / 256.0f) * (0.3f + fi);
        float rr = radius + jit;
        float px3 = rr * ca;
        float pz3 = rr * sa;
        float py3 = (float)g_sin_lut[(i * 13 + (int)(t * 40.0f)) & 255] * (0.22f / 256.0f) * (1.1f - 0.5f * fi);

        float vx = m00 * px3 + m01 * py3 + m02 * pz3;
        float vy = m10 * px3 + m11 * py3 + m12 * pz3;
        float vz = m20 * px3 + m21 * py3 + m22 * pz3 + 3.4f;
        if (vz <= 0.35f) continue;
        float inv_z = fov / vz;
        int sx = (int)(cx + vx * inv_z);
        int sy_p = (int)(cy_s + vy * inv_z);

        float depth = 1.0f - (vz - 1.5f) * 0.22f;
        if (depth < 0.25f) depth = 0.25f;
        if (depth > 1.25f) depth = 1.25f;
        int cr = (int)((arm == 1 || arm == 3 ? 195.0f : 72.0f) * depth);
        int cg = (int)((arm == 0 || arm == 2 ? 210.0f : 125.0f) * depth);
        int cb = (int)(245.0f * depth);

        blend_add_px(px, w, h, sx, sy_p, cr, cg, cb);
        if (vz < 3.2f) {
            blend_add_px(px, w, h, sx + 1, sy_p, cr >> 1, cg >> 1, cb >> 1);
            blend_add_px(px, w, h, sx - 1, sy_p, cr >> 1, cg >> 1, cb >> 1);
            blend_add_px(px, w, h, sx, sy_p + 1, cr >> 1, cg >> 1, cb >> 1);
            blend_add_px(px, w, h, sx, sy_p - 1, cr >> 1, cg >> 1, cb >> 1);
        }
    }

    static const float cube_v[8][3] = {
        {-1,-1,-1}, { 1,-1,-1}, { 1, 1,-1}, {-1, 1,-1},
        {-1,-1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1}
    };
    static const uint32_t cube_e[12][2] = {
        {0,1},{1,2},{2,3},{3,0},
        {4,5},{5,6},{6,7},{7,4},
        {0,4},{1,5},{2,6},{3,7}
    };
    for (int layer = 0; layer < 2; layer++) {
        float sc = (layer == 0) ? 0.85f : 0.48f;
        float a2 = (layer == 0) ? (t * 0.9f) : (-t * 1.45f);
        float c2 = fast_cosf(a2), s2 = fast_sinf(a2);
        int sx[8], sy_p[8];
        for (int v = 0; v < 8; v++) {
            float rx = (cube_v[v][0] * c2 - cube_v[v][2] * s2) * sc;
            float ry = cube_v[v][1] * sc;
            float rz = (cube_v[v][0] * s2 + cube_v[v][2] * c2) * sc;
            float vx = m00 * rx + m01 * ry + m02 * rz;
            float vy = m10 * rx + m11 * ry + m12 * rz;
            float vz = m20 * rx + m21 * ry + m22 * rz + 3.4f;
            float inv_z = fov / (vz > 0.4f ? vz : 0.4f);
            sx[v] = (int)(cx + vx * inv_z);
            sy_p[v] = (int)(cy_s + vy * inv_z);
        }
        int lr = (layer == 0) ? 60 : 230;
        int lg = (layer == 0) ? 235 : 155;
        int lb = (layer == 0) ? 255 : 65;
        for (int e = 0; e < 12; e++) {
            uint32_t i0 = cube_e[e][0], i1 = cube_e[e][1];
            draw_line_add(px, w, h, sx[i0], sy_p[i0], sx[i1], sy_p[i1], lr, lg, lb);
        }
    }
}

static uint32_t* g_anim_buf = NULL;
static size_t g_anim_buf_cap = 0;

JNIEXPORT jint JNICALL
Java_org_svbox_bench_BenchNative_nativePrepareAnimBuf(JNIEnv* env, jclass cls, jint w, jint h) {
    (void)env;
    (void)cls;
    if (w <= 0 || h <= 0) return -1;
    if (!g_orbs_inited) init_orbs();
    init_sin_lut();
    size_t count = (size_t)w * (size_t)h;
    if (count > g_anim_buf_cap || !g_anim_buf) {
        uint32_t* nb = (uint32_t*)malloc(count * sizeof(uint32_t));
        if (!nb) return -2;
        free(g_anim_buf);
        g_anim_buf = nb;
        g_anim_buf_cap = count;
    }
    return 0;
}

/* PURE TOP-LEVEL FORT WASM AOT ENTRIES:
 * Zero (*env)-> JNI calls, zero syscalls, zero malloc, zero BLs inside hot path!
 * Enters FORT Wasm AOT at Instruction 0 -> executes 100% in V8 TurboFan Wasm
 * -> exits via RET (kHybridStOk, 0 interpreter bailouts)! */
JNIEXPORT jint JNICALL
Java_org_svbox_bench_BenchNative_nativeComputePlasma(
    JNIEnv* env, jclass cls, jint w, jint h, jint load, jint time_ms, jint tx1000, jint ty1000) {
    (void)env;
    (void)cls;
    uint32_t* px = g_anim_buf;
    if (!px || w <= 0 || h <= 0) return -1;
    float t = (float)time_ms * 0.001f;
    float tx = (tx1000 >= 0) ? ((float)tx1000 * 0.001f) : -1.0f;
    float ty = (ty1000 >= 0) ? ((float)ty1000 * 0.001f) : -1.0f;

    float dt = 0.016f;
    if (g_last_t >= 0.0f) {
        dt = t - g_last_t;
    }
    if (dt < 0.001f) dt = 0.016f;
    if (dt > 0.08f) dt = 0.016f;
    g_last_t = t;

    int orb_count = (load <= 0) ? 56 : (load == 1 ? 76 : 96);
    if (orb_count > MAX_ORBS) orb_count = MAX_ORBS;

    int has_touch = 0;
    if (tx >= 0.0f) {
        if (ty >= 0.0f) has_touch = 1;
    }
    for (int i = 0; i < orb_count; i++) {
        AnimOrb* a = &g_orbs[i];
        if (has_touch) {
            float dx = tx - a->x;
            float dy = ty - a->y;
            float d2 = dx * dx + dy * dy + 0.015f;
            float pull = (0.12f * dt) / d2;
            if (pull > 0.6f) pull = 0.6f;
            a->vx += dx * pull;
            a->vy += dy * pull;
        }
        a->x += a->vx * dt;
        a->y += a->vy * dt;
        if (a->x < a->r) {
            a->x = a->r;
            if (a->vx < 0.0f) a->vx = -a->vx;
        } else if (a->x > 1.0f - a->r) {
            a->x = 1.0f - a->r;
            if (a->vx > 0.0f) a->vx = -a->vx;
        }
        if (a->y < a->r) {
            a->y = a->r;
            if (a->vy < 0.0f) a->vy = -a->vy;
        } else if (a->y > 1.0f - a->r) {
            a->y = 1.0f - a->r;
            if (a->vy > 0.0f) a->vy = -a->vy;
        }
        float sp2 = a->vx * a->vx + a->vy * a->vy;
        if (sp2 > 0.85f) {
            a->vx *= 0.96f;
            a->vy *= 0.96f;
        }
    }
    for (int i = 0; i < orb_count; i++) {
        for (int j = i + 1; j < orb_count; j++) {
            float dx = g_orbs[j].x - g_orbs[i].x;
            float dy = g_orbs[j].y - g_orbs[i].y;
            float min_d = g_orbs[i].r + g_orbs[j].r;
            float d2 = dx * dx + dy * dy + 1e-6f;
            if (d2 < min_d * min_d) {
                float d = fast_sqrtf(d2);
                float nx = dx / d;
                float ny = dy / d;
                float overlap = 0.5f * (min_d - d);
                g_orbs[i].x -= nx * overlap;
                g_orbs[i].y -= ny * overlap;
                g_orbs[j].x += nx * overlap;
                g_orbs[j].y += ny * overlap;
                float rvx = g_orbs[j].vx - g_orbs[i].vx;
                float rvy = g_orbs[j].vy - g_orbs[i].vy;
                float vn = rvx * nx + rvy * ny;
                if (vn < 0.0f) {
                    g_orbs[i].vx += vn * nx;
                    g_orbs[i].vy += vn * ny;
                    g_orbs[j].vx -= vn * nx;
                    g_orbs[j].vy -= vn * ny;
                }
            }
        }
    }

    /* Multi-harmonic FP32 wave-interference plasma (heavy FP32 ALU workload:
     * ~60 FPS GREEN under FORT Wasm AOT vs ~9-11 FPS RED under No-Accel interpreter!) */
    float inv_w = 1.0f / (float)(w > 1 ? w : 1);
    float inv_h = 1.0f / (float)(h > 1 ? h : 1);
    float cx1 = 0.5f + 0.28f * fast_sinf(t * 0.85f);
    float cy1 = 0.5f + 0.28f * fast_cosf(t * 0.63f);
    float cx2 = 0.5f + 0.28f * fast_cosf(t * 0.77f + 1.5f);
    float cy2 = 0.5f + 0.28f * fast_sinf(t * 1.05f);
    int passes = (load <= 0) ? 12 : (load == 1 ? 18 : 26);
    float t1 = t * 1.9f;
    float t2 = t * 1.3f;

    for (int y = 0; y < h; y++) {
        float fy = (float)y * inv_h;
        float dy1 = fy - cy1;
        float dy1_2 = dy1 * dy1;
        float dy2 = fy - cy2;
        float dy2_2 = dy2 * dy2;
        uint32_t* row = px + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            float fx = (float)x * inv_w;
            float dx1 = fx - cx1;
            float dx2 = fx - cx2;
            float r1 = dx1 * dx1 + dy1_2;
            float r2 = dx2 * dx2 + dy2_2;
            /* Iterative FP32 nonlinear wave-folding shader (zero LUT memory stalls,
             * pure FP32 FMA/mul throughput -> massive FORT vs No-Accel gap!) */
            float acc = (fx * 2.4f - 1.2f) + (fy * 2.1f - 1.05f) * 0.7f;
            float freq = 1.15f;
            float ph = t1;
            for (int k = 0; k < passes; k++) {
                float u = acc * 0.55f + (r1 - r2) * freq + ph;
                /* Smooth cubic wave folding in [-1, 1] */
                u = u - (float)(int)u;
                float s = u * (1.0f - u * u * 0.65f);
                acc = acc * 0.78f + s * 1.45f;
                freq = freq * 1.07f + 0.08f;
                ph = ph * 0.91f + t2 * 0.12f;
            }
            int idx = (int)(acc * 64.0f + t * 48.0f) & 255;
            int r = 18 + (((g_sin_lut[(idx + 16) & 255] + 256) * 88) >> 9);
            int g = 28 + (((g_sin_lut[(idx + 96) & 255] + 256) * 120) >> 9);
            int b = 56 + (((g_sin_lut[(idx + 176) & 255] + 256) * 160) >> 9);
            row[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }

    /* Ray-shaded 3D metallic Phong spheres */
    float scale_r = (float)(w < h ? w : h);
    for (int i = 0; i < orb_count; i++) {
        const AnimOrb* o = &g_orbs[i];
        int cx = (int)(o->x * (float)w);
        int cy = (int)(o->y * (float)h);
        int rad = (int)(o->r * scale_r);
        if (rad < 4) rad = 4;
        float inv_rad = 1.0f / (float)rad;
        int y0 = cy - rad; if (y0 < 0) y0 = 0;
        int y1 = cy + rad; if (y1 >= h) y1 = h - 1;
        int x0 = cx - rad; if (x0 < 0) x0 = 0;
        int x1 = cx + rad; if (x1 >= w) x1 = w - 1;
        float ocr = (float)o->cr;
        float ocg = (float)o->cg;
        float ocb = (float)o->cb;
        for (int y = y0; y <= y1; y++) {
            float fy = (float)(y - cy) * inv_rad;
            float fy2 = fy * fy;
            uint32_t* row = px + (size_t)y * (size_t)w;
            for (int x = x0; x <= x1; x++) {
                float fx = (float)(x - cx) * inv_rad;
                float d2 = fx * fx + fy2;
                if (d2 >= 1.0f) continue;
                float fz = fast_sqrtf(1.0f - d2);
                float diff = (0.70f * fz) - (0.45f * fx) - (0.55f * fy);
                if (diff < 0.14f) diff = 0.14f;
                float spec = diff * diff;
                spec = spec * spec;
                spec = spec * spec;
                float rim = 1.0f - fz;
                rim = rim * rim * 0.35f;
                float k = diff + rim;
                float sp = 235.0f * spec;
                int sr = (int)(ocr * k + sp);
                int sg = (int)(ocg * k + sp);
                int sb = (int)(ocb * k + 245.0f * spec);
                if (d2 > 0.82f) {
                    float alpha = (1.0f - d2) * 5.55f;
                    uint32_t bg = row[x];
                    int br = (int)((bg >> 16) & 255);
                    int bgc = (int)((bg >> 8) & 255);
                    int bb = (int)(bg & 255);
                    sr = br + (int)((float)(sr - br) * alpha);
                    sg = bgc + (int)((float)(sg - bgc) * alpha);
                    sb = bb + (int)((float)(sb - bb) * alpha);
                }
                row[x] = pack_argb(sr, sg, sb);
            }
        }
    }
    return 0;
}

JNIEXPORT jint JNICALL
Java_org_svbox_bench_BenchNative_nativeComputeJulia(
    JNIEnv* env, jclass cls, jint w, jint h, jint load, jint time_ms, jint tx1000, jint ty1000) {
    (void)env;
    (void)cls;
    uint32_t* px = g_anim_buf;
    if (!px || w <= 0 || h <= 0) return -1;
    float t = (float)time_ms * 0.001f;
    float tx = (tx1000 >= 0) ? ((float)tx1000 * 0.001f) : -1.0f;
    float ty = (ty1000 >= 0) ? ((float)ty1000 * 0.001f) : -1.0f;

    int max_iter = (load <= 0) ? 100 : (load == 1 ? 160 : 240);
    float ang = t * 0.55f;
    /* Orbit tightly around the Seahorse Valley boundary (high-detail spirals
     * across the whole viewport -> consistent heavy FP32 iteration density!) */
    float c_re = -0.745f + 0.055f * fast_cosf(ang);
    float c_im =  0.115f + 0.055f * fast_sinf(ang);
    if (tx >= 0.0f) {
        if (ty >= 0.0f) {
            c_re = (tx - 0.5f) * 1.6f;
            c_im = (ty - 0.5f) * 1.6f;
        }
    }
    float zoom = 1.62f + 0.22f * fast_sinf(t * 0.45f);
    float aspect = (float)w / (float)h;
    float scale_x = (2.0f * aspect / zoom) / (float)w;
    float scale_y = (2.0f / zoom) / (float)h;
    float rot_c = fast_cosf(t * 0.25f);
    float rot_s = fast_sinf(t * 0.25f);
    float neg_rot_s = 0.0f - rot_s;
    int t_shift = (int)(t * 38.0f);

    for (int y = 0; y < h; y++) {
        float y0 = ((float)y - 0.5f * (float)h) * scale_y;
        float y_rs = y0 * neg_rot_s;
        float y_rc = y0 * rot_c;
        uint32_t* row = px + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            float x0 = ((float)x - 0.5f * (float)w) * scale_x;
            /* 2x supersampled FP32 Julia iteration for crisp anti-aliased spirals */
            int it_sum = 0;
            for (int ss = 0; ss < 2; ss++) {
                float ox = x0 + (float)ss * 0.5f * scale_x;
                float zr = ox * rot_c + y_rs;
                float zi = ox * rot_s + y_rc;
                int it = 0;
                while (it < max_iter) {
                    float zr2 = zr * zr;
                    float zi2 = zi * zi;
                    if (zr2 + zi2 > 4.0f) break;
                    zi = 2.0f * zr * zi + c_im;
                    zr = zr2 - zi2 + c_re;
                    it++;
                }
                it_sum += it;
            }
            int it_avg = it_sum >> 1;
            if (it_avg >= max_iter) {
                row[x] = 0xFF090D16u;
            } else {
                int ph = (it_avg * 7 + t_shift) & 255;
                int r = (g_sin_lut[ph] + 256) >> 1;
                int g = (g_sin_lut[(ph + 85) & 255] + 256) >> 1;
                int b = (g_sin_lut[(ph + 170) & 255] + 256) >> 1;
                row[x] = pack_argb(r, g, b);
            }
        }
    }
    return 0;
}

JNIEXPORT jint JNICALL
Java_org_svbox_bench_BenchNative_nativeComputeGalaxy(
    JNIEnv* env, jclass cls, jint w, jint h, jint load, jint time_ms, jint tx1000, jint ty1000) {
    (void)env;
    (void)cls;
    uint32_t* px = g_anim_buf;
    if (!px || w <= 0 || h <= 0) return -1;
    float t = (float)time_ms * 0.001f;
    float tx = (tx1000 >= 0) ? ((float)tx1000 * 0.001f) : -1.0f;
    float ty = (ty1000 >= 0) ? ((float)ty1000 * 0.001f) : -1.0f;

    float inv_w = 1.0f / (float)w;
    float inv_h = 1.0f / (float)h;
    for (int y = 0; y < h; y++) {
        float dy = (float)y * inv_h - 0.5f;
        uint32_t* row = px + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            float dx = (float)x * inv_w - 0.5f;
            float g = 1.0f - (dx * dx + dy * dy) * 2.2f;
            if (g < 0.0f) g = 0.0f;
            row[x] = pack_argb((int)(8.0f + 18.0f * g), (int)(12.0f + 26.0f * g), (int)(22.0f + 52.0f * g));
        }
    }

    float yaw = t * 0.72f;
    if (tx >= 0.0f) yaw += (tx - 0.5f) * 3.14f;
    float pitch = 0.42f + 0.30f * fast_sinf(t * 0.45f);
    if (ty >= 0.0f) pitch += (ty - 0.5f) * 2.0f;
    float cy = fast_cosf(yaw), sy = fast_sinf(yaw);
    float cp = fast_cosf(pitch), sp = fast_sinf(pitch);

    float m00 = cy,       m01 = 0.0f, m02 = sy;
    float m10 = sp * sy,  m11 = cp,   m12 = 0.0f - (sp * cy);
    float m20 = 0.0f - (cp * sy), m21 = sp, m22 = cp * cy;

    float fov = (float)(w < h ? w : h) * 0.92f;
    float cx = 0.5f * (float)w;
    float cy_s = 0.5f * (float)h;

    /* Heavy 3D matrix particle transform (massive FP32 4x4 gap between FORT vs No-Accel!) */
    int num_stars = (load <= 0) ? 105000 : (load == 1 ? 160000 : 240000);
    float inv_stars = 1.0f / (float)num_stars;
    int t_idx = (int)(t * 40.0f);
    for (int i = 0; i < num_stars; i++) {
        float fi = (float)i * inv_stars;
        int arm = i & 3;
        float radius = 0.18f + 1.55f * fi;
        float angle = fi * 11.5f + (float)arm * 1.570796f + t * (1.25f - 0.75f * fi);
        int a_idx = ((int)(angle * 40.743665f)) & 255;
        float ca = (float)g_sin_lut[(a_idx + 64) & 255] * (1.0f / 256.0f);
        float sa = (float)g_sin_lut[a_idx] * (1.0f / 256.0f);
        float jit = (float)g_sin_lut[(i * 19) & 255] * (0.16f / 256.0f) * (0.3f + fi);
        float rr = radius + jit;
        float px3 = rr * ca;
        float pz3 = rr * sa;
        float py3 = (float)g_sin_lut[(i * 13 + t_idx) & 255] * (0.22f / 256.0f) * (1.1f - 0.5f * fi);

        float vx = m00 * px3 + m01 * py3 + m02 * pz3;
        float vy = m10 * px3 + m11 * py3 + m12 * pz3;
        float vz = m20 * px3 + m21 * py3 + m22 * pz3 + 3.4f;
        if (vz <= 0.35f) continue;
        float inv_z = fov / vz;
        int sx = (int)(cx + vx * inv_z);
        int sy_p = (int)(cy_s + vy * inv_z);

        float depth = 1.0f - (vz - 1.5f) * 0.22f;
        if (depth < 0.25f) depth = 0.25f;
        if (depth > 1.25f) depth = 1.25f;
        int cr = (int)((arm == 1 || arm == 3 ? 135.0f : 48.0f) * depth);
        int cg = (int)((arm == 0 || arm == 2 ? 145.0f : 88.0f) * depth);
        int cb = (int)(175.0f * depth);
        blend_add_px(px, w, h, sx, sy_p, cr, cg, cb);
    }

    static const float cube_v[8][3] = {
        {-1,-1,-1}, { 1,-1,-1}, { 1, 1,-1}, {-1, 1,-1},
        {-1,-1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1}
    };
    static const uint32_t cube_e[12][2] = {
        {0,1},{1,2},{2,3},{3,0},
        {4,5},{5,6},{6,7},{7,4},
        {0,4},{1,5},{2,6},{3,7}
    };
    for (int layer = 0; layer < 2; layer++) {
        float sc = (layer == 0) ? 0.85f : 0.48f;
        float a2 = (layer == 0) ? (t * 0.9f) : (-t * 1.45f);
        float c2 = fast_cosf(a2), s2 = fast_sinf(a2);
        int sx[8], sy_p[8];
        for (int v = 0; v < 8; v++) {
            float rx = (cube_v[v][0] * c2 - cube_v[v][2] * s2) * sc;
            float ry = cube_v[v][1] * sc;
            float rz = (cube_v[v][0] * s2 + cube_v[v][2] * c2) * sc;
            float vx = m00 * rx + m01 * ry + m02 * rz;
            float vy = m10 * rx + m11 * ry + m12 * rz;
            float vz = m20 * rx + m21 * ry + m22 * rz + 3.4f;
            float inv_z = fov / (vz > 0.4f ? vz : 0.4f);
            sx[v] = (int)(cx + vx * inv_z);
            sy_p[v] = (int)(cy_s + vy * inv_z);
        }
        int lr = (layer == 0) ? 60 : 230;
        int lg = (layer == 0) ? 235 : 155;
        int lb = (layer == 0) ? 255 : 65;
        for (int e = 0; e < 12; e++) {
            uint32_t i0 = cube_e[e][0], i1 = cube_e[e][1];
            draw_line_add(px, w, h, sx[i0], sy_p[i0], sx[i1], sy_p[i1], lr, lg, lb);
        }
    }
    return 0;
}

JNIEXPORT jint JNICALL
Java_org_svbox_bench_BenchNative_nativeCopyAnimBuf(JNIEnv* env, jclass cls, jintArray j_pixels, jint count) {
    (void)cls;
    if (!j_pixels || !g_anim_buf || count <= 0 || (size_t)count > g_anim_buf_cap) return -1;
    (*env)->SetIntArrayRegion(env, j_pixels, 0, (jsize)count, (const jint*)g_anim_buf);
    return 0;
}

JNIEXPORT jint JNICALL
Java_org_svbox_bench_BenchNative_nativeRenderAnimFrame(
    JNIEnv* env, jclass cls,
    jintArray j_pixels, jint w, jint h,
    jint scene, jint load_level, jfloat time_sec,
    jfloat touch_x, jfloat touch_y,
    jfloatArray j_stats_out) {
    (void)cls;
    if (!j_pixels || w <= 0 || h <= 0) return -1;
    Java_org_svbox_bench_BenchNative_nativePrepareAnimBuf(env, cls, w, h);
    int tms = (int)(time_sec * 1000.0f);
    int tx1 = (touch_x >= 0.0f) ? (int)(touch_x * 1000.0f) : -1;
    int ty1 = (touch_y >= 0.0f) ? (int)(touch_y * 1000.0f) : -1;
    double t0 = anim_now_ms();
    if (scene == 1) {
        Java_org_svbox_bench_BenchNative_nativeComputeJulia(env, cls, w, h, load_level, tms, tx1, ty1);
    } else if (scene == 2) {
        Java_org_svbox_bench_BenchNative_nativeComputeGalaxy(env, cls, w, h, load_level, tms, tx1, ty1);
    } else {
        Java_org_svbox_bench_BenchNative_nativeComputePlasma(env, cls, w, h, load_level, tms, tx1, ty1);
    }
    double elapsed_ms = anim_now_ms() - t0;
    Java_org_svbox_bench_BenchNative_nativeCopyAnimBuf(env, cls, j_pixels, w * h);
    if (j_stats_out && (*env)->GetArrayLength(env, j_stats_out) >= 2) {
        jfloat stats[2];
        stats[0] = (jfloat)elapsed_ms;
        stats[1] = (jfloat)((double)w * (double)h);
        (*env)->SetFloatArrayRegion(env, j_stats_out, 0, 2, stats);
    }
    return 0;
}
