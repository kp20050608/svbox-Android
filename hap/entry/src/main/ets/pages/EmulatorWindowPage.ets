import { common, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { window } from '@kit.ArkUI';
import native, { RuntimeStatus } from 'libentry.so';
import {
  AndroidAppItem,
  findPresetByKey,
  ResolutionPresetItem
} from '../common/AppWindowPrefs';
import {
  ControlSize,
  FontSize,
  IconSize,
  Motion,
  Radius,
  Spacing
} from '../common/DesignTokens';
import {
  CtrlVKeyTracker,
  pasteFromCtrlV,
  pasteHostClipboardToAndroid,
  pollSharedWmEvents
} from '../common/InputBridgeHelper';
import { hostImeManager } from '../common/HostImeController';
import {
  getDeviceFormFactor,
  isPcDevice,
  isPhoneStandaloneOnlyMode,
  isWcmNativeTestAvailable,
  isTabletDevice,
  supportsFreeformAppWindow,
  supportsMultiOpenWall,
  supportsPcKeymap
} from '../common/DeviceProfile';
import {
  applyKeymapToNative,
  KeymapProfile,
  keymapStore
} from '../common/KeymapStore';
import {
  KeymapEditorOverlay,
  KeymapHintLayer,
  MacroAutomationOverlay
} from '../components/KeymapOverlay';
import { BenchmarkSheet } from '../components/BenchmarkDialog';
import { getSlotWindow, snapWindowToStageAspect, WindowSnapResult } from '../common/WindowHelper';
import { daemonClient, DaemonRuntimeStatus, daemonXComponentId } from '../common/DaemonClient';
import { DeviceInstance, instanceManager, normalizeExecutionMode } from '../model/InstanceModel';
import { getAppLang, localizeRuntimeStatus, tr } from '../common/I18n';
import { getAppBundleName, importMultipleFilesToDir, pickPhotosToDir } from '../common/UserDirHelper';

const TAG: string = 'SvboxEmuPage';

interface PopOutReply {
  ok?: boolean;
  taskId?: number;
  packageName?: string;
  component?: string;
  label?: string;
  error?: string;
}

interface RotationReply {
  ok?: boolean;
  rotation?: number;
}

interface PeerRunningEntry {
  instanceId: string;
  running: boolean;
  name: string;
  resKey: string;
}

interface RawRunningEntry {
  instanceId?: string;
  running?: boolean;
}

@Entry({ useSharedStorage: true })
@Component
struct EmulatorWindowPage {
  @LocalStorageProp('sandboxTempDir') sandboxTempDir: string = '';
  @LocalStorageProp('sandboxFilesDir') sandboxFilesDir: string = '';
  @LocalStorageProp('decorRightAvoidVp') decorRightAvoidVp: number = 124;
  @LocalStorageProp('safeTopVp') safeTopVp: number = 0;
  @LocalStorageProp('safeBottomVp') safeBottomVp: number = 0;
  @LocalStorageProp('emuWinStatus') emuWinStatus: number = 0;
  @LocalStorageProp('winPxW') @Watch('onWinPxChanged') winPxW: number = 0;
  @LocalStorageProp('winPxH') @Watch('onWinPxChanged') winPxH: number = 0;
  @LocalStorageProp('emuInstanceName') emuInstanceName: string = '';
  @LocalStorageProp('emuInstanceId') emuInstanceId: string = 'inst_0';
  @LocalStorageProp('emuEmbedded') emuEmbedded: boolean = false;
  @LocalStorageProp('hostLandscape') @Watch('onHostOrientationChanged') hostLandscape: boolean = true;
  @StorageProp('hostImeAttachedSlot') hostImeAttachedSlot: number = -1;
  @StorageProp('appLang') appLang: string = getAppLang();

  @State private running: boolean = false;
  @State private paused: boolean = false;
  @State private wmAgentReady: boolean = false;
  @State private frames: number = 0;
  @State private dispW: number = 720;
  @State private dispH: number = 1280;
  @State private displayRotation: number = 0; // 0 = natural, 1 = rotated 90 deg CCW
  @State private fps: number = 0;
  @State private refreshRate: number = 120;
  @State private rawStatus: string = '';
  @State private startError: string = '';
  @State private immersiveFullscreen: boolean = false;
  @State private followOrientation: boolean = true;
  @State private muted: boolean = false;
  @State private peerRunning: PeerRunningEntry[] = [];
  @State private stageW: number = 380;
  @State private stageH: number = 675;
  @State private barVpW: number = 380;
  @State private keymapProfile: KeymapProfile = { pkg: '__emulator__', enabled: false, showHints: true, items: [] };
  @State private showKeymapEditor: boolean = false;
  @State private showMacroPanel: boolean = false;
  @State private showBenchmarkSheet: boolean = false;
  @State private execMode: string = 'hybrid_jit';
  @State private switchingExecMode: boolean = false;
  @State private floatBallExpanded: boolean = false;
  @State private floatBallRight: boolean = true;
  @State private floatBallYRatio: number = 0.72;
  @State private floatBallDragDx: number = 0;
  @State private floatBallDragDy: number = 0;

  private pollTimer: number = -1;
  private snapDebounceTimer: number = -1;
  private snapInFlight: boolean = false;
  private ignoreSnapUntilMs: number = 0;
  private lastSnapW: number = 0;
  private lastSnapH: number = 0;
  private rotSynced: boolean = false;
  private manualRotating: boolean = false;
  private notifiedZygoteErr: boolean = false;
  private ctrlVTracker: CtrlVKeyTracker = new CtrlVKeyTracker();
  private svboxPath: string = '';
  private androidDir: string = '';

  private showToast(msg: string): void {
    try {
      this.getUIContext().getPromptAction().showToast({ message: msg, duration: 2000 });
    } catch (_e) {
    }
  }

  private isRotated90(): boolean {
    return (this.displayRotation & 1) === 1;
  }

  private surfaceRotateAngle(): number {
    const r: number = this.displayRotation & 3;
    if (r === 1) return -90;
    if (r === 2) return 180;
    if (r === 3) return 90;
    return 0;
  }

  private visualW(): number {
    return this.isRotated90() ? this.dispH : this.dispW;
  }

  private visualH(): number {
    return this.isRotated90() ? this.dispW : this.dispH;
  }

  private stageBottomPad(): number {
    return (this.isFreeformWindow() || this.emuEmbedded) ? 0 : this.safeBottomVp;
  }

  private computeFitWidth(): number {
    const padW: number = Math.max(120, this.stageW);
    const padH: number = Math.max(120, this.stageH - this.stageBottomPad());
    const aspect: number = this.visualW() / Math.max(1, this.visualH());
    const stageAspect: number = padW / padH;
    if (Math.abs(stageAspect - aspect) / aspect < 0.015) {
      return padW;
    }
    if (stageAspect > aspect) {
      return padH * aspect;
    }
    return padW;
  }

  private computeFitHeight(): number {
    const padW: number = Math.max(120, this.stageW);
    const padH: number = Math.max(120, this.stageH - this.stageBottomPad());
    const aspect: number = this.visualW() / Math.max(1, this.visualH());
    const stageAspect: number = padW / padH;
    if (Math.abs(stageAspect - aspect) / aspect < 0.015) {
      return padH;
    }
    if (stageAspect > aspect) {
      return padH;
    }
    return padW / aspect;
  }

  // Unrotated XComponent dimensions (when rotated -90 deg, width/height swap visually to fitW x fitH)
  private surfaceBoxW(): number {
    return this.isRotated90() ? this.computeFitHeight() : this.computeFitWidth();
  }

  private surfaceBoxH(): number {
    return this.isRotated90() ? this.computeFitWidth() : this.computeFitHeight();
  }

  private isFreeformWindow(): boolean {
    if (this.emuEmbedded) return false;
    if (isPcDevice()) return true;
    return this.emuWinStatus === window.WindowStatusType.FLOATING ||
      this.emuWinStatus === window.WindowStatusType.MAXIMIZE;
  }

  private isPhoneFloatingMode(): boolean {
    return getDeviceFormFactor() === 'phone' && !this.emuEmbedded;
  }

  private floatBallLeftPx(): number {
    const margin: number = 10;
    const ballSz: number = 42;
    const base: number = this.floatBallRight
      ? Math.max(margin, this.stageW - ballSz - margin)
      : margin;
    return Math.max(margin, Math.min(Math.max(margin, this.stageW - ballSz - margin), base + this.floatBallDragDx));
  }

  private floatBallTopPx(): number {
    const minY: number = Math.max(24, this.safeTopVp + 16);
    const maxY: number = Math.max(minY + 40, this.stageH - 88);
    const base: number = minY + (maxY - minY) * this.floatBallYRatio;
    return Math.max(minY, Math.min(maxY, base + this.floatBallDragDy));
  }

  @Builder
  private benchmarkSheetBuilder() {
    BenchmarkSheet({
      instance: instanceManager.getById(this.getFilesDir(), this.targetId()),
      compactLayout: true,
      onClose: (): void => { this.showBenchmarkSheet = false; },
      onToast: (msg: string): void => { this.showToast(msg); }
    })
  }

  @Builder
  private phoneFloatingBallOverlay() {
    if (this.floatBallExpanded) {
      Column({ space: Spacing.SM }) {
        Row({ space: Spacing.SM }) {
          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.chevron_left')).fontSize(IconSize.SM).fontColor(['#FFFFFF'])
          }
          .width(38).height(38).backgroundColor('#33FFFFFF')
          .onClick(() => { native.daemonSendNavKey(this.targetId(), 'back', 0); this.floatBallExpanded = false; })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.house')).fontSize(IconSize.SM).fontColor(['#FFFFFF'])
          }
          .width(38).height(38).backgroundColor('#33FFFFFF')
          .onClick(() => { native.daemonSendNavKey(this.targetId(), 'home', 0); this.floatBallExpanded = false; })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.rectangle_on_rectangle')).fontSize(IconSize.SM).fontColor(['#FFFFFF'])
          }
          .width(38).height(38).backgroundColor('#33FFFFFF')
          .onClick(() => { native.daemonSendNavKey(this.targetId(), 'recents', 0); this.floatBallExpanded = false; })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.xmark')).fontSize(IconSize.XS).fontColor(['#FFFFFF'])
          }
          .width(34).height(34).backgroundColor('#4DE84026')
          .onClick(() => { this.floatBallExpanded = false; })
        }

        Row({ space: Spacing.SM }) {
          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.screen_rotation')).fontSize(IconSize.SM).fontColor(['#FFFFFF'])
          }
          .width(38).height(38).backgroundColor('#33FFFFFF')
          .onClick(() => { this.handleToggleRotation(); this.floatBallExpanded = false; })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.keyboard')).fontSize(IconSize.SM).fontColor(['#FFFFFF'])
          }
          .width(38).height(38).backgroundColor('#33FFFFFF')
          .onClick(() => { this.handleToggleHostIme(); this.floatBallExpanded = false; })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.bolt_fill')).fontSize(IconSize.SM).fontColor(['#FFD666'])
          }
          .width(38).height(38).backgroundColor('#33FFFFFF')
          .onClick(() => { this.floatBallExpanded = false; this.showBenchmarkSheet = true; })

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.power')).fontSize(IconSize.SM).fontColor(['#FF857A'])
          }
          .width(38).height(38).backgroundColor('#33FFFFFF')
          .onClick(() => { this.floatBallExpanded = false; this.closeWindowKeepDaemon(); })
        }

        if (isPhoneStandaloneOnlyMode()) {
          Button({ type: ButtonType.Capsule }) {
            Text(this.execMode === 'native_wcm'
              ? tr('当前：原生直通 (WCM) · 点此切模式', 'Native WCM · Tap to Switch', this.appLang)
              : (this.execMode === 'no_accel'
                ? tr('当前：无加速 · 点此切模式', 'No-Accel · Tap to Switch', this.appLang)
                : tr('当前：FORT 加速 · 点此切模式', 'FORT On · Tap to Switch', this.appLang)))
              .fontSize(FontSize.BADGE)
              .fontWeight(FontWeight.Medium)
              .fontColor('#FFFFFF')
          }
          .height(30)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .backgroundColor(this.execMode === 'native_wcm'
            ? '#CC1F9D55'
            : (this.execMode === 'no_accel' ? '#CCED6F21' : '#CC0A59F7'))
          .enabled(!this.switchingExecMode)
          .onClick(() => {
            this.floatBallExpanded = false;
            this.handleToggleNoAccelMode();
          })
        }
      }
      .padding(Spacing.MD)
      .borderRadius(Radius.CARD)
      .backgroundColor('#D9161A24')
      .border({ width: 0.8, color: '#40FFFFFF' })
      .shadow(ShadowStyle.OUTER_DEFAULT_MD)
      .position({
        x: this.floatBallRight ? Math.max(10, this.stageW - 208) : 10,
        y: Math.max(this.safeTopVp + 16, Math.min(this.stageH - 130, this.floatBallTopPx() - 28))
      })
      .transition(Motion.pillPopTransition())
    } else {
      Stack({ alignContent: Alignment.Center }) {
        Column()
          .width(42)
          .height(42)
          .borderRadius(21)
          .backgroundColor('#B3181C26')
          .border({ width: 1, color: '#55FFFFFF' })
          .shadow(ShadowStyle.OUTER_DEFAULT_SM)
        SymbolGlyph($r('sys.symbol.slider_horizontal_2'))
          .fontSize(IconSize.SM)
          .fontColor(['#FFFFFF'])
      }
      .width(42)
      .height(42)
      .position({ x: this.floatBallLeftPx(), y: this.floatBallTopPx() })
      .onClick(() => {
        this.floatBallExpanded = true;
      })
      .gesture(
        PanGesture({ distance: 4 })
          .onActionUpdate((ev: GestureEvent) => {
            this.floatBallDragDx = ev.offsetX;
            this.floatBallDragDy = ev.offsetY;
          })
          .onActionEnd(() => {
            const finalX: number = this.floatBallLeftPx() + 21;
            const finalY: number = this.floatBallTopPx();
            const minY: number = Math.max(24, this.safeTopVp + 16);
            const maxY: number = Math.max(minY + 40, this.stageH - 88);
            this.floatBallRight = finalX >= this.stageW * 0.5;
            this.floatBallYRatio = Math.max(0, Math.min(1, (finalY - minY) / Math.max(1, maxY - minY)));
            this.floatBallDragDx = 0;
            this.floatBallDragDy = 0;
          })
      )
    }
  }

  private showTabletSwitcherBar(): boolean {
    return !this.emuEmbedded && isTabletDevice() && !this.isFreeformWindow();
  }

  private availBarVp(): number {
    if (this.emuEmbedded || !this.isFreeformWindow()) {
      return Math.max(0, this.barVpW - 24);
    }
    return Math.max(0, this.barVpW - Math.max(120, this.decorRightAvoidVp) - 20);
  }

  private showIconInBar(): boolean {
    return this.availBarVp() >= 156;
  }

  private showTitleInBar(): boolean {
    return this.availBarVp() >= 204;
  }

  private showRecentsInBar(): boolean {
    return this.availBarVp() >= 256;
  }

  private showImeInBar(): boolean {
    return this.availBarVp() >= 292;
  }

  private showPopOutInBar(): boolean {
    return this.availBarVp() >= 328;
  }

  private showKeymapInBar(): boolean {
    return supportsPcKeymap() && this.availBarVp() >= 364;
  }

  private showMacroInBar(): boolean {
    return supportsPcKeymap() && this.availBarVp() >= 400;
  }

  private showFpsInBar(): boolean {
    return this.availBarVp() >= 468;
  }

  private measureChromePx(): number | undefined {
    if (this.winPxH <= 0 || this.stageH <= 100) return undefined;
    try {
      const stagePxH: number = Math.round(this.getUIContext().vp2px(this.stageH));
      const diff: number = this.winPxH - stagePxH;
      if (diff > 20 && diff < 260) {
        return diff;
      }
    } catch (_e) {
    }
    return undefined;
  }

  private onWinPxChanged(): void {
    if (this.emuEmbedded || !this.isFreeformWindow() || getDeviceFormFactor() === 'phone') return;
    if (this.winPxW <= 100 || this.winPxH <= 100) return;
    if (Date.now() < this.ignoreSnapUntilMs) return;
    if (Math.abs(this.winPxW - this.lastSnapW) <= 1 && Math.abs(this.winPxH - this.lastSnapH) <= 1) {
      return;
    }
    if (this.snapDebounceTimer !== -1) {
      clearTimeout(this.snapDebounceTimer);
    }
    this.snapDebounceTimer = setTimeout(() => {
      this.snapDebounceTimer = -1;
      this.runAspectSnap();
    }, 90);
  }

  private async runAspectSnap(): Promise<void> {
    if (this.emuEmbedded || !this.isFreeformWindow() || this.snapInFlight || getDeviceFormFactor() === 'phone') return;
    const win: window.Window | undefined = getSlotWindow(0);
    if (!win) return;
    this.snapInFlight = true;
    try {
      const res: WindowSnapResult = await snapWindowToStageAspect(
        win,
        this.visualW(),
        this.visualH(),
        ControlSize.EMU_BAR_H,
        this.measureChromePx()
      );
      if (res.width > 0 && res.height > 0) {
        this.lastSnapW = res.width;
        this.lastSnapH = res.height;
        if (res.resized) {
          this.ignoreSnapUntilMs = Date.now() + 260;
        }
      }
    } catch (_e) {
    } finally {
      this.snapInFlight = false;
    }
  }

  private async applyEmulatorAspectLock(resizeWindow: boolean): Promise<void> {
    if (this.emuEmbedded || !this.isFreeformWindow() || getDeviceFormFactor() === 'phone') return;
    const win: window.Window | undefined = getSlotWindow(0);
    if (!win) return;
    const vw: number = this.visualW();
    const vh: number = this.visualH();
    const isLand: boolean = vw > vh;
    const explicitW: number | undefined = resizeWindow ? (isLand ? 1200 : 540) : undefined;
    try {
      this.ignoreSnapUntilMs = Date.now() + 320;
      const res: WindowSnapResult = await snapWindowToStageAspect(
        win,
        vw,
        vh,
        ControlSize.EMU_BAR_H,
        this.measureChromePx(),
        explicitW
      );
      if (res.width > 0 && res.height > 0) {
        this.lastSnapW = res.width;
        this.lastSnapH = res.height;
      }
    } catch (err) {
      hilog.warn(0x0000, TAG, 'applyEmulatorAspectLock warn: %{public}s', String(err));
    }
  }

  private targetId(): string {
    return this.emuInstanceId.length > 0 ? this.emuInstanceId : 'inst_0';
  }

  private onHostOrientationChanged(): void {
    if (!this.immersiveFullscreen || !this.followOrientation || !this.wmAgentReady || this.manualRotating) {
      return;
    }
    const naturalLand: boolean = this.dispW >= this.dispH;
    const wantRot: number = (this.hostLandscape === naturalLand) ? 0 : 1;
    if ((this.displayRotation & 1) !== (wantRot & 1)) {
      native.daemonWmRpcAsync(this.targetId(), `SET_DISPLAY_ROTATION ${wantRot}`)
        .then((raw: string) => {
          try {
            const rep: RotationReply = JSON.parse(raw) as RotationReply;
            if (rep.ok) {
              this.applyGuestRotation(rep.rotation !== undefined ? (rep.rotation & 3) : wantRot, false);
            }
          } catch (_e) {
          }
        })
        .catch(() => {});
    }
  }

  private applyGuestRotation(rot: number, resizeWindow: boolean): void {
    const r: number = rot & 3;
    const prevLandscape: boolean = this.isRotated90();
    const nextLandscape: boolean = (r & 1) === 1;
    this.displayRotation = r;
    native.daemonSetDisplay0Rotation(this.targetId(), r);
    if (resizeWindow || prevLandscape !== nextLandscape) {
      this.applyEmulatorAspectLock(true);
    }
  }

  private async syncDisplayRotationFromGuest(): Promise<void> {
    if (this.rotSynced || !this.wmAgentReady) return;
    this.rotSynced = true;
    try {
      const raw: string = await native.daemonWmRpcAsync(this.targetId(), 'GET_DISPLAY_ROTATION');
      const rep: RotationReply = JSON.parse(raw) as RotationReply;
      if (rep.ok && rep.rotation !== undefined) {
        const rot: number = rep.rotation & 3;
        if (rot !== this.displayRotation) {
          this.applyGuestRotation(rot, true);
        }
      }
    } catch (_e) {
    }
  }

  private async handleToggleRotation(): Promise<void> {
    if (!this.wmAgentReady) {
      this.showToast(tr('等待 Android 14 窗口服务就绪后再旋转', 'Wait for Android 14 window service before rotating', this.appLang));
      return;
    }
    const nextRot: number = this.isRotated90() ? 0 : 1;
    this.manualRotating = true;
    try {
      const raw: string = await native.daemonWmRpcAsync(this.targetId(), `SET_DISPLAY_ROTATION ${nextRot}`);
      const rep: RotationReply = JSON.parse(raw) as RotationReply;
      if (!rep.ok) {
        this.showToast(tr('屏幕旋转失败', 'Failed to rotate screen', this.appLang));
        return;
      }
      const applied: number = rep.rotation !== undefined ? (rep.rotation & 3) : nextRot;
      this.applyGuestRotation(applied, true);
    } catch (err) {
      hilog.warn(0x0000, TAG, 'handleToggleRotation failed: %{public}s', String(err));
      this.showToast(tr('旋转失败，请重试', 'Rotation failed, please retry', this.appLang));
    } finally {
      setTimeout(() => {
        this.manualRotating = false;
      }, 250);
    }
  }

  private async handleToggleHostIme(): Promise<void> {
    if (!this.wmAgentReady) {
      this.showToast(tr('等待 Android 14 窗口服务就绪', 'Waiting for Android 14 window service', this.appLang));
      return;
    }
    const attachedNow: boolean = await hostImeManager.toggleManualAttach(0, this.targetId());
    if (attachedNow) {
      this.showToast(tr('已直接接管鸿蒙系统输入法，可直接打字', 'Shared input method enabled — ready to type', this.appLang));
    } else {
      this.showToast(tr('已释放鸿蒙输入法，恢复键鼠直通', 'Shared input method released — direct input restored', this.appLang));
    }
  }

  aboutToAppear(): void {
    const filesDir: string = this.sandboxFilesDir.length > 0
      ? this.sandboxFilesDir : '/data/storage/el2/base/haps/entry/files';
    const inst: DeviceInstance | undefined = this.emuInstanceId.length > 0
      ? instanceManager.getFreshById(filesDir, this.emuInstanceId)
      : instanceManager.getAll(filesDir)[0];
    if (inst) {
      this.dispW = inst.width;
      this.dispH = inst.height;
      this.refreshRate = inst.refreshRate;
      this.followOrientation = inst.fullscreenFollowOrientation !== false;
      this.execMode = normalizeExecutionMode(inst.executionMode);
    } else {
      const preset: ResolutionPresetItem = findPresetByKey('720x1280');
      this.dispW = preset.w;
      this.dispH = preset.h;
    }

    const id: string = this.targetId();
    if (!daemonClient.isRunning(id) && inst) {
      const tempDir: string = this.sandboxTempDir.length > 0
        ? this.sandboxTempDir : '/data/storage/el2/base/haps/entry/temp';
      this.startError = '';
      this.rawStatus = 'Booting';
      daemonClient.startForInstance(inst, tempDir, this.svboxPath, this.androidDir, 'full')
        .then((res: string) => {
          this.rawStatus = res;
        })
        .catch((e: Error) => {
          hilog.error(0x0000, TAG, 'startForInstance failed: %{public}s', String(e));
          this.startError = tr('启动设备失败，请重试', 'Failed to start device, please retry', this.appLang);
        });
    }

    try {
      native.setCtrlVHandler(0, (slot: number): void => {
        pasteFromCtrlV(slot, this.targetId());
      });
      if (daemonClient.isRunning(id)) {
        native.daemonSetDisplayVisible(id, 0, true);
        native.daemonWmRpcAsync(id, 'FOCUS_DISPLAY 0').catch(() => {});
      }
      if (supportsPcKeymap()) {
        this.keymapProfile = keymapStore.getProfile(filesDir, '__emulator__');
        native.daemonSetKeymap(id, 0, this.keymapProfile.enabled, '');
        applyKeymapToNative(0, this.keymapProfile);
      }
    } catch (_e) {
    }

    this.pollTimer = setInterval(() => {
      try {
        const cur: DaemonRuntimeStatus = daemonClient.getStatus(id, false);
        if (this.running !== cur.running) this.running = cur.running;
        if (this.paused !== cur.paused) this.paused = cur.paused;
        if (this.muted !== cur.muted) this.muted = cur.muted;
        if (this.wmAgentReady !== cur.wmAgentReady) {
          this.wmAgentReady = cur.wmAgentReady;
          if (cur.wmAgentReady) {
            this.syncDisplayRotationFromGuest();
            this.onHostOrientationChanged();
          }
        }
        if (this.fps !== cur.fps) this.fps = cur.fps;
        if (this.frames !== cur.frames) this.frames = cur.frames;
        if (this.showTabletSwitcherBar()) {
          this.refreshPeerRunningList();
        }
        if (cur.width > 0 && cur.height > 0 && (this.dispW !== cur.width || this.dispH !== cur.height)) {
          this.dispW = cur.width;
          this.dispH = cur.height;
          this.applyEmulatorAspectLock(false);
        }
        if (!this.manualRotating && cur.guestRotation !== undefined) {
          const guestRot: number = cur.guestRotation & 3;
          if (guestRot !== this.displayRotation) {
            this.applyGuestRotation(guestRot, true);
          }
        }
        if ((cur.refreshRate === 30 || cur.refreshRate === 45 || cur.refreshRate === 60 ||
             cur.refreshRate === 90 || cur.refreshRate === 120) &&
            this.refreshRate !== cur.refreshRate) {
          this.refreshRate = cur.refreshRate;
        }
        if (this.rawStatus !== cur.status && cur.status.length > 0) {
          this.rawStatus = cur.status;
          if (cur.running) {
            this.startError = '';
          }
          const low: string = cur.status.toLowerCase();
          if (low.includes('zygote') && (cur.status.includes('异常') || low.includes('exit') || low.includes('died') || low.includes('crash')) &&
              !this.notifiedZygoteErr) {
            this.notifiedZygoteErr = true;
            this.showToast(localizeRuntimeStatus(cur.status, cur.running, cur.wmAgentReady, cur.paused, this.appLang));
          }
        }
        if (!cur.running && !daemonClient.isStarting(id)) {
          this.notifiedZygoteErr = false;
        }
      } catch (_e) {
      }
    }, 250);
  }

  aboutToDisappear(): void {
    if (this.pollTimer !== -1) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
    if (this.snapDebounceTimer !== -1) {
      clearTimeout(this.snapDebounceTimer);
      this.snapDebounceTimer = -1;
    }
    try {
      this.ctrlVTracker.reset();
      native.clearCtrlVHandler(0);
      hostImeManager.setWindowActive(0, false, this.targetId());
      native.daemonSetKeymap(this.targetId(), 0, false, '');
    } catch (_e) {
    }
  }

  private dockToMultiOpenWall(): void {
    const id: string = this.targetId();
    daemonClient.addToWall(id);
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const want: Want = {
        bundleName: getAppBundleName(),
        abilityName: 'EntryAbility',
        parameters: { 'openNav': 'wall' },
      };
      ctx.startAbility(want).catch(() => {});
      ctx.terminateSelf().catch(() => {});
    } catch (_e) {
    }
  }

  private async handleSwitchExecMode(forcedMode?: string): Promise<void> {
    if (this.switchingExecMode) return;
    this.switchingExecMode = true;
    const filesDir: string = this.getFilesDir();
    const id: string = this.targetId();
    const inst: DeviceInstance | undefined = instanceManager.getFreshById(filesDir, id);
    if (!inst) {
      this.switchingExecMode = false;
      return;
    }
    const curNorm: string = normalizeExecutionMode(inst.executionMode);
    const hasWcm: boolean = isWcmNativeTestAvailable();
    let nextMode: string = 'hybrid_jit';
    if (forcedMode && forcedMode.length > 0) {
      nextMode = normalizeExecutionMode(forcedMode);
    } else if (hasWcm) {
      nextMode = curNorm === 'hybrid_jit' ? 'native_wcm'
        : (curNorm === 'native_wcm' ? 'no_accel' : 'hybrid_jit');
    } else {
      nextMode = curNorm === 'no_accel' ? 'hybrid_jit' : 'no_accel';
    }
    try {
      inst.executionMode = nextMode;
      instanceManager.updateInstance(filesDir, inst);
      native.setExecutionMode(nextMode);
      this.execMode = nextMode;
      const toastMsg: string = nextMode === 'native_wcm'
        ? tr('已切换为「原生直通 (WCM 测试)」，正在重启设备...', 'Switched to Native Direct (WCM Test), restarting...', this.appLang)
        : (nextMode === 'no_accel'
          ? tr('已切换为「无加速模式（纯解释对比）」，正在重启设备...', 'Switched to No-Accel (Interpreter), restarting...', this.appLang)
          : tr('已开启「FORT 混合加速」，正在重启设备...', 'Switched to FORT Hybrid Acceleration, restarting...', this.appLang));
      this.showToast(toastMsg);
      const tempDir: string = this.sandboxTempDir.length > 0
        ? this.sandboxTempDir : '/data/storage/el2/base/haps/entry/temp';
      this.rawStatus = 'Booting';
      this.frames = 0;
      this.wmAgentReady = false;
      await daemonClient.stopInstance(id);
      await daemonClient.startForInstance(inst, tempDir, this.svboxPath, this.androidDir, 'full');
      native.daemonSetDisplayVisible(id, 0, true);
    } catch (e) {
      hilog.warn(0x0000, TAG, 'handleSwitchExecMode err: %{public}s', String(e));
      this.showToast(tr('切换模式失败，请手动重启设备', 'Mode switch failed, please restart manually', this.appLang));
    } finally {
      this.switchingExecMode = false;
    }
  }

  private async handleToggleNoAccelMode(): Promise<void> {
    await this.handleSwitchExecMode();
  }

  private closeWindowKeepDaemon(): void {
    try {
      native.daemonSetDisplayVisible(this.targetId(), 0, false);
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      ctx.terminateSelf().catch(() => {});
    } catch (_e) {
    }
  }

  private async handlePopOutCurrentApp(): Promise<void> {
    if (!supportsFreeformAppWindow()) {
      this.showToast(tr(
        '手机模式当前仅支持传统模拟器独立窗口，自由窗口将在后续版本开放',
        'Phone Mode currently supports Traditional Emulator standalone window only; Freeform window is coming soon',
        this.appLang
      ));
      return;
    }
    if (!this.wmAgentReady) {
      this.showToast(tr('等待 Android 14 窗口服务就绪', 'Waiting for Android 14 window service', this.appLang));
      return;
    }
    const id: string = this.targetId();
    try {
      const raw: string = await native.daemonWmRpcAsync(id, 'GET_TASKS 0');
      const parsed: Record<string, Object> = JSON.parse(raw) as Record<string, Object>;
      const tasks: Object[] = (parsed['tasks'] as Object[]) ?? [];
      let targetPkg: string = '';
      let targetComp: string = '';
      let targetTid: number = -1;
      for (let i: number = 0; i < tasks.length; i++) {
        const t: Record<string, Object> = tasks[i] as Record<string, Object>;
        const p: string = String(t['packageName'] ?? '');
        if (p.length === 0 || p === 'com.android.launcher3' || p === 'com.android.systemui') continue;
        targetPkg = p;
        targetComp = String(t['component'] ?? '');
        targetTid = Number(t['taskId'] ?? -1);
        break;
      }
      if (targetPkg.length === 0 || targetTid <= 0) {
        const popRaw: string = await native.daemonWmRpcAsync(id, 'POP_OUT_EMULATOR 1');
        const pr: PopOutReply = JSON.parse(popRaw) as PopOutReply;
        if (!pr.ok) {
          this.showToast(tr('当前模拟器前台没有可拆出的应用', 'No foreground app available to pop out', this.appLang));
          return;
        }
        targetPkg = pr.packageName ?? '';
        targetComp = pr.component ?? '';
        targetTid = pr.taskId ?? -1;
      }
      if (targetPkg.length > 0) {
        const cached: AndroidAppItem[] = AppStorage.get<AndroidAppItem[]>('androidApps') ?? [];
        let label: string = targetPkg;
        for (let i: number = 0; i < cached.length; i++) {
          if (cached[i].packageName === targetPkg) {
            label = cached[i].label;
            break;
          }
        }
        const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
        const want: Want = {
          bundleName: getAppBundleName(),
          abilityName: 'AppWindowAbility',
          parameters: {
            'instanceId': id,
            'androidPkg': targetPkg,
            'androidComp': targetComp,
            'androidLabel': label,
            'moveTaskId': String(targetTid),
          },
        };
        await ctx.startAbility(want);
      }
    } catch (err) {
      hilog.warn(0x0000, TAG, 'popOut failed: %{public}s', String(err));
      this.showToast(tr('拆出应用失败，请重试', 'Failed to pop out app, please retry', this.appLang));
    }
  }

  @Builder
  private emuMoreMenuBuilder() {
    Menu() {
      if (!this.showFpsInBar()) {
        MenuItem({ content: tr(`实时帧率：${this.fps}/${this.refreshRate}Hz`, `Live FPS: ${this.fps}/${this.refreshRate}Hz`, this.appLang) })
          .enabled(false)
      }
      if (!this.showRecentsInBar()) {
        MenuItem({ content: tr('多任务视图', 'Recent Apps', this.appLang) })
          .onClick(() => { native.daemonSendNavKey(this.targetId(), 'recents', 0); })
      }
      if (!this.showImeInBar()) {
        MenuItem({
          content: this.hostImeAttachedSlot === 0
            ? tr('关闭鸿蒙共享输入法', 'Disable Shared Input Method', this.appLang)
            : tr('手动唤起鸿蒙共享输入法', 'Enable Shared Input Method', this.appLang)
        })
          .enabled(this.wmAgentReady)
          .onClick(() => { this.handleToggleHostIme(); })
      }
      MenuItem({
        content: this.isRotated90()
          ? tr('旋转回竖屏', 'Rotate to Portrait', this.appLang)
          : tr('旋转为横屏', 'Rotate to Landscape', this.appLang)
      })
        .enabled(this.wmAgentReady)
        .onClick(() => { this.handleToggleRotation(); })
      MenuItem({
        content: this.muted
          ? tr('取消静音', 'Unmute Device', this.appLang)
          : tr('静音此设备', 'Mute Device', this.appLang)
      })
        .onClick(() => {
          this.muted = !this.muted;
          native.daemonSetMuted(this.targetId(), this.muted);
        })
      if (supportsMultiOpenWall()) {
        MenuItem({ content: tr('收回管理器多开墙（不断线）', 'Dock to Multi-Wall (Keep Running)', this.appLang) })
          .onClick(() => { this.dockToMultiOpenWall(); })
      }
      MenuItem({ content: tr('关闭窗口并保持后台运行', 'Close Window & Keep Running', this.appLang) })
        .onClick(() => { this.closeWindowKeepDaemon(); })
      if (supportsFreeformAppWindow() && !this.showPopOutInBar() && !this.emuEmbedded) {
        MenuItem({ content: tr('拆出前台应用到独立窗口', 'Pop Out Foreground App', this.appLang) })
          .enabled(this.wmAgentReady)
          .onClick(() => { this.handlePopOutCurrentApp(); })
      }
      if (supportsPcKeymap()) {
        MenuItem({
          content: this.keymapProfile.enabled
            ? tr('关闭键鼠映射', 'Disable Keymap', this.appLang)
            : tr('开启键鼠映射', 'Enable Keymap', this.appLang)
        })
          .onClick(() => { this.toggleKeymapEnabled(); })
        MenuItem({ content: tr('编辑键鼠映射布局...', 'Edit Keymap Layout...', this.appLang) })
          .onClick(() => {
            this.showMacroPanel = false;
            this.showKeymapEditor = true;
          })
        MenuItem({ content: tr('自动化脚本 / 宏录制...', 'Automation / Macro...', this.appLang) })
          .onClick(() => {
            this.showKeymapEditor = false;
            this.showMacroPanel = !this.showMacroPanel;
          })
      }
      MenuItem({ content: tr('性能基准测试...', 'Performance Benchmark...', this.appLang) })
        .enabled(this.wmAgentReady)
        .onClick(() => { this.showBenchmarkSheet = true; })
      if (isPhoneStandaloneOnlyMode()) {
        if (isWcmNativeTestAvailable()) {
          MenuItem({
            content: this.execMode === 'native_wcm'
              ? tr('切回 FORT 混合加速（重启生效）', 'Switch back to FORT Hybrid (Restart)', this.appLang)
              : tr('切换原生直通（WCM 测试 · 重启生效）', 'Switch to Native Direct WCM Test (Restart)', this.appLang)
          })
            .enabled(!this.switchingExecMode)
            .onClick(() => {
              this.handleSwitchExecMode(this.execMode === 'native_wcm' ? 'hybrid_jit' : 'native_wcm');
            })
        }
        MenuItem({
          content: this.execMode === 'no_accel'
            ? tr('开启 FORT 混合加速（重启生效）', 'Enable FORT Acceleration (Restart)', this.appLang)
            : tr('切换无加速模式（纯解释对比 · 重启生效）', 'Switch to No-Accel Compare Mode (Restart)', this.appLang)
        })
          .enabled(!this.switchingExecMode)
          .onClick(() => {
            this.handleSwitchExecMode(this.execMode === 'no_accel' ? 'hybrid_jit' : 'no_accel');
          })
      }
      MenuItem({ content: tr('导入文件到设备...', 'Import Files to Device...', this.appLang) })
        .onClick(() => { this.handleImportFiles(); })
      MenuItem({ content: tr('导入相册图片/视频...', 'Import Photos / Videos...', this.appLang) })
        .onClick(() => { this.handleImportPhotos(); })
      MenuItem({ content: tr('音量加', 'Volume Up', this.appLang) })
        .onClick(() => { native.daemonSendNavKey(this.targetId(), 'vol_up', 0); })
      MenuItem({ content: tr('音量减', 'Volume Down', this.appLang) })
        .onClick(() => { native.daemonSendNavKey(this.targetId(), 'vol_down', 0); })
      MenuItem({ content: tr('电源键 / 锁屏唤醒', 'Power / Wake', this.appLang) })
        .onClick(() => { native.daemonSendNavKey(this.targetId(), 'power', 0); })
    }
  }

  private getFilesDir(): string {
    return this.sandboxFilesDir.length > 0
      ? this.sandboxFilesDir : '/data/storage/el2/base/haps/entry/files';
  }

  private toggleKeymapEnabled(): void {
    if (this.keymapProfile.items.length === 0) {
      this.showKeymapEditor = true;
      this.showToast(tr('尚未配置键位，请选择模板或添加键位', 'No key bindings yet — select a preset or add keys', this.appLang));
      return;
    }
    const next: KeymapProfile = {
      pkg: this.keymapProfile.pkg,
      enabled: !this.keymapProfile.enabled,
      showHints: this.keymapProfile.showHints,
      items: this.keymapProfile.items,
    };
    this.keymapProfile = next;
    keymapStore.saveProfile(this.getFilesDir(), next);
    applyKeymapToNative(0, next);
    this.showToast(next.enabled
      ? tr('已开启键鼠映射', 'Keymap enabled', this.appLang)
      : tr('已关闭键鼠映射', 'Keymap disabled', this.appLang));
  }

  private handleSaveKeymap(profile: KeymapProfile): void {
    this.keymapProfile = profile;
    this.showKeymapEditor = false;
    keymapStore.saveProfile(this.getFilesDir(), profile);
    applyKeymapToNative(0, profile);
    this.showToast(profile.enabled
      ? tr(`键鼠映射已生效 (${profile.items.length} 项)`, `Keymap active (${profile.items.length} items)`, this.appLang)
      : tr('键鼠映射已清空', 'Keymap cleared', this.appLang));
  }

  private async handlePasteClipboard(): Promise<void> {
    if (!this.wmAgentReady) {
      this.showToast(tr('等待系统服务就绪', 'Waiting for system service', this.appLang));
      return;
    }
    const ok: boolean = await pasteHostClipboardToAndroid(0, this.targetId());
    if (!ok) {
      this.showToast(tr('剪贴板为空或未读取到文本', 'Clipboard is empty or has no text', this.appLang));
    }
  }

  private resolveTargetDataSubdir(): string {
    const inst: DeviceInstance | undefined = instanceManager.getById(this.getFilesDir(), this.targetId());
    return inst && inst.dataSubdir.length > 0 ? inst.dataSubdir : 'data';
  }

  private async handleImportFiles(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const dstDir: string = `${this.getFilesDir()}/${this.resolveTargetDataSubdir()}/data/media/0/Download/HarmonyShare`;
      const imported: string[] = await importMultipleFilesToDir(ctx, dstDir, 12);
      if (imported.length === 0) return;
      if (this.running) {
        const tmpOut: string = `${this.sandboxTempDir.length > 0 ? this.sandboxTempDir : '/data/storage/el2/base/haps/entry/temp'}/scan_${Date.now()}.txt`;
        let cmds: string = '';
        for (let i: number = 0; i < imported.length; i++) {
          const safe: string = imported[i].replace(/"/g, '');
          cmds += `am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file:///sdcard/Download/HarmonyShare/${safe}" >/dev/null 2>&1; `;
        }
        native.daemonRunGuestCmdAsync(this.targetId(), cmds, tmpOut).catch(() => {});
      }
      this.showToast(tr(
        `已导入 ${imported.length} 个文件至 Download/HarmonyShare`,
        `Imported ${imported.length} file(s) to Download/HarmonyShare`,
        this.appLang
      ));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'handleImportFiles warn: %{public}s', String(e));
    }
  }

  private async handleImportPhotos(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const dstDir: string = `${this.getFilesDir()}/${this.resolveTargetDataSubdir()}/data/media/0/Pictures/HarmonyShare`;
      const imported: string[] = await pickPhotosToDir(ctx, dstDir, 12);
      if (imported.length === 0) return;
      if (this.running) {
        const tmpOut: string = `${this.sandboxTempDir.length > 0 ? this.sandboxTempDir : '/data/storage/el2/base/haps/entry/temp'}/scan_${Date.now()}.txt`;
        let cmds: string = '';
        for (let i: number = 0; i < imported.length; i++) {
          const safe: string = imported[i].replace(/"/g, '');
          cmds += `am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file:///sdcard/Pictures/HarmonyShare/${safe}" >/dev/null 2>&1; `;
        }
        native.daemonRunGuestCmdAsync(this.targetId(), cmds, tmpOut).catch(() => {});
      }
      this.showToast(tr(
        `已导入 ${imported.length} 项媒体至 Pictures/HarmonyShare`,
        `Imported ${imported.length} photo/video(s) to Pictures/HarmonyShare`,
        this.appLang
      ));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'handleImportPhotos warn: %{public}s', String(e));
    }
  }

  @Builder
  private topIconBtn(iconRes: Resource, active: boolean, onTap: () => void) {
    Button({ type: ButtonType.Normal }) {
      SymbolGlyph(iconRes)
        .fontSize(IconSize.SM)
        .fontColor([active ? $r('sys.color.brand') : $r('sys.color.icon_primary')])
    }
    .width(ControlSize.BTN_SM)
    .height(ControlSize.BTN_SM)
    .flexShrink(0)
    .borderRadius(Radius.SM)
    .backgroundColor(active ? $r('sys.color.comp_emphasize_tertiary') : Color.Transparent)
    .hoverEffect(HoverEffect.Highlight)
    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.9 })
    .onClick(onTap)
  }

  private refreshPeerRunningList(): void {
    try {
      const filesDir: string = this.getFilesDir();
      const runningList: DaemonRuntimeStatus[] = daemonClient.listRunning();
      const allInsts: DeviceInstance[] = instanceManager.getAll(filesDir);
      const next: PeerRunningEntry[] = [];
      for (let i: number = 0; i < runningList.length; i++) {
        const r: DaemonRuntimeStatus = runningList[i];
        if (!r.running || !r.instanceId) continue;
        let nm: string = r.instanceId;
        let rk: string = '720x1280';
        for (let j: number = 0; j < allInsts.length; j++) {
          if (allInsts[j].id === r.instanceId) {
            nm = allInsts[j].name;
            rk = allInsts[j].resolutionKey;
            break;
          }
        }
        next.push({ instanceId: r.instanceId, running: true, name: nm, resKey: rk });
      }
      const nextIds: string = next.map((x: PeerRunningEntry): string => `${x.instanceId}:${x.name}`).join(',');
      const curIds: string = this.peerRunning.map((x: PeerRunningEntry): string => `${x.instanceId}:${x.name}`).join(',');
      if (nextIds !== curIds) {
        this.peerRunning = next;
      }
    } catch (_e) {
    }
  }

  private openManagerHome(): void {
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const want: Want = {
        bundleName: getAppBundleName(),
        abilityName: 'EntryAbility',
      };
      ctx.startAbility(want).catch(() => {});
    } catch (_e) {
    }
  }

  private switchToPeerDevice(peer: PeerRunningEntry): void {
    if (peer.instanceId === this.emuInstanceId) return;
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const want: Want = {
        bundleName: getAppBundleName(),
        abilityName: 'EmulatorWindowAbility',
        parameters: {
          'instanceId': peer.instanceId,
          'instanceName': peer.name,
          'resolutionKey': peer.resKey,
        },
      };
      ctx.startAbility(want).catch(() => {});
    } catch (_e) {
    }
  }

  private getDisplayLoadingStatus(): string {
    if (!this.running && this.startError.length > 0) {
      return this.startError;
    }
    if (this.rawStatus.length > 0) {
      const localized: string = localizeRuntimeStatus(
        this.rawStatus,
        this.running,
        this.wmAgentReady,
        this.paused,
        this.appLang
      );
      const readyLabel: string = tr('就绪', 'Ready', this.appLang);
      if (!this.running && localized === readyLabel) {
        return tr('正在启动 Android 14 设备系统，请稍候...', 'Starting Android 14 device, please wait...', this.appLang);
      }
      return localized;
    }
    return tr('正在启动 Android 14 设备系统，请稍候...', 'Starting Android 14 device, please wait...', this.appLang);
  }

  build() {
    Column({ space: 0 }) {
      // Seamless Tablet Fullscreen Switcher Strip (Manager <-> Running Devices + Fullscreen Toggle)
      if (this.showTabletSwitcherBar() && !this.immersiveFullscreen) {
        Row({ space: Spacing.SM }) {
          Button({ type: ButtonType.Capsule }) {
            Row({ space: Spacing.XS }) {
              SymbolGlyph($r('sys.symbol.chevron_left'))
                .fontSize(IconSize.XS)
                .fontColor([$r('sys.color.icon_primary')])
              Text(tr('设备管理', 'Devices', this.appLang))
                .fontSize(FontSize.CAPTION)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_primary'))
            }
          }
          .height(28)
          .padding({ left: Spacing.SM + 2, right: Spacing.MD })
          .backgroundColor($r('sys.color.comp_background_tertiary'))
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
          .onClick(() => { this.openManagerHome(); })

          Scroll() {
            Row({ space: Spacing.SM }) {
              ForEach(
                this.peerRunning,
                (peer: PeerRunningEntry) => {
                  Row({ space: Spacing.XS + 2 }) {
                    Circle({ width: 6, height: 6 })
                      .fill($r('sys.color.confirm'))
                    Text(peer.name)
                      .fontSize(FontSize.CAPTION)
                      .fontWeight(peer.instanceId === this.emuInstanceId ? FontWeight.Medium : FontWeight.Normal)
                      .fontColor(peer.instanceId === this.emuInstanceId
                        ? $r('sys.color.font_on_primary')
                        : $r('sys.color.font_primary'))
                      .maxLines(1)
                      .constraintSize({ maxWidth: 150 })
                      .textOverflow({ overflow: TextOverflow.Ellipsis })
                  }
                  .height(28)
                  .padding({ left: Spacing.MD, right: Spacing.MD })
                  .borderRadius(14)
                  .backgroundColor(peer.instanceId === this.emuInstanceId
                    ? $r('sys.color.brand')
                    : $r('sys.color.background_secondary'))
                  .alignItems(VerticalAlign.Center)
                  .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
                  .onClick(() => { this.switchToPeerDevice(peer); })
                },
                (peer: PeerRunningEntry): string => `peer_${peer.instanceId}_${peer.instanceId === this.emuInstanceId ? 1 : 0}`
              )
            }
          }
          .scrollable(ScrollDirection.Horizontal)
          .scrollBar(BarState.Off)
          .layoutWeight(1)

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
          .height(28)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
          .onClick(() => {
            this.immersiveFullscreen = true;
            this.onHostOrientationChanged();
          })
        }
        .width('100%')
        .height(40 + this.safeTopVp)
        .padding({ top: this.safeTopVp, left: Spacing.MD, right: Spacing.MD })
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: { bottom: 0.6 }, color: $r('sys.color.comp_divider') })
        .alignItems(VerticalAlign.Center)
      }

      // Responsive Top Toolbar (hidden when immersiveFullscreen or phone floating ball mode is active)
      if (!this.immersiveFullscreen && !this.isPhoneFloatingMode()) {
      Row({ space: Spacing.XS }) {
        Row({ space: Spacing.SM }) {
          if (this.showIconInBar()) {
            Stack({ alignContent: Alignment.Center }) {
              Column()
                .width(24)
                .height(24)
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.brand'))
              SymbolGlyph($r('sys.symbol.pad_fill'))
                .fontSize(IconSize.XS)
                .fontColor([$r('sys.color.icon_on_primary')])
            }
            .width(24)
            .height(24)
            .flexShrink(0)
          }

          if (this.showTitleInBar()) {
            Text(this.emuInstanceName.length > 0 ? this.emuInstanceName : tr('Android 14 · 默认设备', 'Android 14 · Default', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .layoutWeight(1)
          }

          if (this.showFpsInBar()) {
            Text(`${this.fps}/${this.refreshRate}Hz`)
              .fontSize(FontSize.BADGE)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_emphasize'))
              .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
              .borderRadius(Radius.BADGE)
              .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
              .maxLines(1)
              .flexShrink(0)
          }

          if (isPhoneStandaloneOnlyMode()) {
            Text(this.execMode === 'native_wcm'
              ? tr('原生 WCM', 'Native WCM', this.appLang)
              : (this.execMode === 'no_accel'
                ? tr('无加速', 'No-Accel', this.appLang)
                : (this.execMode === 'hybrid_jit' ? tr('FORT 加速', 'FORT', this.appLang) : tr('坚盾安全', 'Shield', this.appLang))))
              .fontSize(FontSize.BADGE)
              .fontWeight(FontWeight.Medium)
              .fontColor((this.execMode === 'no_accel' || this.execMode === 'native_wcm') ? '#FFFFFF' : $r('sys.color.font_on_primary'))
              .padding({ left: Spacing.SM, right: Spacing.SM, top: 2, bottom: 2 })
              .borderRadius(Radius.BADGE)
              .backgroundColor(this.execMode === 'native_wcm'
                ? '#1F9D55'
                : (this.execMode === 'no_accel'
                  ? '#ED6F21'
                  : (this.execMode === 'hybrid_jit' ? $r('sys.color.brand') : '#66758A')))
              .maxLines(1)
              .flexShrink(0)
              .onClick(() => { this.handleToggleNoAccelMode(); })
          }
        }
        .layoutWeight(1)
        .clip(true)
        .alignItems(VerticalAlign.Center)

        Row({ space: Spacing.XS }) {
          if (this.showKeymapInBar()) {
            this.topIconBtn($r('sys.symbol.gamecontroller'), this.keymapProfile.enabled || this.showKeymapEditor, () => {
              this.showMacroPanel = false;
              this.showKeymapEditor = !this.showKeymapEditor;
            })
          }
          if (this.showMacroInBar()) {
            this.topIconBtn($r('sys.symbol.bolt_fill'), this.showMacroPanel, () => {
              this.showKeymapEditor = false;
              this.showMacroPanel = !this.showMacroPanel;
            })
          }
          if (this.showImeInBar()) {
            this.topIconBtn($r('sys.symbol.keyboard'), this.hostImeAttachedSlot === 0, () => {
              this.handleToggleHostIme();
            })
          }
          this.topIconBtn($r('sys.symbol.chevron_left'), false, () => { native.daemonSendNavKey(this.targetId(), 'back', 0); })
          this.topIconBtn($r('sys.symbol.house'), false, () => { native.daemonSendNavKey(this.targetId(), 'home', 0); })
          if (this.showRecentsInBar()) {
            this.topIconBtn($r('sys.symbol.rectangle_on_rectangle'), false, () => { native.daemonSendNavKey(this.targetId(), 'recents', 0); })
          }
          this.topIconBtn($r('sys.symbol.screen_rotation'), this.isRotated90(), () => {
            this.handleToggleRotation();
          })
          if (supportsFreeformAppWindow() && this.showPopOutInBar() && !this.emuEmbedded) {
            this.topIconBtn($r('sys.symbol.arrow_up_right'), false, () => { this.handlePopOutCurrentApp(); })
          }

          PasteButton({
            icon: PasteIconStyle.LINES,
            buttonType: ButtonType.Normal
          })
            .width(ControlSize.BTN_SM)
            .height(ControlSize.BTN_SM)
            .iconSize(IconSize.SM)
            .iconColor($r('sys.color.icon_primary'))
            .backgroundColor($r('sys.color.comp_background_primary'))
            .borderRadius(Radius.SM)
            .enabled(this.wmAgentReady)
            .onClick((_event: ClickEvent, result: PasteButtonOnClickResult): void => {
              if (result === PasteButtonOnClickResult.SUCCESS) {
                this.handlePasteClipboard();
              } else {
                this.showToast(tr('剪贴板授权失败，请直接按 Ctrl+V 粘贴', 'Clipboard permission denied — press Ctrl+V to paste', this.appLang));
              }
            })

          Button({ type: ButtonType.Normal }) {
            SymbolGlyph($r('sys.symbol.dot_grid_1x2'))
              .fontSize(IconSize.SM)
              .fontColor([$r('sys.color.icon_primary')])
          }
          .width(ControlSize.BTN_SM)
          .height(ControlSize.BTN_SM)
          .flexShrink(0)
          .borderRadius(Radius.SM)
          .backgroundColor(Color.Transparent)
          .hoverEffect(HoverEffect.Highlight)
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.9 })
          .bindMenu(this.emuMoreMenuBuilder())
        }
        .flexShrink(0)
        .alignItems(VerticalAlign.Center)
      }
      .width('100%')
      .height(ControlSize.EMU_BAR_H + (!this.showTabletSwitcherBar() && !this.isFreeformWindow() && !this.emuEmbedded ? this.safeTopVp : 0))
      .padding({
        top: (!this.showTabletSwitcherBar() && !this.isFreeformWindow() && !this.emuEmbedded ? this.safeTopVp : 0),
        left: Spacing.MD,
        right: (this.emuEmbedded || !this.isFreeformWindow()) ? Spacing.MD : Math.max(120, this.decorRightAvoidVp)
      })
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: { bottom: 0.6 }, color: $r('sys.color.comp_divider') })
      .alignItems(VerticalAlign.Center)
      .onAreaChange((_oldVal: Area, newVal: Area) => {
        const w: number = Number(newVal.width);
        if (w > 100 && Math.abs(w - this.barVpW) >= 1) {
          this.barVpW = w;
        }
      })
      }

      // Full-Height Zero-Copy Vulkan Viewport (attached to headless NativeChildProcess daemon)
      Stack({ alignContent: Alignment.Center }) {
        XComponent({
          id: daemonXComponentId(this.targetId(), 0),
          type: XComponentType.SURFACE,
          libraryname: 'entry'
        })
          .focusable(true)
          .defaultFocus(true)
          .onKeyPreIme((ev: KeyEvent): boolean => this.ctrlVTracker.handleKeyEvent(ev, 0, this.targetId()))
          .width(this.surfaceBoxW())
          .height(this.surfaceBoxH())
          .rotate({ angle: this.surfaceRotateAngle() })
          .backgroundColor('#000000')

        if (this.keymapProfile.enabled && this.keymapProfile.showHints &&
            !this.showKeymapEditor && this.keymapProfile.items.length > 0) {
          KeymapHintLayer({
            items: this.keymapProfile.items,
            viewW: this.computeFitWidth(),
            viewH: this.computeFitHeight(),
          })
        }

        if (this.showKeymapEditor) {
          KeymapEditorOverlay({
            pkg: '__emulator__',
            viewW: this.computeFitWidth(),
            viewH: this.computeFitHeight(),
            initialProfile: this.keymapProfile,
            onSave: (p: KeymapProfile) => { this.handleSaveKeymap(p); },
            onClose: () => { this.showKeymapEditor = false; },
          })
        }

        if (this.showMacroPanel) {
          MacroAutomationOverlay({
            filesDir: this.getFilesDir(),
            pkg: '__emulator__',
            displaySlot: 0,
            viewW: this.computeFitWidth(),
            viewH: this.computeFitHeight(),
            onClose: () => { this.showMacroPanel = false; },
          })
        }

        if (!this.running || (this.frames === 0 && !this.wmAgentReady)) {
          Column({ space: Spacing.MD }) {
            LoadingProgress()
              .width(ControlSize.BTN_MD)
              .height(ControlSize.BTN_MD)
              .color($r('sys.color.brand'))
            Text(this.getDisplayLoadingStatus())
              .fontSize(FontSize.BODY_MD)
              .fontColor($r('sys.color.font_primary'))
              .textAlign(TextAlign.Center)
          }
          .padding({ left: Spacing.XXL, right: Spacing.XXL, top: Spacing.XL, bottom: Spacing.XL })
          .backgroundColor($r('sys.color.comp_background_primary'))
          .borderRadius(Radius.CARD)
          .shadow(ShadowStyle.OUTER_DEFAULT_LG)
          .transition(Motion.pillPopTransition())
        }

        if (this.isPhoneFloatingMode()) {
          this.phoneFloatingBallOverlay()
        }

        if (this.immersiveFullscreen) {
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
          .position({ x: 16, y: this.safeTopVp + 12 })
          .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.94 })
          .onClick(() => { this.immersiveFullscreen = false; })
        }
      }
      .width('100%')
      .layoutWeight(1)
      .clip(true)
      .padding({ bottom: this.stageBottomPad() })
      .backgroundColor('#0D0F14')
      .onAreaChange((_oldVal: Area, newVal: Area) => {
        const w: number = Number(newVal.width);
        const h: number = Number(newVal.height);
        if (w > 100 && h > 100) {
          this.stageW = w;
          this.stageH = h;
        }
      })
    }
    .width('100%')
    .height('100%')
    .backgroundColor('#0D0F14')
    .bindSheet($$this.showBenchmarkSheet, this.benchmarkSheetBuilder(), {
      height: SheetSize.LARGE,
      dragBar: true,
      showClose: false,
      backgroundColor: $r('sys.color.background_secondary'),
      onDisappear: (): void => { this.showBenchmarkSheet = false; }
    })
    .onKeyPreIme((ev: KeyEvent): boolean => this.ctrlVTracker.handleKeyEvent(ev, 0, this.targetId()))
  }
}
