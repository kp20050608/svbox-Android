package org.svbox.bench;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.Locale;
import org.json.JSONObject;

public class MainActivity extends Activity {
    private static final String TAG = "SVBoxBench";

    private Handler uiHandler;
    private TextView tvEnv;
    private TextView tvStatus;
    private TextView tvReport;
    private ProgressBar progressBar;
    private Button btnRun;
    private Button btnCopy;
    private Button btnBaseline;
    private Button btnClearBase;
    private TextView tvLabelBadge;

    // Visual Animation Benchmark Tab
    private Button btnTabAnim;
    private Button btnTabBench;
    private LinearLayout animSection;
    private LinearLayout benchSection;
    private AnimBenchView animView;
    private TextView tvAnimSummary;
    private Button btnAnimToggle;
    private Button[] sceneBtns = new Button[3];
    private Button[] loadBtns = new Button[3];
    private boolean showingAnimTab = true;
    private boolean animWasRunningBeforePause = false;

    private volatile boolean running = false;
    private String currentLabel = "android";
    private int currentRound = 1;
    private String lastJson = null;
    private JSONObject baselineJson = null;
    private JSONObject prevRunJson = null;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        uiHandler = new Handler(Looper.getMainLooper());
        loadSavedState();
        buildUi();
        probeEnvironmentAsync();
        handleAutoRunIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleAutoRunIntent(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (showingAnimTab && animView != null && animWasRunningBeforePause) {
            animView.startAnim();
            updateAnimControls();
        }
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (animView != null) {
            animWasRunningBeforePause = animView.isAnimRunning();
            animView.pauseAnim();
        }
    }

    private int dp(int v) {
        float d = getResources().getDisplayMetrics().density;
        return (int) (v * d + 0.5f);
    }

    private Button makeBtn(String text, int bgColor) {
        Button b = new Button(this);
        b.setText(text);
        b.setTextColor(Color.WHITE);
        b.setBackgroundColor(bgColor);
        b.setTextSize(13);
        b.setAllCaps(false);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        lp.setMargins(dp(4), dp(4), dp(4), dp(4));
        b.setLayoutParams(lp);
        return b;
    }

    private void buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(0xFF0F141B);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(14), dp(14), dp(14), dp(24));
        scroll.addView(root);

        TextView title = new TextView(this);
        title.setText("SVBoxBench 跨平台性能测试套件");
        title.setTextColor(0xFFF3F6FA);
        title.setTextSize(19);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView sub = new TextView(this);
        sub.setText("实时动画帧率对比演示 & 16 项同源性能基准（无加速 vs FORT 加速 / 原生直通）");
        sub.setTextColor(0xFF8EA1B8);
        sub.setTextSize(12);
        sub.setPadding(0, dp(2), 0, dp(8));
        root.addView(sub);

        // Top Mode Tab Switcher: Visual Animation Demo vs Full 16-Item Benchmark
        LinearLayout tabRow = new LinearLayout(this);
        tabRow.setOrientation(LinearLayout.HORIZONTAL);
        tabRow.setPadding(0, 0, 0, dp(8));
        btnTabAnim = makeBtn("▶ 实时动画测试 (FPS)", 0xFF0A59F7);
        btnTabAnim.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                switchMainTab(true);
            }
        });
        btnTabBench = makeBtn("全面基准测试 (16 项)", 0xFF263344);
        btnTabBench.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                switchMainTab(false);
            }
        });
        tabRow.addView(btnTabAnim);
        tabRow.addView(btnTabBench);
        root.addView(tabRow);

        // ============================================================
        // TAB 1: Real-Time Visual Animation Benchmark (FPS + HUD)
        // ============================================================
        animSection = new LinearLayout(this);
        animSection.setOrientation(LinearLayout.VERTICAL);

        animView = new AnimBenchView(this);
        LinearLayout.LayoutParams avLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(330));
        avLp.setMargins(0, 0, 0, dp(8));
        animView.setLayoutParams(avLp);
        animView.setStatsListener(new AnimBenchView.StatsListener() {
            @Override
            public void onStatsUpdated(final String summaryLine) {
                uiHandler.post(new Runnable() {
                    @Override
                    public void run() {
                        if (tvAnimSummary != null) {
                            tvAnimSummary.setText(summaryLine);
                        }
                    }
                });
            }
        });
        animSection.addView(animView);

        tvAnimSummary = new TextView(this);
        tvAnimSummary.setBackgroundColor(0xFF151C26);
        tvAnimSummary.setTextColor(0xFFD5E1EE);
        tvAnimSummary.setTextSize(11);
        tvAnimSummary.setTypeface(Typeface.MONOSPACE);
        tvAnimSummary.setPadding(dp(8), dp(6), dp(8), dp(6));
        tvAnimSummary.setText("点击画面可交互扰动 · 切换下方场景/负载即可实时观察 FPS 与渲染耗时");
        animSection.addView(tvAnimSummary);

        // Scene selector row
        LinearLayout sceneRow = new LinearLayout(this);
        sceneRow.setOrientation(LinearLayout.HORIZONTAL);
        sceneRow.setPadding(0, dp(6), 0, 0);
        String[] sceneNames = new String[] {"光影粒子物理", "动态分形", "3D 矩阵星云"};
        for (int i = 0; i < 3; i++) {
            final int sIdx = i;
            Button sb = makeBtn(sceneNames[i], 0xFF263344);
            sb.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    animView.setScene(sIdx);
                    updateAnimControls();
                }
            });
            sceneBtns[i] = sb;
            sceneRow.addView(sb);
        }
        animSection.addView(sceneRow);

        // Load level row
        LinearLayout loadRow = new LinearLayout(this);
        loadRow.setOrientation(LinearLayout.HORIZONTAL);
        String[] loadNames = new String[] {"标准 (280×180)", "高负载 (360×230)", "极限 (480×300)"};
        for (int i = 0; i < 3; i++) {
            final int lIdx = i;
            Button lb = makeBtn(loadNames[i], 0xFF263344);
            lb.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    animView.setLoadLevel(lIdx);
                    updateAnimControls();
                }
            });
            loadBtns[i] = lb;
            loadRow.addView(lb);
        }
        animSection.addView(loadRow);

        // Playback controls row
        LinearLayout animCtrlRow = new LinearLayout(this);
        animCtrlRow.setOrientation(LinearLayout.HORIZONTAL);
        btnAnimToggle = makeBtn("⏸ 暂停动画", 0xFF1F7AE0);
        btnAnimToggle.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (animView.isAnimRunning()) {
                    animView.pauseAnim();
                } else {
                    animView.startAnim();
                }
                updateAnimControls();
            }
        });
        Button btnAnimReset = makeBtn("↺ 重置统计", 0xFF424B57);
        btnAnimReset.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                animView.resetStats();
                tvAnimSummary.setText("已重置帧率统计...");
            }
        });
        Button btnAnimCopy = makeBtn("复制帧率摘要", 0xFF2B6F52);
        btnAnimCopy.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) {
                    cm.setPrimaryClip(ClipData.newPlainText("SVBoxAnim", animView.getSummaryLine()));
                    Toast.makeText(MainActivity.this, "已复制动画帧率摘要", Toast.LENGTH_SHORT).show();
                }
            }
        });
        animCtrlRow.addView(btnAnimToggle);
        animCtrlRow.addView(btnAnimReset);
        animCtrlRow.addView(btnAnimCopy);
        animSection.addView(animCtrlRow);

        TextView animHint = new TextView(this);
        animHint.setTextColor(0xFF8EA1B8);
        animHint.setTextSize(11);
        animHint.setPadding(dp(4), dp(6), dp(4), dp(4));
        animHint.setText("对比方法：所有动画像素着色、3D 矩阵变换与物理碰撞均在未签名原生 .so 中逐帧实时计算。\n在模拟器顶部徽标或菜单切换「FORT 加速 / 无加速」，即可直观录制流畅度与 FPS 曲线对比。");
        animSection.addView(animHint);

        root.addView(animSection);

        // ============================================================
        // TAB 2: Full 16-Item Cross-Platform Benchmark Suite
        // ============================================================
        benchSection = new LinearLayout(this);
        benchSection.setOrientation(LinearLayout.VERTICAL);

        // Environment Card
        tvEnv = new TextView(this);
        tvEnv.setBackgroundColor(0xFF1A222E);
        tvEnv.setTextColor(0xFFD5E1EE);
        tvEnv.setTextSize(12);
        tvEnv.setTypeface(Typeface.MONOSPACE);
        tvEnv.setPadding(dp(10), dp(10), dp(10), dp(10));
        tvEnv.setText("正在探测运行环境...");
        benchSection.addView(tvEnv);

        // Label preset row
        LinearLayout labelRow = new LinearLayout(this);
        labelRow.setOrientation(LinearLayout.HORIZONTAL);
        labelRow.setPadding(0, dp(8), 0, dp(2));
        String[][] presets = new String[][] {
            {"FORT加速", "phone_fort"},
            {"无加速对比", "phone_no_accel"},
            {"原生直通", "pc_native"},
            {"桌易通", "zhuoyitong"}
        };
        for (final String[] p : presets) {
            Button pb = makeBtn(p[0], 0xFF263344);
            pb.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    currentLabel = p[1];
                    updateLabelBadge();
                }
            });
            labelRow.addView(pb);
        }
        benchSection.addView(labelRow);

        tvLabelBadge = new TextView(this);
        tvLabelBadge.setTextColor(0xFF7EC8FF);
        tvLabelBadge.setTextSize(12);
        tvLabelBadge.setPadding(dp(4), dp(2), dp(4), dp(6));
        updateLabelBadge();
        benchSection.addView(tvLabelBadge);

        // Main Action Buttons Row 1
        LinearLayout row1 = new LinearLayout(this);
        row1.setOrientation(LinearLayout.HORIZONTAL);
        btnRun = makeBtn("▶ 开始全项测试", 0xFF1F7AE0);
        btnRun.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                startBenchmark(currentLabel, currentRound, 2);
            }
        });
        btnCopy = makeBtn("复制 JSON", 0xFF2B6F52);
        btnCopy.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                copyLastJson();
            }
        });
        row1.addView(btnRun);
        row1.addView(btnCopy);
        benchSection.addView(row1);

        // Action Buttons Row 2
        LinearLayout row2 = new LinearLayout(this);
        row2.setOrientation(LinearLayout.HORIZONTAL);
        btnBaseline = makeBtn("导入基线 JSON", 0xFF5B489E);
        btnBaseline.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                importBaselineFromClipboard();
            }
        });
        btnClearBase = makeBtn("清除基线", 0xFF424B57);
        btnClearBase.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                baselineJson = null;
                File bf = new File(getFilesDir(), "baseline.json");
                if (bf.exists()) bf.delete();
                updateLabelBadge();
                refreshReportView();
                Toast.makeText(MainActivity.this, "已清除基线", Toast.LENGTH_SHORT).show();
            }
        });
        row2.addView(btnBaseline);
        row2.addView(btnClearBase);
        benchSection.addView(row2);

        // Progress Bar + Status
        progressBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progressBar.setMax(16);
        progressBar.setProgress(0);
        LinearLayout.LayoutParams plp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(12));
        plp.setMargins(0, dp(8), 0, dp(4));
        progressBar.setLayoutParams(plp);
        benchSection.addView(progressBar);

        tvStatus = new TextView(this);
        tvStatus.setTextColor(0xFFFFD166);
        tvStatus.setTextSize(12);
        tvStatus.setText("就绪：点击「开始全项测试」运行 16 项同源性能基准（可对比无加速 / FORT 加速 / 原生直通）");
        tvStatus.setPadding(0, dp(2), 0, dp(8));
        benchSection.addView(tvStatus);

        // Report Display
        tvReport = new TextView(this);
        tvReport.setBackgroundColor(0xFF151C26);
        tvReport.setTextColor(0xFFE6EDF5);
        tvReport.setTextSize(11);
        tvReport.setTypeface(Typeface.MONOSPACE);
        tvReport.setPadding(dp(10), dp(10), dp(10), dp(10));
        tvReport.setGravity(Gravity.TOP | Gravity.START);
        tvReport.setTextIsSelectable(true);
        benchSection.addView(tvReport);

        root.addView(benchSection);

        setContentView(scroll);
        refreshReportView();
        switchMainTab(true);
    }

    private void switchMainTab(boolean animTab) {
        showingAnimTab = animTab;
        animSection.setVisibility(animTab ? View.VISIBLE : View.GONE);
        benchSection.setVisibility(animTab ? View.GONE : View.VISIBLE);
        btnTabAnim.setBackgroundColor(animTab ? 0xFF0A59F7 : 0xFF263344);
        btnTabBench.setBackgroundColor(animTab ? 0xFF263344 : 0xFF0A59F7);
        if (animTab) {
            animView.startAnim();
            animWasRunningBeforePause = true;
        } else {
            animView.pauseAnim();
            animWasRunningBeforePause = false;
        }
        updateAnimControls();
    }

    private void updateAnimControls() {
        if (animView == null) return;
        int curScene = animView.getScene();
        int curLoad = animView.getLoadLevel();
        for (int i = 0; i < 3; i++) {
            if (sceneBtns[i] != null) {
                sceneBtns[i].setBackgroundColor(i == curScene ? 0xFF0A59F7 : 0xFF263344);
            }
            if (loadBtns[i] != null) {
                loadBtns[i].setBackgroundColor(i == curLoad ? 0xFF2B6F52 : 0xFF263344);
            }
        }
        if (btnAnimToggle != null) {
            btnAnimToggle.setText(animView.isAnimRunning() ? "⏸ 暂停动画" : "▶ 继续动画");
            btnAnimToggle.setBackgroundColor(animView.isAnimRunning() ? 0xFF1F7AE0 : 0xFFED6F21);
        }
    }

    private void updateLabelBadge() {
        String baseName = (baselineJson != null) ? baselineJson.optString("label", "baseline") : "未导入";
        String prevName = (prevRunJson != null)
                ? (prevRunJson.optString("label", "prev") + " R" + prevRunJson.optInt("round", 1))
                : "无";
        tvLabelBadge.setText("当前标签: " + currentLabel + " (第 " + currentRound + " 轮) | 基线: "
                + baseName + " | 上轮记录: " + prevName);
    }

    private void probeEnvironmentAsync() {
        new Thread(new Runnable() {
            @Override
            public void run() {
                final StringBuilder sb = new StringBuilder();
                sb.append("Device : ").append(Build.BRAND).append(" ").append(Build.MODEL)
                  .append(" | Android ").append(Build.VERSION.RELEASE)
                  .append(" (API ").append(Build.VERSION.SDK_INT).append(")\n");
                if (!BenchNative.isLoaded()) {
                    sb.append("Native : LOAD FAILED: ").append(BenchNative.getLoadError());
                } else {
                    try {
                        JSONObject env = new JSONObject(BenchNative.nativeProbeEnvJson());
                        int arena = env.optInt("in_4g_arena", 0);
                        sb.append("Kernel : ").append(env.optString("os")).append(" (").append(env.optString("arch")).append(")\n");
                        sb.append("CPU    : ").append(env.optString("cpu")).append(" | HW_SHA2=")
                          .append(env.optInt("hw_sha2") == 1 ? "YES" : "NO").append("\n");
                        sb.append("Arena4G: ").append(arena == 1 ? "ACTIVE (0x1_xxxx_xxxx 零拷贝窗)" : "Host/Native VA")
                          .append(" | code=").append(env.optString("code_addr"))
                          .append(" | malloc=").append(env.optString("malloc_addr")).append("\n");
                        sb.append("Vulkan : ").append(env.optInt("vk_supported") == 1
                                ? (env.optString("vk_device") + " (v" + env.optString("vk_api") + ")")
                                : "不可用/未检测到");
                        if (arena == 1 && "android".equals(currentLabel)) {
                            currentLabel = "phone_fort";
                        }
                    } catch (Throwable t) {
                        sb.append("Probe error: ").append(t);
                    }
                }
                uiHandler.post(new Runnable() {
                    @Override
                    public void run() {
                        tvEnv.setText(sb.toString());
                        updateLabelBadge();
                        if (animView != null) {
                            String banner = sb.toString().contains("ACTIVE") ? "4G Arena · Native .so" : "Native VA · .so";
                            animView.setModeBanner(banner);
                        }
                    }
                });
            }
        }).start();
    }

    private void handleAutoRunIntent(Intent intent) {
        if (intent == null) return;
        String lbl = intent.getStringExtra("label");
        if (lbl != null && lbl.length() > 0) {
            currentLabel = lbl;
            updateLabelBadge();
        }
        int rnd = intent.getIntExtra("round", -1);
        if (rnd > 0) currentRound = rnd;
        int sceneReq = intent.getIntExtra("scene", -1);
        if (sceneReq >= 0 && sceneReq <= 2 && animView != null) {
            animView.setScene(sceneReq);
            updateAnimControls();
        }
        int loadReq = intent.getIntExtra("load", -1);
        if (loadReq >= 0 && loadReq <= 2 && animView != null) {
            animView.setLoadLevel(loadReq);
            updateAnimControls();
        }
        String tabReq = intent.getStringExtra("tab");
        if ("bench".equals(tabReq)) {
            switchMainTab(false);
        } else if ("anim".equals(tabReq)) {
            switchMainTab(true);
        }
        if (intent.getBooleanExtra("autoRun", false)) {
            switchMainTab(false);
            int warmup = intent.getIntExtra("warmup", 2);
            startBenchmark(currentLabel, currentRound, warmup);
        }
    }

    private void startBenchmark(final String label, final int roundIdx, final int warmup) {
        if (running) return;
        if (!BenchNative.isLoaded()) {
            tvStatus.setText("无法运行: JNI 库加载失败: " + BenchNative.getLoadError());
            return;
        }
        running = true;
        btnRun.setEnabled(false);
        btnRun.setBackgroundColor(0xFF3A4E66);
        btnRun.setText("测试运行中...");
        progressBar.setProgress(0);
        tvStatus.setText("[0/16] 正在启动基准测试线程...");

        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    final BenchNative.ProgressCallback pcb = new BenchNative.ProgressCallback() {
                        @Override
                        public void onProgress(final int step, final int total, final String name) {
                            uiHandler.post(new Runnable() {
                                @Override
                                public void run() {
                                    progressBar.setMax(16);
                                    progressBar.setProgress(step);
                                    tvStatus.setText(String.format(Locale.US, "[%d/%d] %s", step, 16, name));
                                }
                            });
                        }
                    };

                    // First run Android Extras (ART / JNI / SQLite / GLES) so we can embed into single JSON
                    BenchNative.AndroidExtras extras = BenchNative.runAndroidExtras(MainActivity.this, new BenchNative.ProgressCallback() {
                        @Override
                        public void onProgress(int step, int total, String name) {
                            pcb.onProgress(step - 12, 16, name);
                        }
                    });
                    String extraJson = BenchNative.formatAndroidExtrasJson(extras);

                    // Then run the 12 shared native C/NEON/Arena/MT/BLR kernels (identical to HarmonyOS Native!)
                    String ioDir = getCacheDir().getAbsolutePath();
                    String json = BenchNative.nativeRunAllJson(
                            ioDir, label, roundIdx, warmup, extraJson,
                            new BenchNative.ProgressCallback() {
                                @Override
                                public void onProgress(int step, int total, String name) {
                                    pcb.onProgress(step + 4, 16, name);
                                }
                            });

                    // Save previous run before overwriting lastJson
                    if (lastJson != null) {
                        try { prevRunJson = new JSONObject(lastJson); } catch (Throwable ignored) {}
                    }
                    lastJson = json;
                    String savedPath = saveReportFiles(label, roundIdx, json);
                    Log.i(TAG, "SVBOX_BENCH_JSON:" + json);
                    Log.i(TAG, "SVBOX_BENCH_SAVED:" + savedPath);

                    final String finalPath = savedPath;
                    uiHandler.post(new Runnable() {
                        @Override
                        public void run() {
                            running = false;
                            btnRun.setEnabled(true);
                            btnRun.setBackgroundColor(0xFF1F7AE0);
                            btnRun.setText("▶ 开始全项测试");
                            progressBar.setProgress(16);
                            currentRound++;
                            updateLabelBadge();
                            tvStatus.setText("测试完成！报告已保存: " + finalPath);
                            refreshReportView();
                        }
                    });
                } catch (final Throwable t) {
                    Log.e(TAG, "Benchmark error", t);
                    uiHandler.post(new Runnable() {
                        @Override
                        public void run() {
                            running = false;
                            btnRun.setEnabled(true);
                            btnRun.setBackgroundColor(0xFF1F7AE0);
                            btnRun.setText("▶ 开始全项测试");
                            tvStatus.setText("测试异常: " + t);
                        }
                    });
                }
            }
        }).start();
    }

    private String saveReportFiles(String label, int roundIdx, String json) {
        writeString(new File(getFilesDir(), "last_run.json"), json);
        File ext = getExternalFilesDir("reports");
        String best = new File(getFilesDir(), "last_run.json").getAbsolutePath();
        if (ext != null) {
            if (!ext.exists()) ext.mkdirs();
            File latest = new File(ext, "latest_bench.json");
            if (writeString(latest, json)) best = latest.getAbsolutePath();
            String safeLbl = label.replaceAll("[^a-zA-Z0-9_-]", "_");
            writeString(new File(ext, "bench_" + safeLbl + "_r" + roundIdx + ".json"), json);
        }
        // Also try /sdcard/Download/SVBoxBench if permitted (handy on 桌易通 / PC)
        try {
            File dl = new File("/sdcard/Download/SVBoxBench");
            if (dl.exists() || dl.mkdirs()) {
                String safeLbl = label.replaceAll("[^a-zA-Z0-9_-]", "_");
                File out = new File(dl, "bench_" + safeLbl + "_r" + roundIdx + ".json");
                if (writeString(out, json)) best = out.getAbsolutePath();
            }
        } catch (Throwable ignored) {}
        return best;
    }

    private static boolean writeString(File f, String s) {
        try (FileOutputStream fos = new FileOutputStream(f)) {
            fos.write(s.getBytes(StandardCharsets.UTF_8));
            fos.write('\n');
            return true;
        } catch (Throwable t) {
            return false;
        }
    }

    private static String readString(File f) {
        if (!f.exists()) return null;
        try (BufferedReader br = new BufferedReader(new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
            StringBuilder sb = new StringBuilder();
            String line;
            while ((line = br.readLine()) != null) sb.append(line);
            return sb.toString();
        } catch (Throwable t) {
            return null;
        }
    }

    private void loadSavedState() {
        String prev = readString(new File(getFilesDir(), "last_run.json"));
        if (prev != null && prev.startsWith("{")) {
            try {
                prevRunJson = new JSONObject(prev);
                lastJson = prev;
                currentRound = prevRunJson.optInt("round", 1) + 1;
            } catch (Throwable ignored) {}
        }
        String base = readString(new File(getFilesDir(), "baseline.json"));
        if (base != null && base.startsWith("{")) {
            try { baselineJson = new JSONObject(base); } catch (Throwable ignored) {}
        }
    }

    private void copyLastJson() {
        if (lastJson == null) {
            Toast.makeText(this, "尚未运行测试", Toast.LENGTH_SHORT).show();
            return;
        }
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("SVBoxBench JSON", lastJson));
            Toast.makeText(this, "已复制 JSON 报告到剪贴板", Toast.LENGTH_SHORT).show();
        }
    }

    private void importBaselineFromClipboard() {
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm == null || !cm.hasPrimaryClip()) {
            Toast.makeText(this, "剪贴板为空", Toast.LENGTH_SHORT).show();
            return;
        }
        CharSequence cs = cm.getPrimaryClip().getItemAt(0).coerceToText(this);
        if (cs == null) return;
        String text = cs.toString().trim();
        try {
            JSONObject obj = new JSONObject(text);
            if (!obj.has("metrics")) {
                Toast.makeText(this, "剪贴板不是有效的 SVBoxBench JSON", Toast.LENGTH_SHORT).show();
                return;
            }
            baselineJson = obj;
            writeString(new File(getFilesDir(), "baseline.json"), text);
            updateLabelBadge();
            refreshReportView();
            Toast.makeText(this, "已导入基线: " + obj.optString("label", "baseline"), Toast.LENGTH_SHORT).show();
        } catch (Throwable t) {
            Toast.makeText(this, "JSON 解析失败", Toast.LENGTH_SHORT).show();
        }
    }

    private String ratioStr(double val, double base, boolean higherIsBetter) {
        if (base <= 0.0 || val <= 0.0) return "";
        double pct = higherIsBetter ? (val / base * 100.0) : (base / val * 100.0);
        return String.format(Locale.US, " [%.1f%%]", pct);
    }

    private String deltaPrevStr(double val, double prev, boolean higherIsBetter) {
        if (prev <= 0.0 || val <= 0.0) return "";
        double spd = higherIsBetter ? (val / prev) : (prev / val);
        return String.format(Locale.US, " (vs上轮 %.2fx)", spd);
    }

    private void addRow(StringBuilder sb, String name, String unit, double val,
                        JSONObject bm, JSONObject pm, String key, boolean higherIsBetter) {
        double bv = (bm != null) ? bm.optDouble(key, 0.0) : 0.0;
        double pv = (pm != null && pm != bm) ? pm.optDouble(key, 0.0) : 0.0;
        sb.append(String.format(Locale.US, "  %-22s %8.2f %-6s%s%s\n",
                name, val, unit,
                ratioStr(val, bv, higherIsBetter),
                deltaPrevStr(val, pv, higherIsBetter)));
    }

    private void refreshReportView() {
        if (lastJson == null) {
            tvReport.setText("暂无测试结果。\n\n使用说明:\n"
                    + "1. 在鸿蒙端运行 ./svbox_bench_ohos 生成原生基线 JSON\n"
                    + "2. 复制该 JSON，点击上方「导入基线 JSON」\n"
                    + "3. 在 桌易通 / 原生直通 / 手机模式 下点击「开始全项测试」即可直观看到相当于鸿蒙原生的 % 比例！");
            return;
        }
        try {
            JSONObject cur = new JSONObject(lastJson);
            JSONObject m = cur.getJSONObject("metrics");
            JSONObject env = cur.getJSONObject("env");
            JSONObject and = cur.optJSONObject("android");
            JSONObject bm = (baselineJson != null) ? baselineJson.optJSONObject("metrics") : null;
            JSONObject ba = (baselineJson != null) ? baselineJson.optJSONObject("android") : null;
            JSONObject pm = (prevRunJson != null && prevRunJson != cur) ? prevRunJson.optJSONObject("metrics") : null;

            StringBuilder sb = new StringBuilder();
            sb.append("=== 报告: ").append(cur.optString("label")).append(" (Round ").append(cur.optInt("round")).append(")");
            if (baselineJson != null) sb.append(" vs 基线 ").append(baselineJson.optString("label"));
            sb.append(" ===\n\n");

            sb.append("[A. 系统 / 内存 / 存储 I/O]\n");
            addRow(sb, "CPU SHA-256 (128M)", "MB/s", m.optDouble("cpu_sha256_mbps"), bm, pm, "cpu_sha256_mbps", true);
            addRow(sb, "内存带宽 (1024M)", "GB/s", m.optDouble("mem_bw_gbps"), bm, pm, "mem_bw_gbps", true);
            addRow(sb, "顺序写+fsync (32M)", "MB/s", m.optDouble("io_seq_write_mbps"), bm, pm, "io_seq_write_mbps", true);
            addRow(sb, "顺序读 (32M)", "MB/s", m.optDouble("io_seq_read_mbps"), bm, pm, "io_seq_read_mbps", true);
            addRow(sb, "高频小文件 (100)", "ops/s", m.optDouble("io_small_files_ops"), bm, pm, "io_small_files_ops", true);

            sb.append("\n[B. 未签名 .so 加速 (FORT Wasm AOT / MT-SB / 4核 / BLR)]\n");
            addRow(sb, "整数密集计算 (4M)", "ms", m.optDouble("so_int_alu_ms"), bm, pm, "so_int_alu_ms", false);
            addRow(sb, "FP32 4x4 矩阵 (2M)", "ms", m.optDouble("so_fp_matrix_ms"), bm, pm, "so_fp_matrix_ms", false);
            addRow(sb, "NEON FP32 向量", "ms", m.optDouble("so_neon_f32_ms"), bm, pm, "so_neon_f32_ms", false);
            addRow(sb, "NEON 音视频 SAD", "ms", m.optDouble("so_neon_codec_ms"), bm, pm, "so_neon_codec_ms", false);
            addRow(sb, "4核并行计算 (4T)", "ms", m.optDouble("so_mt_4t_ms"), bm, pm, "so_mt_4t_ms", false);
            sb.append(String.format(Locale.US, "  %-22s %8.2fx (1T=%.1fms -> 4T=%.1fms)\n",
                    "多核扩展加速比", m.optDouble("so_mt_scaling"),
                    m.optDouble("so_mt_1t_ms"), m.optDouble("so_mt_4t_ms")));
            addRow(sb, "虚函数表 BLR (1M)", "ms", m.optDouble("so_indirect_blr_ms"), bm, pm, "so_indirect_blr_ms", false);

            sb.append("\n[C. 4 GiB 零拷贝 Arena (Fix #1 + Fix #2 + 内联 libc)]\n");
            addRow(sb, "Arena malloc/free", "ms", m.optDouble("arena_malloc_ops_ms"), bm, pm, "arena_malloc_ops_ms", false);
            addRow(sb, "malloc 指针追逐", "ms", m.optDouble("arena_malloc_walk_ms"), bm, pm, "arena_malloc_walk_ms", false);
            sb.append(String.format(Locale.US, "  %-22s %s (%s)\n", "Fix #2 malloc 落窗",
                    m.optInt("arena_malloc_in_4g") == 1 ? "YES (4GiB Arena)" : "NO (Host VA)",
                    cur.optJSONObject("ptrs").optString("malloc_first")));
            addRow(sb, "mmap(hint) 堆扫描", "ms", m.optDouble("arena_mmap_walk_ms"), bm, pm, "arena_mmap_walk_ms", false);
            sb.append(String.format(Locale.US, "  %-22s 连续 %d/%d | 落窗=%s\n", "Fix #1 mmap(hint)",
                    m.optInt("arena_mmap_contig"), Math.max(0, m.optInt("arena_mmap_chunks") - 1),
                    m.optInt("arena_mmap_in_4g") == 1 ? "YES" : "NO"));
            addRow(sb, "Arena memcpy (512M)", "GB/s", m.optDouble("arena_memcpy_gbps"), bm, pm, "arena_memcpy_gbps", true);

            if (and != null) {
                sb.append("\n[D. Android ART / JNI / SQLite / GPU]\n");
                addRow(sb, "ART Java 计算 (20M)", "ms", and.optDouble("art_java_ms"), ba, null, "art_java_ms", false);
                addRow(sb, "JNI 桥接 (200K次)", "ms", and.optDouble("jni_200k_ms"), ba, null, "jni_200k_ms", false);
                addRow(sb, "SQLite 200 事务", "tx/s", and.optDouble("sqlite_tx_per_sec"), ba, null, "sqlite_tx_per_sec", true);
                addRow(sb, "GLES 填充率", "MPix/s", and.optDouble("gles_fill_mpix_s"), ba, null, "gles_fill_mpix_s", true);
                addRow(sb, "GLES DrawCall", "k/s", and.optDouble("gles_draws_k_s"), ba, null, "gles_draws_k_s", true);
                sb.append("  EGL Renderer : ").append(and.optString("gles_renderer")).append("\n");
            }
            sb.append("  Vulkan GPU   : ").append(env.optInt("vk_supported") == 1
                    ? (env.optString("vk_device") + " v" + env.optString("vk_api")) : "不可用").append("\n");

            // Checksum Verification vs Baseline
            if (baselineJson != null && baselineJson.has("checksums") && cur.has("checksums")) {
                JSONObject c1 = cur.getJSONObject("checksums");
                JSONObject c0 = baselineJson.getJSONObject("checksums");
                String[] keys = new String[] {
                    "sha256", "int_alu", "fp_matrix", "neon_f32", "neon_codec",
                    "mt_4t", "indirect_blr", "arena_malloc", "arena_mmap"
                };
                int match = 0;
                for (String k : keys) {
                    if (c1.optString(k).equals(c0.optString(k))) match++;
                }
                sb.append(String.format(Locale.US, "\n[校验和逐位比对 vs 基线]: %d/%d %s\n",
                        match, keys.length, (match == keys.length ? "100% BIT-EXACT PASS" : "MISMATCH")));
            }
            tvReport.setText(sb.toString());
        } catch (Throwable t) {
            tvReport.setText("渲染报告失败: " + t + "\n" + lastJson);
        }
    }
}
