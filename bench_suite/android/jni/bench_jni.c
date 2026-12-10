/* SPDX-License-Identifier: MIT */
/* JNI bridge for org.svbox.bench.BenchNative — shares 100% identical bench_kernels.c */
#include "../../core/bench_kernels.h"

#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
