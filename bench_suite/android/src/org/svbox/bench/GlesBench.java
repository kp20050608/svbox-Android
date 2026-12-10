package org.svbox.bench;

import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;

/** Offscreen EGL14 + GLES20/30 GPU probe & throughput microbenchmark (fillrate + drawcalls). */
public final class GlesBench {
    public static final class GlesResult {
        public boolean ok;
        public String renderer = "none";
        public String version = "none";
        public double fillrateMpixPerSec;
        public double drawsKPerSec;
        public String error = "";
    }

    private static final String VS_SRC =
            "attribute vec2 aPos;\n"
            + "varying vec2 vUv;\n"
            + "void main() {\n"
            + "  vUv = aPos * 0.5 + 0.5;\n"
            + "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
            + "}\n";

    private static final String FS_SRC =
            "precision mediump float;\n"
            + "varying vec2 vUv;\n"
            + "uniform float uPhase;\n"
            + "void main() {\n"
            + "  vec2 p = vUv * 4.0 + vec2(uPhase, -uPhase);\n"
            + "  float v = sin(p.x * 3.1 + cos(p.y * 2.7)) * cos(p.y * 3.3 + sin(p.x * 2.3));\n"
            + "  float w = sin(p.x * 5.7 - p.y * 4.1 + uPhase);\n"
            + "  gl_FragColor = vec4(v * 0.5 + 0.5, w * 0.5 + 0.5, 0.5, 1.0);\n"
            + "}\n";

    public static GlesResult run() {
        GlesResult res = new GlesResult();
        EGLDisplay dpy = EGL14.EGL_NO_DISPLAY;
        EGLSurface surf = EGL14.EGL_NO_SURFACE;
        EGLContext ctx = EGL14.EGL_NO_CONTEXT;
        try {
            dpy = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
            if (dpy == EGL14.EGL_NO_DISPLAY) {
                res.error = "no_display";
                return res;
            }
            int[] ver = new int[2];
            if (!EGL14.eglInitialize(dpy, ver, 0, ver, 1)) {
                res.error = "eglInitialize_failed";
                return res;
            }
            int[] cfgAttrs = new int[] {
                EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                EGL14.EGL_RED_SIZE, 8,
                EGL14.EGL_GREEN_SIZE, 8,
                EGL14.EGL_BLUE_SIZE, 8,
                EGL14.EGL_ALPHA_SIZE, 8,
                EGL14.EGL_NONE
            };
            EGLConfig[] cfgs = new EGLConfig[1];
            int[] numCfg = new int[1];
            if (!EGL14.eglChooseConfig(dpy, cfgAttrs, 0, cfgs, 0, 1, numCfg, 0) || numCfg[0] <= 0) {
                res.error = "no_egl_config";
                return res;
            }
            int[] ctxAttrs = new int[] { EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE };
            ctx = EGL14.eglCreateContext(dpy, cfgs[0], EGL14.EGL_NO_CONTEXT, ctxAttrs, 0);
            if (ctx == EGL14.EGL_NO_CONTEXT) {
                res.error = "no_egl_context";
                return res;
            }
            final int W = 512, H = 512;
            int[] surfAttrs = new int[] { EGL14.EGL_WIDTH, W, EGL14.EGL_HEIGHT, H, EGL14.EGL_NONE };
            surf = EGL14.eglCreatePbufferSurface(dpy, cfgs[0], surfAttrs, 0);
            if (surf == EGL14.EGL_NO_SURFACE) {
                res.error = "no_pbuffer";
                return res;
            }
            if (!EGL14.eglMakeCurrent(dpy, surf, surf, ctx)) {
                res.error = "makeCurrent_failed";
                return res;
            }

            String rend = GLES20.glGetString(GLES20.GL_RENDERER);
            String glv = GLES20.glGetString(GLES20.GL_VERSION);
            res.renderer = (rend != null) ? rend : "unknown";
            res.version = (glv != null) ? glv : "unknown";

            int prog = buildProgram(VS_SRC, FS_SRC);
            if (prog == 0) {
                res.error = "shader_compile_failed";
                return res;
            }
            GLES20.glUseProgram(prog);
            GLES20.glViewport(0, 0, W, H);

            float[] quad = new float[] { -1f, -1f, 1f, -1f, -1f, 1f, 1f, 1f };
            FloatBuffer fb = ByteBuffer.allocateDirect(quad.length * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
            fb.put(quad).position(0);

            int aPos = GLES20.glGetAttribLocation(prog, "aPos");
            int uPhase = GLES20.glGetUniformLocation(prog, "uPhase");
            GLES20.glEnableVertexAttribArray(aPos);
            GLES20.glVertexAttribPointer(aPos, 2, GLES20.GL_FLOAT, false, 0, fb);

            // Warmup
            for (int i = 0; i < 8; i++) {
                GLES20.glUniform1f(uPhase, i * 0.1f);
                GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
            }
            GLES20.glFinish();

            // 1. Shader Fillrate: 120 full 512x512 passes (~31.46 MPix)
            final int kPasses = 120;
            long t0 = System.nanoTime();
            for (int i = 0; i < kPasses; i++) {
                GLES20.glUniform1f(uPhase, i * 0.05f);
                GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
            }
            GLES20.glFinish();
            double fillSec = (System.nanoTime() - t0) / 1e9;
            if (fillSec < 0.0005) fillSec = 0.0005;
            res.fillrateMpixPerSec = ((double) kPasses * W * H / 1e6) / fillSec;

            // 2. DrawCall Submission Throughput: 2000 tiny 4x4 draws (measures gfxstream/EGL/GLES IPC!)
            GLES20.glViewport(0, 0, 4, 4);
            final int kDraws = 2000;
            long t1 = System.nanoTime();
            for (int i = 0; i < kDraws; i++) {
                GLES20.glUniform1f(uPhase, i * 0.01f);
                GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
            }
            GLES20.glFinish();
            double drawSec = (System.nanoTime() - t1) / 1e9;
            if (drawSec < 0.0005) drawSec = 0.0005;
            res.drawsKPerSec = (kDraws / 1000.0) / drawSec;

            GLES20.glDeleteProgram(prog);
            res.ok = true;
        } catch (Throwable t) {
            res.error = t.toString();
        } finally {
            try {
                if (dpy != EGL14.EGL_NO_DISPLAY) {
                    EGL14.eglMakeCurrent(dpy, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                    if (surf != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(dpy, surf);
                    if (ctx != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(dpy, ctx);
                    // Never call eglTerminate(EGL_DEFAULT_DISPLAY) inside an Activity:
                    // EGL_DEFAULT_DISPLAY is shared process-wide with HWUI RenderThread.
                }
            } catch (Throwable ignored) {}
        }
        return res;
    }

    private static int compileShader(int type, String src) {
        int s = GLES20.glCreateShader(type);
        GLES20.glShaderSource(s, src);
        GLES20.glCompileShader(s);
        int[] st = new int[1];
        GLES20.glGetShaderiv(s, GLES20.GL_COMPILE_STATUS, st, 0);
        if (st[0] == 0) {
            GLES20.glDeleteShader(s);
            return 0;
        }
        return s;
    }

    private static int buildProgram(String vs, String fs) {
        int v = compileShader(GLES20.GL_VERTEX_SHADER, vs);
        int f = compileShader(GLES20.GL_FRAGMENT_SHADER, fs);
        if (v == 0 || f == 0) return 0;
        int p = GLES20.glCreateProgram();
        GLES20.glAttachShader(p, v);
        GLES20.glAttachShader(p, f);
        GLES20.glLinkProgram(p);
        GLES20.glDeleteShader(v);
        GLES20.glDeleteShader(f);
        int[] st = new int[1];
        GLES20.glGetProgramiv(p, GLES20.GL_LINK_STATUS, st, 0);
        if (st[0] == 0) {
            GLES20.glDeleteProgram(p);
            return 0;
        }
        return p;
    }
}
