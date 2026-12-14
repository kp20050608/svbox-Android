import { common } from '@kit.AbilityKit';
import { fileIo as fs } from '@kit.CoreFileKit';
import { LengthUnit } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';
import native from 'libentry.so';
import {
  AndroidAppItem,
  getCachedIconsDir,
  loadCachedAppList,
  saveCachedAppList
} from '../common/AppWindowPrefs';
import { daemonClient, DaemonRuntimeStatus } from '../common/DaemonClient';
import {
  ControlSize,
  FontSize,
  IconSize,
  Radius,
  Spacing
} from '../common/DesignTokens';
import { getAppLang, tr } from '../common/I18n';
import { DeviceInstance } from '../model/InstanceModel';

const TAG: string = 'SvboxAotUi';

interface AotStatusPayload {
  fortAvailable?: boolean;
  active?: boolean;
  progressPct?: number;
  overallPct?: number;
  queuePending?: number;
  batchTotal?: number;
  batchDone?: number;
  chunkDone?: number;
  chunkTotal?: number;
  currentTask?: string;
  mountedLibs?: number;
  compiledLibs?: number;
  compiledChunks?: number;
  compiledFuncs?: number;
  aotCalls?: number;
  aotCacheHits?: number;
  snapshotsSaved?: number;
  diskAotMetas?: number;
  diskAotChunks?: number;
  diskCacheBytes?: number;
}

interface PkgLibStat {
  totalLibs: number;
  cachedLibs: number;
  totalBytes: number;
}

interface AotPkgStatsPayload {
  ok?: boolean;
  pkgs?: Record<string, PkgLibStat>;
}

interface ListAppsReply {
  ok?: boolean;
  bootCompleted?: boolean;
  apps?: AndroidAppItem[];
}

function readTextFileSmall(path: string, maxBytes: number = 262144): string {
  try {
    if (!fs.accessSync(path)) return '';
    const st: fs.Stat = fs.statSync(path);
    const sz: number = Math.min(st.size, maxBytes);
    if (sz <= 0) return '';
    const f: fs.File = fs.openSync(path, fs.OpenMode.READ_ONLY);
    try {
      const buf: ArrayBuffer = new ArrayBuffer(sz);
      const n: number = fs.readSync(f.fd, buf);
      if (n <= 0) return '';
      const bytes: Uint8Array = new Uint8Array(buf, 0, n);
      let s: string = '';
      for (let i: number = 0; i < bytes.length; i++) {
        s += String.fromCharCode(bytes[i]);
      }
      return s;
    } finally {
      fs.closeSync(f);
    }
  } catch (_e) {
    return '';
  }
}

function writeTextFileAtomic(path: string, content: string): boolean {
  try {
    const f: fs.File = fs.openSync(path, fs.OpenMode.CREATE | fs.OpenMode.TRUNC | fs.OpenMode.WRITE_ONLY);
    try {
      fs.writeSync(f.fd, content);
    } finally {
      fs.closeSync(f);
    }
    return true;
  } catch (e) {
    hilog.warn(0x0000, TAG, 'writeTextFileAtomic err: %{public}s', String(e));
    return false;
  }
}

@Component
export struct AotPrecompileSheet {
  @Prop instance: DeviceInstance | undefined = undefined;
  @Prop apps: AndroidAppItem[] = [];
  @Prop iconsDir: string = '';
  @Prop filesDir: string = '';
  @Prop compactLayout: boolean = false;
  @Prop autoCompilePkg: string = '';
  @Prop autoCompileLabel: string = '';
  onClose: () => void = (): void => {};
  onToast: (msg: string) => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();

  @State private running: boolean = false;
  @State private fortAvailable: boolean = false;
  @State private aotActive: boolean = false;
  @State private progressPct: number = 0;
  @State private overallPct: number = 0;
  @State private queuePending: number = 0;
  @State private batchTotal: number = 0;
  @State private batchDone: number = 0;
  @State private chunkDone: number = 0;
  @State private chunkTotal: number = 0;
  @State private currentTask: string = '';
  @State private diskMetas: number = 0;
  @State private diskChunks: number = 0;
  @State private diskCacheMb: string = '0.0';
  @State private mountedLibs: number = 0;
  @State private snapshotsSaved: number = 0;
  @State private compiledFuncs: number = 0;

  @State private localApps: AndroidAppItem[] = [];
  @State private localIconsDir: string = '';
  @State private loadingApps: boolean = false;
  @State private pkgStatsEpoch: number = 0;

  @State private busyAction: boolean = false;
  @State private busyPkg: string = '';
  @State private busyPhase: number = 0; // 0=idle, 1=dex2oat, 2=wasm-aot
  @State private artDoneCount: number = 0;
  @State private artTotalCount: number = 0;
  @State private stepHint: string = '';
  @State private doneNotice: string = '';
  @State private searchQuery: string = '';
  @State private statusFilter: string = 'all'; // all | pending | ready
  @State private includeSystem: boolean = false;
  @State private donePkgs: string[] = [];

  private pkgStatsMap: Map<string, PkgLibStat> = new Map<string, PkgLibStat>();
  private cancelRequested: boolean = false;
  private autoCompileTriggered: boolean = false;
  private pollTimer: number = -1;
  private pollTicks: number = 0;

  aboutToAppear(): void {
    this.localIconsDir = this.iconsDir;
    this.localApps = this.apps ? this.apps.slice() : [];
    this.pollStatusOnce();
    this.loadPkgStatsFromDisk();
    this.syncAppsForInstance();
    if (this.running && this.fortAvailable) {
      this.sendAotTrigger('scan-apps');
    }
    this.pollTimer = setInterval(() => {
      this.pollTicks += 1;
      this.pollStatusOnce();
      if (this.pollTicks % 3 === 0) {
        this.loadPkgStatsFromDisk();
      }
      if (!this.autoCompileTriggered && this.autoCompilePkg.length > 0 && this.running && this.fortAvailable && !this.busyAction) {
        this.autoCompileTriggered = true;
        this.precompileSingleApp(this.autoCompilePkg, this.autoCompileLabel || this.autoCompilePkg);
      }
    }, 350);
  }

  aboutToDisappear(): void {
    if (this.pollTimer !== -1) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
  }

  private resolveTargetId(): string {
    return this.instance ? this.instance.id : 'inst_0';
  }

  private getTempDir(): string {
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      if (ctx && ctx.tempDir && ctx.tempDir.length > 0) return ctx.tempDir;
    } catch (_e) {
    }
    return '/data/storage/el2/base/haps/entry/temp';
  }

  private getFilesDir(): string {
    if (this.filesDir.length > 0) return this.filesDir;
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      if (ctx && ctx.filesDir && ctx.filesDir.length > 0) return ctx.filesDir;
    } catch (_e) {
    }
    return '';
  }

  private getIpcDir(): string {
    return `${this.getTempDir()}/svbox-inst-${this.resolveTargetId()}/ipc`;
  }

  private sleepMs(ms: number): Promise<void> {
    return new Promise<void>((resolve) => {
      setTimeout(() => resolve(), ms);
    });
  }

  private async syncAppsForInstance(): Promise<void> {
    const id: string = this.resolveTargetId();
    const fdir: string = this.getFilesDir();
    const subdir: string = this.instance ? this.instance.dataSubdir : 'userdata14';

    if (fdir.length > 0) {
      const cachedIcons: string = getCachedIconsDir(fdir, subdir);
      if (cachedIcons.length > 0) {
        this.localIconsDir = cachedIcons;
      }
      const cached: AndroidAppItem[] = loadCachedAppList(fdir, subdir);
      if (cached.length > 0) {
        this.localApps = cached;
      }
    }

    const st: DaemonRuntimeStatus = daemonClient.getStatus(id, false);
    if (!st.running || !st.wmAgentReady) return;

    this.loadingApps = true;
    try {
      const runtimeIcons: string = native.daemonGetIconsDir(id);
      if (runtimeIcons && runtimeIcons.length > 0) {
        this.localIconsDir = runtimeIcons;
      }
      const raw: string = await native.daemonWmRpcAsync(id, 'LIST_APPS 0');
      if (raw && raw.trim().startsWith('{')) {
        const rep: ListAppsReply = JSON.parse(raw) as ListAppsReply;
        if (rep.ok && rep.apps && rep.apps.length > 0) {
          this.localApps = rep.apps;
          if (fdir.length > 0) {
            saveCachedAppList(fdir, subdir, rep.apps);
          }
        }
      }
    } catch (e) {
      hilog.warn(0x0000, TAG, 'syncAppsForInstance err: %{public}s', String(e));
    } finally {
      this.loadingApps = false;
    }
  }

  private loadPkgStatsFromDisk(): void {
    const raw: string = readTextFileSmall(`${this.getIpcDir()}/aot_pkg_stats.json`);
    if (raw.length === 0 || !raw.trim().startsWith('{')) return;
    try {
      const obj: AotPkgStatsPayload = JSON.parse(raw) as AotPkgStatsPayload;
      if (obj.pkgs) {
        const nextMap: Map<string, PkgLibStat> = new Map<string, PkgLibStat>();
        const keys: string[] = Object.keys(obj.pkgs);
        for (let i: number = 0; i < keys.length; i++) {
          const k: string = keys[i];
          const v: PkgLibStat = obj.pkgs[k];
          if (v && typeof v.totalLibs === 'number') {
            nextMap.set(k, v);
          }
        }
        this.pkgStatsMap = nextMap;
        this.pkgStatsEpoch += 1;
      }
    } catch (_e) {
    }
  }

  private pollStatusOnce(): void {
    const id: string = this.resolveTargetId();
    const st: DaemonRuntimeStatus = daemonClient.getStatus(id, false);
    this.running = st.running && st.wmAgentReady;

    const raw: string = readTextFileSmall(`${this.getIpcDir()}/aot_status.json`, 65536);
    if (raw.length > 0 && raw.trim().startsWith('{')) {
      try {
        const obj: AotStatusPayload = JSON.parse(raw) as AotStatusPayload;
        this.fortAvailable = obj.fortAvailable === true;
        this.aotActive = obj.active === true;
        this.progressPct = typeof obj.progressPct === 'number' ? obj.progressPct : 0;
        this.overallPct = typeof obj.overallPct === 'number' ? obj.overallPct : this.progressPct;
        this.queuePending = typeof obj.queuePending === 'number' ? obj.queuePending : 0;
        this.batchTotal = typeof obj.batchTotal === 'number' ? obj.batchTotal : 0;
        this.batchDone = typeof obj.batchDone === 'number' ? obj.batchDone : 0;
        this.chunkDone = typeof obj.chunkDone === 'number' ? obj.chunkDone : 0;
        this.chunkTotal = typeof obj.chunkTotal === 'number' ? obj.chunkTotal : 0;
        this.currentTask = typeof obj.currentTask === 'string' ? obj.currentTask : '';
        this.diskMetas = typeof obj.diskAotMetas === 'number' ? obj.diskAotMetas : 0;
        this.diskChunks = typeof obj.diskAotChunks === 'number' ? obj.diskAotChunks : 0;
        this.mountedLibs = typeof obj.mountedLibs === 'number' ? obj.mountedLibs : 0;
        this.snapshotsSaved = typeof obj.snapshotsSaved === 'number' ? obj.snapshotsSaved : 0;
        this.compiledFuncs = typeof obj.compiledFuncs === 'number' ? obj.compiledFuncs : 0;
        const bytes: number = typeof obj.diskCacheBytes === 'number' ? obj.diskCacheBytes : 0;
        this.diskCacheMb = (bytes / (1024.0 * 1024.0)).toFixed(1);
        return;
      } catch (_p) {
      }
    }
    this.fortAvailable = false;
    this.aotActive = false;
  }

  private computeDisplayProgressPct(): number {
    if (this.busyAction) {
      if (this.busyPhase === 1) {
        // Step 1/2: ART dex2oat occupies 0% -> 30%
        if (this.artTotalCount > 0) {
          const frac: number = Math.min(1, (this.artDoneCount + 0.35) / this.artTotalCount);
          return Math.max(4, Math.min(29, Math.round(frac * 30)));
        }
        return 12;
      }
      if (this.busyPhase === 2) {
        // Step 2/2: FORT Wasm AOT occupies 30% -> 100%
        const sub: number = this.aotActive ? this.overallPct : (this.batchTotal > 0 && this.batchDone >= this.batchTotal ? 100 : 2);
        return Math.max(30, Math.min(99, 30 + Math.round(sub * 0.7)));
      }
    }
    if (this.aotActive || this.queuePending > 0) {
      return Math.max(1, Math.min(99, this.overallPct));
    }
    return 0;
  }

  private formatCurrentTaskShort(): string {
    if (this.currentTask.length === 0) return '';
    const colon: number = this.currentTask.indexOf(':');
    if (colon >= 0 && colon + 1 < this.currentTask.length) {
      return this.currentTask.substring(colon + 1);
    }
    return this.currentTask;
  }

  private async runGuestShell(tag: string, shCmd: string, timeoutMs: number = 45000): Promise<string> {
    const id: string = this.resolveTargetId();
    const outPath: string = `${this.getTempDir()}/aot_${tag}_${Date.now()}.txt`;
    const eofMarker: string = '__SVBOX_AOT_EOF__';
    const wrapped: string = `${shCmd}; echo "${eofMarker}"`;
    try {
      try {
        if (fs.accessSync(outPath)) fs.unlinkSync(outPath);
      } catch (_pre) {
      }
      const ok: boolean = await native.daemonRunGuestCmdAsync(id, wrapped, outPath);
      if (!ok) return '';
      const deadline: number = Date.now() + timeoutMs;
      let txt: string = '';
      while (Date.now() < deadline) {
        if (this.cancelRequested) break;
        await this.sleepMs(180);
        txt = readTextFileSmall(outPath, 65536);
        if (txt.indexOf(eofMarker) >= 0) break;
      }
      try {
        if (fs.accessSync(outPath)) fs.unlinkSync(outPath);
      } catch (_u) {
      }
      return txt.replace(eofMarker, '').trim();
    } catch (e) {
      hilog.warn(0x0000, TAG, 'runGuestShell %{public}s err: %{public}s', tag, String(e));
      return '';
    }
  }

  private sendAotTrigger(cmdLine: string): boolean {
    const triggerPath: string = `${this.getIpcDir()}/aot_trigger.cmd`;
    return writeTextFileAtomic(triggerPath, `${cmdLine}\n`);
  }

  private cancelActivePrecompile(): void {
    this.cancelRequested = true;
    this.sendAotTrigger('cancel');
    this.stepHint = tr('正在取消预编译任务...', 'Cancelling precompile...', this.appLang);
    this.onToast(tr('已发送取消预编译请求', 'Precompile cancellation requested', this.appLang));
  }

  private async waitAotQueueIdle(maxIdleTimeoutMs: number = 900000): Promise<void> {
    // Allow 250ms poll loop in HybridJitServer to pick up trigger file
    await this.sleepMs(600);
    const hardDeadline: number = Date.now() + Math.max(maxIdleTimeoutMs, 900000);
    let sawActive: boolean = false;
    const startTs: number = Date.now();
    let lastProgressTs: number = startTs;
    let lastSignature: string = '';
    while (Date.now() < hardDeadline) {
      this.pollStatusOnce();
      const sig: string = `${this.batchDone}_${this.chunkDone}_${this.currentTask}_${this.queuePending}`;
      if (sig !== lastSignature) {
        lastSignature = sig;
        lastProgressTs = Date.now();
      }
      if (this.cancelRequested && !this.aotActive && this.queuePending === 0) {
        break;
      }
      if (this.aotActive || this.queuePending > 0) {
        sawActive = true;
        // Safety valve: only abort if genuinely stalled for > 3 minutes with zero chunk/lib movement
        if (Date.now() - lastProgressTs > 180000) {
          break;
        }
      } else if (sawActive || (Date.now() - startTs >= 2500)) {
        break;
      }
      await this.sleepMs(350);
    }
    this.pollStatusOnce();
    this.loadPkgStatsFromDisk();
  }

  private markPkgDone(pkg: string): void {
    if (this.donePkgs.indexOf(pkg) < 0) {
      const next: string[] = this.donePkgs.slice();
      next.push(pkg);
      this.donePkgs = next;
    }
  }

  private async precompileSingleApp(pkg: string, label: string): Promise<void> {
    if (this.busyAction) return;
    if (!this.running) {
      this.onToast(tr('请先启动目标 Android 设备后再执行预编译', 'Start the Android device first', this.appLang));
      return;
    }
    if (!this.fortAvailable) {
      this.onToast(tr('当前未处于 FORT 混合加速模式，请先在设备设置中切换至「FORT 混合加速」', 'FORT acceleration is not active (switch to FORT mode in Device Settings)', this.appLang));
      return;
    }
    this.cancelRequested = false;
    this.busyAction = true;
    this.busyPkg = pkg;
    this.doneNotice = '';
    try {
      this.busyPhase = 1;
      this.artDoneCount = 0;
      this.artTotalCount = 1;
      const isBenchPkg: boolean = pkg === 'org.svbox.bench';
      if (isBenchPkg) {
        this.stepHint = tr(`步骤 1/2 · 正在编译 ${label} 的 ART 基准码 (dex2oat speed)...`, `Step 1/2 · Compiling ART benchmark code for ${label}...`, this.appLang);
        await this.runGuestShell('dex2oat', `am force-stop ${pkg} >/dev/null 2>&1; cmd package compile -m speed -f ${pkg} 2>&1`, 60000);
      } else {
        this.stepHint = tr(`步骤 1/2 · 正在校验 ${label} 原生 ART 字节码 (verify 零陷入)...`, `Step 1/2 · Verifying native ART bytecode for ${label} (verify)...`, this.appLang);
        await this.runGuestShell('dex2oat', `am force-stop ${pkg} >/dev/null 2>&1; cmd package compile -m verify -f ${pkg} 2>&1`, 45000);
      }
      this.artDoneCount = 1;

      if (this.cancelRequested) {
        this.doneNotice = tr(`已取消 ${label} 预编译`, `Cancelled precompile for ${label}`, this.appLang);
        return;
      }

      this.busyPhase = 2;
      this.stepHint = tr(`步骤 2/2 · 正在编译 ${label} 的原生 .so → FORT 加速缓存...`, `Step 2/2 · Building FORT AOT cache for ${label}...`, this.appLang);
      this.sendAotTrigger(`compile-pkg ${pkg} force`);
      await this.waitAotQueueIdle(240000);

      if (this.cancelRequested) {
        this.doneNotice = tr(`已取消 ${label} 预编译`, `Cancelled precompile for ${label}`, this.appLang);
        return;
      }

      this.markPkgDone(pkg);
      this.sendAotTrigger('scan-apps');
      await this.sleepMs(450);
      this.pollStatusOnce();
      this.loadPkgStatsFromDisk();
      this.doneNotice = tr(`${label} 预编译完成！重新打开应用即享满速加速`, `Precompilation completed for ${label}!`, this.appLang);
      this.onToast(tr(`${label} 预编译加速完成`, `${label} precompiled`, this.appLang));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'precompileSingleApp err: %{public}s', String(e));
      this.doneNotice = tr(`${label} 预编译异常，请重试`, `Precompilation failed for ${label}`, this.appLang);
    } finally {
      this.busyAction = false;
      this.busyPhase = 0;
      this.busyPkg = '';
      this.stepHint = '';
    }
  }

  private async precompileAllUserApps(): Promise<void> {
    if (this.busyAction) return;
    if (!this.running || !this.fortAvailable) {
      this.onToast(tr('请先在 FORT 混合加速模式下启动 Android 设备', 'Start Android in FORT Hybrid Acceleration mode first', this.appLang));
      return;
    }
    this.cancelRequested = false;
    this.busyAction = true;
    this.busyPkg = '__ALL__';
    this.doneNotice = '';
    try {
      const userApps: AndroidAppItem[] = [];
      for (let i: number = 0; i < this.localApps.length; i++) {
        if (!this.localApps[i].isSystem) userApps.push(this.localApps[i]);
      }
      if (userApps.length > 0) {
        this.busyPhase = 1;
        this.artDoneCount = 0;
        this.artTotalCount = userApps.length;
        for (let i: number = 0; i < userApps.length; i++) {
          if (this.cancelRequested) break;
          const app: AndroidAppItem = userApps[i];
          const dexMode: string = app.packageName === 'org.svbox.bench' ? 'speed' : 'verify';
          this.stepHint = tr(
            `步骤 1/2 · 校验原生 ART (${i + 1}/${userApps.length})：${app.label || app.packageName}`,
            `Step 1/2 · Native ART verify (${i + 1}/${userApps.length}): ${app.label || app.packageName}`,
            this.appLang
          );
          await this.runGuestShell(`dex_${i}`, `am force-stop ${app.packageName} >/dev/null 2>&1; cmd package compile -m ${dexMode} -f ${app.packageName} >/dev/null 2>&1`, 45000);
          this.artDoneCount = i + 1;
        }
      }

      if (this.cancelRequested) {
        this.doneNotice = tr('已取消批量预编译', 'Batch precompile cancelled', this.appLang);
        return;
      }

      this.busyPhase = 2;
      this.stepHint = tr('步骤 2/2 · 正在批量构建全部第三方应用 FORT 加速缓存...', 'Step 2/2 · Building FORT AOT cache for all 3rd-party apps...', this.appLang);
      this.sendAotTrigger('compile-all force');
      await this.waitAotQueueIdle(360000);

      if (this.cancelRequested) {
        this.doneNotice = tr('已取消批量预编译', 'Batch precompile cancelled', this.appLang);
        return;
      }

      for (let i: number = 0; i < userApps.length; i++) {
        this.markPkgDone(userApps[i].packageName);
      }
      this.sendAotTrigger('scan-apps');
      await this.sleepMs(350);
      this.loadPkgStatsFromDisk();
      this.doneNotice = tr('全部第三方应用预编译完成！', 'All 3rd-party apps precompiled!', this.appLang);
      this.onToast(tr('全部第三方应用预编译加速完成', 'All apps precompiled', this.appLang));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'precompileAllUserApps err: %{public}s', String(e));
      this.doneNotice = tr('批量预编译异常', 'Batch precompile error', this.appLang);
    } finally {
      this.busyAction = false;
      this.busyPhase = 0;
      this.busyPkg = '';
      this.stepHint = '';
    }
  }

  private isGmsEnabled(): boolean {
    if (!this.instance) return false;
    return this.instance.gmsMode === 'full' || this.instance.gmsMode === 'microg' || this.instance.enableGms === true;
  }

  private async precompileGmsCore(): Promise<void> {
    if (this.busyAction) return;
    if (!this.running || !this.fortAvailable) {
      this.onToast(tr('请先在 FORT 混合加速模式下启动 Android 设备', 'Start Android in FORT mode first', this.appLang));
      return;
    }
    this.cancelRequested = false;
    this.busyAction = true;
    this.busyPkg = '__GMS__';
    this.doneNotice = '';
    try {
      this.busyPhase = 1;
      this.artDoneCount = 0;
      this.artTotalCount = 2;
      this.stepHint = tr(
        '步骤 1/2 · 正在校验 Google Play 服务与商店原生 ART 字节码 (verify)...',
        'Step 1/2 · Verifying native ART bytecode for Google Play Services & Store...',
        this.appLang
      );
      await this.runGuestShell('dex_gms1', 'cmd package compile -m verify -f com.google.android.gms >/dev/null 2>&1', 60000);
      this.artDoneCount = 1;
      if (!this.cancelRequested) {
        await this.runGuestShell('dex_gms2', 'cmd package compile -m verify -f com.android.vending >/dev/null 2>&1', 60000);
        this.artDoneCount = 2;
      }
      if (this.cancelRequested) {
        this.doneNotice = tr('已取消 GMS 预编译', 'GMS precompile cancelled', this.appLang);
        return;
      }
      this.busyPhase = 2;
      this.stepHint = tr(
        '步骤 2/2 · 正在编译 GMS / Play 商店原生库 → FORT 缓存...',
        'Step 2/2 · Building FORT AOT cache for GMS / Play Store libs...',
        this.appLang
      );
      this.sendAotTrigger('compile-gms force');
      await this.waitAotQueueIdle(360000);
      if (this.cancelRequested) {
        this.doneNotice = tr('已取消 GMS 预编译', 'GMS precompile cancelled', this.appLang);
        return;
      }
      this.markPkgDone('com.google.android.gms');
      this.markPkgDone('com.android.vending');
      this.sendAotTrigger('scan-apps');
      await this.sleepMs(350);
      this.loadPkgStatsFromDisk();
      this.doneNotice = tr('GMS / Play 商店预编译加速完成！', 'GMS / Play Store precompilation completed!', this.appLang);
      this.onToast(tr('GMS / Play 商店预编译完成', 'GMS / Play Store precompiled', this.appLang));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'precompileGmsCore err: %{public}s', String(e));
      this.doneNotice = tr('GMS 预编译异常，请重试', 'GMS precompile error', this.appLang);
    } finally {
      this.busyAction = false;
      this.busyPhase = 0;
      this.busyPkg = '';
      this.stepHint = '';
    }
  }

  private async precompileSnapshots(): Promise<void> {
    if (this.busyAction) return;
    if (!this.running || !this.fortAvailable) {
      this.onToast(tr('请先在 FORT 混合加速模式下启动 Android 设备', 'Start Android in FORT mode first', this.appLang));
      return;
    }
    this.cancelRequested = false;
    this.busyAction = true;
    this.busyPkg = '__SNAP__';
    this.busyPhase = 2;
    this.doneNotice = '';
    try {
      this.stepHint = tr('正在编译加壳应用脱壳快照 (.snap → .wcache)...', 'Compiling decrypted snapshots (.snap → .wcache)...', this.appLang);
      this.sendAotTrigger('compile-snapshots force');
      await this.waitAotQueueIdle(240000);
      this.doneNotice = this.cancelRequested
        ? tr('已取消脱壳快照编译', 'Snapshot compilation cancelled', this.appLang)
        : tr('脱壳快照预编译完成！', 'Snapshot precompilation completed!', this.appLang);
      this.onToast(this.doneNotice);
    } finally {
      this.busyAction = false;
      this.busyPhase = 0;
      this.busyPkg = '';
      this.stepHint = '';
    }
  }

  private async clearAotCache(): Promise<void> {
    if (this.busyAction) return;
    if (!this.running) {
      this.onToast(tr('请先启动目标 Android 设备', 'Start Android device first', this.appLang));
      return;
    }
    this.busyAction = true;
    this.stepHint = tr('正在清空 FORT 缓存并恢复第三方应用原生 ART 状态...', 'Clearing FORT cache & restoring native ART verify mode...', this.appLang);
    try {
      this.sendAotTrigger('clear');
      await this.runGuestShell(
        'reset_art',
        'for p in $(pm list packages -3 2>/dev/null | cut -d: -f2); do cmd package compile -m verify -f "$p" >/dev/null 2>&1; done; cmd package compile -m verify -f com.google.android.gms >/dev/null 2>&1; cmd package compile -m verify -f com.android.vending >/dev/null 2>&1',
        60000
      );
      await this.sleepMs(500);
      this.donePkgs = [];
      this.pollStatusOnce();
      this.loadPkgStatsFromDisk();
      this.doneNotice = tr('已清空 .wcache 缓存并恢复原生 ART 零陷入模式', 'Cleared .wcache and restored native ART verify mode', this.appLang);
      this.onToast(tr('已清空预编译缓存并修复原生 ART 状态', 'AOT cache cleared & native ART restored', this.appLang));
    } finally {
      this.busyAction = false;
      this.stepHint = '';
    }
  }

  private async refreshAll(): Promise<void> {
    this.pollStatusOnce();
    if (this.running && this.fortAvailable) {
      this.sendAotTrigger('scan-apps');
    }
    await this.syncAppsForInstance();
    await this.sleepMs(450);
    this.pollStatusOnce();
    this.loadPkgStatsFromDisk();
    this.onToast(tr('已刷新应用列表与加速缓存状态', 'Refreshed app list & AOT cache stats', this.appLang));
  }

  private getAppCacheState(pkg: string): string {
    // Returns 'ready' | 'partial' | 'pending' | 'java'
    const st: PkgLibStat | undefined = this.pkgStatsMap.get(pkg);
    if (st && st.totalLibs > 0) {
      if (st.cachedLibs >= st.totalLibs) return 'ready';
      if (st.cachedLibs > 0) return 'partial';
      return 'pending';
    }
    if (this.donePkgs.indexOf(pkg) >= 0) return 'ready';
    return 'java';
  }

  private formatAppCacheBadge(pkg: string): string {
    const st: PkgLibStat | undefined = this.pkgStatsMap.get(pkg);
    if (st && st.totalLibs > 0) {
      if (st.cachedLibs >= st.totalLibs) {
        return tr(`已加速 ${st.cachedLibs}/${st.totalLibs} 库`, `Cached ${st.cachedLibs}/${st.totalLibs}`, this.appLang);
      }
      if (st.cachedLibs > 0) {
        return tr(`部分加速 ${st.cachedLibs}/${st.totalLibs} 库`, `Partial ${st.cachedLibs}/${st.totalLibs}`, this.appLang);
      }
      const mb: string = (st.totalBytes / (1024.0 * 1024.0)).toFixed(1);
      return tr(`待预编译 ${st.totalLibs} 库 · ${mb} MB`, `${st.totalLibs} libs · ${mb} MB`, this.appLang);
    }
    if (this.donePkgs.indexOf(pkg) >= 0) {
      return tr('ART 已优化', 'ART Optimized', this.appLang);
    }
    return tr('纯 Java / ART', 'Java / ART', this.appLang);
  }

  private getAppBadgeColor(pkg: string): string {
    const state: string = this.getAppCacheState(pkg);
    if (state === 'ready') return '#19A957';
    if (state === 'partial') return '#0A59F7';
    if (state === 'pending') return '#ED6F21';
    return '#888888';
  }

  private getAppBadgeBg(pkg: string): string {
    const state: string = this.getAppCacheState(pkg);
    if (state === 'ready') return '#1A19A957';
    if (state === 'partial') return '#1A0A59F7';
    if (state === 'pending') return '#1AED6F21';
    return '#14888888';
  }

  private getFilteredApps(): AndroidAppItem[] {
    const _ep: number = this.pkgStatsEpoch;
    if (_ep < 0) return [];
    const q: string = this.searchQuery.trim().toLowerCase();
    const out: AndroidAppItem[] = [];
    const showGmsPkgs: boolean = this.isGmsEnabled();
    for (let i: number = 0; i < this.localApps.length; i++) {
      const a: AndroidAppItem = this.localApps[i];
      const isGmsCorePkg: boolean = a.packageName === 'com.android.vending' || a.packageName === 'com.google.android.gms';
      if (!this.includeSystem && a.isSystem && !(showGmsPkgs && isGmsCorePkg)) continue;
      if (q.length > 0) {
        const hay: string = `${a.label} ${a.packageName}`.toLowerCase();
        if (hay.indexOf(q) < 0) continue;
      }
      const cacheState: string = this.getAppCacheState(a.packageName);
      if (this.statusFilter === 'pending' && cacheState !== 'pending' && cacheState !== 'partial') continue;
      if (this.statusFilter === 'ready' && cacheState !== 'ready') continue;
      out.push(a);
    }
    // Sort: pending native libs -> partial -> ready -> pure Java
    out.sort((a: AndroidAppItem, b: AndroidAppItem) => {
      const rank = (pkg: string): number => {
        const s: string = this.getAppCacheState(pkg);
        if (s === 'pending') return 0;
        if (s === 'partial') return 1;
        if (s === 'ready') return 2;
        return 3;
      };
      const ra: number = rank(a.packageName);
      const rb: number = rank(b.packageName);
      if (ra !== rb) return ra - rb;
      return (a.label || a.packageName).localeCompare(b.label || b.packageName);
    });
    return out;
  }

  private getIconSrc(app: AndroidAppItem): string {
    if (this.localIconsDir.length === 0) return '';
    if (app.iconFile && app.iconFile.length > 0) {
      return `file://${this.localIconsDir}/${app.iconFile}`;
    }
    return '';
  }

  private isLiveCompiling(): boolean {
    return this.busyAction || this.aotActive || this.queuePending > 0;
  }

  @Builder
  private statPill(label: string, value: string) {
    Column({ space: 2 }) {
      Text(value)
        .fontSize(FontSize.BODY_MD)
        .fontWeight(FontWeight.Bold)
        .fontColor($r('sys.color.font_primary'))
        .maxLines(1)
      Text(label)
        .fontSize(FontSize.MICRO)
        .fontColor($r('sys.color.font_tertiary'))
        .maxLines(1)
    }
    .layoutWeight(1)
    .padding({ top: Spacing.SM, bottom: Spacing.SM, left: Spacing.XS, right: Spacing.XS })
    .borderRadius(Radius.SM)
    .backgroundColor($r('sys.color.background_secondary'))
    .alignItems(HorizontalAlign.Center)
  }

  @Builder
  private filterChip(key: string, label: string) {
    Button(label, { type: ButtonType.Capsule })
      .height(28)
      .padding({ left: Spacing.MD, right: Spacing.MD })
      .fontSize(FontSize.MICRO)
      .fontWeight(this.statusFilter === key ? FontWeight.Medium : FontWeight.Normal)
      .fontColor(this.statusFilter === key ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
      .backgroundColor(this.statusFilter === key ? $r('sys.color.brand') : $r('sys.color.comp_background_primary'))
      .border({
        width: this.statusFilter === key ? 0 : 0.6,
        color: $r('sys.color.comp_divider')
      })
      .onClick((): void => {
        this.statusFilter = key;
      })
  }

  build() {
    Column({ space: 0 }) {
      // Custom Top Header Bar (matches DeviceSettingsSheet / CreateInstanceSheet)
      Row({ space: Spacing.SM }) {
        Column({ space: 2 }) {
          Row({ space: Spacing.SM }) {
            Text(this.compactLayout
              ? tr('应用预编译', 'App Precompile', this.appLang)
              : tr('应用预编译加速中心 (FORT AOT)', 'App Precompile Center (FORT AOT)', this.appLang))
              .fontSize(this.compactLayout ? FontSize.TITLE_MD : FontSize.TITLE_SM)
              .fontWeight(FontWeight.Bold)
              .fontColor($r('sys.color.font_primary'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(this.fortAvailable
              ? tr('FORT 就绪', 'FORT Ready', this.appLang)
              : (this.running ? tr('非 FORT', 'No FORT', this.appLang) : tr('未启动', 'Stopped', this.appLang)))
              .fontSize(FontSize.MICRO)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.fortAvailable ? '#19A957' : '#ED6F21')
              .padding({ left: 7, right: 7, top: 2, bottom: 2 })
              .borderRadius(Radius.BADGE)
              .backgroundColor(this.fortAvailable ? '#1A19A957' : '#1AED6F21')
              .flexShrink(0)
          }
          Text(this.instance
            ? tr(
                `目标设备：#${this.instance.index} ${this.instance.name} · 提前编译 ART 与原生 .so 消除冷启卡顿`,
                `Target: #${this.instance.index} ${this.instance.name} · Precompile ART & native .so`,
                this.appLang
              )
            : tr(
                '提前编译 ART 字节码与原生 .so 为 FORT Wasm 缓存，消除冷启卡顿',
                'Precompile ART & native .so into FORT Wasm caches for instant launch',
                this.appLang
              ))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)

        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.xmark'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.icon_secondary')])
        }
        .width(ControlSize.BTN_SM)
        .height(ControlSize.BTN_SM)
        .backgroundColor($r('sys.color.comp_background_tertiary'))
        .flexShrink(0)
        .onClick((): void => { this.onClose(); })
      }
      .width('100%')
      .padding({
        left: this.compactLayout ? Spacing.LG : Spacing.XL,
        right: this.compactLayout ? Spacing.LG : Spacing.XL,
        top: Spacing.LG,
        bottom: Spacing.MD
      })
      .alignItems(VerticalAlign.Center)

      Divider().color($r('sys.color.comp_divider')).opacity(0.35)

      Column({ space: Spacing.MD }) {
        // 1. Metrics & Live Progress & Actions Card
        Column({ space: Spacing.SM }) {
          Row({ space: Spacing.SM }) {
            this.statPill(tr('已缓存库', 'Cached', this.appLang), `${this.diskMetas}`)
            this.statPill(tr('Wasm 块', 'Chunks', this.appLang), `${this.diskChunks}`)
            this.statPill(tr('缓存体积', 'Size', this.appLang), `${this.diskCacheMb} MB`)
            this.statPill(tr('脱壳快照', 'Snaps', this.appLang), `${this.snapshotsSaved}`)
          }
          .width('100%')

          // Live Dual-Stage Progress Panel
          if (this.isLiveCompiling()) {
            Column({ space: 6 }) {
              Row({ space: Spacing.SM }) {
                LoadingProgress().width(16).height(16).color($r('sys.color.brand')).flexShrink(0)
                Text(this.stepHint.length > 0
                  ? this.stepHint
                  : tr(
                      `正在后台预编译${this.formatCurrentTaskShort().length > 0 ? ` · ${this.formatCurrentTaskShort()}` : ''}`,
                      `Precompiling in background${this.formatCurrentTaskShort().length > 0 ? ` · ${this.formatCurrentTaskShort()}` : ''}`,
                      this.appLang
                    ))
                  .fontSize(FontSize.CAPTION)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.font_emphasize'))
                  .layoutWeight(1)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                Text(`${this.computeDisplayProgressPct()}%`)
                  .fontSize(FontSize.BODY_MD)
                  .fontWeight(FontWeight.Bold)
                  .fontColor($r('sys.color.brand'))
                  .flexShrink(0)
              }
              .width('100%')
              .alignItems(VerticalAlign.Center)

              Progress({ value: this.computeDisplayProgressPct(), total: 100, type: ProgressType.Linear })
                .width('100%')
                .height(6)
                .color($r('sys.color.brand'))
                .backgroundColor('#220A59F7')

              Row({ space: Spacing.SM }) {
                Text(
                  this.busyPhase === 1
                    ? tr(
                        `ART 优化：${this.artDoneCount}/${Math.max(1, this.artTotalCount)} 应用`,
                        `ART: ${this.artDoneCount}/${Math.max(1, this.artTotalCount)} apps`,
                        this.appLang
                      )
                    : tr(
                        `${this.formatCurrentTaskShort().length > 0 ? `${this.formatCurrentTaskShort()} · ` : ''}库 ${Math.min(this.batchDone + (this.aotActive ? 1 : 0), Math.max(this.batchTotal, 1))}/${Math.max(this.batchTotal, 1)}${this.chunkTotal > 0 ? ` · 块 ${this.chunkDone}/${this.chunkTotal}` : ''}`,
                        `${this.formatCurrentTaskShort().length > 0 ? `${this.formatCurrentTaskShort()} · ` : ''}Lib ${Math.min(this.batchDone + (this.aotActive ? 1 : 0), Math.max(this.batchTotal, 1))}/${Math.max(this.batchTotal, 1)}${this.chunkTotal > 0 ? ` · Chunk ${this.chunkDone}/${this.chunkTotal}` : ''}`,
                        this.appLang
                      )
                )
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_secondary'))
                  .layoutWeight(1)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })

                Button(tr('取消', 'Cancel', this.appLang), { type: ButtonType.Capsule })
                  .height(24)
                  .padding({ left: Spacing.SM + 2, right: Spacing.SM + 2 })
                  .fontSize(FontSize.MICRO)
                  .fontColor('#E84026')
                  .backgroundColor('#1AE84026')
                  .flexShrink(0)
                  .onClick((): void => {
                    this.cancelActivePrecompile();
                  })
              }
              .width('100%')
              .alignItems(VerticalAlign.Center)
            }
            .width('100%')
            .padding(Spacing.SM + 2)
            .borderRadius(Radius.SM)
            .backgroundColor('#120A59F7')
          } else if (this.doneNotice.length > 0) {
            Row({ space: Spacing.XS + 2 }) {
              SymbolGlyph($r('sys.symbol.checkmark_circle_fill'))
                .fontSize(IconSize.XS + 2)
                .fontColor(['#19A957'])
              Text(this.doneNotice)
                .fontSize(FontSize.CAPTION)
                .fontColor('#19A957')
                .layoutWeight(1)
                .maxLines(2)
            }
            .width('100%')
            .padding({ left: Spacing.SM + 2, right: Spacing.SM + 2, top: 7, bottom: 7 })
            .borderRadius(Radius.SM)
            .backgroundColor('#1419A957')
          }

          // Responsive Global Action Buttons (wraps cleanly on narrow phones!)
          Flex({
            wrap: FlexWrap.Wrap,
            alignItems: ItemAlign.Center,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            Button({ type: ButtonType.Capsule }) {
              Row({ space: 4 }) {
                SymbolGlyph($r('sys.symbol.bolt_fill'))
                  .fontSize(IconSize.XS + 2)
                  .fontColor([$r('sys.color.icon_on_primary')])
                Text(this.busyPkg === '__ALL__'
                  ? tr('批量编译中...', 'Compiling...', this.appLang)
                  : tr('一键预编译全部应用', 'Precompile All', this.appLang))
                  .fontSize(FontSize.CAPTION)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.font_on_primary'))
              }
            }
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .backgroundColor($r('sys.color.brand'))
            .enabled(this.running && this.fortAvailable && !this.busyAction)
            .opacity(this.running && this.fortAvailable && !this.busyAction ? 1.0 : 0.45)
            .onClick((): void => { this.precompileAllUserApps(); })

            if (this.isGmsEnabled()) {
              Button(
                this.busyPkg === '__GMS__'
                  ? tr('编译 GMS...', 'GMS...', this.appLang)
                  : tr('预编译 GMS', 'Precompile GMS', this.appLang),
                { type: ButtonType.Capsule }
              )
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_emphasize'))
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                .enabled(this.running && this.fortAvailable && !this.busyAction)
                .opacity(this.running && this.fortAvailable && !this.busyAction ? 1.0 : 0.45)
                .onClick((): void => { this.precompileGmsCore(); })
            }

            Button(
              this.snapshotsSaved > 0
                ? tr(`脱壳快照 (${this.snapshotsSaved})`, `Snapshots (${this.snapshotsSaved})`, this.appLang)
                : tr('脱壳快照', 'Snapshots', this.appLang),
              { type: ButtonType.Capsule }
            )
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_primary'))
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .enabled(this.running && this.fortAvailable && !this.busyAction)
              .opacity(this.running && this.fortAvailable && !this.busyAction ? 1.0 : 0.45)
              .onClick((): void => { this.precompileSnapshots(); })

            Button(tr('刷新', 'Refresh', this.appLang), { type: ButtonType.Capsule })
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_secondary'))
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .enabled(!this.busyAction)
              .onClick((): void => { this.refreshAll(); })

            Button(tr('清缓存', 'Clear', this.appLang), { type: ButtonType.Capsule })
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontColor('#E84026')
              .backgroundColor('#1AE84026')
              .enabled(this.running && !this.busyAction)
              .opacity(this.running && !this.busyAction ? 1.0 : 0.45)
              .onClick((): void => { this.clearAotCache(); })
          }
          .width('100%')
        }
        .width('100%')
        .padding(Spacing.MD)
        .borderRadius(Radius.CARD)
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: 0.6, color: $r('sys.color.comp_divider') })

        // 2. Search + Filter Chips
        Column({ space: Spacing.SM }) {
          TextInput({ placeholder: tr('搜索单个应用名或包名...', 'Search single app or package...', this.appLang), text: this.searchQuery })
            .width('100%')
            .height(34)
            .fontSize(FontSize.CAPTION)
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: 0.6, color: $r('sys.color.comp_divider') })
            .borderRadius(Radius.CAPSULE)
            .onChange((val: string) => { this.searchQuery = val; })

          Row({ space: Spacing.XS + 2 }) {
            this.filterChip('all', tr(`全部 (${this.getFilteredApps().length})`, `All (${this.getFilteredApps().length})`, this.appLang))
            this.filterChip('pending', tr('待加速', 'Pending', this.appLang))
            this.filterChip('ready', tr('已加速', 'Cached', this.appLang))
            Blank()
            Button(this.includeSystem ? tr('含系统', '+System', this.appLang) : tr('仅第三方', '3rd-Party', this.appLang), { type: ButtonType.Capsule })
              .height(28)
              .padding({ left: Spacing.SM + 2, right: Spacing.SM + 2 })
              .fontSize(FontSize.MICRO)
              .fontColor(this.includeSystem ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
              .backgroundColor(this.includeSystem ? $r('sys.color.brand') : $r('sys.color.comp_background_primary'))
              .border({ width: this.includeSystem ? 0 : 0.6, color: $r('sys.color.comp_divider') })
              .onClick((): void => { this.includeSystem = !this.includeSystem; })
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)
        }
        .width('100%')

        // 3. Per-App Single Precompile List
        Scroll() {
          Column({ space: Spacing.XS + 2 }) {
            if (this.loadingApps && this.localApps.length === 0) {
              Row({ space: Spacing.SM }) {
                LoadingProgress().width(18).height(18).color($r('sys.color.brand'))
                Text(tr('正在同步设备应用列表...', 'Syncing installed apps...', this.appLang))
                  .fontSize(FontSize.CAPTION)
                  .fontColor($r('sys.color.font_secondary'))
              }
              .width('100%')
              .justifyContent(FlexAlign.Center)
              .padding(Spacing.XL)
            } else if (this.getFilteredApps().length === 0) {
              Column({ space: Spacing.SM }) {
                Text(this.localApps.length === 0
                  ? tr('暂无可预编译应用（请先启动设备完成一次应用同步）', 'No apps synced yet (boot device to sync apps)', this.appLang)
                  : tr('当前筛选条件下没有匹配的应用', 'No apps match the current filter', this.appLang))
                  .fontSize(FontSize.CAPTION)
                  .fontColor($r('sys.color.font_tertiary'))
                  .textAlign(TextAlign.Center)
                if (this.running) {
                  Button(tr('重新同步应用列表', 'Sync App List', this.appLang), { type: ButtonType.Capsule })
                    .height(30)
                    .padding({ left: Spacing.MD, right: Spacing.MD })
                    .fontSize(FontSize.MICRO)
                    .fontColor($r('sys.color.font_emphasize'))
                    .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                    .onClick((): void => { this.refreshAll(); })
                }
              }
              .width('100%')
              .padding(Spacing.XL)
              .alignItems(HorizontalAlign.Center)
            } else {
              ForEach(this.getFilteredApps(), (app: AndroidAppItem) => {
                Row({ space: Spacing.MD }) {
                  if (this.getIconSrc(app).length > 0) {
                    Image(this.getIconSrc(app))
                      .width(38)
                      .height(38)
                      .borderRadius(9)
                      .objectFit(ImageFit.Cover)
                      .backgroundColor($r('sys.color.comp_background_tertiary'))
                      .flexShrink(0)
                  } else {
                    Row() {
                      Text((app.label || app.packageName).substring(0, 1).toUpperCase())
                        .fontSize(FontSize.BODY_LG)
                        .fontWeight(FontWeight.Bold)
                        .fontColor($r('sys.color.font_on_primary'))
                    }
                    .width(38)
                    .height(38)
                    .borderRadius(9)
                    .backgroundColor($r('sys.color.brand'))
                    .justifyContent(FlexAlign.Center)
                    .alignItems(VerticalAlign.Center)
                    .flexShrink(0)
                  }

                  Column({ space: 3 }) {
                    Text(app.label || app.packageName)
                      .fontSize(FontSize.BODY_MD)
                      .fontWeight(FontWeight.Medium)
                      .fontColor($r('sys.color.font_primary'))
                      .maxLines(1)
                      .textOverflow({ overflow: TextOverflow.Ellipsis })

                    Row({ space: 6 }) {
                      Text(this.formatAppCacheBadge(app.packageName))
                        .fontSize(FontSize.MICRO)
                        .fontWeight(FontWeight.Medium)
                        .fontColor(this.getAppBadgeColor(app.packageName))
                        .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                        .borderRadius(Radius.BADGE)
                        .backgroundColor(this.getAppBadgeBg(app.packageName))
                        .flexShrink(0)
                      Text(app.packageName)
                        .fontSize(FontSize.MICRO)
                        .fontColor($r('sys.color.font_tertiary'))
                        .maxLines(1)
                        .textOverflow({ overflow: TextOverflow.Ellipsis })
                        .layoutWeight(1)
                    }
                    .width('100%')
                    .alignItems(VerticalAlign.Center)
                  }
                  .alignItems(HorizontalAlign.Start)
                  .layoutWeight(1)

                  Button(
                    this.busyPkg === app.packageName
                      ? `${this.computeDisplayProgressPct()}%`
                      : (this.getAppCacheState(app.packageName) === 'ready'
                        ? tr('重编', 'Rebuild', this.appLang)
                        : tr('预编译', 'Compile', this.appLang)),
                    { type: ButtonType.Capsule }
                  )
                    .height(30)
                    .padding({ left: Spacing.MD, right: Spacing.MD })
                    .fontSize(FontSize.MICRO)
                    .fontWeight(FontWeight.Medium)
                    .fontColor(this.busyPkg === app.packageName ? $r('sys.color.font_on_primary') : $r('sys.color.font_emphasize'))
                    .backgroundColor(this.busyPkg === app.packageName ? $r('sys.color.brand') : $r('sys.color.comp_emphasize_tertiary'))
                    .enabled(this.running && this.fortAvailable && !this.busyAction)
                    .opacity(this.running && this.fortAvailable && !this.busyAction ? 1.0 : 0.45)
                    .flexShrink(0)
                    .onClick((): void => {
                      this.precompileSingleApp(app.packageName, app.label || app.packageName);
                    })
                }
                .width('100%')
                .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM, bottom: Spacing.SM })
                .borderRadius(Radius.MD)
                .backgroundColor(this.busyPkg === app.packageName ? '#120A59F7' : $r('sys.color.comp_background_primary'))
                .border({
                  width: this.busyPkg === app.packageName ? 1.0 : 0.5,
                  color: this.busyPkg === app.packageName ? $r('sys.color.brand') : $r('sys.color.comp_divider')
                })
                .alignItems(VerticalAlign.Center)
              }, (app: AndroidAppItem): string =>
                `${app.packageName}_${this.busyPkg === app.packageName ? this.computeDisplayProgressPct() : 0}_${this.pkgStatsEpoch}_${this.donePkgs.indexOf(app.packageName) >= 0 ? 1 : 0}`)
            }
          }
          .width('100%')
          .padding({ bottom: Spacing.XL })
        }
        .layoutWeight(1)
        .width('100%')
        .clip(true)
        .scrollBar(BarState.Auto)
      }
      .layoutWeight(1)
      .width('100%')
      .padding({
        left: this.compactLayout ? Spacing.LG : Spacing.XL,
        right: this.compactLayout ? Spacing.LG : Spacing.XL,
        top: Spacing.MD,
        bottom: 0
      })
    }
    .width('100%')
    .height('100%')
    .backgroundColor($r('sys.color.background_secondary'))
  }
}
