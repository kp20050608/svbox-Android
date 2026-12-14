import native, { HostCapabilityInfo } from 'libentry.so';
import { autoStartupManager, common } from '@kit.AbilityKit';
import { LengthUnit } from '@kit.ArkUI';
import {
  ControlSize,
  FontSize,
  IconSize,
  Motion,
  Radius,
  Spacing
} from '../common/DesignTokens';
import {
  DeviceFormFactor,
  formatMbToGb,
  getDeviceFormFactor,
  getHostCapability,
  getMaxConcurrentSlots,
  isFoldableExpanded,
  isSystemFreeformWindow,
  supportsFreeformAppWindow,
  supportsMultiOpenWall
} from '../common/DeviceProfile';
import { getAppLang, initAppLang, normalizeLangPref, tr } from '../common/I18n';
import {
  ensurePublicDownloadAccess,
  getAppBundleName,
  PersistedMountEntry,
  pickAndPersistFolder,
  requestDesktopDirPermission,
  requestDocumentsDirPermission,
  requestDownloadDirPermission,
  requestWriteImagePermission,
  resolveBestBackupDir,
  revokePersistedFolder,
  supportsPublicDirObtain
} from '../common/UserDirHelper';
import { defaultGlobalSettings, DeviceInstance, GlobalSettings } from '../model/InstanceModel';

@Component
export struct GlobalSettingsSheet {
  initialSettings: GlobalSettings | undefined = undefined;
  filesDir: string = '';
  @Prop instances: DeviceInstance[] = [];
  @Prop runningInstanceIds: string[] = [];
  @Prop compactLayout: boolean = false;
  @Prop embeddedTab: boolean = false;
  onSave: (next: GlobalSettings) => void = (): void => {};
  onCancel: () => void = (): void => {};
  onToast: (msg: string) => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();

  @State private containerWidthVp: number = 0;

  @State private draftLanguage: string = 'auto';
  @State private autoBootDefault: boolean = false;
  @State private batchStartIntervalSec: number = 3;
  @State private windowArrangeMode: string = 'grid';
  @State private backupDir: string = '/storage/Users/currentUser/Download/svbox-backups';
  @State private sortBy: string = 'index';
  @State private viewMode: string = 'card';
  @State private fusionDeviceId: string = 'inst_0';
  @State private autoStartFusionOnLaunch: boolean = false;
  @State private bridgeNotifications: boolean = true;
  @State private wallResolutionKey: string = '960x540';
  @State private wallColumns: number = 0;
  @State private minimizeToTrayOnClose: boolean = true;
  @State private passthroughDownload: boolean = false;
  @State private passthroughDocuments: boolean = false;
  @State private passthroughDesktop: boolean = false;
  @State private autoSyncGallery: boolean = false;
  @State private enableSafBridge: boolean = true;
  @State private customMounts: PersistedMountEntry[] = [];
  @State private sysAutoStartupState: string = 'unknown';
  @State private dirStatusHint: string = '';
  @State private dirStatusIsError: boolean = false;
  @State private hostCap: HostCapabilityInfo | undefined = undefined;

  @State private savedLanguage: string = 'auto';
  @State private savedAutoBootDefault: boolean = false;
  @State private savedBatchStartIntervalSec: number = 3;
  @State private savedWindowArrangeMode: string = 'grid';
  @State private savedBackupDir: string = '/storage/Users/currentUser/Download/svbox-backups';
  @State private savedFusionDeviceId: string = 'inst_0';
  @State private savedAutoStartFusionOnLaunch: boolean = false;
  @State private savedBridgeNotifications: boolean = true;
  @State private savedWallResolutionKey: string = '960x540';
  @State private savedWallColumns: number = 0;
  @State private savedMinimizeToTrayOnClose: boolean = true;
  @State private savedPassthroughDownload: boolean = false;
  @State private savedPassthroughDocuments: boolean = false;
  @State private savedPassthroughDesktop: boolean = false;
  @State private savedAutoSyncGallery: boolean = false;
  @State private savedEnableSafBridge: boolean = true;
  @State private savedCustomMountsSig: string = '';

  private computeMountsSig(list: PersistedMountEntry[]): string {
    return list.map((m: PersistedMountEntry): string => `${m.id}:${m.hostPath}:${m.enabled ? 1 : 0}`).join('|');
  }

  aboutToAppear(): void {
    const def: GlobalSettings = defaultGlobalSettings();
    const src: GlobalSettings = this.initialSettings ?? def;
    this.draftLanguage = normalizeLangPref(src.language);
    this.autoBootDefault = src.autoBootDefault;
    this.batchStartIntervalSec = src.batchStartIntervalSec;
    this.windowArrangeMode = src.windowArrangeMode;
    this.backupDir = src.backupDir;
    this.sortBy = src.sortBy;
    this.viewMode = src.viewMode;
    this.fusionDeviceId = src.fusionDeviceId ?? '';
    this.autoStartFusionOnLaunch = src.autoStartFusionOnLaunch === true;
    this.bridgeNotifications = src.bridgeNotifications !== false;
    this.wallResolutionKey = src.wallResolutionKey && src.wallResolutionKey.length > 0 ? src.wallResolutionKey : '960x540';
    this.wallColumns = src.wallColumns ?? 0;
    this.minimizeToTrayOnClose = src.minimizeToTrayOnClose !== false;
    this.passthroughDownload = src.passthroughDownload === true;
    this.passthroughDocuments = src.passthroughDocuments === true;
    this.passthroughDesktop = src.passthroughDesktop === true;
    this.autoSyncGallery = src.autoSyncGallery === true;
    this.enableSafBridge = src.enableSafBridge !== false;
    this.customMounts = Array.isArray(src.customMounts) ? src.customMounts.slice() : [];

    this.savedLanguage = this.draftLanguage;
    this.savedAutoBootDefault = src.autoBootDefault;
    this.savedBatchStartIntervalSec = src.batchStartIntervalSec;
    this.savedWindowArrangeMode = src.windowArrangeMode;
    this.savedBackupDir = src.backupDir;
    this.savedFusionDeviceId = src.fusionDeviceId ?? '';
    this.savedAutoStartFusionOnLaunch = this.autoStartFusionOnLaunch;
    this.savedBridgeNotifications = this.bridgeNotifications;
    this.savedWallResolutionKey = this.wallResolutionKey;
    this.savedWallColumns = this.wallColumns;
    this.savedMinimizeToTrayOnClose = this.minimizeToTrayOnClose;
    this.savedPassthroughDownload = this.passthroughDownload;
    this.savedPassthroughDocuments = this.passthroughDocuments;
    this.savedPassthroughDesktop = this.passthroughDesktop;
    this.savedAutoSyncGallery = this.autoSyncGallery;
    this.savedEnableSafBridge = this.enableSafBridge;
    this.savedCustomMountsSig = this.computeMountsSig(this.customMounts);
    this.hostCap = getHostCapability(this.filesDir);
    try {
      autoStartupManager.getAutoStartupStatusForSelf().then((enabled: boolean) => {
        this.sysAutoStartupState = enabled ? 'enabled' : 'disabled';
      }).catch(() => {
        this.sysAutoStartupState = 'manual';
      });
    } catch (_e) {
      this.sysAutoStartupState = 'manual';
    }
  }

  aboutToDisappear(): void {
    if (this.draftLanguage !== this.savedLanguage) {
      initAppLang(this.savedLanguage);
    }
  }

  private getLocalizedFormLabel(): string {
    const f: DeviceFormFactor = getDeviceFormFactor();
    if (f === 'pc') {
      return tr('HarmonyOS 电脑', 'HarmonyOS PC', this.appLang);
    }
    if (f === 'tablet') {
      return isSystemFreeformWindow()
        ? tr('HarmonyOS 平板 · 自由多窗', 'HarmonyOS Tablet · Freeform', this.appLang)
        : tr('HarmonyOS 平板', 'HarmonyOS Tablet', this.appLang);
    }
    if (f === 'foldable') {
      return isFoldableExpanded()
        ? tr('HarmonyOS 折叠屏 · 展开态', 'HarmonyOS Foldable · Expanded', this.appLang)
        : tr('HarmonyOS 折叠屏', 'HarmonyOS Foldable', this.appLang);
    }
    return tr('HarmonyOS 手机', 'HarmonyOS Phone', this.appLang);
  }

  private getSysAutoStartupText(): string {
    if (this.sysAutoStartupState === 'enabled') {
      return tr('已在系统设置开启开机自启', 'Enabled in System Settings', this.appLang);
    }
    if (this.sysAutoStartupState === 'disabled') {
      return tr('未开启（可在系统设置 → 应用启动管理中开启）', 'Off (enable in System Settings → App Launch)', this.appLang);
    }
    if (this.sysAutoStartupState === 'manual') {
      return tr('可在系统设置 → 应用启动管理中配置', 'Configure in System Settings → App Launch', this.appLang);
    }
    return tr('未检测到系统开机自启', 'System auto-launch not detected', this.appLang);
  }

  private isCompact(): boolean {
    return this.compactLayout || (this.containerWidthVp > 0 && this.containerWidthVp < 560);
  }

  private isCurrentFusionRunning(): boolean {
    if (this.savedFusionDeviceId.length === 0) {
      return false;
    }
    return this.runningInstanceIds.indexOf(this.savedFusionDeviceId) >= 0;
  }

  private normalizedBackupDir(): string {
    const trimmed: string = this.backupDir.trim();
    return trimmed.length > 0 ? trimmed : '/storage/Users/currentUser/Download/svbox-backups';
  }

  private hasUnsavedChanges(): boolean {
    return this.draftLanguage !== this.savedLanguage ||
      this.autoBootDefault !== this.savedAutoBootDefault ||
      this.batchStartIntervalSec !== this.savedBatchStartIntervalSec ||
      this.windowArrangeMode !== this.savedWindowArrangeMode ||
      this.normalizedBackupDir() !== this.savedBackupDir ||
      this.fusionDeviceId !== this.savedFusionDeviceId ||
      this.autoStartFusionOnLaunch !== this.savedAutoStartFusionOnLaunch ||
      this.bridgeNotifications !== this.savedBridgeNotifications ||
      this.wallResolutionKey !== this.savedWallResolutionKey ||
      this.wallColumns !== this.savedWallColumns ||
      this.minimizeToTrayOnClose !== this.savedMinimizeToTrayOnClose ||
      this.passthroughDownload !== this.savedPassthroughDownload ||
      this.passthroughDocuments !== this.savedPassthroughDocuments ||
      this.passthroughDesktop !== this.savedPassthroughDesktop ||
      this.autoSyncGallery !== this.savedAutoSyncGallery ||
      this.enableSafBridge !== this.savedEnableSafBridge ||
      this.computeMountsSig(this.customMounts) !== this.savedCustomMountsSig;
  }

  private isModifiedFromDefault(): boolean {
    const def: GlobalSettings = defaultGlobalSettings();
    return this.draftLanguage !== normalizeLangPref(def.language) ||
      this.autoBootDefault !== def.autoBootDefault ||
      this.batchStartIntervalSec !== def.batchStartIntervalSec ||
      this.windowArrangeMode !== def.windowArrangeMode ||
      this.normalizedBackupDir() !== def.backupDir ||
      this.fusionDeviceId !== def.fusionDeviceId ||
      this.autoStartFusionOnLaunch !== def.autoStartFusionOnLaunch ||
      this.bridgeNotifications !== def.bridgeNotifications ||
      this.wallResolutionKey !== def.wallResolutionKey ||
      this.wallColumns !== def.wallColumns ||
      this.minimizeToTrayOnClose !== (def.minimizeToTrayOnClose !== false) ||
      this.passthroughDownload !== (def.passthroughDownload === true) ||
      this.passthroughDocuments !== (def.passthroughDocuments === true) ||
      this.passthroughDesktop !== (def.passthroughDesktop === true) ||
      this.autoSyncGallery !== (def.autoSyncGallery === true) ||
      this.enableSafBridge !== (def.enableSafBridge !== false) ||
      this.customMounts.length > 0;
  }

  private animateSelect(fn: () => void): void {
    try {
      this.getUIContext().animateTo({
        duration: Motion.DUR_SHORT,
        curve: Motion.SPRING_SNAPPY
      }, fn);
    } catch (_e) {
      fn();
    }
  }

  private selectLanguage(val: string): void {
    const norm: string = normalizeLangPref(val);
    this.animateSelect(() => {
      this.draftLanguage = norm;
      initAppLang(norm);
    });
  }

  private resetToDefaults(): void {
    const def: GlobalSettings = defaultGlobalSettings();
    const defLang: string = normalizeLangPref(def.language);
    this.animateSelect(() => {
      this.draftLanguage = defLang;
      initAppLang(defLang);
      this.autoBootDefault = def.autoBootDefault;
      this.batchStartIntervalSec = def.batchStartIntervalSec;
      this.windowArrangeMode = def.windowArrangeMode;
      this.backupDir = def.backupDir;
      this.autoStartFusionOnLaunch = def.autoStartFusionOnLaunch;
      this.bridgeNotifications = def.bridgeNotifications;
      this.wallResolutionKey = def.wallResolutionKey;
      this.wallColumns = def.wallColumns;
      this.minimizeToTrayOnClose = def.minimizeToTrayOnClose !== false;
      this.passthroughDownload = false;
      this.passthroughDocuments = false;
      this.passthroughDesktop = false;
      this.autoSyncGallery = false;
      this.enableSafBridge = true;
      this.customMounts = [];
      if (!this.isCurrentFusionRunning()) {
        this.fusionDeviceId = def.fusionDeviceId;
      }
      this.dirStatusHint = '';
      this.dirStatusIsError = false;
    });
    if (this.hasUnsavedChanges()) {
      this.onToast(tr('已恢复默认配置，点击顶部「保存」生效', 'Defaults restored. Tap Save to apply', this.appLang));
    } else {
      this.onToast(tr('当前已是默认配置', 'Already using default settings', this.appLang));
    }
  }

  private handleSave(): void {
    const cleanDir: string = this.normalizedBackupDir();
    const nextLang: string = normalizeLangPref(this.draftLanguage);
    const next: GlobalSettings = {
      autoBootDefault: this.autoBootDefault,
      batchStartIntervalSec: this.batchStartIntervalSec,
      windowArrangeMode: this.windowArrangeMode,
      backupDir: cleanDir,
      sortBy: this.sortBy,
      viewMode: this.viewMode,
      fusionDeviceId: this.fusionDeviceId,
      autoStartFusionOnLaunch: this.autoStartFusionOnLaunch,
      bridgeNotifications: this.bridgeNotifications,
      wallResolutionKey: this.wallResolutionKey,
      wallColumns: this.wallColumns,
      language: nextLang,
      minimizeToTrayOnClose: this.minimizeToTrayOnClose,
      passthroughDownload: this.passthroughDownload,
      passthroughDocuments: this.passthroughDocuments,
      passthroughDesktop: this.passthroughDesktop,
      autoSyncGallery: this.autoSyncGallery,
      enableSafBridge: this.enableSafBridge,
      customMounts: this.customMounts.slice(),
    };
    initAppLang(nextLang);
    this.animateSelect(() => {
      this.backupDir = cleanDir;
      this.savedLanguage = nextLang;
      this.savedAutoBootDefault = next.autoBootDefault;
      this.savedBatchStartIntervalSec = next.batchStartIntervalSec;
      this.savedWindowArrangeMode = next.windowArrangeMode;
      this.savedBackupDir = next.backupDir;
      this.savedFusionDeviceId = next.fusionDeviceId;
      this.savedAutoStartFusionOnLaunch = next.autoStartFusionOnLaunch;
      this.savedBridgeNotifications = next.bridgeNotifications;
      this.savedWallResolutionKey = next.wallResolutionKey;
      this.savedWallColumns = next.wallColumns;
      this.savedMinimizeToTrayOnClose = this.minimizeToTrayOnClose;
      this.savedPassthroughDownload = this.passthroughDownload;
      this.savedPassthroughDocuments = this.passthroughDocuments;
      this.savedPassthroughDesktop = this.passthroughDesktop;
      this.savedAutoSyncGallery = this.autoSyncGallery;
      this.savedEnableSafBridge = this.enableSafBridge;
      this.savedCustomMountsSig = this.computeMountsSig(this.customMounts);
    });
    this.onSave(next);
  }

  private handleCancel(): void {
    if (this.draftLanguage !== this.savedLanguage) {
      initAppLang(this.savedLanguage);
    }
    this.onCancel();
  }

  @Builder
  private arrangeModeCard(key: string, title: string, desc: string) {
    Column({ space: Spacing.XS }) {
      Text(title)
        .fontSize(FontSize.BODY_MD)
        .fontWeight(FontWeight.Medium)
        .fontColor(
          this.windowArrangeMode === key
            ? $r('sys.color.font_emphasize')
            : $r('sys.color.font_primary')
        )
      Text(desc)
        .fontSize(FontSize.MICRO)
        .fontColor($r('sys.color.font_tertiary'))
    }
    .width(this.isCompact() ? '100%' : undefined)
    .layoutWeight(this.isCompact() ? 0 : 1)
    .padding(Spacing.MD)
    .alignItems(HorizontalAlign.Start)
    .borderRadius(Radius.MD)
    .backgroundColor(
      this.windowArrangeMode === key
        ? $r('sys.color.comp_emphasize_tertiary')
        : $r('sys.color.background_secondary')
    )
    .border({
      width: this.windowArrangeMode === key ? 1.5 : 0.6,
      color: this.windowArrangeMode === key ? $r('sys.color.brand') : $r('sys.color.comp_divider')
    })
    .animation({ duration: Motion.DUR_SHORT, curve: Motion.SPRING_SNAPPY })
    .hoverEffect(HoverEffect.Highlight)
    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.97 })
    .onClick(() => {
      this.animateSelect(() => { this.windowArrangeMode = key; });
    })
  }

  @Builder
  private capMetricPill(label: string, val: string) {
    Column({ space: 2 }) {
      Text(label)
        .fontSize(FontSize.BADGE)
        .fontColor($r('sys.color.font_tertiary'))
      Text(val)
        .fontSize(FontSize.CAPTION)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_primary'))
    }
    .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM, bottom: Spacing.SM })
    .borderRadius(Radius.MD)
    .backgroundColor($r('sys.color.background_secondary'))
    .alignItems(HorizontalAlign.Start)
  }

  build() {
    Column({ space: 0 }) {
      // Top Header Bar with dynamic Reset / Save buttons
      Row({ space: Spacing.SM }) {
        Column({ space: 2 }) {
          Text(tr('应用设置', 'App Settings', this.appLang))
            .fontSize(this.isCompact() ? FontSize.TITLE_MD : FontSize.TITLE_LG)
            .fontWeight(FontWeight.Bold)
            .fontColor($r('sys.color.font_primary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text(`${tr('SVBox 模拟器', 'SVBox Emulator', this.appLang)} · ${this.getLocalizedFormLabel()}`)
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
              this.handleCancel();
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

      Scroll() {
        Column({ space: Spacing.MD }) {
          // 0. Language / 语言 Selector Card
          Column({ space: Spacing.SM }) {
            Row({ space: Spacing.SM }) {
              Text(tr('界面语言', 'Language', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_secondary'))
                .layoutWeight(1)
              Text(tr('即时生效', 'Live Preview', this.appLang))
                .fontSize(FontSize.BADGE)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_emphasize'))
                .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            }
            .width('100%')

            Text(tr('切换应用显示语言，点击顶部「保存」后持久化生效', 'Switch app interface language; tap Save above to persist', this.appLang))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
              .lineHeight(17)

            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              Button(tr('跟随系统', 'Follow System', this.appLang), { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontWeight(this.draftLanguage === 'auto' ? FontWeight.Medium : FontWeight.Normal)
                .fontColor(this.draftLanguage === 'auto' ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                .backgroundColor(this.draftLanguage === 'auto' ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.selectLanguage('auto');
                })

              Button('简体中文', { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontWeight(this.draftLanguage === 'zh' ? FontWeight.Medium : FontWeight.Normal)
                .fontColor(this.draftLanguage === 'zh' ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                .backgroundColor(this.draftLanguage === 'zh' ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.selectLanguage('zh');
                })

              Button('English', { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontWeight(this.draftLanguage === 'en' ? FontWeight.Medium : FontWeight.Normal)
                .fontColor(this.draftLanguage === 'en' ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                .backgroundColor(this.draftLanguage === 'en' ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                .onClick(() => {
                  this.selectLanguage('en');
                })
            }
            .width('100%')
          }
          .width('100%')
          .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
          .borderRadius(Radius.CARD)
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: 0.6, color: $r('sys.color.comp_divider') })
          .alignItems(HorizontalAlign.Start)

          // 1. Global Single Fusion Mode Binding Card (PC & Tablet only; Phone Mode is Traditional Emulator Standalone Window)
          Column({ space: Spacing.SM }) {
            Row({ space: Spacing.SM }) {
              Text(supportsFreeformAppWindow(this.hostCap)
                ? tr('融合模式绑定设备', 'Fusion Mode Device', this.appLang)
                : tr('窗口运行模式', 'Window Mode', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_secondary'))
                .layoutWeight(1)
              Text(supportsFreeformAppWindow(this.hostCap)
                ? tr('全局限 1 台', 'Max 1 Device', this.appLang)
                : tr('仅独立窗口', 'Standalone Only', this.appLang))
                .fontSize(FontSize.BADGE)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_emphasize'))
                .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            }
            .width('100%')

            if (!supportsFreeformAppWindow(this.hostCap)) {
              Text(tr(
                '当前手机模式仅支持「传统模拟器（独立窗口）」运行完整安卓桌面，自由窗口与融合多窗模式将在后续版本开放。',
                'Phone Mode currently runs in Traditional Emulator (Standalone Window) mode only. Freeform and App Fusion windows will open in a future release.',
                this.appLang
              ))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
                .lineHeight(17)
            } else {
            Text(tr(
              '融合模式允许将安卓应用作为独立原生窗口与系统融合运行，支持分屏与任务切换。其余设备将自动以传统模拟器模式运行；当前绑定的设备关机后可随时切换。',
              'Fusion Mode runs Android apps as standalone native windows with split-screen and task switching. Other devices run in Classic Emulator mode; stop the active Fusion device to reassign.',
              this.appLang
            ))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
              .lineHeight(17)

            if (this.isCurrentFusionRunning()) {
              Row({ space: Spacing.XS + 2 }) {
                SymbolGlyph($r('sys.symbol.lock'))
                  .fontSize(IconSize.XS)
                  .fontColor([$r('sys.color.alert')])
                Text(tr(
                  '当前融合模式设备正在运行中，请先停止该设备后再切换绑定对象',
                  'Fusion Mode device is currently running. Stop it before switching assignment.',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.alert'))
                  .layoutWeight(1)
              }
              .width('100%')
              .padding({ left: Spacing.SM, right: Spacing.SM, top: Spacing.XS + 2, bottom: Spacing.XS + 2 })
              .borderRadius(Radius.SM)
              .backgroundColor('#1FED6F21')
            }

            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              Button(tr('不启用（全部传统模式）', 'Disabled (All Classic Mode)', this.appLang), { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontColor(this.fusionDeviceId === '' ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                .backgroundColor(this.fusionDeviceId === '' ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
                .enabled(!this.isCurrentFusionRunning())
                .opacity(this.isCurrentFusionRunning() ? 0.5 : 1.0)
                .onClick(() => {
                  this.animateSelect(() => { this.fusionDeviceId = ''; });
                })

              ForEach(
                this.instances,
                (inst: DeviceInstance) => {
                  Button(`#${inst.index} ${inst.name}`, { type: ButtonType.Capsule })
                    .height(ControlSize.BTN_SM)
                    .padding({ left: Spacing.MD, right: Spacing.MD })
                    .fontSize(FontSize.CAPTION)
                    .fontColor(this.fusionDeviceId === inst.id ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                    .backgroundColor(this.fusionDeviceId === inst.id ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
                    .enabled(!this.isCurrentFusionRunning())
                    .opacity(this.isCurrentFusionRunning() ? 0.5 : 1.0)
                    .onClick(() => {
                      this.animateSelect(() => { this.fusionDeviceId = inst.id; });
                    })
                },
                (inst: DeviceInstance): string => `fuse_${inst.id}_${this.fusionDeviceId === inst.id ? 1 : 0}_${this.isCurrentFusionRunning() ? 1 : 0}`
              )
            }
            .width('100%')

            Divider().strokeWidth(0.5).color($r('sys.color.comp_divider'))

            Row({ space: Spacing.MD }) {
              Column({ space: Spacing.XS }) {
                Text(tr('启动应用时自动拉起融合模式', 'Auto-start Fusion Mode on App Launch', this.appLang))
                  .fontSize(FontSize.BODY_MD)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  `后台静默启动融合设备（不弹桌面）。系统开机自启：${this.getSysAutoStartupText()}`,
                  `Silently boot Fusion device in background. System auto-launch: ${this.getSysAutoStartupText()}`,
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
                  .lineHeight(16)
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)

              Toggle({ type: ToggleType.Switch, isOn: this.autoStartFusionOnLaunch })
                .selectedColor($r('sys.color.brand'))
                .onChange((v: boolean) => { this.autoStartFusionOnLaunch = v; })
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)

            Row({ space: Spacing.MD }) {
              Column({ space: Spacing.XS }) {
                Text(tr('Android 通知桥接', 'Android Notification Bridge', this.appLang))
                  .fontSize(FontSize.BODY_MD)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  '将融合模式设备内的应用消息同步到鸿蒙系统通知栏，点击通知可直达对应应用窗口',
                  'Forward notifications from the Fusion Mode device to HarmonyOS notification center; tap to jump to the app window',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
                  .lineHeight(16)
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)

              Toggle({ type: ToggleType.Switch, isOn: this.bridgeNotifications })
                .selectedColor($r('sys.color.brand'))
                .onChange((v: boolean) => { this.bridgeNotifications = v; })
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)
            }

            if (supportsMultiOpenWall(this.hostCap)) {
            Divider().strokeWidth(0.5).color($r('sys.color.comp_divider'))

            Column({ space: Spacing.XS }) {
              Text(tr('嵌入管理器（多开墙）统一分辨率与比例', 'Embedded Multi-Wall Unified Resolution', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontColor($r('sys.color.font_primary'))
              Text(tr(
                '确保所有嵌入管理器的游戏多开画面分辨率一致、等比例对齐显示',
                'Keep all embedded multi-wall screens aligned at the same resolution and aspect ratio',
                this.appLang
              ))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
              Flex({
                wrap: FlexWrap.Wrap,
                space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
              }) {
                ForEach(['960x540', '1280x720', '540x960', '720x1280'], (rk: string) => {
                  Button(
                    rk === '960x540' ? tr('960×540（横屏轻快）', '960×540 (Landscape Lite)', this.appLang) :
                      (rk === '1280x720' ? tr('1280×720（横屏高清）', '1280×720 (Landscape HD)', this.appLang) :
                        (rk === '540x960' ? tr('540×960（竖屏轻快）', '540×960 (Portrait Lite)', this.appLang) :
                          tr('720×1280（竖屏高清）', '720×1280 (Portrait HD)', this.appLang))),
                    { type: ButtonType.Capsule }
                  )
                    .height(ControlSize.BTN_SM)
                    .padding({ left: Spacing.MD, right: Spacing.MD })
                    .fontSize(FontSize.CAPTION)
                    .fontColor(this.wallResolutionKey === rk ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
                    .backgroundColor(this.wallResolutionKey === rk ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
                    .onClick(() => {
                      this.animateSelect(() => { this.wallResolutionKey = rk; });
                    })
                }, (rk: string): string => `wall_res_${rk}_${this.wallResolutionKey === rk ? 1 : 0}_${this.appLang}`)
              }
              .width('100%')
              .margin({ top: Spacing.XS })
            }
            .width('100%')
            .alignItems(HorizontalAlign.Start)
            }
          }
          .width('100%')
          .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
          .borderRadius(Radius.CARD)
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: 0.6, color: $r('sys.color.comp_divider') })
          .alignItems(HorizontalAlign.Start)

          // 2. Host Hardware Performance Capability Card (clean product copy)
          if (this.hostCap) {
            Column({ space: Spacing.SM }) {
              Row({ space: Spacing.SM }) {
                Text(tr('本机性能评估', 'Host Hardware Assessment', this.appLang))
                  .fontSize(FontSize.BODY_MD)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.font_secondary'))
                  .layoutWeight(1)
                Text(tr('本机预估性能', 'Estimated Tier', this.appLang))
                  .fontSize(FontSize.BADGE)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.confirm'))
                  .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
                  .borderRadius(Radius.BADGE)
                  .backgroundColor('#1F64BB5C')
              }
              .width('100%')

              Flex({
                wrap: FlexWrap.Wrap,
                space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
              }) {
                this.capMetricPill(
                  tr('同时运行上限', 'Max Concurrent', this.appLang),
                  tr(`${getMaxConcurrentSlots(this.hostCap)} 台`, `${getMaxConcurrentSlots(this.hostCap)} devices`, this.appLang)
                )
                this.capMetricPill(
                  tr('安全内存配额', 'Safe RAM Budget', this.appLang),
                  formatMbToGb(this.hostCap.safeMemBudgetMb)
                )
                this.capMetricPill(
                  tr('单设备核心上限', 'Max Cores / Device', this.appLang),
                  tr(`${this.hostCap.maxGuestCores} 核`, `${this.hostCap.maxGuestCores} cores`, this.appLang)
                )
                this.capMetricPill(
                  tr('原生分辨率', 'Native Resolution', this.appLang),
                  this.hostCap.allowNativeResolution
                    ? tr('已解锁', 'Unlocked', this.appLang)
                    : tr('旗舰机型专享', 'Flagship Only', this.appLang)
                )
              }
              .width('100%')

              Text(tr(
                '系统会根据当前已运行设备的内存分配动态校验剩余空间，防止同时运行多台设备时超出硬件承载上限。',
                'Memory headroom is checked dynamically against running devices to prevent exceeding host hardware limits.',
                this.appLang
              ))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
                .lineHeight(16)
            }
            .width('100%')
            .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
            .borderRadius(Radius.CARD)
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: 0.6, color: $r('sys.color.comp_divider') })
            .alignItems(HorizontalAlign.Start)
          }

          // 3. Startup & Multi-instance behavior
          Column({ space: Spacing.MD }) {
            Text(tr('启动与多开', 'Startup & Multi-Instance', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_secondary'))

            Row({ space: Spacing.MD }) {
              Column({ space: Spacing.XS }) {
                Text(tr('启动应用时自动开机默认设备', 'Auto-boot Default Device on Launch', this.appLang))
                  .fontSize(FontSize.BODY_LG)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  '关闭后仅打开设备管理面板，按需启动指定设备',
                  'When off, open the manager panel first and start devices on demand',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)

              Toggle({ type: ToggleType.Switch, isOn: this.autoBootDefault })
                .selectedColor($r('sys.color.brand'))
                .onChange((isOn: boolean) => {
                  this.animateSelect(() => { this.autoBootDefault = isOn; });
                })
            }
            .width('100%')

            Divider().color($r('sys.color.comp_divider')).opacity(0.35)

            Row({ space: Spacing.MD }) {
              Column({ space: Spacing.XS }) {
                Text(tr('批量启动间隔（秒）', 'Batch Start Interval (sec)', this.appLang))
                  .fontSize(FontSize.BODY_LG)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  '错峰启动多台设备，降低瞬间资源占用',
                  'Stagger multi-device launches to reduce peak CPU and memory spikes',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)

              Row({ space: Spacing.SM }) {
                Button({ type: ButtonType.Normal }) {
                  SymbolGlyph($r('sys.symbol.minus'))
                    .fontSize(IconSize.SM)
                    .fontColor([
                      this.batchStartIntervalSec > 1
                        ? $r('sys.color.icon_primary')
                        : $r('sys.color.icon_fourth')
                    ])
                }
                .width(ControlSize.BTN_SM)
                .height(ControlSize.BTN_SM)
                .padding(0)
                .borderRadius(Radius.SM)
                .backgroundColor($r('sys.color.comp_background_tertiary'))
                .enabled(this.batchStartIntervalSec > 1)
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
                .onClick(() => {
                  if (this.batchStartIntervalSec > 1) {
                    this.animateSelect(() => { this.batchStartIntervalSec -= 1; });
                  }
                })

                Text(`${this.batchStartIntervalSec} s`)
                  .fontSize(FontSize.BODY_MD)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.font_primary'))
                  .width(34)
                  .textAlign(TextAlign.Center)

                Button({ type: ButtonType.Normal }) {
                  SymbolGlyph($r('sys.symbol.plus'))
                    .fontSize(IconSize.SM)
                    .fontColor([
                      this.batchStartIntervalSec < 15
                        ? $r('sys.color.icon_primary')
                        : $r('sys.color.icon_fourth')
                    ])
                }
                .width(ControlSize.BTN_SM)
                .height(ControlSize.BTN_SM)
                .padding(0)
                .borderRadius(Radius.SM)
                .backgroundColor($r('sys.color.comp_background_tertiary'))
                .enabled(this.batchStartIntervalSec < 15)
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
                .onClick(() => {
                  if (this.batchStartIntervalSec < 15) {
                    this.animateSelect(() => { this.batchStartIntervalSec += 1; });
                  }
                })
              }
              .alignItems(VerticalAlign.Center)
              .flexShrink(0)
            }
            .width('100%')
          }
          .width('100%')
          .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
          .borderRadius(Radius.CARD)
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: 0.6, color: $r('sys.color.comp_divider') })
          .alignItems(HorizontalAlign.Start)

          // 4. Window Arrangement (only relevant in System Freeform mode: PC & Tablet Freeform)
          if (isSystemFreeformWindow()) {
            Column({ space: Spacing.MD }) {
              Text(tr('窗口排列方式', 'Window Arrangement', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_secondary'))

              if (this.isCompact()) {
                Column({ space: Spacing.SM }) {
                  this.arrangeModeCard(
                    'grid',
                    tr('网格平铺（并排）', 'Tile Grid (Side by Side)', this.appLang),
                    tr('按窗口宽度从左向右自动并排对齐', 'Automatically tile windows left to right', this.appLang)
                  )
                  this.arrangeModeCard(
                    'cascade',
                    tr('对角层叠排列', 'Cascade Diagonal', this.appLang),
                    tr('沿对角线错开排列，方便快速切换窗口', 'Offset windows diagonally for quick switching', this.appLang)
                  )
                }
                .width('100%')
              } else {
                Row({ space: Spacing.MD }) {
                  this.arrangeModeCard(
                    'grid',
                    tr('网格平铺（并排）', 'Tile Grid (Side by Side)', this.appLang),
                    tr('按窗口宽度从左向右自动并排对齐', 'Automatically tile windows left to right', this.appLang)
                  )
                  this.arrangeModeCard(
                    'cascade',
                    tr('对角层叠排列', 'Cascade Diagonal', this.appLang),
                    tr('沿对角线错开排列，方便快速切换窗口', 'Offset windows diagonally for quick switching', this.appLang)
                  )
                }
                .width('100%')
              }
            }
            .width('100%')
            .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
            .borderRadius(Radius.CARD)
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: 0.6, color: $r('sys.color.comp_divider') })
            .alignItems(HorizontalAlign.Start)
          }

          // 4b. PC System Tray & File Integration (Passthrough, Bridge, Gallery Sync & Custom Mounts)
          if (getDeviceFormFactor() === 'pc') {
            Column({ space: Spacing.MD }) {
              Text(tr('系统托盘', 'System Tray', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_secondary'))

              Row({ space: Spacing.MD }) {
                Column({ space: Spacing.XS }) {
                  Text(tr('关闭主窗口时最小化到系统托盘', 'Minimize to System Tray on Close', this.appLang))
                    .fontSize(FontSize.BODY_LG)
                    .fontColor($r('sys.color.font_primary'))
                  Text(tr(
                    '保留后台运行中的 Android 设备与融合窗口，可在状态栏托盘右键或点「彻底退出」结束',
                    'Keep running Android devices in the background; quit completely from the system tray',
                    this.appLang
                  ))
                    .fontSize(FontSize.MICRO)
                    .fontColor($r('sys.color.font_tertiary'))
                }
                .alignItems(HorizontalAlign.Start)
                .layoutWeight(1)

                Toggle({ type: ToggleType.Switch, isOn: this.minimizeToTrayOnClose })
                  .selectedColor($r('sys.color.brand'))
                  .onChange((isOn: boolean) => {
                    this.animateSelect(() => { this.minimizeToTrayOnClose = isOn; });
                  })
              }
              .width('100%')
            }
            .width('100%')
            .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
            .borderRadius(Radius.CARD)
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: 0.6, color: $r('sys.color.comp_divider') })
            .alignItems(HorizontalAlign.Start)
          }

          Column({ space: Spacing.MD }) {
            Text(tr('文件互通、直通与目录挂载', 'File Bridge, Passthrough & Mounts', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_secondary'))

            Row({ space: Spacing.MD }) {
              Column({ space: Spacing.XS }) {
                Text(tr('文件与图库选择器桥接 (SAF)', 'File & Photo Picker Bridge (SAF)', this.appLang))
                  .fontSize(FontSize.BODY_LG)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  'Android 应用调用系统选文件、选图或另存为时，直接拉起鸿蒙原生文件/相册选择器',
                  'Route Android system file/photo picker requests directly to HarmonyOS native pickers',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)

              Toggle({ type: ToggleType.Switch, isOn: this.enableSafBridge })
                .selectedColor($r('sys.color.brand'))
                .onChange((isOn: boolean) => {
                  this.animateSelect(() => { this.enableSafBridge = isOn; });
                })
            }
            .width('100%')

            Divider().color($r('sys.color.comp_divider')).opacity(0.35)

            Row({ space: Spacing.MD }) {
              Column({ space: Spacing.XS }) {
                Text(tr('截图与图片自动同步至鸿蒙相册', 'Auto-Sync Screenshots & Photos to Gallery', this.appLang))
                  .fontSize(FontSize.BODY_LG)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  '自动将 Android 截图与相机目录新增的图片/视频写入鸿蒙图库',
                  'Automatically save new Android screenshots and DCIM media into HarmonyOS Gallery',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)

              Toggle({ type: ToggleType.Switch, isOn: this.autoSyncGallery })
                .selectedColor($r('sys.color.brand'))
                .onChange(async (isOn: boolean) => {
                  if (isOn) {
                    const ctx: common.UIAbilityContext | undefined = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
                    if (ctx) {
                      await requestWriteImagePermission(ctx);
                    }
                  }
                  this.animateSelect(() => { this.autoSyncGallery = isOn; });
                })
            }
            .width('100%')

            if (supportsPublicDirObtain()) {
              Divider().color($r('sys.color.comp_divider')).opacity(0.35)

              Row({ space: Spacing.MD }) {
                Column({ space: Spacing.XS }) {
                  Text(tr('直通鸿蒙「下载」文件夹', 'Passthrough HarmonyOS Download Folder', this.appLang))
                    .fontSize(FontSize.BODY_LG)
                    .fontColor($r('sys.color.font_primary'))
                  Text('/sdcard/Download/HarmonyDownload')
                    .fontSize(FontSize.MICRO)
                    .fontColor($r('sys.color.font_tertiary'))
                }
                .alignItems(HorizontalAlign.Start)
                .layoutWeight(1)

                Toggle({ type: ToggleType.Switch, isOn: this.passthroughDownload })
                  .selectedColor($r('sys.color.brand'))
                  .onChange(async (isOn: boolean) => {
                    if (isOn) {
                      const ctx: common.UIAbilityContext | undefined = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
                      if (ctx) await requestDownloadDirPermission(ctx);
                    }
                    this.animateSelect(() => { this.passthroughDownload = isOn; });
                  })
              }
              .width('100%')

              Row({ space: Spacing.MD }) {
                Column({ space: Spacing.XS }) {
                  Text(tr('直通鸿蒙「文档」文件夹', 'Passthrough HarmonyOS Documents Folder', this.appLang))
                    .fontSize(FontSize.BODY_LG)
                    .fontColor($r('sys.color.font_primary'))
                  Text('/sdcard/Documents/HarmonyDocuments')
                    .fontSize(FontSize.MICRO)
                    .fontColor($r('sys.color.font_tertiary'))
                }
                .alignItems(HorizontalAlign.Start)
                .layoutWeight(1)

                Toggle({ type: ToggleType.Switch, isOn: this.passthroughDocuments })
                  .selectedColor($r('sys.color.brand'))
                  .onChange(async (isOn: boolean) => {
                    if (isOn) {
                      const ctx: common.UIAbilityContext | undefined = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
                      if (ctx) await requestDocumentsDirPermission(ctx);
                    }
                    this.animateSelect(() => { this.passthroughDocuments = isOn; });
                  })
              }
              .width('100%')

              Row({ space: Spacing.MD }) {
                Column({ space: Spacing.XS }) {
                  Text(tr('直通鸿蒙「桌面」文件夹', 'Passthrough HarmonyOS Desktop Folder', this.appLang))
                    .fontSize(FontSize.BODY_LG)
                    .fontColor($r('sys.color.font_primary'))
                  Text('/sdcard/HarmonyDesktop')
                    .fontSize(FontSize.MICRO)
                    .fontColor($r('sys.color.font_tertiary'))
                }
                .alignItems(HorizontalAlign.Start)
                .layoutWeight(1)

                Toggle({ type: ToggleType.Switch, isOn: this.passthroughDesktop })
                  .selectedColor($r('sys.color.brand'))
                  .onChange(async (isOn: boolean) => {
                    if (isOn) {
                      const ctx: common.UIAbilityContext | undefined = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
                      if (ctx) await requestDesktopDirPermission(ctx);
                    }
                    this.animateSelect(() => { this.passthroughDesktop = isOn; });
                  })
              }
              .width('100%')
            }

            Divider().color($r('sys.color.comp_divider')).opacity(0.35)

            Row({ space: Spacing.MD }) {
              Column({ space: Spacing.XS }) {
                Text(tr('自定义持久化目录挂载', 'Custom Persisted Folder Mounts', this.appLang))
                  .fontSize(FontSize.BODY_LG)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  '选取鸿蒙任意文件夹挂载至 /sdcard/HarmonyMounts/<目录名>（重启应用自动保持授权）',
                  'Mount any HarmonyOS folder into /sdcard/HarmonyMounts/<name> (persists across restarts)',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)

              Button(tr('+ 添加目录', '+ Add Folder', this.appLang), { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_emphasize'))
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
                .onClick(async () => {
                  const ctx: common.UIAbilityContext | undefined = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
                  if (!ctx) return;
                  const entry: PersistedMountEntry | undefined = await pickAndPersistFolder(ctx);
                  if (!entry) return;
                  const dup: boolean = this.customMounts.some((m: PersistedMountEntry): boolean => m.hostPath === entry.hostPath);
                  if (dup) {
                    this.onToast(tr('该目录已在挂载列表中', 'Folder is already mounted', this.appLang));
                    return;
                  }
                  this.customMounts = this.customMounts.concat([entry]);
                  this.onToast(tr(`已添加挂载：${entry.name}（保存并重启设备生效）`, `Added mount: ${entry.name} (save & restart device to apply)`, this.appLang));
                })
            }
            .width('100%')

            if (this.customMounts.length > 0) {
              Column({ space: Spacing.XS }) {
                ForEach(
                  this.customMounts,
                  (mnt: PersistedMountEntry) => {
                    Row({ space: Spacing.SM }) {
                      Column({ space: 2 }) {
                        Text(`${mnt.name}  →  /sdcard/HarmonyMounts/${mnt.guestSubdir}`)
                          .fontSize(FontSize.CAPTION)
                          .fontWeight(FontWeight.Medium)
                          .fontColor($r('sys.color.font_primary'))
                          .maxLines(1)
                          .textOverflow({ overflow: TextOverflow.Ellipsis })
                        Text(mnt.hostPath)
                          .fontSize(FontSize.MICRO)
                          .fontColor($r('sys.color.font_tertiary'))
                          .maxLines(1)
                          .textOverflow({ overflow: TextOverflow.Ellipsis })
                      }
                      .layoutWeight(1)
                      .alignItems(HorizontalAlign.Start)

                      Button(tr('移除', 'Remove', this.appLang), { type: ButtonType.Capsule })
                        .height(26)
                        .padding({ left: Spacing.SM, right: Spacing.SM })
                        .fontSize(FontSize.MICRO)
                        .fontColor($r('sys.color.warning'))
                        .backgroundColor($r('sys.color.comp_background_tertiary'))
                        .onClick(() => {
                          revokePersistedFolder(mnt.uri).catch(() => {});
                          this.customMounts = this.customMounts.filter((x: PersistedMountEntry): boolean => x.id !== mnt.id);
                        })
                    }
                    .width('100%')
                    .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM, bottom: Spacing.SM })
                    .borderRadius(Radius.MD)
                    .backgroundColor($r('sys.color.background_secondary'))
                    .alignItems(VerticalAlign.Center)
                  },
                  (mnt: PersistedMountEntry): string => mnt.id
                )
              }
              .width('100%')
            }

            Text(tr(
              '提示：直通与自定义挂载目录的变更在保存并重启对应 Android 设备后生效。',
              'Note: Passthrough and custom folder mount changes take effect after saving and restarting the device.',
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

          // 5. Backup Directory
          Column({ space: Spacing.MD }) {
            Text(tr('数据与备份目录', 'Data & Backup Directory', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_secondary'))

            if (this.isCompact()) {
              Column({ space: Spacing.SM }) {
                TextInput({ text: this.backupDir })
                  .width('100%')
                  .height(ControlSize.INPUT_H)
                  .fontSize(FontSize.CAPTION)
                  .fontColor($r('sys.color.font_primary'))
                  .backgroundColor($r('sys.color.background_secondary'))
                  .borderRadius(Radius.MD)
                  .onChange((val: string) => {
                    this.backupDir = val;
                  })

                Row() {
                  if (this.dirStatusHint.length > 0) {
                    Text(this.dirStatusHint)
                      .fontSize(FontSize.MICRO)
                      .fontColor(this.dirStatusIsError ? $r('sys.color.warning') : $r('sys.color.confirm'))
                      .layoutWeight(1)
                      .transition(Motion.pillPopTransition())
                  } else {
                    Blank()
                  }
                  Button(tr('检查目录', 'Check Directory', this.appLang), { type: ButtonType.Capsule })
                    .height(ControlSize.BTN_SM)
                    .padding({ left: Spacing.LG, right: Spacing.LG })
                    .fontSize(FontSize.CAPTION)
                    .fontColor($r('sys.color.font_primary'))
                    .backgroundColor($r('sys.color.comp_background_tertiary'))
                    .hoverEffect(HoverEffect.Highlight)
                    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
                    .onClick(() => {
                      const ok: boolean = native.ensureDir(this.normalizedBackupDir());
                      this.dirStatusIsError = !ok;
                      this.dirStatusHint = ok
                        ? tr('目录已就绪', 'Directory is ready', this.appLang)
                        : tr('无法创建目录，请检查路径权限', 'Unable to create directory; please check path permissions', this.appLang);
                    })
                }
                .width('100%')
                .alignItems(VerticalAlign.Center)
              }
              .width('100%')
            } else {
              Row({ space: Spacing.SM }) {
                TextInput({ text: this.backupDir })
                  .layoutWeight(1)
                  .height(ControlSize.INPUT_H)
                  .fontSize(FontSize.CAPTION)
                  .fontColor($r('sys.color.font_primary'))
                  .backgroundColor($r('sys.color.background_secondary'))
                  .borderRadius(Radius.MD)
                  .onChange((val: string) => {
                    this.backupDir = val;
                  })
                Button(tr('检查目录', 'Check Directory', this.appLang), { type: ButtonType.Capsule })
                  .height(ControlSize.INPUT_H)
                  .padding({ left: Spacing.LG, right: Spacing.LG })
                  .fontSize(FontSize.CAPTION)
                  .fontColor($r('sys.color.font_primary'))
                  .backgroundColor($r('sys.color.comp_background_tertiary'))
                  .hoverEffect(HoverEffect.Highlight)
                  .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
                  .onClick(() => {
                    const ok: boolean = native.ensureDir(this.normalizedBackupDir());
                    this.dirStatusIsError = !ok;
                    this.dirStatusHint = ok
                      ? tr('目录已就绪', 'Directory is ready', this.appLang)
                      : tr('无法创建目录，请检查路径权限', 'Unable to create directory; please check path permissions', this.appLang);
                  })
              }
              .width('100%')

              if (this.dirStatusHint.length > 0) {
                Text(this.dirStatusHint)
                  .fontSize(FontSize.MICRO)
                  .fontColor(this.dirStatusIsError ? $r('sys.color.warning') : $r('sys.color.confirm'))
                  .transition(Motion.pillPopTransition())
              }
            }

            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              Button(tr('授权下载目录', 'Authorize Download Folder', this.appLang), { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_emphasize'))
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
                .onClick(async () => {
                  const ctx: common.UIAbilityContext | undefined = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
                  if (!ctx) return;
                  const dlBase: string = await ensurePublicDownloadAccess(ctx);
                  if (dlBase.length > 0) {
                    const target: string = dlBase.endsWith(getAppBundleName())
                      ? `${dlBase}/backups`
                      : `${dlBase}/svbox-backups`;
                    native.ensureDir(target);
                    this.backupDir = target;
                    this.dirStatusIsError = false;
                    this.dirStatusHint = tr('已授权公共下载目录', 'Public Download folder authorized', this.appLang);
                  } else {
                    const fallback: string = resolveBestBackupDir(this.filesDir, '');
                    this.backupDir = fallback;
                    this.dirStatusIsError = false;
                    this.dirStatusHint = tr('已切换至应用安全目录', 'Switched to app sandbox directory', this.appLang);
                  }
                })

              Button(tr('使用应用沙盒目录', 'Use App Sandbox', this.appLang), { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_primary'))
                .backgroundColor($r('sys.color.comp_background_tertiary'))
                .hoverEffect(HoverEffect.Highlight)
                .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.96 })
                .onClick(() => {
                  const sb: string = this.filesDir.length > 0 ? `${this.filesDir}/backups` : '/data/storage/el2/base/haps/entry/files/backups';
                  native.ensureDir(sb);
                  this.backupDir = sb;
                  this.dirStatusIsError = false;
                  this.dirStatusHint = tr('已切换至应用沙盒目录', 'Switched to app sandbox directory', this.appLang);
                })
            }
            .width('100%')
          }
          .width('100%')
          .padding(this.isCompact() ? Spacing.MD : Spacing.LG)
          .borderRadius(Radius.CARD)
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: 0.6, color: $r('sys.color.comp_divider') })
          .alignItems(HorizontalAlign.Start)
        }
        .width('100%')
        .padding({
          left: this.isCompact() ? Spacing.LG : Spacing.XXL,
          right: this.isCompact() ? Spacing.LG : Spacing.XXL,
          top: Spacing.MD,
          bottom: Spacing.XXL + Spacing.MD
        })
      }
      .width('100%')
      .layoutWeight(1)
      .align(Alignment.TopStart)
      .scrollBar(BarState.Auto)
      .scrollBarWidth(3)
      .scrollBarColor($r('sys.color.comp_divider'))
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
