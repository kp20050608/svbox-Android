import { AbilityConstant, Configuration, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { display, KeyboardAvoidMode, promptAction, window } from '@kit.ArkUI';
import native from 'libentry.so';
import { findPresetByKey, InstanceConfig, instanceConfigStore, ResolutionPresetItem } from '../common/AppWindowPrefs';
import { daemonClient } from '../common/DaemonClient';
import { getDeviceFormFactor, isPcDevice } from '../common/DeviceProfile';
import {
  applyImmersiveDecor,
  registerSlotWindow,
  snapWindowToStageAspect,
  unregisterSlotWindow,
  updateDecorButtonTheme
} from '../common/WindowHelper';
import { hostImeManager } from '../common/HostImeController';
import { registerActiveBridgeContext } from '../common/ShareAndSafBridge';
import { initAppLang, tr } from '../common/I18n';
import { DeviceInstance, GlobalSettings, instanceManager, normalizeCloseAction } from '../model/InstanceModel';

const TAG: string = 'SvboxEmuWin';
const EMU_TOP_BAR_VP: number = 40;

export default class EmulatorWindowAbility extends UIAbility {
  private localStorage: LocalStorage = new LocalStorage();
  private mainWindow: window.Window | undefined = undefined;
  private instanceId: string = 'inst_0';
  private initialPresetW: number = 720;
  private initialPresetH: number = 1280;
  private closePromptBusy: boolean = false;
  private allowCloseDirectly: boolean = false;
  private displayChangeListener: ((id: number) => void) | undefined = undefined;

  private syncLangFromDisk(): void {
    try {
      instanceManager.reloadFromDisk(this.context.filesDir);
      const gs: GlobalSettings = instanceManager.getGlobalSettings(this.context.filesDir);
      initAppLang(gs.language);
    } catch (_e) {
    }
  }

  private resolveCloseAction(): string {
    try {
      const inst: DeviceInstance | undefined = instanceManager.getFreshById(this.context.filesDir, this.instanceId);
      if (inst) {
        return normalizeCloseAction(inst.closeAction);
      }
    } catch (_e) {
    }
    return 'background';
  }

  private async handleWindowWillClose(_win: window.Window): Promise<boolean> {
    if (this.allowCloseDirectly) {
      return false;
    }
    if (!daemonClient.isRunning(this.instanceId)) {
      return false;
    }

    const action: string = this.resolveCloseAction();
    if (action === 'background') {
      // True decoupled close: close & destroy the UI window cleanly while the
      // headless NativeChildProcess container daemon keeps running in background!
      try {
        native.daemonSetDisplayVisible(this.instanceId, 0, false);
      } catch (_e) {
      }
      this.allowCloseDirectly = true;
      return false;
    }
    if (action === 'stop') {
      this.allowCloseDirectly = true;
      try {
        await daemonClient.stopInstance(this.instanceId);
      } catch (_e) {
      }
      return false;
    }

    // action === 'ask'
    if (this.closePromptBusy) {
      return true;
    }
    this.closePromptBusy = true;
    try {
      this.syncLangFromDisk();
      const title: string = this.localStorage.get<string>('emuInstanceName') ?? tr('当前设备', 'Current Device');
      const resp: promptAction.ShowDialogSuccessResponse = await _win.getUIContext().getPromptAction().showDialog({
        title: tr(`关闭「${title}」窗口`, `Close "${title}"`),
        message: tr('选择关闭窗口后的行为（可在设备设置中修改默认动作）', 'Choose what happens when closing this window (changeable in Device Settings)'),
        buttons: [
          { text: tr('关闭窗口保留运行', 'Keep Running in Background'), color: '#0A59F7' },
          { text: tr('停止设备', 'Stop Device'), color: '#E84026' },
          { text: tr('取消', 'Cancel'), color: '#666666' },
        ],
      });
      if (resp.index === 0) {
        this.allowCloseDirectly = true;
        try {
          native.daemonSetDisplayVisible(this.instanceId, 0, false);
        } catch (_e) {
        }
        return false;
      }
      if (resp.index === 1) {
        this.allowCloseDirectly = true;
        try {
          await daemonClient.stopInstance(this.instanceId);
        } catch (_e) {
        }
        return false;
      }
      return true;
    } catch (_e) {
      return true;
    } finally {
      this.closePromptBusy = false;
    }
  }

  private applyWant(want: Want): void {
    const params = want.parameters;
    const resKey: string = params && typeof params['resolutionKey'] === 'string'
      ? (params['resolutionKey'] as string) : '';
    const instName: string = params && typeof params['instanceName'] === 'string'
      ? (params['instanceName'] as string) : '';
    const instId: string = params && typeof params['instanceId'] === 'string' && (params['instanceId'] as string).length > 0
      ? (params['instanceId'] as string) : 'inst_0';
    this.instanceId = instId;
    if (resKey.length > 0) {
      this.localStorage.setOrCreate<string>('emuResKey', resKey);
    }
    if (instName.length > 0) {
      this.localStorage.setOrCreate<string>('emuInstanceName', instName);
    }
    this.localStorage.setOrCreate<string>('emuInstanceId', instId);
    this.localStorage.setOrCreate<string>('sandboxTempDir', this.context.tempDir);
    this.localStorage.setOrCreate<string>('sandboxFilesDir', this.context.filesDir);
    this.localStorage.setOrCreate<number>('safeTopVp', 0);
    this.localStorage.setOrCreate<number>('safeBottomVp', 0);
    this.localStorage.setOrCreate<number>('emuWinStatus', window.WindowStatusType.UNDEFINED);
    this.syncHostOrientation();
    daemonClient.addToStandalone(instId);
  }

  private syncHostOrientation(): void {
    try {
      const disp: display.Display = display.getDefaultDisplaySync();
      const isLand: boolean = disp.width >= disp.height;
      this.localStorage.setOrCreate<boolean>('hostLandscape', isLand);
      this.localStorage.setOrCreate<number>('hostRotation', disp.rotation);
    } catch (_e) {
    }
  }

  private updateAvoidArea(win: window.Window): void {
    try {
      const uiCtx = win.getUIContext();
      const sysArea: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const navArea: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const topVp: number = uiCtx.px2vp(sysArea.topRect.height);
      const bottomVp: number = uiCtx.px2vp(Math.max(sysArea.bottomRect.height, navArea.bottomRect.height));
      this.localStorage.setOrCreate<number>('safeTopVp', topVp > 0 ? Math.ceil(topVp) : 0);
      this.localStorage.setOrCreate<number>('safeBottomVp', bottomVp > 0 ? Math.ceil(bottomVp) : 0);
    } catch (_e) {
    }
  }

  private isWindowFreeform(): boolean {
    if (isPcDevice()) return true;
    const st: number = this.localStorage.get<number>('emuWinStatus') ?? window.WindowStatusType.UNDEFINED;
    return st === window.WindowStatusType.FLOATING || st === window.WindowStatusType.MAXIMIZE;
  }

  private async lockEmulatorAspect(win: window.Window, dispW: number, dispH: number, resizeNow: boolean): Promise<void> {
    if (!isPcDevice()) {
      try {
        win.resetAspectRatio().catch(() => {});
      } catch (_e) {
      }
      return;
    }
    const isLand: boolean = dispW > dispH;
    let targetW: number | undefined = undefined;
    if (resizeNow) {
      let maxH: number = 960;
      let maxW: number = 1600;
      try {
        const defDisp: display.Display = display.getDefaultDisplaySync();
        if (defDisp.height > 400) maxH = Math.floor(defDisp.height * 0.72);
        if (defDisp.width > 600) maxW = Math.floor(defDisp.width * 0.78);
      } catch (_e) {
      }
      const aspect: number = Math.max(1, dispW) / Math.max(1, dispH);
      let w: number = isLand ? Math.min(1200, maxW) : Math.min(540, maxW);
      if (w / aspect + 90 > maxH) {
        w = Math.max(320, Math.floor((maxH - 90) * aspect));
      }
      targetW = w;
    }
    await snapWindowToStageAspect(win, dispW, dispH, EMU_TOP_BAR_VP, undefined, targetW);
  }

  onConfigurationUpdate(newConfig: Configuration): void {
    const isDark: boolean = newConfig.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    updateDecorButtonTheme(this.mainWindow, isDark);
    this.syncHostOrientation();
    this.syncLangFromDisk();
  }

  onCreate(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, TAG, 'EmulatorWindowAbility onCreate');
    this.syncLangFromDisk();
    this.applyWant(want);
  }

  onNewWant(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, TAG, 'EmulatorWindowAbility onNewWant');
    this.applyWant(want);
    try {
      if (this.mainWindow) {
        this.mainWindow.showWindow().catch(() => {});
      }
      if (daemonClient.isRunning(this.instanceId)) {
        native.daemonSetDisplayVisible(this.instanceId, 0, true);
        native.daemonNotifyWindowActive(this.instanceId, 0, true);
        hostImeManager.setWindowActive(0, true, this.instanceId);
        native.daemonWmRpcAsync(this.instanceId, 'FOCUS_DISPLAY 0').catch(() => {});
      }
    } catch (_e) {
    }
  }

  onForeground(): void {
    registerActiveBridgeContext(this.context);
    this.syncLangFromDisk();
    try {
      const inst: DeviceInstance | undefined = instanceManager.getFreshById(this.context.filesDir, this.instanceId);
      if (this.mainWindow && inst) {
        this.mainWindow.setWindowKeepScreenOn(inst.preventSleep === true).catch(() => {});
      }
      if (daemonClient.isRunning(this.instanceId)) {
        native.daemonSetDisplayVisible(this.instanceId, 0, true);
        native.daemonNotifyWindowActive(this.instanceId, 0, true);
        hostImeManager.setWindowActive(0, true, this.instanceId);
        native.daemonWmRpcAsync(this.instanceId, 'FOCUS_DISPLAY 0').catch(() => {});
      }
    } catch (_e) {
    }
  }

  onBackground(): void {
    try {
      hostImeManager.setWindowActive(0, false, this.instanceId);
      if (daemonClient.isRunning(this.instanceId)) {
        native.daemonNotifyWindowActive(this.instanceId, 0, false);
        native.daemonSetDisplayVisible(this.instanceId, 0, false);
      }
    } catch (_e) {
    }
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    registerActiveBridgeContext(this.context);
    try {
      const win: window.Window = windowStage.getMainWindowSync();
      this.mainWindow = win;
      registerSlotWindow(0, win);
      hostImeManager.registerWindow(0, win, EMU_TOP_BAR_VP, this.instanceId);

      const inst: DeviceInstance | undefined = instanceManager.getById(this.context.filesDir, this.instanceId);
      const cfg: InstanceConfig = instanceConfigStore.get(this.context.filesDir);
      const reqKey: string = this.localStorage.get<string>('emuResKey') ?? (inst ? inst.resolutionKey : cfg.resolutionKey);
      const preset: ResolutionPresetItem = findPresetByKey(reqKey);
      this.initialPresetW = inst ? inst.width : preset.w;
      this.initialPresetH = inst ? inst.height : preset.h;
      const isDarkInit: boolean = this.context.config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
      if (!isPcDevice()) {
        win.setWindowLayoutFullScreen(true).catch(() => {});
      }
      applyImmersiveDecor(win, EMU_TOP_BAR_VP, isDarkInit);

      const props: window.WindowProperties = win.getWindowProperties();
      this.localStorage.setOrCreate<number>('winPxW', props.windowRect.width);
      this.localStorage.setOrCreate<number>('winPxH', props.windowRect.height);
      this.localStorage.setOrCreate<number>('decorRightAvoidVp', 124);
      win.on('windowSizeChange', (sz: window.Size) => {
        this.localStorage.setOrCreate<number>('winPxW', sz.width);
        this.localStorage.setOrCreate<number>('winPxH', sz.height);
        this.syncHostOrientation();
      });
      win.on('windowEvent', (ev: window.WindowEventType) => {
        if (!daemonClient.isRunning(this.instanceId)) return;
        if (ev === window.WindowEventType.WINDOW_ACTIVE) {
          native.daemonNotifyWindowActive(this.instanceId, 0, true);
          hostImeManager.setWindowActive(0, true, this.instanceId);
        } else if (ev === window.WindowEventType.WINDOW_INACTIVE) {
          native.daemonNotifyWindowActive(this.instanceId, 0, false);
          hostImeManager.setWindowActive(0, false, this.instanceId);
        }
      });
      try {
        this.displayChangeListener = (_id: number) => {
          this.syncHostOrientation();
        };
        display.on('change', this.displayChangeListener);
      } catch (_e) {
      }
      if (inst && inst.preventSleep === true) {
        win.setWindowKeepScreenOn(true).catch(() => {});
      }
      try {
        const ws: window.WindowStatusType = win.getWindowStatus();
        this.localStorage.setOrCreate<number>('emuWinStatus', ws);
        win.on('windowStatusChange', (st: window.WindowStatusType) => {
          this.localStorage.setOrCreate<number>('emuWinStatus', st);
          if (st === window.WindowStatusType.FLOATING || st === window.WindowStatusType.MAXIMIZE) {
            this.lockEmulatorAspect(win, this.initialPresetW, this.initialPresetH, false);
          }
        });
      } catch (_e) {
      }
      try {
        win.on('windowWillClose', (): Promise<boolean> => this.handleWindowWillClose(win));
      } catch (e) {
        hilog.warn(0x0000, TAG, 'windowWillClose registration skipped: %{public}s', String(e));
      }
    } catch (err) {
      hilog.error(0x0000, TAG, 'EmulatorWindowAbility setup error: %{public}s', String(err));
    }

    windowStage.loadContent('pages/EmulatorWindowPage', this.localStorage, (err) => {
      if (err.code) {
        hilog.error(0x0000, TAG, 'Failed to load EmulatorWindowPage: %{public}s', JSON.stringify(err));
        return;
      }
      if (!this.mainWindow) return;
      try {
        this.mainWindow.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
      } catch (_e) {
      }
      const isDark: boolean = this.context.config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
      const rightAvoid: number = applyImmersiveDecor(this.mainWindow, EMU_TOP_BAR_VP, isDark);
      this.localStorage.setOrCreate<number>('decorRightAvoidVp', rightAvoid);
      this.updateAvoidArea(this.mainWindow);
      try {
        this.mainWindow.on('avoidAreaChange', () => {
          if (this.mainWindow) this.updateAvoidArea(this.mainWindow);
        });
      } catch (_e) {
      }
      const title: string = this.localStorage.get<string>('emuInstanceName') ?? tr('Android 14 · 默认设备', 'Android 14 · Default');
      try {
        this.context.setMissionLabel(title).catch(() => {});
      } catch (_e) {
      }
      if (this.isWindowFreeform()) {
        this.lockEmulatorAspect(this.mainWindow, this.initialPresetW, this.initialPresetH, true);
      }
    });
  }

  onDestroy(): void {
    hilog.info(0x0000, TAG, 'EmulatorWindowAbility onDestroy inst=%{public}s (daemon lifecycle decoupled)', this.instanceId);
    if (this.displayChangeListener) {
      try {
        display.off('change', this.displayChangeListener);
      } catch (_e) {
      }
      this.displayChangeListener = undefined;
    }
    hostImeManager.unregisterWindow(0, this.instanceId);
    unregisterSlotWindow(0);
    daemonClient.removeFromStandalone(this.instanceId);
  }
}
