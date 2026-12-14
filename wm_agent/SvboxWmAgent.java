/* SPDX-License-Identifier: MIT */
package org.svbox.wm;

import android.app.ActivityManager;
import android.app.TaskStackListener;
import android.content.ComponentName;
import android.hardware.display.IVirtualDisplayCallback;
import android.view.Surface;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Base64;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Resident Android 14 multi-display, app-metadata, and cross-app task-routing agent.
 * Runs inside the container via app_process64 with zero modifications to read-only rootfs14/.
 */
public class SvboxWmAgent {
    static {
        String libDir = System.getProperty("svbox.jni.dir", "/svbox/bin");
        System.load(libDir + "/libsvbox_wm_jni.so");
    }

    private static native long nativeCreateReader(int slot, int width, int height, String presentSock);
    private static native Surface nativeGetReaderSurface(long handle);
    private static native long nativeGetReaderFrames(long handle);
    private static native void nativeDestroyReader(long handle);

    private static native int nativeListenUnix(String path);
    private static native int nativeAcceptUnix(int listenFd);
    private static native String nativeReadLine(int fd);
    private static native boolean nativeWriteLine(int fd, String line);
    private static native void nativeCloseFd(int fd);

    private static final Set<String> EXEMPT_CROSS_APP_PKGS = new HashSet<String>();
    static {
        EXEMPT_CROSS_APP_PKGS.add("android");
        EXEMPT_CROSS_APP_PKGS.add("com.android.systemui");
        EXEMPT_CROSS_APP_PKGS.add("com.android.permissioncontroller");
        EXEMPT_CROSS_APP_PKGS.add("com.google.android.permissioncontroller");
        EXEMPT_CROSS_APP_PKGS.add("com.android.intentresolver");
        EXEMPT_CROSS_APP_PKGS.add("com.android.documentsui");
        EXEMPT_CROSS_APP_PKGS.add("com.android.packageinstaller");
        EXEMPT_CROSS_APP_PKGS.add("com.google.android.packageinstaller");
        EXEMPT_CROSS_APP_PKGS.add("com.android.launcher3");
        EXEMPT_CROSS_APP_PKGS.add("com.android.quickstep");
        EXEMPT_CROSS_APP_PKGS.add("com.android.inputmethod.latin");
        EXEMPT_CROSS_APP_PKGS.add("org.svbox.ime");
    }

    private static final class DisplaySlot {
        int slot;
        int androidDisplayId;
        String uniqueId;
        String inputPort;
        String boundPkg;
        int width;
        int height;
        int dpi;
        int fps;
        long readerHandle;
        Surface surface;
        IVirtualDisplayCallback.Stub callback;
        Object barWm;
        Object barOwnerToken;
        Object statusBarView;
        Object navBarView;
        int insetTopPx;
        int insetBottomPx;
        int lastBarSig = -1;
        int lastRequestedOri = Integer.MIN_VALUE;
        volatile long launchBaseFrames = 0;
    }

    private final String ctrlSockPath;
    private final String presentSockPath;
    private final String iconsDir;

    private volatile Object systemContext;
    private volatile Object displayMgr;
    private volatile Object inputMgr;
    private volatile Object windowMgr;
    private volatile Object atm;
    private volatile Object am;
    private volatile Object clipboardMgr;
    private volatile Object artdKeepAlive;
    private volatile boolean taskListenerRegistered = false;
    private final Object serviceInitLock = new Object();

    private final Object slotLock = new Object();
    private final Object resizeLock = new Object();
    private final Object clipLock = new Object();
    private final Object imeLock = new Object();
    private volatile int imeFd = -1;
    private volatile boolean imeFocused = false;
    private volatile int imeFocusSlot = 0;
    private volatile boolean tempFixedRotationActive = false;
    private volatile String lastDisplay0TopPkg = "";
    private volatile String lastClipText = "";
    private final Map<Integer, DisplaySlot> slotsByIdx = new HashMap<Integer, DisplaySlot>();
    private final Map<Integer, DisplaySlot> slotsByAndroidId = new HashMap<Integer, DisplaySlot>();
    private final CopyOnWriteArrayList<Integer> eventFds = new CopyOnWriteArrayList<Integer>();
    private final Set<Integer> notifiedTasks = Collections.newSetFromMap(new ConcurrentHashMap<Integer, Boolean>());
    private final Map<Integer, Long> taskFirstSeenMs = new ConcurrentHashMap<Integer, Long>();
    private final Map<String, Long> sameTaskRerouteMs = new ConcurrentHashMap<String, Long>();
    private final Map<String, Boolean> launchablePkgCache = new ConcurrentHashMap<String, Boolean>();

    public SvboxWmAgent(String ctrlSockPath, String presentSockPath, String iconsDir) {
        this.ctrlSockPath = ctrlSockPath;
        this.presentSockPath = presentSockPath;
        this.iconsDir = iconsDir;
    }

    public static void main(String[] args) {
        String ctrlSock = args.length > 0 ? args[0] : "/ipc/wm_agent.sock";
        String presentSock = args.length > 1 ? args[1] : "/ipc/gfxstream.sock.present";
        String iconsDir = args.length > 2 ? args[2] : "/ipc/icons";
        SvboxWmAgent agent = new SvboxWmAgent(ctrlSock, presentSock, iconsDir);
        agent.run();
    }

    private void run() {
        try {
            Class<?> looperCls = Class.forName("android.os.Looper");
            try {
                looperCls.getMethod("prepareMainLooper").invoke(null);
            } catch (Throwable ignored) {}

            initServices();
            if (!taskListenerRegistered) {
                registerTaskListener();
            }

            Thread serverThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    serveLoop();
                }
            }, "svbox-wm-server");
            serverThread.setDaemon(false);
            serverThread.start();

            Thread clipThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    clipboardWatchLoop();
                }
            }, "svbox-clip-watch");
            clipThread.setDaemon(true);
            clipThread.start();

            Thread imeThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    serveImeLoop();
                }
            }, "svbox-ime-server");
            imeThread.setDaemon(true);
            imeThread.start();

            Thread bridgeThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    serveBridgeLoop();
                }
            }, "svbox-bridge-server");
            bridgeThread.setDaemon(true);
            bridgeThread.start();

            Thread imeEnsureThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    ensureHostImeActiveLoop();
                }
            }, "svbox-ime-ensure");
            imeEnsureThread.setDaemon(true);
            imeEnsureThread.start();

            Thread rotWatchThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    rotationWatchLoop();
                }
            }, "svbox-rot-watch");
            rotWatchThread.setDaemon(true);
            rotWatchThread.start();

            Thread notifWatchThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    notificationWatchLoop();
                }
            }, "svbox-notif-watch");
            notifWatchThread.setDaemon(true);
            notifWatchThread.start();

            Thread sysBarWatchThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    systemBarWatchLoop();
                }
            }, "svbox-sysbar-watch");
            sysBarWatchThread.setDaemon(true);
            sysBarWatchThread.start();

            Thread pkgWatchThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    packageWatchLoop();
                }
            }, "svbox-pkg-watch");
            pkgWatchThread.setDaemon(true);
            pkgWatchThread.start();

            Thread dexoptThread = new Thread(new Runnable() {
                @Override
                public void run() {
                    dexoptUncompiledThirdPartyAppsOnce();
                }
            }, "svbox-dexopt-warmup");
            dexoptThread.setDaemon(true);
            dexoptThread.start();

            log("SvboxWmAgent ready: ctrl=" + ctrlSockPath + " present=" + presentSockPath);
            looperCls.getMethod("loop").invoke(null);
        } catch (Throwable t) {
            log("Fatal error in SvboxWmAgent: " + t);
            t.printStackTrace();
            System.exit(1);
        }
    }

    private static boolean isProxyAlive(Object svc) {
        if (svc == null) return false;
        try {
            Object binder = svc.getClass().getMethod("asBinder").invoke(svc);
            if (binder == null) return false;
            Object alive = binder.getClass().getMethod("isBinderAlive").invoke(binder);
            return alive instanceof Boolean && ((Boolean) alive).booleanValue();
        } catch (Throwable ignored) {
            return true;
        }
    }

    private boolean refreshServicesOnce() {
        synchronized (serviceInitLock) {
            boolean hasPkgSvc = false;
            try {
                Class<?> smCls = Class.forName("android.os.ServiceManager");
                Method getSvc = smCls.getMethod("getService", String.class);

                hasPkgSvc = (getSvc.invoke(null, "package") != null);
                if (!isProxyAlive(displayMgr)) {
                    displayMgr = asInterface("android.hardware.display.IDisplayManager$Stub",
                            getSvc.invoke(null, "display"));
                }
                if (!isProxyAlive(inputMgr)) {
                    inputMgr = asInterface("android.hardware.input.IInputManager$Stub",
                            getSvc.invoke(null, "input"));
                }
                if (!isProxyAlive(windowMgr)) {
                    try {
                        windowMgr = asInterface("android.view.IWindowManager$Stub",
                                getSvc.invoke(null, "window"));
                    } catch (Throwable t) {
                        log("IWindowManager init warning: " + t);
                    }
                }
                if (!isProxyAlive(atm)) {
                    Object newAtm = asInterface("android.app.IActivityTaskManager$Stub",
                            getSvc.invoke(null, "activity_task"));
                    if (newAtm != atm) {
                        atm = newAtm;
                        taskListenerRegistered = false;
                    }
                }
                if (!isProxyAlive(am)) {
                    am = asInterface("android.app.IActivityManager$Stub",
                            getSvc.invoke(null, "activity"));
                }
                if (!isProxyAlive(clipboardMgr)) {
                    try {
                        clipboardMgr = asInterface("android.content.IClipboard$Stub",
                                getSvc.invoke(null, "clipboard"));
                    } catch (Throwable t) {
                        log("IClipboard init warning: " + t);
                    }
                }
                // Keep a strong IBinder reference to artd so its AServiceManager_registerLazyService
                // sees clientCount >= 1 and never self-terminates on idle between pm install / dexopt jobs.
                try {
                    boolean artdAlive = false;
                    if (artdKeepAlive != null) {
                        Object alive = artdKeepAlive.getClass().getMethod("isBinderAlive").invoke(artdKeepAlive);
                        artdAlive = (alive instanceof Boolean && ((Boolean) alive).booleanValue());
                    }
                    if (!artdAlive) {
                        Object artdBinder = getSvc.invoke(null, "artd");
                        if (artdBinder != null) {
                            artdKeepAlive = artdBinder;
                        }
                    }
                } catch (Throwable ignored) {}
            } catch (Throwable t) {
                log("ServiceManager lookup warning: " + t);
            }

            // CRITICAL: Only call ActivityThread.systemMain() AFTER ServiceManager has
            // registered "package", "activity", and "display" — otherwise ActivityThread
            // caches a null sPackageManager permanently!
            if (systemContext == null && hasPkgSvc && am != null && displayMgr != null) {
                try {
                    Class<?> atCls = Class.forName("android.app.ActivityThread");
                    Object at = atCls.getMethod("currentActivityThread").invoke(null);
                    if (at == null) {
                        at = atCls.getMethod("systemMain").invoke(null);
                    }
                    if (at != null) {
                        systemContext = atCls.getMethod("getSystemContext").invoke(at);
                    }
                } catch (Throwable t) {
                    log("ActivityThread.systemMain warning: " + t);
                }
            }

            if (atm != null && !taskListenerRegistered) {
                registerTaskListener();
            }

            return displayMgr != null && atm != null && am != null
                    && inputMgr != null && windowMgr != null && systemContext != null;
        }
    }

    private void ensureCoreServices() {
        if (displayMgr != null && atm != null && am != null
                && inputMgr != null && windowMgr != null && clipboardMgr != null
                && systemContext != null && taskListenerRegistered
                && isProxyAlive(displayMgr) && isProxyAlive(atm)) {
            return;
        }
        refreshServicesOnce();
    }

    private boolean isSystemFullyBooted() {
        // Check that BOTH:
        // 1) User 0 is unlocked (queryIntentActivities(MAIN/LAUNCHER, 0) returns >1 app;
        //    during Direct Boot before User 0 unlocks, it only returns Settings [size <= 1]), AND
        // 2) AMS.systemReady() has completed (either sys.boot_completed == "1" OR
        //    ATM already has at least one live root task, i.e., Launcher3 started on display 0).
        // Avoids UserManager.isUserUnlocked() which can throw SecurityException under SHELL_UID.
        if (systemContext == null || atm == null) return false;
        try {
            Class<?> spCls = Class.forName("android.os.SystemProperties");
            String v = (String) spCls.getMethod("get", String.class, String.class)
                    .invoke(null, "sys.boot_completed", "0");
            if ("1".equals(v)) {
                return true;
            }
        } catch (Throwable ignored) {}

        try {
            Object pm = systemContext.getClass().getMethod("getPackageManager").invoke(systemContext);
            if (pm == null) return false;
            Class<?> intentCls = Class.forName("android.content.Intent");
            Object qi = intentCls.getConstructor(String.class).newInstance("android.intent.action.MAIN");
            intentCls.getMethod("addCategory", String.class).invoke(qi, "android.intent.category.LAUNCHER");
            @SuppressWarnings("unchecked")
            List<Object> infos = (List<Object>) pm.getClass()
                    .getMethod("queryIntentActivities", intentCls, int.class)
                    .invoke(pm, qi, 0);
            if (infos == null || infos.size() < 2) {
                return false;
            }
            @SuppressWarnings("unchecked")
            List<Object> tasks = (List<Object>) atm.getClass()
                    .getMethod("getAllRootTaskInfos").invoke(atm);
            return tasks != null && !tasks.isEmpty();
        } catch (Throwable t) {
            log("isSystemFullyBooted check warning: " + t);
            return false;
        }
    }

    private void initServices() throws Exception {
        File dir = new File(iconsDir);
        if (!dir.exists()) {
            dir.mkdirs();
        }

        // Wait for system_server to finish registering core Binder services AND unlock
        // User 0 / complete AMS.systemReady() before opening the control socket / answering
        // PING, preventing both null-DisplayManager NPEs and Direct-Boot 1-app wipeouts.
        final int maxAttempts = 200; // 200 * 250ms = 50s
        for (int attempt = 0; attempt < maxAttempts; attempt++) {
            boolean svcsOk = refreshServicesOnce();
            boolean bootOk = svcsOk && isSystemFullyBooted();
            if (svcsOk && bootOk) {
                log("All core Android services & User 0 ready (attempt=" + (attempt + 1) + ")");
                return;
            }
            if ((attempt % 10) == 0) {
                log("Waiting for Android services/boot (attempt=" + (attempt + 1)
                        + " display=" + (displayMgr != null)
                        + " atm=" + (atm != null)
                        + " am=" + (am != null)
                        + " input=" + (inputMgr != null)
                        + " window=" + (windowMgr != null)
                        + " ctx=" + (systemContext != null)
                        + " bootReady=" + bootOk + ")");
            }
            try {
                Thread.sleep(250);
            } catch (InterruptedException ignored) {
                break;
            }
        }
        log("Proceeding after service/boot wait timeout: display=" + (displayMgr != null)
                + " atm=" + (atm != null) + " am=" + (am != null)
                + " input=" + (inputMgr != null) + " window=" + (windowMgr != null)
                + " ctx=" + (systemContext != null) + " bootReady=" + isSystemFullyBooted());
    }

    private static Object asInterface(String stubClassName, Object binder) throws Exception {
        if (binder == null) return null;
        Class<?> stubCls = Class.forName(stubClassName);
        Class<?> ibinderCls = Class.forName("android.os.IBinder");
        return stubCls.getMethod("asInterface", ibinderCls).invoke(null, binder);
    }

    private void registerTaskListener() {
        if (atm == null) return;
        try {
            TaskStackListener listener = new TaskStackListener() {
                @Override
                public void onTaskCreated(int taskId, ComponentName componentName) {
                    if (componentName != null) {
                        handleTaskEvent(taskId, -1, componentName.getPackageName(),
                                componentName.flattenToShortString());
                    }
                }

                @Override
                public void onTaskMovedToFront(ActivityManager.RunningTaskInfo info) {
                    if (info != null && info.topActivity != null) {
                        if (info.displayId == 0) {
                            String d0Pkg = info.topActivity.getPackageName();
                            if (d0Pkg != null && !d0Pkg.equals(lastDisplay0TopPkg)) {
                                lastDisplay0TopPkg = d0Pkg;
                                if (tempFixedRotationActive) {
                                    tempFixedRotationActive = false;
                                    clearFixedToUserRotation();
                                }
                            }
                        }
                        handleTaskEvent(info.taskId, info.displayId,
                                info.topActivity.getPackageName(),
                                info.topActivity.flattenToShortString());
                    }
                }

                @Override
                public void onTaskRemovalStarted(ActivityManager.RunningTaskInfo info) {
                    if (info == null) return;
                    final int dId = info.displayId;
                    notifiedTasks.remove(info.taskId);
                    taskFirstSeenMs.remove(info.taskId);
                    final DisplaySlot slot;
                    synchronized (slotLock) {
                        slot = slotsByAndroidId.get(dId);
                    }
                    if (slot != null) {
                        new Thread(new Runnable() {
                            @Override
                            public void run() {
                                try { Thread.sleep(250); } catch (InterruptedException ignored) {}
                                checkDisplayEmpty(slot);
                            }
                        }).start();
                    }
                }
            };
            Class<?> itlCls = Class.forName("android.app.ITaskStackListener");
            atm.getClass().getMethod("registerTaskStackListener", itlCls).invoke(atm, listener);
            taskListenerRegistered = true;
            log("Registered ITaskStackListener");
        } catch (Throwable t) {
            log("registerTaskStackListener warning: " + t);
        }
    }

    private void handleTaskEvent(int taskId, int knownDisplayId, String pkg, String comp) {
        if (pkg == null || pkg.isEmpty() || EXEMPT_CROSS_APP_PKGS.contains(pkg)) {
            return;
        }
        taskFirstSeenMs.putIfAbsent(Integer.valueOf(taskId), Long.valueOf(System.currentTimeMillis()));

        Object rootTask = findRootTaskInfo(taskId);
        int displayId = knownDisplayId;
        if (rootTask != null) {
            int rootTid = getIntField(rootTask, "taskId", -1);
            int rootDid = getIntField(rootTask, "displayId", -1);
            if (rootDid >= 0) displayId = rootDid;
            if (rootTid > 0) taskId = rootTid;
        } else if (displayId < 0) {
            displayId = findDisplayForTask(taskId);
        }
        if (displayId <= 0) return;

        DisplaySlot slot;
        synchronized (slotLock) {
            slot = slotsByAndroidId.get(displayId);
        }
        if (slot == null || slot.boundPkg == null || slot.boundPkg.isEmpty()) return;
        if (pkg.equals(slot.boundPkg)) return;

        // Distinguish embedded in-app sheets (OAuth, billing, chooser, custom tab) from a real
        // second app woken inside the caller's root task without FLAG_ACTIVITY_NEW_TASK.
        boolean inCallerRootTask = false;
        if (rootTask != null) {
            String basePkg = getComponentPackage(getFieldObj(rootTask, "baseActivity"));
            String origPkg = getComponentPackage(getFieldObj(rootTask, "origActivity"));
            if (slot.boundPkg.equals(basePkg) || slot.boundPkg.equals(origPkg)) {
                if (!shouldPopOutSameTaskApp(pkg, comp)) {
                    return;
                }
                inCallerRootTask = true;
            }
            int numAct = getIntField(rootTask, "numActivities", 1);
            if (numAct <= 0) return;
        }

        int emitTaskId = taskId;
        if (inCallerRootTask) {
            long nowMs = System.currentTimeMillis();
            String rk = slot.slot + "->" + pkg;
            Long prev = sameTaskRerouteMs.get(rk);
            if (prev != null && (nowMs - prev.longValue()) < 2000L) {
                return;
            }
            sameTaskRerouteMs.put(rk, Long.valueOf(nowMs));
            emitTaskId = -1; // Launch target app cleanly in its own new Fusion window
        } else {
            if (!notifiedTasks.add(taskId)) return;
        }

        String label = resolveAppLabel(pkg);
        String ev = "{\"event\":\"CROSS_APP_LAUNCH\""
                + ",\"taskId\":" + emitTaskId
                + ",\"fromSlot\":" + slot.slot
                + ",\"fromPkg\":" + jsonStr(slot.boundPkg)
                + ",\"packageName\":" + jsonStr(pkg)
                + ",\"component\":" + jsonStr(comp != null ? comp : "")
                + ",\"label\":" + jsonStr(label)
                + "}";
        log("Emit " + ev);
        broadcastEvent(ev);
    }

    private boolean shouldPopOutSameTaskApp(String pkg, String comp) {
        if (pkg == null || pkg.isEmpty() || EXEMPT_CROSS_APP_PKGS.contains(pkg)) {
            return false;
        }
        String c = comp != null ? comp.toLowerCase() : "";
        if (c.contains("oauth") || c.contains("auth") || c.contains("login") ||
            c.contains("pay") || c.contains("billing") || c.contains("checkout") ||
            c.contains("chooser") || c.contains("resolver") || c.contains("permission") ||
            c.contains("customtab") || c.contains("share") || c.contains("picker") ||
            c.contains("dialog")) {
            return false;
        }
        Boolean cached = launchablePkgCache.get(pkg);
        if (cached != null) return cached.booleanValue();
        boolean launchable = false;
        try {
            if (systemContext != null) {
                Object pm = systemContext.getClass().getMethod("getPackageManager").invoke(systemContext);
                Object intent = pm.getClass().getMethod("getLaunchIntentForPackage", String.class)
                        .invoke(pm, pkg);
                launchable = (intent != null);
            }
        } catch (Throwable ignored) {}
        launchablePkgCache.put(pkg, Boolean.valueOf(launchable));
        return launchable;
    }

    private String getComponentPackage(Object compObj) {
        if (compObj == null) return null;
        try {
            return (String) compObj.getClass().getMethod("getPackageName").invoke(compObj);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private Object findRootTaskInfo(int taskId) {
        if (atm == null || taskId <= 0) return null;
        try {
            @SuppressWarnings("unchecked")
            List<Object> tasks = (List<Object>) atm.getClass()
                    .getMethod("getAllRootTaskInfos").invoke(atm);
            if (tasks == null) return null;
            for (Object t : tasks) {
                int tid = getIntField(t, "taskId", -1);
                if (tid == taskId) return t;
                Object childIds = getFieldObj(t, "childTaskIds");
                if (childIds instanceof int[]) {
                    for (int cid : (int[]) childIds) {
                        if (cid == taskId) return t;
                    }
                }
            }
        } catch (Throwable ignored) {}
        return null;
    }

    private Object findLiveTaskForPackage(String pkg) {
        if (atm == null || pkg == null || pkg.isEmpty()) return null;
        try {
            @SuppressWarnings("unchecked")
            List<Object> tasks = (List<Object>) atm.getClass()
                    .getMethod("getAllRootTaskInfos").invoke(atm);
            if (tasks == null) return null;
            for (Object t : tasks) {
                int tid = getIntField(t, "taskId", -1);
                int numAct = getIntField(t, "numActivities", 0);
                if (tid <= 0 || numAct <= 0) continue;
                String basePkg = getComponentPackage(getFieldObj(t, "baseActivity"));
                String topPkg = getComponentPackage(getFieldObj(t, "topActivity"));
                String origPkg = getComponentPackage(getFieldObj(t, "origActivity"));
                if (pkg.equals(basePkg) || pkg.equals(topPkg) || pkg.equals(origPkg)) {
                    return t;
                }
            }
        } catch (Throwable ignored) {}
        return null;
    }

    private float getTransitionAnimationScale() {
        if (windowMgr == null) return 1.0f;
        try {
            Object val = windowMgr.getClass().getMethod("getAnimationScale", int.class)
                    .invoke(windowMgr, 1 /* TRANSITION_ANIMATION_SCALE */);
            if (val instanceof Float) {
                return ((Float) val).floatValue();
            }
        } catch (Throwable ignored) {}
        return 1.0f;
    }

    private long getSlotFrames(int slot) {
        if (slot <= 0) return 0;
        long handle = 0;
        synchronized (slotLock) {
            DisplaySlot ds = slotsByIdx.get(slot);
            if (ds != null) handle = ds.readerHandle;
        }
        return handle != 0 ? nativeGetReaderFrames(handle) : 0;
    }

    private int findDisplayForTask(int taskId) {
        Object t = findRootTaskInfo(taskId);
        return t != null ? getIntField(t, "displayId", -1) : -1;
    }

    private void checkDisplayEmpty(DisplaySlot slot) {
        if (atm == null) return;
        synchronized (slotLock) {
            if (!slotsByIdx.containsKey(slot.slot)) return;
        }
        try {
            @SuppressWarnings("unchecked")
            List<Object> tasks = (List<Object>) atm.getClass()
                    .getMethod("getAllRootTaskInfosOnDisplay", int.class)
                    .invoke(atm, slot.androidDisplayId);
            int realCount = 0;
            if (tasks != null) {
                for (Object t : tasks) {
                    if (getIntField(t, "numActivities", 0) > 0) realCount++;
                }
            }
            if (realCount == 0) {
                String ev = "{\"event\":\"DISPLAY_EMPTY\",\"slot\":" + slot.slot
                        + ",\"packageName\":" + jsonStr(slot.boundPkg != null ? slot.boundPkg : "")
                        + "}";
                broadcastEvent(ev);
            }
        } catch (Throwable ignored) {}
    }

    private void broadcastEvent(String jsonLine) {
        for (Integer fd : eventFds) {
            if (!nativeWriteLine(fd.intValue(), jsonLine)) {
                eventFds.remove(fd);
                nativeCloseFd(fd.intValue());
            }
        }
    }

    private void serveLoop() {
        int listenFd = nativeListenUnix(ctrlSockPath);
        if (listenFd < 0) {
            log("Failed to listen on " + ctrlSockPath);
            return;
        }
        while (true) {
            final int cfd = nativeAcceptUnix(listenFd);
            if (cfd < 0) continue;
            Thread t = new Thread(new Runnable() {
                @Override
                public void run() {
                    handleClient(cfd);
                }
            }, "svbox-wm-cli");
            t.setDaemon(true);
            t.start();
        }
    }

    private void handleClient(int fd) {
        boolean isEventSub = false;
        try {
            while (true) {
                String line = nativeReadLine(fd);
                if (line == null) break;
                line = line.trim();
                if (line.isEmpty()) continue;
                if ("SUBSCRIBE_EVENTS".equals(line)) {
                    isEventSub = true;
                    eventFds.add(Integer.valueOf(fd));
                    nativeWriteLine(fd, "{\"ok\":true,\"subscribed\":true}");
                    return; // keep fd open in eventFds
                }
                String reply = dispatchCommand(line);
                if (!nativeWriteLine(fd, reply)) break;
            }
        } catch (Throwable t) {
            log("handleClient error: " + t);
        } finally {
            if (!isEventSub) {
                nativeCloseFd(fd);
            }
        }
    }

    private String dispatchCommand(String line) {
        try {
            String[] parts = line.split("\\s+");
            String cmd = parts[0];
            if ("PING".equals(cmd)) {
                if (displayMgr == null || atm == null || inputMgr == null) {
                    refreshServicesOnce();
                }
                if (displayMgr == null || atm == null || !isSystemFullyBooted()) {
                    return "{\"ok\":false,\"error\":\"services_not_ready\"}";
                }
                return "{\"ok\":true,\"pong\":true}";
            }
            ensureCoreServices();
            if ("LIST_APPS".equals(cmd)) {
                boolean forceIcons = parts.length > 1 && "1".equals(parts[1]);
                return cmdListApps(forceIcons);
            } else if ("CREATE_DISPLAY".equals(cmd) && parts.length >= 5) {
                int slot = Integer.parseInt(parts[1]);
                int w = Integer.parseInt(parts[2]);
                int h = Integer.parseInt(parts[3]);
                int dpi = Integer.parseInt(parts[4]);
                int fps = parts.length >= 6 ? Integer.parseInt(parts[5]) : 60;
                String pkg = parts.length >= 7 ? parts[6] : "";
                return cmdCreateDisplay(slot, w, h, dpi, fps, pkg);
            } else if ("RESIZE_DISPLAY".equals(cmd) && parts.length >= 5) {
                int slot = Integer.parseInt(parts[1]);
                int w = Integer.parseInt(parts[2]);
                int h = Integer.parseInt(parts[3]);
                int dpi = Integer.parseInt(parts[4]);
                return cmdResizeDisplay(slot, w, h, dpi);
            } else if ("SET_INSETS".equals(cmd) && parts.length >= 4) {
                int slot = Integer.parseInt(parts[1]);
                int topPx = Integer.parseInt(parts[2]);
                int bottomPx = Integer.parseInt(parts[3]);
                return cmdSetInsets(slot, topPx, bottomPx);
            } else if ("WAIT_FRAME".equals(cmd) && parts.length >= 2) {
                int slot = Integer.parseInt(parts[1]);
                int maxMs = parts.length >= 3 ? Integer.parseInt(parts[2]) : 1800;
                return cmdWaitFrame(slot, maxMs);
            } else if ("DESTROY_DISPLAY".equals(cmd) && parts.length >= 2) {
                int slot = Integer.parseInt(parts[1]);
                return cmdDestroyDisplay(slot);
            } else if ("LAUNCH_APP".equals(cmd) && parts.length >= 3) {
                int slot = Integer.parseInt(parts[1]);
                String pkg = parts[2];
                String comp = parts.length >= 4 ? parts[3] : "";
                return cmdLaunchApp(slot, pkg, comp);
            } else if ("MOVE_TASK".equals(cmd) && parts.length >= 3) {
                int taskId = Integer.parseInt(parts[1]);
                int targetSlot = Integer.parseInt(parts[2]);
                String newPkg = parts.length >= 4 ? parts[3] : "";
                return cmdMoveTask(taskId, targetSlot, newPkg);
            } else if ("POP_OUT_EMULATOR".equals(cmd) && parts.length >= 2) {
                int targetSlot = Integer.parseInt(parts[1]);
                return cmdPopOutEmulator(targetSlot);
            } else if ("PULL_BACK_TO_EMULATOR".equals(cmd) && parts.length >= 2) {
                int fromSlot = Integer.parseInt(parts[1]);
                return cmdPullBackToEmulator(fromSlot);
            } else if ("FOCUS_DISPLAY".equals(cmd) && parts.length >= 2) {
                int slot = Integer.parseInt(parts[1]);
                return cmdFocusDisplay(slot);
            } else if ("SEND_KEY".equals(cmd) && parts.length >= 3) {
                int slot = Integer.parseInt(parts[1]);
                int keyCode = Integer.parseInt(parts[2]);
                return cmdSendKey(slot, keyCode, 0);
            } else if ("SEND_KEY_COMBO".equals(cmd) && parts.length >= 4) {
                int slot = Integer.parseInt(parts[1]);
                int keyCode = Integer.parseInt(parts[2]);
                int metaState = Integer.parseInt(parts[3]);
                return cmdSendKey(slot, keyCode, metaState);
            } else if ("INJECT_SCROLL".equals(cmd) && parts.length >= 6) {
                int slot = Integer.parseInt(parts[1]);
                float nx = Float.parseFloat(parts[2]);
                float ny = Float.parseFloat(parts[3]);
                float vscroll = Float.parseFloat(parts[4]);
                float hscroll = Float.parseFloat(parts[5]);
                return cmdInjectScroll(slot, nx, ny, vscroll, hscroll);
            } else if ("SET_CLIPBOARD".equals(cmd) && parts.length >= 2) {
                return cmdSetClipboard(parts[1]);
            } else if ("GET_CLIPBOARD".equals(cmd)) {
                return cmdGetClipboard();
            } else if ("INPUT_TEXT".equals(cmd) && parts.length >= 3) {
                int slot = Integer.parseInt(parts[1]);
                return cmdInputText(slot, parts[2]);
            } else if ("IME_COMMIT".equals(cmd) && parts.length >= 2) {
                int slot = parts.length >= 3 ? parseIntSafe(parts[2], imeFocusSlot) : imeFocusSlot;
                return cmdImeCommit(parts[1], slot);
            } else if ("IME_PREEDIT".equals(cmd)) {
                String b64 = parts.length >= 2 ? parts[1] : "-";
                return cmdImeSend("PREEDIT " + b64);
            } else if ("IME_FINISH_PREEDIT".equals(cmd)) {
                return cmdImeSend("FINISH_PREEDIT");
            } else if ("IME_DELETE".equals(cmd) && parts.length >= 3) {
                int left = Integer.parseInt(parts[1]);
                int right = Integer.parseInt(parts[2]);
                return cmdImeDelete(left, right);
            } else if ("IME_ACTION".equals(cmd)) {
                int enterType = parts.length >= 2 ? Integer.parseInt(parts[1]) : 0;
                return cmdImeAction(enterType);
            } else if ("IME_MOVE".equals(cmd) && parts.length >= 2) {
                int dir = Integer.parseInt(parts[1]);
                return cmdImeSend("MOVE " + dir);
            } else if ("IME_EXTEND".equals(cmd) && parts.length >= 2) {
                int act = Integer.parseInt(parts[1]);
                return cmdImeSend("EXTEND " + act);
            } else if ("IME_HIDE".equals(cmd)) {
                return cmdImeSend("HIDE");
            } else if ("IME_STATUS".equals(cmd)) {
                return "{\"ok\":true,\"connected\":" + (imeFd >= 0 ? "true" : "false")
                        + ",\"focused\":" + (imeFocused ? "true" : "false")
                        + ",\"slot\":" + imeFocusSlot + "}";
            } else if ("SET_SAF_BRIDGE".equals(cmd) && parts.length >= 2) {
                boolean enabled = "1".equals(parts[1]) || "true".equalsIgnoreCase(parts[1]);
                return cmdSetSafBridge(enabled);
            } else if ("SET_DISPLAY_ROTATION".equals(cmd) && parts.length >= 2) {
                int rot = Integer.parseInt(parts[1]);
                return cmdSetDisplayRotation(rot);
            } else if ("GET_DISPLAY_ROTATION".equals(cmd)) {
                return cmdGetDisplayRotation();
            } else if ("CLOSE_APP".equals(cmd) && parts.length >= 2) {
                int slot = Integer.parseInt(parts[1]);
                String pkg = parts.length >= 3 ? parts[2] : "";
                return cmdCloseApp(slot, pkg);
            } else if ("GET_TASKS".equals(cmd)) {
                int slot = parts.length >= 2 ? Integer.parseInt(parts[1]) : -1;
                return cmdGetTasks(slot);
            } else if ("TRIM_MEMORY".equals(cmd)) {
                return cmdTrimMemory();
            }
            return "{\"ok\":false,\"error\":\"unknown command\"}";
        } catch (Throwable t) {
            Throwable cause = t;
            if (t instanceof java.lang.reflect.InvocationTargetException && t.getCause() != null) {
                cause = t.getCause();
            }
            log("Command failed [" + line + "]: " + cause);
            return "{\"ok\":false,\"error\":" + jsonStr(String.valueOf(cause)) + "}";
        }
    }

    private String cmdCreateDisplay(int slot, int w, int h, int dpi, int fps, String pkg) throws Exception {
        if (slot < 1 || slot > 8) return "{\"ok\":false,\"error\":\"invalid slot\"}";
        if (displayMgr == null) {
            refreshServicesOnce();
            if (displayMgr == null) {
                return "{\"ok\":false,\"error\":\"DisplayManager not ready\"}";
            }
        }
        if (w < 240) w = 240;
        if (h < 240) h = 240;
        if (dpi < 120) dpi = 240;
        if (fps < 30 || fps > 144) fps = 60;

        // Destroy any stale display in this slot first
        cmdDestroyDisplay(slot);

        long readerHandle = nativeCreateReader(slot, w, h, presentSockPath);
        if (readerHandle == 0) {
            return "{\"ok\":false,\"error\":\"AImageReader creation failed\"}";
        }
        Surface surface = nativeGetReaderSurface(readerHandle);
        if (surface == null) {
            nativeDestroyReader(readerHandle);
            return "{\"ok\":false,\"error\":\"AImageReader getWindow failed\"}";
        }

        // Note: intentionally omit VIRTUAL_DISPLAY_FLAG_ROTATES_WITH_CONTENT (128).
        // HarmonyOS owns the host window orientation (2400x1576 landscape / 1576x2400 portrait)
        // via RESIZE_DISPLAY; letting Android rotate a VirtualDisplay sideways (ROTATION_270)
        // for portrait-locked Activities causes 90-degree rotated display and mismatched touch.
        int flags = getStaticInt("android.hardware.display.DisplayManager", "VIRTUAL_DISPLAY_FLAG_PUBLIC", 1)
                | getStaticInt("android.hardware.display.DisplayManager", "VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY", 8)
                | getStaticInt("android.hardware.display.DisplayManager", "VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH", 64)
                | getStaticInt("android.hardware.display.DisplayManager", "VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL", 256)
                | getStaticInt("android.hardware.display.DisplayManager", "VIRTUAL_DISPLAY_FLAG_TRUSTED", 1024);

        String dispName = "svbox-app-" + slot;
        String reqUniqueId = "svbox-vdisp-" + slot;
        Class<?> builderCls = Class.forName("android.hardware.display.VirtualDisplayConfig$Builder");
        Constructor<?> ctor = builderCls.getConstructor(String.class, int.class, int.class, int.class);
        Object builder = ctor.newInstance(dispName, w, h, dpi);
        builderCls.getMethod("setFlags", int.class).invoke(builder, flags);
        builderCls.getMethod("setSurface", Surface.class).invoke(builder, surface);
        try {
            builderCls.getMethod("setRequestedRefreshRate", float.class).invoke(builder, (float) fps);
        } catch (Throwable ignored) {}
        try {
            builderCls.getMethod("setUniqueId", String.class).invoke(builder, reqUniqueId);
        } catch (Throwable ignored) {}
        Object config = builderCls.getMethod("build").invoke(builder);

        IVirtualDisplayCallback.Stub cb = new IVirtualDisplayCallback.Stub() {
            @Override
            public void onPaused() {}
            @Override
            public void onResumed() {}
            @Override
            public void onStopped() {}
        };
        Class<?> cfgCls = Class.forName("android.hardware.display.VirtualDisplayConfig");
        Class<?> cbIface = Class.forName("android.hardware.display.IVirtualDisplayCallback");
        Class<?> projIface = Class.forName("android.media.projection.IMediaProjection");
        Method createMethod = displayMgr.getClass().getMethod(
                "createVirtualDisplay", cfgCls, cbIface, projIface, String.class);
        int androidDisplayId = ((Integer) createMethod.invoke(
                displayMgr, config, cb, null, "com.android.shell")).intValue();

        if (androidDisplayId <= 0) {
            surface.release();
            nativeDestroyReader(readerHandle);
            return "{\"ok\":false,\"error\":\"createVirtualDisplay returned " + androidDisplayId + "\"}";
        }

        // Read actual uniqueId from DisplayInfo and associate virtual evdev port svbox-disp-<slot>
        String actualUniqueId = reqUniqueId;
        try {
            Object dInfo = displayMgr.getClass().getMethod("getDisplayInfo", int.class)
                    .invoke(displayMgr, androidDisplayId);
            if (dInfo != null) {
                Object uid = getFieldObj(dInfo, "uniqueId");
                if (uid instanceof String && !((String) uid).isEmpty()) {
                    actualUniqueId = (String) uid;
                }
            }
        } catch (Throwable t) {
            log("getDisplayInfo warning: " + t);
        }

        String inputPort = "svbox-disp-" + slot;
        try {
            if (inputMgr != null) {
                inputMgr.getClass().getMethod("removeUniqueIdAssociation", String.class)
                        .invoke(inputMgr, inputPort);
                inputMgr.getClass().getMethod("addUniqueIdAssociation", String.class, String.class)
                        .invoke(inputMgr, inputPort, actualUniqueId);
            }
        } catch (Throwable t) {
            log("addUniqueIdAssociation(" + inputPort + " -> " + actualUniqueId + ") warning: " + t);
        }

        // Disable system decorations (nav/status bar) on single-app display so HarmonyOS title bar owns chrome,
        // and lock VirtualDisplay orientation strictly upright (ROTATION_0) so portrait/landscape Activities
        // render upright with 1:1 touch coordinates matching the host window.
        try {
            Object wm = asInterface("android.view.IWindowManager$Stub",
                    Class.forName("android.os.ServiceManager").getMethod("getService", String.class)
                            .invoke(null, "window"));
            if (wm != null) {
                try {
                    wm.getClass().getMethod("setShouldShowSystemDecors", int.class, boolean.class)
                            .invoke(wm, androidDisplayId, false);
                } catch (Throwable ignored) {}
                try {
                    wm.getClass().getMethod("setDisplayImePolicy", int.class, int.class)
                            .invoke(wm, androidDisplayId, 0 /* DISPLAY_IME_POLICY_LOCAL */);
                } catch (Throwable ignored) {}
                lockVirtualDisplayUpright(wm, androidDisplayId);
            }
        } catch (Throwable ignored) {}

        DisplaySlot ds = new DisplaySlot();
        ds.slot = slot;
        ds.androidDisplayId = androidDisplayId;
        ds.uniqueId = actualUniqueId;
        ds.inputPort = inputPort;
        ds.boundPkg = pkg;
        ds.width = w;
        ds.height = h;
        ds.dpi = dpi;
        ds.fps = fps;
        ds.readerHandle = readerHandle;
        ds.surface = surface;
        ds.callback = cb;

        synchronized (slotLock) {
            slotsByIdx.put(slot, ds);
            slotsByAndroidId.put(androidDisplayId, ds);
        }

        log("Created VirtualDisplay slot=" + slot + " displayId=" + androidDisplayId
                + " uniqueId=" + actualUniqueId + " " + w + "x" + h + "@" + dpi + "dpi " + fps + "Hz");
        return "{\"ok\":true,\"slot\":" + slot
                + ",\"displayId\":" + androidDisplayId
                + ",\"uniqueId\":" + jsonStr(actualUniqueId)
                + ",\"width\":" + w + ",\"height\":" + h + ",\"dpi\":" + dpi + "}";
    }

    private void lockVirtualDisplayUpright(Object wm, int androidDisplayId) {
        if (wm == null || androidDisplayId <= 0) return;
        try {
            // FIXED_TO_USER_ROTATION_ENABLED = 2: prevent Android from rotating a VirtualDisplay
            // sideways (ROTATION_90/270) when a portrait-locked app runs in a landscape window.
            wm.getClass().getMethod("setFixedToUserRotation", int.class, int.class)
                    .invoke(wm, androidDisplayId, 2);
        } catch (Throwable ignored) {}
        try {
            wm.getClass().getMethod("freezeDisplayRotation", int.class, int.class)
                    .invoke(wm, androidDisplayId, 0 /* Surface.ROTATION_0 */);
        } catch (Throwable ignored) {}
        try {
            wm.getClass().getMethod("setIgnoreOrientationRequest", int.class, boolean.class)
                    .invoke(wm, androidDisplayId, true);
        } catch (Throwable ignored) {}
    }

    private final java.util.concurrent.atomic.AtomicBoolean dexoptPassRunning =
            new java.util.concurrent.atomic.AtomicBoolean(false);
    private final java.util.concurrent.atomic.AtomicBoolean dexoptPassPending =
            new java.util.concurrent.atomic.AtomicBoolean(false);

    private void triggerDexoptPassAsync(final long delayMs) {
        if (!dexoptPassRunning.compareAndSet(false, true)) {
            dexoptPassPending.set(true);
            return;
        }
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    if (delayMs > 0) Thread.sleep(delayMs);
                    do {
                        dexoptPassPending.set(false);
                        runDexoptThirdPartyAppsPass();
                    } while (dexoptPassPending.get());
                } catch (Throwable ignored) {
                } finally {
                    dexoptPassRunning.set(false);
                    if (dexoptPassPending.getAndSet(false)) {
                        triggerDexoptPassAsync(2000);
                    }
                }
            }
        }, "svbox-dexopt-pass");
        t.setDaemon(true);
        t.start();
    }

    private void dexoptUncompiledThirdPartyAppsOnce() {
        try {
            // Wait until boot settles and User 0 is fully unlocked so dexopt never competes with boot.
            for (int i = 0; i < 60; i++) {
                if (isSystemFullyBooted() && systemContext != null) break;
                Thread.sleep(500);
            }
            if (!isSystemFullyBooted() || systemContext == null) return;
            triggerDexoptPassAsync(6000);
        } catch (Throwable t) {
            log("dexoptUncompiledThirdPartyAppsOnce warning: " + t);
        }
    }

    private void runDexoptThirdPartyAppsPass() {
        try {
            if (!isSystemFullyBooted() || systemContext == null) return;
            // Respect Zero-WCM Phone Mode policy (pm.dexopt.bg-dexopt=verify):
            // never generate unsigned speed-profile base.odex that triggers libart.so->odex SIGSEGV storms.
            try {
                Class<?> spCls = Class.forName("android.os.SystemProperties");
                String bgFilter = (String) spCls.getMethod("get", String.class, String.class)
                        .invoke(null, "pm.dexopt.bg-dexopt", "");
                String instFilter = (String) spCls.getMethod("get", String.class, String.class)
                        .invoke(null, "pm.dexopt.install", "");
                if ("verify".equals(bgFilter) || "extract".equals(bgFilter) ||
                        "quicken".equals(bgFilter) || "assume-verified".equals(bgFilter) ||
                        "verify".equals(instFilter)) {
                    return;
                }
            } catch (Throwable ignored) {}
            // Ensure artd binder reference is held before triggering compile jobs
            refreshServicesOnce();
            Object pm = systemContext.getClass().getMethod("getPackageManager").invoke(systemContext);
            if (pm == null) return;
            @SuppressWarnings("unchecked")
            List<Object> apps = (List<Object>) pm.getClass()
                    .getMethod("getInstalledApplications", int.class).invoke(pm, 0);
            if (apps == null) return;

            for (Object ai : apps) {
                int flags = ((Integer) ai.getClass().getField("flags").get(ai)).intValue();
                if ((flags & 1 /* FLAG_SYSTEM */) != 0) continue;
                String pkg = (String) ai.getClass().getField("packageName").get(ai);
                String srcDir = (String) ai.getClass().getField("sourceDir").get(ai);
                if (pkg == null || srcDir == null) continue;
                File apkFile = new File(srcDir);
                File pkgDir = apkFile.getParentFile();
                if (pkgDir == null) continue;
                File oat64 = new File(new File(pkgDir, "oat"), "arm64");
                File oat32 = new File(new File(pkgDir, "oat"), "arm");
                boolean hasCompiled = false;
                boolean hasAppImage = false;
                for (File d : new File[] { oat64, oat32 }) {
                    File[] fs = d.listFiles();
                    if (fs != null) {
                        for (File f : fs) {
                            String name = f.getName();
                            if ((name.endsWith(".odex") || name.endsWith(".vdex")) && f.length() > 4096) {
                                hasCompiled = true;
                            }
                            if (name.endsWith(".art") && f.length() > 4096) {
                                hasAppImage = true;
                            }
                        }
                    }
                }
                File curProf = new File("/data/misc/profiles/cur/0/" + pkg + "/primary.prof");
                boolean hasNewProfile = !hasAppImage && curProf.isFile() && curProf.length() > 0;
                if (hasCompiled && !hasNewProfile) continue;

                log("Background dexopt (speed-profile) for 3rd-party app: " + pkg
                        + " (compiled=" + hasCompiled + " profileBytes=" + (curProf.isFile() ? curProf.length() : 0) + ")");
                Process p = null;
                try {
                    p = new ProcessBuilder("/system/bin/cmd", "package", "compile", "-m", "speed-profile", pkg)
                            .redirectErrorStream(true).start();
                    java.io.InputStream is = p.getInputStream();
                    byte[] drain = new byte[1024];
                    while (is.read(drain) >= 0) {}
                    int rc = p.waitFor();
                    log("Background dexopt finished for " + pkg + " rc=" + rc);
                } catch (Throwable t) {
                    log("Background dexopt error for " + pkg + ": " + t);
                } finally {
                    if (p != null) {
                        try { p.getInputStream().close(); } catch (Throwable ignored) {}
                        try { p.getOutputStream().close(); } catch (Throwable ignored) {}
                        try { p.getErrorStream().close(); } catch (Throwable ignored) {}
                        p.destroy();
                    }
                }
            }
        } catch (Throwable t) {
            log("runDexoptThirdPartyAppsPass warning: " + t);
        }
    }

    private void runOnMainSync(final Runnable r) {
        final java.util.concurrent.CountDownLatch latch = new java.util.concurrent.CountDownLatch(1);
        try {
            Class<?> looperCls = Class.forName("android.os.Looper");
            Object mainLooper = looperCls.getMethod("getMainLooper").invoke(null);
            Class<?> handlerCls = Class.forName("android.os.Handler");
            Object handler = handlerCls.getConstructor(looperCls).newInstance(mainLooper);
            handlerCls.getMethod("post", Runnable.class).invoke(handler, new Runnable() {
                @Override
                public void run() {
                    try {
                        r.run();
                    } finally {
                        latch.countDown();
                    }
                }
            });
            latch.await(3000, java.util.concurrent.TimeUnit.MILLISECONDS);
        } catch (Throwable t) {
            log("runOnMainSync error: " + t);
        }
    }

    private void removeInsetsWindows(final DisplaySlot ds) {
        if (ds == null) return;
        runOnMainSync(new Runnable() {
            @Override
            public void run() {
                try {
                    if (ds.barWm != null) {
                        Class<?> viewCls = Class.forName("android.view.View");
                        Method rm = ds.barWm.getClass().getMethod("removeViewImmediate", viewCls);
                        if (ds.statusBarView != null) {
                            try { rm.invoke(ds.barWm, ds.statusBarView); } catch (Throwable ignored) {}
                            ds.statusBarView = null;
                        }
                        if (ds.navBarView != null) {
                            try { rm.invoke(ds.barWm, ds.navBarView); } catch (Throwable ignored) {}
                            ds.navBarView = null;
                        }
                    }
                } catch (Throwable t) {
                    log("removeInsetsWindows warning: " + t);
                }
            }
        });
    }

    private Object makeInsetsLayoutParams(int heightPx, int winType, int gravity, String title,
                                          Object ownerToken, int insetsType) throws Exception {
        Class<?> lpCls = Class.forName("android.view.WindowManager$LayoutParams");
        // flags: FLAG_NOT_FOCUSABLE(8) | FLAG_NOT_TOUCHABLE(16) | FLAG_LAYOUT_IN_SCREEN(256)
        //        | FLAG_LAYOUT_NO_LIMITS(512) | FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS(0x80000000)
        int flags = 8 | 16 | 256 | 0x80000000;
        // format: PixelFormat.TRANSLUCENT = -3
        Object lp = lpCls.getConstructor(int.class, int.class, int.class, int.class, int.class)
                .newInstance(-1 /* MATCH_PARENT */, heightPx, winType, flags, -3);
        lpCls.getField("gravity").setInt(lp, gravity);
        lpCls.getMethod("setTitle", CharSequence.class).invoke(lp, title);
        try {
            // privateFlags: PRIVATE_FLAG_TRUSTED_OVERLAY(0x20000000) | PRIVATE_FLAG_NO_MOVE_ANIMATION(0x40)
            Field pf = lpCls.getField("privateFlags");
            pf.setInt(lp, pf.getInt(lp) | 0x20000000 | 0x40);
        } catch (Throwable ignored) {}
        try {
            lpCls.getMethod("setFitInsetsTypes", int.class).invoke(lp, 0);
        } catch (Throwable ignored) {}

        Class<?> ifpCls = Class.forName("android.view.InsetsFrameProvider");
        Object fp = ifpCls.getConstructor(Object.class, int.class, int.class)
                .newInstance(ownerToken, 0, insetsType);
        // SOURCE_FRAME = 2
        ifpCls.getMethod("setSource", int.class).invoke(fp, 2);
        Object arr = java.lang.reflect.Array.newInstance(ifpCls, 1);
        java.lang.reflect.Array.set(arr, 0, fp);
        lpCls.getField("providedInsets").set(lp, arr);
        return lp;
    }

    private String cmdSetInsets(int slot, final int topPx, final int bottomPx) {
        final DisplaySlot ds;
        synchronized (slotLock) {
            ds = slotsByIdx.get(slot);
        }
        if (ds == null) {
            return "{\"ok\":false,\"error\":\"slot not active\"}";
        }
        final String[] resultOut = new String[] { "{\"ok\":false,\"error\":\"timeout\"}" };
        runOnMainSync(new Runnable() {
            @Override
            public void run() {
                try {
                    if (systemContext == null) {
                        resultOut[0] = "{\"ok\":false,\"error\":\"no systemContext\"}";
                        return;
                    }
                    Object dm = systemContext.getClass().getMethod("getSystemService", String.class)
                            .invoke(systemContext, "display");
                    if (dm == null) {
                        resultOut[0] = "{\"ok\":false,\"error\":\"display service unavailable\"}";
                        return;
                    }
                    Object display = dm.getClass().getMethod("getDisplay", int.class)
                            .invoke(dm, ds.androidDisplayId);
                    if (display == null) {
                        resultOut[0] = "{\"ok\":false,\"error\":\"display not found\"}";
                        return;
                    }
                    Class<?> dispCls = Class.forName("android.view.Display");
                    Object dispCtx = systemContext.getClass().getMethod("createDisplayContext", dispCls)
                            .invoke(systemContext, display);
                    if (dispCtx == null) {
                        resultOut[0] = "{\"ok\":false,\"error\":\"createDisplayContext returned null\"}";
                        return;
                    }
                    Object wm = dispCtx.getClass().getMethod("getSystemService", String.class)
                            .invoke(dispCtx, "window");
                    if (wm == null) {
                        resultOut[0] = "{\"ok\":false,\"error\":\"window service unavailable\"}";
                        return;
                    }
                    ds.barWm = wm;
                    if (ds.barOwnerToken == null) {
                        ds.barOwnerToken = Class.forName("android.os.Binder").getConstructor().newInstance();
                    }

                    Class<?> ctxCls = Class.forName("android.content.Context");
                    Class<?> viewCls = Class.forName("android.view.View");
                    Class<?> vglpCls = Class.forName("android.view.ViewGroup$LayoutParams");
                    Class<?> typeCls = Class.forName("android.view.WindowInsets$Type");
                    int statusType = ((Integer) typeCls.getMethod("statusBars").invoke(null)).intValue();
                    int navType = ((Integer) typeCls.getMethod("navigationBars").invoke(null)).intValue();
                    Method addView = wm.getClass().getMethod("addView", viewCls, vglpCls);
                    Method updateView = wm.getClass().getMethod("updateViewLayout", viewCls, vglpCls);
                    Method removeView = wm.getClass().getMethod("removeViewImmediate", viewCls);

                    String usedType = "none";
                    if (topPx > 0) {
                        int[] candidateTypes = new int[] { 2000 /* TYPE_STATUS_BAR */, 2038 /* TYPE_APPLICATION_OVERLAY */ };
                        if (ds.statusBarView == null) {
                            Object v = viewCls.getConstructor(ctxCls).newInstance(dispCtx);
                            Throwable lastErr = null;
                            for (int wt : candidateTypes) {
                                try {
                                    Object lp = makeInsetsLayoutParams(
                                            topPx, wt, 48 | 3 /* TOP|LEFT */,
                                            "SvboxStatusInsets-" + ds.slot, ds.barOwnerToken, statusType);
                                    addView.invoke(wm, v, lp);
                                    ds.statusBarView = v;
                                    usedType = "type=" + wt;
                                    lastErr = null;
                                    break;
                                } catch (Throwable e) {
                                    lastErr = e;
                                    log("SET_INSETS top addView(type=" + wt + ") err: " + e.getCause());
                                }
                            }
                            if (lastErr != null) {
                                throw lastErr;
                            }
                        } else {
                            Object lp = makeInsetsLayoutParams(
                                    topPx, 2000, 48 | 3,
                                    "SvboxStatusInsets-" + ds.slot, ds.barOwnerToken, statusType);
                            try {
                                updateView.invoke(wm, ds.statusBarView, lp);
                                usedType = "updated";
                            } catch (Throwable e) {
                                Object lp2 = makeInsetsLayoutParams(
                                        topPx, 2038, 48 | 3,
                                        "SvboxStatusInsets-" + ds.slot, ds.barOwnerToken, statusType);
                                updateView.invoke(wm, ds.statusBarView, lp2);
                                usedType = "updated-2038";
                            }
                        }
                    } else if (ds.statusBarView != null) {
                        try { removeView.invoke(wm, ds.statusBarView); } catch (Throwable ignored) {}
                        ds.statusBarView = null;
                    }

                    if (bottomPx > 0) {
                        int[] candidateTypes = new int[] { 2019 /* TYPE_NAVIGATION_BAR */, 2038 /* TYPE_APPLICATION_OVERLAY */ };
                        if (ds.navBarView == null) {
                            Object v = viewCls.getConstructor(ctxCls).newInstance(dispCtx);
                            for (int wt : candidateTypes) {
                                try {
                                    Object lp = makeInsetsLayoutParams(
                                            bottomPx, wt, 80 | 3 /* BOTTOM|LEFT */,
                                            "SvboxNavInsets-" + ds.slot, ds.barOwnerToken, navType);
                                    addView.invoke(wm, v, lp);
                                    ds.navBarView = v;
                                    break;
                                } catch (Throwable e) {
                                    log("SET_INSETS bottom addView(type=" + wt + ") err: " + e.getCause());
                                }
                            }
                        } else {
                            Object lp = makeInsetsLayoutParams(
                                    bottomPx, 2019, 80 | 3,
                                    "SvboxNavInsets-" + ds.slot, ds.barOwnerToken, navType);
                            try {
                                updateView.invoke(wm, ds.navBarView, lp);
                            } catch (Throwable e) {
                                Object lp2 = makeInsetsLayoutParams(
                                        bottomPx, 2038, 80 | 3,
                                        "SvboxNavInsets-" + ds.slot, ds.barOwnerToken, navType);
                                updateView.invoke(wm, ds.navBarView, lp2);
                            }
                        }
                    } else if (ds.navBarView != null) {
                        try { removeView.invoke(wm, ds.navBarView); } catch (Throwable ignored) {}
                        ds.navBarView = null;
                    }

                    ds.insetTopPx = topPx;
                    ds.insetBottomPx = bottomPx;
                    log("SET_INSETS OK slot=" + ds.slot + " displayId=" + ds.androidDisplayId
                            + " topPx=" + topPx + " bottomPx=" + bottomPx + " (" + usedType + ")");
                    resultOut[0] = "{\"ok\":true,\"method\":" + jsonStr(usedType)
                            + ",\"topPx\":" + topPx + ",\"bottomPx\":" + bottomPx + "}";
                } catch (Throwable t) {
                    Throwable cause = t.getCause() != null ? t.getCause() : t;
                    log("SET_INSETS FAILED slot=" + ds.slot + ": " + cause);
                    resultOut[0] = "{\"ok\":false,\"error\":" + jsonStr(String.valueOf(cause)) + "}";
                }
            }
        });
        return resultOut[0];
    }

    private String cmdWaitFrame(int slot, int maxMs) {
        if (maxMs < 100) maxMs = 100;
        if (maxMs > 3000) maxMs = 3000;
        DisplaySlot ds;
        synchronized (slotLock) {
            ds = slotsByIdx.get(slot);
        }
        long baseFrames = ds != null ? ds.launchBaseFrames : 0;
        long targetFrames = baseFrames + 3;
        long start = System.currentTimeMillis();
        long frames = getSlotFrames(slot);
        while (frames < targetFrames && (System.currentTimeMillis() - start) < maxMs) {
            try { Thread.sleep(25); } catch (InterruptedException ignored) { break; }
            frames = getSlotFrames(slot);
        }
        // Give host pipelined DisplayVk 1 VSync (~40ms) to finish presenting the first non-black app frame
        if (frames >= targetFrames) {
            try { Thread.sleep(45); } catch (InterruptedException ignored) {}
        }
        return "{\"ok\":true,\"frames\":" + frames + ",\"base\":" + baseFrames + "}";
    }

    private String dumpServiceDirect(String serviceName, Object cachedSvc, String[] args, int maxBytes) {
        Object readPfd = null;
        Object writePfd = null;
        java.io.InputStream is = null;
        try {
            Object binder = null;
            if (cachedSvc != null) {
                try {
                    binder = cachedSvc.getClass().getMethod("asBinder").invoke(cachedSvc);
                } catch (Throwable ignored) {}
            }
            if (binder == null) {
                Class<?> smCls = Class.forName("android.os.ServiceManager");
                binder = smCls.getMethod("getService", String.class).invoke(null, serviceName);
            }
            if (binder == null) return null;

            Class<?> pfdCls = Class.forName("android.os.ParcelFileDescriptor");
            Object[] pipe = (Object[]) pfdCls.getMethod("createPipe").invoke(null);
            if (pipe == null || pipe.length < 2) return null;
            readPfd = pipe[0];
            writePfd = pipe[1];

            java.io.FileDescriptor writeFd = (java.io.FileDescriptor) pfdCls.getMethod("getFileDescriptor").invoke(writePfd);
            java.io.FileDescriptor readFd = (java.io.FileDescriptor) pfdCls.getMethod("getFileDescriptor").invoke(readPfd);

            // Non-blocking Binder dumpAsync: zero fork(), zero /system/bin/sh, zero dumpsys subprocess!
            binder.getClass().getMethod("dumpAsync", java.io.FileDescriptor.class, String[].class)
                    .invoke(binder, writeFd, args);

            // Close our write end immediately so readFd receives EOF once the service finishes dumping.
            pfdCls.getMethod("close").invoke(writePfd);
            writePfd = null;

            is = new java.io.FileInputStream(readFd);
            byte[] buf = new byte[4096];
            java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream(16384);
            int n;
            while ((n = is.read(buf)) > 0) {
                int take = Math.min(n, maxBytes - baos.size());
                if (take > 0) baos.write(buf, 0, take);
                if (baos.size() >= maxBytes) break;
            }
            return baos.toString("UTF-8");
        } catch (Throwable t) {
            return null;
        } finally {
            if (is != null) {
                try { is.close(); } catch (Throwable ignored) {}
            }
            if (writePfd != null) {
                try { writePfd.getClass().getMethod("close").invoke(writePfd); } catch (Throwable ignored) {}
            }
            if (readPfd != null) {
                try { readPfd.getClass().getMethod("close").invoke(readPfd); } catch (Throwable ignored) {}
            }
        }
    }

    private String dumpWindowDisplaysDirect() {
        return dumpServiceDirect("window", windowMgr, new String[] { "displays" }, 131072);
    }

    private String dumpActivityActivitiesDirect() {
        return dumpServiceDirect("activity", am, new String[] { "activities" }, 262144);
    }

    private static int parseOrientationToken(String raw) {
        if (raw == null) return Integer.MIN_VALUE;
        String s = raw.trim();
        if (s.isEmpty()) return Integer.MIN_VALUE;
        // Strip trailing comments/spaces
        int sp = s.indexOf(' ');
        if (sp > 0) s = s.substring(0, sp).trim();
        if (s.startsWith("SCREEN_ORIENTATION_")) s = s.substring("SCREEN_ORIENTATION_".length());
        try {
            return Integer.parseInt(s);
        } catch (NumberFormatException ignored) {}
        if ("UNSPECIFIED".equals(s)) return -1;
        if ("LANDSCAPE".equals(s)) return 0;
        if ("PORTRAIT".equals(s)) return 1;
        if ("USER".equals(s)) return 2;
        if ("BEHIND".equals(s)) return 3;
        if ("SENSOR".equals(s)) return 4;
        if ("NOSENSOR".equals(s)) return 5;
        if ("SENSOR_LANDSCAPE".equals(s)) return 6;
        if ("SENSOR_PORTRAIT".equals(s)) return 7;
        if ("REVERSE_LANDSCAPE".equals(s)) return 8;
        if ("REVERSE_PORTRAIT".equals(s)) return 9;
        if ("FULL_SENSOR".equals(s)) return 10;
        if ("USER_LANDSCAPE".equals(s)) return 11;
        if ("USER_PORTRAIT".equals(s)) return 12;
        if ("FULL_USER".equals(s)) return 13;
        if ("LOCKED".equals(s)) return 14;
        return Integer.MIN_VALUE;
    }

    private static int parseTopRequestedOrientation(String actDump, int displayId) {
        if (actDump == null || actDump.isEmpty()) return Integer.MIN_VALUE;
        String marker = "Display #" + displayId + " ";
        int start = actDump.indexOf(marker);
        if (start < 0) return Integer.MIN_VALUE;
        int nextDisp = actDump.indexOf("\nDisplay #", start + marker.length());
        String sec = nextDisp > start ? actDump.substring(start, nextDisp) : actDump.substring(start);
        // Find top Hist #0 activity's requestedOrientation= inside this display section
        int histIdx = sec.indexOf("* Hist  #0:");
        if (histIdx < 0) histIdx = sec.indexOf("* Hist #0:");
        int searchFrom = histIdx >= 0 ? histIdx : 0;
        int oriIdx = sec.indexOf("requestedOrientation=", searchFrom);
        if (oriIdx < 0) return Integer.MIN_VALUE;
        int valStart = oriIdx + "requestedOrientation=".length();
        int nl = sec.indexOf('\n', valStart);
        String tok = nl > valStart ? sec.substring(valStart, nl) : sec.substring(valStart);
        return parseOrientationToken(tok);
    }

    private void systemBarWatchLoop() {
        log("systemBarWatchLoop started");
        while (true) {
            try {
                Thread.sleep(450);
                List<DisplaySlot> active;
                synchronized (slotLock) {
                    if (slotsByIdx.isEmpty()) continue;
                    active = new ArrayList<DisplaySlot>(slotsByIdx.values());
                }
                String dump = dumpWindowDisplaysDirect();
                if (dump == null || dump.isEmpty()) {
                    dump = runShellQuick("dumpsys window displays");
                }
                String actDump = dumpActivityActivitiesDirect();
                if (dump == null || dump.isEmpty()) continue;

                for (DisplaySlot ds : active) {
                    String marker = "Display: mDisplayId=" + ds.androidDisplayId;
                    int start = dump.indexOf(marker);
                    if (start < 0) continue;
                    int nextDisp = dump.indexOf("Display: mDisplayId=", start + marker.length());
                    String sec = nextDisp > start ? dump.substring(start, nextDisp) : dump.substring(start);

                    boolean lightStatus = false;
                    boolean lightNav = false;
                    int appIdx = sec.indexOf("mLastAppearance=");
                    if (appIdx >= 0) {
                        int nl = sec.indexOf('\n', appIdx);
                        String appLine = nl > appIdx ? sec.substring(appIdx, nl) : sec.substring(appIdx);
                        if (appLine.contains("LIGHT_STATUS_BARS")) lightStatus = true;
                        if (appLine.contains("LIGHT_NAVIGATION_BARS")) lightNav = true;
                    }

                    boolean statusVis = true;
                    boolean navVis = true;
                    int sbIdx = sec.indexOf("type=statusBars");
                    if (sbIdx >= 0) {
                        int nl = sec.indexOf('\n', sbIdx);
                        String sbLine = nl > sbIdx ? sec.substring(sbIdx, nl) : sec.substring(sbIdx);
                        if (sbLine.contains("visible=false")) statusVis = false;
                    }
                    int nbIdx = sec.indexOf("type=navigationBars");
                    if (nbIdx >= 0) {
                        int nl = sec.indexOf('\n', nbIdx);
                        String nbLine = nl > nbIdx ? sec.substring(nbIdx, nl) : sec.substring(nbIdx);
                        if (nbLine.contains("visible=false")) navVis = false;
                    }

                    int sig = (lightStatus ? 1 : 0) | (statusVis ? 2 : 0) | (lightNav ? 4 : 0) | (navVis ? 8 : 0);
                    if (sig != ds.lastBarSig) {
                        ds.lastBarSig = sig;
                        String ev = "{\"event\":\"SYSTEM_BAR_CHANGED\""
                                + ",\"slot\":" + ds.slot
                                + ",\"lightStatusBar\":" + (lightStatus ? "true" : "false")
                                + ",\"statusBarVisible\":" + (statusVis ? "true" : "false")
                                + ",\"lightNavBar\":" + (lightNav ? "true" : "false")
                                + ",\"navBarVisible\":" + (navVis ? "true" : "false")
                                + "}";
                        log("Emit " + ev);
                        broadcastEvent(ev);
                    }

                    int reqOri = parseTopRequestedOrientation(actDump, ds.androidDisplayId);
                    if (reqOri != Integer.MIN_VALUE && reqOri != 3 /* BEHIND */ && reqOri != ds.lastRequestedOri) {
                        ds.lastRequestedOri = reqOri;
                        String oev = "{\"event\":\"APP_ORIENTATION_CHANGED\""
                                + ",\"slot\":" + ds.slot
                                + ",\"orientation\":" + reqOri
                                + "}";
                        log("Emit " + oev);
                        broadcastEvent(oev);
                    }
                }
            } catch (Throwable ignored) {
            }
        }
    }

    private String runShellQuick(String sh) {
        Process p = null;
        BufferedReader br = null;
        try {
            p = new ProcessBuilder("/system/bin/sh", "-c", sh).redirectErrorStream(true).start();
            try { p.getOutputStream().close(); } catch (Throwable ignored) {}
            br = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
            StringBuilder sb = new StringBuilder();
            String line;
            while ((line = br.readLine()) != null) {
                if (sb.length() > 0) sb.append('\n');
                sb.append(line);
                if (sb.length() > 65536) break;
            }
            if (!p.waitFor(2000, java.util.concurrent.TimeUnit.MILLISECONDS)) {
                p.destroyForcibly();
            }
            return sb.toString();
        } catch (Throwable t) {
            return "";
        } finally {
            if (br != null) {
                try { br.close(); } catch (Throwable ignored) {}
            }
            if (p != null) {
                try { p.getInputStream().close(); } catch (Throwable ignored) {}
                try { p.getErrorStream().close(); } catch (Throwable ignored) {}
                try { p.getOutputStream().close(); } catch (Throwable ignored) {}
                try { p.destroyForcibly(); } catch (Throwable ignored) {}
            }
        }
    }

    private String cmdResizeDisplay(int slot, int w, int h, int dpi) throws Exception {
        if (w < 240) w = 240;
        if (h < 240) h = 240;
        if (dpi < 120) dpi = 240;

        synchronized (resizeLock) {
            DisplaySlot ds;
            synchronized (slotLock) {
                ds = slotsByIdx.get(slot);
            }
            if (ds == null) return "{\"ok\":false,\"error\":\"slot not active\"}";
            if (ds.width == w && ds.height == h && ds.dpi == dpi) {
                return "{\"ok\":true,\"slot\":" + slot + ",\"displayId\":" + ds.androidDisplayId
                        + ",\"width\":" + w + ",\"height\":" + h + ",\"dpi\":" + dpi + ",\"unchanged\":true}";
            }

            if (displayMgr == null) {
                refreshServicesOnce();
                if (displayMgr == null) {
                    return "{\"ok\":false,\"error\":\"DisplayManager not ready\"}";
                }
            }
            long newReader = nativeCreateReader(slot, w, h, presentSockPath);
            if (newReader == 0) {
                return "{\"ok\":false,\"error\":\"new AImageReader failed\"}";
            }
            Surface newSurface = nativeGetReaderSurface(newReader);
            if (newSurface == null) {
                nativeDestroyReader(newReader);
                return "{\"ok\":false,\"error\":\"new getWindow failed\"}";
            }

            Class<?> cbIface = Class.forName("android.hardware.display.IVirtualDisplayCallback");
            displayMgr.getClass().getMethod("resizeVirtualDisplay", cbIface, int.class, int.class, int.class)
                    .invoke(displayMgr, ds.callback, w, h, dpi);
            displayMgr.getClass().getMethod("setVirtualDisplaySurface", cbIface, Surface.class)
                    .invoke(displayMgr, ds.callback, newSurface);
            try {
                Object wm = windowMgr != null ? windowMgr : asInterface("android.view.IWindowManager$Stub",
                        Class.forName("android.os.ServiceManager").getMethod("getService", String.class)
                                .invoke(null, "window"));
                lockVirtualDisplayUpright(wm, ds.androidDisplayId);
            } catch (Throwable ignored) {}

            long oldReader = ds.readerHandle;
            Surface oldSurface = ds.surface;
            ds.readerHandle = newReader;
            ds.surface = newSurface;
            ds.width = w;
            ds.height = h;
            ds.dpi = dpi;

            if (oldSurface != null) oldSurface.release();
            if (oldReader != 0) nativeDestroyReader(oldReader);

            log("Resized VirtualDisplay slot=" + slot + " displayId=" + ds.androidDisplayId
                    + " -> " + w + "x" + h + "@" + dpi + "dpi");
            return "{\"ok\":true,\"slot\":" + slot + ",\"displayId\":" + ds.androidDisplayId
                    + ",\"width\":" + w + ",\"height\":" + h + ",\"dpi\":" + dpi + "}";
        }
    }

    private String cmdDestroyDisplay(int slot) {
        DisplaySlot ds;
        synchronized (slotLock) {
            ds = slotsByIdx.remove(slot);
            if (ds != null) {
                slotsByAndroidId.remove(ds.androidDisplayId);
            }
        }
        if (ds == null) {
            return "{\"ok\":true,\"slot\":" + slot + ",\"existed\":false}";
        }
        removeInsetsWindows(ds);
        try {
            if (inputMgr != null && ds.inputPort != null) {
                inputMgr.getClass().getMethod("removeUniqueIdAssociation", String.class)
                        .invoke(inputMgr, ds.inputPort);
            }
        } catch (Throwable ignored) {}
        try {
            if (displayMgr != null && ds.callback != null) {
                Class<?> cbIface = Class.forName("android.hardware.display.IVirtualDisplayCallback");
                displayMgr.getClass().getMethod("releaseVirtualDisplay", cbIface)
                        .invoke(displayMgr, ds.callback);
            }
        } catch (Throwable ignored) {}
        try {
            if (ds.surface != null) ds.surface.release();
        } catch (Throwable ignored) {}
        if (ds.readerHandle != 0) {
            nativeDestroyReader(ds.readerHandle);
            ds.readerHandle = 0;
        }
        log("Destroyed VirtualDisplay slot=" + slot + " displayId=" + ds.androidDisplayId);
        return "{\"ok\":true,\"slot\":" + slot + ",\"existed\":true}";
    }

    private boolean moveTaskCleanly(final int taskId, final int targetSlot, final int targetDisplayId, String reason) throws Exception {
        if (atm == null) {
            refreshServicesOnce();
            if (atm == null) return false;
        }
        Object info = findRootTaskInfo(taskId);
        if (info == null || getIntField(info, "numActivities", 0) <= 0) {
            log("moveTaskCleanly(" + reason + "): task=" + taskId + " vanished before move");
            return false;
        }
        final int srcDisplayId = getIntField(info, "displayId", -1);
        if (srcDisplayId == targetDisplayId) {
            try {
                atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, targetDisplayId);
            } catch (Throwable ignored) {}
            return true;
        }

        // Wait for any in-flight Android 14 Shell Transition (DefaultTransitionHandler OPEN
        // animation on srcDisplayId) to finish before calling moveRootTaskToDisplay. Moving a
        // task mid-transition lets the old transition's finishTransaction reparent Surface(Task)
        // back onto srcDisplayId while WM bounds belong to targetDisplayId!
        Long seenAt = taskFirstSeenMs.get(Integer.valueOf(taskId));
        if (srcDisplayId > 0 && seenAt != null) {
            float animScale = getTransitionAnimationScale();
            long settleMs = Math.min(1200L, Math.max(250L, Math.round(850.0f * Math.max(0.25f, animScale))));
            long elapsed = System.currentTimeMillis() - seenAt.longValue();
            if (elapsed < settleMs) {
                long waitMs = settleMs - elapsed;
                log("Waiting " + waitMs + "ms for srcDisplayId=" + srcDisplayId
                        + " Shell Transition to settle before moving task=" + taskId);
                try { Thread.sleep(waitMs); } catch (InterruptedException ignored) {}
            }
            // Re-check task survived cold-start / transition
            info = findRootTaskInfo(taskId);
            if (info == null || getIntField(info, "numActivities", 0) <= 0) {
                log("moveTaskCleanly(" + reason + "): task=" + taskId + " exited during settle wait");
                return false;
            }
        }

        final long framesBefore = getSlotFrames(targetSlot);
        atm.getClass().getMethod("moveRootTaskToDisplay", int.class, int.class)
                .invoke(atm, taskId, targetDisplayId);
        try { Thread.sleep(60); } catch (InterruptedException ignored) {}
        if (srcDisplayId > 0 && srcDisplayId != targetDisplayId) {
            try {
                atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, srcDisplayId);
            } catch (Throwable ignored) {}
            try { Thread.sleep(30); } catch (InterruptedException ignored) {}
        }
        try {
            atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, targetDisplayId);
        } catch (Throwable ignored) {}

        // Self-healing watchdog: if an unusually slow Shell Transition (>900ms) STILL finished
        // after moveRootTaskToDisplay and yanked Surface(name=Task) back onto srcDisplayId,
        // targetSlot stays stuck at frames <= framesBefore + 1. Detect and reparent cleanly once.
        if (targetSlot > 0 && srcDisplayId > 0) {
            Thread heal = new Thread(new Runnable() {
                @Override
                public void run() {
                    try {
                        Thread.sleep(700);
                        DisplaySlot cur;
                        synchronized (slotLock) {
                            cur = slotsByIdx.get(targetSlot);
                        }
                        if (cur == null || cur.androidDisplayId != targetDisplayId) return;
                        Object tNow = findRootTaskInfo(taskId);
                        if (tNow == null || getIntField(tNow, "numActivities", 0) <= 0) return;
                        if (getIntField(tNow, "displayId", -1) != targetDisplayId) return;
                        long framesNow = getSlotFrames(targetSlot);
                        if (framesNow <= framesBefore + 1) {
                            log("Watchdog: slot=" + targetSlot + " displayId=" + targetDisplayId
                                    + " stuck at frames=" + framesNow + " after move of task=" + taskId
                                    + "; triggering clean reparent");
                            atm.getClass().getMethod("moveRootTaskToDisplay", int.class, int.class)
                                    .invoke(atm, taskId, 0);
                            Thread.sleep(180);
                            atm.getClass().getMethod("moveRootTaskToDisplay", int.class, int.class)
                                    .invoke(atm, taskId, targetDisplayId);
                            Thread.sleep(50);
                            try {
                                atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, srcDisplayId);
                            } catch (Throwable ignored) {}
                            Thread.sleep(30);
                            try {
                                atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, targetDisplayId);
                            } catch (Throwable ignored) {}
                        }
                    } catch (Throwable t) {
                        log("Watchdog reparent warning: " + t);
                    }
                }
            }, "svbox-reparent-check");
            heal.setDaemon(true);
            heal.start();
        }
        return true;
    }

    private int startActivityOnDisplay(String pkg, String comp, int displayId) throws Exception {
        if (atm == null) {
            refreshServicesOnce();
            if (atm == null) return -1;
        }
        Class<?> intentCls = Class.forName("android.content.Intent");
        Object intent = intentCls.getConstructor(String.class).newInstance("android.intent.action.MAIN");
        intentCls.getMethod("addCategory", String.class).invoke(intent, "android.intent.category.LAUNCHER");
        intentCls.getMethod("addFlags", int.class).invoke(intent, 0x10200000 /* NEW_TASK | RESET_TASK_IF_NEEDED */);
        if (comp != null && !comp.isEmpty()) {
            Class<?> cnCls = Class.forName("android.content.ComponentName");
            Object cn = cnCls.getMethod("unflattenFromString", String.class).invoke(null, comp);
            if (cn != null) {
                intentCls.getMethod("setComponent", cnCls).invoke(intent, cn);
            } else {
                intentCls.getMethod("setPackage", String.class).invoke(intent, pkg);
            }
        } else {
            intentCls.getMethod("setPackage", String.class).invoke(intent, pkg);
        }

        Class<?> aoCls = Class.forName("android.app.ActivityOptions");
        Object opts = aoCls.getMethod("makeBasic").invoke(null);
        aoCls.getMethod("setLaunchDisplayId", int.class).invoke(opts, displayId);
        Object bundle = aoCls.getMethod("toBundle").invoke(opts);

        Class<?> appThreadCls = Class.forName("android.app.IApplicationThread");
        Class<?> ibinderCls = Class.forName("android.os.IBinder");
        Class<?> profCls = Class.forName("android.app.ProfilerInfo");
        Class<?> bundleCls = Class.forName("android.os.Bundle");
        Method startAsUser = atm.getClass().getMethod("startActivityAsUser",
                appThreadCls, String.class, String.class, intentCls, String.class,
                ibinderCls, String.class, int.class, int.class, profCls, bundleCls, int.class);
        return ((Integer) startAsUser.invoke(atm,
                null, "com.android.shell", null, intent, null, null, null, 0, 0, null, bundle, 0)).intValue();
    }

    private String cmdLaunchApp(int slot, String pkg, String comp) throws Exception {
        int displayId = 0;
        if (slot > 0) {
            synchronized (slotLock) {
                DisplaySlot ds = slotsByIdx.get(slot);
                if (ds == null) return "{\"ok\":false,\"error\":\"slot not active\"}";
                ds.boundPkg = pkg;
                ds.launchBaseFrames = getSlotFrames(slot);
                displayId = ds.androidDisplayId;
            }
        }

        // If the app ALREADY has a live task (e.g. on display 0 or another display), move it
        // cleanly onto our target VirtualDisplay instead of letting ActivityStarter bring the
        // old task to front on display 0 and leave this slot black!
        if (slot > 0) {
            Object existing = findLiveTaskForPackage(pkg);
            if (existing != null) {
                int existingTid = getIntField(existing, "taskId", -1);
                int existingDid = getIntField(existing, "displayId", -1);
                if (existingTid > 0) {
                    if (existingDid == displayId) {
                        try {
                            atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, displayId);
                        } catch (Throwable ignored) {}
                        log("Reused existing task=" + existingTid + " for " + pkg + " already on slot=" + slot + " displayId=" + displayId);
                        return "{\"ok\":true,\"rc\":0,\"reused\":true,\"taskId\":" + existingTid + ",\"displayId\":" + displayId + "}";
                    } else if (existingDid >= 0) {
                        boolean moved = moveTaskCleanly(existingTid, slot, displayId, "launch-reuse:" + pkg);
                        if (moved) {
                            log("Moved existing task=" + existingTid + " (" + pkg + ") from displayId=" + existingDid
                                    + " to slot=" + slot + " displayId=" + displayId);
                            return "{\"ok\":true,\"rc\":0,\"moved\":true,\"taskId\":" + existingTid + ",\"displayId\":" + displayId + "}";
                        }
                    }
                }
            }
        }

        // Resolve launcher component if not supplied
        boolean callerProvidedComp = (comp != null && !comp.isEmpty());
        if (!callerProvidedComp) {
            comp = resolveLauncherComponent(pkg);
        }

        int rc = startActivityOnDisplay(pkg, comp, displayId);
        // Retry once with freshly resolved launcher component if cached component became stale (e.g. rc=-92)
        if (rc < 0 && callerProvidedComp) {
            String freshComp = resolveLauncherComponent(pkg);
            if (freshComp != null && !freshComp.isEmpty() && !freshComp.equals(comp)) {
                log("Retrying launch of " + pkg + " with fresh component " + freshComp + " (stale=" + comp + " rc=" + rc + ")");
                comp = freshComp;
                rc = startActivityOnDisplay(pkg, comp, displayId);
            }
        }

        // Post-launch verification for secondary displays: if Android routed a singleTask/reused
        // task onto display 0 (or another display) instead of displayId, pull it onto displayId!
        if (rc >= 0 && slot > 0) {
            for (int attempt = 0; attempt < 6; attempt++) {
                Object live = findLiveTaskForPackage(pkg);
                if (live != null) {
                    int liveTid = getIntField(live, "taskId", -1);
                    int liveDid = getIntField(live, "displayId", -1);
                    if (liveTid > 0) {
                        if (liveDid == displayId) {
                            break;
                        }
                        if (liveDid >= 0 && liveDid != displayId) {
                            log("Post-launch redirect: " + pkg + " task=" + liveTid
                                    + " landed on displayId=" + liveDid + " instead of " + displayId + "; moving");
                            moveTaskCleanly(liveTid, slot, displayId, "post-launch-fix:" + pkg);
                            break;
                        }
                    }
                }
                try { Thread.sleep(100); } catch (InterruptedException ignored) {}
            }
        }

        try {
            atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, displayId);
        } catch (Throwable ignored) {}

        log("Launched " + pkg + " (" + comp + ") on slot=" + slot + " displayId=" + displayId + " rc=" + rc);
        return "{\"ok\":" + (rc >= 0 ? "true" : "false")
                + ",\"rc\":" + rc + ",\"displayId\":" + displayId
                + ",\"component\":" + jsonStr(comp != null ? comp : "") + "}";
    }

    private String cmdMoveTask(int taskId, int targetSlot, String newPkg) throws Exception {
        int targetDisplayId = 0;
        if (targetSlot > 0) {
            synchronized (slotLock) {
                DisplaySlot ds = slotsByIdx.get(targetSlot);
                if (ds == null) return "{\"ok\":false,\"error\":\"target slot not active\"}";
                if (newPkg != null && !newPkg.isEmpty()) {
                    ds.boundPkg = newPkg;
                }
                targetDisplayId = ds.androidDisplayId;
            }
        }
        boolean ok = moveTaskCleanly(taskId, targetSlot, targetDisplayId, "MOVE_TASK");
        if (!ok) {
            return "{\"ok\":false,\"taskId\":" + taskId + ",\"error\":\"task no longer exists\"}";
        }
        log("Moved task=" + taskId + " to slot=" + targetSlot + " displayId=" + targetDisplayId);
        return "{\"ok\":true,\"taskId\":" + taskId + ",\"displayId\":" + targetDisplayId + "}";
    }

    private String cmdPopOutEmulator(int targetSlot) throws Exception {
        if (atm == null) {
            refreshServicesOnce();
            if (atm == null) return "{\"ok\":false,\"error\":\"ActivityTaskManager not ready\"}";
        }
        int targetDisplayId;
        DisplaySlot ds;
        synchronized (slotLock) {
            ds = slotsByIdx.get(targetSlot);
            if (ds == null) return "{\"ok\":false,\"error\":\"target slot not active\"}";
            targetDisplayId = ds.androidDisplayId;
        }
        @SuppressWarnings("unchecked")
        List<Object> tasks = (List<Object>) atm.getClass()
                .getMethod("getAllRootTaskInfosOnDisplay", int.class).invoke(atm, 0);
        if (tasks != null) {
            for (Object t : tasks) {
                int tid = getIntField(t, "taskId", -1);
                Object top = getFieldObj(t, "topActivity");
                if (tid <= 0 || top == null) continue;
                String pkg = (String) top.getClass().getMethod("getPackageName").invoke(top);
                String comp = (String) top.getClass().getMethod("flattenToShortString").invoke(top);
                if (pkg == null || EXEMPT_CROSS_APP_PKGS.contains(pkg)) continue;
                ds.boundPkg = pkg;
                atm.getClass().getMethod("moveRootTaskToDisplay", int.class, int.class)
                        .invoke(atm, tid, targetDisplayId);
                try {
                    atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, targetDisplayId);
                } catch (Throwable ignored) {}
                return "{\"ok\":true,\"taskId\":" + tid
                        + ",\"packageName\":" + jsonStr(pkg)
                        + ",\"component\":" + jsonStr(comp)
                        + ",\"label\":" + jsonStr(resolveAppLabel(pkg))
                        + ",\"displayId\":" + targetDisplayId + "}";
            }
        }
        return "{\"ok\":false,\"error\":\"no movable app task on display 0\"}";
    }

    private String cmdPullBackToEmulator(int fromSlot) throws Exception {
        if (atm == null) {
            refreshServicesOnce();
            if (atm == null) return "{\"ok\":false,\"error\":\"ActivityTaskManager not ready\"}";
        }
        DisplaySlot ds;
        synchronized (slotLock) {
            ds = slotsByIdx.get(fromSlot);
        }
        if (ds == null) return "{\"ok\":false,\"error\":\"slot not active\"}";
        @SuppressWarnings("unchecked")
        List<Object> tasks = (List<Object>) atm.getClass()
                .getMethod("getAllRootTaskInfosOnDisplay", int.class).invoke(atm, ds.androidDisplayId);
        int moved = 0;
        if (tasks != null) {
            for (Object t : tasks) {
                int tid = getIntField(t, "taskId", -1);
                if (tid > 0) {
                    atm.getClass().getMethod("moveRootTaskToDisplay", int.class, int.class)
                            .invoke(atm, tid, 0);
                    moved++;
                }
            }
        }
        try {
            atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, 0);
        } catch (Throwable ignored) {}
        return "{\"ok\":true,\"moved\":" + moved + "}";
    }

    private String cmdFocusDisplay(int slot) throws Exception {
        if (atm == null) {
            refreshServicesOnce();
            if (atm == null) return "{\"ok\":false,\"error\":\"ActivityTaskManager not ready\"}";
        }
        int displayId = 0;
        if (slot > 0) {
            synchronized (slotLock) {
                DisplaySlot ds = slotsByIdx.get(slot);
                if (ds == null) return "{\"ok\":false,\"error\":\"slot not active\"}";
                displayId = ds.androidDisplayId;
            }
        }
        atm.getClass().getMethod("focusTopTask", int.class).invoke(atm, displayId);
        return "{\"ok\":true,\"displayId\":" + displayId + "}";
    }

    private String cmdSendKey(int slot, int keyCode, int metaState) throws Exception {
        int displayId = resolveDisplayIdForSlot(slot);
        if (displayId < 0) return "{\"ok\":false,\"error\":\"slot not active\"}";
        injectSingleKey(displayId, keyCode, metaState);
        return "{\"ok\":true,\"displayId\":" + displayId + ",\"keyCode\":" + keyCode + "}";
    }

    private int resolveDisplayIdForSlot(int slot) {
        if (slot <= 0) return 0;
        synchronized (slotLock) {
            DisplaySlot ds = slotsByIdx.get(slot);
            return ds != null ? ds.androidDisplayId : -1;
        }
    }

    private void injectSingleKey(int displayId, int keyCode, int metaState) throws Exception {
        if (inputMgr == null) {
            refreshServicesOnce();
            if (inputMgr == null) {
                throw new IllegalStateException("InputManager not ready");
            }
        }
        long now = ((Long) Class.forName("android.os.SystemClock")
                .getMethod("uptimeMillis").invoke(null)).longValue();
        Class<?> keCls = Class.forName("android.view.KeyEvent");
        Class<?> ieCls = Class.forName("android.view.InputEvent");
        Constructor<?> keCtor = keCls.getConstructor(
                long.class, long.class, int.class, int.class, int.class,
                int.class, int.class, int.class, int.class, int.class);
        Method setDisp = ieCls.getMethod("setDisplayId", int.class);
        Method inject = inputMgr.getClass().getMethod("injectInputEvent", ieCls, int.class);

        Object down = keCtor.newInstance(now, now, 0 /* ACTION_DOWN */, keyCode, 0, metaState, -1, 0, 0, 0x101 /* KEYBOARD */);
        setDisp.invoke(down, displayId);
        inject.invoke(inputMgr, down, 0 /* ASYNC */);

        Object up = keCtor.newInstance(now, now + 15, 1 /* ACTION_UP */, keyCode, 0, metaState, -1, 0, 0, 0x101);
        setDisp.invoke(up, displayId);
        inject.invoke(inputMgr, up, 0 /* ASYNC */);
    }

    private Method cachedUptimeMs;
    private Class<?> cachedMotionEventCls;
    private Class<?> cachedPtrPropsCls;
    private Class<?> cachedPtrCoordsCls;
    private Method cachedMotionObtain;
    private Method cachedMotionRecycle;
    private Method cachedSetAxisValue;
    private Method cachedSetDispId;
    private Method cachedInjectInput;

    private void ensureScrollReflect() throws Exception {
        if (cachedMotionObtain != null) return;
        cachedUptimeMs = Class.forName("android.os.SystemClock").getMethod("uptimeMillis");
        cachedMotionEventCls = Class.forName("android.view.MotionEvent");
        cachedPtrPropsCls = Class.forName("android.view.MotionEvent$PointerProperties");
        cachedPtrCoordsCls = Class.forName("android.view.MotionEvent$PointerCoords");
        Class<?> ieCls = Class.forName("android.view.InputEvent");
        Object propsArr = java.lang.reflect.Array.newInstance(cachedPtrPropsCls, 0);
        Object coordsArr = java.lang.reflect.Array.newInstance(cachedPtrCoordsCls, 0);
        cachedMotionObtain = cachedMotionEventCls.getMethod(
                "obtain",
                long.class, long.class, int.class, int.class,
                propsArr.getClass(), coordsArr.getClass(),
                int.class, int.class, float.class, float.class,
                int.class, int.class, int.class, int.class);
        cachedMotionRecycle = cachedMotionEventCls.getMethod("recycle");
        cachedSetAxisValue = cachedPtrCoordsCls.getMethod("setAxisValue", int.class, float.class);
        cachedSetDispId = ieCls.getMethod("setDisplayId", int.class);
        cachedInjectInput = inputMgr.getClass().getMethod("injectInputEvent", ieCls, int.class);
    }

    private String cmdInjectScroll(int slot, float nx, float ny, float vscroll, float hscroll) throws Exception {
        int displayId = resolveDisplayIdForSlot(slot);
        if (displayId < 0) return "{\"ok\":false,\"error\":\"slot not active\"}";
        if (inputMgr == null) {
            refreshServicesOnce();
            if (inputMgr == null) return "{\"ok\":false,\"error\":\"InputManager not ready\"}";
        }
        int dw = 720;
        int dh = 1280;
        if (slot <= 0) {
            try {
                if (displayMgr != null) {
                    Object dInfo = displayMgr.getClass().getMethod("getDisplayInfo", int.class)
                            .invoke(displayMgr, 0);
                    if (dInfo != null) {
                        Object lwObj = getFieldObj(dInfo, "logicalWidth");
                        Object lhObj = getFieldObj(dInfo, "logicalHeight");
                        int lw = (lwObj instanceof Number) ? ((Number) lwObj).intValue() : 0;
                        int lh = (lhObj instanceof Number) ? ((Number) lhObj).intValue() : 0;
                        if (lw > 0 && lh > 0) {
                            dw = lw;
                            dh = lh;
                        }
                    }
                }
            } catch (Throwable ignored) {}
        } else {
            synchronized (slotLock) {
                DisplaySlot ds = slotsByIdx.get(slot);
                if (ds != null && ds.width > 0 && ds.height > 0) {
                    dw = ds.width;
                    dh = ds.height;
                }
            }
        }
        float cx = Math.max(0.0f, Math.min(1.0f, nx)) * dw;
        float cy = Math.max(0.0f, Math.min(1.0f, ny)) * dh;

        ensureScrollReflect();
        long now = ((Long) cachedUptimeMs.invoke(null)).longValue();
        Object propsArr = java.lang.reflect.Array.newInstance(cachedPtrPropsCls, 1);
        Object prop = cachedPtrPropsCls.getConstructor().newInstance();
        cachedPtrPropsCls.getField("id").setInt(prop, 0);
        cachedPtrPropsCls.getField("toolType").setInt(prop, 3 /* TOOL_TYPE_MOUSE */);
        java.lang.reflect.Array.set(propsArr, 0, prop);

        Object coordsArr = java.lang.reflect.Array.newInstance(cachedPtrCoordsCls, 1);
        Object coord = cachedPtrCoordsCls.getConstructor().newInstance();
        cachedPtrCoordsCls.getField("x").setFloat(coord, cx);
        cachedPtrCoordsCls.getField("y").setFloat(coord, cy);
        if (Math.abs(vscroll) > 1e-4f) {
            cachedSetAxisValue.invoke(coord, 9 /* AXIS_VSCROLL */, vscroll);
        }
        if (Math.abs(hscroll) > 1e-4f) {
            cachedSetAxisValue.invoke(coord, 10 /* AXIS_HSCROLL */, hscroll);
        }
        java.lang.reflect.Array.set(coordsArr, 0, coord);

        Object ev = cachedMotionObtain.invoke(
                null,
                Long.valueOf(now), Long.valueOf(now),
                Integer.valueOf(8 /* ACTION_SCROLL */), Integer.valueOf(1),
                propsArr, coordsArr,
                Integer.valueOf(0), Integer.valueOf(0),
                Float.valueOf(1.0f), Float.valueOf(1.0f),
                Integer.valueOf(0), Integer.valueOf(0),
                Integer.valueOf(0x2002 /* SOURCE_MOUSE */), Integer.valueOf(0));
        try {
            cachedSetDispId.invoke(ev, Integer.valueOf(displayId));
            cachedInjectInput.invoke(inputMgr, ev, Integer.valueOf(0 /* ASYNC */));
        } finally {
            try { cachedMotionRecycle.invoke(ev); } catch (Throwable ignored) {}
        }
        return "{\"ok\":true}";
    }

    private boolean setAndroidClipboardText(String text) {
        if (clipboardMgr == null || text == null) return false;
        try {
            Class<?> cdCls = Class.forName("android.content.ClipData");
            Object clip = cdCls.getMethod("newPlainText", CharSequence.class, CharSequence.class)
                    .invoke(null, "svbox", text);
            Method[] methods = clipboardMgr.getClass().getMethods();
            for (Method m : methods) {
                if (!"setPrimaryClip".equals(m.getName())) continue;
                Class<?>[] pt = m.getParameterTypes();
                if (pt.length == 5) {
                    m.invoke(clipboardMgr, clip, "com.android.shell", null, 0, 0);
                    return true;
                } else if (pt.length == 4) {
                    m.invoke(clipboardMgr, clip, "com.android.shell", null, 0);
                    return true;
                } else if (pt.length == 3) {
                    m.invoke(clipboardMgr, clip, "com.android.shell", 0);
                    return true;
                }
            }
        } catch (Throwable t) {
            log("setAndroidClipboardText failed: " + t);
        }
        return false;
    }

    private String getAndroidClipboardText() {
        if (clipboardMgr == null) return null;
        try {
            Object clip = null;
            Method[] methods = clipboardMgr.getClass().getMethods();
            for (Method m : methods) {
                if (!"getPrimaryClip".equals(m.getName())) continue;
                Class<?>[] pt = m.getParameterTypes();
                if (pt.length == 4) {
                    clip = m.invoke(clipboardMgr, "com.android.shell", null, 0, 0);
                    break;
                } else if (pt.length == 3) {
                    clip = m.invoke(clipboardMgr, "com.android.shell", null, 0);
                    break;
                } else if (pt.length == 2) {
                    clip = m.invoke(clipboardMgr, "com.android.shell", 0);
                    break;
                }
            }
            if (clip == null) return "";
            int cnt = ((Integer) clip.getClass().getMethod("getItemCount").invoke(clip)).intValue();
            if (cnt <= 0) return "";
            Object item = clip.getClass().getMethod("getItemAt", int.class).invoke(clip, 0);
            if (item == null) return "";
            Object txt = item.getClass().getMethod("getText").invoke(item);
            return txt != null ? txt.toString() : "";
        } catch (Throwable ignored) {
            return null;
        }
    }

    private String cmdSetClipboard(String b64) {
        try {
            String text = new String(Base64.getDecoder().decode(b64), StandardCharsets.UTF_8);
            synchronized (clipLock) {
                lastClipText = text;
                boolean ok = setAndroidClipboardText(text);
                return "{\"ok\":" + (ok ? "true" : "false") + ",\"len\":" + text.length() + "}";
            }
        } catch (Throwable t) {
            return "{\"ok\":false,\"error\":" + jsonStr(String.valueOf(t)) + "}";
        }
    }

    private String cmdGetClipboard() {
        String text = getAndroidClipboardText();
        if (text == null) text = "";
        String b64 = Base64.getEncoder().encodeToString(text.getBytes(StandardCharsets.UTF_8));
        return "{\"ok\":true,\"b64\":" + jsonStr(b64) + ",\"len\":" + text.length() + "}";
    }

    private String cmdInputText(int slot, String b64) throws Exception {
        int displayId = resolveDisplayIdForSlot(slot);
        if (displayId < 0) return "{\"ok\":false,\"error\":\"slot not active\"}";
        String text = new String(Base64.getDecoder().decode(b64), StandardCharsets.UTF_8);
        if (text.isEmpty()) return "{\"ok\":true,\"len\":0}";

        if (sendToIme("COMMIT " + b64)) {
            return "{\"ok\":true,\"mode\":\"host_ime\",\"len\":" + text.length() + "}";
        }

        boolean pureAscii = text.length() <= 64;
        if (pureAscii) {
            for (int i = 0; i < text.length(); i++) {
                char c = text.charAt(i);
                if (c < 0x20 || c > 0x7E) {
                    pureAscii = false;
                    break;
                }
            }
        }
        if (pureAscii) {
            try {
                Class<?> kcmCls = Class.forName("android.view.KeyCharacterMap");
                Object kcm = kcmCls.getMethod("load", int.class).invoke(null, -1 /* VIRTUAL_KEYBOARD */);
                Object[] events = (Object[]) kcmCls.getMethod("getEvents", char[].class).invoke(kcm, (Object) text.toCharArray());
                if (events != null && events.length > 0 && inputMgr != null) {
                    Class<?> ieCls = Class.forName("android.view.InputEvent");
                    Method setDisp = ieCls.getMethod("setDisplayId", int.class);
                    Method inject = inputMgr.getClass().getMethod("injectInputEvent", ieCls, int.class);
                    for (Object ev : events) {
                        setDisp.invoke(ev, displayId);
                        inject.invoke(inputMgr, ev, 0 /* ASYNC */);
                    }
                    return "{\"ok\":true,\"mode\":\"kcm\",\"len\":" + text.length() + "}";
                }
            } catch (Throwable t) {
                log("KeyCharacterMap inject fallback to clipboard paste: " + t);
            }
        }

        // Unicode / Chinese / Emoji path: write clipboard and inject KEYCODE_PASTE (279)
        synchronized (clipLock) {
            lastClipText = text;
            setAndroidClipboardText(text);
        }
        try { Thread.sleep(20); } catch (InterruptedException ignored) {}
        injectSingleKey(displayId, 279 /* KEYCODE_PASTE */, 0);
        return "{\"ok\":true,\"mode\":\"paste\",\"len\":" + text.length() + "}";
    }

    private int mapAndroidDisplayToSlot(int androidDisplayId) {
        if (androidDisplayId <= 0) return 0;
        synchronized (slotLock) {
            DisplaySlot ds = slotsByAndroidId.get(androidDisplayId);
            if (ds != null) return ds.slot;
        }
        return 0;
    }

    private void serveBridgeLoop() {
        int listenFd = nativeListenUnix("@svbox_bridge");
        if (listenFd < 0) {
            log("Failed to listen on @svbox_bridge");
            return;
        }
        log("Listening on @svbox_bridge for Share/SAF bridge");
        while (true) {
            final int cfd = nativeAcceptUnix(listenFd);
            if (cfd < 0) continue;
            Thread t = new Thread(new Runnable() {
                @Override
                public void run() {
                    handleBridgeClient(cfd);
                }
            }, "svbox-bridge-cli");
            t.setDaemon(true);
            t.start();
        }
    }

    private void handleBridgeClient(int fd) {
        try {
            String line = nativeReadLine(fd);
            if (line == null) return;
            line = line.trim();
            if (line.isEmpty()) return;
            int sp = line.indexOf(' ');
            if (sp <= 0 || sp + 1 >= line.length()) return;
            String cmd = line.substring(0, sp).trim();
            String b64 = line.substring(sp + 1).trim();
            String evName = null;
            if ("BRIDGE_SHARE".equals(cmd)) {
                evName = "HOST_SHARE";
            } else if ("BRIDGE_PICK".equals(cmd)) {
                evName = "HOST_PICK_FILE";
            } else if ("BRIDGE_SAVE_DONE".equals(cmd)) {
                evName = "HOST_SAVE_FILE";
            }
            if (evName != null) {
                broadcastEvent("{\"event\":" + jsonStr(evName) + ",\"b64\":" + jsonStr(b64) + "}");
            }
        } catch (Throwable t) {
            log("handleBridgeClient error: " + t);
        } finally {
            nativeCloseFd(fd);
        }
    }

    private String cmdSetSafBridge(boolean enabled) {
        final String script = enabled
                ? "pm enable --user 0 org.svbox.ime/.SafBridgeActivity >/dev/null 2>&1 || true; "
                  + "pm disable --user 0 com.android.documentsui/.picker.PickActivity >/dev/null 2>&1 || true; "
                  + "pm disable --user 0 com.android.providers.media.module/com.android.providers.media.photopicker.PhotoPickerActivity >/dev/null 2>&1 || true; "
                  + "pm disable --user 0 com.android.providers.media.module/com.android.providers.media.photopicker.PhotoPickerGetContentActivity >/dev/null 2>&1 || true"
                : "pm disable --user 0 org.svbox.ime/.SafBridgeActivity >/dev/null 2>&1 || true; "
                  + "pm enable --user 0 com.android.documentsui/.picker.PickActivity >/dev/null 2>&1 || true; "
                  + "pm enable --user 0 com.android.providers.media.module/com.android.providers.media.photopicker.PhotoPickerActivity >/dev/null 2>&1 || true; "
                  + "pm enable --user 0 com.android.providers.media.module/com.android.providers.media.photopicker.PhotoPickerGetContentActivity >/dev/null 2>&1 || true";
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                Process p = null;
                try {
                    p = new ProcessBuilder("/system/bin/sh", "-c", script)
                            .redirectErrorStream(true).start();
                    p.waitFor(8000, java.util.concurrent.TimeUnit.MILLISECONDS);
                    log("SET_SAF_BRIDGE=" + enabled + " applied");
                } catch (Throwable err) {
                    log("SET_SAF_BRIDGE warn: " + err);
                } finally {
                    if (p != null) {
                        try { p.getInputStream().close(); } catch (Throwable ignored) {}
                        try { p.getErrorStream().close(); } catch (Throwable ignored) {}
                        try { p.getOutputStream().close(); } catch (Throwable ignored) {}
                        try { p.destroyForcibly(); } catch (Throwable ignored) {}
                    }
                }
            }
        }, "svbox-saf-toggle");
        t.setDaemon(true);
        t.start();
        return "{\"ok\":true,\"enabled\":" + (enabled ? "true" : "false") + "}";
    }

    private void serveImeLoop() {
        int listenFd = nativeListenUnix("@svbox_ime");
        if (listenFd < 0) {
            log("Failed to listen on @svbox_ime");
            return;
        }
        log("Listening on @svbox_ime for SvboxHostImeService");
        while (true) {
            final int cfd = nativeAcceptUnix(listenFd);
            if (cfd < 0) continue;
            Thread t = new Thread(new Runnable() {
                @Override
                public void run() {
                    handleImeClient(cfd);
                }
            }, "svbox-ime-cli");
            t.setDaemon(true);
            t.start();
        }
    }

    private void ensureHostImeActiveLoop() {
        // Android 14 InputMethodManagerService.onUnlockUser(0) reloads persisted settings_secure.xml
        // right after user unlock, which can temporarily revert default_input_method back to LatinIME.
        // Re-assert org.svbox.ime/.SvboxHostImeService once user 0 is unlocked so it stays connected.
        int[] delaysMs = new int[] { 2000, 3000, 5000, 8000 };
        for (int delay : delaysMs) {
            try { Thread.sleep(delay); } catch (InterruptedException ignored) { return; }
            boolean booted = false;
            try {
                Class<?> spCls = Class.forName("android.os.SystemProperties");
                String v = (String) spCls.getMethod("get", String.class, String.class)
                        .invoke(null, "sys.boot_completed", "0");
                booted = "1".equals(v);
            } catch (Throwable ignored) {}
            if (imeFd >= 0 && booted) {
                return;
            }
            Process p = null;
            try {
                p = new ProcessBuilder("/system/bin/sh", "-c",
                        "ime enable org.svbox.ime/.SvboxHostImeService >/dev/null 2>&1; "
                                + "ime set org.svbox.ime/.SvboxHostImeService >/dev/null 2>&1")
                        .redirectErrorStream(true).start();
                p.waitFor(5000, java.util.concurrent.TimeUnit.MILLISECONDS);
            } catch (Throwable t) {
                log("ensureHostImeActiveLoop warn: " + t);
            } finally {
                if (p != null) {
                    try { p.getInputStream().close(); } catch (Throwable ignored) {}
                    try { p.getErrorStream().close(); } catch (Throwable ignored) {}
                    try { p.getOutputStream().close(); } catch (Throwable ignored) {}
                    try { p.destroyForcibly(); } catch (Throwable ignored) {}
                }
            }
        }
    }

    private void handleImeClient(int fd) {
        synchronized (imeLock) {
            if (imeFd >= 0 && imeFd != fd) {
                nativeCloseFd(imeFd);
            }
            imeFd = fd;
        }
        log("SvboxHostIme connected (fd=" + fd + ")");
        try {
            while (true) {
                String line = nativeReadLine(fd);
                if (line == null) break;
                line = line.trim();
                if (line.isEmpty() || "IME_REGISTER".equals(line)) continue;
                String[] p = line.split("\\s+");
                if ("IME_FOCUS".equals(p[0]) && p.length >= 6) {
                    boolean active = "1".equals(p[1]);
                    int did = parseIntSafe(p[2], 0);
                    int inputType = parseIntSafe(p[3], 0);
                    int imeOptions = parseIntSafe(p[4], 0);
                    int showView = parseIntSafe(p[5], 0);
                    String pkg = p.length >= 7 ? p[6] : "";
                    if ("-".equals(pkg)) pkg = "";
                    int slot = mapAndroidDisplayToSlot(did);
                    imeFocused = active;
                    imeFocusSlot = slot;
                    String ev = "{\"event\":\"IME_FOCUS\""
                            + ",\"active\":" + (active ? "true" : "false")
                            + ",\"slot\":" + slot
                            + ",\"displayId\":" + did
                            + ",\"inputType\":" + inputType
                            + ",\"imeOptions\":" + imeOptions
                            + ",\"showView\":" + showView
                            + ",\"packageName\":" + jsonStr(pkg)
                            + "}";
                    broadcastEvent(ev);
                } else if ("IME_CURSOR".equals(p[0]) && p.length >= 5) {
                    int did = parseIntSafe(p[1], 0);
                    int x = parseIntSafe(p[2], 0);
                    int y = parseIntSafe(p[3], 0);
                    int h = parseIntSafe(p[4], 24);
                    int slot = mapAndroidDisplayToSlot(did);
                    String ev = "{\"event\":\"IME_CURSOR\""
                            + ",\"slot\":" + slot
                            + ",\"x\":" + x
                            + ",\"y\":" + y
                            + ",\"h\":" + h
                            + "}";
                    broadcastEvent(ev);
                }
            }
        } catch (Throwable t) {
            log("handleImeClient error: " + t);
        } finally {
            boolean wasActive = false;
            int prevSlot = 0;
            synchronized (imeLock) {
                if (imeFd == fd) {
                    imeFd = -1;
                    wasActive = imeFocused;
                    prevSlot = imeFocusSlot;
                    imeFocused = false;
                }
            }
            nativeCloseFd(fd);
            log("SvboxHostIme disconnected (fd=" + fd + ")");
            if (wasActive) {
                broadcastEvent("{\"event\":\"IME_FOCUS\",\"active\":false,\"slot\":" + prevSlot
                        + ",\"displayId\":0,\"inputType\":0,\"imeOptions\":0,\"showView\":0,\"packageName\":\"\"}");
            }
        }
    }

    private boolean sendToIme(String line) {
        synchronized (imeLock) {
            if (imeFd < 0) return false;
            if (!nativeWriteLine(imeFd, line)) {
                nativeCloseFd(imeFd);
                imeFd = -1;
                imeFocused = false;
                return false;
            }
            return true;
        }
    }

    private String cmdImeSend(String msg) {
        if (sendToIme(msg)) {
            return "{\"ok\":true}";
        }
        return "{\"ok\":false,\"error\":\"ime not connected\"}";
    }

    private String cmdImeCommit(String b64, int fallbackSlot) throws Exception {
        if (imeFocused && sendToIme("COMMIT " + b64)) {
            return "{\"ok\":true,\"via\":\"ime\"}";
        }
        // Fallback to direct INPUT_TEXT if SvboxHostIme has no active InputConnection
        // (e.g. user manually attached host IME on a custom game canvas).
        return cmdInputText(fallbackSlot >= 0 ? fallbackSlot : imeFocusSlot, b64);
    }

    private String cmdImeDelete(int left, int right) throws Exception {
        if (sendToIme("DELETE " + left + " " + right)) {
            return "{\"ok\":true,\"via\":\"ime\"}";
        }
        int did = resolveDisplayIdForSlot(imeFocusSlot);
        if (did >= 0) {
            for (int i = 0; i < Math.min(left, 32); i++) injectSingleKey(did, 67 /* KEYCODE_DEL */, 0);
            for (int i = 0; i < Math.min(right, 32); i++) injectSingleKey(did, 112 /* KEYCODE_FORWARD_DEL */, 0);
            return "{\"ok\":true,\"via\":\"key\"}";
        }
        return "{\"ok\":false,\"error\":\"ime not connected\"}";
    }

    private String cmdImeAction(int enterType) throws Exception {
        if (sendToIme("ACTION " + enterType)) {
            return "{\"ok\":true,\"via\":\"ime\"}";
        }
        int did = resolveDisplayIdForSlot(imeFocusSlot);
        if (did >= 0) {
            injectSingleKey(did, 66 /* KEYCODE_ENTER */, 0);
            return "{\"ok\":true,\"via\":\"key\"}";
        }
        return "{\"ok\":false,\"error\":\"ime not connected\"}";
    }

    private int queryDisplay0Rotation() {
        try {
            if (windowMgr != null) {
                Object val = windowMgr.getClass().getMethod("getDefaultDisplayRotation").invoke(windowMgr);
                if (val instanceof Integer) return ((Integer) val).intValue() & 3;
            }
        } catch (Throwable ignored) {}
        return 0;
    }

    private void clearFixedToUserRotation() {
        try {
            if (windowMgr != null) {
                windowMgr.getClass().getMethod("setFixedToUserRotation", int.class, int.class)
                        .invoke(windowMgr, 0, 0 /* FIXED_TO_USER_ROTATION_DEFAULT */);
            }
        } catch (Throwable ignored) {}
    }

    private void rotationWatchLoop() {
        int lastRot = -1;
        while (true) {
            try {
                if (windowMgr != null) {
                    int rot = queryDisplay0Rotation();
                    if (rot != lastRot) {
                        lastRot = rot;
                        String ev = "{\"event\":\"DISPLAY_ROTATION_CHANGED\",\"slot\":0,\"rotation\":" + rot + "}";
                        log("Emit " + ev);
                        broadcastEvent(ev);
                    }
                }
                Thread.sleep(120);
            } catch (Throwable ignored) {
                try { Thread.sleep(300); } catch (InterruptedException ignored2) { return; }
            }
        }
    }

    private String cmdSetDisplayRotation(int rot) {
        try {
            if (windowMgr != null) {
                if (rot < 0) {
                    tempFixedRotationActive = false;
                    clearFixedToUserRotation();
                    try {
                        windowMgr.getClass().getMethod("thawDisplayRotation", int.class)
                                .invoke(windowMgr, 0);
                    } catch (Throwable ignored) {}
                    return "{\"ok\":true,\"rotation\":" + queryDisplay0Rotation() + ",\"locked\":false}";
                }
                int r = rot & 3;
                // First try standard user-rotation with fixedToUserRotation=DEFAULT (0) so
                // landscape games (Brown Dust II, Honor of Kings, etc.) still auto-rotate
                // naturally when launched from portrait mode instead of being squished!
                tempFixedRotationActive = false;
                clearFixedToUserRotation();
                boolean frozen = false;
                try {
                    windowMgr.getClass().getMethod("freezeDisplayRotation", int.class, int.class)
                            .invoke(windowMgr, 0, r);
                    frozen = true;
                } catch (Throwable ignored) {}
                if (!frozen) {
                    try {
                        windowMgr.getClass().getMethod("freezeRotation", int.class)
                                .invoke(windowMgr, r);
                        frozen = true;
                    } catch (Throwable ignored) {}
                }
                if (frozen) {
                    // Check if the foreground activity honored the requested orientation.
                    // If a portrait/landscape-locked app resisted manual rotation, apply a
                    // temporary fixed-to-user-rotation override (auto-cleared on app switch).
                    try { Thread.sleep(160); } catch (InterruptedException ignored) {}
                    int actual = queryDisplay0Rotation();
                    if (actual != r) {
                        try {
                            windowMgr.getClass().getMethod("setFixedToUserRotation", int.class, int.class)
                                    .invoke(windowMgr, 0, 2 /* FIXED_TO_USER_ROTATION_ENABLED */);
                            windowMgr.getClass().getMethod("freezeDisplayRotation", int.class, int.class)
                                    .invoke(windowMgr, 0, r);
                            tempFixedRotationActive = true;
                            try { Thread.sleep(100); } catch (InterruptedException ignored) {}
                            actual = queryDisplay0Rotation();
                        } catch (Throwable t) {
                            log("temporary fixedToUserRotation override warn: " + t);
                        }
                    }
                    return "{\"ok\":true,\"rotation\":" + actual + ",\"locked\":true}";
                }
            }
            // Fallback via wm shell command
            int r = rot < 0 ? 0 : (rot & 3);
            String cmd = rot < 0
                    ? "wm fixed-to-user-rotation default; wm user-rotation free"
                    : ("wm fixed-to-user-rotation default; wm user-rotation lock " + r);
            runShellQuick(cmd);
            return "{\"ok\":true,\"rotation\":" + queryDisplay0Rotation() + ",\"via\":\"shell\"}";
        } catch (Throwable t) {
            return "{\"ok\":false,\"error\":" + jsonStr(String.valueOf(t)) + "}";
        }
    }

    private String cmdGetDisplayRotation() {
        return "{\"ok\":true,\"rotation\":" + queryDisplay0Rotation() + "}";
    }

    private static int parseIntSafe(String s, int def) {
        try {
            return Integer.parseInt(s);
        } catch (Throwable ignored) {
            return def;
        }
    }

    private void clipboardWatchLoop() {
        int retryTick = 0;
        while (true) {
            try {
                Thread.sleep(450);
                if (clipboardMgr == null) {
                    if ((retryTick++ % 10) == 0) {
                        refreshServicesOnce();
                    }
                    continue;
                }
                if (eventFds.isEmpty()) continue;
                String cur = getAndroidClipboardText();
                if (cur == null || cur.isEmpty()) continue;
                boolean changed = false;
                synchronized (clipLock) {
                    if (!cur.equals(lastClipText)) {
                        lastClipText = cur;
                        changed = true;
                    }
                }
                if (changed && cur.length() <= 65536) {
                    String b64 = Base64.getEncoder().encodeToString(cur.getBytes(StandardCharsets.UTF_8));
                    String ev = "{\"event\":\"CLIPBOARD_CHANGED\",\"b64\":" + jsonStr(b64) + "}";
                    broadcastEvent(ev);
                }
            } catch (Throwable ignored) {
            }
        }
    }

    private String cmdCloseApp(int slot, String pkg) throws Exception {
        int displayId = 0;
        if (slot > 0) {
            synchronized (slotLock) {
                DisplaySlot ds = slotsByIdx.get(slot);
                if (ds != null) {
                    displayId = ds.androidDisplayId;
                    if (pkg.isEmpty() && ds.boundPkg != null) pkg = ds.boundPkg;
                }
            }
        }
        int removed = 0;
        if (displayId > 0 && atm != null) {
            @SuppressWarnings("unchecked")
            List<Object> tasks = (List<Object>) atm.getClass()
                    .getMethod("getAllRootTaskInfosOnDisplay", int.class).invoke(atm, displayId);
            if (tasks != null) {
                for (Object t : tasks) {
                    int tid = getIntField(t, "taskId", -1);
                    if (tid > 0) {
                        atm.getClass().getMethod("removeTask", int.class).invoke(atm, tid);
                        removed++;
                    }
                }
            }
        }
        return "{\"ok\":true,\"removed\":" + removed + ",\"packageName\":" + jsonStr(pkg) + "}";
    }

    private String cmdGetTasks(int slot) throws Exception {
        if (atm == null) {
            refreshServicesOnce();
            if (atm == null) return "{\"ok\":false,\"error\":\"ActivityTaskManager not ready\"}";
        }
        int displayId = -1;
        if (slot == 0) {
            displayId = 0;
        } else if (slot > 0) {
            synchronized (slotLock) {
                DisplaySlot ds = slotsByIdx.get(slot);
                if (ds == null) return "{\"ok\":false,\"error\":\"slot not active\"}";
                displayId = ds.androidDisplayId;
            }
        }
        @SuppressWarnings("unchecked")
        List<Object> tasks = (displayId >= 0)
                ? (List<Object>) atm.getClass().getMethod("getAllRootTaskInfosOnDisplay", int.class).invoke(atm, displayId)
                : (List<Object>) atm.getClass().getMethod("getAllRootTaskInfos").invoke(atm);

        StringBuilder sb = new StringBuilder();
        sb.append("{\"ok\":true,\"tasks\":[");
        boolean first = true;
        if (tasks != null) {
            for (Object t : tasks) {
                int tid = getIntField(t, "taskId", -1);
                int did = getIntField(t, "displayId", -1);
                Object top = getFieldObj(t, "topActivity");
                String pkg = "";
                String comp = "";
                if (top != null) {
                    pkg = (String) top.getClass().getMethod("getPackageName").invoke(top);
                    comp = (String) top.getClass().getMethod("flattenToShortString").invoke(top);
                }
                if (!first) sb.append(',');
                first = false;
                sb.append("{\"taskId\":").append(tid)
                        .append(",\"displayId\":").append(did)
                        .append(",\"packageName\":").append(jsonStr(pkg))
                        .append(",\"component\":").append(jsonStr(comp))
                        .append("}");
            }
        }
        sb.append("]}");
        return sb.toString();
    }

    private String cmdListApps(boolean forceIcons) throws Exception {
        if (systemContext == null) {
            return "{\"ok\":false,\"error\":\"systemContext unavailable\"}";
        }
        Object pm = systemContext.getClass().getMethod("getPackageManager").invoke(systemContext);
        Class<?> intentCls = Class.forName("android.content.Intent");
        Object queryIntent = intentCls.getConstructor(String.class).newInstance("android.intent.action.MAIN");
        intentCls.getMethod("addCategory", String.class).invoke(queryIntent, "android.intent.category.LAUNCHER");

        @SuppressWarnings("unchecked")
        List<Object> infos = (List<Object>) pm.getClass()
                .getMethod("queryIntentActivities", intentCls, int.class)
                .invoke(pm, queryIntent, 0);

        File iconDirFile = new File(iconsDir);
        if (!iconDirFile.exists()) iconDirFile.mkdirs();

        // Disk-backed pkg -> (lastUpdateTime, label) cache avoids opening APKs via
        // PackageManager.loadLabel/loadIcon (which permanently mmaps every APK in ResourcesManager).
        Map<String, String> labelCache = new HashMap<String, String>();
        Map<String, Long> mtimeCache = new HashMap<String, Long>();
        File labelCacheFile = new File(iconDirFile, "labels.tsv");
        if (labelCacheFile.exists()) {
            BufferedReader br = null;
            try {
                br = new BufferedReader(new InputStreamReader(new FileInputStream(labelCacheFile), StandardCharsets.UTF_8));
                String ln;
                while ((ln = br.readLine()) != null) {
                    int t1 = ln.indexOf('\t');
                    int t2 = t1 > 0 ? ln.indexOf('\t', t1 + 1) : -1;
                    if (t1 > 0 && t2 > t1) {
                        String p = ln.substring(0, t1);
                        try {
                            long mt = Long.parseLong(ln.substring(t1 + 1, t2));
                            String lb = ln.substring(t2 + 1);
                            mtimeCache.put(p, Long.valueOf(mt));
                            labelCache.put(p, lb);
                        } catch (NumberFormatException ignored) {}
                    }
                }
            } catch (Throwable ignored) {
            } finally {
                if (br != null) {
                    try { br.close(); } catch (Throwable ignored) {}
                }
            }
        }
        boolean cacheDirty = false;
        boolean touchedApk = false;
        Method getPkgInfo = null;
        try {
            getPkgInfo = pm.getClass().getMethod("getPackageInfo", String.class, int.class);
        } catch (Throwable ignored) {}

        Set<String> seenPkgs = new HashSet<String>();
        StringBuilder sb = new StringBuilder();
        sb.append("{\"ok\":true,\"apps\":[");
        boolean first = true;

        if (infos != null) {
            for (Object ri : infos) {
                Object ai = getFieldObj(ri, "activityInfo");
                if (ai == null) continue;
                String pkg = (String) getFieldObj(ai, "packageName");
                String clsName = (String) getFieldObj(ai, "name");
                if (pkg == null || pkg.isEmpty() || !seenPkgs.add(pkg)) continue;
                if ("com.android.launcher3".equals(pkg) || "com.android.quickstep".equals(pkg)) continue;

                long lastUpdate = 0L;
                if (getPkgInfo != null) {
                    try {
                        Object pi = getPkgInfo.invoke(pm, pkg, 0);
                        if (pi != null) {
                            Field f = findField(pi.getClass(), "lastUpdateTime");
                            if (f != null) lastUpdate = f.getLong(pi);
                        }
                    } catch (Throwable ignored) {}
                }

                Long cachedMt = mtimeCache.get(pkg);
                String cachedLb = labelCache.get(pkg);
                boolean metaFresh = !forceIcons && cachedMt != null && cachedMt.longValue() == lastUpdate
                        && cachedLb != null && cachedLb.length() > 0;

                String label = metaFresh ? cachedLb : pkg;
                if (!metaFresh) {
                    try {
                        Object cs = ri.getClass().getMethod("loadLabel",
                                Class.forName("android.content.pm.PackageManager")).invoke(ri, pm);
                        if (cs != null && cs.toString().length() > 0) label = cs.toString();
                        touchedApk = true;
                    } catch (Throwable ignored) {}
                    String cleanLabel = label.replace('\t', ' ').replace('\n', ' ').replace('\r', ' ');
                    labelCache.put(pkg, cleanLabel);
                    mtimeCache.put(pkg, Long.valueOf(lastUpdate));
                    cacheDirty = true;
                }

                Object appInfo = getFieldObj(ai, "applicationInfo");
                int appFlags = appInfo != null ? getIntField(appInfo, "flags", 0) : 0;
                int category = appInfo != null ? getIntField(appInfo, "category", -1) : -1;
                boolean isSystem = (appFlags & 1 /* FLAG_SYSTEM */) != 0;
                boolean isGame = (category == 0 /* CATEGORY_GAME */) || ((appFlags & 0x02000000 /* FLAG_IS_GAME */) != 0);
                int resizeMode = getIntField(ai, "resizeMode", 2);
                int screenOri = getIntField(ai, "screenOrientation", -1);

                // Determine default window policy:
                // "adaptive" | "fixed_landscape" | "fixed_portrait"
                boolean isLandscapeLocked = (screenOri == 0 || screenOri == 6 || screenOri == 8 || screenOri == 11);
                boolean isPortraitLocked = (screenOri == 1 || screenOri == 7 || screenOri == 9 || screenOri == 12);
                boolean resizeable = (resizeMode != 0) && !isGame && !isLandscapeLocked && !isPortraitLocked;
                String defaultMode = resizeable ? "adaptive"
                        : (isLandscapeLocked || isGame ? "fixed_landscape" : "fixed_portrait");

                String iconFileName = pkg + ".png";
                File iconOut = new File(iconDirFile, iconFileName);
                boolean hasIcon = iconOut.exists() && iconOut.length() > 0 && iconOut.length() <= 100 * 1024;
                if (!hasIcon || forceIcons || !metaFresh) {
                    hasIcon = exportAppIconPng(ri, pm, iconOut);
                    touchedApk = true;
                }

                if (!first) sb.append(',');
                first = false;
                sb.append("{")
                        .append("\"packageName\":").append(jsonStr(pkg))
                        .append(",\"component\":").append(jsonStr(pkg + "/" + clsName))
                        .append(",\"label\":").append(jsonStr(label))
                        .append(",\"iconFile\":").append(jsonStr(hasIcon ? iconFileName : ""))
                        .append(",\"resizeable\":").append(resizeable ? "true" : "false")
                        .append(",\"isGame\":").append(isGame ? "true" : "false")
                        .append(",\"isSystem\":").append(isSystem ? "true" : "false")
                        .append(",\"orientation\":").append(screenOri)
                        .append(",\"defaultMode\":").append(jsonStr(defaultMode))
                        .append("}");
            }
        }
        if (cacheDirty) {
            File tmp = new File(iconDirFile, "labels.tsv.tmp");
            FileOutputStream fos = null;
            try {
                fos = new FileOutputStream(tmp);
                StringBuilder cb = new StringBuilder();
                for (Map.Entry<String, String> e : labelCache.entrySet()) {
                    Long mt = mtimeCache.get(e.getKey());
                    cb.append(e.getKey()).append('\t')
                            .append(mt != null ? mt.longValue() : 0L).append('\t')
                            .append(e.getValue()).append('\n');
                }
                fos.write(cb.toString().getBytes(StandardCharsets.UTF_8));
                fos.close();
                fos = null;
                tmp.renameTo(labelCacheFile);
            } catch (Throwable ignored) {
                tmp.delete();
            } finally {
                if (fos != null) {
                    try { fos.close(); } catch (Throwable ignored) {}
                }
            }
        }
        if (touchedApk) {
            System.gc();
        }
        sb.append("],\"bootCompleted\":").append(isSystemFullyBooted() ? "true" : "false").append("}");
        return sb.toString();
    }

    private void packageWatchLoop() {
        String lastSig = null;
        while (true) {
            try {
                Thread.sleep(1500);
                if (systemContext == null) continue;
                Object pm = systemContext.getClass().getMethod("getPackageManager").invoke(systemContext);
                if (pm == null) continue;
                Class<?> intentCls = Class.forName("android.content.Intent");
                Object qi = intentCls.getConstructor(String.class).newInstance("android.intent.action.MAIN");
                intentCls.getMethod("addCategory", String.class).invoke(qi, "android.intent.category.LAUNCHER");
                @SuppressWarnings("unchecked")
                List<Object> infos = (List<Object>) pm.getClass()
                        .getMethod("queryIntentActivities", intentCls, int.class)
                        .invoke(pm, qi, 0);
                if (infos == null) continue;
                List<String> keys = new ArrayList<String>(infos.size());
                for (Object ri : infos) {
                    Object ai = getFieldObj(ri, "activityInfo");
                    if (ai == null) continue;
                    Object pkgObj = getFieldObj(ai, "packageName");
                    Object nameObj = getFieldObj(ai, "name");
                    String pkg = pkgObj instanceof String ? (String) pkgObj : null;
                    String name = nameObj instanceof String ? (String) nameObj : null;
                    if (pkg == null || pkg.isEmpty()) continue;
                    long mtime = 0L;
                    try {
                        Object pInfo = pm.getClass().getMethod("getPackageInfo", String.class, int.class)
                                .invoke(pm, pkg, 0);
                        if (pInfo != null) {
                            Object mtObj = getFieldObj(pInfo, "lastUpdateTime");
                            if (mtObj instanceof Long) {
                                mtime = ((Long) mtObj).longValue();
                            }
                        }
                    } catch (Throwable ignored) {}
                    keys.add(pkg + "/" + (name != null ? name : "") + "@" + mtime);
                }
                Collections.sort(keys);
                StringBuilder sigSb = new StringBuilder(keys.size() * 40);
                for (String k : keys) {
                    sigSb.append(k).append('\n');
                }
                String sig = sigSb.toString();
                if (lastSig == null) {
                    lastSig = sig;
                } else if (!sig.equals(lastSig)) {
                    lastSig = sig;
                    log("Launcher package list changed (count=" + keys.size() + "), broadcasting APPS_CHANGED");
                    broadcastEvent("{\"event\":\"APPS_CHANGED\",\"count\":" + keys.size() + "}");
                    triggerDexoptPassAsync(2500);
                }
            } catch (Throwable ignored) {
            }
        }
    }

    private String cmdTrimMemory() {
        Runtime rt = Runtime.getRuntime();
        long beforeKb = (rt.totalMemory() - rt.freeMemory()) / 1024L;
        System.gc();
        System.runFinalization();
        long afterKb = (rt.totalMemory() - rt.freeMemory()) / 1024L;
        return "{\"ok\":true,\"beforeKb\":" + beforeKb + ",\"afterKb\":" + afterKb + "}";
    }

    private boolean exportAppIconPng(Object resolveInfo, Object pm, File outFile) {
        try {
            Class<?> pmCls = Class.forName("android.content.pm.PackageManager");
            Object drawable = resolveInfo.getClass().getMethod("loadIcon", pmCls).invoke(resolveInfo, pm);
            if (drawable == null) return false;

            Class<?> bmpCls = Class.forName("android.graphics.Bitmap");
            Class<?> cfgCls = Class.forName("android.graphics.Bitmap$Config");
            Object argb8888 = cfgCls.getField("ARGB_8888").get(null);
            Class<?> fmtCls = Class.forName("android.graphics.Bitmap$CompressFormat");
            Object pngFmt = fmtCls.getField("PNG").get(null);
            Class<?> canvasCls = Class.forName("android.graphics.Canvas");
            Method createBmp = bmpCls.getMethod("createBitmap", int.class, int.class, cfgCls);
            Method setBounds = drawable.getClass().getMethod("setBounds", int.class, int.class, int.class, int.class);
            Method draw = drawable.getClass().getMethod("draw", canvasCls);
            Method compress = bmpCls.getMethod("compress", fmtCls, int.class, java.io.OutputStream.class);
            Method recycle = bmpCls.getMethod("recycle");

            int[] sizes = new int[] { 192, 128, 96 };
            for (int sz : sizes) {
                Object bmp = createBmp.invoke(null, sz, sz, argb8888);
                Object canvas = canvasCls.getConstructor(bmpCls).newInstance(bmp);
                setBounds.invoke(drawable, 0, 0, sz, sz);
                draw.invoke(drawable, canvas);
                File tmp = new File(outFile.getAbsolutePath() + ".tmp");
                FileOutputStream fos = new FileOutputStream(tmp);
                try {
                    compress.invoke(bmp, pngFmt, 100, fos);
                } finally {
                    fos.close();
                    recycle.invoke(bmp);
                }
                if (tmp.length() > 0 && tmp.length() <= 96 * 1024) {
                    tmp.renameTo(outFile);
                    return true;
                }
                if (sz == sizes[sizes.length - 1] && tmp.length() > 0) {
                    tmp.renameTo(outFile);
                    return true;
                }
                tmp.delete();
            }
        } catch (Throwable t) {
            log("exportAppIconPng failed for " + outFile.getName() + ": " + t);
        }
        return false;
    }

    private String resolveLauncherComponent(String pkg) {
        if (systemContext == null) return "";
        try {
            Object pm = systemContext.getClass().getMethod("getPackageManager").invoke(systemContext);
            Object launchIntent = pm.getClass().getMethod("getLaunchIntentForPackage", String.class)
                    .invoke(pm, pkg);
            if (launchIntent != null) {
                Object cn = launchIntent.getClass().getMethod("getComponent").invoke(launchIntent);
                if (cn != null) {
                    return (String) cn.getClass().getMethod("flattenToShortString").invoke(cn);
                }
            }
        } catch (Throwable ignored) {}
        return "";
    }

    private void notificationWatchLoop() {
        Map<String, Long> seen = new HashMap<String, Long>();
        Object notifMgr = null;
        Method getActiveAttr = null;
        Method getActivePlain = null;
        for (int initTry = 0; initTry < 30; initTry++) {
            try {
                Class<?> smCls = Class.forName("android.os.ServiceManager");
                Object binder = smCls.getMethod("getService", String.class).invoke(null, "notification");
                if (binder != null) {
                    Class<?> stubCls = Class.forName("android.app.INotificationManager$Stub");
                    notifMgr = stubCls.getMethod("asInterface", Class.forName("android.os.IBinder"))
                            .invoke(null, binder);
                    if (notifMgr != null) {
                        for (Method m : notifMgr.getClass().getMethods()) {
                            if ("getActiveNotificationsWithAttribution".equals(m.getName()) &&
                                    m.getParameterTypes().length == 2) {
                                getActiveAttr = m;
                            } else if ("getActiveNotifications".equals(m.getName()) &&
                                    m.getParameterTypes().length == 1) {
                                getActivePlain = m;
                            }
                        }
                        break;
                    }
                }
            } catch (Throwable ignored) {}
            try { Thread.sleep(1000); } catch (InterruptedException e) { return; }
        }
        if (notifMgr == null || (getActiveAttr == null && getActivePlain == null)) {
            log("notificationWatchLoop: INotificationManager unavailable");
            return;
        }
        log("notificationWatchLoop started");
        while (true) {
            try {
                Object[] active = null;
                try {
                    if (getActiveAttr != null) {
                        active = (Object[]) getActiveAttr.invoke(notifMgr, "android", null);
                    }
                } catch (Throwable ignored) {}
                if (active == null && getActivePlain != null) {
                    try {
                        active = (Object[]) getActivePlain.invoke(notifMgr, "android");
                    } catch (Throwable ignored) {}
                }
                Set<String> curKeys = new HashSet<String>();
                if (active != null) {
                    for (Object sbn : active) {
                        if (sbn == null) continue;
                        try {
                            String pkg = String.valueOf(sbn.getClass().getMethod("getPackageName").invoke(sbn));
                            if (pkg == null || pkg.isEmpty() || EXEMPT_CROSS_APP_PKGS.contains(pkg)) continue;
                            boolean ongoing = false;
                            try {
                                ongoing = Boolean.TRUE.equals(sbn.getClass().getMethod("isOngoing").invoke(sbn));
                            } catch (Throwable ignored) {}
                            if (ongoing) continue;

                            String key = "";
                            try {
                                Object kObj = sbn.getClass().getMethod("getKey").invoke(sbn);
                                if (kObj != null) key = kObj.toString();
                            } catch (Throwable ignored) {}
                            int nid = 0;
                            try {
                                nid = ((Integer) sbn.getClass().getMethod("getId").invoke(sbn)).intValue();
                            } catch (Throwable ignored) {}
                            if (key.isEmpty()) key = pkg + ":" + nid;

                            long postTime = 0L;
                            try {
                                postTime = ((Long) sbn.getClass().getMethod("getPostTime").invoke(sbn)).longValue();
                            } catch (Throwable ignored) {}

                            curKeys.add(key);
                            Long prevTime = seen.get(key);
                            if (prevTime != null && prevTime.longValue() == postTime) {
                                continue;
                            }

                            String title = "";
                            String text = "";
                            Object notif = sbn.getClass().getMethod("getNotification").invoke(sbn);
                            if (notif != null) {
                                Object extras = getFieldObj(notif, "extras");
                                if (extras != null) {
                                    Method getCs = extras.getClass().getMethod("getCharSequence", String.class);
                                    Object tObj = getCs.invoke(extras, "android.title");
                                    Object bObj = getCs.invoke(extras, "android.text");
                                    if (bObj == null) bObj = getCs.invoke(extras, "android.bigText");
                                    if (tObj != null) title = tObj.toString();
                                    if (bObj != null) text = bObj.toString();
                                }
                                if (text.isEmpty()) {
                                    Object ticker = getFieldObj(notif, "tickerText");
                                    if (ticker != null) text = ticker.toString();
                                }
                            }
                            if (title.isEmpty() && text.isEmpty()) continue;

                            seen.put(key, Long.valueOf(postTime));
                            String appName = resolveAppLabel(pkg);
                            String ev = "{\"event\":\"NOTIFICATION_POSTED\""
                                    + ",\"key\":" + jsonStr(key)
                                    + ",\"pkg\":" + jsonStr(pkg)
                                    + ",\"appName\":" + jsonStr(appName)
                                    + ",\"title\":" + jsonStr(title)
                                    + ",\"text\":" + jsonStr(text)
                                    + ",\"nid\":" + nid
                                    + ",\"postTime\":" + postTime
                                    + "}";
                            broadcastEvent(ev);
                        } catch (Throwable ignored) {}
                    }
                }
                List<String> removed = new ArrayList<String>();
                for (String oldKey : seen.keySet()) {
                    if (!curKeys.contains(oldKey)) {
                        removed.add(oldKey);
                    }
                }
                for (String rk : removed) {
                    seen.remove(rk);
                    broadcastEvent("{\"event\":\"NOTIFICATION_REMOVED\",\"key\":" + jsonStr(rk) + "}");
                }
            } catch (Throwable ignored) {}
            try { Thread.sleep(2000); } catch (InterruptedException e) { return; }
        }
    }

    private String resolveAppLabel(String pkg) {
        if (systemContext == null) return pkg;
        try {
            Object pm = systemContext.getClass().getMethod("getPackageManager").invoke(systemContext);
            Object appInfo = pm.getClass().getMethod("getApplicationInfo", String.class, int.class)
                    .invoke(pm, pkg, 0);
            if (appInfo != null) {
                Object cs = pm.getClass().getMethod("getApplicationLabel",
                        Class.forName("android.content.pm.ApplicationInfo")).invoke(pm, appInfo);
                if (cs != null && cs.toString().length() > 0) return cs.toString();
            }
        } catch (Throwable ignored) {}
        return pkg;
    }

    private static int getStaticInt(String className, String fieldName, int fallback) {
        try {
            return Class.forName(className).getField(fieldName).getInt(null);
        } catch (Throwable ignored) {
            return fallback;
        }
    }

    private static int getIntField(Object obj, String name, int fallback) {
        try {
            Field f = findField(obj.getClass(), name);
            if (f != null) return f.getInt(obj);
        } catch (Throwable ignored) {}
        return fallback;
    }

    private static Object getFieldObj(Object obj, String name) {
        try {
            Field f = findField(obj.getClass(), name);
            if (f != null) return f.get(obj);
        } catch (Throwable ignored) {}
        return null;
    }

    private static Field findField(Class<?> cls, String name) {
        Class<?> c = cls;
        while (c != null) {
            try {
                Field f = c.getDeclaredField(name);
                f.setAccessible(true);
                return f;
            } catch (NoSuchFieldException e) {
                c = c.getSuperclass();
            }
        }
        return null;
    }

    private static String jsonStr(String s) {
        if (s == null) return "\"\"";
        StringBuilder sb = new StringBuilder(s.length() + 2);
        sb.append('"');
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '"': sb.append("\\\""); break;
                case '\\': sb.append("\\\\"); break;
                case '\n': sb.append("\\n"); break;
                case '\r': sb.append("\\r"); break;
                case '\t': sb.append("\\t"); break;
                default:
                    if (c < 0x20) {
                        sb.append(String.format("\\u%04x", (int) c));
                    } else {
                        sb.append(c);
                    }
            }
        }
        sb.append('"');
        return sb.toString();
    }

    private static void log(String msg) {
        System.err.println("[SvboxWmAgent] " + msg);
        System.err.flush();
    }
}
