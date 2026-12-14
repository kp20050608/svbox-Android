import { common, Want } from '@kit.AbilityKit';
import { fileIo, picker } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { LengthUnit } from '@kit.ArkUI';
import native, { HostCapabilityInfo, RuntimeStatus } from 'libentry.so';
import {
  AndroidAppItem,
  AppWindowPref,
  appWindowPrefs,
  computeShortcutId,
  findPresetByKey,
  getCachedIconsDir,
  loadCachedAppList,
  ResolutionPresetItem,
  saveCachedAppList
} from '../common/AppWindowPrefs';
import {
  pinAndroidAppToDesktop,
  queryPinnedShortcutIds,
  removeAndroidAppShortcut,
  ShortcutOpResult
} from '../common/DesktopShortcut';
import {
  ControlSize,
  FontSize,
  IconSize,
  Motion,
  Radius,
  Spacing
} from '../common/DesignTokens';
import {
  applyAndroidClipboardToHost,
  dispatchAppOrientationEvent,
  dispatchSystemBarEvent,
  pollSharedWmEvents,
  registerCrossAppLaunchHandler
} from '../common/InputBridgeHelper';
import {
  checkLaunchMemoryBudget,
  DeviceFormFactor,
  formatExecutionTierBadge,
  formatMbToGb,
  getDeviceFormFactor,
  getHostCapability,
  getMaxConcurrentSlots,
  isFoldableExpanded,
  isMobileDevice,
  isPcDevice,
  isPhoneStandaloneOnlyMode,
  isSystemFreeformWindow,
  isTabletDevice,
  MemoryBudgetCheckResult,
  RunningMemSummary,
  supportsConcurrentRunning,
  supportsFreeformAppWindow,
  supportsMultiInstance,
  supportsMultiOpenWall,
  useIntegratedWorkbench
} from '../common/DeviceProfile';
import { getAppLang, localizeRuntimeStatus, tr } from '../common/I18n';
import {
  CreateInstanceOptions,
  defaultGlobalSettings,
  DeviceInstance,
  formatGpuModeLabel,
  formatRunModeLabel,
  GlobalSettings,
  instanceManager
} from '../model/InstanceModel';
import { CreateInstanceSheet } from '../components/CreateInstanceDialog';
import { DeviceSettingsSheet } from '../components/DeviceSettingsDialog';
import { GmsRegisterSheet } from '../components/GmsRegisterDialog';
import { RenameDialog } from '../components/RenameDialog';
import { BackupRestoreSheet } from '../components/BackupRestoreDialog';
import { GlobalSettingsSheet } from '../components/GlobalSettingsDialog';
import { RunningInstanceBrief, SharedAppPoolDialog } from '../components/SharedAppPoolDialog';
import { FirmwareManagerSheet } from '../components/FirmwareManagerDialog';
import { BenchmarkSheet } from '../components/BenchmarkDialog';
import { AotPrecompileSheet } from '../components/AotPrecompileDialog';
import { MultiOpenWallView } from '../components/MultiOpenWallView';
import { checkPhoneRuntimeInstalled, fetchPhoneRuntimeModule, PhoneRuntimeDownloadProgress } from '../common/PhoneRuntimeHelper';
import { imageManager } from '../common/ImageManager';
import { daemonClient, DaemonRuntimeStatus } from '../common/DaemonClient';
import { backgroundKeepAlive } from '../common/BackgroundKeepAlive';
import { notificationBridge } from '../common/NotificationBridge';
import { gallerySyncManager } from '../common/GallerySyncHelper';
import { getAppBundleName, importMultipleFilesToDir, pickPhotosToDir } from '../common/UserDirHelper';
import {
  handleHostPickEvent,
  handleHostSaveEvent,
  handleHostShareEvent,
  syncSafBridgeForAllRunning,
  syncSafBridgeForInstance
} from '../common/ShareAndSafBridge';

const TAG: string = 'SvboxMain';
const NAV_RAIL_ITEM_H: number = 58;
const NAV_RAIL_ITEM_GAP: number = 8;

interface ListAppsReply {
  ok?: boolean;
  apps?: AndroidAppItem[];
  bootCompleted?: boolean;
}

interface EmbedWorkbenchSlot {
  slotIdx: number;
  abilityName: string;
  instanceId: string;
  name: string;
  resKey: string;
}

@Entry
@Component
struct Index {
  @StorageLink('mainDecorRightAvoidVp') decorRightAvoidVp: number = 148;
  @StorageLink('androidApps') appList: AndroidAppItem[] = [];
  @StorageProp('safeTopVp') safeTopVp: number = 0;
  @StorageProp('safeBottomVp') safeBottomVp: number = 0;
  @StorageProp('windowStatusType') windowStatusType: number = 0;
  @StorageProp('foldStatus') foldStatus: number = 0;
  @StorageProp('winHeightVp') winHeightVp: number = 800;
  @StorageProp('wallInstanceIds') wallInstanceIds: string[] = [];
  @StorageProp('standaloneInstanceIds') standaloneInstanceIds: string[] = [];
  @StorageProp('requestedNavSeq') @Watch('onRequestedNavSeq') requestedNavSeq: number = 0;
  @StorageProp('requestedWallStartSeq') @Watch('onRequestedWallStartSeq') requestedWallStartSeq: number = 0;
  @StorageProp('openGlobalSettingsSeq') @Watch('onOpenGlobalSettingsSeq') openGlobalSettingsSeq: number = 0;
  @StorageProp('incomingShareToastSeq') @Watch('onIncomingShareToastSeq') incomingShareToastSeq: number = 0;
  @StorageProp('appLang') appLang: string = getAppLang();

  // Navigation & View Mode
  @State private activeNav: string = 'devices'; // 'devices' | 'wall' | 'apps' | 'settings'
  @State private daemonStatuses: DaemonRuntimeStatus[] = [];
  @State private mobileSettingsSubTab: string = 'global'; // 'global' | 'device'
  @State private instances: DeviceInstance[] = [];
  @State private globalSettings: GlobalSettings = defaultGlobalSettings();
  @State private sortBy: string = 'index';      // 'index' | 'time' | 'name'
  @State private viewMode: string = 'card';     // 'card' | 'compact'

  // Integrated Workbench State (Tablet Plan A EmbeddedComponent + Foldable Expanded XComponent)
  @State private hostCap: HostCapabilityInfo | undefined = undefined;
  @State private embedSlots: EmbedWorkbenchSlot[] = [];
  @State private activeWorkbenchTab: string = 'manager'; // 'manager' | <instanceId>
  @State private workbenchFullscreen: boolean = false;
  @State private foldStageW: number = 560;
  @State private foldStageH: number = 700;

  // Responsive Breakpoint ('sm' < 600vp Phone, 'md' 600..839vp Foldable/Tablet, 'lg' >= 840vp PC)
  @State private winWidthVp: number = 1040;
  @State private bp: string = 'lg';

  // Hover & Batch State
  @State private hoveredInstId: string = '';
  @State private hoveredAppPkg: string = '';
  @State private batchMode: boolean = false;
  @State private selectedIds: string[] = [];

  // Half-Modal Sheet Visibility & Context
  @State private showCreateSheet: boolean = false;
  @State private showDeviceSettingsSheet: boolean = false;
  @State private showGmsRegisterSheet: boolean = false;
  @State private showBenchmarkSheet: boolean = false;
  @State private showAotPrecompileSheet: boolean = false;
  @State private showBackupSheet: boolean = false;
  @State private showGlobalSettingsSheet: boolean = false;
  @State private editingInstance: DeviceInstance | undefined = undefined;
  @State private appsBootCompleted: boolean = false;
  @State private phoneRuntimeFetching: boolean = false;

  // Live Runtime State
  @State private running: boolean = false;
  @State private paused: boolean = false;
  @State private wmAgentReady: boolean = false;
  @State private installingApk: boolean = false;
  @State private activeInstanceId: string = 'inst_0';
  @State private refreshRate: number = 120;
  @State private fps: number = 0;
  @State private cpuPercent: number = 0;
  @State private memMb: number = 0;
  @State private hostMemMb: number = 0;
  @State private gfxMemMb: number = 0;
  @State private memLimitMb: number = 4096;
  @State private activeProcs: number = 0;
  @State private gpuRenderer: string = '';
  @State private statusText: string = '';
  @State private cloningBusy: boolean = false;
  @State private stoppingBusy: boolean = false;
  @State private runningInstances: RunningInstanceBrief[] = [];
  @State private showSharedPoolSheet: boolean = false;
  @State private showFirmwareSheet: boolean = false;
  @State private fwHighlightId: string = '';
  @State private fwPromptDeviceName: string = '';
  @State private fwEpoch: number = 0;

  // Integrated Apps Center State
  @State private iconsDir: string = '';
  @State private loadingApps: boolean = false;
  @State private searchQuery: string = '';
  @State private appFilter: string = 'all';
  @State private pinnedIds: string[] = [];
  @State private prefEpoch: number = 0;
  @State private aotPrecompileActive: boolean = false;
  @State private aotProgressPct: number = 0;
  @State private aotCurrentTask: string = '';
  @State private aotBatchDone: number = 0;
  @State private aotBatchTotal: number = 0;
  @State private aotAutoCompilePkg: string = '';
  @State private aotAutoCompileLabel: string = '';

  // Lightweight Rename Dialog Controller
  private renameDialogCtrl: CustomDialogController | null = null;

  private pollTimer: number = -1;
  private gallerySyncTick: number = 0;
  private lastLaunchSeq: number = 0;
  private lastExecDenyCount: number = 0;
  private lastExecDenyToastMs: number = 0;
  private appsFetchedOnce: boolean = false;
  private pendingAppsRefresh: boolean = false;
  private pendingAppsForceIcons: boolean = false;
  private lastAppsRefreshMs: number = 0;
  private appsRetryTimer: number = -1;
  private svboxPath: string = '';
  private androidDir: string = '';

  private runAnimated(curve: ICurve, duration: number, fn: () => void): void {
    try {
      this.getUIContext().animateTo({ duration: duration, curve: curve }, fn);
    } catch (_e) {
      fn();
    }
  }

  private showToast(msg: string): void {
    try {
      const dur: number = msg.length > 36 ? 4500 : 2400;
      this.getUIContext().getPromptAction().showToast({ message: msg, duration: dur });
    } catch (_e) {
    }
  }

  private getSandboxTempDir(): string {
    const dir: string | undefined = AppStorage.get<string>('sandboxTempDir');
    return dir && dir.length > 0 ? dir : '/data/storage/el2/base/haps/entry/temp';
  }

  private getSandboxFilesDir(): string {
    const dir: string | undefined = AppStorage.get<string>('sandboxFilesDir');
    return dir && dir.length > 0 ? dir : '/data/storage/el2/base/haps/entry/files';
  }

  private openAotPrecompileSheet(inst?: DeviceInstance, autoPkg: string = '', autoLabel: string = ''): void {
    this.editingInstance = inst ?? this.getInstanceById(this.activeInstanceId) ?? this.instances[0];
    this.aotAutoCompilePkg = autoPkg;
    this.aotAutoCompileLabel = autoLabel;
    this.showAotPrecompileSheet = true;
  }

  private readDaemonAotStatusJson(instId: string): string {
    const path: string = `${this.getSandboxTempDir()}/svbox-inst-${instId}/ipc/aot_status.json`;
    try {
      if (!fileIo.accessSync(path)) return '';
      const st: fileIo.Stat = fileIo.statSync(path);
      const sz: number = Math.min(st.size, 32768);
      if (sz <= 0) return '';
      const f: fileIo.File = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
      try {
        const buf: ArrayBuffer = new ArrayBuffer(sz);
        const n: number = fileIo.readSync(f.fd, buf);
        if (n <= 0) return '';
        const bytes: Uint8Array = new Uint8Array(buf, 0, n);
        let s: string = '';
        for (let i: number = 0; i < bytes.length; i++) {
          s += String.fromCharCode(bytes[i]);
        }
        return s;
      } finally {
        fileIo.closeSync(f);
      }
    } catch (_e) {
      return '';
    }
  }

  private reloadInstances(animated: boolean = false): void {
    const filesDir: string = this.getSandboxFilesDir();
    const nextList: DeviceInstance[] = instanceManager.getSorted(filesDir, this.sortBy);
    if (animated) {
      this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_MEDIUM, () => {
        this.instances = nextList;
      });
    } else {
      this.instances = nextList;
    }
  }

  private getInstanceById(id: string): DeviceInstance | undefined {
    for (let i: number = 0; i < this.instances.length; i++) {
      if (this.instances[i].id === id) return this.instances[i];
    }
    return undefined;
  }

  private findRunningInstance(id: string): RunningInstanceBrief | undefined {
    for (let i: number = 0; i < this.runningInstances.length; i++) {
      if (this.runningInstances[i].instanceId === id && this.runningInstances[i].running) {
        return this.runningInstances[i];
      }
    }
    return undefined;
  }

  private isInstancePaused(id: string): boolean {
    const r: RunningInstanceBrief | undefined = this.findRunningInstance(id);
    if (r) return r.paused;
    return this.activeInstanceId === id ? this.paused : false;
  }

  private isInstanceWmReady(id: string): boolean {
    const r: RunningInstanceBrief | undefined = this.findRunningInstance(id);
    if (r) return r.wmAgentReady;
    return this.activeInstanceId === id ? this.wmAgentReady : false;
  }

  private getInstanceFps(id: string): number {
    const r: RunningInstanceBrief | undefined = this.findRunningInstance(id);
    if (r) return r.fps;
    return this.activeInstanceId === id ? this.fps : 0;
  }

  private getInstanceMemMb(id: string): number {
    const r: RunningInstanceBrief | undefined = this.findRunningInstance(id);
    if (r) return r.memMb;
    return this.activeInstanceId === id ? this.memMb : 0;
  }

  private getLocalizedDeviceFormLabel(): string {
    const f: DeviceFormFactor = getDeviceFormFactor();
    let base: string = tr('HarmonyOS 手机', 'HarmonyOS Phone', this.appLang);
    if (f === 'pc') {
      base = tr('HarmonyOS 电脑', 'HarmonyOS PC', this.appLang);
    } else if (f === 'tablet') {
      base = isSystemFreeformWindow()
        ? tr('HarmonyOS 平板 · 自由多窗', 'HarmonyOS Tablet · Freeform', this.appLang)
        : tr('HarmonyOS 平板', 'HarmonyOS Tablet', this.appLang);
    } else if (f === 'foldable') {
      base = isFoldableExpanded()
        ? tr('HarmonyOS 折叠屏 · 展开态', 'HarmonyOS Foldable · Expanded', this.appLang)
        : tr('HarmonyOS 折叠屏', 'HarmonyOS Foldable', this.appLang);
    }
    const tier: string = this.hostCap?.executionTier ?? '';
    if (tier === 'hybrid_jit' || tier === 'tier1s_signed_hsp') {
      const badge: string = formatExecutionTierBadge(this.hostCap, this.appLang);
      if (badge.length > 0) {
        return `${base} · ${badge}`;
      }
    }
    return base;
  }

  private getFooterStatusText(): string {
    const raw: string = this.statusText.trim();
    if (raw.length === 0 || raw === 'Idle' || raw === '就绪' || raw === 'Ready') {
      return tr('就绪', 'Ready', this.appLang);
    }
    const low: string = raw.toLowerCase();
    if (low.includes('booting') || low.includes('zygote') || low.includes('linkerconfig') ||
        low.includes('propd') || low.includes('sigstop') || low.includes('launcher3')) {
      return localizeRuntimeStatus(raw, this.running, this.wmAgentReady, this.paused, this.appLang);
    }
    return raw;
  }

  private async togglePauseInstance(inst: DeviceInstance): Promise<void> {
    const instPaused: boolean = this.isInstancePaused(inst.id);
    const nextPaused: boolean = !instPaused;
    try {
      await native.daemonSetPausedAsync(inst.id, nextPaused);
      this.refreshRunningInstances();
      this.showToast(nextPaused
        ? tr(`已暂停「${inst.name}」`, `Paused "${inst.name}"`, this.appLang)
        : tr(`已恢复「${inst.name}」`, `Resumed "${inst.name}"`, this.appLang));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'daemonSetPausedAsync failed: %{public}s', String(e));
      this.showToast(tr('切换暂停状态失败，请重试', 'Failed to toggle pause state, please retry', this.appLang));
    }
  }

  private findEmbedSlot(id: string): EmbedWorkbenchSlot | undefined {
    for (let i: number = 0; i < this.embedSlots.length; i++) {
      if (this.embedSlots[i].instanceId === id) {
        return this.embedSlots[i];
      }
    }
    return undefined;
  }

  private isInstanceRunning(inst: DeviceInstance): boolean {
    if (this.findRunningInstance(inst.id) !== undefined) {
      return true;
    }
    if (this.findEmbedSlot(inst.id) !== undefined) {
      return true;
    }
    return this.running && this.activeInstanceId === inst.id;
  }

  private getRunningInstanceIds(): string[] {
    const ids: string[] = [];
    for (let i: number = 0; i < this.instances.length; i++) {
      if (this.isInstanceRunning(this.instances[i])) {
        ids.push(this.instances[i].id);
      }
    }
    return ids;
  }

  private getRunningInstanceCount(): number {
    return this.getRunningInstanceIds().length;
  }

  private buildRunningMemSummaries(): RunningMemSummary[] {
    const out: RunningMemSummary[] = [];
    const seen: Set<string> = new Set<string>();
    for (let i: number = 0; i < this.runningInstances.length; i++) {
      const r: RunningInstanceBrief = this.runningInstances[i];
      if (!r.running) continue;
      seen.add(r.instanceId);
      const inst: DeviceInstance | undefined = this.getInstanceById(r.instanceId);
      const cfgMb: number = (r.configuredMemMb && r.configuredMemMb > 0)
        ? r.configuredMemMb
        : (inst ? inst.memLimitMb : 2048);
      out.push({ instanceId: r.instanceId, running: true, configuredMemMb: cfgMb });
    }
    for (let i: number = 0; i < this.embedSlots.length; i++) {
      const sl: EmbedWorkbenchSlot = this.embedSlots[i];
      if (seen.has(sl.instanceId)) continue;
      seen.add(sl.instanceId);
      const inst: DeviceInstance | undefined = this.getInstanceById(sl.instanceId);
      out.push({ instanceId: sl.instanceId, running: true, configuredMemMb: inst ? inst.memLimitMb : 2048 });
    }
    if (this.running && this.activeInstanceId.length > 0 && !seen.has(this.activeInstanceId)) {
      const inst: DeviceInstance | undefined = this.getInstanceById(this.activeInstanceId);
      out.push({ instanceId: this.activeInstanceId, running: true, configuredMemMb: inst ? inst.memLimitMb : this.memLimitMb });
    }
    return out;
  }

  private checkBudgetBeforeStart(inst: DeviceInstance): boolean {
    if (supportsConcurrentRunning()) {
      this.refreshRunningInstances();
    }
    const cap: HostCapabilityInfo = getHostCapability(this.getSandboxFilesDir());
    this.hostCap = cap;
    const runningList: RunningMemSummary[] = this.buildRunningMemSummaries();
    const res: MemoryBudgetCheckResult = checkLaunchMemoryBudget(runningList, inst.memLimitMb, cap);
    if (!res.allowed) {
      this.getUIContext().showAlertDialog({
        title: tr('无法启动新设备', 'Cannot Start Device', this.appLang),
        message: res.reason,
        confirm: { value: tr('我知道了', 'OK', this.appLang), action: () => {} }
      });
      return false;
    }
    return true;
  }

  private openEmbeddedWorkbenchSlot(inst: DeviceInstance): void {
    const existing: EmbedWorkbenchSlot | undefined = this.findEmbedSlot(inst.id);
    if (existing) {
      this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => {
        this.activeWorkbenchTab = inst.id;
      });
      return;
    }
    let freeIdx: number = -1;
    for (let idx: number = 0; idx < 4; idx++) {
      let used: boolean = false;
      for (let j: number = 0; j < this.embedSlots.length; j++) {
        if (this.embedSlots[j].slotIdx === idx) {
          used = true;
          break;
        }
      }
      if (!used) {
        freeIdx = idx;
        break;
      }
    }
    if (freeIdx < 0) {
      this.openEmulatorWindow(inst);
      return;
    }
    const next: EmbedWorkbenchSlot[] = this.embedSlots.slice();
    next.push({
      slotIdx: freeIdx,
      abilityName: `EmuEmbedSlot${freeIdx}`,
      instanceId: inst.id,
      name: inst.name,
      resKey: inst.resolutionKey,
    });
    this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_SHORT, () => {
      this.embedSlots = next;
      this.activeWorkbenchTab = inst.id;
    });
  }

  private closeEmbeddedWorkbenchSlot(instId: string): void {
    const next: EmbedWorkbenchSlot[] = [];
    for (let i: number = 0; i < this.embedSlots.length; i++) {
      if (this.embedSlots[i].instanceId !== instId) {
        next.push(this.embedSlots[i]);
      }
    }
    this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_SHORT, () => {
      this.embedSlots = next;
      if (this.activeWorkbenchTab === instId) {
        this.activeWorkbenchTab = next.length > 0 ? next[0].instanceId : 'manager';
        if (this.activeWorkbenchTab === 'manager') {
          this.workbenchFullscreen = false;
        }
      }
    });
  }

  private handleEmbeddedSlotError(slot: EmbedWorkbenchSlot): void {
    hilog.warn(0x0000, TAG, 'EmbeddedComponent slot %{public}s failed, falling back to EmulatorWindowAbility', slot.abilityName);
    this.closeEmbeddedWorkbenchSlot(slot.instanceId);
    const inst: DeviceInstance | undefined = this.getInstanceById(slot.instanceId);
    if (inst) {
      this.openEmulatorWindow(inst);
    }
  }

  private onRequestedNavSeq(): void {
    const req: string | undefined = AppStorage.get<string>('requestedNav');
    if (req === 'wall' || req === 'apps' || req === 'devices') {
      this.switchNavAnimated(req);
    }
  }

  private handleRequestedWallStart(): void {
    const raw: string | undefined = AppStorage.get<string>('requestedWallStart');
    if (!raw || raw.length === 0) return;
    AppStorage.setOrCreate<string>('requestedWallStart', '');
    if (raw === 'all') {
      this.batchStartMultiOpenWall();
      return;
    }
    const ids: string[] = raw.split(',');
    for (let i: number = 0; i < ids.length; i++) {
      const id: string = ids[i].trim();
      if (id.length === 0) continue;
      const target: DeviceInstance | undefined = this.getInstanceById(id);
      if (target) {
        setTimeout(() => {
          this.startIntoMultiOpenWall(target);
        }, i * 600);
      }
    }
  }

  private onRequestedWallStartSeq(): void {
    this.handleRequestedWallStart();
  }

  private onOpenGlobalSettingsSeq(): void {
    if (this.openGlobalSettingsSeq > 0) {
      this.openGlobalSettingsSheet();
    }
  }

  private onIncomingShareToastSeq(): void {
    const msg: string = AppStorage.get<string>('incomingShareToast') ?? '';
    if (msg.length > 0) {
      this.showToast(msg);
    }
  }

  private async importFilesToDevice(inst: DeviceInstance): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const dstDir: string = `${this.getSandboxFilesDir()}/${inst.dataSubdir}/data/media/0/Download/HarmonyShare`;
      const imported: string[] = await importMultipleFilesToDir(ctx, dstDir, 12);
      if (imported.length === 0) return;
      if (this.isInstanceRunning(inst)) {
        const tmpOut: string = `${this.getSandboxTempDir()}/scan_${Date.now()}.txt`;
        let cmds: string = '';
        for (let i: number = 0; i < imported.length; i++) {
          const safe: string = imported[i].replace(/"/g, '');
          cmds += `am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file:///sdcard/Download/HarmonyShare/${safe}" >/dev/null 2>&1; `;
        }
        native.daemonRunGuestCmdAsync(inst.id, cmds, tmpOut).catch(() => {});
      }
      this.showToast(tr(
        `已导入 ${imported.length} 个文件至 Download/HarmonyShare`,
        `Imported ${imported.length} file(s) to Download/HarmonyShare`,
        this.appLang
      ));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'importFilesToDevice warn: %{public}s', String(e));
    }
  }

  private async importPhotosToDevice(inst: DeviceInstance): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const dstDir: string = `${this.getSandboxFilesDir()}/${inst.dataSubdir}/data/media/0/Pictures/HarmonyShare`;
      const imported: string[] = await pickPhotosToDir(ctx, dstDir, 12);
      if (imported.length === 0) return;
      if (this.isInstanceRunning(inst)) {
        const tmpOut: string = `${this.getSandboxTempDir()}/scan_${Date.now()}.txt`;
        let cmds: string = '';
        for (let i: number = 0; i < imported.length; i++) {
          const safe: string = imported[i].replace(/"/g, '');
          cmds += `am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file:///sdcard/Pictures/HarmonyShare/${safe}" >/dev/null 2>&1; `;
        }
        native.daemonRunGuestCmdAsync(inst.id, cmds, tmpOut).catch(() => {});
      }
      this.showToast(tr(
        `已导入 ${imported.length} 项媒体至 Pictures/HarmonyShare`,
        `Imported ${imported.length} photo/video(s) to Pictures/HarmonyShare`,
        this.appLang
      ));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'importPhotosToDevice warn: %{public}s', String(e));
    }
  }

  private getFusionInstance(): DeviceInstance | undefined {
    const fid: string = this.globalSettings.fusionDeviceId;
    if (fid && fid.length > 0) {
      return this.getInstanceById(fid);
    }
    return undefined;
  }

  private refreshRunningInstances(): void {
    try {
      const list: DaemonRuntimeStatus[] = daemonClient.listRunning();
      this.daemonStatuses = list;
      const mapped: RunningInstanceBrief[] = [];
      for (let i: number = 0; i < list.length; i++) {
        const d: DaemonRuntimeStatus = list[i];
        const inst: DeviceInstance | undefined = this.getInstanceById(d.instanceId);
        const brief: RunningInstanceBrief = {
          instanceId: d.instanceId,
          hostPid: d.pid,
          running: d.running,
          paused: d.paused,
          wmAgentReady: d.wmAgentReady,
          fps: d.fps,
          adbPort: inst ? inst.adbPort : 5555,
          memMb: d.containerRssMb,
          configuredMemMb: inst ? inst.memLimitMb : 2048,
          cpuPct: d.appCpu,
          activeProcs: d.activeProcs,
          statusText: d.status,
        };
        mapped.push(brief);
      }
      this.runningInstances = mapped;
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      backgroundKeepAlive.syncKeepAlive(ctx, mapped.length);
    } catch (_e) {
    }
  }

  private isSelected(id: string): boolean {
    return this.selectedIds.indexOf(id) >= 0;
  }

  private toggleSelection(id: string): void {
    const idx: number = this.selectedIds.indexOf(id);
    if (idx >= 0) {
      const next: string[] = [];
      for (let i: number = 0; i < this.selectedIds.length; i++) {
        if (this.selectedIds[i] !== id) next.push(this.selectedIds[i]);
      }
      this.selectedIds = next;
    } else {
      const next: string[] = this.selectedIds.slice();
      next.push(id);
      this.selectedIds = next;
    }
  }

  private toggleSelectAll(): void {
    if (this.selectedIds.length === this.instances.length) {
      this.selectedIds = [];
    } else {
      const all: string[] = [];
      for (let i: number = 0; i < this.instances.length; i++) {
        all.push(this.instances[i].id);
      }
      this.selectedIds = all;
    }
  }

  aboutToAppear(): void {
    const filesDir: string = this.getSandboxFilesDir();
    const gs: GlobalSettings = instanceManager.getGlobalSettings(filesDir);
    this.globalSettings = gs;
    this.sortBy = gs.sortBy;
    this.viewMode = gs.viewMode;
    this.hostCap = getHostCapability(filesDir);
    this.reloadInstances(false);

    this.iconsDir = native.getIconsDir();
    this.lastLaunchSeq = AppStorage.get<number>('launchSeq') ?? 0;
    this.refreshPinnedShortcuts();

    const reqInstId: string | undefined = AppStorage.get<string>('requestedInstanceId');
    const primary: DeviceInstance | undefined =
      (reqInstId && reqInstId.length > 0 ? this.getInstanceById(reqInstId) : undefined) ??
      this.getInstanceById('inst_0') ?? this.instances[0];
    if (reqInstId && reqInstId.length > 0) {
      AppStorage.setOrCreate<string>('requestedInstanceId', '');
    }
    this.loadOfflineAppsForInstance(primary);
    if (primary) {
      let dirty: boolean = false;
      const rawGpu: string | undefined = AppStorage.get<string>('gpuMode');
      if (rawGpu === 'swiftshader' || rawGpu === 'gles' || rawGpu === 'vulkan') {
        primary.gpuMode = rawGpu;
        dirty = true;
      }
      const rawRes: string | undefined = AppStorage.get<string>('resolution');
      if (rawRes && rawRes.length > 0) {
        const p: ResolutionPresetItem = findPresetByKey(rawRes);
        primary.resolutionKey = p.key;
        primary.width = p.w;
        primary.height = p.h;
        dirty = true;
      }
      const rawHz: number | undefined = AppStorage.get<number>('refreshRate');
      if (rawHz === 60 || rawHz === 90 || rawHz === 120) {
        primary.refreshRate = rawHz;
        dirty = true;
      }
      const reqUi: string | undefined = AppStorage.get<string>('requestedUiMode');
      if (reqUi === 'emulator' || reqUi === 'multiwindow') {
        primary.runMode = (reqUi === 'multiwindow' && supportsFreeformAppWindow(this.hostCap)) ? 'multiwindow' : 'emulator';
        AppStorage.setOrCreate<string>('requestedUiMode', '');
        dirty = true;
      }
      const reqHost: string | undefined = AppStorage.get<string>('requestedDisplayHost');
      if (reqHost === 'embedded' || reqHost === 'standalone') {
        primary.displayHost = (reqHost === 'embedded' && supportsMultiOpenWall(this.hostCap)) ? 'embedded' : 'standalone';
        AppStorage.setOrCreate<string>('requestedDisplayHost', '');
        dirty = true;
      }
      const reqRoot: string | undefined = AppStorage.get<string>('requestedEnableRoot');
      if (reqRoot === 'true' || reqRoot === 'false') {
        primary.enableRoot = (reqRoot === 'true');
        AppStorage.setOrCreate<string>('requestedEnableRoot', '');
        dirty = true;
      }
      const reqSyscall: string | undefined = AppStorage.get<string>('requestedSyscallMode');
      if (reqSyscall === 'adaptive' || reqSyscall === 'pure_seccomp' ||
          reqSyscall === 'hybrid' || reqSyscall === 'inline') {
        primary.syscallMode = reqSyscall;
        AppStorage.setOrCreate<string>('requestedSyscallMode', '');
        dirty = true;
      }
      const reqExecMode: string | undefined = AppStorage.get<string>('requestedExecutionMode');
      if (reqExecMode === 'native' || reqExecMode === 'native_wcm' || reqExecMode === 'wcm' ||
          reqExecMode === 'hybrid_jit' ||
          reqExecMode === 'no_accel' || reqExecMode === 'interpreter' || reqExecMode === 'no_jit' ||
          reqExecMode === 'auto' || reqExecMode === 'tier1_native' ||
          reqExecMode === 'tier1s_signed_hsp' ||
          reqExecMode === 'tier2_wasm_jit' || reqExecMode === 'tier2_wasm_nocache' ||
          reqExecMode === 'tier3_zero_jit') {
        primary.executionMode = (reqExecMode === 'native_wcm' || reqExecMode === 'wcm')
          ? 'native_wcm'
          : ((reqExecMode === 'no_accel' || reqExecMode === 'interpreter' || reqExecMode === 'no_jit')
            ? 'no_accel'
            : ((reqExecMode === 'hybrid_jit' || reqExecMode === 'tier2_wasm_jit' || reqExecMode === 'tier2_wasm_nocache')
              ? 'hybrid_jit' : 'native'));
        AppStorage.setOrCreate<string>('requestedExecutionMode', '');
        dirty = true;
      }
      const reqDiskGb: number | undefined = AppStorage.get<number>('requestedDiskLimitGb');
      if (reqDiskGb === 8 || reqDiskGb === 16 || reqDiskGb === 32 || reqDiskGb === 64 || reqDiskGb === 128) {
        primary.diskLimitGb = reqDiskGb;
        AppStorage.setOrCreate<number>('requestedDiskLimitGb', 0);
        dirty = true;
      }
      const reqMemMb: number | undefined = AppStorage.get<number>('requestedMemLimitMb');
      if (reqMemMb && reqMemMb >= 1024 && reqMemMb <= 32768) {
        primary.memLimitMb = reqMemMb;
        AppStorage.setOrCreate<number>('requestedMemLimitMb', 0);
        dirty = true;
      }
      const reqGms: string | undefined = AppStorage.get<string>('requestedEnableGms');
      if (reqGms === 'true' || reqGms === 'false') {
        primary.enableGms = (reqGms === 'true');
        primary.gmsMode = primary.enableGms ? 'full' : 'none';
        AppStorage.setOrCreate<string>('requestedEnableGms', '');
        dirty = true;
      }
      if (dirty) {
        instanceManager.updateInstance(filesDir, primary);
        this.reloadInstances(false);
      }
      AppStorage.setOrCreate<number>('refreshRate', primary.refreshRate);

      notificationBridge.setEnabled(this.globalSettings.bridgeNotifications !== false);

      // On mobile phone (not tablet), land on devices list unless offline apps exist and fusion mode is bound
      if (!supportsConcurrentRunning() && !AppStorage.get<string>('autoStart') && this.appList.length > 0 && this.globalSettings.fusionDeviceId.length > 0) {
        this.activeNav = 'apps';
      }

      const initNav: string | undefined = AppStorage.get<string>('requestedNav');
      if (initNav === 'wall' || initNav === 'apps' || initNav === 'devices') {
        this.activeNav = initNav;
        AppStorage.setOrCreate<string>('requestedNav', '');
      }

      const initWall: string | undefined = AppStorage.get<string>('requestedWallStart');
      const autoStart: string | undefined = AppStorage.get<string>('autoStart');
      if (initWall && initWall.length > 0) {
        setTimeout(() => {
          this.handleRequestedWallStart();
        }, 260);
      } else if (autoStart === 'bootanim' || autoStart === 'full') {
        setTimeout(() => {
          this.startDeviceInstance(primary, autoStart);
        }, 260);
      } else if (this.globalSettings.autoStartFusionOnLaunch && this.globalSettings.fusionDeviceId.length > 0) {
        const fusionTarget: DeviceInstance | undefined = this.getFusionInstance();
        if (fusionTarget && this.isInstanceFirmwareReady(fusionTarget)) {
          setTimeout(() => {
            if (!daemonClient.isRunning(fusionTarget.id)) {
              this.startDeviceInstance(fusionTarget, 'full');
            }
          }, 320);
        }
      } else if (this.globalSettings.autoBootDefault) {
        setTimeout(() => {
          if (!daemonClient.isRunning(primary.id)) {
            this.startDeviceInstance(primary, 'full');
          }
        }, 320);
      }
    }

    registerCrossAppLaunchHandler((pkg: string, comp: string, label: string, taskId: number): void => {
      this.openAndroidAppWindow(pkg, comp, label, taskId);
    });

    this.pollTimer = setInterval(() => {
      this.pollRuntime();
    }, 500);
  }

  aboutToDisappear(): void {
    if (this.pollTimer !== -1) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
    if (this.appsRetryTimer !== -1) {
      clearTimeout(this.appsRetryTimer);
      this.appsRetryTimer = -1;
    }
  }

  private pollRuntime(): void {
    try {
      const seq: number = AppStorage.get<number>('launchSeq') ?? 0;
      if (seq > this.lastLaunchSeq) {
        this.lastLaunchSeq = seq;
        const reqInstId: string | undefined = AppStorage.get<string>('requestedInstanceId');
        if (reqInstId && reqInstId.length > 0) {
          AppStorage.setOrCreate<string>('requestedInstanceId', '');
        }
        const target: DeviceInstance | undefined =
          (reqInstId && reqInstId.length > 0 ? this.getInstanceById(reqInstId) : undefined) ??
          this.getInstanceById(this.activeInstanceId) ?? this.instances[0];
        if (target) {
          const reqUi2: string | undefined = AppStorage.get<string>('requestedUiMode');
          if (reqUi2 === 'emulator' || reqUi2 === 'multiwindow') {
            target.runMode = (reqUi2 === 'multiwindow' && supportsFreeformAppWindow(this.hostCap)) ? 'multiwindow' : 'emulator';
            AppStorage.setOrCreate<string>('requestedUiMode', '');
          }
          const reqHost2: string | undefined = AppStorage.get<string>('requestedDisplayHost');
          if (reqHost2 === 'embedded' || reqHost2 === 'standalone') {
            target.displayHost = (reqHost2 === 'embedded' && supportsMultiOpenWall(this.hostCap)) ? 'embedded' : 'standalone';
            AppStorage.setOrCreate<string>('requestedDisplayHost', '');
          }
          const reqGpu: string | undefined = AppStorage.get<string>('gpuMode');
          if (reqGpu === 'swiftshader' || reqGpu === 'gles' || reqGpu === 'vulkan') {
            target.gpuMode = reqGpu;
            AppStorage.setOrCreate<string>('gpuMode', '');
          }
          const reqRes: string | undefined = AppStorage.get<string>('resolution');
          if (reqRes && reqRes.length > 0) {
            const p: ResolutionPresetItem = findPresetByKey(reqRes);
            target.resolutionKey = p.key;
            target.width = p.w;
            target.height = p.h;
            AppStorage.setOrCreate<string>('resolution', '');
          }
          const reqHz: number | undefined = AppStorage.get<number>('requestedRefreshRate');
          if (reqHz === 60 || reqHz === 90 || reqHz === 120) {
            target.refreshRate = reqHz;
            AppStorage.setOrCreate<number>('requestedRefreshRate', 0);
          }
          const reqSyscall: string | undefined = AppStorage.get<string>('requestedSyscallMode');
          if (reqSyscall === 'adaptive' || reqSyscall === 'pure_seccomp' ||
              reqSyscall === 'hybrid' || reqSyscall === 'inline') {
            target.syscallMode = reqSyscall;
            AppStorage.setOrCreate<string>('requestedSyscallMode', '');
          }
          const reqExecMode: string | undefined = AppStorage.get<string>('requestedExecutionMode');
          if (reqExecMode === 'native' || reqExecMode === 'native_wcm' || reqExecMode === 'wcm' ||
              reqExecMode === 'hybrid_jit' ||
              reqExecMode === 'no_accel' || reqExecMode === 'interpreter' || reqExecMode === 'no_jit' ||
              reqExecMode === 'auto' || reqExecMode === 'tier1_native' ||
              reqExecMode === 'tier1s_signed_hsp' ||
              reqExecMode === 'tier2_wasm_jit' || reqExecMode === 'tier2_wasm_nocache' ||
              reqExecMode === 'tier3_zero_jit') {
            target.executionMode = (reqExecMode === 'native_wcm' || reqExecMode === 'wcm')
              ? 'native_wcm'
              : ((reqExecMode === 'no_accel' || reqExecMode === 'interpreter' || reqExecMode === 'no_jit')
                ? 'no_accel'
                : ((reqExecMode === 'hybrid_jit' || reqExecMode === 'tier2_wasm_jit' || reqExecMode === 'tier2_wasm_nocache')
                  ? 'hybrid_jit' : 'native'));
            AppStorage.setOrCreate<string>('requestedExecutionMode', '');
          }
          const reqDiskGb: number | undefined = AppStorage.get<number>('requestedDiskLimitGb');
          if (reqDiskGb === 8 || reqDiskGb === 16 || reqDiskGb === 32 || reqDiskGb === 64 || reqDiskGb === 128) {
            target.diskLimitGb = reqDiskGb;
            AppStorage.setOrCreate<number>('requestedDiskLimitGb', 0);
          }
          const reqMemMb: number | undefined = AppStorage.get<number>('requestedMemLimitMb');
          if (reqMemMb && reqMemMb >= 1024 && reqMemMb <= 32768) {
            target.memLimitMb = reqMemMb;
            AppStorage.setOrCreate<number>('requestedMemLimitMb', 0);
          }
          const reqGms: string | undefined = AppStorage.get<string>('requestedEnableGms');
          if (reqGms === 'true' || reqGms === 'false') {
            target.enableGms = (reqGms === 'true');
            target.gmsMode = target.enableGms ? 'full' : 'none';
            AppStorage.setOrCreate<string>('requestedEnableGms', '');
          }
          instanceManager.updateInstance(this.getSandboxFilesDir(), target);
          this.reloadInstances(false);

          const mode: string | undefined = AppStorage.get<string>('autoStart');
          if (mode === 'bootanim' || mode === 'full') {
            this.startDeviceInstance(target, mode);
          } else if (mode === 'restart') {
            this.running = false;
            daemonClient.stopInstance(target.id).then(() => {
              this.startDeviceInstance(target, 'full');
            }).catch(() => {
              this.startDeviceInstance(target, 'full');
            });
          }
        }
      }

      const reqUi: string | undefined = AppStorage.get<string>('requestedUiMode');
      if (reqUi === 'emulator') {
        AppStorage.setOrCreate<string>('requestedUiMode', '');
        const act: DeviceInstance | undefined = this.getInstanceById(this.activeInstanceId) ?? this.instances[0];
        if (act) this.openEmulatorWindow(act);
      } else if (reqUi === 'multiwindow') {
        AppStorage.setOrCreate<string>('requestedUiMode', '');
      }

      const entryFg: boolean = AppStorage.get<boolean>('entryForeground') ?? true;
      this.refreshRunningInstances();

      // Ensure Android SAF/PhotoPicker bridge state matches GlobalSettings once wmAgentReady
      const safEnabled: boolean = this.globalSettings.enableSafBridge !== false;
      for (let i: number = 0; i < this.daemonStatuses.length; i++) {
        if (this.daemonStatuses[i].running && this.daemonStatuses[i].wmAgentReady) {
          syncSafBridgeForInstance(this.daemonStatuses[i].instanceId, safEnabled);
        }
      }

      // Periodic one-way gallery sync (Android Screenshots/DCIM -> HarmonyOS Gallery, opt-in)
      this.gallerySyncTick += 1;
      if (this.gallerySyncTick % 8 === 0 && this.globalSettings.autoSyncGallery === true && this.runningInstances.length > 0) {
        const subdirs: string[] = [];
        for (let i: number = 0; i < this.runningInstances.length; i++) {
          const rInst: DeviceInstance | undefined = this.getInstanceById(this.runningInstances[i].instanceId);
          if (rInst && rInst.dataSubdir.length > 0) {
            subdirs.push(rInst.dataSubdir);
          }
        }
        if (subdirs.length > 0) {
          try {
            const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
            gallerySyncManager.scanAndSyncOnce(ctx, this.getSandboxFilesDir(), subdirs).catch(() => {});
          } catch (_e) {
          }
        }
      }

      // Track primary/fusion daemon status for top telemetry bar, Apps page, and Notification Bridge
      const fusionId: string = this.globalSettings.fusionDeviceId;
      const focusId: string = (fusionId && fusionId.length > 0 && daemonClient.isRunning(fusionId))
        ? fusionId
        : (this.daemonStatuses.length > 0 ? this.daemonStatuses[0].instanceId : (fusionId.length > 0 ? fusionId : this.activeInstanceId));
      const st: DaemonRuntimeStatus = daemonClient.getStatus(focusId, entryFg);
      const runningChanged: boolean = st.running !== this.running;
      if (runningChanged) {
        this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_SHORT, () => {
          this.running = st.running;
          this.paused = st.paused;
          this.wmAgentReady = st.wmAgentReady;
        });
      } else {
        this.running = st.running;
        this.paused = st.paused;
        this.wmAgentReady = st.wmAgentReady;
      }
      this.fps = st.fps;
      if (st.running && st.instanceId.length > 0) {
        this.activeInstanceId = st.instanceId;
      }
      if (st.running && (st.refreshRate === 30 || st.refreshRate === 45 || st.refreshRate === 60 ||
           st.refreshRate === 90 || st.refreshRate === 120)) {
        this.refreshRate = st.refreshRate;
        AppStorage.setOrCreate<number>('refreshRate', this.refreshRate);
      }
      this.cpuPercent = st.systemCpu;
      this.memMb = st.containerRssMb;
      this.hostMemMb = st.hostRssMb;
      this.gfxMemMb = st.graphicsMemMb;
      this.activeProcs = st.activeProcs;
      this.gpuRenderer = st.gpuRenderer;
      if (st.running) {
        this.statusText = localizeRuntimeStatus(st.status, st.running, st.wmAgentReady, st.paused, this.appLang);
        try {
          const targetAotId: string = st.instanceId.length > 0 ? st.instanceId : this.activeInstanceId;
          const daemonAotRaw: string = this.readDaemonAotStatusJson(targetAotId);
          if (daemonAotRaw.length > 2 && daemonAotRaw.trim().startsWith('{')) {
            const ao = JSON.parse(daemonAotRaw) as Record<string, Object>;
            this.aotPrecompileActive = ao['active'] === true || (typeof ao['queuePending'] === 'number' && (ao['queuePending'] as number) > 0);
            const ov: number = typeof ao['overallPct'] === 'number' ? (ao['overallPct'] as number) : 0;
            const pr: number = typeof ao['progressPct'] === 'number' ? (ao['progressPct'] as number) : 0;
            this.aotProgressPct = ov > 0 ? ov : pr;
            this.aotBatchDone = typeof ao['batchDone'] === 'number' ? (ao['batchDone'] as number) : 0;
            this.aotBatchTotal = typeof ao['batchTotal'] === 'number' ? (ao['batchTotal'] as number) : 0;
            const ct: string = typeof ao['currentTask'] === 'string' ? (ao['currentTask'] as string) : '';
            const colon: number = ct.indexOf(':');
            this.aotCurrentTask = (colon >= 0 && colon + 1 < ct.length) ? ct.substring(colon + 1) : ct;
          } else {
            this.aotPrecompileActive = false;
          }
          const hjRaw: string = native.getHybridJitStats();
          if (hjRaw && hjRaw.length > 2) {
            const hj = JSON.parse(hjRaw) as Record<string, Object>;
            if (!this.aotPrecompileActive && hj['aotPrecompileActive'] === true) {
              this.aotPrecompileActive = true;
              this.aotProgressPct = typeof hj['aotOverallPct'] === 'number'
                ? (hj['aotOverallPct'] as number)
                : (typeof hj['aotProgressPct'] === 'number' ? (hj['aotProgressPct'] as number) : 0);
              this.aotCurrentTask = typeof hj['aotCurrentTask'] === 'string' ? (hj['aotCurrentTask'] as string) : '';
            }
            const cnt: number = typeof hj['deniedCount'] === 'number' ? (hj['deniedCount'] as number) : 0;
            const lastLib: string = typeof hj['lastDeniedLib'] === 'string' ? (hj['lastDeniedLib'] as string) : '';
            const curInst: DeviceInstance | undefined = this.instances.find((i: DeviceInstance) => i.id === this.activeInstanceId);
            const curExecMode: string = curInst ? (curInst.executionMode || 'native') : 'native';
            if (cnt > this.lastExecDenyCount && lastLib.length > 0) {
              this.lastExecDenyCount = cnt;
              if (curExecMode !== 'hybrid_jit' && !lastLib.startsWith('<')) {
                const nowMs: number = Date.now();
                if (nowMs - this.lastExecDenyToastMs > 5000) {
                  this.lastExecDenyToastMs = nowMs;
                  const slash: number = lastLib.lastIndexOf('/');
                  const base: string = slash >= 0 ? lastLib.substring(slash + 1) : lastLib;
                  this.showToast(tr(
                    `原生无 JIT 模式已拦截未签名库 ${base}（需要运行请切换「混合 JIT」）`,
                    `Native Zero-JIT blocked unsigned lib ${base} (switch to Hybrid JIT to run)`,
                    this.appLang
                  ));
                }
              }
            }
          }
        } catch (_hjErr) {
        }
      } else if (this.daemonStatuses.length > 0) {
        this.statusText = tr(
          `${this.daemonStatuses.length} 台设备运行中`,
          `${this.daemonStatuses.length} running`,
          this.appLang
        );
      } else {
        this.statusText = tr('就绪', 'Ready', this.appLang);
      }

      if (fusionId.length > 0 && daemonClient.isRunning(fusionId)) {
        const fSt: DaemonRuntimeStatus = (focusId === fusionId) ? st : daemonClient.getStatus(fusionId, false);
        if (fSt.wmAgentReady && !this.appsFetchedOnce) {
          this.appsFetchedOnce = true;
          this.refreshApps(true);
        }
        if (fSt.wmAgentReady) {
          this.drainFusionWmEvents(fusionId);
        }
      } else if (st.wmAgentReady) {
        if (!this.appsFetchedOnce) {
          this.appsFetchedOnce = true;
          this.refreshApps(true);
        }
        const evId: string = st.instanceId.length > 0 ? st.instanceId : this.resolveAppsDaemonId();
        if (evId.length > 0 && daemonClient.isRunning(evId)) {
          this.drainFusionWmEvents(evId);
        }
      }
      if (this.daemonStatuses.length === 0) {
        this.appsFetchedOnce = false;
        this.pendingAppsRefresh = false;
        if (this.appsRetryTimer !== -1) {
          clearTimeout(this.appsRetryTimer);
          this.appsRetryTimer = -1;
        }
      }
    } catch (_e) {
    }
  }

  private loadOfflineAppsForInstance(inst: DeviceInstance | undefined): void {
    const filesDir: string = this.getSandboxFilesDir();
    const subdir: string = inst ? inst.dataSubdir : 'userdata14';
    const cachedDir: string = getCachedIconsDir(filesDir, subdir);
    if (this.iconsDir.length === 0) {
      this.iconsDir = cachedDir;
    }
    const cached: AndroidAppItem[] = loadCachedAppList(filesDir, subdir);
    if (cached.length > 0) {
      this.appList = cached;
      AppStorage.setOrCreate<AndroidAppItem[]>('androidApps', cached);
    }
  }

  private resolveAppsDaemonId(): string {
    const fid: string = this.globalSettings.fusionDeviceId;
    if (fid && fid.length > 0 && daemonClient.isRunning(fid)) {
      return fid;
    }
    if (daemonClient.isRunning(this.activeInstanceId)) {
      return this.activeInstanceId;
    }
    if (this.daemonStatuses.length > 0) {
      return this.daemonStatuses[0].instanceId;
    }
    return fid && fid.length > 0 ? fid : 'inst_0';
  }

  private isSameAppList(a: AndroidAppItem[], b: AndroidAppItem[]): boolean {
    if (a.length !== b.length) return false;
    for (let i: number = 0; i < a.length; i++) {
      const x: AndroidAppItem = a[i];
      const y: AndroidAppItem = b[i];
      if (x.packageName !== y.packageName ||
          x.component !== y.component ||
          x.label !== y.label ||
          x.iconFile !== y.iconFile ||
          x.isSystem !== y.isSystem) {
        return false;
      }
    }
    return true;
  }

  private scheduleAppsRetry(delayMs: number, forceIcons: boolean): void {
    if (this.appsRetryTimer !== -1) {
      clearTimeout(this.appsRetryTimer);
    }
    this.appsRetryTimer = setTimeout(() => {
      this.appsRetryTimer = -1;
      this.refreshApps(forceIcons);
    }, delayMs);
  }

  private async refreshApps(forceExtractIcons: boolean): Promise<void> {
    const targetId: string = this.resolveAppsDaemonId();
    const dSt: DaemonRuntimeStatus = daemonClient.getStatus(targetId, false);
    if (!dSt.wmAgentReady) return;
    if (this.loadingApps) {
      this.pendingAppsRefresh = true;
      if (forceExtractIcons) {
        this.pendingAppsForceIcons = true;
      }
      return;
    }
    this.loadingApps = true;
    try {
      const filesDir: string = this.getSandboxFilesDir();
      const targetInst: DeviceInstance | undefined =
        this.getInstanceById(targetId) ?? this.getInstanceById('inst_0') ?? this.instances[0];
      const runtimeIcons: string = native.daemonGetIconsDir(targetId);
      const nextIconsDir: string = runtimeIcons.length > 0
        ? runtimeIcons
        : getCachedIconsDir(filesDir, targetInst ? targetInst.dataSubdir : 'userdata14');
      if (nextIconsDir !== this.iconsDir) {
        this.iconsDir = nextIconsDir;
      }
      const raw: string = await native.daemonWmRpcAsync(targetId, forceExtractIcons ? 'LIST_APPS 1' : 'LIST_APPS 0');
      const rep: ListAppsReply = JSON.parse(raw) as ListAppsReply;
      if (rep.ok && rep.apps) {
        // Protect app center from transient Direct-Boot partial responses
        // (e.g. only Settings visible before User 0 finishes unlocking),
        // even when appList is empty on a fresh cold boot.
        if (rep.bootCompleted === false && rep.apps.length <= 2) {
          this.appsBootCompleted = false;
          hilog.warn(0x0000, TAG, 'Ignoring transient Direct-Boot app list (len=%{public}d, cached=%{public}d); retrying',
            rep.apps.length, this.appList.length);
          this.scheduleAppsRetry(1000, true);
          return;
        }
        this.appsBootCompleted = true;
        this.lastAppsRefreshMs = Date.now();
        if (!this.isSameAppList(this.appList, rep.apps)) {
          this.appList = rep.apps;
          AppStorage.setOrCreate<AndroidAppItem[]>('androidApps', rep.apps);
          saveCachedAppList(filesDir, targetInst ? targetInst.dataSubdir : 'userdata14', rep.apps);
        } else if (forceExtractIcons) {
          saveCachedAppList(filesDir, targetInst ? targetInst.dataSubdir : 'userdata14', rep.apps);
        }
      }
    } catch (err) {
      hilog.warn(0x0000, TAG, 'refreshApps error: %{public}s', String(err));
    } finally {
      this.loadingApps = false;
      if (this.pendingAppsRefresh) {
        const nextForce: boolean = this.pendingAppsForceIcons;
        this.pendingAppsRefresh = false;
        this.pendingAppsForceIcons = false;
        this.refreshApps(nextForce);
      }
    }
  }

  private async pickAndInstallOfflineApk(): Promise<void> {
    if (this.installingApk) return;
    const targetId: string = this.resolveAppsDaemonId();
    if (!daemonClient.isRunning(targetId)) {
      this.showToast(tr('请先启动目标 Android 设备，再安装本地 APK', 'Please start the target Android device before installing a local APK', this.appLang));
      return;
    }
    const activeInst: DeviceInstance | undefined =
      this.getInstanceById(targetId) ?? this.getInstanceById('inst_0') ?? this.instances[0];
    const filesDir: string = this.getSandboxFilesDir();
    const subdir: string = activeInst ? activeInst.dataSubdir : 'userdata14';

    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
      const opts: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
      opts.maxSelectNumber = 1;
      opts.fileSuffixFilters = [tr('Android 安装包|.apk', 'Android Package|.apk', this.appLang)];
      const uris: string[] = await docPicker.select(opts);
      if (!uris || uris.length === 0 || !uris[0]) {
        return;
      }
      const srcUri: string = uris[0];
      this.installingApk = true;
      this.showToast(tr('正在拷贝并安装本地 APK...', 'Copying and installing local APK...', this.appLang));

      const tmpDir: string = `${filesDir}/${subdir}/data/local/tmp`;
      try {
        fileIo.mkdirSync(tmpDir, true);
      } catch (_mk) {
      }
      const stageName: string = `_offline_${Date.now()}.apk`;
      const hostStagePath: string = `${tmpDir}/${stageName}`;
      const guestStagePath: string = `/data/local/tmp/${stageName}`;

      const inFile: fileIo.File = fileIo.openSync(srcUri, fileIo.OpenMode.READ_ONLY);
      const outFile: fileIo.File = fileIo.openSync(
        hostStagePath,
        fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
      );
      try {
        const chunk: ArrayBuffer = new ArrayBuffer(256 * 1024);
        let nread: number = fileIo.readSync(inFile.fd, chunk);
        while (nread > 0) {
          fileIo.writeSync(outFile.fd, chunk, { length: nread });
          nread = fileIo.readSync(inFile.fd, chunk);
        }
      } finally {
        fileIo.closeSync(outFile);
        fileIo.closeSync(inFile);
      }

      const res: string = await native.daemonInstallApkAsync(targetId, guestStagePath);
      if (res === 'OK') {
        this.showToast(tr('离线 APK 安装成功，正在后台预编译加速缓存...', 'APK installed, precompiling AOT cache in background...', this.appLang));
        try {
          const trigPath: string = `${this.getSandboxTempDir()}/svbox-inst-${targetId}/ipc/aot_trigger.cmd`;
          const tf: fileIo.File = fileIo.openSync(trigPath, fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY);
          try {
            fileIo.writeSync(tf.fd, 'compile-all\n');
          } finally {
            fileIo.closeSync(tf);
          }
        } catch (_aotErr) {
          try { native.sendAotControlCommand('compile-all'); } catch (_e2) {}
        }
        await this.refreshApps(true);
      } else {
        this.showToast(tr(`安装失败：${res}`, `Install failed: ${res}`, this.appLang));
      }
    } catch (err) {
      hilog.error(0x0000, TAG, 'pickAndInstallOfflineApk error: %{public}s', String(err));
      this.showToast(tr('安装 APK 失败，请重试', 'Failed to install APK, please retry', this.appLang));
    } finally {
      this.installingApk = false;
    }
  }

  private async refreshPinnedShortcuts(): Promise<void> {
    try {
      this.pinnedIds = await queryPinnedShortcutIds();
    } catch (_e) {
    }
  }

  private drainFusionWmEvents(fusionId: string): void {
    try {
      const raw: string = native.daemonPollWmEvents(fusionId);
      if (!raw || raw.length <= 2) return;
      const arr: Record<string, Object>[] = JSON.parse(raw) as Record<string, Object>[];
      if (!Array.isArray(arr)) return;
      for (let i: number = 0; i < arr.length; i++) {
        const ev: Record<string, Object> = arr[i];
        const kind: string = String(ev['event'] ?? '');
        if (kind === 'NOTIFICATION_POSTED') {
          notificationBridge.onAndroidNotificationPosted(
            fusionId,
            String(ev['key'] ?? ''),
            String(ev['pkg'] ?? ''),
            String(ev['appName'] ?? ''),
            String(ev['title'] ?? ''),
            String(ev['text'] ?? '')
          );
        } else if (kind === 'NOTIFICATION_REMOVED') {
          notificationBridge.onAndroidNotificationRemoved(String(ev['key'] ?? ''));
        } else if (kind === 'SYSTEM_BAR_CHANGED') {
          const slot: number = Number(ev['slot'] ?? -1);
          if (slot >= 1) {
            dispatchSystemBarEvent(
              slot,
              Boolean(ev['lightStatusBar']),
              ev['statusBarVisible'] !== false,
              Boolean(ev['lightNavBar']),
              ev['navBarVisible'] !== false
            );
          }
        } else if (kind === 'CLIPBOARD_CHANGED') {
          const b64: string = String(ev['b64'] ?? '');
          if (b64.length > 0) {
            applyAndroidClipboardToHost(b64);
          }
        } else if (kind === 'APP_ORIENTATION_CHANGED') {
          const slot: number = Number(ev['slot'] ?? -1);
          const ori: number = Number(ev['orientation'] ?? -1);
          if (slot >= 1 && !isNaN(ori)) {
            dispatchAppOrientationEvent(slot, ori);
          }
        } else if (kind === 'HOST_SHARE') {
          const b64: string = String(ev['b64'] ?? '');
          if (b64.length > 0) {
            handleHostShareEvent(fusionId, b64);
          }
        } else if (kind === 'HOST_PICK_FILE') {
          const b64: string = String(ev['b64'] ?? '');
          if (b64.length > 0) {
            handleHostPickEvent(fusionId, b64);
          }
        } else if (kind === 'HOST_SAVE_FILE') {
          const b64: string = String(ev['b64'] ?? '');
          if (b64.length > 0) {
            handleHostSaveEvent(fusionId, b64);
          }
        } else if (kind === 'APPS_CHANGED') {
          this.refreshApps(true);
        } else if (kind === 'CROSS_APP_LAUNCH') {
          const pkg: string = String(ev['packageName'] ?? ev['pkg'] ?? '');
          const comp: string = String(ev['component'] ?? ev['comp'] ?? '');
          const label: string = String(ev['label'] ?? pkg);
          const tid: number = Number(ev['taskId'] ?? -1);
          if (pkg.length > 0) {
            this.openAndroidAppWindow(pkg, comp, label, tid);
          }
        }
      }
    } catch (_e) {
    }
  }

  private drainWmEvents(): void {
    pollSharedWmEvents();
  }

  private sleepMs(ms: number): Promise<void> {
    return new Promise<void>((resolve: () => void): void => {
      setTimeout((): void => { resolve(); }, ms);
    });
  }

  private async openAndroidAppWindow(pkg: string, comp: string, label: string, moveTaskId: number): Promise<void> {
    try {
      // Phone Mode is restricted to Traditional Emulator Standalone Window (Freeform / Fusion windows will open later).
      if (!supportsFreeformAppWindow(this.hostCap)) {
        const targetInst: DeviceInstance | undefined =
          this.getInstanceById(this.activeInstanceId) ?? this.getInstanceById('inst_0') ?? this.instances[0];
        if (!targetInst) return;
        const appName: string = label.length > 0 ? label : pkg;
        if (!daemonClient.isRunning(targetInst.id)) {
          if (!this.isInstanceFirmwareReady(targetInst)) {
            this.openFirmwareSheet(targetInst.baseImageId, targetInst.name);
            return;
          }
          if (!this.checkBudgetBeforeStart(targetInst)) {
            return;
          }
          this.activeInstanceId = targetInst.id;
          AppStorage.setOrCreate<number>('refreshRate', targetInst.refreshRate);
          instanceManager.markLastRun(this.getSandboxFilesDir(), targetInst.id);
          this.showToast(tr(
            `正在模拟器独立窗口中启动「${appName}」...`,
            `Opening "${appName}" in emulator window...`,
            this.appLang
          ));
          await daemonClient.startForInstance(
            targetInst,
            this.getSandboxTempDir(),
            this.svboxPath,
            this.androidDir,
            'full'
          );
          this.refreshRunningInstances();
        }
        await this.openEmulatorWindow(targetInst);
        // Wait briefly for wmAgentReady then launch app directly on Display 0 inside the standalone emulator window
        for (let step: number = 0; step < 80; step++) {
          if (!daemonClient.isRunning(targetInst.id)) return;
          if (daemonClient.getStatus(targetInst.id, false).wmAgentReady) {
            const compArg: string = comp.length > 0 ? ` ${comp}` : '';
            native.daemonWmRpcAsync(targetInst.id, `LAUNCH_APP 0 ${pkg}${compArg}`).catch(() => {});
            break;
          }
          await this.sleepMs(250);
        }
        return;
      }

      // Fusion Mode ('融合模式'): if cold-starting, boot the Fusion daemon FIRST while staying
      // on the Apps page, then open the native-like AppWindowAbility once ready (no streaming wait screen!).
      const fusionId: string = this.globalSettings.fusionDeviceId;
      const fusionTarget: DeviceInstance | undefined =
        (fusionId.length > 0 ? this.getInstanceById(fusionId) : undefined) ??
        this.getInstanceById(this.activeInstanceId) ?? this.getInstanceById('inst_0') ?? this.instances[0];
      const targetId: string = fusionTarget ? fusionTarget.id : 'inst_0';
      if (fusionTarget && !daemonClient.isRunning(fusionTarget.id)) {
        if (!this.isInstanceFirmwareReady(fusionTarget)) {
          this.openFirmwareSheet(fusionTarget.baseImageId, fusionTarget.name);
          return;
        }
        if (!this.checkBudgetBeforeStart(fusionTarget)) {
          return;
        }
        this.activeInstanceId = fusionTarget.id;
        AppStorage.setOrCreate<number>('refreshRate', fusionTarget.refreshRate);
        instanceManager.markLastRun(this.getSandboxFilesDir(), fusionTarget.id);
        if (this.globalSettings.bridgeNotifications !== false) {
          const ctxPerm: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
          notificationBridge.ensurePermission(ctxPerm);
        }
        const appName: string = label.length > 0 ? label : pkg;
        this.statusText = tr(`正在准备启动「${appName}」...`, `Preparing to launch "${appName}"...`, this.appLang);
        this.showToast(tr(
          `正在准备启动「${appName}」，完成后自动打开`,
          `Preparing to launch "${appName}", will open automatically`,
          this.appLang
        ));
        await daemonClient.startForInstance(
          fusionTarget,
          this.getSandboxTempDir(),
          this.svboxPath,
          this.androidDir,
          'full'
        );
        this.refreshRunningInstances();
      }
      // Wait for Fusion daemon's wmAgentReady & full app list BEFORE opening AppWindowAbility
      if (daemonClient.isRunning(targetId) && (!daemonClient.getStatus(targetId, false).wmAgentReady || !this.appsBootCompleted)) {
        const appName: string = label.length > 0 ? label : pkg;
        if (!daemonClient.getStatus(targetId, false).wmAgentReady) {
          this.showToast(tr(
            `Android 系统正在启动中，完成后自动打开「${appName}」`,
            `Android is booting; "${appName}" will open automatically`,
            this.appLang
          ));
        }
        this.statusText = tr(`正在准备启动「${appName}」...`, `Preparing to launch "${appName}"...`, this.appLang);
        for (let step: number = 0; step < 140; step++) {
          if (!daemonClient.isRunning(targetId)) {
            this.showToast(tr('设备已停止，取消打开应用', 'Device stopped, app launch cancelled', this.appLang));
            return;
          }
          if (daemonClient.getStatus(targetId, false).wmAgentReady) {
            if (!this.appsBootCompleted) {
              await this.refreshApps(false);
            }
            if (this.appsBootCompleted || step >= 12) {
              break;
            }
          }
          await this.sleepMs(250);
        }
      }
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const want: Want = {
        bundleName: getAppBundleName(),
        abilityName: 'AppWindowAbility',
        parameters: {
          'instanceId': targetId,
          'androidPkg': pkg,
          'androidComp': comp,
          'androidLabel': label.length > 0 ? label : pkg,
          'moveTaskId': String(moveTaskId),
        },
      };
      await ctx.startAbility(want);
    } catch (err) {
      hilog.error(0x0000, TAG, 'openAndroidAppWindow failed: %{public}s', String(err));
      this.showToast(tr('打开应用失败，请重试', 'Failed to open app, please retry', this.appLang));
    }
  }

  private async openEmulatorWindow(inst: DeviceInstance): Promise<void> {
    try {
      daemonClient.addToStandalone(inst.id);
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const want: Want = {
        bundleName: getAppBundleName(),
        abilityName: 'EmulatorWindowAbility',
        parameters: {
          'resolutionKey': inst.resolutionKey,
          'instanceName': inst.name,
          'instanceId': inst.id,
        },
      };
      await ctx.startAbility(want);
    } catch (err) {
      hilog.error(0x0000, TAG, 'openEmulatorWindow failed: %{public}s', String(err));
      this.showToast(tr('打开设备窗口失败，请重试', 'Failed to open device window, please retry', this.appLang));
    }
  }

  private openDeviceViewport(inst: DeviceInstance): void {
    if (!supportsFreeformAppWindow(this.hostCap)) {
      this.openEmulatorWindow(inst);
      return;
    }
    if (inst.runMode === 'multiwindow') {
      this.switchNavAnimated('apps');
      return;
    }
    if ((daemonClient.isInWall(inst.id) || inst.displayHost === 'embedded') && supportsMultiOpenWall(this.hostCap)) {
      daemonClient.addToWall(inst.id);
      this.switchNavAnimated('wall');
      return;
    }
    this.openEmulatorWindow(inst);
  }

  private startIntoMultiOpenWall(inst: DeviceInstance): void {
    if (!this.isInstanceRunning(inst) && !this.isInstanceFirmwareReady(inst)) {
      this.openFirmwareSheet(inst.baseImageId, inst.name);
      return;
    }
    if (!daemonClient.isRunning(inst.id)) {
      if (!this.checkBudgetBeforeStart(inst)) return;
      const wallPreset: ResolutionPresetItem = findPresetByKey(this.globalSettings.wallResolutionKey || '960x540');
      this.activeInstanceId = inst.id;
      instanceManager.markLastRun(this.getSandboxFilesDir(), inst.id);
      daemonClient.addToWall(inst.id);
      this.switchNavAnimated('wall');
      this.showToast(tr(
        `正在多开墙启动「${inst.name}」(${wallPreset.w}×${wallPreset.h})`,
        `Starting "${inst.name}" in Multi-Wall (${wallPreset.w}×${wallPreset.h})`,
        this.appLang
      ));
      daemonClient.startForInstance(
        inst,
        this.getSandboxTempDir(),
        this.svboxPath,
        this.androidDir,
        'full',
        wallPreset.w,
        wallPreset.h
      ).then(() => {
        this.refreshRunningInstances();
      }).catch((e: Error) => {
        hilog.error(0x0000, TAG, 'startIntoMultiOpenWall failed: %{public}s', String(e));
        this.showToast(tr('启动设备失败，请重试', 'Failed to start device, please retry', this.appLang));
      });
    } else {
      const wallPreset: ResolutionPresetItem = findPresetByKey(this.globalSettings.wallResolutionKey || '960x540');
      try {
        native.daemonRunGuestCmdAsync(inst.id, `wm size ${wallPreset.w}x${wallPreset.h}`, '').catch(() => {});
      } catch (_w) {
      }
      daemonClient.addToWall(inst.id);
      this.switchNavAnimated('wall');
      this.showToast(tr(
        `已将「${inst.name}」载入多开墙 (${wallPreset.w}×${wallPreset.h})`,
        `Loaded "${inst.name}" into Multi-Wall (${wallPreset.w}×${wallPreset.h})`,
        this.appLang
      ));
    }
  }

  private batchStartMultiOpenWall(): void {
    const cands: DeviceInstance[] = this.instances.filter((x: DeviceInstance) => x.runMode !== 'multiwindow');
    if (cands.length === 0) return;
    const intervalMs: number = Math.max(1, this.globalSettings.batchStartIntervalSec) * 1000;
    for (let i: number = 0; i < cands.length; i++) {
      const target: DeviceInstance = cands[i];
      setTimeout(() => {
        this.startIntoMultiOpenWall(target);
      }, i * intervalMs);
    }
  }

  private isInstanceFirmwareReady(inst: DeviceInstance): boolean {
    if (this.fwEpoch < 0) return false;
    return imageManager.isBaseImageInstalledSync(inst.baseImageId, this.getSandboxFilesDir(), this.androidDir);
  }

  private openFirmwareSheet(highlightId: string, promptDeviceName: string): void {
    this.fwHighlightId = highlightId;
    this.fwPromptDeviceName = promptDeviceName;
    this.showFirmwareSheet = true;
  }

  private startDeviceInstance(inst: DeviceInstance, bootMode: string): void {
    // 0a. On phone target, ensure on-demand `android14_core` HSP runtime is installed before booting
    if (!this.isInstanceRunning(inst) && getDeviceFormFactor() === 'phone') {
      const rtStatus = checkPhoneRuntimeInstalled();
      if (!rtStatus.installed) {
        if (this.phoneRuntimeFetching) {
          this.showToast(tr('正在下载 Android 14 运行库，请稍候...', 'Downloading Android 14 runtime, please wait...', this.appLang));
          return;
        }
        this.phoneRuntimeFetching = true;
        this.showToast(rtStatus.detail);
        const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
        fetchPhoneRuntimeModule(ctx, (p: PhoneRuntimeDownloadProgress): void => {
          this.statusText = p.statusText;
        }).then((res: string): void => {
          this.phoneRuntimeFetching = false;
          if (res === 'OK') {
            this.showToast(tr('Android 14 运行库安装完成，正在启动设备...', 'Runtime installed, starting device...', this.appLang));
            this.startDeviceInstance(inst, bootMode);
          } else {
            this.showToast(res.replace('ERR:', ''));
          }
        }).catch(() => {
          this.phoneRuntimeFetching = false;
        });
        return;
      }
    }
    // 0b. Ensure required Android system firmware is installed before booting
    if (!this.isInstanceRunning(inst) && !this.isInstanceFirmwareReady(inst)) {
      this.openFirmwareSheet(inst.baseImageId, inst.name);
      return;
    }

    // 1. If already running, route cleanly to Apps (Fusion) / Multi-Open Wall / Standalone Window
    if (daemonClient.isRunning(inst.id)) {
      this.activeInstanceId = inst.id;
      if (inst.runMode === 'multiwindow') {
        this.switchNavAnimated('apps');
        this.showToast(tr(
          `融合模式「${inst.name}」已在后台运行`,
          `Fusion Mode "${inst.name}" is already running in background`,
          this.appLang
        ));
      } else {
        this.openDeviceViewport(inst);
      }
      return;
    }

    // 2. Single-container mobile platforms (Phone / Foldable) require stopping existing container first
    if (!supportsConcurrentRunning() && this.daemonStatuses.length > 0) {
      const runningId: string = this.daemonStatuses[0].instanceId;
      const runningInst: DeviceInstance | undefined = this.getInstanceById(runningId);
      const curName: string = runningInst ? runningInst.name : tr('当前设备', 'Current device', this.appLang);
      this.getUIContext().showAlertDialog({
        title: tr('切换运行设备', 'Switch Running Device', this.appLang),
        message: tr(
          `「${curName}」正在运行中。停止当前设备并启动「${inst.name}」吗？`,
          `"${curName}" is running. Stop it and start "${inst.name}"?`,
          this.appLang
        ),
        primaryButton: { value: tr('取消', 'Cancel', this.appLang), action: () => {} },
        secondaryButton: {
          value: tr('切换并启动', 'Switch & Start', this.appLang),
          action: () => {
            this.appsFetchedOnce = false;
            this.statusText = tr('正在停止当前设备...', 'Stopping current device...', this.appLang);
            daemonClient.stopInstance(runningId).then(() => {
              this.refreshRunningInstances();
              this.launchDecoupledDaemon(inst, bootMode);
            }).catch(() => {
              this.launchDecoupledDaemon(inst, bootMode);
            });
          }
        }
      });
      return;
    }

    if (!this.checkBudgetBeforeStart(inst)) {
      return;
    }
    this.launchDecoupledDaemon(inst, bootMode);
  }

  private launchDecoupledDaemon(inst: DeviceInstance, bootMode: string): void {
    this.activeInstanceId = inst.id;
    AppStorage.setOrCreate<number>('refreshRate', inst.refreshRate);
    instanceManager.markLastRun(this.getSandboxFilesDir(), inst.id);

    // A. Fusion Mode ('融合模式'): headless background boot, NEVER opens desktop, switches straight to Apps list!
    if (inst.runMode === 'multiwindow' && supportsFreeformAppWindow(this.hostCap)) {
      if (this.globalSettings.bridgeNotifications !== false) {
        const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
        notificationBridge.ensurePermission(ctx);
      }
      this.switchNavAnimated('apps');
      this.statusText = tr(
        `正在后台启动融合模式「${inst.name}」...`,
        `Starting Fusion Mode "${inst.name}" in background...`,
        this.appLang
      );
      this.showToast(tr(
        `正在后台启动融合模式「${inst.name}」，已切换至应用列表`,
        `Starting Fusion Mode "${inst.name}" in background, switched to Apps`,
        this.appLang
      ));
      daemonClient.startForInstance(
        inst,
        this.getSandboxTempDir(),
        this.svboxPath,
        this.androidDir,
        bootMode
      ).then(() => {
        this.refreshRunningInstances();
      }).catch((e: Error) => {
        hilog.error(0x0000, TAG, 'launchDecoupledDaemon fusion failed: %{public}s', String(e));
        this.showToast(tr('启动融合模式失败，请重试', 'Failed to start Fusion Mode, please retry', this.appLang));
      });
      return;
    }

    // B. Traditional Mode ('传统模式') — Embedded in Manager Multi-Open Wall (uniform resolution & ratio!)
    if (inst.displayHost === 'embedded' && supportsMultiOpenWall(this.hostCap)) {
      this.startIntoMultiOpenWall(inst);
      return;
    }

    // C. Traditional Mode ('传统模式') — Standalone Window (decoupled Viewer)
    this.showToast(isSystemFreeformWindow()
      ? tr(`正在独立窗口中启动「${inst.name}」`, `Starting "${inst.name}" in standalone window`, this.appLang)
      : tr(`正在启动「${inst.name}」`, `Starting "${inst.name}"`, this.appLang));
    daemonClient.startForInstance(
      inst,
      this.getSandboxTempDir(),
      this.svboxPath,
      this.androidDir,
      bootMode
    ).then(() => {
      this.refreshRunningInstances();
    }).catch((e: Error) => {
      hilog.error(0x0000, TAG, 'launchDecoupledDaemon failed: %{public}s', String(e));
      this.showToast(tr('启动设备失败，请重试', 'Failed to start device, please retry', this.appLang));
    });
    this.openEmulatorWindow(inst);
  }

  private async stopInstanceById(inst: DeviceInstance): Promise<void> {
    if (!daemonClient.isRunning(inst.id)) {
      return;
    }
    this.showToast(tr(`正在停止「${inst.name}」...`, `Stopping "${inst.name}"...`, this.appLang));
    try {
      await daemonClient.stopInstance(inst.id);
      if (inst.id === this.globalSettings.fusionDeviceId) {
        this.appsFetchedOnce = false;
        notificationBridge.clearAll();
      }
      this.refreshRunningInstances();
      this.showToast(tr(`已停止「${inst.name}」`, `Stopped "${inst.name}"`, this.appLang));
    } catch (e) {
      hilog.error(0x0000, TAG, 'stopInstanceById failed: %{public}s', String(e));
      this.showToast(tr(`停止「${inst.name}」失败`, `Failed to stop "${inst.name}"`, this.appLang));
    }
  }

  private async stopAllRunningInstances(): Promise<void> {
    const list: DaemonRuntimeStatus[] = daemonClient.listRunning();
    for (let i: number = 0; i < list.length; i++) {
      try {
        await daemonClient.stopInstance(list[i].instanceId);
      } catch (_e) {
      }
    }
    this.appsFetchedOnce = false;
    notificationBridge.clearAll();
    this.refreshRunningInstances();
    this.showToast(tr('已停止全部运行中的设备', 'Stopped all running devices', this.appLang));
  }

  private batchStartSelected(): void {
    const ids: string[] = this.selectedIds.slice();
    if (ids.length === 0) return;
    if (!supportsConcurrentRunning()) {
      const first: DeviceInstance | undefined = this.getInstanceById(ids[0]);
      if (first) this.startDeviceInstance(first, 'full');
      return;
    }
    const intervalMs: number = Math.max(1, this.globalSettings.batchStartIntervalSec) * 1000;
    const sec: number = Math.round(intervalMs / 1000);
    this.showToast(tr(
      `正在按 ${sec} 秒间隔批量启动 ${ids.length} 台设备...`,
      `Batch starting ${ids.length} devices (${sec}s interval)...`,
      this.appLang
    ));
    for (let i: number = 0; i < ids.length; i++) {
      const targetId: string = ids[i];
      setTimeout(() => {
        const target: DeviceInstance | undefined = this.getInstanceById(targetId);
        if (target) {
          this.startDeviceInstance(target, 'full');
        }
      }, i * intervalMs);
    }
  }

  private async batchStopSelected(): Promise<void> {
    const ids: string[] = this.selectedIds.slice();
    let stopped: number = 0;
    for (let i: number = 0; i < ids.length; i++) {
      const target: DeviceInstance | undefined = this.getInstanceById(ids[i]);
      if (target && this.isInstanceRunning(target)) {
        await this.stopInstanceById(target);
        stopped += 1;
      }
    }
    if (stopped === 0) {
      await this.stopAllRunningInstances();
    }
  }

  private async stopActiveInstance(): Promise<void> {
    if (this.stoppingBusy) {
      return;
    }
    this.stoppingBusy = true;
    this.statusText = tr('正在停止设备...', 'Stopping device...', this.appLang);
    try {
      const stopRes: string = await native.stopContainerAsync();
      this.statusText = localizeRuntimeStatus(stopRes, false, false, false, this.appLang);
      this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_SHORT, () => {
        this.running = false;
        this.paused = false;
        this.wmAgentReady = false;
      });
      this.appsFetchedOnce = false;
      const activeInst: DeviceInstance | undefined =
        this.getInstanceById(this.activeInstanceId) ?? this.getInstanceById('inst_0') ?? this.instances[0];
      this.loadOfflineAppsForInstance(activeInst);
      this.showToast(tr('设备已关闭', 'Device stopped', this.appLang));
    } catch (e) {
      hilog.error(0x0000, TAG, 'stopActiveInstance failed: %{public}s', String(e));
      this.showToast(tr('停止设备失败', 'Failed to stop device', this.appLang));
    } finally {
      this.stoppingBusy = false;
    }
  }

  // --- Half-Modal Sheet Openers ---
  private openCreateSheet(): void {
    this.showCreateSheet = true;
  }

  private openDeviceSettingsSheet(inst: DeviceInstance): void {
    this.editingInstance = inst;
    if (this.bp === 'sm') {
      this.mobileSettingsSubTab = 'device';
      this.switchNavAnimated('settings');
    } else {
      this.showDeviceSettingsSheet = true;
    }
  }

  private openBackupSheet(inst: DeviceInstance): void {
    this.editingInstance = inst;
    this.showBackupSheet = true;
  }

  private openGlobalSettingsSheet(): void {
    if (this.bp === 'sm') {
      this.mobileSettingsSubTab = 'global';
      this.switchNavAnimated('settings');
    } else {
      this.showGlobalSettingsSheet = true;
    }
  }

  private openRenameDialog(inst: DeviceInstance): void {
    this.renameDialogCtrl = new CustomDialogController({
      builder: RenameDialog({
        initialName: inst.name,
        onConfirm: (newName: string) => {
          instanceManager.renameInstance(this.getSandboxFilesDir(), inst.id, newName);
          this.reloadInstances(true);
          this.showToast(tr(`已重命名为「${newName}」`, `Renamed to "${newName}"`, this.appLang));
        }
      }),
      alignment: DialogAlignment.Center,
      autoCancel: true,
      customStyle: true
    });
    this.renameDialogCtrl.open();
  }

  private async cloneDeviceInstance(inst: DeviceInstance): Promise<void> {
    if (this.cloningBusy) return;
    this.cloningBusy = true;
    this.showToast(tr(`正在复制「${inst.name}」的数据分区...`, `Cloning data for "${inst.name}"...`, this.appLang));
    const filesDir: string = this.getSandboxFilesDir();
    const copy: DeviceInstance = instanceManager.addClonedInstance(filesDir, inst);
    try {
      const ok: boolean = await native.cloneInstanceAsync(filesDir, inst.dataSubdir, copy.dataSubdir);
      this.reloadInstances(true);
      this.showToast(ok
        ? tr(`已复制生成「${copy.name}」`, `Cloned to "${copy.name}"`, this.appLang)
        : tr(`已创建「${copy.name}」（空数据）`, `Created "${copy.name}" (empty data)`, this.appLang));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'cloneDeviceInstance warn: %{public}s', String(e));
      this.reloadInstances(true);
      this.showToast(tr(`复制「${copy.name}」完成，但存在警告`, `Cloned "${copy.name}" with warnings`, this.appLang));
    } finally {
      this.cloningBusy = false;
    }
  }

  private async cleanDeviceDisk(inst: DeviceInstance): Promise<void> {
    if (this.isInstanceRunning(inst)) {
      this.showToast(tr('请先停止该设备后再执行磁盘清理', 'Please stop this device before cleaning cache', this.appLang));
      return;
    }
    this.showToast(tr(`正在清理「${inst.name}」缓存...`, `Cleaning cache for "${inst.name}"...`, this.appLang));
    try {
      const freed: number = await native.cleanInstanceCacheAsync(this.getSandboxFilesDir(), inst.dataSubdir);
      if (freed < 0) {
        this.showToast(tr('请先停止该设备后再执行磁盘清理', 'Please stop this device before cleaning cache', this.appLang));
        return;
      }
      this.showToast(tr(
        `「${inst.name}」清理完成，释放 ${freed.toFixed(1)} MB`,
        `Cleaned "${inst.name}", freed ${freed.toFixed(1)} MB`,
        this.appLang
      ));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'cleanDeviceDisk failed: %{public}s', String(e));
      this.showToast(tr('清理失败，请重试', 'Cleanup failed, please retry', this.appLang));
    }
  }

  private confirmDeleteDevice(inst: DeviceInstance): void {
    if (this.instances.length <= 1) {
      this.showToast(tr('至少需要保留一台设备', 'At least one device must be kept', this.appLang));
      return;
    }
    if (this.isInstanceRunning(inst)) {
      this.showToast(tr('请先停止该设备再删除', 'Please stop this device before deleting', this.appLang));
      return;
    }
    this.getUIContext().showAlertDialog({
      title: tr('删除设备确认', 'Delete Device', this.appLang),
      message: tr(
        `确定要删除「${inst.name}」及其独立数据目录吗？此操作不可恢复。`,
        `Delete "${inst.name}" and its isolated data? This action cannot be undone.`,
        this.appLang
      ),
      primaryButton: { value: tr('取消', 'Cancel', this.appLang), action: () => {} },
      secondaryButton: {
        value: tr('确认删除', 'Delete', this.appLang),
        action: () => {
          const filesDir: string = this.getSandboxFilesDir();
          native.deleteInstanceData(filesDir, inst.dataSubdir);
          instanceManager.deleteInstance(filesDir, inst.id);
          this.reloadInstances(true);
          this.showToast(tr(`已删除「${inst.name}」`, `Deleted "${inst.name}"`, this.appLang));
        }
      }
    });
  }

  private updateSort(nextSort: string): void {
    if (this.sortBy === nextSort) return;
    this.sortBy = nextSort;
    this.globalSettings.sortBy = nextSort;
    instanceManager.saveGlobalSettings(this.getSandboxFilesDir(), this.globalSettings);
    this.reloadInstances(true);
  }

  private updateViewMode(nextMode: string): void {
    if (this.viewMode === nextMode) return;
    this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_SHORT, () => {
      this.viewMode = nextMode;
    });
    this.globalSettings.viewMode = nextMode;
    instanceManager.saveGlobalSettings(this.getSandboxFilesDir(), this.globalSettings);
  }

  private setBatchModeAnimated(enabled: boolean): void {
    this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => {
      this.batchMode = enabled;
      if (!enabled) {
        this.selectedIds = [];
      }
    });
  }

  private switchNavAnimated(nextNav: string): void {
    if (this.activeNav === nextNav) return;
    this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_MEDIUM, () => {
      this.activeNav = nextNav;
    });
    if (nextNav === 'apps' && this.wmAgentReady &&
        (this.appList.length === 0 || (Date.now() - this.lastAppsRefreshMs) > 3000)) {
      this.refreshApps(false);
    }
  }

  // --- Batch Actions ---
  private async batchCleanSelected(): Promise<void> {
    if (this.selectedIds.length === 0) {
      this.showToast(tr('请先勾选设备', 'Please select devices first', this.appLang));
      return;
    }
    let totalFreed: number = 0;
    let cleanedCount: number = 0;
    let skippedRunning: number = 0;
    const filesDir: string = this.getSandboxFilesDir();
    this.showToast(tr('正在批量清理缓存...', 'Batch cleaning cache...', this.appLang));
    for (let i: number = 0; i < this.selectedIds.length; i++) {
      const inst: DeviceInstance | undefined = this.getInstanceById(this.selectedIds[i]);
      if (!inst) continue;
      if (this.isInstanceRunning(inst)) {
        skippedRunning++;
        continue;
      }
      const freed: number = await native.cleanInstanceCacheAsync(filesDir, inst.dataSubdir);
      if (freed >= 0) {
        totalFreed += freed;
        cleanedCount++;
      }
    }
    if (cleanedCount === 0 && skippedRunning > 0) {
      this.showToast(tr('所选设备正在运行，请先停止后再执行磁盘清理', 'Selected devices are running; stop them first before cleaning', this.appLang));
    } else if (skippedRunning > 0) {
      this.showToast(tr(
        `已清理 ${cleanedCount} 台设备（释放 ${totalFreed.toFixed(1)} MB），已跳过 ${skippedRunning} 台运行中设备`,
        `Cleaned ${cleanedCount} devices (freed ${totalFreed.toFixed(1)} MB), skipped ${skippedRunning} running`,
        this.appLang
      ));
    } else {
      this.showToast(tr(
        `已批量清理 ${cleanedCount} 台设备，共释放 ${totalFreed.toFixed(1)} MB`,
        `Cleaned ${cleanedCount} devices, freed ${totalFreed.toFixed(1)} MB`,
        this.appLang
      ));
    }
  }

  private batchDeleteSelected(): void {
    if (this.selectedIds.length === 0) {
      this.showToast(tr('请先勾选设备', 'Please select devices first', this.appLang));
      return;
    }
    const deletable: DeviceInstance[] = [];
    for (let i: number = 0; i < this.selectedIds.length; i++) {
      const inst: DeviceInstance | undefined = this.getInstanceById(this.selectedIds[i]);
      if (inst && !this.isInstanceRunning(inst) && inst.id !== 'inst_0') {
        deletable.push(inst);
      }
    }
    if (deletable.length === 0) {
      this.showToast(tr('没有可删除的设备（默认设备与运行中设备受保护）', 'No deletable devices (default and running devices are protected)', this.appLang));
      return;
    }
    this.getUIContext().showAlertDialog({
      title: tr('批量删除设备', 'Batch Delete Devices', this.appLang),
      message: tr(
        `将永久删除 ${deletable.length} 台非运行设备及其隔离数据，是否继续？`,
        `Permanently delete ${deletable.length} stopped devices and their data?`,
        this.appLang
      ),
      primaryButton: { value: tr('取消', 'Cancel', this.appLang), action: () => {} },
      secondaryButton: {
        value: tr('确认删除', 'Delete', this.appLang),
        action: () => {
          const filesDir: string = this.getSandboxFilesDir();
          for (let i: number = 0; i < deletable.length; i++) {
            native.deleteInstanceData(filesDir, deletable[i].dataSubdir);
            instanceManager.deleteInstance(filesDir, deletable[i].id);
          }
          this.setBatchModeAnimated(false);
          this.reloadInstances(true);
          this.showToast(tr(`已删除 ${deletable.length} 台设备`, `Deleted ${deletable.length} devices`, this.appLang));
        }
      }
    });
  }

  // --- Integrated Apps Helpers ---
  private getFilteredApps(): AndroidAppItem[] {
    const q: string = this.searchQuery.trim().toLowerCase();
    const out: AndroidAppItem[] = [];
    for (let i: number = 0; i < this.appList.length; i++) {
      const a: AndroidAppItem = this.appList[i];
      if (this.appFilter === 'user' && a.isSystem) continue;
      if (this.appFilter === 'system' && !a.isSystem) continue;
      if (q.length > 0) {
        const hay: string = `${a.label} ${a.packageName}`.toLowerCase();
        if (hay.indexOf(q) < 0) continue;
      }
      out.push(a);
    }
    return out;
  }

  private isAppPinned(pkg: string): boolean {
    return this.pinnedIds.indexOf(computeShortcutId(pkg)) >= 0;
  }

  private getEffectiveModeLabel(app: AndroidAppItem): string {
    const pref: AppWindowPref = appWindowPrefs.getPref(
      this.getSandboxFilesDir(), app.packageName, app, this.refreshRate
    );
    if (pref.mode === 'adaptive') return tr('支持·自由', 'Auto Fit', this.appLang);
    if (pref.mode === 'fixed_landscape') return tr('兼容·横', 'Land', this.appLang);
    return tr('兼容·竖', 'Port', this.appLang);
  }

  private getAppPref(app: AndroidAppItem): AppWindowPref {
    return appWindowPrefs.getPref(this.getSandboxFilesDir(), app.packageName, app, this.refreshRate);
  }

  private setAppWindowMode(app: AndroidAppItem, nextMode: string): void {
    const dir: string = this.getSandboxFilesDir();
    const cur: AppWindowPref = this.getAppPref(app);
    const nextPreset: string = nextMode === 'fixed_landscape' ? '1280x720' : '720x1280';
    const nextW: number = nextMode === 'fixed_landscape' ? 1480 : 860;
    const nextH: number = nextMode === 'fixed_landscape' ? 940 : 1380;
    appWindowPrefs.savePref(dir, app.packageName, {
      mode: nextMode,
      presetKey: nextPreset,
      refreshRate: cur.refreshRate,
      winW: nextW,
      winH: nextH,
    });
    this.prefEpoch += 1;
    this.showToast(tr(`「${app.label}」窗口模式已切换`, `Window mode updated for "${app.label}"`, this.appLang));
  }

  private setAppRefreshRate(app: AndroidAppItem, hz: number): void {
    const dir: string = this.getSandboxFilesDir();
    const cur: AppWindowPref = this.getAppPref(app);
    appWindowPrefs.savePref(dir, app.packageName, {
      mode: cur.mode,
      presetKey: cur.presetKey,
      refreshRate: hz,
      winW: cur.winW,
      winH: cur.winH,
    });
    this.prefEpoch += 1;
    this.showToast(tr(`「${app.label}」刷新率已设为 ${hz}Hz`, `Refresh rate set to ${hz}Hz for "${app.label}"`, this.appLang));
  }

  @Builder
  private appCardSettingsMenuBuilder(app: AndroidAppItem) {
    Menu() {
      MenuItem({
        content: this.getAppPref(app).mode === 'adaptive'
          ? tr('✓ 自由适配尺寸', '✓ Adaptive Free Resize', this.appLang)
          : tr('自由适配尺寸', 'Adaptive Free Resize', this.appLang)
      })
        .onClick(() => { this.setAppWindowMode(app, 'adaptive'); })
      MenuItem({
        content: this.getAppPref(app).mode === 'fixed_portrait'
          ? tr('✓ 兼容竖屏 (9:16)', '✓ Compat Portrait (9:16)', this.appLang)
          : tr('兼容竖屏 (9:16)', 'Compat Portrait (9:16)', this.appLang)
      })
        .onClick(() => { this.setAppWindowMode(app, 'fixed_portrait'); })
      MenuItem({
        content: this.getAppPref(app).mode === 'fixed_landscape'
          ? tr('✓ 兼容横屏 (16:9)', '✓ Compat Landscape (16:9)', this.appLang)
          : tr('兼容横屏 (16:9)', 'Compat Landscape (16:9)', this.appLang)
      })
        .onClick(() => { this.setAppWindowMode(app, 'fixed_landscape'); })
      MenuItem({
        content: this.getAppPref(app).refreshRate === 120
          ? tr('✓ 120Hz 高刷（低延迟）', '✓ 120Hz High Refresh', this.appLang)
          : tr('120Hz 高刷（低延迟）', '120Hz High Refresh', this.appLang)
      })
        .onClick(() => { this.setAppRefreshRate(app, 120); })
      MenuItem({
        content: this.getAppPref(app).refreshRate === 90
          ? tr('✓ 90Hz 均衡', '✓ 90Hz Balanced', this.appLang)
          : tr('90Hz 均衡', '90Hz Balanced', this.appLang)
      })
        .onClick(() => { this.setAppRefreshRate(app, 90); })
      MenuItem({
        content: this.getAppPref(app).refreshRate === 60
          ? tr('✓ 60Hz 省电', '✓ 60Hz Power Saving', this.appLang)
          : tr('60Hz 省电', '60Hz Power Saving', this.appLang)
      })
        .onClick(() => { this.setAppRefreshRate(app, 60); })
      MenuItem({
        content: tr('⚡ 预编译加速此应用', '⚡ Precompile This App (AOT)', this.appLang)
      })
        .onClick(() => {
          const targetInst: DeviceInstance | undefined = this.getInstanceById(this.resolveAppsDaemonId()) ?? this.instances[0];
          this.openAotPrecompileSheet(targetInst, app.packageName, app.label || app.packageName);
        })
    }
  }

  private cycleAppWindowPref(app: AndroidAppItem): void {
    const dir: string = this.getSandboxFilesDir();
    const cur: AppWindowPref = appWindowPrefs.getPref(dir, app.packageName, app, this.refreshRate);
    let nextMode: string = 'adaptive';
    let nextPreset: string = cur.presetKey;
    let nextW: number = cur.winW;
    let nextH: number = cur.winH;
    if (cur.mode === 'adaptive') {
      nextMode = 'fixed_portrait';
      nextPreset = '720x1280';
      nextW = 860;
      nextH = 1380;
    } else if (cur.mode === 'fixed_portrait') {
      nextMode = 'fixed_landscape';
      nextPreset = '1280x720';
      nextW = 1480;
      nextH = 940;
    } else {
      nextMode = 'adaptive';
    }
    appWindowPrefs.savePref(dir, app.packageName, {
      mode: nextMode,
      presetKey: nextPreset,
      refreshRate: cur.refreshRate,
      winW: nextW,
      winH: nextH,
    });
    this.prefEpoch += 1;
    const lbl: string = nextMode === 'adaptive'
      ? tr('自由窗口', 'Adaptive Window', this.appLang)
      : (nextMode === 'fixed_landscape'
        ? tr('固定横屏', 'Fixed Landscape', this.appLang)
        : tr('固定竖屏', 'Fixed Portrait', this.appLang));
    this.showToast(tr(`${app.label}：已设为${lbl}`, `${app.label}: set to ${lbl}`, this.appLang));
  }

  private async toggleDesktopShortcut(app: AndroidAppItem): Promise<void> {
    const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
    if (this.isAppPinned(app.packageName)) {
      const r: ShortcutOpResult = await removeAndroidAppShortcut(ctx, app.packageName);
      this.showToast(r.message);
      this.refreshPinnedShortcuts();
      return;
    }
    const iconPath: string = this.iconsDir.length > 0 && app.iconFile.length > 0
      ? `${this.iconsDir}/${app.iconFile}` : '';
    const r: ShortcutOpResult = await pinAndroidAppToDesktop(ctx, app, iconPath);
    this.showToast(r.message);
    this.refreshPinnedShortcuts();
  }

  private getAppsColumnsTemplate(): string {
    if (this.bp === 'sm') return '1fr 1fr';
    const railW: number = this.bp === 'md' ? 72 : ControlSize.NAV_RAIL_W;
    const availW: number = this.winWidthVp - railW - (Spacing.XL * 2);
    if (availW < 560) return '1fr 1fr';
    if (availW < 750) return '1fr 1fr 1fr';
    if (availW < 950) return '1fr 1fr 1fr 1fr';
    if (availW < 1160) return '1fr 1fr 1fr 1fr 1fr';
    return '1fr 1fr 1fr 1fr 1fr 1fr';
  }

  private computeSheetWidth(preferred: number): Dimension {
    if (this.bp === 'sm') return '100%';
    return Math.max(360, Math.min(preferred, Math.floor(this.winWidthVp - 40)));
  }

  private computeSheetHeight(preferred: number): Dimension | SheetSize {
    if (this.bp === 'sm') return SheetSize.LARGE;
    const availH: number = this.winHeightVp > 320 ? this.winHeightVp : 800;
    return Math.max(440, Math.min(preferred, Math.floor(availH * 0.86)));
  }

  private computeSheetType(): SheetType {
    return this.bp === 'sm' ? SheetType.BOTTOM : SheetType.CENTER;
  }

  private updateBreakpoint(wVp: number): void {
    if (wVp <= 0) return;
    this.winWidthVp = wVp;
    const nextBp: string = wVp < 600 ? 'sm' : (wVp < 840 ? 'md' : 'lg');
    if (nextBp !== this.bp) {
      this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_SHORT, () => {
        this.bp = nextBp;
        if (nextBp !== 'sm' && this.activeNav === 'settings') {
          this.activeNav = 'devices';
        }
      });
    }
  }

  private saveEditedInstance(updated: DeviceInstance, closeSheet: boolean): void {
    const prevDiskGb: number = this.editingInstance ? this.editingInstance.diskLimitGb : updated.diskLimitGb;
    const prevGmsMode: string = this.editingInstance ? this.editingInstance.gmsMode : 'none';
    const prevTransMode: string = this.editingInstance ? this.editingInstance.arm32TranslatorMode : 'auto';
    const prevExecMode: string = this.editingInstance ? (this.editingInstance.executionMode || 'native') : 'native';
    if (closeSheet) {
      this.showDeviceSettingsSheet = false;
    }
    this.editingInstance = updated;
    instanceManager.updateInstance(this.getSandboxFilesDir(), updated);
    this.reloadInstances(true);
    try {
      native.setExecutionMode(updated.executionMode || 'native');
      this.hostCap = getHostCapability(this.getSandboxFilesDir());
    } catch (_em) {
    }
    const runningNow: boolean = this.isInstanceRunning(updated);
    if (runningNow) {
      try {
        native.setRefreshRate(updated.refreshRate);
        native.setResourceConfig(updated.profile, '', updated.memLimitMb, updated.diskLimitGb, updated.cpuCores);
        native.setArm32TranslatorMode(updated.arm32TranslatorMode || 'auto');
      } catch (_e) {
      }
    }
    if (runningNow && updated.diskLimitGb !== prevDiskGb) {
      this.showToast(tr(
        `已保存存储容量（${updated.diskLimitGb} GB），重启设备后无损生效`,
        `Storage limit (${updated.diskLimitGb} GB) saved; restart device to apply`,
        this.appLang
      ));
    } else if (runningNow && (updated.executionMode || 'native') !== prevExecMode) {
      this.showToast(tr('已保存执行引擎模式，重启设备后生效', 'Execution engine mode saved; restart device to apply', this.appLang));
    } else if (runningNow && updated.arm32TranslatorMode !== prevTransMode) {
      this.showToast(tr('已保存 32 位兼容策略，重启设备后生效', '32-bit compatibility saved; restart device to apply', this.appLang));
    } else if (prevGmsMode !== 'full' && updated.gmsMode === 'full') {
      this.showToast(tr('已启用完整 Google 服务：启动设备后可在「设置 → 其他」完成认证', 'Full GMS enabled: certify in Settings -> Other after starting device', this.appLang));
    } else if (prevGmsMode !== 'microg' && updated.gmsMode === 'microg') {
      this.showToast(tr('已切换为轻量兼容服务（重启设备生效）', 'Switched to lightweight microG (restart device to apply)', this.appLang));
    } else {
      this.showToast(tr(`已保存「${updated.name}」设置`, `Saved settings for "${updated.name}"`, this.appLang));
    }
  }

  // --- Half-Modal Sheet Builders ---
  @Builder
  private createSheetBuilder() {
    CreateInstanceSheet({
      filesDir: this.getSandboxFilesDir(),
      androidDir: this.androidDir,
      compactLayout: this.bp === 'sm',
      onConfirm: (opts: CreateInstanceOptions) => {
        this.showCreateSheet = false;
        this.fwEpoch += 1;
        const created: DeviceInstance[] = instanceManager.createInstances(this.getSandboxFilesDir(), opts);
        this.reloadInstances(true);
        this.showToast(tr(`已成功创建 ${created.length} 台新设备`, `Created ${created.length} new device(s)`, this.appLang));
      },
      onCancel: () => {
        this.showCreateSheet = false;
        this.fwEpoch += 1;
      },
      onToast: (msg: string) => {
        this.showToast(msg);
      },
      onFirmwareChanged: () => {
        this.fwEpoch += 1;
      }
    })
  }

  @Builder
  private deviceSettingsSheetBuilder() {
    DeviceSettingsSheet({
      instance: this.editingInstance,
      filesDir: this.getSandboxFilesDir(),
      backupDir: this.globalSettings.backupDir,
      isInstanceRunning: this.editingInstance ? this.isInstanceRunning(this.editingInstance) : false,
      compactLayout: this.winWidthVp < 680,
      embeddedTab: false,
      onSave: (updated: DeviceInstance) => {
        this.saveEditedInstance(updated, true);
      },
      onCancel: () => {
        this.showDeviceSettingsSheet = false;
      },
      onToast: (msg: string) => {
        this.showToast(msg);
      },
      onOpenGmsRegister: () => {
        this.showDeviceSettingsSheet = false;
        setTimeout(() => {
          this.showGmsRegisterSheet = true;
        }, 220);
      },
      onResetGmsCache: () => {
        this.refreshGmsPlayCacheAndRestart(this.editingInstance, false);
      },
      onOpenFirmwareManager: (highlightId: string) => {
        this.showDeviceSettingsSheet = false;
        setTimeout(() => {
          this.openFirmwareSheet(highlightId, '');
        }, 220);
      },
      onOpenBenchmark: () => {
        this.showDeviceSettingsSheet = false;
        setTimeout(() => {
          this.showBenchmarkSheet = true;
        }, 220);
      },
      onOpenAotPrecompile: () => {
        const inst: DeviceInstance | undefined = this.editingInstance;
        this.showDeviceSettingsSheet = false;
        setTimeout(() => {
          this.openAotPrecompileSheet(inst);
        }, 220);
      }
    })
  }

  @Builder
  private benchmarkSheetBuilder() {
    BenchmarkSheet({
      instance: this.editingInstance ?? this.getInstanceById(this.activeInstanceId) ?? this.instances[0],
      compactLayout: this.bp === 'sm' || this.winWidthVp < 680,
      onClose: (): void => { this.showBenchmarkSheet = false; },
      onToast: (msg: string): void => { this.showToast(msg); }
    })
  }

  @Builder
  private aotPrecompileSheetBuilder() {
    AotPrecompileSheet({
      instance: this.editingInstance ?? this.getInstanceById(this.activeInstanceId) ?? this.instances[0],
      apps: this.appList,
      iconsDir: this.iconsDir,
      filesDir: this.getSandboxFilesDir(),
      compactLayout: this.bp === 'sm' || this.winWidthVp < 680,
      autoCompilePkg: this.aotAutoCompilePkg,
      autoCompileLabel: this.aotAutoCompileLabel,
      onClose: (): void => {
        this.showAotPrecompileSheet = false;
        this.aotAutoCompilePkg = '';
        this.aotAutoCompileLabel = '';
      },
      onToast: (msg: string): void => { this.showToast(msg); }
    })
  }

  private async refreshGmsPlayCacheAndRestart(inst: DeviceInstance | undefined, restartAfter: boolean): Promise<void> {
    if (!this.running) {
      this.showToast(tr('容器未运行，请先启动设备', 'Device is not running — please start it first', this.appLang));
      return;
    }
    this.showToast(tr('正在清理 Google Play 商店与服务缓存（保留 GSF ID）...', 'Clearing Google Play cache (keeping GSF ID)...', this.appLang));
    try {
      const res: string = await native.resetGmsPlayCacheAsync();
      if (res !== 'OK') {
        this.showToast(tr(`刷新失败：${res}`, `Refresh failed: ${res}`, this.appLang));
        return;
      }
      this.showGmsRegisterSheet = false;
      if (restartAfter && inst) {
        this.showToast(tr('已刷新 Play 服务缓存，正在重启 Android 设备以生效...', 'Play cache refreshed, restarting Android device...', this.appLang));
        this.running = false;
        this.wmAgentReady = false;
        await native.stopContainerAsync();
        this.startDeviceInstance(inst, 'full');
      } else {
        this.showToast(tr('已清理 Play 服务旧认证缓存，请重启设备后重新打开 Play 商店', 'Play auth cache cleared; restart device and reopen Play Store', this.appLang));
      }
    } catch (err) {
      hilog.warn(0x0000, TAG, 'refreshGmsPlayCacheAndRestart failed: %{public}s', String(err));
      this.showToast(tr('刷新缓存失败，请重试', 'Failed to refresh cache, please retry', this.appLang));
    }
  }

  @Builder
  private firmwareSheetBuilder() {
    FirmwareManagerSheet({
      filesDir: this.getSandboxFilesDir(),
      androidDir: this.androidDir,
      instances: this.instances,
      highlightItemId: this.fwHighlightId,
      promptDeviceName: this.fwPromptDeviceName,
      onClose: () => {
        this.showFirmwareSheet = false;
        this.fwEpoch += 1;
      },
      onToast: (msg: string) => {
        this.showToast(msg);
      },
      onFirmwareChanged: () => {
        this.fwEpoch += 1;
      }
    })
  }

  @Builder
  private sharedPoolSheetBuilder() {
    SharedAppPoolDialog({
      filesDir: this.getSandboxFilesDir(),
      tempDir: this.getSandboxTempDir(),
      instances: this.instances,
      onClose: () => {
        this.showSharedPoolSheet = false;
      },
      onToast: (msg: string) => {
        this.showToast(msg);
      },
    })
  }

  @Builder
  private gmsRegisterSheetBuilder() {
    GmsRegisterSheet({
      instance: this.editingInstance,
      filesDir: this.getSandboxFilesDir(),
      isInstanceRunning: this.editingInstance ? this.isInstanceRunning(this.editingInstance) : false,
      compactLayout: this.winWidthVp < 760,
      onClose: () => {
        this.showGmsRegisterSheet = false;
      },
      onRefreshAndRestart: async (): Promise<void> => {
        await this.refreshGmsPlayCacheAndRestart(this.editingInstance, true);
      },
      onToast: (msg: string) => {
        this.showToast(msg);
      }
    })
  }

  @Builder
  private backupSheetBuilder() {
    BackupRestoreSheet({
      instance: this.editingInstance,
      filesDir: this.getSandboxFilesDir(),
      backupDir: this.globalSettings.backupDir,
      isInstanceRunning: this.editingInstance ? this.isInstanceRunning(this.editingInstance) : false,
      onFinished: (msg: string) => {
        this.showToast(msg);
      },
      onClose: () => {
        this.showBackupSheet = false;
      }
    })
  }

  @Builder
  private globalSettingsSheetBuilder() {
    GlobalSettingsSheet({
      initialSettings: this.globalSettings,
      filesDir: this.getSandboxFilesDir(),
      instances: this.instances,
      runningInstanceIds: this.getRunningInstanceIds(),
      compactLayout: this.bp === 'sm',
      embeddedTab: false,
      onSave: (next: GlobalSettings) => {
        this.showGlobalSettingsSheet = false;
        this.globalSettings = next;
        notificationBridge.setEnabled(next.bridgeNotifications !== false);
        instanceManager.saveGlobalSettings(this.getSandboxFilesDir(), next);
        syncSafBridgeForAllRunning(next.enableSafBridge !== false);
        this.reloadInstances(true);
        this.showToast(tr('全局设置已保存', 'Global settings saved', this.appLang));
      },
      onCancel: () => {
        this.showGlobalSettingsSheet = false;
      },
      onToast: (msg: string) => {
        this.showToast(msg);
      }
    })
  }

  private getMobileSettingsTargetInstance(): DeviceInstance | undefined {
    if (this.editingInstance) {
      const fresh: DeviceInstance | undefined = this.getInstanceById(this.editingInstance.id);
      if (fresh) return fresh;
    }
    return this.getInstanceById(this.activeInstanceId) ?? this.getInstanceById('inst_0') ?? this.instances[0];
  }

  @Builder
  private mobileSettingsWorkspace() {
    Column({ space: 0 }) {
      // Compact segmented switcher between Global Emulator Settings and Active Device Settings
      Row({ space: Spacing.SM }) {
        Row({ space: Spacing.XS }) {
          Button(tr('通用设置', 'General', this.appLang), { type: ButtonType.Normal })
            .layoutWeight(1)
            .height(32)
            .borderRadius(16)
            .fontSize(FontSize.CAPTION)
            .fontWeight(this.mobileSettingsSubTab === 'global' ? FontWeight.Medium : FontWeight.Normal)
            .fontColor(this.mobileSettingsSubTab === 'global' ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
            .backgroundColor(this.mobileSettingsSubTab === 'global' ? $r('sys.color.brand') : Color.Transparent)
            .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
            .onClick(() => {
              this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => {
                this.mobileSettingsSubTab = 'global';
              });
            })

          Button(tr('设备设置', 'Device', this.appLang), { type: ButtonType.Normal })
            .layoutWeight(1)
            .height(32)
            .borderRadius(16)
            .fontSize(FontSize.CAPTION)
            .fontWeight(this.mobileSettingsSubTab === 'device' ? FontWeight.Medium : FontWeight.Normal)
            .fontColor(this.mobileSettingsSubTab === 'device' ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
            .backgroundColor(this.mobileSettingsSubTab === 'device' ? $r('sys.color.brand') : Color.Transparent)
            .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
            .onClick(() => {
              if (!this.editingInstance) {
                this.editingInstance = this.getMobileSettingsTargetInstance();
              }
              this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => {
                this.mobileSettingsSubTab = 'device';
              });
            })
        }
        .width('100%')
        .padding(3)
        .borderRadius(Radius.CAPSULE)
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      }
      .width('100%')
      .padding({ left: Spacing.LG, right: Spacing.LG, top: Spacing.MD, bottom: Spacing.XS })

      if (this.mobileSettingsSubTab === 'device' && this.getMobileSettingsTargetInstance()) {
        Column() {
          DeviceSettingsSheet({
            instance: this.getMobileSettingsTargetInstance(),
            filesDir: this.getSandboxFilesDir(),
            backupDir: this.globalSettings.backupDir,
            isInstanceRunning: this.getMobileSettingsTargetInstance()
              ? this.isInstanceRunning(this.getMobileSettingsTargetInstance() as DeviceInstance)
              : false,
            compactLayout: true,
            embeddedTab: true,
            onSave: (updated: DeviceInstance) => {
              this.saveEditedInstance(updated, false);
            },
            onCancel: () => {
              this.switchNavAnimated('devices');
            },
            onToast: (msg: string) => {
              this.showToast(msg);
            },
            onOpenGmsRegister: () => {
              this.editingInstance = this.getMobileSettingsTargetInstance();
              this.showGmsRegisterSheet = true;
            },
            onResetGmsCache: () => {
              this.refreshGmsPlayCacheAndRestart(this.getMobileSettingsTargetInstance(), false);
            },
            onOpenFirmwareManager: (highlightId: string) => {
              this.openFirmwareSheet(highlightId, '');
            },
            onOpenBenchmark: () => {
              this.editingInstance = this.getMobileSettingsTargetInstance();
              this.showBenchmarkSheet = true;
            },
            onOpenAotPrecompile: () => {
              this.openAotPrecompileSheet(this.getMobileSettingsTargetInstance());
            }
          })
        }
        .width('100%')
        .layoutWeight(1)
        .transition(Motion.tabContentTransition())
      } else {
        Column() {
          GlobalSettingsSheet({
            initialSettings: this.globalSettings,
            filesDir: this.getSandboxFilesDir(),
            instances: this.instances,
            runningInstanceIds: this.getRunningInstanceIds(),
            compactLayout: true,
            embeddedTab: true,
            onSave: (next: GlobalSettings) => {
              this.globalSettings = next;
              notificationBridge.setEnabled(next.bridgeNotifications !== false);
              instanceManager.saveGlobalSettings(this.getSandboxFilesDir(), next);
              syncSafBridgeForAllRunning(next.enableSafBridge !== false);
              this.reloadInstances(true);
              this.showToast(tr('全局设置已保存', 'Global settings saved', this.appLang));
            },
            onCancel: () => {
              this.switchNavAnimated('devices');
            },
            onToast: (msg: string) => {
              this.showToast(msg);
            }
          })
        }
        .width('100%')
        .layoutWeight(1)
        .transition(Motion.tabContentTransition())
      }
    }
    .width('100%')
    .height('100%')
  }

  // --- Menus ---
  @Builder
  private sortMenuBuilder() {
    Menu() {
      MenuItem({ content: tr('按编号排序', 'Sort by Index', this.appLang) })
        .selected(this.sortBy === 'index')
        .onClick(() => { this.updateSort('index'); })
      MenuItem({ content: tr('按创建时间排序', 'Sort by Created Time', this.appLang) })
        .selected(this.sortBy === 'time')
        .onClick(() => { this.updateSort('time'); })
      MenuItem({ content: tr('按名称排序', 'Sort by Name', this.appLang) })
        .selected(this.sortBy === 'name')
        .onClick(() => { this.updateSort('name'); })
    }
  }

  @Builder
  private batchMoreMenuBuilder() {
    Menu() {
      MenuItem({ content: tr('批量清理缓存', 'Batch Clean Cache', this.appLang) })
        .onClick(() => { this.batchCleanSelected(); })
      MenuItem({ content: tr('批量删除所选设备', 'Delete Selected Devices', this.appLang) })
        .onClick(() => { this.batchDeleteSelected(); })
    }
  }

  @Builder
  private deviceMoreMenuBuilder(inst: DeviceInstance) {
    Menu() {
      MenuItem({ content: tr('设备设置', 'Device Settings', this.appLang) })
        .onClick(() => { this.openDeviceSettingsSheet(inst); })
      MenuItem({ content: tr('性能基准测试...', 'Performance Benchmark...', this.appLang) })
        .onClick(() => {
          this.editingInstance = inst;
          this.showBenchmarkSheet = true;
        })
      MenuItem({ content: tr('应用预编译加速...', 'App Precompile (AOT)...', this.appLang) })
        .onClick(() => {
          this.openAotPrecompileSheet(inst);
        })
      if (inst.gmsMode === 'full') {
        MenuItem({ content: tr('Google 认证向导（GSF ID）', 'Google Certification (GSF ID)', this.appLang) })
          .onClick(() => {
            this.editingInstance = inst;
            this.showGmsRegisterSheet = true;
          })
      }
      if (inst.runMode === 'multiwindow' && supportsFreeformAppWindow(this.hostCap)) {
        MenuItem({ content: tr('打开应用列表', 'Open Apps', this.appLang) })
          .onClick(() => {
            if (!this.isInstanceRunning(inst)) {
              this.startDeviceInstance(inst, 'full');
            } else {
              this.switchNavAnimated('apps');
            }
          })
        MenuItem({ content: tr('打开设备桌面（独立窗口）', 'Open Desktop (Window)', this.appLang) })
          .onClick(() => {
            if (!this.isInstanceRunning(inst)) {
              this.startDeviceInstance(inst, 'full');
            }
            this.openEmulatorWindow(inst);
          })
      } else {
        if (supportsMultiOpenWall(this.hostCap)) {
          MenuItem({ content: tr('加入多开墙（嵌入管理器）', 'Add to Multi-Wall', this.appLang) })
            .onClick(() => { this.startIntoMultiOpenWall(inst); })
        }
        MenuItem({ content: tr('在独立窗口打开', 'Open in Window', this.appLang) })
          .onClick(() => {
            if (!this.isInstanceRunning(inst)) {
              if (!this.isInstanceFirmwareReady(inst)) {
                this.openFirmwareSheet(inst.baseImageId, inst.name);
                return;
              }
              if (!this.checkBudgetBeforeStart(inst)) return;
              daemonClient.startForInstance(inst, this.getSandboxTempDir(), this.svboxPath, this.androidDir, 'full')
                .then(() => { this.refreshRunningInstances(); })
                .catch(() => {});
            }
            this.openEmulatorWindow(inst);
          })
      }
      MenuItem({ content: tr('导入文件到 Android...', 'Import Files to Android...', this.appLang) })
        .onClick(() => { this.importFilesToDevice(inst); })
      MenuItem({ content: tr('导入相册图片/视频...', 'Import Photos / Videos...', this.appLang) })
        .onClick(() => { this.importPhotosToDevice(inst); })
      MenuItem({ content: tr('磁盘清理', 'Clean Cache', this.appLang) })
        .enabled(!this.isInstanceRunning(inst))
        .onClick(() => { this.cleanDeviceDisk(inst); })
      MenuItem({ content: tr('重命名', 'Rename', this.appLang) })
        .onClick(() => { this.openRenameDialog(inst); })
      if (supportsMultiInstance()) {
        MenuItem({ content: tr('复制设备', 'Clone Device', this.appLang) })
          .onClick(() => { this.cloneDeviceInstance(inst); })
      }
      MenuItem({ content: tr('备份与还原', 'Backup & Restore', this.appLang) })
        .onClick(() => { this.openBackupSheet(inst); })
      if (supportsMultiInstance()) {
        MenuItem({ content: tr('删除设备', 'Delete Device', this.appLang) })
          .enabled(inst.id !== 'inst_0' && !this.isInstanceRunning(inst))
          .onClick(() => { this.confirmDeleteDevice(inst); })
      }
    }
  }

  private getNavBadgeCount(key: string): number {
    if (key === 'apps') return this.appList.length;
    if (key === 'wall') return this.wallInstanceIds.length;
    return 0;
  }

  // --- Left Navigation Rail Item ---
  @Builder
  private navRailItem(key: string, label: string, iconRes: Resource, _badgeCount: number) {
    Column({ space: Spacing.XS }) {
      Stack({ alignContent: Alignment.TopEnd }) {
        Stack({ alignContent: Alignment.Center }) {
          SymbolGlyph(iconRes)
            .fontSize(IconSize.MD)
            .fontColor([
              this.activeNav === key
                ? $r('sys.color.icon_emphasize')
                : $r('sys.color.icon_secondary')
            ])
        }
        .width(44)
        .height(32)

        if (this.getNavBadgeCount(key) > 0) {
          Text(`${this.getNavBadgeCount(key)}`)
            .fontSize(FontSize.BADGE)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_on_primary'))
            .padding({ left: Spacing.XS + 1, right: Spacing.XS + 1, top: 1, bottom: 1 })
            .borderRadius(Radius.SM)
            .backgroundColor($r('sys.color.brand'))
            .offset({ x: 4, y: -2 })
        }
      }

      Text(label)
        .fontSize(FontSize.MICRO)
        .fontWeight(this.activeNav === key ? FontWeight.Medium : FontWeight.Normal)
        .fontColor(
          this.activeNav === key
            ? $r('sys.color.font_emphasize')
            : $r('sys.color.font_secondary')
        )
    }
    .width('100%')
    .height(NAV_RAIL_ITEM_H)
    .justifyContent(FlexAlign.Center)
    .alignItems(HorizontalAlign.Center)
    .borderRadius(Radius.MD)
    .hoverEffect(HoverEffect.Highlight)
    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.94 })
    .onClick(() => {
      this.switchNavAnimated(key);
    })
  }

  @Builder
  private specChip(label: string) {
    Text(label)
      .fontSize(FontSize.MICRO)
      .fontColor($r('sys.color.font_secondary'))
      .padding({ left: Spacing.SM, right: Spacing.SM, top: Spacing.XS, bottom: Spacing.XS })
      .borderRadius(Radius.BADGE)
      .backgroundColor($r('sys.color.background_secondary'))
  }

  @Builder
  private deviceMobileCard(inst: DeviceInstance) {
    Column({ space: Spacing.SM + 2 }) {
      // Top row: icon + full readable device name/status + more menu (never squeezed by action buttons)
      Row({ space: Spacing.MD }) {
        if (this.batchMode) {
          Checkbox()
            .select(this.isSelected(inst.id))
            .selectedColor($r('sys.color.brand'))
            .width(20)
            .height(20)
            .transition(Motion.checkboxSlideTransition())
            .onChange(() => {
              this.toggleSelection(inst.id);
            })
        }

        // Compact Mobile Thumbnail (44 x 44 vp)
        Stack({ alignContent: Alignment.Center }) {
          Column()
            .width(44)
            .height(44)
            .borderRadius(Radius.MD)
            .linearGradient({
              angle: 135,
              colors: this.isInstanceRunning(inst)
                ? [['#0A59F7', 0.0], ['#38BDF8', 1.0]]
                : [['#2B3242', 0.0], ['#1B202C', 1.0]]
            })
          SymbolGlyph(inst.deviceType === 'tablet' ? $r('sys.symbol.pad_fill') : $r('sys.symbol.phone_1'))
            .fontSize(IconSize.SM + 2)
            .fontColor([this.isInstanceRunning(inst) ? '#FFFFFF' : '#CBD5E1'])
        }
        .flexShrink(0)
        .onClick(() => {
          if (this.isInstanceRunning(inst)) {
            this.openDeviceViewport(inst);
          }
        })

        Column({ space: Spacing.XS }) {
          Row({ space: Spacing.XS + 2 }) {
            Text(`#${inst.index}`)
              .fontSize(FontSize.MICRO)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_secondary'))
              .flexShrink(0)
            Text(inst.name)
              .fontSize(FontSize.BODY_LG)
              .fontWeight(FontWeight.Bold)
              .fontColor($r('sys.color.font_primary'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .layoutWeight(1)
          }
          .width('100%')

          Row({ space: Spacing.SM }) {
            Row({ space: Spacing.XS }) {
              Circle({ width: 6, height: 6 })
                .fill(
                  this.isInstanceRunning(inst)
                    ? (this.isInstancePaused(inst.id) ? $r('sys.color.alert') : $r('sys.color.confirm'))
                    : $r('sys.color.font_fourth')
                )
              Text(
                this.isInstanceRunning(inst)
                  ? (this.isInstancePaused(inst.id)
                    ? tr('已暂停', 'Paused', this.appLang)
                    : (this.isInstanceWmReady(inst.id)
                      ? tr('运行中', 'Running', this.appLang)
                      : tr('启动中', 'Starting', this.appLang)))
                  : tr('未开机', 'Stopped', this.appLang)
              )
                .fontSize(FontSize.MICRO)
                .fontColor(
                  this.isInstanceRunning(inst)
                    ? (this.isInstancePaused(inst.id) ? $r('sys.color.alert') : $r('sys.color.confirm'))
                    : $r('sys.color.font_tertiary')
                )
            }

            Text(formatRunModeLabel(inst.runMode, this.appLang))
              .fontSize(FontSize.BADGE)
              .fontWeight(FontWeight.Medium)
              .fontColor(inst.runMode === 'multiwindow' ? $r('sys.color.font_emphasize') : $r('sys.color.font_secondary'))
              .padding({ left: Spacing.SM - 2, right: Spacing.SM - 2, top: 2, bottom: 2 })
              .borderRadius(Radius.BADGE)
              .backgroundColor(inst.runMode === 'multiwindow' ? $r('sys.color.comp_emphasize_tertiary') : $r('sys.color.background_secondary'))

            if (!this.isInstanceRunning(inst) && !this.isInstanceFirmwareReady(inst)) {
              Text(tr('未下固件', 'No Firmware', this.appLang))
                .fontSize(FontSize.BADGE)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.alert'))
                .padding({ left: Spacing.SM - 2, right: Spacing.SM - 2, top: 2, bottom: 2 })
                .borderRadius(Radius.BADGE)
                .backgroundColor('#1FED6F21')
            }
          }
        }
        .layoutWeight(1)
        .alignItems(HorizontalAlign.Start)

        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.dot_grid_1x2'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.icon_secondary')])
        }
        .width(ControlSize.BTN_SM)
        .height(ControlSize.BTN_SM)
        .flexShrink(0)
        .backgroundColor($r('sys.color.comp_background_tertiary'))
        .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
        .bindMenu(this.deviceMoreMenuBuilder(inst))
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      if (this.viewMode === 'card') {
        Flex({
          wrap: FlexWrap.Wrap,
          space: { main: { value: Spacing.SM - 2, unit: LengthUnit.VP }, cross: { value: Spacing.XS + 2, unit: LengthUnit.VP } }
        }) {
          this.specChip(inst.androidVersion)
          this.specChip(tr(`${inst.cpuCores} 核`, `${inst.cpuCores} Cores`, this.appLang))
          this.specChip(`${Math.round(inst.memLimitMb / 1024)} GB`)
          this.specChip(formatGpuModeLabel(inst.gpuMode, this.appLang))
          this.specChip(`${inst.refreshRate}Hz`)
          this.specChip(`${inst.width}×${inst.height}`)
        }
        .width('100%')
      }

      // Bottom action row: spacious, un-squeezed mobile action pills
      Row({ space: Spacing.SM }) {
        if (this.isInstanceRunning(inst)) {
          Button({ type: ButtonType.Capsule }) {
            Row({ space: Spacing.XS + 2 }) {
              SymbolGlyph(inst.runMode === 'emulator' ? $r('sys.symbol.display') : $r('sys.symbol.square_grid_2x2'))
                .fontSize(IconSize.SM)
                .fontColor([$r('sys.color.icon_on_primary')])
              Text(inst.runMode === 'emulator' ? tr('进入画面', 'Open Screen', this.appLang) : tr('应用中心', 'Apps', this.appLang))
                .fontSize(FontSize.CAPTION)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_on_primary'))
                .maxLines(1)
            }
          }
          .layoutWeight(1)
          .height(ControlSize.BTN_SM)
          .backgroundColor($r('sys.color.brand'))
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
          .onClick(() => {
            if (inst.runMode === 'emulator') {
              this.openDeviceViewport(inst);
            } else {
              this.switchNavAnimated('apps');
            }
          })

          Button({ type: ButtonType.Capsule }) {
            Row({ space: Spacing.XS }) {
              SymbolGlyph($r('sys.symbol.gearshape'))
                .fontSize(IconSize.SM)
                .fontColor([$r('sys.color.icon_primary')])
              Text(tr('设置', 'Settings', this.appLang))
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_primary'))
                .maxLines(1)
            }
          }
          .height(ControlSize.BTN_SM)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .backgroundColor($r('sys.color.comp_background_tertiary'))
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
          .onClick(() => {
            this.openDeviceSettingsSheet(inst);
          })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.power'))
              .fontSize(IconSize.SM)
              .fontColor([$r('sys.color.warning')])
          }
          .width(ControlSize.BTN_SM)
          .height(ControlSize.BTN_SM)
          .flexShrink(0)
          .backgroundColor('#1AE84026')
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
          .onClick(() => {
            this.stopInstanceById(inst);
          })
        } else {
          Button({ type: ButtonType.Capsule }) {
            Row({ space: Spacing.XS + 2 }) {
              SymbolGlyph(this.isInstanceFirmwareReady(inst) ? $r('sys.symbol.play_fill') : $r('sys.symbol.cloud_and_arrow_down'))
                .fontSize(IconSize.SM)
                .fontColor([$r('sys.color.icon_on_primary')])
              Text(this.isInstanceFirmwareReady(inst)
                ? tr('启动设备', 'Start Device', this.appLang)
                : tr('下载系统固件', 'Get Firmware', this.appLang))
                .fontSize(FontSize.CAPTION)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_on_primary'))
                .maxLines(1)
            }
          }
          .layoutWeight(1)
          .height(ControlSize.BTN_SM)
          .backgroundColor($r('sys.color.brand'))
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
          .onClick(() => {
            this.startDeviceInstance(inst, 'full');
          })

          Button({ type: ButtonType.Capsule }) {
            Row({ space: Spacing.XS }) {
              SymbolGlyph($r('sys.symbol.gearshape'))
                .fontSize(IconSize.SM)
                .fontColor([$r('sys.color.icon_primary')])
              Text(tr('设置', 'Settings', this.appLang))
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_primary'))
                .maxLines(1)
            }
          }
          .height(ControlSize.BTN_SM)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .backgroundColor($r('sys.color.comp_background_tertiary'))
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
          .onClick(() => {
            this.openDeviceSettingsSheet(inst);
          })
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)
    }
    .width('100%')
    .padding(Spacing.MD)
    .borderRadius(Radius.CARD)
    .backgroundColor($r('sys.color.comp_background_primary'))
    .border({
      width: this.isInstanceRunning(inst) ? 1.2 : (this.hoveredInstId === inst.id ? 1.0 : 0.6),
      color: this.isInstanceRunning(inst) || this.hoveredInstId === inst.id
        ? $r('sys.color.brand')
        : $r('sys.color.comp_divider')
    })
    .shadow(this.hoveredInstId === inst.id ? ShadowStyle.OUTER_DEFAULT_SM : ShadowStyle.OUTER_DEFAULT_XS)
    .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
    .onHover((isHover: boolean) => {
      this.hoveredInstId = isHover ? inst.id : (this.hoveredInstId === inst.id ? '' : this.hoveredInstId);
    })
  }

  @Builder
  private deviceCardRow(inst: DeviceInstance) {
    Row({ space: Spacing.LG }) {
      if (this.batchMode) {
        Checkbox()
          .select(this.isSelected(inst.id))
          .selectedColor($r('sys.color.brand'))
          .width(20)
          .height(20)
          .transition(Motion.checkboxSlideTransition())
          .onChange(() => {
            this.toggleSelection(inst.id);
          })
      }

      // Preview Thumbnail (adapts slightly between md Tablet and lg PC)
      Stack({ alignContent: Alignment.TopStart }) {
        Column() {
          SymbolGlyph(inst.deviceType === 'tablet' ? $r('sys.symbol.pad_fill') : $r('sys.symbol.phone_1'))
            .fontSize(IconSize.LG)
            .fontColor([
              this.isInstanceRunning(inst) ? '#FFFFFF' : '#CBD5E1'
            ])
        }
        .width('100%')
        .height('100%')
        .justifyContent(FlexAlign.Center)
        .alignItems(HorizontalAlign.Center)
        .borderRadius(Radius.MD)
        .linearGradient({
          angle: 135,
          colors: this.isInstanceRunning(inst)
            ? [['#0A59F7', 0.0], ['#38BDF8', 1.0]]
            : [['#2B3242', 0.0], ['#1B202C', 1.0]]
        })

        Text(`# ${inst.index}`)
          .fontSize(FontSize.BADGE)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')
          .padding({ left: Spacing.SM - 2, right: Spacing.SM - 2, top: 2, bottom: 2 })
          .borderRadius(Radius.BADGE)
          .backgroundColor('#66000000')
          .margin({ left: Spacing.SM - 2, top: Spacing.SM - 2 })

        Row({ space: Spacing.XS }) {
          Circle({ width: 6, height: 6 })
            .fill(
              this.isInstanceRunning(inst)
                ? (this.isInstancePaused(inst.id) ? '#F59E0B' : '#4ADE80')
                : '#94A3B8'
            )
          Text(
            this.isInstanceRunning(inst)
              ? (this.isInstancePaused(inst.id)
                ? tr('已暂停', 'Paused', this.appLang)
                : (this.isInstanceWmReady(inst.id)
                  ? tr('运行中', 'Running', this.appLang)
                  : tr('启动中', 'Starting', this.appLang)))
              : tr('未开机', 'Stopped', this.appLang)
          )
            .fontSize(FontSize.BADGE)
            .fontColor('#FFFFFF')
        }
        .padding({ left: Spacing.SM - 2, right: Spacing.SM, top: 2, bottom: 2 })
        .borderRadius(Radius.BADGE)
        .backgroundColor('#7A000000')
        .position({ x: 6, y: this.bp === 'md' ? 44 : 52 })
      }
      .width(this.bp === 'md' ? 104 : 128)
      .height(this.bp === 'md' ? 68 : 76)
      .flexShrink(0)
      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
      .onClick(() => {
        if (this.isInstanceRunning(inst)) {
          this.openDeviceViewport(inst);
        }
      })

      // Middle: Title + Wrapping Spec Chips + Telemetry
      Column({ space: Spacing.SM }) {
        Row({ space: Spacing.SM }) {
          Text(inst.name)
            .fontSize(FontSize.TITLE_SM)
            .fontWeight(FontWeight.Bold)
            .fontColor($r('sys.color.font_primary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .constraintSize({ maxWidth: this.bp === 'md' ? 180 : 280 })

          if (this.isInstanceRunning(inst)) {
            Row({ space: Spacing.XS }) {
              Circle({ width: 6, height: 6 })
                .fill(this.isInstancePaused(inst.id) ? $r('sys.color.alert') : $r('sys.color.confirm'))
              Text(
                this.isInstancePaused(inst.id)
                  ? tr('已暂停', 'Paused', this.appLang)
                  : (this.isInstanceWmReady(inst.id)
                    ? tr('运行中', 'Running', this.appLang)
                    : tr('启动中', 'Starting', this.appLang))
              )
                .fontSize(FontSize.MICRO)
                .fontWeight(FontWeight.Medium)
                .fontColor(this.isInstancePaused(inst.id) ? $r('sys.color.alert') : $r('sys.color.confirm'))
            }
            .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
            .borderRadius(Radius.MD)
            .backgroundColor(this.isInstancePaused(inst.id) ? '#1FED6F21' : '#1F64BB5C')
            .transition(Motion.pillPopTransition())
          }

          Text(formatRunModeLabel(inst.runMode, this.appLang))
            .fontSize(FontSize.BADGE)
            .fontWeight(FontWeight.Medium)
            .fontColor(inst.runMode === 'multiwindow' ? $r('sys.color.font_emphasize') : $r('sys.color.font_secondary'))
            .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
            .borderRadius(Radius.BADGE)
            .backgroundColor(inst.runMode === 'multiwindow' ? $r('sys.color.comp_emphasize_tertiary') : $r('sys.color.background_secondary'))

          if (!this.isInstanceRunning(inst) && !this.isInstanceFirmwareReady(inst)) {
            Text(tr('未下固件', 'No Firmware', this.appLang))
              .fontSize(FontSize.BADGE)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.alert'))
              .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
              .borderRadius(Radius.BADGE)
              .backgroundColor('#1FED6F21')
          }
        }
        .alignItems(VerticalAlign.Center)

        Flex({
          wrap: FlexWrap.Wrap,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.XS, unit: LengthUnit.VP } }
        }) {
          this.specChip(inst.androidVersion)
          this.specChip(tr(`${inst.cpuCores} 核`, `${inst.cpuCores} Cores`, this.appLang))
          this.specChip(formatMbToGb(inst.memLimitMb))
          this.specChip(formatGpuModeLabel(inst.gpuMode, this.appLang))
          this.specChip(`${inst.refreshRate}Hz`)
        }
        .width('100%')

        Text(
          `${inst.width}×${inst.height} · ${inst.dpi} DPI` +
          (this.isInstanceRunning(inst)
            ? tr(
              ` · ${this.getInstanceFps(inst.id)} FPS · 内存 ${this.getInstanceMemMb(inst.id)} MB`,
              ` · ${this.getInstanceFps(inst.id)} FPS · RAM ${this.getInstanceMemMb(inst.id)} MB`,
              this.appLang
            )
            : (inst.useSharedApps
              ? tr(' · 独立空间 · 已启用共享应用', ' · Isolated · Shared Apps On', this.appLang)
              : tr(' · 独立存储空间', ' · Isolated Storage', this.appLang)))
        )
          .fontSize(FontSize.CAPTION)
          .fontColor($r('sys.color.font_tertiary'))
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .layoutWeight(1)
      .alignItems(HorizontalAlign.Start)

      // Right: Unified Circular Actions
      Row({ space: Spacing.SM }) {
        if (this.isInstanceRunning(inst)) {
          if (this.bp === 'lg') {
            Button({ type: ButtonType.Capsule }) {
              Row({ space: Spacing.XS + 2 }) {
                SymbolGlyph(inst.runMode === 'emulator' ? $r('sys.symbol.display') : $r('sys.symbol.square_grid_2x2'))
                  .fontSize(IconSize.SM)
                  .fontColor([$r('sys.color.icon_on_primary')])
                Text(inst.runMode === 'emulator' ? tr('进入画面', 'Open Screen', this.appLang) : tr('应用中心', 'Apps', this.appLang))
                  .fontSize(FontSize.CAPTION)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.font_on_primary'))
              }
            }
            .height(ControlSize.BTN_MD)
            .padding({ left: Spacing.LG, right: Spacing.LG })
            .backgroundColor($r('sys.color.brand'))
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
            .onClick(() => {
              if (inst.runMode === 'emulator') {
                this.openDeviceViewport(inst);
              } else {
                this.switchNavAnimated('apps');
              }
            })
          } else {
            Button({ type: ButtonType.Circle }) {
              SymbolGlyph(inst.runMode === 'emulator' ? $r('sys.symbol.display') : $r('sys.symbol.square_grid_2x2'))
                .fontSize(IconSize.SM)
                .fontColor([$r('sys.color.icon_on_primary')])
            }
            .width(ControlSize.BTN_MD)
            .height(ControlSize.BTN_MD)
            .backgroundColor($r('sys.color.brand'))
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
            .onClick(() => {
              if (inst.runMode === 'emulator') {
                this.openDeviceViewport(inst);
              } else {
                this.switchNavAnimated('apps');
              }
            })
          }

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.clean_fill'))
              .fontSize(IconSize.SM)
              .fontColor([$r('sys.color.brand')])
          }
          .width(ControlSize.BTN_MD)
          .height(ControlSize.BTN_MD)
          .backgroundColor($r('sys.color.comp_background_tertiary'))
          .hoverEffect(HoverEffect.Highlight)
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
          .onClick(() => {
            native.trimMemory();
            this.showToast(tr('正在释放闲置缓存内存...', 'Trimming idle cached memory...', this.appLang));
          })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph(this.isInstancePaused(inst.id) ? $r('sys.symbol.play_fill') : $r('sys.symbol.pause_fill'))
              .fontSize(IconSize.SM)
              .fontColor([this.isInstancePaused(inst.id) ? $r('sys.color.confirm') : $r('sys.color.alert')])
          }
          .width(ControlSize.BTN_MD)
          .height(ControlSize.BTN_MD)
          .backgroundColor($r('sys.color.comp_background_tertiary'))
          .hoverEffect(HoverEffect.Highlight)
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
          .onClick(() => {
            this.togglePauseInstance(inst);
          })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.power'))
              .fontSize(IconSize.SM)
              .fontColor([$r('sys.color.warning')])
          }
          .width(ControlSize.BTN_MD)
          .height(ControlSize.BTN_MD)
          .backgroundColor('#1AE84026')
          .hoverEffect(HoverEffect.Highlight)
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
          .onClick(() => {
            this.stopInstanceById(inst);
          })
        } else {
          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.play_fill'))
              .fontSize(IconSize.MD)
              .fontColor([$r('sys.color.icon_on_primary')])
          }
          .width(ControlSize.BTN_LG)
          .height(ControlSize.BTN_LG)
          .backgroundColor($r('sys.color.brand'))
          .hoverEffect(HoverEffect.Highlight)
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
          .onClick(() => {
            this.startDeviceInstance(inst, 'full');
          })
        }

        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.dot_grid_1x2'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.icon_secondary')])
        }
        .width(ControlSize.BTN_MD)
        .height(ControlSize.BTN_MD)
        .backgroundColor($r('sys.color.comp_background_tertiary'))
        .hoverEffect(HoverEffect.Highlight)
        .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
        .bindMenu(this.deviceMoreMenuBuilder(inst))
      }
      .alignItems(VerticalAlign.Center)
    }
    .width('100%')
    .padding(Spacing.LG)
    .borderRadius(Radius.CARD)
    .backgroundColor($r('sys.color.comp_background_primary'))
    .border({
      width: this.isInstanceRunning(inst) ? 1.2 : (this.hoveredInstId === inst.id ? 1.0 : 0.6),
      color: this.isInstanceRunning(inst) || this.hoveredInstId === inst.id
        ? $r('sys.color.brand')
        : $r('sys.color.comp_divider')
    })
    .shadow(this.hoveredInstId === inst.id ? ShadowStyle.OUTER_DEFAULT_SM : ShadowStyle.OUTER_DEFAULT_XS)
    .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
    .onHover((isHover: boolean) => {
      this.hoveredInstId = isHover ? inst.id : (this.hoveredInstId === inst.id ? '' : this.hoveredInstId);
    })
  }

  @Builder
  private deviceCompactRow(inst: DeviceInstance) {
    Row({ space: Spacing.MD }) {
      if (this.batchMode) {
        Checkbox()
          .select(this.isSelected(inst.id))
          .selectedColor($r('sys.color.brand'))
          .width(18)
          .height(18)
          .transition(Motion.checkboxSlideTransition())
          .onChange(() => {
            this.toggleSelection(inst.id);
          })
      }

      Text(`#${inst.index}`)
        .fontSize(FontSize.CAPTION)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_secondary'))
        .width(28)

      Circle({ width: 8, height: 8 })
        .fill(this.isInstanceRunning(inst) ? $r('sys.color.confirm') : $r('sys.color.font_fourth'))

      Text(inst.name)
        .fontSize(FontSize.BODY_LG)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_primary'))
        .layoutWeight(1)
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      Text(`${inst.androidVersion} · ${tr(`${inst.cpuCores}核`, `${inst.cpuCores}C`, this.appLang)} ${formatMbToGb(inst.memLimitMb)} · ${formatGpuModeLabel(inst.gpuMode, this.appLang)} · ${inst.refreshRate}Hz`)
        .fontSize(FontSize.CAPTION)
        .fontColor($r('sys.color.font_tertiary'))

      if (this.isInstanceRunning(inst)) {
        Button(tr('打开', 'Open', this.appLang), { type: ButtonType.Capsule })
          .height(ControlSize.BTN_SM)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .fontSize(FontSize.CAPTION)
          .fontColor($r('sys.color.font_on_primary'))
          .backgroundColor($r('sys.color.brand'))
          .hoverEffect(HoverEffect.Highlight)
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.94 })
          .onClick(() => { this.openDeviceViewport(inst); })

        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.power'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.warning')])
        }
        .width(ControlSize.BTN_SM)
        .height(ControlSize.BTN_SM)
        .backgroundColor('#1AE84026')
        .hoverEffect(HoverEffect.Highlight)
        .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
        .onClick(() => { this.stopInstanceById(inst); })
      } else {
        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.play_fill'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.icon_on_primary')])
        }
        .width(ControlSize.BTN_SM)
        .height(ControlSize.BTN_SM)
        .backgroundColor($r('sys.color.brand'))
        .hoverEffect(HoverEffect.Highlight)
        .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
        .onClick(() => { this.startDeviceInstance(inst, 'full'); })
      }

      Button({ type: ButtonType.Circle }) {
        SymbolGlyph($r('sys.symbol.dot_grid_1x2'))
          .fontSize(IconSize.SM)
          .fontColor([$r('sys.color.icon_secondary')])
      }
      .width(ControlSize.BTN_SM)
      .height(ControlSize.BTN_SM)
      .backgroundColor($r('sys.color.comp_background_tertiary'))
      .hoverEffect(HoverEffect.Highlight)
      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
      .bindMenu(this.deviceMoreMenuBuilder(inst))
    }
    .width('100%')
    .height(56)
    .padding({ left: Spacing.LG, right: Spacing.MD })
    .borderRadius(Radius.MD)
    .backgroundColor($r('sys.color.comp_background_primary'))
    .border({
      width: this.isInstanceRunning(inst) || this.hoveredInstId === inst.id ? 1.0 : 0.6,
      color: this.isInstanceRunning(inst) || this.hoveredInstId === inst.id
        ? $r('sys.color.brand')
        : $r('sys.color.comp_divider')
    })
    .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
    .onHover((isHover: boolean) => {
      this.hoveredInstId = isHover ? inst.id : (this.hoveredInstId === inst.id ? '' : this.hoveredInstId);
    })
  }

  @Builder
  private devicesWorkspace() {
    Column({ space: this.bp === 'sm' ? Spacing.MD : Spacing.LG }) {
      // Responsive Action Toolbar (Normal Mode <-> Batch Mode)
      if (!this.batchMode) {
        if (this.bp === 'sm') {
          // Mobile / Narrow Phone Toolbar: 2 crisp full-width aligned rows (flush left & right)
          Column({ space: Spacing.SM }) {
            Row({ space: Spacing.XS + 2 }) {
              if (supportsMultiInstance()) {
                Button({ type: ButtonType.Capsule }) {
                  Row({ space: 4 }) {
                    SymbolGlyph($r('sys.symbol.plus'))
                      .fontSize(IconSize.XS + 2)
                      .fontColor([$r('sys.color.icon_on_primary')])
                    Text(tr('新建', 'New', this.appLang))
                      .fontSize(FontSize.CAPTION)
                      .fontWeight(FontWeight.Medium)
                      .fontColor($r('sys.color.font_on_primary'))
                  }
                }
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .backgroundColor($r('sys.color.brand'))
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.openCreateSheet();
                })

                Blank()

                Button({ type: ButtonType.Capsule }) {
                  Row({ space: 4 }) {
                    SymbolGlyph($r('sys.symbol.checkmark_square'))
                      .fontSize(IconSize.XS + 2)
                      .fontColor([$r('sys.color.icon_primary')])
                    Text(tr('批量', 'Batch', this.appLang))
                      .fontSize(FontSize.CAPTION)
                      .fontColor($r('sys.color.font_primary'))
                  }
                }
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.SM + 2, right: Spacing.SM + 2 })
                .backgroundColor($r('sys.color.comp_background_primary'))
                .border({ width: 0.6, color: $r('sys.color.comp_divider') })
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.setBatchModeAnimated(true);
                })

                Button({ type: ButtonType.Capsule }) {
                  Row({ space: 4 }) {
                    SymbolGlyph($r('sys.symbol.square_grid_2x2'))
                      .fontSize(IconSize.XS + 2)
                      .fontColor([$r('sys.color.icon_emphasize')])
                    Text(tr('共享库', 'Shared', this.appLang))
                      .fontSize(FontSize.CAPTION)
                      .fontColor($r('sys.color.font_primary'))
                  }
                }
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.SM + 2, right: Spacing.SM + 2 })
                .backgroundColor($r('sys.color.comp_background_primary'))
                .border({ width: 0.6, color: $r('sys.color.comp_divider') })
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.showSharedPoolSheet = true;
                })
                .bindSheet($$this.showSharedPoolSheet, this.sharedPoolSheetBuilder(), {
                  preferType: this.computeSheetType(),
                  width: this.computeSheetWidth(760),
                  height: this.computeSheetHeight(620),
                  blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
                  dragBar: false,
                  showClose: false,
                  shadow: ShadowStyle.OUTER_DEFAULT_LG
                })

                Button({ type: ButtonType.Capsule }) {
                  Row({ space: 4 }) {
                    SymbolGlyph($r('sys.symbol.cloud_and_arrow_down'))
                      .fontSize(IconSize.XS + 2)
                      .fontColor([$r('sys.color.icon_emphasize')])
                    Text(isPhoneStandaloneOnlyMode(this.hostCap)
                      ? tr('GMS', 'GMS', this.appLang)
                      : tr('固件', 'Firmware', this.appLang))
                      .fontSize(FontSize.CAPTION)
                      .fontColor($r('sys.color.font_primary'))
                  }
                }
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.SM + 2, right: Spacing.SM + 2 })
                .backgroundColor($r('sys.color.comp_background_primary'))
                .border({ width: 0.6, color: $r('sys.color.comp_divider') })
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.openFirmwareSheet('', '');
                })
                .bindSheet($$this.showFirmwareSheet, this.firmwareSheetBuilder(), {
                  preferType: this.computeSheetType(),
                  width: this.computeSheetWidth(640),
                  height: this.computeSheetHeight(560),
                  blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
                  dragBar: false,
                  showClose: false,
                  shadow: ShadowStyle.OUTER_DEFAULT_LG,
                  onDisappear: (): void => {
                    this.fwEpoch += 1;
                  }
                })
              }
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)

            Row({ space: Spacing.SM }) {
              Button({ type: ButtonType.Capsule }) {
                Row({ space: 4 }) {
                  SymbolGlyph($r('sys.symbol.sort'))
                    .fontSize(IconSize.XS + 2)
                    .fontColor([$r('sys.color.icon_secondary')])
                  Text(this.sortBy === 'time'
                    ? tr('按时间', 'By Time', this.appLang)
                    : (this.sortBy === 'name'
                      ? tr('按名称', 'By Name', this.appLang)
                      : tr('按编号', 'By Index', this.appLang)))
                    .fontSize(FontSize.MICRO + 1)
                    .fontColor($r('sys.color.font_secondary'))
                  SymbolGlyph($r('sys.symbol.chevron_down'))
                    .fontSize(IconSize.XS)
                    .fontColor([$r('sys.color.icon_tertiary')])
                }
              }
              .height(28)
              .padding({ left: Spacing.SM + 2, right: Spacing.SM + 2 })
              .backgroundColor($r('sys.color.comp_background_primary'))
              .border({ width: 0.6, color: $r('sys.color.comp_divider') })
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
              .bindMenu(this.sortMenuBuilder())

              Blank()

              if (this.getRunningInstanceCount() > 1) {
                Button({ type: ButtonType.Capsule }) {
                  Row({ space: 4 }) {
                    SymbolGlyph($r('sys.symbol.power'))
                      .fontSize(IconSize.XS + 2)
                      .fontColor([$r('sys.color.warning')])
                    Text(tr(`全部停止 (${this.getRunningInstanceCount()})`, `Stop All (${this.getRunningInstanceCount()})`, this.appLang))
                      .fontSize(FontSize.MICRO + 1)
                      .fontColor($r('sys.color.warning'))
                  }
                }
                .height(28)
                .padding({ left: Spacing.SM + 2, right: Spacing.SM + 2 })
                .backgroundColor('#1AE84026')
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.stopAllRunningInstances();
                })
              } else {
                Text(tr(
                  `共 ${this.instances.length} 台 · ${this.getRunningInstanceCount()} 台运行中`,
                  `${this.instances.length} devices · ${this.getRunningInstanceCount()} running`,
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO + 1)
                  .fontColor($r('sys.color.font_tertiary'))
              }
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)
          }
          .width('100%')
          .transition(Motion.toolbarSwapTransition())
        } else {
          Flex({
            wrap: FlexWrap.Wrap,
            justifyContent: FlexAlign.SpaceBetween,
            alignItems: ItemAlign.Center,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            Row({ space: Spacing.SM }) {
              if (supportsMultiInstance()) {
                Button({ type: ButtonType.Capsule }) {
                  Row({ space: Spacing.XS + 2 }) {
                    SymbolGlyph($r('sys.symbol.plus'))
                      .fontSize(IconSize.SM)
                      .fontColor([$r('sys.color.icon_on_primary')])
                    Text(tr('新建设备', 'New Device', this.appLang))
                      .fontSize(FontSize.BODY_MD)
                      .fontWeight(FontWeight.Medium)
                      .fontColor($r('sys.color.font_on_primary'))
                  }
                }
                .height(ControlSize.BTN_MD)
                .padding({ left: Spacing.MD, right: Spacing.LG })
                .backgroundColor($r('sys.color.brand'))
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.openCreateSheet();
                })

                Button({ type: ButtonType.Capsule }) {
                  Row({ space: Spacing.XS + 2 }) {
                    SymbolGlyph($r('sys.symbol.checkmark_square'))
                      .fontSize(IconSize.SM)
                      .fontColor([$r('sys.color.icon_primary')])
                    Text(tr('批量操作', 'Batch', this.appLang))
                      .fontSize(FontSize.BODY_MD)
                      .fontColor($r('sys.color.font_primary'))
                  }
                }
                .height(ControlSize.BTN_MD)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .backgroundColor($r('sys.color.comp_background_primary'))
                .border({ width: 0.6, color: $r('sys.color.comp_divider') })
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.setBatchModeAnimated(true);
                })

                Button({ type: ButtonType.Capsule }) {
                  Row({ space: Spacing.XS + 2 }) {
                    SymbolGlyph($r('sys.symbol.square_grid_2x2'))
                      .fontSize(IconSize.SM)
                      .fontColor([$r('sys.color.icon_emphasize')])
                    Text(tr('共享应用库', 'Shared Apps', this.appLang))
                      .fontSize(FontSize.BODY_MD)
                      .fontColor($r('sys.color.font_primary'))
                  }
                }
                .height(ControlSize.BTN_MD)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .backgroundColor($r('sys.color.comp_background_primary'))
                .border({ width: 0.6, color: $r('sys.color.comp_divider') })
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.showSharedPoolSheet = true;
                })
                .bindSheet($$this.showSharedPoolSheet, this.sharedPoolSheetBuilder(), {
                  preferType: this.computeSheetType(),
                  width: this.computeSheetWidth(760),
                  height: this.computeSheetHeight(620),
                  blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
                  dragBar: false,
                  showClose: false,
                  shadow: ShadowStyle.OUTER_DEFAULT_LG
                })

                Button({ type: ButtonType.Capsule }) {
                  Row({ space: Spacing.XS + 2 }) {
                    SymbolGlyph($r('sys.symbol.cloud_and_arrow_down'))
                      .fontSize(IconSize.SM)
                      .fontColor([$r('sys.color.icon_emphasize')])
                    Text(isPhoneStandaloneOnlyMode(this.hostCap)
                      ? tr('Google 服务', 'Google Services', this.appLang)
                      : tr('系统固件', 'Firmware', this.appLang))
                      .fontSize(FontSize.BODY_MD)
                      .fontColor($r('sys.color.font_primary'))
                  }
                }
                .height(ControlSize.BTN_MD)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .backgroundColor($r('sys.color.comp_background_primary'))
                .border({ width: 0.6, color: $r('sys.color.comp_divider') })
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.openFirmwareSheet('', '');
                })
                .bindSheet($$this.showFirmwareSheet, this.firmwareSheetBuilder(), {
                  preferType: this.computeSheetType(),
                  width: this.computeSheetWidth(640),
                  height: this.computeSheetHeight(560),
                  blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
                  dragBar: false,
                  showClose: false,
                  shadow: ShadowStyle.OUTER_DEFAULT_LG,
                  onDisappear: (): void => {
                    this.fwEpoch += 1;
                  }
                })

                if (this.getRunningInstanceCount() > 1) {
                  Button({ type: ButtonType.Capsule }) {
                    Row({ space: Spacing.XS + 2 }) {
                      SymbolGlyph($r('sys.symbol.power'))
                        .fontSize(IconSize.SM)
                        .fontColor([$r('sys.color.warning')])
                      Text(tr(`全部停止 (${this.getRunningInstanceCount()})`, `Stop All (${this.getRunningInstanceCount()})`, this.appLang))
                        .fontSize(FontSize.BODY_MD)
                        .fontColor($r('sys.color.warning'))
                    }
                  }
                  .height(ControlSize.BTN_MD)
                  .padding({ left: Spacing.MD, right: Spacing.MD })
                  .backgroundColor('#1AE84026')
                  .hoverEffect(HoverEffect.Highlight)
                  .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                  .onClick(() => {
                    this.stopAllRunningInstances();
                  })
                }
              }
            }

            Row({ space: Spacing.SM }) {
              Button({ type: ButtonType.Capsule }) {
                Row({ space: Spacing.XS + 2 }) {
                  SymbolGlyph($r('sys.symbol.sort'))
                    .fontSize(IconSize.SM)
                    .fontColor([$r('sys.color.icon_secondary')])
                  Text(this.sortBy === 'time'
                    ? tr('按时间', 'By Time', this.appLang)
                    : (this.sortBy === 'name'
                      ? tr('按名称', 'By Name', this.appLang)
                      : tr('按编号', 'By Index', this.appLang)))
                    .fontSize(FontSize.CAPTION)
                    .fontColor($r('sys.color.font_secondary'))
                  SymbolGlyph($r('sys.symbol.chevron_down'))
                    .fontSize(IconSize.XS)
                    .fontColor([$r('sys.color.icon_tertiary')])
                }
              }
              .height(ControlSize.BTN_MD)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .backgroundColor($r('sys.color.comp_background_primary'))
              .border({ width: 0.6, color: $r('sys.color.comp_divider') })
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
              .bindMenu(this.sortMenuBuilder())

              Stack({ alignContent: Alignment.Start }) {
                Column()
                  .width(34)
                  .height(28)
                  .borderRadius(14)
                  .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                  .translate({ x: this.viewMode === 'card' ? 0 : 36 })
                  .animation({ duration: Motion.DUR_SHORT, curve: Motion.SPRING_SNAPPY })

                Row({ space: 2 }) {
                  Button({ type: ButtonType.Normal }) {
                    SymbolGlyph($r('sys.symbol.rectangle_grid_1x2'))
                      .fontSize(IconSize.SM)
                      .fontColor([
                        this.viewMode === 'card'
                          ? $r('sys.color.icon_emphasize')
                          : $r('sys.color.icon_secondary')
                      ])
                  }
                  .width(34)
                  .height(28)
                  .padding(0)
                  .borderRadius(14)
                  .backgroundColor(Color.Transparent)
                  .onClick(() => { this.updateViewMode('card'); })

                  Button({ type: ButtonType.Normal }) {
                    SymbolGlyph($r('sys.symbol.list_bullet'))
                      .fontSize(IconSize.SM)
                      .fontColor([
                        this.viewMode === 'compact'
                          ? $r('sys.color.icon_emphasize')
                          : $r('sys.color.icon_secondary')
                      ])
                  }
                  .width(34)
                  .height(28)
                  .padding(0)
                  .borderRadius(14)
                  .backgroundColor(Color.Transparent)
                  .onClick(() => { this.updateViewMode('compact'); })
                }
              }
              .padding(3)
              .borderRadius(Radius.CAPSULE)
              .backgroundColor($r('sys.color.comp_background_primary'))
              .border({ width: 0.6, color: $r('sys.color.comp_divider') })
            }
          }
          .width('100%')
          .transition(Motion.toolbarSwapTransition())
        }
      } else {
        Flex({
          wrap: FlexWrap.Wrap,
          justifyContent: FlexAlign.SpaceBetween,
          alignItems: ItemAlign.Center,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
        }) {
          Row({ space: Spacing.SM }) {
            Row({ space: Spacing.XS + 2 }) {
              Checkbox()
                .select(this.selectedIds.length > 0 && this.selectedIds.length === this.instances.length)
                .selectedColor($r('sys.color.brand'))
                .width(18)
                .height(18)
                .onChange(() => {
                  this.toggleSelectAll();
                })
              Text(tr(`全选 (${this.selectedIds.length}/${this.instances.length})`, `Select All (${this.selectedIds.length}/${this.instances.length})`, this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_primary'))
            }
            .onClick(() => { this.toggleSelectAll(); })

            Button(tr('启动', 'Start', this.appLang), { type: ButtonType.Capsule })
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_on_primary'))
              .backgroundColor($r('sys.color.brand'))
              .enabled(this.selectedIds.length > 0)
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .onClick(() => {
                this.batchStartSelected();
              })

            Button(tr('关闭', 'Stop', this.appLang), { type: ButtonType.Capsule })
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_primary'))
              .backgroundColor($r('sys.color.comp_background_primary'))
              .border({ width: 0.6, color: $r('sys.color.comp_divider') })
              .enabled(this.getRunningInstanceCount() > 0)
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .onClick(() => { this.batchStopSelected(); })

            Button({ type: ButtonType.Capsule }) {
              Row({ space: Spacing.XS }) {
                Text(tr('更多', 'More', this.appLang))
                  .fontSize(FontSize.CAPTION)
                  .fontColor($r('sys.color.font_primary'))
                SymbolGlyph($r('sys.symbol.chevron_down'))
                  .fontSize(IconSize.XS)
                  .fontColor([$r('sys.color.icon_secondary')])
              }
            }
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.SM + 2 })
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: 0.6, color: $r('sys.color.comp_divider') })
            .hoverEffect(HoverEffect.Highlight)
            .bindMenu(this.batchMoreMenuBuilder())
          }

          Button(tr('取消批量', 'Done', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_emphasize'))
            .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
            .onClick(() => {
              this.setBatchModeAnimated(false);
            })
        }
        .width('100%')
        .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM, bottom: Spacing.SM })
        .borderRadius(Radius.CARD)
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: 0.6, color: $r('sys.color.comp_divider') })
        .transition(Motion.toolbarSwapTransition())
      }

      // Instance List / Adaptive 2-Column Grid (Huawei Pad Multi-Device Grid Guidelines)
      if (this.winWidthVp >= 960 && this.viewMode === 'card' && this.instances.length >= 2) {
        Grid() {
          ForEach(
            this.instances,
            (inst: DeviceInstance) => {
              GridItem() {
                this.deviceMobileCard(inst)
              }
              .transition(Motion.cardTransition())
            },
            (inst: DeviceInstance): string =>
              `g_${inst.id}_${inst.name}_${inst.baseImageId}_${this.isInstanceFirmwareReady(inst) ? 1 : 0}_${inst.runMode}_${inst.gpuMode}_${inst.refreshRate}_${inst.cpuCores}_${inst.memLimitMb}_${this.isInstanceRunning(inst) ? 1 : 0}_${this.isInstancePaused(inst.id) ? 1 : 0}_${this.isInstanceWmReady(inst.id) ? 1 : 0}_${this.batchMode ? 1 : 0}_${this.selectedIds.length}_${this.bp}_${this.fwEpoch}_${this.appLang}`
          )
        }
        .columnsTemplate('1fr 1fr')
        .columnsGap(Spacing.MD)
        .rowsGap(Spacing.MD)
        .width('100%')
        .layoutWeight(1)
        .padding({ top: Spacing.XS, bottom: Spacing.MD })
        .scrollBar(BarState.Auto)
        .scrollBarWidth(3)
        .scrollBarColor($r('sys.color.comp_divider'))
      } else {
        List({ space: this.viewMode === 'card' ? Spacing.MD : Spacing.SM }) {
          ForEach(
            this.instances,
            (inst: DeviceInstance) => {
              ListItem() {
                if (this.bp === 'sm') {
                  this.deviceMobileCard(inst)
                } else if (this.viewMode === 'card') {
                  this.deviceCardRow(inst)
                } else {
                  this.deviceCompactRow(inst)
                }
              }
              .transition(Motion.cardTransition())
            },
            (inst: DeviceInstance): string =>
              `${inst.id}_${inst.name}_${inst.baseImageId}_${this.isInstanceFirmwareReady(inst) ? 1 : 0}_${inst.runMode}_${inst.gpuMode}_${inst.refreshRate}_${inst.cpuCores}_${inst.memLimitMb}_${this.isInstanceRunning(inst) ? 1 : 0}_${this.isInstancePaused(inst.id) ? 1 : 0}_${this.isInstanceWmReady(inst.id) ? 1 : 0}_${this.batchMode ? 1 : 0}_${this.selectedIds.length}_${this.viewMode}_${this.bp}_${this.fwEpoch}_${this.appLang}`
          )
        }
        .width('100%')
        .layoutWeight(1)
        .padding({ top: Spacing.XS, bottom: Spacing.MD })
        .scrollBar(BarState.Auto)
        .scrollBarWidth(3)
        .scrollBarColor($r('sys.color.comp_divider'))
      }
    }
    .width('100%')
    .height('100%')
    .padding({
      left: this.bp === 'sm' ? Spacing.LG : Spacing.XL,
      right: this.bp === 'sm' ? Spacing.LG : Spacing.XL,
      top: Spacing.LG,
      bottom: Spacing.SM
    })
  }

  @Builder
  private appsSearchInputBox() {
    Row({ space: Spacing.SM }) {
      SymbolGlyph($r('sys.symbol.magnifyingglass'))
        .fontSize(IconSize.SM)
        .fontColor([$r('sys.color.icon_tertiary')])
      TextInput({
        placeholder: tr('搜索应用名称或包名...', 'Search apps or packages...', this.appLang),
        text: this.searchQuery
      })
        .layoutWeight(1)
        .height(ControlSize.INPUT_H)
        .fontSize(FontSize.BODY_MD)
        .fontColor($r('sys.color.font_primary'))
        .placeholderColor($r('sys.color.font_tertiary'))
        .backgroundColor(Color.Transparent)
        .padding({ left: 0, right: 0 })
        .onChange((val: string) => {
          this.searchQuery = val;
        })
    }
    .width('100%')
    .height(ControlSize.BTN_MD)
    .padding({ left: Spacing.LG, right: Spacing.MD })
    .borderRadius(Radius.CAPSULE)
    .backgroundColor($r('sys.color.comp_background_primary'))
    .border({ width: 0.6, color: $r('sys.color.comp_divider') })
    .alignItems(VerticalAlign.Center)
  }

  @Builder
  private appsFilterActionGroup() {
    Row({ space: Spacing.SM }) {
      Row({ space: Spacing.XS }) {
        Button(tr('全部', 'All', this.appLang), { type: ButtonType.Normal })
          .height(28)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .borderRadius(14)
          .fontSize(FontSize.CAPTION)
          .fontColor(this.appFilter === 'all' ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
          .backgroundColor(this.appFilter === 'all' ? $r('sys.color.brand') : Color.Transparent)
          .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
          .onClick(() => {
            this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => { this.appFilter = 'all'; });
          })
        Button(tr('第三方', 'User', this.appLang), { type: ButtonType.Normal })
          .height(28)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .borderRadius(14)
          .fontSize(FontSize.CAPTION)
          .fontColor(this.appFilter === 'user' ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
          .backgroundColor(this.appFilter === 'user' ? $r('sys.color.brand') : Color.Transparent)
          .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
          .onClick(() => {
            this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => { this.appFilter = 'user'; });
          })
        Button(tr('系统', 'System', this.appLang), { type: ButtonType.Normal })
          .height(28)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .borderRadius(14)
          .fontSize(FontSize.CAPTION)
          .fontColor(this.appFilter === 'system' ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
          .backgroundColor(this.appFilter === 'system' ? $r('sys.color.brand') : Color.Transparent)
          .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
          .onClick(() => {
            this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => { this.appFilter = 'system'; });
          })
      }
      .padding(3)
      .borderRadius(Radius.CAPSULE)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })

      if (this.bp === 'sm') {
        Blank()
      }

      Button({ type: ButtonType.Capsule }) {
        Row({ space: 4 }) {
          SymbolGlyph($r('sys.symbol.bolt_fill'))
            .fontSize(IconSize.SM)
            .fontColor([this.running ? $r('sys.color.icon_emphasize') : $r('sys.color.icon_tertiary')])
          Text(this.aotPrecompileActive
            ? (this.bp === 'sm' ? `${this.aotProgressPct}%` : tr(`预编译 ${this.aotProgressPct}%`, `AOT ${this.aotProgressPct}%`, this.appLang))
            : (this.bp === 'sm' ? tr('预编译', 'AOT', this.appLang) : tr('预编译加速', 'Precompile', this.appLang)))
            .fontSize(FontSize.CAPTION)
            .fontWeight(this.aotPrecompileActive ? FontWeight.Medium : FontWeight.Normal)
            .fontColor(this.running ? $r('sys.color.font_emphasize') : $r('sys.color.font_tertiary'))
            .maxLines(1)
        }
      }
      .height(ControlSize.BTN_MD)
      .padding({ left: this.bp === 'sm' ? Spacing.SM + 2 : Spacing.MD, right: this.bp === 'sm' ? Spacing.SM + 2 : Spacing.MD })
      .backgroundColor(this.aotPrecompileActive ? $r('sys.color.comp_emphasize_tertiary') : $r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: this.aotPrecompileActive ? $r('sys.color.brand') : $r('sys.color.comp_divider') })
      .enabled(this.running)
      .opacity(this.running ? 1.0 : 0.55)
      .hoverEffect(HoverEffect.Highlight)
      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
      .onClick(() => {
        const targetInst: DeviceInstance | undefined = this.getInstanceById(this.resolveAppsDaemonId()) ?? this.instances[0];
        this.openAotPrecompileSheet(targetInst);
      })

      Button({ type: ButtonType.Capsule }) {
        Row({ space: Spacing.XS + 2 }) {
          SymbolGlyph($r('sys.symbol.plus_square'))
            .fontSize(IconSize.SM)
            .fontColor([this.running ? $r('sys.color.icon_emphasize') : $r('sys.color.icon_tertiary')])
          if (this.bp !== 'sm') {
            Text(this.installingApk
              ? tr('安装中...', 'Installing...', this.appLang)
              : tr('安装 APK', 'Install APK', this.appLang))
              .fontSize(FontSize.CAPTION)
              .fontColor(this.running ? $r('sys.color.font_emphasize') : $r('sys.color.font_tertiary'))
          }
        }
      }
      .height(ControlSize.BTN_MD)
      .padding({ left: Spacing.MD, right: Spacing.MD })
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .enabled(this.running && !this.installingApk)
      .opacity(this.running ? 1.0 : 0.55)
      .hoverEffect(HoverEffect.Highlight)
      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
      .onClick(() => {
        this.pickAndInstallOfflineApk();
      })

      Button({ type: ButtonType.Capsule }) {
        Row({ space: Spacing.XS + 2 }) {
          SymbolGlyph($r('sys.symbol.arrow_clockwise'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.icon_primary')])
          if (this.bp !== 'sm') {
            Text(tr('刷新', 'Refresh', this.appLang))
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_primary'))
          }
        }
      }
      .height(ControlSize.BTN_MD)
      .padding({ left: Spacing.MD, right: Spacing.MD })
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .enabled(this.wmAgentReady && !this.loadingApps)
      .hoverEffect(HoverEffect.Highlight)
      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
      .onClick(() => {
        this.refreshApps(true);
      })
    }
    .width(this.bp === 'sm' ? '100%' : undefined)
    .flexShrink(0)
    .alignItems(VerticalAlign.Center)
  }

  @Builder
  private appsWorkspace() {
    Column({ space: this.bp === 'sm' ? Spacing.MD : Spacing.LG }) {
      if (this.bp === 'sm') {
        Column({ space: Spacing.SM }) {
          this.appsSearchInputBox()
          this.appsFilterActionGroup()
        }
        .width('100%')
      } else {
        Row({ space: Spacing.SM }) {
          Row() {
            this.appsSearchInputBox()
          }
          .layoutWeight(1)
          .constraintSize({ minWidth: 160 })

          this.appsFilterActionGroup()
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
      }

      if (!this.wmAgentReady && this.appList.length > 0) {
        Row({ space: Spacing.SM }) {
          if (this.running) {
            LoadingProgress()
              .width(16)
              .height(16)
              .color($r('sys.color.brand'))
            Text(tr('Android 14 正在启动，即将同步最新应用列表...', 'Starting Android 14, syncing apps shortly...', this.appLang))
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_emphasize'))
          } else {
            SymbolGlyph($r('sys.symbol.info_circle'))
              .fontSize(IconSize.SM)
              .fontColor([$r('sys.color.icon_emphasize')])
            Text(supportsFreeformAppWindow(this.hostCap)
              ? tr(
                  '离线应用列表（融合模式）：点击任意应用图标即可自动启动融合设备并在独立原生窗口中运行',
                  'Offline App List (Fusion Mode): click any app to auto-start and open in its own window',
                  this.appLang
                )
              : tr(
                  '离线应用列表：手机模式当前以传统模拟器独立窗口运行，点击应用将直接在该窗口中打开（自由窗口将在后续版本开放）',
                  'Offline App List: Phone Mode runs in Traditional Emulator standalone window; tap an app to open it there (Freeform window coming soon)',
                  this.appLang
                ))
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_emphasize'))
              .layoutWeight(1)
          }
        }
        .width('100%')
        .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM, bottom: Spacing.SM })
        .borderRadius(Radius.MD)
        .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
      }

      if (!this.wmAgentReady && this.appList.length === 0) {
        Column({ space: Spacing.MD }) {
          if (this.running) {
            LoadingProgress()
              .width(ControlSize.BTN_MD)
              .height(ControlSize.BTN_MD)
              .color($r('sys.color.brand'))
            Text(tr('Android 14 正在启动，应用列表即将自动同步...', 'Starting Android 14, syncing app list...', this.appLang))
              .fontSize(FontSize.BODY_LG)
              .fontColor($r('sys.color.font_secondary'))
          } else {
            SymbolGlyph($r('sys.symbol.square_grid_2x2'))
              .fontSize(IconSize.XL)
              .fontColor([$r('sys.color.icon_tertiary')])
            Text(tr('尚未缓存离线应用列表', 'No Cached Apps Yet', this.appLang))
              .fontSize(FontSize.TITLE_SM)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
            Text(supportsFreeformAppWindow(this.hostCap)
              ? tr(
                  '首次启动设备完成应用同步后，关机状态下也可直接在此点击应用自动开机并打开独立窗口',
                  'After the first boot syncs apps, you can launch any app directly from here even when stopped',
                  this.appLang
                )
              : tr(
                  '首次启动设备完成应用同步后，可直接在此点击应用并在传统模拟器独立窗口中打开',
                  'After the first boot syncs apps, you can tap any app here to open it inside the standalone emulator window',
                  this.appLang
                ))
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_tertiary'))
              .textAlign(TextAlign.Center)
            Button(tr('返回设备列表启动', 'Go to Devices', this.appLang), { type: ButtonType.Capsule })
              .height(ControlSize.BTN_MD)
              .padding({ left: Spacing.XL, right: Spacing.XL })
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_on_primary'))
              .backgroundColor($r('sys.color.brand'))
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
              .onClick(() => { this.switchNavAnimated('devices'); })
          }
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      } else if (this.getFilteredApps().length === 0) {
        Column({ space: Spacing.SM }) {
          Text(this.loadingApps
            ? tr('正在同步应用与图标...', 'Syncing apps and icons...', this.appLang)
            : tr('没有找到匹配的 Android 应用', 'No matching Android apps found', this.appLang))
            .fontSize(FontSize.BODY_LG)
            .fontColor($r('sys.color.font_secondary'))
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      } else {
        Grid() {
          ForEach(
            this.getFilteredApps(),
            (app: AndroidAppItem) => {
              GridItem() {
                Column({ space: Spacing.MD }) {
                  Column({ space: Spacing.SM }) {
                    if (this.iconsDir.length > 0 && app.iconFile.length > 0) {
                      Image(`file://${this.iconsDir}/${app.iconFile}`)
                        .width(56)
                        .height(56)
                        .borderRadius(Radius.MD + 2)
                        .objectFit(ImageFit.Contain)
                    } else {
                      Row() {
                        Text(app.label.length > 0 ? app.label.substring(0, 1).toUpperCase() : 'A')
                          .fontSize(IconSize.LG)
                          .fontWeight(FontWeight.Bold)
                          .fontColor($r('sys.color.font_on_primary'))
                      }
                      .width(56)
                      .height(56)
                      .borderRadius(Radius.MD + 2)
                      .backgroundColor($r('sys.color.brand'))
                      .justifyContent(FlexAlign.Center)
                      .alignItems(VerticalAlign.Center)
                    }

                    Text(app.label)
                      .fontSize(FontSize.BODY_MD)
                      .fontWeight(FontWeight.Medium)
                      .fontColor($r('sys.color.font_primary'))
                      .maxLines(1)
                      .textOverflow({ overflow: TextOverflow.Ellipsis })
                      .textAlign(TextAlign.Center)
                      .width('100%')
                  }
                  .width('100%')
                  .alignItems(HorizontalAlign.Center)
                  .onClick(() => {
                    this.openAndroidAppWindow(app.packageName, app.component, app.label, -1);
                  })

                  if (supportsFreeformAppWindow(this.hostCap)) {
                  Row({ space: Spacing.XS + 2 }) {
                    Button({ type: ButtonType.Normal }) {
                      Row({ space: 3 }) {
                        SymbolGlyph($r('sys.symbol.screen_rotation'))
                          .fontSize(IconSize.XS)
                          .fontColor([$r('sys.color.icon_secondary')])
                          .flexShrink(0)
                        Text(this.getEffectiveModeLabel(app))
                          .fontSize(FontSize.BADGE)
                          .fontColor($r('sys.color.font_secondary'))
                          .maxLines(1)
                          .textOverflow({ overflow: TextOverflow.Ellipsis })
                          .flexShrink(1)
                      }
                      .alignItems(VerticalAlign.Center)
                    }
                    .height(ControlSize.BTN_XS)
                    .padding({ left: 7, right: 7 })
                    .flexShrink(1)
                    .borderRadius(Radius.MD)
                    .backgroundColor($r('sys.color.background_secondary'))
                    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.94 })
                    .bindMenu(this.appCardSettingsMenuBuilder(app))

                    Button({ type: ButtonType.Normal }) {
                      Row({ space: 3 }) {
                        SymbolGlyph(this.isAppPinned(app.packageName) ? $r('sys.symbol.pin_fill') : $r('sys.symbol.pin'))
                          .fontSize(IconSize.XS)
                          .fontColor([
                            this.isAppPinned(app.packageName)
                              ? $r('sys.color.confirm')
                              : $r('sys.color.icon_emphasize')
                          ])
                          .flexShrink(0)
                        Text(this.isAppPinned(app.packageName)
                          ? tr('已加桌', 'Pinned', this.appLang)
                          : tr('加桌', 'Pin', this.appLang))
                          .fontSize(FontSize.BADGE)
                          .fontColor(
                            this.isAppPinned(app.packageName)
                              ? $r('sys.color.confirm')
                              : $r('sys.color.font_emphasize')
                          )
                          .maxLines(1)
                          .textOverflow({ overflow: TextOverflow.Ellipsis })
                          .flexShrink(1)
                      }
                      .alignItems(VerticalAlign.Center)
                    }
                    .height(ControlSize.BTN_XS)
                    .padding({ left: 7, right: 7 })
                    .flexShrink(1)
                    .borderRadius(Radius.MD)
                    .backgroundColor(
                      this.isAppPinned(app.packageName)
                        ? '#1F64BB5C'
                        : $r('sys.color.comp_emphasize_tertiary')
                    )
                    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.94 })
                    .onClick(() => { this.toggleDesktopShortcut(app); })
                  }
                  .width('100%')
                  .justifyContent(FlexAlign.SpaceBetween)
                  } else {
                    Row({ space: Spacing.XS }) {
                      Button(tr('打开', 'Open', this.appLang), { type: ButtonType.Capsule })
                        .layoutWeight(1)
                        .height(ControlSize.BTN_XS)
                        .padding({ left: Spacing.SM, right: Spacing.SM })
                        .fontSize(FontSize.BADGE)
                        .fontColor($r('sys.color.font_emphasize'))
                        .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                        .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.94 })
                        .onClick(() => {
                          this.openAndroidAppWindow(app.packageName, app.component, app.label, -1);
                        })

                      Button({ type: ButtonType.Circle }) {
                        SymbolGlyph($r('sys.symbol.bolt_fill'))
                          .fontSize(IconSize.XS)
                          .fontColor([this.running ? $r('sys.color.icon_emphasize') : $r('sys.color.icon_tertiary')])
                      }
                      .width(ControlSize.BTN_XS)
                      .height(ControlSize.BTN_XS)
                      .backgroundColor($r('sys.color.background_secondary'))
                      .border({ width: 0.5, color: $r('sys.color.comp_divider') })
                      .enabled(this.running)
                      .opacity(this.running ? 1.0 : 0.45)
                      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
                      .onClick(() => {
                        const targetInst: DeviceInstance | undefined = this.getInstanceById(this.resolveAppsDaemonId()) ?? this.instances[0];
                        this.openAotPrecompileSheet(targetInst, app.packageName, app.label || app.packageName);
                      })
                    }
                    .width('100%')
                    .alignItems(VerticalAlign.Center)
                  }
                }
                .width('100%')
                .padding({ left: 10, right: 10, top: Spacing.LG, bottom: Spacing.MD })
                .borderRadius(Radius.CARD)
                .backgroundColor($r('sys.color.comp_background_primary'))
                .border({
                  width: this.hoveredAppPkg === app.packageName ? 1.0 : 0.6,
                  color: this.hoveredAppPkg === app.packageName
                    ? $r('sys.color.brand')
                    : $r('sys.color.comp_divider')
                })
                .shadow(this.hoveredAppPkg === app.packageName ? ShadowStyle.OUTER_DEFAULT_SM : ShadowStyle.OUTER_DEFAULT_XS)
                .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.97 })
                .onHover((isHover: boolean) => {
                  this.hoveredAppPkg = isHover ? app.packageName : (this.hoveredAppPkg === app.packageName ? '' : this.hoveredAppPkg);
                })
              }
            },
            (app: AndroidAppItem): string => `${app.packageName}_${app.label}_${app.iconFile}_${this.prefEpoch}_${this.isAppPinned(app.packageName) ? '1' : '0'}_${this.appLang}`
          )
        }
        .columnsTemplate(this.getAppsColumnsTemplate())
        .columnsGap(Spacing.MD)
        .rowsGap(Spacing.MD)
        .padding({ top: Spacing.XS, bottom: Spacing.MD })
        .scrollBar(BarState.Auto)
        .scrollBarWidth(3)
        .scrollBarColor($r('sys.color.comp_divider'))
        .width('100%')
        .layoutWeight(1)
      }
    }
    .width('100%')
    .height('100%')
    .padding({
      left: this.bp === 'sm' ? Spacing.LG : Spacing.XL,
      right: this.bp === 'sm' ? Spacing.LG : Spacing.XL,
      top: Spacing.LG,
      bottom: Spacing.SM
    })
  }

  @Builder
  private mobileBottomTabItem(key: string, label: string, iconRes: Resource, badgeCount: number, onTap: () => void) {
    Column({ space: 2 }) {
      Stack({ alignContent: Alignment.TopEnd }) {
        SymbolGlyph(iconRes)
          .fontSize(IconSize.MD)
          .fontColor([
            this.activeNav === key
              ? $r('sys.color.icon_emphasize')
              : $r('sys.color.icon_secondary')
          ])
        if (this.getNavBadgeCount(key) > 0) {
          Text(`${this.getNavBadgeCount(key)}`)
            .fontSize(9)
            .fontColor($r('sys.color.font_on_primary'))
            .padding({ left: 4, right: 4, top: 1, bottom: 1 })
            .borderRadius(7)
            .backgroundColor($r('sys.color.brand'))
            .offset({ x: 8, y: -4 })
        }
      }
      Text(label)
        .fontSize(FontSize.BADGE)
        .fontWeight(this.activeNav === key ? FontWeight.Medium : FontWeight.Normal)
        .fontColor(
          this.activeNav === key
            ? $r('sys.color.font_emphasize')
            : $r('sys.color.font_secondary')
        )
    }
    .layoutWeight(1)
    .height('100%')
    .justifyContent(FlexAlign.Center)
    .alignItems(HorizontalAlign.Center)
    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.94 })
    .onClick(onTap)
  }

  private hasWorkbenchSessions(): boolean {
    if (!useIntegratedWorkbench()) {
      return false;
    }
    if (this.embedSlots.length > 0) {
      return true;
    }
    if (isFoldableExpanded() && this.running) {
      const act: DeviceInstance | undefined = this.getInstanceById(this.activeInstanceId);
      if (act && act.runMode === 'emulator') {
        return true;
      }
    }
    return false;
  }

  private isViewingWorkbenchDevice(): boolean {
    if (!this.hasWorkbenchSessions()) {
      return false;
    }
    return this.activeWorkbenchTab !== 'manager';
  }

  private computeFoldFitW(): number {
    const inst: DeviceInstance | undefined = this.getInstanceById(this.activeInstanceId);
    const dw: number = inst ? inst.width : 720;
    const dh: number = inst ? inst.height : 1280;
    const aspect: number = dw / Math.max(1, dh);
    const sw: number = Math.max(120, this.foldStageW);
    const sh: number = Math.max(120, this.foldStageH);
    return (sw / sh > aspect) ? (sh * aspect) : sw;
  }

  private computeFoldFitH(): number {
    const inst: DeviceInstance | undefined = this.getInstanceById(this.activeInstanceId);
    const dw: number = inst ? inst.width : 720;
    const dh: number = inst ? inst.height : 1280;
    const aspect: number = dw / Math.max(1, dh);
    const sw: number = Math.max(120, this.foldStageW);
    const sh: number = Math.max(120, this.foldStageH);
    return (sw / sh > aspect) ? sh : (sw / aspect);
  }

  @Builder
  private workbenchTabStrip() {
    Row({ space: Spacing.SM }) {
      Button({ type: ButtonType.Capsule }) {
        Row({ space: Spacing.XS + 2 }) {
          SymbolGlyph($r('sys.symbol.display'))
            .fontSize(IconSize.XS)
            .fontColor([this.activeWorkbenchTab === 'manager' ? $r('sys.color.icon_on_primary') : $r('sys.color.icon_secondary')])
          Text(tr('设备管理', 'Devices', this.appLang))
            .fontSize(FontSize.CAPTION)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.activeWorkbenchTab === 'manager' ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
        }
      }
      .height(30)
      .padding({ left: Spacing.MD, right: Spacing.MD })
      .backgroundColor(this.activeWorkbenchTab === 'manager' ? $r('sys.color.brand') : $r('sys.color.background_secondary'))
      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
      .onClick(() => {
        this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => {
          this.activeWorkbenchTab = 'manager';
          this.workbenchFullscreen = false;
        });
      })

      Scroll() {
        Row({ space: Spacing.SM }) {
          ForEach(
            this.embedSlots,
            (slot: EmbedWorkbenchSlot) => {
              Row({ space: Spacing.XS + 2 }) {
                Circle({ width: 6, height: 6 })
                  .fill($r('sys.color.confirm'))
                Text(slot.name)
                  .fontSize(FontSize.CAPTION)
                  .fontWeight(this.activeWorkbenchTab === slot.instanceId ? FontWeight.Medium : FontWeight.Normal)
                  .fontColor(this.activeWorkbenchTab === slot.instanceId ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                  .maxLines(1)
                  .constraintSize({ maxWidth: 140 })
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                SymbolGlyph($r('sys.symbol.xmark'))
                  .fontSize(12)
                  .fontColor([this.activeWorkbenchTab === slot.instanceId ? $r('sys.color.icon_on_primary') : $r('sys.color.icon_tertiary')])
                  .onClick(() => {
                    const inst: DeviceInstance | undefined = this.getInstanceById(slot.instanceId);
                    if (inst) {
                      this.stopInstanceById(inst);
                    } else {
                      this.closeEmbeddedWorkbenchSlot(slot.instanceId);
                    }
                  })
              }
              .height(30)
              .padding({ left: Spacing.MD, right: Spacing.SM + 2 })
              .borderRadius(15)
              .backgroundColor(this.activeWorkbenchTab === slot.instanceId ? $r('sys.color.brand') : $r('sys.color.background_secondary'))
              .alignItems(VerticalAlign.Center)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
              .onClick(() => {
                this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => {
                  this.activeWorkbenchTab = slot.instanceId;
                });
              })
            },
            (slot: EmbedWorkbenchSlot): string => `wb_${slot.slotIdx}_${slot.instanceId}_${this.activeWorkbenchTab === slot.instanceId ? 1 : 0}`
          )

          if (isFoldableExpanded() && this.running && this.embedSlots.length === 0) {
            Row({ space: Spacing.XS + 2 }) {
              Circle({ width: 6, height: 6 })
                .fill($r('sys.color.confirm'))
              Text(this.getInstanceById(this.activeInstanceId)?.name ?? tr('运行中设备', 'Running Device', this.appLang))
                .fontSize(FontSize.CAPTION)
                .fontWeight(this.activeWorkbenchTab === this.activeInstanceId ? FontWeight.Medium : FontWeight.Normal)
                .fontColor(this.activeWorkbenchTab === this.activeInstanceId ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                .maxLines(1)
            }
            .height(30)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .borderRadius(15)
            .backgroundColor(this.activeWorkbenchTab === this.activeInstanceId ? $r('sys.color.brand') : $r('sys.color.background_secondary'))
            .alignItems(VerticalAlign.Center)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
            .onClick(() => {
              native.setDisplayVisible(0, true);
              this.runAnimated(Motion.SPRING_SNAPPY, Motion.DUR_SHORT, () => {
                this.activeWorkbenchTab = this.activeInstanceId;
              });
            })
          }
        }
      }
      .scrollable(ScrollDirection.Horizontal)
      .scrollBar(BarState.Off)
      .layoutWeight(1)

      if (this.isViewingWorkbenchDevice()) {
        Button({ type: ButtonType.Capsule }) {
          Row({ space: Spacing.XS }) {
            SymbolGlyph($r('sys.symbol.arrow_up_left_and_arrow_down_right'))
              .fontSize(IconSize.XS)
              .fontColor([$r('sys.color.icon_emphasize')])
            Text(tr('全屏', 'Fullscreen', this.appLang))
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_emphasize'))
          }
        }
        .height(30)
        .padding({ left: Spacing.MD, right: Spacing.MD })
        .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
        .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
        .onClick(() => {
          this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_SHORT, () => {
            this.workbenchFullscreen = true;
          });
        })
      }
    }
    .width('100%')
    .height(42)
    .padding({ left: Spacing.LG, right: Spacing.LG })
    .backgroundColor($r('sys.color.comp_background_primary'))
    .border({ width: { bottom: 0.6 }, color: $r('sys.color.comp_divider') })
    .alignItems(VerticalAlign.Center)
  }

  @Builder
  private workbenchLiveStage() {
    Stack({ alignContent: Alignment.TopEnd }) {
      // Tablet Plan A: Isolated EmbeddedUIExtensionAbility live slots (kept mounted across tab switches)
      ForEach(
        this.embedSlots,
        (slot: EmbedWorkbenchSlot) => {
          Stack() {
            EmbeddedComponent(
              {
                bundleName: getAppBundleName(),
                abilityName: slot.abilityName,
                parameters: {
                  'instanceId': slot.instanceId,
                  'instanceName': slot.name,
                  'resolutionKey': slot.resKey,
                }
              },
              EmbeddedType.EMBEDDED_UI_EXTENSION
            )
              .width('100%')
              .height('100%')
              .onTerminated(() => {
                this.closeEmbeddedWorkbenchSlot(slot.instanceId);
              })
              .onError(() => {
                this.handleEmbeddedSlotError(slot);
              })
          }
          .width('100%')
          .height('100%')
          .visibility(this.activeWorkbenchTab === slot.instanceId ? Visibility.Visible : Visibility.None)
        },
        (slot: EmbedWorkbenchSlot): string => `embed_${slot.slotIdx}_${slot.instanceId}`
      )

      // Foldable Expanded: Direct in-process live viewport (shares graphics context with Fusion Mode)
      if (isFoldableExpanded() && this.running && this.embedSlots.length === 0 &&
          this.activeWorkbenchTab === this.activeInstanceId) {
        Column({ space: 0 }) {
          Stack({ alignContent: Alignment.Center }) {
            XComponent({
              id: 'svbox_display_0',
              type: XComponentType.SURFACE,
              libraryname: 'entry'
            })
              .width(this.computeFoldFitW())
              .height(this.computeFoldFitH())
              .backgroundColor('#000000')
          }
          .width('100%')
          .layoutWeight(1)
          .backgroundColor('#0D0F14')
          .onAreaChange((_oldVal: Area, newVal: Area) => {
            const w: number = Number(newVal.width);
            const h: number = Number(newVal.height);
            if (w > 100 && h > 100) {
              this.foldStageW = w;
              this.foldStageH = h;
            }
          })

          if (!this.workbenchFullscreen) {
            Row({ space: Spacing.XL }) {
              Button({ type: ButtonType.Circle }) {
                SymbolGlyph($r('sys.symbol.chevron_left'))
                  .fontSize(IconSize.SM)
                  .fontColor([$r('sys.color.icon_primary')])
              }
              .width(ControlSize.BTN_SM)
              .height(ControlSize.BTN_SM)
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .onClick(() => { native.sendNavKey('back'); })

              Button({ type: ButtonType.Circle }) {
                SymbolGlyph($r('sys.symbol.house'))
                  .fontSize(IconSize.SM)
                  .fontColor([$r('sys.color.icon_primary')])
              }
              .width(ControlSize.BTN_SM)
              .height(ControlSize.BTN_SM)
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .onClick(() => { native.sendNavKey('home'); })

              Button({ type: ButtonType.Circle }) {
                SymbolGlyph($r('sys.symbol.rectangle_on_rectangle'))
                  .fontSize(IconSize.SM)
                  .fontColor([$r('sys.color.icon_primary')])
              }
              .width(ControlSize.BTN_SM)
              .height(ControlSize.BTN_SM)
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .onClick(() => { native.sendNavKey('recents'); })
            }
            .width('100%')
            .height(44)
            .justifyContent(FlexAlign.Center)
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: { top: 0.6 }, color: $r('sys.color.comp_divider') })
          }
        }
        .width('100%')
        .height('100%')
      }

      // Floating Exit Fullscreen Pill when maximized
      if (this.workbenchFullscreen) {
        Button({ type: ButtonType.Capsule }) {
          Row({ space: Spacing.XS }) {
            SymbolGlyph($r('sys.symbol.arrow_down_right_and_arrow_up_left'))
              .fontSize(IconSize.XS)
              .fontColor(['#FFFFFF'])
            Text(tr('退出全屏', 'Exit Fullscreen', this.appLang))
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor('#FFFFFF')
          }
        }
        .height(32)
        .padding({ left: Spacing.MD, right: Spacing.MD })
        .backgroundColor('#B3181C24')
        .margin({ top: this.safeTopVp + Spacing.SM, right: Spacing.MD })
        .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.94 })
        .onClick(() => {
          this.runAnimated(Motion.SPRING_SMOOTH, Motion.DUR_SHORT, () => {
            this.workbenchFullscreen = false;
          });
        })
      }
    }
    .width('100%')
    .height('100%')
    .visibility(this.isViewingWorkbenchDevice() ? Visibility.Visible : Visibility.None)
  }

  build() {
    Column({ space: 0 }) {
      // 1. Integrated HarmonyOS Title Bar (hidden during Workbench Fullscreen Maximize)
      // Anchor for Global Settings Half-Modal Sheet
      if (!this.workbenchFullscreen) {
        Row({ space: Spacing.SM }) {
          Row({ space: Spacing.SM }) {
            Image($r('app.media.startIcon'))
              .width(28)
              .height(28)
              .objectFit(ImageFit.Contain)
              .draggable(false)
            Text(tr('SVBox 模拟器', 'SVBox Emulator', this.appLang))
              .fontSize(FontSize.TITLE_SM)
              .fontWeight(FontWeight.Bold)
              .fontColor($r('sys.color.font_primary'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })

            if (this.bp !== 'sm') {
              Text(this.getLocalizedDeviceFormLabel())
                .fontSize(FontSize.BADGE)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_emphasize'))
                .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            }
          }
          .alignItems(VerticalAlign.Center)
          .layoutWeight(1)

          if (this.running && this.bp === 'lg') {
            Row({ space: Spacing.SM }) {
              Circle({ width: 7, height: 7 })
                .fill(this.paused ? $r('sys.color.alert') : $r('sys.color.confirm'))
              Text(tr(
                `${this.refreshRate}Hz · CPU ${Math.round(this.cpuPercent)}% · 内存 ${this.memMb} MB`,
                `${this.refreshRate}Hz · CPU ${Math.round(this.cpuPercent)}% · RAM ${this.memMb} MB`,
                this.appLang
              ))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_secondary'))
            }
            .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.XS + 1, bottom: Spacing.XS + 1 })
            .borderRadius(Radius.MD)
            .backgroundColor($r('sys.color.background_secondary'))
            .transition(Motion.pillPopTransition())
          }
        }
        .width('100%')
        .height(ControlSize.TITLE_BAR_H + (isSystemFreeformWindow() ? 0 : this.safeTopVp))
        .padding({
          top: isSystemFreeformWindow() ? 0 : this.safeTopVp,
          left: Spacing.LG,
          right: isSystemFreeformWindow() ? Math.max(152, this.decorRightAvoidVp) : Spacing.LG
        })
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: { bottom: 0.6 }, color: $r('sys.color.comp_divider') })
        .alignItems(VerticalAlign.Center)
        .bindSheet($$this.showGlobalSettingsSheet, this.globalSettingsSheetBuilder(), {
          preferType: this.computeSheetType(),
          width: this.computeSheetWidth(580),
          height: this.computeSheetHeight(560),
          blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
          dragBar: false,
          showClose: false,
          shadow: ShadowStyle.OUTER_DEFAULT_LG
        })
      }

      // 1b. Integrated Workbench Tab Strip (Tablet Fullscreen Plan A & Foldable Expanded)
      if (!this.workbenchFullscreen && this.hasWorkbenchSessions()) {
        this.workbenchTabStrip()
      }

      // 2. Main Responsive Workspace (Left Rail on md/lg, Full Width on sm)
      // Anchor for Create Instance Half-Modal Sheet (permanent across all breakpoints)
      Row({ space: 0 }) {
        if (this.bp !== 'sm' && !this.workbenchFullscreen) {
          Column({ space: 0 }) {
            Stack({ alignContent: Alignment.TopStart }) {
              Column()
                .width('100%')
                .height(NAV_RAIL_ITEM_H)
                .borderRadius(Radius.MD)
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                .translate({
                  y: (this.activeNav === 'devices'
                    ? 0
                    : (this.activeNav === 'wall' ? 1 : (supportsMultiOpenWall(this.hostCap) ? 2 : 1))) *
                    (NAV_RAIL_ITEM_H + NAV_RAIL_ITEM_GAP)
                })
                .animation({ duration: Motion.DUR_SHORT, curve: Motion.SPRING_SNAPPY })

              Column({ space: NAV_RAIL_ITEM_GAP }) {
                this.navRailItem('devices', tr('设备', 'Devices', this.appLang), $r('sys.symbol.display'), 0)
                if (supportsMultiOpenWall(this.hostCap)) {
                  this.navRailItem('wall', tr('多开墙', 'Wall', this.appLang), $r('sys.symbol.rectangle_on_rectangle'), this.wallInstanceIds.length)
                }
                this.navRailItem('apps', tr('应用', 'Apps', this.appLang), $r('sys.symbol.square_grid_2x2'), this.appList.length)
              }
              .width('100%')
            }
            .width('100%')

            Blank()

            Column({ space: Spacing.XS }) {
              Button({ type: ButtonType.Circle }) {
                SymbolGlyph($r('sys.symbol.gearshape'))
                  .fontSize(IconSize.MD)
                  .fontColor([$r('sys.color.icon_secondary')])
              }
              .width(ControlSize.BTN_LG)
              .height(ControlSize.BTN_LG)
              .backgroundColor(Color.Transparent)
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
              .onClick(() => {
                this.openGlobalSettingsSheet();
              })

              Text(tr('设置', 'Settings', this.appLang))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
            }
            .alignItems(HorizontalAlign.Center)
            .padding({ bottom: Spacing.XS })
          }
          .width(this.bp === 'md' ? 72 : ControlSize.NAV_RAIL_W)
          .height('100%')
          .padding({ left: Spacing.SM, right: Spacing.SM, top: Spacing.LG, bottom: Spacing.MD })
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: { right: 0.6 }, color: $r('sys.color.comp_divider') })
        }

        // Right Workspace Canvas + Persistent Integrated Workbench Live Stage
        // Anchor for Device Settings Half-Modal Sheet
        Stack() {
          Stack() {
            if (this.activeNav === 'devices') {
              Column() {
                this.devicesWorkspace()
              }
              .width('100%')
              .height('100%')
              .transition(Motion.pageSwitchTransition())
            } else if (this.activeNav === 'wall') {
              Column() {
                MultiOpenWallView({
                  instances: this.instances,
                  wallInstanceIds: this.wallInstanceIds,
                  runningStatuses: this.daemonStatuses,
                  wallResolutionKey: this.globalSettings.wallResolutionKey,
                  wallColumns: this.globalSettings.wallColumns,
                  compactLayout: this.bp === 'sm',
                  onStartIntoWall: (inst: DeviceInstance) => {
                    this.startIntoMultiOpenWall(inst);
                  },
                  onBatchStartWall: () => {
                    this.batchStartMultiOpenWall();
                  },
                  onPopOutStandalone: (inst: DeviceInstance) => {
                    this.workbenchFullscreen = false;
                    daemonClient.removeFromWall(inst.id);
                    try {
                      native.daemonRunGuestCmdAsync(inst.id, 'wm size reset', '').catch(() => {});
                    } catch (_w) {
                    }
                    this.openEmulatorWindow(inst);
                  },
                  onHideToBackground: (inst: DeviceInstance) => {
                    this.workbenchFullscreen = false;
                    daemonClient.removeFromWall(inst.id);
                    native.daemonSetDisplayVisible(inst.id, 0, false);
                    this.showToast(tr(`「${inst.name}」已转入后台继续运行`, `"${inst.name}" moved to background`, this.appLang));
                  },
                  onStopInstance: (inst: DeviceInstance) => {
                    this.workbenchFullscreen = false;
                    this.stopInstanceById(inst);
                  },
                  onChangeWallRes: (rk: string) => {
                    const next: GlobalSettings = instanceManager.getGlobalSettings(this.getSandboxFilesDir());
                    next.wallResolutionKey = rk;
                    instanceManager.saveGlobalSettings(this.getSandboxFilesDir(), next);
                    this.globalSettings = next;
                    const wp: ResolutionPresetItem = findPresetByKey(rk);
                    for (let i: number = 0; i < this.wallInstanceIds.length; i++) {
                      const wid: string = this.wallInstanceIds[i];
                      if (daemonClient.isRunning(wid)) {
                        try {
                          native.daemonRunGuestCmdAsync(wid, `wm size ${wp.w}x${wp.h}`, '').catch(() => {});
                        } catch (_w) {
                        }
                      }
                    }
                    this.showToast(tr(`多开墙统一分辨率已设为 ${wp.w}×${wp.h}`, `Multi-Wall resolution set to ${wp.w}×${wp.h}`, this.appLang));
                  },
                  onChangeWallCols: (cols: number) => {
                    const next: GlobalSettings = instanceManager.getGlobalSettings(this.getSandboxFilesDir());
                    next.wallColumns = cols;
                    instanceManager.saveGlobalSettings(this.getSandboxFilesDir(), next);
                    this.globalSettings = next;
                  },
                  onFocusChange: (id: string) => {
                    this.workbenchFullscreen = id.length > 0;
                  },
                })
              }
              .width('100%')
              .height('100%')
              .transition(Motion.pageSwitchTransition())
            } else if (this.activeNav === 'apps') {
              Column() {
                this.appsWorkspace()
              }
              .width('100%')
              .height('100%')
              .transition(Motion.pageSwitchTransition())
            } else {
              Column() {
                this.mobileSettingsWorkspace()
              }
              .width('100%')
              .height('100%')
              .transition(Motion.pageSwitchTransition())
            }
          }
          .width('100%')
          .height('100%')
          .visibility(this.isViewingWorkbenchDevice() ? Visibility.None : Visibility.Visible)
          .bindSheet($$this.showBenchmarkSheet, this.benchmarkSheetBuilder(), {
            preferType: this.computeSheetType(),
            width: this.computeSheetWidth(680),
            height: this.computeSheetHeight(620),
            blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
            dragBar: this.bp === 'sm',
            showClose: false,
            shadow: ShadowStyle.OUTER_DEFAULT_LG,
            onDisappear: (): void => { this.showBenchmarkSheet = false; }
          })

          if (this.hasWorkbenchSessions()) {
            this.workbenchLiveStage()
          }
        }
        .layoutWeight(1)
        .height('100%')
        .backgroundColor($r('sys.color.background_secondary'))
        .bindSheet($$this.showDeviceSettingsSheet, this.deviceSettingsSheetBuilder(), {
          preferType: this.computeSheetType(),
          width: this.computeSheetWidth(780),
          height: this.computeSheetHeight(620),
          blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
          dragBar: false,
          showClose: false,
          shadow: ShadowStyle.OUTER_DEFAULT_LG
        })
      }
      .width('100%')
      .layoutWeight(1)
      .bindSheet($$this.showCreateSheet, this.createSheetBuilder(), {
        preferType: this.computeSheetType(),
        width: this.computeSheetWidth(680),
        height: this.computeSheetHeight(640),
        blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
        dragBar: false,
        showClose: false,
        onDisappear: (): void => {
          this.fwEpoch += 1;
        },
        shadow: ShadowStyle.OUTER_DEFAULT_LG
      })

      // Dedicated permanent anchor for AOT Precompile Sheet (never collides with DeviceSettingsSheet!)
      Row()
        .width(0)
        .height(0)
        .bindSheet($$this.showAotPrecompileSheet, this.aotPrecompileSheetBuilder(), {
          preferType: this.computeSheetType(),
          width: this.computeSheetWidth(640),
          height: this.computeSheetHeight(640),
          blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
          dragBar: false,
          showClose: false,
          shadow: ShadowStyle.OUTER_DEFAULT_LG,
          onDisappear: (): void => {
            this.showAotPrecompileSheet = false;
            this.aotAutoCompilePkg = '';
            this.aotAutoCompileLabel = '';
          }
        })

      // Global Live AOT Precompile Progress Banner (visible on Phone Mode across all tabs!)
      if (!this.workbenchFullscreen && this.bp === 'sm' && this.aotPrecompileActive) {
        Column({ space: 4 }) {
          Row({ space: Spacing.SM }) {
            LoadingProgress().width(14).height(14).color($r('sys.color.brand')).flexShrink(0)
            Text(tr(
              `应用预编译 ${this.aotProgressPct}%${this.aotBatchTotal > 0 ? ` (${Math.min(this.aotBatchDone + 1, this.aotBatchTotal)}/${this.aotBatchTotal}库)` : ''}${this.aotCurrentTask.length > 0 ? ` · ${this.aotCurrentTask}` : ''}`,
              `Precompiling ${this.aotProgressPct}%${this.aotBatchTotal > 0 ? ` (${Math.min(this.aotBatchDone + 1, this.aotBatchTotal)}/${this.aotBatchTotal})` : ''}${this.aotCurrentTask.length > 0 ? ` · ${this.aotCurrentTask}` : ''}`,
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_emphasize'))
              .layoutWeight(1)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(tr('详情 ▸', 'Details ▸', this.appLang))
              .fontSize(FontSize.MICRO)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.brand'))
              .flexShrink(0)
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)

          Progress({ value: Math.max(1, this.aotProgressPct), total: 100, type: ProgressType.Linear })
            .width('100%')
            .height(3)
            .color($r('sys.color.brand'))
            .backgroundColor('#220A59F7')
        }
        .width('100%')
        .padding({ left: Spacing.LG, right: Spacing.LG, top: 7, bottom: 7 })
        .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
        .border({ width: { top: 0.6 }, color: $r('sys.color.comp_divider') })
        .onClick(() => {
          this.openAotPrecompileSheet(this.getInstanceById(this.activeInstanceId) ?? this.instances[0]);
        })
      }

      // 3. Bottom Bar: HarmonyOS Mobile Bottom Navigation (sm) OR Status Footer (md/lg)
      // Anchor for Backup & Restore Half-Modal Sheet
      if (!this.workbenchFullscreen) {
        if (this.bp === 'sm') {
          Row() {
            this.mobileBottomTabItem('devices', tr('设备', 'Devices', this.appLang), $r('sys.symbol.display'), 0, () => {
              this.switchNavAnimated('devices');
            })
            this.mobileBottomTabItem('apps', tr('应用', 'Apps', this.appLang), $r('sys.symbol.square_grid_2x2'), this.appList.length, () => {
              this.switchNavAnimated('apps');
            })
            this.mobileBottomTabItem('settings', tr('设置', 'Settings', this.appLang), $r('sys.symbol.gearshape'), 0, () => {
              this.switchNavAnimated('settings');
            })
          }
          .width('100%')
          .height(56 + this.safeBottomVp)
          .padding({ bottom: this.safeBottomVp })
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: { top: 0.6 }, color: $r('sys.color.comp_divider') })
          .bindSheet($$this.showBackupSheet, this.backupSheetBuilder(), {
            preferType: SheetType.BOTTOM,
            width: '100%',
            height: SheetSize.LARGE,
            blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
            dragBar: true,
            showClose: true,
            title: {
              title: tr('备份与还原', 'Backup & Restore', this.appLang),
              subtitle: this.editingInstance ? `${this.editingInstance.name} (#${this.editingInstance.index})` : ''
            },
            shadow: ShadowStyle.OUTER_DEFAULT_LG
          })
        } else {
          Row({ space: Spacing.MD }) {
            Text(tr(
              `共 ${this.instances.length} 台设备 · ${this.getRunningInstanceCount() > 0 ? `${this.getRunningInstanceCount()} 台运行中` : '全部已停止'}`,
              `${this.instances.length} Devices · ${this.getRunningInstanceCount() > 0 ? `${this.getRunningInstanceCount()} Running` : 'All Stopped'}`,
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_secondary'))

            if (this.cloningBusy) {
              Row({ space: Spacing.XS + 2 }) {
                LoadingProgress().width(14).height(14).color($r('sys.color.brand'))
                Text(tr('正在复制设备数据...', 'Cloning device data...', this.appLang))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_emphasize'))
              }
              .transition(Motion.pillPopTransition())
            } else if (this.aotPrecompileActive) {
              Row({ space: Spacing.XS + 2 }) {
                LoadingProgress().width(14).height(14).color($r('sys.color.brand'))
                Text(tr(
                  `正在预编译 ${this.aotProgressPct}%${this.aotBatchTotal > 0 ? ` (${Math.min(this.aotBatchDone + 1, this.aotBatchTotal)}/${this.aotBatchTotal}库)` : ''}${this.aotCurrentTask.length > 0 ? ` · ${this.aotCurrentTask}` : ''}`,
                  `Precompiling ${this.aotProgressPct}%${this.aotBatchTotal > 0 ? ` (${Math.min(this.aotBatchDone + 1, this.aotBatchTotal)}/${this.aotBatchTotal})` : ''}${this.aotCurrentTask.length > 0 ? ` · ${this.aotCurrentTask}` : ''}`,
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_emphasize'))
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
              }
              .layoutWeight(1)
              .onClick(() => {
                this.openAotPrecompileSheet(this.getInstanceById(this.activeInstanceId) ?? this.instances[0]);
              })
              .transition(Motion.pillPopTransition())
            } else {
              Text(`· ${this.getFooterStatusText()}`)
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
                .layoutWeight(1)
            }

            if (this.bp === 'lg' && this.hostCap) {
              Text(tr(
                `本机预估性能 · 可同时运行 ${getMaxConcurrentSlots(this.hostCap)} 台 · 安全配额 ${formatMbToGb(this.hostCap.safeMemBudgetMb)}`,
                `Host Capacity · Up to ${getMaxConcurrentSlots(this.hostCap)} devices · Safe RAM ${formatMbToGb(this.hostCap.safeMemBudgetMb)}`,
                this.appLang
              ))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
                .maxLines(1)
            }
          }
          .width('100%')
          .height(ControlSize.FOOTER_BAR_H + this.safeBottomVp)
          .padding({ left: Spacing.LG, right: Spacing.LG, bottom: this.safeBottomVp })
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: { top: 0.6 }, color: $r('sys.color.comp_divider') })
          .alignItems(VerticalAlign.Center)
          .bindSheet($$this.showBackupSheet, this.backupSheetBuilder(), {
            preferType: SheetType.CENTER,
            width: this.computeSheetWidth(540),
            height: this.computeSheetHeight(520),
            blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
            dragBar: false,
            showClose: true,
            title: {
              title: tr('备份与还原', 'Backup & Restore', this.appLang),
              subtitle: this.editingInstance ? `${this.editingInstance.name} (#${this.editingInstance.index})` : ''
            },
            shadow: ShadowStyle.OUTER_DEFAULT_LG
          })
        }
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor($r('sys.color.background_secondary'))
    .onAreaChange((_oldVal: Area, newVal: Area) => {
      this.updateBreakpoint(Number(newVal.width));
    })
    .bindSheet($$this.showGmsRegisterSheet, this.gmsRegisterSheetBuilder(), {
      preferType: this.computeSheetType(),
      width: this.computeSheetWidth(900),
      height: this.computeSheetHeight(680),
      blurStyle: BlurStyle.COMPONENT_ULTRA_THICK,
      dragBar: false,
      showClose: false,
      shadow: ShadowStyle.OUTER_DEFAULT_LG
    })
  }
}
