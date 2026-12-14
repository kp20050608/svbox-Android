package org.svbox.bench;

import android.content.Context;
import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;
import android.os.Build;
import java.io.File;

public final class BenchNative {
    public interface ProgressCallback {
        void onProgress(int step, int total, String name);
    }

    public static final class AndroidExtras {
        public double artJavaMs;
        public long artJavaChk;
        public double jni200kMs;
        public double jniCallsPerSec;
        public double sqlite200TxMs;
        public double sqliteTxPerSec;
        public GlesBench.GlesResult gles;
    }

    private static volatile boolean sLoaded = false;
    private static volatile String sLoadError = null;

    static {
        try {
            System.loadLibrary("svbox_bench_jni");
            sLoaded = true;
        } catch (Throwable t) {
            sLoadError = t.toString();
        }
    }

    public static boolean isLoaded() {
        return sLoaded;
    }

    public static String getLoadError() {
        return sLoadError;
    }

    public static native String nativeProbeEnvJson();

    public static native String nativeRunAllJson(
            String ioDir, String label, int roundIdx, int warmupRuns,
            String extraJsonFields, ProgressCallback cb);

    public static native long nativeJniPing(long x);

    public static native int nativePrepareAnimBuf(int w, int h);
    public static native int nativeComputePlasma(int w, int h, int load, int timeMs, int tx1000, int ty1000);
    public static native int nativeComputeJulia(int w, int h, int load, int timeMs, int tx1000, int ty1000);
    public static native int nativeComputeGalaxy(int w, int h, int load, int timeMs, int tx1000, int ty1000);
    public static native int nativeCopyAnimBuf(int[] pixels, int count);

    public static native int nativeRenderAnimFrame(
            int[] pixels, int w, int h, int scene, int loadLevel,
            float timeSec, float touchX, float touchY, float[] statsOut);

    public static AndroidExtras runAndroidExtras(Context ctx, ProgressCallback cb) {
        AndroidExtras ex = new AndroidExtras();

        // 13. Java/ART Compute (tests signed libart.so JIT/AOT in Tier 1S vs 桌易通 vs PC)
        if (cb != null) cb.onProgress(13, 16, "ART Java Compute (20M ops)");
        long warm = runArtKernel(2000000);
        long bestArtNs = Long.MAX_VALUE;
        long artChk = warm;
        for (int r = 0; r < 3; r++) {
            long t0 = System.nanoTime();
            artChk = runArtKernel(20000000);
            long dt = System.nanoTime() - t0;
            if (dt < bestArtNs) bestArtNs = dt;
        }
        ex.artJavaMs = bestArtNs / 1e6;
        ex.artJavaChk = artChk;

        // 14. JNI Bridge Round-Trip (200k calls: signed ART -> unsigned .so callsite trampoline!)
        if (cb != null) cb.onProgress(14, 16, "JNI Bridge Throughput (200K calls)");
        long jv = 0x12345678L;
        for (int i = 0; i < 20000; i++) jv = nativeJniPing(jv);
        long bestJniNs = Long.MAX_VALUE;
        for (int r = 0; r < 3; r++) {
            long t0 = System.nanoTime();
            for (int i = 0; i < 200000; i++) {
                jv = nativeJniPing(jv);
            }
            long dt = System.nanoTime() - t0;
            if (dt < bestJniNs) bestJniNs = dt;
        }
        ex.jni200kMs = bestJniNs / 1e6;
        ex.jniCallsPerSec = (ex.jni200kMs > 0.01) ? (200000.0 * 1000.0 / ex.jni200kMs) : 0.0;

        // 15. SQLite 200 Small Transactions (real-world Android DB + journal I/O)
        if (cb != null) cb.onProgress(15, 16, "SQLite 200 Transactions (I/O)");
        ex.sqlite200TxMs = runSqliteBench(ctx);
        ex.sqliteTxPerSec = (ex.sqlite200TxMs > 0.1) ? (200.0 * 1000.0 / ex.sqlite200TxMs) : 0.0;

        // 16. Offscreen EGL14 + OpenGL ES 2.0/3.0 GPU Benchmark
        if (cb != null) cb.onProgress(16, 16, "OpenGL ES GPU Fillrate & DrawCalls");
        ex.gles = GlesBench.run();

        return ex;
    }

    private static long runArtKernel(int iters) {
        long h = 0x123456789abcdef0L;
        long a = 0x9e3779b97f4a7c15L;
        double fp = 1.0001;
        for (int i = 0; i < iters; i++) {
            a = (a ^ (h >>> 7)) * 0x2545f4914f6cdd1dL + i;
            h += (a ^ (a >>> 17));
            if ((i & 15) == 0) {
                fp = fp * 1.000001 + (a & 255) * 0.0001;
            }
        }
        return h ^ Double.doubleToRawLongBits(fp);
    }

    private static double runSqliteBench(Context ctx) {
        File dbFile = new File(ctx.getCacheDir(), "svbox_bench_tmp.db");
        if (dbFile.exists()) dbFile.delete();
        File wal = new File(ctx.getCacheDir(), "svbox_bench_tmp.db-wal");
        File shm = new File(ctx.getCacheDir(), "svbox_bench_tmp.db-shm");
        File jrn = new File(ctx.getCacheDir(), "svbox_bench_tmp.db-journal");
        if (wal.exists()) wal.delete();
        if (shm.exists()) shm.delete();
        if (jrn.exists()) jrn.delete();

        SQLiteDatabase db = null;
        try {
            db = SQLiteDatabase.openOrCreateDatabase(dbFile, null);
            Cursor pm = db.rawQuery("PRAGMA journal_mode=WAL;", null);
            if (pm != null) pm.close();
            db.execSQL("PRAGMA synchronous=NORMAL;");
            db.execSQL("CREATE TABLE kv (k INTEGER PRIMARY KEY, v TEXT);");
            long t0 = System.nanoTime();
            for (int i = 0; i < 200; i++) {
                db.beginTransaction();
                try {
                    db.execSQL("INSERT OR REPLACE INTO kv(k, v) VALUES(" + i + ", 'svbox_val_" + i + "');");
                    db.setTransactionSuccessful();
                } finally {
                    db.endTransaction();
                }
            }
            Cursor c = db.rawQuery("SELECT COUNT(*) FROM kv;", null);
            if (c != null) {
                c.moveToFirst();
                c.close();
            }
            long dt = System.nanoTime() - t0;
            return dt / 1e6;
        } catch (Throwable t) {
            return -1.0;
        } finally {
            if (db != null) {
                try { db.close(); } catch (Throwable ignored) {}
            }
            if (dbFile.exists()) dbFile.delete();
            if (wal.exists()) wal.delete();
            if (shm.exists()) shm.delete();
            if (jrn.exists()) jrn.delete();
        }
    }

    public static String escapeJson(String s) {
        if (s == null) return "";
        StringBuilder sb = new StringBuilder(s.length() + 8);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '"' || c == '\\') {
                sb.append('\\').append(c);
            } else if (c >= 0x20 && c < 0x7f) {
                sb.append(c);
            } else {
                sb.append(' ');
            }
        }
        return sb.toString();
    }

    public static String formatAndroidExtrasJson(AndroidExtras ex) {
        String glRend = (ex.gles != null) ? escapeJson(ex.gles.renderer) : "none";
        String glVer = (ex.gles != null) ? escapeJson(ex.gles.version) : "none";
        double fill = (ex.gles != null) ? ex.gles.fillrateMpixPerSec : 0.0;
        double draws = (ex.gles != null) ? ex.gles.drawsKPerSec : 0.0;
        int glesOk = (ex.gles != null && ex.gles.ok) ? 1 : 0;

        return "\"android\":{"
                + "\"sdk\":" + Build.VERSION.SDK_INT + ","
                + "\"release\":\"" + escapeJson(Build.VERSION.RELEASE) + "\","
                + "\"model\":\"" + escapeJson(Build.MODEL) + "\","
                + "\"brand\":\"" + escapeJson(Build.BRAND) + "\","
                + "\"abi\":\"" + escapeJson(Build.SUPPORTED_ABIS != null && Build.SUPPORTED_ABIS.length > 0 ? Build.SUPPORTED_ABIS[0] : "arm64-v8a") + "\","
                + "\"art_java_ms\":" + String.format(java.util.Locale.US, "%.3f", ex.artJavaMs) + ","
                + "\"jni_200k_ms\":" + String.format(java.util.Locale.US, "%.3f", ex.jni200kMs) + ","
                + "\"jni_calls_per_sec\":" + String.format(java.util.Locale.US, "%.0f", ex.jniCallsPerSec) + ","
                + "\"sqlite_200tx_ms\":" + String.format(java.util.Locale.US, "%.2f", ex.sqlite200TxMs) + ","
                + "\"sqlite_tx_per_sec\":" + String.format(java.util.Locale.US, "%.1f", ex.sqliteTxPerSec) + ","
                + "\"gles_ok\":" + glesOk + ","
                + "\"gles_renderer\":\"" + glRend + "\","
                + "\"gles_version\":\"" + glVer + "\","
                + "\"gles_fill_mpix_s\":" + String.format(java.util.Locale.US, "%.1f", fill) + ","
                + "\"gles_draws_k_s\":" + String.format(java.util.Locale.US, "%.2f", draws)
                + "}";
    }
}
