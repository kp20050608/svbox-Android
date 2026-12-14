#!/usr/bin/env python3
"""Build SVBoxBench for BOTH:
  1. HarmonyOS Native CLI: bench_suite/out/svbox_bench_ohos
  2. Android APK (v2-signed, arm64-v8a): bench_suite/out/SVBoxBench.apk

Uses identical C benchmark kernels (core/bench_kernels.c) with matching -O2 -march=armv8-a+crypto
flags so HarmonyOS Native (1.00x), ZhuoYiTong, PC Tier 1 Native, and Phone 0-WCM +FORT are
100% apples-to-apples comparable.
"""
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
OUT_DIR = os.path.join(HERE, "out")
BUILD_DIR = os.path.join(HERE, "build")
TOOLS_DIR = os.path.join(HERE, ".tools")
R8_JAR = os.path.join(REPO, "wm_agent", ".tools", "r8.jar")

NDK_CLANG = "/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0/sdk/default/openharmony/native/llvm/bin/clang"
ANDROID_SYSROOT = os.path.join(REPO, "gpu", "ndk_sysroot", "sysroot")
ANDROID_LIB_DIR = os.path.join(ANDROID_SYSROOT, "usr", "lib", "aarch64-linux-android", "29")

ANDROID_NS = "http://schemas.android.com/apk/res/android"
ATTR_RES_IDS = {
    "theme": 0x01010000,
    "label": 0x01010001,
    "name": 0x01010003,
    "exported": 0x01010010,
    "configChanges": 0x0101001f,
    "minSdkVersion": 0x0101020c,
    "versionCode": 0x0101021b,
    "versionName": 0x0101021c,
    "targetSdkVersion": 0x01010270,
    "hardwareAccelerated": 0x010102d3,
    "extractNativeLibs": 0x010104ea,
}
THEME_BLACK_NO_TITLE = 0x01030007

TYPE_REFERENCE = 0x01
TYPE_STRING = 0x03
TYPE_INT_DEC = 0x10
TYPE_INT_HEX = 0x11
TYPE_INT_BOOLEAN = 0x12

# Minimal compile-time Android SDK stubs (never packaged into classes.dex)
ANDROID_STUBS = {
    "android/R.java": """package android;
public final class R {
    public static final class attr {
        public static final int progressBarStyleHorizontal = 0x01010078;
    }
}
""",
    "android/os/Build.java": """package android.os;
public class Build {
    public static final String BRAND = new String();
    public static final String MODEL = new String();
    public static final String[] SUPPORTED_ABIS = new String[0];
    public static class VERSION {
        public static final int SDK_INT = Integer.valueOf(0).intValue();
        public static final String RELEASE = new String();
    }
}
""",
    "android/os/Bundle.java": "package android.os; public class Bundle {}\n",
    "android/os/Looper.java": "package android.os; public class Looper { public static Looper getMainLooper() { return null; } }\n",
    "android/os/Handler.java": """package android.os;
public class Handler {
    public Handler(Looper l) {}
    public boolean post(Runnable r) { return false; }
}
""",
    "android/util/Log.java": """package android.util;
public class Log {
    public static int i(String tag, String msg) { return 0; }
    public static int e(String tag, String msg, Throwable tr) { return 0; }
}
""",
    "android/util/AttributeSet.java": "package android.util; public interface AttributeSet {}\n",
    "android/util/DisplayMetrics.java": "package android.util; public class DisplayMetrics { public float density; }\n",
    "android/content/res/Resources.java": """package android.content.res;
import android.util.DisplayMetrics;
public class Resources { public DisplayMetrics getDisplayMetrics() { return null; } }
""",
    "android/content/ClipData.java": """package android.content;
public class ClipData {
    public static class Item { public CharSequence coerceToText(Context c) { return ""; } }
    public static ClipData newPlainText(CharSequence label, CharSequence text) { return null; }
    public Item getItemAt(int idx) { return null; }
}
""",
    "android/content/ClipboardManager.java": """package android.content;
public class ClipboardManager {
    public void setPrimaryClip(ClipData clip) {}
    public boolean hasPrimaryClip() { return false; }
    public ClipData getPrimaryClip() { return null; }
}
""",
    "android/content/Intent.java": """package android.content;
public class Intent {
    public String getStringExtra(String name) { return null; }
    public int getIntExtra(String name, int def) { return def; }
    public boolean getBooleanExtra(String name, boolean def) { return def; }
}
""",
    "android/content/Context.java": """package android.content;
import android.content.res.Resources;
import java.io.File;
public class Context {
    public static final String CLIPBOARD_SERVICE = "clipboard";
    public File getFilesDir() { return null; }
    public File getCacheDir() { return null; }
    public File getExternalFilesDir(String type) { return null; }
    public Object getSystemService(String name) { return null; }
    public Resources getResources() { return null; }
}
""",
    "android/app/Activity.java": """package android.app;
import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.view.View;
public class Activity extends Context {
    protected void onCreate(Bundle savedInstanceState) {}
    protected void onNewIntent(Intent intent) {}
    protected void onResume() {}
    protected void onPause() {}
    public Intent getIntent() { return null; }
    public void setContentView(View v) {}
}
""",
    "android/graphics/Color.java": "package android.graphics; public class Color { public static final int WHITE = 0xFFFFFFFF; }\n",
    "android/graphics/Typeface.java": """package android.graphics;
public class Typeface {
    public static final Typeface DEFAULT_BOLD = null;
    public static final Typeface MONOSPACE = null;
}
""",
    "android/graphics/Bitmap.java": """package android.graphics;
public final class Bitmap {
    public enum Config { ARGB_8888 }
    public static Bitmap createBitmap(int w, int h, Config cfg) { return null; }
    public void setPixels(int[] pixels, int offset, int stride, int x, int y, int w, int h) {}
    public void recycle() {}
}
""",
    "android/graphics/Rect.java": """package android.graphics;
public final class Rect {
    public int left, top, right, bottom;
    public void set(int l, int t, int r, int b) {}
}
""",
    "android/graphics/RectF.java": """package android.graphics;
public class RectF {
    public float left, top, right, bottom;
    public void set(float l, float t, float r, float b) {}
}
""",
    "android/graphics/Path.java": """package android.graphics;
public class Path {
    public void reset() {}
    public void moveTo(float x, float y) {}
    public void lineTo(float x, float y) {}
    public void close() {}
}
""",
    "android/graphics/Paint.java": """package android.graphics;
public class Paint {
    public enum Style { FILL, STROKE, FILL_AND_STROKE }
    public void setColor(int c) {}
    public void setStyle(Style s) {}
    public void setStrokeWidth(float w) {}
    public void setAntiAlias(boolean aa) {}
    public void setFilterBitmap(boolean fb) {}
    public void setTextSize(float s) {}
    public Typeface setTypeface(Typeface tf) { return tf; }
}
""",
    "android/graphics/Canvas.java": """package android.graphics;
public class Canvas {
    public void drawColor(int c) {}
    public void drawBitmap(Bitmap b, Rect src, Rect dst, Paint p) {}
    public void drawRoundRect(RectF r, float rx, float ry, Paint p) {}
    public void drawText(String text, float x, float y, Paint p) {}
    public void drawLine(float sx, float sy, float ex, float ey, Paint p) {}
    public void drawPath(Path path, Paint p) {}
}
""",
    "android/view/MotionEvent.java": """package android.view;
public final class MotionEvent {
    public static final int ACTION_DOWN = 0;
    public static final int ACTION_UP = 1;
    public static final int ACTION_MOVE = 2;
    public static final int ACTION_CANCEL = 3;
    public int getAction() { return 0; }
    public float getX() { return 0f; }
    public float getY() { return 0f; }
}
""",
    "android/view/Gravity.java": """package android.view;
public class Gravity {
    public static final int TOP = 0x30;
    public static final int START = 0x00800003;
}
""",
    "android/view/View.java": """package android.view;
import android.content.Context;
import android.content.res.Resources;
import android.graphics.Canvas;
public class View {
    public static final int VISIBLE = 0;
    public static final int GONE = 8;
    public interface OnClickListener { void onClick(View v); }
    public View(Context c) {}
    public void setBackgroundColor(int color) {}
    public void setPadding(int l, int t, int r, int b) {}
    public void setLayoutParams(ViewGroup.LayoutParams p) {}
    public void setOnClickListener(OnClickListener l) {}
    public void setEnabled(boolean e) {}
    public void setVisibility(int v) {}
    public int getWidth() { return 0; }
    public int getHeight() { return 0; }
    public Resources getResources() { return null; }
    public void invalidate() {}
    public void postInvalidate() {}
    protected void onDraw(Canvas canvas) {}
    public boolean onTouchEvent(MotionEvent ev) { return false; }
}
""",
    "android/view/ViewGroup.java": """package android.view;
import android.content.Context;
public class ViewGroup extends View {
    public static class LayoutParams {
        public static final int MATCH_PARENT = -1;
        public static final int WRAP_CONTENT = -2;
        public LayoutParams(int w, int h) {}
    }
    public static class MarginLayoutParams extends LayoutParams {
        public MarginLayoutParams(int w, int h) { super(w, h); }
        public void setMargins(int l, int t, int r, int b) {}
    }
    public ViewGroup(Context c) { super(c); }
    public void addView(View v) {}
}
""",
    "android/widget/LinearLayout.java": """package android.widget;
import android.content.Context;
import android.view.ViewGroup;
public class LinearLayout extends ViewGroup {
    public static final int HORIZONTAL = 0;
    public static final int VERTICAL = 1;
    public static class LayoutParams extends ViewGroup.MarginLayoutParams {
        public LayoutParams(int w, int h) { super(w, h); }
        public LayoutParams(int w, int h, float weight) { super(w, h); }
    }
    public LinearLayout(Context c) { super(c); }
    public void setOrientation(int o) {}
}
""",
    "android/widget/ScrollView.java": """package android.widget;
import android.content.Context;
import android.view.ViewGroup;
public class ScrollView extends ViewGroup {
    public ScrollView(Context c) { super(c); }
}
""",
    "android/widget/TextView.java": """package android.widget;
import android.content.Context;
import android.graphics.Typeface;
import android.view.View;
public class TextView extends View {
    public TextView(Context c) { super(c); }
    public void setText(CharSequence t) {}
    public void setTextColor(int c) {}
    public void setTextSize(float s) {}
    public void setTypeface(Typeface tf) {}
    public void setAllCaps(boolean a) {}
    public void setGravity(int g) {}
    public void setTextIsSelectable(boolean s) {}
}
""",
    "android/widget/Button.java": """package android.widget;
import android.content.Context;
public class Button extends TextView { public Button(Context c) { super(c); } }
""",
    "android/widget/ProgressBar.java": """package android.widget;
import android.content.Context;
import android.util.AttributeSet;
import android.view.View;
public class ProgressBar extends View {
    public ProgressBar(Context c, AttributeSet attrs, int defStyleAttr) { super(c); }
    public void setMax(int m) {}
    public void setProgress(int p) {}
}
""",
    "android/widget/Toast.java": """package android.widget;
import android.content.Context;
public class Toast {
    public static final int LENGTH_SHORT = 0;
    public static Toast makeText(Context c, CharSequence text, int dur) { return new Toast(); }
    public void show() {}
}
""",
    "android/database/Cursor.java": """package android.database;
public interface Cursor {
    boolean moveToFirst();
    void close();
}
""",
    "android/database/sqlite/SQLiteDatabase.java": """package android.database.sqlite;
import android.database.Cursor;
import java.io.File;
public class SQLiteDatabase {
    public interface CursorFactory {}
    public static SQLiteDatabase openOrCreateDatabase(File f, CursorFactory factory) { return null; }
    public void execSQL(String sql) {}
    public void beginTransaction() {}
    public void setTransactionSuccessful() {}
    public void endTransaction() {}
    public Cursor rawQuery(String sql, String[] args) { return null; }
    public void close() {}
}
""",
    "android/opengl/EGLDisplay.java": "package android.opengl; public class EGLDisplay {}\n",
    "android/opengl/EGLSurface.java": "package android.opengl; public class EGLSurface {}\n",
    "android/opengl/EGLContext.java": "package android.opengl; public class EGLContext {}\n",
    "android/opengl/EGLConfig.java": "package android.opengl; public class EGLConfig {}\n",
    "android/opengl/EGL14.java": """package android.opengl;
public class EGL14 {
    public static final int EGL_DEFAULT_DISPLAY = 0;
    public static final EGLDisplay EGL_NO_DISPLAY = null;
    public static final EGLSurface EGL_NO_SURFACE = null;
    public static final EGLContext EGL_NO_CONTEXT = null;
    public static final int EGL_SURFACE_TYPE = 0x3033;
    public static final int EGL_PBUFFER_BIT = 0x0001;
    public static final int EGL_RENDERABLE_TYPE = 0x3040;
    public static final int EGL_OPENGL_ES2_BIT = 0x0004;
    public static final int EGL_RED_SIZE = 0x3024;
    public static final int EGL_GREEN_SIZE = 0x3023;
    public static final int EGL_BLUE_SIZE = 0x3022;
    public static final int EGL_ALPHA_SIZE = 0x3021;
    public static final int EGL_NONE = 0x3038;
    public static final int EGL_CONTEXT_CLIENT_VERSION = 0x3098;
    public static final int EGL_WIDTH = 0x3057;
    public static final int EGL_HEIGHT = 0x3056;
    public static EGLDisplay eglGetDisplay(int id) { return null; }
    public static boolean eglInitialize(EGLDisplay d, int[] maj, int mo, int[] min, int no) { return false; }
    public static boolean eglChooseConfig(EGLDisplay d, int[] a, int ao, EGLConfig[] c, int co, int cs, int[] n, int no) { return false; }
    public static EGLContext eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext s, int[] a, int ao) { return null; }
    public static EGLSurface eglCreatePbufferSurface(EGLDisplay d, EGLConfig c, int[] a, int ao) { return null; }
    public static boolean eglMakeCurrent(EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c) { return false; }
    public static boolean eglDestroySurface(EGLDisplay d, EGLSurface s) { return false; }
    public static boolean eglDestroyContext(EGLDisplay d, EGLContext c) { return false; }
    public static boolean eglTerminate(EGLDisplay d) { return false; }
}
""",
    "android/opengl/GLES20.java": """package android.opengl;
import java.nio.Buffer;
public class GLES20 {
    public static final int GL_RENDERER = 0x1F01;
    public static final int GL_VERSION = 0x1F02;
    public static final int GL_VERTEX_SHADER = 0x8B31;
    public static final int GL_FRAGMENT_SHADER = 0x8B30;
    public static final int GL_COMPILE_STATUS = 0x8B81;
    public static final int GL_LINK_STATUS = 0x8B82;
    public static final int GL_FLOAT = 0x1406;
    public static final int GL_TRIANGLE_STRIP = 0x0005;
    public static String glGetString(int n) { return ""; }
    public static int glCreateShader(int t) { return 0; }
    public static void glShaderSource(int s, String src) {}
    public static void glCompileShader(int s) {}
    public static void glGetShaderiv(int s, int p, int[] params, int o) {}
    public static void glDeleteShader(int s) {}
    public static int glCreateProgram() { return 0; }
    public static void glAttachShader(int p, int s) {}
    public static void glLinkProgram(int p) {}
    public static void glGetProgramiv(int p, int pn, int[] params, int o) {}
    public static void glDeleteProgram(int p) {}
    public static void glUseProgram(int p) {}
    public static void glViewport(int x, int y, int w, int h) {}
    public static int glGetAttribLocation(int p, String n) { return 0; }
    public static int glGetUniformLocation(int p, String n) { return 0; }
    public static void glEnableVertexAttribArray(int i) {}
    public static void glVertexAttribPointer(int i, int sz, int t, boolean norm, int st, Buffer ptr) {}
    public static void glUniform1f(int loc, float x) {}
    public static void glDrawArrays(int m, int f, int c) {}
    public static void glFinish() {}
}
""",
    "org/json/JSONObject.java": """package org.json;
public class JSONObject {
    public JSONObject(String json) throws Exception {}
    public boolean has(String name) { return false; }
    public String optString(String name) { return ""; }
    public String optString(String name, String def) { return def; }
    public int optInt(String name) { return 0; }
    public int optInt(String name, int def) { return def; }
    public double optDouble(String name) { return 0.0; }
    public double optDouble(String name, double def) { return def; }
    public JSONObject getJSONObject(String name) throws Exception { return null; }
    public JSONObject optJSONObject(String name) { return null; }
}
""",
}


def run(cmd, **kw):
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def build_string_pool(strings):
    offsets = []
    blob = bytearray()
    for s in strings:
        offsets.append(len(blob))
        u16 = s.encode("utf-16le")
        nchars = len(u16) // 2
        blob += struct.pack("<H", nchars) + u16 + b"\x00\x00"
    while len(blob) % 4 != 0:
        blob += b"\x00"
    header_size = 28
    strings_start = header_size + 4 * len(strings)
    chunk_size = strings_start + len(blob)
    hdr = struct.pack("<HHIIIIII", 0x0001, header_size, chunk_size, len(strings), 0, 0, strings_start, 0)
    off_table = b"".join(struct.pack("<I", o) for o in offsets)
    return hdr + off_table + bytes(blob)


def encode_axml(root_elem):
    res_attr_names = []
    other_strings = []

    def add_str(s):
        if s not in res_attr_names and s not in other_strings:
            other_strings.append(s)

    def walk(elem):
        tag, attrs, children = elem
        for ns, aname, vtype, val in attrs:
            if ns == ANDROID_NS and aname in ATTR_RES_IDS and aname not in res_attr_names:
                res_attr_names.append(aname)
        add_str(tag)
        for ns, aname, vtype, val in attrs:
            if ns is not None:
                add_str(ns)
            if not (ns == ANDROID_NS and aname in ATTR_RES_IDS):
                add_str(aname)
            if vtype == TYPE_STRING:
                add_str(str(val))
        for ch in children:
            walk(ch)

    add_str("android")
    add_str(ANDROID_NS)
    walk(root_elem)
    res_attr_names.sort(key=lambda n: ATTR_RES_IDS[n])
    strings = res_attr_names + [s for s in other_strings if s not in res_attr_names]
    str_idx = {s: i for i, s in enumerate(strings)}

    sp_chunk = build_string_pool(strings)
    res_ids = [ATTR_RES_IDS[n] for n in res_attr_names]
    rm_chunk = struct.pack("<HHI", 0x0180, 8, 8 + 4 * len(res_ids)) + b"".join(
        struct.pack("<I", rid) for rid in res_ids
    )

    body = bytearray()
    line_no = [1]
    body += struct.pack("<HHIIIII", 0x0100, 16, 24, line_no[0], 0xFFFFFFFF, str_idx["android"], str_idx[ANDROID_NS])

    def emit(elem):
        tag, attrs, children = elem
        ln = line_no[0]
        line_no[0] += 1
        ordered = sorted(
            attrs,
            key=lambda a: (0, ATTR_RES_IDS[a[1]]) if (a[0] == ANDROID_NS and a[1] in ATTR_RES_IDS) else (1, a[1]),
        )
        ab = bytearray()
        for ns, aname, vtype, val in ordered:
            ns_i = 0xFFFFFFFF if ns is None else str_idx[ns]
            name_i = str_idx[aname]
            if vtype == TYPE_STRING:
                raw_i = str_idx[str(val)]
                data = raw_i
            elif vtype == TYPE_INT_BOOLEAN:
                raw_i = 0xFFFFFFFF
                data = 0xFFFFFFFF if val else 0
            else:
                raw_i = 0xFFFFFFFF
                data = int(val) & 0xFFFFFFFF
            ab += struct.pack("<IIIHBBI", ns_i, name_i, raw_i, 8, 0, vtype, data)
        body.extend(struct.pack(
            "<HHIIIIIHHHHHH",
            0x0102, 16, 36 + len(ab), ln, 0xFFFFFFFF,
            0xFFFFFFFF, str_idx[tag], 20, 20, len(ordered), 0, 0, 0,
        ))
        body.extend(ab)
        for ch in children:
            emit(ch)
        body.extend(struct.pack("<HHIIIII", 0x0103, 16, 24, ln, 0xFFFFFFFF, 0xFFFFFFFF, str_idx[tag]))

    emit(root_elem)
    body += struct.pack("<HHIIIII", 0x0101, 16, 24, line_no[0], 0xFFFFFFFF, str_idx["android"], str_idx[ANDROID_NS])
    total = 8 + len(sp_chunk) + len(rm_chunk) + len(body)
    return struct.pack("<HHI", 0x0003, 8, total) + sp_chunk + rm_chunk + bytes(body)


def encode_resources_arsc(pkg_name):
    """Minimal valid resources.arsc with package header (0 entries, valid on Android 7-15)."""
    global_sp = build_string_pool([])
    type_sp = build_string_pool([])
    key_sp = build_string_pool([])
    pkg_u16 = pkg_name.encode("utf-16le")
    pkg_name_buf = pkg_u16[:256] + b"\x00" * max(0, 256 - len(pkg_u16))
    pkg_hdr_size = 288
    pkg_size = pkg_hdr_size + len(type_sp) + len(key_sp)
    pkg_hdr = (
        struct.pack("<HHII", 0x0200, pkg_hdr_size, pkg_size, 0x7F)
        + pkg_name_buf
        + struct.pack("<IIIII", pkg_hdr_size, 0, pkg_hdr_size + len(type_sp), 0, 0)
    )
    pkg_chunk = pkg_hdr + type_sp + key_sp
    total = 12 + len(global_sp) + len(pkg_chunk)
    return struct.pack("<HHII", 0x0002, 12, total, 1) + global_sp + pkg_chunk


def build_aligned_zip(entries):
    """Build ZIP where uncompressed entries are aligned (4096B for .so, 4B for resources.arsc)."""
    import zlib
    buf = bytearray()
    cd_records = []
    for name, data, compress, align in entries:
        name_b = name.encode("utf-8")
        crc = zipfile.crc32(data) & 0xFFFFFFFF
        if compress:
            comp = zlib.compress(data, 9)[2:-4]
            method = 8
        else:
            comp = data
            method = 0
        local_off = len(buf)
        extra = b""
        if not compress and align > 1:
            data_off = local_off + 30 + len(name_b)
            pad = (align - (data_off % align)) % align
            if pad:
                extra = b"\x00" * pad
        buf += struct.pack(
            "<IHHHHHIIIHH", 0x04034B50, 20, 0, method, 0, 0,
            crc, len(comp), len(data), len(name_b), len(extra),
        )
        buf += name_b + extra + comp
        cd_records.append(
            struct.pack(
                "<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, 0, method, 0, 0,
                crc, len(comp), len(data), len(name_b), 0, 0, 0, 0, 0, local_off,
            ) + name_b
        )
    cd_offset = len(buf)
    cd_blob = b"".join(cd_records)
    buf += cd_blob
    buf += struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(cd_records), len(cd_records), len(cd_blob), cd_offset, 0)
    return bytes(buf)


def ensure_signing_key():
    os.makedirs(TOOLS_DIR, exist_ok=True)
    key_pem = os.path.join(TOOLS_DIR, "svbox-bench.key.pem")
    cert_der = os.path.join(TOOLS_DIR, "svbox-bench.cert.der")
    pub_der = os.path.join(TOOLS_DIR, "svbox-bench.pub.der")
    if not (os.path.exists(key_pem) and os.path.exists(cert_der) and os.path.exists(pub_der)):
        cert_pem = os.path.join(TOOLS_DIR, "svbox-bench.cert.pem")
        run([
            "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
            "-keyout", key_pem, "-out", cert_pem, "-days", "3650",
            "-subj", "/CN=SVBoxBench/O=SVBox/C=CN",
        ])
        run(["openssl", "x509", "-in", cert_pem, "-outform", "DER", "-out", cert_der])
        run(["openssl", "pkey", "-in", key_pem, "-pubout", "-outform", "DER", "-out", pub_der])
    return key_pem, open(cert_der, "rb").read(), open(pub_der, "rb").read()


def len_prefixed(data):
    return struct.pack("<I", len(data)) + data


def compute_apk_v2_chunk_digest(section1, section3, section4):
    chunk_size = 1024 * 1024
    chunk_digests = []
    for sec in (section1, section3, section4):
        for off in range(0, len(sec), chunk_size):
            chunk = sec[off:off + chunk_size]
            h = hashlib.sha256()
            h.update(b"\xa5" + struct.pack("<I", len(chunk)) + chunk)
            chunk_digests.append(h.digest())
    top = hashlib.sha256()
    top.update(b"\x5a" + struct.pack("<I", len(chunk_digests)))
    for d in chunk_digests:
        top.update(d)
    return top.digest()


def sign_apk_v2(apk_bytes, key_pem, cert_der, pub_der):
    eocd_pos = apk_bytes.rfind(b"\x50\x4b\x05\x06")
    cd_size, cd_offset = struct.unpack_from("<II", apk_bytes, eocd_pos + 12)
    sec1 = apk_bytes[:cd_offset]
    sec3 = apk_bytes[cd_offset:cd_offset + cd_size]
    sec4_orig = bytearray(apk_bytes[cd_offset + cd_size:])
    sec4_for_digest = bytearray(sec4_orig)
    struct.pack_into("<I", sec4_for_digest, 16, cd_offset)

    digest = compute_apk_v2_chunk_digest(sec1, sec3, bytes(sec4_for_digest))
    ALG_RSA_PKCS1_SHA256 = 0x0103
    digests_seq = len_prefixed(struct.pack("<I", ALG_RSA_PKCS1_SHA256) + len_prefixed(digest))
    certs_seq = len_prefixed(cert_der)
    signed_data = len_prefixed(digests_seq) + len_prefixed(certs_seq) + len_prefixed(b"")

    proc = subprocess.run(
        ["openssl", "dgst", "-sha256", "-sign", key_pem],
        input=signed_data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True,
    )
    sig_bytes = proc.stdout
    sigs_seq = len_prefixed(struct.pack("<I", ALG_RSA_PKCS1_SHA256) + len_prefixed(sig_bytes))
    signer = len_prefixed(signed_data) + len_prefixed(sigs_seq) + len_prefixed(pub_der)
    v2_value = len_prefixed(len_prefixed(signer))

    pair_v2 = struct.pack("<QI", 4 + len(v2_value), 0x7109871A) + v2_value
    pairs_len = len(pair_v2)
    pad_len = (4096 - ((8 + pairs_len + 24) % 4096)) % 4096
    pair_pad = b""
    if pad_len >= 12:
        pair_pad = struct.pack("<QI", pad_len - 8, 0x42726577) + b"\x00" * (pad_len - 12)
    block_body = pair_v2 + pair_pad
    size_of_block = len(block_body) + 24
    signing_block = struct.pack("<Q", size_of_block) + block_body + struct.pack("<Q", size_of_block) + b"APK Sig Block 42"

    new_cd_offset = cd_offset + len(signing_block)
    struct.pack_into("<I", sec4_orig, 16, new_cd_offset)
    return sec1 + signing_block + sec3 + bytes(sec4_orig)


def build_ohos_native():
    os.makedirs(OUT_DIR, exist_ok=True)
    out_bin = os.path.join(OUT_DIR, "svbox_bench_ohos")
    run([
        "clang", "-O2", "-std=c11", "-march=armv8-a+crypto", "-funwind-tables",
        "-I" + os.path.join(HERE, "core"),
        os.path.join(HERE, "core", "bench_kernels.c"),
        os.path.join(HERE, "ohos", "main_ohos.c"),
        "-ldl", "-lpthread",
        "-o", out_bin,
    ])
    print(f"Built HarmonyOS Native CLI: {out_bin} ({os.path.getsize(out_bin)} bytes)")
    return out_bin


def build_android_jni_so():
    os.makedirs(OUT_DIR, exist_ok=True)
    os.makedirs(BUILD_DIR, exist_ok=True)
    out_so = os.path.join(OUT_DIR, "libsvbox_bench_jni.so")
    obj_kernels = os.path.join(BUILD_DIR, "bench_kernels.o")
    obj_jni = os.path.join(BUILD_DIR, "bench_jni.o")
    common_flags = [
        NDK_CLANG,
        "--target=aarch64-linux-android29",
        f"--sysroot={ANDROID_SYSROOT}",
        "-O2", "-std=c11", "-march=armv8-a+crypto", "-funwind-tables", "-fPIC",
        "-I" + os.path.join(HERE, "core"),
    ]
    run(common_flags + ["-c", os.path.join(HERE, "core", "bench_kernels.c"), "-o", obj_kernels])
    run(common_flags + ["-fno-vectorize", "-fno-slp-vectorize", "-c", os.path.join(HERE, "android", "jni", "bench_jni.c"), "-o", obj_jni])
    run([
        NDK_CLANG,
        "--target=aarch64-linux-android29",
        f"--sysroot={ANDROID_SYSROOT}",
        "-shared", "-fuse-ld=lld", "-Wl,--eh-frame-hdr", "-Wl,-Bsymbolic",
        "-Wl,-z,max-page-size=4096",
        f"-L{ANDROID_LIB_DIR}", "-nodefaultlibs",
        obj_kernels, obj_jni,
        "-lc", "-ldl",
        "-o", out_so,
    ])
    print(f"Built Android JNI .so: {out_so} ({os.path.getsize(out_so)} bytes)")
    return out_so


def build_dex():
    if os.path.exists(BUILD_DIR):
        shutil.rmtree(BUILD_DIR)
    stubs_dir = os.path.join(BUILD_DIR, "stubs")
    stub_cls = os.path.join(BUILD_DIR, "stub_classes")
    app_cls = os.path.join(BUILD_DIR, "app_classes")
    dex_dir = os.path.join(BUILD_DIR, "dex")
    for d in (stubs_dir, stub_cls, app_cls, dex_dir):
        os.makedirs(d, exist_ok=True)

    stub_files = []
    for rel, code in ANDROID_STUBS.items():
        p = os.path.join(stubs_dir, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(code)
        stub_files.append(p)

    run(["javac", "--release", "8", "-d", stub_cls] + stub_files)

    src_root = os.path.join(HERE, "android", "src")
    app_files = []
    for dirpath, _, filenames in os.walk(src_root):
        for fn in filenames:
            if fn.endswith(".java"):
                app_files.append(os.path.join(dirpath, fn))
    run(["javac", "--release", "8", "-cp", stub_cls, "-d", app_cls] + app_files)

    class_files = []
    for dirpath, _, filenames in os.walk(app_cls):
        for fn in filenames:
            if fn.endswith(".class"):
                class_files.append(os.path.join(dirpath, fn))
    run([
        "java", "-cp", R8_JAR, "com.android.tools.r8.D8",
        "--min-api", "24", "--output", dex_dir,
    ] + class_files)
    return open(os.path.join(dex_dir, "classes.dex"), "rb").read()


def build_apk(so_path):
    dex_bytes = build_dex()
    so_bytes = open(so_path, "rb").read()

    manifest_tree = (
        "manifest",
        [
            (None, "package", TYPE_STRING, "org.svbox.bench"),
            (ANDROID_NS, "versionCode", TYPE_INT_DEC, 100),
            (ANDROID_NS, "versionName", TYPE_STRING, "1.0.0"),
        ],
        [
            (
                "uses-sdk",
                [
                    (ANDROID_NS, "minSdkVersion", TYPE_INT_DEC, 24),
                    (ANDROID_NS, "targetSdkVersion", TYPE_INT_DEC, 33),
                ],
                [],
            ),
            (
                "application",
                [
                    (ANDROID_NS, "label", TYPE_STRING, "SVBox Bench"),
                    (ANDROID_NS, "hardwareAccelerated", TYPE_INT_BOOLEAN, True),
                    (ANDROID_NS, "extractNativeLibs", TYPE_INT_BOOLEAN, True),
                ],
                [
                    (
                        "activity",
                        [
                            (ANDROID_NS, "name", TYPE_STRING, ".MainActivity"),
                            (ANDROID_NS, "label", TYPE_STRING, "SVBox Bench"),
                            (ANDROID_NS, "theme", TYPE_REFERENCE, THEME_BLACK_NO_TITLE),
                            (ANDROID_NS, "exported", TYPE_INT_BOOLEAN, True),
                            (ANDROID_NS, "configChanges", TYPE_INT_HEX, 0x00000da0),
                        ],
                        [
                            (
                                "intent-filter",
                                [],
                                [
                                    ("action", [(ANDROID_NS, "name", TYPE_STRING, "android.intent.action.MAIN")], []),
                                    ("category", [(ANDROID_NS, "name", TYPE_STRING, "android.intent.category.LAUNCHER")], []),
                                ],
                            ),
                        ],
                    ),
                ],
            ),
        ],
    )

    manifest_axml = encode_axml(manifest_tree)
    arsc_bytes = encode_resources_arsc("org.svbox.bench")

    unsigned_apk = build_aligned_zip([
        ("AndroidManifest.xml", manifest_axml, True, 1),
        ("resources.arsc", arsc_bytes, False, 4),
        ("classes.dex", dex_bytes, True, 1),
        ("lib/arm64-v8a/libsvbox_bench_jni.so", so_bytes, False, 4096),
    ])

    key_pem, cert_der, pub_der = ensure_signing_key()
    signed_apk = sign_apk_v2(unsigned_apk, key_pem, cert_der, pub_der)
    out_apk = os.path.join(OUT_DIR, "SVBoxBench.apk")
    with open(out_apk, "wb") as f:
        f.write(signed_apk)
    print(f"Built Android APK: {out_apk} ({len(signed_apk)} bytes, APK v2 signed, 4KB-aligned arm64-v8a .so)")
    return out_apk


def main():
    build_ohos_native()
    so_path = build_android_jni_so()
    build_apk(so_path)


if __name__ == "__main__":
    main()
