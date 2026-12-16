import { common } from '@kit.AbilityKit';
import { LengthUnit } from '@kit.ArkUI';
import { pasteboard } from '@kit.BasicServicesKit';
import { fileIo, picker } from '@kit.CoreFileKit';
import native, { Arm32TranslatorInfo, HostCapabilityInfo, RuntimeStatus } from 'libentry.so';
import {
  computeDpiForSize,
  REFRESH_RATES,
  RESOLUTION_PRESETS,
  ResolutionPresetItem
} from '../common/AppWindowPrefs';
import {
  AspectResolutionPreset,
  buildSameAspectResolutionPresets,
  formatMbToGb,
  getHostCapability,
  isPcDevice,
  isPhoneStandaloneOnlyMode,
  isWcmNativeTestAvailable,
  isSystemFreeformWindow,
  requiresSameAspectResolution,
  supportsFreeformAppWindow,
  supportsMultiOpenWall
} from '../common/DeviceProfile';
import {
  ControlSize,
  FontSize,
  IconSize,
  Motion,
  Radius,
  Spacing
} from '../common/DesignTokens';
import { daemonClient, DaemonRuntimeStatus } from '../common/DaemonClient';
import { getAppLang, tr } from '../common/I18n';
import { imageManager } from '../common/ImageManager';
import { resolveBestBackupDir, resolveBestShareDir } from '../common/UserDirHelper';
import {
  TANGO_OTA_PRESETS,
  tangoOtaFetcher,
  TangoOtaPreset,
  TangoOtaProgress
} from '../common/TangoOtaFetcher';
import {
  cloneInstanceRecord,
  DEVICE_MODEL_PRESETS,
  DeviceInstance,
  DeviceModelPreset,
  DISK_SIZE_OPTIONS_GB,
  formatDiskSize,
  formatExecutionModeLabel,
  formatGpuModeLabel,
  formatRunModeLabel,
  normalizeArm32TranslatorMode,
  normalizeCloseAction,
  normalizeDiskLimitGb,
  normalizeDisplayHost,
  normalizeExecutionMode,
  normalizeGmsMode,
  normalizeSyscallMode,
  profileToCpuCores
} from '../model/InstanceModel';

interface SettingsNavTab {
  key: string;
  label: string;
  icon: Resource;
}

interface ShortcutRow {
  action: string;
  keys: string;
}

const NAV_ITEM_H: number = 38;
const NAV_ITEM_GAP: number = 4;

@Component
struct SettingsOptionPill {
  @Prop label: string = '';
  @Prop active: boolean = false;
  onTap: () => void = (): void => {};

  build() {
    Button({ type: ButtonType.Normal }) {
      Text(this.label)
        .fontSize(FontSize.CAPTION)
        .fontWeight(this.active ? FontWeight.Medium : FontWeight.Normal)
        .fontColor(this.active ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .height(ControlSize.BTN_SM)
    .padding({ left: Spacing.MD, right: Spacing.MD })
    .borderRadius(Radius.CAPSULE)
    .backgroundColor(this.active ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
    .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
    .hoverEffect(HoverEffect.Highlight)
    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
    .onClick(() => {
      this.onTap();
    })
  }
}

@Component
struct SettingsToggleRow {
  @Prop title: string = '';
  @Prop desc: string = '';
  @Prop checked: boolean = false;
  onToggle: (v: boolean) => void = (_v: boolean): void => {};

  build() {
    Row({ space: Spacing.MD }) {
      Column({ space: Spacing.XS }) {
        Text(this.title)
          .fontSize(FontSize.BODY_LG)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))
        Text(this.desc)
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)

      Toggle({ type: ToggleType.Switch, isOn: this.checked })
        .selectedColor($r('sys.color.brand'))
        .onChange((v: boolean) => {
          this.onToggle(v);
        })
    }
    .width('100%')
    .padding({ top: Spacing.XS, bottom: Spacing.XS })
  }
}

@Component
struct SettingsDiagRow {
  @Prop label: string = '';
  @Prop textVal: string = '';
  @Prop compact: boolean = false;

  build() {
    Row({ space: Spacing.SM }) {
      Text(this.label)
        .fontSize(FontSize.CAPTION)
        .fontColor($r('sys.color.font_secondary'))
        .width(this.compact ? 90 : 116)
      Text(this.textVal)
        .fontSize(FontSize.CAPTION)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_primary'))
        .layoutWeight(1)
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('100%')
    .padding({ top: Spacing.XS, bottom: Spacing.XS })
  }
}

@Component
export struct DeviceSettingsSheet {
  instance: DeviceInstance | undefined = undefined;
  filesDir: string = '';
  backupDir: string = '/storage/Users/currentUser/Download/svbox-backups';
  @Prop isInstanceRunning: boolean = false;
  @Prop compactLayout: boolean = false;
  @Prop embeddedTab: boolean = false;
  onSave: (updated: DeviceInstance) => void = (): void => {};
  onCancel: () => void = (): void => {};
  onToast: (msg: string) => void = (): void => {};
  onOpenGmsRegister: () => void = (): void => {};
  onResetGmsCache: () => void = (): void => {};
  onOpenFirmwareManager: (highlightId: string) => void = (_highlightId: string): void => {};
  onOpenBenchmark: () => void = (): void => {};
  onOpenAotPrecompile: () => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();

  @State private containerWidthVp: number = 0;
  @State private savedEpoch: number = 0;
  @State private activeTab: string = 'perf';
  @State private activeMainTabIndex: number = 0;
  @State private draftProfile: string = 'Balanced';
  @State private draftCpuCores: number = 4;
  @State private draftMemMb: number = 4096;
  @State private draftDiskLimitGb: number = 64;
  @State private draftGpuMode: string = 'vulkan';
  @State private draftSyscallMode: string = 'adaptive';
  @State private draftArm32TranslatorMode: string = 'auto';
  @State private draftExecutionMode: string = 'auto';
  @State private draftRefreshRate: number = 120;
  @State private draftRunMode: string = 'emulator';
  @State private draftDeviceType: string = 'phone';
  @State private draftResKey: string = '720x1280';
  @State private draftWidth: number = 720;
  @State private draftHeight: number = 1280;
  @State private draftDpi: number = 320;
  @State private draftEnableAudio: boolean = true;
  @State private draftEnableRoot: boolean = true;
  @State private draftEnableGms: boolean = false;
  @State private draftGmsMode: string = 'none';
  @State private draftKeepAlive: boolean = true;
  @State private draftDisplayHost: string = 'standalone';
  @State private draftFullscreenFollowOrientation: boolean = true;
  @State private draftCloseAction: string = 'background';
  @State private draftUseSharedApps: boolean = true;
  @State private draftPreventSleep: boolean = false;
  @State private draftAutoGamepad: boolean = true;
  @State private draftCompactDisk: boolean = false;
  @State private draftBrand: string = '';
  @State private draftModel: string = '';
  @State private draftAdbPort: number = 5555;

  @State private diskUsageMb: number = 0;
  @State private loadingDisk: boolean = false;
  @State private diskMeasured: boolean = false;
  @State private gsfAndroidId: string = '';
  @State private gsfBackups: string[] = [];
  @State private gsfBusy: boolean = false;
  @State private gmsFullInstalled: boolean = false;
  @State private microgInstalled: boolean = false;
  @State private showAdvancedEngine: boolean = false;
  @State private shareDir: string = '/storage/Users/currentUser/Download/svbox-share';
  @State private cleaningDisk: boolean = false;
  @State private diagStatus: RuntimeStatus | undefined = undefined;
  @State private hostCap: HostCapabilityInfo | undefined = undefined;
  @State private aspectLandscape: boolean = false;

  // 32-bit Translator Management State
  @State private translatorInfo: Arm32TranslatorInfo | undefined = undefined;
  @State private translatorBusy: boolean = false;
  @State private otaPresetId: string = 'op16';
  @State private otaFetching: boolean = false;
  @State private otaProgressPct: number = 0;
  @State private otaFetchedMb: number = 0;
  @State private otaStatusText: string = '';

  private savedBaseline: DeviceInstance | undefined = undefined;

  private readonly mainTabs: SettingsNavTab[] = [
    { key: 'perf', label: '性能', icon: $r('sys.symbol.bolt_fill') },
    { key: 'display', label: '显示', icon: $r('sys.symbol.display') },
    { key: 'audio', label: '声音', icon: $r('sys.symbol.speaker_wave_2') },
    { key: 'disk', label: '磁盘', icon: $r('sys.symbol.externaldrive') },
    { key: 'network', label: '网络', icon: $r('sys.symbol.wifi') },
    { key: 'model', label: '机型', icon: $r('sys.symbol.phone_1') },
    { key: 'shortcuts', label: '快捷键', icon: $r('sys.symbol.keyboard') },
    { key: 'other', label: '其他', icon: $r('sys.symbol.slider_horizontal_2') },
  ];
  @State private exportingLogs: boolean = false;

  aboutToAppear(): void {
    if (this.instance) {
      const snap: DeviceInstance = cloneInstanceRecord(this.instance);
      this.savedBaseline = snap;
      this.draftProfile = snap.profile;
      this.draftCpuCores = snap.cpuCores;
      this.draftMemMb = snap.memLimitMb;
      this.draftDiskLimitGb = normalizeDiskLimitGb(snap.diskLimitGb);
      this.draftGpuMode = snap.gpuMode;
      this.draftSyscallMode = normalizeSyscallMode(snap.syscallMode);
      this.draftArm32TranslatorMode = normalizeArm32TranslatorMode(snap.arm32TranslatorMode);
      this.draftExecutionMode = normalizeExecutionMode(snap.executionMode);
      this.draftRefreshRate = snap.refreshRate;
      this.draftRunMode = snap.runMode;
      this.draftDeviceType = snap.deviceType;
      this.draftResKey = snap.resolutionKey;
      this.draftWidth = snap.width;
      this.draftHeight = snap.height;
      this.draftDpi = snap.dpi;
      this.draftEnableAudio = snap.enableAudio;
      this.draftEnableRoot = snap.enableRoot;
      this.draftGmsMode = normalizeGmsMode(snap.gmsMode, snap.enableGms);
      this.draftEnableGms = this.draftGmsMode !== 'none';
      this.draftKeepAlive = snap.keepAlive;
      this.draftDisplayHost = normalizeDisplayHost(snap.displayHost, snap.scenario);
      this.draftFullscreenFollowOrientation = snap.fullscreenFollowOrientation !== false;
      this.draftCloseAction = normalizeCloseAction(snap.closeAction);
      this.draftUseSharedApps = snap.useSharedApps !== false;
      this.draftPreventSleep = snap.preventSleep;
      this.draftAutoGamepad = snap.autoGamepad;
      this.draftCompactDisk = snap.compactDisk;
      this.draftBrand = snap.deviceBrand;
      this.draftModel = snap.deviceModel;
      this.draftAdbPort = snap.adbPort;
      this.aspectLandscape = snap.width > snap.height;
    }
    this.hostCap = getHostCapability(this.filesDir);
    this.refreshLightState();
    this.refreshTranslatorInfo();
  }

  private getAllowedCpuCoreOptions(): number[] {
    const maxC: number = this.hostCap ? Math.max(2, this.hostCap.maxGuestCores) : 8;
    const all: number[] = [1, 2, 4, 6, 8];
    const out: number[] = [];
    for (let i: number = 0; i < all.length; i++) {
      if (all[i] <= maxC || all[i] === this.draftCpuCores) {
        out.push(all[i]);
      }
    }
    return out;
  }

  private getAllowedMemOptionsMb(): number[] {
    const maxM: number = this.hostCap ? Math.max(2048, this.hostCap.maxSingleInstanceMemMb) : 8192;
    const all: number[] = [1024, 1536, 2048, 3072, 4096, 6144, 8192];
    const out: number[] = [];
    for (let i: number = 0; i < all.length; i++) {
      if (all[i] <= maxM || all[i] === this.draftMemMb) {
        out.push(all[i]);
      }
    }
    return out;
  }

  private getSameAspectPresets(): AspectResolutionPreset[] {
    const cap: HostCapabilityInfo = this.hostCap ?? getHostCapability(this.filesDir);
    return buildSameAspectResolutionPresets(cap, this.aspectLandscape);
  }

  aboutToDisappear(): void {
    if (this.otaFetching) {
      tangoOtaFetcher.cancel();
    }
  }

  private isCompact(): boolean {
    return this.compactLayout || (this.containerWidthVp > 0 && this.containerWidthVp < 640);
  }

  private hasUnsavedChanges(): boolean {
    const _e: number = this.savedEpoch;
    if (!this.savedBaseline || _e < 0) return false;
    const b: DeviceInstance = this.savedBaseline;
    return this.draftProfile !== b.profile ||
      this.draftCpuCores !== b.cpuCores ||
      this.draftMemMb !== b.memLimitMb ||
      normalizeDiskLimitGb(this.draftDiskLimitGb) !== normalizeDiskLimitGb(b.diskLimitGb) ||
      this.draftGpuMode !== b.gpuMode ||
      normalizeSyscallMode(this.draftSyscallMode) !== normalizeSyscallMode(b.syscallMode) ||
      normalizeArm32TranslatorMode(this.draftArm32TranslatorMode) !== normalizeArm32TranslatorMode(b.arm32TranslatorMode) ||
      normalizeExecutionMode(this.draftExecutionMode) !== normalizeExecutionMode(b.executionMode) ||
      this.draftRefreshRate !== b.refreshRate ||
      this.draftRunMode !== b.runMode ||
      this.draftDeviceType !== b.deviceType ||
      this.draftResKey !== b.resolutionKey ||
      this.draftWidth !== b.width ||
      this.draftHeight !== b.height ||
      this.draftDpi !== b.dpi ||
      this.draftEnableAudio !== b.enableAudio ||
      this.draftEnableRoot !== b.enableRoot ||
      this.draftGmsMode !== normalizeGmsMode(b.gmsMode, b.enableGms) ||
      this.draftKeepAlive !== b.keepAlive ||
      normalizeDisplayHost(this.draftDisplayHost, b.scenario) !== normalizeDisplayHost(b.displayHost, b.scenario) ||
      this.draftFullscreenFollowOrientation !== (b.fullscreenFollowOrientation !== false) ||
      normalizeCloseAction(this.draftCloseAction) !== normalizeCloseAction(b.closeAction) ||
      this.draftUseSharedApps !== (b.useSharedApps !== false) ||
      this.draftPreventSleep !== b.preventSleep ||
      this.draftAutoGamepad !== b.autoGamepad ||
      this.draftCompactDisk !== b.compactDisk ||
      this.draftBrand.trim() !== b.deviceBrand.trim() ||
      this.draftModel.trim() !== b.deviceModel.trim() ||
      this.draftAdbPort !== b.adbPort;
  }

  private isModifiedFromDefault(): boolean {
    return this.draftProfile !== 'Balanced' ||
      this.draftCpuCores !== 4 ||
      this.draftMemMb !== 4096 ||
      this.draftDiskLimitGb !== 64 ||
      this.draftGpuMode !== 'vulkan' ||
      this.draftSyscallMode !== 'adaptive' ||
      this.draftArm32TranslatorMode !== 'auto' ||
      this.draftExecutionMode !== 'auto' ||
      this.draftRefreshRate !== 120 ||
      this.draftRunMode !== 'emulator' ||
      this.draftDeviceType !== 'phone' ||
      this.draftResKey !== '720x1280' ||
      this.draftDpi !== 320 ||
      this.draftEnableAudio !== true ||
      this.draftEnableRoot !== true ||
      this.draftGmsMode !== 'none' ||
      this.draftKeepAlive !== true ||
      this.draftCloseAction !== 'background' ||
      this.draftUseSharedApps !== true ||
      this.draftPreventSleep !== false ||
      this.draftAutoGamepad !== true ||
      this.draftCompactDisk !== false ||
      this.draftBrand.trim().length > 0 ||
      this.draftModel.trim().length > 0 ||
      this.draftAdbPort !== 5555;
  }

  private getTabLabel(key: string): string {
    if (key === 'perf') return tr('性能', 'Performance', this.appLang);
    if (key === 'display') return tr('显示', 'Display', this.appLang);
    if (key === 'audio') return tr('声音', 'Audio', this.appLang);
    if (key === 'disk') return tr('磁盘', 'Storage', this.appLang);
    if (key === 'network') return tr('网络', 'Network', this.appLang);
    if (key === 'model') return tr('机型', 'Device Model', this.appLang);
    if (key === 'shortcuts') return tr('快捷键', 'Shortcuts', this.appLang);
    if (key === 'other') return tr('其他', 'Other', this.appLang);
    return tr('诊断', 'Diagnostics', this.appLang);
  }

  private getShortcutItems(): ShortcutRow[] {
    const rows: ShortcutRow[] = [
      { action: tr('返回上一级', 'Go Back', this.appLang), keys: tr('Esc / 顶栏返回按钮', 'Esc / Top Bar Back', this.appLang) },
      { action: tr('回到桌面', 'Go Home', this.appLang), keys: tr('顶栏主页按钮', 'Top Bar Home', this.appLang) },
      { action: tr('切换多任务', 'Recent Apps', this.appLang), keys: tr('顶栏多任务按钮', 'Top Bar Recents', this.appLang) },
      { action: tr('横竖屏切换', 'Rotate Screen', this.appLang), keys: tr('顶栏旋转按钮', 'Top Bar Rotate', this.appLang) },
      { action: tr('鼠标滚轮滚动页面', 'Scroll with Mouse Wheel', this.appLang), keys: tr('滚轮上下滚动', 'Scroll Wheel Up/Down', this.appLang) },
    ];
    if (supportsFreeformAppWindow(this.hostCap)) {
      rows.push({
        action: tr('将当前应用拆出为融合窗口', 'Pop Out App to Fusion Window', this.appLang),
        keys: tr('顶栏「拆出」按钮', 'Top Bar Pop-out Button', this.appLang),
      });
    }
    return rows;
  }

  private formatResolutionPresetLabel(item: ResolutionPresetItem): string {
    if (item.key === '540x960') return tr('540×960 轻量竖', '540×960 Portrait Lite', this.appLang);
    if (item.key === '720x1280') return tr('720×1280 竖', '720×1280 Portrait', this.appLang);
    if (item.key === '1080x1920') return tr('1080×1920 竖', '1080×1920 Portrait', this.appLang);
    if (item.key === '960x540') return tr('960×540 轻量横', '960×540 Landscape Lite', this.appLang);
    if (item.key === '1280x720') return tr('1280×720 横', '1280×720 Landscape', this.appLang);
    if (item.key === '1600x900') return tr('1600×900 横', '1600×900 Landscape', this.appLang);
    if (item.key === '1920x1080') return tr('1920×1080 横', '1920×1080 Landscape', this.appLang);
    return item.label;
  }

  private formatSameAspectPresetLabel(item: AspectResolutionPreset): string {
    if (item.isNative) {
      return tr(`原生分辨率 (${item.w}×${item.h})`, `Native (${item.w}×${item.h})`, this.appLang);
    }
    if (item.label.startsWith('省电多开')) {
      return tr(`省电多开 (${item.w}×${item.h})`, `Eco Multi-Open (${item.w}×${item.h})`, this.appLang);
    }
    if (item.label.startsWith('标准均衡')) {
      return tr(`标准均衡 (${item.w}×${item.h})`, `Balanced (${item.w}×${item.h})`, this.appLang);
    }
    if (item.label.startsWith('高清画质')) {
      return tr(`高清画质 (${item.w}×${item.h})`, `HD Quality (${item.w}×${item.h})`, this.appLang);
    }
    return item.label;
  }

  private formatOtaPresetLabel(preset: TangoOtaPreset): string {
    if (preset.id === 'op16') return tr('一加 16 · Android 17（推荐）', 'OnePlus 16 · Android 17 (Rec.)', this.appLang);
    if (preset.id === 'op15') return tr('一加 15 · Android 16', 'OnePlus 15 · Android 16', this.appLang);
    if (preset.id === 'op13') return tr('一加 13 · Android 16', 'OnePlus 13 · Android 16', this.appLang);
    return preset.label;
  }

  private formatDeviceModelPresetLabel(preset: DeviceModelPreset): string {
    if (preset.brand.length === 0 && preset.model.length === 0) {
      return tr('默认（系统自动识别）', 'Default (Auto)', this.appLang);
    }
    return preset.label;
  }

  private queryLiveStatus(syncTelemetry: boolean): RuntimeStatus {
    const base: RuntimeStatus = native.getStatus(syncTelemetry);
    if (this.instance) {
      try {
        const ds: DaemonRuntimeStatus = daemonClient.getStatus(this.instance.id, true);
        if (ds.running) {
          const liveCpu: number = ds.appCpu > 0 ? ds.appCpu : ds.systemCpu;
          const merged: RuntimeStatus = {
            running: true,
            paused: ds.paused,
            connected: true,
            wmAgentReady: ds.wmAgentReady,
            gmsAvailable: base.gmsAvailable,
            microgAvailable: base.microgAvailable,
            gmsEnabled: base.gmsEnabled,
            gmsMode: base.gmsMode,
            vsyncActive: ds.fps > 0,
            inputReady: ds.wmAgentReady,
            audioActive: !ds.muted && this.instance.enableAudio,
            frames: ds.frames,
            width: ds.width > 0 ? ds.width : this.draftWidth,
            height: ds.height > 0 ? ds.height : this.draftHeight,
            displayRotation: ds.guestRotation,
            fps: ds.fps,
            refreshRate: ds.refreshRate > 0 ? ds.refreshRate : this.draftRefreshRate,
            cpuPercent: liveCpu,
            memMb: ds.containerRssMb,
            hostMemMb: ds.hostRssMb,
            gfxMemMb: ds.graphicsMemMb,
            memLimitMb: this.instance.memLimitMb > 0 ? this.instance.memLimitMb : this.draftMemMb,
            activeProcs: ds.activeProcs,
            hostCpuCores: base.hostCpuCores,
            profile: this.instance.profile,
            gpuMode: ds.gpuMode.length > 0 ? ds.gpuMode : base.gpuMode,
            syscallMode: base.syscallMode,
            arm32TranslatorMode: base.arm32TranslatorMode,
            executionMode: base.executionMode || 'native',
            arm32TranslatorActive: base.arm32TranslatorActive,
            gpuRenderer: ds.gpuRenderer.length > 0 ? ds.gpuRenderer : base.gpuRenderer,
            cpuset: ds.cpuset.length > 0 ? ds.cpuset : base.cpuset,
            topology: base.topology,
            statusText: ds.status,
            activeInstanceId: ds.instanceId,
            shareDir: base.shareDir,
          };
          return merged;
        }
      } catch (_e) {
      }
    }
    return base;
  }

  private refreshTranslatorInfo(): void {
    try {
      this.translatorInfo = native.getArm32TranslatorInfo(this.filesDir);
    } catch (_e) {
    }
  }

  private getSelectedOtaPreset(): TangoOtaPreset {
    for (let i: number = 0; i < TANGO_OTA_PRESETS.length; i++) {
      if (TANGO_OTA_PRESETS[i].id === this.otaPresetId) {
        return TANGO_OTA_PRESETS[i];
      }
    }
    return TANGO_OTA_PRESETS[0];
  }

  private formatTranslatorBadge(): string {
    if (this.draftArm32TranslatorMode === 'qemu') {
      return tr('内置通用引擎', 'Built-in Compat Engine', this.appLang);
    }
    if (this.translatorInfo && this.translatorInfo.installed) {
      const ver: string = this.translatorInfo.version.length > 0 ? ` ${this.translatorInfo.version}` : '';
      return tr(`高速引擎${ver} 已就绪`, `High-Speed Engine${ver} Ready`, this.appLang);
    }
    return tr('内置通用引擎', 'Built-in Compat Engine', this.appLang);
  }

  private async startOtaFetch(): Promise<void> {
    if (this.otaFetching || this.translatorBusy) return;
    if (this.filesDir.length === 0) {
      this.onToast(tr('应用目录尚未就绪', 'App directory is not ready yet', this.appLang));
      return;
    }
    const preset: TangoOtaPreset = this.getSelectedOtaPreset();
    this.otaFetching = true;
    this.otaProgressPct = 2;
    this.otaFetchedMb = 0;
    this.otaStatusText = tr(
      `正在连接加速引擎源 (${preset.model})...`,
      `Connecting to accelerator source (${preset.model})...`,
      this.appLang
    );
    try {
      const res: string = await tangoOtaFetcher.fetchAndInstallFromOta(
        preset,
        this.filesDir,
        (p: TangoOtaProgress) => {
          this.otaProgressPct = p.percent;
          this.otaFetchedMb = p.fetchedMb;
          this.otaStatusText = p.detail;
        }
      );
      if (res.startsWith('OK:')) {
        this.refreshTranslatorInfo();
        this.onToast(tr(
          '32 位高速加速引擎安装成功，重启 32/64 位设备后生效',
          '32-bit high-speed engine installed. Restart 32/64-bit devices to take effect',
          this.appLang
        ));
      } else if (res === 'CANCELLED') {
        this.onToast(tr('已取消在线获取', 'Online download cancelled', this.appLang));
      } else {
        this.onToast(tr(
          `在线获取失败：${res.replace('ERR:', '')}`,
          `Download failed: ${res.replace('ERR:', '')}`,
          this.appLang
        ));
      }
    } catch (e) {
      this.otaStatusText = tr(`获取异常：${String(e)}`, `Error: ${String(e)}`, this.appLang);
      this.onToast(tr(`在线获取异常：${String(e)}`, `Download error: ${String(e)}`, this.appLang));
    } finally {
      this.otaFetching = false;
    }
  }

  private async pickAndImportTranslator(): Promise<void> {
    if (this.translatorBusy || this.otaFetching) return;
    if (this.filesDir.length === 0) {
      this.onToast(tr('应用私有目录尚未就绪', 'App private directory is not ready yet', this.appLang));
      return;
    }
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
      const opts: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
      opts.maxSelectNumber = 1;
      const uris: string[] = await docPicker.select(opts);
      if (!uris || uris.length === 0 || !uris[0]) {
        return;
      }
      this.translatorBusy = true;
      const srcUri: string = uris[0];
      const transDir: string = `${this.filesDir}/translators`;
      native.ensureDir(transDir);
      const tmpPath: string = `${transDir}/.import_${Date.now()}.bin`;

      const srcFile: fileIo.File = fileIo.openSync(srcUri, fileIo.OpenMode.READ_ONLY);
      const dstFile: fileIo.File = fileIo.openSync(
        tmpPath,
        fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
      );
      const buf: ArrayBuffer = new ArrayBuffer(131072);
      try {
        let n: number = fileIo.readSync(srcFile.fd, buf);
        while (n > 0) {
          fileIo.writeSync(dstFile.fd, buf, { length: n });
          n = fileIo.readSync(srcFile.fd, buf);
        }
      } finally {
        try { fileIo.closeSync(dstFile); } catch (_e) {}
        try { fileIo.closeSync(srcFile); } catch (_e) {}
      }

      let res: string = '';
      try {
        res = await native.installArm32TranslatorAsync(this.filesDir, tmpPath, 'auto');
      } finally {
        try { fileIo.unlinkSync(tmpPath); } catch (_e) {}
      }

      if (res.startsWith('OK:')) {
        this.refreshTranslatorInfo();
        this.otaStatusText = tr('已从本地成功导入 32 位高速加速引擎', '32-bit high-speed engine imported from local file', this.appLang);
        this.onToast(tr(
          '已成功导入加速引擎，重启 32/64 位设备后生效',
          'Accelerator engine imported. Restart 32/64-bit devices to take effect',
          this.appLang
        ));
      } else {
        this.onToast(tr(`导入失败：${res.replace('ERR:', '')}`, `Import failed: ${res.replace('ERR:', '')}`, this.appLang));
      }
    } catch (e) {
      this.onToast(tr(`选择或导入文件失败：${String(e)}`, `Failed to select or import file: ${String(e)}`, this.appLang));
    } finally {
      this.translatorBusy = false;
    }
  }

  private async removeExternalTranslator(): Promise<void> {
    if (this.translatorBusy || this.otaFetching) return;
    this.translatorBusy = true;
    try {
      const res: string = await native.removeArm32TranslatorAsync(this.filesDir);
      this.refreshTranslatorInfo();
      if (res === 'OK') {
        this.otaStatusText = tr('已清除外部加速引擎，自动恢复内置通用引擎', 'External engine removed; reverted to built-in compat engine', this.appLang);
        this.onToast(tr('已恢复内置 32 位兼容引擎，重启设备后生效', 'Reverted to built-in 32-bit engine. Restart device to apply', this.appLang));
      } else {
        this.onToast(tr(`清除失败：${res}`, `Remove failed: ${res}`, this.appLang));
      }
    } catch (e) {
      this.onToast(tr(`清除异常：${String(e)}`, `Remove error: ${String(e)}`, this.appLang));
    } finally {
      this.translatorBusy = false;
    }
  }

  private switchTab(tabKey: string, idx: number): void {
    if (this.activeTab === tabKey) return;
    try {
      this.getUIContext().animateTo({
        duration: Motion.DUR_SHORT,
        curve: Motion.SPRING_SNAPPY
      }, () => {
        this.activeTab = tabKey;
        this.activeMainTabIndex = idx;
      });
    } catch (_e) {
      this.activeTab = tabKey;
      this.activeMainTabIndex = idx;
    }
    if (tabKey === 'disk') {
      this.refreshDiskUsageAsync();
    } else if (tabKey === 'audio') {
      this.refreshLightState();
    } else if (tabKey === 'diag') {
      this.refreshFullDiagAsync();
    } else if (tabKey === 'other') {
      this.refreshLightState();
      this.refreshGsfBackups();
    }
  }

  private animateOption(fn: () => void): void {
    try {
      this.getUIContext().animateTo({
        duration: Motion.DUR_MICRO,
        curve: Motion.SPRING_SNAPPY
      }, fn);
    } catch (_e) {
      fn();
    }
  }

  private async refreshGmsInstallStates(): Promise<void> {
    if (this.filesDir.length === 0) return;
    try {
      const fullSt = await imageManager.probeItemStatus('gms_full', this.filesDir, '');
      const microgSt = await imageManager.probeItemStatus('gms_microg', this.filesDir, '');
      this.gmsFullInstalled = fullSt.installed;
      this.microgInstalled = microgSt.installed;
    } catch (_e) {
    }
  }

  private refreshLightState(): void {
    this.refreshGmsInstallStates();
    try {
      const st: RuntimeStatus = this.queryLiveStatus(false);
      this.diagStatus = st;
      if (st.shareDir && st.shareDir.length > 0) {
        this.shareDir = st.shareDir;
      } else {
        this.shareDir = resolveBestShareDir(this.filesDir);
      }
      if (this.instance && this.filesDir.length > 0) {
        this.gsfAndroidId = native.getGsfAndroidId(this.filesDir, this.instance.dataSubdir);
      }
    } catch (_e) {
      this.shareDir = resolveBestShareDir(this.filesDir);
    }
  }

  private refreshGsfBackups(): void {
    try {
      const dir: string = resolveBestBackupDir(this.filesDir, this.backupDir);
      this.gsfBackups = native.listGsfBackupFiles(dir);
    } catch (_e) {
      this.gsfBackups = [];
    }
  }

  private async refreshDiskUsageAsync(): Promise<void> {
    if (!this.instance || this.filesDir.length === 0 || this.loadingDisk) return;
    this.loadingDisk = true;
    try {
      const mb: number = await native.getInstanceDiskMbAsync(this.filesDir, this.instance.dataSubdir);
      this.diskUsageMb = mb;
      this.diskMeasured = true;
    } catch (_e) {
    } finally {
      this.loadingDisk = false;
    }
  }

  private async refreshFullDiagAsync(): Promise<void> {
    try {
      const st: RuntimeStatus = this.queryLiveStatus(true);
      this.diagStatus = st;
      if (st.shareDir && st.shareDir.length > 0) {
        this.shareDir = st.shareDir;
      }
    } catch (_e) {
    }
    await this.refreshDiskUsageAsync();
  }

  private formatGsfBackupLabel(fileName: string): string {
    // Expected: gsf_id_<digits>_<YYYYMMDD_HHMMSS>.tar.gz
    if (fileName.startsWith('gsf_id_')) {
      const rest: string = fileName.substring(7);
      const parts: string[] = rest.split('_');
      if (parts.length >= 2) {
        const idPart: string = parts[0];
        const datePart: string = parts[1];
        if (datePart.length === 8) {
          return `ID ${idPart} · ${datePart.substring(0, 4)}-${datePart.substring(4, 6)}-${datePart.substring(6, 8)}`;
        }
        return `ID ${idPart}`;
      }
    }
    return fileName;
  }

  private async exportGsfIdentity(): Promise<void> {
    if (!this.instance || this.gsfBusy) return;
    if (this.gsfAndroidId.length === 0) {
      this.onToast(tr(
        '尚未检测到 GSF 设备 ID，请先开启 GMS 并启动设备联网',
        'No GSF Device ID detected yet. Enable GMS and boot the device online first',
        this.appLang
      ));
      return;
    }
    this.gsfBusy = true;
    try {
      const targetDir: string = resolveBestBackupDir(this.filesDir, this.backupDir);
      native.ensureDir(targetDir);
      const d: Date = new Date();
      const stamp: string =
        `${d.getFullYear()}${String(d.getMonth() + 1).padStart(2, '0')}${String(d.getDate()).padStart(2, '0')}_` +
        `${String(d.getHours()).padStart(2, '0')}${String(d.getMinutes()).padStart(2, '0')}${String(d.getSeconds()).padStart(2, '0')}`;
      const fileName: string = `gsf_id_${this.gsfAndroidId}_${stamp}.tar.gz`;
      const outPath: string = `${targetDir}/${fileName}`;
      const res: string = await native.exportGsfIdentityAsync(this.filesDir, this.instance.dataSubdir, outPath);
      if (res.startsWith('OK:')) {
        this.refreshGsfBackups();
        this.onToast(tr(`已备份认证 ID 至 ${fileName}`, `Backed up certified ID to ${fileName}`, this.appLang));
      } else {
        this.onToast(tr(`备份失败：${res.replace('ERR:', '')}`, `Backup failed: ${res.replace('ERR:', '')}`, this.appLang));
      }
    } catch (e) {
      this.onToast(tr(`备份异常：${String(e)}`, `Backup error: ${String(e)}`, this.appLang));
    } finally {
      this.gsfBusy = false;
    }
  }

  private async importGsfIdentityFromPath(tarPath: string, deleteAfter: boolean): Promise<void> {
    if (!this.instance || this.gsfBusy) return;
    if (this.isInstanceRunning) {
      this.onToast(tr(
        '请先停止当前设备，再导入已认证的 GSF ID',
        'Stop this device before importing a certified GSF ID',
        this.appLang
      ));
      return;
    }
    this.gsfBusy = true;
    try {
      const res: string = await native.importGsfIdentityAsync(this.filesDir, this.instance.dataSubdir, tarPath);
      if (res.startsWith('OK:')) {
        const importedId: string = res.substring(3);
        this.gsfAndroidId = importedId;
        this.onToast(tr(
          `已成功导入认证 ID：${importedId}，启动设备后自动生效`,
          `Imported certified ID: ${importedId}. Takes effect on next boot`,
          this.appLang
        ));
      } else {
        this.onToast(tr(`导入失败：${res.replace('ERR:', '')}`, `Import failed: ${res.replace('ERR:', '')}`, this.appLang));
      }
    } catch (e) {
      this.onToast(tr(`导入异常：${String(e)}`, `Import error: ${String(e)}`, this.appLang));
    } finally {
      if (deleteAfter) {
        try { fileIo.unlinkSync(tarPath); } catch (_e) {}
      }
      this.gsfBusy = false;
    }
  }

  private async pickAndImportGsfIdentity(): Promise<void> {
    if (!this.instance || this.gsfBusy) return;
    if (this.isInstanceRunning) {
      this.onToast(tr(
        '请先停止当前设备，再导入已认证的 GSF ID',
        'Stop this device before importing a certified GSF ID',
        this.appLang
      ));
      return;
    }
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
      const opts: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
      opts.maxSelectNumber = 1;
      opts.fileSuffixFilters = [tr('GSF 认证备份|.gz,.tar', 'GSF ID Backup|.gz,.tar', this.appLang)];
      const uris: string[] = await docPicker.select(opts);
      if (!uris || uris.length === 0 || !uris[0]) {
        return;
      }
      const srcUri: string = uris[0];
      const tmpPath: string = `${this.filesDir}/tmp_gsf_import_${Date.now()}.tar.gz`;
      const srcFile: fileIo.File = fileIo.openSync(srcUri, fileIo.OpenMode.READ_ONLY);
      const dstFile: fileIo.File = fileIo.openSync(
        tmpPath,
        fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
      );
      const buf: ArrayBuffer = new ArrayBuffer(131072);
      try {
        let n: number = fileIo.readSync(srcFile.fd, buf);
        while (n > 0) {
          fileIo.writeSync(dstFile.fd, buf, { length: n });
          n = fileIo.readSync(srcFile.fd, buf);
        }
      } finally {
        try { fileIo.closeSync(dstFile); } catch (_e) {}
        try { fileIo.closeSync(srcFile); } catch (_e) {}
      }
      await this.importGsfIdentityFromPath(tmpPath, true);
    } catch (e) {
      this.onToast(tr(`选择备份文件失败：${String(e)}`, `Failed to select backup file: ${String(e)}`, this.appLang));
    }
  }

  private async deleteGsfBackupFile(fileName: string): Promise<void> {
    if (this.gsfBusy) return;
    const targetDir: string = resolveBestBackupDir(this.filesDir, this.backupDir);
    const fullPath: string = `${targetDir}/${fileName}`;
    try {
      const ok: boolean = await native.deleteManagedPathAsync(fullPath);
      this.refreshGsfBackups();
      this.onToast(ok
        ? tr(`已删除备份：${fileName}`, `Backup deleted: ${fileName}`, this.appLang)
        : tr('删除备份失败', 'Failed to delete backup', this.appLang));
    } catch (e) {
      this.onToast(tr(`删除失败：${String(e)}`, `Delete failed: ${String(e)}`, this.appLang));
    }
  }

  private copyToHostClipboard(txt: string, okToast: string): void {
    try {
      const sysPb: pasteboard.SystemPasteboard = pasteboard.getSystemPasteboard();
      const pd: pasteboard.PasteData = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, txt);
      sysPb.setData(pd).then(() => {
        this.onToast(okToast);
      }).catch(() => {
        this.onToast(tr('复制到剪贴板失败', 'Failed to copy to clipboard', this.appLang));
      });
    } catch (_e) {
      this.onToast(tr('复制到剪贴板失败', 'Failed to copy to clipboard', this.appLang));
    }
  }

  private resetToDefaults(): void {
    this.animateOption(() => {
      this.draftProfile = 'Balanced';
      this.draftCpuCores = 4;
      this.draftMemMb = 4096;
      this.draftDiskLimitGb = 64;
      this.draftGpuMode = 'vulkan';
      this.draftSyscallMode = 'adaptive';
      this.draftArm32TranslatorMode = 'auto';
      this.draftExecutionMode = 'auto';
      this.draftRefreshRate = 120;
      this.draftRunMode = 'emulator';
      this.draftDeviceType = 'phone';
      this.draftResKey = '720x1280';
      this.draftWidth = 720;
      this.draftHeight = 1280;
      this.draftDpi = 320;
      this.draftEnableAudio = true;
      this.draftEnableRoot = true;
      this.draftEnableGms = false;
      this.draftGmsMode = 'none';
      this.draftKeepAlive = true;
      this.draftDisplayHost = 'standalone';
      this.draftFullscreenFollowOrientation = true;
      this.draftCloseAction = 'background';
      this.draftUseSharedApps = true;
      this.draftPreventSleep = false;
      this.draftAutoGamepad = true;
      this.draftCompactDisk = false;
      this.draftBrand = '';
      this.draftModel = '';
      this.draftAdbPort = 5555;
    });
    if (this.hasUnsavedChanges()) {
      this.onToast(tr('已恢复默认配置，点击顶部「保存」后生效', 'Defaults restored. Tap Save to apply', this.appLang));
    } else {
      this.onToast(tr('当前已是默认配置', 'Already using default settings', this.appLang));
    }
  }

  private handleSave(): void {
    if (!this.instance) {
      this.onCancel();
      return;
    }
    const next: DeviceInstance = cloneInstanceRecord(this.instance);
    next.profile = this.draftProfile;
    next.cpuCores = this.draftCpuCores;
    next.memLimitMb = this.draftMemMb;
    next.diskLimitGb = normalizeDiskLimitGb(this.draftDiskLimitGb);
    next.gpuMode = this.draftGpuMode;
    next.syscallMode = normalizeSyscallMode(this.draftSyscallMode);
    next.arm32TranslatorMode = normalizeArm32TranslatorMode(this.draftArm32TranslatorMode);
    next.executionMode = normalizeExecutionMode(this.draftExecutionMode);
    next.refreshRate = this.draftRefreshRate;
    next.runMode = this.draftRunMode;
    next.deviceType = this.draftDeviceType;
    next.resolutionKey = this.draftResKey;
    next.width = this.draftWidth;
    next.height = this.draftHeight;
    next.dpi = this.draftDpi;
    next.enableAudio = this.draftEnableAudio;
    next.enableRoot = this.draftEnableRoot;
    next.gmsMode = this.draftGmsMode;
    next.enableGms = this.draftGmsMode !== 'none';
    next.keepAlive = this.draftKeepAlive;
    next.displayHost = normalizeDisplayHost(this.draftDisplayHost, next.scenario);
    next.fullscreenFollowOrientation = this.draftFullscreenFollowOrientation;
    next.closeAction = normalizeCloseAction(this.draftCloseAction);
    next.useSharedApps = this.draftUseSharedApps;
    next.preventSleep = this.draftPreventSleep;
    next.autoGamepad = this.draftAutoGamepad;
    next.compactDisk = this.draftCompactDisk;
    next.deviceBrand = this.draftBrand.trim();
    next.deviceModel = this.draftModel.trim();
    next.adbPort = this.draftAdbPort;
    this.savedBaseline = cloneInstanceRecord(next);
    this.savedEpoch += 1;
    this.onSave(next);
  }

  @Builder
  private perfTabBody() {
    Column({ space: Spacing.MD }) {
      if (this.isInstanceRunning) {
        Row({ space: Spacing.SM }) {
          SymbolGlyph($r('sys.symbol.info_circle'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.icon_emphasize')])
          Text(tr(
            '设备运行中，部分 CPU/内存/渲染设置将在重启设备后生效',
            'Device is running. CPU, memory, and renderer changes apply after restart',
            this.appLang
          ))
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_emphasize'))
            .layoutWeight(1)
        }
        .width('100%')
        .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM, bottom: Spacing.SM })
        .borderRadius(Radius.MD)
        .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
      }

      Column({ space: Spacing.MD }) {
        Text(tr('性能方案', 'Performance Profile', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))
        Flex({
          wrap: FlexWrap.Wrap,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
        }) {
          SettingsOptionPill({
            label: tr('性能模式', 'Performance', this.appLang),
            active: this.draftProfile === 'Performance',
            onTap: () => {
              this.animateOption(() => {
                this.draftProfile = 'Performance';
                this.draftCpuCores = profileToCpuCores('Performance');
              });
            }
          })
          SettingsOptionPill({
            label: tr('均衡模式（推荐）', 'Balanced (Recommended)', this.appLang),
            active: this.draftProfile === 'Balanced',
            onTap: () => {
              this.animateOption(() => {
                this.draftProfile = 'Balanced';
                this.draftCpuCores = profileToCpuCores('Balanced');
              });
            }
          })
          SettingsOptionPill({
            label: tr('极省多开 (1核/1.5G/30Hz)', 'Ultra Eco (1C/1.5G/30Hz)', this.appLang),
            active: this.draftProfile === 'Eco' && this.draftCpuCores === 1 && this.draftRefreshRate === 30,
            onTap: () => {
              this.animateOption(() => {
                this.draftProfile = 'Eco';
                this.draftCpuCores = 1;
                this.draftMemMb = 1536;
                this.draftRefreshRate = 30;
              });
            }
          })
          SettingsOptionPill({
            label: tr('多开游戏 (2核/2G/30Hz)', 'Multi-Game (2C/2G/30Hz)', this.appLang),
            active: this.draftProfile === 'Eco' && this.draftCpuCores === 2 && this.draftRefreshRate === 30,
            onTap: () => {
              this.animateOption(() => {
                this.draftProfile = 'Eco';
                this.draftCpuCores = 2;
                this.draftMemMb = 2048;
                this.draftRefreshRate = 30;
              });
            }
          })
          SettingsOptionPill({
            label: tr('节能模式', 'Eco Mode', this.appLang),
            active: this.draftProfile === 'Eco' && this.draftRefreshRate !== 30,
            onTap: () => {
              this.animateOption(() => {
                this.draftProfile = 'Eco';
                this.draftCpuCores = profileToCpuCores('Eco');
              });
            }
          })
        }
        .width('100%')
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      Column({ space: Spacing.MD }) {
        Text(tr('计算资源分配', 'Compute Resources', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))

        if (this.isCompact()) {
          Column({ space: Spacing.SM }) {
            Text(tr('CPU 核数', 'CPU Cores', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              ForEach(
                this.getAllowedCpuCoreOptions(),
                (cores: number) => {
                  SettingsOptionPill({
                    label: tr(`${cores} 核`, cores === 1 ? '1 Core' : `${cores} Cores`, this.appLang),
                    active: this.draftCpuCores === cores,
                    onTap: () => { this.animateOption(() => { this.draftCpuCores = cores; }); }
                  })
                },
                (cores: number): string => `c_cpu_${cores}_${this.appLang}`
              )
            }
            .width('100%')
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)
        } else {
          Row({ space: Spacing.MD }) {
            Text(tr('CPU 核数', 'CPU Cores', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
              .width(this.appLang === 'en' ? 88 : 64)
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              ForEach(
                this.getAllowedCpuCoreOptions(),
                (cores: number) => {
                  SettingsOptionPill({
                    label: tr(`${cores} 核`, cores === 1 ? '1 Core' : `${cores} Cores`, this.appLang),
                    active: this.draftCpuCores === cores,
                    onTap: () => { this.animateOption(() => { this.draftCpuCores = cores; }); }
                  })
                },
                (cores: number): string => `w_cpu_${cores}_${this.appLang}`
              )
            }
            .layoutWeight(1)
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)
        }

        Text(
          this.hostCap
            ? tr(
                `本机单设备推荐上限：最多 ${this.hostCap.maxGuestCores} 核 / ${formatMbToGb(this.hostCap.maxSingleInstanceMemMb)}（已自动为系统预留流畅余量）`,
                `Recommended per-device limit: up to ${this.hostCap.maxGuestCores} cores / ${formatMbToGb(this.hostCap.maxSingleInstanceMemMb)} (reserves headroom for host)`,
                this.appLang
              )
            : tr(
                '系统会根据本机硬件自动智能调度性能核心，并为宿主保留流畅余量',
                'Automatically schedules performance cores while reserving headroom for the host system',
                this.appLang
              )
        )
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))

        if (this.isCompact()) {
          Column({ space: Spacing.SM }) {
            Text(tr('内存上限', 'RAM Limit', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              ForEach(
                this.getAllowedMemOptionsMb(),
                (mem: number) => {
                  SettingsOptionPill({
                    label: formatMbToGb(mem),
                    active: this.draftMemMb === mem,
                    onTap: () => { this.animateOption(() => { this.draftMemMb = mem; }); }
                  })
                },
                (mem: number): string => `c_mem_${mem}`
              )
            }
            .width('100%')
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)
        } else {
          Row({ space: Spacing.MD }) {
            Text(tr('内存上限', 'RAM Limit', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
              .width(this.appLang === 'en' ? 88 : 64)
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              ForEach(
                this.getAllowedMemOptionsMb(),
                (mem: number) => {
                  SettingsOptionPill({
                    label: formatMbToGb(mem),
                    active: this.draftMemMb === mem,
                    onTap: () => { this.animateOption(() => { this.draftMemMb = mem; }); }
                  })
                },
                (mem: number): string => `w_mem_${mem}`
              )
            }
            .layoutWeight(1)
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)
        }
      }
      .width('100%')
      .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      Column({ space: Spacing.MD }) {
        Text(tr('图形渲染与高刷引擎', 'Graphics & Refresh Rate', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))

        if (this.isCompact()) {
          Column({ space: Spacing.SM }) {
            Text(tr('显卡渲染', 'Renderer', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              SettingsOptionPill({
                label: tr('Vulkan（推荐）', 'Vulkan (Recommended)', this.appLang),
                active: this.draftGpuMode === 'vulkan',
                onTap: () => { this.animateOption(() => { this.draftGpuMode = 'vulkan'; }); }
              })
              SettingsOptionPill({
                label: 'OpenGL ES',
                active: this.draftGpuMode === 'gles',
                onTap: () => { this.animateOption(() => { this.draftGpuMode = 'gles'; }); }
              })
              SettingsOptionPill({
                label: tr('CPU 软件渲染', 'CPU Software', this.appLang),
                active: this.draftGpuMode === 'swiftshader',
                onTap: () => { this.animateOption(() => { this.draftGpuMode = 'swiftshader'; }); }
              })
            }
            .width('100%')
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)

          Column({ space: Spacing.SM }) {
            Text(tr('屏幕帧率', 'Refresh Rate', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              ForEach(
                REFRESH_RATES,
                (hz: number) => {
                  SettingsOptionPill({
                    label: `${hz} Hz`,
                    active: this.draftRefreshRate === hz,
                    onTap: () => { this.animateOption(() => { this.draftRefreshRate = hz; }); }
                  })
                },
                (hz: number): string => `c_hz_${hz}`
              )
            }
            .width('100%')
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)
        } else {
          Row({ space: Spacing.MD }) {
            Text(tr('显卡渲染', 'Renderer', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
              .width(this.appLang === 'en' ? 88 : 64)
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              SettingsOptionPill({
                label: tr('Vulkan（推荐）', 'Vulkan (Recommended)', this.appLang),
                active: this.draftGpuMode === 'vulkan',
                onTap: () => { this.animateOption(() => { this.draftGpuMode = 'vulkan'; }); }
              })
              SettingsOptionPill({
                label: 'OpenGL ES',
                active: this.draftGpuMode === 'gles',
                onTap: () => { this.animateOption(() => { this.draftGpuMode = 'gles'; }); }
              })
              SettingsOptionPill({
                label: tr('CPU 软件渲染', 'CPU Software', this.appLang),
                active: this.draftGpuMode === 'swiftshader',
                onTap: () => { this.animateOption(() => { this.draftGpuMode = 'swiftshader'; }); }
              })
            }
            .layoutWeight(1)
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)

          Row({ space: Spacing.MD }) {
            Text(tr('屏幕帧率', 'Refresh Rate', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
              .width(this.appLang === 'en' ? 88 : 64)
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              ForEach(
                REFRESH_RATES,
                (hz: number) => {
                  SettingsOptionPill({
                    label: `${hz} Hz`,
                    active: this.draftRefreshRate === hz,
                    onTap: () => { this.animateOption(() => { this.draftRefreshRate = hz; }); }
                  })
                },
                (hz: number): string => String(hz)
              )
            }
            .layoutWeight(1)
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)
        }

        Text(tr(
          'Vulkan 模式启用原生硬件图形加速，支持流畅高帧率画面输出',
          'Vulkan enables native hardware graphics acceleration for smooth high-FPS output',
          this.appLang
        ))
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
      }
      .width('100%')
      .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      // 32-bit App Compatibility Acceleration Panel (PC / Tablet 32/64-bit mode only; hidden in Phone 64-bit-only mode)
      if (!isPhoneStandaloneOnlyMode(this.hostCap)) {
      Column({ space: Spacing.MD }) {
        Row({ space: Spacing.SM }) {
          Text(tr('32 位应用加速引擎', '32-bit App Accelerator', this.appLang))
            .fontSize(FontSize.BODY_MD)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_secondary'))
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })

          Text(this.formatTranslatorBadge())
            .fontSize(FontSize.MICRO)
            .fontWeight(FontWeight.Medium)
            .fontColor(
              this.draftArm32TranslatorMode === 'qemu'
                ? $r('sys.color.font_secondary')
                : (this.translatorInfo && this.translatorInfo.installed
                  ? $r('sys.color.confirm')
                  : $r('sys.color.font_emphasize'))
            )
            .padding({ left: Spacing.SM, right: Spacing.SM, top: 3, bottom: 3 })
            .borderRadius(Radius.BADGE)
            .backgroundColor(
              this.draftArm32TranslatorMode === 'qemu'
                ? $r('sys.color.comp_background_tertiary')
                : (this.translatorInfo && this.translatorInfo.installed
                  ? '#1F64BB5C'
                  : $r('sys.color.comp_emphasize_tertiary'))
            )
            .flexShrink(0)
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)

        // Current engine status box
        Column({ space: Spacing.XS }) {
          if (this.translatorInfo && this.translatorInfo.installed) {
            Text(
              tr('高速加速引擎已安装', 'High-Speed Engine Installed', this.appLang) +
              (this.translatorInfo.version.length > 0 ? ` (${this.translatorInfo.version})` : '') +
              ` · ${(this.translatorInfo.sizeBytes / (1024 * 1024)).toFixed(2)} MB`
            )
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
            Text(tr(
              '已通过完整性校验，所有 32/64 位设备均可自动调用',
              'Integrity verified; automatically used by all 32/64-bit compatible devices',
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
          } else {
            Text(tr('当前使用内置通用兼容引擎运行 32 位应用', 'Using built-in compatibility engine for 32-bit apps', this.appLang))
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
            Text(tr(
              '在线获取或导入外部高速加速引擎后，32 位游戏与应用的启动速度及帧率可显著提升',
              'Download or import an external high-speed engine to greatly boost 32-bit app launch speed and frame rate',
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
          }

          if (this.instance && this.instance.baseImageId !== 'redroid14_3264') {
            Text(tr(
              '提示：当前设备为纯 64 位版本；加速引擎对所有 32/64 位兼容版设备通用生效',
              'Note: This device uses a 64-bit-only image; the accelerator applies to all 32/64-bit compat devices',
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_emphasize'))
          }
        }
        .width('100%')
        .padding(Spacing.MD)
        .borderRadius(Radius.MD)
        .backgroundColor($r('sys.color.background_secondary'))
        .alignItems(HorizontalAlign.Start)

        // 1. Engine Mode Selector
        Column({ space: Spacing.SM }) {
          Text(tr('加速策略', 'Acceleration Policy', this.appLang))
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_secondary'))

          Flex({
            wrap: FlexWrap.Wrap,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            SettingsOptionPill({
              label: tr('自动（优先高速引擎）', 'Auto (High-Speed First)', this.appLang),
              active: this.draftArm32TranslatorMode === 'auto',
              onTap: () => { this.animateOption(() => { this.draftArm32TranslatorMode = 'auto'; }); }
            })
            SettingsOptionPill({
              label: tr('内置通用引擎', 'Built-in Compat Engine', this.appLang),
              active: this.draftArm32TranslatorMode === 'qemu',
              onTap: () => { this.animateOption(() => { this.draftArm32TranslatorMode = 'qemu'; }); }
            })
          }
          .width('100%')
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)

        Divider().color($r('sys.color.comp_divider')).opacity(0.35)

        // 2 & 3. Online Fetch + Local Import + Reset
        Column({ space: Spacing.SM }) {
          Text(tr('在线获取加速组件（约 4 MB）', 'Online Accelerator Package (~4 MB)', this.appLang))
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_secondary'))

          Flex({
            wrap: FlexWrap.Wrap,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            ForEach(
              TANGO_OTA_PRESETS,
              (preset: TangoOtaPreset) => {
                SettingsOptionPill({
                  label: this.formatOtaPresetLabel(preset),
                  active: this.otaPresetId === preset.id,
                  onTap: () => {
                    if (!this.otaFetching) {
                      this.animateOption(() => { this.otaPresetId = preset.id; });
                    }
                  }
                })
              },
              (preset: TangoOtaPreset): string => `ota_${preset.id}_${this.appLang}`
            )
          }
          .width('100%')

          if (this.otaFetching) {
            Column({ space: Spacing.XS }) {
              Row({ space: Spacing.SM }) {
                Text(this.otaStatusText)
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_emphasize'))
                  .layoutWeight(1)
                  .maxLines(2)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                Text(`${this.otaFetchedMb.toFixed(2)} MB`)
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_secondary'))
                  .flexShrink(0)
              }
              .width('100%')

              Progress({ value: this.otaProgressPct, total: 100, type: ProgressType.Linear })
                .width('100%')
                .height(6)
                .color($r('sys.color.brand'))
            }
            .width('100%')
            .padding(Spacing.SM)
            .borderRadius(Radius.SM)
            .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
          } else if (this.otaStatusText.length > 0) {
            Text(this.otaStatusText)
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_secondary'))
              .width('100%')
          }

          Flex({
            wrap: FlexWrap.Wrap,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            if (this.otaFetching) {
              Button(tr('取消获取', 'Cancel Download', this.appLang), { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.LG, right: Spacing.LG })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.warning'))
                .backgroundColor('#1AE84026')
                .onClick(() => {
                  tangoOtaFetcher.cancel();
                })
            } else {
              Button({ type: ButtonType.Capsule }) {
                Row({ space: Spacing.XS + 2 }) {
                  SymbolGlyph($r('sys.symbol.cloud_and_arrow_down'))
                    .fontSize(IconSize.SM)
                    .fontColor([$r('sys.color.icon_on_primary')])
                  Text(
                    this.translatorInfo && this.translatorInfo.installed
                      ? tr('重新在线获取', 'Re-download Online', this.appLang)
                      : tr('一键在线获取（约 4 MB）', 'Download Online (~4 MB)', this.appLang)
                  )
                    .fontSize(FontSize.CAPTION)
                    .fontWeight(FontWeight.Medium)
                    .fontColor($r('sys.color.font_on_primary'))
                    .maxLines(1)
                }
              }
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .backgroundColor($r('sys.color.brand'))
              .enabled(!this.translatorBusy)
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .onClick(() => {
                this.startOtaFetch();
              })
            }

            Button({ type: ButtonType.Capsule }) {
              Row({ space: Spacing.XS + 2 }) {
                SymbolGlyph($r('sys.symbol.folder'))
                  .fontSize(IconSize.SM)
                  .fontColor([$r('sys.color.icon_primary')])
                Text(this.translatorBusy ? tr('处理中...', 'Processing...', this.appLang) : tr('从本地文件导入', 'Import Local File', this.appLang))
                  .fontSize(FontSize.CAPTION)
                  .fontColor($r('sys.color.font_primary'))
                  .maxLines(1)
              }
            }
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .backgroundColor($r('sys.color.comp_background_tertiary'))
            .enabled(!this.translatorBusy && !this.otaFetching)
            .opacity(!this.translatorBusy && !this.otaFetching ? 1.0 : 0.45)
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
            .onClick(() => {
              this.pickAndImportTranslator();
            })

            if (this.translatorInfo && this.translatorInfo.installed) {
              Button({ type: ButtonType.Capsule }) {
                Row({ space: Spacing.XS }) {
                  SymbolGlyph($r('sys.symbol.trash'))
                    .fontSize(IconSize.XS)
                    .fontColor([$r('sys.color.warning')])
                  Text(tr('恢复内置引擎', 'Restore Built-in', this.appLang))
                    .fontSize(FontSize.CAPTION)
                    .fontColor($r('sys.color.warning'))
                    .maxLines(1)
                }
              }
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .backgroundColor('#1AE84026')
              .enabled(!this.translatorBusy && !this.otaFetching)
              .opacity(!this.translatorBusy && !this.otaFetching ? 1.0 : 0.45)
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .onClick(() => {
                this.removeExternalTranslator();
              })
            }
          }
          .width('100%')
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)

        Text(tr(
          '支持在线获取或从本地导入扩展加速包；移除后将自动恢复使用内置通用引擎（重启设备后生效）。',
          'Download online or import a local accelerator package; removing it restores the built-in engine (restart required).',
          this.appLang
        ))
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
          .lineHeight(17)
      }
      .width('100%')
      .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)
      }

      // Execution Engine & Built-in Performance Benchmark
      Column({ space: Spacing.MD }) {
        Row({ space: Spacing.SM }) {
          Column({ space: 2 }) {
            Text(tr('运行引擎与性能基准', 'Execution Engine & Benchmark', this.appLang))
              .fontSize(FontSize.BODY_LG)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
            Text(tr(
              '默认自动根据当前设备匹配最优原生加速引擎，无需手动调整',
              'Automatically selects the fastest native engine for your device',
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)

          Text(formatExecutionModeLabel(this.draftExecutionMode, this.appLang))
            .fontSize(FontSize.MICRO)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.draftExecutionMode === 'auto'
              ? $r('sys.color.confirm')
              : $r('sys.color.font_emphasize'))
            .padding({ left: Spacing.SM, right: Spacing.SM, top: 3, bottom: 3 })
            .borderRadius(Radius.BADGE)
            .backgroundColor(this.draftExecutionMode === 'auto'
              ? '#1F64BB5C'
              : $r('sys.color.comp_emphasize_tertiary'))
            .flexShrink(0)
        }
        .width('100%')

        Flex({
          wrap: FlexWrap.Wrap,
          alignItems: ItemAlign.Center,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
        }) {
          Button({ type: ButtonType.Capsule }) {
            Row({ space: Spacing.XS + 2 }) {
              SymbolGlyph($r('sys.symbol.bolt_fill'))
                .fontSize(IconSize.XS)
                .fontColor([$r('sys.color.icon_on_primary')])
              Text(tr('运行性能基准测试', 'Run Performance Benchmark', this.appLang))
                .fontSize(FontSize.CAPTION)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_on_primary'))
            }
          }
          .height(ControlSize.BTN_SM)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .backgroundColor($r('sys.color.brand'))
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
          .onClick(() => {
            this.onOpenBenchmark();
          })

          Button({ type: ButtonType.Capsule }) {
            Row({ space: Spacing.XS + 2 }) {
              SymbolGlyph($r('sys.symbol.bolt_fill'))
                .fontSize(IconSize.XS)
                .fontColor([$r('sys.color.icon_emphasize')])
              Text(tr('应用预编译加速', 'App Precompile (AOT)', this.appLang))
                .fontSize(FontSize.CAPTION)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_emphasize'))
            }
          }
          .height(ControlSize.BTN_SM)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
          .onClick(() => {
            this.onOpenAotPrecompile();
          })

          if (!isPhoneStandaloneOnlyMode()) {
            Button(
              this.showAdvancedEngine
                ? tr('收起高级引擎选项', 'Hide Advanced Engine Options', this.appLang)
                : tr('高级引擎选项（开发者）', 'Advanced Engine (Dev)', this.appLang),
              { type: ButtonType.Capsule }
            )
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_secondary'))
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .onClick(() => {
                this.animateOption(() => {
                  this.showAdvancedEngine = !this.showAdvancedEngine;
                });
              })
          }
        }
        .width('100%')

        if (this.showAdvancedEngine || isPhoneStandaloneOnlyMode()) {
          Divider().color($r('sys.color.comp_divider')).opacity(0.35)

          Flex({
            wrap: FlexWrap.Wrap,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            SettingsOptionPill({
              label: tr('FORT 混合加速', 'FORT Hybrid Acceleration', this.appLang),
              active: normalizeExecutionMode(this.draftExecutionMode) === 'hybrid_jit',
              onTap: () => { this.animateOption(() => { this.draftExecutionMode = 'hybrid_jit'; }); }
            })
            SettingsOptionPill({
              label: tr('无加速模式（纯解释对比）', 'No-Accel (Interpreter)', this.appLang),
              active: normalizeExecutionMode(this.draftExecutionMode) === 'no_accel',
              onTap: () => { this.animateOption(() => { this.draftExecutionMode = 'no_accel'; }); }
            })
            if (isWcmNativeTestAvailable(this.hostCap)) {
              SettingsOptionPill({
                label: tr('原生直通（WCM 对比测试）', 'Native Direct (WCM Test)', this.appLang),
                active: normalizeExecutionMode(this.draftExecutionMode) === 'native_wcm',
                onTap: () => { this.animateOption(() => { this.draftExecutionMode = 'native_wcm'; }); }
              })
            }
            SettingsOptionPill({
              label: tr('坚盾纯签名（仅系统库）', 'Shield Signed-Only', this.appLang),
              active: normalizeExecutionMode(this.draftExecutionMode) === 'native',
              onTap: () => { this.animateOption(() => { this.draftExecutionMode = 'native'; }); }
            })
          }
          .width('100%')

          Text(tr(
            'FORT 混合加速（推荐）：0-WCM 手机架构，开启 FORT 预编译缓存加速与硬件视频解码直通。\n无加速模式（纯解释对比）：关闭 FORT 加速，第三方原生库以纯解释方式运行，用于对照加速前后差异。\n原生直通（WCM 对比测试，仅本机测试包可见）：1.0× 原生直通执行全部第三方库，用于排查 Vulkan/兼容性对照。\n坚盾纯签名：仅允许已签名系统库，刻意拒绝第三方未签名 .so（坚盾守护模式）。修改后需重启设备生效。',
            'FORT Hybrid Acceleration (Recommended): 0-WCM phone architecture with FORT AOT cache and hardware video decode.\nNo-Accel (Interpreter): disables FORT acceleration and runs third-party native libs in pure interpreter mode.\nNative Direct (WCM Test, local test build only): 1.0x native direct execution for Vulkan/compatibility A/B testing.\nShield Signed-Only: allows only signed system libs and denies unsigned third-party .so. Restart device to apply.',
            this.appLang
          ))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .lineHeight(17)
        }
      }
      .width('100%')
      .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
  }

  @Builder
  private displayTabBody() {
    Column({ space: Spacing.MD }) {
      // Read-only Global Run Mode status (Fusion Mode is globally bound to at most 1 device in App Settings)
      Column({ space: Spacing.SM }) {
        Row({ space: Spacing.SM }) {
          Text(tr('运行模式', 'Run Mode', this.appLang))
            .fontSize(FontSize.BODY_MD)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_secondary'))
            .layoutWeight(1)
          Text(formatRunModeLabel(this.draftRunMode, this.appLang))
            .fontSize(FontSize.CAPTION)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.draftRunMode === 'multiwindow' ? $r('sys.color.font_emphasize') : $r('sys.color.font_primary'))
            .padding({ left: Spacing.MD, right: Spacing.MD, top: 3, bottom: 3 })
            .borderRadius(Radius.CAPSULE)
            .backgroundColor(this.draftRunMode === 'multiwindow'
              ? $r('sys.color.comp_emphasize_tertiary')
              : $r('sys.color.comp_background_tertiary'))
        }
        .width('100%')

        Text(
          !supportsFreeformAppWindow(this.hostCap)
            ? tr(
                '手机模式当前固定使用「传统模拟器（独立窗口）」运行完整安卓桌面，自由窗口与融合多窗模式将在后续版本开放。',
                'Phone Mode currently runs in Traditional Emulator (Standalone Window) mode only. Freeform and Fusion windows will open in a future release.',
                this.appLang
              )
            : (this.draftRunMode === 'multiwindow'
              ? tr(
                  '当前设备已绑定为「应用融合（自由窗口）」，启动后后台静默运行并自动切到应用列表，点击应用即开独立窗口。如需更换绑定设备，请停止后在「应用设置」中调整。',
                  'This device is bound to App Fusion (Freeform): it boots silently in the background and opens Android apps in standalone windows. Stop it first to reassign in App Settings.',
                  this.appLang
                )
              : tr(
                  '当前设备以「传统模拟器（独立窗口）」运行完整安卓桌面。如需将本设备切换为「应用融合（自由窗口）」（全局限 1 台），请前往「应用设置」指定。',
                  'This device runs a full Android desktop in Classic Emulator mode. To assign App Fusion mode (max 1 device), go to App Settings.',
                  this.appLang
                ))
        )
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
          .lineHeight(17)

        if (this.draftRunMode !== 'multiwindow' && supportsMultiOpenWall(this.hostCap)) {
          Divider().color($r('sys.color.comp_divider')).opacity(0.35)

          Column({ space: Spacing.XS }) {
            Text(tr('画面显示方式', 'Display Host', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
            Text(tr(
              '「独立单窗口」单独开窗显示；「嵌入管理器」直接显示在多开墙网格中，适合游戏同屏多开',
              'Standalone opens a dedicated window; Embedded displays inside the Multi-Wall grid for multi-gaming',
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
              .lineHeight(16)
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              SettingsOptionPill({
                label: tr('独立单窗口', 'Standalone Window', this.appLang),
                active: this.draftDisplayHost !== 'embedded',
                onTap: () => { this.animateOption(() => { this.draftDisplayHost = 'standalone'; }); }
              })
              SettingsOptionPill({
                label: tr('嵌入管理器（多开墙）', 'Embedded (Multi-Wall)', this.appLang),
                active: this.draftDisplayHost === 'embedded',
                onTap: () => { this.animateOption(() => { this.draftDisplayHost = 'embedded'; }); }
              })
            }
            .width('100%')
            .margin({ top: Spacing.XS })
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)

          Divider().color($r('sys.color.comp_divider')).opacity(0.35)

          SettingsToggleRow({
            title: tr('全屏跟随系统方向', 'Follow Host Orientation in Fullscreen', this.appLang),
            desc: tr('进入全屏后自动跟随本机横竖屏切换同步旋转安卓画面', 'Automatically rotate Android display with host orientation when fullscreen', this.appLang),
            checked: this.draftFullscreenFollowOrientation,
            onToggle: (v: boolean) => { this.draftFullscreenFollowOrientation = v; }
          })
        }
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      Column({ space: Spacing.MD }) {
        Row({ space: Spacing.SM }) {
          Text(requiresSameAspectResolution()
            ? tr('分辨率预设（同屏比例自适应）', 'Resolution Presets (Screen Aspect Ratio)', this.appLang)
            : tr('分辨率预设', 'Resolution Presets', this.appLang))
            .fontSize(FontSize.BODY_MD)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_secondary'))
            .layoutWeight(1)

          if (requiresSameAspectResolution()) {
            Row({ space: Spacing.XS }) {
              SettingsOptionPill({
                label: tr('竖屏', 'Portrait', this.appLang),
                active: !this.aspectLandscape,
                onTap: () => { this.animateOption(() => { this.aspectLandscape = false; }); }
              })
              SettingsOptionPill({
                label: tr('横屏', 'Landscape', this.appLang),
                active: this.aspectLandscape,
                onTap: () => { this.animateOption(() => { this.aspectLandscape = true; }); }
              })
            }
          }
        }
        .width('100%')

        if (requiresSameAspectResolution()) {
          Flex({
            wrap: FlexWrap.Wrap,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            ForEach(
              this.getSameAspectPresets(),
              (item: AspectResolutionPreset) => {
                Button({ type: ButtonType.Normal }) {
                  Row({ space: Spacing.XS }) {
                    if (item.locked) {
                      SymbolGlyph($r('sys.symbol.lock'))
                        .fontSize(IconSize.XS)
                        .fontColor([$r('sys.color.icon_tertiary')])
                    }
                    Text(this.formatSameAspectPresetLabel(item))
                      .fontSize(FontSize.CAPTION)
                      .fontWeight(this.draftResKey === item.key ? FontWeight.Medium : FontWeight.Normal)
                      .fontColor(
                        item.locked
                          ? $r('sys.color.font_tertiary')
                          : (this.draftResKey === item.key ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                      )
                      .maxLines(1)
                  }
                }
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .borderRadius(Radius.CAPSULE)
                .backgroundColor(this.draftResKey === item.key ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
                .opacity(item.locked ? 0.55 : 1.0)
                .onClick(() => {
                  if (item.locked) {
                    this.onToast(tr(
                      '原生分辨率仅面向旗舰性能机型开放，建议选择高清或标准均衡档位',
                      'Native resolution is available on flagship devices only. Please choose HD or Balanced',
                      this.appLang
                    ));
                    return;
                  }
                  this.animateOption(() => {
                    this.draftResKey = item.key;
                    this.draftWidth = item.w;
                    this.draftHeight = item.h;
                    this.draftDpi = computeDpiForSize(item.w, item.h);
                    this.draftDeviceType = item.w > item.h ? 'tablet' : 'phone';
                  });
                })
              },
              (item: AspectResolutionPreset): string => `ar_${item.key}_${item.locked ? 1 : 0}_${this.aspectLandscape ? 1 : 0}_${this.appLang}`
            )
          }
          .width('100%')

          Text(tr(
            '移动及平板全屏形态自动匹配本机屏幕比例以避免黑边；100% 原生分辨率仅在旗舰性能设备上解锁。',
            'Fullscreen phone and tablet layouts match the host aspect ratio to avoid letterboxing; 100% native resolution unlocks on flagship hardware.',
            this.appLang
          ))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .lineHeight(16)
        } else {
          Flex({
            wrap: FlexWrap.Wrap,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            ForEach(
              RESOLUTION_PRESETS,
              (item: ResolutionPresetItem) => {
                SettingsOptionPill({
                  label: this.formatResolutionPresetLabel(item),
                  active: this.draftResKey === item.key,
                  onTap: () => {
                    this.animateOption(() => {
                      this.draftResKey = item.key;
                      this.draftWidth = item.w;
                      this.draftHeight = item.h;
                      this.draftDpi = computeDpiForSize(item.w, item.h);
                      this.draftDeviceType = item.w > item.h ? 'tablet' : 'phone';
                    });
                  }
                })
              },
              (item: ResolutionPresetItem): string => `${item.key}_${this.appLang}`
            )
          }
          .width('100%')
        }
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      Column({ space: Spacing.MD }) {
        Text(tr('像素密度（DPI）', 'Pixel Density (DPI)', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))
        Flex({
          wrap: FlexWrap.Wrap,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
        }) {
          SettingsOptionPill({
            label: '240 DPI',
            active: this.draftDpi === 240,
            onTap: () => { this.animateOption(() => { this.draftDpi = 240; }); }
          })
          SettingsOptionPill({
            label: '280 DPI',
            active: this.draftDpi === 280,
            onTap: () => { this.animateOption(() => { this.draftDpi = 280; }); }
          })
          SettingsOptionPill({
            label: '320 DPI',
            active: this.draftDpi === 320,
            onTap: () => { this.animateOption(() => { this.draftDpi = 320; }); }
          })
          SettingsOptionPill({
            label: '420 DPI',
            active: this.draftDpi === 420,
            onTap: () => { this.animateOption(() => { this.draftDpi = 420; }); }
          })
        }
        .width('100%')
        Text(tr(
          `当前画布：${this.draftWidth} × ${this.draftHeight} · ${this.draftDpi} DPI`,
          `Current Canvas: ${this.draftWidth} × ${this.draftHeight} · ${this.draftDpi} DPI`,
          this.appLang
        ))
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
  }

  @Builder
  private audioTabBody() {
    Column({ space: Spacing.MD }) {
      Column() {
        SettingsToggleRow({
          title: tr('启用设备音频输出', 'Enable Device Audio Output', this.appLang),
          desc: tr('将设备声音流畅输出至本机扬声器或已连接的音频设备', 'Route Android audio smoothly to host speakers or connected audio devices', this.appLang),
          checked: this.draftEnableAudio,
          onToggle: (v: boolean) => { this.draftEnableAudio = v; }
        })
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })

      Column({ space: Spacing.SM }) {
        Text(tr('音频状态', 'Audio Status', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))
        Text(tr('输出规格：48kHz 立体声 · 低延迟播放', 'Format: 48 kHz Stereo · Low-Latency Playback', this.appLang))
          .fontSize(FontSize.CAPTION)
          .fontColor($r('sys.color.font_primary'))
        Text(
          this.diagStatus && this.diagStatus.audioActive
            ? tr('当前音频状态：播放中', 'Current Audio: Active', this.appLang)
            : tr('当前音频状态：待机就绪', 'Current Audio: Standby', this.appLang)
        )
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
  }

  private isDiskTierAllowed(gb: number): boolean {
    const usedGb: number = this.diskUsageMb / 1024.0;
    // System occupies ~2 GB; keep at least 0.5 GB free headroom above actual userdata usage.
    const usableDataGb: number = gb - 2.0;
    return usedGb <= 0.1 || usableDataGb >= usedGb + 0.5;
  }

  @Builder
  private diskTabBody() {
    Column({ space: Spacing.MD }) {
      Column({ space: Spacing.MD }) {
        if (this.isCompact()) {
          Column({ space: Spacing.XS }) {
            Row({ space: Spacing.SM }) {
              Text(tr('磁盘空间占用', 'Storage Usage', this.appLang))
                .fontSize(FontSize.BODY_LG)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_primary'))
                .layoutWeight(1)
              Text(this.loadingDisk && !this.diskMeasured
                ? `${tr('计算中...', 'Calculating...', this.appLang)} / ${this.draftDiskLimitGb} GB`
                : `${formatDiskSize(this.diskUsageMb, this.appLang)} / ${this.draftDiskLimitGb} GB`)
                .fontSize(FontSize.TITLE_SM)
                .fontWeight(FontWeight.Bold)
                .fontColor($r('sys.color.font_emphasize'))
                .flexShrink(0)
            }
            .width('100%')
            Text(tr(
              `独立存储空间 · 可用上限约 ${Math.max(1, this.draftDiskLimitGb - 2)} GB`,
              `Isolated storage · ~${Math.max(1, this.draftDiskLimitGb - 2)} GB usable`,
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)
        } else {
          Row({ space: Spacing.MD }) {
            Column({ space: Spacing.XS }) {
              Text(tr('磁盘空间占用', 'Storage Usage', this.appLang))
                .fontSize(FontSize.BODY_LG)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_primary'))
              Text(tr('独立存储空间（与其他设备完全隔离）', 'Isolated storage (completely separate from other devices)', this.appLang))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)

            Column({ space: 2 }) {
              Text(this.loadingDisk && !this.diskMeasured
                ? `${tr('计算中...', 'Calculating...', this.appLang)} / ${this.draftDiskLimitGb} GB`
                : `${formatDiskSize(this.diskUsageMb, this.appLang)} / ${this.draftDiskLimitGb} GB`)
                .fontSize(FontSize.TITLE_MD)
                .fontWeight(FontWeight.Bold)
                .fontColor($r('sys.color.font_emphasize'))
              Text(tr(
                `虚拟可用上限约 ${Math.max(1, this.draftDiskLimitGb - 2)} GB`,
                `Usable virtual limit ~${Math.max(1, this.draftDiskLimitGb - 2)} GB`,
                this.appLang
              ))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
            }
            .alignItems(HorizontalAlign.End)
            .flexShrink(0)
          }
          .width('100%')
        }

        Divider().color($r('sys.color.comp_divider')).opacity(0.35)

        Column({ space: Spacing.SM }) {
          Row({ space: Spacing.SM }) {
            Text(tr('存储空间容量', 'Storage Capacity', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
            Text(tr('支持无损扩容', 'Lossless Resize', this.appLang))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_emphasize'))
              .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
              .borderRadius(Radius.BADGE)
              .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)

          Flex({
            wrap: FlexWrap.Wrap,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            ForEach(DISK_SIZE_OPTIONS_GB, (gb: number) => {
              Button({ type: ButtonType.Normal }) {
                Text(`${gb} GB`)
                  .fontSize(FontSize.CAPTION)
                  .fontWeight(this.draftDiskLimitGb === gb ? FontWeight.Medium : FontWeight.Normal)
                  .fontColor(this.draftDiskLimitGb === gb ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                  .maxLines(1)
              }
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .borderRadius(Radius.CAPSULE)
              .backgroundColor(
                this.draftDiskLimitGb === gb
                  ? $r('sys.color.brand')
                  : $r('sys.color.comp_background_tertiary')
              )
              .opacity(this.isDiskTierAllowed(gb) ? 1.0 : 0.45)
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .onClick(() => {
                if (!this.isDiskTierAllowed(gb)) {
                  const needGb: number = Math.ceil(this.diskUsageMb / 1024.0 + 2.5);
                  this.onToast(tr(
                    `当前已用 ${formatDiskSize(this.diskUsageMb, this.appLang)}，请选择 ${needGb} GB 以上容量`,
                    `Currently using ${formatDiskSize(this.diskUsageMb, this.appLang)}. Please select ${needGb} GB or larger`,
                    this.appLang
                  ));
                  return;
                }
                this.animateOption(() => {
                  this.draftDiskLimitGb = gb;
                });
              })
            }, (gb: number) => `disk_tier_${gb}`)
          }
          .width('100%')

          Text(tr(
            '无损调整虚拟存储上限，保留全部应用与数据，不格式化存储（重启设备生效）。8 GB 中系统约占 2 GB，可用约 6 GB；日常推荐 32 GB / 64 GB。',
            'Losslessly adjust the virtual storage limit without formatting or losing apps and data (restart required). System uses ~2 GB; 32 GB or 64 GB is recommended.',
            this.appLang
          ))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)

        Divider().color($r('sys.color.comp_divider')).opacity(0.35)

        Row({ space: Spacing.MD }) {
          Column({ space: Spacing.XS }) {
            Text(tr('磁盘缓存清理', 'Cache Cleanup', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
            Text(this.isInstanceRunning
              ? tr('设备运行中，请先停止该设备后再执行磁盘清理', 'Device is running. Stop it before cleaning cache', this.appLang)
              : tr('安全清理崩溃日志与缓存，保留已安装应用与账号数据', 'Safely clear crash logs & cache while keeping installed apps and account data', this.appLang))
              .fontSize(FontSize.MICRO)
              .fontColor(this.isInstanceRunning ? $r('sys.color.warning') : $r('sys.color.font_tertiary'))
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)

          Button(
            this.cleaningDisk ? tr('清理中...', 'Cleaning...', this.appLang) : tr('立即清理', 'Clean Now', this.appLang),
            { type: ButtonType.Capsule }
          )
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_on_primary'))
            .backgroundColor($r('sys.color.brand'))
            .flexShrink(0)
            .enabled(!this.cleaningDisk && !this.isInstanceRunning)
            .opacity(this.isInstanceRunning ? 0.45 : 1.0)
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
            .onClick(async () => {
              if (!this.instance) return;
              if (this.isInstanceRunning) {
                this.onToast(tr('请先停止该设备后再执行磁盘清理', 'Stop this device before cleaning cache', this.appLang));
                return;
              }
              this.cleaningDisk = true;
              try {
                const freed: number = await native.cleanInstanceCacheAsync(this.filesDir, this.instance.dataSubdir);
                if (freed < 0) {
                  this.onToast(tr('请先停止该设备后再执行磁盘清理', 'Stop this device before cleaning cache', this.appLang));
                  return;
                }
                this.onToast(tr(
                  `磁盘清理完成，释放 ${freed.toFixed(1)} MB`,
                  `Cleanup complete, freed ${freed.toFixed(1)} MB`,
                  this.appLang
                ));
                await this.refreshDiskUsageAsync();
              } catch (e) {
                this.onToast(tr(`清理失败：${String(e)}`, `Cleanup failed: ${String(e)}`, this.appLang));
              } finally {
                this.cleaningDisk = false;
              }
            })
        }
        .width('100%')
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })

      Column({ space: Spacing.SM }) {
        Text(tr('文件互通目录', 'Shared Folder', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))
        Row({ space: Spacing.SM }) {
          Text(this.shareDir)
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_primary'))
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Button(tr('检查目录', 'Check Folder', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_primary'))
            .backgroundColor($r('sys.color.comp_background_tertiary'))
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
            .onClick(() => {
              const ok: boolean = native.ensureDir(this.shareDir);
              this.onToast(ok
                ? tr(`共享目录已就绪：${this.shareDir}`, `Shared folder ready: ${this.shareDir}`, this.appLang)
                : tr('创建共享目录失败', 'Failed to create shared folder', this.appLang));
            })
        }
        .width('100%')
        Text(tr(
          '放入此目录的文件可在虚拟设备的「下载」共享目录中直接访问',
          'Files placed here can be accessed directly in the virtual device\'s Downloads folder',
          this.appLang
        ))
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
  }

  @Builder
  private networkTabBody() {
    Column({ space: Spacing.MD }) {
      Column({ space: Spacing.SM }) {
        Text(tr('网络连接', 'Network Connection', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))
        Row({ space: Spacing.SM }) {
          SymbolGlyph($r('sys.symbol.wifi'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.confirm')])
          Text(tr('共享本机网络（自动连接）', 'Shared Host Network (Auto)', this.appLang))
            .fontSize(FontSize.BODY_MD)
            .fontColor($r('sys.color.font_primary'))
            .layoutWeight(1)
        }
        .width('100%')
        .alignItems(VerticalAlign.Top)
        Text(tr(
          '自动跟随当前设备的 WLAN、移动网络或有线网络连接，无需手动配置',
          'Automatically shares host Wi-Fi, cellular, or Ethernet connection with no setup needed',
          this.appLang
        ))
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_tertiary'))
      }
      .width('100%')
      .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      Column({ space: Spacing.MD }) {
        Text(tr('ADB 调试端口', 'ADB Debug Port', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))
        Flex({
          wrap: FlexWrap.Wrap,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
        }) {
          SettingsOptionPill({
            label: tr('5555（默认）', '5555 (Default)', this.appLang),
            active: this.draftAdbPort === 5555,
            onTap: () => { this.animateOption(() => { this.draftAdbPort = 5555; }); }
          })
          SettingsOptionPill({
            label: '5557',
            active: this.draftAdbPort === 5557,
            onTap: () => { this.animateOption(() => { this.draftAdbPort = 5557; }); }
          })
          SettingsOptionPill({
            label: '5559',
            active: this.draftAdbPort === 5559,
            onTap: () => { this.animateOption(() => { this.draftAdbPort = 5559; }); }
          })
          SettingsOptionPill({
            label: '16384',
            active: this.draftAdbPort === 16384,
            onTap: () => { this.animateOption(() => { this.draftAdbPort = 16384; }); }
          })
        }
        .width('100%')
        Text(tr(
          `连接命令：adb connect 127.0.0.1:${this.draftAdbPort}`,
          `Connect command: adb connect 127.0.0.1:${this.draftAdbPort}`,
          this.appLang
        ))
          .fontSize(FontSize.CAPTION)
          .fontColor($r('sys.color.font_emphasize'))
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
  }

  @Builder
  private modelTabBody() {
    Column({ space: Spacing.MD }) {
      Column({ space: Spacing.MD }) {
        Text(tr('常用机型预设', 'Device Model Presets', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))

        Flex({
          wrap: FlexWrap.Wrap,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
        }) {
          ForEach(
            DEVICE_MODEL_PRESETS,
            (preset: DeviceModelPreset) => {
              SettingsOptionPill({
                label: this.formatDeviceModelPresetLabel(preset),
                active: this.draftBrand === preset.brand && this.draftModel === preset.model,
                onTap: () => {
                  this.animateOption(() => {
                    this.draftBrand = preset.brand;
                    this.draftModel = preset.model;
                  });
                }
              })
            },
            (preset: DeviceModelPreset): string => `${preset.label}_${this.appLang}`
          )
        }
        .width('100%')
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      Column({ space: Spacing.MD }) {
        Text(tr('自定义设备型号', 'Custom Device Model', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))

        Row({ space: Spacing.MD }) {
          Text(tr('品牌', 'Brand', this.appLang))
            .fontSize(FontSize.BODY_MD)
            .fontColor($r('sys.color.font_primary'))
            .width(this.appLang === 'en' ? 56 : 48)
          TextInput({
            placeholder: tr('留空使用默认，例如 Xiaomi / Google', 'Leave blank for default, e.g. Xiaomi / Google', this.appLang),
            text: this.draftBrand
          })
            .layoutWeight(1)
            .height(ControlSize.INPUT_H)
            .fontSize(FontSize.BODY_MD)
            .fontColor($r('sys.color.font_primary'))
            .backgroundColor($r('sys.color.background_secondary'))
            .borderRadius(Radius.MD)
            .onChange((v: string) => { this.draftBrand = v; })
        }
        .width('100%')

        Row({ space: Spacing.MD }) {
          Text(tr('型号', 'Model', this.appLang))
            .fontSize(FontSize.BODY_MD)
            .fontColor($r('sys.color.font_primary'))
            .width(this.appLang === 'en' ? 56 : 48)
          TextInput({
            placeholder: tr('留空使用默认，例如 Pixel 8 Pro', 'Leave blank for default, e.g. Pixel 8 Pro', this.appLang),
            text: this.draftModel
          })
            .layoutWeight(1)
            .height(ControlSize.INPUT_H)
            .fontSize(FontSize.BODY_MD)
            .fontColor($r('sys.color.font_primary'))
            .backgroundColor($r('sys.color.background_secondary'))
            .borderRadius(Radius.MD)
            .onChange((v: string) => { this.draftModel = v; })
        }
        .width('100%')
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
  }

  @Builder
  private shortcutsTabBody() {
    Column({ space: Spacing.SM }) {
      Text(tr('常用键鼠操作与快捷键', 'Keyboard & Mouse Shortcuts', this.appLang))
        .fontSize(FontSize.BODY_MD)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_secondary'))
        .margin({ bottom: Spacing.XS })

      ForEach(
        this.getShortcutItems(),
        (row: ShortcutRow, idx: number) => {
          if (this.isCompact()) {
            Column({ space: Spacing.XS }) {
              Text(row.action)
                .fontSize(FontSize.BODY_MD)
                .fontColor($r('sys.color.font_primary'))
              Text(row.keys)
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_emphasize'))
                .padding({ left: Spacing.SM, right: Spacing.SM, top: 3, bottom: 3 })
                .borderRadius(Radius.SM)
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            }
            .width('100%')
            .alignItems(HorizontalAlign.Start)
            .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM + 2, bottom: Spacing.SM + 2 })
            .borderRadius(Radius.MD)
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: 0.6, color: $r('sys.color.comp_divider') })
          } else {
            Row({ space: Spacing.MD }) {
              Text(row.action)
                .fontSize(FontSize.BODY_MD)
                .fontColor($r('sys.color.font_primary'))
                .layoutWeight(1)
              Text(row.keys)
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_emphasize'))
                .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.XS, bottom: Spacing.XS })
                .borderRadius(Radius.SM)
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            }
            .width('100%')
            .padding({ left: Spacing.LG, right: Spacing.LG, top: Spacing.MD, bottom: Spacing.MD })
            .borderRadius(Radius.MD)
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: 0.6, color: $r('sys.color.comp_divider') })
          }
        },
        (_row: ShortcutRow, idx: number): string => `sc_${idx}_${this.isCompact() ? 'c' : 'w'}_${this.appLang}`
      )
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
  }

  @Builder
  private otherTabBody() {
    Column({ space: Spacing.MD }) {
      Column({ space: Spacing.SM }) {
        Column({ space: Spacing.SM }) {
          Row({ space: Spacing.SM }) {
            Text(tr('Google 服务框架（GMS / microG）', 'Google Services (GMS / microG)', this.appLang))
              .fontSize(FontSize.BODY_LG)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
              .layoutWeight(1)
          }
          .width('100%')

          Flex({
            wrap: FlexWrap.Wrap,
            space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
          }) {
            SettingsOptionPill({
              label: tr('关闭（纯净）', 'Off (Clean)', this.appLang),
              active: this.draftGmsMode === 'none',
              onTap: () => {
                this.animateOption(() => {
                  this.draftGmsMode = 'none';
                  this.draftEnableGms = false;
                });
              }
            })
            SettingsOptionPill({
              label: (this.microgInstalled || (this.diagStatus && this.diagStatus.microgAvailable))
                ? tr('轻量 microG（已安装）', 'Lightweight microG (Installed)', this.appLang)
                : tr('轻量 microG（未下载）', 'Lightweight microG (Not Downloaded)', this.appLang),
              active: this.draftGmsMode === 'microg',
              onTap: () => {
                this.animateOption(() => {
                  this.draftGmsMode = 'microg';
                  this.draftEnableGms = true;
                });
                this.refreshLightState();
              }
            })
            SettingsOptionPill({
              label: (this.gmsFullInstalled || (this.diagStatus && this.diagStatus.gmsAvailable))
                ? tr('完整 GMS（已安装）', 'Full GMS (Installed)', this.appLang)
                : tr('完整 GMS（未下载）', 'Full GMS (Not Downloaded)', this.appLang),
              active: this.draftGmsMode === 'full',
              onTap: () => {
                this.animateOption(() => {
                  this.draftGmsMode = 'full';
                  this.draftEnableGms = true;
                });
                this.refreshLightState();
                this.refreshGsfBackups();
              }
            })
          }
          .width('100%')

          Row({ space: Spacing.SM }) {
            Text(this.draftGmsMode === 'full'
              ? ((this.gmsFullInstalled || (this.diagStatus && this.diagStatus.gmsAvailable))
                ? tr('完整 Google 服务扩展包已就绪（重启设备后生效）', 'Full GMS package ready (restart device to apply)', this.appLang)
                : tr('尚未下载完整 Google 服务扩展包，点击右侧按钮一键下载与管理', 'Full GMS package not downloaded yet — manage or download on the right', this.appLang))
              : (this.draftGmsMode === 'microg'
                ? ((this.microgInstalled || (this.diagStatus && this.diagStatus.microgAvailable))
                  ? tr('轻量开源 microG 已就绪，无需设备认证（重启设备后生效）', 'Lightweight microG ready; no certification needed (restart required)', this.appLang)
                  : tr('尚未下载轻量 microG 扩展包，点击右侧按钮一键下载与管理', 'Lightweight microG not downloaded yet — manage or download on the right', this.appLang))
                : tr('关闭 Google 服务框架，保持最低内存与后台耗电（重启设备后生效）', 'Disable Google Services for minimum RAM and battery usage (restart required)', this.appLang)))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
              .layoutWeight(1)

            Button(tr('下载 / 管理 GMS', 'Manage GMS', this.appLang), { type: ButtonType.Capsule })
              .height(26)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_emphasize'))
              .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
              .flexShrink(0)
              .onClick(() => {
                this.onOpenFirmwareManager(this.draftGmsMode === 'microg' ? 'gms_microg' : 'gms_full');
              })
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)

        if (this.draftGmsMode === 'full') {
          Column({ space: Spacing.SM }) {
            Row({ space: Spacing.SM }) {
              Text(tr('Play 保护机制官方认证（GSF 设备 ID）', 'Play Protect Certification (GSF Device ID)', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_primary'))
                .layoutWeight(1)
              Button(tr('刷新', 'Refresh', this.appLang), { type: ButtonType.Normal })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_emphasize'))
                .backgroundColor(Color.Transparent)
                .height(26)
                .padding({ left: Spacing.SM, right: Spacing.SM })
                .onClick(() => {
                  this.refreshLightState();
                  this.refreshGsfBackups();
                  this.onToast(this.gsfAndroidId.length > 0
                    ? tr('已刷新 GSF 设备 ID', 'GSF Device ID refreshed', this.appLang)
                    : tr('尚未检测到 GSF 设备 ID', 'GSF Device ID not detected yet', this.appLang));
                })
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)

            Text(this.gsfAndroidId.length > 0
              ? this.gsfAndroidId
              : tr(
                  '尚未生成（开启 GMS 启动设备联网约 1 分钟后点击刷新，或直接导入已备份的认证 ID）',
                  'Not generated yet (boot with GMS online for ~1 min then refresh, or import a backed-up ID)',
                  this.appLang
                ))
              .fontSize(FontSize.BODY_MD)
              .fontColor(this.gsfAndroidId.length > 0
                ? $r('sys.color.font_primary')
                : $r('sys.color.font_tertiary'))
              .copyOption(CopyOptions.LocalDevice)
              .width('100%')
              .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM, bottom: Spacing.SM })
              .borderRadius(Radius.SM)
              .backgroundColor($r('sys.color.comp_background_secondary'))

            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              Button(tr('一键官方认证向导', 'Certification Wizard', this.appLang), { type: ButtonType.Normal })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_on_primary'))
                .backgroundColor($r('sys.color.brand'))
                .borderRadius(Radius.SM)
                .height(30)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .onClick(() => {
                  this.onOpenGmsRegister();
                })

              Button(tr('复制 GSF ID', 'Copy GSF ID', this.appLang), { type: ButtonType.Normal })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_primary'))
                .backgroundColor($r('sys.color.comp_background_secondary'))
                .borderRadius(Radius.SM)
                .height(30)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .enabled(this.gsfAndroidId.length > 0)
                .opacity(this.gsfAndroidId.length > 0 ? 1.0 : 0.45)
                .onClick(() => {
                  if (this.gsfAndroidId.length > 0) {
                    this.copyToHostClipboard(
                      this.gsfAndroidId,
                      tr('已复制 GSF ID，可在官方认证页粘贴注册', 'GSF ID copied. Paste it on the certification page', this.appLang)
                    );
                  }
                })

              Button(
                this.gsfBusy ? tr('处理中...', 'Processing...', this.appLang) : tr('备份认证 ID', 'Backup ID', this.appLang),
                { type: ButtonType.Normal }
              )
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_primary'))
                .backgroundColor($r('sys.color.comp_background_secondary'))
                .borderRadius(Radius.SM)
                .height(30)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .enabled(!this.gsfBusy && this.gsfAndroidId.length > 0)
                .opacity(!this.gsfBusy && this.gsfAndroidId.length > 0 ? 1.0 : 0.45)
                .onClick(() => {
                  this.exportGsfIdentity();
                })

              Button(tr('从文件导入 ID', 'Import ID from File', this.appLang), { type: ButtonType.Normal })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_primary'))
                .backgroundColor($r('sys.color.comp_background_secondary'))
                .borderRadius(Radius.SM)
                .height(30)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .enabled(!this.gsfBusy && !this.isInstanceRunning)
                .opacity(!this.gsfBusy && !this.isInstanceRunning ? 1.0 : 0.45)
                .onClick(() => {
                  this.pickAndImportGsfIdentity();
                })

              if (this.isInstanceRunning) {
                Button(tr('刷新 Play 缓存', 'Refresh Play Cache', this.appLang), { type: ButtonType.Normal })
                  .fontSize(FontSize.CAPTION)
                  .fontColor($r('sys.color.font_primary'))
                  .backgroundColor($r('sys.color.comp_background_secondary'))
                  .borderRadius(Radius.SM)
                  .height(30)
                  .padding({ left: Spacing.MD, right: Spacing.MD })
                  .onClick(() => {
                    this.onResetGmsCache();
                  })
              }
            }
            .width('100%')

            if (this.gsfBackups.length > 0) {
              Column({ space: Spacing.XS }) {
                Row({ space: Spacing.SM }) {
                  Text(tr(
                    `本地已备份的认证 ID（${this.gsfBackups.length}）`,
                    `Local Certified ID Backups (${this.gsfBackups.length})`,
                    this.appLang
                  ))
                    .fontSize(FontSize.MICRO)
                    .fontWeight(FontWeight.Medium)
                    .fontColor($r('sys.color.font_secondary'))
                    .layoutWeight(1)
                  if (this.isInstanceRunning) {
                    Text(tr('停止设备后可一键导入', 'Stop device to import', this.appLang))
                      .fontSize(FontSize.MICRO)
                      .fontColor($r('sys.color.warning'))
                  }
                }
                .width('100%')

                ForEach(this.gsfBackups, (fn: string) => {
                  Row({ space: Spacing.SM }) {
                    Text(this.formatGsfBackupLabel(fn))
                      .fontSize(FontSize.CAPTION)
                      .fontColor($r('sys.color.font_primary'))
                      .layoutWeight(1)
                      .maxLines(1)
                      .textOverflow({ overflow: TextOverflow.Ellipsis })

                    Button(tr('导入', 'Import', this.appLang), { type: ButtonType.Normal })
                      .fontSize(FontSize.MICRO)
                      .fontColor($r('sys.color.font_on_primary'))
                      .backgroundColor($r('sys.color.brand'))
                      .borderRadius(Radius.SM)
                      .height(24)
                      .padding({ left: Spacing.SM, right: Spacing.SM })
                      .enabled(!this.gsfBusy && !this.isInstanceRunning)
                      .opacity(!this.gsfBusy && !this.isInstanceRunning ? 1.0 : 0.4)
                      .onClick(() => {
                        const targetDir: string = resolveBestBackupDir(this.filesDir, this.backupDir);
                        this.importGsfIdentityFromPath(`${targetDir}/${fn}`, false);
                      })

                    Button(tr('删除', 'Delete', this.appLang), { type: ButtonType.Normal })
                      .fontSize(FontSize.MICRO)
                      .fontColor($r('sys.color.warning'))
                      .backgroundColor($r('sys.color.comp_background_secondary'))
                      .borderRadius(Radius.SM)
                      .height(24)
                      .padding({ left: Spacing.SM, right: Spacing.SM })
                      .enabled(!this.gsfBusy)
                      .onClick(() => {
                        this.deleteGsfBackupFile(fn);
                      })
                  }
                  .width('100%')
                  .padding({ left: Spacing.SM, right: Spacing.SM, top: Spacing.XS, bottom: Spacing.XS })
                  .borderRadius(Radius.SM)
                  .backgroundColor($r('sys.color.comp_background_secondary'))
                  .alignItems(VerticalAlign.Center)
                }, (fn: string) => `gsf_bak_${fn}_${this.appLang}`)
              }
              .width('100%')
              .padding({ top: Spacing.XS })
            }

            Text(tr(
              '支持将已通过官方认证的 GSF 身份（Android ID 及配对密钥）完整备份为 .tar.gz 并在新设备或重装后一键恢复；备份仅限本人恢复自有设备，请勿多台设备并发共用同一 ID。',
              'Back up certified GSF identity (Android ID & keys) as a .tar.gz archive to restore on a new device or reinstall. Do not share the same ID across simultaneously running devices.',
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
              .lineHeight(17)
              .width('100%')
          }
          .width('100%')
          .padding(Spacing.MD)
          .borderRadius(Radius.MD)
          .backgroundColor($r('sys.color.comp_background_tertiary'))
        }
        Divider().color($r('sys.color.comp_divider')).opacity(0.35)
        SettingsToggleRow({
          title: tr('开启 ADB Root 权限', 'Enable ADB Root Access', this.appLang),
          desc: tr('允许通过 ADB 调试工具获取高级调试权限', 'Allow root-level debugging privileges over ADB', this.appLang),
          checked: this.draftEnableRoot,
          onToggle: (v: boolean) => { this.draftEnableRoot = v; }
        })
        Divider().color($r('sys.color.comp_divider')).opacity(0.35)
        SettingsToggleRow({
          title: tr('启用共享应用库（单次安装多设备共用）', 'Shared App Library (Install Once, Use Everywhere)', this.appLang),
          desc: tr('自动共享公共应用资源，每台设备仍拥有完全独立的账号与存档数据（重启生效）', 'Share installed app packages across devices while keeping each device\'s accounts and data isolated (restart required)', this.appLang),
          checked: this.draftUseSharedApps,
          onToggle: (v: boolean) => { this.draftUseSharedApps = v; }
        })
        if (isSystemFreeformWindow()) {
          Divider().color($r('sys.color.comp_divider')).opacity(0.35)
          Column({ space: Spacing.SM }) {
            Text(tr('关闭设备窗口 (×) 行为', 'Window Close (×) Action', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
            Text(tr(
              '单独配置点击该设备窗口右上角「×」时的默认动作，保存后实时生效',
              'Choose what happens when closing this device window; takes effect immediately after saving',
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              SettingsOptionPill({
                label: tr('关闭窗口保留设备运行', 'Close window, keep running', this.appLang),
                active: this.draftCloseAction === 'background',
                onTap: () => { this.animateOption(() => { this.draftCloseAction = 'background'; }); }
              })
              SettingsOptionPill({
                label: tr('关闭窗口并停止设备', 'Close window & stop device', this.appLang),
                active: this.draftCloseAction === 'stop',
                onTap: () => { this.animateOption(() => { this.draftCloseAction = 'stop'; }); }
              })
              SettingsOptionPill({
                label: tr('每次关闭时询问', 'Ask every time', this.appLang),
                active: this.draftCloseAction === 'ask',
                onTap: () => { this.animateOption(() => { this.draftCloseAction = 'ask'; }); }
              })
            }
            .width('100%')
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)
        }
        Divider().color($r('sys.color.comp_divider')).opacity(0.35)
        SettingsToggleRow({
          title: tr('设备运行时防止休眠', 'Keep Screen Awake While Running', this.appLang),
          desc: tr('适合挂机下载或长时间使用场景', 'Prevent screen sleep during AFK tasks, downloads, or long sessions', this.appLang),
          checked: this.draftPreventSleep,
          onToggle: (v: boolean) => { this.draftPreventSleep = v; }
        })
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
    }
    .width('100%')
  }

  @Builder
  private diagTabBody() {
    Column({ space: Spacing.MD }) {
      Row() {
        Text(tr('设备运行状态', 'Device Runtime Status', this.appLang))
          .fontSize(FontSize.BODY_LG)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))
        Blank()
        Button(tr('刷新状态', 'Refresh', this.appLang), { type: ButtonType.Capsule })
          .height(ControlSize.BTN_SM)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .fontSize(FontSize.CAPTION)
          .fontColor($r('sys.color.font_emphasize'))
          .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
          .hoverEffect(HoverEffect.Highlight)
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
          .onClick(() => {
            this.refreshFullDiagAsync();
          })
      }
      .width('100%')

      Column({ space: Spacing.XS }) {
        SettingsDiagRow({
          label: tr('运行状态', 'Status', this.appLang),
          textVal: (this.diagStatus && this.diagStatus.running) || this.isInstanceRunning
            ? tr('运行中', 'Running', this.appLang)
            : tr('未开机', 'Stopped', this.appLang),
          compact: this.isCompact()
        })
        Divider().color($r('sys.color.comp_divider')).opacity(0.3)
        SettingsDiagRow({
          label: tr('运行模式', 'Run Mode', this.appLang),
          textVal: formatRunModeLabel(this.draftRunMode, this.appLang),
          compact: this.isCompact()
        })
        Divider().color($r('sys.color.comp_divider')).opacity(0.3)
        SettingsDiagRow({
          label: tr('图形加速', 'Graphics', this.appLang),
          textVal: formatGpuModeLabel(this.draftGpuMode, this.appLang) +
            (this.draftGpuMode === 'vulkan' ? tr('（硬件加速）', ' (Hardware)', this.appLang) : ''),
          compact: this.isCompact()
        })
        if (!isPhoneStandaloneOnlyMode(this.hostCap)) {
          Divider().color($r('sys.color.comp_divider')).opacity(0.3)
          SettingsDiagRow({
            label: tr('32 位加速', '32-bit Engine', this.appLang),
            textVal: this.formatTranslatorBadge(),
            compact: this.isCompact()
          })
        }
        Divider().color($r('sys.color.comp_divider')).opacity(0.3)
        SettingsDiagRow({
          label: tr('执行引擎', 'Execution Engine', this.appLang),
          textVal: formatExecutionModeLabel(this.draftExecutionMode, this.appLang),
          compact: this.isCompact()
        })
        Divider().color($r('sys.color.comp_divider')).opacity(0.3)
        SettingsDiagRow({
          label: tr('显示规格', 'Display', this.appLang),
          textVal: this.diagStatus && this.diagStatus.running
            ? `${this.diagStatus.width}×${this.diagStatus.height} @ ${this.diagStatus.fps}/${this.diagStatus.refreshRate}Hz`
            : `${this.draftWidth}×${this.draftHeight} · ${this.draftRefreshRate}Hz`,
          compact: this.isCompact()
        })
        Divider().color($r('sys.color.comp_divider')).opacity(0.3)
        SettingsDiagRow({
          label: tr('计算资源', 'Resources', this.appLang),
          textVal: this.diagStatus && this.diagStatus.running
            ? tr(
                `${this.draftCpuCores} 核 · CPU ${Math.round(this.diagStatus.cpuPercent)}% · 内存 ${this.diagStatus.memMb} MB / 上限 ${formatMbToGb(this.diagStatus.memLimitMb)}`,
                `${this.draftCpuCores}C · CPU ${Math.round(this.diagStatus.cpuPercent)}% · RAM ${this.diagStatus.memMb} MB / ${formatMbToGb(this.diagStatus.memLimitMb)}`,
                this.appLang
              )
            : tr(
                `${this.draftCpuCores} 核 · 内存上限 ${formatMbToGb(this.draftMemMb)}`,
                `${this.draftCpuCores} Cores · RAM Limit ${formatMbToGb(this.draftMemMb)}`,
                this.appLang
              ),
          compact: this.isCompact()
        })
        Divider().color($r('sys.color.comp_divider')).opacity(0.3)
        SettingsDiagRow({
          label: tr('系统服务', 'Services', this.appLang),
          textVal: this.diagStatus && this.diagStatus.wmAgentReady
            ? tr('已就绪', 'Ready', this.appLang)
            : (((this.diagStatus && this.diagStatus.running) || this.isInstanceRunning)
              ? tr('启动中', 'Starting', this.appLang)
              : tr('待机', 'Standby', this.appLang)),
          compact: this.isCompact()
        })
        Divider().color($r('sys.color.comp_divider')).opacity(0.3)
        SettingsDiagRow({
          label: tr('存储空间', 'Storage', this.appLang),
          textVal: this.loadingDisk && !this.diskMeasured
            ? `${tr('计算中...', 'Calculating...', this.appLang)} / ${this.draftDiskLimitGb} GB`
            : `${formatDiskSize(this.diskUsageMb, this.appLang)} / ${this.draftDiskLimitGb} GB`,
          compact: this.isCompact()
        })
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })

      // Diagnostic Log Export Card
      Column({ space: Spacing.SM }) {
        Text(tr('故障日志与诊断导出', 'Diagnostic Logs & Crash Export', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))
          .width('100%')
        Text(tr(
          '遇到系统启动失败或闪退时，可一键导出完整启动与 Android logcat 日志，或复制报错摘要。',
          'Export full boot & Android logcat logs or copy the crash summary when troubleshooting boot failures.',
          this.appLang
        ))
          .fontSize(FontSize.CAPTION)
          .fontColor($r('sys.color.font_secondary'))
          .width('100%')
        Row({ space: Spacing.SM }) {
          Button(
            this.exportingLogs
              ? tr('正在导出...', 'Exporting...', this.appLang)
              : tr('导出完整日志', 'Export Full Logs', this.appLang),
            { type: ButtonType.Capsule }
          )
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_on_primary'))
            .backgroundColor($r('sys.color.brand'))
            .enabled(!this.exportingLogs)
            .onClick((): void => {
              this.exportDiagLogsToFile();
            })

          Button(tr('复制报错摘要', 'Copy Error Summary', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_emphasize'))
            .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            .enabled(!this.exportingLogs)
            .onClick((): void => {
              this.copyDiagErrorSummary();
            })
        }
        .width('100%')
        .margin({ top: Spacing.XS })
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })
    }
    .width('100%')
  }

  private resolveInstanceLogDir(): string {
    const base: string = `${this.filesDir}/hap_logs`;
    if (this.instance && this.instance.id.length > 0 && this.instance.id !== 'inst_0') {
      const sanitized: string = this.instance.id.replace(/[^a-zA-Z0-9_-]/g, '_');
      const sub: string = `${base}/${sanitized}`;
      try {
        if (fileIo.accessSync(sub)) {
          return sub;
        }
      } catch (_e) {}
    }
    return base;
  }

  private readLogTail(filePath: string, maxBytes: number): string {
    try {
      const st: fileIo.Stat = fileIo.statSync(filePath);
      if (st.size <= 0) {
        return '(empty)';
      }
      const len: number = st.size > maxBytes ? maxBytes : st.size;
      const offset: number = st.size > maxBytes ? (st.size - maxBytes) : 0;
      const prefix: string = offset > 0 ? `... (truncated, last ${len} of ${st.size} bytes)\n` : '';
      return prefix + fileIo.readTextSync(filePath, { offset: offset, length: len });
    } catch (_e) {
      return '(not found)';
    }
  }

  private buildDiagBundleText(): string {
    const logDir: string = this.resolveInstanceLogDir();
    const instId: string = this.instance ? this.instance.id : 'unknown';
    const instName: string = this.instance ? this.instance.name : 'unknown';
    const baseImg: string = this.instance ? this.instance.baseImageId : 'unknown';
    const sections: string[] = [];
    sections.push('========================================');
    sections.push('SVBox Diagnostic Log Bundle');
    sections.push(`Timestamp: ${new Date().toISOString()}`);
    sections.push(`Instance: ${instName} (${instId}) | BaseImage: ${baseImg}`);
    sections.push(`Config: ${this.draftWidth}x${this.draftHeight}@${this.draftRefreshRate}Hz | GPU=${this.draftGpuMode} | Syscall=${this.draftSyscallMode}`);
    sections.push(`LogDir: ${logDir}`);
    sections.push('========================================\n');

    const files: string[] = ['boot.log', 'fault.log', 'logcat.txt', 'binderd.log', 'propd.log', 'wm_agent.log', 'svbox_net.log', 'netd.log'];
    const limits: number[] = [65536, 65536, 262144, 32768, 32768, 32768, 32768, 65536];
    for (let i = 0; i < files.length; i++) {
      const name: string = files[i];
      sections.push(`\n---------- ${name} ----------\n`);
      sections.push(this.readLogTail(`${logDir}/${name}`, limits[i]));
    }
    return sections.join('\n');
  }

  private async exportDiagLogsToFile(): Promise<void> {
    if (this.exportingLogs || this.filesDir.length === 0) {
      return;
    }
    this.exportingLogs = true;
    try {
      const bundleText: string = this.buildDiagBundleText();
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
      const saveOpts: picker.DocumentSaveOptions = new picker.DocumentSaveOptions();
      const instId: string = this.instance ? this.instance.id : 'inst';
      saveOpts.newFileNames = [`svbox-diag-${instId}-${Date.now()}.txt`];
      const uris: string[] = await docPicker.save(saveOpts);
      if (!uris || uris.length === 0 || !uris[0]) {
        return;
      }
      const outFile: fileIo.File = fileIo.openSync(
        uris[0],
        fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
      );
      try {
        fileIo.writeSync(outFile.fd, bundleText);
      } finally {
        try { fileIo.closeSync(outFile); } catch (_e) {}
      }
      this.onToast(tr('诊断日志已导出', 'Diagnostic logs exported', this.appLang));
    } catch (e) {
      this.onToast(tr(`导出失败: ${String(e)}`, `Export failed: ${String(e)}`, this.appLang));
    } finally {
      this.exportingLogs = false;
    }
  }

  private copyDiagErrorSummary(): void {
    if (this.filesDir.length === 0) {
      return;
    }
    try {
      const logDir: string = this.resolveInstanceLogDir();
      const bootTail: string = this.readLogTail(`${logDir}/boot.log`, 8192);
      const wmTail: string = this.readLogTail(`${logDir}/wm_agent.log`, 4096);
      const faultTail: string = this.readLogTail(`${logDir}/fault.log`, 12288);
      const logcatRaw: string = this.readLogTail(`${logDir}/logcat.txt`, 262144);
      const allLines: string[] = logcatRaw.split('\n');
      const sysServerErrors: string[] = [];
      const firstErrors: string[] = [];
      const tailErrors: string[] = [];
      let sysCtxAfter: number = 0;
      let ctxAfter: number = 0;
      for (let i: number = 0; i < allLines.length; i++) {
        const ln: string = allLines[i];
        const sysHit: boolean = ln.indexOf('FATAL EXCEPTION IN SYSTEM PROCESS') >= 0 ||
          ln.indexOf('*** WATCHDOG KILLING SYSTEM PROCESS') >= 0 ||
          ln.indexOf('System zygote died') >= 0 ||
          (ln.indexOf('Process: system_server') >= 0) ||
          (ln.indexOf('SystemServer') >= 0 && (ln.indexOf('E/') >= 0 || ln.indexOf('F/') >= 0 || ln.indexOf('FATAL') >= 0)) ||
          (ln.indexOf('Watchdog') >= 0 && (ln.indexOf('E/') >= 0 || ln.indexOf('W/') >= 0 || ln.indexOf('F/') >= 0));
        if (sysHit) {
          sysCtxAfter = 24;
        }
        if ((sysHit || sysCtxAfter > 0) && sysServerErrors.length < 60) {
          sysServerErrors.push(ln);
          if (!sysHit && sysCtxAfter > 0) {
            sysCtxAfter--;
          }
        }
        const hit: boolean = ln.indexOf('FATAL EXCEPTION') >= 0 ||
          ln.indexOf('Fatal signal') >= 0 ||
          ln.indexOf('System zygote died') >= 0 ||
          ln.indexOf('CANNOT LINK') >= 0 ||
          ln.indexOf('SIGSEGV') >= 0 ||
          ln.indexOf('SIGABRT') >= 0 ||
          ln.indexOf('SIGILL') >= 0 ||
          ln.indexOf('SIGBUS') >= 0 ||
          ln.indexOf('SIGKILL') >= 0 ||
          ln.indexOf('Abort message') >= 0 ||
          ln.indexOf('*** *** ***') >= 0 ||
          ln.indexOf('F/libc') >= 0 ||
          ln.indexOf('F/DEBUG') >= 0 ||
          ln.indexOf('E/AndroidRuntime') >= 0 ||
          ln.indexOf('E/Zygote') >= 0 ||
          (ln.indexOf('SystemServer') >= 0 && (ln.indexOf('E/') >= 0 || ln.indexOf('F/') >= 0));
        if (hit) {
          ctxAfter = 18;
        }
        if (hit || ctxAfter > 0) {
          if (firstErrors.length < 60) {
            firstErrors.push(ln);
          } else {
            tailErrors.push(ln);
            if (tailErrors.length > 50) {
              tailErrors.shift();
            }
          }
          if (!hit && ctxAfter > 0) {
            ctxAfter--;
          }
        }
      }
      const sysBlock: string = sysServerErrors.length > 0
        ? `[SYSTEM_SERVER / WATCHDOG]\n${sysServerErrors.join('\n')}\n\n`
        : '';
      const errBlock: string = sysBlock + (firstErrors.length > 0
        ? (tailErrors.length > 0
            ? `[FIRST FATAL / ROOT CAUSE]\n${firstErrors.join('\n')}\n\n[RECENT FATAL]\n${tailErrors.join('\n')}`
            : firstErrors.join('\n'))
        : '(no fatal lines found in logcat.txt)');
      const summary: string =
        `=== SVBox Error Summary (${new Date().toISOString()}) ===\n` +
        `--- boot.log ---\n${bootTail}\n` +
        `--- wm_agent.log ---\n${wmTail.length > 0 ? wmTail : '(empty)'}\n` +
        `--- fault.log ---\n${faultTail}\n` +
        `--- logcat errors ---\n${errBlock}\n`;
      const data: pasteboard.PasteData = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, summary);
      pasteboard.getSystemPasteboard().setDataSync(data);
      this.onToast(tr('已复制报错摘要到剪贴板', 'Error summary copied to clipboard', this.appLang));
    } catch (e) {
      this.onToast(tr(`复制失败: ${String(e)}`, `Copy failed: ${String(e)}`, this.appLang));
    }
  }

  @Builder
  private tabBodyRouter() {
    Column() {
      if (this.activeTab === 'perf') {
        Column() { this.perfTabBody() }.width('100%').transition(Motion.tabContentTransition())
      } else if (this.activeTab === 'display') {
        Column() { this.displayTabBody() }.width('100%').transition(Motion.tabContentTransition())
      } else if (this.activeTab === 'audio') {
        Column() { this.audioTabBody() }.width('100%').transition(Motion.tabContentTransition())
      } else if (this.activeTab === 'disk') {
        Column() { this.diskTabBody() }.width('100%').transition(Motion.tabContentTransition())
      } else if (this.activeTab === 'network') {
        Column() { this.networkTabBody() }.width('100%').transition(Motion.tabContentTransition())
      } else if (this.activeTab === 'model') {
        Column() { this.modelTabBody() }.width('100%').transition(Motion.tabContentTransition())
      } else if (this.activeTab === 'shortcuts') {
        Column() { this.shortcutsTabBody() }.width('100%').transition(Motion.tabContentTransition())
      } else if (this.activeTab === 'other') {
        Column() { this.otherTabBody() }.width('100%').transition(Motion.tabContentTransition())
      } else {
        Column() { this.diagTabBody() }.width('100%').transition(Motion.tabContentTransition())
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
  }

  build() {
    Column({ space: 0 }) {
      // Custom Top Header Bar with dynamic Reset / Save buttons (no bottom footer bar)
      Row({ space: Spacing.SM }) {
        Column({ space: 2 }) {
          Text(tr('设备设置', 'Device Settings', this.appLang))
            .fontSize(this.isCompact() ? FontSize.TITLE_MD : FontSize.TITLE_LG)
            .fontWeight(FontWeight.Bold)
            .fontColor($r('sys.color.font_primary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text(this.instance ? `${this.instance.name} (#${this.instance.index})` : '')
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)

        Row({ space: Spacing.SM }) {
          if (this.hasUnsavedChanges() || this.isModifiedFromDefault()) {
            Button(
              this.containerWidthVp > 0 && this.containerWidthVp < 380
                ? tr('默认', 'Reset', this.appLang)
                : tr('恢复默认', 'Reset Defaults', this.appLang),
              { type: ButtonType.Capsule }
            )
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.font_secondary'))
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .transition(Motion.pillPopTransition())
              .onClick(() => {
                this.resetToDefaults();
              })
          }

          if (this.hasUnsavedChanges()) {
            Button(tr('保存', 'Save', this.appLang), { type: ButtonType.Capsule })
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.LG, right: Spacing.LG })
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_on_primary'))
              .backgroundColor($r('sys.color.brand'))
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .transition(Motion.pillPopTransition())
              .onClick(() => {
                this.handleSave();
              })
          }

          if (!this.embeddedTab) {
            Button({ type: ButtonType.Circle }) {
              SymbolGlyph($r('sys.symbol.xmark'))
                .fontSize(IconSize.SM)
                .fontColor([$r('sys.color.icon_primary')])
            }
            .width(ControlSize.BTN_SM)
            .height(ControlSize.BTN_SM)
            .backgroundColor($r('sys.color.comp_background_tertiary'))
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
            .onClick(() => {
              this.onCancel();
            })
          }
        }
        .alignItems(VerticalAlign.Center)
        .flexShrink(0)
      }
      .width('100%')
      .padding({
        left: this.isCompact() ? Spacing.LG : Spacing.XXL,
        right: this.isCompact() ? Spacing.LG : Spacing.XXL,
        top: this.embeddedTab ? Spacing.MD : Spacing.LG,
        bottom: Spacing.MD
      })
      .alignItems(VerticalAlign.Center)

      Divider().color($r('sys.color.comp_divider')).opacity(0.35)

      if (this.isCompact()) {
        // Mobile / Narrow Foldable Layout: Top Horizontally Scrollable Pill Bar + Full-Width Content
        Scroll() {
          Row({ space: Spacing.SM }) {
            ForEach(
              this.mainTabs,
              (tab: SettingsNavTab, idx: number) => {
                Button({ type: ButtonType.Capsule }) {
                  Row({ space: Spacing.XS + 2 }) {
                    SymbolGlyph(tab.icon)
                      .fontSize(IconSize.SM)
                      .fontColor([
                        this.activeTab === tab.key
                          ? $r('sys.color.icon_on_primary')
                          : $r('sys.color.icon_secondary')
                      ])
                    Text(this.getTabLabel(tab.key))
                      .fontSize(FontSize.CAPTION)
                      .fontWeight(this.activeTab === tab.key ? FontWeight.Medium : FontWeight.Normal)
                      .fontColor(
                        this.activeTab === tab.key
                          ? $r('sys.color.font_on_primary')
                          : $r('sys.color.font_primary')
                      )
                      .maxLines(1)
                  }
                }
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .backgroundColor(
                  this.activeTab === tab.key
                    ? $r('sys.color.brand')
                    : $r('sys.color.comp_background_tertiary')
                )
                .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
                .onClick(() => { this.switchTab(tab.key, idx); })
              },
              (tab: SettingsNavTab): string => `${tab.key}_${this.appLang}`
            )

            Button({ type: ButtonType.Capsule }) {
              Row({ space: Spacing.XS + 2 }) {
                SymbolGlyph($r('sys.symbol.wrench_and_screwdriver'))
                  .fontSize(IconSize.SM)
                  .fontColor([
                    this.activeTab === 'diag'
                      ? $r('sys.color.icon_on_primary')
                      : $r('sys.color.icon_secondary')
                  ])
                Text(tr('诊断', 'Diagnostics', this.appLang))
                  .fontSize(FontSize.CAPTION)
                  .fontWeight(this.activeTab === 'diag' ? FontWeight.Medium : FontWeight.Normal)
                  .fontColor(
                    this.activeTab === 'diag'
                      ? $r('sys.color.font_on_primary')
                      : $r('sys.color.font_primary')
                  )
                  .maxLines(1)
              }
            }
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .backgroundColor(
              this.activeTab === 'diag'
                ? $r('sys.color.brand')
                : $r('sys.color.comp_background_tertiary')
            )
            .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
            .onClick(() => { this.switchTab('diag', -1); })
          }
          .padding({ left: Spacing.LG, right: Spacing.LG, top: Spacing.SM + 2, bottom: Spacing.SM + 2 })
        }
        .width('100%')
        .scrollable(ScrollDirection.Horizontal)
        .scrollBar(BarState.Off)

        Divider().color($r('sys.color.comp_divider')).opacity(0.3)

        Scroll() {
          Column() {
            this.tabBodyRouter()
          }
          .width('100%')
          .padding({ left: Spacing.LG, right: Spacing.LG, top: Spacing.MD, bottom: Spacing.XXL + Spacing.LG })
        }
        .width('100%')
        .layoutWeight(1)
        .align(Alignment.TopStart)
        .scrollBar(BarState.Auto)
        .scrollBarWidth(3)
        .scrollBarColor($r('sys.color.comp_divider'))
      } else {
        // Tablet / PC Split-Pane Layout (24vp left/right baseline alignment)
        Row({ space: 0 }) {
          Scroll() {
            Column({ space: 0 }) {
              Stack({ alignContent: Alignment.TopStart }) {
                if (this.activeMainTabIndex >= 0) {
                  Column()
                    .width('100%')
                    .height(NAV_ITEM_H)
                    .borderRadius(Radius.MD)
                    .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                    .translate({ y: this.activeMainTabIndex * (NAV_ITEM_H + NAV_ITEM_GAP) })
                    .animation({ duration: Motion.DUR_SHORT, curve: Motion.SPRING_SNAPPY })
                }

                Column({ space: NAV_ITEM_GAP }) {
                  ForEach(
                    this.mainTabs,
                    (tab: SettingsNavTab, idx: number) => {
                      Row({ space: Spacing.MD }) {
                        SymbolGlyph(tab.icon)
                          .fontSize(IconSize.SM)
                          .fontColor([
                            this.activeTab === tab.key
                              ? $r('sys.color.icon_emphasize')
                              : $r('sys.color.icon_secondary')
                          ])
                        Text(this.getTabLabel(tab.key))
                          .fontSize(FontSize.BODY_MD)
                          .fontWeight(this.activeTab === tab.key ? FontWeight.Medium : FontWeight.Normal)
                          .fontColor(
                            this.activeTab === tab.key
                              ? $r('sys.color.font_emphasize')
                              : $r('sys.color.font_primary')
                          )
                          .maxLines(1)
                          .textOverflow({ overflow: TextOverflow.Ellipsis })
                          .layoutWeight(1)
                      }
                      .width('100%')
                      .height(NAV_ITEM_H)
                      .padding({ left: Spacing.SM, right: Spacing.MD })
                      .borderRadius(Radius.MD)
                      .hoverEffect(HoverEffect.Highlight)
                      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.97 })
                      .onClick(() => {
                        this.switchTab(tab.key, idx);
                      })
                    },
                    (tab: SettingsNavTab): string => `${tab.key}_${this.appLang}`
                  )
                }
                .width('100%')
              }
              .width('100%')

              Divider().color($r('sys.color.comp_divider')).opacity(0.35).margin({ top: Spacing.MD, bottom: Spacing.SM })

              Row({ space: Spacing.MD }) {
                SymbolGlyph($r('sys.symbol.wrench_and_screwdriver'))
                  .fontSize(IconSize.SM)
                  .fontColor([
                    this.activeTab === 'diag'
                      ? $r('sys.color.icon_emphasize')
                      : $r('sys.color.icon_secondary')
                  ])
                Text(tr('设备诊断', 'Diagnostics', this.appLang))
                  .fontSize(FontSize.BODY_MD)
                  .fontWeight(this.activeTab === 'diag' ? FontWeight.Medium : FontWeight.Normal)
                  .fontColor(
                    this.activeTab === 'diag'
                      ? $r('sys.color.font_emphasize')
                      : $r('sys.color.font_primary')
                  )
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                  .layoutWeight(1)
              }
              .width('100%')
              .height(NAV_ITEM_H)
              .padding({ left: Spacing.SM, right: Spacing.MD })
              .borderRadius(Radius.MD)
              .backgroundColor(
                this.activeTab === 'diag'
                  ? $r('sys.color.comp_emphasize_tertiary')
                  : Color.Transparent
              )
              .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
              .hoverEffect(HoverEffect.Highlight)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.97 })
              .onClick(() => {
                this.switchTab('diag', -1);
              })
            }
            .width('100%')
            .padding({ left: Spacing.LG, right: Spacing.MD, top: Spacing.LG, bottom: Spacing.LG })
          }
          .width(172)
          .height('100%')
          .align(Alignment.TopStart)
          .scrollBar(BarState.Off)
          .border({ width: { right: 0.6 }, color: $r('sys.color.comp_divider') })

          // Right Content Area: Strictly Top-Aligned + Subtle 3vp Scrollbar + 24vp Right Baseline
          Scroll() {
            Column() {
              this.tabBodyRouter()
            }
            .width('100%')
            .padding({ left: Spacing.XL, right: Spacing.XXL, top: Spacing.LG, bottom: Spacing.XXL + Spacing.LG })
          }
          .layoutWeight(1)
          .height('100%')
          .align(Alignment.TopStart)
          .scrollBar(BarState.Auto)
          .scrollBarWidth(3)
          .scrollBarColor($r('sys.color.comp_divider'))
        }
        .width('100%')
        .layoutWeight(1)
      }
    }
    .width('100%')
    .height('100%')
    .onAreaChange((_oldVal: Area, newVal: Area) => {
      const w: number = Number(newVal.width);
      if (w > 0) {
        this.containerWidthVp = w;
      }
    })
  }
}
