import { fileIo } from '@kit.CoreFileKit';
import { buffer } from '@kit.ArkTS';
import {
  computeDpiForSize,
  findPresetByKey,
  InstanceConfig,
  instanceConfigStore,
  ResolutionPresetItem
} from '../common/AppWindowPrefs';
import { getDeviceFormFactor, getHostCapability, isPhoneStandaloneOnlyMode } from '../common/DeviceProfile';
import { initAppLang, normalizeLangPref, tr } from '../common/I18n';
import { syncExtraMountsConfig } from '../common/ExtraMountsHelper';
import { PersistedMountEntry } from '../common/UserDirHelper';
import { HostCapabilityInfo } from 'libentry.so';

export interface DeviceModelPreset {
  label: string;
  brand: string;
  model: string;
}

export const DEVICE_MODEL_PRESETS: DeviceModelPreset[] = [
  { label: '默认（系统自动识别）', brand: '', model: '' },
  { label: 'Pixel 8 Pro', brand: 'Google', model: 'Pixel 8 Pro' },
  { label: 'Xiaomi 14 Pro', brand: 'Xiaomi', model: '23116PN5BC' },
  { label: 'OnePlus 12', brand: 'OnePlus', model: 'PJD110' },
  { label: 'Galaxy S24 Ultra', brand: 'samsung', model: 'SM-S9280' },
  { label: 'ROG Phone 8', brand: 'asus', model: 'ASUS_AI2401' },
];

export const DISK_SIZE_OPTIONS_GB: number[] = [8, 16, 32, 64, 128];

export function normalizeDiskLimitGb(gb: number | undefined): number {
  if (gb === 8 || gb === 16 || gb === 32 || gb === 64 || gb === 128) {
    return gb;
  }
  return 64;
}

export function normalizeBaseImageId(id: string | undefined): string {
  if (id === 'redroid14_3264' || id === 'redroid14') {
    return id;
  }
  // Legacy 'aosp14_play' (unbootable AVD system.img preview) migrates cleanly to standard 'redroid14'.
  return 'redroid14';
}

export function formatBaseImageLabel(id: string, lang?: string): string {
  if (id === 'redroid14_3264') return tr('Android 14 兼容版 (32/64位)', 'Android 14 Compat (32/64-bit)', lang);
  if (id === 'aosp14_play') return tr('Android 14 Play 版 (64位)', 'Android 14 Play (64-bit)', lang);
  return tr('Android 14 标准版 (64位)', 'Android 14 Standard (64-bit)', lang);
}

export function formatRunModeLabel(runMode: string, lang?: string): string {
  if (isPhoneStandaloneOnlyMode()) {
    return tr('传统模拟器（独立窗口）', 'Classic Emulator (Standalone)', lang);
  }
  return runMode === 'multiwindow'
    ? tr('应用融合（自由窗口）', 'App Fusion (Freeform)', lang)
    : tr('传统模拟器（独立窗口）', 'Classic Emulator (Standalone)', lang);
}

export function normalizeGmsMode(mode: string | undefined, legacyEnableGms?: boolean): string {
  if (mode === 'none' || mode === 'microg' || mode === 'full') {
    return mode;
  }
  return legacyEnableGms === true ? 'full' : 'none';
}

export function formatGmsModeLabel(mode: string, lang?: string): string {
  if (mode === 'full') return tr('完整 Google 服务', 'Full GMS', lang);
  if (mode === 'microg') return tr('轻量 microG', 'Lightweight microG', lang);
  return tr('未启用', 'Disabled', lang);
}

export interface DeviceInstance {
  id: string;
  index: number;
  name: string;
  deviceType: string;      // 'phone' | 'tablet'
  androidVersion: string;  // 'Android 14'
  baseImageId: string;     // 'redroid14' | 'aosp14_play'
  dataSubdir: string;      // 'userdata14' for #0, 'instances/inst_xxx' for others
  runMode: string;         // 'emulator' | 'multiwindow'
  resolutionKey: string;
  width: number;
  height: number;
  dpi: number;
  refreshRate: number;     // 60 | 90 | 120
  gpuMode: string;         // 'vulkan' | 'gles' | 'swiftshader'
  syscallMode: string;     // 'adaptive' | 'pure_seccomp' | 'hybrid'
  arm32TranslatorMode: string; // 'auto' | 'qemu'
  executionMode?: string;  // Canonical Two-Mode: 'native' | 'hybrid_jit'
  profile: string;         // 'Performance' | 'Balanced' | 'Eco'
  cpuCores: number;        // 1 | 2 | 4 | 6 | 8
  memLimitMb: number;      // 1024 | 1536 | 2048 | 3072 | 4096 | 6144 | 8192
  diskLimitGb: number;     // 8 | 16 | 32 | 64 | 128
  scenario: string;        // 'normal' | 'multiopen' | 'extreme' | 'performance'
  compactDisk: boolean;
  enableAudio: boolean;
  enableRoot: boolean;
  enableGms: boolean;
  gmsMode: string;         // 'none' | 'microg' | 'full'
  useSharedApps: boolean;  // true: mount shared_apps_layer read-only
  displayHost: string;     // 'standalone' | 'embedded' (传统模式显示方式：独立单窗口 / 嵌入管理器)
  fullscreenFollowOrientation: boolean; // 传统模式全屏时跟随系统方向
  closeAction: string;     // 'background' | 'stop' | 'ask'
  keepAlive: boolean;
  preventSleep: boolean;
  autoGamepad: boolean;
  deviceBrand: string;
  deviceModel: string;
  adbPort: number;
  createdAt: number;
  lastRunAt: number;
}

export interface CreateInstanceOptions {
  deviceType: string;      // 'phone' | 'tablet'
  androidVersion: string;  // 'Android 14'
  baseImageId?: string;    // 'redroid14' | 'aosp14_play'
  gmsMode?: string;        // 'none' | 'microg' | 'full'
  count: number;           // 1..5
  scenario: string;        // 'normal' | 'extreme' | 'performance'
  compactDisk: boolean;
  namePrefix: string;
  gpuMode: string;
  refreshRate: number;
  runMode: string;
  diskLimitGb?: number;
}

export interface GlobalSettings {
  autoBootDefault: boolean;
  batchStartIntervalSec: number;
  windowArrangeMode: string; // 'grid' | 'cascade'
  backupDir: string;
  sortBy: string;            // 'index' | 'time' | 'name'
  viewMode: string;          // 'card' | 'compact'
  fusionDeviceId: string;    // Global single Fusion Mode ('融合模式') device ID, or '' for none
  autoStartFusionOnLaunch: boolean; // 启动应用时自动后台拉起融合模式
  bridgeNotifications: boolean;     // 融合模式 Android 通知桥接至鸿蒙系统通知栏
  wallResolutionKey: string;        // 嵌入管理器多开墙统一分辨率/比例
  wallColumns: number;              // 0=自动, 2=2列, 3=3列
  language?: string;                // 'auto' | 'zh' | 'en'
  minimizeToTrayOnClose?: boolean;  // PC 关闭主窗口时最小化到系统托盘保留后台运行
  passthroughDownload?: boolean;    // 直通鸿蒙「下载」到 /sdcard/Download/HarmonyDownload
  passthroughDocuments?: boolean;   // 直通鸿蒙「文档」到 /sdcard/Documents/HarmonyDocuments
  passthroughDesktop?: boolean;     // 直通鸿蒙「桌面」到 /sdcard/HarmonyDesktop
  autoSyncGallery?: boolean;        // 自动将 Android 截图/相册新图写入鸿蒙相册 (WRITE_IMAGEVIDEO)
  enableSafBridge?: boolean;        // 劫持 Android 系统文件/图库选择器桥接到鸿蒙原生 Picker
  customMounts?: PersistedMountEntry[]; // PC/平板任意目录持久化挂载
}

interface PersistedStateV2 {
  version: number;
  nextIndex: number;
  instances: DeviceInstance[];
  globalSettings: GlobalSettings;
}

export function defaultGlobalSettings(): GlobalSettings {
  return {
    autoBootDefault: false,
    batchStartIntervalSec: 3,
    windowArrangeMode: 'grid',
    backupDir: '/storage/Users/currentUser/Download/svbox-backups',
    sortBy: 'index',
    viewMode: 'card',
    fusionDeviceId: 'inst_0',
    autoStartFusionOnLaunch: false,
    bridgeNotifications: true,
    wallResolutionKey: '960x540',
    wallColumns: 0,
    language: 'auto',
    minimizeToTrayOnClose: true,
    passthroughDownload: false,
    passthroughDocuments: false,
    passthroughDesktop: false,
    autoSyncGallery: false,
    enableSafBridge: true,
    customMounts: [],
  };
}

export function normalizeDisplayHost(host: string | undefined, scenario?: string): string {
  if (host === 'embedded' || host === 'standalone') {
    return host;
  }
  return scenario === 'multiopen' || scenario === 'extreme' ? 'embedded' : 'standalone';
}

export function formatDisplayHostLabel(host: string | undefined, lang?: string): string {
  return host === 'embedded'
    ? tr('嵌入管理器（多开墙）', 'Embedded (Multi-Wall)', lang)
    : tr('独立单窗口', 'Standalone Window', lang);
}

export function normalizeCloseAction(action: string | undefined): string {
  if (action === 'background' || action === 'stop' || action === 'ask') {
    return action;
  }
  return 'background';
}

export function formatCloseActionLabel(action: string | undefined, lang?: string): string {
  const norm: string = normalizeCloseAction(action);
  if (norm === 'background') return tr('关闭窗口保留设备运行', 'Close window, keep running', lang);
  if (norm === 'ask') return tr('每次关闭时询问', 'Ask every time', lang);
  return tr('关闭窗口并停止设备', 'Close window & stop device', lang);
}

export function normalizeRefreshRate(hz: number | undefined): number {
  if (hz === 30 || hz === 45 || hz === 60 || hz === 90 || hz === 120) {
    return hz;
  }
  return 60;
}

export function cloneInstanceRecord(src: DeviceInstance): DeviceInstance {
  const resolvedGmsMode: string = normalizeGmsMode(src.gmsMode, src.enableGms);
  return {
    id: src.id,
    index: src.index,
    name: src.name,
    deviceType: src.deviceType,
    androidVersion: src.androidVersion,
    baseImageId: normalizeBaseImageId(src.baseImageId),
    dataSubdir: src.dataSubdir,
    runMode: src.runMode,
    resolutionKey: src.resolutionKey,
    width: src.width,
    height: src.height,
    dpi: src.dpi,
    refreshRate: normalizeRefreshRate(src.refreshRate),
    gpuMode: src.gpuMode,
    syscallMode: normalizeSyscallMode(src.syscallMode),
    arm32TranslatorMode: normalizeArm32TranslatorMode(src.arm32TranslatorMode),
    executionMode: normalizeExecutionMode(src.executionMode),
    profile: src.profile,
    cpuCores: src.cpuCores,
    memLimitMb: src.memLimitMb,
    diskLimitGb: normalizeDiskLimitGb(src.diskLimitGb),
    scenario: src.scenario,
    compactDisk: src.compactDisk,
    enableAudio: src.enableAudio,
    enableRoot: src.enableRoot,
    enableGms: resolvedGmsMode !== 'none',
    gmsMode: resolvedGmsMode,
    useSharedApps: src.useSharedApps !== false,
    displayHost: normalizeDisplayHost(src.displayHost, src.scenario),
    fullscreenFollowOrientation: src.fullscreenFollowOrientation !== false,
    closeAction: normalizeCloseAction(src.closeAction),
    keepAlive: src.keepAlive,
    preventSleep: src.preventSleep,
    autoGamepad: src.autoGamepad,
    deviceBrand: src.deviceBrand,
    deviceModel: src.deviceModel,
    adbPort: src.adbPort,
    createdAt: src.createdAt,
    lastRunAt: src.lastRunAt,
  };
}

export function profileToCpuCores(profile: string): number {
  if (profile === 'Performance') return 8;
  if (profile === 'Eco') return 2;
  return 4;
}

export function cpuCoresToProfile(cores: number): string {
  if (cores >= 6) return 'Performance';
  if (cores <= 2) return 'Eco';
  return 'Balanced';
}

export function formatGpuModeLabel(gpuMode: string, lang?: string): string {
  if (gpuMode === 'vulkan') return 'Vulkan';
  if (gpuMode === 'gles') return 'OpenGL ES';
  return tr('CPU 软件渲染', 'CPU Software', lang);
}

export function normalizeSyscallMode(mode: string | undefined): string {
  if (mode === 'pure_seccomp' || mode === 'hybrid' || mode === 'adaptive' || mode === 'inline') {
    return mode;
  }
  return 'adaptive';
}

export function formatSyscallModeLabel(mode: string, lang?: string): string {
  if (mode === 'pure_seccomp') return tr('纯净模式', 'Pure Seccomp', lang);
  if (mode === 'hybrid') return tr('混合模式', 'Hybrid', lang);
  if (mode === 'inline') return tr('原版内联', 'Inline', lang);
  return tr('自适应', 'Adaptive', lang);
}

export function normalizeArm32TranslatorMode(mode: string | undefined): string {
  if (mode === 'qemu' || mode === 'auto') {
    return mode;
  }
  return 'auto';
}

export function normalizeExecutionMode(mode: string | undefined): string {
  if (mode === 'native_wcm' || mode === 'wcm' || mode === 'tier1_native') {
    return 'native_wcm';
  }
  if (mode === 'no_accel' || mode === 'interpreter' || mode === 'no_jit') {
    return 'no_accel';
  }
  if (mode === 'hybrid_jit' || mode === 'hybrid' ||
      mode === 'tier2_wasm_jit' || mode === 'tier2_wasm_nocache') {
    return 'hybrid_jit';
  }
  return 'native';
}

export function formatExecutionModeLabel(mode: string | undefined, lang?: string): string {
  if (mode === 'tier1_native') return tr('原生直通 (WCM)', 'Native Direct (WCM)', lang);
  if (mode === 'tier1s_signed_hsp') return tr('坚盾纯签名模式', 'Shield Signed-Only', lang);
  const norm: string = normalizeExecutionMode(mode);
  if (norm === 'native_wcm') return tr('原生直通 (WCM 测试)', 'Native Direct (WCM Test)', lang);
  if (norm === 'no_accel') return tr('无加速模式（纯解释）', 'No-Accel (Interpreter)', lang);
  if (norm === 'hybrid_jit') return tr('FORT 混合加速', 'FORT Hybrid Acceleration', lang);
  return tr('坚盾纯签名模式', 'Shield Signed-Only', lang);
}

export function formatArm32TranslatorModeLabel(mode: string, lang?: string): string {
  return mode === 'qemu'
    ? tr('内置通用兼容引擎', 'Built-in Compat Engine', lang)
    : tr('自动（优先高性能加速引擎）', 'Auto (High-Speed Engine First)', lang);
}

export function formatDiskSize(mb: number, lang?: string): string {
  if (mb <= 0.05) return tr('未初始化', 'Not initialized', lang);
  if (mb >= 1024) {
    return `${(mb / 1024).toFixed(2)} GB`;
  }
  return `${mb.toFixed(1)} MB`;
}

class InstanceManagerStore {
  private loaded: boolean = false;
  private filePath: string = '';
  private nextIndex: number = 1;
  private instances: DeviceInstance[] = [];
  private settings: GlobalSettings = defaultGlobalSettings();

  private syncFusionRunModes(): void {
    if (isPhoneStandaloneOnlyMode()) {
      this.settings.fusionDeviceId = '';
      this.settings.autoStartFusionOnLaunch = false;
      for (let i: number = 0; i < this.instances.length; i++) {
        this.instances[i].runMode = 'emulator';
        this.instances[i].displayHost = 'standalone';
      }
      return;
    }
    const fid: string = this.settings.fusionDeviceId;
    let found: boolean = false;
    for (let i: number = 0; i < this.instances.length; i++) {
      if (fid.length > 0 && this.instances[i].id === fid) {
        this.instances[i].runMode = 'multiwindow';
        found = true;
      } else {
        this.instances[i].runMode = 'emulator';
      }
    }
    if (fid.length > 0 && !found) {
      this.settings.fusionDeviceId = '';
    }
  }

  private createDefaultPrimary(filesDir: string): DeviceInstance {
    const legacy: InstanceConfig = instanceConfigStore.get(filesDir);
    const preset: ResolutionPresetItem = findPresetByKey(legacy.resolutionKey);
    const form: string = getDeviceFormFactor();
    const cap: HostCapabilityInfo = getHostCapability(filesDir);
    const isTablet: boolean = form === 'tablet' ? true : (preset.w > preset.h);
    const now: number = Date.now();
    // Foldable flagship devices use conservative thermal defaults (Balanced, <=4 cores, 60 Hz)
    const rawCores: number = form === 'foldable' ? Math.min(4, cap.maxGuestCores) : Math.min(profileToCpuCores(legacy.profile), cap.maxGuestCores);
    const clampedCores: number = Math.max(1, rawCores);
    const clampedMem: number = Math.min(4096, Math.max(1536, cap.maxSingleInstanceMemMb));
    const clampedHz: number = form === 'foldable' ? 60 : normalizeRefreshRate(legacy.refreshRate);
    return {
      id: 'inst_0',
      index: 0,
      name: tr('Android 14 · 默认设备', 'Android 14 · Default'),
      deviceType: isTablet ? 'tablet' : 'phone',
      androidVersion: 'Android 14',
      baseImageId: 'redroid14',
      dataSubdir: 'userdata14',
      runMode: isPhoneStandaloneOnlyMode(cap) ? 'emulator' : (legacy.runMode === 'emulator' ? 'emulator' : 'multiwindow'),
      resolutionKey: preset.key,
      width: preset.w,
      height: preset.h,
      dpi: computeDpiForSize(preset.w, preset.h),
      refreshRate: clampedHz,
      gpuMode: legacy.gpuMode,
      syscallMode: 'adaptive',
      arm32TranslatorMode: 'auto',
      executionMode: isPhoneStandaloneOnlyMode(cap) ? 'hybrid_jit' : 'native',
      profile: form === 'foldable' ? 'Balanced' : legacy.profile,
      cpuCores: clampedCores,
      memLimitMb: clampedMem,
      diskLimitGb: 64,
      scenario: 'normal',
      compactDisk: false,
      enableAudio: true,
      enableRoot: true,
      enableGms: false,
      gmsMode: 'none',
      useSharedApps: true,
      displayHost: 'standalone',
      fullscreenFollowOrientation: true,
      closeAction: 'background',
      keepAlive: true,
      preventSleep: false,
      autoGamepad: true,
      deviceBrand: '',
      deviceModel: '',
      adbPort: 5555,
      createdAt: now,
      lastRunAt: 0,
    };
  }

  private ensureLoaded(filesDir: string): void {
    if (this.loaded && this.filePath.length > 0) return;
    if (filesDir.length === 0) return;
    // Probe host capability once so phoneTargetBuild is cached before syncFusionRunModes() runs
    getHostCapability(filesDir);
    this.filePath = `${filesDir}/instances_v2.json`;
    this.loaded = true;
    try {
      if (fileIo.accessSync(this.filePath)) {
        const stat: fileIo.Stat = fileIo.statSync(this.filePath);
        if (stat.size > 0 && stat.size < 2 * 1024 * 1024) {
          const f: fileIo.File = fileIo.openSync(this.filePath, fileIo.OpenMode.READ_ONLY);
          const ab: ArrayBuffer = new ArrayBuffer(stat.size);
          fileIo.readSync(f.fd, ab);
          fileIo.closeSync(f);
          const parsed: PersistedStateV2 = JSON.parse(buffer.from(ab).toString('utf-8')) as PersistedStateV2;
          if (parsed && Array.isArray(parsed.instances) && parsed.instances.length > 0) {
            this.instances = parsed.instances.map((item: DeviceInstance): DeviceInstance => cloneInstanceRecord(item));
            this.nextIndex = parsed.nextIndex > 0 ? parsed.nextIndex : parsed.instances.length;
            const def: GlobalSettings = defaultGlobalSettings();
            if (parsed.globalSettings) {
              let migratedFusionId: string | undefined = parsed.globalSettings.fusionDeviceId;
              if (migratedFusionId === undefined) {
                migratedFusionId = '';
                for (let i: number = 0; i < this.instances.length; i++) {
                  if (this.instances[i].runMode === 'multiwindow') {
                    migratedFusionId = this.instances[i].id;
                    break;
                  }
                }
              }
              this.settings = {
                autoBootDefault: parsed.globalSettings.autoBootDefault ?? def.autoBootDefault,
                batchStartIntervalSec: parsed.globalSettings.batchStartIntervalSec ?? def.batchStartIntervalSec,
                windowArrangeMode: parsed.globalSettings.windowArrangeMode ?? def.windowArrangeMode,
                backupDir: parsed.globalSettings.backupDir ?? def.backupDir,
                sortBy: parsed.globalSettings.sortBy ?? def.sortBy,
                viewMode: parsed.globalSettings.viewMode ?? def.viewMode,
                fusionDeviceId: migratedFusionId,
                autoStartFusionOnLaunch: parsed.globalSettings.autoStartFusionOnLaunch ?? def.autoStartFusionOnLaunch,
                bridgeNotifications: parsed.globalSettings.bridgeNotifications ?? def.bridgeNotifications,
                wallResolutionKey: parsed.globalSettings.wallResolutionKey ?? def.wallResolutionKey,
                wallColumns: parsed.globalSettings.wallColumns ?? def.wallColumns,
                language: normalizeLangPref(parsed.globalSettings.language),
                minimizeToTrayOnClose: parsed.globalSettings.minimizeToTrayOnClose !== false,
                passthroughDownload: parsed.globalSettings.passthroughDownload === true,
                passthroughDocuments: parsed.globalSettings.passthroughDocuments === true,
                passthroughDesktop: parsed.globalSettings.passthroughDesktop === true,
                autoSyncGallery: parsed.globalSettings.autoSyncGallery === true,
                enableSafBridge: parsed.globalSettings.enableSafBridge !== false,
                customMounts: Array.isArray(parsed.globalSettings.customMounts) ? parsed.globalSettings.customMounts : [],
              };
            }
            initAppLang(this.settings.language);
            this.syncFusionRunModes();
            return;
          }
        }
      }
    } catch (_e) {
    }
    const primary: DeviceInstance = this.createDefaultPrimary(filesDir);
    this.instances = [primary];
    this.nextIndex = 1;
    this.settings = defaultGlobalSettings();
    this.settings.fusionDeviceId = primary.runMode === 'multiwindow' ? primary.id : '';
    this.syncFusionRunModes();
    this.persist();
  }

  private persist(): void {
    if (this.filePath.length === 0) return;
    try {
      const payload: PersistedStateV2 = {
        version: 2,
        nextIndex: this.nextIndex,
        instances: this.instances,
        globalSettings: this.settings,
      };
      const f: fileIo.File = fileIo.openSync(
        this.filePath,
        fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
      );
      fileIo.writeSync(f.fd, JSON.stringify(payload));
      fileIo.closeSync(f);
    } catch (_e) {
    }
  }

  public getAll(filesDir: string): DeviceInstance[] {
    this.ensureLoaded(filesDir);
    const out: DeviceInstance[] = [];
    for (let i: number = 0; i < this.instances.length; i++) {
      out.push(cloneInstanceRecord(this.instances[i]));
    }
    return out;
  }

  public getSorted(filesDir: string, sortBy: string): DeviceInstance[] {
    const list: DeviceInstance[] = this.getAll(filesDir);
    list.sort((a: DeviceInstance, b: DeviceInstance): number => {
      if (sortBy === 'name') {
        return a.name.localeCompare(b.name);
      }
      if (sortBy === 'time') {
        return b.createdAt - a.createdAt;
      }
      return a.index - b.index;
    });
    return list;
  }

  public reloadFromDisk(filesDir: string): void {
    this.loaded = false;
    this.ensureLoaded(filesDir);
  }

  public getFreshById(filesDir: string, id: string): DeviceInstance | undefined {
    this.reloadFromDisk(filesDir);
    return this.getById(filesDir, id);
  }

  private allocateAdbPort(): number {
    let port: number = 5555;
    for (let attempt: number = 0; attempt < 200; attempt++) {
      let used: boolean = false;
      for (let i: number = 0; i < this.instances.length; i++) {
        if (this.instances[i].adbPort === port) {
          used = true;
          break;
        }
      }
      if (!used) return port;
      port += 1;
    }
    return 5555 + this.instances.length;
  }

  public getById(filesDir: string, id: string): DeviceInstance | undefined {
    this.ensureLoaded(filesDir);
    for (let i: number = 0; i < this.instances.length; i++) {
      if (this.instances[i].id === id) {
        return cloneInstanceRecord(this.instances[i]);
      }
    }
    return undefined;
  }

  public createInstances(filesDir: string, opts: CreateInstanceOptions): DeviceInstance[] {
    this.ensureLoaded(filesDir);
    const created: DeviceInstance[] = [];
    const total: number = Math.max(1, Math.min(5, opts.count));
    const isTablet: boolean = opts.deviceType === 'tablet';
    const isLowSpec: boolean = opts.scenario === 'extreme' || opts.scenario === 'multiopen';
    const resKey: string = isLowSpec
      ? (isTablet ? '960x540' : '540x960')
      : (isTablet ? '1600x900' : '720x1280');
    const w: number = isLowSpec ? (isTablet ? 960 : 540) : (isTablet ? 1600 : 720);
    const h: number = isLowSpec ? (isTablet ? 540 : 960) : (isTablet ? 900 : 1280);
    const dpi: number = isLowSpec ? 240 : (isTablet ? 280 : 320);
    let profile: string = 'Balanced';
    let cpuCores: number = 4;
    let memMb: number = 4096;
    let hz: number = normalizeRefreshRate(opts.refreshRate);
    const cap: HostCapabilityInfo = getHostCapability(filesDir);
    if (opts.scenario === 'extreme') {
      profile = 'Eco';
      cpuCores = 1;
      memMb = 1536;
      hz = 30;
    } else if (opts.scenario === 'multiopen') {
      profile = 'Eco';
      cpuCores = 2;
      memMb = 2048;
      hz = 30;
    } else if (opts.scenario === 'performance') {
      profile = 'Performance';
      cpuCores = Math.min(8, Math.max(2, cap.maxGuestCores));
      memMb = Math.min(6144, Math.max(2048, cap.maxSingleInstanceMemMb));
    }
    cpuCores = Math.min(cpuCores, Math.max(1, cap.maxGuestCores));
    memMb = Math.min(memMb, Math.max(1536, cap.maxSingleInstanceMemMb));
    const baseName: string = opts.namePrefix.trim().length > 0
      ? opts.namePrefix.trim()
      : (isTablet ? 'Android 14 · 平板设备' : 'Android 14 · 手机设备');

    const baseImageId: string = normalizeBaseImageId(opts.baseImageId);
    const resolvedGmsMode: string = normalizeGmsMode(opts.gmsMode, false);

    for (let i: number = 0; i < total; i++) {
      const idx: number = this.nextIndex;
      this.nextIndex += 1;
      const now: number = Date.now() + i;
      const id: string = `inst_${now}_${idx}`;
      // Globally only 1 device may be bound to Fusion Mode ('multiwindow'); disabled in Phone Mode.
      const resolvedRunMode: string = (!isPhoneStandaloneOnlyMode(cap) && this.settings.fusionDeviceId.length === 0 && i === 0 && opts.runMode === 'multiwindow')
        ? 'multiwindow'
        : 'emulator';
      if (resolvedRunMode === 'multiwindow') {
        this.settings.fusionDeviceId = id;
      }
      const inst: DeviceInstance = {
        id: id,
        index: idx,
        name: total > 1 ? `${baseName} #${idx}` : `${baseName} ${idx}`,
        deviceType: opts.deviceType,
        androidVersion: opts.androidVersion,
        baseImageId: baseImageId,
        dataSubdir: `instances/${id}`,
        runMode: resolvedRunMode,
        resolutionKey: resKey,
        width: w,
        height: h,
        dpi: dpi,
        refreshRate: hz,
        gpuMode: opts.gpuMode,
        syscallMode: 'adaptive',
        arm32TranslatorMode: 'auto',
        executionMode: isPhoneStandaloneOnlyMode() ? 'hybrid_jit' : 'native',
        profile: profile,
        cpuCores: cpuCores,
        memLimitMb: memMb,
        diskLimitGb: normalizeDiskLimitGb(opts.diskLimitGb),
        scenario: opts.scenario,
        compactDisk: opts.compactDisk,
        enableAudio: true,
        enableRoot: true,
        enableGms: resolvedGmsMode !== 'none',
        gmsMode: resolvedGmsMode,
        useSharedApps: true,
        displayHost: normalizeDisplayHost(undefined, opts.scenario),
        fullscreenFollowOrientation: true,
        closeAction: 'background',
        keepAlive: true,
        preventSleep: false,
        autoGamepad: true,
        deviceBrand: '',
        deviceModel: '',
        adbPort: this.allocateAdbPort(),
        createdAt: now,
        lastRunAt: 0,
      };
      this.instances.push(inst);
      created.push(cloneInstanceRecord(inst));
    }
    this.persist();
    return created;
  }

  public addClonedInstance(filesDir: string, src: DeviceInstance): DeviceInstance {
    this.ensureLoaded(filesDir);
    const idx: number = this.nextIndex;
    this.nextIndex += 1;
    const now: number = Date.now();
    const id: string = `inst_${now}_${idx}`;
    const copy: DeviceInstance = cloneInstanceRecord(src);
    copy.id = id;
    copy.index = idx;
    copy.name = `${src.name} ${tr('副本', 'Copy')}`;
    copy.dataSubdir = `instances/${id}`;
    copy.runMode = 'emulator';
    copy.adbPort = this.allocateAdbPort();
    copy.createdAt = now;
    copy.lastRunAt = 0;
    this.instances.push(copy);
    this.persist();
    return cloneInstanceRecord(copy);
  }

  public updateInstance(filesDir: string, updated: DeviceInstance): void {
    this.ensureLoaded(filesDir);
    for (let i: number = 0; i < this.instances.length; i++) {
      if (this.instances[i].id === updated.id) {
        const saved: DeviceInstance = cloneInstanceRecord(updated);
        // Preserve global single Fusion Mode device rule
        saved.runMode = (this.settings.fusionDeviceId === saved.id) ? 'multiwindow' : 'emulator';
        this.instances[i] = saved;
        if (saved.id === 'inst_0') {
          instanceConfigStore.save(filesDir, {
            runMode: saved.runMode,
            resolutionKey: saved.resolutionKey,
            refreshRate: saved.refreshRate,
            gpuMode: saved.gpuMode,
            profile: saved.profile,
          });
        }
        this.persist();
        return;
      }
    }
  }

  public renameInstance(filesDir: string, id: string, newName: string): void {
    const trimmed: string = newName.trim();
    if (trimmed.length === 0) return;
    this.ensureLoaded(filesDir);
    for (let i: number = 0; i < this.instances.length; i++) {
      if (this.instances[i].id === id) {
        this.instances[i].name = trimmed.substring(0, 40);
        this.persist();
        return;
      }
    }
  }

  public markLastRun(filesDir: string, id: string): void {
    this.ensureLoaded(filesDir);
    for (let i: number = 0; i < this.instances.length; i++) {
      if (this.instances[i].id === id) {
        this.instances[i].lastRunAt = Date.now();
        this.persist();
        return;
      }
    }
  }

  public deleteInstance(filesDir: string, id: string): boolean {
    this.ensureLoaded(filesDir);
    if (this.instances.length <= 1) {
      return false;
    }
    const next: DeviceInstance[] = [];
    let removed: boolean = false;
    for (let i: number = 0; i < this.instances.length; i++) {
      if (this.instances[i].id === id) {
        removed = true;
      } else {
        next.push(this.instances[i]);
      }
    }
    if (removed) {
      this.instances = next;
      if (this.settings.fusionDeviceId === id) {
        this.settings.fusionDeviceId = '';
      }
      this.syncFusionRunModes();
      this.persist();
    }
    return removed;
  }

  public getGlobalSettings(filesDir: string): GlobalSettings {
    this.ensureLoaded(filesDir);
    return {
      autoBootDefault: this.settings.autoBootDefault,
      batchStartIntervalSec: this.settings.batchStartIntervalSec,
      windowArrangeMode: this.settings.windowArrangeMode,
      backupDir: this.settings.backupDir,
      sortBy: this.settings.sortBy,
      viewMode: this.settings.viewMode,
      fusionDeviceId: this.settings.fusionDeviceId,
      autoStartFusionOnLaunch: this.settings.autoStartFusionOnLaunch,
      bridgeNotifications: this.settings.bridgeNotifications,
      wallResolutionKey: this.settings.wallResolutionKey,
      wallColumns: this.settings.wallColumns,
      language: normalizeLangPref(this.settings.language),
      minimizeToTrayOnClose: this.settings.minimizeToTrayOnClose !== false,
      passthroughDownload: this.settings.passthroughDownload === true,
      passthroughDocuments: this.settings.passthroughDocuments === true,
      passthroughDesktop: this.settings.passthroughDesktop === true,
      autoSyncGallery: this.settings.autoSyncGallery === true,
      enableSafBridge: this.settings.enableSafBridge !== false,
      customMounts: Array.isArray(this.settings.customMounts) ? this.settings.customMounts.slice() : [],
    };
  }

  public saveGlobalSettings(filesDir: string, next: GlobalSettings): void {
    this.ensureLoaded(filesDir);
    const nextLang: string = normalizeLangPref(next.language);
    this.settings = {
      autoBootDefault: next.autoBootDefault,
      batchStartIntervalSec: next.batchStartIntervalSec,
      windowArrangeMode: next.windowArrangeMode,
      backupDir: next.backupDir,
      sortBy: next.sortBy,
      viewMode: next.viewMode,
      fusionDeviceId: next.fusionDeviceId ?? '',
      autoStartFusionOnLaunch: next.autoStartFusionOnLaunch === true,
      bridgeNotifications: next.bridgeNotifications !== false,
      wallResolutionKey: next.wallResolutionKey && next.wallResolutionKey.length > 0 ? next.wallResolutionKey : '960x540',
      wallColumns: next.wallColumns ?? 0,
      language: nextLang,
      minimizeToTrayOnClose: next.minimizeToTrayOnClose !== false,
      passthroughDownload: next.passthroughDownload === true,
      passthroughDocuments: next.passthroughDocuments === true,
      passthroughDesktop: next.passthroughDesktop === true,
      autoSyncGallery: next.autoSyncGallery === true,
      enableSafBridge: next.enableSafBridge !== false,
      customMounts: Array.isArray(next.customMounts) ? next.customMounts.slice() : [],
    };
    initAppLang(nextLang);
    syncExtraMountsConfig(filesDir, this.settings);
    this.syncFusionRunModes();
    this.persist();
  }

  public setFusionDevice(filesDir: string, deviceId: string): void {
    this.ensureLoaded(filesDir);
    this.settings.fusionDeviceId = deviceId;
    this.syncFusionRunModes();
    this.persist();
  }
}

export const instanceManager: InstanceManagerStore = new InstanceManagerStore();
