package org.svbox.bench;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.MotionEvent;
import android.view.View;
import java.util.Arrays;
import java.util.Locale;

/**
 * Real-time visual animation benchmark view driven by unsigned native ARM64 .so
 * (libsvbox_bench_jni.so). Renders live scenes + crisp HUD (Giant FPS, Native ms,
 * Avg FPS, 1% Low FPS, MPix/s, and rolling 90-frame FPS graph) directly on Canvas
 * so JIT ON vs No-Accel comparisons are immediately visible in screen recordings.
 */
public final class AnimBenchView extends View {
    public interface StatsListener {
        void onStatsUpdated(String summaryLine);
    }

    private static final int HIST_LEN = 90;
    private static final int[][] LOAD_DIMS = new int[][] {
        {280, 180}, // Standard (Default: 45-60 FPS w/ FORT vs 3-6 FPS No-Accel)
        {360, 230}, // High
        {480, 300}, // Ultra
    };

    private int scene = 0;      // 0: Plasma+Physics, 1: Julia Fractal, 2: 3D Matrix Galaxy
    private int loadLevel = 0;  // Default: Standard (best recording contrast)
    private boolean running = false;
    private String modeBanner = "ARM64 Native .so";

    private int bufW = 280;
    private int bufH = 180;
    private int[] pixels = null;
    private Bitmap bitmap = null;
    private final float[] nativeStats = new float[2];

    private long startNs = 0L;
    private long lastFrameNs = 0L;
    private long totalFrames = 0L;
    private double emaFps = 0.0;
    private double lastFrameMs = 0.0;
    private double lastNativeMs = 0.0;
    private double avgFps = 0.0;
    private double low1Fps = 0.0;
    private double mpixPerSec = 0.0;

    private final float[] fpsHist = new float[HIST_LEN];
    private final float[] msRing = new float[120];
    private int histPos = 0;
    private int histCount = 0;
    private int msPos = 0;
    private int msCount = 0;
    private long lastSummaryNs = 0L;

    private float touchX = -1.0f;
    private float touchY = -1.0f;

    private final Paint pBmp = new Paint();
    private final Paint pPanel = new Paint();
    private final Paint pBorder = new Paint();
    private final Paint pText = new Paint();
    private final Paint pLine = new Paint();
    private final Paint pFill = new Paint();
    private final Paint pGuide = new Paint();
    private final Rect srcRect = new Rect();
    private final Rect dstRect = new Rect();
    private final RectF cardRect = new RectF();
    private final Path graphPath = new Path();
    private final Path fillPath = new Path();

    private StatsListener statsListener = null;

    public AnimBenchView(Context context) {
        super(context);
        pBmp.setFilterBitmap(true);
        pPanel.setStyle(Paint.Style.FILL);
        pPanel.setAntiAlias(true);
        pBorder.setStyle(Paint.Style.STROKE);
        pBorder.setAntiAlias(true);
        pText.setAntiAlias(true);
        pLine.setStyle(Paint.Style.STROKE);
        pLine.setAntiAlias(true);
        pFill.setStyle(Paint.Style.FILL);
        pFill.setAntiAlias(true);
        pGuide.setStyle(Paint.Style.STROKE);
        pGuide.setAntiAlias(true);
        ensureBuffer();
    }

    public void setStatsListener(StatsListener l) {
        this.statsListener = l;
    }

    public void setModeBanner(String banner) {
        this.modeBanner = (banner != null && banner.length() > 0) ? banner : "ARM64 Native .so";
        invalidate();
    }

    public int getScene() { return scene; }
    public int getLoadLevel() { return loadLevel; }
    public boolean isAnimRunning() { return running; }

    public void setScene(int s) {
        if (s < 0 || s > 2) s = 0;
        this.scene = s;
        resetStats();
    }

    public void setLoadLevel(int lvl) {
        if (lvl < 0) lvl = 0;
        if (lvl > 2) lvl = 2;
        this.loadLevel = lvl;
        ensureBuffer();
        resetStats();
    }

    public void startAnim() {
        if (running) return;
        running = true;
        if (startNs == 0L) {
            startNs = System.nanoTime();
        }
        lastFrameNs = System.nanoTime();
        invalidate();
    }

    public void pauseAnim() {
        running = false;
        invalidate();
    }

    public void resetStats() {
        startNs = System.nanoTime();
        lastFrameNs = startNs;
        totalFrames = 0L;
        emaFps = 0.0;
        lastFrameMs = 0.0;
        lastNativeMs = 0.0;
        avgFps = 0.0;
        low1Fps = 0.0;
        mpixPerSec = 0.0;
        histPos = 0;
        histCount = 0;
        msPos = 0;
        msCount = 0;
        Arrays.fill(fpsHist, 0.0f);
        Arrays.fill(msRing, 0.0f);
        invalidate();
    }

    private boolean nativeBufReady = false;

    private void ensureBuffer() {
        int nw = LOAD_DIMS[loadLevel][0];
        int nh = LOAD_DIMS[loadLevel][1];
        if (pixels == null || bufW != nw || bufH != nh || !nativeBufReady) {
            bufW = nw;
            bufH = nh;
            pixels = new int[bufW * bufH];
            if (bitmap != null) {
                bitmap.recycle();
            }
            bitmap = Bitmap.createBitmap(bufW, bufH, Bitmap.Config.ARGB_8888);
            if (BenchNative.isLoaded()) {
                BenchNative.nativePrepareAnimBuf(bufW, bufH);
                nativeBufReady = true;
            }
        }
    }

    public String getSceneTitle() {
        if (scene == 1) return "动态朱利亚分形 (FP32 迭代)";
        if (scene == 2) return "3D 矩阵星云 (4×4 矩阵 + 粒子)";
        return "光影等离子 + 3D 物理碰撞球";
    }

    public String getLoadTitle() {
        if (loadLevel == 0) return "标准";
        if (loadLevel == 2) return "极限";
        return "高负载";
    }

    public String getSummaryLine() {
        return String.format(
                Locale.US,
                "[%s | %s %dx%d] 实时 %.1f FPS | 平均 %.1f FPS | 1%% Low %.1f FPS | 渲染 %.1f ms | %.2f MPix/s | 共 %d 帧",
                getSceneTitle(), getLoadTitle(), bufW, bufH,
                emaFps, avgFps, low1Fps, lastNativeMs, mpixPerSec, totalFrames);
    }

    @Override
    public boolean onTouchEvent(MotionEvent ev) {
        int act = ev.getAction();
        int vw = getWidth();
        int vh = getHeight();
        if (vw > 0 && vh > 0) {
            if (act == MotionEvent.ACTION_DOWN || act == MotionEvent.ACTION_MOVE) {
                touchX = Math.max(0.0f, Math.min(1.0f, ev.getX() / (float) vw));
                touchY = Math.max(0.0f, Math.min(1.0f, ev.getY() / (float) vh));
                return true;
            } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
                touchX = -1.0f;
                touchY = -1.0f;
                return true;
            }
        }
        return super.onTouchEvent(ev);
    }

    private float dp(float v) {
        return v * getResources().getDisplayMetrics().density;
    }

    private int fpsColor(double fps) {
        if (fps >= 30.0) return 0xFF22E58A; // Emerald green: smooth
        if (fps >= 15.0) return 0xFFFFB74D; // Amber: moderate
        return 0xFFFF5252;                  // Red: choppy
    }

    private String fluencyLabel(double fps) {
        if (fps >= 45.0) return "丝滑流畅";
        if (fps >= 30.0) return "流畅运行";
        if (fps >= 15.0) return "轻微掉帧";
        return "严重卡顿";
    }

    @Override
    protected void onDraw(Canvas canvas) {
        int vw = getWidth();
        int vh = getHeight();
        if (vw <= 0 || vh <= 0) return;

        ensureBuffer();

        if (running && BenchNative.isLoaded()) {
            long nowNs = System.nanoTime();
            if (startNs == 0L) startNs = nowNs;
            int timeMs = (int) ((nowNs - startNs) / 1_000_000L);
            int tx1 = (touchX >= 0.0f) ? (int) (touchX * 1000.0f) : -1;
            int ty1 = (touchY >= 0.0f) ? (int) (touchY * 1000.0f) : -1;

            long c0 = System.nanoTime();
            if (scene == 1) {
                BenchNative.nativeComputeJulia(bufW, bufH, loadLevel, timeMs, tx1, ty1);
            } else if (scene == 2) {
                BenchNative.nativeComputeGalaxy(bufW, bufH, loadLevel, timeMs, tx1, ty1);
            } else {
                BenchNative.nativeComputePlasma(bufW, bufH, loadLevel, timeMs, tx1, ty1);
            }
            long c1 = System.nanoTime();
            nativeStats[0] = (float) ((c1 - c0) * 1e-6);
            BenchNative.nativeCopyAnimBuf(pixels, bufW * bufH);
            bitmap.setPixels(pixels, 0, bufW, 0, 0, bufW, bufH);

            long endNs = System.nanoTime();
            double frameMs = (lastFrameNs > 0L) ? ((endNs - lastFrameNs) * 1e-6) : nativeStats[0];
            if (frameMs < 0.5) frameMs = 0.5;
            lastFrameNs = endNs;
            lastFrameMs = frameMs;
            lastNativeMs = nativeStats[0];

            double instFps = 1000.0 / frameMs;
            if (instFps > 120.0) instFps = 120.0;
            if (totalFrames == 0L) {
                emaFps = instFps;
            } else {
                emaFps = emaFps * 0.82 + instFps * 0.18;
            }
            totalFrames++;

            double totalSec = (endNs - startNs) * 1e-9;
            if (totalSec > 0.05) {
                avgFps = (double) totalFrames / totalSec;
            }
            mpixPerSec = (lastNativeMs > 0.05) ? ((bufW * (double) bufH) / (lastNativeMs * 1000.0)) : 0.0;

            fpsHist[histPos] = (float) instFps;
            histPos = (histPos + 1) % HIST_LEN;
            if (histCount < HIST_LEN) histCount++;

            msRing[msPos] = (float) frameMs;
            msPos = (msPos + 1) % msRing.length;
            if (msCount < msRing.length) msCount++;

            if (msCount >= 5) {
                float[] sorted = new float[msCount];
                System.arraycopy(msRing, 0, sorted, 0, msCount);
                Arrays.sort(sorted);
                int idx99 = Math.min(msCount - 1, Math.max(0, (int) (msCount * 0.95f)));
                double slowMs = sorted[idx99];
                low1Fps = (slowMs > 0.5) ? (1000.0 / slowMs) : emaFps;
            } else {
                low1Fps = emaFps;
            }

            if (statsListener != null && (endNs - lastSummaryNs) > 350_000_000L) {
                lastSummaryNs = endNs;
                statsListener.onStatsUpdated(getSummaryLine());
            }
        }

        // 1. Draw rendered animation bitmap full-bleed
        if (bitmap != null) {
            srcRect.set(0, 0, bufW, bufH);
            dstRect.set(0, 0, vw, vh);
            canvas.drawBitmap(bitmap, srcRect, dstRect, pBmp);
        } else {
            canvas.drawColor(0xFF0A0F18);
        }

        float pad = dp(10);
        float r = dp(10);

        // 2. Top-Left Giant Live FPS HUD Card
        int fCol = fpsColor(emaFps);
        float leftCardW = dp(148);
        float leftCardH = dp(82);
        cardRect.set(pad, pad, pad + leftCardW, pad + leftCardH);
        pPanel.setColor(0xC80B1018);
        canvas.drawRoundRect(cardRect, r, r, pPanel);
        pBorder.setColor(fCol);
        pBorder.setStrokeWidth(dp(1.6f));
        canvas.drawRoundRect(cardRect, r, r, pBorder);

        pText.setTypeface(Typeface.DEFAULT_BOLD);
        pText.setColor(fCol);
        pText.setTextSize(dp(30));
        String fpsStr = String.format(Locale.US, "%.1f", emaFps);
        canvas.drawText(fpsStr, pad + dp(10), pad + dp(38), pText);

        pText.setTextSize(dp(13));
        pText.setColor(0xFFD5E1EE);
        canvas.drawText("FPS", pad + dp(102), pad + dp(36), pText);

        pText.setTextSize(dp(12));
        pText.setColor(fCol);
        canvas.drawText(
                running ? fluencyLabel(emaFps) : "已暂停",
                pad + dp(10), pad + dp(58), pText);

        pText.setTypeface(Typeface.MONOSPACE);
        pText.setTextSize(dp(10));
        pText.setColor(0xFF9EB3C8);
        canvas.drawText(modeBanner, pad + dp(10), pad + dp(73), pText);

        // 3. Top-Right Detailed Frame Telemetry Card
        float rightCardW = Math.min(dp(196), Math.max(dp(150), vw - leftCardW - pad * 3));
        float rightCardH = dp(82);
        float rx0 = vw - pad - rightCardW;
        cardRect.set(rx0, pad, vw - pad, pad + rightCardH);
        pPanel.setColor(0xC80B1018);
        canvas.drawRoundRect(cardRect, r, r, pPanel);
        pBorder.setColor(0x55FFFFFF);
        pBorder.setStrokeWidth(dp(1.0f));
        canvas.drawRoundRect(cardRect, r, r, pBorder);

        pText.setTypeface(Typeface.MONOSPACE);
        pText.setTextSize(dp(10.5f));
        float tx = rx0 + dp(9);
        float ty0 = pad + dp(16);
        float lh = dp(14.5f);
        pText.setColor(0xFFEBF3FC);
        canvas.drawText(String.format(Locale.US, "渲染耗时: %6.1f ms", lastNativeMs), tx, ty0, pText);
        canvas.drawText(String.format(Locale.US, "帧间隔  : %6.1f ms", lastFrameMs), tx, ty0 + lh, pText);
        pText.setColor(0xFF8BE9FD);
        canvas.drawText(String.format(Locale.US, "平均/低 : %4.1f / %4.1f", avgFps, low1Fps), tx, ty0 + lh * 2, pText);
        pText.setColor(0xFFFFD166);
        canvas.drawText(String.format(Locale.US, "算力吞吐: %5.2f MP/s", mpixPerSec), tx, ty0 + lh * 3, pText);
        pText.setColor(0xFF9EB3C8);
        canvas.drawText(String.format(Locale.US, "%dx%d · #%d", bufW, bufH, totalFrames), tx, ty0 + lh * 4, pText);

        // 4. Bottom Live Rolling FPS Waveform Graph
        float graphH = dp(64);
        float gx0 = pad;
        float gy0 = vh - pad - graphH;
        float gx1 = vw - pad;
        float gy1 = vh - pad;
        cardRect.set(gx0, gy0, gx1, gy1);
        pPanel.setColor(0xBA0B1018);
        canvas.drawRoundRect(cardRect, r, r, pPanel);
        pBorder.setColor(0x44FFFFFF);
        pBorder.setStrokeWidth(dp(0.9f));
        canvas.drawRoundRect(cardRect, r, r, pBorder);

        float plotL = gx0 + dp(34);
        float plotR = gx1 - dp(8);
        float plotT = gy0 + dp(10);
        float plotB = gy1 - dp(8);
        float plotW = Math.max(10.0f, plotR - plotL);
        float plotH = Math.max(10.0f, plotB - plotT);
        float maxScaleFps = 65.0f;

        // Guide lines at 60 FPS and 30 FPS
        pGuide.setColor(0x38FFFFFF);
        pGuide.setStrokeWidth(dp(0.8f));
        float y60 = plotB - (60.0f / maxScaleFps) * plotH;
        float y30 = plotB - (30.0f / maxScaleFps) * plotH;
        canvas.drawLine(plotL, y60, plotR, y60, pGuide);
        canvas.drawLine(plotL, y30, plotR, y30, pGuide);

        pText.setTypeface(Typeface.MONOSPACE);
        pText.setTextSize(dp(9));
        pText.setColor(0xAA9EB3C8);
        canvas.drawText("60", gx0 + dp(8), y60 + dp(3), pText);
        canvas.drawText("30", gx0 + dp(8), y30 + dp(3), pText);
        canvas.drawText("0",  gx0 + dp(12), plotB + dp(2), pText);

        if (histCount >= 2) {
            graphPath.reset();
            fillPath.reset();
            int startIdx = (histCount < HIST_LEN) ? 0 : histPos;
            float dxStep = plotW / (float) (HIST_LEN - 1);
            float firstX = plotL;
            float lastX = plotL;
            for (int i = 0; i < histCount; i++) {
                float val = fpsHist[(startIdx + i) % HIST_LEN];
                if (val > maxScaleFps) val = maxScaleFps;
                if (val < 0.0f) val = 0.0f;
                float x = plotL + (float) (i + (HIST_LEN - histCount)) * dxStep;
                float y = plotB - (val / maxScaleFps) * plotH;
                if (i == 0) {
                    firstX = x;
                    graphPath.moveTo(x, y);
                    fillPath.moveTo(x, plotB);
                    fillPath.lineTo(x, y);
                } else {
                    graphPath.lineTo(x, y);
                    fillPath.lineTo(x, y);
                }
                lastX = x;
            }
            fillPath.lineTo(lastX, plotB);
            fillPath.close();

            pFill.setColor((fCol & 0x00FFFFFF) | 0x3A000000);
            canvas.drawPath(fillPath, pFill);

            pLine.setColor(fCol);
            pLine.setStrokeWidth(dp(2.0f));
            canvas.drawPath(graphPath, pLine);
        }

        if (running) {
            postInvalidate();
        }
    }
}
